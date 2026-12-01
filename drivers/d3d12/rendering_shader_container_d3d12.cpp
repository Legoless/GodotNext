/**************************************************************************/
/*  rendering_shader_container_d3d12.cpp                                  */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#include "rendering_shader_container_d3d12.h"

#include "core/templates/hash_set.h" // GodotNext: d3d12_rt_pipelines (#121).
#include "core/templates/sort_array.h"
#include "drivers/d3d12/dxil_hash.h"
#include "servers/rendering/rendering_device_rt_pipeline.h" // GodotNext: d3d12_rt_pipelines (#121).

#ifdef DEBUG_ENABLED
#include "core/config/engine.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/os/mutex.h"
#include "core/os/os.h"
#include "core/templates/safe_refcount.h"
#endif

#include <drivers/d3d12/godot_d3d12ma.h>
#include <drivers/d3d12/godot_d3dx12.h>
#include <drivers/d3d12/godot_nir.h>
#include <wrl/client.h>
#include <zlib.h>

extern "C" {
void dxil_reassign_driver_locations(nir_shader *s, nir_variable_mode modes,
		uint64_t other_stage_mask, const BITSET_WORD *other_stage_frac_mask);
}

#if NIR_ENABLED && defined(DEBUG_ENABLED)
#include <dxil_validator.h>
#endif

// SPIR-V to DXIL does way too many allocations, which causes worker threads
// to bottleneck each other due to sharing the same global process heap.
// This can be solved by making each thread allocate from its own heap.
#define SPIRV_TO_DXIL_ENABLE_HEAP_PER_THREAD

#ifdef SPIRV_TO_DXIL_ENABLE_HEAP_PER_THREAD

namespace {
struct Win32Heap {
	HANDLE handle;
	SafeRefCount ref_count;

	Win32Heap() {
		handle = HeapCreate(0, 0, 0);
		ref_count.init();
	}

	~Win32Heap() {
		HeapDestroy(handle);
	}
};

constexpr size_t ALLOC_HEADER_SIZE = sizeof(Win32Heap *) * 2;
} //namespace

extern "C" {
void *godot_nir_malloc(size_t p_size) {
	// This RAII helper is for allowing the heap to be destroyed when the thread quits.
	struct Win32HeapHolder {
		Win32Heap *win32_heap = nullptr;

		Win32HeapHolder() {
			win32_heap = memnew(Win32Heap);
		}

		~Win32HeapHolder() {
			if (win32_heap->ref_count.unref()) {
				memdelete(win32_heap);
			}
		}
	};

	thread_local Win32HeapHolder holder;

	void *block = HeapAlloc(holder.win32_heap->handle, 0, p_size + ALLOC_HEADER_SIZE);

	// Store the heap in the allocation for the realloc/free operations.
	*(Win32Heap **)block = holder.win32_heap;
	holder.win32_heap->ref_count.ref();

	return (uint8_t *)block + ALLOC_HEADER_SIZE;
}

void *godot_nir_realloc(void *p_block, size_t p_size) {
	uint8_t *actual_block = (uint8_t *)p_block - ALLOC_HEADER_SIZE;
	Win32Heap *win32_heap = *(Win32Heap **)actual_block;
	return (uint8_t *)HeapReAlloc(win32_heap->handle, 0, actual_block, p_size + ALLOC_HEADER_SIZE) + ALLOC_HEADER_SIZE;
}

void godot_nir_free(void *p_block) {
	if (p_block != nullptr) {
		uint8_t *actual_block = (uint8_t *)p_block - ALLOC_HEADER_SIZE;
		Win32Heap *win32_heap = *(Win32Heap **)actual_block;
		HeapFree(win32_heap->handle, 0, actual_block);

		// Allocations can outlive the threads they were created in if they were stored globally.
		if (win32_heap->ref_count.unref()) {
			memdelete(win32_heap);
		}
	}
}
}

#else

extern "C" {
void *godot_nir_malloc(size_t p_size) {
	return malloc(p_size);
}

void *godot_nir_realloc(void *p_block, size_t p_size) {
	return realloc(p_block, p_size);
}

void godot_nir_free(void *p_block) {
	return free(p_block);
}
}

#endif

#if NIR_ENABLED
// GodotNext: dxil_mesh_shaders (#122). SPIR-V values from the public SPIR-V specification.
static constexpr uint32_t SPIRV_BUILTIN_NUM_WORKGROUPS = 24; // BuiltIn NumWorkgroups (gl_NumWorkGroups).
static constexpr uint32_t SPIRV_BUILTIN_DRAW_INDEX = 4426; // BuiltIn DrawIndex (gl_DrawID).
static constexpr uint32_t SPIRV_EXECUTION_MODE_OUTPUT_POINTS = 27; // ExecutionMode OutputPoints (layout(points) out).

// Whether a SPIR-V module has an instruction with opcode p_opcode whose word p_word (counted from the opcode word) is
// p_value and, when p_next_value is not UINT32_MAX, whose next word is p_next_value.
static bool spirv_has_instruction(Span<uint32_t> p_spirv, uint32_t p_opcode, uint32_t p_word, uint32_t p_value, uint32_t p_next_value = UINT32_MAX) {
	constexpr uint64_t HEADER_WORDS = 5;
	const uint32_t min_words = p_word + (p_next_value == UINT32_MAX ? 1 : 2);
	uint64_t i = HEADER_WORDS;
	while (i < p_spirv.size()) {
		const uint32_t word_count = p_spirv[i] >> 16;
		if (word_count == 0 || i + word_count > p_spirv.size()) {
			break;
		}
		const uint32_t *words = p_spirv.ptr() + i;
		if ((words[0] & 0xffff) == p_opcode && word_count >= min_words && words[p_word] == p_value && (p_next_value == UINT32_MAX || words[p_word + 1] == p_next_value)) {
			return true;
		}
		i += word_count;
	}
	return false;
}

// Whether a SPIR-V module decorates a variable as the built-in p_builtin (OpDecorate <id> BuiltIn <p_builtin>), which
// glslang emits only for the built-ins a shader uses.
static bool spirv_decorates_builtin(Span<uint32_t> p_spirv, uint32_t p_builtin) {
	constexpr uint32_t OP_DECORATE = 71;
	constexpr uint32_t DECORATION_BUILT_IN = 11;
	return spirv_has_instruction(p_spirv, OP_DECORATE, 2, DECORATION_BUILT_IN, p_builtin);
}

// Whether a SPIR-V module declares the execution mode p_mode (OpExecutionMode <entry point> <p_mode>).
static bool spirv_declares_execution_mode(Span<uint32_t> p_spirv, uint32_t p_mode) {
	constexpr uint32_t OP_EXECUTION_MODE = 16;
	return spirv_has_instruction(p_spirv, OP_EXECUTION_MODE, 2, p_mode);
}
#endif // NIR_ENABLED

static D3D12_SHADER_VISIBILITY stages_to_d3d12_visibility(uint32_t p_stages_mask) {
	switch (p_stages_mask) {
		case RenderingDeviceCommons::SHADER_STAGE_VERTEX_BIT:
			return D3D12_SHADER_VISIBILITY_VERTEX;
		case RenderingDeviceCommons::SHADER_STAGE_FRAGMENT_BIT:
			return D3D12_SHADER_VISIBILITY_PIXEL;
		// GodotNext: rd_mesh_shaders (#178)
		case RenderingDeviceCommons::SHADER_STAGE_TASK_BIT:
			return D3D12_SHADER_VISIBILITY_AMPLIFICATION;
		case RenderingDeviceCommons::SHADER_STAGE_MESH_BIT:
			return D3D12_SHADER_VISIBILITY_MESH;
		default:
			return D3D12_SHADER_VISIBILITY_ALL;
	}
}

uint32_t RenderingDXIL::patch_specialization_constant(
		RenderingDeviceCommons::PipelineSpecializationConstantType p_type,
		const void *p_value,
		const uint64_t (&p_stages_bit_offsets)[D3D12_BITCODE_OFFSETS_NUM_STAGES],
		HashMap<RenderingDeviceCommons::ShaderStage, Vector<uint8_t>> &r_stages_bytecodes,
		bool p_is_first_patch) {
	int64_t patch_val = 0;
	switch (p_type) {
		case RenderingDeviceCommons::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_INT: {
			patch_val = *((const int32_t *)p_value);
		} break;
		case RenderingDeviceCommons::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_BOOL: {
			bool bool_value = *((const bool *)p_value);
			patch_val = (int32_t)bool_value;
		} break;
		case RenderingDeviceCommons::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_FLOAT: {
			patch_val = *((const int32_t *)p_value);
		} break;
	}

	// Encode to signed VBR.
	if (patch_val >= 0) {
		patch_val <<= 1;
	} else {
		patch_val = ((-patch_val) << 1) | 1;
	}

	auto tamper_bits = [](uint8_t *p_start, uint64_t p_bit_offset, uint64_t p_tb_value) -> uint64_t {
		uint64_t original = 0;
		uint32_t curr_input_byte = p_bit_offset / 8;
		uint8_t curr_input_bit = p_bit_offset % 8;
		auto get_curr_input_bit = [&]() -> bool {
			return ((p_start[curr_input_byte] >> curr_input_bit) & 1);
		};
		auto move_to_next_input_bit = [&]() {
			if (curr_input_bit == 7) {
				curr_input_bit = 0;
				curr_input_byte++;
			} else {
				curr_input_bit++;
			}
		};
		auto tamper_input_bit = [&](bool p_new_bit) {
			p_start[curr_input_byte] &= ~((uint8_t)1 << curr_input_bit);
			if (p_new_bit) {
				p_start[curr_input_byte] |= (uint8_t)1 << curr_input_bit;
			}
		};
		uint8_t value_bit_idx = 0;
		for (uint32_t i = 0; i < 5; i++) { // 32 bits take 5 full bytes in VBR.
			for (uint32_t j = 0; j < 7; j++) {
				bool input_bit = get_curr_input_bit();
				original |= (uint64_t)(input_bit ? 1 : 0) << value_bit_idx;
				tamper_input_bit((p_tb_value >> value_bit_idx) & 1);
				move_to_next_input_bit();
				value_bit_idx++;
			}
#ifdef DEV_ENABLED
			bool input_bit = get_curr_input_bit();
			DEV_ASSERT((i < 4 && input_bit) || (i == 4 && !input_bit));
#endif
			move_to_next_input_bit();
		}
		return original;
	};
	uint32_t stages_patched_mask = 0;
	for (int stage = 0; stage < RenderingDeviceCommons::SHADER_STAGE_MAX; stage++) {
		if (!r_stages_bytecodes.has((RenderingDeviceCommons::ShaderStage)stage)) {
			continue;
		}

		uint64_t offset = p_stages_bit_offsets[RenderingShaderContainerD3D12::SHADER_STAGES_BIT_OFFSET_INDICES[stage]];
		if (offset == 0) {
			// This constant does not appear at this stage.
			continue;
		}

		Vector<uint8_t> &bytecode = r_stages_bytecodes[(RenderingDeviceCommons::ShaderStage)stage];
#ifdef DEV_ENABLED
		uint64_t orig_patch_val = tamper_bits(bytecode.ptrw(), offset, (uint64_t)patch_val);
		// Checking against the value the NIR patch should have set.
		DEV_ASSERT(!p_is_first_patch || ((orig_patch_val >> 1) & GODOT_NIR_SC_SENTINEL_MAGIC_MASK) == GODOT_NIR_SC_SENTINEL_MAGIC);
		uint64_t readback_patch_val = tamper_bits(bytecode.ptrw(), offset, (uint64_t)patch_val);
		DEV_ASSERT(readback_patch_val == (uint64_t)patch_val);
#else
		tamper_bits(bytecode.ptrw(), offset, (uint64_t)patch_val);
#endif

		stages_patched_mask |= (1 << stage);
	}

	return stages_patched_mask;
}

void RenderingDXIL::sign_bytecode(RenderingDeviceCommons::ShaderStage p_stage, Vector<uint8_t> &r_dxil_blob) {
	uint8_t *w = r_dxil_blob.ptrw();
	compute_dxil_hash(w + 20, r_dxil_blob.size() - 20, w + 4);
}

// RenderingShaderContainerD3D12

uint32_t RenderingShaderContainerD3D12::_format() const {
	return 0x43443344;
}

uint32_t RenderingShaderContainerD3D12::_format_version() const {
	// GodotNext: dxil_atomics (#279), dxil_nonuniform (#293).
	return get_library_format_version();
}

uint32_t RenderingShaderContainerD3D12::_from_bytes_reflection_extra_data(const uint8_t *p_bytes) {
	reflection_data_d3d12 = *(const ReflectionDataD3D12 *)(p_bytes);
	reflection_binding_set_data_d3d12.resize(reflection_data.set_count);
	for (uint32_t i = 0; i < reflection_binding_set_data_d3d12.size(); i++) {
		reflection_binding_set_data_d3d12.ptrw()[i] = *(const ReflectionBindingSetDataD3D12 *)(p_bytes + sizeof(ReflectionDataD3D12) + (i * sizeof(ReflectionBindingSetDataD3D12)));
	}
	return sizeof(ReflectionDataD3D12) + (reflection_binding_set_data_d3d12.size() * sizeof(ReflectionBindingSetDataD3D12));
}

uint32_t RenderingShaderContainerD3D12::_from_bytes_reflection_binding_uniform_extra_data_start(const uint8_t *p_bytes) {
	reflection_binding_set_uniforms_data_d3d12.resize(reflection_binding_set_uniforms_data.size());
	return 0;
}

uint32_t RenderingShaderContainerD3D12::_from_bytes_reflection_binding_uniform_extra_data(const uint8_t *p_bytes, uint32_t p_index) {
	reflection_binding_set_uniforms_data_d3d12.ptrw()[p_index] = *(const ReflectionBindingDataD3D12 *)(p_bytes);
	return sizeof(ReflectionBindingDataD3D12);
}

uint32_t RenderingShaderContainerD3D12::_from_bytes_reflection_specialization_extra_data_start(const uint8_t *p_bytes) {
	reflection_specialization_data_d3d12.resize(reflection_specialization_data.size());
	return 0;
}

uint32_t RenderingShaderContainerD3D12::_from_bytes_reflection_specialization_extra_data(const uint8_t *p_bytes, uint32_t p_index) {
	reflection_specialization_data_d3d12.ptrw()[p_index] = *(const ReflectionSpecializationDataD3D12 *)(p_bytes);
	return sizeof(ReflectionSpecializationDataD3D12);
}

uint32_t RenderingShaderContainerD3D12::_from_bytes_footer_extra_data(const uint8_t *p_bytes) {
	ContainerFooterD3D12 footer = *(const ContainerFooterD3D12 *)(p_bytes);
	root_signature_crc = footer.root_signature_crc;
	root_signature_bytes.resize(footer.root_signature_length);
	memcpy(root_signature_bytes.ptrw(), p_bytes + sizeof(ContainerFooterD3D12), root_signature_bytes.size());
	// GodotNext: d3d12_rt_pipelines (#121). The ray-tracing stage data follows the root signature from format version 4.
	has_raytracing_stage_data = container_header.format_version >= RAYTRACING_STAGE_DATA_FORMAT_VERSION;
	if (!has_raytracing_stage_data) {
		for (RaytracingStageDataD3D12 &stage_data : raytracing_stage_data_d3d12) {
			stage_data = RaytracingStageDataD3D12();
		}
		return sizeof(ContainerFooterD3D12) + footer.root_signature_length;
	}
	memcpy(raytracing_stage_data_d3d12, p_bytes + sizeof(ContainerFooterD3D12) + footer.root_signature_length, sizeof(raytracing_stage_data_d3d12));
	return sizeof(ContainerFooterD3D12) + footer.root_signature_length + sizeof(raytracing_stage_data_d3d12);
}

uint32_t RenderingShaderContainerD3D12::_to_bytes_reflection_extra_data(uint8_t *p_bytes) const {
	if (p_bytes != nullptr) {
		*(ReflectionDataD3D12 *)(p_bytes) = reflection_data_d3d12;
		for (uint32_t i = 0; i < reflection_binding_set_data_d3d12.size(); i++) {
			*(ReflectionBindingSetDataD3D12 *)(p_bytes + sizeof(ReflectionDataD3D12) + (i * sizeof(ReflectionBindingSetDataD3D12))) = reflection_binding_set_data_d3d12[i];
		}
	}

	return sizeof(ReflectionDataD3D12) + (reflection_binding_set_data_d3d12.size() * sizeof(ReflectionBindingSetDataD3D12));
}

uint32_t RenderingShaderContainerD3D12::_to_bytes_reflection_binding_uniform_extra_data(uint8_t *p_bytes, uint32_t p_index) const {
	if (p_bytes != nullptr) {
		*(ReflectionBindingDataD3D12 *)(p_bytes) = reflection_binding_set_uniforms_data_d3d12[p_index];
	}

	return sizeof(ReflectionBindingDataD3D12);
}

uint32_t RenderingShaderContainerD3D12::_to_bytes_reflection_specialization_extra_data(uint8_t *p_bytes, uint32_t p_index) const {
	if (p_bytes != nullptr) {
		*(ReflectionSpecializationDataD3D12 *)(p_bytes) = reflection_specialization_data_d3d12[p_index];
	}

	return sizeof(ReflectionSpecializationDataD3D12);
}

uint32_t RenderingShaderContainerD3D12::_to_bytes_footer_extra_data(uint8_t *p_bytes) const {
	if (p_bytes != nullptr) {
		ContainerFooterD3D12 &footer = *(ContainerFooterD3D12 *)(p_bytes);
		footer.root_signature_length = root_signature_bytes.size();
		footer.root_signature_crc = root_signature_crc;
		memcpy(p_bytes + sizeof(ContainerFooterD3D12), root_signature_bytes.ptr(), root_signature_bytes.size());
		// GodotNext: d3d12_rt_pipelines (#121)
		memcpy(p_bytes + sizeof(ContainerFooterD3D12) + root_signature_bytes.size(), raytracing_stage_data_d3d12, sizeof(raytracing_stage_data_d3d12));
	}

	return sizeof(ContainerFooterD3D12) + root_signature_bytes.size() + sizeof(raytracing_stage_data_d3d12); // GodotNext: d3d12_rt_pipelines (#121).
}

#if NIR_ENABLED
bool RenderingShaderContainerD3D12::_convert_spirv_to_nir(Span<ReflectShaderStage> p_spirv, const nir_shader_compiler_options *p_compiler_options, HashMap<int, nir_shader *> &r_stages_nir_shaders, Vector<RenderingDeviceCommons::ShaderStage> &r_stages, BitField<RenderingDeviceCommons::ShaderStage> &r_stages_processed) {
	r_stages_processed.clear();

	dxil_spirv_runtime_conf dxil_runtime_conf = {};
	dxil_runtime_conf.runtime_data_cbv.base_shader_register = RUNTIME_DATA_REGISTER;
	dxil_runtime_conf.push_constant_cbv.base_shader_register = ROOT_CONSTANT_REGISTER;
	// GodotNext: d3d12_gpu_based_validation (#272). Root constants sit in a register space of their own.
	dxil_runtime_conf.runtime_data_cbv.register_space = ROOT_CONSTANT_SPACE;
	dxil_runtime_conf.push_constant_cbv.register_space = ROOT_CONSTANT_SPACE;
	// GodotNext: rd_indirect_count (#177). By default gl_InstanceIndex and gl_VertexIndex leave out
	// firstInstance and firstVertex (they read as 0). base_instance_native reads them from
	// SV_StartInstanceLocation and SV_StartVertexLocation instead (shader model 6.8).
	dxil_runtime_conf.first_vertex_and_base_instance_mode = base_instance_native ? DXIL_SPIRV_SYSVAL_TYPE_NATIVE : DXIL_SPIRV_SYSVAL_TYPE_ZERO;
	dxil_runtime_conf.workgroup_id_mode = DXIL_SPIRV_SYSVAL_TYPE_ZERO;

	// Explicitly keeping these false because converting UAV descriptors to SRVs do not seem to have real performance benefits on desktop GPUs.
	// It also makes it easier to implement descriptor heaps and enhanced barriers.
	dxil_runtime_conf.declared_read_only_images_as_srvs = false;
	dxil_runtime_conf.inferred_read_only_images_as_srvs = false;

	// Translate SPIR-V to NIR.
	for (uint64_t i = 0; i < p_spirv.size(); i++) {
		RenderingDeviceCommons::ShaderStage stage = p_spirv[i].shader_stage;
		RenderingDeviceCommons::ShaderStage stage_flag = (RenderingDeviceCommons::ShaderStage)(1 << stage);
		r_stages.push_back(stage);
		r_stages_processed.set_flag(stage_flag);

		const char *entry_point = "main";
		static const mesa_shader_stage SPIRV_TO_MESA_STAGES[RenderingDeviceCommons::SHADER_STAGE_MAX] = {
			MESA_SHADER_VERTEX, // SHADER_STAGE_VERTEX
			MESA_SHADER_FRAGMENT, // SHADER_STAGE_FRAGMENT
			MESA_SHADER_TESS_CTRL, // SHADER_STAGE_TESSELATION_CONTROL
			MESA_SHADER_TESS_EVAL, // SHADER_STAGE_TESSELATION_EVALUATION
			MESA_SHADER_COMPUTE, // SHADER_STAGE_COMPUTE
			// GodotNext: dxil_toolchain (#123). nir_to_dxil emits each ray-tracing stage as a DXIL library
			// (lib_6_x). Only the GodotNext Mesa NIR library translates them; see _set_code_from_spirv().
			MESA_SHADER_RAYGEN, // SHADER_STAGE_RAYGEN
			MESA_SHADER_ANY_HIT, // SHADER_STAGE_ANY_HIT
			MESA_SHADER_CLOSEST_HIT, // SHADER_STAGE_CLOSEST_HIT
			MESA_SHADER_MISS, // SHADER_STAGE_MISS
			MESA_SHADER_INTERSECTION, // SHADER_STAGE_INTERSECTION
			// GodotNext: rd_mesh_shaders (#178), dxil_mesh_shaders (#122). Only 25.3.1-gn4 and later reach these stages.
			MESA_SHADER_TASK, // SHADER_STAGE_TASK
			MESA_SHADER_MESH, // SHADER_STAGE_MESH
		};

		Span<uint32_t> code = p_spirv[i].spirv();
		// GodotNext: d3d12_rt_pipelines (#121). Mesa has no shader record buffer, so it translates the record as a uniform
		// buffer, which _remap_shader_record() moves to the local root signature's constants. The Vulkan payload measure is
		// taken from the module as compiled.
		Vector<uint32_t> record_spirv;
		if (is_raytracing_stage(stage)) {
			raytracing_stage_data_d3d12[stage - RenderingDeviceCommons::SHADER_STAGE_RAYGEN].spirv_payload_size = RDRTPipeline::get_spirv_payload_size((const uint8_t *)code.ptr(), code.size() * sizeof(uint32_t));
			if (RDRTPipeline::rewrite_spirv_shader_record_as_uniform_buffer(code.ptr(), code.size(), SHADER_RECORD_SPIRV_SET, SHADER_RECORD_SPIRV_BINDING, record_spirv)) {
				code = Span<uint32_t>(record_spirv.ptr(), record_spirv.size());
			}
		}
		nir_shader *shader = spirv_to_nir(
				code.ptr(),
				code.size(),
				nullptr,
				0,
				SPIRV_TO_MESA_STAGES[stage],
				entry_point,
				dxil_spirv_nir_get_spirv_options(),
				p_compiler_options);

		ERR_FAIL_NULL_V_MSG(shader, false, "Shader translation (step 1) at stage " + String(RenderingDeviceCommons::SHADER_STAGE_NAMES[stage]) + " failed.");

		// GodotNext: d3d12_rt_pipelines (#121). Every stage is translated before any is prepared for DXIL, so a ray-tracing
		// stage can get a stand-in payload or attributes of the type another stage declares.
		r_stages_nir_shaders[stage] = shader;
	}

	// GodotNext: d3d12_rt_pipelines (#121)
	if (reflection_data.pipeline_type == RDC::PIPELINE_TYPE_RAYTRACING) {
		_add_raytracing_stand_ins(r_stages_nir_shaders);
	}

	for (uint64_t i = 0; i < p_spirv.size(); i++) {
		RenderingDeviceCommons::ShaderStage stage = p_spirv[i].shader_stage;
		nir_shader *shader = r_stages_nir_shaders[stage];

		// GodotNext: dxil_mesh_shaders (#122). Mesh shaders emit SV_Position in clip space just like vertex shaders.
		if (stage == RenderingDeviceCommons::SHADER_STAGE_VERTEX || stage == RenderingDeviceCommons::SHADER_STAGE_MESH) {
			dxil_runtime_conf.yz_flip.y_mask = 0xffff;
			dxil_runtime_conf.yz_flip.mode = DXIL_SPIRV_Y_FLIP_UNCONDITIONAL;
		} else {
			dxil_runtime_conf.yz_flip.y_mask = 0;
			dxil_runtime_conf.yz_flip.mode = DXIL_SPIRV_YZ_FLIP_NONE;
		}

		dxil_spirv_nir_prep(shader);
		dxil_spirv_metadata dxil_metadata = {};
		dxil_spirv_nir_passes(shader, &dxil_runtime_conf, &dxil_metadata);
		// GodotNext: d3d12_gpu_based_validation (#272).
		_remap_dynamic_buffers(shader);
		// GodotNext: rd_bindless (#176).
		_remap_bindless_tables(shader);
		// GodotNext: d3d12_rt_pipelines (#121)
		if (is_raytracing_stage(stage)) {
			_remove_unused_resources(shader);
			_remap_shader_record(shader, stage);
		}
	}

	// Link NIR shaders.
	auto fix_fragment_front_face_position = [](nir_shader *p_fragment, nir_shader *p_prev_shader) {
		// There is a bug in the Direct3D runtime during creation of a PSO with view instancing. If a fragment
		// shader uses front/back face detection (SV_IsFrontFace), its signature must include the pixel position
		// builtin variable (SV_Position), otherwise an Internal Runtime error will occur.
		const bool use_front_face =
				nir_find_variable_with_location(p_fragment, nir_var_shader_in, VARYING_SLOT_FACE) ||
				(p_fragment->info.inputs_read & VARYING_BIT_FACE) ||
				nir_find_variable_with_location(p_fragment, nir_var_system_value, SYSTEM_VALUE_FRONT_FACE) ||
				BITSET_TEST(p_fragment->info.system_values_read, SYSTEM_VALUE_FRONT_FACE);
		const bool use_position =
				nir_find_variable_with_location(p_fragment, nir_var_shader_in, VARYING_SLOT_POS) ||
				(p_fragment->info.inputs_read & VARYING_BIT_POS) ||
				nir_find_variable_with_location(p_fragment, nir_var_system_value, SYSTEM_VALUE_FRAG_COORD) ||
				BITSET_TEST(p_fragment->info.system_values_read, SYSTEM_VALUE_FRAG_COORD);
		if (use_front_face && !use_position) {
			nir_variable *const pos = nir_variable_create(p_fragment, nir_var_shader_in, glsl_vec4_type(), "gl_FragCoord");
			pos->data.location = VARYING_SLOT_POS;
			p_fragment->info.inputs_read |= VARYING_BIT_POS;

			if (p_prev_shader) {
				dxil_reassign_driver_locations(p_fragment, nir_var_shader_in, p_prev_shader->info.outputs_written, nullptr);
				dxil_reassign_driver_locations(p_prev_shader, nir_var_shader_out, p_fragment->info.inputs_read, nullptr);
			}
		}
	};

	if (r_stages_nir_shaders.has(RenderingDeviceCommons::SHADER_STAGE_MESH)) {
		// GodotNext: dxil_mesh_shaders (#122). SHADER_STAGE_TASK and SHADER_STAGE_MESH are numbered above
		// SHADER_STAGE_FRAGMENT, so link fragment<-mesh and mesh<-task explicitly in pipeline order.
		nir_shader *mesh_shader = r_stages_nir_shaders[RenderingDeviceCommons::SHADER_STAGE_MESH];
		if (r_stages_nir_shaders.has(RenderingDeviceCommons::SHADER_STAGE_FRAGMENT)) {
			nir_shader *fragment_shader = r_stages_nir_shaders[RenderingDeviceCommons::SHADER_STAGE_FRAGMENT];
			dxil_spirv_metadata dxil_metadata = {};
			dxil_spirv_nir_link(fragment_shader, mesh_shader, &dxil_runtime_conf, &dxil_metadata);
			fix_fragment_front_face_position(fragment_shader, mesh_shader);
		}
		if (r_stages_nir_shaders.has(RenderingDeviceCommons::SHADER_STAGE_TASK)) {
			nir_shader *task_shader = r_stages_nir_shaders[RenderingDeviceCommons::SHADER_STAGE_TASK];
			dxil_spirv_metadata dxil_metadata = {};
			dxil_spirv_nir_link(mesh_shader, task_shader, &dxil_runtime_conf, &dxil_metadata);
		}
	} else {
		for (int i = RenderingDeviceCommons::SHADER_STAGE_MAX - 1; i >= 0; i--) {
			if (!r_stages_nir_shaders.has(i)) {
				continue;
			}
			nir_shader *shader = r_stages_nir_shaders[i];
			nir_shader *prev_shader = nullptr;
			for (int j = i - 1; j >= 0; j--) {
				if (r_stages_nir_shaders.has(j)) {
					prev_shader = r_stages_nir_shaders[j];
					break;
				}
			}
			// GodotNext: dxil_toolchain (#123). Ray-tracing stages are separate libraries with no varyings to link.
			if (prev_shader && i < RenderingDeviceCommons::SHADER_STAGE_RAYGEN) {
				dxil_spirv_metadata dxil_metadata = {};
				dxil_spirv_nir_link(shader, prev_shader, &dxil_runtime_conf, &dxil_metadata);
			}
			if (i == RenderingDeviceCommons::SHADER_STAGE_FRAGMENT) {
				fix_fragment_front_face_position(shader, prev_shader);
			}
		}
	}

	return true;
}

// GodotNext: d3d12_gpu_based_validation (#272). Mesa gives every resource register
// set * GODOT_NIR_DESCRIPTOR_SET_MULTIPLIER + binding * GODOT_NIR_BINDING_MULTIPLIER in space 0.
// Dynamic buffers become root descriptors, so they move to register <binding> in space
// DYNAMIC_BUFFER_SPACE_BASE + set (see ROOT_CONSTANT_SPACE). The variable and every
// vulkan_resource_index that names it change together, which keeps nir_to_dxil's lookups intact.
void RenderingShaderContainerD3D12::_remap_dynamic_buffers(nir_shader *p_shader) const {
	if (!reflection_data.has_dynamic_buffers) {
		return;
	}

	uint32_t binding_start = 0;
	for (uint32_t i = 0; i < reflection_binding_set_uniforms_count.size(); i++) {
		uint32_t uniform_count = reflection_binding_set_uniforms_count[i];
		for (uint32_t j = 0; j < uniform_count; j++) {
			const ReflectionBindingData &uniform = reflection_binding_set_uniforms_data[binding_start + j];
			if (uniform.type != RDC::UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC && uniform.type != RDC::UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC) {
				continue;
			}

			const uint32_t mesa_register = i * GODOT_NIR_DESCRIPTOR_SET_MULTIPLIER + uniform.binding * GODOT_NIR_BINDING_MULTIPLIER;
			const uint32_t space = DYNAMIC_BUFFER_SPACE_BASE + i;
			nir_foreach_variable_with_modes(var, p_shader, nir_var_mem_ubo | nir_var_mem_ssbo) {
				if (var->data.descriptor_set == 0 && var->data.binding == mesa_register) {
					var->data.descriptor_set = space;
					var->data.binding = uniform.binding;
				}
			}
			nir_foreach_function_impl(impl, p_shader) {
				nir_foreach_block(block, impl) {
					nir_foreach_instr(instr, block) {
						if (instr->type != nir_instr_type_intrinsic) {
							continue;
						}
						nir_intrinsic_instr *intrinsic = nir_instr_as_intrinsic(instr);
						if (intrinsic->intrinsic == nir_intrinsic_vulkan_resource_index && nir_intrinsic_desc_set(intrinsic) == 0 && nir_intrinsic_binding(intrinsic) == mesa_register) {
							nir_intrinsic_set_desc_set(intrinsic, space);
							nir_intrinsic_set_binding(intrinsic, uniform.binding);
						}
					}
				}
			}
		}
		binding_start += uniform_count;
	}
}

// GodotNext: rd_bindless (#176). Mesa's NIR-to-DXIL sizes a resource array by its element count, which a
// runtime array does not have. It never declares a texture or sampler runtime array, so reading one
// reaches an UNREACHABLE in emit_createhandle_call_dynamic() (undefined behavior in the release library:
// shader creation crashed, or the pipeline failed to create), and it declares a storage-buffer runtime
// array with a range size of 0. So each table's array gets the size of its root-signature range. The table
// also moves from Mesa's register in space 0 (set * GODOT_NIR_DESCRIPTOR_SET_MULTIPLIER) to register
// BINDLESS_TABLE_REGISTER in its set's space, as _remap_dynamic_buffers() moves dynamic buffers, so its
// range does not depend on Mesa's register multipliers. The variable, the derefs of it and every
// vulkan_resource_index that names it change together, which keeps nir_to_dxil's lookups intact.
void RenderingShaderContainerD3D12::_remap_bindless_tables(nir_shader *p_shader) const {
	uint32_t binding_start = 0;
	for (uint32_t i = 0; i < reflection_binding_set_uniforms_count.size(); i++) {
		const uint32_t uniform_count = reflection_binding_set_uniforms_count[i];
		for (uint32_t j = 0; j < uniform_count; j++) {
			const ReflectionBindingData &uniform = reflection_binding_set_uniforms_data[binding_start + j];
			if (uniform.type != RDC::UNIFORM_TYPE_BINDLESS_TABLE) {
				continue;
			}

			const uint32_t mesa_register = i * GODOT_NIR_DESCRIPTOR_SET_MULTIPLIER + uniform.binding * GODOT_NIR_BINDING_MULTIPLIER;
			const uint32_t space = BINDLESS_TABLE_SPACE_BASE + i;
			const uint32_t size = uniform.length == RDC::UNIFORM_TYPE_SAMPLER ? BINDLESS_SAMPLER_RANGE_SIZE : BINDLESS_RESOURCE_RANGE_SIZE;
			nir_foreach_variable_with_modes(var, p_shader, nir_var_uniform | nir_var_mem_ssbo) {
				if (var->data.descriptor_set != 0 || var->data.binding != mesa_register) {
					continue;
				}
				if (glsl_type_is_unsized_array(var->type)) {
					var->type = glsl_array_type(glsl_get_array_element(var->type), size, glsl_get_explicit_stride(var->type));
				}
				var->data.descriptor_set = space;
				var->data.binding = BINDLESS_TABLE_REGISTER;
			}
			nir_foreach_function_impl(impl, p_shader) {
				nir_foreach_block(block, impl) {
					nir_foreach_instr(instr, block) {
						if (instr->type == nir_instr_type_deref) {
							nir_deref_instr *deref = nir_instr_as_deref(instr);
							if (deref->deref_type == nir_deref_type_var && deref->var->data.descriptor_set == space && deref->var->data.binding == BINDLESS_TABLE_REGISTER) {
								deref->type = deref->var->type;
							}
						} else if (instr->type == nir_instr_type_intrinsic) {
							nir_intrinsic_instr *intrinsic = nir_instr_as_intrinsic(instr);
							if (intrinsic->intrinsic == nir_intrinsic_vulkan_resource_index && nir_intrinsic_desc_set(intrinsic) == 0 && nir_intrinsic_binding(intrinsic) == mesa_register) {
								nir_intrinsic_set_desc_set(intrinsic, space);
								nir_intrinsic_set_binding(intrinsic, BINDLESS_TABLE_REGISTER);
							}
						}
					}
				}
			}
		}
		binding_start += uniform_count;
	}
}

// GodotNext: d3d12_rt_pipelines (#121). The size DXIL gives a ray payload or hit attributes made of p_count variables:
// one variable keeps its type, several become one struct (as Mesa's dxil_nir_wrap_rt_variables_in_structs() makes it).
static uint32_t _raytracing_variables_size(const glsl_type *const *p_types, uint32_t p_count) {
	if (p_count == 0) {
		return 0;
	}
	const glsl_type *type = p_types[0];
	LocalVector<glsl_struct_field> fields;
	if (p_count > 1) {
		for (uint32_t i = 0; i < p_count; i++) {
			glsl_struct_field field = {};
			field.type = p_types[i];
			field.name = "field";
			fields.push_back(field);
		}
		type = glsl_struct_type(fields.ptr(), fields.size(), "godotnext_raytracing_variables", false);
	}
	unsigned size = 0;
	unsigned align = 0;
	glsl_get_natural_size_align_bytes(type, &size, &align);
	return size;
}

// GodotNext: d3d12_rt_pipelines (#121). Mesa's DXIL entry function of an any-hit or closest-hit stage takes a ray
// payload and hit attributes, and that of a miss stage a payload, and its translation fails when the stage declares
// none (GLSL allows that). DXR also leaves the behavior undefined unless every stage a trace reaches declares the
// trace's payload type, and every hit stage the attributes its hit reports. So a stage without them gets a stand-in
// variable, which it does not access: of the type another stage of this shader declares (a hit group's stages usually
// share a shader), else the one payload type its ray generation stage traces (a miss stage that shares a shader with
// the ray generation stage whose traces it ends), else a uint payload and two-float (triangle barycentrics)
// attributes. Pipeline creation then refuses hit groups whose stages still differ
// (RDRTPipeline::get_hit_group_interface_error()). This also measures what each ray-tracing stage takes and passes,
// before Mesa lowers the payloads to temporaries.
void RenderingShaderContainerD3D12::_add_raytracing_stand_ins(const HashMap<int, nir_shader *> &p_stages_nir_shaders) {
	const glsl_type *declared_payloads[RDC::SHADER_STAGE_MAX] = {};
	const glsl_type *declared_attributes[RDC::SHADER_STAGE_MAX] = {};
	for (const KeyValue<int, nir_shader *> &E : p_stages_nir_shaders) {
		if (!is_raytracing_stage(E.key)) {
			continue;
		}
		// The incoming payload (rayPayloadInEXT) is shader call data; outgoing payloads (rayPayloadEXT) are temporaries.
		nir_foreach_variable_with_modes(var, E.value, nir_var_shader_call_data) {
			declared_payloads[E.key] = var->type;
		}
		nir_foreach_variable_with_modes(var, E.value, nir_var_ray_hit_attrib) {
			declared_attributes[E.key] = var->type;
		}
	}

	// The payload type each traceRayEXT of a stage passes (glsl types are unique, so equal types are equal pointers).
	auto traced_payloads = [](nir_shader *p_shader) {
		LocalVector<const glsl_type *> types;
		nir_foreach_function_impl(impl, p_shader) {
			nir_foreach_block(block, impl) {
				nir_foreach_instr(instr, block) {
					if (instr->type != nir_instr_type_intrinsic) {
						continue;
					}
					nir_intrinsic_instr *intrinsic = nir_instr_as_intrinsic(instr);
					if (intrinsic->intrinsic != nir_intrinsic_trace_ray) {
						continue;
					}
					const nir_deref_instr *payload = nir_src_as_deref(intrinsic->src[10]);
					if (payload != nullptr && !types.has(payload->type)) {
						types.push_back(payload->type);
					}
				}
			}
		}
		return types;
	};

	const glsl_type *payload_stand_in = nullptr;
	for (const RDC::ShaderStage stage : { RDC::SHADER_STAGE_CLOSEST_HIT, RDC::SHADER_STAGE_ANY_HIT, RDC::SHADER_STAGE_MISS }) {
		if (declared_payloads[stage] != nullptr) {
			payload_stand_in = declared_payloads[stage];
			break;
		}
	}
	nir_shader *const *raygen = p_stages_nir_shaders.getptr(RDC::SHADER_STAGE_RAYGEN);
	if (payload_stand_in == nullptr && raygen != nullptr) {
		const LocalVector<const glsl_type *> raygen_payloads = traced_payloads(*raygen);
		if (raygen_payloads.size() == 1) {
			payload_stand_in = raygen_payloads[0];
		}
	}
	if (payload_stand_in == nullptr) {
		payload_stand_in = glsl_uint_type();
	}
	const glsl_type *attribute_stand_in = glsl_vec_type(2);
	for (const RDC::ShaderStage stage : { RDC::SHADER_STAGE_INTERSECTION, RDC::SHADER_STAGE_CLOSEST_HIT, RDC::SHADER_STAGE_ANY_HIT }) {
		if (declared_attributes[stage] != nullptr) {
			attribute_stand_in = declared_attributes[stage];
			break;
		}
	}

	for (const KeyValue<int, nir_shader *> &E : p_stages_nir_shaders) {
		if (!is_raytracing_stage(E.key)) {
			continue;
		}
		nir_shader *shader = E.value;
		RaytracingStageDataD3D12 &stage_data = raytracing_stage_data_d3d12[E.key - RDC::SHADER_STAGE_RAYGEN];
		stage_data.flags |= RAYTRACING_STAGE_PRESENT;
		const bool takes_payload = E.key == RDC::SHADER_STAGE_ANY_HIT || E.key == RDC::SHADER_STAGE_CLOSEST_HIT || E.key == RDC::SHADER_STAGE_MISS;
		const bool takes_attributes = E.key == RDC::SHADER_STAGE_ANY_HIT || E.key == RDC::SHADER_STAGE_CLOSEST_HIT;
		if (declared_payloads[E.key] != nullptr) {
			stage_data.flags |= RAYTRACING_STAGE_PAYLOAD_DECLARED;
		} else if (takes_payload) {
			nir_variable_create(shader, nir_var_shader_call_data, payload_stand_in, "godotnext_payload_stand_in");
		}
		if (declared_attributes[E.key] != nullptr) {
			stage_data.flags |= RAYTRACING_STAGE_ATTRIBUTES_DECLARED;
		} else if (takes_attributes) {
			nir_variable_create(shader, nir_var_ray_hit_attrib, attribute_stand_in, "godotnext_attributes_stand_in");
		}

		LocalVector<const glsl_type *> types;
		nir_foreach_variable_with_modes(var, shader, nir_var_shader_call_data) {
			types.push_back(var->type);
		}
		stage_data.incoming_payload_size = _raytracing_variables_size(types.ptr(), types.size());
		types.clear();
		nir_foreach_variable_with_modes(var, shader, nir_var_ray_hit_attrib) {
			types.push_back(var->type);
		}
		stage_data.attribute_size = _raytracing_variables_size(types.ptr(), types.size());

		// The payload each traceRayEXT passes.
		uint32_t outgoing_payload_size = 0;
		for (const glsl_type *type : traced_payloads(shader)) {
			outgoing_payload_size = MAX(outgoing_payload_size, _raytracing_variables_size(&type, 1));
		}
		stage_data.payload_size = MAX(stage_data.incoming_payload_size, outgoing_payload_size);
	}
}

// GodotNext: d3d12_rt_pipelines (#121). DXIL validation rejects a library that declares a resource none of its functions
// uses ("Internal declaration '...' is unused."), and each ray-tracing stage is a library of its own, which often uses
// a few of the bindings its shader declares. So this removes the resource variables that no resource index names and
// that no instruction reads. Mesa reads uniform and storage buffers (and root constants) through resource indices
// rather than through their variables, so those variables count as used when an index names their register. Because
// nir_to_dxil()'s own optimize_nir() later collapses dead branches and dead loads (for example in an any-hit stage that
// does not cut or whose discard condition does not depend on earlier loads) without stripping newly dead UBO/SSBO/uniform
// variables afterward, run the same dead-code and dead-control-flow passes before scanning live resource indices. The
// root signature still binds every binding of the shader, so the pipeline's global root signature covers all its stages.
void RenderingShaderContainerD3D12::_remove_unused_resources(nir_shader *p_shader) const {
	bool progress = false;
	do {
		progress = false;
		progress |= nir_lower_vars_to_ssa(p_shader);
		progress |= nir_copy_prop(p_shader);
		progress |= nir_opt_copy_prop_vars(p_shader);
		progress |= nir_opt_remove_phis(p_shader);
		progress |= nir_opt_dce(p_shader);
		progress |= nir_opt_if(p_shader, nir_opt_if_options(nir_opt_if_optimize_phi_true_false | nir_opt_if_avoid_64bit_phis));
		progress |= nir_opt_dead_cf(p_shader);
		progress |= nir_opt_constant_folding(p_shader);
		progress |= nir_opt_algebraic(p_shader);
		progress |= nir_opt_undef(p_shader);
		progress |= nir_opt_deref(p_shader);
	} while (progress);
	nir_remove_dead_derefs(p_shader);

	HashSet<uint64_t> indexed;
	nir_foreach_function_impl(impl, p_shader) {
		nir_foreach_block(block, impl) {
			nir_foreach_instr(instr, block) {
				if (instr->type != nir_instr_type_intrinsic) {
					continue;
				}
				nir_intrinsic_instr *intrinsic = nir_instr_as_intrinsic(instr);
				if (intrinsic->intrinsic == nir_intrinsic_vulkan_resource_index) {
					indexed.insert((uint64_t(nir_intrinsic_desc_set(intrinsic)) << 32) | nir_intrinsic_binding(intrinsic));
				}
			}
		}
	}

	nir_remove_dead_variables_options options = {};
	options.can_remove_var = [](nir_variable *p_var, void *p_data) -> bool {
		const HashSet<uint64_t> &indexed_registers = *(const HashSet<uint64_t> *)p_data;
		return !indexed_registers.has((uint64_t(p_var->data.descriptor_set) << 32) | p_var->data.binding);
	};
	options.can_remove_var_data = &indexed;
	nir_remove_dead_variables(p_shader, nir_variable_mode(nir_var_mem_ubo | nir_var_mem_ssbo | nir_var_uniform | nir_var_image), &options);
}

// GodotNext: d3d12_rt_pipelines (#121). The shader record, translated as a uniform buffer in set SHADER_RECORD_SPIRV_SET,
// moves from Mesa's register for that set to SHADER_RECORD_REGISTER in ROOT_CONSTANT_SPACE, where the pipeline's local
// root signature puts the record's root constants. As in _remap_dynamic_buffers(), the variable and every resource
// index that names it change together. Records the constant buffer's size, which the local root signature must cover.
void RenderingShaderContainerD3D12::_remap_shader_record(nir_shader *p_shader, RenderingDeviceCommons::ShaderStage p_stage) {
	const uint32_t mesa_register = SHADER_RECORD_SPIRV_SET * GODOT_NIR_DESCRIPTOR_SET_MULTIPLIER + SHADER_RECORD_SPIRV_BINDING * GODOT_NIR_BINDING_MULTIPLIER;
	uint32_t record_size = 0;
	nir_foreach_variable_with_modes(var, p_shader, nir_var_mem_ubo) {
		if (var->data.descriptor_set == 0 && var->data.binding == mesa_register) {
			var->data.descriptor_set = ROOT_CONSTANT_SPACE;
			var->data.binding = SHADER_RECORD_REGISTER;
			// Mesa declares a constant buffer of whole 16-byte rows.
			const uint32_t size = glsl_get_explicit_size(glsl_without_array(var->type), false);
			record_size = (size + 15) & ~15u;
		}
	}
	nir_foreach_function_impl(impl, p_shader) {
		nir_foreach_block(block, impl) {
			nir_foreach_instr(instr, block) {
				if (instr->type != nir_instr_type_intrinsic) {
					continue;
				}
				nir_intrinsic_instr *intrinsic = nir_instr_as_intrinsic(instr);
				if (intrinsic->intrinsic == nir_intrinsic_vulkan_resource_index && nir_intrinsic_desc_set(intrinsic) == 0 && nir_intrinsic_binding(intrinsic) == mesa_register) {
					nir_intrinsic_set_desc_set(intrinsic, ROOT_CONSTANT_SPACE);
					nir_intrinsic_set_binding(intrinsic, SHADER_RECORD_REGISTER);
				}
			}
		}
	}
	raytracing_stage_data_d3d12[p_stage - RenderingDeviceCommons::SHADER_STAGE_RAYGEN].record_size = record_size;
}

struct GodotNirCallbackUserData {
	RenderingShaderContainerD3D12 *container;
	RenderingDeviceCommons::ShaderStage stage;
};

static dxil_shader_model shader_model_d3d_to_dxil(D3D_SHADER_MODEL p_d3d_shader_model) {
	static_assert(SHADER_MODEL_6_0 == 0x60000);
	static_assert(SHADER_MODEL_6_3 == 0x60003);
	static_assert(D3D_SHADER_MODEL_6_0 == 0x60);
	static_assert(D3D_SHADER_MODEL_6_3 == 0x63);
	return (dxil_shader_model)((p_d3d_shader_model >> 4) * 0x10000 + (p_d3d_shader_model & 0xf));
}

bool RenderingShaderContainerD3D12::_convert_nir_to_dxil(const HashMap<int, nir_shader *> &p_stages_nir_shaders, BitField<RenderingDeviceCommons::ShaderStage> p_stages_processed, HashMap<RenderingDeviceCommons::ShaderStage, Vector<uint8_t>> &r_dxil_blobs) {
	// Translate NIR to DXIL.
	for (KeyValue<int, nir_shader *> it : p_stages_nir_shaders) {
		RenderingDeviceCommons::ShaderStage stage = (RenderingDeviceCommons::ShaderStage)(it.key);
		GodotNirCallbackUserData godot_nir_callback_user_data;
		godot_nir_callback_user_data.container = this;
		godot_nir_callback_user_data.stage = stage;

		GodotNirCallbacks godot_nir_callbacks = {};
		godot_nir_callbacks.data = &godot_nir_callback_user_data;
		godot_nir_callbacks.report_resource = _nir_report_resource;
		godot_nir_callbacks.report_sc_bit_offset_fn = _nir_report_sc_bit_offset;
		godot_nir_callbacks.report_bitcode_bit_offset_fn = _nir_report_bitcode_bit_offset;

		nir_to_dxil_options nir_to_dxil_options = {};
		nir_to_dxil_options.environment = DXIL_ENVIRONMENT_VULKAN;
		nir_to_dxil_options.shader_model_max = shader_model_d3d_to_dxil(D3D_SHADER_MODEL(REQUIRED_SHADER_MODEL));
		nir_to_dxil_options.validator_version_max = NO_DXIL_VALIDATION;
		nir_to_dxil_options.godot_nir_callbacks = &godot_nir_callbacks;

		// For buffer device address, minimum 6.6 is required.
		if (reflection_data.has_physical_storage_buffer_addresses) {
			nir_to_dxil_options.shader_model_max = MAX(nir_to_dxil_options.shader_model_max, SHADER_MODEL_6_6);
		}

		// GodotNext: dxil_toolchain (#123). Ray query (tier 1.1) and the ray-tracing library targets need 6.5.
		if (reflection_data.has_ray_query || reflection_data.pipeline_type == RDC::PIPELINE_TYPE_RAYTRACING) {
			nir_to_dxil_options.shader_model_max = MAX(nir_to_dxil_options.shader_model_max, shader_model_d3d_to_dxil(D3D_SHADER_MODEL(RAY_QUERY_SHADER_MODEL)));
		}

		// GodotNext: dxil_mesh_shaders (#122). Amplification and mesh shaders need 6.5; apply across every stage of a
		// mesh pipeline so its stages share one shader model.
		if (p_stages_processed.has_flag(RDC::SHADER_STAGE_TASK_BIT) || p_stages_processed.has_flag(RDC::SHADER_STAGE_MESH_BIT)) {
			nir_to_dxil_options.shader_model_max = MAX(nir_to_dxil_options.shader_model_max, shader_model_d3d_to_dxil(D3D_SHADER_MODEL(MESH_SHADER_MODEL)));
		}

		// GodotNext: rd_atomics64 (#175). 64-bit integer atomics need Shader Model 6.6 across every stage of the pipeline.
		if (reflection_data.int64_atomics != 0) {
			nir_to_dxil_options.shader_model_max = MAX(nir_to_dxil_options.shader_model_max, shader_model_d3d_to_dxil(D3D_SHADER_MODEL(INT64_ATOMICS_SHADER_MODEL)));
		}

		// GodotNext: rd_indirect_count (#177). Every stage, so the pipeline's stages share one shader model.
		if (base_instance_native) {
			nir_to_dxil_options.shader_model_max = MAX(nir_to_dxil_options.shader_model_max, shader_model_d3d_to_dxil(D3D_SHADER_MODEL(BASE_INSTANCE_NATIVE_SHADER_MODEL)));
		}

		dxil_logger logger = {};
		logger.log = [](void *p_priv, const char *p_msg) {
#ifdef DEBUG_ENABLED
			print_verbose(p_msg);
#endif
		};

		blob dxil_blob = {};
		bool ok = nir_to_dxil(it.value, &nir_to_dxil_options, &logger, &dxil_blob);
		ERR_FAIL_COND_V_MSG(!ok, false, "Shader translation at stage " + String(RenderingDeviceCommons::SHADER_STAGE_NAMES[stage]) + " failed.");

		Vector<uint8_t> blob_copy;
		blob_copy.resize(dxil_blob.size);
		memcpy(blob_copy.ptrw(), dxil_blob.data, dxil_blob.size);
		blob_finish(&dxil_blob);
		r_dxil_blobs.insert(stage, blob_copy);
	}

	return true;
}

bool RenderingShaderContainerD3D12::_convert_spirv_to_dxil(Span<ReflectShaderStage> p_spirv, HashMap<RenderingDeviceCommons::ShaderStage, Vector<uint8_t>> &r_dxil_blobs, Vector<RenderingDeviceCommons::ShaderStage> &r_stages, BitField<RenderingDeviceCommons::ShaderStage> &r_stages_processed) {
	r_dxil_blobs.clear();

	HashMap<int, nir_shader *> stages_nir_shaders;
	auto free_nir_shaders = [&]() {
		for (KeyValue<int, nir_shader *> &E : stages_nir_shaders) {
			ralloc_free(E.value);
		}
		stages_nir_shaders.clear();
	};

	// This structure must live as long as the shaders are alive.
	nir_shader_compiler_options compiler_options = {};
	const unsigned supported_bit_sizes = 16 | 32 | 64;
	dxil_get_nir_compiler_options(&compiler_options, shader_model_d3d_to_dxil(D3D_SHADER_MODEL(REQUIRED_SHADER_MODEL)), supported_bit_sizes, supported_bit_sizes);
	compiler_options.lower_base_vertex = false;

	// This is based on spirv2dxil.c. May need updates when it changes.
	// Also, this has to stay around until after linking.
	if (!_convert_spirv_to_nir(p_spirv, &compiler_options, stages_nir_shaders, r_stages, r_stages_processed)) {
		free_nir_shaders();
		return false;
	}

	if (!_convert_nir_to_dxil(stages_nir_shaders, r_stages_processed, r_dxil_blobs)) {
		free_nir_shaders();
		return false;
	}

	free_nir_shaders();
	return true;
}

bool RenderingShaderContainerD3D12::_generate_root_signature(BitField<RenderingDeviceCommons::ShaderStage> p_stages_processed) {
	// Root (push) constants.
	LocalVector<D3D12_ROOT_PARAMETER1> root_params;
	// GodotNext: d3d12_rt_pipelines (#121). has_root_constants(): a ray-tracing shader binds its declared push constants
	// whether or not its DXIL reads them.
	if (has_root_constants(reflection_data.pipeline_type, reflection_data.push_constant_size, reflection_data_d3d12.dxil_push_constant_stages)) {
		CD3DX12_ROOT_PARAMETER1 push_constant;
		push_constant.InitAsConstants(
				reflection_data.push_constant_size / sizeof(uint32_t),
				ROOT_CONSTANT_REGISTER,
				ROOT_CONSTANT_SPACE, // GodotNext: d3d12_gpu_based_validation (#272).
				stages_to_d3d12_visibility(reflection_data_d3d12.dxil_push_constant_stages));

		root_params.push_back(push_constant);
	}

	// NIR-DXIL runtime data.
	if (reflection_data_d3d12.nir_runtime_data_root_param_idx == 1) { // Set above to 1 when discovering runtime data is needed.
		// GodotNext: dxil_mesh_shaders (#122). Task and mesh stages read gl_NumWorkGroups from compute runtime data,
		// and a mesh pipeline denies vertex-shader root access.
		bool is_compute_or_mesh = (reflection_data.pipeline_type == RDC::PIPELINE_TYPE_COMPUTE) || p_stages_processed.has_flag(RDC::SHADER_STAGE_MESH_BIT);
		uint32_t runtime_data_size = (is_compute_or_mesh ? sizeof(dxil_spirv_compute_runtime_data) : sizeof(dxil_spirv_vertex_runtime_data));
		D3D12_SHADER_VISIBILITY visibility = (is_compute_or_mesh ? D3D12_SHADER_VISIBILITY_ALL : D3D12_SHADER_VISIBILITY_VERTEX);

		reflection_data_d3d12.nir_runtime_data_root_param_idx = root_params.size();
		CD3DX12_ROOT_PARAMETER1 nir_runtime_data;
		nir_runtime_data.InitAsConstants(
				runtime_data_size / sizeof(uint32_t),
				RUNTIME_DATA_REGISTER,
				ROOT_CONSTANT_SPACE, // GodotNext: d3d12_gpu_based_validation (#272).
				visibility);
		root_params.push_back(nir_runtime_data);
	}

	// Descriptor tables (up to two per uniform set, for resources and/or samplers).
	// These have to stay around until serialization!
	struct TraceableDescriptorTable {
		uint32_t stages_mask = {};
		Vector<D3D12_DESCRIPTOR_RANGE1> ranges;
		uint32_t set = UINT_MAX;
	};

	uint32_t binding_start = 0;
	Vector<TraceableDescriptorTable> resource_tables_maps;
	Vector<TraceableDescriptorTable> sampler_tables_maps;
	for (uint32_t i = 0; i < reflection_binding_set_uniforms_count.size(); i++) {
		bool first_resource_in_set = true;
		bool first_sampler_in_set = true;
		uint32_t uniform_count = reflection_binding_set_uniforms_count[i];
		for (uint32_t j = 0; j < uniform_count; j++) {
			const ReflectionBindingData &uniform = reflection_binding_set_uniforms_data[binding_start + j];
			ReflectionBindingDataD3D12 &uniform_d3d12 = reflection_binding_set_uniforms_data_d3d12.ptrw()[binding_start + j];
#ifdef DEV_ENABLED
			bool really_used = uniform_d3d12.dxil_stages != 0;
			bool anybody_home = (ResourceClass)(uniform_d3d12.resource_class) != RES_CLASS_INVALID || uniform_d3d12.has_sampler;
			DEV_ASSERT(anybody_home == really_used);
#endif

			// GodotNext: rd_bindless (#176). p_bindless: the range of a bindless table, whose descriptors
			// change while it is bound and need not all be valid, so they are volatile. It sits where
			// _remap_bindless_tables() moved the table. The table owns its heap range, so the range does not
			// count towards the set's descriptors.
			auto insert_range = [i](D3D12_DESCRIPTOR_RANGE_TYPE p_range_type,
										uint32_t p_num_descriptors,
										uint32_t p_dxil_register,
										uint32_t p_dxil_stages_mask,
										uint32_t &r_descriptor_offset,
										uint32_t &r_descriptor_count,
										bool &r_first_in_set,
										Vector<TraceableDescriptorTable> &r_tables,
										bool p_bindless) {
				r_descriptor_offset = r_descriptor_count;

				if (r_first_in_set) {
					r_tables.resize(r_tables.size() + 1);
					r_first_in_set = false;
				}

				TraceableDescriptorTable &table = r_tables.write[r_tables.size() - 1];
				DEV_ASSERT(table.set == UINT_MAX || table.set == i);

				table.stages_mask |= p_dxil_stages_mask;
				table.set = i;

				CD3DX12_DESCRIPTOR_RANGE1 range;

				// Due to the aliasing hack for SRV-UAV of different families,
				// we can be causing an unintended change of data (sometimes the validation layers catch it).
				D3D12_DESCRIPTOR_RANGE_FLAGS flags = D3D12_DESCRIPTOR_RANGE_FLAG_NONE;
				if (p_range_type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV || p_range_type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) {
					flags = D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
				} else if (p_range_type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
					flags = D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE;
				}

				if (p_bindless) {
					flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
					if (p_range_type != D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) {
						flags |= D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
					}
				}

				const uint32_t base_register = p_bindless ? BINDLESS_TABLE_REGISTER : p_dxil_register;
				const uint32_t space = p_bindless ? BINDLESS_TABLE_SPACE_BASE + i : 0;
				range.Init(p_range_type, p_num_descriptors, base_register, space, flags, r_descriptor_offset);
				if (!p_bindless) {
					r_descriptor_count += p_num_descriptors;
				}
				table.ranges.push_back(range);
			};

			D3D12_DESCRIPTOR_RANGE_TYPE range_type = (D3D12_DESCRIPTOR_RANGE_TYPE)UINT_MAX;
			bool has_sampler = false;
			uint32_t num_descriptors = 1;
			bool bindless = false; // GodotNext: rd_bindless (#176).

			switch (uniform.type) {
				case RDC::UNIFORM_TYPE_SAMPLER: {
					has_sampler = true;
					num_descriptors = uniform.length;
				} break;
				case RDC::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE: {
					range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
					has_sampler = true;
					num_descriptors = MAX(1u, uniform.length);
				} break;
				case RDC::UNIFORM_TYPE_TEXTURE: {
					range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
					num_descriptors = MAX(1u, uniform.length);
				} break;
				case RDC::UNIFORM_TYPE_IMAGE: {
					range_type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
					num_descriptors = MAX(1u, uniform.length);
				} break;
				case RDC::UNIFORM_TYPE_TEXTURE_BUFFER: {
					CRASH_NOW_MSG("Unimplemented!");
				} break;
				case RDC::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE_BUFFER: {
					CRASH_NOW_MSG("Unimplemented!");
				} break;
				case RDC::UNIFORM_TYPE_IMAGE_BUFFER: {
					CRASH_NOW_MSG("Unimplemented!");
				} break;
				case RDC::UNIFORM_TYPE_UNIFORM_BUFFER: {
					range_type = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
				} break;
				case RDC::UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC: {
					range_type = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
				} break;
				case RDC::UNIFORM_TYPE_STORAGE_BUFFER: {
					range_type = uniform.writable ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
				} break;
				case RDC::UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC: {
					range_type = uniform.writable ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
				} break;
				case RDC::UNIFORM_TYPE_INPUT_ATTACHMENT: {
					range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
				} break;
				// GodotNext: dxil_toolchain (#123). A RaytracingAccelerationStructure is an SRV (nir_to_dxil
				// declares it as a raw SRV). Only shaders built with the GodotNext Mesa NIR library get here.
				case RDC::UNIFORM_TYPE_ACCELERATION_STRUCTURE: {
					range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
				} break;
				// GodotNext: rd_bindless (#176). The table is the set's only binding, so its range is the set's
				// whole descriptor table. Storage buffers in a table are read-only (SRVs).
				case RDC::UNIFORM_TYPE_BINDLESS_TABLE: {
					bindless = true;
					if (uniform.length == RDC::UNIFORM_TYPE_SAMPLER) {
						has_sampler = true;
						num_descriptors = BINDLESS_SAMPLER_RANGE_SIZE;
					} else {
						range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
						num_descriptors = BINDLESS_RESOURCE_RANGE_SIZE;
					}
				} break;
				default: {
					DEV_ASSERT(false);
				}
			}

			uint32_t dxil_register = i * GODOT_NIR_DESCRIPTOR_SET_MULTIPLIER + uniform.binding * GODOT_NIR_BINDING_MULTIPLIER;
			if (range_type != (D3D12_DESCRIPTOR_RANGE_TYPE)UINT_MAX) {
				// Dynamic buffers are converted to root descriptors to prevent copying descriptors during command recording.
				// Out of bounds accesses are not a concern because that's already undefined behavior on Vulkan.
				if (uniform.type == RDC::UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC || uniform.type == RDC::UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC) {
					CD3DX12_ROOT_PARAMETER1 root_param = {};
					D3D12_SHADER_VISIBILITY visibility = stages_to_d3d12_visibility(uniform.stages);
					// GodotNext: d3d12_gpu_based_validation (#272). Where _remap_dynamic_buffers() moved it.
					const uint32_t root_register = uniform.binding;
					const uint32_t root_space = DYNAMIC_BUFFER_SPACE_BASE + i;

					switch (range_type) {
						case D3D12_DESCRIPTOR_RANGE_TYPE_CBV: {
							root_param.InitAsConstantBufferView(root_register, root_space, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE, visibility);
						} break;
						case D3D12_DESCRIPTOR_RANGE_TYPE_SRV: {
							root_param.InitAsShaderResourceView(root_register, root_space, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE, visibility);
						} break;
						case D3D12_DESCRIPTOR_RANGE_TYPE_UAV: {
							root_param.InitAsUnorderedAccessView(root_register, root_space, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE, visibility);
						} break;
						default: {
							DEV_ASSERT(false && "Unrecognized range type.");
						} break;
					}
					// GodotNext: d3d12_rt_pipelines (#121). A ray-tracing pipeline binds its layout-defining shader's
					// root signature for the stages of all its shaders, and _remove_unused_resources() drops the
					// buffers a stage does not read, so none of this shader's stages may have reported the buffer's
					// class. The driver sets a root descriptor by that class, so it is the root parameter's.
					if (reflection_data.pipeline_type == RDC::PIPELINE_TYPE_RAYTRACING && (ResourceClass)uniform_d3d12.resource_class == RES_CLASS_INVALID) {
						uniform_d3d12.resource_class = range_type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV ? RES_CLASS_CBV : (range_type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV ? RES_CLASS_SRV : RES_CLASS_UAV);
					}

					uniform_d3d12.root_param_idx = root_params.size();
					root_params.push_back(root_param);
				} else {
					insert_range(
							range_type,
							num_descriptors,
							dxil_register,
							uniform.stages,
							uniform_d3d12.resource_descriptor_offset,
							reflection_binding_set_data_d3d12.ptrw()[i].resource_descriptor_count,
							first_resource_in_set,
							resource_tables_maps,
							bindless);
				}
			}

			if (has_sampler) {
				insert_range(
						D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER,
						num_descriptors,
						dxil_register,
						uniform.stages,
						uniform_d3d12.sampler_descriptor_offset,
						reflection_binding_set_data_d3d12.ptrw()[i].sampler_descriptor_count,
						first_sampler_in_set,
						sampler_tables_maps,
						bindless);
			}
		}

		binding_start += uniform_count;
	}

	for (const TraceableDescriptorTable &table : resource_tables_maps) {
		CD3DX12_ROOT_PARAMETER1 root_table = {};
		root_table.InitAsDescriptorTable(table.ranges.size(), table.ranges.ptr(), stages_to_d3d12_visibility(table.stages_mask));
		reflection_binding_set_data_d3d12.ptrw()[table.set].resource_root_param_idx = root_params.size();
		root_params.push_back(root_table);
	}

	for (const TraceableDescriptorTable &table : sampler_tables_maps) {
		CD3DX12_ROOT_PARAMETER1 root_table = {};
		root_table.InitAsDescriptorTable(table.ranges.size(), table.ranges.ptr(), stages_to_d3d12_visibility(table.stages_mask));
		reflection_binding_set_data_d3d12.ptrw()[table.set].sampler_root_param_idx = root_params.size();
		root_params.push_back(root_table);
	}

	CD3DX12_VERSIONED_ROOT_SIGNATURE_DESC root_sig_desc = {};
	D3D12_ROOT_SIGNATURE_FLAGS root_sig_flags =
			D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
			D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
			D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS;

	if (!p_stages_processed.has_flag(RenderingDeviceCommons::SHADER_STAGE_VERTEX_BIT)) {
		root_sig_flags |= D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS;
	}

	if (!p_stages_processed.has_flag(RenderingDeviceCommons::SHADER_STAGE_FRAGMENT_BIT)) {
		root_sig_flags |= D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS;
	}

	if (reflection_data.vertex_input_mask) {
		root_sig_flags |= D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
	}

	if (reflection_data.has_physical_storage_buffer_addresses) {
		root_sig_flags |= D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
	}

	root_sig_desc.Init_1_1(root_params.size(), root_params.ptr(), 0, nullptr, root_sig_flags);

	// Create and store the root signature and its CRC32.
	ID3DBlob *error_blob = nullptr;
	ID3DBlob *root_sig_blob = nullptr;
	HRESULT res = D3DX12SerializeVersionedRootSignature(HMODULE(lib_d3d12), &root_sig_desc, D3D_ROOT_SIGNATURE_VERSION_1_1, &root_sig_blob, &error_blob);
	if (SUCCEEDED(res)) {
		root_signature_bytes.resize(root_sig_blob->GetBufferSize());
		memcpy(root_signature_bytes.ptrw(), root_sig_blob->GetBufferPointer(), root_sig_blob->GetBufferSize());

		root_signature_crc = crc32(0, nullptr, 0);
		root_signature_crc = crc32(root_signature_crc, (const Bytef *)root_sig_blob->GetBufferPointer(), root_sig_blob->GetBufferSize());

		return true;
	} else {
		if (root_sig_blob != nullptr) {
			root_sig_blob->Release();
		}

		String error_string;
		if (error_blob != nullptr) {
			error_string = vformat("Serialization of root signature failed with error 0x%08ux and the following message:\n%s", uint32_t(res), String::ascii(Span((char *)error_blob->GetBufferPointer(), error_blob->GetBufferSize())));
			error_blob->Release();
		} else {
			error_string = vformat("Serialization of root signature failed with error 0x%08ux", uint32_t(res));
		}

		ERR_FAIL_V_MSG(false, error_string);
	}
}

void RenderingShaderContainerD3D12::_nir_report_resource(uint32_t p_register, uint32_t p_space, uint32_t p_dxil_type, void *p_data) {
	const GodotNirCallbackUserData &user_data = *(GodotNirCallbackUserData *)p_data;

	// Types based on Mesa's dxil_container.h.
	static const uint32_t DXIL_RES_SAMPLER = 1;
	static const ResourceClass DXIL_TYPE_TO_CLASS[] = {
		RES_CLASS_INVALID, // DXIL_RES_INVALID
		RES_CLASS_INVALID, // DXIL_RES_SAMPLER
		RES_CLASS_CBV, // DXIL_RES_CBV
		RES_CLASS_SRV, // DXIL_RES_SRV_TYPED
		RES_CLASS_SRV, // DXIL_RES_SRV_RAW
		RES_CLASS_SRV, // DXIL_RES_SRV_STRUCTURED
		RES_CLASS_UAV, // DXIL_RES_UAV_TYPED
		RES_CLASS_UAV, // DXIL_RES_UAV_RAW
		RES_CLASS_UAV, // DXIL_RES_UAV_STRUCTURED
		RES_CLASS_INVALID, // DXIL_RES_UAV_STRUCTURED_WITH_COUNTER
	};

	DEV_ASSERT(p_dxil_type < ARRAY_SIZE(DXIL_TYPE_TO_CLASS));
	ResourceClass resource_class = DXIL_TYPE_TO_CLASS[p_dxil_type];

	// GodotNext: d3d12_gpu_based_validation (#272). Root constants are in ROOT_CONSTANT_SPACE, and dynamic
	// buffers in spaces of their own (see _remap_dynamic_buffers()).
	if (p_register == ROOT_CONSTANT_REGISTER && p_space == ROOT_CONSTANT_SPACE) {
		DEV_ASSERT(resource_class == RES_CLASS_CBV);
		user_data.container->reflection_data_d3d12.dxil_push_constant_stages |= (1 << user_data.stage);
	} else if (p_register == RUNTIME_DATA_REGISTER && p_space == ROOT_CONSTANT_SPACE) {
		DEV_ASSERT(resource_class == RES_CLASS_CBV);
		user_data.container->reflection_data_d3d12.nir_runtime_data_root_param_idx = 1; // Temporary, to be determined later.
	} else if (p_register == SHADER_RECORD_REGISTER && p_space == ROOT_CONSTANT_SPACE) {
		// GodotNext: d3d12_rt_pipelines (#121). The shader record: a local root signature binds it, not this shader's
		// root signature (see RaytracingStageDataD3D12::record_size).
		DEV_ASSERT(resource_class == RES_CLASS_CBV);
	} else {
		uint32_t set = p_register / GODOT_NIR_DESCRIPTOR_SET_MULTIPLIER;
		uint32_t binding = (p_register % GODOT_NIR_DESCRIPTOR_SET_MULTIPLIER) / GODOT_NIR_BINDING_MULTIPLIER;
		// GodotNext: d3d12_gpu_based_validation (#272). A dynamic buffer, moved by _remap_dynamic_buffers(),
		// or a bindless table (#176), moved by _remap_bindless_tables(). Both use the set's space.
		static_assert(BINDLESS_TABLE_SPACE_BASE == DYNAMIC_BUFFER_SPACE_BASE);
		if (p_space != 0) {
			DEV_ASSERT(p_space >= DYNAMIC_BUFFER_SPACE_BASE && p_space < DYNAMIC_BUFFER_SPACE_BASE + RenderingDeviceCommons::MAX_UNIFORM_SETS);
			set = p_space - DYNAMIC_BUFFER_SPACE_BASE;
			binding = p_register;
		}

		DEV_ASSERT(set < (uint32_t)user_data.container->reflection_binding_set_uniforms_count.size());

		uint32_t binding_start = 0;
		for (uint32_t i = 0; i < set; i++) {
			binding_start += user_data.container->reflection_binding_set_uniforms_count[i];
		}

		[[maybe_unused]] bool found = false;
		for (uint32_t i = 0; i < user_data.container->reflection_binding_set_uniforms_count[set]; i++) {
			const ReflectionBindingData &uniform = user_data.container->reflection_binding_set_uniforms_data[binding_start + i];
			ReflectionBindingDataD3D12 &uniform_d3d12 = user_data.container->reflection_binding_set_uniforms_data_d3d12.ptrw()[binding_start + i];
			if (uniform.binding != binding) {
				continue;
			}

			uniform_d3d12.dxil_stages |= (1 << user_data.stage);
			if (resource_class != RES_CLASS_INVALID) {
				DEV_ASSERT(uniform_d3d12.resource_class == (uint32_t)RES_CLASS_INVALID || uniform_d3d12.resource_class == (uint32_t)resource_class);
				uniform_d3d12.resource_class = resource_class;
			} else if (p_dxil_type == DXIL_RES_SAMPLER) {
				uniform_d3d12.has_sampler = (uint32_t)true;
			} else {
				DEV_ASSERT(false && "Unknown resource class.");
			}
			found = true;
		}

		DEV_ASSERT(found);
	}
}

void RenderingShaderContainerD3D12::_nir_report_sc_bit_offset(uint32_t p_sc_id, uint64_t p_bit_offset, void *p_data) {
	const GodotNirCallbackUserData &user_data = *(GodotNirCallbackUserData *)p_data;
	[[maybe_unused]] bool found = false;
	for (int64_t i = 0; i < user_data.container->reflection_specialization_data.size(); i++) {
		const ReflectionSpecializationData &sc = user_data.container->reflection_specialization_data[i];
		ReflectionSpecializationDataD3D12 &sc_d3d12 = user_data.container->reflection_specialization_data_d3d12.ptrw()[i];
		if (sc.constant_id != p_sc_id) {
			continue;
		}

		uint32_t offset_idx = SHADER_STAGES_BIT_OFFSET_INDICES[user_data.stage];
		DEV_ASSERT(sc_d3d12.stages_bit_offsets[offset_idx] == 0);
		sc_d3d12.stages_bit_offsets[offset_idx] = p_bit_offset;
		found = true;
		break;
	}

	DEV_ASSERT(found);
}

void RenderingShaderContainerD3D12::_nir_report_bitcode_bit_offset(uint64_t p_bit_offset, void *p_data) {
	DEV_ASSERT(p_bit_offset % 8 == 0);

	const GodotNirCallbackUserData &user_data = *(GodotNirCallbackUserData *)p_data;
	uint32_t offset_idx = SHADER_STAGES_BIT_OFFSET_INDICES[user_data.stage];
	for (int64_t i = 0; i < user_data.container->reflection_specialization_data.size(); i++) {
		ReflectionSpecializationDataD3D12 &sc_d3d12 = user_data.container->reflection_specialization_data_d3d12.ptrw()[i];
		if (sc_d3d12.stages_bit_offsets[offset_idx] == 0) {
			// This SC has been optimized out from this stage.
			continue;
		}

		sc_d3d12.stages_bit_offsets[offset_idx] += p_bit_offset;
	}
}

#ifdef DEBUG_ENABLED
// GodotNext: dxil_toolchain (#123). Debug-only DXIL validation. With GODOT_D3D12_DXIL_VALIDATE=1, every DXIL blob a
// container compiles goes through IDxcValidator (Mesa's dxil_validator wrapper) before it is signed. dxil.dll is
// loaded at run time from the installed Windows SDK, or else from the DLL search path; it is never shipped with
// the engine or committed. Builds without DEBUG_ENABLED have none of this code, and every build keeps
// NO_DXIL_VALIDATION in the nir_to_dxil options.
namespace {
struct DXILValidatorState {
	Mutex mutex;
	bool load_attempted = false;
	dxil_validator *validator = nullptr;
	// A second wrapper, used only to disassemble DXIL (RenderingShaderContainerD3D12::disassemble_dxil()) while
	// validation is off.
	bool disassembler_load_attempted = false;
	dxil_validator *disassembler = nullptr;
	SafeNumeric<uint32_t> validated_count;
	SafeNumeric<uint32_t> failed_count;
};

DXILValidatorState &dxil_validator_state() {
	static DXILValidatorState state;
	return state;
}

bool dxil_validation_requested() {
	static const bool requested = OS::get_singleton()->get_environment("GODOT_D3D12_DXIL_VALIDATE") == "1";
	return requested;
}

// The newest <KitsRoot10>\bin\<version>\<arch> folder of the Windows SDK that has dxil.dll, or an empty string.
String find_windows_sdk_dxil_dir() {
	WCHAR root[MAX_PATH] = {};
	DWORD root_size = sizeof(root);
	if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots", L"KitsRoot10", RRF_RT_REG_SZ, nullptr, root, &root_size) != ERROR_SUCCESS) {
		root_size = sizeof(root);
		if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots", L"KitsRoot10", RRF_RT_REG_SZ | RRF_SUBKEY_WOW6432KEY, nullptr, root, &root_size) != ERROR_SUCCESS) {
			return String();
		}
	}

	const String arch = Engine::get_singleton()->get_architecture_name();
	const String arch_dir = arch == "arm64" ? "arm64" : (arch == "x86_32" ? "x86" : "x64");
	const String bin_dir = String::utf16((const char16_t *)root).replace_char('\\', '/').path_join("bin");
	PackedStringArray versions = DirAccess::get_directories_at(bin_dir);
	versions.sort_custom<NaturalNoCaseComparator>();
	for (int64_t i = versions.size() - 1; i >= 0; i--) {
		const String dir = bin_dir.path_join(versions[i]).path_join(arch_dir);
		if (versions[i].begins_with("10.") && FileAccess::exists(dir.path_join("dxil.dll"))) {
			return dir;
		}
	}
	return String();
}

// Loads dxil.dll and dxcompiler.dll of the newest Windows SDK by full path, so the LoadLibrary("DXIL.dll") and
// LoadLibrary("dxcompiler.dll") inside Mesa's wrapper resolve to the SDK modules. dxcompiler.dll is optional for
// validation: Mesa uses it only to turn validator errors into text, and to disassemble.
void load_windows_sdk_dxil_modules() {
	const String sdk_dir = find_windows_sdk_dxil_dir();
	if (!sdk_dir.is_empty()) {
		LoadLibraryW((LPCWSTR)sdk_dir.path_join("dxil.dll").replace_char('/', '\\').utf16().get_data());
		LoadLibraryW((LPCWSTR)sdk_dir.path_join("dxcompiler.dll").replace_char('/', '\\').utf16().get_data());
	}
}

void dxil_validator_load(DXILValidatorState &r_state) {
	r_state.load_attempted = true;

	load_windows_sdk_dxil_modules();
	r_state.validator = dxil_create_validator(nullptr);
	ERR_FAIL_NULL_MSG(r_state.validator, "GODOT_D3D12_DXIL_VALIDATE=1 is set, but dxil.dll could not be loaded from the Windows SDK or the DLL search path. DXIL validation is off.");

	WCHAR module_path[MAX_PATH] = {};
	HMODULE module = GetModuleHandleW(L"dxil.dll");
	if (module != nullptr) {
		GetModuleFileNameW(module, module_path, MAX_PATH);
	}
	const String module_name = String::utf16((const char16_t *)module_path);
	const uint32_t version = dxil_get_validator_version(r_state.validator);

	// With NO_DXIL_VALIDATION, nir_to_dxil tags every module for the newest validator it can write for
	// (dxil_validator_max_capable_version, 1.8 in Mesa 25.3.1), and an older validator rejects that tag on every
	// blob. Validation keeps NO_DXIL_VALIDATION, so that the DXIL it checks is the DXIL that ships.
	if (version < uint32_t(DXIL_VALIDATOR_1_8)) {
		dxil_destroy_validator(r_state.validator);
		r_state.validator = nullptr;
		ERR_FAIL_MSG(vformat("GODOT_D3D12_DXIL_VALIDATE=1 is set, but \"%s\" is DXIL validator %d.%d, and the DXIL this build writes needs validator 1.8 or later. Install a newer Windows SDK. DXIL validation is off.", module_name, version >> 16, version & 0xffff));
	}

	print_line(vformat("D3D12: DXIL validation is on (GODOT_D3D12_DXIL_VALIDATE=1): validator %d.%d from \"%s\".", version >> 16, version & 0xffff, module_name));
}

// Returns false only when the validator is loaded and rejects the blob.
bool dxil_validate_blob(const CharString &p_shader_name, RenderingDeviceCommons::ShaderStage p_stage, const Vector<uint8_t> &p_blob) {
	DXILValidatorState &state = dxil_validator_state();
	MutexLock lock(state.mutex);
	if (!state.load_attempted) {
		dxil_validator_load(state);
	}
	if (state.validator == nullptr) {
		return true;
	}

	// The validator may edit the blob in place (it signs it), so it gets a copy.
	Vector<uint8_t> blob = p_blob;
	char *error = nullptr;
	const uint32_t validated = state.validated_count.increment();
	const bool valid = dxil_validate_module(state.validator, blob.ptrw(), blob.size(), &error);
	if (!valid) {
		const uint32_t failed = state.failed_count.increment();
		const String message = error != nullptr ? String::utf8(error).strip_edges() : String("(no message: dxcompiler.dll was not found)");
		ERR_PRINT(vformat("DXIL validation failed for shader '%s', stage %s (failure %d, after %d validated blobs):\n%s", String::utf8(p_shader_name.get_data()), RenderingDeviceCommons::SHADER_STAGE_NAMES[p_stage], failed, validated, message));
	}
	if (error != nullptr) {
		ralloc_free(error);
	}
	return valid;
}
} //namespace
#endif // DEBUG_ENABLED
#endif // NIR_ENABLED

void RenderingShaderContainerD3D12::_set_from_shader_reflection_post(const ReflectShader &p_shader) {
	reflection_binding_set_data_d3d12.resize(reflection_binding_set_uniforms_count.size());
	reflection_binding_set_uniforms_data_d3d12.resize(reflection_binding_set_uniforms_data.size());
	reflection_specialization_data_d3d12.resize(reflection_specialization_data.size());

	// Sort bindings inside each uniform set. This guarantees the root signature will be generated in the correct order.
	SortArray<ReflectionBindingData> sorter;
	uint32_t binding_start = 0;
	for (uint32_t i = 0; i < reflection_binding_set_uniforms_count.size(); i++) {
		uint32_t uniform_count = reflection_binding_set_uniforms_count[i];
		if (uniform_count > 0) {
			sorter.sort(&reflection_binding_set_uniforms_data.ptrw()[binding_start], uniform_count);
			binding_start += uniform_count;
		}
	}
}

bool RenderingShaderContainerD3D12::_set_code_from_spirv(const ReflectShader &p_shader) {
#if NIR_ENABLED
	// GodotNext: rd_mesh_shaders (#178), dxil_mesh_shaders (#122). Only the GodotNext Mesa NIR library 25.3.1-gn4 or
	// later translates task and mesh stages to DXIL; older libraries refuse them here with one named error.
	const bool uses_mesh_stages = p_shader.stages_bits.has_flag(RDC::SHADER_STAGE_TASK_BIT) || p_shader.stages_bits.has_flag(RDC::SHADER_STAGE_MESH_BIT);
	ERR_FAIL_COND_V_MSG(uses_mesh_stages && !is_mesh_shading_supported(), false,
			vformat("Shader '%s' has task or mesh shader stages. Direct3D 12 compiles it only with the GodotNext Mesa NIR library (label 25.3.1-gn4 or later), and this build links %s.", String::utf8(shader_name.get_data()), is_raytracing_supported() ? vformat("label %s", get_mesa_label()) : String("the upstream library")));
	// GodotNext: rd_atomics64 (#175). Only the GodotNext Mesa NIR library 25.3.1-gn5 or later emits Shader Model 6.6
	// 64-bit integer atomics; older libraries refuse them here with one named error.
	ERR_FAIL_COND_V_MSG(p_shader.int64_atomics != 0 && !is_int64_atomics_supported(), false,
			vformat("Shader '%s' uses 64-bit integer atomics. Direct3D 12 compiles it only with the GodotNext Mesa NIR library (label 25.3.1-gn5 or later), and this build links %s.", String::utf8(shader_name.get_data()), is_raytracing_supported() ? vformat("label %s", get_mesa_label()) : String("the upstream library")));
	// GodotNext: dxil_mesh_shaders (#122). gl_NumWorkGroups in a task or mesh stage reads the group counts of the draw
	// from the NIR runtime data root constants (HLSL has no such system value). Behind a task stage, the mesh stage's
	// counts are the task stage's EmitMeshTasksEXT() arguments, which only the GPU knows, so that read is refused.
	if (p_shader.stages_bits.has_flag(RDC::SHADER_STAGE_TASK_BIT)) {
		for (const ReflectShaderStage &stage : p_shader.shader_stages) {
			ERR_FAIL_COND_V_MSG(stage.shader_stage == RDC::SHADER_STAGE_MESH && spirv_decorates_builtin(stage.spirv(), SPIRV_BUILTIN_NUM_WORKGROUPS), false,
					vformat("Shader '%s' reads gl_NumWorkGroups in a mesh shader that follows a task shader, which Direct3D 12 cannot provide. Pass the counts in the task payload instead.", String::utf8(shader_name.get_data())));
		}
	}
	// GodotNext: dxil_mesh_shaders (#122). Direct3D 12 has no draw index in task and mesh stages: Mesa reads gl_DrawID
	// from the vertex layout of the NIR runtime data, but these stages get the compute layout, and indirect mesh draws
	// (D3D12_DISPATCH_MESH_ARGUMENTS records) carry no index. Mesh shaders there output lines or triangles only
	// (outputtopology "line" or "triangle"), so layout(points) out is refused too.
	if (uses_mesh_stages) {
		for (const ReflectShaderStage &stage : p_shader.shader_stages) {
			const bool task_or_mesh = stage.shader_stage == RDC::SHADER_STAGE_TASK || stage.shader_stage == RDC::SHADER_STAGE_MESH;
			ERR_FAIL_COND_V_MSG(task_or_mesh && spirv_decorates_builtin(stage.spirv(), SPIRV_BUILTIN_DRAW_INDEX), false,
					vformat("Shader '%s' reads gl_DrawID in a %s shader, which Direct3D 12 cannot provide. Pass the draw index in a push constant or a buffer instead.", String::utf8(shader_name.get_data()), stage.shader_stage == RDC::SHADER_STAGE_TASK ? "task" : "mesh"));
			ERR_FAIL_COND_V_MSG(stage.shader_stage == RDC::SHADER_STAGE_MESH && spirv_declares_execution_mode(stage.spirv(), SPIRV_EXECUTION_MODE_OUTPUT_POINTS), false,
					vformat("Shader '%s' has a mesh shader that outputs points (layout(points) out), which Direct3D 12 does not support: its mesh shaders output lines or triangles.", String::utf8(shader_name.get_data())));
		}
	}

#ifndef NIR_RAYTRACING_ENABLED
	// GodotNext: dxil_toolchain (#123). The upstream Mesa NIR library has no RayQueryKHR or RayTracingKHR, so these
	// shaders are refused with one error here instead of failing inside Mesa.
	const bool uses_raytracing_stages = p_shader.pipeline_type == RDC::PIPELINE_TYPE_RAYTRACING;
	ERR_FAIL_COND_V_MSG(uses_raytracing_stages || p_shader.has_ray_query, false,
			vformat("Shader '%s' uses %s. Direct3D 12 compiles it only with the GodotNext Mesa NIR library (label 25.3.1-gn2 or later), and this build links the upstream library.", String::utf8(shader_name.get_data()), uses_raytracing_stages ? "ray-tracing stages" : "ray query"));
#endif

	const LocalVector<ReflectShaderStage> &p_spirv = p_shader.shader_stages;
	reflection_data_d3d12.nir_runtime_data_root_param_idx = UINT32_MAX;
	// GodotNext: d3d12_rt_pipelines (#121). Filled while the ray-tracing stages are translated.
	for (RaytracingStageDataD3D12 &stage_data : raytracing_stage_data_d3d12) {
		stage_data = RaytracingStageDataD3D12();
	}
	has_raytracing_stage_data = true;
	base_instance_native = p_shader.base_instance_native; // GodotNext: rd_indirect_count (#177)

	for (int64_t i = 0; i < reflection_specialization_data.size(); i++) {
		DEV_ASSERT(reflection_specialization_data[i].constant_id < (sizeof(reflection_data_d3d12.spirv_specialization_constants_ids_mask) * 8) && "Constant IDs with values above 31 are not supported.");
		reflection_data_d3d12.spirv_specialization_constants_ids_mask |= (1 << reflection_specialization_data[i].constant_id);
	}

	// Translate SPIR-V shaders to DXIL, and collect shader info from the new representation.
	HashMap<RenderingDeviceCommons::ShaderStage, Vector<uint8_t>> dxil_blobs;
	Vector<RenderingDeviceCommons::ShaderStage> stages;
	BitField<RenderingDeviceCommons::ShaderStage> stages_processed = {};
	if (!_convert_spirv_to_dxil(p_spirv, dxil_blobs, stages, stages_processed)) {
		return false;
	}

	// Patch with default values of specialization constants.
	DEV_ASSERT(reflection_specialization_data.size() == reflection_specialization_data_d3d12.size());
	for (int32_t i = 0; i < reflection_specialization_data.size(); i++) {
		const ReflectionSpecializationData &sc = reflection_specialization_data[i];
		const ReflectionSpecializationDataD3D12 &sc_d3d12 = reflection_specialization_data_d3d12[i];
		RenderingDXIL::patch_specialization_constant((RenderingDeviceCommons::PipelineSpecializationConstantType)(sc.type), &sc.int_value, sc_d3d12.stages_bit_offsets, dxil_blobs, true);
	}

	// Sign.
	uint32_t shader_index = 0;
	for (KeyValue<RenderingDeviceCommons::ShaderStage, Vector<uint8_t>> &E : dxil_blobs) {
#ifdef DEBUG_ENABLED
		// GodotNext: dxil_toolchain (#123).
		if (dxil_validation_requested()) {
			dxil_validate_blob(shader_name, E.key, E.value);
		}
#endif
		RenderingDXIL::sign_bytecode(E.key, E.value);
	}

	// Store compressed DXIL blobs as the shaders.
	shaders.resize(p_spirv.size());
	for (int64_t i = 0; i < shaders.size(); i++) {
		const PackedByteArray &dxil_bytes = dxil_blobs[stages[i]];
		RenderingShaderContainer::Shader &shader = shaders.ptrw()[i];
		uint32_t compressed_size = 0;
		shader.shader_stage = stages[i];
		shader.code_decompressed_size = dxil_bytes.size();
		shader.code_compressed_bytes.resize(dxil_bytes.size());

		bool compressed = compress_code(dxil_bytes.ptr(), dxil_bytes.size(), shader.code_compressed_bytes.ptrw(), &compressed_size, &shader.code_compression_flags);
		ERR_FAIL_COND_V_MSG(!compressed, false, vformat("Failed to compress native code to native for SPIR-V #%d.", shader_index));

		shader.code_compressed_bytes.resize(compressed_size);
	}

	if (!_generate_root_signature(stages_processed)) {
		return false;
	}

	return true;
#else
	ERR_FAIL_V_MSG(false, "Shader compilation is not supported at runtime without NIR.");
#endif
}

RenderingShaderContainerD3D12::RenderingShaderContainerD3D12() {
	// Default empty constructor.
}

RenderingShaderContainerD3D12::RenderingShaderContainerD3D12(void *p_lib_d3d12) {
	lib_d3d12 = p_lib_d3d12;
}

// GodotNext: dxil_toolchain (#123). drivers/d3d12/SCsub defines NIR_RAYTRACING_ENABLED and GODOTNEXT_MESA_LABEL
// when the Mesa NIR library it links carries a godotnext-mesa.txt label.
bool RenderingShaderContainerD3D12::is_raytracing_supported() {
#ifdef NIR_RAYTRACING_ENABLED
	return true;
#else
	return false;
#endif
}

const char *RenderingShaderContainerD3D12::get_mesa_label() {
#ifdef GODOTNEXT_MESA_LABEL
	return GODOTNEXT_MESA_LABEL;
#else
	return "";
#endif
}

// GodotNext: dxil_atomics (#279). drivers/d3d12/SCsub defines NIR_ATOMICS_WITHOUT_READNONE for 25.3.1-gn3 and later.
bool RenderingShaderContainerD3D12::declares_atomics_without_readnone() {
#ifdef NIR_ATOMICS_WITHOUT_READNONE
	return true;
#else
	return false;
#endif
}

// GodotNext: dxil_nonuniform (#293). drivers/d3d12/SCsub defines NIR_NONUNIFORM_RESOURCE_INDEX for 25.3.1-gn4 and later.
bool RenderingShaderContainerD3D12::marks_non_uniform_resource_indices() {
#ifdef NIR_NONUNIFORM_RESOURCE_INDEX
	return true;
#else
	return false;
#endif
}

// GodotNext: dxil_nonuniform (#293), rd_atomics64 (#175), dxil_uav_lib (#309).
uint32_t RenderingShaderContainerD3D12::get_library_format_version() {
	if (uses_scalar_uav_lib_handles()) {
		return FORMAT_VERSION_SCALAR_UAV_LIB_HANDLES;
	}
	if (is_int64_atomics_supported()) {
		return FORMAT_VERSION_INT64_ATOMICS;
	}
	if (marks_non_uniform_resource_indices()) {
		return FORMAT_VERSION_NON_UNIFORM_RESOURCE_INDEX;
	}
	return declares_atomics_without_readnone() ? FORMAT_VERSION_ATOMICS_WITHOUT_READNONE : FORMAT_VERSION;
}

// GodotNext: dxil_mesh_shaders (#122). drivers/d3d12/SCsub defines NIR_MESH_SHADERS_ENABLED for 25.3.1-gn4 and later.
bool RenderingShaderContainerD3D12::is_mesh_shading_supported() {
#ifdef NIR_MESH_SHADERS_ENABLED
	return true;
#else
	return false;
#endif
}

// GodotNext: rd_atomics64 (#175). drivers/d3d12/SCsub defines NIR_INT64_ATOMICS_ENABLED for 25.3.1-gn5 and later.
bool RenderingShaderContainerD3D12::is_int64_atomics_supported() {
#ifdef NIR_INT64_ATOMICS_ENABLED
	return true;
#else
	return false;
#endif
}

// GodotNext: dxil_uav_lib (#309). drivers/d3d12/SCsub defines NIR_SCALAR_UAV_LIB_HANDLES for 25.3.1-gn6 and later.
bool RenderingShaderContainerD3D12::uses_scalar_uav_lib_handles() {
#ifdef NIR_SCALAR_UAV_LIB_HANDLES
	return true;
#else
	return false;
#endif
}

// GodotNext: dxil_toolchain (#123).
RenderingShaderContainerD3D12::DXILValidationStats RenderingShaderContainerD3D12::get_dxil_validation_stats() {
	DXILValidationStats stats;
#if NIR_ENABLED && defined(DEBUG_ENABLED)
	stats.requested = dxil_validation_requested();
	if (stats.requested) {
		DXILValidatorState &state = dxil_validator_state();
		MutexLock lock(state.mutex);
		if (!state.load_attempted) {
			dxil_validator_load(state);
		}
		stats.active = state.validator != nullptr;
		stats.validated = state.validated_count.get();
		stats.failed = state.failed_count.get();
	}
#endif
	return stats;
}

bool RenderingShaderContainerD3D12::validate_dxil(const String &p_shader_name, RenderingDeviceCommons::ShaderStage p_stage, const Vector<uint8_t> &p_dxil) {
#if NIR_ENABLED && defined(DEBUG_ENABLED)
	if (dxil_validation_requested()) {
		return dxil_validate_blob(p_shader_name.utf8(), p_stage, p_dxil);
	}
#endif
	return true;
}

String RenderingShaderContainerD3D12::disassemble_dxil(const Vector<uint8_t> &p_dxil, String *r_error) {
#if NIR_ENABLED && defined(DEBUG_ENABLED)
	DXILValidatorState &state = dxil_validator_state();
	MutexLock lock(state.mutex);
	dxil_validator *wrapper = state.validator;
	if (wrapper == nullptr) {
		if (!state.disassembler_load_attempted) {
			state.disassembler_load_attempted = true;
			load_windows_sdk_dxil_modules();
			state.disassembler = dxil_create_validator(nullptr);
		}
		wrapper = state.disassembler;
	}
	if (wrapper == nullptr) {
		if (r_error != nullptr) {
			*r_error = "dxil.dll could not be loaded from the Windows SDK or the DLL search path.";
		}
		return String();
	}

	Vector<uint8_t> blob = p_dxil;
	char *text = dxil_disasm_module(wrapper, blob.ptrw(), blob.size());
	if (text == nullptr) {
		if (r_error != nullptr) {
			*r_error = "dxcompiler.dll from the Windows SDK did not disassemble the DXIL (it is missing, or IDxcCompiler::Disassemble failed).";
		}
		return String();
	}
	const String disassembly = String::utf8(text);
	ralloc_free(text);
	return disassembly;
#else
	if (r_error != nullptr) {
		*r_error = "DXIL disassembly needs a build with DEBUG_ENABLED.";
	}
	return String();
#endif
}

RenderingShaderContainerD3D12::ShaderReflectionD3D12 RenderingShaderContainerD3D12::get_shader_reflection_d3d12() const {
	ShaderReflectionD3D12 reflection;
	reflection.spirv_specialization_constants_ids_mask = reflection_data_d3d12.spirv_specialization_constants_ids_mask;
	reflection.dxil_push_constant_stages = reflection_data_d3d12.dxil_push_constant_stages;
	reflection.nir_runtime_data_root_param_idx = reflection_data_d3d12.nir_runtime_data_root_param_idx;
	reflection.reflection_binding_sets_d3d12 = reflection_binding_set_data_d3d12;
	reflection.reflection_specialization_data_d3d12 = reflection_specialization_data_d3d12;
	reflection.root_signature_bytes = root_signature_bytes;
	reflection.root_signature_crc = root_signature_crc;
	// GodotNext: d3d12_rt_pipelines (#121)
	memcpy(reflection.raytracing_stages, raytracing_stage_data_d3d12, sizeof(raytracing_stage_data_d3d12));
	reflection.has_raytracing_stage_data = has_raytracing_stage_data;

	// Transform data vector into a vector of vectors that's easier to user.
	uint32_t uniform_index = 0;
	reflection.reflection_binding_set_uniforms_d3d12.resize(reflection_binding_set_uniforms_count.size());
	for (int64_t i = 0; i < reflection.reflection_binding_set_uniforms_d3d12.size(); i++) {
		Vector<ReflectionBindingDataD3D12> &uniforms = reflection.reflection_binding_set_uniforms_d3d12.ptrw()[i];
		uniforms.resize(reflection_binding_set_uniforms_count[i]);
		for (int64_t j = 0; j < uniforms.size(); j++) {
			uniforms.ptrw()[j] = reflection_binding_set_uniforms_data_d3d12[uniform_index];
			uniform_index++;
		}
	}

	return reflection;
}

// RenderingShaderContainerFormatD3D12

void RenderingShaderContainerFormatD3D12::set_lib_d3d12(void *p_lib_d3d12) {
	lib_d3d12 = p_lib_d3d12;
}

Ref<RenderingShaderContainer> RenderingShaderContainerFormatD3D12::create_container() const {
	return memnew(RenderingShaderContainerD3D12(lib_d3d12));
}

RenderingDeviceCommons::ShaderLanguageVersion RenderingShaderContainerFormatD3D12::get_shader_language_version() const {
	// NIR-DXIL is Vulkan 1.1-conformant.
	return SHADER_LANGUAGE_VULKAN_VERSION_1_1;
}

RenderingDeviceCommons::ShaderSpirvVersion RenderingShaderContainerFormatD3D12::get_shader_spirv_version(ShaderStage p_stage) const {
	// The SPIR-V part of Mesa supports 1.6, but:
	// - SPIRV-Reflect won't be able to parse the compute workgroup size.
	// - We want to play it safe with NIR-DXIL.
	return SHADER_SPIRV_VERSION_1_5;
}

// GodotNext: d3d12_dxr (#118)
bool RenderingShaderContainerFormatD3D12::supports_acceleration_structures() const {
	return RenderingShaderContainerD3D12::is_raytracing_supported();
}

// GodotNext: dxil_mesh_shaders (#122)
bool RenderingShaderContainerFormatD3D12::supports_mesh_shaders() const {
	return RenderingShaderContainerD3D12::is_mesh_shading_supported();
}

// GodotNext: rd_atomics64 (#175)
bool RenderingShaderContainerFormatD3D12::supports_image_int64_atomics() const {
	return RenderingShaderContainerD3D12::is_int64_atomics_supported();
}

bool RenderingShaderContainerFormatD3D12::supports_buffer_int64_atomics() const {
	return RenderingShaderContainerD3D12::is_int64_atomics_supported();
}

RenderingShaderContainerFormatD3D12::RenderingShaderContainerFormatD3D12() {
	glsl_type_singleton_init_or_ref();
}

RenderingShaderContainerFormatD3D12::~RenderingShaderContainerFormatD3D12() {
#if NIR_ENABLED && defined(DEBUG_ENABLED)
	// GodotNext: dxil_toolchain (#123). The totals since the process started.
	if (dxil_validation_requested()) {
		const DXILValidatorState &state = dxil_validator_state();
		print_line(vformat("D3D12: DXIL validation checked %d blobs; %d failed.", state.validated_count.get(), state.failed_count.get()));
	}
#endif
	glsl_type_singleton_decref();
}

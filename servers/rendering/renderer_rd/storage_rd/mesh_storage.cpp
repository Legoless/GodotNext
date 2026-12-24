/**************************************************************************/
/*  mesh_storage.cpp                                                      */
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

#include "mesh_storage.h"

// GodotNext: nextgi_rt_arena
#include "core/config/project_settings.h"
#include "core/io/resource_format_ngm.h"
#include "servers/rendering/renderer_rd/environment/next_gi_rt_scene.h"
#include "servers/rendering/renderer_rd/forward_clustered/nextgeo_vsm.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"
// GodotNext: nextgi_hit_groups (#130)
#include "servers/rendering/renderer_rd/environment/next_gi_hit_materials.h"
#include "servers/rendering/renderer_viewport.h"
#include "servers/rendering/rendering_server.h"
#include "servers/rendering/rendering_server_globals.h"
#include "servers/rendering/rendering_server_types.h"

using namespace RendererRD;

MeshStorage *MeshStorage::singleton = nullptr;

MeshStorage *MeshStorage::get_singleton() {
	return singleton;
}

MeshStorage::MeshStorage() :
		sdf_atlas(uint32_t(GLOBAL_GET("rendering/global_illumination/mesh_sdf/pool_size_mb"))) {
	singleton = this;
	sdf_runtime_generate = bool(GLOBAL_GET("rendering/global_illumination/mesh_sdf/runtime_generate"));
	sdf_keep_when_hwrt = bool(GLOBAL_GET("rendering/global_illumination/mesh_sdf/keep_when_hwrt"));

	// GodotNext: nextgi_rt_arena
	nextgi_rt_max_error = float(GLOBAL_GET("rendering/global_illumination/nextgi/rt_max_error"));
	// GodotNext: ps_swrt_trace (#186, #188). debug/deny_ray_query takes ray query away, as on a GPU
	// without it: no RT arena, but the CPU copies stay for the SRC and runtime mesh SDFs.
	const bool nextgi_project_enabled = bool(GLOBAL_GET("rendering/global_illumination/nextgi/enabled"));
	nextgi_has_ray_query = nextgi_device_has_ray_query(RD::get_singleton() != nullptr && RD::get_singleton()->has_feature(RD::SUPPORTS_RAY_QUERY), bool(GLOBAL_GET("rendering/global_illumination/nextgi/debug/deny_ray_query")));
	nextgi_rt_enabled = nextgi_rt_should_enable(nextgi_project_enabled, nextgi_has_ray_query);
	nextgi_cpu_geometry_enabled = nextgi_rt_keep_cpu_geometry(nextgi_project_enabled, nextgi_has_ray_query);

	default_rd_storage_buffer = RD::get_singleton()->storage_buffer_create(sizeof(uint32_t) * 4);
	default_rt_arena_buffer = RD::get_singleton()->storage_buffer_create(sizeof(uint32_t) * 4);

	//default rd buffers
	{
		Vector<uint8_t> buffer;
		{
			buffer.resize(sizeof(float) * 3);
			{
				uint8_t *w = buffer.ptrw();
				float *fptr = reinterpret_cast<float *>(w);
				fptr[0] = 0.0;
				fptr[1] = 0.0;
				fptr[2] = 0.0;
			}
			mesh_default_rd_buffers[DEFAULT_RD_BUFFER_VERTEX] = RD::get_singleton()->vertex_buffer_create(buffer.size(), buffer);
		}

		{ //normal
			buffer.resize(sizeof(float) * 3);
			{
				uint8_t *w = buffer.ptrw();
				float *fptr = reinterpret_cast<float *>(w);
				fptr[0] = 1.0;
				fptr[1] = 0.0;
				fptr[2] = 0.0;
			}
			mesh_default_rd_buffers[DEFAULT_RD_BUFFER_NORMAL] = RD::get_singleton()->vertex_buffer_create(buffer.size(), buffer);
		}

		{ //tangent
			buffer.resize(sizeof(float) * 4);
			{
				uint8_t *w = buffer.ptrw();
				float *fptr = reinterpret_cast<float *>(w);
				fptr[0] = 1.0;
				fptr[1] = 0.0;
				fptr[2] = 0.0;
				fptr[3] = 0.0;
			}
			mesh_default_rd_buffers[DEFAULT_RD_BUFFER_TANGENT] = RD::get_singleton()->vertex_buffer_create(buffer.size(), buffer);
		}

		{ //color
			buffer.resize(sizeof(float) * 4);
			{
				uint8_t *w = buffer.ptrw();
				float *fptr = reinterpret_cast<float *>(w);
				fptr[0] = 1.0;
				fptr[1] = 1.0;
				fptr[2] = 1.0;
				fptr[3] = 1.0;
			}
			mesh_default_rd_buffers[DEFAULT_RD_BUFFER_COLOR] = RD::get_singleton()->vertex_buffer_create(buffer.size(), buffer);
		}

		{ //tex uv 1
			buffer.resize(sizeof(float) * 2);
			{
				uint8_t *w = buffer.ptrw();
				float *fptr = reinterpret_cast<float *>(w);
				fptr[0] = 0.0;
				fptr[1] = 0.0;
			}
			mesh_default_rd_buffers[DEFAULT_RD_BUFFER_TEX_UV] = RD::get_singleton()->vertex_buffer_create(buffer.size(), buffer);
		}
		{ //tex uv 2
			buffer.resize(sizeof(float) * 2);
			{
				uint8_t *w = buffer.ptrw();
				float *fptr = reinterpret_cast<float *>(w);
				fptr[0] = 0.0;
				fptr[1] = 0.0;
			}
			mesh_default_rd_buffers[DEFAULT_RD_BUFFER_TEX_UV2] = RD::get_singleton()->vertex_buffer_create(buffer.size(), buffer);
		}

		for (int i = 0; i < RSE::ARRAY_CUSTOM_COUNT; i++) {
			buffer.resize(sizeof(float) * 4);
			{
				uint8_t *w = buffer.ptrw();
				float *fptr = reinterpret_cast<float *>(w);
				fptr[0] = 0.0;
				fptr[1] = 0.0;
				fptr[2] = 0.0;
				fptr[3] = 0.0;
			}
			mesh_default_rd_buffers[DEFAULT_RD_BUFFER_CUSTOM0 + i] = RD::get_singleton()->vertex_buffer_create(buffer.size(), buffer);
		}

		{ //bones
			buffer.resize(sizeof(uint32_t) * 4);
			{
				uint8_t *w = buffer.ptrw();
				uint32_t *fptr = reinterpret_cast<uint32_t *>(w);
				fptr[0] = 0;
				fptr[1] = 0;
				fptr[2] = 0;
				fptr[3] = 0;
			}
			mesh_default_rd_buffers[DEFAULT_RD_BUFFER_BONES] = RD::get_singleton()->vertex_buffer_create(buffer.size(), buffer);
		}

		{ //weights
			buffer.resize(sizeof(float) * 4);
			{
				uint8_t *w = buffer.ptrw();
				float *fptr = reinterpret_cast<float *>(w);
				fptr[0] = 0.0;
				fptr[1] = 0.0;
				fptr[2] = 0.0;
				fptr[3] = 0.0;
			}
			mesh_default_rd_buffers[DEFAULT_RD_BUFFER_WEIGHTS] = RD::get_singleton()->vertex_buffer_create(buffer.size(), buffer);
		}
	}

	{
		Vector<String> skeleton_modes;
		skeleton_modes.push_back("\n#define MODE_2D\n");
		skeleton_modes.push_back("");

		skeleton_shader.shader.initialize(skeleton_modes);
		skeleton_shader.version = skeleton_shader.shader.version_create();
		for (int i = 0; i < SkeletonShader::SHADER_MODE_MAX; i++) {
			skeleton_shader.version_shader[i] = skeleton_shader.shader.version_get_shader(skeleton_shader.version, i);
			skeleton_shader.pipeline[i] = RD::get_singleton()->compute_pipeline_create(skeleton_shader.version_shader[i]);
			// GodotNext: nextgi_skinned_actors (#59). Same shader, with the posed RT-arena write enabled.
			RD::PipelineSpecializationConstant write_arena;
			write_arena.type = RD::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_BOOL;
			write_arena.constant_id = 0;
			write_arena.bool_value = true;
			skeleton_shader.pipeline_rt[i] = RD::get_singleton()->compute_pipeline_create(skeleton_shader.version_shader[i], Vector<RD::PipelineSpecializationConstant>({ write_arena }));
		}

		{
			Vector<RD::Uniform> uniforms;
			{
				RD::Uniform u;
				u.binding = 0;
				u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
				u.append_id(default_rd_storage_buffer);
				uniforms.push_back(u);
			}
			skeleton_shader.default_skeleton_uniform_set = RD::get_singleton()->uniform_set_create(uniforms, skeleton_shader.version_shader[0], SkeletonShader::UNIFORM_SET_SKELETON);
		}
	}
}

MeshStorage::~MeshStorage() {
	for (SDFJobState &state : sdf_jobs) {
		WorkerThreadPool::get_singleton()->wait_for_task_completion(state.task);
		memdelete(state.job);
	}
	sdf_jobs.clear();
	sdf_pending.clear();
	sdf_atlas.free_all();
	sdf_baked.clear();

	//def buffers
	for (int i = 0; i < DEFAULT_RD_BUFFER_MAX; i++) {
		RD::get_singleton()->free_rid(mesh_default_rd_buffers[i]);
	}

	skeleton_shader.shader.version_free(skeleton_shader.version);

	RD::get_singleton()->free_rid(default_rd_storage_buffer);
	RD::get_singleton()->free_rid(default_rt_arena_buffer);

	// GodotNext: nextgi_rt_arena
	_mesh_nextgi_rt_clear_chunk_table();
	for (const NextGIRTChunk &chunk : nextgi_rt_chunks) {
		if (chunk.buffer.is_valid()) {
			RD::get_singleton()->free_rid(chunk.buffer);
		}
	}
	nextgi_rt_chunks.clear();
	if (nextgi_rt_chunk_address_buffer.is_valid()) {
		RD::get_singleton()->free_rid(nextgi_rt_chunk_address_buffer);
	}

	singleton = nullptr;
}

bool MeshStorage::free(RID p_rid) {
	if (owns_mesh(p_rid)) {
		mesh_free(p_rid);
		return true;
	} else if (owns_mesh_instance(p_rid)) {
		mesh_instance_free(p_rid);
		return true;
	} else if (owns_multimesh(p_rid)) {
		multimesh_free(p_rid);
		return true;
	} else if (owns_skeleton(p_rid)) {
		skeleton_free(p_rid);
		return true;
	}

	return false;
}

/* MESH API */

RID MeshStorage::mesh_allocate() {
	return mesh_owner.allocate_rid();
}

void MeshStorage::mesh_initialize(RID p_rid) {
	mesh_owner.initialize_rid(p_rid, Mesh());
}

void MeshStorage::mesh_set_distance_field(RID p_mesh, const Ref<MeshDistanceField> &p_field) {
	// GodotNext: ps_mesh_sdf_atlas (#185). Register the baked field; a null
	// field releases the mesh's pool slots.
	sdf_pending.erase(p_mesh);
	if (p_field.is_valid()) {
		if (sdf_atlas.register_mesh(p_mesh, p_field)) {
			sdf_baked.insert(p_mesh);
		}
	} else {
		sdf_atlas.unregister_mesh(p_mesh);
		sdf_baked.erase(p_mesh);
	}
}

void MeshStorage::mesh_update_sdf() {
	_poll_sdf_jobs();
}

void MeshStorage::_sdf_build_task(void *p_userdata) {
	SDFJob *job = static_cast<SDFJob *>(p_userdata);
	MeshSDFData data;
	if (MeshSDFBuilder::build(job->faces, job->settings, data) == OK && data.is_valid()) {
		Ref<MeshDistanceField> field;
		field.instantiate();
		field->set_data(data);
		job->result = field;
	}
	job->done.set();
}

void MeshStorage::_poll_sdf_jobs() {
	// Start jobs for meshes whose surfaces settled since the last frame.
	if (!sdf_pending.is_empty()) {
		LocalVector<RID> pending;
		for (const RID &mesh_rid : sdf_pending) {
			pending.push_back(mesh_rid);
		}
		sdf_pending.clear();
		for (const RID &mesh_rid : pending) {
			Mesh *mesh = mesh_owner.get_or_null(mesh_rid);
			if (mesh == nullptr || sdf_baked.has(mesh_rid) || sdf_atlas.has_mesh(mesh_rid)) {
				continue;
			}
			SDFJob *job = memnew(SDFJob);
			job->mesh = mesh_rid;
			for (uint32_t surface = 0; surface < mesh->surface_count; surface++) {
				const Mesh::Surface *s = mesh->surfaces[surface];
				const uint32_t vertex_count = uint32_t(s->rt_cpu_positions.size() / 3);
				if (vertex_count == 0 || s->rt_cpu_indices.is_empty()) {
					continue;
				}
				for (uint32_t index = 0; index + 2 < s->rt_cpu_indices.size(); index += 3) {
					const uint32_t i0 = s->rt_cpu_indices[index];
					const uint32_t i1 = s->rt_cpu_indices[index + 1];
					const uint32_t i2 = s->rt_cpu_indices[index + 2];
					if (i0 >= vertex_count || i1 >= vertex_count || i2 >= vertex_count) {
						continue;
					}
					job->faces.push_back(Face3(
							Vector3(s->rt_cpu_positions[i0 * 3], s->rt_cpu_positions[i0 * 3 + 1], s->rt_cpu_positions[i0 * 3 + 2]),
							Vector3(s->rt_cpu_positions[i1 * 3], s->rt_cpu_positions[i1 * 3 + 1], s->rt_cpu_positions[i1 * 3 + 2]),
							Vector3(s->rt_cpu_positions[i2 * 3], s->rt_cpu_positions[i2 * 3 + 1], s->rt_cpu_positions[i2 * 3 + 2])));
				}
			}
			if (job->faces.is_empty()) {
				memdelete(job);
				continue;
			}
			job->settings.voxels_per_meter = float(GLOBAL_GET("rendering/global_illumination/mesh_sdf/voxels_per_meter"));
			SDFJobState state;
			state.job = job;
			state.task = WorkerThreadPool::get_singleton()->add_native_task(&MeshStorage::_sdf_build_task, job, false, "Mesh SDF");
			sdf_jobs.push_back(state);
		}
	}

	// Upload completed fields on the main thread.
	for (int index = int(sdf_jobs.size()) - 1; index >= 0; index--) {
		SDFJobState &state = sdf_jobs[index];
		if (!state.job->done.is_set()) {
			continue;
		}
		WorkerThreadPool::get_singleton()->wait_for_task_completion(state.task);
		SDFJob *job = state.job;
		if (job->result.is_valid() && mesh_owner.owns(job->mesh) && !sdf_baked.has(job->mesh)) {
			if (sdf_atlas.register_mesh(job->mesh, job->result)) {
				sdf_baked.insert(job->mesh);
			}
		}
		memdelete(job);
		sdf_jobs.remove_at(index);
	}
}

void MeshStorage::mesh_free(RID p_rid) {
	if (RSG::virtual_mesh_storage != nullptr && RSG::virtual_mesh_storage->mesh_has_virtual_geometry(p_rid)) {
		RSG::virtual_mesh_storage->mesh_clear_virtual_geometry(p_rid, RenderingServerTypes::VIRTUAL_GEOMETRY_CLEAR_NONE);
	}
	if (Mesh *m = mesh_owner.get_or_null(p_rid)) {
		_mesh_clear_virtual_proxies(m);
	}
	mesh_clear(p_rid);
	mesh_set_shadow_mesh(p_rid, RID());
	Mesh *mesh = mesh_owner.get_or_null(p_rid);
	ERR_FAIL_NULL(mesh);

	mesh->dependency.deleted_notify(p_rid);
	if (mesh->instances.size()) {
		ERR_PRINT("deleting mesh with active instances");
	}
	if (mesh->shadow_owners.size()) {
		for (Mesh *E : mesh->shadow_owners) {
			Mesh *shadow_owner = E;
			shadow_owner->shadow_mesh = RID();
			shadow_owner->dependency.changed_notify(Dependency::DEPENDENCY_CHANGED_MESH);
		}
	}
	mesh_owner.free(p_rid);
}

void MeshStorage::mesh_set_blend_shape_count(RID p_mesh, int p_blend_shape_count) {
	ERR_FAIL_COND(p_blend_shape_count < 0);

	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL(mesh);

	ERR_FAIL_COND(mesh->surface_count > 0); //surfaces already exist

	mesh->blend_shape_count = p_blend_shape_count;
}

/// Returns stride
void MeshStorage::mesh_add_surface(RID p_mesh, const RenderingServerTypes::SurfaceData &p_surface) {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL(mesh);

	ERR_FAIL_COND(mesh->surface_count == RSE::MAX_MESH_SURFACES);

#ifdef DEBUG_ENABLED
	//do a validation, to catch errors first
	{
		uint32_t stride = 0;
		uint32_t attrib_stride = 0;
		uint32_t skin_stride = 0;

		for (int i = 0; i < RSE::ARRAY_WEIGHTS; i++) {
			if ((p_surface.format & (1ULL << i))) {
				switch (i) {
					case RSE::ARRAY_VERTEX: {
						if ((p_surface.format & RSE::ARRAY_FLAG_USE_2D_VERTICES) || (p_surface.format & RSE::ARRAY_FLAG_COMPRESS_ATTRIBUTES)) {
							stride += sizeof(float) * 2;
						} else {
							stride += sizeof(float) * 3;
						}

					} break;
					case RSE::ARRAY_NORMAL: {
						stride += sizeof(uint16_t) * 2;

					} break;
					case RSE::ARRAY_TANGENT: {
						if (!(p_surface.format & RSE::ARRAY_FLAG_COMPRESS_ATTRIBUTES)) {
							stride += sizeof(uint16_t) * 2;
						}
					} break;
					case RSE::ARRAY_COLOR: {
						attrib_stride += sizeof(uint32_t);
					} break;
					case RSE::ARRAY_TEX_UV: {
						if (p_surface.format & RSE::ARRAY_FLAG_COMPRESS_ATTRIBUTES) {
							attrib_stride += sizeof(uint16_t) * 2;
						} else {
							attrib_stride += sizeof(float) * 2;
						}

					} break;
					case RSE::ARRAY_TEX_UV2: {
						if (p_surface.format & RSE::ARRAY_FLAG_COMPRESS_ATTRIBUTES) {
							attrib_stride += sizeof(uint16_t) * 2;
						} else {
							attrib_stride += sizeof(float) * 2;
						}

					} break;
					case RSE::ARRAY_CUSTOM0:
					case RSE::ARRAY_CUSTOM1:
					case RSE::ARRAY_CUSTOM2:
					case RSE::ARRAY_CUSTOM3: {
						int idx = i - RSE::ARRAY_CUSTOM0;
						const uint32_t fmt_shift[RSE::ARRAY_CUSTOM_COUNT] = { RSE::ARRAY_FORMAT_CUSTOM0_SHIFT, RSE::ARRAY_FORMAT_CUSTOM1_SHIFT, RSE::ARRAY_FORMAT_CUSTOM2_SHIFT, RSE::ARRAY_FORMAT_CUSTOM3_SHIFT };
						uint32_t fmt = (p_surface.format >> fmt_shift[idx]) & RSE::ARRAY_FORMAT_CUSTOM_MASK;
						const uint32_t fmtsize[RSE::ARRAY_CUSTOM_MAX] = { 4, 4, 4, 8, 4, 8, 12, 16 };
						attrib_stride += fmtsize[fmt];

					} break;
					case RSE::ARRAY_WEIGHTS:
					case RSE::ARRAY_BONES: {
						//uses a separate array
						bool use_8 = p_surface.format & RSE::ARRAY_FLAG_USE_8_BONE_WEIGHTS;
						skin_stride += sizeof(int16_t) * (use_8 ? 16 : 8);
					} break;
				}
			}
		}

		int expected_size = stride * p_surface.vertex_count;
		ERR_FAIL_COND_MSG(expected_size != p_surface.vertex_data.size(), "Size of vertex data provided (" + itos(p_surface.vertex_data.size()) + ") does not match expected (" + itos(expected_size) + ")");

		int bs_expected_size = expected_size * mesh->blend_shape_count;

		ERR_FAIL_COND_MSG(bs_expected_size != p_surface.blend_shape_data.size(), "Size of blend shape data provided (" + itos(p_surface.blend_shape_data.size()) + ") does not match expected (" + itos(bs_expected_size) + ")");

		int expected_attrib_size = attrib_stride * p_surface.vertex_count;
		ERR_FAIL_COND_MSG(expected_attrib_size != p_surface.attribute_data.size(), "Size of attribute data provided (" + itos(p_surface.attribute_data.size()) + ") does not match expected (" + itos(expected_attrib_size) + ")");

		if ((p_surface.format & RSE::ARRAY_FORMAT_WEIGHTS) && (p_surface.format & RSE::ARRAY_FORMAT_BONES)) {
			expected_size = skin_stride * p_surface.vertex_count;
			ERR_FAIL_COND_MSG(expected_size != p_surface.skin_data.size(), "Size of skin data provided (" + itos(p_surface.skin_data.size()) + ") does not match expected (" + itos(expected_size) + ")");
		}
	}

#endif

	uint64_t surface_version = p_surface.format & (uint64_t(RSE::ARRAY_FLAG_FORMAT_VERSION_MASK) << RSE::ARRAY_FLAG_FORMAT_VERSION_SHIFT);
	RenderingServerTypes::SurfaceData new_surface = p_surface;
#ifdef DISABLE_DEPRECATED

	ERR_FAIL_COND_MSG(surface_version != RSE::ARRAY_FLAG_FORMAT_CURRENT_VERSION, "Surface version provided (" + itos(int(surface_version >> RSE::ARRAY_FLAG_FORMAT_VERSION_SHIFT)) + ") does not match current version (" + itos(RSE::ARRAY_FLAG_FORMAT_CURRENT_VERSION >> RSE::ARRAY_FLAG_FORMAT_VERSION_SHIFT) + ")");

#else

	if (surface_version != uint64_t(RSE::ARRAY_FLAG_FORMAT_CURRENT_VERSION)) {
		RS::get_singleton()->fix_surface_compatibility(new_surface);
		surface_version = new_surface.format & (RSE::ARRAY_FLAG_FORMAT_VERSION_MASK << RSE::ARRAY_FLAG_FORMAT_VERSION_SHIFT);
		ERR_FAIL_COND_MSG(surface_version != RSE::ARRAY_FLAG_FORMAT_CURRENT_VERSION,
				vformat("Surface version provided (%d) does not match current version (%d).",
						(surface_version >> RSE::ARRAY_FLAG_FORMAT_VERSION_SHIFT) & RSE::ARRAY_FLAG_FORMAT_VERSION_MASK,
						(RSE::ARRAY_FLAG_FORMAT_CURRENT_VERSION >> RSE::ARRAY_FLAG_FORMAT_VERSION_SHIFT) & RSE::ARRAY_FLAG_FORMAT_VERSION_MASK));
	}
#endif

	Mesh::Surface *s = memnew(Mesh::Surface);

	s->format = new_surface.format;
	s->primitive = new_surface.primitive;

	const bool use_as_storage = (new_surface.skin_data.size() || mesh->blend_shape_count > 0);
	const bool requested_storage_buffer = (new_surface.format & RSE::ARRAY_FLAG_USE_STORAGE_BUFFER);
	const BitField<RD::BufferCreationBits> as_storage_flag = (use_as_storage || requested_storage_buffer) ? RD::BUFFER_CREATION_AS_STORAGE_BIT : 0;
	const BitField<RD::BufferCreationBits> requested_storage_flag = requested_storage_buffer ? RD::BUFFER_CREATION_AS_STORAGE_BIT : 0;

	if (new_surface.vertex_data.size()) {
		// If we have an uncompressed surface that contains normals, but not tangents, we need to differentiate the array
		// from a compressed array in the shader. To do so, we allow the normal to read 4 components out of the buffer
		// But only give it 2 components per normal. So essentially, each vertex reads the next normal in normal.zw.
		// This allows us to avoid adding a shader permutation, and avoid passing dummy tangents. Since the stride is kept small
		// this should still be a net win for bandwidth.
		// If we do this, then the last normal will read past the end of the array. So we need to pad the array with dummy data.
		if (!(new_surface.format & RSE::ARRAY_FLAG_COMPRESS_ATTRIBUTES) && (new_surface.format & RSE::ARRAY_FORMAT_NORMAL) && !(new_surface.format & RSE::ARRAY_FORMAT_TANGENT)) {
			// Unfortunately, we need to copy the buffer, which is fine as doing a resize triggers a CoW anyway.
			Vector<uint8_t> new_vertex_data;
			new_vertex_data.resize_initialized(new_surface.vertex_data.size() + sizeof(uint16_t) * 2);
			memcpy(new_vertex_data.ptrw(), new_surface.vertex_data.ptr(), new_surface.vertex_data.size());
			s->vertex_buffer = RD::get_singleton()->vertex_buffer_create(new_vertex_data.size(), new_vertex_data, as_storage_flag);
			s->vertex_buffer_size = new_vertex_data.size();
		} else {
			s->vertex_buffer = RD::get_singleton()->vertex_buffer_create(new_surface.vertex_data.size(), new_surface.vertex_data, as_storage_flag);
			s->vertex_buffer_size = new_surface.vertex_data.size();
		}
	}

	if (new_surface.attribute_data.size()) {
		s->attribute_buffer = RD::get_singleton()->vertex_buffer_create(new_surface.attribute_data.size(), new_surface.attribute_data, requested_storage_flag);
		s->attribute_buffer_size = new_surface.attribute_data.size();
	}
	if (new_surface.skin_data.size()) {
		s->skin_buffer = RD::get_singleton()->vertex_buffer_create(new_surface.skin_data.size(), new_surface.skin_data, as_storage_flag);
		s->skin_buffer_size = new_surface.skin_data.size();
	}

	s->vertex_count = new_surface.vertex_count;

	if (new_surface.format & RSE::ARRAY_FORMAT_BONES) {
		mesh->has_bone_weights = true;
	}

	if (new_surface.index_count) {
		bool is_index_16 = new_surface.vertex_count <= 65536 && new_surface.vertex_count > 0;

		s->index_buffer = RD::get_singleton()->index_buffer_create(new_surface.index_count, is_index_16 ? RD::INDEX_BUFFER_FORMAT_UINT16 : RD::INDEX_BUFFER_FORMAT_UINT32, new_surface.index_data, false, requested_storage_flag);
		s->index_buffer_size = new_surface.index_data.size();
		s->index_count = new_surface.index_count;
		s->index_array = RD::get_singleton()->index_array_create(s->index_buffer, 0, s->index_count);
		if (new_surface.lods.size()) {
			s->lods = memnew_arr(Mesh::Surface::LOD, new_surface.lods.size());
			s->lod_count = new_surface.lods.size();

			for (int i = 0; i < new_surface.lods.size(); i++) {
				uint32_t indices = new_surface.lods[i].index_data.size() / (is_index_16 ? 2 : 4);
				s->lods[i].index_buffer = RD::get_singleton()->index_buffer_create(indices, is_index_16 ? RD::INDEX_BUFFER_FORMAT_UINT16 : RD::INDEX_BUFFER_FORMAT_UINT32, new_surface.lods[i].index_data);
				s->lods[i].index_buffer_size = new_surface.lods[i].index_data.size();
				s->lods[i].index_array = RD::get_singleton()->index_array_create(s->lods[i].index_buffer, 0, indices);
				s->lods[i].edge_length = new_surface.lods[i].edge_length;
				s->lods[i].index_count = indices;
			}
		}
	}

	ERR_FAIL_COND_MSG(!new_surface.index_count && !new_surface.vertex_count, "Meshes must contain a vertex array, an index array, or both");

	s->aabb = new_surface.aabb;
	s->bone_aabbs = new_surface.bone_aabbs; //only really useful for returning them.
	s->mesh_to_skeleton_xform = p_surface.mesh_to_skeleton_xform;

	s->uv_scale = new_surface.uv_scale;

	if (mesh->blend_shape_count > 0) {
		s->blend_shape_buffer = RD::get_singleton()->storage_buffer_create(new_surface.blend_shape_data.size(), new_surface.blend_shape_data);
		s->blend_shape_buffer_size = new_surface.blend_shape_data.size();
	}

	if (use_as_storage) {
		Vector<RD::Uniform> uniforms;
		{
			RD::Uniform u;
			u.binding = 0;
			u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			if (s->vertex_buffer.is_valid()) {
				u.append_id(s->vertex_buffer);
			} else {
				u.append_id(default_rd_storage_buffer);
			}
			uniforms.push_back(u);
		}
		{
			RD::Uniform u;
			u.binding = 1;
			u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			if (s->skin_buffer.is_valid()) {
				u.append_id(s->skin_buffer);
			} else {
				u.append_id(default_rd_storage_buffer);
			}
			uniforms.push_back(u);
		}
		{
			RD::Uniform u;
			u.binding = 2;
			u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			if (s->blend_shape_buffer.is_valid()) {
				u.append_id(s->blend_shape_buffer);
			} else {
				u.append_id(default_rd_storage_buffer);
			}
			uniforms.push_back(u);
		}

		s->uniform_set = RD::get_singleton()->uniform_set_create(uniforms, skeleton_shader.version_shader[0], SkeletonShader::UNIFORM_SET_SURFACE);
	}

	if (mesh->surface_count == 0) {
		mesh->aabb = new_surface.aabb;
	} else {
		mesh->aabb.merge_with(new_surface.aabb);
	}
	mesh->skeleton_aabb_version = 0;

	s->material = new_surface.material;

	mesh->surfaces = (Mesh::Surface **)memrealloc(mesh->surfaces, sizeof(Mesh::Surface *) * (mesh->surface_count + 1));
	mesh->surfaces[mesh->surface_count] = s;
	mesh->surface_count++;

	// GodotNext: nextgi_rt_arena
	_mesh_nextgi_rt_add_surface(p_mesh, mesh->surface_count - 1, mesh, s, new_surface);
	// GodotNext: ps_mesh_sdf_atlas (#185) / df_shadows (#214). Generate a runtime SDF one frame
	// later, once the mesh's surfaces have settled, whenever NextGI or mesh_sdf/generate needs SDFs.
	const bool want_runtime_sdf = sdf_runtime_generate && (nextgi_cpu_geometry_enabled || (ProjectSettings::get_singleton() != nullptr && bool(ProjectSettings::get_singleton()->get_setting_with_override("rendering/global_illumination/mesh_sdf/generate"))));
	if (want_runtime_sdf && !mesh->nextgi_skip_rt_arena && !sdf_baked.has(p_mesh)) {
		sdf_pending.insert(p_mesh);
	}

	for (MeshInstance *mi : mesh->instances) {
		_mesh_instance_add_surface(mi, mesh, mesh->surface_count - 1);
	}

	mesh->dependency.changed_notify(Dependency::DEPENDENCY_CHANGED_MESH);

	for (Mesh *E : mesh->shadow_owners) {
		Mesh *shadow_owner = E;
		shadow_owner->shadow_mesh = RID();
		shadow_owner->dependency.changed_notify(Dependency::DEPENDENCY_CHANGED_MESH);
	}

	mesh->material_cache.clear();
}

void MeshStorage::_mesh_surface_clear(Mesh *p_mesh, int p_surface) {
	Mesh::Surface &s = *p_mesh->surfaces[p_surface];

	// GodotNext: nextgi_hit_groups (#130)
	_mesh_nextgi_hit_free_attributes(&s);
	// GodotNext: nextgi_rt_arena
	if (s.rt_chunk != UINT32_MAX) {
		NextGIArenaAllocator::Allocation allocation;
		allocation.chunk = s.rt_chunk;
		allocation.offset = s.rt_vertex_offset;
		allocation.size = s.rt_allocation_size;
		nextgi_rt_allocator.free_range(allocation);
		s.rt_chunk = UINT32_MAX;
	}
	_mesh_nextgi_rt_clear_parts(p_mesh);
	p_mesh->nextgi_blas_dirty = true;

	if (s.vertex_buffer.is_valid()) {
		RD::get_singleton()->free_rid(s.vertex_buffer); // Clears arrays as dependency automatically, including all versions.
	}
	if (s.attribute_buffer.is_valid()) {
		RD::get_singleton()->free_rid(s.attribute_buffer);
	}
	if (s.skin_buffer.is_valid()) {
		RD::get_singleton()->free_rid(s.skin_buffer);
	}
	if (s.versions) {
		memfree(s.versions); // reallocs, so free with memfree.
	}

	if (s.index_buffer.is_valid()) {
		RD::get_singleton()->free_rid(s.index_buffer);
	}

	if (s.lod_count) {
		for (uint32_t j = 0; j < s.lod_count; j++) {
			RD::get_singleton()->free_rid(s.lods[j].index_buffer);
		}
		memdelete_arr(s.lods);
	}

	if (s.blend_shape_buffer.is_valid()) {
		RD::get_singleton()->free_rid(s.blend_shape_buffer);
	}

	memdelete(p_mesh->surfaces[p_surface]);
}

// GodotNext: nextgi_rt_arena
RID MeshStorage::_mesh_nextgi_rt_ensure_chunk(uint32_t p_chunk) {
	while (nextgi_rt_chunks.size() <= p_chunk) {
		NextGIRTChunk chunk;
		const BitField<RD::BufferCreationBits> creation_bits = RD::BUFFER_CREATION_DEVICE_ADDRESS_BIT | RD::BUFFER_CREATION_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT;
		chunk.buffer = RD::get_singleton()->storage_buffer_create(nextgi_rt_allocator.get_chunk_size(), Vector<uint8_t>(), 0, creation_bits);
		if (chunk.buffer.is_null()) {
			return RID();
		}
		chunk.device_address = RD::get_singleton()->buffer_get_device_address(chunk.buffer);
		nextgi_rt_chunks.push_back(chunk);
		_mesh_nextgi_rt_rebuild_chunk_address_buffer();
	}
	return nextgi_rt_chunks[p_chunk].buffer;
}

void MeshStorage::_mesh_nextgi_rt_rebuild_chunk_address_buffer() {
	_mesh_nextgi_rt_clear_chunk_table();
	Vector<uint8_t> data;
	data.resize(int64_t(nextgi_rt_chunks.size()) * sizeof(uint64_t));
	uint64_t *addresses = reinterpret_cast<uint64_t *>(data.ptrw());
	for (uint32_t i = 0; i < nextgi_rt_chunks.size(); i++) {
		addresses[i] = nextgi_rt_chunks[i].device_address; // One uvec2 per chunk.
	}
	if (nextgi_rt_chunk_address_buffer.is_valid()) {
		RD::get_singleton()->free_rid(nextgi_rt_chunk_address_buffer);
	}
	nextgi_rt_chunk_address_buffer = RD::get_singleton()->storage_buffer_create(data.size(), data);
}

void MeshStorage::_mesh_nextgi_rt_add_surface(RID p_mesh_rid, uint32_t p_surface_index, Mesh *p_mesh, Mesh::Surface *p_surface, const RenderingServerTypes::SurfaceData &p_surface_data) {
	// GodotNext: ps_swrt_trace (#186, #188) / df_shadows (#214). Keep the CPU triangle copy whenever
	// NextGI or runtime mesh SDF generation needs it; the RT arena upload below still needs nextgi_rt_enabled.
	const bool keep_cpu_for_sdf = sdf_runtime_generate && ProjectSettings::get_singleton() != nullptr && bool(ProjectSettings::get_singleton()->get_setting_with_override("rendering/global_illumination/mesh_sdf/generate"));
	if (!(nextgi_cpu_geometry_enabled || keep_cpu_for_sdf) || p_mesh->nextgi_skip_rt_arena) {
		return;
	}
	// GodotNext: nextgeo_nextgi (#77) & nextgeo_skinned_runtime (#160). Static virtual surfaces use the
	// VGD RT proxy directly; skinned virtual surfaces keep their bind-pose CPU copy and #59 posed RT slot.
	if (RSG::virtual_mesh_storage != nullptr && RSG::virtual_mesh_storage->mesh_surface_is_virtual(p_mesh_rid, p_surface_index) &&
			(p_surface_data.format & RSE::ARRAY_FORMAT_BONES) == 0) {
		return;
	}
	// Triangles with float32 positions always keep a CPU copy: the static arena and SRC cards
	// read it, and #59 uses it for the bind-pose cards and posed slots of skinned actors.
	if (p_surface_data.primitive != RSE::PRIMITIVE_TRIANGLES || (p_surface_data.format & RSE::ARRAY_FLAG_USE_2D_VERTICES)) {
		return;
	}
	// A skinned or blend-shaped surface only keeps the bind-pose copy; its geometry deforms.
	const bool arena_eligible = p_surface_data.skin_data.is_empty() && p_mesh->blend_shape_count == 0;

	const float eps_rt = nextgi_rt_compute_eps(float(p_surface_data.aabb.get_longest_axis_size()), nextgi_rt_max_error);
	const bool is_index_16 = p_surface_data.vertex_count <= 65536 && p_surface_data.vertex_count > 0;

	LocalVector<float> edge_lengths;
	edge_lengths.resize(uint32_t(p_surface_data.lods.size()));
	for (int i = 0; i < p_surface_data.lods.size(); i++) {
		edge_lengths[i] = p_surface_data.lods[i].edge_length;
	}
	const int lod = nextgi_rt_select_lod(edge_lengths.ptr(), edge_lengths.size(), eps_rt);
	const Vector<uint8_t> *index_data = &p_surface_data.index_data;
	uint32_t index_count = p_surface_data.index_count;
	float edge_length = 0.0f;
	if (lod >= 0) {
		index_data = &p_surface_data.lods[lod].index_data;
		index_count = uint32_t(index_data->size()) / (is_index_16 ? 2 : 4);
		edge_length = p_surface_data.lods[lod].edge_length;
	}

	if (!nextgi_rt_decode_positions(p_surface_data.format, p_surface_data.vertex_data, p_surface_data.vertex_count, p_surface_data.aabb, p_surface->rt_cpu_positions)) {
		return;
	}
	nextgi_rt_widen_indices(*index_data, index_count, is_index_16, p_surface_data.vertex_count, p_surface->rt_cpu_indices);
	// BLAS geometries need whole triangles.
	p_surface->rt_cpu_indices.resize(p_surface->rt_cpu_indices.size() / 3 * 3);
	if (p_surface->rt_cpu_indices.is_empty()) {
		p_surface->rt_cpu_positions.clear();
		return;
	}
	p_surface->rt_eps = eps_rt;
	p_surface->rt_edge_length = edge_length;
	// GodotNext: ps_swrt_trace (#186, #188). Without ray query only the CPU copy is kept.
	if (!nextgi_rt_enabled) {
		p_surface->rt_eligible = false;
		return;
	}
	if (!arena_eligible) {
		// GodotNext: nextgi_skinned_actors (#59). Deforming surfaces stay out of the static
		// arena; the bind-pose CPU copy serves the cards and the per-instance posed slots.
		// GodotNext: nextgi_skinned_alpha_shadows (#302). Bone-driven surfaces still carry a #130
		// attribute stream when streams are enabled, reusing their static-mesh UVs and attributes.
		p_surface->rt_eligible = false;
		p_surface->rt_skinned = (p_surface_data.format & RSE::ARRAY_FORMAT_BONES) != 0 && p_surface_data.vertex_count > 0;
		if (p_surface->rt_skinned) {
			p_surface->rt_vertex_count = p_surface_data.vertex_count;
			if (nextgi_hit_attributes_enabled) {
				_mesh_nextgi_hit_add_attributes(p_surface, p_surface_data);
			}
		}
		return;
	}
	// If the mesh already has a VGD attached (surface outside eligible_surface_mask), keep the P1a
	// CPU decode so nextgi_rt_plan_vgd_proxy can pack it lazily with the proxy part when needed.
	if (RSG::virtual_mesh_storage != nullptr && RSG::virtual_mesh_storage->mesh_has_virtual_geometry(p_mesh_rid)) {
		p_surface->rt_eligible = false;
		p_mesh->nextgi_proxy_uploaded = false;
		mesh_nextgi_sync_vgd_proxy(p_mesh_rid);
		return;
	}

	const uint64_t vertex_bytes = uint64_t(p_surface_data.vertex_count) * sizeof(float) * 3u;
	const uint64_t index_offset_in_allocation = (vertex_bytes + NEXTGI_RT_ALIGNMENT - 1u) & ~uint64_t(NEXTGI_RT_ALIGNMENT - 1u);
	const uint64_t index_bytes = uint64_t(p_surface->rt_cpu_indices.size()) * sizeof(uint32_t);
	const uint64_t total_bytes = index_offset_in_allocation + index_bytes;
	if (total_bytes > uint64_t(nextgi_rt_allocator.get_chunk_size())) {
		// Authored surfaces exceeding one RT arena chunk (for example multi-million-triangle NextGeo
		// meshes deserialized before set_virtual_geometry() attaches their compact VGD proxy) stay
		// out of the static RT arena without logging a chunk-overflow error. Drop the CPU copies as the
		// allocation-failure path below does.
		p_surface->rt_cpu_positions.clear();
		p_surface->rt_cpu_indices.clear();
		p_surface->rt_eligible = false;
		return;
	}
	const NextGIArenaAllocator::Allocation allocation = nextgi_rt_allocator.allocate(uint32_t(total_bytes));
	if (!allocation.is_valid()) {
		p_surface->rt_cpu_positions.clear();
		p_surface->rt_cpu_indices.clear();
		return;
	}
	const RID chunk_buffer = _mesh_nextgi_rt_ensure_chunk(allocation.chunk);
	if (chunk_buffer.is_null()) {
		nextgi_rt_allocator.free_range(allocation);
		p_surface->rt_cpu_positions.clear();
		p_surface->rt_cpu_indices.clear();
		return;
	}
	RD::get_singleton()->buffer_update(chunk_buffer, allocation.offset, uint32_t(vertex_bytes), p_surface->rt_cpu_positions.ptr());
	RD::get_singleton()->buffer_update(chunk_buffer, allocation.offset + uint32_t(index_offset_in_allocation), uint32_t(index_bytes), p_surface->rt_cpu_indices.ptr());

	p_surface->rt_chunk = allocation.chunk;
	p_surface->rt_vertex_offset = allocation.offset;
	p_surface->rt_vertex_count = p_surface_data.vertex_count;
	p_surface->rt_index_offset = allocation.offset + uint32_t(index_offset_in_allocation);
	p_surface->rt_index_count = uint32_t(p_surface->rt_cpu_indices.size());
	p_surface->rt_allocation_size = allocation.size;
	p_surface->rt_eligible = true;
	p_mesh->nextgi_blas_dirty = true;
	// GodotNext: nextgi_hit_groups (#130)
	if (nextgi_hit_attributes_enabled) {
		_mesh_nextgi_hit_add_attributes(p_surface, p_surface_data);
	}
}

// GodotNext: nextgi_hit_groups (#130). The stream is decoded through RenderingServer, so compressed and
// uncompressed surfaces give the same attributes, and placed in its own arena range.
void MeshStorage::_mesh_nextgi_hit_add_attributes(Mesh::Surface *p_surface, const RenderingServerTypes::SurfaceData &p_surface_data) {
	if (!nextgi_rt_surface_wants_hit_attributes(p_surface->rt_eligible, p_surface->rt_skinned) || p_surface->rt_attr_chunk != UINT32_MAX || p_surface->rt_vertex_count == 0 || RenderingServer::get_singleton() == nullptr) {
		return;
	}
	const uint64_t stream_bytes = uint64_t(NEXTGI_HIT_ATTRIBUTE_HEADER) + uint64_t(p_surface->rt_vertex_count) * uint64_t(NEXTGI_HIT_ATTRIBUTE_STRIDE);
	if (stream_bytes > uint64_t(nextgi_rt_allocator.get_chunk_size())) {
		return;
	}
	RenderingServerTypes::SurfaceData data;
	// Only the vertex attributes: no indices or skin arrays (skinned surfaces reuse static-mesh UVs/attributes, #302).
	data.format = p_surface_data.format & ~uint64_t(RSE::ARRAY_FORMAT_INDEX | RSE::ARRAY_FORMAT_BONES | RSE::ARRAY_FORMAT_WEIGHTS);
	data.primitive = p_surface_data.primitive;
	data.vertex_data = p_surface_data.vertex_data;
	data.attribute_data = p_surface_data.attribute_data;
	data.vertex_count = p_surface_data.vertex_count;
	data.aabb = p_surface_data.aabb;
	data.uv_scale = p_surface_data.uv_scale;
	const Array arrays = RenderingServer::get_singleton()->mesh_create_arrays_from_surface_data(data);
	if (!nextgi_hit_allocate_surface_stream(arrays, p_surface->rt_vertex_count, nextgi_rt_allocator, nextgi_hit_attribute_bytes, p_surface->rt_attr_chunk, p_surface->rt_attr_offset, p_surface->rt_attr_size, p_surface->rt_attr_cpu)) {
		return;
	}
	const RID chunk_buffer = _mesh_nextgi_rt_ensure_chunk(p_surface->rt_attr_chunk);
	if (chunk_buffer.is_null()) {
		nextgi_hit_free_surface_stream(nextgi_rt_allocator, nextgi_hit_attribute_bytes, p_surface->rt_attr_chunk, p_surface->rt_attr_offset, p_surface->rt_attr_size, p_surface->rt_attr_cpu);
		return;
	}
	RD::get_singleton()->buffer_update(chunk_buffer, p_surface->rt_attr_offset, uint32_t(p_surface->rt_attr_cpu.size()), p_surface->rt_attr_cpu.ptr());
}

void MeshStorage::_mesh_nextgi_hit_free_attributes(Mesh::Surface *p_surface) {
	nextgi_hit_free_surface_stream(nextgi_rt_allocator, nextgi_hit_attribute_bytes, p_surface->rt_attr_chunk, p_surface->rt_attr_offset, p_surface->rt_attr_size, p_surface->rt_attr_cpu);
}

// An uncompressed region update patches the copy and uploads the vertices it touched. A compressed buffer is
// not patched (as its 16-bit positions are not, nextgi_rt_plan_vertex_update()): its stream stays stale until
// the surface is set again.
void MeshStorage::_mesh_nextgi_hit_patch_attributes(Mesh::Surface *p_surface, bool p_attribute_region, uint32_t p_offset, const Vector<uint8_t> &p_data) {
	if (p_surface->rt_attr_chunk == UINT32_MAX || p_surface->rt_attr_chunk >= nextgi_rt_chunks.size() || p_surface->rt_attr_cpu.is_empty()) {
		return;
	}
	const NextGIHitSourceLayout layout = nextgi_hit_source_layout(p_surface->format, p_surface->rt_vertex_count);
	uint32_t begin = 0;
	uint32_t end = 0;
	if (!nextgi_hit_patch_stream(layout, p_surface->rt_vertex_count, p_attribute_region, p_offset, p_data.ptr(), uint32_t(p_data.size()), p_surface->rt_attr_cpu.ptrw(), begin, end)) {
		return;
	}
	RD::get_singleton()->buffer_update(nextgi_rt_chunks[p_surface->rt_attr_chunk].buffer, p_surface->rt_attr_offset + begin, end - begin, p_surface->rt_attr_cpu.ptr() + begin);
}

void MeshStorage::_mesh_nextgi_free_part_attributes(NextGIRTPart &r_part) {
	if (r_part.attr_chunk != UINT32_MAX && r_part.attr_size > 0) {
		NextGIArenaAllocator::Allocation allocation;
		allocation.chunk = r_part.attr_chunk;
		allocation.offset = r_part.attr_offset;
		allocation.size = r_part.attr_size;
		nextgi_rt_allocator.free_range(allocation);
		nextgi_hit_attribute_bytes = nextgi_hit_attribute_bytes >= r_part.attr_size ? nextgi_hit_attribute_bytes - r_part.attr_size : 0;
	}
	r_part.attr_chunk = UINT32_MAX;
	r_part.attr_offset = 0;
	r_part.attr_size = 0;
	for (NextGIRTPartGeometry &geom : r_part.geometries) {
		if (geom.is_proxy_surface && !geom.is_legacy_surface) {
			geom.attribute_chunk = UINT32_MAX;
			geom.attribute_offset = 0;
		}
	}
}

void MeshStorage::_mesh_nextgi_free_proxy_attributes(Mesh *p_mesh) {
	if (p_mesh == nullptr) {
		return;
	}
	for (NextGIRTPart &part : p_mesh->nextgi_parts) {
		_mesh_nextgi_free_part_attributes(part);
	}
	for (NextGIRTPart &part : p_mesh->nextgi_shadow_parts) {
		_mesh_nextgi_free_part_attributes(part);
	}
	p_mesh->nextgi_proxy_attributes_requested = false;
}

// Pack VGD proxy UV0 and tangent frames on demand for cutout shadows or full diffuse hit lighting.
void MeshStorage::_mesh_nextgi_ensure_proxy_attributes(RID p_mesh_rid, Mesh *p_mesh) {
	if (!nextgi_hit_attributes_enabled || !nextgi_rt_enabled || p_mesh == nullptr || !p_mesh->nextgi_proxy_uploaded || RD::get_singleton() == nullptr) {
		return;
	}
	const RenderingServerTypes::VirtualGeometryDesc *desc = RSG::virtual_mesh_storage != nullptr ? RSG::virtual_mesh_storage->mesh_get_virtual_geometry_desc(p_mesh_rid) : nullptr;
	if (desc == nullptr || desc->rt_proxy_uvs.is_empty()) {
		return;
	}
	const uint64_t total_uv_verts = uint64_t(desc->rt_proxy_uvs.size() / 2);
	const uint64_t total_pos_verts = uint64_t(desc->rt_proxy_positions.size() / 3);
	const uint64_t total_indices = uint64_t(desc->rt_proxy_indices.size() / 4);
	auto ensure_list = [&](LocalVector<NextGIRTPart> &p_parts) {
		for (NextGIRTPart &part : p_parts) {
			if (!part.is_proxy || part.attr_chunk != UINT32_MAX || part.proxy_vertex_offset == UINT32_MAX || part.proxy_vertex_count == 0) {
				continue;
			}
			if (uint64_t(part.proxy_vertex_offset) + part.proxy_vertex_count > total_uv_verts) {
				continue;
			}
			const float *uv_ptr = desc->rt_proxy_uvs.ptr() + uint64_t(part.proxy_vertex_offset) * 2u;
			const float *pos_ptr = (uint64_t(part.proxy_vertex_offset) + part.proxy_vertex_count <= total_pos_verts) ? (desc->rt_proxy_positions.ptr() + uint64_t(part.proxy_vertex_offset) * 3u) : nullptr;
			const uint32_t *idx_ptr = (pos_ptr != nullptr && part.proxy_index_count >= 3u && uint64_t(part.proxy_index_offset) + part.proxy_index_count <= total_indices) ? (reinterpret_cast<const uint32_t *>(desc->rt_proxy_indices.ptr()) + part.proxy_index_offset) : nullptr;
			const uint32_t idx_cnt = idx_ptr != nullptr ? part.proxy_index_count : 0u;
			Vector<uint8_t> stream;
			if (!nextgi_hit_pack_proxy_uvs(uv_ptr, part.proxy_vertex_count, pos_ptr, idx_ptr, idx_cnt, stream) || stream.is_empty()) {
				continue;
			}
			const NextGIArenaAllocator::Allocation allocation = nextgi_rt_allocator.allocate(uint32_t(stream.size()));
			if (!allocation.is_valid()) {
				continue;
			}
			const RID chunk_buffer = _mesh_nextgi_rt_ensure_chunk(allocation.chunk);
			if (chunk_buffer.is_null()) {
				nextgi_rt_allocator.free_range(allocation);
				continue;
			}
			RD::get_singleton()->buffer_update(chunk_buffer, allocation.offset, uint32_t(stream.size()), stream.ptr());
			part.attr_chunk = allocation.chunk;
			part.attr_offset = allocation.offset;
			part.attr_size = allocation.size;
			nextgi_hit_attribute_bytes += allocation.size;
			for (NextGIRTPartGeometry &geom : part.geometries) {
				if (geom.is_proxy_surface && !geom.is_legacy_surface) {
					geom.attribute_chunk = allocation.chunk;
					geom.attribute_offset = allocation.offset;
				}
			}
		}
	};
	ensure_list(p_mesh->nextgi_shadow_parts);
	if (p_mesh->nextgi_proxy_attributes_requested) {
		ensure_list(p_mesh->nextgi_parts);
	}
}

void MeshStorage::mesh_nextgi_rt_request_proxy_attributes(RID p_mesh) {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	if (mesh == nullptr || mesh->nextgi_skip_rt_arena) {
		return;
	}
	mesh->nextgi_proxy_attributes_requested = true;
	if (nextgi_hit_attributes_enabled && mesh->nextgi_proxy_uploaded) {
		_mesh_nextgi_ensure_proxy_attributes(p_mesh, mesh);
	}
}

void MeshStorage::mesh_nextgi_set_hit_attributes(bool p_enabled) {
	if (nextgi_hit_attributes_enabled == p_enabled) {
		return;
	}
	nextgi_hit_attributes_enabled = p_enabled;
	const LocalVector<RID> owned = mesh_owner.get_owned_list();
	for (const RID &mesh_rid : owned) {
		Mesh *mesh = mesh_owner.get_or_null(mesh_rid);
		if (mesh == nullptr) {
			continue;
		}
		if (!p_enabled) {
			_mesh_nextgi_free_proxy_attributes(mesh);
		} else if (mesh->nextgi_proxy_uploaded && (mesh->nextgi_proxy_attributes_requested || !mesh->nextgi_shadow_parts.is_empty())) {
			_mesh_nextgi_ensure_proxy_attributes(mesh_rid, mesh);
		}
		for (uint32_t i = 0; i < mesh->surface_count; i++) {
			Mesh::Surface *surface = mesh->surfaces[i];
			if (surface == nullptr) {
				continue;
			}
			if (!p_enabled) {
				_mesh_nextgi_hit_free_attributes(surface);
				continue;
			}
			if (!nextgi_rt_surface_wants_hit_attributes(surface->rt_eligible, surface->rt_skinned) || surface->rt_attr_chunk != UINT32_MAX) {
				continue;
			}
			// A surface added before the stream was needed: read its buffers back once (mesh_get_surface()).
			RenderingServerTypes::SurfaceData data;
			data.format = surface->format;
			data.primitive = surface->primitive;
			data.vertex_count = surface->vertex_count;
			data.aabb = surface->aabb;
			data.uv_scale = surface->uv_scale;
			if (surface->vertex_buffer.is_valid()) {
				data.vertex_data = RD::get_singleton()->buffer_get_data(surface->vertex_buffer);
				if (!(surface->format & RSE::ARRAY_FLAG_COMPRESS_ATTRIBUTES) && (surface->format & RSE::ARRAY_FORMAT_NORMAL) && !(surface->format & RSE::ARRAY_FORMAT_TANGENT)) {
					data.vertex_data.resize(data.vertex_data.size() - sizeof(uint16_t) * 2);
				}
			}
			if (surface->attribute_buffer.is_valid()) {
				data.attribute_data = RD::get_singleton()->buffer_get_data(surface->attribute_buffer);
			}
			_mesh_nextgi_hit_add_attributes(surface, data);
		}
	}
	if (!p_enabled) {
		_mesh_nextgi_release_empty_chunks();
		// A chunk only streams filled is released with them (the rest of the arena stays where it is).
		const uint32_t chunk_count = nextgi_rt_allocator.release_trailing_free_chunks();
		if (chunk_count < nextgi_rt_chunks.size()) {
			_mesh_nextgi_rt_clear_chunk_table();
			while (nextgi_rt_chunks.size() > chunk_count) {
				const NextGIRTChunk &chunk = nextgi_rt_chunks[nextgi_rt_chunks.size() - 1];
				if (chunk.buffer.is_valid()) {
					RD::get_singleton()->free_rid(chunk.buffer);
				}
				nextgi_rt_chunks.resize(nextgi_rt_chunks.size() - 1);
			}
			_mesh_nextgi_rt_rebuild_chunk_address_buffer();
		}
	}
}

void MeshStorage::_mesh_nextgi_release_empty_chunks() {
	if (nextgi_rt_allocator.get_allocated_bytes() != 0) {
		return;
	}
	_mesh_nextgi_rt_clear_chunk_table();
	for (const NextGIRTChunk &chunk : nextgi_rt_chunks) {
		if (chunk.buffer.is_valid()) {
			RD::get_singleton()->free_rid(chunk.buffer);
		}
	}
	nextgi_rt_chunks.clear();
	if (nextgi_rt_chunk_address_buffer.is_valid()) {
		RD::get_singleton()->free_rid(nextgi_rt_chunk_address_buffer);
		nextgi_rt_chunk_address_buffer = RID();
	}
	nextgi_rt_allocator.reset();
}

void MeshStorage::_mesh_nextgi_rt_clear_parts(Mesh *p_mesh) {
	auto clear_list = [&](LocalVector<NextGIRTPart> &p_parts) {
		for (NextGIRTPart &part : p_parts) {
			if (part.blas.is_valid()) {
				RD::get_singleton()->free_rid(part.blas);
				part.blas = RID();
			}
			// GodotNext: p6f_nv_rt (#90). Free OMM handles and backing buffers after the BLAS that depended on them.
			for (const RID &mm : part.opacity_micromaps) {
				if (mm.is_valid()) {
					RD::get_singleton()->free_rid(mm);
				}
			}
			part.opacity_micromaps.clear();
			for (const RID &buf : part.opacity_micromap_buffers) {
				if (buf.is_valid()) {
					RD::get_singleton()->free_rid(buf);
				}
			}
			part.opacity_micromap_buffers.clear();
			part.omm_bytes = 0;
			_mesh_nextgi_free_part_attributes(part);
			if (part.allocation_size > 0 && part.chunk != UINT32_MAX) {
				NextGIArenaAllocator::Allocation allocation;
				allocation.chunk = part.chunk;
				allocation.offset = part.allocation_offset;
				allocation.size = part.allocation_size;
				nextgi_rt_allocator.free_range(allocation);
				part.chunk = UINT32_MAX;
				part.allocation_size = 0;
			}
		}
		p_parts.clear();
	};
	clear_list(p_mesh->nextgi_parts);
	// GodotNext: nextgi_shadow_policy (#145) / nextgi_nextgeo_alpha_shadows (#303). Non-proxy shadow parts own
	// no arena range (allocation_size == 0); proxy shadow parts own their arena and attribute ranges.
	clear_list(p_mesh->nextgi_shadow_parts);
	p_mesh->nextgi_proxy_uploaded = false;
	p_mesh->nextgi_proxy_alpha_excluded = 0;
	_mesh_nextgi_release_empty_chunks();
}

RID MeshStorage::mesh_nextgi_rt_get_chunk_buffer(uint32_t p_chunk) const {
	ERR_FAIL_UNSIGNED_INDEX_V(p_chunk, nextgi_rt_chunks.size(), RID());
	return nextgi_rt_chunks[p_chunk].buffer;
}

// SPIRV-Cross cannot dereference physical buffer addresses. Keep the four
// direct bindings and use a read-only table for the rest of the D13 arena.
String MeshStorage::mesh_nextgi_rt_chunk_defines() {
	return RD::get_singleton()->has_feature(RD::SUPPORTS_BINDLESS) ? "#define NEXTGI_USE_ARENA_TABLE\n" : "";
}

void MeshStorage::_mesh_nextgi_rt_clear_chunk_table() {
	if (nextgi_rt_chunk_table.is_valid()) {
		RD::get_singleton()->free_rid(nextgi_rt_chunk_table);
		nextgi_rt_chunk_table = RID();
	}
	if (nextgi_rt_chunk_header.is_valid()) {
		RD::get_singleton()->free_rid(nextgi_rt_chunk_header);
		nextgi_rt_chunk_header = RID();
	}
}

RID MeshStorage::mesh_nextgi_rt_get_chunk_set(RID p_shader, uint32_t p_set) {
	RD *rd = RD::get_singleton();
	ERR_FAIL_COND_V(!rd->has_feature(RD::SUPPORTS_BINDLESS), RID());
	if (nextgi_rt_chunk_table.is_null()) {
		// Slot zero gives shaders the live chunk count, including direct bindings.
		// Build once after all growth this frame. Slots stay dense until the
		// arena changes size, at which point we invalidate the entire table.
		constexpr uint32_t direct = 4;
		const uint32_t count = nextgi_rt_chunks.size();
		const uint32_t extra = count > direct ? count - direct : 0;
		ERR_FAIL_COND_V(extra >= RDBindless::MIN_SLOTS, RID());
		nextgi_rt_chunk_table = rd->bindless_table_create(RD::UNIFORM_TYPE_STORAGE_BUFFER, extra + 1);
		ERR_FAIL_COND_V(nextgi_rt_chunk_table.is_null(), RID());
		Vector<uint8_t> header;
		header.resize_initialized(16);
		memcpy(header.ptrw(), &count, sizeof(count));
		nextgi_rt_chunk_header = rd->storage_buffer_create(header.size(), header);
		if (nextgi_rt_chunk_header.is_null() || rd->bindless_table_allocate(nextgi_rt_chunk_table, nextgi_rt_chunk_header) != 0u) {
			_mesh_nextgi_rt_clear_chunk_table();
			ERR_FAIL_V_MSG(RID(), "Cannot bind the NextGI arena header.");
		}
		for (uint32_t i = direct; i < count; i++) {
			if (rd->bindless_table_allocate(nextgi_rt_chunk_table, nextgi_rt_chunks[i].buffer) != i - direct + 1u) {
				_mesh_nextgi_rt_clear_chunk_table();
				ERR_FAIL_V_MSG(RID(), "Cannot bind the NextGI arena chunks in order.");
			}
		}
	}
	return UniformSetCacheRD::get_singleton()->get_cache(p_shader, p_set, RD::Uniform(RD::UNIFORM_TYPE_BINDLESS_TABLE, 0, nextgi_rt_chunk_table));
}

uint64_t MeshStorage::mesh_nextgi_rt_get_chunk_device_address(uint32_t p_chunk) const {
	ERR_FAIL_UNSIGNED_INDEX_V(p_chunk, nextgi_rt_chunks.size(), 0);
	return nextgi_rt_chunks[p_chunk].device_address;
}

bool MeshStorage::mesh_nextgi_rt_get_surface_info(RID p_mesh, uint32_t p_surface, NextGIRTSurfaceInfo &r_info) const {
	const Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL_V(mesh, false);
	ERR_FAIL_UNSIGNED_INDEX_V(p_surface, mesh->surface_count, false);
	const Mesh::Surface *surface = mesh->surfaces[p_surface];
	r_info.eligible = surface->rt_eligible;
	r_info.chunk = surface->rt_chunk;
	r_info.vertex_offset = surface->rt_vertex_offset;
	r_info.vertex_count = surface->rt_vertex_count;
	r_info.index_offset = surface->rt_index_offset;
	r_info.index_count = surface->rt_index_count;
	r_info.eps = surface->rt_eps;
	r_info.material = surface->material;
	// GodotNext: nextgi_hit_groups (#130)
	r_info.attribute_chunk = surface->rt_attr_chunk;
	r_info.attribute_offset = surface->rt_attr_offset;
	return true;
}

bool MeshStorage::mesh_nextgi_rt_is_blas_dirty(RID p_mesh) const {
	const Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL_V(mesh, false);
	return mesh->nextgi_blas_dirty;
}

void MeshStorage::mesh_nextgi_rt_set_blas_dirty(RID p_mesh, bool p_dirty) {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL(mesh);
	mesh->nextgi_blas_dirty = p_dirty;
}

void MeshStorage::mesh_nextgi_rt_note_vertex_update(RID p_mesh) {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL(mesh);
	if (RSG::rasterizer == nullptr) {
		return;
	}
	const uint32_t frame = RSG::rasterizer->get_frame_number();
	if (mesh->nextgi_rt_update_frames[0] != frame) {
		for (int i = 3; i > 0; i--) {
			mesh->nextgi_rt_update_frames[i] = mesh->nextgi_rt_update_frames[i - 1];
		}
		mesh->nextgi_rt_update_frames[0] = frame;
	}
	mesh->nextgi_rt_dynamic = nextgi_rt_surface_is_dynamic(frame, mesh->nextgi_rt_update_frames);
}

// GodotNext: path_tracer (#167)
uint64_t MeshStorage::mesh_get_content_serial(RID p_mesh) const {
	const Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	return mesh != nullptr ? mesh->content_serial : 0;
}

uint64_t MeshStorage::mesh_instance_get_rt_pose_serial(RID p_mesh_instance) const {
	const MeshInstance *mi = mesh_instance_owner.get_or_null(p_mesh_instance);
	return mi != nullptr ? mi->rt_pose_serial : 0;
}

bool MeshStorage::mesh_nextgi_rt_is_dynamic(RID p_mesh) const {
	const Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL_V(mesh, false);
	return mesh->nextgi_rt_dynamic;
}

void MeshStorage::mesh_nextgi_rt_set_allows_update(RID p_mesh, bool p_allows) {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL(mesh);
	mesh->nextgi_rt_allows_update = p_allows;
}

bool MeshStorage::mesh_nextgi_rt_allows_update(RID p_mesh) const {
	const Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL_V(mesh, false);
	return mesh->nextgi_rt_allows_update;
}

LocalVector<MeshStorage::NextGIRTPart> *MeshStorage::mesh_nextgi_rt_get_parts(RID p_mesh) {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL_V(mesh, nullptr);
	return &mesh->nextgi_parts;
}

// GodotNext: nextgi_shadow_policy (#145)
LocalVector<MeshStorage::NextGIRTPart> *MeshStorage::mesh_nextgi_rt_get_shadow_parts(RID p_mesh) {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL_V(mesh, nullptr);
	return &mesh->nextgi_shadow_parts;
}

void MeshStorage::mesh_nextgi_rt_clear_parts(RID p_mesh) {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL(mesh);
	_mesh_nextgi_rt_clear_parts(mesh);
}

void MeshStorage::mesh_nextgi_set_skip_rt_arena(RID p_mesh, bool p_skip) {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL(mesh);
	mesh->nextgi_skip_rt_arena = p_skip;
	if (p_skip) {
		sdf_pending.erase(p_mesh);
	}
}

uint32_t MeshStorage::mesh_nextgi_get_proxy_alpha_excluded(RID p_mesh) const {
	const Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	return mesh != nullptr ? mesh->nextgi_proxy_alpha_excluded : 0u;
}

void MeshStorage::mesh_on_virtual_geometry_changed(RID p_mesh) {
	// GodotNext: nextgeo_rt_native (#156). Native RT sets of this mesh go with its proxy.
	if (nextgi_vg_changed_callback != nullptr) {
		nextgi_vg_changed_callback(nextgi_vg_changed_userdata, p_mesh);
	}
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	if (mesh == nullptr || mesh->nextgi_skip_rt_arena) {
		return;
	}
	const bool has_vg = RSG::virtual_mesh_storage != nullptr && RSG::virtual_mesh_storage->mesh_has_virtual_geometry(p_mesh);
	if (has_vg) {
		const RendererVirtualMeshStorage::MeshInfo *info = RSG::virtual_mesh_storage->get_meshes().getptr(p_mesh);
		if (info != nullptr && info->generation != mesh->virtual_proxy_generation) {
			_mesh_clear_virtual_proxies(mesh);
			mesh->virtual_proxy_generation = info->generation;
		}
		if (info != nullptr && info->generation != mesh->nextgi_proxy_generation) {
			_mesh_nextgi_rt_clear_parts(mesh);
			mesh->nextgi_blas_dirty = false;
			mesh->nextgi_proxy_generation = info->generation;
		}
		bool all_virtual = true;
		for (uint32_t s = 0; s < mesh->surface_count; s++) {
			Mesh::Surface *surface = mesh->surfaces[s];
			if (surface == nullptr) {
				continue;
			}
			const bool is_virtual = RSG::virtual_mesh_storage->mesh_surface_is_virtual(p_mesh, s);
			const bool keep_skinned_rt = is_virtual && (surface->format & RSE::ARRAY_FORMAT_BONES) != 0;
			// GodotNext: nextgi_hit_groups (#130) & nextgeo_skinned_runtime (#160). Skinned virtual surfaces
			// keep their #59 posed RT slots and hit attributes so RT-range BLAS refit continues to work.
			if (!keep_skinned_rt) {
				_mesh_nextgi_hit_free_attributes(surface);
			}
			if (surface->rt_chunk != UINT32_MAX) {
				NextGIArenaAllocator::Allocation allocation;
				allocation.chunk = surface->rt_chunk;
				allocation.offset = surface->rt_vertex_offset;
				allocation.size = surface->rt_allocation_size;
				nextgi_rt_allocator.free_range(allocation);
				surface->rt_chunk = UINT32_MAX;
				surface->rt_allocation_size = 0;
				surface->rt_eligible = false;
			}
			if (is_virtual && !keep_skinned_rt) {
				surface->rt_eligible = false;
				surface->rt_skinned = false;
				surface->rt_cpu_positions.clear();
				surface->rt_cpu_indices.clear();
			} else if (!is_virtual) {
				all_virtual = false;
			}
		}
		if (all_virtual) {
			sdf_pending.erase(p_mesh);
		}
		_mesh_nextgi_release_empty_chunks();
	} else {
		_mesh_clear_virtual_proxies(mesh);
		mesh->nextgi_proxy_generation = 0;
	}
	mesh_nextgi_sync_vgd_proxy(p_mesh);
}

void MeshStorage::_mesh_clear_virtual_proxies(Mesh *p_mesh) {
	if (p_mesh == nullptr) {
		return;
	}
	const RID proxy = p_mesh->virtual_proxy_mesh;
	p_mesh->virtual_proxy_mesh = RID();
	p_mesh->virtual_proxy_surface_map.clear();
	p_mesh->virtual_proxy_built = false;
	p_mesh->virtual_proxy_generation = 0;
	if (proxy.is_valid() && mesh_owner.owns(proxy)) {
		mesh_free(proxy);
	}
	const RID rt_proxy = p_mesh->virtual_rt_proxy_mesh;
	p_mesh->virtual_rt_proxy_mesh = RID();
	p_mesh->virtual_rt_proxy_surface_map.clear();
	p_mesh->virtual_rt_proxy_built = false;
	p_mesh->virtual_rt_proxy_generation = 0;
	if (rt_proxy.is_valid() && mesh_owner.owns(rt_proxy)) {
		mesh_free(rt_proxy);
	}
}

static void _nextgeo_fill_flat_normals(const PackedVector3Array &p_positions, const PackedInt32Array &p_indices, PackedVector3Array &r_normals) {
	const int vtx_count = p_positions.size();
	r_normals.resize(vtx_count);
	Vector3 *nrm_w = r_normals.ptrw();
	for (int i = 0; i < vtx_count; i++) {
		nrm_w[i] = Vector3(0.0f, 1.0f, 0.0f);
	}
	const Vector3 *pos_r = p_positions.ptr();
	const int32_t *idx_r = p_indices.ptr();
	const int tri_count = p_indices.size() / 3;
	Vector<Vector3> accum;
	accum.resize_initialized(vtx_count);
	Vector3 *acc_w = accum.ptrw();
	for (int t = 0; t < tri_count; t++) {
		const int32_t ia = idx_r[t * 3 + 0];
		const int32_t ib = idx_r[t * 3 + 1];
		const int32_t ic = idx_r[t * 3 + 2];
		if (ia < 0 || ib < 0 || ic < 0 || ia >= vtx_count || ib >= vtx_count || ic >= vtx_count) {
			continue;
		}
		const Vector3 fn = (pos_r[ic] - pos_r[ia]).cross(pos_r[ib] - pos_r[ia]);
		acc_w[ia] += fn;
		acc_w[ib] += fn;
		acc_w[ic] += fn;
	}
	for (int i = 0; i < vtx_count; i++) {
		const real_t len = acc_w[i].length();
		if (len > CMP_EPSILON2) {
			nrm_w[i] = acc_w[i] / len;
		}
	}
}

static bool _nextgeo_unpack_root_pages_for_surface(const RenderingServerTypes::VirtualGeometryDesc &p_desc, uint32_t p_surface, Array &r_arrays) {
	PackedVector3Array positions;
	PackedVector3Array normals;
	PackedFloat32Array tangents;
	PackedVector2Array uv0;
	PackedVector2Array uv2;
	PackedColorArray colors;
	PackedInt32Array indices;

	const uint32_t declared_layout = p_desc.vertex_layout;
	for (int p = 0; p < p_desc.root_pages.size(); p++) {
		const Vector<uint8_t> &raw = p_desc.root_pages[p];
		if (raw.size() < 16) {
			continue;
		}
		uint32_t hdr[4] = { 0, 0, 0, 0 };
		memcpy(hdr, raw.ptr(), sizeof(hdr));
		const uint32_t page_clusters = hdr[0];
		const uint32_t page_vertices = hdr[1];
		const uint32_t page_triangles = hdr[2];
		const uint32_t skin_bytes = hdr[3];
		uint32_t voxel_hdr_off = 0u;
		uint32_t voxel_total_bytes = 0u;
		ngm_page_voxel_section(raw.ptr(), uint64_t(raw.size()), voxel_hdr_off, voxel_total_bytes);
		const uint64_t base_end = uint64_t(raw.size()) - uint64_t(voxel_total_bytes);
		const uint64_t fixed_bytes = 16ull + uint64_t(page_clusters) * 80ull + uint64_t(page_triangles) * 3ull + uint64_t(skin_bytes);
		if (page_vertices == 0 || page_triangles == 0 || fixed_bytes > base_end) {
			continue;
		}
		const uint64_t vertex_bytes = base_end - fixed_bytes;
		if ((vertex_bytes % (uint64_t(page_vertices) * 4ull)) != 0ull) {
			continue;
		}
		const uint32_t stride = uint32_t(vertex_bytes / (uint64_t(page_vertices) * 4ull));
		if (stride < 3u) {
			continue;
		}
		uint32_t layout = declared_layout;
		if (layout == 0) {
			switch (stride) {
				case 3:
					layout = 0x01u;
					break;
				case 5:
					layout = 0x09u;
					break;
				case 6:
					layout = 0x03u;
					break;
				case 7:
					layout = 0x21u;
					break;
				case 8:
					layout = 0x0Bu;
					break;
				case 10:
					layout = 0x07u;
					break;
				case 12:
					layout = 0x0Fu;
					break;
				case 14:
					layout = 0x1Fu;
					break;
				case 16:
					layout = 0x2Fu;
					break;
				default:
					layout = stride >= 18u ? 0x3Fu : 0x01u;
					break;
			}
		}
		uint32_t off_cursor = 3u;
		const bool has_nrm = (layout & (1u << 1)) != 0u && off_cursor + 3u <= stride;
		const uint32_t off_nrm = off_cursor;
		if (has_nrm) {
			off_cursor += 3u;
		}
		const bool has_tan = (layout & (1u << 2)) != 0u && off_cursor + 4u <= stride;
		const uint32_t off_tan = off_cursor;
		if (has_tan) {
			off_cursor += 4u;
		}
		const bool has_uv0 = (layout & (1u << 3)) != 0u && off_cursor + 2u <= stride;
		const uint32_t off_uv0 = off_cursor;
		if (has_uv0) {
			off_cursor += 2u;
		}
		const bool has_uv2 = (layout & (1u << 4)) != 0u && off_cursor + 2u <= stride;
		const uint32_t off_uv2 = off_cursor;
		if (has_uv2) {
			off_cursor += 2u;
		}
		const bool has_col = (layout & (1u << 5)) != 0u && off_cursor + 4u <= stride;
		const uint32_t off_col = off_cursor;

		const float *verts_base = reinterpret_cast<const float *>(raw.ptr() + 16u + page_clusters * 80u);
		const uint8_t *tris_base = raw.ptr() + 16u + page_clusters * 80u + vertex_bytes;

		for (uint32_t c = 0; c < page_clusters; c++) {
			const uint8_t *rec = raw.ptr() + 16u + c * 80u;
			uint32_t v_off = 0;
			uint32_t t_off = 0;
			uint16_t surface_id = 0;
			memcpy(&v_off, rec + 68u, sizeof(uint32_t));
			memcpy(&t_off, rec + 72u, sizeof(uint32_t));
			const uint8_t v_cnt = rec[76];
			const uint8_t t_cnt = rec[77];
			memcpy(&surface_id, rec + 78u, sizeof(uint16_t));
			if (surface_id != p_surface || v_cnt == 0 || t_cnt == 0) {
				continue;
			}
			if (uint64_t(v_off) + v_cnt > page_vertices || uint64_t(t_off) + t_cnt > page_triangles) {
				continue;
			}
			const int32_t base_vtx = positions.size();
			for (uint32_t v = 0; v < v_cnt; v++) {
				const float *vp = verts_base + uint64_t(v_off + v) * stride;
				positions.push_back(Vector3(vp[0], vp[1], vp[2]));
				if (has_nrm) {
					normals.push_back(Vector3(vp[off_nrm + 0], vp[off_nrm + 1], vp[off_nrm + 2]));
				}
				if (has_tan) {
					tangents.push_back(vp[off_tan + 0]);
					tangents.push_back(vp[off_tan + 1]);
					tangents.push_back(vp[off_tan + 2]);
					tangents.push_back(vp[off_tan + 3]);
				}
				if (has_uv0) {
					uv0.push_back(Vector2(vp[off_uv0 + 0], vp[off_uv0 + 1]));
				}
				if (has_uv2) {
					uv2.push_back(Vector2(vp[off_uv2 + 0], vp[off_uv2 + 1]));
				}
				if (has_col) {
					colors.push_back(Color(vp[off_col + 0], vp[off_col + 1], vp[off_col + 2], vp[off_col + 3]));
				}
			}
			const uint8_t *tp = tris_base + uint64_t(t_off) * 3u;
			for (uint32_t t = 0; t < t_cnt; t++) {
				const uint8_t i0 = tp[t * 3u + 0];
				const uint8_t i1 = tp[t * 3u + 1];
				const uint8_t i2 = tp[t * 3u + 2];
				if (i0 < v_cnt && i1 < v_cnt && i2 < v_cnt) {
					indices.push_back(base_vtx + int32_t(i0));
					indices.push_back(base_vtx + int32_t(i1));
					indices.push_back(base_vtx + int32_t(i2));
				}
			}
		}
	}

	if (positions.size() < 3 || indices.size() < 3) {
		return false;
	}
	if (normals.size() != positions.size()) {
		_nextgeo_fill_flat_normals(positions, indices, normals);
	}
	r_arrays.resize(RSE::ARRAY_MAX);
	r_arrays[RSE::ARRAY_VERTEX] = positions;
	r_arrays[RSE::ARRAY_NORMAL] = normals;
	if (tangents.size() == positions.size() * 4) {
		r_arrays[RSE::ARRAY_TANGENT] = tangents;
	}
	if (uv0.size() == positions.size()) {
		r_arrays[RSE::ARRAY_TEX_UV] = uv0;
	}
	if (uv2.size() == positions.size()) {
		r_arrays[RSE::ARRAY_TEX_UV2] = uv2;
	}
	if (colors.size() == positions.size()) {
		r_arrays[RSE::ARRAY_COLOR] = colors;
	}
	r_arrays[RSE::ARRAY_INDEX] = indices;
	return true;
}

static bool _nextgeo_unpack_rt_proxy_for_surface(const RenderingServerTypes::VirtualGeometryDesc &p_desc, uint32_t p_surface, bool p_allow_whole_proxy_fallback, Array &r_arrays) {
	const uint32_t total_verts = uint32_t(p_desc.rt_proxy_positions.size() / 3);
	const uint32_t total_indices = uint32_t(p_desc.rt_proxy_indices.size() / 4);
	if (total_verts < 3u || total_indices < 3u) {
		return false;
	}
	const float *pos_ptr = p_desc.rt_proxy_positions.ptr();
	const uint32_t *idx_ptr = reinterpret_cast<const uint32_t *>(p_desc.rt_proxy_indices.ptr());
	const uint32_t part_count = uint32_t(p_desc.rt_proxy_parts.size() / 4);
	const uint32_t vgd_surface_count = part_count > 0 ? uint32_t(p_desc.rt_proxy_surface_ranges.size() / (part_count * 2)) : 0u;

	PackedVector3Array positions;
	PackedInt32Array indices;

	if (part_count > 0 && p_surface < vgd_surface_count) {
		for (uint32_t p = 0; p < part_count; p++) {
			const int32_t raw_v_off = p_desc.rt_proxy_parts[p * 4 + 0];
			const int32_t raw_v_cnt = p_desc.rt_proxy_parts[p * 4 + 1];
			const int32_t raw_i_off = p_desc.rt_proxy_parts[p * 4 + 2];
			const int32_t raw_i_cnt = p_desc.rt_proxy_parts[p * 4 + 3];
			const int32_t raw_first = p_desc.rt_proxy_surface_ranges[(p * vgd_surface_count + p_surface) * 2 + 0];
			const int32_t raw_cnt = p_desc.rt_proxy_surface_ranges[(p * vgd_surface_count + p_surface) * 2 + 1];
			if (raw_v_off < 0 || raw_v_cnt <= 0 || raw_i_off < 0 || raw_i_cnt <= 0 || raw_first < 0 || raw_cnt < 3) {
				continue;
			}
			const uint32_t v_off = uint32_t(raw_v_off);
			const uint32_t v_cnt = uint32_t(raw_v_cnt);
			const uint32_t i_off = uint32_t(raw_i_off);
			const uint32_t i_cnt = uint32_t(raw_i_cnt);
			const uint32_t first_idx = uint32_t(raw_first);
			const uint32_t idx_cnt = uint32_t(raw_cnt);
			if (uint64_t(v_off) + v_cnt > total_verts || uint64_t(i_off) + i_cnt > total_indices || uint64_t(first_idx) + idx_cnt > i_cnt) {
				continue;
			}
			HashMap<uint32_t, int32_t> remap;
			for (uint32_t k = 0; k < idx_cnt; k++) {
				const uint32_t local_v = idx_ptr[i_off + first_idx + k];
				if (local_v >= v_cnt) {
					continue;
				}
				int32_t *mapped = remap.getptr(local_v);
				int32_t out_idx = 0;
				if (mapped != nullptr) {
					out_idx = *mapped;
				} else {
					out_idx = positions.size();
					const uint64_t pf = uint64_t(v_off + local_v) * 3u;
					positions.push_back(Vector3(pos_ptr[pf + 0], pos_ptr[pf + 1], pos_ptr[pf + 2]));
					remap.insert(local_v, out_idx);
				}
				indices.push_back(out_idx);
			}
		}
	} else if (p_allow_whole_proxy_fallback) {
		positions.resize(int(total_verts));
		Vector3 *pw = positions.ptrw();
		for (uint32_t v = 0; v < total_verts; v++) {
			pw[v] = Vector3(pos_ptr[uint64_t(v) * 3u + 0], pos_ptr[uint64_t(v) * 3u + 1], pos_ptr[uint64_t(v) * 3u + 2]);
		}
		indices.resize(int(total_indices));
		int32_t *iw = indices.ptrw();
		for (uint32_t k = 0; k < total_indices; k++) {
			iw[k] = int32_t(MIN(idx_ptr[k], total_verts - 1u));
		}
	}

	if (positions.size() < 3 || indices.size() < 3) {
		return false;
	}
	PackedVector3Array normals;
	_nextgeo_fill_flat_normals(positions, indices, normals);
	r_arrays.resize(RSE::ARRAY_MAX);
	r_arrays[RSE::ARRAY_VERTEX] = positions;
	r_arrays[RSE::ARRAY_NORMAL] = normals;
	r_arrays[RSE::ARRAY_INDEX] = indices;
	return true;
}

void *MeshStorage::mesh_get_virtual_proxy_surface(RID p_mesh, uint32_t p_surface) {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	if (mesh == nullptr || mesh->nextgi_skip_rt_arena || p_surface >= mesh->surface_count) {
		return nullptr;
	}
	if (RSG::virtual_mesh_storage == nullptr || !RSG::virtual_mesh_storage->mesh_has_virtual_geometry(p_mesh) || !RSG::virtual_mesh_storage->mesh_surface_is_virtual(p_mesh, p_surface)) {
		return nullptr;
	}
	if (RSG::virtual_mesh_storage->mesh_is_stripped_to_coarse(p_mesh)) {
		return mesh_get_surface(p_mesh, p_surface);
	}

	const RendererVirtualMeshStorage::MeshInfo *info = RSG::virtual_mesh_storage->get_meshes().getptr(p_mesh);
	const uint64_t cur_gen = info != nullptr ? info->generation : 0;
	if (mesh->virtual_proxy_built && mesh->virtual_proxy_generation != cur_gen) {
		_mesh_clear_virtual_proxies(mesh);
	}

	if (!mesh->virtual_proxy_built) {
		mesh->virtual_proxy_built = true;
		mesh->virtual_proxy_generation = cur_gen;
		mesh->virtual_proxy_surface_map.resize(mesh->surface_count);
		for (uint32_t s = 0; s < mesh->surface_count; s++) {
			mesh->virtual_proxy_surface_map[s] = -1;
		}
		const RenderingServerTypes::VirtualGeometryDesc *desc = RSG::virtual_mesh_storage->mesh_get_virtual_geometry_desc(p_mesh);
		RenderingServer *server = RenderingServer::get_singleton();
		if (desc != nullptr && server != nullptr) {
			RID proxy_rid;
			int32_t added_count = 0;
			bool first_virtual = true;
			for (uint32_t s = 0; s < mesh->surface_count; s++) {
				if (!RSG::virtual_mesh_storage->mesh_surface_is_virtual(p_mesh, s)) {
					continue;
				}
				Array arrays;
				bool have_arrays = false;
				if (s < uint32_t(desc->coarse_surfaces.size()) && desc->coarse_surfaces[int(s)].size() == RSE::ARRAY_MAX) {
					const PackedVector3Array verts = desc->coarse_surfaces[int(s)][RSE::ARRAY_VERTEX];
					if (verts.size() >= 3) {
						arrays = desc->coarse_surfaces[int(s)].duplicate();
						const PackedVector3Array nrms = arrays[RSE::ARRAY_NORMAL];
						const PackedInt32Array idxs = arrays[RSE::ARRAY_INDEX];
						if (nrms.size() != verts.size() && idxs.size() >= 3) {
							PackedVector3Array gen_nrm;
							_nextgeo_fill_flat_normals(verts, idxs, gen_nrm);
							arrays[RSE::ARRAY_NORMAL] = gen_nrm;
						}
						have_arrays = true;
					}
				}
				if (!have_arrays) {
					have_arrays = _nextgeo_unpack_root_pages_for_surface(*desc, s, arrays);
				}
				if (!have_arrays) {
					have_arrays = _nextgeo_unpack_rt_proxy_for_surface(*desc, s, first_virtual, arrays);
				}
				first_virtual = false;
				if (!have_arrays) {
					continue;
				}
				RenderingServerTypes::SurfaceData sd;
				if (server->mesh_create_surface_data_from_arrays(&sd, RSE::PRIMITIVE_TRIANGLES, arrays) == OK) {
					if (proxy_rid.is_null()) {
						proxy_rid = mesh_allocate();
						mesh_initialize(proxy_rid);
						mesh_nextgi_set_skip_rt_arena(proxy_rid, true);
					}
					sd.material = mesh_surface_get_material(p_mesh, s);
					mesh_add_surface(proxy_rid, sd);
					mesh->virtual_proxy_surface_map[s] = added_count++;
				}
			}
			mesh->virtual_proxy_mesh = proxy_rid;
		}
	}

	if (mesh->virtual_proxy_mesh.is_valid() && p_surface < mesh->virtual_proxy_surface_map.size()) {
		const int32_t mapped = mesh->virtual_proxy_surface_map[p_surface];
		if (mapped >= 0) {
			return mesh_get_surface(mesh->virtual_proxy_mesh, uint32_t(mapped));
		}
	}
	return nullptr;
}

RID MeshStorage::mesh_get_virtual_rt_proxy_mesh(RID p_mesh) {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	if (mesh == nullptr || mesh->nextgi_skip_rt_arena) {
		return RID();
	}
	if (RSG::virtual_mesh_storage == nullptr || !RSG::virtual_mesh_storage->mesh_has_virtual_geometry(p_mesh)) {
		return RID();
	}
	const RendererVirtualMeshStorage::MeshInfo *info = RSG::virtual_mesh_storage->get_meshes().getptr(p_mesh);
	const uint64_t cur_gen = info != nullptr ? info->generation : 0;
	if (mesh->virtual_rt_proxy_built && mesh->virtual_rt_proxy_generation != cur_gen) {
		const RID old_rt = mesh->virtual_rt_proxy_mesh;
		mesh->virtual_rt_proxy_mesh = RID();
		mesh->virtual_rt_proxy_surface_map.clear();
		mesh->virtual_rt_proxy_built = false;
		if (old_rt.is_valid() && mesh_owner.owns(old_rt)) {
			mesh_free(old_rt);
		}
	}
	if (!mesh->virtual_rt_proxy_built) {
		mesh->virtual_rt_proxy_built = true;
		mesh->virtual_rt_proxy_generation = cur_gen;
		mesh->virtual_rt_proxy_surface_map.resize(mesh->surface_count);
		for (uint32_t s = 0; s < mesh->surface_count; s++) {
			mesh->virtual_rt_proxy_surface_map[s] = -1;
		}
		const RenderingServerTypes::VirtualGeometryDesc *desc = RSG::virtual_mesh_storage->mesh_get_virtual_geometry_desc(p_mesh);
		RenderingServer *server = RenderingServer::get_singleton();
		MaterialStorage *material_storage = MaterialStorage::get_singleton();
		if (desc != nullptr && server != nullptr) {
			RID rt_rid;
			int32_t added_count = 0;
			bool first_virtual = true;
			for (uint32_t s = 0; s < mesh->surface_count; s++) {
				const Mesh::Surface *surface = mesh->surfaces[s];
				if (surface != nullptr && surface->material.is_valid() && material_storage != nullptr) {
					if (material_storage->material_get_nextgi_rt_class(surface->material) != MaterialStorage::ShaderData::NEXTGI_RT_OPAQUE) {
						continue;
					}
				}
				Array arrays;
				bool have_arrays = false;
				if (RSG::virtual_mesh_storage->mesh_surface_is_virtual(p_mesh, s)) {
					have_arrays = _nextgeo_unpack_rt_proxy_for_surface(*desc, s, first_virtual, arrays);
					if (!have_arrays) {
						have_arrays = _nextgeo_unpack_root_pages_for_surface(*desc, s, arrays);
					}
					first_virtual = false;
				} else if (surface != nullptr && !surface->rt_cpu_positions.is_empty() && !surface->rt_cpu_indices.is_empty()) {
					const uint32_t vc = uint32_t(surface->rt_cpu_positions.size() / 3);
					const uint32_t ic = uint32_t(surface->rt_cpu_indices.size());
					if (vc >= 3u && ic >= 3u) {
						PackedVector3Array pos;
						PackedInt32Array idx;
						pos.resize(int(vc));
						idx.resize(int(ic));
						Vector3 *pw = pos.ptrw();
						int32_t *iw = idx.ptrw();
						const float *pr = surface->rt_cpu_positions.ptr();
						const uint32_t *ir = surface->rt_cpu_indices.ptr();
						for (uint32_t v = 0; v < vc; v++) {
							pw[v] = Vector3(pr[uint64_t(v) * 3u + 0], pr[uint64_t(v) * 3u + 1], pr[uint64_t(v) * 3u + 2]);
						}
						for (uint32_t k = 0; k < ic; k++) {
							iw[k] = int32_t(ir[k]);
						}
						PackedVector3Array nrm;
						_nextgeo_fill_flat_normals(pos, idx, nrm);
						arrays.resize(RSE::ARRAY_MAX);
						arrays[RSE::ARRAY_VERTEX] = pos;
						arrays[RSE::ARRAY_NORMAL] = nrm;
						arrays[RSE::ARRAY_INDEX] = idx;
						have_arrays = true;
					}
				}
				if (!have_arrays) {
					continue;
				}
				RenderingServerTypes::SurfaceData sd;
				if (server->mesh_create_surface_data_from_arrays(&sd, RSE::PRIMITIVE_TRIANGLES, arrays) == OK) {
					if (rt_rid.is_null()) {
						rt_rid = mesh_allocate();
						mesh_initialize(rt_rid);
						mesh_nextgi_set_skip_rt_arena(rt_rid, true);
					}
					mesh_add_surface(rt_rid, sd);
					mesh->virtual_rt_proxy_surface_map[s] = added_count++;
				}
			}
			mesh->virtual_rt_proxy_mesh = rt_rid;
		}
	}
	return mesh->virtual_rt_proxy_mesh;
}

void *MeshStorage::mesh_get_virtual_rt_proxy_surface(RID p_mesh, uint32_t p_surface) {
	const RID rt_rid = mesh_get_virtual_rt_proxy_mesh(p_mesh);
	if (rt_rid.is_null()) {
		return nullptr;
	}
	const Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	if (mesh != nullptr && p_surface < mesh->virtual_rt_proxy_surface_map.size()) {
		const int32_t mapped = mesh->virtual_rt_proxy_surface_map[p_surface];
		if (mapped >= 0) {
			return mesh_get_surface(rt_rid, uint32_t(mapped));
		}
	}
	return nullptr;
}

void MeshStorage::mesh_nextgi_sync_vgd_proxy(RID p_mesh) {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	if (mesh == nullptr || mesh->nextgi_skip_rt_arena) {
		return;
	}
	// GodotNext: ps_swrt_trace (#186, #188). debug/deny_ray_query counts as a device without ray query.
	const bool has_ray_query = nextgi_has_ray_query;
	const bool has_vg = RSG::virtual_mesh_storage != nullptr && RSG::virtual_mesh_storage->mesh_has_virtual_geometry(p_mesh);
	const uint32_t live_instances = has_vg ? RSG::virtual_mesh_storage->mesh_get_live_instance_count(p_mesh) : 0u;
	// GodotNext: nextgeo_skinned_runtime (#160). Skinned virtual meshes enter the NextGI TLAS via #59
	// per-instance posed RT slots rather than a static VGD RT proxy BLAS.
	const bool is_skinned_vg = has_vg && (RSG::virtual_mesh_storage->mesh_is_skinned_virtual_geometry(p_mesh) || mesh_nextgi_rt_is_skinned(p_mesh));
	const bool want_proxy = nextgi_rt_enabled && nextgi_hwrt_tier_active && has_ray_query && has_vg && !is_skinned_vg && live_instances > 0;
	if (!want_proxy) {
		const bool has_proxy_parts = (!mesh->nextgi_parts.is_empty() && mesh->nextgi_parts[0].is_proxy) || (!mesh->nextgi_shadow_parts.is_empty() && mesh->nextgi_shadow_parts[0].is_proxy);
		if (mesh->nextgi_proxy_uploaded || (!has_vg && has_proxy_parts)) {
			_mesh_nextgi_rt_clear_parts(mesh);
			mesh->nextgi_blas_dirty = false;
		} else if (has_vg) {
			mesh->nextgi_blas_dirty = false;
		}
		return;
	}
	if (mesh->nextgi_proxy_uploaded) {
		return;
	}
	const RenderingServerTypes::VirtualGeometryDesc *desc = RSG::virtual_mesh_storage->mesh_get_virtual_geometry_desc(p_mesh);
	if (desc == nullptr) {
		return;
	}

	_mesh_nextgi_rt_clear_parts(mesh);

	MaterialStorage *material_storage = MaterialStorage::get_singleton();
	LocalVector<uint8_t> alpha_excluded;
	LocalVector<NextGIRTLegacySurfaceInput> legacy_surfaces;
	alpha_excluded.resize(mesh->surface_count);
	legacy_surfaces.resize(mesh->surface_count);
	for (uint32_t s = 0; s < mesh->surface_count; s++) {
		const Mesh::Surface *surface = mesh->surfaces[s];
		bool is_alpha = false;
		if (surface != nullptr && surface->material.is_valid() && material_storage != nullptr) {
			is_alpha = material_storage->material_get_nextgi_rt_class(surface->material) != MaterialStorage::ShaderData::NEXTGI_RT_OPAQUE;
		}
		alpha_excluded[s] = is_alpha ? 1u : 0u;
		NextGIRTLegacySurfaceInput legacy;
		if (surface != nullptr && !surface->rt_cpu_positions.is_empty() && !surface->rt_cpu_indices.is_empty() && !(surface->format & RSE::ARRAY_FORMAT_BONES) && mesh->blend_shape_count == 0) {
			legacy.positions = surface->rt_cpu_positions.ptr();
			legacy.vertex_count = uint32_t(surface->rt_cpu_positions.size() / 3);
			legacy.indices = surface->rt_cpu_indices.ptr();
			legacy.index_count = uint32_t(surface->rt_cpu_indices.size());
			legacy.eps = surface->rt_eps;
		}
		legacy_surfaces[s] = legacy;
	}

	LocalVector<NextGIRTProxyPartUpload> uploads;
	LocalVector<NextGIRTProxyPartUpload> shadow_uploads;
	uint32_t alpha_excluded_count = 0;
	if (!nextgi_rt_plan_vgd_proxy(
				nextgi_hwrt_tier_active,
				has_ray_query,
				live_instances,
				*desc,
				mesh->surface_count,
				alpha_excluded.ptr(),
				legacy_surfaces.ptr(),
				nextgi_rt_allocator,
				uploads,
				alpha_excluded_count,
				&shadow_uploads)) {
		mesh->nextgi_proxy_alpha_excluded = alpha_excluded_count;
		_mesh_nextgi_release_empty_chunks();
		mesh->nextgi_blas_dirty = false;
		return;
	}

	mesh->nextgi_proxy_alpha_excluded = alpha_excluded_count;
	auto upload_parts = [&](const LocalVector<NextGIRTProxyPartUpload> &p_src, LocalVector<NextGIRTPart> &r_dst, const LocalVector<NextGIRTProxyPartUpload> *p_remaining_other) -> bool {
		for (uint32_t u = 0; u < p_src.size(); u++) {
			const NextGIRTProxyPartUpload &upload = p_src[u];
			const RID chunk_buffer = _mesh_nextgi_rt_ensure_chunk(upload.allocation.chunk);
			if (chunk_buffer.is_null()) {
				for (uint32_t rem = u; rem < p_src.size(); rem++) {
					nextgi_rt_allocator.free_range(p_src[rem].allocation);
				}
				if (p_remaining_other != nullptr) {
					for (const NextGIRTProxyPartUpload &other : *p_remaining_other) {
						nextgi_rt_allocator.free_range(other.allocation);
					}
				}
				_mesh_nextgi_rt_clear_parts(mesh);
				mesh->nextgi_blas_dirty = false;
				return false;
			}
			if (!upload.payload.is_empty()) {
				RD::get_singleton()->buffer_update(chunk_buffer, upload.allocation.offset, upload.payload.size(), upload.payload.ptr());
			}
			NextGIRTPart part;
			part.is_proxy = true;
			part.chunk = upload.allocation.chunk;
			part.allocation_offset = upload.allocation.offset;
			part.allocation_size = upload.allocation.size;
			part.proxy_vertex_offset = upload.proxy_vertex_offset;
			part.proxy_vertex_count = upload.proxy_vertex_count;
			part.proxy_index_offset = upload.proxy_index_offset;
			part.proxy_index_count = upload.proxy_index_count;
			part.first_surface = upload.first_surface;
			part.surface_count = upload.surface_count;
			part.triangle_count = upload.triangle_count;
			part.geometries = upload.geometries;
			r_dst.push_back(part);
		}
		return true;
	};
	if (!upload_parts(uploads, mesh->nextgi_parts, &shadow_uploads) || !upload_parts(shadow_uploads, mesh->nextgi_shadow_parts, nullptr)) {
		return;
	}
	mesh->nextgi_proxy_uploaded = true;
	mesh->nextgi_blas_dirty = !mesh->nextgi_parts.is_empty() || !mesh->nextgi_shadow_parts.is_empty();
	if (nextgi_hit_attributes_enabled && (mesh->nextgi_proxy_attributes_requested || !mesh->nextgi_shadow_parts.is_empty())) {
		_mesh_nextgi_ensure_proxy_attributes(p_mesh, mesh);
	}
	_mesh_nextgi_release_empty_chunks();
}

void MeshStorage::mesh_nextgi_set_hwrt_active(bool p_active) {
	if (nextgi_hwrt_tier_active == p_active) {
		return;
	}
	nextgi_hwrt_tier_active = p_active;
	if (!p_active && RSG::virtual_mesh_storage != nullptr) {
		const uint32_t unset_rt[6] = { UINT32_MAX, UINT32_MAX, UINT32_MAX, 0u, UINT32_MAX, UINT32_MAX };
		const uint32_t slot_count = RSG::virtual_mesh_storage->get_record_count();
		for (uint32_t i = 0; i < slot_count; i++) {
			if (RSG::virtual_mesh_storage->instance_record_get_instance(i).is_valid()) {
				RSG::virtual_mesh_storage->instance_record_set_rt(i, unset_rt);
				RSG::virtual_mesh_storage->instance_record_set_rt_flags(i, 0u);
			}
		}
	}
	const LocalVector<RID> owned = mesh_owner.get_owned_list();
	for (const RID &mesh_rid : owned) {
		const Mesh *mesh = mesh_owner.get_or_null(mesh_rid);
		if (mesh == nullptr || mesh->nextgi_skip_rt_arena) {
			continue;
		}
		if (mesh->nextgi_proxy_uploaded || (RSG::virtual_mesh_storage != nullptr && RSG::virtual_mesh_storage->mesh_has_virtual_geometry(mesh_rid))) {
			mesh_nextgi_sync_vgd_proxy(mesh_rid);
		}
	}
}

// GodotNext: nextgeo_rt_native (#156)
NextGIArenaAllocator::Allocation MeshStorage::mesh_nextgi_rt_arena_allocate(uint32_t p_size) {
	if (!nextgi_rt_enabled || p_size == 0) {
		return NextGIArenaAllocator::Allocation();
	}
	const NextGIArenaAllocator::Allocation allocation = nextgi_rt_allocator.allocate(p_size);
	if (!allocation.is_valid()) {
		return allocation;
	}
	if (_mesh_nextgi_rt_ensure_chunk(allocation.chunk).is_null()) {
		nextgi_rt_allocator.free_range(allocation);
		_mesh_nextgi_release_empty_chunks();
		return NextGIArenaAllocator::Allocation();
	}
	return allocation;
}

void MeshStorage::mesh_nextgi_set_virtual_geometry_changed_callback(NextGIVirtualGeometryChanged p_callback, void *p_userdata) {
	nextgi_vg_changed_callback = p_callback;
	nextgi_vg_changed_userdata = p_userdata;
}

void MeshStorage::mesh_nextgi_rt_arena_free(const NextGIArenaAllocator::Allocation &p_allocation) {
	if (!p_allocation.is_valid()) {
		return;
	}
	nextgi_rt_allocator.free_range(p_allocation);
	_mesh_nextgi_release_empty_chunks();
}

MeshStorage::NextGIRTStats MeshStorage::mesh_nextgi_get_rt_stats() const {
	NextGIRTStats out;
	out.rt_arena_bytes = nextgi_rt_allocator.get_allocated_bytes();
	// GodotNext: nextgi_hit_groups (#130)
	out.rt_attribute_bytes = nextgi_hit_attribute_bytes;
	RenderingDevice *rd = RD::get_singleton();
	const LocalVector<RID> owned = mesh_owner.get_owned_list();
	for (const RID &mesh_rid : owned) {
		const Mesh *mesh = mesh_owner.get_or_null(mesh_rid);
		if (mesh == nullptr || mesh->nextgi_skip_rt_arena) {
			continue;
		}
		// GodotNext: nextgi_hit_groups (#130)
		for (uint32_t i = 0; i < mesh->surface_count; i++) {
			if (mesh->surfaces[i] != nullptr && mesh->surfaces[i]->rt_attr_chunk != UINT32_MAX) {
				out.rt_attribute_surfaces++;
			}
		}
		// GodotNext: nextgi_shadow_policy (#145). The shadow parts count only with a live BLAS. Static shadow parts compact
		// like GI parts, so they count in the compacted bytes too.
		for (const NextGIRTPart &part : mesh->nextgi_shadow_parts) {
			if (part.attr_chunk != UINT32_MAX) {
				out.rt_attribute_surfaces++;
			}
			if (rd != nullptr && part.blas.is_valid()) {
				nextgi_rt_stats_add_part(out, part, rd->acceleration_structure_get_size_bytes(part.blas), true);
			}
		}
		for (const NextGIRTPart &part : mesh->nextgi_parts) {
			if (part.attr_chunk != UINT32_MAX) {
				out.rt_attribute_surfaces++;
			}
			nextgi_rt_stats_add_part(out, part, (rd != nullptr && part.blas.is_valid()) ? rd->acceleration_structure_get_size_bytes(part.blas) : 0, false);
		}
	}
	return out;
}

// GodotNext: nextgi_rt_arena
void MeshStorage::nextgi_rt_stats_add_part(NextGIRTStats &r_stats, const NextGIRTPart &p_part, uint64_t p_current_bytes, bool p_shadow_part) {
	const uint64_t uncompacted = p_part.uncompacted_bytes > 0 ? p_part.uncompacted_bytes : p_current_bytes;
	r_stats.blas_bytes_uncompacted += uncompacted;
	if (p_part.compacted && p_part.blas.is_valid()) {
		r_stats.blas_bytes_compacted += p_current_bytes;
	}
	if (!p_part.is_proxy) {
		return;
	}
	// The proxy's triangles are its GI parts'. Its shadow parts (the surfaces #61 keeps out of them) count in the proxy
	// BLAS parts and bytes.
	if (!p_shadow_part) {
		r_stats.proxy_triangles += p_part.triangle_count;
	}
	if (p_part.blas.is_valid()) {
		r_stats.proxy_blas_parts++;
		r_stats.proxy_blas_bytes_uncompacted += uncompacted;
		if (p_part.compacted) {
			r_stats.proxy_blas_bytes_compacted += p_current_bytes;
		}
	}
}

void MeshStorage::mesh_nextgi_release_cpu_geometry(RID p_mesh) {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL(mesh);
	for (uint32_t i = 0; i < mesh->surface_count; i++) {
		mesh->surfaces[i]->rt_cpu_positions.clear();
		mesh->surfaces[i]->rt_cpu_indices.clear();
	}
}

bool MeshStorage::mesh_nextgi_rt_is_skinned(RID p_mesh) const {
	const Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL_V(mesh, false);
	for (uint32_t i = 0; i < mesh->surface_count; i++) {
		if (mesh->surfaces[i]->format & RSE::ARRAY_FORMAT_BONES) {
			return true;
		}
	}
	return false;
}

// GodotNext: nextgi_skinned_actors (#59)
bool MeshStorage::mesh_instance_get_rt_slot(RID p_instance, uint32_t p_surface, NextGIRTSlotInfo &r_slot) const {
	MeshInstance *mi = mesh_instance_owner.get_or_null(p_instance);
	if (mi == nullptr || p_surface >= mi->surfaces.size()) {
		return false;
	}
	const MeshInstance::Surface &surface = mi->surfaces[p_surface];
	if (surface.rt_arena_chunk == UINT32_MAX || surface.rt_arena_index_count == 0) {
		return false;
	}
	r_slot.chunk = surface.rt_arena_chunk;
	r_slot.bind_vertex_offset = surface.rt_arena_bind_offset;
	r_slot.vertex_offset = surface.rt_arena_offset;
	r_slot.vertex_count = surface.rt_arena_vertex_count;
	r_slot.index_offset = surface.rt_arena_index_offset;
	r_slot.index_count = surface.rt_arena_index_count;
	// GodotNext: nextgi_skinned_alpha_shadows (#302).
	if (mi->mesh != nullptr && p_surface < mi->mesh->surface_count && mi->mesh->surfaces[p_surface] != nullptr) {
		r_slot.attribute_chunk = mi->mesh->surfaces[p_surface]->rt_attr_chunk;
		r_slot.attribute_offset = mi->mesh->surfaces[p_surface]->rt_attr_offset;
	} else {
		r_slot.attribute_chunk = UINT32_MAX;
		r_slot.attribute_offset = 0;
	}
	return true;
}

bool MeshStorage::mesh_nextgi_get_cpu_geometry(RID p_mesh, uint32_t p_surface, Vector<float> &r_positions, Vector<uint32_t> &r_indices) const {
	const Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL_V(mesh, false);
	ERR_FAIL_UNSIGNED_INDEX_V(p_surface, mesh->surface_count, false);
	const Mesh::Surface *surface = mesh->surfaces[p_surface];
	// Deforming surfaces keep the bind-pose copy too (#59 bind-pose cards).
	if (surface->rt_cpu_positions.is_empty() || surface->rt_cpu_indices.is_empty()) {
		return false;
	}
	r_positions = surface->rt_cpu_positions;
	r_indices = surface->rt_cpu_indices;
	return true;
}

int MeshStorage::mesh_get_blend_shape_count(RID p_mesh) const {
	const Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL_V(mesh, -1);
	return mesh->blend_shape_count;
}

void MeshStorage::mesh_set_blend_shape_mode(RID p_mesh, RSE::BlendShapeMode p_mode) {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL(mesh);
	ERR_FAIL_INDEX((int)p_mode, 2);

	mesh->blend_shape_mode = p_mode;
}

RSE::BlendShapeMode MeshStorage::mesh_get_blend_shape_mode(RID p_mesh) const {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL_V(mesh, RSE::BLEND_SHAPE_MODE_NORMALIZED);
	return mesh->blend_shape_mode;
}

void MeshStorage::mesh_surface_update_vertex_region(RID p_mesh, int p_surface, int p_offset, const Vector<uint8_t> &p_data) {
	ERR_FAIL_COND(p_data.is_empty());
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL(mesh);
	ERR_FAIL_UNSIGNED_INDEX((uint32_t)p_surface, mesh->surface_count);
	ERR_FAIL_COND(mesh->surfaces[p_surface]->vertex_buffer.is_null());
	// GodotNext: sdf_keep_on_edit (#252). The mesh keeps the field it has, as UE: a mesh
	// distance field is never rebuilt for an edit, and runtime generation (plan §21.2 L2) is
	// only for meshes that arrive without one.
	sdf_atlas.note_vertex_region_update(p_mesh);

	uint64_t data_size = p_data.size();
	const uint8_t *r = p_data.ptr();

	RD::get_singleton()->buffer_update(mesh->surfaces[p_surface]->vertex_buffer, p_offset, data_size, r);
	mesh->content_serial++; // GodotNext: path_tracer (#167)
	// GodotNext: nextgi_rt_registry
	// GodotNext: ps_swrt_trace (#186, #188). The CPU copy and the update note follow the kept CPU
	// copies, also without ray query; the arena upload and the BLAS flag need the RT arena.
	Mesh::Surface *surface = mesh->surfaces[p_surface];
	const uint32_t pos_bytes = uint32_t(surface->rt_cpu_positions.size()) * sizeof(float);
	const bool in_arena = surface->rt_chunk != UINT32_MAX && surface->rt_chunk < nextgi_rt_chunks.size();
	const bool float_positions = !(surface->format & RSE::ARRAY_FLAG_COMPRESS_ATTRIBUTES);
	const NextGIRTVertexUpdate plan = nextgi_rt_plan_vertex_update(nextgi_rt_enabled, nextgi_cpu_geometry_enabled, uint32_t(p_offset) < pos_bytes, in_arena, float_positions);
	if (plan.patch_cpu_copy) {
		const uint32_t count = MIN(uint32_t(data_size), pos_bytes - uint32_t(p_offset));
		nextgi_rt_patch_positions(surface->rt_cpu_positions, uint32_t(p_offset), r, count);
		if (plan.upload_arena) {
			RD::get_singleton()->buffer_update(nextgi_rt_chunks[surface->rt_chunk].buffer, surface->rt_vertex_offset + uint32_t(p_offset), count, r);
		}
	}
	if (plan.mark_blas_dirty) {
		mesh->nextgi_blas_dirty = true;
	}
	if (plan.note_update) {
		mesh_nextgi_rt_note_vertex_update(p_mesh);
	}
	// GodotNext: nextgi_hit_groups (#130). The vertex buffer holds the normals and tangents.
	_mesh_nextgi_hit_patch_attributes(surface, false, uint32_t(p_offset), p_data);
}

void MeshStorage::mesh_surface_update_attribute_region(RID p_mesh, int p_surface, int p_offset, const Vector<uint8_t> &p_data) {
	ERR_FAIL_COND(p_data.is_empty());
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL(mesh);
	ERR_FAIL_UNSIGNED_INDEX((uint32_t)p_surface, mesh->surface_count);
	ERR_FAIL_COND(mesh->surfaces[p_surface]->attribute_buffer.is_null());

	uint64_t data_size = p_data.size();
	const uint8_t *r = p_data.ptr();

	RD::get_singleton()->buffer_update(mesh->surfaces[p_surface]->attribute_buffer, p_offset, data_size, r);
	mesh->content_serial++; // GodotNext: path_tracer (#167)
	// GodotNext: nextgi_hit_groups (#130). The attribute buffer holds the colors and UVs.
	_mesh_nextgi_hit_patch_attributes(mesh->surfaces[p_surface], true, uint32_t(p_offset), p_data);
}

void MeshStorage::mesh_surface_update_skin_region(RID p_mesh, int p_surface, int p_offset, const Vector<uint8_t> &p_data) {
	ERR_FAIL_COND(p_data.is_empty());
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL(mesh);
	ERR_FAIL_UNSIGNED_INDEX((uint32_t)p_surface, mesh->surface_count);
	ERR_FAIL_COND(mesh->surfaces[p_surface]->skin_buffer.is_null());

	uint64_t data_size = p_data.size();
	const uint8_t *r = p_data.ptr();

	RD::get_singleton()->buffer_update(mesh->surfaces[p_surface]->skin_buffer, p_offset, data_size, r);
	mesh->content_serial++; // GodotNext: path_tracer (#167)
}

void RendererRD::MeshStorage::mesh_surface_update_index_region(RID p_mesh, int p_surface, int p_offset, const Vector<uint8_t> &p_data) {
	ERR_FAIL_COND(p_data.is_empty());
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL(mesh);
	ERR_FAIL_UNSIGNED_INDEX((uint32_t)p_surface, mesh->surface_count);
	ERR_FAIL_COND(mesh->surfaces[p_surface]->index_buffer.is_null());

	uint64_t data_size = p_data.size();
	const uint8_t *r = p_data.ptr();

	RD::get_singleton()->buffer_update(mesh->surfaces[p_surface]->index_buffer, p_offset, data_size, r);
}

RID MeshStorage::mesh_surface_get_vertex_buffer_rd_rid(RID p_mesh, int p_surface) const {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL_V(mesh, RID());
	ERR_FAIL_UNSIGNED_INDEX_V((uint32_t)p_surface, mesh->surface_count, RID());
	return mesh->surfaces[p_surface]->vertex_buffer;
}

RID MeshStorage::mesh_surface_get_attribute_buffer_rd_rid(RID p_mesh, int p_surface) const {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL_V(mesh, RID());
	ERR_FAIL_UNSIGNED_INDEX_V((uint32_t)p_surface, mesh->surface_count, RID());
	return mesh->surfaces[p_surface]->attribute_buffer;
}

RID MeshStorage::mesh_surface_get_skin_buffer_rd_rid(RID p_mesh, int p_surface) const {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL_V(mesh, RID());
	ERR_FAIL_UNSIGNED_INDEX_V((uint32_t)p_surface, mesh->surface_count, RID());
	return mesh->surfaces[p_surface]->skin_buffer;
}

RID MeshStorage::mesh_surface_get_index_buffer_rd_rid(RID p_mesh, int p_surface) const {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL_V(mesh, RID());
	ERR_FAIL_UNSIGNED_INDEX_V((uint32_t)p_surface, mesh->surface_count, RID());
	return mesh->surfaces[p_surface]->index_buffer;
}

void MeshStorage::mesh_surface_set_material(RID p_mesh, int p_surface, RID p_material) {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL(mesh);
	ERR_FAIL_UNSIGNED_INDEX((uint32_t)p_surface, mesh->surface_count);
	mesh->surfaces[p_surface]->material = p_material;

	if (!mesh->nextgi_skip_rt_arena) {
		if (mesh->nextgi_proxy_uploaded) {
			mesh->nextgi_proxy_uploaded = false;
			mesh_nextgi_sync_vgd_proxy(p_mesh);
		} else if (nextgi_rt_enabled && (RSG::virtual_mesh_storage == nullptr || !RSG::virtual_mesh_storage->mesh_has_virtual_geometry(p_mesh))) {
			mesh->nextgi_blas_dirty = true;
		}
	}

	mesh->dependency.changed_notify(Dependency::DEPENDENCY_CHANGED_MATERIAL);
	mesh->material_cache.clear();
}

RID MeshStorage::mesh_surface_get_material(RID p_mesh, int p_surface) const {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL_V(mesh, RID());
	ERR_FAIL_UNSIGNED_INDEX_V((uint32_t)p_surface, mesh->surface_count, RID());

	return mesh->surfaces[p_surface]->material;
}

RenderingServerTypes::SurfaceData MeshStorage::mesh_get_surface(RID p_mesh, int p_surface) const {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL_V(mesh, RenderingServerTypes::SurfaceData());
	ERR_FAIL_UNSIGNED_INDEX_V((uint32_t)p_surface, mesh->surface_count, RenderingServerTypes::SurfaceData());

	Mesh::Surface &s = *mesh->surfaces[p_surface];

	RenderingServerTypes::SurfaceData sd;
	sd.format = s.format;
	if (s.vertex_buffer.is_valid()) {
		sd.vertex_data = RD::get_singleton()->buffer_get_data(s.vertex_buffer);
		// When using an uncompressed buffer with normals, but without tangents, we have to trim the padding.
		if (!(s.format & RSE::ARRAY_FLAG_COMPRESS_ATTRIBUTES) && (s.format & RSE::ARRAY_FORMAT_NORMAL) && !(s.format & RSE::ARRAY_FORMAT_TANGENT)) {
			sd.vertex_data.resize(sd.vertex_data.size() - sizeof(uint16_t) * 2);
		}
	}
	if (s.attribute_buffer.is_valid()) {
		sd.attribute_data = RD::get_singleton()->buffer_get_data(s.attribute_buffer);
	}
	if (s.skin_buffer.is_valid()) {
		sd.skin_data = RD::get_singleton()->buffer_get_data(s.skin_buffer);
	}
	sd.vertex_count = s.vertex_count;
	sd.index_count = s.index_count;
	sd.primitive = s.primitive;

	if (sd.index_count) {
		sd.index_data = RD::get_singleton()->buffer_get_data(s.index_buffer);
	}
	sd.aabb = s.aabb;
	sd.uv_scale = s.uv_scale;
	for (uint32_t i = 0; i < s.lod_count; i++) {
		RenderingServerTypes::SurfaceData::LOD lod;
		lod.edge_length = s.lods[i].edge_length;
		lod.index_data = RD::get_singleton()->buffer_get_data(s.lods[i].index_buffer);
		sd.lods.push_back(lod);
	}

	sd.bone_aabbs = s.bone_aabbs;
	sd.mesh_to_skeleton_xform = s.mesh_to_skeleton_xform;

	if (s.blend_shape_buffer.is_valid()) {
		sd.blend_shape_data = RD::get_singleton()->buffer_get_data(s.blend_shape_buffer);
	}

	return sd;
}

int MeshStorage::mesh_get_surface_count(RID p_mesh) const {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL_V(mesh, 0);
	return mesh->surface_count;
}

void MeshStorage::mesh_set_custom_aabb(RID p_mesh, const AABB &p_aabb) {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL(mesh);
	mesh->custom_aabb = p_aabb;

	mesh->dependency.changed_notify(Dependency::DEPENDENCY_CHANGED_AABB);
}

AABB MeshStorage::mesh_get_custom_aabb(RID p_mesh) const {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL_V(mesh, AABB());
	return mesh->custom_aabb;
}

AABB MeshStorage::mesh_get_aabb(RID p_mesh, RID p_skeleton) {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL_V(mesh, AABB());

	if (mesh->custom_aabb != AABB()) {
		return mesh->custom_aabb;
	}

	Skeleton *skeleton = skeleton_owner.get_or_null(p_skeleton);

	// A mesh can be shared by multiple skeletons and we need to avoid using the AABB from a different skeleton.
	if (!skeleton || skeleton->size == 0 || (mesh->skeleton_aabb_version == skeleton->version && mesh->skeleton_aabb_rid == p_skeleton)) {
		return RSG::virtual_mesh_storage != nullptr ? RSG::virtual_mesh_storage->mesh_get_culling_aabb(p_mesh, mesh->aabb) : mesh->aabb;
	}

	AABB aabb;

	for (uint32_t i = 0; i < mesh->surface_count; i++) {
		AABB laabb;
		const Mesh::Surface &surface = *mesh->surfaces[i];
		if ((surface.format & RSE::ARRAY_FORMAT_BONES) && surface.bone_aabbs.size()) {
			int bs = surface.bone_aabbs.size();
			const AABB *skbones = surface.bone_aabbs.ptr();

			int sbs = skeleton->size;
			ERR_CONTINUE(bs > sbs);
			const float *baseptr = skeleton->data.ptr();

			bool found_bone_aabb = false;

			if (skeleton->use_2d) {
				for (int j = 0; j < bs; j++) {
					if (skbones[j].size == Vector3(-1, -1, -1)) {
						continue; //bone is unused
					}

					const float *dataptr = baseptr + j * 8;

					Transform3D mtx;

					mtx.basis.rows[0][0] = dataptr[0];
					mtx.basis.rows[0][1] = dataptr[1];
					mtx.origin.x = dataptr[3];

					mtx.basis.rows[1][0] = dataptr[4];
					mtx.basis.rows[1][1] = dataptr[5];
					mtx.origin.y = dataptr[7];

					// Transform bounds to skeleton's space before applying animation data.
					AABB baabb = surface.mesh_to_skeleton_xform.xform(skbones[j]);
					baabb = mtx.xform(baabb);

					if (!found_bone_aabb) {
						laabb = baabb;
						found_bone_aabb = true;
					} else {
						laabb.merge_with(baabb);
					}
				}
			} else {
				for (int j = 0; j < bs; j++) {
					if (skbones[j].size == Vector3(-1, -1, -1)) {
						continue; //bone is unused
					}

					const float *dataptr = baseptr + j * 12;

					Transform3D mtx;

					mtx.basis.rows[0][0] = dataptr[0];
					mtx.basis.rows[0][1] = dataptr[1];
					mtx.basis.rows[0][2] = dataptr[2];
					mtx.origin.x = dataptr[3];
					mtx.basis.rows[1][0] = dataptr[4];
					mtx.basis.rows[1][1] = dataptr[5];
					mtx.basis.rows[1][2] = dataptr[6];
					mtx.origin.y = dataptr[7];
					mtx.basis.rows[2][0] = dataptr[8];
					mtx.basis.rows[2][1] = dataptr[9];
					mtx.basis.rows[2][2] = dataptr[10];
					mtx.origin.z = dataptr[11];

					// Transform bounds to skeleton's space before applying animation data.
					AABB baabb = surface.mesh_to_skeleton_xform.xform(skbones[j]);
					baabb = mtx.xform(baabb);

					if (!found_bone_aabb) {
						laabb = baabb;
						found_bone_aabb = true;
					} else {
						laabb.merge_with(baabb);
					}
				}
			}

			if (found_bone_aabb) {
				// Transform skeleton bounds back to mesh's space if any animated AABB applied.
				laabb = surface.mesh_to_skeleton_xform.affine_inverse().xform(laabb);
			}

			if (laabb.size == Vector3()) {
				laabb = surface.aabb;
			}
		} else {
			laabb = surface.aabb;
		}

		if (i == 0) {
			aabb = laabb;
		} else {
			aabb.merge_with(laabb);
		}
	}

	mesh->aabb = aabb;

	mesh->skeleton_aabb_version = skeleton->version;
	mesh->skeleton_aabb_rid = p_skeleton;
	return aabb;
}

void MeshStorage::mesh_set_path(RID p_mesh, const String &p_path) {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL(mesh);

	mesh->path = p_path;
}

String MeshStorage::mesh_get_path(RID p_mesh) const {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL_V(mesh, String());

	return mesh->path;
}

void MeshStorage::mesh_set_shadow_mesh(RID p_mesh, RID p_shadow_mesh) {
	ERR_FAIL_COND_MSG(p_mesh == p_shadow_mesh, "Cannot set a mesh as its own shadow mesh.");
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL(mesh);

	Mesh *shadow_mesh = mesh_owner.get_or_null(mesh->shadow_mesh);
	if (shadow_mesh) {
		shadow_mesh->shadow_owners.erase(mesh);
	}
	mesh->shadow_mesh = p_shadow_mesh;

	shadow_mesh = mesh_owner.get_or_null(mesh->shadow_mesh);

	if (shadow_mesh) {
		shadow_mesh->shadow_owners.insert(mesh);
	}

	mesh->dependency.changed_notify(Dependency::DEPENDENCY_CHANGED_MESH);
}

void MeshStorage::mesh_clear(RID p_mesh) {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL(mesh);
	if (!mesh->nextgi_skip_rt_arena) {
		_mesh_clear_virtual_proxies(mesh);
	}
	// GodotNext: ps_mesh_sdf_atlas (#185). No dangling pool slots.
	sdf_atlas.unregister_mesh(p_mesh);

	// Clear instance data before mesh data.
	for (MeshInstance *mi : mesh->instances) {
		_mesh_instance_clear(mi);
	}

	for (uint32_t i = 0; i < mesh->surface_count; i++) {
		_mesh_surface_clear(mesh, i);
	}
	if (mesh->surfaces) {
		memfree(mesh->surfaces);
	}

	mesh->surfaces = nullptr;
	mesh->surface_count = 0;
	mesh->material_cache.clear();
	mesh->has_bone_weights = false;
	mesh->aabb = AABB();
	mesh->dependency.changed_notify(Dependency::DEPENDENCY_CHANGED_MESH);

	for (Mesh *E : mesh->shadow_owners) {
		Mesh *shadow_owner = E;
		shadow_owner->shadow_mesh = RID();
		shadow_owner->dependency.changed_notify(Dependency::DEPENDENCY_CHANGED_MESH);
	}
}

void MeshStorage::mesh_surface_remove(RID p_mesh, int p_surface) {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL(mesh);
	ERR_FAIL_UNSIGNED_INDEX((uint32_t)p_surface, mesh->surface_count);

	// Clear instance data before mesh data.
	for (MeshInstance *mi : mesh->instances) {
		_mesh_instance_remove_surface(mi, p_surface);
	}

	_mesh_surface_clear(mesh, p_surface);

	if ((uint32_t)p_surface < mesh->surface_count - 1) {
		memmove(mesh->surfaces + p_surface, mesh->surfaces + p_surface + 1, sizeof(Mesh::Surface *) * (mesh->surface_count - (p_surface + 1)));
	}
	mesh->surfaces = (Mesh::Surface **)memrealloc(mesh->surfaces, sizeof(Mesh::Surface *) * (mesh->surface_count - 1));
	--mesh->surface_count;

	mesh->material_cache.clear();

	mesh->skeleton_aabb_version = 0;

	if (mesh->has_bone_weights) {
		mesh->has_bone_weights = false;
		for (uint32_t i = 0; i < mesh->surface_count; i++) {
			if (mesh->surfaces[i]->format & RSE::ARRAY_FORMAT_BONES) {
				mesh->has_bone_weights = true;
				break;
			}
		}
	}

	if (mesh->surface_count == 0) {
		mesh->aabb = AABB();
	} else {
		mesh->aabb = mesh->surfaces[0]->aabb;
		for (uint32_t i = 1; i < mesh->surface_count; i++) {
			mesh->aabb.merge_with(mesh->surfaces[i]->aabb);
		}
	}

	mesh->dependency.changed_notify(Dependency::DEPENDENCY_CHANGED_MESH);

	for (Mesh *E : mesh->shadow_owners) {
		Mesh *shadow_owner = E;
		shadow_owner->shadow_mesh = RID();
		shadow_owner->dependency.changed_notify(Dependency::DEPENDENCY_CHANGED_MESH);
	}
}

void MeshStorage::mesh_debug_usage(List<RenderingServerTypes::MeshInfo> *r_info) {
	for (const RID &mesh_rid : mesh_owner.get_owned_list()) {
		Mesh *mesh = mesh_owner.get_or_null(mesh_rid);
		if (!mesh) {
			continue;
		}
		RenderingServerTypes::MeshInfo mesh_info;
		mesh_info.mesh = mesh_rid;
		mesh_info.path = mesh->path;

		for (uint32_t surface_index = 0; surface_index < mesh->surface_count; surface_index++) {
			MeshStorage::Mesh::Surface *surface = mesh->surfaces[surface_index];

			mesh_info.vertex_buffer_size += surface->vertex_buffer_size;
			mesh_info.attribute_buffer_size += surface->attribute_buffer_size;
			mesh_info.skin_buffer_size += surface->skin_buffer_size;
			mesh_info.index_buffer_size += surface->index_buffer_size;
			mesh_info.blend_shape_buffer_size += surface->blend_shape_buffer_size;
			mesh_info.vertex_count += surface->vertex_count;

			for (uint32_t lod_index = 0; lod_index < surface->lod_count; lod_index++) {
				mesh_info.lod_index_buffers_size += surface->lods[lod_index].index_buffer_size;
			}
		}

		r_info->push_back(mesh_info);
	}
}

RendererMeshStorage::GeometryMemoryReport MeshStorage::get_geometry_memory_report() const {
	GeometryMemoryReport report;
	const LocalVector<RID> owned = mesh_owner.get_owned_list();
	HashSet<RID> shadow_rids;
	for (const RID &mesh_rid : owned) {
		const Mesh *mesh = mesh_owner.get_or_null(mesh_rid);
		if (mesh != nullptr && mesh->shadow_mesh.is_valid() && mesh->shadow_mesh != mesh_rid) {
			shadow_rids.insert(mesh->shadow_mesh);
		}
	}
	for (const RID &mesh_rid : owned) {
		const Mesh *mesh = mesh_owner.get_or_null(mesh_rid);
		if (mesh == nullptr || mesh->nextgi_skip_rt_arena) {
			continue;
		}
		const bool is_shadow = shadow_rids.has(mesh_rid);
		const bool has_vg = RSG::virtual_mesh_storage != nullptr && RSG::virtual_mesh_storage->mesh_has_virtual_geometry(mesh_rid);
		const bool stripped = has_vg && RSG::virtual_mesh_storage->mesh_is_stripped_to_coarse(mesh_rid);
		for (uint32_t surface_index = 0; surface_index < mesh->surface_count; surface_index++) {
			const Mesh::Surface *surface = mesh->surfaces[surface_index];
			if (surface == nullptr) {
				continue;
			}
			const uint64_t surf_bytes = surface->vertex_buffer_size + surface->attribute_buffer_size + surface->skin_buffer_size + uint64_t(surface->index_buffer_size) + surface->blend_shape_buffer_size;
			uint64_t lod_bytes = 0;
			for (uint32_t lod_index = 0; lod_index < surface->lod_count; lod_index++) {
				lod_bytes += uint64_t(surface->lods[lod_index].index_buffer_size);
			}
			if (is_shadow) {
				report.shadow_mesh += surf_bytes + lod_bytes;
			} else if (stripped && surface->lod_count == 0 && RSG::virtual_mesh_storage->mesh_surface_is_virtual(mesh_rid, surface_index)) {
				report.coarse_fallback += surf_bytes;
			} else {
				report.authored_remainder += surf_bytes;
				report.lods += lod_bytes;
			}
		}
		if (has_vg && mesh->virtual_proxy_mesh.is_valid()) {
			const Mesh *proxy_mesh = mesh_owner.get_or_null(mesh->virtual_proxy_mesh);
			if (proxy_mesh != nullptr) {
				for (uint32_t ps = 0; ps < proxy_mesh->surface_count; ps++) {
					const Mesh::Surface *psurf = proxy_mesh->surfaces[ps];
					if (psurf != nullptr) {
						report.coarse_fallback += psurf->vertex_buffer_size + psurf->attribute_buffer_size + psurf->skin_buffer_size + uint64_t(psurf->index_buffer_size) + psurf->blend_shape_buffer_size;
					}
				}
			}
		}
	}
	report.rt_arena = uint64_t(nextgi_rt_chunks.size()) * uint64_t(nextgi_rt_allocator.get_chunk_size());
	if (nextgi_rt_chunk_address_buffer.is_valid()) {
		report.rt_arena += uint64_t(MAX(nextgi_rt_chunks.size(), 1u)) * sizeof(uint64_t);
	}
	return report;
}

bool MeshStorage::mesh_needs_instance(RID p_mesh, bool p_has_skeleton) {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL_V(mesh, false);

	return mesh->blend_shape_count > 0 || (mesh->has_bone_weights && p_has_skeleton);
}

Dependency *MeshStorage::mesh_get_dependency(RID p_mesh) const {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	ERR_FAIL_NULL_V(mesh, nullptr);

	return &mesh->dependency;
}

/* MESH INSTANCE */

RID MeshStorage::mesh_instance_create(RID p_base) {
	Mesh *mesh = mesh_owner.get_or_null(p_base);
	ERR_FAIL_NULL_V(mesh, RID());

	RID rid = mesh_instance_owner.make_rid();
	MeshInstance *mi = mesh_instance_owner.get_or_null(rid);

	mi->mesh = mesh;

	for (uint32_t i = 0; i < mesh->surface_count; i++) {
		_mesh_instance_add_surface(mi, mesh, i);
	}

	mi->I = mesh->instances.push_back(mi);

	mi->dirty = true;

	return rid;
}

void MeshStorage::mesh_instance_free(RID p_rid) {
	MeshInstance *mi = mesh_instance_owner.get_or_null(p_rid);
	_mesh_instance_clear(mi);
	mi->mesh->instances.erase(mi->I);
	mi->I = nullptr;

	mesh_instance_owner.free(p_rid);
}

void MeshStorage::mesh_instance_set_skeleton(RID p_mesh_instance, RID p_skeleton) {
	MeshInstance *mi = mesh_instance_owner.get_or_null(p_mesh_instance);
	if (mi->skeleton == p_skeleton) {
		return;
	}
	mi->skeleton = p_skeleton;
	mi->skeleton_version = 0;
	mi->dirty = true;
}

void MeshStorage::mesh_instance_set_blend_shape_weight(RID p_mesh_instance, int p_shape, float p_weight) {
	MeshInstance *mi = mesh_instance_owner.get_or_null(p_mesh_instance);
	ERR_FAIL_NULL(mi);
	ERR_FAIL_INDEX(p_shape, (int)mi->blend_weights.size());
	mi->blend_weights[p_shape] = p_weight;
	mi->weights_dirty = true;
	//will be eventually updated
}

void MeshStorage::_mesh_instance_clear(MeshInstance *mi) {
	while (mi->surfaces.size()) {
		_mesh_instance_remove_surface(mi, mi->surfaces.size() - 1);
	}
	mi->dirty = false;
}

void MeshStorage::_mesh_instance_add_surface(MeshInstance *mi, Mesh *mesh, uint32_t p_surface) {
	if (mesh->blend_shape_count > 0 && mi->blend_weights_buffer.is_null()) {
		mi->blend_weights.resize(mesh->blend_shape_count);
		for (float &weight : mi->blend_weights) {
			weight = 0;
		}
		mi->blend_weights_buffer = RD::get_singleton()->storage_buffer_create(sizeof(float) * mi->blend_weights.size(), mi->blend_weights.span().reinterpret<uint8_t>());
		mi->weights_dirty = true;
	}

	MeshInstance::Surface s;
	if ((mesh->blend_shape_count > 0 || (mesh->surfaces[p_surface]->format & RSE::ARRAY_FORMAT_BONES)) && mesh->surfaces[p_surface]->vertex_buffer_size > 0) {
		_mesh_instance_add_surface_buffer(mi, mesh, &s, p_surface, 0);
	}

	mi->surfaces.push_back(s);
	mi->dirty = true;
}

void MeshStorage::_mesh_instance_add_surface_buffer(MeshInstance *mi, Mesh *mesh, MeshInstance::Surface *s, uint32_t p_surface, uint32_t p_buffer_index) {
	s->vertex_buffer[p_buffer_index] = RD::get_singleton()->vertex_buffer_create(mesh->surfaces[p_surface]->vertex_buffer_size, Vector<uint8_t>(), RD::BUFFER_CREATION_AS_STORAGE_BIT);

	// GodotNext: nextgi_skinned_actors (#59). One posed slot per skinned instance surface:
	// posed xyz float vertices, then the coarsest-LOD index copy. A hit reads vertices and
	// indices from this single chunk, so NextGISurfaceRecord keeps its 16-byte layout (§6.3).
	if (p_buffer_index == 0 && nextgi_rt_enabled && (mesh->surfaces[p_surface]->format & RSE::ARRAY_FORMAT_BONES)) {
		const Mesh::Surface *mesh_surface = mesh->surfaces[p_surface];
		if (!mesh_surface->rt_cpu_indices.is_empty() && mesh_surface->rt_cpu_positions.size() == mesh_surface->vertex_count * 3) {
			// [bind-pose vertices][posed vertices][coarsest-LOD indices], each 16-byte aligned.
			const uint32_t vertex_bytes = mesh_surface->vertex_count * 3u * uint32_t(sizeof(float));
			const uint32_t posed_offset_in_allocation = (vertex_bytes + NEXTGI_RT_ALIGNMENT - 1) & ~uint32_t(NEXTGI_RT_ALIGNMENT - 1);
			const uint32_t index_offset_in_allocation = (posed_offset_in_allocation + vertex_bytes + NEXTGI_RT_ALIGNMENT - 1) & ~uint32_t(NEXTGI_RT_ALIGNMENT - 1);
			const uint32_t index_bytes = uint32_t(mesh_surface->rt_cpu_indices.size()) * uint32_t(sizeof(uint32_t));
			const NextGIArenaAllocator::Allocation allocation = nextgi_rt_allocator.allocate(index_offset_in_allocation + index_bytes);
			if (allocation.is_valid()) {
				const RID chunk_buffer = _mesh_nextgi_rt_ensure_chunk(allocation.chunk);
				if (chunk_buffer.is_valid()) {
					// The bind-pose copy stays fixed; D6 samples its cards at the posed hit's triangle.
					RD::get_singleton()->buffer_update(chunk_buffer, allocation.offset, vertex_bytes, mesh_surface->rt_cpu_positions.ptr());
					RD::get_singleton()->buffer_update(chunk_buffer, allocation.offset + index_offset_in_allocation, index_bytes, mesh_surface->rt_cpu_indices.ptr());
					s->rt_arena_chunk = allocation.chunk;
					s->rt_arena_bind_offset = allocation.offset;
					s->rt_arena_offset = allocation.offset + posed_offset_in_allocation;
					s->rt_arena_index_offset = allocation.offset + index_offset_in_allocation;
					s->rt_arena_vertex_count = mesh_surface->vertex_count;
					s->rt_arena_index_count = uint32_t(mesh_surface->rt_cpu_indices.size());
					s->rt_arena_size = allocation.size;
				} else {
					nextgi_rt_allocator.free_range(allocation);
				}
			}
		}
	}

	Vector<RD::Uniform> uniforms;
	{
		RD::Uniform u;
		u.binding = 1;
		u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
		u.append_id(s->vertex_buffer[p_buffer_index]);
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.binding = 2;
		u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
		if (mi->blend_weights_buffer.is_valid()) {
			u.append_id(mi->blend_weights_buffer);
		} else {
			u.append_id(default_rd_storage_buffer);
		}
		uniforms.push_back(u);
	}
	s->uniform_set[p_buffer_index] = RD::get_singleton()->uniform_set_create(uniforms, skeleton_shader.version_shader[0], SkeletonShader::UNIFORM_SET_INSTANCE);
}

void MeshStorage::_mesh_instance_remove_surface(MeshInstance *mi, int p_surface) {
	MeshInstance::Surface &surface = mi->surfaces[p_surface];

	// GodotNext: nextgi_skinned_actors (#59). Free the uniform set before any chunk release, and check
	// validity in case a chunk buffer release already cascade-freed it in RenderingDevice.
	if (surface.rt_arena_uniform_set.is_valid()) {
		if (RD::get_singleton()->uniform_set_is_valid(surface.rt_arena_uniform_set)) {
			RD::get_singleton()->free_rid(surface.rt_arena_uniform_set);
		}
		surface.rt_arena_uniform_set = RID();
	}
	if (surface.rt_arena_chunk != UINT32_MAX) {
		NextGIArenaAllocator::Allocation allocation;
		allocation.chunk = surface.rt_arena_chunk;
		allocation.offset = surface.rt_arena_bind_offset;
		allocation.size = surface.rt_arena_size;
		nextgi_rt_allocator.free_range(allocation);
		surface.rt_arena_chunk = UINT32_MAX;
		surface.rt_arena_bind_offset = 0;
		surface.rt_arena_offset = 0;
		surface.rt_arena_index_offset = 0;
		surface.rt_arena_vertex_count = 0;
		surface.rt_arena_index_count = 0;
		surface.rt_arena_size = 0;
		_mesh_nextgi_release_empty_chunks();
	}

	if (surface.versions) {
		for (uint32_t j = 0; j < surface.version_count; j++) {
			RD::get_singleton()->free_rid(surface.versions[j].vertex_array);
		}
		memfree(surface.versions);
	}
	for (uint32_t i = 0; i < 2; i++) {
		if (surface.vertex_buffer[i].is_valid()) {
			RD::get_singleton()->free_rid(surface.vertex_buffer[i]);
		}
	}

	mi->surfaces.remove_at(p_surface);

	if (mi->surfaces.is_empty()) {
		if (mi->blend_weights_buffer.is_valid()) {
			RD::get_singleton()->free_rid(mi->blend_weights_buffer);
			mi->blend_weights_buffer = RID();
		}

		mi->blend_weights.clear();
		mi->weights_dirty = false;
		mi->skeleton_version = 0;
	}
	mi->dirty = true;
}

void MeshStorage::mesh_instance_check_for_update(RID p_mesh_instance) {
	MeshInstance *mi = mesh_instance_owner.get_or_null(p_mesh_instance);

	bool needs_update = mi->dirty;

	if (mi->weights_dirty && !mi->weight_update_list.in_list()) {
		dirty_mesh_instance_weights.add(&mi->weight_update_list);
		needs_update = true;
	}

	if (mi->array_update_list.in_list()) {
		return;
	}

	if (!needs_update && mi->skeleton.is_valid()) {
		Skeleton *sk = skeleton_owner.get_or_null(mi->skeleton);
		if (sk && sk->version != mi->skeleton_version) {
			needs_update = true;
		}
	}

	if (needs_update) {
		dirty_mesh_instance_arrays.add(&mi->array_update_list);
	}
}

void MeshStorage::mesh_instance_set_canvas_item_transform(RID p_mesh_instance, const Transform2D &p_transform) {
	MeshInstance *mi = mesh_instance_owner.get_or_null(p_mesh_instance);
	mi->canvas_item_transform_2d = p_transform;
}

void MeshStorage::update_mesh_instances() {
	_poll_sdf_jobs();
	while (dirty_mesh_instance_weights.first()) {
		MeshInstance *mi = dirty_mesh_instance_weights.first()->self();

		if (mi->blend_weights_buffer.is_valid()) {
			RD::get_singleton()->buffer_update(mi->blend_weights_buffer, 0, mi->blend_weights.size() * sizeof(float), mi->blend_weights.ptr());
		}
		dirty_mesh_instance_weights.remove(&mi->weight_update_list);
		mi->weights_dirty = false;
	}
	if (dirty_mesh_instance_arrays.first() == nullptr) {
		return; //nothing to do
	}

	//process skeletons and blend shapes
	uint64_t frame = RSG::rasterizer->get_frame_number();
	bool uses_motion_vectors = (RSG::viewport->get_num_viewports_with_motion_vectors() > 0) || (RendererCompositorStorage::get_singleton()->get_num_compositor_effects_with_motion_vectors() > 0);
	RD::ComputeListID compute_list = RD::get_singleton()->compute_list_begin();

	while (dirty_mesh_instance_arrays.first()) {
		MeshInstance *mi = dirty_mesh_instance_arrays.first()->self();

		Skeleton *sk = skeleton_owner.get_or_null(mi->skeleton);

		for (uint32_t i = 0; i < mi->surfaces.size(); i++) {
			if (mi->surfaces[i].uniform_set[0].is_null() || mi->mesh->surfaces[i]->uniform_set.is_null()) {
				// Skip over mesh instances that don't require their own uniform buffers.
				continue;
			}

			mi->surfaces[i].previous_buffer = mi->surfaces[i].current_buffer;

			if (uses_motion_vectors && mi->surfaces[i].last_change && (frame - mi->surfaces[i].last_change) <= 2) {
				// Use a 2-frame tolerance so that stepped skeletal animations have correct motion vectors
				// (stepped animation is common for distant NPCs).
				uint32_t new_buffer_index = mi->surfaces[i].current_buffer ^ 1;

				if (mi->surfaces[i].uniform_set[new_buffer_index].is_null()) {
					// Create the new vertex buffer on demand where the result for the current frame will be stored.
					_mesh_instance_add_surface_buffer(mi, mi->mesh, &mi->surfaces[i], i, new_buffer_index);
				}

				mi->surfaces[i].current_buffer = new_buffer_index;
			}

			mi->surfaces[i].last_change = frame;

			RID mi_surface_uniform_set = mi->surfaces[i].uniform_set[mi->surfaces[i].current_buffer];
			if (mi_surface_uniform_set.is_null()) {
				continue;
			}

			bool array_is_2d = mi->mesh->surfaces[i]->format & RSE::ARRAY_FLAG_USE_2D_VERTICES;
			const bool write_rt_arena = !array_is_2d && mi->surfaces[i].rt_arena_chunk != UINT32_MAX;
			// GodotNext: path_tracer (#167). The posed slot changes in place; the path tracer restarts on it.
			if (write_rt_arena) {
				mi->rt_pose_serial++;
			}
			const int mode = array_is_2d ? SkeletonShader::SHADER_MODE_2D : SkeletonShader::SHADER_MODE_3D;
			RD::get_singleton()->compute_list_bind_compute_pipeline(compute_list, write_rt_arena ? skeleton_shader.pipeline_rt[mode] : skeleton_shader.pipeline[mode]);
			{
				// GodotNext: nextgi_skinned_actors (#59). The skeleton shader always
				// declares set 3: bind the posed slot's chunk, or the default buffer
				// while NextGI is off.
				if (mi->surfaces[i].rt_arena_uniform_set.is_null() || !RD::get_singleton()->uniform_set_is_valid(mi->surfaces[i].rt_arena_uniform_set)) {
					RD::Uniform arena_uniform;
					arena_uniform.binding = 0;
					arena_uniform.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
					RID chunk_buffer = write_rt_arena ? mesh_nextgi_rt_get_chunk_buffer(mi->surfaces[i].rt_arena_chunk) : RID();
					arena_uniform.append_id(chunk_buffer.is_valid() ? chunk_buffer : default_rt_arena_buffer);
					mi->surfaces[i].rt_arena_uniform_set = RD::get_singleton()->uniform_set_create(Vector<RD::Uniform>({ arena_uniform }), skeleton_shader.version_shader[mode], SkeletonShader::UNIFORM_SET_RT_ARENA);
				}
				RID arena_set = mi->surfaces[i].rt_arena_uniform_set;
				if (arena_set.is_valid()) {
					RD::get_singleton()->compute_list_bind_uniform_set(compute_list, arena_set, SkeletonShader::UNIFORM_SET_RT_ARENA);
				}
			}

			RD::get_singleton()->compute_list_bind_uniform_set(compute_list, mi_surface_uniform_set, SkeletonShader::UNIFORM_SET_INSTANCE);
			RD::get_singleton()->compute_list_bind_uniform_set(compute_list, mi->mesh->surfaces[i]->uniform_set, SkeletonShader::UNIFORM_SET_SURFACE);
			if (sk && sk->uniform_set_mi.is_valid()) {
				RD::get_singleton()->compute_list_bind_uniform_set(compute_list, sk->uniform_set_mi, SkeletonShader::UNIFORM_SET_SKELETON);
			} else {
				RD::get_singleton()->compute_list_bind_uniform_set(compute_list, skeleton_shader.default_skeleton_uniform_set, SkeletonShader::UNIFORM_SET_SKELETON);
			}

			SkeletonShader::PushConstant push_constant;

			push_constant.has_normal = mi->mesh->surfaces[i]->format & RSE::ARRAY_FORMAT_NORMAL;
			push_constant.has_tangent = mi->mesh->surfaces[i]->format & RSE::ARRAY_FORMAT_TANGENT;
			push_constant.has_skeleton = sk != nullptr && sk->use_2d == array_is_2d && (mi->mesh->surfaces[i]->format & RSE::ARRAY_FORMAT_BONES);
			push_constant.has_blend_shape = mi->mesh->blend_shape_count > 0;

			push_constant.normal_tangent_stride = (push_constant.has_normal ? 1 : 0) + (push_constant.has_tangent ? 1 : 0);

			push_constant.vertex_count = mi->mesh->surfaces[i]->vertex_count;
			push_constant.vertex_stride = ((mi->mesh->surfaces[i]->vertex_buffer_size / mi->mesh->surfaces[i]->vertex_count) / 4) - push_constant.normal_tangent_stride;
			push_constant.skin_stride = (mi->mesh->surfaces[i]->skin_buffer_size / mi->mesh->surfaces[i]->vertex_count) / 4;
			push_constant.skin_weight_offset = (mi->mesh->surfaces[i]->format & RSE::ARRAY_FLAG_USE_8_BONE_WEIGHTS) ? 4 : 2;

			Transform2D transform = Transform2D();
			if (sk && sk->use_2d) {
				transform = mi->canvas_item_transform_2d.affine_inverse() * sk->base_transform_2d;
			}
			push_constant.skeleton_transform_x[0] = transform.columns[0][0];
			push_constant.skeleton_transform_x[1] = transform.columns[0][1];
			push_constant.skeleton_transform_y[0] = transform.columns[1][0];
			push_constant.skeleton_transform_y[1] = transform.columns[1][1];
			push_constant.skeleton_transform_offset[0] = transform.columns[2][0];
			push_constant.skeleton_transform_offset[1] = transform.columns[2][1];

			Transform2D inverse_transform = transform.affine_inverse();
			push_constant.inverse_transform_x[0] = inverse_transform.columns[0][0];
			push_constant.inverse_transform_x[1] = inverse_transform.columns[0][1];
			push_constant.inverse_transform_y[0] = inverse_transform.columns[1][0];
			push_constant.inverse_transform_y[1] = inverse_transform.columns[1][1];
			push_constant.inverse_transform_offset[0] = inverse_transform.columns[2][0];
			push_constant.inverse_transform_offset[1] = inverse_transform.columns[2][1];

			push_constant.blend_shape_count = mi->mesh->blend_shape_count;
			push_constant.normalized_blend_shapes = mi->mesh->blend_shape_mode == RSE::BLEND_SHAPE_MODE_NORMALIZED;
			// The shader indexes the arena in floats.
			push_constant.rt_arena_offset = write_rt_arena ? mi->surfaces[i].rt_arena_offset / uint32_t(sizeof(float)) : 0u;

			RD::get_singleton()->compute_list_set_push_constant(compute_list, &push_constant, sizeof(SkeletonShader::PushConstant));

			//dispatch without barrier, so all is done at the same time
			RD::get_singleton()->compute_list_dispatch_threads(compute_list, push_constant.vertex_count, 1, 1);
		}

		mi->dirty = false;
		if (sk) {
			mi->skeleton_version = sk->version;
		}
		dirty_mesh_instance_arrays.remove(&mi->array_update_list);
	}

	RD::get_singleton()->compute_list_end();
}

RD::VertexFormatID MeshStorage::_mesh_surface_generate_vertex_format(uint64_t p_surface_format, uint64_t p_input_mask, bool p_instanced_surface, bool p_input_motion_vectors, bool p_point_size_emulated, uint32_t &r_position_stride) {
	Vector<RD::VertexAttribute> attributes;
	uint32_t normal_tangent_stride = 0;
	uint32_t attribute_stride = 0;
	uint32_t skin_stride = 0;

	r_position_stride = 0;

	for (int i = 0; i < RSE::ARRAY_INDEX; i++) {
		RD::VertexAttribute vd;
		vd.location = i;

		if (!(p_surface_format & (1ULL << i))) {
			vd.stride = 0;
			switch (i) {
				case RSE::ARRAY_VERTEX:
				case RSE::ARRAY_NORMAL:
					vd.format = RD::DATA_FORMAT_R32G32B32_SFLOAT;
					break;
				case RSE::ARRAY_TEX_UV:
				case RSE::ARRAY_TEX_UV2:
					vd.format = RD::DATA_FORMAT_R32G32_SFLOAT;
					break;
				case RSE::ARRAY_BONES:
					vd.format = RD::DATA_FORMAT_R32G32B32A32_UINT;
					break;
				case RSE::ARRAY_TANGENT:
				case RSE::ARRAY_COLOR:
				case RSE::ARRAY_CUSTOM0:
				case RSE::ARRAY_CUSTOM1:
				case RSE::ARRAY_CUSTOM2:
				case RSE::ARRAY_CUSTOM3:
				case RSE::ARRAY_WEIGHTS:
					vd.format = RD::DATA_FORMAT_R32G32B32A32_SFLOAT;
					break;
				default:
					DEV_ASSERT(false && "Unknown vertex format element.");
					break;
			}
		} else {
			// Mark that it needs a stride set (default uses 0).
			vd.stride = 1;

			switch (i) {
				case RSE::ARRAY_VERTEX: {
					vd.offset = r_position_stride;

					if (p_surface_format & RSE::ARRAY_FLAG_USE_2D_VERTICES) {
						vd.format = RD::DATA_FORMAT_R32G32_SFLOAT;
						r_position_stride = sizeof(float) * 2;
					} else {
						if (!p_instanced_surface && (p_surface_format & RSE::ARRAY_FLAG_COMPRESS_ATTRIBUTES)) {
							vd.format = RD::DATA_FORMAT_R16G16B16A16_UNORM;
							r_position_stride = sizeof(uint16_t) * 4;
						} else {
							vd.format = RD::DATA_FORMAT_R32G32B32_SFLOAT;
							r_position_stride = sizeof(float) * 3;
						}
					}

				} break;
				case RSE::ARRAY_NORMAL: {
					vd.offset = 0;

					if (!p_instanced_surface && (p_surface_format & RSE::ARRAY_FLAG_COMPRESS_ATTRIBUTES)) {
						vd.format = RD::DATA_FORMAT_R16G16_UNORM;
						normal_tangent_stride += sizeof(uint16_t) * 2;
					} else {
						vd.format = RD::DATA_FORMAT_R16G16B16A16_UNORM;
						// A small trick here: if we are uncompressed and we have normals, but no tangents. We need
						// the shader to think there are 4 components to "axis_tangent_attrib". So we give a size of 4,
						// but a stride based on only having 2 elements.
						if (!(p_surface_format & RSE::ARRAY_FORMAT_TANGENT)) {
							normal_tangent_stride += sizeof(uint16_t) * 2;
						} else {
							normal_tangent_stride += sizeof(uint16_t) * 4;
						}
					}
				} break;
				case RSE::ARRAY_TANGENT: {
					vd.stride = 0;
					vd.format = RD::DATA_FORMAT_R32G32B32A32_SFLOAT;
				} break;
				case RSE::ARRAY_COLOR: {
					vd.offset = attribute_stride;

					vd.format = RD::DATA_FORMAT_R8G8B8A8_UNORM;
					attribute_stride += sizeof(int8_t) * 4;
				} break;
				case RSE::ARRAY_TEX_UV: {
					vd.offset = attribute_stride;
					if (p_surface_format & RSE::ARRAY_FLAG_COMPRESS_ATTRIBUTES) {
						vd.format = RD::DATA_FORMAT_R16G16_UNORM;
						attribute_stride += sizeof(uint16_t) * 2;
					} else {
						vd.format = RD::DATA_FORMAT_R32G32_SFLOAT;
						attribute_stride += sizeof(float) * 2;
					}

				} break;
				case RSE::ARRAY_TEX_UV2: {
					vd.offset = attribute_stride;
					if (p_surface_format & RSE::ARRAY_FLAG_COMPRESS_ATTRIBUTES) {
						vd.format = RD::DATA_FORMAT_R16G16_UNORM;
						attribute_stride += sizeof(uint16_t) * 2;
					} else {
						vd.format = RD::DATA_FORMAT_R32G32_SFLOAT;
						attribute_stride += sizeof(float) * 2;
					}
				} break;
				case RSE::ARRAY_CUSTOM0:
				case RSE::ARRAY_CUSTOM1:
				case RSE::ARRAY_CUSTOM2:
				case RSE::ARRAY_CUSTOM3: {
					vd.offset = attribute_stride;

					int idx = i - RSE::ARRAY_CUSTOM0;
					const uint32_t fmt_shift[RSE::ARRAY_CUSTOM_COUNT] = { RSE::ARRAY_FORMAT_CUSTOM0_SHIFT, RSE::ARRAY_FORMAT_CUSTOM1_SHIFT, RSE::ARRAY_FORMAT_CUSTOM2_SHIFT, RSE::ARRAY_FORMAT_CUSTOM3_SHIFT };
					uint32_t fmt = (p_surface_format >> fmt_shift[idx]) & RSE::ARRAY_FORMAT_CUSTOM_MASK;
					const uint32_t fmtsize[RSE::ARRAY_CUSTOM_MAX] = { 4, 4, 4, 8, 4, 8, 12, 16 };
					const RD::DataFormat fmtrd[RSE::ARRAY_CUSTOM_MAX] = { RD::DATA_FORMAT_R8G8B8A8_UNORM, RD::DATA_FORMAT_R8G8B8A8_SNORM, RD::DATA_FORMAT_R16G16_SFLOAT, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, RD::DATA_FORMAT_R32_SFLOAT, RD::DATA_FORMAT_R32G32_SFLOAT, RD::DATA_FORMAT_R32G32B32_SFLOAT, RD::DATA_FORMAT_R32G32B32A32_SFLOAT };
					vd.format = fmtrd[fmt];
					attribute_stride += fmtsize[fmt];
				} break;
				case RSE::ARRAY_BONES: {
					vd.offset = skin_stride;

					vd.format = RD::DATA_FORMAT_R16G16B16A16_UINT;
					skin_stride += sizeof(int16_t) * 4;
				} break;
				case RSE::ARRAY_WEIGHTS: {
					vd.offset = skin_stride;

					vd.format = RD::DATA_FORMAT_R16G16B16A16_UNORM;
					skin_stride += sizeof(int16_t) * 4;
				} break;
			}

			if (p_point_size_emulated) {
				vd.frequency = RD::VERTEX_FREQUENCY_INSTANCE;
			}
		}

		if (!(p_input_mask & (1ULL << i))) {
			continue; // Shader does not need this, skip it (but computing stride was important anyway)
		}

		attributes.push_back(vd);

		if (p_input_motion_vectors) {
			// Since the previous vertex, normal and tangent can't be part of the vertex format but they are required when
			// motion vectors are enabled, we opt to push a copy of the vertex attribute with a different location.
			switch (i) {
				case RSE::ARRAY_VERTEX: {
					vd.location = ATTRIBUTE_LOCATION_PREV_VERTEX;
				} break;
				case RSE::ARRAY_NORMAL: {
					vd.location = ATTRIBUTE_LOCATION_PREV_NORMAL;
				} break;
				case RSE::ARRAY_TANGENT: {
					vd.location = ATTRIBUTE_LOCATION_PREV_TANGENT;
				} break;
			}

			if (int(vd.location) != i) {
				attributes.push_back(vd);
			}
		}
	}

	// Update final stride.
	for (int i = 0; i < attributes.size(); i++) {
		if (attributes[i].stride == 0) {
			// Default location.
			continue;
		}

		int loc = attributes[i].location;
		if (loc == RSE::ARRAY_VERTEX || loc == ATTRIBUTE_LOCATION_PREV_VERTEX) {
			attributes.write[i].stride = r_position_stride;
		} else if ((loc < RSE::ARRAY_COLOR) || ((loc >= ATTRIBUTE_LOCATION_PREV_NORMAL) && (loc <= ATTRIBUTE_LOCATION_PREV_TANGENT))) {
			attributes.write[i].stride = normal_tangent_stride;
		} else if (loc < RSE::ARRAY_BONES) {
			attributes.write[i].stride = attribute_stride;
		} else {
			attributes.write[i].stride = skin_stride;
		}
	}

	return RD::get_singleton()->vertex_format_create(attributes);
}

void MeshStorage::_mesh_surface_generate_version_for_input_mask(Mesh::Surface::Version &v, Mesh::Surface *s, uint64_t p_input_mask, bool p_input_motion_vectors, bool p_point_size_emulated, MeshInstance::Surface *mis, uint32_t p_current_buffer, uint32_t p_previous_buffer) {
	uint32_t position_stride = 0;
	v.vertex_format = _mesh_surface_generate_vertex_format(s->format, p_input_mask, mis != nullptr, p_input_motion_vectors, p_point_size_emulated, position_stride);

	Vector<RID> buffers;
	Vector<uint64_t> offsets;
	RID buffer;
	uint64_t offset = 0;
	for (int i = 0; i < RSE::ARRAY_INDEX; i++) {
		offset = 0;

		if (!(s->format & (1ULL << i))) {
			// Not supplied by surface, use default buffers.
			buffer = mesh_default_rd_buffers[i];
		} else {
			// Supplied by surface, use buffer.
			switch (i) {
				case RSE::ARRAY_VERTEX:
				case RSE::ARRAY_NORMAL:
					offset = i == RSE::ARRAY_NORMAL ? position_stride * s->vertex_count : 0;
					buffer = mis != nullptr ? mis->vertex_buffer[p_current_buffer] : s->vertex_buffer;
					break;
				case RSE::ARRAY_TANGENT:
					buffer = mesh_default_rd_buffers[i];
					break;
				case RSE::ARRAY_COLOR:
				case RSE::ARRAY_TEX_UV:
				case RSE::ARRAY_TEX_UV2:
				case RSE::ARRAY_CUSTOM0:
				case RSE::ARRAY_CUSTOM1:
				case RSE::ARRAY_CUSTOM2:
				case RSE::ARRAY_CUSTOM3:
					buffer = s->attribute_buffer;
					break;
				case RSE::ARRAY_BONES:
				case RSE::ARRAY_WEIGHTS:
					buffer = s->skin_buffer;
					break;
			}
		}

		if (!(p_input_mask & (1ULL << i))) {
			continue; // Shader does not need this, skip it (but computing stride was important anyway)
		}

		buffers.push_back(buffer);
		offsets.push_back(offset);

		if (p_input_motion_vectors) {
			// Push the buffer for motion vector inputs.
			if (i == RSE::ARRAY_VERTEX || i == RSE::ARRAY_NORMAL || i == RSE::ARRAY_TANGENT) {
				if (mis && buffer != mesh_default_rd_buffers[i]) {
					buffers.push_back(mis->vertex_buffer[p_previous_buffer]);
				} else {
					buffers.push_back(buffer);
				}

				offsets.push_back(offset);
			}
		}
	}

	v.input_mask = p_input_mask;
	v.current_buffer = p_current_buffer;
	v.previous_buffer = p_previous_buffer;
	v.input_motion_vectors = p_input_motion_vectors;
	v.point_size_emulated = p_point_size_emulated;
	v.vertex_array = RD::get_singleton()->vertex_array_create(p_point_size_emulated ? 0 : s->vertex_count, v.vertex_format, buffers, offsets);
}

////////////////// MULTIMESH

RID MeshStorage::_multimesh_allocate() {
	return multimesh_owner.allocate_rid();
}
void MeshStorage::_multimesh_initialize(RID p_rid) {
	multimesh_owner.initialize_rid(p_rid, MultiMesh());
}

void MeshStorage::_multimesh_free(RID p_rid) {
	// Remove from interpolator.
	_interpolation_data.notify_free_multimesh(p_rid);
	_update_dirty_multimeshes();
	multimesh_allocate_data(p_rid, 0, RSE::MULTIMESH_TRANSFORM_2D);
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_rid);
	multimesh->dependency.deleted_notify(p_rid);
	multimesh_owner.free(p_rid);
}

void MeshStorage::_multimesh_allocate_data(RID p_multimesh, int p_instances, RSE::MultimeshTransformFormat p_transform_format, bool p_use_colors, bool p_use_custom_data, bool p_use_indirect) {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL(multimesh);

	if (multimesh->instances == p_instances && multimesh->xform_format == p_transform_format && multimesh->uses_colors == p_use_colors && multimesh->uses_custom_data == p_use_custom_data && multimesh->indirect == p_use_indirect) {
		return;
	}

	if (multimesh->buffer.is_valid()) {
		RD::get_singleton()->free_rid(multimesh->buffer);
		multimesh->buffer = RID();
		multimesh->uniform_set_2d = RID(); //cleared by dependency
		multimesh->uniform_set_3d = RID(); //cleared by dependency
	}

	if (multimesh->command_buffer.is_valid()) {
		RD::get_singleton()->free_rid(multimesh->command_buffer);
		multimesh->command_buffer = RID();
	}

	if (multimesh->data_cache_dirty_regions) {
		memdelete_arr(multimesh->data_cache_dirty_regions);
		multimesh->data_cache_dirty_regions = nullptr;
		multimesh->data_cache_dirty_region_count = 0;
	}

	if (multimesh->previous_data_cache_dirty_regions) {
		memdelete_arr(multimesh->previous_data_cache_dirty_regions);
		multimesh->previous_data_cache_dirty_regions = nullptr;
		multimesh->previous_data_cache_dirty_region_count = 0;
	}

	multimesh->instances = p_instances;
	multimesh->xform_format = p_transform_format;
	multimesh->uses_colors = p_use_colors;
	multimesh->color_offset_cache = p_transform_format == RSE::MULTIMESH_TRANSFORM_2D ? 8 : 12;
	multimesh->uses_custom_data = p_use_custom_data;
	multimesh->custom_data_offset_cache = multimesh->color_offset_cache + (p_use_colors ? 4 : 0);
	multimesh->stride_cache = multimesh->custom_data_offset_cache + (p_use_custom_data ? 4 : 0);
	multimesh->buffer_set = false;

	multimesh->indirect = p_use_indirect;

	if (p_use_indirect && multimesh->mesh.is_valid()) {
		_multimesh_create_indirect_command_buffer(multimesh);
	}

	//print_line("allocate, elements: " + itos(p_instances) + " 2D: " + itos(p_transform_format == RSE::MULTIMESH_TRANSFORM_2D) + " colors " + itos(multimesh->uses_colors) + " data " + itos(multimesh->uses_custom_data) + " stride " + itos(multimesh->stride_cache) + " total size " + itos(multimesh->stride_cache * multimesh->instances));
	multimesh->data_cache = Vector<float>();
	multimesh->aabb = AABB();
	multimesh->max_element_scale = MULTIMESH_SCALE_UNKNOWN;
	multimesh->aabb_dirty = false;
	multimesh->visible_instances = MIN(multimesh->visible_instances, multimesh->instances);
	multimesh->motion_vectors_current_offset = 0;
	multimesh->motion_vectors_previous_offset = 0;
	multimesh->motion_vectors_last_change = -1;
	multimesh->motion_vectors_enabled = false;

	if (multimesh->instances) {
		uint32_t buffer_size = multimesh->instances * multimesh->stride_cache * sizeof(float);
		LocalVector<uint8_t> zeros;
		zeros.resize_initialized(buffer_size);
		multimesh->buffer = RD::get_singleton()->storage_buffer_create(buffer_size, zeros.span());
	}

	multimesh->nextgeo_dirty_serial++;
	multimesh->dependency.changed_notify(Dependency::DEPENDENCY_CHANGED_MULTIMESH);
	_multimesh_note_rt_change(multimesh);
}

void MeshStorage::_multimesh_enable_motion_vectors(MultiMesh *multimesh) {
	if (multimesh->motion_vectors_enabled) {
		return;
	}

	multimesh->motion_vectors_enabled = true;

	multimesh->motion_vectors_current_offset = 0;
	multimesh->motion_vectors_previous_offset = 0;
	multimesh->motion_vectors_last_change = -1;

	if (!multimesh->data_cache.is_empty()) {
		multimesh->data_cache.append_array(multimesh->data_cache);
	}

	uint32_t buffer_size = multimesh->instances * multimesh->stride_cache * sizeof(float);
	uint32_t new_buffer_size = buffer_size * 2;
	RID new_buffer = RD::get_singleton()->storage_buffer_create(new_buffer_size);

	if (multimesh->buffer_set && multimesh->data_cache.is_empty()) {
		// If the buffer was set but there's no data cached in the CPU, we copy the buffer directly on the GPU.
		RD::get_singleton()->buffer_copy(multimesh->buffer, new_buffer, 0, 0, buffer_size);
		RD::get_singleton()->buffer_copy(multimesh->buffer, new_buffer, 0, buffer_size, buffer_size);
	} else if (!multimesh->data_cache.is_empty()) {
		// Simply upload the data cached in the CPU, which should already be doubled in size.
		ERR_FAIL_COND(multimesh->data_cache.size() * sizeof(float) != size_t(new_buffer_size));
		RD::get_singleton()->buffer_update(new_buffer, 0, new_buffer_size, multimesh->data_cache.ptr());
	}

	if (multimesh->buffer.is_valid()) {
		RD::get_singleton()->free_rid(multimesh->buffer);
	}

	multimesh->buffer = new_buffer;
	multimesh->uniform_set_3d = RID(); // Cleared by dependency.
	multimesh->nextgeo_dirty_serial++;

	// Invalidate any references to the buffer that was released and the uniform set that was pointing to it.
	multimesh->dependency.changed_notify(Dependency::DEPENDENCY_CHANGED_MULTIMESH);
}

void MeshStorage::_multimesh_get_motion_vectors_offsets(RID p_multimesh, uint32_t &r_current_offset, uint32_t &r_prev_offset) {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL(multimesh);
	r_current_offset = multimesh->motion_vectors_current_offset;
	if (!_multimesh_uses_motion_vectors(multimesh)) {
		multimesh->motion_vectors_previous_offset = multimesh->motion_vectors_current_offset;
	}
	r_prev_offset = multimesh->motion_vectors_previous_offset;
}

bool MeshStorage::_multimesh_uses_motion_vectors_offsets(RID p_multimesh) {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL_V(multimesh, false);
	return _multimesh_uses_motion_vectors(multimesh);
}

int MeshStorage::_multimesh_get_instance_count(RID p_multimesh) const {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL_V(multimesh, 0);
	return multimesh->instances;
}

void MeshStorage::_multimesh_set_mesh(RID p_multimesh, RID p_mesh) {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL(multimesh);
	if (multimesh->mesh == p_mesh) {
		return;
	}
	multimesh->mesh = p_mesh;
	multimesh->nextgeo_dirty_serial++;

	if (multimesh->indirect) {
		ERR_FAIL_COND(p_mesh.is_null());
		if (multimesh->command_buffer.is_valid()) {
			RD::get_singleton()->free_rid(multimesh->command_buffer);
			multimesh->command_buffer = RID();
		}
		_multimesh_create_indirect_command_buffer(multimesh);
	}

	if (multimesh->instances == 0) {
		return;
	}

	if (multimesh->data_cache.size()) {
		//we have a data cache, just mark it dirt
		_multimesh_mark_all_dirty(multimesh, false, true);
	} else if (multimesh->instances) {
		//need to re-create AABB unfortunately, calling this has a penalty
		if (multimesh->buffer_set) {
			Vector<uint8_t> buffer = RD::get_singleton()->buffer_get_data(multimesh->buffer);
			const uint8_t *r = buffer.ptr() + multimesh->motion_vectors_current_offset * multimesh->stride_cache * sizeof(float);
			const float *data = reinterpret_cast<const float *>(r);
			_multimesh_re_create_aabb(multimesh, data, multimesh->instances);
		}
	}

	multimesh->dependency.changed_notify(Dependency::DEPENDENCY_CHANGED_MESH);
}

#define MULTIMESH_DIRTY_REGION_SIZE 512

void MeshStorage::_multimesh_make_local(MultiMesh *multimesh) const {
	if (multimesh->data_cache.size() > 0) {
		return; //already local
	}

	// this means that the user wants to load/save individual elements,
	// for this, the data must reside on CPU, so just copy it there.
	uint32_t buffer_size = multimesh->instances * multimesh->stride_cache;
	if (multimesh->motion_vectors_enabled) {
		buffer_size *= 2;
	}
	multimesh->data_cache.resize(buffer_size);
	{
		float *w = multimesh->data_cache.ptrw();

		if (multimesh->buffer_set) {
			Vector<uint8_t> buffer = RD::get_singleton()->buffer_get_data(multimesh->buffer);
			{
				const uint8_t *r = buffer.ptr();
				memcpy(w, r, buffer.size());
			}
		} else {
			memset(w, 0, buffer_size * sizeof(float));
		}
	}
	uint32_t data_cache_dirty_region_count = Math::division_round_up(multimesh->instances, MULTIMESH_DIRTY_REGION_SIZE);
	multimesh->data_cache_dirty_regions = memnew_arr(bool, data_cache_dirty_region_count);
	memset(multimesh->data_cache_dirty_regions, 0, data_cache_dirty_region_count * sizeof(bool));
	multimesh->data_cache_dirty_region_count = 0;

	multimesh->previous_data_cache_dirty_regions = memnew_arr(bool, data_cache_dirty_region_count);
	memset(multimesh->previous_data_cache_dirty_regions, 0, data_cache_dirty_region_count * sizeof(bool));
	multimesh->previous_data_cache_dirty_region_count = 0;
}

void MeshStorage::_multimesh_update_motion_vectors_data_cache(MultiMesh *multimesh) {
	ERR_FAIL_COND(multimesh->data_cache.is_empty());

	if (!multimesh->motion_vectors_enabled) {
		return;
	}

	uint32_t frame = RSG::rasterizer->get_frame_number();
	if (multimesh->motion_vectors_last_change != frame) {
		multimesh->motion_vectors_previous_offset = multimesh->motion_vectors_current_offset;
		multimesh->motion_vectors_current_offset = multimesh->instances - multimesh->motion_vectors_current_offset;
		multimesh->motion_vectors_last_change = frame;

		if (multimesh->previous_data_cache_dirty_region_count > 0) {
			uint8_t *data = (uint8_t *)multimesh->data_cache.ptrw();
			uint32_t current_ofs = multimesh->motion_vectors_current_offset * multimesh->stride_cache * sizeof(float);
			uint32_t previous_ofs = multimesh->motion_vectors_previous_offset * multimesh->stride_cache * sizeof(float);
			uint32_t visible_instances = multimesh->visible_instances >= 0 ? multimesh->visible_instances : multimesh->instances;
			uint32_t visible_region_count = visible_instances == 0 ? 0 : Math::division_round_up(visible_instances, (uint32_t)MULTIMESH_DIRTY_REGION_SIZE);
			uint32_t region_size = multimesh->stride_cache * MULTIMESH_DIRTY_REGION_SIZE * sizeof(float);
			uint32_t size = multimesh->stride_cache * (uint32_t)multimesh->instances * (uint32_t)sizeof(float);
			for (uint32_t i = 0; i < visible_region_count; i++) {
				if (multimesh->previous_data_cache_dirty_regions[i]) {
					uint32_t offset = i * region_size;
					memcpy(data + current_ofs + offset, data + previous_ofs + offset, MIN(region_size, size - offset));
				}
			}
		}
	}
}

bool MeshStorage::_multimesh_uses_motion_vectors(MultiMesh *multimesh) {
	return (RSG::rasterizer->get_frame_number() - multimesh->motion_vectors_last_change) < 2;
}

void MeshStorage::_multimesh_note_rt_change(MultiMesh *multimesh) {
	if (multimesh == nullptr || RSG::rasterizer == nullptr) {
		return;
	}
	NextGIMultiMeshChange state;
	state.last_change_frame = multimesh->rt_last_change_frame;
	state.change_streak = multimesh->rt_change_streak;
	nextgi_rt_note_multimesh_change(state, RSG::rasterizer->get_frame_number());
	multimesh->rt_last_change_frame = state.last_change_frame;
	multimesh->rt_change_streak = state.change_streak;
}

bool MeshStorage::multimesh_is_rt_dynamic(RID p_multimesh) const {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL_V(multimesh, false);
	NextGIMultiMeshChange state;
	state.last_change_frame = multimesh->rt_last_change_frame;
	state.change_streak = multimesh->rt_change_streak;
	return nextgi_rt_multimesh_is_dynamic(state);
}

// GodotNext: vsm_caching (#212).
float MeshStorage::multimesh_get_max_element_scale(RID p_multimesh) const {
	const MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	return multimesh != nullptr && !multimesh->aabb_dirty ? multimesh->max_element_scale : MULTIMESH_SCALE_UNKNOWN;
}

// GodotNext: vsm_caching (#212, plan §21.3 contract S5).
bool MeshStorage::multimesh_is_vsm_dynamic(RID p_multimesh) const {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	if (multimesh == nullptr) {
		return false;
	}
	if (multimesh->indirect) {
		return true;
	}
	if (RSG::rasterizer != nullptr) {
		const uint64_t frame = RSG::rasterizer->get_frame_number();
		if (multimesh->motion_vectors_last_change != UINT64_MAX && frame >= multimesh->motion_vectors_last_change && (frame - multimesh->motion_vectors_last_change) < 8u) {
			return true;
		}
		if (multimesh->rt_change_streak > 0 && frame >= multimesh->rt_last_change_frame && (frame - multimesh->rt_last_change_frame) < 8u) {
			return true;
		}
	}
	return multimesh_is_rt_dynamic(p_multimesh);
}

const float *MeshStorage::multimesh_get_rt_transforms(RID p_multimesh, uint32_t &r_count, uint32_t &r_stride) const {
	r_count = 0;
	r_stride = 0;
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL_V(multimesh, nullptr);
	if (multimesh->instances <= 0 || multimesh->xform_format != RSE::MULTIMESH_TRANSFORM_3D) {
		return nullptr;
	}
	_multimesh_make_local(multimesh);
	const uint32_t visible = multimesh->visible_instances >= 0 ? uint32_t(multimesh->visible_instances) : uint32_t(multimesh->instances);
	r_count = visible;
	r_stride = multimesh->stride_cache;
	if (visible == 0 || multimesh->data_cache.is_empty() || multimesh->stride_cache < 12) {
		return nullptr;
	}
	return multimesh->data_cache.ptr() + multimesh->motion_vectors_current_offset * multimesh->stride_cache;
}

void MeshStorage::_multimesh_mark_dirty(MultiMesh *multimesh, int p_index, bool p_aabb) {
	_multimesh_note_rt_change(multimesh);
	uint32_t region_index = p_index / MULTIMESH_DIRTY_REGION_SIZE;
#ifdef DEBUG_ENABLED
	uint32_t data_cache_dirty_region_count = Math::division_round_up(multimesh->instances, MULTIMESH_DIRTY_REGION_SIZE);
	ERR_FAIL_UNSIGNED_INDEX(region_index, data_cache_dirty_region_count); //bug
#endif
	if (!multimesh->data_cache_dirty_regions[region_index]) {
		multimesh->data_cache_dirty_regions[region_index] = true;
		multimesh->data_cache_dirty_region_count++;
	}

	if (p_aabb) {
		multimesh->aabb_dirty = true;
	}

	if (!multimesh->dirty) {
		multimesh->dirty_list = multimesh_dirty_list;
		multimesh_dirty_list = multimesh;
		multimesh->dirty = true;
	}
}

void MeshStorage::_multimesh_mark_all_dirty(MultiMesh *multimesh, bool p_data, bool p_aabb) {
	if (p_data) {
		uint32_t data_cache_dirty_region_count = Math::division_round_up(multimesh->instances, MULTIMESH_DIRTY_REGION_SIZE);

		for (uint32_t i = 0; i < data_cache_dirty_region_count; i++) {
			if (!multimesh->data_cache_dirty_regions[i]) {
				multimesh->data_cache_dirty_regions[i] = true;
				multimesh->data_cache_dirty_region_count++;
			}
		}
	}

	if (p_aabb) {
		multimesh->aabb_dirty = true;
	}

	if (!multimesh->dirty) {
		multimesh->dirty_list = multimesh_dirty_list;
		multimesh_dirty_list = multimesh;
		multimesh->dirty = true;
	}
}

void MeshStorage::_multimesh_re_create_aabb(MultiMesh *multimesh, const float *p_data, int p_instances) {
	ERR_FAIL_COND(multimesh->mesh.is_null());
	if (multimesh->custom_aabb != AABB()) {
		return;
	}
	AABB aabb;
	float max_element_scale = 0.0f;
	AABB mesh_aabb = mesh_get_aabb(multimesh->mesh);
	for (int i = 0; i < p_instances; i++) {
		const float *data = p_data + multimesh->stride_cache * i;
		Transform3D t;

		if (multimesh->xform_format == RSE::MULTIMESH_TRANSFORM_3D) {
			t.basis.rows[0][0] = data[0];
			t.basis.rows[0][1] = data[1];
			t.basis.rows[0][2] = data[2];
			t.origin.x = data[3];
			t.basis.rows[1][0] = data[4];
			t.basis.rows[1][1] = data[5];
			t.basis.rows[1][2] = data[6];
			t.origin.y = data[7];
			t.basis.rows[2][0] = data[8];
			t.basis.rows[2][1] = data[9];
			t.basis.rows[2][2] = data[10];
			t.origin.z = data[11];
			max_element_scale = MAX(max_element_scale, nextgeo_vsm_instance_scale(reinterpret_cast<const float (*)[4]>(data)));

		} else {
			t.basis.rows[0][0] = data[0];
			t.basis.rows[0][1] = data[1];
			t.origin.x = data[3];

			t.basis.rows[1][0] = data[4];
			t.basis.rows[1][1] = data[5];
			t.origin.y = data[7];
			max_element_scale = MULTIMESH_SCALE_UNKNOWN;
		}

		if (i == 0) {
			aabb = t.xform(mesh_aabb);
		} else {
			aabb.merge_with(t.xform(mesh_aabb));
		}
	}

	multimesh->aabb = aabb;
	multimesh->max_element_scale = max_element_scale;
}

void MeshStorage::_multimesh_create_indirect_command_buffer(MultiMesh *multimesh) {
	ERR_FAIL_COND(!multimesh->indirect);
	ERR_FAIL_COND(multimesh->command_buffer.is_valid());
	Mesh *mesh = mesh_owner.get_or_null(multimesh->mesh);
	ERR_FAIL_NULL(mesh);
	if (mesh->surface_count == 0) {
		return;
	}
	Vector<uint8_t> new_vector;
	new_vector.resize_initialized(sizeof(uint32_t) * INDIRECT_MULTIMESH_COMMAND_STRIDE * mesh->surface_count);

	for (uint32_t i = 0; i < mesh->surface_count; i++) {
		uint32_t count = mesh_surface_get_vertices_drawn_count(mesh->surfaces[i]);
		new_vector.set(i * sizeof(uint32_t) * INDIRECT_MULTIMESH_COMMAND_STRIDE, static_cast<uint8_t>(count));
		new_vector.set(i * sizeof(uint32_t) * INDIRECT_MULTIMESH_COMMAND_STRIDE + 1, static_cast<uint8_t>(count >> 8));
		new_vector.set(i * sizeof(uint32_t) * INDIRECT_MULTIMESH_COMMAND_STRIDE + 2, static_cast<uint8_t>(count >> 16));
		new_vector.set(i * sizeof(uint32_t) * INDIRECT_MULTIMESH_COMMAND_STRIDE + 3, static_cast<uint8_t>(count >> 24));
	}

	RID new_buffer = RD::get_singleton()->storage_buffer_create(sizeof(uint32_t) * INDIRECT_MULTIMESH_COMMAND_STRIDE * mesh->surface_count, new_vector, RD::STORAGE_BUFFER_USAGE_DISPATCH_INDIRECT);
	multimesh->command_buffer = new_buffer;
}

void MeshStorage::_multimesh_instance_set_transform(RID p_multimesh, int p_index, const Transform3D &p_transform) {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL(multimesh);
	ERR_FAIL_INDEX(p_index, multimesh->instances);
	ERR_FAIL_COND(multimesh->xform_format != RSE::MULTIMESH_TRANSFORM_3D);

	_multimesh_make_local(multimesh);

	bool uses_motion_vectors = (RSG::viewport->get_num_viewports_with_motion_vectors() > 0) || (RendererCompositorStorage::get_singleton()->get_num_compositor_effects_with_motion_vectors() > 0);
	if (uses_motion_vectors) {
		_multimesh_enable_motion_vectors(multimesh);
	}

	_multimesh_update_motion_vectors_data_cache(multimesh);

	{
		float *w = multimesh->data_cache.ptrw();

		float *dataptr = w + (multimesh->motion_vectors_current_offset + p_index) * multimesh->stride_cache;

		dataptr[0] = p_transform.basis.rows[0][0];
		dataptr[1] = p_transform.basis.rows[0][1];
		dataptr[2] = p_transform.basis.rows[0][2];
		dataptr[3] = p_transform.origin.x;
		dataptr[4] = p_transform.basis.rows[1][0];
		dataptr[5] = p_transform.basis.rows[1][1];
		dataptr[6] = p_transform.basis.rows[1][2];
		dataptr[7] = p_transform.origin.y;
		dataptr[8] = p_transform.basis.rows[2][0];
		dataptr[9] = p_transform.basis.rows[2][1];
		dataptr[10] = p_transform.basis.rows[2][2];
		dataptr[11] = p_transform.origin.z;
	}

	_multimesh_mark_dirty(multimesh, p_index, true);
}

void MeshStorage::_multimesh_instance_set_transform_2d(RID p_multimesh, int p_index, const Transform2D &p_transform) {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL(multimesh);
	ERR_FAIL_INDEX(p_index, multimesh->instances);
	ERR_FAIL_COND(multimesh->xform_format != RSE::MULTIMESH_TRANSFORM_2D);

	_multimesh_make_local(multimesh);
	_multimesh_update_motion_vectors_data_cache(multimesh);

	{
		float *w = multimesh->data_cache.ptrw();

		float *dataptr = w + (multimesh->motion_vectors_current_offset + p_index) * multimesh->stride_cache;

		dataptr[0] = p_transform.columns[0][0];
		dataptr[1] = p_transform.columns[1][0];
		dataptr[2] = 0;
		dataptr[3] = p_transform.columns[2][0];
		dataptr[4] = p_transform.columns[0][1];
		dataptr[5] = p_transform.columns[1][1];
		dataptr[6] = 0;
		dataptr[7] = p_transform.columns[2][1];
	}

	_multimesh_mark_dirty(multimesh, p_index, true);
}

void MeshStorage::_multimesh_instance_set_color(RID p_multimesh, int p_index, const Color &p_color) {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL(multimesh);
	ERR_FAIL_INDEX(p_index, multimesh->instances);
	ERR_FAIL_COND(!multimesh->uses_colors);

	_multimesh_make_local(multimesh);
	_multimesh_update_motion_vectors_data_cache(multimesh);

	{
		float *w = multimesh->data_cache.ptrw();

		float *dataptr = w + (multimesh->motion_vectors_current_offset + p_index) * multimesh->stride_cache + multimesh->color_offset_cache;

		dataptr[0] = p_color.r;
		dataptr[1] = p_color.g;
		dataptr[2] = p_color.b;
		dataptr[3] = p_color.a;
	}

	_multimesh_mark_dirty(multimesh, p_index, false);
}

void MeshStorage::_multimesh_instance_set_custom_data(RID p_multimesh, int p_index, const Color &p_color) {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL(multimesh);
	ERR_FAIL_INDEX(p_index, multimesh->instances);
	ERR_FAIL_COND(!multimesh->uses_custom_data);

	_multimesh_make_local(multimesh);
	_multimesh_update_motion_vectors_data_cache(multimesh);

	{
		float *w = multimesh->data_cache.ptrw();

		float *dataptr = w + (multimesh->motion_vectors_current_offset + p_index) * multimesh->stride_cache + multimesh->custom_data_offset_cache;

		dataptr[0] = p_color.r;
		dataptr[1] = p_color.g;
		dataptr[2] = p_color.b;
		dataptr[3] = p_color.a;
	}

	_multimesh_mark_dirty(multimesh, p_index, false);
}

RID MeshStorage::_multimesh_get_mesh(RID p_multimesh) const {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL_V(multimesh, RID());

	return multimesh->mesh;
}

Dependency *MeshStorage::multimesh_get_dependency(RID p_multimesh) const {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL_V(multimesh, nullptr);

	return &multimesh->dependency;
}

Transform3D MeshStorage::_multimesh_instance_get_transform(RID p_multimesh, int p_index) const {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL_V(multimesh, Transform3D());
	ERR_FAIL_INDEX_V(p_index, multimesh->instances, Transform3D());
	ERR_FAIL_COND_V(multimesh->xform_format != RSE::MULTIMESH_TRANSFORM_3D, Transform3D());

	_multimesh_make_local(multimesh);

	Transform3D t;
	{
		const float *r = multimesh->data_cache.ptr();

		const float *dataptr = r + (multimesh->motion_vectors_current_offset + p_index) * multimesh->stride_cache;

		t.basis.rows[0][0] = dataptr[0];
		t.basis.rows[0][1] = dataptr[1];
		t.basis.rows[0][2] = dataptr[2];
		t.origin.x = dataptr[3];
		t.basis.rows[1][0] = dataptr[4];
		t.basis.rows[1][1] = dataptr[5];
		t.basis.rows[1][2] = dataptr[6];
		t.origin.y = dataptr[7];
		t.basis.rows[2][0] = dataptr[8];
		t.basis.rows[2][1] = dataptr[9];
		t.basis.rows[2][2] = dataptr[10];
		t.origin.z = dataptr[11];
	}

	return t;
}

Transform2D MeshStorage::_multimesh_instance_get_transform_2d(RID p_multimesh, int p_index) const {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL_V(multimesh, Transform2D());
	ERR_FAIL_INDEX_V(p_index, multimesh->instances, Transform2D());
	ERR_FAIL_COND_V(multimesh->xform_format != RSE::MULTIMESH_TRANSFORM_2D, Transform2D());

	_multimesh_make_local(multimesh);

	Transform2D t;
	{
		const float *r = multimesh->data_cache.ptr();

		const float *dataptr = r + (multimesh->motion_vectors_current_offset + p_index) * multimesh->stride_cache;

		t.columns[0][0] = dataptr[0];
		t.columns[1][0] = dataptr[1];
		t.columns[2][0] = dataptr[3];
		t.columns[0][1] = dataptr[4];
		t.columns[1][1] = dataptr[5];
		t.columns[2][1] = dataptr[7];
	}

	return t;
}

Color MeshStorage::_multimesh_instance_get_color(RID p_multimesh, int p_index) const {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL_V(multimesh, Color());
	ERR_FAIL_INDEX_V(p_index, multimesh->instances, Color());
	ERR_FAIL_COND_V(!multimesh->uses_colors, Color());

	_multimesh_make_local(multimesh);

	Color c;
	{
		const float *r = multimesh->data_cache.ptr();

		const float *dataptr = r + (multimesh->motion_vectors_current_offset + p_index) * multimesh->stride_cache + multimesh->color_offset_cache;

		c.r = dataptr[0];
		c.g = dataptr[1];
		c.b = dataptr[2];
		c.a = dataptr[3];
	}

	return c;
}

Color MeshStorage::_multimesh_instance_get_custom_data(RID p_multimesh, int p_index) const {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL_V(multimesh, Color());
	ERR_FAIL_INDEX_V(p_index, multimesh->instances, Color());
	ERR_FAIL_COND_V(!multimesh->uses_custom_data, Color());

	_multimesh_make_local(multimesh);

	Color c;
	{
		const float *r = multimesh->data_cache.ptr();

		const float *dataptr = r + (multimesh->motion_vectors_current_offset + p_index) * multimesh->stride_cache + multimesh->custom_data_offset_cache;

		c.r = dataptr[0];
		c.g = dataptr[1];
		c.b = dataptr[2];
		c.a = dataptr[3];
	}

	return c;
}

void MeshStorage::_multimesh_set_buffer(RID p_multimesh, const Vector<float> &p_buffer) {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL(multimesh);
	ERR_FAIL_COND(p_buffer.size() != (multimesh->instances * (int)multimesh->stride_cache));

	bool used_motion_vectors = multimesh->motion_vectors_enabled;
	bool uses_motion_vectors = (RSG::viewport->get_num_viewports_with_motion_vectors() > 0) || (RendererCompositorStorage::get_singleton()->get_num_compositor_effects_with_motion_vectors() > 0);
	if (uses_motion_vectors) {
		_multimesh_enable_motion_vectors(multimesh);
	}

	if (multimesh->motion_vectors_enabled) {
		uint32_t frame = RSG::rasterizer->get_frame_number();

		if (multimesh->motion_vectors_last_change != frame) {
			multimesh->motion_vectors_previous_offset = multimesh->motion_vectors_current_offset;
			multimesh->motion_vectors_current_offset = multimesh->instances - multimesh->motion_vectors_current_offset;
			multimesh->motion_vectors_last_change = frame;
		}
	}

	{
		const float *r = p_buffer.ptr();
		RD::get_singleton()->buffer_update(multimesh->buffer, multimesh->motion_vectors_current_offset * multimesh->stride_cache * sizeof(float), p_buffer.size() * sizeof(float), r);
		if (multimesh->motion_vectors_enabled && !used_motion_vectors) {
			// Motion vectors were just enabled, and the other half of the buffer will be empty.
			// Need to ensure that both halves are filled for correct operation.
			RD::get_singleton()->buffer_update(multimesh->buffer, multimesh->motion_vectors_previous_offset * multimesh->stride_cache * sizeof(float), p_buffer.size() * sizeof(float), r);
		}
		multimesh->buffer_set = true;
		multimesh->nextgeo_dirty_serial++;
	}
	_multimesh_note_rt_change(multimesh);

	if (multimesh->data_cache.size()) {
		float *cache_data = multimesh->data_cache.ptrw();
		memcpy(cache_data + (multimesh->motion_vectors_current_offset * multimesh->stride_cache), p_buffer.ptr(), p_buffer.size() * sizeof(float));
		_multimesh_mark_all_dirty(multimesh, true, true); //update AABB
	} else if (multimesh->mesh.is_valid()) {
		//if we have a mesh set, we need to re-generate the AABB from the new data
		const float *data = p_buffer.ptr();

		if (multimesh->custom_aabb == AABB()) {
			_multimesh_re_create_aabb(multimesh, data, multimesh->instances);
			multimesh->dependency.changed_notify(Dependency::DEPENDENCY_CHANGED_AABB);
		}
	}
}

RID MeshStorage::_multimesh_get_command_buffer_rd_rid(RID p_multimesh) const {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL_V(multimesh, RID());
	return multimesh->command_buffer;
}

RID MeshStorage::_multimesh_get_buffer_rd_rid(RID p_multimesh) const {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL_V(multimesh, RID());
	return multimesh->buffer;
}

Vector<float> MeshStorage::_multimesh_get_buffer(RID p_multimesh) const {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL_V(multimesh, Vector<float>());
	if (multimesh->buffer.is_null()) {
		return Vector<float>();
	} else {
		Vector<float> ret;
		ret.resize(multimesh->instances * multimesh->stride_cache);
		float *w = ret.ptrw();

		if (multimesh->data_cache.size()) {
			const uint8_t *r = (uint8_t *)multimesh->data_cache.ptr() + multimesh->motion_vectors_current_offset * multimesh->stride_cache * sizeof(float);
			memcpy(w, r, ret.size() * sizeof(float));
		} else {
			Vector<uint8_t> buffer = RD::get_singleton()->buffer_get_data(multimesh->buffer);
			const uint8_t *r = buffer.ptr() + multimesh->motion_vectors_current_offset * multimesh->stride_cache * sizeof(float);
			memcpy(w, r, ret.size() * sizeof(float));
		}
		return ret;
	}
}

void MeshStorage::_multimesh_set_visible_instances(RID p_multimesh, int p_visible) {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL(multimesh);
	ERR_FAIL_COND(p_visible < -1 || p_visible > multimesh->instances);
	if (multimesh->visible_instances == p_visible) {
		return;
	}

	if (multimesh->data_cache.size()) {
		// There is a data cache, but we may need to update some sections.
		_multimesh_mark_all_dirty(multimesh, false, true);
		int start = multimesh->visible_instances >= 0 ? multimesh->visible_instances : multimesh->instances;
		for (int i = start; i < p_visible; i++) {
			_multimesh_mark_dirty(multimesh, i, true);
		}
	}

	multimesh->visible_instances = p_visible;
	multimesh->nextgeo_dirty_serial++;
	_multimesh_note_rt_change(multimesh);

	if (multimesh->indirect) { //we have to update the command buffer for the instance counts, in each stride this will be the second integer.
		Mesh *mesh = mesh_owner.get_or_null(multimesh->mesh);
		if (mesh != nullptr) {
			for (uint32_t i = 0; i < mesh->surface_count; i++) {
				RD::get_singleton()->buffer_update(multimesh->command_buffer, (i * sizeof(uint32_t) * INDIRECT_MULTIMESH_COMMAND_STRIDE) + sizeof(uint32_t), sizeof(uint32_t), &p_visible);
			}
		}
	}

	multimesh->dependency.changed_notify(Dependency::DEPENDENCY_CHANGED_MULTIMESH_VISIBLE_INSTANCES);
}

int MeshStorage::_multimesh_get_visible_instances(RID p_multimesh) const {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL_V(multimesh, 0);
	return multimesh->visible_instances;
}

void MeshStorage::_multimesh_set_custom_aabb(RID p_multimesh, const AABB &p_aabb) {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL(multimesh);
	multimesh->custom_aabb = p_aabb;
	multimesh->max_element_scale = MULTIMESH_SCALE_UNKNOWN; // Not updated while a custom AABB is set.
	multimesh->dependency.changed_notify(Dependency::DEPENDENCY_CHANGED_AABB);
}

AABB MeshStorage::_multimesh_get_custom_aabb(RID p_multimesh) const {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL_V(multimesh, AABB());
	return multimesh->custom_aabb;
}

AABB MeshStorage::_multimesh_get_aabb(RID p_multimesh) {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL_V(multimesh, AABB());
	if (multimesh->custom_aabb != AABB()) {
		return multimesh->custom_aabb;
	}

	if (multimesh->aabb_dirty) {
		_update_dirty_multimeshes();
	}
	return multimesh->aabb;
}

MeshStorage::MultiMeshInterpolator *MeshStorage::_multimesh_get_interpolator(RID p_multimesh) const {
	MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	ERR_FAIL_NULL_V_MSG(multimesh, nullptr, "Multimesh not found: " + itos(p_multimesh.get_id()));

	return &multimesh->interpolator;
}

void MeshStorage::_update_dirty_multimeshes() {
	while (multimesh_dirty_list) {
		MultiMesh *multimesh = multimesh_dirty_list;

		if (multimesh->data_cache.size()) { //may have been cleared, so only process if it exists

			uint32_t visible_instances = multimesh->visible_instances >= 0 ? multimesh->visible_instances : multimesh->instances;
			uint32_t buffer_offset = multimesh->motion_vectors_current_offset * multimesh->stride_cache;
			const float *data = multimesh->data_cache.ptr() + buffer_offset;

			uint32_t total_dirty_regions = multimesh->data_cache_dirty_region_count + multimesh->previous_data_cache_dirty_region_count;
			if (total_dirty_regions != 0) {
				uint32_t data_cache_dirty_region_count = Math::division_round_up(multimesh->instances, (int)MULTIMESH_DIRTY_REGION_SIZE);
				uint32_t visible_region_count = visible_instances == 0 ? 0 : Math::division_round_up(visible_instances, (uint32_t)MULTIMESH_DIRTY_REGION_SIZE);

				uint32_t region_size = multimesh->stride_cache * MULTIMESH_DIRTY_REGION_SIZE * sizeof(float);
				if (total_dirty_regions > 32 || total_dirty_regions > visible_region_count / 2) {
					//if there too many dirty regions, or represent the majority of regions, just copy all, else transfer cost piles up too much
					RD::get_singleton()->buffer_update(multimesh->buffer, buffer_offset * sizeof(float), MIN(visible_region_count * region_size, multimesh->instances * (uint32_t)multimesh->stride_cache * (uint32_t)sizeof(float)), data);
				} else {
					//not that many regions? update them all
					for (uint32_t i = 0; i < visible_region_count; i++) {
						if (multimesh->data_cache_dirty_regions[i] || multimesh->previous_data_cache_dirty_regions[i]) {
							uint32_t offset = i * region_size;
							uint32_t size = multimesh->stride_cache * (uint32_t)multimesh->instances * (uint32_t)sizeof(float);
							uint32_t region_start_index = multimesh->stride_cache * MULTIMESH_DIRTY_REGION_SIZE * i;
							RD::get_singleton()->buffer_update(multimesh->buffer, buffer_offset * sizeof(float) + offset, MIN(region_size, size - offset), &data[region_start_index]);
						}
					}
				}

				memcpy(multimesh->previous_data_cache_dirty_regions, multimesh->data_cache_dirty_regions, data_cache_dirty_region_count * sizeof(bool));
				memset(multimesh->data_cache_dirty_regions, 0, data_cache_dirty_region_count * sizeof(bool));

				multimesh->previous_data_cache_dirty_region_count = multimesh->data_cache_dirty_region_count;
				multimesh->data_cache_dirty_region_count = 0;
				multimesh->nextgeo_dirty_serial++;
			}

			if (multimesh->aabb_dirty) {
				//aabb is dirty..
				multimesh->aabb_dirty = false;
				if (multimesh->custom_aabb == AABB()) {
					_multimesh_re_create_aabb(multimesh, data, visible_instances);
					multimesh->dependency.changed_notify(Dependency::DEPENDENCY_CHANGED_AABB);
				}
			}
		}

		multimesh_dirty_list = multimesh->dirty_list;

		multimesh->dirty_list = nullptr;
		multimesh->dirty = false;
	}

	multimesh_dirty_list = nullptr;
}

bool MeshStorage::multimesh_get_nextgeo_info(RID p_multimesh, MultiMeshNextGeoInfo &r_info) const {
	r_info = MultiMeshNextGeoInfo();
	const MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	if (multimesh == nullptr) {
		return false;
	}
	r_info.buffer = multimesh->buffer;
	r_info.mesh = multimesh->mesh;
	r_info.instance_count = uint32_t(MAX(multimesh->instances, 0));
	r_info.visible_count = multimesh->visible_instances >= 0 ? uint32_t(MIN(multimesh->visible_instances, multimesh->instances)) : r_info.instance_count;
	r_info.stride = multimesh->stride_cache;
	r_info.color_offset = multimesh->color_offset_cache;
	r_info.custom_offset = multimesh->custom_data_offset_cache;
	r_info.uses_colors = multimesh->uses_colors;
	r_info.uses_custom_data = multimesh->uses_custom_data;
	r_info.dirty_serial = multimesh->nextgeo_dirty_serial;
	const uint64_t frame = RSG::rasterizer != nullptr ? RSG::rasterizer->get_frame_number() : 0;
	const bool active_mv = multimesh->motion_vectors_enabled && multimesh->motion_vectors_last_change == frame;
	r_info.motion_vectors = active_mv;
	r_info.current_offset = multimesh->motion_vectors_current_offset;
	r_info.prev_offset = active_mv ? multimesh->motion_vectors_previous_offset : multimesh->motion_vectors_current_offset;
	if (multimesh->mesh.is_valid()) {
		const Mesh *mesh = mesh_owner.get_or_null(multimesh->mesh);
		if (mesh != nullptr) {
			// GPU-expanded elements must use the same bounds as the CPU batch.
			if (mesh->custom_aabb != AABB()) {
				r_info.mesh_local_aabb = mesh->custom_aabb;
			} else if (RSG::virtual_mesh_storage != nullptr) {
				r_info.mesh_local_aabb = RSG::virtual_mesh_storage->mesh_get_culling_aabb(multimesh->mesh, mesh->aabb);
			} else {
				r_info.mesh_local_aabb = mesh->aabb;
			}
		}
	}
	r_info.eligible = multimesh->xform_format == RSE::MULTIMESH_TRANSFORM_3D && !multimesh->indirect && multimesh->instances > 0 && multimesh->mesh.is_valid() && multimesh->buffer.is_valid();
	return true;
}

uint64_t MeshStorage::multimesh_get_nextgeo_dirty_serial(RID p_multimesh) const {
	const MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
	return multimesh != nullptr ? multimesh->nextgeo_dirty_serial : 0;
}

/* SKELETON API */

RID MeshStorage::skeleton_allocate() {
	return skeleton_owner.allocate_rid();
}
void MeshStorage::skeleton_initialize(RID p_rid) {
	Skeleton skeleton;
	skeleton.self = p_rid;
	skeleton_owner.initialize_rid(p_rid, skeleton);
}

void MeshStorage::skeleton_free(RID p_rid) {
	_update_dirty_skeletons();
	if (RSG::virtual_mesh_storage != nullptr) {
		RSG::virtual_mesh_storage->skeleton_free_notify(p_rid);
	}
	skeleton_allocate_data(p_rid, 0);
	Skeleton *skeleton = skeleton_owner.get_or_null(p_rid);
	skeleton->dependency.deleted_notify(p_rid);
	skeleton_owner.free(p_rid);
}

void MeshStorage::_skeleton_make_dirty(Skeleton *skeleton) {
	if (!skeleton->dirty) {
		skeleton->dirty = true;
		skeleton->dirty_list = skeleton_dirty_list;
		skeleton_dirty_list = skeleton;
	}
}

void MeshStorage::skeleton_allocate_data(RID p_skeleton, int p_bones, bool p_2d_skeleton) {
	Skeleton *skeleton = skeleton_owner.get_or_null(p_skeleton);
	ERR_FAIL_NULL(skeleton);
	ERR_FAIL_COND(p_bones < 0);

	if (skeleton->size == p_bones && skeleton->use_2d == p_2d_skeleton) {
		return;
	}

	skeleton->size = p_bones;
	skeleton->use_2d = p_2d_skeleton;
	skeleton->uniform_set_3d = RID();

	if (skeleton->buffer.is_valid()) {
		RD::get_singleton()->free_rid(skeleton->buffer);
		skeleton->buffer = RID();
		skeleton->data.clear();
		skeleton->uniform_set_mi = RID();
	}

	if (skeleton->size) {
		skeleton->data.resize(skeleton->size * (skeleton->use_2d ? 8 : 12));
		skeleton->buffer = RD::get_singleton()->storage_buffer_create(skeleton->data.size() * sizeof(float));
		memset(skeleton->data.ptr(), 0, skeleton->data.size() * sizeof(float));

		_skeleton_make_dirty(skeleton);

		{
			Vector<RD::Uniform> uniforms;
			{
				RD::Uniform u;
				u.binding = 0;
				u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
				u.append_id(skeleton->buffer);
				uniforms.push_back(u);
			}
			skeleton->uniform_set_mi = RD::get_singleton()->uniform_set_create(uniforms, skeleton_shader.version_shader[0], SkeletonShader::UNIFORM_SET_SKELETON);
		}
	}

	skeleton->dependency.changed_notify(Dependency::DEPENDENCY_CHANGED_SKELETON_DATA);
	if (RSG::virtual_mesh_storage != nullptr) {
		RSG::virtual_mesh_storage->skeleton_data_changed(p_skeleton);
	}
}

int MeshStorage::skeleton_get_bone_count(RID p_skeleton) const {
	Skeleton *skeleton = skeleton_owner.get_or_null(p_skeleton);
	ERR_FAIL_NULL_V(skeleton, 0);

	return skeleton->size;
}

bool MeshStorage::skeleton_is_2d(RID p_skeleton) const {
	Skeleton *skeleton = skeleton_owner.get_or_null(p_skeleton);
	if (skeleton == nullptr) {
		return false;
	}
	return skeleton->use_2d;
}

const float *MeshStorage::skeleton_get_3d_data(RID p_skeleton, uint32_t &r_bone_count) const {
	Skeleton *skeleton = skeleton_owner.get_or_null(p_skeleton);
	if (skeleton == nullptr || skeleton->use_2d || skeleton->size <= 0 || skeleton->data.size() < uint32_t(skeleton->size) * 12u) {
		r_bone_count = 0u;
		return nullptr;
	}
	r_bone_count = uint32_t(skeleton->size);
	return skeleton->data.ptr();
}

void MeshStorage::skeleton_bone_set_transform(RID p_skeleton, int p_bone, const Transform3D &p_transform) {
	Skeleton *skeleton = skeleton_owner.get_or_null(p_skeleton);

	ERR_FAIL_NULL(skeleton);
	ERR_FAIL_INDEX(p_bone, skeleton->size);
	ERR_FAIL_COND(skeleton->use_2d);

	float *dataptr = skeleton->data.ptr() + p_bone * 12;

	dataptr[0] = p_transform.basis.rows[0][0];
	dataptr[1] = p_transform.basis.rows[0][1];
	dataptr[2] = p_transform.basis.rows[0][2];
	dataptr[3] = p_transform.origin.x;
	dataptr[4] = p_transform.basis.rows[1][0];
	dataptr[5] = p_transform.basis.rows[1][1];
	dataptr[6] = p_transform.basis.rows[1][2];
	dataptr[7] = p_transform.origin.y;
	dataptr[8] = p_transform.basis.rows[2][0];
	dataptr[9] = p_transform.basis.rows[2][1];
	dataptr[10] = p_transform.basis.rows[2][2];
	dataptr[11] = p_transform.origin.z;

	_skeleton_make_dirty(skeleton);
}

Transform3D MeshStorage::skeleton_bone_get_transform(RID p_skeleton, int p_bone) const {
	Skeleton *skeleton = skeleton_owner.get_or_null(p_skeleton);

	ERR_FAIL_NULL_V(skeleton, Transform3D());
	ERR_FAIL_INDEX_V(p_bone, skeleton->size, Transform3D());
	ERR_FAIL_COND_V(skeleton->use_2d, Transform3D());

	const float *dataptr = skeleton->data.ptr() + p_bone * 12;

	Transform3D t;

	t.basis.rows[0][0] = dataptr[0];
	t.basis.rows[0][1] = dataptr[1];
	t.basis.rows[0][2] = dataptr[2];
	t.origin.x = dataptr[3];
	t.basis.rows[1][0] = dataptr[4];
	t.basis.rows[1][1] = dataptr[5];
	t.basis.rows[1][2] = dataptr[6];
	t.origin.y = dataptr[7];
	t.basis.rows[2][0] = dataptr[8];
	t.basis.rows[2][1] = dataptr[9];
	t.basis.rows[2][2] = dataptr[10];
	t.origin.z = dataptr[11];

	return t;
}

void MeshStorage::skeleton_bone_set_transform_2d(RID p_skeleton, int p_bone, const Transform2D &p_transform) {
	Skeleton *skeleton = skeleton_owner.get_or_null(p_skeleton);

	ERR_FAIL_NULL(skeleton);
	ERR_FAIL_INDEX(p_bone, skeleton->size);
	ERR_FAIL_COND(!skeleton->use_2d);
	float *dataptr = skeleton->data.ptr() + p_bone * 8;

	dataptr[0] = p_transform.columns[0][0];
	dataptr[1] = p_transform.columns[1][0];
	dataptr[2] = 0;
	dataptr[3] = p_transform.columns[2][0];
	dataptr[4] = p_transform.columns[0][1];
	dataptr[5] = p_transform.columns[1][1];
	dataptr[6] = 0;
	dataptr[7] = p_transform.columns[2][1];

	_skeleton_make_dirty(skeleton);
}

Transform2D MeshStorage::skeleton_bone_get_transform_2d(RID p_skeleton, int p_bone) const {
	Skeleton *skeleton = skeleton_owner.get_or_null(p_skeleton);

	ERR_FAIL_NULL_V(skeleton, Transform2D());
	ERR_FAIL_INDEX_V(p_bone, skeleton->size, Transform2D());
	ERR_FAIL_COND_V(!skeleton->use_2d, Transform2D());

	const float *dataptr = skeleton->data.ptr() + p_bone * 8;

	Transform2D t;
	t.columns[0][0] = dataptr[0];
	t.columns[1][0] = dataptr[1];
	t.columns[2][0] = dataptr[3];
	t.columns[0][1] = dataptr[4];
	t.columns[1][1] = dataptr[5];
	t.columns[2][1] = dataptr[7];

	return t;
}

void MeshStorage::skeleton_set_base_transform_2d(RID p_skeleton, const Transform2D &p_base_transform) {
	Skeleton *skeleton = skeleton_owner.get_or_null(p_skeleton);

	ERR_FAIL_NULL(skeleton);
	ERR_FAIL_COND(!skeleton->use_2d);

	skeleton->base_transform_2d = p_base_transform;
}

void MeshStorage::_update_dirty_skeletons() {
	while (skeleton_dirty_list) {
		Skeleton *skeleton = skeleton_dirty_list;

		if (skeleton->size) {
			// GodotNext: nextgeo_skinned_runtime (#160). Snapshot previous-frame bone palette and upload
			// the current pose into VirtualMeshStorage's palette arena before updating Godot's skeleton SSBO.
			if (!skeleton->use_2d && RSG::virtual_mesh_storage != nullptr) {
				RSG::virtual_mesh_storage->skeleton_update_palette(skeleton->self, skeleton->data.ptr(), uint32_t(skeleton->size));
			}
			RD::get_singleton()->buffer_update(skeleton->buffer, 0, skeleton->data.size() * sizeof(float), skeleton->data.ptr());
		}

		skeleton_dirty_list = skeleton->dirty_list;

		skeleton->dependency.changed_notify(Dependency::DEPENDENCY_CHANGED_SKELETON_BONES);

		skeleton->version++;

		skeleton->dirty = false;
		skeleton->dirty_list = nullptr;
	}

	skeleton_dirty_list = nullptr;
}

void MeshStorage::skeleton_update_dependency(RID p_skeleton, DependencyTracker *p_instance) {
	Skeleton *skeleton = skeleton_owner.get_or_null(p_skeleton);
	ERR_FAIL_NULL(skeleton);

	p_instance->update_dependency(&skeleton->dependency);
}

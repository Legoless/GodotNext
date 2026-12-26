/**************************************************************************/
/*  next_gi_gather.cpp                                                    */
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

#include "next_gi_gather.h"

#include "core/config/project_settings.h"
#include "core/math/projection.h"
#include "core/object/callable_mp.h"
#include "core/os/mutex.h"
#include "core/templates/hash_map.h"
#include "servers/rendering/renderer_rd/effects/denoiser_bypass.h"
#include "servers/rendering/renderer_rd/effects/ss_effects.h"
#include "servers/rendering/renderer_rd/environment/next_gi.h"
#include "servers/rendering/renderer_rd/environment/next_gi_far_field.h"
#include "servers/rendering/renderer_rd/environment/next_gi_hit_lighting.h"
#include "servers/rendering/renderer_rd/environment/next_gi_reference.h"
#include "servers/rendering/renderer_rd/environment/next_gi_relight.h"
#include "servers/rendering/renderer_rd/environment/next_gi_src.h"
#include "servers/rendering/renderer_rd/environment/next_gi_swrt_trace.h"
#include "servers/rendering/renderer_rd/environment/next_gi_view.h"
#include "servers/rendering/renderer_rd/environment/next_gi_world_cache.h"
#include "servers/rendering/renderer_rd/environment/next_gi_wrc.h"
#include "servers/rendering/renderer_rd/environment/nextgi_blue_noise.h"
#include "servers/rendering/renderer_rd/environment/sky.h"
#include "servers/rendering/renderer_rd/renderer_scene_render_rd.h"
#include "servers/rendering/renderer_rd/shaders/environment/nextgi_gather.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/environment/nextgi_gather_swrt.glsl.gen.h"
#include "servers/rendering/renderer_rd/storage_rd/mesh_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_buffers_rd.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_server_globals.h"

#include <cstddef>

using namespace RendererRD;

NextGIGather *NextGIGather::singleton = nullptr;

static uint64_t nextgi_coverage_hits = 0;
static uint64_t nextgi_coverage_rays = 0;

uint64_t RendererRD::nextgi_gather_coverage_hits() {
	return nextgi_coverage_hits;
}

uint64_t RendererRD::nextgi_gather_coverage_rays() {
	return nextgi_coverage_rays;
}

struct GatherParamsGPU {
	float inv_view_proj[16];
	float prev_view_proj[16];
	float camera_pos[4];
	float prev_camera_pos[4];
	float ambient_color[4];
	float screen_jitter[4];
	uint32_t frame;
	uint32_t probes_x;
	uint32_t probes_y;
	float rt_radius;
	float max_origin_offset;
	uint32_t sky_enabled;
	uint32_t feedback_count;
	uint32_t feedback_stride;
	uint32_t record_count;
	uint32_t velocity_enabled;
	uint32_t page_rect_count;
	uint32_t pad0;
	uint32_t pad1;
	// GodotNext: ps_swrt_trace (#186). Read only by the software sibling (NEXTGI_TRACE_SDF), whose
	// detail hits' D6 lookup checks its indices against the SRC counts; pad2 and pad4 in the
	// hardware shader.
	uint32_t card_set_count;
	float max_trace_roughness;
	float reflect_divisor; // Informational (#274): the reflect kernel reads the trace size from its output.
	uint32_t reflect_enabled;
	uint32_t reflect_debug;
	uint32_t sampling_mode;
	uint32_t card_count;
	uint32_t ray_stride;
	uint32_t ray_count;
	// GodotNext: nextgi_reflection_behaviours (#132). Fog at reflection hits.
	uint32_t fog_enabled;
	uint32_t fog_depth_mode;
	float fog_density;
	float fog_height;
	float fog_height_density;
	float fog_depth_begin;
	float fog_depth_end;
	float fog_depth_curve;
	// GodotNext: nextgi_view_math / nextgi_rough_from_probes (#312). std430 aligns the vec4 below
	// to 16 bytes; slot 0 carries rough_from_probes and slot 1 the near visibility's debug scale.
	uint32_t rough_from_probes;
	float short_range_ao;
	float fog_light_color[4];
	float far_distance;
	uint32_t far_occlusion_only;
	uint32_t front_layer;
	uint32_t front_pad;
	// GodotNext: nextgi_view_math. The camera basis: the normal-roughness buffer is in view space.
	float view_to_world[12];
	float view_proj[16];
	float inv_projection[16]; // GodotNext: nextgi_near_visibility.
	uint32_t near_noise_frame;
	float bounce_strength; // Environment.nextgi_bounce_strength.
	uint32_t near_pad[2];
};
static_assert(sizeof(GatherParamsGPU) == 544, "Gather params must match nextgi_gather.glsl.");
static_assert(offsetof(GatherParamsGPU, fog_light_color) == 320, "std430 aligns fog_light_color to 16 bytes.");
static_assert(offsetof(GatherParamsGPU, view_to_world) == 352, "view_to_world must follow front_pad.");
static_assert(offsetof(GatherParamsGPU, view_proj) == 400, "view_proj must follow view_to_world.");
static_assert(offsetof(GatherParamsGPU, inv_projection) == 464, "inv_projection must follow view_proj.");
static_assert(offsetof(GatherParamsGPU, near_noise_frame) == 528, "near_noise_frame must follow inv_projection.");
static_assert(offsetof(GatherParamsGPU, bounce_strength) == 532, "bounce_strength must follow near_noise_frame.");
static_assert(offsetof(GatherParamsGPU, record_count) == 224, "record_count must follow feedback_stride.");
static_assert(offsetof(GatherParamsGPU, page_rect_count) == 232, "page_rect_count must follow velocity_enabled.");

struct ReflectCountersGPU {
	uint32_t traced = 0;
	uint32_t hits = 0;
	uint32_t misses = 0;
	uint32_t pad = 0;
	// GodotNext: ps_swrt_trace (#186). Written only by the software sibling (NEXTGI_TRACE_SDF).
	uint32_t sdf_hits = 0;
	uint32_t sdf_exhausted = 0;
	uint32_t sdf_near = 0;
	uint32_t sdf_pad = 0;
};
static_assert(sizeof(ReflectCountersGPU) == 32, "Reflect counters must match NextGIReflectCounters.");

struct GatherCountersGPU {
	uint32_t rays = 0;
	uint32_t misses = 0;
	uint32_t history_resets = 0;
	uint32_t uncovered = 0;
	uint32_t coverage_hits = 0;
	uint32_t coverage_rays = 0;
	uint32_t miss_radiance_bits = 0;
	uint32_t wrc_samples = 0;
	uint32_t sky_samples = 0;
	uint32_t screen_hits = 0;
	// GodotNext: ps_swrt_trace (#186). Written only by the software sibling (NEXTGI_TRACE_SDF):
	// SDF hits, the step-limit and near-origin ones among them, detail (mesh-SDF) hits, detail
	// hits the D6 lookup resolved, and the summed hit distance in cm (each hit at most 100 m).
	uint32_t sdf_hits = 0;
	uint32_t sdf_exhausted = 0;
	uint32_t sdf_near = 0;
	uint32_t sdf_detail_hits = 0;
	uint32_t sdf_d6_resolved = 0;
	uint32_t sdf_hit_cm_sum = 0;
	// GodotNext: nextgi_card_normal (#251). SRC feedback rays traced, and those that hit nothing.
	uint32_t feedback_rays = 0;
	uint32_t feedback_escapes = 0;
	// GodotNext: timing_attribution (#310). Gated ray counts written when NEXTGI_DETAIL_COUNTERS is defined.
	uint32_t wrc_vis_rays = 0;
	uint32_t src_coarse_vis_rays = 0;
};
static_assert(sizeof(GatherCountersGPU) == 80, "Gather counters must match NextGIGatherCounters.");

// GodotNext: nextgi_async_counters (#186). The one readback buffer the three counter buffers are
// copied into, so every published field comes from the same frame.
struct GatherReadbackGPU {
	GatherCountersGPU gather;
	uint32_t clamp_removed = 0;
	uint32_t clamp_total = 0;
	uint32_t pad[2] = {};
	ReflectCountersGPU reflect;
};
static_assert(offsetof(GatherReadbackGPU, clamp_removed) == 80, "The clamp totals follow the gather counters.");
static_assert(offsetof(GatherReadbackGPU, reflect) == 96, "The reflect counters follow the clamp totals.");

static Mutex nextgi_gather_counter_mutex;
static HashMap<uint64_t, NextGIGather *> nextgi_gather_counter_registry;
static uint64_t nextgi_gather_counter_next_token = 1;

static constexpr int NEXTGI_GATHER_VARIANT_COUNT = 13;
static constexpr uint32_t NEXTGI_GATHER_BASE_UNIFORM_COUNT = 42;

struct NextGIGather::ShaderState {
	NextgiGatherShaderRD shader;
	RID version;
	RID pipelines[NEXTGI_GATHER_VARIANT_COUNT];
};

// GodotNext: ps_swrt_trace (#186). Same variants and pipeline indices as the hardware gather;
// the hit-radiance reference (4), far field (6), GI hit lighting (7), and World Cache (8, 9) are hardware-only and stay disabled.
struct NextGIGather::SWRTShaderState {
	NextgiGatherSwrtShaderRD shader;
	RID version;
	RID pipelines[NEXTGI_GATHER_VARIANT_COUNT];
};

static Vector<String> _nextgi_gather_variant_defines() {
	Vector<String> defines;
	defines.push_back("");
	defines.push_back("#define MODE_INTEGRATE\n");
	defines.push_back("#define MODE_SRC_FEEDBACK\n");
	defines.push_back("#define MODE_COVERAGE\n");
	defines.push_back("#define MODE_HIT_RADIANCE_REFERENCE\n");
	defines.push_back("#define MODE_REFLECT\n");
	defines.push_back("#define MODE_FAR_FIELD\n");
	defines.push_back("#define MODE_HIT_LIGHTING_GI\n");
	// GodotNext: nextgi_world_cache (#294). HWRT-only variants sampling the sparse World Cache instead of SRC.
	defines.push_back("#define MODE_WORLD_CACHE\n");
	defines.push_back("#define MODE_REFLECT\n#define MODE_WORLD_CACHE\n");
	// Per-ray diffuse gather post-clamp (10), HWRT per-probe anchor pre-pass (11),
	// and per-probe mean reduction for integration (12, #313).
	defines.push_back("#define MODE_CLAMP\n");
	defines.push_back("#define MODE_ANCHOR\n");
	defines.push_back("#define MODE_PROBE_MEAN\n");
	return defines;
}

static void _store_projection(const Projection &p_projection, float r_matrix[16]) {
	for (int column = 0; column < 4; column++) {
		for (int row = 0; row < 4; row++) {
			r_matrix[column * 4 + row] = p_projection.columns[column][row];
		}
	}
}

static float _radical_inverse(uint32_t p_bits) {
	p_bits = (p_bits << 16u) | (p_bits >> 16u);
	p_bits = ((p_bits & 0x55555555u) << 1u) | ((p_bits & 0xAAAAAAAAu) >> 1u);
	p_bits = ((p_bits & 0x33333333u) << 2u) | ((p_bits & 0xCCCCCCCCu) >> 2u);
	p_bits = ((p_bits & 0x0F0F0F0Fu) << 4u) | ((p_bits & 0xF0F0F0F0u) >> 4u);
	p_bits = ((p_bits & 0x00FF00FFu) << 8u) | ((p_bits & 0xFF00FF00u) >> 8u);
	return float(p_bits) * 2.3283064365386963e-10f;
}

NextGIGather::NextGIGather() {
	if (singleton == nullptr) {
		singleton = this;
	}
}

NextGIGather::~NextGIGather() {
	{
		MutexLock lock(nextgi_gather_counter_mutex);
		if (counter_token != 0) {
			nextgi_gather_counter_registry.erase(counter_token);
			counter_token = 0;
		}
		counters_pending = false;
	}
	free_resources();
	if (singleton == this) {
		singleton = nullptr;
	}
}

void NextGIGather::_free_uniform_set() {
	// GodotNext: nextgi_overhead (#316 item 2). Uniform sets are owned by UniformSetCacheRD and
	// invalidated automatically when any bound resource or shader is freed; drop non-owning handles.
	trace_set = RID();
	uniform_set = RID();
	gather_hl_uniform_set = RID();
	gather_wc_uniform_set = RID();
	reflect_wc_uniform_set = RID();
	bound_world_cache = false;
	last_gather_uniforms.clear();
	reflect_uniform_set = RID();
	reflect_far_uniform_set = RID();
}

void NextGIGather::free_resources() {
	_free_uniform_set();
	if (denoise != nullptr) {
		memdelete(denoise);
		denoise = nullptr;
	}
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (shader != nullptr) {
		if (rd != nullptr) {
			for (int i = 0; i < NEXTGI_GATHER_VARIANT_COUNT; i++) {
				if (shader->pipelines[i].is_valid()) {
					rd->free_rid(shader->pipelines[i]);
				}
			}
		}
		if (shader->version.is_valid()) {
			shader->shader.version_free(shader->version);
		}
		memdelete(shader);
		shader = nullptr;
	}
	// GodotNext: timing_attribution (#310).
	if (detail_shader != nullptr) {
		if (rd != nullptr) {
			for (int i = 0; i < NEXTGI_GATHER_VARIANT_COUNT; i++) {
				if (detail_shader->pipelines[i].is_valid()) {
					rd->free_rid(detail_shader->pipelines[i]);
				}
			}
		}
		if (detail_shader->version.is_valid()) {
			detail_shader->shader.version_free(detail_shader->version);
		}
		memdelete(detail_shader);
		detail_shader = nullptr;
	}
	detail_shader_failed = false;
	bound_detail = false;
	// GodotNext: ps_swrt_trace (#186)
	if (swrt_shader != nullptr) {
		if (rd != nullptr) {
			for (int i = 0; i < NEXTGI_GATHER_VARIANT_COUNT; i++) {
				if (swrt_shader->pipelines[i].is_valid()) {
					rd->free_rid(swrt_shader->pipelines[i]);
				}
			}
		}
		if (swrt_shader->version.is_valid()) {
			swrt_shader->shader.version_free(swrt_shader->version);
		}
		memdelete(swrt_shader);
		swrt_shader = nullptr;
	}
	if (rd == nullptr) {
		return;
	}
	{
		// A callback for a freed readback buffer must not publish into this object.
		MutexLock lock(nextgi_gather_counter_mutex);
		if (counter_token != 0) {
			nextgi_gather_counter_registry.erase(counter_token);
			counter_token = 0;
		}
		counters_pending = false;
	}
	if (readback_buffer.is_valid()) {
		rd->free_rid(readback_buffer);
		readback_buffer = RID();
	}
	RID resources[44] = { blue_noise_texture, specular_debug_variance, specular_debug_rejected, probe_image, probe_mean_image, probe_dir_image, probe_scratch, probe_history, probe_dir_scratch, probe_dir_history, history_length, history_length_prev, probe_noise, probe_noise_prev, probe_normal_cur, probe_normal_prev, debug_raw, debug_variance, debug_history, debug_rejected, reflect_counter_buffer, specular_debug, clamp_totals_buffer, specular_raw, specular_history, specular_scratch, specular_denoised, specular_history_length, front_hit_distance, reset_mask_buffer, ambient_scratch, prev_ambient, ambient_dist_cur, ambient_dist_prev, params_buffer, counter_buffer, feedback_buffer, confidence_buffer, dummy_color, dummy_3d, dummy_storage, dummy_visibility, dummy_buffer, dummy_rw_buffer };
	for (RID resource : resources) {
		if (resource.is_valid()) {
			rd->free_rid(resource);
		}
	}
	if (sampler.is_valid()) {
		rd->free_rid(sampler);
	}
	if (sampler_nearest.is_valid()) {
		rd->free_rid(sampler_nearest);
	}
	probe_image = RID();
	probe_mean_image = RID();
	probe_dir_image = RID();
	probe_scratch = RID();
	probe_history = RID();
	probe_dir_scratch = RID();
	probe_dir_history = RID();
	history_length = RID();
	history_length_prev = RID();
	probe_noise = RID();
	probe_noise_prev = RID();
	probe_normal_cur = RID();
	probe_normal_prev = RID();
	probe_normal_valid = false;
	debug_raw = RID();
	debug_variance = RID();
	debug_history = RID();
	debug_rejected = RID();
	reflect_counter_buffer = RID();
	specular_debug = RID();
	clamp_totals_buffer = RID();
	specular_raw = RID();
	specular_history = RID();
	specular_scratch = RID();
	specular_denoised = RID();
	specular_history_length = RID();
	specular_debug_variance = RID();
	specular_debug_rejected = RID();
	specular_final = RID();
	specular_ring.reset();
	front_hit_distance = RID();
	reset_mask_buffer = RID();
	ambient_scratch = RID();
	prev_ambient = RID();
	ambient_dist_cur = RID();
	ambient_dist_prev = RID();
	blue_noise_texture = RID();
	params_buffer = RID();
	counter_buffer = RID();
	feedback_buffer = RID();
	confidence_buffer = RID();
	dummy_color = RID();
	dummy_3d = RID();
	dummy_storage = RID();
	dummy_visibility = RID();
	dummy_buffer = RID();
	dummy_rw_buffer = RID();
	sampler = RID();
	sampler_nearest = RID();
	feedback_buffer_capacity = 0;
	recent_uniform_sets[0] = RID();
	recent_uniform_sets[1] = RID();
}

bool NextGIGather::_ensure_shader() {
	NextGI *next_gi = NextGI::get_singleton();
	ERR_FAIL_NULL_V(next_gi, false);
	// GodotNext: ps_swrt_trace (#186). The software tier never constructs the ray-query ShaderRD.
	if (next_gi->get_tier_result().tier == NextGI::TIER_SOFTWARE) {
		return _ensure_swrt_shader();
	}
	if (shader != nullptr && shader->version.is_valid()) {
		return true;
	}
	ERR_FAIL_COND_V(!next_gi->can_initialize_ray_query_shaders(), false);
	shader = memnew(ShaderState);
	shader->shader.initialize(_nextgi_gather_variant_defines(), MeshStorage::mesh_nextgi_rt_chunk_defines());
	// GodotNext: shader_baker_ray_query
	// Embedded so the shader baker bakes or skips the ray-query version per target (#40).
	shader->version = shader->shader.version_create(true);
	if (!shader->version.is_valid()) {
		memdelete(shader);
		shader = nullptr;
		ERR_FAIL_V_MSG(false, "The NextGI gather shader failed to compile.");
	}
	RenderingDevice *rd = RenderingDevice::get_singleton();
	ERR_FAIL_NULL_V(rd, false);
	for (int i = 0; i < NEXTGI_GATHER_VARIANT_COUNT; i++) {
		shader->pipelines[i] = rd->compute_pipeline_create(shader->shader.version_get_shader(shader->version, i));
		if (!shader->pipelines[i].is_valid()) {
			for (int j = 0; j < i; j++) {
				if (shader->pipelines[j].is_valid()) {
					rd->free_rid(shader->pipelines[j]);
				}
			}
			shader->shader.version_free(shader->version);
			memdelete(shader);
			shader = nullptr;
			ERR_FAIL_V_MSG(false, "The NextGI gather pipeline failed to compile.");
		}
	}
	next_gi->notify_ray_query_shader_initialized();
	return true;
}

// GodotNext: timing_attribution (#310). Lazy HWRT sibling with NEXTGI_DETAIL_COUNTERS enabled;
// default baked shader stays unchanged when detail_timestamps is off.
bool NextGIGather::_ensure_detail_shader() {
	if (detail_shader != nullptr && detail_shader->version.is_valid()) {
		return true;
	}
	if (detail_shader_failed) {
		return false;
	}
	NextGI *next_gi = NextGI::get_singleton();
	if (next_gi == nullptr || next_gi->get_tier_result().tier != NextGI::TIER_HWRT || !next_gi->can_initialize_ray_query_shaders()) {
		return false;
	}
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (rd == nullptr) {
		return false;
	}
	Vector<String> defines = _nextgi_gather_variant_defines();
	for (int i = 0; i < defines.size(); i++) {
		defines.write[i] = String("#define NEXTGI_DETAIL_COUNTERS\n") + defines[i];
	}
	detail_shader = memnew(ShaderState);
	detail_shader->shader.initialize(defines, MeshStorage::mesh_nextgi_rt_chunk_defines());
	detail_shader->version = detail_shader->shader.version_create(false);
	if (!detail_shader->version.is_valid()) {
		memdelete(detail_shader);
		detail_shader = nullptr;
		detail_shader_failed = true;
		ERR_FAIL_V_MSG(false, "The NextGI gather detail-counter shader failed to compile.");
	}
	for (int i = 0; i < NEXTGI_GATHER_VARIANT_COUNT; i++) {
		detail_shader->pipelines[i] = rd->compute_pipeline_create(detail_shader->shader.version_get_shader(detail_shader->version, i));
		if (!detail_shader->pipelines[i].is_valid()) {
			for (int j = 0; j < i; j++) {
				if (detail_shader->pipelines[j].is_valid()) {
					rd->free_rid(detail_shader->pipelines[j]);
				}
			}
			detail_shader->shader.version_free(detail_shader->version);
			memdelete(detail_shader);
			detail_shader = nullptr;
			detail_shader_failed = true;
			ERR_FAIL_V_MSG(false, "The NextGI gather detail-counter pipeline failed to compile.");
		}
	}
	next_gi->notify_ray_query_shader_initialized();
	return true;
}

// GodotNext: ps_swrt_trace (#186)
bool NextGIGather::_ensure_swrt_shader() {
	if (swrt_shader != nullptr && swrt_shader->version.is_valid()) {
		return true;
	}
	RenderingDevice *rd = RenderingDevice::get_singleton();
	ERR_FAIL_NULL_V(rd, false);
	swrt_shader = memnew(SWRTShaderState);
	initialize_swrt_shader(swrt_shader->shader);
	swrt_shader->version = swrt_shader->shader.version_create(false);
	if (!swrt_shader->version.is_valid()) {
		memdelete(swrt_shader);
		swrt_shader = nullptr;
		ERR_FAIL_V_MSG(false, "The NextGI software gather shader failed to compile.");
	}
	for (int i = 0; i < NEXTGI_GATHER_VARIANT_COUNT; i++) {
		if (!swrt_shader->shader.is_variant_enabled(i)) {
			continue;
		}
		swrt_shader->pipelines[i] = rd->compute_pipeline_create(swrt_shader->shader.version_get_shader(swrt_shader->version, i));
		if (!swrt_shader->pipelines[i].is_valid()) {
			for (int j = 0; j < i; j++) {
				if (swrt_shader->pipelines[j].is_valid()) {
					rd->free_rid(swrt_shader->pipelines[j]);
				}
			}
			swrt_shader->shader.version_free(swrt_shader->version);
			memdelete(swrt_shader);
			swrt_shader = nullptr;
			ERR_FAIL_V_MSG(false, "The NextGI software gather pipeline failed to compile.");
		}
	}
	return true;
}

RID NextGIGather::_pipeline(int p_variant) const {
	if (bound_swrt) {
		return swrt_shader != nullptr ? swrt_shader->pipelines[p_variant] : RID();
	}
	if (bound_detail && detail_shader != nullptr) {
		return detail_shader->pipelines[p_variant];
	}
	return shader != nullptr ? shader->pipelines[p_variant] : RID();
}

void NextGIGather::_bind_trace_set(int64_t p_list, bool p_reads_arena) const {
	if ((bound_swrt || p_reads_arena) && trace_set.is_valid()) {
		RenderingDevice::get_singleton()->compute_list_bind_uniform_set(p_list, trace_set, 1);
	}
}

bool NextGIGather::_ensure_targets(uint32_t p_screen_w, uint32_t p_screen_h, const Size2i &p_ambient_size) {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	ERR_FAIL_NULL_V(rd, false);
	const uint32_t probes_x = nextgi_gather_probe_count_axis(p_screen_w);
	const uint32_t probes_y = nextgi_gather_probe_count_axis(p_screen_h);
	if (!sampler.is_valid()) {
		RD::SamplerState state;
		state.mag_filter = RD::SAMPLER_FILTER_LINEAR;
		state.min_filter = RD::SAMPLER_FILTER_LINEAR;
		sampler = rd->sampler_create(state);
		state.mag_filter = RD::SAMPLER_FILTER_NEAREST;
		state.min_filter = RD::SAMPLER_FILTER_NEAREST;
		sampler_nearest = rd->sampler_create(state);
	}
	if (!dummy_color.is_valid()) {
		RD::TextureFormat tf;
		tf.width = 1;
		tf.height = 1;
		tf.format = RD::DATA_FORMAT_R8G8B8A8_UNORM;
		tf.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
		dummy_color = rd->texture_create(tf, RD::TextureView());
		rd->texture_clear(dummy_color, Color(0, 0, 0, 1), 0, 1, 0, 1);
	}
	if (!dummy_3d.is_valid()) {
		RD::TextureFormat tf;
		tf.texture_type = RD::TEXTURE_TYPE_3D;
		tf.width = 1;
		tf.height = 1;
		tf.depth = 1;
		tf.format = RD::DATA_FORMAT_R16G16B16A16_SFLOAT;
		tf.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
		dummy_3d = rd->texture_create(tf, RD::TextureView());
		rd->texture_clear(dummy_3d, Color(0, 0, 0, 0), 0, 1, 0, 1);
	}
	if (!dummy_storage.is_valid()) {
		RD::TextureFormat tf;
		tf.width = 1;
		tf.height = 1;
		tf.format = RD::DATA_FORMAT_R16G16B16A16_SFLOAT;
		tf.usage_bits = RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
		dummy_storage = rd->texture_create(tf, RD::TextureView());
		rd->texture_clear(dummy_storage, Color(0, 0, 0, 0), 0, 1, 0, 1);
	}
	if (!dummy_visibility.is_valid()) {
		RD::TextureFormat tf;
		tf.width = 1;
		tf.height = 1;
		tf.format = NextGI::get_near_visibility_format();
		tf.usage_bits = NextGI::get_gi_buffer_usage_bits();
		dummy_visibility = rd->texture_create(tf, RD::TextureView());
		rd->texture_clear(dummy_visibility, Color(1, 1, 1, 1), 0, 1, 0, 1);
	}
	if (!dummy_buffer.is_valid()) {
		dummy_buffer = rd->storage_buffer_create(16);
	}
	if (!dummy_rw_buffer.is_valid()) {
		dummy_rw_buffer = rd->storage_buffer_create(16);
	}
	if (!params_buffer.is_valid()) {
		params_buffer = rd->storage_buffer_create(sizeof(GatherParamsGPU));
	}
	if (!counter_buffer.is_valid()) {
		counter_buffer = rd->storage_buffer_create(sizeof(GatherCountersGPU));
	}
	if (!ambient_scratch.is_valid() || ambient_size != p_ambient_size) {
		if (ambient_scratch.is_valid()) {
			rd->free_rid(ambient_scratch);
			ambient_scratch = RID();
		}
		if (prev_ambient.is_valid()) {
			rd->free_rid(prev_ambient);
			prev_ambient = RID();
		}
		if (ambient_dist_cur.is_valid()) {
			rd->free_rid(ambient_dist_cur);
			ambient_dist_cur = RID();
		}
		if (ambient_dist_prev.is_valid()) {
			rd->free_rid(ambient_dist_prev);
			ambient_dist_prev = RID();
		}
		RD::TextureFormat ambient_tf;
		ambient_tf.width = MAX(p_ambient_size.width, 1);
		ambient_tf.height = MAX(p_ambient_size.height, 1);
		ambient_tf.format = RD::DATA_FORMAT_R16G16B16A16_SFLOAT;
		ambient_tf.usage_bits = RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
		ambient_scratch = rd->texture_create(ambient_tf, RD::TextureView());
		ERR_FAIL_COND_V(ambient_scratch.is_null(), false);
		rd->texture_clear(ambient_scratch, Color(0, 0, 0, 0), 0, 1, 0, 1);
		prev_ambient = rd->texture_create(ambient_tf, RD::TextureView());
		ERR_FAIL_COND_V(prev_ambient.is_null(), false);
		rd->texture_clear(prev_ambient, Color(0, 0, 0, 0), 0, 1, 0, 1);
		RD::TextureFormat dist_tf;
		dist_tf.width = ambient_tf.width;
		dist_tf.height = ambient_tf.height;
		dist_tf.format = RD::DATA_FORMAT_R16_SFLOAT;
		dist_tf.usage_bits = RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
		ambient_dist_cur = rd->texture_create(dist_tf, RD::TextureView());
		ERR_FAIL_COND_V(ambient_dist_cur.is_null(), false);
		rd->texture_clear(ambient_dist_cur, Color(0, 0, 0, 0), 0, 1, 0, 1);
		ambient_dist_prev = rd->texture_create(dist_tf, RD::TextureView());
		ERR_FAIL_COND_V(ambient_dist_prev.is_null(), false);
		rd->texture_clear(ambient_dist_prev, Color(0, 0, 0, 0), 0, 1, 0, 1);
		ambient_size = p_ambient_size;
		ambient_history_valid = false;
	}

	if (probe_image.is_valid() && probe_mean_image.is_valid() && probe_dir_image.is_valid() && probe_w == probes_x && probe_h == probes_y && target_stride == ray_stride) {
		if (!confidence_buffer.is_valid()) {
			confidence_buffer = rd->storage_buffer_create(sizeof(float) * MAX(probes_x * probes_y, 1u));
		}
		return probe_image.is_valid() && probe_mean_image.is_valid() && probe_dir_image.is_valid() && confidence_buffer.is_valid();
	}
	_free_uniform_set();
	if (probe_image.is_valid()) {
		rd->free_rid(probe_image);
	}
	if (probe_mean_image.is_valid()) {
		rd->free_rid(probe_mean_image);
		probe_mean_image = RID();
	}
	if (probe_dir_image.is_valid()) {
		rd->free_rid(probe_dir_image);
		probe_dir_image = RID();
	}
	if (probe_scratch.is_valid()) {
		rd->free_rid(probe_scratch);
		probe_scratch = RID();
	}
	if (probe_history.is_valid()) {
		rd->free_rid(probe_history);
		probe_history = RID();
	}
	if (probe_dir_scratch.is_valid()) {
		rd->free_rid(probe_dir_scratch);
		probe_dir_scratch = RID();
	}
	if (probe_dir_history.is_valid()) {
		rd->free_rid(probe_dir_history);
		probe_dir_history = RID();
	}
	if (history_length.is_valid()) {
		rd->free_rid(history_length);
		history_length = RID();
	}
	if (history_length_prev.is_valid()) {
		rd->free_rid(history_length_prev);
		history_length_prev = RID();
	}
	if (probe_noise.is_valid()) {
		rd->free_rid(probe_noise);
		probe_noise = RID();
	}
	if (probe_noise_prev.is_valid()) {
		rd->free_rid(probe_noise_prev);
		probe_noise_prev = RID();
	}
	if (probe_normal_cur.is_valid()) {
		rd->free_rid(probe_normal_cur);
		probe_normal_cur = RID();
	}
	if (probe_normal_prev.is_valid()) {
		rd->free_rid(probe_normal_prev);
		probe_normal_prev = RID();
	}
	if (debug_raw.is_valid()) {
		rd->free_rid(debug_raw);
		debug_raw = RID();
	}
	if (debug_variance.is_valid()) {
		rd->free_rid(debug_variance);
		debug_variance = RID();
	}
	if (debug_history.is_valid()) {
		rd->free_rid(debug_history);
		debug_history = RID();
	}
	if (debug_rejected.is_valid()) {
		rd->free_rid(debug_rejected);
		debug_rejected = RID();
	}
	if (reset_mask_buffer.is_valid()) {
		rd->free_rid(reset_mask_buffer);
		reset_mask_buffer = RID();
	}
	history_valid = false;
	probe_normal_valid = false;
	if (confidence_buffer.is_valid()) {
		rd->free_rid(confidence_buffer);
		confidence_buffer = RID();
	}
	RD::TextureFormat tf;
	tf.width = MAX(probes_x * ray_stride, 1u);
	tf.height = MAX(probes_y * ray_stride, 1u);
	tf.format = RD::DATA_FORMAT_R16G16B16A16_SFLOAT;
	tf.usage_bits = RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
	probe_image = rd->texture_create(tf, RD::TextureView());
	ERR_FAIL_COND_V(probe_image.is_null(), false);
	rd->texture_clear(probe_image, Color(0, 0, 0, 0), 0, 1, 0, 1);

	// GodotNext: nextgi_probe_mean (#313 Part B). Per-probe RGBA16F mean irradiance (rgb) + distance (a),
	// with matching probe-resolution scratch and history buffers for 1/ray_stride^2 probe denoising.
	const Size2i mean_size = nextgi_probe_mean_size(p_screen_w, p_screen_h);
	RD::TextureFormat tf_mean;
	tf_mean.width = uint32_t(mean_size.width);
	tf_mean.height = uint32_t(mean_size.height);
	tf_mean.format = nextgi_probe_mean_format();
	tf_mean.usage_bits = RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
	probe_mean_image = rd->texture_create(tf_mean, RD::TextureView());
	ERR_FAIL_COND_V(probe_mean_image.is_null(), false);
	rd->texture_clear(probe_mean_image, Color(0, 0, 0, 0), 0, 1, 0, 1);
	probe_dir_image = rd->texture_create(tf_mean, RD::TextureView());
	ERR_FAIL_COND_V(probe_dir_image.is_null(), false);
	rd->texture_clear(probe_dir_image, Color(0, 0, 0, 0), 0, 1, 0, 1);
	probe_scratch = rd->texture_create(tf_mean, RD::TextureView());
	ERR_FAIL_COND_V(probe_scratch.is_null(), false);
	rd->texture_clear(probe_scratch, Color(0, 0, 0, 0), 0, 1, 0, 1);
	probe_history = rd->texture_create(tf_mean, RD::TextureView());
	ERR_FAIL_COND_V(probe_history.is_null(), false);
	rd->texture_clear(probe_history, Color(0, 0, 0, 0), 0, 1, 0, 1);
	probe_dir_scratch = rd->texture_create(tf_mean, RD::TextureView());
	ERR_FAIL_COND_V(probe_dir_scratch.is_null(), false);
	rd->texture_clear(probe_dir_scratch, Color(0, 0, 0, 0), 0, 1, 0, 1);
	probe_dir_history = rd->texture_create(tf_mean, RD::TextureView());
	ERR_FAIL_COND_V(probe_dir_history.is_null(), false);
	rd->texture_clear(probe_dir_history, Color(0, 0, 0, 0), 0, 1, 0, 1);

	RD::TextureFormat tf_length;
	tf_length.width = MAX(probes_x, 1u);
	tf_length.height = MAX(probes_y, 1u);
	tf_length.format = RD::DATA_FORMAT_R8_UINT;
	tf_length.usage_bits = RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
	history_length = rd->texture_create(tf_length, RD::TextureView());
	ERR_FAIL_COND_V(history_length.is_null(), false);
	rd->texture_clear(history_length, Color(0, 0, 0, 0), 0, 1, 0, 1);
	history_length_prev = rd->texture_create(tf_length, RD::TextureView());
	ERR_FAIL_COND_V(history_length_prev.is_null(), false);
	rd->texture_clear(history_length_prev, Color(0, 0, 0, 0), 0, 1, 0, 1);

	RD::TextureFormat tf_noise = tf_length;
	tf_noise.format = RD::DATA_FORMAT_R16G16_SFLOAT;
	probe_noise = rd->texture_create(tf_noise, RD::TextureView());
	ERR_FAIL_COND_V(probe_noise.is_null(), false);
	rd->texture_clear(probe_noise, Color(0, 0, 0, 0), 0, 1, 0, 1);
	probe_noise_prev = rd->texture_create(tf_noise, RD::TextureView());
	ERR_FAIL_COND_V(probe_noise_prev.is_null(), false);
	rd->texture_clear(probe_noise_prev, Color(0, 0, 0, 0), 0, 1, 0, 1);

	RD::TextureFormat tf_normal;
	tf_normal.width = MAX(probes_x, 1u);
	tf_normal.height = MAX(probes_y, 1u);
	tf_normal.format = RD::DATA_FORMAT_R8G8B8A8_UNORM;
	tf_normal.usage_bits = RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
	probe_normal_cur = rd->texture_create(tf_normal, RD::TextureView());
	ERR_FAIL_COND_V(probe_normal_cur.is_null(), false);
	rd->texture_clear(probe_normal_cur, Color(0, 0, 0, 0), 0, 1, 0, 1);
	probe_normal_prev = rd->texture_create(tf_normal, RD::TextureView());
	ERR_FAIL_COND_V(probe_normal_prev.is_null(), false);
	rd->texture_clear(probe_normal_prev, Color(0, 0, 0, 0), 0, 1, 0, 1);

	// No per-probe dirty AABB list exists yet, so the mask starts clear. select_reset_probes()
	// already turns such a list into the mask the temporal pass reads.
	const PackedByteArray reset_mask = NextGIDenoise::select_reset_probes(Vector<Rect2i>(), Size2i(probes_x, probes_y));
	Vector<uint32_t> reset_values;
	reset_values.resize(reset_mask.size());
	for (int i = 0; i < reset_mask.size(); i++) {
		reset_values.write[i] = reset_mask[i] != 0 ? 1u : 0u;
	}
	reset_mask_buffer = rd->storage_buffer_create(MAX(uint32_t(reset_values.size()), 1u) * sizeof(uint32_t));
	ERR_FAIL_COND_V(reset_mask_buffer.is_null(), false);
	if (!reset_values.is_empty()) {
		rd->buffer_update(reset_mask_buffer, 0, reset_values.size() * sizeof(uint32_t), reset_values.ptr());
	}
	confidence_buffer = rd->storage_buffer_create(sizeof(float) * MAX(probes_x * probes_y, 1u));
	probe_w = probes_x;
	probe_h = probes_y;
	target_stride = ray_stride;
	return true;
}

void NextGIGather::set_front_layer_inputs(RID p_depth, RID p_normal_roughness, RID p_reflection) {
	front_layer = p_depth.is_valid() && p_normal_roughness.is_valid() && p_reflection.is_valid();
	front_depth = front_layer ? p_depth : RID();
	front_normal_roughness = front_layer ? p_normal_roughness : RID();
	front_reflection = front_layer ? p_reflection : RID();
}

Size2i NextGIGather::get_front_hit_distance_size() const {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (rd == nullptr || !front_hit_distance.is_valid()) {
		return Size2i();
	}
	const RD::TextureFormat format = rd->texture_get_format(front_hit_distance);
	return Size2i(int32_t(format.width), int32_t(format.height));
}

uint32_t NextGIGather::get_shader_version_count() const {
	uint32_t count = shader != nullptr && shader->version.is_valid() ? 1u : 0u;
	if (detail_shader != nullptr && detail_shader->version.is_valid()) {
		count++;
	}
	return count;
}

void NextGIGather::init() {
	denoise = memnew(NextGIDenoise);
#ifdef DEBUG_ENABLED
	// GodotNext: nextgi_rr_hooks
	if (OS::get_singleton() != nullptr) {
		const NextGIDenoise::RRHooks hooks = NextGIDenoise::parse_rr_hooks(OS::get_singleton()->get_environment("GODOT_NEXTGI_RR_HOOKS"));
		rr_stabilizer_enabled = hooks.stabilizer_enabled;
		rr_probe_history_cap = hooks.probe_temporal_max_history;
		rr_specular_filter_enabled = hooks.specular_filter_enabled;
		rr_sampling_mode = uint32_t(hooks.sampling_mode);
	}
#endif
}

bool NextGIGather::_bind(RenderDataRD *p_render_data, uint32_t p_feedback_count, uint32_t p_feedback_stride, bool p_rough_from_probes) {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	NextGI *next_gi = NextGI::get_singleton();
	NextGIRelight *relight = NextGIRelight::get_singleton();
	NextGISRC *src = NextGISRC::get_singleton();
	MeshStorage *mesh_storage = MeshStorage::get_singleton();
	RendererSceneRenderRD *scene = RendererSceneRenderRD::get_singleton();
	ERR_FAIL_NULL_V(rd, false);
	ERR_FAIL_NULL_V(p_render_data, false);
	ERR_FAIL_NULL_V(next_gi, false);
	// GodotNext: ps_swrt_trace (#186). The software tier traces the global SDF through the
	// sibling ShaderRD: no TLAS, no arena records, no far field and no hit-radiance reference.
	const bool swrt = next_gi->get_tier_result().tier == NextGI::TIER_SOFTWARE;
	NextGISWRTTrace *swrt_tracer = swrt ? next_gi->get_swrt_trace() : nullptr;
	if (swrt) {
		if (swrt_tracer == nullptr || !swrt_tracer->is_ready()) {
			return false;
		}
	} else {
		ERR_FAIL_NULL_V(next_gi->get_rt_scene(), false);
	}
	bound_swrt = swrt;
	// GodotNext: nextgi_world_cache (#294). When World Cache replaces SRC on this view, src and relight are not allocated.
	const bool world_cache_replaces_src = !swrt && next_gi->is_world_cache_replacing_src();
	if (!world_cache_replaces_src) {
		ERR_FAIL_NULL_V(relight, false);
		ERR_FAIL_NULL_V(src, false);
	}
	ERR_FAIL_NULL_V(scene, false);
	Ref<RenderSceneBuffersRD> rb = p_render_data->render_buffers;
	ERR_FAIL_COND_V(rb.is_null(), false);
	const Size2i screen = rb->get_internal_size();
	last_screen_w = screen.x;
	last_screen_h = screen.y;
	// Integration covers its whole output image, so the images between it and RB_TEX_AMBIENT have that size.
	const Size2i ambient_target = rb->has_texture(RB_SCOPE_GI, RB_TEX_AMBIENT) ? rb->get_texture_slice_size(RB_SCOPE_GI, RB_TEX_AMBIENT, 0) : screen;
	if (!_ensure_shader() || !_ensure_targets(screen.x, screen.y, ambient_target)) {
		return false;
	}
	const RID tlas = swrt ? RID() : next_gi->get_rt_scene()->get_tlas();
	const RID depth = front_layer ? front_depth : rb->get_depth_texture();
	// A frame that did not rebuild the TLAS still holds the previous build, which a freed mesh invalidates.
	if ((!swrt && (!tlas.is_valid() || !next_gi->get_rt_scene()->is_tlas_traceable())) || !depth.is_valid() || !rb->has_texture(RB_SCOPE_GI, RB_TEX_AMBIENT)) {
		return false;
	}

	RID chunks[4] = { dummy_buffer, dummy_buffer, dummy_buffer, dummy_buffer };
	if (mesh_storage != nullptr) {
		const uint32_t chunk_count = MIN(mesh_storage->mesh_nextgi_rt_get_chunk_count(), 4u);
		for (uint32_t i = 0; i < chunk_count; i++) {
			const RID chunk = mesh_storage->mesh_nextgi_rt_get_chunk_buffer(i);
			if (chunk.is_valid()) {
				chunks[i] = chunk;
			}
		}
	}
	RID sky_tex = dummy_color;
	uint32_t sky_enabled = 0;
	float sky_energy = 1.0f;
	Color ambient(0, 0, 0, 1);
	if (p_render_data->environment.is_valid()) {
		ambient = scene->environment_get_ambient_light(p_render_data->environment);
		ambient *= scene->environment_get_ambient_light_energy(p_render_data->environment);
		const RID sky = scene->environment_get_sky(p_render_data->environment);
		SkyRD *sky_rd = scene->get_sky();
		if (sky.is_valid() && sky_rd != nullptr) {
			const RID radiance = sky_rd->sky_get_radiance_texture_2d(sky);
			if (radiance.is_valid()) {
				sky_tex = radiance;
				sky_enabled = sky_rd->sky_radiance_mipmaps_are_means() ? 2 : 1; // NEXTGI_SKY_WITH_MEANS.
				// sky_get_radiance_texture_2d already bakes bg_energy_multiplier * baked_exposure.
				sky_energy = 1.0f / MAX(sky_rd->sky_get_baked_exposure(sky), 1e-4f);
			}
		}
	}
	RenderSceneDataRD *scene_data = p_render_data->scene_data;
	ERR_FAIL_NULL_V(scene_data, false);
	// GodotNext: nextgi_view_math. The depth texture holds the corrected projection's
	// clip z (reverse Z, flip_y), so every reconstruction and reprojection uses it.
	const ViewMatrices view = view_matrices(*scene_data);
	last_view_proj = view.view_proj;
	last_inv_view_proj = view.inv_view_proj;
	GatherParamsGPU params;
	_store_projection(view.inv_view_proj, params.inv_view_proj);
	_store_projection(view.prev_view_proj, params.prev_view_proj);
	last_prev_view_proj = view.prev_view_proj;
	last_prev_view_proj_same_jitter = view.prev_view_proj_same_jitter;
	last_camera_pos = scene_data->cam_transform.origin;
	last_prev_camera_pos = scene_data->prev_cam_transform.origin;
	params.camera_pos[0] = scene_data->cam_transform.origin.x;
	params.camera_pos[1] = scene_data->cam_transform.origin.y;
	params.camera_pos[2] = scene_data->cam_transform.origin.z;
	params.prev_camera_pos[0] = scene_data->prev_cam_transform.origin.x;
	params.prev_camera_pos[1] = scene_data->prev_cam_transform.origin.y;
	params.prev_camera_pos[2] = scene_data->prev_cam_transform.origin.z;
	params.ambient_color[0] = ambient.r;
	params.ambient_color[1] = ambient.g;
	params.ambient_color[2] = ambient.b;
	params.ambient_color[3] = sky_energy;
	params.screen_jitter[0] = float(MAX(screen.x, 1));
	params.screen_jitter[1] = float(MAX(screen.y, 1));
	params.screen_jitter[2] = float(frame % 256) / 256.0f;
	params.screen_jitter[3] = _radical_inverse(frame % 256);
	params.frame = frame;
	params.probes_x = nextgi_gather_probe_count_axis(screen.x);
	params.probes_y = nextgi_gather_probe_count_axis(screen.y);
	const float rt_radius = float(GLOBAL_GET("rendering/global_illumination/nextgi/rt_scene_radius"));
	params.rt_radius = rt_radius > 0.0f ? rt_radius : 1.0f;
	params.max_origin_offset = relight != nullptr ? MAX(relight->get_max_origin_offset(), 0.001f) : 0.01f;
	params.sky_enabled = sky_enabled;
	params.feedback_count = p_feedback_count;
	params.feedback_stride = MAX(p_feedback_stride, 1u);
	// GodotNext: ps_swrt_trace (#186). On the software tier record i is SWRT instance i (the record
	// pass in the AS-updates slot): detail hits and the SRC feedback read it.
	params.record_count = swrt ? swrt_tracer->get_record_count() : next_gi->get_rt_scene()->get_total_record_count();
	params.far_distance = MAX(float(GLOBAL_GET("rendering/global_illumination/nextgi/far_field_distance")), params.rt_radius);
	params.far_occlusion_only = bool(GLOBAL_GET("rendering/global_illumination/nextgi/far_field_occlusion_only")) ? 1u : 0u;
	params.page_rect_count = relight != nullptr ? relight->get_page_rect_count() : 0u;
	const NextGI::QualityParams &quality = NextGI::get_quality_params(next_gi->get_quality_setting());
	// GodotNext: nextgi_reflection_behaviours (#132). The Environment value caps
	// the quality preset.
	const float env_max_roughness = p_render_data->environment.is_valid() ? scene->environment_get_nextgi_max_roughness_to_trace(p_render_data->environment) : 0.4f;
	params.max_trace_roughness = NextGI::nextgi_effective_max_roughness(quality.max_trace_roughness, env_max_roughness);
	params.reflect_divisor = float(quality.reflection_divisor);
	params.reflect_enabled = NextGI::is_reflections_enabled() ? 1u : 0u;
	params.reflect_debug = next_gi->get_active_debug_view() == NextGI::DEBUG_VIEW_SPECULAR_HIT ? 1u : 0u;
	params.sampling_mode = rr_sampling_mode;
	// GodotNext: ps_swrt_trace (#186)
	params.card_set_count = (swrt && src != nullptr) ? src->get_card_set_count() : 0u;
	params.card_count = (swrt && src != nullptr) ? src->get_card_count() : 0u;
	params.ray_stride = ray_stride;
	params.ray_count = ray_count;
	params.fog_enabled = 0u;
	params.fog_depth_mode = 0u;
	params.fog_density = 0.0f;
	params.fog_height = 0.0f;
	params.fog_height_density = 0.0f;
	params.fog_depth_begin = 0.0f;
	params.fog_depth_end = 1.0f;
	params.fog_depth_curve = 1.0f;
	params.fog_light_color[0] = 0.0f;
	params.fog_light_color[1] = 0.0f;
	params.fog_light_color[2] = 0.0f;
	params.fog_light_color[3] = 1.0f;
	if (p_render_data->environment.is_valid()) {
		const RID environment = p_render_data->environment;
		if (scene->environment_get_fog_enabled(environment) && scene->environment_get_nextgi_fog_on_reflection_hits(environment)) {
			params.fog_enabled = 1u;
			params.fog_depth_mode = scene->environment_get_fog_mode(environment) == RSE::ENV_FOG_MODE_DEPTH ? 1u : 0u;
			params.fog_density = scene->environment_get_fog_density(environment);
			params.fog_height = scene->environment_get_fog_height(environment);
			params.fog_height_density = scene->environment_get_fog_height_density(environment);
			const RenderSceneDataRD::FogParameters fog = scene_data->get_fog_parameters(*scene, environment);
			params.fog_depth_begin = fog.depth_begin;
			params.fog_depth_end = fog.depth_end;
			params.fog_depth_curve = fog.depth_curve;
			params.fog_light_color[0] = fog.light_color.r;
			params.fog_light_color[1] = fog.light_color.g;
			params.fog_light_color[2] = fog.light_color.b;
			params.fog_light_color[3] = fog.light_energy;
		}
	}
	RID hiz_texture = dummy_color;
	RID last_frame_texture = dummy_color;
	if (rb.is_valid() && rb->has_texture(RB_SCOPE_SSR, RB_HIZ) && rb->has_texture(RB_SCOPE_SSLF, RB_LAST_FRAME)) {
		const RD::TextureFormat hiz_format = rd->texture_get_format(rb->get_texture(RB_SCOPE_SSR, RB_HIZ));
		const RD::TextureFormat color_format = rd->texture_get_format(rb->get_texture(RB_SCOPE_SSLF, RB_LAST_FRAME));
		hiz_texture = rb->get_texture_slice(RB_SCOPE_SSR, RB_HIZ, 0, 0, 1, hiz_format.mipmaps);
		last_frame_texture = rb->get_texture_slice(RB_SCOPE_SSLF, RB_LAST_FRAME, 0, 0, 1, color_format.mipmaps);
		params.pad0 = hiz_texture.is_valid() && last_frame_texture.is_valid() ? 1u : 0u;
		params.pad1 = hiz_format.mipmaps > 0 ? hiz_format.mipmaps - 1 : 0;
	}
	RID normal_roughness = front_layer ? front_normal_roughness : dummy_color;
	RID velocity = dummy_color;
	last_normal_roughness = front_layer ? front_normal_roughness : RID();
	if (!front_layer && rb->has_texture(SNAME("forward_clustered"), SNAME("normal_roughness"))) {
		const RID nr = rb->get_texture(SNAME("forward_clustered"), SNAME("normal_roughness"));
		if (nr.is_valid()) {
			normal_roughness = nr;
			last_normal_roughness = nr;
		}
	}
	if (!front_layer && rb->has_velocity_buffer(false)) {
		const RID vel = rb->get_velocity_buffer(false);
		if (vel.is_valid()) {
			velocity = vel;
		}
	}
	const bool have_velocity = !front_layer && velocity != dummy_color;
	params.velocity_enabled = (have_velocity && last_normal_roughness.is_valid()) ? 1u : 0u;
	last_depth = depth;
	last_inv_projection = view.inv_projection; // GodotNext: nextgi_view_math
	last_velocity = have_velocity ? velocity : RID();
	params.front_layer = front_layer ? 1u : 0u;
	params.rough_from_probes = p_rough_from_probes ? 1u : 0u;
	params.short_range_ao = CLAMP(GLOBAL_GET_CACHED(float, "rendering/global_illumination/nextgi/debug/short_range_ao"), 0.0f, 1.0f);
	params.front_pad = 0u;
	NextGIViewMath::store_basis(view.view_to_world, params.view_to_world); // GodotNext: nextgi_view_math
	_store_projection(view.view_proj, params.view_proj);
	_store_projection(view.inv_projection, params.inv_projection);
	params.near_noise_frame = nextgi_near_noise_frame(scene_data->taa_jitter, frame);
	params.bounce_strength = p_render_data->environment.is_valid() ? scene->environment_get_nextgi_bounce_strength(p_render_data->environment) : 1.0f;
	params.near_pad[0] = 0u;
	params.near_pad[1] = 0u;
	rd->buffer_update(params_buffer, 0, sizeof(params), &params);

	// GodotNext: nextgi_hit_lighting (#129). Snapshot view parameters for hit lighting if active this frame.
	last_view_to_world = view.view_to_world;
	last_hiz_texture = hiz_texture;
	last_frame_color_texture = last_frame_texture;
	last_sky_texture = sky_tex;
	last_hiz_max_mip = params.pad1;
	last_rt_radius = params.rt_radius;
	last_max_origin_offset = params.max_origin_offset;
	last_max_trace_roughness = params.max_trace_roughness;
	last_sky_enabled = params.sky_enabled != 0u;
	last_sky_energy = sky_energy;
	last_reflect_enabled = params.reflect_enabled != 0u;
	last_reflect_debug = params.reflect_debug != 0u;
	last_ambient_color = ambient;
	last_fog_enabled = params.fog_enabled != 0u;
	last_fog_depth_mode = params.fog_depth_mode != 0u;
	last_fog_density = params.fog_density;
	last_fog_height = params.fog_height;
	last_fog_height_density = params.fog_height_density;
	last_fog_depth_begin = params.fog_depth_begin;
	last_fog_depth_end = params.fog_depth_end;
	last_fog_depth_curve = params.fog_depth_curve;
	last_fog_light_color = Color(params.fog_light_color[0], params.fog_light_color[1], params.fog_light_color[2], 1.0f);
	last_fog_light_energy = params.fog_light_color[3];

	_free_uniform_set();
	RID page_rects = relight != nullptr ? relight->get_page_rect_buffer() : RID();
	if (!page_rects.is_valid()) {
		page_rects = dummy_buffer;
	}
	RID surfaces = swrt ? RID() : next_gi->get_rt_scene()->get_surface_record_buffer();
	if (!surfaces.is_valid()) {
		surfaces = dummy_buffer;
	}
	RID records = swrt ? swrt_tracer->get_record_buffer() : next_gi->get_rt_scene()->get_instance_record_buffer();
	if (!records.is_valid()) {
		records = dummy_buffer;
	}
	RID cards = src != nullptr ? src->get_card_buffer() : RID();
	RID card_sets = src != nullptr ? src->get_card_set_buffer() : RID();
	if (!cards.is_valid()) {
		cards = dummy_buffer;
	}
	if (!card_sets.is_valid()) {
		card_sets = dummy_buffer;
	}
	if (!feedback_buffer.is_valid()) {
		feedback_buffer_capacity = nextgi_feedback_buffer_capacity_bytes(0u, sizeof(uint32_t) * 4u);
		feedback_buffer = rd->storage_buffer_create(feedback_buffer_capacity);
		feedback_buffer_alloc_count++;
	}
	RID indirect = relight != nullptr ? relight->get_indirect_texture() : RID();
	if (!indirect.is_valid()) {
		indirect = dummy_storage;
	}
	RID radiance = relight != nullptr ? relight->get_radiance_texture() : RID();
	if (!radiance.is_valid()) {
		radiance = dummy_color;
	}
	RID material_depth = src != nullptr ? src->get_atlas_texture(NextGISRC::ATLAS_DEPTH) : RID();
	if (!material_depth.is_valid()) {
		material_depth = dummy_color;
	}
	hit_radiance_reference = false;
	RID ref_materials = dummy_buffer;
	RID ref_lights = dummy_buffer;
	RID ref_params = dummy_buffer;
	if (!swrt && int(GLOBAL_GET("rendering/global_illumination/nextgi/debug/gather_hit_radiance")) == 1 && next_gi->get_reference() != nullptr) {
		RID materials;
		RID lights;
		RID estimator;
		if (next_gi->get_reference()->prepare_estimator(p_render_data, materials, lights, estimator)) {
			ref_materials = materials;
			ref_lights = lights;
			ref_params = estimator;
			hit_radiance_reference = true;
		}
	}
	NextGIWRC *wrc = next_gi->get_wrc(p_render_data->render_buffers.ptr());
	RID wrc_radiance = dummy_color;
	RID wrc_visibility = dummy_color;
	RID wrc_offsets = dummy_3d;
	RID wrc_params = dummy_buffer;
	if (wrc != nullptr && wrc->is_ready()) {
		if (wrc->get_radiance().is_valid()) {
			wrc_radiance = wrc->get_radiance();
		}
		if (wrc->get_visibility().is_valid()) {
			wrc_visibility = wrc->get_visibility();
		}
		if (wrc->get_offsets().is_valid()) {
			wrc_offsets = wrc->get_offsets();
		}
		if (wrc->get_params_buffer().is_valid()) {
			wrc_params = wrc->get_params_buffer();
		}
	}
	if (!reflect_counter_buffer.is_valid()) {
		reflect_counter_buffer = rd->storage_buffer_create(sizeof(ReflectCountersGPU));
	}
	if (!clamp_totals_buffer.is_valid()) {
		clamp_totals_buffer = rd->storage_buffer_create(sizeof(uint32_t) * 2);
	}
	if (!blue_noise_texture.is_valid()) {
		RD::TextureFormat noise_format;
		noise_format.width = 64;
		noise_format.height = 64;
		noise_format.format = RD::DATA_FORMAT_R8G8_UNORM;
		noise_format.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_UPDATE_BIT;
		Vector<Vector<uint8_t>> noise_data;
		Vector<uint8_t> noise;
		noise.resize(64 * 64 * 2);
		memcpy(noise.ptrw(), nextgi_blue_noise_tile, 64 * 64 * 2);
		noise_data.push_back(noise);
		blue_noise_texture = rd->texture_create(noise_format, RD::TextureView(), noise_data);
	}
	last_reflection_output = front_layer ? front_reflection : (rb->has_texture(RB_SCOPE_GI, RB_TEX_REFLECTION) ? rb->get_texture(RB_SCOPE_GI, RB_TEX_REFLECTION) : RID());
	// GodotNext: nextgi_reflect_divisor (#274). The trace follows the preset's reflection_divisor.
	last_trace_size = nextgi_reflect_trace_size(screen, quality.reflection_divisor);
	if (last_screen_w > 0 && last_screen_h > 0) {
		const uint32_t trace_w = uint32_t(last_trace_size.width);
		const uint32_t trace_h = uint32_t(last_trace_size.height);
		const RD::TextureFormat specular_format = rd->texture_get_format(specular_raw.is_valid() ? specular_raw : probe_image);
		if (!specular_raw.is_valid() || specular_format.width != trace_w || specular_format.height != trace_h) {
			RID *textures[7] = { &specular_raw, &specular_history, &specular_scratch, &specular_denoised, &specular_history_length, &specular_debug_variance, &specular_debug_rejected };
			for (RID *texture : textures) {
				if (texture->is_valid()) {
					rd->free_rid(*texture);
				}
			}
			RD::TextureFormat trace_format;
			trace_format.width = trace_w;
			trace_format.height = trace_h;
			trace_format.format = RD::DATA_FORMAT_R16G16B16A16_SFLOAT;
			trace_format.usage_bits = RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
			for (RID *texture : textures) {
				*texture = rd->texture_create(trace_format, RD::TextureView());
				rd->texture_clear(*texture, Color(0, 0, 0, 0), 0, 1, 0, 1);
			}
			specular_final = RID();
			specular_ring.reset();
		}
		// The hit distance is written per trace pixel too (plan §8: at trace resolution).
		// GodotNext: nextgi_front_layer_hit (#276). Only the view's gather writes the view's
		// texture. The front layer's gather traces after it in the frame and writes every trace
		// pixel, 65504 where no front layer is, so it writes its own target.
		if (front_layer) {
			if (front_hit_distance.is_valid()) {
				const RD::TextureFormat hit_format = rd->texture_get_format(front_hit_distance);
				if (hit_format.width != trace_w || hit_format.height != trace_h) {
					rd->free_rid(front_hit_distance);
					front_hit_distance = RID();
				}
			}
			if (!front_hit_distance.is_valid()) {
				RD::TextureFormat hit_format;
				hit_format.width = trace_w;
				hit_format.height = trace_h;
				hit_format.format = RD::DATA_FORMAT_R16_SFLOAT;
				hit_format.usage_bits = RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
				front_hit_distance = rd->texture_create(hit_format, RD::TextureView());
				ERR_FAIL_COND_V(front_hit_distance.is_null(), false);
				// A texel the trace has not written yet reads as a miss.
				rd->texture_clear(front_hit_distance, Color(65504.0, 0, 0, 0), 0, 1, 0, 1);
			}
		} else {
			NextGI::ensure_specular_hit_buffer(rb.ptr(), last_trace_size);
		}
	}
	last_specular_hit = nextgi_specular_hit_target(front_layer, front_hit_distance, rb->has_texture(RB_SCOPE_GI, RB_TEX_SPECULAR_HIT) ? rb->get_texture(RB_SCOPE_GI, RB_TEX_SPECULAR_HIT) : RID());
	if (params.reflect_debug != 0u && specular_debug.is_valid()) {
		const RD::TextureFormat debug_format = rd->texture_get_format(specular_debug);
		if (int32_t(debug_format.width) != last_trace_size.width || int32_t(debug_format.height) != last_trace_size.height) {
			rd->free_rid(specular_debug);
			specular_debug = RID();
		}
	}
	if (params.reflect_debug != 0u && !specular_debug.is_valid()) {
		RD::TextureFormat debug_tf;
		debug_tf.width = uint32_t(last_trace_size.width);
		debug_tf.height = uint32_t(last_trace_size.height);
		debug_tf.format = RD::DATA_FORMAT_R16G16B16A16_SFLOAT;
		debug_tf.usage_bits = RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
		specular_debug = rd->texture_create(debug_tf, RD::TextureView());
	}
	// GodotNext: nextgi_near_visibility. Only the view's gather integrates; the front layer's never writes the view's texture.
	RID near_visibility = dummy_visibility;
	if (!front_layer && !NextGI::is_reflections_only()) {
		NextGI::ensure_near_visibility_buffer(rb.ptr());
		if (rb->has_texture(RB_SCOPE_GI, RB_TEX_NEAR_VISIBILITY)) {
			near_visibility = rb->get_texture(RB_SCOPE_GI, RB_TEX_NEAR_VISIBILITY);
		}
	}
	RID confidence = confidence_buffer.is_valid() ? confidence_buffer : dummy_rw_buffer;
	const NextGIFarField *far_field = swrt ? nullptr : next_gi->get_rt_scene()->get_far_field();
	const RID far_tlas = far_field != nullptr && far_field->is_trace_ready() ? far_field->get_tlas() : tlas;
	// GodotNext: pu_dlss_rr (#206). Capture per-rb bypass state for this frame's line-8 passes.
	current_frame_rr_bypass = DenoiserBypass::is_bypassed(rb.ptr());
	const bool stabilizer_active = rr_stabilizer_enabled && !current_frame_rr_bypass;
	RD::Uniform uniforms[NEXTGI_GATHER_BASE_UNIFORM_COUNT + 1] = {
		RD::Uniform(RD::UNIFORM_TYPE_ACCELERATION_STRUCTURE, 0, tlas),
		RD::Uniform(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 1, Vector<RID>({ sampler_nearest, depth })),
		RD::Uniform(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 2, Vector<RID>({ sampler, radiance })),
		RD::Uniform(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 3, Vector<RID>({ sampler_nearest, material_depth })),
		RD::Uniform(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 4, Vector<RID>({ sampler, sky_tex })),
		RD::Uniform(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 5, Vector<RID>({ sampler_nearest, ambient_dist_prev.is_valid() ? ambient_dist_prev : dummy_color })),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 6, cards),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 7, card_sets),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 8, records),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 9, surfaces),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 10, chunks[0]),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 11, chunks[1]),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 12, chunks[2]),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 13, chunks[3]),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 14, page_rects),
		RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 15, probe_image),
		// GodotNext: nextgi_rr_hooks / pu_dlss_rr (#206) — with the stabilizer bypassed, integration writes ambient directly.
		RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 16, stabilizer_active ? ambient_scratch : rb->get_texture(RB_SCOPE_GI, RB_TEX_AMBIENT)),
		RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 17, indirect),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 18, params_buffer),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 19, counter_buffer),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 20, feedback_buffer),
		RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 21, probe_mean_image),
		RD::Uniform(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 22, Vector<RID>({ sampler_nearest, wrc_offsets })),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 23, ref_materials),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 24, ref_lights),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 25, ref_params),
		RD::Uniform(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 26, Vector<RID>({ sampler, wrc_radiance })),
		RD::Uniform(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 27, Vector<RID>({ sampler, wrc_visibility })),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 28, wrc_params),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 29, confidence),
		RD::Uniform(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 30, Vector<RID>({ sampler_nearest, hiz_texture })),
		RD::Uniform(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 31, Vector<RID>({ sampler, last_frame_texture })),
		RD::Uniform(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 32, Vector<RID>({ sampler_nearest, normal_roughness })),
		RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 33, Vector<RID>({ specular_raw.is_valid() ? specular_raw : probe_image })),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 34, reflect_counter_buffer.is_valid() ? reflect_counter_buffer : dummy_rw_buffer),
		RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 35, Vector<RID>({ last_specular_hit.is_valid() ? last_specular_hit : probe_image })),
		RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 36, Vector<RID>({ specular_debug.is_valid() ? specular_debug : probe_image })),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 37, clamp_totals_buffer.is_valid() ? clamp_totals_buffer : dummy_rw_buffer),
		RD::Uniform(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 38, Vector<RID>({ sampler_nearest, blue_noise_texture.is_valid() ? blue_noise_texture : dummy_color })),
		RD::Uniform(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 46, Vector<RID>({ sampler_nearest, probe_normal_cur.is_valid() ? probe_normal_cur : dummy_color })),
		RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 50, probe_dir_image),
		RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 51, near_visibility),
		RD::Uniform(RD::UNIFORM_TYPE_ACCELERATION_STRUCTURE, 39, far_tlas),
	};
	UniformSetCacheRD *usc = UniformSetCacheRD::get_singleton();
	ERR_FAIL_NULL_V(usc, false);
	if (swrt) {
		// GodotNext: ps_swrt_trace (#186), nextgi_overhead (#316 item 2). The sibling declares neither
		// the TLAS, the arena nor the reference bindings; skip binding 0 (null TLAS) and look up
		// cached sets via UniformSetCacheRD. Set 1 is the SDF trace with this view's params.
		LocalVector<RD::Uniform> swrt_uniforms;
		swrt_uniforms.reserve(NEXTGI_GATHER_BASE_UNIFORM_COUNT - 1u);
		for (uint32_t i = 1u; i < NEXTGI_GATHER_BASE_UNIFORM_COUNT; i++) {
			swrt_uniforms.push_back(uniforms[i]);
		}
		NextGIVoxelLighting *voxel_lighting = next_gi->get_voxel_lighting();
		const RID swrt_rid = swrt_shader->shader.version_get_shader(swrt_shader->version, 0);
		uniform_set = usc->get_cache_vec(swrt_rid, 0, swrt_uniforms);
		reflect_uniform_set = usc->get_cache_vec(swrt_shader->shader.version_get_shader(swrt_shader->version, 5), 0, swrt_uniforms);
		swrt_tracer->prepare_view_params(p_render_data, voxel_lighting);
		swrt_tracer->build_detail_froxels(p_render_data, voxel_lighting);
		trace_set = swrt_tracer->get_cached_trace_uniform_set(swrt_rid, 1, true, voxel_lighting);
		if (nextgi_uniform_set_record_reuse(recent_uniform_sets, uniform_set)) {
			uniform_set_reuse_count++;
		}
		bound_detail = false;
		bound_tier = "SWRT";
		return uniform_set.is_valid() && trace_set.is_valid();
	}
	// GodotNext: timing_attribution (#310). Select the detail-counter sibling only when detail profiling is on.
	const bool want_detail = GLOBAL_GET_CACHED(bool, "debug/settings/profiler/detail_timestamps");
	ShaderState *active_hwrt = (want_detail && _ensure_detail_shader()) ? detail_shader : shader;
	bound_detail = (active_hwrt == detail_shader);
	// Snapshot base gather uniforms (bindings 0..38) for UniformSetCacheRD lookup and optional MODE_HIT_LIGHTING_GI (#128, #316).
	last_gather_uniforms.clear();
	last_gather_uniforms.reserve(NEXTGI_GATHER_BASE_UNIFORM_COUNT + 4);
	for (uint32_t i = 0; i < NEXTGI_GATHER_BASE_UNIFORM_COUNT; i++) {
		last_gather_uniforms.push_back(uniforms[i]);
	}
	const RID shader_rid = active_hwrt->shader.version_get_shader(active_hwrt->version, 0);
	if (rd->has_feature(RD::SUPPORTS_BINDLESS)) {
		ERR_FAIL_NULL_V(mesh_storage, false);
		trace_set = mesh_storage->mesh_nextgi_rt_get_chunk_set(shader_rid);
		ERR_FAIL_COND_V(trace_set.is_null(), false);
	}
	uniform_set = usc->get_cache_vec(shader_rid, 0, last_gather_uniforms);
	// GodotNext: nextgi_reflect (#60). The reflect variant takes the same set plus the reflection image.
	const RID reflect_shader_rid = active_hwrt->shader.version_get_shader(active_hwrt->version, 5);
	reflect_uniform_set = usc->get_cache_vec(reflect_shader_rid, 0, last_gather_uniforms);
	if (far_field != nullptr && far_field->is_trace_ready()) {
		LocalVector<RD::Uniform> far_uniforms;
		far_uniforms.reserve(NEXTGI_GATHER_BASE_UNIFORM_COUNT + 1);
		for (uint32_t i = 0; i < NEXTGI_GATHER_BASE_UNIFORM_COUNT + 1; i++) {
			far_uniforms.push_back(uniforms[i]);
		}
		const RID reflect_far_shader_rid = active_hwrt->shader.version_get_shader(active_hwrt->version, 6);
		reflect_far_uniform_set = usc->get_cache_vec(reflect_far_shader_rid, 0, far_uniforms);
	}
	// GodotNext: nextgi_world_cache (#294). When World Cache is active, bind variants 8 (gather) and 9 (reflect)
	// with bindings 44..45 pointing at the sparse World Cache buffers. Zero extra sets when World Cache is off.
	NextGIWorldCache *wc = next_gi->is_world_cache_active() ? next_gi->get_world_cache() : nullptr;
	if (wc != nullptr && wc->is_ready()) {
		LocalVector<RD::Uniform> wc_uniforms;
		wc_uniforms.reserve(NEXTGI_GATHER_BASE_UNIFORM_COUNT + 2);
		for (uint32_t i = 0; i < NEXTGI_GATHER_BASE_UNIFORM_COUNT; i++) {
			wc_uniforms.push_back(uniforms[i]);
		}
		wc_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 44, wc->get_keys_buffer()));
		wc_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 45, wc->get_radiance_buffer()));
		const RID wc_gather_rid = active_hwrt->shader.version_get_shader(active_hwrt->version, 8);
		const RID wc_reflect_rid = active_hwrt->shader.version_get_shader(active_hwrt->version, 9);
		gather_wc_uniform_set = usc->get_cache_vec(wc_gather_rid, 0, wc_uniforms);
		reflect_wc_uniform_set = usc->get_cache_vec(wc_reflect_rid, 0, wc_uniforms);
		bound_world_cache = gather_wc_uniform_set.is_valid() && reflect_wc_uniform_set.is_valid();
	}
	if (nextgi_uniform_set_record_reuse(recent_uniform_sets, uniform_set)) {
		uniform_set_reuse_count++;
	}
	bound_tier = "HWRT";
	return uniform_set.is_valid();
}

// GodotNext: nextgi_async_counters (#186). The counters reach fill_info() one or more frames late.
void NextGIGather::_request_counters() {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (rd == nullptr || !counter_buffer.is_valid() || !clamp_totals_buffer.is_valid() || !reflect_counter_buffer.is_valid()) {
		return;
	}
	uint64_t token = 0;
	{
		MutexLock lock(nextgi_gather_counter_mutex);
		if (counters_pending) {
			return;
		}
		counters_pending = true;
		token = nextgi_gather_counter_next_token++;
		counter_token = token;
		nextgi_gather_counter_registry.insert(token, this);
	}
	if (!readback_buffer.is_valid()) {
		readback_buffer = rd->storage_buffer_create(sizeof(GatherReadbackGPU));
	}
	Error err = readback_buffer.is_valid() ? OK : FAILED;
	if (err == OK) {
		rd->buffer_copy(counter_buffer, readback_buffer, 0, offsetof(GatherReadbackGPU, gather), sizeof(GatherCountersGPU));
		rd->buffer_copy(clamp_totals_buffer, readback_buffer, 0, offsetof(GatherReadbackGPU, clamp_removed), sizeof(uint32_t) * 2);
		rd->buffer_copy(reflect_counter_buffer, readback_buffer, 0, offsetof(GatherReadbackGPU, reflect), sizeof(ReflectCountersGPU));
		err = rd->buffer_get_data_async(readback_buffer, callable_mp_static(&NextGIGather::_counters_received).bind(token), 0, sizeof(GatherReadbackGPU));
	}
	if (err != OK) {
		MutexLock lock(nextgi_gather_counter_mutex);
		nextgi_gather_counter_registry.erase(token);
		counter_token = 0;
		counters_pending = false;
	}
}

void NextGIGather::_counters_received(const Vector<uint8_t> &p_data, uint64_t p_token) {
	MutexLock lock(nextgi_gather_counter_mutex);
	NextGIGather **owner = nextgi_gather_counter_registry.getptr(p_token);
	if (owner == nullptr) {
		return;
	}
	NextGIGather *self = *owner;
	nextgi_gather_counter_registry.erase(p_token);
	self->counter_token = 0;
	self->counters_pending = false;
	if (p_data.size() < int(sizeof(GatherReadbackGPU))) {
		return;
	}
	GatherReadbackGPU got;
	memcpy(&got, p_data.ptr(), sizeof(got));
	self->last_clamp_removed = got.clamp_removed;
	self->last_clamp_total = got.clamp_total;
	self->last_reflection_traced = got.reflect.traced;
	self->last_reflection_hits = got.reflect.hits;
	self->last_reflection_misses = got.reflect.misses;
	self->last_reflect_sdf_hits = got.reflect.sdf_hits;
	self->last_reflect_sdf_exhausted = got.reflect.sdf_exhausted;
	self->last_reflect_sdf_near = got.reflect.sdf_near;
	self->last_rays = got.gather.rays;
	self->last_misses = got.gather.misses;
	self->last_resets = got.gather.history_resets;
	self->last_uncovered = got.gather.uncovered;
	self->last_coverage_hits = got.gather.coverage_hits;
	self->last_coverage_rays = got.gather.coverage_rays;
	self->last_miss_luminance = float(got.gather.miss_radiance_bits) / 64.0f;
	self->last_wrc_samples = got.gather.wrc_samples;
	self->last_sky_samples = got.gather.sky_samples;
	self->last_screen_hits = got.gather.screen_hits;
	self->last_sdf_hits = got.gather.sdf_hits;
	self->last_sdf_exhausted = got.gather.sdf_exhausted;
	self->last_sdf_near = got.gather.sdf_near;
	self->last_sdf_detail_hits = got.gather.sdf_detail_hits;
	self->last_sdf_d6_resolved = got.gather.sdf_d6_resolved;
	self->last_sdf_hit_cm_sum = got.gather.sdf_hit_cm_sum;
	self->last_feedback_rays = got.gather.feedback_rays;
	self->last_feedback_escapes = got.gather.feedback_escapes;
	self->last_wrc_vis_rays = got.gather.wrc_vis_rays;
	self->last_src_coarse_vis_rays = got.gather.src_coarse_vis_rays;
	nextgi_coverage_hits = got.gather.coverage_hits;
	nextgi_coverage_rays = got.gather.coverage_rays;
}

void NextGIGather::gather(RenderDataRD *p_render_data, bool p_diffuse) {
	// GodotNext: nextgi_async_counters (#186). The last_* counters are published by the
	// asynchronous readback, one snapshot per frame, so they are not cleared here.
	if (NextGI *next_gi = NextGI::get_singleton()) {
		const NextGI::QualityParams &quality = NextGI::get_quality_params(next_gi->get_quality_setting());
		ray_stride = quality.diffuse_rays_per_probe >= 64 ? 8u : 4u;
		ray_count = quality.diffuse_rays_per_probe;
	}
	NextGIRelight *relight = NextGIRelight::get_singleton();
	LocalVector<uint32_t> feedback;
	if (p_diffuse && relight != nullptr) {
		for (const NextGIRelight::ScheduledPage &page : relight->get_scheduled_pages()) {
			feedback.push_back(page.indirect_x | (page.indirect_y << 16));
			feedback.push_back(page.record_index);
			feedback.push_back(page.card_index);
			feedback.push_back(page.uv_packed);
		}
	}
	RenderingDevice *rd = RenderingDevice::get_singleton();
	// GodotNext: nextgi_overhead (#316 item 3). Keep a persistent growing feedback buffer so
	// steady-state frames reuse its RID (and UniformSetCacheRD entries) with only buffer_update().
	_free_uniform_set();
	if (rd != nullptr && !feedback.is_empty()) {
		const uint32_t needed_bytes = uint32_t(feedback.size() * sizeof(uint32_t));
		if (!feedback_buffer.is_valid() || needed_bytes > feedback_buffer_capacity) {
			if (feedback_buffer.is_valid()) {
				rd->free_rid(feedback_buffer);
				feedback_buffer = RID();
			}
			feedback_buffer_capacity = nextgi_feedback_buffer_capacity_bytes(feedback_buffer_capacity, needed_bytes);
			feedback_buffer = rd->storage_buffer_create(feedback_buffer_capacity);
			feedback_buffer_alloc_count++;
		}
		if (feedback_buffer.is_valid()) {
			rd->buffer_update(feedback_buffer, 0, needed_bytes, feedback.ptr());
		}
	}
	const uint32_t feedback_count = feedback.size() / 4;
	// local_size is 8x8. Stride matches local_size_x so gid.x + gid.y * stride covers the list once.
	const uint32_t stride = 8u;
	// GodotNext: nextgi_rough_from_probes (#312). Denoised probe_mean_image is populated before
	// MODE_REFLECT / standalone hit lighting only when diffuse gather runs on the main full-NextGI view.
	const bool rough_from_probes = p_diffuse && !front_layer && !NextGI::is_lumen_lite();
	if (!_bind(p_render_data, feedback_count, stride, rough_from_probes)) {
		return;
	}
	GatherCountersGPU zero;
	rd->buffer_update(counter_buffer, 0, sizeof(zero), &zero);
	const uint32_t clamp_zero[2] = { 0u, 0u };
	rd->buffer_update(clamp_totals_buffer, 0, sizeof(clamp_zero), clamp_zero);
	const uint32_t groups_x = MAX((nextgi_gather_probe_count_axis(last_screen_w) + 7u) / 8u, 1u);
	const uint32_t groups_y = MAX((nextgi_gather_probe_count_axis(last_screen_h) + 7u) / 8u, 1u);

	// GodotNext: nextgi_hit_lighting (#129, #128). Prepare hit-lighting execute params once when active on HWRT.
	NextGI *hl_next_gi = NextGI::get_singleton();
	const bool hl_refl_eligible = !bound_swrt && hl_next_gi != nullptr && p_render_data != nullptr && last_screen_w > 0 && last_screen_h > 0 &&
			hl_next_gi->is_hit_lighting_active_for_view(p_render_data->environment);
	const bool hl_gi_eligible = hl_refl_eligible && p_diffuse && !front_layer && !hit_radiance_reference &&
			hl_next_gi->is_hit_lighting_gi_active_for_view(p_render_data->environment);

	NextGIHitLighting::ExecuteParams ep;
	if (hl_refl_eligible) {
		ep.render_data = p_render_data;
		ep.rt_scene = hl_next_gi->get_rt_scene();
		ep.hit_materials = hl_next_gi->get_hit_materials();
		ep.src = hl_next_gi->get_src();
		ep.relight = NextGIRelight::get_singleton();
		ep.wrc = hl_next_gi->get_wrc(p_render_data->render_buffers.ptr());
		if (hl_next_gi->is_world_cache_active() && hl_next_gi->get_world_cache() != nullptr && hl_next_gi->get_world_cache()->is_ready()) {
			ep.wc_keys = hl_next_gi->get_world_cache()->get_keys_buffer();
			ep.wc_radiance = hl_next_gi->get_world_cache()->get_radiance_buffer();
		}
		ep.depth = last_depth.is_valid() ? last_depth : dummy_color;
		ep.normal_roughness = last_normal_roughness.is_valid() ? last_normal_roughness : dummy_color;
		ep.hiz = last_hiz_texture.is_valid() ? last_hiz_texture : dummy_color;
		ep.last_frame = last_frame_color_texture.is_valid() ? last_frame_color_texture : dummy_color;
		ep.sky_tex = last_sky_texture.is_valid() ? last_sky_texture : dummy_color;
		ep.blue_noise = blue_noise_texture.is_valid() ? blue_noise_texture : dummy_color;
		ep.sampler_linear = sampler;
		ep.sampler_nearest = sampler_nearest;
		ep.dummy_color = dummy_color;
		ep.dummy_buffer = dummy_buffer;
		ep.reflection_out = specular_raw;
		ep.hit_distance_out = last_specular_hit;
		ep.debug_out = specular_debug;
		ep.reflect_counter_buffer = reflect_counter_buffer;
		ep.screen_size = Size2i(int(last_screen_w), int(last_screen_h));
		ep.trace_size = last_trace_size;
		ep.inv_view_proj = last_inv_view_proj;
		ep.view_proj = last_view_proj;
		ep.prev_view_proj = last_prev_view_proj;
		ep.view_to_world = last_view_to_world;
		ep.camera_pos = last_camera_pos;
		ep.rt_radius = last_rt_radius;
		ep.max_origin_offset = last_max_origin_offset;
		ep.max_trace_roughness = last_max_trace_roughness;
		ep.frame = frame;
		ep.max_reflection_bounces = NextGI::read_max_reflection_bounces();
		ep.hiz_max_mip = last_hiz_max_mip;
		ep.reflect_enabled = last_reflect_enabled;
		ep.reflect_debug = last_reflect_debug;
		ep.blue_noise_mode = rr_sampling_mode == 0u;
		ep.front_layer = front_layer;
		ep.sky_enabled = last_sky_enabled;
		ep.sky_energy = last_sky_energy;
		ep.ambient_color = last_ambient_color;
		ep.fog_enabled = last_fog_enabled;
		ep.fog_depth_mode = last_fog_depth_mode;
		ep.fog_density = last_fog_density;
		ep.fog_height = last_fog_height;
		ep.fog_height_density = last_fog_height_density;
		ep.fog_depth_begin = last_fog_depth_begin;
		ep.fog_depth_end = last_fog_depth_end;
		ep.fog_depth_curve = last_fog_depth_curve;
		ep.fog_light_color = last_fog_light_color;
		ep.fog_light_energy = last_fog_light_energy;
		ep.time = p_render_data->scene_data != nullptr ? float(p_render_data->scene_data->time) : 0.0f;
		// The combined GI+reflect mark runs before _denoise_probes() / MODE_PROBE_MEAN, so keep
		// probe_mean_valid false until MODE_PROBE_MEAN completes below. That mark leaves the pixels
		// that read the probes to shade_reflections_combined().
		ep.probe_mean_image = probe_mean_image;
		ep.probe_dir_image = probe_dir_image;
		ep.probe_normal_tex = probe_normal_cur;
		ep.probe_mean_valid = false;
	}

	bool ran_gi_hit_lighting = false;
	NextGIHitLighting *hl = nullptr;
	if (hl_gi_eligible) {
		hl = hl_next_gi->ensure_hit_lighting();
		const uint32_t gi_max_rays = probe_w * probe_h * ray_count;
		if (hl != nullptr && hl->begin_combined(ep, gi_max_rays) && shader != nullptr && last_gather_uniforms.size() == NEXTGI_GATHER_BASE_UNIFORM_COUNT) {
			const uint32_t hit_mat_count = ep.hit_materials->get_material_count();
			const uint32_t hit_max_rays = hl->get_combined_max_rays();
			const uint32_t hit_rec_count = ep.hit_materials->get_record_count();
			rd->buffer_update(params_buffer, offsetof(GatherParamsGPU, card_set_count), sizeof(uint32_t), &hit_mat_count);
			rd->buffer_update(params_buffer, offsetof(GatherParamsGPU, card_count), sizeof(uint32_t), &hit_max_rays);
			rd->buffer_update(params_buffer, offsetof(GatherParamsGPU, front_pad), sizeof(uint32_t), &hit_rec_count);

			LocalVector<RD::Uniform> gi_hl_uniforms;
			gi_hl_uniforms.reserve(NEXTGI_GATHER_BASE_UNIFORM_COUNT + 4);
			for (uint32_t i = 0; i < last_gather_uniforms.size(); i++) {
				gi_hl_uniforms.push_back(last_gather_uniforms[i]);
			}
			const RID hit_surf_buf = ep.hit_materials->get_hit_surface_buffer().is_valid() ? ep.hit_materials->get_hit_surface_buffer() : dummy_buffer;
			const RID hit_mat_buf = ep.hit_materials->get_material_table_buffer().is_valid() ? ep.hit_materials->get_material_table_buffer() : dummy_buffer;
			gi_hl_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 40, hit_surf_buf));
			gi_hl_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 41, hit_mat_buf));
			gi_hl_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 42, hl->get_record_buffer()));
			gi_hl_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 43, hl->get_counter_buffer()));
			ShaderState *active_hwrt = (bound_detail && detail_shader != nullptr) ? detail_shader : shader;
			const RID gi_hl_shader_rid = active_hwrt->shader.version_get_shader(active_hwrt->version, 7);
			UniformSetCacheRD *usc = UniformSetCacheRD::get_singleton();
			gather_hl_uniform_set = usc != nullptr ? usc->get_cache_vec(gi_hl_shader_rid, 0, gi_hl_uniforms) : RID();
			if (gather_hl_uniform_set.is_valid()) {
				ran_gi_hit_lighting = true;
			}
		}
	}

	// GodotNext: timing_attribution (#310). Per-dispatch detail timestamps behind the profile flag.
	const bool detail_stamps = RENDER_TIMESTAMP_DETAIL_ENABLED();
	auto stamp_detail = [&](const char *p_sub) {
		if (detail_stamps) {
			RSG::utilities->capture_timestamp(String(front_layer ? "NextGI Front Layer: " : "NextGI: Diffuse gather: ") + p_sub);
		}
	};

	if (p_diffuse) {
		if (denoise != nullptr && probe_normal_cur.is_valid() && probe_normal_prev.is_valid() && last_depth.is_valid() && last_normal_roughness.is_valid() && probe_w > 0 && probe_h > 0) {
			stamp_detail("Probe normals");
			if (probe_normal_valid) {
				const Vector3i pn_extent(probe_w, probe_h, 1);
				rd->texture_copy(probe_normal_cur, probe_normal_prev, Vector3(0, 0, 0), Vector3(0, 0, 0), Vector3(pn_extent), 0, 0, 0, 0);
			} else {
				rd->texture_clear(probe_normal_prev, Color(0, 0, 0, 0), 0, 1, 0, 1);
			}
			NextGIDenoise::ProbeNormalParams pn_params;
			pn_params.depth = last_depth;
			pn_params.normal_roughness = last_normal_roughness;
			pn_params.probe_normal_out = probe_normal_cur;
			pn_params.screen_size = Size2i(last_screen_w, last_screen_h);
			pn_params.probe_count = Size2i(probe_w, probe_h);
			pn_params.inv_projection = last_inv_projection;
			pn_params.probe_extent = 16;
			denoise->process_probe_normals(pn_params);
			probe_normal_valid = true;
		}
		const uint32_t ray_groups_x = MAX((probe_w * ray_stride + 7u) / 8u, 1u);
		const uint32_t ray_groups_y = MAX((probe_h * ray_stride + 7u) / 8u, 1u);
		if (!bound_swrt) {
			stamp_detail("Anchor");
		} else {
			stamp_detail("Trace");
		}
		RD::ComputeListID list = rd->compute_list_begin();
		if (!bound_swrt) {
			rd->compute_list_bind_compute_pipeline(list, _pipeline(11));
			rd->compute_list_bind_uniform_set(list, uniform_set, 0);
			_bind_trace_set(list);
			rd->compute_list_dispatch(list, groups_x, groups_y, 1);
			if (detail_stamps) {
				rd->compute_list_end();
				stamp_detail("Trace");
				list = rd->compute_list_begin();
			} else {
				rd->compute_list_add_barrier(list);
			}
		}
		if (ran_gi_hit_lighting) {
			rd->compute_list_bind_compute_pipeline(list, _pipeline(7));
			rd->compute_list_bind_uniform_set(list, gather_hl_uniform_set, 0);
		} else if (!hit_radiance_reference && bound_world_cache && gather_wc_uniform_set.is_valid()) {
			rd->compute_list_bind_compute_pipeline(list, _pipeline(8));
			rd->compute_list_bind_uniform_set(list, gather_wc_uniform_set, 0);
		} else {
			rd->compute_list_bind_compute_pipeline(list, _pipeline(hit_radiance_reference ? 4 : 0));
			rd->compute_list_bind_uniform_set(list, uniform_set, 0);
		}
		_bind_trace_set(list);
		rd->compute_list_dispatch(list, ray_groups_x, ray_groups_y, 1);
		if (!ran_gi_hit_lighting) {
			if (detail_stamps) {
				rd->compute_list_end();
				stamp_detail("Clamp");
				list = rd->compute_list_begin();
			} else {
				rd->compute_list_add_barrier(list);
			}
			rd->compute_list_bind_compute_pipeline(list, _pipeline(10));
			rd->compute_list_bind_uniform_set(list, uniform_set, 0);
			_bind_trace_set(list, false);
			rd->compute_list_dispatch(list, groups_x, groups_y, 1);
		}
		rd->compute_list_end();
		diffuse_dispatches++;
		// GodotNext: ps_lumen_lite (#183). The per-frame count Lite's dispatch check reads.
		NextGI::get_singleton()->note_gather_dispatch();
	}
	if (p_diffuse && feedback_count > 0) {
		stamp_detail("Feedback");
		const uint32_t feedback_groups_y = MAX((feedback_count + 63u) / 64u, 1u);
		const RD::ComputeListID list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(list, _pipeline(2));
		rd->compute_list_bind_uniform_set(list, uniform_set, 0);
		_bind_trace_set(list);
		rd->compute_list_dispatch(list, 1, feedback_groups_y, 1);
		rd->compute_list_end();
	}
	if (p_diffuse && bool(GLOBAL_GET("rendering/global_illumination/nextgi/debug/coverage_counter"))) {
		stamp_detail("Coverage");
		const uint32_t half_x = MAX((last_screen_w / 2u + 7u) / 8u, 1u);
		const uint32_t half_y = MAX((last_screen_h / 2u + 7u) / 8u, 1u);
		const RD::ComputeListID list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(list, _pipeline(3));
		rd->compute_list_bind_uniform_set(list, uniform_set, 0);
		_bind_trace_set(list);
		rd->compute_list_dispatch(list, half_x, half_y, 1);
		rd->compute_list_end();
	}
	// GodotNext: nextgi_hit_lighting_gi (#128). When GI hit lighting is active, mark reflections into
	// the same hit-record buffer, run the single 16-bit counting sort (disjoint key ranges), shade
	// diffuse GI hits back into probe_image, and THEN run MODE_CLAMP (firefly clamp +
	// probe_dist / confidence reduction) over all probe rays before spatial/temporal filtering.
	bool gi_hl_shaded = false;
	if (ran_gi_hit_lighting && hl != nullptr) {
		gi_hl_shaded = hl->mark_sort_and_shade_gi(ep, probe_image);
		if (p_diffuse) {
			stamp_detail("Clamp");
			const RD::ComputeListID list = rd->compute_list_begin();
			rd->compute_list_bind_compute_pipeline(list, _pipeline(10));
			rd->compute_list_bind_uniform_set(list, uniform_set, 0);
			_bind_trace_set(list, false);
			rd->compute_list_dispatch(list, groups_x, groups_y, 1);
			rd->compute_list_end();
		}
	}
	// GodotNext: nextgi_probe_mean (#313 Part B). Reduce raw clamped probe texels to per-probe means
	// first, then run temporal and spatial denoising directly at probe resolution (1/ray_stride^2 work).
	if (p_diffuse) {
		if (!front_layer && !NextGI::is_lumen_lite()) {
			stamp_detail("Probe mean");
			const RD::ComputeListID list = rd->compute_list_begin();
			rd->compute_list_bind_compute_pipeline(list, _pipeline(12));
			rd->compute_list_bind_uniform_set(list, uniform_set, 0);
			_bind_trace_set(list, false);
			rd->compute_list_dispatch(list, groups_x, groups_y, 1);
			rd->compute_list_end();
			_denoise_probes();
			ep.probe_mean_valid = rough_from_probes;
		}
	}
	// GodotNext: nextgi_reflect (#60). One specular trace per trace pixel.
	// GodotNext: nextgi_reflect_divisor (#274). The trace size follows the preset's reflection_divisor.
	// GodotNext: nextgi_hit_lighting (#129). When hit lighting for reflections is active on HWRT, run
	// Mark -> World Light Grid -> Hit Sort -> Hit Lighting writing specular_raw before _denoise_specular().
	// Surface Cache mode skips this completely and runs MODE_REFLECT byte-identically.
	const uint32_t reflect_groups_x = nextgi_reflect_dispatch_groups(uint32_t(last_trace_size.width));
	const uint32_t reflect_groups_y = nextgi_reflect_dispatch_groups(uint32_t(last_trace_size.height));
	bool ran_hit_lighting = false;
	if (gi_hl_shaded && hl != nullptr) {
		ran_hit_lighting = hl->shade_reflections_combined(ep);
		if (ran_hit_lighting) {
			hl_next_gi->note_reflection_dispatch();
		}
	} else if (hl_refl_eligible) {
		hl = hl_next_gi->ensure_hit_lighting();
		if (hl != nullptr) {
			ran_hit_lighting = hl->execute(ep);
			if (ran_hit_lighting) {
				hl_next_gi->note_reflection_dispatch();
			}
		}
	}
	if (!ran_hit_lighting && reflect_uniform_set.is_valid() && last_screen_w > 0 && last_screen_h > 0) {
		stamp_detail("Reflection trace");
		ReflectCountersGPU zero_reflect;
		rd->buffer_update(reflect_counter_buffer, 0, sizeof(zero_reflect), &zero_reflect);
		const RD::ComputeListID list = rd->compute_list_begin();
		if (bound_world_cache && reflect_wc_uniform_set.is_valid()) {
			rd->compute_list_bind_compute_pipeline(list, _pipeline(9));
			rd->compute_list_bind_uniform_set(list, reflect_wc_uniform_set, 0);
		} else {
			rd->compute_list_bind_compute_pipeline(list, _pipeline(5));
			rd->compute_list_bind_uniform_set(list, reflect_uniform_set, 0);
		}
		_bind_trace_set(list);
		rd->compute_list_dispatch(list, reflect_groups_x, reflect_groups_y, 1);
		rd->compute_list_end();
		// GodotNext: ps_lumen_lite (#183)
		NextGI::get_singleton()->note_reflection_dispatch();
	}
	// GodotNext: ps_swrt_trace (#186). The far field is the hardware tier's (plan L8).
	NextGIRTScene *far_rt_scene = bound_swrt ? nullptr : NextGI::get_singleton()->get_rt_scene();
	const NextGIFarField *far_field = far_rt_scene != nullptr ? far_rt_scene->get_far_field() : nullptr;
	if (far_field != nullptr && far_field->is_trace_ready() && reflect_far_uniform_set.is_valid() && last_screen_w > 0 && last_screen_h > 0) {
		stamp_detail("Far field");
		const RD::ComputeListID list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(list, _pipeline(6));
		rd->compute_list_bind_uniform_set(list, reflect_far_uniform_set, 0);
		_bind_trace_set(list);
		rd->compute_list_dispatch(list, reflect_groups_x, reflect_groups_y, 1);
		rd->compute_list_end();
		// GodotNext: ps_lumen_lite (#183)
		NextGI::get_singleton()->note_reflection_dispatch();
	}
	// GodotNext: nextgi_denoise_specular (#54). Temporal accumulation, then a three-pass a-trous
	// spatial filter, then the joint-bilateral upsample into RB_TEX_REFLECTION.
	_denoise_specular();
	_request_counters();
	frame++;
}

void NextGIGather::_denoise_probes() {
	if (denoise == nullptr || probe_w == 0 || probe_h == 0 || !probe_mean_image.is_valid() || !probe_dir_image.is_valid() || !probe_scratch.is_valid()) {
		return;
	}
	if (!last_depth.is_valid() || !last_normal_roughness.is_valid()) {
		return;
	}
	if (RENDER_TIMESTAMP_DETAIL_ENABLED()) {
		RSG::utilities->capture_timestamp(front_layer ? "NextGI Front Layer: Probe denoise" : "NextGI: Diffuse gather: Probe denoise");
	}

	RenderingDevice *rd = RenderingDevice::get_singleton();
	NextGI *next_gi = NextGI::get_singleton();
	const int debug_view = next_gi != nullptr ? int(next_gi->get_active_debug_view()) : -1;
	const bool raw_view = debug_view == int(NextGI::DEBUG_VIEW_DENOISE_RAW);
	const bool variance_view = debug_view == int(NextGI::DEBUG_VIEW_DENOISE_VARIANCE);
	const bool history_view = debug_view == int(NextGI::DEBUG_VIEW_DENOISE_HISTORY);
	const bool rejected_view = debug_view == int(NextGI::DEBUG_VIEW_DENOISE_REJECTED);
	if ((raw_view || variance_view || history_view || rejected_view) && _ensure_debug_textures()) {
		if (raw_view && probe_image.is_valid()) {
			// Keep DEBUG_VIEW_DENOISE_RAW at full per-texel directional resolution (#313 step 6).
			const Vector3i extent(probe_w * ray_stride, probe_h * ray_stride, 1);
			rd->texture_copy(probe_image, debug_raw, Vector3(), Vector3(), extent, 0, 0, 0, 0);
		}
	}

	// GodotNext: nextgi_probe_mean (#313 Part B). Denoise at probe resolution (probe_w x probe_h, stride 1), directly
	// on probe_mean_image (1/64 the work at Epic). nextgi_probe_denoise_steps() has the order of the passes.
	const Size2i mean_size(probe_w, probe_h);
	NextGIDenoise::TemporalParams temporal;
	temporal.depth = last_depth;
	temporal.normal_roughness = last_normal_roughness;
	temporal.velocity = last_velocity.is_valid() ? last_velocity : dummy_color;
	temporal.history_length = history_length;
	temporal.history_length_prev = history_length_prev;
	temporal.probe_noise = probe_noise;
	temporal.probe_noise_prev = probe_noise_prev;
	temporal.prev_probe_normal = probe_normal_prev;
	temporal.cur_probe_normal = probe_normal_cur;
	temporal.reset_mask = reset_mask_buffer;
	temporal.probe_size = mean_size;
	temporal.screen_size = Size2i(last_screen_w, last_screen_h);
	// A probe's history is the same pixel's. The previous jitter would move the lookup by the difference of the two
	// jitters every frame, and the history would blur a little more each time.
	temporal.prev_view_proj = last_prev_view_proj_same_jitter;
	temporal.inv_view_proj = last_inv_view_proj; // GodotNext: nextgi_view_math
	temporal.camera_pos = last_camera_pos;
	temporal.prev_camera_pos = last_prev_camera_pos;
	temporal.probe_stride = 1;
	temporal.probe_extent = 16;
	temporal.history_cap = rr_probe_history_cap;
	temporal.velocity_enabled = last_velocity.is_valid();

	NextGIDenoise::DiffuseParams spatial;
	spatial.depth = last_depth;
	spatial.normal_roughness = last_normal_roughness;
	spatial.probe_normal = probe_normal_cur;
	spatial.history_length = history_length;
	spatial.probe_noise = probe_noise;
	spatial.probe_size = mean_size;
	spatial.screen_size = Size2i(last_screen_w, last_screen_h);
	spatial.probe_stride = 1;
	spatial.probe_extent = 16;
	spatial.inv_projection = last_inv_projection;

	if (!history_valid) {
		// First frame: there is nothing to reproject, and every probe has one frame.
		rd->texture_clear(history_length, Color(0, 0, 0, 0), 0, 1, 0, 1);
		rd->texture_clear(probe_noise, Color(0, 0, 0, 0), 0, 1, 0, 1);
	}
	const NextGIProbeSignal means = { probe_mean_image, probe_scratch, probe_history };
	const NextGIProbeSignal dipoles = { probe_dir_image, probe_dir_scratch, probe_dir_history };
	for (const NextGIProbeDenoiseStep &step : nextgi_probe_denoise_steps(means, dipoles, history_valid)) {
		switch (step.type) {
			case NextGIProbeDenoiseStep::TYPE_COPY: {
				rd->texture_copy(step.source, step.output, Vector3(0, 0, 0), Vector3(0, 0, 0), Vector3(probe_w, probe_h, 1), 0, 0, 0, 0);
			} break;
			case NextGIProbeDenoiseStep::TYPE_TEMPORAL: {
				const bool is_mean = step.source == probe_mean_image;
				temporal.probe_radiance = step.source;
				temporal.probe_radiance_out = step.output;
				temporal.probe_history = step.history;
				temporal.write_state = is_mean;
				temporal.debug_views = is_mean && (variance_view || history_view || rejected_view);
				if (temporal.debug_views) {
					temporal.debug_variance = debug_variance;
					temporal.debug_history = debug_history;
					temporal.debug_rejected = debug_rejected;
				}
				denoise->process_temporal(temporal);
			} break;
			case NextGIProbeDenoiseStep::TYPE_SPATIAL: {
				spatial.probe_radiance = step.source;
				spatial.probe_radiance_out = step.output;
				denoise->process_diffuse(spatial);
			} break;
		}
	}

	SWAP(probe_history, probe_scratch);
	SWAP(probe_dir_history, probe_dir_scratch);
	SWAP(history_length, history_length_prev);
	SWAP(probe_noise, probe_noise_prev);
	history_valid = true;
}

bool NextGIGather::_ensure_debug_textures() {
	if (debug_raw.is_valid() && debug_variance.is_valid() && debug_history.is_valid() && debug_rejected.is_valid()) {
		return true;
	}
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (rd == nullptr) {
		return false;
	}
	RD::TextureFormat tf_raw;
	tf_raw.width = MAX(probe_w * ray_stride, 1u);
	tf_raw.height = MAX(probe_h * ray_stride, 1u);
	tf_raw.format = RD::DATA_FORMAT_R16G16B16A16_SFLOAT;
	tf_raw.usage_bits = RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
	debug_raw = rd->texture_create(tf_raw, RD::TextureView());
	if (debug_raw.is_null()) {
		return false;
	}
	rd->texture_clear(debug_raw, Color(0, 0, 0, 1), 0, 1, 0, 1);

	RD::TextureFormat tf_probe;
	tf_probe.width = MAX(probe_w, 1u);
	tf_probe.height = MAX(probe_h, 1u);
	tf_probe.format = RD::DATA_FORMAT_R16G16B16A16_SFLOAT;
	tf_probe.usage_bits = RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
	RID *probe_textures[3] = { &debug_variance, &debug_history, &debug_rejected };
	for (RID *texture : probe_textures) {
		*texture = rd->texture_create(tf_probe, RD::TextureView());
		if (texture->is_null()) {
			return false;
		}
		rd->texture_clear(*texture, Color(0, 0, 0, 1), 0, 1, 0, 1);
	}
	return true;
}

RID NextGIGather::get_specular_debug_texture() const {
	return specular_debug;
}

RID NextGIGather::get_debug_texture(int p_view) const {
	switch (NextGI::DebugViewId(p_view)) {
		case NextGI::DEBUG_VIEW_DENOISE_RAW:
			return debug_raw;
		case NextGI::DEBUG_VIEW_DENOISE_VARIANCE:
			return debug_variance;
		case NextGI::DEBUG_VIEW_DENOISE_HISTORY:
			return debug_history;
		case NextGI::DEBUG_VIEW_DENOISE_REJECTED:
			return debug_rejected;
		default:
			return RID();
	}
}

void NextGIGather::_denoise_specular() {
	if (denoise == nullptr || !specular_raw.is_valid() || !specular_history.is_valid() || !specular_denoised.is_valid() || !specular_scratch.is_valid() || !specular_history_length.is_valid()) {
		return;
	}
	if (!last_depth.is_valid() || !last_normal_roughness.is_valid() || !last_reflection_output.is_valid() || last_screen_w == 0 || last_screen_h == 0) {
		return;
	}
	if (RENDER_TIMESTAMP_DETAIL_ENABLED()) {
		RSG::utilities->capture_timestamp(front_layer ? "NextGI Front Layer: Specular denoise" : "NextGI: Diffuse gather: Specular denoise");
	}
	const Size2i trace_size = last_trace_size; // GodotNext: nextgi_reflect_divisor (#274)
	const Size2i screen_size(last_screen_w, last_screen_h);
	RenderingDevice *rd = RenderingDevice::get_singleton();
	const RD::TextureFormat out_format = rd->texture_get_format(last_reflection_output);
	const bool skip_upsample = int32_t(out_format.width) == trace_size.width && int32_t(out_format.height) == trace_size.height;

	if (!rr_specular_filter_enabled || current_frame_rr_bypass) {
		// DLSS-RR bypass hook (#206): raw specular goes straight to the output and the active
		// history slot is cleared so re-enabling starts fresh (#314).
		const RID active_history = specular_ring.current_history(specular_history, specular_denoised);
		if (active_history.is_valid()) {
			rd->texture_clear(active_history, Color(0, 0, 0, 0), 0, 1, 0, 1);
			rd->texture_clear(specular_history_length, Color(0, 0, 0, 0), 0, 1, 0, 1);
		}
		if (skip_upsample) {
			rd->texture_copy(specular_raw, last_reflection_output, Vector3(0, 0, 0), Vector3(0, 0, 0), Vector3(trace_size.width, trace_size.height, 1), 0, 0, 0, 0);
		} else {
			NextGIDenoise::SpecularUpsampleParams upsample;
			upsample.raw = specular_raw;
			upsample.depth = last_depth;
			upsample.normal_roughness = last_normal_roughness;
			upsample.output = last_reflection_output;
			upsample.trace_size = trace_size;
			upsample.screen_size = screen_size;
			denoise->process_specular_upsample(upsample);
		}
		specular_final = specular_raw;
		return;
	}

	// GodotNext: specular_history_rotation (#314). Rotate history/temporal/scratch instead of copying.
	const NextGISpecularDenoiseRing::PassTargets targets = specular_ring.plan(specular_history, specular_denoised, specular_scratch);
	const NextGI::DebugViewId active_view = NextGI::get_singleton() != nullptr ? NextGI::get_singleton()->get_active_debug_view() : NextGI::DEBUG_VIEW_MAX;
	const bool specular_debug_views = active_view == NextGI::DEBUG_VIEW_SPECULAR_VARIANCE || active_view == NextGI::DEBUG_VIEW_SPECULAR_REJECTED;
	// GodotNext: specular_tile_classify (#314 Part B). Classify 8x8 tiles and dispatch temporal + a-trous
	// indirectly over traced/mixed tiles only (bypassed when specular variance/rejected debug views inspect
	// all pixels including rough dynamic boxes).
	const bool use_tile_list = !specular_debug_views;
	if (use_tile_list) {
		NextGIDenoise::SpecularClassifyParams classify;
		classify.raw = specular_raw;
		classify.depth = last_depth;
		classify.normal_roughness = last_normal_roughness;
		classify.temporal_output = targets.temporal_output;
		classify.scratch = specular_scratch;
		classify.history = targets.temporal_history;
		classify.final_output = last_reflection_output;
		classify.history_length = specular_history_length;
		classify.trace_size = trace_size;
		classify.max_trace_roughness = last_max_trace_roughness;
		classify.write_final = skip_upsample;
		denoise->process_specular_classify(classify);
	}

	NextGIDenoise::SpecularTemporalParams temporal;
	temporal.raw = specular_raw;
	temporal.history = targets.temporal_history;
	temporal.depth = last_depth;
	temporal.normal_roughness = last_normal_roughness;
	temporal.velocity = last_velocity.is_valid() ? last_velocity : dummy_color;
	temporal.hit_distance = last_specular_hit.is_valid() ? last_specular_hit : dummy_color;
	temporal.output = targets.temporal_output;
	temporal.history_length = specular_history_length;
	temporal.trace_size = trace_size;
	temporal.screen_size = screen_size;
	temporal.prev_view_proj = last_prev_view_proj;
	temporal.inv_view_proj = last_inv_view_proj;
	temporal.camera_pos = last_camera_pos;
	temporal.prev_camera_pos = last_prev_camera_pos;
	temporal.velocity_enabled = last_velocity.is_valid();
	temporal.use_tile_list = use_tile_list;
	temporal.debug_views = specular_debug_views;
	temporal.debug_variance = specular_debug_variance;
	temporal.debug_rejected = specular_debug_rejected;
	denoise->process_specular_temporal(temporal);

	const int steps[3] = { 1, 2, 4 };
	for (int i = 0; i < 3; i++) {
		NextGIDenoise::SpecularSpatialParams spatial;
		spatial.source = targets.spatial_source[i];
		spatial.depth = last_depth;
		spatial.normal_roughness = last_normal_roughness;
		// When trace_size matches RB_TEX_REFLECTION, write the final a-trous pass straight to
		// last_reflection_output and skip the redundant 3x3 upsample (#314 Part B).
		spatial.output = (i == 2 && skip_upsample) ? last_reflection_output : targets.spatial_output[i];
		spatial.trace_size = trace_size;
		spatial.screen_size = screen_size;
		spatial.step = steps[i];
		spatial.use_tile_list = use_tile_list;
		denoise->process_specular_spatial(spatial);
	}

	if (!skip_upsample) {
		NextGIDenoise::SpecularUpsampleParams upsample;
		upsample.raw = targets.upsample_source;
		upsample.depth = last_depth;
		upsample.normal_roughness = last_normal_roughness;
		upsample.output = last_reflection_output;
		upsample.trace_size = trace_size;
		upsample.screen_size = screen_size;
		denoise->process_specular_upsample(upsample);
		specular_final = targets.upsample_source;
	} else {
		specular_final = last_reflection_output;
	}
	specular_ring.advance();
}

RID NextGIGather::get_specular_filter_debug_texture(int p_view) const {
	switch (NextGI::DebugViewId(p_view)) {
		case NextGI::DEBUG_VIEW_SPECULAR_RAW:
			return specular_raw;
		case NextGI::DEBUG_VIEW_SPECULAR_VARIANCE:
			return specular_debug_variance;
		case NextGI::DEBUG_VIEW_SPECULAR_HISTORY:
			return specular_history_length;
		case NextGI::DEBUG_VIEW_SPECULAR_REJECTED:
			return specular_debug_rejected;
		case NextGI::DEBUG_VIEW_SPECULAR_DENOISED:
			return specular_final;
		default:
			return RID();
	}
}

void NextGIGather::integrate(RenderDataRD *p_render_data) {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	NextGI *next_gi = NextGI::get_singleton();
	if (rd == nullptr || !uniform_set.is_valid() || next_gi == nullptr) {
		return;
	}
	// GodotNext: ps_swrt_trace (#186). Readiness by the tier the gather was bound for.
	if (bound_swrt ? (swrt_shader == nullptr || !trace_set.is_valid()) : (shader == nullptr || next_gi->get_rt_scene() == nullptr || !next_gi->get_rt_scene()->is_tlas_traceable())) {
		return;
	}
	uint32_t width = last_screen_w;
	uint32_t height = last_screen_h;
	if (p_render_data != nullptr && p_render_data->render_buffers.is_valid() && p_render_data->render_buffers->has_texture(RB_SCOPE_GI, RB_TEX_AMBIENT)) {
		const RD::TextureFormat format = rd->texture_get_format(p_render_data->render_buffers->get_texture(RB_SCOPE_GI, RB_TEX_AMBIENT));
		width = format.width;
		height = format.height;
	}
	const uint32_t groups_x = MAX((width + 7u) / 8u, 1u);
	const uint32_t groups_y = MAX((height + 7u) / 8u, 1u);
	RENDER_TIMESTAMP_DETAIL("NextGI: Integration: Integrate");
	const RD::ComputeListID list = rd->compute_list_begin();
	rd->compute_list_bind_compute_pipeline(list, _pipeline(1));
	rd->compute_list_bind_uniform_set(list, uniform_set, 0);
	_bind_trace_set(list, false);
	rd->compute_list_dispatch(list, groups_x, groups_y, 1);
	rd->compute_list_end();
	_stabilize_ambient(p_render_data->render_buffers);
	_free_uniform_set();
}

void NextGIGather::_stabilize_ambient(Ref<RenderSceneBuffersRD> p_render_buffers) {
	if (!rr_stabilizer_enabled || current_frame_rr_bypass || denoise == nullptr || !ambient_scratch.is_valid() || !prev_ambient.is_valid() || !ambient_dist_cur.is_valid() || !ambient_dist_prev.is_valid() || !last_depth.is_valid() || !last_normal_roughness.is_valid() || p_render_buffers.is_null()) {
		if (current_frame_rr_bypass) {
			ambient_history_valid = false;
		}
		return;
	}
	if (!p_render_buffers->has_texture(RB_SCOPE_GI, RB_TEX_AMBIENT)) {
		return;
	}
	RID ambient = p_render_buffers->get_texture(RB_SCOPE_GI, RB_TEX_AMBIENT);
	const RD::TextureFormat format = RenderingDevice::get_singleton()->texture_get_format(ambient);
	ERR_FAIL_COND_MSG(ambient_size != Size2i(format.width, format.height), "NextGI: the integrated ambient does not have RB_TEX_AMBIENT's size.");

	NextGIDenoise::StabilizeParams params;
	params.current = ambient_scratch;
	params.previous = prev_ambient;
	params.output = ambient;
	params.depth = last_depth;
	params.normal_roughness = last_normal_roughness;
	params.velocity = last_velocity.is_valid() ? last_velocity : dummy_color;
	params.prev_dist = ambient_dist_prev;
	params.cur_dist = ambient_dist_cur;
	params.prev_view_proj = last_prev_view_proj;
	params.inv_view_proj = last_inv_view_proj;
	params.camera_pos = last_camera_pos;
	params.prev_camera_pos = last_prev_camera_pos;
	params.screen_size = Size2i(format.width, format.height);
	// The first frame has no previous output: write the current value through unchanged.
	params.stabilizer_enabled = ambient_history_valid;
	params.velocity_enabled = last_velocity.is_valid();
	RENDER_TIMESTAMP_DETAIL("NextGI: Integration: Stabilize");
	denoise->process_stabilize(params);

	SWAP(ambient_scratch, prev_ambient);
	SWAP(ambient_dist_cur, ambient_dist_prev);
	ambient_history_valid = true;
}

// GodotNext: nextgi_view_math
NextGIGather::ViewMatrices NextGIGather::view_matrices(const RenderSceneDataRD &p_scene_data) {
	ViewMatrices matrices;
	matrices.view_proj = NextGIView::view_projection(p_scene_data);
	matrices.inv_view_proj = matrices.view_proj.inverse();
	matrices.prev_view_proj = NextGIView::prev_view_projection(p_scene_data);
	matrices.prev_view_proj_same_jitter = NextGIView::prev_view_projection_same_jitter(p_scene_data);
	matrices.inv_projection = NextGIView::inv_projection(p_scene_data);
	matrices.view_to_world = p_scene_data.cam_transform.basis;
	return matrices;
}

// GodotNext: ps_swrt_trace (#186)
String NextGIGather::build_swrt_shader_source(int p_variant) {
	NextgiGatherSwrtShaderRD swrt;
	swrt.initialize(_nextgi_gather_variant_defines());
	const RID version = swrt.version_create(false);
	ERR_FAIL_COND_V(!version.is_valid(), String());
	const Vector<String> sources = swrt.version_build_variant_stage_sources(version, p_variant);
	swrt.version_free(version);
	if (sources.size() <= RenderingDevice::SHADER_STAGE_COMPUTE) {
		return String();
	}
	return sources[RenderingDevice::SHADER_STAGE_COMPUTE];
}

Vector<String> NextGIGather::get_shader_variant_defines() {
	return _nextgi_gather_variant_defines();
}

// GodotNext: nextgi_bake_swrt (#261). The software sibling has no hit-radiance reference (4),
// no far field (6), no GI hit lighting (7), and no World Cache (8, 9), whose sources need ray query;
// the shader baker's instance uses this too.
void NextGIGather::initialize_swrt_shader(ShaderRD &r_shader) {
	r_shader.initialize(_nextgi_gather_variant_defines());
	r_shader.set_variant_enabled(4, false);
	r_shader.set_variant_enabled(6, false);
	r_shader.set_variant_enabled(7, false);
	r_shader.set_variant_enabled(8, false);
	r_shader.set_variant_enabled(9, false);
}

String NextGIGather::build_shader_source(int p_variant) {
	NextgiGatherShaderRD shader;
	shader.initialize(_nextgi_gather_variant_defines());
	const RID version = shader.version_create(false);
	ERR_FAIL_COND_V(!version.is_valid(), String());
	const Vector<String> sources = shader.version_build_variant_stage_sources(version, p_variant);
	shader.version_free(version);
	if (sources.size() <= RenderingDevice::SHADER_STAGE_COMPUTE) {
		return String();
	}
	return sources[RenderingDevice::SHADER_STAGE_COMPUTE];
}

// GodotNext: timing_attribution (#310)
String NextGIGather::build_detail_shader_source(int p_variant) {
	NextgiGatherShaderRD shader;
	Vector<String> defines = _nextgi_gather_variant_defines();
	for (int i = 0; i < defines.size(); i++) {
		defines.write[i] = String("#define NEXTGI_DETAIL_COUNTERS\n") + defines[i];
	}
	shader.initialize(defines);
	const RID version = shader.version_create(false);
	ERR_FAIL_COND_V(!version.is_valid(), String());
	const Vector<String> sources = shader.version_build_variant_stage_sources(version, p_variant);
	shader.version_free(version);
	if (sources.size() <= RenderingDevice::SHADER_STAGE_COMPUTE) {
		return String();
	}
	return sources[RenderingDevice::SHADER_STAGE_COMPUTE];
}

uint32_t NextGIGather::get_last_wrc_vis_rays() const {
	MutexLock lock(nextgi_gather_counter_mutex);
	return last_wrc_vis_rays;
}

uint32_t NextGIGather::get_last_src_coarse_vis_rays() const {
	MutexLock lock(nextgi_gather_counter_mutex);
	return last_src_coarse_vis_rays;
}

void NextGIGather::fill_info(Dictionary &r_info) const {
	// GodotNext: nextgi_async_counters (#186). The readback callback writes the counters.
	MutexLock lock(nextgi_gather_counter_mutex);
	r_info["gather_mode"] = NextGI::is_reflections_only() ? "reflections_only" : "gi_and_reflections";
	// GodotNext: ps_swrt_trace (#186). The tier of the shader the last gather bound.
	r_info["gather_tier"] = bound_tier;
	r_info["gather_diffuse_dispatches"] = int64_t(diffuse_dispatches);
	r_info["src_gather_rays"] = int64_t(last_rays);
	r_info["src_gather_misses"] = int64_t(last_misses);
	r_info["src_gather_history_resets"] = int64_t(last_resets);
	r_info["src_gather_uncovered"] = int64_t(last_uncovered);
	r_info["src_gather_screen_width"] = int64_t(last_screen_w);
	r_info["src_gather_screen_height"] = int64_t(last_screen_h);
	r_info["src_gather_expected_rays"] = int64_t(nextgi_gather_probe_count_axis(last_screen_w)) * int64_t(nextgi_gather_probe_count_axis(last_screen_h)) * int64_t(ray_count);
	r_info["src_gather_miss_luminance"] = last_miss_luminance;
	r_info["src_coverage_hits"] = int64_t(last_coverage_hits);
	r_info["src_coverage_rays"] = int64_t(last_coverage_rays);
	r_info["wrc_gather_samples"] = int64_t(last_wrc_samples);
	r_info["wrc_sky_samples"] = int64_t(last_sky_samples);
	r_info["screen_trace_hits"] = int64_t(last_screen_hits);
	r_info["gather_hit_radiance_reference"] = hit_radiance_reference;
	r_info["clamped_energy_fraction"] = last_clamp_total > 0 ? double(last_clamp_removed) / double(last_clamp_total) : 0.0;
	r_info["clamped_energy_removed"] = int64_t(last_clamp_removed);
	r_info["clamped_energy_total"] = int64_t(last_clamp_total);
	r_info["reflection_rays"] = int64_t(last_reflection_traced);
	// GodotNext: nextgi_reflect_divisor (#274). The specular trace size the last gather bound.
	r_info["reflection_trace_width"] = int64_t(last_trace_size.width);
	r_info["reflection_trace_height"] = int64_t(last_trace_size.height);
	// The specular debug view's texture as allocated (0 before a debug view first needs it), which
	// must follow the trace size while a specular debug view is on.
	RenderingDevice *rd = RenderingDevice::get_singleton();
	const bool has_debug = rd != nullptr && specular_debug.is_valid();
	const RD::TextureFormat debug_format = has_debug ? rd->texture_get_format(specular_debug) : RD::TextureFormat();
	r_info["reflection_debug_width"] = has_debug ? int64_t(debug_format.width) : int64_t(0);
	r_info["reflection_debug_height"] = has_debug ? int64_t(debug_format.height) : int64_t(0);
	r_info["reflection_hits"] = int64_t(last_reflection_hits);
	r_info["reflection_misses"] = int64_t(last_reflection_misses);
	// GodotNext: ps_swrt_trace (#186). The software sibling's SDF counters; 0 on the hardware tier.
	r_info["gather_sdf_hits"] = int64_t(last_sdf_hits);
	r_info["gather_sdf_exhausted"] = int64_t(last_sdf_exhausted);
	r_info["gather_sdf_near"] = int64_t(last_sdf_near);
	r_info["gather_sdf_detail_hits"] = int64_t(last_sdf_detail_hits);
	r_info["gather_sdf_d6_resolved"] = int64_t(last_sdf_d6_resolved);
	r_info["gather_sdf_hit_cm_sum"] = int64_t(last_sdf_hit_cm_sum);
	// GodotNext: nextgi_card_normal (#251)
	r_info["src_feedback_rays"] = int64_t(last_feedback_rays);
	r_info["src_feedback_escapes"] = int64_t(last_feedback_escapes);
	r_info["reflect_sdf_hits"] = int64_t(last_reflect_sdf_hits);
	r_info["reflect_sdf_exhausted"] = int64_t(last_reflect_sdf_exhausted);
	r_info["reflect_sdf_near"] = int64_t(last_reflect_sdf_near);
	// GodotNext: timing_attribution (#310)
	r_info["wrc_vis_rays"] = int64_t(last_wrc_vis_rays);
	r_info["src_coarse_vis_rays"] = int64_t(last_src_coarse_vis_rays);
	// GodotNext: nextgi_overhead (#316 items 2, 3)
	r_info["gather_uniform_set_reuses"] = int64_t(uniform_set_reuse_count);
	r_info["src_feedback_buffer_allocs"] = int64_t(feedback_buffer_alloc_count);
}

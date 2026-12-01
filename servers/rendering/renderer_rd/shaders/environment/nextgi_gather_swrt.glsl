#[compute]

#version 460

#VERSION_DEFINES

#extension GL_KHR_shader_subgroup_basic : enable
#extension GL_KHR_shader_subgroup_arithmetic : enable

// GodotNext: ps_swrt_trace (#186). The software tier's sibling of nextgi_gather.glsl: the same
// gather, integrate, SRC feedback, coverage and reflect kernels (nextgi_gather_body_inc.glsl),
// with nextgi_trace() from the global-SDF trace (nextgi_sdf_hit_inc.glsl) instead of a ray query
// and the voxel-lighting hit shading. No ray query, so this ShaderRD compiles on every Forward+
// driver. Set 0 is the hardware gather's set 0 without the TLAS (0), the arena (9-13), the
// reference (23-25) and the far-field TLAS (39); set 1 holds the trace's resources (1-12, 21-26).

#define EXPLICIT_FP16
#define NEXTGI_TRACE_SDF
#define SWRT_SET 1
#define SWRT_EXTERNAL_VIEW_INPUTS

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

#include "../half_inc.glsl"

// The RD header builder pastes an include once, at its first occurrence, so the includes the
// SDF trace leaves to its includer come first.
#include "nextgi_gather_wrc_bindings_inc.glsl"

#define NEXTGI_WRC
#include "nextgi_hit_inc.glsl"

// The instance records, cards and lights, without the ray-query include.
#include "nextgi_records_inc.glsl"

// The WRC lookups, against the gather's WRC bindings (26-28).
#include "nextgi_wrc_sample_inc.glsl"

// The Hi-Z screen trace on the gather's Hi-Z and last-frame bindings (30, 31).
#include "nextgi_view_inc.glsl"
#define NEXTGI_SCREEN_HIZ_TEX hiz_tex
#define NEXTGI_SCREEN_LAST_FRAME_TEX last_frame_tex
#include "nextgi_screen_trace_inc.glsl"

// The global-SDF trace in set 1.
#include "nextgi_sdf_trace_inc.glsl"

// nextgi_trace() for the shared kernels.
#include "nextgi_sdf_hit_inc.glsl"

// The gather's set-0 resources (bindings 1-8, 14-20).
#include "nextgi_gather_resources_inc.glsl"

// D6 for detail (mesh-SDF) hits, which know their instance (#186 step 3): the lookup voxel
// lighting shades its stored hits with, in instance-local space, on the gather's SRC resources.
const uint PAGE_EVICTED_BIT = 0x80000000u;
const float CARD_DEPTH_TEXELS = 2.0;
#define NEXTGI_D6_CARDS cards
#define NEXTGI_D6_CARD_SETS card_sets
#define NEXTGI_D6_PAGE_RECTS page_rects
#define NEXTGI_D6_CARD_T NextGICard
#define NEXTGI_D6_CARD_SET_T NextGICardSet
#define NEXTGI_D6_MATERIAL_DEPTH material_depth_tex
#define NEXTGI_D6_RADIANCE radiance_tex
#define NEXTGI_D6_CARD_COUNT params.card_count
#define NEXTGI_D6_CARD_SET_COUNT params.card_set_count
#define NEXTGI_D6_PAGE_RECT_COUNT params.page_rect_count
#include "nextgi_src_d6_local_inc.glsl"

// The last trace was a gather ray (nextgi_sdf_trace_noted): its D6 resolves are counted beside
// gather_sdf_detail_hits, which counts gather rays only.
bool nextgi_sdf_gather_ray = false;
// GodotNext: nextgi_overhead (#316 item 5). Per-invocation SWRT counter deltas flushed once per subgroup.
uint nextgi_sdf_add_d6 = 0u;
uint nextgi_sdf_add_hits = 0u;
uint nextgi_sdf_add_exhausted = 0u;
uint nextgi_sdf_add_near = 0u;
uint nextgi_sdf_add_detail_hits = 0u;
uint nextgi_sdf_add_hit_cm = 0u;

#ifndef NEXTGI_SUBGROUP_ATOMIC_ADD
#define NEXTGI_SUBGROUP_ATOMIC_ADD(p_dst, p_val) \
	{ \
		uint _nextgi_sg_sum = subgroupAdd(p_val); \
		if (_nextgi_sg_sum > 0u && subgroupElect()) { \
			atomicAdd(p_dst, _nextgi_sg_sum); \
		} \
	}
#endif

void nextgi_sdf_note_d6() {
	if (nextgi_sdf_gather_ray) {
		nextgi_sdf_add_d6 += 1u;
	}
}

// The SWRT-only counters, after a gather or reflection trace: SDF hits, the step-limit
// (exhausted) and near-origin ones among them, detail hits and the hit distance (cm).
void nextgi_sdf_note_gather(bool p_reflect) {
	if ((nextgi_sdf_last.flags & SWRT_HIT_SURFACE) == 0u) {
		return;
	}
	bool exhausted = (nextgi_sdf_last.flags & SWRT_HIT_EXHAUSTED) != 0u;
	bool near = nextgi_sdf_last_near();
	nextgi_sdf_add_hits += 1u;
	if (exhausted) {
		nextgi_sdf_add_exhausted += 1u;
	}
	if (near) {
		nextgi_sdf_add_near += 1u;
	}
	if (p_reflect) {
		return;
	}
	if ((nextgi_sdf_last.flags & SWRT_HIT_DETAIL) != 0u && nextgi_sdf_last.instance != SWRT_NO_INSTANCE) {
		nextgi_sdf_add_detail_hits += 1u;
	}
	nextgi_sdf_add_hit_cm += uint(min(nextgi_sdf_resume + nextgi_sdf_last.t, 100.0) * 100.0);
}

void nextgi_sdf_flush_counters(bool p_reflect) {
	if (p_reflect) {
		NEXTGI_SUBGROUP_ATOMIC_ADD(reflect_counters.sdf_hits, nextgi_sdf_add_hits);
		NEXTGI_SUBGROUP_ATOMIC_ADD(reflect_counters.sdf_exhausted, nextgi_sdf_add_exhausted);
		NEXTGI_SUBGROUP_ATOMIC_ADD(reflect_counters.sdf_near, nextgi_sdf_add_near);
		return;
	}
	NEXTGI_SUBGROUP_ATOMIC_ADD(counters.sdf_d6_resolved, nextgi_sdf_add_d6);
	NEXTGI_SUBGROUP_ATOMIC_ADD(counters.sdf_hits, nextgi_sdf_add_hits);
	NEXTGI_SUBGROUP_ATOMIC_ADD(counters.sdf_exhausted, nextgi_sdf_add_exhausted);
	NEXTGI_SUBGROUP_ATOMIC_ADD(counters.sdf_near, nextgi_sdf_add_near);
	NEXTGI_SUBGROUP_ATOMIC_ADD(counters.sdf_detail_hits, nextgi_sdf_add_detail_hits);
	NEXTGI_SUBGROUP_ATOMIC_ADD(counters.sdf_hit_cm_sum, nextgi_sdf_add_hit_cm);
}

// A gather or reflection ray: the detail froxel of its surface, the trace and its counters.
// p_resume is how far p_origin sits past the surface the ray left (the screen march's resume
// distance, #186 step 4; 0 for a ray that starts there). It holds only for this trace.
bool nextgi_sdf_trace_noted(vec3 p_origin, vec3 p_direction, float p_tmax, vec3 p_surface, bool p_reflect, float p_resume, out NextGIHit r_hit) {
	nextgi_sdf_surface = p_surface;
	nextgi_sdf_detail_ray = true;
	nextgi_sdf_resume = p_resume;
	bool hit = nextgi_trace(p_origin, p_direction, p_tmax, r_hit);
	nextgi_sdf_detail_ray = false;
	nextgi_sdf_gather_ray = !p_reflect;
	nextgi_sdf_note_gather(p_reflect);
	nextgi_sdf_resume = 0.0;
	return hit;
}

// The coverage counter (debug/coverage_counter): voxel lighting resolves the last hit.
bool nextgi_sdf_covered() {
	if (!(SWRT_P.flags.x > 0.5) || (nextgi_sdf_last.flags & SWRT_HIT_SURFACE) == 0u) {
		return false;
	}
	NextGIVoxelClipmap clipmap;
	clipmap.origin_size[0] = SWRT_P.clipmap[0];
	clipmap.origin_size[1] = SWRT_P.clipmap[1];
	clipmap.origin_size[2] = SWRT_P.clipmap[2];
	clipmap.origin_size[3] = SWRT_P.clipmap[3];
	float weight;
	nextgi_voxel_lighting_lookup(nextgi_sdf_origin + nextgi_sdf_direction * nextgi_sdf_last.t, nextgi_sdf_last.normal, vec3(0.0), clipmap, weight);
	return weight >= NEXTGI_VOXEL_WEIGHT_FALLBACK;
}

// The shared kernels.
#include "nextgi_gather_body_inc.glsl"

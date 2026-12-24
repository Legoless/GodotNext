#[compute]

#version 460

#extension GL_EXT_ray_query : require

#VERSION_DEFINES

#if defined(NEXTGI_USE_ARENA_TABLE) && !defined(MODE_SH) && !defined(MODE_TRANSLUCENCY_VOLUME) && !defined(MODE_TRANSLUCENCY_MARK) && !defined(MODE_TRANSLUCENCY_PROJECT) && !defined(MODE_HIT_RESOLVE)
#extension GL_EXT_nonuniform_qualifier : require
#define NEXTGI_ARENA_TABLE
#endif

// World Radiance Cache update (#44, D15). 8x8, one probe per workgroup, one opaque proceed per ray.

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform accelerationStructureEXT nextgi_tlas;
#define NEXTGI_TLAS nextgi_tlas
#include "nextgi_rt_inc.glsl"

// GodotNext: nextgi_world_cache (#294). Sparse world-space lighting cache replacing SRC on HWRT.
#ifdef MODE_WORLD_CACHE
#include "nextgi_world_cache_common_inc.glsl"

layout(set = 0, binding = 36, std430) restrict readonly buffer WRCWCKeys {
	uint data[];
}
wc_keys;

layout(set = 0, binding = 37, std430) restrict readonly buffer WRCWCRadiance {
	vec4 data[];
}
wc_radiance;

bool nextgi_wrc_wc_lookup(vec3 p_world, vec3 p_normal, vec3 p_camera_pos, out vec3 r_radiance) {
	r_radiance = vec3(0.0);
	float dist = length(p_world - p_camera_pos);
	uint base_level = nextgi_wc_level_for_distance(dist);
	uint face = nextgi_wc_normal_face(p_normal);
	for (uint l = 0u; l < 2u; l++) {
		uint level = base_level + l;
		if (level >= NEXTGI_WC_LEVELS) {
			break;
		}
		ivec3 cell = nextgi_wc_quantize(p_world, level);
		uint key = nextgi_wc_make_key(cell, level, face);
		uint base_slot = nextgi_wc_hash_bucket(cell, level, face) * NEXTGI_WC_SLOTS_PER_BUCKET;
		for (uint w = 0u; w < NEXTGI_WC_SLOTS_PER_BUCKET; w++) {
			if (wc_keys.data[base_slot + w] == key) {
				vec4 rad = wc_radiance.data[base_slot + w];
				if (rad.a > 0.0) {
					r_radiance = rad.rgb;
					return true;
				}
				return false;
			}
		}
	}
	return false;
}
#endif

// Probe hits without SRC radiance go to the hit-lighting pass: the trace queues one record per texel, and
// MODE_HIT_RESOLVE blends the lit result into the cache. Bindings as in nextgi_gather.glsl's MODE_HIT_LIGHTING_GI.
#ifdef MODE_HIT_LIGHTING_GI
#include "nextgi_hit_lighting_common_inc.glsl"

struct NextGIHitSurfaceGI {
	uint attribute_chunk;
	uint attribute_offset;
	uint material_id;
	uint flags;
};

struct NextGIHitMaterialGI {
	uint params_slot;
	uint texture_base;
	uint texture_count;
	uint shader_slot;
};

layout(set = 0, binding = 39, std430) restrict readonly buffer WRCHitSurfaces {
	NextGIHitSurfaceGI data[];
}
wrc_hit_surfaces;

layout(set = 0, binding = 40, std430) restrict readonly buffer WRCHitMaterials {
	NextGIHitMaterialGI data[];
}
wrc_hit_materials;

layout(set = 0, binding = 41, std430) restrict buffer WRCHitRecordsOut {
	NextGIHitLightRecord data[];
}
wrc_hit_records_out;

layout(set = 0, binding = 42, std430) restrict buffer WRCHitLightCounters {
	NextGIHitLightCounters data;
}
wrc_hl_counters;

layout(push_constant, std430) uniform WRCHitPush {
	uint record_count; // Instances with hit records; not params.dispatch.w, which counts every instance record.
	uint material_count;
	uint max_probes; // Worklist slots that may queue hits.
	uint pad;
}
hit_push;
#endif

#ifdef MODE_HIT_RESOLVE
layout(rgba16f, set = 0, binding = 43) uniform image2D hit_scratch_image;
#endif

// GodotNext: ps_swrt_trace (#186). The kernels live in nextgi_wrc_update_inc.glsl;
// nextgi_wrc_update_swrt.glsl is the software tier's sibling of this file.
#include "nextgi_wrc_update_inc.glsl"

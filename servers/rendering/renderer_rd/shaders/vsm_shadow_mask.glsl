/**************************************************************************/
/*  vsm_shadow_mask.glsl                                                  */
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

#[compute]

#version 450

#VERSION_DEFINES

// GodotNext: vsm_projection (#319, plan §21.3 contract S6).
// Tile-classified compute shadow-mask pass for Virtual Shadow Maps:
// - Runs after the depth+normal prepass and VSM rasterization, before the opaque pass and NextGeo Stage B.
// - Classifies each 16x16 screen tile per VSM-sampled light into:
//     0: sky, 1: out_of_range, 2: facing_away, 3: fully_lit, 4: fully_shadowed, 5: penumbra.
// - Skips SMRT completely on sky, out_of_range, and facing_away (N.L <= 0) tiles.
// - Traces 2 stratified probe rays first; traces full preset ray count only on penumbra tiles.
// - Writes full-screen R8 masks for directional lights (dir_shadow_mask_out) and 16x16 tile-sparse
//   R8 atlas masks for local lights (local_shadow_atlas_out + mask_tile_lookup, encoding
//   0 = lit, 1 = shadowed, tile_id + 2 = atlas tile, 0xFFFFFFFE = overflow -> inline fallback).

layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;

#include "vsm_mark_inc.glsl"

#define VSM_MASK_TYPE_DIRECTIONAL 0u
#define VSM_MASK_TYPE_OMNI 1u
#define VSM_MASK_TYPE_SPOT 2u
#define VSM_MASK_TYPE_AREA 3u

#define VSM_MASK_TILE_LIT 0u
#define VSM_MASK_TILE_SHADOWED 1u
#define VSM_MASK_TILE_OFFSET 2u
#define VSM_MASK_TILE_FALLBACK 0xFFFFFFFEu

#define VSM_MASK_CLASS_SKY 0u
#define VSM_MASK_CLASS_OUT_OF_RANGE 1u
#define VSM_MASK_CLASS_FACING_AWAY 2u
#define VSM_MASK_CLASS_FULLY_LIT 3u
#define VSM_MASK_CLASS_FULLY_SHADOWED 4u
#define VSM_MASK_CLASS_PENUMBRA 5u
// Guard against 8-bit encode24 normal quantization skew (<= sqrt(3)/255 ≈ 0.0068) on grazing receivers.
#define VSM_MASK_NORMAL_QUANT_EPS 0.01

struct VSMProjectionParams {
	vec4 footprint; // x, y: pixel footprint = view_depth * x + y.
	ivec4 bias; // x: directional LOD bias, y: local LOD bias.
	uvec4 counts; // x: table_maps, y: rays_local, z: rays_directional, w: steps.
	uvec4 misc; // x: prefiltered_distant.
};

struct VSMMaskViewParams {
	vec4 inv_projection[4]; // NextGIView::inv_projection(*scene_data) rows 0..3.
	vec4 cam_to_world[3]; // cam_transform rows 0..2 (view -> world).
	uvec4 screen; // x: width, y: height, z: has_normal_roughness, w: local_tile_budget.
	uvec4 counts; // x: work_count, y: light_count, z: groups per dispatch row (X), w: unused.
	vec4 frame_info; // x: taa_frame_count, yzw: unused.
};

struct VSMMaskLight {
	uvec4 meta; // x: type, y: vsm_map_base, z: vsm_flags, w: dir_layer or local tile_base.
	vec4 pos_range; // xyz: world position (local); w: range (local) or max_distance (dir).
	vec4 dir_size; // xyz: world dir (dir: toward light; spot/area: shine dir); w: tan_half_angle (dir) or radius (omni/spot).
	vec4 area_a; // xyz: world area_width (area); w: spot cos_outer (spot) or df_shadow_start (dir).
	vec4 area_b; // xyz: world area_height (area); w: unused.
	uvec4 tile_rect; // x: min_tx, y: min_ty, z: width, w: height.
};

layout(set = 0, binding = 0) uniform sampler vsm_sampler_nearest_clamp;
layout(set = 0, binding = 1) uniform texture2D vsm_depth_tex;
layout(set = 0, binding = 2) uniform texture2D vsm_normal_roughness_tex;
layout(set = 0, binding = 3) uniform utexture2DArray vsm_pool_tex;
layout(set = 0, binding = 4, std430) restrict readonly buffer VSMPageTable {
	uint entries[];
}
vsm_page_table;
layout(set = 0, binding = 5, std430) restrict readonly buffer VSMMaps {
	VSMMapData data[];
}
vsm_maps;
layout(set = 0, binding = 6, std430) restrict readonly buffer VSMMapState {
	uint data[];
}
vsm_map_state;
layout(set = 0, binding = 7, std430) restrict readonly buffer VSMProjection {
	VSMProjectionParams data;
}
vsm_projection;
layout(set = 0, binding = 8) uniform texture2D vsm_blue_noise;
layout(set = 0, binding = 9, std430) restrict readonly buffer VSMCoarseMiss {
	uint data[];
}
vsm_coarse_miss;
layout(set = 0, binding = 10, std430) restrict readonly buffer VSMDynamicMask {
	uint grid_width;
	uint words[];
}
vsm_dynamic_mask;
layout(set = 0, binding = 11, std430) restrict readonly buffer VSMMaskView {
	VSMMaskViewParams data;
}
mask_view;
layout(set = 0, binding = 12, std430) restrict readonly buffer VSMMaskLights {
	VSMMaskLight data[];
}
mask_lights;
layout(set = 0, binding = 13, std430) restrict readonly buffer VSMMaskWork {
	uvec2 data[];
}
mask_work;
layout(set = 0, binding = 14, std430) restrict buffer VSMMaskTileLookup {
	uint data[];
}
mask_tile_lookup;
// [0..5]: tile classes, [6]: allocated local atlas tiles, [7]: rays traced, [8]: overflow tiles, [9]: pad.
layout(set = 0, binding = 15, std430) restrict buffer VSMMaskStats {
	uint data[];
}
mask_stats;
layout(r8, set = 0, binding = 16) uniform restrict writeonly image2DArray dir_shadow_mask_out;
layout(r8, set = 0, binding = 17) uniform restrict writeonly image2D local_shadow_atlas_out;

#define VSM_NO_COARSE_MISS_ATOMICS
#define VSM_COARSE_NEAREST_SAMPLER vsm_sampler_nearest_clamp
#define SAMPLER_NEAREST_CLAMP vsm_sampler_nearest_clamp

bool sc_use_vsm_coarse() {
	return false;
}

#include "vsm_page_table_inc.glsl"
#include "vsm_raster_inc.glsl"
#include "vsm_coarse_inc.glsl"
#include "vsm_smrt_inc.glsl"

vec3 mask_reconstruct_view(uvec2 p_pixel, float p_depth) {
	vec2 size = max(vec2(mask_view.data.screen.xy), vec2(1.0));
	vec2 ndc = (vec2(p_pixel) + vec2(0.5)) / size * 2.0 - 1.0;
	vec3 clip = vec3(ndc, p_depth);
	float w = vsm_row(mask_view.data.inv_projection[3], clip);
	return vec3(
				   vsm_row(mask_view.data.inv_projection[0], clip),
				   vsm_row(mask_view.data.inv_projection[1], clip),
				   vsm_row(mask_view.data.inv_projection[2], clip)) /
			w;
}

vec3 mask_view_to_world(vec3 p_view) {
	return vec3(
			vsm_row(mask_view.data.cam_to_world[0], p_view),
			vsm_row(mask_view.data.cam_to_world[1], p_view),
			vsm_row(mask_view.data.cam_to_world[2], p_view));
}

vec3 mask_view_normal_to_world(vec3 p_view_n) {
	vec3 wn = vec3(
			dot(mask_view.data.cam_to_world[0].xyz, p_view_n),
			dot(mask_view.data.cam_to_world[1].xyz, p_view_n),
			dot(mask_view.data.cam_to_world[2].xyz, p_view_n));
	return dot(wn, wn) > 1.0e-12 ? normalize(wn) : vec3(0.0, 1.0, 0.0);
}

vec3 mask_shading_normal(uvec2 p_pixel) {
	if (mask_view.data.screen.z != 0u) {
		vec3 encoded = texelFetch(sampler2D(vsm_normal_roughness_tex, vsm_sampler_nearest_clamp), ivec2(p_pixel), 0).xyz;
		if (dot(encoded, encoded) > 1.0e-6) {
			vec3 vn = encoded * 2.0 - 1.0;
			if (dot(vn, vn) > 1.0e-12) {
				return mask_view_normal_to_world(normalize(vn));
			}
		}
	}
	return vec3(0.0);
}

// Reconstruct the flat triangle geometric plane normal from the depth buffer using min-depth-delta
// 4-neighbor pairs so shadow biasing and receiver-plane slopes track the actual VSM rasterized
// triangle plane rather than smooth/normal-mapped shading normals. Falls back to shading normal on
// thin silhouette pixels where both sides cross depth discontinuities.
vec3 mask_geometric_normal(uvec2 p_pixel, float p_depth, vec3 p_view_pos, vec3 p_shading_normal) {
	uvec2 size = mask_view.data.screen.xy;
	bool has_l = p_pixel.x > 0u;
	bool has_r = p_pixel.x + 1u < size.x;
	bool has_u = p_pixel.y > 0u;
	bool has_d = p_pixel.y + 1u < size.y;

	float dl = has_l ? texelFetch(sampler2D(vsm_depth_tex, vsm_sampler_nearest_clamp), ivec2(p_pixel) + ivec2(-1, 0), 0).r : 0.0;
	float dr = has_r ? texelFetch(sampler2D(vsm_depth_tex, vsm_sampler_nearest_clamp), ivec2(p_pixel) + ivec2(1, 0), 0).r : 0.0;
	float du = has_u ? texelFetch(sampler2D(vsm_depth_tex, vsm_sampler_nearest_clamp), ivec2(p_pixel) + ivec2(0, -1), 0).r : 0.0;
	float dd = has_d ? texelFetch(sampler2D(vsm_depth_tex, vsm_sampler_nearest_clamp), ivec2(p_pixel) + ivec2(0, 1), 0).r : 0.0;

	has_l = has_l && dl > 0.0;
	has_r = has_r && dr > 0.0;
	has_u = has_u && du > 0.0;
	has_d = has_d && dd > 0.0;

	if ((has_l || has_r) && (has_u || has_d)) {
		bool pick_r = has_r && (!has_l || abs(dr - p_depth) < abs(p_depth - dl));
		bool pick_d = has_d && (!has_u || abs(dd - p_depth) < abs(p_depth - du));
		vec3 vx = mask_reconstruct_view(pick_r ? (p_pixel + uvec2(1u, 0u)) : (p_pixel - uvec2(1u, 0u)), pick_r ? dr : dl);
		vec3 vy = mask_reconstruct_view(pick_d ? (p_pixel + uvec2(0u, 1u)) : (p_pixel - uvec2(0u, 1u)), pick_d ? dd : du);
		vec3 dx = pick_r ? (vx - p_view_pos) : (p_view_pos - vx);
		vec3 dy = pick_d ? (vy - p_view_pos) : (p_view_pos - vy);
		float view_z = max(-p_view_pos.z, 0.01);
		float max_dz_x = max(length(dx.xy) * 16.0, view_z * 0.02);
		float max_dz_y = max(length(dy.xy) * 16.0, view_z * 0.02);
		if (abs(dx.z) <= max_dz_x && abs(dy.z) <= max_dz_y) {
			vec3 vn = cross(dx, dy);
			float len2 = dot(vn, vn);
			if (len2 > 1.0e-12) {
				vn *= inversesqrt(len2);
				if (dot(vn, -p_view_pos) < 0.0) {
					vn = -vn;
				}
				vec3 wn = mask_view_normal_to_world(vn);
				if (dot(p_shading_normal, p_shading_normal) <= 1.0e-6 || dot(wn, p_shading_normal) > 0.05) {
					return wn;
				}
			}
		}
	}
	if (dot(p_shading_normal, p_shading_normal) > 1.0e-6) {
		return p_shading_normal;
	}
	return mask_view_normal_to_world(vec3(0.0, 0.0, 1.0));
}

shared uint s_flags; // bit0: non_sky, bit1: in_range, bit2: facing, bit3: any_lit, bit4: any_shadowed.
shared uint s_atlas_tile;
shared uint s_tile_rays;

void main() {
	// One group per work item, dispatched as an X x Y grid (D3D12 takes at most 65,535 groups per dimension).
	uint work_idx = gl_WorkGroupID.y * mask_view.data.counts.z + gl_WorkGroupID.x;
	if (work_idx >= mask_view.data.counts.x) {
		return;
	}
	uvec2 work_item = mask_work.data[work_idx];
	uint light_idx = work_item.x;
	uvec2 tile_xy = uvec2(work_item.y & 0xFFFFu, work_item.y >> 16u);
	VSMMaskLight light = mask_lights.data[light_idx];
	uint light_type = light.meta.x;
	bool is_dir = (light_type == VSM_MASK_TYPE_DIRECTIONAL);
	uint local_idx = gl_LocalInvocationID.y * 16u + gl_LocalInvocationID.x;

	if (local_idx == 0u) {
		s_flags = 0u;
		s_atlas_tile = 0xFFFFFFFFu;
		s_tile_rays = 0u;
	}
	barrier();

	uvec2 px = tile_xy * 16u + gl_LocalInvocationID.xy;
	bool in_bounds = px.x < mask_view.data.screen.x && px.y < mask_view.data.screen.y;
	bool is_sky = true;
	bool in_range = false;
	bool facing = false;
	vec3 world_pos = vec3(0.0);
	vec3 world_normal = vec3(0.0, 1.0, 0.0);
	float view_depth = 0.0;

	if (in_bounds) {
		float depth = texelFetch(sampler2D(vsm_depth_tex, vsm_sampler_nearest_clamp), ivec2(px), 0).r;
		if (depth > 0.0) {
			is_sky = false;
			vec3 view_pos = mask_reconstruct_view(px, depth);
			view_depth = -view_pos.z;
			world_pos = mask_view_to_world(view_pos);

			if (is_dir) {
				float df_start = light.area_a.w;
				in_range = (df_start <= 0.0 || view_depth <= df_start * 1.02 + 1.0);
			} else {
				vec3 to_light = light.pos_range.xyz - world_pos;
				float dist = length(to_light);
				float range = light.pos_range.w;
				if (light_type == VSM_MASK_TYPE_AREA) {
					float diag = 0.5 * (length(light.area_a.xyz) + length(light.area_b.xyz));
					in_range = dist < range + diag;
				} else if (light_type == VSM_MASK_TYPE_SPOT) {
					in_range = dist < range && (dist <= 1.0e-4 || dot(-to_light / dist, light.dir_size.xyz) >= light.area_a.w - 0.02);
				} else {
					in_range = dist < range;
				}
			}

			if (in_range) {
				vec3 shading_normal = mask_shading_normal(px);
				world_normal = mask_geometric_normal(px, depth, view_pos, shading_normal);
				vec3 facing_normal = dot(shading_normal, shading_normal) > 1.0e-6 ? shading_normal : world_normal;
				if (is_dir) {
					facing = dot(facing_normal, light.dir_size.xyz) + vsm_dir_horizon_offset(light.dir_size.w) + VSM_MASK_NORMAL_QUANT_EPS > 0.0;
				} else if (light_type == VSM_MASK_TYPE_AREA) {
					vec3 to_light = light.pos_range.xyz - world_pos;
					float dist = length(to_light);
					float f = dot(facing_normal, to_light) + 0.5 * (abs(dot(facing_normal, light.area_a.xyz)) + abs(dot(facing_normal, light.area_b.xyz))) + dist * VSM_MASK_NORMAL_QUANT_EPS;
					facing = f > 0.0;
				} else {
					vec3 to_light = light.pos_range.xyz - world_pos;
					float dist = length(to_light);
					float ndl = dist > 1.0e-6 ? dot(facing_normal, to_light / dist) : 1.0;
					facing = ndl + vsm_local_horizon_offset(light.dir_size.w, dist) + VSM_MASK_NORMAL_QUANT_EPS > 0.0;
				}
			}
		}
	}

	uint my_bits = (!is_sky ? 1u : 0u) | (in_range ? 2u : 0u) | (facing ? 4u : 0u);
	if (my_bits != 0u) {
		atomicOr(s_flags, my_bits);
	}
	barrier();

	uint lookup_idx = 0u;
	if (!is_dir) {
		uvec2 rel = tile_xy - light.tile_rect.xy;
		lookup_idx = light.meta.w + 2u + rel.y * light.tile_rect.z + rel.x;
	}

	// Fast exit: no active facing pixel in this 16x16 tile -> 0 VSM lookups, 0 rays.
	if ((s_flags & 4u) == 0u) {
		uint tile_class = VSM_MASK_CLASS_SKY;
		uint lookup_val = VSM_MASK_TILE_LIT;
		float dir_val = 1.0;
		if ((s_flags & 2u) != 0u) {
			tile_class = VSM_MASK_CLASS_FACING_AWAY;
			lookup_val = VSM_MASK_TILE_SHADOWED;
			dir_val = 0.0;
		} else if ((s_flags & 1u) != 0u) {
			tile_class = VSM_MASK_CLASS_OUT_OF_RANGE;
			lookup_val = VSM_MASK_TILE_LIT;
			dir_val = 1.0;
		}
		if (local_idx == 0u) {
			atomicAdd(mask_stats.data[tile_class], 1u);
			if (!is_dir) {
				mask_tile_lookup.data[lookup_idx] = lookup_val;
			}
		}
		if (is_dir && in_bounds) {
			imageStore(dir_shadow_mask_out, ivec3(ivec2(px), int(light.meta.w)), vec4(dir_val, 0.0, 0.0, 0.0));
		}
		return;
	}

	// Stage 1: prepare SMRT and trace up to 2 stratified probe rays per active pixel.
	vec2 noise = in_bounds ? vsm_blue_noise_sample(px, mask_view.data.frame_info.x) : vec2(0.0);
	VSMDirSMRTState dir_state;
	VSMLocalSMRTState local_state;
	bool active_px = !is_sky && in_range && facing;
	bool needs_refine = false;
	uint probe_lit = 0u;
	uint local_rays = 0u;
	float pixel_shadow = (!is_sky && in_range && !facing) ? 0.0 : 1.0;

	if (active_px) {
		float immediate = 1.0;
		if (is_dir) {
			if (!vsm_smrt_dir_prepare(light.meta.y, light.meta.z, world_pos, world_normal, light.dir_size.w, view_depth, noise, false, dir_state, immediate)) {
				pixel_shadow = immediate;
			} else if (dir_state.rays <= 2u) {
				for (uint r = 0u; r < dir_state.rays; r++) {
					probe_lit += vsm_smrt_dir_trace_ray(dir_state, r, noise) ? 1u : 0u;
				}
				local_rays = dir_state.rays;
				pixel_shadow = float(probe_lit) / float(dir_state.rays);
			} else {
				bool p0 = vsm_smrt_dir_trace_ray(dir_state, 0u, noise);
				bool p1 = vsm_smrt_dir_trace_ray(dir_state, dir_state.rays - 1u, noise);
				probe_lit = (p0 ? 1u : 0u) + (p1 ? 1u : 0u);
				local_rays = 2u;
				needs_refine = true;
				pixel_shadow = float(probe_lit) * 0.5;
			}
		} else {
			vec3 area_a = (light_type == VSM_MASK_TYPE_AREA) ? light.area_a.xyz : vec3(0.0);
			vec3 area_b = (light_type == VSM_MASK_TYPE_AREA) ? light.area_b.xyz : vec3(0.0);
			float radius = (light_type == VSM_MASK_TYPE_AREA) ? 0.0 : light.dir_size.w;
			if (!vsm_smrt_local_prepare(light.meta.y, light.meta.z, world_pos, world_normal, light.pos_range.xyz, radius, area_a, area_b, view_depth, false, local_state, immediate)) {
				pixel_shadow = immediate;
			} else if (local_state.rays <= 2u) {
				for (uint r = 0u; r < local_state.rays; r++) {
					probe_lit += vsm_smrt_local_trace_ray(local_state, r, noise) ? 1u : 0u;
				}
				local_rays = local_state.rays;
				pixel_shadow = float(probe_lit) / float(local_state.rays);
			} else {
				bool p0 = vsm_smrt_local_trace_ray(local_state, 0u, noise);
				bool p1 = vsm_smrt_local_trace_ray(local_state, local_state.rays - 1u, noise);
				probe_lit = (p0 ? 1u : 0u) + (p1 ? 1u : 0u);
				local_rays = 2u;
				needs_refine = true;
				pixel_shadow = float(probe_lit) * 0.5;
			}
		}
		uint vote = (pixel_shadow > 0.002 ? 8u : 0u) | (pixel_shadow < 0.998 ? 16u : 0u);
		if (vote != 0u) {
			atomicOr(s_flags, vote);
		}
	}
	barrier();

	bool any_lit = (s_flags & 8u) != 0u;
	bool any_shadowed = (s_flags & 16u) != 0u;
	bool is_penumbra = any_lit && any_shadowed;

	if (!is_penumbra) {
		uint tile_class = any_shadowed ? VSM_MASK_CLASS_FULLY_SHADOWED : VSM_MASK_CLASS_FULLY_LIT;
		uint lookup_val = any_shadowed ? VSM_MASK_TILE_SHADOWED : VSM_MASK_TILE_LIT;
		if (local_rays > 0u) {
			atomicAdd(s_tile_rays, local_rays);
		}
		barrier();
		if (local_idx == 0u) {
			atomicAdd(mask_stats.data[tile_class], 1u);
			if (s_tile_rays > 0u) {
				atomicAdd(mask_stats.data[7], s_tile_rays);
			}
			if (!is_dir) {
				mask_tile_lookup.data[lookup_idx] = lookup_val;
			}
		}
		if (is_dir && in_bounds) {
			imageStore(dir_shadow_mask_out, ivec3(ivec2(px), int(light.meta.w)), vec4(pixel_shadow, 0.0, 0.0, 0.0));
		}
		return;
	}

	// Stage 2: penumbra tile -> allocate local atlas tile (if local) and trace remaining preset rays.
	if (local_idx == 0u) {
		atomicAdd(mask_stats.data[VSM_MASK_CLASS_PENUMBRA], 1u);
		if (!is_dir) {
			uint tid = atomicAdd(mask_stats.data[6], 1u);
			if (tid < mask_view.data.screen.w) {
				s_atlas_tile = tid;
				mask_tile_lookup.data[lookup_idx] = tid + VSM_MASK_TILE_OFFSET;
			} else {
				s_atlas_tile = 0xFFFFFFFFu;
				mask_tile_lookup.data[lookup_idx] = VSM_MASK_TILE_FALLBACK;
				atomicAdd(mask_stats.data[8], 1u);
			}
		}
	}
	barrier();

	if (!is_dir && s_atlas_tile == 0xFFFFFFFFu) {
		if (local_rays > 0u) {
			atomicAdd(s_tile_rays, local_rays);
		}
		barrier();
		if (local_idx == 0u && s_tile_rays > 0u) {
			atomicAdd(mask_stats.data[7], s_tile_rays);
		}
		return;
	}

	if (needs_refine) {
		if (is_dir) {
			for (uint r = 1u; r + 1u < dir_state.rays; r++) {
				probe_lit += vsm_smrt_dir_trace_ray(dir_state, r, noise) ? 1u : 0u;
			}
			local_rays = dir_state.rays;
			pixel_shadow = float(probe_lit) / float(dir_state.rays);
		} else {
			for (uint r = 1u; r + 1u < local_state.rays; r++) {
				probe_lit += vsm_smrt_local_trace_ray(local_state, r, noise) ? 1u : 0u;
			}
			local_rays = local_state.rays;
			pixel_shadow = float(probe_lit) / float(local_state.rays);
		}
	}

	if (local_rays > 0u) {
		atomicAdd(s_tile_rays, local_rays);
	}
	barrier();
	if (local_idx == 0u && s_tile_rays > 0u) {
		atomicAdd(mask_stats.data[7], s_tile_rays);
	}

	if (is_dir) {
		if (in_bounds) {
			imageStore(dir_shadow_mask_out, ivec3(ivec2(px), int(light.meta.w)), vec4(pixel_shadow, 0.0, 0.0, 0.0));
		}
	} else {
		ivec2 atlas_px = ivec2(int((s_atlas_tile & 0xFFu) * 16u + gl_LocalInvocationID.x), int((s_atlas_tile >> 8u) * 16u + gl_LocalInvocationID.y));
		imageStore(local_shadow_atlas_out, atlas_px, vec4(pixel_shadow, 0.0, 0.0, 0.0));
	}
}

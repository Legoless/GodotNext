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
	vec4 view_proj[4]; // NextGIView::view_projection(*scene_data) rows 0..3 (world -> clip).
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

// Uses the page table and raster helpers above.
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
vec3 mask_geometric_normal(uvec2 p_pixel, float p_depth, vec3 p_view_pos, vec3 p_shading_normal, out bool r_triangle) {
	r_triangle = false; // Whether this is the triangle's normal, not the shading normal.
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
			if (len2 > 1.0e-12 * dot(dx, dx) * dot(dy, dy)) { // Relative: a pixel can be smaller than a millimeter.
				vn *= inversesqrt(len2);
				vec3 to_camera = vsm_projection.data.footprint.x > 0.0 ? -p_view_pos : vec3(0.0, 0.0, 1.0); // An orthogonal view looks along -Z everywhere.
				if (dot(vn, to_camera) < 0.0) {
					vn = -vn;
				}
				vec3 wn = mask_view_normal_to_world(vn);
				if (dot(p_shading_normal, p_shading_normal) <= 1.0e-6 || dot(wn, p_shading_normal) > 0.05) {
					r_triangle = true;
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

float mask_depth(ivec2 p_pixel) {
	bool inside = all(greaterThanEqual(p_pixel, ivec2(0))) && all(lessThan(p_pixel, ivec2(mask_view.data.screen.xy)));
	return inside ? texelFetch(sampler2D(vsm_depth_tex, vsm_sampler_nearest_clamp), p_pixel, 0).r : 0.0;
}

// The normal of the triangle under a pixel, and whether to trust it. mask_geometric_normal() can take a neighbor that lies
// around an edge. On a plane the depth buffer changes evenly from pixel to pixel, so the next two pixels to a side foretell
// this one. Each side counts by how far it misses or by its first step, whichever is shorter, and the side with the least
// is taken: on a leaf two pixels wide that is the leaf's other pixel, not the surface behind it. A step that misses may
// join two surfaces. Most of those are seen nearly edge-on, so such a normal counts only if it faces the camera.
bool mask_triangle_normal(uvec2 p_pixel, vec3 p_view_pos, out vec3 r_normal) {
	vec3 edges[2];
	bool straight = true;
	for (int axis = 0; axis < 2; axis++) {
		float best = -1.0; // All of these are squared lengths.
		bool line = false;
		for (int side = -1; side <= 1; side += 2) {
			ivec2 offset = axis == 0 ? ivec2(side, 0) : ivec2(0, side);
			float near_depth = mask_depth(ivec2(p_pixel) + offset);
			if (!(near_depth > 0.0)) {
				continue;
			}
			vec3 near_pos = mask_reconstruct_view(uvec2(ivec2(p_pixel) + offset), near_depth);
			vec3 first = near_pos - p_view_pos;
			float first2 = dot(first, first);
			float miss2 = first2;
			bool side_line = false;
			float far_depth = mask_depth(ivec2(p_pixel) + 2 * offset);
			float foretold_depth = 2.0 * near_depth - far_depth;
			if (far_depth > 0.0 && foretold_depth > 0.0) {
				vec3 foretold = mask_reconstruct_view(p_pixel, foretold_depth);
				vec3 miss = foretold - p_view_pos;
				vec3 second = near_pos - foretold;
				side_line = dot(miss, miss) < VSM_SMRT_FACET_LINE_MISS * VSM_SMRT_FACET_LINE_MISS * min(first2, dot(second, second));
				miss2 = min(first2, dot(miss, miss));
			}
			if (best < 0.0 || miss2 < best) {
				best = miss2;
				line = side_line;
				edges[axis] = first;
			}
		}
		if (best < 0.0) {
			return false;
		}
		straight = straight && line;
	}
	vec3 normal = cross(edges[0], edges[1]);
	float len2 = dot(normal, normal);
	if (!(len2 > 1.0e-12 * dot(edges[0], edges[0]) * dot(edges[1], edges[1]))) {
		return false;
	}
	normal *= inversesqrt(len2);
	vec3 to_camera = vsm_projection.data.footprint.x > 0.0 ? normalize(-p_view_pos) : vec3(0.0, 0.0, 1.0);
	float facing = dot(normal, to_camera);
	r_normal = mask_view_normal_to_world(facing < 0.0 ? -normal : normal);
	return straight || abs(facing) > VSM_SMRT_FACET_FACING_COS;
}

// The triangle normal of a random pixel at most p_radius pixels away on the same surface (p_noise: 0..1). With temporal
// antialiasing it is a new pixel every frame, so a pixel's shadow blends across the triangles around it and they do not
// show. Without it the choice is fixed and leaves some grain where two triangles meet.
vec3 mask_nearby_normal(uvec2 p_pixel, vec3 p_world, vec3 p_normal, vec2 p_noise, float p_radius, float p_footprint) {
	ivec2 q = clamp(ivec2(p_pixel) + ivec2(round((p_noise * 2.0 - 1.0) * p_radius)), ivec2(0), ivec2(mask_view.data.screen.xy) - 1);
	float depth = texelFetch(sampler2D(vsm_depth_tex, vsm_sampler_nearest_clamp), q, 0).r;
	if (q == ivec2(p_pixel) || !(depth > 0.0)) {
		return p_normal;
	}
	vec3 view_pos = mask_reconstruct_view(uvec2(q), depth);
	if (abs(dot(mask_view_to_world(view_pos) - p_world, p_normal)) > max(p_radius, 1.0) * p_footprint) {
		return p_normal; // Another surface: too far from this triangle's plane.
	}
	vec3 normal;
	return mask_triangle_normal(uvec2(q), view_pos, normal) && dot(normal, p_normal) > VSM_SMRT_FACET_EDGE_COS ? normal : p_normal; // Not around a hard edge.
}

// Short screen-space receiver trace ("smart shadow bias") before VSM/SMRT lookup.
// Marches a short perspective-exact ray in vsm_depth_tex from the receiver toward the light to:
// 1. Catch sub-texel / contact shadows (roots, rock ledges, crevices, pebbles) within VSM's bias zone.
// 2. Return the verified unobstructed clear distance r_clear_dist so SMRT can tighten its bias without acne.
bool vsm_screen_space_receiver_trace(vec3 p_world, vec3 p_normal, vec3 p_to_light, float p_view_depth, float p_max_world_len, vec2 p_noise, out float r_clear_dist) {
	r_clear_dist = 0.0;
	float footprint = p_view_depth * vsm_projection.data.footprint.x + vsm_projection.data.footprint.y;
	// Lengths are shares of the view's height at the receiver (screen_space_receiver_reach()), not of its depth, so a
	// long lens does not trace, or take a surface to be, longer than a wide one does for the same picture. Perspective
	// views wider than 75 degrees keep the depth.
	float reach = footprint * float(mask_view.data.screen.y) / VSM_SCREEN_TRACE_VIEW_HEIGHT;
	if (vsm_projection.data.footprint.x > 0.0) {
		reach = min(reach, p_view_depth);
	}
	float ray_len = min(clamp(reach * 0.022, 0.02, 3.5), p_max_world_len);
	if (!(ray_len > 1.0e-4)) {
		return false;
	}
	float n_dot_l = dot(p_normal, p_to_light);
	if (n_dot_l <= 0.02) {
		return false;
	}
	vec3 cam_origin = vec3(mask_view.data.cam_to_world[0].w, mask_view.data.cam_to_world[1].w, mask_view.data.cam_to_world[2].w);
	vec3 cam_z = vec3(mask_view.data.cam_to_world[0].z, mask_view.data.cam_to_world[1].z, mask_view.data.cam_to_world[2].z);
	vec3 to_cam = cam_origin - p_world;
	float to_cam_len = length(to_cam);
	float n_dot_v = to_cam_len > 1.0e-5 ? max(dot(p_normal, to_cam / to_cam_len), 0.08) : 1.0;

	float start_bias = max(0.0005 * reach, 0.0015);
	vec3 p0 = p_world + p_normal * start_bias;
	vec3 p1 = p0 + p_to_light * ray_len;

	vec4 c0 = vec4(
			vsm_row(mask_view.data.view_proj[0], p0),
			vsm_row(mask_view.data.view_proj[1], p0),
			vsm_row(mask_view.data.view_proj[2], p0),
			vsm_row(mask_view.data.view_proj[3], p0));
	vec4 c1 = vec4(
			vsm_row(mask_view.data.view_proj[0], p1),
			vsm_row(mask_view.data.view_proj[1], p1),
			vsm_row(mask_view.data.view_proj[2], p1),
			vsm_row(mask_view.data.view_proj[3], p1));
	if (!(c0.w > 1.0e-5)) {
		return false;
	}
	float t_max = 1.0;
	if (c1.w < 0.05) {
		float denom = c0.w - c1.w;
		if (!(denom > 1.0e-5)) {
			return false;
		}
		t_max = clamp((c0.w - 0.05) / denom, 0.0, 1.0);
		if (!(t_max > 0.05)) {
			return false;
		}
	}
	vec4 c_end = mix(c0, c1, t_max);
	vec2 size = max(vec2(mask_view.data.screen.xy), vec2(1.0));
	vec2 ndc0 = c0.xy / c0.w;
	vec2 ndc_end = c_end.xy / c_end.w;
	float pix_len = length((ndc_end - ndc0) * 0.5 * size);
	const float MAX_SS_PIXELS = 32.0;
	float t_end = (pix_len > MAX_SS_PIXELS) ? (t_max * (MAX_SS_PIXELS / pix_len)) : t_max;
	float t_start = (pix_len > 1.25) ? min(t_max * (1.25 / pix_len), t_end * 0.5) : (t_end * 0.12);
	if (!(t_end > t_start + 1.0e-4)) {
		return false;
	}

	float lin_z0 = -dot(p0 - cam_origin, cam_z);
	float lin_z1 = -dot(p1 - cam_origin, cam_z);
	float clear_t = 0.0;
	const uint STEPS = 12u;
	float jitter = (p_noise.x - 0.5) * 0.75;
	for (uint s = 0u; s < STEPS; s++) {
		float u = (float(s) + 0.5 + jitter) / float(STEPS);
		float t = mix(t_start, t_end, clamp(u, 0.0, 1.0));
		vec4 c = mix(c0, c1, t);
		if (!(c.w > 1.0e-5)) {
			break;
		}
		vec2 ndc = c.xy / c.w;
		vec2 uv = ndc * 0.5 + 0.5;
		if (any(lessThan(uv, vec2(0.0))) || any(greaterThanEqual(uv, vec2(1.0)))) {
			break;
		}
		ivec2 sp = clamp(ivec2(uv * size), ivec2(0), ivec2(mask_view.data.screen.xy) - ivec2(1));
		float buf_depth = texelFetch(sampler2D(vsm_depth_tex, vsm_sampler_nearest_clamp), sp, 0).r;
		if (buf_depth > 0.0) {
			float buf_z_num = vsm_row(mask_view.data.inv_projection[2], vec3(ndc, buf_depth));
			float buf_z_den = vsm_row(mask_view.data.inv_projection[3], vec3(ndc, buf_depth));
			float buf_lin_z = -buf_z_num / buf_z_den;
			float ray_lin_z = mix(lin_z0, lin_z1, t);
			float dz = ray_lin_z - buf_lin_z;
			float pixel_z_tol = clamp(footprint / max(n_dot_v, 0.15), 0.002, 0.10 * ray_lin_z);
			float min_dz = max(0.0008 * reach, 0.002) + 0.60 * pixel_z_tol + (1.0 - n_dot_l) * 0.55 * footprint;
			float max_dz = clamp(0.030 * reach, 0.04, 1.0);
			if (dz > min_dz && dz < max_dz) {
				return true;
			}
		}
		clear_t = t;
	}
	r_clear_dist = ray_len * clear_t;
	return false;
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
	bool triangle = false; // Whether world_normal is the triangle's, not the shading normal.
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
				world_normal = mask_geometric_normal(px, depth, view_pos, shading_normal, triangle);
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
		float footprint = view_depth * vsm_projection.data.footprint.x + vsm_projection.data.footprint.y;
		if (is_dir) {
			float ss_clear = 0.0;
			bool ss_hit = vsm_screen_space_receiver_trace(world_pos, world_normal, light.dir_size.xyz, view_depth, 1.0e9, noise, ss_clear);
			if (ss_hit) {
				pixel_shadow = 0.0;
			} else {
				vec3 smrt_world = world_pos;
				float bias_scale = 1.0;
				if (ss_clear > 0.0) {
					smrt_world += light.dir_size.xyz * min(ss_clear * 0.50, footprint * 2.0);
					bias_scale = 0.45;
				}
				// Picks the clipmap level in the band before a level's border. Not the rays' noise either.
				float level_noise = vsm_blue_noise_sample(px + uvec2(11u, 23u), mask_view.data.frame_info.x).x;
				bool smrt = vsm_smrt_dir_prepare_ex(light.meta.y, light.meta.z, smrt_world, world_normal, light.dir_size.w, view_depth, noise, level_noise, false, bias_scale, dir_state, immediate);
				float facet = smrt ? vsm_smrt_facet_texel_share(dir_state.texel, footprint) : 0.0;
				// Without a triangle's normal, world_normal is the shading normal.
				if (smrt && (!triangle || dot(world_normal, light.dir_size.xyz) < (facet > 0.0 ? VSM_SMRT_FACET_NDL_MAX : -VSM_SMRT_FACET_FINE_NDL))) {
					vec3 own_normal;
					bool certain = mask_triangle_normal(px, mask_reconstruct_view(px, mask_depth(ivec2(px))), own_normal);
					own_normal = certain ? own_normal : world_normal;
					float own_n_dot_l = dot(own_normal, light.dir_size.xyz);
					// A triangle that faces away counts even where its shading normal is at a right angle to it or more.
					if (triangle || (certain && own_n_dot_l < 0.0)) {
						if (own_n_dot_l < 0.0) {
							smrt_world = world_pos; // The screen trace followed another normal, if any.
							bias_scale = 1.0;
						}
						vec3 normal = own_normal;
						if (facet > 0.0) {
							// Not the rays' noise: with few rays, a start that follows the choice of the pixel is off to one side.
							vec2 pick = vsm_blue_noise_sample(px + uvec2(29u, 47u), mask_view.data.frame_info.x);
							float radius = facet * min(VSM_SMRT_FACET_NORMAL_TEXELS * dir_state.texel / max(footprint, 1.0e-6), VSM_SMRT_FACET_NORMAL_MAX_PIXELS);
							normal = mask_nearby_normal(px, world_pos, own_normal, pick, radius, footprint);
						}
						vsm_smrt_dir_facet(dir_state, smrt_world, normal, facet, bias_scale);
						if (certain) {
							dir_state.light = vsm_smrt_facet_light(dir_state, normal, own_n_dot_l, facet);
						}
					}
				}
				if (!smrt) {
					pixel_shadow = immediate;
				} else if (dir_state.light <= 0.0) {
					pixel_shadow = 0.0; // No ray needed.
				} else if (dir_state.rays <= 2u) {
					for (uint r = 0u; r < dir_state.rays; r++) {
						probe_lit += vsm_smrt_dir_trace_ray(dir_state, r, noise) ? 1u : 0u;
					}
					local_rays = dir_state.rays;
					pixel_shadow = dir_state.light * float(probe_lit) / float(dir_state.rays);
				} else {
					bool p0 = vsm_smrt_dir_trace_ray(dir_state, 0u, noise);
					bool p1 = vsm_smrt_dir_trace_ray(dir_state, dir_state.rays - 1u, noise);
					probe_lit = (p0 ? 1u : 0u) + (p1 ? 1u : 0u);
					local_rays = 2u;
					needs_refine = true;
					pixel_shadow = dir_state.light * float(probe_lit) * 0.5;
				}
			}
		} else {
			vec3 area_a = (light_type == VSM_MASK_TYPE_AREA) ? light.area_a.xyz : vec3(0.0);
			vec3 area_b = (light_type == VSM_MASK_TYPE_AREA) ? light.area_b.xyz : vec3(0.0);
			float radius = (light_type == VSM_MASK_TYPE_AREA) ? 0.0 : light.dir_size.w;
			vec3 to_local = light.pos_range.xyz - world_pos;
			float local_dist = length(to_local);
			float ss_clear = 0.0;
			bool ss_hit = local_dist > 0.03 && vsm_screen_space_receiver_trace(world_pos, world_normal, to_local / local_dist, view_depth, max(local_dist - 0.02, 0.0), noise, ss_clear);
			if (ss_hit) {
				pixel_shadow = 0.0;
			} else {
				vec3 smrt_world = world_pos;
				float bias_scale = 1.0;
				if (ss_clear > 0.0 && local_dist > 0.03) {
					smrt_world += (to_local / local_dist) * min(ss_clear * 0.50, footprint * 2.0);
					bias_scale = 0.45;
				}
				if (!vsm_smrt_local_prepare_ex(light.meta.y, light.meta.z, smrt_world, world_normal, light.pos_range.xyz, radius, area_a, area_b, view_depth, false, bias_scale, local_state, immediate)) {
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
			pixel_shadow = dir_state.light * float(probe_lit) / float(dir_state.rays);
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

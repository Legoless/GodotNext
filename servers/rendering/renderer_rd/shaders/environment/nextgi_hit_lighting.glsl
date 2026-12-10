/**************************************************************************/
/*  nextgi_hit_lighting.glsl                                              */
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

#[raygen]

#version 460
#extension GL_EXT_ray_query : require

#VERSION_DEFINES

#if defined(NEXTGI_HIT_SER_EXT)
#extension GL_EXT_shader_invocation_reorder : require
#elif defined(NEXTGI_HIT_SER_NV)
#extension GL_NV_shader_invocation_reorder : require
#endif

// GodotNext: nextgi_hit_lighting (#129, plan §21.2 contract L7). Raygen stage 2 of the NextGI hit pipeline
// (NEXTGI_HIT_RAYGEN_HIT_LIGHTING): traces sorted reflection hits into #130 material hit groups (with SER
// reorder hint by 16-bit material key when supported), skips up to 2 alpha-blended translucent segments
// accumulating tinted transmittance, shades hits with Godot's PBR BRDF over the 64^3 world light grid and
// up to 4 inline ray-query area shadows (#145 trace_shadow), adds SRC/WRC indirect light, and traces
// multi-bounce mirror reflections (roughness < 0.1) up to max_reflection_bounces.

#include "../oct_inc.glsl"
#include "nextgi_hit_layout_inc.glsl"

layout(set = 2, binding = 0, std430) restrict readonly buffer HitMaterialParams {
	uint data[];
}
hit_material_params[];

// Keeps set 2's parameter table a run-time array for pipeline library layout matching (#130).
uint nextgi_hit_params_probe(uint p_slot) {
	return hit_material_params[nonuniformEXT(p_slot)].data[0];
}

layout(location = 0) rayPayloadEXT NextGIHitPayload payload;

// Reuse #145's shared shadow visibility policy (inline ray query + bindless texture alpha).
#define NEXTGI_SHADOW_TLAS hit_tlas
#define NEXTGI_SHADOW_SET 0
#define NEXTGI_SHADOW_INSTANCE_BINDING 43
#define NEXTGI_SHADOW_ALPHA_BINDING 44
#define NEXTGI_SHADOW_ALPHA_TEXTURES
#define NEXTGI_SHADOW_USE_HIT_LAYOUT
#include "nextgi_shadow_ray_inc.glsl"

vec2 hl_blue_noise(ivec2 p_pixel, uint p_frame) {
	vec2 offset = fract(vec2(p_frame) * vec2(0.7548776662, 0.5698402910)) * 64.0;
	ivec2 coord = (p_pixel + ivec2(offset)) & ivec2(63);
	return texelFetch(hit_light_blue_noise, coord, 0).rg;
}

float hl_light_rand(ivec2 p_pixel, uint p_frame, uint p_bounce, uint p_index) {
	uint h = uint(p_pixel.x) * 374761393u ^ uint(p_pixel.y) * 668265263u ^ (p_frame + 1u) * 2147483647u ^ (p_bounce + 1u) * 1274126177u ^ (p_index + 1u) * 2246822519u;
	h ^= h >> 15u;
	h *= 2246822519u;
	h ^= h >> 13u;
	h *= 3266489917u;
	h ^= h >> 16u;
	return float(h & 0x00FFFFFFu) * (1.0 / 16777216.0);
}

vec2 hl_wrc_oct_uv(vec3 p_dir) {
	vec3 d = normalize(p_dir);
	float sum = abs(d.x) + abs(d.y) + abs(d.z);
	vec2 oct = d.xy / max(sum, 0.0001);
	if (d.z < 0.0) {
		oct = (vec2(1.0) - abs(oct.yx)) * vec2(oct.x >= 0.0 ? 1.0 : -1.0, oct.y >= 0.0 ? 1.0 : -1.0);
	}
	return oct * 0.5 + 0.5;
}

vec3 hl_wrc_sample(vec3 p_world, vec3 p_dir, out bool r_hit_cache) {
	r_hit_cache = false;
	if (hit_light_params.wrc_camera.w < 0.5) {
		return vec3(0.0);
	}
	uint level = 3u;
	float spacing = 8.0;
	vec3 level_origin = floor(hit_light_params.wrc_origin_spacing.xyz / 8.0) * 8.0;
	vec3 local = (p_world - level_origin) / 8.0 + vec3(7.5);
	for (uint l = 0u; l < 4u; l++) {
		float s = float(1u << l);
		vec3 lo = floor(hit_light_params.wrc_origin_spacing.xyz / s) * s;
		vec3 lc = (p_world - lo) / s + vec3(7.5);
		if (all(greaterThanEqual(lc, vec3(0.0))) && all(lessThanEqual(lc, vec3(15.0)))) {
			level = l;
			spacing = s;
			level_origin = lo;
			local = lc;
			break;
		}
	}
	ivec3 origin_cell = ivec3(floor(hit_light_params.wrc_origin_spacing.xyz / spacing));
	vec3 base = floor(local);
	vec3 frac = local - base;
	vec2 oct = hl_wrc_oct_uv(p_dir);
	vec3 accum = vec3(0.0);
	float weight_sum = 0.0;
	bool any_probe_in_bounds = false;
#ifdef NEXTGI_DETAIL_COUNTERS
	uint wrc_vis_rays = 0u;
#endif
	// GodotNext: nextgi_wrc_vis_part_b (#311). Match nextgi_wrc_sample(): trace one first-hit
	// visibility ray toward the highest-trilinear-weight probe; if clear, filter the remaining 7
	// probes with Chebyshev moments; if blocked, fall back to exact rays on the remaining 7 probes.
	ivec3 best_offset = ivec3(greaterThanEqual(frac, vec3(0.5)));
	uint best_i = uint(best_offset.x) | (uint(best_offset.y) << 1u) | (uint(best_offset.z) << 2u);
	ivec3 best_cell = ivec3(base) + best_offset;
	bool primary_tested = false;
	bool primary_clear = false;
	if (all(greaterThanEqual(best_cell, ivec3(0))) && all(lessThan(best_cell, ivec3(16)))) {
		vec3 best_pos = level_origin + (vec3(best_cell) - vec3(7.5)) * spacing;
		vec3 best_to_p = p_world - best_pos;
		float best_dist = length(best_to_p);
		primary_tested = true;
		if (best_dist <= 0.02) {
			primary_clear = true;
		} else {
#ifdef NEXTGI_DETAIL_COUNTERS
			wrc_vis_rays++;
#endif
			rayQueryEXT primary_rq;
			rayQueryInitializeEXT(primary_rq, hit_tlas, gl_RayFlagsOpaqueEXT | gl_RayFlagsTerminateOnFirstHitEXT, NEXTGI_HL_MASK_GI, p_world, 0.0, -best_to_p / best_dist, best_dist - 0.01);
			rayQueryProceedEXT(primary_rq);
			primary_clear = rayQueryGetIntersectionTypeEXT(primary_rq, true) == gl_RayQueryCommittedIntersectionNoneEXT;
		}
	}
	for (uint i = 0u; i < 8u; i++) {
		ivec3 offset = ivec3(i & 1u, (i >> 1u) & 1u, (i >> 2u) & 1u);
		ivec3 cell = ivec3(base) + offset;
		if (any(lessThan(cell, ivec3(0))) || any(greaterThanEqual(cell, ivec3(16)))) {
			continue;
		}
		any_probe_in_bounds = true;
		ivec3 slot = (origin_cell + cell) & ivec3(15);
		uint probe = uint(slot.x) + uint(slot.y) * 16u + uint(slot.z) * 256u + level * 4096u;
		uvec2 tile = uvec2(probe % 128u, probe / 128u);
		vec3 probe_pos = level_origin + (vec3(cell) - vec3(7.5)) * spacing;
		vec3 to_p = p_world - probe_pos;
		float dist_to_p = length(to_p);
		float chebyshev = 1.0;
		if (dist_to_p > 1e-4) {
			if (i == best_i && primary_tested) {
				chebyshev = primary_clear ? 1.0 : 0.0;
			} else if (primary_clear) {
				vec2 vis_oct = hl_wrc_oct_uv(to_p / dist_to_p);
				ivec2 vis_local = clamp(ivec2(vis_oct * 8.0), ivec2(0), ivec2(7));
				vec2 moments = texelFetch(sampler2D(hit_light_wrc_visibility, SAMPLER_LINEAR_CLAMP), ivec2(tile) * 8 + vis_local, 0).rg;
				float depth_bias = 0.05 * spacing;
				if (moments.r > 0.0 && dist_to_p > moments.r + depth_bias) {
					float delta = dist_to_p - (moments.r + depth_bias);
					float variance = max(moments.g - moments.r * moments.r, 1e-4);
					float p_vis = variance / (variance + delta * delta);
					chebyshev = p_vis * p_vis;
					if (chebyshev < 0.05) {
						chebyshev = 0.0;
					}
				}
			} else if (dist_to_p > 0.02) {
#ifdef NEXTGI_DETAIL_COUNTERS
				wrc_vis_rays++;
#endif
				rayQueryEXT vis_rq;
				rayQueryInitializeEXT(vis_rq, hit_tlas, gl_RayFlagsOpaqueEXT | gl_RayFlagsTerminateOnFirstHitEXT, NEXTGI_HL_MASK_GI, p_world, 0.0, -to_p / dist_to_p, dist_to_p - 0.01);
				rayQueryProceedEXT(vis_rq);
				if (rayQueryGetIntersectionTypeEXT(vis_rq, true) != gl_RayQueryCommittedIntersectionNoneEXT) {
					chebyshev = 0.0;
				}
			}
		}
		if (chebyshev <= 0.0) {
			continue;
		}
		vec2 uv = (vec2(tile) * 10.0 + vec2(1.0) + oct * 8.0) / vec2(1280.0);
		vec3 rad = textureLod(sampler2D(hit_light_wrc_radiance, SAMPLER_LINEAR_CLAMP), uv, 0.0).rgb;
		vec3 trilinear = mix(vec3(1.0) - frac, frac, vec3(offset));
		float weight = trilinear.x * trilinear.y * trilinear.z * chebyshev;
		accum += rad * weight;
		weight_sum += weight;
	}
#ifdef NEXTGI_DETAIL_COUNTERS
	if (wrc_vis_rays > 0u) {
		uint wrc_prev = atomicAdd(hit_light_counters.data.wrc_vis_rays, wrc_vis_rays);
		if (wrc_prev == 0xFFFFFFFFu) {
			hit_light_counters.data.sink = wrc_prev;
		}
	}
#endif
	if (!any_probe_in_bounds) {
		return vec3(0.0);
	}
	if (weight_sum <= 0.0) {
		r_hit_cache = true;
		return vec3(0.0);
	}
	r_hit_cache = true;
	return accum / weight_sum;
}

vec3 hl_miss_radiance(vec3 p_end_pos, vec3 p_dir) {
	bool wrc_ok = false;
	vec3 wrc = hl_wrc_sample(p_end_pos, p_dir, wrc_ok);
	if (wrc_ok) {
		return wrc;
	}
	if (hit_light_params.ambient_color_sky.a > 0.0) {
		return textureLod(sampler2D(hit_light_sky, SAMPLER_LINEAR_CLAMP), vec3_to_oct(p_dir), 0.0).rgb * hit_light_params.ambient_color_sky.a;
	}
	return hit_light_params.ambient_color_sky.rgb;
}

// D6 SRC indirect irradiance lookup at a hit point. Returns true when a valid covered SRC card texel is found.
bool hl_src_indirect_lookup(uint p_custom_index, vec3 p_world_pos, vec3 p_world_normal, out vec3 r_irradiance) {
	r_irradiance = vec3(0.0);
	if ((hit_light_params.counts1.w & NEXTGI_HL_PARAM_FLAG_SRC_INDIRECT) == 0u || p_custom_index >= hit_params.record_count) {
		return false;
	}
	NextGIInstanceRecord rec = hit_records.data[p_custom_index];
	if (rec.card_set == 0xFFFFFFFFu || rec.page_table == 0xFFFFFFFFu || (rec.page_table & 0x80000000u) != 0u) {
		return false;
	}
	mat3 basis = mat3(
			vec3(rec.object_to_world[0], rec.object_to_world[4], rec.object_to_world[8]),
			vec3(rec.object_to_world[1], rec.object_to_world[5], rec.object_to_world[9]),
			vec3(rec.object_to_world[2], rec.object_to_world[6], rec.object_to_world[10]));
	float det = determinant(basis);
	if (abs(det) < 1e-8) {
		return false;
	}
	vec3 origin = vec3(rec.object_to_world[3], rec.object_to_world[7], rec.object_to_world[11]);
	vec3 object_pos = inverse(basis) * (p_world_pos - origin);
	vec3 object_normal = normalize(transpose(basis) * p_world_normal);

	NextGICardSet card_set = hit_light_card_sets.data[rec.card_set];
	uint count = min(card_set.card_count, 24u);
	float best_align = -2.0;
	vec3 best_irr = vec3(0.0);
	bool found = false;
	for (uint i = 0u; i < count; i++) {
		NextGICard card = hit_check_cards.data[card_set.first_card + i];
		vec3 rel = object_pos - card.origin.xyz;
		float u = dot(rel, card.axis_u.xyz);
		float v = dot(rel, card.axis_v.xyz);
		if (abs(u) > card.axis_u.w || abs(v) > card.axis_v.w) {
			continue;
		}
		float depth = -dot(rel, card.axis_n.xyz);
		float align = dot(object_normal, card.axis_n.xyz);
		vec2 card_size = max(vec2(card.atlas_rect.zw), vec2(1.0));
		vec2 texel = vec2((u / max(card.axis_u.w, 1e-5)) * 0.5 + 0.5, (v / max(card.axis_v.w, 1e-5)) * 0.5 + 0.5) * card_size;
		ivec2 mat_coord = ivec2(card.atlas_rect.xy) + ivec2(clamp(texel, vec2(0.0), card_size - 1.0));
		float card_depth = texelFetch(hit_check_depth, mat_coord, 0).r;
		if (!(card_depth > 0.0 && abs(card_depth - depth) <= 2.0 * max(card_set.texel_size, 0.02))) {
			continue;
		}
		uint page_index = rec.page_table + i;
		if (page_index >= hit_light_params.counts1.z) {
			continue;
		}
		uvec2 page = hit_light_page_rects.data[page_index];
		if (page.y == 0u) {
			continue;
		}
		uvec2 page_origin = uvec2(page.x & 0xFFFFu, page.x >> 16u);
		uvec2 page_size = max(uvec2(page.y & 0xFFFFu, page.y >> 16u), uvec2(1u));
		ivec2 rad_coord = ivec2(page_origin) + ivec2(clamp(texel / card_size * vec2(page_size), vec2(0.0), vec2(page_size) - 1.0));
		if (align > best_align) {
			best_align = align;
			best_irr = texelFetch(hit_light_src_indirect, rad_coord / 8, 0).rgb;
			found = true;
		}
	}
	if (found) {
		r_irradiance = best_irr;
		return true;
	}
	return false;
}

// GodotNext: nextgi_world_cache (#294). Sparse World Cache lookup when World Cache replaces SRC.
bool hl_world_cache_lookup(vec3 p_world_pos, vec3 p_world_normal, out vec3 r_radiance) {
	r_radiance = vec3(0.0);
	if ((hit_light_params.counts1.w & NEXTGI_HL_PARAM_FLAG_WORLD_CACHE) == 0u) {
		return false;
	}
	float dist = length(p_world_pos - hit_light_params.camera_pos_radius.xyz);
	uint base_level = nextgi_wc_level_for_distance(dist);
	uint face = nextgi_wc_normal_face(p_world_normal);
	for (uint l = 0u; l < 2u; l++) {
		uint level = base_level + l;
		if (level >= NEXTGI_WC_LEVELS) {
			break;
		}
		ivec3 cell = nextgi_wc_quantize(p_world_pos, level);
		uint key = nextgi_wc_make_key(cell, level, face);
		uint base_slot = nextgi_wc_hash_bucket(cell, level, face) * NEXTGI_WC_SLOTS_PER_BUCKET;
		for (uint w = 0u; w < NEXTGI_WC_SLOTS_PER_BUCKET; w++) {
			if (hit_wc_keys.data[base_slot + w] == key) {
				vec4 rad = hit_wc_radiance.data[base_slot + w];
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

// Primary hit re-trace using SER when supported, reordering by hit object + 16-bit material key.
void hl_trace_primary(vec3 p_origin, vec3 p_dir, float p_tmax, uint p_cull_mask, uint p_material_key, vec2 p_cone) {
	payload.shading = uvec4(0u);
	payload.hit = uvec4(floatBitsToUint(p_cone.x), floatBitsToUint(p_cone.y), 0u, 0u);
#if defined(NEXTGI_HIT_SER_EXT)
	hitObjectEXT ho;
	hitObjectTraceRayEXT(ho, hit_tlas, gl_RayFlagsOpaqueEXT, p_cull_mask, 0u, 1u, 0u, p_origin, 0.0, p_dir, p_tmax, 0);
	reorderThreadEXT(ho, p_material_key, 16u);
	hitObjectExecuteShaderEXT(ho, 0);
#elif defined(NEXTGI_HIT_SER_NV)
	hitObjectNV ho;
	hitObjectTraceRayNV(ho, hit_tlas, gl_RayFlagsOpaqueEXT, p_cull_mask, 0u, 1u, 0u, p_origin, 0.0, p_dir, p_tmax, 0);
	reorderThreadNV(ho, p_material_key, 16u);
	hitObjectExecuteShaderNV(ho, 0);
#else
	traceRayEXT(hit_tlas, gl_RayFlagsOpaqueEXT, p_cull_mask, 0u, 1u, 0u, p_origin, 0.0, p_dir, p_tmax, 0);
#endif
}

// Secondary trace (translucent skip continuation or multi-bounce mirror reflection).
void hl_trace_secondary(vec3 p_origin, vec3 p_dir, float p_tmax, uint p_cull_mask, vec2 p_cone) {
	payload.shading = uvec4(0u);
	payload.hit = uvec4(floatBitsToUint(p_cone.x), floatBitsToUint(p_cone.y), 0u, 0u);
	traceRayEXT(hit_tlas, gl_RayFlagsOpaqueEXT, p_cull_mask, 0u, 1u, 0u, p_origin, 0.0, p_dir, p_tmax, 0);
}

// Shades a hit payload (direct lighting from 64^3 world light grid + up to p_max_shadowed_lights area
// shadows + SRC/WRC indirect + emission). Shared by reflections (4 shadowed lights) and diffuse GI (1 shadowed light).
vec3 hl_shade_surface(
		vec3 p_hit_pos,
		vec3 p_view_dir,
		vec3 p_albedo,
		vec3 p_normal,
		float p_roughness,
		float p_metallic,
		float p_ao,
		vec3 p_emission,
		uint p_custom_index,
		float p_hit_eps,
		ivec2 p_pixel,
		uint p_bounce,
		bool p_add_specular_fallback,
		uint p_max_shadowed_lights,
		bool p_diffuse_gi) {
	vec3 direct = vec3(0.0);
	float eval_roughness = p_diffuse_gi ? max(p_roughness, 0.25) : p_roughness;
	uint cell = nextgi_light_grid_world_to_cell(p_hit_pos, hit_light_params.grid_min_inv_cell.xyz, hit_light_params.grid_min_inv_cell.w);
	uint light_count_total = hit_light_params.counts0.y;
	if (cell != 0xFFFFFFFFu && light_count_total > 0u) {
		uint cell_base = cell * NEXTGI_LIGHT_GRID_CELL_WORDS;
		uint cell_count = min(hit_light_grid.data[cell_base], NEXTGI_LIGHT_GRID_CELL_CAP);
		uint shadowed_used = 0u;
		uint unshadowed_extra = 0u;
		uint traced_shadows = 0u;
		vec3 shadow_origin = p_hit_pos + p_normal * max(p_hit_eps, 0.01);
		// Reserve the final shadow-ray slot for luminance-weighted reservoir importance sampling (RIS)
		// over any remaining facing shadowed lights so shadowed lights beyond p_max_shadowed_lights
		// (e.g. downstairs point lights when GI budget is 1 ray) never leak unshadowed through solid walls.
		uint direct_shadow_budget = p_max_shadowed_lights > 1u ? (p_max_shadowed_lights - 1u) : 0u;
		uint ris_light_idx = 0xFFFFFFFFu;
		float ris_w_sum = 0.0;
		float ris_picked_w = 0.0;
		vec3 ris_to_light = vec3(0.0, 1.0, 0.0);
		float ris_dist = 0.0;
		float ris_atten = 0.0;
		float ris_ndotl = 0.0;
		bool ris_is_dir = false;

		for (uint i = 0u; i < cell_count; i++) {
			uint packed = hit_light_grid.data[cell_base + 1u + (i >> 1u)];
			uint light_idx = ((i & 1u) == 0u) ? (packed & 0xFFFFu) : (packed >> 16u);
			if (light_idx >= light_count_total) {
				continue;
			}
			NextGIHitLightGPU light = hit_light_lights.data[light_idx];
			uint ltype = uint(light.direction_type.w + 0.5);
			vec3 to_light;
			float dist = hit_light_params.camera_pos_radius.w;
			float atten = 1.0;
			bool is_dir = (ltype == 0u);
			if (is_dir) {
				to_light = -light.direction_type.xyz;
			} else {
				vec3 delta = light.position_inv_range.xyz - p_hit_pos;
				dist = length(delta);
				if (!(dist > 1e-4)) {
					continue;
				}
				to_light = delta / dist;
				float min_eval_dist = p_diffuse_gi ? 0.15 : 0.05;
				float eval_dist = max(dist, max(light.spot_atten_radius.w, min_eval_dist));
				if (ltype == 2u) {
					atten = nextgi_hl_spot_attenuation(eval_dist, light.position_inv_range.w, light.spot_atten_radius.x, dot(-to_light, light.direction_type.xyz), light.spot_atten_radius.y, light.spot_atten_radius.z);
				} else {
					atten = nextgi_hl_omni_attenuation(eval_dist, light.position_inv_range.w, light.spot_atten_radius.x);
				}
			}
			// Weight the bounced contribution before the shadow budget and RIS selection.
			if (p_diffuse_gi) {
				atten *= light.indirect_energy;
			}
			float n_dot_l = dot(p_normal, to_light);
			if (!(n_dot_l > 0.0) || !(atten > 0.0)) {
				continue;
			}

			if ((light.shadow_flags.x & NEXTGI_HL_LIGHT_FLAG_SHADOW) != 0u) {
				if (shadowed_used < direct_shadow_budget) {
					vec2 bn = hl_blue_noise(p_pixel, hit_light_params.counts0.w + shadowed_used * 17u + p_bounce * 53u);
					vec3 shadow_dir;
					float shadow_tmax;
					nextgi_hl_area_shadow_ray(to_light, max(dist - max(p_hit_eps, 0.01), 0.0), light.spot_atten_radius.w, is_dir, bn, shadow_dir, shadow_tmax);
					float vis = trace_shadow(shadow_origin, shadow_dir, shadow_tmax, light.shadow_flags.y, light.shadow_flags.z);
					shadowed_used++;
					traced_shadows++;
					if (vis > 0.0) {
						vec3 brdf = nextgi_hl_eval_brdf(p_albedo, p_metallic, eval_roughness, p_normal, p_view_dir, to_light);
						direct += brdf * (light.color_energy.rgb * light.color_energy.a * atten * n_dot_l * vis);
					}
				} else {
					float w = max(dot(light.color_energy.rgb * light.color_energy.a * atten * n_dot_l, vec3(0.2126, 0.7152, 0.0722)), 1e-6);
					ris_w_sum += w;
					float u = hl_light_rand(p_pixel, hit_light_params.counts0.w, p_bounce, i);
					if (ris_light_idx == 0xFFFFFFFFu || u * ris_w_sum < w) {
						ris_light_idx = light_idx;
						ris_picked_w = w;
						ris_to_light = to_light;
						ris_dist = dist;
						ris_atten = atten;
						ris_ndotl = n_dot_l;
						ris_is_dir = is_dir;
					}
				}
			} else {
				vec3 brdf = nextgi_hl_eval_brdf(p_albedo, p_metallic, eval_roughness, p_normal, p_view_dir, to_light);
				direct += brdf * (light.color_energy.rgb * light.color_energy.a * atten * n_dot_l);
			}
		}

		if (ris_light_idx != 0xFFFFFFFFu && ris_w_sum > 0.0) {
			NextGIHitLightGPU light = hit_light_lights.data[ris_light_idx];
			vec2 bn = hl_blue_noise(p_pixel, hit_light_params.counts0.w + shadowed_used * 17u + p_bounce * 53u);
			vec3 shadow_dir;
			float shadow_tmax;
			nextgi_hl_area_shadow_ray(ris_to_light, max(ris_dist - max(p_hit_eps, 0.01), 0.0), light.spot_atten_radius.w, ris_is_dir, bn, shadow_dir, shadow_tmax);
			float vis = trace_shadow(shadow_origin, shadow_dir, shadow_tmax, light.shadow_flags.y, light.shadow_flags.z);
			shadowed_used++;
			traced_shadows++;
			if (vis > 0.0) {
				vec3 brdf = nextgi_hl_eval_brdf(p_albedo, p_metallic, eval_roughness, p_normal, p_view_dir, ris_to_light);
				float ris_scale = ris_w_sum / max(ris_picked_w, 1e-6);
				direct += brdf * (light.color_energy.rgb * light.color_energy.a * ris_atten * ris_ndotl * vis * ris_scale);
			}
		}

		if (traced_shadows > 0u) {
			uint prev = atomicAdd(hit_light_counters.data.shadow_rays, traced_shadows);
			if (prev == 0xFFFFFFFFu) {
				hit_light_counters.data.sink = prev;
			}
			if (p_diffuse_gi) {
				uint gi_sprev = atomicAdd(hit_light_counters.data.gi_shadow_rays, traced_shadows);
				if (gi_sprev == 0xFFFFFFFFu) {
					hit_light_counters.data.sink = gi_sprev;
				}
			}
		}
		if (unshadowed_extra > 0u) {
			uint prev = atomicAdd(hit_light_counters.data.unshadowed_lights, unshadowed_extra);
			if (prev == 0xFFFFFFFFu) {
				hit_light_counters.data.sink = prev;
			}
		}
	}

	// Indirect light at the hit from SRC indirect texture (D6) or WRC / World Cache / ambient fallback.
	vec3 diffuse_color = p_albedo * (1.0 - p_metallic);
	vec3 indirect = vec3(0.0);
	vec3 src_irr;
	if (hl_src_indirect_lookup(p_custom_index, p_hit_pos, p_normal, src_irr) && max(src_irr.r, max(src_irr.g, src_irr.b)) > 0.0) {
		indirect = (diffuse_color * (1.0 / NEXTGI_HL_PI)) * src_irr * p_ao;
	} else {
		bool wrc_ok = false;
		vec3 wrc_rad = hl_wrc_sample(p_hit_pos, p_normal, wrc_ok);
		if (wrc_ok) {
			indirect = diffuse_color * wrc_rad * p_ao;
		} else {
			vec3 wc_rad;
			if (hl_world_cache_lookup(p_hit_pos, p_normal, wc_rad)) {
				indirect = diffuse_color * wc_rad * p_ao;
			} else {
				indirect = diffuse_color * hit_light_params.ambient_color_sky.rgb * p_ao;
			}
		}
	}

	// On a mirror's final bounce (or single-bounce mirror hit), add rough/WRC specular fallback so metals stay lit.
	if (p_add_specular_fallback) {
		vec3 refl = reflect(-p_view_dir, p_normal);
		vec3 env_spec = hl_miss_radiance(p_hit_pos, refl);
		vec3 f0 = mix(vec3(0.04), p_albedo, p_metallic);
		float n_dot_v = max(dot(p_normal, p_view_dir), 1e-4);
		vec3 fresnel = f0 + (1.0 - f0) * pow(clamp(1.0 - n_dot_v, 0.0, 1.0), 5.0);
		indirect += fresnel * env_spec * (1.0 - p_roughness) * p_ao;
	}

	return p_emission + direct + indirect;
}

void main() {
	bool is_gi_pass = (hit_params.flags & NEXTGI_HIT_PARAMS_GI_LIGHTING) != 0u;
	uint active_total = min(hit_light_counters.data.marked_hits, hit_light_params.counts0.x);
	uint refl_count = min(hit_light_counters.data.refl_sorted_hits, active_total);
	uint gi_count = min(hit_light_counters.data.gi_sorted_hits, active_total - refl_count);
	uint launch_idx = gl_LaunchIDEXT.x;
	uint sort_idx;
	if (is_gi_pass) {
		if (launch_idx >= gi_count) {
			return;
		}
		sort_idx = refl_count + launch_idx;
	} else {
		if (launch_idx >= refl_count) {
			return;
		}
		sort_idx = launch_idx;
	}

	uint rec_idx = hit_light_sorted_indices.data[sort_idx];
	NextGIHitLightRecord rec = hit_light_records.data[rec_idx];

	ivec2 pixel = ivec2(rec.id_pixel.w & 0xFFFFu, rec.id_pixel.w >> 16u);
	ivec2 out_size = imageSize(hit_light_reflection_out);
	if (pixel.x < 0 || pixel.y < 0 || pixel.x >= out_size.x || pixel.y >= out_size.y) {
		return;
	}

	vec3 cur_origin = rec.origin_t.xyz;
	float mark_t = rec.origin_t.w;
	uint material_key = rec.id_pixel.y >> 16u;
	bool first_translucent = (rec.id_pixel.x & NEXTGI_HL_RECORD_FLAG_TRANSLUCENT) != 0u;
	vec3 ray_dir = nextgi_hl_oct_decode(unpackSnorm2x16(rec.packed_geom.y));
	vec2 cone = unpackHalf2x16(rec.packed_geom.z);
	float resume_dist = uintBitsToFloat(rec.packed_geom.w);
	bool has_translucent = (hit_light_params.counts1.w & NEXTGI_HL_PARAM_FLAG_TRANSLUCENT) != 0u;
	uint max_bounces = clamp(hit_light_params.counts0.z, 1u, 4u);
	float world_tmax = hit_light_params.camera_pos_radius.w;

	// GodotNext: nextgi_hit_lighting_gi (#128). Diffuse GI hits share the raygen and world light grid
	// with 1 shadowed light per hit, replacing SRC radiance in probe_image (bound at slot 52) before filtering.
	if (is_gi_pass) {
		hl_trace_primary(cur_origin, ray_dir, world_tmax, NEXTGI_HL_MASK_GI, material_key, cone);
		uint pflags = payload.shading.z >> 24u;
		vec3 gi_radiance;
		if ((pflags & NEXTGI_HIT_PAYLOAD_HIT) == 0u) {
			gi_radiance = hl_miss_radiance(cur_origin + ray_dir * mark_t, ray_dir);
		} else {
			float hit_t = uintBitsToFloat(payload.hit.x);
			uint hit_custom = payload.hit.w;
			vec3 hit_pos = cur_origin + ray_dir * hit_t;
			float hit_eps = hit_custom < hit_params.record_count ? hit_records.data[hit_custom].origin_offset : 0.005;

			vec4 albedo_alpha = unpackUnorm4x8(payload.shading.x);
			vec3 albedo = albedo_alpha.rgb;
			vec3 normal = nextgi_hit_oct_decode(unpackSnorm2x16(payload.shading.y));
			if (dot(normal, -ray_dir) < 0.0) {
				normal = -normal;
			}
			float roughness = float(payload.shading.z & 0xFFu) / 255.0;
			float metallic = float((payload.shading.z >> 8u) & 0xFFu) / 255.0;
			float ao = float((payload.shading.z >> 16u) & 0xFFu) / 255.0;
			vec3 emission = nextgi_hit_unpack_r11g11b10(payload.shading.w);

			gi_radiance = hl_shade_surface(
					hit_pos,
					-ray_dir,
					albedo,
					normal,
					roughness,
					metallic,
					ao,
					emission,
					hit_custom,
					hit_eps,
					pixel,
					0u,
					roughness < 0.25 && metallic > 0.5,
					NEXTGI_HL_GI_MAX_SHADOWED_LIGHTS,
					true);
		}
		if (any(isnan(gi_radiance)) || any(isinf(gi_radiance))) {
			gi_radiance = vec3(0.0);
		}
		gi_radiance = clamp(gi_radiance, vec3(0.0), vec3(16.0));
		// Store full confidence (1.0) in .a so MODE_CLAMP (run after GI hit lighting) applies the
		// 3-sigma firefly clamp over all probe rays before replacing .a with probe_dist.
		imageStore(hit_light_reflection_out, pixel, vec4(gi_radiance, 1.0));
		uint gi_prev = atomicAdd(hit_light_counters.data.gi_shaded_hits, 1u);
		if (gi_prev == 0xFFFFFFFFu) {
			hit_light_counters.data.sink = gi_prev;
		}
		return;
	}

	uint primary_mask = first_translucent ? (NEXTGI_HL_MASK_GI | NEXTGI_HL_MASK_TRANSLUCENT) : NEXTGI_HL_MASK_GI;

	vec3 accum_radiance = vec3(0.0);
	vec3 throughput = vec3(1.0);
	float first_hit_distance = resume_dist + mark_t;
	vec3 first_hit_world = cur_origin + ray_dir * mark_t;
	bool got_any_hit = false;

	for (uint bounce = 0u; bounce < max_bounces; bounce++) {
		uint translucent_skips = 0u;
		bool segment_done = false;
		bool bounce_continue = false;
		vec3 next_origin = cur_origin;
		vec3 next_dir = ray_dir;
		float seg_remaining = world_tmax;

		for (uint seg = 0u; seg <= NEXTGI_HL_MAX_TRANSLUCENT_SKIPS; seg++) {
			if (bounce == 0u && seg == 0u) {
				hl_trace_primary(cur_origin, ray_dir, seg_remaining, primary_mask, material_key, cone);
			} else {
				uint mask = (has_translucent && translucent_skips < NEXTGI_HL_MAX_TRANSLUCENT_SKIPS)
						? (NEXTGI_HL_MASK_GI | NEXTGI_HL_MASK_TRANSLUCENT)
						: NEXTGI_HL_MASK_GI;
				hl_trace_secondary(cur_origin, ray_dir, seg_remaining, mask, cone);
			}

			uint pflags = payload.shading.z >> 24u;
			if ((pflags & NEXTGI_HIT_PAYLOAD_HIT) == 0u) {
				accum_radiance += throughput * hl_miss_radiance(cur_origin + ray_dir * seg_remaining, ray_dir);
				if (!got_any_hit) {
					first_hit_distance = 65504.0;
				}
				segment_done = true;
				break;
			}

			float hit_t = uintBitsToFloat(payload.hit.x);
			uint hit_custom = payload.hit.w;
			vec3 hit_pos = cur_origin + ray_dir * hit_t;
			float hit_eps = hit_custom < hit_params.record_count ? hit_records.data[hit_custom].origin_offset : 0.005;

			vec4 albedo_alpha = unpackUnorm4x8(payload.shading.x);
			vec3 albedo = albedo_alpha.rgb;
			float opacity = albedo_alpha.a;
			vec3 normal = nextgi_hit_oct_decode(unpackSnorm2x16(payload.shading.y));
			if (dot(normal, -ray_dir) < 0.0) {
				normal = -normal;
			}
			float roughness = float(payload.shading.z & 0xFFu) / 255.0;
			float metallic = float((payload.shading.z >> 8u) & 0xFFu) / 255.0;
			float ao = float((payload.shading.z >> 16u) & 0xFFu) / 255.0;
			vec3 emission = nextgi_hit_unpack_r11g11b10(payload.shading.w);

			bool hit_is_translucent = hit_custom < hit_params.record_count &&
					(hit_records.data[hit_custom].rt_flags & NEXTGI_HL_RT_FLAG_TRANSLUCENT) != 0u;

			if (hit_is_translucent && translucent_skips < NEXTGI_HL_MAX_TRANSLUCENT_SKIPS) {
				vec3 layer_rad = hl_shade_surface(hit_pos, -ray_dir, albedo, normal, roughness, metallic, ao, emission, hit_custom, hit_eps, pixel, bounce, false, NEXTGI_HL_MAX_SHADOWED_LIGHTS, false);
				accum_radiance += throughput * layer_rad * clamp(opacity, 0.0, 1.0);
				throughput *= nextgi_hl_translucent_transmittance(albedo, opacity);
				translucent_skips++;
				uint skip_prev = atomicAdd(hit_light_counters.data.translucent_skips, 1u);
				if (skip_prev == 0xFFFFFFFFu) {
					hit_light_counters.data.sink = skip_prev;
				}
				if (max(throughput.r, max(throughput.g, throughput.b)) < 1e-3) {
					if (!got_any_hit) {
						got_any_hit = true;
						first_hit_distance = resume_dist + hit_t;
						first_hit_world = hit_pos;
					}
					segment_done = true;
					break;
				}
				float step_bias = max(hit_eps, 0.005);
				cur_origin = hit_pos + ray_dir * step_bias;
				seg_remaining = max(seg_remaining - hit_t - step_bias, 0.0);
				cone.x += cone.y * hit_t;
				if (!(seg_remaining > 1e-3)) {
					accum_radiance += throughput * hl_miss_radiance(cur_origin, ray_dir);
					segment_done = true;
					break;
				}
				continue;
			}

			if (!got_any_hit) {
				got_any_hit = true;
				if (bounce == 0u) {
					first_hit_distance = resume_dist + length(hit_pos - rec.origin_t.xyz);
					first_hit_world = hit_pos;
				}
			}

			bool will_bounce = (bounce + 1u < max_bounces) && (roughness < NEXTGI_HL_MIRROR_ROUGHNESS);
			vec3 surf_rad = hl_shade_surface(hit_pos, -ray_dir, albedo, normal, roughness, metallic, ao, emission, hit_custom, hit_eps, pixel, bounce, !will_bounce && roughness < 0.25, NEXTGI_HL_MAX_SHADOWED_LIGHTS, false);
			accum_radiance += throughput * surf_rad;

			if (will_bounce) {
				vec3 f0 = mix(vec3(0.04), albedo, metallic);
				float n_dot_v = max(dot(normal, -ray_dir), 1e-4);
				vec3 fresnel = f0 + (1.0 - f0) * pow(clamp(1.0 - n_dot_v, 0.0, 1.0), 5.0);
				throughput *= fresnel;
				if (max(throughput.r, max(throughput.g, throughput.b)) >= 1e-3) {
					next_dir = reflect(ray_dir, normal);
					next_origin = hit_pos + normal * max(hit_eps, 0.01);
					cone.x += cone.y * hit_t;
					bounce_continue = true;
					uint b_prev = atomicAdd(hit_light_counters.data.bounce_rays, 1u);
					if (b_prev == 0xFFFFFFFFu) {
						hit_light_counters.data.sink = b_prev;
					}
				}
			}
			segment_done = true;
			break;
		}

		if (!bounce_continue || !segment_done) {
			break;
		}
		cur_origin = next_origin;
		ray_dir = next_dir;
	}

	vec3 final_radiance = nextgi_hl_reflection_fog(
			accum_radiance,
			first_hit_world,
			first_hit_distance,
			hit_light_params.fog_params0,
			hit_light_params.fog_params1,
			hit_light_params.fog_light_color);
	if (any(isnan(final_radiance)) || any(isinf(final_radiance))) {
		final_radiance = vec3(0.0);
	}
	final_radiance = clamp(final_radiance, vec3(0.0), vec3(64.0));
	// NextGI resolved this reflection ray (surface hit, WRC, or traced sky miss); keep confidence 1.0 so
	// specular upsampling never dilutes alpha and leaks unoccluded REFLECTION_SOURCE_SKY into dark interiors.
	float confidence = 1.0;
	imageStore(hit_light_reflection_out, pixel, vec4(final_radiance, confidence));
	imageStore(hit_light_hit_distance_out, pixel, vec4(first_hit_distance));
	if ((hit_light_params.counts1.w & NEXTGI_HL_PARAM_FLAG_REFLECT_DEBUG) != 0u) {
		float scaled = first_hit_distance >= 65504.0 ? 1.0 : clamp(log2(1.0 + first_hit_distance) / 8.0, 0.0, 1.0);
		imageStore(hit_light_debug_out, pixel, vec4(vec3(scaled), 1.0));
	}
}

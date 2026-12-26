// GodotNext: ps_swrt_trace (#186). Not a standalone shader.
//
// WRC (D15) handoff and probe lookups, shared by the hardware gather and the
// software trace. With NEXTGI_WRC defined, the includer declares the WRC
// params buffer as nextgi_wrc (camera, sky, origin_spacing, ...) and the
// nextgi_wrc_radiance and nextgi_wrc_visibility samplers.

#ifndef NEXTGI_WRC_SAMPLE_INC_GLSL
#define NEXTGI_WRC_SAMPLE_INC_GLSL

// Set by nextgi_wrc_sample. False means the caller should use the sky.
bool nextgi_wrc_hit_cache = false;
// Chebyshev weight of a cache hit, kept below 1 so a screen or SRC hit stays stronger.
float nextgi_wrc_confidence = 0.0;
// The part of a cache hit's interpolation weight, not of its light, whose probe rays left the scene.
float nextgi_wrc_sky_share = 0.0;
#ifdef NEXTGI_DETAIL_COUNTERS
// GodotNext: timing_attribution (#310). Visibility rays traced inside the last nextgi_wrc_sample call.
uint nextgi_wrc_vis_rays_traced = 0u;
#endif

#ifdef NEXTGI_WRC
// Diffuse handoff distance. Negative means the cache is not valid and the caller keeps its own tmax.
float nextgi_wrc_handoff(vec3 origin) {
	if (nextgi_wrc.camera.w < 0.5) {
		return -1.0;
	}
	float dist = length(origin - nextgi_wrc.camera.xyz);
	float spacing = 1.0;
	if (dist > 8.0) {
		spacing = 2.0;
	}
	if (dist > 16.0) {
		spacing = 4.0;
	}
	if (dist > 32.0) {
		spacing = 8.0;
	}
	return 1.5 * spacing;
}

// Whether p has probes of the coarsest level on every side (next_gi_wrc.h: nextgi_wrc_covers()).
// nextgi_wrc_sample() still returns data up to one cell further out, from the probes on one side only.
bool nextgi_wrc_covers(vec3 p) {
	vec3 local = (p - floor(nextgi_wrc.origin_spacing.xyz / 8.0) * 8.0) / 8.0 + vec3(7.5);
	return all(greaterThanEqual(local, vec3(0.0))) && all(lessThanEqual(local, vec3(15.0)));
}

// The handoff for a ray that will trace p_scale times that distance. A ray that would end outside the
// cache has nothing to hand off to: it returns -1 as for an invalid cache, so the caller traces its own
// tmax. Otherwise everything past the end of that short ray would count as open sky.
// The software tier keeps the short ray: it has no light for a hit that far away, only black.
float nextgi_wrc_handoff(vec3 origin, vec3 direction, float p_scale) {
	float handoff = nextgi_wrc_handoff(origin);
#ifndef NEXTGI_TRACE_SDF
	if (handoff > 0.0 && !nextgi_wrc_covers(origin + direction * (handoff * p_scale))) {
		return -1.0;
	}
#endif
	return handoff;
}

vec2 nextgi_wrc_oct_uv(vec3 direction) {
	vec3 d = normalize(direction);
	float sum = abs(d.x) + abs(d.y) + abs(d.z);
	vec2 oct = d.xy / max(sum, 0.0001);
	if (d.z < 0.0) {
		vec2 s = vec2(oct.x >= 0.0 ? 1.0 : -1.0, oct.y >= 0.0 ? 1.0 : -1.0);
		vec2 flipped = (vec2(1.0) - abs(oct.yx)) * s;
		oct = flipped;
	}
	return oct * 0.5 + 0.5;
}

// Trilinear sample of the 8 probes around p, weighted by exact wall visibility (HWRT) and
// Chebyshev moments from the probe visibility atlas.
vec3 nextgi_wrc_sample(vec3 p, vec3 dir) {
	nextgi_wrc_hit_cache = false;
	nextgi_wrc_confidence = 0.0;
	nextgi_wrc_sky_share = 0.0;
#ifdef NEXTGI_DETAIL_COUNTERS
	nextgi_wrc_vis_rays_traced = 0u;
#endif
	if (nextgi_wrc.camera.w < 0.5) {
		return vec3(0.0);
	}
	// Select the finest clipmap level whose snapped [0..15] probe grid encloses p, avoiding
	// spherical-distance vs snapped-box dead zones where all 8 probes fall out of bounds.
	uint level = 3u;
	float spacing = 8.0;
	vec3 level_origin = floor(nextgi_wrc.origin_spacing.xyz / 8.0) * 8.0;
	vec3 local = (p - level_origin) / 8.0 + vec3(7.5);
	for (uint l = 0u; l < 4u; l++) {
		float s = float(1u << l);
		vec3 lo = floor(nextgi_wrc.origin_spacing.xyz / s) * s;
		vec3 lc = (p - lo) / s + vec3(7.5);
		if (all(greaterThanEqual(lc, vec3(0.0))) && all(lessThanEqual(lc, vec3(15.0)))) {
			level = l;
			spacing = s;
			level_origin = lo;
			local = lc;
			break;
		}
	}
	ivec3 origin_cell = ivec3(floor(nextgi_wrc.origin_spacing.xyz / spacing));
	vec3 base = floor(local);
	vec3 frac = local - base;
	vec2 oct = nextgi_wrc_oct_uv(dir);
	vec3 accum = vec3(0.0);
	float weight_sum = 0.0;
	float sky_weight = 0.0;
	float max_vis = 0.0;
	bool any_probe_in_bounds = false;
#ifdef NEXTGI_TLAS
	// GodotNext: nextgi_wrc_vis_part_b (#311). Trace one first-hit visibility ray toward the
	// highest-trilinear-weight probe first. When unobstructed, keep that probe at full weight and
	// filter the other 7 probes with the free Chebyshev visibility moments (preventing thin-wall
	// leaks without 7 extra rays or open-room false occlusion). When the primary probe is blocked,
	// fall back to exact HWRT wall-visibility rays on the remaining 7 probes.
	ivec3 best_offset = ivec3(greaterThanEqual(frac, vec3(0.5)));
	uint best_i = uint(best_offset.x) | (uint(best_offset.y) << 1u) | (uint(best_offset.z) << 2u);
	ivec3 best_cell = ivec3(base) + best_offset;
	bool primary_tested = false;
	bool primary_clear = false;
	if (all(greaterThanEqual(best_cell, ivec3(0))) && all(lessThan(best_cell, ivec3(16)))) {
		vec3 best_pos = level_origin + (vec3(best_cell) - vec3(7.5)) * spacing;
		bool best_valid = true;
#ifdef NEXTGI_WRC_OFFSET_TEX
		ivec3 best_slot = (origin_cell + best_cell) & ivec3(15);
		vec4 best_off = texelFetch(NEXTGI_WRC_OFFSET_TEX, ivec3(best_slot.xy, best_slot.z + int(level) * 16), 0);
		if (best_off.w < 0.5 || best_off.w > 1.5) {
			best_valid = false;
		} else {
			best_pos += best_off.xyz;
		}
#endif
		primary_tested = true;
		if (!best_valid) {
			primary_clear = false;
		} else {
			vec3 best_to_p = p - best_pos;
			float best_dist = length(best_to_p);
			if (best_dist <= 0.02) {
				primary_clear = true;
			} else {
#ifdef NEXTGI_DETAIL_COUNTERS
				nextgi_wrc_vis_rays_traced++;
#endif
				primary_clear = !nextgi_trace_occluded(p, 0.0, -best_to_p / best_dist, best_dist - 0.01);
			}
		}
	}
#endif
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
#ifdef NEXTGI_WRC_OFFSET_TEX
		vec4 probe_off = texelFetch(NEXTGI_WRC_OFFSET_TEX, ivec3(slot.xy, slot.z + int(level) * 16), 0);
		if (probe_off.w < 0.5 || probe_off.w > 1.5) {
			continue;
		}
		probe_pos += probe_off.xyz;
#endif
		vec3 to_p = p - probe_pos;
		float dist_to_p = length(to_p);
		float chebyshev = 1.0;
		if (dist_to_p > 1e-4) {
#ifdef NEXTGI_TLAS
			if (i == best_i && primary_tested) {
				chebyshev = primary_clear ? 1.0 : 0.0;
			} else if (primary_clear) {
				vec2 vis_oct = nextgi_wrc_oct_uv(to_p / dist_to_p);
				ivec2 vis_local = clamp(ivec2(vis_oct * 8.0), ivec2(0), ivec2(7));
				vec2 moments = texelFetch(nextgi_wrc_visibility, ivec2(tile) * 8 + vis_local, 0).rg;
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
				nextgi_wrc_vis_rays_traced++;
#endif
				if (nextgi_trace_occluded(p, 0.0, -to_p / dist_to_p, dist_to_p - 0.01)) {
					chebyshev = 0.0;
				}
			}
#else
			vec2 vis_oct = nextgi_wrc_oct_uv(to_p / dist_to_p);
			ivec2 vis_local = clamp(ivec2(vis_oct * 8.0), ivec2(0), ivec2(7));
			vec2 moments = texelFetch(nextgi_wrc_visibility, ivec2(tile) * 8 + vis_local, 0).rg;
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
#endif
		}
		if (chebyshev <= 0.0) {
			continue;
		}
		// Probe 8x8 octahedral interior spans [tile*10 + 1, tile*10 + 9); oct in [0, 1] maps texel centers directly.
		vec2 uv = (vec2(tile) * 10.0 + vec2(1.0) + oct * 8.0) / vec2(1280.0);
		vec3 radiance = textureLod(nextgi_wrc_radiance, uv, 0.0).rgb;
		max_vis = max(max_vis, chebyshev);
		vec3 trilinear = mix(vec3(1.0) - frac, frac, vec3(offset));
		float weight = trilinear.x * trilinear.y * trilinear.z * chebyshev;
		accum += radiance * weight;
		weight_sum += weight;
		// The visibility atlas holds the distance that the probe's ray went, and 0 for a ray that hit nothing.
		if (texelFetch(nextgi_wrc_visibility, ivec2(tile) * 8 + clamp(ivec2(oct * 8.0), ivec2(0), ivec2(7)), 0).r <= 0.0) {
			sky_weight += weight;
		}
	}
	if (!any_probe_in_bounds) {
		return vec3(0.0);
	}
	if (weight_sum <= 0.0) {
		// All surrounding probes are occluded behind walls: treat as enclosed dark cache hit, not open sky.
		nextgi_wrc_hit_cache = true;
		nextgi_wrc_confidence = 0.99;
		return vec3(0.0);
	}
	nextgi_wrc_hit_cache = true;
	nextgi_wrc_confidence = 0.99;
	nextgi_wrc_sky_share = sky_weight / weight_sum;
	return accum / weight_sum;
}
#endif // NEXTGI_WRC

#endif // NEXTGI_WRC_SAMPLE_INC_GLSL

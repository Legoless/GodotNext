/**************************************************************************/
/*  vsm_smrt_inc.glsl                                                     */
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

// GodotNext: vsm_projection (#222, plan §21.3 contract S6). Virtual Shadow Map projection with Shadow Map
// Ray Tracing (SMRT) for the Forward+ light loop: vsm_shadow_directional() and vsm_shadow_local() replace
// the shadow atlas samplers for lights whose LightData vsm_flags carry VSM_LIGHT_FLAGS_SAMPLE.
//
// R rays leave the receiver toward points of the light (a directional light's disk of its angular size, a
// spot or omni light's disk of radius LIGHT_PARAM_SIZE across the direction to the light, an area light's
// rectangle). Each ray is marched in S steps through the map at the receiver's mip, from a first step
// VSM_SMRT_FIRST_STEP_TEXELS texels above the receiver to the point where it has moved VSM_SMRT_MAX_TEXELS
// texels across the map (geometric spacing, jittered per ray). A directional ray starts 0.75 texel-heights above
// the receiver (clamped to first_height..last_height). A step behind the stored depth occludes its ray. For a directional light the surface must also be
// above the receiver's plane, and the ray must pass it inside the texel, or halfway to the next step at most;
// the shadow factor is the share of rays that reach the light. R = 0, or a light without size, takes one 2 x 2
// filtered tap. The receiver reads the page the marking pass requested for it (the same level, face and mip) and
// falls back to coarser mips and levels. In the band before a directional level's border the marking pass requests
// two levels, and p_level_noise (0 to 1, not the rays' noise) picks one of them per receiver
// (vsm_clipmap_level_share()). A sample with no page at all is lit, unless a directional ray was behind
// a surface before it. With Prefiltered Distant on (VSMProjectionParams misc.x), receivers in a directional
// light's last VSM_PREFILTERED_DISTANT_LEVELS levels take vsm_prefiltered_distant() instead.
//
// RendererVirtualShadowMapStorage::shadow_directional() and shadow_local() are the CPU models; keep them in
// step. Include after vsm_mark_inc.glsl, vsm_page_table_inc.glsl and vsm_raster_inc.glsl. The including
// shader declares vsm_page_table, vsm_maps (VSMMapData data[]), vsm_map_state (uint data[]), vsm_projection
// (VSMProjectionParams data), vsm_pool_tex (utexture2DArray), vsm_blue_noise (texture2D) and the
// SAMPLER_NEAREST_CLAMP sampler.

// #54's blue-noise tile (nextgi_blue_noise_sample()), offset by the R2 sequence of the frame.
vec2 vsm_blue_noise_sample(uvec2 p_pixel, float p_frame) {
	vec2 offset = fract(vec2(float(uint(p_frame))) * vec2(0.7548776662, 0.5698402910)) * 64.0;
	ivec2 coord = (ivec2(p_pixel) + ivec2(offset)) & ivec2(63);
	return texelFetch(sampler2D(vsm_blue_noise, SAMPLER_NEAREST_CLAMP), coord, 0).rg;
}

// RendererVirtualShadowMapStorage::smrt_disk().
vec2 vsm_smrt_disk(uint p_ray, uint p_rays, vec2 p_noise) {
	float count = float(max(p_rays, 1u));
	float radius = sqrt(min((float(p_ray) + p_noise.x) / count, 1.0));
	float turn = float(p_ray) * 0.618034 + p_noise.y;
	turn = turn - floor(turn);
	float angle = 6.2831853 * turn;
	return vec2(cos(angle) * radius, sin(angle) * radius);
}

// RendererVirtualShadowMapStorage::smrt_square().
vec2 vsm_smrt_square(uint p_ray, uint p_rays, vec2 p_noise) {
	float count = float(max(p_rays, 1u));
	float u = (float(p_ray) + p_noise.x) / count;
	u = u - floor(u);
	float v = float(p_ray) * 0.618034 + p_noise.y;
	v = v - floor(v);
	return vec2(u - 0.5, v - 0.5);
}

// RendererVirtualShadowMapStorage::smrt_jitter().
float vsm_smrt_jitter(uint p_ray, vec2 p_noise) {
	float jitter = (p_noise.x + p_noise.y) * 0.5 + float(p_ray) * 0.754878;
	return jitter - floor(jitter);
}

// RendererVirtualShadowMapStorage::smrt_step().
float vsm_smrt_step(uint p_step, uint p_steps, float p_jitter, float p_first, float p_last) {
	float t = (float(p_step) + p_jitter) / float(max(p_steps, 1u));
	if (!(p_last > p_first) || !(p_first > 0.0)) {
		return p_first;
	}
	return p_first * pow(p_last / p_first, t);
}

// RendererVirtualShadowMapStorage::smrt_step_local().
float vsm_smrt_step_local(uint p_step, uint p_steps, float p_jitter, float p_first, float p_last) {
	float t = (float(p_step) + p_jitter) / float(max(p_steps, 1u));
	if (!(p_last > p_first) || !(p_first > 0.0)) {
		return p_first;
	}
	return p_first + (p_last - p_first) * (t * t);
}

// The bias this view marked its pages with. The allocation after it may have raised the map's bias, for the next view.
uint vsm_projection_overflow_bias(uint p_map) {
	return vsm_map_state.data[VSM_MAP_STATE_BIAS * vsm_projection.data.counts.x + p_map] >> VSM_OVERFLOW_BIAS_MARKED_SHIFT;
}

// RendererVirtualShadowMapStorage::clipmap_projection_select(): one of the marking pass's fine requests.
bool vsm_clipmap_projection_select(uint p_first, uint p_count, uint p_light_flags, ivec2 p_texel0, float p_footprint, float p_level_noise, out uint r_level, out uint r_mip) {
	uint table_maps = vsm_projection.data.counts.x;
	// GodotNext: vsm_settings_debug (#221) / vsm_local_lights (#216). Plus the light's moving bias (level 0)
	// and per-light resolution bias, as the marking pass.
	int map_bias = p_first < table_maps ? vsm_maps.data[p_first].lod_bias : 0;
	int res_int_bias;
	float res_scale;
	vsm_resolution_bias_parts(p_light_flags, res_int_bias, res_scale);
	int level_mip = vsm_clipmap_level_mip(p_footprint * res_scale, vsm_projection.data.bias.x + map_bias + res_int_bias);
	r_level = 0u;
	r_mip = 0u;
	for (uint level = 0u; level < p_count; level++) {
		uint map = p_first + level;
		if (map >= table_maps) {
			break;
		}
		ivec2 origin = vsm_maps.data[map].origin;
		ivec2 level_texel = p_texel0 >> int(level);
		if (!vsm_clipmap_in_window(origin, level_texel, 0u)) {
			continue;
		}
		uint mip = min(vsm_biased_mip(level_mip - int(level), 0) + vsm_projection_overflow_bias(map), VSM_MIP_COUNT - 1u);
		if (level + 1u == p_count) {
			while (mip > 0u && !vsm_clipmap_in_window(origin, level_texel, mip)) {
				mip--;
			}
		} else if (!vsm_clipmap_in_window(origin, level_texel, mip)) {
			continue;
		}
		float share = level + 1u < p_count && level_mip <= int(level) ? vsm_clipmap_level_share(origin, vsm_maps.data[map].row3.xy, level_texel, mip) : 1.0;
		if (share < 1.0 && !(p_level_noise < share)) {
			continue;
		}
		r_level = level;
		r_mip = mip;
		return true;
	}
	return false;
}

// RendererVirtualShadowMapStorage::clipmap_sample_level().
VSMLookup vsm_clipmap_sample_level(uint p_first, uint p_count, ivec2 p_texel0, uint p_level, uint p_mip, out uint r_level) {
	uint table_maps = vsm_projection.data.counts.x;
	r_level = p_level;
	for (uint level = p_level; level < p_count; level++) {
		uint map = p_first + level;
		if (map >= table_maps) {
			break;
		}
		uint mip = uint(max(int(p_mip) - int(level - p_level), 0));
		VSMLookup result = vsm_lookup_clipmap(table_maps, map, vsm_maps.data[map].origin, p_texel0 >> int(level), mip);
		if (result.valid) {
			r_level = level;
			return result;
		}
	}
	return vsm_lookup_miss();
}

// RendererVirtualShadowMapStorage::clipmap_receiver_page(): the page a receiver reads for the level and mip that
// vsm_clipmap_projection_select() picked, or an invalid one.
VSMLookup vsm_clipmap_receiver_page(uint p_first, uint p_count, uint p_light_flags, ivec2 p_texel0, float p_footprint, uint p_level, uint p_mip, out uint r_level) {
	VSMLookup result = vsm_clipmap_sample_level(p_first, p_count, p_texel0, p_level, p_mip, r_level);
	if (!result.valid || r_level + result.mip > p_level + p_mip) {
		// The picked page is missing (overflow, or a deferred draw). In a level's band the marking pass requested the
		// other level's page too: noise 0 and 1 give both levels there, and the picked one twice elsewhere.
		for (uint pick = 0u; pick < 2u; pick++) {
			uint level;
			uint mip;
			if (!vsm_clipmap_projection_select(p_first, p_count, p_light_flags, p_texel0, p_footprint, float(pick), level, mip) || level == p_level) {
				continue;
			}
			VSMLookup other = vsm_lookup_clipmap(vsm_projection.data.counts.x, p_first + level, vsm_maps.data[p_first + level].origin, p_texel0 >> int(level), mip);
			if (other.valid && (!result.valid || level + other.mip < r_level + result.mip)) {
				result = other;
				r_level = level;
			}
		}
	}
	return result;
}

bool vsm_smrt_clipmap_depth(uint p_first, uint p_count, vec2 p_t, uint p_level, uint p_mip, out float r_stored, out float r_texel) {
	uint table_maps = vsm_projection.data.counts.x;
	ivec2 texel0 = ivec2(clamp(floor(p_t), vec2(-1073741824.0), vec2(1073741824.0)));
	uint level;
	VSMLookup result = vsm_clipmap_sample_level(p_first, p_count, texel0, p_level, p_mip, level);
	// _smrt_clipmap_depth(): a tap across the inner edge may only have
	// fine resident depth on the adjacent clipmap level.
	if (p_level > 0u && p_level < p_count && (!result.valid || level + result.mip > p_level + p_mip)) {
		uint finer = p_level - 1u;
		uint map = p_first + finer;
		if (map < table_maps) {
			VSMLookup neighbor = vsm_lookup_clipmap(table_maps, map, vsm_maps.data[map].origin, texel0 >> int(finer), p_mip);
			if (neighbor.valid && (!result.valid || finer + neighbor.mip < level + result.mip)) {
				result = neighbor;
				level = finer;
			}
		}
	}
	// Past this level's border the pixels request the next level only: its page before a coarse mip of this level.
	uint next_mip = p_mip > 0u ? p_mip - 1u : 0u;
	if (result.valid && p_level + 1u < p_count && level + result.mip > p_level + 1u + next_mip && p_first + p_level + 1u < table_maps) {
		uint map = p_first + p_level + 1u;
		if (vsm_clipmap_level_share(vsm_maps.data[map - 1u].origin, vsm_maps.data[map - 1u].row3.xy, texel0 >> int(p_level), p_mip) < 1.0) {
			// Its page is at a finer mip if fewer of its pages overflowed, but no finer than its own bias. A page below that
			// is left from an earlier frame.
			VSMLookup neighbor = vsm_lookup_clipmap(table_maps, map, vsm_maps.data[map].origin, texel0 >> int(p_level + 1u), vsm_projection_overflow_bias(map));
			if (neighbor.valid && p_level + 1u + neighbor.mip < level + result.mip) {
				result = neighbor;
				level = p_level + 1u;
			}
		}
	}
	if (!result.valid) {
		return false;
	}
	r_texel = exp2(float(int(level + result.mip) + VSM_CLIPMAP_TEXEL0_EXPONENT));
	r_stored = vsm_pool_depth(result.texel);
	return true;
}

// _smrt_clipmap_occluded(): whether level 0 texel position p_t lies behind the stored depth.
bool vsm_smrt_clipmap_occluded(uint p_first, uint p_count, vec2 p_t, float p_depth, uint p_level, uint p_mip) {
	float stored;
	float texel;
	if (!vsm_smrt_clipmap_depth(p_first, p_count, p_t, p_level, p_mip, stored, texel)) {
		return false;
	}
	return stored < p_depth - texel * VSM_SMRT_DEPTH_BIAS_TEXELS;
}

// Prefiltered Distant (RendererVirtualShadowMapStorage::prefiltered_distant()): a moments filter over the
// VSM_PREFILTERED_DISTANT_TAPS^2 texels around level 0 texel position p_t at p_level and p_mip.
float vsm_prefiltered_distant(uint p_first, uint p_count, vec2 p_t, float p_depth, uint p_level, uint p_mip) {
	float scale = exp2(float(p_level + p_mip));
	float texel = exp2(float(int(p_level + p_mip) + VSM_CLIPMAP_TEXEL0_EXPONENT));
	vec2 grid = p_t / scale - vec2(0.5);
	float half_block = float(VSM_PREFILTERED_DISTANT_TAPS / 2u - 1u);
	vec2 base = floor(grid) - vec2(half_block);
	float sum = 0.0;
	float sum_squares = 0.0;
	float farthest_delta = -1.0e30;
	uint stored_count = 0u;
	for (uint y = 0u; y < VSM_PREFILTERED_DISTANT_TAPS; y++) {
		for (uint x = 0u; x < VSM_PREFILTERED_DISTANT_TAPS; x++) {
			vec2 sample_t = (base + vec2(float(x) + 0.5, float(y) + 0.5)) * scale;
			ivec2 texel0 = ivec2(clamp(floor(sample_t), vec2(-1073741824.0), vec2(1073741824.0)));
			uint found_level;
			VSMLookup result = vsm_clipmap_sample_level(p_first, p_count, texel0, p_level, p_mip, found_level);
			if (!result.valid) {
				continue;
			}
			float stored = vsm_pool_depth(result.texel);
			if (!(stored < 1.0e30)) {
				continue;
			}
			// Center around p_depth before squaring to avoid float32 cancellation on far clipmap levels.
			float delta = stored - p_depth;
			sum += delta;
			sum_squares += delta * delta;
			farthest_delta = max(farthest_delta, delta);
			stored_count++;
		}
	}
	if (stored_count == 0u) {
		return 1.0;
	}
	float coverage = float(stored_count) / float(VSM_PREFILTERED_DISTANT_TAPS * VSM_PREFILTERED_DISTANT_TAPS);
	float mean_delta = sum / float(stored_count);
	float min_variance = texel * VSM_PREFILTERED_DISTANT_MIN_VARIANCE_TEXELS * texel * VSM_PREFILTERED_DISTANT_MIN_VARIANCE_TEXELS;
	float variance = max(sum_squares / float(stored_count) - mean_delta * mean_delta, min_variance);
	float d = -texel * VSM_SMRT_DEPTH_BIAS_TEXELS - mean_delta;
	float lit = 1.0;
	if (d > 0.0) {
		lit = variance / (variance + d * d);
		lit = clamp((lit - VSM_PREFILTERED_DISTANT_BLEED) / (1.0 - VSM_PREFILTERED_DISTANT_BLEED), 0.0, 1.0);
		// Fade out the variance bound one texel beyond the last biased blocker.
		lit = min(lit, clamp(1.0 + VSM_SMRT_DEPTH_BIAS_TEXELS + farthest_delta / texel, 0.0, 1.0));
	}
	return (1.0 - coverage) + coverage * lit;
}

// GodotNext: #319 Steps 2-4. Reusable directional SMRT state for both the tile-classified shadow-mask
// compute pass (vsm_shadow_mask.glsl) and inline fallback paths.
struct VSMDirSMRTState {
	uint first;
	uint count;
	uint level;
	uint mip;
	uint rays;
	uint steps;
	float texel;
	float scale;
	float texels_per_meter;
	float depth;
	float depth_bias_scale;
	float first_height;
	float level_extent;
	float tan_half_angle;
	float sub_scale;
	float sub_width; // The start jitter's width in texels.
	float light; // The share of the rays' light that a triangle facing away from the sun keeps.
	float facet_offset; // The normal offset of vsm_smrt_dir_facet().
	vec2 t;
	vec2 rp_slope;
	vec2 sub_noise;
};

// Horizon extension A added to dot(N, L) by light_compute() for finite-size directional
// (angular diameter -> tan(d/2)) and spherical omni/spot lights so grazing receivers with
// -A < dot(N, L) <= 0 keep their direct lighting and SMRT shadow visibility (#319).
float vsm_dir_horizon_offset(float p_tan_half_angle) {
	float t = max(p_tan_half_angle, 0.0);
	float t2 = t * t;
	return (2.0 * t2) / (1.0 + t2);
}

float vsm_local_horizon_offset(float p_radius, float p_distance) {
	float r = max(p_radius, 0.0);
	if (r <= 0.0) {
		return 0.0;
	}
	float t = r / max(p_distance, 0.001);
	return max(1.0 - inversesqrt(1.0 + t * t), 0.0);
}

// Prepares directional SMRT state. Returns true if SMRT ray marching is required (r_state valid);
// returns false when resolved immediately into r_immediate (unmapped, facing away, prefiltered distant, or 2x2 tap).
// p_bias_scale tightens normal bias and first-step height when a preceding screen-space receiver trace
// verified an unoccluded segment away from the receiver (smart shadow bias).
bool vsm_smrt_dir_prepare_ex(uint p_map_base, uint p_light_flags, vec3 p_world, vec3 p_normal, float p_tan_half_angle, float p_view_depth, vec2 p_noise, float p_level_noise, bool p_skip_backface, float p_bias_scale, out VSMDirSMRTState r_state, out float r_immediate) {
	r_immediate = 1.0;
	uint table_maps = vsm_projection.data.counts.x;
	uint count = (p_light_flags >> VSM_LIGHT_FLAGS_COUNT_SHIFT) & VSM_LIGHT_FLAGS_COUNT_MASK;
	uint first = vsm_light_map(p_map_base, p_light_flags, 0u);
	if (first >= table_maps || vsm_maps.data[first].kind != VSM_MAP_KIND_DIRECTIONAL) {
		return false;
	}
	VSMMapData level0 = vsm_maps.data[first];
	// Row 2 is minus the light's Z axis: the light shines along it, and the light lies along -row 2.
	vec3 toward = -level0.row2.xyz;
	float n_dot_l = clamp(dot(p_normal, toward), -1.0, 1.0);
	ivec2 initial_texel0 = vsm_clipmap_texel0(level0, p_world);
	float footprint = p_view_depth * vsm_projection.data.footprint.x + vsm_projection.data.footprint.y;
	uint level;
	uint mip;
	if (!vsm_clipmap_projection_select(first, count, p_light_flags, initial_texel0, footprint, p_level_noise, level, mip)) {
		return false;
	}
	if (p_skip_backface && n_dot_l + vsm_dir_horizon_offset(p_tan_half_angle) <= 0.0) {
		r_immediate = 0.0;
		return false;
	}
	// GodotNext: vsm_fog_translucency (#215). Resolve the resident page first so normal bias, PCF spacing
	// and SMRT reach scale to the actual resident mip (e.g. coarse pages under translucent SMRT or overflow).
	uint resident_level;
	VSMLookup probe = vsm_clipmap_receiver_page(first, count, p_light_flags, initial_texel0, footprint, level, mip, resident_level);
	if (!probe.valid) {
		return false;
	}
	level = resident_level;
	mip = probe.mip;
	float bias_scale = clamp(p_bias_scale, 0.25, 1.0);
	float texel = exp2(float(int(level + mip) + VSM_CLIPMAP_TEXEL0_EXPONENT));
	float offset = texel * VSM_SMRT_DIRECTIONAL_NORMAL_BIAS_TEXELS * bias_scale * sqrt(max(1.0 - n_dot_l * n_dot_l, 0.0));
	vec3 receiver = p_world + p_normal * offset;
	vec2 t = vec2(vsm_row(level0.row0, receiver), vsm_row(level0.row1, receiver));
	float depth = vsm_row(level0.row2, receiver);
	float texels_per_meter = exp2(float(-VSM_CLIPMAP_TEXEL0_EXPONENT));
	float scale = exp2(float(level + mip));
	// Receiver tangent-plane depth slope per meter along the clipmap's X and Y axes.
	vec3 lx = level0.row0.xyz * level0.texel_scale;
	vec3 ly = level0.row1.xyz * level0.texel_scale;
	float inv_ndl = n_dot_l > 0.0 ? (1.0 / max(n_dot_l, 0.4 / VSM_SMRT_DIRECTIONAL_MAX_SLOPE)) : 0.0;
	vec2 rp_slope = clamp(vec2(dot(p_normal, lx), dot(p_normal, ly)) * inv_ndl, vec2(-VSM_SMRT_DIRECTIONAL_MAX_SLOPE), vec2(VSM_SMRT_DIRECTIONAL_MAX_SLOPE));

	if (vsm_projection.data.misc.x != 0u && count > VSM_PREFILTERED_DISTANT_LEVELS && level + VSM_PREFILTERED_DISTANT_LEVELS >= count) {
		r_immediate = vsm_prefiltered_distant(first, count, t, depth, level, mip);
		return false;
	}
	uint rays = min(vsm_projection.data.counts.z, VSM_SMRT_MAX_RAYS);
	if (rays == 0u || !(p_tan_half_angle > 0.0)) {
		// One 2 x 2 filtered tap on the sampled level and mip with uphill receiver-plane depth projection.
		vec2 grid = t / scale - vec2(0.5);
		vec2 base = floor(grid);
		vec2 f = grid - base;
		float lit = 0.0;
		for (uint corner = 0u; corner < 4u; corner++) {
			vec2 corner_offset = vec2(float(corner & 1u), float(corner >> 1u));
			vec2 sample_t = (base + corner_offset + vec2(0.5)) * scale;
			vec2 delta_tx = (sample_t - t) / scale;
			float corner_depth = depth + min(dot(rp_slope, delta_tx), 0.0) * texel;
			float weight = ((corner & 1u) != 0u ? f.x : 1.0 - f.x) * ((corner >> 1u) != 0u ? f.y : 1.0 - f.y);
			float stored;
			float sample_texel;
			bool occluded = vsm_smrt_clipmap_depth(first, count, sample_t, level, mip, stored, sample_texel) && (stored < corner_depth - sample_texel * VSM_SMRT_DEPTH_BIAS_TEXELS);
			lit += occluded ? 0.0 : weight;
		}
		r_immediate = lit;
		return false;
	}

	r_state.first = first;
	r_state.count = count;
	r_state.level = level;
	r_state.mip = mip;
	r_state.rays = rays;
	r_state.steps = clamp(vsm_projection.data.counts.w, 1u, VSM_SMRT_MAX_STEPS);
	r_state.texel = texel;
	r_state.scale = scale;
	r_state.texels_per_meter = texels_per_meter;
	r_state.depth = depth;
	r_state.depth_bias_scale = mix(1.0, bias_scale, 0.5);
	r_state.first_height = texel * VSM_SMRT_FIRST_STEP_TEXELS * bias_scale;
	r_state.level_extent = VSM_CLIPMAP_LEVEL0_EXTENT * scale;
	r_state.tan_half_angle = p_tan_half_angle;
	r_state.sub_scale = clamp((n_dot_l - 0.15) * 2.5, 0.0, 1.0);
	r_state.sub_width = 1.0;
	r_state.light = 1.0;
	r_state.facet_offset = 0.0;
	r_state.t = t;
	r_state.rp_slope = rp_slope;
	r_state.sub_noise = fract(p_noise + vec2(0.381966, 0.754878));
	return true;
}

// How much of the wide jitter, the smaller offset and the nearby normal applies: none where a texel is no larger than a
// pixel, all from two pixels on. Finer texels show no teeth, and these would only make the edges between the triangles
// harder. vsm_smrt_facet_light() applies at every size, only later at a share of 0.
float vsm_smrt_facet_texel_share(float p_texel, float p_footprint) {
	return clamp(p_texel / max(p_footprint, 1.0e-6) - 1.0, 0.0, 1.0);
}

// Moves a prepared state onto the plane of a real triangle (p_normal), for a caller that knows it: the mask pass. A smooth
// surface made of triangles has some that face away from the sun among others that do not. Those have no receiver plane:
// the whole start jitter, a wider one, spreads their shadow map texels, and half the normal offset stops them from being
// lifted over their own shadow. p_share is how much of this applies. At 0, and on a triangle whose N.L is
// VSM_SMRT_FACET_NDL_MAX or more, only the normal can differ from the prepared one.
void vsm_smrt_dir_facet(inout VSMDirSMRTState r_state, vec3 p_world, vec3 p_normal, float p_share, float p_bias_scale) {
	VSMMapData level0 = vsm_maps.data[r_state.first];
	float n_dot_l = clamp(dot(p_normal, -level0.row2.xyz), -1.0, 1.0);
	float share = p_share * (1.0 - clamp((n_dot_l - VSM_SMRT_FACET_NDL_MIN) / (VSM_SMRT_FACET_NDL_MAX - VSM_SMRT_FACET_NDL_MIN), 0.0, 1.0));
	float offset = r_state.texel * VSM_SMRT_DIRECTIONAL_NORMAL_BIAS_TEXELS * mix(1.0, VSM_SMRT_FACET_NORMAL_BIAS_SCALE, share) * clamp(p_bias_scale, 0.25, 1.0) * sqrt(max(1.0 - n_dot_l * n_dot_l, 0.0));
	vec3 receiver = p_world + p_normal * offset;
	r_state.t = vec2(vsm_row(level0.row0, receiver), vsm_row(level0.row1, receiver));
	r_state.depth = vsm_row(level0.row2, receiver);
	r_state.facet_offset = offset;
	float inv_ndl = n_dot_l > 0.0 ? (1.0 / max(n_dot_l, 0.4 / VSM_SMRT_DIRECTIONAL_MAX_SLOPE)) : 0.0;
	r_state.rp_slope = clamp(vec2(dot(p_normal, level0.row0.xyz), dot(p_normal, level0.row1.xyz)) * level0.texel_scale * inv_ndl, vec2(-VSM_SMRT_DIRECTIONAL_MAX_SLOPE), vec2(VSM_SMRT_DIRECTIONAL_MAX_SLOPE));
	r_state.sub_scale = n_dot_l > 0.0 ? clamp((n_dot_l - 0.15) * 2.5, 0.0, 1.0) : p_share;
	r_state.sub_width = mix(1.0, VSM_SMRT_FACET_JITTER_TEXELS, share);
}

// Whether the map holds the surface of a triangle that faces away from the sun, or something above it. Not so for an object
// that casts no shadow, which must keep its light: what the texel shows then lies more than a texel behind the triangle's
// plane. At a solid object's outline as the sun sees it, the texel can show what lies behind, so the second look is
// VSM_SMRT_FACET_INWARD_TEXELS toward the object's middle, where its lit side is above the triangle.
bool vsm_smrt_facet_in_map(VSMDirSMRTState p_state, vec3 p_normal, float p_n_dot_l) {
	VSMMapData level0 = vsm_maps.data[p_state.first];
	vec2 outward = vec2(dot(p_normal, level0.row0.xyz), dot(p_normal, level0.row1.xyz)) * level0.texel_scale;
	float stored;
	float stored_texel;
	if (vsm_smrt_clipmap_depth(p_state.first, p_state.count, p_state.t, p_state.level, p_state.mip, stored, stored_texel)) {
		vec2 to_center = (vec2(0.5) - fract(p_state.t / (stored_texel * p_state.texels_per_meter))) * stored_texel;
		float plane = p_state.depth + (dot(outward, to_center) + p_state.facet_offset) / min(p_n_dot_l, -0.05); // Not lifted.
		if (stored < max(p_state.depth, plane + stored_texel)) {
			return true;
		}
	}
	vec2 inward = p_state.t - outward * (VSM_SMRT_FACET_INWARD_TEXELS * p_state.scale / max(length(outward), 1.0e-6));
	return vsm_smrt_clipmap_depth(p_state.first, p_state.count, inward, p_state.level, p_state.mip, stored, stored_texel) && stored < p_state.depth;
}

// The sun a triangle that faces away from it still gets, after vsm_smrt_dir_facet(): none from an N.L of
// VSM_SMRT_FACET_DARK_NDL on. The map lets light through there, more the further the triangle turns, and its shading normal
// need not face away: a leaf card's, or a rock's with normals bent toward the sun. p_normal is a nearby triangle's.
// p_own_n_dot_l is the pixel's own: a triangle that faces the sun keeps its light beside an edge. Without the wide jitter
// and the nearby normal (p_share 0) all of it comes VSM_SMRT_FACET_FINE_NDL later, or the edges between the triangles of a
// smooth surface would show.
float vsm_smrt_facet_light(VSMDirSMRTState p_state, vec3 p_normal, float p_own_n_dot_l, float p_share) {
	float n_dot_l = clamp(dot(p_normal, -vsm_maps.data[p_state.first].row2.xyz), -1.0, 1.0);
	float light = clamp(1.0 - (n_dot_l + VSM_SMRT_FACET_FINE_NDL * (1.0 - p_share)) / VSM_SMRT_FACET_DARK_NDL, 0.0, 1.0);
	light = mix(light, 1.0, clamp(p_own_n_dot_l / VSM_SMRT_FACET_LIT_NDL, 0.0, 1.0));
	return light < 1.0 && vsm_smrt_facet_in_map(p_state, p_normal, n_dot_l) ? light : 1.0;
}

bool vsm_smrt_dir_prepare(uint p_map_base, uint p_light_flags, vec3 p_world, vec3 p_normal, float p_tan_half_angle, float p_view_depth, vec2 p_noise, float p_level_noise, bool p_skip_backface, out VSMDirSMRTState r_state, out float r_immediate) {
	return vsm_smrt_dir_prepare_ex(p_map_base, p_light_flags, p_world, p_normal, p_tan_half_angle, p_view_depth, p_noise, p_level_noise, p_skip_backface, 1.0, r_state, r_immediate);
}

// _smrt_texel_span(): the heights at which a ray enters (x, 0 or less) and leaves (y) the texel it is in, from its current
// height, in texels. p_to_center: from the ray to the texel's center.
vec2 vsm_smrt_texel_span(vec2 p_slope, vec2 p_to_center) {
	vec2 inv_slope = vec2(1.0) / max(abs(p_slope), vec2(1.0e-6));
	vec2 center = sign(p_slope) * p_to_center;
	vec2 enter = (center - vec2(0.5)) * inv_slope;
	vec2 leave = (center + vec2(0.5)) * inv_slope;
	return vec2(max(enter.x, enter.y), min(leave.x, leave.y));
}

// Traces one directional SMRT ray (index p_ray of p_state.rays). Returns true when lit.
bool vsm_smrt_dir_trace_ray(VSMDirSMRTState p_state, uint p_ray, vec2 p_noise) {
	// Decorrelate sub-texel origin jitter from smrt_disk's radial stratification so X- and Z-aligned edges match.
	vec2 sub_tx = (fract(float(p_ray) * vec2(0.7548777, 0.618034) + p_state.sub_noise) - vec2(0.5)) * p_state.sub_width;
	// Full width across the receiver's slope at every sun angle: the plane's depth does not change that way, so no ray
	// starts above a close caster. Along the slope it fades at a grazing sun, as it does on a receiver without a plane.
	float rp_slope_sq = dot(p_state.rp_slope, p_state.rp_slope);
	if (rp_slope_sq > 1.0e-8) {
		sub_tx -= p_state.rp_slope * (dot(p_state.rp_slope, sub_tx) / rp_slope_sq * (1.0 - p_state.sub_scale));
	} else {
		sub_tx *= p_state.sub_scale;
	}
	vec2 ray_t = p_state.t + sub_tx * p_state.scale;
	float ray_depth = p_state.depth + min(dot(p_state.rp_slope, sub_tx), 0.0) * p_state.texel;
	vec2 slope = vsm_smrt_disk(p_ray, p_state.rays, p_noise) * p_state.tan_half_angle;
	float init_stored;
	float init_texel;
	bool occluded = false;
	// The last texel read: whether the ray was behind its surface there, that surface's depth, the height at which the
	// ray leaves the texel, and its depth bias.
	bool prev_behind = false;
	float prev_stored = ray_depth;
	float prev_leave = 0.0;
	float prev_bias = p_state.texel * VSM_SMRT_DEPTH_BIAS_TEXELS * p_state.depth_bias_scale;
	float z_prev = ray_depth;
	if (vsm_smrt_clipmap_depth(p_state.first, p_state.count, ray_t, p_state.level, p_state.mip, init_stored, init_texel)) {
		float init_scale = init_texel * p_state.texels_per_meter;
		vec2 init_delta_tx = vec2(0.5) - fract(ray_t / init_scale);
		float init_depth = ray_depth + min(dot(p_state.rp_slope, init_delta_tx), 0.0) * init_texel;
		float init_bias = init_texel * VSM_SMRT_DEPTH_BIAS_TEXELS * p_state.depth_bias_scale;
		prev_behind = init_stored < init_depth - init_bias;
		prev_stored = init_stored;
		prev_leave = vsm_smrt_texel_span(slope, init_delta_tx).y * init_texel;
		prev_bias = init_bias;
		z_prev = init_depth;
		occluded = prev_behind && ray_depth - init_stored < prev_leave;
	}
	// How much the receiver's plane falls along the ray, per meter toward the light. Below -1 it rises faster than the
	// ray: toward a part of the light below the receiver's horizon. Whatever is there shadows, the receiver's own surface
	// too, so the plane test does not apply.
	float plane_fall = dot(p_state.rp_slope, slope);
	float slope_length = length(slope);
	// Steps inside the receiver's first texel would read the same depth again; start at a continuous 0.75 texel-heights
	// so step heights do not jump across shadow texel boundaries.
	float height_per_texel = p_state.texel / max(slope_length, 1.0e-6);
	float reach = VSM_SMRT_MAX_TEXELS * height_per_texel;
	float last_height = max(min(reach, 4.0 * p_state.level_extent), p_state.first_height);
	float start_height = clamp(0.75 * height_per_texel, p_state.first_height, last_height);
	float jitter = vsm_smrt_jitter(p_ray, p_noise);
	for (uint step_index = 0u; step_index < p_state.steps && !occluded; step_index++) {
		bool last_step = step_index + 1u == p_state.steps;
		float height = vsm_smrt_step(step_index, p_state.steps, jitter, start_height, last_height);
		if (last_step && prev_behind) {
			// Still behind a surface: go on to where the ray passes it.
			height = max(height, min(ray_depth - prev_stored, reach));
		}
		float z_curr = ray_depth - height;
		vec2 sample_t = ray_t + slope * (height * p_state.texels_per_meter);
		float stored;
		float sample_texel;
		if (vsm_smrt_clipmap_depth(p_state.first, p_state.count, sample_t, p_state.level, p_state.mip, stored, sample_texel)) {
			float bias = sample_texel * VSM_SMRT_DEPTH_BIAS_TEXELS * p_state.depth_bias_scale;
			vec2 sample_tx = sample_t / (sample_texel * p_state.texels_per_meter);
			vec2 to_center = vec2(0.5) - fract(sample_tx);
			// A texel holds the depth at its center. Where the receiver's plane is nearer to the light there than the
			// ray is, only a blocker above the plane counts.
			float plane_step = dot(p_state.rp_slope, to_center) * sample_texel;
			float plane = plane_fall < -1.0 ? ray_depth : ray_depth + min(plane_fall * height + plane_step, 0.0);
			bool behind = stored < min(z_curr, plane) - bias;
			vec2 span = vsm_smrt_texel_span(slope, to_center) * sample_texel;
			float leave = height + span.y;
			float entry_height = max(height + span.x, 0.0);
			// Nothing is known between the last texel and this one. A surface seen in only one of them is taken to end
			// halfway.
			float middle = 0.5 * (prev_leave + entry_height);
			if (behind) {
				// The ray passes the surface before it leaves the texel.
				occluded = ray_depth - stored < leave;
			} else {
				// The ray is above this surface. Coming from behind another one, a lower blocker revealed at its silhouette
				// may already be below the previous step: allow a slope of 4 over the ray offset plus one texel, above the
				// receiver's plane. Else the ray passed the surface after the middle, clamped to 2 texels backward and
				// adjusted for the receiver's slope so concave ground does not shadow itself.
				float receiver_bound = ray_depth - 4.0 * (height * slope_length + sample_texel);
				float mid_hit = max(middle, entry_height - 2.0 * sample_texel / max(slope_length, 1.0e-6));
				float mid_limit = plane_fall < -1.0 ? (ray_depth - mid_hit) : min(ray_depth - mid_hit, plane - mid_hit * (1.0 + min(plane_fall, 0.0)));
				float limit = prev_behind ? max(z_prev, receiver_bound) : min(z_prev, mid_limit);
				occluded = stored < limit - (prev_behind ? min(bias, prev_bias) : bias) && stored < plane - bias;
			}
			if (prev_behind && (ray_depth - prev_stored < middle || prev_stored > plane - bias)) {
				// The ray passed the last surface before the middle, or before the receiver's plane rose above it.
				occluded = true;
			}
			prev_behind = behind;
			prev_stored = stored;
			prev_leave = leave;
			prev_bias = bias;
			z_prev = z_curr;
		}
	}
	// Without a page to read at its last step, a ray stays behind the surface it was behind.
	occluded = occluded || prev_behind;
	return !occluded;
}

// The shadow of a directional light at a receiver (RendererVirtualShadowMapStorage::shadow_directional()):
// 1 lit, 0 shadowed. Adaptive 2-ray probe + full refinement on disagreement or penumbra tile (#319).
float vsm_shadow_directional_ex(uint p_map_base, uint p_light_flags, vec3 p_world, vec3 p_normal, float p_tan_half_angle, float p_view_depth, vec2 p_noise, float p_level_noise, bool p_skip_backface, bool p_penumbra_tile, out uint r_rays_traced) {
	r_rays_traced = 0u;
	VSMDirSMRTState state;
	float immediate;
	if (!vsm_smrt_dir_prepare(p_map_base, p_light_flags, p_world, p_normal, p_tan_half_angle, p_view_depth, p_noise, p_level_noise, p_skip_backface, state, immediate)) {
		return immediate;
	}
	uint lit = 0u;
	if (!p_penumbra_tile && state.rays > 2u) {
		bool p0 = vsm_smrt_dir_trace_ray(state, 0u, p_noise);
		bool p1 = vsm_smrt_dir_trace_ray(state, state.rays - 1u, p_noise);
		lit = (p0 ? 1u : 0u) + (p1 ? 1u : 0u);
		r_rays_traced = 2u;
		if (p0 == p1) {
			return p0 ? 1.0 : 0.0;
		}
		for (uint ray = 1u; ray + 1u < state.rays; ray++) {
			lit += vsm_smrt_dir_trace_ray(state, ray, p_noise) ? 1u : 0u;
		}
		r_rays_traced = state.rays;
	} else {
		for (uint ray = 0u; ray < state.rays; ray++) {
			lit += vsm_smrt_dir_trace_ray(state, ray, p_noise) ? 1u : 0u;
		}
		r_rays_traced = state.rays;
	}
	return float(lit) / float(state.rays);
}

float vsm_shadow_directional(uint p_map_base, uint p_light_flags, vec3 p_world, vec3 p_normal, float p_tan_half_angle, float p_view_depth, vec2 p_noise, float p_level_noise) {
	uint unused_rays;
	return vsm_shadow_directional_ex(p_map_base, p_light_flags, p_world, p_normal, p_tan_half_angle, p_view_depth, p_noise, p_level_noise, true, true, unused_rays);
}

// RendererVirtualShadowMapStorage::face_projection_select(): the face that holds p_world, the one with the
// largest w where faces overlap.
uint vsm_face_projection_select(uint p_map_base, uint p_light_flags, vec3 p_world, out float r_w) {
	return vsm_face_select(vsm_projection.data.counts.x, p_map_base, p_light_flags, p_world, r_w);
}

// _smrt_face(): the face of a sample point (p_map when it holds the point, else for omni and area lights
// the face with the largest w), or VSM_MAP_NONE.
uint vsm_smrt_face(uint p_map_base, uint p_light_flags, uint p_map, vec3 p_point, out float r_x, out float r_y, out float r_w) {
	return vsm_face_select_hint(vsm_projection.data.counts.x, p_map_base, p_light_flags, p_map, p_point, r_x, r_y, r_w);
}

bool vsm_smrt_face_depth(uint p_map, float p_x, float p_y, float p_w, uint p_mip, out float r_stored, out float r_texel) {
	vec2 uv = vec2(p_x / p_w * 0.5 + 0.5, p_y / p_w * 0.5 + 0.5);
	VSMLookup result = vsm_lookup(vsm_projection.data.counts.x, p_map, uv, p_mip);
	if (!result.valid) {
		return false;
	}
	r_texel = vsm_maps.data[p_map].texel_scale * p_w * float(1u << result.mip);
	r_stored = vsm_pool_depth(result.texel);
	return true;
}

// _smrt_face_occluded(): whether a face point (depth w) lies behind the stored depth.
bool vsm_smrt_face_occluded(uint p_map, float p_x, float p_y, float p_w, uint p_mip) {
	float stored;
	float texel;
	if (!vsm_smrt_face_depth(p_map, p_x, p_y, p_w, p_mip, stored, texel)) {
		return false;
	}
	return stored < p_w - texel * VSM_SMRT_DEPTH_BIAS_TEXELS;
}

// GodotNext: #319 Steps 2-4. Reusable local SMRT state for both vsm_shadow_mask.glsl and inline paths.
struct VSMLocalSMRTState {
	uint map_base;
	uint light_flags;
	uint receiver_map;
	uint mip;
	uint rays;
	uint steps;
	float texel;
	float first_step_scale;
	float depth_bias_scale;
	float rw;
	float light_distance;
	float radius;
	bool area;
	bool init_behind;
	vec3 receiver;
	vec3 light_position;
	vec3 tangent;
	vec3 bitangent;
	vec3 area_a;
	vec3 area_b;
};

bool vsm_smrt_local_prepare_ex(uint p_map_base, uint p_light_flags, vec3 p_world, vec3 p_normal, vec3 p_light_position, float p_radius, vec3 p_area_a, vec3 p_area_b, float p_view_depth, bool p_skip_backface, float p_bias_scale, out VSMLocalSMRTState r_state, out float r_immediate) {
	r_immediate = 1.0;
	vec3 to_light = p_light_position - p_world;
	float light_distance = length(to_light);
	if (!(light_distance > 0.0)) {
		return false;
	}
	vec3 light_dir = to_light / light_distance;
	float n_dot_l = clamp(dot(p_normal, light_dir), -1.0, 1.0);
	bool area = dot(p_area_a, p_area_a) > 0.0 && dot(p_area_b, p_area_b) > 0.0;
	float w;
	uint map = vsm_face_projection_select(p_map_base, p_light_flags, p_world, w);
	if (map == VSM_MAP_NONE) {
		return false;
	}
	if (p_skip_backface) {
		float facing = area ? (dot(p_normal, to_light) + 0.5 * (abs(dot(p_normal, p_area_a)) + abs(dot(p_normal, p_area_b)))) : (n_dot_l + vsm_local_horizon_offset(p_radius, light_distance));
		if (facing <= 0.0) {
			r_immediate = 0.0;
			return false;
		}
	}
	VSMMapData face = vsm_maps.data[map];
	float footprint = p_view_depth * vsm_projection.data.footprint.x + vsm_projection.data.footprint.y;
	int res_int_bias;
	float res_scale;
	vsm_resolution_bias_parts(p_light_flags, res_int_bias, res_scale);
	int bias = vsm_projection.data.bias.y + face.lod_bias + res_int_bias + int(vsm_projection_overflow_bias(map));
	uint mip = vsm_biased_mip(int(vsm_face_mip(w * face.texel_scale, footprint * res_scale)), bias);
	if ((p_light_flags & VSM_LIGHT_FLAGS_DISTANT_COARSE) != 0u && mip < VSM_COARSE_FIRST_MIP) {
		mip = VSM_COARSE_FIRST_MIP;
	}
	vec2 initial_uv = vec2(vsm_row(face.row0, p_world) / w * 0.5 + 0.5, vsm_row(face.row1, p_world) / w * 0.5 + 0.5);
	VSMLookup probe = vsm_lookup(vsm_projection.data.counts.x, map, initial_uv, mip);
	if (!probe.valid) {
		return false;
	}
	mip = probe.mip;
	float bias_scale = clamp(p_bias_scale, 0.25, 1.0);
	float texel = face.texel_scale * w * float(1u << mip);
	float offset = texel * VSM_SMRT_NORMAL_BIAS_TEXELS * bias_scale * sqrt(max(1.0 - n_dot_l * n_dot_l, 0.0));
	vec3 receiver = p_world + p_normal * offset;

	float x;
	float y;
	float rw;
	uint receiver_map = vsm_smrt_face(p_map_base, p_light_flags, map, receiver, x, y, rw);
	if (receiver_map == VSM_MAP_NONE) {
		return false;
	}
	VSMMapData rmd = vsm_maps.data[receiver_map];
	float inv_cot = 1.0 / max(length(rmd.row0.xyz), 1.0e-20);
	vec3 fx = rmd.row0.xyz * inv_cot;
	vec3 fy = rmd.row1.xyz * inv_cot;
	float f_ndl = dot(p_normal, p_light_position - receiver) / max(rw, 1.0e-20);
	float inv_f_ndl = f_ndl > 0.0 ? (1.0 / max(f_ndl, 0.10)) : 0.0;
	vec2 f_slope = clamp(vec2(dot(p_normal, fx), dot(p_normal, fy)) * inv_f_ndl, vec2(-4.0), vec2(4.0));
	uint rays = min(vsm_projection.data.counts.y, VSM_SMRT_MAX_RAYS);
	if (rays == 0u || (!area && !(p_radius > 0.0))) {
		float mip_size = float(VSM_VIRTUAL_SIZE >> mip);
		vec2 receiver_tx = vec2(x / rw * 0.5 + 0.5, y / rw * 0.5 + 0.5) * mip_size;
		vec2 grid = receiver_tx - vec2(0.5);
		vec2 base = floor(grid);
		vec2 f = grid - base;
		float lit = 0.0;
		for (uint corner = 0u; corner < 4u; corner++) {
			vec2 sample_tx = base + vec2(float(corner & 1u), float(corner >> 1u)) + vec2(0.5);
			vec2 uv = sample_tx / mip_size;
			vec2 delta_tx = sample_tx - receiver_tx;
			float corner_w = max(rw + min(dot(f_slope, delta_tx), 0.0) * texel, rmd.near_w);
			float weight = ((corner & 1u) != 0u ? f.x : 1.0 - f.x) * ((corner >> 1u) != 0u ? f.y : 1.0 - f.y);
			float stored;
			float sample_texel;
			bool occluded = vsm_smrt_face_depth(receiver_map, (uv.x * 2.0 - 1.0) * corner_w, (uv.y * 2.0 - 1.0) * corner_w, corner_w, mip, stored, sample_texel) && (stored < corner_w - sample_texel * VSM_SMRT_DEPTH_BIAS_TEXELS);
			lit += occluded ? 0.0 : weight;
		}
		r_immediate = lit;
		return false;
	}

	vec3 up = abs(light_dir.y) < 0.99 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
	vec3 tangent = normalize(cross(light_dir, up));
	vec3 bitangent = cross(light_dir, tangent);
	float init_stored;
	float init_texel;
	bool init_behind = false;
	if (vsm_smrt_face_depth(receiver_map, x, y, rw, mip, init_stored, init_texel)) {
		float init_mip_size = max(rmd.texel_scale * rw * float(VSM_VIRTUAL_SIZE) / max(init_texel, 1.0e-20), 1.0);
		vec2 ray_tx = vec2(x / rw * 0.5 + 0.5, y / rw * 0.5 + 0.5) * init_mip_size;
		vec2 delta_tx = (floor(ray_tx) + vec2(0.5)) - ray_tx;
		float init_w = max(rw + min(dot(f_slope, delta_tx), 0.0) * init_texel, rmd.near_w);
		init_behind = init_stored < init_w - init_texel * VSM_SMRT_DEPTH_BIAS_TEXELS;
	}

	r_state.map_base = p_map_base;
	r_state.light_flags = p_light_flags;
	r_state.receiver_map = receiver_map;
	r_state.mip = mip;
	r_state.rays = rays;
	r_state.steps = clamp(vsm_projection.data.counts.w, 1u, VSM_SMRT_MAX_STEPS);
	r_state.texel = texel;
	r_state.first_step_scale = bias_scale;
	r_state.depth_bias_scale = mix(1.0, bias_scale, 0.5);
	r_state.rw = rw;
	r_state.light_distance = light_distance;
	r_state.radius = p_radius;
	r_state.area = area;
	r_state.init_behind = init_behind;
	r_state.receiver = receiver;
	r_state.light_position = p_light_position;
	r_state.tangent = tangent;
	r_state.bitangent = bitangent;
	r_state.area_a = p_area_a;
	r_state.area_b = p_area_b;
	return true;
}

bool vsm_smrt_local_prepare(uint p_map_base, uint p_light_flags, vec3 p_world, vec3 p_normal, vec3 p_light_position, float p_radius, vec3 p_area_a, vec3 p_area_b, float p_view_depth, bool p_skip_backface, out VSMLocalSMRTState r_state, out float r_immediate) {
	return vsm_smrt_local_prepare_ex(p_map_base, p_light_flags, p_world, p_normal, p_light_position, p_radius, p_area_a, p_area_b, p_view_depth, p_skip_backface, 1.0, r_state, r_immediate);
}

bool vsm_smrt_local_trace_ray(VSMLocalSMRTState p_state, uint p_ray, vec2 p_noise) {
	vec3 light_offset;
	if (p_state.area) {
		vec2 square = vsm_smrt_square(p_ray, p_state.rays, p_noise);
		light_offset = p_state.area_a * square.x + p_state.area_b * square.y;
	} else {
		vec2 disk = vsm_smrt_disk(p_ray, p_state.rays, p_noise) * p_state.radius;
		light_offset = p_state.tangent * disk.x + p_state.bitangent * disk.y;
	}
	vec3 ray_vector = p_state.light_position + light_offset - p_state.receiver;
	float ray_length = length(ray_vector);
	if (!(ray_length > 0.0)) {
		return true;
	}
	float first = min(p_state.texel * VSM_SMRT_FIRST_STEP_TEXELS * p_state.first_step_scale / ray_length, VSM_SMRT_LOCAL_MAX_REACH);
	float offset_length = length(light_offset);
	float last = VSM_SMRT_LOCAL_MAX_REACH;
	if (offset_length > 0.0) {
		float c = VSM_SMRT_LOCAL_MAX_TAN_ANGLE * p_state.light_distance / offset_length;
		last = min(c / (1.0 + c), VSM_SMRT_LOCAL_MAX_REACH);
	}
	last = max(last, first);
	float jitter = vsm_smrt_jitter(p_ray, p_noise);
	bool occluded = false;
	vec3 prev_point = p_state.receiver;
	uint prev_map = p_state.receiver_map;
	float prev_w = p_state.rw;
	bool prev_behind = p_state.init_behind;
	for (uint step_index = 0u; step_index < p_state.steps && !occluded; step_index++) {
		vec3 point = p_state.receiver + ray_vector * vsm_smrt_step_local(step_index, p_state.steps, jitter, first, last);
		float px;
		float py;
		float pw;
		uint point_map = vsm_smrt_face(p_state.map_base, p_state.light_flags, p_state.receiver_map, point, px, py, pw);
		if (point_map != VSM_MAP_NONE) {
			float stored;
			float sample_texel;
			if (vsm_smrt_face_depth(point_map, px, py, pw, p_state.mip, stored, sample_texel)) {
				float z_prev = (point_map == prev_map) ? prev_w : vsm_row(vsm_maps.data[point_map].row3, prev_point);
				float bias = sample_texel * VSM_SMRT_DEPTH_BIAS_TEXELS * p_state.depth_bias_scale;
				float step_dz = max(z_prev - pw, 0.0);
				float thickness = max(step_dz * 0.5, sample_texel * 2.0);
				bool behind = stored < pw - bias;
				occluded = (behind && (pw - stored <= thickness)) || (prev_behind && !behind && (stored < z_prev - bias)) || (step_index + 1u == p_state.steps && behind);
				prev_behind = behind;
			} else {
				prev_behind = false;
			}
			prev_map = point_map;
			prev_w = pw;
		} else {
			prev_behind = false;
		}
		prev_point = point;
	}
	return !occluded;
}

// The shadow of a spot, omni or area light at a receiver (RendererVirtualShadowMapStorage::shadow_local()):
// 1 lit, 0 shadowed. Adaptive 2-ray probe + full refinement on disagreement or penumbra tile (#319).
float vsm_shadow_local_ex(uint p_map_base, uint p_light_flags, vec3 p_world, vec3 p_normal, vec3 p_light_position, float p_radius, vec3 p_area_a, vec3 p_area_b, float p_view_depth, vec2 p_noise, bool p_skip_backface, bool p_penumbra_tile, out uint r_rays_traced) {
	r_rays_traced = 0u;
	VSMLocalSMRTState state;
	float immediate;
	if (!vsm_smrt_local_prepare(p_map_base, p_light_flags, p_world, p_normal, p_light_position, p_radius, p_area_a, p_area_b, p_view_depth, p_skip_backface, state, immediate)) {
		return immediate;
	}
	uint lit = 0u;
	if (!p_penumbra_tile && state.rays > 2u) {
		bool p0 = vsm_smrt_local_trace_ray(state, 0u, p_noise);
		bool p1 = vsm_smrt_local_trace_ray(state, state.rays - 1u, p_noise);
		lit = (p0 ? 1u : 0u) + (p1 ? 1u : 0u);
		r_rays_traced = 2u;
		if (p0 == p1) {
			return p0 ? 1.0 : 0.0;
		}
		for (uint ray = 1u; ray + 1u < state.rays; ray++) {
			lit += vsm_smrt_local_trace_ray(state, ray, p_noise) ? 1u : 0u;
		}
		r_rays_traced = state.rays;
	} else {
		for (uint ray = 0u; ray < state.rays; ray++) {
			lit += vsm_smrt_local_trace_ray(state, ray, p_noise) ? 1u : 0u;
		}
		r_rays_traced = state.rays;
	}
	return float(lit) / float(state.rays);
}

float vsm_shadow_local(uint p_map_base, uint p_light_flags, vec3 p_world, vec3 p_normal, vec3 p_light_position, float p_radius, vec3 p_area_a, vec3 p_area_b, float p_view_depth, vec2 p_noise) {
	uint unused_rays;
	return vsm_shadow_local_ex(p_map_base, p_light_flags, p_world, p_normal, p_light_position, p_radius, p_area_a, p_area_b, p_view_depth, p_noise, true, true, unused_rays);
}

// The distance from the first occluder toward the light to the receiver along the light, for
// transmittance, or -1 without a mapped page (the caller keeps its default). Directional lights.
float vsm_transmittance_directional(uint p_map_base, uint p_light_flags, vec3 p_world, float p_view_depth, float p_level_noise) {
	uint table_maps = vsm_projection.data.counts.x;
	uint count = (p_light_flags >> VSM_LIGHT_FLAGS_COUNT_SHIFT) & VSM_LIGHT_FLAGS_COUNT_MASK;
	uint first = vsm_light_map(p_map_base, p_light_flags, 0u);
	if (first >= table_maps || vsm_maps.data[first].kind != VSM_MAP_KIND_DIRECTIONAL) {
		return -1.0;
	}
	VSMMapData level0 = vsm_maps.data[first];
	ivec2 texel0 = vsm_clipmap_texel0(level0, p_world);
	VSMLookup result;
	if (sc_use_vsm_coarse()) {
		if (p_view_depth > level0.max_distance) {
			return -1.0;
		}
		uint found_level;
		bool in_domain;
		result = vsm_clipmap_coarse_sample(table_maps, first, count, texel0, found_level, in_domain);
	} else {
		uint level;
		uint mip;
		float footprint = p_view_depth * vsm_projection.data.footprint.x + vsm_projection.data.footprint.y;
		if (!vsm_clipmap_projection_select(first, count, p_light_flags, texel0, footprint, p_level_noise, level, mip)) {
			return -1.0;
		}
		uint found_level;
		result = vsm_clipmap_receiver_page(first, count, p_light_flags, texel0, footprint, level, mip, found_level);
	}
	if (!result.valid) {
		return -1.0;
	}
	float stored = vsm_pool_depth(result.texel);
	// GodotNext: vsm_local_lights (#216). Return abs(thickness) >= 0 so small negative front-face deltas do
	// not collide with the -1.0 unmapped sentinel (SSS() uses abs(transmittance_z) anyway).
	return stored < 1.0e30 ? abs(vsm_row(level0.row2, p_world) - stored) : -1.0;
}

// As vsm_transmittance_directional(), for spot, omni and area lights.
float vsm_transmittance_local(uint p_map_base, uint p_light_flags, vec3 p_world, float p_view_depth) {
	float w;
	uint map = vsm_face_projection_select(p_map_base, p_light_flags, p_world, w);
	if (map == VSM_MAP_NONE) {
		return -1.0;
	}
	VSMMapData face = vsm_maps.data[map];
	uint mip = VSM_COARSE_FIRST_MIP;
	if (!sc_use_vsm_coarse()) {
		float footprint = p_view_depth * vsm_projection.data.footprint.x + vsm_projection.data.footprint.y;
		int res_int_bias;
		float res_scale;
		vsm_resolution_bias_parts(p_light_flags, res_int_bias, res_scale);
		mip = vsm_biased_mip(int(vsm_face_mip(w * face.texel_scale, footprint * res_scale)), vsm_projection.data.bias.y + face.lod_bias + res_int_bias + int(vsm_projection_overflow_bias(map)));
		if ((p_light_flags & VSM_LIGHT_FLAGS_DISTANT_COARSE) != 0u && mip < VSM_COARSE_FIRST_MIP) {
			mip = VSM_COARSE_FIRST_MIP;
		}
	}
	float x_ndc = vsm_row(face.row0, p_world) / w;
	float y_ndc = vsm_row(face.row1, p_world) / w;
	vec2 uv = vec2(x_ndc * 0.5 + 0.5, y_ndc * 0.5 + 0.5);
	VSMLookup result = vsm_lookup(vsm_projection.data.counts.x, map, uv, mip);
	if (!result.valid) {
		return -1.0;
	}
	float stored = vsm_pool_depth(result.texel);
	if (!(stored < 1.0e30)) {
		return -1.0;
	}
	float thickness = abs(w - stored);
	if (face.kind != VSM_MAP_KIND_SPOT) {
		// GodotNext: vsm_local_lights (#216). Omni and area cube faces store axial depth along the face
		// normal; convert to Euclidean radial thickness so SSS matches Godot's dual-paraboloid atlas.
		thickness *= sqrt(1.0 + x_ndc * x_ndc + y_ndc * y_ndc);
	}
	return thickness;
}

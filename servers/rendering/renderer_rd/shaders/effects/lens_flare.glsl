#[compute]

#version 450

#VERSION_DEFINES

// Clean-room screen-space chromatic lens flares (radial bokeh ghosts + halo + separable blur).

#define LF_FLAG_USE_AUTO_EXPOSURE (1u << 0)
#define LF_MAX_HDR 64000.0

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(push_constant, std430) uniform Params {
	ivec2 flare_size;
	float threshold;
	float bokeh_size;
	float dispersal;
	float halo_width;
	float exposure;
	float auto_exposure_scale;
	float luminance_multiplier;
	float luminance_cap;
	uint flags;
	int ghost_count;
	vec4 tint;
}
params;

vec3 sanitize_hdr(vec3 c) {
	bvec3 bad = bvec3(isnan(c.x) || isinf(c.x), isnan(c.y) || isinf(c.y), isnan(c.z) || isinf(c.z));
	return clamp(mix(c, vec3(0.0), bad), vec3(0.0), vec3(LF_MAX_HDR));
}

#ifdef MODE_GHOSTS

layout(set = 0, binding = 0) uniform sampler2D color_tex;
layout(set = 0, binding = 1) uniform sampler2D auto_exposure_tex;
layout(rgba16f, set = 0, binding = 2) uniform restrict writeonly image2D flare_out;

vec3 sample_thresholded(vec2 uv, float exp_mul) {
	if (any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0)))) {
		return vec3(0.0);
	}
	vec3 c = sanitize_hdr(textureLod(color_tex, uv, 0.0).rgb) * exp_mul;
	float lum = dot(c, vec3(0.2126, 0.7152, 0.0722));
	if (lum <= 1e-5) {
		return vec3(0.0);
	}
	float excess = max(lum - params.threshold, 0.0);
	// Soft knee to prevent harsh flickering when bright highlights hover near threshold.
	float knee = max(params.threshold * 0.25, 0.1);
	float soft = clamp(lum - params.threshold + knee, 0.0, 2.0 * knee);
	soft = (soft * soft) / max(4.0 * knee, 1e-4);
	float contrib = max(excess, soft);
	float capped = min(contrib, params.luminance_cap);
	return c * (capped / max(lum, 1e-4));
}

vec3 sample_chromatic(vec2 uv, vec2 dir, float dist_px, float exp_mul) {
	vec2 inv_size = 1.0 / vec2(params.flare_size);
	vec2 ca = dir * (dist_px * inv_size);
	vec3 r = sample_thresholded(uv + ca, exp_mul);
	vec3 g = sample_thresholded(uv, exp_mul);
	vec3 b = sample_thresholded(uv - ca, exp_mul);
	return vec3(r.r, g.g, b.b);
}

void main() {
	ivec2 px = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(px, params.flare_size))) {
		return;
	}

	float exp_mul = params.exposure * params.luminance_multiplier;
	if ((params.flags & LF_FLAG_USE_AUTO_EXPOSURE) != 0u) {
		float avg_l = max(texelFetch(auto_exposure_tex, ivec2(0, 0), 0).r * params.luminance_multiplier / max(params.auto_exposure_scale, 1e-4), 1e-4);
		exp_mul *= 1.0 / avg_l;
	}

	vec2 uv = (vec2(px) + 0.5) / vec2(params.flare_size);
	vec2 flipped = vec2(1.0) - uv;
	vec2 to_center = vec2(0.5) - flipped;
	vec2 ghost_vec = to_center * params.dispersal;
	float dir_len = length(to_center);
	vec2 radial_dir = dir_len > 1e-5 ? (to_center / dir_len) : vec2(1.0, 0.0);

	int ghosts = clamp(params.ghost_count, 1, 8);
	float chroma_px = clamp(params.bokeh_size * 0.5, 0.5, 6.0);
	vec3 acc = vec3(0.0);

	for (int i = 0; i < ghosts; i++) {
		vec2 guv = flipped + ghost_vec * float(i + 1);
		if (any(lessThan(guv, vec2(0.0))) || any(greaterThan(guv, vec2(1.0)))) {
			continue;
		}
		float edge_d = length(vec2(0.5) - guv) / 0.70710678;
		float weight = pow(clamp(1.0 - edge_d, 0.0, 1.0), 3.0);
		// Subtle optical lens coating tint progression from warm to cool across ghost reflections.
		float t = float(i) / max(float(ghosts - 1), 1.0);
		vec3 coating = mix(vec3(1.15, 0.96, 0.80), vec3(0.78, 0.95, 1.18), t);
		acc += sample_chromatic(guv, radial_dir, chroma_px, exp_mul) * coating * weight;
	}

	// Subtle radial optical halo ring.
	if (params.halo_width > 0.01) {
		vec2 halo_vec = radial_dir * params.halo_width;
		vec2 huv = flipped + halo_vec;
		float halo_d = length(vec2(0.5) - huv) / 0.70710678;
		float halo_w = pow(clamp(1.0 - halo_d, 0.0, 1.0), 4.0) * 0.35;
		acc += sample_chromatic(huv, radial_dir, chroma_px * 1.5, exp_mul) * halo_w;
	}

	// Smooth screen-border fade so flares never hard-clip at viewport edges.
	float screen_d = length(uv - vec2(0.5)) / 0.70710678;
	float border_fade = clamp(1.0 - smoothstep(0.78, 1.0, screen_d), 0.0, 1.0);
	vec3 out_rgb = sanitize_hdr(acc * params.tint.rgb * border_fade / max(float(ghosts) * 0.5, 1.0));
	imageStore(flare_out, px, vec4(out_rgb, 1.0));
}

#else // MODE_BLUR_H / MODE_BLUR_V

layout(set = 0, binding = 0) uniform sampler2D flare_in;
layout(rgba16f, set = 0, binding = 1) uniform restrict writeonly image2D flare_out;

void main() {
	ivec2 px = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(px, params.flare_size))) {
		return;
	}

	vec2 inv_size = 1.0 / vec2(params.flare_size);
	vec2 uv = (vec2(px) + 0.5) * inv_size;
	float radius = clamp(params.bokeh_size * 0.35, 0.5, 4.0);
#ifdef MODE_BLUR_H
	vec2 step_uv = vec2(inv_size.x * radius, 0.0);
#else
	vec2 step_uv = vec2(0.0, inv_size.y * radius);
#endif

	// 9-tap separable Gaussian kernel.
	const float w[5] = float[5](0.22702703, 0.19459459, 0.12162162, 0.05405405, 0.01621622);
	vec3 acc = sanitize_hdr(textureLod(flare_in, uv, 0.0).rgb) * w[0];
	for (int i = 1; i < 5; i++) {
		vec2 off = step_uv * float(i);
		acc += sanitize_hdr(textureLod(flare_in, clamp(uv + off, vec2(0.0), vec2(1.0)), 0.0).rgb) * w[i];
		acc += sanitize_hdr(textureLod(flare_in, clamp(uv - off, vec2(0.0), vec2(1.0)), 0.0).rgb) * w[i];
	}

	imageStore(flare_out, px, vec4(sanitize_hdr(acc), 1.0));
}

#endif

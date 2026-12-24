#[compute]

#version 460

#VERSION_DEFINES

// NextGI diffuse denoiser (#53, D8). One 8x8 workgroup over a grid of probe_stride texels per probe axis,
// one probe per 16x16 screen tile.
//
// Since #313 Part B, NextGIGather runs the temporal and spatial modes on the per-probe means
// (probe_mean_image) with probe_stride 1, so each texel is one probe. With a larger stride the modes
// keep the ray index inside the probe, so a texel only mixes the same ray direction of neighboring
// probes. Alpha carries the probe's distance from the camera; a probe with no depth or a
// non-positive alpha (sky, background) writes 0, and the temporal mode resets its history.
//
// MODE_PROBE_TEMPORAL: runs first, on this frame's unfiltered probes. Per-probe reprojection with the
// prepass velocity, history rejection and a history cap, resetting inside the dirty regions. It also
// measures how noisy one frame of each probe is.
// MODE_PROBE_SPATIAL: runs once, on the accumulated probes. 3x3 probe-space filter with depth and normal
// weights that averages only the differences the remaining noise explains. Its output never enters the
// history.
// MODE_STABILIZE: per-pixel, non-accumulating stabilizer after the upsample.
// MODE_PROBE_NORMAL: 16x16 workgroup reduction computing each probe's depth-gated tile-average normal.

#ifdef MODE_PROBE_NORMAL
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
#else
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
#endif

// GodotNext: nextgi_view_math. One reconstruction for every NextGI pass.
#include "nextgi_view_inc.glsl"

#if defined(MODE_PROBE_SPATIAL) || defined(MODE_PROBE_TEMPORAL)

#include "nextgi_probe_gate_inc.glsl"

#endif // MODE_PROBE_SPATIAL || MODE_PROBE_TEMPORAL

#ifdef MODE_PROBE_SPATIAL

layout(set = 0, binding = 0) uniform sampler2D probe_radiance;
layout(rgba16f, set = 0, binding = 1) uniform image2D probe_radiance_out;
layout(set = 0, binding = 2) uniform sampler2D depth_tex;
layout(set = 0, binding = 3) uniform sampler2D normal_roughness_tex;
layout(set = 0, binding = 4) uniform sampler2D probe_normal_tex;
layout(r8ui, set = 0, binding = 5) uniform readonly uimage2D history_length_image;
layout(rg16f, set = 0, binding = 6) uniform readonly image2D probe_noise_image; // nextgi_gate_noise().

layout(push_constant, std430) uniform Params {
	mat4 inv_projection;
	ivec2 probe_size; // Texel grid: probe_stride texels per axis per probe.
	ivec2 screen_size;
	float depth_threshold;
	float normal_power;
	uint probe_stride; // Texels per probe axis (1 for NextGIGather's probe means, #313 Part B).
	uint probe_extent; // Screen pixels per probe axis (16).
}
params;

vec3 nextgi_denoise_view_position(vec2 p_uv, float p_depth) {
	return nextgi_view_reconstruct(params.inv_projection, p_uv, p_depth);
}

// Screen pixel whose guide describes a probe. Matches the gather's anchor for the same tile.
vec2 nextgi_denoise_probe_uv(ivec2 p_probe) {
	return (vec2(nextgi_denoise_anchor(p_probe, int(params.probe_extent), params.screen_size)) + 0.5) / vec2(params.screen_size);
}

// Precomputed 16x16 depth-gated tile-average normal (view space) from MODE_PROBE_NORMAL.
// Falls back to the anchor texel normal when probe_normal_tex is unpopulated.
vec3 nextgi_denoise_spatial_probe_normal(ivec2 p_probe, float p_center_depth, vec3 p_center_view_pos) {
	ivec2 pn_size = textureSize(probe_normal_tex, 0);
	if (p_probe.x >= 0 && p_probe.y >= 0 && p_probe.x < pn_size.x && p_probe.y < pn_size.y) {
		vec4 enc = texelFetch(probe_normal_tex, p_probe, 0);
		if (enc.a > 0.5) {
			vec3 raw_pn = enc.xyz * 2.0 - 1.0;
			if (dot(raw_pn, raw_pn) > 1e-10) {
				return normalize(raw_pn);
			}
		}
	}
	vec2 uv = nextgi_denoise_probe_uv(p_probe);
	vec3 raw_c = textureLod(normal_roughness_tex, uv, 0.0).xyz * 2.0 - 1.0;
	return length(raw_c) > 1e-5 ? normalize(raw_c) : vec3(0.0, 0.0, 1.0);
}

const ivec2 NEXTGI_DENOISE_KERNEL[9] = {
	ivec2(-1, -1), ivec2(0, -1), ivec2(1, -1),
	ivec2(-1, 0), ivec2(0, 0), ivec2(1, 0),
	ivec2(-1, 1), ivec2(0, 1), ivec2(1, 1)
};

void main() {
	ivec2 texel = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(texel, params.probe_size))) {
		return;
	}

	const int stride = int(params.probe_stride);
	const ivec2 probe = texel / stride;
	const ivec2 ray = texel - probe * stride;
	const ivec2 probe_count = params.probe_size / stride;

	vec2 uv = nextgi_denoise_probe_uv(probe);
	float depth = textureLod(depth_tex, uv, 0.0).r;
	vec4 center = textureLod(probe_radiance, (vec2(texel) + 0.5) / vec2(params.probe_size), 0.0);
	if (depth <= 0.0 || center.a <= 0.0) {
		imageStore(probe_radiance_out, texel, vec4(0.0));
		return;
	}
	vec3 view_pos = nextgi_denoise_view_position(uv, depth);
	vec3 normal = nextgi_denoise_spatial_probe_normal(probe, depth, view_pos);
	float probe_depth = max(abs(view_pos.z), 1e-4);

	vec4 ring[9]; // rgb: accumulated radiance, a: plane and normal weight.
	vec2 ring_noise[9]; // x: one frame's relative variance, y: history length.
	for (int i = 0; i < 9; i++) {
		ring[i] = vec4(0.0);
		ring_noise[i] = vec2(0.0);
		ivec2 q_probe = probe + NEXTGI_DENOISE_KERNEL[i];
		if (any(lessThan(q_probe, ivec2(0))) || any(greaterThanEqual(q_probe, probe_count))) {
			continue;
		}

		ivec2 q_texel = q_probe * stride + ray;
		vec2 q_uv = nextgi_denoise_probe_uv(q_probe);
		float q_depth = textureLod(depth_tex, q_uv, 0.0).r;
		vec4 q_radiance = textureLod(probe_radiance, (vec2(q_texel) + 0.5) / vec2(params.probe_size), 0.0);
		if (q_depth <= 0.0 || q_radiance.a <= 0.0) {
			continue;
		}
		vec3 q_pos = nextgi_denoise_view_position(q_uv, q_depth);
		vec3 q_normal = nextgi_denoise_spatial_probe_normal(q_probe, q_depth, q_pos);

		float plane_distance = min(abs(dot(q_pos - view_pos, normal)), abs(dot(q_pos - view_pos, q_normal)));
		float w_depth = exp(-plane_distance / (params.depth_threshold * probe_depth));
		float w_normal = pow(max(dot(normal, q_normal), 0.0), params.normal_power);
		float w = w_depth * w_normal;

		ring[i] = vec4(q_radiance.rgb, w);
		ring_noise[i] = vec2(imageLoad(probe_noise_image, q_texel).r, float(imageLoad(history_length_image, q_probe).r));
	}

	imageStore(probe_radiance_out, texel, vec4(nextgi_gate_filter(ring, ring_noise), center.a));
}

#elif defined(MODE_PROBE_TEMPORAL)

layout(set = 0, binding = 0) uniform sampler2D probe_radiance;
layout(rgba16f, set = 0, binding = 1) uniform image2D probe_radiance_out;
layout(set = 0, binding = 2) uniform sampler2D probe_history;
layout(set = 0, binding = 3) uniform sampler2D depth_tex;
layout(set = 0, binding = 4) uniform sampler2D normal_roughness_tex;
layout(set = 0, binding = 5) uniform sampler2D velocity_tex;
layout(set = 0, binding = 6, std430) restrict readonly buffer NextGIDenoiseResetMask {
	uint data[];
}
reset_mask;
layout(r8ui, set = 0, binding = 7) uniform writeonly uimage2D history_length_image;
layout(rgba16f, set = 0, binding = 9) uniform image2D debug_variance_image;
layout(rgba16f, set = 0, binding = 10) uniform image2D debug_history_image;
layout(rgba16f, set = 0, binding = 11) uniform image2D debug_rejected_image;
layout(r8ui, set = 0, binding = 12) uniform readonly uimage2D history_length_prev;
layout(set = 0, binding = 13) uniform sampler2D prev_probe_normal_tex;
layout(set = 0, binding = 14) uniform sampler2D cur_probe_normal_tex;
layout(rg16f, set = 0, binding = 15) uniform writeonly image2D probe_noise_image; // nextgi_gate_noise().
layout(rg16f, set = 0, binding = 16) uniform readonly image2D probe_noise_prev;

layout(set = 0, binding = 8, std430) restrict readonly buffer NextGIDenoiseTemporalParams {
	mat4 prev_view_proj;
	mat4 inv_view_proj;
	vec4 camera_pos;
	vec4 prev_camera_pos;
}
temporal;

layout(push_constant, std430) uniform Params {
	ivec2 probe_size;
	ivec2 screen_size;
	float depth_tolerance;
	float normal_tolerance;
	uint history_cap;
	uint velocity_enabled;
	uint probe_stride;
	uint probe_extent;
	uint debug_views;
	uint write_state; // 0 for a second signal of the same probes: the history length and the noise stay the radiance's.
}
params;

vec3 nextgi_denoise_world_position(vec2 p_uv, float p_depth) {
	return nextgi_view_reconstruct(temporal.inv_view_proj, p_uv, p_depth);
}

vec2 nextgi_denoise_probe_uv(ivec2 p_probe) {
	return (vec2(nextgi_denoise_anchor(p_probe, int(params.probe_extent), params.screen_size)) + 0.5) / vec2(params.screen_size);
}

// Precomputed 16x16 depth-gated tile-average normal (view space) matching MODE_PROBE_SPATIAL and the gather.
vec3 nextgi_denoise_temporal_probe_normal(ivec2 p_probe, float p_center_dist) {
	ivec2 pn_size = textureSize(cur_probe_normal_tex, 0);
	if (p_probe.x >= 0 && p_probe.y >= 0 && p_probe.x < pn_size.x && p_probe.y < pn_size.y) {
		vec4 enc = texelFetch(cur_probe_normal_tex, p_probe, 0);
		if (enc.a > 0.5) {
			vec3 raw_pn = enc.xyz * 2.0 - 1.0;
			if (dot(raw_pn, raw_pn) > 1e-10) {
				return normalize(raw_pn);
			}
		}
	}
	vec2 uv = nextgi_denoise_probe_uv(p_probe);
	vec3 raw_c = textureLod(normal_roughness_tex, uv, 0.0).xyz * 2.0 - 1.0;
	return length(raw_c) > 1e-5 ? normalize(raw_c) : vec3(0.0, 0.0, 1.0);
}

void main() {
	ivec2 texel = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(texel, params.probe_size))) {
		return;
	}

	const int stride = int(params.probe_stride);
	const ivec2 probe = texel / stride;
	const ivec2 ray = texel - probe * stride;
	const ivec2 probe_count = params.probe_size / stride;
	const uint probe_index = uint(probe.y) * uint(probe_count.x) + uint(probe.x);

	vec2 uv = nextgi_denoise_probe_uv(probe);
	float depth = textureLod(depth_tex, uv, 0.0).r;
	vec4 current = textureLod(probe_radiance, (vec2(texel) + 0.5) / vec2(params.probe_size), 0.0);
	if (depth <= 0.0 || current.a <= 0.0) {
		if (params.debug_views != 0u) {
			imageStore(debug_variance_image, texel, vec4(0.0, 0.0, 0.0, 1.0));
			imageStore(debug_history_image, texel, vec4(0.0, 0.0, 0.0, 1.0));
			imageStore(debug_rejected_image, texel, vec4(0.0, 0.0, 0.0, 1.0));
		}
		imageStore(probe_radiance_out, texel, vec4(0.0));
		if (params.write_state != 0u) {
			imageStore(probe_noise_image, texel, vec4(0.0));
			if (ray.x == 0 && ray.y == 0) {
				imageStore(history_length_image, probe, uvec4(0u));
			}
		}
		return;
	}
	vec4 nr_sample = textureLod(normal_roughness_tex, uv, 0.0);
	vec3 world = nextgi_denoise_world_position(uv, depth);
	float distance_to_camera = length(world - temporal.camera_pos.xyz);
	vec3 normal = nextgi_denoise_temporal_probe_normal(probe, distance_to_camera);

	// Reproject: dynamic texels follow the prepass velocity (guarding the (-1, -1) unwritten sentinel),
	// static ones use the previous view-projection. The history lies between the probes of the previous frame:
	// a curve through the 4x4 around it, gated by depth and tile-normal compatibility, so smooth camera motion
	// over craggy surfaces accumulates without blur, integer-tile popping or false resets. The inner 2x2 decides
	// whether there is a history, so true disocclusions reset.
	bool have_prev = false;
	vec2 prev_pixel = vec2(0.0);
	ivec2 anchor = nextgi_denoise_anchor(probe, int(params.probe_extent), params.screen_size);
	if (params.velocity_enabled != 0u && nr_sample.a > 0.5) {
		vec2 motion = textureLod(velocity_tex, uv, 0.0).xy;
		if (!(abs(motion.x + 1.0) < 1e-4 && abs(motion.y + 1.0) < 1e-4)) {
			prev_pixel = (vec2(anchor) + 0.5) + motion * vec2(params.screen_size);
			have_prev = true;
		}
	}
	if (!have_prev) {
		vec3 prev_uv_depth = nextgi_view_project(temporal.prev_view_proj, world);
		if (prev_uv_depth.z >= 0.0) {
			prev_pixel = prev_uv_depth.xy * vec2(params.screen_size);
			have_prev = true;
		}
	}

	bool reset = reset_mask.data[probe_index] != 0u;
	if (!have_prev || prev_pixel.x < 0.0 || prev_pixel.y < 0.0 || prev_pixel.x >= float(params.screen_size.x) || prev_pixel.y >= float(params.screen_size.y)) {
		reset = true;
	}

	float previous_distance = length(world - temporal.prev_camera_pos.xyz);
	vec4 history = vec4(0.0);
	vec2 history_noise = vec2(0.0);
	uint history_length = 0u;
	if (!reset) {
		vec2 prev_probe_f = nextgi_denoise_previous_probe(probe, prev_pixel, int(params.probe_extent), params.screen_size);
		ivec2 base_probe = ivec2(floor(prev_probe_f));
		vec2 frac_probe = clamp(prev_probe_f - vec2(base_probe), vec2(0.0), vec2(1.0));
		vec4 hist_taps[16]; // rgb: light, a: how well the probe matches, 0 for a rejected one.
		vec2 hist_noise_accum = vec2(0.0);
		float hist_len_accum = 0.0;
		float hist_weight_sum = 0.0;
		float valid_bw = 0.0;
		for (int i = 0; i < 16; i++) {
			hist_taps[i] = vec4(0.0);
			ivec2 offset = ivec2(i % 4, i / 4) - 1;
			ivec2 c_probe = base_probe + offset;
			if (c_probe.x < 0 || c_probe.y < 0 || c_probe.x >= probe_count.x || c_probe.y >= probe_count.y) {
				continue;
			}
			ivec2 c_texel = c_probe * stride + ray;
			vec4 c_hist = texelFetch(probe_history, c_texel, 0);
			// Depth rejection: the history's stored distance is from the camera that wrote it.
			float max_d_err = params.depth_tolerance * max(c_hist.a, 1e-4);
			if (c_hist.a <= 0.0 || abs(previous_distance - c_hist.a) > max_d_err) {
				continue;
			}
			// Normal rejection: compare against the previous frame's stored probe tile normal so
			// disoccluded pixels behind moving foreground stems reject stale occluder radiance.
			float nw = 1.0;
			vec4 prev_n_sample = texelFetch(prev_probe_normal_tex, c_probe, 0);
			if (prev_n_sample.a > 0.5) {
				vec3 prev_raw = prev_n_sample.xyz * 2.0 - 1.0;
				vec3 prev_normal = length(prev_raw) > 1e-5 ? normalize(prev_raw) : vec3(0.0, 0.0, 1.0);
				float ndot = dot(normal, prev_normal);
				if (ndot < params.normal_tolerance) {
					continue;
				}
				nw = pow(clamp(ndot, 0.0, 1.0), 2.0);
			}
			float dw = 1.0 - clamp(abs(previous_distance - c_hist.a) / max(max_d_err, 1e-4), 0.0, 1.0);
			hist_taps[i] = vec4(c_hist.rgb, (0.25 + 0.75 * dw) * nw);
			if (offset.x < 0 || offset.y < 0 || offset.x > 1 || offset.y > 1) {
				continue;
			}
			// The noise and the length are no detail to keep: the 2x2 average of them.
			float bw = (offset.x == 0 ? (1.0 - frac_probe.x) : frac_probe.x) * (offset.y == 0 ? (1.0 - frac_probe.y) : frac_probe.y);
			float w = bw * hist_taps[i].a;
			hist_noise_accum += imageLoad(probe_noise_prev, c_texel).rg * w;
			hist_len_accum += float(imageLoad(history_length_prev, c_probe).r) * w;
			hist_weight_sum += w;
			valid_bw += bw;
		}
		if (hist_weight_sum > 1e-5 && valid_bw >= 0.5) {
			history.rgb = nextgi_history_lookup(hist_taps, frac_probe);
			history.a = previous_distance;
			history_noise = hist_noise_accum / hist_weight_sum;
			// Double-buffered history length prevents cross-workgroup read/write races when reprojecting.
			history_length = nextgi_gate_history_length(uint(floor(hist_len_accum / hist_weight_sum + 0.5)), params.history_cap);
		} else {
			reset = true;
		}
	}

	// Clamp the history to the depth- and normal-compatible 3x3 neighbourhood's mean +/- 2.5 sigma
	// so dark adjacent geometry does not pull down room-interior history or clip bright lobes.
	vec3 mean = vec3(0.0);
	vec3 mean_sq = vec3(0.0);
	float count = 0.0;
	float clamp_normal_tol = max(params.normal_tolerance - 0.15, 0.5);
	for (int y = -1; y <= 1; y++) {
		for (int x = -1; x <= 1; x++) {
			ivec2 q_probe = probe + ivec2(x, y);
			if (any(lessThan(q_probe, ivec2(0))) || any(greaterThanEqual(q_probe, probe_count))) {
				continue;
			}
			if (x != 0 || y != 0) {
				vec2 q_uv = nextgi_denoise_probe_uv(q_probe);
				float q_depth = textureLod(depth_tex, q_uv, 0.0).r;
				if (q_depth <= 0.0) {
					continue;
				}
				vec3 q_world = nextgi_denoise_world_position(q_uv, q_depth);
				float q_dist = length(q_world - temporal.camera_pos.xyz);
				if (abs(q_dist - distance_to_camera) > params.depth_tolerance * max(distance_to_camera, 1e-4)) {
					continue;
				}
				vec3 q_normal = nextgi_denoise_temporal_probe_normal(q_probe, q_dist);
				if (dot(normal, q_normal) < clamp_normal_tol) {
					continue;
				}
			}
			vec3 sample_rgb = textureLod(probe_radiance, (vec2(q_probe * stride + ray) + 0.5) / vec2(params.probe_size), 0.0).rgb;
			mean += sample_rgb;
			mean_sq += sample_rgb * sample_rgb;
			count += 1.0;
		}
	}
	vec3 out_rgb = current.rgb;
	vec2 out_noise = vec2(0.0);
	vec3 debug_sigma = vec3(0.0);
	if (count > 0.0) {
		mean /= count;
		vec3 variance = max(mean_sq / count - mean * mean, vec3(0.0));
		debug_sigma = sqrt(variance);
		out_rgb = nextgi_gate_accumulate(current.rgb, history.rgb, history_noise.y, history_length, params.history_cap, mean, debug_sigma, count);
		out_noise = nextgi_gate_noise(current.rgb, out_rgb, history_noise, history_length, params.history_cap, mean);
	}

	// Optional debug views (#53): variance, history length and rejection. Values are written per
	// texel so the debug copy can show the full trace resolution.
	if (params.debug_views != 0u) {
		imageStore(debug_variance_image, texel, vec4(debug_sigma, 1.0));
		imageStore(debug_history_image, texel, vec4(float(history_length) / 255.0, 0.0, 0.0, 1.0));
		imageStore(debug_rejected_image, texel, vec4(reset ? 1.0 : 0.0, 0.0, 0.0, 1.0));
	}

	imageStore(probe_radiance_out, texel, vec4(out_rgb, distance_to_camera));
	if (params.write_state != 0u) {
		imageStore(probe_noise_image, texel, vec4(out_noise, 0.0, 0.0));
		if (ray.x == 0 && ray.y == 0) {
			imageStore(history_length_image, probe, uvec4(min(history_length, 255u)));
		}
	}
}

#elif defined(MODE_STABILIZE)

layout(set = 0, binding = 0) uniform sampler2D current_tex;
layout(set = 0, binding = 1) uniform sampler2D previous_tex;
layout(rgba16f, set = 0, binding = 2) uniform writeonly image2D output_image;
layout(set = 0, binding = 3) uniform sampler2D depth_tex;
layout(set = 0, binding = 4) uniform sampler2D normal_roughness_tex;
layout(set = 0, binding = 5) uniform sampler2D velocity_tex;
layout(set = 0, binding = 6, std430) restrict readonly buffer NextGIDenoiseStabilizeParams {
	mat4 prev_view_proj;
	mat4 inv_view_proj;
	vec4 camera_pos;
	vec4 prev_camera_pos;
}
temporal;
layout(set = 0, binding = 7) uniform sampler2D prev_dist_tex;
layout(r16f, set = 0, binding = 8) uniform writeonly image2D cur_dist_image;

layout(push_constant, std430) uniform Params {
	ivec2 screen_size;
	float blend_weight; // Fixed and at most 0.5: this pass never accumulates.
	uint stabilizer_enabled;
	uint velocity_enabled;
	uint pad0;
	uint pad1;
	uint pad2;
}
params;

void main() {
	ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(pixel, params.screen_size))) {
		return;
	}

	vec2 uv = (vec2(pixel) + 0.5) / vec2(params.screen_size);
	vec4 current = textureLod(current_tex, uv, 0.0);
	float depth = textureLod(depth_tex, uv, 0.0).r;
	if (depth <= 0.0) {
		imageStore(cur_dist_image, pixel, vec4(0.0));
		imageStore(output_image, pixel, current);
		return;
	}

	vec3 world = nextgi_view_reconstruct(temporal.inv_view_proj, uv, depth);
	float cur_dist = length(world - temporal.camera_pos.xyz);
	imageStore(cur_dist_image, pixel, vec4(cur_dist, 0.0, 0.0, 0.0));

	vec4 result = current;
	if (params.stabilizer_enabled != 0u) {
		vec4 nr = textureLod(normal_roughness_tex, uv, 0.0);
		vec3 raw_n = nr.xyz * 2.0 - 1.0;
		vec3 normal = length(raw_n) > 1e-5 ? normalize(raw_n) : vec3(0.0, 0.0, 1.0);

		bool have_prev = false;
		vec2 prev_uv = uv;
		if (params.velocity_enabled != 0u && nr.a > 0.5) {
			vec2 motion = textureLod(velocity_tex, uv, 0.0).xy;
			if (!(abs(motion.x + 1.0) < 1e-4 && abs(motion.y + 1.0) < 1e-4)) {
				prev_uv = uv + motion;
				have_prev = true;
			}
		}
		if (!have_prev) {
			vec3 proj = nextgi_view_project(temporal.prev_view_proj, world);
			if (proj.z >= 0.0) {
				prev_uv = proj.xy;
				have_prev = true;
			}
		}

		if (have_prev && all(greaterThanEqual(prev_uv, vec2(0.0))) && all(lessThanEqual(prev_uv, vec2(1.0)))) {
			// Verify the entire 2x2 bilinear footprint in prev_dist_tex so linear sampling of
			// previous_tex cannot bleed foreground occluder radiance onto disoccluded background.
			float prev_dist = length(world - temporal.prev_camera_pos.xyz);
			float max_dist_err = 0.08 * max(prev_dist, 0.05);
			vec2 pf = prev_uv * vec2(params.screen_size) - 0.5;
			ivec2 p0 = ivec2(floor(pf));
			bool depth_valid = true;
			for (int dy = 0; dy <= 1; dy++) {
				for (int dx = 0; dx <= 1; dx++) {
					ivec2 pc = clamp(p0 + ivec2(dx, dy), ivec2(0), params.screen_size - ivec2(1));
					float sd = texelFetch(prev_dist_tex, pc, 0).r;
					if (sd <= 0.0 || abs(prev_dist - sd) > max_dist_err) {
						depth_valid = false;
					}
				}
			}

			if (depth_valid) {
				// Clamp previous output to depth- and normal-compatible 3x3 neighbors only so
				// nearby moving foreground foliage cannot widen the clamp box on background rock.
				float max_cur_err = 0.08 * max(cur_dist, 0.05);
				vec3 min_rgb = current.rgb;
				vec3 max_rgb = current.rgb;
				for (int y = -1; y <= 1; y++) {
					for (int x = -1; x <= 1; x++) {
						if (x == 0 && y == 0) {
							continue;
						}
						ivec2 q = clamp(pixel + ivec2(x, y), ivec2(0), params.screen_size - ivec2(1));
						vec2 q_uv = (vec2(q) + 0.5) / vec2(params.screen_size);
						float q_depth = textureLod(depth_tex, q_uv, 0.0).r;
						if (q_depth <= 0.0) {
							continue;
						}
						vec3 q_raw = textureLod(normal_roughness_tex, q_uv, 0.0).xyz * 2.0 - 1.0;
						vec3 q_normal = length(q_raw) > 1e-5 ? normalize(q_raw) : vec3(0.0, 0.0, 1.0);
						if (dot(normal, q_normal) < 0.85) {
							continue;
						}
						vec3 q_world = nextgi_view_reconstruct(temporal.inv_view_proj, q_uv, q_depth);
						float q_dist = length(q_world - temporal.camera_pos.xyz);
						if (abs(q_dist - cur_dist) > max_cur_err) {
							continue;
						}
						vec3 c = textureLod(current_tex, q_uv, 0.0).rgb;
						min_rgb = min(min_rgb, c);
						max_rgb = max(max_rgb, c);
					}
				}
				vec3 previous = clamp(textureLod(previous_tex, prev_uv, 0.0).rgb, min_rgb, max_rgb);
				result = vec4(mix(previous, current.rgb, clamp(params.blend_weight, 0.0, 0.5)), current.a);
			}
		}
	}
	imageStore(output_image, pixel, result);
}

#elif defined(MODE_PROBE_NORMAL)

layout(set = 0, binding = 0) uniform sampler2D depth_tex;
layout(set = 0, binding = 1) uniform sampler2D normal_roughness_tex;
layout(rgba8, set = 0, binding = 2) uniform writeonly image2D probe_normal_out;

layout(push_constant, std430) uniform Params {
	mat4 inv_projection;
	ivec2 screen_size;
	ivec2 probe_count;
	uint probe_extent;
	uint pad0;
	uint pad1;
	uint pad2;
}
params;

shared float sh_anchor_depth;
shared float sh_anchor_dist;
shared vec3 sh_anchor_n;
shared vec3 sh_n[256];

void main() {
	ivec2 probe = ivec2(gl_WorkGroupID.xy);
	if (any(greaterThanEqual(probe, params.probe_count))) {
		return;
	}
	uint lx = gl_LocalInvocationID.x;
	uint ly = gl_LocalInvocationID.y;
	uint lid = ly * 16u + lx;
	ivec2 max_coord = params.screen_size - ivec2(1);
	if (lid == 0u) {
		ivec2 anchor = min(probe * int(params.probe_extent) + int(params.probe_extent) / 2, max_coord);
		float d = texelFetch(depth_tex, anchor, 0).r;
		if (d <= 0.0 || textureSize(normal_roughness_tex, 0) != params.screen_size) {
			sh_anchor_depth = 0.0;
			sh_anchor_dist = 0.0;
			sh_anchor_n = vec3(0.0, 0.0, 1.0);
		} else {
			sh_anchor_depth = d;
			vec2 uv = (vec2(anchor) + 0.5) / vec2(params.screen_size);
			sh_anchor_dist = max(length(nextgi_view_reconstruct(params.inv_projection, uv, d)), 0.05);
			vec3 raw = texelFetch(normal_roughness_tex, anchor, 0).xyz * 2.0 - 1.0;
			sh_anchor_n = dot(raw, raw) > 1e-10 ? normalize(raw) : vec3(0.0, 0.0, 1.0);
		}
	}
	barrier();
	if (sh_anchor_depth <= 0.0) {
		if (lid == 0u) {
			imageStore(probe_normal_out, probe, vec4(0.0));
		}
		return;
	}

	ivec2 px = probe * int(params.probe_extent) + ivec2(int(lx), int(ly));
	vec3 contrib = vec3(0.0);
	if (px.x < params.screen_size.x && px.y < params.screen_size.y) {
		float q_depth = texelFetch(depth_tex, px, 0).r;
		if (q_depth > 0.0) {
			vec2 q_uv = (vec2(px) + 0.5) / vec2(params.screen_size);
			float q_dist = length(nextgi_view_reconstruct(params.inv_projection, q_uv, q_depth));
			if (abs(q_dist - sh_anchor_dist) <= 0.05 * sh_anchor_dist) {
				vec3 raw_q = texelFetch(normal_roughness_tex, px, 0).xyz * 2.0 - 1.0;
				if (dot(raw_q, raw_q) > 1e-10) {
					vec2 d_px = vec2(int(lx) - int(params.probe_extent) / 2, int(ly) - int(params.probe_extent) / 2);
					float gw = exp(-0.5 * dot(d_px, d_px) / 12.25);
					contrib = normalize(raw_q) * gw;
				}
			}
		}
	}
	sh_n[lid] = contrib;
	for (uint s = 128u; s > 0u; s >>= 1u) {
		barrier();
		if (lid < s) {
			sh_n[lid] += sh_n[lid + s];
		}
	}
	if (lid == 0u) {
		vec3 sum = sh_n[0];
		vec3 avg_n = dot(sum, sum) > 1e-6 ? normalize(sum) : sh_anchor_n;
		imageStore(probe_normal_out, probe, vec4(avg_n * 0.5 + 0.5, 1.0));
	}
}

#endif // MODE_PROBE_NORMAL

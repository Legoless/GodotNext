#[compute]

#version 450

#VERSION_DEFINES

// Clean-room per-pixel velocity-based camera & object motion blur
// (tile-max + 3x3 neighbor-max + depth-aware scatter-as-gather reconstruction).

#define MB_TILE_PX 16
#define MB_FLAG_ORTHOGONAL (1u << 0)
#define MB_FLAG_RESET (1u << 1)
#define MB_MAX_HDR 64000.0

layout(push_constant, std430) uniform Params {
	ivec2 color_size;
	ivec2 tile_size;
	float velocity_scale;
	float max_velocity_uv;
	float z_near;
	float z_far;
	uint flags;
	uint frame_index;
	int sample_count;
	float pad;
}
params;

vec3 sanitize_hdr(vec3 c) {
	bvec3 bad = bvec3(isnan(c.x) || isinf(c.x), isnan(c.y) || isinf(c.y), isnan(c.z) || isinf(c.z));
	return clamp(mix(c, vec3(0.0), bad), vec3(0.0), vec3(MB_MAX_HDR));
}

vec2 sanitize_vec2(vec2 v) {
	bvec2 bad = bvec2(isnan(v.x) || isinf(v.x), isnan(v.y) || isinf(v.y));
	return mix(v, vec2(0.0), bad);
}

// Godot RD reverse-Z: raw_d = 1.0 at z_near, 0.0 at z_far / sky.
float linearize_depth(float raw_d) {
	if (raw_d <= 1e-7) {
		return params.z_far;
	}
	if ((params.flags & MB_FLAG_ORTHOGONAL) != 0u) {
		return clamp(params.z_near + (1.0 - clamp(raw_d, 0.0, 1.0)) * (params.z_far - params.z_near), params.z_near, params.z_far);
	}
	float denom = max(params.z_near + clamp(raw_d, 0.0, 1.0) * (params.z_far - params.z_near), 1e-6);
	return clamp((params.z_near * params.z_far) / denom, params.z_near, params.z_far);
}

vec2 scale_and_clamp_velocity(vec2 raw_vel) {
	vec2 v = sanitize_vec2(raw_vel) * params.velocity_scale;
	float len = length(v);
	if (len > params.max_velocity_uv && len > 1e-6) {
		v *= params.max_velocity_uv / len;
	}
	return v;
}

#ifdef MODE_TILE_MAX

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform sampler2D velocity_tex;
layout(rg16f, set = 0, binding = 1) uniform restrict writeonly image2D tile_max_out;

shared vec2 s_max_vel[64];

void main() {
	ivec2 tile = ivec2(gl_WorkGroupID.xy);
	if (any(greaterThanEqual(tile, params.tile_size))) {
		return;
	}

	uint tid = gl_LocalInvocationIndex;
	vec2 best_v = vec2(0.0);
	float best_l2 = 0.0;

	if ((params.flags & MB_FLAG_RESET) == 0u) {
		ivec2 base_px = tile * MB_TILE_PX + ivec2(gl_LocalInvocationID.xy) * 2;
		vec2 inv_color = 1.0 / vec2(params.color_size);
		for (int dy = 0; dy < 2; dy++) {
			for (int dx = 0; dx < 2; dx++) {
				ivec2 px = min(base_px + ivec2(dx, dy), params.color_size - ivec2(1));
				vec2 uv = (vec2(px) + 0.5) * inv_color;
				vec2 v = scale_and_clamp_velocity(textureLod(velocity_tex, uv, 0.0).rg);
				float l2 = dot(v, v);
				if (l2 > best_l2) {
					best_l2 = l2;
					best_v = v;
				}
			}
		}
	}

	s_max_vel[tid] = best_v;
	barrier();

	for (uint stride = 32u; stride > 0u; stride >>= 1u) {
		if (tid < stride) {
			vec2 other = s_max_vel[tid + stride];
			if (dot(other, other) > dot(s_max_vel[tid], s_max_vel[tid])) {
				s_max_vel[tid] = other;
			}
		}
		barrier();
	}

	if (tid == 0u) {
		imageStore(tile_max_out, tile, vec4(s_max_vel[0], 0.0, 0.0));
	}
}

#elif defined(MODE_NEIGHBOR_MAX)

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform sampler2D tile_max_tex;
layout(rg16f, set = 0, binding = 1) uniform restrict writeonly image2D neighbor_max_out;

void main() {
	ivec2 tile = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(tile, params.tile_size))) {
		return;
	}

	ivec2 max_tile = params.tile_size - ivec2(1);
	vec2 best_v = vec2(0.0);
	float best_l2 = 0.0;

	for (int dy = -1; dy <= 1; dy++) {
		for (int dx = -1; dx <= 1; dx++) {
			ivec2 tc = clamp(tile + ivec2(dx, dy), ivec2(0), max_tile);
			vec2 v = sanitize_vec2(texelFetch(tile_max_tex, tc, 0).rg);
			float l2 = dot(v, v);
			if (l2 > best_l2) {
				best_l2 = l2;
				best_v = v;
			}
		}
	}

	imageStore(neighbor_max_out, tile, vec4(best_v, 0.0, 0.0));
}

#else // MODE_RECONSTRUCT

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform sampler2D color_tex;
layout(set = 0, binding = 1) uniform sampler2D depth_tex;
layout(set = 0, binding = 2) uniform sampler2D velocity_tex;
layout(set = 0, binding = 3) uniform sampler2D neighbor_max_tex;
layout(rgba16f, set = 0, binding = 4) uniform restrict writeonly image2D output_color;

float interleaved_gradient_noise(vec2 px, uint frame) {
	vec2 p = px + vec2(float(frame & 63u) * 5.588238);
	return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715))));
}

float soft_depth_compare(float z_a, float z_b) {
	float scale = max(0.04 * min(z_a, z_b), 0.02);
	return clamp(1.0 - (z_a - z_b) / scale, 0.0, 1.0);
}

float cone_weight(float dist, float speed) {
	return clamp(1.0 - dist / max(speed, 1e-4), 0.0, 1.0);
}

float cylinder_weight(float dist, float speed) {
	return 1.0 - smoothstep(0.95 * speed, 1.05 * speed, dist);
}

void main() {
	ivec2 px = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(px, params.color_size))) {
		return;
	}

	vec2 inv_size = 1.0 / vec2(params.color_size);
	vec2 uv = (vec2(px) + 0.5) * inv_size;
	vec4 c0_rgba = textureLod(color_tex, uv, 0.0);
	vec3 c0 = sanitize_hdr(c0_rgba.rgb);

	if ((params.flags & MB_FLAG_RESET) != 0u || params.velocity_scale <= 1e-5) {
		imageStore(output_color, px, vec4(c0, c0_rgba.a));
		return;
	}

	ivec2 tile = clamp(px / MB_TILE_PX, ivec2(0), params.tile_size - ivec2(1));
	vec2 v_n = sanitize_vec2(texelFetch(neighbor_max_tex, tile, 0).rg);
	vec2 v_n_px = v_n * vec2(params.color_size);
	float speed_n_px = length(v_n_px);

	// Fast pass-through for static tiles (< 0.5 px motion): zero softening and minimal cost.
	if (speed_n_px < 0.5) {
		imageStore(output_color, px, vec4(c0, c0_rgba.a));
		return;
	}

	vec2 v_c = scale_and_clamp_velocity(textureLod(velocity_tex, uv, 0.0).rg);
	float speed_c_px = max(length(v_c * vec2(params.color_size)), 0.5);
	float z_c = linearize_depth(textureLod(depth_tex, uv, 0.0).r);

	// Half-shutter symmetric blur span centered on current frame.
	vec2 half_span = v_n * 0.5;
	float jitter = interleaved_gradient_noise(vec2(px), params.frame_index) - 0.5;

	int half_samples = clamp((params.sample_count - 1) / 2, 2, 9);
	float inv_half = 1.0 / float(half_samples);

	// Center sample carries baseline weight proportional to inverse local speed.
	float w_center = 1.0 / max(speed_c_px, 1.0);
	vec3 accum = c0 * w_center;
	float w_sum = w_center;

	for (int i = 1; i <= half_samples; i++) {
		float t = (float(i) + jitter) * inv_half;
		t = clamp(t, 0.0, 1.0);

		for (int s = -1; s <= 1; s += 2) {
			vec2 offset_uv = half_span * (float(s) * t);
			vec2 suv = clamp(uv + offset_uv, vec2(0.0), vec2(1.0));
			float dist_px = length(offset_uv * vec2(params.color_size));

			vec3 c_s = sanitize_hdr(textureLod(color_tex, suv, 0.0).rgb);
			float z_s = linearize_depth(textureLod(depth_tex, suv, 0.0).r);
			vec2 v_s = scale_and_clamp_velocity(textureLod(velocity_tex, suv, 0.0).rg);
			float speed_s_px = length(v_s * vec2(params.color_size));

			float fg = soft_depth_compare(z_c, z_s);
			float bg = soft_depth_compare(z_s, z_c);

			// Scatter-as-gather weight: foreground blurs over background, background does not bleed over sharp foreground.
			float w = fg * cone_weight(dist_px, speed_s_px) +
					bg * cone_weight(dist_px, speed_c_px) +
					cylinder_weight(dist_px, speed_s_px) * cylinder_weight(dist_px, speed_c_px) * 2.0;

			accum += c_s * w;
			w_sum += w;
		}
	}

	vec3 out_rgb = sanitize_hdr(accum / max(w_sum, 1e-5));
	imageStore(output_color, px, vec4(out_rgb, c0_rgba.a));
}

#endif

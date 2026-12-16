#[compute]

#version 450

#VERSION_DEFINES

// Clean-room per-pixel velocity-based camera & object motion blur
// (tile-max + swept neighbor-max + depth-aware scatter-as-gather reconstruction).

#define MB_FLAG_ORTHOGONAL (1u << 0)
#define MB_FLAG_RESET (1u << 1)
#define MB_FLAG_TSR_RECEIVER (1u << 2)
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
	int tile_px;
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

float velocity_length_squared_px(vec2 v) {
	vec2 pixels = v * vec2(params.color_size);
	return dot(pixels, pixels);
}

vec2 scale_and_clamp_velocity(vec2 raw_vel) {
	vec2 v = sanitize_vec2(raw_vel) * params.velocity_scale;
	// motion_blur_max is a radius relative to viewport width. Reconstruction
	// uses half this velocity on each side of the current pixel.
	float max_span_px = 2.0 * params.max_velocity_uv * float(params.color_size.x);
	float len_px = sqrt(velocity_length_squared_px(v));
	if (len_px > max_span_px && len_px > 1e-6) {
		v *= max_span_px / len_px;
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
		ivec2 base_px = tile * params.tile_px + ivec2(gl_LocalInvocationID.xy);
		vec2 inv_color = 1.0 / vec2(params.color_size);
		for (int dy = 0; dy < params.tile_px; dy += 8) {
			for (int dx = 0; dx < params.tile_px; dx += 8) {
				ivec2 px = min(base_px + ivec2(dx, dy), params.color_size - ivec2(1));
				vec2 uv = (vec2(px) + 0.5) * inv_color;
				vec2 v = scale_and_clamp_velocity(textureLod(velocity_tex, uv, 0.0).rg);
				float l2 = velocity_length_squared_px(v);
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
			if (velocity_length_squared_px(other) > velocity_length_squared_px(s_max_vel[tid])) {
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

	int radius = int(ceil(params.max_velocity_uv * float(params.color_size.x) / float(params.tile_px)));
	ivec2 first = max(tile - radius, ivec2(0));
	ivec2 last = min(tile + radius, params.tile_size - ivec2(1));
	vec2 best_v = vec2(0.0);
	float best_l2 = 0.0;

	for (int y = first.y; y <= last.y; y++) {
		for (int x = first.x; x <= last.x; x++) {
			ivec2 tc = ivec2(x, y);
			vec2 v = sanitize_vec2(texelFetch(tile_max_tex, tc, 0).rg);
			float l2 = velocity_length_squared_px(v);
			if (l2 > best_l2) {
				// Test the tile swept along the half-shutter in both directions.
				// The possible separating axes are X, Y and the normal to the
				// velocity. A fast object in another row must not redirect this blur.
				vec2 delta = vec2(tc - tile);
				vec2 span = v * vec2(params.color_size) / float(params.tile_px);
				if (any(greaterThanEqual(abs(delta), 1.0 + 0.5 * abs(span))) ||
						abs(dot(delta, vec2(-span.y, span.x))) >= abs(span.x) + abs(span.y)) {
					continue;
				}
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
layout(set = 0, binding = 5) uniform sampler2D unfiltered_color_tex;

float interleaved_gradient_noise(vec2 px, uint frame) {
	vec2 p = px + vec2(float(frame & 63u) * 5.588238);
	return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715))));
}

float soft_depth_compare(float z_a, float z_b) {
	float scale = max(0.04 * min(z_a, z_b), 0.02);
	return clamp(1.0 - (z_a - z_b) / scale, 0.0, 1.0);
}

// Check the depth grid that produced the motion vectors. Temporal filtering
// uses nearby source pixels even if the output and internal sizes differ.
const ivec2 MB_NEIGHBORS[4] = { ivec2(1, 0), ivec2(-1, 0), ivec2(0, 1), ivec2(0, -1) };

bool near_foreground(ivec2 pixel, float z) {
	ivec2 bound = textureSize(depth_tex, 0) - 1;
	for (int i = 0; i < 4; i++) {
		ivec2 p = clamp(pixel + 2 * MB_NEIGHBORS[i], ivec2(0), bound);
		float neighbor_z = linearize_depth(texelFetch(depth_tex, p, 0).r);
		if (soft_depth_compare(z, neighbor_z) == 0.0) {
			return true;
		}
	}
	return false;
}

// Reduce subpixel shimmer in the single-frame receiver at an exposed
// contour. Do not mix the moving foreground back into the background.
vec3 receiver_color(ivec2 pixel, float z) {
	ivec2 bound = textureSize(depth_tex, 0) - 1;
	vec3 sum = sanitize_hdr(texelFetch(unfiltered_color_tex, pixel, 0).rgb) * 2.0;
	float weight = 2.0;
	for (int i = 0; i < 4; i++) {
		ivec2 p = clamp(pixel + MB_NEIGHBORS[i], ivec2(0), bound);
		float neighbor_z = linearize_depth(texelFetch(depth_tex, p, 0).r);
		float w = soft_depth_compare(max(z, neighbor_z), min(z, neighbor_z));
		sum += sanitize_hdr(texelFetch(unfiltered_color_tex, p, 0).rgb) * w;
		weight += w;
	}
	return sum / weight;
}

float cone_weight(float dist, float speed) {
	return clamp(1.0 - dist / max(speed, 1e-4), 0.0, 1.0);
}

float cylinder_weight(float dist, float speed) {
	// A stationary tap has no extent. Equal smoothstep edges are undefined.
	return speed > 1e-4 ? 1.0 - smoothstep(0.95 * speed, 1.05 * speed, dist) : 0.0;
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

	ivec2 tile = clamp(px / params.tile_px, ivec2(0), params.tile_size - ivec2(1));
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
	vec2 sweep_axis = v_n_px / speed_n_px;
	ivec2 input_size = textureSize(depth_tex, 0);
	float jitter = interleaved_gradient_noise(vec2(px), params.frame_index) - 0.5;

	int half_samples = clamp((params.sample_count - 1) / 2, 2, 31);
	float inv_half = 1.0 / float(half_samples);
	// A sparse kernel should not assign most of the shutter to a single tap.
	float min_sweep_px = speed_n_px / clamp(float(half_samples) * 0.5, 1.0, 4.0);

	// Center sample carries baseline weight proportional to inverse local speed.
	float w_center = 1.0 / max(speed_c_px, 1.0);
	vec3 accum = c0 * w_center;
	float w_sum = w_center;
	vec4 crossing = vec4(0.0);
	float foreground_coverage = 0.0;

	for (int i = 1; i <= half_samples; i++) {
		float t = (float(i) + jitter) * inv_half;
		t = clamp(t, 0.0, 1.0);

		for (int s = -1; s <= 1; s += 2) {
			vec2 offset_uv = half_span * (float(s) * t);
			vec2 suv = clamp(uv + offset_uv, vec2(0.0), vec2(1.0));
			float dist_px = length(offset_uv * vec2(params.color_size));

			// A bilinear color tap spanning two depths borrows the other surface's
			// color before its velocity can reject the sample. Keep the tap on the
			// selected texel at silhouettes, but filter normally on continuous surfaces.
			vec4 depths = textureGather(depth_tex, suv);
			float nearest = linearize_depth(max(max(depths.x, depths.y), max(depths.z, depths.w)));
			float farthest = linearize_depth(min(min(depths.x, depths.y), min(depths.z, depths.w)));
			vec2 color_uv = suv;
			if (soft_depth_compare(farthest, nearest) == 0.0) {
				color_uv = (floor(suv * vec2(params.color_size)) + 0.5) * inv_size;
			}
			vec3 c_s = sanitize_hdr(textureLod(color_tex, color_uv, 0.0).rgb);
			float z_s = linearize_depth(textureLod(depth_tex, suv, 0.0).r);
			vec2 v_s = scale_and_clamp_velocity(textureLod(velocity_tex, suv, 0.0).rg);
			float speed_s_px = length(v_s * vec2(params.color_size));

			// Depth is linear here. Use the velocity of the nearer surface on both sides
			// of a silhouette, so moving scenery cannot smear over a stationary occluder.
			float fg = soft_depth_compare(z_s, z_c);
			float bg = soft_depth_compare(z_c, z_s);

			// At an occlusion the other surface contributes only for the fraction of
			// the shutter during which the nearer surface can cross this pixel. Do
			// not normalize that coverage by the speed of the stationary background.
			float same_surface = min(fg, bg);
			// Taps are spaced across the fastest tile. At a slower silhouette, only
			// motion along this sweep crosses it. Convert each tap's length to a
			// fraction of the foreground shutter, bounded at low sample counts.
			vec2 near_velocity = (z_s < z_c ? v_s : v_c) * vec2(params.color_size);
			float near_span = abs(dot(near_velocity, sweep_axis));
			float weight = speed_n_px / max(near_span, min_sweep_px);
			float coverage = (1.0 - same_surface) * cylinder_weight(2.0 * dist_px, near_span) * weight;
			// A moving center can also see a slow receiver through an off-center
			// tap. Recover that background before weighting its exposed time.
			vec3 crossing_color = c_s;
			if ((params.flags & MB_FLAG_TSR_RECEIVER) != 0u && z_s > z_c && coverage > 0.0 && speed_c_px >= 4.0 && speed_s_px < 2.0) {
				ivec2 input_px = min(ivec2(suv * vec2(input_size)), input_size - 1);
				if (near_foreground(input_px, z_s)) {
					vec3 receiver = sanitize_hdr(texelFetch(unfiltered_color_tex, input_px, 0).rgb);
					crossing_color = mix(c_s, receiver, 1.0 - smoothstep(0.5, 2.0, speed_s_px));
				}
			}
			crossing += vec4(crossing_color, 1.0) * coverage;
			foreground_coverage += z_s < z_c ? coverage : 0.0;

			// Retain the usual reconstruction weights within a surface.
			float w = fg * cone_weight(dist_px, speed_s_px) +
					bg * cone_weight(dist_px, speed_c_px) +
					cylinder_weight(dist_px, speed_s_px) * cylinder_weight(dist_px, speed_c_px) * 2.0;
			w *= same_surface;

			accum += c_s * w;
			w_sum += w;
		}
	}

	vec3 surface_rgb = accum / max(w_sum, 1e-5);
	// Multiple overlapping depth layers cannot cover more than one shutter.
	float total = max(float(2 * half_samples + 1), crossing.a);

	// At a moving silhouette TSR may have already resolved some foreground
	// color into the nearly still background. Blending that pixel with the
	// same foreground again leaves a thin rim. Recover the shaded receiver
	// at the original depth sample only within the temporal filter footprint.
	if ((params.flags & MB_FLAG_TSR_RECEIVER) != 0u && foreground_coverage > 0.0 && speed_c_px < 2.0 && speed_n_px >= 4.0) {
		ivec2 input_px = min(ivec2(uv * vec2(input_size)), input_size - 1);
		if (near_foreground(input_px, z_c)) {
			float still = 1.0 - smoothstep(0.5, 2.0, speed_c_px);
			float coverage = min(1.0, 2.0 * foreground_coverage / total);
			surface_rgb = mix(surface_rgb, receiver_color(input_px, z_c), still * coverage);
		}
	}
	vec3 out_rgb = sanitize_hdr(surface_rgb + (crossing.rgb - surface_rgb * crossing.a) / total);
	imageStore(output_color, px, vec4(out_rgb, c0_rgba.a));
}

#endif

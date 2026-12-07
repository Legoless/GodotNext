#[compute]

#version 450

#VERSION_DEFINES

// Clean-room 3D bilateral luminance grid for halo-free Local Exposure
// (Paris & Durand 2006 homogeneous bilateral grid: splat -> separable 3D blur).

#define LE_GRID_X 32
#define LE_GRID_Y 18
#define LE_GRID_Z 16
#define LE_MIN_EV -8.0
#define LE_MAX_EV 8.0
#define LE_EV_SPAN (LE_MAX_EV - LE_MIN_EV)
#define LE_FLAG_USE_AUTO_EXPOSURE (1u << 0)
#define LE_MAX_HDR 64000.0

layout(push_constant, std430) uniform Params {
	ivec2 color_size;
	float exposure;
	float auto_exposure_scale;
	float luminance_multiplier;
	float blurred_luminance_blend;
	uint flags;
	float pad;
}
params;

#ifdef MODE_SPLAT

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform sampler2D color_tex;
layout(set = 0, binding = 1) uniform sampler2D auto_exposure_tex;
layout(rg16f, set = 0, binding = 2) uniform restrict writeonly image3D grid_out;

shared uint s_sum_q[LE_GRID_Z];
shared uint s_w_q[LE_GRID_Z];

float hdr_luma(vec3 rgb) {
	bvec3 bad = bvec3(isnan(rgb.x) || isinf(rgb.x), isnan(rgb.y) || isinf(rgb.y), isnan(rgb.z) || isinf(rgb.z));
	vec3 c = clamp(mix(rgb, vec3(0.0), bad), vec3(0.0), vec3(LE_MAX_HDR));
	return dot(c, vec3(0.2126, 0.7152, 0.0722));
}

void main() {
	ivec2 cell = ivec2(gl_WorkGroupID.xy);
	if (cell.x >= LE_GRID_X || cell.y >= LE_GRID_Y) {
		return;
	}

	uint tid = gl_LocalInvocationIndex;
	if (tid < uint(LE_GRID_Z)) {
		s_sum_q[tid] = 0u;
		s_w_q[tid] = 0u;
	}
	barrier();

	float exp_mul = params.exposure * params.luminance_multiplier;
	if ((params.flags & LE_FLAG_USE_AUTO_EXPOSURE) != 0u) {
		float avg_l = max(texelFetch(auto_exposure_tex, ivec2(0, 0), 0).r * params.luminance_multiplier / max(params.auto_exposure_scale, 1e-4), 1e-4);
		exp_mul *= 1.0 / avg_l;
	}

	// Each of 64 threads samples a 2x2 stratified pattern across this cell's UV footprint (256 samples/cell).
	vec2 cell_uv_min = vec2(cell) / vec2(float(LE_GRID_X), float(LE_GRID_Y));
	vec2 cell_uv_size = vec2(1.0 / float(LE_GRID_X), 1.0 / float(LE_GRID_Y));
	const float Q_SCALE = 32768.0;

	for (int sy = 0; sy < 2; sy++) {
		for (int sx = 0; sx < 2; sx++) {
			vec2 sub = (vec2(gl_LocalInvocationID.xy) * 2.0 + vec2(float(sx) + 0.5, float(sy) + 0.5)) / 16.0;
			vec2 uv = clamp(cell_uv_min + sub * cell_uv_size, vec2(0.0), vec2(1.0));
			float lum = hdr_luma(textureLod(color_tex, uv, 0.0).rgb) * exp_mul;
			float log_lum = clamp(log2(max(lum, 1e-4)), LE_MIN_EV, LE_MAX_EV);
			float u_log = (log_lum - LE_MIN_EV) / LE_EV_SPAN; // [0, 1]

			float zf = u_log * float(LE_GRID_Z - 1);
			int z0 = clamp(int(floor(zf)), 0, LE_GRID_Z - 1);
			int z1 = min(z0 + 1, LE_GRID_Z - 1);
			float f = zf - float(z0);
			float w0 = 1.0 - f;
			float w1 = f;

			atomicAdd(s_sum_q[z0], uint(round(u_log * w0 * Q_SCALE)));
			atomicAdd(s_w_q[z0], uint(round(w0 * Q_SCALE)));
			if (z1 != z0) {
				atomicAdd(s_sum_q[z1], uint(round(u_log * w1 * Q_SCALE)));
				atomicAdd(s_w_q[z1], uint(round(w1 * Q_SCALE)));
			} else {
				atomicAdd(s_sum_q[z0], uint(round(u_log * w1 * Q_SCALE)));
				atomicAdd(s_w_q[z0], uint(round(w1 * Q_SCALE)));
			}
		}
	}

	barrier();

	if (tid < uint(LE_GRID_Z)) {
		float sum_u = float(s_sum_q[tid]) / Q_SCALE;
		float w_tot = float(s_w_q[tid]) / Q_SCALE;
		// Homogeneous bilateral pair: (sum(w_i * log_lum_i), sum(w_i)) normalized by 256 samples.
		float inv_n = 1.0 / 256.0;
		float sum_ev = (w_tot * LE_MIN_EV + sum_u * LE_EV_SPAN) * inv_n;
		imageStore(grid_out, ivec3(cell, int(tid)), vec4(sum_ev, w_tot * inv_n, 0.0, 0.0));
	}
}

#else // MODE_BLUR_X / MODE_BLUR_Y / MODE_BLUR_Z

layout(local_size_x = 4, local_size_y = 4, local_size_z = 4) in;

layout(set = 0, binding = 0) uniform sampler3D grid_in;
layout(rg16f, set = 0, binding = 1) uniform restrict writeonly image3D grid_out;

void main() {
	ivec3 p = ivec3(gl_GlobalInvocationID.xyz);
	ivec3 grid_dim = ivec3(LE_GRID_X, LE_GRID_Y, LE_GRID_Z);
	if (any(greaterThanEqual(p, grid_dim))) {
		return;
	}

	ivec3 max_p = grid_dim - ivec3(1);
#if defined(MODE_BLUR_X)
	const ivec3 axis = ivec3(1, 0, 0);
	const float w[5] = float[5](0.0625, 0.25, 0.375, 0.25, 0.0625);
#elif defined(MODE_BLUR_Y)
	const ivec3 axis = ivec3(0, 1, 0);
	const float w[5] = float[5](0.0625, 0.25, 0.375, 0.25, 0.0625);
#else // MODE_BLUR_Z
	const ivec3 axis = ivec3(0, 0, 1);
	// Blend between tight edge-preserving bilateral Z kernel (0) and wide luminance-blended kernel (1).
	float b = clamp(params.blurred_luminance_blend, 0.0, 1.0);
	float w2 = mix(0.02, 0.16, b);
	float w1 = mix(0.16, 0.22, b);
	float w0 = 1.0 - 2.0 * (w1 + w2);
	float w[5] = float[5](w2, w1, w0, w1, w2);
#endif

	vec2 acc = vec2(0.0);
	for (int k = -2; k <= 2; k++) {
		ivec3 c = clamp(p + axis * k, ivec3(0), max_p);
		acc += texelFetch(grid_in, c, 0).rg * w[k + 2];
	}

	imageStore(grid_out, p, vec4(acc, 0.0, 0.0));
}

#endif

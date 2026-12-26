#[compute]

#version 450

#VERSION_DEFINES

#include "tsr_filter_inc.glsl"
#include "tsr_inc.glsl"

layout(local_size_x = TSR_GROUP_SIZE, local_size_y = TSR_GROUP_SIZE, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform sampler2D resolved_history_tex;
#if defined(MODE_OUTPUT_RGBA16F)
layout(rgba16f, set = 0, binding = 1) uniform restrict writeonly image2D upscaled_out;
#elif defined(MODE_OUTPUT_RGB10A2)
layout(rgb10_a2, set = 0, binding = 1) uniform restrict writeonly image2D upscaled_out;
#else
layout(r11f_g11f_b10f, set = 0, binding = 1) uniform restrict writeonly image2D upscaled_out;
#endif

void main() {
	ivec2 opx = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(opx, params.output_size))) {
		return;
	}

	if (params.history_size == params.output_size) {
		vec3 col = sanitize_hdr(texelFetch(resolved_history_tex, opx, 0).rgb);
		imageStore(upscaled_out, opx, vec4(col, 1.0));
		return;
	}

	if (params.history_size == params.output_size * 2) {
		// Exact 200% history -> 100% output, 4x4 texels. Filtering tone-mapped colors is the same as weighting each
		// texel by 1 / (1 + luma), which keeps a bright texel from taking over the pixel. The first clamp stops the
		// negative weights from ringing past the texels' own range, the second the mix of one texel's luma with another's
		// chroma, where three colors meet.
		ivec2 base_h = opx * 2 - ivec2(1);
		ivec2 max_h = params.history_size - ivec2(1);
		vec3 sum = vec3(0.0);
		vec3 lo = vec3(1e9);
		vec3 hi = vec3(-1e9);
		vec3 lo_rgb = vec3(1e9);
		vec3 hi_rgb = vec3(-1e9);
		for (int y = 0; y < 4; y++) {
			for (int x = 0; x < 4; x++) {
				vec3 rgb = sanitize_hdr(texelFetch(resolved_history_tex, clamp(base_h + ivec2(x, y), ivec2(0), max_h), 0).rgb);
				vec3 c = rgb_to_perceptual_ycocg(rgb);
				sum += c * (tsr_resolve_weight(x) * tsr_resolve_weight(y));
				lo = min(lo, c);
				hi = max(hi, c);
				lo_rgb = min(lo_rgb, rgb);
				hi_rgb = max(hi_rgb, rgb);
			}
		}

		imageStore(upscaled_out, opx, vec4(clamp(perceptual_ycocg_to_rgb(clamp(sum, lo, hi)), lo_rgb, hi_rgb), 1.0));
		return;
	}

	// Fallback for clamped non-integer history ratios (e.g. if 2x target exceeded 16384).
	vec2 inv_out = 1.0 / vec2(params.output_size);
	vec2 uv_center = (vec2(opx) + 0.5) * inv_out;
	vec2 quarter_out = 0.25 * inv_out;

	vec3 s0 = sanitize_hdr(textureLod(resolved_history_tex, uv_center + vec2(-quarter_out.x, -quarter_out.y), 0.0).rgb);
	vec3 s1 = sanitize_hdr(textureLod(resolved_history_tex, uv_center + vec2(quarter_out.x, -quarter_out.y), 0.0).rgb);
	vec3 s2 = sanitize_hdr(textureLod(resolved_history_tex, uv_center + vec2(-quarter_out.x, quarter_out.y), 0.0).rgb);
	vec3 s3 = sanitize_hdr(textureLod(resolved_history_tex, uv_center + vec2(quarter_out.x, quarter_out.y), 0.0).rgb);

	float ws0 = 1.0 / (1.0 + hdr_luma(s0));
	float ws1 = 1.0 / (1.0 + hdr_luma(s1));
	float ws2 = 1.0 / (1.0 + hdr_luma(s2));
	float ws3 = 1.0 / (1.0 + hdr_luma(s3));

	vec3 out_col = sanitize_hdr((s0 * ws0 + s1 * ws1 + s2 * ws2 + s3 * ws3) / max(ws0 + ws1 + ws2 + ws3, 1e-5));
	imageStore(upscaled_out, opx, vec4(out_col, 1.0));
}

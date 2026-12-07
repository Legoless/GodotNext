#[compute]

#version 450

#VERSION_DEFINES

#include "tsr_inc.glsl"

layout(local_size_x = TSR_GROUP_SIZE, local_size_y = TSR_GROUP_SIZE, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform sampler2D history_color_curr_tex;
layout(set = 0, binding = 1) uniform sampler2D history_meta_curr_tex;
#ifdef MODE_HISTORY_RGBA16F
layout(rgba16f, set = 0, binding = 2) uniform restrict writeonly image2D aa_color_out;
#else
layout(r11f_g11f_b10f, set = 0, binding = 2) uniform restrict writeonly image2D aa_color_out;
#endif

float sample_perceptual_luma(vec2 uv) {
	vec3 rgb = sanitize_hdr(textureLod(history_color_curr_tex, clamp(uv, vec2(0.0), vec2(1.0)), 0.0).rgb);
	float l = hdr_luma(rgb);
	return sqrt(l / (1.0 + l));
}

void main() {
	ivec2 hpx = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(hpx, params.history_size))) {
		return;
	}

	vec3 c0 = sanitize_hdr(texelFetch(history_color_curr_tex, hpx, 0).rgb);
	float conf = texelFetch(history_meta_curr_tex, hpx, 0).r;

	// Converged temporal pixels already have multi-frame subpixel anti-aliasing; preserve them untouched.
	const float CONF_THRESHOLD = 0.75;
	if (conf >= CONF_THRESHOLD) {
		imageStore(aa_color_out, hpx, vec4(c0, 1.0));
		return;
	}

	// Scale the morphological edge-search stride to output-pixel units so 200% history
	// bridges real 1-pixel stair-steps rather than sampling inside a single 2x2 subpixel block.
	vec2 inv_hist = 1.0 / vec2(params.history_size);
	vec2 uv0 = (vec2(hpx) + 0.5) * inv_hist;
	float stride = max(params.history_scale, 1.0);
	vec2 px_step = inv_hist * stride;

	float l_c = sqrt(hdr_luma(c0) / (1.0 + hdr_luma(c0)));
	float l_n = sample_perceptual_luma(uv0 + vec2(0.0, -px_step.y));
	float l_s = sample_perceptual_luma(uv0 + vec2(0.0, px_step.y));
	float l_w = sample_perceptual_luma(uv0 + vec2(-px_step.x, 0.0));
	float l_e = sample_perceptual_luma(uv0 + vec2(px_step.x, 0.0));

	float l_min = min(l_c, min(min(l_n, l_s), min(l_w, l_e)));
	float l_max = max(l_c, max(max(l_n, l_s), max(l_w, l_e)));
	float l_range = l_max - l_min;

	if (l_range < max(0.025, l_max * 0.10)) {
		imageStore(aa_color_out, hpx, vec4(c0, 1.0));
		return;
	}

	float l_nw = sample_perceptual_luma(uv0 + vec2(-px_step.x, -px_step.y));
	float l_ne = sample_perceptual_luma(uv0 + vec2(px_step.x, -px_step.y));
	float l_sw = sample_perceptual_luma(uv0 + vec2(-px_step.x, px_step.y));
	float l_se = sample_perceptual_luma(uv0 + vec2(px_step.x, px_step.y));

	float l_ns = l_n + l_s;
	float l_we = l_w + l_e;
	float l_w_corners = l_nw + l_sw;
	float l_e_corners = l_ne + l_se;
	float l_n_corners = l_nw + l_ne;
	float l_s_corners = l_sw + l_se;

	float edge_h = abs(-2.0 * l_w + l_w_corners) + abs(-2.0 * l_c + l_ns) * 2.0 + abs(-2.0 * l_e + l_e_corners);
	float edge_v = abs(-2.0 * l_n + l_n_corners) + abs(-2.0 * l_c + l_we) * 2.0 + abs(-2.0 * l_s + l_s_corners);
	bool is_horizontal = (edge_h >= edge_v);

	float l1 = is_horizontal ? l_n : l_w;
	float l2 = is_horizontal ? l_s : l_e;
	float g1 = abs(l1 - l_c);
	float g2 = abs(l2 - l_c);
	bool first_steepest = (g1 >= g2);

	float grad_scaled = 0.25 * max(g1, g2);
	float step_len = is_horizontal ? px_step.y : px_step.x;
	float l_edge_avg;
	if (first_steepest) {
		step_len = -step_len;
		l_edge_avg = 0.5 * (l1 + l_c);
	} else {
		l_edge_avg = 0.5 * (l2 + l_c);
	}

	vec2 uv_edge = uv0;
	if (is_horizontal) {
		uv_edge.y += step_len * 0.5;
	} else {
		uv_edge.x += step_len * 0.5;
	}

	vec2 tangent_step = is_horizontal ? vec2(px_step.x, 0.0) : vec2(0.0, px_step.y);

	const float SEARCH_STEPS[6] = float[6](1.0, 1.5, 2.0, 2.5, 4.0, 6.0);
	vec2 uv1 = uv_edge - tangent_step * SEARCH_STEPS[0];
	vec2 uv2 = uv_edge + tangent_step * SEARCH_STEPS[0];
	float end1 = sample_perceptual_luma(uv1) - l_edge_avg;
	float end2 = sample_perceptual_luma(uv2) - l_edge_avg;
	bool done1 = abs(end1) >= grad_scaled;
	bool done2 = abs(end2) >= grad_scaled;

	for (int i = 1; i < 6; i++) {
		if (done1 && done2) {
			break;
		}
		if (!done1) {
			uv1 -= tangent_step * SEARCH_STEPS[i];
			end1 = sample_perceptual_luma(uv1) - l_edge_avg;
			done1 = abs(end1) >= grad_scaled;
		}
		if (!done2) {
			uv2 += tangent_step * SEARCH_STEPS[i];
			end2 = sample_perceptual_luma(uv2) - l_edge_avg;
			done2 = abs(end2) >= grad_scaled;
		}
	}

	float dist1 = is_horizontal ? (uv0.x - uv1.x) : (uv0.y - uv1.y);
	float dist2 = is_horizontal ? (uv2.x - uv0.x) : (uv2.y - uv0.y);
	bool closer1 = (dist1 < dist2);
	float dist_min = min(dist1, dist2);
	float span = max(dist1 + dist2, 1e-6);

	bool center_smaller = (l_c < l_edge_avg);
	bool good_end = closer1 ? ((end1 < 0.0) != center_smaller) : ((end2 < 0.0) != center_smaller);
	float edge_offset = good_end ? (0.5 - dist_min / span) : 0.0;

	// Subpixel aliasing blend for 1-pixel foliage/twigs that have no long straight edge.
	float l_avg = (1.0 / 12.0) * (2.0 * (l_ns + l_we) + l_w_corners + l_e_corners);
	float sp1 = clamp(abs(l_avg - l_c) / max(l_range, 1e-5), 0.0, 1.0);
	float sp2 = (-2.0 * sp1 + 3.0) * sp1 * sp1;
	float subpix_offset = sp2 * sp2 * 0.45;

	float strength = clamp(1.0 - conf / CONF_THRESHOLD, 0.0, 1.0);
	float final_offset = max(edge_offset, subpix_offset) * strength;

	vec2 neighbor_uv = uv0;
	if (is_horizontal) {
		neighbor_uv.y += step_len;
	} else {
		neighbor_uv.x += step_len;
	}

	vec3 neighbor = sanitize_hdr(textureLod(history_color_curr_tex, clamp(neighbor_uv, vec2(0.0), vec2(1.0)), 0.0).rgb);
	// Karis-weighted blend across the detected edge prevents bright HDR skies/highlights
	// from overpowering dark silhouettes while giving exact 0..50% morphological coverage.
	float wc = 1.0 / (1.0 + hdr_luma(c0));
	float wn = 1.0 / (1.0 + hdr_luma(neighbor));
	float t = clamp(final_offset, 0.0, 0.5);
	vec3 out_rgb = sanitize_hdr((c0 * wc * (1.0 - t) + neighbor * wn * t) / max(wc * (1.0 - t) + wn * t, 1e-5));

	imageStore(aa_color_out, hpx, vec4(out_rgb, 1.0));
}

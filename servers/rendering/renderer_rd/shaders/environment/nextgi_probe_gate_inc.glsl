// GodotNext: nextgi_probe_gate. Not a standalone shader.
//
// The arithmetic of the probe denoiser: the running average with its history clamp, how noisy one frame of a probe is,
// and the spatial filter that averages only what this noise explains. The unit tests compile this file as C++, so it
// only uses what both languages have.

#ifndef NEXTGI_PROBE_GATE_INC_GLSL
#define NEXTGI_PROBE_GATE_INC_GLSL

const float NEXTGI_GATE_SIGMAS = 2.0; // A difference below this many standard deviations is noise.
const float NEXTGI_GATE_OPEN_FRAMES = 3.0; // Up to this many frames, a probe gets the full 3x3 filter.
const float NEXTGI_GATE_FULL_FRAMES = 8.0; // The gate closes step by step up to this many frames.
const float NEXTGI_GATE_GUARD = 0.05; // Darkest luminance a relative difference divides by, over the 3x3 mean.
const float NEXTGI_GATE_MIN_LUMINANCE = 1e-6;
const float NEXTGI_GATE_MIN_VARIANCE = 1e-6;
const float NEXTGI_CLAMP_SIGMAS = 2.5; // Half range of the history clamp, in standard deviations.
const float NEXTGI_CLAMP_FEW_PROBES = 4.0; // With fewer probes on a surface, one frame may hit a small lamp with all.

float nextgi_denoise_luminance(vec3 p_radiance) {
	return dot(p_radiance, vec3(0.2126, 0.7152, 0.0722));
}

// The largest component, without its sign.
float nextgi_gate_largest(vec3 p_value) {
	vec3 size = abs(p_value);
	return max(size.x, max(size.y, size.z));
}

// The pixel that a probe takes its surface from: the middle of its tile, or the last one on the image where the edge cuts
// the tile.
ivec2 nextgi_denoise_anchor(ivec2 p_probe, int p_extent, ivec2 p_screen_size) {
	return min(p_probe * p_extent + p_extent / 2, p_screen_size - ivec2(1));
}

// Where a probe's surface was in the previous frame's grid of probes, from the pixel it was on. Without motion this is
// the probe itself, also in a row or a column that the edge of the image cuts.
vec2 nextgi_denoise_previous_probe(ivec2 p_probe, vec2 p_previous_pixel, int p_extent, ivec2 p_screen_size) {
	return vec2(p_probe) + (p_previous_pixel - (vec2(nextgi_denoise_anchor(p_probe, p_extent, p_screen_size)) + 0.5)) / float(p_extent);
}

// The weights of a Catmull-Rom curve through four probes in a row, at p_fraction between the second and the third.
vec4 nextgi_history_weights(float p_fraction) {
	float t = p_fraction;
	return vec4(
			((-0.5 * t + 1.0) * t - 0.5) * t,
			(1.5 * t - 2.5) * t * t + 1.0,
			((-1.5 * t + 2.0) * t + 0.5) * t,
			(0.5 * t - 0.5) * t * t);
}

// The history between probes, from the 4x4 around the position. A 2x2 average blurs the probes a little in every frame
// of a moving camera, and the history keeps the sum of it. This curve keeps most of their contrast.
// p_taps has the light and how well the probe matches the surface, 0 for a rejected one. A rejected outer probe takes
// the light of the inner one beside it, and no outer probe counts more than that one. So the weights add up to more
// than 0 as soon as an inner probe matches. The curve overshoots at edges, so the result stays within the 4x4's range.
vec3 nextgi_history_lookup(vec4 p_taps[16], vec2 p_fraction) {
	vec4 weights_x = nextgi_history_weights(p_fraction.x);
	vec4 weights_y = nextgi_history_weights(p_fraction.y);
	vec3 lowest = vec3(1e30);
	vec3 highest = vec3(-1e30);
	vec3 sum = vec3(0.0);
	float weight_sum = 0.0;
	for (int y = 0; y < 4; y++) {
		for (int x = 0; x < 4; x++) {
			vec4 tap = p_taps[y * 4 + x];
			vec4 inner = p_taps[(y < 2 ? 1 : 2) * 4 + (x < 2 ? 1 : 2)];
			if (tap.a > 0.0) {
				lowest = min(lowest, tap.rgb);
				highest = max(highest, tap.rgb);
				tap.a = min(tap.a, inner.a);
			} else {
				tap = inner;
			}
			float weight = weights_x[x] * weights_y[y] * tap.a;
			sum += tap.rgb * weight;
			weight_sum += weight;
		}
	}
	return weight_sum > 0.0 ? clamp(sum / weight_sum, lowest, highest) : vec3(0.0);
}

// The guard follows the light around the probe, so the gate acts the same at every exposure.
float nextgi_gate_guard(float p_mean) {
	return max(NEXTGI_GATE_GUARD * p_mean, NEXTGI_GATE_MIN_LUMINANCE);
}

// The history length of a probe, from the one its history had. The weight of a frame stops falling at the cap, and the
// variance of the average then goes on from 1 / (cap + 1) of one frame's to 1 / (2 * cap + 1). The length counts on to
// twice the cap, so 1 / (length + 1) follows it.
uint nextgi_gate_history_length(uint p_previous, uint p_history_cap) {
	return min(p_previous + 1u, 2u * p_history_cap);
}

// One frame of the running average. p_history_length is 0 for a probe without a history, and with a cap of 0 the pass is
// a pass-through, for the DLSS-RR bypass hook (#206). p_mean and p_sigma describe the p_count probes of this frame that
// lie on the same surface in the 3x3 neighborhood, the probe itself included. p_history_noise is the variance of one
// frame, relative to the largest component of the history.
vec3 nextgi_gate_accumulate(vec3 p_current, vec3 p_history, float p_history_noise, uint p_history_length, uint p_history_cap, vec3 p_mean, vec3 p_sigma, float p_count) {
	// Avoid collapsing valid temporal history to current when no 3x3 neighbor shares the probe's exact facet
	// orientation (count == 1 -> variance == 0). The largest component sets the range, because a direction has
	// components near zero and below it.
	vec3 range = p_count >= 2.0 ? NEXTGI_CLAMP_SIGMAS * p_sigma : vec3(max(0.25 * nextgi_gate_largest(p_mean), 0.02));
	// A small lamp reaches few rays, so most frames miss it in the whole neighborhood and look dark and quiet. The
	// history knows how much one frame varies, and a mean of p_count probes varies 1 / sqrt(p_count) as much.
	float light = nextgi_gate_largest(p_history);
	// Where all of a few probes hit the lamp, they show no spread, and a dark history has a small range. That would pull
	// the history up to the hit, whose light then stays for many frames. So the range follows this frame's light too.
	if (p_count < NEXTGI_CLAMP_FEW_PROBES) {
		light = max(light, nextgi_gate_largest(p_mean));
	}
	range = max(range, vec3(NEXTGI_CLAMP_SIGMAS * sqrt(p_history_noise / p_count) * light));
	// A history of one frame knows nothing about its noise yet, so it stays as it is.
	vec3 history = p_history_length > 1u ? clamp(p_history, p_mean - range, p_mean + range) : p_history;
	return mix(history, p_current, 1.0 / float(min(p_history_length, p_history_cap) + 1u));
}

// How much one frame varies, as a relative variance averaged over the history: x is the luminance's, for the spatial
// filter, and y the largest component's, for the next clamp. A blue lamp hardly changes the luminance, but the clamp
// limits each component. p_average is what nextgi_gate_accumulate() returned for this frame.
vec2 nextgi_gate_noise(vec3 p_current, vec3 p_average, vec2 p_history_noise, uint p_history_length, uint p_history_cap, vec3 p_mean) {
	uint blend_length = min(p_history_length, p_history_cap);
	if (blend_length == 0u) {
		return vec2(0.0);
	}
	vec3 change = p_current - p_average;
	float brighter = max(change.x, max(change.y, change.z));
	float darker = max(-change.x, max(-change.y, -change.z));
	vec2 difference = vec2(
			nextgi_denoise_luminance(change) / max(nextgi_denoise_luminance(p_average), nextgi_gate_guard(nextgi_denoise_luminance(p_mean))),
			max(brighter, darker) / max(nextgi_gate_largest(p_average), nextgi_gate_guard(nextgi_gate_largest(p_mean))));
	// The average already holds this frame, which shrinks the squared difference by 1 - 1 / (n + 1). Averaging the
	// estimate over the same history keeps the filter from switching neighbors on and off every frame.
	vec2 variance = difference * difference * (float(blend_length + 1u) / float(blend_length));
	// Light that goes out is no noise and must not open the clamp, so a dark frame counts only as far as the noise
	// explains it. A small lamp keeps its light: its noise comes from the bright frames.
	if (darker > brighter && float(p_history_length) > NEXTGI_GATE_OPEN_FRAMES) {
		variance.y = min(variance.y, NEXTGI_GATE_SIGMAS * NEXTGI_GATE_SIGMAS * p_history_noise.y);
	}
	return mix(p_history_noise, variance, 1.0 / float(blend_length));
}

// The spatial filter over a 3x3 ring of averages. p_ring has their light and their plane and normal weight, 0 for a
// probe that does not count, and p_noise their relative variance and history length. The center is index 4.
// A neighbor counts only as far as the noise left in the two averages can explain the difference, so a settled probe
// keeps its own light.
vec3 nextgi_gate_filter(vec4 p_ring[9], vec2 p_noise[9]) {
	float ring_luminance = 0.0;
	float ring_weight = 0.0;
	float noise_sum = 0.0;
	float noise_weight = 0.0;
	for (int i = 0; i < 9; i++) {
		ring_luminance += nextgi_denoise_luminance(p_ring[i].rgb) * p_ring[i].a;
		ring_weight += p_ring[i].a;
		// A probe's noise is a mean over its history, so a long history counts more and a new probe not at all.
		noise_sum += p_noise[i].x * p_ring[i].a * p_noise[i].y;
		noise_weight += p_ring[i].a * p_noise[i].y;
	}
	// An average of n frames keeps 1 / n of one frame's variance.
	float frames = p_noise[4].y + 1.0;
	float variance = max((noise_weight > 0.0 ? noise_sum / noise_weight : 0.0) / frames, NEXTGI_GATE_MIN_VARIANCE);
	float gate = clamp((frames - NEXTGI_GATE_OPEN_FRAMES) / (NEXTGI_GATE_FULL_FRAMES - NEXTGI_GATE_OPEN_FRAMES), 0.0, 1.0);
	// Squared, because 8 neighbors with a small weight still outweigh the center.
	float free_weight = (1.0 - gate) * (1.0 - gate);
	float guard = nextgi_gate_guard(ring_weight > 0.0 ? ring_luminance / ring_weight : 0.0);
	float center_luminance = nextgi_denoise_luminance(p_ring[4].rgb);

	vec3 sum = vec3(0.0);
	float weight_sum = 0.0;
	for (int i = 0; i < 9; i++) {
		float luminance = nextgi_denoise_luminance(p_ring[i].rgb);
		float difference = (luminance - center_luminance) / max(0.5 * (luminance + center_luminance), guard);
		// The difference of two averages has twice the variance of one.
		float similarity = exp(-difference * difference / (2.0 * NEXTGI_GATE_SIGMAS * NEXTGI_GATE_SIGMAS * 2.0 * variance));
		float weight = p_ring[i].a * mix(similarity, 1.0, free_weight);
		sum += p_ring[i].rgb * weight;
		weight_sum += weight;
	}
	return weight_sum > 0.0 ? sum / weight_sum : p_ring[4].rgb;
}

#endif // NEXTGI_PROBE_GATE_INC_GLSL

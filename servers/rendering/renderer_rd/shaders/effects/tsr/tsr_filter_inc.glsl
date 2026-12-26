// The weights that decide how much fine detail TSR keeps. Distances are in rendered pixels.
// GodotNext: they are plain functions, so test_upscalers.cpp runs them on the CPU ([Upscalers][TSR]).

// How steeply a sample's weight falls with its distance from the history texel. p_render_scale is rendered over output
// pixels, p_history_scale history texels over output pixels, per axis. A 200% history is filtered again on its way to the
// output, a 100% one is the output, so its samples have to smooth the edges themselves. With more than one rendered
// pixel per output pixel the weight widens, to use all of them.
float tsr_sharpness(float p_render_scale, float p_history_scale) {
	float spacing = min(1.0, 1.0 / max(p_render_scale, 1e-3));
	return p_history_scale > 1.0 ? 8.0 * spacing * spacing * spacing : 4.0 * spacing * spacing;
}

// How much a rendered sample counts in a history texel, by its squared distance. A wide weight here is a blur that no
// later frame undoes.
float tsr_sample_weight(float p_distance_squared, float p_sharpness) {
	return exp(-p_sharpness * p_distance_squared);
}

// How well this frame's nearest sample lines up with the history texel, 0 to 1. The jitter brings a well aligned sample
// to every texel about twice in 8 frames; the frames in between change it little. Wider than the sample weight, or some
// texels of a panning picture would wait too long for one.
float tsr_sample_alignment(float p_distance_squared, float p_sharpness) {
	return exp(-0.5625 * p_sharpness * p_distance_squared);
}

// The share of the current frame in a settled history texel. Over 8 frames it sums to about one half.
float tsr_base_alpha(float p_alignment) {
	return mix(0.005, 0.15, p_alignment);
}

// The final downsample of a 200% history: weights, along one axis, of the four texels centered -0.75, -0.25, 0.25 and
// 0.75 output pixels from the output pixel. The negative outer weights give back the contrast that averaging the inner
// two takes from fine detail (29% at the finest).
float tsr_resolve_weight(int p_tap) {
	return p_tap == 0 || p_tap == 3 ? -0.12 : 0.62;
}

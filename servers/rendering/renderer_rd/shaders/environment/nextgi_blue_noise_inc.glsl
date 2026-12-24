// GodotNext: nextgi_blue_noise (#54). Not a standalone shader.
//
// How a pass reads the 64x64 blue-noise tile (nextgi_blue_noise.h). Each pass binds the tile in its own way, so it does
// the fetch itself. The unit tests compile this file as C++, so it only uses what both languages have.

#ifndef NEXTGI_BLUE_NOISE_INC_GLSL
#define NEXTGI_BLUE_NOISE_INC_GLSL

// A running frame number, small enough for a float. The fraction of a multiple of it has no digits left after a day.
float nextgi_noise_frame(uint p_frame) {
	return float(p_frame & 1023u);
}

// The tile's texel for a pixel. The tile repeats over the screen, and the R2 sequence moves it every frame.
ivec2 nextgi_blue_noise_texel(ivec2 p_pixel, uint p_frame) {
	vec2 offset = fract(nextgi_noise_frame(p_frame) * vec2(0.7548776662, 0.5698402910)) * 64.0;
	return (p_pixel + ivec2(offset)) & ivec2(63);
}

// A stored value is one of 256 levels, all equally often. This is the middle of the level, so the result is even over 0
// to 1 and never 0 or 1.
vec2 nextgi_blue_noise_value(vec2 p_stored) {
	return p_stored * (255.0 / 256.0) + 0.5 / 256.0;
}

#endif // NEXTGI_BLUE_NOISE_INC_GLSL

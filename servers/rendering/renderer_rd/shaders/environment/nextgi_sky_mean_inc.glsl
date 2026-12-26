// GodotNext: the sky's mean light over the width of a ray, for the screen probes and the world radiance cache. The
// doctests compile this file as C++ too.
#ifndef NEXTGI_SKY_MEAN_INC_GLSL
#define NEXTGI_SKY_MEAN_INC_GLSL

// NextGI's sky_enabled when the sky map's levels are plain means of the level below. Otherwise they are filtered for a
// roughness each, far wider than their texels, and only the first can be read by width.
const uint NEXTGI_SKY_WITH_MEANS = 2u;

// The level of a sky map p_width texels wide, its border included (nextgi_sky_border()), whose texels cover p_solid_angle
// steradians.
float nextgi_sky_lod(int p_width, int p_levels, float p_solid_angle) {
	float inner_width = float(p_width - (1 << p_levels));
	return max(0.5 * log2(p_solid_angle * inner_width * inner_width / 12.56637), 0.0);
}

// The direction of a point in a probe's 8x8 octahedral tile, before it is normalized. The solid angle that a small
// area of the tile covers falls with the cube of its length.
vec3 nextgi_wrc_oct_point(vec2 texel_position) {
	vec2 uv = texel_position / 8.0 * 2.0 - 1.0;
	vec3 direction = vec3(uv.x, uv.y, 1.0 - abs(uv.x) - abs(uv.y));
	if (direction.z < 0.0) {
		float x = (1.0 - abs(direction.y)) * sign(direction.x);
		float y = (1.0 - abs(direction.x)) * sign(direction.y);
		direction.x = x;
		direction.y = y;
	}
	return direction;
}

// One of the 4x4 directions that a texel's sky light is averaged over, and in w its share of the texel's solid angle,
// not normalized. A texel covers 0.2 sr, 25 degrees: a single sample misses a bright part of the sky or counts it for
// the whole texel, in every probe alike.
const int NEXTGI_WRC_SKY_TAPS = 16;

vec4 nextgi_wrc_sky_tap(ivec2 texel, int tap) {
	vec3 direction = nextgi_wrc_oct_point(vec2(texel) + (vec2(ivec2(tap % 4, tap / 4)) + 0.5) / 4.0);
	float inv_length = 1.0 / length(direction);
	return vec4(direction * inv_length, inv_length * inv_length * inv_length);
}

#endif // NEXTGI_SKY_MEAN_INC_GLSL

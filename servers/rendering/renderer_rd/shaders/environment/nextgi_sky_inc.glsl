// GodotNext: the SkyRD radiance texture includes a mirrored border. Both the array's
// first-layer view and the single texture have one texel of padding at their last mip.
#ifndef NEXTGI_SKY_INC_GLSL
#define NEXTGI_SKY_INC_GLSL

#include "../oct_inc.glsl"

vec2 nextgi_sky_border(int width, int levels) {
	float pad = float(1 << (levels - 1)) / float(width);
	return vec2(pad, 1.0 - 2.0 * pad);
}

// Keep combined texture/sampler constructors at the texture query call sites.
#define NEXTGI_SKY_UV(m_sky, m_dir) vec3_to_oct_with_border(m_dir, nextgi_sky_border(textureSize(m_sky, 0).x, textureQueryLevels(m_sky)))

#endif // NEXTGI_SKY_INC_GLSL

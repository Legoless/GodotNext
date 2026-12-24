// GodotNext: nextgi_probe_l1. Not a standalone shader.
//
// The screen probes' rays and directional light, for the gather and for hit lighting's reflection pass. The unit tests
// compile this file as C++, so it only uses what both languages have.

#ifndef NEXTGI_PROBE_INC_GLSL
#define NEXTGI_PROBE_INC_GLSL

const float NEXTGI_PROBE_PI = 3.14159265;

// Turns a probe's light, gathered around its tile normal, into the light on a surface that faces p_normal: the ratio
// of the two irradiances. p_dir holds the light's dipole, the integral of radiance * direction over the integral of
// radiance (length 0 to 1), and the probe's distance.
// The irradiance is Hazel's nonlinear L1 reconstruction ("Converting SH Radiance to Irradiance", 2017) with r the
// dipole's length and q going from 0 (facing away) to 1 (facing the light):
//   E(n) = a + (1 - a) * (p + 1) * q^p, p = 1 + 2r, a = (1 - r) / (1 + r), so (1 - a) * (p + 1) = 4r.
// Its mean over all directions is 1 and it is never negative. Its largest value, 4 for light from one direction, is
// the upper limit here. The 0.05 guards the division. The result is exactly 1 when both normals are equal.
float nextgi_probe_dir_scale(vec4 p_dir, vec3 p_normal, vec3 p_probe_normal) {
	if (!(p_dir.a > 0.0)) {
		return 1.0;
	}
	float r = min(length(p_dir.xyz), 1.0);
	vec2 q = clamp(0.5 + 0.5 * vec2(dot(p_dir.xyz, p_normal), dot(p_dir.xyz, p_probe_normal)) / max(r, 1.0e-4), 0.0, 1.0);
	vec2 e = max((1.0 - r) / (1.0 + r) + 4.0 * r * pow(q, vec2(1.0 + 2.0 * r)), 0.05);
	return clamp(e.x / e.y, 0.05, 4.0);
}

// How many strata of the hemisphere a probe's rays fill: azimuths and rows of elevation. A probe has p_stride rays per
// row. 8 rays on a stride of 4 are two rows, and each of them covers half of the elevations.
uvec2 nextgi_probe_strata(uint p_stride, uint p_ray_count) {
	return uvec2(p_stride, max((p_ray_count + p_stride - 1u) / p_stride, 1u));
}

// A ray's direction inside its stratum, with z along the normal. The rays are cosine distributed (Malley's method), so
// the mean of their light is the irradiance over PI.
vec3 nextgi_probe_ray_direction(uvec2 p_stratum, vec2 p_jitter, uvec2 p_strata) {
	float r2 = (float(p_stratum.y) + p_jitter.y) / float(p_strata.y);
	float ring = sqrt(r2);
	float phi = ((float(p_stratum.x) + p_jitter.x) / float(p_strata.x)) * (2.0 * NEXTGI_PROBE_PI);
	return vec3(ring * cos(phi), ring * sin(phi), sqrt(max(1.0 - r2, 0.0)));
}

// The part of the hemisphere that a probe's ray stands for: a direction inside its stratum (z along the normal) and in
// w the stratum's solid angle, as a share of the hemisphere. The rays are cosine distributed, so a row of strata near
// the horizon covers far more solid angle than one near the normal, and weighting single rays by 1 / cos is noisy or,
// with a limit, wrong. The direction is spread evenly over the stratum's solid angle, so constant light gives a dipole
// of half the normal at every ray count.
vec4 nextgi_probe_ray_stratum(uvec2 p_stratum, vec2 p_jitter, uvec2 p_strata) {
	float z_max = sqrt(1.0 - float(p_stratum.y) / float(p_strata.y));
	float z_min = sqrt(1.0 - float(p_stratum.y + 1u) / float(p_strata.y));
	float z = mix(z_max, z_min, p_jitter.y);
	float ring = sqrt(max(1.0 - z * z, 0.0));
	float phi = ((float(p_stratum.x) + p_jitter.x) / float(p_strata.x)) * (2.0 * NEXTGI_PROBE_PI);
	return vec4(ring * cos(phi), ring * sin(phi), z, (z_max - z_min) / float(p_strata.x));
}

#endif // NEXTGI_PROBE_INC_GLSL

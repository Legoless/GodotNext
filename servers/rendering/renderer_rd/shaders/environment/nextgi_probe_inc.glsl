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

// The alpha of a probe's ray that sees the sky. Its light is a mean over about the angle between two rays, no lucky hit,
// so the firefly clamp leaves it alone: in a narrow gap the few rays that see the sky are far brighter than the others,
// and right.
const float NEXTGI_PROBE_RAY_SKY = 2.0;
// The alpha of a ray that meets nothing and reads the light that arrives along it from the world radiance cache. That
// light already holds the bounce strength. A hit that takes the cache's light for its own is one more bounce: 1.0.
const float NEXTGI_PROBE_RAY_CACHED = 1.5;

// How much of a ray's light counts. The bounce strength scales the light of surfaces once per bounce, never the sky's.
float nextgi_probe_ray_strength(float p_alpha, float p_bounce_strength) {
	return p_alpha >= NEXTGI_PROBE_RAY_CACHED ? 1.0 : p_bounce_strength;
}

// The alpha of a ray that reads the world radiance cache. p_sky_share is the part of its interpolation weight whose
// cache rays left the scene. The rest comes from surfaces, lamps among them, and the firefly clamp has to look at those. The
// cache's texels blend into each other, so light that is much brighter than the sky is a lamp's too.
float nextgi_probe_cached_ray_alpha(float p_sky_share, float p_luminance, float p_sky_luminance) {
	return p_sky_share >= 0.5 && p_luminance <= 2.0 * p_sky_luminance ? NEXTGI_PROBE_RAY_SKY : NEXTGI_PROBE_RAY_CACHED;
}

// The most light one of a probe's rays that hit something may bring, against single rays that find a small, very bright
// lamp. p_mean and p_sigma are the mean and the spread of a probe's usual rays, p_third is the third brightest hit.
// Three or more bright rays are a sunlit patch, which is right even where all the rest is dark: nothing up to twice the
// third brightest ray is cut.
float nextgi_probe_ray_limit(float p_mean, float p_sigma, float p_third) {
	return min(max(max(p_mean + 3.0 * p_sigma, p_mean * 2.5 + 0.5), 2.0 * p_third), 16.0);
}

// What the firefly clamp has to know about a probe's rays. The two brightest rays that hit something are kept out of the
// sums: they may be the lamp that the limit is for. Rays that see the sky are counted apart.
struct NextGIProbeRays {
	float brightest;
	float second;
	float third;
	float count;
	float sum;
	float square_sum;
	float sky_count;
	float sky_sum;
	float sky_square_sum;
};

NextGIProbeRays nextgi_probe_rays_none() {
	NextGIProbeRays rays;
	rays.brightest = -1.0;
	rays.second = -1.0;
	rays.third = 0.0;
	rays.count = 0.0;
	rays.sum = 0.0;
	rays.square_sum = 0.0;
	rays.sky_count = 0.0;
	rays.sky_sum = 0.0;
	rays.sky_square_sum = 0.0;
	return rays;
}

NextGIProbeRays nextgi_probe_rays_add_sky(NextGIProbeRays p_rays, float p_luminance) {
	NextGIProbeRays rays = p_rays;
	rays.sky_count += 1.0;
	rays.sky_sum += p_luminance;
	rays.sky_square_sum += p_luminance * p_luminance;
	return rays;
}

NextGIProbeRays nextgi_probe_rays_add_hit(NextGIProbeRays p_rays, float p_luminance) {
	NextGIProbeRays rays = p_rays;
	// The ray that is not among the two brightest, or not anymore. Negative while there are fewer than three.
	float usual = p_luminance;
	if (p_luminance > rays.brightest) {
		usual = rays.second;
		rays.second = rays.brightest;
		rays.brightest = p_luminance;
	} else if (p_luminance > rays.second) {
		usual = rays.second;
		rays.second = p_luminance;
	}
	if (usual >= 0.0) {
		rays.third = max(rays.third, usual);
		rays.count += 1.0;
		rays.sum += usual;
		rays.square_sum += usual * usual;
	}
	return rays;
}

// The limit for the probe's rays that hit something, p_ray_count of all kinds.
float nextgi_probe_rays_limit(NextGIProbeRays p_rays, float p_ray_count) {
	float count = p_rays.count;
	float sum = p_rays.sum;
	float square_sum = p_rays.square_sum;
	float third = p_rays.third;
	// Two rays of eight are a quarter of what the probe sees, and no accident: only the brightest is suspect.
	if (p_ray_count < 16.0 && p_rays.second >= 0.0) {
		count += 1.0;
		sum += p_rays.second;
		square_sum += p_rays.second * p_rays.second;
		third = max(third, p_rays.second);
	}
	// The rays that see the sky tell the usual light too where they are a large part of the probe, but not in a narrow
	// gap. With under four hits to judge by they always count, or a lone lamp would have nothing to stand out from.
	float sky_weight = count < 4.0 ? 1.0 : clamp(4.0 * p_rays.sky_count / p_ray_count - 0.5, 0.0, 1.0);
	count += sky_weight * p_rays.sky_count;
	sum += sky_weight * p_rays.sky_sum;
	square_sum += sky_weight * p_rays.sky_square_sum;
	if (count < 1.0) {
		return 16.0;
	}
	float mean = sum / count;
	return nextgi_probe_ray_limit(mean, sqrt(max(square_sum / count - mean * mean, 0.0)), third);
}

#endif // NEXTGI_PROBE_INC_GLSL

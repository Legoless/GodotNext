// GodotNext: nextgi_near_visibility. Not a standalone shader.
//
// How much of a pixel's light the surfaces next to it leave open, for the gather's integrate pass. The unit tests
// compile this file as C++, so it only uses what both languages have.

#ifndef NEXTGI_NEAR_VISIBILITY_INC_GLSL
#define NEXTGI_NEAR_VISIBILITY_INC_GLSL

// The next functions find how much light a pixel's surroundings leave it, from the depth buffer, in slices of the
// hemisphere that hold the view direction. Angles are signed and start at the view direction. p_gamma is the angle of
// the surface normal in the slice.

// What nextgi_slice_share() needs of a slice: cos(p_gamma), sin(p_gamma), the light from the lower edge of the
// hemisphere to the view direction, and the light of the whole slice.
vec4 nextgi_slice_light(float p_gamma) {
	float cos_gamma = cos(p_gamma);
	float sin_gamma = sin(p_gamma);
	return vec4(cos_gamma, sin_gamma, 0.25 * (2.0 * cos_gamma + (2.0 * p_gamma - PI) * sin_gamma), cos_gamma + p_gamma * sin_gamma);
}

// The share of a slice's light that comes from below p_angle: 0 at one edge of the hemisphere, 1 at the other.
// The light is weighted by the cosine to the normal and, because slices meet at the view direction, by |sin(angle)|.
// The integral is Equation 7 of Jimenez et al., "Practical Real-Time Strategies for Accurate Indirect Occlusion"
// (2016). p_slice is nextgi_slice_light(p_gamma).
float nextgi_slice_share(float p_angle, float p_gamma, vec4 p_slice) {
	float angle = clamp(p_angle, p_gamma - 0.5 * PI, p_gamma + 0.5 * PI);
	float area = 0.25 * (p_slice.x - cos(2.0 * angle - p_gamma) + 2.0 * angle * p_slice.y);
	return clamp((p_slice.z + (angle < 0.0 ? -area : area)) / p_slice.w, 0.0, 1.0);
}

// The bits of the slice's sectors below a share. p_dither, 0 to under 1, makes the rounding right on average.
uint nextgi_sectors_below(float p_share, float p_dither) {
	uint count = uint(p_share * 32.0 + p_dither);
	return count < 32u ? (1u << count) - 1u : 0xFFFFFFFFu;
}

// The sectors a depth sample covers. p_lateral is its distance from the view ray and p_toward how much nearer to the
// camera it is. A depth buffer does not know how deep an object is, so it is taken to be as deep as it is wide:
// twice p_lateral. Light still passes behind it. A thin blade covers its own wedge, not all that is below its top.
uint nextgi_occluder_sectors(float p_lateral, float p_toward, float p_side, float p_gamma, vec4 p_slice, float p_dither) {
	float front = p_side * atan(p_lateral, p_toward);
	float back = p_side * atan(p_lateral, p_toward - 2.0 * p_lateral);
	float low = nextgi_slice_share(min(front, back), p_gamma, p_slice);
	float high = nextgi_slice_share(max(front, back), p_gamma, p_slice);
	return nextgi_sectors_below(high, p_dither) & ~nextgi_sectors_below(low, p_dither);
}

// View space keeps the precision that world positions lose far from the origin.
vec3 nextgi_near_position(ivec2 p_pixel, float p_depth) {
	return nextgi_view_reconstruct(params.inv_projection, (vec2(p_pixel) + 0.5) / params.screen_jitter.xy, p_depth);
}

// The surface's direction along one screen axis, from the neighbor nearer in depth: the one on the same surface.
// Zero without a neighbor.
vec3 nextgi_near_tangent(ivec2 p_pixel, ivec2 p_axis, ivec2 p_screen, float p_depth, vec3 p_position) {
	ivec2 next = p_pixel + p_axis;
	ivec2 previous = p_pixel - p_axis;
	float next_depth = all(lessThan(next, p_screen)) ? texelFetch(depth_tex, next, 0).r : 0.0;
	float previous_depth = all(greaterThanEqual(previous, ivec2(0))) ? texelFetch(depth_tex, previous, 0).r : 0.0;
	if (previous_depth > 0.0 && (next_depth <= 0.0 || abs(previous_depth - p_depth) < abs(next_depth - p_depth))) {
		return p_position - nextgi_near_position(previous, previous_depth);
	}
	return next_depth > 0.0 ? nextgi_near_position(next, next_depth) - p_position : vec3(0.0);
}

// The share of the light over a pixel, weighted by the cosine to the surface, that surfaces within one probe spacing
// (16 pixels) leave open. Screen probes hold the occlusion of everything larger, so the reach follows their spacing
// and not a distance in the world. Every length is in pixels or relative, so it works the same near and far.
// The occluders of a slice go into 32 sectors with an equal share of its light, after the visibility bitmask of
// Therrien et al. (2023), whose sectors have equal angles.
// The normal comes from the depth buffer: the probe lighting already follows the normal map.
float nextgi_near_visibility(ivec2 p_pixel, ivec2 p_screen, float p_depth) {
	vec3 position = nextgi_near_position(p_pixel, p_depth);
	// Toward the camera. The view rays of an orthographic projection are parallel.
	vec3 view = params.inv_projection[2][3] != 0.0 ? normalize(-position) : vec3(0.0, 0.0, 1.0);
	vec3 normal = cross(nextgi_near_tangent(p_pixel, ivec2(1, 0), p_screen, p_depth, position), nextgi_near_tangent(p_pixel, ivec2(0, 1), p_screen, p_depth, position));
	float normal_length = length(normal);
	normal = normal_length > 0.0 ? normal / normal_length : view;
	if (dot(normal, view) < 0.0) {
		normal = -normal;
	}

	const uint SLICES = 3u;
	const uint STEPS = 4u;
	const float REACH = 16.0;
	// Only a temporal upscaler or TAA averages this noise over the frames, so without one the pattern holds still.
	vec2 noise = nextgi_blue_noise_sample(p_pixel, params.near_noise_frame);
	float dither = nextgi_blue_noise_sample(p_pixel + ivec2(23, 41), params.near_noise_frame).x;
	float open_light = 0.0;
	float full_light = 0.0;
	for (uint slice = 0u; slice < SLICES; slice++) {
		float phi = (float(slice) + noise.x) * (PI / float(SLICES));
		vec2 direction = vec2(cos(phi), sin(phi));
		vec3 tangent = nextgi_view_reconstruct(params.inv_projection, (vec2(p_pixel) + 0.5 + direction * REACH) / params.screen_jitter.xy, p_depth) - position;
		tangent = normalize(tangent - view * dot(tangent, view));
		// The normal's part in the slice.
		vec2 slice_normal = vec2(dot(normal, view), dot(normal, tangent));
		float slice_length = length(slice_normal);
		if (!(slice_length > 1.0e-4)) {
			continue;
		}
		float gamma = clamp(atan(slice_normal.y, slice_normal.x), -0.49 * PI, 0.49 * PI);
		vec4 slice_light = nextgi_slice_light(gamma);

		uint covered = 0u;
		for (uint i = 0u; i < STEPS; i++) {
			float t = (float(i) + 0.25 + 0.75 * noise.y) / float(STEPS);
			// 1.5 pixels is the nearest step that leaves the pixel in every direction.
			vec2 offset = direction * max(t * t * REACH, 1.5);
			for (int side = -1; side <= 1; side += 2) {
				ivec2 sample_pixel = clamp(p_pixel + ivec2(round(offset * float(side))), ivec2(0), p_screen - 1);
				float sample_depth = texelFetch(depth_tex, sample_pixel, 0).r;
				if (!(sample_depth > 0.0)) {
					continue;
				}
				vec3 delta = nextgi_near_position(sample_pixel, sample_depth) - position;
				float lateral = dot(delta, tangent) * float(side);
				// Samples within about 1 degree of the surface's own plane are the surface, not occluders.
				if (lateral > 0.0 && dot(delta, normal) > 0.02 * length(delta)) {
					covered |= nextgi_occluder_sectors(lateral, dot(delta, view), float(side), gamma, slice_light, dither);
				}
			}
		}
		// Slices hold different amounts of light, so the result is a ratio of sums.
		float light = slice_length * slice_light.w;
		open_light += light * (1.0 - float(bitCount(covered)) / 32.0);
		full_light += light;
	}
	return full_light > 0.0 ? open_light / full_light : 1.0;
}

#endif // NEXTGI_NEAR_VISIBILITY_INC_GLSL

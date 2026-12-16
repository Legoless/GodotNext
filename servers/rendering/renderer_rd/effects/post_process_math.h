/**************************************************************************/
/*  post_process_math.h                                                   */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#pragma once

#include "core/math/math_funcs.h"
#include "core/math/vector2i.h"
#include "core/math/vector3.h"

#include <cmath>

namespace RendererRD {

// Clean-room post-processing math helpers shared between C++ setup/doctests and GLSL shaders.

inline constexpr int NEXTGI_MOTION_BLUR_TILE_PX = 16;
inline constexpr int NEXTGI_LOCAL_EXPOSURE_GRID_X = 32;
inline constexpr int NEXTGI_LOCAL_EXPOSURE_GRID_Y = 18;
inline constexpr int NEXTGI_LOCAL_EXPOSURE_GRID_Z = 16;
inline constexpr float NEXTGI_LOCAL_EXPOSURE_MIN_EV = -8.0f;
inline constexpr float NEXTGI_LOCAL_EXPOSURE_MAX_EV = 8.0f;

// Limit the integer weight so even a frame falling into a single histogram
// bin cannot overflow a 32-bit atomic counter.
inline uint32_t nextgi_histogram_sample_weight(const Size2i &p_size) {
	if (p_size.x <= 0 || p_size.y <= 0) {
		return 0;
	}
	const uint64_t pixels = uint64_t(p_size.x) * uint64_t(p_size.y);
	return MIN(256u, uint32_t(UINT32_MAX / pixels));
}

// Magnify the outer portion of each axis by the requested percentage of
// the half-frame. Inverse mapping stays monotonic even for a very late start.
inline float nextgi_chromatic_aberration_scale(float p_intensity, float p_start) {
	const float amount = CLAMP(p_intensity, 0.0f, 5.0f) * 0.01f;
	const float span = 1.0f - CLAMP(p_start, 0.0f, 1.0f);
	return amount > 0.0f && span > 0.0f ? amount / (span + amount) : 0.0f;
}

// Compute the motion-blur velocity multiplier from shutter amount, target FPS, and frame delta.
// When p_target_fps > 0, scales blur smoothly so 30 fps and 60 fps maintain consistent shutter angle.
inline float nextgi_motion_blur_velocity_scale(float p_amount, float p_target_fps, float p_delta_time) {
	if (p_amount <= 0.0f) {
		return 0.0f;
	}
	float fps_scale = 1.0f;
	if (p_target_fps > 0.0f && p_delta_time > 1e-5f) {
		fps_scale = CLAMP(1.0f / (p_target_fps * p_delta_time), 0.25f, 2.0f);
	}
	return CLAMP(p_amount, 0.0f, 4.0f) * fps_scale;
}

// A fast silhouette can travel much farther than the adjacent tile. At large
// radii, expand the tile in workgroup-sized steps to keep the search within
// twelve tiles in either direction, including for a full-width shutter.
inline int nextgi_motion_blur_tile_extent(int p_width, float p_max_uv) {
	constexpr int GROUP_PX = 8;
	constexpr int MAX_RADIUS_TILES = 12;
	return MAX(NEXTGI_MOTION_BLUR_TILE_PX, GROUP_PX * int(std::ceil(p_width * p_max_uv / (GROUP_PX * MAX_RADIUS_TILES))));
}

inline Size2i nextgi_motion_blur_tile_grid(const Size2i &p_color_size, int p_tile_px = NEXTGI_MOTION_BLUR_TILE_PX) {
	return Size2i(
			MAX((p_color_size.width + p_tile_px - 1) / p_tile_px, 1),
			MAX((p_color_size.height + p_tile_px - 1) / p_tile_px, 1));
}

inline float nextgi_motion_blur_max_uv(float p_max_percent) {
	return CLAMP(p_max_percent, 0.0f, 100.0f) * 0.01f;
}

// Convert CIE xy chromaticity to Bradford LMS cone response for linear white-balance adaptation.
inline Vector3 nextgi_cie_xy_to_lms(float p_x, float p_y) {
	const float y = MAX(p_y, 1e-4f);
	const float X = p_x / y;
	const float Y = 1.0f;
	const float Z = (1.0f - p_x - y) / y;
	// Standard Bradford chromatic adaptation matrix (XYZ -> LMS).
	return Vector3(
			0.8951f * X + 0.2664f * Y - 0.1614f * Z,
			-0.7502f * X + 1.7135f * Y + 0.0367f * Z,
			0.0389f * X - 0.0685f * Y + 1.0296f * Z);
}

// Compute CIE D-illuminant xy chromaticity from color temperature (Kelvin) + green/magenta tint.
// Exact D65 (0.31271, 0.32902) when p_temperature_k == 6500 and p_tint == 0.
inline void nextgi_temperature_tint_to_xy(float p_temperature_k, float p_tint, float &r_x, float &r_y) {
	const float T = CLAMP(p_temperature_k, 1500.0f, 15000.0f);
	float x = 0.31271f;
	if (T <= 7000.0f) {
		const float t1 = 1000.0f / T;
		const float t2 = t1 * t1;
		const float t3 = t2 * t1;
		x = -4.6070f * t3 + 2.9678f * t2 + 0.09911f * t1 + 0.244063f;
	} else {
		const float t1 = 1000.0f / T;
		const float t2 = t1 * t1;
		const float t3 = t2 * t1;
		x = -2.0064f * t3 + 1.9018f * t2 + 0.24748f * t1 + 0.237040f;
	}
	float y = -3.000f * x * x + 2.870f * x - 0.275f;
	// Shift chromaticity along the approximate iso-temperature (green-magenta) axis.
	const float tint = CLAMP(p_tint, -1.0f, 1.0f);
	y += tint * 0.05f;
	r_x = CLAMP(x, 0.15f, 0.65f);
	r_y = CLAMP(y, 0.15f, 0.65f);
}

// Compute linear RGB white-balance gain factors (normalized around D65, neutral = (1, 1, 1)).
// Raising temperature warms the scene (boosts red, reduces blue); lowering cools it.
inline Vector3 nextgi_white_balance_lms_scale(float p_temperature_k, float p_tint) {
	if (Math::abs(p_temperature_k - 6500.0f) < 1e-2f && Math::abs(p_tint) < 1e-4f) {
		return Vector3(1.0f, 1.0f, 1.0f);
	}
	float ref_x = 0.0f;
	float ref_y = 0.0f;
	float src_x = 0.0f;
	float src_y = 0.0f;
	nextgi_temperature_tint_to_xy(6500.0f, 0.0f, ref_x, ref_y);
	// Bradford chromatic adaptation from assumed scene illuminant (T, tint) to D65:
	// Higher Kelvin assumes a cooler illuminant and warms the image; positive tint assumes greener light and shifts magenta.
	nextgi_temperature_tint_to_xy(p_temperature_k, p_tint, src_x, src_y);
	const Vector3 ref_lms = nextgi_cie_xy_to_lms(ref_x, ref_y);
	const Vector3 src_lms = nextgi_cie_xy_to_lms(src_x, src_y);
	return Vector3(
			ref_lms.x / MAX(src_lms.x, 1e-4f),
			ref_lms.y / MAX(src_lms.y, 1e-4f),
			ref_lms.z / MAX(src_lms.z, 1e-4f));
}

// Smooth C-infinity parametric filmic S-curve (clean-room photographic curve):
// - p_slope: midtone contrast steepness (default 0.88)
// - p_toe: shadow rolloff strength (default 0.55)
// - p_shoulder: highlight rolloff strength (default 0.26)
// - p_black_clip: black toe clip offset (default 0.0)
// - p_white_clip: white shoulder headroom (default 0.04)
// Maps linear AP1 channel >= 0 strictly monotonically into [0, 1] with exact 0 -> 0 and 0.18 -> 0.18 anchor.
inline float nextgi_filmic_curve_scalar(float p_x, float p_slope, float p_toe, float p_shoulder, float p_black_clip, float p_white_clip) {
	const float x = MAX(p_x, 0.0f);
	if (x <= 1e-7f) {
		return 0.0f;
	}
	const float slope = CLAMP(p_slope, 0.1f, 3.0f);
	const float toe = CLAMP(p_toe, 0.0f, 1.0f);
	const float shoulder = CLAMP(p_shoulder, 0.0f, 1.0f);
	const float black_clip = CLAMP(p_black_clip, 0.0f, 0.5f);
	const float white_clip = CLAMP(p_white_clip, 0.0f, 0.5f);

	const float u = x / 0.18f;
	const float lx = std::log10(u);
	const float pow_toe = slope * (1.05f + 1.05f * toe);
	const float pow_sh = slope * (1.72f / (0.85f + 1.45f * shoulder));
	const float t = 1.0f / (1.0f + std::exp(-2.8f * lx));
	const float p = pow_toe * (1.0f - t) + pow_sh * t;

	const float v = std::pow(u, p);
	const float c_mid = (1.0f + white_clip) / 0.18f - 1.0f;
	const float y = ((1.0f + white_clip) * v) / (v + c_mid) - black_clip;
	return CLAMP(y, 0.0f, 1.0f);
}

} // namespace RendererRD

/**************************************************************************/
/*  test_post_process.cpp                                                 */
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

#include "tests/test_macros.h"

TEST_FORCE_LINK(test_post_process)

#include "scene/resources/environment.h"
#include "servers/rendering/renderer_rd/effects/post_process_math.h"
#include "servers/rendering/rendering_server.h"
#include "servers/rendering/storage/environment_storage.h"

#include <cmath>

using namespace RendererRD;

namespace TestPostProcess {

TEST_CASE("[PostProcess] Histogram sub-bin weights cannot overflow a full-frame counter") {
	CHECK_EQ(nextgi_histogram_sample_weight(Size2i()), 0u);
	CHECK_EQ(nextgi_histogram_sample_weight(Size2i(1, 1)), 256u);
	CHECK_EQ(nextgi_histogram_sample_weight(Size2i(3840, 2160)), 256u);
	CHECK_EQ(nextgi_histogram_sample_weight(Size2i(65536, 65536)), 0u);
	for (Size2i size : { Size2i(641, 361), Size2i(7680, 4320), Size2i(16384, 16384), Size2i(32768, 32768) }) {
		const uint64_t count = uint64_t(size.x) * uint64_t(size.y);
		const uint32_t weight = nextgi_histogram_sample_weight(size);
		CHECK_GT(weight, 0u);
		CHECK_LE(count * weight, uint64_t(UINT32_MAX));
		CHECK((weight == 256u || count * (weight + 1u) > UINT32_MAX));
	}
}

TEST_CASE("[PostProcess] Chromatic aberration preserves the center and supports fractional displacements") {
	CHECK_EQ(nextgi_chromatic_aberration_scale(0.0f, 0.0f), 0.0f);
	CHECK_EQ(nextgi_chromatic_aberration_scale(0.2f, 1.0f), 0.0f);
	CHECK_EQ(nextgi_chromatic_aberration_scale(-0.2f, 0.25f), 0.0f);
	CHECK_EQ(nextgi_chromatic_aberration_scale(9.0f, -0.5f), nextgi_chromatic_aberration_scale(5.0f, 0.0f));
	for (float start : { 0.0f, 0.25f, 0.9f, 0.999f }) {
		const float scale = nextgi_chromatic_aberration_scale(0.2f, start);
		REQUIRE_GT(scale, 0.0f);
		REQUIRE_LT(scale, 1.0f);
		// Map a source edge outward, then sample back at its original location.
		const float edge = 0.5f * (1.0f + start);
		const float output = edge + 0.001f;
		CHECK_EQ(output - (output - start) * scale, doctest::Approx(edge));
	}
	CHECK_LT(1920.0f * 0.75f * nextgi_chromatic_aberration_scale(0.05f, 0.25f), 1.0f);
}

TEST_CASE("[PostProcess] Motion blur velocity scale and tile grid math") {
	// Zero or negative amount produces zero velocity scale.
	CHECK(nextgi_motion_blur_velocity_scale(0.0f, 30.0f, 1.0f / 30.0f) == doctest::Approx(0.0f));
	CHECK(nextgi_motion_blur_velocity_scale(-0.5f, 30.0f, 1.0f / 30.0f) == doctest::Approx(0.0f));

	// At target FPS == actual FPS (30 fps), scale equals amount directly.
	CHECK(nextgi_motion_blur_velocity_scale(0.5f, 30.0f, 1.0f / 30.0f) == doctest::Approx(0.5f));

	// At 60 fps with target_fps = 30, 1/(30 * 1/60) = 2.0 (clamped at 2.0) -> consistent shutter angle across frame rates.
	CHECK(nextgi_motion_blur_velocity_scale(0.5f, 30.0f, 1.0f / 60.0f) == doctest::Approx(1.0f));

	// With target_fps == 0 (disabled FPS normalization), scale equals amount directly.
	CHECK(nextgi_motion_blur_velocity_scale(0.75f, 0.0f, 1.0f / 120.0f) == doctest::Approx(0.75f));

	// Max velocity percent maps cleanly to [0, 1] UV fraction.
	CHECK(nextgi_motion_blur_max_uv(5.0f) == doctest::Approx(0.05f));
	CHECK(nextgi_motion_blur_max_uv(0.0f) == doctest::Approx(0.0f));
	CHECK(nextgi_motion_blur_max_uv(150.0f) == doctest::Approx(1.0f));

	// Tile grid rounds up cleanly for 4K, 1080p, and odd sizes.
	CHECK(nextgi_motion_blur_tile_grid(Size2i(3840, 2160)) == Size2i(240, 135));
	CHECK(nextgi_motion_blur_tile_grid(Size2i(1920, 1080)) == Size2i(120, 68));
	CHECK(nextgi_motion_blur_tile_grid(Size2i(1, 1)) == Size2i(1, 1));
	CHECK_EQ(nextgi_motion_blur_tile_extent(3840, 0.0f), 16);
	CHECK_EQ(nextgi_motion_blur_tile_extent(3840, 0.05f), 16);
	CHECK_EQ(nextgi_motion_blur_tile_extent(3841, 0.05f), 24);
	CHECK_EQ(nextgi_motion_blur_tile_extent(7680, 0.05f), 32);
	CHECK_EQ(nextgi_motion_blur_tile_extent(3840, 1.0f), 320);
	CHECK(nextgi_motion_blur_tile_grid(Size2i(3841, 2161), 24) == Size2i(161, 91));
}

TEST_CASE("[PostProcess] White balance Bradford LMS adaptation") {
	// D65 neutral point (6500K, tint 0) is exact identity (1, 1, 1).
	const Vector3 neutral = nextgi_white_balance_lms_scale(6500.0f, 0.0f);
	CHECK(neutral.x == doctest::Approx(1.0f));
	CHECK(neutral.y == doctest::Approx(1.0f));
	CHECK(neutral.z == doctest::Approx(1.0f));

	// Warmer temperature (> 6500K) boosts long-wavelength (L/red) relative to short-wavelength (S/blue).
	const Vector3 warm = nextgi_white_balance_lms_scale(8500.0f, 0.0f);
	CHECK(warm.x > warm.z);
	CHECK(warm.x > 1.0f);
	CHECK(warm.z < 1.0f);

	// Cooler temperature (< 6500K) boosts short-wavelength (S/blue) relative to long-wavelength (L/red).
	const Vector3 cool = nextgi_white_balance_lms_scale(4500.0f, 0.0f);
	CHECK(cool.z > cool.x);
	CHECK(cool.z > 1.0f);
	CHECK(cool.x < 1.0f);

	// Positive tint shifts magenta (reduces M/green relative to L/S); negative tint shifts green.
	const Vector3 magenta = nextgi_white_balance_lms_scale(6500.0f, 0.5f);
	const Vector3 green = nextgi_white_balance_lms_scale(6500.0f, -0.5f);
	CHECK(magenta.y < green.y);
	CHECK(magenta.x > green.x);
	CHECK(magenta.z > green.z);
}

TEST_CASE("[PostProcess] ACES Filmic parametric curve anchors and monotonicity") {
	// Default UE-style parameters: slope=0.88, toe=0.55, shoulder=0.26, black_clip=0.0, white_clip=0.04.
	CHECK(nextgi_filmic_curve_scalar(0.0f, 0.88f, 0.55f, 0.26f, 0.0f, 0.04f) == doctest::Approx(0.0f));
	CHECK(nextgi_filmic_curve_scalar(-1.0f, 0.88f, 0.55f, 0.26f, 0.0f, 0.04f) == doctest::Approx(0.0f));
	// Middle gray (0.18) anchors cleanly at 0.18 with black_clip = 0.
	CHECK(nextgi_filmic_curve_scalar(0.18f, 0.88f, 0.55f, 0.26f, 0.0f, 0.04f) == doctest::Approx(0.18f).epsilon(1e-4));

	// Strict monotonicity and bounded [0, 1] output across extreme slider combinations.
	const float slopes[] = { 0.4f, 0.88f, 1.5f };
	const float toes[] = { 0.0f, 0.55f, 1.0f };
	const float shoulders[] = { 0.0f, 0.26f, 1.0f };
	for (float s : slopes) {
		for (float t : toes) {
			for (float sh : shoulders) {
				float prev = -1.0f;
				for (int ev = -6; ev <= 8; ev++) {
					const float x = 0.18f * std::pow(2.0f, float(ev));
					const float y = nextgi_filmic_curve_scalar(x, s, t, sh, 0.0f, 0.04f);
					CHECK(y >= 0.0f);
					CHECK(y <= 1.0f);
					CHECK(y >= prev);
					prev = y;
				}
			}
		}
	}

	// Lowering toe lifts shadows; raising shoulder softens bright highlights; raising slope increases highlight contrast.
	CHECK(nextgi_filmic_curve_scalar(0.03f, 0.88f, 0.15f, 0.26f, 0.0f, 0.04f) >
			nextgi_filmic_curve_scalar(0.03f, 0.88f, 0.75f, 0.26f, 0.0f, 0.04f));
	CHECK(nextgi_filmic_curve_scalar(2.0f, 0.88f, 0.55f, 0.70f, 0.0f, 0.04f) <
			nextgi_filmic_curve_scalar(2.0f, 0.88f, 0.55f, 0.15f, 0.0f, 0.04f));
	CHECK(nextgi_filmic_curve_scalar(1.0f, 1.25f, 0.55f, 0.26f, 0.0f, 0.04f) >
			nextgi_filmic_curve_scalar(1.0f, 0.65f, 0.55f, 0.26f, 0.0f, 0.04f));
}

TEST_CASE("[SceneTree][PostProcess] Long shutter reconstruction can request more than 19 taps") {
	Ref<Environment> env;
	env.instantiate();
	CHECK_EQ(env->get_motion_blur_sample_count(), 13);
	const RendererEnvironmentStorage *storage = RendererEnvironmentStorage::get_singleton();
	REQUIRE(storage != nullptr);
	for (int taps : { 1, 5, 19, 31, 63, 65 }) {
		env->set_motion_blur_sample_count(taps);
		RenderingServer::get_singleton()->sync();
		CHECK_EQ(env->get_motion_blur_sample_count(), CLAMP(taps, 5, 63));
		CHECK_EQ(storage->environment_get_post_process(env->get_rid()).motion_blur_sample_count, CLAMP(taps, 5, 63));
	}
}

TEST_CASE("[SceneTree][PostProcess] Environment post-processing defaults and storage plumbing") {
	Ref<Environment> env;
	env.instantiate();

	// All new post-processing passes default to off/neutral so existing scenes stay unchanged.
	CHECK_FALSE(env->is_motion_blur_enabled());
	CHECK(env->get_motion_blur_amount() == doctest::Approx(0.5f));
	CHECK(env->get_motion_blur_max() == doctest::Approx(5.0f));
	CHECK(env->get_motion_blur_target_fps() == doctest::Approx(30.0f));

	CHECK_FALSE(env->is_local_exposure_enabled());
	CHECK(env->get_local_exposure_highlight_contrast() == doctest::Approx(1.0f));
	CHECK(env->get_local_exposure_shadow_contrast() == doctest::Approx(1.0f));
	CHECK(env->get_local_exposure_detail_strength() == doctest::Approx(1.0f));

	CHECK_FALSE(env->is_lens_flare_enabled());
	CHECK(env->get_vignette_intensity() == doctest::Approx(0.0f));
	CHECK(env->get_chromatic_aberration_intensity() == doctest::Approx(0.0f));
	CHECK(env->get_film_grain_intensity() == doctest::Approx(0.0f));
	CHECK(env->get_tonemap_sharpen() == doctest::Approx(0.0f));
	CHECK_FALSE(env->is_white_balance_enabled());
	CHECK_FALSE(env->is_color_grading_enabled());

	// Exercise setters, clamping, and ACES Filmic tonemapper enum.
	env->set_tonemapper(Environment::TONE_MAPPER_ACES_FILMIC);
	CHECK(env->get_tonemapper() == Environment::TONE_MAPPER_ACES_FILMIC);
	env->set_tonemap_filmic_slope(0.92f);
	env->set_tonemap_filmic_toe(0.45f);
	env->set_tonemap_filmic_shoulder(0.30f);
	env->set_tonemap_sharpen(0.35f);

	env->set_motion_blur_enabled(true);
	env->set_motion_blur_amount(0.6f);
	env->set_motion_blur_max(6.0f);
	env->set_motion_blur_sample_count(15);

	env->set_local_exposure_enabled(true);
	env->set_local_exposure_highlight_contrast(0.85f);
	env->set_local_exposure_shadow_contrast(0.75f);
	env->set_local_exposure_detail_strength(1.1f);

	env->set_lens_flare_enabled(true);
	env->set_lens_flare_intensity(0.3f);
	env->set_lens_flare_threshold(3.5f);
	env->set_lens_flare_tint(Color(1.0f, 0.92f, 0.85f));

	env->set_vignette_intensity(0.4f);
	env->set_chromatic_aberration_intensity(0.25f);
	env->set_chromatic_aberration_start_offset(0.3f);
	env->set_film_grain_intensity(0.15f);
	env->set_film_grain_texel_size(1.5f);

	env->set_white_balance_enabled(true);
	env->set_white_balance_temperature(6800.0f);
	env->set_white_balance_tint(-0.05f);

	env->set_color_grading_enabled(true);
	env->set_color_grading_gain(Environment::COLOR_GRADING_RANGE_SHADOWS, Color(0.95f, 0.98f, 1.05f));
	env->set_color_grading_gain(Environment::COLOR_GRADING_RANGE_HIGHLIGHTS, Color(1.04f, 1.01f, 0.96f));

	// Flush RenderingServer queue and verify storage state.
	RenderingServer::get_singleton()->sync();
	const RendererEnvironmentStorage *storage = RendererEnvironmentStorage::get_singleton();
	REQUIRE(storage != nullptr);
	const RendererEnvironmentStorage::PostProcessData &pp = storage->environment_get_post_process(env->get_rid());
	CHECK(storage->environment_get_tone_mapper(env->get_rid()) == RSE::ENV_TONE_MAPPER_ACES_FILMIC);
	CHECK(pp.motion_blur_enabled);
	CHECK(pp.motion_blur_amount == doctest::Approx(0.6f));
	CHECK(pp.motion_blur_sample_count == 15);
	CHECK(pp.local_exposure_enabled);
	CHECK(pp.local_exposure_highlight_contrast == doctest::Approx(0.85f));
	CHECK(pp.local_exposure_shadow_contrast == doctest::Approx(0.75f));
	CHECK(pp.lens_flare_enabled);
	CHECK(pp.lens_flare_intensity == doctest::Approx(0.3f));
	CHECK(pp.vignette_intensity == doctest::Approx(0.4f));
	CHECK(pp.chromatic_aberration_intensity == doctest::Approx(0.25f));
	CHECK(pp.film_grain_intensity == doctest::Approx(0.15f));
	CHECK(pp.tonemap_sharpen == doctest::Approx(0.35f));
	CHECK(pp.filmic_slope == doctest::Approx(0.92f));
	CHECK(pp.white_balance_enabled);
	CHECK(pp.white_balance_temperature == doctest::Approx(6800.0f));
	CHECK(pp.color_grading_enabled);
	CHECK(pp.color_grading_ranges[Environment::COLOR_GRADING_RANGE_SHADOWS].gain.b == doctest::Approx(1.05f));
	CHECK(pp.color_grading_ranges[Environment::COLOR_GRADING_RANGE_HIGHLIGHTS].gain.r == doctest::Approx(1.04f));
}

} // namespace TestPostProcess

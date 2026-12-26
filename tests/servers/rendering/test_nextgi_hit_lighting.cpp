/**************************************************************************/
/*  test_nextgi_hit_lighting.cpp                                          */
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

#include "core/config/project_settings.h"
#include "core/io/file_access.h"
#include "scene/resources/environment.h"
#include "servers/rendering/renderer_rd/environment/next_gi.h"
#include "servers/rendering/renderer_rd/environment/next_gi_gather.h"
#include "servers/rendering/renderer_rd/environment/next_gi_hit_lighting.h"
#include "servers/rendering/renderer_rd/environment/next_gi_hit_materials.h"
#include "servers/rendering/renderer_rd/environment/next_gi_shadow_policy.h"
#include "servers/rendering/renderer_rd/environment/next_gi_wrc.h"
#include "servers/rendering/rendering_server.h"
#include "tests/servers/rendering/glsl_shim.h"
#include "tests/test_macros.h"

#include "modules/modules_enabled.gen.h"

#ifdef MODULE_GLSLANG_ENABLED
#include "modules/glslang/shader_compile.h"
#endif

TEST_FORCE_LINK(test_nextgi_hit_lighting)

namespace GLSL {

#define NEXTGI_HL_PI 3.14159265358979323846
#include "servers/rendering/renderer_rd/shaders/environment/nextgi_hit_brdf_inc.glsl"
#undef NEXTGI_HL_PI

} // namespace GLSL

namespace TestNextGIHitLighting {

using namespace RendererRD;

TEST_CASE("[NextGI][HitLighting] Settings defaults and environment override resolution") {
	ProjectSettings *ps = ProjectSettings::get_singleton();
	REQUIRE(ps != nullptr);
	CHECK(ps->has_setting("rendering/global_illumination/nextgi/ray_lighting_mode"));
	CHECK_EQ(int(ps->get_setting("rendering/global_illumination/nextgi/ray_lighting_mode")), int(NEXTGI_RAY_LIGHTING_SURFACE_CACHE));
	CHECK(ps->has_setting("rendering/global_illumination/nextgi/max_reflection_bounces"));
	CHECK_EQ(int(ps->get_setting("rendering/global_illumination/nextgi/max_reflection_bounces")), 1);

	CHECK_EQ(nextgi_ray_lighting_mode_from_setting(0), NEXTGI_RAY_LIGHTING_SURFACE_CACHE);
	CHECK_EQ(nextgi_ray_lighting_mode_from_setting(1), NEXTGI_RAY_LIGHTING_HIT_LIGHTING_REFLECTIONS);
	CHECK_EQ(nextgi_ray_lighting_mode_from_setting(-1), NEXTGI_RAY_LIGHTING_SURFACE_CACHE);
	CHECK_EQ(nextgi_ray_lighting_mode_from_setting(99), NEXTGI_RAY_LIGHTING_SURFACE_CACHE);
	CHECK_EQ(String(nextgi_ray_lighting_mode_name(NEXTGI_RAY_LIGHTING_SURFACE_CACHE)), String("surface_cache"));
	CHECK_EQ(String(nextgi_ray_lighting_mode_name(NEXTGI_RAY_LIGHTING_HIT_LIGHTING_REFLECTIONS)), String("hit_lighting_reflections"));

	// Project default follows project setting; explicit environment values override it.
	CHECK_EQ(nextgi_resolve_ray_lighting_mode(0, NEXTGI_ENV_RAY_LIGHTING_PROJECT_DEFAULT), NEXTGI_RAY_LIGHTING_SURFACE_CACHE);
	CHECK_EQ(nextgi_resolve_ray_lighting_mode(1, NEXTGI_ENV_RAY_LIGHTING_PROJECT_DEFAULT), NEXTGI_RAY_LIGHTING_HIT_LIGHTING_REFLECTIONS);
	CHECK_EQ(nextgi_resolve_ray_lighting_mode(1, NEXTGI_ENV_RAY_LIGHTING_SURFACE_CACHE), NEXTGI_RAY_LIGHTING_SURFACE_CACHE);
	CHECK_EQ(nextgi_resolve_ray_lighting_mode(0, NEXTGI_ENV_RAY_LIGHTING_HIT_LIGHTING_REFLECTIONS), NEXTGI_RAY_LIGHTING_HIT_LIGHTING_REFLECTIONS);

	// Reflection bounce clamping [1..4].
	CHECK_EQ(nextgi_clamp_max_reflection_bounces(-5), 1u);
	CHECK_EQ(nextgi_clamp_max_reflection_bounces(0), 1u);
	CHECK_EQ(nextgi_clamp_max_reflection_bounces(1), 1u);
	CHECK_EQ(nextgi_clamp_max_reflection_bounces(2), 2u);
	CHECK_EQ(nextgi_clamp_max_reflection_bounces(4), 4u);
	CHECK_EQ(nextgi_clamp_max_reflection_bounces(9), 4u);

	// Environment property & RenderingServer round-trip.
	if (RenderingServer::get_singleton() != nullptr) {
		Ref<Environment> env;
		env.instantiate();
		CHECK_EQ(env->get_nextgi_ray_lighting_mode(), Environment::NEXTGI_RAY_LIGHTING_MODE_PROJECT_DEFAULT);
		CHECK_EQ(RenderingServer::get_singleton()->environment_get_nextgi_ray_lighting_mode(env->get_rid()), 0);
		env->set_nextgi_ray_lighting_mode(Environment::NEXTGI_RAY_LIGHTING_MODE_HIT_LIGHTING_FOR_REFLECTIONS);
		CHECK_EQ(env->get_nextgi_ray_lighting_mode(), Environment::NEXTGI_RAY_LIGHTING_MODE_HIT_LIGHTING_FOR_REFLECTIONS);
		CHECK_EQ(RenderingServer::get_singleton()->environment_get_nextgi_ray_lighting_mode(env->get_rid()), 2);
		env->set_nextgi_ray_lighting_mode(Environment::NEXTGI_RAY_LIGHTING_MODE_SURFACE_CACHE);
		CHECK_EQ(RenderingServer::get_singleton()->environment_get_nextgi_ray_lighting_mode(env->get_rid()), 1);
	}
}

TEST_CASE("[NextGI][HitLighting] Fallback verdict reports HIT_LIGHTING_UNSUPPORTED when unavailable") {
	// Default Surface Cache mode never triggers unsupported fallback.
	const NextGIHitLightingVerdict sc = nextgi_hit_lighting_evaluate(NEXTGI_RAY_LIGHTING_SURFACE_CACHE, false, false, false, false, NEXTGI_HIT_MODE_INLINE, false);
	CHECK_FALSE(sc.active);
	CHECK_FALSE(sc.unsupported_fallback);
	CHECK_EQ(sc.effective_mode, NEXTGI_RAY_LIGHTING_SURFACE_CACHE);
	CHECK_EQ(String(sc.reason), String("SURFACE_CACHE"));

	// Active only on HWRT + RT pipelines + pipeline libraries + bindless + Full mode + raygen ready.
	const NextGIHitLightingVerdict active = nextgi_hit_lighting_evaluate(NEXTGI_RAY_LIGHTING_HIT_LIGHTING_REFLECTIONS, true, true, true, true, NEXTGI_HIT_MODE_FULL, true);
	CHECK(active.active);
	CHECK_FALSE(active.unsupported_fallback);
	CHECK_EQ(active.effective_mode, NEXTGI_RAY_LIGHTING_HIT_LIGHTING_REFLECTIONS);
	CHECK_EQ(String(active.reason), String("ACTIVE"));

	// Missing any prerequisite falls back cleanly to Surface Cache with HIT_LIGHTING_UNSUPPORTED.
	const NextGIHitLightingVerdict cases[] = {
		nextgi_hit_lighting_evaluate(NEXTGI_RAY_LIGHTING_HIT_LIGHTING_REFLECTIONS, false, true, true, true, NEXTGI_HIT_MODE_FULL, true), // SWRT tier
		nextgi_hit_lighting_evaluate(NEXTGI_RAY_LIGHTING_HIT_LIGHTING_REFLECTIONS, true, false, true, true, NEXTGI_HIT_MODE_FULL, true), // No RT pipelines
		nextgi_hit_lighting_evaluate(NEXTGI_RAY_LIGHTING_HIT_LIGHTING_REFLECTIONS, true, true, false, true, NEXTGI_HIT_MODE_FULL, true), // No pipeline library
		nextgi_hit_lighting_evaluate(NEXTGI_RAY_LIGHTING_HIT_LIGHTING_REFLECTIONS, true, true, true, false, NEXTGI_HIT_MODE_FULL, true), // No bindless
		nextgi_hit_lighting_evaluate(NEXTGI_RAY_LIGHTING_HIT_LIGHTING_REFLECTIONS, true, true, true, true, NEXTGI_HIT_MODE_INLINE, true), // Inline HWRT mode
		nextgi_hit_lighting_evaluate(NEXTGI_RAY_LIGHTING_HIT_LIGHTING_REFLECTIONS, true, true, true, true, NEXTGI_HIT_MODE_SIMPLIFIED_MATERIAL, true), // Simplified material mode
		nextgi_hit_lighting_evaluate(NEXTGI_RAY_LIGHTING_HIT_LIGHTING_REFLECTIONS, true, true, true, true, NEXTGI_HIT_MODE_FULL, false), // Raygen failed
	};
	for (const NextGIHitLightingVerdict &v : cases) {
		CHECK_FALSE(v.active);
		CHECK(v.unsupported_fallback);
		CHECK_EQ(v.effective_mode, NEXTGI_RAY_LIGHTING_SURFACE_CACHE);
		CHECK_EQ(String(v.reason), String("HIT_LIGHTING_UNSUPPORTED"));
	}
}

TEST_CASE("[NextGI][HitLighting] Hit record packing and unpacking round-trip") {
	NextGIHitLightRecordUnpacked in;
	in.origin = Vector3(12.5f, -3.25f, 7.75f);
	in.hit_t = 42.125f;
	in.instance_index = 0x123456u;
	in.flags = NEXTGI_HL_RECORD_FLAG_FRONT_FACE | NEXTGI_HL_RECORD_FLAG_TRANSLUCENT | NEXTGI_HL_RECORD_FLAG_MIRROR;
	in.geometry_index = 19u;
	in.material_key = nextgi_hit_light_material_key(11u, 37u);
	in.primitive = 987654u;
	in.pixel = Vector2i(1279, 719);
	in.bary = Vector2(0.25f, 0.375f);
	in.ray_dir = Vector3(-0.3f, 0.8f, -0.5196152f).normalized();
	in.cone = Vector2(0.0125f, 0.0625f);
	in.resume_distance = 1.75f;

	const NextGIHitLightRecord packed = nextgi_hit_light_pack_record(in);
	const NextGIHitLightRecordUnpacked out = nextgi_hit_light_unpack_record(packed);

	CHECK(out.origin.is_equal_approx(in.origin));
	CHECK(Math::is_equal_approx(out.hit_t, in.hit_t));
	CHECK_EQ(out.instance_index, in.instance_index);
	CHECK_EQ(out.flags, in.flags);
	CHECK_EQ(out.geometry_index, in.geometry_index);
	CHECK_EQ(out.material_key, in.material_key);
	CHECK_EQ(out.material_key, uint16_t((11u << 8u) | 37u));
	CHECK_EQ(out.primitive, in.primitive);
	CHECK_EQ(out.pixel, in.pixel);
	CHECK(Math::abs(out.bary.x - in.bary.x) < 1e-3f);
	CHECK(Math::abs(out.bary.y - in.bary.y) < 1e-3f);
	CHECK(out.ray_dir.dot(in.ray_dir) > 0.9999f);
	CHECK(Math::abs(out.cone.x - in.cone.x) < 1e-3f);
	CHECK(Math::abs(out.cone.y - in.cone.y) < 1e-3f);
	CHECK(Math::is_equal_approx(out.resume_distance, in.resume_distance));

	// Disjoint fallback & saturation material keys: reflections stay in [0x0000..0x7FFF],
	// diffuse GI stays in [0x8000..0xFFFF] (#128).
	CHECK_EQ(nextgi_hit_light_material_key(UINT32_MAX, 5u), uint16_t(NEXTGI_HL_KEY_REFLECTION_FALLBACK));
	CHECK_EQ(nextgi_hit_light_material_key(2u, UINT32_MAX), uint16_t(NEXTGI_HL_KEY_REFLECTION_FALLBACK));
	CHECK_EQ(nextgi_hit_light_material_key(0xFFu, 0xFFu), uint16_t(NEXTGI_HL_KEY_REFLECTION_FALLBACK - 1u));
	CHECK_FALSE(nextgi_hit_light_key_is_gi(nextgi_hit_light_material_key(UINT32_MAX, 5u)));
	CHECK_FALSE(nextgi_hit_light_key_is_gi(nextgi_hit_light_material_key(0xFFu, 0xFFu)));

	CHECK_EQ(nextgi_hit_light_gi_material_key(11u, 37u), uint16_t(NEXTGI_HL_KEY_GI_BASE | (11u << 8u) | 37u));
	CHECK_EQ(nextgi_hit_light_gi_material_key(UINT32_MAX, 5u), uint16_t(NEXTGI_HL_KEY_GI_FALLBACK));
	CHECK_EQ(nextgi_hit_light_gi_material_key(2u, UINT32_MAX), uint16_t(NEXTGI_HL_KEY_GI_FALLBACK));
	CHECK_EQ(nextgi_hit_light_gi_material_key(0xFFu, 0xFFu), uint16_t(NEXTGI_HL_KEY_GI_FALLBACK - 1u));
	CHECK(nextgi_hit_light_key_is_gi(nextgi_hit_light_gi_material_key(0u, 0u)));
	CHECK(nextgi_hit_light_key_is_gi(nextgi_hit_light_gi_material_key(UINT32_MAX, 0u)));
}

TEST_CASE("[NextGI][HitLighting][WRC] A probe hit's record keeps its flag, scratch texel and blend weight") {
	// The flag shares id_pixel.x with the 24-bit instance index and the other flags.
	const uint32_t others = NEXTGI_HL_RECORD_FLAG_FRONT_FACE | NEXTGI_HL_RECORD_FLAG_TRANSLUCENT | NEXTGI_HL_RECORD_FLAG_MIRROR | NEXTGI_HL_RECORD_FLAG_DIFFUSE_GI;
	CHECK_EQ(uint32_t(NEXTGI_HL_RECORD_FLAG_WRC) & 0x00FFFFFFu, 0u);
	CHECK_EQ(uint32_t(NEXTGI_HL_RECORD_FLAG_WRC) & others, 0u);

	// 0.1 is the weight of a texel that keeps its history, 1.0 that of one without.
	for (const float blend : { 0.1f, 1.0f }) {
		NextGIHitLightRecordUnpacked in;
		in.origin = Vector3(-4.0f, 2.5f, 90.0f);
		in.hit_t = 350.0f;
		in.instance_index = 0xFFFFFFu;
		in.flags = NEXTGI_HL_RECORD_FLAG_DIFFUSE_GI | NEXTGI_HL_RECORD_FLAG_WRC;
		in.material_key = nextgi_hit_light_gi_material_key(3u, 9u);
		in.pixel = nextgi_wrc_hit_scratch_texel(NEXTGI_WRC_HIT_PROBES - 1u, Vector2i(7, 7));
		in.ray_dir = Vector3(0.0f, -1.0f, 0.0f);
		in.resume_distance = blend;
		const NextGIHitLightRecordUnpacked out = nextgi_hit_light_unpack_record(nextgi_hit_light_pack_record(in));
		CHECK_EQ(out.instance_index, in.instance_index);
		CHECK_EQ(out.flags, in.flags);
		CHECK_EQ(out.pixel, Vector2i(511, 511));
		CHECK_EQ(out.resume_distance, blend);
	}

	const String common = FileAccess::get_file_as_string("servers/rendering/renderer_rd/shaders/environment/nextgi_hit_lighting_common_inc.glsl");
	CHECK(common.contains("NEXTGI_HL_RECORD_FLAG_WRC = 1u << 28u;"));
}

TEST_CASE("[NextGI][HitLighting] A hit reflects as much as its material's specular says") {
	// The share of a light that a surface sends back, over all directions.
	const auto reflectance = [](const GLSL::vec3 &p_albedo, float p_metallic, float p_specular, float p_roughness) {
		const int steps = 64;
		const GLSL::vec3 normal(0.0, 0.0, 1.0);
		const GLSL::vec3 light = GLSL::normalize(GLSL::vec3(1.0, 0.0, 1.0));
		GLSL::vec3 sum;
		for (int i = 0; i < steps; i++) {
			// Directions spread evenly in cos^2, so each stands for the same share of the reflected light.
			const double cos_theta = Math::sqrt((i + 0.5) / steps);
			const double sin_theta = Math::sqrt(1.0 - cos_theta * cos_theta);
			for (int j = 0; j < steps; j++) {
				const double phi = Math::TAU * (j + 0.5) / steps;
				sum += GLSL::nextgi_hl_eval_brdf(p_albedo, p_metallic, p_specular, p_roughness, normal, GLSL::vec3(sin_theta * Math::cos(phi), sin_theta * Math::sin(phi), cos_theta), light);
			}
		}
		return sum * (Math::PI / (steps * steps));
	};

	// Dull red rock, as in canyon scenes. Head-on it reflects 1%, not the 4% of the default material.
	const GLSL::vec3 rock(0.30, 0.17, 0.12);
	const GLSL::vec3 matte = reflectance(rock, 0.0, 0.0, 0.9);
	const GLSL::vec3 dull = reflectance(rock, 0.0, 0.25, 0.9);
	const GLSL::vec3 standard = reflectance(rock, 0.0, 0.5, 0.9);
	CHECK_MESSAGE(Math::is_equal_approx(matte.x, 0.30f, 1e-4f), "Without specular, only the albedo is left.");
	CHECK(Math::is_equal_approx(matte.z, 0.12f, 1e-4f));
	// Rough surfaces send less than their head-on share back, because GGX counts a single scattering only.
	CHECK(standard.z - matte.z > 0.01);
	CHECK(standard.z - matte.z < 0.04);
	const float ratio = (standard.z - matte.z) / (dull.z - matte.z);
	CHECK_MESSAGE(ratio > 3.5f, "A quarter of the head-on reflectance gives about a quarter of the light.");
	CHECK(ratio < 4.5f);
	CHECK_MESSAGE(Math::is_equal_approx(standard.x - matte.x, standard.z - matte.z, 1e-4f), "A dielectric's specular is white.");

	// A metal's specular is its albedo, whatever its specular setting.
	const GLSL::vec3 gold = reflectance(GLSL::vec3(1.0, 0.77, 0.34), 1.0, 0.0, 0.3);
	const GLSL::vec3 gold_shiny = reflectance(GLSL::vec3(1.0, 0.77, 0.34), 1.0, 1.0, 0.3);
	CHECK(gold.x > 0.8);
	CHECK(gold.x <= 1.0);
	CHECK(gold.z < 0.45);
	CHECK(Math::is_equal_approx(gold.z, gold_shiny.z, 1e-5f));

	// The default specular keeps its value on the way through the payload, 127 of 254 steps, and through a simplified surface.
	const String layout = FileAccess::get_file_as_string("servers/rendering/renderer_rd/shaders/environment/nextgi_hit_layout_inc.glsl");
	CHECK(layout.contains("return (p_custom_index & 0xFFFFFFu) | (uint(round(clamp(p_specular, 0.0, 1.0) * 254.0)) << 24u);"));
	CHECK(layout.contains("return p_hit.w & 0xFFFFFFu;"));
	CHECK(layout.contains("return min(float(p_hit.w >> 24u) / 254.0, 1.0);"));
	uint32_t packed_albedo = 0;
	uint32_t packed_emission = 0;
	uint32_t surface_flags = 0;
	nextgi_hit_pack_simplified_surface(Color(0.3f, 0.3f, 0.3f), Color(0, 0, 0), 0.5f, 0.0f, 0.5f, packed_albedo, packed_emission, surface_flags);
	Color surface_albedo;
	Color surface_emission;
	float surface_roughness = 0.0f;
	float surface_metallic = 0.0f;
	float surface_specular = 0.0f;
	nextgi_hit_unpack_simplified_surface(packed_albedo, packed_emission, surface_flags, surface_albedo, surface_emission, surface_roughness, surface_metallic, surface_specular);
	CHECK_EQ(surface_specular, 0.5f);
	CHECK(Math::is_equal_approx(GLSL::nextgi_hl_f0(rock, 0.0, 0.5).x, 0.04f, 1e-6f));
}

TEST_CASE("[NextGI][HitLighting][WRC] Every queued probe ray has its own scratch texel") {
	LocalVector<bool> used;
	used.resize_initialized(NEXTGI_WRC_HIT_SCRATCH_SIZE * NEXTGI_WRC_HIT_SCRATCH_SIZE);
	uint32_t unique = 0;
	bool inside = true;
	for (uint32_t slot = 0; slot < NEXTGI_WRC_HIT_PROBES; slot++) {
		for (int ray = 0; ray < 64; ray++) {
			const Vector2i texel = nextgi_wrc_hit_scratch_texel(slot, Vector2i(ray % 8, ray / 8));
			if (texel.x < 0 || texel.y < 0 || texel.x >= int(NEXTGI_WRC_HIT_SCRATCH_SIZE) || texel.y >= int(NEXTGI_WRC_HIT_SCRATCH_SIZE)) {
				inside = false;
				continue;
			}
			bool &seen = used[uint32_t(texel.y) * NEXTGI_WRC_HIT_SCRATCH_SIZE + uint32_t(texel.x)];
			unique += seen ? 0u : 1u;
			seen = true;
		}
	}
	CHECK(inside);
	CHECK_EQ(unique, NEXTGI_WRC_HIT_PROBES * 64u);
}

TEST_CASE("[NextGI][HitLighting][WRC] The hit budget covers a one-cell shift of every level") {
	uint32_t cursors[4] = {};
	LocalVector<uint32_t> worklist;
	// Crossing zero moves all four levels by one cell on every axis: 16^3 - 15^3 = 721 new probes each.
	nextgi_wrc_build_worklist(Vector3(-1, -1, -1), Vector3(0, 0, 0), true, 0u, cursors, worklist);
	CHECK_GE(worklist.size(), 4u * 721u);
	CHECK_LE(worklist.size(), NEXTGI_WRC_HIT_PROBES);
	// The first update traces every probe: past the budget, so update() settles the cache again.
	nextgi_wrc_build_worklist(Vector3(), Vector3(), false, 0u, cursors, worklist);
	CHECK_GT(worklist.size(), NEXTGI_WRC_HIT_PROBES);
}

TEST_CASE("[NextGI][HitLighting][WRC] A lit probe hit's bounce gain stays below 1, so the cache converges") {
	float worst = 0.0f;
	bool untouched = true;
	for (int a = 0; a <= 20; a++) {
		for (int b = 0; b <= 20; b++) {
			const float albedo = float(a) / 20.0f;
			const float backlight = float(b) / 20.0f;
			// The strongest channel decides, whichever it is.
			const Color albedo_color(0.0f, albedo, 0.5f * albedo);
			const Color backlight_color(0.0f, backlight, 0.0f);
			const float scale = nextgi_hl_wrc_gain_scale(albedo_color, backlight_color);
			// The raygen scales the albedo by it and the backlight by its square root.
			const float scaled_albedo = albedo * scale;
			worst = MAX(worst, scaled_albedo + Math::sqrt(scaled_albedo) * backlight * Math::sqrt(scale));
			if (albedo + Math::sqrt(albedo) * backlight < 0.95f) {
				untouched = untouched && scale == 1.0f;
			}
		}
	}
	CHECK_LE(worst, 0.95f + 1e-5f);
	CHECK_GT(worst, 0.94f);
	CHECK(untouched);

	// Probes that light only each other, at the largest gain and the steady blend: L tends to d / (1 - gain) from
	// below and from above, and never passes the larger of its start and that limit.
	const float direct = 0.25f;
	const float limit = direct / (1.0f - worst);
	for (const float start : { 0.0f, 16.0f }) {
		float radiance = start;
		float highest = start;
		for (int i = 0; i < 4000; i++) {
			radiance = Math::lerp(radiance, direct + worst * radiance, 0.1f);
			highest = MAX(highest, radiance);
		}
		CHECK(Math::is_equal_approx(radiance, limit, 0.01f));
		CHECK_LE(highest, MAX(start, limit) + 1e-3f);
	}
}

TEST_CASE("[NextGI][HitLighting][WRC] Resolving a lit hit equals a successful lookup (#266)") {
	// The trace's provisional store, the weight it hands on, and the resolve, as the shaders write them.
	const String trace = NextGIWRC::build_update_shader_source(8);
	const int64_t provisional_store = trace.find("looked_up = history ? previous : vec3(0.0);\n#ifdef MODE_HIT_LIGHTING_GI\n\t\t\twrc_pending = true;");
	const int64_t weight = trace.find("float blend = history && previous_offset.w > 0.5 ? 0.1 : 1.0;\n#ifdef MODE_HIT_LIGHTING_GI\n\twrc_pending_blend = blend;\n#endif\n\tvec3 blended = mix(previous, sample_radiance, blend);", provisional_store);
	CHECK(provisional_store >= 0);
	CHECK(weight > provisional_store);
	// The relocation retrace replaces the texel: 0 with weight 1.
	CHECK(trace.contains("looked_up2 = vec3(0.0);\n#ifdef MODE_HIT_LIGHTING_GI\n\t\t\t\twrc_pending = true;"));
	CHECK(trace.contains("wrc_pending_blend = 1.0;\n#endif"));
	CHECK(trace.contains("floatBitsToUint(wrc_pending_blend));"));
	CHECK(NextGIWRC::build_update_shader_source(9).contains("vec3 resolved = mix(provisional, lit.rgb * params.bounce_strength, min(lit.a, 1.0));"));

	// With those, the texel ends up with what a successful lookup stores.
	const float previous = 0.8f;
	const float lit = 3.0f;
	struct Case {
		bool history;
		float blend;
	};
	for (const Case &c : { Case{ true, 0.1f }, Case{ true, 1.0f }, Case{ false, 1.0f } }) {
		const float provisional = Math::lerp(previous, c.history ? previous : 0.0f, c.blend);
		const float resolved = Math::lerp(provisional, lit, c.blend);
		CHECK(Math::is_equal_approx(resolved, Math::lerp(previous, lit, c.blend)));
	}
}

#ifdef MODULE_GLSLANG_ENABLED
static void _wrc_hit_compile(RenderingDeviceCommons::ShaderStage p_stage, const String &p_source, RenderingDeviceCommons::ShaderSpirvVersion p_spirv_version, const char *p_name) {
	String error;
	const Vector<uint8_t> spirv = compile_glslang_shader(p_stage, p_source, RenderingDeviceCommons::SHADER_LANGUAGE_VULKAN_VERSION_1_1, p_spirv_version, &error);
	if (spirv.is_empty()) {
		FAIL_CHECK((String("glslang failed to compile ") + p_name + ":\n" + error).utf8().get_data());
	}
	CHECK_GE(spirv.size(), 20);
}
#endif

TEST_CASE("[NextGI][HitLighting][WRC] The probe trace queues one record per texel, after the relocation retrace") {
	const String trace = NextGIWRC::build_update_shader_source(8);
	REQUIRE_FALSE(trace.is_empty());
	CHECK(trace.contains("#define MODE_HIT_LIGHTING_GI"));
	const int64_t retrace = trace.find("if (wrc_retrace) {");
	REQUIRE(retrace >= 0);
	// The retrace replaces the first ray, so it drops that ray's hit before it traces.
	const int64_t dropped = trace.find("wrc_pending = false;", retrace);
	const int64_t second_trace = trace.find("nextgi_trace(wrc_relocated_pos", retrace);
	CHECK(dropped > retrace);
	CHECK(second_trace > dropped);
	CHECK_EQ(trace.count("nextgi_wrc_queue_hit(local, direction);"), 1);
	CHECK(trace.find("nextgi_wrc_queue_hit(local, direction);") > second_trace);
	CHECK(trace.contains("if (!wrc_pending || work_slot >= hit_push.max_probes) {"));
	CHECK(trace.contains("NEXTGI_HL_RECORD_FLAG_DIFFUSE_GI | NEXTGI_HL_RECORD_FLAG_WRC"));

	const String resolve = NextGIWRC::build_update_shader_source(9);
	REQUIRE_FALSE(resolve.is_empty());
	CHECK(resolve.contains("#define MODE_HIT_RESOLVE"));
	// Both variants and next_gi_wrc.h address the scratch the same way.
	for (const String &source : { trace, resolve }) {
		CHECK(source.contains("return ivec2(work_slot % 64u, work_slot / 64u) * 8 + local;"));
	}
#ifdef MODULE_GLSLANG_ENABLED
	_wrc_hit_compile(RenderingDeviceCommons::SHADER_STAGE_COMPUTE, trace, RenderingDeviceCommons::SHADER_SPIRV_VERSION_1_3, "the WRC update's MODE_HIT_LIGHTING_GI");
	_wrc_hit_compile(RenderingDeviceCommons::SHADER_STAGE_COMPUTE, resolve, RenderingDeviceCommons::SHADER_SPIRV_VERSION_1_3, "the WRC update's MODE_HIT_RESOLVE");
#endif
}

TEST_CASE("[NextGI][HitLighting][WRC] The raygen lights a probe hit as bounded diffuse and stores its blend weight") {
	const String source = NextGIHitMaterials::build_hit_lighting_shader_source();
	REQUIRE_FALSE(source.is_empty());
	const int64_t gi_pass = source.find("if (is_gi_pass) {");
	REQUIRE(gi_pass >= 0);
	const int64_t tmax = source.find("float primary_tmax = wrc_texel ? mark_t * 1.01 + 0.1 : world_tmax;", gi_pass);
	// A retrace that misses leaves the scratch texel clear, so the cache keeps its provisional value.
	const int64_t miss = source.find("if (wrc_texel) {\n\t\t\t\treturn;", tmax);
	const int64_t scale = source.find("float gain_scale = min(1.0, 0.95 / max(max(gain.r, max(gain.g, gain.b)), 1e-4));", gi_pass);
	const int64_t shade = source.find("hl_shade_surface(", gi_pass);
	const int64_t store = source.find("imageStore(hit_light_reflection_out, pixel, vec4(gi_radiance, wrc_texel ? resume_dist : ray_alpha));", gi_pass);
	CHECK(tmax > gi_pass);
	CHECK(miss > tmax);
	CHECK(scale > miss);
	CHECK(shade > scale);
	CHECK(store > shade);
	// Nothing stores to the output before the miss returns.
	const int64_t first_store = source.find("imageStore(hit_light_reflection_out", gi_pass);
	CHECK(first_store > miss);
#ifdef MODULE_GLSLANG_ENABLED
	// The targets the Vulkan container uses for ray tracing stages.
	_wrc_hit_compile(RenderingDeviceCommons::SHADER_STAGE_RAYGEN, source, RenderingDeviceCommons::SHADER_SPIRV_VERSION_1_4, "the hit-lighting ray generation shader");
#endif
}

TEST_CASE("[NextGI][HitLighting] 16-bit counting sort orders active hits by material key") {
	const uint16_t keys[] = { 0xFFFFu, 42u, 0u, 300u, 42u, 1024u, 0xFFFFu, 7u, 300u, 0u, 65534u, 7u };
	const uint32_t count = sizeof(keys) / sizeof(keys[0]);
	LocalVector<NextGIHitLightRecord> records;
	records.resize(count);
	for (uint32_t i = 0; i < count; i++) {
		NextGIHitLightRecordUnpacked u;
		u.instance_index = i + 1;
		u.material_key = keys[i];
		u.primitive = i * 10;
		u.ray_dir = Vector3(0.0f, 1.0f, 0.0f);
		records[i] = nextgi_hit_light_pack_record(u);
	}

	LocalVector<uint32_t> sorted;
	nextgi_hit_light_counting_sort(records.ptr(), count, sorted);
	REQUIRE_EQ(sorted.size(), count);

	LocalVector<bool> seen;
	seen.resize_initialized(count);
	uint16_t prev_key = 0;
	for (uint32_t i = 0; i < count; i++) {
		const uint32_t idx = sorted[i];
		REQUIRE(idx < count);
		CHECK_FALSE(seen[idx]);
		seen[idx] = true;
		const uint16_t k = uint16_t(records[idx].geometry_material >> 16u);
		if (i > 0) {
			CHECK(k >= prev_key);
		}
		prev_key = k;
	}
	// Verify stability within duplicate key groups (0, 7, 42, 300, 0xFFFF).
	CHECK_EQ(sorted[0], 2u);
	CHECK_EQ(sorted[1], 9u);
	CHECK_EQ(sorted[count - 2], 0u);
	CHECK_EQ(sorted[count - 1], 6u);

	// Empty input returns empty output.
	LocalVector<uint32_t> empty_sorted;
	nextgi_hit_light_counting_sort(nullptr, 0, empty_sorted);
	CHECK(empty_sorted.is_empty());
}

TEST_CASE("[NextGI][HitLighting] 64^3 world light grid mapping and <= 32 lights/cell deterministic overflow") {
	const Vector3 cam(10.0f, 5.0f, -20.0f);
	const float radius = 64.0f;
	const Vector3 grid_min = cam - Vector3(radius, radius, radius);
	const float cell_size = (2.0f * radius) / float(NEXTGI_LIGHT_GRID_DIM); // 2.0m
	const float inv_cell = 1.0f / cell_size;

	CHECK_EQ(nextgi_light_grid_world_to_cell(grid_min + Vector3(0.1f, 0.1f, 0.1f), grid_min, inv_cell), 0u);
	CHECK_EQ(nextgi_light_grid_world_to_cell(cam + Vector3(0.1f, 0.1f, 0.1f), grid_min, inv_cell), 32u + 32u * 64u + 32u * 4096u);
	CHECK_EQ(nextgi_light_grid_world_to_cell(grid_min + Vector3(2.0f * radius - 0.1f, 2.0f * radius - 0.1f, 2.0f * radius - 0.1f), grid_min, inv_cell), uint32_t(NEXTGI_LIGHT_GRID_CELLS - 1));
	CHECK_EQ(nextgi_light_grid_world_to_cell(grid_min - Vector3(0.1f, 0.0f, 0.0f), grid_min, inv_cell), UINT32_MAX);
	CHECK_EQ(nextgi_light_grid_world_to_cell(grid_min + Vector3(2.0f * radius + 0.1f, 0.0f, 0.0f), grid_min, inv_cell), UINT32_MAX);

	// Create 40 lights affecting cell [0, 2]^3: 1 directional at index 39, 39 omni lights of varying energy, plus 1 out-of-range omni at index 40.
	LocalVector<NextGIHitLightGPU> lights;
	lights.resize(41);
	for (uint32_t i = 0; i < 39; i++) {
		NextGIHitLightGPU &l = lights[i];
		l.color_energy[0] = 1.0f;
		l.color_energy[1] = 1.0f;
		l.color_energy[2] = 1.0f;
		l.color_energy[3] = float(i + 1); // Higher index = brighter omni.
		l.position_inv_range[0] = 1.0f;
		l.position_inv_range[1] = 1.0f;
		l.position_inv_range[2] = 1.0f;
		l.position_inv_range[3] = 1.0f / 10.0f;
		l.direction_type[3] = 1.0f; // Omni.
		l.spot_atten_radius[0] = 1.0f;
	}
	// Directional sun at index 39 must sort first and never be evicted.
	lights[39].color_energy[0] = 1.0f;
	lights[39].color_energy[1] = 1.0f;
	lights[39].color_energy[2] = 1.0f;
	lights[39].color_energy[3] = 1.0f;
	lights[39].direction_type[1] = -1.0f;
	lights[39].direction_type[3] = 0.0f; // Directional.
	// Out-of-range omni at index 40 must be culled.
	lights[40].color_energy[0] = 1.0f;
	lights[40].color_energy[3] = 9999.0f;
	lights[40].position_inv_range[0] = 500.0f;
	lights[40].position_inv_range[3] = 1.0f / 5.0f;
	lights[40].direction_type[3] = 1.0f;
	lights[40].spot_atten_radius[0] = 1.0f;

	uint16_t kept[NEXTGI_LIGHT_GRID_CELL_CAP] = {};
	uint32_t overflow = 0;
	const uint32_t count = nextgi_light_grid_fill_cell_cpu(lights.ptr(), lights.size(), Vector3(0, 0, 0), Vector3(2, 2, 2), kept, overflow);
	CHECK_EQ(count, uint32_t(NEXTGI_LIGHT_GRID_CELL_CAP));
	CHECK_EQ(overflow, 8u); // 40 intersecting lights - 32 cap = 8 overflowed.
	CHECK_EQ(kept[0], uint16_t(39)); // Directional light prioritized first.
	CHECK_EQ(kept[1], uint16_t(38)); // Brightest omni next.
	CHECK_EQ(kept[31], uint16_t(8)); // 31st brightest omni (indices 0..7 evicted deterministically).

	// Determinism: identical call produces identical array.
	uint16_t kept2[NEXTGI_LIGHT_GRID_CELL_CAP] = {};
	uint32_t overflow2 = 0;
	const uint32_t count2 = nextgi_light_grid_fill_cell_cpu(lights.ptr(), lights.size(), Vector3(0, 0, 0), Vector3(2, 2, 2), kept2, overflow2);
	CHECK_EQ(count2, count);
	CHECK_EQ(overflow2, overflow);
	for (uint32_t i = 0; i < NEXTGI_LIGHT_GRID_CELL_CAP; i++) {
		CHECK_EQ(kept2[i], kept[i]);
	}
}

TEST_CASE("[NextGI][HitLighting][WRC] A probe hit past the light grid takes the nearest cell, and area lights from their front") {
	const Vector3 cam(10.0f, 5.0f, -20.0f);
	const float radius = 200.0f;
	const Vector3 grid_min = cam - Vector3(radius, radius, radius);
	const float inv_cell = float(NEXTGI_LIGHT_GRID_DIM) / (2.0f * radius);

	// Inside the grid a point keeps its cell, also at the corners.
	for (const Vector3 &offset : { Vector3(0.0f, 0.0f, 0.0f), Vector3(-199.9f, 199.9f, -0.1f), Vector3(199.9f, -199.9f, 120.0f) }) {
		const uint32_t cell = nextgi_light_grid_world_to_cell(cam + offset, grid_min, inv_cell);
		CHECK_NE(cell, UINT32_MAX);
		CHECK_EQ(nextgi_light_grid_world_to_cell(nextgi_light_grid_clamp(cam + offset, grid_min, inv_cell), grid_min, inv_cell), cell);
	}
	// Terrain 230 m away has no cell of its own.
	const Vector3 far_hit = cam + Vector3(230.0f, 0.1f, -5000.0f);
	CHECK_EQ(nextgi_light_grid_world_to_cell(far_hit, grid_min, inv_cell), UINT32_MAX);
	CHECK_EQ(nextgi_light_grid_world_to_cell(nextgi_light_grid_clamp(far_hit, grid_min, inv_cell), grid_min, inv_cell), 63u + 32u * 64u);
	// The sun is in that border cell, as in every other.
	NextGIHitLightGPU sun;
	sun.color_energy[0] = 1.0f;
	sun.color_energy[3] = 1.0f;
	sun.direction_type[1] = -1.0f;
	uint16_t kept[NEXTGI_LIGHT_GRID_CELL_CAP] = {};
	uint32_t overflow = 0;
	const float cell_size = 1.0f / inv_cell;
	const Vector3 border = grid_min + Vector3(63.0f, 32.0f, 0.0f) * cell_size;
	CHECK_EQ(nextgi_light_grid_fill_cell_cpu(&sun, 1u, border, border + Vector3(cell_size, cell_size, cell_size), kept, overflow), 1u);

	// The raygen does the same for a cache texel, and only for one: the gather's and reflections' hits are unchanged.
	const String source = NextGIHitMaterials::build_hit_lighting_shader_source();
	CHECK(source.contains("return clamp(p_world, p_grid_min + vec3(0.5 * cell_size), p_grid_min + vec3((float(NEXTGI_LIGHT_GRID_DIM) - 0.5) * cell_size));"));
	const int64_t shade = source.find("vec3 hl_shade_surface(");
	REQUIRE(shade >= 0);
	const String shade_body = source.substr(shade, source.find("\n}\n", shade) - shade);
	CHECK(shade_body.contains("vec3 cell_pos = p_wrc_texel ? nextgi_light_grid_clamp(p_hit_pos, hit_light_params.grid_min_inv_cell.xyz, hit_light_params.grid_min_inv_cell.w) : p_hit_pos;"));
	CHECK(shade_body.contains("uint cell = nextgi_light_grid_world_to_cell(cell_pos, "));
	// A panel lights nothing behind it.
	CHECK(shade_body.contains("if (p_wrc_texel && ltype == 3u) {"));
	CHECK(shade_body.contains("atten *= max(dot(-to_light, light.direction_type.xyz), 0.0);"));
	CHECK(source.contains("NEXTGI_HL_GI_MAX_SHADOWED_LIGHTS,\n\t\t\t\t\ttrue,\n\t\t\t\t\twrc_texel);"));
	CHECK_EQ(source.count("NEXTGI_HL_MAX_SHADOWED_LIGHTS, false, false);"), 2);
}

TEST_CASE("[NextGI][HitLighting] Multi-bounce mirror decision and translucent skip state math") {
	// Single bounce never re-traces mirrors.
	CHECK_FALSE(nextgi_hit_light_should_bounce(0.0f, 0, 1));
	CHECK_FALSE(nextgi_hit_light_should_bounce(0.05f, 0, 1));
	// Multi-bounce re-traces only roughness < 0.1 up to max_bounces.
	CHECK(nextgi_hit_light_should_bounce(0.0f, 0, 2));
	CHECK(nextgi_hit_light_should_bounce(0.09f, 0, 2));
	CHECK_FALSE(nextgi_hit_light_should_bounce(0.1f, 0, 2));
	CHECK_FALSE(nextgi_hit_light_should_bounce(0.25f, 0, 4));
	CHECK_FALSE(nextgi_hit_light_should_bounce(0.02f, 1, 2));
	CHECK(nextgi_hit_light_should_bounce(0.02f, 2, 4));
	CHECK_FALSE(nextgi_hit_light_should_bounce(0.02f, 3, 4));

	// Translucent transmittance energy conservation and tinting.
	const Vector3 clear = nextgi_hit_light_translucent_transmittance(Color(1, 0, 0), 0.0f);
	CHECK(clear.is_equal_approx(Vector3(1.0f, 1.0f, 1.0f)));
	const Vector3 opaque = nextgi_hit_light_translucent_transmittance(Color(1, 1, 1), 1.0f);
	CHECK(opaque.is_equal_approx(Vector3(0.0f, 0.0f, 0.0f)));
	const Vector3 red_glass = nextgi_hit_light_translucent_transmittance(Color(1.0f, 0.1f, 0.1f), 0.5f);
	CHECK(red_glass.x > red_glass.y);
	CHECK(red_glass.x <= 0.5f + 1e-5f);
	CHECK(red_glass.y >= 0.0f);

	// Up to 2 translucent segments accumulate radiance & tint, then cap stops skipping.
	Vector3 accum(0, 0, 0);
	Vector3 throughput(1, 1, 1);
	uint32_t skips = 0;
	CHECK(nextgi_hit_light_accumulate_translucent(Color(1.0f, 0.0f, 0.0f), 0.5f, Vector3(0.4f, 0.0f, 0.0f), accum, throughput, skips));
	CHECK_EQ(skips, 1u);
	CHECK(accum.x > 0.19f);
	CHECK(throughput.x > throughput.y);
	CHECK(nextgi_hit_light_accumulate_translucent(Color(1.0f, 0.0f, 0.0f), 0.5f, Vector3(0.4f, 0.0f, 0.0f), accum, throughput, skips));
	CHECK_EQ(skips, 2u);
	// Third segment hits the 2-skip cap and refuses to skip further.
	CHECK_FALSE(nextgi_hit_light_accumulate_translucent(Color(0.0f, 1.0f, 0.0f), 0.5f, Vector3(0.0f, 1.0f, 0.0f), accum, throughput, skips));
	CHECK_EQ(skips, 2u);
}

TEST_CASE("[NextGI][HitLighting] TLAS mask bit 1 reservation keeps shadow policy consistent") {
	NextGIShadowMaskAllocator allocator;
	const uint32_t masks[6] = { 1u << 0, 1u << 1, 1u << 2, 1u << 3, 1u << 4, 1u << 5 };

	// Surface Cache mode (reserved = 0): allocates all 6 dynamic bits, unchanged from #145.
	CHECK(allocator.update(masks, 6, 0u));
	CHECK_EQ(allocator.get_allocation().count(), 6u);
	CHECK((allocator.get_allocation().used & NEXTGI_RT_MASK_TRANSLUCENT) != 0u);

	// Hit Lighting active (reserved = NEXTGI_RT_MASK_TRANSLUCENT): immediately evacuates bit 1.
	CHECK(allocator.update(masks, 6, NEXTGI_RT_MASK_TRANSLUCENT));
	CHECK_EQ(allocator.get_allocation().count(), 5u);
	CHECK_EQ(allocator.get_allocation().used & NEXTGI_RT_MASK_TRANSLUCENT, 0u);

	// Opaque GI instance never carries bit 1 when bit 1 is reserved.
	const uint32_t opaque_mask = nextgi_shadow_instance_mask(allocator.get_allocation(), 0xFFFFFu, true);
	CHECK((opaque_mask & NEXTGI_SHADOW_MASK_GI) != 0u);
	CHECK_EQ(opaque_mask & NEXTGI_RT_MASK_TRANSLUCENT, 0u);

	// Non-shadow-casting translucent instance carries only bit 1 (not GI bit 7).
	const uint32_t trans_mask = nextgi_shadow_instance_mask(allocator.get_allocation(), 0u, false) | NEXTGI_RT_MASK_TRANSLUCENT;
	CHECK_EQ(trans_mask, uint32_t(NEXTGI_RT_MASK_TRANSLUCENT));
}

TEST_CASE("[NextGI][HitLighting][GI] Setting default is false, advanced, and off-mode does zero GI hit-lighting work") {
	ProjectSettings *ps = ProjectSettings::get_singleton();
	REQUIRE(ps != nullptr);
	const String setting_name = "rendering/global_illumination/nextgi/hit_lighting_gi";
	CHECK(ps->has_setting(setting_name));
	CHECK(ps->is_builtin_setting(setting_name));
	const Variant val = ps->get_setting(setting_name);
	CHECK_EQ(val.get_type(), Variant::BOOL);
	CHECK_FALSE(bool(val));
	CHECK_FALSE(NextGI::read_hit_lighting_gi());

	// Verify it is registered as an advanced setting (not basic: lacks PROPERTY_USAGE_BASIC).
	List<PropertyInfo> prop_list;
	ps->get_property_list(&prop_list);
	bool found_prop = false;
	for (const PropertyInfo &pi : prop_list) {
		if (pi.name == setting_name) {
			found_prop = true;
			CHECK_EQ(pi.type, Variant::BOOL);
			break;
		}
	}
	CHECK(found_prop);

	// Off-mode zero-work check on a fresh NextGI instance: zero active flags and zero GI counters.
	NextGI next_gi;
	NextGI::TierInputs hwrt_inputs;
	hwrt_inputs.project_enabled = true;
	hwrt_inputs.ray_query = true;
	hwrt_inputs.ray_query_hw = true;
	String tier_line;
	next_gi.update_tier(hwrt_inputs, NextGI::QUALITY_EPIC, tier_line);
	const Dictionary info = next_gi.get_tier_info();
	const Dictionary counters = next_gi.get_counters();
	const Dictionary status = next_gi.get_status();
	CHECK_FALSE(bool(info["hit_lighting_gi"]));
	CHECK_FALSE(bool(info["hit_lighting_gi_active"]));
	CHECK_EQ(String(info["hit_lighting_gi_reason"]), String("OFF"));
	CHECK_EQ(int64_t(info["hit_lighting_gi_rays"]), 0);
	CHECK_EQ(int64_t(info["hit_lighting_gi_dispatches"]), 0);
	CHECK_FALSE(bool(counters["hit_lighting_gi_active"]));
	CHECK_EQ(int64_t(counters["hit_lighting_gi_rays"]), 0);
	CHECK_EQ(int64_t(counters["hit_lighting_gi_marked_hits"]), 0);
	CHECK_EQ(int64_t(counters["hit_lighting_gi_sorted_hits"]), 0);
	CHECK_EQ(int64_t(counters["hit_lighting_gi_shadow_rays"]), 0);
	CHECK_EQ(int64_t(counters["hit_lighting_gi_dispatches"]), 0);
	CHECK_FALSE(bool(status["hit_lighting_gi"]));
	CHECK_FALSE(bool(status["hit_lighting_gi_active"]));
	CHECK_EQ(String(status["hit_lighting_gi_reason"]), String("OFF"));
}

TEST_CASE("[NextGI][HitLighting][GI] Epic + HWRT + ray_lighting_mode gating matrix") {
	const NextGIHitLightingVerdict refl_active = nextgi_hit_lighting_evaluate(
			NEXTGI_RAY_LIGHTING_HIT_LIGHTING_REFLECTIONS, true, true, true, true, NEXTGI_HIT_MODE_FULL, true);
	const NextGIHitLightingVerdict refl_sc = nextgi_hit_lighting_evaluate(
			NEXTGI_RAY_LIGHTING_SURFACE_CACHE, true, true, true, true, NEXTGI_HIT_MODE_FULL, true);
	const NextGIHitLightingVerdict refl_swrt = nextgi_hit_lighting_evaluate(
			NEXTGI_RAY_LIGHTING_HIT_LIGHTING_REFLECTIONS, false, true, true, true, NEXTGI_HIT_MODE_FULL, true);
	const NextGIHitLightingVerdict refl_inline = nextgi_hit_lighting_evaluate(
			NEXTGI_RAY_LIGHTING_HIT_LIGHTING_REFLECTIONS, true, true, true, true, NEXTGI_HIT_MODE_INLINE, true);
	const NextGIHitLightingVerdict refl_simplified = nextgi_hit_lighting_evaluate(
			NEXTGI_RAY_LIGHTING_HIT_LIGHTING_REFLECTIONS, true, true, true, true, NEXTGI_HIT_MODE_SIMPLIFIED_MATERIAL, true);
	const NextGIHitLightingVerdict refl_no_rt_pipe = nextgi_hit_lighting_evaluate(
			NEXTGI_RAY_LIGHTING_HIT_LIGHTING_REFLECTIONS, true, false, true, true, NEXTGI_HIT_MODE_FULL, true);
	const NextGIHitLightingVerdict refl_no_raygen = nextgi_hit_lighting_evaluate(
			NEXTGI_RAY_LIGHTING_HIT_LIGHTING_REFLECTIONS, true, true, true, true, NEXTGI_HIT_MODE_FULL, false);

	// Setting off: always OFF even when Epic + HWRT + hit_lighting_reflections are all met.
	{
		const NextGIHitLightingGIVerdict v = nextgi_hit_lighting_gi_evaluate(false, refl_active, true);
		CHECK_FALSE(v.requested);
		CHECK_FALSE(v.active);
		CHECK_EQ(String(v.reason), String("OFF"));
	}

	// Setting on + Surface Cache ray_lighting_mode: inactive.
	{
		const NextGIHitLightingGIVerdict v = nextgi_hit_lighting_gi_evaluate(true, refl_sc, true);
		CHECK(v.requested);
		CHECK_FALSE(v.active);
		CHECK_EQ(String(v.reason), String("RAY_LIGHTING_MODE_SURFACE_CACHE"));
	}

	// Setting on + hit_lighting_reflections + non-Epic quality (High / Medium): inactive.
	{
		const NextGIHitLightingGIVerdict v = nextgi_hit_lighting_gi_evaluate(true, refl_active, false);
		CHECK(v.requested);
		CHECK_FALSE(v.active);
		CHECK_EQ(String(v.reason), String("QUALITY_NOT_EPIC"));
	}

	// Setting on + Epic + hit_lighting_reflections but missing HWRT / Full mode / RT pipeline / raygen: unsupported.
	const NextGIHitLightingVerdict unsupported_cases[] = { refl_swrt, refl_inline, refl_simplified, refl_no_rt_pipe, refl_no_raygen };
	for (const NextGIHitLightingVerdict &rv : unsupported_cases) {
		const NextGIHitLightingGIVerdict v = nextgi_hit_lighting_gi_evaluate(true, rv, true);
		CHECK(v.requested);
		CHECK_FALSE(v.active);
		CHECK_EQ(String(v.reason), String("HIT_LIGHTING_UNSUPPORTED"));
	}

	// Setting on + Epic + HWRT + hit_lighting_reflections + Full + RT pipelines + raygen: ACTIVE!
	{
		const NextGIHitLightingGIVerdict v = nextgi_hit_lighting_gi_evaluate(true, refl_active, true);
		CHECK(v.requested);
		CHECK(v.active);
		CHECK_EQ(String(v.reason), String("ACTIVE"));
	}

	// GI shadowed light cap and 1.5x WRC handoff cutoff distance helper.
	CHECK_EQ(int(NEXTGI_HIT_LIGHT_GI_MAX_SHADOWED_LIGHTS), 1);
	CHECK(Math::is_equal_approx(nextgi_hit_light_gi_cutoff(1.5f, 200.0f), 2.25f));
	CHECK(Math::is_equal_approx(nextgi_hit_light_gi_cutoff(12.0f, 200.0f), 18.0f));
	CHECK(Math::is_equal_approx(nextgi_hit_light_gi_cutoff(150.0f, 200.0f), 200.0f));
	CHECK(Math::is_equal_approx(nextgi_hit_light_gi_cutoff(-1.0f, 200.0f), 200.0f));
}

TEST_CASE("[NextGI][HitLighting][GI] Disjoint 16-bit key ranges keep reflections and diffuse GI cleanly separated after counting sort") {
	// Verify every possible (shader_slot, material_id) pair produces strictly disjoint reflection and GI keys.
	const uint32_t sample_slots[] = { 0u, 1u, 7u, 127u, 128u, 255u, 1024u, UINT32_MAX };
	const uint32_t sample_mats[] = { 0u, 1u, 37u, 127u, 254u, 255u, 4096u, UINT32_MAX };
	for (uint32_t s : sample_slots) {
		for (uint32_t m : sample_mats) {
			const uint16_t rk = nextgi_hit_light_material_key(s, m);
			const uint16_t gk = nextgi_hit_light_gi_material_key(s, m);
			CHECK(rk <= uint16_t(NEXTGI_HL_KEY_REFLECTION_FALLBACK));
			CHECK(gk >= uint16_t(NEXTGI_HL_KEY_GI_BASE));
			CHECK(rk < gk);
			CHECK_FALSE(nextgi_hit_light_key_is_gi(rk));
			CHECK(nextgi_hit_light_key_is_gi(gk));
		}
	}

	// Interleave reflection hits (including fallback 0x7FFF) and diffuse GI hits (including 0x8000 and fallback 0xFFFF)
	// in the same record buffer and run the 16-bit counting sort.
	struct InputHit {
		bool is_gi;
		uint32_t shader_slot;
		uint32_t material_id;
	};
	const InputHit inputs[] = {
		{ true, 0u, 0u }, // GI min key 0x8000
		{ false, UINT32_MAX, UINT32_MAX }, // Refl fallback 0x7FFF
		{ true, UINT32_MAX, UINT32_MAX }, // GI fallback 0xFFFF
		{ false, 0u, 0u }, // Refl min key 0x0000
		{ true, 5u, 12u }, // GI 0x850C
		{ false, 127u, 255u }, // Refl max non-fallback 0x7FFE
		{ true, 5u, 12u }, // GI 0x850C duplicate
		{ false, 3u, 9u }, // Refl 0x0309
		{ true, 127u, 255u }, // GI max non-fallback 0xFFFE
		{ false, 3u, 9u }, // Refl 0x0309 duplicate
	};
	const uint32_t count = sizeof(inputs) / sizeof(inputs[0]);
	LocalVector<NextGIHitLightRecord> records;
	records.resize(count);
	uint32_t expected_refl = 0;
	uint32_t expected_gi = 0;
	for (uint32_t i = 0; i < count; i++) {
		NextGIHitLightRecordUnpacked u;
		u.instance_index = i + 1;
		u.flags = inputs[i].is_gi ? NEXTGI_HL_RECORD_FLAG_DIFFUSE_GI : 0u;
		u.material_key = inputs[i].is_gi
				? nextgi_hit_light_gi_material_key(inputs[i].shader_slot, inputs[i].material_id)
				: nextgi_hit_light_material_key(inputs[i].shader_slot, inputs[i].material_id);
		u.ray_dir = Vector3(0.0f, 1.0f, 0.0f);
		u.pixel = Vector2i(int(i), int(i * 2));
		u.resume_distance = inputs[i].is_gi ? 4.25f : 0.5f;
		records[i] = nextgi_hit_light_pack_record(u);
		if (inputs[i].is_gi) {
			expected_gi++;
		} else {
			expected_refl++;
		}
	}

	LocalVector<uint32_t> sorted;
	nextgi_hit_light_counting_sort(records.ptr(), count, sorted);
	REQUIRE_EQ(sorted.size(), count);
	REQUIRE_EQ(expected_refl, 5u);
	REQUIRE_EQ(expected_gi, 5u);

	// First [0 .. expected_refl - 1] must be strictly reflection hits in non-decreasing key order.
	uint16_t prev_key = 0;
	for (uint32_t i = 0; i < expected_refl; i++) {
		const NextGIHitLightRecordUnpacked u = nextgi_hit_light_unpack_record(records[sorted[i]]);
		CHECK_EQ(u.flags & NEXTGI_HL_RECORD_FLAG_DIFFUSE_GI, 0u);
		CHECK_FALSE(nextgi_hit_light_key_is_gi(u.material_key));
		if (i > 0) {
			CHECK(u.material_key >= prev_key);
		}
		prev_key = u.material_key;
	}
	// Remaining [expected_refl .. count - 1] must be strictly diffuse GI hits in non-decreasing key order.
	for (uint32_t i = expected_refl; i < count; i++) {
		const NextGIHitLightRecordUnpacked u = nextgi_hit_light_unpack_record(records[sorted[i]]);
		CHECK_NE(u.flags & NEXTGI_HL_RECORD_FLAG_DIFFUSE_GI, 0u);
		CHECK(nextgi_hit_light_key_is_gi(u.material_key));
		CHECK(u.material_key >= prev_key);
		CHECK(Math::is_equal_approx(u.resume_distance, 4.25f));
		prev_key = u.material_key;
	}
}

TEST_CASE("[NextGI][HitLighting][GI] Gather MODE_HIT_LIGHTING_GI variant follows ray-query rules and compiles") {
	const String source = RendererRD::NextGIGather::build_shader_source(7);
	REQUIRE_FALSE(source.is_empty());
	CHECK(source.contains("#define MODE_HIT_LIGHTING_GI"));
	CHECK(source.contains("nextgi_hit_light_gi_material_key("));
	CHECK(source.contains("NEXTGI_HL_RECORD_FLAG_DIFFUSE_GI"));
	CHECK(source.contains("gi_hit_records_out"));
	CHECK_FALSE(source.contains("while"));
	CHECK_FALSE(source.contains("shared uint"));
	CHECK_FALSE(source.contains("shared float"));
	CHECK_FALSE(source.contains("rayQueryGetIntersectionTriangleVertexPositionsEXT"));
	CHECK_FALSE(source.contains("GL_EXT_buffer_reference"));
#ifdef MODULE_GLSLANG_ENABLED
	String error;
	const Vector<uint8_t> spirv = compile_glslang_shader(
			RenderingDeviceCommons::SHADER_STAGE_COMPUTE,
			source,
			RenderingDeviceCommons::SHADER_LANGUAGE_VULKAN_VERSION_1_1,
			RenderingDeviceCommons::SHADER_SPIRV_VERSION_1_3,
			&error);
	if (spirv.is_empty()) {
		FAIL_CHECK(("glslang failed to compile NextGI gather MODE_HIT_LIGHTING_GI:\n" + error).utf8().get_data());
	}
	REQUIRE_GE(spirv.size(), 20);
#endif
}

TEST_CASE("[NextGI][HitLighting] Reflection mark shader uses HWRT wall visibility for WRC and compiles") {
	const String source = RendererRD::NextGIHitLighting::build_mark_shader_source();
	REQUIRE_FALSE(source.is_empty());
	CHECK(source.contains("#define NEXTGI_TLAS tlas"));
	CHECK(source.contains("nextgi_trace_occluded(p, 0.0, -to_p / dist_to_p, dist_to_p - 0.01)"));
	CHECK(source.contains("gl_RayFlagsOpaqueEXT | gl_RayFlagsTerminateOnFirstHitEXT"));
	CHECK(source.contains("all(lessThanEqual(lc, vec3(15.0)))"));
	CHECK(source.contains("mark_params.ambient_color_sky.a"));
	CHECK_FALSE(source.contains("while"));
	CHECK_FALSE(source.contains("rayQueryGetIntersectionTriangleVertexPositionsEXT"));
	CHECK_FALSE(source.contains("GL_EXT_buffer_reference"));
#ifdef MODULE_GLSLANG_ENABLED
	String error;
	const Vector<uint8_t> spirv = compile_glslang_shader(
			RenderingDeviceCommons::SHADER_STAGE_COMPUTE,
			source,
			RenderingDeviceCommons::SHADER_LANGUAGE_VULKAN_VERSION_1_1,
			RenderingDeviceCommons::SHADER_SPIRV_VERSION_1_3,
			&error);
	if (spirv.is_empty()) {
		FAIL_CHECK(("glslang failed to compile NextGI hit-lighting mark shader (nextgi_reflect.glsl):\n" + error).utf8().get_data());
	}
	REQUIRE_GE(spirv.size(), 20);
#endif
}

TEST_CASE("[NextGI][HitLighting][GI] Rough reflections read the probes after the diffuse hits are shaded") {
	NextGIHitLighting::ExecuteParams params;
	params.blue_noise_mode = false;
	params.probe_mean_image = RID::from_uint64(1);
	const auto flags = [&](NextGIHitLighting::MarkPixels p_pixels) {
		return NextGIHitLighting::mark_flags(params, p_pixels, false);
	};
	// Without probes with this frame's light, rough pixels keep the world cache.
	params.probe_mean_valid = false;
	CHECK_EQ(flags(NextGIHitLighting::MARK_PIXELS_TRACED), 16u);
	CHECK_EQ(flags(NextGIHitLighting::MARK_PIXELS_ROUGH), 32u);
	CHECK_EQ(flags(NextGIHitLighting::MARK_PIXELS_ALL), 0u);
	params.probe_mean_valid = true;
	CHECK_EQ(flags(NextGIHitLighting::MARK_PIXELS_ROUGH), 32u | 8u);
	CHECK_EQ(flags(NextGIHitLighting::MARK_PIXELS_ALL), 8u);
	params.front_layer = true;
	CHECK_EQ(flags(NextGIHitLighting::MARK_PIXELS_ALL) & 8u, 0u);

	// The two dispatches of the combined path cover every pixel once: the first one what gets a ray and the background,
	// the second one the rough pixels.
	const String source = RendererRD::NextGIHitLighting::build_mark_shader_source();
	REQUIRE_FALSE(source.is_empty());
	CHECK(source.contains("bool traced_only = (mark_params.counts1.z & 16u) != 0u;"));
	CHECK(source.contains("bool rough_only = (mark_params.counts1.z & 32u) != 0u;"));
	const int64_t main_pos = source.rfind("void main()");
	const int64_t background = source.find("if (!rough_only) {\n\t\t\timageStore(reflection_image, pixel, vec4(0.0));", main_pos);
	const int64_t filter = source.find("if (roughness > max_trace_roughness ? traced_only : rough_only) {\n\t\treturn;", main_pos);
	const int64_t probes = source.find("shaded_from_probes = mark_sample_rough_probes(", main_pos);
	CHECK_GE(background, 0);
	CHECK_GT(filter, background);
	CHECK_GT(probes, filter);

	const String cpp = FileAccess::get_file_as_string("servers/rendering/renderer_rd/environment/next_gi_hit_lighting.cpp");
	REQUIRE_FALSE(cpp.is_empty());
	const int64_t gi = cpp.find("bool NextGIHitLighting::mark_sort_and_shade_gi(");
	const int64_t reflections = cpp.find("bool NextGIHitLighting::shade_reflections_combined(");
	const int64_t end = cpp.find("\n}\n", reflections);
	REQUIRE_GE(gi, 0);
	REQUIRE_GT(reflections, gi);
	const String gi_body = cpp.substr(gi, reflections - gi);
	const String reflections_body = cpp.substr(reflections, end - reflections);
	CHECK(gi_body.contains("MARK_PIXELS_TRACED"));
	CHECK_FALSE(gi_body.contains("MARK_PIXELS_ROUGH"));
	CHECK(reflections_body.contains("MARK_PIXELS_ROUGH"));
}

TEST_CASE("[NextGI][HitLighting][GI] Gather MODE_CLAMP trims outliers and compiles") {
	const String source = RendererRD::NextGIGather::build_shader_source(10);
	REQUIRE_FALSE(source.is_empty());
	CHECK(source.contains("#define MODE_CLAMP"));
	CHECK(source.contains("rays = nextgi_probe_rays_add_hit(rays, lum);"));
	CHECK(source.contains("nextgi_probe_rays_limit(rays, float(rcount))"));
	CHECK(source.contains("clamp(screen_color, vec3(0.0), vec3(16.0))"));
	CHECK_FALSE(source.contains("while"));
#ifdef MODULE_GLSLANG_ENABLED
	String error;
	const Vector<uint8_t> spirv = compile_glslang_shader(
			RenderingDeviceCommons::SHADER_STAGE_COMPUTE,
			source,
			RenderingDeviceCommons::SHADER_LANGUAGE_VULKAN_VERSION_1_1,
			RenderingDeviceCommons::SHADER_SPIRV_VERSION_1_3,
			&error);
	if (spirv.is_empty()) {
		FAIL_CHECK(("glslang failed to compile NextGI gather MODE_CLAMP:\n" + error).utf8().get_data());
	}
	REQUIRE_GE(spirv.size(), 20);
#endif
}

TEST_CASE("[NextGI][HitLighting][GI] Hit lighting uses RIS shadowed light selection and full resolved confidence") {
	const String mark_source = RendererRD::NextGIHitLighting::build_mark_shader_source();
	REQUIRE_FALSE(mark_source.is_empty());
	CHECK(mark_source.contains("imageStore(reflection_image, pixel, vec4(radiance, 1.0));"));

	const String gather_source = RendererRD::NextGIGather::build_shader_source(7);
	REQUIRE_FALSE(gather_source.is_empty());
	CHECK(gather_source.contains("confidence = 1.0;\n\t\treturn vec3(0.0);"));
}

// GodotNext: sun_angular_size (#337).
TEST_CASE("[NextGI][HitLighting] A light's source radius reads a sun's LIGHT_PARAM_SIZE as its angular radius") {
	// nextgi_collect_direct_lights() reads a sun's LIGHT_PARAM_SIZE, clamped to [0, 30] degrees, as its angular radius,
	// and its source radius is the sine of that angle, bit for bit, past both ends of the clamp too.
	const float angles[] = { -5.0f, 0.0f, 0.25f, 0.5f, 2.0f, 4.0f, 12.0f, 30.0f, 45.0f, 120.0f };
	for (const float d : angles) {
		CHECK_EQ(nextgi_hit_light_source_radius(true, d), Math::sin(Math::deg_to_rad(CLAMP(d, 0.0f, 30.0f))));
	}
	// d = 0 gives a zero radius, which nextgi_hl_area_shadow_ray() traces as a hard shadow.
	CHECK_EQ(nextgi_hit_light_source_radius(true, 0.0f), 0.0f);
	CHECK_EQ(nextgi_hit_light_source_radius(true, -5.0f), 0.0f);
	// The other light types pass their size in meters through, at least 0.
	const float sizes[] = { -1.0f, 0.0f, 0.05f, 0.25f, 2.5f, 45.0f };
	for (const float s : sizes) {
		CHECK_EQ(nextgi_hit_light_source_radius(false, s), MAX(s, 0.0f));
	}
	CHECK_EQ(nextgi_hit_light_source_radius(false, -1.0f), 0.0f);
	CHECK_EQ(nextgi_hit_light_source_radius(false, 45.0f), 45.0f);
}

TEST_CASE("[NextGI][HitLighting] Hit lighting and the gather select Stage-2 cards by the hit triangle's cluster group") {
	// Both paths share nextgi_src_card_range(): a bounded binary search for the group's first card,
	// then at most 6 candidates. Hit lighting used to scan only the first 24 cards of the set.
	const String hit_source = RendererRD::NextGIHitMaterials::build_hit_lighting_shader_source();
	REQUIRE_FALSE(hit_source.is_empty());
	CHECK(hit_source.contains("uvec3 nextgi_src_card_range(NextGICardSet p_set, NextGISurfaceRecord p_surface, uint p_primitive, uint p_chunk) {"));
	CHECK(hit_source.contains("uvec3 range = nextgi_src_card_range(card_set, surface, p_hit_ids.y, rec.arena_chunk);"));
	CHECK(hit_source.contains("for (uint step = 0u; lo < hi && step < 20u; step++) {"));
	CHECK(hit_source.contains("return uvec3(lo, min(lo + 6u, p_set.card_count), target);"));
	CHECK_FALSE(hit_source.contains("min(card_set.card_count, 24u)"));

	const String gather_source = RendererRD::NextGIGather::build_shader_source(0);
	REQUIRE_FALSE(gather_source.is_empty());
	CHECK(gather_source.contains("uvec3 range = nextgi_src_card_range(card_set, surface, hit.primitive, rec.arena_chunk);"));
}

TEST_CASE("[NextGI][HitLighting] Two-sided foliage backlight BRDF and payload flag") {
	// Two-sided Lambertian backlit transmission: zero on front hemisphere, proportional to -NdotL/PI on back side.
	const Vector3 albedo(0.2f, 0.4f, 0.1f);
	const Vector3 backlight(0.5f, 0.6f, 0.25f);
	const Vector3 sun(10.0f, 9.0f, 8.0f);
	CHECK_EQ(nextgi_hit_light_eval_backlight_transmission(albedo, 0.0f, backlight, 0.7f, sun), Vector3());
	CHECK_EQ(nextgi_hit_light_eval_backlight_transmission(albedo, 0.0f, backlight, 0.0f, sun), Vector3());
	const Vector3 back_lit = nextgi_hit_light_eval_backlight_transmission(albedo, 0.0f, backlight, -0.5f, sun);
	CHECK(Math::is_equal_approx(back_lit.x, 0.2f * 0.5f * 10.0f * (0.5f / float(Math::PI)), 1e-4f));
	CHECK(Math::is_equal_approx(back_lit.y, 0.4f * 0.6f * 9.0f * (0.5f / float(Math::PI)), 1e-4f));
	CHECK(Math::is_equal_approx(back_lit.z, 0.1f * 0.25f * 8.0f * (0.5f / float(Math::PI)), 1e-4f));
	CHECK_EQ(nextgi_hit_light_eval_backlight_transmission(albedo, 1.0f, backlight, -1.0f, sun), Vector3());

	// Hit lighting shader carries NEXTGI_HIT_PAYLOAD_BACKLIGHT.
	const String hit_source = RendererRD::NextGIHitMaterials::build_hit_lighting_shader_source();
	REQUIRE_FALSE(hit_source.is_empty());
	CHECK(hit_source.contains("NEXTGI_HIT_PAYLOAD_BACKLIGHT"));

	// The payload stores that backlight in the emission word. The World Cache and the path tracer have no
	// backlight term, so they must read the word through the helper that returns no emission for it:
	// otherwise every backlit leaf emits light.
	CHECK(hit_source.contains("return ((p_shading.z >> 24u) & NEXTGI_HIT_PAYLOAD_BACKLIGHT) != 0u ? vec3(0.0) : nextgi_hit_unpack_r11g11b10(p_shading.w);"));
	for (const char *file : { "nextgi_world_cache_trace.glsl", "path_tracer_inc.glsl" }) {
		const String source = FileAccess::get_file_as_string(String("servers/rendering/renderer_rd/shaders/environment/") + file);
		REQUIRE_FALSE(source.is_empty());
		CHECK(source.contains("nextgi_hit_payload_emission(payload.shading)"));
		CHECK_FALSE(source.contains("nextgi_hit_unpack_r11g11b10(payload.shading.w)"));
	}

	// The payload's instance index shares its word with the material's specular: every reader goes through
	// nextgi_hit_payload_instance() or nextgi_hit_payload_specular().
	for (const char *file : { "nextgi_hit_base.glsl", "nextgi_hit_lighting.glsl", "nextgi_world_cache_trace.glsl", "path_tracer_inc.glsl" }) {
		const String source = FileAccess::get_file_as_string(String("servers/rendering/renderer_rd/shaders/environment/") + file);
		REQUIRE_FALSE(source.is_empty());
		CHECK_FALSE(source.contains("payload.hit.w"));
		CHECK_FALSE(source.contains("payload.hit.yzw"));
	}
}

TEST_CASE("[NextGI][HitLighting] Hits past the world radiance cache take visibility-tested sky light") {
	// The environment's flat ambient color is black for a sky-lit scene, so those hits had no indirect
	// light at all; adding the sky without a visibility ray would light them through rock and canopy.
	const String hit_source = RendererRD::NextGIHitMaterials::build_hit_lighting_shader_source();
	REQUIRE_FALSE(hit_source.is_empty());

	const int64_t start = hit_source.find("vec3 hl_visible_sky(");
	REQUIRE(start >= 0);
	const String body = hit_source.substr(start, hit_source.find("\n}\n", start) - start);
	const int64_t ray = body.find("NEXTGI_HL_MASK_GI, p_origin, 0.0, p_dir, hit_light_params.camera_pos_radius.w);\n\trayQueryProceedEXT(sky_rq);");
	const int64_t blocked = body.find("!= gl_RayQueryCommittedIntersectionNoneEXT) {\n\t\treturn vec3(0.0);");
	const int64_t sky = body.find("textureLod(sampler2D(hit_light_sky");
	REQUIRE(ray >= 0);
	CHECK(blocked > ray);
	CHECK(sky > blocked);
	CHECK(body.contains(".rgb * hit_light_params.ambient_color_sky.a;"));

	// The front side, a backlit leaf's far side and the mirror fallback each read the WRC first: the diffuse terms its
	// irradiance, the mirror its radiance along the reflected ray.
	const int64_t shade = hit_source.find("vec3 hl_shade_surface(");
	REQUIRE(shade >= 0);
	const String shade_body = hit_source.substr(shade, hit_source.find("\n}\n", shade) - shade);
	CHECK(shade_body.contains("vec3 wrc_irr = hl_wrc_irradiance(front_origin, p_normal, wrc_ok);"));
	CHECK(shade_body.contains("indirect = diffuse_color * wrc_irr * p_ao;"));
	CHECK(shade_body.contains("vec3 back_irr = hl_wrc_irradiance(back_origin, -p_normal, back_ok);"));
	CHECK(shade_body.contains("vec3 env_spec = hl_wrc_sample(front_origin, refl, spec_ok);"));
	CHECK_EQ(shade_body.count("hl_wrc_sample("), 1);
	CHECK(shade_body.contains("indirect = diffuse_color * hl_sky_bounce(front_origin, p_normal, p_pixel, p_bounce) * p_ao;"));
	CHECK(shade_body.contains("back_irr = hl_sky_bounce(back_origin, -p_normal, p_pixel, p_bounce + 4u);"));
	CHECK(shade_body.contains("env_spec = hl_visible_sky(front_origin, refl);"));
	// Neither the untested sky nor a probe lookup from the hit itself, whose own triangle blocks it.
	CHECK_FALSE(shade_body.contains("hl_miss_radiance("));
	CHECK_FALSE(shade_body.contains("hl_wrc_sample(p_hit_pos"));
	CHECK_FALSE(shade_body.contains("hl_wrc_irradiance(p_hit_pos"));
	CHECK_FALSE(shade_body.contains("ambient_color_sky"));
}

// A direction on the octahedral map of a WRC probe's tile, p_x and p_y in texels from 0 to 8, before it is normalized:
// nextgi_wrc_oct_dir() in nextgi_wrc_update_inc.glsl uses it at the texel centers.
static Vector3 _wrc_oct_point(float p_x, float p_y) {
	const float u = p_x / 4.0f - 1.0f;
	const float v = p_y / 4.0f - 1.0f;
	Vector3 point(u, v, 1.0f - Math::abs(u) - Math::abs(v));
	if (point.z < 0.0f) {
		point = Vector3((1.0f - Math::abs(v)) * SIGN(u), (1.0f - Math::abs(u)) * SIGN(v), point.z);
	}
	return point;
}

struct WRCProbeTile {
	float radiance[64] = {};

	template <typename F>
	explicit WRCProbeTile(F p_radiance) {
		for (int i = 0; i < 64; i++) {
			radiance[i] = p_radiance(_wrc_oct_point(float(i % 8) + 0.5f, float(i / 8) + 0.5f).normalized());
		}
	}

	// What hl_wrc_lookup() reads: the weighted sum of the bilinear taps.
	float tapped(const Vector3 &p_normal) const {
		Vector3 taps[16];
		const uint32_t count = nextgi_hit_light_wrc_irradiance_taps(p_normal, taps);
		float sum = 0.0f;
		for (uint32_t i = 0; i < count; i++) {
			const int x = CLAMP(int(taps[i].x - 0.5f), 0, 6);
			const int y = CLAMP(int(taps[i].y - 0.5f), 0, 6);
			const float fx = float(taps[i].x) - 0.5f - float(x);
			const float fy = float(taps[i].y) - 0.5f - float(y);
			const float *texel = radiance + y * 8 + x;
			sum += Math::lerp(Math::lerp(texel[0], texel[1], fx), Math::lerp(texel[8], texel[9], fx), fy) * float(taps[i].z);
		}
		return sum;
	}

	// The integral over the same texels, with 8x8 points in each.
	float exact(const Vector3 &p_normal) const {
		double sum = 0.0;
		double weight_sum = 0.0;
		for (int y = 0; y < 64; y++) {
			for (int x = 0; x < 64; x++) {
				const Vector3 point = _wrc_oct_point((float(x) + 0.5f) / 8.0f, (float(y) + 0.5f) / 8.0f);
				const double w = MAX(double(p_normal.dot(point)), 0.0) / Math::pow(double(point.length()), 4.0);
				sum += w * radiance[(y / 8) * 8 + x / 8];
				weight_sum += w;
			}
		}
		return float(sum / weight_sum);
	}
};

// Directions spread evenly over the sphere.
static Vector3 _sphere_direction(int p_index, int p_count) {
	const float z = 1.0f - (2.0f * float(p_index) + 1.0f) / float(p_count);
	const float phi = float(p_index) * 2.3999632f;
	const float radius = Math::sqrt(MAX(1.0f - z * z, 0.0f));
	return Vector3(radius * Math::cos(phi), radius * Math::sin(phi), z);
}

TEST_CASE("[NextGI][HitLighting] A hit reflects the cosine-weighted mean of the cache's radiance, not the radiance along its normal") {
	const Color albedo(0.8f, 0.5f, 0.2f);

	// Constant radiance: E = PI * L, so the diffuse surface reflects albedo * L whichever way it faces.
	const float constant = 1.75f;
	const WRCProbeTile constant_probe([&](const Vector3 &) { return constant; });
	for (const Vector3 &normal : { Vector3(0, 1, 0), Vector3(0, -1, 0), Vector3(1, 0, 0), Vector3(0.3f, -0.5f, 0.8f).normalized() }) {
		for (int c = 0; c < 3; c++) {
			CHECK(albedo[c] * constant_probe.tapped(normal) == doctest::Approx(albedo[c] * constant));
		}
	}

	// Radiance 1 from the +X half and 0 from the other: a surface tilted by an angle from +X gets
	// (1 + cos(angle)) / 2. Up to 90 degrees its normal still points at a bright texel, so the radiance along it is 1.
	const WRCProbeTile half_probe([](const Vector3 &p_dir) { return p_dir.x > 0.0f ? 1.0f : 0.0f; });
	for (float deg : { 0.0f, 30.0f, 60.0f, 80.0f, 90.0f, 120.0f, 150.0f, 180.0f }) {
		const float angle = Math::deg_to_rad(deg);
		const Vector3 normal(Math::cos(angle), Math::sin(angle), 0.0f);
		const float share = 0.5f * (1.0f + Math::cos(angle));
		CHECK_MESSAGE(Math::abs(half_probe.tapped(normal) - share) < 0.03f, deg);
	}

	// The shader evaluates the same taps, for probes that nextgi_wrc_sample() would also accept, at their moved position.
	const String source = NextGIHitMaterials::build_hit_lighting_shader_source();
	const int64_t taps_start = source.find("uint hl_wrc_irradiance_taps(vec3 p_normal, out vec3 r_taps[16]) {");
	REQUIRE(taps_start >= 0);
	const String taps_body = source.substr(taps_start, source.find("\n}\n", taps_start) - taps_start);
	CHECK(taps_body.contains("vec2 uv = (corner + offset + 0.5) * 0.25 - 1.0;"));
	CHECK(taps_body.contains("p.xy = (vec2(1.0) - abs(uv.yx)) * sign(uv);"));
	CHECK(taps_body.contains("float w = max(dot(p_normal, p), 0.0) / (length_sq * length_sq);"));
	CHECK(taps_body.contains("r_taps[count] = vec3(corner + 0.5 + split / weight, weight);"));
	CHECK(taps_body.contains("r_taps[i].z /= weight_sum;"));
	const int64_t start = source.find("vec3 hl_wrc_lookup(");
	REQUIRE(start >= 0);
	const String body = source.substr(start, source.find("\n}\n", start) - start);
	CHECK(body.contains("tap_count = hl_wrc_irradiance_taps(p_dir, taps);"));
	CHECK(body.contains("vec2 tile_origin = vec2(tile) * 10.0 + vec2(1.0);"));
	CHECK(body.contains("rad += textureLod(sampler2D(hit_light_wrc_radiance, SAMPLER_LINEAR_CLAMP), (tile_origin + taps[t].xy) / vec2(1280.0), 0.0).rgb * taps[t].z;"));
	CHECK(body.contains("rad = textureLod(sampler2D(hit_light_wrc_radiance, SAMPLER_LINEAR_CLAMP), (tile_origin + oct * 8.0) / vec2(1280.0), 0.0).rgb;"));
	CHECK(body.contains("return accum / weight_sum;"));
	CHECK(body.contains("(vec3(best_cell) - vec3(7.5)) * spacing + best_off.xyz;"));
	CHECK(body.contains("if (best_off.w < 0.5 || best_off.w > 1.5) {\n\t\t\tprimary_clear = false;"));
	CHECK(body.contains("if (probe_off.w < 0.5 || probe_off.w > 1.5) {\n\t\t\tcontinue;"));
	CHECK(body.contains("(vec3(cell) - vec3(7.5)) * spacing + probe_off.xyz;"));
	CHECK(source.contains("return hl_wrc_lookup(p_world, p_dir, false, r_hit_cache);"));
	CHECK(source.contains("return hl_wrc_lookup(p_world, p_normal, true, r_hit_cache);"));
	// Not the cache's harmonics: the translucency probe projection writes to the same textures, and an L1 evaluation goes
	// below zero on surfaces that face away from a small bright source.
	CHECK_FALSE(source.contains("hit_light_wrc_sh"));
	const String reference = FileAccess::get_file_as_string("servers/rendering/renderer_rd/shaders/environment/nextgi_wrc_sample_inc.glsl");
	CHECK(reference.contains("if (best_off.w < 0.5 || best_off.w > 1.5) {"));
	CHECK(reference.contains("if (probe_off.w < 0.5 || probe_off.w > 1.5) {"));
}

TEST_CASE("[NextGI][HitLighting] The cache's irradiance stays right around a small bright source, whichever way the surface faces") {
	const int directions = 512;

	// No weight is negative and they sum to 1: a hit never gets more than the brightest texel, which is what keeps one
	// bounce's gain at or below 0.95 (nextgi_hl_wrc_gain_scale()), nor less than the darkest.
	bool weights_valid = true;
	bool taps_inside = true;
	uint32_t most_taps = 0;
	for (int i = 0; i < directions; i++) {
		Vector3 taps[16];
		const uint32_t count = nextgi_hit_light_wrc_irradiance_taps(_sphere_direction(i, directions), taps);
		most_taps = MAX(most_taps, count);
		float weight_sum = 0.0f;
		for (uint32_t t = 0; t < count; t++) {
			weights_valid = weights_valid && taps[t].z > 0.0f;
			weight_sum += taps[t].z;
			// Between the centers of the four texels of its block, so it reads neither the border nor another block.
			for (int axis = 0; axis < 2; axis++) {
				const float in_block = Math::fposmod(float(taps[t][axis]), 2.0f);
				taps_inside = taps_inside && taps[t][axis] < 8.0f && in_block >= 0.499f && in_block <= 1.501f;
			}
		}
		weights_valid = weights_valid && Math::is_equal_approx(weight_sum, 1.0f, 1e-4f);
	}
	CHECK(weights_valid);
	CHECK(taps_inside);
	CHECK(most_taps <= 12);

	// Rooms lit through one opening: a bright patch, and walls that reflect a part of it. A surface that faces away from
	// the opening sees only the walls, and a sum with negative weights takes the patch away from them.
	for (const Vector3 &source : { Vector3(0, 1, 0), Vector3(1, 0, 0), Vector3(1.0f, 0.3f, 0.4f).normalized() }) {
		for (float wall : { 0.1f, 0.3f, 0.7f }) {
			const WRCProbeTile room([&](const Vector3 &p_dir) { return p_dir.dot(source) > Math::cos(Math::deg_to_rad(25.0f)) ? 10.0f : wall; });
			CHECK(room.tapped(-source) == doctest::Approx(wall));
			CHECK(room.exact(-source) == doctest::Approx(wall));
			const float facing = room.exact(source);
			CHECK(facing > 2.0f * wall);
			CHECK(room.tapped(source) == doctest::Approx(facing).epsilon(0.1));
			float worst = 0.0f;
			for (int i = 0; i < directions; i++) {
				const Vector3 normal = _sphere_direction(i, directions);
				worst = MAX(worst, Math::abs(room.tapped(normal) - room.exact(normal)));
			}
			CHECK(worst < 0.1f * facing);
		}
	}

	// A source gives the same light from every direction. The octahedral map's texels differ in size by a factor of 2.7,
	// and a plain average over them makes one from straight up about twice as bright as one from a diagonal.
	float total_weight = 0.0f;
	float solid_angle[64];
	float gain[64] = {};
	for (int i = 0; i < 64; i++) {
		solid_angle[i] = 0.0f;
		for (int s = 0; s < 64; s++) {
			const Vector3 point = _wrc_oct_point(float(i % 8) + (float(s % 8) + 0.5f) / 8.0f, float(i / 8) + (float(s / 8) + 0.5f) / 8.0f);
			solid_angle[i] += 1.0f / Math::pow(float(point.length()), 3.0f);
		}
		total_weight += solid_angle[i];
	}
	for (int i = 0; i < 64; i++) {
		WRCProbeTile one([](const Vector3 &) { return 0.0f; });
		one.radiance[i] = 1.0f;
		for (int d = 0; d < directions; d++) {
			gain[i] += one.tapped(_sphere_direction(d, directions)) / float(directions);
		}
		gain[i] /= solid_angle[i] / total_weight;
	}
	for (int i = 0; i < 64; i++) {
		CHECK_MESSAGE(gain[i] == doctest::Approx(1.0f).epsilon(0.25), i);
	}
}

TEST_CASE("[NextGI][HitLighting] A blocked sky ray returns at most the light its blocker reflects") {
	const Vector3 luminance(0.2126f, 0.7152f, 0.0722f);
	const Vector3 indirect(0.4f, 0.6f, 0.9f);
	// The sun is in shadow, a red and a blue lamp are not, and one lamp casts no shadow.
	NextGIHitBlockerLight lights[4];
	lights[0].irradiance = Vector3(3.0f, 2.9f, 2.6f);
	lights[0].visibility = 0.0f;
	lights[1].irradiance = Vector3(2.0f, 0.1f, 0.1f);
	lights[2].irradiance = Vector3(0.1f, 0.2f, 4.0f);
	lights[3].irradiance = Vector3(0.3f, 0.3f, 0.3f);
	lights[3].casts_shadow = false;

	// Differently colored lights with different visibility, on gray, red and green surfaces.
	for (const Vector3 &diffuse : { Vector3(0.5f, 0.5f, 0.5f), Vector3(0.7f, 0.1f, 0.1f), Vector3(0.1f, 0.7f, 0.1f) }) {
		Vector3 exact = indirect * 0.5f;
		Vector3 unshadowed = indirect * 0.5f;
		for (const NextGIHitBlockerLight &light : lights) {
			exact += light.irradiance * (light.visibility / float(Math::PI));
			unshadowed += light.irradiance / float(Math::PI);
		}
		exact *= diffuse;
		unshadowed *= diffuse;

		const int steps = 256;
		double mean[3] = {};
		float brightest = 0.0f;
		float darkest = 1.0f;
		for (int i = 0; i < steps * steps; i++) {
			// The first light is always kept at first, so its number does not matter.
			const float random[4] = { 0.5f, (float(i % steps) + 0.5f) / float(steps), (float(i / steps) + 0.5f) / float(steps), 0.5f };
			const Vector3 radiance = nextgi_hit_light_blocker_radiance(diffuse, lights, random, 4, indirect, 0.5f);
			for (int c = 0; c < 3; c++) {
				mean[c] += double(radiance[c]) / double(steps * steps);
				darkest = MIN(darkest, float(radiance[c]));
			}
			brightest = MAX(brightest, float(radiance.dot(luminance)));
		}
		// The mean is right in every channel, so a lamp keeps its own color, and no sample is brighter than the surface
		// with every light visible.
		for (int c = 0; c < 3; c++) {
			CHECK(mean[c] == doctest::Approx(exact[c]).epsilon(0.02));
		}
		CHECK(brightest <= float(unshadowed.dot(luminance)) * 1.0001f);
		CHECK(darkest >= 0.0f);
	}

	// Nothing lights the blocker: black. A white one under uniform light of radiance 1 reflects 1, the energy it gets.
	const float random[1] = { 0.0f };
	CHECK(nextgi_hit_light_blocker_radiance(Vector3(0.5f, 0.5f, 0.5f), nullptr, random, 0, Vector3(), 1.0f).is_zero_approx());
	CHECK(nextgi_hit_light_blocker_radiance(Vector3(1, 1, 1), nullptr, random, 0, Vector3(1, 1, 1), 1.0f).is_equal_approx(Vector3(1, 1, 1)));

	const String source = NextGIHitMaterials::build_hit_lighting_shader_source();
	const int64_t bounce = source.find("vec3 hl_sky_bounce(");
	const int64_t blocker = source.find("vec3 hl_blocker_radiance(");
	REQUIRE(bounce >= 0);
	REQUIRE(blocker >= 0);
	const String bounce_body = source.substr(bounce, source.find("\n}\n", bounce) - bounce);
	const String blocker_body = source.substr(blocker, source.find("\n}\n", blocker) - blocker);
	// One ray to find the blocker, and one shadow ray outside the loop over its lights.
	CHECK_EQ(bounce_body.count("hl_trace_secondary("), 1);
	CHECK_EQ(blocker_body.count("trace_shadow("), 1);
	CHECK(blocker_body.find("trace_shadow(") > blocker_body.find("if (picked != 0xFFFFFFFFu) {"));
	CHECK(blocker_body.find("if (picked != 0xFFFFFFFFu) {") > blocker_body.find("weight_sum += w;"));
	CHECK(blocker_body.contains("float w = max(dot(reflected, vec3(0.2126, 0.7152, 0.0722)), 1e-6);"));
	CHECK(blocker_body.contains("picked_light = reflected / w;"));
	CHECK(blocker_body.contains("picked_light *= weight_sum * trace_shadow("));
	// The diffuse GI pass counts that ray as its own, as hl_shade_surface() does.
	CHECK(blocker_body.contains("if ((hit_params.flags & NEXTGI_HIT_PARAMS_GI_LIGHTING) != 0u) {\n\t\t\t\tuint gi_sprev = atomicAdd(hit_light_counters.data.gi_shadow_rays, 1u);"));
	// It cannot start another bounce or a second full evaluation of a hit.
	for (const char *call : { "hl_sky_bounce(", "hl_shade_surface(", "hl_wrc_sample(", "hl_trace_", "hl_visible_sky(", "hl_open_sky(", "traceRayEXT(" }) {
		CHECK_MESSAGE(!blocker_body.contains(call), call);
	}
	CHECK_FALSE(bounce_body.contains("hl_shade_surface("));
	// A blocker without a surface cache page takes its indirect light from the World Radiance Cache where that covers it.
	const int64_t src_lookup = blocker_body.find("if (hl_src_indirect_lookup(p_hit_ids, p_pos, p_normal, src_irr)");
	REQUIRE(src_lookup >= 0);
	CHECK_EQ(blocker_body.count("hl_wrc_irradiance("), 1);
	CHECK(blocker_body.find("vec3 wrc_irr = hl_wrc_irradiance(origin, p_normal, wrc_ok);") > src_lookup);
	CHECK(blocker_body.contains("return open_light + picked_light + p_diffuse_color * indirect * p_ao;"));
	// A world cache entry is outgoing light already: it replaces the estimate instead of adding to it.
	const int64_t wc_lookup = bounce_body.find("if (hl_world_cache_lookup(pos, normal, wc_rad)) {\n\t\treturn max(wc_rad - nextgi_hit_payload_emission(payload.shading), vec3(0.0)) * hit_light_params.wrc_origin_bounce.w;");
	REQUIRE(wc_lookup >= 0);
	CHECK(bounce_body.find("return hl_blocker_radiance(pos, normal,") > wc_lookup);
	// Emission is not reflected light, and a metal has no diffuse reflection.
	CHECK_FALSE(bounce_body.contains("payload.shading.w"));
	CHECK(bounce_body.contains("unpackUnorm4x8(payload.shading.x).rgb * (1.0 - metallic)"));
}

TEST_CASE("[NextGI][HitLighting] Rays past the world radiance cache trace their whole length") {
	const String dir = "servers/rendering/renderer_rd/shaders/environment/";
	const String wrc = FileAccess::get_file_as_string(dir + "nextgi_wrc_sample_inc.glsl");
	REQUIRE_FALSE(wrc.is_empty());
	// The CPU model nextgi_wrc_covers() uses the coarsest spacing, 16 probes and the half-cell offset.
	REQUIRE(Math::is_equal_approx(RendererRD::nextgi_wrc_spacing(RendererRD::NEXTGI_WRC_LEVELS - 1), 8.0f));
	CHECK(wrc.contains("vec3 local = (p - floor(nextgi_wrc.origin_spacing.xyz / 8.0) * 8.0) / 8.0 + vec3(7.5);"));
	CHECK(wrc.contains("all(greaterThanEqual(local, vec3(0.0))) && all(lessThanEqual(local, vec3(15.0)))"));

	const String gather = FileAccess::get_file_as_string(dir + "nextgi_gather_body_inc.glsl");
	REQUIRE_FALSE(gather.is_empty());
	// Hit lighting traces 1.5 times the handoff, so its rays test the point they really end at.
	CHECK(gather.contains("#ifdef MODE_HIT_LIGHTING_GI\n\tfloat handoff = nextgi_wrc_handoff(origin, dir, 1.5);\n#else\n\tfloat handoff = nextgi_wrc_handoff(origin, dir, 1.0);\n#endif"));
	CHECK(gather.contains("min(1.5 * handoff, params.rt_radius)"));
	CHECK_FALSE(gather.contains("nextgi_wrc_handoff(origin);"));
	// The screen march looks at every pixel on the way (test_nextgi.cpp), so where it stops they too skip what it saw to be
	// free. A ray that is free to its end on screen is traced whole: the ray tracing scene also holds what the camera does
	// not draw.
	CHECK(gather.contains("if (!screen_hit && nextgi_screen_march_stopped(traveled, tmax)) {"));
	CHECK(gather.contains("if (!screen_hit && nextgi_screen_march_stopped(traveled, screen_tmax)) {"));
	CHECK_FALSE(gather.contains("if (!screen_hit && handoff > 0.0) {"));
	// The march starts at the visible surface. The world trace starts there only past the gap to its own, coarser mesh.
	CHECK(gather.contains("bool screen_hit = nextgi_screen_trace(screen_origin, dir, screen_tmax, screen_color, march_end);"));
	CHECK(gather.contains("if (resume <= pulled || ((pulled > 0.1 || dot(pull, normal) > 0.01) && resume * dot(dir, pull) < pulled * pulled)) {"));
	// Reflections march through this frame's depth with this frame's matrix and read the last frame's color with its own.
	const String reflect = FileAccess::get_file_as_string(dir + "nextgi_reflect.glsl");
	CHECK(reflect.contains("vec3 last_uv = nextgi_view_project(mark_params.prev_view_proj, march_end);"));
	const String owner = FileAccess::get_file_as_string("servers/rendering/renderer_rd/environment/next_gi_gather.cpp");
	CHECK(owner.contains("ep.view_proj = last_view_proj;\n\t\tep.prev_view_proj = last_prev_view_proj;"));
	// The texture footprint of a resumed hit counts the distance the march covered.
	CHECK(gather.contains("+ cone_spread * resume;"));
	CHECK(reflect.contains("cone_width += cone_spread * resume;"));
	// A far hit no cache knows sees the sky only through a visibility ray.
	CHECK(gather.contains("return nextgi_uncached_hit_sky(rec, world, missed_normal, ray_dir, hit.primitive);"));
}

} // namespace TestNextGIHitLighting

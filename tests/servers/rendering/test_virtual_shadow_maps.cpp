/**************************************************************************/
/*  test_virtual_shadow_maps.cpp                                          */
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

TEST_FORCE_LINK(test_virtual_shadow_maps)

#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/math/math_funcs.h"
#include "core/math/random_pcg.h"
#include "core/object/class_db.h"
#include "main/performance.h"
#include "scene/3d/light_3d.h"
#include "scene/main/viewport.h"
#include "servers/rendering/renderer_rd/forward_clustered/nextgeo_route.h"
#include "servers/rendering/renderer_rd/forward_clustered/nextgeo_vsm.h"
#include "servers/rendering/renderer_rd/forward_clustered/scene_shader_forward_clustered.h"
#include "servers/rendering/renderer_rd/storage_rd/virtual_shadow_map_storage.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_server.h"
#include "servers/rendering/rendering_server_globals.h"
#include "servers/rendering/storage/virtual_shadow_map_storage.h"

#include <cmath>
#include <cstring>

// GodotNext: vsm_page_pool (#220, plan §21.3 contract S2). The Virtual Shadow Map core without a GPU:
// the sizes and budget V6, the entry format, map allocation and its leaks, the clipmap math and
// the CPU model of the page lookup. godotnext/testbed/tests/vsm/page_table.gd compares the GPU
// lookup and scroll pass with the same CPU model.

namespace TestVirtualShadowMaps {

using VSM = RendererVirtualShadowMapStorage;

// Records the GPU hooks and keeps a CPU copy of the page table that they write, as the GPU would.
class TestVSMStorage : public VSM {
public:
	LocalVector<uint32_t> table;
	uint32_t resize_calls = 0;
	uint32_t clear_calls = 0;
	uint64_t cleared_maps = 0;
	uint32_t scroll_calls = 0;
	LocalVector<uint32_t> scrolled_maps;
	LocalVector<uint32_t> invalidated_maps; // GodotNext: vsm_caching (#212).
	uint32_t pool_calls = 0;
	uint32_t last_pool_pages = 0; // The pool the fake holds.
	bool fail_resize = false;
	bool fail_pool = false;

	uint32_t *map_entries(uint32_t p_map) { return table.ptr() + uint64_t(p_map) * ENTRIES_PER_MAP; }

	uint64_t nonzero_entries() const {
		uint64_t count = 0;
		for (uint32_t entry : table) {
			count += entry != 0 ? 1 : 0;
		}
		return count;
	}

protected:
	bool _table_resize(uint32_t p_old_maps, uint32_t p_new_maps) override {
		if (fail_resize) {
			return false;
		}
		CHECK(table.size() == p_old_maps * ENTRIES_PER_MAP);
		CHECK(p_new_maps > p_old_maps);
		CHECK(p_new_maps % TABLE_GROWTH_MAPS == 0);
		const uint32_t old_size = table.size();
		table.resize(p_new_maps * ENTRIES_PER_MAP);
		for (uint32_t i = old_size; i < table.size(); i++) {
			table[i] = 0;
		}
		resize_calls++;
		return true;
	}
	void _table_clear(uint32_t p_first_map, uint32_t p_map_count) override {
		CHECK(uint64_t(p_first_map + p_map_count) * ENTRIES_PER_MAP <= table.size());
		for (uint64_t i = uint64_t(p_first_map) * ENTRIES_PER_MAP; i < uint64_t(p_first_map + p_map_count) * ENTRIES_PER_MAP; i++) {
			table[i] = 0;
		}
		clear_calls++;
		cleared_maps += p_map_count;
	}
	void _table_scroll(uint32_t p_map, const ClipmapScroll &p_scroll) override {
		clipmap_apply_scroll(map_entries(p_map), p_scroll);
		scroll_calls++;
		scrolled_maps.push_back(p_map);
	}
	// GodotNext: vsm_caching (#212). As the GPU's invalidation pass would, on the CPU table.
	void _table_invalidate_map(uint32_t p_map, uint32_t p_dirty_flags, bool p_dynamic_if_used) override {
		invalidate_map_model(table.ptr(), table.size() / ENTRIES_PER_MAP, p_map, p_dirty_flags, nullptr, 0, 0, p_dynamic_if_used);
		invalidated_maps.push_back(p_map);
	}
	bool _pool_resize(uint32_t p_page_count) override {
		pool_calls++;
		if (fail_pool && p_page_count != 0) {
			return false; // As the hook's contract says: the previous pool stays.
		}
		last_pool_pages = p_page_count;
		return true;
	}
};

RID light_rid(uint64_t p_index) {
	return RID::from_uint64(0x1000 + p_index);
}

// Marks every entry of the light's maps allocated, as the allocation pass (#219) would.
void fill_light(TestVSMStorage &r_storage, RID p_light, uint32_t p_page) {
	const VSM::MapRange *range = r_storage.map_get(p_light);
	REQUIRE(range != nullptr);
	for (uint32_t map = range->first; map < range->first + range->count; map++) {
		uint32_t *entries = r_storage.map_entries(map);
		for (uint32_t i = 0; i < VSM::ENTRIES_PER_MAP; i++) {
			entries[i] = VSM::entry_pack(p_page, p_page, VSM::ENTRY_ALLOCATED);
		}
	}
}

// GodotNext: vsm_page_marking (#219, plan §21.3 contract S3). The CPU models of the page marking and
// allocation passes. godotnext/testbed/tests/vsm/page_marking.gd compares the GPU passes with them.

TEST_CASE("[VSM] Marking and allocation constants and their GLSL defines") {
	CHECK(VSM::COARSE_FIRST_MIP == VSM::MIP_COUNT - 2);
	CHECK(VSM::OVERFLOW_MAX_BIAS == 3);
	CHECK(VSM::OVERFLOW_DECAY_FRAMES == 30);
	for (uint32_t quality = 0; quality < VSM::POOL_QUALITY_MAX; quality++) {
		const uint32_t frames = VSM::cache_frames(VSM::PoolQuality(quality));
		CHECK(frames > 0);
		CHECK(frames <= VSM::MAX_CACHE_FRAMES);
		CHECK(VSM::request_capacity(VSM::pool_quality_pages(VSM::PoolQuality(quality))) >= VSM::pool_quality_pages(VSM::PoolQuality(quality)));
	}
	CHECK(VSM::request_capacity(1) == VSM::REQUEST_LIST_MIN);
	// A clipmap level 0 texel is 2^CLIPMAP_TEXEL0_EXPONENT meters.
	CHECK(std::ldexp(1.0f, VSM::CLIPMAP_TEXEL0_EXPONENT) == VSM::CLIPMAP_LEVEL0_EXTENT / float(VSM::VIRTUAL_SIZE));
	const String defines = VSM::get_glsl_defines();
	CHECK(defines.contains("#define VSM_COARSE_FIRST_MIP 5u"));
	CHECK(defines.contains("#define VSM_CLIPMAP_RESIDENT_MIP 4u"));
	CHECK(defines.contains("#define VSM_CLIPMAP_BAND_PAGES 2u"));
	CHECK(defines.contains("#define VSM_CLIPMAP_TEXEL0_EXPONENT (-10)"));
	CHECK(defines.contains("#define VSM_MAP_KIND_NONE 4u"));
	CHECK(defines.contains("#define VSM_STATE_RESIDENT 16u"));
	CHECK(defines.contains("#define VSM_STATE_RESIDENT_OVERFLOW 17u"));
	CHECK(defines.contains("#define VSM_STATE_SINK 18u"));
	CHECK(defines.contains("#define VSM_STATE_TOTAL_OVERFLOW 32u"));
	CHECK(defines.contains("#define VSM_MAP_STATE_BIAS 4u"));
	CHECK(defines.contains("#define VSM_INDIRECT_ALL 6u"));
	CHECK(defines.contains("#define VSM_INDIRECT_REQUESTS 9u"));
	CHECK(VSM::INDIRECT_WORDS == 12u);
	CHECK(defines.contains("#define VSM_STATE_BIAS_FRAME " + itos(VSM::STATE_BIAS_FRAME) + "u"));
	CHECK(defines.contains("#define VSM_STATE_TOTAL_RESIDENT_OVERFLOW " + itos(VSM::STATE_TOTAL_RESIDENT_OVERFLOW) + "u"));
	CHECK(defines.contains("#define VSM_OVERFLOW_BIAS_RAISED 65536u"));
	CHECK(defines.contains("#define VSM_OVERFLOW_BIAS_MARKED_SHIFT 24u"));
	CHECK(VSM::STATE_TOTAL_RESIDENT_OVERFLOW < VSM::STATE_BUCKETS);
	CHECK(defines.contains("#define VSM_ENTRY_DIRTY_MASK " + itos(VSM::ENTRY_DIRTY_MASK) + "u"));
	// Restoring unfinished pages, and the weighted deferral.
	CHECK(defines.contains("#define VSM_STATE_TOTAL_RESTORED " + itos(VSM::STATE_TOTAL_RESTORED) + "u"));
	CHECK(VSM::STATE_TOTAL_RESTORED < VSM::STATE_BUCKETS);
	CHECK(defines.contains("#define VSM_SAVED_PAGES 512u"));
	CHECK(defines.contains("#define VSM_POOL_LAYERS 2u"));
	CHECK(defines.contains("#define VSM_PAGE_NEW 4294967293u"));
	CHECK(defines.contains("#define VSM_DEFER_COST_UNITS 4096u"));
	CHECK(defines.contains("#define VSM_DEFER_COST_BUDGET 3072u"));
	CHECK(defines.contains("#define VSM_DEFER_NEW_PAGE_CLUSTERS 16384u"));
	CHECK(defines.contains("#define VSM_STATE_DEFER_WAITING " + itos(VSM::STATE_DEFER_WAITING) + "u"));
	CHECK(defines.contains("#define VSM_STATE_DEFER_EXEMPT " + itos(VSM::STATE_DEFER_EXEMPT) + "u"));
	CHECK(VSM::STATE_DEFER_EXEMPT < VSM::STATE_VIEW_END);
	CHECK(defines.contains("#define VSM_PAGE_FLAG_LIGHT_CHANGED 2048u"));
	CHECK(defines.contains("#define VSM_PAGE_FLAG_RESTORED_STATIC 4096u"));
	CHECK(defines.contains("#define VSM_PAGE_FLAG_RESTORED_DYNAMIC 8192u"));
	CHECK(defines.contains("#define VSM_PAGE_MISSED_SHIFT 14u"));
	CHECK(defines.contains("#define VSM_PAGE_MISSED_MASK 507904u"));
	CHECK(defines.contains("#define VSM_RECORD_COST_MASK 4194303u"));
	CHECK(defines.contains("#define VSM_RECORD_DYNAMIC_SHOWN 4194304u"));
	CHECK(defines.contains("#define VSM_RECORD_LIGHT_CHANGED 8388608u"));
	CHECK_EQ(VSM::RECORD_COST_MASK + VSM::RECORD_DYNAMIC_SHOWN + VSM::RECORD_LIGHT_CHANGED, ~uint32_t(VSM::ENTRY_FLAGS_MASK)); // Each bit once.
	CHECK(uint64_t(VSM::SAVED_PAGES) * VSM::POOL_PAGE_BYTES == 16u * 1024u * 1024u);
	// MODE_DEFER_APPLY takes every bucket value from DEFER_BUCKET_COUNT up for a page that is not waiting.
	CHECK(VSM::PAGE_NEW >= uint32_t(VSM::DEFER_BUCKET_COUNT));
	CHECK(VSM::PAGE_NEW != VSM::DEFER_SKIPPED);
	CHECK(VSM::PAGE_NEW != VSM::BUCKET_NONE);
}

TEST_CASE("[VSM] Map data: clipmap levels differ by exact powers of two and faces cover their lights") {
	const Basis sun = Basis::from_euler(Vector3(Math::deg_to_rad(-50.0f), Math::deg_to_rad(30.0f), 0.0f));
	const VSM::MapData level0 = VSM::map_data_clipmap(sun, 0, Vector2i(-32, -32), 100.0f);
	CHECK(level0.kind == VSM::MAP_KIND_DIRECTIONAL);
	CHECK(level0.texel_scale == std::ldexp(1.0f, VSM::CLIPMAP_TEXEL0_EXPONENT));
	for (uint32_t level = 1; level < VSM::CLIPMAP_MAX_LEVELS; level++) {
		const VSM::MapData data = VSM::map_data_clipmap(sun, level, Vector2i(), 100.0f);
		CHECK(data.texel_scale == std::ldexp(1.0f, VSM::CLIPMAP_TEXEL0_EXPONENT + int32_t(level)));
		for (int row = 0; row < 2; row++) {
			for (int column = 0; column < 3; column++) {
				CHECK(data.rows[row][column] == std::ldexp(level0.rows[row][column], -int32_t(level)));
			}
		}
	}
	// Row 3 is the camera in the level's window, always in the page after the middle; without a camera, that page's middle.
	CHECK(level0.rows[3][0] == float(VSM::VIRTUAL_SIZE / 2 + VSM::PAGE_SIZE / 2));
	CHECK(level0.rows[3][1] == level0.rows[3][0]);
	for (const Vector2 &center : { Vector2(0.3f, -0.7f), Vector2(-812.34f, 4096.0f), Vector2(7321.9f, -15000.1f) }) {
		for (uint32_t level = 0; level < VSM::CLIPMAP_MAX_LEVELS; level++) {
			const Vector2i origin = VSM::clipmap_level_origin(center, level);
			const VSM::MapData data = VSM::map_data_clipmap(sun, level, origin, 100.0f, &center);
			for (int axis = 0; axis < 2; axis++) {
				const double expected = std::ldexp(double(center[axis]), -VSM::CLIPMAP_TEXEL0_EXPONENT - int32_t(level)) - double(origin[axis]) * VSM::PAGE_SIZE;
				CHECK(std::fabs(double(data.rows[3][axis]) - expected) < 0.001);
				CHECK(data.rows[3][axis] >= float(VSM::VIRTUAL_SIZE / 2));
				CHECK(data.rows[3][axis] <= float(VSM::VIRTUAL_SIZE / 2 + VSM::PAGE_SIZE));
			}
			CHECK(data.rows[3][2] == 0.0f);
			CHECK(data.rows[3][3] == 1.0f);
		}
	}
	// So a level's texel is level 0's divided by 2^level with no rounding, for any point.
	RandomPCG rng(219);
	uint32_t level_texel_mismatches = 0;
	for (uint32_t i = 0; i < 4096; i++) {
		const Vector3 world(rng.randf() * 600.0f - 300.0f, rng.randf() * 60.0f - 5.0f, rng.randf() * 600.0f - 300.0f);
		const Vector2i texel0 = VSM::clipmap_texel0(level0, world);
		const uint32_t level = rng.rand(VSM::CLIPMAP_MAX_LEVELS);
		const VSM::MapData data = VSM::map_data_clipmap(sun, level, Vector2i(), 100.0f);
		level_texel_mismatches += VSM::clipmap_texel0(data, world) != VSM::clipmap_level_texel(texel0, level) ? 1 : 0;
	}
	CHECK(level_texel_mismatches == 0);

	// Omni faces see every direction; area faces every direction in front of the light, none behind.
	const Transform3D light(Basis::from_euler(Vector3(0.3f, -0.7f, 0.2f)), Vector3(3.0f, 2.0f, -1.0f));
	VSM::MapData omni[6];
	VSM::MapData area[5];
	for (uint32_t face = 0; face < 6; face++) {
		omni[face] = VSM::map_data_face(VSM::MAP_KIND_OMNI, face, light, 10.0f, 0.0f);
		CHECK(Math::is_equal_approx(omni[face].texel_scale, 2.0f / float(VSM::VIRTUAL_SIZE)));
	}
	for (uint32_t face = 0; face < 5; face++) {
		area[face] = VSM::map_data_face(VSM::MAP_KIND_AREA, face, light, 10.0f, 0.0f);
	}
	uint32_t omni_missed = 0;
	uint32_t area_missed = 0;
	uint32_t area_behind = 0;
	const Vector3 front = -light.basis.get_column(2).normalized();
	for (uint32_t i = 0; i < 4096; i++) {
		const Vector3 direction = Vector3(rng.randf() * 2.0f - 1.0f, rng.randf() * 2.0f - 1.0f, rng.randf() * 2.0f - 1.0f).normalized();
		const Vector3 point = light.origin + direction * (0.5f + rng.randf() * 9.0f);
		float w = 0.0f;
		uint32_t x = 0;
		uint32_t y = 0;
		bool in_omni = false;
		for (const VSM::MapData &data : omni) {
			in_omni = in_omni || VSM::face_texel(data, point, w, x, y);
		}
		omni_missed += in_omni ? 0 : 1;
		bool in_area = false;
		for (const VSM::MapData &data : area) {
			in_area = in_area || VSM::face_texel(data, point, w, x, y);
		}
		const float facing = direction.dot(front);
		if (facing > 0.01f) {
			area_missed += in_area ? 0 : 1;
		} else if (facing < -0.71f) {
			area_behind += in_area ? 1 : 0; // Only the back face's cone is uncovered.
		}
	}
	CHECK(omni_missed == 0);
	CHECK(area_missed == 0);
	CHECK(area_behind == 0);

	// A spot's map: the axis lands in the map's center, its texel at 1 m is 2 tan(angle) / 4096 m.
	const Transform3D spot(Basis(), Vector3(0.0f, 4.0f, 0.0f));
	const VSM::MapData spot_map = VSM::map_data_face(VSM::MAP_KIND_SPOT, 0, spot, 20.0f, 30.0f);
	float w = 0.0f;
	uint32_t x = 0;
	uint32_t y = 0;
	CHECK(VSM::face_texel(spot_map, Vector3(0.0f, 4.0f, -2.0f), w, x, y));
	CHECK(Math::is_equal_approx(w, 2.0f));
	CHECK(x == VSM::VIRTUAL_SIZE / 2);
	CHECK(y == VSM::VIRTUAL_SIZE / 2);
	CHECK(Math::is_equal_approx(spot_map.texel_scale, float(2.0 * Math::tan(Math::deg_to_rad(30.0))) / float(VSM::VIRTUAL_SIZE)));
	CHECK_FALSE(VSM::face_texel(spot_map, Vector3(0.0f, 4.0f, 2.0f), w, x, y)); // Behind the light.
	CHECK_FALSE(VSM::face_texel(spot_map, Vector3(5.0f, 4.0f, -2.0f), w, x, y)); // Outside the cone's frustum.
}

TEST_CASE("[VSM] The mip a request takes: at most one shadow texel per pixel footprint") {
	// float_exponent() is floor(log2()).
	CHECK(VSM::float_exponent(1.0f) == 0);
	CHECK(VSM::float_exponent(1.99f) == 0);
	CHECK(VSM::float_exponent(2.0f) == 1);
	CHECK(VSM::float_exponent(0.75f) == -1);
	CHECK(VSM::float_exponent(std::ldexp(1.0f, -10)) == -10);
	CHECK(VSM::float_exponent(0.0f) == -127);
	// Faces: the coarsest mip whose texel is not larger than the footprint, clamped to the chain.
	CHECK(VSM::face_mip(1.0f, 0.5f) == 0);
	CHECK(VSM::face_mip(1.0f, 1.0f) == 0);
	CHECK(VSM::face_mip(1.0f, 1.99f) == 0);
	CHECK(VSM::face_mip(1.0f, 2.0f) == 1);
	CHECK(VSM::face_mip(1.0f, 7.9f) == 2);
	CHECK(VSM::face_mip(1.0f, 1.0e6f) == VSM::MIP_COUNT - 1);
	RandomPCG rng(2190);
	uint32_t too_coarse = 0;
	uint32_t too_fine = 0;
	for (uint32_t i = 0; i < 65536; i++) {
		const float texel0 = 1.0e-4f + rng.randf() * 0.01f;
		const float footprint = rng.randf() * 0.5f;
		const uint32_t mip = VSM::face_mip(texel0, footprint);
		const float texel = texel0 * float(1u << mip);
		too_coarse += (mip > 0 && texel > footprint) ? 1 : 0;
		too_fine += (mip + 1 < VSM::MIP_COUNT && texel * 2.0f <= footprint) ? 1 : 0;
	}
	CHECK(too_coarse == 0);
	CHECK(too_fine == 0);
	CHECK(VSM::biased_mip(2, 3) == 5);
	CHECK(VSM::biased_mip(5, 3) == VSM::MIP_COUNT - 1);
	CHECK(VSM::biased_mip(1, -3) == 0);
	// Clipmaps: level + mip is the exponent of the footprint over a level 0 texel.
	CHECK(VSM::clipmap_level_mip(std::ldexp(1.0f, -10), 0) == 0);
	CHECK(VSM::clipmap_level_mip(std::ldexp(1.5f, -10), 0) == 0);
	CHECK(VSM::clipmap_level_mip(std::ldexp(1.0f, -7), 0) == 3);
	CHECK(VSM::clipmap_level_mip(std::ldexp(1.0f, -7), 2) == 5);
	CHECK(VSM::clipmap_level_mip(std::ldexp(1.0f, -12), 0) == -2);
}

TEST_CASE("[VSM] Lights reach points by range, cone and hemisphere") {
	VSM::MarkLight omni;
	omni.kind = VSM::MAP_KIND_OMNI;
	omni.inv_radius = 0.5f;
	CHECK(VSM::light_reaches(omni, Vector3(1.9f, 0.0f, 0.0f)));
	CHECK_FALSE(VSM::light_reaches(omni, Vector3(2.0f, 0.1f, 0.0f)));
	VSM::MarkLight spot = omni;
	spot.kind = VSM::MAP_KIND_SPOT;
	spot.direction = Vector3(0.0f, 0.0f, -1.0f);
	spot.cos_angle = Math::cos(Math::deg_to_rad(30.0f));
	CHECK(VSM::light_reaches(spot, Vector3(0.0f, 0.5f, -1.0f))); // 26.6 degrees off the axis.
	CHECK_FALSE(VSM::light_reaches(spot, Vector3(0.0f, 0.6f, -1.0f))); // 31 degrees.
	CHECK_FALSE(VSM::light_reaches(spot, Vector3(0.0f, 0.0f, 1.0f))); // Behind.
	spot.cos_angle = Math::cos(Math::deg_to_rad(120.0f)); // A cone wider than a hemisphere.
	CHECK(VSM::light_reaches(spot, Vector3(0.0f, 1.0f, 0.3f)));
	CHECK_FALSE(VSM::light_reaches(spot, Vector3(0.0f, 0.1f, 1.0f)));
	VSM::MarkLight area = omni;
	area.kind = VSM::MAP_KIND_AREA;
	area.direction = Vector3(0.0f, -1.0f, 0.0f);
	CHECK(VSM::light_reaches(area, Vector3(1.0f, -0.1f, 0.0f)));
	CHECK_FALSE(VSM::light_reaches(area, Vector3(1.0f, 0.1f, 0.0f)));
}

TEST_CASE("[VSM] Directional and local requests: levels, mips, overflow bias and coarse pages") {
	// One directional light (levels 0 to 6 from map 0), one spot (map 7) and an omni light (8 to 13).
	const uint32_t table_maps = 16;
	LocalVector<VSM::MapData> maps;
	maps.resize(table_maps);
	LocalVector<uint32_t> bias;
	bias.resize(table_maps);
	memset(bias.ptr(), 0, table_maps * sizeof(uint32_t));
	const Basis sun = Basis::from_euler(Vector3(Math::deg_to_rad(-90.0f), 0.0f, 0.0f)); // Straight down.
	const Vector3 camera(0.3f, 2.0f, 0.7f);
	const Vector2 center(sun.get_column(0).normalized().dot(camera), sun.get_column(1).normalized().dot(camera));
	for (uint32_t level = 0; level < 7; level++) {
		maps[level] = VSM::map_data_clipmap(sun, level, VSM::clipmap_level_origin(center, level), 100.0f, &center);
	}
	const uint32_t sun_flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, 7);
	LocalVector<uint64_t> requests;

	// A point under the camera with a footprint of exactly one level 0 texel: level 0, mip 0.
	const Vector3 near_point(0.3f, 0.0f, 0.7f);
	VSM::mark_directional_point(maps.ptr(), table_maps, bias.ptr(), 0, sun_flags, near_point, std::ldexp(1.0f, -10), 0, false, requests);
	REQUIRE(requests.size() == 1);
	CHECK(requests[0] < uint64_t(VSM::ENTRIES_PER_MAP));
	CHECK(requests[0] < VSM::mip_entry_offset(1));
	// Footprint 8 level 0 texels: still level 0, mip 3. With overflow bias 2 on level 0: mip 5.
	requests.clear();
	VSM::mark_directional_point(maps.ptr(), table_maps, bias.ptr(), 0, sun_flags, near_point, std::ldexp(1.0f, -7), 0, false, requests);
	REQUIRE(requests.size() == 1);
	CHECK(requests[0] >= VSM::mip_entry_offset(3));
	CHECK(requests[0] < VSM::mip_entry_offset(4));
	bias[0] = 2;
	requests.clear();
	VSM::mark_directional_point(maps.ptr(), table_maps, bias.ptr(), 0, sun_flags, near_point, std::ldexp(1.0f, -7), 0, false, requests);
	REQUIRE(requests.size() == 1);
	CHECK(requests[0] >= VSM::mip_entry_offset(5));
	CHECK(requests[0] < VSM::mip_entry_offset(6));
	bias[0] = 0;
	// 25 m away: outside levels 0 to 3 (half extents 2 to 16 m), inside level 4 (32 m).
	requests.clear();
	VSM::mark_directional_point(maps.ptr(), table_maps, bias.ptr(), 0, sun_flags, Vector3(25.3f, 0.0f, 0.7f), std::ldexp(1.0f, -10), 0, false, requests);
	REQUIRE(requests.size() == 1);
	CHECK(requests[0] / VSM::ENTRIES_PER_MAP == 4);
	// 30 m away: in the band before level 4's border (29 to 31 m), so levels 4 and 5, each at mip 0.
	requests.clear();
	VSM::mark_directional_point(maps.ptr(), table_maps, bias.ptr(), 0, sun_flags, Vector3(30.3f, 0.0f, 0.7f), std::ldexp(1.0f, -10), 0, false, requests);
	REQUIRE(requests.size() == 2);
	for (uint32_t r = 0; r < 2; r++) {
		CHECK(requests[r] / VSM::ENTRIES_PER_MAP == 4 + r);
		CHECK(requests[r] % VSM::ENTRIES_PER_MAP < VSM::mip_entry_offset(1));
	}
	// 31.5 m away: past the border, though still in level 4's window: level 5 only.
	requests.clear();
	REQUIRE(VSM::clipmap_in_window(Vector2i(maps[4].origin[0], maps[4].origin[1]), VSM::clipmap_level_texel(VSM::clipmap_texel0(maps[0], Vector3(31.8f, 0.0f, 0.7f)), 4), 0));
	VSM::mark_directional_point(maps.ptr(), table_maps, bias.ptr(), 0, sun_flags, Vector3(31.8f, 0.0f, 0.7f), std::ldexp(1.0f, -10), 0, false, requests);
	REQUIRE(requests.size() == 1);
	CHECK(requests[0] / VSM::ENTRIES_PER_MAP == 5);
	// A footprint of two level 4 texels takes mip 1, which has level 5's texels: no border shows, and the window decides.
	requests.clear();
	VSM::mark_directional_point(maps.ptr(), table_maps, bias.ptr(), 0, sun_flags, Vector3(31.8f, 0.0f, 0.7f), std::ldexp(1.0f, -5), 0, false, requests);
	REQUIRE(requests.size() == 1);
	CHECK(requests[0] / VSM::ENTRIES_PER_MAP == 4);
	CHECK(requests[0] % VSM::ENTRIES_PER_MAP >= VSM::mip_entry_offset(1));
	CHECK(requests[0] % VSM::ENTRIES_PER_MAP < VSM::mip_entry_offset(2));
	// Past the last level: no request.
	requests.clear();
	VSM::mark_directional_point(maps.ptr(), table_maps, bias.ptr(), 0, sun_flags, Vector3(500.0f, 0.0f, 0.7f), std::ldexp(1.0f, -10), 0, false, requests);
	CHECK(requests.is_empty());
	// Coarse: each coarse mip from CLIPMAP_RESIDENT_MIP in the finest level whose window holds the
	// point at that mip (plus the coarsest in-window mip < CLIPMAP_RESIDENT_MIP in the last level's
	// far strip). Here the point is in level 0's mip 4 and mip 5 windows; mip 6's single page covers
	// an aligned half of each level that misses this point in every level.
	requests.clear();
	VSM::mark_directional_point(maps.ptr(), table_maps, bias.ptr(), 0, sun_flags, near_point, 1.0f, 0, true, requests);
	REQUIRE(requests.size() == 2);
	for (uint32_t m = 0; m < 2; m++) {
		const uint32_t mip = VSM::CLIPMAP_RESIDENT_MIP + m;
		CHECK((requests[m] & VSM::REQUEST_COARSE) != 0);
		CHECK(uint32_t(requests[m]) / VSM::ENTRIES_PER_MAP == 0);
		CHECK(uint32_t(requests[m]) % VSM::ENTRIES_PER_MAP >= VSM::mip_entry_offset(mip));
		CHECK(uint32_t(requests[m]) % VSM::ENTRIES_PER_MAP < VSM::mip_entry_offset(mip + 1));
	}
	// The same rule, brute force over the levels, for points around the camera.
	RandomPCG rng(21900);
	uint32_t coarse_mismatches = 0;
	for (uint32_t i = 0; i < 1024; i++) {
		const Vector3 point(camera.x + rng.randf() * 260.0f - 130.0f, 0.0f, camera.z + rng.randf() * 260.0f - 130.0f);
		requests.clear();
		VSM::mark_directional_point(maps.ptr(), table_maps, bias.ptr(), 0, sun_flags, point, 1.0f, 0, true, requests);
		const Vector2i texel0 = VSM::clipmap_texel0(maps[0], point);
		uint32_t expected = 0;
		for (uint32_t mip = VSM::CLIPMAP_RESIDENT_MIP; mip < VSM::MIP_COUNT; mip++) {
			for (uint32_t level = 0; level < 7; level++) {
				const Vector2i level_texel = VSM::clipmap_level_texel(texel0, level);
				if (VSM::clipmap_in_window(Vector2i(maps[level].origin[0], maps[level].origin[1]), level_texel, mip)) {
					const Vector2i page = VSM::clipmap_page(level_texel, mip);
					const uint64_t key = uint64_t(VSM::entry_index(level, mip, uint32_t(page.x), uint32_t(page.y))) | VSM::REQUEST_COARSE;
					coarse_mismatches += requests.find(key) < 0 ? 1 : 0;
					expected++;
					break;
				}
			}
		}
		const Vector2i last_origin(maps[6].origin[0], maps[6].origin[1]);
		const Vector2i last_texel = VSM::clipmap_level_texel(texel0, 6);
		if (VSM::clipmap_in_window(last_origin, last_texel, 0) && !VSM::clipmap_in_window(last_origin, last_texel, VSM::CLIPMAP_RESIDENT_MIP)) {
			uint32_t resident = 0;
			while (resident + 1 < VSM::CLIPMAP_RESIDENT_MIP && VSM::clipmap_in_window(last_origin, last_texel, resident + 1)) {
				resident++;
			}
			const Vector2i page = VSM::clipmap_page(last_texel, resident);
			const uint64_t key = uint64_t(VSM::entry_index(6, resident, uint32_t(page.x), uint32_t(page.y))) | VSM::REQUEST_COARSE;
			coarse_mismatches += requests.find(key) < 0 ? 1 : 0;
			expected++;
		}
		coarse_mismatches += requests.size() != expected ? 1 : 0;
	}
	CHECK(coarse_mismatches == 0);

	// The spot looks down from 4 m: the point under it, 4 m away, footprint 1 mm: mip 0, as its texel
	// there is 4 * 2 tan(30) / 4096 = 1.13 mm > 1 mm; footprint 3 mm: mip 1.
	const Transform3D spot_transform(Basis::from_euler(Vector3(Math::deg_to_rad(-90.0f), 0.0f, 0.0f)), Vector3(0.0f, 4.0f, 0.0f));
	maps[7] = VSM::map_data_face(VSM::MAP_KIND_SPOT, 0, spot_transform, 20.0f, 30.0f);
	VSM::MarkLight spot;
	spot.kind = VSM::MAP_KIND_SPOT;
	spot.inv_radius = 1.0f / 20.0f;
	spot.map_base = 7;
	spot.flags = VSM::light_flags(VSM::MAP_KIND_SPOT, 1);
	requests.clear();
	VSM::mark_local_point(maps.ptr(), table_maps, bias.ptr(), spot, Vector3(0.0f, 0.0f, 0.0f), 0.001f, 0, false, false, requests);
	REQUIRE(requests.size() == 1);
	CHECK(requests[0] >= VSM::ENTRIES_PER_MAP * 7);
	CHECK(requests[0] < VSM::ENTRIES_PER_MAP * 7 + VSM::mip_entry_offset(1));
	requests.clear();
	VSM::mark_local_point(maps.ptr(), table_maps, bias.ptr(), spot, Vector3(0.0f, 0.0f, 0.0f), 0.003f, 0, false, false, requests);
	REQUIRE(requests.size() == 1);
	CHECK(requests[0] - VSM::ENTRIES_PER_MAP * 7 >= VSM::mip_entry_offset(1));
	CHECK(requests[0] - VSM::ENTRIES_PER_MAP * 7 < VSM::mip_entry_offset(2));
	// The configured bias and the map's overflow bias add up, clamped to the last mip.
	bias[7] = 3;
	requests.clear();
	VSM::mark_local_point(maps.ptr(), table_maps, bias.ptr(), spot, Vector3(0.0f, 0.0f, 0.0f), 0.003f, 4, false, false, requests);
	REQUIRE(requests.size() == 1);
	CHECK(requests[0] - VSM::ENTRIES_PER_MAP * 7 == VSM::mip_entry_offset(VSM::MIP_COUNT - 1));
	bias[7] = 0;

	// An omni light requests one face for a point inside a face, two on an edge between faces.
	const Transform3D omni_transform(Basis(), Vector3(10.0f, 2.0f, 0.0f));
	for (uint32_t face = 0; face < 6; face++) {
		maps[8 + face] = VSM::map_data_face(VSM::MAP_KIND_OMNI, face, omni_transform, 8.0f, 0.0f);
	}
	VSM::MarkLight omni;
	omni.kind = VSM::MAP_KIND_OMNI;
	omni.map_base = 8;
	omni.flags = VSM::light_flags(VSM::MAP_KIND_OMNI, 6);
	requests.clear();
	VSM::mark_local_point(maps.ptr(), table_maps, bias.ptr(), omni, Vector3(12.0f, 2.3f, 0.1f), 0.01f, 0, false, false, requests);
	CHECK(requests.size() == 1);
	CHECK(requests[0] / VSM::ENTRIES_PER_MAP == 8); // The +X face.
	requests.clear();
	VSM::mark_local_point(maps.ptr(), table_maps, bias.ptr(), omni, Vector3(12.0f, 4.0f, 0.0f), 0.01f, 0, false, false, requests);
	CHECK(requests.size() >= 1); // On the edge of +X and +Y: one face or both, as rounding goes.
	CHECK(requests.size() <= 2);
	// A fog point at the light (inside no face): with p_all_faces, every face's coarse pages (5 each).
	requests.clear();
	VSM::mark_local_point(maps.ptr(), table_maps, bias.ptr(), omni, Vector3(10.0f, 2.0f, 0.0f), 0.0f, 0, true, true, requests);
	CHECK(requests.size() == 6 * 5);
	requests.clear();
	VSM::mark_local_point(maps.ptr(), table_maps, bias.ptr(), omni, Vector3(10.0f, 2.0f, 0.0f), 0.0f, 0, true, false, requests);
	CHECK(requests.is_empty());
	// Boxes: in front of the spot, its coarse pages; a box the near plane cuts, all of them; a box
	// outside its frustum, none.
	// A small box in one quadrant of the spot's map: one page of mip 5, the one page of mip 6.
	requests.clear();
	VSM::mark_local_box(maps.ptr(), table_maps, spot, spot_transform.origin, AABB(Vector3(0.5f, 0.0f, -0.7f), Vector3(0.2f, 0.2f, 0.2f)), requests);
	CHECK(requests.size() == 2);
	// A box under the light that spans the map's center: all four mip 5 pages and mip 6.
	requests.clear();
	VSM::mark_local_box(maps.ptr(), table_maps, spot, spot_transform.origin, AABB(Vector3(-0.5f, 0.0f, -0.5f), Vector3(1.0f, 1.0f, 1.0f)), requests);
	CHECK(requests.size() == 5);
	requests.clear();
	VSM::mark_local_box(maps.ptr(), table_maps, spot, spot_transform.origin, AABB(Vector3(-0.5f, 3.5f, -0.5f), Vector3(1.0f, 1.0f, 1.0f)), requests);
	CHECK(requests.size() == 5);
	requests.clear();
	VSM::mark_local_box(maps.ptr(), table_maps, spot, spot_transform.origin, AABB(Vector3(8.0f, 0.0f, -0.5f), Vector3(1.0f, 1.0f, 1.0f)), requests);
	CHECK(requests.is_empty());
	requests.clear();
	VSM::mark_directional_box(maps.ptr(), table_maps, 0, sun_flags, AABB(Vector3(-0.2f, 0.0f, 0.2f), Vector3(1.0f, 1.0f, 1.0f)), requests);
	CHECK(requests.size() >= 7); // Every level's mip 5 window holds the box, which is next to the camera.
	for (uint64_t request : requests) {
		CHECK((request & VSM::REQUEST_COARSE) != 0);
	}
}

namespace {

// A page table of one map and a pool of p_pages pages in a grid of p_width columns.
struct AllocationFixture {
	LocalVector<uint32_t> table;
	LocalVector<VSM::PageRecord> pages;
	uint32_t width = 4;

	AllocationFixture(uint32_t p_pages, uint32_t p_width) {
		table.resize(VSM::ENTRIES_PER_MAP);
		memset(table.ptr(), 0, table.size() * sizeof(uint32_t));
		pages.resize(p_pages);
		width = p_width;
	}
	VSM::AllocationCounts run(const LocalVector<uint32_t> &p_requests, uint32_t p_frame, uint32_t p_cache_frames) {
		for (uint32_t index : p_requests) {
			table[index] |= VSM::ENTRY_REQUESTED;
		}
		const VSM::AllocationCounts counts = VSM::allocate_model(table.ptr(), table.size(), pages.ptr(), pages.size(), width, p_requests.ptr(), p_requests.size(), p_frame, p_cache_frames);
		for (uint32_t index : p_requests) {
			table[index] = VSM::entry_after_emit(table[index]);
		}
		return counts;
	}
	uint32_t page_of(uint32_t p_index) const {
		const uint32_t entry = table[p_index];
		return (entry & VSM::ENTRY_ALLOCATED) ? VSM::entry_page_y(entry) * width + VSM::entry_page_x(entry) : UINT32_MAX;
	}
	bool consistent() const {
		for (uint32_t p = 0; p < pages.size(); p++) {
			if (pages[p].owner != 0 && page_of(pages[p].owner - 1) != p) {
				return false;
			}
		}
		for (uint32_t i = 0; i < table.size(); i++) {
			const uint32_t p = page_of(i);
			if (p != UINT32_MAX && (p >= pages.size() || pages[p].owner != i + 1)) {
				return false;
			}
		}
		return true;
	}
};

} // namespace

TEST_CASE("[VSM] Allocation keeps cached pages, reuses the least recently used and drops stale pages") {
	AllocationFixture fixture(8, 4);
	const uint32_t cache = 10;
	// Frame 1: four requests get four free pages, all to be rendered.
	LocalVector<uint32_t> first;
	for (uint32_t i = 0; i < 4; i++) {
		first.push_back(i);
	}
	VSM::AllocationCounts counts = fixture.run(first, 1, cache);
	CHECK(counts.new_pages == 4);
	CHECK(counts.dirty == 4);
	CHECK(counts.available == 8);
	CHECK(counts.overflow == 0);
	CHECK(fixture.consistent());
	uint32_t pages_before[4];
	for (uint32_t i = 0; i < 4; i++) {
		pages_before[i] = fixture.page_of(i);
		CHECK(pages_before[i] != UINT32_MAX);
		CHECK((fixture.table[i] & (VSM::ENTRY_REQUESTED | VSM::ENTRY_DIRTY_MASK)) == 0); // Handed to the dirty list.
	}
	// Frame 2: the same requests keep their pages; nothing is re-rendered.
	counts = fixture.run(first, 2, cache);
	CHECK(counts.kept == 4);
	CHECK(counts.new_pages == 0);
	CHECK(counts.dirty == 0);
	for (uint32_t i = 0; i < 4; i++) {
		CHECK(fixture.page_of(i) == pages_before[i]);
	}
	// Frame 3: entries 0 and 1 only. Entries 2 and 3 stay cached.
	LocalVector<uint32_t> two;
	two.push_back(0);
	two.push_back(1);
	counts = fixture.run(two, 3, cache);
	CHECK(counts.kept == 2);
	// Frame 5: six new requests: four free pages, then the two cached pages, both 2 frames old.
	LocalVector<uint32_t> six;
	for (uint32_t i = 10; i < 16; i++) {
		six.push_back(i);
	}
	six.push_back(0);
	six.push_back(1);
	counts = fixture.run(six, 5, cache);
	CHECK(counts.kept == 2);
	CHECK(counts.new_pages == 6);
	CHECK(counts.stolen == 2);
	CHECK(counts.cached == 2);
	CHECK(fixture.page_of(2) == UINT32_MAX);
	CHECK(fixture.page_of(3) == UINT32_MAX);
	CHECK(fixture.consistent());
	// Frame 6: two more requests; the pool is full and every page is in use or 1 frame old: the
	// oldest cached pages go first. Entries 10 to 15 were requested at frame 5, 0 and 1 too.
	LocalVector<uint32_t> late;
	late.push_back(20);
	late.push_back(21);
	late.push_back(0);
	late.push_back(1);
	counts = fixture.run(late, 6, cache);
	CHECK(counts.new_pages == 2);
	CHECK(counts.stolen == 2);
	CHECK(counts.overflow == 0);
	CHECK(fixture.consistent());
	// Frame 30: nothing for 24 frames: every page is past the 10 cached frames and is dropped.
	LocalVector<uint32_t> none;
	counts = fixture.run(none, 30, cache);
	CHECK(counts.evicted == 8);
	CHECK(counts.available == 8);
	for (uint32_t p = 0; p < 8; p++) {
		CHECK(fixture.pages[p].owner == 0);
	}
	CHECK(fixture.consistent());
}

TEST_CASE("[VSM] Allocation: overflow, coarse requests first, scrolled and orphaned pages") {
	AllocationFixture fixture(4, 2);
	const uint32_t cache = 10;
	// Six requests for four pages; two coarse ones among them get pages first.
	LocalVector<uint32_t> requests;
	for (uint32_t i = 0; i < 6; i++) {
		requests.push_back(i);
	}
	fixture.table[4] |= VSM::ENTRY_COARSE;
	fixture.table[5] |= VSM::ENTRY_COARSE;
	VSM::AllocationCounts counts = fixture.run(requests, 1, cache);
	CHECK(counts.new_pages == 4);
	CHECK(counts.overflow == 2);
	CHECK(counts.coarse == 2);
	CHECK(fixture.page_of(4) != UINT32_MAX);
	CHECK(fixture.page_of(5) != UINT32_MAX);
	uint32_t flagged = 0;
	for (uint32_t i = 0; i < 6; i++) {
		if (fixture.page_of(i) == UINT32_MAX) {
			flagged += (fixture.table[i] & VSM::ENTRY_OVERFLOW) ? 1 : 0;
		} else {
			CHECK((fixture.table[i] & VSM::ENTRY_OVERFLOW) == 0);
		}
	}
	CHECK(flagged == 2);
	CHECK(fixture.consistent());

	// A scrolled entry that is requested keeps its page and is re-rendered there.
	const uint32_t scrolled = 4;
	const uint32_t scrolled_page = fixture.page_of(scrolled);
	fixture.table[scrolled] |= VSM::ENTRY_SCROLLED;
	LocalVector<uint32_t> again;
	again.push_back(scrolled);
	counts = fixture.run(again, 2, cache);
	CHECK(counts.kept == 1);
	CHECK(counts.dirty == 1);
	CHECK(fixture.page_of(scrolled) == scrolled_page);
	CHECK((fixture.table[scrolled] & VSM::ENTRY_SCROLLED) == 0);
	// A scrolled entry nobody requests is dropped: its page holds the wrong ground.
	const uint32_t other = 5;
	fixture.table[other] |= VSM::ENTRY_SCROLLED;
	LocalVector<uint32_t> none;
	counts = fixture.run(none, 3, cache);
	CHECK(counts.evicted == 1);
	CHECK(fixture.page_of(other) == UINT32_MAX);
	// A cleared entry (a freed light) leaves its page orphaned: free again.
	uint32_t cleared = 0;
	for (uint32_t i = 0; i < 6; i++) {
		if (fixture.page_of(i) != UINT32_MAX && i != scrolled) {
			cleared = i;
			break;
		}
	}
	fixture.table[cleared] = 0;
	counts = fixture.run(none, 4, cache);
	CHECK(counts.orphaned == 1);
	CHECK(fixture.consistent());

	// GodotNext: vsm_partial_pages (#336). A partly rendered entry (a cull overflow marked it) that is requested keeps
	// its page, is drawn again in full and loses both bits of the marker; one nobody requests is evicted like a
	// scrolled entry. The allocation clears the marker today, but the marker's writers do not rely on it.
	uint32_t partial_kept = UINT32_MAX;
	uint32_t partial_evicted = UINT32_MAX;
	for (uint32_t i = 0; i < 6; i++) {
		if (fixture.page_of(i) == UINT32_MAX) {
			continue;
		}
		if (partial_kept == UINT32_MAX) {
			partial_kept = i;
		} else if (partial_evicted == UINT32_MAX) {
			partial_evicted = i;
		}
	}
	REQUIRE(partial_kept != UINT32_MAX);
	REQUIRE(partial_evicted != UINT32_MAX);
	const uint32_t kept_page = fixture.page_of(partial_kept);
	CHECK(VSM::entry_mark_partial(fixture.table[partial_kept]));
	CHECK(VSM::entry_mark_partial(fixture.table[partial_evicted]));
	CHECK(VSM::entry_is_partial(fixture.table[partial_kept]));
	CHECK(VSM::entry_is_partial(fixture.table[partial_evicted]));
	LocalVector<uint32_t> redraw;
	redraw.push_back(partial_kept);
	counts = fixture.run(redraw, 5, cache);
	CHECK(counts.kept == 1);
	CHECK(counts.dirty == 1);
	CHECK(counts.evicted == 1);
	CHECK(fixture.page_of(partial_kept) == kept_page);
	CHECK((fixture.table[partial_kept] & VSM::ENTRY_PARTIAL_FLAGS) == 0);
	CHECK(fixture.page_of(partial_evicted) == UINT32_MAX);
	CHECK(fixture.table[partial_evicted] == 0);
	CHECK(fixture.consistent());
}

TEST_CASE("[VSM] Allocation reuses free pages first, then cached pages oldest first") {
	AllocationFixture fixture(6, 3);
	const uint32_t cache = 20;
	// Frames 1 to 5: entry i is last requested at frame i + 1 (entries 4 and 5 at frame 5).
	for (uint32_t frame = 1; frame <= 5; frame++) {
		LocalVector<uint32_t> requests;
		for (uint32_t i = frame - 1; i < 6; i++) {
			requests.push_back(i);
		}
		fixture.run(requests, frame, cache);
	}
	CHECK(fixture.consistent());
	uint32_t pages[6];
	for (uint32_t i = 0; i < 6; i++) {
		pages[i] = fixture.page_of(i);
		REQUIRE(pages[i] != UINT32_MAX);
	}
	// The update step at frame 6: every page is cached, in bucket cache_frames - age.
	for (uint32_t i = 0; i < 6; i++) {
		uint32_t bucket = 0;
		const VSM::PageUpdate update = VSM::page_update(fixture.pages[pages[i]], pages[i], fixture.width, fixture.table.ptr(), fixture.table.size(), 6, cache, bucket);
		CHECK(update == VSM::PAGE_UPDATE_CACHED);
		CHECK(bucket == cache - (6 - MIN(i + 1, 5u)));
	}
	// Frame 6: two new requests and no free page: the two least recently used entries (ages 5 and 4)
	// lose their pages; the more recent ones keep theirs.
	LocalVector<uint32_t> two_new;
	two_new.push_back(10);
	two_new.push_back(11);
	VSM::AllocationCounts counts = fixture.run(two_new, 6, cache);
	CHECK(counts.available == 6);
	CHECK(counts.new_pages == 2);
	CHECK(counts.stolen == 2);
	CHECK(fixture.page_of(0) == UINT32_MAX);
	CHECK(fixture.page_of(1) == UINT32_MAX);
	for (uint32_t i = 2; i < 6; i++) {
		CHECK(fixture.page_of(i) == pages[i]);
	}
	CHECK(((fixture.page_of(10) == pages[0] && fixture.page_of(11) == pages[1]) || (fixture.page_of(10) == pages[1] && fixture.page_of(11) == pages[0])));
	CHECK(fixture.consistent());
	// Frame 7: entry 3's light is gone (its entry cleared): its page is free and goes before the
	// oldest cached page (entry 2's, 4 frames old).
	fixture.table[3] = 0;
	LocalVector<uint32_t> one_new;
	one_new.push_back(12);
	counts = fixture.run(one_new, 7, cache);
	CHECK(counts.orphaned == 1);
	CHECK(counts.stolen == 0);
	CHECK(fixture.page_of(12) == pages[3]);
	CHECK(fixture.page_of(2) == pages[2]);
	CHECK(fixture.consistent());
	// A page requested in this frame is never reused, and a free page is in bucket 0.
	uint32_t bucket = 0;
	CHECK(VSM::page_update(fixture.pages[pages[3]], pages[3], fixture.width, fixture.table.ptr(), fixture.table.size(), 7, cache, bucket) == VSM::PAGE_UPDATE_CACHED);
	CHECK(bucket == VSM::BUCKET_NONE);
	VSM::PageRecord free_page;
	CHECK(VSM::page_update(free_page, 0, fixture.width, fixture.table.ptr(), fixture.table.size(), 7, cache, bucket) == VSM::PAGE_UPDATE_FREE);
	CHECK(bucket == 0);
}

TEST_CASE("[VSM] Fog cells: a light reaches the cells around a vertex within its range plus one cell") {
	VSM::MarkLight omni;
	omni.kind = VSM::MAP_KIND_OMNI;
	omni.inv_radius = 1.0f / 1.5f;
	// A light of 1.5 m range at the center of a cell whose diagonal is 3.2 m: every vertex of the cell
	// is 1.6 m away, out of its range, but the fog shades the cell's center.
	const Vector3 rel(0.92376f, 0.92376f, 0.92376f);
	CHECK_FALSE(VSM::light_reaches(omni, rel));
	bool all_faces = false;
	CHECK(VSM::light_reaches_cell(omni, rel, 3.2f, all_faces));
	CHECK(all_faces);
	// 2 m away with 1 m cells: within range plus one cell, not within one cell.
	CHECK(VSM::light_reaches_cell(omni, Vector3(2.0f, 0.0f, 0.0f), 1.0f, all_faces));
	CHECK_FALSE(all_faces);
	CHECK_FALSE(VSM::light_reaches_cell(omni, Vector3(2.6f, 0.0f, 0.0f), 1.0f, all_faces));
	// A spot: a vertex just outside the cone still reaches the cells around it, which the cone may cross.
	VSM::MarkLight spot;
	spot.kind = VSM::MAP_KIND_SPOT;
	spot.inv_radius = 1.0f / 20.0f;
	spot.direction = Vector3(0.0f, 0.0f, -1.0f);
	spot.cos_angle = Math::cos(Math::deg_to_rad(30.0f));
	CHECK_FALSE(VSM::light_reaches(spot, Vector3(0.0f, 0.6f, -1.0f)));
	CHECK(VSM::light_reaches_cell(spot, Vector3(0.0f, 0.6f, -1.0f), 0.5f, all_faces));
	CHECK_FALSE(all_faces);
}

TEST_CASE("[VSM] Overflow bias: the largest requesters take up to three mips and give one back per 30 frames") {
	uint32_t state = 0;
	// Overflow with this map among the largest requesters (at least half the largest count), one view
	// per frame.
	for (uint32_t frame = 0; frame < 5; frame++) {
		state = VSM::overflow_bias_update(state, 50, 100, 7, true);
	}
	CHECK(VSM::overflow_bias(state) == VSM::OVERFLOW_MAX_BIAS);
	// A map below half the largest count keeps its bias.
	CHECK(VSM::overflow_bias(VSM::overflow_bias_update(0, 49, 100, 7, true)) == 0);
	CHECK(VSM::overflow_bias(VSM::overflow_bias_update(0, 0, 0, 7, true)) == 0);
	// Without overflow: one mip back after 30 frames, then 30 more for the next.
	for (uint32_t frame = 0; frame < 29; frame++) {
		state = VSM::overflow_bias_update(state, 50, 100, 0, true);
	}
	CHECK(VSM::overflow_bias(state) == 3);
	state = VSM::overflow_bias_update(state, 50, 100, 0, true);
	CHECK(VSM::overflow_bias(state) == 2);
	// Pressure again restarts the wait.
	for (uint32_t frame = 0; frame < 20; frame++) {
		state = VSM::overflow_bias_update(state, 50, 100, 0, true);
	}
	state = VSM::overflow_bias_update(state, 10, 100, 3, true);
	CHECK(VSM::overflow_bias(state) == 2);
	for (uint32_t frame = 0; frame < 29; frame++) {
		state = VSM::overflow_bias_update(state, 50, 100, 0, true);
	}
	CHECK(VSM::overflow_bias(state) == 2);
	for (uint32_t frame = 0; frame < 61; frame++) {
		state = VSM::overflow_bias_update(state, 50, 100, 0, true);
	}
	CHECK(VSM::overflow_bias(state) == 0);
	CHECK(state == 0);
}

TEST_CASE("[VSM] Overflow bias counts frames, not views") {
	// Two views per frame (two viewports), both overflowing: one mip per frame, not two.
	uint32_t state = 0;
	for (uint32_t frame = 0; frame < 2; frame++) {
		state = VSM::overflow_bias_update(state, 50, 100, 7, true);
		state = VSM::overflow_bias_update(state, 50, 100, 7, false);
	}
	CHECK(VSM::overflow_bias(state) == 2);
	// A second view that overflows after a first view that did not: the frame still raises once.
	state = VSM::overflow_bias_update(state, 50, 100, 0, true);
	state = VSM::overflow_bias_update(state, 50, 100, 7, false);
	CHECK(VSM::overflow_bias(state) == 3);
	// The bias goes back after 30 frames without overflow, whatever the number of views in each.
	uint32_t frames = 0;
	while (VSM::overflow_bias(state) == 3 && frames < 100) {
		for (uint32_t view = 0; view < 3; view++) {
			state = VSM::overflow_bias_update(state, 50, 100, 0, view == 0);
		}
		frames++;
	}
	CHECK(frames == VSM::OVERFLOW_DECAY_FRAMES);
	// An overflow in a later view of a frame restarts the wait that the frame's first view counted:
	// 28 frames, then a frame whose first view counts the 29th and whose second view overflows.
	for (uint32_t frame = 0; frame < 28; frame++) {
		state = VSM::overflow_bias_update(state, 50, 100, 0, true);
	}
	state = VSM::overflow_bias_update(state, 10, 100, 0, true);
	CHECK(((state >> 8) & 0xFFu) == 29);
	state = VSM::overflow_bias_update(state, 10, 100, 5, false); // Not a top requester: no rise.
	CHECK(VSM::overflow_bias(state) == 2);
	CHECK(((state >> 8) & 0xFFu) == 0);
	state = VSM::overflow_bias_update(state, 50, 100, 0, true);
	CHECK(VSM::overflow_bias(state) == 2); // One frame into a new wait of 30.
	CHECK(((state >> 8) & 0xFFu) == 1);
}

TEST_CASE("[VSM] Always-resident coarse pages: root page per face and mips 4 to 6 per clipmap level") {
	const uint32_t table_maps = 20;
	LocalVector<VSM::MapData> maps;
	maps.resize(table_maps);
	const Basis sun;
	for (uint32_t level = 0; level < 7; level++) {
		maps[level] = VSM::map_data_clipmap(sun, level, Vector2i(-32, -32), 100.0f);
	}
	const Transform3D xform(Basis(), Vector3(1.0f, 2.0f, 3.0f));
	maps[7] = VSM::map_data_face(VSM::MAP_KIND_SPOT, 0, xform, 10.0f, 30.0f);
	for (uint32_t face = 0; face < 6; face++) {
		maps[8 + face] = VSM::map_data_face(VSM::MAP_KIND_OMNI, face, xform, 10.0f, 0.0f);
	}
	for (uint32_t face = 0; face < 5; face++) {
		maps[14 + face] = VSM::map_data_face(VSM::MAP_KIND_AREA, face, xform, 10.0f, 0.0f);
	}
	// maps[19] stays MAP_KIND_MAX (unowned).

	LocalVector<uint64_t> requests;
	VSM::mark_resident(maps.ptr(), table_maps, 0, VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, 7), requests);
	// 16 + 4 + 1 = 21 coarse entries per clipmap level.
	CHECK(requests.size() == 7 * 21);
	for (uint64_t r : requests) {
		CHECK((r & VSM::REQUEST_COARSE) != 0);
		const uint32_t local = uint32_t(r) % VSM::ENTRIES_PER_MAP;
		CHECK(local >= VSM::mip_entry_offset(VSM::CLIPMAP_RESIDENT_MIP));
	}

	requests.clear();
	VSM::mark_resident(maps.ptr(), table_maps, 7, VSM::light_flags(VSM::MAP_KIND_SPOT, 1), requests);
	REQUIRE(requests.size() == 1);
	CHECK(requests[0] == (uint64_t(VSM::entry_index(7, VSM::MIP_COUNT - 1, 0, 0)) | VSM::REQUEST_COARSE));

	requests.clear();
	VSM::mark_resident(maps.ptr(), table_maps, 8, VSM::light_flags(VSM::MAP_KIND_OMNI, 6), requests);
	REQUIRE(requests.size() == 6);
	for (uint32_t face = 0; face < 6; face++) {
		CHECK(requests[face] == (uint64_t(VSM::entry_index(8 + face, VSM::MIP_COUNT - 1, 0, 0)) | VSM::REQUEST_COARSE));
	}

	requests.clear();
	VSM::mark_resident(maps.ptr(), table_maps, 14, VSM::light_flags(VSM::MAP_KIND_AREA, 5), requests);
	REQUIRE(requests.size() == 5);

	// MAP_NONE, past table_maps, or an unowned map marks nothing.
	requests.clear();
	VSM::mark_resident(maps.ptr(), table_maps, VSM::MAP_NONE, VSM::light_flags(VSM::MAP_KIND_OMNI, 6), requests);
	VSM::mark_resident(maps.ptr(), table_maps, 19, VSM::light_flags(VSM::MAP_KIND_SPOT, 1), requests);
	VSM::mark_resident(maps.ptr(), table_maps, 20, VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, 4), requests);
	CHECK(requests.is_empty());
}

TEST_CASE("[VSM] Allocation serves resident pages first, then other coarse requests, and never evicts active resident pages") {
	AllocationFixture fixture(4, 2);
	const uint32_t cache = 8;
	// List: 2 resident requests [0..2), 3 other coarse requests (indices 10, 11, 12), 3 fine requests (20, 21, 22).
	// Even if fine requests appear earlier than phase-1 coarse requests after the resident prefix,
	// phase 0 gets 2 pages, phase 1 gets the remaining 2 pages, and phase 2 gets none.
	LocalVector<uint32_t> requests;
	const uint32_t res0 = VSM::entry_index(0, VSM::MIP_COUNT - 1, 0, 0);
	const uint32_t res1 = VSM::entry_index(0, VSM::MIP_COUNT - 2, 0, 0);
	requests.push_back(res0);
	requests.push_back(res1);
	requests.push_back(20);
	requests.push_back(21);
	requests.push_back(10);
	requests.push_back(11);
	requests.push_back(12);
	requests.push_back(22);
	for (uint32_t r : requests) {
		fixture.table[r] |= VSM::ENTRY_REQUESTED;
	}
	fixture.table[res0] |= VSM::ENTRY_COARSE;
	fixture.table[res1] |= VSM::ENTRY_COARSE;
	fixture.table[10] |= VSM::ENTRY_COARSE;
	fixture.table[11] |= VSM::ENTRY_COARSE;
	fixture.table[12] |= VSM::ENTRY_COARSE;
	VSM::AllocationCounts counts = VSM::allocate_model(fixture.table.ptr(), fixture.table.size(), fixture.pages.ptr(), fixture.pages.size(), fixture.width, requests.ptr(), requests.size(), 1, cache, 2);
	for (uint32_t r : requests) {
		fixture.table[r] = VSM::entry_after_emit(fixture.table[r]);
	}
	CHECK(counts.new_pages == 4);
	CHECK(counts.overflow == 4);
	CHECK(counts.resident_overflow == 0);
	CHECK(fixture.page_of(res0) != UINT32_MAX);
	CHECK(fixture.page_of(res1) != UINT32_MAX);
	CHECK(fixture.page_of(10) != UINT32_MAX);
	CHECK(fixture.page_of(11) != UINT32_MAX);
	CHECK(fixture.page_of(12) == UINT32_MAX);
	CHECK(fixture.page_of(20) == UINT32_MAX);
	CHECK(fixture.consistent());

	// Next frame with 6 new fine requests overflowing the 4-page pool: the two active resident pages
	// keep their physical pages and are never stolen or evicted; the two unrequested cached pages are stolen.
	const uint32_t p0 = fixture.page_of(res0);
	const uint32_t p1 = fixture.page_of(res1);
	LocalVector<uint32_t> frame2;
	frame2.push_back(res0);
	frame2.push_back(res1);
	for (uint32_t i = 30; i < 36; i++) {
		frame2.push_back(i);
	}
	for (uint32_t r : frame2) {
		fixture.table[r] |= VSM::ENTRY_REQUESTED;
	}
	fixture.table[res0] |= VSM::ENTRY_COARSE;
	fixture.table[res1] |= VSM::ENTRY_COARSE;
	counts = VSM::allocate_model(fixture.table.ptr(), fixture.table.size(), fixture.pages.ptr(), fixture.pages.size(), fixture.width, frame2.ptr(), frame2.size(), 2, cache, 2);
	for (uint32_t r : frame2) {
		fixture.table[r] = VSM::entry_after_emit(fixture.table[r]);
	}
	CHECK(counts.kept == 2);
	CHECK(counts.stolen == 2);
	CHECK(counts.overflow == 4);
	CHECK(counts.resident_overflow == 0);
	CHECK(fixture.page_of(res0) == p0);
	CHECK(fixture.page_of(res1) == p1);
	CHECK(fixture.consistent());

	// When the pool has fewer pages than the resident requests themselves, resident_overflow counts them.
	AllocationFixture tiny(1, 1);
	LocalVector<uint32_t> three_res;
	three_res.push_back(res0);
	three_res.push_back(res1);
	three_res.push_back(10);
	for (uint32_t r : three_res) {
		tiny.table[r] |= VSM::ENTRY_REQUESTED | VSM::ENTRY_COARSE;
	}
	counts = VSM::allocate_model(tiny.table.ptr(), tiny.table.size(), tiny.pages.ptr(), tiny.pages.size(), tiny.width, three_res.ptr(), three_res.size(), 1, cache, 3);
	CHECK(counts.new_pages == 1);
	CHECK(counts.overflow == 2);
	CHECK(counts.resident_overflow == 2);
}

TEST_CASE("[VSM] Overflow sampling: resident pages and the last level's far-edge fallback leave zero unmapped samples") {
	// 1. Local lights (spot, omni, area): even when every fine request overflows and only mark_resident
	// pages are mapped, every pixel request hits its face's root page.
	{
		const uint32_t table_maps = 12;
		LocalVector<VSM::MapData> maps;
		maps.resize(table_maps);
		const Transform3D xform(Basis::from_euler(Vector3(0.4f, -0.6f, 0.1f)), Vector3(2.0f, 3.0f, -1.0f));
		maps[0] = VSM::map_data_face(VSM::MAP_KIND_SPOT, 0, xform, 15.0f, 40.0f);
		for (uint32_t face = 0; face < 6; face++) {
			maps[1 + face] = VSM::map_data_face(VSM::MAP_KIND_OMNI, face, xform, 15.0f, 0.0f);
		}
		for (uint32_t face = 0; face < 5; face++) {
			maps[7 + face] = VSM::map_data_face(VSM::MAP_KIND_AREA, face, xform, 15.0f, 0.0f);
		}
		VSM::MarkLight lights[3];
		lights[0].kind = VSM::MAP_KIND_SPOT;
		lights[0].map_base = 0;
		lights[0].flags = VSM::light_flags(VSM::MAP_KIND_SPOT, 1);
		lights[1].kind = VSM::MAP_KIND_OMNI;
		lights[1].map_base = 1;
		lights[1].flags = VSM::light_flags(VSM::MAP_KIND_OMNI, 6);
		lights[2].kind = VSM::MAP_KIND_AREA;
		lights[2].map_base = 7;
		lights[2].flags = VSM::light_flags(VSM::MAP_KIND_AREA, 5);

		LocalVector<uint32_t> table;
		table.resize(table_maps * VSM::ENTRIES_PER_MAP);
		memset(table.ptr(), 0, table.size() * sizeof(uint32_t));
		LocalVector<uint32_t> empty_table(table);
		LocalVector<uint64_t> resident;
		for (const VSM::MarkLight &l : lights) {
			VSM::mark_resident(maps.ptr(), table_maps, l.map_base, l.flags, resident);
		}
		REQUIRE(resident.size() == 12);
		for (uint64_t r : resident) {
			table[uint32_t(r)] = VSM::entry_pack(1, 1, VSM::ENTRY_ALLOCATED);
		}

		VSM::SampleCheck sample;
		sample.table = table.ptr();
		VSM::SampleCheck mutant;
		mutant.table = empty_table.ptr();
		RandomPCG rng(21940);
		LocalVector<uint64_t> requests;
		for (uint32_t i = 0; i < 4096; i++) {
			const Vector3 dir = Vector3(rng.randf() * 2.0f - 1.0f, rng.randf() * 2.0f - 1.0f, rng.randf() * 2.0f - 1.0f).normalized();
			const Vector3 world = xform.origin + dir * (0.2f + rng.randf() * 14.0f);
			const float footprint = 0.001f + rng.randf() * 0.05f;
			for (const VSM::MarkLight &l : lights) {
				requests.clear();
				VSM::mark_local_point(maps.ptr(), table_maps, nullptr, l, world, footprint, 0, false, false, requests, &sample);
				requests.clear();
				VSM::mark_local_point(maps.ptr(), table_maps, nullptr, l, world, footprint, 0, false, false, requests, &mutant);
			}
		}
		CHECK(sample.sampled > 4000);
		CHECK(sample.fallback > 0);
		CHECK(sample.unmapped == 0);
		CHECK(mutant.unmapped == sample.sampled);
	}

	// 2. Directional clipmaps: adversarial camera positions, 1 to 16 levels, overflow biases 0 to 3,
	// and points both near the camera and in the last level's far strip outside mip 4's window.
	{
		const Basis sun = Basis::from_euler(Vector3(Math::deg_to_rad(-90.0f), 0.0f, 0.0f));
		LocalVector<VSM::MapData> maps;
		maps.resize(VSM::CLIPMAP_MAX_LEVELS);
		LocalVector<uint32_t> bias;
		bias.resize(VSM::CLIPMAP_MAX_LEVELS);
		LocalVector<uint32_t> table;
		table.resize(VSM::CLIPMAP_MAX_LEVELS * VSM::ENTRIES_PER_MAP);
		LocalVector<uint32_t> table_no_mip4;
		table_no_mip4.resize(table.size());
		LocalVector<uint32_t> table_no_far;
		table_no_far.resize(table.size());

		RandomPCG rng(21941);
		uint32_t sampled = 0;
		uint32_t fallbacks = 0;
		uint32_t unmapped = 0;
		uint32_t unbiased_unmapped = 0;
		uint32_t mutant_no_mip4_unmapped = 0;
		uint32_t mutant_no_far_unmapped = 0;
		LocalVector<uint64_t> resident;
		LocalVector<uint64_t> requests;

		for (uint32_t trial = 0; trial < 4096; trial++) {
			const uint32_t count = 1 + rng.rand(VSM::CLIPMAP_MAX_LEVELS);
			const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count);
			Vector2 center(rng.randf() * 2000.0f - 1000.0f, rng.randf() * 2000.0f - 1000.0f);
			if ((trial & 3) == 0) {
				// Adversarial camera origins with large remainder modulo 16 and 32.
				const float page0 = VSM::clipmap_page_world_size(0);
				center = Vector2(-page0 * float(1 + int32_t(rng.rand(64))), page0 * float(63 - int32_t(rng.rand(16))));
			}
			for (uint32_t level = 0; level < count; level++) {
				maps[level] = VSM::map_data_clipmap(sun, level, VSM::clipmap_level_origin(center, level), 1.0e6f, &center);
				bias[level] = rng.rand(VSM::OVERFLOW_MAX_BIAS + 1);
			}
			// Pick a world point inside either a random level or the last level's far strip.
			const uint32_t pick = (trial & 1) ? (count - 1) : rng.rand(count);
			const Vector2i o(maps[pick].origin[0], maps[pick].origin[1]);
			const float page_m = VSM::clipmap_page_world_size(pick);
			const int32_t wp_x = (trial & 1) ? int32_t(48 + rng.rand(16)) : int32_t(rng.rand(VSM::PAGES_PER_SIDE));
			const int32_t wp_y = (trial & 1) ? int32_t(48 + rng.rand(16)) : int32_t(rng.rand(VSM::PAGES_PER_SIDE));
			const float lx = (float(o.x + wp_x) + 0.25f + 0.5f * rng.randf()) * page_m;
			const float ly = (float(o.y + wp_y) + 0.25f + 0.5f * rng.randf()) * page_m;
			// sun looks straight down (-90 deg around X): light X is world +X, light Y is world -Z.
			const Vector3 world(lx, 0.0f, -ly);
			const float footprint = std::ldexp(1.0f, int32_t(rng.rand(24)) - 12);
			const int32_t lod_bias = int32_t(rng.rand(5)) - 2;

			resident.clear();
			VSM::mark_resident(maps.ptr(), count, 0, flags, resident);
			requests.clear();
			VSM::mark_directional_point(maps.ptr(), count, bias.ptr(), 0, flags, world, footprint, lod_bias, false, requests);
			if (requests.is_empty()) {
				continue;
			}

			memset(table.ptr(), 0, count * VSM::ENTRIES_PER_MAP * sizeof(uint32_t));
			memset(table_no_mip4.ptr(), 0, count * VSM::ENTRIES_PER_MAP * sizeof(uint32_t));
			memset(table_no_far.ptr(), 0, count * VSM::ENTRIES_PER_MAP * sizeof(uint32_t));
			for (uint64_t r : resident) {
				const uint32_t idx = uint32_t(r);
				table[idx] = VSM::entry_pack(1, 0, VSM::ENTRY_ALLOCATED);
				table_no_far[idx] = VSM::entry_pack(1, 0, VSM::ENTRY_ALLOCATED);
				const uint32_t in_map = idx % VSM::ENTRIES_PER_MAP;
				if (in_map >= VSM::mip_entry_offset(VSM::CLIPMAP_RESIDENT_MIP + 1)) {
					table_no_mip4[idx] = VSM::entry_pack(1, 0, VSM::ENTRY_ALLOCATED);
				}
			}
			// Allocate coarse requests from mark_directional_point (the last level's far-edge fallback),
			// leaving every fine request overflowed.
			for (uint64_t r : requests) {
				if (r & VSM::REQUEST_COARSE) {
					const uint32_t idx = uint32_t(r);
					table[idx] = VSM::entry_pack(2, 0, VSM::ENTRY_ALLOCATED);
					table_no_mip4[idx] = VSM::entry_pack(2, 0, VSM::ENTRY_ALLOCATED);
				}
			}

			VSM::SampleCheck s_ok;
			s_ok.table = table.ptr();
			VSM::SampleCheck s_no_mip4;
			s_no_mip4.table = table_no_mip4.ptr();
			VSM::SampleCheck s_no_far;
			s_no_far.table = table_no_far.ptr();
			requests.clear();
			VSM::mark_directional_point(maps.ptr(), count, bias.ptr(), 0, flags, world, footprint, lod_bias, false, requests, &s_ok);
			requests.clear();
			VSM::mark_directional_point(maps.ptr(), count, bias.ptr(), 0, flags, world, footprint, lod_bias, false, requests, &s_no_mip4);
			requests.clear();
			VSM::mark_directional_point(maps.ptr(), count, bias.ptr(), 0, flags, world, footprint, lod_bias, false, requests, &s_no_far);
			sampled += s_ok.sampled;
			fallbacks += s_ok.fallback;
			unmapped += s_ok.unmapped;
			mutant_no_mip4_unmapped += s_no_mip4.unmapped;
			mutant_no_far_unmapped += s_no_far.unmapped;

			// Also verify unbiased projection (without p_map_bias, as #222 looks up).
			VSM::SampleCheck s_unbiased;
			s_unbiased.table = table.ptr();
			requests.clear();
			VSM::mark_directional_point(maps.ptr(), count, nullptr, 0, flags, world, footprint, lod_bias, false, requests, &s_unbiased);
			unbiased_unmapped += s_unbiased.unmapped;
		}
		CHECK(sampled > 3000);
		CHECK(fallbacks > 0);
		CHECK(unmapped == 0);
		CHECK(unbiased_unmapped == 0);
		CHECK(mutant_no_mip4_unmapped > 0);
		CHECK(mutant_no_far_unmapped > 0);
	}
}

TEST_CASE("[VSM] Directional coarse marking and lookup cover (origin & 31) == 31 and the last level's far strip") {
	const Basis sun = Basis::from_euler(Vector3(Math::deg_to_rad(-90.0f), 0.0f, 0.0f));
	// 1. Camera at (-0.05, -0.05): (origin & 31) == 31 across every level, so mips 5 and 6 end 1 page
	// past the camera in every level and miss world.x = +5.0 m; mip 4 (CLIPMAP_RESIDENT_MIP) covers it,
	// with zero pixel requests.
	{
		const uint32_t count = 7;
		const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count);
		LocalVector<VSM::MapData> maps;
		maps.resize(count);
		for (uint32_t level = 0; level < count; level++) {
			maps[level] = VSM::map_data_clipmap(sun, level, VSM::clipmap_level_origin(Vector2(-0.05f, -0.05f), level), 100.0f);
			CHECK((uint32_t(maps[level].origin[0]) & 31u) == 31u);
		}
		const Vector3 world(5.0f, 0.0f, 0.0f);
		const Vector2i texel0 = VSM::clipmap_texel0(maps[0], world);
		for (uint32_t level = 0; level < count; level++) {
			const Vector2i origin(maps[level].origin[0], maps[level].origin[1]);
			const Vector2i lt = VSM::clipmap_level_texel(texel0, level);
			CHECK_FALSE(VSM::clipmap_in_window(origin, lt, 5));
			CHECK_FALSE(VSM::clipmap_in_window(origin, lt, 6));
		}

		LocalVector<uint64_t> froxel_requests;
		VSM::mark_directional_point(maps.ptr(), count, nullptr, 0, flags, world, 1.0f, 0, true, froxel_requests);
		REQUIRE(!froxel_requests.is_empty());

		LocalVector<uint32_t> table;
		table.resize(count * VSM::ENTRIES_PER_MAP);
		memset(table.ptr(), 0, table.size() * sizeof(uint32_t));
		for (uint64_t r : froxel_requests) {
			table[uint32_t(r)] = VSM::entry_pack(1, 0, VSM::ENTRY_ALLOCATED);
		}
		const VSM::LookupResult froxel_hit = VSM::clipmap_coarse_sample(table.ptr(), count, maps.ptr(), 0, count, texel0);
		CHECK(froxel_hit.valid);
		CHECK(froxel_hit.mip == VSM::CLIPMAP_RESIDENT_MIP);

		// Same for a transparent box at +5 m with zero pixel requests.
		LocalVector<uint64_t> box_requests;
		const AABB box(Vector3(4.8f, 0.5f, -0.2f), Vector3(0.4f, 0.4f, 0.4f));
		VSM::mark_directional_box(maps.ptr(), count, 0, flags, box, box_requests);
		REQUIRE(!box_requests.is_empty());
		memset(table.ptr(), 0, table.size() * sizeof(uint32_t));
		for (uint64_t r : box_requests) {
			table[uint32_t(r)] = VSM::entry_pack(2, 0, VSM::ENTRY_ALLOCATED);
		}
		VSM::SampleCheck box_sample;
		box_sample.table = table.ptr();
		box_requests.clear();
		VSM::mark_directional_box(maps.ptr(), count, 0, flags, box, box_requests, &box_sample);
		CHECK(box_sample.sampled == 9);
		CHECK(box_sample.unmapped == 0);
	}

	// 2. Adversarial trials across 1..16 levels, (origin & 31) == 31, and the last level's far strip
	// ([64 - (origin mod 16), 64)) with ZERO pixel requests (sky behind fog froxels and transparent
	// boxes) and all fine pages unallocated.
	{
		LocalVector<VSM::MapData> maps;
		maps.resize(VSM::CLIPMAP_MAX_LEVELS);
		LocalVector<uint32_t> table_froxel;
		table_froxel.resize(VSM::CLIPMAP_MAX_LEVELS * VSM::ENTRIES_PER_MAP);
		LocalVector<uint32_t> table_box;
		table_box.resize(table_froxel.size());
		LocalVector<uint32_t> table_resident_only;
		table_resident_only.resize(table_froxel.size());
		LocalVector<uint32_t> table_no_mip4;
		table_no_mip4.resize(table_froxel.size());

		RandomPCG rng(21942);
		uint32_t froxel_sampled = 0;
		uint32_t froxel_unmapped = 0;
		uint32_t froxel_no_far_unmapped = 0;
		uint32_t froxel_no_mip4_unmapped = 0;
		uint32_t box_sampled = 0;
		uint32_t box_unmapped = 0;
		uint32_t box_no_far_unmapped = 0;
		uint32_t box_no_mip4_unmapped = 0;
		LocalVector<uint64_t> resident;
		LocalVector<uint64_t> requests;

		for (uint32_t trial = 0; trial < 4096; trial++) {
			const uint32_t count = 1 + rng.rand(VSM::CLIPMAP_MAX_LEVELS);
			const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count);
			const float page0 = VSM::clipmap_page_world_size(0);
			Vector2 center(rng.randf() * 1000.0f - 500.0f, rng.randf() * 1000.0f - 500.0f);
			if ((trial & 1) == 0) {
				// Force (origin & 31) == 31 across levels, or large origin mod 16.
				center = Vector2(-page0 * float(1 + int32_t(rng.rand(4))), -page0 * float(1 + int32_t(rng.rand(16))));
			}
			for (uint32_t level = 0; level < count; level++) {
				maps[level] = VSM::map_data_clipmap(sun, level, VSM::clipmap_level_origin(center, level), 1.0e6f);
			}
			const uint32_t pick = (trial % 3 != 0) ? (count - 1) : rng.rand(count);
			const Vector2i o(maps[pick].origin[0], maps[pick].origin[1]);
			const float page_m = VSM::clipmap_page_world_size(pick);
			const int32_t wp_x = (trial % 3 == 1) ? int32_t(48 + rng.rand(16)) : ((trial % 3 == 2) ? int32_t(32 + rng.rand(17)) : int32_t(rng.rand(VSM::PAGES_PER_SIDE)));
			const int32_t wp_y = (trial % 3 == 1) ? int32_t(48 + rng.rand(16)) : int32_t(rng.rand(VSM::PAGES_PER_SIDE));
			const float lx = (float(o.x + wp_x) + 0.1f + 0.8f * rng.randf()) * page_m;
			const float ly = (float(o.y + wp_y) + 0.1f + 0.8f * rng.randf()) * page_m;
			const Vector3 world(lx, 2.0f, -ly);
			const Vector3 box_size(page_m * (0.2f + 1.5f * rng.randf()), 1.0f, page_m * (0.2f + 1.5f * rng.randf()));
			const AABB box(world - box_size * 0.5f, box_size);

			resident.clear();
			VSM::mark_resident(maps.ptr(), count, 0, flags, resident);
			const size_t bytes = count * VSM::ENTRIES_PER_MAP * sizeof(uint32_t);
			memset(table_froxel.ptr(), 0, bytes);
			memset(table_box.ptr(), 0, bytes);
			memset(table_resident_only.ptr(), 0, bytes);
			memset(table_no_mip4.ptr(), 0, bytes);
			for (uint64_t r : resident) {
				const uint32_t idx = uint32_t(r);
				table_froxel[idx] = VSM::entry_pack(1, 0, VSM::ENTRY_ALLOCATED);
				table_box[idx] = VSM::entry_pack(1, 0, VSM::ENTRY_ALLOCATED);
				table_resident_only[idx] = VSM::entry_pack(1, 0, VSM::ENTRY_ALLOCATED);
				if ((idx % VSM::ENTRIES_PER_MAP) >= VSM::mip_entry_offset(VSM::CLIPMAP_RESIDENT_MIP + 1)) {
					table_no_mip4[idx] = VSM::entry_pack(1, 0, VSM::ENTRY_ALLOCATED);
				}
			}

			// Froxel marking only (zero pixel requests).
			requests.clear();
			VSM::mark_directional_point(maps.ptr(), count, nullptr, 0, flags, world, 1.0f, 0, true, requests);
			for (uint64_t r : requests) {
				const uint32_t idx = uint32_t(r);
				table_froxel[idx] = VSM::entry_pack(2, 0, VSM::ENTRY_ALLOCATED);
				if ((idx % VSM::ENTRIES_PER_MAP) < VSM::mip_entry_offset(VSM::CLIPMAP_RESIDENT_MIP)) {
					table_no_mip4[idx] = VSM::entry_pack(2, 0, VSM::ENTRY_ALLOCATED);
				}
			}
			VSM::SampleCheck sf_ok{ table_froxel.ptr(), nullptr, 0, 0, 0, 0 };
			VSM::SampleCheck sf_no_far{ table_resident_only.ptr(), nullptr, 0, 0, 0, 0 };
			VSM::SampleCheck sf_no_mip4{ table_no_mip4.ptr(), nullptr, 0, 0, 0, 0 };
			requests.clear();
			VSM::mark_directional_point(maps.ptr(), count, nullptr, 0, flags, world, 1.0f, 0, true, requests, &sf_ok);
			requests.clear();
			VSM::mark_directional_point(maps.ptr(), count, nullptr, 0, flags, world, 1.0f, 0, true, requests, &sf_no_far);
			requests.clear();
			VSM::mark_directional_point(maps.ptr(), count, nullptr, 0, flags, world, 1.0f, 0, true, requests, &sf_no_mip4);
			froxel_sampled += sf_ok.sampled;
			froxel_unmapped += sf_ok.unmapped;
			froxel_no_far_unmapped += sf_no_far.unmapped;
			froxel_no_mip4_unmapped += sf_no_mip4.unmapped;

			// Box marking only (zero pixel requests).
			memset(table_no_mip4.ptr(), 0, bytes);
			for (uint64_t r : resident) {
				const uint32_t idx = uint32_t(r);
				if ((idx % VSM::ENTRIES_PER_MAP) >= VSM::mip_entry_offset(VSM::CLIPMAP_RESIDENT_MIP + 1)) {
					table_no_mip4[idx] = VSM::entry_pack(1, 0, VSM::ENTRY_ALLOCATED);
				}
			}
			requests.clear();
			VSM::mark_directional_box(maps.ptr(), count, 0, flags, box, requests);
			for (uint64_t r : requests) {
				const uint32_t idx = uint32_t(r);
				table_box[idx] = VSM::entry_pack(3, 0, VSM::ENTRY_ALLOCATED);
				if ((idx % VSM::ENTRIES_PER_MAP) < VSM::mip_entry_offset(VSM::CLIPMAP_RESIDENT_MIP)) {
					table_no_mip4[idx] = VSM::entry_pack(3, 0, VSM::ENTRY_ALLOCATED);
				}
			}
			VSM::SampleCheck sb_ok{ table_box.ptr(), nullptr, 0, 0, 0, 0 };
			VSM::SampleCheck sb_no_far{ table_resident_only.ptr(), nullptr, 0, 0, 0, 0 };
			VSM::SampleCheck sb_no_mip4{ table_no_mip4.ptr(), nullptr, 0, 0, 0, 0 };
			requests.clear();
			VSM::mark_directional_box(maps.ptr(), count, 0, flags, box, requests, &sb_ok);
			requests.clear();
			VSM::mark_directional_box(maps.ptr(), count, 0, flags, box, requests, &sb_no_far);
			requests.clear();
			VSM::mark_directional_box(maps.ptr(), count, 0, flags, box, requests, &sb_no_mip4);
			box_sampled += sb_ok.sampled;
			box_unmapped += sb_ok.unmapped;
			box_no_far_unmapped += sb_no_far.unmapped;
			box_no_mip4_unmapped += sb_no_mip4.unmapped;
		}
		CHECK(froxel_sampled > 3000);
		CHECK(froxel_unmapped == 0);
		CHECK(froxel_no_far_unmapped > 0);
		CHECK(froxel_no_mip4_unmapped > 0);
		CHECK(box_sampled > 20000);
		CHECK(box_unmapped == 0);
		CHECK(box_no_far_unmapped > 0);
		CHECK(box_no_mip4_unmapped > 0);
	}
}

// GodotNext: vsm_settings_debug (#221, plan §21.3.2 S1, budget V6, §13.2). The product surface: the tier
// rule with mocked device capabilities, the shadow methods, the scalability presets, moving lights, the
// frame stats and the debug-draw and rendering-info enums.

TEST_CASE("[VSM] Tier rule: Forward+, 32-bit image atomics and indirect-count draws, first failure wins (#221)") {
	VSM::TierInputs inputs;
	inputs.forward_plus = true;
	inputs.image_atomic_32 = true;
	inputs.indirect_count = true;
	CHECK(VSM::evaluate_tier(inputs) == VSM::TIER_REASON_NONE);
	VSM::TierInputs no_indirect = inputs;
	no_indirect.indirect_count = false;
	CHECK(VSM::evaluate_tier(no_indirect) == VSM::TIER_REASON_NO_INDIRECT_COUNT);
	VSM::TierInputs no_atomics = inputs;
	no_atomics.image_atomic_32 = false;
	no_atomics.indirect_count = false;
	CHECK(VSM::evaluate_tier(no_atomics) == VSM::TIER_REASON_NO_IMAGE_ATOMIC_32);
	VSM::TierInputs mobile = no_atomics;
	mobile.forward_plus = false;
	CHECK(VSM::evaluate_tier(mobile) == VSM::TIER_REASON_UNSUPPORTED_RENDERER);
	for (uint32_t reason = 0; reason < VSM::TIER_REASON_MAX; reason++) {
		CHECK(String(VSM::get_tier_reason_name(VSM::TierReason(reason))) != "INVALID");
		CHECK(VSM::format_fallback_line(VSM::TierReason(reason)).contains(VSM::get_tier_reason_name(VSM::TierReason(reason))));
	}
}

static VSM::TierReason vsm_mocked_tier(uint64_t p_features) {
	RenderingDevice *rd = memnew(RenderingDevice);
	rd->set_feature_mock(true, p_features);
	VSM::TierInputs inputs;
	RendererRD::VirtualShadowMapStorage::collect_device_inputs(rd, true, inputs);
	memdelete(rd);
	return VSM::evaluate_tier(inputs);
}

TEST_CASE("[VSM] Tier rule with mocked device capabilities (#221, §13.2)") {
	const uint64_t atomics = uint64_t(1) << RenderingDevice::SUPPORTS_IMAGE_ATOMIC_32_BIT;
	const uint64_t indirect_count = uint64_t(1) << RenderingDevice::SUPPORTS_DRAW_INDIRECT_COUNT;
	CHECK(vsm_mocked_tier(atomics | indirect_count) == VSM::TIER_REASON_NONE);
	CHECK(vsm_mocked_tier(indirect_count) == VSM::TIER_REASON_NO_IMAGE_ATOMIC_32);
	CHECK(vsm_mocked_tier(atomics) == VSM::TIER_REASON_NO_INDIRECT_COUNT);
	CHECK(vsm_mocked_tier(0) == VSM::TIER_REASON_NO_IMAGE_ATOMIC_32);
	// 64-bit atomics are not part of the rule: VSM without them is an extension, not a fallback.
	CHECK(vsm_mocked_tier(atomics | indirect_count | (uint64_t(1) << RenderingDevice::SUPPORTS_BUFFER_INT64_ATOMICS)) == VSM::TIER_REASON_NONE);
	VSM::TierInputs none;
	RendererRD::VirtualShadowMapStorage::collect_device_inputs(nullptr, true, none);
	CHECK(VSM::evaluate_tier(none) == VSM::TIER_REASON_NO_IMAGE_ATOMIC_32);
}

TEST_CASE("[VSM] Mocked capabilities: a virtual project with no VSM tier uses the atlas and logs one reason line (#221)") {
	VSM::reset_startup_state();
	const uint32_t lines_before = VSM::get_fallback_line_count();
	// A device without 32-bit image atomics, in a project with shadow_method = virtual.
	VSM::set_startup_state(vsm_mocked_tier(uint64_t(1) << RenderingDevice::SUPPORTS_DRAW_INDIRECT_COUNT), VSM::SHADOW_METHOD_VIRTUAL, false);
	CHECK(VSM::get_tier_reason() == VSM::TIER_REASON_NO_IMAGE_ATOMIC_32);
	CHECK_FALSE(VSM::is_vsm_available());
	// Every method resolves to the atlas: no light gets virtual maps (LightStorage::update_light_buffers()
	// and the scene cull ask light_uses_vsm()).
	for (uint32_t method = 0; method < RSE::LIGHT_SHADOW_METHOD_MAX; method++) {
		CHECK_FALSE(VSM::light_uses_vsm(RSE::LightShadowMethod(method)));
	}
	// One line, however many lights and starts report it.
	ERR_PRINT_OFF;
	VSM::report_project_shadow_method();
	VSM::note_light_shadow_method(RSE::LIGHT_SHADOW_METHOD_PROJECT);
	VSM::note_light_shadow_method(RSE::LIGHT_SHADOW_METHOD_VIRTUAL);
	VSM::report_project_shadow_method();
	ERR_PRINT_ON;
	CHECK(VSM::get_fallback_line_count() - lines_before == 1);
	// With the tier, the same project gets virtual maps and prints nothing.
	VSM::reset_startup_state();
	const uint32_t lines_tier = VSM::get_fallback_line_count();
	VSM::set_startup_state(VSM::TIER_REASON_NONE, VSM::SHADOW_METHOD_VIRTUAL, false);
	CHECK(VSM::light_uses_vsm(RSE::LIGHT_SHADOW_METHOD_PROJECT));
	CHECK(VSM::light_uses_vsm(RSE::LIGHT_SHADOW_METHOD_VIRTUAL));
	CHECK_FALSE(VSM::light_uses_vsm(RSE::LIGHT_SHADOW_METHOD_ATLAS));
	VSM::report_project_shadow_method();
	CHECK(VSM::get_fallback_line_count() == lines_tier);
	// An atlas project prints nothing until a light asks for VIRTUAL.
	VSM::reset_startup_state();
	VSM::set_startup_state(VSM::TIER_REASON_NO_INDIRECT_COUNT, VSM::SHADOW_METHOD_ATLAS, false);
	const uint32_t lines_atlas = VSM::get_fallback_line_count();
	VSM::report_project_shadow_method();
	VSM::note_light_shadow_method(RSE::LIGHT_SHADOW_METHOD_ATLAS);
	CHECK(VSM::get_fallback_line_count() == lines_atlas);
	ERR_PRINT_OFF;
	VSM::note_light_shadow_method(RSE::LIGHT_SHADOW_METHOD_VIRTUAL);
	ERR_PRINT_ON;
	CHECK(VSM::get_fallback_line_count() - lines_atlas == 1);
	VSM::reset_startup_state();
}

TEST_CASE("[VSM] Light shadow methods resolve to VIRTUAL, ATLAS, RAY_TRACED or DISTANCE_FIELD (#221, #214, #141)") {
	using M = RSE::LightShadowMethod;
	const VSM::ShadowMethod projects[2] = { VSM::SHADOW_METHOD_ATLAS, VSM::SHADOW_METHOD_VIRTUAL };
	for (VSM::ShadowMethod project : projects) {
		const M project_result = project == VSM::SHADOW_METHOD_VIRTUAL ? RSE::LIGHT_SHADOW_METHOD_VIRTUAL : RSE::LIGHT_SHADOW_METHOD_ATLAS;
		CHECK(VSM::resolve_light_shadow_method(RSE::LIGHT_SHADOW_METHOD_PROJECT, project, true, false) == project_result);
		CHECK(VSM::resolve_light_shadow_method(RSE::LIGHT_SHADOW_METHOD_VIRTUAL, project, true, false) == RSE::LIGHT_SHADOW_METHOD_VIRTUAL);
		CHECK(VSM::resolve_light_shadow_method(RSE::LIGHT_SHADOW_METHOD_ATLAS, project, true, false) == RSE::LIGHT_SHADOW_METHOD_ATLAS);
		CHECK(VSM::resolve_light_shadow_method(RSE::LIGHT_SHADOW_METHOD_RAY_TRACED, project, true, false) == project_result);
		CHECK(VSM::resolve_light_shadow_method(RSE::LIGHT_SHADOW_METHOD_RAY_TRACED, project, true, false, true, false) == RSE::LIGHT_SHADOW_METHOD_RAY_TRACED);
		CHECK(VSM::resolve_light_shadow_method(RSE::LIGHT_SHADOW_METHOD_RAY_TRACED, project, false, false, true, false) == RSE::LIGHT_SHADOW_METHOD_RAY_TRACED);
		CHECK(VSM::resolve_light_shadow_method(RSE::LIGHT_SHADOW_METHOD_PROJECT, project, true, false, true, true) == RSE::LIGHT_SHADOW_METHOD_RAY_TRACED);
		CHECK(VSM::resolve_light_shadow_method(RSE::LIGHT_SHADOW_METHOD_DISTANCE_FIELD, project, true, false) == project_result);
		CHECK(VSM::resolve_light_shadow_method(RSE::LIGHT_SHADOW_METHOD_DISTANCE_FIELD, project, true, true) == RSE::LIGHT_SHADOW_METHOD_DISTANCE_FIELD);
		CHECK(VSM::resolve_light_shadow_method(RSE::LIGHT_SHADOW_METHOD_DISTANCE_FIELD, project, false, true) == RSE::LIGHT_SHADOW_METHOD_DISTANCE_FIELD);
		// Below all tiers everything takes the atlas.
		for (uint32_t method = 0; method < RSE::LIGHT_SHADOW_METHOD_MAX; method++) {
			CHECK(VSM::resolve_light_shadow_method(M(method), project, false, false) == RSE::LIGHT_SHADOW_METHOD_ATLAS);
		}
	}
	CHECK(VSM::is_light_shadow_method_implemented(RSE::LIGHT_SHADOW_METHOD_PROJECT));
	CHECK(VSM::is_light_shadow_method_implemented(RSE::LIGHT_SHADOW_METHOD_VIRTUAL));
	CHECK(VSM::is_light_shadow_method_implemented(RSE::LIGHT_SHADOW_METHOD_ATLAS));
	CHECK(VSM::is_light_shadow_method_implemented(RSE::LIGHT_SHADOW_METHOD_RAY_TRACED));
	CHECK(VSM::is_light_shadow_method_implemented(RSE::LIGHT_SHADOW_METHOD_DISTANCE_FIELD));
}

TEST_CASE("[VSM] All shadow methods are implemented and warn zero unimplemented times; RT fallback logs once (#221, #214, #141)") {
	VSM::reset_startup_state();
	const uint32_t before = VSM::get_unimplemented_warning_count();
	const uint32_t rt_lines_before = VSM::get_rt_fallback_line_count();
	ERR_PRINT_OFF;
	for (int i = 0; i < 3; i++) {
		VSM::note_light_shadow_method(RSE::LIGHT_SHADOW_METHOD_RAY_TRACED);
	}
	VSM::note_light_shadow_method(RSE::LIGHT_SHADOW_METHOD_DISTANCE_FIELD);
	VSM::note_light_shadow_method(RSE::LIGHT_SHADOW_METHOD_DISTANCE_FIELD);
	VSM::note_light_shadow_method(RSE::LIGHT_SHADOW_METHOD_PROJECT);
	VSM::note_light_shadow_method(RSE::LIGHT_SHADOW_METHOD_VIRTUAL);
	VSM::note_light_shadow_method(RSE::LIGHT_SHADOW_METHOD_ATLAS);
	ERR_PRINT_ON;
	CHECK(VSM::get_unimplemented_warning_count() - before == 0);
	CHECK(VSM::get_rt_fallback_line_count() - rt_lines_before == 1);
	VSM::reset_startup_state();
}

TEST_CASE("[VSM][SceneTree] The dummy renderer prints no fallback line and no shadow-method warning (#221)") {
	// Headless runs, imports and exports use the dummy renderer, which draws no shadows.
	RenderingServer *rs = RenderingServer::get_singleton();
	REQUIRE(rs != nullptr);
	REQUIRE(RSG::light_storage != nullptr);
	CHECK_FALSE(RSG::light_storage->draws_shadows());
	ProjectSettings *settings = ProjectSettings::get_singleton();
	REQUIRE(settings != nullptr);
	const StringName setting = "rendering/lights_and_shadows/shadow_method";
	const Variant saved = settings->get_setting(setting, 0);
	settings->set_setting(setting, int64_t(VSM::SHADOW_METHOD_VIRTUAL));
	VSM::reset_startup_state();
	const uint32_t lines = VSM::get_fallback_line_count();
	const uint32_t warnings = VSM::get_unimplemented_warning_count();
	// What RenderingServerDefault does at startup on this renderer: the project's method is recorded (Light3D's
	// warnings read it), and nothing is printed.
	VSM::report_project_shadow_method(RSG::light_storage->draws_shadows());
	CHECK(VSM::get_project_shadow_method() == VSM::SHADOW_METHOD_VIRTUAL);
	CHECK(VSM::get_fallback_line_count() == lines);
	DirectionalLight3D *light = memnew(DirectionalLight3D);
	for (uint32_t method = 0; method < RSE::LIGHT_SHADOW_METHOD_MAX; method++) {
		rs->light_set_shadow_method(light->get_base(), RSE::LightShadowMethod(method));
		light->set_shadow_method(Light3D::ShadowMethod(method));
	}
	memdelete(light);
	CHECK(VSM::get_fallback_line_count() == lines);
	CHECK(VSM::get_unimplemented_warning_count() == warnings);
	// A renderer that draws shadows (Mobile, Compatibility) prints the one line for the same project.
	ERR_PRINT_OFF;
	VSM::report_project_shadow_method(true);
	ERR_PRINT_ON;
	CHECK(VSM::get_fallback_line_count() - lines == 1);
	settings->set_setting(setting, saved);
	VSM::reset_startup_state();
}

// RenderingServer has a setter and no getter (as for the other light parameters), and the doctests run on the
// dummy renderer, which stores nothing: every value is bound on the server and round-trips through Light3D here.
// tests/vsm/product_surface.gd sets PROJECT, ATLAS, RAY_TRACED and DISTANCE_FIELD on a light of the Forward+
// light storage and checks what each resolves to.
TEST_CASE("[VSM][SceneTree] Every shadow method is bound on RenderingServer and round-trips through Light3D (#221)") {
	const char *names[RSE::LIGHT_SHADOW_METHOD_MAX] = { "PROJECT", "VIRTUAL", "ATLAS", "RAY_TRACED", "DISTANCE_FIELD" };
	List<StringName> constants;
	ClassDB::get_enum_constants("RenderingServer", "LightShadowMethod", &constants);
	CHECK(constants.size() == RSE::LIGHT_SHADOW_METHOD_MAX + 1); // Plus LIGHT_SHADOW_METHOD_MAX.
	List<StringName> light_constants;
	ClassDB::get_enum_constants("Light3D", "ShadowMethod", &light_constants);
	CHECK(light_constants.size() == RSE::LIGHT_SHADOW_METHOD_MAX);
	RenderingServer *rs = RenderingServer::get_singleton();
	REQUIRE(rs != nullptr);
	VSM::reset_startup_state();
	DirectionalLight3D *light = memnew(DirectionalLight3D);
	CHECK(light->get_shadow_method() == Light3D::SHADOW_METHOD_PROJECT);
	ERR_PRINT_OFF;
	for (uint32_t method = 0; method < RSE::LIGHT_SHADOW_METHOD_MAX; method++) {
		const String name = String("LIGHT_SHADOW_METHOD_") + names[method];
		bool valid = false;
		CHECK(ClassDB::get_integer_constant("RenderingServer", name, &valid) == int64_t(method));
		CHECK(valid);
		CHECK(ClassDB::get_integer_constant_enum("RenderingServer", name) == StringName("LightShadowMethod"));
		valid = false;
		CHECK(ClassDB::get_integer_constant("Light3D", String("SHADOW_METHOD_") + names[method], &valid) == int64_t(method));
		CHECK(valid);
		CHECK(String(VSM::get_light_shadow_method_name(RSE::LightShadowMethod(method))) == names[method]);
		// The bound server setter takes every value, and the node keeps it (unimplemented ones are kept, too:
		// only their resolution falls back).
		Callable::CallError error;
		const Variant light_rid = light->get_base();
		const Variant value = int64_t(method);
		const Variant *args[2] = { &light_rid, &value };
		rs->callp("light_set_shadow_method", args, 2, error);
		CHECK(error.error == Callable::CallError::CALL_OK);
		light->set_shadow_method(Light3D::ShadowMethod(method));
		CHECK(int(light->get_shadow_method()) == int(method));
		CHECK(int(light->get("shadow_method")) == int(method));
	}
	ERR_PRINT_ON;
	memdelete(light);
	VSM::reset_startup_state();
}

static bool vsm_has_warning(const PackedStringArray &p_warnings, const String &p_text) {
	for (const String &warning : p_warnings) {
		if (warning.contains(p_text)) {
			return true;
		}
	}
	return false;
}

TEST_CASE("[VSM][SceneTree] Light3D shows the tier reason on lights that would use virtual shadow maps (#221)") {
	// The inspector hint of issue step 3: Light3D's configuration warnings read the tier rule's stored reason.
	const String fallback = "Virtual shadow maps are not available";
	OmniLight3D *light = memnew(OmniLight3D);
	light->set_shadow(true);
	ERR_PRINT_OFF;
	// A virtual project on a device without 32-bit image atomics (mocked, as the tier tests above).
	VSM::reset_startup_state();
	VSM::set_startup_state(vsm_mocked_tier(uint64_t(1) << RenderingDevice::SUPPORTS_DRAW_INDIRECT_COUNT), VSM::SHADOW_METHOD_VIRTUAL, false);
	PackedStringArray warnings = light->get_configuration_warnings();
	CHECK(vsm_has_warning(warnings, fallback));
	CHECK(vsm_has_warning(warnings, "NO_IMAGE_ATOMIC_32"));
	light->set_shadow_method(Light3D::SHADOW_METHOD_ATLAS);
	CHECK_FALSE(vsm_has_warning(light->get_configuration_warnings(), fallback));
	light->set_shadow_method(Light3D::SHADOW_METHOD_VIRTUAL);
	CHECK(vsm_has_warning(light->get_configuration_warnings(), fallback));
	// RAY_TRACED is implemented; when HWRT is unavailable it names the RT tier reason and falls back to PROJECT (here Virtual).
	light->set_shadow_method(Light3D::SHADOW_METHOD_RAY_TRACED);
	warnings = light->get_configuration_warnings();
	CHECK_FALSE(vsm_has_warning(warnings, "not implemented yet"));
	CHECK(vsm_has_warning(warnings, "Ray-traced shadows are not available"));
	CHECK(vsm_has_warning(warnings, fallback));
	// A light without shadows shows nothing.
	light->set_shadow(false);
	CHECK_FALSE(vsm_has_warning(light->get_configuration_warnings(), fallback));
	light->set_shadow(true);
	light->set_shadow_method(Light3D::SHADOW_METHOD_PROJECT);
	// An atlas project shows nothing for PROJECT lights, but a VIRTUAL light still names the reason.
	VSM::reset_startup_state();
	VSM::set_startup_state(VSM::TIER_REASON_NO_INDIRECT_COUNT, VSM::SHADOW_METHOD_ATLAS, false);
	CHECK_FALSE(vsm_has_warning(light->get_configuration_warnings(), fallback));
	light->set_shadow_method(Light3D::SHADOW_METHOD_VIRTUAL);
	warnings = light->get_configuration_warnings();
	CHECK(vsm_has_warning(warnings, fallback));
	CHECK(vsm_has_warning(warnings, "NO_INDIRECT_COUNT"));
	// At the tier, no light shows it.
	VSM::reset_startup_state();
	VSM::set_startup_state(VSM::TIER_REASON_NONE, VSM::SHADOW_METHOD_VIRTUAL, false);
	CHECK_FALSE(vsm_has_warning(light->get_configuration_warnings(), fallback));
	light->set_shadow_method(Light3D::SHADOW_METHOD_PROJECT);
	CHECK_FALSE(vsm_has_warning(light->get_configuration_warnings(), fallback));
	ERR_PRINT_ON;
	memdelete(light);
	VSM::reset_startup_state();
}

TEST_CASE("[VSM] Scalability presets: pool memory per preset equals V6 within 1 MiB (#221, Q15)") {
	const uint64_t v6_mib[VSM::POOL_QUALITY_MAX] = { 64, 128, 256, 512 };
	for (uint32_t quality = 0; quality < VSM::POOL_QUALITY_MAX; quality++) {
		const VSM::Scalability values = VSM::default_scalability(VSM::PoolQuality(quality));
		const int64_t bytes = int64_t(VSM::pool_bytes(values.max_physical_pages));
		CHECK(Math::abs(bytes - int64_t(v6_mib[quality] << 20)) <= int64_t(1) << 20);
		CHECK(values.max_physical_pages == VSM::pool_quality_pages(VSM::PoolQuality(quality)));
		// The settings read back the same values when the project sets none (or the registered defaults).
		const VSM::Scalability read = VSM::read_scalability(VSM::PoolQuality(quality));
		CHECK(read.max_physical_pages == values.max_physical_pages);
		CHECK(read.lod_bias_directional == values.lod_bias_directional);
		CHECK(read.lod_bias_local == values.lod_bias_local);
		CHECK(read.lod_bias_directional_moving == values.lod_bias_directional_moving);
		CHECK(read.lod_bias_local_moving == values.lod_bias_local_moving);
		// Moving lights take one mip more than static ones.
		CHECK(values.lod_bias_directional_moving == values.lod_bias_directional + 1);
		CHECK(values.lod_bias_local_moving == values.lod_bias_local + 1);
		// The pool texture stays within 16384 texels per side.
		const Vector2i grid = VSM::pool_page_grid(values.max_physical_pages);
		CHECK(grid.x * int32_t(VSM::PAGE_SIZE) <= 16384);
		CHECK(grid.y * int32_t(VSM::PAGE_SIZE) <= 16384);
	}
	CHECK(VSM::default_scalability(VSM::POOL_QUALITY_LOW).lod_bias_directional == 1);
	CHECK(VSM::default_scalability(VSM::POOL_QUALITY_HIGH).lod_bias_directional == 0);
	CHECK(VSM::DEFAULT_QUALITY == VSM::POOL_QUALITY_HIGH);
	// Out-of-range values clamp to what the pool and the mark pass take.
	VSM::Scalability wild;
	wild.max_physical_pages = 1;
	wild.lod_bias_directional = -100;
	wild.lod_bias_local = 100;
	const VSM::Scalability clamped = VSM::clamp_scalability(wild);
	CHECK(clamped.max_physical_pages == VSM::MIN_PHYSICAL_PAGES);
	CHECK(clamped.lod_bias_directional == -VSM::MAX_SETTING_LOD_BIAS);
	CHECK(clamped.lod_bias_local == VSM::MAX_SETTING_LOD_BIAS);
	wild.max_physical_pages = UINT32_MAX;
	CHECK(VSM::clamp_scalability(wild).max_physical_pages == VSM::POOL_MAX_PAGES);
}

TEST_CASE("[VSM] Scalability presets read their .low, .medium, .high and .epic settings (#221)") {
	ProjectSettings *settings = ProjectSettings::get_singleton();
	REQUIRE(settings != nullptr);
	const String pages_high = String(VSM::SETTING_MAX_PHYSICAL_PAGES) + ".high";
	const String bias_low = String(VSM::SETTING_LOD_BIAS_LOCAL_MOVING) + ".low";
	// RenderingServer::init() registers them in the test setup, as in a running project.
	REQUIRE(settings->has_setting(pages_high));
	REQUIRE(settings->has_setting(bias_low));
	REQUIRE(settings->has_setting(VSM::SETTING_QUALITY));
	const Variant old_pages = settings->get_setting(pages_high);
	const Variant old_bias = settings->get_setting(bias_low);
	const Variant old_quality = settings->get_setting(VSM::SETTING_QUALITY);

	settings->set_setting(pages_high, 2048); // A quarter of the High pool, as GODOT_DEV_VSM=25% does.
	settings->set_setting(bias_low, 3);
	settings->set_setting(VSM::SETTING_QUALITY, int(VSM::POOL_QUALITY_LOW));
	CHECK(VSM::read_scalability(VSM::POOL_QUALITY_HIGH).max_physical_pages == 2048);
	CHECK(VSM::read_scalability(VSM::POOL_QUALITY_LOW).lod_bias_local_moving == 3);
	CHECK(VSM::read_scalability(VSM::POOL_QUALITY_MEDIUM).max_physical_pages == VSM::pool_quality_pages(VSM::POOL_QUALITY_MEDIUM));
	CHECK(VSM::read_quality() == VSM::POOL_QUALITY_LOW);
	settings->set_setting(VSM::SETTING_QUALITY, 9); // Out of range: the default preset.
	CHECK(VSM::read_quality() == VSM::DEFAULT_QUALITY);

	settings->set_setting(pages_high, old_pages);
	settings->set_setting(bias_low, old_bias);
	settings->set_setting(VSM::SETTING_QUALITY, old_quality);
	CHECK(VSM::read_scalability(VSM::POOL_QUALITY_HIGH).max_physical_pages == VSM::pool_quality_pages(VSM::POOL_QUALITY_HIGH));
	CHECK(VSM::read_quality() == VSM::DEFAULT_QUALITY);
}

TEST_CASE("[VSM] Project shadow method: atlas by default and for new projects until #223 (#221)") {
	CHECK(VSM::DEFAULT_SHADOW_METHOD == VSM::SHADOW_METHOD_ATLAS);
	CHECK(VSM::NEW_PROJECT_SHADOW_METHOD == VSM::SHADOW_METHOD_ATLAS);
	ProjectSettings *settings = ProjectSettings::get_singleton();
	REQUIRE(settings != nullptr);
	const String name = "rendering/lights_and_shadows/shadow_method";
	// RenderingServer::init() registers it in the test setup, as in a running project.
	REQUIRE(settings->has_setting(name));
	const Variant old = settings->get_setting(name);
	CHECK(int(settings->property_get_revert(name)) == int(VSM::SHADOW_METHOD_ATLAS));
	CHECK(int(old) == int(VSM::SHADOW_METHOD_ATLAS));
	settings->set_setting(name, int(VSM::SHADOW_METHOD_VIRTUAL));
	CHECK(VSM::read_project_shadow_method() == VSM::SHADOW_METHOD_VIRTUAL);
	settings->set_setting(name, int(VSM::SHADOW_METHOD_ATLAS));
	CHECK(VSM::read_project_shadow_method() == VSM::SHADOW_METHOD_ATLAS);
	settings->set_setting(name, old);
}

TEST_CASE("[VSM] Moving lights take the moving bias and step back one mip per 30 frames (#221)") {
	CHECK(VSM::moving_lod_bias(0, 1, 0) == 1);
	CHECK(VSM::moving_lod_bias(0, 1, VSM::MOVING_DECAY_FRAMES - 1) == 1);
	CHECK(VSM::moving_lod_bias(0, 1, VSM::MOVING_DECAY_FRAMES) == 0);
	CHECK(VSM::moving_lod_bias(0, 2, VSM::MOVING_DECAY_FRAMES) == 1);
	CHECK(VSM::moving_lod_bias(0, 2, 2 * VSM::MOVING_DECAY_FRAMES) == 0);
	CHECK(VSM::moving_lod_bias(1, -1, 0) == -2);
	CHECK(VSM::moving_lod_bias(1, -1, VSM::MOVING_DECAY_FRAMES) == -1);
	CHECK(VSM::moving_lod_bias(1, -1, 5 * VSM::MOVING_DECAY_FRAMES) == 0);
	CHECK(VSM::moving_lod_bias(2, 2, 0) == 0);
	CHECK(VSM::moving_lod_bias(0, 1, VSM::NEVER_MOVED) == 0);

	TestVSMStorage storage;
	const RID light = light_rid(77);
	CHECK(storage.note_light_motion(light, Transform3D()) == VSM::NEVER_MOVED); // No maps yet.
	storage.set_frame(10);
	REQUIRE(storage.map_allocate(light, VSM::MAP_KIND_SPOT) != VSM::MAP_NONE);
	const Transform3D first(Basis(), Vector3(1.0f, 2.0f, 3.0f));
	CHECK(storage.note_light_motion(light, first) == VSM::NEVER_MOVED);
	storage.set_frame(11);
	CHECK(storage.note_light_motion(light, first) == VSM::NEVER_MOVED);
	const Transform3D moved(Basis(), Vector3(1.5f, 2.0f, 3.0f));
	storage.set_frame(12);
	CHECK(storage.note_light_motion(light, moved) == 0);
	CHECK(storage.note_light_motion(light, moved) == 0); // A second view of the same frame.
	storage.set_frame(12 + VSM::MOVING_DECAY_FRAMES);
	CHECK(storage.note_light_motion(light, moved) == VSM::MOVING_DECAY_FRAMES);
	storage.free_all();
}

TEST_CASE("[VSM] A map's moving bias adds to the view's LOD bias in the CPU model of page marking (#221)") {
	const uint32_t table_maps = 16;
	LocalVector<VSM::MapData> maps;
	maps.resize(table_maps);
	LocalVector<uint32_t> overflow;
	overflow.resize(table_maps);
	memset(overflow.ptr(), 0, table_maps * sizeof(uint32_t));
	// A spot at map 7, as in the marking test above.
	const Transform3D spot_transform(Basis::from_euler(Vector3(Math::deg_to_rad(-90.0f), 0.0f, 0.0f)), Vector3(0.0f, 4.0f, 0.0f));
	maps[7] = VSM::map_data_face(VSM::MAP_KIND_SPOT, 0, spot_transform, 20.0f, 30.0f);
	VSM::MarkLight spot;
	spot.kind = VSM::MAP_KIND_SPOT;
	spot.inv_radius = 1.0f / 20.0f;
	spot.map_base = 7;
	spot.flags = VSM::light_flags(VSM::MAP_KIND_SPOT, 1);
	LocalVector<uint64_t> with_map_bias;
	LocalVector<uint64_t> with_view_bias;
	LocalVector<uint64_t> without;
	VSM::mark_local_point(maps.ptr(), table_maps, overflow.ptr(), spot, Vector3(0.0f, 0.0f, 0.0f), 0.001f, 0, false, false, without);
	VSM::mark_local_point(maps.ptr(), table_maps, overflow.ptr(), spot, Vector3(0.0f, 0.0f, 0.0f), 0.001f, 1, false, false, with_view_bias);
	maps[7].lod_bias = 1;
	VSM::mark_local_point(maps.ptr(), table_maps, overflow.ptr(), spot, Vector3(0.0f, 0.0f, 0.0f), 0.001f, 0, false, false, with_map_bias);
	REQUIRE(with_map_bias.size() == 1);
	REQUIRE(without.size() == 1);
	CHECK(with_map_bias[0] == with_view_bias[0]);
	CHECK(with_map_bias[0] != without[0]);
	CHECK(with_map_bias[0] - VSM::ENTRIES_PER_MAP * 7 >= VSM::mip_entry_offset(1));

	// A directional light reads level 0's moving bias for every level.
	const Basis sun = Basis::from_euler(Vector3(Math::deg_to_rad(-90.0f), 0.0f, 0.0f));
	const Vector3 camera(0.3f, 2.0f, 0.7f);
	const Vector2 center(sun.get_column(0).normalized().dot(camera), sun.get_column(1).normalized().dot(camera));
	for (uint32_t level = 0; level < 7; level++) {
		maps[level] = VSM::map_data_clipmap(sun, level, VSM::clipmap_level_origin(center, level), 100.0f);
	}
	const uint32_t sun_flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, 7);
	const Vector3 point(0.3f, 0.0f, 0.7f);
	LocalVector<uint64_t> dir_without;
	LocalVector<uint64_t> dir_view_bias;
	LocalVector<uint64_t> dir_map_bias;
	VSM::mark_directional_point(maps.ptr(), table_maps, overflow.ptr(), 0, sun_flags, point, std::ldexp(1.0f, -10), 0, false, dir_without);
	VSM::mark_directional_point(maps.ptr(), table_maps, overflow.ptr(), 0, sun_flags, point, std::ldexp(1.0f, -10), 1, false, dir_view_bias);
	maps[0].lod_bias = 1;
	VSM::mark_directional_point(maps.ptr(), table_maps, overflow.ptr(), 0, sun_flags, point, std::ldexp(1.0f, -10), 0, false, dir_map_bias);
	REQUIRE(dir_map_bias.size() == dir_view_bias.size());
	REQUIRE(dir_map_bias.size() > 0);
	CHECK(dir_map_bias[0] == dir_view_bias[0]);
	CHECK(dir_map_bias[0] != dir_without[0]);
}

TEST_CASE("[VSM] Frame stats: the frame's views add up; allocated pages come from the last view (#221)") {
	VSM::reset_frame_stats();
	CHECK(VSM::get_frame_stat(VSM::FRAME_STAT_REQUESTED) == 0);
	LocalVector<uint32_t> views;
	views.resize(2 * VSM::STATE_VIEW_END);
	memset(views.ptr(), 0, views.size() * sizeof(uint32_t));
	uint32_t *first = views.ptr();
	uint32_t *second = views.ptr() + VSM::STATE_VIEW_END;
	first[VSM::STATE_REQUESTS] = 100;
	first[VSM::STATE_DIRTY] = 40;
	first[VSM::STATE_OVERFLOW] = 3;
	first[VSM::STATE_KEPT] = 50;
	first[VSM::STATE_NEW] = 40;
	first[VSM::STATE_CACHED] = 10;
	second[VSM::STATE_REQUESTS] = 30;
	second[VSM::STATE_DIRTY] = 5;
	second[VSM::STATE_OVERFLOW] = 0;
	second[VSM::STATE_KEPT] = 120;
	second[VSM::STATE_NEW] = 5;
	second[VSM::STATE_CACHED] = 7;
	second[VSM::STATE_STOLEN] = 3; // Cached pages the assign pass gave to new requests: counted in NEW, not CACHED.
	VSM::publish_frame_stats(views.ptr(), 2);
	CHECK(VSM::get_frame_stat(VSM::FRAME_STAT_REQUESTED) == 130);
	CHECK(VSM::get_frame_stat(VSM::FRAME_STAT_RERENDERED) == 45);
	CHECK(VSM::get_frame_stat(VSM::FRAME_STAT_OVERFLOW) == 3);
	CHECK(VSM::get_frame_stat(VSM::FRAME_STAT_ALLOCATED) == 129);
	// RenderingServer reports them as RENDERING_INFO_VSM_PAGES_* (the test setup's server, on the dummy
	// renderer). The Performance monitors read the same values; tests/vsm/product_surface.gd checks them in a
	// running project, where the Performance singleton exists.
	RenderingServer *rs = RenderingServer::get_singleton();
	REQUIRE(rs != nullptr);
	CHECK(rs->get_rendering_info(RSE::RENDERING_INFO_VSM_PAGES_REQUESTED) == 130);
	CHECK(rs->get_rendering_info(RSE::RENDERING_INFO_VSM_PAGES_ALLOCATED) == 129);
	CHECK(rs->get_rendering_info(RSE::RENDERING_INFO_VSM_PAGES_RERENDERED) == 45);
	CHECK(rs->get_rendering_info(RSE::RENDERING_INFO_VSM_PAGES_OVERFLOW) == 3);
	VSM::publish_frame_stats(nullptr, 0); // Ignored.
	CHECK(VSM::get_frame_stat(VSM::FRAME_STAT_REQUESTED) == 130);
	VSM::reset_frame_stats();
	CHECK(VSM::get_frame_stat(VSM::FRAME_STAT_ALLOCATED) == 0);
}

TEST_CASE("[VSM] Debug draws, rendering info and monitors are appended and stay aligned (#221)") {
	// Appended after the path tracer's debug draw (#167), which landed first.
	CHECK(int(RSE::VIEWPORT_DEBUG_DRAW_VSM_MASK) == int(RSE::VIEWPORT_DEBUG_DRAW_PATH_TRACER) + 1);
	CHECK(int(RSE::VIEWPORT_DEBUG_DRAW_VSM_CLIPMAP) == int(RSE::VIEWPORT_DEBUG_DRAW_VSM_MASK) + 5);
	CHECK(int(Viewport::DEBUG_DRAW_VSM_MASK) == int(RSE::VIEWPORT_DEBUG_DRAW_VSM_MASK));
	CHECK(int(Viewport::DEBUG_DRAW_VSM_MIP) == int(RSE::VIEWPORT_DEBUG_DRAW_VSM_MIP));
	CHECK(int(Viewport::DEBUG_DRAW_VSM_PAGES) == int(RSE::VIEWPORT_DEBUG_DRAW_VSM_PAGES));
	CHECK(int(Viewport::DEBUG_DRAW_VSM_CACHE) == int(RSE::VIEWPORT_DEBUG_DRAW_VSM_CACHE));
	CHECK(int(Viewport::DEBUG_DRAW_VSM_OVERDRAW) == int(RSE::VIEWPORT_DEBUG_DRAW_VSM_OVERDRAW));
	CHECK(int(Viewport::DEBUG_DRAW_VSM_CLIPMAP) == int(RSE::VIEWPORT_DEBUG_DRAW_VSM_CLIPMAP));
	const RSE::ViewportDebugDraw draws[6] = { RSE::VIEWPORT_DEBUG_DRAW_VSM_MASK, RSE::VIEWPORT_DEBUG_DRAW_VSM_MIP, RSE::VIEWPORT_DEBUG_DRAW_VSM_PAGES, RSE::VIEWPORT_DEBUG_DRAW_VSM_CACHE, RSE::VIEWPORT_DEBUG_DRAW_VSM_OVERDRAW, RSE::VIEWPORT_DEBUG_DRAW_VSM_CLIPMAP };
	for (RSE::ViewportDebugDraw draw : draws) {
		// Overlays: the view keeps virtual geometry and is not routed through the legacy path.
		CHECK_FALSE(RendererRD::nextgeo_is_unsupported_debug_draw(draw));
		CHECK_FALSE(RendererRD::nextgeo_is_debug_view(draw));
	}
	CHECK(int(RSE::RENDERING_INFO_VSM_PAGES_ALLOCATED) == int(RSE::RENDERING_INFO_NEXTGI_REFERENCE_SAMPLES) + 1);
	CHECK(int(RSE::RENDERING_INFO_VSM_PAGES_OVERFLOW) == int(RSE::RENDERING_INFO_MAX) - 1);
	CHECK(int(Performance::RENDER_VSM_PAGES_OVERFLOW) == int(Performance::MONITOR_MAX) - 1);
}

TEST_CASE("[VSM] The VSM_OVERDRAW pair pass stays within the dispatch limit at every pair capacity (#221)") {
	// vsm_debug_pages.glsl MODE_PAIRS: 64 threads per group, a grid-stride loop over the pairs. The pair list
	// grows to 1 << 22 pairs (#218), which one thread per pair would dispatch as 65,536 groups; D3D12 and many
	// Vulkan devices take at most 65,535 (LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_X).
	const uint32_t max_pairs = 1u << 22;
	static_assert(VSM::grid_stride_groups(1u << 22, 64, 65535) == 65535);
	CHECK(VSM::grid_stride_groups(0, 64, 65535) == 1);
	CHECK(VSM::grid_stride_groups(1, 64, 65535) == 1);
	CHECK(VSM::grid_stride_groups(64, 64, 65535) == 1);
	CHECK(VSM::grid_stride_groups(65, 64, 65535) == 2);
	CHECK(VSM::grid_stride_groups(max_pairs, 64, 65535) == 65535);
	CHECK(VSM::grid_stride_groups(max_pairs, 64, 0x7FFFFFFF) == 65536);
	CHECK(VSM::grid_stride_groups(max_pairs, 64, 0) == 1);
	CHECK(VSM::grid_stride_groups(100, 0, 65535) == 100);
	// The loop's CPU model: thread t visits t, t + stride, ... below the pair count, so every pair is visited
	// exactly once whatever the cap.
	const uint32_t pair_counts[] = { 0u, 1u, 63u, 64u, 65u, 4096u, 65535u * 64u + 1u, max_pairs };
	const uint32_t limits[] = { 1u, 7u, 65535u, 0x7FFFFFFFu };
	for (uint32_t pairs : pair_counts) {
		for (uint32_t limit : limits) {
			const uint32_t groups = VSM::grid_stride_groups(pairs, 64, limit);
			CHECK(groups >= 1);
			CHECK(groups <= limit);
			const uint64_t stride = uint64_t(groups) * 64u;
			uint64_t visits = 0;
			for (uint64_t t = 0; t < stride && t < pairs; t++) {
				visits += (uint64_t(pairs) - 1u - t) / stride + 1u;
			}
			CHECK(visits == pairs);
		}
	}
}

TEST_CASE("[VSM] The shadow mask pass stays within the dispatch limit at every work count (#319)") {
	// vsm_shadow_mask.glsl takes one work group per (light, 16 x 16 tile) item: 8,160 per full-screen light at
	// 1920 x 1080. The 30 VSM lights in ShadowGallery's main view asked D3D12 for 74,278 groups in one row, past
	// its 65,535 (LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_X), so the pass dispatches an X x Y grid instead.
	static_assert(VSM::flat_groups_x(74278, 65535) == 37139 && VSM::flat_groups_y(74278, 65535) == 2);
	CHECK(VSM::flat_groups_x(73784, 65535) == 36892);
	CHECK(VSM::flat_groups_y(73784, 65535) == 2);
	CHECK(VSM::flat_groups_x(72067, 65535) == 36034);
	CHECK(VSM::flat_groups_y(72067, 65535) == 2);
	// Three full-screen lights at 3840 x 2160: 3 x 240 x 135 tiles.
	CHECK(VSM::flat_groups_x(97200, 65535) == 48600);
	CHECK(VSM::flat_groups_y(97200, 65535) == 2);
	// A device with a large X limit (Vulkan on NVIDIA, Metal) keeps one row.
	CHECK(VSM::flat_groups_x(74278, 0x7FFFFFFF) == 74278);
	CHECK(VSM::flat_groups_y(74278, 0x7FFFFFFF) == 1);
	// An empty list still dispatches 1 x 1, and a zero limit counts as 1.
	CHECK(VSM::flat_groups_x(0, 65535) == 1);
	CHECK(VSM::flat_groups_y(0, 65535) == 1);
	CHECK(VSM::flat_groups_x(5, 0) == 1);
	CHECK(VSM::flat_groups_y(5, 0) == 5);
	// Beyond limit^2 items the rows pass the limit, which the pass refuses (it keeps inline SMRT).
	CHECK(VSM::flat_groups_y(50, 7) == 8);
	// The shader's CPU model: group (x, y) takes item y * X + x and skips it at the item count or more. Every item
	// is taken exactly once, X and Y stay within the limit, and a non-empty list leaves fewer than Y groups idle.
	const uint32_t item_counts[] = { 0u, 1u, 7u, 8u, 48u, 49u, 65535u, 65536u, 72067u, 73784u, 74278u, 1u << 22 };
	const uint32_t limits[] = { 7u, 256u, 65535u, 0x7FFFFFFFu };
	for (uint32_t items : item_counts) {
		for (uint32_t limit : limits) {
			if (uint64_t(items) > uint64_t(limit) * limit) {
				continue;
			}
			const uint32_t groups_x = VSM::flat_groups_x(items, limit);
			const uint32_t groups_y = VSM::flat_groups_y(items, limit);
			CHECK(groups_x >= 1);
			CHECK(groups_y >= 1);
			CHECK(groups_x <= limit);
			CHECK(groups_y <= limit);
			const uint64_t groups = uint64_t(groups_x) * groups_y;
			CHECK(groups >= items);
			if (items > 0) {
				CHECK(groups - items < groups_y);
			} else {
				CHECK(groups == 1);
			}
			LocalVector<uint8_t> taken;
			taken.resize_initialized(items);
			uint64_t skipped = 0;
			bool once = true;
			for (uint32_t gy = 0; gy < groups_y; gy++) {
				for (uint32_t gx = 0; gx < groups_x; gx++) {
					const uint64_t index = uint64_t(gy) * groups_x + gx;
					if (index >= items) {
						skipped++;
						continue;
					}
					once = once && taken[index] == 0;
					taken[index] = 1;
				}
			}
			for (uint32_t i = 0; i < items; i++) {
				once = once && taken[i] == 1;
			}
			CHECK_MESSAGE(once, vformat("items %d, limit %d", items, limit));
			CHECK(skipped == groups - items);
		}
	}
}

} // namespace TestVirtualShadowMaps

using namespace TestVirtualShadowMaps;

TEST_CASE("[VSM] Provisional sizes, the GLSL defines and budget V6") {
	CHECK(VSM::PAGE_SIZE == 64);
	CHECK(VSM::VIRTUAL_SIZE == 4096);
	CHECK(VSM::PAGES_PER_SIDE == 64);
	CHECK(VSM::MIP_COUNT == 7);
	CHECK(VSM::ENTRIES_PER_MAP == 64 * 64 + 32 * 32 + 16 * 16 + 8 * 8 + 4 * 4 + 2 * 2 + 1);
	uint32_t offset = 0;
	for (uint32_t mip = 0; mip < VSM::MIP_COUNT; mip++) {
		CHECK(VSM::mip_entry_offset(mip) == offset);
		offset += (VSM::PAGES_PER_SIDE >> mip) * (VSM::PAGES_PER_SIDE >> mip);
	}
	CHECK(VSM::mip_entry_offset(VSM::MIP_COUNT) == offset);
	CHECK(VSM::MAP_TABLE_BYTES == 5461u * 4u);

	// V6: 64 / 128 / 256 / 512 MiB pools, two R32 layers of 64 x 64 texel pages.
	const uint64_t mib = 1024 * 1024;
	const uint64_t v6_mib[VSM::POOL_QUALITY_MAX] = { 64, 128, 256, 512 };
	const Vector2i grids[VSM::POOL_QUALITY_MAX] = { Vector2i(64, 32), Vector2i(64, 64), Vector2i(128, 64), Vector2i(128, 128) };
	for (uint32_t quality = 0; quality < VSM::POOL_QUALITY_MAX; quality++) {
		const uint32_t pages = VSM::pool_quality_pages(VSM::PoolQuality(quality));
		CHECK(VSM::pool_bytes(pages) == v6_mib[quality] * mib);
		const Vector2i grid = VSM::pool_page_grid(pages);
		CHECK(grid == grids[quality]);
		CHECK(uint32_t(grid.x * grid.y) == pages);
		const uint64_t texture_bytes = uint64_t(grid.x) * VSM::PAGE_SIZE * grid.y * VSM::PAGE_SIZE * VSM::POOL_TEXEL_BYTES * VSM::POOL_LAYERS;
		CHECK(texture_bytes == v6_mib[quality] * mib);
		CHECK(grid.x * int32_t(VSM::PAGE_SIZE) <= 16384);
		CHECK(grid.y * int32_t(VSM::PAGE_SIZE) <= 16384);
	}
	CHECK(VSM::pool_page_grid(3) == Vector2i(2, 2));
	CHECK(VSM::pool_page_grid(512) == Vector2i(32, 16));

	// V6: the page table of 64 lights and a directional light stays within 16 MiB. Omni lights take
	// the most maps, and the directional light takes every clipmap level.
	TestVSMStorage storage;
	for (uint64_t i = 0; i < 64; i++) {
		CHECK(storage.map_allocate(light_rid(i), VSM::MAP_KIND_OMNI) != VSM::MAP_NONE);
	}
	CHECK(storage.map_allocate(light_rid(64), VSM::MAP_KIND_DIRECTIONAL, VSM::CLIPMAP_MAX_LEVELS) != VSM::MAP_NONE);
	CHECK(storage.get_allocated_map_count() == 64 * 6 + 16);
	CHECK(storage.get_table_capacity() == 512);
	CHECK(VSM::table_bytes(storage.get_table_capacity()) == 11184128u);
	CHECK(VSM::table_bytes(storage.get_table_capacity()) <= 16 * mib);

	// The shaders get the sizes from the header, never a copy.
	const String defines = VSM::get_glsl_defines();
	CHECK(defines.contains("#define VSM_PAGE_SIZE 64u\n"));
	CHECK(defines.contains("#define VSM_PAGE_SIZE_SHIFT 6u\n"));
	CHECK(defines.contains("#define VSM_VIRTUAL_SIZE 4096u\n"));
	CHECK(defines.contains("#define VSM_MIP_COUNT 7u\n"));
	CHECK(defines.contains("#define VSM_ENTRIES_PER_MAP 5461u\n"));
	CHECK(defines.contains(vformat("#define VSM_ENTRY_ALLOCATED %du\n", uint32_t(VSM::ENTRY_ALLOCATED))));
	CHECK(defines.contains(vformat("#define VSM_ENTRY_SCROLLED %du\n", uint32_t(VSM::ENTRY_SCROLLED))));
	CHECK(defines.contains("#define VSM_MAP_NONE 4294967295u\n"));
}

TEST_CASE("[VSM] Page-table entries round-trip the page and all eight flags") {
	RandomPCG rng(220);
	const uint32_t all_flags[8] = { VSM::ENTRY_ALLOCATED, VSM::ENTRY_REQUESTED, VSM::ENTRY_DIRTY_STATIC, VSM::ENTRY_DIRTY_DYNAMIC, VSM::ENTRY_COARSE, VSM::ENTRY_UNCACHED, VSM::ENTRY_SCROLLED, VSM::ENTRY_OVERFLOW };
	uint32_t combined = 0;
	for (uint32_t flag : all_flags) {
		CHECK((combined & flag) == 0);
		combined |= flag;
	}
	CHECK(combined == uint32_t(VSM::ENTRY_FLAGS_MASK));
	uint32_t failures = 0;
	for (uint32_t set = 0; set < 256; set++) {
		uint32_t flags = 0;
		for (uint32_t bit = 0; bit < 8; bit++) {
			if (set & (1u << bit)) {
				flags |= all_flags[bit];
			}
		}
		const uint32_t xs[4] = { 0, 4095, rng.rand(4096), rng.rand(4096) };
		const uint32_t ys[4] = { 4095, 0, rng.rand(4096), rng.rand(4096) };
		for (int i = 0; i < 4; i++) {
			const uint32_t entry = VSM::entry_pack(xs[i], ys[i], flags);
			failures += VSM::entry_page_x(entry) != xs[i] ? 1 : 0;
			failures += VSM::entry_page_y(entry) != ys[i] ? 1 : 0;
			failures += VSM::entry_flags(entry) != flags ? 1 : 0;
		}
	}
	CHECK(failures == 0);
	// Coordinates past 12 bits never reach the flags.
	CHECK(VSM::entry_pack(4096 + 7, 4096 + 9, 0) == VSM::entry_pack(7, 9, 0));
	CHECK(VSM::entry_flags(VSM::entry_pack(0xFFFFFFFFu, 0xFFFFFFFFu, 0)) == 0);
}

TEST_CASE("[VSM] Maps of every light kind allocate, persist, free and are reused") {
	TestVSMStorage storage;
	CHECK(VSM::map_kind_map_count(VSM::MAP_KIND_SPOT, 9) == 1);
	CHECK(VSM::map_kind_map_count(VSM::MAP_KIND_OMNI, 9) == 6);
	CHECK(VSM::map_kind_map_count(VSM::MAP_KIND_AREA, 9) == 5);
	CHECK(VSM::map_kind_map_count(VSM::MAP_KIND_DIRECTIONAL, 9) == 9);
	CHECK(VSM::map_kind_map_count(VSM::MAP_KIND_DIRECTIONAL, 0) == 1);
	CHECK(VSM::map_kind_map_count(VSM::MAP_KIND_DIRECTIONAL, 99) == VSM::CLIPMAP_MAX_LEVELS);

	const uint32_t spot = storage.map_allocate(light_rid(1), VSM::MAP_KIND_SPOT);
	const uint32_t omni = storage.map_allocate(light_rid(2), VSM::MAP_KIND_OMNI);
	const uint32_t area = storage.map_allocate(light_rid(3), VSM::MAP_KIND_AREA);
	const uint32_t directional = storage.map_allocate(light_rid(4), VSM::MAP_KIND_DIRECTIONAL, 7);
	CHECK(spot == 0);
	CHECK(omni == 1);
	CHECK(area == 7);
	CHECK(directional == 12);
	CHECK(storage.get_allocated_map_count() == 1 + 6 + 5 + 7);
	CHECK(storage.get_light_count() == 4);
	CHECK(storage.get_table_capacity() == VSM::TABLE_GROWTH_MAPS);
	CHECK(storage.resize_calls == 1);
	CHECK(VSM::light_flags(VSM::MAP_KIND_OMNI, 6) == (2u | (6u << 2)));

	// The same request returns the same maps: caches survive frames.
	CHECK(storage.map_allocate(light_rid(2), VSM::MAP_KIND_OMNI) == omni);
	CHECK(storage.map_allocate(light_rid(4), VSM::MAP_KIND_DIRECTIONAL, 7) == directional);
	CHECK(storage.clear_calls == 0);

	// Freeing clears exactly the light's maps, and the next request reuses them.
	fill_light(storage, light_rid(2), 3);
	fill_light(storage, light_rid(3), 4);
	storage.map_free(light_rid(2));
	CHECK(storage.clear_calls == 1);
	CHECK(storage.cleared_maps == 6);
	for (uint32_t map = omni; map < omni + 6; map++) {
		CHECK(storage.map_entries(map)[0] == 0);
		CHECK(storage.map_entries(map)[VSM::ENTRIES_PER_MAP - 1] == 0);
	}
	CHECK(storage.map_entries(area)[0] != 0);
	CHECK(storage.map_get(light_rid(2)) == nullptr);
	CHECK(storage.map_allocate(light_rid(5), VSM::MAP_KIND_AREA) == omni);
	CHECK(storage.map_allocate(light_rid(6), VSM::MAP_KIND_SPOT) == omni + 5);

	// Another level count moves the light to new maps and clears its old ones.
	storage.map_allocate(light_rid(4), VSM::MAP_KIND_DIRECTIONAL, 9);
	CHECK(storage.cleared_maps == 6 + 7);
	CHECK(storage.map_get(light_rid(4))->count == 9);

	// Freeing an unknown light, or one twice, changes nothing.
	storage.map_free(light_rid(99));
	storage.map_free(light_rid(2));
	CHECK(storage.clear_calls == 2);

	ERR_PRINT_OFF;
	CHECK(storage.map_allocate(RID(), VSM::MAP_KIND_SPOT) == VSM::MAP_NONE);
	CHECK(storage.map_allocate(light_rid(7), VSM::MAP_KIND_MAX) == VSM::MAP_NONE);
	ERR_PRINT_ON;
}

TEST_CASE("[VSM] 10,000 allocate and free cycles leak no map and leave no entry behind") {
	TestVSMStorage storage;
	RandomPCG rng(0x220);
	LocalVector<RID> live;
	uint64_t allocated_maps = 0;
	uint64_t next = 1;
	uint64_t peak_nonzero = 0;
	uint32_t failures = 0;
	for (uint32_t cycle = 0; cycle < 10000; cycle++) {
		if (live.size() < 64 && (live.is_empty() || rng.randf() < 0.5f)) {
			const VSM::MapKind kind = VSM::MapKind(rng.rand(VSM::MAP_KIND_MAX));
			const uint32_t levels = 1 + rng.rand(VSM::CLIPMAP_MAX_LEVELS);
			const RID rid = light_rid(next++);
			if (storage.map_allocate(rid, kind, levels) == VSM::MAP_NONE) {
				failures++;
				continue;
			}
			fill_light(storage, rid, 1 + rng.rand(4095));
			allocated_maps += VSM::map_kind_map_count(kind, levels);
			live.push_back(rid);
		} else {
			const uint32_t index = rng.rand(live.size());
			storage.map_free(live[index]);
			live.remove_at_unordered(index);
		}
		if (cycle % 1000 == 999) {
			peak_nonzero = MAX(peak_nonzero, storage.nonzero_entries());
		}
	}
	CHECK(failures == 0);
	CHECK(peak_nonzero > 0);
	for (const RID &rid : live) {
		storage.map_free(rid);
	}
	CHECK(storage.get_allocated_map_count() == 0);
	CHECK(storage.get_light_count() == 0);
	CHECK(storage.get_free_map_count() == storage.get_table_capacity());
	CHECK(storage.get_free_range_count() == 1);
	CHECK(storage.cleared_maps == allocated_maps);
	CHECK(storage.nonzero_entries() == 0);
	CHECK(storage.get_table_capacity() <= VSM::TABLE_MAX_MAPS);
	MESSAGE(vformat("Maps allocated over the cycles: %d. Page-table capacity: %d maps.", allocated_maps, storage.get_table_capacity()));
}

TEST_CASE("[VSM] The page table grows to its cap and fails cleanly when full") {
	TestVSMStorage storage;
	uint64_t next = 1;
	uint32_t capacity = 0;
	while (true) {
		const uint32_t first = storage.map_allocate(light_rid(next), VSM::MAP_KIND_DIRECTIONAL, VSM::CLIPMAP_MAX_LEVELS);
		if (first == VSM::MAP_NONE) {
			break;
		}
		CHECK(storage.get_table_capacity() % VSM::TABLE_GROWTH_MAPS == 0);
		CHECK(storage.get_table_capacity() >= capacity);
		capacity = storage.get_table_capacity();
		next++;
	}
	CHECK(storage.get_table_capacity() == VSM::TABLE_MAX_MAPS);
	CHECK(storage.get_allocated_map_count() == VSM::TABLE_MAX_MAPS);
	CHECK(storage.get_failed_allocation_count() == 1);
	CHECK(storage.map_get(light_rid(next)) == nullptr);
	CHECK(storage.resize_calls == VSM::TABLE_MAX_MAPS / VSM::TABLE_GROWTH_MAPS);

	// A freed light makes room again.
	storage.map_free(light_rid(3));
	CHECK(storage.map_allocate(light_rid(next), VSM::MAP_KIND_OMNI) == 2 * VSM::CLIPMAP_MAX_LEVELS);
	CHECK(storage.map_allocate(light_rid(next + 1), VSM::MAP_KIND_DIRECTIONAL, VSM::CLIPMAP_MAX_LEVELS) == VSM::MAP_NONE);

	// A failed growth changes nothing either.
	TestVSMStorage failing;
	failing.fail_resize = true;
	CHECK(failing.map_allocate(light_rid(1), VSM::MAP_KIND_SPOT) == VSM::MAP_NONE);
	CHECK(failing.get_table_capacity() == 0);
	CHECK(failing.get_light_count() == 0);
	CHECK(failing.get_failed_allocation_count() == 1);
}

TEST_CASE("[VSM] The CPU model of the page lookup") {
	const uint32_t maps = 3;
	LocalVector<uint32_t> table;
	table.resize(maps * VSM::ENTRIES_PER_MAP);
	for (uint32_t &entry : table) {
		entry = 0;
	}
	// Map 0: page (3, 5) of mip 0 maps physical page (10, 20); page (0, 0) of mip 2 maps (7, 8).
	table[VSM::entry_index(0, 0, 3, 5)] = VSM::entry_pack(10, 20, VSM::ENTRY_ALLOCATED | VSM::ENTRY_DIRTY_STATIC);
	table[VSM::entry_index(0, 2, 0, 0)] = VSM::entry_pack(7, 8, VSM::ENTRY_ALLOCATED);
	// Map 1: only the coarsest mip. Map 2: nothing, and flags without ALLOCATED do not count.
	table[VSM::entry_index(1, VSM::MIP_COUNT - 1, 0, 0)] = VSM::entry_pack(1, 2, VSM::ENTRY_ALLOCATED);
	table[VSM::entry_index(2, 0, 0, 0)] = VSM::entry_pack(5, 5, VSM::ENTRY_REQUESTED | VSM::ENTRY_SCROLLED);

	// A texel inside page (3, 5) at mip 0: texel (3 * 64 + 17, 5 * 64 + 40).
	const Vector2 inside((3 * 64 + 17 + 0.5f) / 4096.0f, (5 * 64 + 40 + 0.5f) / 4096.0f);
	VSM::LookupResult hit = VSM::lookup(table.ptr(), maps, 0, inside, 0);
	CHECK(hit.valid);
	CHECK(hit.mip == 0);
	CHECK(hit.texel_x == 10 * 64 + 17);
	CHECK(hit.texel_y == 20 * 64 + 40);
	CHECK(hit.entry == VSM::entry_pack(10, 20, VSM::ENTRY_ALLOCATED | VSM::ENTRY_DIRTY_STATIC));

	// Page (0, 0) of mip 0 is not resident: mip 1 is not either, mip 2 is. At mip 2 the texel is (3, 6).
	const Vector2 corner(12.5f / 4096.0f, 25.5f / 4096.0f);
	VSM::LookupResult fallback = VSM::lookup(table.ptr(), maps, 0, corner, 0);
	CHECK(fallback.valid);
	CHECK(fallback.mip == 2);
	CHECK(fallback.texel_x == 7 * 64 + 3);
	CHECK(fallback.texel_y == 8 * 64 + 6);
	CHECK_FALSE(VSM::lookup(table.ptr(), maps, 0, corner, 0, false).valid);
	CHECK(VSM::lookup(table.ptr(), maps, 0, corner, 2, false).valid);

	// Map 1 falls back to its single coarsest page from any mip; the texel is uv * 64.
	VSM::LookupResult coarse = VSM::lookup(table.ptr(), maps, 1, Vector2(0.5f, 0.25f), 0);
	CHECK(coarse.valid);
	CHECK(coarse.mip == VSM::MIP_COUNT - 1);
	CHECK(coarse.texel_x == 1 * 64 + 32);
	CHECK(coarse.texel_y == 2 * 64 + 16);

	// Nothing resident: invalid, mip MIP_COUNT.
	VSM::LookupResult miss = VSM::lookup(table.ptr(), maps, 2, Vector2(0.001f, 0.001f), 0);
	CHECK_FALSE(miss.valid);
	CHECK(miss.mip == VSM::MIP_COUNT);
	CHECK(miss.entry == 0);
	CHECK(miss.texel_x == 0);

	// uv clamps to [0, 1] and 1.0 is the last texel; mips past the last clamp to it.
	CHECK(VSM::lookup(table.ptr(), maps, 1, Vector2(1.0f, 1.0f), 0).texel_x == 1 * 64 + 63);
	CHECK(VSM::lookup(table.ptr(), maps, 1, Vector2(7.0f, -3.0f), 0).texel_x == 1 * 64 + 63);
	CHECK(VSM::lookup(table.ptr(), maps, 1, Vector2(7.0f, -3.0f), 0).texel_y == 2 * 64);
	CHECK(VSM::lookup(table.ptr(), maps, 1, Vector2(0.5f, 0.5f), 99).mip == VSM::MIP_COUNT - 1);

	// A light without maps, a map past the table and a table told to end before the map all miss,
	// without reading the table, as on the GPU.
	CHECK_FALSE(VSM::lookup(table.ptr(), maps, maps, Vector2(), 0).valid);
	CHECK_FALSE(VSM::lookup(table.ptr(), maps, VSM::MAP_NONE, Vector2(0.5f, 0.25f), 0).valid);
	CHECK(VSM::lookup(table.ptr(), maps, VSM::MAP_NONE, Vector2(0.5f, 0.25f), 0).mip == VSM::MIP_COUNT);
	CHECK(VSM::lookup(table.ptr(), 2, 1, Vector2(0.5f, 0.25f), 0).valid);
	CHECK_FALSE(VSM::lookup(table.ptr(), 1, 1, Vector2(0.5f, 0.25f), 0).valid);

	// vsm_light_map(): a light's level or face, never past its count, never from MAP_NONE.
	const uint32_t omni_flags = VSM::light_flags(VSM::MAP_KIND_OMNI, 6);
	CHECK(VSM::light_map(40, omni_flags, 0) == 40);
	CHECK(VSM::light_map(40, omni_flags, 5) == 45);
	CHECK(VSM::light_map(40, omni_flags, 6) == VSM::MAP_NONE);
	CHECK(VSM::light_map(VSM::MAP_NONE, omni_flags, 0) == VSM::MAP_NONE);
	CHECK(VSM::light_map(VSM::MAP_NONE, omni_flags, 1) == VSM::MAP_NONE); // Not map 0.
	CHECK(VSM::light_map(7, 0, 0) == VSM::MAP_NONE); // vsm_flags 0: a light without maps.
	CHECK(VSM::light_map(3, VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, 16), 15) == 18);

	// A page marked ENTRY_SCROLLED (wrapped unrendered clipmap slot or cleared dirty page whose
	// rasterization was deferred/overflowed) is skipped so shading falls back to a coarser valid mip.
	table[VSM::entry_index(0, 0, 0, 0)] = VSM::entry_pack(3, 7, VSM::ENTRY_ALLOCATED | VSM::ENTRY_SCROLLED);
	VSM::LookupResult scrolled_fallback = VSM::lookup(table.ptr(), maps, 0, corner, 0);
	CHECK(scrolled_fallback.valid);
	CHECK(scrolled_fallback.mip == 2);
	CHECK(scrolled_fallback.texel_x == 7 * 64 + 3);
	CHECK(scrolled_fallback.texel_y == 8 * 64 + 6);
	CHECK_FALSE(VSM::lookup(table.ptr(), maps, 0, corner, 0, false).valid);

	// Against a reference written with division instead of shifts, on random tables and queries
	// (including allocated entries marked ENTRY_SCROLLED).
	RandomPCG rng(65536);
	for (uint32_t &entry : table) {
		if (rng.randf() < 0.3f) {
			const uint32_t flags = VSM::ENTRY_ALLOCATED | (rng.randf() < 0.25f ? uint32_t(VSM::ENTRY_SCROLLED) : 0u);
			entry = VSM::entry_pack(rng.rand(4096), rng.rand(4096), flags);
		} else {
			entry = rng.randf() < 0.5f ? uint32_t(VSM::ENTRY_REQUESTED) : 0u;
		}
	}
	uint32_t failures = 0;
	uint32_t fallbacks = 0;
	for (uint32_t q = 0; q < 65536; q++) {
		const uint32_t map = rng.rand(maps);
		const Vector2 uv(-0.1f + 1.2f * rng.randf(), -0.1f + 1.2f * rng.randf());
		const uint32_t mip = rng.rand(VSM::MIP_COUNT + 1);
		const VSM::LookupResult result = VSM::lookup(table.ptr(), maps, map, uv, mip);
		VSM::LookupResult reference;
		for (uint32_t m = MIN(mip, VSM::MIP_COUNT - 1); m < VSM::MIP_COUNT; m++) {
			const uint32_t size = VSM::VIRTUAL_SIZE / (1u << m);
			const uint32_t tx = MIN(uint32_t(CLAMP(double(uv.x), 0.0, 1.0) * size), size - 1);
			const uint32_t ty = MIN(uint32_t(CLAMP(double(uv.y), 0.0, 1.0) * size), size - 1);
			const uint32_t pages = VSM::PAGES_PER_SIDE / (1u << m);
			const uint32_t entry = table[map * VSM::ENTRIES_PER_MAP + VSM::mip_entry_offset(m) + (ty / VSM::PAGE_SIZE) * pages + tx / VSM::PAGE_SIZE];
			if ((entry & (VSM::ENTRY_ALLOCATED | VSM::ENTRY_SCROLLED)) == VSM::ENTRY_ALLOCATED) {
				reference.valid = true;
				reference.mip = m;
				reference.entry = entry;
				reference.texel_x = VSM::entry_page_x(entry) * VSM::PAGE_SIZE + tx % VSM::PAGE_SIZE;
				reference.texel_y = VSM::entry_page_y(entry) * VSM::PAGE_SIZE + ty % VSM::PAGE_SIZE;
				break;
			}
		}
		failures += (result.valid != reference.valid || result.mip != reference.mip || result.entry != reference.entry || result.texel_x != reference.texel_x || result.texel_y != reference.texel_y) ? 1 : 0;
		fallbacks += (result.valid && result.mip > MIN(mip, VSM::MIP_COUNT - 1)) ? 1 : 0;
	}
	CHECK(failures == 0);
	CHECK(fallbacks > 0);
}

TEST_CASE("[VSM] Clipmap lookups fall back only inside each mip's window") {
	const uint32_t maps = 2;
	LocalVector<uint32_t> table;
	table.resize(maps * VSM::ENTRIES_PER_MAP);
	for (uint32_t &entry : table) {
		entry = 0;
	}
	// A level whose window moved one page right of the centered origin: mip 0 holds absolute pages
	// [-31, 33), mip 1 starts at floor(-31 / 2) = -16 and holds [-16, 16), so its slot 16 holds
	// absolute mip 1 page -16, the level's near edge.
	const Vector2i origin(-31, -32);
	const uint32_t near_entry = VSM::entry_pack(9, 4, VSM::ENTRY_ALLOCATED);
	table[VSM::entry_index(0, 1, 16, 0)] = near_entry;
	// The near edge, absolute mip 0 page -31: not resident at mip 0, so mip 1's page -16 answers.
	const Vector2i near_texel(-31 * 64 + 10, 5);
	VSM::LookupResult near_result = VSM::lookup_clipmap(table.ptr(), maps, 0, origin, near_texel, 0);
	CHECK(near_result.valid);
	CHECK(near_result.mip == 1);
	CHECK(near_result.entry == near_entry);
	CHECK(near_result.texel_x == 9 * 64 + 37); // floor(-1974 / 2) = -987, which is 37 modulo 64.
	CHECK(near_result.texel_y == 4 * 64 + 2);
	// The far edge, absolute mip 0 page 32: inside the level, but its mip 1 page 16 is outside the
	// mip 1 window and shares slot 16 with page -16, 4 m away. The clipmap lookup misses; the plain
	// lookup on the wrapped texel would return the near edge's texel.
	const Vector2i far_texel(32 * 64 + 10, 5);
	CHECK_FALSE(VSM::lookup_clipmap(table.ptr(), maps, 0, origin, far_texel, 0).valid);
	const Vector2 far_uv((float(far_texel.x & 4095) + 0.5f) / 4096.0f, (float(far_texel.y & 4095) + 0.5f) / 4096.0f);
	CHECK(VSM::lookup(table.ptr(), maps, 0, far_uv, 0).valid);
	// Outside the level, or with no map, it misses too.
	CHECK_FALSE(VSM::lookup_clipmap(table.ptr(), maps, 0, origin, Vector2i(33 * 64, 5), 1).valid);
	CHECK_FALSE(VSM::lookup_clipmap(table.ptr(), maps, 0, origin, Vector2i(-31 * 64 - 1, 5), 1).valid);
	CHECK_FALSE(VSM::lookup_clipmap(table.ptr(), maps, VSM::MAP_NONE, origin, near_texel, 0).valid);
	CHECK_FALSE(VSM::lookup_clipmap(table.ptr(), maps, maps, origin, near_texel, 0).valid);
	// An origin 63 modulo 64: the single mip 6 page covers the window's first column only.
	table[VSM::entry_index(1, VSM::MIP_COUNT - 1, 0, 0)] = VSM::entry_pack(2, 3, VSM::ENTRY_ALLOCATED);
	const Vector2i origin63(63, -64);
	CHECK(VSM::lookup_clipmap(table.ptr(), maps, 1, origin63, Vector2i(63 * 64 + 7, -64 * 64), 0).valid);
	CHECK_FALSE(VSM::lookup_clipmap(table.ptr(), maps, 1, origin63, Vector2i(64 * 64 + 7, -64 * 64), 0).valid);
	CHECK(VSM::lookup(table.ptr(), maps, 1, Vector2((float((64 * 64 + 7) & 4095) + 0.5f) / 4096.0f, 0.0f), 0).valid);

	// Deferred/scrolled mip 0 entry in clipmap level 0 is skipped, falling back to mip 1 (or the
	// next coarser clipmap level via clipmap_sample_level() when no coarser mip in level 0 is valid).
	const uint32_t near_mip0_idx = VSM::entry_index(0, 0, uint32_t(near_texel.x & 4095) >> VSM::PAGE_SIZE_SHIFT, uint32_t(near_texel.y & 4095) >> VSM::PAGE_SIZE_SHIFT);
	table[near_mip0_idx] = VSM::entry_pack(12, 13, VSM::ENTRY_ALLOCATED | VSM::ENTRY_SCROLLED);
	VSM::LookupResult clip_scrolled_mip = VSM::lookup_clipmap(table.ptr(), maps, 0, origin, near_texel, 0);
	CHECK(clip_scrolled_mip.valid);
	CHECK(clip_scrolled_mip.mip == 1);
	CHECK(clip_scrolled_mip.entry == near_entry);
	table[VSM::entry_index(0, 1, 16, 0)] = near_entry | VSM::ENTRY_SCROLLED;
	CHECK_FALSE(VSM::lookup_clipmap(table.ptr(), maps, 0, origin, near_texel, 0).valid);
	{
		VSM::MapData clip_maps[2];
		const Basis sun = Basis::from_euler(Vector3(Math::deg_to_rad(-45.0f), 0.0f, 0.0f));
		clip_maps[0] = VSM::map_data_clipmap(sun, 0, origin, 100.0f);
		clip_maps[1] = VSM::map_data_clipmap(sun, 1, Vector2i(-32, -32), 100.0f);
		const Vector2i l1_texel = VSM::clipmap_level_texel(near_texel, 1);
		const uint32_t l1_entry = VSM::entry_pack(14, 15, VSM::ENTRY_ALLOCATED);
		table[VSM::entry_index(1, 0, uint32_t(l1_texel.x & 4095) >> VSM::PAGE_SIZE_SHIFT, uint32_t(l1_texel.y & 4095) >> VSM::PAGE_SIZE_SHIFT)] = l1_entry;
		uint32_t found_level = 99u;
		const VSM::LookupResult level_fallback = VSM::clipmap_sample_level(table.ptr(), maps, clip_maps, 0, 2, near_texel, 0, 0, found_level);
		CHECK(level_fallback.valid);
		CHECK_EQ(found_level, 1u);
		CHECK_EQ(level_fallback.entry, l1_entry);
	}

	// Against a reference written with floor division on absolute pages, which also tries every
	// coarser mip after one outside its window (the model stops there: none is inside again).
	RandomPCG rng(0x220c);
	for (uint32_t &entry : table) {
		if (rng.randf() < 0.3f) {
			const uint32_t flags = VSM::ENTRY_ALLOCATED | (rng.randf() < 0.25f ? uint32_t(VSM::ENTRY_SCROLLED) : 0u);
			entry = VSM::entry_pack(rng.rand(4096), rng.rand(4096), flags);
		} else {
			entry = 0u;
		}
	}
	auto floor_div = [](int64_t p_value, int64_t p_divisor) {
		return int64_t(Math::floor(double(p_value) / double(p_divisor)));
	};
	uint32_t failures = 0;
	uint32_t window_stops = 0;
	uint32_t fallbacks = 0;
	for (uint32_t q = 0; q < 65536; q++) {
		const uint32_t map = rng.rand(maps);
		Vector2i o;
		Vector2i texel;
		for (int axis = 0; axis < 2; axis++) {
			o[axis] = rng.rand(4) == 0 ? 64 * (int32_t(rng.rand(9)) - 4) + 63 : int32_t(rng.rand(1001)) - 500;
			texel[axis] = o[axis] * 64 + int32_t(rng.rand(4096 + 256)) - 128;
		}
		const uint32_t mip = rng.rand(VSM::MIP_COUNT + 1);
		const VSM::LookupResult result = VSM::lookup_clipmap(table.ptr(), maps, map, o, texel, mip);
		VSM::LookupResult reference;
		const bool inside = floor_div(texel.x, 64) >= o.x && floor_div(texel.x, 64) < o.x + 64 && floor_div(texel.y, 64) >= o.y && floor_div(texel.y, 64) < o.y + 64;
		for (uint32_t m = MIN(mip, VSM::MIP_COUNT - 1); inside && m < VSM::MIP_COUNT; m++) {
			const int64_t pages = int64_t(VSM::PAGES_PER_SIDE >> m);
			const int64_t page_x = floor_div(texel.x, int64_t(64) << m);
			const int64_t page_y = floor_div(texel.y, int64_t(64) << m);
			const int64_t start_x = floor_div(o.x, int64_t(1) << m);
			const int64_t start_y = floor_div(o.y, int64_t(1) << m);
			if (page_x < start_x || page_x >= start_x + pages || page_y < start_y || page_y >= start_y + pages) {
				continue;
			}
			const uint32_t entry = table[map * VSM::ENTRIES_PER_MAP + VSM::mip_entry_offset(m) + uint32_t(Math::posmod(page_y, pages) * pages + Math::posmod(page_x, pages))];
			if ((entry & (VSM::ENTRY_ALLOCATED | VSM::ENTRY_SCROLLED)) == VSM::ENTRY_ALLOCATED) {
				reference.valid = true;
				reference.mip = m;
				reference.entry = entry;
				reference.texel_x = VSM::entry_page_x(entry) * 64 + uint32_t(Math::posmod(floor_div(texel.x, int64_t(1) << m), int64_t(64)));
				reference.texel_y = VSM::entry_page_y(entry) * 64 + uint32_t(Math::posmod(floor_div(texel.y, int64_t(1) << m), int64_t(64)));
				break;
			}
		}
		failures += (result.valid != reference.valid || result.mip != reference.mip || result.entry != reference.entry || result.texel_x != reference.texel_x || result.texel_y != reference.texel_y) ? 1 : 0;
		fallbacks += (result.valid && result.mip > MIN(mip, VSM::MIP_COUNT - 1)) ? 1 : 0;
		const Vector2 uv((float(texel.x & 4095) + 0.5f) / 4096.0f, (float(texel.y & 4095) + 0.5f) / 4096.0f);
		const VSM::LookupResult wrapped = VSM::lookup(table.ptr(), maps, map, uv, mip);
		window_stops += (wrapped.valid != result.valid || wrapped.entry != result.entry || wrapped.mip != result.mip) ? 1 : 0;
	}
	CHECK(failures == 0);
	CHECK(fallbacks > 0);
	CHECK(window_stops > 0);
}

TEST_CASE("[VSM] Clipmap levels cover the max distance and origins snap to whole pages") {
	CHECK(VSM::clipmap_level_extent(0) == doctest::Approx(4.0));
	CHECK(VSM::clipmap_level_extent(5) == doctest::Approx(128.0));
	CHECK(VSM::clipmap_page_world_size(0) == doctest::Approx(0.0625));
	// The default directional max distance of 100 m: the 7th level (256 m) reaches 124 m.
	CHECK(VSM::clipmap_level_count(100.0f) == 7);
	CHECK(VSM::clipmap_level_count(0.0f) == 1);
	CHECK(VSM::clipmap_level_count(1.0f) == 1);
	CHECK(VSM::clipmap_level_count(1.95f) == 2);
	CHECK(VSM::clipmap_level_count(1e9f) == VSM::CLIPMAP_MAX_LEVELS);
	for (uint32_t count = 1; count < VSM::CLIPMAP_MAX_LEVELS; count++) {
		const float reach = VSM::clipmap_level_extent(count - 1) * 0.5f - VSM::clipmap_page_world_size(count - 1);
		CHECK(VSM::clipmap_level_count(reach) == count);
		CHECK(VSM::clipmap_level_count(reach * 1.01f) == count + 1);
	}

	// The window is centered on the camera's page.
	CHECK(VSM::clipmap_level_origin(Vector2(0.0f, 0.0f), 0) == Vector2i(-32, -32));
	CHECK(VSM::clipmap_level_origin(Vector2(0.0624f, 0.0f), 0) == Vector2i(-32, -32));
	CHECK(VSM::clipmap_level_origin(Vector2(0.0626f, 0.0f), 0) == Vector2i(-31, -32));
	CHECK(VSM::clipmap_level_origin(Vector2(-0.01f, 0.0f), 0) == Vector2i(-33, -32));
	CHECK(VSM::clipmap_level_origin(Vector2(10.0f, -10.0f), 3) == Vector2i(20 - 32, -20 - 32));

	// Mip origins are floor divisions, also below zero.
	CHECK(VSM::clipmap_mip_origin(Vector2i(5, -5), 0) == Vector2i(5, -5));
	CHECK(VSM::clipmap_mip_origin(Vector2i(5, -5), 1) == Vector2i(2, -3));
	CHECK(VSM::clipmap_mip_origin(Vector2i(-1, -64), 6) == Vector2i(-1, -1));
	CHECK(VSM::clipmap_mip_origin(Vector2i(-65, 64), 6) == Vector2i(-2, 1));
}

TEST_CASE("[VSM] Clipmap scroll offsets match a page-ownership model at every mip") {
	// One page right: column 0 of mip 0 wraps; mip 1 does not move until the origin crosses 2.
	VSM::ClipmapScroll scroll = VSM::clipmap_scroll(Vector2i(0, 0), Vector2i(1, 0));
	CHECK(scroll.any);
	CHECK(scroll.mips[0].col_start == 0);
	CHECK(scroll.mips[0].col_count == 1);
	CHECK(scroll.mips[0].row_count == 0);
	CHECK(scroll.mips[1].col_count == 0);
	scroll = VSM::clipmap_scroll(Vector2i(1, 0), Vector2i(2, 0));
	CHECK(scroll.mips[1].col_start == 0);
	CHECK(scroll.mips[1].col_count == 1);
	// One page left from -1: page -2 enters, into slot 62.
	scroll = VSM::clipmap_scroll(Vector2i(-1, 0), Vector2i(-2, 0));
	CHECK(scroll.mips[0].col_start == 62);
	CHECK(scroll.mips[0].col_count == 1);
	CHECK(scroll.mips[1].col_count == 0);
	scroll = VSM::clipmap_scroll(Vector2i(-2, 0), Vector2i(-3, 0));
	CHECK(scroll.mips[1].col_start == 30);
	CHECK(scroll.mips[1].col_count == 1);
	// A whole level or more: every slot.
	scroll = VSM::clipmap_scroll(Vector2i(0, 0), Vector2i(0, -64));
	CHECK(scroll.mips[0].row_count == 64);
	CHECK(scroll.mips[VSM::MIP_COUNT - 1].row_count == 1);
	CHECK_FALSE(VSM::clipmap_scroll(Vector2i(7, -9), Vector2i(7, -9)).any);

	// Random walks with negative origins and steps past a whole level. A slot changes when the
	// absolute page it holds (the one in the mip's window congruent to it) changes.
	RandomPCG rng(3);
	Vector2i origin(-40, 17);
	uint32_t mismatches = 0;
	uint32_t moved_slots = 0;
	for (int step = 0; step < 400; step++) {
		const Vector2i next = origin + Vector2i(int32_t(rng.rand(141)) - 70, int32_t(rng.rand(141)) - 70);
		scroll = VSM::clipmap_scroll(origin, next);
		for (uint32_t mip = 0; mip < VSM::MIP_COUNT; mip++) {
			const int32_t pages = int32_t(VSM::PAGES_PER_SIDE >> mip);
			const Vector2i from = VSM::clipmap_mip_origin(origin, mip);
			const Vector2i to = VSM::clipmap_mip_origin(next, mip);
			for (int32_t y = 0; y < pages; y++) {
				for (int32_t x = 0; x < pages; x++) {
					bool changed = false;
					const int32_t slot[2] = { x, y };
					for (int axis = 0; axis < 2; axis++) {
						// The page in [start, start + pages) congruent to the slot.
						const int64_t old_page = from[axis] + Math::posmod(int64_t(slot[axis]) - from[axis], int64_t(pages));
						const int64_t new_page = to[axis] + Math::posmod(int64_t(slot[axis]) - to[axis], int64_t(pages));
						changed = changed || old_page != new_page;
					}
					moved_slots += changed ? 1 : 0;
					mismatches += changed != VSM::clipmap_scroll_hits(scroll, mip, uint32_t(x), uint32_t(y)) ? 1 : 0;
				}
			}
		}
		origin = next;
	}
	CHECK(mismatches == 0);
	CHECK(moved_slots > 0);

	// The CPU scroll marks allocated entries only, and keeps their pages.
	LocalVector<uint32_t> entries;
	entries.resize(VSM::ENTRIES_PER_MAP);
	for (uint32_t i = 0; i < entries.size(); i++) {
		entries[i] = (i % 3) ? VSM::entry_pack(i % 4096, 9, VSM::ENTRY_ALLOCATED) : 0;
	}
	scroll = VSM::clipmap_scroll(Vector2i(0, 0), Vector2i(3, 0));
	const uint32_t marked = VSM::clipmap_apply_scroll(entries.ptr(), scroll);
	uint32_t expected = 0;
	for (uint32_t mip = 0; mip < VSM::MIP_COUNT; mip++) {
		const uint32_t pages = VSM::PAGES_PER_SIDE >> mip;
		for (uint32_t y = 0; y < pages; y++) {
			for (uint32_t x = 0; x < pages; x++) {
				const uint32_t i = VSM::mip_entry_offset(mip) + y * pages + x;
				const bool hit = VSM::clipmap_scroll_hits(scroll, mip, x, y);
				if (i % 3) {
					expected += hit ? 1 : 0;
					CHECK(VSM::entry_page_x(entries[i]) == i % 4096);
					CHECK(((entries[i] & VSM::ENTRY_SCROLLED) != 0) == hit);
				} else {
					CHECK(entries[i] == 0);
				}
			}
		}
	}
	CHECK(marked == expected);
	CHECK(marked > 0);

	// GodotNext: vsm_partial_pages (#336). New ground is plain scrolled: a partly rendered entry the scroll hits keeps
	// its page and loses the partial marker, one it misses stays partial, and an entry without a page keeps the pool's
	// overflow flag.
	LocalVector<uint32_t> partial;
	partial.resize(VSM::ENTRIES_PER_MAP);
	memset(partial.ptr(), 0, partial.size() * sizeof(uint32_t));
	scroll = VSM::clipmap_scroll(Vector2i(0, 0), Vector2i(1, 0)); // Column 0 of mip 0 wraps.
	const uint32_t hit = VSM::mip_entry_offset(0) + 5 * VSM::PAGES_PER_SIDE;
	const uint32_t missed = hit + 1;
	const uint32_t no_page = hit + VSM::PAGES_PER_SIDE;
	partial[hit] = VSM::entry_pack(7, 3, VSM::ENTRY_ALLOCATED | VSM::ENTRY_PARTIAL_FLAGS);
	partial[missed] = VSM::entry_pack(8, 3, VSM::ENTRY_ALLOCATED | VSM::ENTRY_PARTIAL_FLAGS);
	partial[no_page] = VSM::ENTRY_REQUESTED | VSM::ENTRY_OVERFLOW;
	CHECK(VSM::entry_is_partial(partial[hit]));
	CHECK(VSM::clipmap_scroll_hits(scroll, 0, 0, 5));
	CHECK_FALSE(VSM::clipmap_scroll_hits(scroll, 0, 1, 5));
	CHECK(VSM::clipmap_apply_scroll(partial.ptr(), scroll) == 1);
	CHECK(partial[hit] == VSM::entry_pack(7, 3, VSM::ENTRY_ALLOCATED | VSM::ENTRY_SCROLLED));
	CHECK_FALSE(VSM::entry_is_partial(partial[hit]));
	CHECK(partial[missed] == VSM::entry_pack(8, 3, VSM::ENTRY_ALLOCATED | VSM::ENTRY_PARTIAL_FLAGS));
	CHECK(partial[no_page] == uint32_t(VSM::ENTRY_REQUESTED | VSM::ENTRY_OVERFLOW));
}

TEST_CASE("[VSM] Directional lights allocate their levels and scroll only the pages that wrap") {
	TestVSMStorage storage;
	const RID sun = light_rid(1);
	const Basis basis;
	const uint32_t first = storage.directional_update(sun, basis, Vector3(0, 0, 0), 100.0f);
	REQUIRE(first != VSM::MAP_NONE);
	CHECK(storage.map_get(sun)->count == 7);
	CHECK(storage.map_get(sun)->kind == VSM::MAP_KIND_DIRECTIONAL);
	CHECK(storage.scroll_calls == 0);
	for (uint32_t level = 0; level < 7; level++) {
		CHECK(storage.get_clipmap_origin(sun, level) == Vector2i(-32, -32));
	}
	CHECK(storage.get_clipmap_center(sun) == Vector2());
	fill_light(storage, sun, 11);

	// Still: nothing scrolls. One level-0 page along the light's X: only level 0 scrolls, one column.
	storage.directional_update(sun, basis, Vector3(0.01f, 0, 0), 100.0f);
	CHECK(storage.scroll_calls == 0);
	CHECK(storage.get_clipmap_center(sun) == Vector2(0.01f, 0.0f)); // The levels' borders follow the camera at once.
	storage.directional_update(sun, basis, Vector3(0.07f, 0, -3.0f), 100.0f);
	CHECK(storage.scroll_calls == 1);
	CHECK(storage.scrolled_maps[0] == first);
	CHECK(storage.get_clipmap_origin(sun, 0) == Vector2i(-31, -32));
	CHECK(storage.get_clipmap_origin(sun, 1) == Vector2i(-32, -32));
	// Moving along the light direction (Z) moves nothing.
	uint32_t scrolled = 0;
	for (uint32_t i = 0; i < VSM::ENTRIES_PER_MAP; i++) {
		scrolled += (storage.map_entries(first)[i] & VSM::ENTRY_SCROLLED) ? 1 : 0;
	}
	VSM::ClipmapScroll expected_scroll = VSM::clipmap_scroll(Vector2i(-32, -32), Vector2i(-31, -32));
	uint32_t expected = 0;
	for (uint32_t mip = 0; mip < VSM::MIP_COUNT; mip++) {
		const uint32_t pages = VSM::PAGES_PER_SIDE >> mip;
		for (uint32_t y = 0; y < pages; y++) {
			for (uint32_t x = 0; x < pages; x++) {
				expected += VSM::clipmap_scroll_hits(expected_scroll, mip, x, y) ? 1 : 0;
			}
		}
	}
	CHECK(scrolled == expected);
	CHECK(scrolled == 64);
	CHECK((storage.map_entries(first + 1)[0] & VSM::ENTRY_SCROLLED) == 0);

	// A turned light re-renders every level.
	storage.directional_update(sun, Basis(Vector3(0, 1, 0), 0.1f), Vector3(0.07f, 0, -3.0f), 100.0f);
	CHECK(storage.scroll_calls == 1 + 7);

	// A shorter max distance takes fewer levels: new maps, the old ones cleared.
	const uint64_t cleared = storage.cleared_maps;
	storage.directional_update(sun, basis, Vector3(), 10.0f);
	CHECK(storage.map_get(sun)->count == VSM::clipmap_level_count(10.0f));
	CHECK(storage.cleared_maps == cleared + 7);
	CHECK(storage.scroll_calls == 8);
}

TEST_CASE("[VSM] The pool is reallocated only when its size changes") {
	TestVSMStorage storage;
	CHECK(storage.pool_create(2048));
	CHECK(storage.pool_calls == 1);
	CHECK(storage.last_pool_pages == 2048);
	CHECK(storage.pool_create(2048));
	CHECK(storage.pool_calls == 1);
	CHECK(storage.get_pool_reallocation_count() == 1);
	CHECK(storage.pool_create(16384));
	CHECK(storage.pool_calls == 2);
	CHECK(storage.get_pool_page_count() == 16384);
	storage.pool_free();
	CHECK(storage.pool_calls == 3);
	CHECK(storage.last_pool_pages == 0);
	CHECK(storage.get_pool_page_count() == 0);
	ERR_PRINT_OFF;
	CHECK_FALSE(storage.pool_create(0));
	CHECK_FALSE(storage.pool_create(VSM::POOL_MAX_PAGES + 1));
	ERR_PRINT_ON;
	CHECK(storage.pool_calls == 3);
}

TEST_CASE("[VSM] A failed pool resize keeps the previous pool") {
	TestVSMStorage storage;
	CHECK(storage.pool_create(8192));
	storage.fail_pool = true;
	ERR_PRINT_OFF;
	CHECK_FALSE(storage.pool_create(16384));
	ERR_PRINT_ON;
	CHECK(storage.get_pool_page_count() == 8192);
	CHECK(storage.last_pool_pages == 8192);
	CHECK(storage.get_pool_reallocation_count() == 1);
	// The page count still describes the pool the hook kept, so asking for it again is no change.
	CHECK(storage.pool_create(8192));
	CHECK(storage.pool_calls == 2);
	storage.fail_pool = false;
	CHECK(storage.pool_create(16384));
	CHECK(storage.get_pool_page_count() == 16384);
	CHECK(storage.last_pool_pages == 16384);
	CHECK(storage.get_pool_reallocation_count() == 2);
}

TEST_CASE("[VSM] Stale lights make room before the page table grows") {
	// A light drawn in the frame before stays; one drawn in neither this frame nor the one before
	// is evicted for a light that does not fit, before the table grows.
	{
		TestVSMStorage storage;
		storage.set_frame(1);
		const RID stale = light_rid(1);
		const uint32_t stale_first = storage.map_allocate(stale, VSM::MAP_KIND_OMNI);
		fill_light(storage, stale, 5);
		storage.set_frame(2);
		for (uint64_t i = 0; i < 21; i++) {
			CHECK(storage.map_allocate(light_rid(100 + i), VSM::MAP_KIND_OMNI) != VSM::MAP_NONE);
		}
		CHECK(storage.get_table_capacity() == 2 * VSM::TABLE_GROWTH_MAPS);
		CHECK(storage.map_get(stale) != nullptr);
		CHECK(storage.get_evicted_light_count() == 0);

		storage.set_frame(3);
		for (uint64_t i = 0; i < 20; i++) {
			storage.map_allocate(light_rid(100 + i), VSM::MAP_KIND_OMNI);
		}
		CHECK(storage.map_touch(light_rid(120)) != nullptr); // A reflection probe's view.
		for (uint64_t i = 0; i < 20; i++) {
			CHECK(storage.map_allocate(light_rid(200 + i), VSM::MAP_KIND_OMNI) != VSM::MAP_NONE);
		}
		CHECK(storage.get_evicted_light_count() == 0);
		const uint64_t cleared = storage.cleared_maps;
		CHECK(storage.map_allocate(light_rid(300), VSM::MAP_KIND_OMNI) == stale_first);
		CHECK(storage.get_evicted_light_count() == 1);
		CHECK(storage.get_evicted_map_count() == 6);
		CHECK(storage.cleared_maps == cleared + 6);
		CHECK(storage.map_get(stale) == nullptr);
		CHECK(storage.map_get(light_rid(120)) != nullptr);
		CHECK(storage.get_table_capacity() == 2 * VSM::TABLE_GROWTH_MAPS);
		CHECK(storage.get_failed_allocation_count() == 0);
	}

	// 200 shadowed omni lights and a directional light with every level, 64 of the omni lights in
	// view at a time: the view slides by 8 lights a frame. The table stays at the 512 maps of V6's
	// 64 lights, and a light in every frame keeps its maps.
	{
		TestVSMStorage storage;
		const RID sun = light_rid(0);
		uint32_t sun_first = VSM::MAP_NONE;
		uint32_t peak_capacity = 0;
		uint32_t failures = 0;
		for (uint64_t frame = 1; frame <= 400; frame++) {
			storage.set_frame(frame);
			const uint32_t first = storage.map_allocate(sun, VSM::MAP_KIND_DIRECTIONAL, VSM::CLIPMAP_MAX_LEVELS);
			if (frame == 1) {
				sun_first = first;
			}
			failures += first != sun_first ? 1 : 0;
			const uint64_t start = (frame * 8) % 200;
			for (uint64_t i = 0; i < 64; i++) {
				failures += storage.map_allocate(light_rid(1 + (start + i) % 200), VSM::MAP_KIND_OMNI) == VSM::MAP_NONE ? 1 : 0;
			}
			peak_capacity = MAX(peak_capacity, storage.get_table_capacity());
		}
		CHECK(failures == 0);
		CHECK(storage.get_failed_allocation_count() == 0);
		CHECK(peak_capacity == 512);
		CHECK(VSM::table_bytes(peak_capacity) <= 16 * 1024 * 1024);
		CHECK(storage.get_evicted_light_count() > 0);
		CHECK(storage.get_allocated_map_count() <= storage.get_table_capacity());
	}

	// 1,064 distinct omni lights over time, never freed, 64 in view at a time: past the 682 that
	// would fill the 4096-map cap, every light in view still gets its maps.
	{
		TestVSMStorage storage;
		uint32_t failures = 0;
		for (uint64_t frame = 1; frame <= 126; frame++) {
			storage.set_frame(frame);
			for (uint64_t i = 0; i < 64; i++) {
				failures += storage.map_allocate(light_rid(1 + (frame - 1) * 8 + i), VSM::MAP_KIND_OMNI) == VSM::MAP_NONE ? 1 : 0;
			}
		}
		CHECK(failures == 0);
		CHECK(storage.get_failed_allocation_count() == 0);
		CHECK(storage.get_table_capacity() == 4 * VSM::TABLE_GROWTH_MAPS);
		CHECK(storage.get_evicted_light_count() + storage.get_light_count() == 1 + 125 * 8 + 63);
	}
}

TEST_CASE("[VSM] Reversed-Z R32_UINT depth encoding preserves strict order and round-trips (#218)") {
	// Strictly sorted ascending depths (nearer first, including negative directional light-space depths):
	// packed uint32 values must be strictly descending so R32_UINT imageAtomicMax selects the nearest occluder.
	const float ordered_depths[] = {
		-10000.0f, -250.5f, -12.25f, -1.0f, -0.001f, -1.0e-6f,
		0.0f,
		1.0e-6f, 0.001f, 0.05f, 1.0f, 3.5f, 42.125f, 1000.0f, 65536.0f, 1.0e6f
	};
	const uint32_t count = sizeof(ordered_depths) / sizeof(ordered_depths[0]);
	uint32_t prev_packed = 0xFFFFFFFFu;
	for (uint32_t i = 0; i < count; i++) {
		const float d = ordered_depths[i];
		const uint32_t p = VSM::depth_pack(d);
		CHECK(p > 0u);
		CHECK(p < 0xFFFFFFFFu);
		CHECK(p < prev_packed);
		const float u = VSM::depth_unpack(p);
		if (d == 0.0f) {
			CHECK(u == 0.0f);
		} else {
			CHECK(u == d);
		}
		prev_packed = p;
	}
	// -0.0f and +0.0f map to the same canonical value.
	CHECK(VSM::depth_pack(-0.0f) == VSM::depth_pack(0.0f));

	// Cleared pool texels hold 0u, which unpacks to +INF and loses against every valid depth.
	const float empty_depth = VSM::depth_unpack(0u);
	CHECK(std::isinf(empty_depth));
	CHECK(empty_depth > 0.0f);

	// NaN is rejected to 0u; +/-INF stay strictly inside (0u, 0xFFFFFFFFu) so 0xFFFFFFFFu stays reserved for #277 sinks.
	CHECK(VSM::depth_pack(std::nanf("")) == 0u);
	const uint32_t pos_inf = VSM::depth_pack(float(Math::INF));
	const uint32_t neg_inf = VSM::depth_pack(-float(Math::INF));
	CHECK(pos_inf > 0u);
	CHECK(pos_inf < neg_inf);
	CHECK(neg_inf < 0xFFFFFFFFu);

	// Random finite round-trip and monotonicity fuzz.
	RandomPCG rng(21801);
	uint32_t order_failures = 0;
	uint32_t roundtrip_failures = 0;
	for (uint32_t i = 0; i < 2000; i++) {
		const float a = (rng.randf() * 2.0f - 1.0f) * 5000.0f;
		const float b = (rng.randf() * 2.0f - 1.0f) * 5000.0f;
		const uint32_t pa = VSM::depth_pack(a);
		const uint32_t pb = VSM::depth_pack(b);
		if (VSM::depth_unpack(pa) != (a == 0.0f ? 0.0f : a)) {
			roundtrip_failures++;
		}
		if (a < b && !(pa > pb)) {
			order_failures++;
		} else if (a > b && !(pa < pb)) {
			order_failures++;
		}
	}
	CHECK(roundtrip_failures == 0);
	CHECK(order_failures == 0);
}

TEST_CASE("[VSM] Sub-instance AABB construction handles 3D/2D MultiMesh, particle trails and inactive sentinels (#218)") {
	const AABB unit_box(Vector3(-0.5f, -1.0f, -0.25f), Vector3(1.0f, 2.0f, 0.5f));
	// Parent model transform: translate by (10, 20, -5), scale X by 2.
	const float model[12] = {
		2.0f, 0.0f, 0.0f, 10.0f,
		0.0f, 1.0f, 0.0f, 20.0f,
		0.0f, 0.0f, 1.0f, -5.0f
	};

	// 1. 3D MultiMesh with stride = 5 vec4s (transform + color + custom) and motion-vector current_offset = 1.
	{
		float buf[3 * 5 * 4] = {};
		// Slot 0 (skipped by current_offset = 1): zero scale.
		// Slot 1 (sub_index = 0 at current_offset = 1): translate local by (3, -2, 4).
		float *slot1 = buf + 1 * 20;
		slot1[0] = 1.0f;
		slot1[3] = 3.0f;
		slot1[5] = 1.0f;
		slot1[7] = -2.0f;
		slot1[10] = 1.0f;
		slot1[11] = 4.0f;

		AABB world;
		CHECK(VSM::sub_instance_box(model, buf, 0, 1, 5, false, 1, unit_box, 0.25f, world));
		// Sub-space X is [2.5, 3.5] -> model X is [15.0, 17.0], plus 0.25 margin -> [14.75, 17.25].
		// Sub-space Y is [-3.0, -1.0] -> model Y is [17.0, 19.0], plus 0.25 margin -> [16.75, 19.25].
		// Sub-space Z is [3.75, 4.25] -> model Z is [-1.25, -0.75], plus 0.25 margin -> [-1.5, -0.5].
		CHECK(world.position.is_equal_approx(Vector3(14.75f, 16.75f, -1.5f)));
		CHECK(world.size.is_equal_approx(Vector3(2.5f, 2.5f, 1.0f)));

		// Slot 2 has zero transform -> rejected cleanly.
		AABB rejected;
		CHECK_FALSE(VSM::sub_instance_box(model, buf, 1, 1, 5, false, 1, unit_box, 0.0f, rejected));
	}

	// 2. 2D MultiMesh (format_2d = true, stride = 2 vec4s): implicit Z row (0, 0, 1, 0).
	{
		const float identity_model[12] = {
			1.0f, 0.0f, 0.0f, 0.0f,
			0.0f, 1.0f, 0.0f, 0.0f,
			0.0f, 0.0f, 1.0f, 0.0f
		};
		const float buf2d[8] = {
			1.0f, 0.0f, 0.0f, 5.0f,
			0.0f, 2.0f, 0.0f, -3.0f
		};
		AABB world2d;
		CHECK(VSM::sub_instance_box(identity_model, buf2d, 0, 0, 2, true, 1, unit_box, 0.0f, world2d));
		CHECK(world2d.position.is_equal_approx(Vector3(4.5f, -5.0f, -0.25f)));
		CHECK(world2d.size.is_equal_approx(Vector3(1.0f, 4.0f, 0.5f)));
	}

	// 3. Inactive GPUParticles3D (-INF diagonal sentinel from particles_copy.glsl) and trailed particles.
	{
		const float identity_model[12] = {
			1.0f, 0.0f, 0.0f, 0.0f,
			0.0f, 1.0f, 0.0f, 0.0f,
			0.0f, 0.0f, 1.0f, 0.0f
		};
		const float neg_inf = -float(Math::INF);
		// Trail of 3 steps for particle 0: step 0 inactive (-INF), step 1 at x = -2, step 2 at x = +4;
		// particle 1: all 3 steps inactive (-INF).
		float trail_buf[2 * 3 * 20] = {};
		auto set_inactive = [&](float *p_seg) {
			p_seg[0] = neg_inf;
			p_seg[5] = neg_inf;
			p_seg[10] = neg_inf;
		};
		set_inactive(trail_buf + 0 * 20);
		float *seg1 = trail_buf + 1 * 20;
		seg1[0] = 1.0f;
		seg1[3] = -2.0f;
		seg1[5] = 1.0f;
		seg1[10] = 1.0f;
		float *seg2 = trail_buf + 2 * 20;
		seg2[0] = 1.0f;
		seg2[3] = 4.0f;
		seg2[5] = 1.0f;
		seg2[10] = 1.0f;
		set_inactive(trail_buf + 3 * 20);
		set_inactive(trail_buf + 4 * 20);
		set_inactive(trail_buf + 5 * 20);

		AABB trail_world;
		CHECK(VSM::sub_instance_box(identity_model, trail_buf, 0, 0, 5, false, 3, unit_box, 0.0f, trail_world));
		CHECK(trail_world.position.is_equal_approx(Vector3(-2.5f, -1.0f, -0.25f)));
		CHECK(trail_world.size.is_equal_approx(Vector3(7.0f, 2.0f, 0.5f)));

		AABB inactive_world;
		CHECK_FALSE(VSM::sub_instance_box(identity_model, trail_buf, 1, 0, 5, false, 3, unit_box, 0.0f, inactive_world));
	}
}

TEST_CASE("[VSM] Per-page box culling handles toroidal clipmaps, perspective faces, dirty layers and small-caster culling (#218)") {
	// 1. Directional clipmap level 2 (extent 16 m, page 0.25 m at mip 0, 0.5 m at mip 1) with odd negative origin (-3, 5).
	{
		const Basis sun_basis; // Light looks down -Z, light-plane X = +X, Y = +Y.
		const Vector2i origin(-3, 5);
		VSM::MapData maps[2];
		maps[0] = VSM::map_data_clipmap(sun_basis, 2, origin, 200.0f);
		maps[1] = VSM::MapData();

		// At mip 1 (32x32 slots): mip_origin = floor((-3, 5) / 2) = (-2, 2).
		// Absolute mip-1 page (-1, 3) wraps to slot ((-1) & 31, 3 & 31) = (31, 3), covering world X [-0.5, 0.0), Y [1.5, 2.0).
		// Notice absolute mip-1 page (31, 3) (world X [15.5, 16.0)) would ALSO wrap to slot (31, 3), so a box at X = 15.7
		// outside the clipmap window must NOT match slot (31, 3)!
		VSM::DirtyPageRecord dirty[3];
		dirty[0] = { 0u, 1u | (31u << 8u) | (3u << 16u), VSM::entry_pack(0, 0, 0), VSM::ENTRY_DIRTY_STATIC };
		dirty[1] = { 0u, 1u | (31u << 8u) | (3u << 16u), VSM::entry_pack(1, 0, 0), VSM::ENTRY_DIRTY_DYNAMIC };
		dirty[2] = { 0u, 4u | (3u << 8u) | (0u << 16u), VSM::entry_pack(2, 0, 0), VSM::ENTRY_DIRTY_STATIC | VSM::ENTRY_DIRTY_DYNAMIC };
		// Mip 4 (4x4 slots): mip_origin = floor((-3, 5) / 16) = (-1, 0). Abs page (-1, 0) -> slot (3, 0), world X [-4, 0), Y [0, 4).
		const uint32_t counts[2] = { 3u, 0u };
		const uint32_t offsets[2] = { 0u, 0u };
		const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, 1);

		LocalVector<uint32_t> hits;
		uint32_t small_culled = 0;
		const AABB inside_box(Vector3(-0.3f, 1.6f, -2.0f), Vector3(0.1f, 0.1f, 0.1f));

		// Static caster (extent 0.1 m): mip 1 texel = (16/4096)*2 = 0.0078125 m (passes 1-texel threshold -> hits dirty[0]);
		// mip 4 texel = (16/4096)*16 = 0.0625 m (0.1 >= 0.0625 -> also hits dirty[2]); skips dynamic-only dirty[1]!
		VSM::cull_box_dirty_pages(maps, 2, counts, offsets, dirty, 3, 0, flags, inside_box, false, 1.0f, hits, small_culled);
		CHECK(hits.size() == 2);
		CHECK(hits[0] == 0u);
		CHECK(hits[1] == 2u);
		CHECK(small_culled == 0u);

		// Dynamic caster: skips static-only dirty[0], hits dirty[1] and dirty[2].
		VSM::cull_box_dirty_pages(maps, 2, counts, offsets, dirty, 3, 0, flags, inside_box, true, 1.0f, hits, small_culled);
		CHECK(hits.size() == 2);
		CHECK(hits[0] == 1u);
		CHECK(hits[1] == 2u);

		// Tiny caster (extent 0.02 m): passes mip 1 (0.02 >= 0.0078125) -> hits dirty[0], culled on mip 4 (0.02 < 0.0625) -> small_culled == 1!
		const AABB tiny_box(Vector3(-0.3f, 1.6f, -2.0f), Vector3(0.02f, 0.02f, 0.02f));
		VSM::cull_box_dirty_pages(maps, 2, counts, offsets, dirty, 3, 0, flags, tiny_box, false, 1.0f, hits, small_culled);
		CHECK(hits.size() == 1);
		CHECK(hits[0] == 0u);
		CHECK(small_culled == 1u);

		// Disabling the threshold (min_texels = 0) keeps mip 4 as well.
		VSM::cull_box_dirty_pages(maps, 2, counts, offsets, dirty, 3, 0, flags, tiny_box, false, 0.0f, hits, small_culled);
		CHECK(hits.size() == 2);
		CHECK(small_culled == 0u);

		// Wrapped alias outside the toroidal window at X = 15.7 must NOT match!
		const AABB wrapped_outside(Vector3(15.65f, 1.6f, -2.0f), Vector3(0.1f, 0.1f, 0.1f));
		VSM::cull_box_dirty_pages(maps, 2, counts, offsets, dirty, 3, 0, flags, wrapped_outside, false, 1.0f, hits, small_culled);
		CHECK(hits.is_empty());
	}

	// 2. Perspective spot/area faces: 6-plane frustum, near-plane straddle, conservative closest-w small-caster check.
	{
		const Transform3D spot_xform; // Origin, looking down -Z, 45 deg half-angle, range 20 m.
		VSM::MapData spot_map = VSM::map_data_face(VSM::MAP_KIND_SPOT, 0, spot_xform, 20.0f, 45.0f);
		// Center page at mip 0 is (32, 32), covering UV [0.5, 0.5 + 1/64).
		VSM::DirtyPageRecord dirty[2];
		dirty[0] = { 0u, 0u | (32u << 8u) | (32u << 16u), VSM::entry_pack(0, 0, 0), VSM::ENTRY_DIRTY_STATIC };
		dirty[1] = { 0u, 0u | (5u << 8u) | (5u << 16u), VSM::entry_pack(1, 0, 0), VSM::ENTRY_DIRTY_STATIC };
		const uint32_t counts[1] = { 2u };
		const uint32_t offsets[1] = { 0u };
		const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_SPOT, 1);

		LocalVector<uint32_t> hits;
		uint32_t small_culled = 0;

		// Behind the light (z > 0 -> w < 0 < near_w): rejected.
		VSM::cull_box_dirty_pages(&spot_map, 1, counts, offsets, dirty, 2, 0, flags, AABB(Vector3(-0.5f, -0.5f, 1.0f), Vector3(1.0f, 1.0f, 1.0f)), false, 1.0f, hits, small_culled);
		CHECK(hits.is_empty());

		// Beyond range (z = -25 -> w = 25 > 20): rejected.
		VSM::cull_box_dirty_pages(&spot_map, 1, counts, offsets, dirty, 2, 0, flags, AABB(Vector3(-0.5f, -0.5f, -26.0f), Vector3(1.0f, 1.0f, 1.0f)), false, 1.0f, hits, small_culled);
		CHECK(hits.is_empty());

		// Straddling the near plane (z in [-0.5, +0.5], so min_w = -0.5 <= near_w <= max_w = +0.5): conservatively touches all dirty pages in the face!
		VSM::cull_box_dirty_pages(&spot_map, 1, counts, offsets, dirty, 2, 0, flags, AABB(Vector3(-0.2f, -0.2f, -0.5f), Vector3(0.4f, 0.4f, 1.0f)), false, 1.0f, hits, small_culled);
		CHECK(hits.size() == 2);

		// Small-caster check at w = 16 m (mip 0 texel = (2 / 4096) * 16 = 0.0078125 m): a 0.002 m speck is culled!
		VSM::cull_box_dirty_pages(&spot_map, 1, counts, offsets, dirty, 2, 0, flags, AABB(Vector3(0.001f, 0.001f, -16.002f), Vector3(0.002f, 0.002f, 0.002f)), false, 1.0f, hits, small_culled);
		CHECK(hits.is_empty());
		CHECK(small_culled == 1u);
	}
}

TEST_CASE("[VSM] Dirty-page mask walk matches brute-force box culling over random boxes, directional wrap, and local faces (#317)") {
	auto same_dirty_set = [](const LocalVector<uint32_t> &p_a, const LocalVector<uint32_t> &p_b) -> bool {
		if (p_a.size() != p_b.size()) {
			return false;
		}
		LocalVector<uint32_t> sa(p_a);
		LocalVector<uint32_t> sb(p_b);
		sa.sort();
		sb.sort();
		for (uint32_t i = 0u; i < sa.size(); i++) {
			if (sa[i] != sb[i]) {
				return false;
			}
		}
		return true;
	};

	// 1. X-bitmask edge cases: single bit, word-31/32 crossing, toroidal wrap, full width, mips 0..6.
	{
		uint32_t m0 = 0u;
		uint32_t m1 = 0u;
		VSM::dirty_mask_x_masks(64u, 0u, 63u, m0, m1);
		CHECK_EQ(m0, 0xFFFFFFFFu);
		CHECK_EQ(m1, 0xFFFFFFFFu);

		VSM::dirty_mask_x_masks(64u, 31u, 32u, m0, m1);
		CHECK_EQ(m0, 1u << 31u);
		CHECK_EQ(m1, 1u);

		VSM::dirty_mask_x_masks(64u, 63u, 0u, m0, m1);
		CHECK_EQ(m0, 1u);
		CHECK_EQ(m1, 1u << 31u);

		VSM::dirty_mask_x_masks(64u, 10u, 9u, m0, m1);
		CHECK_EQ(m0, 0xFFFFFFFFu);
		CHECK_EQ(m1, 0xFFFFFFFFu);

		VSM::dirty_mask_x_masks(64u, 32u, 31u, m0, m1);
		CHECK_EQ(m0, 0xFFFFFFFFu);
		CHECK_EQ(m1, 0xFFFFFFFFu);

		VSM::dirty_mask_x_masks(32u, 30u, 2u, m0, m1);
		CHECK_EQ(m0, (0x3u << 30u) | 0x7u);
		CHECK_EQ(m1, 0u);

		VSM::dirty_mask_x_masks(16u, 14u, 1u, m0, m1);
		CHECK_EQ(m0, (0x3u << 14u) | 0x3u);
		CHECK_EQ(m1, 0u);

		VSM::dirty_mask_x_masks(1u, 0u, 0u, m0, m1);
		CHECK_EQ(m0, 1u);
		CHECK_EQ(m1, 0u);
	}

	// 2. Build a mixed table: 4 directional clipmap levels (negative odd origins) + 1 spot + 6 omni + 5 area maps = 16 maps.
	constexpr uint32_t TABLE_MAPS = 16u;
	constexpr uint32_t POOL_PAGES = 4096u;
	const uint32_t grid_width = uint32_t(VSM::pool_page_grid(POOL_PAGES).x);
	VSM::MapData maps[TABLE_MAPS];
	const Basis sun_basis = Basis::from_euler(Vector3(Math::deg_to_rad(-52.0f), Math::deg_to_rad(31.0f), 0.0f));
	const Vector2i dir_origins[4] = { Vector2i(-31, 63), Vector2i(-17, -33), Vector2i(61, -7), Vector2i(-3, 5) };
	for (uint32_t lvl = 0u; lvl < 4u; lvl++) {
		maps[lvl] = VSM::map_data_clipmap(sun_basis, lvl, dir_origins[lvl], 150.0f);
	}
	const Transform3D spot_xf(Basis::from_euler(Vector3(Math::deg_to_rad(-65.0f), Math::deg_to_rad(15.0f), 0.0f)), Vector3(1.2f, 5.5f, -0.8f));
	maps[4] = VSM::map_data_face(VSM::MAP_KIND_SPOT, 0u, spot_xf, 18.0f, 38.0f);
	const Transform3D omni_xf(Basis(), Vector3(-2.4f, 3.1f, 1.7f));
	for (uint32_t f = 0u; f < 6u; f++) {
		maps[5 + f] = VSM::map_data_face(VSM::MAP_KIND_OMNI, f, omni_xf, 14.0f, 0.0f);
	}
	const Transform3D area_xf(Basis::from_euler(Vector3(Math::deg_to_rad(-40.0f), Math::deg_to_rad(-25.0f), 0.0f)), Vector3(0.5f, 4.0f, 2.5f));
	for (uint32_t f = 0u; f < 5u; f++) {
		maps[11 + f] = VSM::map_data_face(VSM::MAP_KIND_AREA, f, area_xf, 16.0f, 0.0f);
	}

	// Populate unique dirty pages across all mips (0..6) of all maps (leaving map 2 and map 7 empty).
	RandomPCG rng(0x317B0C01ull);
	LocalVector<VSM::DirtyPageRecord> dirty;
	uint32_t counts[TABLE_MAPS] = {};
	uint32_t offsets[TABLE_MAPS] = {};
	uint32_t compact_maps[TABLE_MAPS] = {};
	uint32_t next_phys = 0u;
	LocalVector<uint8_t> used_entry;
	used_entry.resize(TABLE_MAPS * VSM::ENTRIES_PER_MAP);
	memset(used_entry.ptr(), 0, used_entry.size());

	LocalVector<VSM::DirtyPageRecord> per_map_dirty[TABLE_MAPS];
	for (uint32_t m = 0u; m < TABLE_MAPS; m++) {
		if (m == 2u || m == 7u) {
			continue; // Deliberately empty maps to test compact dirty-map skipping.
		}
		const uint32_t target = (m < 4u) ? 90u : 45u;
		uint32_t added = 0u;
		for (uint32_t attempt = 0u; attempt < target * 4u && added < target && next_phys < POOL_PAGES; attempt++) {
			const uint32_t mip = rng.rand(VSM::MIP_COUNT);
			const uint32_t side = VSM::PAGES_PER_SIDE >> mip;
			const uint32_t sx = rng.rand(side);
			const uint32_t sy = rng.rand(side);
			const uint32_t entry_idx = VSM::entry_index(m, mip, sx, sy);
			if (used_entry[entry_idx] != 0u) {
				continue;
			}
			used_entry[entry_idx] = 1u;
			const uint32_t layer_pick = rng.rand(3u);
			const uint32_t dflags = layer_pick == 0u ? VSM::ENTRY_DIRTY_STATIC : (layer_pick == 1u ? VSM::ENTRY_DIRTY_DYNAMIC : (VSM::ENTRY_DIRTY_STATIC | VSM::ENTRY_DIRTY_DYNAMIC));
			const uint32_t p = next_phys++;
			VSM::DirtyPageRecord rec;
			rec.map = m;
			rec.packed_page = mip | (sx << 8u) | (sy << 16u);
			rec.phys_entry = VSM::entry_pack(p % grid_width, p / grid_width, 0u);
			rec.flags = dflags;
			per_map_dirty[m].push_back(rec);
			added++;
		}
		counts[m] = added;
	}

	uint32_t dir_pages = 0u;
	uint32_t local_pages = 0u;
	uint32_t dir_maps = 0u;
	uint32_t local_maps = 0u;
	VSM::build_compact_dirty_maps(maps, TABLE_MAPS, counts, offsets, compact_maps, dir_pages, local_pages, dir_maps, local_maps);
	CHECK_EQ(dir_maps, 3u); // Directional maps coarsest-first: 3, 1, 0.
	CHECK_EQ(local_maps, 11u); // Maps 4..6, 8..15.
	CHECK_EQ(compact_maps[0], 3u);
	CHECK_EQ(compact_maps[1], 1u);
	CHECK_EQ(compact_maps[2], 0u);
	dirty.resize(dir_pages + local_pages);
	for (uint32_t m = 0u; m < TABLE_MAPS; m++) {
		for (uint32_t i = 0u; i < per_map_dirty[m].size(); i++) {
			dirty[offsets[m] + i] = per_map_dirty[m][i];
		}
	}
	CHECK_EQ(dir_pages + local_pages, dirty.size());

	LocalVector<uint32_t> page_table;
	page_table.resize(TABLE_MAPS * VSM::ENTRIES_PER_MAP);
	memset(page_table.ptr(), 0, page_table.size() * sizeof(uint32_t));
	LocalVector<uint32_t> dirty_mask;
	dirty_mask.resize(TABLE_MAPS * VSM::DIRTY_MASK_WORDS_PER_MAP);
	LocalVector<uint32_t> dirty_index;
	dirty_index.resize(POOL_PAGES);
	memset(dirty_index.ptr(), 0xFF, dirty_index.size() * sizeof(uint32_t));
	VSM::build_dirty_mask_and_index(dirty.ptr(), dirty.size(), TABLE_MAPS, POOL_PAGES, grid_width, page_table.ptr(), dirty_mask.ptr(), dirty_index.ptr());

	struct LightSpec {
		uint32_t map_base;
		uint32_t flags;
		Vector3 center;
		float span;
	};
	const LightSpec lights[4] = {
		{ 0u, VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, 4u), Vector3(0.0f, 0.0f, 0.0f), 14.0f },
		{ 4u, VSM::light_flags(VSM::MAP_KIND_SPOT, 1u), spot_xf.origin + Vector3(0.0f, -3.5f, 0.0f), 8.0f },
		{ 5u, VSM::light_flags(VSM::MAP_KIND_OMNI, 6u), omni_xf.origin, 10.0f },
		{ 11u, VSM::light_flags(VSM::MAP_KIND_AREA, 5u), area_xf.origin + Vector3(0.0f, -3.0f, 0.0f), 10.0f },
	};

	uint64_t total_matched_pairs = 0u;
	uint64_t total_small_culled = 0u;
	LocalVector<uint32_t> brute_hits;
	LocalVector<uint32_t> forced_hits;
	LocalVector<uint32_t> adaptive_hits;

	for (uint32_t l = 0u; l < 4u; l++) {
		for (uint32_t i = 0u; i < 120u; i++) {
			// Include tiny boxes, medium boxes, huge wrap-spanning boxes, and boxes straddling local light origins.
			Vector3 pos;
			Vector3 size;
			if (i < 10u) {
				// Straddle light origin / clipmap seam.
				pos = lights[l].center + Vector3(rng.random(-0.5f, 0.5f), rng.random(-0.5f, 0.5f), rng.random(-0.5f, 0.5f));
				size = Vector3(rng.random(0.5f, 2.5f), rng.random(0.5f, 2.5f), rng.random(0.5f, 2.5f));
			} else if (i < 25u) {
				// Huge box spanning toroidal boundaries or multiple cube faces.
				pos = lights[l].center + Vector3(rng.random(-12.0f, 4.0f), rng.random(-12.0f, 4.0f), rng.random(-12.0f, 4.0f));
				size = Vector3(rng.random(4.0f, 16.0f), rng.random(4.0f, 16.0f), rng.random(4.0f, 16.0f));
			} else {
				const float s = lights[l].span;
				pos = lights[l].center + Vector3(rng.random(-s, s), rng.random(-s, s), rng.random(-s, s));
				const float max_dim = (i % 5u == 0u) ? 0.08f : 3.0f;
				size = Vector3(rng.random(0.005f, max_dim), rng.random(0.005f, max_dim), rng.random(0.005f, max_dim));
			}
			const AABB box(pos, size);
			const bool is_dyn = (i & 1u) != 0u;
			const float min_tex = (i % 3u == 0u) ? 0.0f : 1.0f;
			const float df_start = (l == 0u && (i % 7u == 0u)) ? 6.0f : 0.0f;

			uint32_t brute_small = 0u;
			uint32_t forced_small = 0u;
			uint32_t adaptive_small = 0u;
			uint32_t brute_df = 0u;
			uint32_t forced_df = 0u;
			uint32_t adaptive_df = 0u;

			VSM::cull_box_dirty_pages(maps, TABLE_MAPS, counts, offsets, dirty.ptr(), dirty.size(), lights[l].map_base, lights[l].flags, box, is_dyn, min_tex, brute_hits, brute_small, Vector3(), df_start, &brute_df);
			VSM::cull_box_dirty_pages_masked(maps, TABLE_MAPS, counts, offsets, dirty.ptr(), dirty.size(), page_table.ptr(), dirty_mask.ptr(), dirty_index.ptr(), POOL_PAGES, grid_width, lights[l].map_base, lights[l].flags, box, is_dyn, min_tex, forced_hits, forced_small, Vector3(), df_start, &forced_df, true);
			VSM::cull_box_dirty_pages_masked(maps, TABLE_MAPS, counts, offsets, dirty.ptr(), dirty.size(), page_table.ptr(), dirty_mask.ptr(), dirty_index.ptr(), POOL_PAGES, grid_width, lights[l].map_base, lights[l].flags, box, is_dyn, min_tex, adaptive_hits, adaptive_small, Vector3(), df_start, &adaptive_df, false);

			REQUIRE(same_dirty_set(brute_hits, forced_hits));
			REQUIRE_EQ(brute_small, forced_small);
			REQUIRE_EQ(brute_df, forced_df);
			REQUIRE(same_dirty_set(brute_hits, adaptive_hits));
			REQUIRE_EQ(brute_small, adaptive_small);
			REQUIRE_EQ(brute_df, adaptive_df);
			total_matched_pairs += brute_hits.size();
			total_small_culled += brute_small;
		}
	}
	CHECK(total_matched_pairs > 500u);
	CHECK(total_small_culled > 0u);
}

TEST_CASE("[VSM] SceneShaderForwardClustered VSM shader group layout and pair capacity (#218)") {
	using Shader = RendererSceneRenderImplementation::SceneShaderForwardClustered;
	using Version = Shader::ShaderVersion;

	CHECK(int(Version::SHADER_VERSION_VSM_COUNT) == 2);
	CHECK(int(Version::SHADER_VERSION_VSM_DEPTH_UBERSHADER) == int(Version::SHADER_VERSION_VSM_DEPTH) + 1);
	// The VSM block follows the Stage B RR block, and the AVBOIT pre-pass block (#295) follows it, so
	// every VSM variant has a vertex input mask and no other variant shares its index.
	CHECK(int(Version::SHADER_VERSION_VSM_BASE) == int(Version::SHADER_VERSION_VISIBILITY_RESOLVE_RR_GUIDES_BASE) + int(Version::SHADER_VERSION_VISIBILITY_RESOLVE_RR_GUIDES_COUNT));
	CHECK(int(Version::SHADER_VERSION_AVBOIT_BASE) == int(Version::SHADER_VERSION_VSM_BASE) + int(Version::SHADER_VERSION_VSM_COUNT));
	CHECK(int(Shader::ShaderData::VERTEX_INPUT_MASKS_SIZE) >= int(Version::SHADER_VERSION_VSM_BASE) + int(Version::SHADER_VERSION_VSM_COUNT));

	CHECK(VSM::raster_pair_capacity(0) == VSM::RASTER_PAIR_LIST_MIN);
	CHECK(VSM::raster_pair_capacity(2048) == VSM::RASTER_PAIR_LIST_MIN);
	CHECK(VSM::raster_pair_capacity(8192) == 8192u * 64u);
	CHECK(VSM::raster_pair_capacity(16384) == 16384u * 64u);
}

TEST_CASE("[VSM] Billboard sub-instance boxes hold the mesh turned any way about the instance origin (#218)") {
	// A 1 m quad off its origin (as an offset QuadMesh), flat in Z like QuadMesh's AABB.
	const AABB quad(Vector3(-0.3f, -0.6f, 0.0f), Vector3(1.0f, 1.0f, 0.0f));
	CHECK(VSM::view_facing_reach(quad) == doctest::Approx(0.7f + 0.6f));
	const float model[12] = {
		1.0f, 0.0f, 0.0f, 2.0f,
		0.0f, 1.0f, 0.0f, 0.0f,
		0.0f, 0.0f, 1.0f, -1.0f
	};
	// One instance at (3, 1, 0) in the model, scaled by 0.5 on X and 2.5 on Y.
	const float inst[12] = {
		0.5f, 0.0f, 0.0f, 3.0f,
		0.0f, 2.5f, 0.0f, 1.0f,
		0.0f, 0.0f, 1.0f, 0.0f
	};
	AABB flat;
	CHECK(VSM::sub_instance_box(model, inst, 0, 0, 3, false, 1, quad, 0.0f, flat));
	CHECK(flat.size.z == doctest::Approx(0.0f));
	AABB facing;
	CHECK(VSM::sub_instance_box(model, inst, 0, 0, 3, false, 1, quad, 0.0f, facing, true, VSM::view_facing_reach(quad)));
	CHECK(facing.encloses(flat));
	const Vector3 origin(5.0f, 1.0f, -1.0f);
	const float longest = 2.5f; // Keep Scale scales by MODEL_MATRIX's axis lengths; otherwise by 1.
	RandomPCG rng(218);
	uint32_t outside = 0;
	for (int i = 0; i < 2000; i++) {
		// A random unit basis: orthonormal (BILLBOARD_ENABLED, BILLBOARD_PARTICLES) or, every third one,
		// unit axes that are not orthogonal (BILLBOARD_FIXED_Y under a rolled camera).
		Basis basis(Vector3(rng.randf() * 2.0f - 1.0f, rng.randf() * 2.0f - 1.0f, rng.randf() * 2.0f - 1.0f).normalized(), rng.randf() * Math::TAU);
		if (i % 3 == 0) {
			basis = Basis(Vector3(rng.randf() - 0.5f, rng.randf() - 0.5f, rng.randf() - 0.5f).normalized(), Vector3(0.0f, 1.0f, 0.0f), Vector3(rng.randf() - 0.5f, 0.0f, rng.randf() - 0.5f).normalized());
		}
		const float scale = (i % 2 == 0) ? 1.0f : longest;
		for (uint32_t c = 0; c < 4u; c++) {
			const Vector3 lp((c & 1u) ? quad.position.x + quad.size.x : quad.position.x, (c & 2u) ? quad.position.y + quad.size.y : quad.position.y, 0.0f);
			const Vector3 world = origin + basis.xform(lp) * scale;
			if (!facing.grow(1e-4f).has_point(world)) {
				outside++;
			}
		}
	}
	CHECK(outside == 0);
}

TEST_CASE("[VSM] Each map's light camera matches face_camera() and the light's axes (#218)") {
	const Transform3D light(Basis(Vector3(0.3f, 0.8f, -0.2f).normalized(), 1.1f), Vector3(4.0f, -2.0f, 7.5f));
	const VSM::MapKind kinds[3] = { VSM::MAP_KIND_SPOT, VSM::MAP_KIND_OMNI, VSM::MAP_KIND_AREA };
	for (VSM::MapKind kind : kinds) {
		const uint32_t faces = kind == VSM::MAP_KIND_SPOT ? 1u : (kind == VSM::MAP_KIND_OMNI ? 6u : 5u);
		for (uint32_t face = 0; face < faces; face++) {
			const VSM::MapData map = VSM::map_data_face(kind, face, light, 12.0f, 30.0f);
			const Transform3D expected = VSM::face_camera(kind, face, light);
			const Transform3D got = VSM::map_view(map, Vector3(100.0f, 100.0f, 100.0f));
			CHECK(got.basis.get_column(0).is_equal_approx(expected.basis.get_column(0)));
			CHECK(got.basis.get_column(1).is_equal_approx(expected.basis.get_column(1)));
			CHECK(got.basis.get_column(2).is_equal_approx(expected.basis.get_column(2)));
			CHECK(got.origin.distance_to(expected.origin) < 1e-3f);
		}
	}
	// A clipmap level looks along the light (-Z) from the camera position, at every level.
	const Basis sun(Vector3(-0.4f, 1.0f, 0.2f).normalized(), 0.9f);
	const Vector3 camera(12.0f, 3.0f, -8.0f);
	for (uint32_t level = 0; level < 4u; level++) {
		const Transform3D got = VSM::map_view(VSM::map_data_clipmap(sun, level, Vector2i(-3, 5), 200.0f), camera);
		CHECK(got.basis.get_column(0).is_equal_approx(sun.get_column(0).normalized()));
		CHECK(got.basis.get_column(1).is_equal_approx(sun.get_column(1).normalized()));
		CHECK(got.basis.get_column(2).is_equal_approx(sun.get_column(2).normalized()));
		CHECK(got.origin.is_equal_approx(camera));
	}
}

// GodotNext: vsm_projection (#222, plan §21.3 contract S6). The CPU models of vsm_smrt_inc.glsl on an
// analytic scene: ground at y = 0 and a horizontal slab of half size slab_half at slab_height, centered
// on x = slab_x, z = 0. Every allocated page holds the scene's nearest depth at its texel centers, as the
// raster (#218) stores it. godotnext/testbed/tests/vsm/projection.gd checks the GPU light loop.
namespace TestVirtualShadowMapProjection {

using VSM = RendererVirtualShadowMapStorage;

struct ProjectionScene {
	struct Page {
		uint32_t map = 0;
		uint32_t mip = 0;
		uint32_t x = 0;
		uint32_t y = 0;
	};
	static constexpr uint32_t GRID = 32; // Pool pages per row.

	float slab_x = 0.0f;
	float slab_height = 1.0f;
	float slab_half = 0.5f;
	float lower_slab_height = 0.0f; // Optional continuous layer under the directional caster.
	LocalVector<VSM::MapData> maps;
	LocalVector<uint32_t> table;
	LocalVector<Page> pages;
	LocalVector<uint32_t> pool;
	uint32_t pool_width = GRID * VSM::PAGE_SIZE;
	uint32_t pool_height = 0;
	Vector3 light_position; // Faces: the light's position.

	void set_maps(const LocalVector<VSM::MapData> &p_maps) {
		maps = p_maps;
		table.resize(maps.size() * VSM::ENTRIES_PER_MAP);
		for (uint32_t &entry : table) {
			entry = 0;
		}
	}
	// Allocates every page of p_map at p_mip_min and coarser.
	void allocate(uint32_t p_map, uint32_t p_mip_min) {
		for (uint32_t mip = p_mip_min; mip < VSM::MIP_COUNT; mip++) {
			const uint32_t side = VSM::PAGES_PER_SIDE >> mip;
			for (uint32_t y = 0; y < side; y++) {
				for (uint32_t x = 0; x < side; x++) {
					const uint32_t page = pages.size();
					table[VSM::entry_index(p_map, mip, x, y)] = VSM::entry_pack(page % GRID, page / GRID, VSM::ENTRY_ALLOCATED);
					pages.push_back({ p_map, mip, x, y });
				}
			}
		}
	}
	bool covers(float p_x, float p_z) const {
		return std::fabs(p_x - slab_x) <= slab_half && std::fabs(p_z) <= slab_half;
	}
	// Writes every allocated page's texels (layer 0; layer 1 stays empty).
	void fill() {
		const uint32_t rows = (pages.size() + GRID - 1) / GRID;
		pool_height = rows * VSM::PAGE_SIZE;
		pool.resize(uint64_t(pool_width) * pool_height * 2);
		for (uint32_t &texel : pool) {
			texel = 0;
		}
		for (uint32_t page = 0; page < pages.size(); page++) {
			const Page &record = pages[page];
			const VSM::MapData &map = maps[record.map];
			for (uint32_t ty = 0; ty < VSM::PAGE_SIZE; ty++) {
				for (uint32_t tx = 0; tx < VSM::PAGE_SIZE; tx++) {
					const uint32_t px = (page % GRID) * VSM::PAGE_SIZE + tx;
					const uint32_t py = (page / GRID) * VSM::PAGE_SIZE + ty;
					pool[uint64_t(py) * pool_width + px] = map.kind == VSM::MAP_KIND_DIRECTIONAL ? _clipmap_texel(record, tx, ty) : _face_texel(record, tx, ty);
				}
			}
		}
	}
	VSM::ProjectionInput input() const {
		VSM::ProjectionInput in;
		in.table = table.ptr();
		in.table_maps = maps.size();
		in.maps = maps.ptr();
		in.pool = pool.ptr();
		in.pool_width = pool_width;
		in.pool_height = pool_height;
		return in;
	}

private:
	// A clipmap slot's texel: the slot holds the page of the mip's window that wraps to it.
	uint32_t _clipmap_texel(const Page &p_page, uint32_t p_tx, uint32_t p_ty) const {
		const VSM::MapData &map = maps[p_page.map];
		const Vector2i mip_origin = VSM::clipmap_mip_origin(Vector2i(map.origin[0], map.origin[1]), p_page.mip);
		const int32_t side = int32_t(VSM::PAGES_PER_SIDE >> p_page.mip);
		auto unwrap = [side](int32_t p_slot, int32_t p_origin) {
			int32_t d = (p_slot - p_origin) % side;
			return p_origin + (d < 0 ? d + side : d);
		};
		const int32_t ax = unwrap(int32_t(p_page.x), mip_origin.x);
		const int32_t ay = unwrap(int32_t(p_page.y), mip_origin.y);
		// A level l mip m texel spans 2^(l + m) level 0 texels; level 0 has 2^-CLIPMAP_TEXEL0_EXPONENT per meter.
		const double span = std::ldexp(1.0, int32_t(p_page.mip + map.index) + VSM::CLIPMAP_TEXEL0_EXPONENT);
		const double cx = (double(ax * int32_t(VSM::PAGE_SIZE) + int32_t(p_tx)) + 0.5) * span;
		const double cy = (double(ay * int32_t(VSM::PAGE_SIZE) + int32_t(p_ty)) + 0.5) * span;
		// Rows 0 and 1 of level 0 are the light's X and Y axes times 2^-CLIPMAP_TEXEL0_EXPONENT.
		const float scale = std::ldexp(1.0f, VSM::CLIPMAP_TEXEL0_EXPONENT + int32_t(map.index));
		const Vector3 axis_x = Vector3(map.rows[0][0], map.rows[0][1], map.rows[0][2]) * scale;
		const Vector3 axis_y = Vector3(map.rows[1][0], map.rows[1][1], map.rows[1][2]) * scale;
		const Vector3 column = axis_x * float(cx) + axis_y * float(cy);
		const float top = covers(float(column.x), float(column.z)) ? slab_height : lower_slab_height;
		return VSM::depth_pack(VSM::row_dot(map.rows[2], Vector3(column.x, top, column.z)));
	}
	// A face's texel: the nearest hit of the ray from the light through the texel's center.
	uint32_t _face_texel(const Page &p_page, uint32_t p_tx, uint32_t p_ty) const {
		const VSM::MapData &map = maps[p_page.map];
		Basis rows;
		rows.rows[0] = Vector3(map.rows[0][0], map.rows[0][1], map.rows[0][2]);
		rows.rows[1] = Vector3(map.rows[1][0], map.rows[1][1], map.rows[1][2]);
		rows.rows[2] = Vector3(map.rows[3][0], map.rows[3][1], map.rows[3][2]);
		const float span = float(1u << p_page.mip) / float(VSM::VIRTUAL_SIZE);
		const float u = (float(p_page.x * VSM::PAGE_SIZE + p_tx) + 0.5f) * span;
		const float v = (float(p_page.y * VSM::PAGE_SIZE + p_ty) + 0.5f) * span;
		const Vector3 dir = rows.inverse().xform(Vector3(u * 2.0f - 1.0f, v * 2.0f - 1.0f, 1.0f));
		if (!(dir.y < 0.0f)) {
			return 0u;
		}
		float hit = -light_position.y / dir.y;
		const float slab_t = (slab_height - light_position.y) / dir.y;
		const Vector3 slab_point = light_position + dir * slab_t;
		if (slab_t > 0.0f && covers(float(slab_point.x), float(slab_point.z))) {
			hit = MIN(hit, slab_t);
		}
		return VSM::depth_pack(VSM::row_dot(map.rows[3], light_position + dir * hit));
	}
};

// Writes the allocated pages of a directional light's level 0 from a height field p_height(x, z).
template <typename Height>
void fill_heights(ProjectionScene &r_scene, const Height &p_height) {
	const VSM::MapData &map = r_scene.maps[0];
	const float scale = std::ldexp(1.0f, VSM::CLIPMAP_TEXEL0_EXPONENT);
	const Vector3 axis_x = Vector3(map.rows[0][0], map.rows[0][1], map.rows[0][2]) * scale;
	const Vector3 axis_y = Vector3(map.rows[1][0], map.rows[1][1], map.rows[1][2]) * scale;
	r_scene.pool_height = (r_scene.pages.size() + ProjectionScene::GRID - 1) / ProjectionScene::GRID * VSM::PAGE_SIZE;
	r_scene.pool.resize(uint64_t(r_scene.pool_width) * r_scene.pool_height * 2);
	memset(r_scene.pool.ptr(), 0, r_scene.pool.size() * sizeof(uint32_t));
	for (uint32_t page = 0; page < r_scene.pages.size(); page++) {
		const ProjectionScene::Page &rec = r_scene.pages[page];
		const Vector2i mip_origin = VSM::clipmap_mip_origin(Vector2i(map.origin[0], map.origin[1]), rec.mip);
		const int32_t side = int32_t(VSM::PAGES_PER_SIDE >> rec.mip);
		const int32_t ax = mip_origin.x + int32_t(Math::posmod(int32_t(rec.x) - mip_origin.x, side));
		const int32_t ay = mip_origin.y + int32_t(Math::posmod(int32_t(rec.y) - mip_origin.y, side));
		const double span = std::ldexp(1.0, int32_t(rec.mip) + VSM::CLIPMAP_TEXEL0_EXPONENT);
		for (uint32_t ty = 0; ty < VSM::PAGE_SIZE; ty++) {
			for (uint32_t tx = 0; tx < VSM::PAGE_SIZE; tx++) {
				const double cx = (double(ax * int32_t(VSM::PAGE_SIZE) + int32_t(tx)) + 0.5) * span;
				const double cy = (double(ay * int32_t(VSM::PAGE_SIZE) + int32_t(ty)) + 0.5) * span;
				const Vector3 column = axis_x * float(cx) + axis_y * float(cy);
				const uint32_t px = (page % ProjectionScene::GRID) * VSM::PAGE_SIZE + tx;
				const uint32_t py = (page / ProjectionScene::GRID) * VSM::PAGE_SIZE + ty;
				r_scene.pool[uint64_t(py) * r_scene.pool_width + px] = VSM::depth_pack(VSM::row_dot(map.rows[2], Vector3(column.x, p_height(float(column.x), float(column.z)), column.z)));
			}
		}
	}
}

// A sun straight down: the light's -Z is world -Y.
Basis down_sun() {
	return Basis::looking_at(Vector3(0, -1, 0), Vector3(0, 0, -1));
}

// p_count clipmap levels of the sun centered on the world origin.
LocalVector<VSM::MapData> sun_levels(uint32_t p_count) {
	LocalVector<VSM::MapData> maps;
	for (uint32_t level = 0; level < p_count; level++) {
		maps.push_back(VSM::map_data_clipmap(down_sun(), level, VSM::clipmap_level_origin(Vector2(), level), 1000.0f));
	}
	return maps;
}

// The shadow factor at a ground point, averaged over a 4 x 4 grid of noise values.
float ground_shadow_directional(VSM::ProjectionInput p_in, uint32_t p_count, float p_x, float p_z, float p_tan_half_angle) {
	float sum = 0.0f;
	for (uint32_t i = 0; i < 16; i++) {
		p_in.noise = Vector2((float(i % 4) + 0.5f) / 4.0f, (float(i / 4) + 0.5f) / 4.0f);
		sum += VSM::shadow_directional(p_in, 0, VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, p_count), Vector3(p_x, 0.0f, p_z), Vector3(0, 1, 0), p_tan_half_angle);
	}
	return sum / 16.0f;
}

float ground_shadow_spot(const ProjectionScene &p_scene, VSM::ProjectionInput p_in, float p_x, float p_radius) {
	float sum = 0.0f;
	for (uint32_t i = 0; i < 16; i++) {
		p_in.noise = Vector2((float(i % 4) + 0.5f) / 4.0f, (float(i / 4) + 0.5f) / 4.0f);
		sum += VSM::shadow_local(p_in, 0, VSM::light_flags(VSM::MAP_KIND_SPOT, 1), Vector3(p_x, 0.0f, 0.0f), Vector3(0, 1, 0), p_scene.light_position, p_radius);
	}
	return sum / 16.0f;
}

// The penumbra's width along +x: from the first sample above 0.05 to the first above 0.95. -1 when the
// profile never leaves the umbra or never reaches full light.
template <typename F>
float penumbra_width(F p_shadow_at, float p_from, float p_to, float p_step) {
	float low = -1.0f;
	for (float x = p_from; x <= p_to; x += p_step) {
		const float shadow = p_shadow_at(x);
		if (low < 0.0f && shadow > 0.05f) {
			low = x;
		}
		if (shadow > 0.95f) {
			return low < 0.0f ? 0.0f : x - low;
		}
	}
	return -1.0f;
}

} // namespace TestVirtualShadowMapProjection

TEST_CASE("[VSM] SMRT helpers, presets, settings and the sample flag (#222)") {
	using VSM = RendererVirtualShadowMapStorage;
	// UE documents 8 rays at Epic shadow scalability; 0 rays is one hard tap.
	CHECK(VSM::smrt_preset_rays(VSM::POOL_QUALITY_EPIC) == 8);
	for (uint32_t quality = 0; quality < VSM::POOL_QUALITY_MAX; quality++) {
		CHECK(VSM::smrt_preset_rays(VSM::PoolQuality(quality)) <= VSM::SMRT_MAX_RAYS);
		CHECK(VSM::smrt_preset_steps(VSM::PoolQuality(quality)) >= 1);
		CHECK(VSM::smrt_preset_steps(VSM::PoolQuality(quality)) <= VSM::SMRT_MAX_STEPS);
	}
	CHECK(VSM::smrt_setting(-1, 4, VSM::SMRT_MAX_RAYS) == 4);
	CHECK(VSM::smrt_setting(0, 4, VSM::SMRT_MAX_RAYS) == 0);
	CHECK(VSM::smrt_setting(7, 4, VSM::SMRT_MAX_RAYS) == 7);
	CHECK(VSM::smrt_setting(1000, 4, VSM::SMRT_MAX_RAYS) == VSM::SMRT_MAX_RAYS);

	// Ray samples: inside the unit disk and the light's rectangle, stratified in radius.
	for (uint32_t rays = 1; rays <= VSM::SMRT_MAX_RAYS; rays *= 2) {
		float radius_squared_sum = 0.0f;
		for (uint32_t ray = 0; ray < rays; ray++) {
			const Vector2 disk = VSM::smrt_disk(ray, rays, Vector2(0.5f, 0.25f));
			CHECK(disk.length() <= 1.0f + 1e-5f);
			radius_squared_sum += float(disk.length_squared());
			const Vector2 square = VSM::smrt_square(ray, rays, Vector2(0.5f, 0.25f));
			CHECK(Math::abs(float(square.x)) <= 0.5f);
			CHECK(Math::abs(float(square.y)) <= 0.5f);
			const float jitter = VSM::smrt_jitter(ray, Vector2(0.9f, 0.7f));
			CHECK(jitter >= 0.0f);
			CHECK(jitter < 1.0f);
		}
		// Stratified radii: the mean squared radius of a uniform disk is 1/2.
		CHECK(Math::abs(radius_squared_sum / float(rays) - 0.5f) <= 0.5f / float(rays) + 1e-5f);
	}
	// Steps: geometric from the first height, increasing, below the last.
	float previous = 0.0f;
	for (uint32_t step = 0; step < 6; step++) {
		const float height = VSM::smrt_step(step, 6, 0.0f, 0.01f, 4.0f);
		CHECK(height > previous);
		CHECK(height < 4.0f);
		previous = height;
	}
	CHECK(VSM::smrt_step(0, 6, 0.0f, 0.01f, 4.0f) == doctest::Approx(0.01f));
	CHECK(VSM::smrt_step(3, 6, 0.5f, 0.02f, 0.01f) == doctest::Approx(0.02f)); // Last below first: the first.

	// A directional light's size is 1 - cos(angular diameter).
	const float diameter = Math::deg_to_rad(2.0f);
	CHECK(VSM::directional_tan_half_angle(1.0f - Math::cos(diameter)) == doctest::Approx(Math::tan(diameter * 0.5f)).epsilon(1e-4));
	CHECK(VSM::directional_tan_half_angle(0.0f) == 0.0f);

	// The sample flag leaves the light's maps alone.
	const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_OMNI, 6);
	for (uint32_t face = 0; face < 7; face++) {
		CHECK(VSM::light_map(40, flags | VSM::LIGHT_FLAGS_SAMPLE, face) == VSM::light_map(40, flags, face));
	}

	// Prefiltered Distant: the last two levels of a light with more than two.
	CHECK_FALSE(VSM::prefiltered_distant_level(0, 4));
	CHECK_FALSE(VSM::prefiltered_distant_level(1, 4));
	CHECK(VSM::prefiltered_distant_level(2, 4));
	CHECK(VSM::prefiltered_distant_level(3, 4));
	CHECK_FALSE(VSM::prefiltered_distant_level(1, 2));

	const String defines = VSM::get_glsl_defines();
	CHECK(defines.contains("#define VSM_LIGHT_FLAGS_SAMPLE 128u"));
	CHECK(defines.contains("#define VSM_SMRT_MAX_RAYS 32u"));
	CHECK(defines.contains("#define VSM_SMRT_MAX_STEPS 16u"));
	CHECK(defines.contains("#define VSM_PREFILTERED_DISTANT_LEVELS 2u"));
	CHECK(defines.contains("#define VSM_PREFILTERED_DISTANT_TAPS 4u"));
}

TEST_CASE("[VSM] The projection reads the level and mip of one of the marking pass's fine requests (#222)") {
	using VSM = RendererVirtualShadowMapStorage;
	RandomPCG rng(222);
	const Basis sun(Vector3(0.3f, 0.9f, -0.2f).normalized(), 0.7f);
	const uint32_t count = 7; // Level 6 reaches 128 m from the camera.
	const Vector3 camera(13.0f, 2.0f, -41.0f);
	const Vector2 center(float(sun.get_column(0).normalized().dot(camera)), float(sun.get_column(1).normalized().dot(camera)));
	LocalVector<VSM::MapData> maps;
	for (uint32_t level = 0; level < count; level++) {
		maps.push_back(VSM::map_data_clipmap(sun, level, VSM::clipmap_level_origin(center, level), 10000.0f, &center));
	}
	uint32_t map_bias[count];
	uint32_t raised_bias[count];
	uint32_t raised = 0;
	for (uint32_t level = 0; level < count; level++) {
		map_bias[level] = level % 3; // Overflow bias 0 to 2 mips.
		// The allocation runs between the marking pass and the projection, and an overflow raises the bias. This view's
		// pages were drawn with the one it marked them with.
		raised_bias[level] = VSM::overflow_bias_update(map_bias[level], 50, 100, 7, true);
		raised += VSM::overflow_bias(raised_bias[level]) == map_bias[level] + 1 ? 1 : 0;
		CHECK(VSM::overflow_bias_marked(raised_bias[level]) == map_bias[level]);
	}
	CHECK(raised == count);
	const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count);
	uint32_t compared = 0;
	uint32_t outside = 0;
	uint32_t picked[2] = {}; // In a level's band: how often the noise picks the level, and the next one.
	for (uint32_t i = 0; i < 20000; i++) {
		const Vector3 world = camera + Vector3(rng.random(-60.0f, 60.0f), rng.random(-20.0f, 20.0f), rng.random(-60.0f, 60.0f));
		const float footprint = std::ldexp(1.0f, int32_t(rng.rand() % 16) - 12) * rng.random(1.0f, 2.0f);
		const int32_t lod_bias = int32_t(rng.rand() % 3) - 1;
		// A moving light's extra bias (#221), held by level 0: the projection adds it as the marking pass does.
		maps[0].lod_bias = int32_t(i % 2);
		LocalVector<uint64_t> requests;
		VSM::mark_directional_point(maps.ptr(), count, map_bias, 0, flags, world, footprint, lod_bias, false, requests);
		uint32_t level = 0;
		uint32_t mip = 0;
		const Vector2i texel0 = VSM::clipmap_texel0(maps[0], world);
		const float level_noise = i % 16 == 0 ? 1.0f : rng.randf(); // The noise texture holds 1 too.
		const bool selected = VSM::clipmap_projection_select(maps.ptr(), count, raised_bias, 0, count, texel0, footprint, lod_bias, level, mip, 0, level_noise);
		CHECK(selected == !requests.is_empty());
		if (!selected || requests.is_empty()) {
			outside++;
			continue;
		}
		// The first request is the fine one, and in a level's band the second one is the next level's. Decode the map,
		// mip and page of the one the noise picked.
		const bool band = requests.size() > 1 && uint32_t(requests[1]) / VSM::ENTRIES_PER_MAP != uint32_t(requests[0]) / VSM::ENTRIES_PER_MAP;
		const uint32_t pick = band && uint32_t(requests[0]) / VSM::ENTRIES_PER_MAP != level ? 1 : 0;
		picked[pick] += band ? 1 : 0;
		const uint32_t index = uint32_t(requests[pick] & 0xFFFFFFFFu);
		const uint32_t map = index / VSM::ENTRIES_PER_MAP;
		uint32_t request_mip = 0;
		while (request_mip + 1 < VSM::MIP_COUNT && VSM::mip_entry_offset(request_mip + 1) <= index % VSM::ENTRIES_PER_MAP) {
			request_mip++;
		}
		const Vector2i page = VSM::clipmap_page(VSM::clipmap_level_texel(texel0, level), mip);
		CHECK(map == level);
		CHECK(request_mip == mip);
		CHECK(index == VSM::entry_index(level, mip, uint32_t(page.x), uint32_t(page.y)));
		compared++;
	}
	// Every point lies within the last level.
	CHECK(compared == 20000);
	CHECK(outside == 0);
	CHECK(picked[0] > 100);
	CHECK(picked[1] > 100);
}

TEST_CASE("[VSM] A clipmap level's border follows the exact camera, and two levels share the band before it (#219, #222)") {
	using VSM = RendererVirtualShadowMapStorage;
	const Basis sun; // The light's plane is the world's X and Y.
	const auto map_around = [&](const Vector2 &p_center, uint32_t p_level) {
		return VSM::map_data_clipmap(sun, p_level, VSM::clipmap_level_origin(p_center, p_level), 1000.0f, &p_center);
	};
	const auto window_holds = [](const VSM::MapData &p_map, const Vector2i &p_level_texel, uint32_t p_mip) {
		return VSM::clipmap_in_window(Vector2i(p_map.origin[0], p_map.origin[1]), p_level_texel, p_mip);
	};
	const auto texel0_at = [&](float p_x, float p_y) {
		return VSM::clipmap_texel0(VSM::map_data_clipmap(sun, 0, Vector2i(), 1000.0f), Vector3(p_x, p_y, 0.0f));
	};
	RandomPCG rng(62);

	// 1) Wherever the camera is in its page, a level holds every point that may take it, at every overflow bias, and a
	//    point in a level's band is before the next level's band.
	{
		uint32_t in_level = 0;
		uint32_t in_band = 0;
		uint32_t outside = 0;
		uint32_t in_two_bands = 0;
		for (uint32_t i = 0; i < 50000; i++) {
			const Vector2 center(rng.random(-900.0f, 900.0f), rng.random(-900.0f, 900.0f));
			const uint32_t level = rng.rand(8);
			const uint32_t mip = rng.rand(VSM::OVERFLOW_MAX_BIAS + 1);
			const uint32_t next_mip = rng.rand(VSM::OVERFLOW_MAX_BIAS + 1);
			const float reach = 34.0f * VSM::clipmap_page_world_size(level);
			const Vector2i texel0 = texel0_at(center.x + rng.random(-reach, reach), center.y + rng.random(-reach, reach));
			const VSM::MapData map = map_around(center, level);
			const VSM::MapData next = map_around(center, level + 1);
			const Vector2i level_texel = VSM::clipmap_level_texel(texel0, level);
			const Vector2i next_texel = VSM::clipmap_level_texel(texel0, level + 1);
			const float share = VSM::clipmap_level_share(map, level_texel, mip);
			in_level += share > 0.0f ? 1 : 0;
			outside += share > 0.0f && !window_holds(map, level_texel, mip) ? 1 : 0;
			if (share > 0.0f && share < 1.0f) {
				in_band++;
				in_two_bands += VSM::clipmap_level_share(next, next_texel, next_mip) < 1.0f || !window_holds(next, next_texel, next_mip) ? 1 : 0;
			}
		}
		CHECK(in_level > 20000);
		CHECK(in_band > 2000);
		CHECK(outside == 0);
		CHECK(in_two_bands == 0);
	}

	// 2) The camera crosses into the next page of level 3 in steps of 1/32 page. The window takes in a whole column of
	//    pages at once and drops another. The share of a point changes by no more than the camera's step over the band.
	{
		const uint32_t level = 3;
		const float page = VSM::clipmap_page_world_size(level);
		float largest = 0.0f;
		uint32_t window_changes = 0;
		uint32_t share_changes = 0;
		for (int32_t p = -132; p <= 132; p++) {
			const Vector2i level_texel = VSM::clipmap_level_texel(texel0_at((10.0f + float(p) * 0.25f) * page, 0.3f), level);
			for (int32_t s = -8; s < 8; s++) {
				const VSM::MapData before = map_around(Vector2((10.0f + float(s) / 32.0f) * page, 0.3f), level);
				const VSM::MapData after = map_around(Vector2((10.0f + float(s + 1) / 32.0f) * page, 0.3f), level);
				const float change = std::fabs(VSM::clipmap_level_share(after, level_texel, 0) - VSM::clipmap_level_share(before, level_texel, 0));
				largest = MAX(largest, change);
				share_changes += change > 0.0f ? 1 : 0;
				window_changes += window_holds(before, level_texel, 0) != window_holds(after, level_texel, 0) ? 1 : 0;
			}
		}
		CHECK(window_changes == 8); // Four points in each of the two columns, all in one step.
		CHECK(share_changes > 100);
		CHECK(largest < 1.0f / (32.0f * float(VSM::CLIPMAP_BAND_PAGES)) + 1.0e-4f);
	}

	// 3) Evenly spread noise takes the level as often as its share says, and never a level without a request.
	{
		const uint32_t count = 8;
		const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count);
		const Vector2 center(5.2f, -3.1f);
		LocalVector<VSM::MapData> maps;
		for (uint32_t level = 0; level < count; level++) {
			maps.push_back(map_around(center, level));
		}
		const float footprint = std::ldexp(1.0f, VSM::CLIPMAP_TEXEL0_EXPONENT);
		uint32_t in_band = 0;
		uint32_t wrong_share = 0;
		uint32_t unrequested = 0;
		LocalVector<uint64_t> requests;
		for (uint32_t i = 0; i < 2000; i++) {
			const Vector3 world(center.x + rng.random(-40.0f, 40.0f), center.y + rng.random(-40.0f, 40.0f), 0.0f);
			const Vector2i texel0 = VSM::clipmap_texel0(maps[0], world);
			requests.clear();
			VSM::mark_directional_point(maps.ptr(), count, nullptr, 0, flags, world, footprint, 0, false, requests);
			REQUIRE(requests.size() >= 1);
			REQUIRE(requests.size() <= 2);
			const uint32_t finer = uint32_t(requests[0]) / VSM::ENTRIES_PER_MAP;
			const uint32_t coarser = uint32_t(requests[requests.size() - 1]) / VSM::ENTRIES_PER_MAP;
			uint32_t taken = 0;
			for (uint32_t n = 0; n <= 256; n++) {
				uint32_t level = 0;
				uint32_t mip = 0;
				REQUIRE(VSM::clipmap_projection_select(maps.ptr(), count, nullptr, 0, count, texel0, footprint, 0, level, mip, 0, float(n) / 256.0f));
				unrequested += level != finer && level != coarser ? 1 : 0;
				taken += n < 256 && level == finer ? 1 : 0;
			}
			const float share = VSM::clipmap_level_share(maps[finer], VSM::clipmap_level_texel(texel0, finer), 0);
			in_band += requests.size() == 2 ? 1 : 0;
			wrong_share += std::fabs(float(taken) / 256.0f - share) > 1.0f / 256.0f ? 1 : 0;
			wrong_share += (share < 1.0f) != (requests.size() == 2) ? 1 : 0;
		}
		CHECK(in_band > 100);
		CHECK(wrong_share == 0);
		CHECK(unrequested == 0);
	}

	// 4) The cache. The camera walks, halts, trembles on a page's edge and walks back over ground that is all in view. A
	//    page is drawn when it is first requested, and again once it left its level's window. No page is drawn more often
	//    than when the window's edge is the border, but for the next level's pages under the first band, drawn once.
	{
		const uint32_t count = 4;
		const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count);
		HashMap<Vector2i, uint32_t> draws[2]; // By level and absolute page. 0: the window's edge, 1: the band.
		HashSet<Vector2i> cached[2];
		LocalVector<uint64_t> requests;
		float x = 0.01f;
		for (uint32_t frame = 0; frame < 240; frame++) {
			x += frame < 80 ? 0.031f : (frame < 160 ? (frame % 2 == 0 ? 0.05f : -0.05f) : -0.023f);
			const Vector2 center(x, 0.02f);
			LocalVector<VSM::MapData> maps;
			for (uint32_t level = 0; level < count; level++) {
				maps.push_back(map_around(center, level));
			}
			for (uint32_t rule = 0; rule < 2; rule++) {
				LocalVector<Vector2i> dropped;
				for (const Vector2i &page : cached[rule]) {
					if (page.y < maps[page.x].origin[0] || page.y >= maps[page.x].origin[0] + int32_t(VSM::PAGES_PER_SIDE)) {
						dropped.push_back(page);
					}
				}
				for (const Vector2i &page : dropped) {
					cached[rule].erase(page);
				}
			}
			for (int32_t p = -384; p < 448; p++) {
				const Vector3 world(float(p) / 32.0f + 0.01f, 0.02f, 0.0f);
				const Vector2i texel0 = VSM::clipmap_texel0(maps[0], world);
				const auto request = [&](uint32_t p_rule, uint32_t p_level) {
					const Vector2i page(int32_t(p_level), VSM::clipmap_level_texel(texel0, p_level).x >> VSM::PAGE_SIZE_SHIFT);
					if (!cached[p_rule].has(page)) {
						cached[p_rule].insert(page);
						draws[p_rule][page]++;
					}
				};
				uint32_t level = 0;
				while (level + 1 < count && !window_holds(maps[level], VSM::clipmap_level_texel(texel0, level), 0)) {
					level++;
				}
				request(0, level);
				requests.clear();
				VSM::mark_directional_point(maps.ptr(), count, nullptr, 0, flags, world, std::ldexp(1.0f, VSM::CLIPMAP_TEXEL0_EXPONENT), 0, false, requests);
				for (uint64_t key : requests) {
					if ((key & VSM::REQUEST_COARSE) == 0) {
						request(1, uint32_t(key) / VSM::ENTRIES_PER_MAP);
					}
				}
			}
		}
		uint32_t total[2] = {};
		uint32_t more = 0;
		for (const KeyValue<Vector2i, uint32_t> &E : draws[0]) {
			total[0] += E.value;
		}
		for (const KeyValue<Vector2i, uint32_t> &E : draws[1]) {
			total[1] += E.value;
			more += E.value > MAX(draws[0].has(E.key) ? draws[0][E.key] : 0u, 1u) ? 1 : 0;
		}
		CHECK(more == 0);
		CHECK(total[1] < total[0]); // The trembling camera redraws the columns at the window's edges.
	}

	// 5) No test here runs the shaders' copies, so the lines that carry the rule are looked up. The GPU's requests are
	//    compared with the CPU model's by tests/vsm/page_marking.gd.
	const String shaders = "servers/rendering/renderer_rd/shaders/";
	struct ShaderLine {
		const char *file;
		const char *line;
	};
	const ShaderLine shader_lines[] = {
		{ "vsm_mark_inc.glsl", "vec2 rel = abs(vec2(level_texel - origin * int(VSM_PAGE_SIZE)) + vec2(0.5) - center);" },
		{ "vsm_mark_inc.glsl", "float border = float(VSM_PAGE_SIZE) * (float(VSM_PAGES_PER_SIDE / 2u) - float(1u << mip));" },
		{ "vsm_mark_inc.glsl", "return clamp((border - max(rel.x, rel.y)) / float(VSM_CLIPMAP_BAND_PAGES * VSM_PAGE_SIZE), 0.0, 1.0);" },
		{ "vsm_mark_pages.glsl", "float share = level + 1u < count && level_mip <= int(level) ? vsm_clipmap_level_share(origin, vsm_maps.data[map].row3.xy, level_texel, mip) : 1.0;" },
		{ "vsm_mark_pages.glsl", "if (!(share > 0.0)) {" },
		{ "vsm_mark_pages.glsl", "if (share >= 1.0) {" },
		{ "vsm_smrt_inc.glsl", "float share = level + 1u < p_count && level_mip <= int(level) ? vsm_clipmap_level_share(origin, vsm_maps.data[map].row3.xy, level_texel, mip) : 1.0;" },
		{ "vsm_smrt_inc.glsl", "if (share < 1.0 && !(p_level_noise < share)) {" },
		{ "vsm_smrt_inc.glsl", "if (vsm_clipmap_level_share(vsm_maps.data[map - 1u].origin, vsm_maps.data[map - 1u].row3.xy, texel0 >> int(p_level), p_mip) < 1.0) {" },
		{ "vsm_smrt_inc.glsl", "VSMLookup neighbor = vsm_lookup_clipmap(table_maps, map, vsm_maps.data[map].origin, texel0 >> int(p_level + 1u), vsm_projection_overflow_bias(map));" },
		{ "vsm_smrt_inc.glsl", "if (neighbor.valid && p_level + 1u + neighbor.mip < level + result.mip) {" },
		{ "vsm_smrt_inc.glsl", "VSMLookup probe = vsm_clipmap_receiver_page(first, count, p_light_flags, initial_texel0, footprint, level, mip, resident_level);" },
		{ "vsm_smrt_inc.glsl", "result = vsm_clipmap_receiver_page(first, count, p_light_flags, texel0, footprint, level, mip, found_level);" },
		// The pages of a view whose requests overflowed are at the bias it marked them with.
		{ "vsm_allocate_pages.glsl", "return bias | (decay << 8u) | (raised ? VSM_OVERFLOW_BIAS_RAISED : 0u) | ((bias_state & 0xFFu) << VSM_OVERFLOW_BIAS_MARKED_SHIFT);" },
		{ "vsm_mark_pages.glsl", "return map_state.data[VSM_MAP_STATE_BIAS * view.data.misc.x + map] & 0xFFu;" },
		{ "vsm_smrt_inc.glsl", "return vsm_map_state.data[VSM_MAP_STATE_BIAS * vsm_projection.data.counts.x + p_map] >> VSM_OVERFLOW_BIAS_MARKED_SHIFT;" },
		// The renderer passes the exact camera on. Without it the border is the middle of the window's page.
		{ "../storage_rd/virtual_shadow_map_storage.cpp", "p_light.max_distance, &center);" },
		// The mask pass and the light loop give a pixel the same level.
		{ "vsm_shadow_mask.glsl", "float level_noise = vsm_blue_noise_sample(px + uvec2(11u, 23u), mask_view.data.frame_info.x).x;" },
		{ "vsm_shadow_mask.glsl", "view_depth, noise, level_noise, false, bias_scale, dir_state, immediate);" },
		{ "scene_forward_lights_inc.glsl", "return vsm_blue_noise_sample(uvec2(NEXTGEO_FRAG_COORD.xy) + uvec2(11u, 23u), scene_data_block.data.taa_frame_count).x;" },
		{ "effects/ml_trace_vsm.glsl", "float level_noise = vsm_blue_noise_sample(fpx + uvec2(11u, 23u), float((params.sample_config.z + k * 13u) & 1023u)).x;" },
	};
	for (const ShaderLine &rule : shader_lines) {
		CHECK_MESSAGE(FileAccess::get_file_as_string(shaders + rule.file).contains(rule.line), rule.file, ": ", rule.line);
	}
}

TEST_CASE("[VSM] Directional projection: shadow where the caster is, lit elsewhere and where no page is mapped (#222)") {
	using namespace TestVirtualShadowMapProjection;
	ProjectionScene scene;
	const uint32_t count = 4;
	scene.set_maps(sun_levels(count));
	scene.allocate(0, 3);
	scene.fill();
	VSM::ProjectionInput in = scene.input();
	in.footprint = std::ldexp(1.0f, -7); // Level 0, mip 3: 7.8 mm texels.
	in.rays = 0;
	const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count);
	uint32_t level = 99;
	uint32_t mip = 99;
	REQUIRE(VSM::clipmap_projection_select(scene.maps.ptr(), count, nullptr, 0, count, VSM::clipmap_texel0(scene.maps[0], Vector3()), in.footprint, 0, level, mip));
	CHECK(level == 0);
	CHECK(mip == 3);

	const Vector3 up(0, 1, 0);
	CHECK(VSM::shadow_directional(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), up, 0.0f) == doctest::Approx(0.0f));
	CHECK(VSM::shadow_directional(in, 0, flags, Vector3(0.4f, 0.0f, -0.3f), up, 0.0f) == doctest::Approx(0.0f));
	CHECK(VSM::shadow_directional(in, 0, flags, Vector3(0.6f, 0.0f, 0.0f), up, 0.0f) == doctest::Approx(1.0f));
	CHECK(VSM::shadow_directional(in, 0, flags, Vector3(1.5f, 0.0f, 1.2f), up, 0.0f) == doctest::Approx(1.0f));
	// The slab's own top is lit (the depth and normal biases keep it from shadowing itself).
	CHECK(VSM::shadow_directional(in, 0, flags, Vector3(0.1f, 1.0f, 0.1f), up, 0.0f) == doctest::Approx(1.0f));
	// The LIGHT_FLAGS_SAMPLE bit does not change what is read.
	CHECK(VSM::shadow_directional(in, 0, flags | VSM::LIGHT_FLAGS_SAMPLE, Vector3(0.0f, 0.0f, 0.0f), up, 0.0f) == doctest::Approx(0.0f));
	// Rays without a light size take the hard tap too.
	in.rays = 8;
	in.steps = 6;
	CHECK(VSM::shadow_directional(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), up, 0.0f) == doctest::Approx(0.0f));
	in.rays = 0;

	// Mip 3 unmapped: the receiver falls back to mip 4 and stays shadowed.
	for (uint32_t y = 0; y < (VSM::PAGES_PER_SIDE >> 3); y++) {
		for (uint32_t x = 0; x < (VSM::PAGES_PER_SIDE >> 3); x++) {
			scene.table[VSM::entry_index(0, 3, x, y)] = 0;
		}
	}
	CHECK(VSM::shadow_directional(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), up, 0.0f) == doctest::Approx(0.0f));
	CHECK(VSM::shadow_directional(in, 0, flags, Vector3(1.5f, 0.0f, 1.2f), up, 0.0f) == doctest::Approx(1.0f));
	// No page at any mip or level: lit.
	for (uint32_t &entry : scene.table) {
		entry = 0;
	}
	CHECK(VSM::shadow_directional(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), up, 0.0f) == doctest::Approx(1.0f));
	// A light without maps is lit.
	CHECK(VSM::shadow_directional(in, VSM::MAP_NONE, VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, 0), Vector3(), up, 0.0f) == doctest::Approx(1.0f));
}

TEST_CASE("[VSM] SMRT: the penumbra widens with the sun's angular size and with the caster's height (#222)") {
	using namespace TestVirtualShadowMapProjection;
	auto width_for = [](float p_slab_height, float p_diameter_degrees) {
		const uint32_t count = 4;
		ProjectionScene scene;
		scene.slab_height = p_slab_height;
		scene.set_maps(sun_levels(count));
		scene.allocate(0, 2);
		scene.fill();
		VSM::ProjectionInput in = scene.input();
		in.footprint = std::ldexp(1.0f, -8); // Level 0, mip 2: 3.9 mm texels.
		in.rays = VSM::SMRT_MAX_RAYS;
		in.steps = VSM::SMRT_MAX_STEPS;
		const float tan_half = VSM::directional_tan_half_angle(1.0f - Math::cos(Math::deg_to_rad(p_diameter_degrees)));
		// The umbra under the slab's middle and full light far from it.
		CHECK(ground_shadow_directional(in, count, 0.0f, 0.0f, tan_half) < 0.05f);
		CHECK(ground_shadow_directional(in, count, 1.5f, 0.0f, tan_half) > 0.95f);
		return penumbra_width([&](float p_x) { return ground_shadow_directional(in, count, p_x, 0.0f, tan_half); }, 0.25f, 0.9f, 0.002f);
	};
	const float narrow = width_for(1.0f, 0.5f);
	const float wide = width_for(1.0f, 4.0f);
	const float wide_low = width_for(0.5f, 4.0f);
	MESSAGE(vformat("SMRT penumbra widths: 0.5 deg %.4f m, 4 deg %.4f m, 4 deg at half the height %.4f m", narrow, wide, wide_low));
	REQUIRE(narrow >= 0.0f);
	REQUIRE(wide > 0.0f);
	REQUIRE(wide_low > 0.0f);
	// The full penumbra of a 4 degree disk 1 m above the ground is 1 m * tan(4 deg) = 7 cm.
	CHECK(wide > 2.0f * narrow);
	CHECK(wide > 0.2f * Math::tan(Math::deg_to_rad(4.0f)));
	CHECK(wide < 1.5f * Math::tan(Math::deg_to_rad(4.0f)));
	// Contact hardening: a lower caster gives a sharper shadow.
	CHECK(wide > 1.4f * wide_low);
}

TEST_CASE("[VSM] Directional SMRT keeps the shadow continuous across overlapping casters") {
	using namespace TestVirtualShadowMapProjection;
	// A wide roof lies under a taller slab. The nearest stored depth jumps at the
	// edge of the slab, but the ground under the roof has no view of the sun.
	const uint32_t count = 4;
	ProjectionScene scene;
	scene.slab_height = 2.0f;
	scene.lower_slab_height = 0.625f;
	scene.set_maps(sun_levels(count));
	scene.allocate(0, 2);
	scene.fill();
	VSM::ProjectionInput in = scene.input();
	in.footprint = std::ldexp(1.0f, -8);
	in.rays = VSM::smrt_preset_rays(VSM::POOL_QUALITY_EPIC);
	const float tan_half = VSM::directional_tan_half_angle(1.0f - Math::cos(Math::deg_to_rad(1.0f)));
	for (uint32_t steps : { VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC), VSM::SMRT_MAX_STEPS }) {
		in.steps = steps;
		float peak = 0.0f;
		for (int32_t i = -16; i <= 16; i++) {
			peak = MAX(peak, ground_shadow_directional(in, count, scene.slab_half + i * 0.002f, 0.0f, tan_half));
		}
		CAPTURE(steps);
		CHECK(peak == 0.0f);
		// The top of the roof itself must still see both light and shadow.
		const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count);
		const Vector3 up(0, 1, 0);
		CHECK(VSM::shadow_directional(in, 0, flags, Vector3(0, scene.lower_slab_height, 0), up, tan_half) == 0.0f);
		CHECK(VSM::shadow_directional(in, 0, flags, Vector3(1, scene.lower_slab_height, 0), up, tan_half) == 1.0f);
	}
}

TEST_CASE("[VSM] Directional SMRT finds the blockers between its steps") {
	using namespace TestVirtualShadowMapProjection;

	// The steps of a ray are far apart. These scenes have exact answers: the sun is a disk, the ground is flat, and the
	// blockers stand at a height given in texels of 3.906 mm.
	constexpr float TEXEL = 1.0f / 256.0f;
	const uint32_t count = 4;
	const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count);
	const VSM::PoolQuality presets[] = { VSM::POOL_QUALITY_LOW, VSM::POOL_QUALITY_MEDIUM, VSM::POOL_QUALITY_HIGH, VSM::POOL_QUALITY_EPIC };
	const auto lit_at = [&](VSM::ProjectionInput p_in, VSM::PoolQuality p_preset, float p_x, float p_z, float p_tan_half_angle) {
		p_in.footprint = TEXEL;
		p_in.rays = VSM::smrt_preset_rays(p_preset);
		p_in.steps = VSM::smrt_preset_steps(p_preset);
		float lit = 0.0f;
		for (uint32_t i = 0; i < 256; i++) {
			p_in.noise = Vector2((float(i % 16) + 0.5f) / 16.0f, (float(i / 16) + 0.5f) / 16.0f);
			lit += VSM::shadow_directional(p_in, 0, flags, Vector3(p_x, 0.0f, p_z), Vector3(0, 1, 0), p_tan_half_angle) / 256.0f;
		}
		return lit;
	};

	// 1) A disc just wide enough to hide the sun leaves no light, although most steps pass beside it or far behind it.
	for (float half_angle : { 0.35f, 1.0f }) {
		const float tan_half = Math::tan(Math::deg_to_rad(half_angle));
		const float height = 300.0f * TEXEL;
		const float radius = height * tan_half * 1.05f + 2.0f * TEXEL;
		ProjectionScene disc;
		disc.set_maps(sun_levels(count));
		disc.allocate(0, 2);
		fill_heights(disc, [&](float p_x, float p_z) { return p_x * p_x + p_z * p_z < radius * radius ? height : 0.0f; });
		for (VSM::PoolQuality preset : presets) {
			const float lit = lit_at(disc.input(), preset, 0.3f * TEXEL, 0.3f * TEXEL, tan_half);
			CHECK_MESSAGE(lit < 0.02f, "preset ", int(preset), ", half angle ", half_angle, ": lit ", lit);
		}
	}

	// 2) A bar casts as much shadow as it is wide, spread over its penumbra: neither light through the bar nor shadow
	//    beside it is left over.
	for (float half_angle : { 0.265f, 1.0f }) {
		const float tan_half = Math::tan(Math::deg_to_rad(half_angle));
		const float height = 300.0f * TEXEL;
		const float width = 4.0f * TEXEL;
		ProjectionScene bar;
		bar.set_maps(sun_levels(count));
		bar.allocate(0, 2);
		fill_heights(bar, [&](float p_x, float) { return p_x >= 0.0f && p_x < width ? height : 0.0f; });
		for (VSM::PoolQuality preset : presets) {
			const float from = -1.3f * height * tan_half - 2.0f * TEXEL;
			const float span = width - 2.0f * from;
			float shadow = 0.0f;
			for (uint32_t i = 0; i < 100; i++) {
				shadow += (1.0f - lit_at(bar.input(), preset, from + span * (float(i) + 0.5f) / 100.0f, 0.05f, tan_half)) * span / 100.0f;
			}
			CHECK_MESSAGE(std::fabs(shadow / width - 1.0f) < 0.05f, "preset ", int(preset), ", half angle ", half_angle, ": shadow ", shadow / width, " times the width");
		}
	}

	// 3) Below the straight edge of a far roof, the lit part of the sun is the part of its disk beside the edge, also for a
	//    roof further away than the level is wide (1024 of these texels). Outside the penumbra all of it is lit.
	for (float height_texels : { 700.0f, 1500.0f, 2500.0f }) {
		const float tan_half = Math::tan(Math::deg_to_rad(0.265f));
		const float height = height_texels * TEXEL;
		const float penumbra = height * tan_half;
		ProjectionScene roof;
		roof.set_maps(sun_levels(count));
		roof.allocate(0, 2);
		fill_heights(roof, [&](float p_x, float) { return p_x < 0.0f ? height : 0.0f; });
		for (VSM::PoolQuality preset : presets) {
			float error = 0.0f;
			for (int32_t i = -10; i <= 10; i++) {
				const float d = CLAMP(0.12f * float(i), -1.0f, 1.0f);
				const float visible = 1.0f - (std::acos(d) - d * std::sqrt(1.0f - d * d)) / float(Math::PI);
				error += std::fabs(lit_at(roof.input(), preset, 0.12f * float(i) * penumbra, 0.05f, tan_half) - visible) / 21.0f;
			}
			CHECK_MESSAGE(error < 0.03f, "preset ", int(preset), ", height ", height_texels, " texels: error ", error);
			const float outside = lit_at(roof.input(), preset, 1.2f * penumbra + 2.0f * TEXEL, 0.05f, tan_half);
			CHECK_MESSAGE(outside > 0.99f, "preset ", int(preset), ", height ", height_texels, " texels: lit ", outside);
		}
	}

	// 4) Below a low roof, a step may land under a leaf far above it. The ray has passed the roof by then.
	{
		const float tan_half = Math::tan(Math::deg_to_rad(0.265f));
		ProjectionScene leaves;
		leaves.set_maps(sun_levels(count));
		leaves.allocate(0, 2);
		const auto leaf_at = [](float p_x, float p_z) { return (int32_t(Math::floor(p_x / TEXEL)) + int32_t(Math::floor(p_z / TEXEL))) % 2 != 0; };
		fill_heights(leaves, [&](float p_x, float p_z) { return leaf_at(p_x, p_z) ? 700.0f * TEXEL : 6.0f * TEXEL; });
		for (VSM::PoolQuality preset : presets) {
			// In the middle of a texel that shows the roof: with the sub-texel jitter every ray starts below it.
			const float lit = lit_at(leaves.input(), preset, 0.5f * TEXEL, 0.5f * TEXEL, tan_half);
			CHECK_MESSAGE(lit < 0.01f, "preset ", int(preset), ": lit ", lit);
		}
	}

	// 5) A ray behind a roof does not reach the light because the next page is missing.
	{
		const float tan_half = Math::tan(Math::deg_to_rad(0.35f));
		ProjectionScene roof;
		roof.set_maps(sun_levels(count));
		roof.allocate(0, 2);
		fill_heights(roof, [](float, float) { return 900.0f * TEXEL; });
		for (uint32_t mip = 2; mip < VSM::MIP_COUNT; mip++) {
			const uint32_t side = VSM::PAGES_PER_SIDE >> mip;
			for (uint32_t y = 0; y < side; y++) {
				for (uint32_t x = 0; x < MAX(side / 2, 1u); x++) {
					roof.table[VSM::entry_index(0, mip, x, y)] = 0;
				}
			}
		}
		for (VSM::PoolQuality preset : presets) {
			const float lit = lit_at(roof.input(), preset, -1.5f * TEXEL, 0.05f, tan_half);
			CHECK_MESSAGE(lit < 0.01f, "preset ", int(preset), ": lit ", lit);
		}
	}

	// 6) Open ground stays lit next to low and high blockers that do not reach the sun.
	for (float height_texels : { 1.5f, 6.0f, 60.0f, 300.0f }) {
		const float tan_half = Math::tan(Math::deg_to_rad(0.265f));
		ProjectionScene step;
		step.set_maps(sun_levels(count));
		step.allocate(0, 2);
		fill_heights(step, [&](float p_x, float) { return p_x < 0.0f ? height_texels * TEXEL : 0.0f; });
		for (VSM::PoolQuality preset : presets) {
			const float lit = lit_at(step.input(), preset, height_texels * TEXEL * tan_half + 1.6f * TEXEL, 0.05f, tan_half);
			CHECK_MESSAGE(lit == doctest::Approx(1.0f), "preset ", int(preset), ", height ", height_texels, " texels: lit ", lit);
		}
	}

	// 7) Z-oriented roof edge matches X-oriented accuracy (verifies Y-axis texel span and decorrelated sub-texel jitter).
	{
		const float tan_half = Math::tan(Math::deg_to_rad(0.265f));
		const float height = 700.0f * TEXEL;
		const float penumbra = height * tan_half;
		ProjectionScene roof_z;
		roof_z.set_maps(sun_levels(count));
		roof_z.allocate(0, 2);
		fill_heights(roof_z, [&](float, float p_z) { return p_z < 0.0f ? height : 0.0f; });
		for (VSM::PoolQuality preset : presets) {
			float error = 0.0f;
			for (int32_t i = -10; i <= 10; i++) {
				const float d = CLAMP(0.12f * float(i), -1.0f, 1.0f);
				const float visible = 1.0f - (std::acos(d) - d * std::sqrt(1.0f - d * d)) / float(Math::PI);
				error += std::fabs(lit_at(roof_z.input(), preset, 0.05f, 0.12f * float(i) * penumbra, tan_half) - visible) / 21.0f;
			}
			CHECK_MESSAGE(error < 0.035f, "Z-roof preset ", int(preset), ": error ", error);
		}
	}

	// 8) A roof above 4 sampled-mip level extents (16384 texels) still shadows on the last step's go-on extension,
	//    and open ground beside a missing page stays lit.
	{
		const float tan_half = Math::tan(Math::deg_to_rad(0.08f));
		const float height = 18000.0f * TEXEL;
		ProjectionScene high_roof;
		high_roof.set_maps(sun_levels(count));
		high_roof.allocate(0, 2);
		fill_heights(high_roof, [&](float p_x, float) { return p_x < 0.0f ? height : 0.0f; });
		for (VSM::PoolQuality preset : presets) {
			const float under = lit_at(high_roof.input(), preset, -1.5f * height * tan_half, 0.05f, tan_half);
			CHECK_MESSAGE(under < 0.02f, "high roof preset ", int(preset), ": lit ", under);
		}

		ProjectionScene open_missing;
		open_missing.set_maps(sun_levels(count));
		open_missing.allocate(0, 2);
		fill_heights(open_missing, [](float, float) { return 0.0f; });
		for (uint32_t mip = 2; mip < VSM::MIP_COUNT; mip++) {
			const uint32_t side = VSM::PAGES_PER_SIDE >> mip;
			for (uint32_t y = 0; y < side; y++) {
				for (uint32_t x = 0; x < MAX(side / 2, 1u); x++) {
					open_missing.table[VSM::entry_index(0, mip, x, y)] = 0;
				}
			}
		}
		for (VSM::PoolQuality preset : presets) {
			const float lit = lit_at(open_missing.input(), preset, -1.5f * TEXEL, 0.05f, Math::tan(Math::deg_to_rad(0.35f)));
			CHECK_MESSAGE(lit == doctest::Approx(1.0f), "open missing page preset ", int(preset), ": lit ", lit);
		}
	}

	// 9) Clipmap boundary seam (L0 mip 3 vs L1 mip 2, identical 7.8125 mm texels) stays continuous under a 30 m roof.
	{
		const float tan_half = Math::tan(Math::deg_to_rad(0.265f));
		const float texel = 1.0f / 128.0f;
		const float height = 30.0f;
		ProjectionScene seam;
		seam.set_maps(sun_levels(count));
		seam.allocate(0, 3);
		seam.allocate(1, 2);
		seam.pool_height = (seam.pages.size() + ProjectionScene::GRID - 1) / ProjectionScene::GRID * VSM::PAGE_SIZE;
		seam.pool.resize(uint64_t(seam.pool_width) * seam.pool_height * 2);
		memset(seam.pool.ptr(), 0, seam.pool.size() * sizeof(uint32_t));
		for (uint32_t page = 0; page < seam.pages.size(); page++) {
			const ProjectionScene::Page &rec = seam.pages[page];
			const VSM::MapData &map = seam.maps[rec.map];
			const Vector2i mip_origin = VSM::clipmap_mip_origin(Vector2i(map.origin[0], map.origin[1]), rec.mip);
			const int32_t side = int32_t(VSM::PAGES_PER_SIDE >> rec.mip);
			const int32_t ax = mip_origin.x + int32_t(Math::posmod(int32_t(rec.x) - mip_origin.x, side));
			const int32_t ay = mip_origin.y + int32_t(Math::posmod(int32_t(rec.y) - mip_origin.y, side));
			const double span = std::ldexp(1.0, int32_t(rec.mip + map.index) + VSM::CLIPMAP_TEXEL0_EXPONENT);
			const float scale = std::ldexp(1.0f, VSM::CLIPMAP_TEXEL0_EXPONENT + int32_t(map.index));
			const Vector3 axis_x = Vector3(map.rows[0][0], map.rows[0][1], map.rows[0][2]) * scale;
			const Vector3 axis_y = Vector3(map.rows[1][0], map.rows[1][1], map.rows[1][2]) * scale;
			for (uint32_t ty = 0; ty < VSM::PAGE_SIZE; ty++) {
				for (uint32_t tx = 0; tx < VSM::PAGE_SIZE; tx++) {
					const double cx = (double(ax * int32_t(VSM::PAGE_SIZE) + int32_t(tx)) + 0.5) * span;
					const double cy = (double(ay * int32_t(VSM::PAGE_SIZE) + int32_t(ty)) + 0.5) * span;
					const Vector3 column = axis_x * float(cx) + axis_y * float(cy);
					const uint32_t px = (page % ProjectionScene::GRID) * VSM::PAGE_SIZE + tx;
					const uint32_t py = (page / ProjectionScene::GRID) * VSM::PAGE_SIZE + ty;
					const float h = column.z < 0.0f ? height : 0.0f;
					seam.pool[uint64_t(py) * seam.pool_width + px] = VSM::depth_pack(VSM::row_dot(map.rows[2], Vector3(column.x, h, column.z)));
				}
			}
		}
		VSM::ProjectionInput in = seam.input();
		in.footprint = texel;
		in.rays = VSM::smrt_preset_rays(VSM::POOL_QUALITY_HIGH);
		in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_HIGH);
		float lit_l0 = 0.0f;
		float lit_l1 = 0.0f;
		const float z_pen = 0.35f * height * tan_half;
		for (uint32_t i = 0; i < 256; i++) {
			in.noise = Vector2((float(i % 16) + 0.5f) / 16.0f, (float(i / 16) + 0.5f) / 16.0f);
			lit_l0 += VSM::shadow_directional(in, 0, flags, Vector3(2.0f - 0.1f * texel, 0.0f, z_pen), Vector3(0, 1, 0), tan_half) / 256.0f;
			lit_l1 += VSM::shadow_directional(in, 0, flags, Vector3(2.0f + 0.1f * texel, 0.0f, z_pen), Vector3(0, 1, 0), tan_half) / 256.0f;
		}
		CHECK_MESSAGE(std::fabs(lit_l0 - lit_l1) < 0.03f, "L0m3 ", lit_l0, " vs L1m2 ", lit_l1);
	}

	// 10) Solid roof across a mip-2 -> mip-6 coarse fallback seam (16x coarser) does not leak light when prev_behind crosses into coarser bias.
	{
		const float tan_half = Math::tan(Math::deg_to_rad(5.0f));
		const float height = 40.0f * TEXEL;
		ProjectionScene coarse_roof;
		coarse_roof.set_maps(sun_levels(count));
		coarse_roof.allocate(0, 2);
		fill_heights(coarse_roof, [&](float, float) { return height; });
		// Clear x >= 0 (slots 0 .. side/2 - 1) on mips 2..5 so x < 0 stays fine (mip 2) and x >= 0 falls back to mip 6 (16x coarser).
		for (uint32_t mip = 2; mip < 6; mip++) {
			const uint32_t side = VSM::PAGES_PER_SIDE >> mip;
			for (uint32_t y = 0; y < side; y++) {
				for (uint32_t x = 0; x < side / 2; x++) {
					coarse_roof.table[VSM::entry_index(0, mip, x, y)] = 0;
				}
			}
		}
		VSM::ProjectionInput in = coarse_roof.input();
		in.footprint = TEXEL;
		in.rays = VSM::smrt_preset_rays(VSM::POOL_QUALITY_EPIC);
		in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC);
		float lit = 0.0f;
		for (uint32_t i = 0; i < 256; i++) {
			in.noise = Vector2((float(i % 16) + 0.5f) / 16.0f, (float(i / 16) + 0.5f) / 16.0f);
			lit += VSM::shadow_directional(in, 0, flags, Vector3(-2.0f * TEXEL, 0.0f, 0.05f), Vector3(0, 1, 0), tan_half) / 256.0f;
		}
		CHECK_MESSAGE(lit == doctest::Approx(0.0f), "coarse seam roof leak: ", lit);
	}

	// 11) Far from world origin (>= 8.192 km on level 0 mip 0), fract-based to_center stays in [-0.5, 0.5] and an 80 deg ramp stays lit.
	{
		const float tan_half = Math::tan(Math::deg_to_rad(0.265f));
		const float slope_k = Math::tan(Math::deg_to_rad(80.0f));
		const Vector3 normal = Vector3(-slope_k, 1.0f, 0.0f).normalized();
		const Vector3 center(10000.0f, 0.0f, 0.0f);
		const Basis sun = down_sun();
		LocalVector<VSM::MapData> maps;
		for (uint32_t level = 0; level < count; level++) {
			maps.push_back(VSM::map_data_clipmap(sun, level, VSM::clipmap_level_origin(Vector2(center.x, 0.0f), level), 1000.0f));
		}
		ProjectionScene far_ramp;
		far_ramp.set_maps(maps);
		// Allocate the 5 x 5 mip-0 pages around center and fill in double precision so pool centers match exact half-texels at 10 km.
		const int32_t side0 = int32_t(VSM::PAGES_PER_SIDE);
		const int32_t cx_page = int32_t(Math::floor(center.x / (float(VSM::PAGE_SIZE) / 1024.0f)));
		for (int32_t dy = -2; dy <= 2; dy++) {
			for (int32_t dx = -2; dx <= 2; dx++) {
				const uint32_t px = uint32_t(Math::posmod(cx_page + dx, side0));
				const uint32_t py = uint32_t(Math::posmod(dy, side0));
				const uint32_t idx = far_ramp.pages.size();
				far_ramp.pages.push_back({ 0, 0, px, py });
				far_ramp.table[VSM::entry_index(0, 0, px, py)] = VSM::entry_pack(idx % ProjectionScene::GRID, idx / ProjectionScene::GRID, VSM::ENTRY_ALLOCATED);
			}
		}
		far_ramp.pool_height = (far_ramp.pages.size() + ProjectionScene::GRID - 1) / ProjectionScene::GRID * VSM::PAGE_SIZE;
		far_ramp.pool.resize(uint64_t(far_ramp.pool_width) * far_ramp.pool_height * 2);
		memset(far_ramp.pool.ptr(), 0, far_ramp.pool.size() * sizeof(uint32_t));
		const Vector2i mip0_org = VSM::clipmap_mip_origin(Vector2i(maps[0].origin[0], maps[0].origin[1]), 0);
		const double span0 = std::ldexp(1.0, VSM::CLIPMAP_TEXEL0_EXPONENT);
		for (uint32_t page = 0; page < far_ramp.pages.size(); page++) {
			const ProjectionScene::Page &rec = far_ramp.pages[page];
			const int32_t ax = mip0_org.x + int32_t(Math::posmod(int32_t(rec.x) - mip0_org.x, side0));
			for (uint32_t ty = 0; ty < VSM::PAGE_SIZE; ty++) {
				for (uint32_t tx = 0; tx < VSM::PAGE_SIZE; tx++) {
					const double cx = (double(ax * int32_t(VSM::PAGE_SIZE) + int32_t(tx)) + 0.5) * span0;
					const float h = float(double(slope_k) * (cx - double(center.x)));
					const uint32_t px = (page % ProjectionScene::GRID) * VSM::PAGE_SIZE + tx;
					const uint32_t py = (page / ProjectionScene::GRID) * VSM::PAGE_SIZE + ty;
					far_ramp.pool[uint64_t(py) * far_ramp.pool_width + px] = VSM::depth_pack(VSM::row_dot(maps[0].rows[2], Vector3(center.x, h, 0.0f)));
				}
			}
		}
		VSM::ProjectionInput in = far_ramp.input();
		in.footprint = 1.0f / 1024.0f;
		in.rays = VSM::smrt_preset_rays(VSM::POOL_QUALITY_EPIC);
		in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC);
		float lit = 0.0f;
		for (uint32_t i = 0; i < 256; i++) {
			in.noise = Vector2((float(i % 16) + 0.5f) / 16.0f, (float(i / 16) + 0.5f) / 16.0f);
			const float rx = center.x + (-0.01f + float(i % 31) * 0.00073f);
			const float ry = slope_k * (rx - center.x);
			lit += VSM::shadow_directional(in, 0, flags, Vector3(rx, ry, 0.05f), normal, tan_half) / 256.0f;
		}
		CHECK_MESSAGE(lit > 0.99f, "10 km 80 deg ramp lit: ", lit);
	}
}

TEST_CASE("[VSM] SMRT for a spot light: shadow under the caster, and a penumbra that widens with the light's radius (#222)") {
	using namespace TestVirtualShadowMapProjection;
	auto make_scene = [](ProjectionScene &r_scene) {
		const Transform3D light(Basis::looking_at(Vector3(0, -1, 0), Vector3(0, 0, -1)), Vector3(0, 3, 0));
		r_scene.light_position = light.origin;
		LocalVector<VSM::MapData> maps;
		maps.push_back(VSM::map_data_face(VSM::MAP_KIND_SPOT, 0, light, 10.0f, 45.0f));
		r_scene.set_maps(maps);
		// The face's rows put the light at x = y = w = 0 (the texel fill relies on it).
		CHECK(Math::abs(VSM::row_dot(maps[0].rows[0], light.origin)) < 1e-4f);
		CHECK(Math::abs(VSM::row_dot(maps[0].rows[1], light.origin)) < 1e-4f);
		CHECK(Math::abs(VSM::row_dot(maps[0].rows[3], light.origin)) < 1e-4f);
		r_scene.allocate(0, 2);
		r_scene.fill();
	};
	ProjectionScene scene;
	make_scene(scene);
	VSM::ProjectionInput in = scene.input();
	// Ground points lie 3 m along the face's axis; a footprint of 4.5 mip 0 texels there reads mip 2.
	in.footprint = scene.maps[0].texel_scale * 3.0f * 4.5f;
	CHECK(VSM::face_mip(scene.maps[0].texel_scale * 3.0f, in.footprint) == 2);
	in.rays = 0;
	const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_SPOT, 1);
	const Vector3 up(0, 1, 0);
	// The slab's shadow edge on the ground is at 0.5 * 3 / (3 - 1) = 0.75 m.
	CHECK(VSM::shadow_local(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), up, scene.light_position, 0.0f) == doctest::Approx(0.0f));
	CHECK(VSM::shadow_local(in, 0, flags, Vector3(0.7f, 0.0f, 0.0f), up, scene.light_position, 0.0f) == doctest::Approx(0.0f));
	CHECK(VSM::shadow_local(in, 0, flags, Vector3(0.8f, 0.0f, 0.0f), up, scene.light_position, 0.0f) == doctest::Approx(1.0f));
	CHECK(VSM::shadow_local(in, 0, flags, Vector3(1.6f, 0.0f, -1.0f), up, scene.light_position, 0.0f) == doctest::Approx(1.0f));
	// Outside the spot's face: lit.
	CHECK(VSM::shadow_local(in, 0, flags, Vector3(0.0f, 5.0f, 0.0f), up, scene.light_position, 0.0f) == doctest::Approx(1.0f));

	in.rays = VSM::SMRT_MAX_RAYS;
	in.steps = VSM::SMRT_MAX_STEPS;
	CHECK(ground_shadow_spot(scene, in, 0.0f, 0.3f) < 0.05f);
	CHECK(ground_shadow_spot(scene, in, 1.6f, 0.3f) > 0.95f);
	const float narrow = penumbra_width([&](float p_x) { return ground_shadow_spot(scene, in, p_x, 0.05f); }, 0.4f, 1.4f, 0.003f);
	const float wide = penumbra_width([&](float p_x) { return ground_shadow_spot(scene, in, p_x, 0.3f); }, 0.4f, 1.4f, 0.003f);
	MESSAGE(vformat("Spot SMRT penumbra widths: radius 0.05 m %.4f m, radius 0.3 m %.4f m", narrow, wide));
	REQUIRE(narrow >= 0.0f);
	REQUIRE(wide > 0.0f);
	// The full penumbra of a 0.3 m radius light 2 m above a caster 1 m above the ground is 0.3 m.
	CHECK(wide > 2.0f * narrow);
	CHECK(wide > 0.2f * 0.3f);
	CHECK(wide < 1.5f * 0.3f);
	// An area light's rectangle softens the shadow as well.
	const float area = penumbra_width([&](float p_x) {
		float sum = 0.0f;
		for (uint32_t i = 0; i < 16; i++) {
			in.noise = Vector2((float(i % 4) + 0.5f) / 4.0f, (float(i / 4) + 0.5f) / 4.0f);
			sum += VSM::shadow_local(in, 0, flags, Vector3(p_x, 0.0f, 0.0f), up, scene.light_position, 0.0f, Vector3(0.6f, 0.0f, 0.0f), Vector3(0.0f, 0.0f, 0.6f));
		}
		return sum / 16.0f;
	},
			0.4f, 1.4f, 0.003f);
	MESSAGE(vformat("Area SMRT penumbra width (0.6 m square): %.4f m", area));
	CHECK(area > 2.0f * narrow);
}

TEST_CASE("[VSM] Distant filtering respects the depth range of overlapping casters") {
	using namespace TestVirtualShadowMapProjection;
	const uint32_t count = 3;
	ProjectionScene scene;
	scene.slab_x = 3.0f;
	scene.lower_slab_height = 0.25f;
	scene.set_maps(sun_levels(count));
	scene.allocate(1, 2);
	scene.fill();
	VSM::ProjectionInput in = scene.input();
	in.footprint = std::ldexp(1.0f, -7);
	in.prefiltered_distant = true;
	const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count);
	const Vector3 up(0, 1, 0);
	const Vector3 edge(scene.slab_x + scene.slab_half, 0, 0);
	// Each half of the filter sees a different caster. Neither sees the ground.
	CHECK(VSM::shadow_directional(in, 0, flags, edge, up, 0.0f) == doctest::Approx(0.0f));
	CHECK(VSM::shadow_directional(in, 0, flags, Vector3(3.75f, scene.lower_slab_height, 0), up, 0.0f) == doctest::Approx(1.0f));
	// Keep the empty taps lit even when every remaining tap is in shadow.
	for (uint32_t &value : scene.pool) {
		if (value == VSM::depth_pack(-scene.lower_slab_height)) {
			value = 0;
		}
	}
	CHECK(VSM::shadow_directional(in, 0, flags, edge, up, 0.0f) == doctest::Approx(0.5f));
}

TEST_CASE("[VSM] Prefiltered Distant: the moments filter of the last levels shadows under the caster and is lit in the open (#222)") {
	using namespace TestVirtualShadowMapProjection;
	ProjectionScene scene;
	scene.slab_x = 3.0f; // Outside level 0 (+-2 m): level 1, one of the last two of three.
	const uint32_t count = 3;
	scene.set_maps(sun_levels(count));
	scene.allocate(1, 2);
	scene.fill();
	VSM::ProjectionInput in = scene.input();
	in.footprint = std::ldexp(1.0f, -7); // Level 1, mip 2: 7.8 mm texels.
	const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count);
	uint32_t level = 99;
	uint32_t mip = 99;
	REQUIRE(VSM::clipmap_projection_select(scene.maps.ptr(), count, nullptr, 0, count, VSM::clipmap_texel0(scene.maps[0], Vector3(3.0f, 0.0f, 0.0f)), in.footprint, 0, level, mip));
	CHECK(level == 1);
	CHECK(mip == 2);
	CHECK(VSM::prefiltered_distant_level(level, count));
	const Vector3 up(0, 1, 0);
	const float tan_half = VSM::directional_tan_half_angle(1.0f - Math::cos(Math::deg_to_rad(1.0f)));

	// Off: the hard tap.
	in.rays = 0;
	CHECK(VSM::shadow_directional(in, 0, flags, Vector3(3.0f, 0.0f, 0.0f), up, tan_half) == doctest::Approx(0.0f));
	CHECK(VSM::shadow_directional(in, 0, flags, Vector3(3.0f, 0.0f, 1.5f), up, tan_half) == doctest::Approx(1.0f));
	// On: the moments filter, whatever the ray count.
	in.prefiltered_distant = true;
	in.rays = VSM::SMRT_MAX_RAYS;
	in.steps = VSM::SMRT_MAX_STEPS;
	CHECK(VSM::shadow_directional(in, 0, flags, Vector3(3.0f, 0.0f, 0.0f), up, tan_half) < 0.05f);
	CHECK(VSM::shadow_directional(in, 0, flags, Vector3(3.0f, 0.0f, 1.5f), up, tan_half) > 0.95f);
	CHECK(VSM::shadow_directional(in, 0, flags, Vector3(3.2f, 1.0f, 0.1f), up, tan_half) > 0.95f); // The slab's top.
	// Across the edge the filter is soft: some samples lie strictly between shadow and light, rising.
	uint32_t partial = 0;
	float previous = -1.0f;
	bool rising = true;
	for (float x = 3.3f; x <= 3.7f; x += 0.002f) {
		const float shadow = VSM::shadow_directional(in, 0, flags, Vector3(x, 0.0f, 0.0f), up, tan_half);
		partial += (shadow > 0.05f && shadow < 0.95f) ? 1u : 0u;
		rising = rising && shadow >= previous - 1e-4f;
		previous = shadow;
	}
	CHECK(partial > 0);
	CHECK(rising);
	// The CPU model of the filter is what shadow_directional() returns.
	const Vector2 t(VSM::row_dot(scene.maps[0].rows[0], Vector3(3.0f, 0.0f, 0.0f)), VSM::row_dot(scene.maps[0].rows[1], Vector3(3.0f, 0.0f, 0.0f)));
	CHECK(VSM::prefiltered_distant(in, 0, count, t, 0.0f, 1, 2) < 0.05f);
	// Large world-space depths (far from origin): centering around p_depth avoids float32 variance cancellation.
	{
		ProjectionScene far_scene;
		far_scene.slab_x = 3.0f;
		far_scene.set_maps(sun_levels(count));
		far_scene.allocate(1, 2);
		far_scene.fill();
		const uint64_t layer_size = uint64_t(far_scene.pool_width) * far_scene.pool_height;
		const float base_depth = 10000.0f;
		for (uint64_t i = 0; i < layer_size; i++) {
			far_scene.pool[i] = VSM::depth_pack(base_depth);
		}
		VSM::ProjectionInput far_in = far_scene.input();
		// A flat receiver 0.5 m behind the stored plane at depth ~10 km should stay solidly shadowed, matching near origin.
		const float far_shadow = VSM::prefiltered_distant(far_in, 0, count, t, base_depth + 0.5f, 1, 2);
		for (uint64_t i = 0; i < layer_size; i++) {
			far_scene.pool[i] = VSM::depth_pack(10.0f);
		}
		const float near_shadow = VSM::prefiltered_distant(far_in, 0, count, t, 10.5f, 1, 2);
		CHECK(far_shadow < 0.05f);
		CHECK(far_shadow == doctest::Approx(near_shadow).epsilon(1e-4f));
	}
	// A receiver in a finer level of a light with more levels than that takes SMRT, not the filter.
	ProjectionScene near_scene;
	near_scene.set_maps(sun_levels(count));
	near_scene.allocate(0, 2);
	near_scene.fill();
	VSM::ProjectionInput near_in = near_scene.input();
	near_in.footprint = std::ldexp(1.0f, -8);
	near_in.prefiltered_distant = true;
	near_in.rays = 0;
	CHECK(VSM::shadow_directional(near_in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), up, tan_half) == doctest::Approx(0.0f));
	CHECK(VSM::shadow_directional(near_in, 0, flags, Vector3(0.52f, 0.0f, 0.0f), up, tan_half) == doctest::Approx(1.0f));
}

TEST_CASE("[VSM] Omni projection picks the face that holds the point (#222)") {
	using VSM = RendererVirtualShadowMapStorage;
	const Transform3D light(Basis(), Vector3(1.0f, 2.0f, 3.0f));
	LocalVector<VSM::MapData> maps;
	for (uint32_t face = 0; face < 6; face++) {
		maps.push_back(VSM::map_data_face(VSM::MAP_KIND_OMNI, face, light, 10.0f, 0.0f));
	}
	const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_OMNI, 6);
	// Faces 0-5 look along the light's +X, -X, +Y, -Y, +Z, -Z.
	const Vector3 directions[6] = { Vector3(1, 0.1f, 0.2f), Vector3(-1, -0.2f, 0.1f), Vector3(0.1f, 1, -0.2f), Vector3(-0.2f, -1, 0.1f), Vector3(0.2f, 0.1f, 1), Vector3(0.1f, -0.2f, -1) };
	for (uint32_t face = 0; face < 6; face++) {
		float w = 0.0f;
		CHECK(VSM::face_projection_select(maps.ptr(), 6, 0, flags, light.origin + directions[face] * 2.0f, w) == face);
		CHECK(w > 0.0f);
	}
	// Past the table's map count: nothing.
	float w = 0.0f;
	CHECK(VSM::face_projection_select(maps.ptr(), 3, 0, flags, light.origin + directions[5] * 2.0f, w) == VSM::MAP_NONE);
}

TEST_CASE("[VSM] A directional filter crossing back into the finer clipmap stays in shadow") {
	using namespace TestVirtualShadowMapProjection;
	ProjectionScene scene;
	scene.set_maps(sun_levels(2));
	// Physical page 0 is an uninterrupted occluder one meter above the
	// receiver. Page 1 is an empty coarse fallback, as used for distant fog.
	scene.pool_width = 2 * VSM::PAGE_SIZE;
	scene.pool_height = VSM::PAGE_SIZE;
	scene.pool.resize_initialized(2 * scene.pool_width * scene.pool_height);
	for (uint32_t y = 0; y < VSM::PAGE_SIZE; y++) {
		for (uint32_t x = 0; x < VSM::PAGE_SIZE; x++) {
			scene.pool[y * scene.pool_width + x] = VSM::depth_pack(-1.0f);
		}
	}
	const uint32_t blocker = VSM::entry_pack(0, 0, VSM::ENTRY_ALLOCATED);
	const uint32_t empty = VSM::entry_pack(1, 0, VSM::ENTRY_ALLOCATED);
	const uint32_t side = VSM::PAGES_PER_SIDE;
	for (uint32_t y = 0; y < side; y++) {
		for (uint32_t x = 0; x < side; x++) {
			// Level 0 covers [-2, 2). Level 1's middle half in world X
			// is unrequested because the finer level covers those pixels.
			scene.table[VSM::entry_index(0, 0, x, y)] = blocker;
			if (x >= side / 4 && x < 3 * side / 4) {
				scene.table[VSM::entry_index(1, 0, x, y)] = blocker;
			}
		}
	}
	const uint32_t coarse = VSM::entry_index(1, VSM::MIP_COUNT - 1, 0, 0);
	VSM::ProjectionInput in = scene.input();
	in.footprint = std::ldexp(1.0f, VSM::CLIPMAP_TEXEL0_EXPONENT);
	in.rays = VSM::SMRT_MAX_RAYS;
	in.steps = VSM::SMRT_MAX_STEPS;
	const float radius = Math::tan(Math::deg_to_rad(0.35f));
	for (uint32_t fallback : { 0u, empty }) {
		scene.table[coarse] = fallback;
		for (float x : { 2.0001f, -2.0001f }) {
			CHECK(ground_shadow_directional(in, 2, x, 0.0f, radius) < 0.01f);
			CHECK(ground_shadow_directional(in, 2, x, 0.0f, 0.0f) < 0.01f);
		}
	}
	// A scrolled finer page is not usable. The clear fallback must
	// remain visible, even though its old physical page contains a caster.
	for (uint32_t y = 0; y < side; y++) {
		scene.table[VSM::entry_index(0, 0, side / 2 - 1, y)] = blocker | VSM::ENTRY_SCROLLED;
	}
	CHECK(ground_shadow_directional(in, 2, 2.0001f, 0.0f, radius) > 0.15f);
}

TEST_CASE("[VSM] A directional sample in a level's band reads the level its noise picks, and one past the border the next level's page") {
	using namespace TestVirtualShadowMapProjection;
	// The camera is on the corner of a page, so level 0's window reaches 2 m on every side and its border is at 1.9375 m.
	// The last column of pages on each side is in the window, but no pixel requests it.
	const uint32_t count = 3;
	const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count);
	const Vector2 camera(0.0f, 0.0f);
	LocalVector<VSM::MapData> maps;
	for (uint32_t level = 0; level < count; level++) {
		maps.push_back(VSM::map_data_clipmap(down_sun(), level, VSM::clipmap_level_origin(camera, level), 1000.0f, &camera));
	}
	ProjectionScene scene;
	scene.set_maps(maps);
	// Physical page 0 is an occluder one meter above the receiver, page 1 is empty.
	scene.pool_width = 2 * VSM::PAGE_SIZE;
	scene.pool_height = VSM::PAGE_SIZE;
	scene.pool.resize_initialized(2 * scene.pool_width * scene.pool_height);
	for (uint32_t y = 0; y < VSM::PAGE_SIZE; y++) {
		for (uint32_t x = 0; x < VSM::PAGE_SIZE; x++) {
			scene.pool[y * scene.pool_width + x] = VSM::depth_pack(-1.0f);
		}
	}
	const uint32_t blocker = VSM::entry_pack(0, 0, VSM::ENTRY_ALLOCATED);
	const uint32_t empty = VSM::entry_pack(1, 0, VSM::ENTRY_ALLOCATED);
	const int32_t side = int32_t(VSM::PAGES_PER_SIDE);
	const auto requested = [&](int32_t p_slot) {
		const int32_t page = p_slot < side / 2 ? p_slot : p_slot - side; // Level 0's window holds pages -32 to 31.
		return page >= -(side / 2 - 1) && page < side / 2 - 1;
	};
	const auto set_level1 = [&](uint32_t p_entry) {
		for (int32_t y = 0; y < side; y++) {
			for (int32_t x = 0; x < side; x++) {
				scene.table[VSM::entry_index(1, 0, x, y)] = p_entry;
			}
		}
	};
	for (int32_t y = 0; y < side; y++) {
		for (int32_t x = 0; x < side; x++) {
			scene.table[VSM::entry_index(0, 0, x, y)] = requested(x) && requested(y) ? blocker : 0u;
		}
	}
	// Level 0's always-resident pages show no occluder, as where it is too thin for their texels.
	for (int32_t y = 0; y < side >> VSM::CLIPMAP_RESIDENT_MIP; y++) {
		for (int32_t x = 0; x < side >> VSM::CLIPMAP_RESIDENT_MIP; x++) {
			scene.table[VSM::entry_index(0, VSM::CLIPMAP_RESIDENT_MIP, x, y)] = empty;
		}
	}
	VSM::ProjectionInput in = scene.input();
	in.footprint = std::ldexp(1.0f, VSM::CLIPMAP_TEXEL0_EXPONENT);
	in.rays = VSM::SMRT_MAX_RAYS;
	in.steps = VSM::SMRT_MAX_STEPS;
	const float radius = Math::tan(Math::deg_to_rad(0.35f));
	const Vector3 up(0, 1, 0);

	// 1) A quarter of a texel before the border, level 0 is still taken (its share is above 0), and a quarter of the
	//    2 x 2 filter lies past it. That part reads level 1's page, and level 0's coarse page only when there is none.
	const float before_border = 1.9375f - std::ldexp(0.25f, VSM::CLIPMAP_TEXEL0_EXPONENT);
	for (float x : { before_border, -before_border }) {
		set_level1(0u);
		CHECK(VSM::shadow_directional(in, 0, flags, Vector3(x, 0.0f, 0.0f), up, 0.0f) == doctest::Approx(0.25f));
		set_level1(blocker);
		CHECK(VSM::shadow_directional(in, 0, flags, Vector3(x, 0.0f, 0.0f), up, 0.0f) == doctest::Approx(0.0f));
		CHECK(ground_shadow_directional(in, count, x, 0.0f, radius) < 0.01f);
	}

	// 2) In the middle of the band, with an occluder in level 0's pages and none in level 1's: the noise decides.
	set_level1(empty);
	for (float x : { 1.875f, -1.875f }) {
		in.level_noise = 0.25f;
		CHECK(VSM::shadow_directional(in, 0, flags, Vector3(x, 0.0f, 0.0f), up, 0.0f) == doctest::Approx(0.0f));
		CHECK(VSM::transmittance_directional(in, 0, flags, Vector3(x, 0.0f, 0.0f), 4.0f) == doctest::Approx(1.0f));
		in.level_noise = 0.75f;
		CHECK(VSM::shadow_directional(in, 0, flags, Vector3(x, 0.0f, 0.0f), up, 0.0f) == doctest::Approx(1.0f));
		CHECK(VSM::transmittance_directional(in, 0, flags, Vector3(x, 0.0f, 0.0f), 4.0f) == doctest::Approx(-1.0f));
	}

	// 3) The picked level's fine page is missing, or its draw was deferred: the receiver takes the other level's page,
	//    which the band requested too, before the empty coarse pages.
	const auto set_level0 = [&](uint32_t p_entry) {
		for (int32_t y = 0; y < side; y++) {
			for (int32_t x = 0; x < side; x++) {
				scene.table[VSM::entry_index(0, 0, x, y)] = requested(x) && requested(y) ? p_entry : 0u;
			}
		}
	};
	for (int32_t y = 0; y < side >> VSM::CLIPMAP_RESIDENT_MIP; y++) {
		for (int32_t x = 0; x < side >> VSM::CLIPMAP_RESIDENT_MIP; x++) {
			scene.table[VSM::entry_index(1, VSM::CLIPMAP_RESIDENT_MIP, x, y)] = empty;
		}
	}
	for (uint32_t missing : { 0u, blocker | VSM::ENTRY_SCROLLED }) {
		for (float x : { 1.875f, -1.875f }) {
			set_level0(blocker);
			set_level1(missing);
			in.level_noise = 0.75f; // Picks level 1.
			CHECK(VSM::shadow_directional(in, 0, flags, Vector3(x, 0.0f, 0.0f), up, 0.0f) == doctest::Approx(0.0f));
			CHECK(VSM::transmittance_directional(in, 0, flags, Vector3(x, 0.0f, 0.0f), 4.0f) == doctest::Approx(1.0f));
			set_level0(missing);
			set_level1(blocker);
			in.level_noise = 0.25f; // Picks level 0.
			CHECK(VSM::shadow_directional(in, 0, flags, Vector3(x, 0.0f, 0.0f), up, 0.0f) == doctest::Approx(0.0f));
			CHECK(VSM::transmittance_directional(in, 0, flags, Vector3(x, 0.0f, 0.0f), 4.0f) == doctest::Approx(1.0f));
		}
		// Before the band only level 0 was requested, so its coarse page is read, whatever level 1 holds.
		CHECK(VSM::shadow_directional(in, 0, flags, Vector3(1.0f, 0.0f, 0.0f), up, 0.0f) == doctest::Approx(1.0f));
	}

	// 4) Level 0's pages overflowed twice and are at mip 2, level 1's are not. Level 0's border is 28 pages out then, and
	//    the part of the filter past it reads level 1's page at mip 0.
	set_level0(0u);
	set_level1(blocker);
	for (int32_t y = 0; y < side >> 2; y++) {
		for (int32_t x = 0; x < side >> 2; x++) {
			const int32_t half = side >> 3; // Pages -8 to 7 at mip 2, of which the two at the ends are past the border.
			const auto inside = [&](int32_t p_slot) { return p_slot != half - 1 && p_slot != half; };
			scene.table[VSM::entry_index(0, 2, x, y)] = inside(x) && inside(y) ? blocker : 0u;
		}
	}
	const uint32_t bias = 2u;
	const uint32_t map_bias[count] = { bias | (bias << VSM::OVERFLOW_BIAS_MARKED_SHIFT), 0u, 0u };
	in.map_bias = map_bias;
	in.level_noise = 0.0f;
	const float before_mip2_border = 1.75f - std::ldexp(0.25f, VSM::CLIPMAP_TEXEL0_EXPONENT + 2);
	for (float x : { before_mip2_border, -before_mip2_border }) {
		CHECK(VSM::shadow_directional(in, 0, flags, Vector3(x, 0.0f, 0.0f), up, 0.0f) == doctest::Approx(0.0f));
	}
	// Level 1's overflowed once: its pages are at mip 1, and one left at mip 0 from before does not count.
	set_level1(empty);
	for (int32_t y = 0; y < side >> 1; y++) {
		for (int32_t x = 0; x < side >> 1; x++) {
			scene.table[VSM::entry_index(1, 1, x, y)] = blocker;
		}
	}
	const uint32_t both_biases[count] = { bias | (bias << VSM::OVERFLOW_BIAS_MARKED_SHIFT), 1u | (1u << VSM::OVERFLOW_BIAS_MARKED_SHIFT), 0u };
	in.map_bias = both_biases;
	for (float x : { before_mip2_border, -before_mip2_border }) {
		CHECK(VSM::shadow_directional(in, 0, flags, Vector3(x, 0.0f, 0.0f), up, 0.0f) == doctest::Approx(0.0f));
	}
	in.map_bias = nullptr;

	const String smrt = FileAccess::get_file_as_string("servers/rendering/renderer_rd/shaders/vsm_smrt_inc.glsl");
	CHECK(smrt.contains("p_footprint, float(pick), level, mip) || level == p_level) {"));
	CHECK(smrt.contains("if (other.valid && (!result.valid || level + other.mip < r_level + result.mip)) {"));
}

TEST_CASE("[VSM] SMRT inner penumbra, edge symmetry, resolution independence, thin-caster vanishing umbra, and no-leak bounds") {
	using namespace TestVirtualShadowMapProjection;

	auto omni_shadow_avg = [](const ProjectionScene &p_scene, VSM::ProjectionInput p_in, float p_x, float p_radius) {
		const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_OMNI, 6);
		float sum = 0.0f;
		for (uint32_t i = 0; i < 16; i++) {
			p_in.noise = Vector2((float(i % 4) + 0.5f) / 4.0f, (float(i / 4) + 0.5f) / 4.0f);
			sum += VSM::shadow_local(p_in, 0, flags, Vector3(p_x, 0.0f, 0.0f), Vector3(0, 1, 0), p_scene.light_position, p_radius);
		}
		return sum / 16.0f;
	};

	auto build_omni_scene = [](ProjectionScene &r_scene, float p_light_y, float p_slab_y, float p_slab_half, uint32_t p_mip = 2u) {
		const Transform3D light(Basis(), Vector3(0.0f, p_light_y, 0.0f));
		r_scene.light_position = light.origin;
		r_scene.slab_height = p_slab_y;
		r_scene.slab_half = p_slab_half;
		LocalVector<VSM::MapData> maps;
		for (uint32_t face = 0; face < 6; face++) {
			maps.push_back(VSM::map_data_face(VSM::MAP_KIND_OMNI, face, light, 10.0f, 0.0f));
		}
		r_scene.set_maps(maps);
		// Allocate the -Y face (index 3, facing the ground) at p_mip and coarser.
		r_scene.allocate(3, p_mip);
		r_scene.fill();
	};

	// 1) Local omni inner penumbra & edge symmetry (caster 0.7 m from 0.14 m sphere light, wall 1.8 m away).
	// Geometric shadow edge is at x = 0.35 * 1.8 / 0.7 = 0.90 m; inner and outer penumbras must both soften symmetrically around 0.5.
	{
		ProjectionScene scene;
		build_omni_scene(scene, 1.8f, 1.1f, 0.35f);
		VSM::ProjectionInput in = scene.input();
		in.footprint = scene.maps[3].texel_scale * 1.8f * 4.5f;
		in.rays = VSM::smrt_preset_rays(VSM::POOL_QUALITY_EPIC);
		in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC);

		const float umbra = omni_shadow_avg(scene, in, 0.0f, 0.14f);
		const float inner = omni_shadow_avg(scene, in, 0.80f, 0.14f);
		const float edge = omni_shadow_avg(scene, in, 0.90f, 0.14f);
		const float outer = omni_shadow_avg(scene, in, 1.00f, 0.14f);
		const float far_lit = omni_shadow_avg(scene, in, 1.40f, 0.14f);
		MESSAGE(vformat("Omni SMRT profile (edge=0.90): umbra=%.3f inner(0.80)=%.3f edge(0.90)=%.3f outer(1.00)=%.3f far=%.3f", umbra, inner, edge, outer, far_lit));

		CHECK(umbra < 0.05f);
		// Inner penumbra must soften significantly inside the geometric shadow edge (never hard black 0.0).
		CHECK(inner > 0.12f);
		CHECK(inner < 0.45f);
		// Symmetric ~0.5 transition at the exact geometric edge.
		CHECK(edge > 0.35f);
		CHECK(edge < 0.65f);
		// Outer penumbra stays partially shadowed past the edge.
		CHECK(outer > 0.55f);
		CHECK(outer < 0.92f);
		CHECK(far_lit > 0.95f);
	}

	// 2) Resolution independence: mip 0 (4K footprint) and mip 2 (1080p footprint) must yield matching local
	// penumbra widths instead of shrinking by 4x at fine mips.
	{
		ProjectionScene fine_scene;
		build_omni_scene(fine_scene, 1.8f, 1.1f, 0.35f, 0u);
		VSM::ProjectionInput fine_in = fine_scene.input();
		fine_in.footprint = fine_scene.maps[3].texel_scale * 1.8f * 1.1f; // selects mip 0
		fine_in.rays = VSM::smrt_preset_rays(VSM::POOL_QUALITY_EPIC);
		fine_in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC);

		ProjectionScene coarse_scene;
		build_omni_scene(coarse_scene, 1.8f, 1.1f, 0.35f, 2u);
		VSM::ProjectionInput coarse_in = coarse_scene.input();
		coarse_in.footprint = coarse_scene.maps[3].texel_scale * 1.8f * 4.5f; // selects mip 2
		coarse_in.rays = VSM::smrt_preset_rays(VSM::POOL_QUALITY_EPIC);
		coarse_in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC);

		const float w_fine = penumbra_width([&](float p_x) { return omni_shadow_avg(fine_scene, fine_in, p_x, 0.14f); }, 0.55f, 1.25f, 0.01f);
		const float w_coarse = penumbra_width([&](float p_x) { return omni_shadow_avg(coarse_scene, coarse_in, p_x, 0.14f); }, 0.55f, 1.25f, 0.01f);
		MESSAGE(vformat("Omni SMRT penumbra width mip0(4K)=%.3f m vs mip2(1080p)=%.3f m", w_fine, w_coarse));
		REQUIRE(w_fine > 0.15f);
		REQUIRE(w_coarse > 0.15f);
		CHECK(std::fabs(w_fine - w_coarse) < 0.05f);
	}

	// 3) Thin caster vanishing umbra (0.06 m wide caster 0.80 m from 0.14 m sphere light, wall 2.0 m away).
	// Angular caster width (0.075 rad) is well below the 2 * SMRT_LOCAL_MAX_TAN_ANGLE (0.175 rad) light cone.
	{
		ProjectionScene scene;
		build_omni_scene(scene, 2.0f, 1.2f, 0.03f);
		VSM::ProjectionInput in = scene.input();
		in.footprint = scene.maps[3].texel_scale * 2.0f * 4.5f;
		// Negative control: hard shadow (radius 0) is solidly occluded at x = 0.
		in.rays = 0;
		CHECK(VSM::shadow_local(in, 0, VSM::light_flags(VSM::MAP_KIND_OMNI, 6), Vector3(0.0f, 0.0f, 0.0f), Vector3(0, 1, 0), scene.light_position, 0.0f) == doctest::Approx(0.0f));
		// Soft shadow (radius 0.14 m, Epic rays/steps): rays pass around the thin caster, lifting the center well above 0.45.
		in.rays = VSM::smrt_preset_rays(VSM::POOL_QUALITY_EPIC);
		in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC);
		const float thin_center = omni_shadow_avg(scene, in, 0.0f, 0.14f);
		MESSAGE(vformat("Omni SMRT thin caster center shadow: %.3f", thin_center));
		CHECK(thin_center > 0.45f);
	}

	// 4) Near-bulb occluder closer than (1 - SMRT_LOCAL_MAX_REACH) * distance must not light-leak.
	{
		ProjectionScene scene;
		build_omni_scene(scene, 2.0f, 1.92f, 0.06f); // d_occluder = 0.08 m < 0.05 * 2.0 m = 0.10 m.
		VSM::ProjectionInput in = scene.input();
		in.footprint = scene.maps[3].texel_scale * 2.0f * 4.5f;
		in.rays = VSM::smrt_preset_rays(VSM::POOL_QUALITY_EPIC);
		in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC);
		CHECK(omni_shadow_avg(scene, in, 0.0f, 0.02f) < 0.05f);
	}

	// 5) Contact hardening for local omni: a caster 0.06 m above the ground stays dark and sharp vs elevated caster.
	{
		ProjectionScene low_scene;
		build_omni_scene(low_scene, 1.8f, 0.06f, 0.20f);
		VSM::ProjectionInput in = low_scene.input();
		in.footprint = low_scene.maps[3].texel_scale * 1.8f * 4.5f;
		in.rays = VSM::smrt_preset_rays(VSM::POOL_QUALITY_EPIC);
		in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC);
		CHECK(omni_shadow_avg(low_scene, in, 0.0f, 0.14f) < 0.05f);
		const float low_width = penumbra_width([&](float p_x) { return omni_shadow_avg(low_scene, in, p_x, 0.14f); }, 0.05f, 0.45f, 0.005f);
		REQUIRE(low_width >= 0.0f);
		CHECK(low_width < 0.10f);
	}

	// 5) Directional SMRT: inner penumbra, symmetric edge, thin elevated caster vanishing umbra, and tall-cliff no-leak.
	{
		const uint32_t count = 4;
		ProjectionScene scene;
		scene.slab_height = 1.0f;
		scene.slab_half = 0.5f;
		scene.set_maps(sun_levels(count));
		scene.allocate(0, 2);
		scene.fill();
		VSM::ProjectionInput in = scene.input();
		in.footprint = std::ldexp(1.0f, -8);
		in.rays = VSM::SMRT_MAX_RAYS;
		in.steps = VSM::SMRT_MAX_STEPS;
		const float tan_half = VSM::directional_tan_half_angle(1.0f - Math::cos(Math::deg_to_rad(4.0f)));
		const float dir_inner = ground_shadow_directional(in, count, 0.48f, 0.0f, tan_half);
		const float dir_edge = ground_shadow_directional(in, count, 0.50f, 0.0f, tan_half);
		const float dir_outer = ground_shadow_directional(in, count, 0.52f, 0.0f, tan_half);
		MESSAGE(vformat("Directional 4 deg SMRT profile: inner(0.48)=%.3f edge(0.50)=%.3f outer(0.52)=%.3f", dir_inner, dir_edge, dir_outer));
		CHECK(dir_inner > 0.10f);
		CHECK(dir_inner < 0.40f);
		CHECK(dir_edge > 0.35f);
		CHECK(dir_edge < 0.65f);
		CHECK(dir_outer > 0.60f);
		CHECK(dir_outer < 0.93f);

		// Thin 4 cm caster 2 m high under 4 deg sun: projected solar disk (0.14 m) exceeds caster width.
		ProjectionScene thin_sun;
		thin_sun.slab_height = 2.0f;
		thin_sun.slab_half = 0.02f;
		thin_sun.set_maps(sun_levels(count));
		thin_sun.allocate(0, 2);
		thin_sun.fill();
		VSM::ProjectionInput thin_in = thin_sun.input();
		thin_in.footprint = std::ldexp(1.0f, -8);
		thin_in.rays = VSM::SMRT_MAX_RAYS;
		thin_in.steps = VSM::SMRT_MAX_STEPS;
		CHECK(ground_shadow_directional(thin_in, count, 0.0f, 0.0f, tan_half) > 0.45f);

		// Tall 20 m cliff above level 0 extent (4 m): must stay solidly occluded with zero light leaks.
		ProjectionScene tall_sun;
		tall_sun.slab_height = 20.0f;
		tall_sun.slab_half = 1.5f;
		tall_sun.set_maps(sun_levels(count));
		tall_sun.allocate(0, 2);
		tall_sun.fill();
		VSM::ProjectionInput tall_in = tall_sun.input();
		tall_in.footprint = std::ldexp(1.0f, -8);
		tall_in.rays = VSM::SMRT_MAX_RAYS;
		tall_in.steps = VSM::SMRT_MAX_STEPS;
		CHECK(ground_shadow_directional(tall_in, count, 0.0f, 0.0f, tan_half) < 0.05f);
	}
}

TEST_CASE("[VSM] SMRT low contact caster preservation, sub-texel anti-aliasing, and acne-free sloped receivers") {
	using namespace TestVirtualShadowMapProjection;

	// Every check holds for a smooth normal and where the shadow mask pass knows that the normal is a triangle's. That
	// jitters the rays over more texels where the texels are larger than a pixel, so the pixels are smaller here.
	bool triangles = false;
	SUBCASE("A smooth normal") {}
	SUBCASE("A triangle's normal") {
		triangles = true;
	}
	const auto sun_shadow = [&](const VSM::ProjectionInput &p_in, uint32_t p_light_flags, const Vector3 &p_world, const Vector3 &p_normal, float p_tan_half_angle) {
		VSM::ProjectionInput sun_in = p_in;
		if (triangles) {
			sun_in.facet_normal = &p_normal;
			sun_in.footprint *= 0.2f;
		}
		return VSM::shadow_directional(sun_in, 0, p_light_flags, p_world, p_normal, p_tan_half_angle);
	};

	// 1) smrt_step (geometric, directional) vs smrt_step_local (quadratic, bounded local):
	//    both strictly increase across steps, clamp when last <= first, and geometric concentrates near-ground steps.
	{
		float prev_dir = 0.0f;
		float prev_loc = 0.0f;
		for (uint32_t s = 0; s < 6; s++) {
			const float h_dir = VSM::smrt_step(s, 6, 0.5f, 0.004f, 16.0f);
			const float h_loc = VSM::smrt_step_local(s, 6, 0.5f, 0.004f, 0.95f);
			CHECK(h_dir > prev_dir);
			CHECK(h_dir <= 16.0f);
			CHECK(h_loc > prev_loc);
			CHECK(h_loc <= 0.95f);
			prev_dir = h_dir;
			prev_loc = h_loc;
		}
		// Geometric step 0 on a 16 m directional clipmap stays within ~2 cm of the ground (catching low pebbles),
		// whereas quadratic would jump past 10 cm.
		CHECK(VSM::smrt_step(0, 6, 0.5f, 0.004f, 16.0f) < 0.02f);
		CHECK(VSM::smrt_step_local(3, 6, 0.5f, 0.02f, 0.01f) == doctest::Approx(0.02f));
	}

	// 2) Low 3.5 cm contact caster (pebble height) at level-2 3.9 mm texels: directional SMRT must preserve the shadow
	//    without bias erosion, and stratified sub-texel origin jitter must produce smooth fractional edge anti-aliasing
	//    even when the geometric penumbra (~0.37 mm for 1.2 deg sun) is narrower than one 3.9 mm texel.
	{
		const uint32_t count = 4;
		ProjectionScene pebble;
		pebble.slab_height = 0.035f;
		pebble.slab_half = 0.08f;
		pebble.set_maps(sun_levels(count));
		pebble.allocate(0, 2); // 3.906 mm texels (same texel size as level 2 mip 0).
		pebble.fill();
		VSM::ProjectionInput in = pebble.input();
		in.footprint = std::ldexp(1.0f, -8);
		in.rays = VSM::smrt_preset_rays(VSM::POOL_QUALITY_EPIC);
		in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC);
		const float tan_half = VSM::directional_tan_half_angle(1.0f - Math::cos(Math::deg_to_rad(1.2f)));

		// Center under the 3.5 cm caster stays solidly shadowed; well outside stays fully lit.
		CHECK(ground_shadow_directional(in, count, 0.0f, 0.0f, tan_half) < 0.05f);
		CHECK(ground_shadow_directional(in, count, 0.25f, 0.0f, tan_half) > 0.95f);

		// Sweep across the shadow edge in 0.5 mm steps: must exhibit intermediate anti-aliased values (not a binary jump).
		uint32_t partial = 0;
		for (float x = 0.072f; x <= 0.088f; x += 0.0005f) {
			const float s = ground_shadow_directional(in, count, x, 0.0f, tan_half);
			if (s > 0.10f && s < 0.90f) {
				partial++;
			}
		}
		CHECK(partial >= 2u);
	}

	// 3) Receiver-plane depth projection: sloped directional receivers from flat up to steep grazing
	//    angles (0..88.5 deg) must stay acne-free (> 0.95 lit) for both 2x2 PCF (rays = 0) and Epic SMRT, uphill along
	//    an axis of the map and across its texels, where a texel's center is furthest from the receiver.
	{
		const uint32_t count = 4;
		const float angles_deg[] = { 0.0f, 30.0f, 45.0f, 60.0f, 70.0f, 75.0f, 80.0f, 85.0f, 87.0f, 88.0f, 88.5f };
		const float tan_half = VSM::directional_tan_half_angle(1.0f - Math::cos(Math::deg_to_rad(1.2f)));
		const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count);
		for (const Vector2 &uphill : { Vector2(1, 0), Vector2(1, 1).normalized(), Vector2(-1, 1).normalized() }) {
			for (float deg : angles_deg) {
				const Vector2 slope = uphill * Math::tan(Math::deg_to_rad(deg));
				const Vector3 normal = Vector3(-slope.x, 1.0f, -slope.y).normalized();
				ProjectionScene ramp;
				ramp.set_maps(sun_levels(count));
				ramp.allocate(0, 2);
				fill_heights(ramp, [&](float p_x, float p_z) { return float(slope.x) * p_x + float(slope.y) * p_z; });
				VSM::ProjectionInput in = ramp.input();
				in.footprint = std::ldexp(1.0f, -8);
				// Sample across multiple sub-texel offsets on the slope.
				uint32_t dark_tap = 0;
				uint32_t dark_rays = 0;
				for (uint32_t i = 0; i < 64; i++) {
					const float x = -0.3f + float(i % 8) * 0.0813f;
					const float z = 0.05f + float(i / 8) * 0.0117f;
					const Vector3 pt(x, float(slope.x) * x + float(slope.y) * z, z);
					in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC);
					in.noise = Vector2(float(i % 8) / 8.0f, float((i * 3) % 8) / 8.0f);
					// With the whole bias, and with the part left after the screen trace found the receiver clear.
					for (float bias_scale : { 1.0f, 0.45f }) {
						in.bias_scale = bias_scale;
						in.rays = 0;
						dark_tap += sun_shadow(in, flags, pt, normal, 0.0f) > 0.95f ? 0 : 1;
						in.rays = VSM::smrt_preset_rays(VSM::POOL_QUALITY_EPIC);
						dark_rays += sun_shadow(in, flags, pt, normal, tan_half) > 0.95f ? 0 : 1;
					}
					in.bias_scale = 1.0f;
				}
				CHECK_MESSAGE(dark_tap == 0u, "slope ", deg, " degrees");
				CHECK_MESSAGE(dark_rays == 0u, "slope ", deg, " degrees");
			}
		}
	}

	// 3a) A light 20 degrees wide, partly below the horizon of a sloped receiver, is lit by the part above it, with no
	//     step in brightness from one slope to the next.
	{
		const uint32_t count = 4;
		const float tan_half = Math::tan(Math::deg_to_rad(10.0f));
		const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count);
		for (float deg : { 78.0f, 82.0f, 84.0f, 85.0f, 86.0f, 88.0f }) {
			const float slope_k = Math::tan(Math::deg_to_rad(deg));
			const Vector3 normal = Vector3(-slope_k, 1.0f, 0.0f).normalized();
			ProjectionScene ramp;
			ramp.set_maps(sun_levels(count));
			ramp.allocate(0, 2);
			fill_heights(ramp, [&](float p_x, float p_z) { return slope_k * p_x; });
			VSM::ProjectionInput in = ramp.input();
			in.footprint = std::ldexp(1.0f, -8);
			in.rays = VSM::smrt_preset_rays(VSM::POOL_QUALITY_EPIC);
			in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC);
			float lit = 0.0f;
			for (uint32_t i = 0; i < 256; i++) {
				const float x = -0.3f + float(i % 16) * 0.0413f;
				in.noise = Vector2((float(i % 16) + 0.5f) / 16.0f, (float(i / 16) + 0.5f) / 16.0f);
				lit += sun_shadow(in, flags, Vector3(x, slope_k * x, 0.05f), normal, tan_half);
			}
			// The share of a disk on one side of a line at this distance from its center, in radii.
			const float d = MIN(1.0f / (slope_k * tan_half), 1.0f);
			const float visible = 1.0f - (std::acos(d) - d * std::sqrt(1.0f - d * d)) / float(Math::PI);
			CHECK_MESSAGE(std::fabs(lit / 256.0f - visible) < 0.03f, "slope ", deg, " degrees: lit ", lit / 256.0f, ", visible ", visible);
		}
	}

	// 3a) The part of a light below the horizon of a receiver is in the receiver's own shadow, and in no other. A
	//     receiver that casts none keeps all of its light, whatever the direction of the ray. A blocker in front of the
	//     light leaves nothing of it.
	{
		const uint32_t count = 4;
		const float tan_half = Math::tan(Math::deg_to_rad(2.0f));
		const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count);
		for (const bool blocked : { false, true }) {
			ProjectionScene scene;
			scene.set_maps(sun_levels(count));
			scene.allocate(0, 2);
			fill_heights(scene, [&](float, float) { return blocked ? 1.1f : -50.0f; });
			VSM::ProjectionInput in = scene.input();
			in.footprint = std::ldexp(1.0f, -8);
			for (const VSM::PoolQuality quality : { VSM::POOL_QUALITY_LOW, VSM::POOL_QUALITY_MEDIUM, VSM::POOL_QUALITY_HIGH, VSM::POOL_QUALITY_EPIC }) {
				in.rays = VSM::smrt_preset_rays(quality);
				in.steps = VSM::smrt_preset_steps(quality);
				for (float deg : { 45.0f, 80.0f, 86.0f, 87.0f, 88.0f, 89.0f, 89.6f, 89.9f }) {
					const float slope_k = Math::tan(Math::deg_to_rad(deg));
					const Vector3 normal = Vector3(-slope_k, 1.0f, 0.0f).normalized();
					float error = 0.0f;
					for (uint32_t i = 0; i < 1024; i++) {
						in.noise = Vector2((float(i % 32) + 0.5f) / 32.0f, (float(i / 32) + 0.5f) / 32.0f);
						const Vector3 point(-0.3f + float(i % 7) * 0.0413f, 0.0f, 0.05f);
						error += std::fabs(sun_shadow(in, flags, point, normal, tan_half) - (blocked ? 0.0f : 1.0f)) / 1024.0f;
					}
					CHECK_MESSAGE(error == 0.0f, "preset ", int(quality), ", blocked ", blocked, ", slope ", deg, " degrees: ", error);
				}
			}
		}
	}

	// 3a) On an 82 degree slope, a roof whose edge lies in front of the sun leaves the uncovered part of its disk, and no
	//     more: the receiver's own surface behind that edge is not a blocker.
	{
		const uint32_t count = 4;
		const float slope_k = Math::tan(Math::deg_to_rad(82.0f));
		const float tan_half = Math::tan(Math::deg_to_rad(5.0f));
		const Vector3 normal = Vector3(-slope_k, 1.0f, 0.0f).normalized();
		ProjectionScene roof;
		roof.set_maps(sun_levels(count));
		roof.allocate(0, 2);
		fill_heights(roof, [&](float p_x, float) { return p_x <= 0.042f ? MAX(slope_k * p_x, 0.8f) : slope_k * p_x; });
		VSM::ProjectionInput in = roof.input();
		in.footprint = std::ldexp(1.0f, -8);
		in.rays = VSM::smrt_preset_rays(VSM::POOL_QUALITY_EPIC);
		in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC);
		float lit = 0.0f;
		for (uint32_t i = 0; i < 256; i++) {
			in.noise = Vector2((float(i % 16) + 0.5f) / 16.0f, (float(i / 16) + 0.5f) / 16.0f);
			lit += sun_shadow(in, VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count), Vector3(0.0f, 0.0f, 0.05f), normal, tan_half) / 256.0f;
		}
		const float d = 0.042f / (0.8f * tan_half);
		const float visible = (std::acos(d) - d * std::sqrt(1.0f - d * d)) / float(Math::PI);
		CHECK_MESSAGE(std::fabs(lit - visible) < 0.05f, "lit ", lit, ", visible ", visible);
	}

	// 3a) The receiver's plane is taken at the center of the texel a step reads, in that texel's own size: open ground
	//     stays lit where the rays cross into coarser pages, and a low roof just uphill still hides the sun.
	{
		const uint32_t count = 4;
		const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count);
		const auto lit_share = [&](const VSM::ProjectionInput &p_in, float p_slope, float p_half_angle, float p_from, float p_step) {
			VSM::ProjectionInput in = p_in;
			in.footprint = std::ldexp(1.0f, -8);
			in.rays = VSM::smrt_preset_rays(VSM::POOL_QUALITY_EPIC);
			in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC);
			float lit = 0.0f;
			for (uint32_t i = 0; i < 256; i++) {
				in.noise = Vector2((float(i % 16) + 0.5f) / 16.0f, (float(i / 16) + 0.5f) / 16.0f);
				const float x = p_from - float(i % 17) * p_step;
				lit += sun_shadow(in, flags, Vector3(x, p_slope * x, 0.05f), Vector3(-p_slope, 1.0f, 0.0f).normalized(), Math::tan(Math::deg_to_rad(p_half_angle))) / 256.0f;
			}
			return lit;
		};
		const float ramp_k = Math::tan(Math::deg_to_rad(87.0f));
		ProjectionScene ramp;
		ramp.set_maps(sun_levels(count));
		ramp.allocate(0, 2);
		fill_heights(ramp, [&](float p_x, float) { return ramp_k * p_x; });
		for (uint32_t mip = 2; mip < 5; mip++) {
			for (uint32_t y = 0; y < VSM::PAGES_PER_SIDE >> mip; y++) {
				for (uint32_t x = 0; x < (VSM::PAGES_PER_SIDE >> mip) / 2; x++) {
					ramp.table[VSM::entry_index(0, mip, x, y)] = 0;
				}
			}
		}
		CHECK(lit_share(ramp.input(), ramp_k, 2.0f, -0.0005f, 0.0005f) > 0.99f);

		const float roof_k = Math::tan(Math::deg_to_rad(85.0f));
		ProjectionScene roof;
		roof.set_maps(sun_levels(count));
		roof.allocate(0, 2);
		fill_heights(roof, [&](float p_x, float) { return p_x <= 0.0063f ? MAX(roof_k * p_x, 0.06f) : roof_k * p_x; });
		CHECK(lit_share(roof.input(), roof_k, 5.0f, 0.0f, 0.0f) < 0.03f);
	}

	// 3a) A leaf lit from behind (a material with backlight) is not in its own shadow: the forward pass turns its normal
	//     to the light. With the normal of its shaded side, the offset would move the lookup behind the leaf.
	{
		const uint32_t count = 4;
		const float tan_half = VSM::directional_tan_half_angle(1.0f - Math::cos(Math::deg_to_rad(0.53f)));
		for (float deg : { 10.0f, 30.0f, 45.0f, 60.0f, 80.0f }) {
			const float slope_k = Math::tan(Math::deg_to_rad(90.0f - deg));
			const Vector3 lit_side = Vector3(-slope_k, 1.0f, 0.0f).normalized();
			ProjectionScene leaf;
			leaf.set_maps(sun_levels(count));
			leaf.allocate(0, 2);
			fill_heights(leaf, [&](float p_x, float) { return slope_k * p_x; });
			VSM::ProjectionInput in = leaf.input();
			in.footprint = std::ldexp(1.0f, -8);
			in.rays = VSM::smrt_preset_rays(VSM::POOL_QUALITY_EPIC);
			in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC);
			in.skip_backface = false;
			float lit = 0.0f;
			float shaded_side = 0.0f;
			for (uint32_t i = 0; i < 256; i++) {
				in.noise = Vector2((float(i % 16) + 0.5f) / 16.0f, (float(i / 16) + 0.5f) / 16.0f);
				const float x = -0.02f + float(i % 23) * 0.00091f;
				const Vector3 point(x, slope_k * x, 0.05f);
				lit += sun_shadow(in, VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count), point, lit_side, tan_half) / 256.0f;
				shaded_side += sun_shadow(in, VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count), point, -lit_side, tan_half) / 256.0f;
			}
			CHECK_MESSAGE(lit == doctest::Approx(1.0f), "leaf at ", deg, " degrees to the light: ", lit);
			if (deg < 40.0f) {
				CHECK_MESSAGE(shaded_side < 0.7f, "leaf at ", deg, " degrees to the light: ", shaded_side);
			}
		}
		const String shaders = "servers/rendering/renderer_rd/shaders/";
		const String forward = FileAccess::get_file_as_string(shaders + "forward_clustered/scene_forward_clustered.glsl");
		CHECK(forward.contains("if (dot(geo_normal, light_dir) < 0.0) {"));
		CHECK(forward.contains("vsm_shadow_directional_ex(directional_lights.data[i].vsm_map_base, dir_vsm_flags, vsm_world_position(vertex), vsm_world_normal(vsm_normal), "));
		// MegaLights passes the shading normal, so it keeps the offset that also covers a normal map's tilt.
		const String megalights = FileAccess::get_file_as_string(shaders + "effects/ml_trace_vsm.glsl");
		const int offset = megalights.find("#define VSM_SMRT_DIRECTIONAL_NORMAL_BIAS_TEXELS VSM_SMRT_NORMAL_BIAS_TEXELS");
		CHECK_GE(offset, 0);
		CHECK_LT(offset, megalights.find("#include \"../vsm_smrt_inc.glsl\""));
	}

	// 3b) On a 70 deg slope, the shadow of a ridge ends where the ridge does. A receiver offset along the normal moves the
	//     edge into the shadow by the offset times the squared sine: light at the contact. Less than half a texel of it
	//     stays, and points outside the shadow stay lit. No test here fails with a smaller offset; the lower bound comes
	//     from rendered scenes (docs/godotnext/source-log/vsm.md).
	{
		const uint32_t count = 4;
		const float slope_k = Math::tan(Math::deg_to_rad(70.0f));
		const Vector3 normal = Vector3(-slope_k, 1.0f, 0.0f).normalized();
		ProjectionScene ridge;
		ridge.set_maps(sun_levels(count));
		ridge.allocate(0, 2); // 3.906 mm texels.
		constexpr float TEXEL = 1.0f / 256.0f;
		constexpr float EDGE = -20.0f * TEXEL;
		fill_heights(ridge, [&](float p_x, float p_z) { return slope_k * p_x + (p_x >= EDGE && p_x <= -EDGE ? 0.06f : 0.0f); });
		VSM::ProjectionInput in = ridge.input();
		in.footprint = TEXEL;
		in.rays = VSM::smrt_preset_rays(VSM::POOL_QUALITY_EPIC);
		in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC);
		const float tan_half = VSM::directional_tan_half_angle(1.0f - Math::cos(Math::deg_to_rad(0.53f)));
		auto lit_at = [&](float p_x) {
			float sum = 0.0f;
			for (uint32_t i = 0; i < 16; i++) {
				in.noise = Vector2((float(i % 4) + 0.5f) / 4.0f, (float(i / 4) + 0.5f) / 4.0f);
				sum += sun_shadow(in, VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count), Vector3(p_x, slope_k * p_x, 0.05f), normal, tan_half);
			}
			return sum / 16.0f;
		};
		CHECK(lit_at(EDGE - 1.0f * TEXEL) > 0.9f);
		CHECK(lit_at(EDGE + 0.7f * TEXEL) < 0.1f);
		CHECK(lit_at(EDGE + 4.0f * TEXEL) < 0.05f);
	}

	// 3b) Side-lit terminator anti-aliasing: an angled receiver at 65 deg (n_dot_l ~= 0.42 < 0.50) receiving
	//     a close cast shadow must retain stochastic sub-texel anti-aliasing instead of snapping to raw
	//     binary VSM-texel sawtooth steps.
	{
		const uint32_t count = 4;
		const float slope_k = Math::tan(Math::deg_to_rad(65.0f));
		const Vector3 normal = Vector3(0.0f, 1.0f, -slope_k).normalized(); // Tilted along Z (n_dot_l ~= 0.423).
		ProjectionScene ramp_caster;
		ramp_caster.set_maps(sun_levels(count));
		ramp_caster.allocate(0, 2); // 3.906 mm texels.
		fill_heights(ramp_caster, [&](float p_x, float p_z) {
			const bool ridge = std::fabs(p_x) <= 0.08f && std::fabs(p_z) <= 0.08f; // 6 cm above the sloped face.
			return slope_k * p_z + (ridge ? 0.06f : 0.0f);
		});
		VSM::ProjectionInput in = ramp_caster.input();
		in.footprint = std::ldexp(1.0f, -8);
		in.rays = VSM::smrt_preset_rays(VSM::POOL_QUALITY_EPIC);
		in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC);
		const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count);
		const float tan_half = VSM::directional_tan_half_angle(1.0f - Math::cos(Math::deg_to_rad(0.53f)));
		auto eval_avg = [&](float p_x) {
			float sum = 0.0f;
			for (uint32_t i = 0; i < 16; i++) {
				in.noise = Vector2((float(i % 4) + 0.5f) / 4.0f, (float(i / 4) + 0.5f) / 4.0f);
				sum += sun_shadow(in, flags, Vector3(p_x, 0.0f, 0.0f), normal, tan_half);
			}
			return sum / 16.0f;
		};
		CHECK(eval_avg(0.0f) < 0.05f);
		CHECK(eval_avg(0.20f) > 0.95f);
		uint32_t partial = 0;
		for (float x = 0.072f; x <= 0.088f; x += 0.0005f) {
			const float s = eval_avg(x);
			if (s > 0.10f && s < 0.90f) {
				partial++;
			}
		}
		CHECK(partial >= 2u);
	}

	// 3c) The same on faces that the sun only grazes (n_dot_l 0.139, 0.070 and 0.044). Shadow texels stretch most on screen
	//     there, so bare texel steps show as a comb. No light may pass through the caster either.
	for (const float degrees : { 82.0f, 86.0f, 87.5f }) {
		CAPTURE(degrees);
		const uint32_t count = 4;
		const float slope_k = Math::tan(Math::deg_to_rad(degrees));
		const Vector3 normal = Vector3(0.0f, 1.0f, -slope_k).normalized();
		ProjectionScene grazed;
		grazed.set_maps(sun_levels(count));
		grazed.allocate(0, 2); // 3.906 mm texels.
		fill_heights(grazed, [&](float p_x, float p_z) {
			const bool ridge = std::fabs(p_x) <= 0.08f && std::fabs(p_z) <= 0.08f; // 6 cm above the sloped face.
			return slope_k * p_z + (ridge ? 0.06f : 0.0f);
		});
		VSM::ProjectionInput in = grazed.input();
		in.footprint = std::ldexp(1.0f, -8);
		in.rays = VSM::smrt_preset_rays(VSM::POOL_QUALITY_EPIC);
		in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC);
		const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count);
		const float tan_half = VSM::directional_tan_half_angle(1.0f - Math::cos(Math::deg_to_rad(0.53f)));
		auto lit_at = [&](float p_x) {
			float sum = 0.0f;
			for (uint32_t i = 0; i < 16; i++) {
				in.noise = Vector2((float(i % 4) + 0.5f) / 4.0f, (float(i / 4) + 0.5f) / 4.0f);
				sum += sun_shadow(in, flags, Vector3(p_x, 0.0f, 0.0f), normal, tan_half);
			}
			return sum / 16.0f;
		};
		CHECK(lit_at(0.0f) < 0.05f);
		CHECK(lit_at(0.20f) > 0.95f);
		uint32_t partial = 0;
		for (float x = 0.072f; x <= 0.088f; x += 0.0005f) {
			const float s = lit_at(x);
			partial += s > 0.10f && s < 0.90f ? 1u : 0u;
		}
		CHECK(partial >= 2u);
	}

	// 4) Local perspective face receiver-plane depth projection: sloped plane near cube-face off-axis corner
	//    must stay acne-free (> 0.95 lit) under both rays = 0 (2x2 PCF) and Epic SMRT (rays = 8).
	{
		const Transform3D spot_xf(Basis::looking_at(Vector3(0, -1, 0), Vector3(0, 0, -1)), Vector3(0.0f, 3.0f, 0.0f));
		const float slope_k = 0.7f; // ~35 deg ramp
		const Vector3 normal = Vector3(-slope_k, 1.0f, 0.0f).normalized();
		ProjectionScene ramp;
		ramp.light_position = spot_xf.origin;
		LocalVector<VSM::MapData> maps;
		maps.push_back(VSM::map_data_face(VSM::MAP_KIND_SPOT, 0, spot_xf, 12.0f, 50.0f));
		ramp.set_maps(maps);
		ramp.allocate(0, 2);
		const uint32_t rows = (ramp.pages.size() + ProjectionScene::GRID - 1) / ProjectionScene::GRID;
		ramp.pool_height = rows * VSM::PAGE_SIZE;
		ramp.pool.resize(uint64_t(ramp.pool_width) * ramp.pool_height * 2);
		memset(ramp.pool.ptr(), 0, ramp.pool.size() * sizeof(uint32_t));
		const VSM::MapData &map = ramp.maps[0];
		Basis face_rows;
		face_rows.rows[0] = Vector3(map.rows[0][0], map.rows[0][1], map.rows[0][2]);
		face_rows.rows[1] = Vector3(map.rows[1][0], map.rows[1][1], map.rows[1][2]);
		face_rows.rows[2] = Vector3(map.rows[3][0], map.rows[3][1], map.rows[3][2]);
		const Basis inv_rows = face_rows.inverse();
		for (uint32_t page = 0; page < ramp.pages.size(); page++) {
			const ProjectionScene::Page &rec = ramp.pages[page];
			const float span = float(1u << rec.mip) / float(VSM::VIRTUAL_SIZE);
			for (uint32_t ty = 0; ty < VSM::PAGE_SIZE; ty++) {
				for (uint32_t tx = 0; tx < VSM::PAGE_SIZE; tx++) {
					const float u = (float(rec.x * VSM::PAGE_SIZE + tx) + 0.5f) * span;
					const float v = (float(rec.y * VSM::PAGE_SIZE + ty) + 0.5f) * span;
					const Vector3 dir = inv_rows.xform(Vector3(u * 2.0f - 1.0f, v * 2.0f - 1.0f, 1.0f));
					const float denom = float(normal.dot(dir));
					if (!(denom < -1e-5f)) {
						continue;
					}
					// Plane passes through origin: dot(normal, light_pos + t * dir) = 0 -> t = -dot(normal, light_pos) / denom.
					const float hit_t = -float(normal.dot(spot_xf.origin)) / denom;
					if (!(hit_t > 0.0f)) {
						continue;
					}
					const uint32_t px = (page % ProjectionScene::GRID) * VSM::PAGE_SIZE + tx;
					const uint32_t py = (page / ProjectionScene::GRID) * VSM::PAGE_SIZE + ty;
					ramp.pool[uint64_t(py) * ramp.pool_width + px] = VSM::depth_pack(VSM::row_dot(map.rows[3], spot_xf.origin + dir * hit_t));
				}
			}
		}
		VSM::ProjectionInput in = ramp.input();
		in.footprint = map.texel_scale * 3.0f * 4.5f;
		const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_SPOT, 1);
		// Test both near axis and well off-axis toward the face corner.
		const Vector2 test_xz[] = { Vector2(0.0f, 0.0f), Vector2(0.8f, 0.6f), Vector2(-1.0f, -0.8f), Vector2(1.1f, -0.9f) };
		for (uint32_t i = 0; i < 4; i++) {
			const Vector3 pt(test_xz[i].x, slope_k * float(test_xz[i].x), test_xz[i].y);
			in.rays = 0;
			CHECK(VSM::shadow_local(in, 0, flags, pt, normal, spot_xf.origin, 0.0f) > 0.95f);
			in.rays = VSM::smrt_preset_rays(VSM::POOL_QUALITY_EPIC);
			in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC);
			in.noise = Vector2(float(i) * 0.23f + 0.1f, float(i) * 0.19f + 0.2f);
			CHECK(VSM::shadow_local(in, 0, flags, pt, normal, spot_xf.origin, 0.12f) > 0.95f);
		}
	}

	// 5) Bumpy/curved micro-facet regression guard: when a receiver's normal tilts sharply relative to the
	//    surrounding stored depth (e.g. photogrammetry stone columns where neighboring texels stay near
	//    the macro surface depth), uphill-only receiver-plane projection must never push init_depth behind
	//    the stored surface and cause false self-shadow acne.
	{
		const uint32_t count = 4;
		ProjectionScene flat_macro;
		flat_macro.slab_half = 0.0f; // No occluder — macro flat ground at y = 0.
		flat_macro.set_maps(sun_levels(count));
		flat_macro.allocate(0, 2);
		flat_macro.fill();
		VSM::ProjectionInput in = flat_macro.input();
		in.footprint = std::ldexp(1.0f, -8);
		const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count);
		const float tan_half = VSM::directional_tan_half_angle(1.0f - Math::cos(Math::deg_to_rad(1.2f)));
		const Vector3 tilted_normal = Vector3(0.80f, 0.60f, 0.0f).normalized(); // n_dot_l = 0.60, |rp_slope| = 1.33.
		for (uint32_t i = 0; i < 16; i++) {
			const Vector3 pt(-0.1f + float(i) * 0.0013f, 0.0f, 0.02f);
			in.rays = 0;
			CHECK(sun_shadow(in, flags, pt, tilted_normal, 0.0f) == doctest::Approx(1.0f));
			in.rays = VSM::smrt_preset_rays(VSM::POOL_QUALITY_EPIC);
			in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC);
			in.noise = Vector2(float(i) / 16.0f, float((i * 5) % 16) / 16.0f);
			CHECK(sun_shadow(in, flags, pt, tilted_normal, tan_half) == doctest::Approx(1.0f));
		}
	}
}

TEST_CASE("[VSM] The shadow mask pass smooths the terminator of a surface made of flat triangles") {
	using namespace TestVirtualShadowMapProjection;

	// A cylinder of 48 flat sides, of a radius of 40.3 shadow texels, with its axis turned in the map. Its terminator falls
	// between a side that just faces the sun (N.L 0.02) and one that just faces away (N.L -0.11). Pixels are a fifth of a
	// texel. Positions on the surface are in texels: around the cylinder from the edge between those two, and along it.
	constexpr float TEXEL = 1.0f / 256.0f;
	constexpr float RADIUS = 40.3f;
	constexpr int SIDES = 48;
	const float step = 2.0f * float(Math::PI) / float(SIDES);
	const float turn_cos = Math::cos(0.31f);
	const float turn_sin = Math::sin(0.31f);
	const uint32_t count = 4;
	const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count);
	const float tan_half = Math::tan(Math::deg_to_rad(0.265f));
	Vector2 corners[SIDES + 1];
	for (int i = 0; i <= SIDES; i++) {
		const float angle = (float(i) + 0.37f) * step;
		corners[i] = Vector2(Math::sin(angle), Math::cos(angle)) * RADIUS;
	}
	const auto side_normal = [&](int p_side) {
		const float angle = (float(p_side) + 0.87f) * step;
		return Vector3(Math::sin(angle) * turn_cos, Math::cos(angle), Math::sin(angle) * turn_sin);
	};
	int away = 0;
	while (side_normal(away).y > 0.0f) {
		away++;
	}
	const float side_length = float(corners[0].distance_to(corners[1]));
	const auto side_at = [&](float p_around) { return away + int(Math::floor(p_around / side_length)); };
	const auto point_at = [&](float p_around, float p_along) {
		const int side = side_at(p_around);
		const Vector2 p = corners[side].lerp(corners[side + 1], p_around / side_length - float(side - away));
		return Vector3(p.x * turn_cos - p_along * turn_sin, p.y, p.x * turn_sin + p_along * turn_cos) * TEXEL;
	};
	ProjectionScene scene;
	scene.set_maps(sun_levels(count));
	scene.allocate(0, 2);
	fill_heights(scene, [&](float p_x, float p_z) {
		const float u = (p_x * turn_cos + p_z * turn_sin) / TEXEL;
		float y = -60.0f;
		for (int i = 0; i < SIDES; i++) {
			const Vector2 from = corners[i];
			const Vector2 to = corners[i + 1];
			if ((u - from.x) * (u - to.x) <= 0.0f && from.x != to.x) {
				y = MAX(y, float(from.y + (to.y - from.y) * (u - from.x) / (to.x - from.x)));
			}
		}
		return y * TEXEL;
	});
	enum Normal {
		NORMAL_UNKNOWN, // Not a triangle's as far as the caller knows.
		NORMAL_OWN,
		NORMAL_NEARBY, // What the mask pass does.
	};
	const auto lit_at = [&](float p_around, float p_along, Normal p_normal, float p_bias_scale) {
		VSM::ProjectionInput in = scene.input();
		in.footprint = 0.2f * TEXEL;
		in.rays = VSM::smrt_preset_rays(VSM::POOL_QUALITY_EPIC);
		in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC);
		in.bias_scale = p_bias_scale;
		in.skip_backface = false;
		const Vector3 point = point_at(p_around, p_along);
		const Vector3 normal = side_normal(side_at(p_around));
		float lit = 0.0f;
		for (uint32_t i = 0; i < 256; i++) {
			in.noise = Vector2((float(i % 16) + 0.5f) / 16.0f, (float(i / 16) + 0.5f) / 16.0f);
			Vector3 facet_normal = normal;
			if (p_normal == NORMAL_NEARBY) {
				const uint32_t other = (i * 167 + 43) % 256; // The mask pass picks the pixel with a noise value of its own.
				const Vector2 pick((float(other % 16) + 0.5f) / 16.0f, (float(other / 16) + 0.5f) / 16.0f);
				const float radius = VSM::smrt_facet_normal_radius(VSM::smrt_facet_texel_share(TEXEL, in.footprint), TEXEL, in.footprint);
				const Vector2i pixel = VSM::smrt_facet_normal_pixel(pick, radius);
				const float around = p_around + 0.2f * float(pixel.x);
				const Vector3 delta = point_at(around, p_along + 0.2f * float(pixel.y)) - point;
				facet_normal = VSM::smrt_facet_nearby_normal(delta, normal, side_normal(side_at(around)), radius, in.footprint);
			}
			in.facet_normal = p_normal == NORMAL_UNKNOWN ? nullptr : &facet_normal;
			in.facet_own_n_dot_l = normal.y;
			lit += VSM::shadow_directional(in, 0, flags, point, normal, tan_half) / 256.0f;
		}
		return lit;
	};

	// 1) On the side that faces away, the texels of the map do not show, and it is not lifted into the light.
	// 2) The two sides do not show either. The normal of a nearby pixel does this, not the wider jitter.
	for (const float bias_scale : { 1.0f, 0.45f }) {
		CAPTURE(bias_scale);
		const auto measure = [&](Normal p_normal, float &r_spread, float &r_mean) {
			r_spread = 0.0f;
			r_mean = 0.0f;
			uint32_t rows = 0;
			for (float around = 0.25f; around < side_length; around += 1.0f) {
				float sum = 0.0f;
				float squares = 0.0f;
				for (uint32_t i = 0; i < 24; i++) {
					const float lit = lit_at(around, 13.0f * (float(i) + 0.5f) / 24.0f, p_normal, bias_scale);
					sum += lit / 24.0f;
					squares += lit * lit / 24.0f;
				}
				r_mean += sum;
				r_spread += Math::sqrt(MAX(squares - sum * sum, 0.0f));
				rows++;
			}
			r_mean /= float(rows);
			r_spread /= float(rows);
		};
		float spread = 0.0f;
		float mean = 0.0f;
		measure(NORMAL_UNKNOWN, spread, mean);
		CHECK_MESSAGE(spread > 0.3f, "the scene shows the texels without the mask pass: ", spread);
		measure(NORMAL_NEARBY, spread, mean);
		CHECK_MESSAGE(spread < 0.1f, "spread over the texels ", spread);
		CHECK_MESSAGE(mean < (bias_scale < 1.0f ? 0.36f : 0.42f), "mean light ", mean);
		CHECK_MESSAGE(mean > 0.15f, "mean light ", mean);

		const auto side_step = [&](Normal p_normal) {
			float difference = 0.0f;
			for (uint32_t i = 0; i < 40; i++) {
				const float along = 13.0f * (float(i) + 0.5f) / 40.0f;
				difference += (lit_at(-0.1f, along, p_normal, bias_scale) - lit_at(0.1f, along, p_normal, bias_scale)) / 40.0f;
			}
			return difference;
		};
		const float own = side_step(NORMAL_OWN);
		CHECK_MESSAGE(own > 0.3f, "the scene shows the sides without the nearby normal: ", own);
		const float nearby = side_step(NORMAL_NEARBY);
		CHECK_MESSAGE(Math::abs(nearby) < 0.12f, "step in light between the sides ", nearby);
	}

	// 3) The nearby pixel is within 1.2 texels and 8 pixels. Its normal counts on the same surface only: not on a leaf in
	//    front of it, and not around a hard edge.
	{
		CHECK(VSM::smrt_facet_normal_radius(1.0f, 0.0625f, 0.0125f) == doctest::Approx(6.0f));
		CHECK(VSM::smrt_facet_normal_radius(0.5f, 0.0625f, 0.0125f) == doctest::Approx(3.0f));
		CHECK(VSM::smrt_facet_normal_radius(1.0f, 0.4f, 0.01f) == doctest::Approx(8.0f));
		int furthest = 0;
		Vector2 mean;
		for (uint32_t i = 0; i < 4096; i++) {
			const Vector2 noise((float(i % 64) + 0.5f) / 64.0f, (float(i / 64) + 0.5f) / 64.0f);
			const Vector2i pixel = VSM::smrt_facet_normal_pixel(noise, 6.0f);
			furthest = MAX(furthest, MAX(Math::abs(pixel.x), Math::abs(pixel.y)));
			mean += Vector2(pixel) / 4096.0f;
		}
		CHECK(furthest == 6);
		CHECK(mean.length() < 0.1f); // Within half a step of the 64 noise values.
		const Vector3 up(0, 1, 0);
		const Vector3 bent = Vector3(0.3f, 1.0f, 0.0f).normalized();
		const Vector3 wall = Vector3(1.0f, 0.4f, 0.0f).normalized();
		CHECK(VSM::smrt_facet_nearby_normal(Vector3(0.03f, 0.0f, 0.0f), up, bent, 6.0f, 0.0125f) == bent);
		CHECK(VSM::smrt_facet_nearby_normal(Vector3(0.0f, 0.1f, 0.0f), up, bent, 6.0f, 0.0125f) == up);
		CHECK(VSM::smrt_facet_nearby_normal(Vector3(0.03f, 0.0f, 0.0f), up, wall, 6.0f, 0.0125f) == up);
	}

	// 4) Nothing changes on a triangle that faces the sun by 0.6 or more, where one tap is read and in the distance the
	//    prefiltered levels cover. Where the texels are no larger than a pixel, only one that faces well away changes.
	{
		CHECK(VSM::smrt_facet_texel_share(TEXEL, TEXEL) == 0.0f);
		CHECK(VSM::smrt_facet_texel_share(TEXEL, 2.0f * TEXEL) == 0.0f);
		CHECK(VSM::smrt_facet_texel_share(1.5f * TEXEL, TEXEL) == doctest::Approx(0.5f));
		CHECK(VSM::smrt_facet_texel_share(5.0f * TEXEL, TEXEL) == 1.0f);

		ProjectionScene slab;
		slab.slab_half = 0.05f;
		slab.slab_height = 0.1f;
		slab.set_maps(sun_levels(count));
		slab.allocate(0, 2);
		slab.fill();
		ProjectionScene distant;
		distant.slab_x = 3.0f;
		distant.slab_half = 0.05f;
		distant.slab_height = 0.1f;
		distant.set_maps(sun_levels(count));
		distant.allocate(1, 2);
		distant.fill();
		uint32_t shadowed = 0;
		const auto changed = [&](float p_n_dot_l, uint32_t p_rays, float p_tan_half_angle, float p_share, bool p_prefiltered) {
			uint32_t different = 0;
			shadowed = 0;
			for (uint32_t i = 0; i < 200; i++) {
				VSM::ProjectionInput in = (p_prefiltered ? distant : slab).input();
				in.footprint = 0.2f * TEXEL;
				in.rays = p_rays;
				in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC);
				in.prefiltered_distant = p_prefiltered;
				in.facet_share = p_share;
				in.skip_backface = false; // As the mask pass.
				in.noise = Vector2(Math::fmod(float(i) * 0.61803f, 1.0f), Math::fmod(float(i) * 0.7548777f, 1.0f));
				const Vector3 normal(Math::sqrt(1.0f - p_n_dot_l * p_n_dot_l), p_n_dot_l, 0.0f);
				const Vector3 point((p_prefiltered ? 3.02f : 0.02f) + float(i) * 0.0002f, 0.0f, 0.01f);
				const uint32_t light_flags = p_prefiltered ? VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, VSM::PREFILTERED_DISTANT_LEVELS + 1) : flags;
				const float before = VSM::shadow_directional(in, 0, light_flags, point, normal, p_tan_half_angle);
				in.facet_normal = &normal;
				different += VSM::shadow_directional(in, 0, light_flags, point, normal, p_tan_half_angle) != before ? 1u : 0u;
				shadowed += before < 1.0f ? 1u : 0u;
			}
			return different;
		};
		for (const float n_dot_l : { 0.6f, 0.8f, 1.0f }) {
			CHECK(changed(n_dot_l, 8, tan_half, 1.0f, false) == 0u);
			CHECK(shadowed > 0u);
		}
		CHECK(changed(0.45f, 8, tan_half, 1.0f, false) > 0u);
		CHECK(changed(0.45f, 8, tan_half, 0.0f, false) == 0u);
		CHECK(changed(-0.2f, 8, tan_half, 1.0f, false) > 0u);
		// A triangle that faces away darkens with any size of texel, but later where they are no larger than a pixel.
		CHECK(changed(-0.15f, 8, tan_half, 1.0f, false) > 0u);
		CHECK(changed(-0.15f, 8, tan_half, 0.0f, false) == 0u);
		CHECK(changed(-0.4f, 8, tan_half, 0.0f, false) > 0u);
		CHECK(changed(0.45f, 0, tan_half, 1.0f, false) == 0u);
		CHECK(changed(0.45f, 8, 0.0f, 1.0f, false) == 0u);
		CHECK(changed(0.45f, 8, tan_half, 1.0f, true) == 0u);
		CHECK(shadowed > 0u);

		// The rule follows the triangle's normal alone, not the normal the ray was prepared with.
		const Vector3 prepared(Math::sqrt(1.0f - 0.49f), 0.7f, 0.0f);
		const Vector3 triangle(0.0f, 0.2f, Math::sqrt(1.0f - 0.04f));
		uint32_t different = 0;
		for (uint32_t i = 0; i < 200; i++) {
			VSM::ProjectionInput in = slab.input();
			in.footprint = 0.2f * TEXEL;
			in.rays = 8;
			in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC);
			in.noise = Vector2(Math::fmod(float(i) * 0.61803f, 1.0f), Math::fmod(float(i) * 0.7548777f, 1.0f));
			in.facet_normal = &triangle;
			const Vector3 point(0.02f + float(i) * 0.0002f, 0.0f, 0.01f);
			different += VSM::shadow_directional(in, 0, flags, point, prepared, tan_half) != VSM::shadow_directional(in, 0, flags, point, triangle, tan_half) ? 1u : 0u;
		}
		CHECK(different == 0u);
	}

	// 5) Open ground under a sun of 1 to 3 degrees stays lit. Without any normal offset it would shadow itself.
	for (const float elevation : { 1.0f, 2.0f, 3.0f }) {
		const float slope = Math::tan(Math::deg_to_rad(90.0f - elevation));
		const Vector3 normal = Vector3(-slope, 1.0f, 0.0f).normalized();
		ProjectionScene ground;
		ground.set_maps(sun_levels(count));
		ground.allocate(0, 2);
		fill_heights(ground, [&](float p_x, float) { return slope * p_x; });
		VSM::ProjectionInput in = ground.input();
		in.footprint = 0.2f * TEXEL;
		in.rays = VSM::smrt_preset_rays(VSM::POOL_QUALITY_EPIC);
		in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC);
		in.bias_scale = 0.45f;
		in.facet_normal = &normal;
		float lit = 0.0f;
		for (uint32_t i = 0; i < 1024; i++) {
			in.noise = Vector2((float(i % 8) + 0.5f) / 8.0f, (float(i / 8 % 8) + 0.5f) / 8.0f);
			const float x = float(i / 64) * 0.00031f;
			lit += VSM::shadow_directional(in, 0, flags, Vector3(x, slope * x, 0.05f), normal, tan_half) / 1024.0f;
		}
		CHECK_MESSAGE(lit > 0.99f, "sun at ", elevation, " degrees: ", lit);
	}

	// 6) A plane that faces away from the sun, with smooth normals that do not: a leaf card, or a rock with bent normals. The
	//    map alone lets light through in the pattern of its texels, more the further the plane turns. The rule leaves some
	//    even light where the plane only just faces away and none from SMRT_FACET_DARK_NDL on.
	{
		float before = 1.0f;
		for (const float n_dot_l : { -0.05f, -0.1f, -0.15f, -0.2f, -0.26f, VSM::SMRT_FACET_DARK_NDL, -0.5f, -0.7f }) {
			const float side = Math::sqrt(1.0f - n_dot_l * n_dot_l);
			const float slope = -side / n_dot_l;
			const Vector3 normal(side * turn_cos, n_dot_l, side * turn_sin);
			ProjectionScene sheet;
			sheet.set_maps(sun_levels(count));
			sheet.allocate(0, 2);
			bool casts = true;
			const auto fill = [&]() {
				fill_heights(sheet, [&](float p_x, float p_z) {
					return (casts ? CLAMP((p_x * turn_cos + p_z * turn_sin) / TEXEL * slope, -60.0f, 60.0f) : -60.0f) * TEXEL;
				});
			};
			fill();
			const auto measure = [&](bool p_rule, float p_share, float &r_mean, float &r_spread) {
				r_mean = 0.0f;
				float squares = 0.0f;
				for (uint32_t place = 0; place < 64; place++) {
					const float along = 13.0f * (float(place) + 0.5f) / 64.0f;
					const float across = (-4.0f + 8.0f * float((place * 29) % 64) / 64.0f) * n_dot_l;
					const Vector3 point = Vector3(across * turn_cos - along * turn_sin, across * slope, across * turn_sin + along * turn_cos) * TEXEL;
					float lit = 0.0f;
					for (uint32_t i = 0; i < 64; i++) {
						VSM::ProjectionInput in = sheet.input();
						in.footprint = 0.2f * TEXEL;
						in.rays = VSM::smrt_preset_rays(VSM::POOL_QUALITY_EPIC);
						in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC);
						in.skip_backface = false;
						in.noise = Vector2((float(i % 8) + 0.5f) / 8.0f, (float(i / 8) + 0.5f) / 8.0f);
						in.facet_normal = p_rule ? &normal : nullptr;
						in.facet_share = p_share;
						lit += VSM::shadow_directional(in, 0, flags, point, normal, tan_half) / 64.0f;
					}
					r_mean += lit / 64.0f;
					squares += lit * lit / 64.0f;
				}
				r_spread = Math::sqrt(MAX(squares - r_mean * r_mean, 0.0f));
			};
			CAPTURE(n_dot_l);
			float mean = 0.0f;
			float spread = 0.0f;
			measure(false, 0.0f, mean, spread);
			CHECK_MESSAGE(spread > 0.15f, "the scene shows the texels without the rule: ", spread);
			measure(true, 1.0f, mean, spread);
			CHECK_MESSAGE(spread < 0.1f, "spread over the texels ", spread);
			CHECK_MESSAGE(mean < before + 0.02f, "mean light ", mean, " after ", before);
			CHECK((n_dot_l > VSM::SMRT_FACET_DARK_NDL ? mean > 0.0f : mean == 0.0f));
			before = mean;
			// The size of the texels does not matter once the plane has turned further by the FINE N.L.
			if (n_dot_l <= VSM::SMRT_FACET_DARK_NDL - VSM::SMRT_FACET_FINE_NDL) {
				for (const float share : { 0.0f, 0.5f }) {
					measure(true, share, mean, spread);
					CHECK_MESSAGE(mean == 0.0f, "at a share of ", share, " mean light ", mean);
				}
			}
			// Out of the shadow map, over ground 60 texels below: lit as without the rule.
			casts = false;
			fill();
			measure(true, 1.0f, mean, spread);
			CHECK_MESSAGE(mean == 1.0f, "a sheet that casts no shadow gets ", mean);
		}
	}

	// 7) The same sheet, not in the map, close over flat ground that is: grass with its shadows off. From three
	//    texels on the ground is not taken for the sheet, at two only in a few places of one turned little from the light.
	{
		ProjectionScene ground;
		ground.set_maps(sun_levels(count));
		ground.allocate(0, 2);
		fill_heights(ground, [&](float, float) { return 0.0f; });
		for (const float n_dot_l : { -0.2f, -0.3f, -0.5f, -0.7f }) {
			const float side = Math::sqrt(1.0f - n_dot_l * n_dot_l);
			const Vector3 normal(side * turn_cos, n_dot_l, side * turn_sin);
			for (const float share : { 0.0f, 1.0f }) {
				for (const float height : { 2.0f, 3.0f, 4.0f, 6.0f }) {
					float lit = 0.0f;
					for (uint32_t i = 0; i < 256; i++) {
						VSM::ProjectionInput in = ground.input();
						in.footprint = 0.2f * TEXEL;
						in.rays = VSM::smrt_preset_rays(VSM::POOL_QUALITY_EPIC);
						in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC);
						in.skip_backface = false;
						in.noise = Vector2((float(i % 8) + 0.5f) / 8.0f, (float(i / 8 % 8) + 0.5f) / 8.0f);
						in.facet_normal = &normal;
						in.facet_share = share;
						const Vector3 point = Vector3(0.137f * float(i % 16), height, 0.059f * float(i)) * TEXEL;
						lit += VSM::shadow_directional(in, 0, flags, point, normal, tan_half) / 256.0f;
					}
					CHECK_MESSAGE(lit > (height > 3.0f ? 0.99f : 0.9f), "N.L ", n_dot_l, ", ", height, " texels over the ground, share ", share, ": ", lit);
				}
			}
		}
	}

	// 8) A ridge between a side that faces the sun and one that does not: the nearby normal must not darken the lit side.
	for (const float n_dot_l : { 0.2f, 0.35f, 0.55f }) {
		const Vector2 lit_normal(Math::sqrt(1.0f - n_dot_l * n_dot_l), n_dot_l);
		const Vector2 far_normal(Math::sqrt(1.0f - 0.09f), -0.3f);
		REQUIRE(lit_normal.dot(far_normal) > VSM::SMRT_FACET_EDGE_COS);
		ProjectionScene ridge;
		ridge.set_maps(sun_levels(count));
		ridge.allocate(0, 2);
		fill_heights(ridge, [&](float p_x, float p_z) {
			const float u = (p_x * turn_cos + p_z * turn_sin) / TEXEL;
			return (u <= 0.0f ? MIN(-u * lit_normal.x / lit_normal.y, 60.0f) : -60.0f) * TEXEL;
		});
		const auto world = [&](const Vector2 &p_normal) { return Vector3(p_normal.x * turn_cos, p_normal.y, p_normal.x * turn_sin); };
		const Vector3 own = world(lit_normal);
		const Vector3 far_side = world(far_normal);
		CAPTURE(n_dot_l);
		for (const float from_edge : { 0.1f, 0.6f }) {
			float lit = 0.0f;
			for (uint32_t i = 0; i < 1024; i++) {
				VSM::ProjectionInput in = ridge.input();
				in.footprint = 0.2f * TEXEL;
				in.rays = VSM::smrt_preset_rays(VSM::POOL_QUALITY_EPIC);
				in.steps = VSM::smrt_preset_steps(VSM::POOL_QUALITY_EPIC);
				in.skip_backface = false;
				in.noise = Vector2((float(i % 8) + 0.5f) / 8.0f, (float(i / 8 % 8) + 0.5f) / 8.0f);
				in.facet_own_n_dot_l = n_dot_l;
				// The picked pixel is up to 1.2 texels away, on the far side of the edge or not.
				const float pick = from_edge + 1.2f * ((float((i * 167 + 43) % 256) + 0.5f) / 128.0f - 1.0f);
				in.facet_normal = pick > 0.0f ? &own : &far_side;
				const Vector2 across = Vector2(-lit_normal.y, lit_normal.x) * from_edge;
				const float along = 13.0f * float(i) / 1024.0f;
				const Vector3 point = Vector3(across.x * turn_cos - along * turn_sin, across.y, across.x * turn_sin + along * turn_cos) * TEXEL;
				lit += VSM::shadow_directional(in, 0, flags, point, own, tan_half) / 1024.0f;
			}
			CHECK_MESSAGE(lit > 0.8f, from_edge, " texels from the edge: ", lit);
		}
	}

	// 9) Only the mask pass knows the triangle. The others pass a smooth or a normal-mapped normal. No test here runs the
	//    shader's copy, so the lines that carry the rule are looked up (tests/vsm/facets.gd renders it).
	const String shaders = "servers/rendering/renderer_rd/shaders/";
	const String mask = FileAccess::get_file_as_string(shaders + "vsm_shadow_mask.glsl");
	for (const char *line : {
				 "if (len2 > 1.0e-12 * dot(dx, dx) * dot(dy, dy)) {",
				 "vec3 to_camera = vsm_projection.data.footprint.x > 0.0 ? -p_view_pos : vec3(0.0, 0.0, 1.0);",
				 "r_triangle = true;",
				 "float foretold_depth = 2.0 * near_depth - far_depth;",
				 "side_line = dot(miss, miss) < VSM_SMRT_FACET_LINE_MISS * VSM_SMRT_FACET_LINE_MISS * min(first2, dot(second, second));",
				 "miss2 = min(first2, dot(miss, miss));",
				 "if (best < 0.0 || miss2 < best) {",
				 "straight = straight && line;",
				 "return straight || abs(facing) > VSM_SMRT_FACET_FACING_COS;",
				 "return mask_triangle_normal(uvec2(q), view_pos, normal) && dot(normal, p_normal) > VSM_SMRT_FACET_EDGE_COS ? normal : p_normal;",
				 "world_normal = mask_geometric_normal(px, depth, view_pos, shading_normal, triangle);",
				 "float facet = smrt ? vsm_smrt_facet_texel_share(dir_state.texel, footprint) : 0.0;",
				 "if (smrt && (!triangle || dot(world_normal, light.dir_size.xyz) < (facet > 0.0 ? VSM_SMRT_FACET_NDL_MAX : -VSM_SMRT_FACET_FINE_NDL))) {",
				 "own_normal = certain ? own_normal : world_normal;",
				 "float own_n_dot_l = dot(own_normal, light.dir_size.xyz);",
				 "if (triangle || (certain && own_n_dot_l < 0.0)) {",
				 "smrt_world = world_pos; // The screen trace",
				 "if (certain) {",
				 "float radius = facet * min(VSM_SMRT_FACET_NORMAL_TEXELS * dir_state.texel / max(footprint, 1.0e-6), VSM_SMRT_FACET_NORMAL_MAX_PIXELS);",
				 "normal = mask_nearby_normal(px, world_pos, own_normal, pick, radius, footprint);",
				 "vsm_smrt_dir_facet(dir_state, smrt_world, normal, facet, bias_scale);",
				 "dir_state.light = vsm_smrt_facet_light(dir_state, normal, own_n_dot_l, facet);",
				 "} else if (dir_state.light <= 0.0) {",
				 "pixel_shadow = dir_state.light * float(probe_lit) * 0.5;",
		 }) {
		CHECK_MESSAGE(mask.contains(line), "vsm_shadow_mask.glsl: ", line);
	}
	CHECK(mask.count("pixel_shadow = dir_state.light * float(probe_lit) / float(dir_state.rays);") == 2);
	const String smrt = FileAccess::get_file_as_string(shaders + "vsm_smrt_inc.glsl");
	for (const char *line : {
				 "return clamp(p_texel / max(p_footprint, 1.0e-6) - 1.0, 0.0, 1.0);",
				 "float share = p_share * (1.0 - clamp((n_dot_l - VSM_SMRT_FACET_NDL_MIN) / (VSM_SMRT_FACET_NDL_MAX - VSM_SMRT_FACET_NDL_MIN), 0.0, 1.0));",
				 "mix(1.0, VSM_SMRT_FACET_NORMAL_BIAS_SCALE, share) * clamp(p_bias_scale, 0.25, 1.0) * sqrt(max(1.0 - n_dot_l * n_dot_l, 0.0));",
				 "r_state.sub_scale = n_dot_l > 0.0 ? clamp((n_dot_l - 0.15) * 2.5, 0.0, 1.0) : p_share;",
				 "r_state.sub_width = mix(1.0, VSM_SMRT_FACET_JITTER_TEXELS, share);",
				 "r_state.light = 1.0;",
				 "vec2 to_center = (vec2(0.5) - fract(p_state.t / (stored_texel * p_state.texels_per_meter))) * stored_texel;",
				 "r_state.facet_offset = offset;",
				 "vec2 outward = vec2(dot(p_normal, level0.row0.xyz), dot(p_normal, level0.row1.xyz)) * level0.texel_scale;",
				 "float plane = p_state.depth + (dot(outward, to_center) + p_state.facet_offset) / min(p_n_dot_l, -0.05);",
				 "if (stored < max(p_state.depth, plane + stored_texel)) {",
				 "inward, p_state.level, p_state.mip, stored, stored_texel) && stored < p_state.depth;",
				 "vec2 inward = p_state.t - outward * (VSM_SMRT_FACET_INWARD_TEXELS * p_state.scale / max(length(outward), 1.0e-6));",
				 "float light = clamp(1.0 - (n_dot_l + VSM_SMRT_FACET_FINE_NDL * (1.0 - p_share)) / VSM_SMRT_FACET_DARK_NDL, 0.0, 1.0);",
				 "light = mix(light, 1.0, clamp(p_own_n_dot_l / VSM_SMRT_FACET_LIT_NDL, 0.0, 1.0));",
				 "return light < 1.0 && vsm_smrt_facet_in_map(p_state, p_normal, n_dot_l) ? light : 1.0;",
		 }) {
		CHECK_MESSAGE(smrt.contains(line), "vsm_smrt_inc.glsl: ", line);
	}
	for (const char *path : { "forward_clustered/scene_forward_clustered.glsl", "scene_forward_lights_inc.glsl", "effects/ml_trace_vsm.glsl" }) {
		const String source = FileAccess::get_file_as_string(shaders + path);
		CHECK_FALSE(source.is_empty());
		CHECK_FALSE(source.contains("vsm_smrt_dir_facet("));
		CHECK_FALSE(source.contains("vsm_smrt_facet_light("));
	}
	const String defines = VSM::get_glsl_defines();
	for (const char *name : { "JITTER_TEXELS 2.0", "NORMAL_BIAS_SCALE 0.5", "NDL_MIN 0.3", "NDL_MAX 0.6", "DARK_NDL -0.4", "LIT_NDL 0.15", "FINE_NDL 0.2", "INWARD_TEXELS 1.5", "LINE_MISS 0.1", "FACING_COS 0.3", "EDGE_COS 0.5", "NORMAL_TEXELS 1.2", "NORMAL_MAX_PIXELS 8.0" }) {
		CHECK(defines.contains(String("#define VSM_SMRT_FACET_") + name));
	}
}

// GodotNext: vsm_nanite (#217, plan §21.3 contract S4). CPU reference tests for VSM x Nanite:
// layout/setting contracts, page-mip projected error matching P5's texel rule, world/local AABB
// per-page culling, 1-level 8x8 per-page max-depth Hi-Z build & occlusion, SW/HW triangle-size
// routing, perspective-correct 1/w software depth raster, static/dynamic layer hook, and shared
// RASTER_BIN_TABLE parity with #155.

namespace TestVSMNanite {

using VSM = RendererVirtualShadowMapStorage;
using VMS = RendererVirtualMeshStorage;

void fill_xform_rows(const Transform3D &p_xform, float r_rows[3][4]) {
	for (int r = 0; r < 3; r++) {
		r_rows[r][0] = float(p_xform.basis.rows[r][0]);
		r_rows[r][1] = float(p_xform.basis.rows[r][1]);
		r_rows[r][2] = float(p_xform.basis.rows[r][2]);
		r_rows[r][3] = float(p_xform.origin[r]);
	}
}

} // namespace TestVSMNanite

TEST_CASE("[VSM][NextGeo] Layout, capacities, provisional settings and shared RASTER_BIN_TABLE parity (#217)") {
	using namespace RendererRD;
	using namespace TestVSMNanite;

	CHECK_EQ(sizeof(NextGeoVSMMapMeta), size_t(16));
	CHECK_EQ(sizeof(NextGeoVSMParams), size_t(368));
	CHECK_EQ(sizeof(NextGeoVSMCounters), size_t(160));
	CHECK_EQ(NEXTGEO_VSM_HIZ_PAGE_SIZE, 8u);
	CHECK_EQ(NEXTGEO_VSM_HIZ_BLOCK_SIZE, 8u);
	CHECK(NEXTGEO_VSM_CLUSTER_CAPACITY <= (1u << 21));
	CHECK_EQ(NEXTGEO_VSM_COUNTER_CLUSTER_COUNT, 11u);
	CHECK_EQ(NEXTGEO_VSM_COUNTER_SW_CLUSTERS, 12u);
	CHECK_EQ(NEXTGEO_VSM_COUNTER_SW_WRITES, 20u);
	CHECK_EQ(NEXTGEO_VSM_COUNTER_SINK, 21u);
	CHECK_EQ(NEXTGEO_VSM_COUNTER_HIZ_PAGES_BUILT, 22u);
	CHECK_EQ(offsetof(NextGeoVSMCounters, dirty_page_slice), size_t(31u * sizeof(uint32_t)));
	CHECK_EQ(NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX, 4096u);
	CHECK_EQ(NEXTGEO_VSM_DIRTY_PAGE_SLICE_MIN, 1u);

	// Provisional SW/HW switch threshold clamping.
	CHECK_EQ(nextgeo_vsm_sw_switch_texels(0.0f), 0.0f);
	CHECK_EQ(nextgeo_vsm_sw_switch_texels(-5.0f), 0.0f);
	CHECK_EQ(nextgeo_vsm_sw_switch_texels(NAN), 0.0f);
	CHECK_EQ(nextgeo_vsm_sw_switch_texels(INFINITY), 0.0f);
	CHECK_EQ(nextgeo_vsm_sw_switch_texels(NEXTGEO_VSM_DEFAULT_SW_MAX_EDGE_TEXELS), doctest::Approx(8.0f));
	CHECK_EQ(nextgeo_vsm_sw_switch_texels(128.0f), doctest::Approx(float(NEXTGEO_SW_FULL_PRECISION_EXTENT_PX)));

	// Project setting registered with provisional default 8.0.
	const ProjectSettings *ps = ProjectSettings::get_singleton();
	REQUIRE(ps != nullptr);
	CHECK(ps->has_setting("rendering/lights_and_shadows/virtual_shadows/nanite_sw_raster_max_edge_texels"));
	CHECK(double(ps->get_setting("rendering/lights_and_shadows/virtual_shadows/nanite_sw_raster_max_edge_texels")) == doctest::Approx(double(NEXTGEO_VSM_DEFAULT_SW_MAX_EDGE_TEXELS)));

	// Step 7: every visibility entry in RASTER_BIN_TABLE has a matching VSM entry with identical bin kind.
	uint32_t vsm_entries = 0;
	for (uint32_t i = 0; i < VMS::RASTER_BIN_TABLE_SIZE; i++) {
		const VMS::RasterBinEntry &entry = VMS::RASTER_BIN_TABLE[i];
		if (entry.pass == VMS::RASTER_PASS_VSM) {
			vsm_entries++;
		}
		const VMS::RasterPass other = entry.pass == VMS::RASTER_PASS_VISIBILITY ? VMS::RASTER_PASS_VSM : VMS::RASTER_PASS_VISIBILITY;
		const int32_t twin = VMS::find_raster_bin_entry(entry.features, other);
		REQUIRE(twin >= 0);
		CHECK_EQ(uint32_t(VMS::RASTER_BIN_TABLE[twin].bin), uint32_t(entry.bin));
	}
	CHECK(vsm_entries > 0u);
	CHECK_EQ(VMS::resolve_raster_bin(0u, VMS::RASTER_PASS_VSM), int32_t(VMS::RASTER_BIN_FIXED));
	CHECK_EQ(VMS::resolve_raster_bin(VMS::RASTER_FEATURE_MASKED, VMS::RASTER_PASS_VSM), int32_t(VMS::RASTER_BIN_PROGRAMMABLE));
	CHECK_EQ(VMS::resolve_raster_bin(VMS::RASTER_FEATURE_VERTEX_OFFSET, VMS::RASTER_PASS_VSM), int32_t(VMS::RASTER_BIN_PROGRAMMABLE));
	CHECK_EQ(VMS::resolve_raster_bin(VMS::RASTER_FEATURE_MASKED | VMS::RASTER_FEATURE_VERTEX_OFFSET, VMS::RASTER_PASS_VSM), int32_t(VMS::RASTER_BIN_PROGRAMMABLE));
}

TEST_CASE("[VSM][NextGeo] Adaptive dirty-page slice backs off on overflow and holds while draining (#223)") {
	using namespace RendererRD;

	// Initial cold state (0) starts at MAX (4096) and stays at MAX on clean frames so cleared dirty
	// pages are never truncated into unshadowed holes when queues do not overflow.
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(0u, 0u, 0u), NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX);
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX, 1396u, 0u), NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX);
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX, 4096u, 0u), NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX);

	// Dense overflow halves from the active page count (min(prev_slice, prev_dirty)) in one step.
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX, 400u, 1u), 200u);
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(128u, 400u, 1u), 64u);
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(64u, 400u, 12u), 32u);
	// Sub-slice overflow (e.g. 50 very dense pages with slice=128) halves from 50 -> 25 rather than 64.
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(128u, 50u, 1u), 25u);
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(25u, 50u, 1u), 12u);

	// Clean frame while still draining deferred pages holds the working slice when busy (> 50% load),
	// grows +25% on moderate load (<= 50%), and grows +50% on light load (<= 25%) so a transient coarse-page
	// spike cannot trap the slice at a tiny value (e.g. 2 pages/frame) or livelock 64 <-> 128 on doubling.
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(32u, 200u, 0u), 32u);
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(25u, 40u, 0u), 25u);
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(2u, 2000u, 0u, false), 2u);
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(2u, 2000u, 0u, true), 3u);
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(64u, 2000u, 0u, true), 96u);
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(64u, 2000u, 0u, false, 0u, true), 80u);
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(6u, 2000u, 0u, false, 0u, true), 7u);
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(2u, 2000u, 1u, true), 1u);

	// Once all remaining dirty pages fit inside the slice cleanly:
	// - busy (> 50% load) holds the working slice (never blows back up to 4096 on busy frames),
	// - moderate (<= 50% load) grows +25%,
	// - light load (<= 25% load or dirty == 0) doubles back toward MAX.
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(32u, 32u, 0u), 32u);
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(32u, 32u, 0u, false, 0u, true), 40u);
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(32u, 32u, 0u, true), 64u);
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(64u, 0u, 0u), 128u);
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(25u, 10u, 0u), 25u);
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(25u, 10u, 0u, true), 50u);
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(2048u, 0u, 0u), NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX);
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(3000u, 0u, 0u), NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX);

	// Absorbed round-0 overflow (overflow > 0, residual == 0) holds the working slice instead of halving.
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(160u, 160u, 12u, false, 0u, false, 0u), 160u);
	// Residual overflow (residual > 0) halves from active pages just like unrecovered overflow.
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(160u, 160u, 12u, false, 0u, false, 3u), 80u);

	// Floor at 1 page/frame; clamping defends against corrupt/oversized input.
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(2u, 2u, 1u), 1u);
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(1u, 1u, 99u), 1u);
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(99999u, 0u, 0u), NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX);

	// End-to-end dense burst simulation: 300 dirty pages where >20 pages/frame overflows cluster capacity.
	// Must back off automatically, drain all 300 pages cleanly with zero livelock, and recover to MAX.
	uint32_t remaining = 300u;
	uint32_t slice = 0u;
	uint32_t prev_dirty = 0u;
	uint32_t prev_overflow = 0u;
	uint32_t frames = 0u;
	while (remaining > 0u && frames < 64u) {
		slice = nextgeo_vsm_next_dirty_page_slice(slice, prev_dirty, prev_overflow);
		const uint32_t active = MIN(remaining, slice);
		prev_dirty = remaining;
		if (active > 20u) {
			// Overflowing frame re-dirties all active pages (worst-case livelock scenario).
			prev_overflow = active;
		} else {
			prev_overflow = 0u;
			remaining -= active;
		}
		frames++;
	}
	CHECK_EQ(remaining, 0u);
	CHECK_EQ(slice, 18u);
	CHECK(frames < 32u);
	// Recovery after burst drains to zero.
	for (int i = 0; i < 10; i++) {
		slice = nextgeo_vsm_next_dirty_page_slice(slice, prev_dirty, prev_overflow);
		prev_dirty = 0u;
		prev_overflow = 0u;
	}
	CHECK_EQ(slice, NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX);

	// Learned static-invalidation pre-clear budget tracks overflow-safe directional slice,
	// stays unlimited (0) on non-overflowing scenes, throttles to 1 while a redraw_marks backlog
	// drains, leaves 25% headroom for new/scrolled pages in steady state, and relaxes back to 0
	// once sustained light-load frames clear the queue headroom check.
	{
		NextGeoVSMCounters c = {};
		c.dirty_page_slice = NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX;
		uint32_t learned = nextgeo_vsm_update_learned_static_slice(0u, c, NEXTGEO_VSM_NODE_CAPACITY, NEXTGEO_VSM_GROUP_CAPACITY, NEXTGEO_VSM_CLUSTER_CAPACITY);
		CHECK_EQ(learned, 0u);
		CHECK_EQ(nextgeo_vsm_static_invalidation_budget(learned, 0u), 0u);

		// Overflow shrinks GPU slice to 128: learned cap locks to 128 -> budget=1 while draining redraw_marks, 96 once drained.
		c.dirty_page_slice = 128u;
		c.dirty_pages = 4000u;
		c.redraw_marks = 3872u;
		c.cluster_count = NEXTGEO_VSM_CLUSTER_CAPACITY / 2u;
		learned = nextgeo_vsm_update_learned_static_slice(learned, c, NEXTGEO_VSM_NODE_CAPACITY, NEXTGEO_VSM_GROUP_CAPACITY, NEXTGEO_VSM_CLUSTER_CAPACITY);
		CHECK_EQ(learned, 128u);
		CHECK_EQ(nextgeo_vsm_static_invalidation_budget(learned, c.redraw_marks), 1u);
		CHECK_EQ(nextgeo_vsm_static_invalidation_budget(learned, 0u), 96u);

		// Steady busy frame (50% cluster load, redraw_marks=0) holds learned slice at 128 (no sawtooth).
		c.dirty_pages = 96u;
		c.redraw_marks = 0u;
		learned = nextgeo_vsm_update_learned_static_slice(learned, c, NEXTGEO_VSM_NODE_CAPACITY, NEXTGEO_VSM_GROUP_CAPACITY, NEXTGEO_VSM_CLUSTER_CAPACITY);
		CHECK_EQ(learned, 128u);

		// Sustained light load (<= 25% of every queue with >= learned/2 dirty pages) doubles learned slice back to unlimited (0).
		c.cluster_count = 1000u;
		for (int i = 0; i < 6; i++) {
			c.dirty_pages = MAX(learned >> 1u, 1u);
			learned = nextgeo_vsm_update_learned_static_slice(learned, c, NEXTGEO_VSM_NODE_CAPACITY, NEXTGEO_VSM_GROUP_CAPACITY, NEXTGEO_VSM_CLUSTER_CAPACITY);
			c.dirty_page_slice = nextgeo_vsm_next_dirty_page_slice(c.dirty_page_slice, c.dirty_pages, 0u, true);
		}
		CHECK_EQ(learned, 0u);
		CHECK_EQ(nextgeo_vsm_static_invalidation_budget(learned, 0u), 0u);
	}
}

TEST_CASE("[VSM][NextGeo] Compact dirty-map slice cap and dedicated deferral pass mark only deferred pages (#317)") {
	using namespace RendererRD;

	// 4 directional maps (map 0: 10 dirty, map 1: 0 dirty, map 2: 15 dirty, map 3: 5 dirty -> 30 dir pages across 3 active maps)
	// + 3 local maps (map 4: 8 dirty, map 5: 0 dirty, map 6: 12 dirty -> 20 local pages across 2 active maps).
	constexpr uint32_t TABLE_MAPS = 7u;
	constexpr uint32_t POOL_PAGES = 256u;
	const uint32_t grid_width = uint32_t(VSM::pool_page_grid(POOL_PAGES).x);
	VSM::MapData maps[TABLE_MAPS];
	const Basis sun_basis;
	for (uint32_t m = 0u; m < 4u; m++) {
		maps[m] = VSM::map_data_clipmap(sun_basis, m, Vector2i(-32, -32), 100.0f);
	}
	const Transform3D spot_xf(Basis::from_euler(Vector3(Math::deg_to_rad(-90.0f), 0.0f, 0.0f)), Vector3(0.0f, 6.0f, 0.0f));
	for (uint32_t m = 4u; m < TABLE_MAPS; m++) {
		maps[m] = VSM::map_data_face(VSM::MAP_KIND_SPOT, 0u, spot_xf, 16.0f, 45.0f);
	}

	const uint32_t counts[TABLE_MAPS] = { 10u, 0u, 15u, 5u, 8u, 0u, 12u };
	uint32_t offsets[TABLE_MAPS] = {};
	uint32_t compact_maps[TABLE_MAPS] = {};
	uint32_t dir_pages = 0u;
	uint32_t local_pages = 0u;
	uint32_t dir_maps = 0u;
	uint32_t local_maps = 0u;
	VSM::build_compact_dirty_maps(maps, TABLE_MAPS, counts, offsets, compact_maps, dir_pages, local_pages, dir_maps, local_maps);
	CHECK_EQ(dir_pages, 30u);
	CHECK_EQ(local_pages, 20u);
	CHECK_EQ(dir_maps, 3u);
	CHECK_EQ(local_maps, 2u);

	LocalVector<VSM::DirtyPageRecord> dirty;
	dirty.resize(dir_pages + local_pages);
	uint32_t phys = 0u;
	for (uint32_t m = 0u; m < TABLE_MAPS; m++) {
		for (uint32_t i = 0u; i < counts[m]; i++) {
			VSM::DirtyPageRecord &rec = dirty[offsets[m] + i];
			rec.map = m;
			rec.packed_page = 0u | ((i & 63u) << 8u) | (0u << 16u);
			rec.phys_entry = VSM::entry_pack(phys % grid_width, phys / grid_width, 0u);
			rec.flags = VSM::ENTRY_DIRTY_STATIC;
			phys++;
		}
	}

	LocalVector<uint32_t> page_table;
	page_table.resize(TABLE_MAPS * VSM::ENTRIES_PER_MAP);
	memset(page_table.ptr(), 0, page_table.size() * sizeof(uint32_t));
	LocalVector<uint32_t> dirty_mask;
	dirty_mask.resize(TABLE_MAPS * VSM::DIRTY_MASK_WORDS_PER_MAP);
	LocalVector<uint32_t> dirty_index;
	dirty_index.resize(POOL_PAGES);
	memset(dirty_index.ptr(), 0xFF, dirty_index.size() * sizeof(uint32_t));
	VSM::build_dirty_mask_and_index(dirty.ptr(), dirty.size(), TABLE_MAPS, POOL_PAGES, grid_width, page_table.ptr(), dirty_mask.ptr(), dirty_index.ptr());

	// VSM_SETUP binary search for directional chain (coarsest-first: map 3 [0,5), map 2 [5,20), map 0 [20,30)):
	CHECK_EQ(compact_maps[0], 3u);
	CHECK_EQ(compact_maps[1], 2u);
	CHECK_EQ(compact_maps[2], 0u);
	CHECK_EQ(nextgeo_vsm_count_active_dirty_maps(compact_maps, offsets, TABLE_MAPS, 0u, dir_maps, 0u, 0u), 0u);
	CHECK_EQ(nextgeo_vsm_count_active_dirty_maps(compact_maps, offsets, TABLE_MAPS, 0u, dir_maps, 3u, 3u), 1u); // Mid map 3.
	CHECK_EQ(nextgeo_vsm_count_active_dirty_maps(compact_maps, offsets, TABLE_MAPS, 0u, dir_maps, 5u, 5u), 1u); // Exact end of map 3.
	CHECK_EQ(nextgeo_vsm_count_active_dirty_maps(compact_maps, offsets, TABLE_MAPS, 0u, dir_maps, 6u, 6u), 2u); // 1 page into map 2.
	CHECK_EQ(nextgeo_vsm_count_active_dirty_maps(compact_maps, offsets, TABLE_MAPS, 0u, dir_maps, 20u, 20u), 2u); // Exact end of map 2.
	CHECK_EQ(nextgeo_vsm_count_active_dirty_maps(compact_maps, offsets, TABLE_MAPS, 0u, dir_maps, 21u, 21u), 3u); // Into map 0.
	CHECK_EQ(nextgeo_vsm_count_active_dirty_maps(compact_maps, offsets, TABLE_MAPS, 0u, dir_maps, 30u, 30u), 3u); // All maps.

	// Local chain (d_begin=30, d_end=50, map offsets 30, 38):
	CHECK_EQ(nextgeo_vsm_count_active_dirty_maps(compact_maps, offsets, TABLE_MAPS, dir_maps, local_maps, 8u, 38u), 1u);
	CHECK_EQ(nextgeo_vsm_count_active_dirty_maps(compact_maps, offsets, TABLE_MAPS, dir_maps, local_maps, 9u, 39u), 2u);
	CHECK_EQ(nextgeo_vsm_count_active_dirty_maps(compact_maps, offsets, TABLE_MAPS, dir_maps, local_maps, 20u, 50u), 2u);

	// Dedicated VSM_DEFER on directional chain with slice = 14 (keeps coarsest map 3 [0,5), splits
	// boundary map 2 [5,20) at dirty_idx = 14, and defers finest map 0 [20,30)):
	// Pages [14, 30) (16 pages) must receive ENTRY_SCROLLED; pages [0, 14) and local pages [30, 50) stay untouched.
	const uint32_t dir_slice = 14u;
	const uint32_t redraw_marks = nextgeo_vsm_defer_slice_pages(dirty.ptr(), 0u, dir_pages, dir_slice, TABLE_MAPS, page_table.ptr());
	CHECK_EQ(redraw_marks, dir_pages - dir_slice);
	for (uint32_t idx = 0u; idx < dirty.size(); idx++) {
		const VSM::DirtyPageRecord &rec = dirty[idx];
		const uint32_t sx = (rec.packed_page >> 8u) & 0xFFu;
		const uint32_t sy = (rec.packed_page >> 16u) & 0xFFu;
		const uint32_t entry = page_table[VSM::entry_index(rec.map, rec.packed_page & 0xFFu, sx, sy)];
		const bool expect_scrolled = idx >= dir_slice && idx < dir_pages;
		CHECK_EQ((entry & VSM::ENTRY_SCROLLED) != 0u, expect_scrolled);
		// Physical page bits and ENTRY_ALLOCATED remain intact after deferral so VSM_SEED can still resolve active pages.
		CHECK((entry & VSM::ENTRY_ALLOCATED) != 0u);
		CHECK_EQ(entry & ~VSM::ENTRY_FLAGS_MASK, rec.phys_entry);
	}

	// GodotNext: vsm_partial_pages (#336). The non-Nanite cull runs first over the whole dirty list: an overflow there
	// marked dirty page dir_slice - 1 (inside the slice) and dir_slice (past it) partly rendered. VSM_DEFER leaves the
	// page past the slice plain scrolled, since it gets none of its NextGeo casters; the page inside stays partial. The
	// marker it clears is counted (partial_deferred).
	{
		LocalVector<uint32_t> partial_table;
		partial_table.resize(page_table.size());
		memset(partial_table.ptr(), 0, partial_table.size() * sizeof(uint32_t));
		auto entry_of = [&](uint32_t p_dirty_idx) -> uint32_t & {
			const VSM::DirtyPageRecord &rec = dirty[p_dirty_idx];
			return partial_table[VSM::entry_index(rec.map, rec.packed_page & 0xFFu, (rec.packed_page >> 8u) & 0xFFu, (rec.packed_page >> 16u) & 0xFFu)];
		};
		for (uint32_t idx = 0u; idx < dirty.size(); idx++) {
			entry_of(idx) = dirty[idx].phys_entry | VSM::ENTRY_ALLOCATED;
		}
		CHECK(VSM::entry_mark_partial(entry_of(dir_slice - 1u)));
		CHECK(VSM::entry_mark_partial(entry_of(dir_slice)));
		uint32_t partial_deferred = 0u;
		CHECK_EQ(nextgeo_vsm_defer_slice_pages(dirty.ptr(), 0u, dir_pages, dir_slice, TABLE_MAPS, partial_table.ptr(), &partial_deferred), dir_pages - dir_slice);
		CHECK_EQ(partial_deferred, 1u);
		CHECK(VSM::entry_is_partial(entry_of(dir_slice - 1u)));
		CHECK_FALSE(VSM::entry_is_partial(entry_of(dir_slice)));
		for (uint32_t idx = 0u; idx < dirty.size(); idx++) {
			const bool deferred = idx >= dir_slice && idx < dir_pages;
			const uint32_t expected = idx == dir_slice - 1u ? (dirty[idx].phys_entry | VSM::ENTRY_ALLOCATED | VSM::ENTRY_PARTIAL_FLAGS) : (dirty[idx].phys_entry | VSM::ENTRY_ALLOCATED | (deferred ? uint32_t(VSM::ENTRY_SCROLLED) : 0u));
			CHECK_EQ(entry_of(idx), expected);
		}
	}

	// Boundary map 2 (offsets[2]=5, count=15, map_d_end = min(20, 14) = 14) must seed ONLY dirty indices [5, 14),
	// skipping [14, 20) even though dirty_mask has bits set for all 15 pages of map 2.
	LocalVector<uint32_t> seeded;
	const AABB huge_box(Vector3(-100.0f, -100.0f, -100.0f), Vector3(200.0f, 200.0f, 200.0f));
	nextgeo_vsm_seed_aabb_masked(huge_box.position, huge_box.position + huge_box.size, 2u, maps[2], offsets[2], MIN(offsets[2] + counts[2], dir_slice), VSM::ENTRY_DIRTY_STATIC, dirty.ptr(), page_table.ptr(), dirty_mask.ptr(), dirty_index.ptr(), POOL_PAGES, grid_width, seeded, true);
	CHECK_EQ(seeded.size(), 9u);
	seeded.sort();
	for (uint32_t i = 0u; i < seeded.size(); i++) {
		CHECK_EQ(seeded[i], 5u + i);
	}

	// Sub-texel caster culling in VSM_SEED (matching non-Nanite vsm_instance_cull.glsl min_caster_texels):
	// Directional clipmap map 2 has texel_scale > 0; a box smaller than texel_scale is culled on both direct-scan
	// and mask-walk paths, while a box between 1x and 2x texel_scale keeps mip 0 and culls coarser mips.
	{
		const float ts = maps[2].texel_scale;
		const Vector3 tiny_lo(0.0f, 0.0f, 0.0f);
		const Vector3 tiny_hi(ts * 0.5f, ts * 0.5f, ts * 0.5f);
		nextgeo_vsm_seed_aabb_masked(tiny_lo, tiny_hi, 2u, maps[2], offsets[2], MIN(offsets[2] + counts[2], dir_slice), VSM::ENTRY_DIRTY_STATIC, dirty.ptr(), page_table.ptr(), dirty_mask.ptr(), dirty_index.ptr(), POOL_PAGES, grid_width, seeded, true, 1.0f);
		CHECK_EQ(seeded.size(), 0u);
		nextgeo_vsm_seed_aabb_masked(tiny_lo, tiny_hi, 2u, maps[2], offsets[2], MIN(offsets[2] + counts[2], dir_slice), VSM::ENTRY_DIRTY_STATIC, dirty.ptr(), page_table.ptr(), dirty_mask.ptr(), dirty_index.ptr(), POOL_PAGES, grid_width, seeded, false, 1.0f);
		CHECK_EQ(seeded.size(), 0u);
		// Huge box still passes min_caster_texels = 1.0f identically to min_caster_texels = 0.0f.
		nextgeo_vsm_seed_aabb_masked(huge_box.position, huge_box.position + huge_box.size, 2u, maps[2], offsets[2], MIN(offsets[2] + counts[2], dir_slice), VSM::ENTRY_DIRTY_STATIC, dirty.ptr(), page_table.ptr(), dirty_mask.ptr(), dirty_index.ptr(), POOL_PAGES, grid_width, seeded, true, 1.0f);
		CHECK_EQ(seeded.size(), 9u);

		// Local perspective face (map 4, spot at y=6 looking -Y): a tiny caster at y=0 (dist=6) is culled.
		const float local_ts = maps[4].texel_scale * 6.0f;
		const Vector3 loc_lo(-local_ts * 0.25f, -local_ts * 0.25f, -local_ts * 0.25f);
		const Vector3 loc_hi(local_ts * 0.25f, local_ts * 0.25f, local_ts * 0.25f);
		nextgeo_vsm_seed_aabb_masked(loc_lo, loc_hi, 4u, maps[4], offsets[4], offsets[4] + counts[4], VSM::ENTRY_DIRTY_STATIC, dirty.ptr(), page_table.ptr(), dirty_mask.ptr(), dirty_index.ptr(), POOL_PAGES, grid_width, seeded, true, 1.0f);
		CHECK_EQ(seeded.size(), 0u);
		nextgeo_vsm_seed_aabb_masked(loc_lo, loc_hi, 4u, maps[4], offsets[4], offsets[4] + counts[4], VSM::ENTRY_DIRTY_STATIC, dirty.ptr(), page_table.ptr(), dirty_mask.ptr(), dirty_index.ptr(), POOL_PAGES, grid_width, seeded, false, 1.0f);
		CHECK_EQ(seeded.size(), 0u);
	}
}

TEST_CASE("[VSM][NextGeo] Debug dirty-page slice cap, deferral counters and per-map dirty counts (#335)") {
	using namespace RendererRD;

	// The counter words and the cap are appended: no earlier word or byte moves (#336 appends two more words).
	CHECK_EQ(sizeof(NextGeoVSMCounters), size_t(160));
	CHECK_EQ(offsetof(NextGeoVSMCounters, dirty_page_slice), size_t(31u * sizeof(uint32_t)));
	CHECK_EQ(offsetof(NextGeoVSMCounters, deferred_pages), size_t(32u * sizeof(uint32_t)));
	CHECK_EQ(offsetof(NextGeoVSMCounters, deferred_pages_total), size_t(33u * sizeof(uint32_t)));
	CHECK_EQ(offsetof(NextGeoVSMCounters, overflow_total), size_t(34u * sizeof(uint32_t)));
	CHECK_EQ(sizeof(NextGeoVSMParams), size_t(368));
	CHECK_EQ(offsetof(NextGeoVSMParams, bin_features), size_t(80));
	CHECK_EQ(offsetof(NextGeoVSMParams, dirty_page_slice_cap), size_t(352));

	// GODOT_DEV_VSM_DIRTY_PAGE_SLICE takes a whole number from 1 to 4096; anything else is no cap (0).
	CHECK_EQ(nextgeo_vsm_parse_dirty_page_slice_cap("48"), 48u);
	CHECK_EQ(nextgeo_vsm_parse_dirty_page_slice_cap(" 8 "), 8u);
	CHECK_EQ(nextgeo_vsm_parse_dirty_page_slice_cap("1"), NEXTGEO_VSM_DIRTY_PAGE_SLICE_MIN);
	CHECK_EQ(nextgeo_vsm_parse_dirty_page_slice_cap("4096"), NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX);
	CHECK_EQ(nextgeo_vsm_parse_dirty_page_slice_cap(""), 0u);
	CHECK_EQ(nextgeo_vsm_parse_dirty_page_slice_cap("0"), 0u);
	CHECK_EQ(nextgeo_vsm_parse_dirty_page_slice_cap("-4"), 0u);
	CHECK_EQ(nextgeo_vsm_parse_dirty_page_slice_cap("4097"), 0u);
	CHECK_EQ(nextgeo_vsm_parse_dirty_page_slice_cap("12.5"), 0u);
	CHECK_EQ(nextgeo_vsm_parse_dirty_page_slice_cap("abc"), 0u);
	CHECK_EQ(nextgeo_vsm_parse_dirty_page_slice_cap("99999999999999999999"), 0u);

	// Cap 0 is the uncapped state machine; a cap bounds its result, from the cold start on.
	const uint32_t prev_slices[] = { 0u, 1u, 2u, 25u, 48u, 128u, 3000u, NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX };
	const uint32_t prev_dirty_pages[] = { 0u, 10u, 50u, 400u, 4000u };
	const uint32_t prev_overflows[] = { 0u, 1u, 12u };
	const uint32_t caps[] = { 1u, 8u, 48u, NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX };
	for (const uint32_t prev_slice : prev_slices) {
		for (const uint32_t prev_dirty : prev_dirty_pages) {
			for (const uint32_t prev_overflow : prev_overflows) {
				for (const bool light_load : { false, true }) {
					const uint32_t uncapped = nextgeo_vsm_next_dirty_page_slice(prev_slice, prev_dirty, prev_overflow, light_load);
					CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(prev_slice, prev_dirty, prev_overflow, light_load, 0u), uncapped);
					for (const uint32_t cap : caps) {
						CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(prev_slice, prev_dirty, prev_overflow, light_load, cap), MIN(uncapped, cap));
					}
				}
			}
		}
	}
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(0u, 0u, 0u, false, 48u), 48u);
	// A clean capped chain stays at the cap; an overflow still halves below it, and light load climbs back (+50% per frame) to the cap.
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(48u, 400u, 0u, false, 48u), 48u);
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(48u, 400u, 1u, false, 48u), 24u);
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(24u, 400u, 0u, true, 48u), 36u);
	CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(36u, 400u, 0u, true, 48u), 48u);

	// Views of a capped chain never pass the cap and launch VSM_DEFER with every dirty page past it.
	{
		NextGeoVSMCounters c = {};
		uint32_t launched_sum = 0u;
		for (uint32_t view = 0u; view < 12u; view++) {
			const uint32_t dirty = 100u + view;
			const uint32_t slice = nextgeo_vsm_next_dirty_page_slice(c.dirty_page_slice, c.dirty_pages, c.overflow, false, 48u);
			CHECK_EQ(slice, 48u);
			const uint32_t launched = nextgeo_vsm_launched_deferred_pages(0u, dirty, slice, 1u);
			nextgeo_vsm_setup_run_totals(c, launched);
			c.dirty_pages = dirty;
			c.overflow = 0u;
			c.dirty_page_slice = slice;
			launched_sum += launched;
			CHECK_EQ(c.deferred_pages, dirty - 48u);
		}
		CHECK_EQ(c.deferred_pages_total, launched_sum);
		CHECK_EQ(c.overflow_total, 0u);
	}

	// VSM_SETUP adds the previous view's overflow to overflow_total before zeroing it, so a reader that skips views
	// (a pending readback slot) still finds every overflow in overflow_total + overflow and every deferral in the total.
	{
		NextGeoVSMCounters c = {};
		const uint32_t overflows[6] = { 0u, 3u, 0u, 5u, 0u, 2u };
		const uint32_t launched[6] = { 10u, 0u, 7u, 7u, 0u, 1u };
		uint32_t overflow_sum = 0u;
		uint32_t launched_sum = 0u;
		for (uint32_t view = 0u; view < 6u; view++) {
			nextgeo_vsm_setup_run_totals(c, launched[view]);
			// The view's passes count overflows after VSM_SETUP zeroed the per-view counter.
			c.overflow = overflows[view];
			overflow_sum += overflows[view];
			launched_sum += launched[view];
			CHECK_EQ(c.overflow_total + c.overflow, overflow_sum);
			CHECK_EQ(c.deferred_pages, launched[view]);
			CHECK_EQ(c.deferred_pages_total, launched_sum);
		}
	}

	// VSM_SETUP in the shader adds to both run totals, before it zeroes the view's overflow, as
	// nextgeo_vsm_setup_run_totals() does.
	{
		const String cluster_src = FileAccess::get_file_as_string("servers/rendering/renderer_rd/shaders/nextgeo/cluster_cull.glsl");
		REQUIRE_FALSE(cluster_src.is_empty());
		const int overflow_total_add = cluster_src.find("vsm_counters.overflow_total += prev_overflow;");
		const int deferred_total_add = cluster_src.find("vsm_counters.deferred_pages_total += launched_deferred_pages;");
		const int zero_helper_def = cluster_src.find("void vsm_setup_zero_per_view_counters()");
		const int zero_helper_call = cluster_src.find("vsm_setup_zero_per_view_counters();", overflow_total_add);
		const int overflow_zero = cluster_src.find("vsm_counters.overflow = 0u;", zero_helper_def);
		CHECK_GE(overflow_total_add, 0);
		CHECK_GE(deferred_total_add, 0);
		CHECK_GE(zero_helper_def, 0);
		CHECK_GE(overflow_zero, zero_helper_def);
		CHECK_GT(zero_helper_call, overflow_total_add);
		CHECK_GT(zero_helper_call, deferred_total_add);
		CHECK_FALSE(cluster_src.contains("vsm_counters.overflow_total = "));
		CHECK_FALSE(cluster_src.contains("vsm_counters.deferred_pages_total = "));
	}

	// deferred_pages is what VSM_DEFER marks: nextgeo_vsm_defer_slice_pages() over the same chain and slice.
	{
		constexpr uint32_t TABLE_MAPS = 2u;
		constexpr uint32_t DIRTY_PAGES = 30u;
		LocalVector<VSM::DirtyPageRecord> dirty;
		dirty.resize(DIRTY_PAGES);
		for (uint32_t i = 0u; i < DIRTY_PAGES; i++) {
			dirty[i].map = i < 20u ? 0u : 1u;
			dirty[i].packed_page = ((i % 20u) & 63u) << 8u;
			dirty[i].phys_entry = VSM::entry_pack(i, 0u, 0u);
			dirty[i].flags = VSM::ENTRY_DIRTY_STATIC;
		}
		LocalVector<uint32_t> page_table;
		page_table.resize(TABLE_MAPS * VSM::ENTRIES_PER_MAP);
		for (const uint32_t slice : { 1u, 5u, 19u, 20u, 29u, 30u, 64u }) {
			memset(page_table.ptr(), 0, page_table.size() * sizeof(uint32_t));
			CHECK_EQ(nextgeo_vsm_launched_deferred_pages(0u, DIRTY_PAGES, slice, 1u), nextgeo_vsm_defer_slice_pages(dirty.ptr(), 0u, DIRTY_PAGES, slice, TABLE_MAPS, page_table.ptr()));
		}
		// The local chain's range starts after the directional pages.
		memset(page_table.ptr(), 0, page_table.size() * sizeof(uint32_t));
		CHECK_EQ(nextgeo_vsm_launched_deferred_pages(20u, DIRTY_PAGES, 4u, 1u), 6u);
		CHECK_EQ(nextgeo_vsm_defer_slice_pages(dirty.ptr(), 20u, DIRTY_PAGES, 4u, TABLE_MAPS, page_table.ptr()), 6u);
		// Without records VSM_DEFER is not launched; an empty or inverted range defers nothing.
		CHECK_EQ(nextgeo_vsm_launched_deferred_pages(0u, DIRTY_PAGES, 5u, 0u), 0u);
		CHECK_EQ(nextgeo_vsm_launched_deferred_pages(DIRTY_PAGES, DIRTY_PAGES, 5u, 1u), 0u);
		CHECK_EQ(nextgeo_vsm_launched_deferred_pages(DIRTY_PAGES, 20u, 5u, 1u), 0u);
	}

	// The learned static slice: a chain held at the cap with no overflow is not learned, even while VSM_DEFER's marks
	// drain (redraw_marks), so the cap alone never enables the #212 static budget. Without the cap the same counters
	// would be learned.
	{
		NextGeoVSMCounters c = {};
		c.dirty_page_slice = 48u;
		c.dirty_pages = 300u;
		c.redraw_marks = 252u;
		c.cluster_count = 1000u;
		CHECK_EQ(nextgeo_vsm_update_learned_static_slice(0u, c, NEXTGEO_VSM_NODE_CAPACITY, NEXTGEO_VSM_GROUP_CAPACITY, NEXTGEO_VSM_CLUSTER_CAPACITY, 0u, 0u), 48u);
		uint32_t learned = 0u;
		for (int i = 0; i < 8; i++) {
			c.redraw_marks = (i & 1) ? 0u : 252u;
			learned = nextgeo_vsm_update_learned_static_slice(learned, c, NEXTGEO_VSM_NODE_CAPACITY, NEXTGEO_VSM_GROUP_CAPACITY, NEXTGEO_VSM_CLUSTER_CAPACITY, 0u, 48u);
			CHECK_EQ(learned, 0u);
		}
		CHECK_EQ(nextgeo_vsm_static_invalidation_budget(learned, 252u), 0u);
		CHECK_EQ(nextgeo_vsm_static_invalidation_budget(learned, 0u), 0u);

		// A real overflow under the cap is learned as before: the halved slice, then its budget.
		c.overflow = 3u;
		c.redraw_marks = 260u;
		learned = nextgeo_vsm_update_learned_static_slice(learned, c, NEXTGEO_VSM_NODE_CAPACITY, NEXTGEO_VSM_GROUP_CAPACITY, NEXTGEO_VSM_CLUSTER_CAPACITY, 0u, 48u);
		CHECK_EQ(learned, 24u);
		CHECK_EQ(nextgeo_vsm_static_invalidation_budget(learned, 0u), 18u);

		// An overflowing slice read back above the cap learns the cap, not its uncapped half. (VSM_SETUP writes the capped
		// slice back, so a slice read back is not above the cap in practice.)
		NextGeoVSMCounters above = {};
		above.dirty_page_slice = NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX;
		above.dirty_pages = 4000u;
		above.overflow = 1u;
		CHECK_EQ(nextgeo_vsm_update_learned_static_slice(0u, above, NEXTGEO_VSM_NODE_CAPACITY, NEXTGEO_VSM_GROUP_CAPACITY, NEXTGEO_VSM_CLUSTER_CAPACITY, 0u, 48u), 48u);
		CHECK_EQ(nextgeo_vsm_update_learned_static_slice(0u, above, NEXTGEO_VSM_NODE_CAPACITY, NEXTGEO_VSM_GROUP_CAPACITY, NEXTGEO_VSM_CLUSTER_CAPACITY, 0u, 0u), 2000u);

		// Light load grows it back to the cap, which counts as unlimited (0); uncapped, 48 would stay learned.
		c.overflow = 0u;
		c.redraw_marks = 0u;
		c.dirty_pages = 48u;
		CHECK_EQ(nextgeo_vsm_update_learned_static_slice(learned, c, NEXTGEO_VSM_NODE_CAPACITY, NEXTGEO_VSM_GROUP_CAPACITY, NEXTGEO_VSM_CLUSTER_CAPACITY, 0u, 0u), 48u);
		learned = nextgeo_vsm_update_learned_static_slice(learned, c, NEXTGEO_VSM_NODE_CAPACITY, NEXTGEO_VSM_GROUP_CAPACITY, NEXTGEO_VSM_CLUSTER_CAPACITY, 0u, 48u);
		CHECK_EQ(learned, 0u);
		CHECK_EQ(nextgeo_vsm_static_invalidation_budget(learned, 0u), 0u);
	}

	// Per-map dirty counts: a view's MAP_STATE_DIRTY_COUNT row joined with the identities packed when it was copied.
	// Maps 0 and 1 are free, 2 to 4 are a sun's levels, 5 a spot light and 6 to 11 an omni light's faces.
	{
		constexpr uint32_t TABLE_MAPS = 12u;
		VSM::MapData maps[TABLE_MAPS];
		for (uint32_t level = 0u; level < 3u; level++) {
			maps[2u + level] = VSM::map_data_clipmap(Basis(), level, Vector2i(), 100.0f);
		}
		const Transform3D light_xf(Basis(), Vector3(0.0f, 6.0f, 0.0f));
		maps[5] = VSM::map_data_face(VSM::MAP_KIND_SPOT, 0u, light_xf, 16.0f, 45.0f);
		for (uint32_t face = 0u; face < 6u; face++) {
			maps[6u + face] = VSM::map_data_face(VSM::MAP_KIND_OMNI, face, light_xf, 16.0f, 0.0f);
		}
		uint32_t identities[TABLE_MAPS] = {};
		for (uint32_t map = 0u; map < TABLE_MAPS; map++) {
			identities[map] = nextgeo_vsm_pack_map_identity(maps[map]);
		}
		// A free map's count is ignored.
		const uint32_t counts[TABLE_MAPS] = { 7u, 0u, 21u, 0u, 25u, 3u, 0u, 1u, 0u, 0u, 0u, 9u };
		LocalVector<NextGeoVSMDirtyMap> dirty_maps;
		nextgeo_vsm_collect_dirty_maps(counts, identities, TABLE_MAPS, dirty_maps);
		REQUIRE_EQ(dirty_maps.size(), 5u);
		const NextGeoVSMDirtyMap expected[5] = {
			{ 2u, VSM::MAP_KIND_DIRECTIONAL, 2u, 0u, 21u },
			{ 4u, VSM::MAP_KIND_DIRECTIONAL, 2u, 2u, 25u },
			{ 5u, VSM::MAP_KIND_SPOT, 5u, 0u, 3u },
			{ 7u, VSM::MAP_KIND_OMNI, 6u, 1u, 1u },
			{ 11u, VSM::MAP_KIND_OMNI, 6u, 5u, 9u },
		};
		for (uint32_t i = 0u; i < 5u; i++) {
			CHECK_EQ(dirty_maps[i].map, expected[i].map);
			CHECK_EQ(dirty_maps[i].kind, expected[i].kind);
			CHECK_EQ(dirty_maps[i].light, expected[i].light);
			CHECK_EQ(dirty_maps[i].level, expected[i].level);
			CHECK_EQ(dirty_maps[i].dirty_pages, expected[i].dirty_pages);
		}
		nextgeo_vsm_collect_dirty_maps(counts, identities, 0u, dirty_maps);
		CHECK(dirty_maps.is_empty());
		nextgeo_vsm_collect_dirty_maps(nullptr, identities, TABLE_MAPS, dirty_maps);
		CHECK(dirty_maps.is_empty());
	}
}

TEST_CASE("[VSM][NextGeo] Partly rendered pages: the marker, its writers, its counters and the debug cull capacity (#336)") {
	using namespace RendererRD;

	// The marker: ENTRY_ALLOCATED | ENTRY_SCROLLED | ENTRY_OVERFLOW. The overflow sites set both bits with one atomicOr
	// (vsm_entry_mark_partial(), CPU model entry_mark_partial()), which counts a page the first time it marks it.
	CHECK_EQ(VSM::ENTRY_PARTIAL_FLAGS, uint32_t(VSM::ENTRY_SCROLLED) | uint32_t(VSM::ENTRY_OVERFLOW));
	uint32_t entry = VSM::entry_pack(1234, 567, VSM::ENTRY_ALLOCATED | VSM::ENTRY_DIRTY_STATIC);
	CHECK_FALSE(VSM::entry_is_partial(entry));
	CHECK(VSM::entry_mark_partial(entry));
	CHECK(VSM::entry_is_partial(entry));
	CHECK_EQ(entry, VSM::entry_pack(1234, 567, VSM::ENTRY_ALLOCATED | VSM::ENTRY_DIRTY_STATIC | VSM::ENTRY_PARTIAL_FLAGS));
	CHECK_FALSE(VSM::entry_mark_partial(entry)); // A second overflow of the same page does not count it again.
	CHECK_EQ(entry, VSM::entry_pack(1234, 567, VSM::ENTRY_ALLOCATED | VSM::ENTRY_DIRTY_STATIC | VSM::ENTRY_PARTIAL_FLAGS));
	// A plain scrolled page that overflows becomes partial and counts.
	uint32_t scrolled = VSM::entry_pack(3, 4, VSM::ENTRY_ALLOCATED | VSM::ENTRY_SCROLLED);
	CHECK(VSM::entry_mark_partial(scrolled));
	CHECK(VSM::entry_is_partial(scrolled));
	// Without a page the bits are not the marker (ENTRY_OVERFLOW alone is the pool's overflow flag).
	CHECK_FALSE(VSM::entry_is_partial(VSM::ENTRY_PARTIAL_FLAGS | VSM::ENTRY_REQUESTED));
	CHECK_FALSE(VSM::entry_is_partial(VSM::entry_pack(3, 4, VSM::ENTRY_ALLOCATED | VSM::ENTRY_OVERFLOW)));
	// Every writer of plain ENTRY_SCROLLED clears the marker and keeps the page and the other flags.
	CHECK_EQ(VSM::entry_mark_scrolled(entry), VSM::entry_pack(1234, 567, VSM::ENTRY_ALLOCATED | VSM::ENTRY_DIRTY_STATIC | VSM::ENTRY_SCROLLED));
	CHECK_EQ(VSM::entry_mark_scrolled(VSM::entry_pack(9, 9, VSM::ENTRY_ALLOCATED)), VSM::entry_pack(9, 9, VSM::ENTRY_ALLOCATED | VSM::ENTRY_SCROLLED));
	// The emit pass hands a requested partial page to the dirty list and clears both bits.
	CHECK_EQ(VSM::entry_after_emit(entry | VSM::ENTRY_REQUESTED), VSM::entry_pack(1234, 567, VSM::ENTRY_ALLOCATED));

	// The GPU writers: the overflow sites mark through the one helper, the scroll pass and VSM_DEFER clear the marker,
	// and the helper is only compiled where the page table is writable.
	{
		const String inc_src = FileAccess::get_file_as_string("servers/rendering/renderer_rd/shaders/vsm_page_table_inc.glsl");
		const String scroll_src = FileAccess::get_file_as_string("servers/rendering/renderer_rd/shaders/vsm_page_table.glsl");
		const String cluster_src = FileAccess::get_file_as_string("servers/rendering/renderer_rd/shaders/nextgeo/cluster_cull.glsl");
		const String cull_src = FileAccess::get_file_as_string("servers/rendering/renderer_rd/shaders/vsm_instance_cull.glsl");
		const String alloc_src = FileAccess::get_file_as_string("servers/rendering/renderer_rd/shaders/vsm_allocate_pages.glsl");
		REQUIRE_FALSE(inc_src.is_empty());
		REQUIRE_FALSE(scroll_src.is_empty());
		REQUIRE_FALSE(cluster_src.is_empty());
		REQUIRE_FALSE(cull_src.is_empty());
		REQUIRE_FALSE(alloc_src.is_empty());
		const int guard = inc_src.find("#ifdef VSM_PAGE_TABLE_MARK_PARTIAL");
		const int helper = inc_src.find("bool vsm_entry_mark_partial(uint index)");
		const int guard_end = inc_src.find("#endif", guard);
		CHECK_GE(guard, 0);
		CHECK_GT(helper, guard);
		CHECK_GT(guard_end, helper);
		// The helper whole: one atomicOr of both bits, and it marked the page first when the entry did not carry both
		// before (entry_mark_partial()), which is when partial_pages and partial_pages_total count it.
		const String helper_body = "bool vsm_entry_mark_partial(uint index) {\n"
								   "\tuint previous = atomicOr(vsm_page_table.entries[index], VSM_ENTRY_SCROLLED | VSM_ENTRY_OVERFLOW);\n"
								   "\treturn (previous & (VSM_ENTRY_SCROLLED | VSM_ENTRY_OVERFLOW)) != (VSM_ENTRY_SCROLLED | VSM_ENTRY_OVERFLOW);\n"
								   "}\n";
		CHECK_EQ(inc_src.count(helper_body), 1);
		CHECK_EQ(inc_src.find(helper_body), helper);
		CHECK_LE(helper + helper_body.length(), guard_end);
		// No lookup reads the marker in this change: every VSM_ENTRY_OVERFLOW in the include is inside the helper's guard.
		for (int at = inc_src.find("VSM_ENTRY_OVERFLOW"); at >= 0; at = inc_src.find("VSM_ENTRY_OVERFLOW", at + 1)) {
			CHECK(at > guard);
			CHECK(at < guard_end);
		}
		// Nor does any other shader: every .glsl file under shaders/ but the pool overflow's writer (vsm_allocate_pages.glsl),
		// the scroll pass and VSM_DEFER (each pinned here by its VSM_ENTRY_OVERFLOW count) leaves VSM_ENTRY_OVERFLOW alone,
		// and only the two culls compile the helper. That covers every includer of vsm_page_table_inc.glsl and every shader that binds the page table.
		{
			const String shaders_dir = "servers/rendering/renderer_rd/shaders";
			LocalVector<String> dirs;
			dirs.push_back(shaders_dir);
			uint32_t scanned = 0u;
			bool saw_forward = false;
			bool saw_debug_pages = false;
			while (!dirs.is_empty()) {
				const String dir = dirs[dirs.size() - 1u];
				dirs.resize(dirs.size() - 1u);
				for (const String &sub : DirAccess::get_directories_at(dir)) {
					dirs.push_back(dir.path_join(sub));
				}
				for (const String &name : DirAccess::get_files_at(dir)) {
					if (name.get_extension() != "glsl") {
						continue;
					}
					const String path = dir.path_join(name);
					const String rel = path.trim_prefix(shaders_dir + "/");
					const String src = FileAccess::get_file_as_string(path);
					REQUIRE_FALSE(src.is_empty());
					INFO(rel);
					scanned++;
					saw_forward = saw_forward || rel == "forward_clustered/scene_forward_clustered.glsl";
					saw_debug_pages = saw_debug_pages || rel == "effects/vsm_debug_pages.glsl";
					if (rel != "vsm_allocate_pages.glsl" && rel != "vsm_page_table.glsl" && rel != "nextgeo/cluster_cull.glsl" && rel != "vsm_page_table_inc.glsl") {
						CHECK_FALSE(src.contains("VSM_ENTRY_OVERFLOW"));
					}
					if (rel != "nextgeo/cluster_cull.glsl" && rel != "vsm_instance_cull.glsl") {
						CHECK_FALSE(src.contains("#define VSM_PAGE_TABLE_MARK_PARTIAL"));
					}
				}
			}
			CHECK_GT(scanned, 50u);
			CHECK(saw_forward);
			CHECK(saw_debug_pages);
		}
		CHECK(scroll_src.contains("vsm_page_table.entries[slot] = (entry | VSM_ENTRY_SCROLLED) & ~VSM_ENTRY_OVERFLOW;"));
		// The files the scan exempts keep their every VSM_ENTRY_OVERFLOW pinned, so a new read in any of them changes a
		// count: the scroll pass's comment and clear, the allocation's comment, pool overflow write, allocated-entry
		// clear and MODE_RESTORE's clear, and (below) VSM_DEFER's guard and clear.
		CHECK_EQ(scroll_src.count("VSM_ENTRY_OVERFLOW"), 2);
		CHECK_EQ(alloc_src.count("VSM_ENTRY_OVERFLOW"), 4);
		CHECK_EQ(alloc_src.count("vsm_page_table.entries[index] = entry | VSM_ENTRY_OVERFLOW;"), 1);
		CHECK_EQ(alloc_src.count("cleared |= VSM_ENTRY_OVERFLOW;"), 1);
		CHECK_EQ(alloc_src.count("vsm_page_table.entries[index] = (entry & ~(VSM_ENTRY_SCROLLED | VSM_ENTRY_OVERFLOW)) | (page.w & VSM_ENTRY_DIRTY_MASK);"), 1);
		for (const String *src : { &cluster_src, &cull_src }) {
			const int define = src->find("#define VSM_PAGE_TABLE_MARK_PARTIAL");
			CHECK_GE(define, 0);
			CHECK_GT(src->find("vsm_page_table_inc.glsl\""), define); // Defined before the include.
		}
		// vsm_ng_mark_overflow() and both non-Nanite sites mark through the helper; only VSM_DEFER still sets plain
		// ENTRY_SCROLLED, and it clears the marker with a second atomic when the first one found it.
		CHECK_EQ(cluster_src.count("if (vsm_entry_mark_partial("), 1);
		CHECK_EQ(cull_src.count("if (vsm_entry_mark_partial("), 2);
		CHECK_FALSE(cull_src.contains("VSM_ENTRY_SCROLLED));"));
		CHECK_EQ(cluster_src.count("VSM_ENTRY_SCROLLED);"), 1);
		// Each site ends its function, counts the page only when the helper marked it first (partial_pages in
		// vsm_ng_mark_overflow(), the cull state's VSM_CULL_STATE_PARTIAL_PAGES word in vsm_write_pair() and
		// vsm_write_routed_draw(), summed into partial_pages_total) and asks for the redraw either way. Nothing else counts.
		const auto function_end = [](const String &p_src, const String &p_signature) -> int {
			const int at = p_src.find(p_signature);
			const int end = at < 0 ? -1 : p_src.find("\n}\n", at);
			return end < 0 ? -1 : end + 3;
		};
		const String nextgeo_site = "\tif (vsm_entry_mark_partial(vsm_entry_index(map, mip, slot))) {\n"
									"\t\tvsm_ng_sink(atomicAdd(vsm_counters.partial_pages, 1u));\n"
									"\t}\n"
									"\tvsm_ng_sink(atomicAdd(vsm_counters.redraw_marks, 1u));\n"
									"}\n";
		const String pair_site = "\tif (vsm_entry_mark_partial(vsm_entry_index(map, mip, page))) {\n"
								 "\t\tvsm_cull_sink(atomicAdd(cull_state.data[VSM_CULL_STATE_PARTIAL_PAGES], 1u));\n"
								 "\t}\n"
								 "\tvsm_cull_sink(atomicAdd(cull_state.data[VSM_CULL_STATE_REDRAW_MARKS], 1u));\n"
								 "}\n";
		const String routed_site = "\t\tif (vsm_entry_mark_partial(vsm_entry_index(map, mip, slot))) {\n"
								   "\t\t\tvsm_cull_sink(atomicAdd(cull_state.data[VSM_CULL_STATE_PARTIAL_PAGES], 1u));\n"
								   "\t\t}\n"
								   "\t\tvsm_cull_sink(atomicAdd(cull_state.data[VSM_CULL_STATE_REDRAW_MARKS], 1u));\n"
								   "\t}\n"
								   "}\n";
		CHECK_EQ(cluster_src.count(nextgeo_site), 1);
		CHECK_EQ(cluster_src.find(nextgeo_site) + nextgeo_site.length(), function_end(cluster_src, "void vsm_ng_mark_partial_entry(uvec4 rec) {"));
		CHECK(cluster_src.contains("void vsm_ng_mark_overflow(uvec4 rec, uint dirty_idx) {"));
		CHECK_EQ(cluster_src.count("vsm_ng_mark_partial_entry("), 3); // Definition, retry==0 delegate, and COMMIT residual loop.
		CHECK_EQ(cluster_src.count("vsm_counters.partial_pages, 1u"), 1);
		CHECK_EQ(cull_src.count(pair_site), 1);
		CHECK_EQ(cull_src.find(pair_site) + pair_site.length(), function_end(cull_src, "void vsm_write_pair("));
		CHECK_EQ(cull_src.count(routed_site), 1);
		CHECK_EQ(cull_src.find(routed_site) + routed_site.length(), function_end(cull_src, "void vsm_write_routed_draw("));
		CHECK_EQ(cull_src.count("cull_state.data[VSM_CULL_STATE_PARTIAL_PAGES], 1u"), 2);
		// VSM_DEFER: the plain mark, then only when it found the marker the clear and partial_deferred, and its
		// redraw mark either way. The guard is cluster_cull.glsl's only other VSM_ENTRY_OVERFLOW.
		const String defer_mark = "\t\tuint d_previous = atomicOr(vsm_page_table.entries[d_index], VSM_ENTRY_SCROLLED);\n"
								  "\t\tvsm_ng_sink(d_previous);\n";
		const String defer_clear = "\t\tif ((d_previous & VSM_ENTRY_OVERFLOW) != 0u) {\n"
								   "\t\t\tvsm_ng_sink(atomicAnd(vsm_page_table.entries[d_index], ~VSM_ENTRY_OVERFLOW));\n"
								   "\t\t\tvsm_ng_sink(atomicAdd(vsm_counters.partial_deferred, 1u));\n"
								   "\t\t}\n"
								   "\t\tvsm_ng_sink(atomicAdd(vsm_counters.redraw_marks, 1u));\n";
		CHECK_EQ(cluster_src.count(defer_mark), 1);
		CHECK_EQ(cluster_src.count(defer_clear), 1);
		CHECK_GT(cluster_src.find(defer_clear), cluster_src.find(defer_mark));
		CHECK_EQ(cluster_src.count("VSM_ENTRY_OVERFLOW"), 2);
		CHECK_EQ(cluster_src.count("vsm_counters.partial_deferred, 1u"), 1);
		// VSM_SETUP zeroes the per-view partial counters; MODE_CLEAR zeroes the non-Nanite word.
		CHECK(cluster_src.contains("vsm_counters.partial_pages = 0u;"));
		CHECK(cluster_src.contains("vsm_counters.partial_deferred = 0u;"));
		CHECK(cull_src.contains("#define VSM_CULL_STATE_PARTIAL_PAGES 9u"));
		CHECK(cull_src.contains("cull_state.data[VSM_CULL_STATE_PARTIAL_PAGES] = 0u;"));
	}

	// The counters are appended after #335's words: no earlier word moves.
	CHECK_EQ(sizeof(NextGeoVSMCounters), size_t(160));
	CHECK_EQ(offsetof(NextGeoVSMCounters, overflow_total), size_t(34u * sizeof(uint32_t)));
	CHECK_EQ(offsetof(NextGeoVSMCounters, partial_pages), size_t(35u * sizeof(uint32_t)));
	CHECK_EQ(offsetof(NextGeoVSMCounters, partial_deferred), size_t(36u * sizeof(uint32_t)));

	// GODOT_DEV_VSM_CULL_CAPACITY takes a whole number from 1 to the node capacity; anything else is no cap (0).
	CHECK_EQ(nextgeo_vsm_parse_cull_capacity("16"), 16u);
	CHECK_EQ(nextgeo_vsm_parse_cull_capacity(" 1 "), 1u);
	CHECK_EQ(nextgeo_vsm_parse_cull_capacity(itos(NEXTGEO_VSM_NODE_CAPACITY)), NEXTGEO_VSM_NODE_CAPACITY);
	CHECK_EQ(nextgeo_vsm_parse_cull_capacity(itos(NEXTGEO_VSM_NODE_CAPACITY + 1u)), 0u);
	CHECK_EQ(nextgeo_vsm_parse_cull_capacity(""), 0u);
	CHECK_EQ(nextgeo_vsm_parse_cull_capacity("0"), 0u);
	CHECK_EQ(nextgeo_vsm_parse_cull_capacity("-16"), 0u);
	CHECK_EQ(nextgeo_vsm_parse_cull_capacity("1.5"), 0u);
	CHECK_EQ(nextgeo_vsm_parse_cull_capacity("abc"), 0u);
	CHECK_EQ(nextgeo_vsm_parse_cull_capacity("99999999999999999999"), 0u);
	// The cap lowers each capacity and never raises one; without it the constants pass unchanged.
	for (const uint32_t capacity : { NEXTGEO_VSM_NODE_CAPACITY, NEXTGEO_VSM_GROUP_CAPACITY, NEXTGEO_VSM_CLUSTER_CAPACITY }) {
		CHECK_EQ(nextgeo_vsm_cull_capacity(capacity, 0u), capacity);
		CHECK_EQ(nextgeo_vsm_cull_capacity(capacity, 1u), 1u);
		CHECK_EQ(nextgeo_vsm_cull_capacity(capacity, 16u), 16u);
		CHECK_EQ(nextgeo_vsm_cull_capacity(capacity, NEXTGEO_VSM_NODE_CAPACITY), capacity);
	}
}

TEST_CASE("[VSM] An unfinished page gets its old depth back") {
	constexpr uint32_t STATIC = VSM::ENTRY_DIRTY_STATIC;
	constexpr uint32_t DYNAMIC = VSM::ENTRY_DIRTY_DYNAMIC;
	constexpr uint32_t ALLOCATED = VSM::ENTRY_ALLOCATED;

	// The dirty records MODE_CLEAR saves: kept pages among the first SAVED_PAGES. Scrolled, uncached and new pages (EMIT
	// flags those records scrolled) have no depth worth keeping.
	CHECK(VSM::dirty_record_saved(0u, ALLOCATED | STATIC));
	CHECK(VSM::dirty_record_saved(0u, ALLOCATED | DYNAMIC));
	CHECK(VSM::dirty_record_saved(VSM::SAVED_PAGES - 1u, ALLOCATED | STATIC | DYNAMIC | VSM::ENTRY_COARSE));
	CHECK_FALSE(VSM::dirty_record_saved(VSM::SAVED_PAGES, ALLOCATED | STATIC));
	CHECK_FALSE(VSM::dirty_record_saved(0u, ALLOCATED | STATIC | VSM::ENTRY_SCROLLED));
	CHECK_FALSE(VSM::dirty_record_saved(0u, ALLOCATED | STATIC | VSM::ENTRY_UNCACHED));
	// A page whose dynamic layer was already shown once keeps a copy of its static layer only.
	CHECK(VSM::dirty_record_saved(0u, ALLOCATED | STATIC | DYNAMIC | VSM::RECORD_DYNAMIC_SHOWN));
	CHECK_FALSE(VSM::dirty_record_whole(0u, ALLOCATED | STATIC | DYNAMIC | VSM::RECORD_DYNAMIC_SHOWN));
	CHECK(VSM::dirty_record_whole(0u, ALLOCATED | STATIC | DYNAMIC | VSM::RECORD_LIGHT_CHANGED | VSM::RECORD_COST_MASK));
	CHECK_FALSE(VSM::dirty_record_whole(VSM::SAVED_PAGES, ALLOCATED | STATIC));

	// A small pool through a view: MODE_CLEAR, a raster that finishes only some pages, MODE_RESTORE.
	struct Case {
		const char *name;
		uint32_t record_flags;
		uint32_t entry_flags; // Of the entry MODE_EMIT left behind.
		enum { FINISHED,
			PARTIAL, // Some casters dropped (vsm_entry_mark_partial()).
			SKIPPED, // Past the slice (VSM_DEFER): none drawn.
		} raster;
		bool restored;
	};
	const Case cases[] = {
		{ "both layers", STATIC | DYNAMIC, 0u, Case::PARTIAL, true },
		{ "dynamic layer of a page whose static refresh waits", DYNAMIC, STATIC, Case::PARTIAL, true },
		{ "finished", STATIC, 0u, Case::FINISHED, false },
		{ "past the slice", STATIC, 0u, Case::SKIPPED, true },
		{ "new", STATIC | DYNAMIC | VSM::ENTRY_SCROLLED, 0u, Case::PARTIAL, false },
		{ "scrolled", STATIC | DYNAMIC | VSM::ENTRY_SCROLLED, 0u, Case::PARTIAL, false },
		{ "uncached", STATIC | DYNAMIC | VSM::ENTRY_UNCACHED, VSM::ENTRY_UNCACHED, Case::PARTIAL, false },
		{ "coarse", STATIC | VSM::ENTRY_COARSE, 0u, Case::PARTIAL, true },
		{ "moving casters shown before", STATIC | DYNAMIC | VSM::RECORD_DYNAMIC_SHOWN, 0u, Case::PARTIAL, true },
		{ "moving casters shown before, over still ones", DYNAMIC | VSM::RECORD_DYNAMIC_SHOWN, 0u, Case::PARTIAL, true },
		{ "moving casters shown before, past the slice", DYNAMIC | VSM::RECORD_DYNAMIC_SHOWN, 0u, Case::SKIPPED, true },
	};
	constexpr uint32_t PAGES = sizeof(cases) / sizeof(cases[0]);
	constexpr uint32_t GRID_WIDTH = 4u;
	constexpr uint32_t PAGE_TEXELS = VSM::PAGE_SIZE * VSM::PAGE_SIZE;
	const auto old_depth = [](uint32_t p_page, uint32_t p_layer, uint32_t p_texel) {
		return VSM::depth_pack(2.0f + float(p_page * 3u + p_layer) + float(p_texel % 251u) * 0.01f);
	};
	const uint32_t new_depth = VSM::depth_pack(1.0f);
	LocalVector<uint32_t> pool; // Page, layer, texel.
	pool.resize(PAGES * VSM::POOL_LAYERS * PAGE_TEXELS);
	LocalVector<uint32_t> saved; // Record, layer, texel.
	saved.resize_initialized(PAGES * VSM::POOL_LAYERS * PAGE_TEXELS);
	LocalVector<uint32_t> table;
	table.resize_initialized(VSM::ENTRIES_PER_MAP);
	const uint32_t root = VSM::MIP_COUNT - 1u;
	table[VSM::entry_index(0u, root, 0u, 0u)] = VSM::entry_pack(3u, 3u, ALLOCATED);
	for (uint32_t i = 0u; i < PAGES; i++) {
		table[VSM::entry_index(0u, 0u, i, 0u)] = VSM::entry_pack(i % GRID_WIDTH, i / GRID_WIDTH, ALLOCATED | cases[i].entry_flags);
		for (uint32_t layer = 0u; layer < VSM::POOL_LAYERS; layer++) {
			for (uint32_t texel = 0u; texel < PAGE_TEXELS; texel++) {
				pool[(i * VSM::POOL_LAYERS + layer) * PAGE_TEXELS + texel] = old_depth(i, layer, texel);
			}
		}
	}
	const auto layer_dirty = [&](uint32_t p_record, uint32_t p_layer) {
		return (cases[p_record].record_flags & (p_layer == 0u ? STATIC : DYNAMIC)) != 0u;
	};
	// The dynamic layer keeps what the view drew once its old depth was shown.
	const auto layer_saved = [&](uint32_t p_record, uint32_t p_layer) {
		return p_layer == 0u ? VSM::dirty_record_saved(p_record, cases[p_record].record_flags) : VSM::dirty_record_whole(p_record, cases[p_record].record_flags);
	};
	const auto own_mip = [&](uint32_t p_page) {
		const VSM::LookupResult result = VSM::lookup(table.ptr(), 1u, 0u, Vector2((float(p_page) + 0.5f) / float(VSM::PAGES_PER_SIDE), 0.5f / float(VSM::PAGES_PER_SIDE)), 0u);
		return result.valid && result.mip == 0u;
	};
	for (uint32_t i = 0u; i < PAGES; i++) {
		for (uint32_t layer = 0u; layer < VSM::POOL_LAYERS; layer++) {
			if (!layer_dirty(i, layer)) {
				continue;
			}
			uint32_t *page = pool.ptr() + (i * VSM::POOL_LAYERS + layer) * PAGE_TEXELS;
			if (layer_saved(i, layer)) {
				memcpy(saved.ptr() + (i * VSM::POOL_LAYERS + layer) * PAGE_TEXELS, page, PAGE_TEXELS * sizeof(uint32_t));
			}
			memset(page, 0, PAGE_TEXELS * sizeof(uint32_t));
			const uint32_t drawn = cases[i].raster == Case::FINISHED ? PAGE_TEXELS : (cases[i].raster == Case::PARTIAL ? PAGE_TEXELS / 4u : 0u);
			for (uint32_t texel = 0u; texel < drawn; texel++) {
				page[texel] = new_depth;
			}
		}
		uint32_t &entry = table[VSM::entry_index(0u, 0u, i, 0u)];
		if (cases[i].raster == Case::PARTIAL) {
			VSM::entry_mark_partial(entry);
		} else if (cases[i].raster == Case::SKIPPED) {
			entry = VSM::entry_mark_scrolled(entry);
		}
		// Until now, a lookup of an unfinished page took a coarser one.
		CHECK_MESSAGE(own_mip(i) == (cases[i].raster == Case::FINISHED), cases[i].name);
	}
	for (uint32_t i = 0u; i < PAGES; i++) {
		uint32_t &entry = table[VSM::entry_index(0u, 0u, i, 0u)];
		constexpr uint32_t unfinished = ALLOCATED | VSM::ENTRY_SCROLLED;
		const bool restore = VSM::dirty_record_saved(i, cases[i].record_flags) && (entry & unfinished) == unfinished;
		CHECK_MESSAGE(restore == cases[i].restored, cases[i].name);
		if (!restore) {
			continue;
		}
		for (uint32_t layer = 0u; layer < VSM::POOL_LAYERS; layer++) {
			if (layer_dirty(i, layer) && layer_saved(i, layer)) {
				const uint32_t offset = (i * VSM::POOL_LAYERS + layer) * PAGE_TEXELS;
				memcpy(pool.ptr() + offset, saved.ptr() + offset, PAGE_TEXELS * sizeof(uint32_t));
			}
		}
		entry = VSM::entry_restore(entry, cases[i].record_flags);
	}
	for (uint32_t i = 0u; i < PAGES; i++) {
		INFO(cases[i].name);
		const uint32_t entry = table[VSM::entry_index(0u, 0u, i, 0u)];
		CHECK_EQ(VSM::entry_page_y(entry) * GRID_WIDTH + VSM::entry_page_x(entry), i);
		if (!cases[i].restored) {
			CHECK_EQ(own_mip(i), cases[i].raster == Case::FINISHED);
			continue;
		}
		CHECK_FALSE(VSM::entry_is_partial(entry));
		CHECK(own_mip(i));
		// Still dirty: the layers it lost, and a static refresh that was waiting already.
		CHECK_EQ(entry & VSM::ENTRY_DIRTY_MASK, (cases[i].record_flags | cases[i].entry_flags) & VSM::ENTRY_DIRTY_MASK);
		uint32_t wrong = 0u;
		for (uint32_t layer = 0u; layer < VSM::POOL_LAYERS; layer++) {
			for (uint32_t texel = 0u; texel < PAGE_TEXELS; texel++) {
				const uint32_t drawn = texel < (cases[i].raster == Case::PARTIAL ? PAGE_TEXELS / 4u : 0u) ? new_depth : 0u;
				wrong += pool[(i * VSM::POOL_LAYERS + layer) * PAGE_TEXELS + texel] != (layer_saved(i, layer) ? old_depth(i, layer, texel) : drawn) ? 1u : 0u;
			}
		}
		CHECK_EQ(wrong, 0u);
	}

	// The pass on the GPU: the last allocation mode in both lists, without the indirect buffer it is dispatched from, and
	// before the Hi-Z build (even one that gives up) or, without one, after the NextGeo raster.
	const String alloc_src = FileAccess::get_file_as_string("servers/rendering/renderer_rd/shaders/vsm_allocate_pages.glsl");
	const String inc_src = FileAccess::get_file_as_string("servers/rendering/renderer_rd/shaders/vsm_page_table_inc.glsl");
	const String storage_header = FileAccess::get_file_as_string("servers/rendering/renderer_rd/storage_rd/virtual_shadow_map_storage.h");
	const String storage_src = FileAccess::get_file_as_string("servers/rendering/renderer_rd/storage_rd/virtual_shadow_map_storage.cpp");
	const String cut_src = FileAccess::get_file_as_string("servers/rendering/renderer_rd/forward_clustered/nextgeo_cut.cpp");
	const String forward_src = FileAccess::get_file_as_string("servers/rendering/renderer_rd/forward_clustered/render_forward_clustered.cpp");
	REQUIRE_FALSE(alloc_src.is_empty());
	REQUIRE_FALSE(inc_src.is_empty());
	REQUIRE_FALSE(storage_header.is_empty());
	REQUIRE_FALSE(storage_src.is_empty());
	REQUIRE_FALSE(cut_src.is_empty());
	REQUIRE_FALSE(forward_src.is_empty());
	CHECK(inc_src.contains("return record < VSM_SAVED_PAGES && (flags & (VSM_ENTRY_SCROLLED | VSM_ENTRY_UNCACHED)) == 0u;"));
	CHECK(inc_src.contains("return vsm_dirty_record_saved(record, flags) && (flags & VSM_RECORD_DYNAMIC_SHOWN) == 0u;"));
	// The static layer follows dirty_record_saved(), the dynamic one dirty_record_whole(), both when saved and when restored.
	CHECK_EQ(alloc_src.count("bool save = vsm_dirty_record_saved(record, page.w);"), 1);
	CHECK_EQ(alloc_src.count("bool save_dynamic = vsm_dirty_record_whole(record, page.w);"), 1);
	CHECK_EQ(alloc_src.count("if (save) {\n\t\t\t\t\tsaved_pages.texels[vsm_saved_texel(record, 0u, x, y)] = imageLoad(pool, ivec3(texel, 0)).r;"), 1);
	CHECK_EQ(alloc_src.count("if (save_dynamic) {\n\t\t\t\t\tsaved_pages.texels[vsm_saved_texel(record, 1u, x, y)] = imageLoad(pool, ivec3(texel, 1)).r;"), 1);
	CHECK_EQ(alloc_src.count("if (!vsm_dirty_record_saved(record, page.w)) {\n\t\treturn;"), 1);
	CHECK_EQ(alloc_src.count("bool old_dynamic = dynamic_layer && vsm_dirty_record_whole(record, page.w);"), 1);
	CHECK_EQ(alloc_src.count("if (static_layer) {\n\t\t\t\timageStore(pool, ivec3(texel, 0), uvec4(saved_pages.texels[vsm_saved_texel(record, 0u, x, y)]));"), 1);
	CHECK_EQ(alloc_src.count("if (old_dynamic) {\n\t\t\t\timageStore(pool, ivec3(texel, 1), uvec4(saved_pages.texels[vsm_saved_texel(record, 1u, x, y)]));"), 1);
	CHECK_EQ(alloc_src.count("if (old_dynamic) {\n\t\t\t\tuint prev_mask = atomicOr(dynamic_mask.words[p >> 5u], 1u << (p & 31u));"), 1);
	const int restore_enum = storage_header.find("\t\tALLOCATE_MODE_RESTORE,");
	REQUIRE_GE(restore_enum, 0);
	CHECK_EQ(storage_header.find("\t\tALLOCATE_MODE_", restore_enum + 1), storage_header.find("\t\tALLOCATE_MODE_MAX,"));
	const int restore_mode = storage_src.find("allocate_modes.push_back(\"\\n#define MODE_RESTORE\\n\");");
	REQUIRE_GE(restore_mode, 0);
	CHECK_EQ(storage_src.rfind("allocate_modes.push_back("), restore_mode);
	CHECK_EQ(alloc_src.count("binding = 8,"), 1);
	const int indirect_guard = alloc_src.rfind("#if", alloc_src.find("binding = 8,"));
	REQUIRE_GE(indirect_guard, 0);
	const String indirect_modes = alloc_src.substr(indirect_guard, alloc_src.find("\n", indirect_guard) - indirect_guard);
	CHECK(indirect_modes.contains("MODE_MAPS"));
	CHECK_FALSE(indirect_modes.contains("MODE_RESTORE"));
	CHECK_FALSE(indirect_modes.contains("MODE_CLEAR"));
	const int hiz_build = cut_src.find("void NextGeoCut::_dispatch_vsm_hiz_build(");
	REQUIRE_GE(hiz_build, 0);
	const int hiz_restore = cut_src.find("vsm->restore_unfinished_pages();", hiz_build);
	CHECK_GT(hiz_restore, hiz_build);
	CHECK_LT(hiz_restore, cut_src.find("rd == nullptr", hiz_build));
	CHECK_EQ(cut_src.count("restore_unfinished_pages();"), 1);
	const int raster = forward_src.find("\t\t_vsm_raster_nanite(p_render_data);\n");
	REQUIRE_GE(raster, 0);
	const int raster_restore = forward_src.find("vsm_storage->restore_unfinished_pages();");
	CHECK_GT(raster_restore, raster);
	CHECK_LT(raster_restore, forward_src.find("RENDER_TIMESTAMP(\"Post VSM\");"));
	CHECK_EQ(forward_src.count("restore_unfinished_pages();"), 1);
}

TEST_CASE("[VSM][NextGeo] Under a lasting overflow, depth that no longer fits the view comes back for one view only") {
	using namespace RendererRD;
	constexpr uint32_t CAPACITY = NEXTGEO_VSM_CLUSTER_CAPACITY;
	constexpr uint32_t PAGE_CLUSTERS = 11000u;
	constexpr uint32_t ROUNDS = 2u;
	constexpr uint32_t GRID_WIDTH = 64u;
	constexpr uint32_t BURST_VIEWS = 12u;
	enum Load {
		MOVING_CASTERS, // Dynamic layers only, as with wind.
		MOVING_LIGHT, // A spot light: every kept static page.
		CHANGED_CASTERS, // Static pages under a still light.
		BURST, // Casters that count as moving for BURST_VIEWS, too many for any page to finish, then a light load.
	};
	struct Result {
		uint32_t longest_old = 0; // Views in a row in which a page showed the depth of an earlier view.
		uint32_t longest_missed = 0; // Views in a row in which a lookup read a page with an unfinished dynamic layer.
		uint32_t last_unfinished = 0; // The last view that left a page unfinished, counted from 1.
		uint32_t restored = 0;
		uint32_t as_drawn = 0; // Unfinished pages whose moving casters are those the view drew, over the old static depth.
		uint32_t coarser = 0; // Unfinished pages without old depth: a lookup takes a coarser level.
	};
	// Every view makes all pages dirty again, more than the cluster list holds. A round that overflows finishes no page.
	const auto run = [&](Load p_load, uint32_t p_count, bool p_note_restores) {
		Result result;
		LocalVector<uint32_t> table;
		table.resize_initialized(VSM::ENTRIES_PER_MAP);
		LocalVector<VSM::PageRecord> pages;
		pages.resize(p_count);
		LocalVector<VSM::DirtyPageRecord> dirty;
		dirty.resize(p_count);
		LocalVector<uint32_t> page_of; // Per dirty record.
		page_of.resize(p_count);
		LocalVector<uint32_t> old_views;
		old_views.resize_initialized(p_count);
		LocalVector<uint32_t> missed_views;
		missed_views.resize_initialized(p_count);
		const auto entry_of = [&](uint32_t p_page) -> uint32_t & {
			return table[VSM::entry_index(0u, 0u, p_page % 64u, p_page / 64u)];
		};
		for (uint32_t i = 0u; i < p_count; i++) {
			entry_of(i) = VSM::entry_pack(i % GRID_WIDTH, i / GRID_WIDTH, VSM::ENTRY_ALLOCATED);
		}
		const uint32_t dirty_maps[1] = { 0u };
		const uint32_t dirty_offsets[1] = { 0u };
		uint32_t slice = NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX;
		for (uint32_t view = 0u; view < 120u; view++) {
			const uint32_t page_clusters = p_load != BURST ? PAGE_CLUSTERS : (view < BURST_VIEWS ? CAPACITY + 1u : 1u);
			if (p_load == MOVING_LIGHT) {
				VSM::invalidate_map_model(table.ptr(), 1u, 0u, VSM::ENTRY_DIRTY_STATIC, pages.ptr(), p_count, GRID_WIDTH, true);
			}
			uint32_t dirty_count = 0u;
			for (uint32_t i = 0u; i < p_count; i++) {
				uint32_t &entry = entry_of(i);
				if (p_load == CHANGED_CASTERS) {
					entry |= VSM::ENTRY_DIRTY_STATIC;
				} else if (p_load == MOVING_CASTERS || (p_load == BURST && view < BURST_VIEWS)) {
					entry |= VSM::ENTRY_DIRTY_DYNAMIC;
				}
				if ((entry & VSM::ENTRY_SCROLLED) != 0u) { // MODE_ASSIGN draws both layers of such a page.
					entry |= VSM::ENTRY_DIRTY_MASK;
				}
				if ((entry & VSM::ENTRY_DIRTY_MASK) == 0u) { // Drawn since the burst.
					old_views[i] = 0u;
					missed_views[i] = 0u;
					continue;
				}
				const uint32_t emit_flags = entry & VSM::ENTRY_FLAGS_MASK;
				page_of[dirty_count] = i;
				VSM::DirtyPageRecord &record = dirty[dirty_count];
				record.packed_page = ((i % 64u) << 8u) | ((i / 64u) << 16u);
				record.phys_entry = entry & ~uint32_t(VSM::ENTRY_FLAGS_MASK);
				record.flags = VSM::dirty_record_flags(emit_flags, p_note_restores ? pages[i].pad : 0u, PAGE_CLUSTERS, false);
				pages[i].pad = VSM::page_flags_emitted(pages[i].pad, emit_flags);
				entry = VSM::entry_after_emit(entry);
				dirty_count++;
			}
			if (dirty_count == 0u) {
				break;
			}

			NextGeoVSMRetryBlock blocks[ROUNDS + 1u] = {};
			const uint32_t active_pages = MIN(slice, dirty_count);
			blocks[0].counters.dirty_pages = dirty_count;
			blocks[0].counters.dirty_page_slice = slice;
			blocks[0].retry[NEXTGEO_VSM_RETRY_HDR_ACTIVE] = 1u;
			blocks[0].retry[NEXTGEO_VSM_RETRY_HDR_SLICE] = active_pages;
			for (uint32_t i = active_pages; i < dirty_count; i++) {
				entry_of(page_of[i]) = VSM::entry_mark_scrolled(entry_of(page_of[i])); // VSM_DEFER.
			}
			for (uint32_t r = 0u; r <= ROUNDS; r++) {
				if (r > 0u && !nextgeo_vsm_retry_setup(r, blocks[r - 1u], blocks[r], dirty.ptr(), dirty_maps, dirty_offsets, 1u, 0u, 1u, CAPACITY, CAPACITY, CAPACITY, 0u)) {
					continue;
				}
				const auto drawn = [&](uint32_t p_page) {
					return r == 0u || (blocks[r].retry[NEXTGEO_VSM_RETRY_S_BASE + (p_page >> 5u)] & (1u << (p_page & 31u))) != 0u;
				};
				uint32_t clusters = 0u;
				for (uint32_t i = 0u; i < active_pages; i++) {
					clusters += drawn(i) ? page_clusters : 0u;
				}
				blocks[r].counters.cluster_count = clusters;
				for (uint32_t i = 0u; i < active_pages && clusters > CAPACITY; i++) {
					if (drawn(i)) {
						nextgeo_vsm_retry_note_overflow(blocks[r], ROUNDS, dirty[i], i, 1u, table.ptr());
					}
				}
			}
			const uint32_t residual = nextgeo_vsm_retry_commit(blocks[ROUNDS], blocks[0], dirty.ptr(), 1u, table.ptr());
			slice = nextgeo_vsm_next_dirty_page_slice(slice, dirty_count, blocks[0].counters.overflow, blocks[0].counters.cluster_count <= CAPACITY / 4u, 0u, false, residual);

			for (uint32_t i = 0u; i < dirty_count; i++) {
				const uint32_t page = page_of[i];
				uint32_t &entry = entry_of(page);
				if ((entry & VSM::ENTRY_SCROLLED) == 0u) {
					old_views[page] = 0u;
					missed_views[page] = 0u;
					continue;
				}
				result.last_unfinished = view + 1u;
				if (VSM::dirty_record_saved(i, dirty[i].flags)) {
					entry = VSM::entry_restore(entry, dirty[i].flags);
					pages[page].pad = VSM::page_flags_restored(pages[page].pad, dirty[i].flags);
					missed_views[page] += (dirty[i].flags & VSM::ENTRY_DIRTY_DYNAMIC) != 0u ? 1u : 0u;
					result.longest_missed = MAX(result.longest_missed, missed_views[page]);
					if (VSM::dirty_record_whole(i, dirty[i].flags)) {
						old_views[page]++;
						result.longest_old = MAX(result.longest_old, old_views[page]);
						result.restored++;
					} else {
						old_views[page] = 0u;
						result.as_drawn++;
					}
				} else {
					old_views[page] = 0u;
					missed_views[page] = 0u;
					result.coarser++;
				}
			}
		}
		return result;
	};
	for (Load load : { MOVING_CASTERS, MOVING_LIGHT }) {
		for (uint32_t count : { 250u, 400u }) {
			CAPTURE(int(load));
			CAPTURE(count);
			const Result result = run(load, count, true);
			CHECK_GT(result.restored, 0u);
			CHECK_EQ(result.longest_old, 1u);
			// About 128 pages finish per view: up to twice as many take turns. Past that, moving casters lose their shadow in
			// some pages, but the still ones there keep theirs. The slice never reaches those pages, so after a while a
			// coarser level has to show the moving casters. An old light's depth is wrong throughout: a coarser level at once.
			CHECK_EQ(result.as_drawn == 0u, load == MOVING_LIGHT || count == 250u);
			CHECK_EQ(result.coarser == 0u, count == 250u);
			CHECK_EQ(result.longest_missed, load == MOVING_LIGHT ? 0u : (count == 250u ? 1u : VSM::PAGE_MISSED_VIEWS));
			// Without the note, the last pages of the list would keep the depth of the first view.
			CHECK_GT(run(load, count, false).longest_old, 100u);
		}
	}
	// Under a still light the old static depth stays right but for what changed: it comes back as often as needed.
	const Result still = run(CHANGED_CASTERS, 250u, true);
	CHECK_GT(still.restored, 0u);
	CHECK_EQ(still.as_drawn, 0u);
	CHECK_EQ(still.coarser, 0u);
	CHECK_EQ(still.longest_missed, 0u);
	// After a burst the slice reaches every page that can be saved before that limit: none ever takes a coarser level.
	const Result burst = run(BURST, VSM::SAVED_PAGES, true);
	CHECK_GT(burst.as_drawn, 0u);
	CHECK_EQ(burst.coarser, 0u);
	CHECK_GT(burst.last_unfinished, BURST_VIEWS);
	CHECK_LT(burst.last_unfinished, VSM::PAGE_MISSED_VIEWS);
	CHECK_EQ(burst.longest_missed, burst.last_unfinished);

	// The layers count on their own: only drawing a restored layer again takes its copy away.
	constexpr uint32_t STATIC = VSM::ENTRY_DIRTY_STATIC;
	constexpr uint32_t DYNAMIC = VSM::ENTRY_DIRTY_DYNAMIC;
	const uint32_t dynamic_back = VSM::page_flags_restored(0u, VSM::dirty_record_flags(DYNAMIC, 0u, 0u, false));
	CHECK_EQ(dynamic_back, VSM::PAGE_FLAG_RESTORED_DYNAMIC);
	CHECK(VSM::dirty_record_whole(0u, VSM::dirty_record_flags(STATIC, dynamic_back, 0u, false)));
	CHECK_FALSE(VSM::dirty_record_whole(0u, VSM::dirty_record_flags(DYNAMIC, dynamic_back, 0u, false)));
	CHECK_EQ(VSM::page_flags_emitted(dynamic_back, STATIC), dynamic_back);
	// Still casters keep their shadow while moving ones fail in the same page, for PAGE_MISSED_VIEWS views in a row. The
	// limit also ends the missing or second shadow of a caster that changed its layer. A finished draw starts it again.
	const auto usable_views = [](uint32_t p_page_flags) {
		uint32_t flags = p_page_flags;
		for (uint32_t views = 0u; views < 100u; views++) {
			const uint32_t record = VSM::dirty_record_flags(STATIC | DYNAMIC, flags, 0u, false);
			if (!VSM::dirty_record_saved(0u, record)) {
				return views;
			}
			flags = VSM::page_flags_restored(VSM::page_flags_emitted(flags, STATIC | DYNAMIC), record);
		}
		return 100u;
	};
	CHECK_EQ(usable_views(0u), VSM::PAGE_MISSED_VIEWS);
	CHECK_EQ(usable_views(VSM::PAGE_MISSED_MASK), VSM::PAGE_MISSED_VIEWS);
	CHECK_EQ(usable_views(VSM::PAGE_FLAG_RESTORED_DYNAMIC | VSM::PAGE_MISSED_MASK), 0u);
	CHECK_EQ(VSM::page_flags_emitted(VSM::PAGE_MISSED_MASK, DYNAMIC), 0u);
	// Only the dynamic layer counts, and the neighboring flags stay.
	CHECK(VSM::dirty_record_saved(0u, VSM::dirty_record_flags(STATIC, VSM::PAGE_FLAG_RESTORED_DYNAMIC | VSM::PAGE_MISSED_MASK, 0u, false)));
	constexpr uint32_t OTHER_FLAGS = ~(VSM::PAGE_FLAG_RESTORED_DYNAMIC | VSM::PAGE_MISSED_MASK);
	CHECK_EQ(VSM::page_flags_emitted(0xFFFFFFFFu, DYNAMIC), OTHER_FLAGS | VSM::PAGE_MISSED_MASK);
	const uint32_t old_light = VSM::dirty_record_flags(STATIC, VSM::PAGE_FLAG_LIGHT_CHANGED, 0u, false);
	CHECK(VSM::dirty_record_saved(0u, old_light));
	CHECK_EQ(VSM::page_flags_emitted(VSM::PAGE_FLAG_LIGHT_CHANGED, DYNAMIC), VSM::PAGE_FLAG_LIGHT_CHANGED); // The static refresh waits.
	const uint32_t static_back = VSM::page_flags_restored(VSM::page_flags_emitted(VSM::PAGE_FLAG_LIGHT_CHANGED, STATIC), old_light);
	CHECK_EQ(static_back, VSM::PAGE_FLAG_RESTORED_STATIC);
	CHECK_FALSE(VSM::dirty_record_saved(0u, VSM::dirty_record_flags(STATIC, static_back, 0u, false)));
	CHECK_EQ(VSM::page_flags_restored(0u, VSM::dirty_record_flags(STATIC, 0u, 0u, false)), 0u);
	CHECK_FALSE(VSM::dirty_record_saved(0u, VSM::dirty_record_flags(STATIC | DYNAMIC, 0u, 0u, true)));

	// The shaders' copies.
	const String alloc_src = FileAccess::get_file_as_string("servers/rendering/renderer_rd/shaders/vsm_allocate_pages.glsl");
	const String invalidate_src = FileAccess::get_file_as_string("servers/rendering/renderer_rd/shaders/vsm_invalidate.glsl");
	REQUIRE_FALSE(alloc_src.is_empty());
	REQUIRE_FALSE(invalidate_src.is_empty());
	CHECK_EQ(invalidate_src.count("vsm_sink(atomicOr(pages.data[p].w, VSM_PAGE_FLAG_LIGHT_CHANGED));"), 1);
	CHECK_EQ(alloc_src.count("const uint missed_too_long = VSM_PAGE_FLAG_RESTORED_DYNAMIC | VSM_PAGE_MISSED_MASK;"), 1);
	CHECK_EQ(alloc_src.count("bool outdated = (draws_static && (page_flags & VSM_PAGE_FLAG_RESTORED_STATIC) != 0u) || (draws_dynamic && (page_flags & missed_too_long) == missed_too_long);"), 1);
	CHECK_EQ(alloc_src.count("uint flags = emit_flags | (new_page || outdated ? VSM_ENTRY_SCROLLED : 0u);"), 1);
	CHECK_EQ(alloc_src.count("uint missed = (flags & VSM_PAGE_FLAG_RESTORED_DYNAMIC) != 0u ? min((flags & VSM_PAGE_MISSED_MASK) + (1u << VSM_PAGE_MISSED_SHIFT), VSM_PAGE_MISSED_MASK) : 0u;"), 1);
	CHECK_EQ(alloc_src.count("(page.w & (VSM_PAGE_ERROR_MASK | VSM_PAGE_FLAG_RESTORED_DYNAMIC | VSM_PAGE_MISSED_MASK)) | VSM_PAGE_FLAG_HAS_DYNAMIC_PREV"), 1);
	CHECK_EQ(alloc_src.count("flags |= draws_dynamic && (page_flags & VSM_PAGE_FLAG_RESTORED_DYNAMIC) != 0u ? VSM_RECORD_DYNAMIC_SHOWN : 0u;"), 1);
	CHECK_EQ(alloc_src.count("flags |= min(cost, VSM_RECORD_COST_MASK) | ((page_flags & VSM_PAGE_FLAG_LIGHT_CHANGED) != 0u ? VSM_RECORD_LIGHT_CHANGED : 0u);"), 1);
	CHECK_EQ(alloc_src.count("(flags & ~(VSM_PAGE_FLAG_HAS_DYNAMIC_PREV | VSM_PAGE_FLAG_HAS_DYNAMIC_CURR | VSM_PAGE_FLAG_RESTORED_DYNAMIC | VSM_PAGE_MISSED_MASK)) | prev | missed;"), 1);
	CHECK_EQ(alloc_src.count("flags & ~(VSM_PAGE_ERROR_MASK | VSM_PAGE_FLAG_LIGHT_CHANGED | VSM_PAGE_FLAG_RESTORED_STATIC)"), 1);
	CHECK_EQ(alloc_src.count("pages.data[p].w |= ((page.w & VSM_RECORD_LIGHT_CHANGED) != 0u ? VSM_PAGE_FLAG_RESTORED_STATIC : 0u) | (dynamic_layer ? VSM_PAGE_FLAG_RESTORED_DYNAMIC : 0u);"), 1);
}

TEST_CASE("[VSM][NextGeo] Extra retries drain a dense shadow burst without redrawing successful pages") {
	using namespace RendererRD;
	constexpr uint32_t count = 96u;
	constexpr uint32_t cost = 5u;
	constexpr uint32_t capacity = count * cost / 4u;
	const uint32_t maps[] = { 0u };
	const uint32_t offsets[] = { 0u };
	VSM::DirtyPageRecord dirty[count] = {};
	NextGeoVSMRetryBlock rounds[NEXTGEO_VSM_RETRY_BLOCK_COUNT] = {};
	NextGeoVSMRetryBlock &main = rounds[0];
	main.counters.dirty_pages = count;
	main.counters.dirty_page_slice = count;
	main.counters.cluster_count = count * cost;
	main.retry[NEXTGEO_VSM_RETRY_HDR_ACTIVE] = 1u;
	main.retry[NEXTGEO_VSM_RETRY_HDR_SLICE] = count;
	LocalVector<uint32_t> table;
	table.resize_initialized(VSM::ENTRIES_PER_MAP);
	for (uint32_t i = 0u; i < count; i++) {
		dirty[i].packed_page = i << 8u;
		dirty[i].flags = VSM::ENTRY_DIRTY_STATIC;
		table[VSM::entry_index(0u, 0u, i, 0u)] = VSM::entry_pack(i, 0u, VSM::ENTRY_ALLOCATED | VSM::ENTRY_DIRTY_STATIC);
		nextgeo_vsm_retry_note_overflow(main, NEXTGEO_VSM_RETRY_ROUNDS_MAX, dirty[i], i, 1u, table.ptr());
	}
	bool drawn[count] = {};
	uint32_t total = 0u;
	for (uint32_t r = 1u; r < NEXTGEO_VSM_RETRY_BLOCK_COUNT; r++) {
		NextGeoVSMRetryBlock &round = rounds[r];
		const bool active = nextgeo_vsm_retry_setup(r, rounds[r - 1u], round, dirty, maps, offsets, 1u, 0u, 1u, capacity, capacity, capacity, 0u);
		CHECK_EQ(active, total < count);
		for (uint32_t i = 0u; i < count; i++) {
			if (active && (round.retry[NEXTGEO_VSM_RETRY_S_BASE + (i >> 5u)] & (1u << (i & 31u))) != 0u) {
				CHECK_FALSE(drawn[i]);
				drawn[i] = true;
				round.counters.cluster_count += cost;
				total++;
			}
		}
		CHECK_LE(round.counters.cluster_count, capacity);
		if (r == NEXTGEO_VSM_RETRY_ROUNDS_DEFAULT) {
			CHECK_LT(total, count);
		}
	}
	CHECK_EQ(total, count);
	CHECK_EQ(nextgeo_vsm_retry_commit(rounds[NEXTGEO_VSM_RETRY_ROUNDS_MAX], main, dirty, 1u, table.ptr()), 0u);
	CHECK_EQ(main.counters.retry_pages, count);
	CHECK_GT(main.counters.retry_rounds_active, NEXTGEO_VSM_RETRY_ROUNDS_DEFAULT);
	CHECK_LT(main.counters.retry_rounds_active, NEXTGEO_VSM_RETRY_ROUNDS_MAX);
	CHECK_EQ(main.counters.partial_pages, 0u);
}

TEST_CASE("[VSM][NextGeo] GPU overflow retry rounds absorb bursts and prioritize COARSE fallback pages (#336)") {
	using namespace RendererRD;

	// Retry layout & env parser invariants.
	CHECK_EQ(sizeof(NextGeoVSMRetryBlock), size_t(NEXTGEO_VSM_COUNTER_BUFFER_BYTES));
	CHECK_EQ(offsetof(NextGeoVSMParams, retry_rounds), size_t(356));
	CHECK_EQ(offsetof(NextGeoVSMCounters, retry_rounds_active), size_t(37u * sizeof(uint32_t)));
	CHECK_EQ(offsetof(NextGeoVSMCounters, retry_pages), size_t(38u * sizeof(uint32_t)));
	CHECK_EQ(offsetof(NextGeoVSMCounters, retry_overflow), size_t(39u * sizeof(uint32_t)));
	CHECK_EQ(nextgeo_vsm_parse_retry_rounds("0"), 0);
	CHECK_EQ(nextgeo_vsm_parse_retry_rounds("1"), 1);
	CHECK_EQ(nextgeo_vsm_parse_retry_rounds("2"), 2);
	CHECK_EQ(nextgeo_vsm_parse_retry_rounds(" 2 "), 2);
	CHECK_EQ(nextgeo_vsm_parse_retry_rounds(""), -1);
	CHECK_EQ(nextgeo_vsm_parse_retry_rounds("-1"), -1);
	CHECK_EQ(nextgeo_vsm_parse_retry_rounds("3"), 3);
	CHECK_EQ(nextgeo_vsm_parse_retry_rounds("8"), 8);
	CHECK_EQ(nextgeo_vsm_parse_retry_rounds("9"), -1);
	CHECK_EQ(nextgeo_vsm_parse_retry_rounds("abc"), -1);

	// 1. Clean frame: zero retry rounds active, zero residual pages, zero partial marks.
	{
		LocalVector<VSM::DirtyPageRecord> dirty;
		dirty.resize(64u);
		const uint32_t dirty_maps[1] = { 0u };
		const uint32_t dirty_offsets[1] = { 0u };
		LocalVector<uint32_t> page_table;
		page_table.resize_initialized(VSM::ENTRIES_PER_MAP);
		NextGeoVSMRetryBlock r0 = {};
		r0.counters.dirty_pages = 64u;
		r0.counters.dirty_page_slice = 64u;
		r0.counters.cluster_count = 500000u;
		r0.retry[NEXTGEO_VSM_RETRY_HDR_ACTIVE] = 1u;
		r0.retry[NEXTGEO_VSM_RETRY_HDR_D_BEGIN] = 0u;
		r0.retry[NEXTGEO_VSM_RETRY_HDR_SLICE] = 64u;
		NextGeoVSMRetryBlock r1 = {};
		NextGeoVSMRetryBlock r2 = {};
		CHECK_FALSE(nextgeo_vsm_retry_setup(1u, r0, r1, dirty.ptr(), dirty_maps, dirty_offsets, 1u, 0u, 1u, 1024u, 1024u, 1000000u, 0u));
		CHECK_EQ(r1.retry[NEXTGEO_VSM_RETRY_HDR_ACTIVE], 0u);
		CHECK_FALSE(nextgeo_vsm_retry_setup(2u, r1, r2, dirty.ptr(), dirty_maps, dirty_offsets, 1u, 0u, 1u, 1024u, 1024u, 1000000u, 0u));
		const uint32_t residual = nextgeo_vsm_retry_commit(r2, r0, dirty.ptr(), 1u, page_table.ptr());
		CHECK_EQ(residual, 0u);
		CHECK_EQ(r0.counters.partial_pages, 0u);
		CHECK_EQ(r0.counters.retry_rounds_active, 0u);
		CHECK_EQ(r0.counters.retry_pages, 0u);
		CHECK_EQ(r0.counters.retry_overflow, 0u);
	}

	// 2. Real-world valley_rift f93 pattern: 160 active pages, 159 fail due to 0.9% cluster overshoot
	// (1,057,608 vs 1,048,576). Round 1 selects ~half (80 pages), finishes cleanly at ~50% utilization;
	// Round 2 selects the remaining 79 pages using utilization-guided K2 and finishes cleanly -> 0 partial pages!
	{
		const uint32_t N = 160u;
		const uint32_t cap = 1048576u;
		LocalVector<VSM::DirtyPageRecord> dirty;
		dirty.resize(N);
		LocalVector<uint32_t> page_table;
		page_table.resize_initialized(4u * VSM::ENTRIES_PER_MAP);
		for (uint32_t i = 0u; i < N; i++) {
			const uint32_t map = i / 40u;
			const uint32_t sx = i % 40u;
			dirty[i].map = map;
			dirty[i].packed_page = sx << 8u;
			dirty[i].flags = VSM::ENTRY_DIRTY_STATIC | (i < 16u ? VSM::ENTRY_COARSE : 0u);
			page_table[VSM::entry_index(map, 0u, sx, 0u)] = VSM::entry_pack(i, 0u, VSM::ENTRY_ALLOCATED | VSM::ENTRY_DIRTY_STATIC);
		}
		const uint32_t dirty_maps[4] = { 0u, 1u, 2u, 3u };
		const uint32_t dirty_offsets[4] = { 0u, 40u, 80u, 120u };

		NextGeoVSMRetryBlock r0 = {};
		r0.counters.dirty_pages = N;
		r0.counters.dirty_page_slice = N;
		r0.counters.cluster_count = 1057608u; // 0.9% over 1M
		r0.counters.group_count = 200000u;
		r0.counters.seeded_pairs = 50000u;
		r0.retry[NEXTGEO_VSM_RETRY_HDR_ACTIVE] = 1u;
		r0.retry[NEXTGEO_VSM_RETRY_HDR_D_BEGIN] = 0u;
		r0.retry[NEXTGEO_VSM_RETRY_HDR_SLICE] = N;
		for (uint32_t i = 1u; i < N; i++) {
			nextgeo_vsm_retry_note_overflow(r0, 2u, dirty[i], i, 4u, page_table.ptr());
		}

		NextGeoVSMRetryBlock r1 = {};
		REQUIRE(nextgeo_vsm_retry_setup(1u, r0, r1, dirty.ptr(), dirty_maps, dirty_offsets, 4u, 0u, 4u, NEXTGEO_VSM_NODE_CAPACITY, NEXTGEO_VSM_GROUP_CAPACITY, cap, 0u));
		CHECK_EQ(r1.retry[NEXTGEO_VSM_RETRY_HDR_ACTIVE], 1u);
		const uint32_t k1 = r1.retry[NEXTGEO_VSM_RETRY_HDR_K];
		CHECK_GE(k1, 70u);
		CHECK_LE(k1, 85u);
		// Every COARSE page (1..15) must be selected in round 1.
		for (uint32_t i = 1u; i < 16u; i++) {
			CHECK((r1.retry[NEXTGEO_VSM_RETRY_S_BASE + (i >> 5u)] & (1u << (i & 31u))) != 0u);
		}
		// Simulate round 1 completing cleanly at proportional cluster load (~6610 clusters/page).
		r1.counters.cluster_count = k1 * 6610u;
		r1.counters.group_count = k1 * 1250u;
		r1.counters.seeded_pairs = k1 * 312u;

		NextGeoVSMRetryBlock r2 = {};
		REQUIRE(nextgeo_vsm_retry_setup(2u, r1, r2, dirty.ptr(), dirty_maps, dirty_offsets, 4u, 0u, 4u, NEXTGEO_VSM_NODE_CAPACITY, NEXTGEO_VSM_GROUP_CAPACITY, cap, 0u));
		const uint32_t k2 = r2.retry[NEXTGEO_VSM_RETRY_HDR_K];
		// Remaining 159 - k1 pages must all fit in round 2!
		CHECK_EQ(k2, (N - 1u) - k1);
		r2.counters.cluster_count = k2 * 6610u;
		r2.counters.group_count = k2 * 1250u;
		r2.counters.seeded_pairs = k2 * 312u;

		const uint32_t residual = nextgeo_vsm_retry_commit(r2, r0, dirty.ptr(), 4u, page_table.ptr());
		CHECK_EQ(residual, 0u);
		CHECK_EQ(r0.counters.partial_pages, 0u);
		CHECK_EQ(r0.counters.retry_rounds_active, 2u);
		CHECK_EQ(r0.counters.retry_pages, N - 1u);
		CHECK_EQ(r0.counters.retry_overflow, 0u);
		CHECK_EQ(r0.retry[NEXTGEO_VSM_RETRY_HDR_RESIDUAL_PAGES], 0u);
	}

	// 3. COARSE-first prioritization under extreme 4x overload: even when fine pages overflow and stay
	// residual, COARSE fallback pages located at high dirty indices are still prioritized into S_1 and complete cleanly!
	{
		const uint32_t N = 200u;
		const uint32_t cap = 1000u;
		LocalVector<VSM::DirtyPageRecord> dirty;
		dirty.resize(N);
		for (uint32_t i = 0u; i < N; i++) {
			dirty[i].map = i / 50u;
			dirty[i].packed_page = (i % 50u) << 8u;
			dirty[i].flags = VSM::ENTRY_DIRTY_STATIC | (i >= 190u ? VSM::ENTRY_COARSE : 0u);
		}
		const uint32_t dirty_maps[4] = { 0u, 1u, 2u, 3u };
		const uint32_t dirty_offsets[4] = { 0u, 50u, 100u, 150u };

		NextGeoVSMRetryBlock r0 = {};
		r0.counters.dirty_pages = N;
		r0.counters.dirty_page_slice = N;
		r0.counters.cluster_count = 4000u; // 4x over cap
		r0.retry[NEXTGEO_VSM_RETRY_HDR_ACTIVE] = 1u;
		r0.retry[NEXTGEO_VSM_RETRY_HDR_D_BEGIN] = 0u;
		r0.retry[NEXTGEO_VSM_RETRY_HDR_SLICE] = N;
		for (uint32_t i = 0u; i < N; i++) {
			nextgeo_vsm_retry_note_overflow(r0, 2u, dirty[i], i, 4u, nullptr);
		}

		NextGeoVSMRetryBlock r1 = {};
		REQUIRE(nextgeo_vsm_retry_setup(1u, r0, r1, dirty.ptr(), dirty_maps, dirty_offsets, 4u, 0u, 4u, 10000u, 10000u, cap, 0u));
		CHECK_EQ(r1.retry[NEXTGEO_VSM_RETRY_HDR_K], 25u); // (200 * 64) >> 9 = 25
		// All 10 COARSE pages at indices 190..199 MUST be in S_1 despite being at the tail!
		for (uint32_t i = 190u; i < 200u; i++) {
			CHECK((r1.retry[NEXTGEO_VSM_RETRY_S_BASE + (i >> 5u)] & (1u << (i & 31u))) != 0u);
		}
		// z_base / z_count spans maps 0..3 because S_1 contains coarse pages in map 3 + fine pages in map 0.
		CHECK_EQ(r1.retry[NEXTGEO_VSM_RETRY_HDR_Z_BASE], 0u);
		CHECK_EQ(r1.retry[NEXTGEO_VSM_RETRY_HDR_Z_COUNT], 4u);
	}

	// 4. S-mask filtering in nextgeo_vsm_seed_aabb_masked() only emits selected dirty pages.
	{
		const Basis sun = Basis::from_euler(Vector3(Math::deg_to_rad(-60.0f), Math::deg_to_rad(15.0f), 0.0f));
		const VSM::MapData clip0 = VSM::map_data_clipmap(sun, 0, Vector2i(0, 0), 100.0f);
		LocalVector<uint32_t> page_table;
		page_table.resize_initialized(VSM::ENTRIES_PER_MAP);
		LocalVector<uint32_t> dirty_mask;
		dirty_mask.resize_initialized(VSM::DIRTY_MASK_WORDS_PER_MAP);
		LocalVector<uint32_t> dirty_index;
		dirty_index.resize(64u);
		for (uint32_t i = 0u; i < 64u; i++) {
			dirty_index[i] = 0xFFFFFFFFu;
		}
		LocalVector<VSM::DirtyPageRecord> dirty;
		const uint32_t d_begin = 10u;
		dirty.resize(d_begin + 4u);
		for (uint32_t i = 0u; i < 4u; i++) {
			const uint32_t local = VSM::mip_entry_offset(0u) + i;
			page_table[local] = VSM::entry_pack(i, 0u, VSM::ENTRY_ALLOCATED | VSM::ENTRY_DIRTY_STATIC);
			dirty_mask[local >> 5u] |= (1u << (local & 31u));
			dirty_index[i] = d_begin + i;
			dirty[d_begin + i].map = 0u;
			dirty[d_begin + i].packed_page = (i << 8u);
			dirty[d_begin + i].phys_entry = page_table[local];
			dirty[d_begin + i].flags = VSM::ENTRY_DIRTY_STATIC;
		}
		uint32_t s_mask[NEXTGEO_VSM_RETRY_MASK_WORDS] = {};
		s_mask[0] = (1u << 1u) | (1u << 3u); // Only dirty indices d_begin+1 and d_begin+3.
		LocalVector<uint32_t> emitted;
		nextgeo_vsm_seed_aabb_masked(Vector3(-50.0f, -50.0f, -50.0f), Vector3(50.0f, 50.0f, 50.0f), 0u, clip0, d_begin, d_begin + 4u, VSM::ENTRY_DIRTY_STATIC,
				dirty.ptr(), page_table.ptr(), dirty_mask.ptr(), dirty_index.ptr(), 64u, 64u, emitted, false, 0.0f, s_mask, d_begin);
		CHECK_EQ(emitted.size(), 2u);
		CHECK_EQ(emitted[0], d_begin + 1u);
		CHECK_EQ(emitted[1], d_begin + 3u);
	}

	// 5. Randomized 1,000-seed simulation: verifies depth-max equivalence on every absorbed overflow
	// (every page that is not marked partial in the page table receives the exact max depth of ALL its casters).
	{
		uint64_t rng = 0x5EED12349ABCDEF0ull;
		auto next_u32 = [&]() -> uint32_t {
			rng ^= rng << 13u;
			rng ^= rng >> 7u;
			rng ^= rng << 17u;
			return uint32_t(rng);
		};
		uint32_t total_overflow_seeds = 0u;
		uint32_t total_absorbed_seeds = 0u;
		uint32_t total_saved = 0u;
		uint32_t total_unsaved = 0u;
		LocalVector<uint32_t> page_table;
		page_table.resize_initialized(VSM::ENTRIES_PER_MAP);
		const uint32_t dirty_maps[1] = { 0u };
		const uint32_t dirty_offsets[1] = { 0u };
		for (uint32_t seed = 0u; seed < 1000u; seed++) {
			const uint32_t page_count = 8u + (next_u32() % 180u);
			const uint32_t cap = 64u + (next_u32() % 400u);
			LocalVector<VSM::DirtyPageRecord> dirty;
			dirty.resize(page_count);
			LocalVector<uint32_t> page_cost;
			page_cost.resize(page_count);
			LocalVector<uint32_t> ref_depth;
			ref_depth.resize_initialized(page_count);
			LocalVector<uint32_t> sim_depth;
			sim_depth.resize_initialized(page_count);

			for (uint32_t i = 0u; i < page_count; i++) {
				const uint32_t sx = i & 63u;
				const uint32_t sy = i >> 6u;
				dirty[i].map = 0u;
				dirty[i].packed_page = (sx << 8u) | (sy << 16u);
				// Every fifth page does not get all of its old depth back: it is new or scrolled, or its moving casters' was shown.
				dirty[i].flags = VSM::ENTRY_DIRTY_STATIC | ((i < 4u) ? VSM::ENTRY_COARSE : 0u) | ((i % 10u) == 4u ? VSM::ENTRY_SCROLLED : 0u) | ((i % 10u) == 9u ? VSM::ENTRY_DIRTY_DYNAMIC | VSM::RECORD_DYNAMIC_SHOWN : 0u);
				page_table[VSM::entry_index(0u, 0u, sx, sy)] = VSM::entry_pack(i, 0u, VSM::ENTRY_ALLOCATED | VSM::ENTRY_DIRTY_STATIC);
				// Mix light and heavy pages; keep per-page cost well within cap so single pages fit.
				page_cost[i] = 1u + (next_u32() % MAX(cap / 20u, 2u));
				ref_depth[i] = 100u + page_cost[i] * 7u + (i & 31u);
			}

			auto run_round_sim = [&](NextGeoVSMRetryBlock &r_blk, bool p_filtered) {
				uint32_t used = 0u;
				// Interleave emitters across pages (simulating GPU atomic arrival order).
				uint32_t max_steps = 0u;
				for (uint32_t i = 0u; i < page_count; i++) {
					max_steps = MAX(max_steps, page_cost[i]);
				}
				for (uint32_t step = 0u; step < max_steps; step++) {
					for (uint32_t i = 0u; i < page_count; i++) {
						if (step >= page_cost[i]) {
							continue;
						}
						if (p_filtered && (r_blk.retry[NEXTGEO_VSM_RETRY_S_BASE + (i >> 5u)] & (1u << (i & 31u))) == 0u) {
							continue;
						}
						const uint32_t slot = used++;
						if (slot >= cap) {
							nextgeo_vsm_retry_note_overflow(r_blk, 2u, dirty[i], i, 1u, page_table.ptr());
						} else {
							const uint32_t caster_depth = 100u + (step + 1u) * 7u + (i & 31u);
							sim_depth[i] = MAX(sim_depth[i], caster_depth);
						}
					}
				}
				r_blk.counters.cluster_count = used;
			};

			NextGeoVSMRetryBlock r0 = {};
			r0.counters.dirty_pages = page_count;
			r0.counters.dirty_page_slice = page_count;
			r0.retry[NEXTGEO_VSM_RETRY_HDR_ACTIVE] = 1u;
			r0.retry[NEXTGEO_VSM_RETRY_HDR_D_BEGIN] = 0u;
			r0.retry[NEXTGEO_VSM_RETRY_HDR_SLICE] = page_count;
			run_round_sim(r0, false);
			if (r0.counters.overflow > 0u) {
				total_overflow_seeds++;
			}

			NextGeoVSMRetryBlock r1 = {};
			if (nextgeo_vsm_retry_setup(1u, r0, r1, dirty.ptr(), dirty_maps, dirty_offsets, 1u, 0u, 1u, cap * 4u, cap * 4u, cap, 0u)) {
				run_round_sim(r1, true);
			}
			NextGeoVSMRetryBlock r2 = {};
			if (nextgeo_vsm_retry_setup(2u, r1, r2, dirty.ptr(), dirty_maps, dirty_offsets, 1u, 0u, 1u, cap * 4u, cap * 4u, cap, 0u)) {
				run_round_sim(r2, true);
			}
			const uint32_t residual = nextgeo_vsm_retry_commit(r2, r0, dirty.ptr(), 1u, page_table.ptr());
			if (r0.counters.overflow > 0u && r0.counters.partial_pages == 0u) {
				total_absorbed_seeds++;
			}
			uint32_t unfinished = 0u;
			uint32_t unsaved = 0u;
			// Invariant: EVERY page not marked partial in COMMIT MUST have exact reference depth!
			for (uint32_t i = 0u; i < page_count; i++) {
				const uint32_t sx = i & 63u;
				const uint32_t sy = i >> 6u;
				const uint32_t entry = page_table[VSM::entry_index(0u, 0u, sx, sy)];
				if (!VSM::entry_is_partial(entry)) {
					CHECK_EQ(sim_depth[i], ref_depth[i]);
				} else {
					unfinished++;
					unsaved += VSM::dirty_record_whole(i, dirty[i].flags) ? 0u : 1u;
				}
			}
			// Every unfinished page is marked and counted; only the ones without all of their old depth hold the next slice back.
			CHECK_EQ(r0.counters.partial_pages, unfinished);
			CHECK_EQ(residual, unsaved);
			total_unsaved += unsaved;
			total_saved += unfinished - unsaved;
		}
		CHECK_GT(total_overflow_seeds, 200u);
		CHECK_GT(total_absorbed_seeds, 50u);
		// New pages take the retry rounds first, so they are a smaller share of what is left than of the pages (1 in 5).
		CHECK_GT(total_saved, total_unsaved * 5u);
	}

	// 6. Pages that would not get all of their old depth back take the first retry round, before COARSE pages that would,
	// and only they count as residual, which halves the next view's slice: page 6 has shown its moving casters' old depth
	// before, page 7 has no old depth.
	{
		constexpr uint32_t N = 8u;
		constexpr uint32_t cap = 1000u;
		VSM::DirtyPageRecord dirty[N] = {};
		LocalVector<uint32_t> page_table;
		page_table.resize_initialized(VSM::ENTRIES_PER_MAP);
		for (uint32_t i = 0u; i < N; i++) {
			dirty[i].packed_page = i << 8u;
			dirty[i].flags = VSM::ENTRY_DIRTY_STATIC | (i < 2u ? VSM::ENTRY_COARSE : 0u) | (i == 6u ? VSM::ENTRY_DIRTY_DYNAMIC | VSM::RECORD_DYNAMIC_SHOWN : 0u) | (i == 7u ? VSM::ENTRY_SCROLLED : 0u);
			page_table[VSM::entry_index(0u, 0u, i, 0u)] = VSM::entry_pack(i, 0u, VSM::ENTRY_ALLOCATED);
		}
		const uint32_t dirty_maps[1] = { 0u };
		const uint32_t dirty_offsets[1] = { 0u };
		NextGeoVSMRetryBlock r0 = {};
		r0.counters.dirty_pages = N;
		r0.counters.dirty_page_slice = NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX;
		r0.counters.cluster_count = cap * 2u; // A quota of (8 * 128) >> 9 = 2 pages.
		r0.retry[NEXTGEO_VSM_RETRY_HDR_ACTIVE] = 1u;
		r0.retry[NEXTGEO_VSM_RETRY_HDR_SLICE] = N;
		for (uint32_t i = 0u; i < N; i++) {
			nextgeo_vsm_retry_note_overflow(r0, 2u, dirty[i], i, 1u, page_table.ptr());
		}
		NextGeoVSMRetryBlock r1 = {};
		REQUIRE(nextgeo_vsm_retry_setup(1u, r0, r1, dirty, dirty_maps, dirty_offsets, 1u, 0u, 1u, cap, cap, cap, 0u));
		CHECK_EQ(r1.retry[NEXTGEO_VSM_RETRY_HDR_K], 2u);
		CHECK_EQ(r1.retry[NEXTGEO_VSM_RETRY_S_BASE], 0xC0u); // Pages 6 and 7.
		// Without the records, dirty-index order alone.
		NextGeoVSMRetryBlock unordered = {};
		REQUIRE(nextgeo_vsm_retry_setup(1u, r0, unordered, nullptr, dirty_maps, dirty_offsets, 1u, 0u, 1u, cap, cap, cap, 0u));
		CHECK_EQ(unordered.retry[NEXTGEO_VSM_RETRY_S_BASE], 0x3u);

		// The second round has room for three: the COARSE pages, then the first fine one. Three cached pages stay over.
		r1.counters.cluster_count = cap / 2u;
		NextGeoVSMRetryBlock r2 = {};
		REQUIRE(nextgeo_vsm_retry_setup(2u, r1, r2, dirty, dirty_maps, dirty_offsets, 1u, 0u, 1u, cap, cap, cap, 0u));
		CHECK_EQ(r2.retry[NEXTGEO_VSM_RETRY_S_BASE], 0x7u);
		NextGeoVSMRetryBlock main = r0;
		LocalVector<uint32_t> committed(page_table);
		uint32_t residual = nextgeo_vsm_retry_commit(r2, main, dirty, 1u, committed.ptr());
		CHECK_EQ(main.counters.partial_pages, 3u);
		CHECK_EQ(residual, 0u);
		CHECK_EQ(main.retry[NEXTGEO_VSM_RETRY_HDR_RESIDUAL_PAGES], 0u);
		CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX, N, main.counters.overflow, false, 0u, false, residual), NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX);

		// One retry round in which page 6 or 7 fails again: it alone is residual among seven unfinished pages.
		for (uint32_t failed : { 6u, 7u }) {
			CAPTURE(failed);
			NextGeoVSMRetryBlock again = r1;
			nextgeo_vsm_retry_note_overflow(again, 1u, dirty[failed], failed, 1u, page_table.ptr());
			main = r0;
			committed = page_table;
			residual = nextgeo_vsm_retry_commit(again, main, dirty, 1u, committed.ptr());
			CHECK_EQ(main.counters.partial_pages, 7u);
			CHECK_EQ(residual, 1u);
			CHECK_EQ(nextgeo_vsm_next_dirty_page_slice(NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX, N, main.counters.overflow, false, 0u, false, residual), N / 2u);
			// Without the records every unfinished page is residual.
			main = r0;
			CHECK_EQ(nextgeo_vsm_retry_commit(again, main, nullptr, 1u, committed.ptr()), 7u);
		}

		const String cluster_src = FileAccess::get_file_as_string("servers/rendering/renderer_rd/shaders/nextgeo/cluster_cull.glsl");
		REQUIRE_FALSE(cluster_src.is_empty());
		CHECK_EQ(cluster_src.count("uint rank = (vsm_dirty_record_whole(d_begin + i, flags) ? 2u : 0u) + ((flags & VSM_ENTRY_COARSE) != 0u ? 0u : 1u);"), 1);
		CHECK_EQ(cluster_src.count("residual += vsm_dirty_record_whole(dirty_idx, rem_rec.w) ? 0u : 1u;"), 1);
	}
}

TEST_CASE("[VSM][NextGeo] The texel limit of streamed detail covers every directional page the shadow cull draws it into (#212)") {
	using namespace RendererRD;
	using VMS = RendererVirtualMeshStorage;
	auto to_record = [](const Transform3D &p_transform, uint32_t p_flags, float p_lod_bias) {
		VMS::Record record;
		for (int row = 0; row < 3; row++) {
			for (int column = 0; column < 3; column++) {
				record.transform[row][column] = float(p_transform.basis.rows[row][column]);
			}
			record.transform[row][3] = float(p_transform.origin[row]);
		}
		record.flags = p_flags;
		record.world_aabb_max[3] = p_lod_bias;
		return record;
	};
	RandomPCG rng(212);
	auto random_basis = [&](bool p_even, bool p_shear) {
		Basis basis = Basis::from_euler(Vector3(rng.random(-3.0f, 3.0f), rng.random(-3.0f, 3.0f), rng.random(-3.0f, 3.0f)));
		const float scale = rng.random(0.05f, 12.0f);
		basis = basis * Basis::from_scale(p_even ? Vector3(scale, scale, scale) : Vector3(scale, scale * rng.random(0.1f, 3.0f), -scale * rng.random(0.1f, 3.0f)));
		if (p_shear) {
			basis = basis * Basis(1, rng.random(-1.0f, 1.0f), 0, 0, 1, rng.random(-1.0f, 1.0f), 0, 0, 1);
		}
		return basis;
	};
	const float sphere[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	uint32_t drawn = 0;
	uint32_t missed = 0;
	uint32_t loose = 0;
	for (uint32_t i = 0; i < 4000u; i++) {
		const bool even = (i & 1u) != 0u;
		const Transform3D parent(random_basis(even, (i & 6u) == 2u), Vector3(1, 2, 3));
		const Transform3D element(random_basis((i & 8u) != 0u, (i & 48u) == 16u), Vector3(-4, 5, 6));
		const float error = Math::pow(2.0f, rng.random(-12.0f, 2.0f));
		const float lod_bias = rng.random(0.25f, 4.0f);
		const float element_scale = nextgeo_vsm_instance_scale(to_record(element, 0u, 1.0f).transform);
		const VMS::Record drawn_record = to_record(parent * element, 0u, lod_bias);
		const float multimesh_limit = nextgeo_vsm_refined_texel_limit(to_record(parent, VMS::RECORD_MULTIMESH_PARENT, lod_bias), error, element_scale);
		const float instance_limit = nextgeo_vsm_refined_texel_limit(drawn_record, error, 1.0f);
		const float exact = error * nextgeo_vsm_instance_scale(drawn_record.transform) * lod_bias;
		loose += instance_limit > exact * 1.01f ? 1u : 0u;
		if (even && (i & 6u) != 2u) {
			loose += multimesh_limit > exact * 1.01f ? 1u : 0u; // A parent that scales evenly adds no slack.
		}
		for (uint32_t level = 0; level < 12u; level++) {
			const VSM::MapData map = VSM::map_data_clipmap(Basis(), level, Vector2i(), 200.0f);
			for (uint32_t mip = 0; mip < VSM::MIP_COUNT; mip++) {
				// The cull's own test at its smallest limit.
				if (nextgeo_vsm_page_projected_error(drawn_record.transform, sphere, error * lod_bias, map, mip, 1.0f, NEXTGEO_VSM_DEFAULT_MAX_TEXEL_ERROR) <= NEXTGEO_VSM_DEFAULT_MAX_TEXEL_ERROR) {
					continue;
				}
				const float texel = map.texel_scale * float(1u << mip);
				drawn++;
				missed += texel < multimesh_limit ? 0u : 1u;
				missed += texel < instance_limit ? 0u : 1u;
			}
		}
	}
	CHECK(drawn > 10000u);
	CHECK(missed == 0u);
	CHECK(loose == 0u);

	const VMS::Record plain = to_record(Transform3D(), 0u, 1.0f);
	CHECK(nextgeo_vsm_refined_texel_limit(plain, 0.0f, 1.0f) == 0.0f);
	CHECK(nextgeo_vsm_refined_texel_limit(plain, VMS::REFINED_ERROR_UNBOUNDED, 1.0f) == VMS::REFINED_ERROR_UNBOUNDED);
	CHECK(nextgeo_vsm_refined_texel_limit(to_record(Transform3D(), 0u, 0.0f), 1.0f, 1.0f) == 0.0f); // Never refines.
	CHECK(nextgeo_vsm_refined_texel_limit(to_record(Transform3D(), VMS::RECORD_MULTIMESH_PARENT, 1.0f), 1.0f, RendererMeshStorage::MULTIMESH_SCALE_UNKNOWN) == VMS::REFINED_ERROR_UNBOUNDED);
	for (uint32_t flag : { uint32_t(VMS::RECORD_HAS_SKELETON), uint32_t(VMS::RECORD_RT_SKINNED), uint32_t(VMS::RECORD_SKINNED_PALETTE), uint32_t(VMS::RECORD_HAS_SPLINE), uint32_t(VMS::RECORD_HAS_ASSEMBLY) }) {
		CHECK(nextgeo_vsm_refined_texel_limit(to_record(Transform3D(), flag, 1.0f), 1.0f, 1.0f) == VMS::REFINED_ERROR_UNBOUNDED);
		CHECK(nextgeo_vsm_refined_texel_limit(to_record(Transform3D(), flag, 1.0f), 0.0f, 1.0f) == 0.0f);
	}
}

TEST_CASE("[VSM][NextGeo] Quantized hysteresis coupling of VSM max_texel_error to main view LOD error") {
	using namespace RendererRD;

	// Default MPE=1.0, scale=1.0 stays exact 1.0 (zero change to default scenes and testbeds).
	CHECK_EQ(nextgeo_vsm_coupled_max_texel_error(1.0f, 1.0f), doctest::Approx(1.0f));
	CHECK_EQ(nextgeo_vsm_coupled_max_texel_error(1.0f, 2.0f), doctest::Approx(1.0f));
	// Step up to 2.0 at >= 2.2 and hold across [1.51..4.39] (no cache thrashing).
	CHECK_EQ(nextgeo_vsm_coupled_max_texel_error(1.0f, 2.25f), doctest::Approx(2.0f));
	CHECK_EQ(nextgeo_vsm_coupled_max_texel_error(2.0f, 1.6f), doctest::Approx(2.0f));
	CHECK_EQ(nextgeo_vsm_coupled_max_texel_error(2.0f, 4.0f), doctest::Approx(2.0f));
	CHECK_EQ(nextgeo_vsm_coupled_max_texel_error(2.0f, 1.5f), doctest::Approx(1.0f));
	// Step up to 4.0 at >= 4.4 (e.g. far_ridge adaptive backoff ~4.9) and hold across [3.01..inf].
	CHECK_EQ(nextgeo_vsm_coupled_max_texel_error(2.0f, 4.9f), doctest::Approx(4.0f));
	CHECK_EQ(nextgeo_vsm_coupled_max_texel_error(1.0f, 4.9f), doctest::Approx(4.0f));
	CHECK_EQ(nextgeo_vsm_coupled_max_texel_error(4.0f, 3.2f), doctest::Approx(4.0f));
	CHECK_EQ(nextgeo_vsm_coupled_max_texel_error(4.0f, 3.0f), doctest::Approx(2.0f));
	CHECK_EQ(nextgeo_vsm_coupled_max_texel_error(4.0f, 1.0f), doctest::Approx(1.0f));
	// Non-finite input safely falls back to 1.0.
	CHECK_EQ(nextgeo_vsm_coupled_max_texel_error(4.0f, NAN), doctest::Approx(1.0f));
}

TEST_CASE("[VSM][NextGeo] Page-mip projected error matches P5 at mip 0 and scales by 2^mip (#217)") {
	using namespace RendererRD;
	using namespace TestVSMNanite;

	const Basis sun = Basis::from_euler(Vector3(Math::deg_to_rad(-55.0f), Math::deg_to_rad(25.0f), 0.0f));
	const VSM::MapData clip0 = VSM::map_data_clipmap(sun, 0, Vector2i(-17, 29), 100.0f);
	const VSM::MapData clip2 = VSM::map_data_clipmap(sun, 2, Vector2i(5, -9), 100.0f);

	Transform3D xf(Basis::from_euler(Vector3(0.2f, -0.4f, 0.1f)).scaled(Vector3(2.0f, 2.0f, 2.0f)), Vector3(1.5f, 0.5f, -2.0f));
	float rows[3][4];
	fill_xform_rows(xf, rows);
	const float lod_sphere[4] = { 0.1f, 0.2f, -0.1f, 0.5f };
	const float err_m = 0.004f;

	// Directional: matches P5 ortho error (error * scale / texel_size) at mip 0 and halves per mip.
	const float dir_mip0 = nextgeo_vsm_page_projected_error(rows, lod_sphere, err_m, clip0, 0u, 1.0f, 1.0f);
	CHECK(dir_mip0 == doctest::Approx(err_m * 2.0f / clip0.texel_scale).epsilon(1e-5f));
	for (uint32_t mip = 1; mip < VSM::MIP_COUNT; mip++) {
		const float dir_m = nextgeo_vsm_page_projected_error(rows, lod_sphere, err_m, clip0, mip, 1.0f, 1.0f);
		CHECK(dir_m == doctest::Approx(dir_mip0 / float(1u << mip)).epsilon(1e-5f));
	}
	// Clipmap level 2 has 4x coarser texels than level 0, matching mip 2 of level 0.
	CHECK(nextgeo_vsm_page_projected_error(rows, lod_sphere, err_m, clip2, 0u, 1.0f, 1.0f) == doctest::Approx(dir_mip0 * 0.25f).epsilon(1e-5f));
	// Infinite error always refines.
	CHECK(nextgeo_vsm_page_projected_error(rows, lod_sphere, 3.4e38f, clip0, 0u, 1.0f, 1.0f) > 1.0f);
	// Mirrored non-uniformly scaled transforms must use the largest axis scale (4.0), never Basis::get_scale()'s max(-4,-1,-1) = -1.
	{
		// Right-multiply (scaled_local) keeps orthogonal columns of lengths (4, 1, 1) under rotation.
		const Transform3D mirrored_xf(Basis::from_euler(Vector3(0.3f, -0.5f, 0.2f)).scaled_local(Vector3(-4.0f, 1.0f, 1.0f)), Vector3(1.5f, 0.5f, -2.0f));
		float mirrored_rows[3][4];
		fill_xform_rows(mirrored_xf, mirrored_rows);
		CHECK(nextgeo_vsm_instance_scale(mirrored_rows) == doctest::Approx(4.0f).epsilon(1e-4f));
		const float mirrored_dir = nextgeo_vsm_page_projected_error(mirrored_rows, lod_sphere, err_m, clip0, 0u, 1.0f, 1.0f);
		CHECK(mirrored_dir == doctest::Approx(err_m * 4.0f / clip0.texel_scale).epsilon(1e-4f));

		// Left-multiply (sheared mirrored transform): Gershgorin bound stays conservatively >= max singular value (4.0).
		const Transform3D sheared_xf(Basis::from_euler(Vector3(0.3f, -0.5f, 0.2f)).scaled(Vector3(-4.0f, 1.0f, 1.0f)), Vector3(1.5f, 0.5f, -2.0f));
		float sheared_rows[3][4];
		fill_xform_rows(sheared_xf, sheared_rows);
		CHECK(nextgeo_vsm_instance_scale(sheared_rows) >= 4.0f - 1e-4f);

		const Transform3D mirrored_aniso(Basis::from_scale(Vector3(-4.0f, 2.0f, 0.5f)), Vector3(0.0f, 0.0f, 0.0f));
		float aniso_rows[3][4];
		fill_xform_rows(mirrored_aniso, aniso_rows);
		CHECK(nextgeo_vsm_instance_scale(aniso_rows) == doctest::Approx(4.0f).epsilon(1e-4f));
		CHECK(nextgeo_vsm_page_projected_error(aniso_rows, lod_sphere, err_m, clip0, 0u, 1.0f, 1.0f) == doctest::Approx(err_m * 4.0f / clip0.texel_scale).epsilon(1e-4f));
	}

	// Local perspective faces: light origin recovery is exact for spot, all 6 omni faces and 5 area faces.
	const Transform3D light_xf(Basis::from_euler(Vector3(-0.7f, 0.5f, -0.3f)), Vector3(-3.2f, 4.7f, 2.1f));
	for (uint32_t face = 0; face < 6; face++) {
		const VSM::MapData omni = VSM::map_data_face(VSM::MAP_KIND_OMNI, face, light_xf, 20.0f, 0.0f);
		const Vector3 recovered = nextgeo_vsm_light_origin(omni);
		CHECK(recovered.distance_to(light_xf.origin) < 1e-4f);
	}
	const VSM::MapData spot = VSM::map_data_face(VSM::MAP_KIND_SPOT, 0, light_xf, 20.0f, 35.0f);
	CHECK(nextgeo_vsm_light_origin(spot).distance_to(light_xf.origin) < 1e-4f);

	// Perspective projected error at mip 0 matches P5's exact formula:
	// error * scale * 0.5 * VIRTUAL_SIZE * cot(spot_angle) / max(dist - radius, near_w).
	const Vector3 center_w = nextgeo_vsm_xform_point(rows, Vector3(lod_sphere[0], lod_sphere[1], lod_sphere[2]));
	const float dist_eff = MAX(float(center_w.distance_to(light_xf.origin)) - lod_sphere[3] * 2.0f, spot.near_w);
	const float p5_mip0 = err_m * 2.0f * 0.5f * float(VSM::VIRTUAL_SIZE) / (float(Math::tan(Math::deg_to_rad(35.0))) * dist_eff);
	const float vsm_mip0 = nextgeo_vsm_page_projected_error(rows, lod_sphere, err_m, spot, 0u, 1.0f, 1.0f);
	CHECK(vsm_mip0 == doctest::Approx(p5_mip0).epsilon(1e-4f));
	for (uint32_t mip = 1; mip < VSM::MIP_COUNT; mip++) {
		CHECK(nextgeo_vsm_page_projected_error(rows, lod_sphere, err_m, spot, mip, 1.0f, 1.0f) == doctest::Approx(vsm_mip0 / float(1u << mip)).epsilon(1e-4f));
	}
	// Bounding sphere enclosing the light clamps effective distance to near_w (finite, never negative).
	float unit_rows[3][4];
	fill_xform_rows(Transform3D(Basis(), Vector3(1.5f, 0.5f, -2.0f)), unit_rows);
	const float huge_sphere[4] = { 0.0f, 0.0f, 0.0f, 100.0f };
	const float enclosed_err = nextgeo_vsm_page_projected_error(unit_rows, huge_sphere, err_m, spot, 0u, 1.0f, 1.0f);
	CHECK(enclosed_err == doctest::Approx(err_m / (spot.texel_scale * spot.near_w)).epsilon(1e-4f));
}

TEST_CASE("[VSM][NextGeo] Per-page AABB overlap culling across directional wrap and local faces (#217)") {
	using namespace RendererRD;
	using namespace TestVSMNanite;

	// Directional clipmap with negative non-power-of-two toroidal origin.
	const Basis sun = Basis::from_euler(Vector3(Math::deg_to_rad(-90.0f), 0.0f, 0.0f));
	const Vector3 cam(1.3f, 2.0f, -0.7f);
	const Vector2 cam_light(sun.get_column(0).normalized().dot(cam), sun.get_column(1).normalized().dot(cam));
	const VSM::MapData clip = VSM::map_data_clipmap(sun, 0, VSM::clipmap_level_origin(cam_light, 0), 100.0f);

	const Vector3 box_center(1.25f, 0.5f, -0.75f);
	const Vector2i tex0 = VSM::clipmap_texel0(clip, box_center);
	const Vector2i page0 = VSM::clipmap_page(tex0, 0);
	Vector2 px_min;
	Vector2 px_max;
	float min_depth = 0.0f;
	bool straddles_near = false;
	CHECK(nextgeo_vsm_aabb_page_bounds(box_center - Vector3(0.01f, 0.1f, 0.01f), box_center + Vector3(0.01f, 0.1f, 0.01f), clip, 0u, page0, px_min, px_max, min_depth, straddles_near));
	CHECK_FALSE(straddles_near);
	CHECK(px_max.x >= 0.0f);
	CHECK(px_min.x <= float(VSM::PAGE_SIZE));
	CHECK(px_max.y >= 0.0f);
	CHECK(px_min.y <= float(VSM::PAGE_SIZE));
	CHECK(min_depth == doctest::Approx(VSM::row_dot(clip.rows[2], box_center + Vector3(0.0f, 0.1f, 0.0f))).epsilon(1e-4f));

	// A distant toroidal slot on the opposite side of the clipmap does not overlap this small box.
	const Vector2i far_slot((page0.x + 32) & 63, (page0.y + 32) & 63);
	CHECK_FALSE(nextgeo_vsm_aabb_page_bounds(box_center - Vector3(0.01f, 0.1f, 0.01f), box_center + Vector3(0.01f, 0.1f, 0.01f), clip, 0u, far_slot, px_min, px_max, min_depth, straddles_near));

	// Local spot face: box at axis center overlaps center page, rejects far corner, behind-light, and past-range.
	const Transform3D spot_xf(Basis::from_euler(Vector3(Math::deg_to_rad(-90.0f), 0.0f, 0.0f)), Vector3(0.0f, 6.0f, 0.0f));
	const VSM::MapData spot = VSM::map_data_face(VSM::MAP_KIND_SPOT, 0, spot_xf, 12.0f, 30.0f);
	const Vector2i root_slot(0, 0);
	CHECK(nextgeo_vsm_aabb_page_bounds(Vector3(-0.2f, 1.0f, -0.2f), Vector3(0.2f, 2.0f, 0.2f), spot, VSM::MIP_COUNT - 1, root_slot, px_min, px_max, min_depth, straddles_near));
	CHECK_FALSE(straddles_near);
	CHECK(min_depth == doctest::Approx(4.0f).epsilon(1e-4f)); // 6.0 - 2.0 = 4.0 m from spot.
	CHECK(px_min.x > 16.0f);
	CHECK(px_max.x < 48.0f);

	// Behind the light: rejected.
	CHECK_FALSE(nextgeo_vsm_aabb_page_bounds(Vector3(-0.5f, 7.0f, -0.5f), Vector3(0.5f, 8.0f, 0.5f), spot, VSM::MIP_COUNT - 1, root_slot, px_min, px_max, min_depth, straddles_near));
	// Past max_distance (12 m below y = 6 -> y < -6): rejected.
	CHECK_FALSE(nextgeo_vsm_aabb_page_bounds(Vector3(-0.5f, -9.0f, -0.5f), Vector3(0.5f, -7.0f, 0.5f), spot, VSM::MIP_COUNT - 1, root_slot, px_min, px_max, min_depth, straddles_near));
	// Outside the 30-degree cone: rejected.
	CHECK_FALSE(nextgeo_vsm_aabb_page_bounds(Vector3(8.0f, 1.0f, -0.5f), Vector3(9.0f, 2.0f, 0.5f), spot, VSM::MIP_COUNT - 1, root_slot, px_min, px_max, min_depth, straddles_near));
	// Straddling near plane: conservatively accepted with full page rect and straddles_near = true.
	CHECK(nextgeo_vsm_aabb_page_bounds(Vector3(-0.3f, 5.5f, -0.3f), Vector3(0.3f, 6.5f, 0.3f), spot, 0u, Vector2i(32, 32), px_min, px_max, min_depth, straddles_near));
	CHECK(straddles_near);
	CHECK(px_min == Vector2(0.0f, 0.0f));
	CHECK(px_max == Vector2(float(VSM::PAGE_SIZE), float(VSM::PAGE_SIZE)));

	// Local rotated AABB helper produces identical overlap decision.
	Transform3D box_xf(Basis::from_euler(Vector3(0.0f, Math::deg_to_rad(45.0f), 0.0f)), Vector3(0.0f, 1.5f, 0.0f));
	float box_rows[3][4];
	fill_xform_rows(box_xf, box_rows);
	CHECK(nextgeo_vsm_local_aabb_page_bounds(box_rows, Vector3(-0.2f, -0.5f, -0.2f), Vector3(0.2f, 0.5f, 0.2f), spot, VSM::MIP_COUNT - 1, root_slot, px_min, px_max, min_depth, straddles_near));
	CHECK_FALSE(straddles_near);
	CHECK(min_depth == doctest::Approx(4.0f).epsilon(1e-4f));
}

TEST_CASE("[VSM][NextGeo] A cluster's sphere bounds lie inside its box bounds and hold the whole sphere") {
	using namespace RendererRD;

	RandomPCG rng(0x5E3A);
	uint32_t outside_box = 0u;
	uint32_t surface_lost = 0u;
	uint32_t surface_nearer = 0u;
	uint32_t page_missed = 0u;
	uint32_t pages_hit = 0u;
	double sphere_width = 0.0;
	double box_width = 0.0;
	for (uint32_t i = 0u; i < 4000u; i++) {
		const Basis sun = Basis::from_euler(Vector3(rng.random(-1.5f, 1.5f), rng.random(-3.1f, 3.1f), rng.random(-3.1f, 3.1f)));
		const uint32_t level = rng.rand() % 8u;
		const uint32_t mip = rng.rand() % VSM::MIP_COUNT;
		const float level_scale = float(1u << level);
		const Vector3 center(rng.random(-40.0f, 40.0f), rng.random(-40.0f, 40.0f), rng.random(-40.0f, 40.0f));
		const Vector3 camera = center + Vector3(rng.random(-1.0f, 1.0f), rng.random(-1.0f, 1.0f), rng.random(-1.0f, 1.0f)) * level_scale;
		const Vector2 camera_light(sun.get_column(0).dot(camera), sun.get_column(1).dot(camera));
		const VSM::MapData md = VSM::map_data_clipmap(sun, level, VSM::clipmap_level_origin(camera_light, level), 100.0f);
		const float radius = std::ldexp(1.0f, int(rng.rand() % 8u) - 7) * level_scale;
		// The sphere's own page or a neighbor: some of the tests must reject.
		const uint32_t mask = (VSM::PAGES_PER_SIDE >> mip) - 1u;
		const Vector2i page = VSM::clipmap_page(VSM::clipmap_texel0(md, center), mip);
		const Vector2i slot(int32_t((uint32_t(page.x) + rng.rand() % 3u - 1u) & mask), int32_t((uint32_t(page.y) + rng.rand() % 3u - 1u) & mask));

		Vector2 s_min, s_max, b_min, b_max;
		float s_depth = 0.0f;
		float b_depth = 0.0f;
		bool s_near = true;
		bool b_near = true;
		const bool sphere_hit = nextgeo_vsm_sphere_page_bounds(center, radius, md, mip, slot, s_min, s_max, s_depth, s_near);
		const Vector3 extent(radius, radius, radius);
		nextgeo_vsm_aabb_page_bounds(center - extent, center + extent, md, mip, slot, b_min, b_max, b_depth, b_near);
		CHECK_FALSE(s_near);
		CHECK_FALSE(b_near);
		// One texel of level 0 for rounding, and the radius' 0.01%.
		const float radius_texels = radius * 1024.0f / level_scale;
		const float slack = (1.1f + radius_texels * 2.0e-4f) / float(1u << mip);
		outside_box += s_min.x < b_min.x - slack || s_min.y < b_min.y - slack || s_max.x > b_max.x + slack || s_max.y > b_max.y + slack || s_depth < b_depth - 2.0e-4f - radius * 2.0e-4f ? 1u : 0u;
		sphere_width += (s_max.x - s_min.x) * float(1u << mip) / radius_texels;
		box_width += (b_max.x - b_min.x) * float(1u << mip) / radius_texels;
		pages_hit += sphere_hit ? 1u : 0u;

		for (uint32_t s = 0u; s < 64u; s++) {
			const Vector3 direction = Vector3(rng.randfn(0.0, 1.0), rng.randfn(0.0, 1.0), rng.randfn(0.0, 1.0)).normalized();
			const Vector3 point = center + direction * radius;
			const float tx = VSM::row_dot(md.rows[0], point);
			const float ty = VSM::row_dot(md.rows[1], point);
			const float depth = VSM::row_dot(md.rows[2], point);
			Vector2 p_min, p_max;
			float point_depth = 0.0f;
			const bool point_hit = nextgeo_vsm_dir_projected_page_bounds(tx, tx, ty, ty, depth, md, mip, slot, p_min, p_max, point_depth);
			surface_lost += p_min.x < s_min.x || p_min.y < s_min.y || p_max.x > s_max.x || p_max.y > s_max.y ? 1u : 0u;
			surface_nearer += depth < s_depth - 2.0e-5f ? 1u : 0u;
			page_missed += point_hit && !sphere_hit ? 1u : 0u;
		}
	}
	CHECK_EQ(outside_box, 0u);
	CHECK_EQ(surface_lost, 0u);
	CHECK_EQ(surface_nearer, 0u);
	CHECK_EQ(page_missed, 0u);
	CHECK_GT(pages_hit, 1000u);
	CHECK_LT(pages_hit, 4000u);
	CHECK_LT(sphere_width, box_width);

	// A local face keeps the box test.
	const VSM::MapData spot = VSM::map_data_face(VSM::MAP_KIND_SPOT, 0u, Transform3D(Basis::from_euler(Vector3(Math::deg_to_rad(-90.0f), 0.0f, 0.0f)), Vector3(0.0f, 6.0f, 0.0f)), 12.0f, 30.0f);
	const Vector3 center(0.3f, 1.5f, -0.2f);
	const Vector3 extent(0.4f, 0.4f, 0.4f);
	Vector2 s_min, s_max, b_min, b_max;
	float s_depth = 0.0f;
	float b_depth = 0.0f;
	bool s_near = true;
	bool b_near = true;
	CHECK_EQ(nextgeo_vsm_sphere_page_bounds(center, 0.4f, spot, VSM::MIP_COUNT - 1u, Vector2i(), s_min, s_max, s_depth, s_near), nextgeo_vsm_aabb_page_bounds(center - extent, center + extent, spot, VSM::MIP_COUNT - 1u, Vector2i(), b_min, b_max, b_depth, b_near));
	CHECK(s_min == b_min);
	CHECK(s_max == b_max);
	CHECK_EQ(s_depth, b_depth);

	const String cluster_src = FileAccess::get_file_as_string("servers/rendering/renderer_rd/shaders/nextgeo/cluster_cull.glsl");
	REQUIRE_FALSE(cluster_src.is_empty());
	CHECK_EQ(cluster_src.count("if (!vsm_sphere_page_bounds(c_w, r_w, md, mip, slot, px_min, px_max, min_depth, straddles_near)) {"), 1);
}

TEST_CASE("[VSM][NextGeo] A cluster's sphere bounds hold its vertices kilometers from the world's origin") {
	using namespace RendererRD;

	RandomPCG rng(0x5E3B);
	for (float distance : { 2000.0f, 8000.0f, 16000.0f }) {
		CAPTURE(distance);
		uint32_t outside = 0u;
		uint32_t nearer = 0u;
		float rounding = 0.0f; // The most a vertex lies past the exact sphere, in texels of level 0.
		for (uint32_t i = 0u; i < 20000u; i++) {
			const Basis sun = Basis::from_euler(Vector3(rng.random(-1.5f, 1.5f), rng.random(-3.1f, 3.1f), rng.random(-3.1f, 3.1f)));
			const Vector3 center(rng.random(-1.0f, 1.0f) < 0.0f ? -distance : distance, rng.random(-100.0f, 100.0f), rng.random(-distance, distance));
			const Vector2 center_light(sun.get_column(0).dot(center), sun.get_column(1).dot(center));
			const VSM::MapData md = VSM::map_data_clipmap(sun, 0u, VSM::clipmap_level_origin(center_light, 0u), 100.0f);
			const float radius = std::ldexp(1.0f, int(rng.rand() % 6u) - 6);
			const Vector2i slot = VSM::clipmap_page(VSM::clipmap_texel0(md, center), 0u);
			Vector2 s_min, s_max;
			float s_depth = 0.0f;
			bool s_near = false;
			nextgeo_vsm_sphere_page_bounds(center, radius, md, 0u, slot, s_min, s_max, s_depth, s_near);
			// The vertices that touch the bounds: along the light's axes.
			const int axis = int(i % 3u);
			const Vector3 point = center + sun.get_column(axis) * ((i & 1u) != 0u ? radius : -radius);
			const float tx = VSM::row_dot(md.rows[0], point);
			const float ty = VSM::row_dot(md.rows[1], point);
			const float depth = VSM::row_dot(md.rows[2], point);
			Vector2 p_min, p_max;
			float point_depth = 0.0f;
			nextgeo_vsm_dir_projected_page_bounds(tx, tx, ty, ty, depth, md, 0u, slot, p_min, p_max, point_depth);
			outside += p_min.x < s_min.x || p_min.y < s_min.y || p_max.x > s_max.x || p_max.y > s_max.y ? 1u : 0u;
			nearer += depth < s_depth ? 1u : 0u;
			if (axis < 2) {
				rounding = MAX(rounding, Math::abs((axis == 0 ? tx : ty) - VSM::row_dot(md.rows[axis], center)) - radius * 1024.0f);
			}
		}
		CHECK_EQ(outside, 0u);
		CHECK_EQ(nearer, 0u);
		// One texel alone covers it only near the origin.
		CHECK_EQ(rounding > 1.0f, distance > 4000.0f);
	}
	const String cluster_src = FileAccess::get_file_as_string("servers/rendering/renderer_rd/shaders/nextgeo/cluster_cull.glsl");
	REQUIRE_FALSE(cluster_src.is_empty());
	CHECK_EQ(cluster_src.count("vec3 reach = vec3(dot(abs(md.row0.xyz), abs(center)), dot(abs(md.row1.xyz), abs(center)), dot(abs(md.row2.xyz), abs(center)));"), 1);
	CHECK_EQ(cluster_src.count(" + reach * 5.0e-7 + vec3(1.0, 1.0, 0.0);"), 1);
}

TEST_CASE("[VSM][NextGeo] Footprint mask-walk seed matches brute-force per-page AABB culling across directional wrap and local faces (#317)") {
	using namespace RendererRD;

	auto same_dirty_set = [](const LocalVector<uint32_t> &p_a, const LocalVector<uint32_t> &p_b) -> bool {
		if (p_a.size() != p_b.size()) {
			return false;
		}
		LocalVector<uint32_t> sa(p_a);
		LocalVector<uint32_t> sb(p_b);
		sa.sort();
		sb.sort();
		for (uint32_t i = 0u; i < sa.size(); i++) {
			if (sa[i] != sb[i]) {
				return false;
			}
		}
		return true;
	};

	constexpr uint32_t TABLE_MAPS = 10u;
	constexpr uint32_t POOL_PAGES = 4096u;
	const uint32_t grid_width = uint32_t(VSM::pool_page_grid(POOL_PAGES).x);
	VSM::MapData maps[TABLE_MAPS];
	const Basis sun = Basis::from_euler(Vector3(Math::deg_to_rad(-60.0f), Math::deg_to_rad(22.0f), 0.0f));
	maps[0] = VSM::map_data_clipmap(sun, 0u, Vector2i(-31, 63), 120.0f);
	maps[1] = VSM::map_data_clipmap(sun, 1u, Vector2i(-17, -33), 120.0f);
	maps[2] = VSM::map_data_clipmap(sun, 3u, Vector2i(5, -9), 120.0f);
	const Transform3D spot_xf(Basis::from_euler(Vector3(Math::deg_to_rad(-70.0f), Math::deg_to_rad(18.0f), 0.0f)), Vector3(0.8f, 6.2f, -1.1f));
	maps[3] = VSM::map_data_face(VSM::MAP_KIND_SPOT, 0u, spot_xf, 16.0f, 36.0f);
	const Transform3D omni_xf(Basis(), Vector3(-1.5f, 3.0f, 1.0f));
	for (uint32_t f = 0u; f < 6u; f++) {
		maps[4 + f] = VSM::map_data_face(VSM::MAP_KIND_OMNI, f, omni_xf, 14.0f, 0.0f);
	}

	RandomPCG rng(0x317A11C0ull);
	LocalVector<VSM::DirtyPageRecord> dirty;
	uint32_t counts[TABLE_MAPS] = {};
	uint32_t offsets[TABLE_MAPS] = {};
	uint32_t compact_maps[TABLE_MAPS] = {};
	uint32_t next_phys = 0u;
	LocalVector<uint8_t> used;
	used.resize(TABLE_MAPS * VSM::ENTRIES_PER_MAP);
	memset(used.ptr(), 0, used.size());

	LocalVector<VSM::DirtyPageRecord> per_map_dirty[TABLE_MAPS];
	for (uint32_t m = 0u; m < TABLE_MAPS; m++) {
		const uint32_t target = 80u;
		uint32_t added = 0u;
		for (uint32_t attempt = 0u; attempt < target * 4u && added < target && next_phys < POOL_PAGES; attempt++) {
			const uint32_t mip = rng.rand(VSM::MIP_COUNT);
			const uint32_t side = VSM::PAGES_PER_SIDE >> mip;
			const uint32_t sx = rng.rand(side);
			const uint32_t sy = rng.rand(side);
			const uint32_t idx = VSM::entry_index(m, mip, sx, sy);
			if (used[idx] != 0u) {
				continue;
			}
			used[idx] = 1u;
			const uint32_t p = next_phys++;
			const uint32_t dflags = (rng.rand(3u) == 0u) ? VSM::ENTRY_DIRTY_DYNAMIC : VSM::ENTRY_DIRTY_STATIC;
			per_map_dirty[m].push_back({ m, mip | (sx << 8u) | (sy << 16u), VSM::entry_pack(p % grid_width, p / grid_width, 0u), dflags });
			added++;
		}
		counts[m] = added;
	}

	uint32_t dir_pages = 0u;
	uint32_t local_pages = 0u;
	uint32_t dir_maps = 0u;
	uint32_t local_maps = 0u;
	VSM::build_compact_dirty_maps(maps, TABLE_MAPS, counts, offsets, compact_maps, dir_pages, local_pages, dir_maps, local_maps);
	dirty.resize(dir_pages + local_pages);
	for (uint32_t m = 0u; m < TABLE_MAPS; m++) {
		for (uint32_t i = 0u; i < per_map_dirty[m].size(); i++) {
			dirty[offsets[m] + i] = per_map_dirty[m][i];
		}
	}

	LocalVector<uint32_t> page_table;
	page_table.resize(TABLE_MAPS * VSM::ENTRIES_PER_MAP);
	memset(page_table.ptr(), 0, page_table.size() * sizeof(uint32_t));
	LocalVector<uint32_t> dirty_mask;
	dirty_mask.resize(TABLE_MAPS * VSM::DIRTY_MASK_WORDS_PER_MAP);
	LocalVector<uint32_t> dirty_index;
	dirty_index.resize(POOL_PAGES);
	memset(dirty_index.ptr(), 0xFF, dirty_index.size() * sizeof(uint32_t));
	VSM::build_dirty_mask_and_index(dirty.ptr(), dirty.size(), TABLE_MAPS, POOL_PAGES, grid_width, page_table.ptr(), dirty_mask.ptr(), dirty_index.ptr());

	LocalVector<uint32_t> brute_hits;
	LocalVector<uint32_t> forced_hits;
	LocalVector<uint32_t> adaptive_hits;
	uint64_t total_hits = 0u;

	for (uint32_t m = 0u; m < TABLE_MAPS; m++) {
		const Vector3 anchor = (m < 3u) ? Vector3(0.0f, 0.0f, 0.0f) : ((m == 3u) ? spot_xf.origin : omni_xf.origin);
		const float span = (m < 3u) ? 10.0f : 9.0f;
		for (uint32_t i = 0u; i < 40u; i++) {
			Vector3 bmin;
			Vector3 bmax;
			if (i < 5u) {
				// Straddle light origin / exact clipmap page boundary.
				bmin = anchor + Vector3(rng.random(-0.6f, 0.2f), rng.random(-0.6f, 0.2f), rng.random(-0.6f, 0.2f));
				bmax = bmin + Vector3(rng.random(0.6f, 2.0f), rng.random(0.6f, 2.0f), rng.random(0.6f, 2.0f));
			} else if (i < 10u) {
				// Huge box wrapping around the full toroidal clipmap or multiple faces.
				bmin = anchor + Vector3(rng.random(-10.0f, 2.0f), rng.random(-10.0f, 2.0f), rng.random(-10.0f, 2.0f));
				bmax = bmin + Vector3(rng.random(4.0f, 16.0f), rng.random(4.0f, 16.0f), rng.random(4.0f, 16.0f));
			} else {
				bmin = anchor + Vector3(rng.random(-span, span), rng.random(-span, span), rng.random(-span, span));
				bmax = bmin + Vector3(rng.random(0.02f, 3.0f), rng.random(0.02f, 3.0f), rng.random(0.02f, 3.0f));
			}
			const uint32_t req_dirty = (i % 3u == 0u) ? (VSM::ENTRY_DIRTY_STATIC | VSM::ENTRY_DIRTY_DYNAMIC) : ((i & 1u) ? VSM::ENTRY_DIRTY_DYNAMIC : VSM::ENTRY_DIRTY_STATIC);
			const uint32_t d_begin = offsets[m];
			const uint32_t d_end = offsets[m] + counts[m];

			// Brute-force reference over every dirty page in map m.
			brute_hits.clear();
			for (uint32_t d = d_begin; d < d_end; d++) {
				const VSM::DirtyPageRecord &rec = dirty[d];
				if ((rec.flags & req_dirty) == 0u) {
					continue;
				}
				const uint32_t mip = rec.packed_page & 0xFFu;
				const Vector2i slot(int32_t((rec.packed_page >> 8u) & 0xFFu), int32_t((rec.packed_page >> 16u) & 0xFFu));
				Vector2 pmin;
				Vector2 pmax;
				float md_out = 0.0f;
				bool sn = false;
				if (nextgeo_vsm_aabb_page_bounds(bmin, bmax, maps[m], mip, slot, pmin, pmax, md_out, sn)) {
					brute_hits.push_back(d);
				}
			}

			nextgeo_vsm_seed_aabb_masked(bmin, bmax, m, maps[m], d_begin, d_end, req_dirty, dirty.ptr(), page_table.ptr(), dirty_mask.ptr(), dirty_index.ptr(), POOL_PAGES, grid_width, forced_hits, true);
			nextgeo_vsm_seed_aabb_masked(bmin, bmax, m, maps[m], d_begin, d_end, req_dirty, dirty.ptr(), page_table.ptr(), dirty_mask.ptr(), dirty_index.ptr(), POOL_PAGES, grid_width, adaptive_hits, false);

			REQUIRE(same_dirty_set(brute_hits, forced_hits));
			REQUIRE(same_dirty_set(brute_hits, adaptive_hits));
			total_hits += brute_hits.size();
		}
	}
	CHECK(total_hits > 500u);
}

TEST_CASE("[VSM][NextGeo] Per-page 1-level 8x8 max-depth Hi-Z build and conservative occlusion (#217)") {
	using namespace RendererRD;
	using namespace TestVSMNanite;

	LocalVector<uint32_t> static_page;
	static_page.resize(VSM::PAGE_SIZE * VSM::PAGE_SIZE);
	const uint32_t d_wall = VSM::depth_pack(5.0f);
	const uint32_t d_near = VSM::depth_pack(3.0f);
	for (uint32_t i = 0; i < static_page.size(); i++) {
		static_page[i] = d_wall;
	}
	// Make cell (1, 1) mixed (3 m and 5 m -> max depth is still 5 m = min packed uint32).
	static_page[8 * VSM::PAGE_SIZE + 8] = d_near;
	// Make cell (6, 6) contain one empty texel (0u -> cell must become 0u and never occlude).
	static_page[50 * VSM::PAGE_SIZE + 50] = 0u;

	uint32_t hiz[NEXTGEO_VSM_HIZ_PAGE_SIZE * NEXTGEO_VSM_HIZ_PAGE_SIZE] = {};
	nextgeo_vsm_hiz_build_page(static_page.ptr(), hiz);
	CHECK_EQ(hiz[0], d_wall);
	CHECK_EQ(hiz[1 * 8 + 1], d_wall); // Farthest depth wins over nearer 3 m texel.
	CHECK_EQ(hiz[6 * 8 + 6], 0u); // Empty texel disables occlusion for that 8x8 block.

	// Cached page with dynamic-only dirty bit and matching owner:
	// Behind wall (6 m > 5 m) in solid cells -> occluded.
	CHECK(nextgeo_vsm_hiz_occluded(hiz, VSM::ENTRY_DIRTY_DYNAMIC, true, Vector2(2.0f, 2.0f), Vector2(20.0f, 20.0f), 6.0f, false));
	// In front of wall (4 m < 5 m) -> visible.
	CHECK_FALSE(nextgeo_vsm_hiz_occluded(hiz, VSM::ENTRY_DIRTY_DYNAMIC, true, Vector2(2.0f, 2.0f), Vector2(20.0f, 20.0f), 4.0f, false));
	// Exact equal depth (5 m) -> conservative visible (strict <).
	CHECK_FALSE(nextgeo_vsm_hiz_occluded(hiz, VSM::ENTRY_DIRTY_DYNAMIC, true, Vector2(2.0f, 2.0f), Vector2(20.0f, 20.0f), 5.0f, false));
	// Bounds overlapping the partial-empty cell (6, 6) -> visible even at 10 m.
	CHECK_FALSE(nextgeo_vsm_hiz_occluded(hiz, VSM::ENTRY_DIRTY_DYNAMIC, true, Vector2(40.0f, 40.0f), Vector2(56.0f, 56.0f), 10.0f, false));

	// Uncached, scrolled, static-dirty, unowned, or near-straddling pages ALWAYS skip Hi-Z.
	CHECK_FALSE(nextgeo_vsm_hiz_occluded(hiz, VSM::ENTRY_UNCACHED | VSM::ENTRY_DIRTY_DYNAMIC, true, Vector2(2.0f, 2.0f), Vector2(20.0f, 20.0f), 10.0f, false));
	CHECK_FALSE(nextgeo_vsm_hiz_occluded(hiz, VSM::ENTRY_SCROLLED | VSM::ENTRY_DIRTY_DYNAMIC, true, Vector2(2.0f, 2.0f), Vector2(20.0f, 20.0f), 10.0f, false));
	CHECK_FALSE(nextgeo_vsm_hiz_occluded(hiz, VSM::ENTRY_DIRTY_STATIC | VSM::ENTRY_DIRTY_DYNAMIC, true, Vector2(2.0f, 2.0f), Vector2(20.0f, 20.0f), 10.0f, false));
	CHECK_FALSE(nextgeo_vsm_hiz_occluded(hiz, VSM::ENTRY_DIRTY_DYNAMIC, false, Vector2(2.0f, 2.0f), Vector2(20.0f, 20.0f), 10.0f, false));
	CHECK_FALSE(nextgeo_vsm_hiz_occluded(hiz, VSM::ENTRY_DIRTY_DYNAMIC, true, Vector2(2.0f, 2.0f), Vector2(20.0f, 20.0f), 10.0f, true));
}

TEST_CASE("[VSM][NextGeo] SW/HW triangle-size routing and perspective-correct SW depth raster (#217)") {
	using namespace RendererRD;
	using namespace TestVSMNanite;

	const Basis sun = Basis::from_euler(Vector3(Math::deg_to_rad(-90.0f), 0.0f, 0.0f));
	const VSM::MapData clip0 = VSM::map_data_clipmap(sun, 0, Vector2i(-32, -32), 100.0f);
	const Transform3D spot_xf(Basis::from_euler(Vector3(Math::deg_to_rad(-90.0f), 0.0f, 0.0f)), Vector3(0.0f, 6.0f, 0.0f));
	const VSM::MapData spot = VSM::map_data_face(VSM::MAP_KIND_SPOT, 0, spot_xf, 16.0f, 35.0f);

	float id_rows[3][4];
	fill_xform_rows(Transform3D(), id_rows);
	const float bounds_spot[4] = { 0.0f, 2.0f, 0.0f, 0.25f }; // w_center = 4 m, w_min = 3.75 m.

	// Directional: level 0 texel = 2^-10 (~0.976 mm). Edge 0.004 m -> ~4.1 texels (< 8 -> SW); 0.02 m -> ~20.5 texels (HW at mip 0, SW at mip 2).
	CHECK(nextgeo_vsm_sw_route(id_rows, 1.0f, bounds_spot, 0.004f, clip0, 0u, 8.0f));
	CHECK_FALSE(nextgeo_vsm_sw_route(id_rows, 1.0f, bounds_spot, 0.02f, clip0, 0u, 8.0f));
	CHECK(nextgeo_vsm_sw_route(id_rows, 1.0f, bounds_spot, 0.02f, clip0, 2u, 8.0f));
	CHECK_FALSE(nextgeo_vsm_sw_route(id_rows, 1.0f, bounds_spot, 0.004f, clip0, 0u, 0.0f)); // Threshold 0 forces HW.

	// Local perspective: small edge at w_min = 3.75 m routes SW; sphere touching near plane forces HW.
	CHECK(nextgeo_vsm_sw_route(id_rows, 1.0f, bounds_spot, 0.005f, spot, 0u, 8.0f));
	CHECK_FALSE(nextgeo_vsm_sw_route(id_rows, 1.0f, bounds_spot, 0.1f, spot, 0u, 8.0f));
	const float near_bounds[4] = { 0.0f, 5.9f, 0.0f, 0.25f }; // w_min < near_w -> must stay HW.
	CHECK_FALSE(nextgeo_vsm_sw_route(id_rows, 1.0f, near_bounds, 0.001f, spot, 0u, 64.0f));

	// Directional SW raster: tilted plane z = a*x + b*z + c matches analytic depth at every covered pixel.
	const Vector3 dv0(-0.02f, 1.0f, -0.02f);
	const Vector3 dv1(0.03f, 2.5f, -0.01f);
	const Vector3 dv2(-0.01f, 0.4f, 0.03f);
	const Vector2i dslot = VSM::clipmap_page(VSM::clipmap_texel0(clip0, Vector3(0.0f, 1.0f, 0.0f)), 0);
	const Vector4 dp0 = nextgeo_vsm_sw_project_vertex(clip0, 0u, dslot, dv0);
	const Vector4 dp1 = nextgeo_vsm_sw_project_vertex(clip0, 0u, dslot, dv1);
	const Vector4 dp2 = nextgeo_vsm_sw_project_vertex(clip0, 0u, dslot, dv2);
	const float dpx[3][2] = { { float(dp0.x), float(dp0.y) }, { float(dp1.x), float(dp1.y) }, { float(dp2.x), float(dp2.y) } };
	const float dz[3] = { float(dp0.z), float(dp1.z), float(dp2.z) };
	const NextGeoSwTriangle dtri = nextgeo_sw_setup_triangle(dpx, dz, int32_t(VSM::PAGE_SIZE), int32_t(VSM::PAGE_SIZE), NEXTGEO_SW_KEEP_BOTH);
	REQUIRE(dtri.valid);
	const Vector3 d_normal = (dv1 - dv0).cross(dv2 - dv0);
	uint32_t dir_samples = 0;
	float dir_max_err = 0.0f;
	for (int32_t y = dtri.min_y; y <= dtri.max_y; y++) {
		for (int32_t x = dtri.min_x; x <= dtri.max_x; x++) {
			float interp = 0.0f;
			if (!nextgeo_sw_sample(dtri, x, y, interp)) {
				continue;
			}
			float depth = 0.0f;
			REQUIRE(nextgeo_vsm_sw_recover_depth(clip0, interp, depth));
			// Analytic plane intersection along straight-down sun (-Y): tx = x_w / texel, ty = -z_w / texel.
			const Vector2 bary_p(float(x) + 0.5f, float(y) + 0.5f);
			const float denom = (dp1.x - dp0.x) * (dp2.y - dp0.y) - (dp1.y - dp0.y) * (dp2.x - dp0.x);
			const float l1 = ((bary_p.x - dp0.x) * (dp2.y - dp0.y) - (bary_p.y - dp0.y) * (dp2.x - dp0.x)) / denom;
			const float l2 = ((dp1.x - dp0.x) * (bary_p.y - dp0.y) - (dp1.y - dp0.y) * (bary_p.x - dp0.x)) / denom;
			const float l0 = 1.0f - l1 - l2;
			const Vector3 world_p = dv0 * l0 + dv1 * l1 + dv2 * l2;
			CHECK(Math::abs((world_p - dv0).dot(d_normal)) < 1e-4f);
			const float analytic_depth = VSM::row_dot(clip0.rows[2], world_p);
			dir_max_err = MAX(dir_max_err, Math::abs(depth - analytic_depth));
			dir_samples++;
		}
	}
	CHECK(dir_samples > 20u);
	CHECK(dir_max_err < 1e-3f);

	// Local perspective SW raster: steeply tilted triangle (w from 2 m to 8 m!) verifies exact 1/w interpolation.
	const Vector3 pv0(-0.8f, 4.0f, -0.6f); // w = 2.0 m
	const Vector3 pv1(3.2f, -2.0f, -2.4f); // w = 8.0 m
	const Vector3 pv2(-0.8f, 4.0f, 0.8f); // w = 2.0 m
	const Vector4 pp0 = nextgeo_vsm_sw_project_vertex(spot, VSM::MIP_COUNT - 1, Vector2i(0, 0), pv0);
	const Vector4 pp1 = nextgeo_vsm_sw_project_vertex(spot, VSM::MIP_COUNT - 1, Vector2i(0, 0), pv1);
	const Vector4 pp2 = nextgeo_vsm_sw_project_vertex(spot, VSM::MIP_COUNT - 1, Vector2i(0, 0), pv2);
	REQUIRE(pp0.w == 1.0f);
	REQUIRE(pp1.w == 1.0f);
	REQUIRE(pp2.w == 1.0f);
	const float ppx[3][2] = { { float(pp0.x), float(pp0.y) }, { float(pp1.x), float(pp1.y) }, { float(pp2.x), float(pp2.y) } };
	const float pz[3] = { float(pp0.z), float(pp1.z), float(pp2.z) };
	const NextGeoSwTriangle ptri = nextgeo_sw_setup_triangle(ppx, pz, int32_t(VSM::PAGE_SIZE), int32_t(VSM::PAGE_SIZE), NEXTGEO_SW_KEEP_BOTH);
	REQUIRE(ptri.valid);
	const Vector3 p_normal = (pv1 - pv0).cross(pv2 - pv0).normalized();
	const float plane_d = p_normal.dot(pv0);
	const float tan_spot = float(Math::tan(Math::deg_to_rad(35.0)));
	uint32_t persp_samples = 0;
	float persp_max_err = 0.0f;
	for (int32_t y = ptri.min_y; y <= ptri.max_y; y++) {
		for (int32_t x = ptri.min_x; x <= ptri.max_x; x++) {
			float interp_inv_w = 0.0f;
			if (!nextgeo_sw_sample(ptri, x, y, interp_inv_w)) {
				continue;
			}
			float depth_w = 0.0f;
			REQUIRE(nextgeo_vsm_sw_recover_depth(spot, interp_inv_w, depth_w));
			// Cast ray from spot origin through pixel center (x + 0.5, y + 0.5) on root mip (mip 6, slot 0,0).
			const float ndc_x = ((float(x) + 0.5f) / float(VSM::PAGE_SIZE)) * 2.0f - 1.0f;
			const float ndc_y = ((float(y) + 0.5f) / float(VSM::PAGE_SIZE)) * 2.0f - 1.0f;
			// For spot looking straight down (-Y): row0 = cot * (+X), row1 = cot * (-Z), row3 = -Y + 6.
			const Vector3 ray_dir = spot_xf.basis.get_column(0) * (ndc_x * tan_spot) + spot_xf.basis.get_column(1) * (ndc_y * tan_spot) - spot_xf.basis.get_column(2);
			const float t_hit = (plane_d - p_normal.dot(spot_xf.origin)) / p_normal.dot(ray_dir);
			// Since ray_dir has unit projection along -spot.basis.z, t_hit IS exact linear depth w!
			persp_max_err = MAX(persp_max_err, Math::abs(depth_w - t_hit));
			persp_samples++;
		}
	}
	CHECK(persp_samples > 30u);
	CHECK(persp_max_err < 0.02f); // Sub-pixel vertex snap over 6 m depth span gives ~0.005 m error (vs > 0.5 m for affine w).
}

TEST_CASE("[VSM][NextGeo] Static/dynamic layer routing hook defaults to static until #212 (#217)") {
	using namespace RendererRD;
	using namespace TestVSMNanite;

	const uint32_t valid = VMS::RECORD_VALID | VMS::RECORD_VISIBLE;
	float cur[3][4];
	float prev[3][4];
	fill_xform_rows(Transform3D(Basis(), Vector3(1.0f, 2.0f, 3.0f)), cur);
	fill_xform_rows(Transform3D(Basis(), Vector3(1.0f, 2.0f, 3.0f)), prev);
	CHECK_FALSE(nextgeo_vsm_transform_moved(cur, prev));
	cur[0][3] = 1.25f;
	CHECK(nextgeo_vsm_transform_moved(cur, prev));

	// Default (hook unset): every instance routes to static layer 0.
	CHECK_EQ(nextgeo_vsm_instance_layer(valid, false, 0u, false), 0u);
	CHECK_EQ(nextgeo_vsm_instance_layer(valid, true, 0u, false), 0u);
	CHECK_EQ(nextgeo_vsm_instance_layer(valid | VMS::RECORD_RT_SKINNED, false, 0u, false), 0u);
	CHECK_EQ(nextgeo_vsm_instance_layer(valid, false, 0u, true), 0u);

	// Hook enabled (#212): stationary opaque stays static (0); moved-this-frame/skinned/WPO routes dynamic (1).
	const uint32_t hook = NEXTGEO_VSM_CULL_FLAG_DYNAMIC_HOOK;
	CHECK_EQ(nextgeo_vsm_instance_layer(valid, false, hook, false), 0u);
	CHECK_EQ(nextgeo_vsm_instance_layer(valid | VMS::RECORD_MOVED, false, hook, false), 0u); // Sticky flag alone does not keep a stopped instance dynamic.
	CHECK_EQ(nextgeo_vsm_instance_layer(valid, true, hook, false), 1u);
	CHECK_EQ(nextgeo_vsm_instance_layer(valid | VMS::RECORD_RT_SKINNED, false, hook, false), 1u);
	CHECK_EQ(nextgeo_vsm_instance_layer(valid, false, hook, true), 1u);
}

// GodotNext: vsm_caching (#212, plan §21.3 contract S5). CPU models of the VSM cache: the AUTO rule and the
// cache modes, the deferred budget's coverage buckets, the invalidation pass (boxes and maps), the deferred
// invalidation budget in the allocation model, sun turns, light properties, the NextGeo record bits and the
// API. godotnext/testbed/tests/vsm/caching.gd checks the GPU passes against the same models.

namespace TestVSMCaching {

// One map's table with every entry allocated (page (0, 0): no page records are read).
LocalVector<uint32_t> allocated_table(uint32_t p_maps) {
	LocalVector<uint32_t> table;
	table.resize(p_maps * VSM::ENTRIES_PER_MAP);
	for (uint32_t i = 0; i < table.size(); i++) {
		table[i] = VSM::entry_pack(0, 0, VSM::ENTRY_ALLOCATED);
	}
	return table;
}

VSM::InvalidationBox make_box(const AABB &p_aabb, uint32_t p_flags, uint32_t p_layer_mask = 0xFFFFFFFFu) {
	VSM::InvalidationBox box;
	const Vector3 lo = p_aabb.position;
	const Vector3 hi = p_aabb.position + p_aabb.size;
	box.min_pos[0] = float(lo.x);
	box.min_pos[1] = float(lo.y);
	box.min_pos[2] = float(lo.z);
	box.max_pos[0] = float(hi.x);
	box.max_pos[1] = float(hi.y);
	box.max_pos[2] = float(hi.z);
	box.layer_mask = p_layer_mask;
	box.dirty_flags = p_flags;
	return box;
}

uint32_t count_flag(const LocalVector<uint32_t> &p_table, uint32_t p_map, uint32_t p_flag) {
	uint32_t count = 0;
	for (uint32_t i = p_map * VSM::ENTRIES_PER_MAP; i < (p_map + 1) * VSM::ENTRIES_PER_MAP; i++) {
		count += (p_table[i] & p_flag) ? 1 : 0;
	}
	return count;
}

// The emit pass on the CPU: a page the budget deferred keeps ENTRY_DIRTY_STATIC for a later frame.
void emit_requests(LocalVector<uint32_t> &r_table, const LocalVector<VSM::PageRecord> &p_pages, uint32_t p_width, const LocalVector<uint32_t> &p_requests) {
	for (uint32_t index : p_requests) {
		const uint32_t entry = r_table[index];
		bool deferred = false;
		if (entry & VSM::ENTRY_ALLOCATED) {
			const uint32_t p = VSM::entry_page_y(entry) * p_width + VSM::entry_page_x(entry);
			deferred = p < p_pages.size() && p_pages[p].bucket == VSM::DEFER_SKIPPED;
		}
		// A deferred error refresh has already lost its dirty flag.
		r_table[index] = VSM::entry_after_emit(entry) | (deferred ? entry & VSM::ENTRY_DIRTY_STATIC : 0u);
	}
}

} // namespace TestVSMCaching

TEST_CASE("[VSM] Cache classification: the four modes, the 8-frame motion cooldown and every AUTO reason (#212)") {
	using namespace TestVSMCaching;
	VSM::CacheClassificationInput input;
	input.frame = 100;
	CHECK(VSM::classify_shadow_cache_dynamic(input) == 0u); // AUTO, never moved, nothing dynamic.

	// Moved at frame 100: dynamic for frames 100 to 107, static again from frame 108.
	input.last_moved_frame = 100;
	for (uint64_t frame = 100; frame < 100 + VSM::CACHE_MOTION_COOLDOWN_FRAMES; frame++) {
		input.frame = frame;
		CHECK(VSM::classify_shadow_cache_dynamic(input) == uint32_t(VSM::CACHE_DYNAMIC_MOVED));
	}
	input.frame = 100 + VSM::CACHE_MOTION_COOLDOWN_FRAMES;
	CHECK(VSM::classify_shadow_cache_dynamic(input) == 0u);
	input.frame = 99; // A frame counter behind the move (a reset) is not a move.
	CHECK(VSM::classify_shadow_cache_dynamic(input) == 0u);
	input.last_moved_frame = VSM::CACHE_NEVER_MOVED;
	input.frame = 100;

	// Every other AUTO reason sets its own bit.
	struct Case {
		bool skeleton = false;
		bool mesh_instance = false;
		bool particles = false;
		bool multimesh = false;
		uint32_t shader = 0;
		uint32_t expected = 0;
	};
	Case cases[9];
	cases[0].skeleton = true;
	cases[0].expected = VSM::CACHE_DYNAMIC_SKELETON;
	cases[1].mesh_instance = true; // Blend shapes.
	cases[1].expected = VSM::CACHE_DYNAMIC_MESH_INSTANCE;
	cases[2].particles = true;
	cases[2].expected = VSM::CACHE_DYNAMIC_PARTICLES;
	cases[3].multimesh = true;
	cases[3].expected = VSM::CACHE_DYNAMIC_MULTIMESH;
	cases[4].shader = cases[4].expected = VSM::CACHE_DYNAMIC_VERTEX;
	cases[5].shader = cases[5].expected = VSM::CACHE_DYNAMIC_VERTEX_TIME;
	cases[6].shader = cases[6].expected = VSM::CACHE_DYNAMIC_DEPTH;
	cases[7].shader = cases[7].expected = VSM::CACHE_DYNAMIC_MAIN_CAMERA;
	cases[8].shader = cases[8].expected = VSM::CACHE_DYNAMIC_ANIMATED;
	for (const Case &c : cases) {
		VSM::CacheClassificationInput in;
		in.frame = 100;
		in.has_skeleton = c.skeleton;
		in.has_mesh_instance = c.mesh_instance;
		in.is_particles = c.particles;
		in.is_dynamic_multimesh = c.multimesh;
		in.shader_dynamic_flags = c.shader;
		CHECK(VSM::classify_shadow_cache_dynamic(in) == c.expected);
		// RIGID and STATIC stay static whatever the instance does; ALWAYS is always dynamic.
		in.last_moved_frame = 100;
		in.mode = RSE::SHADOW_CACHE_INVALIDATION_RIGID;
		CHECK(VSM::classify_shadow_cache_dynamic(in) == 0u);
		in.mode = RSE::SHADOW_CACHE_INVALIDATION_STATIC;
		CHECK(VSM::classify_shadow_cache_dynamic(in) == 0u);
		in.mode = RSE::SHADOW_CACHE_INVALIDATION_ALWAYS;
		CHECK(VSM::classify_shadow_cache_dynamic(in) == uint32_t(VSM::CACHE_DYNAMIC_MODE_ALWAYS));
	}
	// Shader flags only carry shader reasons: a motion or mode bit in them is ignored.
	VSM::CacheClassificationInput masked;
	masked.shader_dynamic_flags = VSM::CACHE_DYNAMIC_MOVED | VSM::CACHE_DYNAMIC_SKELETON | VSM::CACHE_DYNAMIC_MODE_ALWAYS;
	CHECK(VSM::classify_shadow_cache_dynamic(masked) == 0u);
	// ALWAYS with nothing dynamic.
	VSM::CacheClassificationInput always;
	always.mode = RSE::SHADOW_CACHE_INVALIDATION_ALWAYS;
	CHECK(VSM::classify_shadow_cache_dynamic(always) == uint32_t(VSM::CACHE_DYNAMIC_MODE_ALWAYS));
}

TEST_CASE("[VSM] Deferred budget coverage buckets: exact below 16 pixels, two per power of two, monotonic and capped (#212)") {
	using namespace TestVSMCaching;
	for (uint32_t pixels = 0; pixels < 16; pixels++) {
		CHECK(VSM::coverage_bucket(pixels) == pixels);
	}
	CHECK(VSM::coverage_bucket(16) == 16u);
	CHECK(VSM::coverage_bucket(23) == 16u);
	CHECK(VSM::coverage_bucket(24) == 17u);
	CHECK(VSM::coverage_bucket(31) == 17u);
	CHECK(VSM::coverage_bucket(32) == 18u);
	CHECK(VSM::coverage_bucket(48) == 19u);
	CHECK(VSM::coverage_bucket(1u << 27) == 62u);
	CHECK(VSM::coverage_bucket(3u << 26) == VSM::DEFER_BUCKET_COUNT - 1);
	CHECK(VSM::coverage_bucket(UINT32_MAX) == VSM::DEFER_BUCKET_COUNT - 1);
	uint32_t previous = 0;
	for (uint32_t pixels = 1; pixels < (1u << 20); pixels++) {
		const uint32_t bucket = VSM::coverage_bucket(pixels);
		CHECK_MESSAGE(bucket >= previous, "pixels ", pixels);
		CHECK(bucket < VSM::DEFER_BUCKET_COUNT);
		previous = bucket;
	}
	for (uint32_t shift = 20; shift < 32; shift++) {
		const uint32_t bucket = VSM::coverage_bucket(1u << shift);
		CHECK(bucket >= previous);
		CHECK(bucket < VSM::DEFER_BUCKET_COUNT);
		previous = bucket;
	}
}

TEST_CASE("[VSM] Box invalidation: clipmap window and mip edges, negative origins, the layer mask, local frustums and the near plane (#212)") {
	using namespace TestVSMCaching;
	// Map 0: clipmap level 2 (256 texels per meter, a mip 0 page is 0.25 m) at origin (-3, 5), so its window
	// covers X [-0.75, 15.25) and Y [1.25, 17.25). Map 1: a spot face at the origin looking down -Z, range 20.
	VSM::MapData maps[2];
	maps[0] = VSM::map_data_clipmap(Basis(), 2, Vector2i(-3, 5), 200.0f);
	maps[1] = VSM::map_data_face(VSM::MAP_KIND_SPOT, 0, Transform3D(), 20.0f, 45.0f);
	const uint32_t all_layers[2] = { 0xFFFFFFFFu, 0xFFFFFFFFu };

	// A box inside one mip 0 page: one page per mip, except mip 6. A mip's window is aligned to its own pages
	// (#219): at mip 6 the level's single page holds the window [-64, 0) of mip 0 pages, which misses X > 0
	// (the next level covers it).
	{
		LocalVector<uint32_t> table = allocated_table(2);
		const VSM::InvalidationCounts counts = VSM::invalidate_box_model(table.ptr(), 2, maps, all_layers, nullptr, 0, 0, make_box(AABB(Vector3(0.1f, 2.1f, -1.0f), Vector3(0.1f, 0.1f, 2.0f)), VSM::ENTRY_DIRTY_STATIC));
		CHECK(counts.static_pages == VSM::MIP_COUNT - 1);
		CHECK(counts.dynamic_pages == 0u);
		CHECK(count_flag(table, 0, VSM::ENTRY_DIRTY_STATIC) == VSM::MIP_COUNT - 1);
		CHECK(count_flag(table, 0, VSM::ENTRY_DIRTY_DYNAMIC) == 0u);
		// Texels x [25, 51] and y [537, 563].
		for (uint32_t mip = 0; mip < VSM::MIP_COUNT; mip++) {
			const uint32_t mask = (VSM::PAGES_PER_SIDE >> mip) - 1;
			const bool in_window = mip + 1 < VSM::MIP_COUNT;
			CHECK(((table[VSM::entry_index(0, mip, (25u >> (6 + mip)) & mask, (537u >> (6 + mip)) & mask)] & VSM::ENTRY_DIRTY_STATIC) != 0) == in_window);
		}
		// The spot face does not see it: Y 2.1 is above its 90 degree frustum at w <= 1.
		CHECK(count_flag(table, 1, VSM::ENTRY_DIRTY_STATIC) == 0u);
		// The same box again marks nothing new.
		const VSM::InvalidationCounts again = VSM::invalidate_box_model(table.ptr(), 2, maps, all_layers, nullptr, 0, 0, make_box(AABB(Vector3(0.1f, 2.1f, -1.0f), Vector3(0.1f, 0.1f, 2.0f)), VSM::ENTRY_DIRTY_STATIC));
		CHECK(again.static_pages == 0u);
	}
	// A box across a mip 0 page edge (X 0.25): two pages at mip 0, one at mips 1 to 5.
	{
		LocalVector<uint32_t> table = allocated_table(1);
		const VSM::InvalidationCounts counts = VSM::invalidate_box_model(table.ptr(), 1, maps, all_layers, nullptr, 0, 0, make_box(AABB(Vector3(0.2f, 2.1f, -1.0f), Vector3(0.1f, 0.1f, 2.0f)), VSM::ENTRY_DIRTY_STATIC));
		CHECK(counts.static_pages == VSM::MIP_COUNT);
	}
	// Left of X 0 the pages are negative and wrap: absolute page -3 is slot 61 at mip 0, -2 is slot 30 at mip 1;
	// mip 6's window [-64, 0) holds it, so every mip marks one page.
	{
		LocalVector<uint32_t> table = allocated_table(1);
		const VSM::InvalidationCounts counts = VSM::invalidate_box_model(table.ptr(), 1, maps, all_layers, nullptr, 0, 0, make_box(AABB(Vector3(-0.7f, 2.1f, -1.0f), Vector3(0.1f, 0.1f, 2.0f)), VSM::ENTRY_DIRTY_STATIC));
		CHECK(counts.static_pages == VSM::MIP_COUNT);
		CHECK((table[VSM::entry_index(0, 0, 61, 8)] & VSM::ENTRY_DIRTY_STATIC) != 0);
		CHECK((table[VSM::entry_index(0, 1, 30, 4)] & VSM::ENTRY_DIRTY_STATIC) != 0);
		CHECK((table[VSM::entry_index(0, 0, 0, 8)] & VSM::ENTRY_DIRTY_STATIC) == 0);
	}
	// Past the window's far edge at every mip (X 15.3; its alias would be slot 61): nothing.
	{
		LocalVector<uint32_t> table = allocated_table(1);
		const VSM::InvalidationCounts counts = VSM::invalidate_box_model(table.ptr(), 1, maps, all_layers, nullptr, 0, 0, make_box(AABB(Vector3(15.3f, 2.1f, -1.0f), Vector3(0.1f, 0.1f, 2.0f)), VSM::ENTRY_DIRTY_STATIC));
		CHECK(counts.static_pages == 0u);
		CHECK(count_flag(table, 0, VSM::ENTRY_DIRTY_STATIC) == 0u);
	}
	// The map's shadow caster mask must share a layer with the box.
	{
		LocalVector<uint32_t> table = allocated_table(1);
		const uint32_t layer_two[1] = { 2u };
		VSM::InvalidationCounts counts = VSM::invalidate_box_model(table.ptr(), 1, maps, layer_two, nullptr, 0, 0, make_box(AABB(Vector3(0.1f, 2.1f, -1.0f), Vector3(0.1f, 0.1f, 2.0f)), VSM::ENTRY_DIRTY_STATIC, 1u));
		CHECK(counts.static_pages == 0u);
		counts = VSM::invalidate_box_model(table.ptr(), 1, maps, layer_two, nullptr, 0, 0, make_box(AABB(Vector3(0.1f, 2.1f, -1.0f), Vector3(0.1f, 0.1f, 2.0f)), VSM::ENTRY_DIRTY_STATIC, 3u));
		CHECK(counts.static_pages == VSM::MIP_COUNT - 1);
	}
	// Detail that streamed in marks only pages with texels below its limit. Level 2 has 1/256 m texels at mip 0.
	{
		const float limits[4] = { 1.0f / 256.0f, 1.0f / 200.0f, 1.0f / 64.0f, 0.0f };
		const uint32_t expected[4] = { 0u, 1u, 2u, 0u };
		for (uint32_t i = 0; i < 4u; i++) {
			LocalVector<uint32_t> table = allocated_table(2);
			VSM::InvalidationBox box = make_box(AABB(Vector3(0.1f, 2.1f, -1.0f), Vector3(0.1f, 0.1f, 2.0f)), VSM::ENTRY_DIRTY_STATIC);
			box.texel_limit = limits[i];
			CHECK(VSM::invalidate_box_model(table.ptr(), 2, maps, all_layers, nullptr, 0, 0, box).static_pages == expected[i]);
		}
		// A local light's texel grows with the distance, so its faces ignore the limit.
		LocalVector<uint32_t> table = allocated_table(1);
		VSM::InvalidationBox box = make_box(AABB(Vector3(0.05f, 0.05f, -10.0f), Vector3(0.01f, 0.01f, 0.01f)), VSM::ENTRY_DIRTY_STATIC);
		const uint32_t spot_pages = VSM::invalidate_box_model(table.ptr(), 1, &maps[1], all_layers, nullptr, 0, 0, box).static_pages;
		CHECK(spot_pages >= VSM::MIP_COUNT);
		table = allocated_table(1);
		box.texel_limit = 1.0e-6f;
		CHECK(VSM::invalidate_box_model(table.ptr(), 1, &maps[1], all_layers, nullptr, 0, 0, box).static_pages == spot_pages);
	}
	// Unallocated entries are not marked; empty flags and inverted boxes mark nothing.
	{
		LocalVector<uint32_t> table;
		table.resize(VSM::ENTRIES_PER_MAP);
		memset(table.ptr(), 0, table.size() * sizeof(uint32_t));
		VSM::InvalidationCounts counts = VSM::invalidate_box_model(table.ptr(), 1, maps, all_layers, nullptr, 0, 0, make_box(AABB(Vector3(0.1f, 2.1f, -1.0f), Vector3(0.1f, 0.1f, 2.0f)), VSM::ENTRY_DIRTY_STATIC));
		CHECK(counts.static_pages == 0u);
		CHECK(count_flag(table, 0, VSM::ENTRY_DIRTY_STATIC) == 0u);
		LocalVector<uint32_t> full = allocated_table(1);
		counts = VSM::invalidate_box_model(full.ptr(), 1, maps, all_layers, nullptr, 0, 0, make_box(AABB(Vector3(0.1f, 2.1f, -1.0f), Vector3(0.1f, 0.1f, 2.0f)), 0u));
		CHECK(counts.static_pages == 0u);
		VSM::InvalidationBox inverted = make_box(AABB(Vector3(0.1f, 2.1f, -1.0f), Vector3(0.1f, 0.1f, 2.0f)), VSM::ENTRY_DIRTY_STATIC);
		inverted.max_pos[0] = inverted.min_pos[0] - 1.0f;
		counts = VSM::invalidate_box_model(full.ptr(), 1, maps, all_layers, nullptr, 0, 0, inverted);
		CHECK(counts.static_pages == 0u);
	}
	// The spot face: behind the light, past its range and outside its cone mark nothing; a small box near its
	// axis marks one page per mip; a box across the near plane marks the whole face.
	{
		const VSM::MapData *spot = &maps[1];
		const AABB rejected[3] = {
			AABB(Vector3(-0.5f, -0.5f, 1.0f), Vector3(1.0f, 1.0f, 1.0f)),
			AABB(Vector3(-0.5f, -0.5f, -26.0f), Vector3(1.0f, 1.0f, 1.0f)),
			AABB(Vector3(30.0f, -0.5f, -10.5f), Vector3(1.0f, 1.0f, 1.0f)),
		};
		for (const AABB &aabb : rejected) {
			LocalVector<uint32_t> table = allocated_table(1);
			const VSM::InvalidationCounts counts = VSM::invalidate_box_model(table.ptr(), 1, spot, all_layers, nullptr, 0, 0, make_box(aabb, VSM::ENTRY_DIRTY_STATIC));
			CHECK(counts.static_pages == 0u);
		}
		LocalVector<uint32_t> table = allocated_table(1);
		VSM::InvalidationCounts counts = VSM::invalidate_box_model(table.ptr(), 1, spot, all_layers, nullptr, 0, 0, make_box(AABB(Vector3(0.01f, 0.01f, -10.01f), Vector3(0.01f, 0.01f, 0.01f)), VSM::ENTRY_DIRTY_STATIC));
		CHECK(counts.static_pages == VSM::MIP_COUNT);
		CHECK((table[VSM::entry_index(0, VSM::MIP_COUNT - 1, 0, 0)] & VSM::ENTRY_DIRTY_STATIC) != 0);
		LocalVector<uint32_t> cut = allocated_table(1);
		counts = VSM::invalidate_box_model(cut.ptr(), 1, spot, all_layers, nullptr, 0, 0, make_box(AABB(Vector3(-0.2f, -0.2f, -0.5f), Vector3(0.4f, 0.4f, 1.0f)), VSM::ENTRY_DIRTY_STATIC));
		CHECK(counts.static_pages == VSM::ENTRIES_PER_MAP);
	}
	// A dynamic box marks DIRTY_DYNAMIC and records that the pages now hold dynamic depth.
	{
		LocalVector<uint32_t> table;
		table.resize(VSM::ENTRIES_PER_MAP);
		memset(table.ptr(), 0, table.size() * sizeof(uint32_t));
		const uint32_t index = VSM::entry_index(0, 0, 0, 8);
		table[index] = VSM::entry_pack(1, 0, VSM::ENTRY_ALLOCATED);
		VSM::PageRecord pages[4];
		pages[1].owner = index + 1;
		const VSM::InvalidationCounts counts = VSM::invalidate_box_model(table.ptr(), 1, maps, all_layers, pages, 4, 2, make_box(AABB(Vector3(0.1f, 2.1f, -1.0f), Vector3(0.1f, 0.1f, 2.0f)), VSM::ENTRY_DIRTY_DYNAMIC));
		CHECK(counts.dynamic_pages == 1u);
		CHECK(counts.static_pages == 0u);
		CHECK(table[index] == VSM::entry_pack(1, 0, VSM::ENTRY_ALLOCATED | VSM::ENTRY_DIRTY_DYNAMIC));
		CHECK(pages[1].pad == VSM::PAGE_FLAG_HAS_DYNAMIC_CURR);
		CHECK(pages[0].pad == 0u);
	}
}

TEST_CASE("[VSM] Map invalidation marks every allocated page; dynamic_if_used adds layer 1 only where it held depth (#212)") {
	using namespace TestVSMCaching;
	LocalVector<uint32_t> table;
	table.resize(2 * VSM::ENTRIES_PER_MAP);
	memset(table.ptr(), 0, table.size() * sizeof(uint32_t));
	// Map 0 holds pages 0 to 3 (a 2x2 grid); page 1 had dynamic depth last frame, page 2 this frame.
	for (uint32_t i = 0; i < 4; i++) {
		table[i * 7] = VSM::entry_pack(i % 2, i / 2, VSM::ENTRY_ALLOCATED);
	}
	table[VSM::ENTRIES_PER_MAP + 3] = VSM::entry_pack(0, 0, VSM::ENTRY_ALLOCATED); // Map 1.
	VSM::PageRecord pages[4];
	pages[1].pad = VSM::PAGE_FLAG_HAS_DYNAMIC_PREV;
	pages[2].pad = VSM::PAGE_FLAG_HAS_DYNAMIC_CURR;
	constexpr uint32_t LIGHT_CHANGED = VSM::PAGE_FLAG_LIGHT_CHANGED;

	LocalVector<uint32_t> plain(table);
	VSM::InvalidationCounts counts = VSM::invalidate_map_model(plain.ptr(), 2, 0, VSM::ENTRY_DIRTY_STATIC, pages, 4, 2, false);
	CHECK(counts.static_pages == 4u);
	CHECK(counts.dynamic_pages == 0u);
	CHECK(count_flag(plain, 1, VSM::ENTRY_DIRTY_STATIC) == 0u); // Other maps keep their pages.

	LocalVector<uint32_t> used(table);
	counts = VSM::invalidate_map_model(used.ptr(), 2, 0, VSM::ENTRY_DIRTY_STATIC, pages, 4, 2, true);
	CHECK(counts.static_pages == 4u);
	CHECK(counts.dynamic_pages == 2u);
	CHECK((used[0] & VSM::ENTRY_DIRTY_DYNAMIC) == 0);
	CHECK((used[7] & VSM::ENTRY_DIRTY_DYNAMIC) != 0);
	CHECK((used[14] & VSM::ENTRY_DIRTY_DYNAMIC) != 0);
	CHECK((used[21] & VSM::ENTRY_DIRTY_DYNAMIC) == 0);
	// dynamic_if_used reads the pages' dynamic flags and does not add to them. It comes with a changed light, whose old
	// projection the static depth still has.
	CHECK(pages[0].pad == LIGHT_CHANGED);
	CHECK(pages[1].pad == (VSM::PAGE_FLAG_HAS_DYNAMIC_PREV | LIGHT_CHANGED));
	CHECK(pages[3].pad == LIGHT_CHANGED);

	// A dynamic map invalidation records layer-1 use on every page; a map past the table does nothing.
	LocalVector<uint32_t> dynamic(table);
	counts = VSM::invalidate_map_model(dynamic.ptr(), 2, 0, VSM::ENTRY_DIRTY_DYNAMIC, pages, 4, 2, false);
	CHECK(counts.dynamic_pages == 4u);
	for (uint32_t p = 0; p < 4; p++) {
		CHECK((pages[p].pad & VSM::PAGE_FLAG_HAS_DYNAMIC_CURR) != 0);
	}
	counts = VSM::invalidate_map_model(dynamic.ptr(), 2, 2, VSM::ENTRY_DIRTY_STATIC, pages, 4, 2, false);
	CHECK(counts.static_pages == 0u);
}

TEST_CASE("[VSM] Deferred invalidation budget: 0 renders every dirty static page, N renders the N with the most screen coverage (#212)") {
	using namespace TestVSMCaching;
	// Ten pool pages; entries 0 to 7 get pages in frame 1. In frame 2 entries 0 to 5 are invalidated
	// (static), entry 2 also dynamic; entry i's page covers 2^(i + 4) screen pixels.
	struct Run {
		LocalVector<uint32_t> table;
		LocalVector<VSM::PageRecord> pages;
		LocalVector<uint32_t> coverage;
		LocalVector<uint32_t> requests;
		Run() {
			table.resize(VSM::ENTRIES_PER_MAP);
			memset(table.ptr(), 0, table.size() * sizeof(uint32_t));
			pages.resize(10);
			coverage.resize(10);
			memset(coverage.ptr(), 0, coverage.size() * sizeof(uint32_t));
			for (uint32_t i = 0; i < 8; i++) {
				requests.push_back(i);
			}
		}
		uint32_t page_of(uint32_t p_index) const {
			const uint32_t entry = table[p_index];
			return VSM::entry_page_y(entry) * 4 + VSM::entry_page_x(entry);
		}
		VSM::AllocationCounts frame(uint32_t p_frame, uint32_t p_budget) {
			for (uint32_t index : requests) {
				table[index] |= VSM::ENTRY_REQUESTED;
			}
			const VSM::AllocationCounts counts = VSM::allocate_model(table.ptr(), table.size(), pages.ptr(), pages.size(), 4, requests.ptr(), requests.size(), p_frame, 30, 0, p_budget, coverage.ptr());
			emit_requests(table, pages, 4, requests);
			return counts;
		}
		void invalidate() {
			for (uint32_t i = 0; i < 6; i++) {
				table[i] |= VSM::ENTRY_DIRTY_STATIC;
				coverage[page_of(i)] = 1u << (i + 4);
			}
			table[2] |= VSM::ENTRY_DIRTY_DYNAMIC;
		}
	};
	// Budget 0 (unlimited) and a budget no smaller than the dirty pages: all six now.
	for (uint32_t budget : { 0u, 6u, 100u }) {
		Run run;
		VSM::AllocationCounts counts = run.frame(1, budget);
		CHECK(counts.new_pages == 8u);
		run.invalidate();
		counts = run.frame(2, budget);
		CHECK(counts.kept == 8u);
		CHECK(counts.dirty == 6u);
		CHECK(counts.dirty_static == 6u);
		CHECK(counts.dirty_dynamic == 1u);
		CHECK(counts.deferred_static == 0u);
		for (uint32_t i = 0; i < 8; i++) {
			CHECK((run.table[i] & VSM::ENTRY_DIRTY_MASK) == 0);
		}
	}

	// Budget 2: entries 5 and 4 (the most coverage) now, then 3 and 2, then 1 and 0. Entry 2's dynamic layer
	// renders in frame 2 even though its static layer waits; the deferred pages keep ENTRY_DIRTY_STATIC.
	{
		Run run;
		run.frame(1, 2);
		run.invalidate();
		VSM::AllocationCounts counts = run.frame(2, 2);
		CHECK(counts.dirty_static == 2u);
		CHECK(counts.deferred_static == 4u);
		CHECK(counts.dirty_dynamic == 1u);
		CHECK(counts.dirty == 3u);
		for (uint32_t i = 0; i < 6; i++) {
			const bool deferred = i < 4;
			CHECK_MESSAGE(((run.table[i] & VSM::ENTRY_DIRTY_STATIC) != 0) == deferred, "entry ", i);
			CHECK((run.table[i] & VSM::ENTRY_DIRTY_DYNAMIC) == 0);
		}
		counts = run.frame(3, 2);
		CHECK(counts.dirty_static == 2u);
		CHECK(counts.deferred_static == 2u);
		CHECK((run.table[3] & VSM::ENTRY_DIRTY_STATIC) == 0);
		CHECK((run.table[2] & VSM::ENTRY_DIRTY_STATIC) == 0);
		CHECK((run.table[1] & VSM::ENTRY_DIRTY_STATIC) != 0);
		counts = run.frame(4, 2);
		CHECK(counts.dirty_static == 2u);
		CHECK(counts.deferred_static == 0u);
		counts = run.frame(5, 2);
		CHECK(counts.dirty == 0u);
		CHECK(counts.deferred_static == 0u);
	}

	// A page whose dynamic layer stayed unfinished does not wait when both layers are dirty: a caster that changed its
	// layer has its shadow in neither of them, or in both. It uses the budget first, and keeps its old depth (not forced).
	{
		Run run;
		run.frame(1, 2);
		run.invalidate();
		run.pages[run.page_of(2)].pad |= VSM::PAGE_FLAG_RESTORED_DYNAMIC;
		run.pages[run.page_of(1)].pad |= VSM::PAGE_FLAG_RESTORED_DYNAMIC; // Only its static layer is dirty: no caster left it.
		const VSM::AllocationCounts counts = run.frame(2, 2);
		CHECK(counts.forced == 0u);
		CHECK(counts.dirty_static == 2u); // Entry 2, then entry 5 (the most coverage).
		CHECK(counts.deferred_static == 4u);
		CHECK(counts.dirty_dynamic == 1u);
		for (uint32_t i = 0; i < 6; i++) {
			CHECK_MESSAGE(((run.table[i] & VSM::ENTRY_DIRTY_STATIC) == 0) == (i == 2 || i == 5), "entry ", i);
		}
		CHECK_FALSE(VSM::defer_exempt(VSM::ENTRY_DIRTY_MASK, 0u));
		CHECK_FALSE(VSM::defer_exempt(VSM::ENTRY_DIRTY_DYNAMIC, VSM::PAGE_FLAG_RESTORED_DYNAMIC));
		CHECK_FALSE(VSM::defer_exempt(VSM::ENTRY_DIRTY_MASK, VSM::PAGE_FLAG_RESTORED_DYNAMIC | VSM::PAGE_FLAG_ERROR_REFRESH));
		const String alloc_src = FileAccess::get_file_as_string("servers/rendering/renderer_rd/shaders/vsm_allocate_pages.glsl");
		REQUIRE_FALSE(alloc_src.is_empty());
		CHECK_EQ(alloc_src.count("return (entry & VSM_ENTRY_DIRTY_MASK) == VSM_ENTRY_DIRTY_MASK && (page_flags & (VSM_PAGE_FLAG_RESTORED_DYNAMIC | VSM_PAGE_FLAG_ERROR_REFRESH)) == VSM_PAGE_FLAG_RESTORED_DYNAMIC;"), 1);
		CHECK_EQ(alloc_src.count("if (p < params.pool_pages && vsm_defer_exempt(entry, pages.data[p].w)) {\n\t\t\t\tvsm_count(VSM_STATE_DEFER_EXEMPT);\n\t\t\t} else if (p < params.pool_pages) {"), 1);
		CHECK_EQ(alloc_src.count("uint mandatory = state.data[VSM_STATE_NEW] + state.data[VSM_STATE_FORCED] + state.data[VSM_STATE_DEFER_EXEMPT];"), 1);
	}

	// A streaming mesh can invalidate all its instances every view. Even a small
	// receiver must eventually replace a cached depth from the old geometry.
	{
		Run run;
		run.frame(1, 2);
		uint32_t refreshed[6] = {};
		for (uint32_t view = 2; view < 66; view++) {
			run.invalidate();
			const VSM::AllocationCounts counts = run.frame(view, 2);
			CHECK(counts.dirty_static == 2u);
			CHECK(counts.deferred_static == 4u);
			CHECK(counts.dirty_dynamic == 1u);
			for (uint32_t i = 0; i < 6; i++) {
				if ((run.table[i] & VSM::ENTRY_DIRTY_STATIC) == 0u) {
					refreshed[i]++;
				}
			}
		}
		for (uint32_t i = 0; i < 6; i++) {
			CHECK_MESSAGE(refreshed[i] > 1u, "repeatedly deferred entry ", i);
		}
		CHECK(refreshed[5] > refreshed[0]);
		// Once all work has been serviced, a new wave starts with clean priorities.
		CHECK(run.frame(66, 0).deferred_static == 0u);
		run.invalidate();
		run.frame(67, 2);
		CHECK((run.table[5] & VSM::ENTRY_DIRTY_STATIC) == 0u);
		CHECK((run.table[4] & VSM::ENTRY_DIRTY_STATIC) == 0u);
	}

	// Mandatory redraws can consume the whole budget for a long scroll. Saturate
	// the counter without wrapping or losing the independent dynamic layer flags.
	{
		Run run;
		run.frame(1, 1);
		const uint32_t page = run.page_of(2);
		run.pages[page].pad = VSM::PAGE_FLAG_HAS_DYNAMIC_PREV;
		for (uint32_t view = 2; view < 82; view++) {
			run.table[2] |= VSM::ENTRY_DIRTY_STATIC;
			run.table[6] |= VSM::ENTRY_SCROLLED;
			CHECK(run.frame(view, 1).deferred_static == 1u);
		}
		CHECK(run.pages[page].pad == (VSM::PAGE_DEFER_MASK | VSM::PAGE_FLAG_HAS_DYNAMIC_PREV));
		run.table[2] |= VSM::ENTRY_SCROLLED;
		CHECK(run.frame(82, 1).deferred_static == 0u);
		CHECK((run.pages[page].pad & VSM::PAGE_DEFER_MASK) == 0u);
	}

	// New pages and scrolled pages are never deferred, even with a budget of 1. They use the budget first, so
	// every kept static page waits (vsm_scroll_budget).
	{
		Run run;
		run.frame(1, 1);
		run.invalidate();
		run.table[6] |= VSM::ENTRY_SCROLLED | VSM::ENTRY_DIRTY_STATIC;
		run.requests.push_back(8); // A new page.
		VSM::AllocationCounts counts = run.frame(2, 1);
		CHECK(counts.new_pages == 1u);
		CHECK(counts.forced == 1u);
		CHECK(counts.deferred_static == 6u); // Entries 0 to 5.
		CHECK(counts.dirty_static == 2u); // The scrolled entry 6 and the new entry 8.
		CHECK((run.table[6] & VSM::ENTRY_DIRTY_MASK) == 0);
		CHECK((run.table[8] & VSM::ENTRY_ALLOCATED) != 0);
	}
}

TEST_CASE("[VSM] Deferred invalidation budget: new and forced pages use the budget before kept static pages (vsm_scroll_budget)") {
	using namespace TestVSMCaching;
	// The same ten pool pages and coverage as the test above. A clipmap scroll in frame 2 forces entry 7
	// (scrolled) and requests two new entries, 8 and 9, while entries 0 to 5 wait with a static invalidation.
	struct Run {
		LocalVector<uint32_t> table;
		LocalVector<VSM::PageRecord> pages;
		LocalVector<uint32_t> coverage;
		LocalVector<uint32_t> requests;
		Run() {
			table.resize(VSM::ENTRIES_PER_MAP);
			memset(table.ptr(), 0, table.size() * sizeof(uint32_t));
			pages.resize(10);
			coverage.resize(10);
			memset(coverage.ptr(), 0, coverage.size() * sizeof(uint32_t));
			for (uint32_t i = 0; i < 8; i++) {
				requests.push_back(i);
			}
		}
		VSM::AllocationCounts frame(uint32_t p_frame, uint32_t p_budget) {
			for (uint32_t index : requests) {
				table[index] |= VSM::ENTRY_REQUESTED;
			}
			const VSM::AllocationCounts counts = VSM::allocate_model(table.ptr(), table.size(), pages.ptr(), pages.size(), 4, requests.ptr(), requests.size(), p_frame, 30, 0, p_budget, coverage.ptr());
			emit_requests(table, pages, 4, requests);
			return counts;
		}
		void scroll_burst() {
			for (uint32_t i = 0; i < 6; i++) {
				table[i] |= VSM::ENTRY_DIRTY_STATIC;
				const uint32_t entry = table[i];
				coverage[VSM::entry_page_y(entry) * 4 + VSM::entry_page_x(entry)] = 1u << (i + 4);
			}
			table[7] |= VSM::ENTRY_SCROLLED;
			requests.push_back(8);
			requests.push_back(9);
		}
	};

	// Budget 4: the three mandatory pages leave one static refresh, for entry 5 (the most coverage).
	{
		Run run;
		run.frame(1, 4);
		run.scroll_burst();
		const VSM::AllocationCounts counts = run.frame(2, 4);
		CHECK(counts.new_pages == 2u);
		CHECK(counts.forced == 1u);
		CHECK(counts.deferred_static == 5u);
		CHECK(counts.dirty_static == 4u); // Entry 5, the scrolled entry 7 and the new entries 8 and 9.
		CHECK((run.table[5] & VSM::ENTRY_DIRTY_STATIC) == 0);
		for (uint32_t i = 0; i < 5; i++) {
			CHECK_MESSAGE((run.table[i] & VSM::ENTRY_DIRTY_STATIC) != 0, "entry ", i, " keeps its cached depth");
		}
	}

	// Budget 3: the mandatory pages use all of it; budget 2: they need more than it holds and still all render.
	for (uint32_t budget : { 3u, 2u }) {
		Run run;
		run.frame(1, budget);
		run.scroll_burst();
		const VSM::AllocationCounts counts = run.frame(2, budget);
		CHECK(counts.deferred_static == 6u);
		CHECK(counts.dirty_static == 3u);
		CHECK((run.table[7] & VSM::ENTRY_DIRTY_MASK) == 0);
		CHECK((run.table[8] & VSM::ENTRY_ALLOCATED) != 0);
		CHECK((run.table[9] & VSM::ENTRY_ALLOCATED) != 0);
	}

	// Budget 9: room for the mandatory pages and all six static refreshes.
	{
		Run run;
		run.frame(1, 9);
		run.scroll_burst();
		const VSM::AllocationCounts counts = run.frame(2, 9);
		CHECK(counts.deferred_static == 0u);
		CHECK(counts.dirty_static == 9u);
	}

	// Budget 0 (unlimited): nothing is deferred, and the forced page is still counted.
	{
		Run run;
		run.frame(1, 0);
		run.scroll_burst();
		const VSM::AllocationCounts counts = run.frame(2, 0);
		CHECK(counts.forced == 1u);
		CHECK(counts.deferred_static == 0u);
		CHECK(counts.dirty_static == 9u);
	}
}

TEST_CASE("[VSM] Deferral weights: the page budget and the NextGeo cluster list share one budget") {
	constexpr uint32_t CAPACITY = 1966080u;

	// Without a cluster list the budget counts pages.
	for (uint32_t clusters : { 0u, 1u, 11000u, 0xFFFFFFFFu }) {
		CHECK_EQ(VSM::defer_weight(clusters, 81u, 0u), 1u);
	}
	// A fine page costs less than its even share of 81 pages, a coarse one more.
	CHECK_EQ(VSM::defer_weight(0u, 81u, CAPACITY), 38u);
	CHECK_EQ(VSM::defer_weight(11000u, 81u, CAPACITY), 38u);
	CHECK_EQ(VSM::defer_weight(72000u, 81u, CAPACITY), 150u);
	CHECK_EQ(VSM::defer_weight(CAPACITY, 81u, CAPACITY), VSM::DEFER_COST_BUDGET);

	// One bucket through MODE_DEFER_SCAN and MODE_DEFER_APPLY: a page is granted while the weights before it stay below
	// what the bucket may take.
	const auto granted = [](uint32_t p_pages, uint32_t p_weight) {
		const uint32_t allow = MIN(p_pages * p_weight, VSM::DEFER_COST_BUDGET);
		uint32_t count = 0u;
		for (uint32_t i = 0u; i < p_pages; i++) {
			count += i * p_weight < allow ? 1u : 0u;
		}
		return count;
	};
	uint32_t wrong_budgets = 0u;
	for (uint32_t budget = 1u; budget <= 4096u; budget++) {
		const uint32_t count = granted(4097u, VSM::defer_weight(0u, budget, CAPACITY));
		wrong_budgets += count >= 1u && count <= budget ? 0u : 1u;
	}
	CHECK_EQ(wrong_budgets, 0u);
	// A page that costs more than the whole budget is still drawn when it is first in line: no page waits forever.
	CHECK_EQ(granted(8u, VSM::defer_weight(CAPACITY * 2u, 81u, CAPACITY)), 1u);

	// A failed draw counts only part of a page, or nothing when the page never reached the cluster cull (past the slice). Its
	// known cost travels in the dirty record: a page that comes back keeps its weight.
	const uint32_t resident_record = VSM::dirty_record_flags(VSM::ENTRY_ALLOCATED | VSM::ENTRY_DIRTY_STATIC, VSM::PAGE_FLAG_LIGHT_CHANGED, 72000u, false);
	CHECK_EQ(resident_record & VSM::ENTRY_FLAGS_MASK, VSM::ENTRY_ALLOCATED | VSM::ENTRY_DIRTY_STATIC);
	CHECK(VSM::dirty_record_saved(0u, resident_record));
	CHECK_EQ(VSM::restored_cost(resident_record, 0u), 72000u);
	CHECK_EQ(VSM::defer_weight(VSM::restored_cost(resident_record, 0u), 81u, CAPACITY), 150u);
	CHECK_EQ(VSM::restored_cost(resident_record, 30000u), 72000u);
	CHECK_EQ(VSM::restored_cost(resident_record, 50000u), 100000u);
	CHECK_EQ(VSM::restored_cost(resident_record, 0xFFFFFFFFu), 0x7FFFFFFEu);
	CHECK_EQ(VSM::restored_cost(VSM::dirty_record_flags(VSM::ENTRY_DIRTY_STATIC, 0u, 0xFFFFFFFFu, false), 0u), VSM::RECORD_COST_MASK);
	CHECK_EQ(VSM::dirty_record_flags(VSM::ENTRY_DIRTY_DYNAMIC, VSM::PAGE_FLAG_LIGHT_CHANGED, 72000u, false), uint32_t(VSM::ENTRY_DIRTY_DYNAMIC));
	// The cost fits: more clusters than the budget holds weigh the same.
	CHECK_GT(VSM::RECORD_COST_MASK, CAPACITY);

	// The page costs sit past the dynamic-layer bits in the same buffer (vsm_page_cost_word(), which counts from words[0]).
	for (uint32_t pages : { 0u, 1u, 33u, 8192u }) {
		CHECK_EQ(VSM::dynamic_mask_buffer_words(pages), VSM::dynamic_mask_words(pages) + MAX(pages, 1u));
	}
	const String inc_src = FileAccess::get_file_as_string("servers/rendering/renderer_rd/shaders/vsm_page_table_inc.glsl");
	const String alloc_src = FileAccess::get_file_as_string("servers/rendering/renderer_rd/shaders/vsm_allocate_pages.glsl");
	const String cluster_src = FileAccess::get_file_as_string("servers/rendering/renderer_rd/shaders/nextgeo/cluster_cull.glsl");
	REQUIRE_FALSE(inc_src.is_empty());
	REQUIRE_FALSE(alloc_src.is_empty());
	REQUIRE_FALSE(cluster_src.is_empty());
	CHECK(inc_src.contains("return (max(pool_pages, 1u) + 31u) / 32u + page;"));
	// The shader's copy of defer_weight(): the same even split as the least a page weighs.
	CHECK_EQ(alloc_src.count("uint per_page = (VSM_DEFER_COST_BUDGET + params.deferred_budget - 1u) / max(params.deferred_budget, 1u);"), 1);
	CHECK_EQ(alloc_src.count("return clamp((clusters + unit - 1u) / unit, per_page, VSM_DEFER_COST_BUDGET);"), 1);
	// Both deferral passes weigh a page by the same word, and only the cluster cull adds to it.
	CHECK_EQ(alloc_src.count("vsm_defer_weight(dynamic_mask.words[vsm_page_cost_word(params.pool_pages, p)])"), 2);
	CHECK_EQ(cluster_src.count("atomicAdd(vsm_dynamic_mask.words[vsm_page_cost_word(vsm_params.pool_pages, p)], p_clusters)"), 1);
	// MODE_EMIT reads the cost before MODE_CLEAR resets it, and MODE_RESTORE puts it back.
	CHECK_EQ(alloc_src.count("in_pool ? dynamic_mask.words[vsm_page_cost_word(params.pool_pages, p)] : 0u, new_page);"), 1);
	CHECK_EQ(alloc_src.count("dynamic_mask.words[word] = max(page.w & VSM_RECORD_COST_MASK, min(dynamic_mask.words[word], 0x3FFFFFFFu) * 2u);"), 1);
}

TEST_CASE("[VSM] Deferral weights keep a burst of costly pages inside the NextGeo cluster list") {
	// The always-resident pages of a sun (72,000 clusters each) become due together, on top of fine pages (11,000), and a
	// moving camera makes every page due again as soon as it is drawn.
	constexpr uint32_t CAPACITY = 1966080u;
	constexpr uint32_t PAGE_BUDGET = 81u;
	constexpr uint32_t RESIDENT = 252u;
	constexpr uint32_t FINE = 300u;
	constexpr uint32_t RESIDENT_CLUSTERS = 72000u;
	constexpr uint32_t FINE_CLUSTERS = 11000u;
	struct Scene {
		uint32_t cluster_capacity = CAPACITY;
		uint32_t page_budget = PAGE_BUDGET;
		uint32_t resident_clusters = RESIDENT_CLUSTERS;
		uint32_t fine_clusters = FINE_CLUSTERS;
		uint32_t mandatory = 0; // New and scrolled pages in every view.
		bool once = false; // A page is done when it was drawn, instead of due again at once.
	};
	struct Result {
		uint64_t first_load = 0;
		uint64_t peak_load = 0;
		uint32_t fewest_granted = UINT32_MAX;
		uint32_t longest_wait = 0;
		uint32_t undrawn = 0;
	};
	const auto run = [&](const Scene &p_scene) {
		Result result;
		uint32_t waits[RESIDENT + FINE] = {};
		uint32_t last_drawn[RESIDENT + FINE] = {}; // The view plus one.
		const auto weight_of = [&](uint32_t p_page) {
			return VSM::defer_weight(p_page < RESIDENT ? p_scene.resident_clusters : p_scene.fine_clusters, p_scene.page_budget, p_scene.cluster_capacity);
		};
		for (uint32_t view = 0u; view < 200u; view++) {
			uint64_t load = 0u;
			uint32_t granted = 0u;
			uint32_t waiting_weight = 0u;
			uint32_t waiting_pages = 0u;
			for (uint32_t i = 0u; i < RESIDENT + FINE; i++) {
				if (!p_scene.once || last_drawn[i] == 0u) {
					waiting_weight += weight_of(i);
					waiting_pages++;
				}
			}
			if (waiting_pages == 0u) {
				break;
			}
			uint32_t remaining = VSM::defer_remaining(waiting_weight, waiting_pages, p_scene.mandatory, p_scene.page_budget, p_scene.cluster_capacity);
			// The highest bucket first: coverage plus views waited, as MODE_ASSIGN sorts them. One bucket takes the weight
			// that is left before the ones below it see any (MODE_DEFER_SCAN).
			uint32_t next_waits[RESIDENT + FINE];
			for (uint32_t i = 0u; i < RESIDENT + FINE; i++) {
				next_waits[i] = MIN(waits[i] + 1u, uint32_t(VSM::DEFER_BUCKET_COUNT) - 1u);
			}
			for (int32_t b = int32_t(VSM::DEFER_BUCKET_COUNT) - 1; b >= 0; b--) {
				uint32_t used = 0u;
				for (uint32_t i = 0u; i < RESIDENT + FINE; i++) {
					const uint32_t clusters = i < RESIDENT ? p_scene.resident_clusters : p_scene.fine_clusters;
					const uint32_t coverage = i < RESIDENT ? 4096u : 512u;
					if ((p_scene.once && last_drawn[i] != 0u) || MIN(VSM::coverage_bucket(coverage) + waits[i], uint32_t(VSM::DEFER_BUCKET_COUNT) - 1u) != uint32_t(b)) {
						continue;
					}
					const uint32_t rank = used;
					used += weight_of(i);
					if (rank < remaining) {
						load += clusters;
						granted++;
						result.longest_wait = MAX(result.longest_wait, view - last_drawn[i]);
						next_waits[i] = 0u;
						last_drawn[i] = view + 1u;
					}
				}
				remaining -= MIN(used, remaining);
			}
			memcpy(waits, next_waits, sizeof(waits));
			result.first_load = view == 0u ? load : result.first_load;
			result.peak_load = MAX(result.peak_load, load);
			result.fewest_granted = MIN(result.fewest_granted, granted);
		}
		for (uint32_t page_drawn : last_drawn) {
			result.undrawn += page_drawn == 0u ? 1u : 0u;
		}
		return result;
	};
	const Result weighted = run(Scene());
	const uint64_t budget_clusters = uint64_t(CAPACITY) / VSM::DEFER_COST_UNITS * VSM::DEFER_COST_BUDGET;
	CHECK_LE(weighted.peak_load, budget_clusters + RESIDENT_CLUSTERS); // At most one page past the budget.
	CHECK_LT(weighted.peak_load, uint64_t(CAPACITY));
	CHECK_EQ(weighted.undrawn, 0u);
	// 252 pages of 150 units and 300 of 38 take 16 views; the wait stays near that.
	CHECK_LE(weighted.longest_wait, 32u);
	// Counting pages alone, the first burst already asks for more than the list holds.
	Scene by_pages;
	by_pages.cluster_capacity = 0u;
	CHECK_GT(run(by_pages).first_load, uint64_t(CAPACITY));

	// A moving camera adds new pages in every view. Priced at DEFER_NEW_PAGE_CLUSTERS each, 48 of them would use the whole
	// budget of the default list, whatever page budget the light scene had learned.
	constexpr uint32_t DEFAULT_CAPACITY = 1u << 20;
	for (uint32_t page_budget : { 192u, 384u, 1536u }) {
		CAPTURE(page_budget);
		Scene moving;
		moving.cluster_capacity = DEFAULT_CAPACITY;
		moving.page_budget = page_budget;
		moving.resident_clusters = 4000u;
		moving.fine_clusters = 1000u;
		moving.mandatory = 48u;
		CHECK_GE(48u * VSM::defer_weight(VSM::DEFER_NEW_PAGE_CLUSTERS, page_budget, DEFAULT_CAPACITY), VSM::DEFER_COST_BUDGET);
		const Result result = run(moving);
		CHECK_EQ(result.undrawn, 0u);
		CHECK_GE(result.fewest_granted, 100u);
		CHECK_LE(result.longest_wait, 12u); // All pages take about four views, but the ones that cover more go first.
	}
	// 450 light pages fit, 88 of them new: about as many refreshes as counting pages allows (450 - 88).
	constexpr uint32_t LIGHT_PAGES = 1000u;
	const uint32_t light_weight = VSM::defer_weight(1000u, 450u, CAPACITY);
	CHECK_GE(VSM::defer_remaining(LIGHT_PAGES * light_weight, LIGHT_PAGES, 88u, 450u, CAPACITY) / light_weight, 340u);
	// 88 costly new pages leave a quarter of the budget: refreshes go on, and the list still holds both.
	Scene heavy;
	heavy.mandatory = 88u;
	heavy.once = true;
	const Result floor = run(heavy);
	CHECK_EQ(floor.undrawn, 0u);
	CHECK_LE(floor.longest_wait, 80u);
	CHECK_LT(floor.peak_load + uint64_t(heavy.mandatory) * VSM::DEFER_NEW_PAGE_CLUSTERS, uint64_t(CAPACITY));
	// While the list recovers (a page budget of 1), one page is still drawn.
	const uint32_t whole = VSM::defer_weight(0u, 1u, CAPACITY);
	const uint32_t recovering = VSM::defer_remaining(8u * whole, 8u, 88u, 1u, CAPACITY);
	CHECK_GT(recovering, 0u);
	CHECK_LE(recovering, whole);
	// Without a cluster list new pages count as pages, and may use the whole budget (vsm_scroll_budget).
	CHECK_EQ(VSM::defer_remaining(100u, 100u, 30u, 81u, 0u), 51u);
	CHECK_EQ(VSM::defer_remaining(100u, 100u, 90u, 81u, 0u), 0u);

	const String alloc_src = FileAccess::get_file_as_string("servers/rendering/renderer_rd/shaders/vsm_allocate_pages.glsl");
	REQUIRE_FALSE(alloc_src.is_empty());
	CHECK_EQ(alloc_src.count("uint price = min((waiting_weight + waiting - 1u) / waiting, vsm_defer_weight(VSM_DEFER_NEW_PAGE_CLUSTERS));"), 1);
	CHECK_EQ(alloc_src.count("return VSM_DEFER_COST_BUDGET - min(mandatory * price, VSM_DEFER_COST_BUDGET / 4u * 3u);"), 1);
	CHECK_EQ(alloc_src.count("uint remaining = vsm_defer_remaining(waiting_weight, mandatory);"), 1);
	CHECK_EQ(alloc_src.count("vsm_count(VSM_STATE_DEFER_WAITING);"), 1);
}

TEST_CASE("[VSM] Unrequested pages: dirty static ones are evicted, ones with only dirty dynamic stay cached (#212)") {
	using namespace TestVSMCaching;
	LocalVector<uint32_t> table;
	table.resize(VSM::ENTRIES_PER_MAP);
	memset(table.ptr(), 0, table.size() * sizeof(uint32_t));
	VSM::PageRecord page;
	page.owner = 6;
	page.last_used = 10;
	uint32_t bucket = 0;
	table[5] = VSM::entry_pack(1, 0, VSM::ENTRY_ALLOCATED | VSM::ENTRY_DIRTY_STATIC);
	CHECK(VSM::page_update(page, 1, 4, table.ptr(), table.size(), 11, 30, bucket) == VSM::PAGE_UPDATE_EVICTED);
	table[5] = VSM::entry_pack(1, 0, VSM::ENTRY_ALLOCATED | VSM::ENTRY_DIRTY_DYNAMIC);
	CHECK(VSM::page_update(page, 1, 4, table.ptr(), table.size(), 11, 30, bucket) == VSM::PAGE_UPDATE_CACHED);
	table[5] = VSM::entry_pack(1, 0, VSM::ENTRY_ALLOCATED | VSM::ENTRY_DIRTY_STATIC | VSM::ENTRY_REQUESTED);
	CHECK(VSM::page_update(page, 1, 4, table.ptr(), table.size(), 11, 30, bucket) == VSM::PAGE_UPDATE_KEPT);

	// In the allocation model: a cached page's "dynamic this frame" becomes "dynamic last frame", and it keeps the count
	// of its unfinished views (another camera's page may wait like this in every frame); an evicted page loses all.
	constexpr uint32_t UNFINISHED = VSM::PAGE_FLAG_RESTORED_DYNAMIC | (3u << VSM::PAGE_MISSED_SHIFT);
	LocalVector<VSM::PageRecord> pages;
	pages.resize(4);
	table[5] = VSM::entry_pack(1, 0, VSM::ENTRY_ALLOCATED | VSM::ENTRY_DIRTY_DYNAMIC);
	table[9] = VSM::entry_pack(2, 0, VSM::ENTRY_ALLOCATED | VSM::ENTRY_DIRTY_STATIC);
	pages[1].owner = 6;
	pages[1].last_used = 10;
	pages[1].pad = VSM::PAGE_FLAG_HAS_DYNAMIC_CURR | UNFINISHED;
	pages[2].owner = 10;
	pages[2].last_used = 10;
	pages[2].pad = VSM::PAGE_FLAG_HAS_DYNAMIC_CURR | UNFINISHED;
	const VSM::AllocationCounts counts = VSM::allocate_model(table.ptr(), table.size(), pages.ptr(), pages.size(), 4, nullptr, 0, 11, 30);
	CHECK(counts.cached == 1u);
	CHECK(counts.evicted == 1u);
	CHECK(pages[1].pad == (VSM::PAGE_FLAG_HAS_DYNAMIC_PREV | UNFINISHED));
	CHECK(pages[2].owner == 0u);
	CHECK(pages[2].pad == 0u);
	CHECK(table[9] == 0u);
}

TEST_CASE("[VSM] Pages drawn with a larger geometry error are drawn again when the error comes back down (#212)") {
	using namespace TestVSMCaching;
	CHECK(VSM::page_error_level(1.0f) == 0u);
	CHECK(VSM::page_error_level(2.0f) == 1u);
	CHECK(VSM::page_error_level(4.0f) == 2u);
	CHECK((VSM::PAGE_ERROR_MASK & (VSM::PAGE_DEFER_MASK | VSM::PAGE_FLAG_HAS_DYNAMIC_PREV | VSM::PAGE_FLAG_HAS_DYNAMIC_CURR)) == 0u);

	LocalVector<uint32_t> table;
	table.resize(VSM::ENTRIES_PER_MAP);
	memset(table.ptr(), 0, table.size() * sizeof(uint32_t));
	LocalVector<VSM::PageRecord> pages;
	pages.resize(8);
	auto record_of = [&](uint32_t p_entry) -> VSM::PageRecord & {
		return pages[VSM::entry_page_y(table[p_entry]) * 4 + VSM::entry_page_x(table[p_entry])];
	};
	auto level_of = [&](uint32_t p_entry) {
		return (record_of(p_entry).pad & VSM::PAGE_ERROR_MASK) >> VSM::PAGE_ERROR_SHIFT;
	};
	uint32_t frame = 0;
	auto view = [&](uint32_t p_first, uint32_t p_count, uint32_t p_level, uint32_t p_budget = 0u) {
		LocalVector<uint32_t> requests;
		for (uint32_t i = 0; i < p_count; i++) {
			requests.push_back(p_first + i);
			table[p_first + i] |= VSM::ENTRY_REQUESTED;
		}
		const VSM::AllocationCounts counts = VSM::allocate_model(table.ptr(), table.size(), pages.ptr(), pages.size(), 4, requests.ptr(), requests.size(), ++frame, 30, 0, p_budget, nullptr, p_level);
		emit_requests(table, pages, 4, requests);
		return counts;
	};

	// Entries 0 to 3 are drawn at 1 texel, then 4 to 7 while the error is 4 texels: the older pages stay valid.
	CHECK(view(0, 4, 0).new_pages == 4u);
	VSM::AllocationCounts counts = view(0, 8, 2);
	CHECK(counts.new_pages == 4u);
	CHECK(counts.dirty_static == 4u);
	CHECK(level_of(3) == 0u);
	CHECK(level_of(4) == 2u);
	CHECK(view(0, 8, 2).dirty == 0u);

	// Back at 1 texel, the requested pages of those are drawn again, once, spread over PAGE_REFRESH_FRAMES frames.
	// Unrequested ones keep their depth.
	record_of(7).pad |= VSM::PAGE_FLAG_HAS_DYNAMIC_CURR;
	uint32_t refreshed = 0;
	for (uint32_t i = 0; i < VSM::PAGE_REFRESH_FRAMES; i++) {
		counts = view(0, 6, 0);
		CHECK(counts.dirty_static <= 1u);
		CHECK(counts.dirty_dynamic == 0u);
		CHECK(counts.evicted == 0u);
		CHECK(counts.cached == 2u);
		refreshed += counts.dirty_static;
	}
	CHECK(refreshed == 2u);
	CHECK(level_of(4) == 0u);
	CHECK(level_of(5) == 0u);
	CHECK(level_of(7) == 2u);
	CHECK((record_of(7).pad & VSM::PAGE_FLAG_HAS_DYNAMIC_PREV) != 0u);
	// The next step down refreshes the rest, to that step's error.
	refreshed = 0;
	for (uint32_t i = 0; i < VSM::PAGE_REFRESH_FRAMES; i++) {
		refreshed += view(4, 4, 1).dirty_static;
	}
	CHECK(refreshed == 2u);
	CHECK(level_of(6) == 1u);
	CHECK(level_of(7) == 1u);
	CHECK(level_of(4) == 0u);

	// A deferral budget spent on new pages holds the refresh back. The page's depth is still valid: it keeps its error
	// and its count, but not the dirty flag, so it stays cached while no view requests it.
	const uint32_t page_6 = VSM::entry_page_y(table[6]) * 4 + VSM::entry_page_x(table[6]);
	pages.resize(12); // Room for a new page.
	while (!VSM::page_refresh_due(page_6, frame + 1)) {
		view(6, 1, 1);
	}
	counts = view(6, 3, 0, 1); // Entries 6, 7 and the new 8.
	CHECK(counts.new_pages == 1u);
	CHECK(counts.dirty_static == 1u);
	CHECK(counts.deferred_static == 1u);
	CHECK(level_of(6) == 1u);
	CHECK((table[6] & VSM::ENTRY_DIRTY_STATIC) == 0u);
	CHECK((record_of(6).pad & VSM::PAGE_FLAG_ERROR_REFRESH) == 0u);
	CHECK(((record_of(6).pad & VSM::PAGE_DEFER_MASK) >> VSM::PAGE_DEFER_SHIFT) == 1u);
	counts = view(0, 1, 0, 1);
	CHECK(counts.evicted == 0u);
	CHECK((table[6] & VSM::ENTRY_ALLOCATED) != 0u);
	for (uint32_t i = 0; i < VSM::PAGE_REFRESH_FRAMES; i++) {
		view(6, 3, 0, 1);
	}
	CHECK(level_of(6) == 0u);
	CHECK(((record_of(6).pad & VSM::PAGE_DEFER_MASK) >> VSM::PAGE_DEFER_SHIFT) == 0u);
}

TEST_CASE("[VSM] Light property changes are noted per light, and the deferred budget setting clamps (#212)") {
	using namespace TestVSMCaching;
	TestVSMStorage storage;
	const RID sun = light_rid(7);
	REQUIRE(storage.directional_update(sun, Basis(), Vector3(), 100.0f) != VSM::MAP_NONE);
	VSM::LightProperties props;
	props.range = 10.0f;
	CHECK_FALSE(storage.note_light_properties(sun, props, true)); // The first note only records.
	CHECK_FALSE(storage.note_light_properties(sun, props, true));
	VSM::LightProperties changed = props;
	changed.range = 11.0f;
	CHECK(storage.note_light_properties(sun, changed, true));
	CHECK_FALSE(storage.note_light_properties(sun, changed, true));
	changed.transform.origin = Vector3(1, 0, 0);
	CHECK_FALSE(storage.note_light_properties(sun, changed, false)); // A directional light's position is not a property.
	CHECK(storage.note_light_properties(sun, changed, true));
	changed.spot_angle = 30.0f;
	CHECK(storage.note_light_properties(sun, changed, true));
	changed.area_size = Vector2(1, 2);
	CHECK(storage.note_light_properties(sun, changed, true));
	changed.caster_mask = 1u;
	CHECK(storage.note_light_properties(sun, changed, true));
	changed.reverse_cull = true;
	CHECK(storage.note_light_properties(sun, changed, true));
	CHECK_FALSE(storage.note_light_properties(light_rid(8), changed, true)); // A light without maps.

	ProjectSettings *settings = ProjectSettings::get_singleton();
	REQUIRE(settings != nullptr);
	const StringName name = VSM::SETTING_DEFERRED_INVALIDATION_BUDGET;
	const bool had = settings->has_setting(name);
	const Variant old_value = had ? settings->get_setting(name) : Variant(0);
	settings->set_setting(name, -5);
	CHECK(VSM::read_deferred_invalidation_budget() == 0u);
	settings->set_setting(name, 512);
	CHECK(VSM::read_deferred_invalidation_budget() == 512u);
	settings->set_setting(name, int64_t(1) << 40);
	CHECK(VSM::read_deferred_invalidation_budget() == VSM::POOL_MAX_PAGES);
	settings->set_setting(name, old_value);
}

TEST_CASE("[VSM] A sun turn scrolls the pages that leave each level's window and invalidates the rest (#212)") {
	using namespace TestVSMCaching;
	TestVSMStorage storage;
	const RID sun = light_rid(9);
	const Vector3 camera(0.07f, 0.0f, -3.0f);
	const uint32_t first = storage.directional_update(sun, Basis(), camera, 100.0f, true);
	REQUIRE(first != VSM::MAP_NONE);
	const uint32_t levels = storage.map_get(sun)->count;
	fill_light(storage, sun, 3);
	Vector2i old_origins[VSM::CLIPMAP_MAX_LEVELS];
	for (uint32_t level = 0; level < levels; level++) {
		old_origins[level] = storage.get_clipmap_origin(sun, level);
	}
	CHECK(storage.invalidated_maps.is_empty());
	CHECK(storage.scroll_calls == 0);

	// Turned: every level is invalidated (static layer; layer 1 only where it was used), and the levels whose
	// window moved also scroll the pages that left it, which are never deferred.
	storage.directional_update(sun, Basis(Vector3(0, 1, 0), 0.1f), camera, 100.0f, true);
	CHECK(storage.invalidated_maps.size() == levels);
	uint32_t moved_levels = 0;
	for (uint32_t level = 0; level < levels; level++) {
		CHECK(storage.invalidated_maps[level] == first + level);
		const VSM::ClipmapScroll scroll = VSM::clipmap_scroll(old_origins[level], storage.get_clipmap_origin(sun, level));
		moved_levels += scroll.any ? 1 : 0;
		uint32_t expected_scrolled = 0;
		for (uint32_t mip = 0; mip < VSM::MIP_COUNT; mip++) {
			const uint32_t pages = VSM::PAGES_PER_SIDE >> mip;
			for (uint32_t y = 0; y < pages; y++) {
				for (uint32_t x = 0; x < pages; x++) {
					expected_scrolled += VSM::clipmap_scroll_hits(scroll, mip, x, y) ? 1 : 0;
				}
			}
		}
		CHECK(count_flag(storage.table, first + level, VSM::ENTRY_SCROLLED) == expected_scrolled);
		CHECK(count_flag(storage.table, first + level, VSM::ENTRY_DIRTY_STATIC) == VSM::ENTRIES_PER_MAP);
	}
	CHECK(moved_levels > 0);
	CHECK(storage.scroll_calls == moved_levels);

	// Without p_invalidate_on_turn a turn scrolls every page of every level, as before #212.
	TestVSMStorage plain;
	plain.directional_update(sun, Basis(), camera, 100.0f);
	fill_light(plain, sun, 3);
	plain.directional_update(sun, Basis(Vector3(0, 1, 0), 0.1f), camera, 100.0f);
	CHECK(plain.invalidated_maps.is_empty());
	CHECK(plain.scroll_calls == levels);
	CHECK(count_flag(plain.table, plain.map_get(sun)->first, VSM::ENTRY_SCROLLED) == VSM::ENTRIES_PER_MAP);
}

TEST_CASE("[VSM] Freed maps drop their pending map invalidations; the other maps keep theirs (#212)") {
	LocalVector<VSM::PendingMapInvalidation> pending;
	const uint32_t maps[6] = { 3, 7, 8, 9, 12, 8 };
	for (uint32_t map : maps) {
		VSM::PendingMapInvalidation item;
		item.map = map;
		item.dirty_flags = VSM::ENTRY_DIRTY_STATIC;
		pending.push_back(item);
	}
	VSM::prune_map_invalidations(pending, 7, 3); // Maps 7, 8 and 9 were freed.
	REQUIRE(pending.size() == 2u);
	const bool kept_3_and_12 = (pending[0].map == 3u && pending[1].map == 12u) || (pending[0].map == 12u && pending[1].map == 3u);
	CHECK(kept_3_and_12);
	VSM::prune_map_invalidations(pending, 0, 0); // No map.
	CHECK(pending.size() == 2u);
	VSM::prune_map_invalidations(pending, 4, UINT32_MAX); // A range that would wrap past UINT32_MAX holds map 12, not map 3.
	REQUIRE(pending.size() == 1u);
	CHECK(pending[0].map == 3u);
	CHECK(pending[0].dirty_flags == uint32_t(VSM::ENTRY_DIRTY_STATIC));
}

namespace TestVSMCaching {

// RendererSceneRender::RenderVSMInvalidation's fields, which append_invalidation() and publish_invalidations() use.
struct TestInvalidation {
	AABB world_aabb;
	uint32_t layer_mask = 0;
	uint32_t dirty_flags = 0;
	float texel_limit = 3.4e38f;
};

TestInvalidation make_invalidation(float p_x, uint32_t p_layer_mask, uint32_t p_dirty_flags) {
	TestInvalidation event;
	event.world_aabb = AABB(Vector3(p_x, 0, 0), Vector3(1, 1, 1));
	event.layer_mask = p_layer_mask;
	event.dirty_flags = p_dirty_flags;
	return event;
}

} // namespace TestVSMCaching

TEST_CASE("[VSM] A scenario's invalidation list is capped by merging into its last boxes, and boxes no view applied stay published (#212)") {
	using namespace TestVSMCaching;
	const uint32_t cap = VSM::MAX_PENDING_INVALIDATIONS;
	LocalVector<TestInvalidation> list;
	for (uint32_t i = 0; i < cap; i++) {
		VSM::append_invalidation(list, make_invalidation(float(i), 1u, VSM::ENTRY_DIRTY_STATIC));
	}
	REQUIRE(list.size() == cap);
	const AABB last_before = list[cap - 1].world_aabb;
	VSM::append_invalidation(list, make_invalidation(-50.0f, 4u, VSM::ENTRY_DIRTY_STATIC));
	VSM::append_invalidation(list, make_invalidation(40000.0f, 2u, VSM::ENTRY_DIRTY_STATIC));
	CHECK(list.size() == cap);
	CHECK(list[cap - 1].world_aabb.encloses(last_before));
	CHECK(list[cap - 1].world_aabb.encloses(make_invalidation(-50.0f, 0, 0).world_aabb));
	CHECK(list[cap - 1].world_aabb.encloses(make_invalidation(40000.0f, 0, 0).world_aabb));
	CHECK(list[cap - 1].layer_mask == 7u);
	CHECK(list[cap - 1].dirty_flags == uint32_t(VSM::ENTRY_DIRTY_STATIC));
	CHECK(list[0].world_aabb == make_invalidation(0.0f, 0, 0).world_aabb); // The other boxes are untouched.
	CHECK(list[cap - 2].layer_mask == 1u);
	// Dynamic boxes and boxes with a texel limit get a box each: merged with either, the static pages of the limited
	// ones would all be redrawn.
	const AABB static_bounds = list[cap - 1].world_aabb;
	TestInvalidation limited = make_invalidation(7.0f, 1u, VSM::ENTRY_DIRTY_STATIC);
	for (float limit : { 0.5f, 0.25f, 2.0f }) {
		limited.texel_limit = limit;
		VSM::append_invalidation(list, limited);
		VSM::append_invalidation(list, make_invalidation(9.0f + limit, 1u, VSM::ENTRY_DIRTY_DYNAMIC));
	}
	REQUIRE(list.size() == cap + 2);
	CHECK(list[cap - 1].world_aabb == static_bounds);
	CHECK(list[cap].dirty_flags == uint32_t(VSM::ENTRY_DIRTY_STATIC));
	CHECK(list[cap].texel_limit == 2.0f); // It reaches every page one of its boxes does.
	CHECK(list[cap].world_aabb == limited.world_aabb);
	CHECK(list[cap + 1].dirty_flags == uint32_t(VSM::ENTRY_DIRTY_DYNAMIC));
	CHECK(list[cap + 1].texel_limit > 3.0e38f);
	CHECK(list[cap + 1].world_aabb.encloses(make_invalidation(9.25f, 0, 0).world_aabb));
	CHECK(list[cap + 1].world_aabb.encloses(make_invalidation(11.0f, 0, 0).world_aabb));

	// Publishing: the boxes written since the last publish replace the published ones once a view applied them, and
	// are added to them while no view has (a frame without a page-marking view of the scenario drops none).
	LocalVector<TestInvalidation> published;
	LocalVector<TestInvalidation> writing;
	writing.push_back(make_invalidation(1.0f, 1u, VSM::ENTRY_DIRTY_STATIC));
	writing.push_back(make_invalidation(2.0f, 1u, VSM::ENTRY_DIRTY_STATIC));
	VSM::publish_invalidations(published, writing, false);
	CHECK(published.size() == 2u);
	CHECK(writing.is_empty());
	writing.push_back(make_invalidation(3.0f, 2u, VSM::ENTRY_DIRTY_DYNAMIC));
	VSM::publish_invalidations(published, writing, false); // Not applied: kept, and the new box added.
	REQUIRE(published.size() == 3u);
	CHECK(published[0].world_aabb.position.x == 1.0f);
	CHECK(published[2].world_aabb.position.x == 3.0f);
	CHECK(published[2].dirty_flags == uint32_t(VSM::ENTRY_DIRTY_DYNAMIC));
	writing.push_back(make_invalidation(4.0f, 1u, VSM::ENTRY_DIRTY_STATIC));
	VSM::publish_invalidations(published, writing, true); // Applied: replaced.
	REQUIRE(published.size() == 1u);
	CHECK(published[0].world_aabb.position.x == 4.0f);
	VSM::publish_invalidations(published, writing, true); // Applied, and nothing new.
	CHECK(published.is_empty());

	// Boxes kept while no view applies them stay within the cap.
	published.push_back(make_invalidation(-1.0f, 1u, VSM::ENTRY_DIRTY_STATIC));
	for (uint32_t i = 0; i < cap + 10; i++) {
		writing.push_back(make_invalidation(float(i), 1u, VSM::ENTRY_DIRTY_STATIC));
	}
	VSM::publish_invalidations(published, writing, false);
	CHECK(published.size() == cap);
	CHECK(published[0].world_aabb.position.x == -1.0f);
	CHECK(published[cap - 1].world_aabb.encloses(make_invalidation(float(cap + 9), 0, 0).world_aabb));
	CHECK(writing.is_empty());
}

TEST_CASE("[VSM][NextGeo] Record bits 12-14 hold the cache mode and the resolved dynamic flag; each mode routes to its layer (#212)") {
	using namespace RendererRD;
	using VMS = RendererVirtualMeshStorage;
	static_assert(VMS::RECORD_VSM_CACHE_MODE_SHIFT == 12u);
	static_assert(VMS::RECORD_VSM_CACHE_MODE_MASK == (3u << 12));
	static_assert(VMS::RECORD_VSM_DYNAMIC == (1u << 14));
	static_assert((VMS::RECORD_VSM_DYNAMIC & VMS::RECORD_VSM_CACHE_MODE_MASK) == 0u);
	static_assert(((VMS::RECORD_RT_FAR | VMS::RECORD_RT_ALPHA_AS_OPAQUE | VMS::RECORD_RT_SKINNED | VMS::RECORD_RT_STATIC | VMS::RECORD_MOVED) & (VMS::RECORD_VSM_CACHE_MODE_MASK | VMS::RECORD_VSM_DYNAMIC)) == 0u);
	const RSE::ShadowCacheInvalidation modes[4] = { RSE::SHADOW_CACHE_INVALIDATION_AUTO, RSE::SHADOW_CACHE_INVALIDATION_ALWAYS, RSE::SHADOW_CACHE_INVALIDATION_RIGID, RSE::SHADOW_CACHE_INVALIDATION_STATIC };
	const uint32_t record_modes[4] = { VMS::RECORD_VSM_CACHE_AUTO, VMS::RECORD_VSM_CACHE_ALWAYS, VMS::RECORD_VSM_CACHE_RIGID, VMS::RECORD_VSM_CACHE_STATIC };
	for (uint32_t i = 0; i < 4; i++) {
		CHECK(((uint32_t(modes[i]) << VMS::RECORD_VSM_CACHE_MODE_SHIFT) & VMS::RECORD_VSM_CACHE_MODE_MASK) == record_modes[i]);
	}

	const uint32_t valid = VMS::RECORD_VALID | VMS::RECORD_VISIBLE;
	const uint32_t hook = NEXTGEO_VSM_CULL_FLAG_DYNAMIC_HOOK;
	// ALWAYS: layer 1 even when nothing about it is dynamic. RIGID and STATIC: layer 0 even when moved this
	// frame, skinned, with a vertex-offset bin or flagged dynamic.
	CHECK(nextgeo_vsm_instance_layer(valid | VMS::RECORD_VSM_CACHE_ALWAYS, false, hook, false) == 1u);
	const uint32_t everything = VMS::RECORD_RT_SKINNED | VMS::RECORD_VSM_DYNAMIC;
	CHECK(nextgeo_vsm_instance_layer(valid | VMS::RECORD_VSM_CACHE_RIGID | everything, true, hook, true) == 0u);
	CHECK(nextgeo_vsm_instance_layer(valid | VMS::RECORD_VSM_CACHE_STATIC | everything, true, hook, true) == 0u);
	// AUTO: RendererSceneCull's resolved dynamic flag (bit 14), a move this frame, skinning or a dynamic bin.
	CHECK(nextgeo_vsm_instance_layer(valid, false, hook, false) == 0u);
	CHECK(nextgeo_vsm_instance_layer(valid | VMS::RECORD_VSM_DYNAMIC, false, hook, false) == 1u);
	CHECK(nextgeo_vsm_instance_layer(valid, true, hook, false) == 1u);
	CHECK(nextgeo_vsm_instance_layer(valid | VMS::RECORD_RT_SKINNED, false, hook, false) == 1u);
	CHECK(nextgeo_vsm_instance_layer(valid, false, hook, true) == 1u);
	// Without the hook (#217's debug path) everything stays on layer 0, ALWAYS included.
	CHECK(nextgeo_vsm_instance_layer(valid | VMS::RECORD_VSM_CACHE_ALWAYS | VMS::RECORD_VSM_DYNAMIC, true, 0u, true) == 0u);
}

TEST_CASE("[VSM][SceneTree] shadow_cache_invalidation is bound and round-trips through GeometryInstance3D and RenderingServer (#212)") {
	const char *names[4] = { "AUTO", "ALWAYS", "RIGID", "STATIC" };
	List<StringName> constants;
	ClassDB::get_enum_constants("RenderingServer", "ShadowCacheInvalidation", &constants);
	CHECK(constants.size() == 4);
	List<StringName> node_constants;
	ClassDB::get_enum_constants("GeometryInstance3D", "ShadowCacheInvalidation", &node_constants);
	CHECK(node_constants.size() == 4);
	RenderingServer *rs = RenderingServer::get_singleton();
	REQUIRE(rs != nullptr);
	// A MeshInstance3D made through ClassDB: its header would declare a global Shader that another test's
	// alias shadows.
	GeometryInstance3D *node = Object::cast_to<GeometryInstance3D>(ClassDB::instantiate("MeshInstance3D"));
	REQUIRE(node != nullptr);
	CHECK(node->get_shadow_cache_invalidation() == GeometryInstance3D::SHADOW_CACHE_INVALIDATION_AUTO);
	CHECK(int(node->get("shadow_cache_invalidation")) == 0);
	for (uint32_t mode = 0; mode < 4; mode++) {
		const String name = String("SHADOW_CACHE_INVALIDATION_") + names[mode];
		bool valid = false;
		CHECK(ClassDB::get_integer_constant("RenderingServer", name, &valid) == int64_t(mode));
		CHECK(valid);
		CHECK(ClassDB::get_integer_constant_enum("RenderingServer", name) == StringName("ShadowCacheInvalidation"));
		valid = false;
		CHECK(ClassDB::get_integer_constant("GeometryInstance3D", name, &valid) == int64_t(mode));
		CHECK(valid);
		Callable::CallError error;
		const Variant instance = node->get_instance();
		const Variant value = int64_t(mode);
		const Variant *args[2] = { &instance, &value };
		rs->callp("instance_geometry_set_shadow_cache_invalidation", args, 2, error);
		CHECK(error.error == Callable::CallError::CALL_OK);
		node->set("shadow_cache_invalidation", int64_t(mode));
		CHECK(int(node->get_shadow_cache_invalidation()) == int(mode));
		CHECK(int(node->get("shadow_cache_invalidation")) == int(mode));
	}
	memdelete(node);
}

TEST_CASE("[VSM] Translucent quality setting default, clamping and coarse-miss defines (#215)") {
	using VSM = RendererVirtualShadowMapStorage;
	CHECK(VSM::DEFAULT_TRANSLUCENT_QUALITY == VSM::TRANSLUCENT_QUALITY_COARSE);
	CHECK(uint32_t(VSM::TRANSLUCENT_QUALITY_COARSE) == 0u);
	CHECK(uint32_t(VSM::TRANSLUCENT_QUALITY_SMRT) == 1u);
	CHECK(VSM::clamp_translucent_quality(-1) == VSM::TRANSLUCENT_QUALITY_COARSE);
	CHECK(VSM::clamp_translucent_quality(0) == VSM::TRANSLUCENT_QUALITY_COARSE);
	CHECK(VSM::clamp_translucent_quality(1) == VSM::TRANSLUCENT_QUALITY_SMRT);
	CHECK(VSM::clamp_translucent_quality(2) == VSM::TRANSLUCENT_QUALITY_COARSE);
	CHECK(VSM::clamp_translucent_quality(999) == VSM::TRANSLUCENT_QUALITY_COARSE);

	ProjectSettings *settings = ProjectSettings::get_singleton();
	if (settings != nullptr) {
		const StringName key = VSM::SETTING_TRANSLUCENT_QUALITY;
		const bool had_key = settings->has_setting(key);
		const Variant previous = had_key ? settings->get_setting(key) : Variant();
		CHECK(VSM::read_translucent_quality() == VSM::TRANSLUCENT_QUALITY_COARSE);
		settings->set_setting(key, int64_t(VSM::TRANSLUCENT_QUALITY_SMRT));
		CHECK(VSM::read_translucent_quality() == VSM::TRANSLUCENT_QUALITY_SMRT);
		settings->set_setting(key, int64_t(7));
		CHECK(VSM::read_translucent_quality() == VSM::TRANSLUCENT_QUALITY_COARSE);
		if (had_key) {
			settings->set_setting(key, previous);
		} else {
			settings->set_setting(key, Variant());
		}
	}

	const String defines = VSM::get_glsl_defines();
	CHECK(defines.contains("#define VSM_COARSE_MISS_FOG_TOTAL 0u"));
	CHECK(defines.contains("#define VSM_COARSE_MISS_TRANSLUCENT_TOTAL 1u"));
	CHECK(defines.contains("#define VSM_COARSE_MISS_FOG_VIEW 2u"));
	CHECK(defines.contains("#define VSM_COARSE_MISS_TRANSLUCENT_VIEW 3u"));
	CHECK(defines.contains("#define VSM_COARSE_MISS_SINK 4u"));
}

TEST_CASE("[VSM] Directional coarse lookups for fog and translucency and missing-coarse-page counter (#215)") {
	using namespace TestVirtualShadowMapProjection;
	const uint32_t count = 4;
	ProjectionScene scene;
	scene.slab_half = 1.0f;
	scene.slab_height = 1.0f;
	scene.set_maps(sun_levels(count));
	// Allocate ONLY the always-resident coarse mips (CLIPMAP_RESIDENT_MIP .. MIP_COUNT - 1) on every level.
	for (uint32_t level = 0; level < count; level++) {
		for (uint32_t mip = VSM::CLIPMAP_RESIDENT_MIP; mip < VSM::MIP_COUNT; mip++) {
			scene.allocate(level, mip);
		}
	}
	scene.fill();

	const VSM::ProjectionInput in = scene.input();
	const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count) | VSM::LIGHT_FLAGS_SAMPLE;
	const Vector3 up(0, 1, 0);
	const float inv_fog_fade = 10.0f;
	uint32_t misses = 0;

	// Volumetric fog directional coarse lookup: exponential fade using stored - receiver_depth.
	// Slab top is at y = 1.0 (depth = -1.0); ground is y = 0.0 (depth = 0.0), so stored - receiver = -1.0.
	CHECK(VSM::fog_shadow_coarse_directional(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), 5.0f, inv_fog_fade, &misses) == doctest::Approx(std::exp(-1.0f * inv_fog_fade)).epsilon(1e-3));
	// Halfway below the slab (y = 0.8): stored - receiver = -0.2 -> exp(-2.0).
	CHECK(VSM::fog_shadow_coarse_directional(in, 0, flags, Vector3(0.0f, 0.8f, 0.0f), 5.0f, inv_fog_fade, &misses) == doctest::Approx(std::exp(-0.2f * inv_fog_fade)).epsilon(1e-3));
	// Above the slab and outside its footprint: lit (1.0).
	CHECK(VSM::fog_shadow_coarse_directional(in, 0, flags, Vector3(0.0f, 1.5f, 0.0f), 5.0f, inv_fog_fade, &misses) == doctest::Approx(1.0f));
	CHECK(VSM::fog_shadow_coarse_directional(in, 0, flags, Vector3(2.0f, 0.0f, 0.0f), 5.0f, inv_fog_fade, &misses) == doctest::Approx(1.0f));
	CHECK(misses == 0u);

	// Forward transparent directional coarse lookup: shadowed under slab, lit outside and on slab top.
	CHECK(VSM::shadow_coarse_directional(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), up, 5.0f, &misses) == doctest::Approx(0.0f));
	CHECK(VSM::shadow_coarse_directional(in, 0, flags, Vector3(2.0f, 0.0f, 0.0f), up, 5.0f, &misses) == doctest::Approx(1.0f));
	CHECK(VSM::shadow_coarse_directional(in, 0, flags, Vector3(0.0f, 1.0f, 0.0f), up, 5.0f, &misses) == doctest::Approx(1.0f));
	CHECK(misses == 0u);

	// Last clipmap level far strip: shift the last level's origin so its far edge falls outside mip 4's window
	// (only in-window at mip < CLIPMAP_RESIDENT_MIP).
	{
		ProjectionScene far_scene;
		far_scene.slab_half = 40.0f;
		far_scene.slab_height = 2.0f;
		const Vector2i far_origin(-33, -33); // -33 mod 16 == 15 -> mip 4 window covers window pages [0, 49).
		LocalVector<VSM::MapData> far_maps;
		far_maps.push_back(VSM::map_data_clipmap(down_sun(), 0, far_origin, 100.0f));
		far_scene.set_maps(far_maps);
		// Window page 60 has (15 + 60) >= 64 -> outside mip 4 (and mip 3), inside mip 2.
		const float far_x = float((far_origin.x + 60) * int32_t(VSM::PAGE_SIZE) + 32) * std::ldexp(1.0f, VSM::CLIPMAP_TEXEL0_EXPONENT);
		const Vector3 far_pt(far_x, 0.0f, far_x);
		const Vector2i texel0 = VSM::clipmap_texel0(far_scene.maps[0], far_pt);
		REQUIRE(VSM::clipmap_in_window(far_origin, texel0, 0));
		REQUIRE_FALSE(VSM::clipmap_in_window(far_origin, texel0, VSM::CLIPMAP_RESIDENT_MIP));
		uint32_t resident = 0;
		while (resident + 1 < VSM::CLIPMAP_RESIDENT_MIP && VSM::clipmap_in_window(far_origin, texel0, resident + 1)) {
			resident++;
		}
		// Unmapped far strip inside domain -> returns 1.0 and increments missing-coarse-page counter.
		uint32_t far_misses = 0;
		CHECK(VSM::fog_shadow_coarse_directional(far_scene.input(), 0, VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, 1), far_pt, 10.0f, inv_fog_fade, &far_misses) == doctest::Approx(1.0f));
		CHECK(far_misses == 1u);
		// Allocate the far-strip resident mip -> finds it, shadows, and records 0 new misses.
		far_scene.allocate(0, resident);
		far_scene.fill();
		uint32_t found_level = 99;
		bool in_domain = false;
		const VSM::LookupResult far_lookup = VSM::clipmap_coarse_sample_level(far_scene.table.ptr(), 1, far_scene.maps.ptr(), 0, 1, texel0, found_level, in_domain);
		CHECK(far_lookup.valid);
		CHECK(in_domain);
		CHECK(found_level == 0u);
		CHECK(far_lookup.mip == resident);
		CHECK(VSM::shadow_coarse_directional(far_scene.input(), 0, VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, 1), far_pt, up, 10.0f, &far_misses) == doctest::Approx(0.0f));
		CHECK(far_misses == 1u);
	}

	// Empty page table: misses inside domain increment counter and return 1.0; points past max_distance or
	// outside all clipmap levels return 1.0 without incrementing the counter.
	for (uint32_t &entry : scene.table) {
		entry = 0u;
	}
	uint32_t empty_misses = 0;
	CHECK(VSM::fog_shadow_coarse_directional(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), 5.0f, inv_fog_fade, &empty_misses) == doctest::Approx(1.0f));
	CHECK(empty_misses == 1u);
	CHECK(VSM::shadow_coarse_directional(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), up, 5.0f, &empty_misses) == doctest::Approx(1.0f));
	CHECK(empty_misses == 2u);
	// Past max_distance (1000.0): no miss increment.
	CHECK(VSM::fog_shadow_coarse_directional(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), 1500.0f, inv_fog_fade, &empty_misses) == doctest::Approx(1.0f));
	CHECK(VSM::shadow_coarse_directional(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), up, 1500.0f, &empty_misses) == doctest::Approx(1.0f));
	CHECK(empty_misses == 2u);
	// Outside every clipmap level's window (level 3 extent is 32 m): no miss increment.
	CHECK(VSM::fog_shadow_coarse_directional(in, 0, flags, Vector3(500.0f, 0.0f, 500.0f), 5.0f, inv_fog_fade, &empty_misses) == doctest::Approx(1.0f));
	CHECK(VSM::shadow_coarse_directional(in, 0, flags, Vector3(500.0f, 0.0f, 500.0f), up, 5.0f, &empty_misses) == doctest::Approx(1.0f));
	CHECK(empty_misses == 2u);
}

TEST_CASE("[VSM] Local (spot, omni, area) coarse lookups for fog and translucency and missing-coarse-page counter (#215)") {
	using namespace TestVirtualShadowMapProjection;
	const float inv_fog_fade = 10.0f;
	const Vector3 up(0, 1, 0);
	const Transform3D spot_xform(Basis::looking_at(Vector3(0, -1, 0), Vector3(0, 0, -1)), Vector3(0, 4.0f, 0));

	// Spot light: allocate coarse mips (COARSE_FIRST_MIP and root MIP_COUNT - 1) only.
	{
		ProjectionScene scene;
		scene.light_position = spot_xform.origin;
		scene.slab_half = 1.0f;
		scene.slab_height = 1.0f;
		LocalVector<VSM::MapData> maps;
		maps.push_back(VSM::map_data_face(VSM::MAP_KIND_SPOT, 0, spot_xform, 12.0f, 45.0f));
		scene.set_maps(maps);
		for (uint32_t mip = VSM::COARSE_FIRST_MIP; mip < VSM::MIP_COUNT; mip++) {
			scene.allocate(0, mip);
		}
		scene.fill();

		const VSM::ProjectionInput in = scene.input();
		const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_SPOT, 1) | VSM::LIGHT_FLAGS_SAMPLE;
		uint32_t misses = 0;

		// Light at y=4, slab at y=1 (stored w=3.0), receiver at y=0 (w=4.0) -> stored - w = -1.0.
		CHECK(VSM::fog_shadow_coarse_local(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), inv_fog_fade, &misses) == doctest::Approx(std::exp(-1.0f * inv_fog_fade)).epsilon(1e-3));
		CHECK(VSM::fog_shadow_coarse_local(in, 0, flags, Vector3(0.0f, 0.8f, 0.0f), inv_fog_fade, &misses) == doctest::Approx(std::exp(-0.2f * inv_fog_fade)).epsilon(1e-3));
		CHECK(VSM::fog_shadow_coarse_local(in, 0, flags, Vector3(2.2f, 0.0f, 0.0f), inv_fog_fade, &misses) == doctest::Approx(1.0f));
		CHECK(VSM::shadow_coarse_local(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), up, scene.light_position, &misses) == doctest::Approx(0.0f));
		CHECK(VSM::shadow_coarse_local(in, 0, flags, Vector3(2.2f, 0.0f, 0.0f), up, scene.light_position, &misses) == doctest::Approx(1.0f));
		CHECK(VSM::shadow_coarse_local(in, 0, flags, Vector3(0.0f, 1.0f, 0.0f), up, scene.light_position, &misses) == doctest::Approx(1.0f));
		CHECK(misses == 0u);

		// Evict COARSE_FIRST_MIP leaving only the always-resident root mip (MIP_COUNT - 1): fallback stays valid with 0 misses.
		const uint32_t side = VSM::PAGES_PER_SIDE >> VSM::COARSE_FIRST_MIP;
		for (uint32_t y = 0; y < side; y++) {
			for (uint32_t x = 0; x < side; x++) {
				scene.table[VSM::entry_index(0, VSM::COARSE_FIRST_MIP, x, y)] = 0u;
			}
		}
		CHECK(VSM::fog_shadow_coarse_local(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), inv_fog_fade, &misses) < 0.01f);
		CHECK(VSM::shadow_coarse_local(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), up, scene.light_position, &misses) == doctest::Approx(0.0f));
		CHECK(VSM::shadow_coarse_local(in, 0, flags, Vector3(0.0f, 1.0f, 0.0f), up, scene.light_position, &misses) == doctest::Approx(1.0f));
		CHECK(misses == 0u);

		// Evict root mip too -> inside face returns 1.0 and increments missing-coarse-page counter; outside cone does not.
		scene.table[VSM::entry_index(0, VSM::MIP_COUNT - 1, 0, 0)] = 0u;
		CHECK(VSM::fog_shadow_coarse_local(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), inv_fog_fade, &misses) == doctest::Approx(1.0f));
		CHECK(misses == 1u);
		CHECK(VSM::shadow_coarse_local(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), up, scene.light_position, &misses) == doctest::Approx(1.0f));
		CHECK(misses == 2u);
		// Outside the 45-degree spot cone or behind the light: MAP_NONE -> 1.0 with no miss increment.
		CHECK(VSM::fog_shadow_coarse_local(in, 0, flags, Vector3(10.0f, 0.0f, 0.0f), inv_fog_fade, &misses) == doctest::Approx(1.0f));
		CHECK(VSM::shadow_coarse_local(in, 0, flags, Vector3(0.0f, 6.0f, 0.0f), up, scene.light_position, &misses) == doctest::Approx(1.0f));
		CHECK(misses == 2u);
	}

	// Omni (6 faces) and Area (5 front-hemisphere faces) coarse lookups.
	for (VSM::MapKind kind : { VSM::MAP_KIND_OMNI, VSM::MAP_KIND_AREA }) {
		const uint32_t face_count = VSM::map_kind_map_count(kind, 1);
		ProjectionScene scene;
		scene.light_position = spot_xform.origin;
		scene.slab_half = 1.0f;
		scene.slab_height = 1.0f;
		LocalVector<VSM::MapData> maps;
		for (uint32_t face = 0; face < face_count; face++) {
			maps.push_back(VSM::map_data_face(kind, face, spot_xform, 12.0f, 45.0f));
		}
		scene.set_maps(maps);
		for (uint32_t face = 0; face < face_count; face++) {
			scene.allocate(face, VSM::MIP_COUNT - 1);
		}
		scene.fill();

		const VSM::ProjectionInput in = scene.input();
		const uint32_t flags = VSM::light_flags(kind, face_count) | VSM::LIGHT_FLAGS_SAMPLE;
		uint32_t misses = 0;
		CHECK(VSM::fog_shadow_coarse_local(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), inv_fog_fade, &misses) < 0.01f);
		CHECK(VSM::fog_shadow_coarse_local(in, 0, flags, Vector3(2.2f, 0.0f, 0.0f), inv_fog_fade, &misses) == doctest::Approx(1.0f));
		CHECK(VSM::shadow_coarse_local(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), up, scene.light_position, &misses) == doctest::Approx(0.0f));
		CHECK(VSM::shadow_coarse_local(in, 0, flags, Vector3(2.2f, 0.0f, 0.0f), up, scene.light_position, &misses) == doctest::Approx(1.0f));
		CHECK(misses == 0u);
		if (kind == VSM::MAP_KIND_AREA) {
			// Behind the area light's front hemisphere: MAP_NONE -> lit with 0 misses even on an empty table.
			for (uint32_t &entry : scene.table) {
				entry = 0u;
			}
			CHECK(VSM::fog_shadow_coarse_local(in, 0, flags, Vector3(0.0f, 8.0f, 0.0f), inv_fog_fade, &misses) == doctest::Approx(1.0f));
			CHECK(misses == 0u);
		}
	}
}

TEST_CASE("[VSM] Resident-mip-first resolution scales bias and SMRT reach to coarse pages (#215)") {
	using namespace TestVirtualShadowMapProjection;
	const Vector3 up(0, 1, 0);

	// Directional light with fine mips 0..3 unmapped and only coarse mip 4 resident, small footprint requesting mip 0.
	{
		const uint32_t count = 4;
		ProjectionScene scene;
		scene.slab_half = 1.0f;
		scene.slab_height = 1.0f;
		scene.set_maps(sun_levels(count));
		for (uint32_t level = 0; level < count; level++) {
			scene.allocate(level, VSM::CLIPMAP_RESIDENT_MIP);
		}
		scene.fill();

		VSM::ProjectionInput in = scene.input();
		in.footprint = 0.001f; // Requests fine mip 0, which is unmapped -> resolves to coarse mip 4 first.
		in.rays = 8;
		in.steps = 6;
		const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count);
		const float tan_half = VSM::directional_tan_half_angle(1.0f - Math::cos(Math::deg_to_rad(1.0f)));
		CHECK(VSM::shadow_directional(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), up, tan_half) < 0.05f);
		CHECK(VSM::shadow_directional(in, 0, flags, Vector3(2.2f, 0.0f, 0.0f), up, tan_half) > 0.95f);
		CHECK(VSM::shadow_directional(in, 0, flags, Vector3(0.0f, 1.0f, 0.0f), up, tan_half) > 0.95f);
		// Hard tap (rays = 0) also resolves to coarse mip 4 cleanly.
		in.rays = 0;
		CHECK(VSM::shadow_directional(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), up, 0.0f) == doctest::Approx(0.0f));
		CHECK(VSM::shadow_directional(in, 0, flags, Vector3(0.0f, 1.0f, 0.0f), up, 0.0f) == doctest::Approx(1.0f));
	}

	// Local spot light with fine mips 0..5 unmapped and only root mip 6 resident.
	{
		const Transform3D spot_xform(Basis::looking_at(Vector3(0, -1, 0), Vector3(0, 0, -1)), Vector3(0, 4.0f, 0));
		ProjectionScene scene;
		scene.light_position = spot_xform.origin;
		scene.slab_half = 1.0f;
		scene.slab_height = 1.0f;
		LocalVector<VSM::MapData> maps;
		maps.push_back(VSM::map_data_face(VSM::MAP_KIND_SPOT, 0, spot_xform, 12.0f, 45.0f));
		scene.set_maps(maps);
		scene.allocate(0, VSM::MIP_COUNT - 1);
		scene.fill();

		VSM::ProjectionInput in = scene.input();
		in.footprint = 0.001f; // Requests fine mip 0 -> resolves to resident root mip 6 first.
		in.rays = 8;
		in.steps = 6;
		const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_SPOT, 1);
		CHECK(VSM::shadow_local(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), up, scene.light_position, 0.05f) < 0.05f);
		CHECK(VSM::shadow_local(in, 0, flags, Vector3(2.2f, 0.0f, 0.0f), up, scene.light_position, 0.05f) > 0.95f);
		CHECK(VSM::shadow_local(in, 0, flags, Vector3(0.0f, 1.0f, 0.0f), up, scene.light_position, 0.05f) > 0.95f);
	}
}

TEST_CASE("[VSM] Local light map kinds, projections and 256+ local lights bypassing MAX_UPDATE_SHADOWS (#216)") {
	using VSM = RendererVirtualShadowMapStorage;

	// Map counts per local kind: Spot 1, Omni 6 cube faces, Area 5 front-hemisphere faces.
	CHECK(VSM::map_kind_map_count(VSM::MAP_KIND_SPOT, 1) == 1u);
	CHECK(VSM::map_kind_map_count(VSM::MAP_KIND_OMNI, 1) == 6u);
	CHECK(VSM::map_kind_map_count(VSM::MAP_KIND_AREA, 1) == 5u);

	const Transform3D xform(Basis(), Vector3(2.0f, 3.0f, -1.0f));

	// Spot: 1 perspective map along -Z.
	{
		const VSM::MapData spot_map = VSM::map_data_face(VSM::MAP_KIND_SPOT, 0, xform, 12.0f, 45.0f);
		CHECK(spot_map.kind == VSM::MAP_KIND_SPOT);
		CHECK(spot_map.max_distance == doctest::Approx(12.0f));
		float w = 0.0f;
		uint32_t tx = 0;
		uint32_t ty = 0;
		CHECK(VSM::face_texel(spot_map, xform.origin + Vector3(0, 0, -4.0f), w, tx, ty));
		CHECK(w == doctest::Approx(4.0f));
		CHECK(tx == VSM::VIRTUAL_SIZE / 2u);
		CHECK(ty == VSM::VIRTUAL_SIZE / 2u);
		CHECK_FALSE(VSM::face_texel(spot_map, xform.origin + Vector3(0, 0, 4.0f), w, tx, ty));
	}

	// Omni: 6 cube faces covering all 6 cardinal directions.
	{
		VSM::MapData omni_maps[6];
		for (uint32_t f = 0; f < 6; f++) {
			omni_maps[f] = VSM::map_data_face(VSM::MAP_KIND_OMNI, f, xform, 10.0f, 45.0f);
			CHECK(omni_maps[f].kind == VSM::MAP_KIND_OMNI);
			CHECK(omni_maps[f].index == f);
		}
		const uint32_t omni_flags = VSM::light_flags(VSM::MAP_KIND_OMNI, 6);
		const Vector3 dirs[6] = { Vector3(1, 0, 0), Vector3(-1, 0, 0), Vector3(0, 1, 0), Vector3(0, -1, 0), Vector3(0, 0, 1), Vector3(0, 0, -1) };
		for (uint32_t f = 0; f < 6; f++) {
			float w = 0.0f;
			const uint32_t selected = VSM::face_projection_select(omni_maps, 6, 0, omni_flags, xform.origin + dirs[f] * 3.0f, w);
			CHECK(selected == f);
			CHECK(w == doctest::Approx(3.0f));
		}
	}

	// Area: 5 front-hemisphere faces (+X, -X, +Y, -Y, -Z), excluding back hemisphere (+Z), and supporting
	// area reach (range + half diagonal).
	{
		const Vector2 area_size(2.0f, 2.0f);
		const float range = 8.0f;
		const float reach = range + float(area_size.length()) * 0.5f;
		VSM::MapData area_maps[5];
		for (uint32_t f = 0; f < 5; f++) {
			area_maps[f] = VSM::map_data_face(VSM::MAP_KIND_AREA, f, xform, reach, 45.0f);
			CHECK(area_maps[f].kind == VSM::MAP_KIND_AREA);
			CHECK(area_maps[f].max_distance == doctest::Approx(reach));
		}
		const uint32_t area_flags = VSM::light_flags(VSM::MAP_KIND_AREA, 5);
		const Vector3 front_dirs[5] = {
			Vector3(3.0f, 0.0f, -0.5f),
			Vector3(-3.0f, 0.0f, -0.5f),
			Vector3(0.0f, 3.0f, -0.5f),
			Vector3(0.0f, -3.0f, -0.5f),
			Vector3(0.0f, 0.0f, -3.0f),
		};
		for (uint32_t f = 0; f < 5; f++) {
			float w = 0.0f;
			CHECK(VSM::face_projection_select(area_maps, 5, 0, area_flags, xform.origin + front_dirs[f], w) == f);
		}
		// Strictly behind the area light (+Z): none of the 5 front-hemisphere faces hold it.
		float back_w = 0.0f;
		CHECK(VSM::face_projection_select(area_maps, 5, 0, area_flags, xform.origin + Vector3(0.0f, 0.0f, 4.0f), back_w) == VSM::MAP_NONE);
	}

	// 256 mixed Spot/Omni/Area lights (86 + 85 + 85 = 1021 maps) and >512 local lights bypass the 88-slot
	// positional atlas and MAX_UPDATE_SHADOWS = 512 with zero allocation failures.
	{
		TestVSMStorage storage;
		storage.set_frame(1);
		uint32_t expected_maps = 0;
		for (uint32_t i = 0; i < 256; i++) {
			const VSM::MapKind kind = (i % 3u == 0u) ? VSM::MAP_KIND_SPOT : ((i % 3u == 1u) ? VSM::MAP_KIND_OMNI : VSM::MAP_KIND_AREA);
			const uint32_t need = VSM::map_kind_map_count(kind, 1);
			CHECK(storage.can_allocate_maps(need));
			const uint32_t first = storage.map_allocate(light_rid(1000 + i), kind);
			CHECK(first != VSM::MAP_NONE);
			const VSM::MapRange *range = storage.map_get(light_rid(1000 + i));
			REQUIRE(range != nullptr);
			CHECK(range->first == first);
			CHECK(range->count == need);
			CHECK(range->kind == kind);
			expected_maps += need;
		}
		CHECK(storage.get_light_count() == 256u);
		CHECK(storage.get_allocated_map_count() == expected_maps);
		CHECK(expected_maps == 86u * 1u + 85u * 6u + 85u * 5u);
		CHECK(storage.get_failed_allocation_count() == 0u);

		// Push beyond MAX_UPDATE_SHADOWS (512) with 300 additional mixed local lights (556 total).
		for (uint32_t i = 256; i < 556; i++) {
			const VSM::MapKind kind = (i % 3u == 0u) ? VSM::MAP_KIND_SPOT : ((i % 3u == 1u) ? VSM::MAP_KIND_OMNI : VSM::MAP_KIND_AREA);
			const uint32_t need = VSM::map_kind_map_count(kind, 1);
			CHECK(storage.can_allocate_maps(need));
			CHECK(storage.map_allocate(light_rid(1000 + i), kind) != VSM::MAP_NONE);
		}
		CHECK(storage.get_light_count() == 556u);
		CHECK(storage.get_failed_allocation_count() == 0u);
	}

	// can_allocate_maps() returns false when TABLE_MAX_MAPS is full of active lights and true once stale.
	{
		TestVSMStorage storage;
		storage.set_frame(1);
		uint64_t next_id = 1;
		while (storage.get_allocated_map_count() + 6u <= VSM::TABLE_MAX_MAPS) {
			CHECK(storage.map_allocate(light_rid(next_id++), VSM::MAP_KIND_OMNI) != VSM::MAP_NONE);
		}
		// Remaining tail < 6 maps -> cannot fit another 6-map omni light in the same frame.
		CHECK_FALSE(storage.can_allocate_maps(6u));
		// After MAP_EVICT_AFTER_FRAMES frames, stale lights can be evicted so can_allocate_maps(6) is true.
		storage.set_frame(1 + VSM::MAP_EVICT_AFTER_FRAMES);
		CHECK(storage.can_allocate_maps(6u));
	}
}

TEST_CASE("[VSM] Per-light shadow_resolution_bias packing, clamping and mip selection (#216)") {
	using VSM = RendererVirtualShadowMapStorage;

	// Clamping including non-finite values.
	CHECK(VSM::clamp_resolution_bias(-10.0f) == doctest::Approx(VSM::RESOLUTION_BIAS_MIN));
	CHECK(VSM::clamp_resolution_bias(10.0f) == doctest::Approx(VSM::RESOLUTION_BIAS_MAX));
	CHECK(VSM::clamp_resolution_bias(-float(Math::INF)) == doctest::Approx(VSM::RESOLUTION_BIAS_MIN));
	CHECK(VSM::clamp_resolution_bias(float(Math::INF)) == doctest::Approx(VSM::RESOLUTION_BIAS_MAX));
	CHECK(VSM::clamp_resolution_bias(std::nanf("")) == doctest::Approx(0.0f));
	CHECK(VSM::clamp_resolution_bias(0.0f) == doctest::Approx(0.0f));
	CHECK(VSM::clamp_resolution_bias(-1.5f) == doctest::Approx(-1.5f));
	CHECK(VSM::clamp_resolution_bias(2.75f) == doctest::Approx(2.75f));

	// Zero bias encodes to 0 so legacy vsm_flags are completely unchanged.
	CHECK(VSM::pack_resolution_bias(0.0f) == 0u);
	CHECK(VSM::unpack_resolution_bias(0u) == doctest::Approx(0.0f));

	// Round-trip every 1/16 step across [-2.0, +4.0] alongside all other vsm_flags bits.
	const uint32_t base_flags = VSM::light_flags(VSM::MAP_KIND_OMNI, 6) | VSM::LIGHT_FLAGS_SAMPLE | VSM::LIGHT_FLAGS_DISTANT_COARSE | VSM::df_pack_flags(5, true);
	for (int32_t q = -32; q <= 64; q++) {
		const float bias = float(q) / VSM::RESOLUTION_BIAS_SCALE;
		const uint32_t packed = base_flags | VSM::pack_resolution_bias(bias);
		CHECK(VSM::unpack_resolution_bias(packed) == doctest::Approx(bias));
		CHECK(VSM::light_map(120, packed, 3) == 123u);
		CHECK(VSM::light_map(120, packed, 6) == VSM::MAP_NONE);
		CHECK(VSM::df_layer(packed) == 5u);
		CHECK((packed & VSM::LIGHT_FLAGS_SAMPLE) != 0u);
		CHECK((packed & VSM::LIGHT_FLAGS_DISTANT_COARSE) != 0u);
	}

	// resolution_bias_parts(): exact integer floor and [1, 2) footprint scale.
	{
		int32_t ib = 0;
		float scale = 0.0f;
		VSM::resolution_bias_parts(VSM::pack_resolution_bias(0.0f), ib, scale);
		CHECK(ib == 0);
		CHECK(scale == 1.0f);

		VSM::resolution_bias_parts(VSM::pack_resolution_bias(-2.0f), ib, scale);
		CHECK(ib == -2);
		CHECK(scale == 1.0f);

		VSM::resolution_bias_parts(VSM::pack_resolution_bias(-0.5f), ib, scale);
		CHECK(ib == -1);
		CHECK(scale == doctest::Approx(std::sqrt(2.0f)));

		VSM::resolution_bias_parts(VSM::pack_resolution_bias(0.5f), ib, scale);
		CHECK(ib == 0);
		CHECK(scale == doctest::Approx(std::sqrt(2.0f)));

		VSM::resolution_bias_parts(VSM::pack_resolution_bias(3.25f), ib, scale);
		CHECK(ib == 3);
		CHECK(scale == doctest::Approx(std::exp2(0.25f)));
	}

	// mark_local_point() shifts requested mip monotonically with shadow_resolution_bias.
	{
		const Transform3D spot_xform(Basis::looking_at(Vector3(0, -1, 0), Vector3(0, 0, -1)), Vector3(0, 4.0f, 0));
		const VSM::MapData map = VSM::map_data_face(VSM::MAP_KIND_SPOT, 0, spot_xform, 12.0f, 45.0f);
		const Vector3 world(0.0f, 0.0f, 0.0f);
		// Pick a footprint equal to 4.5x mip-0 texel at w=4 so bias=0 selects mip 2 cleanly.
		const float footprint = map.texel_scale * 4.0f * 4.5f;
		auto requested_mip = [&](float p_bias) -> uint32_t {
			VSM::MarkLight light;
			light.kind = VSM::MAP_KIND_SPOT;
			light.map_base = 0;
			light.flags = VSM::light_flags(VSM::MAP_KIND_SPOT, 1) | VSM::pack_resolution_bias(p_bias);
			LocalVector<uint64_t> reqs;
			VSM::mark_local_point(&map, 1, nullptr, light, world, footprint, 0, false, false, reqs);
			REQUIRE(reqs.size() == 1u);
			const uint32_t local_idx = uint32_t(reqs[0]) % VSM::ENTRIES_PER_MAP;
			for (uint32_t m = 0; m < VSM::MIP_COUNT; m++) {
				if (local_idx < VSM::mip_entry_offset(m + 1)) {
					return m;
				}
			}
			return VSM::MIP_COUNT;
		};
		CHECK(requested_mip(-2.0f) == 0u);
		CHECK(requested_mip(-1.0f) == 1u);
		CHECK(requested_mip(0.0f) == 2u);
		CHECK(requested_mip(1.0f) == 3u);
		CHECK(requested_mip(2.0f) == 4u);
		CHECK(requested_mip(4.0f) == 6u);
		// Fractional +0.5 pushes 4.5 * sqrt(2) = 6.36 < 8 -> mip 2; +0.875 pushes 4.5 * 2^0.875 = 8.25 >= 8 -> mip 3.
		CHECK(requested_mip(0.5f) == 2u);
		CHECK(requested_mip(0.875f) == 3u);
	}

	// Directional light: mark_directional_point() and clipmap_projection_select() agree across biases.
	{
		using namespace TestVirtualShadowMapProjection;
		const LocalVector<VSM::MapData> levels = sun_levels(6);
		const Vector3 world(0.3f, 0.0f, -0.4f);
		const Vector2i texel0 = VSM::clipmap_texel0(levels[0], world);
		const float footprint = 0.01f;
		uint32_t prev_total = 0;
		const float biases[] = { -2.0f, -0.5f, 0.0f, 1.5f, 3.0f, 4.0f };
		for (uint32_t i = 0; i < sizeof(biases) / sizeof(biases[0]); i++) {
			const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, levels.size()) | VSM::pack_resolution_bias(biases[i]);
			uint32_t sel_level = 0;
			uint32_t sel_mip = 0;
			REQUIRE(VSM::clipmap_projection_select(levels.ptr(), levels.size(), nullptr, 0, levels.size(), texel0, footprint, 0, sel_level, sel_mip, flags));
			LocalVector<uint64_t> reqs;
			VSM::mark_directional_point(levels.ptr(), levels.size(), nullptr, 0, flags, world, footprint, 0, false, reqs);
			REQUIRE(reqs.size() >= 1u);
			const uint32_t req_map = uint32_t(reqs[0]) / VSM::ENTRIES_PER_MAP;
			const uint32_t req_local = uint32_t(reqs[0]) % VSM::ENTRIES_PER_MAP;
			uint32_t req_mip = VSM::MIP_COUNT;
			for (uint32_t m = 0; m < VSM::MIP_COUNT; m++) {
				if (req_local < VSM::mip_entry_offset(m + 1)) {
					req_mip = m;
					break;
				}
			}
			CHECK(req_map == sel_level);
			CHECK(req_mip == sel_mip);
			const uint32_t total = sel_level + sel_mip;
			if (i > 0) {
				CHECK(total >= prev_total);
			}
			prev_total = total;
		}
		CHECK(prev_total > 0u);
	}

	// GLSL defines expose the #216 flag constants.
	const String defines = VSM::get_glsl_defines();
	CHECK(defines.contains("VSM_LIGHT_FLAGS_DISTANT_COARSE"));
	CHECK(defines.contains("VSM_LIGHT_FLAGS_RES_BIAS_SHIFT"));
	CHECK(defines.contains("VSM_LIGHT_FLAGS_RES_BIAS_MASK"));
}

TEST_CASE("[VSM][SceneTree] Light3D.shadow_resolution_bias and LIGHT_PARAM_SHADOW_RESOLUTION_BIAS bind and clamp (#216)") {
	bool valid = false;
	CHECK(ClassDB::get_integer_constant("Light3D", "PARAM_SHADOW_RESOLUTION_BIAS", &valid) == int64_t(Light3D::PARAM_SHADOW_RESOLUTION_BIAS));
	CHECK(valid);
	CHECK(int64_t(Light3D::PARAM_SHADOW_RESOLUTION_BIAS) == int64_t(RSE::LIGHT_PARAM_SHADOW_RESOLUTION_BIAS));
	CHECK(ClassDB::get_integer_constant("RenderingServer", "LIGHT_PARAM_SHADOW_RESOLUTION_BIAS", &valid) == int64_t(RSE::LIGHT_PARAM_SHADOW_RESOLUTION_BIAS));
	CHECK(valid);

	Light3D *lights[4] = {
		memnew(DirectionalLight3D),
		memnew(OmniLight3D),
		memnew(SpotLight3D),
		memnew(AreaLight3D),
	};
	for (Light3D *light : lights) {
		CHECK(light->get_param(Light3D::PARAM_SHADOW_RESOLUTION_BIAS) == doctest::Approx(0.0f));
		CHECK(float(light->get("shadow_resolution_bias")) == doctest::Approx(0.0f));
		light->set("shadow_resolution_bias", 1.75f);
		CHECK(light->get_param(Light3D::PARAM_SHADOW_RESOLUTION_BIAS) == doctest::Approx(1.75f));
		light->set_param(Light3D::PARAM_SHADOW_RESOLUTION_BIAS, -9.0f);
		CHECK(light->get_param(Light3D::PARAM_SHADOW_RESOLUTION_BIAS) == doctest::Approx(-2.0f));
		light->set_param(Light3D::PARAM_SHADOW_RESOLUTION_BIAS, 9.0f);
		CHECK(light->get_param(Light3D::PARAM_SHADOW_RESOLUTION_BIAS) == doctest::Approx(4.0f));
		memdelete(light);
	}
}

TEST_CASE("[VSM] Distant-light screen-radius policy, coarse-only marking and 25% pool overflow safety (#216)") {
	using VSM = RendererVirtualShadowMapStorage;

	// Preset defaults decrease strictly from Low to Epic and clamp cleanly.
	const VSM::Scalability low = VSM::default_scalability(VSM::POOL_QUALITY_LOW);
	const VSM::Scalability med = VSM::default_scalability(VSM::POOL_QUALITY_MEDIUM);
	const VSM::Scalability high = VSM::default_scalability(VSM::POOL_QUALITY_HIGH);
	const VSM::Scalability epic = VSM::default_scalability(VSM::POOL_QUALITY_EPIC);
	CHECK(low.distant_light_screen_radius > med.distant_light_screen_radius);
	CHECK(med.distant_light_screen_radius > high.distant_light_screen_radius);
	CHECK(high.distant_light_screen_radius > epic.distant_light_screen_radius);
	CHECK(epic.distant_light_screen_radius > 0.0f);
	{
		VSM::Scalability s = high;
		s.distant_light_screen_radius = -1.0f;
		CHECK(VSM::clamp_scalability(s).distant_light_screen_radius == 0.0f);
		s.distant_light_screen_radius = 5.0f;
		CHECK(VSM::clamp_scalability(s).distant_light_screen_radius == 1.0f);
		s.distant_light_screen_radius = std::nanf("");
		CHECK(VSM::clamp_scalability(s).distant_light_screen_radius == 0.0f);
	}

	// Projected screen radius (perspective, camera-inside, orthographic, and disabled threshold).
	Projection persp;
	persp.set_perspective(90.0f, 1.0f, 0.1f, 500.0f, false); // P[0][0] == P[1][1] == 1.0
	CHECK(VSM::local_light_projected_radius(Vector3(0.0f, 0.0f, -100.0f), 2.0f, persp) == doctest::Approx(0.01f));
	CHECK(VSM::is_local_light_distant(VSM::local_light_projected_radius(Vector3(0.0f, 0.0f, -100.0f), 2.0f, persp), high.distant_light_screen_radius));
	CHECK_FALSE(VSM::is_local_light_distant(VSM::local_light_projected_radius(Vector3(0.0f, 0.0f, -10.0f), 2.0f, persp), low.distant_light_screen_radius));
	// Camera inside or on sphere -> 1.0 (never demoted).
	CHECK(VSM::local_light_projected_radius(Vector3(0.0f, 0.0f, -1.5f), 2.0f, persp) == doctest::Approx(1.0f));
	CHECK(VSM::local_light_projected_radius(Vector3(0.0f, 0.0f, -10.0f), 0.0f, persp) == 0.0f);
	// Threshold 0 disables distant demotion.
	CHECK_FALSE(VSM::is_local_light_distant(0.001f, 0.0f));
	// Orthographic projection.
	Projection ortho;
	ortho.set_orthogonal(-10.0f, 10.0f, -10.0f, 10.0f, 0.1f, 100.0f); // P[0][0] = P[1][1] = 0.1
	CHECK(VSM::local_light_projected_radius(Vector3(0.0f, 0.0f, -50.0f), 2.0f, ortho) == doctest::Approx(0.1f));

	// LIGHT_FLAGS_DISTANT_COARSE clamps fine marking requests to >= COARSE_FIRST_MIP and flags REQUEST_COARSE,
	// even when shadow_resolution_bias is -2.0.
	{
		const Transform3D spot_xform(Basis::looking_at(Vector3(0, -1, 0), Vector3(0, 0, -1)), Vector3(0, 4.0f, 0));
		const VSM::MapData map = VSM::map_data_face(VSM::MAP_KIND_SPOT, 0, spot_xform, 12.0f, 45.0f);
		VSM::MarkLight light;
		light.kind = VSM::MAP_KIND_SPOT;
		light.map_base = 0;
		light.flags = VSM::light_flags(VSM::MAP_KIND_SPOT, 1) | VSM::LIGHT_FLAGS_DISTANT_COARSE | VSM::pack_resolution_bias(-2.0f);
		LocalVector<uint64_t> reqs;
		VSM::mark_local_point(&map, 1, nullptr, light, Vector3(0.0f, 0.0f, 0.0f), 0.0005f, 0, false, false, reqs);
		REQUIRE(reqs.size() == 1u);
		CHECK((reqs[0] & VSM::REQUEST_COARSE) != 0u);
		const uint32_t local_idx = uint32_t(reqs[0]) % VSM::ENTRIES_PER_MAP;
		CHECK(local_idx >= VSM::mip_entry_offset(VSM::COARSE_FIRST_MIP));
		CHECK(local_idx < VSM::mip_entry_offset(VSM::COARSE_FIRST_MIP + 1));
	}

	// 25% pool overflow (2048 pages) with 256 mixed local lights (1021 maps): Phase-0 root pages stay resident,
	// coarse requests come before fine, overflow hits fine pages only, and 0 samples are unmapped.
	{
		const uint32_t pool_pages = VSM::pool_quality_pages(VSM::POOL_QUALITY_HIGH) / 4u; // 2048 pages (25%)
		const uint32_t grid_width = uint32_t(VSM::pool_page_grid(pool_pages).x);
		LocalVector<VSM::MapData> maps;
		LocalVector<uint32_t> light_bases;
		LocalVector<uint32_t> light_flags_list;
		for (uint32_t i = 0; i < 256; i++) {
			const VSM::MapKind kind = (i % 3u == 0u) ? VSM::MAP_KIND_SPOT : ((i % 3u == 1u) ? VSM::MAP_KIND_OMNI : VSM::MAP_KIND_AREA);
			const uint32_t count = VSM::map_kind_map_count(kind, 1);
			const uint32_t base = maps.size();
			light_bases.push_back(base);
			const bool distant = (i >= 192);
			light_flags_list.push_back(VSM::light_flags(kind, count) | (distant ? VSM::LIGHT_FLAGS_DISTANT_COARSE : 0u));
			const Transform3D xf(Basis::looking_at(Vector3(0, -1, 0), Vector3(0, 0, -1)), Vector3(float(i % 16) * 2.0f, 4.0f, float(i / 16) * 2.0f));
			for (uint32_t f = 0; f < count; f++) {
				maps.push_back(VSM::map_data_face(kind, f, xf, 8.0f, 45.0f));
			}
		}
		const uint32_t table_maps = maps.size();
		REQUIRE(table_maps == 1021u);
		const uint64_t table_entries = uint64_t(table_maps) * VSM::ENTRIES_PER_MAP;
		LocalVector<uint32_t> table;
		table.resize(table_entries);
		memset(table.ptr(), 0, table_entries * sizeof(uint32_t));
		LocalVector<VSM::PageRecord> pages;
		pages.resize(pool_pages);

		LocalVector<uint32_t> request_list;
		auto add_request = [&](uint32_t p_idx, bool p_coarse) {
			const uint32_t prev = table[p_idx];
			table[p_idx] = prev | VSM::ENTRY_REQUESTED | (p_coarse ? VSM::ENTRY_COARSE : 0u);
			if ((prev & VSM::ENTRY_REQUESTED) == 0u) {
				request_list.push_back(p_idx);
			}
		};
		// Phase 0: always-resident root pages of every face of all 256 lights (1021 requests).
		LocalVector<uint64_t> res_reqs;
		for (uint32_t i = 0; i < 256; i++) {
			VSM::mark_resident(maps.ptr(), table_maps, light_bases[i], light_flags_list[i], res_reqs);
		}
		for (uint64_t r : res_reqs) {
			add_request(uint32_t(r), true);
		}
		const uint32_t resident_count = request_list.size();
		CHECK(resident_count == table_maps);
		// Phase 1 (distant coarse) + Phase 2 (fine mip-0 requests exceeding pool capacity).
		for (uint32_t m = 0; m < table_maps; m++) {
			// Request 4 fine mip-0 pages per map -> 4084 fine + 1021 resident = 5105 > 2048 pages.
			for (uint32_t k = 0; k < 4; k++) {
				add_request(VSM::entry_index(m, 0, k, k), false);
			}
		}

		const VSM::AllocationCounts counts = VSM::allocate_model(table.ptr(), table_entries, pages.ptr(), pool_pages, grid_width, request_list.ptr(), request_list.size(), 1, 60, resident_count);
		CHECK(counts.overflow > 0u);
		CHECK(counts.resident_overflow == 0u);
		// Every fine lookup across every map of all 256 lights falls back cleanly to an allocated page -> 0 unmapped.
		uint32_t unmapped = 0;
		for (uint32_t m = 0; m < table_maps; m++) {
			const VSM::LookupResult lr = VSM::lookup(table.ptr(), table_maps, m, Vector2(0.5f, 0.5f), 0, true);
			if (!lr.valid) {
				unmapped++;
			}
		}
		CHECK(unmapped == 0u);
	}
}

TEST_CASE("[VSM] Subsurface transmittance VSM depth lookup matches analytic thickness (#216)") {
	using VSM = RendererVirtualShadowMapStorage;
	using namespace TestVirtualShadowMapProjection;

	// Directional light: slab at y=1, receiver at y=0 -> thickness = 1.0 m; front face y=1.02 -> small positive abs;
	// outside slab -> -1.0 sentinel.
	{
		ProjectionScene scene;
		scene.slab_half = 1.5f;
		scene.slab_height = 1.0f;
		scene.set_maps(sun_levels(4));
		for (uint32_t l = 0; l < 4; l++) {
			scene.allocate(l, 0);
			scene.allocate(l, VSM::CLIPMAP_RESIDENT_MIP);
		}
		scene.fill();
		const VSM::ProjectionInput in = scene.input();
		const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, 4) | VSM::LIGHT_FLAGS_SAMPLE;

		CHECK(VSM::transmittance_directional(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), 4.0f, false) == doctest::Approx(1.0f).epsilon(0.02));
		CHECK(VSM::transmittance_directional(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), 4.0f, true) == doctest::Approx(1.0f).epsilon(0.05));
		// Front face slightly toward light: small negative raw delta returns abs >= 0 (never collides with -1 sentinel).
		const float front_t = VSM::transmittance_directional(in, 0, flags, Vector3(0.0f, 1.02f, 0.0f), 4.0f, false);
		CHECK(front_t >= 0.0f);
		CHECK(front_t == doctest::Approx(0.02f).epsilon(0.01));
		// Lit ground outside slab: receiver sits on the ground plane stored in VSM -> thickness ~ 0.0.
		CHECK(VSM::transmittance_directional(in, 0, flags, Vector3(5.0f, 0.0f, 0.0f), 4.0f, false) == doctest::Approx(0.0f).epsilon(0.01));
		// Empty texel (cleared pool) returns -1.0 sentinel so caller keeps transmittance_depth.
		VSM::ProjectionInput empty_in = in;
		LocalVector<uint32_t> empty_pool;
		empty_pool.resize(scene.pool.size());
		memset(empty_pool.ptr(), 0, empty_pool.size() * sizeof(uint32_t));
		empty_in.pool = empty_pool.ptr();
		CHECK(VSM::transmittance_directional(empty_in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), 4.0f, false) == doctest::Approx(-1.0f));
	}

	// Spot light: axial thickness along spot -Z.
	{
		const Transform3D spot_xform(Basis::looking_at(Vector3(0, -1, 0), Vector3(0, 0, -1)), Vector3(0, 4.0f, 0));
		ProjectionScene scene;
		scene.light_position = spot_xform.origin;
		scene.slab_half = 3.0f;
		scene.slab_height = 1.0f;
		LocalVector<VSM::MapData> maps;
		maps.push_back(VSM::map_data_face(VSM::MAP_KIND_SPOT, 0, spot_xform, 12.0f, 55.0f));
		scene.set_maps(maps);
		scene.allocate(0, 2);
		scene.allocate(0, VSM::COARSE_FIRST_MIP);
		scene.fill();

		const VSM::ProjectionInput in = scene.input();
		const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_SPOT, 1) | VSM::LIGHT_FLAGS_SAMPLE;
		CHECK(VSM::transmittance_local(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), false) == doctest::Approx(1.0f).epsilon(0.02));
		CHECK(VSM::transmittance_local(in, 0, flags, Vector3(1.5f, 0.0f, 0.0f), false) == doctest::Approx(1.0f).epsilon(0.02));
		CHECK(VSM::transmittance_local(in, 0, flags, Vector3(0.0f, 1.02f, 0.0f), false) == doctest::Approx(0.02f).epsilon(0.01));
		// Lit ground outside slab -> thickness ~ 0.0; point behind spot light -> -1.0 sentinel.
		CHECK(VSM::transmittance_local(in, 0, flags, Vector3(4.5f, 0.0f, 0.0f), false) == doctest::Approx(0.0f).epsilon(0.01));
		CHECK(VSM::transmittance_local(in, 0, flags, Vector3(0.0f, 6.0f, 0.0f), false) == doctest::Approx(-1.0f));
	}

	// Omni and Area lights: cube-face radial conversion sqrt(1 + x_ndc^2 + y_ndc^2) matches Euclidean radial
	// thickness of Godot's dual-paraboloid atlas even near cube-face corners.
	for (uint32_t k = 0; k < 2; k++) {
		const VSM::MapKind kind = k == 0 ? VSM::MAP_KIND_OMNI : VSM::MAP_KIND_AREA;
		const uint32_t face_count = VSM::map_kind_map_count(kind, 1);
		const Transform3D xf(Basis::looking_at(Vector3(0, -1, 0), Vector3(0, 0, -1)), Vector3(0, 4.0f, 0));
		ProjectionScene scene;
		scene.light_position = xf.origin;
		scene.slab_half = 4.0f;
		scene.slab_height = 1.0f;
		LocalVector<VSM::MapData> maps;
		for (uint32_t f = 0; f < face_count; f++) {
			maps.push_back(VSM::map_data_face(kind, f, xf, 12.0f, 45.0f));
		}
		scene.set_maps(maps);
		for (uint32_t f = 0; f < face_count; f++) {
			scene.allocate(f, 2);
			scene.allocate(f, VSM::COARSE_FIRST_MIP);
		}
		scene.fill();

		const VSM::ProjectionInput in = scene.input();
		const uint32_t flags = VSM::light_flags(kind, face_count) | VSM::LIGHT_FLAGS_SAMPLE;
		// On-axis (0, 0, 0): radial thickness == axial thickness == 1.0 m.
		CHECK(VSM::transmittance_local(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), false) == doctest::Approx(1.0f).epsilon(0.02));
		// Off-axis (2, 0, 2) from light at (0, 4, 0): x_ndc = 0.5, y_ndc = 0.5 -> exact radial thickness = sqrt(1.5).
		const float expected_radial = std::sqrt(1.5f);
		CHECK(VSM::transmittance_local(in, 0, flags, Vector3(2.0f, 0.0f, 2.0f), false) == doctest::Approx(expected_radial).epsilon(0.04));
		// Distant coarse mode still resolves cleanly through coarse mip.
		CHECK(VSM::transmittance_local(in, 0, flags | VSM::LIGHT_FLAGS_DISTANT_COARSE, Vector3(2.0f, 0.0f, 2.0f), false) == doctest::Approx(expected_radial).epsilon(0.08));
		if (kind == VSM::MAP_KIND_AREA) {
			// Behind area light front hemisphere -> -1.0.
			CHECK(VSM::transmittance_local(in, 0, flags, Vector3(0.0f, 6.0f, 0.0f), false) == doctest::Approx(-1.0f));
		}
	}
}

TEST_CASE("[VSM] Non-Nanite caster cache change-stamp invalidation and dirty-range coalescing (#318)") {
	using VSM = RendererVirtualShadowMapStorage;

	auto make_stamp = []() {
		VSM::NonNaniteCasterStamp s;
		s.uid = 42u;
		s.surface_epoch = 3u;
		s.base_rid_id = 1001u;
		s.mesh_instance_id = 0u;
		s.transforms_uniform_set_id = 2002u;
		s.transform = Transform3D(Basis(), Vector3(1.0f, 2.0f, 3.0f));
		s.prev_transform = s.transform;
		s.transformed_aabb = AABB(Vector3(0.0f, 0.0f, 0.0f), Vector3(2.0f, 2.0f, 2.0f));
		s.extra_margin = 0.05f;
		s.flags = 0u;
		s.instance_count = 1u;
		s.trail_steps = 1u;
		s.layer_mask = 1u;
		s.gi_offset = 0u;
		s.shader_uniforms_offset = 0;
		s.dynamic_reasons = 0u;
		s.store_transform = true;
		s.mirror = false;
		s.spline_deform_active = false;
		s.spline_deform_generation = 0u;

		VSM::NonNaniteLightStamp l0;
		l0.map_base = 0u;
		l0.light_flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, 6u);
		l0.reverse_cull = false;
		l0.df_handoff_start = 80.0f;
		s.lights.push_back(l0);

		VSM::NonNaniteSurfaceStamp surf;
		surf.lod_index = 0u;
		surf.material_uniform_set_id = 3003u;
		surf.sub_buffer_id = 0u;
		surf.sub_count = 0u;
		surf.stride_vec4 = 0u;
		surf.current_offset = 0u;
		surf.vertex_array_id = 0u;
		surf.uses_multimesh = false;
		s.surfaces.push_back(surf);
		return s;
	};

	const VSM::NonNaniteCasterStamp base = make_stamp();
	CHECK_EQ(VSM::classify_non_nanite_caster_stamp(base, base), VSM::NON_NANITE_STAMP_UNCHANGED);

	// In-place updates: transform, AABB, extra margin, dynamic classification, light map range / DF handoff, spline pose.
	{
		VSM::NonNaniteCasterStamp cur = base;
		cur.transform.origin.x += 0.5f;
		CHECK_EQ(VSM::classify_non_nanite_caster_stamp(base, cur), VSM::NON_NANITE_STAMP_IN_PLACE);
	}
	{
		VSM::NonNaniteCasterStamp cur = base;
		cur.transformed_aabb.position.y += 1.0f;
		CHECK_EQ(VSM::classify_non_nanite_caster_stamp(base, cur), VSM::NON_NANITE_STAMP_IN_PLACE);
	}
	{
		VSM::NonNaniteCasterStamp cur = base;
		cur.dynamic_reasons = VSM::CACHE_DYNAMIC_MOVED;
		CHECK_EQ(VSM::classify_non_nanite_caster_stamp(base, cur), VSM::NON_NANITE_STAMP_IN_PLACE);
	}
	{
		VSM::NonNaniteCasterStamp cur = base;
		cur.lights[0].map_base = 12u;
		CHECK_EQ(VSM::classify_non_nanite_caster_stamp(base, cur), VSM::NON_NANITE_STAMP_IN_PLACE);
	}
	{
		VSM::NonNaniteCasterStamp cur = base;
		cur.lights[0].df_handoff_start = 120.0f;
		CHECK_EQ(VSM::classify_non_nanite_caster_stamp(base, cur), VSM::NON_NANITE_STAMP_IN_PLACE);
	}
	{
		VSM::NonNaniteCasterStamp cur = base;
		cur.spline_deform_generation = 7u;
		CHECK_EQ(VSM::classify_non_nanite_caster_stamp(base, cur), VSM::NON_NANITE_STAMP_IN_PLACE);
	}

	// Topology / group-affecting changes must trigger a full rebuild.
	{
		VSM::NonNaniteCasterStamp cur = base;
		cur.surface_epoch++;
		CHECK_EQ(VSM::classify_non_nanite_caster_stamp(base, cur), VSM::NON_NANITE_STAMP_REBUILD);
	}
	{
		VSM::NonNaniteCasterStamp cur = base;
		cur.surfaces[0].lod_index = 2u;
		CHECK_EQ(VSM::classify_non_nanite_caster_stamp(base, cur), VSM::NON_NANITE_STAMP_REBUILD);
	}
	{
		VSM::NonNaniteCasterStamp cur = base;
		cur.surfaces[0].material_uniform_set_id = 9999u;
		CHECK_EQ(VSM::classify_non_nanite_caster_stamp(base, cur), VSM::NON_NANITE_STAMP_REBUILD);
	}
	{
		VSM::NonNaniteCasterStamp cur = base;
		cur.surfaces[0].sub_buffer_id = 7777u;
		CHECK_EQ(VSM::classify_non_nanite_caster_stamp(base, cur), VSM::NON_NANITE_STAMP_REBUILD);
	}
	{
		VSM::NonNaniteCasterStamp cur = base;
		cur.surfaces[0].current_offset = 64u;
		CHECK_EQ(VSM::classify_non_nanite_caster_stamp(base, cur), VSM::NON_NANITE_STAMP_REBUILD);
	}
	{
		VSM::NonNaniteCasterStamp cur = base;
		cur.lights[0].reverse_cull = true;
		CHECK_EQ(VSM::classify_non_nanite_caster_stamp(base, cur), VSM::NON_NANITE_STAMP_REBUILD);
	}
	{
		VSM::NonNaniteCasterStamp cur = base;
		VSM::NonNaniteLightStamp l1 = cur.lights[0];
		l1.map_base = 8u;
		cur.lights.push_back(l1);
		CHECK_EQ(VSM::classify_non_nanite_caster_stamp(base, cur), VSM::NON_NANITE_STAMP_REBUILD);
	}
	{
		VSM::NonNaniteCasterStamp cur = base;
		cur.mirror = true;
		CHECK_EQ(VSM::classify_non_nanite_caster_stamp(base, cur), VSM::NON_NANITE_STAMP_REBUILD);
	}
	{
		VSM::NonNaniteCasterStamp cur = base;
		cur.uid = 43u;
		CHECK_EQ(VSM::classify_non_nanite_caster_stamp(base, cur), VSM::NON_NANITE_STAMP_REBUILD);
	}

	// Dirty-range coalescing: deduplicates, sorts, merges gaps <= max_gap, splits wider gaps.
	{
		LocalVector<uint32_t> empty_idx;
		LocalVector<VSM::NonNaniteDirtyRange> ranges;
		VSM::coalesce_dirty_ranges(empty_idx, ranges, 4u);
		CHECK(ranges.is_empty());

		LocalVector<uint32_t> indices;
		for (uint32_t v : { 50u, 10u, 12u, 10u, 52u, 11u, 100u, 105u }) {
			indices.push_back(v);
		}
		VSM::coalesce_dirty_ranges(indices, ranges, 4u);
		REQUIRE_EQ(ranges.size(), 3u);
		CHECK_EQ(ranges[0].begin, 10u);
		CHECK_EQ(ranges[0].count, 3u); // [10, 12]
		CHECK_EQ(ranges[1].begin, 50u);
		CHECK_EQ(ranges[1].count, 3u); // [50, 52]
		CHECK_EQ(ranges[2].begin, 100u);
		CHECK_EQ(ranges[2].count, 6u); // [100, 105] (gap 105 - 101 == 4 <= max_gap 4 -> merged)
		// Verify exact max_gap boundary behavior: gap == 4 splits when max_gap == 3.
		VSM::coalesce_dirty_ranges(indices, ranges, 3u);
		REQUIRE_EQ(ranges.size(), 4u);
		CHECK_EQ(ranges[2].begin, 100u);
		CHECK_EQ(ranges[2].count, 1u);
		CHECK_EQ(ranges[3].begin, 105u);
		CHECK_EQ(ranges[3].count, 1u);
	}
}

TEST_CASE("[VSM] Non-Nanite sub-record batching prefix sums and binary search lookup (#318)") {
	using VSM = RendererVirtualShadowMapStorage;

	// Interleaved sub-records across 3 distinct MultiMesh/particle buffers (A=101, B=202, C=303).
	LocalVector<uint64_t> buf_keys;
	LocalVector<uint32_t> counts;
	const uint64_t raw_keys[] = { 101u, 202u, 101u, 303u, 202u, 101u, 101u };
	const uint32_t raw_cnts[] = { 4u, 7u, 1u, 5u, 3u, 16u, 2u };
	for (uint32_t i = 0; i < 7u; i++) {
		buf_keys.push_back(raw_keys[i]);
		counts.push_back(raw_cnts[i]);
	}

	LocalVector<uint32_t> order;
	LocalVector<uint32_t> begins;
	LocalVector<uint32_t> ends;
	LocalVector<VSM::NonNaniteSubBatch> batches;
	VSM::build_sub_record_batches(buf_keys, counts, order, begins, ends, batches);

	REQUIRE_EQ(batches.size(), 3u);
	REQUIRE_EQ(order.size(), 7u);

	// Batch 0: buffer 101 -> records 0(4), 2(1), 5(16), 6(2) => total 23.
	CHECK_EQ(batches[0].buffer_key, 101u);
	CHECK_EQ(batches[0].first_record, 0u);
	CHECK_EQ(batches[0].record_count, 4u);
	CHECK_EQ(batches[0].total_instances, 23u);

	// Batch 1: buffer 202 -> records 1(7), 4(3) => total 10.
	CHECK_EQ(batches[1].buffer_key, 202u);
	CHECK_EQ(batches[1].first_record, 4u);
	CHECK_EQ(batches[1].record_count, 2u);
	CHECK_EQ(batches[1].total_instances, 10u);

	// Batch 2: buffer 303 -> single record 3(5) => total 5.
	CHECK_EQ(batches[2].buffer_key, 303u);
	CHECK_EQ(batches[2].first_record, 6u);
	CHECK_EQ(batches[2].record_count, 1u);
	CHECK_EQ(batches[2].total_instances, 5u);

	// Exhaustively verify every dispatched thread across every batch resolves 1:1 to its (original_record, sub_index).
	for (const VSM::NonNaniteSubBatch &batch : batches) {
		uint32_t expected_local = 0u;
		uint32_t expected_sub = 0u;
		for (uint32_t tid = 0u; tid < batch.total_instances; tid++) {
			uint32_t local_rec = UINT32_MAX;
			uint32_t sub = UINT32_MAX;
			REQUIRE(VSM::resolve_sub_batch_thread(begins.ptr() + batch.first_record, ends.ptr() + batch.first_record, batch.record_count, batch.total_instances, tid, local_rec, sub));
			CHECK_EQ(local_rec, expected_local);
			CHECK_EQ(sub, expected_sub);
			const uint32_t orig_rec = order[batch.first_record + local_rec];
			CHECK_EQ(buf_keys[orig_rec], batch.buffer_key);
			expected_sub++;
			if (expected_sub == counts[orig_rec]) {
				expected_local++;
				expected_sub = 0u;
			}
		}
		CHECK_EQ(expected_local, batch.record_count);
		CHECK_EQ(expected_sub, 0u);

		// Out-of-range thread IDs must be rejected cleanly.
		uint32_t local_rec = 0u;
		uint32_t sub = 0u;
		CHECK_FALSE(VSM::resolve_sub_batch_thread(begins.ptr() + batch.first_record, ends.ptr() + batch.first_record, batch.record_count, batch.total_instances, batch.total_instances, local_rec, sub));
		CHECK_FALSE(VSM::resolve_sub_batch_thread(begins.ptr() + batch.first_record, ends.ptr() + batch.first_record, batch.record_count, batch.total_instances, batch.total_instances + 64u, local_rec, sub));
	}
}

TEST_CASE("[VSM] Non-Nanite page-routed draw threshold and clip projection parity (#318)") {
	using VSM = RendererVirtualShadowMapStorage;

	// Threshold: 1-2 dirty pages stay per-page; >= 3 dirty pages route through one draw when enabled.
	CHECK_FALSE(VSM::should_route_dirty_pages(0u, true));
	CHECK_FALSE(VSM::should_route_dirty_pages(1u, true));
	CHECK_FALSE(VSM::should_route_dirty_pages(2u, true));
	CHECK(VSM::should_route_dirty_pages(3u, true));
	CHECK(VSM::should_route_dirty_pages(64u, true));
	CHECK_FALSE(VSM::should_route_dirty_pages(3u, false));
	CHECK_FALSE(VSM::should_route_dirty_pages(64u, false));

	// Directional clipmap: routed_clip_position() must map every world point into the exact same
	// (slot, local_px) and linear depth as page_clip_position() across positive and negative toroidal origins.
	const Vector2i origins[] = { Vector2i(0, 0), Vector2i(13, -29), Vector2i(-77, 105) };
	for (const Vector2i &origin : origins) {
		VSM::MapData dmap;
		dmap.kind = VSM::MAP_KIND_DIRECTIONAL;
		dmap.origin[0] = origin.x;
		dmap.origin[1] = origin.y;
		dmap.texel_scale = 0.05f;
		// Simple orthonormal directional projection: world (x, y, z) -> texels (x/0.05, y/0.05), depth z.
		dmap.rows[0][0] = 20.0f;
		dmap.rows[1][1] = 20.0f;
		dmap.rows[2][2] = 1.0f;
		dmap.rows[2][3] = 5.0f;

		for (uint32_t mip = 0u; mip < VSM::MIP_COUNT; mip++) {
			const uint32_t side = VSM::PAGES_PER_SIDE >> mip;
			const uint32_t mask = side - 1u;
			const int32_t mip_ox = origin.x >> int32_t(mip);
			const int32_t mip_oy = origin.y >> int32_t(mip);
			const uint32_t win_x = side / 3u;
			const uint32_t win_y = (2u * side) / 3u;
			const int32_t abs_px = mip_ox + int32_t(win_x);
			const int32_t abs_py = mip_oy + int32_t(win_y);
			const uint32_t slot_x = uint32_t(abs_px) & mask;
			const uint32_t slot_y = uint32_t(abs_py) & mask;
			const float local_tx = 17.25f;
			const float local_ty = 41.75f;
			const float world_x = (float(abs_px) * float(VSM::PAGE_SIZE) + local_tx) * float(1u << mip) / 20.0f;
			const float world_y = (float(abs_py) * float(VSM::PAGE_SIZE) + local_ty) * float(1u << mip) / 20.0f;
			const Vector3 world(world_x, world_y, 12.5f);

			float routed_depth = 0.0f;
			const Vector4 rclip = VSM::routed_clip_position(dmap, mip, world, routed_depth);
			CHECK(Math::is_equal_approx(rclip.w, 1.0f));
			CHECK(Math::is_equal_approx(routed_depth, 17.5f));
			const float r_px = (rclip.x * 0.5f + 0.5f) * float(VSM::VIRTUAL_SIZE);
			const float r_py = (rclip.y * 0.5f + 0.5f) * float(VSM::VIRTUAL_SIZE);
			const uint32_t got_win_x = uint32_t(Math::floor(r_px)) >> VSM::PAGE_SIZE_SHIFT;
			const uint32_t got_win_y = uint32_t(Math::floor(r_py)) >> VSM::PAGE_SIZE_SHIFT;
			CHECK_EQ(got_win_x, win_x);
			CHECK_EQ(got_win_y, win_y);
			const uint32_t got_slot_x = uint32_t(mip_ox + int32_t(got_win_x)) & mask;
			const uint32_t got_slot_y = uint32_t(mip_oy + int32_t(got_win_y)) & mask;
			CHECK_EQ(got_slot_x, slot_x);
			CHECK_EQ(got_slot_y, slot_y);
			CHECK(Math::abs((r_px - float(win_x * VSM::PAGE_SIZE)) - local_tx) < 1e-2f);
			CHECK(Math::abs((r_py - float(win_y * VSM::PAGE_SIZE)) - local_ty) < 1e-2f);
		}
	}

	// Local perspective map: routed_clip_position() must map into [0, VIRTUAL_SIZE >> mip) with matching
	// page slot, local texel, and perspective depth w across all mips.
	VSM::MapData lmap;
	lmap.kind = VSM::MAP_KIND_SPOT;
	lmap.rows[0][0] = 1.0f; // x_clip = x
	lmap.rows[1][1] = 1.0f; // y_clip = y
	lmap.rows[3][2] = 1.0f; // w_clip = z
	lmap.near_w = 0.2f;
	lmap.max_distance = 20.0f;
	const Vector3 lworld(1.5f, -2.25f, 5.0f); // u = (1.5/5)*0.5+0.5 = 0.65, v = (-2.25/5)*0.5+0.5 = 0.275
	for (uint32_t mip = 0u; mip < VSM::MIP_COUNT; mip++) {
		float routed_depth = 0.0f;
		const Vector4 rclip = VSM::routed_clip_position(lmap, mip, lworld, routed_depth);
		CHECK(Math::is_equal_approx(routed_depth, 5.0f));
		CHECK(Math::is_equal_approx(rclip.w, 5.0f));
		const float r_px = ((rclip.x / rclip.w) * 0.5f + 0.5f) * float(VSM::VIRTUAL_SIZE);
		const float r_py = ((rclip.y / rclip.w) * 0.5f + 0.5f) * float(VSM::VIRTUAL_SIZE);
		const float dim = float(VSM::VIRTUAL_SIZE >> mip);
		CHECK(Math::abs(r_px - 0.65f * dim) < 1e-3f);
		CHECK(Math::abs(r_py - 0.275f * dim) < 1e-3f);
	}
}

TEST_CASE("[VSM] VSM_OVERDRAW accounts for page-routed non-Nanite draws across wrapped and local maps (#318)") {
	using VSM = RendererVirtualShadowMapStorage;

	constexpr uint32_t TABLE_MAPS = 2u;
	constexpr uint32_t POOL_PAGES = 64u;
	constexpr uint32_t GRID_WIDTH = 8u;

	VSM::MapData maps[TABLE_MAPS];
	// Map 0: directional clipmap with negative toroidal origin that wraps X across 0/63 at mip 0 and 0/15 at mip 2.
	maps[0].kind = VSM::MAP_KIND_DIRECTIONAL;
	maps[0].origin[0] = -3; // mip 0 origin = -3 (win_x=0..5 -> slots 61,62,63,0,1,2); mip 2 origin = -1 (win_x=0..2 -> slots 15,0,1)
	maps[0].origin[1] = 62; // mip 0 origin = 62 (win_y=0..3 -> slots 62,63,0,1); mip 2 origin = 15 (win_y=0..2 -> slots 15,0,1)
	// Map 1: local spot map (non-wrapped window == slot).
	maps[1].kind = VSM::MAP_KIND_SPOT;

	LocalVector<VSM::DirtyPageRecord> dirty;
	auto add_dirty = [&](uint32_t p_map, uint32_t p_mip, uint32_t p_sx, uint32_t p_sy, uint32_t p_phys_page, uint32_t p_flags) {
		VSM::DirtyPageRecord r;
		r.map = p_map;
		r.packed_page = p_mip | (p_sx << 8u) | (p_sy << 16u);
		const uint32_t px = p_phys_page % GRID_WIDTH;
		const uint32_t py = p_phys_page / GRID_WIDTH;
		r.phys_entry = px | (py << VSM::ENTRY_PAGE_BITS);
		r.flags = p_flags;
		dirty.push_back(r);
	};

	// Map 0, mip 0 (side 64, origin (-3, 62)):
	//   win (1, 0) -> slot (62, 62) [xm1], static -> phys 0 (covered by static routed draw 0)
	//   win (4, 2) -> slot (1, 0)   [xm0], static -> phys 1 (covered by static routed draw 0)
	//   win (2, 1) -> slot (63, 63) [xm1], dynamic only -> phys 2 (skipped by static draw 0, counted by dynamic draw 1)
	//   win (10, 0) -> slot (7, 62), static -> phys 3 (outside [wp_min, wp_max])
	add_dirty(0u, 0u, 62u, 62u, 0u, VSM::ENTRY_DIRTY_STATIC);
	add_dirty(0u, 0u, 1u, 0u, 1u, VSM::ENTRY_DIRTY_STATIC);
	add_dirty(0u, 0u, 63u, 63u, 2u, VSM::ENTRY_DIRTY_DYNAMIC);
	add_dirty(0u, 0u, 7u, 62u, 3u, VSM::ENTRY_DIRTY_STATIC);

	// Map 0, mip 2 (side 16, origin (-1, 15)):
	//   win (0, 0) -> slot (15, 15), static|dynamic -> phys 4 (covered by draw 2)
	//   win (2, 1) -> slot (1, 0),   static -> phys 5 (covered by draw 2)
	add_dirty(0u, 2u, 15u, 15u, 4u, VSM::ENTRY_DIRTY_STATIC | VSM::ENTRY_DIRTY_DYNAMIC);
	add_dirty(0u, 2u, 1u, 0u, 5u, VSM::ENTRY_DIRTY_STATIC);

	// Map 1, mip 1 (side 32, spot):
	//   slot (4, 5) static -> phys 6 (covered by draw 3)
	//   slot (6, 7) static -> phys 7 (covered by draw 3)
	//   slot (9, 5) static -> phys 8 (outside draw 3)
	add_dirty(1u, 1u, 4u, 5u, 6u, VSM::ENTRY_DIRTY_STATIC);
	add_dirty(1u, 1u, 6u, 7u, 7u, VSM::ENTRY_DIRTY_STATIC);
	add_dirty(1u, 1u, 9u, 5u, 8u, VSM::ENTRY_DIRTY_STATIC);

	LocalVector<uint32_t> page_table;
	page_table.resize_initialized(TABLE_MAPS * VSM::ENTRIES_PER_MAP);
	LocalVector<uint32_t> dirty_mask;
	dirty_mask.resize_initialized(TABLE_MAPS * VSM::DIRTY_MASK_WORDS_PER_MAP);
	LocalVector<uint32_t> dirty_index;
	dirty_index.resize_initialized(POOL_PAGES);
	VSM::build_dirty_mask_and_index(dirty.ptr(), dirty.size(), TABLE_MAPS, POOL_PAGES, GRID_WIDTH, page_table.ptr(), dirty_mask.ptr(), dirty_index.ptr());

	LocalVector<uint32_t> routed;
	auto push_routed = [&](uint32_t p_map, uint32_t p_mip, bool p_dynamic, uint32_t p_x0, uint32_t p_y0, uint32_t p_x1, uint32_t p_y1) {
		const uint32_t base = routed.size();
		routed.resize_initialized(base + 8u);
		routed[base + 2u] = (p_map & 0xFFFFu) | ((p_mip & 0xFFu) << 16u) | (p_dynamic ? (1u << 31u) : 0u);
		routed[base + 4u] = (p_x0 & 0xFFu) | ((p_y0 & 0xFFu) << 8u) | ((p_x1 & 0xFFu) << 16u) | ((p_y1 & 0xFFu) << 24u);
	};
	// Draw 0: Map 0 mip 0 static, window [0..5, 0..3] (wraps across X=0/63 and Y=0/63) -> hits phys 0, 1 (not 2 dynamic, not 3 outside).
	push_routed(0u, 0u, false, 0u, 0u, 5u, 3u);
	// Draw 1: Map 0 mip 0 dynamic, window [0..5, 0..3] -> hits phys 2 only.
	push_routed(0u, 0u, true, 0u, 0u, 5u, 3u);
	// Draw 2: Map 0 mip 2 static, full row [0..15, 0..2] -> hits phys 4, 5.
	push_routed(0u, 2u, false, 0u, 0u, 15u, 2u);
	// Draw 3: Map 1 mip 1 static, window [4..6, 5..7] -> hits phys 6, 7 (not 8).
	push_routed(1u, 1u, false, 4u, 5u, 6u, 7u);
	// Draw 4: Out-of-bounds map / invalid box -> safely ignored.
	push_routed(99u, 0u, false, 0u, 0u, 3u, 3u);
	push_routed(0u, 0u, false, 5u, 0u, 2u, 3u);

	LocalVector<uint32_t> page_info;
	page_info.resize_initialized(POOL_PAGES);
	// Seed dirty-layer low bits (as MODE_DIRTY does) and ensure routed accumulation preserves them.
	page_info[0] = 1u;
	page_info[2] = 2u;
	page_info[4] = 3u;
	VSM::accumulate_routed_overdraw(routed.ptr(), routed.size() / 8u, maps, TABLE_MAPS, dirty.ptr(), dirty.size(), page_table.ptr(), dirty_mask.ptr(), dirty_index.ptr(), POOL_PAGES, GRID_WIDTH, page_info.ptr());

	CHECK_EQ(page_info[0] >> 8u, 1u);
	CHECK_EQ(page_info[0] & 0xFFu, 1u);
	CHECK_EQ(page_info[1] >> 8u, 1u);
	CHECK_EQ(page_info[2] >> 8u, 1u);
	CHECK_EQ(page_info[2] & 0xFFu, 2u);
	CHECK_EQ(page_info[3] >> 8u, 0u);
	CHECK_EQ(page_info[4] >> 8u, 1u);
	CHECK_EQ(page_info[4] & 0xFFu, 3u);
	CHECK_EQ(page_info[5] >> 8u, 1u);
	CHECK_EQ(page_info[6] >> 8u, 1u);
	CHECK_EQ(page_info[7] >> 8u, 1u);
	CHECK_EQ(page_info[8] >> 8u, 0u);
	for (uint32_t p = 9u; p < POOL_PAGES; p++) {
		CHECK_EQ(page_info[p], 0u);
	}
}

// GodotNext: vsm_page_management (#320). Indirect request dispatch sizing, marking load-check /
// subgroup deduplication equivalence, and empty-chain adaptive slice preservation.
TEST_CASE("[VSM] Page management (#320): indirect request grids, marking deduplication, and empty-chain skip") {
	// 1. Indirect request dispatch group count clamps to capacity and rounds up by 64.
	CHECK(VSM::request_dispatch_groups(0u, 65536u) == 0u);
	CHECK(VSM::request_dispatch_groups(1u, 65536u) == 1u);
	CHECK(VSM::request_dispatch_groups(63u, 65536u) == 1u);
	CHECK(VSM::request_dispatch_groups(64u, 65536u) == 1u);
	CHECK(VSM::request_dispatch_groups(65u, 65536u) == 2u);
	CHECK(VSM::request_dispatch_groups(65535u, 65536u) == 1024u);
	CHECK(VSM::request_dispatch_groups(65536u, 65536u) == 1024u);
	CHECK(VSM::request_dispatch_groups(200000u, 65536u) == 1024u);
	CHECK(VSM::request_dispatch_groups(128u, 0u) == 0u);

	// 2. Marking deduplication model: compare direct per-lane atomicOr against subgroup-coalesced
	// load-before-atomicOr across fine, coarse upgrade, deferred coverage, and request-list overflow.
	struct LaneReq {
		uint32_t map = 0u;
		uint32_t index = 0u;
		bool coarse = false;
	};
	struct MarkState {
		LocalVector<uint32_t> table;
		LocalVector<uint32_t> requests;
		LocalVector<uint32_t> map_requests;
		LocalVector<uint32_t> page_coverage;
		uint32_t request_count = 0u;
		uint32_t dropped = 0u;
		uint32_t atomic_ors = 0u;
	};
	const uint32_t num_maps = 2u;
	const uint32_t table_size = num_maps * VSM::ENTRIES_PER_MAP;
	const uint32_t pool_pages = 16u;
	const uint32_t grid_width = 4u;
	const uint32_t req_capacity = 4u; // Small capacity to exercise request-list overflow undo.

	auto make_initial_state = [&]() {
		MarkState s;
		s.table.resize(table_size);
		memset(s.table.ptr(), 0, table_size * sizeof(uint32_t));
		// Pre-allocate index 10 on physical page (2, 1) = p=6 with DIRTY_STATIC for coverage test.
		s.table[10] = VSM::entry_pack(2u, 1u, VSM::ENTRY_ALLOCATED | VSM::ENTRY_DIRTY_STATIC);
		// Pre-allocate index 20 on physical page (1, 0) = p=1 clean (no DIRTY_STATIC).
		s.table[20] = VSM::entry_pack(1u, 0u, VSM::ENTRY_ALLOCATED);
		s.map_requests.resize(num_maps);
		memset(s.map_requests.ptr(), 0, num_maps * sizeof(uint32_t));
		s.page_coverage.resize(pool_pages);
		memset(s.page_coverage.ptr(), 0, pool_pages * sizeof(uint32_t));
		return s;
	};

	auto commit = [&](MarkState &r_s, uint32_t p_map, uint32_t p_index, uint32_t p_flags, uint32_t p_lanes, bool p_load_check) {
		uint32_t entry = r_s.table[p_index];
		if (!p_load_check || (entry & p_flags) != p_flags) {
			r_s.table[p_index] = entry | p_flags;
			r_s.atomic_ors++;
		}
		if ((entry & (VSM::ENTRY_ALLOCATED | VSM::ENTRY_DIRTY_STATIC)) == (VSM::ENTRY_ALLOCATED | VSM::ENTRY_DIRTY_STATIC)) {
			const uint32_t p = VSM::entry_page_y(entry) * grid_width + VSM::entry_page_x(entry);
			if (p < pool_pages) {
				r_s.page_coverage[p] += p_lanes;
			}
		}
		if ((entry & VSM::ENTRY_REQUESTED) != 0u) {
			return;
		}
		const uint32_t slot = r_s.request_count++;
		if (slot < req_capacity) {
			r_s.requests.push_back(p_index);
			r_s.map_requests[p_map]++;
		} else {
			r_s.table[p_index] &= ~(VSM::ENTRY_REQUESTED | VSM::ENTRY_COARSE);
			r_s.dropped++;
		}
	};

	// Subgroup 0 (32 lanes): 20 lanes hit index 10 (fine), 4 lanes hit index 10 (coarse upgrade),
	// 8 lanes hit index 20 (fine). Subgroup 1: fills capacity and triggers overflow on index 99.
	LocalVector<LaneReq> wave0;
	for (uint32_t i = 0; i < 20; i++) {
		wave0.push_back({ 0u, 10u, false });
	}
	for (uint32_t i = 0; i < 4; i++) {
		wave0.push_back({ 0u, 10u, true });
	}
	for (uint32_t i = 0; i < 8; i++) {
		wave0.push_back({ 0u, 20u, false });
	}
	LocalVector<LaneReq> wave1;
	for (uint32_t i = 0; i < 16; i++) {
		wave1.push_back({ 1u, VSM::ENTRIES_PER_MAP + 5u, false });
	}
	for (uint32_t i = 0; i < 8; i++) {
		wave1.push_back({ 1u, VSM::ENTRIES_PER_MAP + 6u, true });
	}
	for (uint32_t i = 0; i < 8; i++) {
		wave1.push_back({ 1u, VSM::ENTRIES_PER_MAP + 99u, false }); // 5th unique request -> overflows req_capacity=4.
	}

	MarkState ref = make_initial_state();
	MarkState opt = make_initial_state();

	auto run_direct = [&](const LocalVector<LaneReq> &p_wave) {
		for (const LaneReq &r : p_wave) {
			const uint32_t flags = VSM::ENTRY_REQUESTED | (r.coarse ? VSM::ENTRY_COARSE : 0u);
			commit(ref, r.map, r.index, flags, 1u, false);
		}
	};
	auto run_subgroup = [&](const LocalVector<LaneReq> &p_wave) {
		uint32_t active = (p_wave.size() >= 32u) ? 0xFFFFFFFFu : ((1u << p_wave.size()) - 1u);
		while (active != 0u) {
			uint32_t first = 0u;
			while (((active >> first) & 1u) == 0u) {
				first++;
			}
			const uint32_t first_idx = p_wave[first].index;
			const uint32_t first_flags = VSM::ENTRY_REQUESTED | (p_wave[first].coarse ? VSM::ENTRY_COARSE : 0u);
			uint32_t match_mask = 0u;
			uint32_t count = 0u;
			for (uint32_t lane = first; lane < p_wave.size(); lane++) {
				if (((active >> lane) & 1u) == 0u) {
					continue;
				}
				const uint32_t lf = VSM::ENTRY_REQUESTED | (p_wave[lane].coarse ? VSM::ENTRY_COARSE : 0u);
				if (p_wave[lane].index == first_idx && lf == first_flags) {
					match_mask |= (1u << lane);
					count++;
				}
			}
			active &= ~match_mask;
			commit(opt, p_wave[first].map, first_idx, first_flags, count, true);
		}
	};

	// Run wave0 twice (second pass tests already-requested fast path with zero page-table atomics) then wave1.
	run_direct(wave0);
	run_direct(wave0);
	run_direct(wave1);
	run_subgroup(wave0);
	const uint32_t opt_ors_after_first = opt.atomic_ors;
	run_subgroup(wave0);
	CHECK(opt.atomic_ors == opt_ors_after_first); // Second pass over already-requested pages issues 0 atomicOrs.
	run_subgroup(wave1);

	CHECK(opt.atomic_ors < ref.atomic_ors / 10u);
	CHECK(opt.requests.size() == ref.requests.size());
	CHECK(opt.requests.size() == req_capacity);
	CHECK(opt.dropped > 0u);
	CHECK(opt.map_requests[0] == ref.map_requests[0]);
	CHECK(opt.map_requests[1] == ref.map_requests[1]);
	CHECK(opt.page_coverage[6] == 48u); // 24 lanes x 2 passes on dirty static page p=6.
	CHECK(opt.page_coverage[6] == ref.page_coverage[6]);
	CHECK(opt.page_coverage[1] == 0u);
	// Coarse upgrade took effect on index 10; overflowed index 99 had its flags undone.
	CHECK((opt.table[10] & (VSM::ENTRY_REQUESTED | VSM::ENTRY_COARSE)) == (VSM::ENTRY_REQUESTED | VSM::ENTRY_COARSE));
	CHECK((opt.table[VSM::ENTRIES_PER_MAP + 99u] & (VSM::ENTRY_REQUESTED | VSM::ENTRY_COARSE)) == 0u);
	for (uint32_t i = 0; i < table_size; i++) {
		CHECK(opt.table[i] == ref.table[i]);
	}

	// 3. Empty-chain skip: running VSM_SETUP on a skipped chain (0 dirty pages, 0 overflow)
	// ramps adaptive dirty_page_slice identically to an active empty chain.
	CHECK(RendererRD::nextgeo_vsm_next_dirty_page_slice(0u, 0u, 0u) == RendererRD::NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX);
	CHECK(RendererRD::nextgeo_vsm_next_dirty_page_slice(64u, 0u, 0u) == 128u);
	CHECK(RendererRD::nextgeo_vsm_next_dirty_page_slice(2048u, 0u, 0u) == RendererRD::NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX);
}

TEST_CASE("[VSM] Per-page dynamic-layer bitmask skips layer-1 reads on static-only pages (#319)") {
	using VSM = RendererVirtualShadowMapStorage;

	// Buffer sizing: word 0 = grid_width, words 1.. = ceil(pool_pages / 32).
	CHECK(VSM::dynamic_mask_words(0u) == 2u);
	CHECK(VSM::dynamic_mask_words(1u) == 2u);
	CHECK(VSM::dynamic_mask_words(32u) == 2u);
	CHECK(VSM::dynamic_mask_words(33u) == 3u);
	CHECK(VSM::dynamic_mask_words(8192u) == 1u + 256u);
	CHECK(VSM::dynamic_mask_words(16384u) == 1u + 512u);

	const uint32_t pool_pages = 2048u;
	const uint32_t grid_width = uint32_t(VSM::pool_page_grid(pool_pages).x);
	const uint32_t mask_words = VSM::dynamic_mask_words(pool_pages);
	LocalVector<uint32_t> mask;
	mask.resize(mask_words);
	for (uint32_t i = 0; i < mask_words; i++) {
		mask[i] = 0u;
	}
	mask[0] = grid_width;

	// Mark physical page (3, 2) as containing dynamic geometry.
	const uint32_t dyn_px = 3u;
	const uint32_t dyn_py = 2u;
	const uint32_t dyn_p = dyn_py * grid_width + dyn_px;
	mask[1u + (dyn_p >> 5u)] |= (1u << (dyn_p & 31u));

	const uint32_t static_near = VSM::depth_pack(8.0f);
	const uint32_t static_far = VSM::depth_pack(20.0f);
	const uint32_t dynamic_near = VSM::depth_pack(4.0f);

	// Static-only page (1, 2): skips layer-1 read and unpacks layer-0 depth directly.
	bool read_dyn = true;
	const float d_static_only = VSM::pool_depth_with_dynamic_mask(
			static_far, 0u, 1u * VSM::PAGE_SIZE + 17u, 2u * VSM::PAGE_SIZE + 5u, mask.ptr(), mask.size(), &read_dyn);
	CHECK(!read_dyn);
	CHECK(d_static_only == VSM::depth_unpack(static_far));

	// Dynamic page (3, 2): reads layer 1 and takes max(static, dynamic) = nearest depth.
	read_dyn = false;
	const float d_dyn_wins = VSM::pool_depth_with_dynamic_mask(
			static_far, dynamic_near, dyn_px * VSM::PAGE_SIZE + 9u, dyn_py * VSM::PAGE_SIZE + 63u, mask.ptr(), mask.size(), &read_dyn);
	CHECK(read_dyn);
	CHECK(d_dyn_wins == VSM::depth_unpack(dynamic_near));

	// Dynamic page where static occluder is nearer than dynamic occluder still returns static depth.
	read_dyn = false;
	const float d_static_wins = VSM::pool_depth_with_dynamic_mask(
			static_near, VSM::depth_pack(12.0f), dyn_px * VSM::PAGE_SIZE + 0u, dyn_py * VSM::PAGE_SIZE + 0u, mask.ptr(), mask.size(), &read_dyn);
	CHECK(read_dyn);
	CHECK(d_static_wins == VSM::depth_unpack(static_near));

	// Clearing dynamic page bit (MODE_CLEAR on layer 1) returns page to static-only fast path.
	mask[1u + (dyn_p >> 5u)] &= ~(1u << (dyn_p & 31u));
	read_dyn = true;
	const float d_after_clear = VSM::pool_depth_with_dynamic_mask(
			static_far, 0u, dyn_px * VSM::PAGE_SIZE + 9u, dyn_py * VSM::PAGE_SIZE + 63u, mask.ptr(), mask.size(), &read_dyn);
	CHECK(!read_dyn);
	CHECK(d_after_clear == VSM::depth_unpack(static_far));

	// Zeroed fallback buffer (grid_width == 0) disables the skip and always combines both layers.
	uint32_t fallback_mask[2] = { 0u, 0u };
	read_dyn = false;
	const float d_fallback = VSM::pool_depth_with_dynamic_mask(
			static_far, dynamic_near, 1u * VSM::PAGE_SIZE, 2u * VSM::PAGE_SIZE, fallback_mask, 2u, &read_dyn);
	CHECK(read_dyn);
	CHECK(d_fallback == VSM::depth_unpack(dynamic_near));
}

TEST_CASE("[VSM] Adaptive SMRT rays and N.L facing skip (#319)") {
	using VSM = RendererVirtualShadowMapStorage;
	using TestVirtualShadowMapProjection::ProjectionScene;

	CHECK(VSM::mask_preset_tile_budget(VSM::POOL_QUALITY_LOW) == 16384u);
	CHECK(VSM::mask_preset_tile_budget(VSM::POOL_QUALITY_MEDIUM) == 32768u);
	CHECK(VSM::mask_preset_tile_budget(VSM::POOL_QUALITY_HIGH) == 65536u);
	CHECK(VSM::mask_preset_tile_budget(VSM::POOL_QUALITY_EPIC) == 131072u);

	// Directional clipmap scene: sun straight overhead (-Y), slab centered at x = 0, y = 1, half = 0.5.
	{
		const uint32_t count = 4;
		ProjectionScene scene;
		scene.set_maps(TestVirtualShadowMapProjection::sun_levels(count));
		scene.allocate(0, 2);
		scene.fill();

		const uint32_t flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count);
		const float tan_half = VSM::directional_tan_half_angle(1.0f - Math::cos(Math::deg_to_rad(4.0f)));
		VSM::ProjectionInput in = scene.input();
		in.footprint = std::ldexp(1.0f, -8);
		in.rays = 8u;
		in.steps = 6u;
		in.noise = Vector2(0.37f, 0.61f);
		uint32_t traced = 99u;
		in.out_rays_traced = &traced;

		// Fully lit receiver far from slab: 2 adaptive probe rays agree -> 1.0, 2 rays traced.
		in.adaptive_rays = true;
		in.penumbra_tile = false;
		in.skip_backface = true;
		CHECK(VSM::shadow_directional(in, 0, flags, Vector3(1.5f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), tan_half) == doctest::Approx(1.0f));
		CHECK(traced == 2u);

		// Fully shadowed receiver directly under slab center: 2 adaptive probe rays agree -> 0.0, 2 rays traced.
		CHECK(VSM::shadow_directional(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), tan_half) == doctest::Approx(0.0f));
		CHECK(traced == 2u);

		// Penumbra tile forces full preset ray count (8).
		in.penumbra_tile = true;
		CHECK(VSM::shadow_directional(in, 0, flags, Vector3(1.5f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), tan_half) == doctest::Approx(1.0f));
		CHECK(traced == 8u);

		// Back-facing normal (N.L <= 0) skips SMRT completely (0 rays, returns 0.0).
		in.penumbra_tile = false;
		in.skip_backface = true;
		CHECK(VSM::shadow_directional(in, 0, flags, Vector3(1.5f, 0.0f, 0.0f), Vector3(0.0f, -1.0f, 0.0f), tan_half) == doctest::Approx(0.0f));
		CHECK(traced == 0u);

		// Backlight / transmittance / SSS exemption (skip_backface = false) still evaluates SMRT on N.L <= 0.
		in.skip_backface = false;
		CHECK(VSM::shadow_directional(in, 0, flags, Vector3(1.5f, 0.0f, 0.0f), Vector3(0.0f, -1.0f, 0.0f), tan_half) == doctest::Approx(1.0f));
		CHECK(traced == 2u);

		// 0 rays keeps single 2x2 filtered tap (0 SMRT rays).
		in.rays = 0u;
		in.skip_backface = true;
		CHECK(VSM::shadow_directional(in, 0, flags, Vector3(1.5f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), tan_half) == doctest::Approx(1.0f));
		CHECK(traced == 0u);
	}

	// Local spot light scene: light above (0, 3, 0) looking straight down, slab at (0, 1, 0).
	{
		ProjectionScene scene;
		const Transform3D spot(Basis::looking_at(Vector3(0.0f, -1.0f, 0.0f), Vector3(0.0f, 0.0f, -1.0f)), Vector3(0.0f, 3.0f, 0.0f));
		scene.light_position = spot.origin;
		LocalVector<VSM::MapData> maps;
		maps.push_back(VSM::map_data_face(VSM::MAP_KIND_SPOT, 0, spot, 10.0f, 60.0f));
		scene.set_maps(maps);
		scene.allocate(0, 0);
		scene.fill();

		const uint32_t flags = VSM::LIGHT_FLAGS_SAMPLE | (1u << VSM::LIGHT_FLAGS_COUNT_SHIFT);
		VSM::ProjectionInput in = scene.input();
		in.footprint = 0.01f;
		in.rays = 8u;
		in.steps = 6u;
		in.noise = Vector2(0.23f, 0.79f);
		uint32_t traced = 99u;
		in.out_rays_traced = &traced;

		// Fully lit receiver outside slab shadow: 2 probe rays agree -> 1.0, 2 rays traced.
		in.adaptive_rays = true;
		in.penumbra_tile = false;
		in.skip_backface = true;
		CHECK(VSM::shadow_local(in, 0, flags, Vector3(2.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), spot.origin, 0.08f) == doctest::Approx(1.0f));
		CHECK(traced == 2u);

		// Fully shadowed receiver directly under slab: 2 probe rays agree -> 0.0, 2 rays traced.
		CHECK(VSM::shadow_local(in, 0, flags, Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), spot.origin, 0.08f) == doctest::Approx(0.0f));
		CHECK(traced == 2u);

		// Penumbra tile forces all 8 rays.
		in.penumbra_tile = true;
		CHECK(VSM::shadow_local(in, 0, flags, Vector3(2.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), spot.origin, 0.08f) == doctest::Approx(1.0f));
		CHECK(traced == 8u);

		// Back-facing normal skips SMRT (0 rays, 0.0).
		in.penumbra_tile = false;
		in.skip_backface = true;
		CHECK(VSM::shadow_local(in, 0, flags, Vector3(2.0f, 0.0f, 0.0f), Vector3(0.0f, -1.0f, 0.0f), spot.origin, 0.08f) == doctest::Approx(0.0f));
		CHECK(traced == 0u);

		// Backlight / transmittance / SSS exemption (skip_backface = false) still traces SMRT on N.L <= 0.
		in.skip_backface = false;
		CHECK(VSM::shadow_local(in, 0, flags, Vector3(2.0f, 0.0f, 0.0f), Vector3(0.0f, -1.0f, 0.0f), spot.origin, 0.08f) == doctest::Approx(1.0f));
		CHECK(traced == 2u);
	}

	// Finite-size lights on grazing receivers (-A < N.L <= 0): skip_backface = true must preserve
	// unoccluded illumination when the light's angular/spherical horizon offset A exceeds -N.L, and
	// still cull strictly back-facing receivers (N.L <= -A) and hard lights (size == 0, N.L <= 0).
	{
		const float size_15 = 1.0f - Math::cos(Math::deg_to_rad(15.0f));
		const float tan_15 = VSM::directional_tan_half_angle(size_15);
		CHECK(VSM::directional_horizon_offset(0.0f) == doctest::Approx(0.0f));
		CHECK(VSM::directional_horizon_offset(tan_15) == doctest::Approx(size_15).epsilon(1e-5f));
		CHECK(VSM::local_horizon_offset(0.0f, 2.0f) == doctest::Approx(0.0f));
		const float expected_local_a = 1.0f - 1.0f / std::sqrt(1.0f + (0.6f / 2.0f) * (0.6f / 2.0f));
		CHECK(VSM::local_horizon_offset(0.6f, 2.0f) == doctest::Approx(expected_local_a).epsilon(1e-5f));

		// Directional: light shines along (0, -1, 0), so toward = (0, 1, 0). A normal tilted 1 deg
		// below the horizon gives N.L = -sin(1 deg) = -0.01745 > -size_15 (-0.03407).
		const uint32_t count = 3;
		ProjectionScene dir_scene;
		dir_scene.set_maps(TestVirtualShadowMapProjection::sun_levels(count));
		dir_scene.allocate(0, 2);
		dir_scene.fill();
		const uint32_t dir_flags = VSM::light_flags(VSM::MAP_KIND_DIRECTIONAL, count);
		VSM::ProjectionInput din = dir_scene.input();
		din.footprint = std::ldexp(1.0f, -8);
		din.rays = 8u;
		din.steps = 6u;
		din.noise = Vector2(0.37f, 0.61f);
		din.adaptive_rays = true;
		din.penumbra_tile = false;
		din.skip_backface = true;
		uint32_t traced = 99u;
		din.out_rays_traced = &traced;

		const Vector3 grazing_in = Vector3(std::cos(Math::deg_to_rad(1.0f)), -std::sin(Math::deg_to_rad(1.0f)), 0.0f).normalized();
		const Vector3 grazing_out = Vector3(std::cos(Math::deg_to_rad(3.0f)), -std::sin(Math::deg_to_rad(3.0f)), 0.0f).normalized();
		CHECK(VSM::shadow_directional(din, 0, dir_flags, Vector3(1.5f, 0.0f, 0.0f), grazing_in, tan_15) == doctest::Approx(1.0f));
		CHECK(traced == 2u);
		CHECK(VSM::shadow_directional(din, 0, dir_flags, Vector3(0.0f, 0.0f, 0.0f), grazing_in, tan_15) == doctest::Approx(0.0f));
		CHECK(traced == 2u);
		// Beyond -A (-sin(3 deg) = -0.0523 < -0.0341) or hard sun (tan=0): culled with 0 rays.
		CHECK(VSM::shadow_directional(din, 0, dir_flags, Vector3(1.5f, 0.0f, 0.0f), grazing_out, tan_15) == doctest::Approx(0.0f));
		CHECK(traced == 0u);
		CHECK(VSM::shadow_directional(din, 0, dir_flags, Vector3(1.5f, 0.0f, 0.0f), grazing_in, 0.0f) == doctest::Approx(0.0f));
		CHECK(traced == 0u);

		// Local spot/omni: light at (0, 3, 0), unoccluded receiver at (2, 0, 0) (distance sqrt(13)).
		ProjectionScene loc_scene;
		const Transform3D spot(Basis::looking_at(Vector3(0.0f, -1.0f, 0.0f), Vector3(0.0f, 0.0f, -1.0f)), Vector3(0.0f, 3.0f, 0.0f));
		loc_scene.light_position = spot.origin;
		LocalVector<VSM::MapData> maps;
		maps.push_back(VSM::map_data_face(VSM::MAP_KIND_SPOT, 0, spot, 10.0f, 60.0f));
		loc_scene.set_maps(maps);
		loc_scene.allocate(0, 0);
		loc_scene.fill();
		const uint32_t loc_flags = VSM::LIGHT_FLAGS_SAMPLE | (1u << VSM::LIGHT_FLAGS_COUNT_SHIFT);
		VSM::ProjectionInput lin = loc_scene.input();
		lin.footprint = 0.01f;
		lin.rays = 8u;
		lin.steps = 6u;
		lin.noise = Vector2(0.23f, 0.79f);
		lin.adaptive_rays = true;
		lin.penumbra_tile = false;
		lin.skip_backface = true;
		lin.out_rays_traced = &traced;

		const Vector3 recv(2.0f, 0.0f, 0.0f);
		const Vector3 ldir = (spot.origin - recv).normalized();
		const Vector3 tang = ldir.cross(Vector3(0.0f, 0.0f, 1.0f)).normalized();
		// Radius 1.2m at distance sqrt(13)=3.6056m -> A = 1 - 1/sqrt(1 + 0.1108) = 0.0511.
		// Tilted 1.5 deg past horizon -> N.L = -0.0262 > -0.0511 (lit); 5 deg -> -0.0872 < -0.0511 (culled).
		const Vector3 loc_grazing_in = (tang * std::cos(Math::deg_to_rad(1.5f)) - ldir * std::sin(Math::deg_to_rad(1.5f))).normalized();
		const Vector3 loc_grazing_out = (tang * std::cos(Math::deg_to_rad(5.0f)) - ldir * std::sin(Math::deg_to_rad(5.0f))).normalized();
		CHECK(VSM::shadow_local(lin, 0, loc_flags, recv, loc_grazing_in, spot.origin, 1.2f) == doctest::Approx(1.0f));
		CHECK(traced == 2u);
		CHECK(VSM::shadow_local(lin, 0, loc_flags, recv, loc_grazing_out, spot.origin, 1.2f) == doctest::Approx(0.0f));
		CHECK(traced == 0u);
		CHECK(VSM::shadow_local(lin, 0, loc_flags, recv, loc_grazing_in, spot.origin, 0.0f) == doctest::Approx(0.0f));
		CHECK(traced == 0u);
	}
}

TEST_CASE("[VSM] Screen-space smart shadow bias catches contact occluders without flat-wall self-shadowing or far halos") {
	using VSM = RendererVirtualShadowMapStorage;
	// Close rock/root contact occluder (8 cm in front of a 10 m ray) is caught immediately.
	CHECK(VSM::screen_space_receiver_sample_occluded(10.0f, 9.92f, 0.01f, 10.0f, 0.8f, 0.7f));
	// Sub-millimeter depth jitter on the receiver's own plane does not self-shadow.
	CHECK_FALSE(VSM::screen_space_receiver_sample_occluded(10.0f, 9.995f, 0.01f, 10.0f, 0.8f, 0.7f));
	// Steep grazing wall (n_dot_v = 0.15, footprint = 0.02 m -> pixel_z_tol ~ 0.13 m) rejects a 5 cm depth step.
	CHECK_FALSE(VSM::screen_space_receiver_sample_occluded(10.0f, 9.95f, 0.02f, 10.0f, 0.15f, 0.7f));
	// Foreground occluder 2 m in front of a 10 m background rock exceeds surface thickness (0.25 m) -> no false halo.
	CHECK_FALSE(VSM::screen_space_receiver_sample_occluded(10.0f, 8.0f, 0.01f, 10.0f, 0.8f, 0.7f));
	// A surface 25 cm in front is within a wide view's thickness there. Through a lens that sees a tenth of that height it
	// is a separate object: no false shadow around it.
	CHECK(VSM::screen_space_receiver_sample_occluded(10.0f, 9.75f, 0.001f, 10.0f, 0.8f, 0.7f));
	CHECK_FALSE(VSM::screen_space_receiver_sample_occluded(10.0f, 9.75f, 0.001f, 1.0f, 0.8f, 0.7f));
	const float footprint_75 = 2.0f * Math::tan(Math::deg_to_rad(37.5f)) / 1080.0f;
	CHECK(VSM::screen_space_receiver_reach(20.0f * footprint_75, 1080, 20.0f) == doctest::Approx(20.0f));
	CHECK(VSM::screen_space_receiver_reach(2.0f * footprint_75, 1080, 20.0f) == doctest::Approx(2.0f));
	// A view 107.5 degrees high keeps the depth: 25 cm in front of a wall 5 m away is a separate object, as before.
	const float footprint_wide = 2.0f * Math::tan(Math::deg_to_rad(53.75f)) / 1080.0f;
	const float wide_reach = VSM::screen_space_receiver_reach(5.0f * footprint_wide, 1080, 5.0f);
	CHECK(wide_reach == doctest::Approx(5.0f));
	CHECK_FALSE(VSM::screen_space_receiver_sample_occluded(5.0f, 4.75f, 0.001f, wide_reach, 0.8f, 0.7f));
	// An orthographic view has no such limit.
	CHECK(VSM::screen_space_receiver_reach(20.0f * footprint_75, 1080, INFINITY) == doctest::Approx(20.0f));
	// Surface behind the ray never occludes.
	CHECK_FALSE(VSM::screen_space_receiver_sample_occluded(10.0f, 10.2f, 0.01f, 10.0f, 0.8f, 0.7f));

	// Smart bias advance tightens SMRT bias to 0.45 and caps receiver advance by footprint when clear_dist > 0.
	float bias_scale = 0.0f;
	CHECK(VSM::screen_space_smart_bias_advance(0.0f, 0.02f, bias_scale) == doctest::Approx(0.0f));
	CHECK(bias_scale == doctest::Approx(1.0f));
	const float adv = VSM::screen_space_smart_bias_advance(0.15f, 0.02f, bias_scale);
	CHECK(bias_scale == doctest::Approx(0.45f));
	CHECK(adv == doctest::Approx(0.04f)); // capped at 2.0 * footprint = 0.04 m
	const float small_adv = VSM::screen_space_smart_bias_advance(0.04f, 0.02f, bias_scale);
	CHECK(small_adv == doctest::Approx(0.02f)); // 0.50 * 0.04 m
}

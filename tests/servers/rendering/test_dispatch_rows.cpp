/**************************************************************************/
/*  test_dispatch_rows.cpp                                                */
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

TEST_FORCE_LINK(test_dispatch_rows)

#include "core/templates/local_vector.h"
#include "servers/rendering/renderer_rd/dispatch_rows_rd.h"
#include "servers/rendering/renderer_rd/effects/mega_lights.h"
#include "servers/rendering/renderer_rd/forward_clustered/nextgeo_cut.h"
#include "servers/rendering/renderer_rd/shaders/dispatch_rows_inc.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/ml_screen_trace.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/ml_trace_rays.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/ml_trace_rays_swrt.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/ml_trace_vsm.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/environment/nextgi_gather_sdf.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/nextgeo/cluster_cull.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/nextgeo/instance_cull.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/nextgeo/multimesh_expand.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/nextgeo/nextgeo_dynamic_wind.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/nextgeo/raster_features_inc.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/vsm_allocate_pages.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/vsm_instance_cull.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/vsm_raster_sw.glsl.gen.h"
#include "servers/rendering/storage/virtual_shadow_map_storage.h"

#include "modules/modules_enabled.gen.h"

#ifdef MODULE_GLSLANG_ENABLED
#include "modules/glslang/shader_compile.h"
#endif

namespace TestDispatchRows {

using RendererRD::DispatchRows;
using RendererRD::MegaLights;

// MegaLights' visibility resolve at Epic 1080p, and a full VSM page pool.
static_assert(DispatchRows::groups_x(259200u, 32768u) == 32768u && DispatchRows::groups_y(259200u, 32768u) == 8u);
static_assert(DispatchRows::groups_x(65536u, 32768u) == 32768u && DispatchRows::groups_y(65536u, 32768u) == 2u);
static_assert(DispatchRows::groups_x(32768u, 32768u) == 32768u && DispatchRows::groups_y(32768u, 32768u) == 1u);
static_assert(DispatchRows::groups_x(0u, 32768u) == 0u && DispatchRows::groups_y(0u, 32768u) == 1u);

// The full VSM pool's dirty pages fit two rows, and the request passes stay one row.
static_assert(DispatchRows::groups_y(RendererVirtualShadowMapStorage::POOL_MAX_PAGES, DispatchRows::DEFAULT_ROW_GROUPS) <= 2u);
static_assert(RendererVirtualShadowMapStorage::request_dispatch_groups(UINT32_MAX, RendererVirtualShadowMapStorage::request_capacity(RendererVirtualShadowMapStorage::POOL_MAX_PAGES)) <= DispatchRows::MAX_GROUPS_PER_DIMENSION);
// NextGeo's fixed-size one-dimensional passes stay within one dimension's limit without rows.
static_assert((NextGeoCut::NODE_CAPACITY + 63u) / 64u <= DispatchRows::MAX_GROUPS_PER_DIMENSION);
static_assert((NextGeoCut::GROUP_CAPACITY + 63u) / 64u <= DispatchRows::MAX_GROUPS_PER_DIMENSION);
static_assert((NextGeoCut::PHASE2_CLUSTER_BASE + 63u) / 64u <= DispatchRows::MAX_GROUPS_PER_DIMENSION);

TEST_CASE("[DispatchRows] One-dimensional lists run as rows within 65,535 groups per dimension (#330)") {
	const uint32_t row_widths[] = { 1u, 3u, 64u, 32768u, 65535u };
	const uint32_t group_counts[] = { 0u, 1u, 2u, 63u, 64u, 65u, 32767u, 32768u, 32769u, 65535u, 65536u, 65537u, 259200u, 1036800u, 1u << 26 };
	for (const uint32_t row : row_widths) {
		for (const uint32_t groups : group_counts) {
			const uint64_t rows_needed = groups == 0u ? 1u : (uint64_t(groups) + row - 1u) / row;
			if (rows_needed > DispatchRows::MAX_GROUPS_PER_DIMENSION) {
				continue;
			}
			const uint32_t x = DispatchRows::groups_x(groups, row);
			const uint32_t y = DispatchRows::groups_y(groups, row);
			CHECK(x <= row);
			CHECK(x <= DispatchRows::MAX_GROUPS_PER_DIMENSION);
			CHECK(y >= 1u);
			CHECK(y <= DispatchRows::MAX_GROUPS_PER_DIMENSION);
			CHECK(uint64_t(y) == rows_needed);
			if (groups <= row) {
				CHECK(x == groups);
				CHECK(y == 1u);
			}
			if (y > 1u) {
				// A fixed row: the flat index y * row + x needs no X from the shader.
				CHECK(x == row);
			}
			CHECK(uint64_t(x) * y >= groups);
			if (groups > 0u) {
				CHECK(uint64_t(x) * y - groups < row);
			}
		}
	}
}

TEST_CASE("[DispatchRows] Every group of the list runs exactly once (#330)") {
	const uint32_t row_widths[] = { 1u, 3u, 64u, 32768u };
	const uint32_t group_counts[] = { 1u, 2u, 3u, 4u, 64u, 65u, 193u, 32769u, 65536u, 70001u };
	LocalVector<uint8_t> taken;
	for (const uint32_t row : row_widths) {
		for (const uint32_t groups : group_counts) {
			if ((groups - 1u) / row + 1u > DispatchRows::MAX_GROUPS_PER_DIMENSION) {
				continue;
			}
			const uint32_t x = DispatchRows::groups_x(groups, row);
			const uint32_t y = DispatchRows::groups_y(groups, row);
			taken.clear();
			taken.resize_initialized(groups);
			uint32_t idle = 0u;
			bool once = true;
			// What dispatch_rows_group() returns for group (gx, gy); the shader skips flat groups past the list.
			for (uint32_t gy = 0u; gy < y; gy++) {
				for (uint32_t gx = 0u; gx < x; gx++) {
					const uint64_t flat = uint64_t(gy) * row + gx;
					if (flat >= groups) {
						idle++;
						continue;
					}
					once = once && taken[flat] == 0u;
					taken[flat] = 1u;
				}
			}
			CHECK_MESSAGE(once, vformat("%d groups in rows of %d", groups, row));
			bool all = true;
			for (uint32_t i = 0u; i < groups; i++) {
				all = all && taken[i] == 1u;
			}
			CHECK_MESSAGE(all, vformat("%d groups in rows of %d", groups, row));
			CHECK(idle == uint64_t(x) * y - groups);
		}
	}
}

TEST_CASE("[DispatchRows] The debug row width and the GLSL copy (#330)") {
	CHECK(DispatchRows::parse_row_groups("") == 0u);
	CHECK(DispatchRows::parse_row_groups("0") == 0u);
	CHECK(DispatchRows::parse_row_groups("abc") == 0u);
	CHECK(DispatchRows::parse_row_groups("-5") == 0u);
	CHECK(DispatchRows::parse_row_groups("3.5") == 0u);
	CHECK(DispatchRows::parse_row_groups("65536") == 0u);
	CHECK(DispatchRows::parse_row_groups("1") == 1u);
	CHECK(DispatchRows::parse_row_groups(" 64 ") == 64u);
	CHECK(DispatchRows::parse_row_groups("65535") == 65535u);

	const uint32_t row = DispatchRows::row_groups();
	CHECK(row >= 1u);
	CHECK(row <= DispatchRows::MAX_GROUPS_PER_DIMENSION);
	CHECK(DispatchRows::glsl_define() == vformat("\n#define DISPATCH_ROW_GROUPS %du\n", row));

	// One row width across the codebase: NextGeo's software raster rows use the same.
	CHECK(DispatchRows::DEFAULT_ROW_GROUPS == 32768u);
	CHECK(String(raster_features_inc_shader_glsl).contains("const uint NEXTGEO_SW_DISPATCH_WIDTH = 32768u;"));

	// The GLSL copy computes what groups_x(), groups_y() and the flat index compute.
	const String glsl = dispatch_rows_inc_shader_glsl;
	CHECK(glsl.contains("return gl_WorkGroupID.y * DISPATCH_ROW_GROUPS + gl_WorkGroupID.x;"));
	CHECK(glsl.contains("uint rows = p_groups == 0u ? 1u : (p_groups - 1u) / DISPATCH_ROW_GROUPS + 1u;"));
	CHECK(glsl.contains("return uvec2(min(p_groups, DISPATCH_ROW_GROUPS), min(rows, 65535u));"));
	CHECK(glsl.contains("#error"));
}

#ifdef MODULE_GLSLANG_ENABLED
// Builds every variant of p_shader, compiles each compute stage with glslang, and returns the compute sources.
static LocalVector<String> _compile_variants(ShaderRD &p_shader, const String &p_name) {
	LocalVector<String> sources_out;
	const RID version = p_shader.version_create(false);
	REQUIRE(version.is_valid());
	for (int64_t v = 0; v < p_shader.get_variant_count(); v++) {
		const Vector<String> sources = p_shader.version_build_variant_stage_sources(version, int(v));
		REQUIRE(sources.size() > int(RenderingDeviceCommons::SHADER_STAGE_COMPUTE));
		const String &source = sources[RenderingDeviceCommons::SHADER_STAGE_COMPUTE];
		sources_out.push_back(source);
		String error;
		const Vector<uint8_t> spirv = compile_glslang_shader(RenderingDeviceCommons::SHADER_STAGE_COMPUTE, source,
				RenderingDeviceCommons::SHADER_LANGUAGE_VULKAN_VERSION_1_1, RenderingDeviceCommons::SHADER_SPIRV_VERSION_1_6, &error);
		CHECK_MESSAGE(!spirv.is_empty(), vformat("%s variant %d: %s", p_name, v, error));
	}
	p_shader.version_free(version);
	return sources_out;
}

static bool _all_contain(const LocalVector<String> &p_sources, const String &p_text) {
	for (const String &source : p_sources) {
		if (!source.contains(p_text)) {
			return false;
		}
	}
	return !p_sources.is_empty();
}

static bool _none_contain(const LocalVector<String> &p_sources, const String &p_text) {
	for (const String &source : p_sources) {
		if (source.contains(p_text)) {
			return false;
		}
	}
	return true;
}

TEST_CASE("[DispatchRows] Every shader that runs as rows compiles with the row width, as the renderer initializes it (#330)") {
	const String rows = DispatchRows::glsl_define();
	const String vsm = RendererVirtualShadowMapStorage::get_glsl_defines();
	const String group = "dispatch_rows_group() * 64u + gl_LocalInvocationID.x";

	SUBCASE("MegaLights visibility chain") {
		// The runtime and the shader bake take the variants from these getters.
		for (const String &variant : MegaLights::get_screen_trace_shader_variant_defines()) {
			CHECK(variant.contains(rows));
		}
		for (const String &variant : MegaLights::get_trace_rays_shader_variant_defines()) {
			CHECK(variant.contains(rows));
		}
		CHECK(MegaLights::get_trace_rays_swrt_shader_variant_defines()[0].contains(rows));
		CHECK(MegaLights::get_trace_vsm_shader_variant_defines()[0].contains(rows));

		MlScreenTraceShaderRD screen;
		screen.initialize(MegaLights::get_screen_trace_shader_variant_defines());
		const LocalVector<String> screen_sources = _compile_variants(screen, "MlScreenTraceShaderRD");
		REQUIRE(screen_sources.size() == 4u);
		CHECK(screen_sources[1].contains("ml_vis_indirect.data[0] = uvec4(dispatch_rows_args((ray_count + 63u) / 64u), 1u, 0u);"));
		CHECK(screen_sources[1].contains("ml_vis_indirect.data[1] = uvec4(dispatch_rows_args((vsm_count + 63u) / 64u), 1u, 0u);"));
		CHECK(screen_sources[3].contains("uint s_idx = " + group + ";"));

		MlTraceRaysShaderRD trace;
		trace.initialize(MegaLights::get_trace_rays_shader_variant_defines());
		const LocalVector<String> trace_sources = _compile_variants(trace, "MlTraceRaysShaderRD");
		CHECK(_all_contain(trace_sources, "uint ray_idx = " + group + ";"));
		CHECK(_none_contain(trace_sources, "gl_NumWorkGroups"));

		MlTraceRaysSwrtShaderRD swrt;
		swrt.initialize(MegaLights::get_trace_rays_swrt_shader_variant_defines());
		const LocalVector<String> swrt_sources = _compile_variants(swrt, "MlTraceRaysSwrtShaderRD");
		CHECK(_all_contain(swrt_sources, "uint ray_idx = " + group + ";"));
		CHECK(_none_contain(swrt_sources, "gl_NumWorkGroups"));

		MlTraceVsmShaderRD trace_vsm;
		trace_vsm.initialize(MegaLights::get_trace_vsm_shader_variant_defines(), vsm);
		const LocalVector<String> vsm_sources = _compile_variants(trace_vsm, "MlTraceVsmShaderRD");
		CHECK(_all_contain(vsm_sources, "uint vsm_idx = " + group + ";"));
		CHECK(_none_contain(vsm_sources, "gl_NumWorkGroups"));
	}

	SUBCASE("VSM dirty-page lists") {
		// VirtualShadowMapStorage::_ensure_marking_shaders().
		VsmAllocatePagesShaderRD allocate;
		allocate.initialize(Vector<String>({ "\n#define MODE_UPDATE\n", "\n#define MODE_SCAN\n", "\n#define MODE_SCATTER\n", "\n#define MODE_ASSIGN\n",
									"\n#define MODE_MAPS\n", "\n#define MODE_EMIT\n", "\n#define MODE_CLEAR\n", "\n#define MODE_DEFER_SCAN\n",
									"\n#define MODE_DEFER_APPLY\n" }),
				vsm + rows);
		const LocalVector<String> allocate_sources = _compile_variants(allocate, "VsmAllocatePagesShaderRD");
		REQUIRE(allocate_sources.size() == 9u);
		CHECK(allocate_sources[4].contains("uvec2 rows = dispatch_rows_args(totals[0]);"));
		CHECK(allocate_sources[4].contains("rows = dispatch_rows_args(total);\n		indirect.data[VSM_INDIRECT_ALL] = rows.x;\n		indirect.data[VSM_INDIRECT_ALL + 1u] = rows.y;"));
		CHECK(allocate_sources[6].contains("uint record = dispatch_rows_group();"));
		CHECK(_none_contain(allocate_sources, "gl_NumWorkGroups"));

		// NextGeoCut::_ensure_vsm().
		VsmRasterSwShaderRD raster_sw;
		raster_sw.initialize(Vector<String>({ vsm + rows, "\n#define MODE_HIZ_BUILD\n" + vsm + rows, "\n#define MODE_MARK_DYNAMIC_TEST\n" + vsm + rows }));
		const LocalVector<String> raster_sources = _compile_variants(raster_sw, "VsmRasterSwShaderRD");
		REQUIRE(raster_sources.size() == 3u);
		CHECK(raster_sources[1].contains("uint d = dispatch_rows_group();"));
		CHECK(_none_contain(raster_sources, "gl_NumWorkGroups"));

		// RenderForwardClustered::_ensure_vsm_cull().
		VsmInstanceCullShaderRD cull;
		cull.initialize(Vector<String>({ "\n#define MODE_CLEAR\n", "\n#define MODE_COUNT_BOXES\n", "\n#define MODE_COUNT_INSTANCES\n", "\n#define MODE_SCAN\n",
								"\n#define MODE_WRITE_BOXES\n", "\n#define MODE_WRITE_INSTANCES\n", "\n#define MODE_FIXUP\n" }),
				vsm + rows);
		const LocalVector<String> cull_sources = _compile_variants(cull, "VsmInstanceCullShaderRD");
		REQUIRE(cull_sources.size() == 7u);
		CHECK(cull_sources[0].contains("uint g = " + group + ";"));
		CHECK(cull_sources[1].contains("uint i = " + group + ";"));
		CHECK(cull_sources[2].contains("vsm_resolve_sub_batch(" + group + ", rec, sub)"));
		CHECK(cull_sources[4].contains("uint i = " + group + ";"));
		CHECK(cull_sources[5].contains("vsm_resolve_sub_batch(" + group + ", rec, sub)"));
		CHECK(cull_sources[6].contains("uint g = " + group + ";"));
		CHECK(_none_contain(cull_sources, "gl_GlobalInvocationID"));
		CHECK(DispatchRows::DEFAULT_ROW_GROUPS % 64u == 0u);
	}

	SUBCASE("NextGeo cut") {
		// NextGeoCut::_ensure_shaders(), _ensure_dynamic_wind() and _ensure_vsm().
		InstanceCullShaderRD instance;
		instance.initialize(Vector<String>({ "", "\n#define PHASE2\n", "\n#define SHADOW_VIEW\n", "\n#define ASSEMBLY_EXPAND\n" }), rows);
		const LocalVector<String> instance_sources = _compile_variants(instance, "InstanceCullShaderRD");
		REQUIRE(instance_sources.size() == 4u);
		CHECK(instance_sources[0].contains("uint index = " + group + ";"));
		CHECK(instance_sources[2].contains("uint index = " + group + ";"));
		CHECK(instance_sources[2].contains("uint view_idx = gl_WorkGroupID.z;"));
		CHECK(instance_sources[3].contains("uint index = " + group + ";"));

		MultimeshExpandShaderRD expand;
		expand.initialize(Vector<String>({ "" }), rows);
		CHECK(_all_contain(_compile_variants(expand, "MultimeshExpandShaderRD"), "uint elem = " + group + ";"));

		NextgeoDynamicWindShaderRD wind;
		wind.initialize(Vector<String>({ "" }), rows);
		CHECK(_all_contain(_compile_variants(wind, "NextgeoDynamicWindShaderRD"), "uint tid = " + group + ";"));

		ClusterCullShaderRD cluster;
		cluster.initialize(Vector<String>({ "", "\n#define CLUSTER_CULL\n", "\n#define CUT_HASH\n", "\n#define SHADOW_VIEW\n", "\n#define SHADOW_VIEW\n#define CLUSTER_CULL\n",
								   "\n#define SHADOW_VIEW\n#define CUT_HASH\n" }),
				rows);
		CHECK(_compile_variants(cluster, "ClusterCullShaderRD").size() == 6u);

		const String vsm_base = "\n#define VSM_VIEW\n" + vsm + rows;
		ClusterCullShaderRD vsm_cluster;
		vsm_cluster.initialize(Vector<String>({ vsm_base + "\n#define VSM_SETUP\n", vsm_base + "\n#define VSM_SEED\n", vsm_base, vsm_base + "\n#define CLUSTER_CULL\n",
				vsm_base + "\n#define VSM_DEFER\n" }));
		const LocalVector<String> vsm_cluster_sources = _compile_variants(vsm_cluster, "ClusterCullShaderRD (VSM)");
		REQUIRE(vsm_cluster_sources.size() == 5u);
		CHECK(vsm_cluster_sources[0].contains("uvec4(dispatch_rows_args(inst_groups), active_maps, 0u) : uvec4(0u, 1u, 1u, 0u);"));
		CHECK(vsm_cluster_sources[1].contains("uint record_idx = " + group + ";"));
		// Round zero addresses all active maps; retries launch just the selected range of Z layers.
		CHECK(vsm_cluster_sources[0].contains("vsm_counters.retry[NEXTGEO_VSM_RETRY_HDR_Z_BASE] = z_base;"));
		CHECK(vsm_cluster_sources[0].contains("uvec4(dispatch_rows_args(inst_groups), z_count, 0u)"));
		CHECK(vsm_cluster_sources[1].contains("uint dirty_map_slot = gl_WorkGroupID.z + ((vsm_push.round > 0u) ? vsm_counters.retry[NEXTGEO_VSM_RETRY_HDR_Z_BASE] : 0u);"));
		CHECK(_none_contain(vsm_cluster_sources, "gl_NumWorkGroups"));
	}

	SUBCASE("NextGI distance-field froxel cull") {
		// NextGISWRTTrace::_ensure_gpu().
		NextgiGatherSdfShaderRD gather;
		gather.initialize(Vector<String>({ "\n#define NEXTGI_SWRT_GATHER\n", "\n#define NEXTGI_SWRT_REFLECT\n", "\n#define NEXTGI_SWRT_FROXEL_MARK\n", "\n#define NEXTGI_SWRT_FROXEL_CULL\n" }));
		const LocalVector<String> gather_sources = _compile_variants(gather, "NextgiGatherSdfShaderRD");
		REQUIRE(gather_sources.size() == 4u);
		CHECK(gather_sources[3].contains("uint instance_index = froxel_cull_push.instance_base + gl_GlobalInvocationID.x;"));
	}
}

TEST_CASE("[DispatchRows] A shader that runs as rows does not compile without the row width (#330)") {
	MultimeshExpandShaderRD expand;
	expand.initialize(Vector<String>({ "" }));
	const RID version = expand.version_create(false);
	REQUIRE(version.is_valid());
	const Vector<String> sources = expand.version_build_variant_stage_sources(version, 0);
	expand.version_free(version);
	REQUIRE(sources.size() > int(RenderingDeviceCommons::SHADER_STAGE_COMPUTE));
	String error;
	ERR_PRINT_OFF;
	const Vector<uint8_t> spirv = compile_glslang_shader(RenderingDeviceCommons::SHADER_STAGE_COMPUTE, sources[RenderingDeviceCommons::SHADER_STAGE_COMPUTE],
			RenderingDeviceCommons::SHADER_LANGUAGE_VULKAN_VERSION_1_1, RenderingDeviceCommons::SHADER_SPIRV_VERSION_1_6, &error);
	ERR_PRINT_ON;
	CHECK(spirv.is_empty());
	CHECK(error.contains("DISPATCH_ROW_GROUPS"));
}
#endif // MODULE_GLSLANG_ENABLED

} // namespace TestDispatchRows

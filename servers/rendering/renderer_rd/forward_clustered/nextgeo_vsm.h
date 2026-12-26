/**************************************************************************/
/*  nextgeo_vsm.h                                                         */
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
#include "core/math/vector2.h"
#include "core/math/vector2i.h"
#include "core/math/vector3.h"
#include "core/math/vector4.h"
#include "core/string/ustring.h"
#include "core/templates/local_vector.h"
#include "servers/rendering/renderer_rd/forward_clustered/nextgeo_sw_raster.h"
#include "servers/rendering/storage/virtual_mesh_storage.h"
#include "servers/rendering/storage/virtual_shadow_map_storage.h"

#include <cmath>
#include <cstddef>

// GodotNext: vsm_nanite (#217, plan §21.3 contract S4, GV-3, GV-6).
//
// CPU reference and shared GPU buffer layouts for VSM x Nanite: per-page multi-view cluster culling,
// page-mip error metric (<= 1 shadow texel), 1-level per-page max-depth Hi-Z (8x8 cells per 64x64
// physical page), hybrid HW/SW rasterization with 32-bit imageAtomicMax, static/dynamic layer hook
// ready for #212, and programmable raster-bin integration shared with #155.
// Shaders: cluster_cull.glsl (VSM_VIEW), vsm_raster_nextgeo.glsl, vsm_raster_sw.glsl,
// raster_material_{hw,sw,inc}.glsl (NEXTGEO_RASTER_DEPTH_ONLY).
namespace RendererRD {

// Provisional values (documented in docs/godotnext/source-log/vsm.md; measured and tuned in PQ).
static constexpr float NEXTGEO_VSM_DEFAULT_SW_MAX_EDGE_TEXELS = 8.0f;
static constexpr float NEXTGEO_VSM_MAX_SW_EDGE_TEXELS = float(NEXTGEO_SW_FULL_PRECISION_EXTENT_PX);
static constexpr float NEXTGEO_VSM_DEFAULT_MAX_TEXEL_ERROR = 1.0f;

// Per-page 1-level Hi-Z: one 8x8 max-depth reduction per 64x64 physical page (8x8 cells per page,
// 256 B per physical page = 2 MiB at High / 8192 pages). Each cell holds the minimum reversed-Z
// packed uint32 (farthest linear depth) over its 8x8 static-layer texel block; 0 means empty/invalid.
static constexpr uint32_t NEXTGEO_VSM_HIZ_BLOCK_SHIFT = 3u;
static constexpr uint32_t NEXTGEO_VSM_HIZ_BLOCK_SIZE = 1u << NEXTGEO_VSM_HIZ_BLOCK_SHIFT; // 8 texels.
static constexpr uint32_t NEXTGEO_VSM_HIZ_PAGE_SIZE = RendererVirtualShadowMapStorage::PAGE_SIZE >> NEXTGEO_VSM_HIZ_BLOCK_SHIFT; // 8 cells.
static_assert(NEXTGEO_VSM_HIZ_PAGE_SIZE == 8u, "VSM Hi-Z page grid must stay 8x8 (64 threads per page).");

// Per-chain (directional / local) GPU compaction capacities. Sized so real-world 10M+ triangle scenes
// (Intel Sponza, Bistro) warm-cache all initial dirty pages in a single frame without BVH node overflow
// triggering permanent VSM_ENTRY_SCROLLED redraw loops.
static constexpr uint32_t NEXTGEO_VSM_NODE_CAPACITY = 1u << 21; // 2,097,152 (record, node, dirty_idx) entries.
static constexpr uint32_t NEXTGEO_VSM_GROUP_CAPACITY = 1u << 20; // 1,048,576 (record, group, dirty_idx) entries.
static constexpr uint32_t NEXTGEO_VSM_CLUSTER_CAPACITY = 1u << 20; // 1,048,576 (cluster, page) pairs (< 2^21 for #155 bin packing).
static_assert(NEXTGEO_VSM_CLUSTER_CAPACITY <= (1u << 21), "VSM cluster capacity must fit in 21-bit raster-bin entry index.");

// Adaptive per-chain dirty-page slice bounds for Nanite VSM culling. Starts at MAX (4096 pages/frame)
// so non-overflowing frames rasterize every cleared dirty page immediately without leaving unshadowed
// tiles, halves from the active page count whenever any VSM queue overflows, holds while draining a
// dense burst cleanly, and ramps back up to MAX once the burst finishes. Prevents both post-clear
// unshadowed tile flashes and overflow livelock with zero extra VRAM.
static constexpr uint32_t NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX = 4096u;
static constexpr uint32_t NEXTGEO_VSM_DIRTY_PAGE_SLICE_MIN = 1u;

// GodotNext: vsm_overflow_retry (#336). GPU-driven retry rounds after a chain's cull overflows so
// dropped pages finish with exact depth in the same view instead of shading lit for a frame.
// Dense foliage can overflow the first retry too. Let high-quality captures
// drain the remaining pages in smaller batches without enlarging the queues.
static constexpr uint32_t NEXTGEO_VSM_RETRY_ROUNDS_MAX = 8u;
static constexpr uint32_t NEXTGEO_VSM_RETRY_ROUNDS_DEFAULT = 2u;
static constexpr uint32_t NEXTGEO_VSM_RETRY_BLOCK_COUNT = NEXTGEO_VSM_RETRY_ROUNDS_MAX + 1u;
static constexpr uint32_t NEXTGEO_VSM_RETRY_MASK_WORDS = NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX / 32u; // 128 words = 4096 bits.
static constexpr uint32_t NEXTGEO_VSM_RETRY_HDR_ACTIVE = 0u;
static constexpr uint32_t NEXTGEO_VSM_RETRY_HDR_D_BEGIN = 1u;
static constexpr uint32_t NEXTGEO_VSM_RETRY_HDR_SLICE = 2u;
static constexpr uint32_t NEXTGEO_VSM_RETRY_HDR_Z_BASE = 3u;
static constexpr uint32_t NEXTGEO_VSM_RETRY_HDR_Z_COUNT = 4u;
static constexpr uint32_t NEXTGEO_VSM_RETRY_HDR_K = 5u;
static constexpr uint32_t NEXTGEO_VSM_RETRY_HDR_PENDING = 6u;
static constexpr uint32_t NEXTGEO_VSM_RETRY_HDR_RESIDUAL_PAGES = 7u;
static constexpr uint32_t NEXTGEO_VSM_RETRY_HDR_ROUNDS_ACTIVE = 8u;
static constexpr uint32_t NEXTGEO_VSM_RETRY_HDR_RETRY_PAGES_ACCUM = 9u;
static constexpr uint32_t NEXTGEO_VSM_RETRY_HDR_RETRY_OVF_ACCUM = 10u;
static constexpr uint32_t NEXTGEO_VSM_RETRY_HDR_WORDS = 12u;
static constexpr uint32_t NEXTGEO_VSM_RETRY_S_BASE = NEXTGEO_VSM_RETRY_HDR_WORDS; // 12..139
static constexpr uint32_t NEXTGEO_VSM_RETRY_F_BASE = NEXTGEO_VSM_RETRY_S_BASE + NEXTGEO_VSM_RETRY_MASK_WORDS; // 140..267
static constexpr uint32_t NEXTGEO_VSM_RETRY_P_BASE = NEXTGEO_VSM_RETRY_F_BASE + NEXTGEO_VSM_RETRY_MASK_WORDS; // 268..395
static constexpr uint32_t NEXTGEO_VSM_RETRY_WORDS = NEXTGEO_VSM_RETRY_P_BASE + NEXTGEO_VSM_RETRY_MASK_WORDS; // 396
static_assert(NEXTGEO_VSM_RETRY_MASK_WORDS == 128u, "Retry bitmasks must cover all 4096 slice pages.");
static_assert((NEXTGEO_VSM_RETRY_WORDS & 3u) == 0u, "Retry region must be 16-byte aligned.");

enum NextGeoVSMChain : uint32_t {
	NEXTGEO_VSM_CHAIN_DIRECTIONAL = 0u,
	NEXTGEO_VSM_CHAIN_LOCAL = 1u,
	NEXTGEO_VSM_CHAIN_COUNT = 2u,
};

enum NextGeoVSMCullFlags : uint32_t {
	NEXTGEO_VSM_CULL_FLAG_HIZ = 1u << 0, // Test cached pages against previous-frame static Hi-Z.
	NEXTGEO_VSM_CULL_FLAG_PROGRAMMABLE_BINS = 1u << 1, // Route programmable-bin surfaces via #155 bins.
	NEXTGEO_VSM_CULL_FLAG_DYNAMIC_HOOK = 1u << 2, // Step 6 hook (#212): route moving/WPO instances to layer 1.
	NEXTGEO_VSM_CULL_FLAG_COUNT_SW_WRITES = 1u << 3, // Accumulate SW texel writes for telemetry.
	NEXTGEO_VSM_CULL_FLAG_TESSELLATION = 1u << 4, // GodotNext: nextgeo_tessellation (#163): dice displaced clusters on this chain.
	NEXTGEO_VSM_CULL_FLAG_VOXELS = 1u << 5, // GodotNext: nextgeo_voxels (#165): swap coarse voxelized groups for sparse 4^3 bricks.
};

enum NextGeoVSMMapMetaFlags : uint32_t {
	NEXTGEO_VSM_MAP_META_REVERSE_CULL = 1u << 0,
	NEXTGEO_VSM_MAP_META_ACTIVE = 1u << 1,
};

struct NextGeoVSMMapMeta {
	uint32_t cull_mask = 0u;
	uint32_t flags = 0u;
	uint32_t pad0 = 0u;
	uint32_t pad1 = 0u;
};
static_assert(sizeof(NextGeoVSMMapMeta) == 16, "NextGeoVSMMapMeta must stay 16 bytes.");

struct NextGeoVSMParams {
	uint32_t table_maps = 0u;
	uint32_t pool_pages = 0u;
	uint32_t grid_width = 0u;
	uint32_t record_count = 0u;

	uint32_t dirty_begin = 0u;
	uint32_t dirty_end = 0u;
	uint32_t node_capacity = 0u;
	uint32_t group_capacity = 0u;

	uint32_t cluster_capacity = 0u;
	uint32_t cull_flags = 0u;
	uint32_t chain_index = 0u;
	uint32_t bucket_table_words = 0u;

	float max_texel_error = NEXTGEO_VSM_DEFAULT_MAX_TEXEL_ERROR;
	float lod_bias = 1.0f;
	float sw_max_edge_texels = NEXTGEO_VSM_DEFAULT_SW_MAX_EDGE_TEXELS;
	float dicing_rate = 2.0f; // GodotNext: nextgeo_tessellation (#163). Shadow texels per diced edge.

	float camera_position[4] = {}; // xyz = camera position, w = min_caster_texels (<= 0 disables).
	uint32_t bin_features[68] = {}; // Indexed by bin 0..64, padded to 16 bytes.

	// GodotNext: vsm_dirty_slice_order (#335). GODOT_DEV_VSM_DIRTY_PAGE_SLICE (debug builds): VSM_SETUP caps each
	// chain's dirty-page slice to it; 0 leaves the slice as it adapts. Appended, so no earlier offset moves.
	uint32_t dirty_page_slice_cap = 0u;
	// GodotNext: vsm_overflow_retry (#336). Up to NEXTGEO_VSM_RETRY_ROUNDS_MAX GPU retry rounds after round 0 overflows.
	uint32_t retry_rounds = 0u;
	uint32_t pad1 = 0u;
	uint32_t pad2 = 0u;
};
static_assert(sizeof(NextGeoVSMParams) == 368, "NextGeoVSMParams must match GLSL std430 layout (368 bytes).");
static_assert(offsetof(NextGeoVSMParams, bin_features) == 80, "bin_features must stay at byte 80.");
static_assert(offsetof(NextGeoVSMParams, dirty_page_slice_cap) == 352, "dirty_page_slice_cap must follow bin_features at byte 352.");
static_assert(offsetof(NextGeoVSMParams, retry_rounds) == 356, "retry_rounds must stay at byte 356.");

struct NextGeoVSMCounters {
	uint32_t dirty_pages = 0u; // 0
	uint32_t seeded_pairs = 0u; // 1
	uint32_t bvh_level_counts[8] = {}; // 2..9
	uint32_t group_count = 0u; // 10
	uint32_t cluster_count = 0u; // 11
	uint32_t sw_clusters = 0u; // 12
	uint32_t hw_clusters = 0u; // 13
	uint32_t prog_sw_clusters = 0u; // 14
	uint32_t prog_hw_clusters = 0u; // 15
	uint32_t hiz_culled_nodes = 0u; // 16
	uint32_t hiz_culled_clusters = 0u; // 17
	uint32_t overflow = 0u; // 18
	uint32_t redraw_marks = 0u; // 19
	uint32_t sw_writes = 0u; // 20
	uint32_t sink = 0u; // 21 (#277 D3D12 GBV atomic sink)
	uint32_t hiz_pages_built = 0u; // 22
	// GodotNext: vsm_caching (#212). Per-layer cluster counts and ALWAYS-mode layer-0 invariant counter.
	uint32_t static_clusters = 0u; // 23
	uint32_t dynamic_clusters = 0u; // 24
	uint32_t always_layer0_clusters = 0u; // 25
	// GodotNext: nextgeo_masked_two_sided (#153). Clusters demoted from programmable to FIXED bin past programmable_raster_distance.
	uint32_t distance_fixed_clusters = 0u; // 26
	// GodotNext: nextgeo_vertex_offset (#164). WPO clusters demoted to FIXED past vertex_offset_disable_distance and clamped vertices.
	uint32_t vertex_offset_distance_fixed = 0u; // 27
	uint32_t vertex_offset_clamped = 0u; // 28
	// GodotNext: nextgeo_voxels (#165). Voxel brick-page pairs emitted and SW texels written.
	uint32_t voxel_bricks = 0u; // 29
	uint32_t voxel_writes = 0u; // 30
	// Persistent adaptive dirty-page slice for this chain (updated in VSM_SETUP across frames).
	uint32_t dirty_page_slice = 0u; // 31
	// GodotNext: vsm_dirty_slice_order (#335). Written by VSM_SETUP only (nextgeo_vsm_setup_run_totals()): the dirty
	// pages it launched VSM_DEFER with in the view, and run totals that nothing clears, so the readbacks that
	// _request_vsm_stats() skips while a ring slot is pending lose no deferral or overflow. overflow_total holds every
	// earlier view's overflow: overflow_total + overflow counts them all.
	uint32_t deferred_pages = 0u; // 32
	uint32_t deferred_pages_total = 0u; // 33
	uint32_t overflow_total = 0u; // 34
	// GodotNext: vsm_partial_pages (#336). Per view, zeroed by VSM_SETUP: the pages vsm_ng_mark_overflow() marked partly
	// rendered first, and the partial markers VSM_DEFER cleared (nextgeo_vsm_defer_slice_pages()).
	uint32_t partial_pages = 0u; // 35
	uint32_t partial_deferred = 0u; // 36
	// GodotNext: vsm_overflow_retry (#336). Written by COMMIT (main block) and zeroed by VSM_SETUP(0).
	uint32_t retry_rounds_active = 0u; // 37
	uint32_t retry_pages = 0u; // 38
	uint32_t retry_overflow = 0u; // 39
};
static_assert(sizeof(NextGeoVSMCounters) == 160, "NextGeoVSMCounters must match GLSL layout (160 bytes).");
static constexpr uint32_t NEXTGEO_VSM_COUNTER_BUFFER_BYTES = sizeof(NextGeoVSMCounters) + NEXTGEO_VSM_RETRY_WORDS * sizeof(uint32_t);
static_assert(NEXTGEO_VSM_COUNTER_BUFFER_BYTES == 1744u, "VSM counter+retry block must stay 1744 bytes.");
static_assert(offsetof(NextGeoVSMCounters, retry_rounds_active) == 37 * sizeof(uint32_t), "retry_rounds_active word index must stay 37.");
static_assert(offsetof(NextGeoVSMCounters, retry_pages) == 38 * sizeof(uint32_t), "retry_pages word index must stay 38.");
static_assert(offsetof(NextGeoVSMCounters, retry_overflow) == 39 * sizeof(uint32_t), "retry_overflow word index must stay 39.");
static_assert(offsetof(NextGeoVSMCounters, cluster_count) == 11 * sizeof(uint32_t), "cluster_count word index must stay 11.");
static_assert(offsetof(NextGeoVSMCounters, sw_clusters) == 12 * sizeof(uint32_t), "sw_clusters word index must stay 12.");
static_assert(offsetof(NextGeoVSMCounters, sw_writes) == 20 * sizeof(uint32_t), "sw_writes word index must stay 20.");
static_assert(offsetof(NextGeoVSMCounters, sink) == 21 * sizeof(uint32_t), "sink word index must stay 21.");
static_assert(offsetof(NextGeoVSMCounters, hiz_pages_built) == 22 * sizeof(uint32_t), "hiz_pages_built word index must stay 22.");
static_assert(offsetof(NextGeoVSMCounters, vertex_offset_distance_fixed) == 27 * sizeof(uint32_t), "vertex_offset_distance_fixed word index must stay 27.");
static_assert(offsetof(NextGeoVSMCounters, vertex_offset_clamped) == 28 * sizeof(uint32_t), "vertex_offset_clamped word index must stay 28.");
static_assert(offsetof(NextGeoVSMCounters, voxel_bricks) == 29 * sizeof(uint32_t), "voxel_bricks word index must stay 29.");
static_assert(offsetof(NextGeoVSMCounters, voxel_writes) == 30 * sizeof(uint32_t), "voxel_writes word index must stay 30.");
static_assert(offsetof(NextGeoVSMCounters, dirty_page_slice) == 31 * sizeof(uint32_t), "dirty_page_slice word index must stay 31.");
static_assert(offsetof(NextGeoVSMCounters, deferred_pages) == 32 * sizeof(uint32_t), "deferred_pages word index must stay 32.");
static_assert(offsetof(NextGeoVSMCounters, deferred_pages_total) == 33 * sizeof(uint32_t), "deferred_pages_total word index must stay 33.");
static_assert(offsetof(NextGeoVSMCounters, overflow_total) == 34 * sizeof(uint32_t), "overflow_total word index must stay 34.");
static_assert(offsetof(NextGeoVSMCounters, partial_pages) == 35 * sizeof(uint32_t), "partial_pages word index must stay 35.");
static_assert(offsetof(NextGeoVSMCounters, partial_deferred) == 36 * sizeof(uint32_t), "partial_deferred word index must stay 36.");

static constexpr uint32_t NEXTGEO_VSM_COUNTER_CLUSTER_COUNT = 11u;
static constexpr uint32_t NEXTGEO_VSM_COUNTER_SW_CLUSTERS = 12u;
static constexpr uint32_t NEXTGEO_VSM_COUNTER_SW_WRITES = 20u;
static constexpr uint32_t NEXTGEO_VSM_COUNTER_SINK = 21u;
static constexpr uint32_t NEXTGEO_VSM_COUNTER_HIZ_PAGES_BUILT = 22u;
static constexpr uint32_t NEXTGEO_VSM_COUNTER_VOXEL_BRICKS = 29u;
static constexpr uint32_t NEXTGEO_VSM_COUNTER_VOXEL_WRITES = 30u;

// Matches cluster_cull.glsl VSM_SETUP adaptive dirty-page slice state machine (AIMD).
// GodotNext: vsm_dirty_slice_order (#335), vsm_overflow_retry (#336).
// - p_prev_residual_overflow == UINT32_MAX treats every p_prev_overflow as unabsorbed (retry_rounds == 0).
// - When retry rounds absorb a round-0 overflow (p_prev_overflow > 0 && residual == 0), hold prev_slice.
// - When draining cleanly (dirty > slice): grow +50% on light load (<=25%), +25% on moderate load (<=50%), else hold.
// - When all dirty pages fit cleanly (dirty <= slice): double on light load (incl. dirty == 0), grow +25% on moderate
//   load (<=50%), and hold above 50% so busy frames do not blow the slice back up to 4096.
inline uint32_t nextgeo_vsm_next_dirty_page_slice(uint32_t p_prev_slice, uint32_t p_prev_dirty_pages, uint32_t p_prev_overflow, bool p_prev_light_load = false, uint32_t p_cap = 0u, bool p_prev_under_half = false, uint32_t p_prev_residual_overflow = UINT32_MAX) {
	const uint32_t prev_slice = (p_prev_slice == 0u)
			? NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX
			: CLAMP(p_prev_slice, NEXTGEO_VSM_DIRTY_PAGE_SLICE_MIN, NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX);
	const uint32_t residual = (p_prev_residual_overflow == UINT32_MAX) ? p_prev_overflow : p_prev_residual_overflow;
	const bool light = p_prev_light_load || p_prev_dirty_pages == 0u;
	const bool under_half = p_prev_under_half || light;
	uint32_t next_slice;
	if (residual > 0u) {
		const uint32_t active_prev = MIN(prev_slice, MAX(p_prev_dirty_pages, NEXTGEO_VSM_DIRTY_PAGE_SLICE_MIN));
		next_slice = MAX(active_prev >> 1u, NEXTGEO_VSM_DIRTY_PAGE_SLICE_MIN);
	} else if (p_prev_overflow > 0u) {
		next_slice = prev_slice;
	} else if (p_prev_dirty_pages > prev_slice) {
		if (light) {
			next_slice = MIN(prev_slice + MAX(prev_slice >> 1u, 1u), NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX);
		} else if (under_half) {
			next_slice = MIN(prev_slice + MAX(prev_slice >> 2u, 1u), NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX);
		} else {
			next_slice = prev_slice;
		}
	} else {
		if (light) {
			next_slice = MIN(prev_slice << 1u, NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX);
		} else if (under_half) {
			next_slice = MIN(prev_slice + MAX(prev_slice >> 2u, 1u), NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX);
		} else {
			next_slice = prev_slice;
		}
	}
	return p_cap > 0u ? MIN(next_slice, p_cap) : next_slice;
}

// GodotNext: vsm_overflow_retry (#336). GODOT_DEV_VSM_RETRY_ROUNDS: 0..NEXTGEO_VSM_RETRY_ROUNDS_MAX overrides
// rendering/lights_and_shadows/virtual_shadows/nanite_retry_rounds in debug builds. Returns -1 when unset or invalid.
inline int32_t nextgeo_vsm_parse_retry_rounds(const String &p_value) {
	const String value = p_value.strip_edges();
	if (value.is_empty() || value.length() > 4 || !value.is_valid_int()) {
		return -1;
	}
	const int64_t requested = value.to_int();
	if (requested < 0 || requested > int64_t(NEXTGEO_VSM_RETRY_ROUNDS_MAX)) {
		return -1;
	}
	return int32_t(requested);
}

// GodotNext: vsm_dirty_slice_order (#335). GODOT_DEV_VSM_DIRTY_PAGE_SLICE: a whole number from
// NEXTGEO_VSM_DIRTY_PAGE_SLICE_MIN to NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX caps every chain's slice. Anything else
// returns 0 (no cap); the caller warns when the variable is set but not valid.
inline uint32_t nextgeo_vsm_parse_dirty_page_slice_cap(const String &p_value) {
	const String value = p_value.strip_edges();
	if (value.is_empty() || value.length() > 10 || !value.is_valid_int()) {
		return 0u;
	}
	const int64_t requested = value.to_int();
	if (requested < int64_t(NEXTGEO_VSM_DIRTY_PAGE_SLICE_MIN) || requested > int64_t(NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX)) {
		return 0u;
	}
	return uint32_t(requested);
}

// GodotNext: vsm_partial_pages (#336). GODOT_DEV_VSM_CULL_CAPACITY: a whole number from 1 to NEXTGEO_VSM_NODE_CAPACITY
// caps the node, group and cluster capacities of the NextGeo shadow cull (nextgeo_vsm_cull_capacity()), not the buffer
// sizes, so any device can overflow the lists. Anything else returns 0 (no cap); the caller warns when the variable is
// set but not valid.
inline uint32_t nextgeo_vsm_parse_cull_capacity(const String &p_value) {
	const String value = p_value.strip_edges();
	if (value.is_empty() || value.length() > 10 || !value.is_valid_int()) {
		return 0u;
	}
	const int64_t requested = value.to_int();
	if (requested < 1 || requested > int64_t(NEXTGEO_VSM_NODE_CAPACITY)) {
		return 0u;
	}
	return uint32_t(requested);
}

// GodotNext: vsm_partial_pages (#336). The capacity the cull and the raster passes that share its lists use:
// p_capacity, capped by p_cap > 0 (GODOT_DEV_VSM_CULL_CAPACITY). The cluster capacity is also the layout of the
// hardware raster list, which grows down from capacity - 1, so every pass that reads it takes the same value.
inline uint32_t nextgeo_vsm_cull_capacity(uint32_t p_capacity, uint32_t p_cap) {
	return p_cap > 0u ? MIN(p_capacity, p_cap) : p_capacity;
}

// GodotNext: vsm_dirty_slice_order (#335). Matches VSM_SETUP's deferred_pages: the chain's dirty pages
// [p_d_begin, p_d_end) past its slice, which VSM_DEFER is launched with (none without records, as its dispatch).
inline uint32_t nextgeo_vsm_launched_deferred_pages(uint32_t p_d_begin, uint32_t p_d_end, uint32_t p_slice, uint32_t p_record_count) {
	if (p_record_count == 0u || p_d_end <= p_d_begin) {
		return 0u;
	}
	const uint32_t slice_end = MIN(p_d_begin + p_slice, p_d_end);
	return p_d_end - slice_end;
}

// GodotNext: vsm_dirty_slice_order (#335). Matches VSM_SETUP's counter words 32 to 34, before it zeroes the
// per-view counters: the previous view's overflow joins overflow_total, and the deferred pages it launches join
// deferred_pages_total. Unsigned wraparound, as on the GPU.
inline void nextgeo_vsm_setup_run_totals(NextGeoVSMCounters &r_counters, uint32_t p_launched_deferred_pages) {
	r_counters.overflow_total += r_counters.overflow;
	r_counters.deferred_pages = p_launched_deferred_pages;
	r_counters.deferred_pages_total += p_launched_deferred_pages;
}

// GodotNext: vsm_dirty_slice_order (#335). A map with dirty pages in the view whose counters were read back. A
// light's maps are consecutive from its first map (map_allocate()), and MapData::index is the clipmap level or the
// face, so light (the light's first map) is map - level.
struct NextGeoVSMDirtyMap {
	uint32_t map = 0u;
	uint32_t kind = RendererVirtualShadowMapStorage::MAP_KIND_MAX;
	uint32_t light = 0u;
	uint32_t level = 0u;
	uint32_t dirty_pages = 0u;
};

// The part of a map's MapData that nextgeo_vsm_collect_dirty_maps() needs, packed when the view's counters are
// copied, because the map can belong to another light by the time the readback arrives.
inline uint32_t nextgeo_vsm_pack_map_identity(const RendererVirtualShadowMapStorage::MapData &p_md) {
	return MIN(p_md.kind, uint32_t(RendererVirtualShadowMapStorage::MAP_KIND_MAX)) | (MIN(p_md.index, 0xFFFFFFu) << 8u);
}

// Joins a view's MAP_STATE_DIRTY_COUNT row with the identities packed when it was copied, in map order. Maps without
// dirty pages or without a light are left out.
inline void nextgeo_vsm_collect_dirty_maps(const uint32_t *p_dirty_counts, const uint32_t *p_identities, uint32_t p_map_count, LocalVector<NextGeoVSMDirtyMap> &r_maps) {
	r_maps.clear();
	if (p_dirty_counts == nullptr || p_identities == nullptr) {
		return;
	}
	for (uint32_t map = 0u; map < p_map_count; map++) {
		const uint32_t kind = p_identities[map] & 0xFFu;
		if (p_dirty_counts[map] == 0u || kind >= uint32_t(RendererVirtualShadowMapStorage::MAP_KIND_MAX)) {
			continue;
		}
		NextGeoVSMDirtyMap entry;
		entry.map = map;
		entry.kind = kind;
		entry.level = p_identities[map] >> 8u;
		entry.light = entry.level <= map ? map - entry.level : map;
		entry.dirty_pages = p_dirty_counts[map];
		r_maps.push_back(entry);
	}
}

// The cull reuses its two node lists at each level, so capacity is per level, not per tree.
inline uint32_t nextgeo_vsm_peak_nodes(const NextGeoVSMCounters &p_counters) {
	uint32_t peak = p_counters.seeded_pairs;
	for (uint32_t count : p_counters.bvh_level_counts) {
		peak = MAX(peak, count);
	}
	return peak;
}

// Tracks the learned safe directional dirty-page slice for dense Nanite scenes so kept
// DIRTY_STATIC invalidations are budgeted before MODE_CLEAR (preserving cached layer-0 depth)
// instead of clearing thousands of pages to unshadowed 0u and deferring them post-clear.
// The budget covers every dirty page: new and forced (scrolled) pages use it first (vsm_scroll_budget).
// Returns 0 (unlimited) when the scene has never overflowed VSM Nanite queues.
// GodotNext: vsm_dirty_slice_order (#335). p_slice_cap > 0 (GODOT_DEV_VSM_DIRTY_PAGE_SLICE) stands for
// NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX: a slice held at the cap is not learned, so the cap alone never enables the #212
// static budget.
inline uint32_t nextgeo_vsm_update_learned_static_slice(uint32_t p_learned_slice, const NextGeoVSMCounters &p_counters, uint32_t p_node_cap, uint32_t p_group_cap, uint32_t p_cluster_cap, uint32_t p_voxel_cap = 0u, uint32_t p_slice_cap = 0u) {
	const uint32_t slice_max = p_slice_cap > 0u ? MIN(p_slice_cap, NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX) : NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX;
	const uint32_t slice = p_counters.dirty_page_slice;
	if (slice == 0u) {
		return p_learned_slice;
	}
	if (p_counters.overflow > 0u) {
		const uint32_t next_safe = nextgeo_vsm_next_dirty_page_slice(slice, p_counters.dirty_pages, p_counters.overflow, false, p_slice_cap);
		return p_learned_slice == 0u ? next_safe : MIN(p_learned_slice, next_safe);
	}
	if (slice < slice_max && (p_learned_slice == 0u || (p_counters.redraw_marks > 0u && slice < p_learned_slice))) {
		return slice;
	}
	if (p_learned_slice == 0u) {
		return 0u;
	}
	const bool light_load = (nextgeo_vsm_peak_nodes(p_counters) <= (p_node_cap >> 2u)) &&
			(p_counters.group_count <= (p_group_cap >> 2u)) &&
			(p_counters.cluster_count <= (p_cluster_cap >> 2u)) &&
			(p_voxel_cap == 0u || p_counters.voxel_bricks <= (p_voxel_cap >> 2u));
	if (light_load && p_counters.redraw_marks == 0u && slice >= p_learned_slice && p_counters.dirty_pages >= MAX(p_learned_slice >> 1u, 1u)) {
		const uint32_t grown = MIN(p_learned_slice << 1u, slice_max);
		return grown >= slice_max ? 0u : grown;
	}
	return p_learned_slice;
}

inline uint32_t nextgeo_vsm_static_invalidation_budget(uint32_t p_learned_slice, uint32_t p_redraw_marks) {
	if (p_learned_slice == 0u || p_learned_slice >= NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX) {
		return 0u;
	}
	if (p_redraw_marks > 0u) {
		return 1u;
	}
	return MAX((p_learned_slice * 3u) >> 2u, 1u);
}

// Clamps the provisional SW/HW edge threshold to the software setup's full-precision extent.
inline float nextgeo_vsm_sw_switch_texels(float p_setting_texels) {
	if (!std::isfinite(p_setting_texels) || p_setting_texels <= 0.0f) {
		return 0.0f;
	}
	return MIN(p_setting_texels, NEXTGEO_VSM_MAX_SW_EDGE_TEXELS);
}

// Step 6: static (layer 0) vs dynamic (layer 1) layer routing hook ready for #212.
// Defaults every NextGeo instance to static (layer 0) when NEXTGEO_VSM_CULL_FLAG_DYNAMIC_HOOK is unset.
// When enabled, matches #218's runtime rule: an instance whose transform changed this frame
// (transform != prev_transform), is RT-skinned, or uses a WPO material routes to layer 1; stationary
// instances stay on static layer 0.
inline bool nextgeo_vsm_transform_moved(const float p_transform[3][4], const float p_prev_transform[3][4]) {
	for (int r = 0; r < 3; r++) {
		for (int c = 0; c < 4; c++) {
			if (p_transform[r][c] != p_prev_transform[r][c]) {
				return true;
			}
		}
	}
	return false;
}

inline uint32_t nextgeo_vsm_instance_layer(uint32_t p_record_flags, bool p_moved_this_frame, uint32_t p_vsm_cull_flags, bool p_dynamic_material, bool p_has_foliage_wind = false) {
	if ((p_vsm_cull_flags & NEXTGEO_VSM_CULL_FLAG_DYNAMIC_HOOK) == 0u) {
		return 0u;
	}
	// GodotNext: vsm_caching (#212, plan §21.3 contract S5).
	const uint32_t mode = p_record_flags & RendererVirtualMeshStorage::RECORD_VSM_CACHE_MODE_MASK;
	if (mode == RendererVirtualMeshStorage::RECORD_VSM_CACHE_ALWAYS) {
		return 1u;
	}
	if (mode == RendererVirtualMeshStorage::RECORD_VSM_CACHE_STATIC || mode == RendererVirtualMeshStorage::RECORD_VSM_CACHE_RIGID) {
		return 0u;
	}
	const bool is_dynamic = ((p_record_flags & (RendererVirtualMeshStorage::RECORD_VSM_DYNAMIC | RendererVirtualMeshStorage::RECORD_RT_SKINNED | RendererVirtualMeshStorage::RECORD_HAS_SKELETON | RendererVirtualMeshStorage::RECORD_SKINNED_PALETTE)) != 0u) || p_has_foliage_wind || p_moved_this_frame || p_dynamic_material;
	return is_dynamic ? 1u : 0u;
}

inline Vector3 nextgeo_vsm_xform_point(const float p_transform[3][4], const Vector3 &p_local) {
	return Vector3(
			p_transform[0][0] * float(p_local.x) + p_transform[0][1] * float(p_local.y) + p_transform[0][2] * float(p_local.z) + p_transform[0][3],
			p_transform[1][0] * float(p_local.x) + p_transform[1][1] * float(p_local.y) + p_transform[1][2] * float(p_local.z) + p_transform[1][3],
			p_transform[2][0] * float(p_local.x) + p_transform[2][1] * float(p_local.y) + p_transform[2][2] * float(p_local.z) + p_transform[2][3]);
}

inline float nextgeo_vsm_instance_scale(const float p_transform[3][4]) {
	const Vector3 c0(p_transform[0][0], p_transform[1][0], p_transform[2][0]);
	const Vector3 c1(p_transform[0][1], p_transform[1][1], p_transform[2][1]);
	const Vector3 c2(p_transform[0][2], p_transform[1][2], p_transform[2][2]);
	const float d01 = Math::abs(float(c0.dot(c1)));
	const float d02 = Math::abs(float(c0.dot(c2)));
	const float d12 = Math::abs(float(c1.dot(c2)));
	return Math::sqrt(MAX(float(c0.dot(c0)) + d01 + d02, MAX(float(c1.dot(c1)) + d01 + d12, float(c2.dot(c2)) + d02 + d12)));
}

// GodotNext: vsm_caching (#212). p_error (RendererVirtualMeshStorage::get_residency_changed_errors()) in meters for a
// record: the directional shadow cull draws the detail only into pages whose texels are smaller, because its limit is
// NEXTGEO_VSM_DEFAULT_MAX_TEXEL_ERROR (1 texel) or more. An upper bound of the cull's own product, over all elements
// for a MultiMesh parent (p_element_scale: RendererMeshStorage::multimesh_get_max_element_scale()).
inline float nextgeo_vsm_refined_texel_limit(const RendererVirtualMeshStorage::Record &p_record, float p_error, float p_element_scale) {
	constexpr float UNBOUNDED = RendererVirtualMeshStorage::REFINED_ERROR_UNBOUNDED;
	// These scale the error per bone, along a spline or per assembly part.
	constexpr uint32_t UNBOUNDED_FLAGS = RendererVirtualMeshStorage::RECORD_HAS_SKELETON | RendererVirtualMeshStorage::RECORD_RT_SKINNED | RendererVirtualMeshStorage::RECORD_SKINNED_PALETTE | RendererVirtualMeshStorage::RECORD_HAS_SPLINE | RendererVirtualMeshStorage::RECORD_HAS_ASSEMBLY;
	if (!(p_error > 0.0f)) {
		return 0.0f;
	}
	if (p_error >= UNBOUNDED || (p_record.flags & UNBOUNDED_FLAGS) != 0u) {
		return UNBOUNDED;
	}
	float scale = nextgeo_vsm_instance_scale(p_record.transform);
	if ((p_record.flags & RendererVirtualMeshStorage::RECORD_MULTIMESH_PARENT) != 0u) {
		if (!(p_element_scale < UNBOUNDED)) {
			return UNBOUNDED;
		}
		// The cull takes nextgeo_vsm_instance_scale() of parent * element. For a parent that scales evenly that is the
		// product of the two. Otherwise it is at most 3^(1/4) times the product: the scale is the square root of the
		// largest row sum of M^T * M, which lies between that matrix' largest eigenvalue and sqrt(3) times it.
		float shortest = UNBOUNDED;
		for (int axis = 0; axis < 3; axis++) {
			shortest = MIN(shortest, float(Vector3(p_record.transform[0][axis], p_record.transform[1][axis], p_record.transform[2][axis]).length()));
		}
		scale *= p_element_scale * (scale <= shortest * 1.0005f ? 1.0f : 1.3160741f);
	}
	const float limit = p_error * scale * p_record.world_aabb_max[3] * 1.002f; // The margin covers rounding.
	return limit < UNBOUNDED ? limit : UNBOUNDED;
}

// Reconstructs the light origin of a perspective local face from MapData (matches vsm_map_view()).
inline Vector3 nextgeo_vsm_light_origin(const RendererVirtualShadowMapStorage::MapData &p_md) {
	const Vector3 r0(p_md.rows[0][0], p_md.rows[0][1], p_md.rows[0][2]);
	const Vector3 r1(p_md.rows[1][0], p_md.rows[1][1], p_md.rows[1][2]);
	const float len0 = float(r0.length());
	const float inv_cot = len0 > 1.0e-20f ? (1.0f / len0) : 0.0f;
	const Vector3 x_axis = r0 * inv_cot;
	const Vector3 y_axis = r1 * inv_cot;
	const Vector3 z_axis(-p_md.rows[3][0], -p_md.rows[3][1], -p_md.rows[3][2]);
	const float tx = p_md.rows[0][3] * inv_cot;
	const float ty = p_md.rows[1][3] * inv_cot;
	const float tz = -p_md.rows[3][3];
	return -(x_axis * tx + y_axis * ty + z_axis * tz);
}

// Step 2: Projected error in shadow texels of one page's mip (matches P5's texel rule at mip 0,
// scaled by 2^mip for coarser pages). Uses nextgeo_vsm_instance_scale() so mirrored non-uniformly
// scaled transforms never underestimate the maximum axis scale.
inline float nextgeo_vsm_page_projected_error(const float p_transform[3][4], const float p_lod_sphere[4], float p_error, const RendererVirtualShadowMapStorage::MapData &p_md, uint32_t p_mip, float p_lod_bias, float p_tau) {
	if (p_error >= 3.4e38f) {
		return p_tau + 1.0f;
	}
	const float scale = nextgeo_vsm_instance_scale(p_transform);
	const float page_texel = p_md.texel_scale * float(1u << p_mip);
	if (!(page_texel > 0.0f)) {
		return p_tau + 1.0f;
	}
	if (p_md.kind == uint32_t(RendererVirtualShadowMapStorage::MAP_KIND_DIRECTIONAL)) {
		return (p_error * scale / page_texel) * p_lod_bias;
	}
	const Vector3 center = nextgeo_vsm_xform_point(p_transform, Vector3(p_lod_sphere[0], p_lod_sphere[1], p_lod_sphere[2]));
	const float radius = p_lod_sphere[3] * scale;
	const Vector3 light_origin = nextgeo_vsm_light_origin(p_md);
	const float distance = MAX(float(center.distance_to(light_origin)) - radius, MAX(p_md.near_w, 1.0e-5f));
	return (p_error * scale / (page_texel * distance)) * p_lod_bias;
}

// Step 5: Triangle-size switch for one cluster on one VSM page's mip. Routes to software when the
// cluster's longest edge projects below p_threshold_texels shadow texels and (for perspective faces)
// its culling sphere lies strictly in front of the face near plane.
inline bool nextgeo_vsm_sw_route(const float p_transform[3][4], float p_scale, const float p_bounds[4], float p_max_edge, const RendererVirtualShadowMapStorage::MapData &p_md, uint32_t p_mip, float p_threshold_texels) {
	if (!(p_threshold_texels > 0.0f) || !(p_scale > 0.0f) || !(p_max_edge >= 0.0f) || !std::isfinite(p_max_edge)) {
		return false;
	}
	const float page_texel = p_md.texel_scale * float(1u << p_mip);
	if (!(page_texel > 0.0f)) {
		return false;
	}
	if (p_md.kind == uint32_t(RendererVirtualShadowMapStorage::MAP_KIND_DIRECTIONAL)) {
		const float edge_texels = (p_max_edge * p_scale) / page_texel;
		return edge_texels < p_threshold_texels;
	}
	const Vector3 center = nextgeo_vsm_xform_point(p_transform, Vector3(p_bounds[0], p_bounds[1], p_bounds[2]));
	const float w_center = RendererVirtualShadowMapStorage::row_dot(p_md.rows[3], center);
	const float w_min = w_center - p_bounds[3] * p_scale;
	if (!(w_min > p_md.near_w)) {
		return false;
	}
	const float edge_texels = (p_max_edge * p_scale) / MAX(page_texel * w_min, 1.0e-20f);
	return edge_texels < p_threshold_texels;
}

// Page bounds in a directional map from extents already in its texels (level 0) and depth. Matches
// vsm_dir_projected_page_bounds() in cluster_cull.glsl.
inline bool nextgeo_vsm_dir_projected_page_bounds(float p_min_tx, float p_max_tx, float p_min_ty, float p_max_ty, float p_min_d, const RendererVirtualShadowMapStorage::MapData &p_md, uint32_t p_mip, const Vector2i &p_slot, Vector2 &r_px_min, Vector2 &r_px_max, float &r_min_depth) {
	using VSM = RendererVirtualShadowMapStorage;
	const uint32_t mask = (VSM::PAGES_PER_SIDE >> p_mip) - 1u;
	const int32_t mip_ox = p_md.origin[0] >> int32_t(p_mip);
	const int32_t mip_oy = p_md.origin[1] >> int32_t(p_mip);
	const int32_t abs_px = mip_ox + int32_t((uint32_t(p_slot.x) - uint32_t(mip_ox)) & mask);
	const int32_t abs_py = mip_oy + int32_t((uint32_t(p_slot.y) - uint32_t(mip_oy)) & mask);
	const float page_texels = float(VSM::PAGE_SIZE << p_mip);
	const float inv_mip_scale = 1.0f / float(1u << p_mip);
	const float pmin_x = float(abs_px) * page_texels;
	const float pmin_y = float(abs_py) * page_texels;
	r_px_min = Vector2((p_min_tx - pmin_x) * inv_mip_scale, (p_min_ty - pmin_y) * inv_mip_scale);
	r_px_max = Vector2((p_max_tx - pmin_x) * inv_mip_scale, (p_max_ty - pmin_y) * inv_mip_scale);
	r_min_depth = p_min_d;
	return r_px_max.x >= 0.0f && r_px_min.x <= float(VSM::PAGE_SIZE) && r_px_max.y >= 0.0f && r_px_min.y <= float(VSM::PAGE_SIZE);
}

// Projects 8 world corners onto one VSM dirty page (mip, slot), returning whether the convex hull can
// overlap the page, plus the page-local pixel bounds [0, PAGE_SIZE], minimum linear depth, and whether
// the box straddles a local face's near plane. Matches cluster_cull.glsl VSM_VIEW.
inline bool nextgeo_vsm_corners_page_bounds(const Vector3 p_corners[8], const RendererVirtualShadowMapStorage::MapData &p_md, uint32_t p_mip, const Vector2i &p_slot, Vector2 &r_px_min, Vector2 &r_px_max, float &r_min_depth, bool &r_straddles_near) {
	using VSM = RendererVirtualShadowMapStorage;
	r_straddles_near = false;
	if (p_md.kind >= uint32_t(VSM::MAP_KIND_MAX) || p_mip >= VSM::MIP_COUNT) {
		return false;
	}
	if (p_md.kind == uint32_t(VSM::MAP_KIND_DIRECTIONAL)) {
		float min_tx = 0.0f;
		float max_tx = 0.0f;
		float min_ty = 0.0f;
		float max_ty = 0.0f;
		float min_d = 0.0f;
		for (int c = 0; c < 8; c++) {
			const float tx = VSM::row_dot(p_md.rows[0], p_corners[c]);
			const float ty = VSM::row_dot(p_md.rows[1], p_corners[c]);
			const float tz = VSM::row_dot(p_md.rows[2], p_corners[c]);
			if (c == 0) {
				min_tx = max_tx = tx;
				min_ty = max_ty = ty;
				min_d = tz;
			} else {
				min_tx = MIN(min_tx, tx);
				max_tx = MAX(max_tx, tx);
				min_ty = MIN(min_ty, ty);
				max_ty = MAX(max_ty, ty);
				min_d = MIN(min_d, tz);
			}
		}
		return nextgeo_vsm_dir_projected_page_bounds(min_tx, max_tx, min_ty, max_ty, min_d, p_md, p_mip, p_slot, r_px_min, r_px_max, r_min_depth);
	}

	const float n = float(VSM::PAGES_PER_SIDE >> p_mip);
	const float ox = n - 2.0f * float(p_slot.x) - 1.0f;
	const float oy = n - 2.0f * float(p_slot.y) - 1.0f;
	uint32_t out_near = 0u;
	uint32_t out_far = 0u;
	uint32_t out_left = 0u;
	uint32_t out_right = 0u;
	uint32_t out_bottom = 0u;
	uint32_t out_top = 0u;
	float cx[8];
	float cy[8];
	float cw[8];
	float min_w = 0.0f;
	for (int c = 0; c < 8; c++) {
		const float x = VSM::row_dot(p_md.rows[0], p_corners[c]);
		const float y = VSM::row_dot(p_md.rows[1], p_corners[c]);
		const float w = VSM::row_dot(p_md.rows[3], p_corners[c]);
		const float xc = x * n + w * ox;
		const float yc = y * n + w * oy;
		cx[c] = xc;
		cy[c] = yc;
		cw[c] = w;
		min_w = c == 0 ? w : MIN(min_w, w);
		out_near += w < p_md.near_w ? 1u : 0u;
		out_far += w > p_md.max_distance ? 1u : 0u;
		out_left += xc < -w ? 1u : 0u;
		out_right += xc > w ? 1u : 0u;
		out_bottom += yc < -w ? 1u : 0u;
		out_top += yc > w ? 1u : 0u;
	}
	if (out_near == 8u || out_far == 8u || out_left == 8u || out_right == 8u || out_bottom == 8u || out_top == 8u) {
		return false;
	}
	if (min_w <= p_md.near_w) {
		r_straddles_near = true;
		r_px_min = Vector2(0.0f, 0.0f);
		r_px_max = Vector2(float(VSM::PAGE_SIZE), float(VSM::PAGE_SIZE));
		r_min_depth = p_md.near_w;
		return true;
	}
	float min_px = 0.0f;
	float max_px = 0.0f;
	float min_py = 0.0f;
	float max_py = 0.0f;
	for (int c = 0; c < 8; c++) {
		const float px = ((cx[c] / cw[c]) * 0.5f + 0.5f) * float(VSM::PAGE_SIZE);
		const float py = ((cy[c] / cw[c]) * 0.5f + 0.5f) * float(VSM::PAGE_SIZE);
		if (c == 0) {
			min_px = max_px = px;
			min_py = max_py = py;
		} else {
			min_px = MIN(min_px, px);
			max_px = MAX(max_px, px);
			min_py = MIN(min_py, py);
			max_py = MAX(max_py, py);
		}
	}
	r_px_min = Vector2(min_px, min_py);
	r_px_max = Vector2(max_px, max_py);
	r_min_depth = min_w;
	return max_px >= 0.0f && min_px <= float(VSM::PAGE_SIZE) && max_py >= 0.0f && min_py <= float(VSM::PAGE_SIZE);
}

inline bool nextgeo_vsm_aabb_page_bounds(const Vector3 &p_min, const Vector3 &p_max, const RendererVirtualShadowMapStorage::MapData &p_md, uint32_t p_mip, const Vector2i &p_slot, Vector2 &r_px_min, Vector2 &r_px_max, float &r_min_depth, bool &r_straddles_near) {
	if (!(p_max.x >= p_min.x && p_max.y >= p_min.y && p_max.z >= p_min.z)) {
		return false;
	}
	Vector3 corners[8];
	for (int c = 0; c < 8; c++) {
		corners[c] = Vector3((c & 1) ? p_max.x : p_min.x, (c & 2) ? p_max.y : p_min.y, (c & 4) ? p_max.z : p_min.z);
	}
	return nextgeo_vsm_corners_page_bounds(corners, p_md, p_mip, p_slot, r_px_min, r_px_max, r_min_depth, r_straddles_near);
}

// A sphere's own page bounds in a directional map (its box is up to sqrt(3) wider). One texel covers rounding near the
// world's origin; 32-bit positions lose about a texel of level 0 per 2 km from it. Matches vsm_sphere_page_bounds() in
// cluster_cull.glsl.
inline bool nextgeo_vsm_sphere_page_bounds(const Vector3 &p_center, float p_radius, const RendererVirtualShadowMapStorage::MapData &p_md, uint32_t p_mip, const Vector2i &p_slot, Vector2 &r_px_min, Vector2 &r_px_max, float &r_min_depth, bool &r_straddles_near) {
	using VSM = RendererVirtualShadowMapStorage;
	if (p_md.kind != uint32_t(VSM::MAP_KIND_DIRECTIONAL) || p_mip >= VSM::MIP_COUNT || !(p_radius >= 0.0f)) {
		const Vector3 extent(p_radius, p_radius, p_radius);
		return nextgeo_vsm_aabb_page_bounds(p_center - extent, p_center + extent, p_md, p_mip, p_slot, r_px_min, r_px_max, r_min_depth, r_straddles_near);
	}
	r_straddles_near = false;
	float c[3];
	float e[3];
	for (int row = 0; row < 3; row++) {
		const float *r = p_md.rows[row];
		c[row] = VSM::row_dot(r, p_center);
		const float reach = Math::abs(r[0]) * Math::abs(p_center.x) + Math::abs(r[1]) * Math::abs(p_center.y) + Math::abs(r[2]) * Math::abs(p_center.z);
		e[row] = p_radius * 1.0001f * Math::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]) + reach * 5.0e-7f + (row < 2 ? 1.0f : 0.0f);
	}
	return nextgeo_vsm_dir_projected_page_bounds(c[0] - e[0], c[0] + e[0], c[1] - e[1], c[1] + e[1], c[2] - e[2], p_md, p_mip, p_slot, r_px_min, r_px_max, r_min_depth);
}

inline bool nextgeo_vsm_local_aabb_page_bounds(const float p_transform[3][4], const Vector3 &p_local_min, const Vector3 &p_local_max, const RendererVirtualShadowMapStorage::MapData &p_md, uint32_t p_mip, const Vector2i &p_slot, Vector2 &r_px_min, Vector2 &r_px_max, float &r_min_depth, bool &r_straddles_near) {
	if (!(p_local_max.x >= p_local_min.x && p_local_max.y >= p_local_min.y && p_local_max.z >= p_local_min.z)) {
		return false;
	}
	Vector3 corners[8];
	for (int c = 0; c < 8; c++) {
		const Vector3 local((c & 1) ? p_local_max.x : p_local_min.x, (c & 2) ? p_local_max.y : p_local_min.y, (c & 4) ? p_local_max.z : p_local_min.z);
		corners[c] = nextgeo_vsm_xform_point(p_transform, local);
	}
	return nextgeo_vsm_corners_page_bounds(corners, p_md, p_mip, p_slot, r_px_min, r_px_max, r_min_depth, r_straddles_near);
}

// Step 3: Build a 1-level 8x8 max-depth Hi-Z mip for one cached 64x64 physical page (static layer 0).
// Packed reversed-Z uint32: larger uint = nearer depth, 0 = empty (+INF). So the farthest depth in an
// 8x8 block is the minimum packed uint32; any empty texel yields 0 (never occludes).
inline void nextgeo_vsm_hiz_build_page(const uint32_t *p_static_page_64x64, uint32_t *r_hiz_8x8) {
	constexpr uint32_t PS = RendererVirtualShadowMapStorage::PAGE_SIZE;
	for (uint32_t cy = 0; cy < NEXTGEO_VSM_HIZ_PAGE_SIZE; cy++) {
		for (uint32_t cx = 0; cx < NEXTGEO_VSM_HIZ_PAGE_SIZE; cx++) {
			uint32_t min_packed = 0xFFFFFFFFu;
			const uint32_t bx = cx << NEXTGEO_VSM_HIZ_BLOCK_SHIFT;
			const uint32_t by = cy << NEXTGEO_VSM_HIZ_BLOCK_SHIFT;
			for (uint32_t dy = 0; dy < NEXTGEO_VSM_HIZ_BLOCK_SIZE; dy++) {
				const uint32_t row = (by + dy) * PS + bx;
				for (uint32_t dx = 0; dx < NEXTGEO_VSM_HIZ_BLOCK_SIZE; dx++) {
					min_packed = MIN(min_packed, p_static_page_64x64[row + dx]);
				}
			}
			r_hiz_8x8[cy * NEXTGEO_VSM_HIZ_PAGE_SIZE + cx] = min_packed == 0xFFFFFFFFu ? 0u : min_packed;
		}
	}
}

// Step 3: Conservative Hi-Z occlusion test on one physical page. Uncached, scrolled, static-dirty,
// unowned or near-straddling bounds always skip the Hi-Z test and return false (visible).
inline bool nextgeo_vsm_hiz_occluded(const uint32_t *p_hiz_8x8, uint32_t p_dirty_flags, bool p_owner_matches, const Vector2 &p_px_min, const Vector2 &p_px_max, float p_min_depth, bool p_straddles_near) {
	using VSM = RendererVirtualShadowMapStorage;
	if (p_hiz_8x8 == nullptr || !p_owner_matches || p_straddles_near) {
		return false;
	}
	if ((p_dirty_flags & (VSM::ENTRY_UNCACHED | VSM::ENTRY_SCROLLED | VSM::ENTRY_DIRTY_STATIC)) != 0u) {
		return false;
	}
	const uint32_t nearest_packed = VSM::depth_pack(p_min_depth);
	if (nearest_packed == 0u) {
		return false;
	}
	const int32_t x0 = CLAMP(int32_t(Math::floor(float(p_px_min.x))) >> int32_t(NEXTGEO_VSM_HIZ_BLOCK_SHIFT), 0, int32_t(NEXTGEO_VSM_HIZ_PAGE_SIZE) - 1);
	const int32_t y0 = CLAMP(int32_t(Math::floor(float(p_px_min.y))) >> int32_t(NEXTGEO_VSM_HIZ_BLOCK_SHIFT), 0, int32_t(NEXTGEO_VSM_HIZ_PAGE_SIZE) - 1);
	const int32_t x1 = CLAMP(int32_t(Math::floor(float(p_px_max.x))) >> int32_t(NEXTGEO_VSM_HIZ_BLOCK_SHIFT), 0, int32_t(NEXTGEO_VSM_HIZ_PAGE_SIZE) - 1);
	const int32_t y1 = CLAMP(int32_t(Math::floor(float(p_px_max.y))) >> int32_t(NEXTGEO_VSM_HIZ_BLOCK_SHIFT), 0, int32_t(NEXTGEO_VSM_HIZ_PAGE_SIZE) - 1);
	uint32_t min_hiz = 0xFFFFFFFFu;
	for (int32_t cy = y0; cy <= y1; cy++) {
		for (int32_t cx = x0; cx <= x1; cx++) {
			min_hiz = MIN(min_hiz, p_hiz_8x8[uint32_t(cy) * NEXTGEO_VSM_HIZ_PAGE_SIZE + uint32_t(cx)]);
		}
	}
	return nearest_packed < min_hiz;
}

// Step 5: CPU reference of SW vertex projection and depth recovery (matches vsm_raster_sw.glsl).
// Returns xy = page pixel [0, PAGE_SIZE], z = affine interpolant (linear depth for directional, 1/w
// for perspective local faces), w = 1 when valid (w > 0 for perspective, always 1 for directional).
inline Vector4 nextgeo_vsm_sw_project_vertex(const RendererVirtualShadowMapStorage::MapData &p_md, uint32_t p_mip, const Vector2i &p_slot, const Vector3 &p_world) {
	using VSM = RendererVirtualShadowMapStorage;
	if (p_md.kind == uint32_t(VSM::MAP_KIND_DIRECTIONAL)) {
		const uint32_t mask = (VSM::PAGES_PER_SIDE >> p_mip) - 1u;
		const int32_t mip_ox = p_md.origin[0] >> int32_t(p_mip);
		const int32_t mip_oy = p_md.origin[1] >> int32_t(p_mip);
		const int32_t abs_px = mip_ox + int32_t((uint32_t(p_slot.x) - uint32_t(mip_ox)) & mask);
		const int32_t abs_py = mip_oy + int32_t((uint32_t(p_slot.y) - uint32_t(mip_oy)) & mask);
		const float page_texels = float(VSM::PAGE_SIZE << p_mip);
		const float tx = VSM::row_dot(p_md.rows[0], p_world);
		const float ty = VSM::row_dot(p_md.rows[1], p_world);
		const float px = ((tx - float(abs_px) * page_texels) / page_texels) * float(VSM::PAGE_SIZE);
		const float py = ((ty - float(abs_py) * page_texels) / page_texels) * float(VSM::PAGE_SIZE);
		const float depth = VSM::row_dot(p_md.rows[2], p_world);
		return Vector4(px, py, depth, 1.0f);
	}
	const float x = VSM::row_dot(p_md.rows[0], p_world);
	const float y = VSM::row_dot(p_md.rows[1], p_world);
	const float w = VSM::row_dot(p_md.rows[3], p_world);
	if (!(w > 0.0f)) {
		return Vector4(0.0f, 0.0f, 0.0f, 0.0f);
	}
	const float n = float(VSM::PAGES_PER_SIDE >> p_mip);
	const float xc = x * n + w * (n - 2.0f * float(p_slot.x) - 1.0f);
	const float yc = y * n + w * (n - 2.0f * float(p_slot.y) - 1.0f);
	const float inv_w = 1.0f / w;
	const float px = ((xc * inv_w) * 0.5f + 0.5f) * float(VSM::PAGE_SIZE);
	const float py = ((yc * inv_w) * 0.5f + 0.5f) * float(VSM::PAGE_SIZE);
	return Vector4(px, py, inv_w, 1.0f);
}

inline bool nextgeo_vsm_sw_recover_depth(const RendererVirtualShadowMapStorage::MapData &p_md, float p_interp_z, float &r_depth) {
	if (p_md.kind == uint32_t(RendererVirtualShadowMapStorage::MAP_KIND_DIRECTIONAL)) {
		r_depth = p_interp_z;
		return std::isfinite(r_depth);
	}
	if (!(p_interp_z > 0.0f)) {
		return false;
	}
	const float depth = 1.0f / p_interp_z;
	if (!(depth >= p_md.near_w && depth <= p_md.max_distance)) {
		return false;
	}
	r_depth = depth;
	return true;
}

// GodotNext: vsm_footprint_culling (#317). CPU models of VSM_SETUP's compact dirty-map slice cap,
// VSM_DEFER's dedicated slice-deferral pass, and VSM_SEED's footprint mask-walk.
inline uint32_t nextgeo_vsm_count_active_dirty_maps(const uint32_t *p_dirty_maps, const uint32_t *p_dirty_offsets, uint32_t p_table_maps, uint32_t p_map_begin, uint32_t p_map_count, uint32_t p_active_pages, uint32_t p_slice_end) {
	if (p_active_pages == 0u || p_map_count == 0u || p_dirty_maps == nullptr || p_dirty_offsets == nullptr) {
		return 0u;
	}
	uint32_t lo = 0u;
	uint32_t hi = p_map_count;
	while (lo < hi) {
		const uint32_t mid = (lo + hi) >> 1u;
		const uint32_t m = p_dirty_maps[p_map_begin + mid];
		const uint32_t m_off = (m < p_table_maps) ? p_dirty_offsets[m] : p_slice_end;
		if (m_off < p_slice_end) {
			lo = mid + 1u;
		} else {
			hi = mid;
		}
	}
	return lo;
}

// GodotNext: vsm_partial_pages (#336). A deferred page gets none of its NextGeo casters, so it is plain scrolled: the
// partial marker a non-Nanite overflow may have set is cleared, and r_partial_deferred (when given) counts the markers
// cleared, as VSM_DEFER's second atomic and partial_deferred do.
inline uint32_t nextgeo_vsm_defer_slice_pages(const RendererVirtualShadowMapStorage::DirtyPageRecord *p_dirty, uint32_t p_d_begin, uint32_t p_d_end, uint32_t p_slice, uint32_t p_table_maps, uint32_t *r_page_table, uint32_t *r_partial_deferred = nullptr) {
	using VSM = RendererVirtualShadowMapStorage;
	if (p_dirty == nullptr || r_page_table == nullptr || p_d_end <= p_d_begin) {
		return 0u;
	}
	const uint32_t slice = MAX(p_slice, NEXTGEO_VSM_DIRTY_PAGE_SLICE_MIN);
	const uint32_t slice_end = MIN(p_d_begin + slice, p_d_end);
	uint32_t redraw_marks = 0u;
	for (uint32_t dirty_idx = slice_end; dirty_idx < p_d_end; dirty_idx++) {
		const VSM::DirtyPageRecord &rec = p_dirty[dirty_idx];
		const uint32_t mip = rec.packed_page & 0xFFu;
		if (rec.map < p_table_maps && mip < VSM::MIP_COUNT) {
			const uint32_t sx = (rec.packed_page >> 8u) & 0xFFu;
			const uint32_t sy = (rec.packed_page >> 16u) & 0xFFu;
			uint32_t &entry = r_page_table[VSM::entry_index(rec.map, mip, sx, sy)];
			if (r_partial_deferred != nullptr && (entry & VSM::ENTRY_OVERFLOW) != 0u) {
				(*r_partial_deferred)++;
			}
			entry = VSM::entry_mark_scrolled(entry);
			redraw_marks++;
		}
	}
	return redraw_marks;
}

inline void nextgeo_vsm_seed_aabb_masked(const Vector3 &p_min, const Vector3 &p_max, uint32_t p_map, const RendererVirtualShadowMapStorage::MapData &p_md, uint32_t p_d_offset, uint32_t p_map_d_end, uint32_t p_req_dirty, const RendererVirtualShadowMapStorage::DirtyPageRecord *p_dirty, const uint32_t *p_page_table, const uint32_t *p_dirty_mask, const uint32_t *p_dirty_index, uint32_t p_pool_pages, uint32_t p_grid_width, LocalVector<uint32_t> &r_dirty_indices, bool p_force_mask_walk = false, float p_min_caster_texels = 0.0f, const uint32_t *p_retry_s_mask = nullptr, uint32_t p_d_begin = 0u) {
	using VSM = RendererVirtualShadowMapStorage;
	r_dirty_indices.clear();
	if (p_dirty == nullptr || p_page_table == nullptr || p_dirty_mask == nullptr || p_dirty_index == nullptr || p_grid_width == 0u || p_d_offset >= p_map_d_end || p_md.kind >= uint32_t(VSM::MAP_KIND_MAX)) {
		return;
	}
	auto emit_dirty = [&](uint32_t p_d) {
		if (p_retry_s_mask != nullptr) {
			if (p_d < p_d_begin) {
				return;
			}
			const uint32_t rel = p_d - p_d_begin;
			if (rel >= NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX || (p_retry_s_mask[rel >> 5u] & (1u << (rel & 31u))) == 0u) {
				return;
			}
		}
		r_dirty_indices.push_back(p_d);
	};
	if (!(p_max.x >= p_min.x && p_max.y >= p_min.y && p_max.z >= p_min.z)) {
		return;
	}
	const float min_caster_texels = MAX(p_min_caster_texels, 0.0f);
	const float box_extent = MAX(MAX(float(p_max.x - p_min.x), float(p_max.y - p_min.y)), float(p_max.z - p_min.z));
	auto ctz32 = [](uint32_t p_bits) -> uint32_t {
#if defined(__GNUC__) || defined(__clang__)
		return uint32_t(__builtin_ctz(p_bits));
#else
		uint32_t b = 0u;
		while (((p_bits >> b) & 1u) == 0u) {
			b++;
		}
		return b;
#endif
	};
	const uint32_t map_mask_base = p_map * VSM::DIRTY_MASK_WORDS_PER_MAP;
	const uint32_t map_entry_base = p_map * VSM::ENTRIES_PER_MAP;
	const uint32_t map_active_dirty = p_map_d_end - p_d_offset;

	auto resolve_dirty = [&](uint32_t p_local, uint32_t &r_d) -> bool {
		const uint32_t entry = p_page_table[map_entry_base + p_local];
		if ((entry & VSM::ENTRY_ALLOCATED) == 0u) {
			return false;
		}
		const uint32_t p = VSM::entry_page_y(entry) * p_grid_width + VSM::entry_page_x(entry);
		if (p >= p_pool_pages) {
			return false;
		}
		const uint32_t d = p_dirty_index[p];
		if (d < p_d_offset || d >= p_map_d_end) {
			return false;
		}
		r_d = d;
		return true;
	};

	if (p_md.kind == uint32_t(VSM::MAP_KIND_DIRECTIONAL)) {
		if (min_caster_texels > 0.0f && box_extent < min_caster_texels * p_md.texel_scale) {
			return;
		}
		float min_tx = 0.0f;
		float max_tx = 0.0f;
		float min_ty = 0.0f;
		float max_ty = 0.0f;
		for (int c = 0; c < 8; c++) {
			const Vector3 cp((c & 1) ? p_max.x : p_min.x, (c & 2) ? p_max.y : p_min.y, (c & 4) ? p_max.z : p_min.z);
			const float tx = VSM::row_dot(p_md.rows[0], cp);
			const float ty = VSM::row_dot(p_md.rows[1], cp);
			if (c == 0) {
				min_tx = max_tx = tx;
				min_ty = max_ty = ty;
			} else {
				min_tx = MIN(min_tx, tx);
				max_tx = MAX(max_tx, tx);
				min_ty = MIN(min_ty, ty);
				max_ty = MAX(max_ty, ty);
			}
		}
		auto dir_confirm = [&](uint32_t p_mip, uint32_t p_sx, uint32_t p_sy) -> bool {
			const uint32_t mask = (VSM::PAGES_PER_SIDE >> p_mip) - 1u;
			const Vector2i mip_origin = VSM::clipmap_mip_origin(Vector2i(p_md.origin[0], p_md.origin[1]), p_mip);
			const int32_t abs_px = mip_origin.x + int32_t((p_sx - uint32_t(mip_origin.x)) & mask);
			const int32_t abs_py = mip_origin.y + int32_t((p_sy - uint32_t(mip_origin.y)) & mask);
			const float page_texels = float(VSM::PAGE_SIZE << p_mip);
			const float inv_mip_scale = 1.0f / float(1u << p_mip);
			const float pmin_x = float(abs_px) * page_texels;
			const float pmin_y = float(abs_py) * page_texels;
			const float px_min_x = (min_tx - pmin_x) * inv_mip_scale;
			const float px_max_x = (max_tx - pmin_x) * inv_mip_scale;
			const float px_min_y = (min_ty - pmin_y) * inv_mip_scale;
			const float px_max_y = (max_ty - pmin_y) * inv_mip_scale;
			return px_max_x >= 0.0f && px_min_x <= float(VSM::PAGE_SIZE) && px_max_y >= 0.0f && px_min_y <= float(VSM::PAGE_SIZE);
		};
		Vector2i mip_p0[VSM::MIP_COUNT];
		Vector2i mip_p1[VSM::MIP_COUNT];
		uint32_t mip_xm0[VSM::MIP_COUNT] = {};
		uint32_t mip_xm1[VSM::MIP_COUNT] = {};
		uint32_t rect_pages = 0u;
		uint32_t mask_words = 0u;
		for (uint32_t mip = 0u; mip < VSM::MIP_COUNT; mip++) {
			const float mip_texel = p_md.texel_scale * float(1u << mip);
			if (min_caster_texels > 0.0f && box_extent < min_caster_texels * mip_texel) {
				mip_p0[mip] = Vector2i(1, 1);
				mip_p1[mip] = Vector2i(0, 0);
				continue;
			}
			const uint32_t side = VSM::PAGES_PER_SIDE >> mip;
			const uint32_t mask = side - 1u;
			const Vector2i mip_origin = VSM::clipmap_mip_origin(Vector2i(p_md.origin[0], p_md.origin[1]), mip);
			const float page_texels = float(VSM::PAGE_SIZE << mip);
			const float win_lo_x = float(mip_origin.x) * page_texels;
			const float win_lo_y = float(mip_origin.y) * page_texels;
			const float win_hi_x = float(mip_origin.x + int32_t(side)) * page_texels;
			const float win_hi_y = float(mip_origin.y + int32_t(side)) * page_texels;
			if (!(max_tx >= win_lo_x && min_tx <= win_hi_x && max_ty >= win_lo_y && min_ty <= win_hi_y)) {
				mip_p0[mip] = Vector2i(1, 1);
				mip_p1[mip] = Vector2i(0, 0);
				continue;
			}
			const float inv_page_texels = 1.0f / page_texels;
			const float clo_x = CLAMP(min_tx, win_lo_x, win_hi_x);
			const float clo_y = CLAMP(min_ty, win_lo_y, win_hi_y);
			const float chi_x = CLAMP(max_tx, win_lo_x, win_hi_x);
			const float chi_y = CLAMP(max_ty, win_lo_y, win_hi_y);
			const Vector2i p0(MAX(int32_t(std::ceil(clo_x * inv_page_texels)) - 1, mip_origin.x), MAX(int32_t(std::ceil(clo_y * inv_page_texels)) - 1, mip_origin.y));
			const Vector2i p1(MIN(int32_t(std::floor(chi_x * inv_page_texels)), mip_origin.x + int32_t(side) - 1), MIN(int32_t(std::floor(chi_y * inv_page_texels)), mip_origin.y + int32_t(side) - 1));
			mip_p0[mip] = p0;
			mip_p1[mip] = p1;
			if (p0.x > p1.x || p0.y > p1.y) {
				continue;
			}
			VSM::dirty_mask_x_masks(side, uint32_t(p0.x) & mask, uint32_t(p1.x) & mask, mip_xm0[mip], mip_xm1[mip]);
			const uint32_t w = uint32_t(p1.x - p0.x + 1);
			const uint32_t h = uint32_t(p1.y - p0.y + 1);
			rect_pages += w * h;
			const uint32_t words_per_row = (side > 32u) ? ((mip_xm0[mip] != 0u ? 1u : 0u) + (mip_xm1[mip] != 0u ? 1u : 0u)) : 1u;
			mask_words += h * words_per_row;
		}
		if (rect_pages == 0u) {
			return;
		}
		if (!p_force_mask_walk && (map_active_dirty <= mask_words || rect_pages >= 1800u)) {
			for (uint32_t d = p_d_offset; d < p_map_d_end; d++) {
				const VSM::DirtyPageRecord &rec = p_dirty[d];
				if ((rec.flags & p_req_dirty) == 0u) {
					continue;
				}
				const uint32_t mip = rec.packed_page & 0xFFu;
				if (mip >= VSM::MIP_COUNT) {
					continue;
				}
				const float mip_texel = p_md.texel_scale * float(1u << mip);
				if (min_caster_texels > 0.0f && box_extent < min_caster_texels * mip_texel) {
					continue;
				}
				if (dir_confirm(mip, (rec.packed_page >> 8u) & 0xFFu, (rec.packed_page >> 16u) & 0xFFu)) {
					emit_dirty(d);
				}
			}
			return;
		}
		for (uint32_t mip = 0u; mip < VSM::MIP_COUNT; mip++) {
			const Vector2i p0 = mip_p0[mip];
			const Vector2i p1 = mip_p1[mip];
			if (p0.x > p1.x || p0.y > p1.y) {
				continue;
			}
			const uint32_t side = VSM::PAGES_PER_SIDE >> mip;
			const uint32_t mask = side - 1u;
			const uint32_t mip_off = VSM::mip_entry_offset(mip);
			const uint32_t xm0 = mip_xm0[mip];
			const uint32_t xm1 = mip_xm1[mip];
			for (int32_t ay = p0.y; ay <= p1.y; ay++) {
				const uint32_t sy = uint32_t(ay) & mask;
				const uint32_t row_base = mip_off + sy * side;
				auto visit = [&](uint32_t p_sx) {
					uint32_t d = 0u;
					if (!resolve_dirty(row_base + p_sx, d)) {
						return;
					}
					if ((p_dirty[d].flags & p_req_dirty) == 0u) {
						return;
					}
					if (dir_confirm(mip, p_sx, sy)) {
						emit_dirty(d);
					}
				};
				if (side > 32u) {
					const uint32_t row_word = map_mask_base + (row_base >> 5u);
					if (xm0 != 0u) {
						uint32_t bits = p_dirty_mask[row_word] & xm0;
						while (bits != 0u) {
							const uint32_t b = ctz32(bits);
							bits &= bits - 1u;
							visit(b);
						}
					}
					if (xm1 != 0u) {
						uint32_t bits = p_dirty_mask[row_word + 1u] & xm1;
						while (bits != 0u) {
							const uint32_t b = ctz32(bits);
							bits &= bits - 1u;
							visit(32u + b);
						}
					}
				} else {
					const uint32_t shift = row_base & 31u;
					uint32_t bits = (p_dirty_mask[map_mask_base + (row_base >> 5u)] >> shift) & xm0;
					while (bits != 0u) {
						const uint32_t b = ctz32(bits);
						bits &= bits - 1u;
						visit(b);
					}
				}
			}
		}
		return;
	}

	// Local perspective face.
	float lx[8];
	float ly[8];
	float lw[8];
	uint32_t out_near = 0u;
	uint32_t out_far = 0u;
	uint32_t out_left = 0u;
	uint32_t out_right = 0u;
	uint32_t out_bottom = 0u;
	uint32_t out_top = 0u;
	float min_w = 0.0f;
	for (int c = 0; c < 8; c++) {
		const Vector3 cp((c & 1) ? p_max.x : p_min.x, (c & 2) ? p_max.y : p_min.y, (c & 4) ? p_max.z : p_min.z);
		const float x = VSM::row_dot(p_md.rows[0], cp);
		const float y = VSM::row_dot(p_md.rows[1], cp);
		const float w = VSM::row_dot(p_md.rows[3], cp);
		lx[c] = x;
		ly[c] = y;
		lw[c] = w;
		min_w = c == 0 ? w : MIN(min_w, w);
		out_near += w < p_md.near_w ? 1u : 0u;
		out_far += w > p_md.max_distance ? 1u : 0u;
		out_left += x < -w ? 1u : 0u;
		out_right += x > w ? 1u : 0u;
		out_bottom += y < -w ? 1u : 0u;
		out_top += y > w ? 1u : 0u;
	}
	if (out_near == 8u || out_far == 8u) {
		return;
	}
	const float closest_w = MAX(min_w, p_md.near_w);
	if (min_caster_texels > 0.0f && box_extent < min_caster_texels * (p_md.texel_scale * closest_w)) {
		return;
	}
	auto local_confirm = [&](uint32_t p_mip, uint32_t p_sx, uint32_t p_sy) -> bool {
		Vector2 px_min;
		Vector2 px_max;
		float min_depth = 0.0f;
		bool straddles = false;
		return nextgeo_vsm_aabb_page_bounds(p_min, p_max, p_md, p_mip, Vector2i(int32_t(p_sx), int32_t(p_sy)), px_min, px_max, min_depth, straddles);
	};
	if (min_w <= p_md.near_w) {
		for (uint32_t d = p_d_offset; d < p_map_d_end; d++) {
			const VSM::DirtyPageRecord &rec = p_dirty[d];
			if ((rec.flags & p_req_dirty) == 0u) {
				continue;
			}
			const uint32_t mip = rec.packed_page & 0xFFu;
			if (mip >= VSM::MIP_COUNT) {
				continue;
			}
			const float mip_texel = (p_md.texel_scale * closest_w) * float(1u << mip);
			if (min_caster_texels > 0.0f && box_extent < min_caster_texels * mip_texel) {
				continue;
			}
			if (local_confirm(mip, (rec.packed_page >> 8u) & 0xFFu, (rec.packed_page >> 16u) & 0xFFu)) {
				emit_dirty(d);
			}
		}
		return;
	}
	if (out_left == 8u || out_right == 8u || out_bottom == 8u || out_top == 8u) {
		return;
	}
	float min_u = (lx[0] / lw[0]) * 0.5f + 0.5f;
	float max_u = min_u;
	float min_v = (ly[0] / lw[0]) * 0.5f + 0.5f;
	float max_v = min_v;
	for (int c = 1; c < 8; c++) {
		const float u = (lx[c] / lw[c]) * 0.5f + 0.5f;
		const float v = (ly[c] / lw[c]) * 0.5f + 0.5f;
		min_u = MIN(min_u, u);
		max_u = MAX(max_u, u);
		min_v = MIN(min_v, v);
		max_v = MAX(max_v, v);
	}
	const float cu0 = CLAMP(min_u, 0.0f, 1.0f);
	const float cu1 = CLAMP(max_u, 0.0f, 1.0f);
	const float cv0 = CLAMP(min_v, 0.0f, 1.0f);
	const float cv1 = CLAMP(max_v, 0.0f, 1.0f);

	uint32_t mip_sy0[VSM::MIP_COUNT] = {};
	uint32_t mip_sy1[VSM::MIP_COUNT] = {};
	uint32_t mip_xm0[VSM::MIP_COUNT] = {};
	uint32_t mip_xm1[VSM::MIP_COUNT] = {};
	uint32_t rect_pages = 0u;
	uint32_t mask_words = 0u;
	for (uint32_t mip = 0u; mip < VSM::MIP_COUNT; mip++) {
		const float mip_texel = (p_md.texel_scale * closest_w) * float(1u << mip);
		if (min_caster_texels > 0.0f && box_extent < min_caster_texels * mip_texel) {
			mip_xm0[mip] = 0u;
			mip_xm1[mip] = 0u;
			continue;
		}
		const uint32_t side = VSM::PAGES_PER_SIDE >> mip;
		const float fn = float(side);
		const int32_t max_slot = int32_t(side) - 1;
		const uint32_t sx0 = uint32_t(CLAMP(int32_t(std::floor(cu0 * fn)) - 1, 0, max_slot));
		const uint32_t sx1 = uint32_t(CLAMP(int32_t(std::floor(cu1 * fn)) + 1, 0, max_slot));
		const uint32_t sy0 = uint32_t(CLAMP(int32_t(std::floor(cv0 * fn)) - 1, 0, max_slot));
		const uint32_t sy1 = uint32_t(CLAMP(int32_t(std::floor(cv1 * fn)) + 1, 0, max_slot));
		mip_sy0[mip] = sy0;
		mip_sy1[mip] = sy1;
		VSM::dirty_mask_x_masks(side, sx0, sx1, mip_xm0[mip], mip_xm1[mip]);
		const uint32_t w = sx1 - sx0 + 1u;
		const uint32_t h = sy1 - sy0 + 1u;
		rect_pages += w * h;
		const uint32_t words_per_row = (side > 32u) ? ((mip_xm0[mip] != 0u ? 1u : 0u) + (mip_xm1[mip] != 0u ? 1u : 0u)) : 1u;
		mask_words += h * words_per_row;
	}
	if (!p_force_mask_walk && (map_active_dirty <= mask_words || rect_pages >= 1800u)) {
		for (uint32_t d = p_d_offset; d < p_map_d_end; d++) {
			const VSM::DirtyPageRecord &rec = p_dirty[d];
			if ((rec.flags & p_req_dirty) == 0u) {
				continue;
			}
			const uint32_t mip = rec.packed_page & 0xFFu;
			if (mip >= VSM::MIP_COUNT) {
				continue;
			}
			const float mip_texel = (p_md.texel_scale * closest_w) * float(1u << mip);
			if (min_caster_texels > 0.0f && box_extent < min_caster_texels * mip_texel) {
				continue;
			}
			if (local_confirm(mip, (rec.packed_page >> 8u) & 0xFFu, (rec.packed_page >> 16u) & 0xFFu)) {
				emit_dirty(d);
			}
		}
		return;
	}
	for (uint32_t mip = 0u; mip < VSM::MIP_COUNT; mip++) {
		const uint32_t side = VSM::PAGES_PER_SIDE >> mip;
		const uint32_t mip_off = VSM::mip_entry_offset(mip);
		const uint32_t xm0 = mip_xm0[mip];
		const uint32_t xm1 = mip_xm1[mip];
		if (xm0 == 0u && xm1 == 0u) {
			continue;
		}
		for (uint32_t sy = mip_sy0[mip]; sy <= mip_sy1[mip]; sy++) {
			const uint32_t row_base = mip_off + sy * side;
			auto visit = [&](uint32_t p_sx) {
				uint32_t d = 0u;
				if (!resolve_dirty(row_base + p_sx, d)) {
					return;
				}
				if ((p_dirty[d].flags & p_req_dirty) == 0u) {
					return;
				}
				if (local_confirm(mip, p_sx, sy)) {
					emit_dirty(d);
				}
			};
			if (side > 32u) {
				const uint32_t row_word = map_mask_base + (row_base >> 5u);
				if (xm0 != 0u) {
					uint32_t bits = p_dirty_mask[row_word] & xm0;
					while (bits != 0u) {
						const uint32_t b = ctz32(bits);
						bits &= bits - 1u;
						visit(b);
					}
				}
				if (xm1 != 0u) {
					uint32_t bits = p_dirty_mask[row_word + 1u] & xm1;
					while (bits != 0u) {
						const uint32_t b = ctz32(bits);
						bits &= bits - 1u;
						visit(32u + b);
					}
				}
			} else {
				const uint32_t shift = row_base & 31u;
				uint32_t bits = (p_dirty_mask[map_mask_base + (row_base >> 5u)] >> shift) & xm0;
				while (bits != 0u) {
					const uint32_t b = ctz32(bits);
					bits &= bits - 1u;
					visit(b);
				}
			}
		}
	}
}

// GodotNext: vsm_overflow_retry (#336). CPU twins for GPU retry rounds (matches cluster_cull.glsl
// VSM_SETUP round 1..R, COMMIT round R+1, and vsm_ng_mark_overflow).
struct NextGeoVSMRetryBlock {
	NextGeoVSMCounters counters;
	uint32_t retry[NEXTGEO_VSM_RETRY_WORDS] = {};
};
static_assert(sizeof(NextGeoVSMRetryBlock) == NEXTGEO_VSM_COUNTER_BUFFER_BYTES, "NextGeoVSMRetryBlock must match GPU counter+retry buffer size.");

inline uint32_t nextgeo_vsm_popcount32(uint32_t p_v) {
	p_v = p_v - ((p_v >> 1u) & 0x55555555u);
	p_v = (p_v & 0x33333333u) + ((p_v >> 2u) & 0x33333333u);
	return (((p_v + (p_v >> 4u)) & 0x0F0F0F0Fu) * 0x01010101u) >> 24u;
}

inline uint32_t nextgeo_vsm_lsb32(uint32_t p_bits) {
#if defined(__GNUC__) || defined(__clang__)
	return uint32_t(__builtin_ctz(p_bits));
#else
	uint32_t b = 0u;
	while (((p_bits >> b) & 1u) == 0u) {
		b++;
	}
	return b;
#endif
}

inline uint32_t nextgeo_vsm_msb32(uint32_t p_bits) {
#if defined(__GNUC__) || defined(__clang__)
	return 31u - uint32_t(__builtin_clz(p_bits));
#else
	uint32_t b = 31u;
	while (((p_bits >> b) & 1u) == 0u) {
		b--;
	}
	return b;
#endif
}

inline void nextgeo_vsm_retry_clear_per_view_counters(NextGeoVSMCounters &r_c) {
	r_c.seeded_pairs = 0u;
	for (uint32_t lvl = 0u; lvl < 8u; lvl++) {
		r_c.bvh_level_counts[lvl] = 0u;
	}
	r_c.group_count = 0u;
	r_c.cluster_count = 0u;
	r_c.sw_clusters = 0u;
	r_c.hw_clusters = 0u;
	r_c.prog_sw_clusters = 0u;
	r_c.prog_hw_clusters = 0u;
	r_c.hiz_culled_nodes = 0u;
	r_c.hiz_culled_clusters = 0u;
	r_c.overflow = 0u;
	r_c.redraw_marks = 0u;
	r_c.sw_writes = 0u;
	r_c.sink = 0u;
	r_c.hiz_pages_built = 0u;
	r_c.static_clusters = 0u;
	r_c.dynamic_clusters = 0u;
	r_c.always_layer0_clusters = 0u;
	r_c.distance_fixed_clusters = 0u;
	r_c.vertex_offset_distance_fixed = 0u;
	r_c.vertex_offset_clamped = 0u;
	r_c.voxel_bricks = 0u;
	r_c.voxel_writes = 0u;
	r_c.partial_pages = 0u;
	r_c.partial_deferred = 0u;
	r_c.retry_rounds_active = 0u;
	r_c.retry_pages = 0u;
	r_c.retry_overflow = 0u;
}

inline void nextgeo_vsm_retry_note_overflow(NextGeoVSMRetryBlock &r_block, uint32_t p_retry_rounds, const RendererVirtualShadowMapStorage::DirtyPageRecord &p_rec, uint32_t p_dirty_idx, uint32_t p_table_maps, uint32_t *r_page_table) {
	using VSM = RendererVirtualShadowMapStorage;
	r_block.counters.overflow++;
	if (p_retry_rounds > 0u) {
		const uint32_t d_begin = r_block.retry[NEXTGEO_VSM_RETRY_HDR_D_BEGIN];
		if (p_dirty_idx >= d_begin) {
			const uint32_t rel = p_dirty_idx - d_begin;
			if (rel < NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX) {
				r_block.retry[NEXTGEO_VSM_RETRY_F_BASE + (rel >> 5u)] |= (1u << (rel & 31u));
			}
		}
		return;
	}
	const uint32_t mip = p_rec.packed_page & 0xFFu;
	if (r_page_table == nullptr || p_rec.map >= p_table_maps || mip >= VSM::MIP_COUNT) {
		return;
	}
	const uint32_t sx = (p_rec.packed_page >> 8u) & 0xFFu;
	const uint32_t sy = (p_rec.packed_page >> 16u) & 0xFFu;
	uint32_t &entry = r_page_table[VSM::entry_index(p_rec.map, mip, sx, sy)];
	if (VSM::entry_mark_partial(entry)) {
		r_block.counters.partial_pages++;
	}
	r_block.counters.redraw_marks++;
}

inline uint32_t nextgeo_vsm_retry_min_ratio_q8(const NextGeoVSMCounters &p_prev, uint32_t p_node_cap, uint32_t p_group_cap, uint32_t p_cluster_cap, uint32_t p_voxel_cap) {
	auto ratio_q8 = [](uint32_t p_demand, uint32_t p_cap) -> uint32_t {
		if (p_cap == 0u || p_demand <= p_cap) {
			return 256u;
		}
		const uint32_t capped = MIN(p_cap, 0x00FFFFFFu);
		return (capped << 8u) / p_demand;
	};
	uint32_t mr = 256u;
	mr = MIN(mr, ratio_q8(p_prev.seeded_pairs, p_node_cap));
	for (uint32_t lvl = 0u; lvl < 8u; lvl++) {
		mr = MIN(mr, ratio_q8(p_prev.bvh_level_counts[lvl], p_node_cap));
	}
	mr = MIN(mr, ratio_q8(p_prev.group_count, p_group_cap));
	mr = MIN(mr, ratio_q8(p_prev.cluster_count, p_cluster_cap));
	if (p_voxel_cap > 0u) {
		mr = MIN(mr, ratio_q8(p_prev.voxel_bricks, p_voxel_cap));
	}
	return mr;
}

inline uint32_t nextgeo_vsm_retry_max_util_q8(const NextGeoVSMCounters &p_prev, uint32_t p_node_cap, uint32_t p_group_cap, uint32_t p_cluster_cap, uint32_t p_voxel_cap) {
	auto util_q8 = [](uint32_t p_count, uint32_t p_cap) -> uint32_t {
		if (p_cap == 0u) {
			return 0u;
		}
		const uint32_t clamped = MIN(p_count, p_cap);
		return (MIN(clamped, 0x00FFFFFFu) << 8u) / p_cap;
	};
	uint32_t mu = util_q8(p_prev.seeded_pairs, p_node_cap);
	for (uint32_t lvl = 0u; lvl < 8u; lvl++) {
		mu = MAX(mu, util_q8(p_prev.bvh_level_counts[lvl], p_node_cap));
	}
	mu = MAX(mu, util_q8(p_prev.group_count, p_group_cap));
	mu = MAX(mu, util_q8(p_prev.cluster_count, p_cluster_cap));
	if (p_voxel_cap > 0u) {
		mu = MAX(mu, util_q8(p_prev.voxel_bricks, p_voxel_cap));
	}
	return mu;
}

// Mirrors VSM_SETUP when push.round in 1..retry_rounds. Returns true when this retry round is active
// (z_count > 0 and K_r > 0), populating r_cur's S/P/F masks, headers, and map z-range.
inline bool nextgeo_vsm_retry_setup(
		uint32_t p_round,
		const NextGeoVSMRetryBlock &p_prev,
		NextGeoVSMRetryBlock &r_cur,
		const RendererVirtualShadowMapStorage::DirtyPageRecord *p_dirty,
		const uint32_t *p_dirty_maps,
		const uint32_t *p_dirty_offsets,
		uint32_t p_table_maps,
		uint32_t p_map_begin,
		uint32_t p_map_count,
		uint32_t p_node_cap,
		uint32_t p_group_cap,
		uint32_t p_cluster_cap,
		uint32_t p_voxel_cap) {
	using VSM = RendererVirtualShadowMapStorage;
	const uint32_t prev_active = p_prev.retry[NEXTGEO_VSM_RETRY_HDR_ACTIVE];
	const uint32_t prev_rounds_active = (p_round == 1u) ? 0u : p_prev.retry[NEXTGEO_VSM_RETRY_HDR_ROUNDS_ACTIVE];
	const uint32_t prev_pages_accum = (p_round == 1u) ? 0u : p_prev.retry[NEXTGEO_VSM_RETRY_HDR_RETRY_PAGES_ACCUM];
	const uint32_t prev_ovf_accum = (p_round == 1u) ? 0u : (p_prev.retry[NEXTGEO_VSM_RETRY_HDR_RETRY_OVF_ACCUM] + (prev_active != 0u ? p_prev.counters.overflow : 0u));

	auto deactivate = [&]() -> bool {
		if (r_cur.retry[NEXTGEO_VSM_RETRY_HDR_ACTIVE] != 0u) {
			nextgeo_vsm_retry_clear_per_view_counters(r_cur.counters);
		}
		r_cur.retry[NEXTGEO_VSM_RETRY_HDR_ACTIVE] = 0u;
		r_cur.retry[NEXTGEO_VSM_RETRY_HDR_Z_BASE] = 0u;
		r_cur.retry[NEXTGEO_VSM_RETRY_HDR_Z_COUNT] = 0u;
		r_cur.retry[NEXTGEO_VSM_RETRY_HDR_K] = 0u;
		r_cur.retry[NEXTGEO_VSM_RETRY_HDR_PENDING] = 0u;
		r_cur.retry[NEXTGEO_VSM_RETRY_HDR_ROUNDS_ACTIVE] = prev_rounds_active;
		r_cur.retry[NEXTGEO_VSM_RETRY_HDR_RETRY_PAGES_ACCUM] = prev_pages_accum;
		r_cur.retry[NEXTGEO_VSM_RETRY_HDR_RETRY_OVF_ACCUM] = prev_ovf_accum;
		return false;
	};

	if (prev_active == 0u) {
		return deactivate();
	}

	const uint32_t d_begin = p_prev.retry[NEXTGEO_VSM_RETRY_HDR_D_BEGIN];
	const uint32_t active_pages = MIN(p_prev.retry[NEXTGEO_VSM_RETRY_HDR_SLICE], NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX);
	const uint32_t word_count = (active_pages + 31u) >> 5u;

	uint32_t pending_count = 0u;
	bool prev_failed_any = false;
	for (uint32_t w = 0u; w < NEXTGEO_VSM_RETRY_MASK_WORDS; w++) {
		uint32_t pw = 0u;
		if (w < word_count) {
			const uint32_t fw = p_prev.retry[NEXTGEO_VSM_RETRY_F_BASE + w];
			if (fw != 0u) {
				prev_failed_any = true;
			}
			if (p_round == 1u) {
				pw = fw;
			} else {
				pw = (p_prev.retry[NEXTGEO_VSM_RETRY_P_BASE + w] & ~p_prev.retry[NEXTGEO_VSM_RETRY_S_BASE + w]) | fw;
			}
			const uint32_t rem_bits = active_pages - (w << 5u);
			if (rem_bits < 32u) {
				pw &= (1u << rem_bits) - 1u;
			}
		}
		r_cur.retry[NEXTGEO_VSM_RETRY_P_BASE + w] = pw;
		r_cur.retry[NEXTGEO_VSM_RETRY_S_BASE + w] = 0u;
		r_cur.retry[NEXTGEO_VSM_RETRY_F_BASE + w] = 0u;
		if (pw != 0u) {
			pending_count += nextgeo_vsm_popcount32(pw);
		}
	}
	if (pending_count == 0u) {
		return deactivate();
	}

	// Compute page quota K_r:
	// - Round 1 uses a 0.5x split factor because atomic arrival order marks 94-100% of active pages partial on even
	//   tiny overflows and break-on-overflow understates true cluster/voxel demand.
	// - Subsequent rounds halve on repeated overflow or scale to ~85% (218/256) of observed peak utilization on success.
	uint32_t k = pending_count;
	if (p_round == 1u) {
		const uint32_t mr = nextgeo_vsm_retry_min_ratio_q8(p_prev.counters, p_node_cap, p_group_cap, p_cluster_cap, p_voxel_cap);
		const uint32_t est = MAX((active_pages * mr) >> 9u, 1u);
		k = MIN(pending_count, est);
	} else {
		const uint32_t prev_k = MAX(p_prev.retry[NEXTGEO_VSM_RETRY_HDR_K], 1u);
		if (prev_failed_any || p_prev.counters.overflow > 0u) {
			const uint32_t mr = nextgeo_vsm_retry_min_ratio_q8(p_prev.counters, p_node_cap, p_group_cap, p_cluster_cap, p_voxel_cap);
			const uint32_t est = MAX(MIN(prev_k >> 1u, (prev_k * mr) >> 9u), 1u);
			k = MIN(pending_count, est);
		} else {
			const uint32_t mu = nextgeo_vsm_retry_max_util_q8(p_prev.counters, p_node_cap, p_group_cap, p_cluster_cap, p_voxel_cap);
			if (mu > 0u) {
				const uint32_t est = MAX((prev_k * 218u) / mu, 1u);
				k = MIN(pending_count, est);
			}
		}
	}

	uint32_t selected = 0u;
	uint32_t first_i = NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX;
	uint32_t last_i = 0u;
	if (pending_count <= k) {
		for (uint32_t w = 0u; w < word_count; w++) {
			const uint32_t pw = r_cur.retry[NEXTGEO_VSM_RETRY_P_BASE + w];
			r_cur.retry[NEXTGEO_VSM_RETRY_S_BASE + w] = pw;
			if (pw != 0u) {
				const uint32_t lo_bit = (w << 5u) + nextgeo_vsm_lsb32(pw);
				const uint32_t hi_bit = (w << 5u) + nextgeo_vsm_msb32(pw);
				first_i = MIN(first_i, lo_bit);
				last_i = MAX(last_i, hi_bit);
			}
		}
		selected = pending_count;
	} else {
		// Pages without a whole copy first: a failure leaves them without some or all of their shadow. The others get theirs back
		// (MODE_RESTORE). In each half ENTRY_COARSE fallback pages first (zero-VRAM fallback protection for directional
		// resident mips 4-6 and local root pages), then dirty-index order (coarsest clipmap levels first).
		for (uint32_t pick = 0u; pick < 4u && selected < k; pick++) {
			for (uint32_t w = 0u; w < word_count && selected < k; w++) {
				uint32_t bits = r_cur.retry[NEXTGEO_VSM_RETRY_P_BASE + w] & ~r_cur.retry[NEXTGEO_VSM_RETRY_S_BASE + w];
				while (bits != 0u && selected < k) {
					const uint32_t b = nextgeo_vsm_lsb32(bits);
					bits &= bits - 1u;
					const uint32_t i = (w << 5u) + b;
					uint32_t rank = 3u; // Without the dirty records, dirty-index order alone.
					if (p_dirty != nullptr) {
						const uint32_t flags = p_dirty[d_begin + i].flags;
						rank = (VSM::dirty_record_whole(d_begin + i, flags) ? 2u : 0u) + ((flags & VSM::ENTRY_COARSE) != 0u ? 0u : 1u);
					}
					if (rank == pick) {
						r_cur.retry[NEXTGEO_VSM_RETRY_S_BASE + w] |= (1u << b);
						first_i = MIN(first_i, i);
						last_i = MAX(last_i, i);
						selected++;
					}
				}
			}
		}
	}

	if (selected == 0u || first_i > last_i) {
		return deactivate();
	}

	const uint32_t z_first_end = nextgeo_vsm_count_active_dirty_maps(p_dirty_maps, p_dirty_offsets, p_table_maps, p_map_begin, p_map_count, active_pages, d_begin + first_i + 1u);
	const uint32_t z_last_end = nextgeo_vsm_count_active_dirty_maps(p_dirty_maps, p_dirty_offsets, p_table_maps, p_map_begin, p_map_count, active_pages, d_begin + last_i + 1u);
	const uint32_t z_base = z_first_end > 0u ? (z_first_end - 1u) : 0u;
	const uint32_t z_count = z_last_end > z_base ? (z_last_end - z_base) : 0u;
	if (z_count == 0u) {
		return deactivate();
	}

	nextgeo_vsm_retry_clear_per_view_counters(r_cur.counters);
	r_cur.counters.dirty_pages = p_prev.counters.dirty_pages;
	r_cur.counters.dirty_page_slice = p_prev.counters.dirty_page_slice;
	r_cur.retry[NEXTGEO_VSM_RETRY_HDR_ACTIVE] = 1u;
	r_cur.retry[NEXTGEO_VSM_RETRY_HDR_D_BEGIN] = d_begin;
	r_cur.retry[NEXTGEO_VSM_RETRY_HDR_SLICE] = active_pages;
	r_cur.retry[NEXTGEO_VSM_RETRY_HDR_Z_BASE] = z_base;
	r_cur.retry[NEXTGEO_VSM_RETRY_HDR_Z_COUNT] = z_count;
	r_cur.retry[NEXTGEO_VSM_RETRY_HDR_K] = selected;
	r_cur.retry[NEXTGEO_VSM_RETRY_HDR_PENDING] = pending_count;
	r_cur.retry[NEXTGEO_VSM_RETRY_HDR_ROUNDS_ACTIVE] = prev_rounds_active + 1u;
	r_cur.retry[NEXTGEO_VSM_RETRY_HDR_RETRY_PAGES_ACCUM] = prev_pages_accum + selected;
	r_cur.retry[NEXTGEO_VSM_RETRY_HDR_RETRY_OVF_ACCUM] = prev_ovf_accum;
	return true;
}

// GodotNext: vsm_lod_coupling. Quantized hysteresis coupling of VSM max_texel_error to the main
// view's effective pixel error (max_pixel_error * adaptive_error_scale) so dense backed-off scenes
// do not cast 1-texel fine shadows onto coarse main-view silhouettes (self-shadow acne) or waste
// VSM cluster budget refining invisible silhouettes. Returns exact 1.0 on default (MPE=1, scale=1)
// views and steps cleanly among {1, 2, 4} with hysteresis so cached VSM pages never thrash.
inline float nextgeo_vsm_coupled_max_texel_error(float p_prev_vsm_error, float p_main_effective_error) {
	const float cur = p_prev_vsm_error >= 3.0f ? 4.0f : (p_prev_vsm_error >= 1.5f ? 2.0f : NEXTGEO_VSM_DEFAULT_MAX_TEXEL_ERROR);
	const float eff = std::isfinite(p_main_effective_error) ? MAX(p_main_effective_error, NEXTGEO_VSM_DEFAULT_MAX_TEXEL_ERROR) : NEXTGEO_VSM_DEFAULT_MAX_TEXEL_ERROR;
	if (cur <= 1.0f) {
		if (eff >= 4.4f) {
			return 4.0f;
		}
		if (eff >= 2.2f) {
			return 2.0f;
		}
		return 1.0f;
	}
	if (cur <= 2.0f) {
		if (eff >= 4.4f) {
			return 4.0f;
		}
		if (eff <= 1.5f) {
			return 1.0f;
		}
		return 2.0f;
	}
	if (eff <= 1.5f) {
		return 1.0f;
	}
	if (eff <= 3.0f) {
		return 2.0f;
	}
	return 4.0f;
}

// Mirrors VSM_SETUP COMMIT (push.round == retry_rounds + 1). Marks (P_R \ S_R) U F_R as partial in r_page_table,
// counts first marks into r_main.counters.partial_pages, records residual pages for next view's slice rule,
// and publishes retry telemetry into r_main.counters. Returns the residual pages: the unfinished ones that do not get all
// of their old depth back (dirty_record_whole()). The others must not shrink the next view's slice.
inline uint32_t nextgeo_vsm_retry_commit(
		const NextGeoVSMRetryBlock &p_last,
		NextGeoVSMRetryBlock &r_main,
		const RendererVirtualShadowMapStorage::DirtyPageRecord *p_dirty,
		uint32_t p_table_maps,
		uint32_t *r_page_table) {
	using VSM = RendererVirtualShadowMapStorage;
	const uint32_t last_active = p_last.retry[NEXTGEO_VSM_RETRY_HDR_ACTIVE];
	r_main.counters.retry_rounds_active = p_last.retry[NEXTGEO_VSM_RETRY_HDR_ROUNDS_ACTIVE];
	r_main.counters.retry_pages = p_last.retry[NEXTGEO_VSM_RETRY_HDR_RETRY_PAGES_ACCUM];
	r_main.counters.retry_overflow = p_last.retry[NEXTGEO_VSM_RETRY_HDR_RETRY_OVF_ACCUM] + (last_active != 0u ? p_last.counters.overflow : 0u);
	if (last_active == 0u) {
		r_main.retry[NEXTGEO_VSM_RETRY_HDR_RESIDUAL_PAGES] = 0u;
		return 0u;
	}
	const uint32_t d_begin = p_last.retry[NEXTGEO_VSM_RETRY_HDR_D_BEGIN];
	const uint32_t active_pages = MIN(p_last.retry[NEXTGEO_VSM_RETRY_HDR_SLICE], NEXTGEO_VSM_DIRTY_PAGE_SLICE_MAX);
	const uint32_t word_count = (active_pages + 31u) >> 5u;
	uint32_t residual = 0u;
	for (uint32_t w = 0u; w < word_count; w++) {
		uint32_t rem = (p_last.retry[NEXTGEO_VSM_RETRY_P_BASE + w] & ~p_last.retry[NEXTGEO_VSM_RETRY_S_BASE + w]) | p_last.retry[NEXTGEO_VSM_RETRY_F_BASE + w];
		const uint32_t rem_bits = active_pages - (w << 5u);
		if (rem_bits < 32u) {
			rem &= (1u << rem_bits) - 1u;
		}
		while (rem != 0u) {
			const uint32_t b = nextgeo_vsm_lsb32(rem);
			rem &= rem - 1u;
			const uint32_t dirty_idx = d_begin + (w << 5u) + b;
			residual += p_dirty != nullptr && VSM::dirty_record_whole(dirty_idx, p_dirty[dirty_idx].flags) ? 0u : 1u;
			if (p_dirty != nullptr && r_page_table != nullptr) {
				const VSM::DirtyPageRecord &rec = p_dirty[dirty_idx];
				const uint32_t mip = rec.packed_page & 0xFFu;
				if (rec.map < p_table_maps && mip < VSM::MIP_COUNT) {
					const uint32_t sx = (rec.packed_page >> 8u) & 0xFFu;
					const uint32_t sy = (rec.packed_page >> 16u) & 0xFFu;
					uint32_t &entry = r_page_table[VSM::entry_index(rec.map, mip, sx, sy)];
					if (VSM::entry_mark_partial(entry)) {
						r_main.counters.partial_pages++;
					}
					r_main.counters.redraw_marks++;
				}
			}
		}
	}
	r_main.retry[NEXTGEO_VSM_RETRY_HDR_RESIDUAL_PAGES] = residual;
	return residual;
}

} // namespace RendererRD

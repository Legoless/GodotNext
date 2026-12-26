/**************************************************************************/
/*  virtual_shadow_map_storage.h                                          */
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

#include "core/math/aabb.h"
#include "core/math/basis.h"
#include "core/math/projection.h"
#include "core/math/transform_3d.h"
#include "core/math/vector2.h"
#include "core/math/vector2i.h"
#include "core/math/vector3.h"
#include "core/string/ustring.h"
#include "core/templates/hash_map.h"
#include "core/templates/local_vector.h"
#include "core/templates/rid.h"
// GodotNext: vsm_settings_debug (#221).
#include "servers/rendering/rendering_server_enums.h"

// GodotNext: vsm_page_pool (#220, plan §21.3 contract S2, budget V6)
//
// The Virtual Shadow Map data model every other VSM task writes to:
// - the physical pool, a 2D R32_UINT array texture whose layer 0 holds static depth and layer 1
//   dynamic depth, as reversed-Z uint so that raster can use 32-bit imageAtomicMax;
// - one page-table buffer in which each virtual map owns a mip chain of 32-bit entries;
// - virtual maps per light: one per directional clipmap level, 1 per spot light, 6 per omni light
//   (cube faces) and 5 per area light (front hemisphere). A light's maps are contiguous and persist
//   per light instance, so caches survive frames.
//
// This class is the backend-independent core: the sizes, the entry format, map allocation, the
// clipmap math and the CPU model of the page lookup. The RenderingDevice side owns the GPU
// resources through the protected hooks. The sizes below are the only copies: GLSL gets them from
// get_glsl_defines().
class RendererVirtualShadowMapStorage {
public:
	// Provisional sizes. Plan §21.3.5 and #220 step 1 derive the final ones in PQ (§22) and record
	// them in Appendix A. Until then these are derived from Godot's own defaults, not copied from
	// another engine (§19); docs/godotnext/source-log/vsm.md records the derivation.
	static constexpr uint32_t PAGE_SIZE_SHIFT = 6;
	static constexpr uint32_t PAGE_SIZE = 1u << PAGE_SIZE_SHIFT; // Texels per page side.
	static constexpr uint32_t VIRTUAL_SIZE_SHIFT = 12;
	static constexpr uint32_t VIRTUAL_SIZE = 1u << VIRTUAL_SIZE_SHIFT; // Texels per map side at mip 0.
	static constexpr uint32_t PAGES_PER_SIDE_SHIFT = VIRTUAL_SIZE_SHIFT - PAGE_SIZE_SHIFT;
	static constexpr uint32_t PAGES_PER_SIDE = 1u << PAGES_PER_SIDE_SHIFT; // Pages per map side at mip 0.
	static constexpr uint32_t MIP_COUNT = PAGES_PER_SIDE_SHIFT + 1; // Down to one page.

	// Entries of mips 0 to p_mip - 1 of one map: mip m holds (PAGES_PER_SIDE >> m)^2 entries.
	static constexpr uint32_t mip_entry_offset(uint32_t p_mip) {
		return ((1u << (2 * MIP_COUNT)) - (1u << (2 * (MIP_COUNT - p_mip)))) / 3u;
	}
	// mip_entry_offset(MIP_COUNT); a constant cannot call a member function of its own class.
	static constexpr uint32_t ENTRIES_PER_MAP = ((1u << (2 * MIP_COUNT)) - 1u) / 3u;
	// GodotNext: vsm_footprint_culling (#317). One bit per (mip, page) entry in a map, laid out like the page table.
	static constexpr uint32_t DIRTY_MASK_WORDS_PER_MAP = (ENTRIES_PER_MAP + 31u) / 32u;
	static constexpr uint32_t ENTRY_BYTES = 4;
	static constexpr uint64_t MAP_TABLE_BYTES = uint64_t(ENTRIES_PER_MAP) * ENTRY_BYTES;

	// Page-table entry: the physical page's x in bits 0-11, its y in bits 12-23, flags in 24-31.
	static constexpr uint32_t ENTRY_PAGE_BITS = 12;
	static constexpr uint32_t ENTRY_PAGE_MASK = (1u << ENTRY_PAGE_BITS) - 1;
	static constexpr uint32_t ENTRY_FLAGS_SHIFT = 2 * ENTRY_PAGE_BITS;
	enum EntryFlags : uint32_t {
		ENTRY_ALLOCATED = 1u << 24, // The entry maps a physical page.
		ENTRY_REQUESTED = 1u << 25, // A pixel sampled the page this frame (#219).
		ENTRY_DIRTY_STATIC = 1u << 26, // Layer 0 must be re-rendered.
		ENTRY_DIRTY_DYNAMIC = 1u << 27, // Layer 1 must be re-rendered.
		ENTRY_COARSE = 1u << 28, // Kept resident for fog and transparents (#219).
		ENTRY_UNCACHED = 1u << 29, // Rendered every frame, never cached.
		ENTRY_SCROLLED = 1u << 30, // A clipmap scroll moved the page to new ground: re-render, keep the allocation.
		ENTRY_OVERFLOW = 1u << 31, // Without ENTRY_ALLOCATED: the pool overflowed when the page was requested (#219). With ENTRY_ALLOCATED and ENTRY_SCROLLED: a cull overflow left the page partly rendered (#336, entry_is_partial()).
		ENTRY_FLAGS_MASK = 0xFF000000u,
	};

	static constexpr uint32_t entry_pack(uint32_t p_page_x, uint32_t p_page_y, uint32_t p_flags) {
		return (p_page_x & ENTRY_PAGE_MASK) | ((p_page_y & ENTRY_PAGE_MASK) << ENTRY_PAGE_BITS) | (p_flags & ENTRY_FLAGS_MASK);
	}
	// GodotNext: vsm_partial_pages (#336). A page that a NextGeo or non-Nanite cull overflow left partly rendered: the
	// casters that fit rasterized into it, the rest did not. ENTRY_ALLOCATED | ENTRY_SCROLLED | ENTRY_OVERFLOW marks it
	// (ENTRY_OVERFLOW is otherwise only left on entries without a page). The overflow sites are its only writers, through
	// vsm_entry_mark_partial() in vsm_page_table_inc.glsl; every writer of plain ENTRY_SCROLLED clears it
	// (entry_mark_scrolled()), and the emit pass clears both bits of a requested entry (entry_after_emit()), as
	// MODE_RESTORE does once a page has its old depth back (entry_restore()). No lookup reads it yet: a partial page is
	// skipped as a plain scrolled one.
	static constexpr uint32_t ENTRY_PARTIAL_FLAGS = uint32_t(ENTRY_SCROLLED) | uint32_t(ENTRY_OVERFLOW);
	static constexpr bool entry_is_partial(uint32_t p_entry) {
		return (p_entry & (uint32_t(ENTRY_ALLOCATED) | ENTRY_PARTIAL_FLAGS)) == (uint32_t(ENTRY_ALLOCATED) | ENTRY_PARTIAL_FLAGS);
	}
	// The CPU model of vsm_entry_mark_partial(): the overflow sites' one atomicOr of ENTRY_PARTIAL_FLAGS. Returns true
	// when it marked the page first (it did not carry both bits before), which is when the counters count it.
	static constexpr bool entry_mark_partial(uint32_t &r_entry) {
		const bool first = (r_entry & ENTRY_PARTIAL_FLAGS) != ENTRY_PARTIAL_FLAGS;
		r_entry |= ENTRY_PARTIAL_FLAGS;
		return first;
	}
	// A plain scrolled entry, as the scroll pass (clipmap_apply_scroll()) and VSM_DEFER write it: ENTRY_SCROLLED set and
	// the partial marker cleared, so new ground or a page with none of its NextGeo casters never reads as partial.
	static constexpr uint32_t entry_mark_scrolled(uint32_t p_entry) {
		return (p_entry | uint32_t(ENTRY_SCROLLED)) & ~uint32_t(ENTRY_OVERFLOW);
	}
	static constexpr uint32_t entry_page_x(uint32_t p_entry) { return p_entry & ENTRY_PAGE_MASK; }
	static constexpr uint32_t entry_page_y(uint32_t p_entry) { return (p_entry >> ENTRY_PAGE_BITS) & ENTRY_PAGE_MASK; }
	static constexpr uint32_t entry_flags(uint32_t p_entry) { return p_entry & ENTRY_FLAGS_MASK; }

	// The physical pool. One page holds PAGE_SIZE^2 texels in each of the two layers.
	enum PoolQuality : uint32_t {
		POOL_QUALITY_LOW,
		POOL_QUALITY_MEDIUM,
		POOL_QUALITY_HIGH,
		POOL_QUALITY_EPIC,
		POOL_QUALITY_MAX,
	};
	static constexpr uint32_t POOL_LAYERS = 2; // 0: static depth, 1: dynamic depth.
	static constexpr uint32_t POOL_TEXEL_BYTES = 4; // R32_UINT.
	static constexpr uint64_t POOL_PAGE_BYTES = uint64_t(PAGE_SIZE) * PAGE_SIZE * POOL_TEXEL_BYTES * POOL_LAYERS;
	// The pool texture stays within 16384 texels per side, the 2D size limit of every target GPU.
	static constexpr uint32_t POOL_MAX_PAGES_PER_SIDE = 16384 / PAGE_SIZE;
	static constexpr uint32_t POOL_MAX_PAGES = POOL_MAX_PAGES_PER_SIDE * POOL_MAX_PAGES_PER_SIDE;
	// Budget V6: 64, 128, 256 and 512 MiB.
	static constexpr uint32_t pool_quality_pages(PoolQuality p_quality) {
		return p_quality == POOL_QUALITY_LOW ? 2048u : (p_quality == POOL_QUALITY_MEDIUM ? 4096u : (p_quality == POOL_QUALITY_HIGH ? 8192u : 16384u));
	}
	static constexpr uint64_t pool_bytes(uint32_t p_page_count) { return uint64_t(p_page_count) * POOL_PAGE_BYTES; }
	// The page grid of a pool: a power-of-two width, then as many rows as needed.
	static Vector2i pool_page_grid(uint32_t p_page_count);
	// GodotNext: vsm_dynamic_layer_skip (#319). Word 0 holds the pool page-grid width (0 disables skip);
	// words 1.. hold one bit per physical page, set when dynamic geometry is emitted to layer 1.
	static constexpr uint32_t dynamic_mask_words(uint32_t p_pool_pages) {
		return 1u + ((p_pool_pages > 0u ? p_pool_pages : 1u) + 31u) / 32u;
	}
	// Past the dynamic-layer bits, the same buffer holds one word per physical page: the static NextGeo clusters its
	// last draw emitted (vsm_page_cost_word() in vsm_page_table_inc.glsl).
	static constexpr uint32_t dynamic_mask_buffer_words(uint32_t p_pool_pages) {
		return dynamic_mask_words(p_pool_pages) + (p_pool_pages > 0u ? p_pool_pages : 1u);
	}
	// CPU model of vsm_pool_depth() in vsm_coarse_inc.glsl with the per-page dynamic-layer bitmask.
	static float pool_depth_with_dynamic_mask(uint32_t p_static_depth, uint32_t p_dynamic_depth, uint32_t p_texel_x, uint32_t p_texel_y, const uint32_t *p_dynamic_mask, uint32_t p_mask_words, bool *r_read_dynamic = nullptr);
	static const char *pool_quality_name(PoolQuality p_quality);

	// Virtual maps per light.
	enum MapKind : uint32_t {
		MAP_KIND_DIRECTIONAL, // One map per clipmap level.
		MAP_KIND_SPOT, // One map.
		MAP_KIND_OMNI, // Six cube faces.
		MAP_KIND_AREA, // Five faces, the front hemisphere.
		MAP_KIND_MAX,
	};
	static uint32_t map_kind_map_count(MapKind p_kind, uint32_t p_levels);

	// The page table grows in steps of TABLE_GROWTH_MAPS maps, up to TABLE_MAX_MAPS. 64 omni lights
	// and one directional light with every clipmap level take 400 maps: a 512-map table, 10.7 MiB,
	// within V6's 16 MiB.
	static constexpr uint32_t TABLE_GROWTH_MAPS = 128;
	static constexpr uint32_t TABLE_MAX_MAPS = 4096;
	static constexpr uint64_t table_bytes(uint32_t p_maps) { return uint64_t(p_maps) * MAP_TABLE_BYTES; }
	static constexpr uint32_t MAP_NONE = 0xFFFFFFFFu;

	// LightData::vsm_map_base is the light's first map, or MAP_NONE. LightData::vsm_flags holds the
	// map kind in bits 0-1 and the number of maps (clipmap levels or faces) in bits 2-6.
	static constexpr uint32_t LIGHT_FLAGS_KIND_MASK = 0x3u;
	static constexpr uint32_t LIGHT_FLAGS_COUNT_SHIFT = 2;
	static constexpr uint32_t LIGHT_FLAGS_COUNT_MASK = 0x1Fu;
	static constexpr uint32_t light_flags(MapKind p_kind, uint32_t p_map_count) {
		return (uint32_t(p_kind) & LIGHT_FLAGS_KIND_MASK) | ((p_map_count & LIGHT_FLAGS_COUNT_MASK) << LIGHT_FLAGS_COUNT_SHIFT);
	}
	// GodotNext: vsm_projection (#222). Bit 7: the view's light loop samples the light's maps instead of its
	// shadow atlas (vsm_shadow_directional() and vsm_shadow_local() in vsm_smrt_inc.glsl).
	static constexpr uint32_t LIGHT_FLAGS_SAMPLE = 1u << 7;
	static_assert((LIGHT_FLAGS_SAMPLE & (LIGHT_FLAGS_KIND_MASK | (LIGHT_FLAGS_COUNT_MASK << LIGHT_FLAGS_COUNT_SHIFT))) == 0, "LIGHT_FLAGS_SAMPLE must not overlap the kind and count bits.");
	// GodotNext: df_shadows (#214, plan §21.3 contract S7). Distance-field shadow flags packed into the
	// unused upper bits of LightData::vsm_flags and DirectionalLightData::vsm_flags:
	// - bit 8: the view's half-res R8 DF shadow mask array holds a layer for this light;
	// - bit 9: the light uses DF shadows exclusively (per-light DISTANCE_FIELD); clear = directional handoff;
	// - bits 12-15: layer index [0, DF_MAX_LIGHTS_PER_VIEW) in the DF shadow mask texture array.
	static constexpr uint32_t LIGHT_FLAGS_DF_SAMPLE = 1u << 8;
	static constexpr uint32_t LIGHT_FLAGS_DF_FULL = 1u << 9;
	static constexpr uint32_t LIGHT_FLAGS_DF_LAYER_SHIFT = 12;
	static constexpr uint32_t LIGHT_FLAGS_DF_LAYER_MASK = 0xFu;
	static constexpr uint32_t DF_MAX_LIGHTS_PER_VIEW = 8;
	static constexpr uint32_t DF_LAYER_NONE = 0xFFFFFFFFu;
	static constexpr uint32_t df_pack_flags(uint32_t p_layer, bool p_full) {
		return p_layer < DF_MAX_LIGHTS_PER_VIEW ? (LIGHT_FLAGS_DF_SAMPLE | (p_full ? LIGHT_FLAGS_DF_FULL : 0u) | ((p_layer & LIGHT_FLAGS_DF_LAYER_MASK) << LIGHT_FLAGS_DF_LAYER_SHIFT)) : 0u;
	}
	static constexpr uint32_t df_layer(uint32_t p_light_flags) {
		return (p_light_flags >> LIGHT_FLAGS_DF_LAYER_SHIFT) & LIGHT_FLAGS_DF_LAYER_MASK;
	}
	static_assert((LIGHT_FLAGS_DF_SAMPLE & (LIGHT_FLAGS_SAMPLE | LIGHT_FLAGS_KIND_MASK | (LIGHT_FLAGS_COUNT_MASK << LIGHT_FLAGS_COUNT_SHIFT))) == 0, "DF flags must not overlap VSM flags.");
	static_assert(DF_MAX_LIGHTS_PER_VIEW <= LIGHT_FLAGS_DF_LAYER_MASK + 1u, "DF layer index fits its 4-bit field.");
	// GodotNext: vsm_local_lights (#216, plan §21.3 contract S7).
	// - bit 10: distant local light (projected radius below quality-preset threshold) requesting coarse mips only;
	// - bits 16-23: per-light shadow_resolution_bias clamped to [-2, +4] mips as signed 8-bit fixed-point
	//   (1/16 mip step; 0 encodes 0.0 mips so lights without an explicit bias keep existing vsm_flags).
	static constexpr uint32_t LIGHT_FLAGS_DISTANT_COARSE = 1u << 10;
	static constexpr uint32_t LIGHT_FLAGS_RES_BIAS_SHIFT = 16;
	static constexpr uint32_t LIGHT_FLAGS_RES_BIAS_MASK = 0xFFu;
	static constexpr float RESOLUTION_BIAS_MIN = -2.0f;
	static constexpr float RESOLUTION_BIAS_MAX = 4.0f;
	static constexpr float RESOLUTION_BIAS_SCALE = 16.0f;
	static_assert((LIGHT_FLAGS_DISTANT_COARSE & (LIGHT_FLAGS_SAMPLE | LIGHT_FLAGS_DF_SAMPLE | LIGHT_FLAGS_DF_FULL | (LIGHT_FLAGS_DF_LAYER_MASK << LIGHT_FLAGS_DF_LAYER_SHIFT) | LIGHT_FLAGS_KIND_MASK | (LIGHT_FLAGS_COUNT_MASK << LIGHT_FLAGS_COUNT_SHIFT))) == 0, "LIGHT_FLAGS_DISTANT_COARSE must not overlap existing vsm_flags bits.");
	static_assert(((LIGHT_FLAGS_RES_BIAS_MASK << LIGHT_FLAGS_RES_BIAS_SHIFT) & (LIGHT_FLAGS_DISTANT_COARSE | LIGHT_FLAGS_SAMPLE | LIGHT_FLAGS_DF_SAMPLE | LIGHT_FLAGS_DF_FULL | (LIGHT_FLAGS_DF_LAYER_MASK << LIGHT_FLAGS_DF_LAYER_SHIFT) | LIGHT_FLAGS_KIND_MASK | (LIGHT_FLAGS_COUNT_MASK << LIGHT_FLAGS_COUNT_SHIFT))) == 0, "LIGHT_FLAGS_RES_BIAS must not overlap existing vsm_flags bits.");
	static float clamp_resolution_bias(float p_bias);
	static uint32_t pack_resolution_bias(float p_bias);
	static float unpack_resolution_bias(uint32_t p_light_flags);
	// Splits the packed resolution bias into a floor integer mip bias and a footprint scale in [1, 2).
	// Matches vsm_resolution_bias_parts() in vsm_mark_inc.glsl.
	static void resolution_bias_parts(uint32_t p_light_flags, int32_t &r_int_bias, float &r_footprint_scale);
	// The map of a light's clipmap level or face p_index, or MAP_NONE when the light has no maps or
	// p_index is not below its map count. The CPU model of vsm_light_map() in
	// vsm_page_table_inc.glsl: consumers never add an index to vsm_map_base themselves, since
	// MAP_NONE + 1 wraps to map 0.
	static constexpr uint32_t light_map(uint32_t p_map_base, uint32_t p_light_flags, uint32_t p_index) {
		return (p_map_base == MAP_NONE || p_index >= ((p_light_flags >> LIGHT_FLAGS_COUNT_SHIFT) & LIGHT_FLAGS_COUNT_MASK)) ? MAP_NONE : p_map_base + p_index;
	}

	// Directional clipmaps. Level l is a square of CLIPMAP_LEVEL0_EXTENT * 2^l meters in the plane
	// facing the light, centered on the camera. Its window origin snaps to whole mip 0 pages, and
	// the map is addressed toroidally: a world position's virtual texel is its absolute texel
	// modulo VIRTUAL_SIZE, at every mip. A camera move then only changes the pages that wrap.
	static constexpr float CLIPMAP_LEVEL0_EXTENT = 4.0f;
	static constexpr uint32_t CLIPMAP_MAX_LEVELS = 16;
	static uint32_t clipmap_level_count(float p_max_distance);
	static float clipmap_level_extent(uint32_t p_level);
	static float clipmap_page_world_size(uint32_t p_level);
	// The absolute mip 0 page of the low corner of the level's window around p_center (light-plane
	// coordinates in meters).
	static Vector2i clipmap_level_origin(const Vector2 &p_center, uint32_t p_level);
	// The windows move by whole pages, so a border at a window's edge moves a strip a page wide to another level in one
	// frame. Where pixels ask for finer texels than a level has, its border is therefore a square around the exact camera
	// (clipmap_level_share()), as far out as the window reaches wherever the camera is in its page. Over the last
	// CLIPMAP_BAND_PAGES pages before the border, the level and the next one share the pixels.
	static constexpr uint32_t CLIPMAP_BAND_PAGES = 2;
	// The absolute page at p_mip where the level's window starts: floor(p_origin / 2^p_mip).
	static Vector2i clipmap_mip_origin(const Vector2i &p_origin, uint32_t p_mip);

	// The page slots a scroll moves to new ground, per mip: whole columns and whole rows, as wrapped
	// ranges of slots [start, start + count) modulo the mip's pages per side.
	struct ScrollRange {
		uint32_t col_start = 0;
		uint32_t col_count = 0;
		uint32_t row_start = 0;
		uint32_t row_count = 0;
	};
	struct ClipmapScroll {
		ScrollRange mips[MIP_COUNT];
		bool any = false;
	};
	static ClipmapScroll clipmap_scroll(const Vector2i &p_old_origin, const Vector2i &p_new_origin);
	static ClipmapScroll clipmap_scroll_all();
	static bool clipmap_scroll_hits(const ClipmapScroll &p_scroll, uint32_t p_mip, uint32_t p_x, uint32_t p_y);
	// The CPU model of the scroll pass: sets ENTRY_SCROLLED on every allocated entry of the map in a
	// moved column or row, and clears the partial marker there (entry_mark_scrolled(), #336). Returns how
	// many entries it marked.
	static uint32_t clipmap_apply_scroll(uint32_t *r_map_entries, const ClipmapScroll &p_scroll);

	// The CPU model of vsm_lookup() in vsm_page_table_inc.glsl, for spot, omni and area maps. p_uv
	// is clamped to [0, 1] and p_mip to the last mip. The lookup starts at p_mip and falls back to
	// coarser mips until it finds an allocated entry. Without one, valid is false and mip is
	// MIP_COUNT. A map that is MAP_NONE or not below p_table_maps (the table's map count) is invalid,
	// as on the GPU.
	struct LookupResult {
		uint32_t texel_x = 0;
		uint32_t texel_y = 0;
		uint32_t mip = MIP_COUNT;
		uint32_t entry = 0;
		bool valid = false;
	};
	static uint32_t entry_index(uint32_t p_map, uint32_t p_mip, uint32_t p_page_x, uint32_t p_page_y);
	static LookupResult lookup(const uint32_t *p_table, uint32_t p_table_maps, uint32_t p_map, const Vector2 &p_uv, uint32_t p_mip, bool p_fallback = true);
	// The CPU model of vsm_lookup_clipmap(), for a directional clipmap level. p_level_origin is the
	// absolute mip 0 page where the level's window starts (get_clipmap_origin()), and p_texel the
	// absolute mip 0 virtual texel; both may be negative. At mip m the window starts at
	// floor(p_level_origin / 2^m) and holds PAGES_PER_SIDE >> m pages, so when the origin is not a
	// multiple of 2^m the level's far edge is outside it and its slot holds the near edge. The lookup
	// is invalid for a texel outside the level, and stops falling back at the first mip whose page
	// is outside that mip's window (every coarser mip's is too); the caller then tries the next
	// clipmap level.
	static LookupResult lookup_clipmap(const uint32_t *p_table, uint32_t p_table_maps, uint32_t p_map, const Vector2i &p_level_origin, const Vector2i &p_texel, uint32_t p_mip, bool p_fallback = true);

	// "#define VSM_..." lines for every shader that includes vsm_page_table_inc.glsl.
	static String get_glsl_defines();

	/* PAGE MARKING AND ALLOCATION (#219, plan §21.3 contract S3) */

	// Fog froxels and transparents request the coarsest COARSE_MIPS mips only.
	static constexpr uint32_t COARSE_MIPS = 2;
	static constexpr uint32_t COARSE_FIRST_MIP = MIP_COUNT - COARSE_MIPS;
	// Always-resident pages (UE's coarse pages; lead decision 2026-11-16): every marked view requests,
	// for every light with maps, the root page (the last mip) of each spot, omni and area face, and
	// every page of mips CLIPMAP_RESIDENT_MIP and coarser of each directional clipmap level (21 per
	// level). Allocation hands them out before any other request, so a sample whose own page
	// overflowed still finds one: its face's root page, or the resident mips of its level or the next
	// level. A level's window lies within pages 16 to 48 of the next level's, and that level's mip m
	// window holds pages [0, 64 - (origin mod 2^m)): mip 4 is the finest mip whose window always
	// holds the whole finer level. The last level has no next level: a pixel request there outside
	// the resident mips' window also requests, as a coarse request, its page at the coarsest mip
	// whose window holds the point (mark_directional_point()).
	static constexpr uint32_t CLIPMAP_RESIDENT_MIP = 4;
	// Overflow: in every frame whose requests the pool could not hold, the maps that requested the
	// most pages take one mip coarser, up to OVERFLOW_MAX_BIAS; without overflow they give one mip
	// back per OVERFLOW_DECAY_FRAMES frames. Both count frames, not views: a map rises at most once
	// per frame however many views overflow, and only a frame's first marked view moves the decay.
	static constexpr uint32_t OVERFLOW_MAX_BIAS = 3;
	static constexpr uint32_t OVERFLOW_DECAY_FRAMES = 30;
	// The overflow bias state of a map: bits 0-7 the bias, 8-15 frames without overflow, this bit once the bias
	// rose in the frame of the last update, and from OVERFLOW_BIAS_MARKED_SHIFT on the bias before that update: the
	// one the last view marked its pages with.
	static constexpr uint32_t OVERFLOW_BIAS_RAISED = 1u << 16;
	static constexpr uint32_t OVERFLOW_BIAS_MARKED_SHIFT = 24;
	// A page that no view requested for cache_frames() frames is dropped. Provisional values (until PQ):
	// a quarter, half, one and two seconds at 60 frames per second.
	static constexpr uint32_t MAX_CACHE_FRAMES = 120;
	static constexpr uint32_t cache_frames(PoolQuality p_quality) {
		return p_quality == POOL_QUALITY_LOW ? 15u : (p_quality == POOL_QUALITY_MEDIUM ? 30u : (p_quality == POOL_QUALITY_HIGH ? 60u : 120u));
	}
	// The allocation pass sorts reusable pages into buckets: 0 for free pages, then one per age of a
	// cached page, oldest first (bucket cache_frames - age).
	static constexpr uint32_t BUCKET_COUNT = 128;
	static constexpr uint32_t BUCKET_NONE = 0xFFFFFFFFu;
	// The request list holds every entry first requested in a view: four per pool page, at least 65,536.
	static constexpr uint32_t REQUEST_LIST_MIN = 65536;
	static constexpr uint32_t request_capacity(uint32_t p_pool_pages) {
		return p_pool_pages * 4u > REQUEST_LIST_MIN ? p_pool_pages * 4u : REQUEST_LIST_MIN;
	}
	// Godot's directional light limit, and the transparent boxes one view marks (more merge into the last).
	static constexpr uint32_t MAX_DIRECTIONAL_LIGHTS = 8;
	static constexpr uint32_t MAX_TRANSPARENT_BOXES = 1024;
	// log2 of a clipmap level 0 texel in meters: CLIPMAP_LEVEL0_EXTENT / VIRTUAL_SIZE = 2^-10.
	static constexpr int32_t CLIPMAP_TEXEL0_EXPONENT = -10;
	// Spot, omni and area faces: the near distance along the face axis, a fraction of the range.
	static constexpr float FACE_NEAR_FRACTION = 0.001f;
	static constexpr float FACE_NEAR_MIN = 0.001f;
	static constexpr float FACE_NEAR_MAX = 0.05f;

	// Per-map data, one record per page-table map (VSMMapData in vsm_mark_inc.glsl, std430): how a
	// world position lands in the map. Rows are (x, y, z, constant) coefficients of the world position.
	// - Directional clipmap level: row 0 and 1 give the absolute mip 0 virtual texel of the level
	//   (the light plane's X and Y in meters times VIRTUAL_SIZE / the level's extent, a power of two),
	//   row 2 the depth along the light, row 3 is (x, y, 0, 1): the camera in the level's window, in the
	//   level's texels from the window's corner. origin is the level's window origin.
	// - Spot, omni and area face: rows 0 to 3 are a perspective clip transform; the map's uv is
	//   (x / w, y / w) * 0.5 + 0.5, with no Y flip, and a point is in the face when w > near_w and
	//   |x| <= w and |y| <= w. texel_scale * w is the face's mip 0 texel in meters at the point.
	struct MapData {
		float rows[4][4] = {};
		int32_t origin[2] = {};
		uint32_t kind = MAP_KIND_MAX; // MAP_KIND_MAX: no map.
		float texel_scale = 0.0f; // Clipmap: the level's mip 0 texel in meters; face: per meter of w.
		float near_w = 0.0f;
		float max_distance = 0.0f; // Clipmap: no view pixel deeper than this requests the light.
		uint32_t index = 0; // The clipmap level or the face.
		// GodotNext: vsm_settings_debug (#221). Mips the map's light adds to the view's resolution LOD bias:
		// the moving bias minus the static one while the light moves, stepping back to 0 once it stops
		// (moving_lod_bias()). Directional lights read level 0's.
		int32_t lod_bias = 0;
		bool operator==(const MapData &p_other) const;
		bool operator!=(const MapData &p_other) const { return !(*this == p_other); }
	};
	// p_center is the camera in the light's plane, in meters, as directional_update() centered the windows with
	// (get_clipmap_center()). Without it, the camera is taken to be in the middle of the window's center page.
	static MapData map_data_clipmap(const Basis &p_light_basis, uint32_t p_level, const Vector2i &p_origin, float p_max_distance, const Vector2 *p_center = nullptr);
	// The face's camera: spot face 0 looks along the light's -Z; omni faces 0-5 along the light's +X,
	// -X, +Y, -Y, +Z, -Z; area faces 0-4 along +X, -X, +Y, -Y and -Z (the front hemisphere).
	static Transform3D face_camera(MapKind p_kind, uint32_t p_face, const Transform3D &p_light_transform);
	static float face_fov_degrees(MapKind p_kind, float p_spot_angle);
	static MapData map_data_face(MapKind p_kind, uint32_t p_face, const Transform3D &p_light_transform, float p_range, float p_spot_angle);

	// CPU models of the vsm_mark_inc.glsl functions, written in the same operation order.
	// ((r0 * x + r1 * y) + r2 * z) + r3.
	static float row_dot(const float p_row[4], const Vector3 &p_point);
	// floor(log2(p_value)) from the float's exponent bits; -127 for zero and subnormals.
	static int32_t float_exponent(float p_value);
	// The coarsest face mip whose texel, p_texel0 * 2^mip, is not larger than p_footprint (mip 0 when
	// even mip 0's texel is larger).
	static uint32_t face_mip(float p_texel0, float p_footprint);
	static uint32_t biased_mip(int32_t p_mip, int32_t p_bias);
	// A face's virtual texel of p_world, and w. False when the point is not in the face.
	static bool face_texel(const MapData &p_map, const Vector3 &p_world, float &r_w, uint32_t &r_texel_x, uint32_t &r_texel_y);
	// The absolute mip 0 texel of p_world in a directional light's level 0; level l's is this >> l.
	static Vector2i clipmap_texel0(const MapData &p_level0, const Vector3 &p_world);
	// Whether vsm_lookup_clipmap() reads level p_level_texel at p_mip: inside the level and the mip's window.
	static bool clipmap_in_window(const Vector2i &p_origin, const Vector2i &p_level_texel, uint32_t p_mip);
	// The page slot of a level texel at a mip.
	static Vector2i clipmap_page(const Vector2i &p_level_texel, uint32_t p_mip);
	// level + mip of a clipmap request: a level l mip m texel is 2^(l + m + CLIPMAP_TEXEL0_EXPONENT) m.
	static int32_t clipmap_level_mip(float p_footprint, int32_t p_bias);
	// The level texel of a level 0 texel: floor division by 2^p_level.
	static Vector2i clipmap_level_texel(const Vector2i &p_texel0, uint32_t p_level);

	// The allocation state buffer (uints): per-view counters [0, STATE_VIEW_END), totals since start
	// [STATE_VIEW_END, STATE_BUCKETS), then the free-list buckets' counts, offsets and cursors.
	enum StateIndex : uint32_t {
		STATE_REQUESTS, // Entries first requested in the view (may exceed the list's capacity).
		STATE_REQUESTS_DROPPED, // Requests the full list could not hold.
		STATE_AVAILABLE, // The free list's length.
		STATE_CURSOR, // Pages handed out.
		STATE_OVERFLOW, // Requested entries left without a page.
		STATE_NEW, // Requested entries that got a page.
		STATE_KEPT, // Requested entries that had a page.
		STATE_EVICTED, // Pages dropped: not requested for cache_frames() frames, or scrolled.
		STATE_ORPHANED, // Pages whose entry was cleared.
		STATE_STOLEN, // New pages taken from a cached entry.
		STATE_DIRTY, // Pages in the dirty list.
		STATE_DIRTY_DIRECTIONAL, // Of those, directional pages (the list's first part).
		STATE_COARSE, // Requested entries with ENTRY_COARSE.
		STATE_CACHED, // Pages kept for an entry not requested in the view.
		STATE_MAX_MAP_REQUESTS, // The largest map's request count.
		STATE_BIASED_MAPS, // Maps with an overflow bias after the view.
		STATE_RESIDENT, // Always-resident requests: the request list's first entries.
		STATE_RESIDENT_OVERFLOW, // Of those, entries left without a page.
		STATE_SINK, // Written only by impossible atomic results (#277).
		// GodotNext: vsm_caching (#212, plan §21.3 contract S5).
		STATE_DIRTY_STATIC, // Dirty pages in this view with ENTRY_DIRTY_STATIC emitted.
		STATE_DIRTY_DYNAMIC, // Dirty pages in this view with ENTRY_DIRTY_DYNAMIC emitted.
		STATE_DEFERRED_STATIC, // DIRTY_STATIC pages deferred by deferred_invalidation_budget.
		STATE_INVALIDATED_STATIC, // Allocated entries newly marked DIRTY_STATIC by vsm_invalidate.
		STATE_INVALIDATED_DYNAMIC, // Allocated entries newly marked DIRTY_DYNAMIC by vsm_invalidate.
		// GodotNext: vsm_footprint_culling (#317). Active dirty-map counts written by MODE_MAPS.
		STATE_DIRTY_MAPS_DIRECTIONAL, // Directional maps with DIRTY_COUNT > 0.
		STATE_DIRTY_MAPS_LOCAL, // Local maps with DIRTY_COUNT > 0.
		// GodotNext: vsm_scroll_budget. Kept requested entries forced dirty (scrolled or uncached).
		STATE_FORCED,
		STATE_DEFER_WAITING, // Kept DIRTY_STATIC pages that compete for the deferral budget.
		STATE_DEFER_EXEMPT, // Kept DIRTY_STATIC pages that do not wait for it (defer_exempt()).
		STATE_VIEW_END = 32,
		STATE_TOTAL_OVERFLOW = STATE_VIEW_END, // Requests left without a page since start.
		STATE_OVERFLOW_VIEWS, // Views with overflow since start.
		STATE_TOTAL_DROPPED, // Requests dropped by a full list since start.
		STATE_VIEWS, // Views marked since start.
		STATE_BIAS_FRAME, // The frame (plus one) of the last view that updated the overflow bias.
		STATE_TOTAL_RESIDENT_OVERFLOW, // Always-resident requests left without a page since start.
		// GodotNext: vsm_caching (#212).
		STATE_TOTAL_DIRTY_STATIC,
		STATE_TOTAL_DIRTY_DYNAMIC,
		STATE_TOTAL_DEFERRED_STATIC,
		STATE_TOTAL_INVALIDATED_STATIC,
		STATE_TOTAL_INVALIDATED_DYNAMIC,
		STATE_TOTAL_RESTORED, // Pages whose old depth came back after a cull overflow, since start.
		STATE_BUCKETS = 64,
		STATE_BUCKET_OFFSETS = STATE_BUCKETS + BUCKET_COUNT,
		STATE_BUCKET_CURSORS = STATE_BUCKET_OFFSETS + BUCKET_COUNT,
		// GodotNext: vsm_caching (#212). Deferred static invalidation coverage buckets.
		DEFER_BUCKET_COUNT = 64,
		STATE_DEFER_BUCKETS = STATE_BUCKET_CURSORS + BUCKET_COUNT,
		STATE_DEFER_ALLOW = STATE_DEFER_BUCKETS + DEFER_BUCKET_COUNT,
		STATE_DEFER_USED = STATE_DEFER_ALLOW + DEFER_BUCKET_COUNT,
		STATE_SIZE = STATE_DEFER_USED + DEFER_BUCKET_COUNT,
	};
	// GodotNext: vsm_caching (#212). Sentinel in PageRecord::bucket marking a deferred static page,
	// and PageRecord::pad bits tracking whether a page has dynamic layer-1 content.
	static constexpr uint32_t DEFER_SKIPPED = 0xFFFFFFFEu;
	// PageRecord::bucket of a page allocated in this view, until MODE_EMIT: the page has no old depth to save.
	static constexpr uint32_t PAGE_NEW = 0xFFFFFFFDu;
	// Dirty records whose old depth MODE_CLEAR keeps until the view's raster is done (32 KiB each).
	static constexpr uint32_t SAVED_PAGES = 512;
	static constexpr uint32_t PAGE_FLAG_HAS_DYNAMIC_PREV = 1u << 0;
	static constexpr uint32_t PAGE_FLAG_HAS_DYNAMIC_CURR = 1u << 1;
	// Six bits above the layer flags count consecutive deferrals of a requested static page.
	static constexpr uint32_t PAGE_DEFER_SHIFT = 2;
	static constexpr uint32_t PAGE_DEFER_MASK = (DEFER_BUCKET_COUNT - 1u) << PAGE_DEFER_SHIFT;
	// The geometry error the static layer was drawn with, log2 of its shadow texels (page_error_level()). A requested
	// page drawn with a larger error than the view's is drawn again (nextgeo_vsm_coupled_max_texel_error() raises the
	// error while the main view's cluster lists overflow).
	static constexpr uint32_t PAGE_ERROR_SHIFT = 8;
	static constexpr uint32_t PAGE_ERROR_MASK = 3u << PAGE_ERROR_SHIFT;
	// Only for that error, while one view allocates: the depth is still valid, so a page the deferral budget holds back
	// loses ENTRY_DIRTY_STATIC again, and is not evicted for it.
	static constexpr uint32_t PAGE_FLAG_ERROR_REFRESH = 1u << 10;
	// A view refreshes every PAGE_REFRESH_FRAMES-th page, so the error's return does not redraw them all in one frame.
	static constexpr uint32_t PAGE_REFRESH_FRAMES = 8;
	static bool page_refresh_due(uint32_t p_page, uint32_t p_frame) { return (p_page + p_frame) % PAGE_REFRESH_FRAMES == 0u; }
	// Old depth that no longer fits the view is shown for one draw only: MODE_RESTORE notes the unfinished layers (the
	// static one only when the light's projection changed under it), and their next draw does not bring it back.
	static constexpr uint32_t PAGE_FLAG_LIGHT_CHANGED = 1u << 11; // Since the static layer was drawn.
	static constexpr uint32_t PAGE_FLAG_RESTORED_STATIC = 1u << 12;
	static constexpr uint32_t PAGE_FLAG_RESTORED_DYNAMIC = 1u << 13;
	// Five bits count the views in a row that left the dynamic layer unfinished, past the first one. Such a page may lack
	// moving casters, so after PAGE_MISSED_VIEWS a lookup takes a coarser level until the page is drawn. In the model, the
	// slice reaches the last of SAVED_PAGES in view 26 when the first 12 views overflow: a burst must not get that far.
	static constexpr uint32_t PAGE_MISSED_VIEWS = 32;
	static constexpr uint32_t PAGE_MISSED_SHIFT = 14;
	static constexpr uint32_t PAGE_MISSED_MASK = (PAGE_MISSED_VIEWS - 1u) << PAGE_MISSED_SHIFT;
	// The low bits of a dirty record's flags, below the ENTRY_* flags.
	static constexpr uint32_t RECORD_COST_MASK = (1u << 22) - 1u; // The clusters of the static layer's last draw.
	static constexpr uint32_t RECORD_DYNAMIC_SHOWN = 1u << 22; // The dynamic layer's old depth was already shown once.
	static constexpr uint32_t RECORD_LIGHT_CHANGED = 1u << 23;
	static uint32_t page_error_level(float p_max_texel_error) { return p_max_texel_error >= 4.0f ? 2u : (p_max_texel_error >= 2.0f ? 1u : 0u); }
	// The per-map state buffer: MAP_STATE_REGIONS regions of the page table's map count (uints).
	enum MapStateRegion : uint32_t {
		MAP_STATE_REQUESTS, // Entries first requested in the view, per map.
		MAP_STATE_DIRTY_COUNT, // Dirty pages per map.
		MAP_STATE_DIRTY_OFFSET, // The map's first record in the dirty list.
		MAP_STATE_DIRTY_CURSOR, // Records written so far.
		MAP_STATE_BIAS, // The overflow bias state (overflow_bias_update()); kept across views.
		MAP_STATE_CULL_MASK, // GodotNext: vsm_caching (#212). Shadow caster mask per map; kept across views.
		MAP_STATE_DIRTY_MAPS, // GodotNext: vsm_footprint_culling (#317). Compact list of maps with DIRTY_COUNT > 0 (directional first, then local).
		MAP_STATE_REGIONS,
	};
	// The indirect dispatch arguments (uints): one workgroup per page for the directional dirty pages,
	// the local dirty pages and all dirty pages, each as rows of R groups (#330): (min(count, R),
	// ceil(count / R) and at least 1, 1), with R from RendererRD::DispatchRows (renderer_rd/dispatch_rows_rd.h).
	// Then (ceil(requests / 64), 1, 1), written by MODE_SCAN for request-list allocation passes (#320).
	static constexpr uint32_t INDIRECT_DIRECTIONAL = 0;
	static constexpr uint32_t INDIRECT_LOCAL = 3;
	static constexpr uint32_t INDIRECT_ALL = 6;
	static constexpr uint32_t INDIRECT_REQUESTS = 9;
	static constexpr uint32_t INDIRECT_WORDS = 12;
	static constexpr uint32_t request_dispatch_groups(uint32_t p_requests, uint32_t p_request_capacity) {
		const uint32_t clamped = p_requests < p_request_capacity ? p_requests : p_request_capacity;
		return (clamped + 63u) / 64u;
	}

	// Request keys of the CPU models: the entry index, plus bit 32 for a coarse request.
	static constexpr uint64_t REQUEST_COARSE = uint64_t(1) << 32;
	// A local light as the mark pass reads it from LightData (view space).
	struct MarkLight {
		MapKind kind = MAP_KIND_SPOT;
		Vector3 position; // View space.
		Vector3 direction; // View space, where the light shines.
		float inv_radius = 0.0f; // Omni and spot: 1 / range. Area: 1 / (range + half the diagonal).
		float cos_angle = 0.0f; // Spot only.
		float fog_energy = 0.0f;
		uint32_t map_base = MAP_NONE;
		uint32_t flags = 0;
	};
	// Whether the light reaches a point p_rel (the point minus the light's position, view space).
	static bool light_reaches(const MarkLight &p_light, const Vector3 &p_rel);
	// Whether the light reaches the fog cells around a froxel grid vertex p_rel (the vertex minus the
	// light's position, view space) whose cells' diagonal is p_cell_size: within its range plus one
	// diagonal, with no cone or hemisphere test (a point of the cells may lie inside the cone while
	// the vertex does not). r_all_faces is set when the light is within one diagonal of the vertex:
	// the cells around it may then meet every face.
	static bool light_reaches_cell(const MarkLight &p_light, const Vector3 &p_rel, float p_cell_size, bool &r_all_faces);
	// The sampling check (GV-2's sampled-but-unmapped pages): each fine request of mark_local_point()
	// and mark_directional_point() is looked up in a page table after allocation, as the projection
	// (#222) will look it up: a face from the request's mip down to its root page (lookup()); a
	// clipmap from the request's level and mip (clipmap_sample()).
	struct SampleCheck {
		const uint32_t *table = nullptr; // The page table after allocation.
		const uint32_t *requested = nullptr; // Optional: the table after marking. Requests it does not flag are not sampled.
		uint32_t sampled = 0;
		uint32_t fallback = 0; // Served by a coarser page: the request's own entry had none.
		uint32_t unmapped = 0; // Served by no page.
		uint32_t unconfirmed = 0; // Not sampled: the GPU did not make the request (float rounding).
	};
	// The sample of a clipmap request at p_level and p_mip: the level's lookup from p_mip while the
	// level's window holds the point (lookup_clipmap()), then each next level from the mip with the
	// same texel size, p_mip minus the levels moved (at least 0).
	static LookupResult clipmap_sample(const uint32_t *p_table, uint32_t p_table_maps, const MapData *p_maps, uint32_t p_first, uint32_t p_count, const Vector2i &p_texel0, uint32_t p_level, uint32_t p_mip);
	// The coarse sample of a directional clipmap (#215): mips CLIPMAP_RESIDENT_MIP and coarser in the
	// finest level whose mip-CLIPMAP_RESIDENT_MIP window holds the point, or, in the last level's far
	// strip outside that window, the coarsest mip (< CLIPMAP_RESIDENT_MIP) whose window holds it.
	static LookupResult clipmap_coarse_sample(const uint32_t *p_table, uint32_t p_table_maps, const MapData *p_maps, uint32_t p_first, uint32_t p_count, const Vector2i &p_texel0);
	// As clipmap_coarse_sample(), also reporting the clipmap level found and whether any level's mip 0
	// window holds p_texel0 (so callers only count missing coarse pages inside the clipmap's domain).
	static LookupResult clipmap_coarse_sample_level(const uint32_t *p_table, uint32_t p_table_maps, const MapData *p_maps, uint32_t p_first, uint32_t p_count, const Vector2i &p_texel0, uint32_t &r_level, bool &r_in_domain);
	// The fine requests of a pixel (or the coarse ones of a fog point) in one local light's maps.
	// p_map_bias holds each map's overflow bias state (bits 0-7 the bias), or is null. r_sample, when
	// set, looks up every fine or coarse request.
	static void mark_local_point(const MapData *p_maps, uint32_t p_table_maps, const uint32_t *p_map_bias, const MarkLight &p_light, const Vector3 &p_world, float p_footprint, int32_t p_lod_bias, bool p_coarse, bool p_all_faces, LocalVector<uint64_t> &r_requests, SampleCheck *r_sample = nullptr);
	// The same for a directional light whose levels start at p_map_base. A request in the last level
	// outside its resident mips' window also requests its page at the coarsest mip whose window holds
	// the point, as a coarse request. In a level's band (clipmap_level_share() between 0 and 1) the point requests
	// its page in the level, then its page in the next one: the projection reads either.
	static void mark_directional_point(const MapData *p_maps, uint32_t p_table_maps, const uint32_t *p_map_bias, uint32_t p_map_base, uint32_t p_light_flags, const Vector3 &p_world, float p_footprint, int32_t p_lod_bias, bool p_coarse, LocalVector<uint64_t> &r_requests, SampleCheck *r_sample = nullptr);
	// The always-resident requests of a light (coarse keys): the root page of each face of a spot, omni
	// or area light, or every page of mips CLIPMAP_RESIDENT_MIP and coarser of each clipmap level.
	static void mark_resident(const MapData *p_maps, uint32_t p_table_maps, uint32_t p_map_base, uint32_t p_light_flags, LocalVector<uint64_t> &r_requests);
	// The coarse requests of a world-space box: every coarse page its corners' bounding rect touches,
	// in every level or face the box reaches (a face whose near plane cuts the box: all coarse pages;
	// the last clipmap level's far strip: the coarsest in-window mip < CLIPMAP_RESIDENT_MIP).
	static void mark_local_box(const MapData *p_maps, uint32_t p_table_maps, const MarkLight &p_light, const Vector3 &p_light_world, const AABB &p_box, LocalVector<uint64_t> &r_requests, SampleCheck *r_sample = nullptr);
	static void mark_directional_box(const MapData *p_maps, uint32_t p_table_maps, uint32_t p_map_base, uint32_t p_light_flags, const AABB &p_box, LocalVector<uint64_t> &r_requests, SampleCheck *r_sample = nullptr);

	// The physical page records of the pool header (vsm_allocate_pages.glsl): the owning entry plus
	// one (0: free), the frame it was last requested in, and its bucket in this view's free list.
	struct PageRecord {
		uint32_t owner = 0;
		uint32_t last_used = 0;
		uint32_t bucket = BUCKET_NONE;
		uint32_t pad = 0;
	};
	struct AllocationCounts {
		uint32_t kept = 0; // Requested entries that had a page.
		uint32_t new_pages = 0; // Requested entries that got a page.
		uint32_t stolen = 0; // Of those, pages taken from a cached entry.
		uint32_t overflow = 0; // Requested entries left without a page.
		uint32_t evicted = 0; // Pages dropped: not requested for cache_frames() frames, or scrolled.
		uint32_t orphaned = 0; // Pages whose entry was cleared (a freed light, a new pool).
		uint32_t cached = 0; // Pages kept for an entry not requested in this view.
		uint32_t available = 0; // The free list's length.
		uint32_t dirty = 0; // Requested entries whose page must be rendered.
		uint32_t coarse = 0; // Requested entries with ENTRY_COARSE.
		uint32_t resident_overflow = 0; // Always-resident requests left without a page.
		// GodotNext: vsm_caching (#212).
		uint32_t dirty_static = 0; // Requested entries whose static layer 0 must be rendered.
		uint32_t dirty_dynamic = 0; // Requested entries whose dynamic layer 1 must be rendered.
		uint32_t deferred_static = 0; // Kept DIRTY_STATIC entries deferred by deferred_invalidation_budget.
		// GodotNext: vsm_scroll_budget. Kept requested entries forced dirty (scrolled or uncached).
		uint32_t forced = 0;
	};
	// Whether an entry's page must be rendered after allocation.
	static constexpr uint32_t ENTRY_DIRTY_MASK = ENTRY_DIRTY_STATIC | ENTRY_DIRTY_DYNAMIC;
	// The update step of the allocation pass for one physical page (MODE_UPDATE), given the page table
	// after marking: whether the page is kept for a requested entry, stays cached for an unrequested
	// one, is dropped (not requested for p_cache_frames frames, or scrolled), was orphaned (its entry
	// was cleared) or was free. r_bucket is its free-list bucket: 0 for a page that is free after the
	// step, cache_frames - age for a cached page (the oldest come first), BUCKET_NONE otherwise.
	enum PageUpdate {
		PAGE_UPDATE_FREE,
		PAGE_UPDATE_KEPT,
		PAGE_UPDATE_CACHED,
		PAGE_UPDATE_EVICTED,
		PAGE_UPDATE_ORPHANED,
	};
	static PageUpdate page_update(const PageRecord &p_page, uint32_t p_page_index, uint32_t p_grid_width, const uint32_t *p_table, uint64_t p_table_entries, uint32_t p_frame, uint32_t p_cache_frames, uint32_t &r_bucket);
	// The CPU model of the allocation passes (update, free list, assign in three phases: the
	// always-resident requests, which are the list's first p_resident_count, then the other coarse
	// requests, then the rest), in place on a page table and the page records. Pages go out in
	// free-list order (bucket, then page index); the GPU hands them out in atomic order, so only the
	// counts and the outcomes that do not depend on that order compare.
	static AllocationCounts allocate_model(uint32_t *r_table, uint64_t p_table_entries, PageRecord *r_pages, uint32_t p_pool_pages, uint32_t p_grid_width, const uint32_t *p_requests, uint32_t p_request_count, uint32_t p_frame, uint32_t p_cache_frames, uint32_t p_resident_count = 0, uint32_t p_deferred_budget = 0, const uint32_t *p_page_coverage = nullptr, uint32_t p_error_level = 0);
	// GodotNext: vsm_caching (#212, plan §21.3 contract S5).
	static const char *const SETTING_DEFERRED_INVALIDATION_BUDGET;
	static constexpr uint32_t CACHE_MOTION_COOLDOWN_FRAMES = 8;
	static constexpr uint64_t CACHE_NEVER_MOVED = UINT64_MAX;
	// Why an instance routes to dynamic layer 1 under AUTO (or ALWAYS). Bits 0-7 match #218's mask.
	enum CacheDynamicReason : uint32_t {
		CACHE_DYNAMIC_MOVED = 1u << 0,
		CACHE_DYNAMIC_MESH_INSTANCE = 1u << 1,
		CACHE_DYNAMIC_SKELETON = 1u << 2,
		CACHE_DYNAMIC_PARTICLES = 1u << 3,
		CACHE_DYNAMIC_MULTIMESH = 1u << 4,
		CACHE_DYNAMIC_VERTEX = 1u << 5,
		CACHE_DYNAMIC_ANIMATED = 1u << 6,
		CACHE_DYNAMIC_MAIN_CAMERA = 1u << 7,
		CACHE_DYNAMIC_VERTEX_TIME = 1u << 8,
		CACHE_DYNAMIC_DEPTH = 1u << 9,
		CACHE_DYNAMIC_MODE_ALWAYS = 1u << 10,
		CACHE_DYNAMIC_FOLIAGE_WIND = 1u << 11,
	};
	struct CacheClassificationInput {
		RSE::ShadowCacheInvalidation mode = RSE::SHADOW_CACHE_INVALIDATION_AUTO;
		uint64_t frame = 0;
		uint64_t last_moved_frame = CACHE_NEVER_MOVED;
		bool has_skeleton = false;
		bool has_mesh_instance = false;
		bool is_particles = false;
		bool is_dynamic_multimesh = false;
		bool has_foliage_wind = false;
		uint32_t shader_dynamic_flags = 0;
	};
	static uint32_t classify_shadow_cache_dynamic(const CacheClassificationInput &p_input);
	// Monotonic mapping from screen pixel count to [0, DEFER_BUCKET_COUNT) (highest coverage first).
	static uint32_t coverage_bucket(uint32_t p_pixels);
	// The deferral budget in units of 1 / DEFER_COST_UNITS of the NextGeo shadow cluster list: three quarters of it.
	static constexpr uint32_t DEFER_COST_UNITS = 4096;
	static constexpr uint32_t DEFER_COST_BUDGET = 3072;
	static constexpr uint32_t DEFER_NEW_PAGE_CLUSTERS = 16384; // Unmeasured: about 1.5 modeled fine pages.
	// A page's share of the budget. The even split enforces the learned page budget, the clusters of the page's last draw
	// the list's room. p_cluster_capacity 0: every page weighs 1 and the budget counts pages.
	static constexpr uint32_t defer_weight(uint32_t p_clusters, uint32_t p_page_budget, uint32_t p_cluster_capacity) {
		if (p_cluster_capacity == 0u) {
			return 1u;
		}
		const uint32_t unit = MAX(p_cluster_capacity / DEFER_COST_UNITS, 1u);
		const uint32_t pages = MAX(p_page_budget, 1u);
		return CLAMP((p_clusters + unit - 1u) / unit, (DEFER_COST_BUDGET + pages - 1u) / pages, DEFER_COST_BUDGET);
	}
	// What new and forced pages, which always render, leave of the budget for the waiting static pages. Their cost is not
	// known yet: they are priced like an average waiting page, at most like DEFER_NEW_PAGE_CLUSTERS. A quarter always
	// stays, or a moving camera would keep every changed static shadow at its old depth.
	static constexpr uint32_t defer_remaining(uint32_t p_waiting_weight, uint32_t p_waiting_pages, uint32_t p_mandatory_pages, uint32_t p_page_budget, uint32_t p_cluster_capacity) {
		if (p_cluster_capacity == 0u) {
			return p_page_budget - MIN(p_page_budget, p_mandatory_pages);
		}
		const uint32_t waiting = MAX(p_waiting_pages, 1u);
		const uint32_t price = MIN((p_waiting_weight + waiting - 1u) / waiting, defer_weight(DEFER_NEW_PAGE_CLUSTERS, p_page_budget, p_cluster_capacity));
		return DEFER_COST_BUDGET - MIN(p_mandatory_pages * price, DEFER_COST_BUDGET / 4u * 3u);
	}
	// std430 layout of VSMInvalidationBox in vsm_invalidate.glsl (48 bytes).
	struct InvalidationBox {
		float min_pos[3] = {};
		uint32_t layer_mask = 0xFFFFFFFFu;
		float max_pos[3] = {};
		uint32_t dirty_flags = 0u;
		// Directional pages whose texels are this size (meters) or larger keep their depth: the change is finer than
		// they can show (geometry detail that streamed in).
		float texel_limit = 3.4e38f;
		uint32_t pad[3] = {};
	};
	static_assert(sizeof(InvalidationBox) == 48, "InvalidationBox matches VSMInvalidationBox in vsm_invalidate.glsl.");
	// One map invalidation for vsm_invalidate.glsl MODE_MAPS (a uvec4).
	struct PendingMapInvalidation {
		uint32_t map = 0;
		uint32_t dirty_flags = 0;
		uint32_t dynamic_if_used = 0;
		uint32_t pad = 0;
	};
	static_assert(sizeof(PendingMapInvalidation) == 16, "PendingMapInvalidation matches uvec4 in vsm_invalidate.glsl.");
	// Drops the pending invalidations of maps [p_first_map, p_first_map + p_map_count), which were freed.
	static void prune_map_invalidations(LocalVector<PendingMapInvalidation> &r_pending, uint32_t p_first_map, uint32_t p_map_count);
	// A scenario's swept-bounds invalidation events (RendererSceneRender::RenderVSMInvalidation: world_aabb,
	// layer_mask, dirty_flags, texel_limit) are kept until a page-marking view applies them, so the list is capped: past
	// MAX_PENDING_INVALIDATIONS events a new one merges into the last of its kind, the same dirty flags with or without
	// a texel limit (a larger box only invalidates more pages, but a dynamic box must not take a static one's limit).
	static constexpr uint32_t MAX_PENDING_INVALIDATIONS = 16384;
	template <typename T>
	static void append_invalidation(LocalVector<T> &r_list, const T &p_event) {
		constexpr float NO_LIMIT = 3.4e38f;
		for (uint32_t i = MAX_PENDING_INVALIDATIONS - 1; i < r_list.size(); i++) {
			T &last = r_list[i];
			if (last.dirty_flags == p_event.dirty_flags && (last.texel_limit < NO_LIMIT) == (p_event.texel_limit < NO_LIMIT)) {
				last.world_aabb.merge_with(p_event.world_aabb);
				last.layer_mask |= p_event.layer_mask;
				last.texel_limit = MAX(last.texel_limit, p_event.texel_limit);
				return;
			}
		}
		r_list.push_back(p_event);
	}
	// Publishes the events written since the last publish. They replace the published list when a view applied
	// it (p_published_applied), and are appended to it otherwise, so a frame in which no view marks pages drops
	// none. r_writing is cleared.
	template <typename T>
	static void publish_invalidations(LocalVector<T> &r_published, LocalVector<T> &r_writing, bool p_published_applied) {
		if (p_published_applied || r_published.is_empty()) {
			r_published = r_writing;
		} else {
			for (const T &event : r_writing) {
				append_invalidation(r_published, event);
			}
		}
		r_writing.clear();
	}
	// The invalidation epoch the last page-marking view applied (0 = none). RendererSceneCull reads it after each
	// render of a scenario: a scenario's published events are kept until a view has applied them.
	static inline uint64_t last_applied_invalidation_epoch = 0;
	struct InvalidationCounts {
		uint32_t static_pages = 0;
		uint32_t dynamic_pages = 0;
	};
	// CPU models of vsm_invalidate.glsl MODE_BOXES and MODE_MAPS.
	static InvalidationCounts invalidate_box_model(uint32_t *r_table, uint32_t p_table_maps, const MapData *p_maps, const uint32_t *p_map_cull_masks, PageRecord *r_pages, uint32_t p_pool_pages, uint32_t p_grid_width, const InvalidationBox &p_box);
	static InvalidationCounts invalidate_map_model(uint32_t *r_table, uint32_t p_table_maps, uint32_t p_map, uint32_t p_dirty_flags, PageRecord *r_pages = nullptr, uint32_t p_pool_pages = 0, uint32_t p_grid_width = 0, bool p_dynamic_if_used = false);
	// Light properties whose change invalidates all maps of the light.
	struct LightProperties {
		Transform3D transform;
		float range = 0.0f;
		float spot_angle = 0.0f;
		Vector2 area_size;
		uint32_t caster_mask = 0xFFFFFFFFu;
		bool reverse_cull = false;
		bool operator==(const LightProperties &p_other) const;
		bool operator!=(const LightProperties &p_other) const { return !(*this == p_other); }
	};
	bool note_light_properties(RID p_light_instance, const LightProperties &p_props, bool p_check_transform);
	static uint32_t read_deferred_invalidation_budget();
	// The page-table entry after the emit pass: request flags cleared, dirty flags handed to the list.
	static constexpr uint32_t entry_after_emit(uint32_t p_entry) {
		return p_entry & ~(ENTRY_REQUESTED | ENTRY_COARSE | ENTRY_DIRTY_STATIC | ENTRY_DIRTY_DYNAMIC | ENTRY_SCROLLED | ((p_entry & ENTRY_ALLOCATED) ? ENTRY_OVERFLOW : 0u));
	}
	// Whether a kept page draws its dirty static layer now instead of waiting for the deferral budget (vsm_defer_exempt()).
	// Its dynamic layer was unfinished and both are dirty: a caster may have changed its layer, and until both are drawn
	// its shadow is in neither of them, or in both. A mere error refresh (PAGE_FLAG_ERROR_REFRESH) can wait.
	static constexpr bool defer_exempt(uint32_t p_entry, uint32_t p_page_flags) {
		return (p_entry & ENTRY_DIRTY_MASK) == ENTRY_DIRTY_MASK && (p_page_flags & (PAGE_FLAG_RESTORED_DYNAMIC | PAGE_FLAG_ERROR_REFRESH)) == PAGE_FLAG_RESTORED_DYNAMIC;
	}
	// Whether MODE_CLEAR saved the old depth of a dirty record (vsm_dirty_record_saved()):
	// scrolled, uncached and new pages have none that is valid, and outdated depth is shown for a limited time only.
	static constexpr bool dirty_record_saved(uint32_t p_record, uint32_t p_flags) {
		return p_record < SAVED_PAGES && (p_flags & (uint32_t(ENTRY_SCROLLED) | uint32_t(ENTRY_UNCACHED))) == 0u;
	}
	// Whether all of that depth comes back when the page stays unfinished (vsm_dirty_record_whole()). Otherwise the page
	// goes first in the retry rounds and holds the next slice back. With RECORD_DYNAMIC_SHOWN its static layer comes
	// back, and the dynamic one keeps what the view drew: old depth would leave shadows behind the moving casters.
	static constexpr bool dirty_record_whole(uint32_t p_record, uint32_t p_flags) {
		return dirty_record_saved(p_record, p_flags) && (p_flags & RECORD_DYNAMIC_SHOWN) == 0u;
	}
	// A dirty record's flags (MODE_EMIT). A new page, one whose static depth of an old light was already shown once, or one
	// without its moving casters for PAGE_MISSED_VIEWS is marked scrolled: it saves no copy and falls back to a coarser
	// level if it fails.
	static constexpr uint32_t dirty_record_flags(uint32_t p_emit_flags, uint32_t p_page_flags, uint32_t p_cost, bool p_new_page) {
		const bool draws_static = (p_emit_flags & uint32_t(ENTRY_DIRTY_STATIC)) != 0u;
		const bool draws_dynamic = (p_emit_flags & uint32_t(ENTRY_DIRTY_DYNAMIC)) != 0u;
		constexpr uint32_t missed_too_long = PAGE_FLAG_RESTORED_DYNAMIC | PAGE_MISSED_MASK;
		const bool outdated = (draws_static && (p_page_flags & PAGE_FLAG_RESTORED_STATIC) != 0u) || (draws_dynamic && (p_page_flags & missed_too_long) == missed_too_long);
		return p_emit_flags | (p_new_page || outdated ? uint32_t(ENTRY_SCROLLED) : 0u) |
				(draws_dynamic && (p_page_flags & PAGE_FLAG_RESTORED_DYNAMIC) != 0u ? RECORD_DYNAMIC_SHOWN : 0u) |
				(draws_static ? MIN(p_cost, RECORD_COST_MASK) | ((p_page_flags & PAGE_FLAG_LIGHT_CHANGED) != 0u ? RECORD_LIGHT_CHANGED : 0u) : 0u);
	}
	// The page's flags after MODE_EMIT handed its layers to the raster, and after MODE_RESTORE found them unfinished.
	static constexpr uint32_t page_flags_emitted(uint32_t p_page_flags, uint32_t p_emit_flags) {
		uint32_t flags = p_page_flags;
		if ((p_emit_flags & uint32_t(ENTRY_DIRTY_DYNAMIC)) != 0u) {
			const uint32_t missed = (flags & PAGE_FLAG_RESTORED_DYNAMIC) != 0u ? MIN((flags & PAGE_MISSED_MASK) + (1u << PAGE_MISSED_SHIFT), PAGE_MISSED_MASK) : 0u;
			flags = (flags & ~(PAGE_FLAG_RESTORED_DYNAMIC | PAGE_MISSED_MASK)) | missed;
		}
		return flags & ~((p_emit_flags & uint32_t(ENTRY_DIRTY_STATIC)) != 0u ? PAGE_FLAG_LIGHT_CHANGED | PAGE_FLAG_RESTORED_STATIC : 0u);
	}
	static constexpr uint32_t page_flags_restored(uint32_t p_page_flags, uint32_t p_record_flags) {
		return p_page_flags | ((p_record_flags & RECORD_LIGHT_CHANGED) != 0u ? PAGE_FLAG_RESTORED_STATIC : 0u) | ((p_record_flags & uint32_t(ENTRY_DIRTY_DYNAMIC)) != 0u ? PAGE_FLAG_RESTORED_DYNAMIC : 0u);
	}
	// A failed draw counted only part of the page's clusters, or none when it never reached the cluster cull.
	static constexpr uint32_t restored_cost(uint32_t p_record_flags, uint32_t p_counted) {
		return MAX(p_record_flags & RECORD_COST_MASK, MIN(p_counted, 0x3FFFFFFFu) * 2u);
	}
	// The entry of an unfinished page after MODE_RESTORE: lookups read it again, and it stays dirty.
	static constexpr uint32_t entry_restore(uint32_t p_entry, uint32_t p_record_flags) {
		return (p_entry & ~ENTRY_PARTIAL_FLAGS) | (p_record_flags & uint32_t(ENTRY_DIRTY_MASK));
	}
	// The overflow bias state of a map (OVERFLOW_BIAS_RAISED) after a view with p_overflow requests
	// left without a page; p_max_requests is the largest map's request count; p_new_frame is set for
	// the first marked view of a frame.
	static uint32_t overflow_bias_update(uint32_t p_state, uint32_t p_requests, uint32_t p_max_requests, uint32_t p_overflow, bool p_new_frame);
	static uint32_t overflow_bias(uint32_t p_state) { return p_state & 0xFFu; }
	// The projection's: allocation may have raised the bias since the view marked its pages, and drew the old mips.
	static uint32_t overflow_bias_marked(uint32_t p_state) { return p_state >> OVERFLOW_BIAS_MARKED_SHIFT; }

	struct MapRange {
		uint32_t first = MAP_NONE;
		uint32_t count = 0;
		MapKind kind = MAP_KIND_SPOT;
	};

	/* NON-NANITE PAGE CULLING AND RASTER (#218, plan §21.3 contract S4) */

	// Sub-texel small-caster culling threshold in virtual texels at the target page's mip; 0 disables it.
	static constexpr float DEFAULT_MIN_CASTER_TEXELS = 1.0f;
	static constexpr uint32_t RASTER_PAIR_LIST_MIN = 262144;
	static constexpr uint32_t raster_pair_capacity(uint32_t p_pool_pages) {
		return p_pool_pages * 64u > RASTER_PAIR_LIST_MIN ? p_pool_pages * 64u : RASTER_PAIR_LIST_MIN;
	}

	// Order-preserving reversed-Z uint32 encoding of linear depth for R32_UINT imageAtomicMax:
	// smaller (nearer) depth maps to a strictly larger uint in (0, 0xFFFFFFFF), so nearer casters win
	// over farther ones and over cleared empty texels (0), while 0xFFFFFFFF stays reserved for #277 sinks.
	static uint32_t depth_pack(float p_depth);
	static float depth_unpack(uint32_t p_packed);

	// One record of the dirty-page list emitted by vsm_allocate_pages.glsl (uvec4, std430).
	struct DirtyPageRecord {
		uint32_t map = 0;
		uint32_t packed_page = 0; // mip | (page_x << 8) | (page_y << 16).
		uint32_t phys_entry = 0; // Physical page x and y without flags.
		uint32_t flags = 0; // ENTRY_DIRTY_STATIC, ENTRY_DIRTY_DYNAMIC, etc.
	};

	// CPU model of a MultiMesh or GPUParticles3D sub-instance's world-space AABB in vsm_instance_cull.glsl.
	// Rejects inactive (-INF) particle slots and zero-scale transforms without producing NaN. With
	// p_view_facing (the shadow material writes MODELVIEW_MATRIX: billboards), the box also holds
	// p_corner_reach (view_facing_reach()) times max(1, the instance's longest world axis) around the
	// instance's world origin, wherever the mesh is turned.
	static bool sub_instance_box(const float p_model[12], const float *p_transforms, uint32_t p_sub_index, uint32_t p_current_offset, uint32_t p_stride_vec4, bool p_format_2d, uint32_t p_trail_steps, const AABB &p_local_aabb, float p_extra_margin, AABB &r_world_aabb, bool p_view_facing = false, float p_corner_reach = 0.0f);
	// The largest |x| + |y| + |z| of a corner of p_local_aabb: a basis of unit axes (a billboard's) keeps
	// every point of the box within it of the origin.
	static float view_facing_reach(const AABB &p_local_aabb);
	// CPU model of vsm_map_view() in vsm_raster_inc.glsl: the light's camera for one map (view to world).
	// A face's is face_camera(); a clipmap level's looks along the light from p_camera_position.
	static Transform3D map_view(const MapData &p_map, const Vector3 &p_camera_position);

	// CPU model of vsm_cull_box_dirty_pages() in vsm_instance_cull.glsl: emits the dirty-record indices
	// of a light's maps whose page frustum and static/dynamic dirty layer touch p_box and pass the
	// small-caster threshold p_min_texels. GodotNext: df_shadows (#214): for directional maps when
	// p_df_handoff_start > 0, non-Nanite casters whose closest point to p_camera_position exceeds
	// p_df_handoff_start are dropped (counted in r_df_far_culled).
	static void cull_box_dirty_pages(const MapData *p_maps, uint32_t p_table_maps, const uint32_t *p_map_dirty_counts, const uint32_t *p_map_dirty_offsets, const DirtyPageRecord *p_dirty, uint32_t p_dirty_limit, uint32_t p_map_base, uint32_t p_light_flags, const AABB &p_box, bool p_dynamic, float p_min_texels, LocalVector<uint32_t> &r_dirty_indices, uint32_t &r_small_culled, const Vector3 &p_camera_position = Vector3(), float p_df_handoff_start = 0.0f, uint32_t *r_df_far_culled = nullptr);
	// GodotNext: vsm_footprint_culling (#317). CPU models of vsm_dirty_mask_x_masks(), MODE_MAPS compact
	// dirty-map list, MODE_EMIT dirty-page mask + dirty-index population, and footprint mask-walk box culling.
	static void dirty_mask_x_masks(uint32_t p_side, uint32_t p_sx0, uint32_t p_sx1, uint32_t &r_m0, uint32_t &r_m1);
	static void build_compact_dirty_maps(const MapData *p_maps, uint32_t p_table_maps, const uint32_t *p_map_dirty_counts, uint32_t *r_dirty_offsets, uint32_t *r_dirty_maps, uint32_t &r_dir_pages, uint32_t &r_local_pages, uint32_t &r_dir_maps, uint32_t &r_local_maps);
	static void build_dirty_mask_and_index(const DirtyPageRecord *p_dirty, uint32_t p_dirty_count, uint32_t p_table_maps, uint32_t p_pool_pages, uint32_t p_grid_width, uint32_t *r_page_table, uint32_t *r_dirty_mask, uint32_t *r_dirty_index);
	static void cull_box_dirty_pages_masked(const MapData *p_maps, uint32_t p_table_maps, const uint32_t *p_map_dirty_counts, const uint32_t *p_map_dirty_offsets, const DirtyPageRecord *p_dirty, uint32_t p_dirty_limit, const uint32_t *p_page_table, const uint32_t *p_dirty_mask, const uint32_t *p_dirty_index, uint32_t p_pool_pages, uint32_t p_grid_width, uint32_t p_map_base, uint32_t p_light_flags, const AABB &p_box, bool p_dynamic, float p_min_texels, LocalVector<uint32_t> &r_dirty_indices, uint32_t &r_small_culled, const Vector3 &p_camera_position = Vector3(), float p_df_handoff_start = 0.0f, uint32_t *r_df_far_culled = nullptr, bool p_force_mask_walk = false);

	/* PRODUCT SURFACE (#221, plan §21.3.2 S1, budget V6) */

	// rendering/lights_and_shadows/shadow_method, read once at startup (changing it needs a restart).
	enum ShadowMethod : uint32_t {
		SHADOW_METHOD_ATLAS,
		SHADOW_METHOD_VIRTUAL,
		SHADOW_METHOD_MAX,
	};
	// What EditorNode::get_initial_settings() writes into a new project. Existing projects keep the setting's
	// default, ATLAS. #223 sets this to VIRTUAL once gate GV passes in PQ, and the default stays ATLAS.
	static constexpr ShadowMethod NEW_PROJECT_SHADOW_METHOD = SHADOW_METHOD_ATLAS;
	static constexpr ShadowMethod DEFAULT_SHADOW_METHOD = SHADOW_METHOD_ATLAS;

	// The tier rule: VSM needs Forward+, 32-bit image atomics and indirect-count draws. Below it, lights that
	// would use virtual shadow maps use the shadow atlas, and one line names the reason.
	enum TierReason : uint32_t {
		TIER_REASON_NONE,
		TIER_REASON_UNSUPPORTED_RENDERER, // Mobile, Compatibility, or no Forward+ virtual shadow map storage.
		TIER_REASON_NO_IMAGE_ATOMIC_32, // RenderingDevice::SUPPORTS_IMAGE_ATOMIC_32_BIT.
		TIER_REASON_NO_INDIRECT_COUNT, // RenderingDevice::SUPPORTS_DRAW_INDIRECT_COUNT.
		TIER_REASON_MAX,
	};
	struct TierInputs {
		bool forward_plus = false;
		bool image_atomic_32 = false;
		bool indirect_count = false;
	};
	// Pure: the first failing check wins, in the order above.
	static TierReason evaluate_tier(const TierInputs &p_inputs);
	static const char *get_tier_reason_name(TierReason p_reason);
	// The one line printed when a light would use virtual shadow maps below the tier.
	static String format_fallback_line(TierReason p_reason);

	// What a light's shadow method resolves to: LIGHT_SHADOW_METHOD_VIRTUAL, LIGHT_SHADOW_METHOD_ATLAS,
	// LIGHT_SHADOW_METHOD_RAY_TRACED (#141), or LIGHT_SHADOW_METHOD_DISTANCE_FIELD (#214). PROJECT takes
	// RAY_TRACED when p_project_rt && p_rt_available, otherwise p_project; RAY_TRACED takes RAY_TRACED when
	// p_rt_available and otherwise falls back to p_project; DISTANCE_FIELD takes DISTANCE_FIELD when
	// p_df_available and otherwise falls back to p_project; VIRTUAL without p_vsm_available takes ATLAS. Pure.
	static RSE::LightShadowMethod resolve_light_shadow_method(RSE::LightShadowMethod p_method, ShadowMethod p_project, bool p_vsm_available, bool p_df_available = false, bool p_rt_available = false, bool p_project_rt = false);
	// Whether p_method resolves to VIRTUAL before the VSM tier is applied (resolve_light_shadow_method()
	// with VSM available).
	static bool light_shadow_method_wants_virtual(RSE::LightShadowMethod p_method, ShadowMethod p_project, bool p_df_available = false, bool p_rt_available = false, bool p_project_rt = false);
	static bool is_light_shadow_method_implemented(RSE::LightShadowMethod p_method);
	static const char *get_light_shadow_method_name(RSE::LightShadowMethod p_method);

	/* RAY-TRACED SHADOWS (#141, plan §21.3 contract M9) */

	static const char *const SETTING_RAY_TRACED_SHADOWS;
	enum RTTierReason : uint32_t {
		RT_TIER_REASON_NONE,
		RT_TIER_REASON_UNSUPPORTED_RENDERER, // Mobile, Compatibility, or no Forward+ renderer.
		RT_TIER_REASON_HWRT_UNAVAILABLE, // NextGI HWRT tier is not active.
		RT_TIER_REASON_MAX,
	};
	struct RTTierInputs {
		bool forward_plus = false;
		bool nextgi_hwrt = false;
	};
	static RTTierReason evaluate_rt_tier(const RTTierInputs &p_inputs);
	static const char *get_rt_tier_reason_name(RTTierReason p_reason);
	static String format_rt_fallback_line(RTTierReason p_reason);
	static RTTierReason get_rt_tier_reason();
	static bool is_rt_available() { return get_rt_tier_reason() == RT_TIER_REASON_NONE; }
	static bool read_ray_traced_shadows();
	static bool light_uses_rt(RSE::LightShadowMethod p_method);
	// Whether an RT-shadowed light whose tiles overflowed the tile budget falls back to VSM (else atlas).
	static bool light_uses_vsm_fallback(RSE::LightShadowMethod p_method);
	static bool report_rt_fallback();
	static uint32_t get_rt_fallback_line_count();

	/* DISTANCE-FIELD SHADOWS (#214, plan §21.3 contract S7, GV-10) */

	// Distance-field shadows trace through the PS global SDF (#182) refined with mesh SDFs (#185) within
	// DF_DETAIL_METERS of the receiver, writing a half-res R8 mask array (at most DF_MAX_LIGHTS_PER_VIEW
	// layers). Available only on Forward+ when PS mesh SDFs are enabled and not dropped for HWRT.
	enum DFTierReason : uint32_t {
		DF_TIER_REASON_NONE,
		DF_TIER_REASON_UNSUPPORTED_RENDERER, // Mobile, Compatibility, or no Forward+ renderer.
		DF_TIER_REASON_MESH_SDF_DISABLED, // rendering/global_illumination/mesh_sdf/generate is false.
		DF_TIER_REASON_DROPPED_FOR_HWRT, // NextGI runs HWRT with mesh_sdf/keep_when_hwrt = false.
		DF_TIER_REASON_MAX,
	};
	struct DFTierInputs {
		bool forward_plus = false;
		bool mesh_sdf_enabled = false;
		bool nextgi_hwrt = false;
		bool keep_when_hwrt = true;
	};
	static DFTierReason evaluate_df_tier(const DFTierInputs &p_inputs);
	static const char *get_df_tier_reason_name(DFTierReason p_reason);
	static String format_df_fallback_line(DFTierReason p_reason);
	static void set_df_nextgi_hwrt(bool p_hwrt);
	static DFTierReason get_df_tier_reason();
	static bool is_df_available() { return get_df_tier_reason() == DF_TIER_REASON_NONE; }
	static bool light_uses_df(RSE::LightShadowMethod p_method);
	static bool report_df_fallback();
	static uint32_t get_df_fallback_line_count();

	static constexpr float DF_BLEND_BAND_FRACTION = 0.1f; // 10% blend band across the directional handoff.
	static constexpr float DF_DETAIL_METERS = 2.0f; // Mesh SDF refinement distance from receiver.
	static constexpr float DF_MIN_CONE_TAN = 0.004f; // Minimum cone half-angle tangent for crisp AA at size 0.
	static constexpr uint32_t DF_MAX_STEPS = 64; // Default step budget for global SDF cone trace.
	static const char *const SETTING_DF_MAX_LIGHTS;
	static constexpr uint32_t df_preset_max_lights(PoolQuality p_quality) {
		return p_quality == POOL_QUALITY_LOW ? 2u : (p_quality == POOL_QUALITY_MEDIUM ? 4u : DF_MAX_LIGHTS_PER_VIEW);
	}
	static constexpr uint32_t df_preset_max_steps(PoolQuality p_quality) {
		return p_quality == POOL_QUALITY_LOW ? 32u : (p_quality == POOL_QUALITY_MEDIUM ? 48u : DF_MAX_STEPS);
	}
	static constexpr uint32_t df_effective_max_lights(int64_t p_setting, PoolQuality p_quality) {
		const uint32_t preset = df_preset_max_lights(p_quality);
		return p_setting < 0 ? preset : (p_setting > int64_t(DF_MAX_LIGHTS_PER_VIEW) ? DF_MAX_LIGHTS_PER_VIEW : uint32_t(p_setting));
	}
	static uint32_t df_read_max_lights(PoolQuality p_quality);

	// Directional far-shadow handoff: returns the effective handoff start distance (> 0) when DF far
	// shadows are active for a directional light, or 0 when disabled or unavailable. When p_start <= 0
	// and p_distance > p_shadow_max_distance > 0, hands off at p_shadow_max_distance.
	static float df_directional_handoff_start(float p_start, float p_distance, float p_shadow_max_distance, bool p_df_available);
	// Smoothstep weight in [0, 1] across the 10% blend band [p_start * 0.9, p_start]: 0 = primary shadow
	// (VSM/atlas), 1 = DF shadow mask. Pure CPU model of df_directional_blend() in scene_forward_lights_inc.glsl.
	static float df_directional_blend(float p_depth, float p_start, float p_distance);
	// True when a non-Nanite directional caster AABB lies completely beyond p_handoff_start from the camera.
	static bool df_directional_caster_culled(const AABB &p_box, const Vector3 &p_camera_position, float p_handoff_start);
	// Single-step one-sided soft-shadow cone visibility in [0, 1]. CPU model of df_shadow.glsl.
	static float df_cone_visibility_step(float p_sdf, float p_t, float p_cone_tan, float p_min_radius);
	// Analytic sphere occluder cone trace matching df_shadow.glsl's march and penumbra rule.
	static float df_cone_trace_analytic_sphere(const Vector3 &p_origin, const Vector3 &p_dir, float p_tmax, float p_cone_tan, const Vector3 &p_sphere_center, float p_sphere_radius, uint32_t p_max_steps = DF_MAX_STEPS, float p_voxel_size = 0.1f);
	// Depth- and normal-aware 2x2 bilateral upsample. CPU model of df_shadow_upsample() in
	// scene_forward_lights_inc.glsl.
	static float df_upsample_2x2(float p_depth, const Vector3 &p_normal, const Vector2 &p_frac, const float p_tap_mask[4], const float p_tap_depth[4], const Vector3 p_tap_normal[4]);

	// The process-wide state the light storages and the scene cull read. The Forward+ storage sets it at
	// startup (set_startup_state()); without one the tier reason is TIER_REASON_UNSUPPORTED_RENDERER.
	static void set_startup_state(TierReason p_reason, ShadowMethod p_project, bool p_dev_switch);
	// Back to the state without a Forward+ storage; the once-per-process lines and warnings may print again.
	static void reset_startup_state();
	static TierReason get_tier_reason();
	static bool is_vsm_available() { return get_tier_reason() == TIER_REASON_NONE; }
	static ShadowMethod get_project_shadow_method();
	static bool is_dev_switch_forcing();
	// resolve_light_shadow_method() with that state: whether a shadowed light with p_method gets virtual maps.
	static bool light_uses_vsm(RSE::LightShadowMethod p_method);
	// Every LightStorage::light_set_shadow_method() calls this. An unimplemented method prints one warning per
	// method per process; VIRTUAL below the tier prints the fallback line (once per process, report_fallback()).
	static void note_light_shadow_method(RSE::LightShadowMethod p_method);
	// Prints format_fallback_line() once per process, when VSM is not available. Returns true when it printed.
	static bool report_fallback();
	// RenderingServerDefault calls this once the renderer exists: a virtual project below the tier prints
	// the fallback line. Without p_print (the dummy renderer, which draws no shadows) it only records the
	// project's method.
	static void report_project_shadow_method(bool p_print = true);
	// Counters for the doctests: unimplemented-method warnings and fallback lines printed since start.
	static uint32_t get_unimplemented_warning_count();
	static uint32_t get_fallback_line_count();
	// rendering/lights_and_shadows/shadow_method, as an index (0 atlas, 1 virtual).
	static ShadowMethod read_project_shadow_method();

	// Scalability (budget V6): rendering/lights_and_shadows/virtual_shadows/quality picks a preset, and each
	// preset reads <setting>.low, .medium, .high or .epic. The defaults below are the only copies.
	struct Scalability {
		uint32_t max_physical_pages = 0;
		int32_t lod_bias_directional = 0;
		int32_t lod_bias_local = 0;
		int32_t lod_bias_directional_moving = 0;
		int32_t lod_bias_local_moving = 0;
		// GodotNext: vsm_local_lights (#216). Local lights whose projected radius (fraction of viewport
		// height) falls below this threshold request coarse mips only.
		float distant_light_screen_radius = 0.03f;
	};
	static constexpr PoolQuality DEFAULT_QUALITY = POOL_QUALITY_HIGH;
	// Provisional until PQ (docs/godotnext/source-log/vsm.md): no bias at High and Epic; Low takes one mip,
	// a quarter of the pages, for its quarter of High's pool; moving lights take one mip more than static
	// ones at every preset.
	static Scalability default_scalability(PoolQuality p_quality);
	static constexpr float default_distant_light_screen_radius(PoolQuality p_quality) {
		return p_quality == POOL_QUALITY_LOW ? 0.06f : (p_quality == POOL_QUALITY_MEDIUM ? 0.045f : (p_quality == POOL_QUALITY_HIGH ? 0.03f : 0.015f));
	}
	static constexpr uint32_t MIN_PHYSICAL_PAGES = 64;
	static constexpr int32_t MAX_SETTING_LOD_BIAS = 4;
	// Clamps a preset's values to what the pool and the mark pass take.
	static Scalability clamp_scalability(const Scalability &p_values);
	static const char *const SETTING_QUALITY;
	static const char *const SETTING_MAX_PHYSICAL_PAGES;
	static const char *const SETTING_LOD_BIAS_DIRECTIONAL;
	static const char *const SETTING_LOD_BIAS_LOCAL;
	static const char *const SETTING_LOD_BIAS_DIRECTIONAL_MOVING;
	static const char *const SETTING_LOD_BIAS_LOCAL_MOVING;
	static const char *const SETTING_DISTANT_LIGHT_SCREEN_RADIUS;
	// The preset's values from the project settings (the defaults where a setting is missing).
	static Scalability read_scalability(PoolQuality p_quality);
	static PoolQuality read_quality();
	// GodotNext: vsm_local_lights (#216). Projected screen radius of a local light sphere of reach p_radius
	// at view-space position p_view_position, as a fraction of viewport height (0.5 = half screen height).
	// Returns 1.0 when the camera is inside or closer than p_radius (never demoted to distant).
	static float local_light_projected_radius(const Vector3 &p_view_position, float p_radius, const Projection &p_projection);
	static bool is_local_light_distant(float p_screen_radius, float p_threshold);

	// Moving lights: a light whose transform (a directional light's basis) changed in the current frame is
	// moving. It adds the moving bias minus the static bias to its maps; once it stops, that extra bias steps
	// one mip back toward 0 per MOVING_DECAY_FRAMES frames.
	static constexpr uint32_t MOVING_DECAY_FRAMES = 30;
	static int32_t moving_lod_bias(int32_t p_static_bias, int32_t p_moving_bias, uint64_t p_frames_since_moved);
	static constexpr uint64_t NEVER_MOVED = UINT64_MAX;
	// Records the light's transform in the current frame and returns the frames since it last moved
	// (NEVER_MOVED for a light that has not moved since it got its maps). Needs the light's maps.
	uint64_t note_light_motion(RID p_light_instance, const Transform3D &p_transform);

	// RENDERING_INFO_VSM_PAGES_*, read back from the GPU asynchronously: the read starts one frame after the views and arrives when the GPU is done (a few frames late). Process-wide, so get_rendering_info()
	// reads them on any thread; 0 without virtual shadow maps.
	enum FrameStat : uint32_t {
		FRAME_STAT_ALLOCATED, // Pages holding an entry after the frame's last marked view: kept + new + cached - stolen.
		FRAME_STAT_REQUESTED, // Entries the frame's views requested.
		FRAME_STAT_RERENDERED, // Pages the frame's views cleared and rendered.
		FRAME_STAT_OVERFLOW, // Requests the frame's views left without a page.
		FRAME_STAT_MAX,
	};
	static uint64_t get_frame_stat(FrameStat p_stat);
	// Sums the per-view allocation counters of one frame (STATE_VIEW_END words per view) into the stats.
	static void publish_frame_stats(const uint32_t *p_view_states, uint32_t p_view_count);
	static void reset_frame_stats();

	// A grid-stride compute dispatch over p_items with p_group_size threads per group: the groups to dispatch,
	// at least 1 and at most p_max_groups (LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_X, 65,535 on D3D12). Each thread
	// then steps by the groups times p_group_size. The VSM_OVERDRAW pass dispatches over up to 1 << 22 pairs.
	static constexpr uint32_t grid_stride_groups(uint32_t p_items, uint32_t p_group_size, uint32_t p_max_groups) {
		const uint64_t size = p_group_size > 0 ? uint64_t(p_group_size) : 1u;
		const uint64_t wanted = (uint64_t(p_items) + size - 1u) / size;
		const uint64_t cap = p_max_groups > 0 ? uint64_t(p_max_groups) : 1u;
		return uint32_t(wanted < 1u ? 1u : (wanted > cap ? cap : wanted));
	}
	// A flat list of p_items work groups laid out as an X x Y grid within p_max_groups per dimension
	// (LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_X, 65,535 on D3D12): Y = ceil(p_items / p_max_groups) rows of
	// X = ceil(p_items / Y) groups, at least 1 x 1. Group (x, y) takes item y * X + x and skips it at p_items or
	// more, so a non-empty list leaves fewer than Y groups idle. Y passes p_max_groups only beyond p_max_groups^2
	// items. The VSM shadow mask pass (#319) takes one group per (light, 16 x 16 tile) item: 8,160 per
	// full-screen light at 1080p.
	static constexpr uint32_t flat_groups_y(uint32_t p_items, uint32_t p_max_groups) {
		const uint64_t cap = p_max_groups > 0 ? uint64_t(p_max_groups) : 1u;
		const uint64_t rows = (uint64_t(p_items) + cap - 1u) / cap;
		return uint32_t(rows < 1u ? 1u : rows);
	}
	static constexpr uint32_t flat_groups_x(uint32_t p_items, uint32_t p_max_groups) {
		const uint64_t rows = flat_groups_y(p_items, p_max_groups);
		const uint64_t columns = (uint64_t(p_items) + rows - 1u) / rows;
		return uint32_t(columns < 1u ? 1u : columns);
	}

	/* PROJECTION AND SMRT SOFT SHADOWS (#222, plan §21.3 contract S6) */

	// GodotNext: vsm_projection (#222). The forward light loop samples a light's maps with Shadow Map Ray
	// Tracing: R rays from the receiver toward points of the light's disk (directional: the angular size;
	// local: LIGHT_PARAM_SIZE as the radius; area: the rectangle), each marched in S steps through the map
	// at the receiver's mip; a step behind the stored depth occludes its ray, and the shadow factor is the
	// share of rays that reach the light. R = 0, or a light without size, takes one 2 x 2 filtered tap.
	// vsm_smrt_inc.glsl is the GPU code; the functions below are its CPU models, written in the same order.
	//
	// Provisional values (PQ derives the final ones with GV-5; docs/godotnext/source-log/vsm.md records the
	// derivation). Rays x steps per VSM quality preset equal the texel reads of Godot's own PCSS at the
	// soft shadow quality the preset matches (blocker search plus filter, 2 x penumbra samples): Low and
	// Soft Very Low 8, Medium and Soft Low 16, High and Soft Medium 24, Epic and Soft High 48. The project
	// settings rendering/lights_and_shadows/virtual_shadows/smrt_rays_local, smrt_rays_directional and
	// smrt_steps override them; their default, -1, takes the preset's value (smrt_setting()).
	static constexpr uint32_t smrt_preset_rays(PoolQuality p_quality) {
		return p_quality == POOL_QUALITY_LOW ? 2u : (p_quality == POOL_QUALITY_MEDIUM ? 4u : (p_quality == POOL_QUALITY_HIGH ? 4u : 8u));
	}
	static constexpr uint32_t smrt_preset_steps(PoolQuality p_quality) {
		return p_quality == POOL_QUALITY_LOW ? 4u : (p_quality == POOL_QUALITY_MEDIUM ? 4u : 6u);
	}
	// The settings' ranges, and the shader's loop bounds.
	static constexpr uint32_t SMRT_MAX_RAYS = 32;
	static constexpr uint32_t SMRT_MAX_STEPS = 16;
	// A ray ends this many texels of the sampled mip from the receiver's texel in the map, so it reads at
	// most the neighboring page: half a page. This clamps the penumbra.
	static constexpr float SMRT_MAX_TEXELS = float(PAGE_SIZE / 2);
	// The first step's height above the receiver, toward the light, in texels of the sampled mip. A directional light's
	// rays start higher, at 0.75 texel-heights: this is their lower limit.
	static constexpr float SMRT_FIRST_STEP_TEXELS = 2.0f;
	// The receiver's offset along its normal (times the sine of its angle to the light) and the depth bias
	// of every compare, in texels of the mip a sample reads. A directional light's rays, 2 x 2 tap and Prefiltered
	// Distant take a smaller offset: a ray's blocker must also be above the receiver's plane at the texel's center, so
	// the offset only has to cover how far the surface departs from that plane. Too large an offset lets light in at
	// contacts and on grazing surfaces. MegaLights only knows the shading normal and keeps the larger one.
	static constexpr float SMRT_NORMAL_BIAS_TEXELS = 1.5f;
	static constexpr float SMRT_DIRECTIONAL_NORMAL_BIAS_TEXELS = 0.5f;
	static constexpr float SMRT_DEPTH_BIAS_TEXELS = 1.0f;
	// The steepest receiver plane followed, in depth per distance across the directional map (89 degrees). The smart bias
	// applies down to an N.L of 0.02, where the slope is 50.
	static constexpr float SMRT_DIRECTIONAL_MAX_SLOPE = 50.0f;
	// The shadow mask pass knows the real triangle and gives a sun's rays a wider start jitter (in texels) and a smaller
	// normal offset (a share of SMRT_DIRECTIONAL_NORMAL_BIAS_TEXELS) on triangles that face the sun at a low angle or face
	// away from it. Both end at SMRT_FACET_NDL_MAX. Not zero offset: ground under a sun at 1 degree would shadow itself.
	static constexpr float SMRT_FACET_JITTER_TEXELS = 2.0f;
	static constexpr float SMRT_FACET_NORMAL_BIAS_SCALE = 0.5f;
	static constexpr float SMRT_FACET_NDL_MIN = 0.3f;
	static constexpr float SMRT_FACET_NDL_MAX = 0.6f;
	// A triangle that faces away gets no sun at all from this N.L on, and part of it before. The map lets light through on
	// it, in the pattern of its texels, more the further it turns. Usually the smooth normal faces away there too and the
	// pixel is dark without a ray, but not on a rock or a leaf card whose normals are bent toward the sun. This is only for
	// a surface the map holds: an object that casts no shadow stays lit. A triangle that faces the sun by the LIT N.L or
	// more keeps its light beside one that does not. Where texels are no larger than pixels, it comes the FINE N.L later.
	static constexpr float SMRT_FACET_DARK_NDL = -0.4f;
	static constexpr float SMRT_FACET_LIT_NDL = 0.15f;
	static constexpr float SMRT_FACET_FINE_NDL = 0.2f;
	static constexpr float SMRT_FACET_INWARD_TEXELS = 1.5f;
	// The mask pass trusts a normal from the depth buffer if the next two pixels foretell where its pixel lies, to this share
	// of the step between them, or if it faces the camera by the FACING cosine.
	static constexpr float SMRT_FACET_LINE_MISS = 0.1f;
	static constexpr float SMRT_FACET_FACING_COS = 0.3f;
	// The jitter, the offset and the nearby normal start where a texel is larger than a pixel and are whole from two
	// pixels on.
	static float smrt_facet_texel_share(float p_texel, float p_footprint);
	// It takes the triangle normal of a random pixel within this many shadow texels, and at most this many pixels, unless
	// that triangle is another surface or lies around an edge of 60 degrees or more.
	static constexpr float SMRT_FACET_NORMAL_TEXELS = 1.2f;
	static constexpr float SMRT_FACET_NORMAL_MAX_PIXELS = 8.0f;
	static constexpr float SMRT_FACET_EDGE_COS = 0.5f;
	// CPU model of mask_nearby_normal(): how far away the pixel can be, which one it is (relative to the receiver's), and
	// the normal used, for a pixel p_delta meters away with the triangle normal p_nearby.
	static float smrt_facet_normal_radius(float p_share, float p_texel, float p_footprint);
	static Vector2i smrt_facet_normal_pixel(const Vector2 &p_noise, float p_radius);
	static Vector3 smrt_facet_nearby_normal(const Vector3 &p_delta, const Vector3 &p_normal, const Vector3 &p_nearby, float p_radius, float p_footprint);
	// Local lights: no step goes further than this share of the way from the receiver to the light, and
	// the march ends once the ray sweeps this tangent angle (tan 5 deg) across the light face so penumbras
	// stay resolution-independent across mips and cache-coherent for near-light casters.
	static constexpr float SMRT_LOCAL_MAX_REACH = 0.95f;
	static constexpr float SMRT_LOCAL_MAX_TAN_ANGLE = 0.0875f;
	// The value a light loop uses: p_setting when it is 0 or more (clamped to p_max), else p_preset.
	static constexpr uint32_t smrt_setting(int64_t p_setting, uint32_t p_preset, uint32_t p_max) {
		return p_setting < 0 ? p_preset : (p_setting > int64_t(p_max) ? p_max : uint32_t(p_setting));
	}

	// Prefiltered Distant (rendering/lights_and_shadows/virtual_shadows/prefiltered_distant, UE Experimental,
	// off): a receiver whose clipmap level is one of the last PREFILTERED_DISTANT_LEVELS levels of a light
	// with more levels than that takes a moments filter instead of SMRT. The mean and mean square of the
	// stored depths of the PREFILTERED_DISTANT_TAPS x PREFILTERED_DISTANT_TAPS block of texels around the
	// receiver at its level and mip give Chebyshev's upper bound on the lit share of the block's occluders,
	// with a variance of at least PREFILTERED_DISTANT_MIN_VARIANCE_TEXELS^2 texels^2 and light bleeding cut
	// below PREFILTERED_DISTANT_BLEED; empty and unmapped texels count as lit. The moments are taken per
	// lookup from the pool, not stored as a separate mip (docs/godotnext/source-log/vsm.md).
	static constexpr uint32_t PREFILTERED_DISTANT_LEVELS = 2;
	static constexpr uint32_t PREFILTERED_DISTANT_TAPS = 4;
	static constexpr float PREFILTERED_DISTANT_MIN_VARIANCE_TEXELS = 0.5f;
	static constexpr float PREFILTERED_DISTANT_BLEED = 0.2f;
	// Whether a receiver in clipmap level p_level of a light with p_count levels takes the moments filter.
	static constexpr bool prefiltered_distant_level(uint32_t p_level, uint32_t p_count) {
		return p_count > PREFILTERED_DISTANT_LEVELS && p_level + PREFILTERED_DISTANT_LEVELS >= p_count;
	}

	// Ray p_ray of p_rays: a point of the unit disk, stratified in radius and turned by the golden angle,
	// rotated by the pixel's blue noise (#54's tile).
	static Vector2 smrt_disk(uint32_t p_ray, uint32_t p_rays, const Vector2 &p_noise);
	// Ray p_ray of p_rays on an area light: a point of [-0.5, 0.5]^2 of the rectangle.
	static Vector2 smrt_square(uint32_t p_ray, uint32_t p_rays, const Vector2 &p_noise);
	// The ray's jitter of its step positions, in [0, 1).
	static float smrt_jitter(uint32_t p_ray, const Vector2 &p_noise);
	// Step p_step of p_steps: geometric from p_first to p_last (directional lights spanning mm to tens of meters), shifted by p_jitter of a step.
	static float smrt_step(uint32_t p_step, uint32_t p_steps, float p_jitter, float p_first, float p_last);
	// Step p_step of p_steps: quadratic from p_first to p_last (bounded local-light march), shifted by p_jitter of a step.
	static float smrt_step_local(uint32_t p_step, uint32_t p_steps, float p_jitter, float p_first, float p_last);
	// tan of half a directional light's angular diameter from DirectionalLightData::size, which is
	// 1 - cos(angular diameter).
	static float directional_tan_half_angle(float p_size);
	// Horizon extension A added to N.L by light_compute() for finite-size directional and spherical
	// omni/spot lights, matching vsm_dir_horizon_offset() / vsm_local_horizon_offset() (#319).
	static float directional_horizon_offset(float p_tan_half_angle);
	static float local_horizon_offset(float p_radius, float p_distance);
	// CPU model of vsm_screen_space_receiver_trace()'s depth-comparison and smart-bias rules in vsm_shadow_mask.glsl.
	// p_reach is screen_space_receiver_reach(): the trace's lengths are shares of the view's height at the receiver,
	// given as shares of the depth at which a view of 75 degrees sees that height. A long lens then does not treat a
	// surface as being a meter thick. A wider view keeps the depth (p_view_depth, infinite for an orthographic view):
	// the height would make thin objects thicker.
	static constexpr float SCREEN_TRACE_VIEW_HEIGHT = 1.5346540f; // 2 * tan(75 / 2 degrees).
	static float screen_space_receiver_reach(float p_footprint, uint32_t p_screen_height, float p_view_depth) { return MIN(p_footprint * float(p_screen_height) / SCREEN_TRACE_VIEW_HEIGHT, p_view_depth); }
	static bool screen_space_receiver_sample_occluded(float p_ray_lin_z, float p_buf_lin_z, float p_footprint, float p_reach, float p_n_dot_v, float p_n_dot_l);
	static float screen_space_smart_bias_advance(float p_clear_dist, float p_footprint, float &r_bias_scale);
	// The share of the samples at p_level_texel that take this level, at p_mip, over the next one: 1 up to the band, 0
	// from the border on (CLIPMAP_BAND_PAGES). The point is in the level's window wherever the share is above 0. It
	// follows the camera without a jump when the window moves by a page. Only for a level whose own texels are as
	// large as the point asks for or larger: a coarser mip has the next level's texels, and no border shows.
	static float clipmap_level_share(const MapData &p_map, const Vector2i &p_level_texel, uint32_t p_mip);
	// The level and mip the projection reads for a receiver: one of the marking pass's fine requests
	// (mark_directional_point()), so the sample finds the page the view asked for. In a level's band p_level_noise,
	// 0 to 1, picks between the level and the next one.
	static bool clipmap_projection_select(const MapData *p_maps, uint32_t p_table_maps, const uint32_t *p_map_bias, uint32_t p_first, uint32_t p_count, const Vector2i &p_texel0, float p_footprint, int32_t p_lod_bias, uint32_t &r_level, uint32_t &r_mip, uint32_t p_light_flags = 0, float p_level_noise = 0.0f);
	// clipmap_sample() that also gives the level it found the page in.
	static LookupResult clipmap_sample_level(const uint32_t *p_table, uint32_t p_table_maps, const MapData *p_maps, uint32_t p_first, uint32_t p_count, const Vector2i &p_texel0, uint32_t p_level, uint32_t p_mip, uint32_t &r_level);
	// The page a receiver reads for the level and mip clipmap_projection_select() picked with the same arguments, or an
	// invalid one. Where that page is missing in a level's band, the other level's before a coarse one.
	static LookupResult clipmap_receiver_page(const uint32_t *p_table, uint32_t p_table_maps, const MapData *p_maps, const uint32_t *p_map_bias, uint32_t p_first, uint32_t p_count, const Vector2i &p_texel0, float p_footprint, int32_t p_lod_bias, uint32_t p_light_flags, uint32_t p_level, uint32_t p_mip, uint32_t &r_level);
	// The face of a spot, omni or area light that holds p_world (the one with the largest w where faces
	// overlap), or MAP_NONE; r_w is the face's w at the point.
	static uint32_t face_projection_select(const MapData *p_maps, uint32_t p_table_maps, uint32_t p_map_base, uint32_t p_light_flags, const Vector3 &p_world, float &r_w);

	// GodotNext: vsm_projection (#222), #319 (tile-classified shadow-mask pass).
	static constexpr uint32_t MASK_TILE_SIZE = 16u;
	static constexpr uint32_t MASK_ATLAS_TILES_X = 256u; // 4096 px wide, matches #141 RT shadows.
	static constexpr uint32_t MASK_MAX_DIRECTIONAL = 8u;
	static constexpr uint32_t MASK_TILE_LIT = 0u;
	static constexpr uint32_t MASK_TILE_SHADOWED = 1u;
	static constexpr uint32_t MASK_TILE_OFFSET = 2u; // tile_id + 2 -> atlas tile.
	static constexpr uint32_t MASK_TILE_FALLBACK = 0xFFFFFFFEu; // Atlas overflow: fall back to inline SMRT.
	static constexpr uint32_t MASK_NONE = 0xFFFFFFFFu;
	enum MaskTileClass : uint32_t {
		MASK_TILE_CLASS_SKY = 0,
		MASK_TILE_CLASS_OUT_OF_RANGE = 1,
		MASK_TILE_CLASS_FACING_AWAY = 2,
		MASK_TILE_CLASS_FULLY_LIT = 3,
		MASK_TILE_CLASS_FULLY_SHADOWED = 4,
		MASK_TILE_CLASS_PENUMBRA = 5,
		MASK_TILE_CLASS_MAX = 6,
	};
	static constexpr uint32_t mask_preset_tile_budget(PoolQuality p_quality) {
		return p_quality == POOL_QUALITY_LOW ? 16384u : (p_quality == POOL_QUALITY_MEDIUM ? 32768u : (p_quality == POOL_QUALITY_HIGH ? 65536u : 131072u));
	}

	// What the CPU models of the projection read. pool holds the physical pool as uint texels, layer 0
	// (static) then layer 1 (dynamic), each pool_width x pool_height.
	struct ProjectionInput {
		const uint32_t *table = nullptr;
		uint32_t table_maps = 0;
		const MapData *maps = nullptr;
		const uint32_t *map_bias = nullptr; // Each map's overflow bias state, or null.
		const uint32_t *pool = nullptr;
		uint32_t pool_width = 0;
		uint32_t pool_height = 0;
		float footprint = 0.0f; // The receiver pixel's footprint in meters.
		int32_t lod_bias = 0;
		uint32_t rays = 0;
		uint32_t steps = 1;
		Vector2 noise;
		float level_noise = 0.0f; // Directional: picks the level in a level's band, see clipmap_projection_select().
		bool prefiltered_distant = false;
		// GodotNext: #319 Steps 3-4. Adaptive 2-ray probe (tile-classified mask pass), penumbra-tile full refinement,
		// and N.L <= 0 skip. Default adaptive_rays = false for untiled single-pixel callers so penumbra tails stay unbiased.
		bool adaptive_rays = false;
		bool penumbra_tile = false;
		bool skip_backface = true;
		const Vector3 *facet_normal = nullptr; // Directional: the mask pass's triangle normal, see vsm_smrt_dir_facet().
		float facet_share = 1.0f; // How much of its rule applies: smrt_facet_texel_share().
		float facet_own_n_dot_l = -1.0f; // The pixel's own triangle's, where facet_normal is a nearby one's.
		float bias_scale = 1.0f; // Directional: screen_space_smart_bias_advance()'s, where the screen trace found the way clear.
		uint32_t *out_rays_traced = nullptr;
	};
	// The nearest depth of a pool texel (the larger packed value of the two layers), +INF when empty.
	static float pool_depth(const ProjectionInput &p_in, uint32_t p_texel_x, uint32_t p_texel_y);
	// CPU models of vsm_shadow_directional() and vsm_shadow_local(): 1 lit, 0 shadowed. p_normal is the
	// receiver's world normal; p_tan_half_angle the directional light's (directional_tan_half_angle()).
	// p_radius is a spot or omni light's radius; an area light passes its two edge vectors instead.
	static float shadow_directional(const ProjectionInput &p_in, uint32_t p_map_base, uint32_t p_light_flags, const Vector3 &p_world, const Vector3 &p_normal, float p_tan_half_angle);
	// The moments filter of Prefiltered Distant at level-0 texel position p_t and depth p_depth along the
	// light, on p_level and p_mip (CPU model of vsm_prefiltered_distant()).
	static float prefiltered_distant(const ProjectionInput &p_in, uint32_t p_first, uint32_t p_count, const Vector2 &p_t, float p_depth, uint32_t p_level, uint32_t p_mip);
	static float shadow_local(const ProjectionInput &p_in, uint32_t p_map_base, uint32_t p_light_flags, const Vector3 &p_world, const Vector3 &p_normal, const Vector3 &p_light_position, float p_radius, const Vector3 &p_area_a = Vector3(), const Vector3 &p_area_b = Vector3());
	// GodotNext: vsm_local_lights (#216). CPU models of vsm_transmittance_directional() and
	// vsm_transmittance_local() in vsm_smrt_inc.glsl: returns occluder-to-receiver thickness (>= 0), or -1
	// when no mapped occupied VSM texel exists (caller keeps transmittance_depth).
	static float transmittance_directional(const ProjectionInput &p_in, uint32_t p_map_base, uint32_t p_light_flags, const Vector3 &p_world, float p_view_depth, bool p_coarse = false);
	static float transmittance_local(const ProjectionInput &p_in, uint32_t p_map_base, uint32_t p_light_flags, const Vector3 &p_world, bool p_coarse = false);

	/* VOLUMETRIC FOG AND FORWARD TRANSLUCENCY COARSE LOOKUPS (#215, plan §21.3 contract S6, GV-7) */

	// GodotNext: vsm_fog_translucency (#215). rendering/lights_and_shadows/virtual_shadows/translucent_quality:
	// 0 samples coarse pages with one tap (no SMRT); 1 runs full SMRT on transparent receivers.
	enum TranslucentQuality : uint32_t {
		TRANSLUCENT_QUALITY_COARSE = 0,
		TRANSLUCENT_QUALITY_SMRT = 1,
		TRANSLUCENT_QUALITY_MAX,
	};
	static constexpr TranslucentQuality DEFAULT_TRANSLUCENT_QUALITY = TRANSLUCENT_QUALITY_COARSE;
	static const char *const SETTING_TRANSLUCENT_QUALITY;
	static TranslucentQuality clamp_translucent_quality(int64_t p_value);
	static TranslucentQuality read_translucent_quality();

	// Dedicated missing-coarse-page atomic counter buffer layout (uints, std430).
	// Incremented when a coarse lookup inside a light map's valid domain finds no resident coarse page
	// and falls back to unshadowed (1.0).
	enum CoarseMissIndex : uint32_t {
		COARSE_MISS_FOG_TOTAL = 0,
		COARSE_MISS_TRANSLUCENT_TOTAL = 1,
		COARSE_MISS_FOG_VIEW = 2,
		COARSE_MISS_TRANSLUCENT_VIEW = 3,
		COARSE_MISS_SINK = 4, // Written only by impossible atomic results (#277).
		COARSE_MISS_WORDS = 8,
	};

	// CPU models of vsm_coarse_inc.glsl: one-tap coarse lookups for volumetric fog (with exponential
	// depth fade) and forward transparent receivers (normal/depth biased by the resolved coarse mip).
	// When r_missing_coarse_pages is non-null, a miss inside a map's valid domain increments it.
	static float fog_shadow_coarse_directional(const ProjectionInput &p_in, uint32_t p_map_base, uint32_t p_light_flags, const Vector3 &p_world, float p_view_depth, float p_inv_fog_fade, uint32_t *r_missing_coarse_pages = nullptr);
	static float fog_shadow_coarse_local(const ProjectionInput &p_in, uint32_t p_map_base, uint32_t p_light_flags, const Vector3 &p_world, float p_inv_fog_fade, uint32_t *r_missing_coarse_pages = nullptr);
	static float shadow_coarse_directional(const ProjectionInput &p_in, uint32_t p_map_base, uint32_t p_light_flags, const Vector3 &p_world, const Vector3 &p_normal, float p_view_depth, uint32_t *r_missing_coarse_pages = nullptr);
	static float shadow_coarse_local(const ProjectionInput &p_in, uint32_t p_map_base, uint32_t p_light_flags, const Vector3 &p_world, const Vector3 &p_normal, const Vector3 &p_light_position, uint32_t *r_missing_coarse_pages = nullptr);

	/* NON-NANITE CASTER CACHE & SUB-RECORD BATCHING HELPERS (#318, plan §21.3 contract S4) */

	// GodotNext: vsm_non_nanite_cache (#318). Coalesced upload range for partial GPU buffer updates.
	struct NonNaniteDirtyRange {
		uint32_t begin = 0;
		uint32_t count = 0;
		bool operator==(const NonNaniteDirtyRange &p_other) const {
			return begin == p_other.begin && count == p_other.count;
		}
	};
	// Sorts and deduplicates p_indices and coalesces runs separated by at most p_max_gap elements
	// into contiguous upload ranges.
	static void coalesce_dirty_ranges(const LocalVector<uint32_t> &p_indices, LocalVector<NonNaniteDirtyRange> &r_ranges, uint32_t p_max_gap = 1u);

	// GodotNext: vsm_non_nanite_cache (#318). Per-caster light reference and change-stamp classification
	// driving whether a cached non-Nanite caster can be kept untouched (UNCHANGED), updated in place with
	// a partial range upload (IN_PLACE), or requires a topology/group rebuild (REBUILD).
	enum NonNaniteStampDiff : uint32_t {
		NON_NANITE_STAMP_UNCHANGED = 0,
		NON_NANITE_STAMP_IN_PLACE = 1,
		NON_NANITE_STAMP_REBUILD = 2,
	};
	struct NonNaniteLightStamp {
		uint32_t map_base = MAP_NONE;
		uint32_t light_flags = 0;
		bool reverse_cull = false;
		float df_handoff_start = 0.0f;
	};
	struct NonNaniteSurfaceStamp {
		uint32_t lod_index = 0;
		uint64_t material_uniform_set_id = 0;
		uint64_t sub_buffer_id = 0;
		uint32_t sub_count = 0;
		uint32_t stride_vec4 = 0;
		uint32_t current_offset = 0;
		uint64_t vertex_array_id = 0;
		bool uses_multimesh = false;
	};
	struct NonNaniteCasterStamp {
		uint64_t uid = 0;
		uint64_t surface_epoch = 0;
		uint64_t base_rid_id = 0;
		uint64_t mesh_instance_id = 0;
		uint64_t transforms_uniform_set_id = 0;
		Transform3D transform;
		Transform3D prev_transform;
		AABB transformed_aabb;
		float extra_margin = 0.0f;
		uint32_t flags = 0;
		uint32_t instance_count = 0;
		uint32_t trail_steps = 1;
		uint32_t layer_mask = 0;
		uint32_t gi_offset = 0;
		int32_t shader_uniforms_offset = 0;
		uint32_t dynamic_reasons = 0;
		bool store_transform = true;
		bool mirror = false;
		bool spline_deform_active = false;
		uint64_t spline_deform_generation = 0;
		LocalVector<NonNaniteLightStamp> lights;
		LocalVector<NonNaniteSurfaceStamp> surfaces;
	};
	static NonNaniteStampDiff classify_non_nanite_caster_stamp(const NonNaniteCasterStamp &p_prev, const NonNaniteCasterStamp &p_curr);

	// GodotNext: vsm_non_nanite_cache (#318, step 2). CPU model of the batched MultiMesh/particle
	// sub-record prefix-sum build and binary-search dispatch lookup in vsm_instance_cull.glsl.
	struct NonNaniteSubBatch {
		uint64_t buffer_key = 0;
		uint32_t first_record = 0;
		uint32_t record_count = 0;
		uint32_t total_instances = 0;
	};
	// Groups p_record_buffer_keys into contiguous batches by unique buffer_key (preserving first-seen
	// buffer order and in-buffer record order), writing the permutation order into r_order and per-record
	// [begin, end) prefix sums within each batch into r_prefix_begins / r_prefix_ends.
	static void build_sub_record_batches(const LocalVector<uint64_t> &p_record_buffer_keys, const LocalVector<uint32_t> &p_record_sub_counts, LocalVector<uint32_t> &r_order, LocalVector<uint32_t> &r_prefix_begins, LocalVector<uint32_t> &r_prefix_ends, LocalVector<NonNaniteSubBatch> &r_batches);
	// CPU twin of the GLSL binary search in MODE_COUNT_INSTANCES / MODE_WRITE_INSTANCES.
	static bool resolve_sub_batch_thread(const uint32_t *p_batch_begins, const uint32_t *p_batch_ends, uint32_t p_record_count, uint32_t p_total_instances, uint32_t p_tid, uint32_t &r_local_record, uint32_t &r_sub_index);

	// GodotNext: vsm_non_nanite_page_routing (#318, step 3). Draw one routed instance per
	// (surface element, sub-instance, map, mip) when a caster overlaps >= 3 dirty pages of its layer.
	static const char *const SETTING_NON_NANITE_PAGE_ROUTING;
	static constexpr uint32_t NON_NANITE_PAGE_ROUTING_THRESHOLD = 3u;
	static bool get_non_nanite_page_routing();
	static bool should_route_dirty_pages(uint32_t p_dirty_count, bool p_enabled) {
		return p_enabled && p_dirty_count >= NON_NANITE_PAGE_ROUTING_THRESHOLD;
	}
	// CPU twin of vsm_routed_clip_position() in vsm_raster_inc.glsl: projects world into the first
	// VIRTUAL_SIZE >> mip texels of the VIRTUAL_SIZE x VIRTUAL_SIZE empty framebuffer.
	static Vector4 routed_clip_position(const MapData &p_map, uint32_t p_mip, const Vector3 &p_world, float &r_depth);
	// CPU twin of vsm_debug_pages.glsl MODE_ROUTED_DRAWS: adds 256 per page-routed draw into r_page_info
	// for every covered dirty page of that draw's layer (p_routed_draws has 8 uint32 words per draw).
	static void accumulate_routed_overdraw(const uint32_t *p_routed_draws, uint32_t p_routed_count, const MapData *p_maps, uint32_t p_table_maps, const DirtyPageRecord *p_dirty, uint32_t p_dirty_count, const uint32_t *p_page_table, const uint32_t *p_dirty_mask, const uint32_t *p_dirty_index, uint32_t p_pool_pages, uint32_t p_grid_width, uint32_t *r_page_info);

private:
	struct FreeRange {
		uint32_t first = 0;
		uint32_t count = 0;
	};

	struct LightMaps {
		MapRange range;
		uint64_t last_used_frame = 0;
		// Directional lights: the light plane and each level's window origin.
		Vector3 axis_x;
		Vector3 axis_y;
		Vector2i origins[CLIPMAP_MAX_LEVELS];
		Vector2 center; // The camera in the light plane, in meters, that origins were taken from.
		bool origins_valid = false;
		// GodotNext: vsm_settings_debug (#221). Moving lights.
		Transform3D motion_transform;
		bool motion_valid = false;
		uint64_t moved_frame = NEVER_MOVED;
		// GodotNext: vsm_caching (#212). Property snapshot for light invalidation.
		LightProperties props;
		bool props_valid = false;
	};

	HashMap<RID, LightMaps> light_maps;
	LocalVector<FreeRange> free_ranges; // Sorted by first, never adjacent.
	uint32_t table_capacity = 0; // In maps.
	uint32_t allocated_maps = 0;
	uint32_t pool_pages = 0;
	uint64_t frame = 0;
	uint64_t pool_reallocations = 0;
	uint64_t scroll_passes = 0;
	uint64_t failed_allocations = 0;
	uint64_t map_allocations = 0;
	uint64_t evicted_lights = 0;
	uint64_t evicted_maps = 0;

	uint32_t _range_take(uint32_t p_count);
	void _range_give(uint32_t p_first, uint32_t p_count);
	bool _evict_least_recently_used();

protected:
	// Grows the page table from p_old_maps to p_new_maps, keeping the old entries and clearing the
	// new ones.
	virtual bool _table_resize(uint32_t p_old_maps, uint32_t p_new_maps) { return true; }
	// Clears the entries of maps [p_first_map, p_first_map + p_map_count) within one frame.
	virtual void _table_clear(uint32_t p_first_map, uint32_t p_map_count) {}
	// Applies clipmap_apply_scroll() to one map on the GPU.
	virtual void _table_scroll(uint32_t p_map, const ClipmapScroll &p_scroll) {}
	// GodotNext: vsm_caching (#212). Marks every allocated entry of one map dirty on the GPU.
	virtual void _table_invalidate_map(uint32_t p_map, uint32_t p_dirty_flags, bool p_dynamic_if_used = false) {}
	// Replaces the pool with one of p_page_count pages (0 frees it). On failure it returns false and
	// leaves the previous pool exactly as it was.
	virtual bool _pool_resize(uint32_t p_page_count) { return true; }

public:
	// The pool is reallocated only when the page count changes, never per frame. On failure the
	// previous pool and its page count stay. A new pool holds none of the old pages: the page
	// marking and allocation pass (#219) must drop every entry's ALLOCATED page when it sees
	// get_pool_reallocation_count() change.
	bool pool_create(uint32_t p_page_count);
	void pool_free();
	uint32_t get_pool_page_count() const { return pool_pages; }
	uint64_t get_pool_reallocation_count() const { return pool_reallocations; }

	// The renderer's frame number. A light whose maps no view used in this frame or the one before
	// it (MAP_EVICT_AFTER_FRAMES) is stale: its maps go, least recently used first, when another
	// light needs room, before the page table grows. A light in no view's cull result keeps its
	// maps only while the table has room.
	static constexpr uint64_t MAP_EVICT_AFTER_FRAMES = 2;
	void set_frame(uint64_t p_frame) { frame = p_frame; }
	uint64_t get_frame() const { return frame; }

	// Allocates p_kind's maps for the light instance, or returns its current maps when kind and count
	// match, and marks them used in this frame. A light keeps its maps until map_free(), until it asks
	// for another kind or count, or until it is stale and another light needs the room.
	// Returns the first map, or MAP_NONE when the page table is full.
	uint32_t map_allocate(RID p_light_instance, MapKind p_kind, uint32_t p_levels = 1);
	// Frees the light's maps; their entries are cleared before the next frame reads them.
	void map_free(RID p_light_instance);
	const MapRange *map_get(RID p_light_instance) const;
	// As map_get(), and marks the light's maps used in this frame.
	const MapRange *map_touch(RID p_light_instance);
	// GodotNext: vsm_local_lights (#216). Read-only check whether the table has capacity (including
	// growth up to TABLE_MAX_MAPS and evictable stale lights) to allocate p_maps maps this frame.
	bool can_allocate_maps(uint32_t p_maps) const;

	// Directional lights: allocates one map per clipmap level that p_max_distance needs and moves each
	// level's window to the camera. Pages that wrap are marked ENTRY_SCROLLED; a change of the light
	// plane marks every allocated page (ENTRY_DIRTY_STATIC via _table_invalidate_map when
	// p_invalidate_on_turn is set so deferred_invalidation_budget applies, with the pages that wrap still
	// ENTRY_SCROLLED; else ENTRY_SCROLLED).
	uint32_t directional_update(RID p_light_instance, const Basis &p_light_basis, const Vector3 &p_camera_position, float p_max_distance, bool p_invalidate_on_turn = false);
	Vector2i get_clipmap_origin(RID p_light_instance, uint32_t p_level) const;
	Vector2 get_clipmap_center(RID p_light_instance) const;

	void free_all();

	uint32_t get_table_capacity() const { return table_capacity; }
	uint32_t get_allocated_map_count() const { return allocated_maps; }
	uint32_t get_free_map_count() const;
	uint32_t get_free_range_count() const { return free_ranges.size(); }
	// The free range p_index, in map order.
	void get_free_range(uint32_t p_index, uint32_t &r_first, uint32_t &r_count) const;
	uint32_t get_light_count() const { return light_maps.size(); }
	uint64_t get_scroll_pass_count() const { return scroll_passes; }
	uint64_t get_failed_allocation_count() const { return failed_allocations; }
	// Ranges handed to a light since start, and the stale lights and maps evicted.
	uint64_t get_map_allocation_count() const { return map_allocations; }
	uint64_t get_evicted_light_count() const { return evicted_lights; }
	uint64_t get_evicted_map_count() const { return evicted_maps; }

	RendererVirtualShadowMapStorage() {}
	virtual ~RendererVirtualShadowMapStorage() {}
};

/**************************************************************************/
/*  virtual_shadow_map_storage.cpp                                        */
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

#include "virtual_shadow_map_storage.h"

#include "core/config/project_settings.h"
#include "core/error/error_macros.h"
#include "core/math/math_funcs.h"
#include "core/math/projection.h"
#include "core/os/mutex.h"
#include "core/string/print_string.h"
#include "core/templates/safe_refcount.h"
#include "core/variant/variant.h"

#include <cmath>
#include <cstring>

// GodotNext: vsm_page_pool (#220).

static_assert(RendererVirtualShadowMapStorage::ENTRIES_PER_MAP == 5461, "64 x 64 pages, 7 mips.");
static_assert(RendererVirtualShadowMapStorage::DIRTY_MASK_WORDS_PER_MAP * 32u >= RendererVirtualShadowMapStorage::ENTRIES_PER_MAP, "The per-map dirty mask covers every entry.");
static_assert(RendererVirtualShadowMapStorage::PAGES_PER_SIDE <= (1u << RendererVirtualShadowMapStorage::ENTRY_PAGE_BITS), "A page coordinate fits its entry field.");
static_assert(RendererVirtualShadowMapStorage::POOL_MAX_PAGES_PER_SIDE <= (1u << RendererVirtualShadowMapStorage::ENTRY_PAGE_BITS), "Every pool page is addressable.");
static_assert(RendererVirtualShadowMapStorage::CLIPMAP_MAX_LEVELS <= RendererVirtualShadowMapStorage::LIGHT_FLAGS_COUNT_MASK, "The level count fits vsm_flags.");
static_assert(RendererVirtualShadowMapStorage::TABLE_MAX_MAPS % RendererVirtualShadowMapStorage::TABLE_GROWTH_MAPS == 0, "The table grows to its cap.");
static_assert(RendererVirtualShadowMapStorage::table_bytes(512) <= 16ull * 1024 * 1024, "Budget V6: the page table of 64 lights and a directional light stays within 16 MiB.");
static_assert(RendererVirtualShadowMapStorage::pool_bytes(RendererVirtualShadowMapStorage::pool_quality_pages(RendererVirtualShadowMapStorage::POOL_QUALITY_LOW)) == 64ull * 1024 * 1024, "Budget V6, Low.");
static_assert(RendererVirtualShadowMapStorage::pool_bytes(RendererVirtualShadowMapStorage::pool_quality_pages(RendererVirtualShadowMapStorage::POOL_QUALITY_MEDIUM)) == 128ull * 1024 * 1024, "Budget V6, Medium.");
static_assert(RendererVirtualShadowMapStorage::pool_bytes(RendererVirtualShadowMapStorage::pool_quality_pages(RendererVirtualShadowMapStorage::POOL_QUALITY_HIGH)) == 256ull * 1024 * 1024, "Budget V6, High.");
static_assert(RendererVirtualShadowMapStorage::pool_bytes(RendererVirtualShadowMapStorage::pool_quality_pages(RendererVirtualShadowMapStorage::POOL_QUALITY_EPIC)) == 512ull * 1024 * 1024, "Budget V6, Epic.");

// Floor division by a power of two, also for negative values.
static _FORCE_INLINE_ int32_t _floor_shift(int32_t p_value, uint32_t p_shift) {
	return p_value >= 0 ? (p_value >> p_shift) : -((-p_value + int32_t((1u << p_shift) - 1)) >> p_shift);
}

Vector2i RendererVirtualShadowMapStorage::pool_page_grid(uint32_t p_page_count) {
	if (p_page_count == 0) {
		return Vector2i();
	}
	uint32_t width = 1;
	while (width * width < p_page_count) {
		width <<= 1;
	}
	const uint32_t height = (p_page_count + width - 1) / width;
	return Vector2i(int32_t(width), int32_t(height));
}

const char *RendererVirtualShadowMapStorage::pool_quality_name(PoolQuality p_quality) {
	switch (p_quality) {
		case POOL_QUALITY_LOW:
			return "low";
		case POOL_QUALITY_MEDIUM:
			return "medium";
		case POOL_QUALITY_HIGH:
			return "high";
		case POOL_QUALITY_EPIC:
			return "epic";
		default:
			return "invalid";
	}
}

uint32_t RendererVirtualShadowMapStorage::map_kind_map_count(MapKind p_kind, uint32_t p_levels) {
	switch (p_kind) {
		case MAP_KIND_DIRECTIONAL:
			return CLAMP(p_levels, 1u, CLIPMAP_MAX_LEVELS);
		case MAP_KIND_SPOT:
			return 1;
		case MAP_KIND_OMNI:
			return 6;
		case MAP_KIND_AREA:
			return 5;
		default:
			return 0;
	}
}

// GodotNext: vsm_local_lights (#216, plan §21.3 contract S7).
float RendererVirtualShadowMapStorage::clamp_resolution_bias(float p_bias) {
	if (Math::is_nan(p_bias)) {
		return 0.0f;
	}
	return CLAMP(p_bias, RESOLUTION_BIAS_MIN, RESOLUTION_BIAS_MAX);
}

uint32_t RendererVirtualShadowMapStorage::pack_resolution_bias(float p_bias) {
	const float clamped = clamp_resolution_bias(p_bias);
	const int32_t q = int32_t(std::lround(double(clamped) * double(RESOLUTION_BIAS_SCALE)));
	return (uint32_t(q) & LIGHT_FLAGS_RES_BIAS_MASK) << LIGHT_FLAGS_RES_BIAS_SHIFT;
}

float RendererVirtualShadowMapStorage::unpack_resolution_bias(uint32_t p_light_flags) {
	const uint32_t raw = (p_light_flags >> LIGHT_FLAGS_RES_BIAS_SHIFT) & LIGHT_FLAGS_RES_BIAS_MASK;
	const int32_t q = (raw & 0x80u) != 0u ? (int32_t(raw) - 256) : int32_t(raw);
	return float(q) / RESOLUTION_BIAS_SCALE;
}

void RendererVirtualShadowMapStorage::resolution_bias_parts(uint32_t p_light_flags, int32_t &r_int_bias, float &r_footprint_scale) {
	const uint32_t raw = (p_light_flags >> LIGHT_FLAGS_RES_BIAS_SHIFT) & LIGHT_FLAGS_RES_BIAS_MASK;
	const int32_t q = (raw & 0x80u) != 0u ? (int32_t(raw) - 256) : int32_t(raw);
	r_int_bias = _floor_shift(q, 4u);
	const int32_t rem = q - (r_int_bias * 16);
	r_footprint_scale = rem == 0 ? 1.0f : std::exp2(float(rem) * (1.0f / RESOLUTION_BIAS_SCALE));
}

/* CLIPMAPS */

uint32_t RendererVirtualShadowMapStorage::clipmap_level_count(float p_max_distance) {
	// The coarsest level must reach p_max_distance from the camera on every side. The window is
	// centered on the camera's page, so its near edge can be one page closer than half its extent.
	uint32_t count = 1;
	while (count < CLIPMAP_MAX_LEVELS) {
		const uint32_t level = count - 1;
		const float reach = clipmap_level_extent(level) * 0.5f - clipmap_page_world_size(level);
		if (reach >= p_max_distance) {
			break;
		}
		count++;
	}
	return count;
}

float RendererVirtualShadowMapStorage::clipmap_level_extent(uint32_t p_level) {
	return CLIPMAP_LEVEL0_EXTENT * float(1u << MIN(p_level, CLIPMAP_MAX_LEVELS - 1));
}

float RendererVirtualShadowMapStorage::clipmap_page_world_size(uint32_t p_level) {
	return clipmap_level_extent(p_level) / float(PAGES_PER_SIDE);
}

Vector2i RendererVirtualShadowMapStorage::clipmap_level_origin(const Vector2 &p_center, uint32_t p_level) {
	const double page = double(clipmap_page_world_size(p_level));
	const int32_t center_x = int32_t(Math::floor(double(p_center.x) / page));
	const int32_t center_y = int32_t(Math::floor(double(p_center.y) / page));
	const int32_t half = int32_t(PAGES_PER_SIDE / 2);
	return Vector2i(center_x - half, center_y - half);
}

Vector2i RendererVirtualShadowMapStorage::clipmap_mip_origin(const Vector2i &p_origin, uint32_t p_mip) {
	return Vector2i(_floor_shift(p_origin.x, p_mip), _floor_shift(p_origin.y, p_mip));
}

RendererVirtualShadowMapStorage::ClipmapScroll RendererVirtualShadowMapStorage::clipmap_scroll(const Vector2i &p_old_origin, const Vector2i &p_new_origin) {
	ClipmapScroll scroll;
	for (uint32_t mip = 0; mip < MIP_COUNT; mip++) {
		const int32_t pages = int32_t(PAGES_PER_SIDE >> mip);
		const uint32_t mask = uint32_t(pages - 1);
		const Vector2i from = clipmap_mip_origin(p_old_origin, mip);
		const Vector2i to = clipmap_mip_origin(p_new_origin, mip);
		ScrollRange &range = scroll.mips[mip];
		for (int axis = 0; axis < 2; axis++) {
			const int64_t delta = int64_t(to[axis]) - int64_t(from[axis]);
			uint32_t start = 0;
			uint32_t count = 0;
			if (delta >= pages || delta <= -pages) {
				count = uint32_t(pages);
			} else if (delta > 0) {
				// Absolute pages [from + pages, to + pages) enter; they wrap onto the slots of [from, to).
				start = uint32_t(from[axis]) & mask;
				count = uint32_t(delta);
			} else if (delta < 0) {
				// Absolute pages [to, from) enter.
				start = uint32_t(to[axis]) & mask;
				count = uint32_t(-delta);
			}
			if (axis == 0) {
				range.col_start = start;
				range.col_count = count;
			} else {
				range.row_start = start;
				range.row_count = count;
			}
			scroll.any = scroll.any || count > 0;
		}
	}
	return scroll;
}

RendererVirtualShadowMapStorage::ClipmapScroll RendererVirtualShadowMapStorage::clipmap_scroll_all() {
	ClipmapScroll scroll;
	for (uint32_t mip = 0; mip < MIP_COUNT; mip++) {
		scroll.mips[mip].col_count = PAGES_PER_SIDE >> mip;
	}
	scroll.any = true;
	return scroll;
}

bool RendererVirtualShadowMapStorage::clipmap_scroll_hits(const ClipmapScroll &p_scroll, uint32_t p_mip, uint32_t p_x, uint32_t p_y) {
	ERR_FAIL_UNSIGNED_INDEX_V(p_mip, MIP_COUNT, false);
	const ScrollRange &range = p_scroll.mips[p_mip];
	const uint32_t mask = (PAGES_PER_SIDE >> p_mip) - 1;
	return ((p_x - range.col_start) & mask) < range.col_count || ((p_y - range.row_start) & mask) < range.row_count;
}

uint32_t RendererVirtualShadowMapStorage::clipmap_apply_scroll(uint32_t *r_map_entries, const ClipmapScroll &p_scroll) {
	ERR_FAIL_NULL_V(r_map_entries, 0);
	uint32_t marked = 0;
	for (uint32_t mip = 0; mip < MIP_COUNT; mip++) {
		const uint32_t pages = PAGES_PER_SIDE >> mip;
		uint32_t *entries = r_map_entries + mip_entry_offset(mip);
		for (uint32_t y = 0; y < pages; y++) {
			for (uint32_t x = 0; x < pages; x++) {
				uint32_t &entry = entries[y * pages + x];
				if ((entry & ENTRY_ALLOCATED) && clipmap_scroll_hits(p_scroll, mip, x, y)) {
					// GodotNext: vsm_partial_pages (#336). New ground is plain scrolled, never partly rendered.
					entry = entry_mark_scrolled(entry);
					marked++;
				}
			}
		}
	}
	return marked;
}

/* LOOKUP */

uint32_t RendererVirtualShadowMapStorage::entry_index(uint32_t p_map, uint32_t p_mip, uint32_t p_page_x, uint32_t p_page_y) {
	return p_map * ENTRIES_PER_MAP + mip_entry_offset(p_mip) + p_page_y * (PAGES_PER_SIDE >> p_mip) + p_page_x;
}

RendererVirtualShadowMapStorage::LookupResult RendererVirtualShadowMapStorage::lookup(const uint32_t *p_table, uint32_t p_table_maps, uint32_t p_map, const Vector2 &p_uv, uint32_t p_mip, bool p_fallback) {
	LookupResult result;
	ERR_FAIL_NULL_V(p_table, result);
	if (p_map >= p_table_maps) {
		// MAP_NONE included: a light without maps, or a map past the table, is a miss, as on the GPU.
		return result;
	}

	// Integer virtual texels first, so that every mip and both sides agree exactly.
	const float u = CLAMP(float(p_uv.x), 0.0f, 1.0f);
	const float v = CLAMP(float(p_uv.y), 0.0f, 1.0f);
	const uint32_t texel_x = MIN(uint32_t(u * float(VIRTUAL_SIZE)), VIRTUAL_SIZE - 1);
	const uint32_t texel_y = MIN(uint32_t(v * float(VIRTUAL_SIZE)), VIRTUAL_SIZE - 1);

	const uint32_t first_mip = MIN(p_mip, MIP_COUNT - 1);
	const uint32_t last_mip = p_fallback ? MIP_COUNT - 1 : first_mip;
	for (uint32_t mip = first_mip; mip <= last_mip; mip++) {
		const uint32_t mip_x = texel_x >> mip;
		const uint32_t mip_y = texel_y >> mip;
		const uint32_t entry = p_table[entry_index(p_map, mip, mip_x >> PAGE_SIZE_SHIFT, mip_y >> PAGE_SIZE_SHIFT)];
		// Skip pages marked ENTRY_SCROLLED (wrapped unrendered clipmap slots or cleared dirty pages
		// whose rasterization was deferred/overflowed): fall back to a coarser valid page.
		if ((entry & (ENTRY_ALLOCATED | ENTRY_SCROLLED)) == ENTRY_ALLOCATED) {
			result.texel_x = (entry_page_x(entry) << PAGE_SIZE_SHIFT) | (mip_x & (PAGE_SIZE - 1));
			result.texel_y = (entry_page_y(entry) << PAGE_SIZE_SHIFT) | (mip_y & (PAGE_SIZE - 1));
			result.mip = mip;
			result.entry = entry;
			result.valid = true;
			return result;
		}
	}
	return result;
}

RendererVirtualShadowMapStorage::LookupResult RendererVirtualShadowMapStorage::lookup_clipmap(const uint32_t *p_table, uint32_t p_table_maps, uint32_t p_map, const Vector2i &p_level_origin, const Vector2i &p_texel, uint32_t p_mip, bool p_fallback) {
	LookupResult result;
	ERR_FAIL_NULL_V(p_table, result);
	if (p_map >= p_table_maps) {
		return result;
	}
	// The texel's offset in the level's mip 0 window [origin, origin + PAGES_PER_SIDE) pages.
	const int64_t rel_x = int64_t(p_texel.x) - int64_t(p_level_origin.x) * int64_t(PAGE_SIZE);
	const int64_t rel_y = int64_t(p_texel.y) - int64_t(p_level_origin.y) * int64_t(PAGE_SIZE);
	if (rel_x < 0 || rel_y < 0 || rel_x >= int64_t(VIRTUAL_SIZE) || rel_y >= int64_t(VIRTUAL_SIZE)) {
		return result;
	}
	const uint32_t window_page_x = uint32_t(rel_x) >> PAGE_SIZE_SHIFT;
	const uint32_t window_page_y = uint32_t(rel_y) >> PAGE_SIZE_SHIFT;
	// The toroidal slot: the absolute texel modulo VIRTUAL_SIZE (two's complement, also below zero).
	const uint32_t texel_x = uint32_t(p_texel.x) & (VIRTUAL_SIZE - 1);
	const uint32_t texel_y = uint32_t(p_texel.y) & (VIRTUAL_SIZE - 1);

	const uint32_t first_mip = MIN(p_mip, MIP_COUNT - 1);
	const uint32_t last_mip = p_fallback ? MIP_COUNT - 1 : first_mip;
	for (uint32_t mip = first_mip; mip <= last_mip; mip++) {
		// At mip m the page is floor(origin / 2^m) + ((origin mod 2^m) + window page) >> m, inside the
		// mip's window while (origin mod 2^m) + window page < PAGES_PER_SIDE. Once outside, it stays
		// outside at every coarser mip.
		const uint32_t remainder_mask = (1u << mip) - 1;
		if ((uint32_t(p_level_origin.x) & remainder_mask) + window_page_x >= PAGES_PER_SIDE || (uint32_t(p_level_origin.y) & remainder_mask) + window_page_y >= PAGES_PER_SIDE) {
			break;
		}
		const uint32_t mip_x = texel_x >> mip;
		const uint32_t mip_y = texel_y >> mip;
		const uint32_t entry = p_table[entry_index(p_map, mip, mip_x >> PAGE_SIZE_SHIFT, mip_y >> PAGE_SIZE_SHIFT)];
		// Skip pages marked ENTRY_SCROLLED (wrapped unrendered clipmap slots or cleared dirty pages
		// whose rasterization was deferred/overflowed): fall back to a coarser mip or clipmap level.
		if ((entry & (ENTRY_ALLOCATED | ENTRY_SCROLLED)) == ENTRY_ALLOCATED) {
			result.texel_x = (entry_page_x(entry) << PAGE_SIZE_SHIFT) | (mip_x & (PAGE_SIZE - 1));
			result.texel_y = (entry_page_y(entry) << PAGE_SIZE_SHIFT) | (mip_y & (PAGE_SIZE - 1));
			result.mip = mip;
			result.entry = entry;
			result.valid = true;
			return result;
		}
	}
	return result;
}

String RendererVirtualShadowMapStorage::get_glsl_defines() {
	String defines;
	defines += "\n#define VSM_PAGE_SIZE_SHIFT " + itos(PAGE_SIZE_SHIFT) + "u\n";
	defines += "#define VSM_PAGE_SIZE " + itos(PAGE_SIZE) + "u\n";
	defines += "#define VSM_VIRTUAL_SIZE " + itos(VIRTUAL_SIZE) + "u\n";
	defines += "#define VSM_PAGES_PER_SIDE " + itos(PAGES_PER_SIDE) + "u\n";
	defines += "#define VSM_MIP_COUNT " + itos(MIP_COUNT) + "u\n";
	defines += "#define VSM_ENTRIES_PER_MAP " + itos(ENTRIES_PER_MAP) + "u\n";
	defines += "#define VSM_DIRTY_MASK_WORDS_PER_MAP " + itos(DIRTY_MASK_WORDS_PER_MAP) + "u\n";
	defines += "#define VSM_ENTRY_PAGE_BITS " + itos(ENTRY_PAGE_BITS) + "u\n";
	defines += "#define VSM_ENTRY_PAGE_MASK " + itos(ENTRY_PAGE_MASK) + "u\n";
	defines += "#define VSM_ENTRY_ALLOCATED " + itos(ENTRY_ALLOCATED) + "u\n";
	defines += "#define VSM_ENTRY_REQUESTED " + itos(ENTRY_REQUESTED) + "u\n";
	defines += "#define VSM_ENTRY_DIRTY_STATIC " + itos(ENTRY_DIRTY_STATIC) + "u\n";
	defines += "#define VSM_ENTRY_DIRTY_DYNAMIC " + itos(ENTRY_DIRTY_DYNAMIC) + "u\n";
	defines += "#define VSM_ENTRY_COARSE " + itos(ENTRY_COARSE) + "u\n";
	defines += "#define VSM_ENTRY_UNCACHED " + itos(ENTRY_UNCACHED) + "u\n";
	defines += "#define VSM_ENTRY_SCROLLED " + itos(ENTRY_SCROLLED) + "u\n";
	defines += "#define VSM_ENTRY_OVERFLOW " + itos(ENTRY_OVERFLOW) + "u\n";
	defines += "#define VSM_MAP_NONE " + itos(MAP_NONE) + "u\n";
	defines += "#define VSM_LIGHT_FLAGS_KIND_MASK " + itos(LIGHT_FLAGS_KIND_MASK) + "u\n";
	defines += "#define VSM_LIGHT_FLAGS_COUNT_SHIFT " + itos(LIGHT_FLAGS_COUNT_SHIFT) + "u\n";
	defines += "#define VSM_LIGHT_FLAGS_COUNT_MASK " + itos(LIGHT_FLAGS_COUNT_MASK) + "u\n";
	defines += "#define VSM_MAP_KIND_DIRECTIONAL " + itos(MAP_KIND_DIRECTIONAL) + "u\n";
	defines += "#define VSM_MAP_KIND_SPOT " + itos(MAP_KIND_SPOT) + "u\n";
	defines += "#define VSM_MAP_KIND_OMNI " + itos(MAP_KIND_OMNI) + "u\n";
	defines += "#define VSM_MAP_KIND_AREA " + itos(MAP_KIND_AREA) + "u\n";
	// GodotNext: vsm_page_marking (#219).
	defines += "#define VSM_MAP_KIND_NONE " + itos(MAP_KIND_MAX) + "u\n";
	defines += "#define VSM_ENTRY_DIRTY_MASK " + itos(ENTRY_DIRTY_MASK) + "u\n";
	defines += "#define VSM_ENTRY_FLAGS_MASK " + itos(ENTRY_FLAGS_MASK) + "u\n";
	defines += "#define VSM_COARSE_FIRST_MIP " + itos(COARSE_FIRST_MIP) + "u\n";
	defines += "#define VSM_OVERFLOW_MAX_BIAS " + itos(OVERFLOW_MAX_BIAS) + "u\n";
	defines += "#define VSM_OVERFLOW_DECAY_FRAMES " + itos(OVERFLOW_DECAY_FRAMES) + "u\n";
	defines += "#define VSM_OVERFLOW_BIAS_RAISED " + itos(OVERFLOW_BIAS_RAISED) + "u\n";
	defines += "#define VSM_OVERFLOW_BIAS_MARKED_SHIFT " + itos(OVERFLOW_BIAS_MARKED_SHIFT) + "u\n";
	defines += "#define VSM_BUCKET_COUNT " + itos(BUCKET_COUNT) + "u\n";
	defines += "#define VSM_BUCKET_NONE " + itos(BUCKET_NONE) + "u\n";
	defines += "#define VSM_MAX_DIRECTIONAL_LIGHTS " + itos(MAX_DIRECTIONAL_LIGHTS) + "u\n";
	defines += "#define VSM_CLIPMAP_TEXEL0_EXPONENT (" + itos(CLIPMAP_TEXEL0_EXPONENT) + ")\n";
	defines += "#define VSM_CLIPMAP_RESIDENT_MIP " + itos(CLIPMAP_RESIDENT_MIP) + "u\n";
	defines += "#define VSM_CLIPMAP_BAND_PAGES " + itos(CLIPMAP_BAND_PAGES) + "u\n";
	const char *state_names[] = { "REQUESTS", "REQUESTS_DROPPED", "AVAILABLE", "CURSOR", "OVERFLOW", "NEW", "KEPT", "EVICTED", "ORPHANED", "STOLEN", "DIRTY", "DIRTY_DIRECTIONAL", "COARSE", "CACHED", "MAX_MAP_REQUESTS", "BIASED_MAPS", "RESIDENT", "RESIDENT_OVERFLOW", "SINK", "DIRTY_STATIC", "DIRTY_DYNAMIC", "DEFERRED_STATIC", "INVALIDATED_STATIC", "INVALIDATED_DYNAMIC", "DIRTY_MAPS_DIRECTIONAL", "DIRTY_MAPS_LOCAL", "FORCED", "DEFER_WAITING", "DEFER_EXEMPT" };
	static_assert(sizeof(state_names) / sizeof(state_names[0]) == STATE_DEFER_EXEMPT + 1, "One name per per-view counter.");
	for (uint32_t i = 0; i < sizeof(state_names) / sizeof(state_names[0]); i++) {
		defines += "#define VSM_STATE_" + String(state_names[i]) + " " + itos(i) + "u\n";
	}
	defines += "#define VSM_STATE_TOTAL_OVERFLOW " + itos(STATE_TOTAL_OVERFLOW) + "u\n";
	defines += "#define VSM_STATE_OVERFLOW_VIEWS " + itos(STATE_OVERFLOW_VIEWS) + "u\n";
	defines += "#define VSM_STATE_TOTAL_DROPPED " + itos(STATE_TOTAL_DROPPED) + "u\n";
	defines += "#define VSM_STATE_VIEWS " + itos(STATE_VIEWS) + "u\n";
	defines += "#define VSM_STATE_BIAS_FRAME " + itos(STATE_BIAS_FRAME) + "u\n";
	defines += "#define VSM_STATE_TOTAL_RESIDENT_OVERFLOW " + itos(STATE_TOTAL_RESIDENT_OVERFLOW) + "u\n";
	// GodotNext: vsm_caching (#212).
	defines += "#define VSM_STATE_TOTAL_DIRTY_STATIC " + itos(STATE_TOTAL_DIRTY_STATIC) + "u\n";
	defines += "#define VSM_STATE_TOTAL_DIRTY_DYNAMIC " + itos(STATE_TOTAL_DIRTY_DYNAMIC) + "u\n";
	defines += "#define VSM_STATE_TOTAL_DEFERRED_STATIC " + itos(STATE_TOTAL_DEFERRED_STATIC) + "u\n";
	defines += "#define VSM_STATE_TOTAL_INVALIDATED_STATIC " + itos(STATE_TOTAL_INVALIDATED_STATIC) + "u\n";
	defines += "#define VSM_STATE_TOTAL_INVALIDATED_DYNAMIC " + itos(STATE_TOTAL_INVALIDATED_DYNAMIC) + "u\n";
	defines += "#define VSM_STATE_TOTAL_RESTORED " + itos(STATE_TOTAL_RESTORED) + "u\n";
	defines += "#define VSM_STATE_BUCKETS " + itos(STATE_BUCKETS) + "u\n";
	defines += "#define VSM_STATE_BUCKET_OFFSETS " + itos(STATE_BUCKET_OFFSETS) + "u\n";
	defines += "#define VSM_STATE_BUCKET_CURSORS " + itos(STATE_BUCKET_CURSORS) + "u\n";
	defines += "#define VSM_DEFER_BUCKET_COUNT " + itos(DEFER_BUCKET_COUNT) + "u\n";
	defines += "#define VSM_DEFER_SKIPPED " + itos(DEFER_SKIPPED) + "u\n";
	defines += "#define VSM_DEFER_COST_UNITS " + itos(DEFER_COST_UNITS) + "u\n";
	defines += "#define VSM_DEFER_COST_BUDGET " + itos(DEFER_COST_BUDGET) + "u\n";
	defines += "#define VSM_DEFER_NEW_PAGE_CLUSTERS " + itos(DEFER_NEW_PAGE_CLUSTERS) + "u\n";
	defines += "#define VSM_PAGE_NEW " + itos(PAGE_NEW) + "u\n";
	defines += "#define VSM_SAVED_PAGES " + itos(SAVED_PAGES) + "u\n";
	defines += "#define VSM_POOL_LAYERS " + itos(POOL_LAYERS) + "u\n";
	defines += "#define VSM_PAGE_FLAG_HAS_DYNAMIC_PREV " + itos(PAGE_FLAG_HAS_DYNAMIC_PREV) + "u\n";
	defines += "#define VSM_PAGE_FLAG_HAS_DYNAMIC_CURR " + itos(PAGE_FLAG_HAS_DYNAMIC_CURR) + "u\n";
	defines += "#define VSM_PAGE_DEFER_SHIFT " + itos(PAGE_DEFER_SHIFT) + "u\n";
	defines += "#define VSM_PAGE_DEFER_MASK " + itos(PAGE_DEFER_MASK) + "u\n";
	defines += "#define VSM_PAGE_ERROR_SHIFT " + itos(PAGE_ERROR_SHIFT) + "u\n";
	defines += "#define VSM_PAGE_ERROR_MASK " + itos(PAGE_ERROR_MASK) + "u\n";
	defines += "#define VSM_PAGE_FLAG_ERROR_REFRESH " + itos(PAGE_FLAG_ERROR_REFRESH) + "u\n";
	defines += "#define VSM_PAGE_REFRESH_FRAMES " + itos(PAGE_REFRESH_FRAMES) + "u\n";
	defines += "#define VSM_PAGE_FLAG_LIGHT_CHANGED " + itos(PAGE_FLAG_LIGHT_CHANGED) + "u\n";
	defines += "#define VSM_PAGE_FLAG_RESTORED_STATIC " + itos(PAGE_FLAG_RESTORED_STATIC) + "u\n";
	defines += "#define VSM_PAGE_FLAG_RESTORED_DYNAMIC " + itos(PAGE_FLAG_RESTORED_DYNAMIC) + "u\n";
	defines += "#define VSM_PAGE_MISSED_SHIFT " + itos(PAGE_MISSED_SHIFT) + "u\n";
	defines += "#define VSM_PAGE_MISSED_MASK " + itos(PAGE_MISSED_MASK) + "u\n";
	defines += "#define VSM_RECORD_COST_MASK " + itos(RECORD_COST_MASK) + "u\n";
	defines += "#define VSM_RECORD_DYNAMIC_SHOWN " + itos(RECORD_DYNAMIC_SHOWN) + "u\n";
	defines += "#define VSM_RECORD_LIGHT_CHANGED " + itos(RECORD_LIGHT_CHANGED) + "u\n";
	defines += "#define VSM_STATE_DEFER_BUCKETS " + itos(STATE_DEFER_BUCKETS) + "u\n";
	defines += "#define VSM_STATE_DEFER_ALLOW " + itos(STATE_DEFER_ALLOW) + "u\n";
	defines += "#define VSM_STATE_DEFER_USED " + itos(STATE_DEFER_USED) + "u\n";
	const char *map_state_names[] = { "REQUESTS", "DIRTY_COUNT", "DIRTY_OFFSET", "DIRTY_CURSOR", "BIAS", "CULL_MASK", "DIRTY_MAPS" };
	static_assert(sizeof(map_state_names) / sizeof(map_state_names[0]) == MAP_STATE_REGIONS, "One name per map state region.");
	for (uint32_t i = 0; i < MAP_STATE_REGIONS; i++) {
		defines += "#define VSM_MAP_STATE_" + String(map_state_names[i]) + " " + itos(i) + "u\n";
	}
	defines += "#define VSM_INDIRECT_DIRECTIONAL " + itos(INDIRECT_DIRECTIONAL) + "u\n";
	defines += "#define VSM_INDIRECT_LOCAL " + itos(INDIRECT_LOCAL) + "u\n";
	defines += "#define VSM_INDIRECT_ALL " + itos(INDIRECT_ALL) + "u\n";
	defines += "#define VSM_INDIRECT_REQUESTS " + itos(INDIRECT_REQUESTS) + "u\n";
	// GodotNext: vsm_projection (#222).
	defines += "#define VSM_LIGHT_FLAGS_SAMPLE " + itos(LIGHT_FLAGS_SAMPLE) + "u\n";
	// GodotNext: vsm_local_lights (#216).
	defines += "#define VSM_LIGHT_FLAGS_DISTANT_COARSE " + itos(LIGHT_FLAGS_DISTANT_COARSE) + "u\n";
	defines += "#define VSM_LIGHT_FLAGS_RES_BIAS_SHIFT " + itos(LIGHT_FLAGS_RES_BIAS_SHIFT) + "u\n";
	defines += "#define VSM_LIGHT_FLAGS_RES_BIAS_MASK " + itos(LIGHT_FLAGS_RES_BIAS_MASK) + "u\n";
	// GodotNext: df_shadows (#214).
	defines += "#define VSM_LIGHT_FLAGS_DF_SAMPLE " + itos(LIGHT_FLAGS_DF_SAMPLE) + "u\n";
	defines += "#define VSM_LIGHT_FLAGS_DF_FULL " + itos(LIGHT_FLAGS_DF_FULL) + "u\n";
	defines += "#define VSM_LIGHT_FLAGS_DF_LAYER_SHIFT " + itos(LIGHT_FLAGS_DF_LAYER_SHIFT) + "u\n";
	defines += "#define VSM_LIGHT_FLAGS_DF_LAYER_MASK " + itos(LIGHT_FLAGS_DF_LAYER_MASK) + "u\n";
	defines += "#define VSM_DF_MAX_LIGHTS " + itos(DF_MAX_LIGHTS_PER_VIEW) + "u\n";
	defines += "#define VSM_DF_BLEND_BAND_FRACTION " + vformat("%.6f", DF_BLEND_BAND_FRACTION) + "\n";
	defines += "#define VSM_DF_DETAIL_METERS " + vformat("%.6f", DF_DETAIL_METERS) + "\n";
	defines += "#define VSM_CLIPMAP_LEVEL0_EXTENT " + vformat("%.6f", CLIPMAP_LEVEL0_EXTENT) + "\n";
	defines += "#define VSM_SMRT_MAX_RAYS " + itos(SMRT_MAX_RAYS) + "u\n";
	defines += "#define VSM_SMRT_MAX_STEPS " + itos(SMRT_MAX_STEPS) + "u\n";
	defines += "#define VSM_SMRT_MAX_TEXELS " + vformat("%.6f", SMRT_MAX_TEXELS) + "\n";
	defines += "#define VSM_SMRT_FIRST_STEP_TEXELS " + vformat("%.6f", SMRT_FIRST_STEP_TEXELS) + "\n";
	defines += "#define VSM_SMRT_NORMAL_BIAS_TEXELS " + vformat("%.6f", SMRT_NORMAL_BIAS_TEXELS) + "\n";
	defines += "#define VSM_SMRT_DIRECTIONAL_NORMAL_BIAS_TEXELS " + vformat("%.6f", SMRT_DIRECTIONAL_NORMAL_BIAS_TEXELS) + "\n";
	defines += "#define VSM_SMRT_DEPTH_BIAS_TEXELS " + vformat("%.6f", SMRT_DEPTH_BIAS_TEXELS) + "\n";
	defines += "#define VSM_SMRT_DIRECTIONAL_MAX_SLOPE " + vformat("%.6f", SMRT_DIRECTIONAL_MAX_SLOPE) + "\n";
	defines += "#define VSM_SMRT_FACET_JITTER_TEXELS " + vformat("%.6f", SMRT_FACET_JITTER_TEXELS) + "\n";
	defines += "#define VSM_SMRT_FACET_NORMAL_BIAS_SCALE " + vformat("%.6f", SMRT_FACET_NORMAL_BIAS_SCALE) + "\n";
	defines += "#define VSM_SMRT_FACET_NDL_MIN " + vformat("%.6f", SMRT_FACET_NDL_MIN) + "\n";
	defines += "#define VSM_SMRT_FACET_NDL_MAX " + vformat("%.6f", SMRT_FACET_NDL_MAX) + "\n";
	defines += "#define VSM_SMRT_FACET_DARK_NDL " + vformat("%.6f", SMRT_FACET_DARK_NDL) + "\n";
	defines += "#define VSM_SMRT_FACET_LIT_NDL " + vformat("%.6f", SMRT_FACET_LIT_NDL) + "\n";
	defines += "#define VSM_SMRT_FACET_FINE_NDL " + vformat("%.6f", SMRT_FACET_FINE_NDL) + "\n";
	defines += "#define VSM_SMRT_FACET_INWARD_TEXELS " + vformat("%.6f", SMRT_FACET_INWARD_TEXELS) + "\n";
	defines += "#define VSM_SMRT_FACET_LINE_MISS " + vformat("%.6f", SMRT_FACET_LINE_MISS) + "\n";
	defines += "#define VSM_SMRT_FACET_FACING_COS " + vformat("%.6f", SMRT_FACET_FACING_COS) + "\n";
	defines += "#define VSM_SMRT_FACET_EDGE_COS " + vformat("%.6f", SMRT_FACET_EDGE_COS) + "\n";
	defines += "#define VSM_SMRT_FACET_NORMAL_TEXELS " + vformat("%.6f", SMRT_FACET_NORMAL_TEXELS) + "\n";
	defines += "#define VSM_SMRT_FACET_NORMAL_MAX_PIXELS " + vformat("%.6f", SMRT_FACET_NORMAL_MAX_PIXELS) + "\n";
	defines += "#define VSM_SCREEN_TRACE_VIEW_HEIGHT " + vformat("%.6f", SCREEN_TRACE_VIEW_HEIGHT) + "\n";
	defines += "#define VSM_SMRT_LOCAL_MAX_REACH " + vformat("%.6f", SMRT_LOCAL_MAX_REACH) + "\n";
	defines += "#define VSM_SMRT_LOCAL_MAX_TAN_ANGLE " + vformat("%.6f", SMRT_LOCAL_MAX_TAN_ANGLE) + "\n";
	defines += "#define VSM_PREFILTERED_DISTANT_LEVELS " + itos(PREFILTERED_DISTANT_LEVELS) + "u\n";
	defines += "#define VSM_PREFILTERED_DISTANT_TAPS " + itos(PREFILTERED_DISTANT_TAPS) + "u\n";
	defines += "#define VSM_PREFILTERED_DISTANT_MIN_VARIANCE_TEXELS " + vformat("%.6f", PREFILTERED_DISTANT_MIN_VARIANCE_TEXELS) + "\n";
	defines += "#define VSM_PREFILTERED_DISTANT_BLEED " + vformat("%.6f", PREFILTERED_DISTANT_BLEED) + "\n";
	// GodotNext: vsm_fog_translucency (#215).
	defines += "#define VSM_COARSE_MISS_FOG_TOTAL " + itos(COARSE_MISS_FOG_TOTAL) + "u\n";
	defines += "#define VSM_COARSE_MISS_TRANSLUCENT_TOTAL " + itos(COARSE_MISS_TRANSLUCENT_TOTAL) + "u\n";
	defines += "#define VSM_COARSE_MISS_FOG_VIEW " + itos(COARSE_MISS_FOG_VIEW) + "u\n";
	defines += "#define VSM_COARSE_MISS_TRANSLUCENT_VIEW " + itos(COARSE_MISS_TRANSLUCENT_VIEW) + "u\n";
	defines += "#define VSM_COARSE_MISS_SINK " + itos(COARSE_MISS_SINK) + "u\n";
	return defines;
}

/* POOL */

bool RendererVirtualShadowMapStorage::pool_create(uint32_t p_page_count) {
	ERR_FAIL_COND_V_MSG(p_page_count == 0 || p_page_count > POOL_MAX_PAGES, false, vformat("A virtual shadow map pool holds 1 to %d pages.", POOL_MAX_PAGES));
	if (p_page_count == pool_pages) {
		return true;
	}
	if (!_pool_resize(p_page_count)) {
		// The hook keeps the previous pool on failure, so pool_pages still describes it.
		return false;
	}
	pool_pages = p_page_count;
	pool_reallocations++;
	return true;
}

void RendererVirtualShadowMapStorage::pool_free() {
	if (pool_pages == 0) {
		return;
	}
	_pool_resize(0);
	pool_pages = 0;
}

/* MAPS */

uint32_t RendererVirtualShadowMapStorage::_range_take(uint32_t p_count) {
	for (uint32_t i = 0; i < free_ranges.size(); i++) {
		FreeRange &range = free_ranges[i];
		if (range.count < p_count) {
			continue;
		}
		const uint32_t first = range.first;
		range.first += p_count;
		range.count -= p_count;
		if (range.count == 0) {
			free_ranges.remove_at(i);
		}
		return first;
	}
	return MAP_NONE;
}

void RendererVirtualShadowMapStorage::_range_give(uint32_t p_first, uint32_t p_count) {
	if (p_count == 0) {
		return;
	}
	uint32_t index = 0;
	while (index < free_ranges.size() && free_ranges[index].first < p_first) {
		index++;
	}
	DEV_ASSERT(index == 0 || free_ranges[index - 1].first + free_ranges[index - 1].count <= p_first);
	DEV_ASSERT(index == free_ranges.size() || p_first + p_count <= free_ranges[index].first);
	const bool joins_previous = index > 0 && free_ranges[index - 1].first + free_ranges[index - 1].count == p_first;
	const bool joins_next = index < free_ranges.size() && p_first + p_count == free_ranges[index].first;
	if (joins_previous && joins_next) {
		free_ranges[index - 1].count += p_count + free_ranges[index].count;
		free_ranges.remove_at(index);
	} else if (joins_previous) {
		free_ranges[index - 1].count += p_count;
	} else if (joins_next) {
		free_ranges[index].first = p_first;
		free_ranges[index].count += p_count;
	} else {
		FreeRange range;
		range.first = p_first;
		range.count = p_count;
		free_ranges.insert(index, range);
	}
}

bool RendererVirtualShadowMapStorage::_evict_least_recently_used() {
	const RID *oldest = nullptr;
	uint64_t oldest_frame = 0;
	for (const KeyValue<RID, LightMaps> &E : light_maps) {
		const uint64_t used = E.value.last_used_frame;
		if (used + MAP_EVICT_AFTER_FRAMES > frame) {
			continue; // Used in this frame or the one before: a view may still read its maps.
		}
		if (oldest == nullptr || used < oldest_frame) {
			oldest = &E.key;
			oldest_frame = used;
		}
	}
	if (oldest == nullptr) {
		return false;
	}
	const MapRange *range = map_get(*oldest);
	ERR_FAIL_NULL_V(range, false);
	evicted_lights++;
	evicted_maps += range->count;
	map_free(*oldest);
	return true;
}

uint32_t RendererVirtualShadowMapStorage::map_allocate(RID p_light_instance, MapKind p_kind, uint32_t p_levels) {
	ERR_FAIL_COND_V(p_light_instance.is_null(), MAP_NONE);
	ERR_FAIL_UNSIGNED_INDEX_V(uint32_t(p_kind), uint32_t(MAP_KIND_MAX), MAP_NONE);
	const uint32_t count = map_kind_map_count(p_kind, p_levels);

	LightMaps *existing = light_maps.getptr(p_light_instance);
	if (existing != nullptr) {
		if (existing->range.kind == p_kind && existing->range.count == count) {
			existing->last_used_frame = frame;
			return existing->range.first;
		}
		map_free(p_light_instance);
	}

	uint32_t first = _range_take(count);
	// Stale lights make room before the table grows, least recently used first. Freed maps need not
	// be contiguous with each other, so the request is retried after each one.
	while (first == MAP_NONE && _evict_least_recently_used()) {
		first = _range_take(count);
	}
	if (first == MAP_NONE) {
		// Grow the table so that the request fits at its end, joining a free range that ends there.
		uint32_t tail_free = 0;
		if (!free_ranges.is_empty()) {
			const FreeRange &last = free_ranges[free_ranges.size() - 1];
			if (last.first + last.count == table_capacity) {
				tail_free = last.count;
			}
		}
		const uint32_t needed = table_capacity + count - tail_free;
		uint32_t new_capacity = table_capacity;
		while (new_capacity < needed) {
			new_capacity += TABLE_GROWTH_MAPS;
		}
		if (new_capacity > TABLE_MAX_MAPS || !_table_resize(table_capacity, new_capacity)) {
			failed_allocations++;
			return MAP_NONE;
		}
		_range_give(table_capacity, new_capacity - table_capacity);
		table_capacity = new_capacity;
		first = _range_take(count);
		ERR_FAIL_COND_V(first == MAP_NONE, MAP_NONE);
	}

	LightMaps maps;
	maps.range.first = first;
	maps.range.count = count;
	maps.range.kind = p_kind;
	maps.last_used_frame = frame;
	light_maps.insert(p_light_instance, maps);
	allocated_maps += count;
	map_allocations++;
	return first;
}

void RendererVirtualShadowMapStorage::map_free(RID p_light_instance) {
	LightMaps *maps = light_maps.getptr(p_light_instance);
	if (maps == nullptr) {
		return;
	}
	const MapRange range = maps->range;
	light_maps.erase(p_light_instance);
	_table_clear(range.first, range.count);
	_range_give(range.first, range.count);
	allocated_maps -= range.count;
}

const RendererVirtualShadowMapStorage::MapRange *RendererVirtualShadowMapStorage::map_get(RID p_light_instance) const {
	const LightMaps *maps = light_maps.getptr(p_light_instance);
	return maps != nullptr ? &maps->range : nullptr;
}

const RendererVirtualShadowMapStorage::MapRange *RendererVirtualShadowMapStorage::map_touch(RID p_light_instance) {
	LightMaps *maps = light_maps.getptr(p_light_instance);
	if (maps == nullptr) {
		return nullptr;
	}
	maps->last_used_frame = frame;
	return &maps->range;
}

bool RendererVirtualShadowMapStorage::can_allocate_maps(uint32_t p_maps) const {
	if (p_maps == 0) {
		return true;
	}
	if (p_maps > TABLE_MAX_MAPS) {
		return false;
	}
	for (const FreeRange &range : free_ranges) {
		if (range.count >= p_maps) {
			return true;
		}
	}
	uint32_t tail_free = 0;
	if (!free_ranges.is_empty()) {
		const FreeRange &last = free_ranges[free_ranges.size() - 1];
		if (last.first + last.count == table_capacity) {
			tail_free = last.count;
		}
	}
	const uint32_t needed = table_capacity + p_maps - tail_free;
	if (needed <= TABLE_MAX_MAPS) {
		return true;
	}
	// Simulate coalescing free ranges with stale evictable lights when the table is near TABLE_MAX_MAPS.
	LocalVector<FreeRange> sim(free_ranges);
	for (const KeyValue<RID, LightMaps> &E : light_maps) {
		if (E.value.last_used_frame + MAP_EVICT_AFTER_FRAMES > frame) {
			continue;
		}
		const uint32_t first = E.value.range.first;
		const uint32_t count = E.value.range.count;
		uint32_t idx = 0;
		while (idx < sim.size() && sim[idx].first < first) {
			idx++;
		}
		const bool join_prev = idx > 0 && sim[idx - 1].first + sim[idx - 1].count == first;
		const bool join_next = idx < sim.size() && first + count == sim[idx].first;
		if (join_prev && join_next) {
			sim[idx - 1].count += count + sim[idx].count;
			sim.remove_at(idx);
			if (sim[idx - 1].count >= p_maps) {
				return true;
			}
		} else if (join_prev) {
			sim[idx - 1].count += count;
			if (sim[idx - 1].count >= p_maps) {
				return true;
			}
		} else if (join_next) {
			sim[idx].first = first;
			sim[idx].count += count;
			if (sim[idx].count >= p_maps) {
				return true;
			}
		} else {
			FreeRange r;
			r.first = first;
			r.count = count;
			sim.insert(idx, r);
			if (count >= p_maps) {
				return true;
			}
		}
	}
	if (!sim.is_empty()) {
		const FreeRange &last = sim[sim.size() - 1];
		if (last.first + last.count == table_capacity && table_capacity + p_maps - last.count <= TABLE_MAX_MAPS) {
			return true;
		}
	}
	return false;
}

void RendererVirtualShadowMapStorage::get_free_range(uint32_t p_index, uint32_t &r_first, uint32_t &r_count) const {
	r_first = 0;
	r_count = 0;
	ERR_FAIL_UNSIGNED_INDEX(p_index, free_ranges.size());
	r_first = free_ranges[p_index].first;
	r_count = free_ranges[p_index].count;
}

uint32_t RendererVirtualShadowMapStorage::get_free_map_count() const {
	uint32_t count = 0;
	for (const FreeRange &range : free_ranges) {
		count += range.count;
	}
	return count;
}

uint32_t RendererVirtualShadowMapStorage::directional_update(RID p_light_instance, const Basis &p_light_basis, const Vector3 &p_camera_position, float p_max_distance, bool p_invalidate_on_turn) {
	const uint32_t levels = clipmap_level_count(p_max_distance);
	const uint32_t first = map_allocate(p_light_instance, MAP_KIND_DIRECTIONAL, levels);
	if (first == MAP_NONE) {
		return MAP_NONE;
	}
	LightMaps *maps = light_maps.getptr(p_light_instance);
	ERR_FAIL_NULL_V(maps, MAP_NONE);

	// The light shines along its -Z; its X and Y axes span the plane the clipmap levels lie in.
	const Vector3 axis_x = p_light_basis.get_column(0).normalized();
	const Vector3 axis_y = p_light_basis.get_column(1).normalized();
	const Vector2 center(axis_x.dot(p_camera_position), axis_y.dot(p_camera_position));
	const bool same_plane = maps->origins_valid && maps->axis_x == axis_x && maps->axis_y == axis_y;

	for (uint32_t level = 0; level < levels; level++) {
		const Vector2i origin = clipmap_level_origin(center, level);
		if (maps->origins_valid) {
			if (!same_plane && p_invalidate_on_turn) {
				// GodotNext: vsm_caching (#212). Sun rotation invalidates static layer 0 (and layer 1 where
				// dynamic content existed) so deferred_invalidation_budget can budget static re-renders. The
				// pages that leave the level's window still scroll: their slots now hold other pages, so they
				// are re-rendered at once (ENTRY_SCROLLED is never deferred), and only the pages both windows
				// share may keep their old depth for a few frames.
				const ClipmapScroll scroll = clipmap_scroll(maps->origins[level], origin);
				if (scroll.any) {
					_table_scroll(first + level, scroll);
					scroll_passes++;
				}
				_table_invalidate_map(first + level, ENTRY_DIRTY_STATIC, true);
			} else {
				const ClipmapScroll scroll = same_plane ? clipmap_scroll(maps->origins[level], origin) : clipmap_scroll_all();
				if (scroll.any) {
					_table_scroll(first + level, scroll);
					scroll_passes++;
				}
			}
		}
		maps->origins[level] = origin;
	}
	maps->center = center;
	maps->axis_x = axis_x;
	maps->axis_y = axis_y;
	maps->origins_valid = true;
	return first;
}

Vector2i RendererVirtualShadowMapStorage::get_clipmap_origin(RID p_light_instance, uint32_t p_level) const {
	const LightMaps *maps = light_maps.getptr(p_light_instance);
	ERR_FAIL_NULL_V(maps, Vector2i());
	ERR_FAIL_COND_V(maps->range.kind != MAP_KIND_DIRECTIONAL, Vector2i());
	ERR_FAIL_UNSIGNED_INDEX_V(p_level, maps->range.count, Vector2i());
	return maps->origins[p_level];
}

Vector2 RendererVirtualShadowMapStorage::get_clipmap_center(RID p_light_instance) const {
	const LightMaps *maps = light_maps.getptr(p_light_instance);
	ERR_FAIL_NULL_V(maps, Vector2());
	ERR_FAIL_COND_V(maps->range.kind != MAP_KIND_DIRECTIONAL, Vector2());
	return maps->center;
}

void RendererVirtualShadowMapStorage::free_all() {
	while (!light_maps.is_empty()) {
		map_free(light_maps.begin()->key);
	}
	pool_free();
}

/* PAGE MARKING AND ALLOCATION (#219) */

// GodotNext: vsm_page_marking (#219, plan §21.3 contract S3). CPU models of vsm_mark_inc.glsl,
// vsm_mark_pages.glsl and vsm_allocate_pages.glsl, written in the shaders' operation order.

static_assert(sizeof(RendererVirtualShadowMapStorage::MapData) == 96, "MapData must match VSMMapData in vsm_mark_inc.glsl.");
static_assert(RendererVirtualShadowMapStorage::CLIPMAP_LEVEL0_EXTENT / float(RendererVirtualShadowMapStorage::VIRTUAL_SIZE) == 1.0f / 1024.0f, "A clipmap level 0 texel is 2^CLIPMAP_TEXEL0_EXPONENT meters.");
static_assert(RendererVirtualShadowMapStorage::CLIPMAP_TEXEL0_EXPONENT == -10, "A clipmap level 0 texel is 2^CLIPMAP_TEXEL0_EXPONENT meters.");
static_assert(RendererVirtualShadowMapStorage::cache_frames(RendererVirtualShadowMapStorage::POOL_QUALITY_EPIC) <= RendererVirtualShadowMapStorage::MAX_CACHE_FRAMES, "Every quality's cache frames fit the buckets.");
static_assert(RendererVirtualShadowMapStorage::MAX_CACHE_FRAMES < RendererVirtualShadowMapStorage::BUCKET_COUNT, "Bucket 0 and one bucket per cached age.");
static_assert(RendererVirtualShadowMapStorage::STATE_DIRTY_MAPS_LOCAL < RendererVirtualShadowMapStorage::STATE_VIEW_END, "Per-view counters fit their region.");
static_assert(RendererVirtualShadowMapStorage::STATE_TOTAL_RESTORED < RendererVirtualShadowMapStorage::STATE_BUCKETS, "Totals fit their region.");
static_assert(sizeof(RendererVirtualShadowMapStorage::InvalidationBox) == 48, "InvalidationBox matches VSMInvalidationBox in vsm_invalidate.glsl.");
// A level's window lies within pages [16, 48] of the next level's; the next level's window at the
// resident mip holds pages [0, 64 - (origin mod 2^mip)), so 2^mip - 1 must stay below 16.
static_assert(RendererVirtualShadowMapStorage::CLIPMAP_RESIDENT_MIP < RendererVirtualShadowMapStorage::MIP_COUNT && (1u << RendererVirtualShadowMapStorage::CLIPMAP_RESIDENT_MIP) <= RendererVirtualShadowMapStorage::PAGES_PER_SIDE / 4, "The next level's resident mips always hold the whole finer level.");
// A level's border is at most PAGES_PER_SIDE / 2 - 1 pages from the camera, half as many of the next level's. The next
// level's band starts beyond that at every overflow bias, so a point is in one band at most: two requests, not three.
static_assert(2 * (RendererVirtualShadowMapStorage::PAGES_PER_SIDE / 2 - (1u << RendererVirtualShadowMapStorage::OVERFLOW_MAX_BIAS) - RendererVirtualShadowMapStorage::CLIPMAP_BAND_PAGES) > RendererVirtualShadowMapStorage::PAGES_PER_SIDE / 2 - 1, "A level's band lies before the next level's.");
static_assert((RendererVirtualShadowMapStorage::CLIPMAP_BAND_PAGES & (RendererVirtualShadowMapStorage::CLIPMAP_BAND_PAGES - 1)) == 0 && RendererVirtualShadowMapStorage::CLIPMAP_BAND_PAGES > 0, "Dividing by the band's width is exact, so that the GPU and the CPU model agree.");
static_assert(RendererVirtualShadowMapStorage::OVERFLOW_DECAY_FRAMES < 256 && RendererVirtualShadowMapStorage::OVERFLOW_MAX_BIAS < 256, "The bias state packs both in 8 bits.");
static_assert(RendererVirtualShadowMapStorage::OVERFLOW_BIAS_RAISED == (1u << 16), "The raised bit follows the bias and the decay.");
static_assert(RendererVirtualShadowMapStorage::OVERFLOW_BIAS_RAISED < (1u << RendererVirtualShadowMapStorage::OVERFLOW_BIAS_MARKED_SHIFT), "The marked bias follows the raised bit.");

bool RendererVirtualShadowMapStorage::MapData::operator==(const MapData &p_other) const {
	return memcmp(this, &p_other, sizeof(MapData)) == 0;
}

RendererVirtualShadowMapStorage::MapData RendererVirtualShadowMapStorage::map_data_clipmap(const Basis &p_light_basis, uint32_t p_level, const Vector2i &p_origin, float p_max_distance, const Vector2 *p_center) {
	MapData data;
	// The axes directional_update() centers the levels with.
	const Vector3 axis_x = p_light_basis.get_column(0).normalized();
	const Vector3 axis_y = p_light_basis.get_column(1).normalized();
	const Vector3 axis_z = p_light_basis.get_column(2).normalized();
	// VIRTUAL_SIZE / the level's extent, a power of two: rows of different levels differ by exact
	// powers of two, so a level's texel is level 0's divided by 2^level with no rounding.
	const float scale = std::ldexp(1.0f, -CLIPMAP_TEXEL0_EXPONENT - int32_t(MIN(p_level, CLIPMAP_MAX_LEVELS - 1)));
	const Vector3 axes[3] = { axis_x * scale, axis_y * scale, -axis_z };
	for (int row = 0; row < 3; row++) {
		data.rows[row][0] = float(axes[row].x);
		data.rows[row][1] = float(axes[row].y);
		data.rows[row][2] = float(axes[row].z);
		data.rows[row][3] = 0.0f;
	}
	// The camera in the window (clipmap_level_share()). In doubles: far from the world's origin, the camera's own texel
	// has too many digits for the fraction to fit a float.
	for (int axis = 0; axis < 2; axis++) {
		data.rows[3][axis] = p_center != nullptr ? float(double((*p_center)[axis]) * scale - double(p_origin[axis]) * PAGE_SIZE) : float(VIRTUAL_SIZE / 2 + PAGE_SIZE / 2);
	}
	data.rows[3][3] = 1.0f;
	data.origin[0] = p_origin.x;
	data.origin[1] = p_origin.y;
	data.kind = MAP_KIND_DIRECTIONAL;
	data.texel_scale = 1.0f / scale;
	data.max_distance = p_max_distance;
	data.index = p_level;
	return data;
}

Transform3D RendererVirtualShadowMapStorage::face_camera(MapKind p_kind, uint32_t p_face, const Transform3D &p_light_transform) {
	// Directions and up vectors in the light's space: +X, -X, +Y, -Y, +Z, -Z.
	static const Vector3 forward[6] = { Vector3(1, 0, 0), Vector3(-1, 0, 0), Vector3(0, 1, 0), Vector3(0, -1, 0), Vector3(0, 0, 1), Vector3(0, 0, -1) };
	static const Vector3 up[6] = { Vector3(0, 1, 0), Vector3(0, 1, 0), Vector3(0, 0, -1), Vector3(0, 0, 1), Vector3(0, 1, 0), Vector3(0, 1, 0) };
	static const uint32_t area_faces[5] = { 0, 1, 2, 3, 5 };
	uint32_t direction = 5; // Spot: the light's -Z.
	if (p_kind == MAP_KIND_OMNI) {
		direction = MIN(p_face, 5u);
	} else if (p_kind == MAP_KIND_AREA) {
		direction = area_faces[MIN(p_face, 4u)];
	}
	const Basis local = Basis::looking_at(forward[direction], up[direction]);
	return Transform3D(p_light_transform.basis.orthonormalized() * local, p_light_transform.origin);
}

float RendererVirtualShadowMapStorage::face_fov_degrees(MapKind p_kind, float p_spot_angle) {
	if (p_kind == MAP_KIND_SPOT) {
		// The map's square frustum holds the cone. Cones of 90 degrees or more are clamped.
		return CLAMP(2.0f * p_spot_angle, 1.0f, 179.0f);
	}
	return 90.0f;
}

RendererVirtualShadowMapStorage::MapData RendererVirtualShadowMapStorage::map_data_face(MapKind p_kind, uint32_t p_face, const Transform3D &p_light_transform, float p_range, float p_spot_angle) {
	MapData data;
	const Transform3D camera = face_camera(p_kind, p_face, p_light_transform);
	const float fov = face_fov_degrees(p_kind, p_spot_angle);
	const float range = MAX(p_range, 0.001f);
	const float z_near = CLAMP(range * FACE_NEAR_FRACTION, FACE_NEAR_MIN, MIN(FACE_NEAR_MAX, range * 0.5f));
	Projection projection;
	projection.set_perspective(fov, 1.0, z_near, range, false);
	const Projection clip = projection * Projection(camera.affine_inverse());
	for (int row = 0; row < 4; row++) {
		for (int column = 0; column < 4; column++) {
			data.rows[row][column] = float(clip.columns[column][row]);
		}
	}
	data.kind = p_kind;
	data.texel_scale = float(2.0 * Math::tan(Math::deg_to_rad(double(fov)) * 0.5) / double(VIRTUAL_SIZE));
	data.near_w = z_near;
	data.max_distance = range;
	data.index = p_face;
	return data;
}

float RendererVirtualShadowMapStorage::row_dot(const float p_row[4], const Vector3 &p_point) {
	const float x = float(p_point.x);
	const float y = float(p_point.y);
	const float z = float(p_point.z);
	float sum = p_row[0] * x;
	sum = sum + p_row[1] * y;
	sum = sum + p_row[2] * z;
	return sum + p_row[3];
}

int32_t RendererVirtualShadowMapStorage::float_exponent(float p_value) {
	uint32_t bits = 0;
	memcpy(&bits, &p_value, sizeof(uint32_t));
	const int32_t exponent = int32_t((bits >> 23) & 0xFFu);
	return exponent == 0 ? -127 : exponent - 127;
}

uint32_t RendererVirtualShadowMapStorage::face_mip(float p_texel0, float p_footprint) {
	uint32_t mip = 0;
	while (mip + 1 < MIP_COUNT && p_texel0 * float(1u << (mip + 1)) <= p_footprint) {
		mip++;
	}
	return mip;
}

uint32_t RendererVirtualShadowMapStorage::biased_mip(int32_t p_mip, int32_t p_bias) {
	return uint32_t(CLAMP(p_mip + p_bias, 0, int32_t(MIP_COUNT) - 1));
}

bool RendererVirtualShadowMapStorage::face_texel(const MapData &p_map, const Vector3 &p_world, float &r_w, uint32_t &r_texel_x, uint32_t &r_texel_y) {
	const float x = row_dot(p_map.rows[0], p_world);
	const float y = row_dot(p_map.rows[1], p_world);
	const float w = row_dot(p_map.rows[3], p_world);
	r_w = w;
	r_texel_x = 0;
	r_texel_y = 0;
	if (!(w > p_map.near_w) || std::fabs(x) > w || std::fabs(y) > w) {
		return false;
	}
	const float u = x / w * 0.5f + 0.5f;
	const float v = y / w * 0.5f + 0.5f;
	r_texel_x = MIN(uint32_t(CLAMP(u, 0.0f, 1.0f) * float(VIRTUAL_SIZE)), VIRTUAL_SIZE - 1);
	r_texel_y = MIN(uint32_t(CLAMP(v, 0.0f, 1.0f) * float(VIRTUAL_SIZE)), VIRTUAL_SIZE - 1);
	return true;
}

Vector2i RendererVirtualShadowMapStorage::clipmap_texel0(const MapData &p_level0, const Vector3 &p_world) {
	// Clamped to +-2^30 texels (1,048 km at level 0), so the integers and the shifts stay in range.
	const float limit = 1073741824.0f;
	const float x = CLAMP(std::floor(row_dot(p_level0.rows[0], p_world)), -limit, limit);
	const float y = CLAMP(std::floor(row_dot(p_level0.rows[1], p_world)), -limit, limit);
	return Vector2i(int32_t(x), int32_t(y));
}

bool RendererVirtualShadowMapStorage::clipmap_in_window(const Vector2i &p_origin, const Vector2i &p_level_texel, uint32_t p_mip) {
	for (int axis = 0; axis < 2; axis++) {
		const int64_t rel = int64_t(p_level_texel[axis]) - int64_t(p_origin[axis]) * int64_t(PAGE_SIZE);
		if (rel < 0 || rel >= int64_t(VIRTUAL_SIZE)) {
			return false;
		}
		const uint32_t offset = (uint32_t(p_origin[axis]) & ((1u << p_mip) - 1u)) + (uint32_t(rel) >> PAGE_SIZE_SHIFT);
		if (offset >= PAGES_PER_SIDE) {
			return false;
		}
	}
	return true;
}

Vector2i RendererVirtualShadowMapStorage::clipmap_page(const Vector2i &p_level_texel, uint32_t p_mip) {
	const uint32_t x = uint32_t(p_level_texel.x) & (VIRTUAL_SIZE - 1);
	const uint32_t y = uint32_t(p_level_texel.y) & (VIRTUAL_SIZE - 1);
	return Vector2i(int32_t((x >> p_mip) >> PAGE_SIZE_SHIFT), int32_t((y >> p_mip) >> PAGE_SIZE_SHIFT));
}

int32_t RendererVirtualShadowMapStorage::clipmap_level_mip(float p_footprint, int32_t p_bias) {
	return float_exponent(p_footprint) - CLIPMAP_TEXEL0_EXPONENT + p_bias;
}

Vector2i RendererVirtualShadowMapStorage::clipmap_level_texel(const Vector2i &p_texel0, uint32_t p_level) {
	return Vector2i(_floor_shift(p_texel0.x, p_level), _floor_shift(p_texel0.y, p_level));
}

bool RendererVirtualShadowMapStorage::light_reaches(const MarkLight &p_light, const Vector3 &p_rel) {
	const float rx = float(p_rel.x);
	const float ry = float(p_rel.y);
	const float rz = float(p_rel.z);
	float d2 = rx * rx;
	d2 = d2 + ry * ry;
	d2 = d2 + rz * rz;
	if (!((d2 * p_light.inv_radius) * p_light.inv_radius < 1.0f)) {
		return false;
	}
	if (p_light.kind == MAP_KIND_OMNI) {
		return true;
	}
	float c = rx * float(p_light.direction.x);
	c = c + ry * float(p_light.direction.y);
	c = c + rz * float(p_light.direction.z);
	if (p_light.kind == MAP_KIND_AREA) {
		return c > 0.0f; // The front hemisphere.
	}
	// Spot: the angle to the axis is below the spot angle: c / |rel| > cos(angle).
	const float limit = (p_light.cos_angle * p_light.cos_angle) * d2;
	if (p_light.cos_angle >= 0.0f) {
		return c > 0.0f && c * c > limit;
	}
	return c > 0.0f || c * c < limit;
}

bool RendererVirtualShadowMapStorage::light_reaches_cell(const MarkLight &p_light, const Vector3 &p_rel, float p_cell_size, bool &r_all_faces) {
	const float rx = float(p_rel.x);
	const float ry = float(p_rel.y);
	const float rz = float(p_rel.z);
	float d2 = rx * rx;
	d2 = d2 + ry * ry;
	d2 = d2 + rz * rz;
	r_all_faces = d2 < p_cell_size * p_cell_size;
	// |rel| < range + cell size, without a division: |rel| / range < 1 + cell size / range.
	const float reach = 1.0f + p_cell_size * p_light.inv_radius;
	return (d2 * p_light.inv_radius) * p_light.inv_radius < reach * reach;
}

// Records one sample of SampleCheck: the request's entry p_index and what its lookup found.
static void _sample_record(RendererVirtualShadowMapStorage::SampleCheck *r_sample, uint32_t p_index, const RendererVirtualShadowMapStorage::LookupResult &p_result) {
	r_sample->sampled++;
	if (!p_result.valid) {
		r_sample->unmapped++;
	} else if (!(r_sample->table[p_index] & RendererVirtualShadowMapStorage::ENTRY_ALLOCATED)) {
		r_sample->fallback++;
	}
}

// Whether SampleCheck looks up the request p_index (the GPU made it too).
static bool _sample_confirmed(RendererVirtualShadowMapStorage::SampleCheck *r_sample, uint32_t p_index) {
	if (r_sample->requested != nullptr && !(r_sample->requested[p_index] & RendererVirtualShadowMapStorage::ENTRY_REQUESTED)) {
		r_sample->unconfirmed++;
		return false;
	}
	return true;
}

RendererVirtualShadowMapStorage::LookupResult RendererVirtualShadowMapStorage::clipmap_sample(const uint32_t *p_table, uint32_t p_table_maps, const MapData *p_maps, uint32_t p_first, uint32_t p_count, const Vector2i &p_texel0, uint32_t p_level, uint32_t p_mip) {
	for (uint32_t level = p_level; level < p_count; level++) {
		const uint32_t map = p_first + level;
		if (map >= p_table_maps) {
			break;
		}
		const uint32_t mip = uint32_t(MAX(int32_t(p_mip) - int32_t(level - p_level), 0));
		const Vector2i origin(p_maps[map].origin[0], p_maps[map].origin[1]);
		const LookupResult result = lookup_clipmap(p_table, p_table_maps, map, origin, clipmap_level_texel(p_texel0, level), mip, true);
		if (result.valid) {
			return result;
		}
	}
	return LookupResult();
}

// The entry clipmap_coarse_sample() tries first for p_texel0, or UINT32_MAX outside the clipmap.
static uint32_t _clipmap_coarse_entry(const RendererVirtualShadowMapStorage::MapData *p_maps, uint32_t p_table_maps, uint32_t p_first, uint32_t p_count, const Vector2i &p_texel0) {
	using VSM = RendererVirtualShadowMapStorage;
	for (uint32_t level = 0; level < p_count; level++) {
		const uint32_t map = p_first + level;
		if (map >= p_table_maps) {
			break;
		}
		const Vector2i origin(p_maps[map].origin[0], p_maps[map].origin[1]);
		const Vector2i level_texel = VSM::clipmap_level_texel(p_texel0, level);
		if (VSM::clipmap_in_window(origin, level_texel, VSM::CLIPMAP_RESIDENT_MIP)) {
			const Vector2i page = VSM::clipmap_page(level_texel, VSM::CLIPMAP_RESIDENT_MIP);
			return VSM::entry_index(map, VSM::CLIPMAP_RESIDENT_MIP, uint32_t(page.x), uint32_t(page.y));
		}
	}
	if (p_count > 0 && p_first + p_count - 1 < p_table_maps) {
		const uint32_t last = p_count - 1;
		const uint32_t map = p_first + last;
		const Vector2i origin(p_maps[map].origin[0], p_maps[map].origin[1]);
		const Vector2i level_texel = VSM::clipmap_level_texel(p_texel0, last);
		if (VSM::clipmap_in_window(origin, level_texel, 0)) {
			uint32_t resident = 0;
			while (resident + 1 < VSM::CLIPMAP_RESIDENT_MIP && VSM::clipmap_in_window(origin, level_texel, resident + 1)) {
				resident++;
			}
			const Vector2i page = VSM::clipmap_page(level_texel, resident);
			return VSM::entry_index(map, resident, uint32_t(page.x), uint32_t(page.y));
		}
	}
	return UINT32_MAX;
}

RendererVirtualShadowMapStorage::LookupResult RendererVirtualShadowMapStorage::clipmap_coarse_sample_level(const uint32_t *p_table, uint32_t p_table_maps, const MapData *p_maps, uint32_t p_first, uint32_t p_count, const Vector2i &p_texel0, uint32_t &r_level, bool &r_in_domain) {
	r_level = 0;
	r_in_domain = false;
	for (uint32_t level = 0; level < p_count; level++) {
		const uint32_t map = p_first + level;
		if (map >= p_table_maps) {
			break;
		}
		const Vector2i origin(p_maps[map].origin[0], p_maps[map].origin[1]);
		const Vector2i level_texel = clipmap_level_texel(p_texel0, level);
		if (clipmap_in_window(origin, level_texel, 0)) {
			r_in_domain = true;
		}
		const LookupResult result = lookup_clipmap(p_table, p_table_maps, map, origin, level_texel, CLIPMAP_RESIDENT_MIP, true);
		if (result.valid) {
			r_level = level;
			return result;
		}
	}
	if (p_count > 0 && p_first + p_count - 1 < p_table_maps) {
		const uint32_t last = p_count - 1;
		const uint32_t map = p_first + last;
		const Vector2i origin(p_maps[map].origin[0], p_maps[map].origin[1]);
		const Vector2i level_texel = clipmap_level_texel(p_texel0, last);
		if (clipmap_in_window(origin, level_texel, 0) && !clipmap_in_window(origin, level_texel, CLIPMAP_RESIDENT_MIP)) {
			r_in_domain = true;
			uint32_t resident = 0;
			while (resident + 1 < CLIPMAP_RESIDENT_MIP && clipmap_in_window(origin, level_texel, resident + 1)) {
				resident++;
			}
			r_level = last;
			return lookup_clipmap(p_table, p_table_maps, map, origin, level_texel, resident, false);
		}
	}
	return LookupResult();
}

RendererVirtualShadowMapStorage::LookupResult RendererVirtualShadowMapStorage::clipmap_coarse_sample(const uint32_t *p_table, uint32_t p_table_maps, const MapData *p_maps, uint32_t p_first, uint32_t p_count, const Vector2i &p_texel0) {
	uint32_t level = 0;
	bool in_domain = false;
	return clipmap_coarse_sample_level(p_table, p_table_maps, p_maps, p_first, p_count, p_texel0, level, in_domain);
}

void RendererVirtualShadowMapStorage::mark_resident(const MapData *p_maps, uint32_t p_table_maps, uint32_t p_map_base, uint32_t p_light_flags, LocalVector<uint64_t> &r_requests) {
	const uint32_t count = (p_light_flags >> LIGHT_FLAGS_COUNT_SHIFT) & LIGHT_FLAGS_COUNT_MASK;
	if (MapKind(p_light_flags & LIGHT_FLAGS_KIND_MASK) == MAP_KIND_DIRECTIONAL) {
		const uint32_t first = light_map(p_map_base, p_light_flags, 0);
		if (first >= p_table_maps || p_maps[first].kind != MAP_KIND_DIRECTIONAL) {
			return;
		}
		for (uint32_t level = 0; level < count; level++) {
			const uint32_t map = first + level;
			if (map >= p_table_maps) {
				break;
			}
			for (uint32_t mip = CLIPMAP_RESIDENT_MIP; mip < MIP_COUNT; mip++) {
				const uint32_t pages = PAGES_PER_SIDE >> mip;
				for (uint32_t y = 0; y < pages; y++) {
					for (uint32_t x = 0; x < pages; x++) {
						r_requests.push_back(uint64_t(entry_index(map, mip, x, y)) | REQUEST_COARSE);
					}
				}
			}
		}
		return;
	}
	for (uint32_t face = 0; face < count; face++) {
		const uint32_t map = light_map(p_map_base, p_light_flags, face);
		if (map >= p_table_maps || p_maps[map].kind == MAP_KIND_MAX || p_maps[map].kind == MAP_KIND_DIRECTIONAL) {
			continue;
		}
		r_requests.push_back(uint64_t(entry_index(map, MIP_COUNT - 1, 0, 0)) | REQUEST_COARSE);
	}
}

void RendererVirtualShadowMapStorage::mark_local_point(const MapData *p_maps, uint32_t p_table_maps, const uint32_t *p_map_bias, const MarkLight &p_light, const Vector3 &p_world, float p_footprint, int32_t p_lod_bias, bool p_coarse, bool p_all_faces, LocalVector<uint64_t> &r_requests, SampleCheck *r_sample) {
	const uint32_t count = (p_light.flags >> LIGHT_FLAGS_COUNT_SHIFT) & LIGHT_FLAGS_COUNT_MASK;
	for (uint32_t face = 0; face < count; face++) {
		const uint32_t map = light_map(p_light.map_base, p_light.flags, face);
		if (map >= p_table_maps) {
			continue;
		}
		const MapData &data = p_maps[map];
		if (data.kind == MAP_KIND_MAX || data.kind == MAP_KIND_DIRECTIONAL) {
			continue;
		}
		float w = 0.0f;
		uint32_t texel_x = 0;
		uint32_t texel_y = 0;
		const bool inside = face_texel(data, p_world, w, texel_x, texel_y);
		if (p_coarse) {
			if (!inside && !p_all_faces) {
				continue;
			}
			for (uint32_t mip = COARSE_FIRST_MIP; mip < MIP_COUNT; mip++) {
				const uint32_t pages = PAGES_PER_SIDE >> mip;
				if (inside) {
					r_requests.push_back(uint64_t(entry_index(map, mip, (texel_x >> mip) >> PAGE_SIZE_SHIFT, (texel_y >> mip) >> PAGE_SIZE_SHIFT)) | REQUEST_COARSE);
				} else {
					for (uint32_t y = 0; y < pages; y++) {
						for (uint32_t x = 0; x < pages; x++) {
							r_requests.push_back(uint64_t(entry_index(map, mip, x, y)) | REQUEST_COARSE);
						}
					}
				}
			}
			if (inside && r_sample != nullptr && r_sample->table != nullptr) {
				const uint32_t coarse_index = entry_index(map, COARSE_FIRST_MIP, (texel_x >> COARSE_FIRST_MIP) >> PAGE_SIZE_SHIFT, (texel_y >> COARSE_FIRST_MIP) >> PAGE_SIZE_SHIFT);
				if (_sample_confirmed(r_sample, coarse_index)) {
					const Vector2 uv((float(texel_x) + 0.5f) / float(VIRTUAL_SIZE), (float(texel_y) + 0.5f) / float(VIRTUAL_SIZE));
					_sample_record(r_sample, coarse_index, lookup(r_sample->table, p_table_maps, map, uv, COARSE_FIRST_MIP, true));
				}
			}
			continue;
		}
		if (!inside) {
			continue;
		}
		// GodotNext: vsm_settings_debug (#221) / vsm_local_lights (#216). Plus moving bias, per-light
		// resolution bias and distant-light coarse-only policy.
		int32_t res_int_bias = 0;
		float res_scale = 1.0f;
		resolution_bias_parts(p_light.flags, res_int_bias, res_scale);
		const bool distant_coarse = (p_light.flags & LIGHT_FLAGS_DISTANT_COARSE) != 0u;
		const int32_t bias = p_lod_bias + data.lod_bias + res_int_bias + (p_map_bias != nullptr ? int32_t(overflow_bias(p_map_bias[map])) : 0);
		uint32_t mip = biased_mip(int32_t(face_mip(w * data.texel_scale, p_footprint * res_scale)), bias);
		if (distant_coarse && mip < COARSE_FIRST_MIP) {
			mip = COARSE_FIRST_MIP;
		}
		const uint32_t index = entry_index(map, mip, (texel_x >> mip) >> PAGE_SIZE_SHIFT, (texel_y >> mip) >> PAGE_SIZE_SHIFT);
		r_requests.push_back(uint64_t(index) | (distant_coarse ? REQUEST_COARSE : 0u));
		if (r_sample != nullptr && r_sample->table != nullptr && _sample_confirmed(r_sample, index)) {
			// The texel's center: lookup() lands on the same texel.
			const Vector2 uv((float(texel_x) + 0.5f) / float(VIRTUAL_SIZE), (float(texel_y) + 0.5f) / float(VIRTUAL_SIZE));
			_sample_record(r_sample, index, lookup(r_sample->table, p_table_maps, map, uv, mip, true));
		}
	}
}

void RendererVirtualShadowMapStorage::mark_directional_point(const MapData *p_maps, uint32_t p_table_maps, const uint32_t *p_map_bias, uint32_t p_map_base, uint32_t p_light_flags, const Vector3 &p_world, float p_footprint, int32_t p_lod_bias, bool p_coarse, LocalVector<uint64_t> &r_requests, SampleCheck *r_sample) {
	const uint32_t count = (p_light_flags >> LIGHT_FLAGS_COUNT_SHIFT) & LIGHT_FLAGS_COUNT_MASK;
	const uint32_t first = light_map(p_map_base, p_light_flags, 0);
	if (first >= p_table_maps || p_maps[first].kind != MAP_KIND_DIRECTIONAL) {
		return;
	}
	const Vector2i texel0 = clipmap_texel0(p_maps[first], p_world);
	if (p_coarse) {
		// Each coarse mip (down to CLIPMAP_RESIDENT_MIP) in the finest level whose window holds the point
		// at that mip, plus the coarsest in-window mip (< CLIPMAP_RESIDENT_MIP) in the last level's far strip.
		for (uint32_t mip = CLIPMAP_RESIDENT_MIP; mip < MIP_COUNT; mip++) {
			for (uint32_t level = 0; level < count; level++) {
				const uint32_t map = first + level;
				if (map >= p_table_maps) {
					break;
				}
				const Vector2i origin(p_maps[map].origin[0], p_maps[map].origin[1]);
				const Vector2i level_texel = clipmap_level_texel(texel0, level);
				if (clipmap_in_window(origin, level_texel, mip)) {
					const Vector2i page = clipmap_page(level_texel, mip);
					r_requests.push_back(uint64_t(entry_index(map, mip, uint32_t(page.x), uint32_t(page.y))) | REQUEST_COARSE);
					break;
				}
			}
		}
		if (count > 0 && first + count - 1 < p_table_maps) {
			const uint32_t last = count - 1;
			const uint32_t last_map = first + last;
			const Vector2i origin(p_maps[last_map].origin[0], p_maps[last_map].origin[1]);
			const Vector2i level_texel = clipmap_level_texel(texel0, last);
			if (clipmap_in_window(origin, level_texel, 0) && !clipmap_in_window(origin, level_texel, CLIPMAP_RESIDENT_MIP)) {
				uint32_t resident = 0;
				while (resident + 1 < CLIPMAP_RESIDENT_MIP && clipmap_in_window(origin, level_texel, resident + 1)) {
					resident++;
				}
				const Vector2i page = clipmap_page(level_texel, resident);
				r_requests.push_back(uint64_t(entry_index(last_map, resident, uint32_t(page.x), uint32_t(page.y))) | REQUEST_COARSE);
			}
		}
		if (r_sample != nullptr && r_sample->table != nullptr) {
			const uint32_t coarse_index = _clipmap_coarse_entry(p_maps, p_table_maps, first, count, texel0);
			if (coarse_index != UINT32_MAX && _sample_confirmed(r_sample, coarse_index)) {
				_sample_record(r_sample, coarse_index, clipmap_coarse_sample(r_sample->table, p_table_maps, p_maps, first, count, texel0));
			}
		}
		return;
	}
	// The finest level that holds the point; level + mip as the footprint asks, then the map's overflow
	// bias. A page outside that mip's window goes to the next level. So does a point past the level's border, and one in
	// the band before it requests the page of both levels (clipmap_level_share()).
	// GodotNext: vsm_settings_debug (#221) / vsm_local_lights (#216). Plus the light's moving bias (held by
	// level 0) and per-light resolution bias.
	int32_t res_int_bias = 0;
	float res_scale = 1.0f;
	resolution_bias_parts(p_light_flags, res_int_bias, res_scale);
	const int32_t level_mip = clipmap_level_mip(p_footprint * res_scale, p_lod_bias + p_maps[first].lod_bias + res_int_bias);
	for (uint32_t level = 0; level < count; level++) {
		const uint32_t map = first + level;
		if (map >= p_table_maps) {
			break;
		}
		const Vector2i origin(p_maps[map].origin[0], p_maps[map].origin[1]);
		const Vector2i level_texel = clipmap_level_texel(texel0, level);
		if (!clipmap_in_window(origin, level_texel, 0)) {
			continue;
		}
		uint32_t mip = biased_mip(level_mip - int32_t(level), 0);
		if (p_map_bias != nullptr) {
			mip = MIN(mip + overflow_bias(p_map_bias[map]), MIP_COUNT - 1);
		}
		if (level + 1 == count) {
			while (mip > 0 && !clipmap_in_window(origin, level_texel, mip)) {
				mip--;
			}
		} else if (!clipmap_in_window(origin, level_texel, mip)) {
			continue;
		}
		const float share = level + 1 < count && level_mip <= int32_t(level) ? clipmap_level_share(p_maps[map], level_texel, mip) : 1.0f;
		if (!(share > 0.0f)) {
			continue;
		}
		const Vector2i page = clipmap_page(level_texel, mip);
		const uint32_t index = entry_index(map, mip, uint32_t(page.x), uint32_t(page.y));
		// The last level's far edge: outside its resident mips' window, and no coarser level holds it.
		// The page at the coarsest mip whose window holds the point is requested ahead of the fine
		// requests, so the sample always finds a page.
		const bool far_resident = level + 1 == count && !clipmap_in_window(origin, level_texel, CLIPMAP_RESIDENT_MIP);
		uint32_t resident = mip;
		if (far_resident) {
			while (resident + 1 < CLIPMAP_RESIDENT_MIP && clipmap_in_window(origin, level_texel, resident + 1)) {
				resident++;
			}
		}
		r_requests.push_back(uint64_t(index) | (far_resident && resident == mip ? REQUEST_COARSE : 0u));
		if (far_resident && resident != mip) {
			const Vector2i resident_page = clipmap_page(level_texel, resident);
			r_requests.push_back(uint64_t(entry_index(map, resident, uint32_t(resident_page.x), uint32_t(resident_page.y))) | REQUEST_COARSE);
		}
		if (r_sample != nullptr && r_sample->table != nullptr && _sample_confirmed(r_sample, index)) {
			_sample_record(r_sample, index, clipmap_sample(r_sample->table, p_table_maps, p_maps, first, count, texel0, level, mip));
		}
		if (share >= 1.0f) {
			return;
		}
	}
}

void RendererVirtualShadowMapStorage::mark_local_box(const MapData *p_maps, uint32_t p_table_maps, const MarkLight &p_light, const Vector3 &p_light_world, const AABB &p_box, LocalVector<uint64_t> &r_requests, SampleCheck *r_sample) {
	if (!(p_light.inv_radius > 0.0f)) {
		return;
	}
	// The light's sphere must touch the box.
	const float radius = 1.0f / p_light.inv_radius;
	const Vector3 box_min = p_box.position;
	const Vector3 box_max = p_box.position + p_box.size;
	float d2 = 0.0f;
	for (int axis = 0; axis < 3; axis++) {
		const float below = float(box_min[axis]) - float(p_light_world[axis]);
		const float above = float(p_light_world[axis]) - float(box_max[axis]);
		const float excess = MAX(MAX(below, above), 0.0f);
		d2 = d2 + excess * excess;
	}
	if (d2 > radius * radius) {
		return;
	}
	Vector3 corners[9];
	for (int i = 0; i < 8; i++) {
		corners[i] = Vector3((i & 1) ? box_max.x : box_min.x, (i & 2) ? box_max.y : box_min.y, (i & 4) ? box_max.z : box_min.z);
	}
	corners[8] = (box_min + box_max) * 0.5f;
	const uint32_t count = (p_light.flags >> LIGHT_FLAGS_COUNT_SHIFT) & LIGHT_FLAGS_COUNT_MASK;
	for (uint32_t face = 0; face < count; face++) {
		const uint32_t map = light_map(p_light.map_base, p_light.flags, face);
		if (map >= p_table_maps) {
			continue;
		}
		const MapData &data = p_maps[map];
		if (data.kind == MAP_KIND_MAX || data.kind == MAP_KIND_DIRECTIONAL) {
			continue;
		}
		// Clip-space planes w - x, w + x, w - y, w + y and w - near: skip the face when every corner is
		// outside one of them; take every coarse page when the near plane cuts the box.
		uint32_t outside[5] = { 0, 0, 0, 0, 0 };
		float u_min = 1.0f;
		float u_max = 0.0f;
		float v_min = 1.0f;
		float v_max = 0.0f;
		bool cut = false;
		for (int i = 0; i < 8; i++) {
			const float x = row_dot(data.rows[0], corners[i]);
			const float y = row_dot(data.rows[1], corners[i]);
			const float w = row_dot(data.rows[3], corners[i]);
			outside[0] += (w - x < 0.0f) ? 1 : 0;
			outside[1] += (w + x < 0.0f) ? 1 : 0;
			outside[2] += (w - y < 0.0f) ? 1 : 0;
			outside[3] += (w + y < 0.0f) ? 1 : 0;
			outside[4] += (w - data.near_w < 0.0f) ? 1 : 0;
			if (!(w > data.near_w)) {
				cut = true;
				continue;
			}
			const float u = x / w * 0.5f + 0.5f;
			const float v = y / w * 0.5f + 0.5f;
			u_min = MIN(u_min, u);
			u_max = MAX(u_max, u);
			v_min = MIN(v_min, v);
			v_max = MAX(v_max, v);
		}
		if (outside[0] == 8 || outside[1] == 8 || outside[2] == 8 || outside[3] == 8 || outside[4] == 8) {
			continue;
		}
		uint32_t tx0 = 0;
		uint32_t ty0 = 0;
		uint32_t tx1 = VIRTUAL_SIZE - 1;
		uint32_t ty1 = VIRTUAL_SIZE - 1;
		if (!cut) {
			tx0 = MIN(uint32_t(CLAMP(u_min, 0.0f, 1.0f) * float(VIRTUAL_SIZE)), VIRTUAL_SIZE - 1);
			ty0 = MIN(uint32_t(CLAMP(v_min, 0.0f, 1.0f) * float(VIRTUAL_SIZE)), VIRTUAL_SIZE - 1);
			tx1 = MIN(uint32_t(CLAMP(u_max, 0.0f, 1.0f) * float(VIRTUAL_SIZE)), VIRTUAL_SIZE - 1);
			ty1 = MIN(uint32_t(CLAMP(v_max, 0.0f, 1.0f) * float(VIRTUAL_SIZE)), VIRTUAL_SIZE - 1);
		}
		for (uint32_t mip = COARSE_FIRST_MIP; mip < MIP_COUNT; mip++) {
			const uint32_t shift = mip + PAGE_SIZE_SHIFT;
			for (uint32_t y = ty0 >> shift; y <= (ty1 >> shift); y++) {
				for (uint32_t x = tx0 >> shift; x <= (tx1 >> shift); x++) {
					r_requests.push_back(uint64_t(entry_index(map, mip, x, y)) | REQUEST_COARSE);
				}
			}
		}
		if (r_sample != nullptr && r_sample->table != nullptr) {
			for (int i = 0; i < 9; i++) {
				float w = 0.0f;
				uint32_t tx = 0;
				uint32_t ty = 0;
				if (!face_texel(data, corners[i], w, tx, ty)) {
					continue;
				}
				const uint32_t coarse_index = entry_index(map, COARSE_FIRST_MIP, (tx >> COARSE_FIRST_MIP) >> PAGE_SIZE_SHIFT, (ty >> COARSE_FIRST_MIP) >> PAGE_SIZE_SHIFT);
				if (_sample_confirmed(r_sample, coarse_index)) {
					const Vector2 uv((float(tx) + 0.5f) / float(VIRTUAL_SIZE), (float(ty) + 0.5f) / float(VIRTUAL_SIZE));
					_sample_record(r_sample, coarse_index, lookup(r_sample->table, p_table_maps, map, uv, COARSE_FIRST_MIP, true));
				}
			}
		}
	}
}

void RendererVirtualShadowMapStorage::mark_directional_box(const MapData *p_maps, uint32_t p_table_maps, uint32_t p_map_base, uint32_t p_light_flags, const AABB &p_box, LocalVector<uint64_t> &r_requests, SampleCheck *r_sample) {
	const uint32_t count = (p_light_flags >> LIGHT_FLAGS_COUNT_SHIFT) & LIGHT_FLAGS_COUNT_MASK;
	const uint32_t first = light_map(p_map_base, p_light_flags, 0);
	if (first >= p_table_maps || p_maps[first].kind != MAP_KIND_DIRECTIONAL) {
		return;
	}
	const Vector3 box_min = p_box.position;
	const Vector3 box_max = p_box.position + p_box.size;
	Vector3 sample_points[9];
	Vector2i texel_min(INT32_MAX, INT32_MAX);
	Vector2i texel_max(INT32_MIN, INT32_MIN);
	for (int i = 0; i < 8; i++) {
		const Vector3 corner((i & 1) ? box_max.x : box_min.x, (i & 2) ? box_max.y : box_min.y, (i & 4) ? box_max.z : box_min.z);
		sample_points[i] = corner;
		const Vector2i texel = clipmap_texel0(p_maps[first], corner);
		texel_min = Vector2i(MIN(texel_min.x, texel.x), MIN(texel_min.y, texel.y));
		texel_max = Vector2i(MAX(texel_max.x, texel.x), MAX(texel_max.y, texel.y));
	}
	sample_points[8] = (box_min + box_max) * 0.5f;
	for (uint32_t level = 0; level < count; level++) {
		const uint32_t map = first + level;
		if (map >= p_table_maps) {
			break;
		}
		const Vector2i origin(p_maps[map].origin[0], p_maps[map].origin[1]);
		const Vector2i level_min = clipmap_level_texel(texel_min, level);
		const Vector2i level_max = clipmap_level_texel(texel_max, level);
		const uint32_t first_mip = level + 1 == count ? 0 : CLIPMAP_RESIDENT_MIP;
		for (uint32_t mip = first_mip; mip < MIP_COUNT; mip++) {
			// The level texels the lookup reads at this mip: [origin * PAGE_SIZE, mip window end).
			int64_t lo[2];
			int64_t hi[2];
			bool empty = false;
			for (int axis = 0; axis < 2; axis++) {
				const int64_t window_start = int64_t(_floor_shift(origin[axis], mip)) * (int64_t(PAGE_SIZE) << mip);
				lo[axis] = MAX(int64_t(level_min[axis]), int64_t(origin[axis]) * int64_t(PAGE_SIZE));
				hi[axis] = MIN(int64_t(level_max[axis]), window_start + int64_t(VIRTUAL_SIZE) - 1);
				empty = empty || lo[axis] > hi[axis];
			}
			if (empty) {
				continue;
			}
			const uint32_t shift = mip + PAGE_SIZE_SHIFT;
			const uint32_t mask = (PAGES_PER_SIDE >> mip) - 1;
			const int32_t next_end_x = _floor_shift(origin.x, mip + 1) * 2 + int32_t(PAGES_PER_SIDE >> mip);
			const int32_t next_end_y = _floor_shift(origin.y, mip + 1) * 2 + int32_t(PAGES_PER_SIDE >> mip);
			for (int32_t y = _floor_shift(int32_t(lo[1]), shift); y <= _floor_shift(int32_t(hi[1]), shift); y++) {
				for (int32_t x = _floor_shift(int32_t(lo[0]), shift); x <= _floor_shift(int32_t(hi[0]), shift); x++) {
					if (mip >= CLIPMAP_RESIDENT_MIP || x >= next_end_x || y >= next_end_y) {
						r_requests.push_back(uint64_t(entry_index(map, mip, uint32_t(x) & mask, uint32_t(y) & mask)) | REQUEST_COARSE);
					}
				}
			}
		}
	}
	if (r_sample != nullptr && r_sample->table != nullptr) {
		for (int i = 0; i < 9; i++) {
			const Vector2i point_texel0 = clipmap_texel0(p_maps[first], sample_points[i]);
			const uint32_t coarse_index = _clipmap_coarse_entry(p_maps, p_table_maps, first, count, point_texel0);
			if (coarse_index != UINT32_MAX && _sample_confirmed(r_sample, coarse_index)) {
				_sample_record(r_sample, coarse_index, clipmap_coarse_sample(r_sample->table, p_table_maps, p_maps, first, count, point_texel0));
			}
		}
	}
}

RendererVirtualShadowMapStorage::PageUpdate RendererVirtualShadowMapStorage::page_update(const PageRecord &p_page, uint32_t p_page_index, uint32_t p_grid_width, const uint32_t *p_table, uint64_t p_table_entries, uint32_t p_frame, uint32_t p_cache_frames, uint32_t &r_bucket) {
	r_bucket = 0;
	if (p_page.owner == 0) {
		return PAGE_UPDATE_FREE;
	}
	const uint64_t index = p_page.owner - 1;
	const uint32_t entry = index < p_table_entries ? p_table[index] : 0u;
	if (!(entry & ENTRY_ALLOCATED) || p_grid_width == 0 || entry_page_x(entry) != p_page_index % p_grid_width || entry_page_y(entry) != p_page_index / p_grid_width) {
		return PAGE_UPDATE_ORPHANED;
	}
	if (entry & ENTRY_REQUESTED) {
		r_bucket = BUCKET_NONE;
		return PAGE_UPDATE_KEPT;
	}
	const uint32_t age = p_frame - p_page.last_used;
	// GodotNext: vsm_caching (#212). Evict unrequested pages whose static layer is dirty so pool slots
	// return to the free list; keep unrequested pages that only carry ENTRY_DIRTY_DYNAMIC.
	if (age >= p_cache_frames || (entry & (ENTRY_SCROLLED | ENTRY_DIRTY_STATIC)) != 0u) {
		return PAGE_UPDATE_EVICTED;
	}
	// Cached: the least recently used first; a page requested earlier in this frame is not reused.
	r_bucket = age != 0 ? p_cache_frames - age : BUCKET_NONE;
	return PAGE_UPDATE_CACHED;
}

RendererVirtualShadowMapStorage::AllocationCounts RendererVirtualShadowMapStorage::allocate_model(uint32_t *r_table, uint64_t p_table_entries, PageRecord *r_pages, uint32_t p_pool_pages, uint32_t p_grid_width, const uint32_t *p_requests, uint32_t p_request_count, uint32_t p_frame, uint32_t p_cache_frames, uint32_t p_resident_count, uint32_t p_deferred_budget, const uint32_t *p_page_coverage, uint32_t p_error_level) {
	AllocationCounts counts;
	ERR_FAIL_COND_V(p_grid_width == 0 || p_cache_frames == 0 || p_cache_frames > MAX_CACHE_FRAMES, counts);
	// Update: orphaned pages, pages dropped after cache_frames frames or scrolled, the rest by bucket.
	uint32_t bucket_counts[BUCKET_COUNT] = {};
	for (uint32_t p = 0; p < p_pool_pages; p++) {
		PageRecord &page = r_pages[p];
		uint32_t bucket = BUCKET_NONE;
		switch (page_update(page, p, p_grid_width, r_table, p_table_entries, p_frame, p_cache_frames, bucket)) {
			case PAGE_UPDATE_FREE:
				page.pad = 0;
				break;
			case PAGE_UPDATE_KEPT:
				page.last_used = p_frame;
				if (((page.pad & PAGE_ERROR_MASK) >> PAGE_ERROR_SHIFT) > p_error_level && (r_table[page.owner - 1] & ENTRY_DIRTY_STATIC) == 0u && page_refresh_due(p, p_frame)) {
					r_table[page.owner - 1] |= ENTRY_DIRTY_STATIC;
					page.pad |= PAGE_FLAG_ERROR_REFRESH;
				}
				break;
			case PAGE_UPDATE_CACHED:
				counts.cached++;
				if ((page.pad & PAGE_FLAG_HAS_DYNAMIC_CURR) != 0u) {
					page.pad = (page.pad & (PAGE_ERROR_MASK | PAGE_FLAG_RESTORED_DYNAMIC | PAGE_MISSED_MASK)) | PAGE_FLAG_HAS_DYNAMIC_PREV;
				}
				break;
			case PAGE_UPDATE_EVICTED:
				r_table[page.owner - 1] = 0;
				page.owner = 0;
				page.pad = 0;
				counts.evicted++;
				break;
			case PAGE_UPDATE_ORPHANED:
				page.owner = 0;
				page.pad = 0;
				counts.orphaned++;
				break;
		}
		page.bucket = bucket;
		if (bucket != BUCKET_NONE) {
			bucket_counts[bucket]++;
		}
	}
	// The free list: free pages first, then cached pages, least recently used first.
	uint32_t offsets[BUCKET_COUNT] = {};
	for (uint32_t b = 0; b < BUCKET_COUNT; b++) {
		offsets[b] = counts.available;
		counts.available += bucket_counts[b];
	}
	LocalVector<uint32_t> free_list;
	free_list.resize(counts.available);
	for (uint32_t p = 0; p < p_pool_pages; p++) {
		if (r_pages[p].bucket != BUCKET_NONE) {
			free_list[offsets[r_pages[p].bucket]++] = p;
		}
	}
	// Assign: the always-resident requests (the list's first p_resident_count) first, then the other
	// coarse requests, then the rest.
	struct DeferCandidate {
		uint32_t index = 0;
		uint32_t page = 0;
		uint32_t bucket = 0;
		uint32_t wait = 0;
	};
	LocalVector<DeferCandidate> defer_candidates;
	const uint32_t error_bits = p_error_level << PAGE_ERROR_SHIFT;
	uint32_t defer_bucket_counts[DEFER_BUCKET_COUNT] = {};
	uint32_t exempt = 0;
	uint32_t cursor = 0;
	for (uint32_t phase = 0; phase < 3; phase++) {
		for (uint32_t i = 0; i < p_request_count; i++) {
			const uint32_t index = p_requests[i];
			ERR_CONTINUE(uint64_t(index) >= p_table_entries);
			uint32_t entry = r_table[index];
			const bool coarse = (entry & ENTRY_COARSE) != 0;
			const uint32_t request_phase = i < p_resident_count ? 0 : (coarse ? 1 : 2);
			if (request_phase != phase) {
				continue;
			}
			counts.coarse += coarse ? 1 : 0;
			if (entry & ENTRY_ALLOCATED) {
				counts.kept++;
				const bool forced_dirty = (entry & (ENTRY_SCROLLED | ENTRY_UNCACHED)) != 0u;
				if (forced_dirty) {
					entry |= ENTRY_DIRTY_MASK;
					r_table[index] = entry;
					counts.forced++;
				}
				if ((entry & ENTRY_DIRTY_STATIC) != 0u) {
					const uint32_t p = entry_page_y(entry) * p_grid_width + entry_page_x(entry);
					if (p < p_pool_pages) {
						const uint32_t wait = (r_pages[p].pad & PAGE_DEFER_MASK) >> PAGE_DEFER_SHIFT;
						r_pages[p].pad &= ~PAGE_DEFER_MASK;
						if (p_deferred_budget > 0u && !forced_dirty && defer_exempt(entry, r_pages[p].pad)) {
							exempt++;
						} else if (p_deferred_budget > 0u && !forced_dirty) {
							const uint32_t coverage = coverage_bucket(p_page_coverage != nullptr ? p_page_coverage[p] : 0u);
							const uint32_t b = MIN(coverage + wait, DEFER_BUCKET_COUNT - 1u);
							r_pages[p].bucket = b;
							defer_bucket_counts[b]++;
							defer_candidates.push_back({ index, p, b, wait });
							continue;
						}
						r_pages[p].pad = (r_pages[p].pad & ~(PAGE_ERROR_MASK | PAGE_FLAG_ERROR_REFRESH)) | error_bits;
					}
				}
				if (entry & ENTRY_DIRTY_MASK) {
					counts.dirty++;
					if (entry & ENTRY_DIRTY_STATIC) {
						counts.dirty_static++;
					}
					if (entry & ENTRY_DIRTY_DYNAMIC) {
						counts.dirty_dynamic++;
					}
				}
				continue;
			}
			const uint32_t slot = cursor++;
			if (slot >= counts.available) {
				r_table[index] = entry | ENTRY_OVERFLOW;
				counts.overflow++;
				counts.resident_overflow += phase == 0 ? 1 : 0;
				continue;
			}
			const uint32_t p = free_list[slot];
			if (r_pages[p].owner != 0) {
				r_table[r_pages[p].owner - 1] = 0;
				counts.stolen++;
			}
			r_table[index] = entry_pack(p % p_grid_width, p / p_grid_width, ENTRY_ALLOCATED | ENTRY_REQUESTED | ENTRY_DIRTY_MASK | (entry & (ENTRY_COARSE | ENTRY_UNCACHED)));
			r_pages[p].owner = index + 1;
			r_pages[p].last_used = p_frame;
			r_pages[p].bucket = BUCKET_NONE;
			r_pages[p].pad = error_bits;
			counts.new_pages++;
			counts.dirty++;
			counts.dirty_static++;
			counts.dirty_dynamic++;
		}
	}
	// Repeated residency changes can invalidate the most visible pages every view.
	// Promote each waiting page one coverage bucket per deferral, keeping new and scrolled pages first.
	if (p_deferred_budget > 0u && !defer_candidates.is_empty()) {
		uint32_t allow[DEFER_BUCKET_COUNT] = {};
		uint32_t used[DEFER_BUCKET_COUNT] = {};
		// GodotNext: vsm_scroll_budget. New, forced and exempt pages always render, so they use the budget first and
		// only what they leave goes to kept static pages. A clipmap scroll's burst of new pages then defers
		// the static refreshes (they keep their cached depth) instead of overflowing the NextGeo shadow cull,
		// whose overflow leaves pages partly drawn that shade lit for a frame (MODE_DEFER_SCAN on the GPU).
		uint32_t remaining = p_deferred_budget - MIN(p_deferred_budget, counts.new_pages + counts.forced + exempt);
		for (int32_t b = int32_t(DEFER_BUCKET_COUNT) - 1; b >= 0; b--) {
			const uint32_t c = defer_bucket_counts[b];
			const uint32_t take = MIN(c, remaining);
			allow[b] = take;
			remaining -= take;
			counts.deferred_static += c - take;
		}
		for (const DeferCandidate &cand : defer_candidates) {
			const uint32_t rank = used[cand.bucket]++;
			const uint32_t entry = r_table[cand.index];
			if (rank < allow[cand.bucket]) {
				r_pages[cand.page].bucket = BUCKET_NONE;
				r_pages[cand.page].pad = (r_pages[cand.page].pad & ~(PAGE_ERROR_MASK | PAGE_FLAG_ERROR_REFRESH)) | error_bits;
				counts.dirty++;
				counts.dirty_static++;
				if (entry & ENTRY_DIRTY_DYNAMIC) {
					counts.dirty_dynamic++;
				}
			} else {
				r_pages[cand.page].pad |= MIN(cand.wait + 1u, DEFER_BUCKET_COUNT - 1u) << PAGE_DEFER_SHIFT;
				r_pages[cand.page].bucket = DEFER_SKIPPED;
				if ((r_pages[cand.page].pad & PAGE_FLAG_ERROR_REFRESH) != 0u) {
					r_pages[cand.page].pad &= ~PAGE_FLAG_ERROR_REFRESH;
					r_table[cand.index] &= ~uint32_t(ENTRY_DIRTY_STATIC);
				}
				if (entry & ENTRY_DIRTY_DYNAMIC) {
					counts.dirty++;
					counts.dirty_dynamic++;
				}
			}
		}
	}
	return counts;
}

// GodotNext: vsm_caching (#212, plan §21.3 contract S5).
const char *const RendererVirtualShadowMapStorage::SETTING_DEFERRED_INVALIDATION_BUDGET = "rendering/lights_and_shadows/virtual_shadows/deferred_invalidation_budget";

uint32_t RendererVirtualShadowMapStorage::classify_shadow_cache_dynamic(const CacheClassificationInput &p_input) {
	switch (p_input.mode) {
		case RSE::SHADOW_CACHE_INVALIDATION_STATIC:
		case RSE::SHADOW_CACHE_INVALIDATION_RIGID:
			return 0u;
		case RSE::SHADOW_CACHE_INVALIDATION_ALWAYS:
			return CACHE_DYNAMIC_MODE_ALWAYS;
		case RSE::SHADOW_CACHE_INVALIDATION_AUTO:
		default:
			break;
	}
	uint32_t reasons = 0u;
	if (p_input.last_moved_frame != CACHE_NEVER_MOVED && p_input.frame >= p_input.last_moved_frame && (p_input.frame - p_input.last_moved_frame) < CACHE_MOTION_COOLDOWN_FRAMES) {
		reasons |= CACHE_DYNAMIC_MOVED;
	}
	if (p_input.has_mesh_instance) {
		reasons |= CACHE_DYNAMIC_MESH_INSTANCE;
	}
	if (p_input.has_skeleton) {
		reasons |= CACHE_DYNAMIC_SKELETON;
	}
	if (p_input.is_particles) {
		reasons |= CACHE_DYNAMIC_PARTICLES;
	}
	if (p_input.is_dynamic_multimesh) {
		reasons |= CACHE_DYNAMIC_MULTIMESH;
	}
	if (p_input.has_foliage_wind) {
		reasons |= CACHE_DYNAMIC_FOLIAGE_WIND;
	}
	reasons |= p_input.shader_dynamic_flags & (CACHE_DYNAMIC_VERTEX | CACHE_DYNAMIC_ANIMATED | CACHE_DYNAMIC_MAIN_CAMERA | CACHE_DYNAMIC_VERTEX_TIME | CACHE_DYNAMIC_DEPTH);
	return reasons;
}

uint32_t RendererVirtualShadowMapStorage::coverage_bucket(uint32_t p_pixels) {
	if (p_pixels < 16u) {
		return p_pixels;
	}
	uint32_t msb = 0u;
	uint32_t v = p_pixels;
	while (v >>= 1u) {
		msb++;
	}
	const uint32_t sub = (p_pixels >> (msb - 1u)) & 1u;
	return MIN(16u + (msb - 4u) * 2u + sub, DEFER_BUCKET_COUNT - 1u);
}

static void _invalidate_entry_cpu(uint32_t *r_table, uint32_t p_index, uint32_t p_dirty_flags, RendererVirtualShadowMapStorage::PageRecord *r_pages, uint32_t p_pool_pages, uint32_t p_grid_width, bool p_dynamic_if_used, RendererVirtualShadowMapStorage::InvalidationCounts &r_counts) {
	using VSM = RendererVirtualShadowMapStorage;
	const uint32_t entry = r_table[p_index];
	if ((entry & VSM::ENTRY_ALLOCATED) == 0u) {
		return;
	}
	const uint32_t p = p_grid_width > 0 ? (VSM::entry_page_y(entry) * p_grid_width + VSM::entry_page_x(entry)) : UINT32_MAX;
	uint32_t flags = p_dirty_flags & VSM::ENTRY_DIRTY_MASK;
	if (p_dynamic_if_used && r_pages != nullptr && p < p_pool_pages) {
		r_pages[p].pad |= VSM::PAGE_FLAG_LIGHT_CHANGED; // Only a changed light asks for dynamic_if_used.
		if ((r_pages[p].pad & (VSM::PAGE_FLAG_HAS_DYNAMIC_PREV | VSM::PAGE_FLAG_HAS_DYNAMIC_CURR)) != 0u) {
			flags |= VSM::ENTRY_DIRTY_DYNAMIC;
		}
	}
	if (flags == 0u) {
		return;
	}
	if ((flags & VSM::ENTRY_DIRTY_STATIC) != 0u && (entry & VSM::ENTRY_DIRTY_STATIC) == 0u) {
		r_counts.static_pages++;
	}
	if ((flags & VSM::ENTRY_DIRTY_DYNAMIC) != 0u) {
		if ((entry & VSM::ENTRY_DIRTY_DYNAMIC) == 0u) {
			r_counts.dynamic_pages++;
		}
		if (!p_dynamic_if_used && r_pages != nullptr && p < p_pool_pages) {
			r_pages[p].pad |= VSM::PAGE_FLAG_HAS_DYNAMIC_CURR;
		}
	}
	r_table[p_index] = entry | flags;
}

RendererVirtualShadowMapStorage::InvalidationCounts RendererVirtualShadowMapStorage::invalidate_box_model(uint32_t *r_table, uint32_t p_table_maps, const MapData *p_maps, const uint32_t *p_map_cull_masks, PageRecord *r_pages, uint32_t p_pool_pages, uint32_t p_grid_width, const InvalidationBox &p_box) {
	InvalidationCounts counts;
	ERR_FAIL_NULL_V(r_table, counts);
	ERR_FAIL_NULL_V(p_maps, counts);
	const uint32_t dirty_flags = p_box.dirty_flags & ENTRY_DIRTY_MASK;
	if (dirty_flags == 0u) {
		return counts;
	}
	const Vector3 bmin(p_box.min_pos[0], p_box.min_pos[1], p_box.min_pos[2]);
	const Vector3 bmax(p_box.max_pos[0], p_box.max_pos[1], p_box.max_pos[2]);
	if (!(bmax.x >= bmin.x && bmax.y >= bmin.y && bmax.z >= bmin.z)) {
		return counts;
	}
	Vector3 corners[8];
	for (uint32_t c = 0; c < 8u; c++) {
		corners[c] = Vector3((c & 1u) ? bmax.x : bmin.x, (c & 2u) ? bmax.y : bmin.y, (c & 4u) ? bmax.z : bmin.z);
	}
	for (uint32_t m = 0; m < p_table_maps; m++) {
		const MapData &md = p_maps[m];
		if (md.kind == MAP_KIND_MAX) {
			continue;
		}
		if (p_map_cull_masks != nullptr && (p_map_cull_masks[m] & p_box.layer_mask) == 0u) {
			continue;
		}
		if (md.kind == MAP_KIND_DIRECTIONAL) {
			Vector2i level_min(INT32_MAX, INT32_MAX);
			Vector2i level_max(INT32_MIN, INT32_MIN);
			for (uint32_t c = 0; c < 8u; c++) {
				const float tx = CLAMP(std::floor(row_dot(md.rows[0], corners[c])), -1073741824.0f, 1073741824.0f);
				const float ty = CLAMP(std::floor(row_dot(md.rows[1], corners[c])), -1073741824.0f, 1073741824.0f);
				level_min.x = MIN(level_min.x, int32_t(tx));
				level_min.y = MIN(level_min.y, int32_t(ty));
				level_max.x = MAX(level_max.x, int32_t(tx));
				level_max.y = MAX(level_max.y, int32_t(ty));
			}
			const Vector2i origin(md.origin[0], md.origin[1]);
			for (uint32_t mip = 0; mip < MIP_COUNT; mip++) {
				if (!(md.texel_scale * float(1u << mip) < p_box.texel_limit)) {
					break; // Coarser mips have larger texels.
				}
				int64_t lo[2];
				int64_t hi[2];
				bool empty = false;
				for (int axis = 0; axis < 2; axis++) {
					const int64_t window_start = int64_t(_floor_shift(origin[axis], mip)) * (int64_t(PAGE_SIZE) << mip);
					lo[axis] = MAX(int64_t(level_min[axis]), int64_t(origin[axis]) * int64_t(PAGE_SIZE));
					hi[axis] = MIN(int64_t(level_max[axis]), window_start + int64_t(VIRTUAL_SIZE) - 1);
					empty = empty || lo[axis] > hi[axis];
				}
				if (empty) {
					continue;
				}
				const uint32_t shift = mip + PAGE_SIZE_SHIFT;
				const uint32_t mask = (PAGES_PER_SIDE >> mip) - 1u;
				for (int32_t y = _floor_shift(int32_t(lo[1]), shift); y <= _floor_shift(int32_t(hi[1]), shift); y++) {
					for (int32_t x = _floor_shift(int32_t(lo[0]), shift); x <= _floor_shift(int32_t(hi[0]), shift); x++) {
						const uint32_t idx = entry_index(m, mip, uint32_t(x) & mask, uint32_t(y) & mask);
						_invalidate_entry_cpu(r_table, idx, dirty_flags, r_pages, p_pool_pages, p_grid_width, false, counts);
					}
				}
			}
			continue;
		}
		uint32_t outside[6] = { 0, 0, 0, 0, 0, 0 };
		float u_min = 1.0f;
		float u_max = 0.0f;
		float v_min = 1.0f;
		float v_max = 0.0f;
		bool cut = false;
		for (uint32_t c = 0; c < 8u; c++) {
			const float x = row_dot(md.rows[0], corners[c]);
			const float y = row_dot(md.rows[1], corners[c]);
			const float w = row_dot(md.rows[3], corners[c]);
			outside[0] += (w - x < 0.0f) ? 1u : 0u;
			outside[1] += (w + x < 0.0f) ? 1u : 0u;
			outside[2] += (w - y < 0.0f) ? 1u : 0u;
			outside[3] += (w + y < 0.0f) ? 1u : 0u;
			outside[4] += (w - md.near_w < 0.0f) ? 1u : 0u;
			outside[5] += (w > md.max_distance) ? 1u : 0u;
			if (!(w > md.near_w)) {
				cut = true;
				continue;
			}
			const float u = x / w * 0.5f + 0.5f;
			const float v = y / w * 0.5f + 0.5f;
			u_min = MIN(u_min, u);
			u_max = MAX(u_max, u);
			v_min = MIN(v_min, v);
			v_max = MAX(v_max, v);
		}
		if (outside[0] == 8u || outside[1] == 8u || outside[2] == 8u || outside[3] == 8u || outside[4] == 8u || outside[5] == 8u) {
			continue;
		}
		uint32_t tx0 = 0;
		uint32_t ty0 = 0;
		uint32_t tx1 = VIRTUAL_SIZE - 1u;
		uint32_t ty1 = VIRTUAL_SIZE - 1u;
		if (!cut) {
			tx0 = MIN(uint32_t(CLAMP(u_min, 0.0f, 1.0f) * float(VIRTUAL_SIZE)), VIRTUAL_SIZE - 1u);
			ty0 = MIN(uint32_t(CLAMP(v_min, 0.0f, 1.0f) * float(VIRTUAL_SIZE)), VIRTUAL_SIZE - 1u);
			tx1 = MIN(uint32_t(CLAMP(u_max, 0.0f, 1.0f) * float(VIRTUAL_SIZE)), VIRTUAL_SIZE - 1u);
			ty1 = MIN(uint32_t(CLAMP(v_max, 0.0f, 1.0f) * float(VIRTUAL_SIZE)), VIRTUAL_SIZE - 1u);
		}
		for (uint32_t mip = 0; mip < MIP_COUNT; mip++) {
			const uint32_t shift = mip + PAGE_SIZE_SHIFT;
			for (uint32_t y = ty0 >> shift; y <= (ty1 >> shift); y++) {
				for (uint32_t x = tx0 >> shift; x <= (tx1 >> shift); x++) {
					const uint32_t idx = entry_index(m, mip, x, y);
					_invalidate_entry_cpu(r_table, idx, dirty_flags, r_pages, p_pool_pages, p_grid_width, false, counts);
				}
			}
		}
	}
	return counts;
}

void RendererVirtualShadowMapStorage::prune_map_invalidations(LocalVector<PendingMapInvalidation> &r_pending, uint32_t p_first_map, uint32_t p_map_count) {
	for (uint32_t i = r_pending.size(); i > 0; i--) {
		const uint32_t map = r_pending[i - 1].map;
		if (map >= p_first_map && map - p_first_map < p_map_count) {
			r_pending.remove_at_unordered(i - 1);
		}
	}
}

RendererVirtualShadowMapStorage::InvalidationCounts RendererVirtualShadowMapStorage::invalidate_map_model(uint32_t *r_table, uint32_t p_table_maps, uint32_t p_map, uint32_t p_dirty_flags, PageRecord *r_pages, uint32_t p_pool_pages, uint32_t p_grid_width, bool p_dynamic_if_used) {
	InvalidationCounts counts;
	ERR_FAIL_NULL_V(r_table, counts);
	if (p_map >= p_table_maps) {
		return counts;
	}
	const uint32_t base = p_map * ENTRIES_PER_MAP;
	for (uint32_t local = 0; local < ENTRIES_PER_MAP; local++) {
		_invalidate_entry_cpu(r_table, base + local, p_dirty_flags, r_pages, p_pool_pages, p_grid_width, p_dynamic_if_used, counts);
	}
	return counts;
}

bool RendererVirtualShadowMapStorage::LightProperties::operator==(const LightProperties &p_other) const {
	return transform == p_other.transform && range == p_other.range && spot_angle == p_other.spot_angle && area_size == p_other.area_size && caster_mask == p_other.caster_mask && reverse_cull == p_other.reverse_cull;
}

bool RendererVirtualShadowMapStorage::note_light_properties(RID p_light_instance, const LightProperties &p_props, bool p_check_transform) {
	LightMaps *maps = light_maps.getptr(p_light_instance);
	if (maps == nullptr) {
		return false;
	}
	if (!maps->props_valid) {
		maps->props = p_props;
		maps->props_valid = true;
		return false;
	}
	bool changed = maps->props.range != p_props.range || maps->props.spot_angle != p_props.spot_angle || maps->props.area_size != p_props.area_size || maps->props.caster_mask != p_props.caster_mask || maps->props.reverse_cull != p_props.reverse_cull;
	if (p_check_transform && maps->props.transform != p_props.transform) {
		changed = true;
	}
	if (changed) {
		maps->props = p_props;
	}
	return changed;
}

uint32_t RendererVirtualShadowMapStorage::read_deferred_invalidation_budget() {
	ProjectSettings *settings = ProjectSettings::get_singleton();
	const StringName name = SETTING_DEFERRED_INVALIDATION_BUDGET;
	if (settings == nullptr || !settings->has_setting(name)) {
		return 0u;
	}
	const int64_t value = settings->get_setting_with_override(name);
	return value > 0 ? uint32_t(MIN(value, int64_t(POOL_MAX_PAGES))) : 0u;
}

uint32_t RendererVirtualShadowMapStorage::overflow_bias_update(uint32_t p_state, uint32_t p_requests, uint32_t p_max_requests, uint32_t p_overflow, bool p_new_frame) {
	uint32_t bias = p_state & 0xFFu;
	uint32_t decay = (p_state >> 8) & 0xFFu;
	bool raised = !p_new_frame && (p_state & OVERFLOW_BIAS_RAISED) != 0;
	if (p_overflow > 0) {
		// Pressure: the largest requesters (at least half the largest map's requests) take one mip more,
		// once per frame.
		decay = 0;
		if (!raised && p_requests > 0 && uint64_t(p_requests) * 2 >= uint64_t(p_max_requests)) {
			bias = MIN(bias + 1, OVERFLOW_MAX_BIAS);
			raised = true;
		}
	} else if (p_new_frame) {
		// A frame without overflow so far: its first view counts it.
		if (bias > 0) {
			decay++;
			if (decay >= OVERFLOW_DECAY_FRAMES) {
				bias--;
				decay = 0;
			}
		} else {
			decay = 0;
		}
	}
	return bias | (decay << 8) | (raised ? OVERFLOW_BIAS_RAISED : 0u) | ((p_state & 0xFFu) << OVERFLOW_BIAS_MARKED_SHIFT);
}

/* NON-NANITE PAGE CULLING AND RASTER (#218) */

static_assert(sizeof(RendererVirtualShadowMapStorage::DirtyPageRecord) == 16, "DirtyPageRecord matches uvec4 in vsm_allocate_pages.glsl.");

uint32_t RendererVirtualShadowMapStorage::depth_pack(float p_depth) {
	if (!(p_depth == p_depth)) {
		return 0u;
	}
	float neg = CLAMP(-p_depth, -1.0e30f, 1.0e30f);
	if (neg == 0.0f) {
		neg = 0.0f;
	}
	uint32_t bits = 0;
	memcpy(&bits, &neg, sizeof(uint32_t));
	return (bits & 0x80000000u) != 0u ? ~bits : (bits | 0x80000000u);
}

float RendererVirtualShadowMapStorage::depth_unpack(uint32_t p_packed) {
	if (p_packed == 0u) {
		return float(Math::INF);
	}
	const uint32_t bits = (p_packed & 0x80000000u) != 0u ? (p_packed & 0x7FFFFFFFu) : ~p_packed;
	float neg = 0.0f;
	memcpy(&neg, &bits, sizeof(float));
	return neg == 0.0f ? 0.0f : -neg;
}

float RendererVirtualShadowMapStorage::view_facing_reach(const AABB &p_local_aabb) {
	const Vector3 lmin = p_local_aabb.position;
	const Vector3 lmax = p_local_aabb.position + p_local_aabb.size;
	float reach = 0.0f;
	for (uint32_t c = 0; c < 8u; c++) {
		const Vector3 lp((c & 1u) ? lmax.x : lmin.x, (c & 2u) ? lmax.y : lmin.y, (c & 4u) ? lmax.z : lmin.z);
		reach = MAX(reach, float(Math::abs(lp.x) + Math::abs(lp.y) + Math::abs(lp.z)));
	}
	return reach;
}

Transform3D RendererVirtualShadowMapStorage::map_view(const MapData &p_map, const Vector3 &p_camera_position) {
	Vector3 x_axis;
	Vector3 y_axis;
	Vector3 z_axis;
	Vector3 origin;
	if (p_map.kind == MAP_KIND_DIRECTIONAL) {
		x_axis = Vector3(p_map.rows[0][0], p_map.rows[0][1], p_map.rows[0][2]).normalized();
		y_axis = Vector3(p_map.rows[1][0], p_map.rows[1][1], p_map.rows[1][2]).normalized();
		z_axis = -Vector3(p_map.rows[2][0], p_map.rows[2][1], p_map.rows[2][2]);
		origin = p_camera_position;
	} else {
		const float inv_cot = 1.0f / Vector3(p_map.rows[0][0], p_map.rows[0][1], p_map.rows[0][2]).length();
		x_axis = Vector3(p_map.rows[0][0], p_map.rows[0][1], p_map.rows[0][2]) * inv_cot;
		y_axis = Vector3(p_map.rows[1][0], p_map.rows[1][1], p_map.rows[1][2]) * inv_cot;
		z_axis = -Vector3(p_map.rows[3][0], p_map.rows[3][1], p_map.rows[3][2]);
		const Vector3 t(p_map.rows[0][3] * inv_cot, p_map.rows[1][3] * inv_cot, -p_map.rows[3][3]);
		origin = -(x_axis * t.x + y_axis * t.y + z_axis * t.z);
	}
	return Transform3D(Basis(x_axis, y_axis, z_axis), origin); // The axes are the basis's columns.
}

bool RendererVirtualShadowMapStorage::sub_instance_box(const float p_model[12], const float *p_transforms, uint32_t p_sub_index, uint32_t p_current_offset, uint32_t p_stride_vec4, bool p_format_2d, uint32_t p_trail_steps, const AABB &p_local_aabb, float p_extra_margin, AABB &r_world_aabb, bool p_view_facing, float p_corner_reach) {
	ERR_FAIL_NULL_V(p_model, false);
	ERR_FAIL_NULL_V(p_transforms, false);
	const uint32_t steps = MAX(p_trail_steps, 1u);
	if (p_trail_steps <= 1u && p_stride_vec4 == 0u) {
		return false;
	}
	static const float unit_z[4] = { 0.0f, 0.0f, 1.0f, 0.0f };
	const Vector3 lmin = p_local_aabb.position;
	const Vector3 lmax = p_local_aabb.position + p_local_aabb.size;
	Vector3 world_min(1.0e30f, 1.0e30f, 1.0e30f);
	Vector3 world_max(-1.0e30f, -1.0e30f, -1.0e30f);
	bool any_valid = false;
	for (uint32_t seg = 0; seg < steps; seg++) {
		const uint32_t ofs_vec4 = (p_trail_steps > 1u) ? ((p_trail_steps * p_sub_index + seg) * 5u) : (p_stride_vec4 * (p_sub_index + p_current_offset));
		const float *r0 = p_transforms + uint64_t(ofs_vec4) * 4u;
		const float *r1 = r0 + 4u;
		const float *r2 = (p_trail_steps <= 1u && p_format_2d) ? unit_z : (r0 + 8u);
		bool finite = true;
		for (int k = 0; k < 4; k++) {
			finite = finite && (r0[k] == r0[k]) && Math::abs(r0[k]) < 1.0e30f;
			finite = finite && (r1[k] == r1[k]) && Math::abs(r1[k]) < 1.0e30f;
			finite = finite && (r2[k] == r2[k]) && Math::abs(r2[k]) < 1.0e30f;
		}
		if (!finite) {
			continue;
		}
		const float basis_sq = ((r0[0] * r0[0] + r0[1] * r0[1]) + r0[2] * r0[2]) + ((r1[0] * r1[0] + r1[1] * r1[1]) + r1[2] * r1[2]) + ((r2[0] * r2[0] + r2[1] * r2[1]) + r2[2] * r2[2]);
		if (!(basis_sq > 0.0f)) {
			continue;
		}
		for (uint32_t c = 0; c < 8u; c++) {
			const Vector3 lp((c & 1u) ? lmax.x : lmin.x, (c & 2u) ? lmax.y : lmin.y, (c & 4u) ? lmax.z : lmin.z);
			const Vector3 sp(row_dot(r0, lp), row_dot(r1, lp), row_dot(r2, lp));
			const Vector3 wp(row_dot(p_model + 0, sp), row_dot(p_model + 4, sp), row_dot(p_model + 8, sp));
			if (!any_valid) {
				world_min = wp;
				world_max = wp;
				any_valid = true;
			} else {
				world_min = world_min.min(wp);
				world_max = world_max.max(wp);
			}
		}
		if (p_view_facing) {
			const Vector3 inst_origin(r0[3], r1[3], r2[3]);
			const Vector3 origin(row_dot(p_model + 0, inst_origin), row_dot(p_model + 4, inst_origin), row_dot(p_model + 8, inst_origin));
			float longest_sq = 0.0f;
			for (int k = 0; k < 3; k++) {
				const Vector3 inst_axis(r0[k], r1[k], r2[k]);
				const Vector3 world_axis(
						p_model[0] * inst_axis.x + p_model[1] * inst_axis.y + p_model[2] * inst_axis.z,
						p_model[4] * inst_axis.x + p_model[5] * inst_axis.y + p_model[6] * inst_axis.z,
						p_model[8] * inst_axis.x + p_model[9] * inst_axis.y + p_model[10] * inst_axis.z);
				longest_sq = MAX(longest_sq, float(world_axis.length_squared()));
			}
			const float reach = p_corner_reach * MAX(1.0f, std::sqrt(longest_sq));
			world_min = world_min.min(origin - Vector3(reach, reach, reach));
			world_max = world_max.max(origin + Vector3(reach, reach, reach));
		}
	}
	if (!any_valid) {
		return false;
	}
	const float margin = MAX(p_extra_margin, 0.0f);
	world_min -= Vector3(margin, margin, margin);
	world_max += Vector3(margin, margin, margin);
	r_world_aabb = AABB(world_min, world_max - world_min);
	return true;
}

void RendererVirtualShadowMapStorage::cull_box_dirty_pages(const MapData *p_maps, uint32_t p_table_maps, const uint32_t *p_map_dirty_counts, const uint32_t *p_map_dirty_offsets, const DirtyPageRecord *p_dirty, uint32_t p_dirty_limit, uint32_t p_map_base, uint32_t p_light_flags, const AABB &p_box, bool p_dynamic, float p_min_texels, LocalVector<uint32_t> &r_dirty_indices, uint32_t &r_small_culled, const Vector3 &p_camera_position, float p_df_handoff_start, uint32_t *r_df_far_culled) {
	r_dirty_indices.clear();
	r_small_culled = 0;
	if (r_df_far_culled != nullptr) {
		*r_df_far_culled = 0;
	}
	if (p_maps == nullptr || p_map_dirty_counts == nullptr || p_map_dirty_offsets == nullptr || p_dirty == nullptr || p_dirty_limit == 0 || p_map_base == MAP_NONE) {
		return;
	}
	const Vector3 box_min = p_box.position;
	const Vector3 box_max = p_box.position + p_box.size;
	if (!(box_max.x >= box_min.x && box_max.y >= box_min.y && box_max.z >= box_min.z)) {
		return;
	}
	// GodotNext: df_shadows (#214, plan §21.3 contract S7). Drop non-Nanite casters from directional maps
	// beyond distance_field_shadow_start when DF far-shadow handoff is active.
	if ((p_light_flags & LIGHT_FLAGS_KIND_MASK) == MAP_KIND_DIRECTIONAL && df_directional_caster_culled(p_box, p_camera_position, p_df_handoff_start)) {
		if (r_df_far_culled != nullptr) {
			(*r_df_far_culled)++;
		}
		return;
	}
	const float dx = float(box_max.x) - float(box_min.x);
	const float dy = float(box_max.y) - float(box_min.y);
	const float dz = float(box_max.z) - float(box_min.z);
	const float box_extent = MAX(MAX(dx, dy), dz);
	const uint32_t req_dirty = p_dynamic ? ENTRY_DIRTY_DYNAMIC : ENTRY_DIRTY_STATIC;
	const uint32_t map_count = (p_light_flags >> LIGHT_FLAGS_COUNT_SHIFT) & LIGHT_FLAGS_COUNT_MASK;
	for (uint32_t m_idx = 0; m_idx < map_count; m_idx++) {
		const uint32_t map = light_map(p_map_base, p_light_flags, m_idx);
		if (map >= p_table_maps) {
			continue;
		}
		const uint32_t d_offset = p_map_dirty_offsets[map];
		const uint32_t d_count = p_map_dirty_counts[map];
		if (d_count == 0u || d_offset >= p_dirty_limit) {
			continue;
		}
		const uint32_t d_end = MIN(d_offset + d_count, p_dirty_limit);
		const MapData &md = p_maps[map];
		if (md.kind == MAP_KIND_MAX) {
			continue;
		}
		if (md.kind == MAP_KIND_DIRECTIONAL) {
			float min_tx = 1.0e30f;
			float max_tx = -1.0e30f;
			float min_ty = 1.0e30f;
			float max_ty = -1.0e30f;
			for (uint32_t c = 0; c < 8u; c++) {
				const Vector3 cp((c & 1u) ? box_max.x : box_min.x, (c & 2u) ? box_max.y : box_min.y, (c & 4u) ? box_max.z : box_min.z);
				const float tx = row_dot(md.rows[0], cp);
				const float ty = row_dot(md.rows[1], cp);
				if (c == 0u) {
					min_tx = tx;
					max_tx = tx;
					min_ty = ty;
					max_ty = ty;
				} else {
					min_tx = MIN(min_tx, tx);
					max_tx = MAX(max_tx, tx);
					min_ty = MIN(min_ty, ty);
					max_ty = MAX(max_ty, ty);
				}
			}
			min_tx = CLAMP(min_tx, -1073741824.0f, 1073741824.0f);
			max_tx = CLAMP(max_tx, -1073741824.0f, 1073741824.0f);
			min_ty = CLAMP(min_ty, -1073741824.0f, 1073741824.0f);
			max_ty = CLAMP(max_ty, -1073741824.0f, 1073741824.0f);
			const int32_t t_min_x = int32_t(std::floor(min_tx));
			const int32_t t_max_x = int32_t(std::floor(max_tx));
			const int32_t t_min_y = int32_t(std::floor(min_ty));
			const int32_t t_max_y = int32_t(std::floor(max_ty));
			const int32_t win_min_x = md.origin[0] * int32_t(PAGE_SIZE);
			const int32_t win_max_x = (md.origin[0] + int32_t(PAGES_PER_SIDE)) * int32_t(PAGE_SIZE) - 1;
			const int32_t win_min_y = md.origin[1] * int32_t(PAGE_SIZE);
			const int32_t win_max_y = (md.origin[1] + int32_t(PAGES_PER_SIDE)) * int32_t(PAGE_SIZE) - 1;
			if (t_max_x < win_min_x || t_min_x > win_max_x || t_max_y < win_min_y || t_min_y > win_max_y) {
				continue;
			}
			for (uint32_t d = d_offset; d < d_end; d++) {
				const DirtyPageRecord &rec = p_dirty[d];
				if ((rec.flags & req_dirty) == 0u) {
					continue;
				}
				const uint32_t mip = rec.packed_page & 0xFFu;
				if (mip >= MIP_COUNT) {
					continue;
				}
				const uint32_t slot_x = (rec.packed_page >> 8u) & 0xFFu;
				const uint32_t slot_y = (rec.packed_page >> 16u) & 0xFFu;
				const uint32_t mask = (PAGES_PER_SIDE >> mip) - 1u;
				const Vector2i mip_origin = clipmap_mip_origin(Vector2i(md.origin[0], md.origin[1]), mip);
				const int32_t abs_px = mip_origin.x + int32_t((slot_x - uint32_t(mip_origin.x)) & mask);
				const int32_t abs_py = mip_origin.y + int32_t((slot_y - uint32_t(mip_origin.y)) & mask);
				const int32_t page_texels = int32_t(PAGE_SIZE << mip);
				const int32_t p_min_x = abs_px * page_texels;
				const int32_t p_max_x = p_min_x + page_texels - 1;
				const int32_t p_min_y = abs_py * page_texels;
				const int32_t p_max_y = p_min_y + page_texels - 1;
				if (t_max_x < p_min_x || t_min_x > p_max_x || t_max_y < p_min_y || t_min_y > p_max_y) {
					continue;
				}
				const float mip_texel = md.texel_scale * float(1u << mip);
				if (p_min_texels > 0.0f && box_extent < p_min_texels * mip_texel) {
					r_small_culled++;
					continue;
				}
				r_dirty_indices.push_back(d);
			}
		} else {
			float cx[8] = {};
			float cy[8] = {};
			float cw[8] = {};
			uint32_t out_near = 0;
			uint32_t out_far = 0;
			uint32_t out_left = 0;
			uint32_t out_right = 0;
			uint32_t out_bottom = 0;
			uint32_t out_top = 0;
			float min_w = 0.0f;
			for (uint32_t c = 0; c < 8u; c++) {
				const Vector3 cp((c & 1u) ? box_max.x : box_min.x, (c & 2u) ? box_max.y : box_min.y, (c & 4u) ? box_max.z : box_min.z);
				const float x = row_dot(md.rows[0], cp);
				const float y = row_dot(md.rows[1], cp);
				const float w = row_dot(md.rows[3], cp);
				cx[c] = x;
				cy[c] = y;
				cw[c] = w;
				min_w = c == 0u ? w : MIN(min_w, w);
				out_near += w < md.near_w ? 1u : 0u;
				out_far += w > md.max_distance ? 1u : 0u;
				out_left += x < -w ? 1u : 0u;
				out_right += x > w ? 1u : 0u;
				out_bottom += y < -w ? 1u : 0u;
				out_top += y > w ? 1u : 0u;
			}
			if (out_near == 8u || out_far == 8u || out_left == 8u || out_right == 8u || out_bottom == 8u || out_top == 8u) {
				continue;
			}
			uint32_t t_min_x = 0u;
			uint32_t t_max_x = VIRTUAL_SIZE - 1u;
			uint32_t t_min_y = 0u;
			uint32_t t_max_y = VIRTUAL_SIZE - 1u;
			if (min_w > md.near_w) {
				float min_u = 0.0f;
				float max_u = 0.0f;
				float min_v = 0.0f;
				float max_v = 0.0f;
				for (uint32_t c = 0; c < 8u; c++) {
					const float u = (cx[c] / cw[c]) * 0.5f + 0.5f;
					const float v = (cy[c] / cw[c]) * 0.5f + 0.5f;
					if (c == 0u) {
						min_u = u;
						max_u = u;
						min_v = v;
						max_v = v;
					} else {
						min_u = MIN(min_u, u);
						max_u = MAX(max_u, u);
						min_v = MIN(min_v, v);
						max_v = MAX(max_v, v);
					}
				}
				if (max_u < 0.0f || min_u > 1.0f || max_v < 0.0f || min_v > 1.0f) {
					continue;
				}
				t_min_x = MIN(uint32_t(CLAMP(min_u, 0.0f, 1.0f) * float(VIRTUAL_SIZE)), VIRTUAL_SIZE - 1u);
				t_max_x = MIN(uint32_t(CLAMP(max_u, 0.0f, 1.0f) * float(VIRTUAL_SIZE)), VIRTUAL_SIZE - 1u);
				t_min_y = MIN(uint32_t(CLAMP(min_v, 0.0f, 1.0f) * float(VIRTUAL_SIZE)), VIRTUAL_SIZE - 1u);
				t_max_y = MIN(uint32_t(CLAMP(max_v, 0.0f, 1.0f) * float(VIRTUAL_SIZE)), VIRTUAL_SIZE - 1u);
			}
			const float closest_w = MAX(min_w, md.near_w);
			for (uint32_t d = d_offset; d < d_end; d++) {
				const DirtyPageRecord &rec = p_dirty[d];
				if ((rec.flags & req_dirty) == 0u) {
					continue;
				}
				const uint32_t mip = rec.packed_page & 0xFFu;
				if (mip >= MIP_COUNT) {
					continue;
				}
				const uint32_t page_x = (rec.packed_page >> 8u) & 0xFFu;
				const uint32_t page_y = (rec.packed_page >> 16u) & 0xFFu;
				const uint32_t bp_min_x = (t_min_x >> mip) >> PAGE_SIZE_SHIFT;
				const uint32_t bp_max_x = (t_max_x >> mip) >> PAGE_SIZE_SHIFT;
				const uint32_t bp_min_y = (t_min_y >> mip) >> PAGE_SIZE_SHIFT;
				const uint32_t bp_max_y = (t_max_y >> mip) >> PAGE_SIZE_SHIFT;
				if (page_x < bp_min_x || page_x > bp_max_x || page_y < bp_min_y || page_y > bp_max_y) {
					continue;
				}
				const float mip_texel = (md.texel_scale * closest_w) * float(1u << mip);
				if (p_min_texels > 0.0f && box_extent < p_min_texels * mip_texel) {
					r_small_culled++;
					continue;
				}
				r_dirty_indices.push_back(d);
			}
		}
	}
}

// GodotNext: vsm_footprint_culling (#317). CPU models of the per-map dirty-page bitmask,
// physical-page -> dirty-list index table, compact dirty-map list, and footprint mask-walk cull.
static _FORCE_INLINE_ uint32_t _vsm_ctz32(uint32_t p_bits) {
#if defined(__GNUC__) || defined(__clang__)
	return uint32_t(__builtin_ctz(p_bits));
#else
	uint32_t bit = 0u;
	while (((p_bits >> bit) & 1u) == 0u) {
		bit++;
	}
	return bit;
#endif
}

static _FORCE_INLINE_ uint32_t _vsm_dirty_mask_bit_range_32(uint32_t p_lo, uint32_t p_hi) {
	const uint32_t width = p_hi - p_lo + 1u;
	return width >= 32u ? 0xFFFFFFFFu : (((1u << width) - 1u) << p_lo);
}

static _FORCE_INLINE_ void _vsm_dirty_mask_interval_64(uint32_t p_lo, uint32_t p_hi, uint32_t &r_m0, uint32_t &r_m1) {
	if (p_lo < 32u) {
		r_m0 |= _vsm_dirty_mask_bit_range_32(p_lo, MIN(p_hi, 31u));
	}
	if (p_hi >= 32u) {
		r_m1 |= _vsm_dirty_mask_bit_range_32(MAX(p_lo, 32u) - 32u, p_hi - 32u);
	}
}

void RendererVirtualShadowMapStorage::dirty_mask_x_masks(uint32_t p_side, uint32_t p_sx0, uint32_t p_sx1, uint32_t &r_m0, uint32_t &r_m1) {
	r_m0 = 0u;
	r_m1 = 0u;
	if (p_side > 32u) {
		if (p_sx0 <= p_sx1) {
			_vsm_dirty_mask_interval_64(p_sx0, p_sx1, r_m0, r_m1);
		} else {
			_vsm_dirty_mask_interval_64(0u, p_sx1, r_m0, r_m1);
			_vsm_dirty_mask_interval_64(p_sx0, p_side - 1u, r_m0, r_m1);
		}
	} else {
		if (p_sx0 <= p_sx1) {
			r_m0 = _vsm_dirty_mask_bit_range_32(p_sx0, p_sx1);
		} else {
			r_m0 = _vsm_dirty_mask_bit_range_32(0u, p_sx1) | _vsm_dirty_mask_bit_range_32(p_sx0, p_side - 1u);
		}
	}
}

void RendererVirtualShadowMapStorage::build_compact_dirty_maps(const MapData *p_maps, uint32_t p_table_maps, const uint32_t *p_map_dirty_counts, uint32_t *r_dirty_offsets, uint32_t *r_dirty_maps, uint32_t &r_dir_pages, uint32_t &r_local_pages, uint32_t &r_dir_maps, uint32_t &r_local_maps) {
	r_dir_pages = 0u;
	r_local_pages = 0u;
	r_dir_maps = 0u;
	r_local_maps = 0u;
	if (p_maps == nullptr || p_map_dirty_counts == nullptr || r_dirty_offsets == nullptr || r_dirty_maps == nullptr) {
		return;
	}
	uint32_t page_offset = 0u;
	uint32_t map_offset = 0u;
	for (uint32_t pass = 0u; pass < 2u; pass++) {
		const uint32_t pass_pages_start = page_offset;
		const uint32_t pass_maps_start = map_offset;
		for (uint32_t k = 0u; k < p_table_maps; k++) {
			// Match vsm_allocate_pages.glsl MODE_MAPS: directional maps walk coarsest clipmap level
			// first so VSM_DEFER defers excess finest pages while keeping coarse fallback levels active.
			const uint32_t m = (pass == 0u) ? (p_table_maps - 1u - k) : k;
			const bool directional = p_maps[m].kind == MAP_KIND_DIRECTIONAL;
			if (directional != (pass == 0u)) {
				continue;
			}
			const uint32_t c = p_map_dirty_counts[m];
			r_dirty_offsets[m] = page_offset;
			page_offset += c;
			if (c > 0u) {
				r_dirty_maps[map_offset++] = m;
			}
		}
		if (pass == 0u) {
			r_dir_pages = page_offset - pass_pages_start;
			r_dir_maps = map_offset - pass_maps_start;
		} else {
			r_local_pages = page_offset - pass_pages_start;
			r_local_maps = map_offset - pass_maps_start;
		}
	}
}

void RendererVirtualShadowMapStorage::build_dirty_mask_and_index(const DirtyPageRecord *p_dirty, uint32_t p_dirty_count, uint32_t p_table_maps, uint32_t p_pool_pages, uint32_t p_grid_width, uint32_t *r_page_table, uint32_t *r_dirty_mask, uint32_t *r_dirty_index) {
	if (r_dirty_mask != nullptr && p_table_maps > 0u) {
		memset(r_dirty_mask, 0, size_t(p_table_maps) * DIRTY_MASK_WORDS_PER_MAP * sizeof(uint32_t));
	}
	if (p_dirty == nullptr || p_grid_width == 0u || r_page_table == nullptr || r_dirty_mask == nullptr || r_dirty_index == nullptr) {
		return;
	}
	const uint32_t limit = MIN(p_dirty_count, p_pool_pages);
	for (uint32_t pos = 0u; pos < limit; pos++) {
		const DirtyPageRecord &rec = p_dirty[pos];
		const uint32_t mip = rec.packed_page & 0xFFu;
		if (rec.map >= p_table_maps || mip >= MIP_COUNT) {
			continue;
		}
		const uint32_t px = (rec.packed_page >> 8u) & 0xFFu;
		const uint32_t py = (rec.packed_page >> 16u) & 0xFFu;
		const uint32_t side = PAGES_PER_SIDE >> mip;
		if (px >= side || py >= side) {
			continue;
		}
		const uint32_t local = mip_entry_offset(mip) + py * side + px;
		const uint32_t phys_x = entry_page_x(rec.phys_entry);
		const uint32_t phys_y = entry_page_y(rec.phys_entry);
		const uint32_t p = phys_y * p_grid_width + phys_x;
		if (p >= p_pool_pages) {
			continue;
		}
		r_page_table[rec.map * ENTRIES_PER_MAP + local] = entry_pack(phys_x, phys_y, ENTRY_ALLOCATED);
		r_dirty_mask[rec.map * DIRTY_MASK_WORDS_PER_MAP + (local >> 5u)] |= 1u << (local & 31u);
		r_dirty_index[p] = pos;
	}
}

void RendererVirtualShadowMapStorage::cull_box_dirty_pages_masked(const MapData *p_maps, uint32_t p_table_maps, const uint32_t *p_map_dirty_counts, const uint32_t *p_map_dirty_offsets, const DirtyPageRecord *p_dirty, uint32_t p_dirty_limit, const uint32_t *p_page_table, const uint32_t *p_dirty_mask, const uint32_t *p_dirty_index, uint32_t p_pool_pages, uint32_t p_grid_width, uint32_t p_map_base, uint32_t p_light_flags, const AABB &p_box, bool p_dynamic, float p_min_texels, LocalVector<uint32_t> &r_dirty_indices, uint32_t &r_small_culled, const Vector3 &p_camera_position, float p_df_handoff_start, uint32_t *r_df_far_culled, bool p_force_mask_walk) {
	r_dirty_indices.clear();
	r_small_culled = 0u;
	if (r_df_far_culled != nullptr) {
		*r_df_far_culled = 0u;
	}
	if (p_maps == nullptr || p_map_dirty_counts == nullptr || p_map_dirty_offsets == nullptr || p_dirty == nullptr || p_dirty_limit == 0u || p_map_base == MAP_NONE || p_page_table == nullptr || p_dirty_mask == nullptr || p_dirty_index == nullptr || p_grid_width == 0u) {
		return;
	}
	const Vector3 box_min = p_box.position;
	const Vector3 box_max = p_box.position + p_box.size;
	if (!(box_max.x >= box_min.x && box_max.y >= box_min.y && box_max.z >= box_min.z)) {
		return;
	}
	if ((p_light_flags & LIGHT_FLAGS_KIND_MASK) == MAP_KIND_DIRECTIONAL && df_directional_caster_culled(p_box, p_camera_position, p_df_handoff_start)) {
		if (r_df_far_culled != nullptr) {
			(*r_df_far_culled)++;
		}
		return;
	}
	const float dx = float(box_max.x) - float(box_min.x);
	const float dy = float(box_max.y) - float(box_min.y);
	const float dz = float(box_max.z) - float(box_min.z);
	const float box_extent = MAX(MAX(dx, dy), dz);
	const uint32_t req_dirty = p_dynamic ? ENTRY_DIRTY_DYNAMIC : ENTRY_DIRTY_STATIC;
	const uint32_t map_count = (p_light_flags >> LIGHT_FLAGS_COUNT_SHIFT) & LIGHT_FLAGS_COUNT_MASK;

	auto resolve_dirty = [&](uint32_t p_map_entry_base, uint32_t p_local, uint32_t p_d_offset, uint32_t p_d_end, uint32_t &r_d) -> bool {
		const uint32_t entry = p_page_table[p_map_entry_base + p_local];
		if ((entry & ENTRY_ALLOCATED) == 0u) {
			return false;
		}
		const uint32_t p = entry_page_y(entry) * p_grid_width + entry_page_x(entry);
		if (p >= p_pool_pages) {
			return false;
		}
		const uint32_t d = p_dirty_index[p];
		if (d < p_d_offset || d >= p_d_end) {
			return false;
		}
		r_d = d;
		return true;
	};

	for (uint32_t m_idx = 0u; m_idx < map_count; m_idx++) {
		const uint32_t map = light_map(p_map_base, p_light_flags, m_idx);
		if (map >= p_table_maps) {
			continue;
		}
		const uint32_t d_offset = p_map_dirty_offsets[map];
		const uint32_t d_count = p_map_dirty_counts[map];
		if (d_count == 0u || d_offset >= p_dirty_limit) {
			continue;
		}
		const uint32_t d_end = MIN(d_offset + d_count, p_dirty_limit);
		const uint32_t map_dirty = d_end - d_offset;
		const MapData &md = p_maps[map];
		if (md.kind == MAP_KIND_MAX) {
			continue;
		}
		const uint32_t map_mask_base = map * DIRTY_MASK_WORDS_PER_MAP;
		const uint32_t map_entry_base = map * ENTRIES_PER_MAP;

		if (md.kind == MAP_KIND_DIRECTIONAL) {
			float min_tx = 1.0e30f;
			float max_tx = -1.0e30f;
			float min_ty = 1.0e30f;
			float max_ty = -1.0e30f;
			for (uint32_t c = 0u; c < 8u; c++) {
				const Vector3 cp((c & 1u) ? box_max.x : box_min.x, (c & 2u) ? box_max.y : box_min.y, (c & 4u) ? box_max.z : box_min.z);
				const float tx = row_dot(md.rows[0], cp);
				const float ty = row_dot(md.rows[1], cp);
				if (c == 0u) {
					min_tx = max_tx = tx;
					min_ty = max_ty = ty;
				} else {
					min_tx = MIN(min_tx, tx);
					max_tx = MAX(max_tx, tx);
					min_ty = MIN(min_ty, ty);
					max_ty = MAX(max_ty, ty);
				}
			}
			min_tx = CLAMP(min_tx, -1073741824.0f, 1073741824.0f);
			max_tx = CLAMP(max_tx, -1073741824.0f, 1073741824.0f);
			min_ty = CLAMP(min_ty, -1073741824.0f, 1073741824.0f);
			max_ty = CLAMP(max_ty, -1073741824.0f, 1073741824.0f);
			const int32_t t_min_x = int32_t(std::floor(min_tx));
			const int32_t t_max_x = int32_t(std::floor(max_tx));
			const int32_t t_min_y = int32_t(std::floor(min_ty));
			const int32_t t_max_y = int32_t(std::floor(max_ty));
			const int32_t win_min_x = md.origin[0] * int32_t(PAGE_SIZE);
			const int32_t win_max_x = (md.origin[0] + int32_t(PAGES_PER_SIDE)) * int32_t(PAGE_SIZE) - 1;
			const int32_t win_min_y = md.origin[1] * int32_t(PAGE_SIZE);
			const int32_t win_max_y = (md.origin[1] + int32_t(PAGES_PER_SIDE)) * int32_t(PAGE_SIZE) - 1;
			if (t_max_x < win_min_x || t_min_x > win_max_x || t_max_y < win_min_y || t_min_y > win_max_y) {
				continue;
			}
			Vector2i mip_p0[MIP_COUNT];
			Vector2i mip_p1[MIP_COUNT];
			uint32_t mip_xm0[MIP_COUNT] = {};
			uint32_t mip_xm1[MIP_COUNT] = {};
			uint32_t rect_pages = 0u;
			uint32_t mask_words = 0u;
			for (uint32_t mip = 0u; mip < MIP_COUNT; mip++) {
				const uint32_t side = PAGES_PER_SIDE >> mip;
				const uint32_t mask = side - 1u;
				const uint32_t shift = PAGE_SIZE_SHIFT + mip;
				const Vector2i mip_origin = clipmap_mip_origin(Vector2i(md.origin[0], md.origin[1]), mip);
				const Vector2i p0(MAX(_floor_shift(t_min_x, shift), mip_origin.x), MAX(_floor_shift(t_min_y, shift), mip_origin.y));
				const Vector2i p1(MIN(_floor_shift(t_max_x, shift), mip_origin.x + int32_t(side) - 1), MIN(_floor_shift(t_max_y, shift), mip_origin.y + int32_t(side) - 1));
				mip_p0[mip] = p0;
				mip_p1[mip] = p1;
				if (p0.x > p1.x || p0.y > p1.y) {
					continue;
				}
				dirty_mask_x_masks(side, uint32_t(p0.x) & mask, uint32_t(p1.x) & mask, mip_xm0[mip], mip_xm1[mip]);
				const uint32_t w = uint32_t(p1.x - p0.x + 1);
				const uint32_t h = uint32_t(p1.y - p0.y + 1);
				rect_pages += w * h;
				const uint32_t words_per_row = (side > 32u) ? ((mip_xm0[mip] != 0u ? 1u : 0u) + (mip_xm1[mip] != 0u ? 1u : 0u)) : 1u;
				mask_words += h * words_per_row;
			}
			if (rect_pages == 0u) {
				continue;
			}
			if (!p_force_mask_walk && (map_dirty <= mask_words || rect_pages >= 1800u)) {
				for (uint32_t d = d_offset; d < d_end; d++) {
					const DirtyPageRecord &rec = p_dirty[d];
					if ((rec.flags & req_dirty) == 0u) {
						continue;
					}
					const uint32_t mip = rec.packed_page & 0xFFu;
					if (mip >= MIP_COUNT) {
						continue;
					}
					const uint32_t slot_x = (rec.packed_page >> 8u) & 0xFFu;
					const uint32_t slot_y = (rec.packed_page >> 16u) & 0xFFu;
					const uint32_t mask = (PAGES_PER_SIDE >> mip) - 1u;
					const Vector2i mip_origin = clipmap_mip_origin(Vector2i(md.origin[0], md.origin[1]), mip);
					const int32_t abs_px = mip_origin.x + int32_t((slot_x - uint32_t(mip_origin.x)) & mask);
					const int32_t abs_py = mip_origin.y + int32_t((slot_y - uint32_t(mip_origin.y)) & mask);
					const int32_t page_texels = int32_t(PAGE_SIZE << mip);
					const int32_t p_min_x = abs_px * page_texels;
					const int32_t p_max_x = p_min_x + page_texels - 1;
					const int32_t p_min_y = abs_py * page_texels;
					const int32_t p_max_y = p_min_y + page_texels - 1;
					if (t_max_x < p_min_x || t_min_x > p_max_x || t_max_y < p_min_y || t_min_y > p_max_y) {
						continue;
					}
					const float mip_texel = md.texel_scale * float(1u << mip);
					if (p_min_texels > 0.0f && box_extent < p_min_texels * mip_texel) {
						r_small_culled++;
						continue;
					}
					r_dirty_indices.push_back(d);
				}
			} else {
				for (uint32_t mip = 0u; mip < MIP_COUNT; mip++) {
					const Vector2i p0 = mip_p0[mip];
					const Vector2i p1 = mip_p1[mip];
					if (p0.x > p1.x || p0.y > p1.y) {
						continue;
					}
					const uint32_t side = PAGES_PER_SIDE >> mip;
					const uint32_t mask = side - 1u;
					const uint32_t mip_off = mip_entry_offset(mip);
					const uint32_t xm0 = mip_xm0[mip];
					const uint32_t xm1 = mip_xm1[mip];
					const float mip_texel = md.texel_scale * float(1u << mip);
					const bool is_small = p_min_texels > 0.0f && box_extent < p_min_texels * mip_texel;
					for (int32_t ay = p0.y; ay <= p1.y; ay++) {
						const uint32_t sy = uint32_t(ay) & mask;
						const uint32_t row_base = mip_off + sy * side;
						auto emit_local = [&](uint32_t p_local) {
							uint32_t d = 0u;
							if (!resolve_dirty(map_entry_base, p_local, d_offset, d_end, d)) {
								return;
							}
							if ((p_dirty[d].flags & req_dirty) == 0u) {
								return;
							}
							if (is_small) {
								r_small_culled++;
								return;
							}
							r_dirty_indices.push_back(d);
						};
						if (side > 32u) {
							const uint32_t row_word = map_mask_base + (row_base >> 5u);
							if (xm0 != 0u) {
								uint32_t bits = p_dirty_mask[row_word] & xm0;
								while (bits != 0u) {
									const uint32_t b = _vsm_ctz32(bits);
									bits &= bits - 1u;
									emit_local(row_base + b);
								}
							}
							if (xm1 != 0u) {
								uint32_t bits = p_dirty_mask[row_word + 1u] & xm1;
								while (bits != 0u) {
									const uint32_t b = _vsm_ctz32(bits);
									bits &= bits - 1u;
									emit_local(row_base + 32u + b);
								}
							}
						} else {
							const uint32_t shift = row_base & 31u;
							uint32_t bits = (p_dirty_mask[map_mask_base + (row_base >> 5u)] >> shift) & xm0;
							while (bits != 0u) {
								const uint32_t b = _vsm_ctz32(bits);
								bits &= bits - 1u;
								emit_local(row_base + b);
							}
						}
					}
				}
			}
		} else {
			float cx[8] = {};
			float cy[8] = {};
			float cw[8] = {};
			uint32_t out_near = 0u;
			uint32_t out_far = 0u;
			uint32_t out_left = 0u;
			uint32_t out_right = 0u;
			uint32_t out_bottom = 0u;
			uint32_t out_top = 0u;
			float min_w = 0.0f;
			for (uint32_t c = 0u; c < 8u; c++) {
				const Vector3 cp((c & 1u) ? box_max.x : box_min.x, (c & 2u) ? box_max.y : box_min.y, (c & 4u) ? box_max.z : box_min.z);
				const float x = row_dot(md.rows[0], cp);
				const float y = row_dot(md.rows[1], cp);
				const float w = row_dot(md.rows[3], cp);
				cx[c] = x;
				cy[c] = y;
				cw[c] = w;
				min_w = c == 0u ? w : MIN(min_w, w);
				out_near += w < md.near_w ? 1u : 0u;
				out_far += w > md.max_distance ? 1u : 0u;
				out_left += x < -w ? 1u : 0u;
				out_right += x > w ? 1u : 0u;
				out_bottom += y < -w ? 1u : 0u;
				out_top += y > w ? 1u : 0u;
			}
			if (out_near == 8u || out_far == 8u || out_left == 8u || out_right == 8u || out_bottom == 8u || out_top == 8u) {
				continue;
			}
			uint32_t t_min_x = 0u;
			uint32_t t_max_x = VIRTUAL_SIZE - 1u;
			uint32_t t_min_y = 0u;
			uint32_t t_max_y = VIRTUAL_SIZE - 1u;
			const bool straddles_near = !(min_w > md.near_w);
			if (!straddles_near) {
				float min_u = 0.0f;
				float max_u = 0.0f;
				float min_v = 0.0f;
				float max_v = 0.0f;
				for (uint32_t c = 0u; c < 8u; c++) {
					const float u = (cx[c] / cw[c]) * 0.5f + 0.5f;
					const float v = (cy[c] / cw[c]) * 0.5f + 0.5f;
					if (c == 0u) {
						min_u = max_u = u;
						min_v = max_v = v;
					} else {
						min_u = MIN(min_u, u);
						max_u = MAX(max_u, u);
						min_v = MIN(min_v, v);
						max_v = MAX(max_v, v);
					}
				}
				if (max_u < 0.0f || min_u > 1.0f || max_v < 0.0f || min_v > 1.0f) {
					continue;
				}
				t_min_x = MIN(uint32_t(CLAMP(min_u, 0.0f, 1.0f) * float(VIRTUAL_SIZE)), VIRTUAL_SIZE - 1u);
				t_max_x = MIN(uint32_t(CLAMP(max_u, 0.0f, 1.0f) * float(VIRTUAL_SIZE)), VIRTUAL_SIZE - 1u);
				t_min_y = MIN(uint32_t(CLAMP(min_v, 0.0f, 1.0f) * float(VIRTUAL_SIZE)), VIRTUAL_SIZE - 1u);
				t_max_y = MIN(uint32_t(CLAMP(max_v, 0.0f, 1.0f) * float(VIRTUAL_SIZE)), VIRTUAL_SIZE - 1u);
			}
			const float closest_w = MAX(min_w, md.near_w);

			uint32_t mip_sy0[MIP_COUNT] = {};
			uint32_t mip_sy1[MIP_COUNT] = {};
			uint32_t mip_xm0[MIP_COUNT] = {};
			uint32_t mip_xm1[MIP_COUNT] = {};
			uint32_t rect_pages = 0u;
			uint32_t mask_words = 0u;
			if (!straddles_near || p_force_mask_walk) {
				for (uint32_t mip = 0u; mip < MIP_COUNT; mip++) {
					const uint32_t side = PAGES_PER_SIDE >> mip;
					const uint32_t bx0 = (t_min_x >> mip) >> PAGE_SIZE_SHIFT;
					const uint32_t bx1 = (t_max_x >> mip) >> PAGE_SIZE_SHIFT;
					const uint32_t by0 = (t_min_y >> mip) >> PAGE_SIZE_SHIFT;
					const uint32_t by1 = (t_max_y >> mip) >> PAGE_SIZE_SHIFT;
					mip_sy0[mip] = by0;
					mip_sy1[mip] = by1;
					dirty_mask_x_masks(side, bx0, bx1, mip_xm0[mip], mip_xm1[mip]);
					const uint32_t w = bx1 - bx0 + 1u;
					const uint32_t h = by1 - by0 + 1u;
					rect_pages += w * h;
					const uint32_t words_per_row = (side > 32u) ? ((mip_xm0[mip] != 0u ? 1u : 0u) + (mip_xm1[mip] != 0u ? 1u : 0u)) : 1u;
					mask_words += h * words_per_row;
				}
			}
			if (!p_force_mask_walk && (straddles_near || map_dirty <= mask_words || rect_pages >= 1800u)) {
				for (uint32_t d = d_offset; d < d_end; d++) {
					const DirtyPageRecord &rec = p_dirty[d];
					if ((rec.flags & req_dirty) == 0u) {
						continue;
					}
					const uint32_t mip = rec.packed_page & 0xFFu;
					if (mip >= MIP_COUNT) {
						continue;
					}
					const uint32_t page_x = (rec.packed_page >> 8u) & 0xFFu;
					const uint32_t page_y = (rec.packed_page >> 16u) & 0xFFu;
					const uint32_t bp_min_x = (t_min_x >> mip) >> PAGE_SIZE_SHIFT;
					const uint32_t bp_max_x = (t_max_x >> mip) >> PAGE_SIZE_SHIFT;
					const uint32_t bp_min_y = (t_min_y >> mip) >> PAGE_SIZE_SHIFT;
					const uint32_t bp_max_y = (t_max_y >> mip) >> PAGE_SIZE_SHIFT;
					if (page_x < bp_min_x || page_x > bp_max_x || page_y < bp_min_y || page_y > bp_max_y) {
						continue;
					}
					const float mip_texel = (md.texel_scale * closest_w) * float(1u << mip);
					if (p_min_texels > 0.0f && box_extent < p_min_texels * mip_texel) {
						r_small_culled++;
						continue;
					}
					r_dirty_indices.push_back(d);
				}
			} else {
				for (uint32_t mip = 0u; mip < MIP_COUNT; mip++) {
					const uint32_t side = PAGES_PER_SIDE >> mip;
					const uint32_t mip_off = mip_entry_offset(mip);
					const uint32_t xm0 = mip_xm0[mip];
					const uint32_t xm1 = mip_xm1[mip];
					const float mip_texel = (md.texel_scale * closest_w) * float(1u << mip);
					const bool is_small = p_min_texels > 0.0f && box_extent < p_min_texels * mip_texel;
					for (uint32_t sy = mip_sy0[mip]; sy <= mip_sy1[mip]; sy++) {
						const uint32_t row_base = mip_off + sy * side;
						auto emit_local = [&](uint32_t p_local) {
							uint32_t d = 0u;
							if (!resolve_dirty(map_entry_base, p_local, d_offset, d_end, d)) {
								return;
							}
							if ((p_dirty[d].flags & req_dirty) == 0u) {
								return;
							}
							if (is_small) {
								r_small_culled++;
								return;
							}
							r_dirty_indices.push_back(d);
						};
						if (side > 32u) {
							const uint32_t row_word = map_mask_base + (row_base >> 5u);
							if (xm0 != 0u) {
								uint32_t bits = p_dirty_mask[row_word] & xm0;
								while (bits != 0u) {
									const uint32_t b = _vsm_ctz32(bits);
									bits &= bits - 1u;
									emit_local(row_base + b);
								}
							}
							if (xm1 != 0u) {
								uint32_t bits = p_dirty_mask[row_word + 1u] & xm1;
								while (bits != 0u) {
									const uint32_t b = _vsm_ctz32(bits);
									bits &= bits - 1u;
									emit_local(row_base + 32u + b);
								}
							}
						} else {
							const uint32_t shift = row_base & 31u;
							uint32_t bits = (p_dirty_mask[map_mask_base + (row_base >> 5u)] >> shift) & xm0;
							while (bits != 0u) {
								const uint32_t b = _vsm_ctz32(bits);
								bits &= bits - 1u;
								emit_local(row_base + b);
							}
						}
					}
				}
			}
		}
	}
}

/* PRODUCT SURFACE (#221) */

// GodotNext: vsm_settings_debug (#221, plan §21.3.2 S1, budget V6).

static_assert(RendererVirtualShadowMapStorage::SHADOW_METHOD_ATLAS == 0 && RendererVirtualShadowMapStorage::SHADOW_METHOD_VIRTUAL == 1, "The project setting stores the index: 0 atlas, 1 virtual.");
static_assert(RSE::LIGHT_SHADOW_METHOD_MAX <= 32, "The warn-once mask holds every method.");

const char *const RendererVirtualShadowMapStorage::SETTING_QUALITY = "rendering/lights_and_shadows/virtual_shadows/quality";
const char *const RendererVirtualShadowMapStorage::SETTING_MAX_PHYSICAL_PAGES = "rendering/lights_and_shadows/virtual_shadows/max_physical_pages";
const char *const RendererVirtualShadowMapStorage::SETTING_LOD_BIAS_DIRECTIONAL = "rendering/lights_and_shadows/virtual_shadows/resolution_lod_bias_directional";
const char *const RendererVirtualShadowMapStorage::SETTING_LOD_BIAS_LOCAL = "rendering/lights_and_shadows/virtual_shadows/resolution_lod_bias_local";
const char *const RendererVirtualShadowMapStorage::SETTING_LOD_BIAS_DIRECTIONAL_MOVING = "rendering/lights_and_shadows/virtual_shadows/resolution_lod_bias_directional_moving";
const char *const RendererVirtualShadowMapStorage::SETTING_LOD_BIAS_LOCAL_MOVING = "rendering/lights_and_shadows/virtual_shadows/resolution_lod_bias_local_moving";
// GodotNext: vsm_local_lights (#216).
const char *const RendererVirtualShadowMapStorage::SETTING_DISTANT_LIGHT_SCREEN_RADIUS = "rendering/lights_and_shadows/virtual_shadows/distant_light_screen_radius";
// GodotNext: df_shadows (#214).
const char *const RendererVirtualShadowMapStorage::SETTING_DF_MAX_LIGHTS = "rendering/lights_and_shadows/virtual_shadows/df_max_lights";
// GodotNext: rt_shadows (#141, plan §21.3 contract M9).
const char *const RendererVirtualShadowMapStorage::SETTING_RAY_TRACED_SHADOWS = "rendering/lights_and_shadows/ray_traced_shadows";

namespace {

// Process-wide state of the product surface. The Forward+ storage writes it once at startup; the
// light storages, the scene cull, Light3D's warnings and get_rendering_info() read it on any thread.
SafeNumeric<uint32_t> vsm_tier_reason(RendererVirtualShadowMapStorage::TIER_REASON_UNSUPPORTED_RENDERER);
SafeNumeric<uint32_t> vsm_project_method(RendererVirtualShadowMapStorage::DEFAULT_SHADOW_METHOD);
SafeFlag vsm_dev_switch;
SafeFlag vsm_state_set; // A Forward+ storage called set_startup_state().
SafeFlag vsm_fallback_reported;
SafeNumeric<uint32_t> vsm_fallback_lines;
SafeNumeric<uint32_t> vsm_unimplemented_warned; // One bit per RSE::LightShadowMethod.
SafeNumeric<uint32_t> vsm_unimplemented_warnings;
SafeNumeric<uint64_t> vsm_frame_stats[RendererVirtualShadowMapStorage::FRAME_STAT_MAX];
// GodotNext: df_shadows (#214).
SafeFlag vsm_df_nextgi_hwrt;
SafeFlag vsm_df_fallback_reported;
SafeNumeric<uint32_t> vsm_df_fallback_lines;
// GodotNext: rt_shadows (#141).
SafeFlag vsm_rt_fallback_reported;
SafeNumeric<uint32_t> vsm_rt_fallback_lines;

} // namespace

RendererVirtualShadowMapStorage::TierReason RendererVirtualShadowMapStorage::evaluate_tier(const TierInputs &p_inputs) {
	if (!p_inputs.forward_plus) {
		return TIER_REASON_UNSUPPORTED_RENDERER;
	}
	if (!p_inputs.image_atomic_32) {
		return TIER_REASON_NO_IMAGE_ATOMIC_32;
	}
	if (!p_inputs.indirect_count) {
		return TIER_REASON_NO_INDIRECT_COUNT;
	}
	return TIER_REASON_NONE;
}

const char *RendererVirtualShadowMapStorage::get_tier_reason_name(TierReason p_reason) {
	switch (p_reason) {
		case TIER_REASON_NONE:
			return "NONE";
		case TIER_REASON_UNSUPPORTED_RENDERER:
			return "UNSUPPORTED_RENDERER";
		case TIER_REASON_NO_IMAGE_ATOMIC_32:
			return "NO_IMAGE_ATOMIC_32";
		case TIER_REASON_NO_INDIRECT_COUNT:
			return "NO_INDIRECT_COUNT";
		default:
			return "INVALID";
	}
}

String RendererVirtualShadowMapStorage::format_fallback_line(TierReason p_reason) {
	return vformat("VSM: virtual shadow maps are not available (reason=%s); lights with the virtual shadow method use the shadow atlas.", get_tier_reason_name(p_reason));
}

bool RendererVirtualShadowMapStorage::is_light_shadow_method_implemented(RSE::LightShadowMethod p_method) {
	return p_method == RSE::LIGHT_SHADOW_METHOD_PROJECT || p_method == RSE::LIGHT_SHADOW_METHOD_VIRTUAL || p_method == RSE::LIGHT_SHADOW_METHOD_ATLAS || p_method == RSE::LIGHT_SHADOW_METHOD_RAY_TRACED || p_method == RSE::LIGHT_SHADOW_METHOD_DISTANCE_FIELD;
}

const char *RendererVirtualShadowMapStorage::get_light_shadow_method_name(RSE::LightShadowMethod p_method) {
	switch (p_method) {
		case RSE::LIGHT_SHADOW_METHOD_PROJECT:
			return "PROJECT";
		case RSE::LIGHT_SHADOW_METHOD_VIRTUAL:
			return "VIRTUAL";
		case RSE::LIGHT_SHADOW_METHOD_ATLAS:
			return "ATLAS";
		case RSE::LIGHT_SHADOW_METHOD_RAY_TRACED:
			return "RAY_TRACED";
		case RSE::LIGHT_SHADOW_METHOD_DISTANCE_FIELD:
			return "DISTANCE_FIELD";
		default:
			return "INVALID";
	}
}

bool RendererVirtualShadowMapStorage::light_shadow_method_wants_virtual(RSE::LightShadowMethod p_method, ShadowMethod p_project, bool p_df_available, bool p_rt_available, bool p_project_rt) {
	if (p_method == RSE::LIGHT_SHADOW_METHOD_VIRTUAL) {
		return true;
	}
	if (p_method == RSE::LIGHT_SHADOW_METHOD_ATLAS) {
		return false;
	}
	if (p_method == RSE::LIGHT_SHADOW_METHOD_RAY_TRACED) {
		return !p_rt_available && p_project == SHADOW_METHOD_VIRTUAL;
	}
	if (p_method == RSE::LIGHT_SHADOW_METHOD_DISTANCE_FIELD) {
		return !p_df_available && p_project == SHADOW_METHOD_VIRTUAL;
	}
	// PROJECT: ray_traced_shadows takes precedence when HWRT is active; otherwise follow p_project.
	if (p_project_rt && p_rt_available) {
		return false;
	}
	return p_project == SHADOW_METHOD_VIRTUAL;
}

RSE::LightShadowMethod RendererVirtualShadowMapStorage::resolve_light_shadow_method(RSE::LightShadowMethod p_method, ShadowMethod p_project, bool p_vsm_available, bool p_df_available, bool p_rt_available, bool p_project_rt) {
	if (p_method == RSE::LIGHT_SHADOW_METHOD_RAY_TRACED && p_rt_available) {
		return RSE::LIGHT_SHADOW_METHOD_RAY_TRACED;
	}
	if (p_method == RSE::LIGHT_SHADOW_METHOD_PROJECT && p_project_rt && p_rt_available) {
		return RSE::LIGHT_SHADOW_METHOD_RAY_TRACED;
	}
	if (p_method == RSE::LIGHT_SHADOW_METHOD_DISTANCE_FIELD && p_df_available) {
		return RSE::LIGHT_SHADOW_METHOD_DISTANCE_FIELD;
	}
	return (p_vsm_available && light_shadow_method_wants_virtual(p_method, p_project, p_df_available, p_rt_available, p_project_rt)) ? RSE::LIGHT_SHADOW_METHOD_VIRTUAL : RSE::LIGHT_SHADOW_METHOD_ATLAS;
}

/* RAY-TRACED SHADOWS (#141, plan §21.3 contract M9) */

RendererVirtualShadowMapStorage::RTTierReason RendererVirtualShadowMapStorage::evaluate_rt_tier(const RTTierInputs &p_inputs) {
	if (!p_inputs.forward_plus) {
		return RT_TIER_REASON_UNSUPPORTED_RENDERER;
	}
	if (!p_inputs.nextgi_hwrt) {
		return RT_TIER_REASON_HWRT_UNAVAILABLE;
	}
	return RT_TIER_REASON_NONE;
}

const char *RendererVirtualShadowMapStorage::get_rt_tier_reason_name(RTTierReason p_reason) {
	switch (p_reason) {
		case RT_TIER_REASON_NONE:
			return "NONE";
		case RT_TIER_REASON_UNSUPPORTED_RENDERER:
			return "UNSUPPORTED_RENDERER";
		case RT_TIER_REASON_HWRT_UNAVAILABLE:
			return "HWRT_UNAVAILABLE";
		default:
			return "INVALID";
	}
}

String RendererVirtualShadowMapStorage::format_rt_fallback_line(RTTierReason p_reason) {
	return vformat("RT Shadows: standalone ray-traced shadows are not available (reason=%s); lights fall back to the primary shadow method.", get_rt_tier_reason_name(p_reason));
}

RendererVirtualShadowMapStorage::RTTierReason RendererVirtualShadowMapStorage::get_rt_tier_reason() {
	RTTierInputs inputs;
	inputs.forward_plus = get_tier_reason() != TIER_REASON_UNSUPPORTED_RENDERER;
	inputs.nextgi_hwrt = vsm_df_nextgi_hwrt.is_set();
	return evaluate_rt_tier(inputs);
}

bool RendererVirtualShadowMapStorage::read_ray_traced_shadows() {
	ProjectSettings *settings = ProjectSettings::get_singleton();
	const StringName name = SETTING_RAY_TRACED_SHADOWS;
	if (settings == nullptr || !settings->has_setting(name)) {
		return false;
	}
	return bool(settings->get_setting_with_override(name));
}

bool RendererVirtualShadowMapStorage::light_uses_rt(RSE::LightShadowMethod p_method) {
	return resolve_light_shadow_method(p_method, get_project_shadow_method(), is_vsm_available(), is_df_available(), is_rt_available(), read_ray_traced_shadows()) == RSE::LIGHT_SHADOW_METHOD_RAY_TRACED;
}

bool RendererVirtualShadowMapStorage::light_uses_vsm_fallback(RSE::LightShadowMethod p_method) {
	return resolve_light_shadow_method(p_method, get_project_shadow_method(), is_vsm_available(), is_df_available(), false, false) == RSE::LIGHT_SHADOW_METHOD_VIRTUAL;
}

bool RendererVirtualShadowMapStorage::report_rt_fallback() {
	const RTTierReason reason = get_rt_tier_reason();
	if (reason == RT_TIER_REASON_NONE || !vsm_rt_fallback_reported.set_if_clear()) {
		return false;
	}
	vsm_rt_fallback_lines.increment();
	print_line(format_rt_fallback_line(reason));
	return true;
}

uint32_t RendererVirtualShadowMapStorage::get_rt_fallback_line_count() {
	return vsm_rt_fallback_lines.get();
}

/* DISTANCE-FIELD SHADOWS (#214, plan §21.3 contract S7, GV-10) */

RendererVirtualShadowMapStorage::DFTierReason RendererVirtualShadowMapStorage::evaluate_df_tier(const DFTierInputs &p_inputs) {
	if (!p_inputs.forward_plus) {
		return DF_TIER_REASON_UNSUPPORTED_RENDERER;
	}
	if (!p_inputs.mesh_sdf_enabled) {
		return DF_TIER_REASON_MESH_SDF_DISABLED;
	}
	if (p_inputs.nextgi_hwrt && !p_inputs.keep_when_hwrt) {
		return DF_TIER_REASON_DROPPED_FOR_HWRT;
	}
	return DF_TIER_REASON_NONE;
}

const char *RendererVirtualShadowMapStorage::get_df_tier_reason_name(DFTierReason p_reason) {
	switch (p_reason) {
		case DF_TIER_REASON_NONE:
			return "NONE";
		case DF_TIER_REASON_UNSUPPORTED_RENDERER:
			return "UNSUPPORTED_RENDERER";
		case DF_TIER_REASON_MESH_SDF_DISABLED:
			return "MESH_SDF_DISABLED";
		case DF_TIER_REASON_DROPPED_FOR_HWRT:
			return "DROPPED_FOR_HWRT";
		default:
			return "INVALID";
	}
}

String RendererVirtualShadowMapStorage::format_df_fallback_line(DFTierReason p_reason) {
	return vformat("DF Shadows: distance-field shadows are not available (reason=%s); lights fall back to the primary shadow method.", get_df_tier_reason_name(p_reason));
}

void RendererVirtualShadowMapStorage::set_df_nextgi_hwrt(bool p_hwrt) {
	vsm_df_nextgi_hwrt.set_to(p_hwrt);
}

RendererVirtualShadowMapStorage::DFTierReason RendererVirtualShadowMapStorage::get_df_tier_reason() {
	DFTierInputs inputs;
	inputs.forward_plus = get_tier_reason() != TIER_REASON_UNSUPPORTED_RENDERER;
	inputs.nextgi_hwrt = vsm_df_nextgi_hwrt.is_set();
	ProjectSettings *settings = ProjectSettings::get_singleton();
	if (settings != nullptr) {
		const StringName gen_name = "rendering/global_illumination/mesh_sdf/generate";
		if (settings->has_setting(gen_name)) {
			inputs.mesh_sdf_enabled = bool(settings->get_setting_with_override(gen_name));
		}
		const StringName keep_name = "rendering/global_illumination/mesh_sdf/keep_when_hwrt";
		if (settings->has_setting(keep_name)) {
			inputs.keep_when_hwrt = bool(settings->get_setting_with_override(keep_name));
		}
	}
	return evaluate_df_tier(inputs);
}

bool RendererVirtualShadowMapStorage::light_uses_df(RSE::LightShadowMethod p_method) {
	return resolve_light_shadow_method(p_method, get_project_shadow_method(), is_vsm_available(), is_df_available()) == RSE::LIGHT_SHADOW_METHOD_DISTANCE_FIELD;
}

bool RendererVirtualShadowMapStorage::report_df_fallback() {
	const DFTierReason reason = get_df_tier_reason();
	if (reason == DF_TIER_REASON_NONE || !vsm_df_fallback_reported.set_if_clear()) {
		return false;
	}
	vsm_df_fallback_lines.increment();
	print_line(format_df_fallback_line(reason));
	return true;
}

uint32_t RendererVirtualShadowMapStorage::get_df_fallback_line_count() {
	return vsm_df_fallback_lines.get();
}

uint32_t RendererVirtualShadowMapStorage::df_read_max_lights(PoolQuality p_quality) {
	ProjectSettings *settings = ProjectSettings::get_singleton();
	int64_t value = -1;
	if (settings != nullptr && settings->has_setting(SETTING_DF_MAX_LIGHTS)) {
		value = int64_t(settings->get_setting_with_override(SETTING_DF_MAX_LIGHTS));
	}
	return df_effective_max_lights(value, p_quality);
}

float RendererVirtualShadowMapStorage::df_directional_handoff_start(float p_start, float p_distance, float p_shadow_max_distance, bool p_df_available) {
	if (!p_df_available || !(p_distance > 0.0f)) {
		return 0.0f;
	}
	const float effective_start = p_start > 0.0f ? p_start : p_shadow_max_distance;
	if (!(effective_start > 0.0f) || !(p_distance > effective_start)) {
		return 0.0f;
	}
	return effective_start;
}

float RendererVirtualShadowMapStorage::df_directional_blend(float p_depth, float p_start, float p_distance) {
	if (!Math::is_finite(p_depth) || !(p_start > 0.0f) || !(p_distance > p_start)) {
		return 0.0f;
	}
	const float blend_lo = p_start * (1.0f - DF_BLEND_BAND_FRACTION);
	const float denom = MAX(p_start - blend_lo, 1e-4f);
	const float u = CLAMP((p_depth - blend_lo) / denom, 0.0f, 1.0f);
	return u * u * (3.0f - 2.0f * u);
}

bool RendererVirtualShadowMapStorage::df_directional_caster_culled(const AABB &p_box, const Vector3 &p_camera_position, float p_handoff_start) {
	if (!(p_handoff_start > 0.0f)) {
		return false;
	}
	const Vector3 bmin = p_box.position;
	const Vector3 bmax = p_box.position + p_box.size;
	const Vector3 closest(
			CLAMP(p_camera_position.x, bmin.x, bmax.x),
			CLAMP(p_camera_position.y, bmin.y, bmax.y),
			CLAMP(p_camera_position.z, bmin.z, bmax.z));
	return float(closest.distance_squared_to(p_camera_position)) > p_handoff_start * p_handoff_start;
}

float RendererVirtualShadowMapStorage::df_cone_visibility_step(float p_sdf, float p_t, float p_cone_tan, float p_min_radius) {
	if (p_sdf <= 0.0f) {
		return 0.0f;
	}
	const float cone_r = MAX(p_cone_tan * p_t, MAX(p_min_radius, 1e-4f));
	const float u = CLAMP(p_sdf / cone_r, 0.0f, 1.0f);
	return u * u * (3.0f - 2.0f * u);
}

float RendererVirtualShadowMapStorage::df_cone_trace_analytic_sphere(const Vector3 &p_origin, const Vector3 &p_dir, float p_tmax, float p_cone_tan, const Vector3 &p_sphere_center, float p_sphere_radius, uint32_t p_max_steps, float p_voxel_size) {
	if (!(p_tmax > 0.0f) || !(p_dir.length_squared() > 1e-12f)) {
		return 1.0f;
	}
	const Vector3 dir = p_dir.normalized();
	const float cone_tan = MAX(p_cone_tan, DF_MIN_CONE_TAN);
	const float voxel = MAX(p_voxel_size, 1e-3f);
	const float band = 0.5f * voxel;
	float t = 0.0f;
	float vis = 1.0f;
	for (uint32_t step = 0; step < MAX(p_max_steps, 1u) && t < p_tmax; step++) {
		const Vector3 p = p_origin + dir * t;
		const float d = float(p.distance_to(p_sphere_center)) - p_sphere_radius;
		const float surface_d = d - band;
		if (surface_d <= 0.0f) {
			return 0.0f;
		}
		if (t > 0.0f) {
			vis = MIN(vis, df_cone_visibility_step(surface_d, t, cone_tan, band));
			if (vis <= 0.005f) {
				return 0.0f;
			}
		}
		t += MAX(d, 0.25f * voxel);
	}
	return CLAMP(vis, 0.0f, 1.0f);
}

float RendererVirtualShadowMapStorage::df_upsample_2x2(float p_depth, const Vector3 &p_normal, const Vector2 &p_frac, const float p_tap_mask[4], const float p_tap_depth[4], const Vector3 p_tap_normal[4]) {
	const float fx = CLAMP(float(p_frac.x), 0.0f, 1.0f);
	const float fy = CLAMP(float(p_frac.y), 0.0f, 1.0f);
	const float b[4] = {
		(1.0f - fx) * (1.0f - fy),
		fx * (1.0f - fy),
		(1.0f - fx) * fy,
		fx * fy,
	};
	const float inv_depth = 1.0f / MAX(p_depth, 0.05f);
	float w_sum = 0.0f;
	float v_sum = 0.0f;
	float best_depth_err = 1.0e30f;
	float fallback_mask = 1.0f;
	bool any_valid = false;
	for (uint32_t i = 0; i < 4; i++) {
		const float td = p_tap_depth[i];
		if (!(td > 0.0f)) {
			continue;
		}
		any_valid = true;
		const float rel_depth = std::fabs(td - p_depth) * inv_depth;
		if (rel_depth < best_depth_err) {
			best_depth_err = rel_depth;
			fallback_mask = p_tap_mask[i];
		}
		const float w_depth = std::exp(-rel_depth * 32.0f);
		const float ndot = MAX(float(p_normal.dot(p_tap_normal[i])), 0.0f);
		const float ndot2 = ndot * ndot;
		const float w_normal = ndot2 * ndot2;
		const float w = b[i] * w_depth * w_normal;
		w_sum += w;
		v_sum += w * p_tap_mask[i];
	}
	if (!any_valid) {
		return 1.0f;
	}
	return w_sum > 1e-5f ? CLAMP(v_sum / w_sum, 0.0f, 1.0f) : CLAMP(fallback_mask, 0.0f, 1.0f);
}

void RendererVirtualShadowMapStorage::set_startup_state(TierReason p_reason, ShadowMethod p_project, bool p_dev_switch) {
	vsm_tier_reason.set(uint32_t(p_reason));
	vsm_project_method.set(uint32_t(p_project));
	vsm_dev_switch.set_to(p_dev_switch);
	vsm_state_set.set();
}

void RendererVirtualShadowMapStorage::reset_startup_state() {
	set_startup_state(TIER_REASON_UNSUPPORTED_RENDERER, DEFAULT_SHADOW_METHOD, false);
	vsm_state_set.clear();
	// A renderer created after this one reports its own fallback line and warnings once again.
	vsm_fallback_reported.clear();
	vsm_df_fallback_reported.clear();
	vsm_rt_fallback_reported.clear();
	vsm_df_nextgi_hwrt.clear();
	vsm_unimplemented_warned.set(0);
	reset_frame_stats();
}

RendererVirtualShadowMapStorage::TierReason RendererVirtualShadowMapStorage::get_tier_reason() {
	return TierReason(vsm_tier_reason.get());
}

RendererVirtualShadowMapStorage::ShadowMethod RendererVirtualShadowMapStorage::get_project_shadow_method() {
	return ShadowMethod(vsm_project_method.get());
}

bool RendererVirtualShadowMapStorage::is_dev_switch_forcing() {
	return vsm_dev_switch.is_set();
}

bool RendererVirtualShadowMapStorage::light_uses_vsm(RSE::LightShadowMethod p_method) {
	return resolve_light_shadow_method(p_method, get_project_shadow_method(), is_vsm_available(), is_df_available(), is_rt_available(), read_ray_traced_shadows()) == RSE::LIGHT_SHADOW_METHOD_VIRTUAL;
}

bool RendererVirtualShadowMapStorage::report_fallback() {
	const TierReason reason = get_tier_reason();
	if (reason == TIER_REASON_NONE || !vsm_fallback_reported.set_if_clear()) {
		return false;
	}
	vsm_fallback_lines.increment();
	print_line(format_fallback_line(reason));
	return true;
}

void RendererVirtualShadowMapStorage::note_light_shadow_method(RSE::LightShadowMethod p_method) {
	if (uint32_t(p_method) >= RSE::LIGHT_SHADOW_METHOD_MAX) {
		return;
	}
	if (!is_light_shadow_method_implemented(p_method)) {
		const uint32_t bit = 1u << uint32_t(p_method);
		if ((vsm_unimplemented_warned.bit_or(bit) & bit) == 0) {
			vsm_unimplemented_warnings.increment();
			WARN_PRINT(vformat("The %s light shadow method is not implemented yet; lights with it use the project's shadow method (rendering/lights_and_shadows/shadow_method).", get_light_shadow_method_name(p_method)));
		}
	}
	const bool df_avail = is_df_available();
	const bool rt_avail = is_rt_available();
	const bool project_rt = read_ray_traced_shadows();
	if (p_method == RSE::LIGHT_SHADOW_METHOD_DISTANCE_FIELD && !df_avail) {
		report_df_fallback();
	}
	if (p_method == RSE::LIGHT_SHADOW_METHOD_RAY_TRACED && !rt_avail) {
		report_rt_fallback();
	}
	if (light_shadow_method_wants_virtual(p_method, get_project_shadow_method(), df_avail, rt_avail, project_rt)) {
		report_fallback();
	}
}

void RendererVirtualShadowMapStorage::report_project_shadow_method(bool p_print) {
	if (!vsm_state_set.is_set()) {
		// No Forward+ storage (Mobile, Compatibility, the dummy renderer): the tier reason stays
		// UNSUPPORTED_RENDERER, and the project's method still decides whether lights wanted VSM.
		vsm_project_method.set(uint32_t(read_project_shadow_method()));
	}
	if (p_print && read_ray_traced_shadows()) {
		report_rt_fallback();
	}
	if (p_print && get_project_shadow_method() == SHADOW_METHOD_VIRTUAL) {
		report_fallback();
	}
}

uint32_t RendererVirtualShadowMapStorage::get_unimplemented_warning_count() {
	return vsm_unimplemented_warnings.get();
}

uint32_t RendererVirtualShadowMapStorage::get_fallback_line_count() {
	return vsm_fallback_lines.get();
}

RendererVirtualShadowMapStorage::ShadowMethod RendererVirtualShadowMapStorage::read_project_shadow_method() {
	ProjectSettings *settings = ProjectSettings::get_singleton();
	const StringName name = "rendering/lights_and_shadows/shadow_method";
	if (settings == nullptr || !settings->has_setting(name)) {
		return DEFAULT_SHADOW_METHOD;
	}
	const int64_t value = settings->get_setting_with_override(name);
	return value == int64_t(SHADOW_METHOD_VIRTUAL) ? SHADOW_METHOD_VIRTUAL : SHADOW_METHOD_ATLAS;
}

RendererVirtualShadowMapStorage::Scalability RendererVirtualShadowMapStorage::default_scalability(PoolQuality p_quality) {
	const PoolQuality q = p_quality < POOL_QUALITY_MAX ? p_quality : DEFAULT_QUALITY;
	Scalability values;
	values.max_physical_pages = pool_quality_pages(q);
	values.lod_bias_directional = q == POOL_QUALITY_LOW ? 1 : 0;
	values.lod_bias_local = values.lod_bias_directional;
	values.lod_bias_directional_moving = values.lod_bias_directional + 1;
	values.lod_bias_local_moving = values.lod_bias_local + 1;
	values.distant_light_screen_radius = default_distant_light_screen_radius(q);
	return values;
}

RendererVirtualShadowMapStorage::Scalability RendererVirtualShadowMapStorage::clamp_scalability(const Scalability &p_values) {
	Scalability values = p_values;
	values.max_physical_pages = CLAMP(values.max_physical_pages, MIN_PHYSICAL_PAGES, POOL_MAX_PAGES);
	values.lod_bias_directional = CLAMP(values.lod_bias_directional, -MAX_SETTING_LOD_BIAS, MAX_SETTING_LOD_BIAS);
	values.lod_bias_local = CLAMP(values.lod_bias_local, -MAX_SETTING_LOD_BIAS, MAX_SETTING_LOD_BIAS);
	values.lod_bias_directional_moving = CLAMP(values.lod_bias_directional_moving, -MAX_SETTING_LOD_BIAS, MAX_SETTING_LOD_BIAS);
	values.lod_bias_local_moving = CLAMP(values.lod_bias_local_moving, -MAX_SETTING_LOD_BIAS, MAX_SETTING_LOD_BIAS);
	values.distant_light_screen_radius = Math::is_nan(values.distant_light_screen_radius) ? 0.0f : CLAMP(values.distant_light_screen_radius, 0.0f, 1.0f);
	return values;
}

static int64_t _read_preset_setting(const char *p_setting, RendererVirtualShadowMapStorage::PoolQuality p_quality, int64_t p_default) {
	ProjectSettings *settings = ProjectSettings::get_singleton();
	if (settings == nullptr) {
		return p_default;
	}
	const StringName name = String(p_setting) + "." + RendererVirtualShadowMapStorage::pool_quality_name(p_quality);
	if (!settings->has_setting(name)) {
		return p_default;
	}
	return settings->get_setting(name);
}

static float _read_preset_setting_float(const char *p_setting, RendererVirtualShadowMapStorage::PoolQuality p_quality, float p_default) {
	ProjectSettings *settings = ProjectSettings::get_singleton();
	if (settings == nullptr) {
		return p_default;
	}
	const StringName name = String(p_setting) + "." + RendererVirtualShadowMapStorage::pool_quality_name(p_quality);
	if (!settings->has_setting(name)) {
		return p_default;
	}
	return float(settings->get_setting(name));
}

RendererVirtualShadowMapStorage::Scalability RendererVirtualShadowMapStorage::read_scalability(PoolQuality p_quality) {
	const Scalability defaults = default_scalability(p_quality);
	Scalability values;
	values.max_physical_pages = uint32_t(CLAMP(_read_preset_setting(SETTING_MAX_PHYSICAL_PAGES, p_quality, defaults.max_physical_pages), int64_t(0), int64_t(UINT32_MAX)));
	values.lod_bias_directional = int32_t(CLAMP(_read_preset_setting(SETTING_LOD_BIAS_DIRECTIONAL, p_quality, defaults.lod_bias_directional), int64_t(INT32_MIN), int64_t(INT32_MAX)));
	values.lod_bias_local = int32_t(CLAMP(_read_preset_setting(SETTING_LOD_BIAS_LOCAL, p_quality, defaults.lod_bias_local), int64_t(INT32_MIN), int64_t(INT32_MAX)));
	values.lod_bias_directional_moving = int32_t(CLAMP(_read_preset_setting(SETTING_LOD_BIAS_DIRECTIONAL_MOVING, p_quality, defaults.lod_bias_directional_moving), int64_t(INT32_MIN), int64_t(INT32_MAX)));
	values.lod_bias_local_moving = int32_t(CLAMP(_read_preset_setting(SETTING_LOD_BIAS_LOCAL_MOVING, p_quality, defaults.lod_bias_local_moving), int64_t(INT32_MIN), int64_t(INT32_MAX)));
	values.distant_light_screen_radius = _read_preset_setting_float(SETTING_DISTANT_LIGHT_SCREEN_RADIUS, p_quality, defaults.distant_light_screen_radius);
	return clamp_scalability(values);
}

RendererVirtualShadowMapStorage::PoolQuality RendererVirtualShadowMapStorage::read_quality() {
	ProjectSettings *settings = ProjectSettings::get_singleton();
	const StringName name = SETTING_QUALITY;
	if (settings == nullptr || !settings->has_setting(name)) {
		return DEFAULT_QUALITY;
	}
	const int64_t value = settings->get_setting_with_override(name);
	return (value >= 0 && value < int64_t(POOL_QUALITY_MAX)) ? PoolQuality(value) : DEFAULT_QUALITY;
}

// GodotNext: vsm_local_lights (#216).
float RendererVirtualShadowMapStorage::local_light_projected_radius(const Vector3 &p_view_position, float p_radius, const Projection &p_projection) {
	if (!(p_radius > 0.0f)) {
		return 0.0f;
	}
	const float scale_x = Math::abs(float(p_projection.columns[0][0]));
	const float scale_y = Math::abs(float(p_projection.columns[1][1]));
	const float proj_scale = MAX(scale_x, scale_y);
	if (!(proj_scale > 0.0f)) {
		return 1.0f;
	}
	if (p_projection.is_orthogonal()) {
		return 0.5f * p_radius * proj_scale;
	}
	const float dist = float(p_view_position.length());
	if (!(dist > p_radius)) {
		return 1.0f;
	}
	return 0.5f * (p_radius / dist) * proj_scale;
}

bool RendererVirtualShadowMapStorage::is_local_light_distant(float p_screen_radius, float p_threshold) {
	return p_threshold > 0.0f && p_screen_radius < p_threshold;
}

int32_t RendererVirtualShadowMapStorage::moving_lod_bias(int32_t p_static_bias, int32_t p_moving_bias, uint64_t p_frames_since_moved) {
	const int32_t delta = p_moving_bias - p_static_bias;
	if (delta == 0 || p_frames_since_moved == NEVER_MOVED) {
		return 0;
	}
	const uint64_t steps = p_frames_since_moved / MOVING_DECAY_FRAMES;
	const int32_t magnitude = delta > 0 ? delta : -delta;
	if (steps >= uint64_t(magnitude)) {
		return 0;
	}
	return delta > 0 ? delta - int32_t(steps) : delta + int32_t(steps);
}

uint64_t RendererVirtualShadowMapStorage::note_light_motion(RID p_light_instance, const Transform3D &p_transform) {
	LightMaps *maps = light_maps.getptr(p_light_instance);
	if (maps == nullptr) {
		return NEVER_MOVED;
	}
	if (!maps->motion_valid) {
		maps->motion_transform = p_transform;
		maps->motion_valid = true;
	} else if (maps->motion_transform != p_transform) {
		maps->motion_transform = p_transform;
		maps->moved_frame = frame;
	}
	if (maps->moved_frame == NEVER_MOVED) {
		return NEVER_MOVED;
	}
	return frame >= maps->moved_frame ? frame - maps->moved_frame : 0;
}

uint64_t RendererVirtualShadowMapStorage::get_frame_stat(FrameStat p_stat) {
	ERR_FAIL_UNSIGNED_INDEX_V(p_stat, FRAME_STAT_MAX, 0);
	return vsm_frame_stats[p_stat].get();
}

void RendererVirtualShadowMapStorage::publish_frame_stats(const uint32_t *p_view_states, uint32_t p_view_count) {
	if (p_view_states == nullptr || p_view_count == 0) {
		return;
	}
	uint64_t requested = 0;
	uint64_t rerendered = 0;
	uint64_t overflow = 0;
	for (uint32_t view = 0; view < p_view_count; view++) {
		const uint32_t *state = p_view_states + uint64_t(view) * STATE_VIEW_END;
		requested += state[STATE_REQUESTS];
		rerendered += state[STATE_DIRTY];
		overflow += state[STATE_OVERFLOW];
	}
	// The pool after the frame's last view: pages kept for, given to or cached for an entry. The update pass
	// counts a cached page before the assign pass may give it to a new request (STATE_STOLEN).
	const uint32_t *last = p_view_states + uint64_t(p_view_count - 1) * STATE_VIEW_END;
	const uint64_t held = uint64_t(last[STATE_KEPT]) + uint64_t(last[STATE_NEW]) + uint64_t(last[STATE_CACHED]);
	const uint64_t stolen = MIN(uint64_t(last[STATE_STOLEN]), uint64_t(last[STATE_CACHED]));
	vsm_frame_stats[FRAME_STAT_ALLOCATED].set(held - stolen);
	vsm_frame_stats[FRAME_STAT_REQUESTED].set(requested);
	vsm_frame_stats[FRAME_STAT_RERENDERED].set(rerendered);
	vsm_frame_stats[FRAME_STAT_OVERFLOW].set(overflow);
}

void RendererVirtualShadowMapStorage::reset_frame_stats() {
	for (uint32_t i = 0; i < FRAME_STAT_MAX; i++) {
		vsm_frame_stats[i].set(0);
	}
}

/* PROJECTION AND SMRT SOFT SHADOWS (#222) */

// GodotNext: vsm_projection (#222, plan §21.3 contract S6). CPU models of vsm_smrt_inc.glsl.

static_assert(RendererVirtualShadowMapStorage::smrt_preset_rays(RendererVirtualShadowMapStorage::POOL_QUALITY_LOW) * RendererVirtualShadowMapStorage::smrt_preset_steps(RendererVirtualShadowMapStorage::POOL_QUALITY_LOW) == 8, "Low: Godot's Soft Very Low PCSS reads 4 + 4 texels.");
static_assert(RendererVirtualShadowMapStorage::smrt_preset_rays(RendererVirtualShadowMapStorage::POOL_QUALITY_MEDIUM) * RendererVirtualShadowMapStorage::smrt_preset_steps(RendererVirtualShadowMapStorage::POOL_QUALITY_MEDIUM) == 16, "Medium: Godot's Soft Low PCSS reads 8 + 8 texels.");
static_assert(RendererVirtualShadowMapStorage::smrt_preset_rays(RendererVirtualShadowMapStorage::POOL_QUALITY_HIGH) * RendererVirtualShadowMapStorage::smrt_preset_steps(RendererVirtualShadowMapStorage::POOL_QUALITY_HIGH) == 24, "High: Godot's Soft Medium PCSS reads 12 + 12 texels.");
static_assert(RendererVirtualShadowMapStorage::smrt_preset_rays(RendererVirtualShadowMapStorage::POOL_QUALITY_EPIC) * RendererVirtualShadowMapStorage::smrt_preset_steps(RendererVirtualShadowMapStorage::POOL_QUALITY_EPIC) == 48, "Epic: Godot's Soft High PCSS reads 24 + 24 texels.");
static_assert(RendererVirtualShadowMapStorage::SMRT_MAX_TEXELS <= float(RendererVirtualShadowMapStorage::PAGE_SIZE), "A ray reads at most the neighboring page.");

Vector2 RendererVirtualShadowMapStorage::smrt_disk(uint32_t p_ray, uint32_t p_rays, const Vector2 &p_noise) {
	const float count = float(MAX(p_rays, 1u));
	const float radius = std::sqrt(MIN((float(p_ray) + float(p_noise.x)) / count, 1.0f));
	float turn = float(p_ray) * 0.618034f + float(p_noise.y);
	turn = turn - std::floor(turn);
	const float angle = 6.2831853f * turn;
	return Vector2(std::cos(angle) * radius, std::sin(angle) * radius);
}

Vector2 RendererVirtualShadowMapStorage::smrt_square(uint32_t p_ray, uint32_t p_rays, const Vector2 &p_noise) {
	const float count = float(MAX(p_rays, 1u));
	float u = (float(p_ray) + float(p_noise.x)) / count;
	u = u - std::floor(u);
	float v = float(p_ray) * 0.618034f + float(p_noise.y);
	v = v - std::floor(v);
	return Vector2(u - 0.5f, v - 0.5f);
}

float RendererVirtualShadowMapStorage::smrt_jitter(uint32_t p_ray, const Vector2 &p_noise) {
	float jitter = (float(p_noise.x) + float(p_noise.y)) * 0.5f + float(p_ray) * 0.754878f;
	return jitter - std::floor(jitter);
}

float RendererVirtualShadowMapStorage::smrt_step(uint32_t p_step, uint32_t p_steps, float p_jitter, float p_first, float p_last) {
	const float t = (float(p_step) + p_jitter) / float(MAX(p_steps, 1u));
	if (!(p_last > p_first) || !(p_first > 0.0f)) {
		return p_first;
	}
	return p_first * std::pow(p_last / p_first, t);
}

float RendererVirtualShadowMapStorage::smrt_step_local(uint32_t p_step, uint32_t p_steps, float p_jitter, float p_first, float p_last) {
	const float t = (float(p_step) + p_jitter) / float(MAX(p_steps, 1u));
	if (!(p_last > p_first) || !(p_first > 0.0f)) {
		return p_first;
	}
	return p_first + (p_last - p_first) * (t * t);
}

float RendererVirtualShadowMapStorage::directional_tan_half_angle(float p_size) {
	// size = 1 - cos(d) for the angular diameter d: tan(d / 2) = sqrt((1 - cos d) / (1 + cos d)).
	const float size = CLAMP(p_size, 0.0f, 1.0f);
	return std::sqrt(size / (2.0f - size));
}

float RendererVirtualShadowMapStorage::directional_horizon_offset(float p_tan_half_angle) {
	const float t = MAX(p_tan_half_angle, 0.0f);
	const float t2 = t * t;
	return (2.0f * t2) / (1.0f + t2);
}

float RendererVirtualShadowMapStorage::local_horizon_offset(float p_radius, float p_distance) {
	const float r = MAX(p_radius, 0.0f);
	if (r <= 0.0f) {
		return 0.0f;
	}
	const float t = r / MAX(p_distance, 0.001f);
	return MAX(1.0f - 1.0f / std::sqrt(1.0f + t * t), 0.0f);
}

bool RendererVirtualShadowMapStorage::screen_space_receiver_sample_occluded(float p_ray_lin_z, float p_buf_lin_z, float p_footprint, float p_reach, float p_n_dot_v, float p_n_dot_l) {
	if (!(p_ray_lin_z > 0.0f) || !(p_buf_lin_z > 0.0f)) {
		return false;
	}
	const float dz = p_ray_lin_z - p_buf_lin_z;
	const float pixel_z_tol = CLAMP(p_footprint / MAX(p_n_dot_v, 0.15f), 0.002f, 0.10f * p_ray_lin_z);
	const float min_dz = MAX(0.0008f * p_reach, 0.002f) + 0.60f * pixel_z_tol + (1.0f - CLAMP(p_n_dot_l, 0.0f, 1.0f)) * 0.55f * p_footprint;
	const float max_dz = CLAMP(0.030f * p_reach, 0.04f, 1.0f);
	return dz > min_dz && dz < max_dz;
}

float RendererVirtualShadowMapStorage::screen_space_smart_bias_advance(float p_clear_dist, float p_footprint, float &r_bias_scale) {
	if (!(p_clear_dist > 0.0f)) {
		r_bias_scale = 1.0f;
		return 0.0f;
	}
	r_bias_scale = 0.45f;
	return MIN(p_clear_dist * 0.50f, p_footprint * 2.0f);
}

float RendererVirtualShadowMapStorage::clipmap_level_share(const MapData &p_map, const Vector2i &p_level_texel, uint32_t p_mip) {
	// From the camera to the texel's center. Every step here is exact in 32-bit floats for a point in the window, so the
	// GPU's copy gives the same share.
	const float x = std::fabs(float(p_level_texel.x - p_map.origin[0] * int32_t(PAGE_SIZE)) + 0.5f - p_map.rows[3][0]);
	const float y = std::fabs(float(p_level_texel.y - p_map.origin[1] * int32_t(PAGE_SIZE)) + 0.5f - p_map.rows[3][1]);
	// The camera is in the page after the window's middle, and the window at p_mip may end 2^p_mip - 1 pages early.
	const float border = float(PAGE_SIZE) * (float(PAGES_PER_SIDE / 2) - float(1u << p_mip));
	return CLAMP((border - MAX(x, y)) / float(CLIPMAP_BAND_PAGES * PAGE_SIZE), 0.0f, 1.0f);
}

bool RendererVirtualShadowMapStorage::clipmap_projection_select(const MapData *p_maps, uint32_t p_table_maps, const uint32_t *p_map_bias, uint32_t p_first, uint32_t p_count, const Vector2i &p_texel0, float p_footprint, int32_t p_lod_bias, uint32_t &r_level, uint32_t &r_mip, uint32_t p_light_flags, float p_level_noise) {
	// The same choice as mark_directional_point()'s fine requests, with the light's moving bias (#221) held by
	// level 0 and per-light resolution bias (#216).
	int32_t res_int_bias = 0;
	float res_scale = 1.0f;
	resolution_bias_parts(p_light_flags, res_int_bias, res_scale);
	const int32_t level_mip = clipmap_level_mip(p_footprint * res_scale, p_lod_bias + (p_first < p_table_maps ? p_maps[p_first].lod_bias : 0) + res_int_bias);
	for (uint32_t level = 0; level < p_count; level++) {
		const uint32_t map = p_first + level;
		if (map >= p_table_maps) {
			break;
		}
		const Vector2i origin(p_maps[map].origin[0], p_maps[map].origin[1]);
		const Vector2i level_texel = clipmap_level_texel(p_texel0, level);
		if (!clipmap_in_window(origin, level_texel, 0)) {
			continue;
		}
		uint32_t mip = biased_mip(level_mip - int32_t(level), 0);
		if (p_map_bias != nullptr) {
			mip = MIN(mip + overflow_bias_marked(p_map_bias[map]), MIP_COUNT - 1);
		}
		if (level + 1 == p_count) {
			while (mip > 0 && !clipmap_in_window(origin, level_texel, mip)) {
				mip--;
			}
		} else if (!clipmap_in_window(origin, level_texel, mip)) {
			continue;
		}
		const float share = level + 1 < p_count && level_mip <= int32_t(level) ? clipmap_level_share(p_maps[map], level_texel, mip) : 1.0f;
		if (share < 1.0f && !(p_level_noise < share)) {
			continue;
		}
		r_level = level;
		r_mip = mip;
		return true;
	}
	return false;
}

RendererVirtualShadowMapStorage::LookupResult RendererVirtualShadowMapStorage::clipmap_sample_level(const uint32_t *p_table, uint32_t p_table_maps, const MapData *p_maps, uint32_t p_first, uint32_t p_count, const Vector2i &p_texel0, uint32_t p_level, uint32_t p_mip, uint32_t &r_level) {
	for (uint32_t level = p_level; level < p_count; level++) {
		const uint32_t map = p_first + level;
		if (map >= p_table_maps) {
			break;
		}
		const uint32_t mip = uint32_t(MAX(int32_t(p_mip) - int32_t(level - p_level), 0));
		const Vector2i origin(p_maps[map].origin[0], p_maps[map].origin[1]);
		const LookupResult result = lookup_clipmap(p_table, p_table_maps, map, origin, clipmap_level_texel(p_texel0, level), mip, true);
		if (result.valid) {
			r_level = level;
			return result;
		}
	}
	return LookupResult();
}

RendererVirtualShadowMapStorage::LookupResult RendererVirtualShadowMapStorage::clipmap_receiver_page(const uint32_t *p_table, uint32_t p_table_maps, const MapData *p_maps, const uint32_t *p_map_bias, uint32_t p_first, uint32_t p_count, const Vector2i &p_texel0, float p_footprint, int32_t p_lod_bias, uint32_t p_light_flags, uint32_t p_level, uint32_t p_mip, uint32_t &r_level) {
	r_level = p_level;
	LookupResult result = clipmap_sample_level(p_table, p_table_maps, p_maps, p_first, p_count, p_texel0, p_level, p_mip, r_level);
	if (!result.valid || r_level + result.mip > p_level + p_mip) {
		// The picked page is missing (overflow, or a deferred draw). In a level's band the marking pass requested the
		// other level's page too: noise 0 and 1 give both levels there, and the picked one twice elsewhere.
		for (uint32_t pick = 0; pick < 2; pick++) {
			uint32_t level = 0;
			uint32_t mip = 0;
			if (!clipmap_projection_select(p_maps, p_table_maps, p_map_bias, p_first, p_count, p_texel0, p_footprint, p_lod_bias, level, mip, p_light_flags, float(pick)) || level == p_level) {
				continue;
			}
			const MapData &map = p_maps[p_first + level];
			const LookupResult other = lookup_clipmap(p_table, p_table_maps, p_first + level, Vector2i(map.origin[0], map.origin[1]), clipmap_level_texel(p_texel0, level), mip, true);
			if (other.valid && (!result.valid || level + other.mip < r_level + result.mip)) {
				result = other;
				r_level = level;
			}
		}
	}
	return result;
}

uint32_t RendererVirtualShadowMapStorage::face_projection_select(const MapData *p_maps, uint32_t p_table_maps, uint32_t p_map_base, uint32_t p_light_flags, const Vector3 &p_world, float &r_w) {
	const uint32_t count = (p_light_flags >> LIGHT_FLAGS_COUNT_SHIFT) & LIGHT_FLAGS_COUNT_MASK;
	uint32_t best = MAP_NONE;
	r_w = 0.0f;
	for (uint32_t face = 0; face < count; face++) {
		const uint32_t map = light_map(p_map_base, p_light_flags, face);
		if (map >= p_table_maps || p_maps[map].kind == MAP_KIND_MAX || p_maps[map].kind == MAP_KIND_DIRECTIONAL) {
			continue;
		}
		float w = 0.0f;
		uint32_t texel_x = 0;
		uint32_t texel_y = 0;
		if (face_texel(p_maps[map], p_world, w, texel_x, texel_y) && (best == MAP_NONE || w > r_w)) {
			best = map;
			r_w = w;
		}
	}
	return best;
}

float RendererVirtualShadowMapStorage::pool_depth(const ProjectionInput &p_in, uint32_t p_texel_x, uint32_t p_texel_y) {
	if (p_in.pool == nullptr || p_texel_x >= p_in.pool_width || p_texel_y >= p_in.pool_height) {
		return float(Math::INF);
	}
	const uint64_t layer = uint64_t(p_in.pool_width) * p_in.pool_height;
	const uint64_t index = uint64_t(p_texel_y) * p_in.pool_width + p_texel_x;
	return depth_unpack(MAX(p_in.pool[index], p_in.pool[layer + index]));
}

static bool _smrt_clipmap_depth(const RendererVirtualShadowMapStorage::ProjectionInput &p_in, uint32_t p_first, uint32_t p_count, const Vector2 &p_t, uint32_t p_level, uint32_t p_mip, float &r_stored, float &r_texel) {
	using VSM = RendererVirtualShadowMapStorage;
	const Vector2i texel0(int32_t(CLAMP(std::floor(float(p_t.x)), -1073741824.0f, 1073741824.0f)), int32_t(CLAMP(std::floor(float(p_t.y)), -1073741824.0f, 1073741824.0f)));
	uint32_t level = p_level;
	VSM::LookupResult result = VSM::clipmap_sample_level(p_in.table, p_in.table_maps, p_in.maps, p_first, p_count, texel0, p_level, p_mip, level);
	// A filter tap can cross back into the next finer window. Marking may
	// have requested only that level for the neighboring pixels. Prefer its
	// resident depth over a miss or a lower-resolution fallback.
	if (p_level > 0 && p_level < p_count && (!result.valid || level + result.mip > p_level + p_mip)) {
		const uint32_t finer = p_level - 1;
		const uint32_t map = p_first + finer;
		if (map < p_in.table_maps) {
			const Vector2i origin(p_in.maps[map].origin[0], p_in.maps[map].origin[1]);
			const VSM::LookupResult neighbor = VSM::lookup_clipmap(p_in.table, p_in.table_maps, map, origin, VSM::clipmap_level_texel(texel0, finer), p_mip, true);
			if (neighbor.valid && (!result.valid || finer + neighbor.mip < level + result.mip)) {
				result = neighbor;
				level = finer;
			}
		}
	}
	// A ray can also leave this level past its border, where the pixels request the next level only. Prefer that page
	// over a coarse mip of this level.
	const uint32_t next_mip = p_mip > 0 ? p_mip - 1 : 0;
	if (result.valid && p_level + 1 < p_count && level + result.mip > p_level + 1 + next_mip && p_first + p_level + 1 < p_in.table_maps) {
		const uint32_t map = p_first + p_level + 1;
		if (VSM::clipmap_level_share(p_in.maps[map - 1], VSM::clipmap_level_texel(texel0, p_level), p_mip) < 1.0f) {
			const Vector2i origin(p_in.maps[map].origin[0], p_in.maps[map].origin[1]);
			// Its page is at a finer mip if fewer of its pages overflowed, but no finer than its own bias. A page below
			// that is left from an earlier frame.
			const uint32_t marked_bias = p_in.map_bias != nullptr ? VSM::overflow_bias_marked(p_in.map_bias[map]) : 0;
			const VSM::LookupResult neighbor = VSM::lookup_clipmap(p_in.table, p_in.table_maps, map, origin, VSM::clipmap_level_texel(texel0, p_level + 1), marked_bias, true);
			if (neighbor.valid && p_level + 1 + neighbor.mip < level + result.mip) {
				result = neighbor;
				level = p_level + 1;
			}
		}
	}
	if (!result.valid) {
		return false;
	}
	r_texel = std::ldexp(1.0f, int32_t(level + result.mip) + VSM::CLIPMAP_TEXEL0_EXPONENT);
	r_stored = VSM::pool_depth(p_in, result.texel_x, result.texel_y);
	return true;
}

// The heights at which a ray enters (0 or less) and leaves the texel it is in, from its current height, in texels.
// p_to_center: from the ray to the texel's center.
static void _smrt_texel_span(const Vector2 &p_slope, const Vector2 &p_to_center, float &r_enter, float &r_leave) {
	const float inv_x = 1.0f / MAX(std::fabs(float(p_slope.x)), 1.0e-6f);
	const float inv_y = 1.0f / MAX(std::fabs(float(p_slope.y)), 1.0e-6f);
	const float center_x = SIGN(float(p_slope.x)) * float(p_to_center.x);
	const float center_y = SIGN(float(p_slope.y)) * float(p_to_center.y);
	r_enter = MAX((center_x - 0.5f) * inv_x, (center_y - 0.5f) * inv_y);
	r_leave = MIN((center_x + 0.5f) * inv_x, (center_y + 0.5f) * inv_y);
}

float RendererVirtualShadowMapStorage::smrt_facet_texel_share(float p_texel, float p_footprint) {
	return CLAMP(p_texel / MAX(p_footprint, 1.0e-6f) - 1.0f, 0.0f, 1.0f);
}

float RendererVirtualShadowMapStorage::smrt_facet_normal_radius(float p_share, float p_texel, float p_footprint) {
	return p_share * MIN(SMRT_FACET_NORMAL_TEXELS * p_texel / MAX(p_footprint, 1.0e-6f), SMRT_FACET_NORMAL_MAX_PIXELS);
}

Vector2i RendererVirtualShadowMapStorage::smrt_facet_normal_pixel(const Vector2 &p_noise, float p_radius) {
	return Vector2i(int32_t(std::round((float(p_noise.x) * 2.0f - 1.0f) * p_radius)), int32_t(std::round((float(p_noise.y) * 2.0f - 1.0f) * p_radius)));
}

Vector3 RendererVirtualShadowMapStorage::smrt_facet_nearby_normal(const Vector3 &p_delta, const Vector3 &p_normal, const Vector3 &p_nearby, float p_radius, float p_footprint) {
	const bool same_surface = Math::abs(float(p_delta.dot(p_normal))) <= MAX(p_radius, 1.0f) * p_footprint;
	return same_surface && float(p_nearby.dot(p_normal)) > SMRT_FACET_EDGE_COS ? p_nearby : p_normal;
}

float RendererVirtualShadowMapStorage::shadow_directional(const ProjectionInput &p_in, uint32_t p_map_base, uint32_t p_light_flags, const Vector3 &p_world, const Vector3 &p_normal, float p_tan_half_angle) {
	if (p_in.out_rays_traced != nullptr) {
		*p_in.out_rays_traced = 0;
	}
	const uint32_t count = (p_light_flags >> LIGHT_FLAGS_COUNT_SHIFT) & LIGHT_FLAGS_COUNT_MASK;
	const uint32_t first = light_map(p_map_base, p_light_flags, 0);
	if (p_in.table == nullptr || p_in.maps == nullptr || first >= p_in.table_maps || p_in.maps[first].kind != MAP_KIND_DIRECTIONAL) {
		return 1.0f;
	}
	const MapData &level0 = p_in.maps[first];
	// Row 2 is minus the light's Z axis: the light shines along it, and the light lies along -row 2.
	const Vector3 toward(-level0.rows[2][0], -level0.rows[2][1], -level0.rows[2][2]);
	const float n_dot_l = CLAMP(float(p_normal.dot(toward)), -1.0f, 1.0f);
	const Vector2i initial_texel0 = clipmap_texel0(level0, p_world);
	uint32_t level = 0;
	uint32_t mip = 0;
	if (!clipmap_projection_select(p_in.maps, p_in.table_maps, p_in.map_bias, first, count, initial_texel0, p_in.footprint, p_in.lod_bias, level, mip, p_light_flags, p_in.level_noise)) {
		return 1.0f;
	}
	// GodotNext: #319 Step 4. Skip SMRT where N.L + A <= 0 (exempting backlight/transmittance/SSS via
	// skip_backface = false and preserving grazing receivers lit by finite-size directional lights).
	if (p_in.skip_backface && n_dot_l + directional_horizon_offset(p_tan_half_angle) <= 0.0f) {
		return 0.0f;
	}
	// GodotNext: vsm_fog_translucency (#215). Resolve the resident page first so normal bias, PCF spacing
	// and SMRT reach scale to the actual resident mip (e.g. coarse pages under translucent SMRT or overflow).
	uint32_t resident_level = level;
	const LookupResult probe = clipmap_receiver_page(p_in.table, p_in.table_maps, p_in.maps, p_in.map_bias, first, count, initial_texel0, p_in.footprint, p_in.lod_bias, p_light_flags, level, mip, resident_level);
	if (!probe.valid) {
		return 1.0f;
	}
	level = resident_level;
	mip = probe.mip;
	const float texel = std::ldexp(1.0f, int32_t(level + mip) + CLIPMAP_TEXEL0_EXPONENT);
	const float bias_scale = CLAMP(p_in.bias_scale, 0.25f, 1.0f);
	const float offset = texel * SMRT_DIRECTIONAL_NORMAL_BIAS_TEXELS * bias_scale * std::sqrt(MAX(1.0f - n_dot_l * n_dot_l, 0.0f));
	const Vector3 receiver = p_world + p_normal * offset;
	Vector2 t(row_dot(level0.rows[0], receiver), row_dot(level0.rows[1], receiver));
	float depth = row_dot(level0.rows[2], receiver);
	// Level 0 texels per meter across the light.
	const float texels_per_meter = std::ldexp(1.0f, -CLIPMAP_TEXEL0_EXPONENT);
	const float scale = std::ldexp(1.0f, int32_t(level + mip));
	// Receiver tangent-plane depth slope per meter along the clipmap's X and Y axes.
	const Vector3 lx(level0.rows[0][0] * level0.texel_scale, level0.rows[0][1] * level0.texel_scale, level0.rows[0][2] * level0.texel_scale);
	const Vector3 ly(level0.rows[1][0] * level0.texel_scale, level0.rows[1][1] * level0.texel_scale, level0.rows[1][2] * level0.texel_scale);
	const float inv_ndl = n_dot_l > 0.0f ? (1.0f / MAX(n_dot_l, 0.4f / SMRT_DIRECTIONAL_MAX_SLOPE)) : 0.0f;
	Vector2 rp_slope(
			CLAMP(float(p_normal.dot(lx)) * inv_ndl, -SMRT_DIRECTIONAL_MAX_SLOPE, SMRT_DIRECTIONAL_MAX_SLOPE),
			CLAMP(float(p_normal.dot(ly)) * inv_ndl, -SMRT_DIRECTIONAL_MAX_SLOPE, SMRT_DIRECTIONAL_MAX_SLOPE));

	if (p_in.prefiltered_distant && prefiltered_distant_level(level, count)) {
		return prefiltered_distant(p_in, first, count, t, depth, level, mip);
	}
	if (p_in.rays == 0 || !(p_tan_half_angle > 0.0f)) {
		// One 2 x 2 filtered tap on the sampled level and mip with uphill receiver-plane depth projection.
		const Vector2 grid = t / scale - Vector2(0.5f, 0.5f);
		const Vector2 base(std::floor(float(grid.x)), std::floor(float(grid.y)));
		const Vector2 f = grid - base;
		float lit = 0.0f;
		for (uint32_t corner = 0; corner < 4; corner++) {
			const Vector2 offset_c(float(corner & 1u), float(corner >> 1u));
			const Vector2 sample_t = (base + offset_c + Vector2(0.5f, 0.5f)) * scale;
			const Vector2 delta_tx = (sample_t - t) / scale;
			const float corner_depth = depth + MIN(float(rp_slope.x * delta_tx.x) + float(rp_slope.y * delta_tx.y), 0.0f) * texel;
			const float weight = ((corner & 1u) != 0u ? float(f.x) : 1.0f - float(f.x)) * ((corner >> 1u) != 0u ? float(f.y) : 1.0f - float(f.y));
			float stored = 0.0f;
			float sample_texel = texel;
			const bool occluded = _smrt_clipmap_depth(p_in, first, count, sample_t, level, mip, stored, sample_texel) && (stored < corner_depth - sample_texel * SMRT_DEPTH_BIAS_TEXELS);
			lit += occluded ? 0.0f : weight;
		}
		return lit;
	}

	const uint32_t rays = MIN(p_in.rays, SMRT_MAX_RAYS);
	const uint32_t steps = CLAMP(p_in.steps, 1u, SMRT_MAX_STEPS);
	const float first_height = texel * SMRT_FIRST_STEP_TEXELS * bias_scale;
	const float depth_bias = SMRT_DEPTH_BIAS_TEXELS * (0.5f + 0.5f * bias_scale);
	const float level_extent = CLIPMAP_LEVEL0_EXTENT * scale;
	float sub_scale = CLAMP((n_dot_l - 0.15f) * 2.5f, 0.0f, 1.0f);
	float sub_width = 1.0f;
	float light = 1.0f;
	if (p_in.facet_normal != nullptr) { // vsm_smrt_dir_facet().
		const Vector3 &facet_normal = *p_in.facet_normal;
		const float facet_ndl = CLAMP(float(facet_normal.dot(toward)), -1.0f, 1.0f);
		const float share = p_in.facet_share * (1.0f - CLAMP((facet_ndl - SMRT_FACET_NDL_MIN) / (SMRT_FACET_NDL_MAX - SMRT_FACET_NDL_MIN), 0.0f, 1.0f));
		const float facet_offset = texel * SMRT_DIRECTIONAL_NORMAL_BIAS_TEXELS * (1.0f + (SMRT_FACET_NORMAL_BIAS_SCALE - 1.0f) * share) * bias_scale * std::sqrt(MAX(1.0f - facet_ndl * facet_ndl, 0.0f));
		const Vector3 facet_receiver = p_world + facet_normal * facet_offset;
		t = Vector2(row_dot(level0.rows[0], facet_receiver), row_dot(level0.rows[1], facet_receiver));
		depth = row_dot(level0.rows[2], facet_receiver);
		const float facet_inv_ndl = facet_ndl > 0.0f ? (1.0f / MAX(facet_ndl, 0.4f / SMRT_DIRECTIONAL_MAX_SLOPE)) : 0.0f;
		rp_slope = Vector2(
				CLAMP(float(facet_normal.dot(lx)) * facet_inv_ndl, -SMRT_DIRECTIONAL_MAX_SLOPE, SMRT_DIRECTIONAL_MAX_SLOPE),
				CLAMP(float(facet_normal.dot(ly)) * facet_inv_ndl, -SMRT_DIRECTIONAL_MAX_SLOPE, SMRT_DIRECTIONAL_MAX_SLOPE));
		sub_scale = facet_ndl > 0.0f ? CLAMP((facet_ndl - 0.15f) * 2.5f, 0.0f, 1.0f) : p_in.facet_share;
		sub_width = 1.0f + (SMRT_FACET_JITTER_TEXELS - 1.0f) * share;
		const auto in_map = [&]() -> bool { // vsm_smrt_facet_in_map().
			const Vector2 outward(float(facet_normal.dot(lx)), float(facet_normal.dot(ly)));
			float stored = 0.0f;
			float stored_texel = texel;
			if (_smrt_clipmap_depth(p_in, first, count, t, level, mip, stored, stored_texel)) {
				const Vector2 cell = t / (stored_texel * texels_per_meter);
				const Vector2 to_center = (Vector2(0.5f, 0.5f) - (cell - cell.floor())) * stored_texel;
				const float plane = depth + (float(outward.dot(to_center)) + facet_offset) / MIN(facet_ndl, -0.05f); // Not lifted.
				if (stored < MAX(depth, plane + stored_texel)) {
					return true;
				}
			}
			const Vector2 inward = t - outward * (SMRT_FACET_INWARD_TEXELS * scale / MAX(float(outward.length()), 1.0e-6f));
			return _smrt_clipmap_depth(p_in, first, count, inward, level, mip, stored, stored_texel) && stored < depth;
		};
		// vsm_smrt_facet_light().
		light = CLAMP(1.0f - (facet_ndl + SMRT_FACET_FINE_NDL * (1.0f - p_in.facet_share)) / SMRT_FACET_DARK_NDL, 0.0f, 1.0f);
		light += (1.0f - light) * CLAMP(p_in.facet_own_n_dot_l / SMRT_FACET_LIT_NDL, 0.0f, 1.0f);
		if (light < 1.0f && !in_map()) {
			light = 1.0f;
		}
		if (light <= 0.0f) {
			return 0.0f; // No ray needed.
		}
	}
	const Vector2 sub_noise(
			float(p_in.noise.x) + 0.381966f - std::floor(float(p_in.noise.x) + 0.381966f),
			float(p_in.noise.y) + 0.754878f - std::floor(float(p_in.noise.y) + 0.754878f));
	auto trace_ray = [&](uint32_t p_ray) -> bool {
		// Stratified sub-texel origin jitter on the receiver's tangent plane gives stochastic bilinear
		// anti-aliasing even for near-ground contact shadows whose penumbra is narrower than one texel.
		// Decorrelate from smrt_disk's radial stratification so X- and Z-aligned edges match, and clamp
		// tangent-plane depth shift to <= 0 (uphill only) so curved or bumpy NextGeo geometry never
		// projects behind its own depth buffer surface.
		const float sub_u = float(p_ray) * 0.7548777f + float(sub_noise.x);
		const float sub_v = float(p_ray) * 0.618034f + float(sub_noise.y);
		Vector2 sub_tx = Vector2(sub_u - std::floor(sub_u) - 0.5f, sub_v - std::floor(sub_v) - 0.5f) * sub_width;
		// Full width across the receiver's slope, faded along it at a grazing sun: see vsm_smrt_dir_trace_ray().
		const float rp_slope_sq = float(rp_slope.length_squared());
		if (rp_slope_sq > 1.0e-8f) {
			sub_tx -= rp_slope * (float(rp_slope.dot(sub_tx)) / rp_slope_sq * (1.0f - sub_scale));
		} else {
			sub_tx *= sub_scale;
		}
		const Vector2 ray_t = t + sub_tx * scale;
		const float ray_depth = depth + MIN(float(rp_slope.x * sub_tx.x) + float(rp_slope.y * sub_tx.y), 0.0f) * texel;
		// The ray's slope across the light: a point of the light's disk, in tangent units.
		const Vector2 slope = smrt_disk(p_ray, rays, p_in.noise) * p_tan_half_angle;
		float init_stored = 0.0f;
		float init_texel = texel;
		bool occluded = false;
		// The last texel read: whether the ray was behind its surface there, that surface's depth, the height at which
		// the ray leaves the texel, and its depth bias.
		bool prev_behind = false;
		float prev_stored = ray_depth;
		float prev_leave = 0.0f;
		float prev_bias = texel * depth_bias;
		float z_prev = ray_depth;
		if (_smrt_clipmap_depth(p_in, first, count, ray_t, level, mip, init_stored, init_texel)) {
			const float init_scale = init_texel * texels_per_meter;
			const Vector2 init_tx = ray_t / init_scale;
			const Vector2 init_delta_tx(0.5f - (float(init_tx.x) - std::floor(float(init_tx.x))), 0.5f - (float(init_tx.y) - std::floor(float(init_tx.y))));
			const float init_depth = ray_depth + MIN(float(rp_slope.x * init_delta_tx.x) + float(rp_slope.y * init_delta_tx.y), 0.0f) * init_texel;
			const float init_bias = init_texel * depth_bias;
			float init_enter = 0.0f;
			float init_leave = 0.0f;
			_smrt_texel_span(slope, init_delta_tx, init_enter, init_leave);
			prev_behind = init_stored < init_depth - init_bias;
			prev_stored = init_stored;
			prev_leave = init_leave * init_texel;
			prev_bias = init_bias;
			z_prev = init_depth;
			occluded = prev_behind && ray_depth - init_stored < prev_leave;
		}
		// How much the receiver's plane falls along the ray, per meter toward the light. Below -1 it rises faster than the
		// ray: toward a part of the light below the receiver's horizon. Whatever is there shadows, the receiver's own
		// surface too, so the plane test does not apply.
		const float plane_fall = float(rp_slope.dot(slope));
		const float slope_length = float(slope.length());
		// Steps inside the receiver's first texel would read the same depth again; start at a continuous 0.75
		// texel-heights so step heights do not jump across shadow texel boundaries.
		const float height_per_texel = texel / MAX(slope_length, 1.0e-6f);
		const float reach = SMRT_MAX_TEXELS * height_per_texel;
		const float last_height = MAX(MIN(reach, 4.0f * level_extent), first_height);
		const float start_height = CLAMP(0.75f * height_per_texel, first_height, last_height);
		const float jitter = smrt_jitter(p_ray, p_in.noise);
		for (uint32_t step = 0; step < steps && !occluded; step++) {
			const bool last_step = step + 1u == steps;
			float height = smrt_step(step, steps, jitter, start_height, last_height);
			if (last_step && prev_behind) {
				// Still behind a surface: go on to where the ray passes it.
				height = MAX(height, MIN(ray_depth - prev_stored, reach));
			}
			const float z_curr = ray_depth - height;
			const Vector2 sample_t = ray_t + slope * (height * texels_per_meter);
			float stored = 0.0f;
			float sample_texel = texel;
			if (_smrt_clipmap_depth(p_in, first, count, sample_t, level, mip, stored, sample_texel)) {
				const float bias = sample_texel * depth_bias;
				const float sample_scale = sample_texel * texels_per_meter;
				const Vector2 sample_tx = sample_t / sample_scale;
				const Vector2 to_center(0.5f - (float(sample_tx.x) - std::floor(float(sample_tx.x))), 0.5f - (float(sample_tx.y) - std::floor(float(sample_tx.y))));
				// A texel holds the depth at its center. Where the receiver's plane is nearer to the light there than the
				// ray is, only a blocker above the plane counts.
				const float plane_step = float(rp_slope.dot(to_center)) * sample_texel;
				const float plane = plane_fall < -1.0f ? ray_depth : ray_depth + MIN(plane_fall * height + plane_step, 0.0f);
				const bool behind = stored < MIN(z_curr, plane) - bias;
				float enter = 0.0f;
				float leave = 0.0f;
				_smrt_texel_span(slope, to_center, enter, leave);
				leave = height + leave * sample_texel;
				const float entry_height = MAX(height + enter * sample_texel, 0.0f);
				// Nothing is known between the last texel and this one. A surface seen in only one of them is taken to end
				// halfway.
				const float middle = 0.5f * (prev_leave + entry_height);
				if (behind) {
					// The ray passes the surface before it leaves the texel.
					occluded = ray_depth - stored < leave;
				} else {
					// The ray is above this surface. Coming from behind another one, a lower blocker revealed at its
					// silhouette may already be below the previous step: keep it separate from the receiver with its plane,
					// a slope of 4 over the ray's offset and one texel. Else the ray passed the surface after the middle,
					// clamped to 2 texels backward and adjusted for the receiver's slope so concave ground does not shadow itself.
					const float receiver_bound = ray_depth - 4.0f * (height * slope_length + sample_texel);
					const float mid_hit = MAX(middle, entry_height - 2.0f * sample_texel / MAX(slope_length, 1.0e-6f));
					const float mid_limit = plane_fall < -1.0f ? (ray_depth - mid_hit) : MIN(ray_depth - mid_hit, plane - mid_hit * (1.0f + MIN(plane_fall, 0.0f)));
					const float limit = prev_behind ? MAX(z_prev, receiver_bound) : MIN(z_prev, mid_limit);
					occluded = stored < limit - (prev_behind ? MIN(bias, prev_bias) : bias) && stored < plane - bias;
				}
				if (prev_behind && (ray_depth - prev_stored < middle || prev_stored > plane - bias)) {
					// The ray passed the last surface before the middle, or before the receiver's plane rose above it.
					occluded = true;
				}
				prev_behind = behind;
				prev_stored = stored;
				prev_leave = leave;
				prev_bias = bias;
				z_prev = z_curr;
			}
		}
		// Without a page to read at its last step, a ray stays behind the surface it was behind.
		occluded = occluded || prev_behind;
		return !occluded;
	};
	// GodotNext: #319 Step 3. Trace 2 stratified probe rays first; trace the remaining rays only when
	// the two probes disagree or the tile is classified penumbra.
	uint32_t lit = 0;
	uint32_t traced = 0;
	if (p_in.adaptive_rays && !p_in.penumbra_tile && rays > 2u) {
		const bool p0 = trace_ray(0u);
		const bool p1 = trace_ray(rays - 1u);
		lit = (p0 ? 1u : 0u) + (p1 ? 1u : 0u);
		traced = 2u;
		if (p0 == p1) {
			if (p_in.out_rays_traced != nullptr) {
				*p_in.out_rays_traced = traced;
			}
			return p0 ? light : 0.0f;
		}
		for (uint32_t ray = 1u; ray + 1u < rays; ray++) {
			lit += trace_ray(ray) ? 1u : 0u;
		}
		traced = rays;
	} else {
		for (uint32_t ray = 0u; ray < rays; ray++) {
			lit += trace_ray(ray) ? 1u : 0u;
		}
		traced = rays;
	}
	if (p_in.out_rays_traced != nullptr) {
		*p_in.out_rays_traced = traced;
	}
	return light * float(lit) / float(rays);
}

float RendererVirtualShadowMapStorage::prefiltered_distant(const ProjectionInput &p_in, uint32_t p_first, uint32_t p_count, const Vector2 &p_t, float p_depth, uint32_t p_level, uint32_t p_mip) {
	const float scale = std::ldexp(1.0f, int32_t(p_level + p_mip));
	const float texel = std::ldexp(1.0f, int32_t(p_level + p_mip) + CLIPMAP_TEXEL0_EXPONENT);
	const Vector2 grid = p_t / scale - Vector2(0.5f, 0.5f);
	const float half_block = float(PREFILTERED_DISTANT_TAPS / 2 - 1);
	const Vector2 base(std::floor(float(grid.x)) - half_block, std::floor(float(grid.y)) - half_block);
	float sum = 0.0f;
	float sum_squares = 0.0f;
	float farthest_delta = -1.0e30f;
	uint32_t stored_count = 0;
	for (uint32_t y = 0; y < PREFILTERED_DISTANT_TAPS; y++) {
		for (uint32_t x = 0; x < PREFILTERED_DISTANT_TAPS; x++) {
			const Vector2 sample_t = (base + Vector2(float(x) + 0.5f, float(y) + 0.5f)) * scale;
			const Vector2i texel0(int32_t(CLAMP(std::floor(float(sample_t.x)), -1073741824.0f, 1073741824.0f)), int32_t(CLAMP(std::floor(float(sample_t.y)), -1073741824.0f, 1073741824.0f)));
			uint32_t found_level = p_level;
			const LookupResult result = clipmap_sample_level(p_in.table, p_in.table_maps, p_in.maps, p_first, p_count, texel0, p_level, p_mip, found_level);
			if (!result.valid) {
				continue;
			}
			const float stored = pool_depth(p_in, result.texel_x, result.texel_y);
			if (!(stored < 1.0e30f)) {
				continue;
			}
			// Center around p_depth before squaring to avoid float32 cancellation on far clipmap levels.
			const float delta = stored - p_depth;
			sum += delta;
			sum_squares += delta * delta;
			farthest_delta = MAX(farthest_delta, delta);
			stored_count++;
		}
	}
	if (stored_count == 0) {
		return 1.0f;
	}
	const float coverage = float(stored_count) / float(PREFILTERED_DISTANT_TAPS * PREFILTERED_DISTANT_TAPS);
	const float mean_delta = sum / float(stored_count);
	const float min_variance = texel * PREFILTERED_DISTANT_MIN_VARIANCE_TEXELS * texel * PREFILTERED_DISTANT_MIN_VARIANCE_TEXELS;
	const float variance = MAX(sum_squares / float(stored_count) - mean_delta * mean_delta, min_variance);
	const float d = -texel * SMRT_DEPTH_BIAS_TEXELS - mean_delta;
	float lit = 1.0f;
	if (d > 0.0f) {
		lit = variance / (variance + d * d);
		lit = CLAMP((lit - PREFILTERED_DISTANT_BLEED) / (1.0f - PREFILTERED_DISTANT_BLEED), 0.0f, 1.0f);
		// Different blocker depths can give a large variance even in full shadow.
		// Fade out the bound over one texel beyond the last biased depth.
		lit = MIN(lit, CLAMP(1.0f + SMRT_DEPTH_BIAS_TEXELS + farthest_delta / texel, 0.0f, 1.0f));
	}
	return (1.0f - coverage) + coverage * lit;
}

// The face of a local light's sample point: the face p_map when it holds the point, else (omni and area)
// the face with the largest w. MAP_NONE outside every face.
static uint32_t _smrt_face(const RendererVirtualShadowMapStorage::ProjectionInput &p_in, uint32_t p_map_base, uint32_t p_light_flags, uint32_t p_map, const Vector3 &p_point, float &r_x, float &r_y, float &r_w) {
	using VSM = RendererVirtualShadowMapStorage;
	const VSM::MapData &data = p_in.maps[p_map];
	r_x = VSM::row_dot(data.rows[0], p_point);
	r_y = VSM::row_dot(data.rows[1], p_point);
	r_w = VSM::row_dot(data.rows[3], p_point);
	if (r_w > data.near_w && std::fabs(r_x) <= r_w && std::fabs(r_y) <= r_w) {
		return p_map;
	}
	if (VSM::MapKind(p_light_flags & VSM::LIGHT_FLAGS_KIND_MASK) == VSM::MAP_KIND_SPOT) {
		return VSM::MAP_NONE;
	}
	float w = 0.0f;
	const uint32_t map = VSM::face_projection_select(p_in.maps, p_in.table_maps, p_map_base, p_light_flags, p_point, w);
	if (map != VSM::MAP_NONE) {
		const VSM::MapData &other = p_in.maps[map];
		r_x = VSM::row_dot(other.rows[0], p_point);
		r_y = VSM::row_dot(other.rows[1], p_point);
		r_w = w;
	}
	return map;
}

static bool _smrt_face_depth(const RendererVirtualShadowMapStorage::ProjectionInput &p_in, uint32_t p_map, float p_x, float p_y, float p_w, uint32_t p_mip, float &r_stored, float &r_texel) {
	using VSM = RendererVirtualShadowMapStorage;
	const Vector2 uv(p_x / p_w * 0.5f + 0.5f, p_y / p_w * 0.5f + 0.5f);
	const VSM::LookupResult result = VSM::lookup(p_in.table, p_in.table_maps, p_map, uv, p_mip, true);
	if (!result.valid) {
		return false;
	}
	r_texel = p_in.maps[p_map].texel_scale * p_w * float(1u << result.mip);
	r_stored = VSM::pool_depth(p_in, result.texel_x, result.texel_y);
	return true;
}

float RendererVirtualShadowMapStorage::shadow_local(const ProjectionInput &p_in, uint32_t p_map_base, uint32_t p_light_flags, const Vector3 &p_world, const Vector3 &p_normal, const Vector3 &p_light_position, float p_radius, const Vector3 &p_area_a, const Vector3 &p_area_b) {
	if (p_in.out_rays_traced != nullptr) {
		*p_in.out_rays_traced = 0;
	}
	if (p_in.table == nullptr || p_in.maps == nullptr) {
		return 1.0f;
	}
	const Vector3 to_light = p_light_position - p_world;
	const float distance = float(to_light.length());
	if (!(distance > 0.0f)) {
		return 1.0f;
	}
	const Vector3 light_dir = to_light / distance;
	const float n_dot_l = CLAMP(float(p_normal.dot(light_dir)), -1.0f, 1.0f);
	const bool area = p_area_a.length_squared() > 0.0f && p_area_b.length_squared() > 0.0f;
	float w = 0.0f;
	const uint32_t map = face_projection_select(p_in.maps, p_in.table_maps, p_map_base, p_light_flags, p_world, w);
	if (map == MAP_NONE) {
		return 1.0f;
	}
	// GodotNext: #319 Step 4. Skip SMRT where the receiver faces away from the light (for area lights,
	// test the farthest corner of the rectangle along p_normal; for finite-size omni/spot lights, add
	// the spherical horizon offset A matching light_compute() so grazing receivers stay lit).
	if (p_in.skip_backface) {
		const float facing = area ? (float(p_normal.dot(to_light)) + 0.5f * (std::fabs(float(p_normal.dot(p_area_a))) + std::fabs(float(p_normal.dot(p_area_b))))) : (n_dot_l + local_horizon_offset(p_radius, distance));
		if (facing <= 0.0f) {
			return 0.0f;
		}
	}
	const MapData &face = p_in.maps[map];
	// GodotNext: vsm_settings_debug (#221) / vsm_local_lights (#216). Plus moving bias, per-light resolution
	// bias and distant-light coarse-only policy, as mark_local_point().
	int32_t res_int_bias = 0;
	float res_scale = 1.0f;
	resolution_bias_parts(p_light_flags, res_int_bias, res_scale);
	const int32_t bias = p_in.lod_bias + face.lod_bias + res_int_bias + (p_in.map_bias != nullptr ? int32_t(overflow_bias_marked(p_in.map_bias[map])) : 0);
	uint32_t mip = biased_mip(int32_t(face_mip(w * face.texel_scale, p_in.footprint * res_scale)), bias);
	if ((p_light_flags & LIGHT_FLAGS_DISTANT_COARSE) != 0u && mip < COARSE_FIRST_MIP) {
		mip = COARSE_FIRST_MIP;
	}
	// GodotNext: vsm_fog_translucency (#215). Resolve the resident mip first so normal bias, PCF spacing
	// and SMRT reach scale to the actual resident mip (e.g. coarse pages under translucent SMRT or overflow).
	const Vector2 initial_uv(row_dot(face.rows[0], p_world) / w * 0.5f + 0.5f, row_dot(face.rows[1], p_world) / w * 0.5f + 0.5f);
	const LookupResult probe = lookup(p_in.table, p_in.table_maps, map, initial_uv, mip, true);
	if (!probe.valid) {
		return 1.0f;
	}
	mip = probe.mip;
	const float texel = face.texel_scale * w * float(1u << mip);
	const float offset = texel * SMRT_NORMAL_BIAS_TEXELS * std::sqrt(MAX(1.0f - n_dot_l * n_dot_l, 0.0f));
	const Vector3 receiver = p_world + p_normal * offset;

	float x = 0.0f;
	float y = 0.0f;
	float rw = 0.0f;
	const uint32_t receiver_map = _smrt_face(p_in, p_map_base, p_light_flags, map, receiver, x, y, rw);
	if (receiver_map == MAP_NONE) {
		return 1.0f;
	}
	const MapData &rmd = p_in.maps[receiver_map];
	const float inv_cot = 1.0f / MAX(float(Vector3(rmd.rows[0][0], rmd.rows[0][1], rmd.rows[0][2]).length()), 1.0e-20f);
	const Vector3 fx(rmd.rows[0][0] * inv_cot, rmd.rows[0][1] * inv_cot, rmd.rows[0][2] * inv_cot);
	const Vector3 fy(rmd.rows[1][0] * inv_cot, rmd.rows[1][1] * inv_cot, rmd.rows[1][2] * inv_cot);
	const float f_ndl = float(p_normal.dot(p_light_position - receiver)) / MAX(rw, 1.0e-20f);
	const float inv_f_ndl = f_ndl > 0.0f ? (1.0f / MAX(f_ndl, 0.10f)) : 0.0f;
	const Vector2 f_slope(
			CLAMP(float(p_normal.dot(fx)) * inv_f_ndl, -4.0f, 4.0f),
			CLAMP(float(p_normal.dot(fy)) * inv_f_ndl, -4.0f, 4.0f));
	if (p_in.rays == 0 || (!area && !(p_radius > 0.0f))) {
		// One 2 x 2 filtered tap at the receiver's mip with uphill receiver-plane depth projection.
		const float mip_size = float(VIRTUAL_SIZE >> mip);
		const Vector2 receiver_tx = Vector2(x / rw * 0.5f + 0.5f, y / rw * 0.5f + 0.5f) * mip_size;
		const Vector2 grid = receiver_tx - Vector2(0.5f, 0.5f);
		const Vector2 base(std::floor(float(grid.x)), std::floor(float(grid.y)));
		const Vector2 f = grid - base;
		float lit = 0.0f;
		for (uint32_t corner = 0; corner < 4; corner++) {
			const Vector2 sample_tx = base + Vector2(float(corner & 1u), float(corner >> 1u)) + Vector2(0.5f, 0.5f);
			const Vector2 uv = sample_tx / mip_size;
			const Vector2 delta_tx = sample_tx - receiver_tx;
			const float corner_w = MAX(rw + MIN(float(f_slope.x * delta_tx.x) + float(f_slope.y * delta_tx.y), 0.0f) * texel, rmd.near_w);
			const float weight = ((corner & 1u) != 0u ? float(f.x) : 1.0f - float(f.x)) * ((corner >> 1u) != 0u ? float(f.y) : 1.0f - float(f.y));
			float stored = 0.0f;
			float sample_texel = texel;
			const bool occluded = _smrt_face_depth(p_in, receiver_map, (uv.x * 2.0f - 1.0f) * corner_w, (uv.y * 2.0f - 1.0f) * corner_w, corner_w, mip, stored, sample_texel) && (stored < corner_w - sample_texel * SMRT_DEPTH_BIAS_TEXELS);
			lit += occluded ? 0.0f : weight;
		}
		return lit;
	}

	// A frame across the direction to the light, for points of a spot or omni light's disk.
	const Vector3 up = std::fabs(float(light_dir.y)) < 0.99f ? Vector3(0, 1, 0) : Vector3(1, 0, 0);
	const Vector3 tangent = light_dir.cross(up).normalized();
	const Vector3 bitangent = light_dir.cross(tangent);
	float init_stored = 0.0f;
	float init_texel = texel;
	bool init_behind = false;
	if (_smrt_face_depth(p_in, receiver_map, x, y, rw, mip, init_stored, init_texel)) {
		const float init_mip_size = MAX(rmd.texel_scale * rw * float(VIRTUAL_SIZE) / MAX(init_texel, 1.0e-20f), 1.0f);
		const Vector2 ray_tx = Vector2(x / rw * 0.5f + 0.5f, y / rw * 0.5f + 0.5f) * init_mip_size;
		const Vector2 delta_tx(std::floor(float(ray_tx.x)) + 0.5f - float(ray_tx.x), std::floor(float(ray_tx.y)) + 0.5f - float(ray_tx.y));
		const float init_w = MAX(rw + MIN(float(f_slope.x * delta_tx.x) + float(f_slope.y * delta_tx.y), 0.0f) * init_texel, rmd.near_w);
		init_behind = init_stored < init_w - init_texel * SMRT_DEPTH_BIAS_TEXELS;
	}
	const uint32_t rays = MIN(p_in.rays, SMRT_MAX_RAYS);
	const uint32_t steps = CLAMP(p_in.steps, 1u, SMRT_MAX_STEPS);
	auto trace_ray = [&](uint32_t p_ray) -> bool {
		Vector3 light_offset;
		if (area) {
			const Vector2 square = smrt_square(p_ray, rays, p_in.noise);
			light_offset = p_area_a * square.x + p_area_b * square.y;
		} else {
			const Vector2 disk = smrt_disk(p_ray, rays, p_in.noise) * p_radius;
			light_offset = tangent * disk.x + bitangent * disk.y;
		}
		const Vector3 ray_vector = p_light_position + light_offset - receiver;
		const float ray_length = float(ray_vector.length());
		if (!(ray_length > 0.0f)) {
			return true;
		}
		const float first = MIN(texel * SMRT_FIRST_STEP_TEXELS / ray_length, SMRT_LOCAL_MAX_REACH);
		const float offset_length = float(light_offset.length());
		float last = SMRT_LOCAL_MAX_REACH;
		if (offset_length > 0.0f) {
			// The angle between the sample and the receiver seen from the light is about
			// s * offset / ((1 - s) * distance): it reaches SMRT_LOCAL_MAX_TAN_ANGLE at s = c / (1 + c).
			const float c = SMRT_LOCAL_MAX_TAN_ANGLE * distance / offset_length;
			last = MIN(c / (1.0f + c), SMRT_LOCAL_MAX_REACH);
		}
		last = MAX(last, first);
		const float jitter = smrt_jitter(p_ray, p_in.noise);
		bool occluded = false;
		Vector3 prev_point = receiver;
		uint32_t prev_map = receiver_map;
		float prev_w = rw;
		bool prev_behind = init_behind;
		for (uint32_t step = 0; step < steps && !occluded; step++) {
			const Vector3 point = receiver + ray_vector * smrt_step_local(step, steps, jitter, first, last);
			float px = 0.0f;
			float py = 0.0f;
			float pw = 0.0f;
			const uint32_t point_map = _smrt_face(p_in, p_map_base, p_light_flags, receiver_map, point, px, py, pw);
			if (point_map != MAP_NONE) {
				float stored = 0.0f;
				float sample_texel = texel;
				if (_smrt_face_depth(p_in, point_map, px, py, pw, mip, stored, sample_texel)) {
					const float z_prev = (point_map == prev_map) ? prev_w : row_dot(p_in.maps[point_map].rows[3], prev_point);
					const float depth_bias = sample_texel * SMRT_DEPTH_BIAS_TEXELS;
					const float step_dz = MAX(z_prev - pw, 0.0f);
					const float thickness = MAX(step_dz * 0.5f, sample_texel * 2.0f);
					const bool behind = stored < pw - depth_bias;
					occluded = (behind && (pw - stored <= thickness)) || (prev_behind && !behind && (stored < z_prev - depth_bias)) || (step + 1u == steps && behind);
					prev_behind = behind;
				} else {
					prev_behind = false;
				}
				prev_map = point_map;
				prev_w = pw;
			} else {
				prev_behind = false;
			}
			prev_point = point;
		}
		return !occluded;
	};
	// GodotNext: #319 Step 3. Trace 2 stratified probe rays first; trace the remaining rays only when
	// the two probes disagree or the tile is classified penumbra.
	uint32_t lit = 0;
	uint32_t traced = 0;
	if (p_in.adaptive_rays && !p_in.penumbra_tile && rays > 2u) {
		const bool p0 = trace_ray(0u);
		const bool p1 = trace_ray(rays - 1u);
		lit = (p0 ? 1u : 0u) + (p1 ? 1u : 0u);
		traced = 2u;
		if (p0 == p1) {
			if (p_in.out_rays_traced != nullptr) {
				*p_in.out_rays_traced = traced;
			}
			return p0 ? 1.0f : 0.0f;
		}
		for (uint32_t ray = 1u; ray + 1u < rays; ray++) {
			lit += trace_ray(ray) ? 1u : 0u;
		}
		traced = rays;
	} else {
		for (uint32_t ray = 0u; ray < rays; ray++) {
			lit += trace_ray(ray) ? 1u : 0u;
		}
		traced = rays;
	}
	if (p_in.out_rays_traced != nullptr) {
		*p_in.out_rays_traced = traced;
	}
	return float(lit) / float(rays);
}

// GodotNext: vsm_local_lights (#216). CPU models of vsm_transmittance_directional() and
// vsm_transmittance_local() in vsm_smrt_inc.glsl.
float RendererVirtualShadowMapStorage::transmittance_directional(const ProjectionInput &p_in, uint32_t p_map_base, uint32_t p_light_flags, const Vector3 &p_world, float p_view_depth, bool p_coarse) {
	const uint32_t count = (p_light_flags >> LIGHT_FLAGS_COUNT_SHIFT) & LIGHT_FLAGS_COUNT_MASK;
	const uint32_t first = light_map(p_map_base, p_light_flags, 0);
	if (p_in.table == nullptr || p_in.maps == nullptr || first >= p_in.table_maps || p_in.maps[first].kind != MAP_KIND_DIRECTIONAL) {
		return -1.0f;
	}
	const MapData &level0 = p_in.maps[first];
	const Vector2i texel0 = clipmap_texel0(level0, p_world);
	LookupResult result;
	if (p_coarse) {
		if (p_view_depth > level0.max_distance) {
			return -1.0f;
		}
		uint32_t found_level = 0;
		bool in_domain = false;
		result = clipmap_coarse_sample_level(p_in.table, p_in.table_maps, p_in.maps, first, count, texel0, found_level, in_domain);
	} else {
		uint32_t level = 0;
		uint32_t mip = 0;
		if (!clipmap_projection_select(p_in.maps, p_in.table_maps, p_in.map_bias, first, count, texel0, p_in.footprint, p_in.lod_bias, level, mip, p_light_flags, p_in.level_noise)) {
			return -1.0f;
		}
		uint32_t found_level = level;
		result = clipmap_receiver_page(p_in.table, p_in.table_maps, p_in.maps, p_in.map_bias, first, count, texel0, p_in.footprint, p_in.lod_bias, p_light_flags, level, mip, found_level);
	}
	if (!result.valid) {
		return -1.0f;
	}
	const float stored = pool_depth(p_in, result.texel_x, result.texel_y);
	return stored < 1.0e30f ? std::fabs(row_dot(level0.rows[2], p_world) - stored) : -1.0f;
}

float RendererVirtualShadowMapStorage::transmittance_local(const ProjectionInput &p_in, uint32_t p_map_base, uint32_t p_light_flags, const Vector3 &p_world, bool p_coarse) {
	if (p_in.table == nullptr || p_in.maps == nullptr) {
		return -1.0f;
	}
	float w = 0.0f;
	const uint32_t map = face_projection_select(p_in.maps, p_in.table_maps, p_map_base, p_light_flags, p_world, w);
	if (map == MAP_NONE) {
		return -1.0f;
	}
	const MapData &face = p_in.maps[map];
	uint32_t mip = COARSE_FIRST_MIP;
	if (!p_coarse) {
		int32_t res_int_bias = 0;
		float res_scale = 1.0f;
		resolution_bias_parts(p_light_flags, res_int_bias, res_scale);
		const int32_t bias = p_in.lod_bias + face.lod_bias + res_int_bias + (p_in.map_bias != nullptr ? int32_t(overflow_bias_marked(p_in.map_bias[map])) : 0);
		mip = biased_mip(int32_t(face_mip(w * face.texel_scale, p_in.footprint * res_scale)), bias);
		if ((p_light_flags & LIGHT_FLAGS_DISTANT_COARSE) != 0u && mip < COARSE_FIRST_MIP) {
			mip = COARSE_FIRST_MIP;
		}
	}
	const float x_ndc = row_dot(face.rows[0], p_world) / w;
	const float y_ndc = row_dot(face.rows[1], p_world) / w;
	const Vector2 uv(x_ndc * 0.5f + 0.5f, y_ndc * 0.5f + 0.5f);
	const LookupResult result = lookup(p_in.table, p_in.table_maps, map, uv, mip, true);
	if (!result.valid) {
		return -1.0f;
	}
	const float stored = pool_depth(p_in, result.texel_x, result.texel_y);
	if (!(stored < 1.0e30f)) {
		return -1.0f;
	}
	float thickness = std::fabs(w - stored);
	if (face.kind != MAP_KIND_SPOT) {
		// Omni and area cube faces store axial depth along the face normal; convert to Euclidean radial
		// thickness so SSS transmittance matches Godot's dual-paraboloid atlas without cube-corner seams.
		thickness *= std::sqrt(1.0f + x_ndc * x_ndc + y_ndc * y_ndc);
	}
	return thickness;
}

/* VOLUMETRIC FOG AND FORWARD TRANSLUCENCY COARSE LOOKUPS (#215) */

// GodotNext: vsm_fog_translucency (#215, plan §21.3 contract S6, GV-7). CPU models of vsm_coarse_inc.glsl.
const char *const RendererVirtualShadowMapStorage::SETTING_TRANSLUCENT_QUALITY = "rendering/lights_and_shadows/virtual_shadows/translucent_quality";

static_assert(RendererVirtualShadowMapStorage::COARSE_MISS_SINK < RendererVirtualShadowMapStorage::COARSE_MISS_WORDS, "Coarse miss counters and sink fit the buffer.");

RendererVirtualShadowMapStorage::TranslucentQuality RendererVirtualShadowMapStorage::clamp_translucent_quality(int64_t p_value) {
	return (p_value >= 0 && p_value < int64_t(TRANSLUCENT_QUALITY_MAX)) ? TranslucentQuality(p_value) : DEFAULT_TRANSLUCENT_QUALITY;
}

RendererVirtualShadowMapStorage::TranslucentQuality RendererVirtualShadowMapStorage::read_translucent_quality() {
	ProjectSettings *settings = ProjectSettings::get_singleton();
	const StringName name = SETTING_TRANSLUCENT_QUALITY;
	if (settings == nullptr || !settings->has_setting(name)) {
		return DEFAULT_TRANSLUCENT_QUALITY;
	}
	return clamp_translucent_quality(int64_t(settings->get_setting_with_override(name)));
}

float RendererVirtualShadowMapStorage::pool_depth_with_dynamic_mask(uint32_t p_static_depth, uint32_t p_dynamic_depth, uint32_t p_texel_x, uint32_t p_texel_y, const uint32_t *p_dynamic_mask, uint32_t p_mask_words, bool *r_read_dynamic) {
	if (p_dynamic_mask != nullptr && p_mask_words > 1u) {
		const uint32_t grid_width = p_dynamic_mask[0];
		if (grid_width != 0u) {
			const uint32_t page_x = p_texel_x >> PAGE_SIZE_SHIFT;
			const uint32_t page_y = p_texel_y >> PAGE_SIZE_SHIFT;
			const uint32_t page = page_y * grid_width + page_x;
			const uint32_t word_index = 1u + (page >> 5u);
			if (word_index < p_mask_words && (p_dynamic_mask[word_index] & (1u << (page & 31u))) == 0u) {
				if (r_read_dynamic != nullptr) {
					*r_read_dynamic = false;
				}
				return depth_unpack(p_static_depth);
			}
		}
	}
	if (r_read_dynamic != nullptr) {
		*r_read_dynamic = true;
	}
	return depth_unpack(MAX(p_static_depth, p_dynamic_depth));
}

float RendererVirtualShadowMapStorage::fog_shadow_coarse_directional(const ProjectionInput &p_in, uint32_t p_map_base, uint32_t p_light_flags, const Vector3 &p_world, float p_view_depth, float p_inv_fog_fade, uint32_t *r_missing_coarse_pages) {
	const uint32_t count = (p_light_flags >> LIGHT_FLAGS_COUNT_SHIFT) & LIGHT_FLAGS_COUNT_MASK;
	const uint32_t first = light_map(p_map_base, p_light_flags, 0);
	if (p_in.table == nullptr || p_in.maps == nullptr || first >= p_in.table_maps || p_in.maps[first].kind != MAP_KIND_DIRECTIONAL) {
		return 1.0f;
	}
	const MapData &level0 = p_in.maps[first];
	if (p_view_depth > level0.max_distance) {
		return 1.0f;
	}
	uint32_t found_level = 0;
	bool in_domain = false;
	const LookupResult result = clipmap_coarse_sample_level(p_in.table, p_in.table_maps, p_in.maps, first, count, clipmap_texel0(level0, p_world), found_level, in_domain);
	if (!result.valid) {
		if (in_domain && r_missing_coarse_pages != nullptr) {
			(*r_missing_coarse_pages)++;
		}
		return 1.0f;
	}
	const float stored = pool_depth(p_in, result.texel_x, result.texel_y);
	if (!(stored < 1.0e30f)) {
		return 1.0f;
	}
	const float receiver_depth = row_dot(level0.rows[2], p_world);
	return std::exp(MIN(0.0f, stored - receiver_depth) * p_inv_fog_fade);
}

float RendererVirtualShadowMapStorage::fog_shadow_coarse_local(const ProjectionInput &p_in, uint32_t p_map_base, uint32_t p_light_flags, const Vector3 &p_world, float p_inv_fog_fade, uint32_t *r_missing_coarse_pages) {
	if (p_in.table == nullptr || p_in.maps == nullptr) {
		return 1.0f;
	}
	float w = 0.0f;
	const uint32_t map = face_projection_select(p_in.maps, p_in.table_maps, p_map_base, p_light_flags, p_world, w);
	if (map == MAP_NONE) {
		return 1.0f;
	}
	const MapData &face = p_in.maps[map];
	const Vector2 uv(row_dot(face.rows[0], p_world) / w * 0.5f + 0.5f, row_dot(face.rows[1], p_world) / w * 0.5f + 0.5f);
	const LookupResult result = lookup(p_in.table, p_in.table_maps, map, uv, COARSE_FIRST_MIP, true);
	if (!result.valid) {
		if (r_missing_coarse_pages != nullptr) {
			(*r_missing_coarse_pages)++;
		}
		return 1.0f;
	}
	const float stored = pool_depth(p_in, result.texel_x, result.texel_y);
	if (!(stored < 1.0e30f)) {
		return 1.0f;
	}
	return std::exp(MIN(0.0f, stored - w) * p_inv_fog_fade);
}

float RendererVirtualShadowMapStorage::shadow_coarse_directional(const ProjectionInput &p_in, uint32_t p_map_base, uint32_t p_light_flags, const Vector3 &p_world, const Vector3 &p_normal, float p_view_depth, uint32_t *r_missing_coarse_pages) {
	const uint32_t count = (p_light_flags >> LIGHT_FLAGS_COUNT_SHIFT) & LIGHT_FLAGS_COUNT_MASK;
	const uint32_t first = light_map(p_map_base, p_light_flags, 0);
	if (p_in.table == nullptr || p_in.maps == nullptr || first >= p_in.table_maps || p_in.maps[first].kind != MAP_KIND_DIRECTIONAL) {
		return 1.0f;
	}
	const MapData &level0 = p_in.maps[first];
	if (p_view_depth > level0.max_distance) {
		return 1.0f;
	}
	uint32_t found_level = 0;
	bool in_domain = false;
	const LookupResult initial = clipmap_coarse_sample_level(p_in.table, p_in.table_maps, p_in.maps, first, count, clipmap_texel0(level0, p_world), found_level, in_domain);
	if (!initial.valid) {
		if (in_domain && r_missing_coarse_pages != nullptr) {
			(*r_missing_coarse_pages)++;
		}
		return 1.0f;
	}
	const float texel = std::ldexp(1.0f, int32_t(found_level + initial.mip) + CLIPMAP_TEXEL0_EXPONENT);
	const Vector3 toward(-level0.rows[2][0], -level0.rows[2][1], -level0.rows[2][2]);
	const float n_dot_l = CLAMP(float(p_normal.dot(toward)), -1.0f, 1.0f);
	const float offset = texel * SMRT_NORMAL_BIAS_TEXELS * std::sqrt(MAX(1.0f - n_dot_l * n_dot_l, 0.0f));
	const Vector3 receiver = p_world + p_normal * offset;
	uint32_t sample_level = found_level;
	bool sample_in_domain = false;
	LookupResult sample = clipmap_coarse_sample_level(p_in.table, p_in.table_maps, p_in.maps, first, count, clipmap_texel0(level0, receiver), sample_level, sample_in_domain);
	if (!sample.valid) {
		sample = initial;
		sample_level = found_level;
	}
	const float sample_texel = std::ldexp(1.0f, int32_t(sample_level + sample.mip) + CLIPMAP_TEXEL0_EXPONENT);
	const float receiver_depth = row_dot(level0.rows[2], receiver);
	const float stored = pool_depth(p_in, sample.texel_x, sample.texel_y);
	return stored < receiver_depth - sample_texel * SMRT_DEPTH_BIAS_TEXELS ? 0.0f : 1.0f;
}

float RendererVirtualShadowMapStorage::shadow_coarse_local(const ProjectionInput &p_in, uint32_t p_map_base, uint32_t p_light_flags, const Vector3 &p_world, const Vector3 &p_normal, const Vector3 &p_light_position, uint32_t *r_missing_coarse_pages) {
	if (p_in.table == nullptr || p_in.maps == nullptr) {
		return 1.0f;
	}
	float w = 0.0f;
	const uint32_t map = face_projection_select(p_in.maps, p_in.table_maps, p_map_base, p_light_flags, p_world, w);
	if (map == MAP_NONE) {
		return 1.0f;
	}
	const MapData &face = p_in.maps[map];
	const Vector2 uv(row_dot(face.rows[0], p_world) / w * 0.5f + 0.5f, row_dot(face.rows[1], p_world) / w * 0.5f + 0.5f);
	const LookupResult initial = lookup(p_in.table, p_in.table_maps, map, uv, COARSE_FIRST_MIP, true);
	if (!initial.valid) {
		if (r_missing_coarse_pages != nullptr) {
			(*r_missing_coarse_pages)++;
		}
		return 1.0f;
	}
	const Vector3 to_light = p_light_position - p_world;
	const float distance = float(to_light.length());
	if (!(distance > 0.0f)) {
		return 1.0f;
	}
	const float texel = face.texel_scale * w * float(1u << initial.mip);
	const Vector3 light_dir = to_light / distance;
	const float n_dot_l = CLAMP(float(p_normal.dot(light_dir)), -1.0f, 1.0f);
	const float offset = texel * SMRT_NORMAL_BIAS_TEXELS * std::sqrt(MAX(1.0f - n_dot_l * n_dot_l, 0.0f));
	const Vector3 receiver = p_world + p_normal * offset;
	float rx = 0.0f;
	float ry = 0.0f;
	float rw = 0.0f;
	uint32_t receiver_map = _smrt_face(p_in, p_map_base, p_light_flags, map, receiver, rx, ry, rw);
	LookupResult sample;
	if (receiver_map != MAP_NONE) {
		const Vector2 sample_uv(rx / rw * 0.5f + 0.5f, ry / rw * 0.5f + 0.5f);
		sample = lookup(p_in.table, p_in.table_maps, receiver_map, sample_uv, COARSE_FIRST_MIP, true);
	}
	if (receiver_map == MAP_NONE || !sample.valid) {
		sample = initial;
		receiver_map = map;
		rw = w;
	}
	const float sample_texel = p_in.maps[receiver_map].texel_scale * rw * float(1u << sample.mip);
	const float stored = pool_depth(p_in, sample.texel_x, sample.texel_y);
	return stored < rw - sample_texel * SMRT_DEPTH_BIAS_TEXELS ? 0.0f : 1.0f;
}

void RendererVirtualShadowMapStorage::coalesce_dirty_ranges(const LocalVector<uint32_t> &p_indices, LocalVector<NonNaniteDirtyRange> &r_ranges, uint32_t p_max_gap) {
	r_ranges.clear();
	if (p_indices.is_empty()) {
		return;
	}
	LocalVector<uint32_t> sorted(p_indices);
	sorted.sort();
	NonNaniteDirtyRange cur;
	cur.begin = sorted[0];
	cur.count = 1u;
	for (uint32_t i = 1u; i < sorted.size(); i++) {
		const uint32_t idx = sorted[i];
		const uint32_t cur_end = cur.begin + cur.count;
		if (idx < cur_end) {
			continue; // Duplicate index.
		}
		if (idx - cur_end <= p_max_gap) {
			cur.count = idx - cur.begin + 1u;
		} else {
			r_ranges.push_back(cur);
			cur.begin = idx;
			cur.count = 1u;
		}
	}
	r_ranges.push_back(cur);
}

RendererVirtualShadowMapStorage::NonNaniteStampDiff RendererVirtualShadowMapStorage::classify_non_nanite_caster_stamp(const NonNaniteCasterStamp &p_prev, const NonNaniteCasterStamp &p_curr) {
	// Topology or pipeline-group-affecting changes require a full rebuild.
	if (p_prev.uid != p_curr.uid ||
			p_prev.surface_epoch != p_curr.surface_epoch ||
			p_prev.base_rid_id != p_curr.base_rid_id ||
			p_prev.mesh_instance_id != p_curr.mesh_instance_id ||
			p_prev.transforms_uniform_set_id != p_curr.transforms_uniform_set_id ||
			p_prev.instance_count != p_curr.instance_count ||
			p_prev.trail_steps != p_curr.trail_steps ||
			p_prev.mirror != p_curr.mirror ||
			p_prev.spline_deform_active != p_curr.spline_deform_active ||
			p_prev.lights.size() != p_curr.lights.size() ||
			p_prev.surfaces.size() != p_curr.surfaces.size()) {
		return NON_NANITE_STAMP_REBUILD;
	}
	// MultiMesh / particle specialization bits live in flags and affect pipeline groups.
	constexpr uint32_t GROUP_FLAG_MASK = (1u << 11) | (1u << 12) | (1u << 13) | (1u << 14) | (1u << 15);
	if ((p_prev.flags & GROUP_FLAG_MASK) != (p_curr.flags & GROUP_FLAG_MASK)) {
		return NON_NANITE_STAMP_REBUILD;
	}
	for (uint32_t i = 0; i < p_curr.surfaces.size(); i++) {
		const NonNaniteSurfaceStamp &ps = p_prev.surfaces[i];
		const NonNaniteSurfaceStamp &cs = p_curr.surfaces[i];
		if (ps.lod_index != cs.lod_index ||
				ps.material_uniform_set_id != cs.material_uniform_set_id ||
				ps.sub_buffer_id != cs.sub_buffer_id ||
				ps.sub_count != cs.sub_count ||
				ps.stride_vec4 != cs.stride_vec4 ||
				ps.current_offset != cs.current_offset ||
				ps.vertex_array_id != cs.vertex_array_id ||
				ps.uses_multimesh != cs.uses_multimesh) {
			return NON_NANITE_STAMP_REBUILD;
		}
	}
	bool in_place_dirty = false;
	for (uint32_t i = 0; i < p_curr.lights.size(); i++) {
		const NonNaniteLightStamp &pl = p_prev.lights[i];
		const NonNaniteLightStamp &cl = p_curr.lights[i];
		if (pl.reverse_cull != cl.reverse_cull) {
			return NON_NANITE_STAMP_REBUILD;
		}
		if (pl.map_base != cl.map_base || pl.light_flags != cl.light_flags || pl.df_handoff_start != cl.df_handoff_start) {
			in_place_dirty = true;
		}
	}
	if (in_place_dirty ||
			p_prev.transform != p_curr.transform ||
			p_prev.prev_transform != p_curr.prev_transform ||
			p_prev.transformed_aabb != p_curr.transformed_aabb ||
			p_prev.extra_margin != p_curr.extra_margin ||
			p_prev.flags != p_curr.flags ||
			p_prev.layer_mask != p_curr.layer_mask ||
			p_prev.gi_offset != p_curr.gi_offset ||
			p_prev.shader_uniforms_offset != p_curr.shader_uniforms_offset ||
			p_prev.dynamic_reasons != p_curr.dynamic_reasons ||
			p_prev.store_transform != p_curr.store_transform ||
			p_prev.spline_deform_generation != p_curr.spline_deform_generation) {
		return NON_NANITE_STAMP_IN_PLACE;
	}
	return NON_NANITE_STAMP_UNCHANGED;
}

void RendererVirtualShadowMapStorage::build_sub_record_batches(const LocalVector<uint64_t> &p_record_buffer_keys, const LocalVector<uint32_t> &p_record_sub_counts, LocalVector<uint32_t> &r_order, LocalVector<uint32_t> &r_prefix_begins, LocalVector<uint32_t> &r_prefix_ends, LocalVector<NonNaniteSubBatch> &r_batches) {
	r_order.clear();
	r_prefix_begins.clear();
	r_prefix_ends.clear();
	r_batches.clear();
	const uint32_t n = MIN(p_record_buffer_keys.size(), p_record_sub_counts.size());
	if (n == 0u) {
		return;
	}
	// Preserve first-seen buffer order and in-buffer record order.
	HashMap<uint64_t, uint32_t> batch_by_key;
	LocalVector<LocalVector<uint32_t>> grouped;
	for (uint32_t i = 0u; i < n; i++) {
		const uint64_t key = p_record_buffer_keys[i];
		uint32_t *existing = batch_by_key.getptr(key);
		uint32_t bidx = 0u;
		if (existing != nullptr) {
			bidx = *existing;
		} else {
			bidx = grouped.size();
			batch_by_key[key] = bidx;
			grouped.resize(bidx + 1u);
		}
		grouped[bidx].push_back(i);
	}
	r_order.reserve(n);
	r_prefix_begins.reserve(n);
	r_prefix_ends.reserve(n);
	r_batches.reserve(grouped.size());
	for (uint32_t b = 0u; b < grouped.size(); b++) {
		const LocalVector<uint32_t> &members = grouped[b];
		NonNaniteSubBatch batch;
		batch.buffer_key = p_record_buffer_keys[members[0]];
		batch.first_record = r_order.size();
		batch.record_count = members.size();
		uint32_t running = 0u;
		for (uint32_t src_idx : members) {
			const uint32_t cnt = p_record_sub_counts[src_idx];
			r_order.push_back(src_idx);
			r_prefix_begins.push_back(running);
			running += cnt;
			r_prefix_ends.push_back(running);
		}
		batch.total_instances = running;
		r_batches.push_back(batch);
	}
}

bool RendererVirtualShadowMapStorage::resolve_sub_batch_thread(const uint32_t *p_batch_begins, const uint32_t *p_batch_ends, uint32_t p_record_count, uint32_t p_total_instances, uint32_t p_tid, uint32_t &r_local_record, uint32_t &r_sub_index) {
	if (p_batch_begins == nullptr || p_batch_ends == nullptr || p_record_count == 0u || p_tid >= p_total_instances) {
		return false;
	}
	uint32_t lo = 0u;
	uint32_t hi = p_record_count - 1u;
	while (lo < hi) {
		const uint32_t mid = lo + ((hi - lo) >> 1u);
		if (p_tid < p_batch_ends[mid]) {
			hi = mid;
		} else {
			lo = mid + 1u;
		}
	}
	const uint32_t begin = p_batch_begins[lo];
	const uint32_t end = p_batch_ends[lo];
	if (p_tid < begin || p_tid >= end) {
		return false;
	}
	r_local_record = lo;
	r_sub_index = p_tid - begin;
	return true;
}

const char *const RendererVirtualShadowMapStorage::SETTING_NON_NANITE_PAGE_ROUTING = "rendering/lights_and_shadows/virtual_shadows/non_nanite_page_routing";

bool RendererVirtualShadowMapStorage::get_non_nanite_page_routing() {
	const StringName name = SETTING_NON_NANITE_PAGE_ROUTING;
	if (ProjectSettings::get_singleton() != nullptr && ProjectSettings::get_singleton()->has_setting(name)) {
		return bool(ProjectSettings::get_singleton()->get(name));
	}
	return true;
}

Vector4 RendererVirtualShadowMapStorage::routed_clip_position(const MapData &p_map, uint32_t p_mip, const Vector3 &p_world, float &r_depth) {
	const float wx = float(p_world.x);
	const float wy = float(p_world.y);
	const float wz = float(p_world.z);
	auto row = [&](const float r[4]) -> float {
		return r[0] * wx + r[1] * wy + r[2] * wz + r[3];
	};
	if (p_map.kind == MAP_KIND_DIRECTIONAL) {
		const int32_t mip_ox = p_map.origin[0] >> int32_t(p_mip);
		const int32_t mip_oy = p_map.origin[1] >> int32_t(p_mip);
		const float mip_scale = 1.0f / float(1u << p_mip);
		const float tx_mip = row(p_map.rows[0]) * mip_scale;
		const float ty_mip = row(p_map.rows[1]) * mip_scale;
		const float rel_x = tx_mip - float(mip_ox) * float(PAGE_SIZE);
		const float rel_y = ty_mip - float(mip_oy) * float(PAGE_SIZE);
		const float ndc_x = (rel_x / float(VIRTUAL_SIZE)) * 2.0f - 1.0f;
		const float ndc_y = (rel_y / float(VIRTUAL_SIZE)) * 2.0f - 1.0f;
		r_depth = row(p_map.rows[2]);
		return Vector4(ndc_x, ndc_y, 0.5f, 1.0f);
	}
	const float x = row(p_map.rows[0]);
	const float y = row(p_map.rows[1]);
	const float w = row(p_map.rows[3]);
	const float s = 1.0f / float(1u << p_mip);
	const float xc = x * s + w * (s - 1.0f);
	const float yc = y * s + w * (s - 1.0f);
	const float k = p_map.max_distance / MAX(p_map.max_distance - p_map.near_w, 1.0e-5f);
	const float zc = (w - p_map.near_w) * k;
	r_depth = w;
	return Vector4(xc, yc, zc, w);
}

void RendererVirtualShadowMapStorage::accumulate_routed_overdraw(const uint32_t *p_routed_draws, uint32_t p_routed_count, const MapData *p_maps, uint32_t p_table_maps, const DirtyPageRecord *p_dirty, uint32_t p_dirty_count, const uint32_t *p_page_table, const uint32_t *p_dirty_mask, const uint32_t *p_dirty_index, uint32_t p_pool_pages, uint32_t p_grid_width, uint32_t *r_page_info) {
	if (p_routed_draws == nullptr || p_routed_count == 0u || p_maps == nullptr || p_table_maps == 0u || p_dirty == nullptr || p_dirty_count == 0u || p_page_table == nullptr || p_dirty_mask == nullptr || p_dirty_index == nullptr || p_pool_pages == 0u || p_grid_width == 0u || r_page_info == nullptr) {
		return;
	}
	const uint32_t dirty_count = MIN(p_dirty_count, p_pool_pages);
	auto accumulate_page = [&](uint32_t p_entry, uint32_t p_req_dirty, uint32_t p_map, uint32_t p_mip) {
		if ((p_entry & ENTRY_ALLOCATED) == 0u) {
			return;
		}
		const uint32_t px = p_entry & ENTRY_PAGE_MASK;
		const uint32_t py = (p_entry >> ENTRY_PAGE_BITS) & ENTRY_PAGE_MASK;
		const uint32_t page = py * p_grid_width + px;
		if (page >= p_pool_pages) {
			return;
		}
		const uint32_t d = p_dirty_index[page];
		if (d >= dirty_count) {
			return;
		}
		const DirtyPageRecord &rec = p_dirty[d];
		if (rec.map != p_map || (rec.packed_page & 0xFFu) != p_mip || (rec.flags & p_req_dirty) == 0u) {
			return;
		}
		r_page_info[page] += 256u;
	};
	for (uint32_t i = 0u; i < p_routed_count; i++) {
		const uint32_t *rw = p_routed_draws + i * 8u;
		const uint32_t map = rw[2] & 0xFFFFu;
		const uint32_t mip = (rw[2] >> 16u) & 0xFFu;
		if (map >= p_table_maps || mip >= MIP_COUNT) {
			continue;
		}
		const uint32_t side = PAGES_PER_SIDE >> mip;
		const uint32_t bpack = rw[4];
		const uint32_t wp_min_x = bpack & 0xFFu;
		const uint32_t wp_min_y = (bpack >> 8u) & 0xFFu;
		const uint32_t wp_max_x = (bpack >> 16u) & 0xFFu;
		const uint32_t wp_max_y = (bpack >> 24u) & 0xFFu;
		if (wp_min_x > wp_max_x || wp_min_y > wp_max_y || wp_max_x >= side || wp_max_y >= side) {
			continue;
		}
		const MapData &md = p_maps[map];
		if (md.kind >= MAP_KIND_MAX) {
			continue;
		}
		const uint32_t req_dirty = (rw[2] >> 31u) != 0u ? ENTRY_DIRTY_DYNAMIC : ENTRY_DIRTY_STATIC;
		const bool is_dir = (md.kind == MAP_KIND_DIRECTIONAL);
		const uint32_t mask = side - 1u;
		const int32_t mip_ox = md.origin[0] >> int32_t(mip);
		const int32_t mip_oy = md.origin[1] >> int32_t(mip);
		const uint32_t sx0 = is_dir ? ((uint32_t(mip_ox) + wp_min_x) & mask) : wp_min_x;
		const uint32_t sx1 = is_dir ? ((uint32_t(mip_ox) + wp_max_x) & mask) : wp_max_x;
		uint32_t xm0 = 0u;
		uint32_t xm1 = 0u;
		dirty_mask_x_masks(side, sx0, sx1, xm0, xm1);
		const uint32_t mip_off = mip_entry_offset(mip);
		const uint32_t map_mask_base = map * DIRTY_MASK_WORDS_PER_MAP;
		const uint32_t map_entry_base = map * ENTRIES_PER_MAP;
		for (uint32_t wy = wp_min_y; wy <= wp_max_y; wy++) {
			const uint32_t sy = is_dir ? ((uint32_t(mip_oy) + wy) & mask) : wy;
			const uint32_t row_base = mip_off + sy * side;
			if (side > 32u) {
				const uint32_t row_word = map_mask_base + (row_base >> 5u);
				if (xm0 != 0u) {
					uint32_t bits = p_dirty_mask[row_word] & xm0;
					while (bits != 0u) {
						const uint32_t b = _vsm_ctz32(bits);
						bits &= bits - 1u;
						accumulate_page(p_page_table[map_entry_base + row_base + b], req_dirty, map, mip);
					}
				}
				if (xm1 != 0u) {
					uint32_t bits = p_dirty_mask[row_word + 1u] & xm1;
					while (bits != 0u) {
						const uint32_t b = _vsm_ctz32(bits);
						bits &= bits - 1u;
						accumulate_page(p_page_table[map_entry_base + row_base + 32u + b], req_dirty, map, mip);
					}
				}
			} else {
				const uint32_t shift = row_base & 31u;
				uint32_t bits = (p_dirty_mask[map_mask_base + (row_base >> 5u)] >> shift) & xm0;
				while (bits != 0u) {
					const uint32_t b = _vsm_ctz32(bits);
					bits &= bits - 1u;
					accumulate_page(p_page_table[map_entry_base + row_base + b], req_dirty, map, mip);
				}
			}
		}
	}
}

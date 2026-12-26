/**************************************************************************/
/*  vsm_page_table_inc.glsl                                               */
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

// GodotNext: vsm_page_pool (#220, plan §21.3 contract S2). The Virtual Shadow Map page-table
// lookup. The VSM_* defines come from RendererVirtualShadowMapStorage::get_glsl_defines(), and
// the including shader declares the page-table buffer as `vsm_page_table` with a `uint entries[]`
// member. RendererVirtualShadowMapStorage::lookup(), lookup_clipmap() and light_map() are the CPU
// models of vsm_lookup(), vsm_lookup_clipmap() and vsm_light_map(); keep them in step. The lookups
// take the table's map count from the caller, which gets it with the buffer
// (RendererVirtualShadowMapStorage::get_table_capacity()).
//
// Each map owns VSM_ENTRIES_PER_MAP consecutive entries: the mip chain from mip 0
// (VSM_PAGES_PER_SIDE^2 entries) down to one entry, row by row. An entry holds the physical page's
// x in bits 0-11, its y in bits 12-23 and the VSM_ENTRY_* flags in bits 24-31.

struct VSMLookup {
	uvec2 texel; // The physical texel in the pool, when valid.
	uint mip; // The mip the entry came from, or VSM_MIP_COUNT.
	uint entry; // The entry, or 0.
	bool valid;
};

uint vsm_mip_entry_offset(uint mip) {
	return ((1u << (2u * VSM_MIP_COUNT)) - (1u << (2u * (VSM_MIP_COUNT - mip)))) / 3u;
}

uint vsm_entry_index(uint map, uint mip, uvec2 page) {
	return map * VSM_ENTRIES_PER_MAP + vsm_mip_entry_offset(mip) + page.y * (VSM_PAGES_PER_SIDE >> mip) + page.x;
}

uvec2 vsm_entry_page(uint entry) {
	return uvec2(entry & VSM_ENTRY_PAGE_MASK, (entry >> VSM_ENTRY_PAGE_BITS) & VSM_ENTRY_PAGE_MASK);
}

// CPU model: RendererVirtualShadowMapStorage::dirty_record_saved().
bool vsm_dirty_record_saved(uint record, uint flags) {
	return record < VSM_SAVED_PAGES && (flags & (VSM_ENTRY_SCROLLED | VSM_ENTRY_UNCACHED)) == 0u;
}

// CPU model: RendererVirtualShadowMapStorage::dirty_record_whole().
bool vsm_dirty_record_whole(uint record, uint flags) {
	return vsm_dirty_record_saved(record, flags) && (flags & VSM_RECORD_DYNAMIC_SHOWN) == 0u;
}

// The word of a physical page's static cluster count, past the dynamic-layer bits in VSMDynamicMask.words.
uint vsm_page_cost_word(uint pool_pages, uint page) {
	return (max(pool_pages, 1u) + 31u) / 32u + page;
}

#ifdef VSM_PAGE_TABLE_MARK_PARTIAL
// GodotNext: vsm_partial_pages (#336). Marks the page of entry index partly rendered: a cull overflow dropped some of its
// casters while the others rasterize into it. One atomicOr sets VSM_ENTRY_SCROLLED | VSM_ENTRY_OVERFLOW (with
// VSM_ENTRY_ALLOCATED, the partial marker); VSM_ENTRY_SCROLLED alone still asks the next view to draw the page again.
// Returns true when this call marked the page first, for the counters (it also uses the atomic's result, #277). Only
// the two culls define VSM_PAGE_TABLE_MARK_PARTIAL, since their overflow sites are the marker's only writers; the other
// includers (some of which write the table) must not mark pages partly rendered. No lookup reads the marker.
// RendererVirtualShadowMapStorage::entry_mark_partial() is the CPU model.
bool vsm_entry_mark_partial(uint index) {
	uint previous = atomicOr(vsm_page_table.entries[index], VSM_ENTRY_SCROLLED | VSM_ENTRY_OVERFLOW);
	return (previous & (VSM_ENTRY_SCROLLED | VSM_ENTRY_OVERFLOW)) != (VSM_ENTRY_SCROLLED | VSM_ENTRY_OVERFLOW);
}
#endif

// The map of a light's clipmap level or face, from LightData's vsm_map_base and vsm_flags: VSM_MAP_NONE
// when the light has no maps or index is not below its map count. Never add the index to
// vsm_map_base directly: VSM_MAP_NONE + 1 wraps to map 0, another light's map.
// RendererVirtualShadowMapStorage::light_map() is the CPU model.
uint vsm_light_map(uint map_base, uint light_flags, uint index) {
	uint count = (light_flags >> VSM_LIGHT_FLAGS_COUNT_SHIFT) & VSM_LIGHT_FLAGS_COUNT_MASK;
	return (map_base == VSM_MAP_NONE || index >= count) ? VSM_MAP_NONE : map_base + index;
}

VSMLookup vsm_lookup_miss() {
	VSMLookup result;
	result.texel = uvec2(0u);
	result.mip = VSM_MIP_COUNT;
	result.entry = 0u;
	result.valid = false;
	return result;
}

// Looks up uv (the map's virtual space, clamped to [0, 1]) at mip (clamped to the last mip) in a
// spot, omni or area map, falling back to coarser mips until an entry is allocated. table_maps is
// the page table's map count (RendererVirtualShadowMapStorage::get_table_capacity()): a map that is
// VSM_MAP_NONE or not below it misses without reading the table. Not for directional clipmap
// levels: their mips do not cover the same ground, so use vsm_lookup_clipmap().
VSMLookup vsm_lookup(uint table_maps, uint map, vec2 uv, uint mip) {
	VSMLookup result = vsm_lookup_miss();
	if (map >= table_maps) {
		return result;
	}

	// Integer virtual texels first, so that every mip and the CPU model agree exactly.
	uvec2 texel = min(uvec2(clamp(uv, vec2(0.0), vec2(1.0)) * float(VSM_VIRTUAL_SIZE)), uvec2(VSM_VIRTUAL_SIZE - 1u));
	for (uint m = min(mip, VSM_MIP_COUNT - 1u); m < VSM_MIP_COUNT; m++) {
		uvec2 mip_texel = texel >> m;
		uint entry = vsm_page_table.entries[vsm_entry_index(map, m, mip_texel >> VSM_PAGE_SIZE_SHIFT)];
		// Skip pages marked SCROLLED (wrapped unrendered clipmap slots or dirty pages cleared this
		// frame whose rasterization was deferred/overflowed): fall back to a coarser valid page.
		if ((entry & (VSM_ENTRY_ALLOCATED | VSM_ENTRY_SCROLLED)) == VSM_ENTRY_ALLOCATED) {
			result.texel = (vsm_entry_page(entry) << VSM_PAGE_SIZE_SHIFT) | (mip_texel & uvec2(VSM_PAGE_SIZE - 1u));
			result.mip = m;
			result.entry = entry;
			result.valid = true;
			break;
		}
	}
	return result;
}

// Looks up a directional clipmap level. level_origin is the absolute mip 0 page where the level's
// window starts, and texel the absolute mip 0 virtual texel; both may be negative. The map is
// addressed toroidally: the slot is the absolute texel modulo VSM_VIRTUAL_SIZE. At mip m the
// window starts at floor(level_origin / 2^m) and holds VSM_PAGES_PER_SIDE >> m pages, so when the
// origin is not a multiple of 2^m the level's far edge lies outside it and its slot holds the near
// edge. A texel outside the level misses, and the fallback stops at the first mip whose page is
// outside that mip's window (every coarser mip's is too): the caller then tries the next clipmap
// level. RendererVirtualShadowMapStorage::lookup_clipmap() is the CPU model.
VSMLookup vsm_lookup_clipmap(uint table_maps, uint map, ivec2 level_origin, ivec2 texel, uint mip) {
	VSMLookup result = vsm_lookup_miss();
	if (map >= table_maps) {
		return result;
	}
	ivec2 rel = texel - level_origin * int(VSM_PAGE_SIZE);
	if (any(lessThan(rel, ivec2(0))) || any(greaterThanEqual(rel, ivec2(int(VSM_VIRTUAL_SIZE))))) {
		return result;
	}
	uvec2 window_page = uvec2(rel) >> VSM_PAGE_SIZE_SHIFT;
	uvec2 wrapped = uvec2(texel) & uvec2(VSM_VIRTUAL_SIZE - 1u);
	for (uint m = min(mip, VSM_MIP_COUNT - 1u); m < VSM_MIP_COUNT; m++) {
		// The page at mip m is floor(origin / 2^m) + (((origin mod 2^m) + window_page) >> m): inside
		// the mip's window while (origin mod 2^m) + window_page < VSM_PAGES_PER_SIDE.
		uvec2 offset = (uvec2(level_origin) & uvec2((1u << m) - 1u)) + window_page;
		if (any(greaterThanEqual(offset, uvec2(VSM_PAGES_PER_SIDE)))) {
			break;
		}
		uvec2 mip_texel = wrapped >> m;
		uint entry = vsm_page_table.entries[vsm_entry_index(map, m, mip_texel >> VSM_PAGE_SIZE_SHIFT)];
		// Skip pages marked SCROLLED (wrapped unrendered clipmap slots or dirty pages cleared this
		// frame whose rasterization was deferred/overflowed): fall back to a coarser mip or clipmap level.
		if ((entry & (VSM_ENTRY_ALLOCATED | VSM_ENTRY_SCROLLED)) == VSM_ENTRY_ALLOCATED) {
			result.texel = (vsm_entry_page(entry) << VSM_PAGE_SIZE_SHIFT) | (mip_texel & uvec2(VSM_PAGE_SIZE - 1u));
			result.mip = m;
			result.entry = entry;
			result.valid = true;
			break;
		}
	}
	return result;
}

// GodotNext: vsm_footprint_culling (#317). Bitmask helpers for walking a per-map dirty-page mask
// laid out like the page table (VSM_DIRTY_MASK_WORDS_PER_MAP uint32 words per map).
uint vsm_dirty_mask_bit_range_32(uint p_lo, uint p_hi) {
	uint width = p_hi - p_lo + 1u;
	return width >= 32u ? 0xFFFFFFFFu : (((1u << width) - 1u) << p_lo);
}

void vsm_dirty_mask_interval_64(uint p_lo, uint p_hi, inout uint r_m0, inout uint r_m1) {
	if (p_lo < 32u) {
		r_m0 |= vsm_dirty_mask_bit_range_32(p_lo, min(p_hi, 31u));
	}
	if (p_hi >= 32u) {
		r_m1 |= vsm_dirty_mask_bit_range_32(max(p_lo, 32u) - 32u, p_hi - 32u);
	}
}

// Builds the per-row X bitmask for wrapped or unwrapped slot range [p_sx0, p_sx1] in [0, p_side - 1].
// At mip 0 (p_side == 64), r_m0 covers x in [0, 31] and r_m1 covers x in [32, 63].
// At mip >= 1 (p_side <= 32), r_m0 covers x in [0, p_side - 1] and r_m1 is 0.
void vsm_dirty_mask_x_masks(uint p_side, uint p_sx0, uint p_sx1, out uint r_m0, out uint r_m1) {
	r_m0 = 0u;
	r_m1 = 0u;
	if (p_side > 32u) {
		if (p_sx0 <= p_sx1) {
			vsm_dirty_mask_interval_64(p_sx0, p_sx1, r_m0, r_m1);
		} else {
			vsm_dirty_mask_interval_64(0u, p_sx1, r_m0, r_m1);
			vsm_dirty_mask_interval_64(p_sx0, p_side - 1u, r_m0, r_m1);
		}
	} else {
		if (p_sx0 <= p_sx1) {
			r_m0 = vsm_dirty_mask_bit_range_32(p_sx0, p_sx1);
		} else {
			r_m0 = vsm_dirty_mask_bit_range_32(0u, p_sx1) | vsm_dirty_mask_bit_range_32(p_sx0, p_side - 1u);
		}
	}
}

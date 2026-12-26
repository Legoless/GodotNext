/**************************************************************************/
/*  vsm_allocate_pages.glsl                                               */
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

#[compute]

#version 450

#VERSION_DEFINES

// GodotNext: vsm_page_marking (#219, plan §21.3 contract S3). Physical page allocation after the
// marking pass (vsm_mark_pages.glsl), one dispatch per mode, in this order:
// MODE_UPDATE: one thread per physical page. A page whose entry was cleared (a freed light, a new
//   pool) is free again (orphaned); a page whose entry is requested is kept and stamped with the
//   frame, and its static layer is dirty when it was drawn with a larger geometry error than this
//   view's (every VSM_PAGE_REFRESH_FRAMES-th such page per frame); a page no view requested for cache_frames frames, or whose clipmap slot scrolled to new
//   ground without a request, is dropped; the rest stay cached. Free and cached pages go into
//   buckets: 0 for free pages, then cache_frames - age, so the oldest cached pages come first.
// MODE_SCAN: one thread: the buckets' offsets and the free list's length.
// MODE_SCATTER: one thread per page: the free list, least recently used first.
// MODE_ASSIGN: one thread per request, run three times: the always-resident requests (the list's
//   first VSM_STATE_RESIDENT entries, phase 0), the other coarse requests (phase 1), then the rest.
//   A requested entry with a page keeps it (a scrolled or uncached one is re-rendered there, not
//   reallocated); a new request takes the next free-list page, clearing the entry of a cached page
//   it takes; past the end of the list the entry gets VSM_ENTRY_OVERFLOW.
// MODE_MAPS: one workgroup over the maps. The maps that requested the most pages (at least half the
//   largest map's count) take one more mip of overflow bias in a view with overflow (at most
//   VSM_OVERFLOW_MAX_BIAS, and once per frame); without overflow a map gives one mip back per
//   VSM_OVERFLOW_DECAY_FRAMES frames, counted by each frame's first marked view. Then each map's place
//   in the dirty list (directional maps first) and the indirect arguments.
// MODE_EMIT: one thread per request: the dirty list (map, mip and page, physical page, flags) and
//   the entry's request and dirty flags cleared.
// MODE_CLEAR: one workgroup per dirty page (dispatched indirectly): the layers about to be rendered
//   are cleared to the far plane (0 in reversed Z), so raster only has to add depth. The old depth
//   of the first VSM_SAVED_PAGES records is saved first.
// MODE_RESTORE: like MODE_CLEAR, but after every shadow raster of the view: a page a cull overflow
//   left unfinished gets its old depth back and stays dirty. Depth of moving casters or of the light's old
//   projection comes back only once in a row: then the dynamic layer keeps what the view drew, and a page
//   with static depth of the old projection stays unfinished. So does a page whose moving casters were
//   unfinished for too many views (VSM_PAGE_MISSED_MASK).
// The CPU model is RendererVirtualShadowMapStorage::allocate_model() and overflow_bias_update().

#if defined(MODE_MAPS)
layout(local_size_x = 256, local_size_y = 1, local_size_z = 1) in;
#else
layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;
#endif

layout(set = 0, binding = 0, std430) restrict buffer VSMPageTable {
	uint entries[];
}
vsm_page_table;

#include "vsm_mark_inc.glsl"
#include "vsm_page_table_inc.glsl"
// GodotNext: d3d12_dispatch_rows (#330). MODE_MAPS writes the dirty-page arguments as rows, and MODE_CLEAR and MODE_RESTORE run as rows.
#include "dispatch_rows_inc.glsl"

layout(set = 0, binding = 1, std430) restrict readonly buffer VSMMaps {
	VSMMapData data[];
}
vsm_maps;

layout(set = 0, binding = 2, std430) restrict buffer VSMMapState {
	uint data[];
}
map_state;

layout(set = 0, binding = 3, std430) restrict buffer VSMState {
	uint data[];
}
state;

layout(set = 0, binding = 4, std430) restrict readonly buffer VSMRequests {
	uint data[];
}
requests;

// The pool header: per physical page the owning entry plus one (0: free), the frame it was last
// requested in, and its bucket in this view's free list.
layout(set = 0, binding = 5, std430) restrict buffer VSMPages {
	uvec4 data[];
}
pages;

layout(set = 0, binding = 6, std430) restrict buffer VSMFreeList {
	uint data[];
}
free_list;

// Per dirty page: map, mip | page x << 8 | page y << 16, the physical page (x | y << 12), the
// entry's flags with the page's VSM_RECORD_* bits below them. Directional maps' pages first, each map's pages together.
layout(set = 0, binding = 7, std430) restrict buffer VSMDirty {
	uvec4 data[];
}
dirty;

#if defined(MODE_SCAN) || defined(MODE_MAPS)
// Only MODE_SCAN and MODE_MAPS bind the indirect arguments: MODE_ASSIGN, MODE_DEFER_APPLY,
// MODE_EMIT and MODE_CLEAR read them as dispatch arguments, and a storage binding in the same
// compute list would make the render graph track the wrong usage.
layout(set = 0, binding = 8, std430) restrict writeonly buffer VSMIndirect {
	uint data[];
}
indirect;
#endif

#if defined(MODE_CLEAR) || defined(MODE_RESTORE)
layout(r32ui, set = 0, binding = 9) uniform restrict uimage2DArray pool;
layout(set = 0, binding = 14, std430) restrict buffer VSMSavedPages {
	uint texels[]; // The old depth of the first VSM_SAVED_PAGES dirty records, VSM_POOL_LAYERS pages each.
}
saved_pages;

uint vsm_saved_texel(uint record, uint layer, uint x, uint y) {
	return ((record * VSM_POOL_LAYERS + layer) * VSM_PAGE_SIZE + y) * VSM_PAGE_SIZE + x;
}
#endif

#if defined(MODE_CLEAR) || defined(MODE_RESTORE) || defined(MODE_ASSIGN) || defined(MODE_DEFER_APPLY) || defined(MODE_EMIT)
// GodotNext: vsm_dynamic_layer_skip (#319). Per-physical-page bitmask cleared when layer 1 is cleared. Past the bits, the
// static clusters of each page's last draw (vsm_page_cost_word()).
layout(set = 0, binding = 13, std430) restrict buffer VSMDynamicMask {
	uint grid_width;
	uint words[];
}
dynamic_mask;
#endif

#ifdef MODE_EMIT
// GodotNext: vsm_footprint_culling (#317). Per-map dirty-page bitmask (laid out like the page
// table) and physical-page -> dirty-list index table populated alongside dirty.data.
layout(set = 0, binding = 11, std430) restrict buffer VSMDirtyMask {
	uint data[];
}
dirty_mask;

layout(set = 0, binding = 12, std430) restrict writeonly buffer VSMDirtyIndex {
	uint data[];
}
dirty_index;
#endif

#ifdef MODE_ASSIGN
// GodotNext: vsm_caching (#212). Screen pixel count per physical page written by vsm_mark_pages.glsl
// MODE_PIXEL when deferred_invalidation_budget > 0.
layout(set = 0, binding = 10, std430) restrict readonly buffer VSMPageCoverage {
	uint data[];
}
page_coverage;
#endif

layout(push_constant, std430) uniform Params {
	uint frame;
	uint cache_frames;
	uint table_maps;
	uint pool_pages;
	uint grid_width;
	uint request_capacity;
	uint phase;
	uint deferred_budget; // GodotNext: vsm_caching (#212). 0 = unlimited.
	uint error_level; // GodotNext: vsm_caching (#212). PageRecord error level of the pages this view draws.
	uint cluster_capacity; // The NextGeo shadow cluster list. 0: the budget counts pages only.
	uint pad1;
	uint pad2;
}
params;

// Used results of atomics: with D3D12 GPU-based validation, an atomic whose result is unused does not
// land (#277).
void vsm_sink(uint value) {
	if (value == 0xFFFFFFFFu) {
		state.data[VSM_STATE_SINK] = value;
	}
}

void vsm_count(uint counter) {
	vsm_sink(atomicAdd(state.data[counter], 1u));
}

uint vsm_map_state(uint region, uint map) {
	return region * params.table_maps + map;
}

uint vsm_request_count() {
	return min(state.data[VSM_STATE_REQUESTS], params.request_capacity);
}

// GodotNext: vsm_caching (#212). CPU model: RendererVirtualShadowMapStorage::coverage_bucket().
uint vsm_coverage_bucket(uint pixels) {
	if (pixels < 16u) {
		return pixels;
	}
	uint msb = uint(findMSB(pixels));
	uint sub = (pixels >> (msb - 1u)) & 1u;
	return min(16u + (msb - 4u) * 2u + sub, VSM_DEFER_BUCKET_COUNT - 1u);
}

// CPU model: RendererVirtualShadowMapStorage::defer_weight(). A page's share of the deferral budget: what its last draw
// cost the cluster list, but at least an even split of the budget over the learned page count.
uint vsm_defer_weight(uint clusters) {
	if (params.cluster_capacity == 0u) {
		return 1u;
	}
	uint unit = max(params.cluster_capacity / VSM_DEFER_COST_UNITS, 1u);
	uint per_page = (VSM_DEFER_COST_BUDGET + params.deferred_budget - 1u) / max(params.deferred_budget, 1u);
	return clamp((clusters + unit - 1u) / unit, per_page, VSM_DEFER_COST_BUDGET);
}

#ifdef MODE_UPDATE

void main() {
	uint p = gl_GlobalInvocationID.x;
	if (p >= params.pool_pages) {
		return;
	}
	uvec4 page = pages.data[p];
	uint owner = page.x;
	uint bucket = VSM_BUCKET_NONE;
	if (owner != 0u) {
		uint index = owner - 1u;
		uint entry = index < params.table_maps * VSM_ENTRIES_PER_MAP ? vsm_page_table.entries[index] : 0u;
		uvec2 xy = uvec2(p % params.grid_width, p / params.grid_width);
		if ((entry & VSM_ENTRY_ALLOCATED) == 0u || any(notEqual(vsm_entry_page(entry), xy))) {
			owner = 0u;
			page.w = 0u;
			vsm_count(VSM_STATE_ORPHANED);
		} else if ((entry & VSM_ENTRY_REQUESTED) != 0u) {
			page.y = params.frame;
			// GodotNext: vsm_caching (#212). Drawn while the cut used a larger error: refresh it, some pages per frame.
			if (((page.w & VSM_PAGE_ERROR_MASK) >> VSM_PAGE_ERROR_SHIFT) > params.error_level && (entry & VSM_ENTRY_DIRTY_STATIC) == 0u && (p + params.frame) % VSM_PAGE_REFRESH_FRAMES == 0u) {
				vsm_page_table.entries[index] = entry | VSM_ENTRY_DIRTY_STATIC;
				page.w |= VSM_PAGE_FLAG_ERROR_REFRESH;
			}
		} else {
			uint age = params.frame - page.y;
			// GodotNext: vsm_caching (#212). Evict unrequested pages whose static layer is dirty so their
			// pool slots return to the free list; keep unrequested pages that only have DIRTY_DYNAMIC so
			// their static layer 0 remains cached until requested again.
			if (age >= params.cache_frames || (entry & (VSM_ENTRY_SCROLLED | VSM_ENTRY_DIRTY_STATIC)) != 0u) {
				vsm_page_table.entries[index] = 0u;
				owner = 0u;
				page.w = 0u;
				vsm_count(VSM_STATE_EVICTED);
			} else {
				vsm_count(VSM_STATE_CACHED);
				if ((page.w & VSM_PAGE_FLAG_HAS_DYNAMIC_CURR) != 0u) {
					page.w = (page.w & (VSM_PAGE_ERROR_MASK | VSM_PAGE_FLAG_RESTORED_DYNAMIC | VSM_PAGE_MISSED_MASK)) | VSM_PAGE_FLAG_HAS_DYNAMIC_PREV;
				}
				if (age != 0u) {
					bucket = params.cache_frames - age;
				}
			}
		}
	}
	if (owner == 0u) {
		bucket = 0u;
		page.w = 0u;
	}
	page.x = owner;
	page.z = bucket;
	pages.data[p] = page;
	if (bucket != VSM_BUCKET_NONE) {
		vsm_count(VSM_STATE_BUCKETS + bucket);
	}
}

#endif

#ifdef MODE_SCAN

void main() {
	if (gl_GlobalInvocationID.x != 0u) {
		return;
	}
	uint running = 0u;
	for (uint b = 0u; b < VSM_BUCKET_COUNT; b++) {
		state.data[VSM_STATE_BUCKET_OFFSETS + b] = running;
		running += state.data[VSM_STATE_BUCKETS + b];
	}
	state.data[VSM_STATE_AVAILABLE] = running;
	// GodotNext: vsm_page_management (#320). Dispatch request-list passes indirectly over the
	// actual request count instead of the worst-case request-buffer capacity.
	indirect.data[VSM_INDIRECT_REQUESTS] = (vsm_request_count() + 63u) / 64u;
	indirect.data[VSM_INDIRECT_REQUESTS + 1u] = 1u;
	indirect.data[VSM_INDIRECT_REQUESTS + 2u] = 1u;
}

#endif

#ifdef MODE_SCATTER

void main() {
	uint p = gl_GlobalInvocationID.x;
	if (p >= params.pool_pages) {
		return;
	}
	uint bucket = pages.data[p].z;
	if (bucket == VSM_BUCKET_NONE) {
		return;
	}
	uint slot = state.data[VSM_STATE_BUCKET_OFFSETS + bucket] + atomicAdd(state.data[VSM_STATE_BUCKET_CURSORS + bucket], 1u);
	free_list.data[slot] = p;
}

#endif

#ifdef MODE_ASSIGN

// CPU model: RendererVirtualShadowMapStorage::defer_exempt(). A caster of a page with an unfinished dynamic layer may
// have changed its layer: its shadow is right only once both are drawn.
bool vsm_defer_exempt(uint entry, uint page_flags) {
	return (entry & VSM_ENTRY_DIRTY_MASK) == VSM_ENTRY_DIRTY_MASK && (page_flags & (VSM_PAGE_FLAG_RESTORED_DYNAMIC | VSM_PAGE_FLAG_ERROR_REFRESH)) == VSM_PAGE_FLAG_RESTORED_DYNAMIC;
}

void main() {
	uint i = gl_GlobalInvocationID.x;
	if (i >= vsm_request_count()) {
		return;
	}
	uint index = requests.data[i];
	uint entry = vsm_page_table.entries[index];
	bool coarse = (entry & VSM_ENTRY_COARSE) != 0u;
	uint assign_phase = params.phase & 0x7FFFFFFFu;
	bool has_dynamic_scene = (params.phase & 0x80000000u) != 0u;
	uint phase = i < min(state.data[VSM_STATE_RESIDENT], params.request_capacity) ? 0u : (coarse ? 1u : 2u);
	if (phase != assign_phase) {
		return;
	}
	uint map = index / VSM_ENTRIES_PER_MAP;
	if (coarse) {
		vsm_count(VSM_STATE_COARSE);
	}
	if ((entry & VSM_ENTRY_ALLOCATED) != 0u) {
		vsm_count(VSM_STATE_KEPT);
		bool forced_dirty = (entry & (VSM_ENTRY_SCROLLED | VSM_ENTRY_UNCACHED)) != 0u;
		if (forced_dirty) {
			entry |= VSM_ENTRY_DIRTY_MASK;
			vsm_page_table.entries[index] = entry;
			vsm_count(VSM_STATE_FORCED);
		}
		// GodotNext: vsm_caching (#212). Kept non-scrolled DIRTY_STATIC pages participate in the
		// deferred invalidation budget. A page gains a coverage bucket each time it waits,
		// so repeated invalidations of the same large receivers cannot monopolize refreshes.
		if (params.deferred_budget > 0u && !forced_dirty && (entry & VSM_ENTRY_DIRTY_STATIC) != 0u) {
			uvec2 xy = vsm_entry_page(entry);
			uint p = xy.y * params.grid_width + xy.x;
			if (p < params.pool_pages && vsm_defer_exempt(entry, pages.data[p].w)) {
				vsm_count(VSM_STATE_DEFER_EXEMPT);
			} else if (p < params.pool_pages) {
				uint deferred_count = (pages.data[p].w & VSM_PAGE_DEFER_MASK) >> VSM_PAGE_DEFER_SHIFT;
				uint b = min(vsm_coverage_bucket(page_coverage.data[p]) + deferred_count, VSM_DEFER_BUCKET_COUNT - 1u);
				pages.data[p].z = b;
				vsm_count(VSM_STATE_DEFER_WAITING);
				vsm_sink(atomicAdd(state.data[VSM_STATE_DEFER_BUCKETS + b], vsm_defer_weight(dynamic_mask.words[vsm_page_cost_word(params.pool_pages, p)])));
				return;
			}
		}
		if ((entry & VSM_ENTRY_DIRTY_MASK) != 0u) {
			vsm_sink(atomicAdd(map_state.data[vsm_map_state(VSM_MAP_STATE_DIRTY_COUNT, map)], 1u));
			if ((entry & VSM_ENTRY_DIRTY_STATIC) != 0u) {
				vsm_count(VSM_STATE_DIRTY_STATIC);
			}
			if ((entry & VSM_ENTRY_DIRTY_DYNAMIC) != 0u) {
				vsm_count(VSM_STATE_DIRTY_DYNAMIC);
			}
		}
		return;
	}
	uint slot = atomicAdd(state.data[VSM_STATE_CURSOR], 1u);
	if (slot >= state.data[VSM_STATE_AVAILABLE]) {
		vsm_page_table.entries[index] = entry | VSM_ENTRY_OVERFLOW;
		vsm_count(VSM_STATE_OVERFLOW);
		if (phase == 0u) {
			vsm_count(VSM_STATE_RESIDENT_OVERFLOW);
		}
		return;
	}
	uint p = free_list.data[slot];
	uint previous = pages.data[p].x;
	if (previous != 0u) {
		vsm_page_table.entries[previous - 1u] = 0u;
		vsm_count(VSM_STATE_STOLEN);
	}
	uvec2 xy = uvec2(p % params.grid_width, p / params.grid_width);
	vsm_page_table.entries[index] = xy.x | (xy.y << VSM_ENTRY_PAGE_BITS) | VSM_ENTRY_ALLOCATED | VSM_ENTRY_REQUESTED | VSM_ENTRY_DIRTY_MASK | (entry & (VSM_ENTRY_COARSE | VSM_ENTRY_UNCACHED));
	pages.data[p] = uvec4(index + 1u, params.frame, VSM_PAGE_NEW, has_dynamic_scene ? VSM_PAGE_FLAG_HAS_DYNAMIC_CURR : 0u);
	vsm_count(VSM_STATE_NEW);
	vsm_count(VSM_STATE_DIRTY_STATIC);
	vsm_count(VSM_STATE_DIRTY_DYNAMIC);
	vsm_sink(atomicAdd(map_state.data[vsm_map_state(VSM_MAP_STATE_DIRTY_COUNT, map)], 1u));
}

#endif

#ifdef MODE_DEFER_SCAN

// CPU model: RendererVirtualShadowMapStorage::defer_remaining(). What new and forced pages leave of the budget: they are
// priced like an average waiting page, and a quarter always stays for the waiting ones.
uint vsm_defer_remaining(uint waiting_weight, uint mandatory) {
	if (params.cluster_capacity == 0u) {
		return params.deferred_budget - min(params.deferred_budget, mandatory);
	}
	uint waiting = max(state.data[VSM_STATE_DEFER_WAITING], 1u);
	uint price = min((waiting_weight + waiting - 1u) / waiting, vsm_defer_weight(VSM_DEFER_NEW_PAGE_CLUSTERS));
	return VSM_DEFER_COST_BUDGET - min(mandatory * price, VSM_DEFER_COST_BUDGET / 4u * 3u);
}

// GodotNext: vsm_caching (#212). Walk coverage buckets from highest to lowest, granting up to
// params.deferred_budget DIRTY_STATIC pages per view (by weight with a NextGeo cluster list, see vsm_defer_weight()).
void main() {
	if (gl_GlobalInvocationID.x != 0u) {
		return;
	}
	// GodotNext: vsm_scroll_budget. New, forced and exempt pages always render: they use the budget first, so a clipmap
	// scroll defers the kept static refreshes instead of overflowing the NextGeo shadow cull
	// (RendererVirtualShadowMapStorage::allocate_model() is the CPU model).
	uint mandatory = state.data[VSM_STATE_NEW] + state.data[VSM_STATE_FORCED] + state.data[VSM_STATE_DEFER_EXEMPT];
	uint waiting_weight = 0u;
	for (uint b = 0u; b < VSM_DEFER_BUCKET_COUNT; b++) {
		waiting_weight += state.data[VSM_STATE_DEFER_BUCKETS + b];
	}
	uint remaining = vsm_defer_remaining(waiting_weight, mandatory);
	for (int b = int(VSM_DEFER_BUCKET_COUNT) - 1; b >= 0; b--) {
		uint c = state.data[VSM_STATE_DEFER_BUCKETS + uint(b)];
		uint take = min(c, remaining);
		state.data[VSM_STATE_DEFER_ALLOW + uint(b)] = take;
		remaining -= take;
	}
}

#endif

#ifdef MODE_DEFER_APPLY

// GodotNext: vsm_caching (#212). Accept up to allow[b] DIRTY_STATIC candidates per bucket; defer the
// rest by marking pages.data[p].z = VSM_DEFER_SKIPPED so MODE_EMIT preserves stale layer-0 depth and
// keeps VSM_ENTRY_DIRTY_STATIC set for subsequent frames.
void main() {
	uint i = gl_GlobalInvocationID.x;
	if (i >= vsm_request_count()) {
		return;
	}
	uint index = requests.data[i];
	uint entry = vsm_page_table.entries[index];
	if ((entry & VSM_ENTRY_ALLOCATED) == 0u || (entry & VSM_ENTRY_DIRTY_STATIC) == 0u) {
		return;
	}
	uvec2 xy = vsm_entry_page(entry);
	uint p = xy.y * params.grid_width + xy.x;
	if (p >= params.pool_pages) {
		return;
	}
	uint b = pages.data[p].z;
	if (b >= VSM_DEFER_BUCKET_COUNT) {
		return;
	}
	uint rank = atomicAdd(state.data[VSM_STATE_DEFER_USED + b], vsm_defer_weight(dynamic_mask.words[vsm_page_cost_word(params.pool_pages, p)]));
	uint map = index / VSM_ENTRIES_PER_MAP;
	if (rank < state.data[VSM_STATE_DEFER_ALLOW + b]) {
		pages.data[p].z = VSM_BUCKET_NONE;
		vsm_count(VSM_STATE_DIRTY_STATIC);
		if ((entry & VSM_ENTRY_DIRTY_DYNAMIC) != 0u) {
			vsm_count(VSM_STATE_DIRTY_DYNAMIC);
		}
		vsm_sink(atomicAdd(map_state.data[vsm_map_state(VSM_MAP_STATE_DIRTY_COUNT, map)], 1u));
	} else {
		pages.data[p].z = VSM_DEFER_SKIPPED;
		vsm_count(VSM_STATE_DEFERRED_STATIC);
		if ((entry & VSM_ENTRY_DIRTY_DYNAMIC) != 0u) {
			vsm_count(VSM_STATE_DIRTY_DYNAMIC);
			vsm_sink(atomicAdd(map_state.data[vsm_map_state(VSM_MAP_STATE_DIRTY_COUNT, map)], 1u));
		}
	}
}

#endif

#ifdef MODE_MAPS

shared uint shared_values[256];
shared bool shared_new_frame;

// RendererVirtualShadowMapStorage::overflow_bias_update().
uint vsm_bias_update(uint bias_state, uint map_requests, uint max_requests, uint overflow, bool new_frame) {
	uint bias = bias_state & 0xFFu;
	uint decay = (bias_state >> 8u) & 0xFFu;
	bool raised = !new_frame && (bias_state & VSM_OVERFLOW_BIAS_RAISED) != 0u;
	if (overflow > 0u) {
		decay = 0u;
		if (!raised && map_requests > 0u && map_requests * 2u >= max_requests) {
			bias = min(bias + 1u, VSM_OVERFLOW_MAX_BIAS);
			raised = true;
		}
	} else if (new_frame) {
		if (bias > 0u) {
			decay++;
			if (decay >= VSM_OVERFLOW_DECAY_FRAMES) {
				bias--;
				decay = 0u;
			}
		} else {
			decay = 0u;
		}
	}
	return bias | (decay << 8u) | (raised ? VSM_OVERFLOW_BIAS_RAISED : 0u) | ((bias_state & 0xFFu) << VSM_OVERFLOW_BIAS_MARKED_SHIFT);
}

// Inclusive prefix sum of shared_values over the workgroup; returns the thread's exclusive sum.
uint vsm_scan(uint value) {
	uint id = gl_LocalInvocationID.x;
	shared_values[id] = value;
	barrier();
	for (uint offset = 1u; offset < 256u; offset <<= 1u) {
		uint add = id >= offset ? shared_values[id - offset] : 0u;
		barrier();
		shared_values[id] += add;
		barrier();
	}
	return shared_values[id] - value;
}

void main() {
	uint id = gl_LocalInvocationID.x;
	uint maps = params.table_maps;
	uint per_thread = (maps + 255u) / 256u;
	uint begin = min(id * per_thread, maps);
	uint end = min(begin + per_thread, maps);
	// The first marked view of a frame: thread 0 reads the last bias frame here and writes it at the end.
	if (id == 0u) {
		shared_new_frame = state.data[VSM_STATE_BIAS_FRAME] != params.frame + 1u;
	}

	// The largest map's request count.
	uint local_max = 0u;
	for (uint m = begin; m < end; m++) {
		local_max = max(local_max, map_state.data[vsm_map_state(VSM_MAP_STATE_REQUESTS, m)]);
	}
	shared_values[id] = local_max;
	barrier();
	for (uint offset = 128u; offset > 0u; offset >>= 1u) {
		if (id < offset) {
			shared_values[id] = max(shared_values[id], shared_values[id + offset]);
		}
		barrier();
	}
	uint max_requests = shared_values[0];
	barrier();

	// Overflow bias.
	uint overflow = state.data[VSM_STATE_OVERFLOW];
	uint biased = 0u;
	for (uint m = begin; m < end; m++) {
		uint slot = vsm_map_state(VSM_MAP_STATE_BIAS, m);
		uint bias_state = vsm_bias_update(map_state.data[slot], map_state.data[vsm_map_state(VSM_MAP_STATE_REQUESTS, m)], max_requests, overflow, shared_new_frame);
		map_state.data[slot] = bias_state;
		biased += (bias_state & 0xFFu) != 0u ? 1u : 0u;
	}
	vsm_scan(biased);
	uint biased_total = shared_values[255];
	barrier();

	// Dirty list places and compact dirty-map list: directional maps first (coarsest clipmap levels
	// first so NextGeo VSM_DEFER defers excess finest pages first while keeping coarse fallback levels
	// rasterized), then the others.
	uint totals[2];
	uint map_totals[2];
	uint before = 0u;
	uint map_before = 0u;
	for (uint pass = 0u; pass < 2u; pass++) {
		uint local_sum = 0u;
		uint local_maps = 0u;
		for (uint k = begin; k < end; k++) {
			uint m = (pass == 0u) ? (maps - 1u - k) : k;
			bool directional = vsm_maps.data[m].kind == VSM_MAP_KIND_DIRECTIONAL;
			if (directional == (pass == 0u)) {
				uint c = map_state.data[vsm_map_state(VSM_MAP_STATE_DIRTY_COUNT, m)];
				local_sum += c;
				local_maps += c > 0u ? 1u : 0u;
			}
		}
		uint offset = before + vsm_scan(local_sum);
		totals[pass] = shared_values[255];
		barrier();
		uint map_offset = map_before + vsm_scan(local_maps);
		map_totals[pass] = shared_values[255];
		barrier();
		for (uint k = begin; k < end; k++) {
			uint m = (pass == 0u) ? (maps - 1u - k) : k;
			bool directional = vsm_maps.data[m].kind == VSM_MAP_KIND_DIRECTIONAL;
			if (directional == (pass == 0u)) {
				uint c = map_state.data[vsm_map_state(VSM_MAP_STATE_DIRTY_COUNT, m)];
				map_state.data[vsm_map_state(VSM_MAP_STATE_DIRTY_OFFSET, m)] = offset;
				offset += c;
				if (c > 0u) {
					map_state.data[vsm_map_state(VSM_MAP_STATE_DIRTY_MAPS, map_offset)] = m;
					map_offset++;
				}
			}
		}
		before += totals[pass];
		map_before += map_totals[pass];
	}

	if (id == 0u) {
		uint total = totals[0] + totals[1];
		state.data[VSM_STATE_DIRTY] = total;
		state.data[VSM_STATE_DIRTY_DIRECTIONAL] = totals[0];
		// GodotNext: vsm_footprint_culling (#317). Active dirty-map counts per chain.
		state.data[VSM_STATE_DIRTY_MAPS_DIRECTIONAL] = map_totals[0];
		state.data[VSM_STATE_DIRTY_MAPS_LOCAL] = map_totals[1];
		state.data[VSM_STATE_MAX_MAP_REQUESTS] = max_requests;
		state.data[VSM_STATE_BIASED_MAPS] = biased_total;
		state.data[VSM_STATE_TOTAL_OVERFLOW] += overflow;
		state.data[VSM_STATE_OVERFLOW_VIEWS] += overflow > 0u ? 1u : 0u;
		state.data[VSM_STATE_TOTAL_DROPPED] += state.data[VSM_STATE_REQUESTS_DROPPED];
		state.data[VSM_STATE_TOTAL_RESIDENT_OVERFLOW] += state.data[VSM_STATE_RESIDENT_OVERFLOW];
		// GodotNext: vsm_caching (#212).
		state.data[VSM_STATE_TOTAL_DIRTY_STATIC] += state.data[VSM_STATE_DIRTY_STATIC];
		state.data[VSM_STATE_TOTAL_DIRTY_DYNAMIC] += state.data[VSM_STATE_DIRTY_DYNAMIC];
		state.data[VSM_STATE_TOTAL_DEFERRED_STATIC] += state.data[VSM_STATE_DEFERRED_STATIC];
		state.data[VSM_STATE_TOTAL_INVALIDATED_STATIC] += state.data[VSM_STATE_INVALIDATED_STATIC];
		state.data[VSM_STATE_TOTAL_INVALIDATED_DYNAMIC] += state.data[VSM_STATE_INVALIDATED_DYNAMIC];
		state.data[VSM_STATE_VIEWS] += 1u;
		state.data[VSM_STATE_BIAS_FRAME] = params.frame + 1u;
		// One workgroup per dirty page, as rows: a full pool has 65,536 pages, one more than Direct3D 12 takes per
		// dimension (#330).
		uvec2 rows = dispatch_rows_args(totals[0]);
		indirect.data[VSM_INDIRECT_DIRECTIONAL] = rows.x;
		indirect.data[VSM_INDIRECT_DIRECTIONAL + 1u] = rows.y;
		indirect.data[VSM_INDIRECT_DIRECTIONAL + 2u] = 1u;
		rows = dispatch_rows_args(totals[1]);
		indirect.data[VSM_INDIRECT_LOCAL] = rows.x;
		indirect.data[VSM_INDIRECT_LOCAL + 1u] = rows.y;
		indirect.data[VSM_INDIRECT_LOCAL + 2u] = 1u;
		rows = dispatch_rows_args(total);
		indirect.data[VSM_INDIRECT_ALL] = rows.x;
		indirect.data[VSM_INDIRECT_ALL + 1u] = rows.y;
		indirect.data[VSM_INDIRECT_ALL + 2u] = 1u;
	}
}

#endif

#ifdef MODE_EMIT

// CPU model: RendererVirtualShadowMapStorage::dirty_record_flags(). VSM_ENTRY_SCROLLED: the page has no old depth to
// save, its static depth of an old light was already shown once, or it lacked its moving casters for too long.
uint vsm_dirty_record_flags(uint emit_flags, uint page_flags, uint cost, bool new_page) {
	bool draws_static = (emit_flags & VSM_ENTRY_DIRTY_STATIC) != 0u;
	bool draws_dynamic = (emit_flags & VSM_ENTRY_DIRTY_DYNAMIC) != 0u;
	const uint missed_too_long = VSM_PAGE_FLAG_RESTORED_DYNAMIC | VSM_PAGE_MISSED_MASK;
	bool outdated = (draws_static && (page_flags & VSM_PAGE_FLAG_RESTORED_STATIC) != 0u) || (draws_dynamic && (page_flags & missed_too_long) == missed_too_long);
	uint flags = emit_flags | (new_page || outdated ? VSM_ENTRY_SCROLLED : 0u);
	flags |= draws_dynamic && (page_flags & VSM_PAGE_FLAG_RESTORED_DYNAMIC) != 0u ? VSM_RECORD_DYNAMIC_SHOWN : 0u;
	if (draws_static) {
		flags |= min(cost, VSM_RECORD_COST_MASK) | ((page_flags & VSM_PAGE_FLAG_LIGHT_CHANGED) != 0u ? VSM_RECORD_LIGHT_CHANGED : 0u);
	}
	return flags;
}

void main() {
	uint i = gl_GlobalInvocationID.x;
	if (i >= vsm_request_count()) {
		return;
	}
	uint index = requests.data[i];
	uint entry = vsm_page_table.entries[index];
	bool allocated = (entry & VSM_ENTRY_ALLOCATED) != 0u;
	bool deferred_static = false;
	bool new_page = false;
	uint p = 0u;
	if (allocated) {
		uvec2 xy = vsm_entry_page(entry);
		p = xy.y * params.grid_width + xy.x;
		if (p < params.pool_pages && pages.data[p].z == VSM_DEFER_SKIPPED) {
			deferred_static = true;
			pages.data[p].z = VSM_BUCKET_NONE;
		} else if (p < params.pool_pages && pages.data[p].z == VSM_PAGE_NEW) {
			new_page = true;
			pages.data[p].z = VSM_BUCKET_NONE;
		}
	}
	uint emit_flags = entry & VSM_ENTRY_FLAGS_MASK;
	if (deferred_static) {
		emit_flags &= ~VSM_ENTRY_DIRTY_STATIC;
	}
	if (allocated && (emit_flags & VSM_ENTRY_DIRTY_MASK) != 0u) {
		uint map = index / VSM_ENTRIES_PER_MAP;
		uint position = map_state.data[vsm_map_state(VSM_MAP_STATE_DIRTY_OFFSET, map)] + atomicAdd(map_state.data[vsm_map_state(VSM_MAP_STATE_DIRTY_CURSOR, map)], 1u);
		uint local = index - map * VSM_ENTRIES_PER_MAP;
		uint mip = 0u;
		while (mip + 1u < VSM_MIP_COUNT && local >= vsm_mip_entry_offset(mip + 1u)) {
			mip++;
		}
		uint pages_per_side = VSM_PAGES_PER_SIDE >> mip;
		uint in_mip = local - vsm_mip_entry_offset(mip);
		uint page_x = in_mip % pages_per_side;
		uint page_y = in_mip / pages_per_side;
		if (position < params.pool_pages) {
			bool in_pool = p < params.pool_pages;
			uint record_flags = vsm_dirty_record_flags(emit_flags, in_pool ? pages.data[p].w : 0u, in_pool ? dynamic_mask.words[vsm_page_cost_word(params.pool_pages, p)] : 0u, new_page);
			dirty.data[position] = uvec4(map, mip | (page_x << 8u) | (page_y << 16u), entry & ~VSM_ENTRY_FLAGS_MASK, record_flags);
			// GodotNext: vsm_footprint_culling (#317). Record the dirty bit and physical-page -> dirty-index mapping.
			if (p < params.pool_pages) {
				vsm_sink(atomicOr(dirty_mask.data[map * VSM_DIRTY_MASK_WORDS_PER_MAP + (local >> 5u)], 1u << (local & 31u)));
				dirty_index.data[p] = position;
			}
		}
	}
	bool refresh_deferred = false;
	if (allocated && p < params.pool_pages && (entry & VSM_ENTRY_DIRTY_MASK) != 0u) {
		uint flags = pages.data[p].w;
		refresh_deferred = deferred_static && (flags & VSM_PAGE_FLAG_ERROR_REFRESH) != 0u;
		flags &= ~VSM_PAGE_FLAG_ERROR_REFRESH;
		// Layer 1 may be redrawn while the static depth still waits.
		if ((emit_flags & VSM_ENTRY_DIRTY_DYNAMIC) != 0u) {
			uint prev = (flags & VSM_PAGE_FLAG_HAS_DYNAMIC_CURR) != 0u ? VSM_PAGE_FLAG_HAS_DYNAMIC_PREV : 0u;
			// CPU model: RendererVirtualShadowMapStorage::page_flags_emitted(). A finished draw ends the count.
			uint missed = (flags & VSM_PAGE_FLAG_RESTORED_DYNAMIC) != 0u ? min((flags & VSM_PAGE_MISSED_MASK) + (1u << VSM_PAGE_MISSED_SHIFT), VSM_PAGE_MISSED_MASK) : 0u;
			flags = (flags & ~(VSM_PAGE_FLAG_HAS_DYNAMIC_PREV | VSM_PAGE_FLAG_HAS_DYNAMIC_CURR | VSM_PAGE_FLAG_RESTORED_DYNAMIC | VSM_PAGE_MISSED_MASK)) | prev | missed;
		}
		if ((emit_flags & VSM_ENTRY_DIRTY_STATIC) != 0u) {
			flags = (flags & ~(VSM_PAGE_ERROR_MASK | VSM_PAGE_FLAG_LIGHT_CHANGED | VSM_PAGE_FLAG_RESTORED_STATIC)) | (params.error_level << VSM_PAGE_ERROR_SHIFT);
		}
		uint deferred_count = (flags & VSM_PAGE_DEFER_MASK) >> VSM_PAGE_DEFER_SHIFT;
		uint next_count = deferred_static ? min(deferred_count + 1u, VSM_DEFER_BUCKET_COUNT - 1u) : ((emit_flags & VSM_ENTRY_DIRTY_STATIC) != 0u ? 0u : deferred_count);
		pages.data[p].w = (flags & ~VSM_PAGE_DEFER_MASK) | (next_count << VSM_PAGE_DEFER_SHIFT);
	}
	uint cleared = VSM_ENTRY_REQUESTED | VSM_ENTRY_COARSE | VSM_ENTRY_DIRTY_DYNAMIC | VSM_ENTRY_SCROLLED;
	if (!deferred_static || refresh_deferred) { // A deferred refresh leaves a valid page, not a dirty one.
		cleared |= VSM_ENTRY_DIRTY_STATIC;
	}
	if (allocated) {
		cleared |= VSM_ENTRY_OVERFLOW;
	}
	vsm_page_table.entries[index] = entry & ~cleared;
}

#endif

#ifdef MODE_CLEAR

void main() {
	uint record = dispatch_rows_group();
	if (record >= state.data[VSM_STATE_DIRTY]) {
		return;
	}
	uvec4 page = dirty.data[record];
	uvec2 phys = vsm_entry_page(page.z);
	ivec2 base = ivec2(phys * VSM_PAGE_SIZE);
	bool static_layer = (page.w & VSM_ENTRY_DIRTY_STATIC) != 0u;
	bool dynamic_layer = (page.w & VSM_ENTRY_DIRTY_DYNAMIC) != 0u;
	// The last moment the old depth exists: MODE_RESTORE needs it when the cull drops casters of this page.
	bool save = vsm_dirty_record_saved(record, page.w);
	bool save_dynamic = vsm_dirty_record_whole(record, page.w);
	if (static_layer && gl_LocalInvocationID.x == 0u) {
		uint p = phys.y * params.grid_width + phys.x;
		if (p < params.pool_pages) {
			dynamic_mask.words[vsm_page_cost_word(params.pool_pages, p)] = 0u;
		}
	}
	if (dynamic_layer && gl_LocalInvocationID.x == 0u) {
		uint p = phys.y * params.grid_width + phys.x;
		if (p < params.pool_pages) {
			uint prev_mask = atomicAnd(dynamic_mask.words[p >> 5u], ~(1u << (p & 31u)));
			// Keep the atomic result live for D3D12 GBV (#277) without tripping VSM_STATE_SINK when a full 32-page word is 0xFFFFFFFFu.
			if (prev_mask == 0xFFFFFFFFu && params.pool_pages == 0xFFFFFFFFu) {
				state.data[VSM_STATE_SINK] = prev_mask;
			}
		}
	}
	for (uint y = 0u; y < VSM_PAGE_SIZE; y++) {
		for (uint x = gl_LocalInvocationID.x; x < VSM_PAGE_SIZE; x += 64u) {
			ivec2 texel = base + ivec2(x, y);
			if (static_layer) {
				if (save) {
					saved_pages.texels[vsm_saved_texel(record, 0u, x, y)] = imageLoad(pool, ivec3(texel, 0)).r;
				}
				imageStore(pool, ivec3(texel, 0), uvec4(0u));
			}
			if (dynamic_layer) {
				if (save_dynamic) {
					saved_pages.texels[vsm_saved_texel(record, 1u, x, y)] = imageLoad(pool, ivec3(texel, 1)).r;
				}
				imageStore(pool, ivec3(texel, 1), uvec4(0u));
			}
		}
	}
}

#endif

#ifdef MODE_RESTORE

// After MODE_EMIT only a cull that ran out of room sets VSM_ENTRY_SCROLLED, so past the raster it means "unfinished".
shared uint s_entry;

void main() {
	uint record = dispatch_rows_group();
	if (record >= min(state.data[VSM_STATE_DIRTY], params.pool_pages)) {
		return;
	}
	uvec4 page = dirty.data[record];
	if (!vsm_dirty_record_saved(record, page.w)) {
		return;
	}
	uint index = vsm_entry_index(page.x, page.y & 0xFFu, uvec2((page.y >> 8u) & 0xFFu, (page.y >> 16u) & 0xFFu));
	if (gl_LocalInvocationID.x == 0u) {
		s_entry = vsm_page_table.entries[index];
	}
	memoryBarrierShared();
	barrier();
	uint entry = s_entry;
	const uint unfinished = VSM_ENTRY_ALLOCATED | VSM_ENTRY_SCROLLED;
	if ((entry & unfinished) != unfinished || (entry & ~VSM_ENTRY_FLAGS_MASK) != page.z) {
		return;
	}
	uvec2 phys = vsm_entry_page(page.z);
	ivec2 base = ivec2(phys * VSM_PAGE_SIZE);
	bool static_layer = (page.w & VSM_ENTRY_DIRTY_STATIC) != 0u;
	bool dynamic_layer = (page.w & VSM_ENTRY_DIRTY_DYNAMIC) != 0u;
	bool old_dynamic = dynamic_layer && vsm_dirty_record_whole(record, page.w); // Else it keeps what this view drew.
	for (uint y = 0u; y < VSM_PAGE_SIZE; y++) {
		for (uint x = gl_LocalInvocationID.x; x < VSM_PAGE_SIZE; x += 64u) {
			ivec2 texel = base + ivec2(x, y);
			if (static_layer) {
				imageStore(pool, ivec3(texel, 0), uvec4(saved_pages.texels[vsm_saved_texel(record, 0u, x, y)]));
			}
			if (old_dynamic) {
				imageStore(pool, ivec3(texel, 1), uvec4(saved_pages.texels[vsm_saved_texel(record, 1u, x, y)]));
			}
		}
	}
	if (gl_LocalInvocationID.x == 0u) {
		uint p = phys.y * params.grid_width + phys.x;
		if (p < params.pool_pages) {
			if (static_layer) {
				// The failed draw counted only part of the page, or nothing when it never reached the cluster cull.
				uint word = vsm_page_cost_word(params.pool_pages, p);
				dynamic_mask.words[word] = max(page.w & VSM_RECORD_COST_MASK, min(dynamic_mask.words[word], 0x3FFFFFFFu) * 2u);
			}
			// Depth of moving casters or of the light's old projection may come back only once in a row.
			pages.data[p].w |= ((page.w & VSM_RECORD_LIGHT_CHANGED) != 0u ? VSM_PAGE_FLAG_RESTORED_STATIC : 0u) | (dynamic_layer ? VSM_PAGE_FLAG_RESTORED_DYNAMIC : 0u);
			if (old_dynamic) {
				uint prev_mask = atomicOr(dynamic_mask.words[p >> 5u], 1u << (p & 31u));
				if (prev_mask == 0xFFFFFFFFu && params.pool_pages == 0xFFFFFFFFu) {
					state.data[VSM_STATE_SINK] = prev_mask;
				}
			}
		}
		vsm_page_table.entries[index] = (entry & ~(VSM_ENTRY_SCROLLED | VSM_ENTRY_OVERFLOW)) | (page.w & VSM_ENTRY_DIRTY_MASK);
		vsm_count(VSM_STATE_TOTAL_RESTORED);
	}
}

#endif

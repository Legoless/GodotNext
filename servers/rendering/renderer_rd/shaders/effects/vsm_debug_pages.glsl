#[compute]

#version 450

#VERSION_DEFINES

// GodotNext: vsm_settings_debug (#221, plan §21.3.2). Per-physical-page data for the VSM_CACHE and
// VSM_OVERDRAW debug draws (vsm_debug.glsl), from the view's dirty-page list, its non-Nanite
// instance-page pairs, its page-routed non-Nanite draws (#318), and its NextGeo cluster-page pairs.
// Runs only while one of those draws is on; it writes nothing the renderer reads.
// page_info[p]: bit 0 the static layer was rendered this view, bit 1 the dynamic layer, bits 8 and up
// the pairs/draws rasterized into the page. page_info[pool_pages] is the #277 sink.
// MODE_CLEAR: one thread per page. MODE_DIRTY: one thread per dirty record. MODE_PAIRS /
// MODE_NANITE_PAIRS / MODE_ROUTED_DRAWS: a grid-stride loop over the list (which holds up to 1 << 22
// entries, more than 65,535 groups of 64 threads).

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

layout(set = 0, binding = 0, std430) restrict readonly buffer AllocState {
	uint data[];
}
alloc_state;

layout(set = 0, binding = 1, std430) restrict readonly buffer DirtyList {
	uvec4 data[];
}
dirty;

layout(set = 0, binding = 2, std430) restrict readonly buffer Pairs {
	uvec4 data[];
}
pairs;

layout(set = 0, binding = 3, std430) restrict readonly buffer CullState {
	uint data[];
}
cull_state;

layout(set = 0, binding = 4, std430) restrict buffer PageInfo {
	uint data[];
}
page_info;

layout(push_constant, std430) uniform Params {
	uint pool_pages;
	uint grid_width;
	uint pair_capacity; // 0 without non-Nanite pairs this view.
	uint pair_stride; // MODE_PAIRS / MODE_NANITE_PAIRS / MODE_ROUTED_DRAWS: the dispatched threads.
	uint table_maps; // MODE_ROUTED_DRAWS: the page table's map count.
	uint pad0;
	uint pad1;
	uint pad2;
}
params;

#ifdef MODE_ROUTED_DRAWS
layout(set = 0, binding = 5, std430) restrict readonly buffer VSMPageTable {
	uint entries[];
}
vsm_page_table;

#include "../vsm_page_table_inc.glsl"
#include "../vsm_mark_inc.glsl"

layout(set = 0, binding = 6, std430) restrict readonly buffer VSMMaps {
	VSMMapData data[];
}
vsm_maps;

layout(set = 0, binding = 7, std430) restrict readonly buffer VSMDirtyMask {
	uint data[];
}
vsm_dirty_mask;

layout(set = 0, binding = 8, std430) restrict readonly buffer VSMDirtyIndex {
	uint data[];
}
vsm_dirty_index;
#endif

uint page_index(uint phys_entry) {
	uint x = phys_entry & VSM_ENTRY_PAGE_MASK;
	uint y = (phys_entry >> VSM_ENTRY_PAGE_BITS) & VSM_ENTRY_PAGE_MASK;
	return y * params.grid_width + x;
}

#ifdef MODE_ROUTED_DRAWS
void accumulate_routed_page(uint p_entry, uint p_dirty_count, uint p_req_dirty, uint p_map, uint p_mip) {
	if ((p_entry & VSM_ENTRY_ALLOCATED) == 0u) {
		return;
	}
	uint page = page_index(p_entry);
	if (page >= params.pool_pages) {
		return;
	}
	uint d = vsm_dirty_index.data[page];
	if (d >= p_dirty_count) {
		return;
	}
	uvec4 rec = dirty.data[d];
	if (rec.x != p_map || (rec.y & 0xFFu) != p_mip || (rec.w & p_req_dirty) == 0u) {
		return;
	}
	// #277: every atomic's result is used.
	if (atomicAdd(page_info.data[page], 256u) == 0xFFFFFFFFu) {
		page_info.data[params.pool_pages] = 1u;
	}
}
#endif

void main() {
	uint index = gl_GlobalInvocationID.x;
#ifdef MODE_CLEAR
	if (index <= params.pool_pages) {
		page_info.data[index] = 0u;
	}
#endif
#ifdef MODE_DIRTY
	uint count = min(alloc_state.data[VSM_STATE_DIRTY], params.pool_pages);
	if (index < count) {
		uvec4 record = dirty.data[index];
		uint page = page_index(record.z);
		if (page < params.pool_pages) {
			uint bits = ((record.w & VSM_ENTRY_DIRTY_STATIC) != 0u ? 1u : 0u) | ((record.w & VSM_ENTRY_DIRTY_DYNAMIC) != 0u ? 2u : 0u);
			// #277: every atomic's result is used.
			if (atomicOr(page_info.data[page], bits) == 0xFFFFFFFFu) {
				page_info.data[params.pool_pages] = 1u;
			}
		}
	}
#endif
#ifdef MODE_PAIRS
	uint count = min(cull_state.data[0], params.pair_capacity);
	// A pair's record indexes this view's dirty list.
	uint dirty_count = min(alloc_state.data[VSM_STATE_DIRTY], params.pool_pages);
	uint stride = max(params.pair_stride, 1u);
	for (uint i = index; i < count; i += stride) {
		uint record_index = pairs.data[i].z & 0x7FFFFFFFu;
		if (record_index < dirty_count) {
			uint page = page_index(dirty.data[record_index].z);
			if (page < params.pool_pages) {
				// #277: every atomic's result is used.
				if (atomicAdd(page_info.data[page], 256u) == 0xFFFFFFFFu) {
					page_info.data[params.pool_pages] = 1u;
				}
			}
		}
	}
#endif
#ifdef MODE_NANITE_PAIRS
	// GodotNext: vsm_nanite (#217). Count NextGeo (cluster, dirty_page) pairs into VSM_OVERDRAW.
	// cull_state binds NextGeoVSMCounters (word 11 = cluster_count); pairs binds VSMClusters (z = dirty_idx).
	uint count = min(cull_state.data[11], params.pair_capacity);
	uint dirty_count = min(alloc_state.data[VSM_STATE_DIRTY], params.pool_pages);
	uint stride = max(params.pair_stride, 1u);
	for (uint i = index; i < count; i += stride) {
		uint record_index = pairs.data[i].z;
		if (record_index < dirty_count) {
			uint page = page_index(dirty.data[record_index].z);
			if (page < params.pool_pages) {
				// #277: every atomic's result is used.
				if (atomicAdd(page_info.data[page], 256u) == 0xFFFFFFFFu) {
					page_info.data[params.pool_pages] = 1u;
				}
			}
		}
	}
#endif
#ifdef MODE_ROUTED_DRAWS
	// GodotNext: vsm_non_nanite_page_routing (#318, step 3). Count page-routed non-Nanite draws
	// (2 uvec4 per draw in pairs, total in cull_state.data[7]) into every covered dirty page of
	// their layer for VSM_OVERDRAW.
	uint count = min(cull_state.data[7], params.pair_capacity);
	uint dirty_count = min(alloc_state.data[VSM_STATE_DIRTY], params.pool_pages);
	uint stride = max(params.pair_stride, 1u);
	for (uint i = index; i < count; i += stride) {
		uvec4 w0 = pairs.data[i * 2u + 0u];
		uvec4 w1 = pairs.data[i * 2u + 1u];
		uint map = w0.z & 0xFFFFu;
		uint mip = (w0.z >> 16u) & 0xFFu;
		if (map >= params.table_maps || mip >= VSM_MIP_COUNT) {
			continue;
		}
		uint side = VSM_PAGES_PER_SIDE >> mip;
		uvec2 wp_min = uvec2(w1.x & 0xFFu, (w1.x >> 8u) & 0xFFu);
		uvec2 wp_max = uvec2((w1.x >> 16u) & 0xFFu, (w1.x >> 24u) & 0xFFu);
		if (wp_min.x > wp_max.x || wp_min.y > wp_max.y || wp_max.x >= side || wp_max.y >= side) {
			continue;
		}
		VSMMapData md = vsm_maps.data[map];
		if (md.kind == VSM_MAP_KIND_NONE) {
			continue;
		}
		uint req_dirty = (w0.z >> 31u) != 0u ? VSM_ENTRY_DIRTY_DYNAMIC : VSM_ENTRY_DIRTY_STATIC;
		bool is_dir = (md.kind == VSM_MAP_KIND_DIRECTIONAL);
		uint mask = side - 1u;
		ivec2 mip_origin = md.origin >> int(mip);
		uint sx0 = is_dir ? ((uint(mip_origin.x) + wp_min.x) & mask) : wp_min.x;
		uint sx1 = is_dir ? ((uint(mip_origin.x) + wp_max.x) & mask) : wp_max.x;
		uint xm0;
		uint xm1;
		vsm_dirty_mask_x_masks(side, sx0, sx1, xm0, xm1);
		uint mip_off = vsm_mip_entry_offset(mip);
		uint map_mask_base = map * VSM_DIRTY_MASK_WORDS_PER_MAP;
		uint map_entry_base = map * VSM_ENTRIES_PER_MAP;
		for (uint wy = wp_min.y; wy <= wp_max.y; wy++) {
			uint sy = is_dir ? ((uint(mip_origin.y) + wy) & mask) : wy;
			uint row_base = mip_off + sy * side;
			if (side > 32u) {
				uint row_word = map_mask_base + (row_base >> 5u);
				if (xm0 != 0u) {
					uint bits = vsm_dirty_mask.data[row_word] & xm0;
					while (bits != 0u) {
						uint b = uint(findLSB(bits));
						bits &= bits - 1u;
						accumulate_routed_page(vsm_page_table.entries[map_entry_base + row_base + b], dirty_count, req_dirty, map, mip);
					}
				}
				if (xm1 != 0u) {
					uint bits = vsm_dirty_mask.data[row_word + 1u] & xm1;
					while (bits != 0u) {
						uint b = uint(findLSB(bits));
						bits &= bits - 1u;
						accumulate_routed_page(vsm_page_table.entries[map_entry_base + row_base + 32u + b], dirty_count, req_dirty, map, mip);
					}
				}
			} else {
				uint shift = row_base & 31u;
				uint bits = (vsm_dirty_mask.data[map_mask_base + (row_base >> 5u)] >> shift) & xm0;
				while (bits != 0u) {
					uint b = uint(findLSB(bits));
					bits &= bits - 1u;
					accumulate_routed_page(vsm_page_table.entries[map_entry_base + row_base + b], dirty_count, req_dirty, map, mip);
				}
			}
		}
	}
#endif
}

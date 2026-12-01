#[compute]

#version 450
#extension GL_EXT_samplerless_texture_functions : enable

#VERSION_DEFINES

#if defined(NEXTGEO_USE_SUBGROUP_BALLOT) && !defined(INIT_INDIRECT)
#extension GL_KHR_shader_subgroup_basic : enable
#extension GL_KHR_shader_subgroup_ballot : enable
#extension GL_KHR_shader_subgroup_vote : enable
#endif

// GodotNext: nextgeo_resolve (#80, plan §6.1, §7.4).
// 8x8 tile classifier over RB_TEX_NEXTGEO_VISIBILITY: builds per-MaterialBucket
// indirect draw arguments ({6, tile_count, 0, 0}) and compacted tile lists.

// clang-format off
#include "nextgeo_records_inc.glsl"
#include "tessellation_inc.glsl"
#include "voxel_inc.glsl"
// clang-format on

#ifdef INIT_INDIRECT
layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;
#else
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
#endif

const uint NEXTGEO_CLASSIFY_FLAG_WRITE_BUCKET_IMG = 1u << 0u;
const uint NEXTGEO_CLASSIFY_FLAG_COLLECT_STATS = 1u << 1u;

layout(push_constant, std430) uniform PushParams {
	uvec2 viewport_size;
	uint bucket_count;
	uint max_tiles;
	uint flags;
	uint pad0;
	uint pad1;
	uint pad2;
}
push_params;

layout(set = 0, binding = 0) uniform utexture2D visibility_tex;

layout(set = 0, binding = 1, std430) buffer restrict readonly VisibleClusters {
	uvec2 data[];
}
visible_clusters;

layout(set = 0, binding = 2, std430) buffer restrict readonly Instances {
	NextGeoInstanceRecord data[];
}
records;

layout(set = 0, binding = 3, std430) buffer restrict readonly Meshes {
	NextGeoMeshRecord data[];
}
meshes;

layout(set = 0, binding = 4, std430) buffer restrict readonly ClusterTable {
	uvec4 data[];
}
cluster_table;

layout(set = 0, binding = 5, std430) buffer restrict readonly BucketTable {
	uint data[];
}
bucket_table;

layout(set = 0, binding = 6, std430) buffer restrict IndirectArgs {
	uvec4 data[];
}
indirect_args;

layout(set = 0, binding = 7, std430) buffer restrict writeonly TileList {
	uint data[];
}
tile_list;

// GodotNext: nextgeo_tessellation (#163). Compact diced patch records (dummy buffer when off).
layout(set = 0, binding = 8, std430) buffer restrict readonly NextGeoDicedPatches {
	NextGeoDicedPatchRecord data[];
}
diced_patches;

// GodotNext: nextgeo_voxels (#165). Page arena (for per-voxel surface_id) and visible voxel bricks (dummy buffers when off).
layout(set = 0, binding = 9, std430) buffer restrict readonly Pages {
	uint data[];
}
pages;

layout(set = 0, binding = 10, std430) buffer restrict readonly NextGeoVisibleVoxelBricks {
	uvec4 data[];
}
visible_voxel_bricks;

#ifndef INIT_INDIRECT
// GodotNext: nextgeo_resolve (#321). Per-pixel material bucket image (0xFFFFFFFFu = empty).
layout(r32ui, set = 0, binding = 11) uniform restrict writeonly uimage2D material_bucket_img;
#endif

// GodotNext: nextgeo_resolve (#321). Mixed-tile and (tile, bucket) pair debug counters.
layout(set = 0, binding = 12, std430) buffer restrict ResolveStats {
	uint mixed_tiles;
	uint tile_bucket_pairs;
	uint active_tiles;
	uint sink;
}
resolve_stats;

// #277: Keep atomic return values live for D3D12 GBV without corrupting counters.
void classify_sink(uint p_val) {
	if (p_val == 0xFFFFFFFFu && push_params.max_tiles == 0xFFFFFFFFu) {
		resolve_stats.sink = p_val;
	}
}

#ifdef INIT_INDIRECT
void main() {
	uint slot = gl_GlobalInvocationID.x;
	if (slot == 0u) {
		resolve_stats.mixed_tiles = 0u;
		resolve_stats.tile_bucket_pairs = 0u;
		resolve_stats.active_tiles = 0u;
	}
	if (slot >= push_params.bucket_count) {
		return;
	}
	// D3D12-safe zero firstInstance (plan §7.4 D2); tile_list_base is passed via push constant.
	indirect_args.data[slot] = uvec4(6u, 0u, 0u, 0u);
}
#else
#ifdef NEXTGEO_USE_SUBGROUP_BALLOT
// GodotNext: nextgeo_resolve (#323, #321). Subgroup-ballot unique-bucket deduplication with shared-memory
// combine only when the subgroup is narrower than the 64-thread tile.
shared uint sg_unique_buckets[64];
shared uint sg_unique_count;
shared uint sg_tile_bucket0;
shared uint sg_tile_mixed;
shared uint sg_tile_pairs;
#else
shared uint tile_buckets[64];
shared uint tile_mixed;
shared uint tile_pairs;
#endif

void main() {
	uint tid = gl_LocalInvocationIndex;
#ifndef NEXTGEO_USE_SUBGROUP_BALLOT
	if (tid == 0u) {
		tile_mixed = 0u;
		tile_pairs = 0u;
	}
#endif
	ivec2 px = ivec2(gl_GlobalInvocationID.xy);
	uint my_bucket = 0xFFFFFFFFu;

	if (px.x < int(push_params.viewport_size.x) && px.y < int(push_params.viewport_size.y)) {
		uint vis_id = texelFetch(visibility_tex, px, 0).r;
		if (vis_id != 0xFFFFFFFFu) {
			uint vis_cluster = vis_id >> 7u;
			if (nextgeo_vis_is_voxel(vis_cluster)) {
				uint brick_idx = nextgeo_vis_voxel_brick_index(vis_cluster);
				uint voxel_idx = vis_id & 0x3Fu;
				uvec4 brick_entry = visible_voxel_bricks.data[brick_idx];
				NextGeoInstanceRecord record = records.data[brick_entry.x];
				if ((record.flags & NEXTGEO_RECORD_VALID) != 0u) {
					uint brick_word = brick_entry.y;
					uint occ_lo = pages.data[brick_word + 4u];
					uint occ_hi = pages.data[brick_word + 5u];
					if (nextgeo_voxel_is_occupied(occ_lo, occ_hi, voxel_idx)) {
						uint rank = nextgeo_voxel_rank(occ_lo, occ_hi, voxel_idx);
						uint w1 = pages.data[brick_word + NEXTGEO_VOXEL_BRICK_HEADER_WORDS + rank * NEXTGEO_VOXEL_DATA_WORDS + 1u];
						uint surface_id = (w1 >> 24u) & 0xFFu;
						if (surface_id < 32u && (record.surface_mask & (1u << surface_id)) != 0u) {
							uint candidate = bucket_table.data[record.bucket_base + surface_id] & NEXTGEO_BUCKET_ID_MASK;
							if (candidate < push_params.bucket_count) {
								my_bucket = candidate;
							}
						}
					}
				}
			} else {
				bool valid_vis = true;
				if (nextgeo_vis_is_patch(vis_cluster)) {
					vis_cluster = diced_patches.data[nextgeo_vis_patch_index(vis_cluster)].cluster_slot;
				} else if (!nextgeo_vis_is_normal(vis_cluster)) {
					valid_vis = false;
				}
				if (valid_vis) {
					uvec2 entry = visible_clusters.data[vis_cluster];
					NextGeoInstanceRecord record = records.data[entry.x];
					if ((record.flags & NEXTGEO_RECORD_VALID) != 0u) {
						NextGeoMeshRecord mesh = meshes.data[record.virtual_mesh];
						if (mesh.page_count > 0u && entry.y >= mesh.cluster_offset) {
							uint local_cluster = entry.y - mesh.cluster_offset;
							if (local_cluster < mesh.cluster_count) {
								uvec4 desc = cluster_table.data[mesh.page_table_offset + local_cluster];
								uint surface_id = desc.w & 0xFFFFu;
								if (surface_id < 32u && (record.surface_mask & (1u << surface_id)) != 0u) {
									uint candidate = bucket_table.data[record.bucket_base + surface_id] & NEXTGEO_BUCKET_ID_MASK;
									if (candidate < push_params.bucket_count) {
										my_bucket = candidate;
									}
								}
							}
						}
					}
				}
			}
		}
		if ((push_params.flags & NEXTGEO_CLASSIFY_FLAG_WRITE_BUCKET_IMG) != 0u) {
			imageStore(material_bucket_img, px, uvec4(my_bucket, 0u, 0u, 0u));
		}
	}

	bool collect_stats = (push_params.flags & NEXTGEO_CLASSIFY_FLAG_COLLECT_STATS) != 0u;

#ifdef NEXTGEO_USE_SUBGROUP_BALLOT
	// All 64 threads reach this point: subgroupBallotBitCount(subgroupBallot(true)) is the active
	// subgroup width, so multi_sg is dynamically uniform across the 64-thread workgroup.
	bool multi_sg = subgroupBallotBitCount(subgroupBallot(true)) < 64u;
	if (multi_sg && tid == 0u) {
		sg_unique_count = 0u;
		sg_tile_bucket0 = my_bucket;
		sg_tile_mixed = 0u;
		sg_tile_pairs = 0u;
	}
	bool sg_first = false;
	if (my_bucket != 0xFFFFFFFFu) {
		uvec4 sg_mask;
		while (true) {
			uint first_bucket = subgroupBroadcastFirst(my_bucket);
			bool match = (my_bucket == first_bucket);
			sg_mask = subgroupBallot(match);
			if (match) {
				break;
			}
		}
		sg_first = (subgroupBallotExclusiveBitCount(sg_mask) == 0u);
	}
	bool tile_first = sg_first;
	if (multi_sg) {
		barrier();
		if (collect_stats) {
			bool sg_diff = subgroupAny(my_bucket != sg_tile_bucket0);
			if (subgroupElect() && sg_diff) {
				atomicOr(sg_tile_mixed, 1u);
			}
		}
		uint my_slot = 0u;
		if (sg_first) {
			my_slot = atomicAdd(sg_unique_count, 1u);
			sg_unique_buckets[my_slot] = my_bucket;
		}
		barrier();
		if (sg_first) {
			for (uint prev = 0u; prev < my_slot; prev++) {
				if (sg_unique_buckets[prev] == my_bucket) {
					tile_first = false;
					break;
				}
			}
		}
	}
	if (tile_first) {
		uint slot = atomicAdd(indirect_args.data[my_bucket].y, 1u);
		if (slot < push_params.max_tiles) {
			tile_list.data[my_bucket * push_params.max_tiles + slot] = (gl_WorkGroupID.x & 0xFFFFu) | (gl_WorkGroupID.y << 16u);
		}
	}
	if (collect_stats) {
		if (multi_sg) {
			uint sg_pairs = subgroupBallotBitCount(subgroupBallot(tile_first));
			if (subgroupElect() && sg_pairs > 0u) {
				atomicAdd(sg_tile_pairs, sg_pairs);
			}
			barrier();
			if (tid == 0u && sg_tile_pairs > 0u) {
				classify_sink(atomicAdd(resolve_stats.active_tiles, 1u));
				classify_sink(atomicAdd(resolve_stats.tile_bucket_pairs, sg_tile_pairs));
				if (sg_tile_mixed != 0u) {
					classify_sink(atomicAdd(resolve_stats.mixed_tiles, 1u));
				}
			}
		} else {
			uint pairs = subgroupBallotBitCount(subgroupBallot(tile_first));
			uint b0 = subgroupBroadcastFirst(my_bucket);
			bool is_mixed = !subgroupAll(my_bucket == b0);
			if (subgroupElect() && pairs > 0u) {
				classify_sink(atomicAdd(resolve_stats.active_tiles, 1u));
				classify_sink(atomicAdd(resolve_stats.tile_bucket_pairs, pairs));
				if (is_mixed) {
					classify_sink(atomicAdd(resolve_stats.mixed_tiles, 1u));
				}
			}
		}
	}
#else
	tile_buckets[tid] = my_bucket;
	barrier();

	if (my_bucket != tile_buckets[0]) {
		atomicOr(tile_mixed, 1u);
	}
	barrier();

	if (tile_mixed == 0u) {
		if (tid == 0u && my_bucket != 0xFFFFFFFFu) {
			uint slot = atomicAdd(indirect_args.data[my_bucket].y, 1u);
			if (slot < push_params.max_tiles) {
				tile_list.data[my_bucket * push_params.max_tiles + slot] = (gl_WorkGroupID.x & 0xFFFFu) | (gl_WorkGroupID.y << 16u);
			}
			if (collect_stats) {
				classify_sink(atomicAdd(resolve_stats.active_tiles, 1u));
				classify_sink(atomicAdd(resolve_stats.tile_bucket_pairs, 1u));
			}
		}
		return;
	}

	if (my_bucket != 0xFFFFFFFFu) {
		bool first_occurrence = true;
		for (uint prev = 0u; prev < tid; prev++) {
			if (tile_buckets[prev] == my_bucket) {
				first_occurrence = false;
				break;
			}
		}
		if (first_occurrence) {
			uint slot = atomicAdd(indirect_args.data[my_bucket].y, 1u);
			if (slot < push_params.max_tiles) {
				tile_list.data[my_bucket * push_params.max_tiles + slot] = (gl_WorkGroupID.x & 0xFFFFu) | (gl_WorkGroupID.y << 16u);
			}
			if (collect_stats) {
				atomicAdd(tile_pairs, 1u);
			}
		}
	}
	if (collect_stats) {
		barrier();
		if (tid == 0u && tile_pairs > 0u) {
			classify_sink(atomicAdd(resolve_stats.active_tiles, 1u));
			classify_sink(atomicAdd(resolve_stats.tile_bucket_pairs, tile_pairs));
			classify_sink(atomicAdd(resolve_stats.mixed_tiles, 1u));
		}
	}
#endif
}
#endif

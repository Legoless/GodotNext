/**************************************************************************/
/*  virtual_mesh_storage.h                                                */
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

#include "core/math/vector2.h"
#include "core/object/worker_thread_pool.h"
#include "core/os/mutex.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/templates/local_vector.h"
#include "core/templates/rid.h"
#include "core/templates/safe_refcount.h"
#include "servers/rendering/rendering_server_types.h"
#include "servers/rendering/storage/spline_deform.h"

// GodotNext: nextgeo_instance_records (#75, plan §6.3, §9), nextgeo_residency (#78)
//
// The persistent GPU instance/mesh records and fixed-slot streaming page arena
// that NextGeo's cull and raster read. Record layout is a std430 contract:
// change it in the GLSL copy (shaders/nextgeo/nextgeo_records_inc.glsl) in the
// same commit.
class RendererVirtualMeshStorage {
public:
	// Per-instance record. 224 B, 256 B under REAL_T_IS_DOUBLE (plan §6.3).
	enum RecordFlags : uint32_t {
		RECORD_VALID = 1u << 0,
		RECORD_VISIBLE = 1u << 1,
		RECORD_CAST_SHADOW_OFF = 0u << 2,
		RECORD_CAST_SHADOW_ON = 1u << 2,
		RECORD_CAST_SHADOW_DOUBLE_SIDED = 2u << 2,
		RECORD_CAST_SHADOW_SHADOWS_ONLY = 3u << 2,
		RECORD_CAST_SHADOW_MASK = 3u << 2,
		RECORD_MOVED = 1u << 4,
		RECORD_TELEPORTED = 1u << 5,
		RECORD_HAS_SKELETON = 1u << 6,
		RECORD_HAS_INSTANCE_UNIFORMS = 1u << 7,
		RECORD_RT_STATIC = 1u << 8,
		RECORD_RT_SKINNED = 1u << 9,
		RECORD_RT_ALPHA_AS_OPAQUE = 1u << 10,
		RECORD_RT_FAR = 1u << 11,
		// GodotNext: vsm_caching (#212, plan §21.3 contract S5). Per-instance VSM cache behavior
		// (bits 12-13, matching RSE::ShadowCacheInvalidation) and resolved dynamic layer bit (bit 14).
		RECORD_VSM_CACHE_AUTO = 0u << 12,
		RECORD_VSM_CACHE_ALWAYS = 1u << 12,
		RECORD_VSM_CACHE_RIGID = 2u << 12,
		RECORD_VSM_CACHE_STATIC = 3u << 12,
		RECORD_VSM_CACHE_MODE_SHIFT = 12u,
		RECORD_VSM_CACHE_MODE_MASK = 3u << 12,
		RECORD_VSM_DYNAMIC = 1u << 14,
		// GodotNext: nextgeo_vertex_offset (#164, plan §21.4 N5). Per-instance opt-in RT proxy WPO evaluation.
		RECORD_RT_EVALUATE_VERTEX_OFFSET = 1u << 15,
		// GodotNext: nextgeo_skinned_runtime (#160, plan §21.4 contract N8). Skinned VGD instance with a
		// valid 3D skeleton palette in the skin palette arena.
		RECORD_SKINNED_PALETTE = 1u << 16,
		// GodotNext: nextgeo_foliage_instancing (#151, plan §21.4 N10, GN-7, GN-12).
		RECORD_MULTIMESH_PARENT = 1u << 17,
		RECORD_MULTIMESH_ELEMENT = 1u << 18,
		RECORD_NON_UNIFORM_SCALE = 1u << 19,
		RECORD_HAS_INSTANCE_COLOR = 1u << 20,
		RECORD_HAS_INSTANCE_CUSTOM = 1u << 21,
		RECORD_HAS_ASSEMBLY = 1u << 22,
		RECORD_ASSEMBLY_PART = 1u << 23,
		// GodotNext: spline_meshes (#161, plan §21.4 contract N12). Bit 24 marks an active spline record;
		// bits 25..31 store the 7-bit index into the compact spline deformation SSBO (up to 127).
		RECORD_HAS_SPLINE = 1u << 24,
		RECORD_SPLINE_INDEX_SHIFT = 25u,
		RECORD_SPLINE_INDEX_MASK = 0xFE000000u,
	};

	// gi_flags.
	enum GIFlags : uint32_t {
		GI_MODE_NONE = 0u << 0,
		GI_MODE_STATIC = 1u << 0,
		GI_MODE_DYNAMIC = 2u << 0,
		GI_MODE_MASK = 3u << 0,
		GI_LIGHTMAPPED = 1u << 2,
	};

	struct Record {
		float transform[3][4] = { { 1.0f, 0.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 1.0f, 0.0f } };
		float prev_transform[3][4] = { { 1.0f, 0.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 1.0f, 0.0f } };
		float world_aabb_min[4] = { 0.0f, 0.0f, 0.0f, 0.0f }; // w = max scale.
		float world_aabb_max[4] = { 0.0f, 0.0f, 0.0f, 1.0f }; // w = lod_bias.
		float prev_world_aabb_min[4] = { 0.0f, 0.0f, 0.0f, 0.0f }; // w = programmable_raster_distance (#153).
		float prev_world_aabb_max[4] = { 0.0f, 0.0f, 0.0f, 0.0f }; // w = displacement_bound (#150).
		uint32_t virtual_mesh = UINT32_MAX;
		uint32_t page_table_offset = 0; // floatBitsToUint(vertex_offset_disable_distance) (#164; 0 = never).
		uint32_t surface_mask = 0;
		uint32_t bucket_base = 0;
		uint32_t layer_mask = 0xFFFFFFFFu;
		uint32_t flags = 0;
		uint32_t gi_flags = 0; // Low 16 bits: GI flags; high 16 bits: float16 vertex_offset_bound (#164).
		uint32_t pad0 = 0; // Fixed-function shadow surface_mask (#155).
		uint32_t tlas_instance_index = UINT32_MAX;
		uint32_t blas_handle = UINT32_MAX;
		uint32_t rt_arena_chunk = UINT32_MAX;
		uint32_t rt_arena_offset = 0;
		uint32_t src_page_table = UINT32_MAX;
		uint32_t card_set = UINT32_MAX;
		uint32_t pad1[2] = { 0, 0 }; // [0] = per-surface cull_disabled_mask, [1] = per-surface cull_front_mask (#82).
#ifdef REAL_T_IS_DOUBLE
		float model_precision[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		float prev_model_precision[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
#endif
	};

	// Per-mesh record, 32 B. It exists only while the mesh has live instances.
	struct MeshRecord {
		uint32_t bvh_node_offset = 0;
		uint32_t bvh_level_count = 0;
		uint32_t cluster_offset = 0;
		uint32_t cluster_count = 0;
		uint32_t group_offset = 0;
		uint32_t page_table_offset = 0;
		uint32_t page_count = 0;
		uint32_t surface_count = 0;
	};

	// GodotNext: nextgeo_tessellation (#163) & nextgeo_voxels (#165) shared 25-bit visibility cluster ID partition.
	// 32-bit visibility ID = (25-bit vis_cluster << 7) | (7-bit triangle/micro-triangle index), background = 0xFFFFFFFF.
	//   Normal clusters:         0x00000000 .. 0x017FFFFF (up to 24M visible clusters)
	//   Tessellation patches:    0x01800000 .. 0x01BFFFFF (#163, 4M diced sub-patches, <= 128 micro-tris each)
	//   Nanite Voxel bricks:     0x01C00000 .. 0x01FFFFFF (reserved for #165; 0x01FFFFFF|127 = background sentinel)
	// Mirrored in nextgeo_visibility.h, nextgeo_raster_bins.h, shaders/nextgeo/visibility_inc.glsl,
	// nextgeo_records_inc.glsl, and nextgeo_cull_inc.glsl: change all in the same commit.
	static constexpr uint32_t VIS_NORMAL_MAX = 0x017FFFFFu;
	static constexpr uint32_t VIS_PATCH_BASE = 0x01800000u;
	static constexpr uint32_t VIS_PATCH_MASK = 0x01C00000u;
	static constexpr uint32_t VIS_PATCH_INDEX_MASK = 0x003FFFFFu;
	static constexpr uint32_t VIS_VOXEL_BASE = 0x01C00000u;
	static constexpr uint32_t VIS_VOXEL_MASK = 0x01C00000u;

	// GodotNext: nextgeo_foliage_instancing (#151, plan §21.4 N10, GN-7). Per-record sideband attributes (48 B std430),
	// parallel to Record: INSTANCE_COLOR, INSTANCE_CUSTOM, parent record index, element INSTANCE_ID, and distance range.
	struct InstanceAttributes {
		float color[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
		float custom_data[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		// [0] = parent_record_idx (UINT32_MAX if none), [1] = element_index (INSTANCE_ID),
		// [2] = floatBitsToUint(visibility_range_begin), [3] = floatBitsToUint(visibility_range_end).
		uint32_t meta[4] = { UINT32_MAX, 0u, 0u, 0u };
	};

	// Per-bucket-slot surface and cull masks (16 B std430), indexed by (bucket_base >> 5) for GPU assembly expansion.
	struct BucketSurfaceMaskGPU {
		uint32_t surface_mask = 0u;
		uint32_t shadow_surface_mask = 0u;
		uint32_t cull_disabled_mask = 0u;
		uint32_t cull_front_mask = 0u;
	};

	// GPU Nanite Assembly descriptors (std430, <= 2 levels: instance -> part -> sub-part).
	struct AssemblyHeaderGPU {
		uint32_t direct_part_offset = 0u;
		uint32_t direct_part_count = 0u;
		uint32_t child_offset = 0u;
		uint32_t child_count = 0u;
		uint32_t leaf_count = 0u;
		uint32_t pad0 = 0u;
		uint32_t pad1 = 0u;
		uint32_t pad2 = 0u;
	};

	struct AssemblyChildGPU {
		float transform[3][4] = { { 1.0f, 0.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 1.0f, 0.0f } };
		uint32_t part_offset = 0u;
		uint32_t part_count = 0u;
		uint32_t pad0 = 0u;
		uint32_t pad1 = 0u;
	};

	struct AssemblyPartGPU {
		float transform[3][4] = { { 1.0f, 0.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 1.0f, 0.0f } };
		float local_aabb_min[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		float local_aabb_max[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		uint32_t part_virtual_mesh = UINT32_MAX;
		uint32_t unique_part_index = 0u;
		uint32_t surface_mask = 0u;
		uint32_t pad0 = 0u;
	};

	struct AssemblyLeafCPU {
		RID mesh;
		uint32_t part_mesh_index = UINT32_MAX;
		uint32_t unique_part_index = 0u;
		Transform3D world_transform;
		AABB local_aabb;
	};

	struct MultiMeshExpandEntry {
		uint32_t parent_record = UINT32_MAX;
		uint32_t range_base = 0u;
		uint32_t range_count = 0u;
		RID multimesh;
		RID mesh;
		uint64_t last_serial = 0u;
		uint64_t last_expand_frame = UINT64_MAX;
		bool active = false;
		bool dirty = true;
		bool dirty_last = false;
	};

	// GodotNext: nextgeo_sw_raster (#162, plan §21.4 N3). The raster-feature table. A raster bin is keyed
	// by (feature mask, material shader version); the fixed-function bin has no feature bit. Each entry
	// names the pass it rasterizes for, so the VSM page raster (#217) shares the table, and every later
	// feature adds its VSM entry in the same change. The GLSL copy is
	// shaders/nextgeo/raster_features_inc.glsl: change both in the same commit.
	enum RasterFeature : uint32_t {
		RASTER_FEATURE_MASKED = 1u << 0,
		RASTER_FEATURE_VERTEX_OFFSET = 1u << 1,
		RASTER_FEATURE_DEPTH_OFFSET = 1u << 2,
		RASTER_FEATURE_TWO_SIDED = 1u << 3,
		RASTER_FEATURE_SKINNED = 1u << 4,
		RASTER_FEATURE_DISPLACED = 1u << 5,
		RASTER_FEATURE_SPLINE = 1u << 6,
		RASTER_FEATURE_VOXEL = 1u << 7,
		RASTER_FEATURE_ASSEMBLY = 1u << 8,
		RASTER_FEATURE_ALL = (1u << 9) - 1u,
	};

	enum RasterPass : uint32_t {
		RASTER_PASS_VISIBILITY = 0, // The main-view visibility buffer (#162).
		RASTER_PASS_VSM = 1, // The virtual shadow map page pool (#217).
		RASTER_PASS_MAX,
	};

	// Bins of the visibility pass. Cluster cull compacts one software list and one hardware list per bin
	// and phase; each bin is one indirect software dispatch and one indirect-count hardware draw.
	// GodotNext: nextgeo_raster_bins (#155, plan §21.4 N3, N4). RASTER_BIN_COUNT counts the bins with
	// material-free pipelines (FIXED). RASTER_BIN_PROGRAMMABLE marks a table entry whose surfaces get a
	// programmable bin, 1 to RASTER_BIN_PROGRAMMABLE_MAX, from the RasterBinRegistry below.
	enum RasterBin : uint32_t {
		RASTER_BIN_FIXED = 0,
		RASTER_BIN_COUNT,
		RASTER_BIN_PROGRAMMABLE = 0xFFu,
	};
	static constexpr uint32_t RASTER_BIN_PROGRAMMABLE_MAX = 64;
	static constexpr uint32_t RASTER_BIN_LIMIT = RASTER_BIN_PROGRAMMABLE_MAX + 1;
	// The features that need the material's raster program (vertex(), displacement(), and the coverage subset of
	// fragment()). TWO_SIDED needs none: every bin flips facing from the per-surface cull bits.
	// GodotNext: nextgeo_displacement (#150, plan §21.4 N11). Include RASTER_FEATURE_DISPLACED.
	// GodotNext: nextgeo_masked_two_sided (#153). Split pixel-programmable (demotable past programmable_raster_distance)
	// from vertex-programmable features.
	static constexpr uint32_t RASTER_PIXEL_PROGRAMMABLE_FEATURES = RASTER_FEATURE_MASKED | RASTER_FEATURE_DEPTH_OFFSET;
	static constexpr uint32_t RASTER_VERTEX_PROGRAMMABLE_FEATURES = RASTER_FEATURE_VERTEX_OFFSET | RASTER_FEATURE_DISPLACED;
	static constexpr uint32_t RASTER_PROGRAM_FEATURES = RASTER_PIXEL_PROGRAMMABLE_FEATURES | RASTER_VERTEX_PROGRAMMABLE_FEATURES;

	struct RasterBinEntry {
		uint32_t features;
		RasterPass pass;
		RasterBin bin;
		const char *name;
	};

	static constexpr RasterBinEntry RASTER_BIN_TABLE[] = {
		{ 0u, RASTER_PASS_VISIBILITY, RASTER_BIN_FIXED, "FIXED" },
		// #217's page raster: the same triangle setup (sw_raster_setup_inc.glsl), 32-bit depth.
		{ 0u, RASTER_PASS_VSM, RASTER_BIN_FIXED, "VSM_FIXED" },
		// #155: one entry per feature; a surface's bin rasterizes all of its features. The VSM entries use
		// the raster target's depth-only mode (raster_material_inc.glsl, NEXTGEO_RASTER_DEPTH_ONLY).
		{ RASTER_FEATURE_TWO_SIDED, RASTER_PASS_VISIBILITY, RASTER_BIN_FIXED, "TWO_SIDED" },
		{ RASTER_FEATURE_TWO_SIDED, RASTER_PASS_VSM, RASTER_BIN_FIXED, "VSM_TWO_SIDED" },
		{ RASTER_FEATURE_MASKED, RASTER_PASS_VISIBILITY, RASTER_BIN_PROGRAMMABLE, "MASKED" },
		{ RASTER_FEATURE_MASKED, RASTER_PASS_VSM, RASTER_BIN_PROGRAMMABLE, "VSM_MASKED" },
		{ RASTER_FEATURE_VERTEX_OFFSET, RASTER_PASS_VISIBILITY, RASTER_BIN_PROGRAMMABLE, "VERTEX_OFFSET" },
		{ RASTER_FEATURE_VERTEX_OFFSET, RASTER_PASS_VSM, RASTER_BIN_PROGRAMMABLE, "VSM_VERTEX_OFFSET" },
		// GodotNext: depth_offset (#149, plan §21.4 contract N6). Pixel depth offset (DEPTH_OFFSET) in visibility and VSM bins.
		{ RASTER_FEATURE_DEPTH_OFFSET, RASTER_PASS_VISIBILITY, RASTER_BIN_PROGRAMMABLE, "DEPTH_OFFSET" },
		{ RASTER_FEATURE_DEPTH_OFFSET, RASTER_PASS_VSM, RASTER_BIN_PROGRAMMABLE, "VSM_DEPTH_OFFSET" },
		// GodotNext: nextgeo_displacement (#150). Displaced surfaces route through programmable raster bins (#163 adds dicing).
		{ RASTER_FEATURE_DISPLACED, RASTER_PASS_VISIBILITY, RASTER_BIN_PROGRAMMABLE, "DISPLACED" },
		{ RASTER_FEATURE_DISPLACED, RASTER_PASS_VSM, RASTER_BIN_PROGRAMMABLE, "VSM_DISPLACED" },
		// GodotNext: spline_meshes (#161, plan §21.4 contract N12). Fixed-function Hermite spline deform
		// runs at vertex fetch in both visibility and VSM fixed and programmable bins.
		{ RASTER_FEATURE_SPLINE, RASTER_PASS_VISIBILITY, RASTER_BIN_FIXED, "SPLINE" },
		{ RASTER_FEATURE_SPLINE, RASTER_PASS_VSM, RASTER_BIN_FIXED, "VSM_SPLINE" },
		// GodotNext: nextgeo_skinned_runtime (#160, plan §21.4 contract N8). Skinned surfaces skin in-raster
		// on fixed-function (opaque) and programmable (masked/WPO/depth-offset/displaced) bins across
		// visibility and VSM passes.
		{ RASTER_FEATURE_SKINNED, RASTER_PASS_VISIBILITY, RASTER_BIN_FIXED, "SKINNED" },
		{ RASTER_FEATURE_SKINNED, RASTER_PASS_VSM, RASTER_BIN_FIXED, "VSM_SKINNED" },
		// GodotNext: nextgeo_foliage_instancing (#151, plan §21.4 GN-7). Assembly parts expand to leaf records
		// and rasterize through fixed or per-part programmable bins in both visibility and VSM passes.
		{ RASTER_FEATURE_ASSEMBLY, RASTER_PASS_VISIBILITY, RASTER_BIN_FIXED, "ASSEMBLY" },
		{ RASTER_FEATURE_ASSEMBLY, RASTER_PASS_VSM, RASTER_BIN_FIXED, "VSM_ASSEMBLY" },
		// GodotNext: nextgeo_voxels (#165, plan §21.4 N10). Sparse 4^3 voxel bricks SW-splat into vis64 and VSM pool.
		{ RASTER_FEATURE_VOXEL, RASTER_PASS_VISIBILITY, RASTER_BIN_FIXED, "VOXEL" },
		{ RASTER_FEATURE_VOXEL, RASTER_PASS_VSM, RASTER_BIN_FIXED, "VSM_VOXEL" },
	};
	static constexpr uint32_t RASTER_BIN_TABLE_SIZE = sizeof(RASTER_BIN_TABLE) / sizeof(RASTER_BIN_TABLE[0]);

	// The table entry that rasterizes exactly p_features for p_pass, or -1 when no entry does.
	static constexpr int32_t find_raster_bin_entry(uint32_t p_features, RasterPass p_pass) {
		for (uint32_t i = 0; i < RASTER_BIN_TABLE_SIZE; i++) {
			if (RASTER_BIN_TABLE[i].features == p_features && RASTER_BIN_TABLE[i].pass == p_pass) {
				return int32_t(i);
			}
		}
		return -1;
	}

	// GodotNext: nextgeo_raster_bins (#155). The bin kind that rasterizes a surface with p_features for
	// p_pass: RASTER_BIN_FIXED, RASTER_BIN_PROGRAMMABLE, or -1 when a feature has no entry for that
	// pass yet (the surface keeps its legacy route).
	static constexpr int32_t resolve_raster_bin(uint32_t p_features, RasterPass p_pass) {
		int32_t bin = int32_t(RASTER_BIN_FIXED);
		for (uint32_t bit = 1u; bit != 0u && bit <= RASTER_FEATURE_ALL; bit <<= 1u) {
			if ((p_features & bit) == 0u) {
				continue;
			}
			const int32_t entry = find_raster_bin_entry(bit, p_pass);
			if (entry < 0) {
				return -1;
			}
			if (RASTER_BIN_TABLE[entry].bin == RASTER_BIN_PROGRAMMABLE) {
				bin = int32_t(RASTER_BIN_PROGRAMMABLE);
			}
		}
		if ((p_features & ~uint32_t(RASTER_FEATURE_ALL)) != 0u) {
			return -1;
		}
		return bin;
	}

	// GodotNext: nextgeo_raster_bins (#155, plan §21.4 N3). Programmable raster bins. A bin is keyed by
	// (feature mask, material shader version) as N3 states, plus the material: a bin binds one material's
	// parameters (its uniform buffer and textures) per dispatch. The (instance, surface) records that
	// route through a bin hold a reference; the last release frees the bin index for reuse.
	struct RasterBinKey {
		uint32_t features = 0;
		RID shader_version;
		RID material;

		bool operator==(const RasterBinKey &p_other) const {
			return features == p_other.features && shader_version == p_other.shader_version && material == p_other.material;
		}
	};

	class RasterBinRegistry {
		RasterBinKey keys[RASTER_BIN_LIMIT];
		uint32_t refcounts[RASTER_BIN_LIMIT] = {};
		uint32_t active_count = 0;

	public:
		// The bin of p_key, with one more reference: the bin that already holds the key, else the lowest
		// free bin. 0 (RASTER_BIN_FIXED) when the key has no program feature or every bin is taken.
		uint32_t acquire(const RasterBinKey &p_key) {
			if ((p_key.features & RASTER_PROGRAM_FEATURES) == 0u) {
				return RASTER_BIN_FIXED;
			}
			uint32_t free_bin = 0;
			for (uint32_t bin = 1; bin < RASTER_BIN_LIMIT; bin++) {
				if (refcounts[bin] > 0u && keys[bin] == p_key) {
					refcounts[bin]++;
					return bin;
				}
				if (refcounts[bin] == 0u && free_bin == 0u) {
					free_bin = bin;
				}
			}
			if (free_bin == 0u) {
				return RASTER_BIN_FIXED;
			}
			keys[free_bin] = p_key;
			refcounts[free_bin] = 1u;
			active_count++;
			return free_bin;
		}

		void release(uint32_t p_bin) {
			if (p_bin == RASTER_BIN_FIXED || p_bin >= RASTER_BIN_LIMIT || refcounts[p_bin] == 0u) {
				return;
			}
			refcounts[p_bin]--;
			if (refcounts[p_bin] == 0u) {
				keys[p_bin] = RasterBinKey();
				active_count--;
			}
		}

		uint32_t get_refcount(uint32_t p_bin) const { return p_bin < RASTER_BIN_LIMIT ? refcounts[p_bin] : 0u; }
		const RasterBinKey &get_key(uint32_t p_bin) const { return keys[p_bin < RASTER_BIN_LIMIT ? p_bin : 0u]; }
		uint32_t get_active_count() const { return active_count; }
	};

	static constexpr uint32_t RECORD_BYTES = sizeof(Record);
	static constexpr uint32_t MESH_RECORD_BYTES = sizeof(MeshRecord);
	static constexpr uint32_t INITIAL_RECORD_CAPACITY = 4096;
	static constexpr uint32_t INVALID_PAGE_SLOT = 0xFFFFFFFFu;
	static constexpr uint32_t DEFAULT_GEOMETRY_CACHE_MB = 512;
	// Shaders and RenderingDevice address the page arena with 32-bit byte offsets.
	static constexpr uint64_t PAGE_ARENA_MAX_BYTES = 0xFFFF0000ull;
	static constexpr uint32_t DEFAULT_PAGE_UPLOAD_KIB_PER_FRAME = 4096;
	static constexpr uint64_t DEFAULT_IO_DELAY_SEED = 0x6E676D3738ULL;

	struct UploadRun {
		uint32_t first = 0;
		uint32_t count = 0;
	};

	// GodotNext: nextgeo_visibility_raster (#83). 16 B per-cluster GPU lookup
	// pointing into the global page arena for vertex-pulling hardware raster.
	struct ClusterGPUDesc {
		uint32_t pos_word_offset = 0;
		uint32_t tri_byte_offset = 0;
		uint32_t stride_and_counts = 0; // bits 0..7 = float stride, 8..15 = verts, 16..23 = tris, 24..31 = vertex_layout.
		uint32_t surface_and_page = 0; // bits 0..15 = surface_id, 16..31 = page_id.
	};

	// GodotNext: nextgeo_skinned_runtime (#160, plan §21.4 contract N8). 16 B per-record side table
	// entry (std430 uvec4) pointing into the GPU skeleton palette arena (3 x vec4 rows per bone).
	struct SkinInstanceInfo {
		uint32_t current_palette_offset = UINT32_MAX; // vec4 offset of bone 0 in current frame palette.
		uint32_t prev_palette_offset = UINT32_MAX; // vec4 offset of bone 0 in previous frame palette.
		uint32_t bone_count = 0; // 0 when unskinned / invalid.
		uint32_t max_bone_scale_bits = 0x3F800000u; // floatBitsToUint(max_bone_scale), 1.0f default.
	};

	// GodotNext: nextgeo_skinned_runtime (#160). Cached per-cluster bone entry for CPU_cut_hash.
	struct ClusterSkinBone {
		uint16_t global_bone = 0;
		float aabb_min[3] = { 0.0f, 0.0f, 0.0f };
		float aabb_max[3] = { 0.0f, 0.0f, 0.0f };
	};

	// GodotNext: nextgeo_foliage_wind (#152, plan §21.4 contract N10).
	// Shared std430 GPU structs for per-scenario wind parameters and per-mesh procedural wind skeletons
	// (1 trunk + <= 8 branches, evaluated in-shader per instance with 0 bytes per-instance palette memory).
	static constexpr uint32_t WIND_MAX_BONES = 9u;
	static constexpr uint32_t WIND_PARAM_FLAG_ENABLED = 1u << 0;

	struct WindParamsGPU {
		float direction[3] = { 1.0f, 0.0f, 0.0f };
		float strength = 0.0f;
		float time = 0.0f;
		float prev_time = 0.0f;
		float gust_frequency = 1.0f;
		uint32_t flags = 0u;
		uint32_t mesh_count = 0u;
		uint32_t pad0 = 0u;
		uint32_t pad1 = 0u;
		uint32_t pad2 = 0u;
	};
	static_assert(sizeof(WindParamsGPU) == 48, "WindParamsGPU must match GLSL std430 layout (48 bytes).");

	struct WindBoneGPU {
		float rest_pos[3] = { 0.0f, 0.0f, 0.0f };
		float lever_length = 1.0f;
		float axis[3] = { 0.0f, 1.0f, 0.0f };
		float stiffness = 0.5f;
		float max_sway = 0.0f;
		float sway_phase = 0.0f;
		float branch_weight = 0.0f;
		float pad0 = 0.0f;
		// GodotNext: nextgeo_dynamic_wind (#296). Per-bone mass and aerodynamic wind catch.
		float mass = 1.0f;
		float wind_catch = 1.0f;
		float pad1 = 0.0f;
		float pad2 = 0.0f;
	};
	static_assert(sizeof(WindBoneGPU) == 64, "WindBoneGPU must match GLSL std430 layout (64 bytes).");

	struct WindMeshGPU {
		uint32_t bone_count = 0u;
		float max_sway = 0.0f;
		float base_height = 0.0f;
		float top_height = 1.0f;
		WindBoneGPU bones[WIND_MAX_BONES];
	};
	static_assert(sizeof(WindMeshGPU) == 592, "WindMeshGPU must match GLSL std430 layout (592 bytes).");

	// GodotNext: nextgeo_dynamic_wind (#296, plan §21.4).
	// GPU per-bone dynamic wind simulation modes, local wind forces, shared/promoted simulation slots,
	// and per-bone spring+flutter state layout matching shaders/nextgeo/nextgeo_dynamic_wind.glsl.
	enum DynamicWindMode : uint32_t {
		DYNAMIC_WIND_MODE_FORCE_BASED = 0u,
		DYNAMIC_WIND_MODE_PARAMETRIC = 1u,
	};
	static constexpr uint32_t DYNAMIC_WIND_SHARED_SLOTS_PER_MESH = 4u;
	static constexpr uint32_t DYNAMIC_WIND_SETTLE_MIN_FRAMES = 8u;
	static constexpr uint32_t DYNAMIC_WIND_SETTLE_MAX_FRAMES = 90u;

	enum DynamicWindSlotFlags : uint32_t {
		DYNAMIC_WIND_SLOT_FLAG_ACTIVE = 1u << 0,
		DYNAMIC_WIND_SLOT_FLAG_PROMOTED = 1u << 1,
		DYNAMIC_WIND_SLOT_FLAG_RESET = 1u << 2,
		DYNAMIC_WIND_SLOT_FLAG_WARM_START = 1u << 3,
	};

	struct WindForceGPU {
		float position_radius[4] = { 0.0f, 0.0f, 0.0f, 0.0f }; // xyz = world pos, w = radius
		float direction_strength[4] = { 0.0f, 0.0f, 0.0f, 0.0f }; // xyz = normalized dir (or 0 for radial), w = strength
		float falloff_flags[4] = { 1.0f, 0.0f, 0.0f, 0.0f }; // x = falloff, y = is_radial (>0.5 radial), zw = pad
	};
	static_assert(sizeof(WindForceGPU) == 48, "WindForceGPU must match GLSL std430 layout (48 bytes).");

	struct DynamicWindSlotDescGPU {
		float transform[3][4] = { { 1.0f, 0.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 1.0f, 0.0f } };
		uint32_t mesh_index = UINT32_MAX;
		uint32_t bone_count = 0u;
		uint32_t palette_bone_offset = UINT32_MAX;
		uint32_t flags = 0u;
		int32_t warm_start_slot = -1;
		float phase_offset = 0.0f;
		float pad0 = 0.0f;
		float pad1 = 0.0f;
	};
	static_assert(sizeof(DynamicWindSlotDescGPU) == 80, "DynamicWindSlotDescGPU must match GLSL std430 layout (80 bytes).");

	struct DynamicWindBoneStateGPU {
		float sway_u = 0.0f;
		float vel_u = 0.0f;
		float sway_v = 0.0f;
		float vel_v = 0.0f;
		float prev_total_u = 0.0f;
		float prev_total_v = 0.0f;
		float flutter_phase = 0.0f;
		float initialized = 0.0f;
	};
	static_assert(sizeof(DynamicWindBoneStateGPU) == 32, "DynamicWindBoneStateGPU must match GLSL std430 layout (32 bytes).");

	struct DynamicWindStats {
		bool setting_enabled = false;
		uint32_t mode = DYNAMIC_WIND_MODE_FORCE_BASED;
		bool floor_supported = false;
		uint32_t floor_reason = 1u;
		uint32_t shared_slots = 0u;
		uint32_t promoted_instances = 0u;
		uint32_t active_slots = 0u;
		uint32_t local_force_count = 0u;
		uint32_t palette_bones = 0u;
	};

	// GodotNext: nextgeo_residency (#78). CPU mirror of resident cluster
	// refinement metadata so CPU_cut_hash matches cluster_cull.glsl bit-for-bit.
	struct ClusterRefineInfo {
		float bounds[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		float group_lod[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		float group_error = 0.0f;
		int32_t refined_group = -1;
		bool valid = false;
	};

	// GodotNext: nextgeo_residency (#78). Main-view page request entry.
	struct PageRequest {
		uint32_t mesh_index = UINT32_MAX;
		uint32_t page_id = UINT32_MAX;
		bool visible = true;
		float distance = 0.0f;
		float px_error = 0.0f;
	};

	struct MeshInfo {
		RenderingServerTypes::VirtualGeometryDesc desc;
		MeshRecord record;
		RID mesh;
		uint32_t mesh_index = UINT32_MAX;
		uint64_t generation = 1;
		uint32_t live_instances = 0;
		bool record_dirty = false;
		// GodotNext: nextgeo_gpu_cull (#76). The mesh's DAG blob in the global
		// DAG buffer; the mesh record's offsets are relative to its base.
		uint32_t dag_offset = 0;
		uint32_t dag_size = 0;
		AABB stripped_mesh_bounds; // BVH root in mesh space, independent of streamed page residency.
		// GodotNext: nextgeo_visibility_raster (#83) / nextgeo_residency (#78).
		uint32_t cluster_table_offset = 0;
		uint32_t cluster_table_size = 0;
		Vector<uint8_t> cluster_blob;

		// Residency & streaming (#78).
		uint32_t total_page_count = 0;
		uint32_t root_page_count = 0;
		uint32_t group_count = 0;
		uint32_t layout_stride = 0;
		uint32_t vertex_layout = 0;
		// GodotNext: nextgeo_skinned_runtime (#160). 0 (unskinned), 4 or 8 bone influences per vertex.
		uint32_t skin_influences = 0;
		// Per-local-cluster global byte offset into page_buffer to the #159 skinning block (UINT32_MAX = unskinned).
		LocalVector<uint32_t> cluster_skin_offsets;
		// CPU mirror of resident cluster bone-space AABBs for CPU_cut_hash parity.
		LocalVector<LocalVector<ClusterSkinBone>> cluster_skin_bones;
		LocalVector<uint32_t> group_page_ids;
		LocalVector<LocalVector<uint32_t>> group_pages; // Distinct pages holding clusters of group g.
		LocalVector<uint32_t> page_first_cluster;
		LocalVector<uint32_t> page_cluster_counts;
		LocalVector<uint32_t> page_to_slot; // Fixed arena slot, or INVALID_PAGE_SLOT (0xFFFFFFFFu).
		LocalVector<uint32_t> resident_bitset;
		LocalVector<uint32_t> refine_ok_bitset;
		LocalVector<LocalVector<uint32_t>> page_parents;
		LocalVector<LocalVector<uint32_t>> page_children;
		LocalVector<uint32_t> page_topo_depth;
		LocalVector<uint32_t> resident_child_count;
		// The last ancestor walk that passed each page, and the largest error it carried (_touch_page_and_ancestors()).
		LocalVector<uint64_t> page_walk;
		LocalVector<float> page_walk_error;
		LocalVector<ClusterRefineInfo> cluster_refine;
		uint32_t residency_refine_word_offset = 0;
		uint32_t residency_page_table_word_offset = 0;
		bool page_dag_ready = false;
		bool page_dag_scanning = false;
		// GodotNext: nextgeo_rt_native (#156). Bumped whenever refine_ok is recomputed, that is on
		// every residency change, so native RT buckets know when to take their cut again.
		uint64_t residency_generation = 0;

		// GodotNext: nextgeo_foliage_instancing (#151, plan §21.4 GN-7). Optional 2-level assembly metadata.
		bool has_assembly = false;
		bool assembly_part_refs_held = false;
		uint32_t assembly_leaf_count = 0;
		LocalVector<RID> assembly_unique_part_meshes;
		// GodotNext: nextgeo_voxels (#165). True when the mesh's `.ngm` pages carry sparse 4^3 voxel bricks.
		bool has_voxels = false;
		uint32_t voxel_brick_count = 0;
	};

	RendererVirtualMeshStorage();
	virtual ~RendererVirtualMeshStorage();

	// Mesh records.
	void mesh_set_virtual_geometry(RID p_mesh, const RenderingServerTypes::VirtualGeometryDesc &p_desc);
	void mesh_clear_virtual_geometry(RID p_mesh, uint32_t p_reason);
	bool mesh_has_virtual_geometry(RID p_mesh) const;
	uint32_t mesh_get_live_instance_count(RID p_mesh) const;
	const RenderingServerTypes::VirtualGeometryDesc *mesh_get_virtual_geometry_desc(RID p_mesh) const;
	// GodotNext: nextgeo_exclusive_dispatch (#79). The surface is inside the
	// mesh's eligible_surface_mask (index < 32).
	bool mesh_surface_is_virtual(RID p_mesh, uint32_t p_surface) const;
	bool mesh_is_stripped_to_coarse(RID p_mesh) const;
	AABB mesh_get_culling_aabb(RID p_mesh, const AABB &p_surface_aabb) const;
	// GodotNext: nextgeo_skinned_runtime (#160). True when the mesh's VGD stores 4- or 8-influence skinning data.
	bool mesh_is_skinned_virtual_geometry(RID p_mesh) const;
	// GodotNext: nextgeo_product_surface (#157). True when the mesh's VGD stores sparse voxel bricks.
	bool mesh_has_voxels(RID p_mesh) const;
	// 0 while the mesh still has VGD or never had it; the clear reason after
	// a mesh_clear_virtual_geometry.
	uint32_t mesh_clear_reason(RID p_mesh) const;
	bool is_nextgeo_draw_ready() const { return nextgeo_draw_ready; }
	void set_nextgeo_draw_ready(bool p_ready) { nextgeo_draw_ready = p_ready; }
	void nextgeo_reset_counters() {
		nextgeo_double_dispatch = 0;
		nextgeo_missing = 0;
	}
	void nextgeo_count_double_dispatch() { nextgeo_double_dispatch++; }
	void nextgeo_count_missing() { nextgeo_missing++; }
	uint32_t nextgeo_get_double_dispatch() const { return nextgeo_double_dispatch; }
	uint32_t nextgeo_get_missing() const { return nextgeo_missing; }
	void nextgeo_count_vgd_ignored_warning() { nextgeo_vgd_ignored_warnings++; }
	uint32_t nextgeo_get_vgd_ignored_warnings() const { return nextgeo_vgd_ignored_warnings; }
	void nextgeo_count_auxiliary_proxy_draw() { nextgeo_auxiliary_proxy_draws++; }
	void nextgeo_count_auxiliary_authored_virtual_draw() { nextgeo_auxiliary_authored_virtual_draws++; }
	void nextgeo_count_uv2_authored_draw() { nextgeo_uv2_authored_draws++; }
	void nextgeo_count_uv2_proxy_draw() { nextgeo_uv2_proxy_draws++; }
	uint64_t nextgeo_get_auxiliary_proxy_draws() const { return nextgeo_auxiliary_proxy_draws; }
	uint64_t nextgeo_get_auxiliary_authored_virtual_draws() const { return nextgeo_auxiliary_authored_virtual_draws; }
	uint64_t nextgeo_get_uv2_authored_draws() const { return nextgeo_uv2_authored_draws; }
	uint64_t nextgeo_get_uv2_proxy_draws() const { return nextgeo_uv2_proxy_draws; }
	// GodotNext: nextgeo_product_surface (#157). Per-frame and cumulative native Nanite RT BLAS rebuild counters.
	void nextgeo_record_native_rt_rebuilds(uint64_t p_frame_rebuilds) {
		nextgeo_native_rt_rebuilds_last = p_frame_rebuilds;
		nextgeo_native_rt_rebuilds_total += p_frame_rebuilds;
	}
	uint64_t nextgeo_get_native_rt_rebuilds() const { return nextgeo_native_rt_rebuilds_last; }
	uint64_t nextgeo_get_native_rt_rebuilds_total() const { return nextgeo_native_rt_rebuilds_total; }
	// GodotNext: nextgeo_raster_bins (#155). The programmable raster bins (render thread only).
	uint32_t raster_bin_acquire(const RasterBinKey &p_key) { return raster_bins.acquire(p_key); }
	void raster_bin_release(uint32_t p_bin) { raster_bins.release(p_bin); }
	const RasterBinRegistry &get_raster_bins() const { return raster_bins; }

	// Instance records.
	uint32_t instance_record_allocate(RID p_instance, RID p_mesh);
	void instance_record_free(uint32_t p_record);
	void instance_record_set_transform(uint32_t p_record, const Transform3D &p_transform, const AABB &p_world_aabb, bool p_visible, bool p_teleport = false, float p_lod_bias = 1.0f);
	void instance_record_set_lod_bias(uint32_t p_record, float p_lod_bias);
	void instance_record_set_state(uint32_t p_record, uint32_t p_flags);
	void instance_record_set_layer_mask(uint32_t p_record, uint32_t p_layer_mask);
	// GodotNext: nextgeo_displacement (#150, plan §21.4 N11). Per-instance max displacement magnitude in meters.
	void instance_record_set_displacement_bound(uint32_t p_record, float p_magnitude);
	// GodotNext: nextgeo_masked_two_sided (#153, plan §21.4.1). Per-instance programmable raster cutoff distance in meters (0 = always).
	void instance_record_set_programmable_raster_distance(uint32_t p_record, float p_distance);
	// GodotNext: nextgeo_vertex_offset (#164, plan §21.4 N5). Per-instance WPO bound (packed as conservative f16
	// in gi_flags[31:16]), disable distance (float bits in page_table_offset; 0 = never), and RT evaluation flag.
	static _FORCE_INLINE_ uint16_t pack_vertex_offset_bound_half(float p_bound) {
		if (!Math::is_finite(p_bound) || !(p_bound > 0.0f)) {
			return 0u;
		}
		const float clamped = MIN(p_bound, 65504.0f);
		uint16_t h = Math::make_half_float(clamped);
		if (Math::half_to_float(h) < clamped && h < 0x7BFFu) {
			h++;
		}
		return h;
	}
	static _FORCE_INLINE_ float unpack_vertex_offset_bound_half(uint32_t p_gi_flags) {
		return Math::half_to_float(uint16_t((p_gi_flags >> 16u) & 0xFFFFu));
	}
	static _FORCE_INLINE_ float get_record_vertex_offset_bound(const Record &p_record) {
		return unpack_vertex_offset_bound_half(p_record.gi_flags);
	}
	// Mirrors nextgeo_record_vertex_offset_growth() in nextgeo_records_inc.glsl.
	static _FORCE_INLINE_ Vector3 get_record_vertex_offset_growth(const Record &p_record) {
		const float bound = get_record_vertex_offset_bound(p_record);
		const Vector3 even(bound, bound, bound);
		if (bound <= 0.0f || (p_record.flags & RECORD_NON_UNIFORM_SCALE) == 0u) {
			return even;
		}
		const Vector3 x(p_record.transform[0][0], p_record.transform[1][0], p_record.transform[2][0]);
		const Vector3 y(p_record.transform[0][1], p_record.transform[1][1], p_record.transform[2][1]);
		const Vector3 z(p_record.transform[0][2], p_record.transform[1][2], p_record.transform[2][2]);
		const real_t volume = Math::abs(x.dot(y.cross(z)));
		if (volume < 1e-20) {
			return even;
		}
		const Vector3 reach = Vector3(y.cross(z).length(), z.cross(x).length(), x.cross(y).length()) / volume;
		return (reach * Math::abs(p_record.world_aabb_min[3])).max(Vector3(1, 1, 1)) * bound;
	}
	static _FORCE_INLINE_ float get_record_vertex_offset_disable_distance(const Record &p_record) {
		float dist = 0.0f;
		memcpy(&dist, &p_record.page_table_offset, sizeof(float));
		return (Math::is_finite(dist) && dist > 0.0f) ? dist : 0.0f;
	}
	void instance_record_set_vertex_offset_bound(uint32_t p_record, float p_bound);
	void instance_record_set_vertex_offset_disable_distance(uint32_t p_record, float p_distance);
	void instance_record_set_rt_evaluate_vertex_offset(uint32_t p_record, bool p_enable);
	static _FORCE_INLINE_ AABB inflate_aabb_for_displacement(const AABB &p_aabb, float p_magnitude) {
		return (Math::is_finite(p_magnitude) && p_magnitude > 0.0f) ? p_aabb.grow(p_magnitude) : p_aabb;
	}
	static _FORCE_INLINE_ float inflate_sphere_radius_for_displacement(float p_radius, float p_magnitude) {
		return (Math::is_finite(p_magnitude) && p_magnitude > 0.0f) ? (p_radius + p_magnitude) : p_radius;
	}
	void instance_record_set_gi_flags(uint32_t p_record, uint32_t p_gi_flags);
	void instance_record_set_surface_mask(uint32_t p_record, uint32_t p_surface_mask, uint32_t p_shadow_surface_mask = UINT32_MAX);
	void instance_record_set_surface_cull_masks(uint32_t p_record, uint32_t p_cull_disabled_mask, uint32_t p_cull_front_mask);
	RID instance_record_get_instance(uint32_t p_record) const;
	// tlas_instance_index, blas_handle, rt_arena_chunk, rt_arena_offset, src_page_table, card_set.
	void instance_record_set_rt(uint32_t p_record, const uint32_t p_rt_fields[6]);
	void instance_record_set_rt_flags(uint32_t p_record, uint32_t p_rt_flags);
	// GodotNext: vsm_caching (#212). Updates RECORD_VSM_DYNAMIC without touching other record flags.
	void instance_record_set_vsm_dynamic(uint32_t p_record, bool p_dynamic);
	// GodotNext: spline_meshes (#161, plan §21.4 contract N12). Compact per-record spline pose & history.
	void instance_record_set_spline_deform(uint32_t p_record, bool p_active, const SplineDeformPose &p_pose, bool p_teleport = false);
	uint32_t get_live_spline_count() const { return live_splines; }
	uint32_t get_spline_entry_count() const { return spline_entries.size(); }
	const SplineDeformEntry &get_spline_entry(uint32_t p_index) const;
	// GodotNext: nextgeo_skinned_runtime (#160). Bind a skeleton to a virtual instance record and maintain
	// the contiguous GPU skeleton palette arena (current + previous frame poses per active skeleton).
	void instance_record_set_skeleton(uint32_t p_record, RID p_skeleton);
	void skeleton_update_palette(RID p_skeleton, const float *p_bone_data, uint32_t p_bone_count);
	void skeleton_data_changed(RID p_skeleton);
	void skeleton_free_notify(RID p_skeleton);
	SkinInstanceInfo get_skin_instance_info(uint32_t p_record) const;
	RID instance_record_get_skeleton(uint32_t p_record) const;
	const float *get_skeleton_palette_data(RID p_skeleton, bool p_previous, uint32_t &r_bone_count) const;
	uint32_t get_palette_arena_bone_capacity() const { return palette_capacity_bones; }
	uint32_t get_palette_arena_used_bones() const { return palette_used_bones; }
	uint32_t get_palette_arena_free_block_count() const { return palette_free.size(); }
	bool has_active_skinned_instances() const { return skin_instances_active; }

	// GodotNext: nextgeo_foliage_wind (#152, plan §21.4 contract N10).
	static bool is_foliage_wind_enabled();
	bool mesh_has_wind(RID p_mesh) const;
	bool mesh_index_has_wind(uint32_t p_mesh_index) const;
	float mesh_get_wind_max_sway(RID p_mesh) const;
	float mesh_index_get_wind_max_sway(uint32_t p_mesh_index) const;
	const WindMeshGPU *get_wind_mesh(uint32_t p_mesh_index) const;
	void set_wind_params(const Vector3 &p_direction, float p_strength, float p_gust_frequency, float p_time, float p_prev_time, bool p_enabled);
	const WindParamsGPU &get_wind_params() const { return wind_params; }

	// GodotNext: nextgeo_dynamic_wind (#296, plan §21.4).
	static bool is_dynamic_wind_enabled();
	static DynamicWindMode get_dynamic_wind_mode();
	bool is_dynamic_wind_floor_supported() const;
	void set_dynamic_wind_floor_state(bool p_supported, uint32_t p_reason);
	void clear_dynamic_wind_floor_override();
	bool is_dynamic_wind_active() const;
	bool is_dynamic_wind_force_based_active() const;
	bool is_dynamic_wind_parametric_active() const;
	bool is_any_wind_active() const;
	void update_dynamic_wind(
			const Vector3 &p_direction,
			float p_strength,
			float p_gust_frequency,
			float p_time,
			float p_dt,
			const WindForceGPU *p_forces,
			uint32_t p_force_count,
			bool p_force_based_active);
	void release_all_dynamic_wind_slots();
	uint32_t get_record_dynamic_wind_slot(uint32_t p_record) const;
	bool is_record_dynamic_wind_promoted(uint32_t p_record) const;
	const float *get_record_dynamic_wind_palette_data(uint32_t p_record, bool p_previous, uint32_t &r_bone_count) const;
	const LocalVector<DynamicWindSlotDescGPU> &get_dynamic_wind_slot_descs() const { return dynamic_wind_slot_descs_gpu; }
	const LocalVector<WindForceGPU> &get_dynamic_wind_forces() const { return dynamic_wind_forces_gpu; }
	uint32_t get_dynamic_wind_slot_table_size() const { return dynamic_wind_slot_descs_gpu.size(); }
	DynamicWindStats get_dynamic_wind_stats() const;

	// GodotNext: nextgeo_foliage_instancing (#151, plan §21.4 N10, GN-7, GN-12).
	// Bucket slots (O(scene nodes)), per-instance attributes, MultiMesh contiguous GPU ranges, and Assemblies.
	static bool are_assemblies_enabled();
	static _FORCE_INLINE_ bool basis_has_non_uniform_scale(const Basis &p_b) {
		const float sx = p_b.get_column(0).length_squared();
		const float sy = p_b.get_column(1).length_squared();
		const float sz = p_b.get_column(2).length_squared();
		const float max_s = MAX(sx, MAX(sy, sz));
		if (max_s <= 1e-12f) {
			return false;
		}
		const float eps = max_s * 1e-4f;
		return Math::abs(sx - sy) > eps || Math::abs(sy - sz) > eps || Math::abs(sx - sz) > eps;
	}
	bool mesh_has_assembly(RID p_mesh) const;
	uint32_t mesh_get_assembly_leaf_count(RID p_mesh) const;
	const LocalVector<RID> *mesh_get_assembly_unique_part_meshes(RID p_mesh) const;
	void mesh_get_assembly_expanded_parts_cpu(RID p_mesh, const Transform3D &p_root_transform, LocalVector<AssemblyLeafCPU> &r_out) const;
	AABB mesh_get_assembly_local_aabb(RID p_mesh) const;

	uint32_t instance_record_get_bucket_slot(uint32_t p_record) const;
	uint32_t instance_record_get_bucket_slot_count(uint32_t p_record) const;
	void instance_record_resize_bucket_slots(uint32_t p_record, uint32_t p_count);
	void bucket_slot_set_surface_masks(uint32_t p_bucket_slot, uint32_t p_surface_mask, uint32_t p_shadow_surface_mask, uint32_t p_cull_disabled_mask, uint32_t p_cull_front_mask);
	uint32_t get_bucket_record_count() const { return bucket_slots_used; }

	void instance_record_set_visibility_range(uint32_t p_record, float p_begin, float p_end);
	void instance_record_set_attributes(uint32_t p_record, const Color &p_color, const Color &p_custom_data, uint32_t p_parent_record, uint32_t p_element_index, bool p_has_color = false, bool p_has_custom = false);
	const InstanceAttributes &get_instance_attributes(uint32_t p_record) const;

	uint32_t multimesh_range_attach(uint32_t p_parent_record, RID p_multimesh, RID p_mesh, uint32_t p_count);
	void multimesh_range_detach(uint32_t p_parent_record);
	void multimesh_mark_parent_dirty(uint32_t p_parent_record);
	LocalVector<MultiMeshExpandEntry> &get_multimesh_expand_entries() { return multimesh_expands; }
	const LocalVector<MultiMeshExpandEntry> &get_multimesh_expand_entries() const { return multimesh_expands; }

	uint32_t get_assembly_expanded_base() const { return used_slots; }
	uint32_t get_assembly_expanded_capacity() const { return active_assembly_leaf_capacity; }
	uint32_t get_active_record_count() const { return used_slots + active_assembly_leaf_capacity; }
	bool has_active_assemblies() const { return active_assembly_leaf_capacity > 0u; }

	// CPU reference helpers for doctests and CPU_cut_hash parity (#151).
	static void build_multimesh_element_record_cpu(const Record &p_parent, const InstanceAttributes &p_parent_attr, uint32_t p_parent_record_idx, uint32_t p_element_idx, const float *p_elem_cur, const float *p_elem_prev, uint32_t p_color_offset, uint32_t p_custom_offset, bool p_has_color, bool p_has_custom, bool p_visible, const AABB &p_mesh_local_aabb, Record &r_out_record, InstanceAttributes &r_out_attr);
	static bool cull_instance_cpu(const Record &p_record, const InstanceAttributes &p_attr, const Record *p_parent_or_null, const float p_frustum[6][4], const Vector3 &p_camera_pos, uint32_t p_cull_mask, bool p_is_shadow_view, float p_wind_max_sway = 0.0f);
	void get_effective_records_cpu(LocalVector<Record> &r_records, LocalVector<InstanceAttributes> &r_attrs) const;

	// Per frame: advance the free list and the temporal history, process page
	// streaming uploads under the per-frame KiB cap, then upload dirty records.
	void begin_frame();
	void process_streaming();
	void flush();

	// GodotNext: vsm_max_storage_buffer_range (#306). Layout chosen for the NextGeo page arena
	// storage buffer against the device's maxStorageBufferRange limit.
	struct PageArenaLayout {
		uint32_t arena_bytes = 0;
		uint32_t slot_count = 0;
		uint64_t requested_bytes = 0;
		uint64_t effective_limit_bytes = 0;
		bool clamped_to_device_limit = false;
		bool valid = false;
	};

	static PageArenaLayout compute_page_arena_layout(uint64_t p_desired_bytes, uint32_t p_slot_page_size, uint32_t p_required_pinned_slots, uint64_t p_max_storage_buffer_range);

	// --- Residency & Streaming (#78) ---
	void set_page_arena_bytes_override(uint64_t p_bytes);
	void set_max_storage_buffer_range_override(uint64_t p_bytes);
	uint64_t get_effective_max_storage_buffer_range() const;
	PageArenaLayout get_page_arena_layout() const;
	void set_page_upload_bytes_per_frame_override(uint64_t p_bytes);
	void set_io_delay_seed(uint64_t p_seed);
	uint64_t get_io_delay_seed() const { return io_delay_seed; }
	static uint64_t compute_debug_io_delay_usec(uint64_t p_seed, uint64_t p_request_index, Vector2 p_delay_ms);
	static Vector2 parse_debug_io_delay_setting(const Variant &p_value);

	// Set explicit page-parent edges and/or in-memory non-root page payloads (for unit tests).
	void mesh_set_page_parents(RID p_mesh, const LocalVector<LocalVector<uint32_t>> &p_page_parents);
	void mesh_set_in_memory_pages(RID p_mesh, const Vector<Vector<uint8_t>> &p_pages);

	// Submit page requests (only p_is_main_view == true schedules loads; non-main views are rejected and counted).
	void submit_page_requests(const PageRequest *p_requests, uint32_t p_count, bool p_is_main_view);
	// Main-view GPU report: per page slot, the largest projected error of a group reached in it (0 = not reached).
	// p_report_frame is get_frame() when the GPU was given the page table; slots filled in that frame or later may hold another page than the GPU saw and are left out.
	void touch_used_page_slots(const float *p_px_errors, uint32_t p_slot_count, uint32_t p_report_frame = UINT32_MAX);
	// Wait for all currently in-flight worker IO tasks (p_cancel=true aborts sleeps/reads on shutdown).
	void wait_for_streaming_tasks(bool p_cancel = false);

	bool mesh_is_page_resident(RID p_mesh, uint32_t p_page_id) const;
	uint32_t mesh_get_page_slot(RID p_mesh, uint32_t p_page_id) const;
	bool mesh_is_group_refine_ok(uint32_t p_mesh_index, uint32_t p_group_index) const;
	bool mesh_is_group_refine_ok_rid(RID p_mesh, uint32_t p_group_index) const;

	// CPU mirror of refine_ok[g]: root groups are always ok; non-root group g is ok iff every
	// page holding a cluster whose parent_lod is group g is resident.
	static void compute_refine_ok_bits(uint32_t p_group_count, const LocalVector<LocalVector<uint32_t>> &p_group_pages, uint32_t p_root_page_count, const uint8_t *p_page_resident, uint32_t p_page_count, LocalVector<uint32_t> &r_refine_ok_bits);

	// Residency events (#78 step 7, #82): record slots whose virtual mesh changed residency this frame.
	const LocalVector<uint32_t> &get_residency_changed_records() const { return residency_changed_records; }
	// GodotNext: vsm_caching (#212). What the change does to a cached shadow: the mesh-space error of the coarsest
	// cluster group that became drawable or stopped being so, one per changed record. 0 = none (a group still waits
	// for another page): what is cached stays valid. REFINED_ERROR_UNBOUNDED = no bound is known.
	static constexpr float REFINED_ERROR_UNBOUNDED = 3.4e38f;
	const LocalVector<float> &get_residency_changed_errors() const { return residency_changed_errors; }
	// The largest parent error among the groups drawable in only one of p_before and p_after (refine_ok bit sets).
	static float changed_group_error(const Vector<uint8_t> &p_dag_header, const LocalVector<uint32_t> &p_before, const LocalVector<uint32_t> &p_after);
	uint64_t get_residency_event_epoch() const { return residency_event_epoch; }

	// Residency & streaming counters / diagnostics.
	uint64_t get_child_resident_without_parent_count() const { return child_resident_without_parent; }
	uint64_t get_evictions_with_resident_child_count() const { return evictions_with_resident_child; }
	uint64_t get_non_main_view_request_count() const { return non_main_view_requests; }
	uint64_t get_total_page_uploads() const { return total_page_uploads; }
	bool has_pending_page_work() const { return !pending_requests.is_empty() || !active_batches.is_empty() || !staged_pages.is_empty(); }
	uint64_t get_total_page_evictions() const { return total_page_evictions; }
	uint64_t get_total_page_replacements() const { return total_page_replacements; } // The evictions of pages still drawn.
	// GodotNext: a resident page's replacement priority halves every this many frames between raises.
	static constexpr uint32_t PAGE_PRIORITY_HALF_LIFE_FRAMES = 240;
	// A page is unused only when it was last touched more than this many frames before the newest GPU report. This is longer
	// than the jitter cycle of TAA (16) and of 2x upscaling (32): a group at the edge of the view or of an occluder shows in
	// only some of those frames, and a shorter wait evicts and reloads its page once per cycle for good.
	static constexpr uint32_t PAGE_UNUSED_GRACE_FRAMES = 40;
	// What an unused page is worth in a replacement also halves for every this many reported frames since its last use.
	static constexpr uint32_t PAGE_UNSEEN_HALF_LIFE_FRAMES = 20;
	// A page the view has not asked for in this many reported frames is out of the view: no jitter cycle hides one for longer
	// (TSR's has 128 phases at its smallest scale), with some frames for the reports' delay. A waiting page is then dropped,
	// and a resident one is free, or a view after a turn would stay coarse for as long as the old one's errors were large.
	static constexpr uint32_t PAGE_OUT_OF_VIEW_FRAMES = 136;
	// After this many frames without a GPU report, the view was not drawn: such a pause ages no page.
	static constexpr uint32_t PAGE_REPORT_PAUSE_FRAMES = 8;
	// Pages that wait for a slot, read or being read: 128 MiB of 64 KiB pages, or two frames' uploads if that is more. Pages
	// that could take a slot at once are read on top of it, at most 8 batches of 256.
	static constexpr uint32_t MAX_STAGED_PAGES = 2048;
	void set_max_staged_pages_override(uint32_t p_pages) { max_staged_pages_override = p_pages; } // For tests; 0 = none.
	uint64_t get_total_page_upload_bytes() const { return total_page_upload_bytes; }
	uint32_t get_last_frame_upload_bytes() const { return last_frame_upload_bytes; }
	uint32_t get_resident_page_count() const { return occupied_slot_count; }
	uint32_t get_staged_page_count() const { return staged_pages.size(); }
	uint32_t get_pinned_page_count() const { return pinned_slot_count; }
	uint32_t get_page_slot_count() const { return uint32_t(page_slots.size()); }
	uint32_t get_page_slot_size_bytes() const { return slot_page_size; }
	uint64_t get_page_arena_allocation_bytes() const { return uint64_t(page_capacity); }
	uint64_t get_dag_allocation_bytes() const { return uint64_t(dag_capacity); }
	double get_last_page_upload_ms() const { return last_page_upload_ms; }
	Vector<uint64_t> get_recorded_io_delays_usec() const;
	void clear_recorded_io_delays();

	// Introspection (doctests and the debug overlay).
	const Record &get_record(uint32_t p_record) const;
	const MeshRecord &get_mesh_record(RID p_mesh) const;
	uint32_t get_record_capacity() const { return record_capacity; }
	uint32_t get_live_record_count() const { return live_records; }
	uint32_t get_frame() const { return frame; }
	const HashMap<RID, MeshInfo> &get_meshes() const { return meshes; }
	const MeshInfo *get_mesh_info(uint32_t p_mesh_index) const;
	virtual RID get_record_buffer() const { return RID(); }
	virtual RID get_instance_attributes_buffer() const { return RID(); }
	virtual RID get_bucket_surface_masks_buffer() const { return RID(); }
	virtual RID get_assembly_headers_buffer() const { return RID(); }
	virtual RID get_assembly_children_buffer() const { return RID(); }
	virtual RID get_assembly_parts_buffer() const { return RID(); }
	virtual RID get_mesh_record_buffer() const { return RID(); }
	virtual RID get_dag_buffer() const { return RID(); }
	virtual RID get_page_buffer() const { return RID(); }
	virtual RID get_cluster_buffer() const { return RID(); }
	virtual RID get_residency_buffer() const { return RID(); }
	virtual RID get_spline_buffer() const { return RID(); }
	// GodotNext: nextgeo_skinned_runtime (#160). Lazy GPU buffers (null until skinned virtual geometry is active).
	virtual RID get_skin_palette_buffer() const { return RID(); }
	virtual RID get_skin_instance_buffer() const { return RID(); }
	virtual RID get_cluster_skin_buffer() const { return RID(); }
	// GodotNext: nextgeo_foliage_wind (#152). Per-scenario wind params and per-mesh wind bone rest buffer.
	virtual RID get_wind_params_buffer() const { return RID(); }
	virtual RID get_wind_meshes_buffer() const { return RID(); }
	uint32_t get_record_count() const { return used_slots; }
	uint32_t get_mesh_record_count() const { return mesh_records.size(); }
	uint32_t get_max_bvh_levels() const;

protected:
	virtual void _upload_records(uint32_t p_first, uint32_t p_count) = 0;
	virtual bool _ensure_record_gpu_capacity(uint32_t p_capacity) { return false; }
	virtual void _clear_record_range(uint32_t p_first, uint32_t p_count) {}
	virtual void _upload_bucket_surface_masks(const BucketSurfaceMaskGPU *p_data, uint32_t p_count) {}
	virtual void _upload_assembly_buffers(const AssemblyHeaderGPU *p_headers, uint32_t p_header_count, const AssemblyChildGPU *p_children, uint32_t p_child_count, const AssemblyPartGPU *p_parts, uint32_t p_part_count) {}
	virtual void _reset_auxiliary_buffers() {}
	virtual void _upload_mesh_records(uint32_t p_first, uint32_t p_count) = 0;
	// GodotNext: nextgeo_gpu_cull (#76). The DAG buffer lives in the renderer.
	virtual uint64_t _get_max_storage_buffer_range() const { return 0; }
	virtual bool _resize_dag(uint32_t p_bytes) { return false; }
	virtual void _upload_dag(uint32_t p_offset, const uint8_t *p_data, uint32_t p_size) {}
	virtual void _reset_dag() {}
	// GodotNext: nextgeo_visibility_raster (#83) / nextgeo_residency (#78).
	virtual bool _resize_pages(uint32_t p_bytes) { return true; }
	virtual void _upload_pages(uint32_t p_offset, const uint8_t *p_data, uint32_t p_size) {}
	virtual void _reset_pages() {}
	virtual bool _resize_clusters(uint32_t p_bytes) { return true; }
	virtual void _upload_clusters(uint32_t p_offset, const uint8_t *p_data, uint32_t p_size) {}
	virtual void _reset_clusters() {}
	// GodotNext: nextgeo_residency (#78). GPU residency table (refine_ok + page_to_slot).
	virtual bool _resize_residency(uint32_t p_bytes) { return true; }
	virtual void _upload_residency(uint32_t p_offset, const uint8_t *p_data, uint32_t p_size) {}
	virtual void _reset_residency() {}
	// GodotNext: spline_meshes (#161). Compact spline deformation buffer.
	virtual void _upload_splines(uint32_t p_first, uint32_t p_count) {}
	virtual void _reset_splines() {}
	// GodotNext: nextgeo_skinned_runtime (#160). GPU skeleton palette arena, per-record skin side table,
	// and per-cluster skinning-block byte offsets into page_buffer.
	virtual bool _resize_skin_palette(uint32_t p_bytes) { return true; }
	virtual void _upload_skin_palette(uint32_t p_offset, const uint8_t *p_data, uint32_t p_size) {}
	virtual void _reset_skin_palette() {}
	virtual bool _resize_skin_instances(uint32_t p_bytes) { return true; }
	virtual void _upload_skin_instances(uint32_t p_offset, const uint8_t *p_data, uint32_t p_size) {}
	virtual void _reset_skin_instances() {}
	virtual bool _resize_cluster_skin(uint32_t p_bytes) { return true; }
	virtual void _upload_cluster_skin(uint32_t p_offset, const uint8_t *p_data, uint32_t p_size) {}
	virtual void _reset_cluster_skin() {}
	// GodotNext: nextgeo_foliage_wind (#152). Per-scenario wind params & per-mesh wind bone table.
	virtual void _upload_wind_params(const WindParamsGPU &p_params) {}
	virtual void _upload_wind_meshes(uint32_t p_first, uint32_t p_count) {}
	virtual void _reset_wind() {}
	// GodotNext: nextgeo_dynamic_wind (#296). Queries whether the underlying graphics device meets the
	// NextGeo device tier (64-bit atomics + indirect-count) before the first NextGeoCut evaluation.
	virtual bool _query_device_dynamic_wind_tier() const { return false; }
	// Renderer-specific bookkeeping after a record slot is reused.
	virtual void _record_reused(uint32_t p_record) {}
	// Renderer-specific refusal (for example an out-of-memory RD buffer).
	virtual bool _can_allocate_record() const { return true; }

	// One CPU-side slot. A freed slot is reusable on the next frame.
	struct SlotState {
		RID instance;
		RID skeleton;
		bool allocated = false;
		bool dirty = false;
		bool dirty_last = false;
		bool initialized = false;
		bool rewritten = false;
		bool skin_dirty = false;
		bool gpu_managed = false;
		uint32_t free_frame = UINT32_MAX;
		uint32_t bucket_slot = UINT32_MAX;
		uint32_t bucket_slot_count = 0u;
		// GodotNext: nextgeo_dynamic_wind (#296). Active Dynamic Wind simulation slot (UINT32_MAX = none).
		uint32_t dynamic_wind_slot = UINT32_MAX;
	};

	// GodotNext: nextgeo_dynamic_wind (#296). One active shared or promoted dynamic wind simulation slot.
	struct DynamicWindSimSlot {
		bool active = false;
		bool is_promoted = false;
		bool needs_reset = false;
		uint32_t mesh_index = UINT32_MAX;
		uint32_t bone_count = 0u;
		uint32_t palette_bone_offset = UINT32_MAX;
		uint32_t owner_record = UINT32_MAX;
		uint32_t shared_variant = 0u;
		int32_t warm_start_slot = -1;
		uint32_t settle_frames = 0u;
		uint32_t ref_count = 0u;
		float phase_offset = 0.0f;
		float transform[3][4] = { { 1.0f, 0.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 1.0f, 0.0f } };
		DynamicWindBoneStateGPU cpu_state[WIND_MAX_BONES];
		float cpu_cur_palette[WIND_MAX_BONES * 12u] = {};
		float cpu_prev_palette[WIND_MAX_BONES * 12u] = {};
	};

	// GodotNext: nextgeo_skinned_runtime (#160). One active skeleton's current+previous bone palette
	// slice inside the contiguous GPU palette arena (3 x vec4 = 48 B per bone).
	struct SkeletonPaletteSlot {
		uint32_t bone_offset = UINT32_MAX; // Start bone index; occupies bone_count * 2 bones.
		uint32_t bone_count = 0;
		uint32_t ref_count = 0;
		float max_bone_scale = 1.0f;
		bool initialized = false;
		bool has_nonzero_pose = false;
		bool dirty_this_frame = false;
		bool dirty_last_frame = false;
		LocalVector<float> cur_data; // bone_count * 12 floats.
		LocalVector<float> prev_data; // bone_count * 12 floats.
	};

	struct PageSlot {
		RID mesh;
		uint32_t page_id = UINT32_MAX;
		uint64_t last_used_frame = 0;
		uint64_t installed_frame = 0;
		// Projected pixel error the page fixes: the error of the coarser cluster drawn in its place if it is
		// evicted. Set from the request that loaded it and raised by the requests and the GPU reports that touch it;
		// between raises it halves every PAGE_PRIORITY_HALF_LIFE_FRAMES the GPU reported (_page_slot_priority()), so a page whose
		// error peaked as the camera passed cannot hold its slot for the rest of the shot.
		float priority = 0.0f;
		uint64_t priority_frame = 0;
		uint32_t lru_prev = UINT32_MAX;
		uint32_t lru_next = UINT32_MAX;
		bool occupied = false;
		bool pinned = false;
		bool in_lru = false;
	};

	struct QueuedPageKey {
		RID mesh;
		uint32_t page_id = 0;
		bool operator==(const QueuedPageKey &p_other) const {
			return mesh == p_other.mesh && page_id == p_other.page_id;
		}
	};

	struct QueuedPageKeyHasher {
		static _FORCE_INLINE_ uint32_t hash(const QueuedPageKey &p_key) {
			uint32_t h = hash_murmur3_one_64(p_key.mesh.get_id());
			return hash_fmix32(hash_murmur3_one_32(p_key.page_id, h));
		}
	};

	struct PrioritizedPageRequest {
		RID mesh;
		uint32_t mesh_index = UINT32_MAX;
		uint64_t generation = 0;
		uint32_t page_id = 0;
		uint32_t topo_depth = 0;
		bool visible = true;
		float distance = 0.0f;
		float px_error = 0.0f;
		uint64_t request_frame = 0; // Of the newest request, which the three fields above come from.
	};

	struct StagedPage {
		RID mesh;
		uint64_t generation = 0;
		uint32_t page_id = 0;
		uint32_t topo_depth = 0;
		bool visible = true;
		float distance = 0.0f;
		float px_error = 0.0f;
		uint64_t request_frame = 0; // As in PrioritizedPageRequest, but at least the frame the page was read in.
		Vector<uint8_t> raw;
	};

	struct IOBatchItem {
		RID mesh;
		uint64_t generation = 0;
		String ngm_path;
		uint32_t page_id = 0;
		uint32_t topo_depth = 0;
		bool visible = true;
		float distance = 0.0f;
		float px_error = 0.0f;
		uint64_t request_index = 0;
		uint64_t delay_seed = 0;
		Vector2 delay_ms;
		Vector<uint8_t> in_memory_raw;
		bool has_in_memory = false;
	};

	struct IODagScanItem {
		RID mesh;
		uint64_t generation = 0;
		String ngm_path;
		uint32_t total_page_count = 0;
		uint32_t group_count = 0;
		bool visible = false;
		float min_distance = FLT_MAX;
		float max_px_error = 0.0f;
		LocalVector<uint32_t> group_page_ids;
		LocalVector<LocalVector<uint32_t>> page_parents;
		bool ok = false;
	};

	struct IOWorkerBatch {
		RendererVirtualMeshStorage *owner = nullptr;
		LocalVector<IODagScanItem> dag_scans;
		LocalVector<IOBatchItem> items;
		LocalVector<StagedPage> results;
		LocalVector<uint64_t> delays_usec;
		WorkerThreadPool::TaskID task_id = WorkerThreadPool::INVALID_TASK_ID;
		SafeFlag done;
	};

	void _ensure_capacity(uint32_t p_records);
	void _mark_dirty(uint32_t p_record);
	uint32_t _alloc_dag(uint32_t p_size);
	void _free_dag(uint32_t p_offset, uint32_t p_size);
	uint32_t _alloc_clusters(uint32_t p_size);
	void _free_clusters(uint32_t p_offset, uint32_t p_size);
	uint32_t _alloc_palette_bones(uint32_t p_bones);
	void _free_palette_bones(uint32_t p_offset, uint32_t p_bones);
	bool _ensure_cluster_skin_buffer();
	void _sync_record_skin_info(uint32_t p_record);
	void _sync_skeleton_records(RID p_skeleton);
	MeshRecord _parse_dag(const Vector<uint8_t> &p_dag, uint32_t p_base);
	void _write_transform(Record &r_record, const Transform3D &p_transform, const AABB &p_world_aabb, float p_lod_bias);

	// Residency internal helpers (#78).
	uint64_t _desired_page_arena_bytes() const;
	uint64_t _desired_page_upload_budget_bytes() const;
	uint32_t _staged_page_cap() const;
	bool _publish_root_clusters(MeshInfo &r_info, uint32_t p_pinned_pages);
	bool _ensure_page_arena();
	void _lru_unlink(uint32_t p_slot);
	void _lru_push_back(uint32_t p_slot);
	void _touch_page_slot(uint32_t p_slot);
	void _touch_page_and_ancestors(const RID &p_mesh, uint32_t p_page_id, float p_px_error);
	uint32_t _allocate_page_slot(bool p_pinned);
	// GodotNext: a full arena replaces the leaf page worth least, seen or not, with a visible page whose projected
	// error is more than 1 / PAGE_REPLACEMENT_PRIORITY_RATIO times larger.
	struct PageReplacementCandidate {
		float value = 0.0f;
		uint32_t slot = UINT32_MAX;
		uint64_t last_used_frame = 0;
		RID mesh;
		uint32_t page_id = UINT32_MAX;
	};
	// Heap order: the top is the page worth least, and of equal ones the page unused for longest.
	struct PageReplacementCandidateComparator {
		_FORCE_INLINE_ bool operator()(const PageReplacementCandidate &p_a, const PageReplacementCandidate &p_b) const {
			if (p_a.value != p_b.value) {
				return p_a.value > p_b.value;
			}
			return p_a.last_used_frame != p_b.last_used_frame ? p_a.last_used_frame > p_b.last_used_frame : p_a.slot > p_b.slot;
		}
	};
	struct PageReplacementQueue {
		LocalVector<PageReplacementCandidate> candidates; // A heap: a frame takes a few of up to 65,520 pages.
		bool built = false;
	};
	static constexpr float PAGE_REPLACEMENT_PRIORITY_RATIO = 0.5f;
	float _page_slot_priority(const PageSlot &p_slot) const;
	bool _page_slot_unused(const PageSlot &p_slot) const;
	float _page_slot_replace_value(const PageSlot &p_slot) const;
	void _skip_unreported_frames(uint64_t p_frames);
	void _raise_page_slot_priority(uint32_t p_slot, float p_px_error);
	uint32_t _replace_page_slot_by_priority(const MeshInfo &p_info, uint32_t p_page_id, float p_px_error, PageReplacementQueue &r_queue);
	void _free_mesh_page_slots(MeshInfo &r_info);
	bool _evict_slot(uint32_t p_slot, bool p_record_event);
	void _evict_all_non_pinned_leaf_first();
	bool _install_page_in_slot(MeshInfo &r_info, uint32_t p_page_id, uint32_t p_slot, const Vector<uint8_t> &p_raw, bool p_pinned, bool p_record_event);
	bool _all_parent_pages_resident(const MeshInfo &p_info, uint32_t p_page_id) const;
	void _rebuild_page_children_and_depths(MeshInfo &r_info);
	void _recompute_mesh_refine_ok(MeshInfo &r_info);
	void _note_residency_change(MeshInfo &r_info); // After a page of a live mesh came or went.
	bool _publish_residency_changes();
	void _rebuild_residency_gpu_table();
	void _sync_residency_gpu_mesh(const MeshInfo &p_info);
	void _submit_page_request(const PageRequest &p_request, uint64_t p_request_frame);
	void _drop_expired_page_requests();
	void _process_streaming_frame();
	void _poll_worker_batches();
	void _dispatch_worker_batches();
	static void _io_worker_entry(void *p_userdata);

	LocalVector<Record> records;
	LocalVector<SkinInstanceInfo> skin_instances;
	LocalVector<InstanceAttributes> instance_attributes;
	LocalVector<MeshRecord> mesh_records;
	// GodotNext: nextgeo_foliage_wind (#152). Per-mesh procedural wind rest skeletons (indexed by virtual_mesh).
	LocalVector<WindMeshGPU> wind_meshes;
	LocalVector<uint8_t> wind_mesh_dirty;
	bool wind_meshes_dirty = false;
	WindParamsGPU wind_params;
	bool wind_params_dirty = true;
	// GodotNext: nextgeo_dynamic_wind (#296). Shared simulation pool & local-force promoted slots.
	bool dynamic_wind_floor_override = false;
	bool dynamic_wind_floor_supported = false;
	uint32_t dynamic_wind_floor_reason = 1u; // REASON_DISABLED
	LocalVector<DynamicWindSimSlot> dynamic_wind_slots;
	LocalVector<uint32_t> dynamic_wind_free_slots;
	HashMap<uint64_t, uint32_t> dynamic_wind_shared_map;
	LocalVector<DynamicWindSlotDescGPU> dynamic_wind_slot_descs_gpu;
	LocalVector<WindForceGPU> dynamic_wind_forces_gpu;
	uint32_t dynamic_wind_shared_count = 0u;
	uint32_t dynamic_wind_promoted_count = 0u;
	uint32_t dynamic_wind_palette_bones = 0u;
	uint32_t _dynamic_wind_alloc_slot(uint32_t p_mesh_index, bool p_promoted, uint32_t p_shared_variant, uint32_t p_owner_record, int32_t p_warm_start_slot);
	void _dynamic_wind_free_slot(uint32_t p_slot_id);
	uint32_t _dynamic_wind_get_or_create_shared_slot(uint32_t p_mesh_index, uint32_t p_variant);
	void _dynamic_wind_detach_record(uint32_t p_record, bool p_mark_record_dirty = true);
	void _dynamic_wind_assign_record(uint32_t p_record, uint32_t p_slot_id, bool p_set_record_flag, bool p_defer_free = false);
	void _dynamic_wind_release_mesh_slots(uint32_t p_mesh_index);
	void _dynamic_wind_compact_empty_palette_if_unused();
	LocalVector<SlotState> slot_states;
	LocalVector<uint32_t> free_now;
	LocalVector<uint32_t> free_next;
	// GodotNext: spline_meshes (#161). Compact spline entry pool with per-frame temporal history.
	LocalVector<SplineDeformEntry> spline_entries;
	LocalVector<uint8_t> spline_allocated;
	LocalVector<uint8_t> spline_dirty;
	LocalVector<uint8_t> spline_dirty_last;
	LocalVector<uint8_t> spline_rewritten;
	LocalVector<uint32_t> spline_free_now;
	LocalVector<uint32_t> spline_free_next;
	uint32_t live_splines = 0;
	HashMap<RID, SkeletonPaletteSlot> skeleton_palettes;
	LocalVector<UploadRun> range_free_now;
	LocalVector<UploadRun> range_free_next;
	LocalVector<UploadRun> pending_zero_ranges;
	LocalVector<UploadRun> bucket_free;
	uint32_t bucket_slots_used = 0u;
	LocalVector<BucketSurfaceMaskGPU> bucket_surface_masks;
	bool bucket_surface_masks_dirty = false;
	LocalVector<MultiMeshExpandEntry> multimesh_expands;
	HashMap<uint32_t, uint32_t> multimesh_parent_to_expand;
	LocalVector<AssemblyHeaderGPU> assembly_headers_gpu;
	LocalVector<AssemblyChildGPU> assembly_children_gpu;
	LocalVector<AssemblyPartGPU> assembly_parts_gpu;
	bool assemblies_gpu_dirty = false;
	uint32_t active_assembly_leaf_capacity = 0u;

	uint32_t _bucket_slot_allocate(uint32_t p_count);
	void _bucket_slot_free(uint32_t p_base, uint32_t p_count);
	void _acquire_assembly_part_refs(MeshInfo &r_info);
	void _release_assembly_part_refs(MeshInfo &r_info);
	void _rebuild_assemblies_gpu();

	HashMap<RID, MeshInfo> meshes;
	HashMap<RID, uint32_t> mesh_indices;
	LocalVector<RID> mesh_order; // mesh index -> RID
	HashMap<RID, uint32_t> mesh_clear_reasons;
	HashMap<RID, Vector<Vector<uint8_t>>> in_memory_mesh_pages;
	bool nextgeo_draw_ready = false;
	uint32_t nextgeo_double_dispatch = 0;
	uint32_t nextgeo_missing = 0;
	RasterBinRegistry raster_bins;
	uint32_t nextgeo_vgd_ignored_warnings = 0;
	uint64_t nextgeo_auxiliary_proxy_draws = 0;
	uint64_t nextgeo_auxiliary_authored_virtual_draws = 0;
	uint64_t nextgeo_uv2_authored_draws = 0;
	uint64_t nextgeo_uv2_proxy_draws = 0;
	uint64_t nextgeo_native_rt_rebuilds_last = 0;
	uint64_t nextgeo_native_rt_rebuilds_total = 0;
	LocalVector<RID> mesh_rids;
	LocalVector<uint8_t> mesh_record_dirty;

	uint32_t record_capacity = 0;
	uint32_t used_slots = 0;
	uint32_t dag_used = 0;
	uint32_t dag_capacity = 0;
	uint32_t page_capacity = 0;
	uint32_t cluster_used = 0;
	uint32_t cluster_capacity = 0;
	struct DAGFree {
		uint32_t offset = 0;
		uint32_t size = 0;
	};
	LocalVector<DAGFree> dag_free;
	LocalVector<DAGFree> cluster_free;
	LocalVector<DAGFree> palette_free;
	uint32_t palette_used_bones = 0;
	uint32_t palette_capacity_bones = 0;
	uint32_t skin_instance_capacity = 0;
	bool skin_instances_active = false;
	uint32_t cluster_skin_capacity = 0;
	bool cluster_skin_active = false;
	uint32_t live_records = 0;
	uint32_t frame = 0;
	uint32_t streamed_frame = UINT32_MAX;
	bool mesh_records_dirty = false;
	// Teleport threshold, in meters. A move larger than this sets prev = cur.
	float teleport_distance = 100.0f;

	// Residency & streaming state (#78).
	uint32_t slot_page_size = 64u * 1024u;
	uint64_t page_arena_override_bytes = 0;
	uint64_t max_storage_buffer_range_override = 0;
	PageArenaLayout last_page_arena_layout;
	uint64_t page_upload_override_bytes = 0;
	LocalVector<PageSlot> page_slots;
	LocalVector<uint32_t> free_page_slots;
	struct UsedPageSlot {
		uint32_t slot = UINT32_MAX;
		float px_error = 0.0f;
	};
	LocalVector<UsedPageSlot> pending_used_slots;
	bool used_report_pending = false;
	uint64_t last_used_report_frame = 0; // 0 = no GPU report yet.
	uint64_t page_walk = 0;
	LocalVector<uint32_t> page_walk_stack;
	uint32_t lru_head = UINT32_MAX;
	uint32_t lru_tail = UINT32_MAX;
	uint32_t occupied_slot_count = 0;
	uint32_t pinned_slot_count = 0;

	LocalVector<uint32_t> residency_words;
	uint32_t residency_capacity_bytes = 0;
	bool residency_layout_dirty = true;
	bool residency_data_dirty = false;

	HashMap<QueuedPageKey, PrioritizedPageRequest, QueuedPageKeyHasher> pending_requests;
	HashSet<QueuedPageKey, QueuedPageKeyHasher> in_flight_pages;
	HashMap<QueuedPageKey, StagedPage, QueuedPageKeyHasher> staged_pages;
	uint32_t max_staged_pages_override = 0;
	// With the staging full, only a visible page with a larger error than this is read: it could take a slot at once.
	float staged_read_error = 0.0f;
	LocalVector<IOWorkerBatch *> active_batches;
	SafeFlag shutting_down;

	HashSet<uint32_t> residency_changed_meshes;
	LocalVector<uint32_t> residency_changed_records;
	LocalVector<float> residency_changed_errors; // Parallel to residency_changed_records.
	HashMap<uint32_t, float> residency_changed_mesh_errors; // Mesh index -> error, until its records are published.
	uint64_t residency_event_epoch = 0;

	uint64_t io_delay_seed = DEFAULT_IO_DELAY_SEED;
	uint64_t next_io_request_index = 0;
	mutable Mutex delay_history_mutex;
	LocalVector<uint64_t> recorded_io_delays_usec;

	uint64_t child_resident_without_parent = 0;
	uint64_t evictions_with_resident_child = 0;
	uint64_t non_main_view_requests = 0;
	uint64_t total_page_uploads = 0;
	uint64_t total_page_evictions = 0;
	uint64_t total_page_replacements = 0;
	uint64_t total_page_upload_bytes = 0;
	uint32_t last_frame_upload_bytes = 0;
	double last_page_upload_ms = 0.0;
	double last_cpu_page_upload_ms = 0.0;
};

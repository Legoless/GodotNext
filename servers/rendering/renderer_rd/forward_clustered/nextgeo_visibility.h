/**************************************************************************/
/*  nextgeo_visibility.h                                                  */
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

#include "servers/rendering/renderer_rd/forward_clustered/nextgi_velocity.h"
#include "servers/rendering/rendering_device.h"

#include <stdint.h>

namespace RendererRD {

// GodotNext: nextgeo_visibility_raster (#83, plan §6.1, §6.3, §7.4).
// Visibility ID contract: R32_UINT = (25-bit visible-cluster index << 7) | 7-bit triangle.
// Background sentinel is 0xFFFFFFFF; instance-ID legacy sentinel is 0xFFFFFFFF.
static constexpr uint32_t NEXTGEO_VISIBILITY_TRIANGLE_BITS = 7u;
static constexpr uint32_t NEXTGEO_VISIBILITY_TRIANGLE_MASK = (1u << NEXTGEO_VISIBILITY_TRIANGLE_BITS) - 1u;
static constexpr uint32_t NEXTGEO_MAX_CLUSTER_TRIANGLES = 1u << NEXTGEO_VISIBILITY_TRIANGLE_BITS; // 128
static constexpr uint32_t NEXTGEO_RASTER_VERTEX_COUNT = 3u * NEXTGEO_MAX_CLUSTER_TRIANGLES; // 384
static constexpr uint32_t NEXTGEO_VISIBILITY_BACKGROUND = 0xFFFFFFFFu;
static constexpr uint32_t NEXTGEO_INSTANCE_ID_LEGACY = 0xFFFFFFFFu;
// Cluster index 0x1FFFFFF with triangle 127 packs to 0xFFFFFFFF (the background sentinel),
// so valid visible-cluster indices stay strictly below 0x1FFFFFF.
static constexpr uint32_t NEXTGEO_VISIBILITY_MAX_CLUSTERS = (1u << 25u) - 1u;

// GodotNext: nextgeo_tessellation (#163) & nextgeo_voxels (#165) reserved 25-bit visibility cluster ID partition.
// Shared across C++ (virtual_mesh_storage.h, nextgeo_visibility.h, nextgeo_raster_bins.h) and GLSL
// (visibility_inc.glsl, nextgeo_records_inc.glsl, nextgeo_cull_inc.glsl):
//   - Normal clusters:             0x00000000u .. 0x017FFFFFu (24M visible clusters)
//   - Tessellation diced patches:  0x01800000u .. 0x01BFFFFFu (#163; patch_idx = vis_cluster & 0x003FFFFFu)
//   - Nanite Voxel bricks:         0x01C00000u .. 0x01FFFFFFu (reserved for #165)
static constexpr uint32_t NEXTGEO_VIS_NORMAL_MAX = 0x017FFFFFu;
static constexpr uint32_t NEXTGEO_VIS_PATCH_BASE = 0x01800000u;
static constexpr uint32_t NEXTGEO_VIS_PATCH_MASK = 0x01C00000u;
static constexpr uint32_t NEXTGEO_VIS_PATCH_INDEX_MASK = 0x003FFFFFu;
static constexpr uint32_t NEXTGEO_VIS_PATCH_MAX_COUNT = NEXTGEO_VIS_PATCH_INDEX_MASK + 1u; // 4,194,304
static constexpr uint32_t NEXTGEO_VIS_VOXEL_BASE = 0x01C00000u;
static constexpr uint32_t NEXTGEO_VIS_VOXEL_MASK = 0x01C00000u;
static constexpr uint32_t NEXTGEO_VIS_VOXEL_INDEX_MASK = 0x003FFFFFu;
// A 4x4x4 brick uses only six of the seven element bits. Bit 6 selects
// another bank with the same cluster tags. Keep the last tag unused in
// both banks so the background sentinel remains unreachable.
static constexpr uint32_t NEXTGEO_VIS_VOXEL_BANK_SIZE = NEXTGEO_VIS_VOXEL_INDEX_MASK;
static constexpr uint32_t NEXTGEO_VIS_VOXEL_BANK_BIT = 0x40u;
static constexpr uint32_t NEXTGEO_VIS_VOXEL_MAX_COUNT = 2u * NEXTGEO_VIS_VOXEL_BANK_SIZE;
static constexpr uint32_t NEXTGEO_VIS_VOXEL_ELEMENT_MASK = 0x3Fu; // 6-bit voxel index (0..63)

static_assert(NEXTGEO_VIS_NORMAL_MAX + 1u == NEXTGEO_VIS_PATCH_BASE, "Normal cluster range must end strictly before NEXTGEO_VIS_PATCH_BASE.");
static_assert((NEXTGEO_VIS_PATCH_BASE & NEXTGEO_VIS_PATCH_MASK) == NEXTGEO_VIS_PATCH_BASE, "Patch base must match patch mask.");
static_assert((NEXTGEO_VIS_VOXEL_BASE & NEXTGEO_VIS_VOXEL_MASK) == NEXTGEO_VIS_VOXEL_BASE, "Voxel base must match voxel mask.");
static_assert((NEXTGEO_VIS_PATCH_BASE + NEXTGEO_VIS_PATCH_MAX_COUNT) == NEXTGEO_VIS_VOXEL_BASE, "Patch range must be contiguous and disjoint from voxel range.");
static_assert((NEXTGEO_VIS_PATCH_BASE & NEXTGEO_VIS_VOXEL_MASK) != NEXTGEO_VIS_VOXEL_BASE, "Patch range must not collide with voxel range.");
static_assert((NEXTGEO_VIS_VOXEL_BASE + NEXTGEO_VIS_VOXEL_BANK_SIZE) == NEXTGEO_VISIBILITY_MAX_CLUSTERS, "Voxel tags must stop strictly before 0x01FFFFFFu.");
static_assert((NEXTGEO_VIS_VOXEL_BANK_BIT | NEXTGEO_VIS_VOXEL_ELEMENT_MASK) == NEXTGEO_VISIBILITY_TRIANGLE_MASK);

struct NextGeoDrawIndirectCommand {
	uint32_t vertex_count = NEXTGEO_RASTER_VERTEX_COUNT;
	uint32_t instance_count = 0;
	uint32_t first_vertex = 0;
	uint32_t first_instance = 0;
};
static_assert(sizeof(NextGeoDrawIndirectCommand) == 16, "Indirect draw command must match VkDrawIndirectCommand (16 B).");

inline NextGeoDrawIndirectCommand nextgeo_make_draw_indirect(uint32_t p_instance_count) {
	NextGeoDrawIndirectCommand cmd;
	cmd.vertex_count = NEXTGEO_RASTER_VERTEX_COUNT;
	cmd.instance_count = p_instance_count;
	cmd.first_vertex = 0;
	cmd.first_instance = 0; // D3D12-safe zero base instance (plan §7.4 D2).
	return cmd;
}

inline bool nextgeo_visibility_is_background(uint32_t p_visibility_id) {
	return p_visibility_id == NEXTGEO_VISIBILITY_BACKGROUND;
}

inline uint32_t nextgeo_pack_visibility_id(uint32_t p_visible_cluster, uint32_t p_triangle) {
	if (p_visible_cluster >= NEXTGEO_VISIBILITY_MAX_CLUSTERS || p_triangle >= NEXTGEO_MAX_CLUSTER_TRIANGLES) {
		return NEXTGEO_VISIBILITY_BACKGROUND;
	}
	return (p_visible_cluster << NEXTGEO_VISIBILITY_TRIANGLE_BITS) | (p_triangle & NEXTGEO_VISIBILITY_TRIANGLE_MASK);
}

inline uint32_t nextgeo_unpack_visibility_cluster(uint32_t p_visibility_id) {
	return p_visibility_id >> NEXTGEO_VISIBILITY_TRIANGLE_BITS;
}

inline uint32_t nextgeo_unpack_visibility_triangle(uint32_t p_visibility_id) {
	return p_visibility_id & NEXTGEO_VISIBILITY_TRIANGLE_MASK;
}

inline bool nextgeo_visibility_cluster_is_normal(uint32_t p_vis_cluster) {
	return p_vis_cluster <= NEXTGEO_VIS_NORMAL_MAX;
}

inline bool nextgeo_visibility_cluster_is_patch(uint32_t p_vis_cluster) {
	return (p_vis_cluster & NEXTGEO_VIS_PATCH_MASK) == NEXTGEO_VIS_PATCH_BASE;
}

inline bool nextgeo_visibility_cluster_is_voxel(uint32_t p_vis_cluster) {
	return (p_vis_cluster & NEXTGEO_VIS_VOXEL_MASK) == NEXTGEO_VIS_VOXEL_BASE;
}

inline uint32_t nextgeo_pack_patch_visibility_id(uint32_t p_patch_index, uint32_t p_micro_triangle) {
	if (p_patch_index >= NEXTGEO_VIS_PATCH_MAX_COUNT || p_micro_triangle >= NEXTGEO_MAX_CLUSTER_TRIANGLES) {
		return NEXTGEO_VISIBILITY_BACKGROUND;
	}
	return ((NEXTGEO_VIS_PATCH_BASE | (p_patch_index & NEXTGEO_VIS_PATCH_INDEX_MASK)) << NEXTGEO_VISIBILITY_TRIANGLE_BITS) | (p_micro_triangle & NEXTGEO_VISIBILITY_TRIANGLE_MASK);
}

inline uint32_t nextgeo_unpack_patch_index(uint32_t p_vis_cluster) {
	return p_vis_cluster & NEXTGEO_VIS_PATCH_INDEX_MASK;
}

inline uint32_t nextgeo_pack_voxel_visibility_id(uint32_t p_brick_index, uint32_t p_voxel_index) {
	if (p_brick_index >= NEXTGEO_VIS_VOXEL_MAX_COUNT || p_voxel_index >= 64u) {
		return NEXTGEO_VISIBILITY_BACKGROUND;
	}
	const bool upper = p_brick_index >= NEXTGEO_VIS_VOXEL_BANK_SIZE;
	const uint32_t index = upper ? p_brick_index - NEXTGEO_VIS_VOXEL_BANK_SIZE : p_brick_index;
	return ((NEXTGEO_VIS_VOXEL_BASE | index) << NEXTGEO_VISIBILITY_TRIANGLE_BITS) | (upper ? NEXTGEO_VIS_VOXEL_BANK_BIT : 0u) | p_voxel_index;
}

inline uint32_t nextgeo_unpack_voxel_brick_from_id(uint32_t p_visibility_id) {
	const uint32_t index = (p_visibility_id >> NEXTGEO_VISIBILITY_TRIANGLE_BITS) & NEXTGEO_VIS_VOXEL_INDEX_MASK;
	return index + ((p_visibility_id & NEXTGEO_VIS_VOXEL_BANK_BIT) != 0u ? NEXTGEO_VIS_VOXEL_BANK_SIZE : 0u);
}

inline uint32_t nextgeo_unpack_voxel_index(uint32_t p_visibility_id) {
	return p_visibility_id & NEXTGEO_VIS_VOXEL_ELEMENT_MASK;
}

// NextGI always writes prepass velocity (for its own temporal passes); NextGeo
// activates the §6.1 velocity plan whenever a temporal consumer (TAA, FSR2,
// MetalFX, or an external DENSE upscaler such as DLSS) is active on the view.
inline NextGIVelocityPlan nextgeo_velocity_plan(NextGIVelocityScale p_scale, NextGIVelocityMode p_mode, bool p_using_taa, bool p_using_nextgi, bool p_using_nextgeo) {
	const bool active = p_using_nextgi || (p_using_nextgeo && p_mode != NEXTGI_VELOCITY_NONE);
	return nextgi_velocity_plan(p_scale, p_mode, p_using_taa, active);
}

// §6.1 PASS_MODE_COLOR load/clear rules. Stage B wrote -> load_color = true
// (DRAW_DEFAULT_ALL); otherwise clear color and specular as today, loading
// velocity on the TAA path. Never returns DRAW_IGNORE_ALL (LOAD_OP_DONT_CARE).
inline bool nextgeo_should_load_color(bool p_existing_load_color, bool p_nextgeo_drew, bool p_stage_b_wrote) {
	return p_existing_load_color || (p_nextgeo_drew && p_stage_b_wrote);
}

inline BitField<RenderingDevice::DrawFlags> nextgeo_color_pass_draw_flags(bool p_load_color, bool p_color_pass_loads_velocity, bool p_using_separate_specular, bool p_depth_pre_pass) {
	BitField<RenderingDevice::DrawFlags> flags = p_load_color ? RenderingDevice::DRAW_DEFAULT_ALL : RenderingDevice::DRAW_CLEAR_COLOR_ALL;
	if (p_color_pass_loads_velocity && !p_load_color) {
		// FramebufferCacheRD compacts out null RIDs: velocity is color attachment 1
		// without separate specular, and color attachment 2 with separate specular.
		flags = p_using_separate_specular
				? BitField<RenderingDevice::DrawFlags>(RenderingDevice::DRAW_CLEAR_COLOR_0 | RenderingDevice::DRAW_CLEAR_COLOR_1)
				: BitField<RenderingDevice::DrawFlags>(RenderingDevice::DRAW_CLEAR_COLOR_0);
	}
	flags = flags | (p_depth_pre_pass ? RenderingDevice::DRAW_DEFAULT_ALL : RenderingDevice::DRAW_CLEAR_DEPTH);
	return flags;
}

} // namespace RendererRD

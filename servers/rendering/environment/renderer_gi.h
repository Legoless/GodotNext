/**************************************************************************/
/*  renderer_gi.h                                                         */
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

#include "core/os/os.h"
#include "core/variant/dictionary.h"

#include <cstdint>

class RID;
struct AABB;
struct Transform3D;
struct Vector3;
struct Vector3i;

template <typename T>
class Vector;

class RendererGI {
public:
	virtual ~RendererGI() {}

	/* VOXEL GI API */

	virtual RID voxel_gi_allocate() = 0;
	virtual void voxel_gi_free(RID p_rid) = 0;
	virtual void voxel_gi_initialize(RID p_rid) = 0;

	virtual void voxel_gi_allocate_data(RID p_voxel_gi, const Transform3D &p_to_cell_xform, const AABB &p_aabb, const Vector3i &p_octree_size, const Vector<uint8_t> &p_octree_cells, const Vector<uint8_t> &p_data_cells, const Vector<uint8_t> &p_distance_field, const Vector<int> &p_level_counts) = 0;

	virtual AABB voxel_gi_get_bounds(RID p_voxel_gi) const = 0;
	virtual Vector3i voxel_gi_get_octree_size(RID p_voxel_gi) const = 0;
	virtual Vector<uint8_t> voxel_gi_get_octree_cells(RID p_voxel_gi) const = 0;
	virtual Vector<uint8_t> voxel_gi_get_data_cells(RID p_voxel_gi) const = 0;
	virtual Vector<uint8_t> voxel_gi_get_distance_field(RID p_voxel_gi) const = 0;

	virtual Vector<int> voxel_gi_get_level_counts(RID p_voxel_gi) const = 0;
	virtual Transform3D voxel_gi_get_to_cell_xform(RID p_voxel_gi) const = 0;

	virtual void voxel_gi_set_dynamic_range(RID p_voxel_gi, float p_range) = 0;
	virtual float voxel_gi_get_dynamic_range(RID p_voxel_gi) const = 0;

	virtual void voxel_gi_set_propagation(RID p_voxel_gi, float p_range) = 0;
	virtual float voxel_gi_get_propagation(RID p_voxel_gi) const = 0;

	virtual void voxel_gi_set_energy(RID p_voxel_gi, float p_energy) = 0;
	virtual float voxel_gi_get_energy(RID p_voxel_gi) const = 0;

	virtual void voxel_gi_set_baked_exposure_normalization(RID p_voxel_gi, float p_baked_exposure) = 0;
	virtual float voxel_gi_get_baked_exposure_normalization(RID p_voxel_gi) const = 0;

	virtual void voxel_gi_set_bias(RID p_voxel_gi, float p_bias) = 0;
	virtual float voxel_gi_get_bias(RID p_voxel_gi) const = 0;

	virtual void voxel_gi_set_normal_bias(RID p_voxel_gi, float p_range) = 0;
	virtual float voxel_gi_get_normal_bias(RID p_voxel_gi) const = 0;

	virtual void voxel_gi_set_interior(RID p_voxel_gi, bool p_enable) = 0;
	virtual bool voxel_gi_is_interior(RID p_voxel_gi) const = 0;

	virtual void voxel_gi_set_use_two_bounces(RID p_voxel_gi, bool p_enable) = 0;
	virtual bool voxel_gi_is_using_two_bounces(RID p_voxel_gi) const = 0;

	virtual uint32_t voxel_gi_get_version(RID p_probe) const = 0;

	virtual void sdfgi_reset() = 0;

	// GodotNext: nextgi_user_surface
	// Renderers without NextGI (Compatibility, dummy) report UNSUPPORTED_RENDERER with reason NONE,
	// as their nextgi_get_tier_info does, and zero counters.
	virtual Dictionary nextgi_get_status() const = 0;
	virtual Dictionary nextgi_get_counters() const = 0;

	// Non-RD renderers share this pair. Producers that have not merged stay at zero.
	static Dictionary nextgi_unavailable_status() {
		Dictionary status;
		status["tier"] = "UNSUPPORTED_RENDERER";
		status["reason"] = "NONE";
		status["quality"] = "NONE";
		status["quality_reason"] = "NONE";
		String driver;
		if (OS::get_singleton()) {
			driver = OS::get_singleton()->get_current_rendering_driver_name();
		}
		status["driver"] = driver;
		return status;
	}

	static Dictionary nextgi_zero_counters() {
		Dictionary counters;
		static const char *keys[] = {
			"tlas_instances",
			"rt_coverage",
			"rt_coverage_numerator",
			"rt_coverage_denominator",
			"rt_not_in_scene",
			"rt_instance_cap",
			"rt_dynamic_excluded",
			"rt_blas_pending",
			"blas_builds",
			"compaction_copies",
			"blas_bytes_compacted",
			"blas_bytes_uncompacted",
			"rt_arena_bytes",
			"proxy_blas_bytes_compacted",
			"proxy_blas_bytes_uncompacted",
			"proxy_triangles",
			"proxy_blas_parts",
			"src_stage2_cards_captured",
			"skinned_refit_triangles",
			"rays_per_pass",
			"src_capture_texels",
			"src_relight_texels",
			"src_shadow_rays",
			"src_dirty_pages",
			"src_max_relight_age_frames",
			"dirty_aabb",
			"src_page_updates",
			"clamped_energy_fraction",
			// GodotNext: ps_voxel_lighting (#188)
			"voxel_lighting_retrace",
			"voxel_lighting_coverage_ppm",
			"voxel_lighting_volume_bytes",
			"voxel_lighting_stored_hits",
			"voxel_lighting_resampled_nonzero",
			// GodotNext: ps_swrt_trace (#186)
			"swrt_trace_steps",
			"swrt_trace_hits",
			"swrt_trace_misses",
			"swrt_shadow_rays",
			"swrt_mode",
			// GodotNext: timing_attribution (#310)
			"wrc_vis_rays",
			"src_coarse_vis_rays",
			"src_relight_sep_rays",
			"src_relight_wall_rays",
		};
		for (const char *key : keys) {
			counters[key] = int64_t(0);
		}
		return counters;
	}
};

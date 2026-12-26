/**************************************************************************/
/*  next_gi_wrc.h                                                         */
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

#include "core/math/projection.h"
#include "core/math/vector2i.h"
#include "core/math/vector3.h"
#include "core/math/vector3i.h"
#include "core/math/vector4.h"
#include "core/templates/local_vector.h"
#include "core/templates/rid.h"
#include "core/variant/dictionary.h"
#include "servers/rendering/renderer_rd/storage_rd/render_buffer_custom_data_rd.h"

class RenderDataRD;
class RenderSceneDataRD;
class NextGISWRTTrace;
class ShaderRD;

namespace RendererRD {

// World Radiance Cache (D15). 4 clipmaps of 16³ probes. The byte total is the packed layout
// without history: 896 B/probe * 16384 probes = 14 MiB.
enum {
	NEXTGI_WRC_LEVELS = 4,
	NEXTGI_WRC_GRID = 16,
	NEXTGI_WRC_PROBE_COUNT = NEXTGI_WRC_LEVELS * NEXTGI_WRC_GRID * NEXTGI_WRC_GRID * NEXTGI_WRC_GRID,
	NEXTGI_WRC_PROBE_BYTES = 896,
	NEXTGI_WRC_PROBES_PER_FRAME = 512,
	// Per-entry flags in NextGIWRCWorklist (binding 38):
	// RESET marks newly entered toroidal boundary probes (reset offset, radiance and visibility).
	// SETTLE marks existing probes refreshing during SRC/SWRT convergence (blend=1, keep offset).
	NEXTGI_WRC_WORK_PROBE_MASK = 0xFFFFu,
	NEXTGI_WRC_WORK_RESET = 0x10000u,
	NEXTGI_WRC_WORK_SETTLE = 0x20000u,
};

// Interleaved per-level rolling refresh budget: sums to NEXTGI_WRC_PROBES_PER_FRAME (512)
// so level 0 refreshes every frame (16-frame cycle) instead of stalling 24 of 32 frames.
static constexpr uint32_t NEXTGI_WRC_LEVEL_BUDGET[NEXTGI_WRC_LEVELS] = { 256u, 128u, 64u, 64u };
static constexpr uint32_t NEXTGI_WRC_LEVEL_CYCLE[NEXTGI_WRC_LEVELS] = { 16u, 32u, 64u, 64u };

// Worklist slots whose failed SRC lookups may be hit-lit in one update. Fits a one-cell shift of every
// level (4 * 721 + 512).
static constexpr uint32_t NEXTGI_WRC_HIT_PROBES = 4096u;
static constexpr uint32_t NEXTGI_WRC_HIT_SCRATCH_SIZE = 512u; // 64 x 64 tiles of 8 x 8.
static_assert(NEXTGI_WRC_HIT_PROBES * 64u == NEXTGI_WRC_HIT_SCRATCH_SIZE * NEXTGI_WRC_HIT_SCRATCH_SIZE, "One scratch texel per queued ray.");

// Scratch texel of one ray (p_local, 8 x 8) of a worklist slot. nextgi_wrc_update_inc.glsl mirrors it.
_FORCE_INLINE_ Vector2i nextgi_wrc_hit_scratch_texel(uint32_t p_slot, const Vector2i &p_local) {
	return Vector2i(int(p_slot % 64u), int(p_slot / 64u)) * 8 + p_local;
}

static_assert(NEXTGI_WRC_PROBE_COUNT == 16384, "The WRC is 4 * 16^3 probes.");
static_assert(uint64_t(NEXTGI_WRC_PROBE_BYTES) * NEXTGI_WRC_PROBE_COUNT == 14ull * 1024ull * 1024ull, "The WRC layout is 14 MiB.");

_FORCE_INLINE_ uint64_t nextgi_wrc_bytes() {
	return uint64_t(NEXTGI_WRC_PROBE_BYTES) * NEXTGI_WRC_PROBE_COUNT;
}

_FORCE_INLINE_ float nextgi_wrc_spacing(uint32_t p_level) {
	return float(1u << MIN(p_level, uint32_t(NEXTGI_WRC_LEVELS - 1)));
}

// Finest clipmap whose half-extent (8 * spacing) contains the distance from the camera.
uint32_t nextgi_wrc_level_for_distance(float p_distance);

// Diffuse rays stop at 1.5x the spacing of that level.
_FORCE_INLINE_ float nextgi_wrc_handoff_distance(float p_distance) {
	return 1.5f * nextgi_wrc_spacing(nextgi_wrc_level_for_distance(p_distance));
}

// Each level origin snaps to its spacing.
Vector3 nextgi_wrc_snap_origin(const Vector3 &p_camera, float p_spacing);

// Whether the cache centered on p_camera holds probes around p_point: the coarsest level's 16^3 grid.
bool nextgi_wrc_covers(const Vector3 &p_camera, const Vector3 &p_point);
// Diffuse handoff of one ray that traces p_scale times that distance. Negative when the ray would end
// outside the cache, where a short ray has nothing to hand off to and would count as open sky.
float nextgi_wrc_ray_handoff(const Vector3 &p_camera, const Vector3 &p_origin, const Vector3 &p_direction, float p_scale);

// GodotNext: nextgi_wrc_shift (#254). Probes are addressed by cell from each level's snapped
// origin, so a level whose origin moved holds history traced at other positions. Its probes take
// their next trace without blending ("fresh") for one full update cycle (FRESH_FRAMES), in which
// the update cursor reaches every probe once; the cursor is not moved, so continuous motion cannot
// starve the coarser levels.
static constexpr uint32_t NEXTGI_WRC_FRESH_FRAMES = 16384 / 512;
// Bit L is set when level L's snapped origin (level 0's origin snapped to 2^L m) moved.
uint32_t nextgi_wrc_shifted_levels(const Vector3 &p_previous_origin, const Vector3 &p_origin, bool p_had_previous);
void nextgi_wrc_mark_fresh(uint32_t p_shifted_levels, uint32_t r_fresh_frames[4]);
uint32_t nextgi_wrc_fresh_mask(const uint32_t p_fresh_frames[4]);
void nextgi_wrc_age_fresh(uint32_t r_fresh_frames[4]);
// GodotNext: nextgi_wrc_per_view (#253). The probes an update traces: every probe on a cache's first
// update, so a new view (or one rendered once) has its GI on its first frame, as a new Lite field
// packs every probe on its first frame; then one budget (NEXTGI_WRC_PROBES_PER_FRAME) per frame.
uint32_t nextgi_wrc_probes_to_trace(bool p_had_previous);
// Low-discrepancy 3D Morton bit-reversal within a 16^3 level [0..4095].
uint32_t nextgi_wrc_rolling_slot(uint32_t p_index);
// Builds the per-frame toroidal probe worklist: immediate RESET probes for any newly entered
// clipmap boundary slabs plus the interleaved 512-probe rolling budget across all four levels.
void nextgi_wrc_build_worklist(const Vector3 &p_previous_origin, const Vector3 &p_origin, bool p_had_previous, uint32_t p_settle_levels_mask, uint32_t r_level_cursors[4], LocalVector<uint32_t> &r_worklist);
// Packs signed cell deltas for levels 0-1 (5 bits/axis + valid bit 30) and teleport level mask
// so MODE_TRANSLUCENCY_TRACE invalidates only newly entered toroidal boundary slabs.
uint32_t nextgi_wrc_pack_translucency_shift(const Vector3 &p_previous_origin, const Vector3 &p_origin, bool p_had_previous, uint32_t &r_teleport_mask);

// GodotNext: nextgi_wrc_history (#266). A probe texel's radiance belongs to what its ray saw at its
// last trace, p_previous_t (the visibility distance, 0 for a miss). The texel keeps that history
// (blends with it, and keeps it when the hit's SRC or voxel lookup fails) only while the ray
// sees the same thing: a miss again, or a hit within the larger of a quarter of the previous
// distance and half the probe spacing. Otherwise the texel takes the new trace alone, and a
// hit whose lookup fails is black, as on a fresh trace. nextgi_wrc_update_inc.glsl mirrors it.
bool nextgi_wrc_texel_keeps_history(float p_previous_t, bool p_hit, float p_t, float p_spacing);

// A probe with more than 25% back-face hits moves along the mean escape direction, at most 0.4x spacing.
Vector3 nextgi_wrc_relocate(const Vector3 &p_probe, const Vector3 &p_mean_escape, float p_backface_fraction, float p_spacing);

// Translucency probes occupy the two fine WRC levels, with a bounded per-frame trace set.
static const uint32_t NEXTGI_TRANSLUCENCY_PROBE_CAP = 4096;
int32_t nextgi_translucency_probe_index(const Vector3 &p_world, const Vector3 &p_camera, const Vector3 &p_origin);
uint32_t nextgi_translucency_volume_level(float p_distance, bool p_lite);
float nextgi_translucency_history_weight(bool p_valid, const Vector2 &p_previous_uv);

// Evaluates Lambertian hemispherical irradiance / pi from WRC L0/L1 moments (L0 = mean(L),
// L1 = mean(dir * L)): E(n) / pi = max(L0 + 2 * (n . L1), 0). Mirrors nextgi_translucency_volume_pair().
_FORCE_INLINE_ Vector3 nextgi_translucency_sh_eval(const Vector4 &p_sh_r, const Vector4 &p_sh_g, const Vector4 &p_sh_b, const Vector3 &p_direction) {
	const Vector3 dir = p_direction.normalized();
	const Vector3 l0(p_sh_r.x, p_sh_g.x, p_sh_b.x);
	const Vector3 l1(
			dir.x * p_sh_r.y + dir.y * p_sh_r.z + dir.z * p_sh_r.w,
			dir.x * p_sh_g.y + dir.y * p_sh_g.z + dir.z * p_sh_g.w,
			dir.x * p_sh_b.y + dir.y * p_sh_b.z + dir.z * p_sh_b.w);
	const Vector3 irr = l0 + l1 * 2.0f;
	return Vector3(MAX(irr.x, 0.0f), MAX(irr.y, 0.0f), MAX(irr.z, 0.0f));
}

// Per-pixel local visibility factor applied to coarse WRC back-side foliage irradiance, matching
// scene_forward_clustered.glsl's LIGHT_BACKLIGHT_USED modulation.
_FORCE_INLINE_ float nextgi_foliage_backlight_visibility(const Vector3 &p_front_gi, const Vector3 &p_front_wrc, float p_gi_confidence) {
	const Vector3 luma_weights(0.2126f, 0.7152f, 0.0722f);
	const float front_wrc_lum = p_front_wrc.dot(luma_weights);
	const float front_gi_lum = p_front_gi.dot(luma_weights);
	const float local_vis = (front_wrc_lum > 1e-4f) ? CLAMP(front_gi_lum / front_wrc_lum, 0.0f, 1.0f) : 1.0f;
	return Math::lerp(1.0f, local_vis, CLAMP(p_gi_confidence, 0.0f, 1.0f));
}

// One cache per view (#253). The frame block's "WRC update" slot traces a budget of probes.
class NextGIWRC {
	static NextGIWRC *singleton;

	struct ShaderState;
	ShaderState *shader = nullptr;
	// GodotNext: ps_swrt_trace (#186). The software tier's sibling (nextgi_wrc_update_swrt.glsl).
	struct SWRTShaderState;
	SWRTShaderState *swrt_shader = nullptr;
	// GodotNext: nextgi_wrc_per_view (#253). The states every view's WRC points at.
	static ShaderState *shared_shader;
	static SWRTShaderState *shared_swrt_shader;

	RID radiance;
	RID mip4;
	RID mip2;
	RID visibility;
	RID sh_r;
	RID sh_g;
	RID sh_b;
	RID offsets;
	RID params_buffer;
	RID probe_worklist;
	// GodotNext: nextgi_translucency_volume (#61). 1/16-screen x 32-slice SH volume.
	RID translucency_r;
	RID translucency_g;
	RID translucency_b;
	RID translucency_history_r;
	RID translucency_history_g;
	RID translucency_history_b;
	// GodotNext: megalights_fog_translucency (#137, plan §21.3 contract M7).
	// D17 direct-light SH-L1 channel, allocated ONLY while MegaLights is enabled (0 bytes when off).
	RID translucency_direct_r[2];
	RID translucency_direct_g[2];
	RID translucency_direct_b[2];
	Vector3i translucency_direct_size;
	uint32_t translucency_direct_slot = 0;
	bool translucency_direct_history_valid = false;
	uint64_t translucency_direct_bytes = 0;
	RID translucency_radiance;
	RID translucency_mip4;
	RID translucency_mip2;
	RID translucency_visibility;
	RID translucency_sh_r;
	RID translucency_sh_g;
	RID translucency_sh_b;
	RID translucency_offsets;
	RID translucency_mark_texture;
	RID translucency_mark_framebuffer;
	RID translucency_marks;
	RID translucency_indices;
	Size2i translucency_mark_size;
	Vector3i translucency_size;
	RID counter_buffer;
	RID sampler;
	RID dummy_tex;
	RID dummy_buffer;
	// Lit probe hits, one texel per ray (nextgi_wrc_hit_scratch_texel()). Alpha 0 means nothing to resolve.
	RID hit_scratch;
	// Whether the cache already holds hit-lit radiance, and whether hits were lit while hit groups were
	// compiling, so some may hold the fallback's shading: a change of either settles the probes again.
	bool hit_light_history = false;
	bool hit_fallback_lit = false;
	bool packed_radiance = true;
	uint32_t cursor = 0;
	uint32_t level_cursors[4] = {};
	LocalVector<uint32_t> worklist_scratch;
	// GodotNext: nextgi_wrc_shift (#254). The level-0 origin of the last update, and the frames each
	// level stays settling after SRC/SWRT streaming.
	Vector3 previous_origin;
	bool has_previous_origin = false;
	Vector3 translucency_previous_origin;
	bool has_translucency_previous_origin = false;
	uint32_t fresh_frames[4] = {};
	uint32_t settle_sweeps_remaining = 0;
	uint32_t frame = 0;
	uint32_t last_rays = 0;
	uint32_t last_hits = 0;
	uint32_t last_sky = 0;
	uint32_t last_uncached_hits = 0;
	uint32_t last_hit_lit = 0;
	uint32_t last_energy_bits = 0;
	uint32_t fog_samples = 0;
	uint32_t fog_ambient_bits = 0;
	uint32_t translucency_marked = 0;
	uint32_t translucency_rays = 0;
	uint32_t translucency_hits = 0;
	float translucency_sky_energy = 0.0f;
	uint32_t last_sdf_hits = 0;
	uint32_t last_sdf_exhausted = 0;
	uint32_t last_sdf_near = 0;
	bool volume_history_valid = false;
	bool has_previous_camera = false;
	bool previous_sky_read = false;
	float previous_bounce_strength = 1.0f;
	// GodotNext: ps_lumen_lite (#183). The camera the probe grid snapped to at the last params
	// upload: this view's camera, since each view keeps its own WRC (#253).
	Vector3 grid_camera;
	bool grid_camera_valid = false;
	Projection previous_view_projection;
	Vector3 previous_camera_position;
	Vector3 previous_camera_forward;

	bool _ensure_textures();
	bool _ensure_translucency_cache();
	bool _ensure_hit_scratch();
	bool _ensure_shader();
	bool _ensure_swrt_shader();
	// GodotNext: nextgi_async_counters (#186). One asynchronous read of the previous frame's
	// counters (fog included) before the slot zeroes them; a synchronous read inside the frame
	// block restarts the device frame and drops the block's timestamps.
	void _request_counters();
	static void _counters_received(const Vector<uint8_t> &p_data, uint64_t p_token);
	RID readback_buffer;
	uint64_t counter_token = 0;
	bool counters_pending = false;

public:
	static NextGIWRC *get_singleton() { return singleton; }

	// GodotNext: nextgi_view_math. The view the froxels and the history use, from NextGIView:
	// the depth prepass's view-projection, its inverse, and the depth coefficients
	// (NextGIViewMath::depth_coefficients()) that turn a froxel's linear depth into the
	// depth texture's value.
	struct ViewParams {
		Projection view_proj;
		Projection inv_view_proj;
		Vector4 depth_coefficients;
	};
	static ViewParams view_params(const RenderSceneDataRD &p_scene_data);
	// GodotNext: auto_quality_wrc (#259). The software tier's Auto benchmark: one frame of the WRC
	// update Lite renders through (the software sibling's trace pass, NEXTGI_WRC_PROBES_PER_FRAME
	// probes x 64 rays) over p_tracer's fixture global SDF, in microseconds without the submit and
	// readback round trip. Runs on a temporary WRC with no SRC (record_count 0).
	static bool benchmark_swrt_update(const NextGISWRTTrace &p_tracer, const Vector3 &p_camera, uint64_t &r_usec, String &r_failure);
	// The expanded update shader source of one variant, for the layout doctest. No GPU compile.
	static String build_update_shader_source(int p_variant = 0);
	// GodotNext: ps_swrt_trace (#186). The software sibling's expanded source, for the doctests.
	static String build_update_swrt_shader_source(int p_variant = 0);
	// GodotNext: nextgi_vulkan (#50). The variant defines the runtime ShaderRD is initialized with, shared
	// with the shader baker's bake-only instance (NextGIBakeShaders) so both resolve to the same cache path.
	static Vector<String> get_shader_variant_defines();
	// GodotNext: nextgi_world_cache (#294). Initializes the software sibling with HWRT-only World Cache variants disabled.
	static void initialize_swrt_shader(ShaderRD &r_shader);

	void update(RenderDataRD *p_render_data);
	void fill_info(Dictionary &r_info) const;

	RID get_radiance() const { return radiance; }
	RID get_visibility() const { return visibility; }
	RID get_offsets() const { return offsets; }
	RID get_mip2() const { return mip2; }
	// GodotNext: ps_lumen_lite (#183). Lite's rough specular reads mip 4 and mip 2.
	RID get_mip4() const { return mip4; }
	// Every level's origin is nextgi_wrc_snap_origin() of this camera. Lite views other than the
	// first one of a frame read the probes on this grid, not on one snapped to their own camera.
	bool has_grid_camera() const { return grid_camera_valid; }
	Vector3 get_grid_camera() const { return grid_camera; }
	RID get_sh_r() const { return sh_r; }
	RID get_sh_g() const { return sh_g; }
	RID get_sh_b() const { return sh_b; }
	RID get_params_buffer() const { return params_buffer; }
	RID get_translucency_r() const { return translucency_r; }
	RID get_translucency_g() const { return translucency_g; }
	RID get_translucency_b() const { return translucency_b; }
	Vector3i get_translucency_size() const { return translucency_size; }
	// GodotNext: megalights_fog_translucency (#137, plan §21.3 contract M7).
	// D17 direct-light SH-L1 channel (allocated only while MegaLights is enabled).
	bool ensure_translucency_direct_volume(const Size2i &p_screen_size);
	void free_translucency_direct_volume();
	bool has_translucency_direct_volume() const { return translucency_direct_r[0].is_valid(); }
	RID get_translucency_direct_r() const { return translucency_direct_r[translucency_direct_slot]; }
	RID get_translucency_direct_g() const { return translucency_direct_g[translucency_direct_slot]; }
	RID get_translucency_direct_b() const { return translucency_direct_b[translucency_direct_slot]; }
	RID get_translucency_direct_write_r() const { return translucency_direct_r[1u - translucency_direct_slot]; }
	RID get_translucency_direct_write_g() const { return translucency_direct_g[1u - translucency_direct_slot]; }
	RID get_translucency_direct_write_b() const { return translucency_direct_b[1u - translucency_direct_slot]; }
	void advance_translucency_direct_slot(bool p_history_valid = true) {
		translucency_direct_slot = 1u - translucency_direct_slot;
		translucency_direct_history_valid = p_history_valid;
	}
	void invalidate_translucency_direct_history() { translucency_direct_history_valid = false; }
	bool is_translucency_direct_history_valid() const { return translucency_direct_history_valid; }
	Vector3i get_translucency_direct_size() const { return translucency_direct_size; }
	uint64_t get_translucency_direct_bytes() const { return translucency_direct_bytes; }
	static uint64_t get_total_translucency_direct_bytes();
	RID get_counter_buffer() const { return counter_buffer; }
	bool is_ready() const { return radiance.is_valid(); }
	RID get_translucency_mark_target(const Size2i &p_size);
	RID get_translucency_mark_texture() const { return translucency_mark_texture; }
	bool uses_translucency_probes() const;

	void free_resources();

	// GodotNext: nextgi_wrc_per_view (#253). Each view keeps its own WRC (UE keeps Lumen's state,
	// the radiance cache included, per view), in its render buffers. The update shaders are shared
	// by every WRC; free_shared() frees them once no WRC uses them.
	static NextGIWRC *get_view_wrc(RenderSceneBuffersRD *p_render_buffers);
	static NextGIWRC *ensure_view_wrc(RenderSceneBuffersRD *p_render_buffers);
	// Every live WRC: their resources (on a tier change or shutdown), their count and bytes.
	static void free_all_resources();
	static void free_shared();
	static uint32_t get_live_count();
	// The tier info: the per-view count and bytes, and the counters of the WRC updated last.
	static void fill_views_info(Dictionary &r_info);

	NextGIWRC();
	~NextGIWRC();
};

// GodotNext: nextgi_wrc_per_view (#253). A view's WRC, freed with its render buffers.
class NextGIWRCView : public RenderBufferCustomDataRD {
	GDCLASS(NextGIWRCView, RenderBufferCustomDataRD);

public:
	NextGIWRC *wrc = nullptr;

	virtual void configure(RenderSceneBuffersRD *p_render_buffers) override {}
	virtual void free_data() override;
	~NextGIWRCView();
};

} // namespace RendererRD

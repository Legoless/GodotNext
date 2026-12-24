/**************************************************************************/
/*  next_gi.h                                                             */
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

#include "core/math/color.h"
#include "core/math/vector2i.h"
#include "core/math/vector3.h"
#include "core/string/ustring.h"
#include "core/templates/rid.h"
#include "core/templates/vector.h"
#include "core/variant/dictionary.h"
#include "servers/rendering/rendering_device_commons.h"
#include "servers/rendering/rendering_device_enums.h"

class RenderDataRD;
class RenderingDevice;
class RenderSceneBuffersRD;

// GodotNext: nextgi_rt_scene
class RenderDataRD;

// GodotNext: ps_voxel_lighting (#188)
class NextGIVoxelLighting;

// GodotNext: ps_swrt_trace (#186)
class NextGISWRTTrace;

namespace RendererRD {

// GodotNext: nextgi_rt_scene
class NextGIRTScene;

// GodotNext: nextgi_src_cards
class NextGISRC;
struct NextGICardClusterResult;

// GodotNext: nextgi_hit_groups (#130)
class NextGIHitMaterials;
// GodotNext: nextgi_hit_lighting (#129, #128)
class NextGIHitLighting;
struct NextGIHitLightingVerdict;
struct NextGIHitLightingGIVerdict;

// GodotNext: nextgi_world_cache (#294)
class NextGIWorldCache;
struct NextGIWorldCacheVerdict;

// GodotNext: path_tracer (#167)
class PathTracer;

// GodotNext: nextgi_shadow_policy (#145)
class NextGIShadowCheck;

// GodotNext: rt_shadows (#141)
class NextGIRTShadows;

// GodotNext: nextgi_src_relight
class NextGIRelight;

// GodotNext: ps_lumen_lite (#183)
class NextGIIrradianceField;

// GodotNext: nextgi_gather
class NextGIGather;
class NextGIFrontLayer;
class NextGIReference;
class NextGIWRC;

// NextGI host entry: the §3 tier selection (#15), the ray-query toolchain self-test (#20), the
// Forward+ frame block (#26), the RT scene (#28) and the HWRT safety net (#36): the startup
// 64-ray self-test and the device-loss crash latch.
class NextGI {
public:
	// The NextGI tier (plan §3.1, §21.2 L1). With NextGI on, HWRT failure selects the software tier.
	enum Tier {
		TIER_DISABLED, // rendering/global_illumination/nextgi/enabled is false. SDFGI-legacy in the overlay.
		TIER_HWRT,
		TIER_SOFTWARE, // SWRT. The HWRT reason that sent it here is kept. SDFGI does not run.
		TIER_UNSUPPORTED_RENDERER, // Mobile, Compatibility and the dummy renderer.
		TIER_MAX,
	};

	// Why HWRT was not selected (plan §6.3). Per-instance RT exclusions belong to the separate
	// per-(instance, surface) Fallback enum (P1b), not here.
	enum TierReason {
		TIER_REASON_NONE,
		NO_RAY_QUERY,
		NOT_HW_ACCELERATED,
		CPU_DEVICE,
		D3D12_NO_DXR,
		METAL_SYNC_MODE,
		METAL_NO_ARGUMENT_BUFFERS,
		METAL_OS_TOO_OLD,
		SETTING_OFF,
		AS_MEMORY,
		SELFTEST_FAILED,
		HWRT_FAULTED,
		SWRT_REDUCED, // Clipmap levels were dropped. Additional to the HWRT reason, not a replacement.
		TIER_REASON_MAX,
	};

	// rendering/global_illumination/nextgi/hardware_ray_tracing.
	enum HardwareRayTracing {
		HARDWARE_RAY_TRACING_AUTO,
		HARDWARE_RAY_TRACING_OFF,
		HARDWARE_RAY_TRACING_FORCE,
		HARDWARE_RAY_TRACING_MAX,
	};

	// rendering/global_illumination/nextgi/mode (#132).
	enum Mode {
		MODE_GI_AND_REFLECTIONS,
		MODE_REFLECTIONS_ONLY,
		MODE_MAX,
	};
	static Mode nextgi_mode_from_setting(int p_setting) {
		return p_setting == MODE_REFLECTIONS_ONLY ? MODE_REFLECTIONS_ONLY : MODE_GI_AND_REFLECTIONS;
	}
	static const char *get_mode_name(Mode p_mode);
	static bool is_reflections_only();
	// rendering/global_illumination/nextgi/reflections (#132).
	static bool is_reflections_enabled();

	// rendering/global_illumination/nextgi/quality.
	enum Quality {
		QUALITY_AUTO,
		QUALITY_MEDIUM,
		QUALITY_HIGH,
		QUALITY_EPIC,
		QUALITY_MAX,
	};

	// GodotNext: ps_lumen_lite (#183). Default Medium gathers the irradiance field.
	// screen_probes keeps the traced Medium byte-for-byte.
	enum MediumGather {
		MEDIUM_GATHER_IRRADIANCE_FIELD = 0,
		MEDIUM_GATHER_SCREEN_PROBES = 1,
	};
	// The shader reads these rules from NextGIIrradianceField::build_params().
	static constexpr float LITE_INSIDE_BACKFACE = 0.30f;
	static constexpr float LITE_PUSH_SPACING = 0.4f;
	static constexpr float LITE_SSR_ROUGHNESS = 0.25f;
	// Above this roughness the rough reflection reads only WRC mip 2 (2x2 per probe).
	static constexpr float LITE_MIP2_ROUGHNESS = 0.75f;
	// The field is WRC levels 0 and 1. Each probe stores L0 and L1 radiance (four vec4).
	static constexpr uint32_t LITE_PROBE_LEVELS = 2;
	static constexpr uint32_t LITE_PROBES_PER_LEVEL = 4096;
	static constexpr uint32_t LITE_PROBE_COUNT = 8192;
	static constexpr uint32_t LITE_PROBES_PER_FRAME = 512;
	static constexpr uint32_t LITE_PROBE_VEC4S = 4;
	static MediumGather medium_gather_from_setting(int p_setting);
	static MediumGather get_medium_gather();
	static bool is_lumen_lite(Quality p_resolved, MediumGather p_gather);
	static bool is_lumen_lite();
	static bool lite_traces_skinned(bool p_lite);
	// GodotNext: nextgi_reflect_divisor (#274). Whether the view's specular trace runs, and so
	// whether get_specular_hit_distance() has this frame's hit distances. Lite traces none.
	static bool lite_traces_specular(bool p_lite);

	struct TierInputs {
		bool forward_plus = true;
		bool project_enabled = false;
		HardwareRayTracing hwrt_setting = HARDWARE_RAY_TRACING_AUTO;
		bool ray_query = false; // has_feature(SUPPORTS_RAY_QUERY).
		TierReason driver_reason = NO_RAY_QUERY; // The driver's reason code when ray_query is false.
		bool cpu_device = false; // get_device_type() == DEVICE_TYPE_CPU. Only the rule checks it.
		bool ray_query_hw = false; // SUPPORTS_RAY_QUERY_HARDWARE: driver knowledge only.
		// GodotNext: mac_hwrt_policy (#131). Metal backend flag and highest MTL::GPUFamily
		// (1007=Apple7, 1008=Apple8, 1009=Apple9, ...; 0 on non-Metal drivers).
		bool is_metal = false;
		uint32_t metal_gpu_family = 0;
		// #36 feeds selftest_passed and fault_latched. The AS budget stays a pass until #39.
		bool selftest_passed = true;
		bool fault_latched = false;
		bool as_memory_ok = true;
	};

	struct TierResult {
		Tier tier = TIER_DISABLED;
		TierReason reason = TIER_REASON_NONE;
		bool warn_force = false; // Force was requested on a device without ray query.
		bool swrt_reduced = false; // Global-SDF levels were dropped. The HWRT reason stays.
		// GodotNext: mac_hwrt_policy (#131). True when HWRT runs on Metal/Mac: displayed as
		// "HWRT (EXPERIMENTAL)" in the overlay and one-line log (label only, not reason).
		bool experimental_hwrt = false;

		bool operator==(const TierResult &p_other) const { return tier == p_other.tier && reason == p_other.reason && warn_force == p_other.warn_force && swrt_reduced == p_other.swrt_reduced && experimental_hwrt == p_other.experimental_hwrt; }
		bool operator!=(const TierResult &p_other) const { return !(*this == p_other); }
	};

	// The frame block's fixed slots, in plan §6.1 step 5 order. Each slot opens one RD timestamp
	// named for its §2.1 line (Q11). Lines 1a/1b and 2a/2b have separate slots for G1-3.
	enum PassSlot {
		PASS_SLOT_BEGIN, // "> NextGI"
		PASS_SLOT_SRC_CAPTURE, // 2a
		PASS_SLOT_AS_UPDATES, // 1a
		PASS_SLOT_AS_BUILDS, // 1b
		PASS_SLOT_SRC_RELIGHT, // 2b
		PASS_SLOT_WRC_UPDATE, // 3
		PASS_SLOT_SCREEN_TRACES, // 4
		PASS_SLOT_DIFFUSE_GATHER, // 5
		PASS_SLOT_REFLECTION_TRACES, // 6
		PASS_SLOT_INTEGRATION, // 7
		PASS_SLOT_DENOISE, // 8
		PASS_SLOT_END, // "< NextGI"
		PASS_SLOT_MAX,
	};

	struct PassSlotInfo {
		const char *name; // The RD timestamp and the debug label.
		const char *line; // The §2.1 line; empty for the two block markers.
	};

	// The name-to-line table, in emission order. The timing runner maps timestamp names to §2.1
	// lines with it and keeps line 1b out of the steady-state p95 (Q11).
	static const PassSlotInfo PASS_SLOTS[PASS_SLOT_MAX];
	// GodotNext: pu_dlss_rr (#206). Under DLSS-RR bypass, line 8 (PASS_SLOT_DENOISE) emits ZERO
	// timestamps while line 7 (PASS_SLOT_INTEGRATION) and all other slots stay active.
	static bool should_emit_pass_slot(PassSlot p_slot, bool p_rr_bypassed) {
		return !(p_rr_bypassed && p_slot == PASS_SLOT_DENOISE);
	}

	// Startup self-test (#36). 48 hits, each at least 1e-3 in barycentric distance from every
	// edge and with a distinct t, then 16 misses. One triangle, one instance, hit_sbt_range 0.
	static constexpr int HWRT_SELFTEST_RAY_COUNT = 64;
	static constexpr int HWRT_SELFTEST_HIT_COUNT = 48;
	static constexpr int HWRT_SELFTEST_MISS_COUNT = 16;
	static constexpr double HWRT_SELFTEST_REL_T = 1e-5;
	static constexpr double HWRT_SELFTEST_ABS_BARY = 1e-5;
	static constexpr double HWRT_SELFTEST_MIN_EDGE = 1e-3;

	// std430 layout of the self-test ray: origin.xyz, tmin, dir.xyz, tmax. 32 bytes.
	struct HWRTSelfTestRay {
		float origin_x = 0.0f;
		float origin_y = 0.0f;
		float origin_z = 0.0f;
		float tmin = 0.0f;
		float dir_x = 0.0f;
		float dir_y = 0.0f;
		float dir_z = 0.0f;
		float tmax = 0.0f;
	};

	// std430 layout of NextGIRayResult. 32 bytes.
	struct HWRTSelfTestRecord {
		float t = 0.0f;
		uint32_t custom_index = 0;
		uint32_t geometry_index = 0;
		uint32_t primitive = 0;
		float bary_u = 0.0f;
		float bary_v = 0.0f;
		uint32_t front_face = 0;
		uint32_t hit = 0;
	};

	struct HWRTFaultFile {
		bool valid = false;
		String driver_key;
		int64_t time = 0;
	};

	struct HWRTFaultLatch {
		bool latched = false;
		bool file_present = false;
	};

	// Captured when the callback is registered. The callback only writes this file.
	struct HWRTFaultCallbackState {
		String path;
		String driver_key;
	};

	static void fill_hwrt_selftest(HWRTSelfTestRay (&r_rays)[HWRT_SELFTEST_RAY_COUNT], HWRTSelfTestRecord (&r_expected)[HWRT_SELFTEST_RAY_COUNT]);
	// IDs exact, t within HWRT_SELFTEST_REL_T relative, barycentrics within HWRT_SELFTEST_ABS_BARY.
	// p_corrupt_expected_t adds 1 to the first expected t (GODOTNEXT_NEXTGI_SELFTEST_CORRUPT).
	static bool hwrt_selftest_records_match(const HWRTSelfTestRecord *p_got, const HWRTSelfTestRecord *p_expected, int p_count, bool p_corrupt_expected_t, String *r_reason = nullptr);
	static String hwrt_fault_file_path();
	static bool write_hwrt_fault_file(const String &p_path, const String &p_driver_key, int64_t p_time);
	static HWRTFaultFile read_hwrt_fault_file(const String &p_path);
	static void remove_hwrt_fault_file(const String &p_path);
	// Same key and not Force latches. A different key deletes the file. Force keeps the file and does not latch.
	static HWRTFaultLatch resolve_hwrt_fault_latch(const String &p_path, const String &p_driver_key, HardwareRayTracing p_setting);
	static void hwrt_device_lost_callback(void *p_userdata);

private:
	static NextGI *singleton;

	TierInputs inputs;
	TierResult result;
	Quality quality_setting = QUALITY_AUTO;
	bool reported = false;
	TierResult reported_result;
	int ray_query_shaders_initialized = 0;
	bool shadow_batch_open = false;
	// GodotNext: hwrt_safety_net
	bool selftest_report_time = false;
	uint64_t selftest_usec = 0;
	uint64_t selftest_trace_usec = 0; // GodotNext: auto_quality_trace (#260)
	int hwrt_frame_index = 0;
	bool fault_callback_registered = false;
	HWRTFaultCallbackState fault_callback_state;

	void _report(const String &p_line, const TierResult &p_result) const;
	void _clear_gi_buffers(RenderSceneBuffersRD *p_render_buffers) const;
	// #60 / #316: clear reflection and/or specular hit targets only when their writer did not run.
	void _clear_gi_reflection(RenderSceneBuffersRD *p_render_buffers, bool p_clear_reflection = true, bool p_clear_hit = true) const;
	bool _should_run_voxel_lighting() const;
	void _apply_safety_net(TierInputs &r_inputs);
	static bool _deny_ray_query(); // GodotNext: ps_swrt_trace (#186, #188)
	void _select_swrt_auto_quality();
	void _append_swrt_info(Dictionary &r_info) const;
	void _sync_device_lost_callback();
	void _unregister_device_lost_callback();
	void _maybe_simulate_device_lost();
	bool _run_hwrt_selftest(RenderingDevice *p_device, uint64_t &r_usec, uint64_t &r_trace_usec);

	// GodotNext: nextgi_rt_scene
	NextGIRTScene *rt_scene = nullptr;
	void _ensure_rt_scene();

	// GodotNext: nextgi_src_cards
	// The SRC card sets and material atlas (next_gi_src.h), created by the first frame block.
	NextGISRC *src = nullptr;
	void _capture_src_cards(RenderDataRD *p_render_data);

	// GodotNext: nextgi_hit_groups (#130). The material hit groups and the RT-arena attribute stream, only while
	// a consumer asks for them (NextGIHitConsumer bits); the check is debug/hit_material_check's consumer.
	NextGIHitMaterials *hit_materials = nullptr;
	uint32_t hit_consumers = 0;
	int hit_availability = 2; // NextGIHitAvailability of the last frame block; NEXTGI_HIT_NOT_HWRT before the first.
	bool hit_init_failed = false; // NextGIHitMaterials failed to initialize; cleared when no consumer is left.
	// GodotNext: nextgi_hwrt_mode (#286). NextGIHitMode of hardware_ray_tracing_mode, read by init(), and the mode
	// the live hit_materials were made for. 0 is Full.
	int hit_mode = 0;
	int hit_materials_mode = 0;
	bool hit_materials_world_cache = false;
	uint64_t hit_materials_freed_frame = UINT64_MAX; // GodotNext: path_tracer (#167). nextgi_hit_tables_releasing().
	void _update_hit_materials(bool p_hwrt_frame, uint64_t p_frame);
	void _free_hit_materials();
	bool _wants_shadow_streams() const; // GodotNext: nextgi_shadow_policy (#145)
	uint64_t hit_materials_created = 0; // GodotNext: nextgi_shadow_policy (#145). NextGIHitMaterials made so far.

	// GodotNext: nextgi_world_cache (#294). Runtime world-space lighting cache (off by default, read at startup).
	String device_api_name;
	bool world_cache_requested = false;
	NextGIWorldCache *world_cache = nullptr;
	uint32_t world_cache_logged_reasons = 0;
	bool world_cache_replaces_src = false;
	bool world_cache_last_active = false;
	int world_cache_last_reason = 0;
	void _free_world_cache();
	void _free_src_and_relight();
	void _update_world_cache(RenderDataRD *p_render_data, const RID *p_normal_roughness_slices);
	void _log_world_cache_fallback(int p_reason);

	// GodotNext: nextgi_shadow_policy (#145). GM-4's caster-mask matrix, only while debug/shadow_ray_check is on.
	NextGIShadowCheck *shadow_check = nullptr;
	void _free_shadow_check();
	void _release_unused_hit_materials();

	// GodotNext: rt_shadows (#141, plan §21.3 contract M9). Standalone HWRT ray-traced shadows, created lazily.
	NextGIRTShadows *rt_shadows = nullptr;

	// GodotNext: nextgi_src_relight
	NextGIRelight *relight = nullptr;
	void _relight_src(RenderDataRD *p_render_data);

	// GodotNext: ps_voxel_lighting (#188)
	NextGIVoxelLighting *voxel_lighting = nullptr;
	uint64_t voxel_lighting_frame = UINT64_MAX;
	// Frame-block slot the update last ran in. "none" until it runs inside a slot.
	String voxel_lighting_slot = "none";

	// GodotNext: nextgi_frame_tier (#186). The tier is fixed for a render frame: begin_frame()
	// applies a budget change noted by an earlier frame and drops the previous tier's state.
	uint64_t frame_tier_frame = UINT64_MAX;
	bool frame_tier_valid = false;
	Tier frame_tier = TIER_DISABLED;
	uint32_t frame_tier_changes = 0;
	// Frame-block runs that ended on another tier than their frame began on (a check tripwire).
	uint32_t mid_frame_tier_changes = 0;
	bool budget_pending = false;
	uint64_t budget_frame = 0;
	TierInputs pending_inputs;
	uint64_t ray_query_versions_at_tier = 0;
	// The frame-block slot being recorded, for the software tracer's slot report.
	int active_slot = -1;

	// GodotNext: ps_swrt_trace (#186). Runs beside voxel lighting on the software tier.
	NextGISWRTTrace *swrt_trace = nullptr;
	// GodotNext: ps_lumen_lite (#183)
	NextGIIrradianceField *irradiance_field = nullptr;
	// Dispatches recorded in the current frame, counted where each one is recorded.
	uint32_t gather_dispatches = 0;
	uint32_t reflection_dispatches = 0;
	uint32_t lite_probe_traces = 0;
	uint64_t dispatch_frame = UINT64_MAX;
	void _begin_dispatch_frame();
	// GodotNext: ps_tier_rule (#187).
	bool swrt_reduced = false;
	bool swrt_reduced_logged = false;
	bool restart_toggle_warned = false;
	// A runtime hardware_ray_tracing request held while keep_when_hwrt is false. The tier keeps
	// its mode until the next start, which reads the project setting.
	bool hwrt_setting_pending = false;
	HardwareRayTracing pending_hwrt_setting = HARDWARE_RAY_TRACING_AUTO;
	// GodotNext: ps_swrt_trace (#186, #188). debug/deny_ray_query as init() read it. The setting
	// needs a restart (MeshStorage chose the RT arena from it at startup), so the runtime switch
	// keeps this value.
	bool deny_ray_query = false;

	// GodotNext: nextgi_gather
	NextGIGather *gather = nullptr;
	NextGIFrontLayer *front_layer = nullptr;
	NextGIReference *reference = nullptr;
	// GodotNext: path_tracer (#167). The product path tracer, and the last frame a view asked for it (the hit groups
	// run for it on the next frames).
	PathTracer *path_tracer = nullptr;
	uint64_t path_tracer_request_frame = UINT64_MAX;
	void _render_path_tracer(RenderDataRD *p_render_data, bool p_hwrt_frame);
	// GodotNext: nextgi_hit_lighting (#129). Sorted-deferred hit lighting for reflections (lazily created).
	NextGIHitLighting *hit_lighting = nullptr;
	uint64_t hit_lighting_request_frame = UINT64_MAX;
	bool hit_lighting_unsupported_logged = false;
	bool hit_lighting_last_active = false;
	bool hit_lighting_last_fallback = false;
	bool hit_lighting_translucent_active = false;
	int hit_lighting_last_requested = 0;
	int hit_lighting_last_effective = 0;
	// GodotNext: nextgi_hit_lighting_gi (#128). Epic-only hit lighting for diffuse screen-probe GI.
	bool hit_lighting_gi_last_active = false;
	const char *hit_lighting_gi_last_reason = "OFF";
	void _free_hit_lighting();
	uint32_t rough_reflection_mip_count = 1;
	void _gather(RenderDataRD *p_render_data);
	void _settings_changed();
	void _integrate(RenderDataRD *p_render_data, bool p_clear_ambient_if_skipped = false);

public:
	static NextGI *get_singleton() { return singleton; }

	// GodotNext: nextgi_quality_presets (#55). One table holds every per-preset value.
	struct QualityParams {
		uint32_t diffuse_rays_per_probe = 16;
		uint32_t reflection_divisor = 2;
		float max_trace_roughness = 0.4f;
		uint32_t relight_texels = 256 * 1024;
		uint32_t relight_shadow_rays = 256 * 1024;
		uint32_t src_radiance_mib = 64;
		uint32_t src_material_mib = 128;
		// Report-only line budgets, lines 1a, 2a, 2b, 3, 4, 5, 6, 7, 8 (µs).
		uint32_t ada_lines_us[9] = {};
		uint32_t apple_lines_us[9] = {};
	};
	static const QualityParams QUALITY_PARAMS[QUALITY_MAX];
	static const QualityParams &get_quality_params(Quality p_quality);
	// GodotNext: nextgi_reflection_behaviours (#132). The Environment value is
	// a cap: the quality preset keeps its per-tier value, and a lower
	// Environment value refines it further.
	static float nextgi_effective_max_roughness(float p_quality, float p_environment) {
		return CLAMP(MIN(p_quality, p_environment), 0.0f, 1.0f);
	}
	static float nextgi_roughness_to_lod(float p_roughness) {
		const float roughness = CLAMP(p_roughness, 0.0f, 1.0f);
		return roughness * roughness * 6.0f;
	}
	static uint32_t nextgi_quality_total_us(Quality p_quality, bool p_apple);
	Quality get_quality_setting() const { return quality_setting; }
	static Quality nextgi_auto_quality_from_usec(uint64_t p_usec);
	// GodotNext: auto_quality_trace (#260). The HWRT Auto benchmark: the self-test's warm second
	// dispatch (trace and readback only) when it ran, else the whole self-test as before.
	static uint64_t nextgi_auto_benchmark_usec(uint64_t p_selftest_usec, uint64_t p_trace_usec) { return p_trace_usec > 0 ? p_trace_usec : p_selftest_usec; }
	// GodotNext: nextgi_bake_swrt (#261). The startup self-test's one variant, shared with the
	// shader baker's bake-only instance.
	static Vector<String> get_selftest_variant_defines() { return Vector<String>({ "" }); }
	// GodotNext: ps_tier_rule (#187). Under 16 compute units, Medium. Unknown devices pass 16.
	// Video memory under 4 GiB with no reported unit count passes 8.
	static constexpr uint32_t SWRT_BASE_LEVELS = 6;
	static constexpr uint32_t SWRT_MIN_LEVELS = 3;
	static constexpr uint32_t SWRT_AUTO_COMPUTE_UNITS = 16;
	static constexpr uint64_t SWRT_AUTO_MEMORY_FLOOR = 4ull * 1024ull * 1024ull * 1024ull;
	// GodotNext: auto_quality_wrc (#259). High at this WRC-update benchmark or faster: the same
	// 26.2 rays/us bar as the earlier 2048-probe x 64-ray kernel's 5 ms, for 512 probes x 64 rays.
	static constexpr uint64_t SWRT_AUTO_HIGH_USEC = 1250;
	// The runtime switch applies on the next evaluation, which is inside this many frames.
	static constexpr int RUNTIME_TOGGLE_MAX_FRAMES = 2;
	struct SWRTLevelBudget {
		uint32_t levels = SWRT_BASE_LEVELS;
		bool reduced = false;
	};
	static SWRTLevelBudget resolve_swrt_levels(uint32_t p_requested, uint64_t p_bytes_per_level, uint64_t p_pool_bytes);
	static uint32_t swrt_compute_unit_class(uint32_t p_reported_units, uint64_t p_video_memory_bytes);
	static Quality swrt_auto_quality(uint64_t p_usec, uint32_t p_compute_units);
	static String format_swrt_auto_reason(uint64_t p_usec, uint32_t p_compute_units, Quality p_quality);
	// rendering/global_illumination/mesh_sdf/keep_when_hwrt (default true). While it is true the
	// EXPERIMENTAL runtime HWRT/SWRT switch applies; otherwise a request waits for a restart.
	static bool keep_when_hwrt();
	void note_swrt_reduced(uint32_t p_levels);
	// #55 cut item 2: when Epic is cut it resolves to High.
	static bool nextgi_epic_cut() { return false; }

	// GodotNext: nextgi_multiview (#58). One anchor per scenario, chosen with hysteresis so the
	// TLAS center never flips between frames. Pure helpers, so doctests need no device.
	struct ViewAnchorCandidate {
		bool valid = false;
		bool screen_attached = false;
		bool editor_hint = false;
		uint64_t area = 0;
		uint32_t order = 0;
	};
	static int nextgi_multiview_choose_anchor(const ViewAnchorCandidate *p_views, uint32_t p_count, int p_previous);
	static bool nextgi_multiview_should_run_scenario(uint64_t p_last_frame, uint64_t p_frame);
	static String nextgi_multiview_pass_name(const String &p_name, uint32_t p_view, bool p_multiview);

	// The §3.1 rule. Pure, so doctests need no device. The first failing check wins:
	// !forward_plus -> UNSUPPORTED_RENDERER; !project_enabled -> DISABLED; Off -> SETTING_OFF;
	// !ray_query -> the driver's reason (warn_force under Force); unless Force, cpu_device -> CPU_DEVICE,
	// then !ray_query_hw -> NOT_HW_ACCELERATED; !selftest_passed -> SELFTEST_FAILED;
	// fault_latched without Force -> HWRT_FAULTED; !as_memory_ok -> AS_MEMORY; else HWRT.
	static TierResult evaluate_tier(const TierInputs &p_inputs);

	// Fills the device side of the inputs from a RenderingDevice (which may have mocked features)
	// plus the driver's API name and device type.
	// Metal (#48) reports its reason and SUPPORTS_RAY_QUERY_HARDWARE. Until #22, other drivers still
	// take the reason from the API name (D3D12 -> D3D12_NO_DXR, else NO_RAY_QUERY) and every ray-query
	// device counts as hardware accelerated.
	static void collect_device_inputs(const RenderingDevice *p_device, const String &p_api_name, RenderingDeviceEnums::DeviceType p_device_type, TierInputs &r_inputs);
	// GodotNext: d3d12_dxr (#118). The driver half of collect_device_inputs(): what a driver reports
	// through SUPPORTS_RAY_QUERY, SUPPORTS_RAY_QUERY_HARDWARE and get_ray_query_unsupported_reason().
	static void apply_driver_ray_query(bool p_ray_query, bool p_ray_query_hw, RenderingDeviceCommons::RayQueryUnsupportedReason p_reason, TierInputs &r_inputs);
	// GodotNext: ps_swrt_trace (#186, #188). debug/deny_ray_query: the inputs of a device without
	// ray query (NO_RAY_QUERY). Applied after collect_device_inputs() and before the startup
	// self-test, which then never runs.
	static void apply_ray_query_denial(TierInputs &r_inputs, bool p_deny);

	// Auto resolves to High until the startup microbenchmark lands (#55).
	static Quality resolve_quality(Quality p_setting);
	Quality get_resolved_quality() const { return resolve_quality(quality_setting); }

	static String get_tier_name(Tier p_tier);
	// GodotNext: mac_hwrt_policy (#131). "HWRT (EXPERIMENTAL)" on Metal/Mac HWRT; else get_tier_name(p_result.tier).
	static String get_tier_display_name(const TierResult &p_result);
	static String get_reason_name(TierReason p_reason);
	static String get_quality_name(Quality p_quality);
	// The one printed line, e.g. "NextGI: tier=SWRT reason=D3D12_NO_DXR quality=HIGH (auto selection pending)".
	static String format_tier_line(const TierResult &p_result, Quality p_quality_setting);
	// Prints that line. Appends " selftest=<ms>ms" when this selection ran the startup self-test.
	void log_tier_selection(const String &p_line);

	// The startup self-test source, built the way ShaderRD would. The only ray-query ShaderRD
	// that is created before the HWRT decision, and it is freed again before the decision returns.
	static String build_hwrt_selftest_source();

	// Reads the nextgi/* project settings and the device, then evaluates and reports the tier.
	void init(bool p_forward_plus);
	// Re-evaluates the tier with a new hardware_ray_tracing value (0 Auto, 1 Off, 2 Force).
	void set_hardware_ray_tracing(int p_mode);

	// Stores the inputs and evaluates the tier. Returns true and sets r_line when a line is due:
	// NextGI is enabled in the project and the result differs from the last one reported.
	bool update_tier(const TierInputs &p_inputs, Quality p_quality_setting, String &r_line);

	const TierInputs &get_tier_inputs() const { return inputs; }
	TierResult get_tier_result() const { return result; }
	// Every ray-query ShaderRD checks this before it initializes, and creates its versions with
	// version_create(false) (non-embedded). The shader baker filter and export check are #40.
	bool can_initialize_ray_query_shaders() const { return result.tier == TIER_HWRT; }
	// Counts ray-query ShaderRD versions created under the HWRT tier, for nextgi_get_tier_info().
	void notify_ray_query_shader_initialized();
	int get_ray_query_shaders_initialized() const { return ray_query_shaders_initialized; }
	// HWRT or SWRT (#187): Environments with nextgi_enabled run NextGI and not SDFGI (§21.2 L1).
	bool is_active() const { return result.tier == TIER_HWRT || result.tier == TIER_SOFTWARE; }
	// {tier, reason, quality, ray_query_shaders_initialized}, the names as in the printed line.
	Dictionary get_tier_info() const;

	// GodotNext: nextgi_user_surface
	// {tier, reason, quality, quality_reason, driver}. reason is only a §6.3 tier reason.
	Dictionary get_status() const;
	// Counters whose producer has not merged are 0. TLAS instances come from the RT scene.
	Dictionary get_counters() const;

	// GodotNext: ps_voxel_lighting (#188, #316). Line 2b, after the SRC relight; skipped on HWRT unless debug-enabled.
	struct ClearDecision {
		bool clear_reflection = true;
		bool clear_specular_hit = true;
		bool clear_ambient = true;
	};
	static ClearDecision decide_gi_clears(bool p_gather_dispatched, bool p_reflection_dispatched, bool p_normal_roughness_valid, bool p_reflections_only) {
		ClearDecision d;
		d.clear_specular_hit = !p_reflection_dispatched;
		d.clear_reflection = !(p_reflection_dispatched && p_normal_roughness_valid);
		d.clear_ambient = !p_reflections_only && !p_gather_dispatched;
		return d;
	}
	static bool should_update_voxel_lighting(Tier p_tier, bool p_debug_on_hwrt, bool p_debug_readback) {
		return p_tier == TIER_SOFTWARE || (p_tier == TIER_HWRT && (p_debug_on_hwrt || p_debug_readback));
	}
	void update_voxel_lighting(RenderDataRD *p_render_data);

	// GodotNext: nextgi_frame_tier (#186). Runs once per render frame number before the first NextGI
	// consumer of the frame (idempotent): a budget change noted on an earlier frame is applied, and
	// a tier change drops the voxel volume and the software tracer and resets the since-tier census.
	void begin_frame(uint64_t p_frame);
	// The AS-builds slot reports the AS memory budget here. A change is applied by the first
	// begin_frame() of a later frame, so the tier never changes inside a frame.
	void note_as_memory_budget(bool p_ok, uint64_t p_frame);
	bool is_budget_change_pending() const { return budget_pending; }
	// Tier changes begin_frame() has handled (the first frame counts as one).
	uint32_t get_frame_tier_changes() const { return frame_tier_changes; }
	uint32_t get_mid_frame_tier_changes() const { return mid_frame_tier_changes; }
	// Ray-query ShaderRD versions created since begin_frame() last saw a tier change.
	uint64_t get_ray_query_versions_since_tier() const;
	// The frame-block slot being recorded ("none" outside the slot loop).
	String get_active_slot_name() const;

	enum DebugViewId {
		DEBUG_VIEW_TIER,
		DEBUG_VIEW_TLAS_HEAT,
		DEBUG_VIEW_BLAS_COST,
		DEBUG_VIEW_HIT_INSTANCE,
		DEBUG_VIEW_RT_PROXY,
		DEBUG_VIEW_SRC_CARDS,
		DEBUG_VIEW_WRC_PROBES,
		DEBUG_VIEW_CARD_COVERAGE,
		DEBUG_VIEW_SCREEN_PROBES,
		DEBUG_VIEW_FALLBACK_REASONS,
		DEBUG_VIEW_DENOISE_RAW,
		DEBUG_VIEW_DENOISE_VARIANCE,
		DEBUG_VIEW_DENOISE_HISTORY,
		DEBUG_VIEW_DENOISE_REJECTED,
		DEBUG_VIEW_DENOISE_DENOISED,
		DEBUG_VIEW_REFLECTION,
		DEBUG_VIEW_SPECULAR_HIT,
		DEBUG_VIEW_SPECULAR_RAW,
		DEBUG_VIEW_SPECULAR_VARIANCE,
		DEBUG_VIEW_SPECULAR_HISTORY,
		DEBUG_VIEW_SPECULAR_REJECTED,
		DEBUG_VIEW_SPECULAR_DENOISED,
		DEBUG_VIEW_LITE_PROBES,
		DEBUG_VIEW_WORLD_CACHE,
		DEBUG_VIEW_MAX,
	};

	struct DebugView {
		Color tint;
		String label;
		bool has_data = false;
	};

	static Quality auto_quality;
	static String auto_reason;
	DebugViewId active_debug_view = DEBUG_VIEW_MAX;
	// GodotNext: nextgi_multiview (#58). Scenario passes run once per scenario per frame.
	uint64_t scenario_frame = UINT64_MAX;
	uint32_t view_ordinal = 0;
	// GodotNext: nextgi_src_page_levels (#247). This frame's NextGI view cameras so far, and the
	// previous frame's, which the SRC pages are prioritized for.
	LocalVector<Vector3> view_cameras;
	LocalVector<Vector3> previous_view_cameras;

	static Color debug_tint_hwrt() { return Color(0.15, 0.72, 0.28); }
	static Color debug_tint_fallback() { return Color(0.90, 0.55, 0.08); }
	static Color debug_tint_no_data() { return Color(0.25, 0.28, 0.35); }

	// Maps a ViewportDebugDraw value. DEBUG_VIEW_MAX means it is not a NextGI view.
	static DebugViewId debug_view_from_viewport(int p_viewport_debug_draw);
	// #53 denoise views: the renderer publishes the active view each frame so the gather only
	// allocates and writes the debug images while one of them is on screen.
	void set_active_debug_view(DebugViewId p_view) { active_debug_view = p_view; }
	DebugViewId get_active_debug_view() const { return active_debug_view; }
	// Texture for DEBUG_VIEW_DENOISE_RAW/VARIANCE/HISTORY/REJECTED, or an invalid RID.
	RID get_denoise_debug_texture(DebugViewId p_view) const;
	RID get_lite_debug_texture(RenderSceneBuffersRD *p_render_buffers) const;
	NextGIIrradianceField *ensure_irradiance_field();
	// GodotNext: ps_lumen_lite (#183). Called next to the compute_list_dispatch they count.
	void note_gather_dispatch();
	void note_reflection_dispatch();
	void note_lite_probe_traces(uint32_t p_count);
	// #60 hit-distance debug view (log-scaled), or an invalid RID.
	RID get_specular_debug_texture() const;
	// #54 specular filter debug views: 15 raw, 16 variance, 17 history, 18 rejected, 19 denoised.
	RID get_specular_filter_debug_texture(DebugViewId p_view) const;
	// Tier view uses the green or amber tint. Every other view is a "no data" tint until its producer merges.
	static DebugView resolve_debug_view(DebugViewId p_view, const TierResult &p_result);
	static bool is_tier_reason_name(const String &p_name);
	static Vector<String> get_instance_fallback_reason_names();

	// Whether a view runs the frame block (plan §6.1, §21.2.4): an active tier (HWRT or SWRT), an
	// Environment with nextgi_enabled, and neither a reflection-probe render nor the unshaded
	// debug draw. Such a view forces the depth + normal-roughness prepass. VoxelGI still
	// runs through GI::process_gi when reflections-only mode supplies the diffuse lighting.
	// GodotNext: nextgi_xr_off (#255). Multiview (XR) views stay outside the block on both tiers, as
	// UE's Lumen does not support VR (§21.2.6): the traces bind one depth and one normal-roughness
	// layer. They render with the non-NextGI ambient instead.
	static bool view_uses_frame_block(Tier p_tier, bool p_reflection_probe, bool p_environment_enabled, bool p_unshaded, uint32_t p_view_count);
	// Whether a view is a NextGI view that the multiview rule above keeps out of the block, for
	// the xr_views_skipped count in the tier info.
	static bool view_skipped_for_multiview(Tier p_tier, bool p_reflection_probe, bool p_environment_enabled, uint32_t p_view_count);
	static void note_multiview_view_skipped();

	// RB_TEX_AMBIENT and RB_TEX_REFLECTION have the size GI::process_gi allocates: the internal
	// size, halved per axis under gi/use_half_resolution.
	static Size2i get_gi_buffer_size(const Size2i &p_internal_size, bool p_half_resolution);
	// process_gi's usage bits plus CAN_COPY_TO, which texture_clear needs.
	static uint32_t get_gi_buffer_usage_bits();
	// True when the GI buffers must be dropped: the half-resolution mode changed (as in process_gi),
	// or existing buffers lack the usage bits NextGI needs (process_gi created them).
	static bool gi_buffers_need_reset(bool p_has_buffers, uint32_t p_usage_bits, bool p_using_half_size, bool p_half_resolution);
	// Mirrors the buffer setup of GI::process_gi with get_gi_buffer_usage_bits.
	void ensure_gi_buffers(RenderSceneBuffersRD *p_render_buffers, bool p_half_resolution);
	// GodotNext: nextgi_reflect_divisor (#274). (Re)creates RB_TEX_SPECULAR_HIT at the specular trace
	// size, cleared to the miss value; the view's NextGIGather calls it when it sizes the trace (the
	// front layer's gather writes its own target, #276).
	static void ensure_specular_hit_buffer(RenderSceneBuffersRD *p_render_buffers, const Size2i &p_trace_size);
	// GodotNext: nextgi_near_visibility. (Re)creates RB_TEX_NEAR_VISIBILITY at RB_TEX_AMBIENT's size, cleared to 1
	// (open). The view's NextGIGather calls it and writes the texture when it integrates.
	static void ensure_near_visibility_buffer(RenderSceneBuffersRD *p_render_buffers);
	static constexpr RenderingDeviceCommons::DataFormat get_near_visibility_format() { return RenderingDeviceCommons::DATA_FORMAT_R8_UNORM; }
	// Whether the opaque pass multiplies NextGI's ambient by the near visibility: only when the gather's integration
	// wrote both. Lumen Lite and the reflections-only mode have no integration.
	static bool view_uses_near_visibility(bool p_nextgi_view, bool p_lumen_lite, bool p_reflections_only, bool p_has_texture) {
		return p_nextgi_view && !p_lumen_lite && !p_reflections_only && p_has_texture;
	}
	// #60 / #206: the specular first-hit distance (R16F, 65504 on a miss), for the RR guides.
	// GodotNext: nextgi_reflect_divisor (#274). It has the trace size,
	// nextgi_reflect_trace_size(internal size, reflection_divisor), not the view's. Under Lite it is
	// an empty RID: no specular trace runs there.
	RID get_specular_hit_distance(RenderSceneBuffersRD *p_render_buffers, int p_view) const;

	// _render_shadow_begin and _render_shadow_end bracket a shadow batch, which fills
	// RENDER_LIST_SECONDARY. The frame block never runs inside one.
	void notify_shadow_batch_begin() { shadow_batch_open = true; }
	void notify_shadow_batch_end() { shadow_batch_open = false; }
	bool is_shadow_batch_open() const { return shadow_batch_open; }

	// The frame block, run right after _render_shadow_end in _pre_opaque_render for views where
	// view_uses_frame_block holds. It writes RB_TEX_AMBIENT and RB_TEX_REFLECTION and emits every
	// PASS_SLOTS timestamp, empty slots included. Until the gather lands both buffers are cleared to
	// (0, 0, 0, 0), so the opaque pass keeps its own ambient and specular through the buffer alpha.
	// When p_defer_compact is true (standalone RT shadows trace later in _pre_opaque_render), the
	// caller calls compact_after_traces() once RT shadow tracing completes.
	void render_frame(RenderDataRD *p_render_data, const RID *p_normal_roughness_slices, bool p_half_resolution, bool p_defer_compact = false);
	// GodotNext: rt_shadows (#141, plan §21.3 contract M9).
	// Ensures the HWRT TLAS + dirty BLAS + material hit groups are up to date for views that run
	// standalone ray-traced shadows without Environment.nextgi_enabled.
	void prepare_rt_scene_for_shadows(RenderDataRD *p_render_data);
	void compact_after_traces();
	NextGIRTShadows *ensure_rt_shadows();
	NextGIRTShadows *get_rt_shadows() const { return rt_shadows; }
	// GodotNext: ps_swrt_trace (#186). The software tier's tracer (SOFTWARE only), and the voxel
	// lighting that shades its global-SDF hits. begin_frame() drops both on a tier change.
	NextGISWRTTrace *get_swrt_trace() const { return swrt_trace; }
	NextGIVoxelLighting *get_voxel_lighting() const { return voxel_lighting; }
	// Writes the reference mean into the HDR color when reference_mode is on.
	void composite_reference(RID p_color);
	// GodotNext: path_tracer (#167). Writes the view's path-traced mean into the HDR color, before the reference
	// composite and tonemapping. p_frame_block is whether this view ran the NextGI frame block (the path tracer
	// traces its TLAS there); a view that asks for path tracing without it is marked NO_NEXTGI.
	void composite_path_tracer(RenderSceneBuffersRD *p_render_buffers, RID p_color, bool p_frame_block);
	PathTracer *get_path_tracer() const { return path_tracer; }

	// GodotNext: nextgi_rt_scene
	NextGIRTScene *get_rt_scene() const { return rt_scene; }
	// GodotNext: nextgi_hit_groups (#130). A consumer of the material hit groups (NextGIHitConsumer bit): hit
	// lighting (#129) while ray_lighting_mode is not surface_cache, translucency and far-field consumers. The
	// attribute stream and the hit groups exist only while some consumer is set; the next frame block applies a
	// change.
	void set_hit_consumer(uint32_t p_consumer, bool p_enabled);
	uint32_t get_hit_consumers() const;
	// GodotNext: nextgi_hwrt_mode (#286). rendering/global_illumination/nextgi/hardware_ray_tracing_mode on this
	// platform (its feature-tag overrides apply), as a NextGIHitMode; Full where the setting does not exist.
	static int read_hardware_ray_tracing_mode();
	// The mode init() read: it holds until the next start.
	int get_hardware_ray_tracing_mode() const { return hit_mode; }
	// Why the material hit groups do or do not run for one consumer (NextGIHitConsumer bit), as tier info's
	// hit_groups_by_consumer reports it (nextgi_hit_consumer_availability()): the mode first; then, while the
	// consumer asks, what the last frame block found, so AVAILABLE means get_hit_materials() holds the groups
	// (trace on frames where its has_current_records() is true); while it does not ask, what it would get.
	int get_hit_availability_for(uint32_t p_consumer) const;
	NextGIHitMaterials *get_hit_materials() const { return hit_materials; }
	// GodotNext: nextgi_hit_lighting (#129, #128). Ray Lighting Mode and hit lighting for reflections / GI.
	static int read_ray_lighting_mode();
	static uint32_t read_max_reflection_bounces();
	static bool read_hit_lighting_gi();
	NextGIHitLightingVerdict evaluate_hit_lighting_for_environment(RID p_environment) const;
	NextGIHitLightingGIVerdict evaluate_hit_lighting_gi_for_environment(RID p_environment) const;
	bool is_hit_lighting_active_for_view(RID p_environment) const;
	bool is_hit_lighting_gi_active_for_view(RID p_environment) const;
	// The WRC shades probe hits without SRC radiance through the hit-lighting pass on this view. It does not say
	// whether the pass can trace this frame (NextGIHitMaterials::can_trace_hit_lighting()).
	bool wants_wrc_hit_lighting(RID p_environment) const;
	bool is_hit_lighting_translucent_enabled() const { return hit_lighting_translucent_active; }
	NextGIHitLighting *ensure_hit_lighting();
	NextGIHitLighting *get_hit_lighting() const { return hit_lighting; }
	// GodotNext: nextgi_world_cache (#294). Off by default, read at startup.
	static bool read_world_cache();
	bool is_world_cache_requested() const { return world_cache_requested; }
	bool is_world_cache_replacing_src() const { return world_cache_replaces_src; }
	bool is_world_cache_active() const;
	NextGIWorldCache *get_world_cache() const { return world_cache; }
	RID get_world_cache_debug_texture() const;
	NextGIWorldCacheVerdict evaluate_world_cache(bool p_require_current_records = false) const;
	void set_front_layer(NextGIFrontLayer *p_front_layer) { front_layer = p_front_layer; }
	bool has_front_layer() const { return front_layer != nullptr; }
	NextGIReference *get_reference() const { return reference; }
	// GodotNext: nextgi_wrc_per_view (#253). The view's own WRC (null before its first update).
	NextGIWRC *get_wrc(RenderSceneBuffersRD *p_render_buffers) const;
	// GodotNext: nextgi_src_page_levels (#247). The cameras SRC page levels and priorities are taken
	// from: this frame's NextGI views so far and the previous frame's. The record pass runs in the
	// frame's first view, so the other views come from the previous frame.
	void get_page_cameras(LocalVector<Vector3> &r_cameras) const;
	NextGIWRC *ensure_wrc(RenderSceneBuffersRD *p_render_buffers);
	// GodotNext: megalights_fog_translucency (#137, plan §21.3 contract M7).
	// Allocate/free the D17 direct-light SH-L1 channel strictly while MegaLights is enabled (0 bytes when off).
	NextGIWRC *ensure_megalights_translucency_direct(RenderSceneBuffersRD *p_render_buffers, const Size2i &p_screen_size);
	void free_megalights_translucency_direct(RenderSceneBuffersRD *p_render_buffers);
	// GodotNext: nextgi_wrc_per_view (#253). The frame block's slots a scenario runs once per frame
	// (AS and SRC work); every other slot, the WRC update included, runs for each view.
	static bool nextgi_is_scenario_slot(int p_slot) { return p_slot == PASS_SLOT_AS_UPDATES || p_slot == PASS_SLOT_AS_BUILDS || p_slot == PASS_SLOT_SRC_CAPTURE || p_slot == PASS_SLOT_SRC_RELIGHT; }

	// GodotNext: nextgi_src_cards
	// The §8.3 Stage-1 card clustering, nextgi_src_cluster_cards (next_gi_src.h). Pure, so doctests
	// need no device. p_positions holds xyz float triples.
	static void cluster_cards(const float *p_positions, uint32_t p_vertex_count, const uint32_t *p_indices, uint32_t p_index_count, NextGICardClusterResult &r_result);
	NextGISRC *get_src() const { return src; }

	// Compile the self-test compute source the way ShaderRD would, without creating
	// a GPU pipeline. Used by the offline toolchain doctest. Does not check ray-query support.
	static String build_toolchain_selftest_source();

	// Without SUPPORTS_RAY_QUERY, returns false and does not construct or initialize the ShaderRD.
	// With ray query but outside the HWRT tier, it does the same and reports the tier or its reason.
	// The report is JSON. On success it includes the SPIR-V version word, pipeline creation and the shader name.
	static bool run_toolchain_selftest(String &r_report);

	void free_far_field();
	void free_src_proxies();

	NextGI();
	~NextGI();
};

} // namespace RendererRD

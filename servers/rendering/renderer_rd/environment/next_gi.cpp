/**************************************************************************/
/*  next_gi.cpp                                                           */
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

#include "next_gi.h"

#include "servers/rendering/renderer_rd/environment/next_gi_reference.h"
// GodotNext: path_tracer (#167)
#include "servers/rendering/renderer_rd/effects/path_tracer.h"
#include "servers/rendering/renderer_rd/environment/next_gi_wrc.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_buffers_rd.h"

// GodotNext: nextgi_rt_scene
#include "core/config/project_settings.h"
#include "core/io/image.h"
#include "core/os/os.h"
#include "core/string/print_string.h"
#include "core/templates/safe_refcount.h"
#include "servers/rendering/renderer_rd/effects/denoiser_bypass.h"
#include "servers/rendering/renderer_rd/effects/ss_effects.h"
#include "servers/rendering/renderer_rd/environment/gi.h"
#include "servers/rendering/renderer_rd/environment/next_gi_far_field.h"
#include "servers/rendering/renderer_rd/environment/next_gi_front_layer.h"
// GodotNext: nextgi_hit_groups (#130), nextgi_hit_lighting (#129), nextgi_world_cache (#294)
#include "servers/rendering/renderer_rd/environment/next_gi_hit_lighting.h"
#include "servers/rendering/renderer_rd/environment/next_gi_hit_materials.h"
#include "servers/rendering/renderer_rd/environment/next_gi_rt_scene.h"
#include "servers/rendering/renderer_rd/environment/next_gi_rt_shadows.h"
#include "servers/rendering/renderer_rd/environment/next_gi_shadow_check.h"
#include "servers/rendering/renderer_rd/environment/next_gi_world_cache.h"
// GodotNext: nextgeo_rt_native (#156)
#include "servers/rendering/renderer_rd/environment/next_gi_rt_native.h"
#include "servers/rendering/renderer_rd/renderer_scene_render_rd.h"
#include "servers/rendering/renderer_rd/shader_rd.h"
#include "servers/rendering/renderer_rd/shaders/environment/nextgi_rq_selftest.glsl.gen.h"
#include "servers/rendering/renderer_rd/storage_rd/mesh_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_buffers_rd.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_server_enums.h"
#include "servers/rendering/rendering_server_globals.h"
// GodotNext: df_shadows (#214).
#include "servers/rendering/storage/virtual_shadow_map_storage.h"

// GodotNext: nextgi_xr_off (#255). XR views that rendered without NextGI.
static SafeNumeric<uint64_t> nextgi_multiview_views_skipped;

// GodotNext: nextgi_src_cards
#include "servers/rendering/renderer_rd/environment/next_gi_gather.h"
#include "servers/rendering/renderer_rd/environment/next_gi_irradiance_field.h"
#include "servers/rendering/renderer_rd/environment/next_gi_relight.h"
#include "servers/rendering/renderer_rd/environment/next_gi_src.h"
#include "servers/rendering/renderer_rd/environment/next_gi_swrt_trace.h"
#include "servers/rendering/renderer_rd/environment/next_gi_voxel_lighting.h"

using namespace RendererRD;

NextGI *NextGI::singleton = nullptr;

// GodotNext: nextgi_quality_presets (#55). Indexed by Quality; AUTO resolves to High first.
const NextGI::QualityParams NextGI::QUALITY_PARAMS[NextGI::QUALITY_MAX] = {
	// QUALITY_AUTO: the resolved preset supplies the values.
	{ 16, 2, 0.4f, 256 * 1024, 256 * 1024, 64, 128, { 140, 60, 140, 100, 140, 300, 240, 160, 320 }, { 350, 150, 350, 250, 350, 750, 600, 400, 800 } },
	// QUALITY_MEDIUM: High x 0.5 except line 1a.
	{ 8, 4, 0.25f, 128 * 1024, 128 * 1024, 64, 128, { 140, 30, 70, 50, 70, 150, 120, 80, 160 }, { 350, 75, 175, 125, 175, 375, 300, 200, 400 } },
	// QUALITY_HIGH.
	{ 16, 2, 0.4f, 256 * 1024, 256 * 1024, 64, 128, { 140, 60, 140, 100, 140, 300, 240, 160, 320 }, { 350, 150, 350, 250, 350, 750, 600, 400, 800 } },
	// QUALITY_EPIC: 2x High; 2a + 2b share the 300/750 us entry.
	{ 64, 1, 0.4f, 512 * 1024, 512 * 1024, 128, 256, { 140, 150, 150, 160, 240, 800, 800, 300, 460 }, { 350, 375, 375, 400, 600, 2000, 2000, 750, 1150 } },
};

const NextGI::QualityParams &NextGI::get_quality_params(Quality p_quality) {
	const Quality resolved = resolve_quality(p_quality);
	return QUALITY_PARAMS[resolved];
}

uint32_t NextGI::nextgi_quality_total_us(Quality p_quality, bool p_apple) {
	const QualityParams &params = get_quality_params(p_quality);
	uint32_t total = 0;
	for (int i = 0; i < 9; i++) {
		total += p_apple ? params.apple_lines_us[i] : params.ada_lines_us[i];
	}
	return total;
}

const NextGI::PassSlotInfo NextGI::PASS_SLOTS[NextGI::PASS_SLOT_MAX] = {
	{ "> NextGI", "" },
	{ "NextGI: SRC capture", "2a" },
	{ "NextGI: AS updates", "1a" },
	{ "NextGI: AS builds", "1b" },
	{ "NextGI: SRC relight", "2b" },
	{ "NextGI: WRC update", "3" },
	{ "NextGI: Screen traces", "4" },
	{ "NextGI: Diffuse gather", "5" },
	{ "NextGI: Reflection traces", "6" },
	{ "NextGI: Integration", "7" },
	{ "NextGI: Denoise", "8" },
	{ "< NextGI", "" },
};

static const char *_nextgi_tier_names[NextGI::TIER_MAX] = {
	"DISABLED",
	"HWRT",
	"SWRT",
	"UNSUPPORTED_RENDERER",
};

static const char *_nextgi_reason_names[NextGI::TIER_REASON_MAX] = {
	"NONE",
	"NO_RAY_QUERY",
	"NOT_HW_ACCELERATED",
	"CPU_DEVICE",
	"D3D12_NO_DXR",
	"METAL_SYNC_MODE",
	"METAL_NO_ARGUMENT_BUFFERS",
	"METAL_OS_TOO_OLD",
	"SETTING_OFF",
	"AS_MEMORY",
	"SELFTEST_FAILED",
	"HWRT_FAULTED",
	"SWRT_REDUCED",
};

static const char *_nextgi_quality_names[NextGI::QUALITY_MAX] = {
	"AUTO",
	"MEDIUM",
	"HIGH",
	"EPIC",
};

static NextGI::TierReason _nextgi_reason_from_driver(RenderingDeviceCommons::RayQueryUnsupportedReason p_reason) {
	switch (p_reason) {
		case RenderingDeviceCommons::RAY_QUERY_SUPPORTED:
			return NextGI::TIER_REASON_NONE;
		case RenderingDeviceCommons::RAY_QUERY_REASON_NO_RAY_QUERY:
			return NextGI::NO_RAY_QUERY;
		case RenderingDeviceCommons::RAY_QUERY_REASON_D3D12_NO_DXR:
			return NextGI::D3D12_NO_DXR;
		case RenderingDeviceCommons::RAY_QUERY_REASON_METAL_SYNC_MODE:
			return NextGI::METAL_SYNC_MODE;
		case RenderingDeviceCommons::RAY_QUERY_REASON_METAL_NO_ARGUMENT_BUFFERS:
			return NextGI::METAL_NO_ARGUMENT_BUFFERS;
		case RenderingDeviceCommons::RAY_QUERY_REASON_METAL_OS_TOO_OLD:
			return NextGI::METAL_OS_TOO_OLD;
	}
	return NextGI::NO_RAY_QUERY;
}

static bool _nextgi_is_driver_reason(NextGI::TierReason p_reason) {
	switch (p_reason) {
		case NextGI::NO_RAY_QUERY:
		case NextGI::D3D12_NO_DXR:
		case NextGI::METAL_SYNC_MODE:
		case NextGI::METAL_NO_ARGUMENT_BUFFERS:
		case NextGI::METAL_OS_TOO_OLD:
			return true;
		default:
			return false;
	}
}

NextGI::TierResult NextGI::evaluate_tier(const TierInputs &p_inputs) {
	TierResult r;
	const bool force = p_inputs.hwrt_setting == HARDWARE_RAY_TRACING_FORCE;

	if (!p_inputs.forward_plus) {
		r.tier = TIER_UNSUPPORTED_RENDERER;
		return r;
	}
	if (!p_inputs.project_enabled) {
		r.tier = TIER_DISABLED;
		return r;
	}

	r.tier = TIER_SOFTWARE;
	if (p_inputs.hwrt_setting == HARDWARE_RAY_TRACING_OFF) {
		r.reason = SETTING_OFF;
		return r;
	}
	if (!p_inputs.ray_query) {
		// Only the driver's reason codes apply here. Anything else means the driver gave none.
		r.reason = _nextgi_is_driver_reason(p_inputs.driver_reason) ? p_inputs.driver_reason : NO_RAY_QUERY;
		r.warn_force = force;
		return r;
	}
	const bool is_metal = p_inputs.is_metal || p_inputs.metal_gpu_family != 0;
	if (!force) {
		// The CPU device-type check lives in the rule alone (D11).
		if (p_inputs.cpu_device) {
			r.reason = CPU_DEVICE;
			return r;
		}
		// GodotNext: mac_hwrt_policy (#131). On Metal with Auto, Apple8 (M2) skips
		// NOT_HW_ACCELERATED only (runs HWRT EXPERIMENTAL when opted in); Apple7 (M1)
		// still reports NOT_HW_ACCELERATED and falls back to SWRT.
		const bool apple8_optin = is_metal && p_inputs.metal_gpu_family >= RenderingDeviceDriver::METAL_RAY_QUERY_APPLE8_FAMILY;
		if (!p_inputs.ray_query_hw && !apple8_optin) {
			r.reason = NOT_HW_ACCELERATED;
			return r;
		}
	}
	if (!p_inputs.selftest_passed) {
		r.reason = SELFTEST_FAILED;
		return r;
	}
	if (p_inputs.fault_latched && !force) {
		r.reason = HWRT_FAULTED;
		return r;
	}
	if (!p_inputs.as_memory_ok) {
		r.reason = AS_MEMORY;
		return r;
	}

	r.tier = TIER_HWRT;
	r.experimental_hwrt = is_metal;
	return r;
}

void NextGI::collect_device_inputs(const RenderingDevice *p_device, const String &p_api_name, RenderingDeviceEnums::DeviceType p_device_type, TierInputs &r_inputs) {
	r_inputs.ray_query = p_device != nullptr && p_device->has_feature(RenderingDevice::SUPPORTS_RAY_QUERY);
	r_inputs.cpu_device = p_device_type == RenderingDeviceEnums::DEVICE_TYPE_CPU;
	// GodotNext: mac_hwrt_policy (#131). Non-script driver query supplies Metal's highestFamily.
	r_inputs.is_metal = p_api_name == "Metal";
	r_inputs.metal_gpu_family = p_device != nullptr ? p_device->get_metal_gpu_family() : 0;

	// Every driver reports its reason and the hardware flag from its capability helper; Vulkan and
	// D3D12 take the flag from the RT-core check (#22, #283). Without a driver (the mocked devices of
	// the doctests) the API name decides, as before.
	RenderingDeviceDriver *driver = p_device != nullptr ? p_device->get_device_driver() : nullptr;
	if (driver != nullptr) {
		apply_driver_ray_query(r_inputs.ray_query, p_device->has_feature(RenderingDevice::SUPPORTS_RAY_QUERY_HARDWARE), driver->get_ray_query_unsupported_reason(), r_inputs);
		return;
	}

	r_inputs.driver_reason = r_inputs.ray_query ? TIER_REASON_NONE : (p_api_name == "D3D12" ? D3D12_NO_DXR : NO_RAY_QUERY);
	r_inputs.ray_query_hw = r_inputs.ray_query;
}

// GodotNext: d3d12_dxr (#118)
void NextGI::apply_driver_ray_query(bool p_ray_query, bool p_ray_query_hw, RenderingDeviceCommons::RayQueryUnsupportedReason p_reason, TierInputs &r_inputs) {
	r_inputs.ray_query = p_ray_query;
	r_inputs.ray_query_hw = p_ray_query_hw;
	r_inputs.driver_reason = p_ray_query ? TIER_REASON_NONE : _nextgi_reason_from_driver(p_reason);
}

// GodotNext: ps_swrt_trace (#186, #188)
void NextGI::apply_ray_query_denial(TierInputs &r_inputs, bool p_deny) {
	if (!p_deny) {
		return;
	}
	r_inputs.ray_query = false;
	r_inputs.ray_query_hw = false;
	r_inputs.driver_reason = NO_RAY_QUERY;
}

// GodotNext: nextgi_quality_presets (#55). Startup benchmark rule: <= 5 ms picks High, else Medium.
NextGI::Quality NextGI::nextgi_auto_quality_from_usec(uint64_t p_usec) {
	return p_usec > 0 && p_usec <= 5000 ? QUALITY_HIGH : QUALITY_MEDIUM;
}

// GodotNext: ps_tier_rule (#187).
static_assert(NextGI::SWRT_BASE_LEVELS == NextGIGlobalSDF::BASE_LEVELS, "SWRT level budget starts from the global SDF clipmap count.");

NextGI::SWRTLevelBudget NextGI::resolve_swrt_levels(uint32_t p_requested, uint64_t p_bytes_per_level, uint64_t p_pool_bytes) {
	SWRTLevelBudget budget;
	const uint32_t requested = CLAMP(p_requested == 0 ? 1u : p_requested, 1u, SWRT_BASE_LEVELS);
	const auto fits = [p_bytes_per_level, p_pool_bytes](uint32_t p_levels) -> bool {
		if (p_bytes_per_level == 0) {
			return true;
		}
		return p_pool_bytes / p_bytes_per_level >= uint64_t(p_levels);
	};
	if (fits(requested)) {
		budget.levels = requested;
		budget.reduced = false;
		return budget;
	}
	uint32_t levels = requested;
	while (levels > SWRT_MIN_LEVELS && !fits(levels)) {
		levels--;
	}
	if (levels < SWRT_MIN_LEVELS) {
		levels = SWRT_MIN_LEVELS;
	}
	budget.levels = levels;
	budget.reduced = true;
	return budget;
}

uint32_t NextGI::swrt_compute_unit_class(uint32_t p_reported_units, uint64_t p_video_memory_bytes) {
	if (p_reported_units > 0) {
		return p_reported_units;
	}
	if (p_video_memory_bytes > 0 && p_video_memory_bytes < SWRT_AUTO_MEMORY_FLOOR) {
		return 8;
	}
	return SWRT_AUTO_COMPUTE_UNITS;
}

NextGI::Quality NextGI::swrt_auto_quality(uint64_t p_usec, uint32_t p_compute_units) {
	if (p_compute_units < SWRT_AUTO_COMPUTE_UNITS) {
		return QUALITY_MEDIUM;
	}
	return p_usec > 0 && p_usec <= SWRT_AUTO_HIGH_USEC ? QUALITY_HIGH : QUALITY_MEDIUM;
}

String NextGI::format_swrt_auto_reason(uint64_t p_usec, uint32_t p_compute_units, Quality p_quality) {
	return vformat("auto: wrc benchmark %.2f ms, %d compute units, %s", double(p_usec) / 1000.0, p_compute_units, get_quality_name(p_quality));
}

void NextGI::note_swrt_reduced(uint32_t p_levels) {
	swrt_reduced = true;
	result.swrt_reduced = true;
	if (swrt_reduced_logged) {
		return;
	}
	swrt_reduced_logged = true;
	print_line(vformat("NextGI: tier=SWRT reason=SWRT_REDUCED levels=%d", p_levels));
}

void NextGI::_select_swrt_auto_quality() {
	if (result.tier != TIER_SOFTWARE || quality_setting != QUALITY_AUTO || auto_quality != QUALITY_AUTO) {
		return;
	}
	// GodotNext: ps_swrt_trace (#186). A timed GPU trace over the fixture global SDF, and the
	// driver's GPU-core count. get_device_total_memory() counts allocations, not VRAM.
	uint64_t usec = 0;
	String failure;
	const bool measured = NextGISWRTTrace::run_microbenchmark(usec, failure);
	if (!measured) {
		usec = 0; // swrt_auto_quality() maps an unmeasured trace to Medium.
	}
	RenderingDevice *rd = RenderingDevice::get_singleton();
	const uint32_t units = swrt_compute_unit_class(rd != nullptr ? rd->get_device_compute_units() : 0, 0);
	const Quality picked = swrt_auto_quality(usec, units);
	auto_quality = picked;
	// Logged inside the one tier line, which init() prints next (plan §3.1: printed once).
	auto_reason = measured ? format_swrt_auto_reason(usec, units, picked) : vformat("auto: wrc benchmark failed (%s), %d compute units, %s", failure, units, get_quality_name(picked));
}

void NextGI::_append_swrt_info(Dictionary &r_info) const {
	// GodotNext: mac_hwrt_policy (#131). Label HWRT as EXPERIMENTAL on all Macs (label, not reason).
	r_info["hwrt_experimental"] = result.tier == TIER_HWRT && result.experimental_hwrt;
	// The EXPERIMENTAL label marks the runtime HWRT/SWRT switch (§21.2.1), so only where it is live.
	r_info["experimental_toggle"] = is_active() && keep_when_hwrt();
	const bool active = result.tier == TIER_HWRT || result.tier == TIER_SOFTWARE;
	r_info["lite_beta"] = active && is_lumen_lite(resolve_quality(quality_setting), get_medium_gather());
	// GodotNext: nextgi_xr_off (#255). XR views that rendered with the non-NextGI ambient.
	r_info["xr_views_skipped"] = int64_t(nextgi_multiview_views_skipped.get());
	r_info["xr_reason"] = String("XR_UNSUPPORTED");
	if (result.tier != TIER_SOFTWARE) {
		return;
	}
	int mode = 0;
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (ps != nullptr && ps->has_setting("rendering/global_illumination/nextgi/software_ray_tracing_mode")) {
		mode = int(GLOBAL_GET("rendering/global_illumination/nextgi/software_ray_tracing_mode"));
	}
	r_info["swrt_mode"] = mode == 1 ? String("Detail") : String("Global");
	r_info["swrt_reduced"] = result.swrt_reduced;
}

NextGI::MediumGather NextGI::medium_gather_from_setting(int p_setting) {
	return p_setting == MEDIUM_GATHER_SCREEN_PROBES ? MEDIUM_GATHER_SCREEN_PROBES : MEDIUM_GATHER_IRRADIANCE_FIELD;
}

NextGI::MediumGather NextGI::get_medium_gather() {
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (ps == nullptr || !ps->has_setting("rendering/global_illumination/nextgi/medium_gather")) {
		return MEDIUM_GATHER_IRRADIANCE_FIELD;
	}
	return medium_gather_from_setting(int(GLOBAL_GET("rendering/global_illumination/nextgi/medium_gather")));
}

bool NextGI::is_lumen_lite(Quality p_resolved, MediumGather p_gather) {
	return p_resolved == QUALITY_MEDIUM && p_gather == MEDIUM_GATHER_IRRADIANCE_FIELD;
}

bool NextGI::is_lumen_lite() {
	Quality setting = QUALITY_AUTO;
	if (singleton != nullptr) {
		setting = singleton->quality_setting;
	} else {
		ProjectSettings *ps = ProjectSettings::get_singleton();
		if (ps != nullptr && ps->has_setting("rendering/global_illumination/nextgi/quality")) {
			setting = Quality(CLAMP(int(GLOBAL_GET("rendering/global_illumination/nextgi/quality")), 0, QUALITY_MAX - 1));
		}
	}
	return is_lumen_lite(resolve_quality(setting), get_medium_gather());
}

bool NextGI::lite_traces_skinned(bool p_lite) {
	return !p_lite;
}

bool NextGI::lite_traces_specular(bool p_lite) {
	return !p_lite;
}

void NextGI::_begin_dispatch_frame() {
	const uint64_t frame = RSG::rasterizer != nullptr ? RSG::rasterizer->get_frame_number() : 0;
	if (frame == dispatch_frame) {
		return;
	}
	dispatch_frame = frame;
	gather_dispatches = 0;
	reflection_dispatches = 0;
	lite_probe_traces = 0;
}

void NextGI::note_gather_dispatch() {
	_begin_dispatch_frame();
	gather_dispatches++;
}

void NextGI::note_reflection_dispatch() {
	_begin_dispatch_frame();
	reflection_dispatches++;
}

void NextGI::note_lite_probe_traces(uint32_t p_count) {
	_begin_dispatch_frame();
	lite_probe_traces += p_count;
}

NextGI::Quality NextGI::auto_quality = NextGI::QUALITY_AUTO;
String NextGI::auto_reason;

NextGI::Quality NextGI::resolve_quality(Quality p_setting) {
	if (p_setting == QUALITY_AUTO) {
		return auto_quality == QUALITY_AUTO ? QUALITY_HIGH : auto_quality;
	}
	if (p_setting == QUALITY_EPIC && nextgi_epic_cut()) {
		return QUALITY_HIGH;
	}
	if (p_setting < QUALITY_MEDIUM || p_setting >= QUALITY_MAX) {
		return QUALITY_HIGH;
	}
	return p_setting;
}

void NextGI::_settings_changed() {
	const Quality new_quality = Quality(CLAMP(int(GLOBAL_GET("rendering/global_illumination/nextgi/quality")), 0, QUALITY_MAX - 1));
	if (new_quality == quality_setting) {
		return;
	}
	quality_setting = new_quality;
	// The gather reallocates its probe targets when the ray stride changes; the SRC atlas sizes
	// only change with the preset at creation, so nothing is rebuilt mid-frame.
	print_line(vformat("NextGI: quality=%s (%s)", get_quality_name(resolve_quality(quality_setting)), quality_setting == QUALITY_AUTO ? "setting auto" : "setting change"));
}

String NextGI::get_tier_name(Tier p_tier) {
	ERR_FAIL_INDEX_V(p_tier, TIER_MAX, String());
	return _nextgi_tier_names[p_tier];
}

// GodotNext: mac_hwrt_policy (#131).
String NextGI::get_tier_display_name(const TierResult &p_result) {
	if (p_result.tier == TIER_HWRT && p_result.experimental_hwrt) {
		return "HWRT (EXPERIMENTAL)";
	}
	return get_tier_name(p_result.tier);
}

String NextGI::get_reason_name(TierReason p_reason) {
	ERR_FAIL_INDEX_V(p_reason, TIER_REASON_MAX, String());
	return _nextgi_reason_names[p_reason];
}

String NextGI::get_quality_name(Quality p_quality) {
	ERR_FAIL_INDEX_V(p_quality, QUALITY_MAX, String());
	return _nextgi_quality_names[p_quality];
}

String NextGI::format_tier_line(const TierResult &p_result, Quality p_quality_setting) {
	String line = vformat("NextGI: tier=%s reason=%s", get_tier_display_name(p_result), get_reason_name(p_result.reason));
	if (p_result.swrt_reduced) {
		line += " SWRT_REDUCED";
	}
	if (p_result.tier == TIER_HWRT || p_result.tier == TIER_SOFTWARE) {
		line += " quality=" + get_quality_name(resolve_quality(p_quality_setting));
		if (p_quality_setting == QUALITY_AUTO) {
			line += auto_reason.is_empty() ? " (auto selection pending)" : " (" + auto_reason + ")";
		}
	}
	return line;
}

bool NextGI::update_tier(const TierInputs &p_inputs, Quality p_quality_setting, String &r_line) {
	inputs = p_inputs;
	quality_setting = p_quality_setting;
	const bool reduced = swrt_reduced;
	result = evaluate_tier(inputs);
	result.swrt_reduced = reduced;
	// GodotNext: ps_swrt_trace (#187). SWRT_REDUCED belongs to the software tier's tracer,
	// which goes when the tier leaves SOFTWARE and comes back with every level.
	if (result.tier != TIER_SOFTWARE) {
		swrt_reduced = false;
		swrt_reduced_logged = false;
		result.swrt_reduced = false;
	}

	// GodotNext: ps_mesh_sdf_atlas (#185). keep_when_hwrt=false releases the
	// brick pool while HWRT is active; the runtime tier switch is then disabled.
	// GodotNext: df_shadows (#214). Tell DF shadows whether HWRT is active so the tier rule reflects keep_when_hwrt.
	RendererVirtualShadowMapStorage::set_df_nextgi_hwrt(result.tier == TIER_HWRT);
	if (result.tier == TIER_HWRT && !bool(GLOBAL_GET("rendering/global_illumination/mesh_sdf/keep_when_hwrt"))) {
		MeshStorage *mesh_storage = MeshStorage::get_singleton();
		if (mesh_storage != nullptr && mesh_storage->get_sdf_atlas().get_resident_bytes() > 0) {
			mesh_storage->get_sdf_atlas().free_all();
		}
	}

	if (!inputs.project_enabled) {
		// A later enable is a new selection, so it prints again.
		reported = false;
		return false;
	}
	if (reported && reported_result == result) {
		return false;
	}
	reported = true;
	reported_result = result;
	r_line = format_tier_line(result, quality_setting);
	return true;
}

void NextGI::_report(const String &p_line, const TierResult &p_result) const {
	print_line(p_line);
	if (p_result.warn_force) {
		// Worded without the "NextGI:" prefix, so the tier stays the only such line in the log.
		WARN_PRINT(vformat("hardware_ray_tracing is Force, but the device has no ray query (%s). NextGI uses the software tier.", get_reason_name(p_result.reason)));
	}
}

// GodotNext: ps_swrt_trace (#186, #188)
bool NextGI::_deny_ray_query() {
	ProjectSettings *settings = ProjectSettings::get_singleton();
	return settings != nullptr && settings->has_setting("rendering/global_illumination/nextgi/debug/deny_ray_query") && bool(GLOBAL_GET("rendering/global_illumination/nextgi/debug/deny_ray_query"));
}

void NextGI::init(bool p_forward_plus) {
	// GodotNext: pu_dlss_rr (#206). Register NextGI line 8 in the vendor-neutral denoiser bypass contract.
	DenoiserBypass::register_denoiser(SNAME("nextgi_line8"));
	TierInputs new_inputs;
	new_inputs.forward_plus = p_forward_plus;
	new_inputs.project_enabled = GLOBAL_GET("rendering/global_illumination/nextgi/enabled");
	new_inputs.hwrt_setting = HardwareRayTracing(CLAMP(int(GLOBAL_GET("rendering/global_illumination/nextgi/hardware_ray_tracing")), 0, HARDWARE_RAY_TRACING_MAX - 1));
	const Quality new_quality = Quality(CLAMP(int(GLOBAL_GET("rendering/global_illumination/nextgi/quality")), 0, QUALITY_MAX - 1));

	RenderingDevice *rd = RenderingDevice::get_singleton();
	device_api_name = rd != nullptr ? rd->get_device_api_name() : String();
	if (rd != nullptr) {
		collect_device_inputs(rd, device_api_name, rd->get_device_type(), new_inputs);
	}
	// GodotNext: nextgi_hwrt_mode (#286). Read at startup only, like UE's per-platform setting.
	hit_mode = read_hardware_ray_tracing_mode();
	// GodotNext: nextgi_world_cache (#294). Off by default, read at startup only.
	world_cache_requested = read_world_cache();
	world_cache_replaces_src = false;
	world_cache_last_active = false;
	world_cache_last_reason = int(NEXTGI_WC_REASON_OFF);
	// GodotNext: ps_swrt_trace (#186, #188). Before the safety net, so no self-test runs.
	deny_ray_query = _deny_ray_query();
	apply_ray_query_denial(new_inputs, deny_ray_query);
	_apply_safety_net(new_inputs);

	String line;
	const bool due = update_tier(new_inputs, new_quality, line);
	_select_swrt_auto_quality();
	if (due) {
		log_tier_selection(format_tier_line(result, quality_setting));
	}
	_sync_device_lost_callback();

	// GodotNext: nextgi_rt_scene
	_ensure_rt_scene();

	// GodotNext: nextgi_world_cache (#294). Log unsupported startup configurations once per session.
	if (world_cache_requested && new_inputs.project_enabled) {
		const NextGIWorldCacheVerdict wc_init = evaluate_world_cache(false);
		world_cache_last_reason = int(wc_init.reason);
		if (!wc_init.replaces_src) {
			_log_world_cache_fallback(int(wc_init.reason));
		}
	}
}

bool NextGI::keep_when_hwrt() {
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (ps == nullptr || !ps->has_setting("rendering/global_illumination/mesh_sdf/keep_when_hwrt")) {
		return true;
	}
	return bool(GLOBAL_GET("rendering/global_illumination/mesh_sdf/keep_when_hwrt"));
}

void NextGI::set_hardware_ray_tracing(int p_mode) {
	ERR_FAIL_INDEX(p_mode, HARDWARE_RAY_TRACING_MAX);
	const HardwareRayTracing mode = HardwareRayTracing(p_mode);
	// Applying now is inside RUNTIME_TOGGLE_MAX_FRAMES. GS-8 times the switch.
	static_assert(RUNTIME_TOGGLE_MAX_FRAMES == 2, "GS-8 measures the runtime toggle inside two frames.");
	if (mode != inputs.hwrt_setting && !keep_when_hwrt()) {
		// Without the resident SDF pool the switch needs a restart (#187 step 4). The request is
		// kept as pending and reported; the tier keeps its mode until the next start.
		hwrt_setting_pending = true;
		pending_hwrt_setting = mode;
		if (!restart_toggle_warned) {
			restart_toggle_warned = true;
			WARN_PRINT("The EXPERIMENTAL runtime hardware_ray_tracing switch needs mesh_sdf/keep_when_hwrt. It is false, so the request is pending a restart: the tier changes when the project starts with that hardware_ray_tracing value.");
		}
		return;
	}
	// Requesting the active mode again, or a switch that applies, ends a pending request.
	hwrt_setting_pending = false;
	TierInputs new_inputs = inputs;
	new_inputs.hwrt_setting = mode;
	// Doctests build their own NextGI. Only the renderer instance talks to the live device.
	if (singleton == this) {
		// GodotNext: ps_swrt_trace (#186, #188). The startup value, which init() applied already: a
		// runtime change of the setting would deny ray query to shaders and an RT arena that exist.
		apply_ray_query_denial(new_inputs, deny_ray_query);
		_apply_safety_net(new_inputs);
	}
	String line;
	if (update_tier(new_inputs, quality_setting, line)) {
		log_tier_selection(line);
	}
	if (singleton == this) {
		_sync_device_lost_callback();
	}

	// GodotNext: nextgi_rt_scene
	_ensure_rt_scene();
}

// GodotNext: nextgi_hit_groups (#130)
static_assert(int(NEXTGI_HIT_NOT_HWRT) == 2, "NextGI::hit_availability starts at NEXTGI_HIT_NOT_HWRT (next_gi.h).");

// GodotNext: nextgi_shadow_policy (#145). The last TLAS phase had an alpha-tested caster with an albedo texture,
// and it was recent: a NextGI that stopped rendering keeps no stream.
bool NextGI::_wants_shadow_streams() const {
	const bool recent = scenario_frame != UINT64_MAX && (frame_tier_frame == UINT64_MAX || scenario_frame + 2 >= frame_tier_frame);
	return recent && rt_scene != nullptr && rt_scene->wants_shadow_streams();
}

void NextGI::set_hit_consumer(uint32_t p_consumer, bool p_enabled) {
	if (p_enabled) {
		hit_consumers |= p_consumer;
	} else {
		hit_consumers &= ~p_consumer;
	}
}

// GodotNext: nextgi_hwrt_mode (#286)
int NextGI::read_hardware_ray_tracing_mode() {
	ProjectSettings *settings = ProjectSettings::get_singleton();
	if (settings == nullptr || !settings->has_setting("rendering/global_illumination/nextgi/hardware_ray_tracing_mode")) {
		return NEXTGI_HIT_MODE_FULL;
	}
	return nextgi_hit_mode_from_setting(int(GLOBAL_GET("rendering/global_illumination/nextgi/hardware_ray_tracing_mode")));
}

int NextGI::get_hit_availability_for(uint32_t p_consumer) const {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	const NextGIHitMode mode = NextGIHitMode(hit_mode);
	const NextGIHitAvailability on_its_own = nextgi_hit_availability(p_consumer, result.tier == TIER_HWRT && rt_scene != nullptr,
			rd != nullptr && rd->has_feature(RenderingDevice::SUPPORTS_RAYTRACING_PIPELINE),
			rd != nullptr && rd->has_feature(RenderingDevice::SUPPORTS_RAYTRACING_PIPELINE_LIBRARY),
			rd != nullptr && rd->has_feature(RenderingDevice::SUPPORTS_BINDLESS), hit_init_failed, mode);
	return nextgi_hit_consumer_availability(p_consumer, get_hit_consumers(), mode, NextGIHitAvailability(hit_availability), on_its_own);
}

uint32_t NextGI::get_hit_consumers() const {
	uint32_t consumers = hit_consumers;
	ProjectSettings *settings = ProjectSettings::get_singleton();
	if (settings != nullptr && settings->has_setting("rendering/global_illumination/nextgi/debug/hit_material_check") && bool(GLOBAL_GET("rendering/global_illumination/nextgi/debug/hit_material_check"))) {
		consumers |= NEXTGI_HIT_CONSUMER_CHECK;
	}
	// GodotNext: path_tracer (#167). A view path traced on this frame or the last one.
	const uint64_t frame = RSG::rasterizer != nullptr ? RSG::rasterizer->get_frame_number() : 0;
	if (path_tracer_request_frame != UINT64_MAX && frame <= path_tracer_request_frame + 1) {
		consumers |= NEXTGI_HIT_CONSUMER_PATH_TRACER;
	}
	return consumers;
}

void NextGI::_free_hit_materials() {
	_free_hit_lighting();
	if (hit_materials != nullptr) {
		memdelete(hit_materials);
		hit_materials = nullptr;
		// GodotNext: path_tracer (#167). Its bindless tables go at the end of the device's frame delay.
		hit_materials_freed_frame = RSG::rasterizer != nullptr ? RSG::rasterizer->get_frame_number() : 0;
	}
}

// GodotNext: nextgi_hit_lighting (#129)
void NextGI::_free_hit_lighting() {
	if (hit_lighting != nullptr) {
		memdelete(hit_lighting);
		hit_lighting = nullptr;
	}
}

int NextGI::read_ray_lighting_mode() {
	ProjectSettings *settings = ProjectSettings::get_singleton();
	if (settings == nullptr || !settings->has_setting("rendering/global_illumination/nextgi/ray_lighting_mode")) {
		return int(NEXTGI_RAY_LIGHTING_SURFACE_CACHE);
	}
	return int(nextgi_ray_lighting_mode_from_setting(int(GLOBAL_GET("rendering/global_illumination/nextgi/ray_lighting_mode"))));
}

uint32_t NextGI::read_max_reflection_bounces() {
	ProjectSettings *settings = ProjectSettings::get_singleton();
	if (settings == nullptr || !settings->has_setting("rendering/global_illumination/nextgi/max_reflection_bounces")) {
		return NEXTGI_HIT_LIGHT_MIN_BOUNCES;
	}
	return nextgi_clamp_max_reflection_bounces(int(GLOBAL_GET("rendering/global_illumination/nextgi/max_reflection_bounces")));
}

bool NextGI::read_hit_lighting_gi() {
	ProjectSettings *settings = ProjectSettings::get_singleton();
	if (settings == nullptr || !settings->has_setting("rendering/global_illumination/nextgi/hit_lighting_gi")) {
		return false;
	}
	return bool(GLOBAL_GET("rendering/global_illumination/nextgi/hit_lighting_gi"));
}

NextGIHitLightingVerdict NextGI::evaluate_hit_lighting_for_environment(RID p_environment) const {
	int env_override = int(NEXTGI_ENV_RAY_LIGHTING_PROJECT_DEFAULT);
	if (p_environment.is_valid() && RendererSceneRenderRD::get_singleton() != nullptr) {
		env_override = RendererSceneRenderRD::get_singleton()->environment_get_nextgi_ray_lighting_mode(p_environment);
	}
	const NextGIRayLightingMode requested = nextgi_resolve_ray_lighting_mode(read_ray_lighting_mode(), env_override);
	RenderingDevice *rd = RenderingDevice::get_singleton();
	const bool hwrt = result.tier == TIER_HWRT && rt_scene != nullptr;
	const bool raygen_ready = hit_materials == nullptr ? !hit_init_failed : hit_materials->has_hit_lighting_raygen();
	return nextgi_hit_lighting_evaluate(
			requested,
			hwrt,
			rd != nullptr && rd->has_feature(RenderingDevice::SUPPORTS_RAYTRACING_PIPELINE),
			rd != nullptr && rd->has_feature(RenderingDevice::SUPPORTS_RAYTRACING_PIPELINE_LIBRARY),
			rd != nullptr && rd->has_feature(RenderingDevice::SUPPORTS_BINDLESS),
			NextGIHitMode(hit_mode),
			raygen_ready);
}

NextGIHitLightingGIVerdict NextGI::evaluate_hit_lighting_gi_for_environment(RID p_environment) const {
	const NextGIHitLightingVerdict refl_verdict = evaluate_hit_lighting_for_environment(p_environment);
	const bool epic = resolve_quality(quality_setting) == QUALITY_EPIC;
	return nextgi_hit_lighting_gi_evaluate(read_hit_lighting_gi(), refl_verdict, epic);
}

bool NextGI::is_hit_lighting_active_for_view(RID p_environment) const {
	const NextGIHitLightingVerdict verdict = evaluate_hit_lighting_for_environment(p_environment);
	return verdict.active && hit_materials != nullptr && hit_materials->can_trace_hit_lighting();
}

bool NextGI::is_hit_lighting_gi_active_for_view(RID p_environment) const {
	const NextGIHitLightingGIVerdict verdict = evaluate_hit_lighting_gi_for_environment(p_environment);
	return verdict.active && hit_materials != nullptr && hit_materials->can_trace_hit_lighting();
}

bool NextGI::wants_wrc_hit_lighting(RID p_environment) const {
	return !is_lumen_lite() && !is_reflections_only() && !is_world_cache_active() && evaluate_hit_lighting_gi_for_environment(p_environment).active;
}

NextGIHitLighting *NextGI::ensure_hit_lighting() {
	if (hit_lighting == nullptr) {
		hit_lighting = memnew(NextGIHitLighting);
	}
	return hit_lighting;
}

// GodotNext: nextgi_world_cache (#294)
bool NextGI::read_world_cache() {
	ProjectSettings *settings = ProjectSettings::get_singleton();
	if (settings == nullptr || !settings->has_setting("rendering/global_illumination/nextgi/world_cache")) {
		return false;
	}
	return bool(GLOBAL_GET("rendering/global_illumination/nextgi/world_cache"));
}

bool NextGI::is_world_cache_active() const {
	return world_cache_last_active && world_cache != nullptr && world_cache->is_ready();
}

RID NextGI::get_world_cache_debug_texture() const {
	return world_cache != nullptr ? world_cache->get_debug_texture() : RID();
}

void NextGI::_free_world_cache() {
	if (world_cache != nullptr) {
		memdelete(world_cache);
		world_cache = nullptr;
	}
	world_cache_last_active = false;
}

void NextGI::_free_src_and_relight() {
	if (src != nullptr) {
		src->free();
		memdelete(src);
		src = nullptr;
	}
	if (relight != nullptr) {
		memdelete(relight);
		relight = nullptr;
	}
}

void NextGI::_log_world_cache_fallback(int p_reason) {
	const NextGIWorldCacheReason reason = NextGIWorldCacheReason(p_reason);
	if (nextgi_world_cache_should_log_reason(reason, world_cache_logged_reasons)) {
		const char *msg = nextgi_world_cache_reason_message(reason);
		if (msg != nullptr && msg[0] != '\0') {
			WARN_PRINT(msg);
		}
	}
}

NextGIWorldCacheVerdict NextGI::evaluate_world_cache(bool p_require_current_records) const {
	const bool hwrt = result.tier == TIER_HWRT && (singleton != this || rt_scene != nullptr);
	const bool swrt = result.tier == TIER_SOFTWARE;
	const NextGIHitAvailability avail = NextGIHitAvailability(get_hit_availability_for(NEXTGI_HIT_CONSUMER_WORLD_CACHE));
	const bool raygen_ready = hit_materials == nullptr ? !hit_init_failed : hit_materials->has_world_cache_raygen();
	const bool has_records = hit_materials != nullptr && hit_materials->has_current_records();
	return nextgi_world_cache_evaluate(
			world_cache_requested,
			hwrt,
			swrt,
			device_api_name,
			inputs.is_metal,
			NextGIHitMode(hit_mode),
			avail,
			raygen_ready,
			has_records,
			p_require_current_records);
}

void NextGI::_update_world_cache(RenderDataRD *p_render_data, const RID *p_normal_roughness_slices) {
	const NextGIWorldCacheVerdict verdict = evaluate_world_cache(true);
	if (!verdict.active || rt_scene == nullptr || hit_materials == nullptr) {
		world_cache_last_active = false;
		world_cache_last_reason = int(verdict.reason);
		return;
	}
	if (world_cache == nullptr) {
		world_cache = memnew(NextGIWorldCache);
	}
	const bool debug_vis = active_debug_view == DEBUG_VIEW_WORLD_CACHE;
	const RID normal_roughness = p_normal_roughness_slices != nullptr ? p_normal_roughness_slices[0] : RID();
	const bool ok = world_cache->update(p_render_data, rt_scene, hit_materials, normal_roughness, debug_vis);
	world_cache_last_active = ok && world_cache->is_ready();
	world_cache_last_reason = world_cache_last_active ? int(NEXTGI_WC_REASON_ACTIVE) : int(verdict.reason);
}

// GodotNext: nextgi_shadow_policy (#145)
void NextGI::_free_shadow_check() {
	if (shadow_check != nullptr) {
		shadow_check->free();
		memdelete(shadow_check);
		shadow_check = nullptr;
	}
}

void NextGI::_release_unused_hit_materials() {
	MeshStorage *mesh_storage = MeshStorage::get_singleton();
	if (singleton != this || (hit_materials == nullptr && (mesh_storage == nullptr || !mesh_storage->mesh_nextgi_get_hit_attributes()))) {
		return;
	}
	// GodotNext: nextgi_shadow_policy (#145). The retrace asks again on the next frame that renders.
	if (scenario_frame == UINT64_MAX || (frame_tier_frame != UINT64_MAX && scenario_frame + 2 < frame_tier_frame)) {
		set_hit_consumer(NEXTGI_HIT_CONSUMER_MATERIAL_RETRACE, false);
	}
	const uint32_t consumers = get_hit_consumers();
	// GodotNext: nextgi_hwrt_mode (#286). A consumer the Hardware Ray Tracing Mode does not let run keeps nothing.
	const NextGIHitAvailability setting_availability = nextgi_hit_setting_availability(consumers, NextGIHitMode(hit_mode));
	if (setting_availability == NEXTGI_HIT_AVAILABLE && result.tier == TIER_HWRT) {
		return;
	}
	_free_hit_materials();
	// GodotNext: nextgi_shadow_policy (#145). The shadow rays' texture-alpha path is an inline pass: it keeps the
	// streams it reads in every mode, with or without the hit groups.
	if (mesh_storage != nullptr && !(result.tier == TIER_HWRT && _wants_shadow_streams())) {
		mesh_storage->mesh_nextgi_set_hit_attributes(false);
	}
	hit_availability = setting_availability != NEXTGI_HIT_AVAILABLE ? setting_availability : NEXTGI_HIT_NOT_HWRT;
	hit_init_failed = false;
}

// Once per frame, before the TLAS phase: the hit groups run where a consumer asks for them on the hardware tier
// and the device has RT pipelines, pipeline libraries and bindless tables, and the stream exists only while
// they run.
void NextGI::_update_hit_materials(bool p_hwrt_frame, uint64_t p_frame) {
	if (singleton != this) {
		return;
	}
	const uint32_t consumers = get_hit_consumers();
	if (consumers == 0) {
		hit_init_failed = false;
	}
	RenderingDevice *rd = RenderingDevice::get_singleton();
	MeshStorage *mesh_storage = MeshStorage::get_singleton();
	const bool hwrt = p_hwrt_frame && rt_scene != nullptr;
	// GodotNext: nextgi_hwrt_mode (#286). Inline makes no hit pipeline; Simplified Material makes the base
	// library alone, with no material groups and no attribute stream.
	const NextGIHitMode mode = NextGIHitMode(hit_mode);
	if (hit_materials != nullptr && (hit_materials_mode != hit_mode || hit_materials_world_cache != world_cache_requested)) {
		// init() read another mode (doctests): the hit groups are made again for it, once their tables are freed.
		_free_hit_materials();
	}
	// GodotNext: path_tracer (#167). New hit groups wait until the previous ones' tables are freed.
	const bool releasing = hit_materials == nullptr && rd != nullptr && nextgi_hit_tables_releasing(hit_materials_freed_frame, p_frame, rd->get_frame_delay());
	NextGIHitAvailability availability = nextgi_hit_availability(consumers, hwrt,
			rd != nullptr && rd->has_feature(RenderingDevice::SUPPORTS_RAYTRACING_PIPELINE),
			rd != nullptr && rd->has_feature(RenderingDevice::SUPPORTS_RAYTRACING_PIPELINE_LIBRARY),
			rd != nullptr && rd->has_feature(RenderingDevice::SUPPORTS_BINDLESS), hit_init_failed, mode, releasing);
	if (availability == NEXTGI_HIT_AVAILABLE && hit_materials == nullptr) {
		// GodotNext: nextgi_shadow_policy (#145). The RT scene's texture table, which the shadow rays' alpha path shares
		// (Direct3D 12 holds two texture or storage-buffer tables at a time), in every mode.
		hit_materials = memnew(NextGIHitMaterials(nextgi_hit_mode_material_groups(mode), rt_scene != nullptr ? rt_scene->ensure_shadow_texture_table() : RID(), world_cache_requested));
		hit_materials_mode = hit_mode;
		hit_materials_world_cache = world_cache_requested;
		hit_materials_created++;
		if (!hit_materials->is_ready()) {
			// Latched until the consumers go away, so a failure is not retried (and logged) every frame.
			_free_hit_materials();
			hit_init_failed = true;
			availability = NEXTGI_HIT_INIT_FAILED;
		}
	}
	if (availability != NextGIHitAvailability(hit_availability) && consumers != 0) {
		print_verbose(vformat("NextGI hit groups: %s.", nextgi_hit_availability_name(availability)));
	}
	hit_availability = availability;
	if (mesh_storage != nullptr) {
		// GodotNext: nextgi_shadow_policy (#145). The shadow rays' bindless alpha path reads UVs from the streams too. It
		// is an inline ray query, which UE keeps in every Hardware Ray Tracing Mode ("other features fall back to
		// inline ray tracing"), so its streams do not depend on the mode.
		const bool shadow_streams = hwrt && _wants_shadow_streams() && rd != nullptr && rd->has_feature(RenderingDevice::SUPPORTS_BINDLESS);
		mesh_storage->mesh_nextgi_set_hit_attributes(nextgi_hit_stream_needed(availability, mesh_storage->mesh_nextgi_rt_is_enabled(), mode) || (shadow_streams && mesh_storage->mesh_nextgi_rt_is_enabled()));
	}
	if (availability != NEXTGI_HIT_AVAILABLE) {
		_free_hit_materials();
		return;
	}
	hit_materials->begin_frame(p_frame);
}

// GodotNext: nextgi_rt_scene
void NextGI::_ensure_rt_scene() {
	// The tier can be HWRT in doctests with mocked inputs and no live device; the RT scene
	// exists only on a real ray-query device.
	RenderingDevice *rd = RenderingDevice::get_singleton();
	const bool hwrt_live = result.tier == TIER_HWRT && rd != nullptr && rd->has_feature(RenderingDevice::SUPPORTS_RAY_QUERY);
	if (singleton == this && MeshStorage::get_singleton() != nullptr) {
		MeshStorage::get_singleton()->mesh_nextgi_set_hwrt_active(hwrt_live);
	}
	if (hwrt_live && rt_scene == nullptr) {
		rt_scene = memnew(NextGIRTScene);
		rt_scene->init();
	} else if (!hwrt_live && rt_scene != nullptr && singleton == this) {
		// GodotNext: nextgi_shadow_policy (#145). The hit groups allocate from the RT scene's texture table: they go first.
		_free_hit_materials();
		_free_shadow_check();
		rt_scene->free();
		memdelete(rt_scene);
		rt_scene = nullptr;
	}
}

void NextGI::notify_ray_query_shader_initialized() {
	ERR_FAIL_COND_MSG(!can_initialize_ray_query_shaders(), "Ray-query ShaderRDs are initialized only under the NextGI HWRT tier.");
	ray_query_shaders_initialized++;
}

const char *NextGI::get_mode_name(Mode p_mode) {
	return p_mode == MODE_REFLECTIONS_ONLY ? "reflections_only" : "gi_and_reflections";
}

bool NextGI::is_reflections_only() {
	return nextgi_mode_from_setting(int(GLOBAL_GET("rendering/global_illumination/nextgi/mode"))) == MODE_REFLECTIONS_ONLY;
}

bool NextGI::is_reflections_enabled() {
	return bool(GLOBAL_GET("rendering/global_illumination/nextgi/reflections"));
}

// GodotNext: nextgi_wrc_per_view (#253). The WRC lives in the view's render buffers.
NextGIWRC *NextGI::ensure_wrc(RenderSceneBuffersRD *p_render_buffers) {
	return NextGIWRC::ensure_view_wrc(p_render_buffers);
}

// GodotNext: nextgi_src_page_levels (#247)
void NextGI::get_page_cameras(LocalVector<Vector3> &r_cameras) const {
	r_cameras = view_cameras;
	for (const Vector3 &camera : previous_view_cameras) {
		r_cameras.push_back(camera);
	}
}

NextGIWRC *NextGI::get_wrc(RenderSceneBuffersRD *p_render_buffers) const {
	return NextGIWRC::get_view_wrc(p_render_buffers);
}

// GodotNext: megalights_fog_translucency (#137, plan §21.3 contract M7).
// Allocates the extra D17 direct-light SH-L1 channel only while MegaLights is on (0 bytes when off).
NextGIWRC *NextGI::ensure_megalights_translucency_direct(RenderSceneBuffersRD *p_render_buffers, const Size2i &p_screen_size) {
	if (p_render_buffers == nullptr) {
		return nullptr;
	}
	NextGIWRC *wrc = ensure_wrc(p_render_buffers);
	if (wrc == nullptr || !wrc->ensure_translucency_direct_volume(p_screen_size)) {
		return nullptr;
	}
	return wrc;
}

void NextGI::free_megalights_translucency_direct(RenderSceneBuffersRD *p_render_buffers) {
	NextGIWRC *wrc = get_wrc(p_render_buffers);
	if (wrc != nullptr) {
		wrc->free_translucency_direct_volume();
	}
}

Dictionary NextGI::get_status() const {
	Dictionary status;
	status["mode"] = get_mode_name(nextgi_mode_from_setting(int(GLOBAL_GET("rendering/global_illumination/nextgi/mode"))));
	status["reflections"] = is_reflections_enabled();
	const bool active = result.tier == TIER_HWRT || result.tier == TIER_SOFTWARE;
	status["tier"] = get_tier_name(result.tier);
	status["reason"] = get_reason_name(result.reason);
	status["quality"] = active ? get_quality_name(resolve_quality(quality_setting)) : String("NONE");
	if (!active) {
		status["quality_reason"] = "NONE";
	} else if (quality_setting == QUALITY_AUTO) {
		status["quality_reason"] = auto_reason.is_empty() ? "auto selection pending" : auto_reason;
	} else {
		status["quality_reason"] = "setting";
	}
	String driver;
	if (OS::get_singleton()) {
		driver = OS::get_singleton()->get_current_rendering_driver_name();
	}
	status["driver"] = driver;
	// GodotNext: nextgi_hit_lighting (#129, #128)
	const NextGIRayLightingMode proj_mode = nextgi_ray_lighting_mode_from_setting(read_ray_lighting_mode());
	status["ray_lighting_mode"] = String(nextgi_ray_lighting_mode_name(hit_lighting_last_requested != 0 ? NextGIRayLightingMode(hit_lighting_last_requested) : proj_mode));
	status["ray_lighting_mode_effective"] = String(nextgi_ray_lighting_mode_name(NextGIRayLightingMode(hit_lighting_last_effective)));
	status["hit_lighting_active"] = hit_lighting_last_active;
	status["hit_lighting_reason"] = hit_lighting_last_active ? String("ACTIVE") : (hit_lighting_last_fallback ? String("HIT_LIGHTING_UNSUPPORTED") : String("SURFACE_CACHE"));
	status["max_reflection_bounces"] = int64_t(read_max_reflection_bounces());
	status["hit_lighting_gi"] = read_hit_lighting_gi();
	status["hit_lighting_gi_active"] = hit_lighting_gi_last_active;
	status["hit_lighting_gi_reason"] = String(hit_lighting_gi_last_reason);
	// GodotNext: nextgi_world_cache (#294)
	status["world_cache"] = world_cache_requested;
	status["world_cache_active"] = is_world_cache_active();
	status["world_cache_replaces_src"] = world_cache_replaces_src;
	status["world_cache_reason"] = String(nextgi_world_cache_reason_name(NextGIWorldCacheReason(world_cache_last_reason)));
	_append_swrt_info(status);
	return status;
}

Dictionary NextGI::get_counters() const {
	Dictionary counters = RendererGI::nextgi_zero_counters();
	// GodotNext: nextgi_rt_scene
	if (rt_scene != nullptr) {
		counters["tlas_instances"] = int64_t(rt_scene->get_stats().instance_count);
		counters["skinned_refit_triangles"] = int64_t(rt_scene->get_stats().skinned_refit_triangles);
		const NextGIRTCoverage &coverage = rt_scene->get_stats().coverage;
		const uint64_t frame = RSG::rasterizer != nullptr ? RSG::rasterizer->get_frame_number() : 0;
		counters["rt_coverage"] = frame >= 120 ? nextgi_rt_coverage_percent(coverage) : int64_t(0);
		counters["rt_coverage_numerator"] = int64_t(coverage.numerator);
		counters["rt_coverage_denominator"] = int64_t(coverage.denominator);
		counters["rt_not_in_scene"] = int64_t(coverage.not_in_scene);
		counters["rt_instance_cap"] = int64_t(coverage.instance_cap);
		counters["rt_dynamic_excluded"] = int64_t(coverage.dynamic_excluded);
		counters["rt_blas_pending"] = int64_t(coverage.blas_pending);
		counters["blas_builds"] = int64_t(rt_scene->get_stats().blas_build_count);
		counters["compaction_copies"] = int64_t(rt_scene->get_stats().compaction_copies);
		// GodotNext: nextgi_shadow_policy (#145)
		const NextGIShadowMaskAllocator::Allocation &allocation = rt_scene->get_shadow_allocation();
		PackedInt64Array allocated;
		for (int i = 0; i < NEXTGI_SHADOW_DYNAMIC_BITS; i++) {
			allocated.push_back((allocation.used & (1u << i)) != 0 ? int64_t(allocation.masks[i]) : int64_t(-1));
		}
		counters["shadow_allocation"] = allocated;
		counters["shadow_allocation_generation"] = int64_t(allocation.generation);
		counters["shadow_alpha_bits"] = int64_t(rt_scene->get_shadow_alpha_bits());
		counters["shadow_only_instances"] = int64_t(rt_scene->get_stats().shadow_only_instances);
		counters["shadow_alpha_instances"] = int64_t(rt_scene->get_stats().shadow_alpha_instances);
		counters["shadow_unallocated_instances"] = int64_t(rt_scene->get_stats().shadow_unallocated_instances);
		counters["shadow_texture_entries"] = int64_t(rt_scene->get_stats().shadow_texture_entries);
		counters["shadow_extended_alpha_entries"] = int64_t(rt_scene->get_stats().shadow_extended_alpha_entries);
		counters["shadow_cut_entries"] = int64_t(rt_scene->get_stats().shadow_cut_entries);
		counters["shadow_retrace_entries"] = int64_t(rt_scene->get_stats().shadow_retrace_entries);
		counters["shadow_opaque_alpha_entries"] = int64_t(rt_scene->get_stats().shadow_opaque_alpha_entries);
		counters["rt_gpu_written_instances"] = int64_t(rt_scene->get_stats().gpu_written_instances);
		counters["shadow_word_misaligned"] = int64_t(rt_scene->get_shadow_word_misaligned());
		counters["shadow_texture_table"] = rt_scene->has_shadow_texture_table();
		counters["shadow_wants_retrace"] = rt_scene->wants_shadow_retrace();
		counters["hit_materials_created"] = int64_t(hit_materials_created);
		counters["hit_materials_live"] = hit_materials != nullptr;
		if (shadow_check != nullptr) {
			NextGIShadowCheck::fill_counters(counters);
		}
	}
	if (MeshStorage::get_singleton() != nullptr) {
		const MeshStorage::NextGIRTStats ms_stats = MeshStorage::get_singleton()->mesh_nextgi_get_rt_stats();
		counters["blas_bytes_compacted"] = int64_t(ms_stats.blas_bytes_compacted);
		counters["blas_bytes_uncompacted"] = int64_t(ms_stats.blas_bytes_uncompacted);
		counters["rt_arena_bytes"] = int64_t(ms_stats.rt_arena_bytes);
		counters["proxy_blas_bytes_compacted"] = int64_t(ms_stats.proxy_blas_bytes_compacted);
		counters["proxy_blas_bytes_uncompacted"] = int64_t(ms_stats.proxy_blas_bytes_uncompacted);
		counters["proxy_triangles"] = int64_t(ms_stats.proxy_triangles);
		counters["proxy_blas_parts"] = int64_t(ms_stats.proxy_blas_parts);
	}
	if (src != nullptr) {
		counters["src_capture_texels"] = int64_t(src->get_stats().capture_texels);
		counters["src_stage2_cards_captured"] = int64_t(src->get_stats().stage2_captured_card_count);
	}
	// GodotNext: nextgi_hit_groups (#130). Only while a consumer asks for the hit groups or a stream exists.
	if (MeshStorage::get_singleton() != nullptr && (get_hit_consumers() != 0 || MeshStorage::get_singleton()->mesh_nextgi_get_hit_attributes() || hit_materials != nullptr)) {
		const MeshStorage::NextGIRTStats ms_stats = MeshStorage::get_singleton()->mesh_nextgi_get_rt_stats();
		counters["rt_attribute_bytes"] = int64_t(ms_stats.rt_attribute_bytes);
		counters["rt_attribute_surfaces"] = int64_t(ms_stats.rt_attribute_surfaces);
		counters["hit_available"] = int64_t(hit_availability == NEXTGI_HIT_AVAILABLE ? 1 : 0);
		if (hit_materials != nullptr) {
			hit_materials->fill_counters(counters);
		}
	}
	if (relight != nullptr) {
		counters["src_relight_texels"] = int64_t(relight->get_last_texels());
		counters["src_shadow_rays"] = int64_t(relight->get_last_rays());
		counters["src_dirty_pages"] = int64_t(relight->get_dirty_pages());
		counters["src_max_relight_age_frames"] = int64_t(relight->get_max_relight_age());
		// GodotNext: timing_attribution (#310)
		counters["src_relight_sep_rays"] = int64_t(relight->get_last_sep_rays());
		counters["src_relight_wall_rays"] = int64_t(relight->get_last_wall_rays());
	}
	// GodotNext: timing_attribution (#310). Gated ray counts (0 when detail_timestamps is off).
	{
		uint64_t wrc_vis_rays = 0;
		uint64_t src_coarse_vis_rays = 0;
		if (gather != nullptr) {
			wrc_vis_rays += gather->get_last_wrc_vis_rays();
			src_coarse_vis_rays += gather->get_last_src_coarse_vis_rays();
		}
		if (front_layer != nullptr && front_layer->get_gather() != nullptr) {
			wrc_vis_rays += front_layer->get_gather()->get_last_wrc_vis_rays();
			src_coarse_vis_rays += front_layer->get_gather()->get_last_src_coarse_vis_rays();
		}
		if (hit_lighting != nullptr) {
			wrc_vis_rays += hit_lighting->get_last_wrc_vis_rays();
		}
		counters["wrc_vis_rays"] = int64_t(wrc_vis_rays);
		counters["src_coarse_vis_rays"] = int64_t(src_coarse_vis_rays);
	}
	// GodotNext: ps_voxel_lighting (#188)
	if (voxel_lighting != nullptr) {
		counters["voxel_lighting_retrace"] = int64_t(voxel_lighting->get_retrace_rays());
		counters["voxel_lighting_coverage_ppm"] = voxel_lighting->get_coverage_ppm();
		counters["voxel_lighting_volume_bytes"] = int64_t(voxel_lighting->get_allocated_bytes());
		counters["voxel_lighting_stored_hits"] = int64_t(voxel_lighting->get_stored_hits());
		counters["voxel_lighting_resampled_nonzero"] = int64_t(voxel_lighting->get_resampled_nonzero());
	}
	// GodotNext: ps_swrt_trace (#186)
	if (swrt_trace != nullptr) {
		// Gather and reflection rays; shadow rays are counted apart (one frame old).
		const NextGISWRTTrace::Counters swrt = swrt_trace->get_counters();
		counters["swrt_trace_steps"] = int64_t(swrt.steps);
		counters["swrt_trace_hits"] = int64_t(swrt.gather_hits + swrt.reflect_hits);
		counters["swrt_trace_misses"] = int64_t(swrt.gather_rays + swrt.reflect_rays) - int64_t(swrt.gather_hits + swrt.reflect_hits);
		counters["swrt_shadow_rays"] = int64_t(swrt.shadow_rays);
		counters["swrt_mode"] = int64_t(swrt_trace->get_mode());
	}
	// GodotNext: ps_lumen_lite (#183). Dispatches recorded in the last rendered frame, on either
	// tier. Lite records no gather and no reflection dispatch, only probe traces.
	counters["gather_dispatches"] = int64_t(gather_dispatches);
	counters["reflection_dispatches"] = int64_t(reflection_dispatches);
	counters["lite_probe_traces"] = int64_t(lite_probe_traces);
	// GodotNext: nextgi_hit_lighting (#129, #128)
	counters["hit_lighting_active"] = hit_lighting_last_active;
	counters["hit_lighting_reason"] = hit_lighting_last_active ? String("ACTIVE") : (hit_lighting_last_fallback ? String("HIT_LIGHTING_UNSUPPORTED") : String("SURFACE_CACHE"));
	counters["hit_lighting_translucent_instances"] = int64_t(rt_scene != nullptr ? rt_scene->get_translucent_instance_count() : 0u);
	counters["hit_lighting_gi_active"] = hit_lighting_gi_last_active;
	counters["hit_lighting_gi_reason"] = String(hit_lighting_gi_last_reason);
	counters["hit_lighting_gi_rays"] = int64_t(0);
	counters["hit_lighting_gi_marked_hits"] = int64_t(0);
	counters["hit_lighting_gi_sorted_hits"] = int64_t(0);
	counters["hit_lighting_gi_shadow_rays"] = int64_t(0);
	counters["hit_lighting_gi_dispatches"] = int64_t(0);
	if (hit_lighting != nullptr) {
		hit_lighting->fill_counters(counters, hit_lighting_gi_last_active);
	}
	// GodotNext: nextgi_world_cache (#294)
	counters["world_cache"] = world_cache_requested;
	counters["world_cache_active"] = is_world_cache_active();
	counters["world_cache_replaces_src"] = world_cache_replaces_src;
	counters["world_cache_reason"] = String(nextgi_world_cache_reason_name(NextGIWorldCacheReason(world_cache_last_reason)));
	counters["world_cache_src_allocated"] = src != nullptr || relight != nullptr;
	if (world_cache != nullptr) {
		world_cache->fill_counters(counters);
	} else {
		counters["world_cache_bytes"] = int64_t(0);
		counters["world_cache_dispatches"] = int64_t(0);
		counters["world_cache_paths_traced"] = int64_t(0);
		counters["world_cache_primary_hits"] = int64_t(0);
		counters["world_cache_bounce_hits"] = int64_t(0);
		counters["world_cache_cells_inserted"] = int64_t(0);
		counters["world_cache_cells_updated"] = int64_t(0);
		counters["world_cache_cells_active"] = int64_t(0);
		counters["world_cache_cells_evicted"] = int64_t(0);
		counters["world_cache_hash_collisions"] = int64_t(0);
		counters["world_cache_shadow_rays"] = int64_t(0);
	}
	// GodotNext: rt_shadows (#141). Standalone HWRT ray-traced shadows telemetry.
	if (rt_shadows != nullptr) {
		const NextGIRTShadows::ViewStats &rts = rt_shadows->get_last_stats();
		counters["rt_shadows_lights_traced"] = int64_t(rts.lights_traced);
		counters["rt_shadows_tiles_allocated"] = int64_t(rts.tiles_allocated);
		counters["rt_shadows_tile_budget"] = int64_t(rts.tile_budget);
		counters["rt_shadows_overflow_tiles"] = int64_t(rts.overflow_tiles);
		counters["rt_shadows_overflow_lights"] = int64_t(rts.overflow_lights);
		counters["rt_shadows_fallback_lights"] = int64_t(rts.fallback_lights);
		counters["rt_shadows_atlas_vram_bytes"] = int64_t(rts.atlas_vram_bytes);
	}
	return counters;
}

int NextGI::nextgi_multiview_choose_anchor(const ViewAnchorCandidate *p_views, uint32_t p_count, int p_previous) {
	if (p_views == nullptr || p_count == 0) {
		return -1;
	}
	// Keep last frame's anchor while it still renders, so the scenario center never flips.
	if (p_previous >= 0 && uint32_t(p_previous) < p_count && p_views[p_previous].valid) {
		return p_previous;
	}
	int best_attached = -1;
	int best_hint = -1;
	int best_area = -1;
	for (uint32_t i = 0; i < p_count; i++) {
		if (!p_views[i].valid) {
			continue;
		}
		if (p_views[i].screen_attached && (best_attached < 0 || p_views[i].area > p_views[best_attached].area)) {
			best_attached = int(i);
		}
		if (p_views[i].editor_hint && best_hint < 0) {
			best_hint = int(i);
		}
		if (best_area < 0 || p_views[i].area > p_views[best_area].area || (p_views[i].area == p_views[best_area].area && p_views[i].order < p_views[best_area].order)) {
			best_area = int(i);
		}
	}
	if (best_attached >= 0) {
		return best_attached;
	}
	if (best_hint >= 0) {
		return best_hint;
	}
	return best_area;
}

String NextGI::nextgi_multiview_pass_name(const String &p_name, uint32_t p_view, bool p_multiview) {
	if (!p_multiview) {
		return p_name;
	}
	String stripped = p_name;
	if (stripped.begins_with("NextGI:")) {
		stripped = stripped.substr(7).strip_edges();
	}
	return vformat("NextGI:View%d:%s", p_view, stripped);
}

bool NextGI::nextgi_multiview_should_run_scenario(uint64_t p_last_frame, uint64_t p_frame) {
	// Once per scenario per frame, whoever the first NextGI view is.
	return p_last_frame != p_frame;
}

NextGI::DebugViewId NextGI::debug_view_from_viewport(int p_viewport_debug_draw) {
	switch (static_cast<RSE::ViewportDebugDraw>(p_viewport_debug_draw)) {
		case RSE::VIEWPORT_DEBUG_DRAW_NEXTGI_TIER:
			return DEBUG_VIEW_TIER;
		case RSE::VIEWPORT_DEBUG_DRAW_NEXTGI_TLAS_HEAT:
			return DEBUG_VIEW_TLAS_HEAT;
		case RSE::VIEWPORT_DEBUG_DRAW_NEXTGI_BLAS_COST:
			return DEBUG_VIEW_BLAS_COST;
		case RSE::VIEWPORT_DEBUG_DRAW_NEXTGI_HIT_INSTANCE:
			return DEBUG_VIEW_HIT_INSTANCE;
		case RSE::VIEWPORT_DEBUG_DRAW_NEXTGI_RT_PROXY:
			return DEBUG_VIEW_RT_PROXY;
		case RSE::VIEWPORT_DEBUG_DRAW_NEXTGI_SRC_CARDS:
			return DEBUG_VIEW_SRC_CARDS;
		case RSE::VIEWPORT_DEBUG_DRAW_NEXTGI_WRC_PROBES:
			return DEBUG_VIEW_WRC_PROBES;
		case RSE::VIEWPORT_DEBUG_DRAW_NEXTGI_CARD_COVERAGE:
			return DEBUG_VIEW_CARD_COVERAGE;
		case RSE::VIEWPORT_DEBUG_DRAW_NEXTGI_SCREEN_PROBES:
			return DEBUG_VIEW_SCREEN_PROBES;
		case RSE::VIEWPORT_DEBUG_DRAW_NEXTGI_FALLBACK_REASONS:
			return DEBUG_VIEW_FALLBACK_REASONS;
		case RSE::VIEWPORT_DEBUG_DRAW_NEXTGI_DENOISE_RAW:
			return DEBUG_VIEW_DENOISE_RAW;
		case RSE::VIEWPORT_DEBUG_DRAW_NEXTGI_DENOISE_VARIANCE:
			return DEBUG_VIEW_DENOISE_VARIANCE;
		case RSE::VIEWPORT_DEBUG_DRAW_NEXTGI_DENOISE_HISTORY:
			return DEBUG_VIEW_DENOISE_HISTORY;
		case RSE::VIEWPORT_DEBUG_DRAW_NEXTGI_DENOISE_REJECTED:
			return DEBUG_VIEW_DENOISE_REJECTED;
		case RSE::VIEWPORT_DEBUG_DRAW_NEXTGI_DENOISE_DENOISED:
			return DEBUG_VIEW_DENOISE_DENOISED;
		case RSE::VIEWPORT_DEBUG_DRAW_NEXTGI_REFLECTION:
			return DEBUG_VIEW_REFLECTION;
		case RSE::VIEWPORT_DEBUG_DRAW_NEXTGI_SPECULAR_HIT:
			return DEBUG_VIEW_SPECULAR_HIT;
		case RSE::VIEWPORT_DEBUG_DRAW_NEXTGI_SPECULAR_RAW:
			return DEBUG_VIEW_SPECULAR_RAW;
		case RSE::VIEWPORT_DEBUG_DRAW_NEXTGI_SPECULAR_VARIANCE:
			return DEBUG_VIEW_SPECULAR_VARIANCE;
		case RSE::VIEWPORT_DEBUG_DRAW_NEXTGI_SPECULAR_HISTORY:
			return DEBUG_VIEW_SPECULAR_HISTORY;
		case RSE::VIEWPORT_DEBUG_DRAW_NEXTGI_SPECULAR_REJECTED:
			return DEBUG_VIEW_SPECULAR_REJECTED;
		case RSE::VIEWPORT_DEBUG_DRAW_NEXTGI_SPECULAR_DENOISED:
			return DEBUG_VIEW_SPECULAR_DENOISED;
		case RSE::VIEWPORT_DEBUG_DRAW_NEXTGI_LITE_PROBES:
			return DEBUG_VIEW_LITE_PROBES;
		case RSE::VIEWPORT_DEBUG_DRAW_NEXTGI_WORLD_CACHE:
			return DEBUG_VIEW_WORLD_CACHE;
		default:
			return DEBUG_VIEW_MAX;
	}
}

NextGI::DebugView NextGI::resolve_debug_view(DebugViewId p_view, const TierResult &p_result) {
	DebugView view;
	if (p_view == DEBUG_VIEW_TIER) {
		view.has_data = true;
		view.tint = p_result.tier == TIER_HWRT ? debug_tint_hwrt() : debug_tint_fallback();
		view.label = vformat("%s %s", get_tier_display_name(p_result), get_reason_name(p_result.reason));
		return view;
	}

	view.has_data = false;
	view.tint = debug_tint_no_data();
	view.label = "no data";
	if (p_view >= DEBUG_VIEW_DENOISE_RAW && p_view <= DEBUG_VIEW_DENOISE_DENOISED) {
		// The denoise passes write these sources; the renderer copies the texture for the view.
		static const char *const denoise_labels[] = {
			"denoise raw",
			"denoise variance",
			"denoise history length",
			"denoise rejected history",
			"denoise result",
		};
		view.label = denoise_labels[p_view - DEBUG_VIEW_DENOISE_RAW];
	}
	if (p_view == DEBUG_VIEW_REFLECTION) {
		view.label = "reflection only";
	}
	if (p_view == DEBUG_VIEW_SPECULAR_HIT) {
		view.label = "specular hit distance";
	}
	if (p_view == DEBUG_VIEW_SPECULAR_RAW) {
		view.label = "specular raw";
	}
	if (p_view == DEBUG_VIEW_SPECULAR_VARIANCE) {
		view.label = "specular variance";
	}
	if (p_view == DEBUG_VIEW_SPECULAR_HISTORY) {
		view.label = "specular history length";
	}
	if (p_view == DEBUG_VIEW_SPECULAR_REJECTED) {
		view.label = "specular rejected history";
	}
	if (p_view == DEBUG_VIEW_SPECULAR_DENOISED) {
		view.label = "specular denoised";
	}
	if (p_view == DEBUG_VIEW_FALLBACK_REASONS) {
		// The per-instance reasons are the legend of this view. They are not tier reasons.
		view.label = "no data: NOT_IN_RT_SCENE, RT_INSTANCE_CAP, RT_DYNAMIC_EXCLUDED";
	}
	if (p_view == DEBUG_VIEW_LITE_PROBES) {
		view.label = "lite probes";
	}
	if (p_view == DEBUG_VIEW_WORLD_CACHE) {
		view.label = "world cache";
	}
	return view;
}

bool NextGI::is_tier_reason_name(const String &p_name) {
	for (int i = 0; i < TIER_REASON_MAX; i++) {
		if (p_name == _nextgi_reason_names[i]) {
			return true;
		}
	}
	return false;
}

Vector<String> NextGI::get_instance_fallback_reason_names() {
	Vector<String> names;
	names.push_back("NOT_IN_RT_SCENE");
	names.push_back("RT_INSTANCE_CAP");
	names.push_back("RT_DYNAMIC_EXCLUDED");
	names.push_back("ALPHA_TESTED_RT_EXCLUDED");
	return names;
}

Dictionary NextGI::get_tier_info() const {
	Dictionary info;
	info["tier"] = get_tier_name(result.tier);
	info["reason"] = get_reason_name(result.reason);
	const bool active = result.tier == TIER_HWRT || result.tier == TIER_SOFTWARE;
	info["quality"] = active ? get_quality_name(resolve_quality(quality_setting)) : String("NONE");
	info["ray_query_shaders_initialized"] = ray_query_shaders_initialized;
	// GodotNext: nextgi_ray_query_census (#186). Ray-query ShaderRD versions created by this
	// process, and since begin_frame() last saw a tier change.
	info["ray_query_shader_versions"] = int64_t(ShaderRD::get_ray_query_versions_created());
	info["ray_query_shader_versions_since_tier"] = int64_t(get_ray_query_versions_since_tier());
	// GodotNext: nextgi_frame_tier (#186). Stays 0: a tier change applies at a frame's start.
	info["mid_frame_tier_changes"] = int64_t(mid_frame_tier_changes);
	// GodotNext: nextgi_hit_groups (#130). Why the material hit groups do or do not run. Without a consumer
	// that is known at once; otherwise it is what the last frame block found.
	// GodotNext: nextgi_hwrt_mode (#286). The settings' reason is known at once too; each consumer's reason in
	// the Hardware Ray Tracing Mode, the hit groups' consumers being the features that need them.
	const NextGIHitAvailability hit_settings = nextgi_hit_setting_availability(get_hit_consumers(), NextGIHitMode(hit_mode));
	info["hit_groups"] = nextgi_hit_availability_name(hit_settings != NEXTGI_HIT_AVAILABLE ? hit_settings : NextGIHitAvailability(hit_availability));
	info["hardware_ray_tracing_mode"] = nextgi_hit_mode_name(NextGIHitMode(hit_mode));
	// GodotNext: nextgi_hit_lighting (#129, #128)
	info["ray_lighting_mode"] = String(nextgi_ray_lighting_mode_name(NextGIRayLightingMode(hit_lighting_last_requested)));
	info["ray_lighting_mode_effective"] = String(nextgi_ray_lighting_mode_name(NextGIRayLightingMode(hit_lighting_last_effective)));
	info["hit_lighting_active"] = hit_lighting_last_active;
	info["hit_lighting_reason"] = hit_lighting_last_active ? String("ACTIVE") : (hit_lighting_last_fallback ? String("HIT_LIGHTING_UNSUPPORTED") : String("SURFACE_CACHE"));
	info["hit_lighting_ser"] = hit_materials != nullptr && hit_materials->has_hit_lighting_ser();
	info["hit_lighting_ser_mode"] = String(hit_materials != nullptr ? hit_materials->get_hit_lighting_ser_mode() : "NONE");
	info["max_reflection_bounces"] = int64_t(read_max_reflection_bounces());
	info["hit_lighting_gi"] = read_hit_lighting_gi();
	info["hit_lighting_gi_active"] = hit_lighting_gi_last_active;
	info["hit_lighting_gi_reason"] = String(hit_lighting_gi_last_reason);
	info["hit_lighting_gi_rays"] = int64_t(hit_lighting != nullptr && hit_lighting_gi_last_active ? hit_lighting->get_counters().last_gi_shaded_hits : 0u);
	info["hit_lighting_gi_marked_hits"] = int64_t(hit_lighting != nullptr && hit_lighting_gi_last_active ? hit_lighting->get_counters().last_gi_marked_hits : 0u);
	info["hit_lighting_gi_shadow_rays"] = int64_t(hit_lighting != nullptr && hit_lighting_gi_last_active ? hit_lighting->get_counters().last_gi_shadow_rays : 0u);
	info["hit_lighting_gi_dispatches"] = int64_t(hit_lighting != nullptr ? hit_lighting->get_counters().gi_dispatches : 0u);
	// GodotNext: nextgi_world_cache (#294)
	info["world_cache"] = world_cache_requested;
	info["world_cache_active"] = is_world_cache_active();
	info["world_cache_replaces_src"] = world_cache_replaces_src;
	info["world_cache_reason"] = String(nextgi_world_cache_reason_name(NextGIWorldCacheReason(world_cache_last_reason)));
	info["world_cache_src_allocated"] = src != nullptr || relight != nullptr;
	if (world_cache != nullptr) {
		world_cache->fill_info(info);
	} else {
		info["world_cache_bytes"] = int64_t(0);
		info["world_cache_dispatches"] = int64_t(0);
	}
	{
		Dictionary by_consumer;
		by_consumer["hit_lighting"] = nextgi_hit_availability_name(NextGIHitAvailability(get_hit_availability_for(NEXTGI_HIT_CONSUMER_HIT_LIGHTING)));
		by_consumer["translucency"] = nextgi_hit_availability_name(NextGIHitAvailability(get_hit_availability_for(NEXTGI_HIT_CONSUMER_TRANSLUCENCY)));
		by_consumer["far_field"] = nextgi_hit_availability_name(NextGIHitAvailability(get_hit_availability_for(NEXTGI_HIT_CONSUMER_FAR_FIELD)));
		by_consumer["material_retrace"] = nextgi_hit_availability_name(NextGIHitAvailability(get_hit_availability_for(NEXTGI_HIT_CONSUMER_MATERIAL_RETRACE)));
		by_consumer["check"] = nextgi_hit_availability_name(NextGIHitAvailability(get_hit_availability_for(NEXTGI_HIT_CONSUMER_CHECK)));
		// GodotNext: path_tracer (#167)
		by_consumer["path_tracer"] = nextgi_hit_availability_name(NextGIHitAvailability(get_hit_availability_for(NEXTGI_HIT_CONSUMER_PATH_TRACER)));
		// GodotNext: nextgi_world_cache (#294)
		by_consumer["world_cache"] = nextgi_hit_availability_name(NextGIHitAvailability(get_hit_availability_for(NEXTGI_HIT_CONSUMER_WORLD_CACHE)));
		info["hit_groups_by_consumer"] = by_consumer;
	}
	info["rough_reflection_mip_count"] = int64_t(rough_reflection_mip_count);
	// GodotNext: nextgi_rt_scene
	if (rt_scene != nullptr) {
		const NextGIRTScene::Stats &rt_stats = rt_scene->get_stats();
		info["rt_fed_instance_count"] = int64_t(rt_stats.fed_instance_count);
		info["rt_instance_count"] = int64_t(rt_stats.instance_count);
		info["rt_blas_build_count"] = int64_t(rt_stats.blas_build_count);
		info["rt_blas_build_triangles"] = int64_t(rt_stats.blas_build_triangles);
		info["rt_compaction_copies"] = int64_t(rt_stats.compaction_copies);
		info["rt_refit_triangles"] = int64_t(rt_stats.refit_triangles);
		// GodotNext: nextgi_skinned_actors (#59).
		info["rt_skinned_instances"] = int64_t(rt_stats.skinned_instances);
		info["rt_skinned_refit_triangles"] = int64_t(rt_stats.skinned_refit_triangles);
		info["rt_skinned_build_triangles"] = int64_t(rt_stats.skinned_build_triangles);
		// GodotNext: nextgeo_vertex_offset (#164).
		info["rt_vertex_offset_instances"] = int64_t(rt_stats.vertex_offset_instances);
		info["rt_vertex_offset_refit_triangles"] = int64_t(rt_stats.vertex_offset_refit_triangles);
		info["rt_vertex_offset_build_triangles"] = int64_t(rt_stats.vertex_offset_build_triangles);
		info["rt_as_bytes"] = int64_t(rt_stats.as_bytes);
		// GodotNext: nextgi_as_admission (#334).
		info["rt_as_admission_refusals"] = int64_t(rt_stats.as_admission_refusals);
		info["rt_as_admission_reserved_bytes"] = int64_t(rt_stats.as_admission_reserved_bytes);
		info["rt_as_held_dirty_bytes"] = int64_t(rt_stats.as_held_dirty_bytes);
		info["rt_tlas_fill_ms"] = rt_stats.tlas_fill_ms;
		info["rt_scene_update_ms"] = rt_stats.scene_update_ms;
		info["rt_tlas_build_count"] = int64_t(rt_stats.tlas_build_count);
		// GodotNext: nextgi_tlas_skip_refit (#316).
		info["rt_tlas_refit_count"] = int64_t(rt_stats.tlas_refit_count);
		info["rt_tlas_skip_count"] = int64_t(rt_stats.tlas_skip_count);
		info["rt_as_memory_exceeded"] = rt_scene->is_as_memory_exceeded();
		// GodotNext: nextgeo_rt_native (#156). Native Nanite RT (EXPERIMENTAL); the keys exist only in
		// native mode.
		info["nextgeo_ray_tracing_mode"] = rt_scene->get_native() != nullptr ? String("native") : String("fallback");
		if (rt_scene->get_native() != nullptr) {
			const NextGIRTNative::Stats &native = rt_scene->get_native()->get_stats();
			info["rt_native_buckets"] = int64_t(native.buckets);
			info["rt_native_current_sets"] = int64_t(native.current_sets);
			info["rt_native_pending_sets"] = int64_t(native.pending_sets);
			info["rt_native_parts"] = int64_t(native.parts);
			info["rt_native_triangles"] = int64_t(native.triangles);
			info["rt_native_blas_bytes"] = int64_t(native.blas_bytes);
			info["rt_native_build_bytes"] = int64_t(native.build_bytes);
			info["rt_native_fallback_bytes"] = int64_t(native.fallback_bytes);
			info["rt_native_fallback_compacted_bytes"] = int64_t(native.fallback_compacted_bytes);
			info["rt_native_memory_cap_bytes"] = int64_t(native.memory_cap_bytes);
			info["rt_native_as_budget_bytes"] = int64_t(MIN(native.as_budget_bytes, uint64_t(INT64_MAX)));
			info["rt_native_as_proxy_bytes"] = int64_t(native.as_proxy_bytes);
			info["rt_native_coarser_sets"] = int64_t(native.coarser_sets);
			info["rt_native_cap_releases"] = int64_t(native.cap_releases);
			info["rt_native_band_mask"] = int64_t(native.band_mask);
			info["rt_native_shared_buckets"] = int64_t(native.shared_buckets);
			info["rt_native_last_refusal_band"] = int64_t(native.last_refusal_band);
			info["rt_native_last_refusal_triangles"] = int64_t(native.last_refusal_triangles);
			info["rt_native_last_refusal_bytes"] = int64_t(native.last_refusal_bytes);
			info["rt_native_last_refusal_headroom"] = int64_t(native.last_refusal_headroom);
			info["rt_native_instances"] = int64_t(native.instances_band);
			info["rt_native_previous_instances"] = int64_t(native.instances_previous);
			info["rt_native_proxy_instances"] = int64_t(native.instances_proxy);
			info["rt_native_traced_triangles_max"] = int64_t(native.traced_triangles_max);
			info["rt_native_traced_triangles_min"] = int64_t(native.traced_triangles_min);
			info["rt_native_excluded_skinned"] = int64_t(native.excluded[NEXTGEO_RT_NATIVE_EXCLUDED_SKINNED]);
			info["rt_native_excluded_vertex_offset"] = int64_t(native.excluded[NEXTGEO_RT_NATIVE_EXCLUDED_VERTEX_OFFSET]);
			info["rt_native_excluded_legacy_surfaces"] = int64_t(native.excluded[NEXTGEO_RT_NATIVE_EXCLUDED_LEGACY_SURFACES]);
			info["rt_native_coarse_buckets"] = int64_t(native.coarse_buckets);
			info["rt_native_memory_refusals"] = int64_t(native.memory_refusals);
			info["rt_native_reclaims"] = int64_t(native.reclaims);
			info["rt_native_build_triangles"] = int64_t(native.build_triangles);
			info["rt_native_build_count"] = int64_t(native.build_count);
			info["rt_native_rebuild_cap"] = int64_t(NEXTGEO_RT_NATIVE_REBUILD_TRIANGLE_CAP);
			info["rt_native_extract_triangles"] = int64_t(native.extract_triangles);
			info["rt_native_extract_count"] = int64_t(native.extract_count);
			info["rt_native_swaps"] = int64_t(native.swaps);
			info["rt_native_compactions"] = int64_t(native.compactions);
			info["rt_native_no_card_triangles"] = int64_t(native.no_card_triangles);
			info["rt_native_chosen_card_triangles"] = int64_t(native.chosen_card_triangles);
			info["rt_native_card_meshes"] = int64_t(native.card_meshes);
			info["rt_native_direct_card_meshes"] = int64_t(native.direct_card_meshes);
			info["rt_native_proxy_card_meshes"] = int64_t(native.proxy_card_meshes);
			info["rt_native_proxy_card_triangles"] = int64_t(native.proxy_card_triangles);
		}
		if (rt_scene->get_far_field() != nullptr) {
			const NextGIFarField::Stats &far_stats = rt_scene->get_far_field()->get_stats();
			info["far_field_cell_count"] = int64_t(far_stats.cell_count);
			info["far_field_pending_count"] = int64_t(far_stats.pending_count);
			info["far_field_proxy_bytes"] = int64_t(far_stats.proxy_bytes);
			info["far_field_budget_exceeded"] = far_stats.budget_exceeded;
			info["far_field_tlas_build_count"] = int64_t(far_stats.tlas_build_count);
			info["far_field_trace_ready"] = rt_scene->get_far_field()->is_trace_ready();
			info["far_field_near_cap"] = int64_t(NEXTGI_RT_TLAS_CAPACITY);
			info["far_field_occlusion_only"] = bool(GLOBAL_GET("rendering/global_illumination/nextgi/far_field_occlusion_only"));
		}
		if (bool(GLOBAL_GET("rendering/global_illumination/nextgi/debug/global_sdf"))) {
			info.merge(rt_scene->get_global_sdf_debug());
		}
		// GodotNext: ps_mesh_sdf_atlas (#185).
		if (MeshStorage::get_singleton() != nullptr) {
			NextGISDFAtlas &sdf_atlas = MeshStorage::get_singleton()->get_sdf_atlas();
			info["mesh_sdf_resident_bytes"] = int64_t(sdf_atlas.get_resident_bytes());
			info["mesh_sdf_pool_used"] = int64_t(sdf_atlas.get_pool_used());
			info["mesh_sdf_pool_capacity"] = int64_t(sdf_atlas.get_pool_capacity());
			info["mesh_sdf_jobs"] = int64_t(MeshStorage::get_singleton()->get_sdf_job_count());
			info["mesh_sdf_pending"] = int64_t(MeshStorage::get_singleton()->get_sdf_pending_count());
			if (rt_scene != nullptr) {
				const NextGISDFInstances &sdf_instances = rt_scene->get_sdf_instances();
				info["sdf_instance_count"] = int64_t(sdf_instances.get_count());
				info["sdf_unsupported_deformation"] = int64_t(sdf_instances.get_reason_count(NEXTGI_SDF_UNSUPPORTED_DEFORMATION));
				info["sdf_no_field"] = int64_t(sdf_instances.get_reason_count(NEXTGI_SDF_NO_FIELD));
			}
		}
	} else {
		// GodotNext: nextgi_as_admission (#334). Without an RT scene nothing is admitted.
		info["rt_as_admission_refusals"] = int64_t(0);
		info["rt_as_admission_reserved_bytes"] = int64_t(0);
		info["rt_as_held_dirty_bytes"] = int64_t(0);
	}
	// GodotNext: p6f_nv_rt (#90). Vendor-optional NVIDIA cluster AS + partitioned TLAS and 2-state OMM state.
	{
		const bool clas_setting = bool(GLOBAL_GET("rendering/global_illumination/nextgi/vendor/nv_cluster_rt"));
		const bool omm_setting = bool(GLOBAL_GET("rendering/global_illumination/nextgi/vendor/nv_opacity_micromap"));
		const uint64_t clas_budget = uint64_t(MAX(16, int(GLOBAL_GET("rendering/global_illumination/nextgi/vendor/nv_cluster_rt_budget_mib")))) * 1024ull * 1024ull;
		const bool has_clas = RD::get_singleton() != nullptr && RD::get_singleton()->has_feature(RD::SUPPORTS_CLUSTER_ACCELERATION_STRUCTURE);
		const bool has_ptlas = RD::get_singleton() != nullptr && RD::get_singleton()->has_feature(RD::SUPPORTS_PARTITIONED_ACCELERATION_STRUCTURE);
		const bool has_omm = RD::get_singleton() != nullptr && RD::get_singleton()->has_feature(RD::SUPPORTS_OPACITY_MICROMAP);
		info["nv_cluster_rt"] = clas_setting;
		info["nv_opacity_micromap"] = omm_setting;
		info["supports_cluster_as"] = has_clas;
		info["supports_partitioned_as"] = has_ptlas;
		info["supports_opacity_micromap"] = has_omm;
		if (rt_scene != nullptr) {
			const NextGIRTScene::Stats &rt_stats = rt_scene->get_stats();
			info["nv_cluster_rt_active"] = rt_stats.nv_cluster_rt_active;
			info["nv_cluster_rt_reason"] = String(nextgi_vendor_tier_reason_name(NextGIVendorTierReason(rt_stats.nv_cluster_rt_reason)));
			info["clas_memory_bytes"] = int64_t(rt_stats.clas_memory_bytes);
			info["clas_budget_bytes"] = int64_t(rt_stats.clas_budget_bytes);
			info["clas_cluster_count"] = int64_t(rt_stats.clas_cluster_count);
			info["clas_blas_count"] = int64_t(rt_stats.clas_blas_count);
			info["clas_fallback_instances"] = int64_t(rt_stats.clas_fallback_instances);
			info["ptlas_partition_count"] = int64_t(rt_stats.ptlas_partition_count);
			info["ptlas_updated_partitions"] = int64_t(rt_stats.ptlas_updated_partitions);
			info["nv_opacity_micromap_active"] = rt_stats.nv_opacity_micromap_active;
			info["nv_opacity_micromap_reason"] = String(nextgi_vendor_tier_reason_name(NextGIVendorTierReason(rt_stats.nv_opacity_micromap_reason)));
			info["omm_count"] = int64_t(rt_stats.omm_count);
			info["omm_admitted_surfaces"] = int64_t(rt_stats.omm_admitted_surfaces);
			info["omm_memory_bytes"] = int64_t(rt_stats.omm_memory_bytes);
		} else {
			const NextGIVendorTierDecision clas_dec = nextgi_resolve_vendor_tier(clas_setting, false, has_clas && has_ptlas, true);
			const NextGIVendorTierDecision omm_dec = nextgi_resolve_vendor_tier(omm_setting, false, has_omm, true);
			info["nv_cluster_rt_active"] = false;
			info["nv_cluster_rt_reason"] = String(nextgi_vendor_tier_reason_name(clas_dec.reason));
			info["clas_memory_bytes"] = int64_t(0);
			info["clas_budget_bytes"] = int64_t(clas_budget);
			info["clas_cluster_count"] = int64_t(0);
			info["clas_blas_count"] = int64_t(0);
			info["clas_fallback_instances"] = int64_t(0);
			info["ptlas_partition_count"] = int64_t(0);
			info["ptlas_updated_partitions"] = int64_t(0);
			info["nv_opacity_micromap_active"] = false;
			info["nv_opacity_micromap_reason"] = String(nextgi_vendor_tier_reason_name(omm_dec.reason));
			info["omm_count"] = int64_t(0);
			info["omm_admitted_surfaces"] = int64_t(0);
			info["omm_memory_bytes"] = int64_t(0);
		}
	}
	if (MeshStorage::get_singleton() != nullptr) {
		const MeshStorage::NextGIRTStats ms_stats = MeshStorage::get_singleton()->mesh_nextgi_get_rt_stats();
		info["blas_bytes_compacted"] = int64_t(ms_stats.blas_bytes_compacted);
		info["blas_bytes_uncompacted"] = int64_t(ms_stats.blas_bytes_uncompacted);
		info["rt_arena_bytes"] = int64_t(ms_stats.rt_arena_bytes);
		info["proxy_blas_bytes_compacted"] = int64_t(ms_stats.proxy_blas_bytes_compacted);
		info["proxy_blas_bytes_uncompacted"] = int64_t(ms_stats.proxy_blas_bytes_uncompacted);
		info["proxy_triangles"] = int64_t(ms_stats.proxy_triangles);
		info["proxy_blas_parts"] = int64_t(ms_stats.proxy_blas_parts);
		// GodotNext: sdf_keep_on_edit (#252). Vertex-region updates that kept a mesh's field, on
		// either tier.
		info["mesh_sdf_kept_after_update"] = int64_t(MeshStorage::get_singleton()->get_sdf_atlas().get_kept_vertex_updates());
	}
	// GodotNext: nextgi_src_cards
	if (src != nullptr) {
		src->fill_info(info);
	}
	if (relight != nullptr) {
		relight->fill_info(info);
	}
	if (gather != nullptr) {
		gather->fill_info(info);
	}
	if (reference != nullptr) {
		reference->fill_info(info);
	}
	// GodotNext: ps_swrt_trace (#186)
	if (swrt_trace != nullptr) {
		swrt_trace->fill_info(info);
	}
	// GodotNext: nextgi_wrc_per_view (#253). The views' WRCs, and the counters of the last update.
	NextGIWRC::fill_views_info(info);
	if (front_layer != nullptr) {
		front_layer->fill_info(info);
	}
	// GodotNext: ps_voxel_lighting (#188)
	if (voxel_lighting != nullptr) {
		voxel_lighting->fill_info(info);
	}
	// The pre-render hook used to report "none". The frame block's relight slot reports its name.
	info["voxel_lighting_slot"] = voxel_lighting_slot;
	_append_swrt_info(info);
	// GodotNext: ps_lumen_lite (#183, #186). Per-view Lite fields alive; each is freed with its view.
	info["lite_view_fields"] = int64_t(NextGIIrradianceField::ViewField::get_alive_count());
	// GodotNext: ps_tier_rule (#187). A runtime request held until the next start.
	if (hwrt_setting_pending) {
		info["hardware_ray_tracing_pending"] = int(pending_hwrt_setting);
	}
	return info;
}

// GodotNext: path_tracer (#167)
void NextGI::_render_path_tracer(RenderDataRD *p_render_data, bool p_hwrt_frame) {
	Ref<RenderSceneBuffersRD> rb = p_render_data->render_buffers;
	if (rb.is_null()) {
		return;
	}
	const PathTracerSettings settings = PathTracer::get_settings(rb.ptr());
	if (!settings.enabled) {
		if (PathTracer::get_view(rb.ptr(), false) != nullptr) {
			PathTracer::set_status(rb.ptr(), PATH_TRACER_STATUS_OFF);
		}
		return;
	}
	path_tracer_request_frame = RSG::rasterizer != nullptr ? RSG::rasterizer->get_frame_number() : 0;
	if (!p_hwrt_frame || rt_scene == nullptr) {
		PathTracer::set_status(rb.ptr(), PATH_TRACER_STATUS_NOT_HWRT);
		return;
	}
	if (path_tracer == nullptr) {
		path_tracer = memnew(PathTracer);
	}
	// The hit groups only while they run for the path tracer (#286: at Full; in Simplified Material they may run for
	// the check alone, without material groups). PathTracer traces them only with current records.
	const bool hit_groups = get_hit_availability_for(NEXTGI_HIT_CONSUMER_PATH_TRACER) == NEXTGI_HIT_AVAILABLE;
	path_tracer->render(p_render_data, rt_scene, hit_groups ? hit_materials : nullptr);
}

void NextGI::composite_path_tracer(RenderSceneBuffersRD *p_render_buffers, RID p_color, bool p_frame_block) {
	if (p_render_buffers == nullptr || !PathTracer::get_settings(p_render_buffers).enabled) {
		if (p_render_buffers != nullptr && PathTracer::get_view(p_render_buffers, false) != nullptr) {
			PathTracer::set_status(p_render_buffers, PATH_TRACER_STATUS_OFF);
		}
		return;
	}
	if (!p_frame_block) {
		// No frame block, no TLAS: the environment's NextGI is off (or this view is not one NextGI renders).
		PathTracer::set_status(p_render_buffers, PATH_TRACER_STATUS_NO_NEXTGI);
		return;
	}
	if (path_tracer != nullptr) {
		path_tracer->composite(p_render_buffers, p_color);
	}
}

void NextGI::composite_reference(RID p_color) {
	if (int(GLOBAL_GET("rendering/global_illumination/nextgi/debug/reference_mode")) == 0) {
		return;
	}
	// The frame block does not run when the HWRT tier is inactive, so this is the path that logs that case.
	if (reference == nullptr) {
		reference = memnew(NextGIReference);
	}
	reference->composite(p_color);
}

RID NextGI::get_specular_filter_debug_texture(DebugViewId p_view) const {
	return gather != nullptr ? gather->get_specular_filter_debug_texture(int(p_view)) : RID();
}

RID NextGI::get_specular_debug_texture() const {
	return gather != nullptr ? gather->get_specular_debug_texture() : RID();
}

RID NextGI::get_denoise_debug_texture(DebugViewId p_view) const {
	return gather != nullptr ? gather->get_debug_texture(int(p_view)) : RID();
}

RID NextGI::get_lite_debug_texture(RenderSceneBuffersRD *p_render_buffers) const {
	// GodotNext: ps_lumen_lite (#183, #186). Each view's own field.
	return NextGIIrradianceField::get_debug_texture(p_render_buffers);
}

NextGIIrradianceField *NextGI::ensure_irradiance_field() {
	if (irradiance_field == nullptr) {
		irradiance_field = memnew(NextGIIrradianceField);
	}
	return irradiance_field;
}

void NextGI::_gather(RenderDataRD *p_render_data) {
	if (gather != nullptr) {
		gather->gather(p_render_data, !is_reflections_only());
	}
}

void NextGI::_integrate(RenderDataRD *p_render_data, bool p_clear_ambient_if_skipped) {
	if (gather != nullptr) {
		gather->integrate(p_render_data);
	}
	Ref<RenderSceneBuffersRD> rb = p_render_data->render_buffers;
	// GodotNext: nextgi_overhead (#316 item 4). Only clear RB_TEX_AMBIENT when gather/integrate
	// skipped writing it; do so before mipmap generation so mips 1..N stay consistent.
	if (p_clear_ambient_if_skipped && rb.is_valid() && rb->has_texture(RB_SCOPE_GI, RB_TEX_AMBIENT)) {
		_clear_gi_buffers(rb.ptr());
	}
	if (rb.is_null() || is_reflections_only() || is_reflections_enabled()) {
		return;
	}
	RendererSceneRenderRD *scene = RendererSceneRenderRD::get_singleton();
	ERR_FAIL_NULL(scene);
	const uint32_t layers = rb->get_view_count();
	const uint32_t mipmaps = rb->get_texture_format(RB_SCOPE_GI, RB_TEX_AMBIENT).mipmaps;
	if (layers > 0 && mipmaps > 1) {
		RENDER_TIMESTAMP_DETAIL("NextGI: Integration: Ambient mipmaps");
	}
	for (uint32_t layer = 0; layer < layers; layer++) {
		RID source = rb->get_texture_slice(RB_SCOPE_GI, RB_TEX_AMBIENT, layer, 0);
		for (uint32_t mip = 1; mip < mipmaps; mip++) {
			const RID destination = rb->get_texture_slice(RB_SCOPE_GI, RB_TEX_AMBIENT, layer, mip);
			scene->get_copy_effects()->make_mipmap(source, destination, rb->get_texture_slice_size(RB_SCOPE_GI, RB_TEX_AMBIENT, mip));
			source = destination;
		}
	}
}

void NextGI::_relight_src(RenderDataRD *p_render_data) {
	if (relight != nullptr) {
		RENDER_TIMESTAMP_DETAIL("NextGI: SRC relight: Relight");
		relight->relight(p_render_data);
	}
	// GodotNext: ps_voxel_lighting (#188, #316). Line 2b after this frame's relight. On HWRT, voxel
	// lighting runs only when a debug setting requests it (no production HWRT shader reads the volume).
	if (_should_run_voxel_lighting()) {
		RENDER_TIMESTAMP_DETAIL("NextGI: SRC relight: Voxel lighting");
	}
	update_voxel_lighting(p_render_data);
	// GodotNext: ps_voxel_lighting (#188). AS updates filled the scene params before this shade.
	// Rewrite them so the WRC and the gather trace this frame's clipmaps and volume. The relight's
	// shadow rays were recorded first and march the global SDF; they do not sample the volume.
	if (result.tier == TIER_SOFTWARE && swrt_trace != nullptr) {
		swrt_trace->prepare_scene_params(voxel_lighting);
	}
}

// GodotNext: nextgi_frame_tier (#186)
void NextGI::begin_frame(uint64_t p_frame) {
	if (frame_tier_valid && p_frame == frame_tier_frame) {
		return;
	}
	frame_tier_frame = p_frame;
	// GodotNext: nextgi_hit_groups (#130). Also on frames without a frame block (NextGI turned off in the
	// environment first): once no consumer asks for them, or off the hardware tier, nothing is kept.
	_release_unused_hit_materials();
	if (budget_pending && p_frame > budget_frame) {
		budget_pending = false;
		// Only the budget comes from the noted frame; a later hardware_ray_tracing change stays.
		TierInputs applied = inputs;
		applied.as_memory_ok = pending_inputs.as_memory_ok;
		String line;
		if (update_tier(applied, quality_setting, line)) {
			log_tier_selection(line);
		}
	}
	if (frame_tier_valid && frame_tier == result.tier) {
		return;
	}
	// A tier change drops the previous tier's volume and tracer before any consumer of the frame.
	if (voxel_lighting != nullptr) {
		memdelete(voxel_lighting);
		voxel_lighting = nullptr;
	}
	if (swrt_trace != nullptr) {
		memdelete(swrt_trace);
		swrt_trace = nullptr;
	}
	// GodotNext: nextgi_world_cache (#294). A tier change releases World Cache GPU buffers.
	_free_world_cache();
	world_cache_replaces_src = false;
	voxel_lighting_frame = UINT64_MAX;
	voxel_lighting_slot = "none";
	ray_query_versions_at_tier = ShaderRD::get_ray_query_versions_created();
	_ensure_rt_scene();
	frame_tier = result.tier;
	frame_tier_valid = true;
	frame_tier_changes++;
}

void NextGI::note_as_memory_budget(bool p_ok, uint64_t p_frame) {
	if (p_ok == inputs.as_memory_ok) {
		budget_pending = false; // Back within the budget before the change applied.
		return;
	}
	if (budget_pending && pending_inputs.as_memory_ok == p_ok) {
		return; // Already noted on an earlier frame.
	}
	pending_inputs = inputs;
	pending_inputs.as_memory_ok = p_ok;
	budget_pending = true;
	budget_frame = p_frame;
}

uint64_t NextGI::get_ray_query_versions_since_tier() const {
	return ShaderRD::get_ray_query_versions_created() - ray_query_versions_at_tier;
}

String NextGI::get_active_slot_name() const {
	return active_slot > PASS_SLOT_BEGIN && active_slot < PASS_SLOT_END ? String(PASS_SLOTS[active_slot].name) : String("none");
}

// GodotNext: ps_voxel_lighting (#188, #316).
bool NextGI::_should_run_voxel_lighting() const {
	bool debug_on_hwrt = false;
	bool debug_readback = false;
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (ps != nullptr) {
		if (ps->has_setting("rendering/global_illumination/nextgi/debug/voxel_lighting_on_hwrt")) {
			debug_on_hwrt = bool(ps->get_setting("rendering/global_illumination/nextgi/debug/voxel_lighting_on_hwrt"));
		}
		if (ps->has_setting("rendering/global_illumination/nextgi/debug/voxel_lighting_readback")) {
			debug_readback = bool(ps->get_setting("rendering/global_illumination/nextgi/debug/voxel_lighting_readback"));
		}
	}
	return should_update_voxel_lighting(result.tier, debug_on_hwrt, debug_readback);
}

void NextGI::update_voxel_lighting(RenderDataRD *p_render_data) {
	// GodotNext: nextgi_frame_tier (#186) / nextgi_overhead (#316 item 6).
	// On HWRT, voxel lighting runs only while a debug setting requests it; release any existing
	// volume cleanly if toggled off at runtime.
	if (!_should_run_voxel_lighting()) {
		if (voxel_lighting != nullptr) {
			memdelete(voxel_lighting);
			voxel_lighting = nullptr;
			voxel_lighting_frame = UINT64_MAX;
			voxel_lighting_slot = "none";
		}
		return;
	}
	// Empty scenes and reflection probes are not the scenario view. Stamp the
	// frame only after this check, so they cannot consume the frame.
	if (p_render_data == nullptr || p_render_data->scene_data == nullptr || p_render_data->reflection_probe.is_valid() || p_render_data->sdfgi_update_data == nullptr) {
		return;
	}
	RendererSceneRenderRD *scene = RendererSceneRenderRD::get_singleton();
	if (scene == nullptr) {
		return;
	}
	const RSE::ViewportDebugDraw debug_draw = scene->get_debug_draw_mode();
	if (debug_draw == RSE::VIEWPORT_DEBUG_DRAW_UNSHADED || debug_draw == RSE::VIEWPORT_DEBUG_DRAW_OVERDRAW) {
		return;
	}
	// Nothing is allocated until the Environment actually enables NextGI.
	if (!p_render_data->environment.is_valid() || !scene->environment_get_nextgi_enabled(p_render_data->environment)) {
		return;
	}
	const uint64_t frame = RSG::rasterizer != nullptr ? RSG::rasterizer->get_frame_number() : 0;
	if (frame == voxel_lighting_frame) {
		return;
	}
	voxel_lighting_frame = frame;
	// Inside the relight slot this is "NextGI: SRC relight". The old pre-render hook left "none".
	voxel_lighting_slot = get_active_slot_name();
	if (voxel_lighting == nullptr) {
		voxel_lighting = memnew(NextGIVoxelLighting);
	}
	voxel_lighting->update_render(p_render_data, relight, src);
}

bool NextGI::view_uses_frame_block(Tier p_tier, bool p_reflection_probe, bool p_environment_enabled, bool p_unshaded, uint32_t p_view_count) {
	// Reflection probes sample the WRC and the sky only (plan §6.1, multiple views).
	// GodotNext: ps_swrt_trace (#186). The software tier runs the same block (plan §21.2.4).
	// GodotNext: nextgi_xr_off (#255). One view at a time on both tiers: XR keeps NextGI off.
	const bool tier_runs_block = (p_tier == TIER_HWRT || p_tier == TIER_SOFTWARE) && p_view_count == 1;
	return tier_runs_block && !p_reflection_probe && p_environment_enabled && !p_unshaded;
}

bool NextGI::view_skipped_for_multiview(Tier p_tier, bool p_reflection_probe, bool p_environment_enabled, uint32_t p_view_count) {
	return (p_tier == TIER_HWRT || p_tier == TIER_SOFTWARE) && p_view_count > 1 && !p_reflection_probe && p_environment_enabled;
}

void NextGI::note_multiview_view_skipped() {
	nextgi_multiview_views_skipped.increment();
}

Size2i NextGI::get_gi_buffer_size(const Size2i &p_internal_size, bool p_half_resolution) {
	Size2i size = p_internal_size;
	if (p_half_resolution) {
		size.x >>= 1;
		size.y >>= 1;
	}
	return size;
}

uint32_t NextGI::get_gi_buffer_usage_bits() {
	return RenderingDevice::TEXTURE_USAGE_SAMPLING_BIT | RenderingDevice::TEXTURE_USAGE_STORAGE_BIT | RenderingDevice::TEXTURE_USAGE_CAN_COPY_TO_BIT;
}

bool NextGI::gi_buffers_need_reset(bool p_has_buffers, uint32_t p_usage_bits, bool p_using_half_size, bool p_half_resolution) {
	if (p_using_half_size != p_half_resolution) {
		return true;
	}
	const uint32_t required = get_gi_buffer_usage_bits();
	return p_has_buffers && (p_usage_bits & required) != required;
}

void NextGI::ensure_gi_buffers(RenderSceneBuffersRD *p_render_buffers, bool p_half_resolution) {
	ERR_FAIL_NULL(p_render_buffers);
	Ref<GI::RenderBuffersGI> rbgi = p_render_buffers->get_custom_data(RB_SCOPE_GI);
	ERR_FAIL_COND(rbgi.is_null());

	const bool has_buffers = p_render_buffers->has_texture(RB_SCOPE_GI, RB_TEX_AMBIENT);
	uint32_t usage_bits = 0;
	if (has_buffers) {
		usage_bits = RenderingDevice::get_singleton()->texture_get_format(p_render_buffers->get_texture(RB_SCOPE_GI, RB_TEX_AMBIENT)).usage_bits;
	}
	if (gi_buffers_need_reset(has_buffers, usage_bits, rbgi->using_half_size_gi, p_half_resolution)) {
		p_render_buffers->clear_context(RB_SCOPE_GI);
	}

	if (!p_render_buffers->has_texture(RB_SCOPE_GI, RB_TEX_AMBIENT)) {
		const Size2i size = get_gi_buffer_size(p_render_buffers->get_internal_size(), p_half_resolution);
		const uint32_t usage = get_gi_buffer_usage_bits();
		const uint32_t mipmaps = Image::get_image_required_mipmaps(size.x, size.y, Image::FORMAT_RGBAH);
		p_render_buffers->create_texture(RB_SCOPE_GI, RB_TEX_AMBIENT, RenderingDevice::DATA_FORMAT_R16G16B16A16_SFLOAT, usage, RenderingDevice::TEXTURE_SAMPLES_1, size, 0, mipmaps);
		p_render_buffers->create_texture(RB_SCOPE_GI, RB_TEX_REFLECTION, RenderingDevice::DATA_FORMAT_R16G16B16A16_SFLOAT, usage, RenderingDevice::TEXTURE_SAMPLES_1, size);
		rough_reflection_mip_count = mipmaps;
		rbgi->using_half_size_gi = p_half_resolution;
	}
}

void NextGI::ensure_specular_hit_buffer(RenderSceneBuffersRD *p_render_buffers, const Size2i &p_trace_size) {
	ERR_FAIL_NULL(p_render_buffers);
	ERR_FAIL_COND(p_trace_size.x <= 0 || p_trace_size.y <= 0);
	if (p_render_buffers->has_texture(RB_SCOPE_GI, RB_TEX_SPECULAR_HIT)) {
		if (p_render_buffers->get_texture_slice_size(RB_SCOPE_GI, RB_TEX_SPECULAR_HIT, 0) == p_trace_size) {
			return;
		}
		// A preset or view-size change moved the trace size.
		p_render_buffers->free_texture(RB_SCOPE_GI, RB_TEX_SPECULAR_HIT);
	}
	const RID texture = p_render_buffers->create_texture(RB_SCOPE_GI, RB_TEX_SPECULAR_HIT, RenderingDevice::DATA_FORMAT_R16_SFLOAT, get_gi_buffer_usage_bits(), RenderingDevice::TEXTURE_SAMPLES_1, p_trace_size);
	ERR_FAIL_COND(texture.is_null());
	// A texel the trace has not written yet reads as a miss.
	RenderingDevice::get_singleton()->texture_clear(texture, Color(65504.0, 0, 0, 0), 0, 1, 0, p_render_buffers->get_view_count());
}

// GodotNext: nextgi_near_visibility.
void NextGI::ensure_near_visibility_buffer(RenderSceneBuffersRD *p_render_buffers) {
	ERR_FAIL_NULL(p_render_buffers);
	ERR_FAIL_COND(!p_render_buffers->has_texture(RB_SCOPE_GI, RB_TEX_AMBIENT));
	const Size2i size = p_render_buffers->get_texture_slice_size(RB_SCOPE_GI, RB_TEX_AMBIENT, 0);
	if (p_render_buffers->has_texture(RB_SCOPE_GI, RB_TEX_NEAR_VISIBILITY)) {
		if (p_render_buffers->get_texture_slice_size(RB_SCOPE_GI, RB_TEX_NEAR_VISIBILITY, 0) == size) {
			return;
		}
		p_render_buffers->free_texture(RB_SCOPE_GI, RB_TEX_NEAR_VISIBILITY);
	}
	const RID texture = p_render_buffers->create_texture(RB_SCOPE_GI, RB_TEX_NEAR_VISIBILITY, get_near_visibility_format(), get_gi_buffer_usage_bits(), RenderingDevice::TEXTURE_SAMPLES_1, size);
	ERR_FAIL_COND(texture.is_null());
	// A texel the integration has not written yet reads as open.
	RenderingDevice::get_singleton()->texture_clear(texture, Color(1, 1, 1, 1), 0, 1, 0, p_render_buffers->get_view_count());
}

void NextGI::_clear_gi_buffers(RenderSceneBuffersRD *p_render_buffers) const {
	ERR_FAIL_COND(!p_render_buffers->has_texture(RB_SCOPE_GI, RB_TEX_AMBIENT));
	RenderingDevice *rd = RenderingDevice::get_singleton();
	const uint32_t layers = p_render_buffers->get_view_count();
	// Alpha 0: the opaque pass mixes the buffers in by their alpha, so it keeps its own ambient and specular.
	rd->texture_clear(p_render_buffers->get_texture(RB_SCOPE_GI, RB_TEX_AMBIENT), Color(0, 0, 0, 0), 0, 1, 0, layers);
}

void NextGI::_clear_gi_reflection(RenderSceneBuffersRD *p_render_buffers, bool p_clear_reflection, bool p_clear_hit) const {
	ERR_FAIL_COND(!p_render_buffers->has_texture(RB_SCOPE_GI, RB_TEX_REFLECTION));
	// The reflect pass (#60) and specular upsample overwrite every pixel when they run; clears only
	// cover frames where the specular trace or denoiser returned early (#316 item 4).
	RenderingDevice *rd = RenderingDevice::get_singleton();
	const uint32_t layers = p_render_buffers->get_view_count();
	if (p_clear_reflection) {
		rd->texture_clear(p_render_buffers->get_texture(RB_SCOPE_GI, RB_TEX_REFLECTION), Color(0, 0, 0, 0), 0, 1, 0, layers);
	}
	if (p_clear_hit && p_render_buffers->has_texture(RB_SCOPE_GI, RB_TEX_SPECULAR_HIT)) {
		// Misses are 65504 in the trace; clear to the same value so a skipped frame stays a miss.
		rd->texture_clear(p_render_buffers->get_texture(RB_SCOPE_GI, RB_TEX_SPECULAR_HIT), Color(65504.0, 0, 0, 0), 0, 1, 0, layers);
	}
}

RID NextGI::get_specular_hit_distance(RenderSceneBuffersRD *p_render_buffers, int p_view) const {
	// GodotNext: nextgi_reflect_divisor (#274). Lite frames skip the gather, so after a runtime
	// switch from a traced preset the texture keeps the last traced frame's distances. The front
	// layer, which Lite does not turn off, writes its own target (#276).
	if (!lite_traces_specular(is_lumen_lite())) {
		return RID();
	}
	if (p_render_buffers == nullptr || !p_render_buffers->has_texture(RB_SCOPE_GI, RB_TEX_SPECULAR_HIT)) {
		return RID();
	}
	return p_render_buffers->get_texture_slice(RB_SCOPE_GI, RB_TEX_SPECULAR_HIT, MAX(p_view, 0), 0);
}

void NextGI::render_frame(RenderDataRD *p_render_data, const RID *p_normal_roughness_slices, bool p_half_resolution, bool p_defer_compact) {
	// The shadow batch fills RENDER_LIST_SECONDARY, which SRC card capture shares (plan §4.1).
	DEV_ASSERT(!shadow_batch_open);
	ERR_FAIL_COND_MSG(shadow_batch_open, "The NextGI frame block must not run inside a shadow batch.");
	ERR_FAIL_NULL(p_render_data);
	Ref<RenderSceneBuffersRD> rb = p_render_data->render_buffers;
	ERR_FAIL_COND(rb.is_null());
	ERR_FAIL_COND_MSG(p_normal_roughness_slices == nullptr || p_normal_roughness_slices[0].is_null(), "The NextGI frame block needs the depth + normal-roughness prepass.");

	_maybe_simulate_device_lost();
	// GodotNext: nextgi_quality_presets (#55). Poll the preset so a runtime change reallocates.
	_settings_changed();
	// GodotNext: nextgi_frame_tier (#186). Idempotent: render_scene() already ran it for this frame.
	begin_frame(RSG::rasterizer != nullptr ? RSG::rasterizer->get_frame_number() : 0);

	if (gather == nullptr) {
		gather = memnew(NextGIGather);
		gather->init();
	}
	// GodotNext: ps_swrt_trace (#186). The path-traced reference traces the TLAS: HWRT only.
	const bool hwrt_frame = result.tier == TIER_HWRT;
	const bool swrt_frame = result.tier == TIER_SOFTWARE;
	if (hwrt_frame) {
		if (reference == nullptr) {
			reference = memnew(NextGIReference);
		}
		reference->invalidate_tables();
	}

	RenderingDevice *rd = RenderingDevice::get_singleton();
	RENDER_TIMESTAMP(PASS_SLOTS[PASS_SLOT_BEGIN].name);
	rd->draw_command_begin_label("NextGI");

	ensure_gi_buffers(rb.ptr(), p_half_resolution);

	// GodotNext: nextgi_multiview (#58). Scenario passes run once per scenario per frame; the
	// per-view passes (screen traces, gather, reflections, integration, denoise) run per view.
	const uint64_t render_frame_number = RSG::rasterizer != nullptr ? RSG::rasterizer->get_frame_number() : 0;
	const bool new_scenario = nextgi_multiview_should_run_scenario(scenario_frame, render_frame_number);
	if (new_scenario) {
		scenario_frame = render_frame_number;
		view_ordinal = 0;
		// GodotNext: nextgi_src_page_levels (#247)
		previous_view_cameras = view_cameras;
		view_cameras.clear();
	}
	if (p_render_data->scene_data != nullptr) {
		view_cameras.push_back(p_render_data->scene_data->cam_transform.origin);
	}
	const uint32_t view_index = view_ordinal++;
	const bool multiview = view_index > 0 || rb->get_view_count() > 1;
	const bool lite = is_lumen_lite();
	// GodotNext: nextgi_lite_field_lifetime (#256). A view outside Lite frees its field.
	if (!lite) {
		NextGIIrradianceField::release_view_field(rb.ptr());
	}
	_begin_dispatch_frame();

	// GodotNext: nextgi_hit_lighting (#129). Resolve ray lighting mode for this view and drive the
	// NEXTGI_HIT_CONSUMER_HIT_LIGHTING consumer bit + translucent TLAS admission before the TLAS phase.
	const NextGIHitLightingVerdict view_hl_verdict = evaluate_hit_lighting_for_environment(p_render_data->environment);
	if (view_hl_verdict.requested_mode == NEXTGI_RAY_LIGHTING_HIT_LIGHTING_REFLECTIONS) {
		hit_lighting_request_frame = render_frame_number;
	}
	if (new_scenario) {
		const bool recently_requested = hit_lighting_request_frame != UINT64_MAX && render_frame_number <= hit_lighting_request_frame + 1;
		const bool wants_hit_lighting = view_hl_verdict.requested_mode == NEXTGI_RAY_LIGHTING_HIT_LIGHTING_REFLECTIONS || recently_requested;
		set_hit_consumer(NEXTGI_HIT_CONSUMER_HIT_LIGHTING, wants_hit_lighting);
		// GodotNext: nextgi_shadow_policy (#145). Casters whose alpha comes from shader code in the last TLAS phase
		// ask for the hit groups: their shadow rays retrace through the material any-hit stages.
		set_hit_consumer(NEXTGI_HIT_CONSUMER_MATERIAL_RETRACE, hwrt_frame && rt_scene != nullptr && rt_scene->wants_shadow_retrace());
		// GodotNext: nextgi_world_cache (#294). Request the hit-material pipeline when World Cache is eligible.
		const bool wc_can_request_hits = world_cache_requested && hwrt_frame && !inputs.is_metal && nextgi_world_cache_api_supported(device_api_name);
		set_hit_consumer(NEXTGI_HIT_CONSUMER_WORLD_CACHE, wc_can_request_hits);
		_update_hit_materials(hwrt_frame, render_frame_number);
		// GodotNext: nextgi_world_cache (#294). Decide whether World Cache replaces SRC on this view before allocating SRC.
		const NextGIWorldCacheVerdict wc_verdict = evaluate_world_cache(false);
		world_cache_replaces_src = wc_verdict.replaces_src;
		if (!wc_verdict.replaces_src) {
			world_cache_last_active = false;
			world_cache_last_reason = int(wc_verdict.reason);
			_free_world_cache();
			if (world_cache_requested) {
				_log_world_cache_fallback(int(wc_verdict.reason));
			}
		} else {
			// When World Cache replaces SRC, never allocate, capture, or relight the Surface Cache.
			_free_src_and_relight();
			if (world_cache == nullptr || !world_cache->is_ready()) {
				world_cache_last_reason = int(wc_verdict.reason);
			}
		}
		// Re-evaluate after _update_hit_materials() so raygen readiness and init failures are reflected immediately.
		const NextGIHitLightingVerdict resolved_hl = evaluate_hit_lighting_for_environment(p_render_data->environment);
		const bool scenario_active = wants_hit_lighting && hwrt_frame && hit_materials != nullptr && hit_materials->has_hit_lighting_raygen();
		hit_lighting_translucent_active = scenario_active;
		if (rt_scene != nullptr) {
			rt_scene->set_hit_lighting_translucent_enabled(scenario_active);
		}
		hit_lighting_last_requested = int(resolved_hl.requested_mode);
		hit_lighting_last_active = resolved_hl.active && scenario_active;
		hit_lighting_last_fallback = resolved_hl.unsupported_fallback || (wants_hit_lighting && !scenario_active);
		hit_lighting_last_effective = hit_lighting_last_active ? int(NEXTGI_RAY_LIGHTING_HIT_LIGHTING_REFLECTIONS) : int(NEXTGI_RAY_LIGHTING_SURFACE_CACHE);
		// GodotNext: nextgi_hit_lighting_gi (#128). Evaluate Epic-only GI hit lighting gate after hit_materials updates.
		const NextGIHitLightingGIVerdict resolved_gi_hl = evaluate_hit_lighting_gi_for_environment(p_render_data->environment);
		const bool gi_diffuse_runs = !lite && !is_reflections_only();
		hit_lighting_gi_last_active = resolved_gi_hl.active && scenario_active && gi_diffuse_runs;
		if (hit_lighting_gi_last_active) {
			hit_lighting_gi_last_reason = "ACTIVE";
		} else if (!resolved_gi_hl.active) {
			hit_lighting_gi_last_reason = resolved_gi_hl.reason;
		} else if (!scenario_active) {
			hit_lighting_gi_last_reason = "HIT_LIGHTING_UNSUPPORTED";
		} else {
			hit_lighting_gi_last_reason = "GI_DISABLED";
		}
		if (hit_lighting_last_fallback && !hit_lighting_unsupported_logged) {
			hit_lighting_unsupported_logged = true;
			WARN_PRINT("NextGI hit lighting: falling back to surface cache (HIT_LIGHTING_UNSUPPORTED).");
		}
		if (!wants_hit_lighting) {
			hit_lighting_unsupported_logged = false;
		}
	} else {
		hit_lighting_last_requested = int(view_hl_verdict.requested_mode);
		hit_lighting_last_active = view_hl_verdict.active && hit_materials != nullptr && hit_materials->has_hit_lighting_raygen();
		hit_lighting_last_fallback = view_hl_verdict.unsupported_fallback;
		hit_lighting_last_effective = hit_lighting_last_active ? int(NEXTGI_RAY_LIGHTING_HIT_LIGHTING_REFLECTIONS) : int(NEXTGI_RAY_LIGHTING_SURFACE_CACHE);
		const NextGIHitLightingGIVerdict view_gi_hl = evaluate_hit_lighting_gi_for_environment(p_render_data->environment);
		const bool gi_diffuse_runs = !lite && !is_reflections_only();
		hit_lighting_gi_last_active = view_gi_hl.active && hit_materials != nullptr && hit_materials->has_hit_lighting_raygen() && gi_diffuse_runs;
		hit_lighting_gi_last_reason = hit_lighting_gi_last_active ? "ACTIVE" : (!view_gi_hl.active ? view_gi_hl.reason : (!gi_diffuse_runs ? "GI_DISABLED" : "HIT_LIGHTING_UNSUPPORTED"));
	}
	// GodotNext: nextgi_shadow_policy (#145). The check's rays come from the TLAS phase's sources.
	const bool shadow_check_on = hwrt_frame && rt_scene != nullptr && GLOBAL_GET_CACHED(bool, "rendering/global_illumination/nextgi/debug/shadow_ray_check");
	if (rt_scene != nullptr && new_scenario) {
		rt_scene->set_shadow_check_sources_enabled(shadow_check_on);
	}
	// GodotNext: nextgi_src_relight / nextgi_world_cache (#294).
	// Allocate SRC relight only when the Surface Cache is active (not replaced by the World Cache).
	if (!world_cache_replaces_src && relight == nullptr) {
		relight = memnew(NextGIRelight);
		relight->init();
	}

	// GodotNext: pu_dlss_rr (#206). Under DLSS-RR bypass, skip line 8 (PASS_SLOT_DENOISE) with
	// zero line-8 timestamps while keeping line 7 (PASS_SLOT_INTEGRATION) active.
	const bool bypass_line8 = DenoiserBypass::is_bypassed(rb.ptr());

	// Every slot emits its timestamp, also while it has no work yet.
	bool diffuse_gathered = false;
	for (int slot = PASS_SLOT_BEGIN + 1; slot < PASS_SLOT_END; slot++) {
		// GodotNext: nextgi_wrc_per_view (#253). The WRC update is per view (G3-8): each view traces
		// its own WRC around its own camera.
		const bool scenario_slot = nextgi_is_scenario_slot(slot);
		if (scenario_slot && !new_scenario) {
			// Secondary views reuse this frame's AS and SRC work.
			continue;
		}
		if (!should_emit_pass_slot(PassSlot(slot), bypass_line8)) {
			continue;
		}
		RENDER_TIMESTAMP(nextgi_multiview_pass_name(PASS_SLOTS[slot].name, view_index, multiview));
		rd->draw_command_begin_label(Span<char>(PASS_SLOTS[slot].name, strlen(PASS_SLOTS[slot].name)));
		active_slot = slot; // GodotNext: ps_swrt_trace (#186)
		// GodotNext: nextgi_as_slots
		// The RT scene runs inside its two slots (#243): the TLAS rebuild in "AS updates"
		// (line 1a) and the BLAS builds in "AS builds" (line 1b), so the slot timestamps
		// carry the AS cost. "AS updates" precedes "AS builds", so a BLAS built this frame
		// reaches the TLAS through next frame's update: a one-frame lag. An instance enters
		// the TLAS only once its BLAS exists (plan §8.2), and rebuild_tlas skips dirty
		// meshes until then, which keeps every TLAS build correct.
		// GodotNext: nextgi_src_cards — card capture is the "SRC capture" slot (line 2a).
		if (slot == PASS_SLOT_AS_UPDATES && rt_scene != nullptr) {
			// GodotNext: path_tracer (#167). The TLAS phase lists what each surface record draws only while a view
			// path traces: this one, or one that traced on this frame or the last (a later view of this frame).
			rt_scene->set_surface_sources_wanted(PathTracer::get_settings(rb.ptr()).enabled || (path_tracer_request_frame != UINT64_MAX && render_frame_number <= path_tracer_request_frame + 1));
			rt_scene->rebuild_tlas(p_render_data);
		} else if (slot == PASS_SLOT_AS_UPDATES && swrt_frame) {
			// GodotNext: ps_swrt_trace (#186, plan §21.2.4). Line 1a on the software tier: the
			// global SDF update, the record pass that assigns the instances' relight pages (as the
			// TLAS phase does on the hardware tier; #188), then the scene params. The voxel volume
			// is shaded later in this frame, after the SRC relight (#188); that slot rewrites the
			// params so later traces read this frame's clipmaps.
			if (swrt_trace == nullptr) {
				swrt_trace = memnew(NextGISWRTTrace);
			}
			swrt_trace->update_scene(p_render_data);
			swrt_trace->assign_src_pages(relight);
			swrt_trace->prepare_scene_params(voxel_lighting);
		} else if (slot == PASS_SLOT_AS_BUILDS && rt_scene != nullptr) {
			// GodotNext: nextgi_frame_tier (#186). debug/as_budget_bytes lowers the AS memory budget,
			// so a check can exceed it at runtime (swrt_gi_check --check=budget).
			const int64_t budget_override = GLOBAL_GET_CACHED(int64_t, "rendering/global_illumination/nextgi/debug/as_budget_bytes");
			rt_scene->set_as_budget_bytes(budget_override > 0 ? uint64_t(budget_override) : NEXTGI_RT_AS_BUDGET_BYTES);
			rt_scene->build_dirty_blas(p_render_data);
			// GodotNext: nextgi_frame_tier (#186). The rest of this frame keeps its tier; a budget
			// change applies at the next frame's begin_frame().
			note_as_memory_budget(!rt_scene->is_as_memory_exceeded(), render_frame_number);
		} else if (slot == PASS_SLOT_SRC_CAPTURE) {
			if (!world_cache_replaces_src) {
				_capture_src_cards(p_render_data);
			}
		} else if (slot == PASS_SLOT_SRC_RELIGHT) {
			if (world_cache_replaces_src) {
				_update_world_cache(p_render_data, p_normal_roughness_slices);
			} else {
				_relight_src(p_render_data);
			}
		} else if (slot == PASS_SLOT_SCREEN_TRACES) {
			Ref<RenderSceneBuffersRD> buffers = p_render_data->render_buffers;
			SSEffects *ss_effects = SSEffects::get_singleton();
			if (buffers.is_valid() && ss_effects != nullptr) {
				ss_effects->build_hiz(buffers);
			}
		} else if (slot == PASS_SLOT_WRC_UPDATE) {
			ensure_wrc(rb.ptr())->update(p_render_data);
		} else if (slot == PASS_SLOT_DIFFUSE_GATHER) {
			// GodotNext: ps_lumen_lite (#183) / nextgi_overhead (#316 item 4).
			// Lite records the empty gather and reflection slots. On full frames, skip clearing
			// RB_TEX_REFLECTION and RB_TEX_SPECULAR_HIT when their writers ran in full.
			if (!lite) {
				const uint64_t prev_gather = gather_dispatches;
				const uint64_t prev_refl = reflection_dispatches;
				_gather(p_render_data);
				diffuse_gathered = gather_dispatches > prev_gather;
				const bool refl_dispatched = reflection_dispatches > prev_refl;
				const bool nr_valid = rb->has_texture(SNAME("forward_clustered"), SNAME("normal_roughness")) && rb->get_texture(SNAME("forward_clustered"), SNAME("normal_roughness")).is_valid();
				const ClearDecision cd = decide_gi_clears(diffuse_gathered, refl_dispatched, nr_valid, is_reflections_only());
				if (cd.clear_reflection || cd.clear_specular_hit) {
					_clear_gi_reflection(rb.ptr(), cd.clear_reflection, cd.clear_specular_hit);
				}
			}
		} else if (slot == PASS_SLOT_INTEGRATION) {
			// Integration (§2.1 line 7) writes RB_TEX_AMBIENT from the gather probes. Reflection stays cleared.
			// Reflections-only keeps the ambient writer (LightmapGI/VoxelGI) untouched.
			if (lite) {
				if (!is_reflections_only()) {
					ensure_irradiance_field()->integrate(p_render_data);
				}
			} else if (!is_reflections_only()) {
				const ClearDecision cd = decide_gi_clears(diffuse_gathered, true, true, false);
				_integrate(p_render_data, cd.clear_ambient);
			}
		}
		active_slot = -1;
		rd->draw_command_end_label();
	}

	// GodotNext: timing_attribution (#310). Close NextGI: Denoise before post-slot reference,
	// path-tracer and verification passes.
	RENDER_TIMESTAMP(nextgi_multiview_pass_name("NextGI: Post", view_index, multiview));

	// The reference sample uses the TLAS built earlier in this frame, before compaction.
	if (hwrt_frame && reference != nullptr) {
		reference->render(p_render_data);
	}
	// GodotNext: path_tracer (#167). The view's path tracer sample, on this frame's TLAS before compaction.
	_render_path_tracer(p_render_data, hwrt_frame);
	// GodotNext: nextgi_hit_groups (#130). The check traces this frame's TLAS too, before compaction.
	if (hwrt_frame && new_scenario && hit_materials != nullptr && src != nullptr && (get_hit_consumers() & NEXTGI_HIT_CONSUMER_CHECK)) {
		hit_materials->run_check(rt_scene, src, p_render_data->scene_data != nullptr ? float(p_render_data->scene_data->time) : 0.0f);
	}
	// GodotNext: nextgi_shadow_policy (#145). GM-4's caster-mask matrix, against this frame's TLAS.
	if (shadow_check_on && new_scenario) {
		if (shadow_check == nullptr) {
			shadow_check = memnew(NextGIShadowCheck);
		}
		shadow_check->run(rt_scene);
	} else if (!shadow_check_on && new_scenario && shadow_check != nullptr) {
		_free_shadow_check();
	}
	// GodotNext: ps_swrt_trace (#186). The verification trace (debug/swrt_trace_readback) reads
	// this view's depth, Hi-Z and last frame after the slots; it adds no dispatch note.
	if (swrt_frame && swrt_trace != nullptr && NextGISWRTTrace::readback_enabled() && rb->get_view_count() == 1) {
		swrt_trace->trace_view(p_render_data, voxel_lighting, p_normal_roughness_slices[0]);
	}
	// Compaction copies invalidate the TLAS when the device frame restarts. Card capture can
	// force that restart with a readback, so the copy is queued only after this frame's traces.
	if (rt_scene != nullptr && !p_defer_compact) {
		// GodotNext: timing_attribution (#310). Name matches line 1b's compaction_copy_ms alias.
		RENDER_TIMESTAMP("Compaction copy");
		rt_scene->compact_after_traces();
	}
	// GodotNext: nextgi_frame_tier (#186). begin_frame() owns _ensure_rt_scene() on a tier change.
	// The block ran on the tier its frame began on; a change applied inside it is counted.
	if (frame_tier_valid && result.tier != frame_tier) {
		mid_frame_tier_changes++;
	}

	rd->draw_command_end_label();
	RENDER_TIMESTAMP(nextgi_multiview_pass_name(PASS_SLOTS[PASS_SLOT_END].name, view_index, multiview));
}

// GodotNext: rt_shadows (#141, plan §21.3 contract M9).
void NextGI::prepare_rt_scene_for_shadows(RenderDataRD *p_render_data) {
	if (p_render_data == nullptr || result.tier != TIER_HWRT) {
		return;
	}
	const uint64_t render_frame_number = RSG::rasterizer != nullptr ? RSG::rasterizer->get_frame_number() : 0;
	begin_frame(render_frame_number);
	if (result.tier != TIER_HWRT) {
		return;
	}
	_ensure_rt_scene();
	if (rt_scene == nullptr) {
		return;
	}
	if (!nextgi_multiview_should_run_scenario(scenario_frame, render_frame_number)) {
		return;
	}
	scenario_frame = render_frame_number;
	view_ordinal = 0;
	set_hit_consumer(NEXTGI_HIT_CONSUMER_MATERIAL_RETRACE, rt_scene->wants_shadow_retrace());
	_update_hit_materials(true, render_frame_number);
	rt_scene->set_surface_sources_wanted(false);
	rt_scene->rebuild_tlas(p_render_data);
	const int64_t budget_override = GLOBAL_GET_CACHED(int64_t, "rendering/global_illumination/nextgi/debug/as_budget_bytes");
	rt_scene->set_as_budget_bytes(budget_override > 0 ? uint64_t(budget_override) : NEXTGI_RT_AS_BUDGET_BYTES);
	rt_scene->build_dirty_blas(p_render_data);
	note_as_memory_budget(!rt_scene->is_as_memory_exceeded(), render_frame_number);
}

void NextGI::compact_after_traces() {
	if (rt_scene != nullptr) {
		rt_scene->compact_after_traces();
	}
}

NextGIRTShadows *NextGI::ensure_rt_shadows() {
	if (rt_shadows == nullptr) {
		rt_shadows = memnew(NextGIRTShadows);
	}
	return rt_shadows;
}

NextGI::NextGI() {
	// GodotNext: pu_dlss_rr (#206). Register NextGI line 8 in the vendor-neutral denoiser bypass contract.
	DenoiserBypass::register_denoiser(SNAME("nextgi_line8"));
	// Doctests build their own instances; the renderer's instance is the first one.
	if (singleton == nullptr) {
		singleton = this;
	}
}

void NextGI::free_far_field() {
	if (rt_scene != nullptr) {
		rt_scene->free_far_field();
	}
}

void NextGI::free_src_proxies() {
	if (src != nullptr) {
		src->free_stage2_proxy_instances();
	}
}

NextGI::~NextGI() {
	// GodotNext: df_shadows (#214).
	RendererVirtualShadowMapStorage::set_df_nextgi_hwrt(false);
	_unregister_device_lost_callback();
	// GodotNext: nextgi_src_cards
	if (src != nullptr) {
		src->free();
		memdelete(src);
		src = nullptr;
	}
	if (gather != nullptr) {
		memdelete(gather);
		gather = nullptr;
	}
	if (reference != nullptr) {
		reference->free();
		memdelete(reference);
		reference = nullptr;
	}
	// GodotNext: path_tracer (#167)
	if (path_tracer != nullptr) {
		memdelete(path_tracer);
		path_tracer = nullptr;
	}
	// GodotNext: nextgi_wrc_per_view (#253). Every view's WRC and the shared update shaders.
	NextGIWRC::free_all_resources();
	if (relight != nullptr) {
		memdelete(relight);
		relight = nullptr;
	}
	// GodotNext: ps_voxel_lighting (#188)
	if (voxel_lighting != nullptr) {
		memdelete(voxel_lighting);
		voxel_lighting = nullptr;
	}
	// GodotNext: ps_swrt_trace (#186)
	if (swrt_trace != nullptr) {
		memdelete(swrt_trace);
		swrt_trace = nullptr;
	}
	// GodotNext: ps_lumen_lite (#183)
	if (irradiance_field != nullptr) {
		memdelete(irradiance_field);
		irradiance_field = nullptr;
	}

	// GodotNext: nextgi_world_cache (#294). Release World Cache buffers before hit materials and RT scene.
	_free_world_cache();
	// GodotNext: nextgi_hit_groups (#130). Before the RT scene: its pipeline and tables are its own.
	_free_hit_materials();
	_free_shadow_check(); // GodotNext: nextgi_shadow_policy (#145)
	// GodotNext: rt_shadows (#141).
	if (rt_shadows != nullptr) {
		memdelete(rt_shadows);
		rt_shadows = nullptr;
	}

	// GodotNext: nextgi_rt_scene
	if (rt_scene != nullptr) {
		rt_scene->free();
		memdelete(rt_scene);
		rt_scene = nullptr;
	}

	if (singleton == this) {
		if (MeshStorage::get_singleton() != nullptr) {
			MeshStorage::get_singleton()->mesh_nextgi_set_hwrt_active(false);
		}
		singleton = nullptr;
	}
}

static uint32_t _nextgi_spirv_version_word(const Vector<uint8_t> &p_spirv) {
	if (p_spirv.size() < 8) {
		return 0;
	}
	const uint8_t *bytes = p_spirv.ptr();
	return uint32_t(bytes[4]) | (uint32_t(bytes[5]) << 8) | (uint32_t(bytes[6]) << 16) | (uint32_t(bytes[7]) << 24);
}

String RendererRD::NextGI::build_toolchain_selftest_source() {
	NextgiRqSelftestShaderRD shader;
	shader.initialize({ "" });
	RID version = shader.version_create(false);
	ERR_FAIL_COND_V(!version.is_valid(), String());

	Vector<String> sources = shader.version_build_variant_stage_sources(version, 0);
	shader.version_free(version);

	if (sources.size() <= RenderingDevice::SHADER_STAGE_COMPUTE) {
		return String();
	}
	return sources[RenderingDevice::SHADER_STAGE_COMPUTE];
}

bool RendererRD::NextGI::run_toolchain_selftest(String &r_report) {
	// A device without ray query leaves the ShaderRD untouched.
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (rd == nullptr || !rd->has_feature(RenderingDevice::SUPPORTS_RAY_QUERY)) {
		r_report = "{\"pass\":false,\"reason\":\"NO_RAY_QUERY\"}";
		return false;
	}

	// Ray-query ShaderRDs are initialized only under the HWRT tier (plan §3.1).
	NextGI *next_gi = get_singleton();
	if (next_gi == nullptr || !next_gi->can_initialize_ray_query_shaders()) {
		String reason = "DISABLED";
		if (next_gi != nullptr) {
			const TierResult tier = next_gi->get_tier_result();
			reason = tier.tier == TIER_SOFTWARE ? get_reason_name(tier.reason) : get_tier_name(tier.tier);
		}
		r_report = vformat("{\"pass\":false,\"reason\":\"%s\"}", reason);
		return false;
	}

	NextgiRqSelftestShaderRD shader;
	shader.initialize({ "" });
	RID version = shader.version_create(false);
	if (!version.is_valid()) {
		r_report = vformat("{\"pass\":false,\"reason\":\"COMPILE_FAILED\",\"shader\":\"%s\"}", shader.get_name());
		return false;
	}
	next_gi->notify_ray_query_shader_initialized();

	// Non-embedded: the shader baker never bakes this self-test.
	RID shader_rid = shader.version_get_shader(version, 0);

	uint32_t spirv_word = 0;
	{
		Vector<String> sources = shader.version_build_variant_stage_sources(version, 0);
		Vector<RenderingDevice::ShaderStageSPIRVData> stages = ShaderRD::compile_stages(sources, Vector<uint64_t>());
		for (int i = 0; i < stages.size(); i++) {
			if (stages[i].shader_stage == RenderingDevice::SHADER_STAGE_COMPUTE) {
				spirv_word = _nextgi_spirv_version_word(stages[i].spirv);
				break;
			}
		}
	}

	RID pipeline;
	if (shader_rid.is_valid()) {
		pipeline = rd->compute_pipeline_create(shader_rid);
	}
	const bool pipeline_ok = pipeline.is_valid();
	if (pipeline_ok) {
		rd->free_rid(pipeline);
	}
	shader.version_free(version);

	const uint32_t major = (spirv_word >> 16) & 0xff;
	const uint32_t minor = (spirv_word >> 8) & 0xff;
	r_report = vformat(
			"{\"pass\":%s,\"spirv\":\"%d.%d\",\"spirv_word\":\"0x%08x\",\"pipeline\":%s,\"shader\":\"%s\"}",
			pipeline_ok ? "true" : "false",
			major,
			minor,
			spirv_word,
			pipeline_ok ? "true" : "false",
			shader.get_name());
	return pipeline_ok;
}

/**************************************************************************/
/*  render_scene_buffers_rd.cpp                                           */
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

#include "render_scene_buffers_rd.h"
#include "render_scene_buffers_rd.compat.inc"

#include "core/object/class_db.h"
#include "servers/rendering/renderer_rd/effects/denoiser_bypass.h" // GodotNext: pu_dlss_rr (#206)
#include "servers/rendering/renderer_rd/effects/path_tracer.h" // GodotNext: path_tracer (#167)
#include "servers/rendering/renderer_rd/effects/tsr_presets.h"
#include "servers/rendering/renderer_rd/storage_rd/texture_storage.h"
#include "servers/rendering/rendering_device_binds.h"
#include "servers/rendering/rendering_server.h" // IWYU pragma: keep // Needed to bind RSE enums.
#include "servers/rendering/rendering_server_enums.h"

RenderSceneBuffersRD::RenderSceneBuffersRD() {
}

RenderSceneBuffersRD::~RenderSceneBuffersRD() {
	DenoiserBypass::clear_rb(this);
	cleanup();

	data_buffers.clear();

	if (RendererRD::MaterialStorage *material_storage = RendererRD::MaterialStorage::get_singleton()) {
		material_storage->samplers_rd_free(samplers);
	}
}

void RenderSceneBuffersRD::_bind_methods() {
	ClassDB::bind_method(D_METHOD("has_texture", "context", "name"), &RenderSceneBuffersRD::has_texture);
	ClassDB::bind_method(D_METHOD("create_texture", "context", "name", "data_format", "usage_bits", "texture_samples", "size", "layers", "mipmaps", "unique", "discardable"), &RenderSceneBuffersRD::create_texture);
	ClassDB::bind_method(D_METHOD("create_texture_from_format", "context", "name", "format", "view", "unique"), &RenderSceneBuffersRD::_create_texture_from_format);
	ClassDB::bind_method(D_METHOD("create_texture_view", "context", "name", "view_name", "view"), &RenderSceneBuffersRD::_create_texture_view);
	ClassDB::bind_method(D_METHOD("get_texture", "context", "name"), &RenderSceneBuffersRD::get_texture);
	ClassDB::bind_method(D_METHOD("get_texture_format", "context", "name"), &RenderSceneBuffersRD::_get_texture_format);
	ClassDB::bind_method(D_METHOD("get_texture_slice", "context", "name", "layer", "mipmap", "layers", "mipmaps"), &RenderSceneBuffersRD::get_texture_slice);
	ClassDB::bind_method(D_METHOD("get_texture_slice_view", "context", "name", "layer", "mipmap", "layers", "mipmaps", "view"), &RenderSceneBuffersRD::_get_texture_slice_view);
	ClassDB::bind_method(D_METHOD("get_texture_slice_size", "context", "name", "mipmap"), &RenderSceneBuffersRD::get_texture_slice_size);
	ClassDB::bind_method(D_METHOD("clear_context", "context"), &RenderSceneBuffersRD::clear_context);
	ClassDB::bind_method(D_METHOD("get_context_memory_bytes", "context"), &RenderSceneBuffersRD::get_context_memory_bytes);

	// Access to some core buffers so users don't need to know their names.
	ClassDB::bind_method(D_METHOD("get_color_texture", "msaa"), &RenderSceneBuffersRD::_get_color_texture, DEFVAL(false));
	ClassDB::bind_method(D_METHOD("get_color_layer", "layer", "msaa"), &RenderSceneBuffersRD::_get_color_layer, DEFVAL(false));
	ClassDB::bind_method(D_METHOD("get_depth_texture", "msaa"), &RenderSceneBuffersRD::_get_depth_texture, DEFVAL(false));
	ClassDB::bind_method(D_METHOD("get_depth_layer", "layer", "msaa"), &RenderSceneBuffersRD::_get_depth_layer, DEFVAL(false));
	ClassDB::bind_method(D_METHOD("get_velocity_texture", "msaa"), &RenderSceneBuffersRD::_get_velocity_texture, DEFVAL(false));
	ClassDB::bind_method(D_METHOD("get_velocity_layer", "layer", "msaa"), &RenderSceneBuffersRD::_get_velocity_layer, DEFVAL(false));

	// Expose a few properties we're likely to use externally
	ClassDB::bind_method(D_METHOD("get_render_target"), &RenderSceneBuffersRD::get_render_target);
	ClassDB::bind_method(D_METHOD("get_view_count"), &RenderSceneBuffersRD::get_view_count);
	ClassDB::bind_method(D_METHOD("get_internal_size"), &RenderSceneBuffersRD::get_internal_size);
	ClassDB::bind_method(D_METHOD("get_max_internal_size"), &RenderSceneBuffersRD::get_max_internal_size);
	ClassDB::bind_method(D_METHOD("get_target_size"), &RenderSceneBuffersRD::get_target_size);
	ClassDB::bind_method(D_METHOD("get_scaling_3d_mode"), &RenderSceneBuffersRD::get_scaling_3d_mode);
	ClassDB::bind_method(D_METHOD("get_fsr_sharpness"), &RenderSceneBuffersRD::get_fsr_sharpness);
	ClassDB::bind_method(D_METHOD("get_msaa_3d"), &RenderSceneBuffersRD::get_msaa_3d);
	ClassDB::bind_method(D_METHOD("get_texture_samples"), &RenderSceneBuffersRD::get_texture_samples);
	ClassDB::bind_method(D_METHOD("get_screen_space_aa"), &RenderSceneBuffersRD::get_screen_space_aa);
	ClassDB::bind_method(D_METHOD("get_use_taa"), &RenderSceneBuffersRD::get_use_taa);
	ClassDB::bind_method(D_METHOD("get_use_debanding"), &RenderSceneBuffersRD::get_use_debanding);
}

void RenderSceneBuffersRD::update_sizes(NamedTexture &p_named_texture) {
	ERR_FAIL_COND(p_named_texture.texture.is_null());

	p_named_texture.sizes.resize(p_named_texture.format.mipmaps);

	Size2i mipmap_size = Size2i(p_named_texture.format.width, p_named_texture.format.height);
	for (uint32_t mipmap = 0; mipmap < p_named_texture.format.mipmaps; mipmap++) {
		p_named_texture.sizes.ptrw()[mipmap] = mipmap_size;

		mipmap_size = Size2i(mipmap_size.width >> 1, mipmap_size.height >> 1).maxi(1);
	}
}

void RenderSceneBuffersRD::free_named_texture(NamedTexture &p_named_texture) {
	if (p_named_texture.texture.is_valid()) {
		RD::get_singleton()->free_rid(p_named_texture.texture);
	}
	p_named_texture.texture = RID();
	p_named_texture.slices.clear(); // slices should be freed automatically as dependents...
}

void RenderSceneBuffersRD::update_samplers() {
	// GodotNext: pt_temporal_upscaler_extension (#192). CUSTOM uses its
	// extension's mip bias offset, and the result is kept in
	// computed_mipmap_bias (the local is renamed so it does not shadow it).
	float sampler_mipmap_bias = texture_mipmap_bias;

	if (use_taa || (RSE::scaling_3d_mode_type(scaling_3d_mode) == RSE::VIEWPORT_SCALING_3D_TYPE_TEMPORAL)) {
		float offset = -0.5f;
		if (scaling_3d_mode == RSE::VIEWPORT_SCALING_3D_MODE_DLSS || scaling_3d_mode == RSE::VIEWPORT_SCALING_3D_MODE_CUSTOM) {
			TemporalUpscaler *upscaler = TemporalUpscalerRegistry::get(scaling_3d_mode);
			if (upscaler != nullptr) {
				offset = upscaler->mip_bias_offset();
			}
		} else if (scaling_3d_mode == RSE::VIEWPORT_SCALING_3D_MODE_TSR) {
			offset = nextgi_tsr_mip_bias_offset();
		}
		sampler_mipmap_bias += offset;
	}

	if (screen_space_aa == RSE::VIEWPORT_SCREEN_SPACE_AA_FXAA) {
		// Use negative mipmap LOD bias when FXAA is enabled to compensate for loss of sharpness.
		// If both TAA and FXAA are enabled, combine their negative LOD biases together.
		sampler_mipmap_bias -= 0.25;
	}

	computed_mipmap_bias = sampler_mipmap_bias;

	if (RendererRD::MaterialStorage *material_storage = RendererRD::MaterialStorage::get_singleton()) {
		material_storage->samplers_rd_free(samplers);
		samplers = material_storage->samplers_rd_allocate(sampler_mipmap_bias, anisotropic_filtering_level);
	}
}

void RenderSceneBuffersRD::cleanup() {
	// Free our data buffers (but don't destroy them)
	for (KeyValue<StringName, Ref<RenderBufferCustomDataRD>> &E : data_buffers) {
		E.value->free_data();
	}

	// Clear our named textures
	for (KeyValue<NTKey, NamedTexture> &E : named_textures) {
		free_named_texture(E.value);
	}
	named_textures.clear();

	// GodotNext: nextgeo_sw_raster (#162)
	if (nextgeo_vis64_buffer.is_valid()) {
		RD::get_singleton()->free_rid(nextgeo_vis64_buffer);
		nextgeo_vis64_buffer = RID();
	}

	// Clear weight_buffer / blur textures.
	for (WeightBuffers &weight_buffer : weight_buffers) {
		if (weight_buffer.weight.is_valid()) {
			RD::get_singleton()->free_rid(weight_buffer.weight);
			weight_buffer.weight = RID();
		}
	}

#ifdef METAL_ENABLED
	if (mfx_spatial_context) {
		memdelete(mfx_spatial_context);
		mfx_spatial_context = nullptr;
	}
#endif
}

bool RenderSceneBuffersRD::is_output_sized_named_texture(const StringName &p_context, const StringName &p_texture_name) {
	if (p_context == RB_SCOPE_BUFFERS) {
		return p_texture_name == RB_TEX_COLOR_UPSCALED || p_texture_name == RB_TEX_BLUR_0 || p_texture_name == RB_TEX_BLUR_1;
	}
	if (p_context == RB_SCOPE_TSR) {
		return p_texture_name == SNAME("history_color_0") ||
				p_texture_name == SNAME("history_color_1") ||
				p_texture_name == SNAME("history_meta_0") ||
				p_texture_name == SNAME("history_meta_1") ||
				// GodotNext: pt_tsr_stability (#198). Persistent frames survive a dynamic-resolution step.
				p_texture_name == SNAME("persistent_frames");
	}
	// GodotNext: pt_tsr_stability (#198).
	if (p_context == RB_SCOPE_TSR_DEBUG) {
		return p_texture_name == SNAME("debug_view");
	}
	if (p_context == SNAME("Tonemapper")) {
		return p_texture_name == SNAME("destination");
	}
	if (p_context == SNAME("rb_smaa")) {
		return p_texture_name == SNAME("edges_tex") ||
				p_texture_name == SNAME("blend_tex") ||
				p_texture_name == SNAME("stencil");
	}
	return false;
}

bool RenderSceneBuffersRD::can_configure_internal_only(const RenderSceneBuffersConfiguration *p_config) const {
	if (p_config == nullptr) {
		return false;
	}
	if (internal_size == Size2i(0, 0) || target_size == Size2i(0, 0) || max_internal_size == Size2i(0, 0)) {
		return false;
	}
	const Size2i next_internal = p_config->get_internal_size();
	if (next_internal.x <= 0 || next_internal.y <= 0) {
		return false;
	}
	if (RSE::scaling_3d_mode_type(scaling_3d_mode) != RSE::VIEWPORT_SCALING_3D_TYPE_TEMPORAL) {
		return false;
	}
	if (p_config->get_scaling_3d_mode() != scaling_3d_mode) {
		return false;
	}
	// GodotNext: pt_temporal_upscaler_extension (#192). A different CUSTOM
	// adapter, or a re-registered one (whose mip bias offset may have changed),
	// needs a full configure.
	if (scaling_3d_mode == RSE::VIEWPORT_SCALING_3D_MODE_CUSTOM && (TemporalUpscalerRegistry::get_custom_upscaler_id() != active_custom_upscaler_id || TemporalUpscalerRegistry::get_custom_upscaler_revision() != active_custom_upscaler_revision)) {
		return false;
	}
	if (p_config->get_render_target() != render_target) {
		return false;
	}
	if (render_target.is_valid()) {
		if (RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton()) {
			if (texture_storage->render_target_is_using_hdr(render_target) != force_hdr) {
				return false;
			}
			if (texture_storage->render_target_get_vrs_mode(render_target) != vrs_mode) {
				return false;
			}
		}
	}
	if (p_config->get_target_size() != target_size ||
			p_config->get_view_count() != view_count ||
			view_count == 0 ||
			p_config->get_msaa_3d() != msaa_3d ||
			p_config->get_screen_space_aa() != screen_space_aa ||
			p_config->get_fsr_sharpness() != fsr_sharpness ||
			p_config->get_tsr_quality() != tsr_quality ||
			p_config->get_anisotropic_filtering_level() != anisotropic_filtering_level ||
			p_config->get_use_taa() != use_taa ||
			p_config->get_use_debanding() != use_debanding) {
		return false;
	}

	const bool next_has_explicit_max = p_config->get_max_internal_size() != Size2i(0, 0);
	if (next_has_explicit_max != has_explicit_max_internal_size) {
		return false;
	}
	if (next_has_explicit_max && p_config->get_max_internal_size().max(next_internal) != max_internal_size) {
		return false;
	}
	if (p_config->get_min_internal_size() != Size2i(0, 0) && p_config->get_min_internal_size().min(next_internal) != min_internal_size) {
		return false;
	}
	if (next_internal.x > max_internal_size.x || next_internal.y > max_internal_size.y) {
		return false;
	}
	if (next_internal.x < min_internal_size.x || next_internal.y < min_internal_size.y) {
		return false;
	}

	return true;
}

void RenderSceneBuffersRD::configure(const RenderSceneBuffersConfiguration *p_config) {
	ERR_FAIL_NULL(p_config);
	ERR_FAIL_COND_MSG(p_config->get_view_count() == 0, "Must have at least 1 view");

	if (can_configure_internal_only(p_config)) {
		const Size2i prev_internal_size = internal_size;
		const float prev_mipmap_bias = texture_mipmap_bias;
		internal_size = p_config->get_internal_size();
		texture_mipmap_bias = p_config->get_texture_mipmap_bias();
		if (texture_mipmap_bias != prev_mipmap_bias) {
			update_samplers();
		}
		if (internal_size == prev_internal_size) {
			return;
		}

		Vector<NTKey> views_to_free;
		Vector<NTKey> textures_to_free;
		for (const KeyValue<NTKey, NamedTexture> &E : named_textures) {
			if (is_output_sized_named_texture(E.key.context, E.key.buffer_name)) {
				continue;
			}
			if (E.value.is_view) {
				views_to_free.push_back(E.key);
			} else {
				textures_to_free.push_back(E.key);
			}
		}
		for (const NTKey &key : views_to_free) {
			free_named_texture(named_textures[key]);
			named_textures.erase(key);
		}
		for (const NTKey &key : textures_to_free) {
			free_named_texture(named_textures[key]);
			named_textures.erase(key);
		}

		if (RD::get_singleton() != nullptr) {
			const bool resolve_target = msaa_3d != RSE::VIEWPORT_MSAA_DISABLED;
			create_texture(RB_SCOPE_BUFFERS, RB_TEX_COLOR, get_base_data_format(), get_color_usage_bits(resolve_target, false, can_be_storage));
			create_texture(RB_SCOPE_BUFFERS, RB_TEX_DEPTH, get_depth_format(resolve_target, false, can_be_storage), get_depth_usage_bits(resolve_target, false, can_be_storage));

			if (msaa_3d == RSE::VIEWPORT_MSAA_DISABLED) {
				texture_samples = RD::TEXTURE_SAMPLES_1;
			} else {
				texture_samples = msaa_to_samples(msaa_3d);
				create_texture(RB_SCOPE_BUFFERS, RB_TEX_COLOR_MSAA, get_base_data_format(), get_color_usage_bits(false, true, can_be_storage), texture_samples, Size2i(), 0, 1, true, true);
				create_texture(RB_SCOPE_BUFFERS, RB_TEX_DEPTH_MSAA, get_depth_format(false, true, can_be_storage), get_depth_usage_bits(false, true, can_be_storage), texture_samples, Size2i(), 0, 1, true, true);
			}

			if (vrs && vrs_mode != RSE::VIEWPORT_VRS_DISABLED) {
				create_texture(RB_SCOPE_VRS, RB_TEXTURE, get_vrs_format(), get_vrs_usage_bits(), RD::TEXTURE_SAMPLES_1, vrs->get_vrs_texture_size(internal_size));
			}
		} else {
			texture_samples = (msaa_3d == RSE::VIEWPORT_MSAA_DISABLED) ? RD::TEXTURE_SAMPLES_1 : msaa_to_samples(msaa_3d);
		}

		for (KeyValue<StringName, Ref<RenderBufferCustomDataRD>> &E : data_buffers) {
			E.value->configure_internal_size(this);
		}
		return;
	}

	RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();

	render_target = p_config->get_render_target();
	force_hdr = (texture_storage && render_target.is_valid()) ? texture_storage->render_target_is_using_hdr(render_target) : false;

	target_size = p_config->get_target_size();
	internal_size = p_config->get_internal_size();
	has_explicit_max_internal_size = p_config->get_max_internal_size() != Size2i(0, 0);
	max_internal_size = has_explicit_max_internal_size ? p_config->get_max_internal_size().max(internal_size) : internal_size;
	min_internal_size = (p_config->get_min_internal_size() != Size2i(0, 0)) ? p_config->get_min_internal_size().min(internal_size) : Size2i(1, 1);
	view_count = p_config->get_view_count();

	scaling_3d_mode = p_config->get_scaling_3d_mode();
	// GodotNext: pt_temporal_upscaler_extension (#192).
	active_custom_upscaler_id = scaling_3d_mode == RSE::VIEWPORT_SCALING_3D_MODE_CUSTOM ? TemporalUpscalerRegistry::get_custom_upscaler_id() : 0;
	active_custom_upscaler_revision = scaling_3d_mode == RSE::VIEWPORT_SCALING_3D_MODE_CUSTOM ? TemporalUpscalerRegistry::get_custom_upscaler_revision() : 0;
	msaa_3d = p_config->get_msaa_3d();
	screen_space_aa = p_config->get_screen_space_aa();

	fsr_sharpness = p_config->get_fsr_sharpness();
	tsr_quality = p_config->get_tsr_quality();
	texture_mipmap_bias = p_config->get_texture_mipmap_bias();
	anisotropic_filtering_level = p_config->get_anisotropic_filtering_level();
	use_taa = p_config->get_use_taa();
	use_debanding = p_config->get_use_debanding();

	temporal_history_reset.request();
	vrs_mode = (texture_storage && render_target.is_valid()) ? texture_storage->render_target_get_vrs_mode(render_target) : RSE::VIEWPORT_VRS_DISABLED;

	update_samplers();

	// cleanout any old buffers we had.
	cleanup();

	if (RD::get_singleton() != nullptr) {
		// Create our color buffer.
		const bool resolve_target = msaa_3d != RSE::VIEWPORT_MSAA_DISABLED;
		create_texture(RB_SCOPE_BUFFERS, RB_TEX_COLOR, get_base_data_format(), get_color_usage_bits(resolve_target, false, can_be_storage));

		// TODO: Detect when it is safe to use RD::TEXTURE_USAGE_TRANSIENT_BIT for RB_TEX_DEPTH, RB_TEX_COLOR_MSAA and/or RB_TEX_DEPTH_MSAA.
		// (it means we cannot sample from it, we cannot copy from/to it) to save VRAM (and maybe performance too).

		// Create our depth buffer.
		create_texture(RB_SCOPE_BUFFERS, RB_TEX_DEPTH, get_depth_format(resolve_target, false, can_be_storage), get_depth_usage_bits(resolve_target, false, can_be_storage));

		// Create our MSAA buffers.
		if (msaa_3d == RSE::VIEWPORT_MSAA_DISABLED) {
			texture_samples = RD::TEXTURE_SAMPLES_1;
		} else {
			texture_samples = msaa_to_samples(msaa_3d);
			create_texture(RB_SCOPE_BUFFERS, RB_TEX_COLOR_MSAA, get_base_data_format(), get_color_usage_bits(false, true, can_be_storage), texture_samples, Size2i(), 0, 1, true, true);
			create_texture(RB_SCOPE_BUFFERS, RB_TEX_DEPTH_MSAA, get_depth_format(false, true, can_be_storage), get_depth_usage_bits(false, true, can_be_storage), texture_samples, Size2i(), 0, 1, true, true);
		}

		// VRS (note, our vrs object will only be set if VRS is supported)
		RID vrs_texture;
		if (vrs && vrs_mode != RSE::VIEWPORT_VRS_DISABLED) {
			vrs_texture = create_texture(RB_SCOPE_VRS, RB_TEXTURE, get_vrs_format(), get_vrs_usage_bits(), RD::TEXTURE_SAMPLES_1, vrs->get_vrs_texture_size(internal_size));
		}
	} else {
		texture_samples = (msaa_3d == RSE::VIEWPORT_MSAA_DISABLED) ? RD::TEXTURE_SAMPLES_1 : msaa_to_samples(msaa_3d);
	}

	// (re-)configure any named buffers
	for (KeyValue<StringName, Ref<RenderBufferCustomDataRD>> &E : data_buffers) {
		E.value->configure(this);
	}
}

void RenderSceneBuffersRD::configure_for_reflections(const Size2i p_reflection_size) {
	// For now our render buffers for reflections are only used for effects/environment (Sky/Fog/Etc)
	// Possibly at some point move our entire reflection atlas buffer management into this class

	target_size = p_reflection_size;
	internal_size = p_reflection_size;
	max_internal_size = p_reflection_size;
	min_internal_size = p_reflection_size;
	has_explicit_max_internal_size = false;
	render_target = RID();
	scaling_3d_mode = RSE::VIEWPORT_SCALING_3D_MODE_OFF;
	tsr_quality = RSE::VIEWPORT_TSR_QUALITY_EPIC;
	fsr_sharpness = 0.0;
	msaa_3d = RSE::VIEWPORT_MSAA_DISABLED;
	screen_space_aa = RSE::VIEWPORT_SCREEN_SPACE_AA_DISABLED;
	use_taa = false;
	use_debanding = false;
	view_count = 1;

	// cleanout any old buffers we had.
	cleanup();

	// (re-)configure any named buffers
	for (KeyValue<StringName, Ref<RenderBufferCustomDataRD>> &E : data_buffers) {
		E.value->configure(this);
	}
}

void RenderSceneBuffersRD::set_fsr_sharpness(float p_fsr_sharpness) {
	fsr_sharpness = p_fsr_sharpness;
}

void RenderSceneBuffersRD::set_texture_mipmap_bias(float p_texture_mipmap_bias) {
	texture_mipmap_bias = p_texture_mipmap_bias;

	update_samplers();
}

void RenderSceneBuffersRD::set_anisotropic_filtering_level(RSE::ViewportAnisotropicFiltering p_anisotropic_filtering_level) {
	anisotropic_filtering_level = p_anisotropic_filtering_level;

	update_samplers();
}

// GodotNext: path_tracer (#167), path_tracer_denoise (#168)
void RenderSceneBuffersRD::set_path_tracing(bool p_enabled, int p_samples, int p_max_bounces, float p_firefly_clamp, RSE::ViewportPathTracingDenoiser p_denoiser, bool p_denoise_requested) {
	path_tracing_enabled = p_enabled;
	path_tracing_samples = p_samples;
	path_tracing_max_bounces = p_max_bounces;
	path_tracing_firefly_clamp = p_firefly_clamp;
	path_tracing_denoiser = p_denoiser;
	path_tracing_denoise_requested = path_tracing_denoise_requested || p_denoise_requested;
}

Dictionary RenderSceneBuffersRD::get_path_tracing_info() const {
	Dictionary info;
	RendererRD::PathTracerView *view = RendererRD::PathTracer::get_view(const_cast<RenderSceneBuffersRD *>(this), false);
	if (view != nullptr) {
		view->fill_info(info);
	} else {
		info["status"] = RendererRD::path_tracer_status_name(RendererRD::PATH_TRACER_STATUS_OFF);
		info["oidn_available"] = RendererRD::PathTracer::is_oidn_available();
		info["oidn_backend"] = String(RendererRD::PathTracer::get_oidn_backend_name());
	}
	return info;
}

void RenderSceneBuffersRD::set_use_debanding(bool p_use_debanding) {
	use_debanding = p_use_debanding;
}

#ifdef METAL_ENABLED
void RenderSceneBuffersRD::ensure_mfx(RendererRD::MFXSpatialEffect *p_effect) {
	if (mfx_spatial_context) {
		return;
	}

	RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();
	RenderingDevice *rd = RD::get_singleton();

	// Determine the output format of the render target.
	RID dest = texture_storage->render_target_get_rd_texture(render_target);
	RD::TextureFormat tf = rd->texture_get_format(dest);
	RD::DataFormat output_format = tf.format;

	RendererRD::MFXSpatialEffect::CreateParams params = {
		.input_size = internal_size,
		.output_size = target_size,
		.input_format = get_base_data_format(),
		.output_format = output_format,
	};

	mfx_spatial_context = p_effect->create_context(params);
}
#endif

// Named textures

bool RenderSceneBuffersRD::has_texture(const StringName &p_context, const StringName &p_texture_name) const {
	NTKey key(p_context, p_texture_name);

	return named_textures.has(key);
}

RID RenderSceneBuffersRD::create_texture(const StringName &p_context, const StringName &p_texture_name, const RD::DataFormat p_data_format, const uint32_t p_usage_bits, const RD::TextureSamples p_texture_samples, const Size2i p_size, const uint32_t p_layers, const uint32_t p_mipmaps, bool p_unique, bool p_discardable) {
	// Keep some useful data, we use default values when these are 0.
	Size2i size = p_size == Size2i(0, 0) ? internal_size : p_size;
	uint32_t layers = p_layers == 0 ? view_count : p_layers;
	uint32_t mipmaps = p_mipmaps == 0 ? 1 : p_mipmaps;

	// Create our texture
	RD::TextureFormat tf;
	tf.format = p_data_format;
	if (layers > 1) {
		tf.texture_type = RD::TEXTURE_TYPE_2D_ARRAY;
	}

	tf.width = size.x;
	tf.height = size.y;
	tf.depth = 1;
	tf.array_layers = layers;
	tf.mipmaps = mipmaps;
	tf.usage_bits = p_usage_bits;
	tf.samples = p_texture_samples;
	tf.is_discardable = p_discardable;

	return create_texture_from_format(p_context, p_texture_name, tf, RD::TextureView(), p_unique);
}

RID RenderSceneBuffersRD::_create_texture_from_format(const StringName &p_context, const StringName &p_texture_name, const Ref<RDTextureFormat> &p_texture_format, const Ref<RDTextureView> &p_view, bool p_unique) {
	ERR_FAIL_COND_V(p_texture_format.is_null(), RID());

	RD::TextureView texture_view;
	if (p_view.is_valid()) { // only use when supplied, else default.
		texture_view = p_view->base;
	}

	return create_texture_from_format(p_context, p_texture_name, p_texture_format->base, texture_view, p_unique);
}

RID RenderSceneBuffersRD::create_texture_from_format(const StringName &p_context, const StringName &p_texture_name, const RD::TextureFormat &p_texture_format, RD::TextureView p_view, bool p_unique) {
	// TODO p_unique, if p_unique is true, this is a texture that can be shared. This will be implemented later as an optimization.

	NTKey key(p_context, p_texture_name);

	// check if this is a known texture
	if (named_textures.has(key)) {
		return named_textures[key].texture;
	}

	// Add a new entry..
	NamedTexture &named_texture = named_textures[key];
	named_texture.format = p_texture_format;
	named_texture.is_unique = p_unique;
	named_texture.texture = RD::get_singleton()->texture_create(p_texture_format, p_view);

	Array arr = { p_context, p_texture_name };
	RD::get_singleton()->set_resource_name(named_texture.texture, String("RenderBuffer {0}/{1}").format(arr));

	update_sizes(named_texture);

	// The rest is lazy created..

	return named_texture.texture;
}

RID RenderSceneBuffersRD::_create_texture_view(const StringName &p_context, const StringName &p_texture_name, const StringName &p_view_name, const Ref<RDTextureView> p_view) {
	RD::TextureView texture_view;
	if (p_view.is_valid()) { // only use when supplied, else default.
		texture_view = p_view->base;
	}

	return create_texture_view(p_context, p_texture_name, p_view_name, texture_view);
}

RID RenderSceneBuffersRD::create_texture_view(const StringName &p_context, const StringName &p_texture_name, const StringName &p_view_name, RD::TextureView p_view) {
	NTKey view_key(p_context, p_view_name);

	// check if this is a known texture
	if (named_textures.has(view_key)) {
		return named_textures[view_key].texture;
	}

	NTKey key(p_context, p_texture_name);

	ERR_FAIL_COND_V(!named_textures.has(key), RID());

	NamedTexture &named_texture = named_textures[key];
	NamedTexture &view_texture = named_textures[view_key];

	view_texture.format = named_texture.format;
	view_texture.is_unique = named_texture.is_unique;
	view_texture.is_view = true;

	view_texture.texture = RD::get_singleton()->texture_create_shared(p_view, named_texture.texture);

	Array arr = { p_context, p_view_name };
	RD::get_singleton()->set_resource_name(view_texture.texture, String("RenderBuffer View {0}/{1}").format(arr));

	update_sizes(named_texture);

	return view_texture.texture;
}

RID RenderSceneBuffersRD::get_texture(const StringName &p_context, const StringName &p_texture_name) const {
	NTKey key(p_context, p_texture_name);

	ERR_FAIL_COND_V(!named_textures.has(key), RID());

	return named_textures[key].texture;
}

Ref<RDTextureFormat> RenderSceneBuffersRD::_get_texture_format(const StringName &p_context, const StringName &p_texture_name) const {
	Ref<RDTextureFormat> tf;
	tf.instantiate();

	tf->base = get_texture_format(p_context, p_texture_name);

	return tf;
}

RID RenderSceneBuffersRD::_get_texture_slice_view(const StringName &p_context, const StringName &p_texture_name, const uint32_t p_layer, const uint32_t p_mipmap, const uint32_t p_layers, const uint32_t p_mipmaps, const Ref<RDTextureView> p_view) {
	RD::TextureView texture_view;
	if (p_view.is_valid()) {
		texture_view = p_view->base;
	}

	return get_texture_slice_view(p_context, p_texture_name, p_layer, p_mipmap, p_layers, p_mipmaps, texture_view);
}

const RD::TextureFormat RenderSceneBuffersRD::get_texture_format(const StringName &p_context, const StringName &p_texture_name) const {
	NTKey key(p_context, p_texture_name);

	ERR_FAIL_COND_V(!named_textures.has(key), RD::TextureFormat());

	return named_textures[key].format;
}

RID RenderSceneBuffersRD::get_texture_slice(const StringName &p_context, const StringName &p_texture_name, const uint32_t p_layer, const uint32_t p_mipmap, const uint32_t p_layers, const uint32_t p_mipmaps) {
	return get_texture_slice_view(p_context, p_texture_name, p_layer, p_mipmap, p_layers, p_mipmaps, RD::TextureView());
}

RID RenderSceneBuffersRD::get_texture_slice_view(const StringName &p_context, const StringName &p_texture_name, const uint32_t p_layer, const uint32_t p_mipmap, const uint32_t p_layers, const uint32_t p_mipmaps, RD::TextureView p_view) {
	NTKey key(p_context, p_texture_name);

	// check if this is a known texture
	ERR_FAIL_COND_V(!named_textures.has(key), RID());
	NamedTexture &named_texture = named_textures[key];
	ERR_FAIL_COND_V(named_texture.texture.is_null(), RID());

	// check if we're in bounds
	ERR_FAIL_UNSIGNED_INDEX_V(p_layer, named_texture.format.array_layers, RID());
	ERR_FAIL_COND_V(p_layers == 0, RID());
	ERR_FAIL_COND_V(p_layer + p_layers > named_texture.format.array_layers, RID());
	ERR_FAIL_UNSIGNED_INDEX_V(p_mipmap, named_texture.format.mipmaps, RID());
	ERR_FAIL_COND_V(p_mipmaps == 0, RID());
	ERR_FAIL_COND_V(p_mipmap + p_mipmaps > named_texture.format.mipmaps, RID());

	// asking the whole thing? just return the original
	RD::TextureView default_view = RD::TextureView();
	RD::TextureSliceType slice_type = (p_layers > 1 ? RD::TEXTURE_SLICE_2D_ARRAY : RD::TEXTURE_SLICE_2D);
	if (p_layer == 0 && p_mipmap == 0 && named_texture.format.array_layers == p_layers && named_texture.format.mipmaps == p_mipmaps && p_view == default_view && ((named_texture.format.texture_type == RD::TEXTURE_TYPE_2D && slice_type == RD::TEXTURE_SLICE_2D) || (named_texture.format.texture_type == RD::TEXTURE_TYPE_2D_ARRAY && slice_type == RD::TEXTURE_SLICE_2D_ARRAY))) {
		return named_texture.texture;
	}

	// see if we have this
	NTSliceKey slice_key(p_layer, p_layers, p_mipmap, p_mipmaps, p_view, slice_type);
	if (named_texture.slices.has(slice_key)) {
		return named_texture.slices[slice_key];
	}

	// create our slice
	RID &slice = named_texture.slices[slice_key];
	slice = RD::get_singleton()->texture_create_shared_from_slice(p_view, named_texture.texture, p_layer, p_mipmap, p_mipmaps, slice_type, p_layers);

	Array arr = {
		p_context,
		p_texture_name,
		itos(p_layer),
		itos(p_layers),
		itos(p_mipmap),
		itos(p_mipmaps),
		itos(p_view.format_override),
		itos(p_view.swizzle_r),
		itos(p_view.swizzle_g),
		itos(p_view.swizzle_b),
		itos(p_view.swizzle_a)
	};
	RD::get_singleton()->set_resource_name(slice, String("RenderBuffer {0}/{1}, layer {2}/{3}, mipmap {4}/{5}, view {6}/{7}/{8}/{9}/{10}").format(arr));

	// and return our slice
	return slice;
}

Size2i RenderSceneBuffersRD::get_texture_slice_size(const StringName &p_context, const StringName &p_texture_name, const uint32_t p_mipmap) {
	NTKey key(p_context, p_texture_name);

	// check if this is a known texture
	ERR_FAIL_COND_V(!named_textures.has(key), Size2i());
	NamedTexture &named_texture = named_textures[key];
	ERR_FAIL_COND_V(named_texture.texture.is_null(), Size2i());

	// check if we're in bounds
	ERR_FAIL_UNSIGNED_INDEX_V(p_mipmap, named_texture.format.mipmaps, Size2i());

	// return our size
	return named_texture.sizes[p_mipmap];
}

void RenderSceneBuffersRD::clear_context(const StringName &p_context) {
	Vector<NTKey> to_free; // free these

	// Find all entries for our context, we don't want to free them yet or our loop fails.
	for (KeyValue<NTKey, NamedTexture> &E : named_textures) {
		if (E.key.context == p_context) {
			to_free.push_back(E.key);
		}
	}

	// Now free these and remove them from our textures
	for (NTKey &key : to_free) {
		free_named_texture(named_textures[key]);
		named_textures.erase(key);
	}
}

bool RenderSceneBuffersRD::free_texture(const StringName &p_context, const StringName &p_texture_name) {
	NTKey key(p_context, p_texture_name);
	if (!named_textures.has(key)) {
		return false;
	}
	free_named_texture(named_textures[key]);
	named_textures.erase(key);
	return true;
}

uint64_t RenderSceneBuffersRD::get_context_memory_bytes(const StringName &p_context) const {
	uint64_t total_bytes = 0;

	for (const KeyValue<NTKey, NamedTexture> &E : named_textures) {
		if (E.key.context != p_context || E.value.is_view || E.value.texture.is_null()) {
			continue;
		}
		const RD::TextureFormat &tf = E.value.format;
		const uint32_t mipmaps = MAX(1u, tf.mipmaps);
		const uint64_t layers = uint64_t(MAX(1u, tf.array_layers));
		const uint64_t samples = uint64_t(1u) << uint32_t(tf.samples);
		const uint64_t pixel_size = uint64_t(RD::get_image_format_pixel_size(tf.format));

		uint32_t w = MAX(1u, tf.width);
		uint32_t h = MAX(1u, tf.height);
		uint32_t d = MAX(1u, tf.depth);
		uint64_t mip_total = 0;

		for (uint32_t i = 0; i < mipmaps; i++) {
			mip_total += uint64_t(w) * uint64_t(h) * uint64_t(d) * pixel_size;
			w = MAX(1u, w >> 1);
			h = MAX(1u, h >> 1);
			d = MAX(1u, d >> 1);
		}

		total_bytes += mip_total * layers * samples;
	}

	return total_bytes;
}

// Allocate shared buffers
void RenderSceneBuffersRD::allocate_blur_textures() {
	if (has_texture(RB_SCOPE_BUFFERS, RB_TEX_BLUR_0)) {
		// already allocated...
		return;
	}

	Size2i blur_size = internal_size;
	if (RSE::scaling_3d_mode_type(scaling_3d_mode) == RSE::VIEWPORT_SCALING_3D_TYPE_TEMPORAL) {
		// The blur texture should be as big as the target size when using an upscaler.
		blur_size = target_size;
	}

	uint32_t mipmaps_required = Image::get_image_required_mipmaps(blur_size.x, blur_size.y, Image::FORMAT_RGBAH);

	uint32_t usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
	if (can_be_storage) {
		usage_bits += RD::TEXTURE_USAGE_STORAGE_BIT;
	} else {
		usage_bits += RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT;
	}

	create_texture(RB_SCOPE_BUFFERS, RB_TEX_BLUR_0, get_base_data_format(), usage_bits, RD::TEXTURE_SAMPLES_1, blur_size, view_count, mipmaps_required);
	create_texture(RB_SCOPE_BUFFERS, RB_TEX_BLUR_1, get_base_data_format(), usage_bits, RD::TEXTURE_SAMPLES_1, Size2i(blur_size.x >> 1, blur_size.y >> 1), view_count, mipmaps_required - 1);

	// TODO redo this:
	if (!can_be_storage) {
		// create 4 weight textures, 2 full size, 2 half size

		RD::TextureFormat tf;
		tf.format = RD::DATA_FORMAT_R16_SFLOAT; // We could probably use DATA_FORMAT_R8_SNORM if we don't pre-multiply by blur_size but that depends on whether we can remove DEPTH_GAP
		tf.width = blur_size.x;
		tf.height = blur_size.y;
		tf.texture_type = RD::TEXTURE_TYPE_2D;
		tf.array_layers = 1; // Our DOF effect handles one eye per turn
		tf.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT | RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT;
		tf.mipmaps = 1;
		for (uint32_t i = 0; i < 4; i++) {
			// associated blur texture
			RID texture;
			if (i == 1) {
				texture = get_texture_slice(RB_SCOPE_BUFFERS, RB_TEX_BLUR_0, 0, 0);
			} else if (i == 2) {
				texture = get_texture_slice(RB_SCOPE_BUFFERS, RB_TEX_BLUR_1, 0, 0);
			} else if (i == 3) {
				texture = get_texture_slice(RB_SCOPE_BUFFERS, RB_TEX_BLUR_0, 0, 1);
			}

			// create weight texture
			weight_buffers[i].weight = RD::get_singleton()->texture_create(tf, RD::TextureView());

			// create frame buffer
			Vector<RID> fb;
			if (i != 0) {
				fb.push_back(texture);
			}
			fb.push_back(weight_buffers[i].weight);
			weight_buffers[i].fb = RD::get_singleton()->framebuffer_create(fb);

			if (i == 1) {
				// next 2 are half size
				tf.width = MAX(1u, tf.width >> 1);
				tf.height = MAX(1u, tf.height >> 1);
			}
		}
	}
}

// Data buffers

bool RenderSceneBuffersRD::has_custom_data(const StringName &p_name) {
	return data_buffers.has(p_name);
}

void RenderSceneBuffersRD::set_custom_data(const StringName &p_name, Ref<RenderBufferCustomDataRD> p_data) {
	if (p_data.is_valid()) {
		data_buffers[p_name] = p_data;
	} else if (has_custom_data(p_name)) {
		data_buffers.erase(p_name);
	}
}

Ref<RenderBufferCustomDataRD> RenderSceneBuffersRD::get_custom_data(const StringName &p_name) const {
	ERR_FAIL_COND_V(!data_buffers.has(p_name), Ref<RenderBufferCustomDataRD>());

	Ref<RenderBufferCustomDataRD> ret = data_buffers[p_name];

	return ret;
}

// Depth texture

bool RenderSceneBuffersRD::has_depth_texture() {
	if (render_target.is_null()) {
		// not applicable when there is no render target (likely this is for a reflection probe)
		return false;
	}

	RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();
	RID depth = texture_storage->render_target_get_override_depth(render_target);
	if (depth.is_valid()) {
		return true;
	} else {
		return has_texture(RB_SCOPE_BUFFERS, RB_TEX_DEPTH);
	}
}

RID RenderSceneBuffersRD::get_depth_texture() {
	if (render_target.is_null()) {
		// not applicable when there is no render target (likely this is for a reflection probe)
		return RID();
	}

	RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();
	RID depth = texture_storage->render_target_get_override_depth(render_target);
	if (depth.is_valid()) {
		return depth;
	} else {
		return get_texture(RB_SCOPE_BUFFERS, RB_TEX_DEPTH);
	}
}

RID RenderSceneBuffersRD::get_depth_texture(const uint32_t p_layer) {
	RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();
	RID depth_slice = texture_storage->render_target_get_override_depth_slice(render_target, p_layer);
	if (depth_slice.is_valid()) {
		return depth_slice;
	} else {
		return get_texture_slice(RB_SCOPE_BUFFERS, RB_TEX_DEPTH, p_layer, 0);
	}
}

// Subsampled textures.

RID RenderSceneBuffersRD::get_color_subsampled() {
	const bool use_msaa = (msaa_3d != RSE::VIEWPORT_MSAA_DISABLED);

	RD::TextureFormat tf;
	tf.format = get_base_data_format();
	if (view_count > 1) {
		tf.texture_type = RD::TEXTURE_TYPE_2D_ARRAY;
	}
	tf.width = internal_size.x;
	tf.height = internal_size.y;
	tf.array_layers = view_count;
	tf.usage_bits = get_color_usage_bits(use_msaa, false, can_be_storage);
	tf.is_subsampled = true;

	return create_texture_from_format(RB_SCOPE_BUFFERS, RB_TEX_COLOR_SUBSAMPLED, tf);
}

RID RenderSceneBuffersRD::get_color_msaa_subsampled() {
	ERR_FAIL_COND_V(msaa_3d == RSE::VIEWPORT_MSAA_DISABLED, RID());

	RD::TextureFormat tf;
	tf.format = get_base_data_format();
	if (view_count > 1) {
		tf.texture_type = RD::TEXTURE_TYPE_2D_ARRAY;
	}
	tf.width = internal_size.x;
	tf.height = internal_size.y;
	tf.array_layers = view_count;
	tf.samples = msaa_to_samples(msaa_3d);
	tf.usage_bits = get_color_usage_bits(false, true, can_be_storage);
	tf.is_discardable = true;
	tf.is_subsampled = true;

	return create_texture_from_format(RB_SCOPE_BUFFERS, RB_TEX_COLOR_MSAA_SUBSAMPLED, tf);
}

RID RenderSceneBuffersRD::get_depth_subsampled() {
	const bool use_msaa = (msaa_3d != RSE::VIEWPORT_MSAA_DISABLED);

	RD::TextureFormat tf;
	tf.format = get_depth_format(use_msaa, false, can_be_storage);
	if (view_count > 1) {
		tf.texture_type = RD::TEXTURE_TYPE_2D_ARRAY;
	}
	tf.width = internal_size.x;
	tf.height = internal_size.y;
	tf.array_layers = view_count;
	tf.usage_bits = get_depth_usage_bits(use_msaa, false, can_be_storage);
	tf.is_subsampled = true;

	return create_texture_from_format(RB_SCOPE_BUFFERS, RB_TEX_DEPTH_SUBSAMPLED, tf);
}

RID RenderSceneBuffersRD::get_depth_msaa_subsampled() {
	ERR_FAIL_COND_V(msaa_3d == RSE::VIEWPORT_MSAA_DISABLED, RID());

	RD::TextureFormat tf;
	tf.format = get_depth_format(false, true, can_be_storage);
	if (view_count > 1) {
		tf.texture_type = RD::TEXTURE_TYPE_2D_ARRAY;
	}
	tf.width = internal_size.x;
	tf.height = internal_size.y;
	tf.array_layers = view_count;
	tf.samples = msaa_to_samples(msaa_3d);
	tf.usage_bits = get_depth_usage_bits(false, true, can_be_storage);
	tf.is_discardable = true;
	tf.is_subsampled = true;

	return create_texture_from_format(RB_SCOPE_BUFFERS, RB_TEX_DEPTH_MSAA_SUBSAMPLED, tf);
}

// Upscaled texture.

void RenderSceneBuffersRD::ensure_upscaled() {
	if (!has_upscaled_texture()) {
		uint32_t usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | (can_be_storage ? RD::TEXTURE_USAGE_STORAGE_BIT : 0) | RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT;
		usage_bits |= RD::TEXTURE_USAGE_INPUT_ATTACHMENT_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
		create_texture(RB_SCOPE_BUFFERS, RB_TEX_COLOR_UPSCALED, get_base_data_format(), usage_bits, RD::TEXTURE_SAMPLES_1, target_size);
	}
}

// Velocity texture.

void RenderSceneBuffersRD::ensure_velocity() {
	if (!has_texture(RB_SCOPE_BUFFERS, RB_TEX_VELOCITY)) {
		const bool msaa = msaa_3d != RSE::VIEWPORT_MSAA_DISABLED;
		create_texture(RB_SCOPE_BUFFERS, RB_TEX_VELOCITY, get_velocity_format(), get_velocity_usage_bits(msaa, false, can_be_storage));

		if (msaa) {
			create_texture(RB_SCOPE_BUFFERS, RB_TEX_VELOCITY_MSAA, get_velocity_format(), get_velocity_usage_bits(false, msaa, can_be_storage), texture_samples, Size2i(), 0, 1, true, true);
		}
	}
}

bool RenderSceneBuffersRD::has_velocity_buffer(bool p_has_msaa) {
	if (p_has_msaa) {
		return has_texture(RB_SCOPE_BUFFERS, RB_TEX_VELOCITY_MSAA);
	} else {
		RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();
		RID velocity = texture_storage->render_target_get_override_velocity(render_target);
		if (velocity.is_valid()) {
			return true;
		} else {
			return has_texture(RB_SCOPE_BUFFERS, RB_TEX_VELOCITY);
		}
	}
}

RID RenderSceneBuffersRD::get_velocity_buffer(bool p_get_msaa) {
	if (p_get_msaa) {
		if (!has_texture(RB_SCOPE_BUFFERS, RB_TEX_VELOCITY_MSAA)) {
			return RID();
		} else {
			return get_texture(RB_SCOPE_BUFFERS, RB_TEX_VELOCITY_MSAA);
		}
	} else {
		RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();
		RID velocity = texture_storage->render_target_get_override_velocity(render_target);
		if (velocity.is_valid()) {
			return velocity;
		} else if (!has_texture(RB_SCOPE_BUFFERS, RB_TEX_VELOCITY)) {
			return RID();
		} else {
			return get_texture(RB_SCOPE_BUFFERS, RB_TEX_VELOCITY);
		}
	}
}

RID RenderSceneBuffersRD::get_velocity_buffer(bool p_get_msaa, uint32_t p_layer) {
	if (p_get_msaa) {
		return get_texture_slice(RB_SCOPE_BUFFERS, RB_TEX_VELOCITY_MSAA, p_layer, 0);
	} else {
		RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();
		RID velocity_slice = texture_storage->render_target_get_override_velocity_slice(render_target, p_layer);
		if (velocity_slice.is_valid()) {
			return velocity_slice;
		} else {
			return get_texture_slice(RB_SCOPE_BUFFERS, RB_TEX_VELOCITY, p_layer, 0);
		}
	}
}

RID RenderSceneBuffersRD::get_velocity_depth_buffer() {
	RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();
	RID velocity_depth = texture_storage->render_target_get_override_velocity_depth(render_target);
	return velocity_depth;
}

void RenderSceneBuffersRD::ensure_nextgeo_targets() {
	const uint32_t usage_bits = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT | (can_be_storage ? RD::TEXTURE_USAGE_STORAGE_BIT : 0) | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT | RD::TEXTURE_USAGE_CAN_UPDATE_BIT;
	if (!has_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_VISIBILITY)) {
		create_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_VISIBILITY, RD::DATA_FORMAT_R32_UINT, usage_bits, RD::TEXTURE_SAMPLES_1, internal_size, 1, 1);
	}
	if (!has_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_INSTANCE_ID)) {
		create_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_INSTANCE_ID, RD::DATA_FORMAT_R32_UINT, usage_bits, RD::TEXTURE_SAMPLES_1, internal_size, 1, 1);
	}
}

bool RenderSceneBuffersRD::has_nextgeo_targets() const {
	return has_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_VISIBILITY) && has_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_INSTANCE_ID);
}

RID RenderSceneBuffersRD::get_nextgeo_visibility() const {
	return has_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_VISIBILITY) ? get_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_VISIBILITY) : RID();
}

RID RenderSceneBuffersRD::get_nextgeo_instance_id() const {
	return has_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_INSTANCE_ID) ? get_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_INSTANCE_ID) : RID();
}

// GodotNext: nextgeo_sw_raster (#162)
void RenderSceneBuffersRD::ensure_nextgeo_vis64(bool p_buffer) {
	if (p_buffer) {
		if (has_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_VIS64)) {
			free_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_VIS64);
		}
		if (!nextgeo_vis64_buffer.is_valid()) {
			const uint64_t texels = uint64_t(MAX(internal_size.x, 1)) * uint64_t(MAX(internal_size.y, 1));
			nextgeo_vis64_buffer = RD::get_singleton()->storage_buffer_create(uint32_t(texels * 8u));
		}
		return;
	}
	if (nextgeo_vis64_buffer.is_valid()) {
		RD::get_singleton()->free_rid(nextgeo_vis64_buffer);
		nextgeo_vis64_buffer = RID();
	}
	if (!has_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_VIS64)) {
		create_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_VIS64, RD::DATA_FORMAT_R64_UINT, RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_STORAGE_ATOMIC_BIT, RD::TEXTURE_SAMPLES_1, internal_size, 1, 1);
	}
}

RID RenderSceneBuffersRD::get_nextgeo_vis64() const {
	if (nextgeo_vis64_buffer.is_valid()) {
		return nextgeo_vis64_buffer;
	}
	return has_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_VIS64) ? get_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_VIS64) : RID();
}

// GodotNext: nextgeo_resolve (#321).
RID RenderSceneBuffersRD::ensure_nextgeo_material_bucket() {
	RenderingDevice *rd = RD::get_singleton();
	if (rd == nullptr || !can_be_storage) {
		return RID();
	}
	const uint32_t usage_bits = RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT;
	if (!rd->texture_is_format_supported_for_usage(RD::DATA_FORMAT_R32_UINT, usage_bits)) {
		return RID();
	}
	if (!has_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_MATERIAL_BUCKET)) {
		create_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_MATERIAL_BUCKET, RD::DATA_FORMAT_R32_UINT, usage_bits, RD::TEXTURE_SAMPLES_1, internal_size, 1, 1);
	}
	return get_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_MATERIAL_BUCKET);
}

RID RenderSceneBuffersRD::get_nextgeo_material_bucket() const {
	return has_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_MATERIAL_BUCKET) ? get_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_MATERIAL_BUCKET) : RID();
}

RID RenderSceneBuffersRD::ensure_nextgeo_material_depth(RD::DataFormat p_format, bool p_msaa) {
	RenderingDevice *rd = RD::get_singleton();
	if (rd == nullptr || p_format == RD::DATA_FORMAT_MAX) {
		return RID();
	}
	const uint32_t usage_bits = RD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
	if (!rd->texture_is_format_supported_for_usage(p_format, usage_bits)) {
		return RID();
	}
	const RD::TextureSamples samples = p_msaa ? texture_samples : RD::TEXTURE_SAMPLES_1;
	const StringName &tex_name = p_msaa ? RB_TEX_NEXTGEO_MATERIAL_DEPTH_MSAA : RB_TEX_NEXTGEO_MATERIAL_DEPTH;
	if (has_texture(RB_SCOPE_NEXTGEO, tex_name)) {
		const RD::TextureFormat existing = get_texture_format(RB_SCOPE_NEXTGEO, tex_name);
		if (existing.format != p_format || existing.samples != samples || existing.width != uint32_t(internal_size.x) || existing.height != uint32_t(internal_size.y)) {
			free_texture(RB_SCOPE_NEXTGEO, tex_name);
		}
	}
	if (!has_texture(RB_SCOPE_NEXTGEO, tex_name)) {
		create_texture(RB_SCOPE_NEXTGEO, tex_name, p_format, usage_bits, samples, internal_size, 1, 1);
	}
	return get_texture(RB_SCOPE_NEXTGEO, tex_name);
}

RID RenderSceneBuffersRD::get_nextgeo_material_depth(bool p_msaa) const {
	const StringName &tex_name = p_msaa ? RB_TEX_NEXTGEO_MATERIAL_DEPTH_MSAA : RB_TEX_NEXTGEO_MATERIAL_DEPTH;
	return has_texture(RB_SCOPE_NEXTGEO, tex_name) ? get_texture(RB_SCOPE_NEXTGEO, tex_name) : RID();
}

// GodotNext: nextgeo_gbuffer_resolve (#322, plan v3.9.27 §5 D7, §7.4).
bool RenderSceneBuffersRD::ensure_nextgeo_gbuffer() {
	RenderingDevice *rd = RD::get_singleton();
	if (rd == nullptr) {
		return false;
	}
	const uint32_t base_usage = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
	uint32_t usage_0 = base_usage;
	uint32_t usage_1 = base_usage;
	if (can_be_storage && rd->texture_is_format_supported_for_usage(RD::DATA_FORMAT_R16G16B16A16_SFLOAT, base_usage | RD::TEXTURE_USAGE_STORAGE_BIT)) {
		usage_0 |= RD::TEXTURE_USAGE_STORAGE_BIT;
	}
	if (can_be_storage && rd->texture_is_format_supported_for_usage(RD::DATA_FORMAT_R32G32B32A32_UINT, base_usage | RD::TEXTURE_USAGE_STORAGE_BIT)) {
		usage_1 |= RD::TEXTURE_USAGE_STORAGE_BIT;
	}
	if (!rd->texture_is_format_supported_for_usage(RD::DATA_FORMAT_R16G16B16A16_SFLOAT, usage_0) || !rd->texture_is_format_supported_for_usage(RD::DATA_FORMAT_R32G32B32A32_UINT, usage_1)) {
		return false;
	}
	if (!has_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_GBUFFER_0)) {
		create_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_GBUFFER_0, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, usage_0, RD::TEXTURE_SAMPLES_1, internal_size, 1, 1);
	}
	if (!has_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_GBUFFER_1)) {
		create_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_GBUFFER_1, RD::DATA_FORMAT_R32G32B32A32_UINT, usage_1, RD::TEXTURE_SAMPLES_1, internal_size, 1, 1);
	}
	return has_nextgeo_gbuffer();
}

void RenderSceneBuffersRD::free_nextgeo_gbuffer() {
	free_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_GBUFFER_0);
	free_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_GBUFFER_1);
}

bool RenderSceneBuffersRD::has_nextgeo_gbuffer() const {
	return has_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_GBUFFER_0) && has_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_GBUFFER_1);
}

RID RenderSceneBuffersRD::get_nextgeo_gbuffer_0() const {
	return has_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_GBUFFER_0) ? get_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_GBUFFER_0) : RID();
}

RID RenderSceneBuffersRD::get_nextgeo_gbuffer_1() const {
	return has_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_GBUFFER_1) ? get_texture(RB_SCOPE_NEXTGEO, RB_TEX_NEXTGEO_GBUFFER_1) : RID();
}

uint64_t RenderSceneBuffersRD::get_nextgeo_gbuffer_memory_bytes() const {
	if (!has_nextgeo_gbuffer()) {
		return 0;
	}
	return uint64_t(MAX(internal_size.x, 0)) * uint64_t(MAX(internal_size.y, 0)) * 24u;
}

// GodotNext: megalights_inputs (#136)
void RenderSceneBuffersRD::ensure_megalights_inputs() {
	const uint32_t usage_bits = get_color_usage_bits(false, false, can_be_storage);
	if (!has_texture(RB_SCOPE_MEGALIGHTS, RB_TEX_ML_ALBEDO)) {
		create_texture(RB_SCOPE_MEGALIGHTS, RB_TEX_ML_ALBEDO, RD::DATA_FORMAT_R8G8B8A8_UNORM, usage_bits);
	}
	if (!has_texture(RB_SCOPE_MEGALIGHTS, RB_TEX_ML_MATERIAL)) {
		create_texture(RB_SCOPE_MEGALIGHTS, RB_TEX_ML_MATERIAL, RD::DATA_FORMAT_R8G8B8A8_UNORM, usage_bits);
	}
}

void RenderSceneBuffersRD::free_megalights_inputs() {
	free_texture(RB_SCOPE_MEGALIGHTS, RB_TEX_ML_ALBEDO);
	free_texture(RB_SCOPE_MEGALIGHTS, RB_TEX_ML_MATERIAL);
}

bool RenderSceneBuffersRD::has_megalights_inputs() const {
	return has_texture(RB_SCOPE_MEGALIGHTS, RB_TEX_ML_ALBEDO) && has_texture(RB_SCOPE_MEGALIGHTS, RB_TEX_ML_MATERIAL);
}

RID RenderSceneBuffersRD::get_ml_albedo() const {
	return has_texture(RB_SCOPE_MEGALIGHTS, RB_TEX_ML_ALBEDO) ? get_texture(RB_SCOPE_MEGALIGHTS, RB_TEX_ML_ALBEDO) : RID();
}

RID RenderSceneBuffersRD::get_ml_material() const {
	return has_texture(RB_SCOPE_MEGALIGHTS, RB_TEX_ML_MATERIAL) ? get_texture(RB_SCOPE_MEGALIGHTS, RB_TEX_ML_MATERIAL) : RID();
}

RID RenderSceneBuffersRD::get_ml_albedo(uint32_t p_layer) {
	return has_texture(RB_SCOPE_MEGALIGHTS, RB_TEX_ML_ALBEDO) ? get_texture_slice(RB_SCOPE_MEGALIGHTS, RB_TEX_ML_ALBEDO, p_layer, 0) : RID();
}

RID RenderSceneBuffersRD::get_ml_material(uint32_t p_layer) {
	return has_texture(RB_SCOPE_MEGALIGHTS, RB_TEX_ML_MATERIAL) ? get_texture_slice(RB_SCOPE_MEGALIGHTS, RB_TEX_ML_MATERIAL, p_layer, 0) : RID();
}

// GodotNext: rr_guides (#205)
void RenderSceneBuffersRD::ensure_rr_guides() {
	if (!has_texture(RB_SCOPE_RR_GUIDES, RB_TEX_RR_DIFFUSE_ALBEDO)) {
		const uint32_t albedo_usage_bits = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT;
		create_texture(RB_SCOPE_RR_GUIDES, RB_TEX_RR_DIFFUSE_ALBEDO, RD::DATA_FORMAT_R8G8B8A8_UNORM, albedo_usage_bits);
		create_texture(RB_SCOPE_RR_GUIDES, RB_TEX_RR_SPECULAR_ALBEDO, RD::DATA_FORMAT_R8G8B8A8_UNORM, albedo_usage_bits);
		create_texture(RB_SCOPE_RR_GUIDES, RB_TEX_RR_NORMAL_ROUGHNESS, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT);
	}
}

void RenderSceneBuffersRD::free_rr_guides() {
	free_texture(RB_SCOPE_RR_GUIDES, RB_TEX_RR_DIFFUSE_ALBEDO);
	free_texture(RB_SCOPE_RR_GUIDES, RB_TEX_RR_SPECULAR_ALBEDO);
	free_texture(RB_SCOPE_RR_GUIDES, RB_TEX_RR_NORMAL_ROUGHNESS);
}

bool RenderSceneBuffersRD::has_rr_guides() const {
	return has_texture(RB_SCOPE_RR_GUIDES, RB_TEX_RR_DIFFUSE_ALBEDO);
}

uint32_t RenderSceneBuffersRD::get_color_usage_bits(bool p_resolve, bool p_msaa, bool p_storage) {
	DEV_ASSERT((!p_resolve && !p_msaa) || (p_resolve != p_msaa));

	uint32_t usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_INPUT_ATTACHMENT_BIT;
	if (p_msaa) {
		usage_bits |= RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
	} else if (p_resolve) {
		usage_bits |= RD::TEXTURE_USAGE_CAN_COPY_TO_BIT | (p_storage ? RD::TEXTURE_USAGE_STORAGE_BIT : 0);
	} else {
		usage_bits |= (p_storage ? RD::TEXTURE_USAGE_STORAGE_BIT : 0);
	}

	return usage_bits;
}

RD::DataFormat RenderSceneBuffersRD::get_depth_format(bool p_resolve, bool p_msaa, bool p_storage) {
	if (p_resolve && (p_storage || !RenderingDevice::get_singleton()->has_feature(RD::SUPPORTS_FRAMEBUFFER_DEPTH_RESOLVE))) {
		// Use R32 for resolve on Forward+ (p_storage == true), or if we don't support depth resolve.
		return RD::DATA_FORMAT_R32_SFLOAT;
	} else {
		const RenderingDeviceCommons::DataFormat preferred_formats[2] = {
			p_storage ? RD::DATA_FORMAT_D32_SFLOAT_S8_UINT : RD::DATA_FORMAT_D24_UNORM_S8_UINT,
			p_storage ? RD::DATA_FORMAT_D24_UNORM_S8_UINT : RD::DATA_FORMAT_D32_SFLOAT_S8_UINT
		};

		return RD::get_singleton()->texture_is_format_supported_for_usage(preferred_formats[0], get_depth_usage_bits(p_resolve, p_msaa, p_storage)) ? preferred_formats[0] : preferred_formats[1];
	}
}

uint32_t RenderSceneBuffersRD::get_depth_usage_bits(bool p_resolve, bool p_msaa, bool p_storage) {
	DEV_ASSERT((!p_resolve && !p_msaa) || (p_resolve != p_msaa));

	uint32_t usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT;
	if (p_msaa) {
		usage_bits |= RD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
	} else if (p_resolve) {
		usage_bits |= RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
		if (p_storage) {
			usage_bits |= RD::TEXTURE_USAGE_STORAGE_BIT;
		} else if (RenderingDevice::get_singleton()->has_feature(RD::SUPPORTS_FRAMEBUFFER_DEPTH_RESOLVE)) {
			// We're able to resolve depth in (sub)passes and we make use of this in our mobile renderer.
			usage_bits |= RD::TEXTURE_USAGE_DEPTH_RESOLVE_ATTACHMENT_BIT;
		}
	} else {
		usage_bits |= RD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
	}

	return usage_bits;
}

RD::DataFormat RenderSceneBuffersRD::get_velocity_format() {
	return RD::DATA_FORMAT_R16G16_SFLOAT;
}

uint32_t RenderSceneBuffersRD::get_velocity_usage_bits(bool p_resolve, bool p_msaa, bool p_storage) {
	return get_color_usage_bits(p_resolve, p_msaa, p_storage);
}

RD::DataFormat RenderSceneBuffersRD::get_vrs_format() {
	return RD::get_singleton()->vrs_get_format();
}

uint32_t RenderSceneBuffersRD::get_vrs_usage_bits() {
	return RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_VRS_ATTACHMENT_BIT;
}

float RenderSceneBuffersRD::get_luminance_multiplier() const {
	// On mobile renderer when not using HDR2D we need to scale HDR values by two
	// to fit 0-2 range color values into a UNORM buffer.
	return (force_hdr || can_be_storage) ? 1.0 : 2.0;
}

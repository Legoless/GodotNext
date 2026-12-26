/**************************************************************************/
/*  renderer_scene_render.h                                               */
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
#include "core/templates/paged_array.h"
#include "servers/rendering/renderer_geometry_instance.h"
#include "servers/rendering/rendering_server_types.h"
#include "servers/rendering/storage/compositor_storage.h"
#include "servers/rendering/storage/environment_storage.h"
#include "servers/rendering/storage/render_scene_buffers.h"

struct NextGIFarSource;

class RendererSceneRender {
private:
	RendererEnvironmentStorage environment_storage;
	RendererCompositorStorage compositor_storage;

	// GodotNext: ps_tier_rule (#187)
protected:
	// True while the NextGI tier is HWRT or SWRT, i.e. the project enables NextGI on Forward+.
	// An Environment with nextgi_enabled then runs NextGI instead of SDFGI (plan §21.2 L1).
	// The RD renderer overrides it; other renderers never run NextGI.
	virtual bool _nextgi_active() const { return false; }

public:
	enum {
		MAX_DIRECTIONAL_LIGHTS = 8,
		MAX_DIRECTIONAL_LIGHT_CASCADES = 4,
		MAX_RENDER_VIEWS = 2
	};

	/* Geometry Instance */

	virtual RenderGeometryInstance *geometry_instance_create(RID p_base) = 0;
	virtual void geometry_instance_free(RenderGeometryInstance *p_geometry_instance) = 0;
	virtual uint32_t geometry_instance_get_pair_mask() = 0;

	/* Lights matched up to Geometry Instances */
	virtual uint32_t get_max_lights_total() = 0;
	virtual uint32_t get_max_lights_per_mesh() = 0;

	/* PIPELINES */

	virtual void mesh_generate_pipelines(RID p_mesh, bool p_background_compilation) = 0;
	virtual uint32_t get_pipeline_compilations(RSE::PipelineSource p_source) = 0;

	/* SDFGI UPDATE */

	virtual void sdfgi_update(const Ref<RenderSceneBuffers> &p_render_buffers, RID p_environment, const Vector3 &p_world_position) = 0;
	virtual int sdfgi_get_pending_region_count(const Ref<RenderSceneBuffers> &p_render_buffers) const = 0;
	virtual AABB sdfgi_get_pending_region_bounds(const Ref<RenderSceneBuffers> &p_render_buffers, int p_region) const = 0;
	virtual uint32_t sdfgi_get_pending_region_cascade(const Ref<RenderSceneBuffers> &p_render_buffers, int p_region) const = 0;

	/* SKY API */

	virtual RID sky_allocate() = 0;
	virtual void sky_initialize(RID p_rid) = 0;

	virtual void sky_set_radiance_size(RID p_sky, int p_radiance_size) = 0;
	virtual void sky_set_mode(RID p_sky, RSE::SkyMode p_samples) = 0;
	virtual void sky_set_material(RID p_sky, RID p_material) = 0;
	virtual Ref<Image> sky_bake_panorama(RID p_sky, float p_energy, bool p_bake_irradiance, const Size2i &p_size) = 0;

	/* COMPOSITOR EFFECT API */

	RID compositor_effect_allocate();
	void compositor_effect_initialize(RID p_rid);
	void compositor_effect_free(RID p_rid);

	bool is_compositor_effect(RID p_compositor) const;
	void compositor_effect_set_enabled(RID p_compositor, bool p_enabled);
	void compositor_effect_set_callback(RID p_compositor, RSE::CompositorEffectCallbackType p_callback_type, const Callable &p_callback);
	void compositor_effect_set_flag(RID p_compositor, RSE::CompositorEffectFlags p_flag, bool p_set);

	/* COMPOSITOR API */

	RID compositor_allocate();
	void compositor_initialize(RID p_rid);
	void compositor_free(RID p_rid);

	bool is_compositor(RID p_compositor) const;

	void compositor_set_compositor_effects(RID p_compositor, const TypedArray<RID> &p_effects);

	/* ENVIRONMENT API */

	RID environment_allocate();
	void environment_initialize(RID p_rid);
	void environment_free(RID p_rid);

	bool is_environment(RID p_env) const;

	// Background
	void environment_set_background(RID p_env, RSE::EnvironmentBG p_bg);
	void environment_set_sky(RID p_env, RID p_sky);
	void environment_set_sky_custom_fov(RID p_env, float p_scale);
	void environment_set_sky_orientation(RID p_env, const Basis &p_orientation);
	void environment_set_bg_color(RID p_env, const Color &p_color);
	void environment_set_bg_energy(RID p_env, float p_multiplier, float p_exposure_value);
	void environment_set_canvas_max_layer(RID p_env, int p_max_layer);
	void environment_set_ambient_light(RID p_env, const Color &p_color, RSE::EnvironmentAmbientSource p_ambient = RSE::ENV_AMBIENT_SOURCE_BG, float p_energy = 1.0, float p_sky_contribution = 0.0, RSE::EnvironmentReflectionSource p_reflection_source = RSE::ENV_REFLECTION_SOURCE_BG);
	void environment_set_camera_feed_id(RID p_env, int p_camera_feed_id);

	RSE::EnvironmentBG environment_get_background(RID p_env) const;
	RID environment_get_sky(RID p_env) const;
	float environment_get_sky_custom_fov(RID p_env) const;
	Basis environment_get_sky_orientation(RID p_env) const;
	Color environment_get_bg_color(RID p_env) const;
	float environment_get_bg_energy_multiplier(RID p_env) const;
	float environment_get_bg_intensity(RID p_env) const;
	int environment_get_canvas_max_layer(RID p_env) const;
	RSE::EnvironmentAmbientSource environment_get_ambient_source(RID p_env) const;
	Color environment_get_ambient_light(RID p_env) const;
	float environment_get_ambient_light_energy(RID p_env) const;
	float environment_get_ambient_sky_contribution(RID p_env) const;
	RSE::EnvironmentReflectionSource environment_get_reflection_source(RID p_env) const;
	int environment_get_camera_feed_id(RID p_env) const;

	// Tonemap
	void environment_set_tonemap(RID p_env, RSE::EnvironmentToneMapper p_tone_mapper, float p_exposure, float p_white);
	RSE::EnvironmentToneMapper environment_get_tone_mapper(RID p_env) const;
	float environment_get_exposure(RID p_env) const;
	float environment_get_white(RID p_env, bool p_limit_agx_white, float p_output_max_value) const;
	void environment_set_tonemap_agx_contrast(RID p_env, float p_agx_contrast);
	float environment_get_tonemap_agx_contrast(RID p_env) const;
	RendererEnvironmentStorage::TonemapParameters environment_get_tonemap_parameters(RID p_env, bool p_limit_agx_white, float p_output_max_value) const;

	// Fog
	void environment_set_fog(RID p_env, bool p_enable, const Color &p_light_color, float p_light_energy, float p_sun_scatter, float p_density, float p_height, float p_height_density, float p_aerial_perspective, float p_sky_affect, RSE::EnvironmentFogMode p_mode);
	bool environment_get_fog_enabled(RID p_env) const;
	RSE::EnvironmentFogMode environment_get_fog_mode(RID p_env) const;
	Color environment_get_fog_light_color(RID p_env) const;
	float environment_get_fog_light_energy(RID p_env) const;
	float environment_get_fog_sun_scatter(RID p_env) const;
	float environment_get_fog_density(RID p_env) const;
	float environment_get_fog_sky_affect(RID p_env) const;
	float environment_get_fog_height(RID p_env) const;
	float environment_get_fog_height_density(RID p_env) const;
	float environment_get_fog_aerial_perspective(RID p_env) const;

	// Depth Fog
	void environment_set_fog_depth(RID p_env, float p_curve, float p_begin, float p_end);
	float environment_get_fog_depth_curve(RID p_env) const;
	float environment_get_fog_depth_begin(RID p_env) const;
	float environment_get_fog_depth_end(RID p_env) const;

	// Volumetric Fog
	void environment_set_volumetric_fog(RID p_env, bool p_enable, float p_density, const Color &p_albedo, const Color &p_emission, float p_emission_energy, float p_anisotropy, float p_length, float p_detail_spread, float p_gi_inject, bool p_temporal_reprojection, float p_temporal_reprojection_amount, float p_ambient_inject, float p_sky_affect);
	bool environment_get_volumetric_fog_enabled(RID p_env) const;
	float environment_get_volumetric_fog_density(RID p_env) const;
	Color environment_get_volumetric_fog_scattering(RID p_env) const;
	Color environment_get_volumetric_fog_emission(RID p_env) const;
	float environment_get_volumetric_fog_emission_energy(RID p_env) const;
	float environment_get_volumetric_fog_anisotropy(RID p_env) const;
	float environment_get_volumetric_fog_length(RID p_env) const;
	float environment_get_volumetric_fog_detail_spread(RID p_env) const;
	float environment_get_volumetric_fog_gi_inject(RID p_env) const;
	float environment_get_volumetric_fog_sky_affect(RID p_env) const;
	bool environment_get_volumetric_fog_temporal_reprojection(RID p_env) const;
	float environment_get_volumetric_fog_temporal_reprojection_amount(RID p_env) const;
	float environment_get_volumetric_fog_ambient_inject(RID p_env) const;

	virtual void environment_set_volumetric_fog_volume_size(int p_size, int p_depth) = 0;
	virtual void environment_set_volumetric_fog_filter_active(bool p_enable) = 0;

	// GLOW
	void environment_set_glow(RID p_env, bool p_enable, Vector<float> p_levels, float p_intensity, float p_strength, float p_mix, float p_bloom_threshold, RSE::EnvironmentGlowBlendMode p_blend_mode, float p_hdr_bleed_threshold, float p_hdr_bleed_scale, float p_hdr_luminance_cap, float p_glow_map_strength, RID p_glow_map);
	bool environment_get_glow_enabled(RID p_env) const;
	Vector<float> environment_get_glow_levels(RID p_env) const;
	float environment_get_glow_intensity(RID p_env) const;
	float environment_get_glow_strength(RID p_env) const;
	float environment_get_glow_bloom(RID p_env) const;
	float environment_get_glow_mix(RID p_env) const;
	RSE::EnvironmentGlowBlendMode environment_get_glow_blend_mode(RID p_env) const;
	float environment_get_glow_hdr_bleed_threshold(RID p_env) const;
	float environment_get_glow_hdr_luminance_cap(RID p_env) const;
	float environment_get_glow_hdr_bleed_scale(RID p_env) const;
	float environment_get_glow_map_strength(RID p_env) const;
	RID environment_get_glow_map(RID p_env) const;

	virtual void environment_glow_set_use_bicubic_upscale(bool p_enable) = 0;

	// SSR
	void environment_set_ssr(RID p_env, bool p_enable, int p_max_steps, float p_fade_int, float p_fade_out, float p_depth_tolerance);
	bool environment_get_ssr_enabled(RID p_env) const;
	int environment_get_ssr_max_steps(RID p_env) const;
	float environment_get_ssr_fade_in(RID p_env) const;
	float environment_get_ssr_fade_out(RID p_env) const;
	float environment_get_ssr_depth_tolerance(RID p_env) const;

	virtual void environment_set_ssr_half_size(bool p_half_size) = 0;
	virtual void environment_set_ssr_roughness_quality(RSE::EnvironmentSSRRoughnessQuality p_quality) = 0;

	// SSAO
	void environment_set_ssao(RID p_env, bool p_enable, float p_radius, float p_intensity, float p_power, float p_detail, float p_horizon, float p_sharpness, float p_light_affect, float p_ao_channel_affect);
	bool environment_get_ssao_enabled(RID p_env) const;
	float environment_get_ssao_radius(RID p_env) const;
	float environment_get_ssao_intensity(RID p_env) const;
	float environment_get_ssao_power(RID p_env) const;
	float environment_get_ssao_detail(RID p_env) const;
	float environment_get_ssao_horizon(RID p_env) const;
	float environment_get_ssao_sharpness(RID p_env) const;
	float environment_get_ssao_direct_light_affect(RID p_env) const;
	float environment_get_ssao_ao_channel_affect(RID p_env) const;

	virtual void environment_set_ssao_quality(RSE::EnvironmentSSAOQuality p_quality, bool p_half_size, float p_adaptive_target, int p_blur_passes, float p_fadeout_from, float p_fadeout_to) = 0;

	// SSIL
	void environment_set_ssil(RID p_env, bool p_enable, float p_radius, float p_intensity, float p_sharpness, float p_normal_rejection);
	bool environment_get_ssil_enabled(RID p_env) const;
	float environment_get_ssil_radius(RID p_env) const;
	float environment_get_ssil_intensity(RID p_env) const;
	float environment_get_ssil_sharpness(RID p_env) const;
	float environment_get_ssil_normal_rejection(RID p_env) const;

	virtual void environment_set_ssil_quality(RSE::EnvironmentSSILQuality p_quality, bool p_half_size, float p_adaptive_target, int p_blur_passes, float p_fadeout_from, float p_fadeout_to) = 0;

	// SDFGI
	void environment_set_sdfgi(RID p_env, bool p_enable, int p_cascades, float p_min_cell_size, RSE::EnvironmentSDFGIYScale p_y_scale, bool p_use_occlusion, float p_bounce_feedback, bool p_read_sky, float p_energy, float p_normal_bias, float p_probe_bias);
	bool environment_get_sdfgi_enabled(RID p_env) const;
	int environment_get_sdfgi_cascades(RID p_env) const;
	float environment_get_sdfgi_min_cell_size(RID p_env) const;
	bool environment_get_sdfgi_use_occlusion(RID p_env) const;
	float environment_get_sdfgi_bounce_feedback(RID p_env) const;
	bool environment_get_sdfgi_read_sky_light(RID p_env) const;
	float environment_get_sdfgi_energy(RID p_env) const;
	float environment_get_sdfgi_normal_bias(RID p_env) const;
	float environment_get_sdfgi_probe_bias(RID p_env) const;
	RSE::EnvironmentSDFGIYScale environment_get_sdfgi_y_scale(RID p_env) const;

	virtual void environment_set_sdfgi_ray_count(RSE::EnvironmentSDFGIRayCount p_ray_count) = 0;
	virtual void environment_set_sdfgi_frames_to_converge(RSE::EnvironmentSDFGIFramesToConverge p_frames) = 0;
	virtual void environment_set_sdfgi_frames_to_update_light(RSE::EnvironmentSDFGIFramesToUpdateLight p_update) = 0;

	// GodotNext: nextgi_tier
	void environment_set_nextgi_enabled(RID p_env, bool p_enabled);
	bool environment_get_nextgi_enabled(RID p_env) const;
	// GodotNext: nextgi_user_surface
	void environment_set_nextgi(RID p_env, bool p_enabled, float p_energy, bool p_read_sky_light, float p_max_roughness, bool p_fog_hits, float p_view_distance = 200.0f, bool p_front_layer_reflections = false);
	float environment_get_nextgi_energy(RID p_env) const;
	bool environment_get_nextgi_read_sky_light(RID p_env) const;
	// GodotNext: nextgi_reflection_behaviours (#132).
	float environment_get_nextgi_max_roughness_to_trace(RID p_env) const;
	bool environment_get_nextgi_fog_on_reflection_hits(RID p_env) const;
	bool environment_get_nextgi_translucency_front_layer_reflections(RID p_env) const;
	float environment_get_nextgi_scene_view_distance(RID p_env) const;
	// GodotNext: nextgi_hit_lighting (#129).
	void environment_set_nextgi_ray_lighting_mode(RID p_env, int p_mode);
	int environment_get_nextgi_ray_lighting_mode(RID p_env) const;
	void environment_set_nextgi_bounce_strength(RID p_env, float p_strength);
	float environment_get_nextgi_bounce_strength(RID p_env) const;
	// GLES3 and the dummy renderer keep these defaults: no NextGI tier and no software trace.
	virtual void nextgi_set_hardware_ray_tracing(int p_mode) {}
	virtual Dictionary nextgi_get_tier_info() const;

	// Adjustment
	void environment_set_adjustment(RID p_env, bool p_enable, float p_brightness, float p_contrast, float p_saturation, bool p_use_1d_color_correction, RID p_color_correction);
	bool environment_get_adjustments_enabled(RID p_env) const;
	float environment_get_adjustments_brightness(RID p_env) const;
	float environment_get_adjustments_contrast(RID p_env) const;
	float environment_get_adjustments_saturation(RID p_env) const;
	bool environment_get_use_1d_color_correction(RID p_env) const;
	RID environment_get_color_correction(RID p_env) const;

	// Extended UE 5.9 Post-Processing Parity
	void environment_set_motion_blur(RID p_env, bool p_enable, float p_amount, float p_max_percent, float p_target_fps, int p_sample_count);
	void environment_set_local_exposure(RID p_env, bool p_enable, float p_highlight_contrast, float p_shadow_contrast, float p_detail_strength, float p_blurred_luminance_blend, float p_middle_grey);
	void environment_set_lens_flare(RID p_env, bool p_enable, float p_intensity, float p_threshold, float p_bokeh_size, float p_dispersal, float p_halo_width, int p_ghost_count, const Color &p_tint);
	void environment_set_lens_optics(RID p_env, float p_vignette_intensity, float p_chromatic_aberration_intensity, float p_chromatic_aberration_start_offset, float p_film_grain_intensity, float p_film_grain_texel_size, float p_tonemap_sharpen);
	void environment_set_tonemap_filmic_params(RID p_env, float p_slope, float p_toe, float p_shoulder, float p_black_clip, float p_white_clip, float p_blue_correct, float p_expand_gamut);
	void environment_set_white_balance(RID p_env, bool p_enable, float p_temperature, float p_tint);
	void environment_set_color_grading(RID p_env, bool p_enable, float p_shadows_max, float p_highlights_min);
	void environment_set_color_grading_range(RID p_env, int p_range, const Color &p_saturation, const Color &p_contrast, const Color &p_gamma, const Color &p_gain, const Color &p_offset);
	const RendererEnvironmentStorage::PostProcessData &environment_get_post_process(RID p_env) const;

	virtual Ref<Image> environment_bake_panorama(RID p_env, bool p_bake_irradiance, const Size2i &p_size) = 0;

	virtual void positional_soft_shadow_filter_set_quality(RSE::ShadowQuality p_quality) = 0;
	virtual void directional_soft_shadow_filter_set_quality(RSE::ShadowQuality p_quality) = 0;

	virtual RID fog_volume_instance_create(RID p_fog_volume) = 0;
	virtual void fog_volume_instance_set_transform(RID p_fog_volume_instance, const Transform3D &p_transform) = 0;
	virtual void fog_volume_instance_set_active(RID p_fog_volume_instance, bool p_active) = 0;
	virtual RID fog_volume_instance_get_volume(RID p_fog_volume_instance) const = 0;
	virtual Vector3 fog_volume_instance_get_position(RID p_fog_volume_instance) const = 0;

	virtual RID voxel_gi_instance_create(RID p_voxel_gi) = 0;
	virtual void voxel_gi_instance_set_transform_to_data(RID p_probe, const Transform3D &p_xform) = 0;
	virtual bool voxel_gi_needs_update(RID p_probe) const = 0;
	virtual void voxel_gi_update(RID p_probe, bool p_update_light_instances, const Vector<RID> &p_light_instances, const PagedArray<RenderGeometryInstance *> &p_dynamic_objects) = 0;

	virtual void voxel_gi_set_quality(RSE::VoxelGIQuality) = 0;

	struct RenderShadowData {
		RID light;
		int pass = 0;
		PagedArray<RenderGeometryInstance *> instances;
	};

	// GodotNext: vsm_non_nanite (#218), vsm_caching (#212). Per-light shadow casters for VSM
	// rasterization, independent of shadow-atlas tile limits or dirty flags.
	struct RenderVSMCaster {
		RenderGeometryInstance *geometry_instance = nullptr;
		RID instance;
		uint64_t object_id = 0;
		float extra_margin = 0.0f;
		// GodotNext: vsm_caching (#212). Per-instance cache behavior and CPU-classified dynamic state.
		RSE::ShadowCacheInvalidation shadow_cache_invalidation = RSE::SHADOW_CACHE_INVALIDATION_AUTO;
		uint64_t vsm_last_moved_frame = UINT64_MAX;
		uint32_t vsm_shader_dynamic_flags = 0;
		uint32_t vsm_dynamic_reasons = 0;
	};

	struct RenderVSMShadowData {
		RID light;
		LocalVector<RenderVSMCaster> casters;
	};

	// GodotNext: vsm_caching (#212). One swept-bounds invalidation event pushed by RendererSceneCull
	// and consumed by vsm_invalidate.glsl before page marking/allocation.
	struct RenderVSMInvalidation {
		AABB world_aabb;
		uint32_t layer_mask = 0xFFFFFFFFu;
		uint32_t dirty_flags = 0u;
		// Directional pages whose texels are this size (meters) or larger are not affected: detail that streamed in
		// is finer than they show (RendererVirtualShadowMapStorage::InvalidationBox).
		static constexpr float NO_TEXEL_LIMIT = 3.4e38f;
		float texel_limit = NO_TEXEL_LIMIT;
	};

	struct RenderSDFGIData {
		int region = 0;
		PagedArray<RenderGeometryInstance *> instances;
	};

	// GodotNext: nextgi_rt_feed
	// One v0 RT-scene feed entry (#28); the P1b registry (#39) replaces this feed.
	struct NextGIRTInstance {
		RenderGeometryInstance *geometry_instance = nullptr;
		bool lightmapped = false;
		float angular_radius = 0.0f;
		// A MultiMesh element. mesh_override is the shared mesh; rt_transform is instance × element.
		RID mesh_override;
		Transform3D rt_transform;
		bool has_rt_transform = false;
		uint32_t element_index = UINT32_MAX;
		// GodotNext: tlas_from_buffer — a dynamic MultiMesh or particle system fed as one GPU source.
		RID gpu_source; // MultiMesh or GPUParticles3D RID.
		uint32_t gpu_stride = 0; // Floats per element in the instance buffer.
		uint32_t gpu_count = 0;
		bool gpu_particles = false;
		bool gpu_indirect = false; // The element count is in the MultiMesh command buffer.
		// GodotNext: nextgi_shadow_policy (#145). The render layers the instance shadows with: its layer mask, or 0
		// when its cast shadow setting is off (the raster shadow pass's caster rule).
		uint32_t shadow_layers = 0;
	};

	struct RenderSDFGIUpdateData {
		bool update_static = false;
		uint32_t static_cascade_count;
		uint32_t *static_cascade_indices = nullptr;
		PagedArray<RID> *static_positional_lights;

		const Vector<RID> *directional_lights;
		const RID *positional_light_instances;
		uint32_t positional_light_count;

		// GodotNext: nextgi_src_relight
		// NextGI's non-directional LIGHT_BAKE_DYNAMIC and LIGHT_BAKE_STATIC lights. positional_light_instances is
		// upstream's list, which SDFGI lights from: it can leave out a light that entered its scenario after its
		// first update (#265).
		const RID *nextgi_dynamic_light_instances = nullptr;
		uint32_t nextgi_dynamic_light_count = 0;
		const RID *nextgi_static_light_instances = nullptr;
		uint32_t nextgi_static_light_count = 0;
		// GodotNext: path_tracer_lights_camera (#169). Visible non-directional LIGHT_BAKE_DISABLED lights.
		const RID *nextgi_disabled_light_instances = nullptr;
		uint32_t nextgi_disabled_light_count = 0;

		// GodotNext: nextgi_rt_feed
		const LocalVector<NextGIRTInstance> *nextgi_rt_instances = nullptr;
		const NextGIFarSource *nextgi_far_sources = nullptr;
		uint32_t nextgi_far_source_count = 0;
		// GodotNext: nextgi_rt_multimesh. Q18 inputs from the scenario selection. The TLAS phase fills the numerator.
		uint32_t nextgi_rt_denominator = 0;
		uint32_t nextgi_rt_not_in_scene = 0;
		uint32_t nextgi_rt_instance_cap = 0;
		uint32_t nextgi_rt_dynamic_excluded = 0;
		uint32_t nextgi_rt_selected = 0;
		const AABB *nextgi_dirty_volumes = nullptr;
		uint32_t nextgi_dirty_volume_count = 0;
		const AABB *nextgi_light_volumes = nullptr;
		uint32_t nextgi_light_volume_count = 0;
		bool nextgi_directional_light_dirty = false;
		// GodotNext: vsm_non_nanite (#218).
		const RenderVSMShadowData *vsm_shadows = nullptr;
		uint32_t vsm_shadow_count = 0;
		// GodotNext: vsm_local_lights (#216). Local VSM lights updated separately from MAX_UPDATE_SHADOWS.
		uint32_t vsm_local_light_count = 0;
		// GodotNext: vsm_caching (#212).
		const RenderVSMInvalidation *vsm_invalidations = nullptr;
		uint32_t vsm_invalidation_count = 0;
		uint64_t vsm_invalidation_epoch = 0;
		uint64_t vsm_static_mode_invalidations = 0;
		// GodotNext: df_shadows (#214). Shadow-casting mesh/MultiMesh instances for PS global/mesh SDF shadows.
		const LocalVector<NextGIRTInstance> *df_sdf_instances = nullptr;
		// GodotNext: nextgeo_foliage_wind (#152). Per-scenario World3D wind parameters.
		Vector3 wind_direction = Vector3(1.0f, 0.0f, 0.0f);
		float wind_strength = 0.0f;
		float wind_gust_frequency = 1.0f;
		// GodotNext: nextgeo_dynamic_wind (#296). Active local sphere wind forces for this scenario.
		const void *wind_forces = nullptr; // Points to RendererVirtualMeshStorage::WindForceGPU array.
		uint32_t wind_force_count = 0u;
	};

	struct CameraData {
		// flags
		uint32_t view_count;
		bool is_orthogonal;
		uint32_t visible_layers;
		bool vaspect;

		// Main/center projection
		Transform3D main_transform;
		Projection main_projection;

		Transform3D view_offset[RendererSceneRender::MAX_RENDER_VIEWS];
		Projection view_projection[RendererSceneRender::MAX_RENDER_VIEWS];
		Vector2 taa_jitter;
		float taa_frame_count = 0.0f;

		void set_camera(const Transform3D p_transform, const Projection p_projection, bool p_is_orthogonal, bool p_vaspect, const Vector2 &p_taa_jitter = Vector2(), float p_taa_frame_count = 0.0f, uint32_t p_visible_layers = 0xFFFFFFFF);
		void set_multiview_camera(const Transform3D &p_transform, const LocalVector<Transform3D> &p_offsets, const LocalVector<Projection> &p_projection, bool p_is_orthogonal, bool p_vaspect, uint32_t p_visible_layers = 0xFFFFFFFF);
	};

	virtual void render_scene(const Ref<RenderSceneBuffers> &p_render_buffers, const CameraData *p_camera_data, const CameraData *p_prev_camera_data, const PagedArray<RenderGeometryInstance *> &p_instances, const PagedArray<RID> &p_lights, const PagedArray<RID> &p_reflection_probes, const PagedArray<RID> &p_voxel_gi_instances, const PagedArray<RID> &p_decals, const PagedArray<RID> &p_lightmaps, const PagedArray<RID> &p_fog_volumes, RID p_environment, RID p_camera_attributes, RID p_compositor, RID p_shadow_atlas, RID p_occluder_debug_tex, RID p_reflection_atlas, RID p_reflection_probe, int p_reflection_probe_pass, float p_screen_mesh_lod_threshold, const RenderShadowData *p_render_shadows, int p_render_shadow_count, const RenderSDFGIData *p_render_sdfgi_regions, int p_render_sdfgi_region_count, float p_window_output_max_value, const RenderSDFGIUpdateData *p_sdfgi_update_data = nullptr, RenderingServerTypes::RenderInfo *r_render_info = nullptr) = 0;

	virtual void render_material(const Transform3D &p_cam_transform, const Projection &p_cam_projection, bool p_cam_orthogonal, const PagedArray<RenderGeometryInstance *> &p_instances, RID p_framebuffer, const Rect2i &p_region) = 0;
	virtual void render_particle_collider_heightfield(RID p_collider, const Transform3D &p_transform, const PagedArray<RenderGeometryInstance *> &p_instances) = 0;

	virtual void set_scene_pass(uint64_t p_pass) = 0;
	virtual void set_time(double p_time, double p_step) = 0;
	virtual void set_debug_draw_mode(RSE::ViewportDebugDraw p_debug_draw) = 0;

	virtual Ref<RenderSceneBuffers> render_buffers_create() = 0;
	virtual void gi_set_use_half_resolution(bool p_enable) = 0;

	virtual void screen_space_roughness_limiter_set_active(bool p_enable, float p_amount, float p_limit) = 0;
	virtual bool screen_space_roughness_limiter_is_active() const = 0;

	virtual void sub_surface_scattering_set_quality(RSE::SubSurfaceScatteringQuality p_quality) = 0;
	virtual void sub_surface_scattering_set_scale(float p_scale, float p_depth_scale) = 0;

	virtual TypedArray<Image> bake_render_uv2(RID p_base, const TypedArray<RID> &p_material_overrides, const Size2i &p_image_size) = 0;

	virtual PackedByteArray bake_render_area_light_atlas(const TypedArray<RID> &p_area_light_textures, const TypedArray<Rect2> &p_area_light_atlas_texture_rects, const Size2i &p_size, int p_mipmaps) = 0;

	virtual bool free(RID p_rid) = 0;

	virtual void sdfgi_set_debug_probe_select(const Vector3 &p_position, const Vector3 &p_dir) = 0;

	virtual void decals_set_filter(RSE::DecalFilter p_filter) = 0;
	virtual void light_projectors_set_filter(RSE::LightProjectorFilter p_filter) = 0;
	virtual void lightmaps_set_bicubic_filter(bool p_enable) = 0;
	virtual void material_set_use_debanding(bool p_enable) = 0;

	virtual void update() = 0;
	// GodotNext: vsm_non_nanite (#218). Whether virtual shadow maps rasterize this frame's shadow casters.
	virtual bool is_vsm_active() const { return false; }
	// GodotNext: vsm_projection (#222). Whether the view's light loop samples virtual shadow maps, and whether
	// such a view samples this light's maps instead of its shadow atlas, so that the scene cull gives the light
	// no atlas tile and no atlas pass. The renderer asks the same questions for its atlas passes.
	virtual bool vsm_view_samples(const Ref<RenderSceneBuffers> &p_render_buffers, bool p_reflection_probe, uint32_t p_view_count) { return false; }
	virtual bool vsm_light_skips_atlas(RID p_light_instance, RID p_environment) const { return false; }
	// GodotNext: df_shadows (#214). Whether the view supports DF shadows and whether a light skips the atlas.
	virtual bool df_view_samples(const Ref<RenderSceneBuffers> &p_render_buffers, bool p_reflection_probe, uint32_t p_view_count) { return false; }
	virtual bool df_light_skips_atlas(RID p_light_instance, RID p_environment) const { return false; }
	// GodotNext: rt_shadows (#141). Whether the view supports standalone HWRT ray-traced shadows,
	// whether a light skips the shadow atlas (false when in tile-budget overflow fallback), and
	// whether an overflow-fallback light should fall back to VSM caster collection.
	virtual bool rt_view_samples(const Ref<RenderSceneBuffers> &p_render_buffers, bool p_reflection_probe, uint32_t p_view_count) { return false; }
	virtual bool rt_light_skips_atlas(RID p_light_instance, RID p_environment, const Ref<RenderSceneBuffers> &p_render_buffers) const { return false; }
	virtual bool rt_light_in_overflow_fallback(RID p_light_instance, const Ref<RenderSceneBuffers> &p_render_buffers) const { return false; }
	// A raster check is armed: lights that skip the atlas still get their atlas caster lists, for its diff.
	virtual bool vsm_raster_check_armed() const { return false; }
	virtual Dictionary geometry_instance_get_nextgeo_debug_stats(RenderGeometryInstance *p_geometry_instance) const { return Dictionary(); }
	virtual ~RendererSceneRender() {}
};

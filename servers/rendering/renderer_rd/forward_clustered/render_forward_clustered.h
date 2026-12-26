/**************************************************************************/
/*  render_forward_clustered.h                                            */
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

#include "core/templates/paged_allocator.h"
#include "servers/rendering/multi_uma_buffer.h"
#include "servers/rendering/renderer_rd/cluster_builder_rd.h"
// GodotNext: avboit (#295)
#include "servers/rendering/renderer_rd/effects/avboit.h"
#include "servers/rendering/renderer_rd/effects/fsr2.h"
// GodotNext: megalights_sampling (#142)
#include "servers/rendering/renderer_rd/effects/mega_lights.h"
#include "servers/rendering/renderer_rd/effects/motion_vectors_store.h"
#include "servers/rendering/renderer_rd/effects/rr_guides.h"
#include "servers/rendering/renderer_rd/effects/ss_effects.h"
#include "servers/rendering/renderer_rd/effects/taa.h"
#include "servers/rendering/renderer_rd/effects/tsr.h"
#include "servers/rendering/renderer_rd/environment/next_gi_front_layer.h"
#include "servers/rendering/renderer_rd/forward_clustered/nextgeo_cut.h"
#include "servers/rendering/renderer_rd/forward_clustered/nextgeo_debug.h"
#include "servers/rendering/renderer_rd/forward_clustered/nextgeo_resolve.h"
#include "servers/rendering/renderer_rd/forward_clustered/nextgeo_route.h"
#include "servers/rendering/renderer_rd/forward_clustered/nextgi_velocity.h"
#include "servers/rendering/renderer_rd/forward_clustered/scene_shader_forward_clustered.h"
#include "servers/rendering/renderer_rd/renderer_scene_render_rd.h"
#include "servers/rendering/renderer_rd/shaders/forward_clustered/best_fit_normal.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/forward_clustered/integrate_dfg.glsl.gen.h"
// GodotNext: vsm_non_nanite (#218) / vsm_projection (#319)
#include "servers/rendering/renderer_rd/shaders/df_shadow.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/vsm_instance_cull.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/vsm_shadow_mask.glsl.gen.h"
// GodotNext: spline_meshes (#161)
#include "servers/rendering/storage/spline_deform.h"
#include "servers/rendering/storage/virtual_shadow_map_storage.h"

class NextGISWRTTrace;

#ifdef METAL_ENABLED
#include "servers/rendering/renderer_rd/effects/metal_fx.h"
#endif

#define RB_SCOPE_FORWARD_CLUSTERED SNAME("forward_clustered")

#define RB_TEX_SPECULAR SNAME("specular")
#define RB_TEX_SPECULAR_MSAA SNAME("specular_msaa")
#define RB_TEX_NORMAL_ROUGHNESS SNAME("normal_roughness")
#define RB_TEX_NORMAL_ROUGHNESS_MSAA SNAME("normal_roughness_msaa")
#define RB_TEX_VOXEL_GI SNAME("voxel_gi")
#define RB_TEX_VOXEL_GI_MSAA SNAME("voxel_gi_msaa")

namespace RendererSceneRenderImplementation {

class RenderForwardClustered : public RendererSceneRenderRD {
	friend SceneShaderForwardClustered;
	friend class NextGeoResolve;

	// GodotNext: nextgeo_gpu_cull (#76) / nextgeo_resolve (#80) / nextgeo_shadow_cuts (#82) / nextgeo_exclusive_dispatch (#79).
	NextGeoCut nextgeo_cut;
	NextGeoResolve nextgeo_resolve;
	RendererRD::NextGeoDebug nextgeo_debug;
	bool nextgeo_virtual_active = false;
	bool nextgeo_visibility_only_active = false;
	// GodotNext: megalights_inputs (#136) / megalights_denoiser (#135) / megalights_frame (#143) / megalights_fog_translucency (#137).
	bool megalights_inputs_active = false;
	bool megalights_composite_active = false;
	bool megalights_froxel_fog_active = false;
	bool megalights_translucent_active = false;
	bool megalights_front_layer_active = false;
	bool megalights_pending_compact = false;
	RID ml_bind_diffuse;
	RID ml_bind_specular;
	RID ml_bind_material;
	RID ml_bind_froxel_fog;
	RID ml_bind_d17_r;
	RID ml_bind_d17_g;
	RID ml_bind_d17_b;
	RID ml_bind_front_layer_diffuse;
	RID ml_bind_front_layer_specular;
	RendererRD::MegaLights::FrameInputs ml_last_frame_inputs;
	bool view_reset_temporal_history = false;
	// GodotNext: light_grid (#139, plan §21.3 contract M2). True only when this view builds and shades from the packed light grid.
	bool packed_light_grid_active = false;
	bool packed_light_grid_has_depth_prepass = false;
	bool nextgeo_shadow_pass_active = false;
	bool nextgeo_proxy_active = false;
	bool nextgeo_rt_proxy_active = false;
	LocalVector<uint32_t> nextgeo_bucket_table;
	// GodotNext: nextgeo_shading_bins (#158, plan §21.4 N7). Whether this view's Stage A/B may shade through
	// compute bins (rendering/nextgeo/shading_path).
	bool nextgeo_shading_compute_active = false;
	// This frame's Stage A and B shading-path reasons, compute-form variants (-1: tile quads) and render pass
	// sets' uniforms.
	RendererRD::NextGeoShadingReason nextgeo_shading_stage_a_reason = RendererRD::NEXTGEO_SHADING_REASON_SETTING;
	RendererRD::NextGeoShadingReason nextgeo_shading_stage_b_reason = RendererRD::NEXTGEO_SHADING_REASON_SETTING;
	int32_t nextgeo_shading_stage_a_variant = -1;
	int32_t nextgeo_shading_stage_b_variant = -1;
	LocalVector<RD::Uniform> nextgeo_stage_a_pass_uniforms;
	LocalVector<RD::Uniform> nextgeo_stage_b_pass_uniforms;
	// GodotNext: nextgeo_raster_bins (#155, plan §21.4 N3). This frame's per-(instance, surface) raster-bin
	// table (filled only while a programmable bin exists), the material of each programmable bin it
	// uses, and whether the main view runs the hybrid raster that draws them. A surface with a
	// programmable bin in a view without the hybrid raster draws on legacy raster.
	struct NextGeoRasterBinOwner {
		SceneShaderForwardClustered::ShaderData *shader = nullptr;
		SceneShaderForwardClustered::MaterialData *material = nullptr;
	};
	LocalVector<uint32_t> nextgeo_raster_bin_table;
	NextGeoRasterBinOwner nextgeo_raster_bin_owners[RendererVirtualMeshStorage::RASTER_BIN_LIMIT];
	uint64_t nextgeo_raster_bins_used = 0;
	bool nextgeo_programmable_view_active = false;
	bool nextgeo_raster_bins_exhausted_warned = false;
	// GodotNext: nextgeo_tessellation (#163), nextgeo_voxels (#165), nextgeo_product_surface (#157).
	// Track live setting toggles to re-bin displaced/voxel surfaces and invalidate VSM pages.
	bool nextgeo_last_tessellation_enabled = false;
	bool nextgeo_last_voxels_enabled = false;
	bool nextgeo_last_sw_raster_available = true;
	bool vsm_last_tessellation_enabled = false;
	bool vsm_last_tess_directional = true;
	bool vsm_last_tess_local = false;
	float vsm_last_tess_dicing_rate = RendererRD::NEXTGEO_TESS_DEFAULT_DICING_RATE;
	// GodotNext: nextgeo_voxels (#165). Invalidate cached VSM pages when experimental/voxels toggles.
	bool vsm_last_voxels_enabled = false;
	bool _nextgeo_view_runs_hybrid_raster();

	enum {
		SCENE_UNIFORM_SET = 0,
		RENDER_PASS_UNIFORM_SET = 1,
		TRANSFORMS_UNIFORM_SET = 2,
		MATERIAL_UNIFORM_SET = 3,
	};

	enum {
		SDFGI_MAX_CASCADES = 8,
		MAX_VOXEL_GI_INSTANCESS = 8,
		MAX_LIGHTMAPS = 8,
		MAX_VOXEL_GI_INSTANCESS_PER_INSTANCE = 2,
		INSTANCE_DATA_BUFFER_MIN_SIZE = 4096
	};

	enum RenderListType {
		RENDER_LIST_OPAQUE, //used for opaque objects
		RENDER_LIST_MOTION, //used for opaque objects with motion
		RENDER_LIST_ALPHA, //used for transparent objects
		RENDER_LIST_SECONDARY, //used for shadows and other objects
		RENDER_LIST_MAX
	};

	/* Scene Shader */

	SceneShaderForwardClustered scene_shader;

public:
	/* Framebuffer */

	class RenderBufferDataForwardClustered : public RenderBufferCustomDataRD {
		GDCLASS(RenderBufferDataForwardClustered, RenderBufferCustomDataRD)

	private:
		RenderSceneBuffersRD *render_buffers = nullptr;
		RendererRD::FSR2Context *fsr2_context = nullptr;
		RendererRD::TSRContext *tsr_contexts[RendererSceneRender::MAX_RENDER_VIEWS] = {};
#ifdef METAL_MFXTEMPORAL_ENABLED
		RendererRD::MFXTemporalContext *mfx_temporal_context = nullptr;
#endif

	public:
		ClusterBuilderRD *cluster_builder = nullptr;

		struct SSEffectsData {
			Projection ssil_last_frame_projections[RendererSceneRender::MAX_RENDER_VIEWS];
			Transform3D ssil_last_frame_transform;

			Projection ssr_last_frame_projections[RendererSceneRender::MAX_RENDER_VIEWS];
			Transform3D ssr_last_frame_transform;

			RendererRD::SSEffects::SSILRenderBuffers ssil;
			RendererRD::SSEffects::SSAORenderBuffers ssao;
			RendererRD::SSEffects::SSRRenderBuffers ssr;
			RendererRD::SSEffects::SSCSRenderBuffers sscs;
		} ss_effects_data;

		enum DepthFrameBufferType {
			DEPTH_FB,
			DEPTH_FB_ROUGHNESS,
			DEPTH_FB_ROUGHNESS_VOXELGI,
			DEPTH_FB_ROUGHNESS_VELOCITY,
			DEPTH_FB_ROUGHNESS_VOXELGI_VELOCITY,
			// GodotNext: megalights_inputs (#136)
			DEPTH_FB_ROUGHNESS_ML,
			DEPTH_FB_ROUGHNESS_VOXELGI_ML,
			DEPTH_FB_ROUGHNESS_VELOCITY_ML,
			DEPTH_FB_ROUGHNESS_VOXELGI_VELOCITY_ML,
		};

		RID render_sdfgi_uniform_set;
		// GodotNext: df_shadows (#214, plan §21.3 contract S7). Half-res R8 mask array + RGBA16F guide.
		RID df_shadow_mask;
		RID df_shadow_guide;
		Size2i df_shadow_half_size;
		uint32_t df_shadow_layers = 0;

		void ensure_df_shadow_targets(const Size2i &p_full_size, uint32_t p_layers);
		void free_df_shadow_targets();
		RID get_df_shadow_mask() const { return df_shadow_mask; }
		RID get_df_shadow_guide() const { return df_shadow_guide; }
		Size2i get_df_shadow_half_size() const { return df_shadow_half_size; }

		void ensure_specular();
		bool has_specular() const { return render_buffers->has_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_SPECULAR); }
		RID get_specular() const { return render_buffers->get_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_SPECULAR); }
		RID get_specular(uint32_t p_layer) { return render_buffers->get_texture_slice(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_SPECULAR, p_layer, 0); }
		RID get_specular_msaa(uint32_t p_layer) { return render_buffers->get_texture_slice(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_SPECULAR_MSAA, p_layer, 0); }

		void ensure_normal_roughness_texture();
		bool has_normal_roughness() const { return render_buffers->has_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_NORMAL_ROUGHNESS); }
		RID get_normal_roughness() const { return render_buffers->get_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_NORMAL_ROUGHNESS); }
		RID get_normal_roughness(uint32_t p_layer) { return render_buffers->get_texture_slice(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_NORMAL_ROUGHNESS, p_layer, 0); }
		RID get_normal_roughness_msaa() const { return render_buffers->get_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_NORMAL_ROUGHNESS_MSAA); }
		RID get_normal_roughness_msaa(uint32_t p_layer) { return render_buffers->get_texture_slice(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_NORMAL_ROUGHNESS_MSAA, p_layer, 0); }

		void ensure_voxelgi();
		bool has_voxelgi() const { return render_buffers->has_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_VOXEL_GI); }
		RID get_voxelgi() const { return render_buffers->get_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_VOXEL_GI); }
		RID get_voxelgi(uint32_t p_layer) { return render_buffers->get_texture_slice(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_VOXEL_GI, p_layer, 0); }
		RID get_voxelgi_msaa(uint32_t p_layer) { return render_buffers->get_texture_slice(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_VOXEL_GI_MSAA, p_layer, 0); }

		void ensure_fsr2(RendererRD::FSR2Effect *p_effect);
		RendererRD::FSR2Context *get_fsr2_context() const { return fsr2_context; }

		void ensure_tsr(RendererRD::TSR *p_effect, uint32_t p_view);
		RendererRD::TSRContext *ensure_tsr_context(uint32_t p_view, const Size2i &p_internal_size, const Size2i &p_output_size, RSE::ViewportTSRQuality p_quality);
		void free_tsr_contexts();
		RendererRD::TSRContext *get_tsr_context(uint32_t p_view) const {
			ERR_FAIL_UNSIGNED_INDEX_V(p_view, RendererSceneRender::MAX_RENDER_VIEWS, nullptr);
			return tsr_contexts[p_view];
		}

		~RenderBufferDataForwardClustered() override { free_tsr_contexts(); }

#ifdef METAL_MFXTEMPORAL_ENABLED
		bool ensure_mfx_temporal(RendererRD::MFXTemporalEffect *p_effect);
		RendererRD::MFXTemporalContext *get_mfx_temporal_context() const { return mfx_temporal_context; }
#endif

		RID get_color_only_fb();
		RID get_color_pass_fb(uint32_t p_color_pass_flags);
		RID get_depth_fb(DepthFrameBufferType p_type = DEPTH_FB);
		// GodotNext: megalights_inputs (#136), nextgeo_vertex_offset (#164), nextgeo_resolve (#321), nextgeo_gbuffer_resolve (#322)
		RID get_nextgeo_stage_a_fb(bool p_voxel_gi, bool p_megalights_inputs, bool p_with_velocity = false, RID p_material_depth = RID(), bool p_gbuffer = false);
		RID get_nextgeo_stage_b_fb(uint32_t p_color_pass_flags, RID p_material_depth);
		RID get_specular_only_fb();
		RID get_velocity_only_fb();

		virtual void configure(RenderSceneBuffersRD *p_render_buffers) override;
		virtual void configure_internal_size(RenderSceneBuffersRD *p_render_buffers) override;
		virtual void free_data() override;

		static RD::DataFormat get_specular_format();
		static uint32_t get_specular_usage_bits(bool p_resolve, bool p_msaa, bool p_storage);
		static RD::DataFormat get_normal_roughness_format();
		static uint32_t get_normal_roughness_usage_bits(bool p_resolve, bool p_msaa, bool p_storage);
		static RD::DataFormat get_voxelgi_format();
		static uint32_t get_voxelgi_usage_bits(bool p_resolve, bool p_msaa, bool p_storage);
	};

private:
	virtual void setup_render_buffer_data(Ref<RenderSceneBuffersRD> p_render_buffers) override;

	RID render_base_uniform_set;
	// GodotNext: nextgeo_shading_bins (#158). render_base_uniform_set's uniforms, for the compute shading bins'
	// own set 0.
	Vector<RD::Uniform> render_base_uniforms;

	uint64_t lightmap_texture_array_version = 0xFFFFFFFF;

	void _update_render_base_uniform_set();
	RID _setup_sdfgi_render_pass_uniform_set(RID p_albedo_texture, RID p_emission_texture, RID p_emission_aniso_texture, RID p_geom_facing_texture, const RendererRD::MaterialStorage::Samplers &p_samplers, uint32_t p_uniform_buffer_index);
	// GodotNext: nextgeo_shading_bins (#158, plan §21.4 N7), nextgeo_gbuffer_resolve (#322). Fills r_stage for one stage's compute bins (Stage A
	// or B with p_color_pass_flags) and returns why the stage keeps the tile quads, NONE when it does not.
	RendererRD::NextGeoShadingReason _nextgeo_shading_stage(bool p_stage_b, const Ref<RenderSceneBuffersRD> &p_rb, const Ref<RenderBufferDataForwardClustered> &p_rb_data, bool p_voxel_gi, bool p_megalights_inputs, uint32_t p_color_pass_flags, bool p_zero_velocity_write, const LocalVector<RD::Uniform> &p_pass_uniforms, NextGeoResolve::ComputeStage &r_stage, bool p_stage_a_velocity = false, bool p_gbuffer_active = false);
	// GodotNext: megalights_decals (#136). p_cluster_buffer binds the cluster to the MegaLights input prepass.
	// GodotNext: nextgeo_shading_bins (#158). r_uniforms, when given, receives the set's uniforms.
	RID _setup_render_pass_uniform_set(RenderListType p_render_list, const RenderDataRD *p_render_data, bool p_is_multiview, RID p_radiance_texture, const RendererRD::MaterialStorage::Samplers &p_samplers, uint32_t p_uniform_buffer_index, bool p_use_directional_shadow_atlas = false, bool p_front_layer_pass = false, RID p_cluster_buffer = RID(), LocalVector<RD::Uniform> *r_uniforms = nullptr);

	struct BestFitNormal {
		BestFitNormalShaderRD shader;
		RID shader_version;
		RID pipeline;
		RID texture;
	} best_fit_normal;

	struct IntegrateDFG {
		IntegrateDfgShaderRD shader;
		RID shader_version;
		RID pipeline;
		RID texture;
	} dfg_lut;

	struct LTC {
		RID lut1_texture;
		RID lut2_texture;
	} ltc;

	enum PassMode {
		PASS_MODE_COLOR,
		PASS_MODE_SHADOW,
		PASS_MODE_SHADOW_DP,
		PASS_MODE_DEPTH,
		PASS_MODE_DEPTH_NORMAL_ROUGHNESS,
		PASS_MODE_DEPTH_NORMAL_ROUGHNESS_FRONT_LAYER,
		PASS_MODE_DEPTH_NORMAL_ROUGHNESS_VOXEL_GI,
		PASS_MODE_DEPTH_MATERIAL,
		PASS_MODE_SDF,
		PASS_MODE_MAX
	};

	enum ColorPassFlags {
		COLOR_PASS_FLAG_TRANSPARENT = 1 << 0,
		COLOR_PASS_FLAG_SEPARATE_SPECULAR = 1 << 1,
		COLOR_PASS_FLAG_MULTIVIEW = 1 << 2,
		COLOR_PASS_FLAG_MOTION_VECTORS = 1 << 3,
		// GodotNext: rr_guides (#205). The opaque passes of a view that writes the DLSS-RR guides.
		COLOR_PASS_FLAG_RR_GUIDES = 1 << 4,
	};

	struct GeometryInstanceSurfaceDataCache;
	struct RenderElementInfo;

	struct RenderListParameters {
		GeometryInstanceSurfaceDataCache **elements = nullptr;
		RenderElementInfo *element_info = nullptr;
		int element_count = 0;
		bool reverse_cull = false;
		PassMode pass_mode = PASS_MODE_COLOR;
		uint32_t color_pass_flags = 0;
		bool no_gi = false;
		uint32_t view_count = 1;
		RID render_pass_uniform_set;
		bool force_wireframe = false;
		Vector2 uv_offset;
		float lod_distance_multiplier = 0.0;
		float screen_mesh_lod_threshold = 0.0;
		RD::FramebufferFormatID framebuffer_format = 0;
		uint32_t element_offset = 0;
		bool use_directional_soft_shadow = false;
		SceneShaderForwardClustered::ShaderSpecialization base_specialization = {};
		bool use_material_feedback = false;
		bool prepass_motion = false;
		// GodotNext: megalights_inputs (#136). Shadow and front-layer passes leave this false.
		bool megalights_inputs = false;
		bool nextgi_translucency_mark = false;
		bool nextgi_card_capture = false;
		bool use_nextgeo_proxy = false;
		bool use_nextgeo_rt_proxy = false;
		bool is_uv2_bake = false;
		bool nextgeo_fallback_mark = false;
		bool nextgeo_cracks_backface = false;
		const uint32_t *nextgeo_fallback_codes = nullptr;
		// GodotNext: avboit (#295). Which AVBOIT pass this is; each draws only its share of the alpha list.
		RendererRD::AVBOIT::Pass avboit_pass = RendererRD::AVBOIT::PASS_NONE;

		RenderListParameters(GeometryInstanceSurfaceDataCache **p_elements, RenderElementInfo *p_element_info, int p_element_count, bool p_reverse_cull, PassMode p_pass_mode, uint32_t p_color_pass_flags, bool p_no_gi, bool p_use_directional_soft_shadows, RID p_render_pass_uniform_set, bool p_force_wireframe = false, const Vector2 &p_uv_offset = Vector2(), float p_lod_distance_multiplier = 0.0, float p_screen_mesh_lod_threshold = 0.0, uint32_t p_view_count = 1, uint32_t p_element_offset = 0, SceneShaderForwardClustered::ShaderSpecialization p_base_specialization = {}, bool p_use_material_feedback = false) {
			elements = p_elements;
			element_info = p_element_info;
			element_count = p_element_count;
			reverse_cull = p_reverse_cull;
			pass_mode = p_pass_mode;
			color_pass_flags = p_color_pass_flags;
			no_gi = p_no_gi;
			view_count = p_view_count;
			render_pass_uniform_set = p_render_pass_uniform_set;
			force_wireframe = p_force_wireframe;
			uv_offset = p_uv_offset;
			lod_distance_multiplier = p_lod_distance_multiplier;
			screen_mesh_lod_threshold = p_screen_mesh_lod_threshold;
			element_offset = p_element_offset;
			use_directional_soft_shadow = p_use_directional_soft_shadows;
			base_specialization = p_base_specialization;
			use_material_feedback = p_use_material_feedback;
		}
	};

	struct LightmapData {
		float normal_xform_and_specular_intensity[12];
		float texture_size[2];
		float exposure_normalization;
		uint32_t flags;
	};

	struct LightmapCaptureData {
		float sh[9 * 4];
	};

	// When changing any of these enums, remember to change the corresponding enums in the shader files as well.
	enum {
		// GodotNext: nextgi_alpha_policy (#61). Alpha instances that shade from NextGI.
		INSTANCE_DATA_FLAG_USE_NEXTGI_TRANSLUCENCY = 1 << 0,
		// GodotNext: light_source_parity (#140). Instance casts shadows (splits contact-shadow intensity).
		INSTANCE_DATA_FLAG_CASTS_SHADOWS = 1 << 1,
		INSTANCE_DATA_FLAG_MULTIMESH_INDIRECT = 1 << 2,
		INSTANCE_DATA_FLAGS_DYNAMIC = 1 << 3,
		INSTANCE_DATA_FLAGS_NON_UNIFORM_SCALE = 1 << 4,
		INSTANCE_DATA_FLAG_USE_GI_BUFFERS = 1 << 5,
		INSTANCE_DATA_FLAG_USE_SDFGI = 1 << 6,
		INSTANCE_DATA_FLAG_USE_LIGHTMAP_CAPTURE = 1 << 7,
		INSTANCE_DATA_FLAG_USE_LIGHTMAP = 1 << 8,
		INSTANCE_DATA_FLAG_USE_SH_LIGHTMAP = 1 << 9,
		INSTANCE_DATA_FLAG_USE_VOXEL_GI = 1 << 10,
		INSTANCE_DATA_FLAG_PARTICLES = 1 << 11,
		INSTANCE_DATA_FLAG_MULTIMESH = 1 << 12,
		INSTANCE_DATA_FLAG_MULTIMESH_FORMAT_2D = 1 << 13,
		INSTANCE_DATA_FLAG_MULTIMESH_HAS_COLOR = 1 << 14,
		INSTANCE_DATA_FLAG_MULTIMESH_HAS_CUSTOM_DATA = 1 << 15,
		INSTANCE_DATA_FLAGS_PARTICLE_TRAIL_SHIFT = 16,
		INSTANCE_DATA_FLAGS_PARTICLE_TRAIL_MASK = 0xFF,
		INSTANCE_DATA_FLAGS_FADE_SHIFT = 24,
		INSTANCE_DATA_FLAGS_FADE_MASK = 0xFFUL << INSTANCE_DATA_FLAGS_FADE_SHIFT
	};

	// When changing any of these enums, remember to change the corresponding enums in the shader files as well.
	enum {
		SCREEN_SPACE_EFFECTS_FLAGS_USE_SSAO = (1 << 0),
		SCREEN_SPACE_EFFECTS_FLAGS_USE_SSIL = (1 << 1),
		SCREEN_SPACE_EFFECTS_FLAGS_USE_SSR = (1 << 2),
		SCREEN_SPACE_EFFECTS_FLAGS_RESOLVE_SSR = (1 << 3),
		SCREEN_SPACE_EFFECTS_FLAGS_USE_SSCS = (1 << 4),
		SCREEN_SPACE_EFFECTS_FLAGS_USE_NEXTGI = (1 << 5),
		SCREEN_SPACE_EFFECTS_FLAGS_NEXTGI_ROUGH_REFLECTION = (1 << 6),
		// GodotNext: ps_lumen_lite (#183). Lite leaves smooth specular to the forward pass and SSR.
		SCREEN_SPACE_EFFECTS_FLAGS_NEXTGI_LITE = (1 << 7),
		// GodotNext: nextgi_near_visibility. NextGI's ambient takes the near visibility of nextgi_near_visibility_buffer.
		SCREEN_SPACE_EFFECTS_FLAGS_NEXTGI_NEAR_VISIBILITY = (1 << 8),
	};

	struct SceneState {
		// This struct is loaded into Set 1 - Binding 1, populated at start of rendering a frame, must match with shader code
		struct UBO {
			uint32_t cluster_shift;
			uint32_t cluster_width;
			uint32_t cluster_type_size;
			uint32_t max_cluster_element_count_div_32;

			uint32_t ss_effects_flags;
			float ssao_light_affect;
			float ssao_ao_affect;
			float nextgi_max_trace_roughness; // GodotNext: nextgi_near_visibility. Rougher surfaces reflect the screen probes' light.

			float sdf_to_bounds[16];

			int32_t sdf_offset[3];
			float nextgi_bounce_strength; // GodotNext: nextgi_near_visibility. Environment.nextgi_bounce_strength.

			int32_t sdf_size[3];
			uint32_t gi_upscale_for_msaa;

			uint32_t volumetric_fog_enabled;
			float volumetric_fog_inv_length;
			float volumetric_fog_detail_spread;
			uint32_t volumetric_fog_pad;

			// GodotNext: light_grid (#139, plan §21.3 contract M2). Must match ImplementationData in scene_forward_clustered_inc.glsl.
			uint32_t light_grid_dims[4];
			float light_grid_z_params[4];
		};

		struct PushConstantUbershader {
			SceneShaderForwardClustered::ShaderSpecialization specialization;
			SceneShaderForwardClustered::UbershaderConstants constants;
		};

		struct PushConstant {
			uint32_t base_index; //
			uint32_t uv_offset; //packed
			uint32_t multimesh_motion_vectors_current_offset;
			uint32_t multimesh_motion_vectors_previous_offset;
			PushConstantUbershader ubershader;
		};

		struct InstanceData {
			float transform[12];
			float compressed_aabb_position[4];
			float compressed_aabb_size[3];
			uint32_t material_feedback_index;
			float uv_scale[4];
			uint32_t flags;
			uint32_t instance_uniforms_ofs; //base offset in global buffer for instance variables
			uint32_t gi_offset; //GI information when using lightmapping (VCT or lightmap index)
			uint32_t layer_mask;
			float prev_transform[12];
			float lightmap_uv_scale[4];
#ifdef REAL_T_IS_DOUBLE
			float model_precision[4];
			float prev_model_precision[4];
#endif
			// GodotNext: spline_meshes (#161). x = spline SSBO index, y = active flag (1 = spline active).
			uint32_t spline_deform_data[4];

			// These setters allow us to copy the data over with operation when using floats.
			inline void set_lightmap_uv_scale(const Rect2 &p_rect) {
#ifdef REAL_T_IS_DOUBLE
				lightmap_uv_scale[0] = p_rect.position.x;
				lightmap_uv_scale[1] = p_rect.position.y;
				lightmap_uv_scale[2] = p_rect.size.x;
				lightmap_uv_scale[3] = p_rect.size.y;
#else
				Rect2 *rect = reinterpret_cast<Rect2 *>(lightmap_uv_scale);
				*rect = p_rect;
#endif
			}

			inline void set_compressed_aabb(const AABB &p_aabb) {
#ifdef REAL_T_IS_DOUBLE
				compressed_aabb_position[0] = p_aabb.position.x;
				compressed_aabb_position[1] = p_aabb.position.y;
				compressed_aabb_position[2] = p_aabb.position.z;

				compressed_aabb_size[0] = p_aabb.size.x;
				compressed_aabb_size[1] = p_aabb.size.y;
				compressed_aabb_size[2] = p_aabb.size.z;
#else
				Vector3 *compressed_aabb_position_vec3 = reinterpret_cast<Vector3 *>(compressed_aabb_position);
				Vector3 *compressed_aabb_size_vec3 = reinterpret_cast<Vector3 *>(compressed_aabb_size);
				*compressed_aabb_position_vec3 = p_aabb.position;
				*compressed_aabb_size_vec3 = p_aabb.size;
#endif
			}

			// GodotNext: megalights_inputs (#136). .w stays 0 unless this view writes MegaLights inputs.
			inline void set_megalights_layer_group(uint8_t p_index) {
				compressed_aabb_position[3] = float(p_index);
			}

			inline void set_uv_scale(const Vector4 &p_uv_scale) {
#ifdef REAL_T_IS_DOUBLE
				uv_scale[0] = p_uv_scale.x;
				uv_scale[1] = p_uv_scale.y;
				uv_scale[2] = p_uv_scale.z;
				uv_scale[3] = p_uv_scale.w;
#else
				Vector4 *uv_scale_vec4 = reinterpret_cast<Vector4 *>(uv_scale);
				*uv_scale_vec4 = p_uv_scale;
#endif
			}
		};

		static_assert(std::is_trivially_destructible_v<InstanceData>);
		static_assert(std::is_trivially_constructible_v<InstanceData>);

		UBO ubo;

		LocalVector<RID> uniform_buffers;
		LocalVector<RID> implementation_uniform_buffers;
		uint32_t used_uniform_buffer_count = 0;

		LightmapData lightmaps[MAX_LIGHTMAPS];
		RID lightmap_ids[MAX_LIGHTMAPS];
		bool lightmap_has_sh[MAX_LIGHTMAPS];
		bool lightmap_has_specular[MAX_LIGHTMAPS];
		uint32_t lightmaps_used = 0;
		uint32_t max_lightmaps;
		RID lightmap_buffer;

		MultiUmaBuffer<1u> instance_buffer[RENDER_LIST_MAX] = { MultiUmaBuffer<1u>("RENDER_LIST_OPAQUE"), MultiUmaBuffer<1u>("RENDER_LIST_MOTION"), MultiUmaBuffer<1u>("RENDER_LIST_ALPHA"), MultiUmaBuffer<1u>("RENDER_LIST_SECONDARY") };
		InstanceData *curr_gpu_ptr[RENDER_LIST_MAX] = {};

		// GodotNext: spline_meshes (#161). Per-render-list spline deform SSBOs (lazy, 224 B default when unused).
		LocalVector<SplineDeformEntry> spline_deform_entries[RENDER_LIST_MAX];
		RID spline_deform_buffer[RENDER_LIST_MAX];
		uint32_t spline_deform_capacity[RENDER_LIST_MAX] = {};
		bool spline_deform_dirty[RENDER_LIST_MAX] = {};
		RID default_spline_deform_buffer;
		RID get_spline_deform_buffer(RenderListType p_render_list);

		LightmapCaptureData *lightmap_captures = nullptr;
		uint32_t max_lightmap_captures;
		RID lightmap_capture_buffer;

		RID voxelgi_ids[MAX_VOXEL_GI_INSTANCESS];
		uint32_t voxelgis_used = 0;

		bool used_screen_texture = false;
		bool used_normal_texture = false;
		bool used_depth_texture = false;
		bool used_sss = false;
		bool used_lightmap = false;
		bool used_opaque_stencil = false;

		struct ShadowPass {
			uint32_t element_from;
			uint32_t element_count;
			PassMode pass_mode;

			RID rp_uniform_set;
			float lod_distance_multiplier;
			float screen_mesh_lod_threshold;

			RID framebuffer;
			Rect2i rect;
			bool clear_depth;
			bool flip_cull;

			uint32_t uniform_buffer_index;
			int32_t nextgeo_shadow_view = -1;
			bool use_nextgeo_proxy = false;
		};

		LocalVector<ShadowPass> shadow_passes;

		void grow_instance_buffer(RenderListType p_render_list, uint32_t p_req_element_count, bool p_append);
	} scene_state;

	LocalVector<SceneState::InstanceData> nextgeo_instance_data;

	static RenderForwardClustered *singleton;

	uint32_t _setup_environment(const RenderDataRD *p_render_data, bool p_no_fog, const Size2i &p_screen_size, const Size2 &p_viewport_size, const Color &p_default_bg_color, bool p_opaque_render_buffers = false, bool p_apply_alpha_multiplier = false, bool p_pancake_shadows = false);
	void _setup_voxelgis(const PagedArray<RID> &p_voxelgis);
	void _setup_lightmaps(const RenderDataRD *p_render_data, const PagedArray<RID> &p_lightmaps, const Transform3D &p_cam_transform);

	struct RenderElementInfo {
		enum { MAX_REPEATS = (1 << 20) - 1 };
		union {
			struct {
				uint32_t lod_index : 8;
				uint32_t uses_softshadow : 1;
				uint32_t uses_projector : 1;
				uint32_t uses_forward_gi : 1;
				uint32_t uses_lightmap : 1;

				// This value is not part of the sort key as there are no more available bits.
				uint32_t uses_lightmap_specular : 1;
			};
			uint32_t value;
		};
		uint32_t repeat;
	};

	static_assert(std::is_trivially_destructible_v<RenderElementInfo>);
	static_assert(std::is_trivially_constructible_v<RenderElementInfo>);

	template <PassMode p_pass_mode, uint32_t p_color_pass_flags = 0>
	_FORCE_INLINE_ void _render_list_template(RenderingDevice::DrawListID p_draw_list, RenderingDevice::FramebufferFormatID p_framebuffer_Format, RenderListParameters *p_params, uint32_t p_from_element, uint32_t p_to_element);
	void _render_list(RenderingDevice::DrawListID p_draw_list, RenderingDevice::FramebufferFormatID p_framebuffer_Format, RenderListParameters *p_params, uint32_t p_from_element, uint32_t p_to_element);
	void _render_list_with_draw_list(RenderListParameters *p_params, RID p_framebuffer, BitField<RD::DrawFlags> p_draw_flags = RD::DRAW_DEFAULT_ALL, const Vector<Color> &p_clear_color_values = Vector<Color>(), float p_clear_depth_value = 0.0, uint32_t p_clear_stencil_value = 0, const Rect2 &p_region = Rect2());
	RendererRD::NextGIFrontLayer front_layer;
	void _render_nextgi_front_layer(RenderDataRD *p_render_data, bool p_reverse_cull, const Size2i &p_screen_size, RID p_radiance_texture, const RendererRD::MaterialStorage::Samplers &p_samplers, SceneShaderForwardClustered::ShaderSpecialization p_base_specialization, bool p_use_nextgi);
	void _render_nextgi_translucency_mark(RenderDataRD *p_render_data);
	// GodotNext: avboit (#295, plan §21.2.1). AVBOIT, the order-independent transparent pass.
	RendererRD::AVBOIT avboit;
	AVBOITPolicy::ReasonLog avboit_log;
	int avboit_device_features = -1; // Queried on first use: 0 or 1.
	// What _setup_render_pass_uniform_set binds at 49 and 50 (black when null): an AVBOIT pass binds
	// the grids it reads, never the one it draws into.
	RID avboit_bind_bounds;
	RID avboit_bind_occlusion;
	bool _avboit_view_active(const RenderDataRD *p_render_data, bool p_use_msaa, bool p_reflection_probe);
	// GodotNext: rd_readonly_depth (#301). Pass the transparent list's depth/stencil write scan.
	bool _render_avboit(RenderDataRD *p_render_data, RID p_alpha_framebuffer, uint32_t p_color_pass_flags, uint32_t p_uniform_buffer_index, const Size2i &p_screen_size, const Color &p_default_bg_color, bool p_reverse_cull, RID p_radiance_texture, const RendererRD::MaterialStorage::Samplers &p_samplers, SceneShaderForwardClustered::ShaderSpecialization p_base_specialization, const ForwardTransparentDepthScan &p_alpha_depth_scan);
	void _render_nextgeo_debug_scene_passes(RenderDataRD *p_render_data, bool p_using_nextgeo, bool p_nextgeo_drew, bool p_use_msaa, RSE::ViewportMSAA p_msaa, bool p_reverse_cull, const Size2i &p_screen_size, uint32_t p_depth_ubo_index, const RendererRD::MaterialStorage::Samplers &p_samplers, SceneShaderForwardClustered::ShaderSpecialization p_base_specialization);

	void _fill_instance_data(RenderListType p_render_list, int *p_render_info = nullptr, uint32_t p_offset = 0, int32_t p_max_elements = -1, bool p_update_buffer = true);
	void _fill_render_list(RenderListType p_render_list, const RenderDataRD *p_render_data, PassMode p_pass_mode, bool p_using_sdfgi = false, bool p_using_opaque_gi = false, bool p_using_motion_pass = false, bool p_append = false, bool p_nextgi_velocity = false, bool p_using_nextgi = false);

	HashMap<Size2i, RID> sdfgi_framebuffer_size_cache;

	struct GeometryInstanceData;
	class GeometryInstanceForwardClustered;

	struct GeometryInstanceLightmapSH {
		Color sh[9];
	};

	// Cached data for drawing surfaces
	struct GeometryInstanceSurfaceDataCache {
		enum {
			FLAG_PASS_DEPTH = 1,
			FLAG_PASS_OPAQUE = 2,
			FLAG_PASS_ALPHA = 4,
			FLAG_PASS_SHADOW = 8,
			FLAG_USES_SHARED_SHADOW_MATERIAL = 128,
			FLAG_USES_SUBSURFACE_SCATTERING = 2048,
			FLAG_USES_SCREEN_TEXTURE = 4096,
			FLAG_USES_DEPTH_TEXTURE = 8192,
			FLAG_USES_NORMAL_TEXTURE = 16384,
			FLAG_USES_DOUBLE_SIDED_SHADOWS = 32768,
			FLAG_USES_PARTICLE_TRAILS = 65536,
			FLAG_USES_MOTION_VECTOR = 131072,
			FLAG_USES_STENCIL = 262144,
			// GodotNext: nextgeo_exclusive_dispatch (#79). The surface is a
			// virtual-geometry candidate; routing decides per view.
			FLAG_VIRTUAL = 1 << 19,
		};

		union {
			struct {
				uint64_t sort_key1;
				uint64_t sort_key2;
			};
			struct {
				// Needs to be grouped together to be used in RenderElementInfo, as the value is masked directly.
				uint64_t lod_index : 8;
				uint64_t uses_softshadow : 1;
				uint64_t uses_projector : 1;
				uint64_t uses_forward_gi : 1;
				uint64_t uses_lightmap : 1;
				// "uses_lightmap_specular" is excluded as there are no more available bits.

				// Sorted based on optimal order for respecting priority and reducing the amount of rebinding of shaders, materials,
				// and geometry. This current order was found to be the most optimal in large projects. If you wish to measure
				// differences, refer to RenderingDeviceGraph and the methods available to print statistics for draw lists.
				uint64_t depth_layer : 4;
				uint64_t surface_index : 8;
				uint64_t geometry_id : 32;
				uint64_t material_id_hi : 8;

				uint64_t material_id_lo : 24;
				uint64_t shader_id : 32;
				uint64_t priority : 8;
			};
		} sort;

		RSE::PrimitiveType primitive = RSE::PRIMITIVE_MAX;
		uint32_t flags = 0;
		uint32_t surface_index = 0;
		// GodotNext: nextgeo_foliage_instancing (#151). Bucket slot offset for unique assembly parts (0 for regular/MultiMesh).
		uint32_t nextgeo_bucket_offset = 0;
		bool nextgeo_assembly_part = false;
		RendererRD::NextGeoFallback nextgeo_fallback_reason = RendererRD::NEXTGEO_FALLBACK_NONE;
		// GodotNext: nextgeo_raster_bins (#155). The surface's programmable raster bin (0: fixed-function),
		// a reference held in RendererVirtualMeshStorage's RasterBinRegistry until the cache is freed.
		uint32_t nextgeo_raster_bin = 0;
		bool uses_lightmap_specular = false;
		bool uses_prepass_velocity = false;
		uint32_t color_pass_inclusion_mask = 0;

		void *surface = nullptr;
		RID material_uniform_set;
		SceneShaderForwardClustered::ShaderData *shader = nullptr;
		SceneShaderForwardClustered::MaterialData *material = nullptr;

		void *surface_shadow = nullptr;
		RID material_uniform_set_shadow;
		SceneShaderForwardClustered::ShaderData *shader_shadow = nullptr;
		void *surface_proxy = nullptr;
		void *surface_rt_proxy = nullptr;
		bool mesh_has_virtual_geometry = false;

		GeometryInstanceSurfaceDataCache *next = nullptr;
		GeometryInstanceForwardClustered *owner = nullptr;
		SelfList<GeometryInstanceSurfaceDataCache> compilation_dirty_element;
		SelfList<GeometryInstanceSurfaceDataCache> compilation_all_element;

		GeometryInstanceSurfaceDataCache() :
				compilation_dirty_element(this), compilation_all_element(this) {}
	};

	class GeometryInstanceForwardClustered : public RenderGeometryInstanceBase {
	public:
		// lightmap
		RID lightmap_instance;
		Rect2 lightmap_uv_scale;
		uint32_t lightmap_slice_index;
		GeometryInstanceLightmapSH *lightmap_sh = nullptr;

		//used during rendering

		uint32_t gi_offset_cache = 0;
		bool store_transform_cache = true;
		RID transforms_uniform_set;
		uint32_t instance_count = 0;
		uint32_t trail_steps = 1;
		bool can_sdfgi = false;
		bool using_projectors = false;
		bool using_softshadows = false;

		//used during setup
		uint64_t prev_transform_change_frame = 0xFFFFFFFF;
		enum TransformStatus {
			NONE,
			MOVED,
			TELEPORTED,
		} transform_status = TransformStatus::MOVED;
		Transform3D prev_transform;
		// GodotNext: spline_meshes (#161). Temporal history for spline motion vectors & VSM dynamic hook.
		SplineDeformPose prev_spline_deform;
		uint64_t prev_spline_change_frame = 0;
		bool spline_changed_this_frame = false;
		// GodotNext: vsm_non_nanite_cache (#318). Per-caster change-stamp identity and epochs.
		uint64_t vsm_uid = 0;
		uint64_t vsm_surface_epoch = 0;
		uint64_t vsm_spline_generation = 0;
		RID voxel_gi_instances[MAX_VOXEL_GI_INSTANCESS_PER_INSTANCE];
		RID warned_vgd_mesh;
		GeometryInstanceSurfaceDataCache *surface_caches = nullptr;
		SelfList<GeometryInstanceForwardClustered> dirty_list_element;

		GeometryInstanceForwardClustered() :
				dirty_list_element(this) {}

		virtual void _mark_dirty() override;

		virtual void set_transform(const Transform3D &p_transform, const AABB &p_aabb, const AABB &p_transformed_aabb) override;
		virtual void reset_motion_vectors() override;
		virtual void set_spline_deform(bool p_active, const SplineDeformPose &p_pose, uint64_t p_generation) override;
		// GodotNext: path_tracer_lights_camera (#169). Per-instance previous transform for shutter motion blur, in the frame of
		// the move and the next. Later, only an instance that is drawn has its previous transform brought up to date.
		virtual Transform3D get_prev_transform() const override { return prev_transform; }
		virtual bool has_prev_transform() const override;
		virtual void set_use_lightmap(RID p_lightmap_instance, const Rect2 &p_lightmap_uv_scale, int p_lightmap_slice_index) override;
		virtual void set_lightmap_capture(const Color *p_sh9) override;

		virtual void clear_light_instances() override {}
		virtual void pair_light_instance(const RID p_light_instance, RSE::LightType light_type, uint32_t placement_idx) override {}
		virtual void pair_reflection_probe_instances(const RID *p_reflection_probe_instances, uint32_t p_reflection_probe_instance_count) override {}
		virtual void pair_decal_instances(const RID *p_decal_instances, uint32_t p_decal_instance_count) override {}
		virtual void pair_voxel_gi_instances(const RID *p_voxel_gi_instances, uint32_t p_voxel_gi_instance_count) override;

		virtual void set_softshadow_projector_pairing(bool p_softshadow, bool p_projector) override;
	};

	// These are not used in the Forward+ path, it has different light clustering tech.
	virtual uint32_t get_max_lights_total() override { return 0; }
	virtual uint32_t get_max_lights_per_mesh() override { return 0; }

	static void _geometry_instance_dependency_changed(Dependency::DependencyChangedNotification p_notification, DependencyTracker *p_tracker);
	static void _geometry_instance_dependency_deleted(const RID &p_dependency, DependencyTracker *p_tracker);

	SelfList<GeometryInstanceForwardClustered>::List geometry_instance_dirty_list;
	SelfList<GeometryInstanceSurfaceDataCache>::List geometry_surface_compilation_dirty_list;
	SelfList<GeometryInstanceSurfaceDataCache>::List geometry_surface_compilation_all_list;

	PagedAllocator<GeometryInstanceForwardClustered> geometry_instance_alloc;
	PagedAllocator<GeometryInstanceSurfaceDataCache> geometry_instance_surface_alloc;
	PagedAllocator<GeometryInstanceLightmapSH> geometry_instance_lightmap_sh;

	struct SurfacePipelineData {
		void *mesh_surface = nullptr;
		void *mesh_surface_shadow = nullptr;
		SceneShaderForwardClustered::ShaderData *shader = nullptr;
		SceneShaderForwardClustered::ShaderData *shader_shadow = nullptr;
		bool instanced = false;
		bool uses_opaque = false;
		bool uses_transparent = false;
		bool uses_depth = false;
		bool can_use_lightmap = false;
	};

	struct GlobalPipelineData {
		union {
			uint32_t key;

			struct {
				uint32_t texture_samples : 3;
				uint32_t use_reflection_probes : 1;
				uint32_t use_separate_specular : 1;
				uint32_t use_motion_vectors : 1;
				uint32_t use_normal_and_roughness : 1;
				uint32_t use_lightmaps : 1;
				uint32_t use_voxelgi : 1;
				uint32_t use_sdfgi : 1;
				uint32_t use_multiview : 1;
				uint32_t use_16_bit_shadows : 1;
				uint32_t use_32_bit_shadows : 1;
				uint32_t use_shadow_cubemaps : 1;
				uint32_t use_shadow_dual_paraboloid : 1;
			};
		};
	};

	GlobalPipelineData global_pipeline_data_compiled = {};
	GlobalPipelineData global_pipeline_data_required = {};

	typedef Pair<SceneShaderForwardClustered::ShaderData *, SceneShaderForwardClustered::ShaderData::PipelineKey> ShaderPipelinePair;

	void _update_global_pipeline_data_requirements_from_project();
	void _update_global_pipeline_data_requirements_from_light_storage();
	void _geometry_instance_add_surface_with_material(GeometryInstanceForwardClustered *ginstance, uint32_t p_surface, SceneShaderForwardClustered::MaterialData *p_material, uint32_t p_material_id, uint32_t p_shader_id, RID p_mesh, bool p_chain_blocked, uint32_t p_bucket_offset = 0, bool p_assembly_part = false);
	void _geometry_instance_add_surface_with_material_chain(GeometryInstanceForwardClustered *ginstance, uint32_t p_surface, SceneShaderForwardClustered::MaterialData *p_material, RID p_mat_src, RID p_mesh, bool p_overlay, uint32_t p_bucket_offset = 0, bool p_assembly_part = false);
	void _geometry_instance_add_surface(GeometryInstanceForwardClustered *ginstance, uint32_t p_surface, RID p_material, RID p_mesh, uint32_t p_bucket_offset = 0, bool p_assembly_part = false);
	void _geometry_instance_update(RenderGeometryInstance *p_geometry_instance);
	void _mesh_compile_pipeline_for_surface(SceneShaderForwardClustered::ShaderData *p_shader, void *p_mesh_surface, bool p_ubershader, bool p_instanced_surface, RSE::PipelineSource p_source, SceneShaderForwardClustered::ShaderData::PipelineKey &r_pipeline_key, Vector<ShaderPipelinePair> *r_pipeline_pairs = nullptr);
	void _mesh_compile_pipelines_for_surface(const SurfacePipelineData &p_surface, const GlobalPipelineData &p_global, RSE::PipelineSource p_source, Vector<ShaderPipelinePair> *r_pipeline_pairs = nullptr);
	void _mesh_generate_all_pipelines_for_surface_cache(GeometryInstanceSurfaceDataCache *p_surface_cache, const GlobalPipelineData &p_global);
	void _update_dirty_geometry_instances();
	void _update_dirty_geometry_pipelines();

	// Global data about the scene that can be used to pre-allocate resources without relying on culling.
	struct GlobalSurfaceData {
		bool screen_texture_used = false;
		bool normal_texture_used = false;
		bool depth_texture_used = false;
		bool sss_used = false;
	} global_surface_data;

	/* Render List */

	struct RenderList {
		LocalVector<GeometryInstanceSurfaceDataCache *> elements;
		LocalVector<RenderElementInfo> element_info;

		void clear() {
			elements.clear();
			element_info.clear();
		}

		//should eventually be replaced by radix

		struct SortByKey {
			_FORCE_INLINE_ bool operator()(const GeometryInstanceSurfaceDataCache *A, const GeometryInstanceSurfaceDataCache *B) const {
				return (A->sort.sort_key2 == B->sort.sort_key2) ? (A->sort.sort_key1 < B->sort.sort_key1) : (A->sort.sort_key2 < B->sort.sort_key2);
			}
		};

		void sort_by_key() {
			SortArray<GeometryInstanceSurfaceDataCache *, SortByKey> sorter;
			sorter.sort(elements.ptr(), elements.size());
		}

		void sort_by_key_range(uint32_t p_from, uint32_t p_size) {
			SortArray<GeometryInstanceSurfaceDataCache *, SortByKey> sorter;
			sorter.sort(elements.ptr() + p_from, p_size);
		}

		struct SortByDepth {
			_FORCE_INLINE_ bool operator()(const GeometryInstanceSurfaceDataCache *A, const GeometryInstanceSurfaceDataCache *B) const {
				return (A->owner->depth < B->owner->depth);
			}
		};

		void sort_by_depth() { //used for shadows

			SortArray<GeometryInstanceSurfaceDataCache *, SortByDepth> sorter;
			sorter.sort(elements.ptr(), elements.size());
		}

		struct SortByReverseDepthAndPriority {
			_FORCE_INLINE_ bool operator()(const GeometryInstanceSurfaceDataCache *A, const GeometryInstanceSurfaceDataCache *B) const {
				return (A->sort.priority == B->sort.priority) ? (A->owner->depth > B->owner->depth) : (A->sort.priority < B->sort.priority);
			}
		};

		void sort_by_reverse_depth_and_priority() { //used for alpha

			SortArray<GeometryInstanceSurfaceDataCache *, SortByReverseDepthAndPriority> sorter;
			sorter.sort(elements.ptr(), elements.size());
		}

		_FORCE_INLINE_ void add_element(GeometryInstanceSurfaceDataCache *p_element) {
			elements.push_back(p_element);
		}
	};

	RenderList render_list[RENDER_LIST_MAX];

	virtual void _update_shader_quality_settings() override;

	/* Effects */

	RendererRD::TAA *taa = nullptr;
	RendererRD::FSR2Effect *fsr2_effect = nullptr;
	RendererRD::TSR *tsr_effect = nullptr;
	// GodotNext: pt_tsr_async_compute (#193). The RD frame (get_frames_drawn()) whose async queue a
	// TSR viewport last used; later TSR viewports of that frame record as level 0.
	uint64_t tsr_async_frame = UINT64_MAX;
	RendererRD::SSEffects *ss_effects = nullptr;

#ifdef METAL_MFXTEMPORAL_ENABLED
	RendererRD::MFXTemporalEffect *mfx_temporal_effect = nullptr;
#endif
	RendererRD::MotionVectorsStore *motion_vectors_store = nullptr;
	// GodotNext: rr_guides (#205). Created by the first view that writes the guides.
	RendererRD::RRGuides *rr_guides = nullptr;
	// GodotNext: megalights_sampling (#142, plan §21.3 contract M3). Created lazily on first MegaLights view.
	RendererRD::MegaLights *mega_lights = nullptr;

	/* Cluster builder */

	ClusterBuilderSharedDataRD cluster_builder_shared;
	ClusterBuilderRD *current_cluster_builder = nullptr;

	/* SDFGI */
	void _update_sdfgi(RenderDataRD *p_render_data);

	/* Volumetric fog */
	RID shadow_sampler;

	void _update_volumetric_fog(Ref<RenderSceneBuffersRD> p_render_buffers, RID p_environment, const Projection &p_cam_projection, const Transform3D &p_cam_transform, const Transform3D &p_prev_cam_inv_transform, RID p_shadow_atlas, int p_directional_light_count, bool p_use_directional_shadows, int p_positional_light_count, int p_voxel_gi_count, const PagedArray<RID> &p_fog_volumes);

	/* Render shadows */

	void _render_shadow_pass(RID p_light, RID p_shadow_atlas, int p_pass, const PagedArray<RenderGeometryInstance *> &p_instances, float p_lod_distance_multiplier = 0, float p_screen_mesh_lod_threshold = 0.0, bool p_open_pass = true, bool p_close_pass = true, bool p_clear_region = true, RenderingServerTypes::RenderInfo *p_render_info = nullptr, const Size2i &p_viewport_size = Size2i(1, 1), const Transform3D &p_main_cam_transform = Transform3D(), int32_t p_nextgeo_shadow_view = -1);
	void _render_shadow_begin();
	void _render_shadow_append(RID p_framebuffer, const PagedArray<RenderGeometryInstance *> &p_instances, const Projection &p_projection, const Transform3D &p_transform, float p_zfar, float p_bias, float p_normal_bias, bool p_reverse_cull_face, bool p_use_dp, bool p_use_dp_flip, bool p_use_pancake, float p_lod_distance_multiplier = 0.0, float p_screen_mesh_lod_threshold = 0.0, const Rect2i &p_rect = Rect2i(), bool p_flip_y = false, bool p_clear_region = true, bool p_begin = true, bool p_end = true, RenderingServerTypes::RenderInfo *p_render_info = nullptr, const Size2i &p_viewport_size = Size2i(1, 1), const Transform3D &p_main_cam_transform = Transform3D(), int32_t p_nextgeo_shadow_view = -1);
	void _render_shadow_process();
	void _render_shadow_end();

	/* Render Scene */
	void _process_ssao(Ref<RenderSceneBuffersRD> p_render_buffers, RID p_environment, const RID *p_normal_buffers, const Projection *p_projections);
	void _process_ssil(Ref<RenderSceneBuffersRD> p_render_buffers, RID p_environment, const RID *p_normal_buffers, const Projection *p_projections, const Transform3D &p_transform);
	void _process_ssr(Ref<RenderSceneBuffersRD> p_render_buffers, RID p_environment, const RID *p_normal_slices, const Projection *p_projections, const Vector3 *p_eye_offsets, const Transform3D &p_transform);
	void _process_sscs(Ref<RenderSceneBuffersRD> p_render_buffers, const Projection *p_projections, const Transform3D &p_transform, const LocalVector<RenderDataRD::ContactShadowLight> &p_contact_shadow_lights, float p_taa_frame_count);
	void _copy_framebuffer_to_ss_effects(Ref<RenderSceneBuffersRD> p_render_buffers, bool p_use_ssil, bool p_use_ssr);
	// GodotNext: nextgi_frame_block
	void _pre_opaque_render(RenderDataRD *p_render_data, bool p_use_ssao, bool p_use_ssil, bool p_use_ssr, bool p_use_sscs, bool p_use_gi, const RID *p_normal_roughness_slices, const RID *p_voxel_gi_buffer_slices, bool p_use_nextgi);
	void _process_sss(Ref<RenderSceneBuffersRD> p_render_buffers, const Projection &p_camera);

	/* Debug */
	void _debug_draw_cluster(Ref<RenderSceneBuffersRD> p_render_buffers);

	// GodotNext: nextgi_alpha_policy (#61). True while the NextGI frame block runs this frame.
	bool nextgi_active = false;

	// GodotNext: vsm_page_marking (#219). Whether VSM marks pages for this view (a mono Forward+ view
	// with render buffers, not a reflection probe), and whether its depth prepass ran.
	bool _vsm_marks_view(const RenderDataRD *p_render_data) const;
	bool vsm_mark_view = false;
	// Marks the pages the view samples and allocates them, once the light buffers and the cluster are built.
	void _vsm_mark_pages(RenderDataRD *p_render_data);

	// GodotNext: vsm_non_nanite (#218, plan §21.3 contract S4, budget V3).
	enum VSMCullMode {
		VSM_CULL_MODE_CLEAR,
		VSM_CULL_MODE_COUNT_BOXES,
		VSM_CULL_MODE_COUNT_INSTANCES,
		VSM_CULL_MODE_SCAN,
		VSM_CULL_MODE_WRITE_BOXES,
		VSM_CULL_MODE_WRITE_INSTANCES,
		VSM_CULL_MODE_FIXUP,
		VSM_CULL_MODE_MAX,
	};
	// The cull state buffer (uints), VSM_CULL_STATE_* in vsm_instance_cull.glsl.
	enum VSMCullState : uint32_t {
		VSM_CULL_STATE_TOTAL_PAIRS,
		VSM_CULL_STATE_DROPPED_PAIRS, // Pairs past the list's capacity.
		VSM_CULL_STATE_SMALL_CULLED,
		VSM_CULL_STATE_SINK,
		VSM_CULL_STATE_REDRAW_MARKS, // Pairs not drawn whose page was marked to be drawn again.
		VSM_CULL_STATE_WRITE_MISMATCH, // Pairs the write pass emitted that its count pass did not, or the reverse.
		VSM_CULL_STATE_DF_FAR_CULLED, // GodotNext: df_shadows (#214). Non-Nanite directional casters dropped beyond distance_field_shadow_start.
		VSM_CULL_STATE_TOTAL_ROUTED, // GodotNext: vsm_non_nanite_page_routing (#318, step 3). Total page-routed draws emitted.
		VSM_CULL_STATE_DROPPED_ROUTED, // Page-routed draws past routed_capacity.
		VSM_CULL_STATE_PARTIAL_PAGES, // GodotNext: vsm_partial_pages (#336). Pages a full list marked partly rendered first.
		VSM_CULL_STATE_WORDS = 10,
	};
	static constexpr uint32_t VSM_CULL_FLAG_CAPTURE = 1u; // A raster check: write each pair's cull box.
	static constexpr uint32_t VSM_CULL_FLAG_PAGE_ROUTING = 2u; // Route casters with >= 3 dirty pages per (map, mip) through one routed draw.
	static constexpr uint32_t VSM_SUB_FLAG_VIEW_FACING = 1u; // The shadow material writes MODELVIEW_MATRIX (billboards).
	// The pair list grows past RendererVirtualShadowMapStorage::raster_pair_capacity() after an overflow, up to this.
	static constexpr uint32_t VSM_PAIR_CAPACITY_MAX = 1u << 22;

	struct VSMBoxCullRecord {
		uint32_t meta0[4] = {};
		uint32_t meta1[4] = {};
		float box_min[4] = {}; // w: directional DF handoff start (>0 drops non-Nanite casters beyond it).
		float box_max[4] = {};
	};
	static_assert(sizeof(VSMBoxCullRecord) == 64, "VSMBoxCullRecord must match vsm_instance_cull.glsl.");

	struct VSMSubCullRecord {
		uint32_t meta0[4] = {};
		uint32_t meta1[4] = {};
		uint32_t meta2[4] = {};
		uint32_t meta3[4] = {}; // GodotNext: vsm_non_nanite_cache (#318). x: batch_sub_begin, y: batch_sub_end, z: 0, w: 0.
		float local_min[4] = {};
		float local_max[4] = {};
		float model_row0[4] = {};
		float model_row1[4] = {};
		float model_row2[4] = {};
		float df_params[4] = {}; // x: directional DF handoff start (>0 drops non-Nanite casters beyond it).
	};
	static_assert(sizeof(VSMSubCullRecord) == 160, "VSMSubCullRecord must match vsm_instance_cull.glsl.");

	struct VSMCullPushConstant {
		uint32_t table_maps = 0;
		uint32_t pool_pages = 0;
		uint32_t group_count = 0;
		uint32_t pair_capacity = 0;
		uint32_t box_record_count = 0;
		uint32_t sub_batch_first = 0;
		float min_caster_texels = 1.0f;
		uint32_t flags = 0; // VSM_CULL_FLAG_*.
		float camera_pos[3] = {}; // Main camera world position for DF far-caster handoff culling (#214).
		uint32_t grid_width = 0; // Physical pool page grid width for dirty-index lookup (#317).
		uint32_t sub_batch_count = 0; // GodotNext: vsm_non_nanite_cache (#318). Sub-records sharing one sub_transforms buffer.
		uint32_t sub_batch_total_instances = 0; // Total sub-instances across this sub-record batch.
		uint32_t routed_capacity = 0; // GodotNext: vsm_non_nanite_page_routing (#318, step 3). Capacity of routed_draws.
		uint32_t pad1 = 0;
	};
	static_assert(sizeof(VSMCullPushConstant) == 64, "VSMCullPushConstant must match vsm_instance_cull.glsl.");
	// GodotNext: d3d12_dispatch_rows (#330). The local size of every vsm_instance_cull.glsl mode but MODE_SCAN.
	static constexpr uint32_t VSM_CULL_GROUP_SIZE = 64;

	// GodotNext: vsm_non_nanite_cache (#318, step 2). One COUNT + WRITE dispatch per unique sub_transforms buffer.
	struct VSMSubBatch {
		RID sub_buf;
		uint32_t first_record = 0;
		uint32_t record_count = 0;
		uint32_t total_instances = 0;
		uint32_t max_buf_bytes = 0;
	};

	struct VSMGroupKey {
		RID pipeline_rd;
		RID vertex_array_rd;
		RID index_array_rd;
		RID xforms_uniform_set;
		RID material_uniform_set;
		uint32_t current_offset = 0;
		uint32_t drawn_count = 0;
		uint32_t ubershader = 0;
		uint32_t cull_mode = 0;
		uint32_t spec0 = 0;
		uint32_t spec1 = 0;
		uint32_t spec2 = 0;

		bool operator==(const VSMGroupKey &p_other) const {
			return pipeline_rd == p_other.pipeline_rd &&
					vertex_array_rd == p_other.vertex_array_rd &&
					index_array_rd == p_other.index_array_rd &&
					xforms_uniform_set == p_other.xforms_uniform_set &&
					material_uniform_set == p_other.material_uniform_set &&
					current_offset == p_other.current_offset &&
					drawn_count == p_other.drawn_count &&
					ubershader == p_other.ubershader &&
					cull_mode == p_other.cull_mode &&
					spec0 == p_other.spec0 &&
					spec1 == p_other.spec1 &&
					spec2 == p_other.spec2;
		}
	};

	struct VSMGroupKeyHasher {
		static _FORCE_INLINE_ uint32_t hash(const VSMGroupKey &p_key) {
			uint32_t h = hash_murmur3_one_64(p_key.pipeline_rd.get_id());
			h = hash_murmur3_one_64(p_key.vertex_array_rd.get_id(), h);
			h = hash_murmur3_one_64(p_key.index_array_rd.get_id(), h);
			h = hash_murmur3_one_64(p_key.xforms_uniform_set.get_id(), h);
			h = hash_murmur3_one_64(p_key.material_uniform_set.get_id(), h);
			h = hash_murmur3_one_32(p_key.current_offset, h);
			h = hash_murmur3_one_32(p_key.drawn_count, h);
			h = hash_murmur3_one_32(p_key.ubershader, h);
			h = hash_murmur3_one_32(p_key.cull_mode, h);
			h = hash_murmur3_one_32(p_key.spec0, h);
			h = hash_murmur3_one_32(p_key.spec1, h);
			h = hash_murmur3_one_32(p_key.spec2, h);
			return hash_fmix32(h);
		}
	};

	// GodotNext: vsm_non_nanite_cache (#318, step 1). Persistent CPU caster/group/record cache keyed on scene stamps.
	struct VSMNonNaniteCache {
		struct CachedSurface {
			GeometryInstanceSurfaceDataCache *surf = nullptr;
			uint32_t element_index = 0;
			uint32_t spline_entry_index = UINT32_MAX;
			bool uses_multimesh = false;
			bool view_facing = false;
			uint32_t group_index[2] = { UINT32_MAX, UINT32_MAX };
			uint32_t box_record_begin = 0;
			uint32_t box_record_count = 0;
			AABB local_aabb;
			LocalVector<uint32_t> sub_record_indices; // Batched sub_records index per light ref (UINT32_MAX if skipped).
		};
		struct CachedCaster {
			GeometryInstanceForwardClustered *inst = nullptr;
			RendererVirtualShadowMapStorage::NonNaniteCasterStamp stamp;
			bool uses_time = false;
			LocalVector<CachedSurface> surfaces;
		};
		bool valid = false;
		bool skip_virtual_for_vsm = false;
		bool skip_prog_for_vsm = false;
		RD::FramebufferFormatID empty_fb_format = RD::INVALID_FORMAT_ID;
		bool has_ubershader_groups = false;
		bool any_uses_time = false;
		uint32_t point_size_skipped = 0;
		LocalVector<CachedCaster> casters;
		HashMap<uint64_t, uint32_t> caster_slot_by_uid;
		LocalVector<SceneState::InstanceData> instance_data;
		LocalVector<SplineDeformEntry> spline_deform_entries;
		LocalVector<VSMGroupKey> groups;
		LocalVector<uint32_t> group_draw_meta;
		HashMap<VSMGroupKey, uint32_t, VSMGroupKeyHasher> group_map;
		LocalVector<VSMBoxCullRecord> box_records;
		LocalVector<VSMSubCullRecord> sub_records;
		LocalVector<RID> sub_record_buffers;
		LocalVector<uint32_t> sub_record_buffer_bytes;
		LocalVector<VSMSubBatch> sub_batches;
		uint64_t cache_rebuilds = 0;
		uint64_t cache_partial_updates = 0;
		uint64_t cache_hits = 0;

		void invalidate() {
			valid = false;
			casters.clear();
			caster_slot_by_uid.clear();
			instance_data.clear();
			spline_deform_entries.clear();
			groups.clear();
			group_draw_meta.clear();
			group_map.clear();
			box_records.clear();
			sub_records.clear();
			sub_record_buffers.clear();
			sub_record_buffer_bytes.clear();
			sub_batches.clear();
			has_ubershader_groups = false;
			any_uses_time = false;
			point_size_skipped = 0;
		}
	};

	struct VSMCasterTelemetry {
		uint64_t object_id = 0;
		uint32_t base_type = 0;
		uint32_t instance_count = 1;
		bool is_skinned = false;
		bool has_mesh_instance = false;
		bool is_multimesh = false;
		bool is_particles = false;
		bool is_dynamic = false;
		bool uses_alpha_scissor = false;
		bool uses_vertex_displacement = false;
		uint32_t dynamic_reasons = 0; // VSMDynamicReason / CacheDynamicReason bits.
		// GodotNext: vsm_caching (#212).
		uint32_t shadow_cache_invalidation = 0;
	};
	// Why a caster renders into the dynamic layer (1) rather than the static one (0).
	// Bits match RendererVirtualShadowMapStorage::CacheDynamicReason (#212).
	enum VSMDynamicReason : uint32_t {
		VSM_DYNAMIC_MOVED = 1u << 0, // Its transform changed in the last 8 frames.
		VSM_DYNAMIC_MESH_INSTANCE = 1u << 1, // Blend shapes or skinning (a mesh instance).
		VSM_DYNAMIC_SKELETON = 1u << 2,
		VSM_DYNAMIC_PARTICLES = 1u << 3,
		VSM_DYNAMIC_MULTIMESH = 1u << 4, // A MultiMesh whose buffer changed recently.
		VSM_DYNAMIC_VERTEX = 1u << 5, // The material writes VERTEX (Godot's world position offset).
		VSM_DYNAMIC_ANIMATED = 1u << 6, // The material animates with TIME (ShaderData::is_animated()).
		VSM_DYNAMIC_MAIN_CAMERA = 1u << 7, // The material reads the main camera (camera-facing billboards).
		VSM_DYNAMIC_VERTEX_TIME = 1u << 8, // The material reads TIME in vertex() (#212).
		VSM_DYNAMIC_DEPTH = 1u << 9, // The material writes DEPTH (#212) or DEPTH_OFFSET (#149).
		VSM_DYNAMIC_MODE_ALWAYS = 1u << 10, // shadow_cache_invalidation == ALWAYS (#212).
	};

	struct VSMRasterCheckCapture {
		bool captured = false;
		bool used_indirect_count = false;
		bool page_routing_enabled = false;
		uint32_t table_maps = 0;
		uint32_t pool_pages = 0;
		uint32_t pair_capacity = 0;
		uint32_t routed_capacity = 0;
		float min_caster_texels = 1.0f;
		Vector3 camera_position;
		uint32_t light_count = 0;
		uint32_t surface_element_count = 0;
		uint32_t atlas_non_virtual_casters = 0;
		uint32_t virtual_skipped = 0;
		uint32_t missing_from_vsm = 0;
		uint32_t vsm_extra_casters = 0;
		uint32_t point_size_skipped = 0;
		uint32_t view_vsm_lights = 0; // Shadowed lights of the view with virtual maps.
		LocalVector<uint64_t> lights_without_casters; // Of those, the ones without a caster list (light instance RID ids).
		uint64_t frame = 0;
		struct Light {
			uint32_t map_first = 0;
			uint32_t map_count = 0;
			uint32_t kind = 0; // RendererVirtualShadowMapStorage::MapKind.
			uint64_t base_light_id = 0; // The light's RID id.
			Transform3D transform; // The light's world transform.
		};
		LocalVector<Light> lights; // The VSM lights with caster lists.
		LocalVector<RendererVirtualShadowMapStorage::MapData> map_data;
		LocalVector<VSMBoxCullRecord> box_records;
		LocalVector<VSMSubCullRecord> sub_records;
		LocalVector<uint32_t> sub_record_snap_index;
		LocalVector<RID> sub_transform_snaps;
		LocalVector<uint32_t> group_draw_meta; // 2 uints per group.
		LocalVector<VSMCasterTelemetry> casters;
		RID dirty_snap;
		RID alloc_state_snap;
		RID map_state_snap;
		RID group_counts_snap;
		RID group_offsets_snap;
		RID indirect_commands_snap;
		RID indirect_counts_snap;
		RID cull_state_snap;
		RID pairs_snap;
		RID pair_texels_snap;
		RID routed_group_counts_snap;
		RID routed_group_offsets_snap;
		RID routed_indirect_commands_snap;
		RID routed_indirect_counts_snap;
		RID routed_draws_snap;
		RID page_table_snap; // After the cull: the pages that a full pair list marked to be drawn again.
		uint32_t page_table_maps = 0;
		RID pool_snap;
	};

	VsmInstanceCullShaderRD vsm_cull_shader;
	RID vsm_cull_version;
	RID vsm_cull_pipelines[VSM_CULL_MODE_MAX];
	bool vsm_cull_ready = false;
	bool vsm_cull_failed = false;
	RID vsm_empty_fb;
	RID vsm_routed_empty_fb; // GodotNext: vsm_non_nanite_page_routing (#318, step 3). VIRTUAL_SIZE x VIRTUAL_SIZE empty FB.
	PagedArray<RenderGeometryInstance *> vsm_cull_instances;

	RID vsm_box_records_buffer;
	uint32_t vsm_box_records_capacity = 0;
	RID vsm_sub_records_buffer;
	uint32_t vsm_sub_records_capacity = 0;
	MultiUmaBuffer<1u> vsm_instance_data_buffer = MultiUmaBuffer<1u>("VSM_NON_NANITE_INSTANCES");
	uint32_t vsm_instance_data_capacity = 0;
	RID vsm_spline_deform_buffer;
	uint32_t vsm_spline_deform_capacity = 0;
	RID vsm_group_draw_meta_buffer;
	RID vsm_group_counts_buffer;
	RID vsm_group_offsets_buffer;
	RID vsm_group_cursors_buffer;
	RID vsm_indirect_commands_buffer;
	RID vsm_indirect_counts_buffer;
	RID vsm_routed_group_counts_buffer;
	RID vsm_routed_group_offsets_buffer;
	RID vsm_routed_group_cursors_buffer;
	RID vsm_routed_indirect_commands_buffer;
	RID vsm_routed_indirect_counts_buffer;
	uint32_t vsm_groups_capacity = 0;
	RID vsm_pairs_buffer;
	uint32_t vsm_pairs_capacity = 0;
	RID vsm_routed_draws_buffer;
	uint32_t vsm_routed_capacity = 0;
	uint32_t vsm_pair_texels_words = 0;
	RID vsm_cull_state_buffer;
	uint64_t vsm_next_caster_uid = 1;
	VSMNonNaniteCache vsm_non_nanite_cache;
	// Word 0: #277 sink; per-page [1 + 2p, 2 + 2p]; routed [1 + 2*(pair_cap+r), 2 + 2*(pair_cap+r)];
	// routed per-dirty-page-layer fragments [1 + 2*(pair_cap+routed_cap) + 2*d + layer].
	RID vsm_pair_texels_buffer;
	RID vsm_pair_boxes_buffer; // Cull boxes while a raster check captures (two vec4 per pair + per routed draw).
	uint32_t vsm_pair_boxes_capacity = 0;
	VSMRasterCheckCapture vsm_raster_check;
	// The page entries a capture's full pair list marked, and its frame: the next frame's capture checks that
	// they were drawn again.
	HashSet<uint32_t> vsm_check_marked_entries;
	uint64_t vsm_check_marked_frame = 0;

	// Pair list overflow (read back a frame or more late): the list grows, and the pages are drawn again.
	uint32_t vsm_pair_capacity_floor = 0;
	uint32_t vsm_pair_capacity_override = 0; // GODOT_DEV_VSM_PAIR_CAPACITY (builds with DEBUG_ENABLED).
	bool vsm_pair_capacity_env_read = false;
	uint32_t vsm_mask_max_groups_override = 0; // GODOT_DEV_VSM_MASK_MAX_GROUPS (builds with DEBUG_ENABLED).
	bool vsm_mask_max_groups_env_read = false;
	bool vsm_cull_state_pending = false;
	bool vsm_overflow_warned = false;
	bool vsm_overflow_cap_warned = false;
	uint32_t vsm_last_pair_capacity = 0;
	uint64_t vsm_overflow_frames = 0;
	uint64_t vsm_dropped_pairs_total = 0;
	uint64_t vsm_total_routed_last = 0;
	uint64_t vsm_dropped_routed_total = 0;
	uint64_t vsm_redraw_marks_total = 0;
	uint64_t vsm_partial_pages_total = 0; // GodotNext: vsm_partial_pages (#336).
	uint64_t vsm_write_mismatch_total = 0;
	uint64_t vsm_df_far_culled_total = 0;
	uint32_t vsm_df_far_culled_last = 0;
	static void _vsm_cull_state_received(const Vector<uint8_t> &p_data);

	bool _ensure_vsm_cull_shader();
	bool _ensure_vsm_cull_buffers(uint32_t p_box_records, uint32_t p_sub_records, uint32_t p_groups, uint32_t p_instance_elements, uint32_t p_spline_entries, uint32_t p_pair_capacity, uint32_t p_pool_pages, bool p_capture);
	void _free_vsm_raster_check_buffers();
	void _free_vsm_raster_resources();
	RID _setup_vsm_render_pass_uniform_set(const RendererRD::MaterialStorage::Samplers &p_samplers, uint32_t p_uniform_buffer_index);
	void _vsm_raster_non_nanite(RenderDataRD *p_render_data);
	// GodotNext: vsm_nanite (#217, plan §21.3 contract S4).
	void _vsm_raster_nanite(RenderDataRD *p_render_data);
	bool vsm_debug_view_nanite_pairs = false;
	// GodotNext: vsm_settings_debug (#221). Viewport.DEBUG_DRAW_VSM_*. The two flags say whether this
	// _render_scene() call marked pages (its dirty list is in the VSM state) and ran the non-Nanite cull
	// (its pairs are in vsm_pairs_buffer); otherwise the buffers hold an earlier view's data, which the
	// debug draw does not read.
	void _vsm_debug_draw(const RenderDataRD *p_render_data);
	bool vsm_debug_view_marked = false;
	bool vsm_debug_view_pairs = false;
	bool vsm_debug_view_routed = false;
	static void _arm_vsm_raster_check_cb(void *p_userdata);
	static Dictionary _get_vsm_raster_check_cb(void *p_userdata);
	Dictionary get_vsm_raster_check_result();

	// GodotNext: vsm_projection (#222, plan §21.3 contract S6). VSMProjectionParams in
	// scene_forward_clustered_inc.glsl (std430): what the light loop needs to sample the maps of this view.
	struct VSMProjectionParams {
		float footprint[4] = {}; // x, y: a pixel's footprint in meters is view depth * x + y.
		int32_t bias[4] = {}; // x: directional LOD bias, y: local-light LOD bias.
		uint32_t counts[4] = {}; // x: the page table's map count, y: local rays, z: directional rays, w: steps.
		uint32_t misc[4] = {};
	};
	static_assert(sizeof(VSMProjectionParams) == 64, "VSMProjectionParams must match scene_forward_clustered_inc.glsl.");
	// Whether the view being rendered samples virtual shadow maps (set in _render_scene()).
	bool vsm_sample_view = false;
	// GodotNext: vsm_fog_translucency (#215). True when rendering/lights_and_shadows/virtual_shadows/translucent_quality == 0.
	bool vsm_translucent_coarse = true;
	RID vsm_projection_params_buffer;
	RID vsm_projection_blue_noise; // #54's 64 x 64 RG8 blue-noise tile.
	RID vsm_projection_default_pool; // A 1 x 1 R32_UINT array of two layers, bound while VSM is off.
	RID vsm_projection_default_buffer; // Bound for the page table, maps and map state while VSM is off.
	RID vsm_projection_default_miss_buffer; // Separate writable fallback for vsm_coarse_miss while VSM is off (#215).
	void _ensure_vsm_projection_resources();
	void _free_vsm_projection_resources();
	// Fills the params buffer for the view after its pages are marked.
	void _vsm_update_projection(const RenderDataRD *p_render_data);
	// GodotNext: vsm_projection (#319, plan §21.3 contract S6). Tile-classified shadow-mask compute pass.
	struct VSMMaskViewParamsGPU {
		float inv_projection[4][4] = {};
		float view_proj[4][4] = {}; // NextGIView::view_projection(*scene_data) rows 0..3 (world -> clip).
		float cam_to_world[3][4] = {};
		uint32_t screen[4] = {}; // width, height, has_normal_roughness, local_tile_budget.
		uint32_t counts[4] = {}; // work_count, light_count, groups per dispatch row (X), unused.
		float frame_info[4] = {}; // taa_frame_count, unused.
	};
	static_assert(sizeof(VSMMaskViewParamsGPU) == 224, "VSMMaskViewParamsGPU must match VSMMaskViewParams in vsm_shadow_mask.glsl.");
	struct VSMMaskLightGPU {
		uint32_t meta[4] = {}; // type, map_base, vsm_flags, dir_layer_or_tile_base.
		float pos_range[4] = {};
		float dir_size[4] = {};
		float area_a[4] = {};
		float area_b[4] = {};
		uint32_t tile_rect[4] = {}; // min_tx, min_ty, width, height.
	};
	static_assert(sizeof(VSMMaskLightGPU) == 96, "VSMMaskLightGPU must match VSMMaskLight in vsm_shadow_mask.glsl.");
	VsmShadowMaskShaderRD vsm_mask_shader;
	RID vsm_mask_shader_version;
	RID vsm_mask_pipeline;
	bool vsm_mask_shader_ready = false;
	bool vsm_mask_shader_failed = false;
	bool vsm_mask_active = false;
	RID vsm_mask_nearest_sampler;
	RID vsm_mask_default_dir;
	RID vsm_mask_default_local;
	RID vsm_mask_dir_tex;
	Size2i vsm_mask_dir_size;
	uint32_t vsm_mask_dir_layers = 0;
	RID vsm_mask_local_atlas;
	uint32_t vsm_mask_local_atlas_rows = 0;
	RID vsm_mask_view_buffer;
	RID vsm_mask_lights_buffer;
	uint32_t vsm_mask_lights_capacity = 0;
	RID vsm_mask_work_buffer;
	uint32_t vsm_mask_work_capacity = 0;
	RID vsm_mask_tile_lookup;
	uint32_t vsm_mask_tile_lookup_capacity = 0;
	RID vsm_mask_stats_buffer;
	RID vsm_bind_dir_mask;
	RID vsm_bind_local_atlas;
	RID vsm_bind_tile_lookup;
	void _render_vsm_shadow_mask(const RenderDataRD *p_render_data, RID p_normal_roughness);
	// The project setting rendering/lights_and_shadows/virtual_shadows/<p_name>, or p_default.
	static Variant _vsm_setting(const char *p_name, const Variant &p_default);

	// GodotNext: df_shadows (#214, plan §21.3 contract S7, GV-10).
	// Half-resolution R8 distance-field shadow mask pass traced through the PS global SDF and 2 m mesh SDFs.
	struct DFParamsGPU {
		uint32_t sizes[4] = {}; // full_w, full_h, half_w, half_h.
		uint32_t counts[4] = {}; // light_count, max_steps, total_levels, flags (bit 0: normal_roughness, bit 1: detail).
		uint32_t fresh[4] = {}; // coarse-skip mask, stale/climb mask, unused, unused.
		int32_t extra_origins[4][4] = {}; // Levels 6..9 origins (xyz) and status (w).
		float extra_voxel_size[4] = {}; // Levels 6..9 voxel sizes.
		float world_to_view[3][4] = {}; // Camera inverse basis rows.
	};
	static_assert(sizeof(DFParamsGPU) == 176, "DFParamsGPU must match DFParams in df_shadow.glsl.");

	struct DFLightGPU {
		float pos_range[4] = {};
		float dir_radius[4] = {};
		float handoff_spot[4] = {};
		uint32_t meta[4] = {};
	};
	static_assert(sizeof(DFLightGPU) == 64, "DFLightGPU must match DFLight in df_shadow.glsl.");

	DfShadowShaderRD df_shader;
	RID df_shader_version;
	RID df_pipeline;
	bool df_shader_ready = false;
	bool df_shader_failed = false;
	RID df_params_buffer;
	RID df_lights_buffer;
	RID df_default_mask;
	RID df_default_guide;
	RID df_nearest_sampler;
	NextGISWRTTrace *df_swrt_trace = nullptr;
	bool df_shadows_view = false;
	RID df_bind_mask;
	RID df_bind_guide;

	void _ensure_df_default_textures();
	bool _ensure_df_resources();
	void _free_df_resources();
	bool _df_view_has_lights(const RenderDataRD *p_render_data) const;
	void _render_df_shadows(RenderDataRD *p_render_data, RID p_normal_roughness, bool p_use_nextgi);

	// GodotNext: rt_shadows (#141, plan §21.3 contract M9). Standalone HWRT tile-sparse ray-traced shadows.
	bool rt_shadows_view = false;
	RID rt_bind_mask;
	RID rt_bind_lookup;
	RID rt_bind_hit_dist;
	RID rt_default_mask;
	RID rt_default_lookup;
	RID rt_default_hit_dist;

	void _ensure_rt_shadow_default_resources();
	void _free_rt_shadow_default_resources();
	bool _rt_view_has_lights(const RenderDataRD *p_render_data) const;

protected:
	/* setup */

	virtual RID _render_buffers_get_normal_texture(Ref<RenderSceneBuffersRD> p_render_buffers) override;
	virtual RID _render_buffers_get_velocity_texture(Ref<RenderSceneBuffersRD> p_render_buffers) override;

	virtual void environment_set_ssao_quality(RSE::EnvironmentSSAOQuality p_quality, bool p_half_size, float p_adaptive_target, int p_blur_passes, float p_fadeout_from, float p_fadeout_to) override;
	virtual void environment_set_ssil_quality(RSE::EnvironmentSSILQuality p_quality, bool p_half_size, float p_adaptive_target, int p_blur_passes, float p_fadeout_from, float p_fadeout_to) override;
	virtual void environment_set_ssr_half_size(bool p_half_size) override;
	virtual void environment_set_ssr_roughness_quality(RSE::EnvironmentSSRRoughnessQuality p_quality) override;

	virtual void sub_surface_scattering_set_quality(RSE::SubSurfaceScatteringQuality p_quality) override;
	virtual void sub_surface_scattering_set_scale(float p_scale, float p_depth_scale) override;

	/* Rendering */

	virtual void _render_scene(RenderDataRD *p_render_data, const Color &p_default_bg_color) override;
	virtual void _render_buffers_debug_draw(const RenderDataRD *p_render_data) override;

	virtual uint32_t _render_nextgi_card_batch(const NextGICardCapture *p_cards, uint32_t p_count, RID p_framebuffer) override;
	virtual void _render_material(const Transform3D &p_cam_transform, const Projection &p_cam_projection, bool p_cam_orthogonal, const PagedArray<RenderGeometryInstance *> &p_instances, RID p_framebuffer, const Rect2i &p_region, float p_exposure_normalization) override;
	virtual void _render_uv2(const PagedArray<RenderGeometryInstance *> &p_instances, RID p_framebuffer, const Rect2i &p_region) override;
	virtual void _render_sdfgi(Ref<RenderSceneBuffersRD> p_render_buffers, const Vector3i &p_from, const Vector3i &p_size, const AABB &p_bounds, const PagedArray<RenderGeometryInstance *> &p_instances, const RID &p_albedo_texture, const RID &p_emission_texture, const RID &p_emission_aniso_texture, const RID &p_geom_facing_texture, float p_exposure_normalization) override;
	virtual void _render_particle_collider_heightfield(RID p_fb, const Transform3D &p_cam_transform, const Projection &p_cam_projection, const PagedArray<RenderGeometryInstance *> &p_instances) override;

public:
	static RenderForwardClustered *get_singleton() { return singleton; }

	ClusterBuilderSharedDataRD *get_cluster_builder_shared() { return &cluster_builder_shared; }
	RendererRD::SSEffects *get_ss_effects() { return ss_effects; }

	/* callback from updating our lighting UBOs, used to populate cluster builder */
	virtual void setup_added_reflection_probe(const Transform3D &p_transform, const Vector3 &p_half_size) override;
	virtual void setup_added_light(const RSE::LightType p_type, const Transform3D &p_transform, float p_radius, float p_spot_aperture, const Vector2 &p_area_size, uint32_t p_per_type_index = 0, float p_barn_door_angle_deg = 90.0f, float p_barn_door_length = 0.2f, float p_intensity = 1.0f, bool p_megalights_handled = false) override;
	virtual void setup_added_decal(const Transform3D &p_transform, const Vector3 &p_half_size) override;

	virtual void base_uniforms_changed() override;

	/* SDFGI UPDATE */

	virtual void sdfgi_update(const Ref<RenderSceneBuffers> &p_render_buffers, RID p_environment, const Vector3 &p_world_position) override;
	virtual int sdfgi_get_pending_region_count(const Ref<RenderSceneBuffers> &p_render_buffers) const override;
	virtual AABB sdfgi_get_pending_region_bounds(const Ref<RenderSceneBuffers> &p_render_buffers, int p_region) const override;
	virtual uint32_t sdfgi_get_pending_region_cascade(const Ref<RenderSceneBuffers> &p_render_buffers, int p_region) const override;
	RID sdfgi_get_ubo() const { return gi.sdfgi_ubo; }

	/* GEOMETRY INSTANCE */

	virtual RenderGeometryInstance *geometry_instance_create(RID p_base) override;
	virtual void geometry_instance_free(RenderGeometryInstance *p_geometry_instance) override;
	virtual Dictionary geometry_instance_get_nextgeo_debug_stats(RenderGeometryInstance *p_geometry_instance) const override;

	virtual uint32_t geometry_instance_get_pair_mask() override;

	/* PIPELINES */

	virtual void mesh_generate_pipelines(RID p_mesh, bool p_background_compilation) override;
	virtual uint32_t get_pipeline_compilations(RSE::PipelineSource p_source) override;

	/* SHADER LIBRARY */

	virtual void enable_features(BitField<FeatureBits> p_feature_bits) override;
	virtual String get_name() const override;

	virtual bool free(RID p_rid) override;

	virtual void update() override;

	// GodotNext: vsm_non_nanite (#218)
	virtual bool is_vsm_active() const override;
	// GodotNext: vsm_projection (#222).
	virtual bool vsm_view_samples(const Ref<RenderSceneBuffers> &p_render_buffers, bool p_reflection_probe, uint32_t p_view_count) override;
	virtual bool vsm_light_skips_atlas(RID p_light_instance, RID p_environment) const override;
	virtual bool vsm_raster_check_armed() const override;
	// GodotNext: df_shadows (#214).
	virtual bool df_view_samples(const Ref<RenderSceneBuffers> &p_render_buffers, bool p_reflection_probe, uint32_t p_view_count) override;
	virtual bool df_light_skips_atlas(RID p_light_instance, RID p_environment) const override;
	// GodotNext: rt_shadows (#141).
	virtual bool rt_view_samples(const Ref<RenderSceneBuffers> &p_render_buffers, bool p_reflection_probe, uint32_t p_view_count) override;
	virtual bool rt_light_skips_atlas(RID p_light_instance, RID p_environment, const Ref<RenderSceneBuffers> &p_render_buffers) const override;
	virtual bool rt_light_in_overflow_fallback(RID p_light_instance, const Ref<RenderSceneBuffers> &p_render_buffers) const override;

	RenderForwardClustered();
	~RenderForwardClustered();
};
} // namespace RendererSceneRenderImplementation

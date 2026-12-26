/**************************************************************************/
/*  material_storage.h                                                    */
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

#include "core/templates/local_vector.h"
#include "core/templates/rid_owner.h"
#include "core/templates/self_list.h"
#include "servers/rendering/renderer_rd/pipeline_cache_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/texture_storage.h"
#include "servers/rendering/rendering_server_types.h"
#include "servers/rendering/shader_compiler.h"
#include "servers/rendering/shader_language.h"
#include "servers/rendering/storage/material_storage.h"
#include "servers/rendering/storage/utilities.h"

struct Projection;

namespace RendererRD {

class MaterialStorage : public RendererMaterialStorage {
public:
	enum ShaderType {
		SHADER_TYPE_2D,
		SHADER_TYPE_3D,
		SHADER_TYPE_PARTICLES,
		SHADER_TYPE_SKY,
		SHADER_TYPE_FOG,
		SHADER_TYPE_TEXTURE_BLIT,
		SHADER_TYPE_LIGHT_FUNCTION,
		SHADER_TYPE_MAX
	};

	struct ShaderData {
		enum BlendMode {
			BLEND_MODE_MIX,
			BLEND_MODE_ADD,
			BLEND_MODE_SUB,
			BLEND_MODE_MUL,
			BLEND_MODE_ALPHA_TO_COVERAGE,
			BLEND_MODE_PREMULTIPLIED_ALPHA,
			BLEND_MODE_DISABLED
		};

		String path;
		HashMap<StringName, ShaderLanguage::ShaderNode::Uniform> uniforms;
		HashMap<StringName, HashMap<int, RID>> default_texture_params;

		virtual void set_path_hint(const String &p_hint);
		virtual void set_default_texture_parameter(const StringName &p_name, RID p_texture, int p_index);
		virtual Variant get_default_parameter(const StringName &p_parameter) const;
		virtual void get_shader_uniform_list(List<PropertyInfo> *p_param_list) const;
		virtual void get_instance_param_list(List<RendererMaterialStorage::InstanceShaderParam> *p_param_list) const;
		virtual bool is_parameter_texture(const StringName &p_param) const;

		virtual void set_code(const String &p_Code) = 0;
		virtual bool is_animated() const = 0;
		// GodotNext: nextgi_alpha_policy (#61). How a material participates in the RT scene.
		enum NextGIRTClass {
			NEXTGI_RT_OPAQUE,
			NEXTGI_RT_ALPHA_TESTED,
			NEXTGI_RT_BLENDED,
		};
		virtual NextGIRTClass get_nextgi_rt_class() const { return NEXTGI_RT_OPAQUE; }
		// GodotNext: nextgeo_resolve (#80). Material-level fallback reason (RendererRD::NextGeoFallback).
		virtual uint32_t get_nextgeo_fallback() const { return 0; }
		// GodotNext: nextgeo_raster_bins (#155). RasterFeature bits of the material.
		virtual uint32_t get_raster_features() const { return 0; }
		// GodotNext: nextgeo_rt_native (#156). The vertex code moves the surface: it writes VERTEX,
		// POSITION, MODELVIEW_MATRIX or PROJECTION_MATRIX, or uses skip_vertex_transform.
		virtual bool nextgeo_moves_vertices() const { return false; }
		// GodotNext: nextgeo_vertex_offset (#164). True when the shader writes VERTEX in vertex().
		virtual bool nextgeo_writes_vertex() const { return false; }
		// GodotNext: nextgeo_vertex_offset (#164). Lazily compiled RT proxy vertex-offset compute shader.
		virtual RID get_rt_vertex_offset_shader() { return RID(); }
		// GodotNext: path_tracer (#167). The cull mode the path tracer applies to its camera and bounce rays.
		virtual RSE::CullMode get_cull_mode() const { return RSE::CULL_MODE_BACK; }
		// GodotNext: path_tracer. Diffuse light follows Burley, not Lambert.
		virtual bool uses_diffuse_burley() const { return false; }
		// GodotNext: vsm_caching (#212). RendererVirtualShadowMapStorage::CacheDynamicReason bits.
		virtual uint32_t get_vsm_dynamic_flags() const { return 0; }

		virtual bool casts_shadows() const = 0;
		virtual RenderingServerTypes::ShaderNativeSourceCode get_native_source_code() const = 0;
		virtual Pair<ShaderRD *, RID> get_native_shader_and_version() const = 0;
		// GodotNext: nextgeo_raster_bins (#155). Extra ShaderRD versions owned by the shader (such as its
		// programmable raster bin SW compute and HW VIS64 versions) for the shader baker.
		virtual void get_extra_native_shader_and_versions(LocalVector<Pair<ShaderRD *, RID>> &r_versions) {}

		virtual ~ShaderData() {}

		static RD::PipelineColorBlendState::Attachment blend_mode_to_blend_attachment(BlendMode p_mode);
		static bool blend_mode_uses_blend_alpha(BlendMode p_mode);
	};

	// GodotNext: nextgeo_resolve (#80, plan §6.3). Material-bucket resolve entry.
	struct MaterialBucket {
		RID resolve_pipeline;
		RID uniform_set;
		uint32_t material_feedback_index = UINT32_MAX;
		uint32_t fallback_reason = 0;
	};

	struct MaterialData {
		Vector<RendererRD::TextureStorage::RenderTarget *> render_target_cache;
		void update_uniform_buffer(const HashMap<StringName, ShaderLanguage::ShaderNode::Uniform> &p_uniforms, const uint32_t *p_uniform_offsets, const HashMap<StringName, Variant> &p_parameters, uint8_t *p_buffer, uint32_t p_buffer_size, bool p_use_linear_color);
		void update_textures(const HashMap<StringName, Variant> &p_parameters, const HashMap<StringName, HashMap<int, RID>> &p_default_textures, const Vector<ShaderCompiler::GeneratedCode::Texture> &p_texture_uniforms, RID *p_textures, bool p_use_linear_color, bool p_3d_material);
		void set_as_used();
		RID get_default_texture_id(ShaderLanguage::DataType p_type, ShaderLanguage::ShaderNode::Uniform::Hint p_hint);

		virtual void set_render_priority(int p_priority) = 0;
		virtual void set_next_pass(RID p_pass) = 0;
		// GodotNext: nextgeo_displacement (#150, plan §21.4 N11).
		virtual void set_displacement(float p_magnitude, float p_center) {}
		// GodotNext: nextgeo_vertex_offset (#164, plan §21.4 N5).
		virtual void set_vertex_offset_max(float p_vertex_offset_max) {}
		virtual bool get_rt_vertex_offset_uniforms(Vector<RD::Uniform> &r_uniforms) const { return false; }
		virtual bool update_parameters(const HashMap<StringName, Variant> &p_parameters, bool p_uniform_dirty, bool p_textures_dirty) = 0;
		virtual ~MaterialData();

		//to be used internally by update_parameters, in the most common configuration of material parameters
		bool update_parameters_uniform_set(const HashMap<StringName, Variant> &p_parameters, bool p_uniform_dirty, bool p_textures_dirty, const HashMap<StringName, ShaderLanguage::ShaderNode::Uniform> &p_uniforms, const uint32_t *p_uniform_offsets, const Vector<ShaderCompiler::GeneratedCode::Texture> &p_texture_uniforms, const HashMap<StringName, HashMap<int, RID>> &p_default_texture_params, uint32_t p_ubo_size, RID &r_uniform_set, RID p_shader, uint32_t p_shader_uniform_set, bool p_use_linear_color, bool p_3d_material);
		void free_parameters_uniform_set(RID p_uniform_set);
		// GodotNext: nextgeo_raster_bins (#155), nextgeo_texture_cache_refresh (#305). The uniforms
		// update_parameters_uniform_set() binds (the uniform buffer at binding 0, the textures from
		// binding 1), for a uniform set of another shader that declares the same material layout, such
		// as a NextGeo raster bin's or compute shading bin's. Returns false if any required UBO or
		// texture slot is null or missing from texture_cache.
		bool get_parameter_uniforms(Vector<RD::Uniform> &r_uniforms, const Vector<ShaderCompiler::GeneratedCode::Texture> &p_texture_uniforms, uint32_t p_ubo_size, bool p_use_linear_color) const;
		RID get_self() const { return self; }
		RID material_feedback_rid;
		// GodotNext: nextgi_hit_groups (#130). What update_parameters_uniform_set() last wrote, for the NextGI hit
		// groups' copy of the material.
		const Vector<uint8_t> &get_ubo_data(bool p_use_linear_color) const { return ubo_data[p_use_linear_color]; }
		const Vector<RID> &get_texture_cache() const { return texture_cache; }

	private:
		friend class MaterialStorage;
		// GodotNext: nextgeo_texture_cache_refresh (#305).
		friend class TextureCacheIndex;

		RID self;
		List<RID>::Element *global_buffer_E = nullptr;
		List<RID>::Element *global_texture_E = nullptr;
		uint64_t global_textures_pass = 0;
		HashMap<StringName, uint64_t> used_global_textures;

		//internally by update_parameters_uniform_set
		Vector<uint8_t> ubo_data[2]; // 0: linear buffer; 1: sRGB buffer.
		RID uniform_buffer[2]; // 0: linear buffer; 1: sRGB buffer.
		Vector<RID> texture_cache;
	};

	// GodotNext: nextgeo_texture_cache_refresh (#305). Reverse index from each cached RD texture RID to every
	// MaterialData whose texture_cache currently holds it, so streaming texture swaps (texture_replace_compatible)
	// and texture frees/replacements refresh texture_cache immediately instead of leaving freed RD texture RIDs
	// for #155 raster bins, #158 shading bins and #130 material hit groups.
	class TextureCacheIndex {
		HashMap<RID, HashSet<MaterialData *>> materials_by_texture;

	public:
		void register_material(MaterialData *p_material, const Vector<RID> &p_textures);
		void unregister_material(MaterialData *p_material, const Vector<RID> &p_textures);
		void set_material_textures(MaterialData *p_material, const Vector<RID> &p_textures);
		uint32_t replace_texture(RID p_old_rd_texture, RID p_new_rd_texture, LocalVector<MaterialData *> *r_affected = nullptr);
		uint32_t get_tracked_texture_count() const { return materials_by_texture.size(); }
		uint32_t get_material_count_for_texture(RID p_rd_texture) const {
			const HashSet<MaterialData *> *set = materials_by_texture.getptr(p_rd_texture);
			return set != nullptr ? set->size() : 0u;
		}
		void clear() { materials_by_texture.clear(); }
	};

	struct Samplers {
		RID rids[RSE::CANVAS_ITEM_TEXTURE_FILTER_MAX][RSE::CANVAS_ITEM_TEXTURE_REPEAT_MAX];
		float mipmap_bias = 0.0f;
		bool use_nearest_mipmap_filter = false;
		int anisotropic_filtering_level = 2;

		_FORCE_INLINE_ RID get_sampler(RSE::CanvasItemTextureFilter p_filter, RSE::CanvasItemTextureRepeat p_repeat) const {
			return rids[p_filter][p_repeat];
		}

		template <typename Collection>
		void append_uniforms(Collection &p_uniforms, int p_first_index) const;
		bool is_valid() const;
		bool is_null() const;
	};

	/* Texture Blit Shader */

	struct TexBlitShaderData : public ShaderData {
		bool valid;
		RID version;

		PipelineCacheRD pipelines[4];
		Vector<ShaderCompiler::GeneratedCode::Texture> texture_uniforms;

		Vector<uint32_t> ubo_offsets;
		uint32_t ubo_size;

		String code;

		BlendMode blend_mode;

		virtual void set_code(const String &p_Code);
		virtual bool is_animated() const;
		virtual bool casts_shadows() const;
		virtual RenderingServerTypes::ShaderNativeSourceCode get_native_source_code() const;
		virtual Pair<ShaderRD *, RID> get_native_shader_and_version() const;

		TexBlitShaderData();
		virtual ~TexBlitShaderData();
	};

	ShaderData *_create_tex_blit_shader_func();
	static MaterialStorage::ShaderData *_create_tex_blit_shader_funcs() {
		return get_singleton()->_create_tex_blit_shader_func();
	}

	struct TexBlitMaterialData : public MaterialData {
		TexBlitShaderData *shader_data = nullptr;
		RID uniform_set;
		bool uniform_set_updated;

		virtual void set_render_priority(int p_priority) {}
		virtual void set_next_pass(RID p_pass) {}
		virtual bool update_parameters(const HashMap<StringName, Variant> &p_parameters, bool p_uniform_dirty, bool p_textures_dirty);
		virtual ~TexBlitMaterialData();
	};

	MaterialData *_create_tex_blit_material_func(ShaderData *p_shader);
	static MaterialStorage::MaterialData *_create_tex_blit_material_funcs(MaterialStorage::ShaderData *p_shader) {
		return get_singleton()->_create_tex_blit_material_func(static_cast<TexBlitShaderData *>(p_shader));
	}

private:
	static MaterialStorage *singleton;

	/* Samplers */

	Samplers default_samplers;

	/* Buffers */

	RID quad_index_buffer;
	RID quad_index_array;

	/* GLOBAL SHADER UNIFORM API */

	struct GlobalShaderUniforms {
		enum {
			BUFFER_DIRTY_REGION_SIZE = 1024
		};
		struct Variable {
			HashSet<RID> texture_materials; // materials using this

			RSE::GlobalShaderParameterType type;
			Variant value;
			Variant override;
			int32_t buffer_index; //for vectors
			int32_t buffer_elements; //for vectors
		};

		HashMap<StringName, Variable> variables;

		struct Value {
			float x;
			float y;
			float z;
			float w;
		};

		struct ValueInt {
			int32_t x;
			int32_t y;
			int32_t z;
			int32_t w;
		};

		struct ValueUInt {
			uint32_t x;
			uint32_t y;
			uint32_t z;
			uint32_t w;
		};

		struct ValueUsage {
			uint32_t elements = 0;
		};

		List<RID> materials_using_buffer;
		List<RID> materials_using_texture;

		RID buffer;
		Value *buffer_values = nullptr;
		ValueUsage *buffer_usage = nullptr;
		bool *buffer_dirty_regions = nullptr;
		uint32_t buffer_dirty_region_count = 0;

		uint32_t buffer_size;

		bool must_update_texture_materials = false;
		bool must_update_buffer_materials = false;

		HashMap<RID, int32_t> instance_buffer_pos;
	} global_shader_uniforms;

	int32_t _global_shader_uniform_allocate(uint32_t p_elements);
	void _global_shader_uniform_store_in_buffer(int32_t p_index, RSE::GlobalShaderParameterType p_type, const Variant &p_value);
	void _global_shader_uniform_mark_buffer_dirty(int32_t p_index, int32_t p_elements);

	/* SHADER API */

	struct Material;

	struct Shader {
		Mutex *mutex = nullptr;
		ShaderData *data = nullptr;
		String code;
		String path_hint;
		ShaderType type;
		HashMap<StringName, HashMap<int, RID>> default_texture_parameter;
		HashSet<Material *> owners;
		bool embedded = false;
	};

	typedef ShaderData *(*ShaderDataRequestFunction)();
	ShaderDataRequestFunction shader_data_request_func[SHADER_TYPE_MAX];

	mutable RID_Owner<Shader, true> shader_owner;
	HashSet<RID> embedded_set;
	Mutex embedded_set_mutex;
	Shader *get_shader(RID p_rid) { return shader_owner.get_or_null(p_rid); }

	/* MATERIAL API */

	typedef MaterialData *(*MaterialDataRequestFunction)(ShaderData *);

	struct Material {
		RID self;
		MaterialData *data = nullptr;
		Shader *shader = nullptr;
		//shortcut to shader data and type
		ShaderType shader_type = SHADER_TYPE_MAX;
		uint32_t shader_id = 0;
		bool uniform_dirty = false;
		bool texture_dirty = false;
		HashMap<StringName, Variant> params;
		int32_t priority = 0;
		RID next_pass;
		// GodotNext: nextgeo_displacement (#150, plan §21.4 N11).
		float displacement_magnitude = 0.0f;
		float displacement_center = 0.5f;
		// GodotNext: nextgeo_vertex_offset (#164, plan §21.4 N5). -1.0 = inherit project default.
		float vertex_offset_max = -1.0f;
		SelfList<Material> update_element;
		// GodotNext: path_tracer (#167). The material_change_serial of its last change (an update, a shader).
		uint64_t change_serial = 0;

		Dependency dependency;

		Material() :
				update_element(this) {}
	};

	MaterialDataRequestFunction material_data_request_func[SHADER_TYPE_MAX];
	mutable RID_Owner<Material, true> material_owner;
	Material *get_material(RID p_rid) { return material_owner.get_or_null(p_rid); }

	SelfList<Material>::List material_update_list;
	Mutex material_update_list_mutex;
	// GodotNext: nextgeo_texture_cache_refresh (#305). Reverse index of RD textures stored in MaterialData::texture_cache.
	TextureCacheIndex texture_cache_index;
	// GodotNext: path_tracer (#167). Counts material changes; each change stamps its material. The global serial
	// counts value changes of the global shader parameters in the uniform buffer.
	uint64_t material_change_serial = 0;
	uint64_t global_shader_uniform_serial = 0;

	static void _material_uniform_set_erased(void *p_material);

public:
	static MaterialStorage *get_singleton();

	MaterialStorage();
	virtual ~MaterialStorage();

	bool free(RID p_rid);

	/* Helpers */

	static _FORCE_INLINE_ void store_transform(const Transform3D &p_mtx, float *p_array) {
		p_array[0] = p_mtx.basis.rows[0][0];
		p_array[1] = p_mtx.basis.rows[1][0];
		p_array[2] = p_mtx.basis.rows[2][0];
		p_array[3] = 0;
		p_array[4] = p_mtx.basis.rows[0][1];
		p_array[5] = p_mtx.basis.rows[1][1];
		p_array[6] = p_mtx.basis.rows[2][1];
		p_array[7] = 0;
		p_array[8] = p_mtx.basis.rows[0][2];
		p_array[9] = p_mtx.basis.rows[1][2];
		p_array[10] = p_mtx.basis.rows[2][2];
		p_array[11] = 0;
		p_array[12] = p_mtx.origin.x;
		p_array[13] = p_mtx.origin.y;
		p_array[14] = p_mtx.origin.z;
		p_array[15] = 1;
	}

	static _FORCE_INLINE_ void store_basis_3x4(const Basis &p_mtx, float *p_array) {
		p_array[0] = p_mtx.rows[0][0];
		p_array[1] = p_mtx.rows[1][0];
		p_array[2] = p_mtx.rows[2][0];
		p_array[3] = 0;
		p_array[4] = p_mtx.rows[0][1];
		p_array[5] = p_mtx.rows[1][1];
		p_array[6] = p_mtx.rows[2][1];
		p_array[7] = 0;
		p_array[8] = p_mtx.rows[0][2];
		p_array[9] = p_mtx.rows[1][2];
		p_array[10] = p_mtx.rows[2][2];
		p_array[11] = 0;
	}

	static _FORCE_INLINE_ void store_transform_3x3(const Basis &p_mtx, float *p_array) {
		p_array[0] = p_mtx.rows[0][0];
		p_array[1] = p_mtx.rows[1][0];
		p_array[2] = p_mtx.rows[2][0];
		p_array[3] = 0;
		p_array[4] = p_mtx.rows[0][1];
		p_array[5] = p_mtx.rows[1][1];
		p_array[6] = p_mtx.rows[2][1];
		p_array[7] = 0;
		p_array[8] = p_mtx.rows[0][2];
		p_array[9] = p_mtx.rows[1][2];
		p_array[10] = p_mtx.rows[2][2];
		p_array[11] = 0;
	}

	static _FORCE_INLINE_ void store_transform_transposed_3x4(const Transform3D &p_mtx, float *p_array) {
		p_array[0] = p_mtx.basis.rows[0][0];
		p_array[1] = p_mtx.basis.rows[0][1];
		p_array[2] = p_mtx.basis.rows[0][2];
		p_array[3] = p_mtx.origin.x;
		p_array[4] = p_mtx.basis.rows[1][0];
		p_array[5] = p_mtx.basis.rows[1][1];
		p_array[6] = p_mtx.basis.rows[1][2];
		p_array[7] = p_mtx.origin.y;
		p_array[8] = p_mtx.basis.rows[2][0];
		p_array[9] = p_mtx.basis.rows[2][1];
		p_array[10] = p_mtx.basis.rows[2][2];
		p_array[11] = p_mtx.origin.z;
	}

	static _FORCE_INLINE_ void store_camera(const Projection &p_mtx, float *p_array) {
		for (int i = 0; i < 4; i++) {
			for (int j = 0; j < 4; j++) {
				p_array[i * 4 + j] = p_mtx.columns[i][j];
			}
		}
	}

	static _FORCE_INLINE_ void store_soft_shadow_kernel(const float *p_kernel, float *p_array) {
		for (int i = 0; i < 128; i++) {
			p_array[i] = p_kernel[i];
		}
	}

	// http://andrewthall.org/papers/df64_qf128.pdf
#ifdef REAL_T_IS_DOUBLE
	static _FORCE_INLINE_ void split_double(double a, float *a_hi, float *a_lo) {
		const double SPLITTER = (1 << 29) + 1;
		double t = a * SPLITTER;
		double t_hi = t - (t - a);
		double t_lo = a - t_hi;
		*a_hi = (float)t_hi;
		*a_lo = (float)t_lo;
	}
#endif

	/* Samplers */

	Samplers samplers_rd_allocate(float p_mipmap_bias = 0.0f, RSE::ViewportAnisotropicFiltering anisotropic_filtering_level = RSE::ViewportAnisotropicFiltering::VIEWPORT_ANISOTROPY_4X) const;
	void samplers_rd_free(Samplers &p_samplers) const;

	_FORCE_INLINE_ RID sampler_rd_get_default(RSE::CanvasItemTextureFilter p_filter, RSE::CanvasItemTextureRepeat p_repeat) {
		return default_samplers.get_sampler(p_filter, p_repeat);
	}

	_FORCE_INLINE_ const Samplers &samplers_rd_get_default() const {
		return default_samplers;
	}

	/* Buffers */

	RID get_quad_index_array() { return quad_index_array; }

	/* GLOBAL SHADER UNIFORM API */

	void _update_global_shader_uniforms();

	virtual void global_shader_parameter_add(const StringName &p_name, RSE::GlobalShaderParameterType p_type, const Variant &p_value) override;
	virtual void global_shader_parameter_remove(const StringName &p_name) override;
	virtual Vector<StringName> global_shader_parameter_get_list() const override;

	virtual void global_shader_parameter_set(const StringName &p_name, const Variant &p_value) override;
	virtual void global_shader_parameter_set_override(const StringName &p_name, const Variant &p_value) override;
	virtual Variant global_shader_parameter_get(const StringName &p_name) const override;
	virtual RSE::GlobalShaderParameterType global_shader_parameter_get_type(const StringName &p_name) const override;
	RSE::GlobalShaderParameterType global_shader_parameter_get_type_internal(const StringName &p_name) const;

	virtual void global_shader_parameters_load_settings(bool p_load_textures = true) override;
	virtual void global_shader_parameters_clear() override;

	virtual int32_t global_shader_parameters_instance_allocate(RID p_instance) override;
	virtual void global_shader_parameters_instance_free(RID p_instance) override;
	virtual void global_shader_parameters_instance_update(RID p_instance, int p_index, const Variant &p_value, int p_flags_count = 0) override;

	RID global_shader_uniforms_get_storage_buffer() const;

	/* SHADER API */

	bool owns_shader(RID p_rid) { return shader_owner.owns(p_rid); }

	virtual RID shader_allocate() override;
	virtual void shader_initialize(RID p_shader, bool p_embedded = true) override;
	virtual void shader_free(RID p_rid) override;

	virtual void shader_set_code(RID p_shader, const String &p_code) override;
	virtual void shader_set_path_hint(RID p_shader, const String &p_path) override;
	virtual String shader_get_code(RID p_shader) const override;
	virtual void get_shader_parameter_list(RID p_shader, List<PropertyInfo> *p_param_list) const override;

	virtual void shader_set_default_texture_parameter(RID p_shader, const StringName &p_name, RID p_texture, int p_index) override;
	virtual RID shader_get_default_texture_parameter(RID p_shader, const StringName &p_name, int p_index) const override;
	virtual Variant shader_get_parameter_default(RID p_shader, const StringName &p_param) const override;
	void shader_set_data_request_function(ShaderType p_shader_type, ShaderDataRequestFunction p_function);
	ShaderData *shader_get_data(RID p_shader) const;

	virtual RenderingServerTypes::ShaderNativeSourceCode shader_get_native_source_code(RID p_shader) const override;
	virtual void shader_embedded_set_lock() override;
	virtual const HashSet<RID> &shader_embedded_set_get() const override;
	virtual void shader_embedded_set_unlock() override;

	/* MATERIAL API */

	bool owns_material(RID p_rid) { return material_owner.owns(p_rid); }

	void _material_queue_update(Material *material, bool p_uniform, bool p_texture);
	// GodotNext: nextgeo_shading_bins (#158), nextgeo_texture_cache_refresh (#305). Queues p_material's texture
	// update when a consumer sees a stale/cleared cached RD texture before update_dirty_resources() runs.
	void material_queue_texture_update(RID p_material);
	// GodotNext: nextgeo_texture_cache_refresh (#305). Refreshes every MaterialData::texture_cache entry pointing
	// at p_old_rd_texture to p_new_rd_texture (or clears it when p_new_rd_texture is null) after TextureStorage
	// swaps or frees an RD texture, optionally queueing a full material texture update.
	void texture_rd_replaced(RID p_old_rd_texture, RID p_new_rd_texture, bool p_queue_material_update = false);
	void _update_queued_materials();

	virtual RID material_allocate() override;
	virtual void material_initialize(RID p_material) override;
	virtual void material_free(RID p_rid) override;

	virtual void material_set_shader(RID p_material, RID p_shader) override;
	ShaderData *material_get_shader_data(RID p_material);

	virtual void material_set_param(RID p_material, const StringName &p_param, const Variant &p_value) override;
	virtual Variant material_get_param(RID p_material, const StringName &p_param) const override;
	// GodotNext: whether the material's shader has this parameter. A material keeps the values of parameters it does
	// not use, such as a StandardMaterial3D's emission color while its emission is off.
	bool material_uses_param(RID p_material, const StringName &p_param) const;
	// GodotNext: nextgi_alpha_policy (#61).
	ShaderData::NextGIRTClass material_get_nextgi_rt_class(RID p_material);
	// GodotNext: path_tracer (#167). The serial of a material's last change (parameters, textures, its shader; 0 for
	// none or an unknown material), whether its code reads the global shader parameter buffer, and the serial of
	// that buffer's values, so the path tracer restarts its history only for the materials it traces.
	uint64_t material_get_change_serial(RID p_material) const;
	uint64_t get_material_change_serial() const { return material_change_serial; }
	bool material_uses_global_shader_uniforms(RID p_material) const;
	uint64_t get_global_shader_uniform_serial() const { return global_shader_uniform_serial; }

	virtual void material_set_next_pass(RID p_material, RID p_next_material) override;
	virtual void material_set_render_priority(RID p_material, int priority) override;
	// GodotNext: nextgeo_displacement (#150, plan §21.4 N11).
	virtual void material_set_displacement(RID p_material, float p_magnitude, float p_center) override;
	virtual float material_get_displacement_magnitude(RID p_material) const override;
	virtual float material_get_displacement_center(RID p_material) const override;
	// GodotNext: nextgeo_vertex_offset (#164, plan §21.4 N5).
	virtual void material_set_vertex_offset_max(RID p_material, float p_vertex_offset_max) override;
	virtual float material_get_vertex_offset_max(RID p_material) const override;
	virtual float material_get_effective_vertex_offset_max(RID p_material, float p_project_default) const override;
	MaterialData *material_get_material_data(RID p_material);

	virtual bool material_is_animated(RID p_material) override;
	// GodotNext: vsm_caching (#212).
	virtual uint32_t material_get_vsm_dynamic_flags(RID p_material) const override;
	virtual bool material_casts_shadows(RID p_material) override;
	virtual RSE::CullMode material_get_cull_mode(RID p_material) const override;

	virtual void material_get_instance_shader_parameters(RID p_material, List<InstanceShaderParam> *r_parameters) override;

	virtual void material_update_dependency(RID p_material, DependencyTracker *p_instance) override;

	void material_set_data_request_function(ShaderType p_shader_type, MaterialDataRequestFunction p_function);
	MaterialDataRequestFunction material_get_data_request_function(ShaderType p_shader_type);

	_FORCE_INLINE_ uint32_t material_get_shader_id(RID p_material) {
		Material *material = material_owner.get_or_null(p_material);
		return material->shader_id;
	}

	_FORCE_INLINE_ MaterialData *material_get_data(RID p_material, ShaderType p_shader_type) {
		Material *material = material_owner.get_or_null(p_material);
		if (!material || material->shader_type != p_shader_type) {
			return nullptr;
		} else {
			return material->data;
		}
	}

	_FORCE_INLINE_ uint32_t num_materials() const {
		return material_owner.get_rid_count();
	}
};

} // namespace RendererRD

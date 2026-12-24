/**************************************************************************/
/*  mesh_storage.h                                                        */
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
// GodotNext: nextgi_rt_arena
#include "core/math/mesh_sdf_builder.h"
#include "core/object/worker_thread_pool.h"
#include "core/templates/hash_set.h"
#include "core/templates/safe_refcount.h"
#include "servers/rendering/renderer_compositor.h"
#include "servers/rendering/renderer_rd/environment/next_gi_rt_scene.h"
#include "servers/rendering/renderer_rd/environment/next_gi_sdf.h"
#include "servers/rendering/renderer_rd/shaders/skeleton.glsl.gen.h"
#include "servers/rendering/rendering_server_globals.h"
#include "servers/rendering/storage/mesh_storage.h"
#include "servers/rendering/storage/utilities.h"

namespace RendererRD {

class MeshStorage : public RendererMeshStorage {
public:
	enum DefaultRDBuffer {
		DEFAULT_RD_BUFFER_VERTEX,
		DEFAULT_RD_BUFFER_NORMAL,
		DEFAULT_RD_BUFFER_TANGENT,
		DEFAULT_RD_BUFFER_COLOR,
		DEFAULT_RD_BUFFER_TEX_UV,
		DEFAULT_RD_BUFFER_TEX_UV2,
		DEFAULT_RD_BUFFER_CUSTOM0,
		DEFAULT_RD_BUFFER_CUSTOM1,
		DEFAULT_RD_BUFFER_CUSTOM2,
		DEFAULT_RD_BUFFER_CUSTOM3,
		DEFAULT_RD_BUFFER_BONES,
		DEFAULT_RD_BUFFER_WEIGHTS,
		DEFAULT_RD_BUFFER_MAX,
	};

	enum IndirectMultiMesh : uint32_t {
		INDIRECT_MULTIMESH_COMMAND_STRIDE = 5
	};

	// GodotNext: nextgi_rt_arena
	// One BLAS part of a mesh (plan D13): whole surfaces first, split at the 128k triangle cap.
	struct NextGIRTPart {
		RID blas;
		bool is_proxy = false;
		bool compacted = false;
		uint32_t chunk = UINT32_MAX;
		uint32_t allocation_offset = 0;
		uint32_t allocation_size = 0;
		// GodotNext: nextgi_nextgeo_alpha_shadows (#303). Optional #130 attribute stream allocated on demand
		// for alpha-tested VGD RT proxy parts (never allocated for opaque NextGeo proxies).
		uint32_t attr_chunk = UINT32_MAX;
		uint32_t attr_offset = 0;
		uint32_t attr_size = 0;
		uint32_t proxy_vertex_offset = UINT32_MAX;
		uint32_t proxy_vertex_count = 0;
		uint32_t proxy_index_offset = 0;
		uint32_t proxy_index_count = 0;
		uint64_t uncompacted_bytes = 0;
		uint32_t first_surface = 0;
		uint32_t surface_count = 0;
		uint32_t triangle_count = 0;
		LocalVector<NextGIRTPartGeometry> geometries;
		// GodotNext: p6f_nv_rt (#90). Optional 2-state opacity micromaps and backing index buffers owned by this BLAS part.
		LocalVector<RID> opacity_micromaps;
		LocalVector<RID> opacity_micromap_buffers;
		uint64_t omm_bytes = 0;
	};

	// GodotNext: nextgeo_rt_native (#156). See mesh_nextgi_set_virtual_geometry_changed_callback().
	typedef void (*NextGIVirtualGeometryChanged)(void *p_userdata, RID p_mesh);

	struct NextGIRTSurfaceInfo {
		bool eligible = false;
		uint32_t chunk = UINT32_MAX;
		uint32_t vertex_offset = 0; // Bytes in the chunk.
		uint32_t vertex_count = 0;
		uint32_t index_offset = 0;
		uint32_t index_count = 0;
		float eps = 0.0f;
		RID material;
		// GodotNext: nextgi_hit_groups (#130). UINT32_MAX without an attribute stream.
		uint32_t attribute_chunk = UINT32_MAX;
		uint32_t attribute_offset = 0;
	};

private:
	static MeshStorage *singleton;

	RID default_rd_storage_buffer;
	RID default_rt_arena_buffer;

	/* Mesh */

	RID mesh_default_rd_buffers[DEFAULT_RD_BUFFER_MAX];

	struct MeshInstance;

	struct Mesh {
		struct Surface {
			RSE::PrimitiveType primitive = RSE::PRIMITIVE_POINTS;
			uint64_t format = 0;

			uint32_t vertex_count = 0;
			RID vertex_buffer;
			uint32_t vertex_buffer_size = 0;

			RID attribute_buffer;
			uint32_t attribute_buffer_size = 0;

			RID skin_buffer;
			uint32_t skin_buffer_size = 0;

			// A different pipeline needs to be allocated
			// depending on the inputs available in the
			// material.
			// There are never that many geometry/material
			// combinations, so a simple array is the most
			// cache-efficient structure.

			struct Version {
				uint64_t input_mask = 0;
				uint32_t current_buffer = 0;
				uint32_t previous_buffer = 0;
				bool input_motion_vectors = false;
				bool point_size_emulated = false;
				RD::VertexFormatID vertex_format = 0;
				RID vertex_array;
			};

			SpinLock version_lock; //needed to access versions
			Version *versions = nullptr; //allocated on demand
			uint32_t version_count = 0;

			RID index_buffer;
			uint32_t index_buffer_size = 0;
			RID index_array;
			uint32_t index_count = 0;

			struct LOD {
				float edge_length = 0.0;
				uint32_t index_count = 0;
				RID index_buffer;
				uint32_t index_buffer_size = 0;
				RID index_array;
			};

			LOD *lods = nullptr;
			uint32_t lod_count = 0;

			AABB aabb;

			Vector<AABB> bone_aabbs;

			// Transform used in runtime bone AABBs compute.
			// As bone AABBs are saved in Mesh space, but bones animation is in Skeleton space.
			Transform3D mesh_to_skeleton_xform;

			Vector4 uv_scale;

			RID blend_shape_buffer;
			uint32_t blend_shape_buffer_size = 0;

			RID material;

			uint32_t render_index = 0;
			uint64_t render_pass = 0;

			uint32_t multimesh_render_index = 0;
			uint64_t multimesh_render_pass = 0;

			uint32_t particles_render_index = 0;
			uint64_t particles_render_pass = 0;

			RID uniform_set;

			// GodotNext: nextgi_rt_arena
			uint32_t rt_chunk = UINT32_MAX;
			uint32_t rt_vertex_offset = 0;
			uint32_t rt_vertex_count = 0;
			uint32_t rt_index_offset = 0;
			uint32_t rt_index_count = 0;
			uint32_t rt_allocation_size = 0;
			float rt_eps = 0.0f;
			float rt_edge_length = 0.0f; // 0 = base indices.
			bool rt_eligible = false;
			// GodotNext: nextgi_skinned_alpha_shadows (#302). True when the surface uses per-instance
			// posed slots (#59) instead of the static arena, so it still gets a #130 attribute stream.
			bool rt_skinned = false;
			// CPU copies, kept until mesh_nextgi_release_cpu_geometry() (the SRC card work).
			Vector<float> rt_cpu_positions;
			Vector<uint32_t> rt_cpu_indices;
			// GodotNext: nextgi_hit_groups (#130). The hit attribute stream of an arena surface, while a consumer
			// needs it: NEXTGI_HIT_ATTRIBUTE_STRIDE bytes per vertex in the arena, and the CPU copy that region
			// updates patch.
			uint32_t rt_attr_chunk = UINT32_MAX;
			uint32_t rt_attr_offset = 0;
			uint32_t rt_attr_size = 0;
			Vector<uint8_t> rt_attr_cpu;
		};

		uint32_t blend_shape_count = 0;
		RSE::BlendShapeMode blend_shape_mode = RSE::BLEND_SHAPE_MODE_NORMALIZED;

		Surface **surfaces = nullptr;
		uint32_t surface_count = 0;

		bool has_bone_weights = false;

		AABB aabb;
		AABB custom_aabb;
		uint64_t skeleton_aabb_version = 0;
		RID skeleton_aabb_rid;

		Vector<RID> material_cache;

		List<MeshInstance *> instances;

		RID shadow_mesh;
		HashSet<Mesh *> shadow_owners;

		String path;

		Dependency dependency;

		// GodotNext: nextgi_rt_arena
		LocalVector<NextGIRTPart> nextgi_parts;
		// GodotNext: nextgi_shadow_policy (#145). Parts of the surfaces whose material keeps them out of nextgi_parts
		// (alpha-tested or blended, #61): only shadow rays trace them. They read the surfaces' arena ranges.
		LocalVector<NextGIRTPart> nextgi_shadow_parts;
		bool nextgi_blas_dirty = false;
		bool nextgi_proxy_uploaded = false;
		// The GI proxy parts need streams for full diffuse hits or an alpha-tested instance override.
		bool nextgi_proxy_attributes_requested = false;
		bool nextgi_skip_rt_arena = false;
		uint64_t nextgi_proxy_generation = 0;
		uint32_t nextgi_proxy_alpha_excluded = 0;
		// Newest frame is index 0. Four consecutive frames make the mesh dynamic (line 1a refit).
		uint32_t nextgi_rt_update_frames[4] = { UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX };
		bool nextgi_rt_dynamic = false;
		bool nextgi_rt_allows_update = false;
		// GodotNext: path_tracer (#167). Counts in-place updates of the surfaces' vertex, attribute or skin data.
		uint64_t content_serial = 0;

		// GodotNext: nextgeo_exclusive_dispatch (#79). Lazy coarse/RT proxy meshes for auxiliary and debug views.
		RID virtual_proxy_mesh;
		LocalVector<int32_t> virtual_proxy_surface_map;
		bool virtual_proxy_built = false;
		uint64_t virtual_proxy_generation = 0;
		RID virtual_rt_proxy_mesh;
		LocalVector<int32_t> virtual_rt_proxy_surface_map;
		bool virtual_rt_proxy_built = false;
		uint64_t virtual_rt_proxy_generation = 0;
	};

	mutable RID_Owner<Mesh, true> mesh_owner;

	/* Mesh Instance API */

	struct MeshInstance {
		Mesh *mesh = nullptr;
		RID skeleton;
		struct Surface {
			RID vertex_buffer[2];
			RID uniform_set[2];
			// GodotNext: nextgi_skinned_actors (#59). Per-instance posed slot (UINT32_MAX = none):
			// posed xyz float vertices followed by the coarsest-LOD indices, so a hit reads both
			// from this one chunk (NextGISurfaceRecord stays 16 bytes, plan §6.3).
			uint32_t rt_arena_chunk = UINT32_MAX;
			uint32_t rt_arena_bind_offset = 0; // Bind-pose vertices (D6 card lookup).
			uint32_t rt_arena_offset = 0; // Posed vertices (the skinner writes here).
			uint32_t rt_arena_index_offset = 0;
			uint32_t rt_arena_vertex_count = 0;
			uint32_t rt_arena_index_count = 0;
			uint32_t rt_arena_size = 0;
			RID rt_arena_uniform_set;
			uint32_t current_buffer = 0;
			uint32_t previous_buffer = 0;
			uint64_t last_change = 0;

			Mesh::Surface::Version *versions = nullptr; //allocated on demand
			uint32_t version_count = 0;
		};
		LocalVector<Surface> surfaces;
		LocalVector<float> blend_weights;

		RID blend_weights_buffer;
		List<MeshInstance *>::Element *I = nullptr; //used to erase itself
		uint64_t skeleton_version = 0;
		// GodotNext: path_tracer (#167). Counts the skinning passes that wrote a posed RT-arena slot.
		uint64_t rt_pose_serial = 0;
		bool dirty = false;
		bool weights_dirty = false;
		SelfList<MeshInstance> weight_update_list;
		SelfList<MeshInstance> array_update_list;
		Transform2D canvas_item_transform_2d;
		MeshInstance() :
				weight_update_list(this), array_update_list(this) {}
	};

	RD::VertexFormatID _mesh_surface_generate_vertex_format(uint64_t p_surface_format, uint64_t p_input_mask, bool p_instanced_surface, bool p_input_motion_vectors, bool p_point_size_emulated, uint32_t &r_position_stride);
	void _mesh_surface_generate_version_for_input_mask(Mesh::Surface::Version &v, Mesh::Surface *s, uint64_t p_input_mask, bool p_input_motion_vectors, bool p_point_size_emulated, MeshInstance::Surface *mis = nullptr, uint32_t p_current_buffer = 0, uint32_t p_previous_buffer = 0);
	void _mesh_surface_clear(Mesh *p_mesh, int p_surface);
	void _mesh_clear_virtual_proxies(Mesh *p_mesh);

	// GodotNext: nextgi_rt_arena
	bool nextgi_rt_enabled = false;
	// GodotNext: ps_swrt_trace (#186, #188). CPU copies without the arena on a device without ray
	// query, and the device's ray query after debug/deny_ray_query.
	bool nextgi_cpu_geometry_enabled = false;
	bool nextgi_has_ray_query = false;
	bool nextgi_hwrt_tier_active = false;
	float nextgi_rt_max_error = 0.02f;
	NextGIArenaAllocator nextgi_rt_allocator;
	// GodotNext: nextgeo_rt_native (#156)
	NextGIVirtualGeometryChanged nextgi_vg_changed_callback = nullptr;
	void *nextgi_vg_changed_userdata = nullptr;
	// GodotNext: ps_mesh_sdf_atlas (#185).
	NextGISDFAtlas sdf_atlas;
	struct SDFJob {
		RID mesh;
		Vector<Face3> faces;
		MeshSDFSettings settings;
		Ref<MeshDistanceField> result;
		SafeFlag done;
	};
	struct SDFJobState {
		SDFJob *job = nullptr;
		WorkerThreadPool::TaskID task = WorkerThreadPool::INVALID_TASK_ID;
	};
	LocalVector<SDFJobState> sdf_jobs;
	HashSet<RID> sdf_pending;
	HashSet<RID> sdf_baked;
	bool sdf_runtime_generate = true;
	bool sdf_keep_when_hwrt = true;
	static void _sdf_build_task(void *p_userdata);
	void _poll_sdf_jobs();
	struct NextGIRTChunk {
		RID buffer;
		uint64_t device_address = 0;
	};
	LocalVector<NextGIRTChunk> nextgi_rt_chunks;
	RID nextgi_rt_chunk_address_buffer;
	RID nextgi_rt_chunk_table;
	RID nextgi_rt_chunk_header;

	void _mesh_nextgi_rt_add_surface(RID p_mesh_rid, uint32_t p_surface_index, Mesh *p_mesh, Mesh::Surface *p_surface, const RenderingServerTypes::SurfaceData &p_surface_data);
	// GodotNext: nextgi_hit_groups (#130). The hit attribute stream of arena surfaces.
	bool nextgi_hit_attributes_enabled = false;
	uint64_t nextgi_hit_attribute_bytes = 0;
	void _mesh_nextgi_hit_add_attributes(Mesh::Surface *p_surface, const RenderingServerTypes::SurfaceData &p_surface_data);
	void _mesh_nextgi_hit_free_attributes(Mesh::Surface *p_surface);
	void _mesh_nextgi_hit_patch_attributes(Mesh::Surface *p_surface, bool p_attribute_region, uint32_t p_offset, const Vector<uint8_t> &p_data);
	// Lazy #130 attribute streams for VGD proxy parts.
	void _mesh_nextgi_ensure_proxy_attributes(RID p_mesh_rid, Mesh *p_mesh);
	void _mesh_nextgi_free_part_attributes(NextGIRTPart &r_part);
	void _mesh_nextgi_free_proxy_attributes(Mesh *p_mesh);
	void _mesh_nextgi_rt_clear_parts(Mesh *p_mesh);
	void _mesh_nextgi_release_empty_chunks();
	RID _mesh_nextgi_rt_ensure_chunk(uint32_t p_chunk);
	void _mesh_nextgi_rt_rebuild_chunk_address_buffer();
	void _mesh_nextgi_rt_clear_chunk_table();

	void _mesh_instance_clear(MeshInstance *mi);
	void _mesh_instance_add_surface(MeshInstance *mi, Mesh *mesh, uint32_t p_surface);
	void _mesh_instance_add_surface_buffer(MeshInstance *mi, Mesh *mesh, MeshInstance::Surface *s, uint32_t p_surface, uint32_t p_buffer_index);
	void _mesh_instance_remove_surface(MeshInstance *mi, int p_surface);

	mutable RID_Owner<MeshInstance> mesh_instance_owner;

	SelfList<MeshInstance>::List dirty_mesh_instance_weights;
	SelfList<MeshInstance>::List dirty_mesh_instance_arrays;

	/* MultiMesh */

	struct MultiMesh {
		RID mesh;
		int instances = 0;
		RSE::MultimeshTransformFormat xform_format = RSE::MULTIMESH_TRANSFORM_3D;
		bool uses_colors = false;
		bool uses_custom_data = false;
		int visible_instances = -1;
		AABB aabb;
		AABB custom_aabb;
		float max_element_scale = MULTIMESH_SCALE_UNKNOWN; // GodotNext: vsm_caching (#212). Updated with aabb.
		bool aabb_dirty = false;
		bool buffer_set = false;
		bool indirect = false;
		bool motion_vectors_enabled = false;
		uint32_t motion_vectors_current_offset = 0;
		uint32_t motion_vectors_previous_offset = 0;
		uint64_t motion_vectors_last_change = -1;
		// GodotNext: nextgi_rt_multimesh. Changed on each of the last 8 frames means the MultiMesh is dynamic.
		uint64_t rt_last_change_frame = 0;
		uint8_t rt_change_streak = 0;
		// GodotNext: nextgeo_foliage_instancing (#151). Monotonic serial bumped when GPU buffer or visibility changes.
		uint64_t nextgeo_dirty_serial = 1;
		uint32_t stride_cache = 0;
		uint32_t color_offset_cache = 0;
		uint32_t custom_data_offset_cache = 0;

		Vector<float> data_cache; //used if individual setting is used
		bool *data_cache_dirty_regions = nullptr;
		uint32_t data_cache_dirty_region_count = 0;
		bool *previous_data_cache_dirty_regions = nullptr;
		uint32_t previous_data_cache_dirty_region_count = 0;

		RID buffer; //storage buffer
		RID uniform_set_3d;
		RID uniform_set_2d;
		RID command_buffer; //used if indirect setting is used

		bool dirty = false;
		MultiMesh *dirty_list = nullptr;

		RendererMeshStorage::MultiMeshInterpolator interpolator;

		Dependency dependency;
	};

	mutable RID_Owner<MultiMesh, true> multimesh_owner;

	MultiMesh *multimesh_dirty_list = nullptr;

	_FORCE_INLINE_ void _multimesh_make_local(MultiMesh *multimesh) const;
	_FORCE_INLINE_ void _multimesh_enable_motion_vectors(MultiMesh *multimesh);
	_FORCE_INLINE_ void _multimesh_update_motion_vectors_data_cache(MultiMesh *multimesh);
	_FORCE_INLINE_ bool _multimesh_uses_motion_vectors(MultiMesh *multimesh);
	_FORCE_INLINE_ void _multimesh_mark_dirty(MultiMesh *multimesh, int p_index, bool p_aabb);
	void _multimesh_note_rt_change(MultiMesh *multimesh);
	_FORCE_INLINE_ void _multimesh_mark_all_dirty(MultiMesh *multimesh, bool p_data, bool p_aabb);
	_FORCE_INLINE_ void _multimesh_re_create_aabb(MultiMesh *multimesh, const float *p_data, int p_instances);
	_FORCE_INLINE_ void _multimesh_create_indirect_command_buffer(MultiMesh *multimesh);

	/* Skeleton */

	struct SkeletonShader {
		struct PushConstant {
			uint32_t has_normal;
			uint32_t has_tangent;
			uint32_t has_skeleton;
			uint32_t has_blend_shape;

			uint32_t vertex_count;
			uint32_t vertex_stride;
			uint32_t skin_stride;
			uint32_t skin_weight_offset;

			uint32_t blend_shape_count;
			uint32_t normalized_blend_shapes;
			uint32_t normal_tangent_stride;
			uint32_t rt_arena_offset;
			float skeleton_transform_x[2];
			float skeleton_transform_y[2];

			float skeleton_transform_offset[2];
			float inverse_transform_x[2];

			float inverse_transform_y[2];
			float inverse_transform_offset[2];
		};

		enum {
			UNIFORM_SET_INSTANCE = 0,
			UNIFORM_SET_SURFACE = 1,
			UNIFORM_SET_SKELETON = 2,
			UNIFORM_SET_RT_ARENA = 3,
		};
		enum {
			SHADER_MODE_2D,
			SHADER_MODE_3D,
			SHADER_MODE_MAX
		};

		SkeletonShaderRD shader;
		RID version;
		RID version_shader[SHADER_MODE_MAX];
		RID pipeline[SHADER_MODE_MAX];
		// GodotNext: nextgi_skinned_actors (#59). Variant that also writes the posed slot.
		RID pipeline_rt[SHADER_MODE_MAX];

		RID default_skeleton_uniform_set;
	} skeleton_shader;

	struct Skeleton {
		RID self;
		bool use_2d = false;
		int size = 0;
		LocalVector<float> data;
		RID buffer;

		bool dirty = false;
		Skeleton *dirty_list = nullptr;
		Transform2D base_transform_2d;

		RID uniform_set_3d;
		RID uniform_set_mi;

		uint64_t version = 1;

		Dependency dependency;
	};

	mutable RID_Owner<Skeleton, true> skeleton_owner;

	_FORCE_INLINE_ void _skeleton_make_dirty(Skeleton *skeleton);

	Skeleton *skeleton_dirty_list = nullptr;

	enum AttributeLocation {
		ATTRIBUTE_LOCATION_PREV_VERTEX = 12,
		ATTRIBUTE_LOCATION_PREV_NORMAL = 13,
		ATTRIBUTE_LOCATION_PREV_TANGENT = 14
	};

public:
	static MeshStorage *get_singleton();

	MeshStorage();
	virtual ~MeshStorage();

	bool free(RID p_rid);

	RID get_default_rd_storage_buffer() const { return default_rd_storage_buffer; }

	/* MESH API */

	bool owns_mesh(RID p_rid) { return mesh_owner.owns(p_rid); }

	virtual RID mesh_allocate() override;
	virtual void mesh_initialize(RID p_mesh) override;
	virtual void mesh_free(RID p_rid) override;
	virtual void mesh_set_distance_field(RID p_mesh, const Ref<MeshDistanceField> &p_field) override;
	virtual void mesh_update_sdf() override;

	virtual void mesh_set_blend_shape_count(RID p_mesh, int p_blend_shape_count) override;

	/// Return stride
	virtual void mesh_add_surface(RID p_mesh, const RenderingServerTypes::SurfaceData &p_surface) override;

	virtual int mesh_get_blend_shape_count(RID p_mesh) const override;

	virtual void mesh_set_blend_shape_mode(RID p_mesh, RSE::BlendShapeMode p_mode) override;
	virtual RSE::BlendShapeMode mesh_get_blend_shape_mode(RID p_mesh) const override;

	virtual void mesh_surface_update_vertex_region(RID p_mesh, int p_surface, int p_offset, const Vector<uint8_t> &p_data) override;
	virtual void mesh_surface_update_attribute_region(RID p_mesh, int p_surface, int p_offset, const Vector<uint8_t> &p_data) override;
	virtual void mesh_surface_update_skin_region(RID p_mesh, int p_surface, int p_offset, const Vector<uint8_t> &p_data) override;
	virtual void mesh_surface_update_index_region(RID p_mesh, int p_surface, int p_offset, const Vector<uint8_t> &p_data) override;

	virtual void mesh_surface_set_material(RID p_mesh, int p_surface, RID p_material) override;
	virtual RID mesh_surface_get_material(RID p_mesh, int p_surface) const override;

	virtual RenderingServerTypes::SurfaceData mesh_get_surface(RID p_mesh, int p_surface) const override;

	virtual RID mesh_surface_get_vertex_buffer_rd_rid(RID p_mesh, int p_surface) const override;
	virtual RID mesh_surface_get_attribute_buffer_rd_rid(RID p_mesh, int p_surface) const override;
	virtual RID mesh_surface_get_skin_buffer_rd_rid(RID p_mesh, int p_surface) const override;
	virtual RID mesh_surface_get_index_buffer_rd_rid(RID p_mesh, int p_surface) const override;

	virtual int mesh_get_surface_count(RID p_mesh) const override;

	virtual void mesh_set_custom_aabb(RID p_mesh, const AABB &p_aabb) override;
	virtual AABB mesh_get_custom_aabb(RID p_mesh) const override;

	virtual AABB mesh_get_aabb(RID p_mesh, RID p_skeleton = RID()) override;
	virtual void mesh_set_shadow_mesh(RID p_mesh, RID p_shadow_mesh) override;

	virtual void mesh_set_path(RID p_mesh, const String &p_path) override;
	virtual String mesh_get_path(RID p_mesh) const override;

	virtual void mesh_clear(RID p_mesh) override;
	virtual void mesh_surface_remove(RID p_mesh, int p_surface) override;

	// GodotNext: nextgi_rt_arena
	struct NextGIRTStats {
		uint64_t blas_bytes_compacted = 0;
		uint64_t blas_bytes_uncompacted = 0;
		uint64_t rt_arena_bytes = 0;
		uint64_t proxy_blas_bytes_compacted = 0;
		uint64_t proxy_blas_bytes_uncompacted = 0;
		uint64_t proxy_triangles = 0;
		uint32_t proxy_blas_parts = 0;
		// GodotNext: nextgi_hit_groups (#130). Arena bytes of the hit attribute streams (part of rt_arena_bytes).
		uint64_t rt_attribute_bytes = 0;
		uint32_t rt_attribute_surfaces = 0;
	};
	bool mesh_nextgi_rt_is_enabled() const { return nextgi_rt_enabled; }
	// GodotNext: ps_swrt_trace (#186, #188). The CPU copies of mesh triangles are kept (the SRC
	// card work and runtime mesh SDFs), with or without the RT arena.
	bool mesh_nextgi_cpu_geometry_is_enabled() const { return nextgi_cpu_geometry_enabled; }
	void mesh_nextgi_set_hwrt_active(bool p_active);
	bool mesh_nextgi_is_hwrt_active() const { return nextgi_hwrt_tier_active; }
	void mesh_nextgi_set_skip_rt_arena(RID p_mesh, bool p_skip);
	void mesh_nextgi_sync_vgd_proxy(RID p_mesh);
	uint32_t mesh_nextgi_get_proxy_alpha_excluded(RID p_mesh) const;
	NextGIRTStats mesh_nextgi_get_rt_stats() const;
	// GodotNext: nextgi_rt_arena. Adds one GI or shadow part to r_stats; p_current_bytes is the size of its BLAS now (0
	// without one). A compacted part counts its current size in the compacted bytes, a shadow part included.
	static void nextgi_rt_stats_add_part(NextGIRTStats &r_stats, const NextGIRTPart &p_part, uint64_t p_current_bytes, bool p_shadow_part);
	virtual void mesh_on_virtual_geometry_changed(RID p_mesh) override;
	uint32_t mesh_nextgi_rt_get_chunk_count() const { return nextgi_rt_chunks.size(); }
	RID mesh_nextgi_rt_get_chunk_buffer(uint32_t p_chunk) const;
	static String mesh_nextgi_rt_chunk_defines();
	RID mesh_nextgi_rt_get_chunk_set(RID p_shader, uint32_t p_set = 1);
	RID mesh_nextgi_rt_get_chunk_address_buffer() const { return nextgi_rt_chunk_address_buffer; }
	uint64_t mesh_nextgi_rt_get_chunk_device_address(uint32_t p_chunk) const;
	bool mesh_nextgi_rt_get_surface_info(RID p_mesh, uint32_t p_surface, NextGIRTSurfaceInfo &r_info) const;
	bool mesh_nextgi_rt_is_blas_dirty(RID p_mesh) const;
	void mesh_nextgi_rt_set_blas_dirty(RID p_mesh, bool p_dirty);
	void mesh_nextgi_rt_note_vertex_update(RID p_mesh);
	// GodotNext: path_tracer (#167). What changes a traced shape or its hit attributes without a new BLAS layout:
	// in-place region updates of a mesh, and the skinning passes of a mesh instance (0 for an unknown RID).
	uint64_t mesh_get_content_serial(RID p_mesh) const;
	uint64_t mesh_instance_get_rt_pose_serial(RID p_mesh_instance) const;
	bool mesh_nextgi_rt_is_dynamic(RID p_mesh) const;
	void mesh_nextgi_rt_set_allows_update(RID p_mesh, bool p_allows);
	bool mesh_nextgi_rt_allows_update(RID p_mesh) const;
	LocalVector<NextGIRTPart> *mesh_nextgi_rt_get_parts(RID p_mesh);
	// GodotNext: nextgi_shadow_policy (#145). Cleared with the parts.
	LocalVector<NextGIRTPart> *mesh_nextgi_rt_get_shadow_parts(RID p_mesh);
	void mesh_nextgi_rt_clear_parts(RID p_mesh);
	// GodotNext: nextgeo_rt_native (#156). RT-arena ranges of native Nanite RT parts, outside any
	// mesh's parts. An allocation is invalid when the arena is off or a chunk cannot be created.
	NextGIArenaAllocator::Allocation mesh_nextgi_rt_arena_allocate(uint32_t p_size);
	void mesh_nextgi_rt_arena_free(const NextGIArenaAllocator::Allocation &p_allocation);
	// The owner of those parts hears when a mesh's virtual geometry changes or its last instance
	// leaves (mesh_on_virtual_geometry_changed), so it frees them with the mesh's proxy.
	void mesh_nextgi_set_virtual_geometry_changed_callback(NextGIVirtualGeometryChanged p_callback, void *p_userdata);
	void *mesh_nextgi_get_virtual_geometry_changed_userdata() const { return nextgi_vg_changed_userdata; }
	void mesh_nextgi_release_cpu_geometry(RID p_mesh);
	// GodotNext: nextgi_hit_groups (#130). Allocates the hit attribute stream of every arena surface (reading
	// back the vertex and attribute buffers of surfaces added before) or frees every stream. No stream exists
	// while it is off.
	void mesh_nextgi_set_hit_attributes(bool p_enabled);
	bool mesh_nextgi_get_hit_attributes() const { return nextgi_hit_attributes_enabled; }
	// Request the mesh's proxy streams without changing the BLAS or its surface layout.
	void mesh_nextgi_rt_request_proxy_attributes(RID p_mesh);
	// GodotNext: nextgi_skinned_actors (#59). True when a surface is bone-driven, so the mesh has
	// no static BLAS parts and its cards come from the bind-pose CPU copy.
	bool mesh_nextgi_rt_is_skinned(RID p_mesh) const;
	virtual GeometryMemoryReport get_geometry_memory_report() const override;
	// GodotNext: nextgi_src_cards
	// The CPU copies of an RT surface (xyz float triples, uint32 indices) for SRC card clustering.
	// False when the surface is not in the RT arena or its copies were released.
	bool mesh_nextgi_get_cpu_geometry(RID p_mesh, uint32_t p_surface, Vector<float> &r_positions, Vector<uint32_t> &r_indices) const;
	// GodotNext: ps_mesh_sdf_atlas (#185).
	NextGISDFAtlas &get_sdf_atlas() { return sdf_atlas; }
	uint32_t get_sdf_job_count() const { return sdf_jobs.size(); }
	uint32_t get_sdf_pending_count() const { return sdf_pending.size(); }
	// GodotNext: nextgi_skinned_actors (#59). The per-instance posed slot of a skinned surface.
	// The slot covers posed vertices and the coarsest-LOD index copy in one chunk.
	struct NextGIRTSlotInfo {
		uint32_t chunk = UINT32_MAX;
		uint32_t bind_vertex_offset = 0; // Bytes in chunk; the bind-pose copy.
		uint32_t vertex_offset = 0; // Bytes in chunk; the posed copy.
		uint32_t vertex_count = 0;
		uint32_t index_offset = 0; // Bytes in chunk.
		uint32_t index_count = 0;
		// GodotNext: nextgi_skinned_alpha_shadows (#302). The mesh surface's #130 attribute stream
		// (UINT32_MAX when streams are off or unavailable); skinning leaves UVs unchanged.
		uint32_t attribute_chunk = UINT32_MAX;
		uint32_t attribute_offset = 0;
	};
	bool mesh_instance_get_rt_slot(RID p_instance, uint32_t p_surface, NextGIRTSlotInfo &r_slot) const;

	virtual void mesh_debug_usage(List<RenderingServerTypes::MeshInfo> *r_info) override;

	virtual bool mesh_needs_instance(RID p_mesh, bool p_has_skeleton) override;
	virtual void mesh_notify_dependency_changed(RID p_mesh) override {
		Mesh *mesh = mesh_owner.get_or_null(p_mesh);
		if (mesh != nullptr) {
			mesh->dependency.changed_notify(Dependency::DEPENDENCY_CHANGED_MESH);
		}
	}

	_FORCE_INLINE_ const RID *mesh_get_surface_count_and_materials(RID p_mesh, uint32_t &r_surface_count) {
		Mesh *mesh = mesh_owner.get_or_null(p_mesh);
		ERR_FAIL_NULL_V(mesh, nullptr);
		r_surface_count = mesh->surface_count;
		if (r_surface_count == 0) {
			return nullptr;
		}
		if (mesh->material_cache.is_empty()) {
			mesh->material_cache.resize(mesh->surface_count);
			for (uint32_t i = 0; i < r_surface_count; i++) {
				mesh->material_cache.write[i] = mesh->surfaces[i]->material;
			}
		}

		return mesh->material_cache.ptr();
	}

	_FORCE_INLINE_ void *mesh_get_surface(RID p_mesh, uint32_t p_surface_index) {
		Mesh *mesh = mesh_owner.get_or_null(p_mesh);
		ERR_FAIL_NULL_V(mesh, nullptr);
		ERR_FAIL_UNSIGNED_INDEX_V(p_surface_index, mesh->surface_count, nullptr);

		return mesh->surfaces[p_surface_index];
	}

	_FORCE_INLINE_ RID mesh_get_shadow_mesh(RID p_mesh) {
		Mesh *mesh = mesh_owner.get_or_null(p_mesh);
		ERR_FAIL_NULL_V(mesh, RID());

		return mesh->shadow_mesh;
	}

	_FORCE_INLINE_ RSE::PrimitiveType mesh_surface_get_primitive(void *p_surface) {
		Mesh::Surface *surface = reinterpret_cast<Mesh::Surface *>(p_surface);
		return surface->primitive;
	}

	_FORCE_INLINE_ uint32_t mesh_surface_get_vertex_count(void *p_surface) {
		Mesh::Surface *surface = reinterpret_cast<Mesh::Surface *>(p_surface);
		return surface->vertex_count;
	}

	_FORCE_INLINE_ bool mesh_surface_has_lod(void *p_surface) const {
		Mesh::Surface *s = reinterpret_cast<Mesh::Surface *>(p_surface);
		return s->lod_count > 0;
	}

	_FORCE_INLINE_ uint32_t mesh_surface_get_vertices_drawn_count(void *p_surface) const {
		Mesh::Surface *s = reinterpret_cast<Mesh::Surface *>(p_surface);
		return s->index_count ? s->index_count : s->vertex_count;
	}

	_FORCE_INLINE_ AABB mesh_surface_get_aabb(void *p_surface) {
		Mesh::Surface *s = reinterpret_cast<Mesh::Surface *>(p_surface);
		return s->aabb;
	}

	_FORCE_INLINE_ uint64_t mesh_surface_get_format(void *p_surface) {
		Mesh::Surface *s = reinterpret_cast<Mesh::Surface *>(p_surface);
		return s->format;
	}

	_FORCE_INLINE_ Vector4 mesh_surface_get_uv_scale(void *p_surface) {
		Mesh::Surface *s = reinterpret_cast<Mesh::Surface *>(p_surface);
		return s->uv_scale;
	}

	_FORCE_INLINE_ uint32_t mesh_surface_get_lod(void *p_surface, float p_model_scale, float p_distance_threshold, float p_mesh_lod_threshold, uint32_t &r_index_count) const {
		Mesh::Surface *s = reinterpret_cast<Mesh::Surface *>(p_surface);

		int32_t current_lod = -1;
		r_index_count = s->index_count;
		for (uint32_t i = 0; i < s->lod_count; i++) {
			float screen_size = s->lods[i].edge_length * p_model_scale / p_distance_threshold;
			if (screen_size > p_mesh_lod_threshold) {
				break;
			}
			current_lod = i;
		}
		if (current_lod == -1) {
			return 0;
		} else {
			r_index_count = s->lods[current_lod].index_count;
			return current_lod + 1;
		}
	}

	_FORCE_INLINE_ RID mesh_surface_get_index_array(void *p_surface, uint32_t p_lod) const {
		Mesh::Surface *s = reinterpret_cast<Mesh::Surface *>(p_surface);

		if (p_lod == 0) {
			return s->index_array;
		} else {
			return s->lods[p_lod - 1].index_array;
		}
	}

	// GodotNext: vsm_non_nanite (#218). The index (or vertex) count that mesh_surface_get_index_array()'s
	// draw covers at p_lod, for indirect draws whose arguments the GPU writes.
	_FORCE_INLINE_ uint32_t mesh_surface_get_lod_drawn_count(void *p_surface, uint32_t p_lod) const {
		Mesh::Surface *s = reinterpret_cast<Mesh::Surface *>(p_surface);
		if (p_lod == 0) {
			return s->index_count ? s->index_count : s->vertex_count;
		}
		return s->lods[p_lod - 1].index_count;
	}

	_FORCE_INLINE_ void mesh_surface_get_vertex_arrays_and_format(void *p_surface, uint64_t p_input_mask, bool p_input_motion_vectors, bool p_point_size_emulated, RID &r_vertex_array_rd, RD::VertexFormatID &r_vertex_format) {
		Mesh::Surface *s = reinterpret_cast<Mesh::Surface *>(p_surface);

		s->version_lock.lock();

		//there will never be more than, at much, 3 or 4 versions, so iterating is the fastest way

		for (uint32_t i = 0; i < s->version_count; i++) {
			if (s->versions[i].input_mask != p_input_mask || s->versions[i].input_motion_vectors != p_input_motion_vectors || s->versions[i].point_size_emulated != p_point_size_emulated) {
				// Find the version that matches the inputs required.
				continue;
			}

			//we have this version, hooray
			r_vertex_format = s->versions[i].vertex_format;
			r_vertex_array_rd = s->versions[i].vertex_array;
			s->version_lock.unlock();
			return;
		}

		uint32_t version = s->version_count;
		s->version_count++;
		s->versions = (Mesh::Surface::Version *)memrealloc(s->versions, sizeof(Mesh::Surface::Version) * s->version_count);

		_mesh_surface_generate_version_for_input_mask(s->versions[version], s, p_input_mask, p_input_motion_vectors, p_point_size_emulated);

		r_vertex_format = s->versions[version].vertex_format;
		r_vertex_array_rd = s->versions[version].vertex_array;

		s->version_lock.unlock();
	}

	_FORCE_INLINE_ void mesh_instance_surface_get_vertex_arrays_and_format(RID p_mesh_instance, uint64_t p_surface_index, uint64_t p_input_mask, bool p_input_motion_vectors, bool p_point_size_emulated, RID &r_vertex_array_rd, RD::VertexFormatID &r_vertex_format) {
		MeshInstance *mi = mesh_instance_owner.get_or_null(p_mesh_instance);
		ERR_FAIL_NULL(mi);
		Mesh *mesh = mi->mesh;
		ERR_FAIL_UNSIGNED_INDEX(p_surface_index, mesh->surface_count);

		MeshInstance::Surface *mis = &mi->surfaces[p_surface_index];
		Mesh::Surface *s = mesh->surfaces[p_surface_index];
		uint32_t current_buffer = mis->current_buffer;

		// Using the previous buffer is only allowed if the surface was updated this frame and motion vectors are required.
		uint32_t previous_buffer = p_input_motion_vectors && (RSG::rasterizer->get_frame_number() == mis->last_change) ? mis->previous_buffer : current_buffer;

		s->version_lock.lock();

		//there will never be more than, at much, 3 or 4 versions, so iterating is the fastest way

		for (uint32_t i = 0; i < mis->version_count; i++) {
			if (mis->versions[i].input_mask != p_input_mask || mis->versions[i].input_motion_vectors != p_input_motion_vectors) {
				// Find the version that matches the inputs required.
				continue;
			}

			if (mis->versions[i].current_buffer != current_buffer || mis->versions[i].previous_buffer != previous_buffer) {
				// Find the version that corresponds to the correct buffers that should be used.
				continue;
			}

			//we have this version, hooray
			r_vertex_format = mis->versions[i].vertex_format;
			r_vertex_array_rd = mis->versions[i].vertex_array;
			s->version_lock.unlock();
			return;
		}

		uint32_t version = mis->version_count;
		mis->version_count++;
		mis->versions = (Mesh::Surface::Version *)memrealloc(mis->versions, sizeof(Mesh::Surface::Version) * mis->version_count);

		_mesh_surface_generate_version_for_input_mask(mis->versions[version], s, p_input_mask, p_input_motion_vectors, p_point_size_emulated, mis, current_buffer, previous_buffer);

		r_vertex_format = mis->versions[version].vertex_format;
		r_vertex_array_rd = mis->versions[version].vertex_array;

		s->version_lock.unlock();
	}

	_FORCE_INLINE_ RID mesh_get_default_rd_buffer(DefaultRDBuffer p_buffer) {
		ERR_FAIL_INDEX_V(p_buffer, DEFAULT_RD_BUFFER_MAX, RID());
		return mesh_default_rd_buffers[p_buffer];
	}

	_FORCE_INLINE_ uint32_t mesh_surface_get_render_pass_index(RID p_mesh, uint32_t p_surface_index, uint64_t p_render_pass, uint32_t *r_index) {
		Mesh *mesh = mesh_owner.get_or_null(p_mesh);
		Mesh::Surface *s = mesh->surfaces[p_surface_index];

		if (s->render_pass != p_render_pass) {
			(*r_index)++;
			s->render_pass = p_render_pass;
			s->render_index = *r_index;
		}

		return s->render_index;
	}

	_FORCE_INLINE_ uint32_t mesh_surface_get_multimesh_render_pass_index(RID p_mesh, uint32_t p_surface_index, uint64_t p_render_pass, uint32_t *r_index) {
		Mesh *mesh = mesh_owner.get_or_null(p_mesh);
		Mesh::Surface *s = mesh->surfaces[p_surface_index];

		if (s->multimesh_render_pass != p_render_pass) {
			(*r_index)++;
			s->multimesh_render_pass = p_render_pass;
			s->multimesh_render_index = *r_index;
		}

		return s->multimesh_render_index;
	}

	_FORCE_INLINE_ uint32_t mesh_surface_get_particles_render_pass_index(RID p_mesh, uint32_t p_surface_index, uint64_t p_render_pass, uint32_t *r_index) {
		Mesh *mesh = mesh_owner.get_or_null(p_mesh);
		Mesh::Surface *s = mesh->surfaces[p_surface_index];

		if (s->particles_render_pass != p_render_pass) {
			(*r_index)++;
			s->particles_render_pass = p_render_pass;
			s->particles_render_index = *r_index;
		}

		return s->particles_render_index;
	}

	_FORCE_INLINE_ RD::VertexFormatID mesh_surface_get_vertex_format(void *p_surface, uint64_t p_input_mask, bool p_instanced_surface, bool p_input_motion_vectors, bool p_point_size_emulated) {
		Mesh::Surface *s = reinterpret_cast<Mesh::Surface *>(p_surface);
		uint32_t position_stride = 0;
		return _mesh_surface_generate_vertex_format(s->format, p_input_mask, p_instanced_surface, p_input_motion_vectors, p_point_size_emulated, position_stride);
	}

	Dependency *mesh_get_dependency(RID p_mesh) const;

	// GodotNext: nextgeo_exclusive_dispatch (#79). Coarse proxy surface for auxiliary views and RT proxy surface/mesh for NEXTGEO_RT_PROXY.
	void *mesh_get_virtual_proxy_surface(RID p_mesh, uint32_t p_surface);
	void *mesh_get_virtual_rt_proxy_surface(RID p_mesh, uint32_t p_surface);
	RID mesh_get_virtual_rt_proxy_mesh(RID p_mesh);

	/* MESH INSTANCE API */

	bool owns_mesh_instance(RID p_rid) const { return mesh_instance_owner.owns(p_rid); }

	virtual RID mesh_instance_create(RID p_base) override;
	virtual void mesh_instance_free(RID p_rid) override;
	virtual void mesh_instance_set_skeleton(RID p_mesh_instance, RID p_skeleton) override;
	virtual void mesh_instance_set_blend_shape_weight(RID p_mesh_instance, int p_shape, float p_weight) override;
	virtual void mesh_instance_check_for_update(RID p_mesh_instance) override;
	virtual void mesh_instance_set_canvas_item_transform(RID p_mesh_instance, const Transform2D &p_transform) override;
	virtual void update_mesh_instances() override;

	/* MULTIMESH API */

	bool owns_multimesh(RID p_rid) { return multimesh_owner.owns(p_rid); }

	virtual RID _multimesh_allocate() override;
	virtual void _multimesh_initialize(RID p_multimesh) override;
	virtual void _multimesh_free(RID p_rid) override;

	virtual void _multimesh_allocate_data(RID p_multimesh, int p_instances, RSE::MultimeshTransformFormat p_transform_format, bool p_use_colors = false, bool p_use_custom_data = false, bool p_use_indirect = false) override;
	virtual int _multimesh_get_instance_count(RID p_multimesh) const override;

	virtual void _multimesh_set_mesh(RID p_multimesh, RID p_mesh) override;
	virtual void _multimesh_instance_set_transform(RID p_multimesh, int p_index, const Transform3D &p_transform) override;
	virtual void _multimesh_instance_set_transform_2d(RID p_multimesh, int p_index, const Transform2D &p_transform) override;
	virtual void _multimesh_instance_set_color(RID p_multimesh, int p_index, const Color &p_color) override;
	virtual void _multimesh_instance_set_custom_data(RID p_multimesh, int p_index, const Color &p_color) override;

	virtual RID _multimesh_get_mesh(RID p_multimesh) const override;

	virtual Transform3D _multimesh_instance_get_transform(RID p_multimesh, int p_index) const override;
	virtual Transform2D _multimesh_instance_get_transform_2d(RID p_multimesh, int p_index) const override;
	virtual Color _multimesh_instance_get_color(RID p_multimesh, int p_index) const override;
	virtual Color _multimesh_instance_get_custom_data(RID p_multimesh, int p_index) const override;

	virtual void _multimesh_set_buffer(RID p_multimesh, const Vector<float> &p_buffer) override;
	virtual RID _multimesh_get_command_buffer_rd_rid(RID p_multimesh) const override;
	virtual RID _multimesh_get_buffer_rd_rid(RID p_multimesh) const override;
	virtual Vector<float> _multimesh_get_buffer(RID p_multimesh) const override;

	virtual void _multimesh_set_visible_instances(RID p_multimesh, int p_visible) override;
	virtual int _multimesh_get_visible_instances(RID p_multimesh) const override;

	virtual void _multimesh_set_custom_aabb(RID p_multimesh, const AABB &p_aabb) override;
	virtual AABB _multimesh_get_custom_aabb(RID p_multimesh) const override;

	virtual AABB _multimesh_get_aabb(RID p_multimesh) override;

	virtual MultiMeshInterpolator *_multimesh_get_interpolator(RID p_multimesh) const override;

	void _update_dirty_multimeshes();
	void _multimesh_get_motion_vectors_offsets(RID p_multimesh, uint32_t &r_current_offset, uint32_t &r_prev_offset);
	virtual bool multimesh_get_nextgeo_info(RID p_multimesh, MultiMeshNextGeoInfo &r_info) const override;
	virtual uint64_t multimesh_get_nextgeo_dirty_serial(RID p_multimesh) const override;
	bool _multimesh_uses_motion_vectors_offsets(RID p_multimesh);
	bool _multimesh_uses_motion_vectors(RID p_multimesh);

	_FORCE_INLINE_ bool multimesh_uses_indirect(RID p_multimesh) const {
		MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
		ERR_FAIL_NULL_V(multimesh, false);
		return multimesh->indirect;
	}

	bool multimesh_is_rt_dynamic(RID p_multimesh) const;
	// GodotNext: vsm_caching (#212).
	virtual bool multimesh_is_vsm_dynamic(RID p_multimesh) const override;
	virtual float multimesh_get_max_element_scale(RID p_multimesh) const override;
	// CPU transforms at the current motion offset. Calls the one-time readback when the cache is empty.
	const float *multimesh_get_rt_transforms(RID p_multimesh, uint32_t &r_count, uint32_t &r_stride) const;

	// GodotNext: tlas_from_buffer
	// Floats per element in the GPU transform buffer, for the instance-record encoder.
	_FORCE_INLINE_ uint32_t multimesh_get_stride(RID p_multimesh) const {
		MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
		return multimesh != nullptr ? multimesh->stride_cache : 0;
	}

	_FORCE_INLINE_ RSE::MultimeshTransformFormat multimesh_get_transform_format(RID p_multimesh) const {
		MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
		ERR_FAIL_NULL_V(multimesh, RSE::MULTIMESH_TRANSFORM_3D);
		return multimesh->xform_format;
	}

	_FORCE_INLINE_ bool multimesh_uses_colors(RID p_multimesh) const {
		MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
		ERR_FAIL_NULL_V(multimesh, false);
		return multimesh->uses_colors;
	}

	_FORCE_INLINE_ bool multimesh_uses_custom_data(RID p_multimesh) const {
		MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
		ERR_FAIL_NULL_V(multimesh, false);
		return multimesh->uses_custom_data;
	}

	_FORCE_INLINE_ uint32_t multimesh_get_instances_to_draw(RID p_multimesh) const {
		MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
		ERR_FAIL_NULL_V(multimesh, 0);
		if (multimesh->visible_instances >= 0) {
			return multimesh->visible_instances;
		}
		return multimesh->instances;
	}

	_FORCE_INLINE_ RID multimesh_get_3d_uniform_set(RID p_multimesh, RID p_shader, uint32_t p_set) const {
		MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
		if (multimesh == nullptr) {
			return RID();
		}
		if (!multimesh->uniform_set_3d.is_valid()) {
			if (!multimesh->buffer.is_valid()) {
				return RID();
			}
			Vector<RD::Uniform> uniforms;
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			u.binding = 0;
			u.append_id(multimesh->buffer);
			uniforms.push_back(u);
			multimesh->uniform_set_3d = RD::get_singleton()->uniform_set_create(uniforms, p_shader, p_set);
		}

		return multimesh->uniform_set_3d;
	}

	_FORCE_INLINE_ RID multimesh_get_2d_uniform_set(RID p_multimesh, RID p_shader, uint32_t p_set) const {
		MultiMesh *multimesh = multimesh_owner.get_or_null(p_multimesh);
		if (multimesh == nullptr) {
			return RID();
		}
		if (!multimesh->uniform_set_2d.is_valid()) {
			if (!multimesh->buffer.is_valid()) {
				return RID();
			}
			Vector<RD::Uniform> uniforms;
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			u.binding = 0;
			u.append_id(multimesh->buffer);
			uniforms.push_back(u);
			multimesh->uniform_set_2d = RD::get_singleton()->uniform_set_create(uniforms, p_shader, p_set);
		}

		return multimesh->uniform_set_2d;
	}

	Dependency *multimesh_get_dependency(RID p_multimesh) const;

	/* SKELETON API */

	bool owns_skeleton(RID p_rid) const { return skeleton_owner.owns(p_rid); }

	virtual RID skeleton_allocate() override;
	virtual void skeleton_initialize(RID p_skeleton) override;
	virtual void skeleton_free(RID p_rid) override;

	virtual void skeleton_allocate_data(RID p_skeleton, int p_bones, bool p_2d_skeleton = false) override;
	virtual void skeleton_set_base_transform_2d(RID p_skeleton, const Transform2D &p_base_transform) override;
	virtual int skeleton_get_bone_count(RID p_skeleton) const override;
	virtual bool skeleton_is_2d(RID p_skeleton) const override;
	virtual const float *skeleton_get_3d_data(RID p_skeleton, uint32_t &r_bone_count) const override;
	virtual void skeleton_bone_set_transform(RID p_skeleton, int p_bone, const Transform3D &p_transform) override;
	virtual Transform3D skeleton_bone_get_transform(RID p_skeleton, int p_bone) const override;
	virtual void skeleton_bone_set_transform_2d(RID p_skeleton, int p_bone, const Transform2D &p_transform) override;
	virtual Transform2D skeleton_bone_get_transform_2d(RID p_skeleton, int p_bone) const override;

	virtual void skeleton_update_dependency(RID p_skeleton, DependencyTracker *p_instance) override;

	void _update_dirty_skeletons();

	_FORCE_INLINE_ bool skeleton_is_valid(RID p_skeleton) {
		return skeleton_owner.get_or_null(p_skeleton) != nullptr;
	}

	_FORCE_INLINE_ RID skeleton_get_3d_uniform_set(RID p_skeleton, RID p_shader, uint32_t p_set) const {
		Skeleton *skeleton = skeleton_owner.get_or_null(p_skeleton);
		ERR_FAIL_NULL_V(skeleton, RID());
		if (skeleton->size == 0) {
			return RID();
		}
		if (skeleton->use_2d) {
			return RID();
		}
		if (!skeleton->uniform_set_3d.is_valid()) {
			Vector<RD::Uniform> uniforms;
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			u.binding = 0;
			u.append_id(skeleton->buffer);
			uniforms.push_back(u);
			skeleton->uniform_set_3d = RD::get_singleton()->uniform_set_create(uniforms, p_shader, p_set);
		}

		return skeleton->uniform_set_3d;
	}
};

} // namespace RendererRD

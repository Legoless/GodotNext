/**************************************************************************/
/*  renderer_scene_cull.cpp                                               */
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

#include "renderer_scene_cull.h"

// GodotNext: nextgi_src_relight
#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/math/geometry_3d.h"
#include "core/object/callable_mp.h"
#include "core/object/worker_thread_pool.h"
#include "servers/rendering/renderer_rd/environment/next_gi_far_field.h"
#include "servers/rendering/renderer_rd/environment/next_gi_rt_scene.h"
#include "servers/rendering/renderer_rd/environment/next_gi_src_relight.h"
// GodotNext: light_grid (#139) / megalights_visibility (#146).
#include "servers/rendering/renderer_rd/effects/mega_lights.h"
#include "servers/rendering/renderer_rd/forward_clustered/megalights_inputs.h"
#include "servers/rendering/renderer_rd/forward_clustered/nextgeo_vsm.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/mesh_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/particles_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/virtual_shadow_map_storage.h"
#include "servers/rendering/rendering_light_culler.h"
#include "servers/rendering/rendering_server.h"
#include "servers/rendering/rendering_server_default.h"
// GodotNext: vsm_non_nanite (#218)
#include "servers/rendering/storage/virtual_shadow_map_storage.h"

#ifndef XR_DISABLED
#include "servers/xr/xr_interface.h"
#endif

//#define DEBUG_CULL_TIME
#ifdef DEBUG_CULL_TIME
#include "core/os/os.h"
#endif

static void _nextgi_emit_dirty(RendererSceneCull::Scenario *p_scenario, RendererSceneCull::Instance *p_instance, RendererRD::NextGIDirtyKind p_kind);

/* HALTON SEQUENCE */

#ifndef _3D_DISABLED
static float get_halton_value(int p_index, int p_base) {
	float f = 1;
	float r = 0;
	while (p_index > 0) {
		f = f / static_cast<float>(p_base);
		r = r + f * (p_index % p_base);
		p_index = p_index / p_base;
	}
	return r * 2.0f - 1.0f;
}
#endif // _3D_DISABLED

/* EVENT QUEUING */

void RendererSceneCull::tick() {
	if (_interpolation_data.interpolation_enabled) {
		update_interpolation_tick(true);
	}
}

void RendererSceneCull::pre_draw(bool p_will_draw) {
	if (_interpolation_data.interpolation_enabled) {
		update_interpolation_frame(p_will_draw);
	}
}

/* CAMERA API */

RID RendererSceneCull::camera_allocate() {
	return camera_owner.allocate_rid();
}
void RendererSceneCull::camera_initialize(RID p_rid) {
	camera_owner.initialize_rid(p_rid);
}

void RendererSceneCull::camera_set_perspective(RID p_camera, float p_fovy_degrees, float p_z_near, float p_z_far) {
	Camera *camera = camera_owner.get_or_null(p_camera);
	ERR_FAIL_NULL(camera);
	camera->type = Camera::PERSPECTIVE;
	camera->fov = p_fovy_degrees;
	camera->znear = p_z_near;
	camera->zfar = p_z_far;
	camera->offsets.clear();
	camera->projections.clear();
}

void RendererSceneCull::camera_set_orthogonal(RID p_camera, float p_size, float p_z_near, float p_z_far) {
	Camera *camera = camera_owner.get_or_null(p_camera);
	ERR_FAIL_NULL(camera);
	camera->type = Camera::ORTHOGONAL;
	camera->size = p_size;
	camera->znear = p_z_near;
	camera->zfar = p_z_far;
	camera->offsets.clear();
	camera->projections.clear();
}

void RendererSceneCull::camera_set_frustum(RID p_camera, float p_size, Vector2 p_offset, float p_z_near, float p_z_far) {
	Camera *camera = camera_owner.get_or_null(p_camera);
	ERR_FAIL_NULL(camera);
	camera->type = Camera::FRUSTUM;
	camera->size = p_size;
	camera->offset = p_offset;
	camera->znear = p_z_near;
	camera->zfar = p_z_far;
	camera->offsets.clear();
	camera->projections.clear();
}

void RendererSceneCull::camera_set_xr_projections(RID p_camera, TypedArray<Projection> p_projections, TypedArray<Transform3D> p_offsets) {
	ERR_FAIL_COND(p_projections.is_empty());
	bool has_offsets = !p_offsets.is_empty();
	ERR_FAIL_COND(has_offsets && p_offsets.size() != p_projections.size());

	Camera *camera = camera_owner.get_or_null(p_camera);
	ERR_FAIL_NULL(camera);
	camera->type = Camera::XR;
	camera->offsets.resize(p_projections.size());
	camera->projections.resize(p_projections.size());
	for (int i = 0; i < p_projections.size(); i++) {
		if (has_offsets) {
			camera->offsets[i] = p_offsets[i];
		} else {
			camera->offsets[i] = Transform3D();
		}
		camera->projections[i] = p_projections[i];
	}
}

void RendererSceneCull::camera_set_transform(RID p_camera, const Transform3D &p_transform) {
	Camera *camera = camera_owner.get_or_null(p_camera);
	ERR_FAIL_NULL(camera);

	camera->transform = p_transform.orthonormalized();
}

void RendererSceneCull::camera_set_cull_mask(RID p_camera, uint32_t p_layers) {
	Camera *camera = camera_owner.get_or_null(p_camera);
	ERR_FAIL_NULL(camera);

	camera->visible_layers = p_layers;
}

void RendererSceneCull::camera_set_environment(RID p_camera, RID p_env) {
	Camera *camera = camera_owner.get_or_null(p_camera);
	ERR_FAIL_NULL(camera);
	camera->env = p_env;
}

void RendererSceneCull::camera_set_camera_attributes(RID p_camera, RID p_attributes) {
	Camera *camera = camera_owner.get_or_null(p_camera);
	ERR_FAIL_NULL(camera);
	camera->attributes = p_attributes;
}

void RendererSceneCull::camera_set_compositor(RID p_camera, RID p_compositor) {
	Camera *camera = camera_owner.get_or_null(p_camera);
	ERR_FAIL_NULL(camera);
	camera->compositor = p_compositor;
}

void RendererSceneCull::camera_set_use_vertical_aspect(RID p_camera, bool p_enable) {
	Camera *camera = camera_owner.get_or_null(p_camera);
	ERR_FAIL_NULL(camera);
	camera->vaspect = p_enable;
}

bool RendererSceneCull::is_camera(RID p_camera) const {
	return camera_owner.owns(p_camera);
}

#ifndef XR_DISABLED
bool RendererSceneCull::is_xr_camera(RID p_camera) const {
	Camera *camera = camera_owner.get_or_null(p_camera);
	ERR_FAIL_NULL_V(camera, false);
	return camera->type == Camera::XR;
}
#endif

/* OCCLUDER API */

RID RendererSceneCull::occluder_allocate() {
	return RendererSceneOcclusionCull::get_singleton()->occluder_allocate();
}

void RendererSceneCull::occluder_initialize(RID p_rid) {
	RendererSceneOcclusionCull::get_singleton()->occluder_initialize(p_rid);
}

void RendererSceneCull::occluder_set_mesh(RID p_occluder, const PackedVector3Array &p_vertices, const PackedInt32Array &p_indices) {
	RendererSceneOcclusionCull::get_singleton()->occluder_set_mesh(p_occluder, p_vertices, p_indices);
}

/* SCENARIO API */

// GodotNext: light_grid (#139, plan §21.3 contract M2) / rt_shadows (#141).
bool RendererSceneCull::light_should_skip_geometry_pairing(bool p_mobile_light_pairing, bool p_casts_shadow, RSE::LightShadowMethod p_shadow_method, bool p_megalights_active, bool p_uses_projector, bool p_uses_softshadow, bool p_rt_shadows_active) {
	// Mobile and Compatibility renderers rely on per-geometry paired light lists for shading.
	if (p_mobile_light_pairing) {
		return false;
	}
	// Ray-traced shadows need no shadow map.
	if (p_shadow_method == RSE::LIGHT_SHADOW_METHOD_RAY_TRACED) {
		return true;
	}
	// Under MegaLights or standalone HWRT ray-traced shadows, positional lights following the project default need no shadow map.
	if ((p_megalights_active || p_rt_shadows_active) && p_shadow_method == RSE::LIGHT_SHADOW_METHOD_PROJECT) {
		return true;
	}
	// Unshadowed lights without projector or soft-shadow specialization flags need no geometry pairing on Forward+.
	if (!p_casts_shadow && !p_uses_projector && !p_uses_softshadow) {
		return true;
	}
	return false;
}

bool RendererSceneCull::_light_skips_geometry_pairing(const Instance *p_light_instance, const InstanceLightData *p_light) const {
	const bool mobile_light_pairing = (geometry_instance_pair_mask & (1 << RSE::INSTANCE_LIGHT)) != 0;
	const bool casts_shadow = RSG::light_storage->light_has_shadow(p_light_instance->base);
	const RSE::LightShadowMethod shadow_method = RSG::light_storage->light_get_shadow_method(p_light_instance->base);
	const bool megalights_active = RendererRD::MegaLightsInputs::is_requested();
	const bool rt_shadows_active = RendererVirtualShadowMapStorage::is_rt_available() && RendererVirtualShadowMapStorage::read_ray_traced_shadows();
	return light_should_skip_geometry_pairing(mobile_light_pairing, casts_shadow, shadow_method, megalights_active, p_light->uses_projector, p_light->uses_softshadow, rt_shadows_active);
}

void RendererSceneCull::_instance_pair(Instance *p_A, Instance *p_B) {
	RendererSceneCull *self = (RendererSceneCull *)singleton;
	Instance *A = p_A;
	Instance *B = p_B;

	//instance indices are designed so greater always contains lesser
	if (A->base_type > B->base_type) {
		SWAP(A, B); //lesser always first
	}

	if (B->base_type == RSE::INSTANCE_LIGHT && ((1 << A->base_type) & RSE::INSTANCE_GEOMETRY_MASK)) {
		InstanceLightData *light = static_cast<InstanceLightData *>(B->base_data);
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(A->base_data);

		if (!(light->cull_mask & A->layer_mask)) {
			// Early return if the object's layer mask doesn't match the light's cull mask.
			return;
		}

		// GodotNext: light_grid (#139, plan §21.3 contract M2). Skip CPU pairing and shadow dirtying
		// when the light's resolved method needs no shadow map and is not used by the mobile renderer.
		if (light->skips_geometry_pairing || self->_light_skips_geometry_pairing(B, light)) {
			return;
		}

		geom->lights.insert(B);
		light->geometries.insert(A);

		if (geom->can_cast_shadows) {
			light->make_shadow_dirty();
		}

		if (A->scenario && A->array_index >= 0) {
			InstanceData &idata = A->scenario->instance_data[A->array_index];
			idata.flags |= InstanceData::FLAG_GEOM_LIGHTING_DIRTY;
		}

		if (light->uses_projector) {
			geom->projector_count++;
			if (geom->projector_count == 1) {
				InstanceData &idata = A->scenario->instance_data[A->array_index];
				idata.flags |= InstanceData::FLAG_GEOM_PROJECTOR_SOFTSHADOW_DIRTY;
			}
		}

		if (light->uses_softshadow) {
			geom->softshadow_count++;
			if (geom->softshadow_count == 1) {
				InstanceData &idata = A->scenario->instance_data[A->array_index];
				idata.flags |= InstanceData::FLAG_GEOM_PROJECTOR_SOFTSHADOW_DIRTY;
			}
		}

	} else if (self->geometry_instance_pair_mask & (1 << RSE::INSTANCE_REFLECTION_PROBE) && B->base_type == RSE::INSTANCE_REFLECTION_PROBE && ((1 << A->base_type) & RSE::INSTANCE_GEOMETRY_MASK)) {
		if (!(A->layer_mask & RSG::light_storage->reflection_probe_get_reflection_mask(B->base))) {
			// Early return if the object's layer mask doesn't match the reflection mask.
			return;
		}

		InstanceReflectionProbeData *reflection_probe = static_cast<InstanceReflectionProbeData *>(B->base_data);
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(A->base_data);

		geom->reflection_probes.insert(B);
		reflection_probe->geometries.insert(A);

		if (A->scenario && A->array_index >= 0) {
			InstanceData &idata = A->scenario->instance_data[A->array_index];
			idata.flags |= InstanceData::FLAG_GEOM_REFLECTION_DIRTY;
		}

	} else if (self->geometry_instance_pair_mask & (1 << RSE::INSTANCE_DECAL) && B->base_type == RSE::INSTANCE_DECAL && ((1 << A->base_type) & RSE::INSTANCE_GEOMETRY_MASK)) {
		InstanceDecalData *decal = static_cast<InstanceDecalData *>(B->base_data);
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(A->base_data);

		if (!(decal->cull_mask & A->layer_mask)) {
			// Early return if the object's layer mask doesn't match the decal's cull mask.
			return;
		}

		geom->decals.insert(B);
		decal->geometries.insert(A);

		if (A->scenario && A->array_index >= 0) {
			InstanceData &idata = A->scenario->instance_data[A->array_index];
			idata.flags |= InstanceData::FLAG_GEOM_DECAL_DIRTY;
		}

	} else if (B->base_type == RSE::INSTANCE_LIGHTMAP && ((1 << A->base_type) & RSE::INSTANCE_GEOMETRY_MASK)) {
		InstanceLightmapData *lightmap_data = static_cast<InstanceLightmapData *>(B->base_data);
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(A->base_data);

		if (A->dynamic_gi) {
			geom->lightmap_captures.insert(B);
			lightmap_data->geometries.insert(A);

			if (A->scenario && A->array_index >= 0) {
				InstanceData &idata = A->scenario->instance_data[A->array_index];
				idata.flags |= InstanceData::FLAG_LIGHTMAP_CAPTURE;
			}
			((RendererSceneCull *)self)->_instance_queue_update(A, false, false); //need to update capture
		}

	} else if (self->geometry_instance_pair_mask & (1 << RSE::INSTANCE_VOXEL_GI) && B->base_type == RSE::INSTANCE_VOXEL_GI && ((1 << A->base_type) & RSE::INSTANCE_GEOMETRY_MASK)) {
		InstanceVoxelGIData *voxel_gi = static_cast<InstanceVoxelGIData *>(B->base_data);
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(A->base_data);

		geom->voxel_gi_instances.insert(B);

		if (A->dynamic_gi) {
			voxel_gi->dynamic_geometries.insert(A);
		} else {
			voxel_gi->geometries.insert(A);
		}

		if (A->scenario && A->array_index >= 0) {
			InstanceData &idata = A->scenario->instance_data[A->array_index];
			idata.flags |= InstanceData::FLAG_GEOM_VOXEL_GI_DIRTY;
		}

	} else if (B->base_type == RSE::INSTANCE_VOXEL_GI && A->base_type == RSE::INSTANCE_LIGHT) {
		InstanceVoxelGIData *voxel_gi = static_cast<InstanceVoxelGIData *>(B->base_data);
		voxel_gi->lights.insert(A);
	} else if (B->base_type == RSE::INSTANCE_PARTICLES_COLLISION && A->base_type == RSE::INSTANCE_PARTICLES) {
		InstanceParticlesCollisionData *collision = static_cast<InstanceParticlesCollisionData *>(B->base_data);

		if ((collision->cull_mask & A->layer_mask)) {
			RSG::particles_storage->particles_add_collision(A->base, collision->instance);
		}
	}
}

void RendererSceneCull::_instance_unpair(Instance *p_A, Instance *p_B) {
	RendererSceneCull *self = singleton;
	Instance *A = p_A;
	Instance *B = p_B;

	//instance indices are designed so greater always contains lesser
	if (A->base_type > B->base_type) {
		SWAP(A, B); //lesser always first
	}

	if (B->base_type == RSE::INSTANCE_LIGHT && ((1 << A->base_type) & RSE::INSTANCE_GEOMETRY_MASK)) {
		InstanceLightData *light = static_cast<InstanceLightData *>(B->base_data);
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(A->base_data);

		if (!(light->cull_mask & A->layer_mask)) {
			// Early return if the object's layer mask doesn't match the light's cull mask.
			return;
		}

		// GodotNext: light_grid (#139). Symmetric guard when pairing was skipped or toggled dynamically.
		if (!geom->lights.has(B)) {
			return;
		}

		geom->lights.erase(B);
		light->geometries.erase(A);

		if (geom->can_cast_shadows) {
			light->make_shadow_dirty();
		}

		if (A->scenario && A->array_index >= 0) {
			InstanceData &idata = A->scenario->instance_data[A->array_index];
			idata.flags |= InstanceData::FLAG_GEOM_LIGHTING_DIRTY;
		}

		if (light->uses_projector) {
#ifdef DEBUG_ENABLED
			if (geom->projector_count == 0) {
				ERR_PRINT("geom->projector_count==0 - BUG!");
			}
#endif
			geom->projector_count--;
			if (geom->projector_count == 0) {
				InstanceData &idata = A->scenario->instance_data[A->array_index];
				idata.flags |= InstanceData::FLAG_GEOM_PROJECTOR_SOFTSHADOW_DIRTY;
			}
		}

		if (light->uses_softshadow) {
#ifdef DEBUG_ENABLED
			if (geom->softshadow_count == 0) {
				ERR_PRINT("geom->softshadow_count==0 - BUG!");
			}
#endif
			geom->softshadow_count--;
			if (geom->softshadow_count == 0) {
				InstanceData &idata = A->scenario->instance_data[A->array_index];
				idata.flags |= InstanceData::FLAG_GEOM_PROJECTOR_SOFTSHADOW_DIRTY;
			}
		}

	} else if (self->geometry_instance_pair_mask & (1 << RSE::INSTANCE_REFLECTION_PROBE) && B->base_type == RSE::INSTANCE_REFLECTION_PROBE && ((1 << A->base_type) & RSE::INSTANCE_GEOMETRY_MASK)) {
		InstanceReflectionProbeData *reflection_probe = static_cast<InstanceReflectionProbeData *>(B->base_data);
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(A->base_data);

		geom->reflection_probes.erase(B);
		reflection_probe->geometries.erase(A);

		if (A->scenario && A->array_index >= 0) {
			InstanceData &idata = A->scenario->instance_data[A->array_index];
			idata.flags |= InstanceData::FLAG_GEOM_REFLECTION_DIRTY;
		}

	} else if (self->geometry_instance_pair_mask & (1 << RSE::INSTANCE_DECAL) && B->base_type == RSE::INSTANCE_DECAL && ((1 << A->base_type) & RSE::INSTANCE_GEOMETRY_MASK)) {
		InstanceDecalData *decal = static_cast<InstanceDecalData *>(B->base_data);
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(A->base_data);

		if (!(decal->cull_mask & A->layer_mask)) {
			// Early return if the object's layer mask doesn't match the decal's cull mask.
			return;
		}

		geom->decals.erase(B);
		decal->geometries.erase(A);

		if (A->scenario && A->array_index >= 0) {
			InstanceData &idata = A->scenario->instance_data[A->array_index];
			idata.flags |= InstanceData::FLAG_GEOM_DECAL_DIRTY;
		}

	} else if (B->base_type == RSE::INSTANCE_LIGHTMAP && ((1 << A->base_type) & RSE::INSTANCE_GEOMETRY_MASK)) {
		InstanceLightmapData *lightmap_data = static_cast<InstanceLightmapData *>(B->base_data);
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(A->base_data);
		if (A->dynamic_gi) {
			geom->lightmap_captures.erase(B);

			if (geom->lightmap_captures.is_empty() && A->scenario && A->array_index >= 0) {
				InstanceData &idata = A->scenario->instance_data[A->array_index];
				idata.flags &= ~InstanceData::FLAG_LIGHTMAP_CAPTURE;
			}

			lightmap_data->geometries.erase(A);
			self->_instance_queue_update(A, false, false); //need to update capture
		}

	} else if (self->geometry_instance_pair_mask & (1 << RSE::INSTANCE_VOXEL_GI) && B->base_type == RSE::INSTANCE_VOXEL_GI && ((1 << A->base_type) & RSE::INSTANCE_GEOMETRY_MASK)) {
		InstanceVoxelGIData *voxel_gi = static_cast<InstanceVoxelGIData *>(B->base_data);
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(A->base_data);

		geom->voxel_gi_instances.erase(B);
		if (A->dynamic_gi) {
			voxel_gi->dynamic_geometries.erase(A);
		} else {
			voxel_gi->geometries.erase(A);
		}

		if (A->scenario && A->array_index >= 0) {
			InstanceData &idata = A->scenario->instance_data[A->array_index];
			idata.flags |= InstanceData::FLAG_GEOM_VOXEL_GI_DIRTY;
		}

	} else if (B->base_type == RSE::INSTANCE_VOXEL_GI && A->base_type == RSE::INSTANCE_LIGHT) {
		InstanceVoxelGIData *voxel_gi = static_cast<InstanceVoxelGIData *>(B->base_data);
		voxel_gi->lights.erase(A);
	} else if (B->base_type == RSE::INSTANCE_PARTICLES_COLLISION && A->base_type == RSE::INSTANCE_PARTICLES) {
		InstanceParticlesCollisionData *collision = static_cast<InstanceParticlesCollisionData *>(B->base_data);

		if ((collision->cull_mask & A->layer_mask)) {
			RSG::particles_storage->particles_remove_collision(A->base, collision->instance);
		}
	}
}

RID RendererSceneCull::scenario_allocate() {
	return scenario_owner.allocate_rid();
}
void RendererSceneCull::scenario_initialize(RID p_rid) {
	scenario_owner.initialize_rid(p_rid);

	Scenario *scenario = scenario_owner.get_or_null(p_rid);
	scenario->self = p_rid;

	scenario->reflection_probe_shadow_atlas = RSG::light_storage->shadow_atlas_create();
	RSG::light_storage->shadow_atlas_set_size(scenario->reflection_probe_shadow_atlas, 1024); //make enough shadows for close distance, don't bother with rest
	RSG::light_storage->shadow_atlas_set_quadrant_subdivision(scenario->reflection_probe_shadow_atlas, 0, 4);
	RSG::light_storage->shadow_atlas_set_quadrant_subdivision(scenario->reflection_probe_shadow_atlas, 1, 4);
	RSG::light_storage->shadow_atlas_set_quadrant_subdivision(scenario->reflection_probe_shadow_atlas, 2, 4);
	RSG::light_storage->shadow_atlas_set_quadrant_subdivision(scenario->reflection_probe_shadow_atlas, 3, 8);

	scenario->reflection_atlas = RSG::light_storage->reflection_atlas_create();

	scenario->instance_aabbs.set_page_pool(&instance_aabb_page_pool);
	scenario->instance_data.set_page_pool(&instance_data_page_pool);
	scenario->instance_visibility.set_page_pool(&instance_visibility_data_page_pool);

	RendererSceneOcclusionCull::get_singleton()->add_scenario(p_rid);
}

void RendererSceneCull::scenario_set_environment(RID p_scenario, RID p_environment) {
	Scenario *scenario = scenario_owner.get_or_null(p_scenario);
	ERR_FAIL_NULL(scenario);
	scenario->environment = p_environment;
}

void RendererSceneCull::scenario_set_camera_attributes(RID p_scenario, RID p_camera_attributes) {
	Scenario *scenario = scenario_owner.get_or_null(p_scenario);
	ERR_FAIL_NULL(scenario);
	scenario->camera_attributes = p_camera_attributes;
}

void RendererSceneCull::scenario_set_compositor(RID p_scenario, RID p_compositor) {
	Scenario *scenario = scenario_owner.get_or_null(p_scenario);
	ERR_FAIL_NULL(scenario);
	scenario->compositor = p_compositor;
}

void RendererSceneCull::scenario_set_wind(RID p_scenario, const Vector3 &p_direction, float p_strength, float p_gust_frequency) {
	Scenario *scenario = scenario_owner.get_or_null(p_scenario);
	ERR_FAIL_NULL(scenario);
	scenario->wind_direction = p_direction.length_squared() > real_t(1e-10) ? p_direction.normalized() : Vector3(1.0f, 0.0f, 0.0f);
	scenario->wind_strength = MAX(Math::is_finite(p_strength) ? p_strength : 0.0f, 0.0f);
	scenario->wind_gust_frequency = MAX(Math::is_finite(p_gust_frequency) ? p_gust_frequency : 1.0f, 0.0f);
}

int RendererSceneCull::scenario_add_wind_force(RID p_scenario, const Vector3 &p_position, float p_radius, const Vector3 &p_direction, float p_strength, float p_falloff) {
	Scenario *scenario = scenario_owner.get_or_null(p_scenario);
	ERR_FAIL_NULL_V(scenario, 0);
	const float radius = (Math::is_finite(p_radius) && p_radius > 0.0f) ? p_radius : 0.0f;
	ERR_FAIL_COND_V_MSG(!(radius > 0.0f), 0, "Wind force radius must be positive.");
	Scenario::LocalWindForce f;
	f.id = scenario->next_wind_force_id++;
	if (f.id <= 0) {
		f.id = 1;
		scenario->next_wind_force_id = 2;
	}
	f.position = p_position;
	f.radius = radius;
	f.direction = p_direction;
	f.strength = MAX(Math::is_finite(p_strength) ? p_strength : 0.0f, 0.0f);
	f.falloff = CLAMP(Math::is_finite(p_falloff) ? p_falloff : 1.0f, 0.05f, 16.0f);
	scenario->wind_forces.push_back(f);
	return f.id;
}

void RendererSceneCull::scenario_update_wind_force(RID p_scenario, int p_force_id, const Vector3 &p_position, float p_radius, const Vector3 &p_direction, float p_strength, float p_falloff) {
	Scenario *scenario = scenario_owner.get_or_null(p_scenario);
	ERR_FAIL_NULL(scenario);
	for (uint32_t i = 0u; i < scenario->wind_forces.size(); i++) {
		if (scenario->wind_forces[i].id == p_force_id) {
			Scenario::LocalWindForce &f = scenario->wind_forces[i];
			f.position = p_position;
			f.radius = MAX(Math::is_finite(p_radius) ? p_radius : 0.0f, 0.0f);
			f.direction = p_direction;
			f.strength = MAX(Math::is_finite(p_strength) ? p_strength : 0.0f, 0.0f);
			f.falloff = CLAMP(Math::is_finite(p_falloff) ? p_falloff : 1.0f, 0.05f, 16.0f);
			return;
		}
	}
}

void RendererSceneCull::scenario_remove_wind_force(RID p_scenario, int p_force_id) {
	Scenario *scenario = scenario_owner.get_or_null(p_scenario);
	ERR_FAIL_NULL(scenario);
	for (uint32_t i = 0u; i < scenario->wind_forces.size(); i++) {
		if (scenario->wind_forces[i].id == p_force_id) {
			scenario->wind_forces.remove_at(i);
			return;
		}
	}
}

void RendererSceneCull::scenario_clear_wind_forces(RID p_scenario) {
	Scenario *scenario = scenario_owner.get_or_null(p_scenario);
	ERR_FAIL_NULL(scenario);
	scenario->wind_forces.clear();
}

void RendererSceneCull::scenario_set_fallback_environment(RID p_scenario, RID p_environment) {
	Scenario *scenario = scenario_owner.get_or_null(p_scenario);
	ERR_FAIL_NULL(scenario);
	scenario->fallback_environment = p_environment;
}

void RendererSceneCull::scenario_set_reflection_atlas_size(RID p_scenario, int p_reflection_size, int p_reflection_count) {
	Scenario *scenario = scenario_owner.get_or_null(p_scenario);
	ERR_FAIL_NULL(scenario);
	RSG::light_storage->reflection_atlas_set_size(scenario->reflection_atlas, p_reflection_size, p_reflection_count);
}

bool RendererSceneCull::is_scenario(RID p_scenario) const {
	return scenario_owner.owns(p_scenario);
}

RID RendererSceneCull::scenario_get_environment(RID p_scenario) {
	Scenario *scenario = scenario_owner.get_or_null(p_scenario);
	ERR_FAIL_NULL_V(scenario, RID());
	return scenario->environment;
}

void RendererSceneCull::scenario_remove_viewport_visibility_mask(RID p_scenario, RID p_viewport) {
	Scenario *scenario = scenario_owner.get_or_null(p_scenario);
	ERR_FAIL_NULL(scenario);
	if (!scenario->viewport_visibility_masks.has(p_viewport)) {
		return;
	}

	uint64_t mask = scenario->viewport_visibility_masks[p_viewport];
	scenario->used_viewport_visibility_bits &= ~mask;
	scenario->viewport_visibility_masks.erase(p_viewport);
}

void RendererSceneCull::scenario_add_viewport_visibility_mask(RID p_scenario, RID p_viewport) {
	Scenario *scenario = scenario_owner.get_or_null(p_scenario);
	ERR_FAIL_NULL(scenario);
	ERR_FAIL_COND(scenario->viewport_visibility_masks.has(p_viewport));

	uint64_t new_mask = 1;
	while (new_mask & scenario->used_viewport_visibility_bits) {
		new_mask <<= 1;
	}

	if (new_mask == 0) {
		ERR_PRINT("Only 64 viewports per scenario allowed when using visibility ranges.");
		new_mask = ((uint64_t)1) << 63;
	}

	scenario->viewport_visibility_masks[p_viewport] = new_mask;
	scenario->used_viewport_visibility_bits |= new_mask;
}

/* INSTANCING API */

void RendererSceneCull::_instance_queue_update(Instance *p_instance, bool p_update_aabb, bool p_update_dependencies) const {
	if (p_update_aabb) {
		p_instance->update_aabb = true;
	}
	if (p_update_dependencies) {
		p_instance->update_dependencies = true;
	}

	if (p_instance->update_item.in_list()) {
		return;
	}

	_instance_update_list.add(&p_instance->update_item);
}

RID RendererSceneCull::instance_allocate() {
	return instance_owner.allocate_rid();
}
void RendererSceneCull::instance_initialize(RID p_rid) {
	instance_owner.initialize_rid(p_rid);
	Instance *instance = instance_owner.get_or_null(p_rid);
	instance->self = p_rid;
}

bool RendererSceneCull::is_instance(RID p_instance) const {
	return instance_owner.owns(p_instance);
}

Dictionary RendererSceneCull::instance_get_virtual_geometry_debug_stats(RID p_instance) const {
	update_dirty_instances();
	const Instance *instance = instance_owner.get_or_null(p_instance);
	if (instance == nullptr) {
		return Dictionary();
	}
	if (((1 << instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK) && instance->base_data != nullptr) {
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(instance->base_data);
		if (geom->geometry_instance != nullptr) {
			Dictionary d = scene_render->geometry_instance_get_nextgeo_debug_stats(geom->geometry_instance);
			if (d.is_empty()) {
				d["record_index"] = instance->virtual_record == UINT32_MAX ? int64_t(-1) : int64_t(instance->virtual_record);
				d["route"] = "legacy";
				d["reason"] = "NONE";
				d["surfaces"] = Array();
			}
			if (instance->base_type == RSE::INSTANCE_MULTIMESH && instance->object_id.is_null() && RSG::mesh_storage != nullptr && RSG::virtual_mesh_storage != nullptr) {
				const RID mesh = RSG::mesh_storage->multimesh_get_mesh(instance->base);
				if (mesh.is_valid() && RSG::virtual_mesh_storage->mesh_has_virtual_geometry(mesh)) {
					d["reason"] = "VGD_IGNORED";
					Array surfaces = d.get("surfaces", Array());
					for (int i = 0; i < surfaces.size(); i++) {
						Dictionary sd = surfaces[i];
						sd["reason"] = "VGD_IGNORED";
						surfaces[i] = sd;
					}
					d["surfaces"] = surfaces;
				}
			}
			return d;
		}
	}
	if (instance->base_type == RSE::INSTANCE_LIGHT && instance->base_data != nullptr) {
		const InstanceLightData *light = static_cast<const InstanceLightData *>(instance->base_data);
		Dictionary d;
		d["record_index"] = -1;
		d["route"] = "light";
		d["reason"] = "NONE";
		d["surfaces"] = Array();
		d["shadow_version"] = int64_t(light->last_version);
		d["shadow_dirty"] = light->is_shadow_dirty();
		d["shadow_update_full"] = light->is_shadow_update_full();
		d["light_instance_rid"] = light->instance;
		return d;
	}
	Dictionary d;
	d["record_index"] = -1;
	d["route"] = "legacy";
	d["reason"] = "NONE";
	d["surfaces"] = Array();
	return d;
}

void RendererSceneCull::_instance_update_mesh_instance(Instance *p_instance) const {
	bool needs_instance = RSG::mesh_storage->mesh_needs_instance(p_instance->base, p_instance->skeleton.is_valid());
	if (needs_instance != p_instance->mesh_instance.is_valid()) {
		if (needs_instance) {
			p_instance->mesh_instance = RSG::mesh_storage->mesh_instance_create(p_instance->base);

		} else {
			RSG::mesh_storage->mesh_instance_free(p_instance->mesh_instance);
			p_instance->mesh_instance = RID();
		}

		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(p_instance->base_data);
		geom->geometry_instance->set_mesh_instance(p_instance->mesh_instance);

		if (p_instance->scenario && p_instance->array_index >= 0) {
			InstanceData &idata = p_instance->scenario->instance_data[p_instance->array_index];
			if (p_instance->mesh_instance.is_valid()) {
				idata.flags |= InstanceData::FLAG_USES_MESH_INSTANCE;
			} else {
				idata.flags &= ~InstanceData::FLAG_USES_MESH_INSTANCE;
			}
		}
	}

	if (p_instance->mesh_instance.is_valid()) {
		RSG::mesh_storage->mesh_instance_set_skeleton(p_instance->mesh_instance, p_instance->skeleton);
	}
}

void RendererSceneCull::instance_set_base(RID p_instance, RID p_base) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	Scenario *scenario = instance->scenario;

	if (instance->base_type != RSE::INSTANCE_NONE) {
		//free anything related to that base

		if (scenario && instance->indexer_id.is_valid()) {
			_unpair_instance(instance);
		}

		if (instance->mesh_instance.is_valid()) {
			RSG::mesh_storage->mesh_instance_free(instance->mesh_instance);
			instance->mesh_instance = RID();
			// no need to set instance data flag here, as it was freed above
		}

		switch (instance->base_type) {
			case RSE::INSTANCE_MESH:
			case RSE::INSTANCE_MULTIMESH:
			case RSE::INSTANCE_PARTICLES: {
				// GodotNext: vsm_caching (#212). Erase cached shadow and remove from dynamic set before freeing base data.
				_vsm_sync_instance(instance, scenario, true);
				InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(instance->base_data);
				scene_render->geometry_instance_free(geom->geometry_instance);
				geom->geometry_instance = nullptr;
			} break;
			case RSE::INSTANCE_LIGHT: {
				InstanceLightData *light = static_cast<InstanceLightData *>(instance->base_data);

				if (scenario && instance->visible && RSG::light_storage->light_get_type(instance->base) != RSE::LIGHT_DIRECTIONAL && light->bake_mode == RSE::LIGHT_BAKE_DYNAMIC) {
					scenario->dynamic_lights.erase(light->instance);
				}
				// GodotNext: nextgi_src_relight
				_nextgi_sync_positional_light(scenario, light->instance, false, RSG::light_storage->light_get_type(instance->base) == RSE::LIGHT_DIRECTIONAL, light->bake_mode);

#ifdef DEBUG_ENABLED
				if (light->geometries.size()) {
					ERR_PRINT("BUG, indexing did not unpair geometries from light.");
				}
#endif
				if (scenario && light->D) {
					scenario->directional_lights.erase(light->D);
					light->D = nullptr;
				}
				RSG::light_storage->light_instance_free(light->instance);
			} break;
			case RSE::INSTANCE_PARTICLES_COLLISION: {
				InstanceParticlesCollisionData *collision = static_cast<InstanceParticlesCollisionData *>(instance->base_data);
				RSG::utilities->free(collision->instance);
			} break;
			case RSE::INSTANCE_FOG_VOLUME: {
				InstanceFogVolumeData *volume = static_cast<InstanceFogVolumeData *>(instance->base_data);
				scene_render->free(volume->instance);
			} break;
			case RSE::INSTANCE_VISIBLITY_NOTIFIER: {
				//none
			} break;
			case RSE::INSTANCE_REFLECTION_PROBE: {
				InstanceReflectionProbeData *reflection_probe = static_cast<InstanceReflectionProbeData *>(instance->base_data);
				RSG::light_storage->reflection_probe_instance_free(reflection_probe->instance);
				if (reflection_probe->update_list.in_list()) {
					reflection_probe_render_list.remove(&reflection_probe->update_list);
				}
			} break;
			case RSE::INSTANCE_DECAL: {
				InstanceDecalData *decal = static_cast<InstanceDecalData *>(instance->base_data);
				RSG::texture_storage->decal_instance_free(decal->instance);

			} break;
			case RSE::INSTANCE_LIGHTMAP: {
				InstanceLightmapData *lightmap_data = static_cast<InstanceLightmapData *>(instance->base_data);
				//erase dependencies, since no longer a lightmap
				while (lightmap_data->users.begin()) {
					instance_geometry_set_lightmap((*lightmap_data->users.begin())->self, RID(), Rect2(), 0);
				}
				RSG::light_storage->lightmap_instance_free(lightmap_data->instance);
			} break;
			case RSE::INSTANCE_VOXEL_GI: {
				InstanceVoxelGIData *voxel_gi = static_cast<InstanceVoxelGIData *>(instance->base_data);
#ifdef DEBUG_ENABLED
				if (voxel_gi->geometries.size()) {
					ERR_PRINT("BUG, indexing did not unpair geometries from VoxelGI.");
				}
#endif
#ifdef DEBUG_ENABLED
				if (voxel_gi->lights.size()) {
					ERR_PRINT("BUG, indexing did not unpair lights from VoxelGI.");
				}
#endif
				if (voxel_gi->update_element.in_list()) {
					voxel_gi_update_list.remove(&voxel_gi->update_element);
				}

				scene_render->free(voxel_gi->probe_instance);

			} break;
			case RSE::INSTANCE_OCCLUDER: {
				if (scenario && instance->visible) {
					RendererSceneOcclusionCull::get_singleton()->scenario_remove_instance(instance->scenario->self, p_instance);
				}
			} break;
			default: {
			}
		}

		_instance_record_release(instance);

		if (instance->base_data) {
			memdelete(instance->base_data);
			instance->base_data = nullptr;
		}

		instance->materials.clear();
	}

	instance->base_type = RSE::INSTANCE_NONE;
	instance->base = RID();

	if (p_base.is_valid()) {
		instance->base_type = RSG::utilities->get_base_type(p_base);

		// fix up a specific malfunctioning case before the switch, so it can be handled
		if (instance->base_type == RSE::INSTANCE_NONE && RendererSceneOcclusionCull::get_singleton()->is_occluder(p_base)) {
			instance->base_type = RSE::INSTANCE_OCCLUDER;
		}

		switch (instance->base_type) {
			case RSE::INSTANCE_NONE: {
				ERR_PRINT_ONCE("unimplemented base type encountered in renderer scene cull");
				return;
			}
			case RSE::INSTANCE_LIGHT: {
				InstanceLightData *light = memnew(InstanceLightData);

				if (scenario && RSG::light_storage->light_get_type(p_base) == RSE::LIGHT_DIRECTIONAL) {
					light->D = scenario->directional_lights.push_back(instance);
				}

				light->instance = RSG::light_storage->light_instance_create(p_base);

				instance->base_data = light;
			} break;
			case RSE::INSTANCE_MESH:
			case RSE::INSTANCE_MULTIMESH:
			case RSE::INSTANCE_PARTICLES: {
				InstanceGeometryData *geom = memnew(InstanceGeometryData);
				instance->base_data = geom;
				geom->geometry_instance = scene_render->geometry_instance_create(p_base);

				ERR_FAIL_NULL(geom->geometry_instance);

				geom->geometry_instance->set_skeleton(instance->skeleton);
				geom->geometry_instance->set_material_override(instance->material_override);
				geom->geometry_instance->set_material_overlay(instance->material_overlay);
				geom->geometry_instance->set_surface_materials(instance->materials);
				geom->geometry_instance->set_transform(instance->transform, instance->aabb, instance->transformed_aabb);
				geom->geometry_instance->set_layer_mask(instance->layer_mask);
				geom->geometry_instance->set_pivot_data(instance->sorting_offset, instance->use_aabb_center);
				geom->geometry_instance->set_lod_bias(instance->lod_bias);
				geom->geometry_instance->set_transparency(instance->transparency);
				geom->geometry_instance->set_use_baked_light(instance->baked_light);
				geom->geometry_instance->set_use_dynamic_gi(instance->dynamic_gi);
				geom->geometry_instance->set_use_lightmap(RID(), instance->lightmap_uv_scale, instance->lightmap_slice_index);
				geom->geometry_instance->set_instance_shader_uniforms_offset(instance->instance_uniforms.location());
				geom->geometry_instance->set_cast_double_sided_shadows(instance->cast_shadows == RSE::SHADOW_CASTING_SETTING_DOUBLE_SIDED);
				// GodotNext: light_source_parity (#140).
				geom->geometry_instance->set_casts_shadows(instance->cast_shadows != RSE::SHADOW_CASTING_SETTING_OFF);
				// GodotNext: vsm_caching (#212).
				geom->geometry_instance->set_shadow_cache_invalidation(instance->shadow_cache_invalidation);
				// GodotNext: nextgeo_vertex_offset (#164).
				geom->geometry_instance->set_vertex_offset_disable_distance(instance->vertex_offset_disable_distance);
				geom->geometry_instance->set_rt_evaluate_vertex_offset(instance->rt_evaluate_vertex_offset);
				// GodotNext: spline_meshes (#161).
				if (instance->spline_deform_active) {
					geom->geometry_instance->set_spline_deform(true, instance->spline_deform, instance->spline_deform_generation);
				}
				if (instance->lightmap_sh.size() == 9) {
					geom->geometry_instance->set_lightmap_capture(instance->lightmap_sh.ptr());
				}

				for (Instance *E : instance->visibility_dependencies) {
					Instance *dep_instance = E;
					ERR_CONTINUE(dep_instance->array_index == -1);
					ERR_CONTINUE(dep_instance->scenario->instance_data[dep_instance->array_index].parent_array_index != -1);
					dep_instance->scenario->instance_data[dep_instance->array_index].parent_array_index = instance->array_index;
				}
			} break;
			case RSE::INSTANCE_PARTICLES_COLLISION: {
				InstanceParticlesCollisionData *collision = memnew(InstanceParticlesCollisionData);
				collision->instance = RSG::particles_storage->particles_collision_instance_create(p_base);
				RSG::particles_storage->particles_collision_instance_set_active(collision->instance, instance->visible);
				instance->base_data = collision;
			} break;
			case RSE::INSTANCE_FOG_VOLUME: {
				InstanceFogVolumeData *volume = memnew(InstanceFogVolumeData);
				volume->instance = scene_render->fog_volume_instance_create(p_base);
				scene_render->fog_volume_instance_set_active(volume->instance, instance->visible);
				instance->base_data = volume;
			} break;
			case RSE::INSTANCE_VISIBLITY_NOTIFIER: {
				InstanceVisibilityNotifierData *vnd = memnew(InstanceVisibilityNotifierData);
				vnd->base = p_base;
				instance->base_data = vnd;
			} break;
			case RSE::INSTANCE_REFLECTION_PROBE: {
				InstanceReflectionProbeData *reflection_probe = memnew(InstanceReflectionProbeData);
				reflection_probe->owner = instance;
				instance->base_data = reflection_probe;

				reflection_probe->instance = RSG::light_storage->reflection_probe_instance_create(p_base);
			} break;
			case RSE::INSTANCE_DECAL: {
				InstanceDecalData *decal = memnew(InstanceDecalData);
				decal->owner = instance;
				instance->base_data = decal;

				decal->instance = RSG::texture_storage->decal_instance_create(p_base);
				RSG::texture_storage->decal_instance_set_sorting_offset(decal->instance, instance->sorting_offset);
			} break;
			case RSE::INSTANCE_LIGHTMAP: {
				InstanceLightmapData *lightmap_data = memnew(InstanceLightmapData);
				instance->base_data = lightmap_data;
				lightmap_data->instance = RSG::light_storage->lightmap_instance_create(p_base);
			} break;
			case RSE::INSTANCE_VOXEL_GI: {
				InstanceVoxelGIData *voxel_gi = memnew(InstanceVoxelGIData);
				instance->base_data = voxel_gi;
				voxel_gi->owner = instance;

				if (scenario && !voxel_gi->update_element.in_list()) {
					voxel_gi_update_list.add(&voxel_gi->update_element);
				}

				voxel_gi->probe_instance = scene_render->voxel_gi_instance_create(p_base);

			} break;
			case RSE::INSTANCE_OCCLUDER: {
				if (scenario) {
					RendererSceneOcclusionCull::get_singleton()->scenario_set_instance(scenario->self, p_instance, p_base, instance->transform, instance->visible);
				}
			} break;
			default: {
			}
		}

		instance->base = p_base;

		if (instance->base_type == RSE::INSTANCE_MESH) {
			_instance_update_mesh_instance(instance);
		}
		_instance_record_attach(instance);

		//forcefully update the dependency now, so if for some reason it gets removed, we can immediately clear it
		RSG::utilities->base_update_dependency(p_base, &instance->dependency_tracker);
	}

	_instance_queue_update(instance, true, true);
}

void RendererSceneCull::instance_set_scenario(RID p_instance, RID p_scenario) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	if (instance->scenario) {
		_nextgi_emit_dirty(instance->scenario, instance, RendererRD::NEXTGI_DIRTY_SCENARIO);
		// GodotNext: vsm_caching (#212). Erase cached shadow and remove from dynamic set on scenario exit.
		_vsm_sync_instance(instance, instance->scenario, true);
		instance->scenario->instances.remove(&instance->scenario_item);

		if (instance->indexer_id.is_valid()) {
			_unpair_instance(instance);
		}

		switch (instance->base_type) {
			case RSE::INSTANCE_LIGHT: {
				InstanceLightData *light = static_cast<InstanceLightData *>(instance->base_data);
				if (instance->visible && RSG::light_storage->light_get_type(instance->base) != RSE::LIGHT_DIRECTIONAL && light->bake_mode == RSE::LIGHT_BAKE_DYNAMIC) {
					instance->scenario->dynamic_lights.erase(light->instance);
				}
				// GodotNext: nextgi_src_relight
				_nextgi_sync_positional_light(instance->scenario, light->instance, false, RSG::light_storage->light_get_type(instance->base) == RSE::LIGHT_DIRECTIONAL, light->bake_mode);

#ifdef DEBUG_ENABLED
				if (light->geometries.size()) {
					ERR_PRINT("BUG, indexing did not unpair geometries from light.");
				}
#endif
				if (light->D) {
					instance->scenario->directional_lights.erase(light->D);
					light->D = nullptr;
				}
			} break;
			case RSE::INSTANCE_REFLECTION_PROBE: {
				InstanceReflectionProbeData *reflection_probe = static_cast<InstanceReflectionProbeData *>(instance->base_data);
				RSG::light_storage->reflection_probe_release_atlas_index(reflection_probe->instance);

			} break;
			case RSE::INSTANCE_PARTICLES_COLLISION: {
				heightfield_particle_colliders_update_list.erase(instance);
			} break;
			case RSE::INSTANCE_VOXEL_GI: {
				InstanceVoxelGIData *voxel_gi = static_cast<InstanceVoxelGIData *>(instance->base_data);

#ifdef DEBUG_ENABLED
				if (voxel_gi->geometries.size()) {
					ERR_PRINT("BUG, indexing did not unpair geometries from VoxelGI.");
				}
#endif
#ifdef DEBUG_ENABLED
				if (voxel_gi->lights.size()) {
					ERR_PRINT("BUG, indexing did not unpair lights from VoxelGI.");
				}
#endif

				if (voxel_gi->update_element.in_list()) {
					voxel_gi_update_list.remove(&voxel_gi->update_element);
				}
			} break;
			case RSE::INSTANCE_OCCLUDER: {
				if (instance->visible) {
					RendererSceneOcclusionCull::get_singleton()->scenario_remove_instance(instance->scenario->self, p_instance);
				}
			} break;
			default: {
			}
		}

		instance->scenario = nullptr;
	}

	if (p_scenario.is_valid()) {
		Scenario *scenario = scenario_owner.get_or_null(p_scenario);
		ERR_FAIL_NULL(scenario);

		instance->scenario = scenario;

		scenario->instances.add(&instance->scenario_item);

		switch (instance->base_type) {
			case RSE::INSTANCE_LIGHT: {
				InstanceLightData *light = static_cast<InstanceLightData *>(instance->base_data);

				if (RSG::light_storage->light_get_type(instance->base) == RSE::LIGHT_DIRECTIONAL) {
					light->D = scenario->directional_lights.push_back(instance);
				}
				// GodotNext: nextgi_src_relight
				_nextgi_sync_positional_light(scenario, light->instance, instance->visible, RSG::light_storage->light_get_type(instance->base) == RSE::LIGHT_DIRECTIONAL, light->bake_mode);
			} break;
			case RSE::INSTANCE_VOXEL_GI: {
				InstanceVoxelGIData *voxel_gi = static_cast<InstanceVoxelGIData *>(instance->base_data);
				if (!voxel_gi->update_element.in_list()) {
					voxel_gi_update_list.add(&voxel_gi->update_element);
				}
			} break;
			case RSE::INSTANCE_OCCLUDER: {
				RendererSceneOcclusionCull::get_singleton()->scenario_set_instance(scenario->self, p_instance, instance->base, instance->transform, instance->visible);
			} break;
			default: {
			}
		}

		_instance_queue_update(instance, true, true);
	}
	_instance_record_update_state(instance);
}

void RendererSceneCull::instance_set_layer_mask(RID p_instance, uint32_t p_mask) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	if (instance->layer_mask == p_mask) {
		return;
	}

	// Particles and geometries need to be unpaired.
	// Needs to happen before layer mask changes so we can avoid attempting to unpair something that was never paired.
	if (instance->base_type == RSE::INSTANCE_PARTICLES || ((1 << instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK)) {
		_unpair_instance(instance);
		singleton->_instance_queue_update(instance, false, false);
	}

	instance->layer_mask = p_mask;
	if (instance->scenario && instance->array_index >= 0) {
		instance->scenario->instance_data[instance->array_index].layer_mask = p_mask;
	}

	if ((1 << instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK && instance->base_data) {
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(instance->base_data);
		ERR_FAIL_NULL(geom->geometry_instance);
		geom->geometry_instance->set_layer_mask(p_mask);

		if (geom->can_cast_shadows) {
			for (HashSet<RendererSceneCull::Instance *>::Iterator I = geom->lights.begin(); I != geom->lights.end(); ++I) {
				InstanceLightData *light = static_cast<InstanceLightData *>((*I)->base_data);
				light->make_shadow_dirty();
			}
		}
	}
	_instance_record_update_state(instance);
}

void RendererSceneCull::instance_set_pivot_data(RID p_instance, float p_sorting_offset, bool p_use_aabb_center) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	instance->sorting_offset = p_sorting_offset;
	instance->use_aabb_center = p_use_aabb_center;

	if ((1 << instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK && instance->base_data) {
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(instance->base_data);
		ERR_FAIL_NULL(geom->geometry_instance);
		geom->geometry_instance->set_pivot_data(p_sorting_offset, p_use_aabb_center);
	} else if (instance->base_type == RSE::INSTANCE_DECAL && instance->base_data) {
		InstanceDecalData *decal = static_cast<InstanceDecalData *>(instance->base_data);
		RSG::texture_storage->decal_instance_set_sorting_offset(decal->instance, instance->sorting_offset);
	}
}

void RendererSceneCull::instance_geometry_set_transparency(RID p_instance, float p_transparency) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	instance->transparency = p_transparency;

	if ((1 << instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK && instance->base_data) {
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(instance->base_data);
		ERR_FAIL_NULL(geom->geometry_instance);
		geom->geometry_instance->set_transparency(p_transparency);
	}
}

void RendererSceneCull::instance_set_transform(RID p_instance, const Transform3D &p_transform) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	if (instance->transform == p_transform) {
		return; // Must be checked to avoid worst evil.
	}

#ifdef DEBUG_ENABLED

	for (int i = 0; i < 4; i++) {
		const Vector3 &v = i < 3 ? p_transform.basis.rows[i] : p_transform.origin;
		ERR_FAIL_COND(!v.is_finite());
	}

#endif
	instance->transform = p_transform;
	_instance_queue_update(instance, true);
}

void RendererSceneCull::instance_attach_object_instance_id(RID p_instance, ObjectID p_id) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	instance->object_id = p_id;
	// GodotNext: nextgeo_foliage_instancing (#151). Re-evaluate MultiMesh NextGeo eligibility when object_id is attached after base.
	if (instance->base_type == RSE::INSTANCE_MULTIMESH) {
		_instance_record_attach(instance);
		_instance_queue_update(instance, false, true);
	}
}

void RendererSceneCull::instance_set_blend_shape_weight(RID p_instance, int p_shape, float p_weight) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	if (instance->update_item.in_list()) {
		_update_dirty_instance(instance);
	}

	if (instance->mesh_instance.is_valid()) {
		RSG::mesh_storage->mesh_instance_set_blend_shape_weight(instance->mesh_instance, p_shape, p_weight);
	}

	_instance_queue_update(instance, false, false);
}

void RendererSceneCull::instance_set_surface_override_material(RID p_instance, int p_surface, RID p_material) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	if (instance->base_type == RSE::INSTANCE_MESH) {
		//may not have been updated yet, may also have not been set yet. When updated will be correcte, worst case
		instance->materials.resize(MAX(p_surface + 1, RSG::mesh_storage->mesh_get_surface_count(instance->base)));
	}

	ERR_FAIL_INDEX(p_surface, instance->materials.size());

	instance->materials.write[p_surface] = p_material;

	_instance_queue_update(instance, false, true);
}

void RendererSceneCull::instance_set_visible(RID p_instance, bool p_visible) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	if (instance->visible == p_visible) {
		return;
	}

	instance->visible = p_visible;

	if (p_visible) {
		if (instance->scenario != nullptr) {
			_instance_queue_update(instance, true, false);
		}
	} else if (instance->indexer_id.is_valid()) {
		_unpair_instance(instance);
	}

	if (instance->base_type == RSE::INSTANCE_LIGHT) {
		InstanceLightData *light = static_cast<InstanceLightData *>(instance->base_data);
		if (instance->scenario && RSG::light_storage->light_get_type(instance->base) != RSE::LIGHT_DIRECTIONAL && light->bake_mode == RSE::LIGHT_BAKE_DYNAMIC) {
			if (p_visible) {
				instance->scenario->dynamic_lights.push_back(light->instance);
			} else {
				instance->scenario->dynamic_lights.erase(light->instance);
			}
		}
		// GodotNext: nextgi_src_relight
		_nextgi_sync_positional_light(instance->scenario, light->instance, p_visible, RSG::light_storage->light_get_type(instance->base) == RSE::LIGHT_DIRECTIONAL, light->bake_mode);
	}

	if (instance->base_type == RSE::INSTANCE_PARTICLES_COLLISION) {
		InstanceParticlesCollisionData *collision = static_cast<InstanceParticlesCollisionData *>(instance->base_data);
		RSG::particles_storage->particles_collision_instance_set_active(collision->instance, p_visible);
	}

	if (instance->base_type == RSE::INSTANCE_FOG_VOLUME) {
		InstanceFogVolumeData *volume = static_cast<InstanceFogVolumeData *>(instance->base_data);
		scene_render->fog_volume_instance_set_active(volume->instance, p_visible);
	}

	if (instance->base_type == RSE::INSTANCE_OCCLUDER) {
		if (instance->scenario) {
			RendererSceneOcclusionCull::get_singleton()->scenario_set_instance(instance->scenario->self, p_instance, instance->base, instance->transform, p_visible);
		}
	}
	// GodotNext: vsm_caching (#212). Hiding does not queue _update_instance, so invalidate immediately.
	if (!p_visible && ((1 << instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK)) {
		_vsm_sync_instance(instance, instance->scenario, false);
	}
	_instance_record_update_state(instance);
}

void RendererSceneCull::instance_teleport(RID p_instance) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);
	instance->teleported = true;
}

void RendererSceneCull::instance_set_custom_aabb(RID p_instance, AABB p_aabb) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	if (p_aabb != AABB()) {
		// Set custom AABB
		if (instance->custom_aabb == nullptr) {
			instance->custom_aabb = memnew(AABB);
		}
		*instance->custom_aabb = p_aabb;

	} else {
		// Clear custom AABB
		if (instance->custom_aabb != nullptr) {
			memdelete(instance->custom_aabb);
			instance->custom_aabb = nullptr;
		}
	}

	if (instance->scenario) {
		_instance_queue_update(instance, true, false);
	}
}

void RendererSceneCull::instance_attach_skeleton(RID p_instance, RID p_skeleton) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	if (instance->skeleton == p_skeleton) {
		return;
	}

	instance->skeleton = p_skeleton;

	if (p_skeleton.is_valid()) {
		//update the dependency now, so if cleared, we remove it
		RSG::mesh_storage->skeleton_update_dependency(p_skeleton, &instance->dependency_tracker);
	}

	_instance_queue_update(instance, true, true);

	if ((1 << instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK && instance->base_data) {
		_instance_update_mesh_instance(instance);

		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(instance->base_data);
		ERR_FAIL_NULL(geom->geometry_instance);
		geom->geometry_instance->set_skeleton(p_skeleton);
	}
	if (RSG::virtual_mesh_storage != nullptr && instance->virtual_record != UINT32_MAX) {
		RSG::virtual_mesh_storage->instance_record_set_skeleton(instance->virtual_record, p_skeleton);
	}
	_instance_record_update_state(instance);
}

void RendererSceneCull::instance_set_extra_visibility_margin(RID p_instance, real_t p_margin) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	instance->extra_margin = p_margin;
	_instance_queue_update(instance, true, false);
}

void RendererSceneCull::instance_set_ignore_culling(RID p_instance, bool p_enabled) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);
	instance->ignore_all_culling = p_enabled;

	if (instance->scenario && instance->array_index >= 0) {
		InstanceData &idata = instance->scenario->instance_data[instance->array_index];
		if (instance->ignore_all_culling) {
			idata.flags |= InstanceData::FLAG_IGNORE_ALL_CULLING;
		} else {
			idata.flags &= ~InstanceData::FLAG_IGNORE_ALL_CULLING;
		}
	}
}

Vector<ObjectID> RendererSceneCull::instances_cull_aabb(const AABB &p_aabb, RID p_scenario) const {
	Vector<ObjectID> instances;
	Scenario *scenario = scenario_owner.get_or_null(p_scenario);
	ERR_FAIL_NULL_V(scenario, instances);

	update_dirty_instances(); // check dirty instances before culling

	struct CullAABB {
		Vector<ObjectID> instances;
		_FORCE_INLINE_ bool operator()(void *p_data) {
			Instance *p_instance = (Instance *)p_data;
			if (!p_instance->object_id.is_null()) {
				instances.push_back(p_instance->object_id);
			}
			return false;
		}
	};

	CullAABB cull_aabb;
	scenario->indexers[Scenario::INDEXER_GEOMETRY].aabb_query(p_aabb, cull_aabb);
	scenario->indexers[Scenario::INDEXER_VOLUMES].aabb_query(p_aabb, cull_aabb);
	return cull_aabb.instances;
}

Vector<ObjectID> RendererSceneCull::instances_cull_ray(const Vector3 &p_from, const Vector3 &p_to, RID p_scenario) const {
	Vector<ObjectID> instances;
	Scenario *scenario = scenario_owner.get_or_null(p_scenario);
	ERR_FAIL_NULL_V(scenario, instances);
	update_dirty_instances(); // check dirty instances before culling

	struct CullRay {
		Vector<ObjectID> instances;
		_FORCE_INLINE_ bool operator()(void *p_data) {
			Instance *p_instance = (Instance *)p_data;
			if (!p_instance->object_id.is_null()) {
				instances.push_back(p_instance->object_id);
			}
			return false;
		}
	};

	CullRay cull_ray;
	scenario->indexers[Scenario::INDEXER_GEOMETRY].ray_query(p_from, p_to, cull_ray);
	scenario->indexers[Scenario::INDEXER_VOLUMES].ray_query(p_from, p_to, cull_ray);
	return cull_ray.instances;
}

Vector<ObjectID> RendererSceneCull::instances_cull_convex(const Vector<Plane> &p_convex, RID p_scenario) const {
	Vector<ObjectID> instances;
	Scenario *scenario = scenario_owner.get_or_null(p_scenario);
	ERR_FAIL_NULL_V(scenario, instances);
	update_dirty_instances(); // check dirty instances before culling

	Vector<Vector3> points = Geometry3D::compute_convex_mesh_points(&p_convex[0], p_convex.size());

	struct CullConvex {
		Vector<ObjectID> instances;
		_FORCE_INLINE_ bool operator()(void *p_data) {
			Instance *p_instance = (Instance *)p_data;
			if (!p_instance->object_id.is_null()) {
				instances.push_back(p_instance->object_id);
			}
			return false;
		}
	};

	CullConvex cull_convex;
	scenario->indexers[Scenario::INDEXER_GEOMETRY].convex_query(p_convex.ptr(), p_convex.size(), points.ptr(), points.size(), cull_convex);
	scenario->indexers[Scenario::INDEXER_VOLUMES].convex_query(p_convex.ptr(), p_convex.size(), points.ptr(), points.size(), cull_convex);
	return cull_convex.instances;
}

void RendererSceneCull::instance_geometry_set_flag(RID p_instance, RSE::InstanceFlags p_flags, bool p_enabled) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	//ERR_FAIL_COND(((1 << instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK));

	switch (p_flags) {
		case RSE::INSTANCE_FLAG_USE_BAKED_LIGHT: {
			instance->baked_light = p_enabled;

			if (instance->scenario && instance->array_index >= 0) {
				InstanceData &idata = instance->scenario->instance_data[instance->array_index];
				if (instance->baked_light) {
					idata.flags |= InstanceData::FLAG_USES_BAKED_LIGHT;
				} else {
					idata.flags &= ~InstanceData::FLAG_USES_BAKED_LIGHT;
				}
			}

			if ((1 << instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK && instance->base_data) {
				InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(instance->base_data);
				ERR_FAIL_NULL(geom->geometry_instance);
				geom->geometry_instance->set_use_baked_light(p_enabled);
			}

		} break;
		case RSE::INSTANCE_FLAG_USE_DYNAMIC_GI: {
			if (p_enabled == instance->dynamic_gi) {
				//bye, redundant
				return;
			}

			if (instance->indexer_id.is_valid()) {
				_unpair_instance(instance);
				_instance_queue_update(instance, true, true);
			}

			//once out of octree, can be changed
			instance->dynamic_gi = p_enabled;

			if ((1 << instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK && instance->base_data) {
				InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(instance->base_data);
				ERR_FAIL_NULL(geom->geometry_instance);
				geom->geometry_instance->set_use_dynamic_gi(p_enabled);
			}

		} break;
		case RSE::INSTANCE_FLAG_DRAW_NEXT_FRAME_IF_VISIBLE: {
			instance->redraw_if_visible = p_enabled;

			if (instance->scenario && instance->array_index >= 0) {
				InstanceData &idata = instance->scenario->instance_data[instance->array_index];
				if (instance->redraw_if_visible) {
					idata.flags |= InstanceData::FLAG_REDRAW_IF_VISIBLE;
				} else {
					idata.flags &= ~InstanceData::FLAG_REDRAW_IF_VISIBLE;
				}
			}

		} break;
		case RSE::INSTANCE_FLAG_IGNORE_OCCLUSION_CULLING: {
			instance->ignore_occlusion_culling = p_enabled;

			if (instance->scenario && instance->array_index >= 0) {
				InstanceData &idata = instance->scenario->instance_data[instance->array_index];
				if (instance->ignore_occlusion_culling) {
					idata.flags |= InstanceData::FLAG_IGNORE_OCCLUSION_CULLING;
				} else {
					idata.flags &= ~InstanceData::FLAG_IGNORE_OCCLUSION_CULLING;
				}
			}
		} break;
		default: {
		}
	}
}

void RendererSceneCull::instance_geometry_set_cast_shadows_setting(RID p_instance, RSE::ShadowCastingSetting p_shadow_casting_setting) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	const bool changed = instance->cast_shadows != p_shadow_casting_setting;
	instance->cast_shadows = p_shadow_casting_setting;

	if (instance->scenario && instance->array_index >= 0) {
		InstanceData &idata = instance->scenario->instance_data[instance->array_index];

		if (instance->cast_shadows != RSE::SHADOW_CASTING_SETTING_OFF) {
			idata.flags |= InstanceData::FLAG_CAST_SHADOWS;
			if ((1 << instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK) {
				_scenario_vsm_caster_add(instance->scenario, instance);
			}
		} else {
			idata.flags &= ~InstanceData::FLAG_CAST_SHADOWS;
			_scenario_vsm_caster_remove(instance->scenario, instance);
		}

		if (instance->cast_shadows == RSE::SHADOW_CASTING_SETTING_SHADOWS_ONLY) {
			idata.flags |= InstanceData::FLAG_CAST_SHADOWS_ONLY;
		} else {
			idata.flags &= ~InstanceData::FLAG_CAST_SHADOWS_ONLY;
		}
	}

	if ((1 << instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK && instance->base_data) {
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(instance->base_data);
		ERR_FAIL_NULL(geom->geometry_instance);

		geom->geometry_instance->set_cast_double_sided_shadows(instance->cast_shadows == RSE::SHADOW_CASTING_SETTING_DOUBLE_SIDED);
		// GodotNext: light_source_parity (#140).
		geom->geometry_instance->set_casts_shadows(instance->cast_shadows != RSE::SHADOW_CASTING_SETTING_OFF);
		if (changed && geom->can_cast_shadows) {
			for (Instance *E : geom->lights) {
				InstanceLightData *light = static_cast<InstanceLightData *>(E->base_data);
				light->make_shadow_dirty();
			}
		}
	}

	_instance_record_update_state(instance);
	_instance_queue_update(instance, false, true);
}

// GodotNext: vsm_caching (#212, plan §21.3 contract S5).
void RendererSceneCull::instance_geometry_set_shadow_cache_invalidation(RID p_instance, RSE::ShadowCacheInvalidation p_invalidation) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	if (instance->shadow_cache_invalidation == p_invalidation) {
		return;
	}
	instance->shadow_cache_invalidation = p_invalidation;

	if (((1 << instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK) && instance->base_data) {
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(instance->base_data);
		ERR_FAIL_NULL(geom->geometry_instance);
		geom->geometry_instance->set_shadow_cache_invalidation(p_invalidation);
	}
	_instance_record_update_state(instance);
	// As in UE, changing the behavior removes and re-adds the instance: its cached footprint and its current bounds
	// are invalidated (a STATIC instance that moved gets its shadow back where it is).
	_vsm_sync_instance(instance, instance->scenario, false, true);
}

void RendererSceneCull::instance_geometry_set_material_override(RID p_instance, RID p_material) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	instance->material_override = p_material;
	_instance_queue_update(instance, false, true);

	if ((1 << instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK && instance->base_data) {
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(instance->base_data);
		ERR_FAIL_NULL(geom->geometry_instance);
		geom->geometry_instance->set_material_override(p_material);
	}
	_instance_record_update_state(instance);
}

void RendererSceneCull::instance_geometry_set_material_overlay(RID p_instance, RID p_material) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	instance->material_overlay = p_material;
	_instance_queue_update(instance, false, true);

	if ((1 << instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK && instance->base_data) {
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(instance->base_data);
		ERR_FAIL_NULL(geom->geometry_instance);
		geom->geometry_instance->set_material_overlay(p_material);
	}
	_instance_record_update_state(instance);
}

void RendererSceneCull::instance_geometry_set_visibility_range(RID p_instance, float p_min, float p_max, float p_min_margin, float p_max_margin, RSE::VisibilityRangeFadeMode p_fade_mode) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	instance->visibility_range_begin = p_min;
	instance->visibility_range_end = p_max;
	instance->visibility_range_begin_margin = p_min_margin;
	instance->visibility_range_end_margin = p_max_margin;
	instance->visibility_range_fade_mode = p_fade_mode;

	_update_instance_visibility_dependencies(instance);

	if (instance->scenario && instance->visibility_index != -1) {
		InstanceVisibilityData &vd = instance->scenario->instance_visibility[instance->visibility_index];
		vd.range_begin = instance->visibility_range_begin;
		vd.range_end = instance->visibility_range_end;
		vd.range_begin_margin = instance->visibility_range_begin_margin;
		vd.range_end_margin = instance->visibility_range_end_margin;
		vd.fade_mode = p_fade_mode;
	}
	// GodotNext: nextgeo_foliage_instancing (#151). Sync visibility range into GPU instance attributes for per-element distance culling.
	_instance_record_update_state(instance);
}

void RendererSceneCull::instance_geometry_set_far_field(RID p_instance, RSE::FarFieldMode p_mode) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);
	instance->far_field_mode = p_mode;
}

void RendererSceneCull::instance_set_visibility_parent(RID p_instance, RID p_parent_instance) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	Instance *old_parent = instance->visibility_parent;
	if (old_parent) {
		old_parent->visibility_dependencies.erase(instance);
		instance->visibility_parent = nullptr;
		_update_instance_visibility_depth(old_parent);
	}

	Instance *parent = instance_owner.get_or_null(p_parent_instance);
	ERR_FAIL_COND(p_parent_instance.is_valid() && !parent);

	if (parent) {
		parent->visibility_dependencies.insert(instance);
		instance->visibility_parent = parent;

		bool cycle_detected = _update_instance_visibility_depth(parent);
		if (cycle_detected) {
			ERR_PRINT("Cycle detected in the visibility dependencies tree. The latest change to visibility_parent will have no effect.");
			parent->visibility_dependencies.erase(instance);
			instance->visibility_parent = nullptr;
		}
	}

	_update_instance_visibility_dependencies(instance);
}

bool RendererSceneCull::_update_instance_visibility_depth(Instance *p_instance) {
	bool cycle_detected = false;
	HashSet<Instance *> traversed_nodes;

	{
		Instance *instance = p_instance;
		while (instance) {
			if (!instance->visibility_dependencies.is_empty()) {
				uint32_t depth = 0;
				for (const Instance *E : instance->visibility_dependencies) {
					depth = MAX(depth, E->visibility_dependencies_depth);
				}
				instance->visibility_dependencies_depth = depth + 1;
			} else {
				instance->visibility_dependencies_depth = 0;
			}

			if (instance->scenario && instance->visibility_index != -1) {
				instance->scenario->instance_visibility.move(instance->visibility_index, instance->visibility_dependencies_depth);
			}

			traversed_nodes.insert(instance);

			instance = instance->visibility_parent;
			if (traversed_nodes.has(instance)) {
				cycle_detected = true;
				break;
			}
		}
	}

	return cycle_detected;
}

void RendererSceneCull::_update_instance_visibility_dependencies(Instance *p_instance) const {
	bool is_geometry_instance = ((1 << p_instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK) && p_instance->base_data;
	bool has_visibility_range = p_instance->visibility_range_begin > 0.0 || p_instance->visibility_range_end > 0.0;
	bool needs_visibility_cull = has_visibility_range && is_geometry_instance && p_instance->array_index != -1;

	if (!needs_visibility_cull && p_instance->visibility_index != -1) {
		p_instance->scenario->instance_visibility.remove_at(p_instance->visibility_index);
		p_instance->visibility_index = -1;
	} else if (needs_visibility_cull && p_instance->visibility_index == -1) {
		InstanceVisibilityData vd;
		vd.instance = p_instance;
		vd.range_begin = p_instance->visibility_range_begin;
		vd.range_end = p_instance->visibility_range_end;
		vd.range_begin_margin = p_instance->visibility_range_begin_margin;
		vd.range_end_margin = p_instance->visibility_range_end_margin;
		vd.position = p_instance->transformed_aabb.get_center();
		vd.array_index = p_instance->array_index;
		vd.fade_mode = p_instance->visibility_range_fade_mode;

		p_instance->scenario->instance_visibility.insert(vd, p_instance->visibility_dependencies_depth);
	}

	if (p_instance->scenario && p_instance->array_index != -1) {
		InstanceData &idata = p_instance->scenario->instance_data[p_instance->array_index];
		idata.visibility_index = p_instance->visibility_index;

		if (is_geometry_instance) {
			if (has_visibility_range && p_instance->visibility_range_fade_mode == RSE::VISIBILITY_RANGE_FADE_SELF) {
				bool begin_enabled = p_instance->visibility_range_begin > 0.0f;
				float begin_min = p_instance->visibility_range_begin - p_instance->visibility_range_begin_margin;
				float begin_max = p_instance->visibility_range_begin + p_instance->visibility_range_begin_margin;
				bool end_enabled = p_instance->visibility_range_end > 0.0f;
				float end_min = p_instance->visibility_range_end - p_instance->visibility_range_end_margin;
				float end_max = p_instance->visibility_range_end + p_instance->visibility_range_end_margin;
				idata.instance_geometry->set_fade_range(begin_enabled, begin_min, begin_max, end_enabled, end_min, end_max);
			} else {
				idata.instance_geometry->set_fade_range(false, 0.0f, 0.0f, false, 0.0f, 0.0f);
			}
		}

		if ((has_visibility_range || p_instance->visibility_parent) && (p_instance->visibility_index == -1 || p_instance->visibility_dependencies_depth == 0)) {
			idata.flags |= InstanceData::FLAG_VISIBILITY_DEPENDENCY_NEEDS_CHECK;
		} else {
			idata.flags &= ~InstanceData::FLAG_VISIBILITY_DEPENDENCY_NEEDS_CHECK;
		}

		if (p_instance->visibility_parent) {
			idata.parent_array_index = p_instance->visibility_parent->array_index;
		} else {
			idata.parent_array_index = -1;
			if (is_geometry_instance) {
				idata.instance_geometry->set_parent_fade_alpha(1.0f);
			}
		}
	}
}

void RendererSceneCull::instance_geometry_set_lightmap(RID p_instance, RID p_lightmap, const Rect2 &p_lightmap_uv_scale, int p_slice_index) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	if (instance->lightmap) {
		InstanceLightmapData *lightmap_data = static_cast<InstanceLightmapData *>(((Instance *)instance->lightmap)->base_data);
		lightmap_data->users.erase(instance);
		instance->lightmap = nullptr;
	}

	Instance *lightmap_instance = instance_owner.get_or_null(p_lightmap);

	instance->lightmap = lightmap_instance;
	instance->lightmap_uv_scale = p_lightmap_uv_scale;
	instance->lightmap_slice_index = p_slice_index;

	RID lightmap_instance_rid;

	if (lightmap_instance) {
		InstanceLightmapData *lightmap_data = static_cast<InstanceLightmapData *>(lightmap_instance->base_data);
		lightmap_data->users.insert(instance);
		lightmap_instance_rid = lightmap_data->instance;
	}

	if ((1 << instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK && instance->base_data) {
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(instance->base_data);
		ERR_FAIL_NULL(geom->geometry_instance);
		geom->geometry_instance->set_use_lightmap(lightmap_instance_rid, p_lightmap_uv_scale, p_slice_index);
	}
	_instance_record_update_state(instance);
}

void RendererSceneCull::instance_geometry_set_lod_bias(RID p_instance, float p_lod_bias) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	if (instance->lod_bias == p_lod_bias) {
		return;
	}
	instance->lod_bias = p_lod_bias;
	if (RSG::virtual_mesh_storage != nullptr && instance->virtual_record != UINT32_MAX) {
		// Detail changes also affect stationary casters and their MultiMesh elements.
		RSG::virtual_mesh_storage->instance_record_set_lod_bias(instance->virtual_record, p_lod_bias);
		_vsm_sync_instance(instance, instance->scenario, false, true);
	}

	if ((1 << instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK && instance->base_data) {
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(instance->base_data);
		ERR_FAIL_NULL(geom->geometry_instance);
		geom->geometry_instance->set_lod_bias(p_lod_bias);
	}
}

// GodotNext: nextgeo_masked_two_sided (#153, plan §21.4.1).
void RendererSceneCull::instance_geometry_set_programmable_raster_distance(RID p_instance, float p_distance) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	const float dist = (!Math::is_finite(p_distance) || p_distance < 0.0f) ? 0.0f : p_distance;
	if (instance->programmable_raster_distance == dist) {
		return;
	}
	instance->programmable_raster_distance = dist;
	if (RSG::virtual_mesh_storage != nullptr && instance->virtual_record != UINT32_MAX) {
		RSG::virtual_mesh_storage->instance_record_set_programmable_raster_distance(instance->virtual_record, dist);
	}
	// Cached VSM pages covering this instance need to re-rasterize under the new cutoff.
	_vsm_sync_instance(instance, instance->scenario, false, true);
}

// GodotNext: nextgeo_vertex_offset (#164, plan §21.4 N5).
void RendererSceneCull::instance_geometry_set_vertex_offset_disable_distance(RID p_instance, float p_distance) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	const float dist = (!Math::is_finite(p_distance) || p_distance < 0.0f) ? 0.0f : p_distance;
	if (instance->vertex_offset_disable_distance == dist) {
		return;
	}
	instance->vertex_offset_disable_distance = dist;
	if (((1 << instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK) && instance->base_data != nullptr) {
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(instance->base_data);
		if (geom->geometry_instance != nullptr) {
			geom->geometry_instance->set_vertex_offset_disable_distance(dist);
		}
	}
	if (RSG::virtual_mesh_storage != nullptr && instance->virtual_record != UINT32_MAX) {
		RSG::virtual_mesh_storage->instance_record_set_vertex_offset_disable_distance(instance->virtual_record, dist);
	}
	_vsm_sync_instance(instance, instance->scenario, false, true);
}

void RendererSceneCull::instance_geometry_set_rt_evaluate_vertex_offset(RID p_instance, bool p_enable) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	if (instance->rt_evaluate_vertex_offset == p_enable) {
		return;
	}
	instance->rt_evaluate_vertex_offset = p_enable;
	if (((1 << instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK) && instance->base_data != nullptr) {
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(instance->base_data);
		if (geom->geometry_instance != nullptr) {
			geom->geometry_instance->set_rt_evaluate_vertex_offset(p_enable);
		}
	}
	if (RSG::virtual_mesh_storage != nullptr && instance->virtual_record != UINT32_MAX) {
		RSG::virtual_mesh_storage->instance_record_set_rt_evaluate_vertex_offset(instance->virtual_record, p_enable);
	}
}

// GodotNext: spline_meshes (#161, plan §21.4 contract N12).
void RendererSceneCull::instance_geometry_set_spline_deform(RID p_instance, const Dictionary &p_params) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	bool new_active = false;
	SplineDeformPose new_pose = spline_deform_pose_from_dictionary(p_params, new_active);
	if (new_active && instance->base_type == RSE::INSTANCE_MESH && instance->base.is_valid()) {
		const AABB mesh_aabb = RSG::mesh_storage->mesh_get_aabb(instance->base, instance->skeleton);
		spline_deform_apply_mesh_aabb(new_pose, mesh_aabb);
	}

	const bool toggled = instance->spline_deform_active != new_active;
	if (!toggled && (!new_active || instance->spline_deform == new_pose)) {
		return;
	}

	instance->spline_deform_active = new_active;
	instance->spline_deform = new_pose;
	instance->spline_deform_generation++;

	if (((1 << instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK) && instance->base_data != nullptr) {
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(instance->base_data);
		if (geom->geometry_instance != nullptr) {
			geom->geometry_instance->set_spline_deform(new_active, instance->spline_deform, instance->spline_deform_generation);
		}
		// Mark dynamic for VSM caching (#212) when spline params change.
		const uint64_t cur_frame = RSG::rasterizer != nullptr ? RSG::rasterizer->get_frame_number() : 0u;
		geom->vsm_last_moved_frame = cur_frame;
	}
	if (RSG::virtual_mesh_storage != nullptr && instance->virtual_record != UINT32_MAX) {
		RSG::virtual_mesh_storage->instance_record_set_spline_deform(instance->virtual_record, new_active, instance->spline_deform, toggled);
	}

	_instance_queue_update(instance, true, toggled);
	if (instance->scenario != nullptr) {
		_vsm_sync_instance(instance, instance->scenario, false, true);
		_nextgi_emit_dirty(instance->scenario, instance, RendererRD::NEXTGI_DIRTY_MOVED);
	}
}

void RendererSceneCull::instance_geometry_set_shader_parameter(RID p_instance, const StringName &p_parameter, const Variant &p_value) {
	Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	instance->instance_uniforms.set(instance->self, p_parameter, p_value);
	_instance_record_update_state(instance);
}

Variant RendererSceneCull::instance_geometry_get_shader_parameter(RID p_instance, const StringName &p_parameter) const {
	const Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL_V(instance, Variant());

	return instance->instance_uniforms.get(p_parameter);
}

Variant RendererSceneCull::instance_geometry_get_shader_parameter_default_value(RID p_instance, const StringName &p_parameter) const {
	const Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL_V(instance, Variant());

	return instance->instance_uniforms.get_default(p_parameter);
}

void RendererSceneCull::mesh_generate_pipelines(RID p_mesh, bool p_background_compilation) {
	scene_render->mesh_generate_pipelines(p_mesh, p_background_compilation);
}

uint32_t RendererSceneCull::get_pipeline_compilations(RSE::PipelineSource p_source) {
	return scene_render->get_pipeline_compilations(p_source);
}

void RendererSceneCull::instance_geometry_get_shader_parameter_list(RID p_instance, List<PropertyInfo> *p_parameters) const {
	ERR_FAIL_NULL(p_parameters);
	const Instance *instance = instance_owner.get_or_null(p_instance);
	ERR_FAIL_NULL(instance);

	update_dirty_instances();

	instance->instance_uniforms.get_property_list(*p_parameters);
}

static bool _nextgi_rid_list_has(const LocalVector<RID> &p_list, RID p_id) {
	for (uint32_t i = 0; i < p_list.size(); i++) {
		if (p_list[i] == p_id) {
			return true;
		}
	}
	return false;
}

static RendererRD::NextGILightBake _nextgi_light_bake(RSE::LightBakeMode p_bake) {
	if (p_bake == RSE::LIGHT_BAKE_STATIC) {
		return RendererRD::NEXTGI_LIGHT_STATIC;
	}
	if (p_bake == RSE::LIGHT_BAKE_DYNAMIC) {
		return RendererRD::NEXTGI_LIGHT_DYNAMIC;
	}
	return RendererRD::NEXTGI_LIGHT_DISABLED;
}

static void _nextgi_emit_dirty(RendererSceneCull::Scenario *p_scenario, RendererSceneCull::Instance *p_instance, RendererRD::NextGIDirtyKind p_kind) {
	if (p_scenario == nullptr || p_instance == nullptr) {
		return;
	}
	const RendererRD::NextGIDirtyRegion region = RendererRD::nextgi_rt_dirty_region(p_kind);
	RendererSceneCull::NextGIRegistryDirtyEvent event;
	event.instance = p_instance->self;
	event.old_aabb = p_instance->prev_transformed_aabb;
	event.new_aabb = p_instance->transformed_aabb;
	event.has_old = region.has_old;
	event.has_new = region.has_new;
	p_scenario->nextgi_dirty_writing.push_back(event);
}

static void _nextgi_emit_light(RendererSceneCull::Scenario *p_scenario, RID p_light_instance, RendererRD::NextGILightChange p_change, RendererRD::NextGILightBake p_bake, bool p_directional, const AABB &p_old_aabb, const AABB &p_new_aabb) {
	if (p_scenario == nullptr || !RendererRD::nextgi_rt_light_event_emits(p_bake)) {
		return;
	}
	RendererSceneCull::NextGIRegistryLightEvent event;
	event.light_instance = p_light_instance;
	event.change = p_change;
	event.bake = p_bake;
	event.directional = p_directional;
	event.old_aabb = p_old_aabb;
	event.new_aabb = p_new_aabb;
	p_scenario->nextgi_light_writing.push_back(event);
}

void RendererSceneCull::_nextgi_sync_positional_light(Scenario *p_scenario, RID p_light_instance, bool p_visible, bool p_directional, RSE::LightBakeMode p_bake) const {
	if (p_scenario == nullptr || !p_light_instance.is_valid()) {
		return;
	}
	const bool was_listed = _nextgi_rid_list_has(p_scenario->nextgi_dynamic_lights, p_light_instance) || _nextgi_rid_list_has(p_scenario->static_lights, p_light_instance);
	RendererRD::nextgi_sync_positional_light(p_scenario->nextgi_dynamic_lights, p_scenario->static_lights, p_light_instance, RendererRD::nextgi_positional_light_list(p_visible, true, p_directional, p_bake));
	// GodotNext: path_tracer_lights_camera (#169). Track visible non-directional bake-disabled lights separately so
	// the path tracer sees all scenario lights (R14) while NextGI SRC/WRC keep skipping bake-disabled lights.
	p_scenario->nextgi_disabled_lights.erase(p_light_instance);
	if (p_visible && !p_directional && p_bake == RSE::LIGHT_BAKE_DISABLED) {
		p_scenario->nextgi_disabled_lights.push_back(p_light_instance);
	}
	const bool now_listed = _nextgi_rid_list_has(p_scenario->nextgi_dynamic_lights, p_light_instance) || _nextgi_rid_list_has(p_scenario->static_lights, p_light_instance);
	const RendererRD::NextGILightBake bake = _nextgi_light_bake(p_bake);
	if (was_listed && !now_listed) {
		_nextgi_emit_light(p_scenario, p_light_instance, RendererRD::NEXTGI_LIGHT_REMOVE, bake, p_directional, AABB(), AABB());
	} else if (!was_listed && now_listed) {
		_nextgi_emit_light(p_scenario, p_light_instance, RendererRD::NEXTGI_LIGHT_ADD, bake, p_directional, AABB(), AABB());
	}
}

// GodotNext: nextgeo_foliage_instancing (#151). Eligible 3D non-indirect MultiMeshInstance3D referencing a virtualized mesh.
// Unattached MultiMeshes (object_id.is_null(), e.g. GridMap octants) keep legacy VGD_IGNORED routing.
bool RendererSceneCull::_instance_is_nextgeo_multimesh(const Instance *p_instance, RID *r_mesh, RendererMeshStorage::MultiMeshNextGeoInfo *r_info) const {
	if (p_instance == nullptr || p_instance->base_type != RSE::INSTANCE_MULTIMESH || p_instance->base.is_null() || p_instance->object_id.is_null()) {
		return false;
	}
	if (RSG::mesh_storage == nullptr || RSG::virtual_mesh_storage == nullptr) {
		return false;
	}
	RendererMeshStorage::MultiMeshNextGeoInfo info;
	if (!RSG::mesh_storage->multimesh_get_nextgeo_info(p_instance->base, info) || !info.eligible || info.mesh.is_null() || info.instance_count == 0u) {
		return false;
	}
	if (!RSG::virtual_mesh_storage->mesh_has_virtual_geometry(info.mesh)) {
		return false;
	}
	if (r_mesh != nullptr) {
		*r_mesh = info.mesh;
	}
	if (r_info != nullptr) {
		*r_info = info;
	}
	return true;
}

// GodotNext: nextgeo_instance_records (#75) & nextgeo_foliage_instancing (#151).
void RendererSceneCull::_instance_record_attach(Instance *p_instance) const {
	if (RSG::virtual_mesh_storage == nullptr) {
		return;
	}
	RID vgd_mesh;
	bool is_multimesh = false;
	RendererMeshStorage::MultiMeshNextGeoInfo mm_info;
	if (p_instance->base_type == RSE::INSTANCE_MESH && p_instance->base.is_valid() && RSG::virtual_mesh_storage->mesh_has_virtual_geometry(p_instance->base)) {
		vgd_mesh = p_instance->base;
	} else if (_instance_is_nextgeo_multimesh(p_instance, &vgd_mesh, &mm_info)) {
		is_multimesh = true;
	}
	if (vgd_mesh.is_null()) {
		_instance_record_release(p_instance);
		return;
	}
	if (p_instance->virtual_record != UINT32_MAX && p_instance->virtual_record_mesh != vgd_mesh) {
		_instance_record_release(p_instance);
	}
	if (p_instance->virtual_record == UINT32_MAX) {
		p_instance->virtual_record = RSG::virtual_mesh_storage->instance_record_allocate(p_instance->self, vgd_mesh);
		p_instance->virtual_record_mesh = vgd_mesh;
	}
	if (p_instance->virtual_record == UINT32_MAX) {
		return;
	}
	const bool has_assembly = RSG::virtual_mesh_storage->are_assemblies_enabled() && RSG::virtual_mesh_storage->mesh_has_assembly(vgd_mesh);
	const LocalVector<RID> *unique_parts = has_assembly ? RSG::virtual_mesh_storage->mesh_get_assembly_unique_part_meshes(vgd_mesh) : nullptr;
	const uint32_t needed_buckets = (unique_parts != nullptr && !unique_parts->is_empty()) ? uint32_t(unique_parts->size()) : 1u;
	RSG::virtual_mesh_storage->instance_record_resize_bucket_slots(p_instance->virtual_record, needed_buckets);
	const uint32_t bucket_slot = RSG::virtual_mesh_storage->instance_record_get_bucket_slot(p_instance->virtual_record);

	if (is_multimesh) {
		RSG::virtual_mesh_storage->multimesh_range_attach(p_instance->virtual_record, p_instance->base, vgd_mesh, mm_info.instance_count);
	} else {
		RSG::virtual_mesh_storage->multimesh_range_detach(p_instance->virtual_record);
	}

	if (((1 << p_instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK) && p_instance->base_data != nullptr) {
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(p_instance->base_data);
		if (geom->geometry_instance != nullptr) {
			geom->geometry_instance->set_nextgeo_record_index(p_instance->virtual_record);
			geom->geometry_instance->set_nextgeo_bucket_slot(bucket_slot);
		}
	}
	RSG::virtual_mesh_storage->instance_record_set_skeleton(p_instance->virtual_record, p_instance->skeleton);
	_instance_record_update_state(p_instance);
	// GodotNext: nextgeo_displacement (#150). Push per-instance displacement bound before transform upload.
	RSG::virtual_mesh_storage->instance_record_set_displacement_bound(p_instance->virtual_record, p_instance->displacement_bound);
	// GodotNext: nextgeo_masked_two_sided (#153). Push per-instance programmable raster cutoff distance.
	RSG::virtual_mesh_storage->instance_record_set_programmable_raster_distance(p_instance->virtual_record, p_instance->programmable_raster_distance);
	// GodotNext: nextgeo_vertex_offset (#164). Push per-instance WPO bound, disable distance, and RT opt-in flag.
	RSG::virtual_mesh_storage->instance_record_set_vertex_offset_bound(p_instance->virtual_record, p_instance->vertex_offset_bound);
	RSG::virtual_mesh_storage->instance_record_set_vertex_offset_disable_distance(p_instance->virtual_record, p_instance->vertex_offset_disable_distance);
	RSG::virtual_mesh_storage->instance_record_set_rt_evaluate_vertex_offset(p_instance->virtual_record, p_instance->rt_evaluate_vertex_offset);
	// GodotNext: spline_meshes (#161). Push per-instance Hermite spline deformation when active.
	if (p_instance->spline_deform_active) {
		RSG::virtual_mesh_storage->instance_record_set_spline_deform(p_instance->virtual_record, true, p_instance->spline_deform, true);
	}
	const AABB world = p_instance->transformed_aabb.has_surface() ? p_instance->transformed_aabb : p_instance->transform.xform(p_instance->aabb);
	_instance_record_set_transform(p_instance, p_instance->transform, world, p_instance->visible);
}

// GodotNext: nextgeo_displacement (#150, plan §21.4 N11).
float RendererSceneCull::_instance_displacement_bound(const Instance *p_instance) const {
	if (RSG::material_storage == nullptr) {
		return 0.0f;
	}
	float max_disp = 0.0f;
	auto scan_mesh_materials = [&](RID p_mesh, bool p_allow_overrides) {
		if (p_mesh.is_null()) {
			return;
		}
		if (RSG::virtual_mesh_storage != nullptr && RSG::virtual_mesh_storage->are_assemblies_enabled() && RSG::virtual_mesh_storage->mesh_has_assembly(p_mesh)) {
			const LocalVector<RID> *parts = RSG::virtual_mesh_storage->mesh_get_assembly_unique_part_meshes(p_mesh);
			if (parts != nullptr) {
				for (uint32_t u = 0; u < parts->size(); u++) {
					const RID part_mesh = (*parts)[u];
					const int sc = RSG::mesh_storage->mesh_get_surface_count(part_mesh);
					for (int i = 0; i < sc; i++) {
						RID mat = RSG::mesh_storage->mesh_surface_get_material(part_mesh, i);
						if (mat.is_valid()) {
							max_disp = MAX(max_disp, RSG::material_storage->material_get_displacement_magnitude(mat));
						}
					}
				}
				return;
			}
		}
		const int surface_count = RSG::mesh_storage->mesh_get_surface_count(p_mesh);
		for (int i = 0; i < surface_count; i++) {
			RID mat = (p_allow_overrides && i < p_instance->materials.size() && p_instance->materials[i].is_valid()) ? p_instance->materials[i] : RSG::mesh_storage->mesh_surface_get_material(p_mesh, i);
			if (mat.is_valid()) {
				max_disp = MAX(max_disp, RSG::material_storage->material_get_displacement_magnitude(mat));
			}
		}
	};
	if (p_instance->material_override.is_valid()) {
		max_disp = MAX(max_disp, RSG::material_storage->material_get_displacement_magnitude(p_instance->material_override));
	} else if (p_instance->base_type == RSE::INSTANCE_MESH && p_instance->base.is_valid()) {
		scan_mesh_materials(p_instance->base, true);
	} else if (p_instance->base_type == RSE::INSTANCE_MULTIMESH && p_instance->base.is_valid()) {
		scan_mesh_materials(RSG::mesh_storage->multimesh_get_mesh(p_instance->base), false);
	}
	if (p_instance->material_overlay.is_valid()) {
		max_disp = MAX(max_disp, RSG::material_storage->material_get_displacement_magnitude(p_instance->material_overlay));
	}
	return max_disp;
}

// GodotNext: nextgeo_vertex_offset (#164, plan §21.4 N5).
float RendererSceneCull::_instance_vertex_offset_bound(const Instance *p_instance) const {
	if (RSG::material_storage == nullptr) {
		return 0.0f;
	}
	const float default_max = ProjectSettings::get_singleton() != nullptr ? MAX(0.0f, float(GLOBAL_GET("rendering/nextgeo/vertex_offset_max_default"))) : 0.5f;
	float max_wpo = 0.0f;
	auto scan_mesh_materials = [&](RID p_mesh, bool p_allow_overrides) {
		if (p_mesh.is_null()) {
			return;
		}
		if (RSG::virtual_mesh_storage != nullptr && RSG::virtual_mesh_storage->are_assemblies_enabled() && RSG::virtual_mesh_storage->mesh_has_assembly(p_mesh)) {
			const LocalVector<RID> *parts = RSG::virtual_mesh_storage->mesh_get_assembly_unique_part_meshes(p_mesh);
			if (parts != nullptr) {
				for (uint32_t u = 0; u < parts->size(); u++) {
					const RID part_mesh = (*parts)[u];
					const int sc = RSG::mesh_storage->mesh_get_surface_count(part_mesh);
					for (int i = 0; i < sc; i++) {
						RID mat = RSG::mesh_storage->mesh_surface_get_material(part_mesh, i);
						if (mat.is_valid()) {
							max_wpo = MAX(max_wpo, RSG::material_storage->material_get_effective_vertex_offset_max(mat, default_max));
						}
					}
				}
				return;
			}
		}
		const int surface_count = RSG::mesh_storage->mesh_get_surface_count(p_mesh);
		for (int i = 0; i < surface_count; i++) {
			RID mat = (p_allow_overrides && i < p_instance->materials.size() && p_instance->materials[i].is_valid()) ? p_instance->materials[i] : RSG::mesh_storage->mesh_surface_get_material(p_mesh, i);
			if (mat.is_valid()) {
				max_wpo = MAX(max_wpo, RSG::material_storage->material_get_effective_vertex_offset_max(mat, default_max));
			}
		}
	};
	if (p_instance->material_override.is_valid()) {
		max_wpo = MAX(max_wpo, RSG::material_storage->material_get_effective_vertex_offset_max(p_instance->material_override, default_max));
	} else if (p_instance->base_type == RSE::INSTANCE_MESH && p_instance->base.is_valid()) {
		scan_mesh_materials(p_instance->base, true);
	} else if (p_instance->base_type == RSE::INSTANCE_MULTIMESH && p_instance->base.is_valid()) {
		scan_mesh_materials(RSG::mesh_storage->multimesh_get_mesh(p_instance->base), false);
	}
	if (p_instance->material_overlay.is_valid()) {
		max_wpo = MAX(max_wpo, RSG::material_storage->material_get_effective_vertex_offset_max(p_instance->material_overlay, default_max));
	}
	return max_wpo;
}

// GodotNext: nextgeo_foliage_wind (#152) & nextgeo_dynamic_wind (#296, plan §21.4 N10).
float RendererSceneCull::_instance_wind_bound(const Instance *p_instance) const {
	if (p_instance == nullptr || RSG::virtual_mesh_storage == nullptr || !RSG::virtual_mesh_storage->is_any_wind_active()) {
		return 0.0f;
	}
	RID mesh;
	if (p_instance->base_type == RSE::INSTANCE_MESH) {
		mesh = p_instance->base;
	} else if (p_instance->base_type == RSE::INSTANCE_MULTIMESH && RSG::mesh_storage != nullptr) {
		mesh = RSG::mesh_storage->multimesh_get_mesh(p_instance->base);
	}
	if (mesh.is_null()) {
		return 0.0f;
	}
	float sway = RSG::virtual_mesh_storage->mesh_get_wind_max_sway(mesh);
	if (RendererVirtualMeshStorage::are_assemblies_enabled() && RSG::virtual_mesh_storage->mesh_has_assembly(mesh)) {
		const LocalVector<RID> *parts = RSG::virtual_mesh_storage->mesh_get_assembly_unique_part_meshes(mesh);
		if (parts != nullptr) {
			for (uint32_t u = 0; u < parts->size(); u++) {
				sway = MAX(sway, RSG::virtual_mesh_storage->mesh_get_wind_max_sway((*parts)[u]));
			}
		}
	}
	return sway;
}

void RendererSceneCull::_instance_record_release(Instance *p_instance) const {
	if (((1 << p_instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK) && p_instance->base_data != nullptr) {
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(p_instance->base_data);
		if (geom->geometry_instance != nullptr) {
			geom->geometry_instance->set_nextgeo_record_index(UINT32_MAX);
			geom->geometry_instance->set_nextgeo_bucket_slot(UINT32_MAX);
		}
	}
	p_instance->virtual_record_mesh = RID();
	if (RSG::virtual_mesh_storage == nullptr || p_instance->virtual_record == UINT32_MAX) {
		return;
	}
	RSG::virtual_mesh_storage->instance_record_free(p_instance->virtual_record);
	p_instance->virtual_record = UINT32_MAX;
}

void RendererSceneCull::_instance_record_update_state(Instance *p_instance) const {
	if (RSG::virtual_mesh_storage == nullptr || p_instance->virtual_record == UINT32_MAX) {
		return;
	}
	uint32_t flags = RendererVirtualMeshStorage::RECORD_VALID;
	if (p_instance->visible && p_instance->scenario != nullptr) {
		flags |= RendererVirtualMeshStorage::RECORD_VISIBLE;
	}
	switch (p_instance->cast_shadows) {
		case RSE::SHADOW_CASTING_SETTING_ON:
			flags |= RendererVirtualMeshStorage::RECORD_CAST_SHADOW_ON;
			break;
		case RSE::SHADOW_CASTING_SETTING_DOUBLE_SIDED:
			flags |= RendererVirtualMeshStorage::RECORD_CAST_SHADOW_DOUBLE_SIDED;
			break;
		case RSE::SHADOW_CASTING_SETTING_SHADOWS_ONLY:
			flags |= RendererVirtualMeshStorage::RECORD_CAST_SHADOW_SHADOWS_ONLY;
			break;
		case RSE::SHADOW_CASTING_SETTING_OFF:
			flags |= RendererVirtualMeshStorage::RECORD_CAST_SHADOW_OFF;
			break;
	}
	if (p_instance->skeleton.is_valid() && !(p_instance->virtual_record_mesh.is_valid() && RSG::virtual_mesh_storage->mesh_has_wind(p_instance->virtual_record_mesh))) {
		flags |= RendererVirtualMeshStorage::RECORD_HAS_SKELETON;
	}
	if (p_instance->instance_uniforms.location() >= 0 || p_instance->material_overlay.is_valid()) {
		flags |= RendererVirtualMeshStorage::RECORD_HAS_INSTANCE_UNIFORMS;
	}
	// GodotNext: nextgeo_foliage_instancing (#151). Tag MultiMesh parent and active Assembly containers.
	if (p_instance->base_type == RSE::INSTANCE_MULTIMESH) {
		flags |= RendererVirtualMeshStorage::RECORD_MULTIMESH_PARENT;
	}
	if (RSG::virtual_mesh_storage->are_assemblies_enabled() && p_instance->virtual_record_mesh.is_valid() && RSG::virtual_mesh_storage->mesh_has_assembly(p_instance->virtual_record_mesh)) {
		flags |= RendererVirtualMeshStorage::RECORD_HAS_ASSEMBLY;
	}
	// GodotNext: vsm_caching (#212). Encode per-instance cache invalidation mode in GPU record bits 12-13.
	static_assert(uint32_t(RSE::SHADOW_CACHE_INVALIDATION_AUTO) == 0u && uint32_t(RSE::SHADOW_CACHE_INVALIDATION_ALWAYS) == 1u && uint32_t(RSE::SHADOW_CACHE_INVALIDATION_RIGID) == 2u && uint32_t(RSE::SHADOW_CACHE_INVALIDATION_STATIC) == 3u, "ShadowCacheInvalidation enum values must match RECORD_VSM_CACHE_* bits.");
	flags |= (uint32_t(p_instance->shadow_cache_invalidation) << RendererVirtualMeshStorage::RECORD_VSM_CACHE_MODE_SHIFT) & RendererVirtualMeshStorage::RECORD_VSM_CACHE_MODE_MASK;
	RSG::virtual_mesh_storage->instance_record_set_state(p_instance->virtual_record, flags);
	RSG::virtual_mesh_storage->instance_record_set_layer_mask(p_instance->virtual_record, p_instance->layer_mask);
	RSG::virtual_mesh_storage->instance_record_set_visibility_range(p_instance->virtual_record, p_instance->visibility_range_begin, p_instance->visibility_range_end);

	uint32_t gi_flags = RendererVirtualMeshStorage::GI_MODE_NONE;
	if (p_instance->dynamic_gi) {
		gi_flags = RendererVirtualMeshStorage::GI_MODE_DYNAMIC;
	} else if (p_instance->baked_light) {
		gi_flags = RendererVirtualMeshStorage::GI_MODE_STATIC;
	}
	if (p_instance->lightmap != nullptr) {
		gi_flags |= RendererVirtualMeshStorage::GI_LIGHTMAPPED;
	}
	RSG::virtual_mesh_storage->instance_record_set_gi_flags(p_instance->virtual_record, gi_flags);
}

void RendererSceneCull::_process_nextgeo_residency_shadow_dirty() {
	if (RSG::virtual_mesh_storage == nullptr) {
		return;
	}
	RSG::virtual_mesh_storage->process_streaming();
	const uint64_t epoch = RSG::virtual_mesh_storage->get_residency_event_epoch();
	if (epoch == last_nextgeo_residency_epoch) {
		return;
	}
	last_nextgeo_residency_epoch = epoch;

	const LocalVector<uint32_t> &changed = RSG::virtual_mesh_storage->get_residency_changed_records();
	const LocalVector<float> &errors = RSG::virtual_mesh_storage->get_residency_changed_errors();
	for (uint32_t i = 0; i < changed.size(); i++) {
		const uint32_t slot = changed[i];
		const RID inst_rid = RSG::virtual_mesh_storage->instance_record_get_instance(slot);
		if (inst_rid.is_null()) {
			continue;
		}
		Instance *inst = instance_owner.get_or_null(inst_rid);
		if (inst == nullptr || !inst->visible || !((1 << inst->base_type) & RSE::INSTANCE_GEOMETRY_MASK) || inst->base_data == nullptr) {
			continue;
		}
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(inst->base_data);
		if (!geom->can_cast_shadows) {
			continue;
		}
		for (Instance *light_inst : geom->lights) {
			if (light_inst == nullptr || light_inst->base_type != RSE::INSTANCE_LIGHT || light_inst->base_data == nullptr) {
				continue;
			}
			if (RSG::light_storage->light_get_type(light_inst->base) == RSE::LIGHT_DIRECTIONAL) {
				continue;
			}
			if (!RSG::light_storage->light_has_shadow(light_inst->base)) {
				continue;
			}
			if ((inst->layer_mask & RSG::light_storage->light_get_shadow_caster_mask(light_inst->base)) == 0) {
				continue;
			}
			InstanceLightData *light = static_cast<InstanceLightData *>(light_inst->base_data);
			light->make_shadow_dirty();
		}
		// GodotNext: vsm_caching (#212). The shadow cull draws detail that streamed in or was evicted only into
		// directional pages with smaller texels than its limit: the others keep their depth. A full page pool swaps
		// pages on every frame, mostly at errors near one screen pixel; without the limit each swap would redraw the
		// shadow of every instance of the mesh. A dynamic caster is drawn every frame anyway.
		if (geom->vsm_in_static_cache) {
			const float element_scale = inst->base_type == RSE::INSTANCE_MULTIMESH ? RSG::mesh_storage->multimesh_get_max_element_scale(inst->base) : 1.0f;
			const float texel_limit = RendererRD::nextgeo_vsm_refined_texel_limit(RSG::virtual_mesh_storage->get_record(slot), errors[i], element_scale);
			if (texel_limit > 0.0f) {
				_vsm_emit_invalidation(inst->scenario, geom->vsm_last_aabb, geom->vsm_last_layer_mask, RendererVirtualShadowMapStorage::ENTRY_DIRTY_STATIC, texel_limit);
			}
		}
	}
}

// GodotNext: vsm_caching (#212, plan §21.3 contract S5). Lights keep upstream's make_shadow_dirty() calls: a
// light a view samples through its virtual shadow maps has no atlas pass (#222), so its dirty flag is not read,
// and a light that keeps or returns to its atlas pass (volumetric fog, a view that does not sample VSM) redraws it.
void RendererSceneCull::_vsm_emit_invalidation(Scenario *p_scenario, const AABB &p_aabb, uint32_t p_layer_mask, uint32_t p_dirty_flags, float p_texel_limit) const {
	if (p_scenario == nullptr || p_dirty_flags == 0u || !p_aabb.has_surface() || scene_render == nullptr || !scene_render->is_vsm_active()) {
		return;
	}
	// A scenario that is not rendered keeps collecting boxes: past the cap, new boxes merge into the last
	// one (a larger box only invalidates more pages), so the list and the pass that reads it stay bounded.
	RendererSceneRender::RenderVSMInvalidation ev;
	ev.world_aabb = p_aabb;
	ev.layer_mask = p_layer_mask;
	ev.dirty_flags = p_dirty_flags;
	ev.texel_limit = p_texel_limit;
	RendererVirtualShadowMapStorage::append_invalidation(p_scenario->vsm_invalidations_writing, ev);
}

// Invalidates the pages the instance's cached shadow covers, in the layer it is cached in, as hiding or showing it
// would (a STATIC instance's whole footprint).
void RendererSceneCull::_vsm_emit_cached_bounds(Scenario *p_scenario, const InstanceGeometryData *p_geom) const {
	if (p_geom->vsm_in_static_cache) {
		_vsm_emit_invalidation(p_scenario, p_geom->vsm_last_aabb, p_geom->vsm_last_layer_mask, RendererVirtualShadowMapStorage::ENTRY_DIRTY_STATIC);
	} else if (p_geom->vsm_in_dynamic_cache) {
		_vsm_emit_invalidation(p_scenario, p_geom->vsm_last_aabb, p_geom->vsm_last_layer_mask, RendererVirtualShadowMapStorage::ENTRY_DIRTY_DYNAMIC);
	}
}

// GodotNext: vsm_non_nanite_cache (#318). Maintain a compact list of indexed shadow-casting geometry
// instances per scenario so directional VSM collection skips non-geometry and non-shadow-casting instances.
void RendererSceneCull::_scenario_vsm_caster_add(Scenario *p_scenario, Instance *p_instance) const {
	if (p_scenario == nullptr || p_instance == nullptr || p_instance->vsm_caster_index != -1) {
		return;
	}
	p_instance->vsm_caster_index = int32_t(p_scenario->vsm_shadow_casters.size());
	p_scenario->vsm_shadow_casters.push_back(p_instance);
}

void RendererSceneCull::_scenario_vsm_caster_remove(Scenario *p_scenario, Instance *p_instance) const {
	if (p_scenario == nullptr || p_instance == nullptr || p_instance->vsm_caster_index == -1) {
		return;
	}
	const uint32_t idx = uint32_t(p_instance->vsm_caster_index);
	const uint32_t last = p_scenario->vsm_shadow_casters.size() - 1;
	if (idx < p_scenario->vsm_shadow_casters.size() && p_scenario->vsm_shadow_casters[idx] == p_instance) {
		if (idx != last) {
			Instance *swapped = p_scenario->vsm_shadow_casters[last];
			p_scenario->vsm_shadow_casters[idx] = swapped;
			swapped->vsm_caster_index = int32_t(idx);
		}
		p_scenario->vsm_shadow_casters.resize(last);
	}
	p_instance->vsm_caster_index = -1;
}

// A MultiMesh's buffer can change without an AABB notification (a custom AABB suppresses it), so the instance would
// stay in the static cache with its old shadow. Each frame, before any view collects casters, a MultiMesh instance in
// the static cache whose buffer changed in the last 8 frames is synced: it leaves the static layer with an
// invalidation of its cached bounds, and settles back with another once the buffer stops changing.
void RendererSceneCull::_vsm_sync_changed_multimeshes() const {
	if (vsm_static_multimeshes.is_empty() || scene_render == nullptr || !scene_render->is_vsm_active()) {
		return;
	}
	LocalVector<Instance *> changed;
	for (Instance *instance : vsm_static_multimeshes) {
		if (RSG::mesh_storage->multimesh_is_vsm_dynamic(instance->base)) {
			changed.push_back(instance);
		}
	}
	for (Instance *instance : changed) {
		// AUTO: the change makes it dynamic (leaving the static layer). RIGID: a buffer change moves its
		// sub-instances, which invalidates its bounds as a move would, every frame while the buffer keeps changing.
		_vsm_sync_instance(instance, instance->scenario, false, true);
	}
}

uint32_t RendererSceneCull::_vsm_classify_instance(const Instance *p_instance, const InstanceGeometryData *p_geom, uint64_t p_frame) const {
	if (p_instance == nullptr || p_geom == nullptr) {
		return 0u;
	}
	RendererVirtualShadowMapStorage::CacheClassificationInput input;
	input.mode = p_instance->shadow_cache_invalidation;
	input.frame = p_frame;
	input.last_moved_frame = p_geom->vsm_last_moved_frame;
	input.has_skeleton = p_instance->skeleton.is_valid();
	input.has_mesh_instance = p_instance->mesh_instance.is_valid();
	input.is_particles = p_instance->base_type == RSE::INSTANCE_PARTICLES;
	input.is_dynamic_multimesh = p_instance->base_type == RSE::INSTANCE_MULTIMESH && RSG::mesh_storage->multimesh_is_vsm_dynamic(p_instance->base);
	input.has_foliage_wind = _instance_wind_bound(p_instance) > 0.0f;
	input.shader_dynamic_flags = p_geom->vsm_shader_dynamic_flags;
	return RendererVirtualShadowMapStorage::classify_shadow_cache_dynamic(input);
}

void RendererSceneCull::_vsm_sync_instance(Instance *p_instance, Scenario *p_scenario, bool p_removing, bool p_force_static_dirty, const Transform3D *p_transform, const AABB *p_world_aabb) const {
	if (p_instance == nullptr || !((1 << p_instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK) || p_instance->base_data == nullptr) {
		return;
	}
	InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(p_instance->base_data);
	const uint64_t cur_frame = RSG::rasterizer != nullptr ? RSG::rasterizer->get_frame_number() : 0u;
	const Transform3D &cur_xform = p_transform != nullptr ? *p_transform : p_instance->transform;
	const AABB &cur_aabb = p_world_aabb != nullptr ? *p_world_aabb : p_instance->transformed_aabb;
	const bool has_valid_bounds = !p_removing && p_scenario != nullptr && p_instance->visible && geom->can_cast_shadows && cur_aabb.has_surface() && cur_xform.basis.determinant() != 0;

	bool moved = false;
	if (!p_removing && p_scenario != nullptr && p_instance->aabb.has_surface()) {
		if (!geom->vsm_has_transform) {
			geom->vsm_last_transform = cur_xform;
			geom->vsm_has_transform = true;
		} else if (geom->vsm_last_transform != cur_xform) {
			geom->vsm_last_transform = cur_xform;
			geom->vsm_last_moved_frame = cur_frame;
			moved = true;
		}
	}

	const uint32_t dynamic_reasons = _vsm_classify_instance(p_instance, geom, cur_frame);
	const bool want_dynamic = has_valid_bounds && (dynamic_reasons != 0u);
	const bool want_static = has_valid_bounds && (dynamic_reasons == 0u);
	// UE's Static behavior (Epic's Virtual Shadow Maps page): a transform change does not invalidate, but adding or
	// removing the primitive still does. Hiding, freeing, leaving the scenario, turning shadow casting off and
	// changing the layer mask take it in or out of the cache, so they invalidate in every mode.
	const bool static_mode = (p_instance->shadow_cache_invalidation == RSE::SHADOW_CACHE_INVALIDATION_STATIC);

	if (RSG::virtual_mesh_storage != nullptr && p_instance->virtual_record != UINT32_MAX) {
		RSG::virtual_mesh_storage->instance_record_set_vsm_dynamic(p_instance->virtual_record, dynamic_reasons != 0u);
	}

	const bool was_static = geom->vsm_in_static_cache;
	const bool was_dynamic = geom->vsm_in_dynamic_cache;
	const AABB old_aabb = geom->vsm_last_aabb;
	const uint32_t old_mask = geom->vsm_last_layer_mask;
	const uint32_t new_mask = p_instance->layer_mask;
	const uint32_t union_mask = ((was_static || was_dynamic) ? old_mask : 0u) | (has_valid_bounds ? new_mask : 0u);
	const bool aabb_changed = geom->vsm_last_bounds != cur_aabb;
	const bool mask_changed = old_mask != new_mask;

	auto swept_aabb = [&]() -> AABB {
		if (old_aabb.has_surface() && cur_aabb.has_surface()) {
			return old_aabb.merge(cur_aabb);
		}
		return cur_aabb.has_surface() ? cur_aabb : old_aabb;
	};

	// The cached footprint (vsm_last_aabb) is replaced by the current bounds only when an invalidation covered it.
	// Otherwise it grows: a STATIC instance that moved keeps every bound it was drawn at, through later syncs that
	// do not invalidate (a material change, say), so that removing it clears them all.
	bool keep_footprint = false;
	if (p_scenario != nullptr) {
		if (was_static && !want_static) {
			_vsm_emit_invalidation(p_scenario, old_aabb, old_mask, RendererVirtualShadowMapStorage::ENTRY_DIRTY_STATIC);
		} else if (!was_static && want_static) {
			_vsm_emit_invalidation(p_scenario, cur_aabb, new_mask, RendererVirtualShadowMapStorage::ENTRY_DIRTY_STATIC);
		} else if (was_static && want_static) {
			if (static_mode && moved && !mask_changed && !p_force_static_dirty) {
				p_scenario->vsm_static_mode_invalidations++;
				keep_footprint = true;
			} else if (moved || aabb_changed || mask_changed || p_force_static_dirty) {
				_vsm_emit_invalidation(p_scenario, swept_aabb(), union_mask, RendererVirtualShadowMapStorage::ENTRY_DIRTY_STATIC);
			} else {
				keep_footprint = true;
			}
		}

		if (was_dynamic && !want_dynamic) {
			_vsm_emit_invalidation(p_scenario, old_aabb, old_mask, RendererVirtualShadowMapStorage::ENTRY_DIRTY_DYNAMIC);
		} else if (want_dynamic) {
			const AABB box = was_dynamic ? swept_aabb() : cur_aabb;
			const uint32_t mask = was_dynamic ? union_mask : new_mask;
			_vsm_emit_invalidation(p_scenario, box, mask, RendererVirtualShadowMapStorage::ENTRY_DIRTY_DYNAMIC);
			geom->vsm_last_dynamic_emit_frame = cur_frame;
		}
	}

	if (p_scenario != nullptr) {
		if (want_dynamic) {
			p_scenario->vsm_dynamic_instances.insert(p_instance);
		} else {
			p_scenario->vsm_dynamic_instances.erase(p_instance);
		}
	}
	if (p_instance->base_type == RSE::INSTANCE_MULTIMESH) {
		if (want_static && !static_mode) {
			vsm_static_multimeshes.insert(p_instance);
		} else {
			vsm_static_multimeshes.erase(p_instance);
		}
	}

	geom->vsm_in_static_cache = want_static;
	geom->vsm_in_dynamic_cache = want_dynamic;
	// Layer routing reads the classification stored here, the one these invalidations were emitted for, so a caster
	// never draws into a layer whose pages its boxes do not clear.
	geom->vsm_dynamic_reasons = want_dynamic ? dynamic_reasons : 0u;
	if (has_valid_bounds) {
		geom->vsm_last_aabb = keep_footprint ? swept_aabb() : cur_aabb;
		geom->vsm_last_bounds = cur_aabb;
		geom->vsm_last_layer_mask = new_mask;
	} else if (p_removing) {
		geom->vsm_last_aabb = AABB();
		geom->vsm_last_bounds = AABB();
		geom->vsm_last_layer_mask = 0;
		geom->vsm_has_transform = false;
	}
}

void RendererSceneCull::_instance_record_set_transform(Instance *p_instance, const Transform3D &p_transform, const AABB &p_world_aabb, bool p_visible) const {
	if (RSG::virtual_mesh_storage == nullptr || p_instance->virtual_record == UINT32_MAX) {
		return;
	}
	// GodotNext: nextgeo_vertex_offset (#164) & nextgeo_foliage_wind (#152). Keep Record's world AABB
	// uninflated by vertex_offset_bound and wind_bound so distance cutoffs measure against base bounds
	// while instance_cull.glsl, VSM_SEED, and CPU_cut_hash explicitly inflate by (wpo + wind_max_sway) * scale.
	AABB record_world_aabb = p_world_aabb;
	const float dynamic_margin = p_instance->vertex_offset_bound + p_instance->wind_bound;
	if (dynamic_margin > 0.0f) {
		AABB base_local = p_instance->aabb;
		base_local.position += Vector3(1.0f, 1.0f, 1.0f) * dynamic_margin;
		base_local.size = (base_local.size - Vector3(2.0f, 2.0f, 2.0f) * dynamic_margin).maxf(0.0f);
		record_world_aabb = p_transform.xform(base_local);
	}
	RSG::virtual_mesh_storage->instance_record_set_transform(p_instance->virtual_record, p_transform, record_world_aabb, p_visible, p_instance->teleported, p_instance->lod_bias);
}

void RendererSceneCull::_update_instance(Instance *p_instance) const {
	p_instance->version++;

	// When not using interpolation the transform is used straight.
	const Transform3D *instance_xform = &p_instance->transform;

	// Can possibly use the most up to date current transform here when using physics interpolation ...
	// uncomment the next line for this..
	//if (_interpolation_data.interpolation_enabled && p_instance->interpolated) {
	//    instance_xform = &p_instance->transform_curr;
	//}
	// However it does seem that using the interpolated transform (transform) works for keeping AABBs
	// up to date to avoid culling errors.

	if (p_instance->base_type == RSE::INSTANCE_LIGHT) {
		InstanceLightData *light = static_cast<InstanceLightData *>(p_instance->base_data);

		RSG::light_storage->light_instance_set_transform(light->instance, *instance_xform);
		RSG::light_storage->light_instance_set_aabb(light->instance, instance_xform->xform(p_instance->aabb));
		light->make_shadow_dirty();

		RSE::LightBakeMode bake_mode = RSG::light_storage->light_get_bake_mode(p_instance->base);
		if (RSG::light_storage->light_get_type(p_instance->base) != RSE::LIGHT_DIRECTIONAL && bake_mode != light->bake_mode) {
			if (p_instance->visible && p_instance->scenario && light->bake_mode == RSE::LIGHT_BAKE_DYNAMIC) {
				p_instance->scenario->dynamic_lights.erase(light->instance);
			}

			light->bake_mode = bake_mode;

			if (p_instance->visible && p_instance->scenario && light->bake_mode == RSE::LIGHT_BAKE_DYNAMIC) {
				p_instance->scenario->dynamic_lights.push_back(light->instance);
			}
		}
		// GodotNext: nextgi_src_relight
		// NextGI's light events also read a directional light's bake mode, which upstream leaves unset.
		light->bake_mode = bake_mode;
		const bool directional = RSG::light_storage->light_get_type(p_instance->base) == RSE::LIGHT_DIRECTIONAL;
		_nextgi_sync_positional_light(p_instance->scenario, light->instance, p_instance->visible, directional, light->bake_mode);
		const RendererRD::NextGILightBake light_bake = _nextgi_light_bake(light->bake_mode);
		if (RendererRD::nextgi_rt_light_event_emits(light_bake)) {
			const float energy = RSG::light_storage->light_get_param(p_instance->base, RSE::LIGHT_PARAM_ENERGY);
			const float range = RSG::light_storage->light_get_param(p_instance->base, RSE::LIGHT_PARAM_RANGE);
			const bool shadow = RSG::light_storage->light_has_shadow(p_instance->base);
			const Color color = RSG::light_storage->light_get_color(p_instance->base);
			if (light->nextgi_light_snapshot_valid) {
				if (light->nextgi_energy != energy) {
					_nextgi_emit_light(p_instance->scenario, light->instance, RendererRD::NEXTGI_LIGHT_ENERGY, light_bake, directional, p_instance->prev_transformed_aabb, p_instance->transformed_aabb);
				}
				if (light->nextgi_color != color) {
					_nextgi_emit_light(p_instance->scenario, light->instance, RendererRD::NEXTGI_LIGHT_COLOR, light_bake, directional, p_instance->prev_transformed_aabb, p_instance->transformed_aabb);
				}
				if (light->nextgi_range != range) {
					_nextgi_emit_light(p_instance->scenario, light->instance, RendererRD::NEXTGI_LIGHT_RANGE, light_bake, directional, p_instance->prev_transformed_aabb, p_instance->transformed_aabb);
				}
				if (light->nextgi_shadow != shadow) {
					_nextgi_emit_light(p_instance->scenario, light->instance, RendererRD::NEXTGI_LIGHT_SHADOW, light_bake, directional, p_instance->prev_transformed_aabb, p_instance->transformed_aabb);
				}
			}
			light->nextgi_energy = energy;
			light->nextgi_range = range;
			light->nextgi_shadow = shadow;
			light->nextgi_color = color;
			light->nextgi_light_snapshot_valid = true;
		}

		uint32_t max_sdfgi_cascade = RSG::light_storage->light_get_max_sdfgi_cascade(p_instance->base);
		if (light->max_sdfgi_cascade != max_sdfgi_cascade) {
			light->max_sdfgi_cascade = max_sdfgi_cascade; //should most likely make sdfgi dirty in scenario
		}
		light->cull_mask = RSG::light_storage->light_get_cull_mask(p_instance->base);
	} else if (p_instance->base_type == RSE::INSTANCE_REFLECTION_PROBE) {
		InstanceReflectionProbeData *reflection_probe = static_cast<InstanceReflectionProbeData *>(p_instance->base_data);

		RSG::light_storage->reflection_probe_instance_set_transform(reflection_probe->instance, *instance_xform);

		if (p_instance->scenario && p_instance->array_index >= 0) {
			InstanceData &idata = p_instance->scenario->instance_data[p_instance->array_index];
			idata.flags |= InstanceData::FLAG_REFLECTION_PROBE_DIRTY;
		}
	} else if (p_instance->base_type == RSE::INSTANCE_DECAL) {
		InstanceDecalData *decal = static_cast<InstanceDecalData *>(p_instance->base_data);

		RSG::texture_storage->decal_instance_set_transform(decal->instance, *instance_xform);
		decal->cull_mask = RSG::texture_storage->decal_get_cull_mask(p_instance->base);
	} else if (p_instance->base_type == RSE::INSTANCE_LIGHTMAP) {
		InstanceLightmapData *lightmap = static_cast<InstanceLightmapData *>(p_instance->base_data);

		RSG::light_storage->lightmap_instance_set_transform(lightmap->instance, *instance_xform);
	} else if (p_instance->base_type == RSE::INSTANCE_VOXEL_GI) {
		InstanceVoxelGIData *voxel_gi = static_cast<InstanceVoxelGIData *>(p_instance->base_data);

		scene_render->voxel_gi_instance_set_transform_to_data(voxel_gi->probe_instance, *instance_xform);
	} else if (p_instance->base_type == RSE::INSTANCE_PARTICLES) {
		RSG::particles_storage->particles_set_emission_transform(p_instance->base, *instance_xform);
	} else if (p_instance->base_type == RSE::INSTANCE_PARTICLES_COLLISION) {
		InstanceParticlesCollisionData *collision = static_cast<InstanceParticlesCollisionData *>(p_instance->base_data);

		//remove materials no longer used and un-own them
		if (RSG::particles_storage->particles_collision_is_heightfield(p_instance->base)) {
			heightfield_particle_colliders_update_list.insert(p_instance);
		}
		RSG::particles_storage->particles_collision_instance_set_transform(collision->instance, *instance_xform);
		collision->cull_mask = RSG::particles_storage->particles_collision_get_cull_mask(p_instance->base);
	} else if (p_instance->base_type == RSE::INSTANCE_FOG_VOLUME) {
		InstanceFogVolumeData *volume = static_cast<InstanceFogVolumeData *>(p_instance->base_data);
		scene_render->fog_volume_instance_set_transform(volume->instance, *instance_xform);
	} else if (p_instance->base_type == RSE::INSTANCE_OCCLUDER) {
		if (p_instance->scenario) {
			RendererSceneOcclusionCull::get_singleton()->scenario_set_instance(p_instance->scenario->self, p_instance->self, p_instance->base, *instance_xform, p_instance->visible);
		}
	} else if (p_instance->base_type == RSE::INSTANCE_NONE) {
		_nextgi_emit_dirty(p_instance->scenario, p_instance, RendererRD::NEXTGI_DIRTY_FREED);
		return;
	}

	if (!p_instance->aabb.has_surface()) {
		_nextgi_emit_dirty(p_instance->scenario, p_instance, RendererRD::NEXTGI_DIRTY_FREED);
		// GodotNext: vsm_caching (#212).
		_vsm_sync_instance(p_instance, p_instance->scenario, true);
		return;
	}

	if (p_instance->base_type == RSE::INSTANCE_LIGHTMAP) {
		//if this moved, update the captured objects
		InstanceLightmapData *lightmap_data = static_cast<InstanceLightmapData *>(p_instance->base_data);
		//erase dependencies, since no longer a lightmap

		for (Instance *E : lightmap_data->geometries) {
			Instance *geom = E;
			_instance_queue_update(geom, true, false);
		}
	}

	AABB new_aabb;
	new_aabb = instance_xform->xform(p_instance->aabb);
	p_instance->transformed_aabb = new_aabb;

	// GodotNext: nextgeo_instance_records (#75). The hide path below still
	// reaches this write so the record ends up invisible this frame.
	_instance_record_set_transform(p_instance, *instance_xform, new_aabb,
			p_instance->scenario != nullptr && p_instance->visible && instance_xform->basis.determinant() != 0);

	if ((1 << p_instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK) {
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(p_instance->base_data);
		//make sure lights are updated if it casts shadow

		if (geom->can_cast_shadows) {
			for (const Instance *E : geom->lights) {
				InstanceLightData *light = static_cast<InstanceLightData *>(E->base_data);
				light->make_shadow_dirty();
			}
		}

		if (!p_instance->lightmap && geom->lightmap_captures.size()) {
			//affected by lightmap captures, must update capture info!
			_update_instance_lightmap_captures(p_instance);
		} else {
			if (!p_instance->lightmap_sh.is_empty()) {
				p_instance->lightmap_sh.clear(); //don't need SH
				p_instance->lightmap_target_sh.clear(); //don't need SH
				ERR_FAIL_NULL(geom->geometry_instance);
				geom->geometry_instance->set_lightmap_capture(nullptr);
			}
		}

		ERR_FAIL_NULL(geom->geometry_instance);

		geom->geometry_instance->set_transform(*instance_xform, p_instance->aabb, p_instance->transformed_aabb);
		// GodotNext: vsm_caching (#212). Push swept-bounds invalidation and update dynamic state.
		_vsm_sync_instance(p_instance, p_instance->scenario, false, false, instance_xform, &p_instance->transformed_aabb);
		if (p_instance->teleported) {
			geom->geometry_instance->reset_motion_vectors();
		}
	}

	// note: we had to remove is equal approx check here, it meant that det == 0.000004 won't work, which is the case for some of our scenes.
	if (p_instance->scenario == nullptr || !p_instance->visible || instance_xform->basis.determinant() == 0) {
		_nextgi_emit_dirty(p_instance->scenario, p_instance, RendererRD::NEXTGI_DIRTY_HIDDEN);
		p_instance->prev_transformed_aabb = p_instance->transformed_aabb;
		return;
	}

	//quantize to improve moving object performance
	AABB bvh_aabb = p_instance->transformed_aabb;

	if (p_instance->indexer_id.is_valid() && bvh_aabb != p_instance->prev_transformed_aabb) {
		//assume motion, see if bounds need to be quantized
		AABB motion_aabb = bvh_aabb.merge(p_instance->prev_transformed_aabb);
		float motion_longest_axis = motion_aabb.get_longest_axis_size();
		float longest_axis = p_instance->transformed_aabb.get_longest_axis_size();

		if (motion_longest_axis < longest_axis * 2) {
			//moved but not a lot, use motion aabb quantizing
			float quantize_size = Math::pow(2.0, Math::ceil(Math::log(motion_longest_axis) / Math::log(2.0))) * 0.5; //one fifth
			bvh_aabb.quantize(quantize_size);
		}
	}

	if (!p_instance->indexer_id.is_valid()) {
		if ((1 << p_instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK) {
			p_instance->indexer_id = p_instance->scenario->indexers[Scenario::INDEXER_GEOMETRY].insert(bvh_aabb, p_instance);
		} else {
			p_instance->indexer_id = p_instance->scenario->indexers[Scenario::INDEXER_VOLUMES].insert(bvh_aabb, p_instance);
		}

		p_instance->array_index = p_instance->scenario->instance_data.size();
		InstanceData idata;
		idata.instance = p_instance;
		idata.layer_mask = p_instance->layer_mask;
		idata.flags = p_instance->base_type; //changing it means de-indexing, so this never needs to be changed later
		idata.base_rid = p_instance->base;
		idata.parent_array_index = p_instance->visibility_parent ? p_instance->visibility_parent->array_index : -1;
		idata.visibility_index = p_instance->visibility_index;
		idata.occlusion_timeout = 0;

		for (Instance *E : p_instance->visibility_dependencies) {
			Instance *dep_instance = E;
			if (dep_instance->array_index != -1) {
				dep_instance->scenario->instance_data[dep_instance->array_index].parent_array_index = p_instance->array_index;
			}
		}

		switch (p_instance->base_type) {
			case RSE::INSTANCE_MESH:
			case RSE::INSTANCE_MULTIMESH:
			case RSE::INSTANCE_PARTICLES: {
				InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(p_instance->base_data);
				idata.instance_geometry = geom->geometry_instance;
			} break;
			case RSE::INSTANCE_LIGHT: {
				InstanceLightData *light_data = static_cast<InstanceLightData *>(p_instance->base_data);
				idata.instance_data_rid = light_data->instance.get_id();
				light_data->uses_projector = RSG::light_storage->light_has_projector(p_instance->base);
				light_data->uses_softshadow = RSG::light_storage->light_get_type(p_instance->base) == RSE::LIGHT_AREA || RSG::light_storage->light_get_param(p_instance->base, RSE::LIGHT_PARAM_SIZE) > CMP_EPSILON;
			} break;
			case RSE::INSTANCE_REFLECTION_PROBE: {
				idata.instance_data_rid = static_cast<InstanceReflectionProbeData *>(p_instance->base_data)->instance.get_id();
			} break;
			case RSE::INSTANCE_DECAL: {
				idata.instance_data_rid = static_cast<InstanceDecalData *>(p_instance->base_data)->instance.get_id();
			} break;
			case RSE::INSTANCE_LIGHTMAP: {
				idata.instance_data_rid = static_cast<InstanceLightmapData *>(p_instance->base_data)->instance.get_id();
			} break;
			case RSE::INSTANCE_VOXEL_GI: {
				idata.instance_data_rid = static_cast<InstanceVoxelGIData *>(p_instance->base_data)->probe_instance.get_id();
			} break;
			case RSE::INSTANCE_FOG_VOLUME: {
				idata.instance_data_rid = static_cast<InstanceFogVolumeData *>(p_instance->base_data)->instance.get_id();
			} break;
			case RSE::INSTANCE_VISIBLITY_NOTIFIER: {
				idata.visibility_notifier = static_cast<InstanceVisibilityNotifierData *>(p_instance->base_data);
			} break;
			default: {
			}
		}

		if (p_instance->base_type == RSE::INSTANCE_REFLECTION_PROBE) {
			//always dirty when added
			idata.flags |= InstanceData::FLAG_REFLECTION_PROBE_DIRTY;
		}
		if (p_instance->cast_shadows != RSE::SHADOW_CASTING_SETTING_OFF) {
			idata.flags |= InstanceData::FLAG_CAST_SHADOWS;
		}
		if (p_instance->cast_shadows == RSE::SHADOW_CASTING_SETTING_SHADOWS_ONLY) {
			idata.flags |= InstanceData::FLAG_CAST_SHADOWS_ONLY;
		}
		if (p_instance->redraw_if_visible) {
			idata.flags |= InstanceData::FLAG_REDRAW_IF_VISIBLE;
		}
		// dirty flags should not be set here, since no pairing has happened
		if (p_instance->baked_light) {
			idata.flags |= InstanceData::FLAG_USES_BAKED_LIGHT;
		}
		if (p_instance->mesh_instance.is_valid()) {
			idata.flags |= InstanceData::FLAG_USES_MESH_INSTANCE;
		}
		if (p_instance->ignore_occlusion_culling) {
			idata.flags |= InstanceData::FLAG_IGNORE_OCCLUSION_CULLING;
		}
		if (p_instance->ignore_all_culling) {
			idata.flags |= InstanceData::FLAG_IGNORE_ALL_CULLING;
		}

		p_instance->scenario->instance_data.push_back(idata);
		p_instance->scenario->instance_aabbs.push_back(InstanceBounds(p_instance->transformed_aabb));
		if (((1 << p_instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK) && (idata.flags & InstanceData::FLAG_CAST_SHADOWS)) {
			_scenario_vsm_caster_add(p_instance->scenario, p_instance);
		}
		_update_instance_visibility_dependencies(p_instance);
	} else {
		if ((1 << p_instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK) {
			p_instance->scenario->indexers[Scenario::INDEXER_GEOMETRY].update(p_instance->indexer_id, bvh_aabb);
		} else {
			p_instance->scenario->indexers[Scenario::INDEXER_VOLUMES].update(p_instance->indexer_id, bvh_aabb);
		}
		p_instance->scenario->instance_aabbs[p_instance->array_index] = InstanceBounds(p_instance->transformed_aabb);
	}

	if (p_instance->visibility_index != -1) {
		p_instance->scenario->instance_visibility[p_instance->visibility_index].position = p_instance->transformed_aabb.get_center();
	}

	//move instance and repair
	pair_pass++;

	PairInstances pair;

	pair.instance = p_instance;
	pair.pair_allocator = &pair_allocator;
	pair.pair_pass = pair_pass;
	pair.pair_mask = 0;

	if ((1 << p_instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK) {
		pair.pair_mask |= 1 << RSE::INSTANCE_LIGHT;
		pair.pair_mask |= 1 << RSE::INSTANCE_VOXEL_GI;
		pair.pair_mask |= 1 << RSE::INSTANCE_LIGHTMAP;
		if (p_instance->base_type == RSE::INSTANCE_PARTICLES) {
			pair.pair_mask |= 1 << RSE::INSTANCE_PARTICLES_COLLISION;
		}

		pair.pair_mask |= geometry_instance_pair_mask;

		pair.bvh2 = &p_instance->scenario->indexers[Scenario::INDEXER_VOLUMES];
	} else if (p_instance->base_type == RSE::INSTANCE_LIGHT) {
		// GodotNext: light_grid (#139, plan §21.3 contract M2). Skip BVH geometry pairing when
		// the light needs no shadow map on Forward+.
		InstanceLightData *light_data = static_cast<InstanceLightData *>(p_instance->base_data);
		light_data->skips_geometry_pairing = _light_skips_geometry_pairing(p_instance, light_data);
		if (!light_data->skips_geometry_pairing) {
			pair.pair_mask |= RSE::INSTANCE_GEOMETRY_MASK;
			pair.bvh = &p_instance->scenario->indexers[Scenario::INDEXER_GEOMETRY];
		}

		RSE::LightBakeMode bake_mode = RSG::light_storage->light_get_bake_mode(p_instance->base);
		if (bake_mode == RSE::LIGHT_BAKE_STATIC || bake_mode == RSE::LIGHT_BAKE_DYNAMIC) {
			pair.pair_mask |= (1 << RSE::INSTANCE_VOXEL_GI);
			pair.bvh2 = &p_instance->scenario->indexers[Scenario::INDEXER_VOLUMES];
		}
	} else if (p_instance->base_type == RSE::INSTANCE_LIGHTMAP) {
		pair.pair_mask = RSE::INSTANCE_GEOMETRY_MASK;
		pair.bvh = &p_instance->scenario->indexers[Scenario::INDEXER_GEOMETRY];
	} else if (geometry_instance_pair_mask & (1 << RSE::INSTANCE_REFLECTION_PROBE) && (p_instance->base_type == RSE::INSTANCE_REFLECTION_PROBE)) {
		pair.pair_mask = RSE::INSTANCE_GEOMETRY_MASK;
		pair.bvh = &p_instance->scenario->indexers[Scenario::INDEXER_GEOMETRY];
	} else if (geometry_instance_pair_mask & (1 << RSE::INSTANCE_DECAL) && (p_instance->base_type == RSE::INSTANCE_DECAL)) {
		pair.pair_mask = RSE::INSTANCE_GEOMETRY_MASK;
		pair.bvh = &p_instance->scenario->indexers[Scenario::INDEXER_GEOMETRY];
	} else if (p_instance->base_type == RSE::INSTANCE_PARTICLES_COLLISION) {
		pair.pair_mask = (1 << RSE::INSTANCE_PARTICLES);
		pair.bvh = &p_instance->scenario->indexers[Scenario::INDEXER_GEOMETRY];
	} else if (p_instance->base_type == RSE::INSTANCE_VOXEL_GI) {
		//lights and geometries
		pair.pair_mask = RSE::INSTANCE_GEOMETRY_MASK | (1 << RSE::INSTANCE_LIGHT);
		pair.bvh = &p_instance->scenario->indexers[Scenario::INDEXER_GEOMETRY];
		pair.bvh2 = &p_instance->scenario->indexers[Scenario::INDEXER_VOLUMES];
	}

	pair.pair();

	if (p_instance->prev_transformed_aabb != p_instance->transformed_aabb) {
		_nextgi_emit_dirty(p_instance->scenario, p_instance, RendererRD::NEXTGI_DIRTY_MOVED);
		if (p_instance->base_type == RSE::INSTANCE_LIGHT && p_instance->base_data != nullptr) {
			InstanceLightData *light = static_cast<InstanceLightData *>(p_instance->base_data);
			const bool directional = RSG::light_storage->light_get_type(p_instance->base) == RSE::LIGHT_DIRECTIONAL;
			_nextgi_emit_light(p_instance->scenario, light->instance, RendererRD::NEXTGI_LIGHT_MOVE, _nextgi_light_bake(light->bake_mode), directional, p_instance->prev_transformed_aabb, p_instance->transformed_aabb);
		}
	}
	p_instance->prev_transformed_aabb = p_instance->transformed_aabb;
}

void RendererSceneCull::_unpair_instance(Instance *p_instance) {
	if (!p_instance->indexer_id.is_valid()) {
		return; //nothing to do
	}

	while (p_instance->pairs.first()) {
		InstancePair *pair = p_instance->pairs.first()->self();
		Instance *other_instance = p_instance == pair->a ? pair->b : pair->a;
		_instance_unpair(p_instance, other_instance);
		pair_allocator.free(pair);
	}

	if ((1 << p_instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK) {
		p_instance->scenario->indexers[Scenario::INDEXER_GEOMETRY].remove(p_instance->indexer_id);
	} else {
		p_instance->scenario->indexers[Scenario::INDEXER_VOLUMES].remove(p_instance->indexer_id);
	}

	p_instance->indexer_id = DynamicBVH::ID();

	//replace this by last
	int32_t swap_with_index = p_instance->scenario->instance_data.size() - 1;
	if (swap_with_index != p_instance->array_index) {
		Instance *swapped_instance = p_instance->scenario->instance_data[swap_with_index].instance;
		swapped_instance->array_index = p_instance->array_index; //swap
		p_instance->scenario->instance_data[p_instance->array_index] = p_instance->scenario->instance_data[swap_with_index];
		p_instance->scenario->instance_aabbs[p_instance->array_index] = p_instance->scenario->instance_aabbs[swap_with_index];

		if (swapped_instance->visibility_index != -1) {
			swapped_instance->scenario->instance_visibility[swapped_instance->visibility_index].array_index = swapped_instance->array_index;
		}

		for (Instance *E : swapped_instance->visibility_dependencies) {
			Instance *dep_instance = E;
			if (dep_instance != p_instance && dep_instance->array_index != -1) {
				dep_instance->scenario->instance_data[dep_instance->array_index].parent_array_index = swapped_instance->array_index;
			}
		}
	}

	// pop last
	p_instance->scenario->instance_data.pop_back();
	p_instance->scenario->instance_aabbs.pop_back();
	_scenario_vsm_caster_remove(p_instance->scenario, p_instance);

	//uninitialize
	p_instance->array_index = -1;
	if ((1 << p_instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK) {
		// Clear these now because the InstanceData containing the dirty flags is gone
		InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(p_instance->base_data);
		ERR_FAIL_NULL(geom->geometry_instance);

		geom->geometry_instance->clear_light_instances();
		geom->geometry_instance->pair_reflection_probe_instances(nullptr, 0);
		geom->geometry_instance->pair_decal_instances(nullptr, 0);
		geom->geometry_instance->pair_voxel_gi_instances(nullptr, 0);
	}

	for (Instance *E : p_instance->visibility_dependencies) {
		Instance *dep_instance = E;
		if (dep_instance->array_index != -1) {
			dep_instance->scenario->instance_data[dep_instance->array_index].parent_array_index = -1;
			if ((1 << dep_instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK) {
				dep_instance->scenario->instance_data[dep_instance->array_index].instance_geometry->set_parent_fade_alpha(1.0f);
			}
		}
	}

	_update_instance_visibility_dependencies(p_instance);
}

void RendererSceneCull::_update_instance_aabb(Instance *p_instance) const {
	AABB new_aabb;

	ERR_FAIL_COND(p_instance->base_type != RSE::INSTANCE_NONE && !p_instance->base.is_valid());

	switch (p_instance->base_type) {
		case RSE::INSTANCE_NONE: {
			// do nothing
		} break;
		case RSE::INSTANCE_MESH: {
			const AABB mesh_aabb = RSG::mesh_storage->mesh_get_aabb(p_instance->base, p_instance->skeleton);
			if (p_instance->spline_deform_active) {
				// GodotNext: spline_meshes (#161). Keep axis_min/axis_max/max_stretch synchronized with the
				// undeformed base mesh AABB and compute a tight 16-sample swept AABB for CPU culling.
				SplineDeformPose updated = p_instance->spline_deform;
				spline_deform_apply_mesh_aabb(updated, mesh_aabb);
				if (updated != p_instance->spline_deform) {
					p_instance->spline_deform = updated;
					p_instance->spline_deform_generation++;
					if (p_instance->base_data != nullptr) {
						InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(p_instance->base_data);
						if (geom->geometry_instance != nullptr) {
							geom->geometry_instance->set_spline_deform(true, p_instance->spline_deform, p_instance->spline_deform_generation);
						}
					}
					if (RSG::virtual_mesh_storage != nullptr && p_instance->virtual_record != UINT32_MAX) {
						RSG::virtual_mesh_storage->instance_record_set_spline_deform(p_instance->virtual_record, true, p_instance->spline_deform, false);
					}
				}
			}
			if (p_instance->custom_aabb) {
				new_aabb = *p_instance->custom_aabb;
			} else if (p_instance->spline_deform_active) {
				new_aabb = spline_deform_compute_swept_aabb(p_instance->spline_deform, mesh_aabb);
			} else {
				new_aabb = mesh_aabb;
				// GodotNext: nextgeo_foliage_instancing (#151). Merge assembly leaf AABBs when enabled.
				if (RSG::virtual_mesh_storage != nullptr && RSG::virtual_mesh_storage->are_assemblies_enabled() && RSG::virtual_mesh_storage->mesh_has_assembly(p_instance->base)) {
					const AABB asm_aabb = RSG::virtual_mesh_storage->mesh_get_assembly_local_aabb(p_instance->base);
					if (asm_aabb.has_surface()) {
						new_aabb = new_aabb.has_surface() ? new_aabb.merge(asm_aabb) : asm_aabb;
					}
				}
			}

		} break;

		case RSE::INSTANCE_MULTIMESH: {
			if (p_instance->custom_aabb) {
				new_aabb = *p_instance->custom_aabb;
			} else {
				new_aabb = RSG::mesh_storage->multimesh_get_aabb(p_instance->base);
				if (RSG::virtual_mesh_storage != nullptr && RSG::virtual_mesh_storage->are_assemblies_enabled()) {
					const RID mm_mesh = RSG::mesh_storage->multimesh_get_mesh(p_instance->base);
					if (mm_mesh.is_valid() && RSG::virtual_mesh_storage->mesh_has_assembly(mm_mesh)) {
						const AABB asm_aabb = RSG::virtual_mesh_storage->mesh_get_assembly_local_aabb(mm_mesh);
						if (asm_aabb.has_surface()) {
							const int elem_count = RSG::mesh_storage->multimesh_get_instance_count(p_instance->base);
							if (elem_count > 0) {
								for (int e = 0; e < elem_count; e++) {
									const Transform3D et = RSG::mesh_storage->multimesh_instance_get_transform(p_instance->base, e);
									const AABB ea = et.xform(asm_aabb);
									new_aabb = new_aabb.has_surface() ? new_aabb.merge(ea) : ea;
								}
							} else if (new_aabb.has_surface()) {
								new_aabb = new_aabb.merge(asm_aabb);
							} else {
								new_aabb = asm_aabb;
							}
						}
					}
				}
			}

		} break;
		case RSE::INSTANCE_PARTICLES: {
			if (p_instance->custom_aabb) {
				new_aabb = *p_instance->custom_aabb;
			} else {
				new_aabb = RSG::particles_storage->particles_get_aabb(p_instance->base);
			}

		} break;
		case RSE::INSTANCE_PARTICLES_COLLISION: {
			new_aabb = RSG::particles_storage->particles_collision_get_aabb(p_instance->base);

		} break;
		case RSE::INSTANCE_FOG_VOLUME: {
			new_aabb = RSG::fog->fog_volume_get_aabb(p_instance->base);
		} break;
		case RSE::INSTANCE_VISIBLITY_NOTIFIER: {
			new_aabb = RSG::utilities->visibility_notifier_get_aabb(p_instance->base);
		} break;
		case RSE::INSTANCE_LIGHT: {
			new_aabb = RSG::light_storage->light_get_aabb(p_instance->base);

		} break;
		case RSE::INSTANCE_REFLECTION_PROBE: {
			new_aabb = RSG::light_storage->reflection_probe_get_aabb(p_instance->base);

		} break;
		case RSE::INSTANCE_DECAL: {
			new_aabb = RSG::texture_storage->decal_get_aabb(p_instance->base);

		} break;
		case RSE::INSTANCE_VOXEL_GI: {
			new_aabb = RSG::gi->voxel_gi_get_bounds(p_instance->base);

		} break;
		case RSE::INSTANCE_LIGHTMAP: {
			new_aabb = RSG::light_storage->lightmap_get_aabb(p_instance->base);

		} break;
		default: {
		}
	}

	if (p_instance->extra_margin) {
		new_aabb.grow_by(p_instance->extra_margin);
	}
	// GodotNext: nextgeo_displacement (#150, plan §21.4 N11). Inflate cull bounds by max displacement magnitude.
	p_instance->displacement_bound = _instance_displacement_bound(p_instance);
	if (p_instance->displacement_bound > 0.0f) {
		new_aabb.grow_by(p_instance->displacement_bound);
	}
	// GodotNext: nextgeo_vertex_offset (#164, plan §21.4 N5). Inflate CPU frustum & VSM invalidation bounds by vertex_offset_max.
	p_instance->vertex_offset_bound = _instance_vertex_offset_bound(p_instance);
	if (p_instance->vertex_offset_bound > 0.0f) {
		new_aabb.grow_by(p_instance->vertex_offset_bound);
	}
	// GodotNext: nextgeo_foliage_wind (#152, plan §21.4 N10). Inflate CPU frustum & VSM dynamic invalidation bounds by declared max_sway.
	p_instance->wind_bound = _instance_wind_bound(p_instance);
	if (p_instance->wind_bound > 0.0f) {
		new_aabb.grow_by(p_instance->wind_bound);
	}

	p_instance->aabb = new_aabb;
}

void RendererSceneCull::_update_instance_lightmap_captures(Instance *p_instance) const {
	bool first_set = p_instance->lightmap_sh.is_empty();
	p_instance->lightmap_sh.resize(9); //using SH
	p_instance->lightmap_target_sh.resize(9); //using SH
	Color *instance_sh = p_instance->lightmap_target_sh.ptrw();
	bool inside = false;
	Color accum_sh[9];
	float accum_blend = 0.0;

	InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(p_instance->base_data);
	// Don't blend if only one lightmap affects the dynamic object.
	// This prevents ambient light from being pure black until the object has fully entered the LightmapGI's AABB.
	const bool use_blending = geom->lightmap_captures.size() >= 2;

	for (Instance *E : geom->lightmap_captures) {
		Instance *lightmap = E;

		bool interior = RSG::light_storage->lightmap_is_interior(lightmap->base);

		if (inside && !interior) {
			continue; //we are inside, ignore exteriors
		}

		Transform3D to_bounds = lightmap->transform.affine_inverse();
		Vector3 center = p_instance->transform.xform(p_instance->aabb.get_center()); //use aabb center

		Vector3 lm_pos = to_bounds.xform(center);

		AABB bounds = RSG::light_storage->lightmap_get_aabb(lightmap->base);

		Color sh[9];
		RSG::light_storage->lightmap_tap_sh_light(lightmap->base, lm_pos, sh);

		//rotate it
		Basis rot = lightmap->transform.basis.orthonormalized();
		for (int i = 0; i < 3; i++) {
			real_t csh[9];
			for (int j = 0; j < 9; j++) {
				csh[j] = sh[j][i];
			}
			rot.rotate_sh(csh);
			for (int j = 0; j < 9; j++) {
				sh[j][i] = csh[j];
			}
		}

		Vector3 inner_pos = ((lm_pos - bounds.position) / bounds.size) * 2.0 - Vector3(1.0, 1.0, 1.0);

		real_t blend = 1.0;
		if (use_blending) {
			blend = MAX(Math::abs(inner_pos.x), MAX(Math::abs(inner_pos.y), Math::abs(inner_pos.z)));
			// Make blend more rounded.
			blend = Math::lerp(inner_pos.length(), blend, blend);
			blend *= blend;
			blend = MAX(0.0, 1.0 - blend);
		}

		if (interior && !inside) {
			//do not blend, just replace
			for (int j = 0; j < 9; j++) {
				accum_sh[j] = sh[j] * blend;
			}
			accum_blend = blend;
			inside = true;
		} else {
			for (int j = 0; j < 9; j++) {
				accum_sh[j] += sh[j] * blend;
			}
			accum_blend += blend;
		}
	}

	if (accum_blend > 0.0) {
		for (int j = 0; j < 9; j++) {
			instance_sh[j] = accum_sh[j] / accum_blend;
			if (first_set) {
				p_instance->lightmap_sh.write[j] = instance_sh[j];
			}
		}
	}

	ERR_FAIL_NULL(geom->geometry_instance);
	geom->geometry_instance->set_lightmap_capture(p_instance->lightmap_sh.ptr());
}

void RendererSceneCull::_light_instance_setup_directional_shadow(int p_shadow_index, Instance *p_instance, const Transform3D p_cam_transform, const Projection &p_cam_projection, bool p_cam_orthogonal, bool p_cam_vaspect) {
	// For later tight culling, the light culler needs to know the details of the directional light.
	light_culler->prepare_directional_light_begin(p_instance, p_shadow_index);

	InstanceLightData *light = static_cast<InstanceLightData *>(p_instance->base_data);

	Transform3D light_transform = p_instance->transform;
	light_transform.orthonormalize(); //scale does not count on lights

	real_t max_distance = p_cam_projection.get_z_far();
	real_t shadow_max = RSG::light_storage->light_get_param(p_instance->base, RSE::LIGHT_PARAM_SHADOW_MAX_DISTANCE);
	if (shadow_max > 0 && !p_cam_orthogonal) { //its impractical (and leads to unwanted behaviors) to set max distance in orthogonal camera
		max_distance = MIN(shadow_max, max_distance);
	}
	max_distance = MAX(max_distance, p_cam_projection.get_z_near() + 0.001);
	real_t min_distance = MIN(p_cam_projection.get_z_near(), max_distance);

	real_t pancake_size = RSG::light_storage->light_get_param(p_instance->base, RSE::LIGHT_PARAM_SHADOW_PANCAKE_SIZE);

	real_t range = max_distance - min_distance;

	int splits = 0;
	switch (RSG::light_storage->light_directional_get_shadow_mode(p_instance->base)) {
		case RSE::LIGHT_DIRECTIONAL_SHADOW_ORTHOGONAL:
			splits = 1;
			break;
		case RSE::LIGHT_DIRECTIONAL_SHADOW_PARALLEL_2_SPLITS:
			splits = 2;
			break;
		case RSE::LIGHT_DIRECTIONAL_SHADOW_PARALLEL_4_SPLITS:
			splits = 4;
			break;
	}

	real_t distances[5];

	distances[0] = min_distance;
	for (int i = 0; i < splits; i++) {
		distances[i + 1] = min_distance + RSG::light_storage->light_get_param(p_instance->base, RSE::LightParam(RSE::LIGHT_PARAM_SHADOW_SPLIT_1_OFFSET + i)) * range;
	};

	distances[splits] = max_distance;

	real_t texture_size = RSG::light_storage->get_directional_light_shadow_size(light->instance);

	bool overlap = RSG::light_storage->light_directional_get_blend_splits(p_instance->base);

	cull.shadow_count = p_shadow_index + 1;
	cull.shadows[p_shadow_index].cascade_count = splits;
	cull.shadows[p_shadow_index].light_instance = light->instance;
	cull.shadows[p_shadow_index].caster_mask = RSG::light_storage->light_get_shadow_caster_mask(p_instance->base);

	for (int i = 0; i < splits; i++) {
		RENDER_TIMESTAMP("Cull DirectionalLight3D, Split " + itos(i));

		// setup a camera matrix for that range!
		Projection camera_matrix;

		real_t aspect = p_cam_projection.get_aspect();

		if (p_cam_orthogonal) {
			Vector2 vp_he = p_cam_projection.get_viewport_half_extents();

			camera_matrix.set_orthogonal(vp_he.y * 2.0, aspect, distances[(i == 0 || !overlap) ? i : i - 1], distances[i + 1], false);
		} else {
			real_t fov = p_cam_projection.get_fov(); //this is actually yfov, because set aspect tries to keep it
			camera_matrix.set_perspective(fov, aspect, distances[(i == 0 || !overlap) ? i : i - 1], distances[i + 1], true);
		}

		Vector<Plane> receiver_frustum_planes = camera_matrix.get_projection_planes(p_cam_transform);

		//obtain the frustum endpoints
		Vector3 endpoints[8]; // frustum plane endpoints
		bool res = camera_matrix.get_endpoints(p_cam_transform, endpoints);
		ERR_CONTINUE(!res);

		light_culler->prepare_directional_light_cascade(p_shadow_index, i, receiver_frustum_planes, endpoints);

		// obtain the light frustum ranges (given endpoints)

		Transform3D transform = light_transform; //discard scale and stabilize light

		Vector3 x_vec = transform.basis.get_column(Vector3::AXIS_X).normalized();
		Vector3 y_vec = transform.basis.get_column(Vector3::AXIS_Y).normalized();
		Vector3 z_vec = transform.basis.get_column(Vector3::AXIS_Z).normalized();
		//z_vec points against the camera, like in default opengl

		real_t x_min = 0.f, x_max = 0.f;
		real_t y_min = 0.f, y_max = 0.f;
		real_t z_min = 0.f, z_max = 0.f;

		// FIXME: z_max_cam is defined, computed, but not used below when setting up
		// ortho_camera. Commented out for now to fix warnings but should be investigated.
		real_t x_min_cam = 0.f, x_max_cam = 0.f;
		real_t y_min_cam = 0.f, y_max_cam = 0.f;
		real_t z_min_cam = 0.f;
		//real_t z_max_cam = 0.f;

		//real_t bias_scale = 1.0;
		//real_t aspect_bias_scale = 1.0;

		//used for culling

		for (int j = 0; j < 8; j++) {
			real_t d_x = x_vec.dot(endpoints[j]);
			real_t d_y = y_vec.dot(endpoints[j]);
			real_t d_z = z_vec.dot(endpoints[j]);

			if (j == 0 || d_x < x_min) {
				x_min = d_x;
			}
			if (j == 0 || d_x > x_max) {
				x_max = d_x;
			}

			if (j == 0 || d_y < y_min) {
				y_min = d_y;
			}
			if (j == 0 || d_y > y_max) {
				y_max = d_y;
			}

			if (j == 0 || d_z < z_min) {
				z_min = d_z;
			}
			if (j == 0 || d_z > z_max) {
				z_max = d_z;
			}
		}

		real_t radius = 0;
		real_t soft_shadow_expand = 0;
		Vector3 center;

		{
			//camera viewport stuff

			for (int j = 0; j < 8; j++) {
				center += endpoints[j];
			}
			center /= 8.0;

			//center=x_vec*(x_max-x_min)*0.5 + y_vec*(y_max-y_min)*0.5 + z_vec*(z_max-z_min)*0.5;

			for (int j = 0; j < 8; j++) {
				real_t d = center.distance_to(endpoints[j]);
				if (d > radius) {
					radius = d;
				}
			}

			radius *= texture_size / (texture_size - 2.0); //add a texel by each side

			z_min_cam = z_vec.dot(center) - radius;

			{
				float soft_shadow_angle = RSG::light_storage->light_get_param(p_instance->base, RSE::LIGHT_PARAM_SIZE);

				if (soft_shadow_angle > 0.0) {
					float z_range = (z_vec.dot(center) + radius + pancake_size) - z_min_cam;
					soft_shadow_expand = Math::tan(Math::deg_to_rad(soft_shadow_angle)) * z_range;

					x_max += soft_shadow_expand;
					y_max += soft_shadow_expand;

					x_min -= soft_shadow_expand;
					y_min -= soft_shadow_expand;
				}
			}

			// This trick here is what stabilizes the shadow (make potential jaggies to not move)
			// at the cost of some wasted resolution. Still, the quality increase is very well worth it.
			const real_t unit = (radius + soft_shadow_expand) * 4.0 / texture_size;
			x_max_cam = Math::snapped(x_vec.dot(center) + radius + soft_shadow_expand, unit);
			x_min_cam = Math::snapped(x_vec.dot(center) - radius - soft_shadow_expand, unit);
			y_max_cam = Math::snapped(y_vec.dot(center) + radius + soft_shadow_expand, unit);
			y_min_cam = Math::snapped(y_vec.dot(center) - radius - soft_shadow_expand, unit);
		}

		//now that we know all ranges, we can proceed to make the light frustum planes, for culling octree

		Vector<Plane> light_frustum_planes;
		light_frustum_planes.resize(6);

		//right/left
		light_frustum_planes.write[0] = Plane(x_vec, x_max);
		light_frustum_planes.write[1] = Plane(-x_vec, -x_min);
		//top/bottom
		light_frustum_planes.write[2] = Plane(y_vec, y_max);
		light_frustum_planes.write[3] = Plane(-y_vec, -y_min);
		//near/far
		light_frustum_planes.write[4] = Plane(z_vec, z_max + 1e6);
		light_frustum_planes.write[5] = Plane(-z_vec, -z_min); // z_min is ok, since casters further than far-light plane are not needed

		// a pre pass will need to be needed to determine the actual z-near to be used

		z_max = z_vec.dot(center) + radius + pancake_size;

		{
			Projection ortho_camera;
			real_t half_x = (x_max_cam - x_min_cam) * 0.5;
			real_t half_y = (y_max_cam - y_min_cam) * 0.5;

			ortho_camera.set_orthogonal(-half_x, half_x, -half_y, half_y, 0, (z_max - z_min_cam));

			Vector2 uv_scale(1.0 / (x_max_cam - x_min_cam), 1.0 / (y_max_cam - y_min_cam));

			Transform3D ortho_transform;
			ortho_transform.basis = transform.basis;
			ortho_transform.origin = x_vec * (x_min_cam + half_x) + y_vec * (y_min_cam + half_y) + z_vec * z_max;

			cull.shadows[p_shadow_index].cascades[i].frustum = Frustum(light_frustum_planes);
			cull.shadows[p_shadow_index].cascades[i].projection = ortho_camera;
			cull.shadows[p_shadow_index].cascades[i].transform = ortho_transform;
			cull.shadows[p_shadow_index].cascades[i].zfar = z_max - z_min_cam;
			cull.shadows[p_shadow_index].cascades[i].split = distances[i + 1];
			cull.shadows[p_shadow_index].cascades[i].shadow_texel_size = radius * 2.0 / texture_size;
			cull.shadows[p_shadow_index].cascades[i].bias_scale = (z_max - z_min_cam);
			cull.shadows[p_shadow_index].cascades[i].range_begin = z_max - z_vec.dot(p_cam_transform.origin);
			cull.shadows[p_shadow_index].cascades[i].uv_scale = uv_scale;
		}
	}
}

bool RendererSceneCull::_light_instance_update_shadow(Instance *p_instance, const Transform3D p_cam_transform, const Projection &p_cam_projection, bool p_cam_orthogonal, bool p_cam_vaspect, RID p_shadow_atlas, Scenario *p_scenario, float p_screen_mesh_lod_threshold, uint32_t p_visible_layers) {
	InstanceLightData *light = static_cast<InstanceLightData *>(p_instance->base_data);

	Transform3D light_transform = p_instance->transform;
	light_transform.orthonormalize(); //scale does not count on lights

	bool animated_material_found = false;

	switch (RSG::light_storage->light_get_type(p_instance->base)) {
		case RSE::LIGHT_DIRECTIONAL: {
		} break;
		case RSE::LIGHT_OMNI: {
			RSE::LightOmniShadowMode shadow_mode = RSG::light_storage->light_omni_get_shadow_mode(p_instance->base);

			if (shadow_mode == RSE::LIGHT_OMNI_SHADOW_DUAL_PARABOLOID || !RSG::light_storage->light_instances_can_render_shadow_cube()) {
				if (max_shadows_used + 2 > MAX_UPDATE_SHADOWS) {
					return true;
				}
				for (int i = 0; i < 2; i++) {
					//using this one ensures that raster deferred will have it
					RENDER_TIMESTAMP("Cull OmniLight3D Shadow Paraboloid, Half " + itos(i));

					real_t radius = RSG::light_storage->light_get_param(p_instance->base, RSE::LIGHT_PARAM_RANGE);

					real_t z = i == 0 ? -1 : 1;
					Vector<Plane> planes;
					planes.resize(6);
					planes.write[0] = light_transform.xform(Plane(Vector3(0, 0, z), radius));
					planes.write[1] = light_transform.xform(Plane(Vector3(1, 0, z).normalized(), radius));
					planes.write[2] = light_transform.xform(Plane(Vector3(-1, 0, z).normalized(), radius));
					planes.write[3] = light_transform.xform(Plane(Vector3(0, 1, z).normalized(), radius));
					planes.write[4] = light_transform.xform(Plane(Vector3(0, -1, z).normalized(), radius));
					planes.write[5] = light_transform.xform(Plane(Vector3(0, 0, -z), 0));

					instance_shadow_cull_result.clear();

					Vector<Vector3> points = Geometry3D::compute_convex_mesh_points(&planes[0], planes.size());

					struct CullConvex {
						PagedArray<Instance *> *result;
						_FORCE_INLINE_ bool operator()(void *p_data) {
							Instance *p_instance = (Instance *)p_data;
							result->push_back(p_instance);
							return false;
						}
					};

					CullConvex cull_convex;
					cull_convex.result = &instance_shadow_cull_result;

					p_scenario->indexers[Scenario::INDEXER_GEOMETRY].convex_query(planes.ptr(), planes.size(), points.ptr(), points.size(), cull_convex);

					RendererSceneRender::RenderShadowData &shadow_data = render_shadow_data[max_shadows_used++];

					if (!light->is_shadow_update_full()) {
						light_culler->cull_regular_light(instance_shadow_cull_result);
					}

					for (int j = 0; j < (int)instance_shadow_cull_result.size(); j++) {
						Instance *instance = instance_shadow_cull_result[j];
						const bool is_inactive_particle = (instance->base_type == RSE::INSTANCE_PARTICLES) && RSG::particles_storage->particles_is_inactive(instance->base);
						if (!instance->visible || !((1 << instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK) || !static_cast<InstanceGeometryData *>(instance->base_data)->can_cast_shadows || !(p_visible_layers & instance->layer_mask & RSG::light_storage->light_get_shadow_caster_mask(p_instance->base)) || is_inactive_particle) {
							continue;
						} else {
							if (static_cast<InstanceGeometryData *>(instance->base_data)->material_is_animated) {
								animated_material_found = true;
							}

							if (instance->mesh_instance.is_valid()) {
								RSG::mesh_storage->mesh_instance_check_for_update(instance->mesh_instance);
							}
						}

						shadow_data.instances.push_back(static_cast<InstanceGeometryData *>(instance->base_data)->geometry_instance);
					}

					RSG::mesh_storage->update_mesh_instances();

					RSG::light_storage->light_instance_set_shadow_transform(light->instance, Projection(), light_transform, radius, 0, i, 0);
					shadow_data.light = light->instance;
					shadow_data.pass = i;
				}
			} else { //shadow cube

				if (max_shadows_used + 6 > MAX_UPDATE_SHADOWS) {
					return true;
				}

				real_t radius = RSG::light_storage->light_get_param(p_instance->base, RSE::LIGHT_PARAM_RANGE);
				real_t z_near = MIN(0.025f, radius);
				Projection cm;
				cm.set_perspective(90, 1, z_near, radius);

				for (int i = 0; i < 6; i++) {
					RENDER_TIMESTAMP("Cull OmniLight3D Shadow Cube, Side " + itos(i));
					//using this one ensures that raster deferred will have it

					static const Vector3 view_normals[6] = {
						Vector3(+1, 0, 0),
						Vector3(-1, 0, 0),
						Vector3(0, -1, 0),
						Vector3(0, +1, 0),
						Vector3(0, 0, +1),
						Vector3(0, 0, -1)
					};
					static const Vector3 view_up[6] = {
						Vector3(0, -1, 0),
						Vector3(0, -1, 0),
						Vector3(0, 0, -1),
						Vector3(0, 0, +1),
						Vector3(0, -1, 0),
						Vector3(0, -1, 0)
					};

					Transform3D xform = light_transform * Transform3D().looking_at(view_normals[i], view_up[i]);

					Vector<Plane> planes = cm.get_projection_planes(xform);

					instance_shadow_cull_result.clear();

					Vector<Vector3> points = Geometry3D::compute_convex_mesh_points(&planes[0], planes.size());

					struct CullConvex {
						PagedArray<Instance *> *result;
						_FORCE_INLINE_ bool operator()(void *p_data) {
							Instance *p_instance = (Instance *)p_data;
							result->push_back(p_instance);
							return false;
						}
					};

					CullConvex cull_convex;
					cull_convex.result = &instance_shadow_cull_result;

					p_scenario->indexers[Scenario::INDEXER_GEOMETRY].convex_query(planes.ptr(), planes.size(), points.ptr(), points.size(), cull_convex);

					RendererSceneRender::RenderShadowData &shadow_data = render_shadow_data[max_shadows_used++];

					if (!light->is_shadow_update_full()) {
						light_culler->cull_regular_light(instance_shadow_cull_result);
					}

					for (int j = 0; j < (int)instance_shadow_cull_result.size(); j++) {
						Instance *instance = instance_shadow_cull_result[j];
						const bool is_inactive_particle = (instance->base_type == RSE::INSTANCE_PARTICLES) && RSG::particles_storage->particles_is_inactive(instance->base);
						if (!instance->visible || !((1 << instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK) || !static_cast<InstanceGeometryData *>(instance->base_data)->can_cast_shadows || !(p_visible_layers & instance->layer_mask & RSG::light_storage->light_get_shadow_caster_mask(p_instance->base)) || is_inactive_particle) {
							continue;
						} else {
							if (static_cast<InstanceGeometryData *>(instance->base_data)->material_is_animated) {
								animated_material_found = true;
							}
							if (instance->mesh_instance.is_valid()) {
								RSG::mesh_storage->mesh_instance_check_for_update(instance->mesh_instance);
							}
						}

						shadow_data.instances.push_back(static_cast<InstanceGeometryData *>(instance->base_data)->geometry_instance);
					}

					RSG::mesh_storage->update_mesh_instances();
					RSG::light_storage->light_instance_set_shadow_transform(light->instance, cm, xform, radius, 0, i, 0);

					shadow_data.light = light->instance;
					shadow_data.pass = i;
				}

				//restore the regular DP matrix
				//RSG::light_storage->light_instance_set_shadow_transform(light->instance, Projection(), light_transform, radius, 0, 0, 0);
			}

		} break;
		case RSE::LIGHT_SPOT: {
			RENDER_TIMESTAMP("Cull SpotLight3D Shadow");

			if (max_shadows_used + 1 > MAX_UPDATE_SHADOWS) {
				return true;
			}

			real_t radius = RSG::light_storage->light_get_param(p_instance->base, RSE::LIGHT_PARAM_RANGE);
			real_t angle = RSG::light_storage->light_get_param(p_instance->base, RSE::LIGHT_PARAM_SPOT_ANGLE);
			real_t z_near = MIN(0.025f, radius);

			Projection cm;
			cm.set_perspective(angle * 2.0, 1.0, z_near, radius);

			Vector<Plane> planes = cm.get_projection_planes(light_transform);

			instance_shadow_cull_result.clear();

			Vector<Vector3> points = Geometry3D::compute_convex_mesh_points(&planes[0], planes.size());

			struct CullConvex {
				PagedArray<Instance *> *result;
				_FORCE_INLINE_ bool operator()(void *p_data) {
					Instance *p_instance = (Instance *)p_data;
					result->push_back(p_instance);
					return false;
				}
			};

			CullConvex cull_convex;
			cull_convex.result = &instance_shadow_cull_result;

			p_scenario->indexers[Scenario::INDEXER_GEOMETRY].convex_query(planes.ptr(), planes.size(), points.ptr(), points.size(), cull_convex);

			RendererSceneRender::RenderShadowData &shadow_data = render_shadow_data[max_shadows_used++];

			if (!light->is_shadow_update_full()) {
				light_culler->cull_regular_light(instance_shadow_cull_result);
			}

			for (int j = 0; j < (int)instance_shadow_cull_result.size(); j++) {
				Instance *instance = instance_shadow_cull_result[j];
				const bool is_inactive_particle = (instance->base_type == RSE::INSTANCE_PARTICLES) && RSG::particles_storage->particles_is_inactive(instance->base);
				if (!instance->visible || !((1 << instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK) || !static_cast<InstanceGeometryData *>(instance->base_data)->can_cast_shadows || !(p_visible_layers & instance->layer_mask & RSG::light_storage->light_get_shadow_caster_mask(p_instance->base)) || is_inactive_particle) {
					continue;
				} else {
					if (static_cast<InstanceGeometryData *>(instance->base_data)->material_is_animated) {
						animated_material_found = true;
					}

					if (instance->mesh_instance.is_valid()) {
						RSG::mesh_storage->mesh_instance_check_for_update(instance->mesh_instance);
					}
				}
				shadow_data.instances.push_back(static_cast<InstanceGeometryData *>(instance->base_data)->geometry_instance);
			}

			RSG::mesh_storage->update_mesh_instances();

			RSG::light_storage->light_instance_set_shadow_transform(light->instance, cm, light_transform, radius, 0, 0, 0);
			shadow_data.light = light->instance;
			shadow_data.pass = 0;

		} break;
		case RSE::LIGHT_AREA: {
			if (max_shadows_used + 1 > MAX_UPDATE_SHADOWS) {
				return true;
			}
			RENDER_TIMESTAMP("Cull AreaLight3D Shadow Paraboloid");

			real_t radius = RSG::light_storage->light_get_param(p_instance->base, RSE::LIGHT_PARAM_RANGE);
			Vector2 half_size = RSG::light_storage->light_area_get_size(p_instance->base) / 2.0;

			real_t z = -1;
			Vector<Plane> planes;
			planes.resize(6);
			planes.write[0] = light_transform.xform(Plane(Vector3(0, 0, z), radius));
			planes.write[1] = light_transform.xform(Plane(Vector3(1, 0, 0).normalized(), radius + half_size.x));
			planes.write[2] = light_transform.xform(Plane(Vector3(-1, 0, 0).normalized(), radius + half_size.x));
			planes.write[3] = light_transform.xform(Plane(Vector3(0, 1, 0).normalized(), radius + half_size.y));
			planes.write[4] = light_transform.xform(Plane(Vector3(0, -1, 0).normalized(), radius + half_size.y));
			planes.write[5] = light_transform.xform(Plane(Vector3(0, 0, -z), 0));

			instance_shadow_cull_result.clear();

			Vector<Vector3> points = Geometry3D::compute_convex_mesh_points(&planes[0], planes.size());

			struct CullConvex {
				PagedArray<Instance *> *result;
				_FORCE_INLINE_ bool operator()(void *p_data) {
					Instance *p_instance = (Instance *)p_data;
					result->push_back(p_instance);
					return false;
				}
			};

			CullConvex cull_convex;
			cull_convex.result = &instance_shadow_cull_result;

			p_scenario->indexers[Scenario::INDEXER_GEOMETRY].convex_query(planes.ptr(), planes.size(), points.ptr(), points.size(), cull_convex);

			RendererSceneRender::RenderShadowData &shadow_data = render_shadow_data[max_shadows_used++];

			if (!light->is_shadow_update_full()) {
				light_culler->cull_regular_light(instance_shadow_cull_result);
			}

			for (int j = 0; j < (int)instance_shadow_cull_result.size(); j++) {
				Instance *instance = instance_shadow_cull_result[j];
				const bool is_inactive_particle = (instance->base_type == RSE::INSTANCE_PARTICLES) && RSG::particles_storage->particles_is_inactive(instance->base);
				if (!instance->visible || !((1 << instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK) || !static_cast<InstanceGeometryData *>(instance->base_data)->can_cast_shadows || !(p_visible_layers & instance->layer_mask & RSG::light_storage->light_get_shadow_caster_mask(p_instance->base)) || is_inactive_particle) {
					continue;
				} else {
					if (static_cast<InstanceGeometryData *>(instance->base_data)->material_is_animated) {
						animated_material_found = true;
					}

					if (instance->mesh_instance.is_valid()) {
						RSG::mesh_storage->mesh_instance_check_for_update(instance->mesh_instance);
					}
				}

				shadow_data.instances.push_back(static_cast<InstanceGeometryData *>(instance->base_data)->geometry_instance);
			}

			RSG::mesh_storage->update_mesh_instances();

			RSG::light_storage->light_instance_set_shadow_transform(light->instance, Projection(), light_transform, radius, 0, 0, 0);
			shadow_data.light = light->instance;
			shadow_data.pass = 0;
		}
	}

	return animated_material_found;
}

void RendererSceneCull::render_camera(const Ref<RenderSceneBuffers> &p_render_buffers, RID p_camera, RID p_scenario, RID p_viewport, Size2 p_viewport_size, uint32_t p_jitter_phase_count, float p_screen_mesh_lod_threshold, RID p_shadow_atlas, float p_window_output_max_value, RenderingServerTypes::RenderInfo *r_render_info) {
#ifndef _3D_DISABLED

	Camera *camera = camera_owner.get_or_null(p_camera);
	ERR_FAIL_NULL(camera);

	Vector2 jitter;
	float taa_frame_count = 0.0f;
	if (p_jitter_phase_count > 0) {
		uint32_t current_jitter_count = camera_jitter_array.size();
		if (p_jitter_phase_count != current_jitter_count) {
			// Resize the jitter array and fill it with the pre-computed Halton sequence.
			camera_jitter_array.resize(p_jitter_phase_count);

			for (uint32_t i = current_jitter_count; i < p_jitter_phase_count; i++) {
				camera_jitter_array[i].x = get_halton_value(i, 2);
				camera_jitter_array[i].y = get_halton_value(i, 3);
			}
		}

		jitter = camera_jitter_array[RSG::rasterizer->get_frame_number() % p_jitter_phase_count] / p_viewport_size;
		taa_frame_count = float(RSG::rasterizer->get_frame_number() % p_jitter_phase_count);
	}

	RendererSceneRender::CameraData camera_data;

	// Setup Camera(s)
	// Normal camera
	Transform3D transform = camera->transform;
	bool vaspect = camera->vaspect;
	bool is_orthogonal = false;

	switch (camera->type) {
		case Camera::ORTHOGONAL: {
			Projection projection;
			projection.set_orthogonal(
					camera->size,
					p_viewport_size.width / (float)p_viewport_size.height,
					camera->znear,
					camera->zfar,
					camera->vaspect);
			is_orthogonal = true;

			camera->offsets.resize(1);
			camera->offsets[0] = Transform3D();
			camera->projections.resize(1);
			camera->projections[0] = projection;
		} break;
		case Camera::PERSPECTIVE: {
			Projection projection;
			projection.set_perspective(
					camera->fov,
					p_viewport_size.width / (float)p_viewport_size.height,
					camera->znear,
					camera->zfar,
					camera->vaspect);

			camera->offsets.resize(1);
			camera->offsets[0] = Transform3D();
			camera->projections.resize(1);
			camera->projections[0] = projection;
		} break;
		case Camera::FRUSTUM: {
			Projection projection;
			projection.set_frustum(
					camera->size,
					p_viewport_size.width / (float)p_viewport_size.height,
					camera->offset,
					camera->znear,
					camera->zfar,
					camera->vaspect);

			camera->offsets.resize(1);
			camera->offsets[0] = Transform3D();
			camera->projections.resize(1);
			camera->projections[0] = projection;
		} break;
		case Camera::XR:
			break;
	}

	for (const Projection &projection : camera->projections) {
		is_orthogonal |= projection.is_orthogonal();
	}

	if (camera->projections.size() == 1) {
		camera_data.set_camera(transform * camera->offsets[0], camera->projections[0], is_orthogonal, vaspect, jitter, taa_frame_count, camera->visible_layers);
	} else if (camera->projections.size() == 2) {
		camera_data.set_multiview_camera(transform, camera->offsets, camera->projections, is_orthogonal, vaspect, camera->visible_layers);
	} else {
		ERR_FAIL_MSG("Unsupported camera setup.");
	}

	RID environment = _render_get_environment(p_camera, p_scenario);
	RID compositor = _render_get_compositor(p_camera, p_scenario);

	RENDER_TIMESTAMP("Update Occlusion Buffer")

	// For now just cull on the first camera
	RendererSceneOcclusionCull::get_singleton()->buffer_update(p_viewport, camera_data.main_transform, camera_data.main_projection, camera_data.is_orthogonal);

	_render_scene(&camera_data, p_render_buffers, environment, camera->attributes, compositor, camera->visible_layers, p_scenario, p_viewport, p_shadow_atlas, RID(), -1, p_screen_mesh_lod_threshold, p_window_output_max_value, true, r_render_info);
#endif
}

void RendererSceneCull::_visibility_cull_threaded(uint32_t p_thread, VisibilityCullData *cull_data) {
	uint32_t total_threads = WorkerThreadPool::get_singleton()->get_thread_count();
	uint32_t bin_from = p_thread * cull_data->cull_count / total_threads;
	uint32_t bin_to = (p_thread + 1 == total_threads) ? cull_data->cull_count : ((p_thread + 1) * cull_data->cull_count / total_threads);

	_visibility_cull(*cull_data, cull_data->cull_offset + bin_from, cull_data->cull_offset + bin_to);
}

void RendererSceneCull::_visibility_cull(const VisibilityCullData &cull_data, uint64_t p_from, uint64_t p_to) {
	Scenario *scenario = cull_data.scenario;
	for (unsigned int i = p_from; i < p_to; i++) {
		InstanceVisibilityData &vd = scenario->instance_visibility[i];
		InstanceData &idata = scenario->instance_data[vd.array_index];

		if (idata.parent_array_index >= 0) {
			uint32_t parent_flags = scenario->instance_data[idata.parent_array_index].flags;

			if ((parent_flags & InstanceData::FLAG_VISIBILITY_DEPENDENCY_HIDDEN) || !(parent_flags & (InstanceData::FLAG_VISIBILITY_DEPENDENCY_HIDDEN_CLOSE_RANGE | InstanceData::FLAG_VISIBILITY_DEPENDENCY_FADE_CHILDREN))) {
				idata.flags |= InstanceData::FLAG_VISIBILITY_DEPENDENCY_HIDDEN;
				idata.flags &= ~InstanceData::FLAG_VISIBILITY_DEPENDENCY_HIDDEN_CLOSE_RANGE;
				idata.flags &= ~InstanceData::FLAG_VISIBILITY_DEPENDENCY_FADE_CHILDREN;
				continue;
			}
		}

		int range_check = _visibility_range_check<true>(vd, cull_data.camera_position, cull_data.viewport_mask);

		if (range_check == -1) {
			idata.flags |= InstanceData::FLAG_VISIBILITY_DEPENDENCY_HIDDEN;
			idata.flags &= ~InstanceData::FLAG_VISIBILITY_DEPENDENCY_HIDDEN_CLOSE_RANGE;
			idata.flags &= ~InstanceData::FLAG_VISIBILITY_DEPENDENCY_FADE_CHILDREN;
		} else if (range_check == 1) {
			idata.flags &= ~InstanceData::FLAG_VISIBILITY_DEPENDENCY_HIDDEN;
			idata.flags |= InstanceData::FLAG_VISIBILITY_DEPENDENCY_HIDDEN_CLOSE_RANGE;
			idata.flags &= ~InstanceData::FLAG_VISIBILITY_DEPENDENCY_FADE_CHILDREN;
		} else {
			idata.flags &= ~InstanceData::FLAG_VISIBILITY_DEPENDENCY_HIDDEN;
			idata.flags &= ~InstanceData::FLAG_VISIBILITY_DEPENDENCY_HIDDEN_CLOSE_RANGE;
			if (range_check == 2) {
				idata.flags |= InstanceData::FLAG_VISIBILITY_DEPENDENCY_FADE_CHILDREN;
			} else {
				idata.flags &= ~InstanceData::FLAG_VISIBILITY_DEPENDENCY_FADE_CHILDREN;
			}
		}
	}
}

template <bool p_fade_check>
int RendererSceneCull::_visibility_range_check(InstanceVisibilityData &r_vis_data, const Vector3 &p_camera_pos, uint64_t p_viewport_mask) {
	float dist = p_camera_pos.distance_to(r_vis_data.position);
	float dist_min = dist;
	float dist_max = dist;
	// GodotNext: nextgeo_foliage_instancing (#151). Virtualized MultiMesh uses coarse AABB min/max
	// distance pre-test on CPU so per-element GPU distance culling in instance_cull.glsl is exact.
	if (r_vis_data.instance != nullptr && r_vis_data.instance->base_type == RSE::INSTANCE_MULTIMESH && r_vis_data.instance->virtual_record != UINT32_MAX && r_vis_data.instance->transformed_aabb.has_surface()) {
		const AABB &aabb = r_vis_data.instance->transformed_aabb;
		const Vector3 bmin = aabb.position;
		const Vector3 bmax = aabb.position + aabb.size;
		const Vector3 closest(
				CLAMP(p_camera_pos.x, bmin.x, bmax.x),
				CLAMP(p_camera_pos.y, bmin.y, bmax.y),
				CLAMP(p_camera_pos.z, bmin.z, bmax.z));
		const Vector3 farthest(
				Math::abs(p_camera_pos.x - bmin.x) > Math::abs(p_camera_pos.x - bmax.x) ? bmin.x : bmax.x,
				Math::abs(p_camera_pos.y - bmin.y) > Math::abs(p_camera_pos.y - bmax.y) ? bmin.y : bmax.y,
				Math::abs(p_camera_pos.z - bmin.z) > Math::abs(p_camera_pos.z - bmax.z) ? bmin.z : bmax.z);
		dist_min = p_camera_pos.distance_to(closest);
		dist_max = p_camera_pos.distance_to(farthest);
	}
	const RSE::VisibilityRangeFadeMode &fade_mode = r_vis_data.fade_mode;

	float begin_offset = -r_vis_data.range_begin_margin;
	float end_offset = r_vis_data.range_end_margin;

	if (fade_mode == RSE::VISIBILITY_RANGE_FADE_DISABLED && !(p_viewport_mask & r_vis_data.viewport_state)) {
		begin_offset = -begin_offset;
		end_offset = -end_offset;
	}

	if (r_vis_data.range_end > 0.0f && dist_min > r_vis_data.range_end + end_offset) {
		r_vis_data.viewport_state &= ~p_viewport_mask;
		return -1;
	} else if (r_vis_data.range_begin > 0.0f && dist_max < r_vis_data.range_begin + begin_offset) {
		r_vis_data.viewport_state &= ~p_viewport_mask;
		return 1;
	} else {
		r_vis_data.viewport_state |= p_viewport_mask;
		if (p_fade_check) {
			if (fade_mode != RSE::VISIBILITY_RANGE_FADE_DISABLED) {
				r_vis_data.children_fade_alpha = 1.0f;
				if (r_vis_data.range_end > 0.0f && dist > r_vis_data.range_end - end_offset) {
					if (fade_mode == RSE::VISIBILITY_RANGE_FADE_DEPENDENCIES) {
						r_vis_data.children_fade_alpha = MIN(1.0f, (dist - (r_vis_data.range_end - end_offset)) / (2.0f * r_vis_data.range_end_margin));
					}
					return 2;
				} else if (r_vis_data.range_begin > 0.0f && dist < r_vis_data.range_begin - begin_offset) {
					if (fade_mode == RSE::VISIBILITY_RANGE_FADE_DEPENDENCIES) {
						r_vis_data.children_fade_alpha = MIN(1.0f, 1.0 - (dist - (r_vis_data.range_begin + begin_offset)) / (2.0f * r_vis_data.range_begin_margin));
					}
					return 2;
				}
			}
		}
		return 0;
	}
}

bool RendererSceneCull::_visibility_parent_check(const CullData &p_cull_data, const InstanceData &p_instance_data) {
	if (p_instance_data.parent_array_index == -1) {
		return true;
	}
	const uint32_t &parent_flags = p_cull_data.scenario->instance_data[p_instance_data.parent_array_index].flags;
	return ((parent_flags & InstanceData::FLAG_VISIBILITY_DEPENDENCY_NEEDS_CHECK) == InstanceData::FLAG_VISIBILITY_DEPENDENCY_HIDDEN_CLOSE_RANGE) || (parent_flags & InstanceData::FLAG_VISIBILITY_DEPENDENCY_FADE_CHILDREN);
}

void RendererSceneCull::_scene_cull_threaded(uint32_t p_thread, CullData *cull_data) {
	uint32_t cull_total = cull_data->scenario->instance_data.size();
	uint32_t total_threads = WorkerThreadPool::get_singleton()->get_thread_count();
	uint32_t cull_from = p_thread * cull_total / total_threads;
	uint32_t cull_to = (p_thread + 1 == total_threads) ? cull_total : ((p_thread + 1) * cull_total / total_threads);

	_scene_cull(*cull_data, scene_cull_result_threads[p_thread], cull_from, cull_to);
}

void RendererSceneCull::_scene_cull(CullData &cull_data, InstanceCullResult &cull_result, uint64_t p_from, uint64_t p_to) {
	uint64_t frame_number = RSG::rasterizer->get_frame_number();
	float lightmap_probe_update_speed = RSG::light_storage->lightmap_get_probe_capture_update_speed() * RSG::rasterizer->get_frame_delta_time();

	uint32_t sdfgi_last_light_index = 0xFFFFFFFF;
	uint32_t sdfgi_last_light_cascade = 0xFFFFFFFF;

	RID instance_pair_buffer[MAX_INSTANCE_PAIRS];

	// Minimize allocations when picking the most relevant lights per mesh.
	// We need to track the score and current index of the best N lights.
	thread_local LocalVector<Pair<float, uint32_t>> omni_score_idx, spot_score_idx, area_score_idx;
	omni_score_idx.clear();
	spot_score_idx.clear();
	area_score_idx.clear();
	uint32_t max_lights_per_mesh = scene_render->get_max_lights_per_mesh();
	uint32_t max_lights_total = scene_render->get_max_lights_total();

	Transform3D inv_cam_transform = cull_data.cam_transform.inverse();
	float z_near = cull_data.camera_matrix->get_z_near();
	bool is_orthogonal = cull_data.camera_matrix->is_orthogonal();

	for (uint64_t i = p_from; i < p_to; i++) {
		bool mesh_visible = false;

		InstanceData &idata = cull_data.scenario->instance_data[i];
		uint32_t visibility_flags = idata.flags & (InstanceData::FLAG_VISIBILITY_DEPENDENCY_HIDDEN_CLOSE_RANGE | InstanceData::FLAG_VISIBILITY_DEPENDENCY_HIDDEN | InstanceData::FLAG_VISIBILITY_DEPENDENCY_FADE_CHILDREN);
		int32_t visibility_check = -1;

#define HIDDEN_BY_VISIBILITY_CHECKS (visibility_flags == InstanceData::FLAG_VISIBILITY_DEPENDENCY_HIDDEN_CLOSE_RANGE || visibility_flags == InstanceData::FLAG_VISIBILITY_DEPENDENCY_HIDDEN)
#define LAYER_CHECK (cull_data.visible_layers & idata.layer_mask)
#define IN_FRUSTUM(f) (cull_data.scenario->instance_aabbs[i].in_frustum(f))
#define VIS_RANGE_CHECK ((idata.visibility_index == -1) || _visibility_range_check<false>(cull_data.scenario->instance_visibility[idata.visibility_index], cull_data.cam_transform.origin, cull_data.visibility_viewport_mask) == 0)
#define VIS_PARENT_CHECK (_visibility_parent_check(cull_data, idata))
#define VIS_CHECK (visibility_check < 0 ? (visibility_check = (visibility_flags != InstanceData::FLAG_VISIBILITY_DEPENDENCY_NEEDS_CHECK || (VIS_RANGE_CHECK && VIS_PARENT_CHECK))) : visibility_check)
#define OCCLUSION_CULLED (cull_data.occlusion_buffer != nullptr && (cull_data.scenario->instance_data[i].flags & InstanceData::FLAG_IGNORE_OCCLUSION_CULLING) == 0 && cull_data.occlusion_buffer->is_occluded(cull_data.scenario->instance_aabbs[i].bounds, cull_data.cam_transform.origin, inv_cam_transform, *cull_data.camera_matrix, z_near, is_orthogonal, cull_data.scenario->instance_data[i].occlusion_timeout))

		if (!HIDDEN_BY_VISIBILITY_CHECKS) {
			if ((LAYER_CHECK && IN_FRUSTUM(cull_data.cull->frustum) && VIS_CHECK && !OCCLUSION_CULLED) || (cull_data.scenario->instance_data[i].flags & InstanceData::FLAG_IGNORE_ALL_CULLING)) {
				uint32_t base_type = idata.flags & InstanceData::FLAG_BASE_TYPE_MASK;
				if (base_type == RSE::INSTANCE_LIGHT) {
					cull_result.lights.push_back(idata.instance);
					cull_result.light_instances.push_back(RID::from_uint64(idata.instance_data_rid));
					if (cull_data.shadow_atlas.is_valid() && RSG::light_storage->light_has_shadow(idata.base_rid)) {
						RSG::light_storage->light_instance_mark_visible(RID::from_uint64(idata.instance_data_rid)); //mark it visible for shadow allocation later
					}

				} else if (base_type == RSE::INSTANCE_REFLECTION_PROBE) {
					if (cull_data.render_reflection_probe != idata.instance) {
						//avoid entering The Matrix

						if ((idata.flags & InstanceData::FLAG_REFLECTION_PROBE_DIRTY) || RSG::light_storage->reflection_probe_instance_needs_redraw(RID::from_uint64(idata.instance_data_rid))) {
							InstanceReflectionProbeData *reflection_probe = static_cast<InstanceReflectionProbeData *>(idata.instance->base_data);
							cull_data.cull->lock.lock();
							if (!reflection_probe->update_list.in_list()) {
								reflection_probe->render_step = 0;
								reflection_probe_render_list.add_last(&reflection_probe->update_list);
							}
							cull_data.cull->lock.unlock();

							idata.flags &= ~InstanceData::FLAG_REFLECTION_PROBE_DIRTY;
						}

						if (RSG::light_storage->reflection_probe_instance_has_reflection(RID::from_uint64(idata.instance_data_rid))) {
							cull_result.reflections.push_back(RID::from_uint64(idata.instance_data_rid));
						}
					}
				} else if (base_type == RSE::INSTANCE_DECAL) {
					cull_result.decals.push_back(RID::from_uint64(idata.instance_data_rid));

				} else if (base_type == RSE::INSTANCE_VOXEL_GI) {
					InstanceVoxelGIData *voxel_gi = static_cast<InstanceVoxelGIData *>(idata.instance->base_data);
					cull_data.cull->lock.lock();
					if (!voxel_gi->update_element.in_list()) {
						voxel_gi_update_list.add(&voxel_gi->update_element);
					}
					cull_data.cull->lock.unlock();
					cull_result.voxel_gi_instances.push_back(RID::from_uint64(idata.instance_data_rid));

				} else if (base_type == RSE::INSTANCE_LIGHTMAP) {
					cull_result.lightmaps.push_back(RID::from_uint64(idata.instance_data_rid));
				} else if (base_type == RSE::INSTANCE_FOG_VOLUME) {
					cull_result.fog_volumes.push_back(RID::from_uint64(idata.instance_data_rid));
				} else if (base_type == RSE::INSTANCE_VISIBLITY_NOTIFIER) {
					InstanceVisibilityNotifierData *vnd = idata.visibility_notifier;
					if (!vnd->list_element.in_list()) {
						visible_notifier_list_lock.lock();
						visible_notifier_list.add(&vnd->list_element);
						visible_notifier_list_lock.unlock();
						vnd->just_visible = true;
					}
					vnd->visible_in_frame = RSG::rasterizer->get_frame_number();
				} else if (((1 << base_type) & RSE::INSTANCE_GEOMETRY_MASK) && !(idata.flags & InstanceData::FLAG_CAST_SHADOWS_ONLY)) {
					bool keep = true;

					if (idata.flags & InstanceData::FLAG_REDRAW_IF_VISIBLE) {
						RenderingServerDefault::redraw_request();
					}

					if (base_type == RSE::INSTANCE_MESH) {
						mesh_visible = true;
					} else if (base_type == RSE::INSTANCE_PARTICLES) {
						//particles visible? process them
						if (RSG::particles_storage->particles_is_inactive(idata.base_rid)) {
							//but if nothing is going on, don't do it.
							keep = false;
						} else {
							cull_data.cull->lock.lock();
							RSG::particles_storage->particles_request_process(idata.base_rid);
							cull_data.cull->lock.unlock();

							RS::get_singleton()->call_on_render_thread(callable_mp_static(&RendererSceneCull::_scene_particles_set_view_axis).bind(idata.base_rid, -cull_data.cam_transform.basis.get_column(2).normalized(), cull_data.cam_transform.basis.get_column(1).normalized()));
							//particles visible? request redraw
							RenderingServerDefault::redraw_request();
						}
					}

					if (idata.parent_array_index != -1) {
						float fade = 1.0f;
						const uint32_t &parent_flags = cull_data.scenario->instance_data[idata.parent_array_index].flags;
						if (parent_flags & InstanceData::FLAG_VISIBILITY_DEPENDENCY_FADE_CHILDREN) {
							const int32_t &parent_idx = cull_data.scenario->instance_data[idata.parent_array_index].visibility_index;
							fade = cull_data.scenario->instance_visibility[parent_idx].children_fade_alpha;
						}
						idata.instance_geometry->set_parent_fade_alpha(fade);
					}

					if (geometry_instance_pair_mask & (1 << RSE::INSTANCE_LIGHT) && (idata.flags & InstanceData::FLAG_GEOM_LIGHTING_DIRTY)) {
						InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(idata.instance->base_data);
						ERR_FAIL_NULL(geom->geometry_instance);
						// Clear any existing light instances for this mesh and find the max count per-mesh, and total (per-scene).
						geom->geometry_instance->clear_light_instances();
						if ((max_lights_per_mesh > 0) && (max_lights_total > 0)) {
							// For the top N lights, track the score and the index into the internal light storage array.
							uint32_t total_omni_count = 0, total_spot_count = 0, total_area_count = 0;
							bool omni_needs_heap = true, spot_needs_heap = true, area_needs_heap = true;
							uint32_t omni_count = 0, spot_count = 0, area_count = 0;
							omni_score_idx.clear();
							spot_score_idx.clear();
							area_score_idx.clear();
							SortArray<Pair<float, uint32_t>> heapify; // SortArray has heap functions, but no local storage.
							// Iterate over the lights (possibly > max_renderable_lights), keeping the closest to the mesh center.
							Vector3 mesh_center = idata.instance->transformed_aabb.get_center();
							for (const Instance *E : geom->lights) {
								RSE::LightType light_type = RSG::light_storage->light_get_type(E->base);
								if (((RSE::LIGHT_OMNI == light_type) && (total_omni_count++ < max_lights_total)) ||
										((RSE::LIGHT_SPOT == light_type) && (total_spot_count++ < max_lights_total)) ||
										((RSE::LIGHT_AREA == light_type) && (total_area_count++ < max_lights_total))) {
									// Perform culling.
									if (!(RSG::light_storage->light_get_cull_mask(E->base) & idata.layer_mask)) {
										continue;
									}
									if ((RSG::light_storage->light_get_bake_mode(E->base) == RSE::LIGHT_BAKE_STATIC) && idata.instance->lightmap) {
										continue;
									}

									InstanceLightData *light = static_cast<InstanceLightData *>(E->base_data);
									// Large scores are worse, so linear with distance, inverse with energy and range.
									Vector3 light_center = E->transformed_aabb.get_center();
									float light_range_energy =
											RSG::light_storage->light_get_param(E->base, RSE::LightParam::LIGHT_PARAM_RANGE) *
											RSG::light_storage->light_get_param(E->base, RSE::LightParam::LIGHT_PARAM_ENERGY);
									float light_inst_score = mesh_center.distance_to(light_center) / MAX(0.01f, light_range_energy);
									// Of the N lights (on a per-light-type basis, Omni or Spot) keep only the M "best" lights.
									// If N <= M, we can simply store the lights, but once we exceed M, we need check each new
									// light and see if it's score is better than the worst light stored to date.  If the new
									// light is better, we can replace the current worst light with the new one.  In order to
									// efficiently track our currently worst light we use a "max heap".  This loosely orders
									// the elements in an array as a binary-tree structure, and has the properties that finding
									// the worst score element is O(1) (it will always be stored in element [0]), and removing
									// the old max and inserting a new value is O(log M).
#define VERIFY_RELEVANT_LIGHT_HEAP 0
#if VERIFY_RELEVANT_LIGHT_HEAP
									WARN_PRINT_ONCE("VERIFY_RELEVANT_LIGHT_HEAP is True");
#endif
									switch (light_type) {
										case RSE::LIGHT_OMNI: {
											if (omni_count < max_lights_per_mesh) {
												// We have room to just add it, and track the score and where it goes.
												omni_score_idx.push_back(Pair(light_inst_score, omni_count));
												geom->geometry_instance->pair_light_instance(light->instance, light_type, omni_count++);
											} else {
												if (omni_needs_heap) {
													// We need to make this a heap one time.
													heapify.make_heap(0, omni_count, &omni_score_idx[0]);
													omni_needs_heap = false;
												}
												if (light_inst_score < omni_score_idx[0].first) {
#if VERIFY_RELEVANT_LIGHT_HEAP
													// The [0] element should have the max score.
													for (uint32_t vi = 1; vi < max_lights_per_mesh; ++vi) {
														if (omni_score_idx[vi].first > omni_score_idx[0].first) {
															ERR_PRINT_ONCE("Relevant Omni Light Heap Error");
														}
													}
#endif
													uint32_t replace_index = omni_score_idx[0].second;
													geom->geometry_instance->pair_light_instance(light->instance, light_type, replace_index);
													heapify.adjust_heap(0, 0, omni_count, Pair(light_inst_score, replace_index), &omni_score_idx[0]);
												}
											}
										} break;
										case RSE::LIGHT_SPOT: {
											if (spot_count < max_lights_per_mesh) {
												// We have room to just add it, and track the score and where it goes.
												spot_score_idx.push_back(Pair(light_inst_score, spot_count));
												geom->geometry_instance->pair_light_instance(light->instance, light_type, spot_count++);
											} else {
												if (spot_needs_heap) {
													// We need to make this a heap one time.
													heapify.make_heap(0, spot_count, &spot_score_idx[0]);
													spot_needs_heap = false;
												}
												if (light_inst_score < spot_score_idx[0].first) {
#if VERIFY_RELEVANT_LIGHT_HEAP
													// The [0] element should have the max score.
													for (uint32_t vi = 1; vi < max_lights_per_mesh; ++vi) {
														if (spot_score_idx[vi].first > spot_score_idx[0].first) {
															ERR_PRINT_ONCE("Relevant Spot Light Heap Error");
														}
													}
#endif
													uint32_t replace_index = spot_score_idx[0].second;
													geom->geometry_instance->pair_light_instance(light->instance, light_type, replace_index);
													heapify.adjust_heap(0, 0, spot_count, Pair(light_inst_score, replace_index), &spot_score_idx[0]);
												}
											}
										} break;
										case RSE::LIGHT_AREA: {
											if (area_count < max_lights_per_mesh) {
												// We have room to just add it, and track the score and where it goes.
												area_score_idx.push_back(Pair(light_inst_score, area_count));
												geom->geometry_instance->pair_light_instance(light->instance, light_type, area_count++);
											} else {
												if (area_needs_heap) {
													// We need to make this a heap one time.
													heapify.make_heap(0, area_count, &area_score_idx[0]);
													area_needs_heap = false;
												}
												if (light_inst_score < area_score_idx[0].first) {
#if VERIFY_RELEVANT_LIGHT_HEAP
													// The [0] element should have the max score.
													for (uint32_t vi = 1; vi < max_lights_per_mesh; ++vi) {
														if (area_score_idx[vi].first > area_score_idx[0].first) {
															ERR_PRINT_ONCE("Relevant Area Light Heap Error");
														}
													}
#endif
													uint32_t replace_index = area_score_idx[0].second;
													geom->geometry_instance->pair_light_instance(light->instance, light_type, replace_index);
													heapify.adjust_heap(0, 0, area_count, Pair(light_inst_score, replace_index), &area_score_idx[0]);
												}
											}
										} break;
										default:
											break;
									}
								}
							}
						}
						idata.flags &= ~InstanceData::FLAG_GEOM_LIGHTING_DIRTY;
					}

					if (idata.flags & InstanceData::FLAG_GEOM_PROJECTOR_SOFTSHADOW_DIRTY) {
						InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(idata.instance->base_data);

						ERR_FAIL_NULL(geom->geometry_instance);
						cull_data.cull->lock.lock();
						geom->geometry_instance->set_softshadow_projector_pairing(geom->softshadow_count > 0, geom->projector_count > 0);
						cull_data.cull->lock.unlock();
						idata.flags &= ~InstanceData::FLAG_GEOM_PROJECTOR_SOFTSHADOW_DIRTY;
					}

					if (geometry_instance_pair_mask & (1 << RSE::INSTANCE_REFLECTION_PROBE) && (idata.flags & InstanceData::FLAG_GEOM_REFLECTION_DIRTY)) {
						InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(idata.instance->base_data);
						uint32_t idx = 0;

						for (const Instance *E : geom->reflection_probes) {
							InstanceReflectionProbeData *reflection_probe = static_cast<InstanceReflectionProbeData *>(E->base_data);

							instance_pair_buffer[idx++] = reflection_probe->instance;
							if (idx == MAX_INSTANCE_PAIRS) {
								break;
							}
						}

						ERR_FAIL_NULL(geom->geometry_instance);
						geom->geometry_instance->pair_reflection_probe_instances(instance_pair_buffer, idx);
						idata.flags &= ~InstanceData::FLAG_GEOM_REFLECTION_DIRTY;
					}

					if (geometry_instance_pair_mask & (1 << RSE::INSTANCE_DECAL) && (idata.flags & InstanceData::FLAG_GEOM_DECAL_DIRTY)) {
						InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(idata.instance->base_data);
						uint32_t idx = 0;

						for (const Instance *E : geom->decals) {
							InstanceDecalData *decal = static_cast<InstanceDecalData *>(E->base_data);

							instance_pair_buffer[idx++] = decal->instance;
							if (idx == MAX_INSTANCE_PAIRS) {
								break;
							}
						}

						ERR_FAIL_NULL(geom->geometry_instance);
						geom->geometry_instance->pair_decal_instances(instance_pair_buffer, idx);

						idata.flags &= ~InstanceData::FLAG_GEOM_DECAL_DIRTY;
					}

					if (idata.flags & InstanceData::FLAG_GEOM_VOXEL_GI_DIRTY) {
						InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(idata.instance->base_data);
						uint32_t idx = 0;
						for (const Instance *E : geom->voxel_gi_instances) {
							InstanceVoxelGIData *voxel_gi = static_cast<InstanceVoxelGIData *>(E->base_data);

							instance_pair_buffer[idx++] = voxel_gi->probe_instance;
							if (idx == MAX_INSTANCE_PAIRS) {
								break;
							}
						}

						ERR_FAIL_NULL(geom->geometry_instance);
						geom->geometry_instance->pair_voxel_gi_instances(instance_pair_buffer, idx);

						idata.flags &= ~InstanceData::FLAG_GEOM_VOXEL_GI_DIRTY;
					}

					if ((idata.flags & InstanceData::FLAG_LIGHTMAP_CAPTURE) && idata.instance->last_frame_pass != frame_number && !idata.instance->lightmap_target_sh.is_empty() && !idata.instance->lightmap_sh.is_empty()) {
						InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(idata.instance->base_data);
						Color *sh = idata.instance->lightmap_sh.ptrw();
						const Color *target_sh = idata.instance->lightmap_target_sh.ptr();
						for (uint32_t j = 0; j < 9; j++) {
							sh[j] = sh[j].lerp(target_sh[j], MIN(1.0, lightmap_probe_update_speed));
						}
						ERR_FAIL_NULL(geom->geometry_instance);
						cull_data.cull->lock.lock();
						geom->geometry_instance->set_lightmap_capture(sh);
						cull_data.cull->lock.unlock();
						idata.instance->last_frame_pass = frame_number;
					}

					if (keep) {
						cull_result.geometry_instances.push_back(idata.instance_geometry);
					}
				}
			}

			for (uint32_t j = 0; j < cull_data.cull->shadow_count; j++) {
				for (uint32_t k = 0; k < cull_data.cull->shadows[j].cascade_count; k++) {
					if (!light_culler->cull_directional_light(cull_data.scenario->instance_aabbs[i], j, k)) { // pass the cascade index
						continue;
					}
					if (IN_FRUSTUM(cull_data.cull->shadows[j].cascades[k].frustum) && VIS_CHECK) {
						uint32_t base_type = idata.flags & InstanceData::FLAG_BASE_TYPE_MASK;

						const bool is_inactive_particle = (base_type == RSE::INSTANCE_PARTICLES) && RSG::particles_storage->particles_is_inactive(idata.base_rid);
						if (((1 << base_type) & RSE::INSTANCE_GEOMETRY_MASK) && idata.flags & InstanceData::FLAG_CAST_SHADOWS && (LAYER_CHECK & cull_data.cull->shadows[j].caster_mask) && !is_inactive_particle) {
							cull_result.directional_shadows[j].cascade_geometry_instances[k].push_back(idata.instance_geometry);
							mesh_visible = true;
						}
					}
				}
			}
		}

#undef HIDDEN_BY_VISIBILITY_CHECKS
#undef LAYER_CHECK
#undef IN_FRUSTUM
#undef VIS_RANGE_CHECK
#undef VIS_PARENT_CHECK
#undef VIS_CHECK
#undef OCCLUSION_CULLED

		for (uint32_t j = 0; j < cull_data.cull->sdfgi.region_count; j++) {
			if (cull_data.scenario->instance_aabbs[i].in_aabb(cull_data.cull->sdfgi.region_aabb[j])) {
				uint32_t base_type = idata.flags & InstanceData::FLAG_BASE_TYPE_MASK;

				if (base_type == RSE::INSTANCE_LIGHT) {
					InstanceLightData *instance_light = (InstanceLightData *)idata.instance->base_data;
					if (instance_light->bake_mode == RSE::LIGHT_BAKE_STATIC && cull_data.cull->sdfgi.region_cascade[j] <= instance_light->max_sdfgi_cascade) {
						if (sdfgi_last_light_index != i || sdfgi_last_light_cascade != cull_data.cull->sdfgi.region_cascade[j]) {
							sdfgi_last_light_index = i;
							sdfgi_last_light_cascade = cull_data.cull->sdfgi.region_cascade[j];
							cull_result.sdfgi_cascade_lights[sdfgi_last_light_cascade].push_back(instance_light->instance);
						}
					}
				} else if ((1 << base_type) & RSE::INSTANCE_GEOMETRY_MASK) {
					if ((idata.flags & InstanceData::FLAG_USES_BAKED_LIGHT) && (cull_data.visible_layers & idata.layer_mask)) {
						cull_result.sdfgi_region_geometry_instances[j].push_back(idata.instance_geometry);
						mesh_visible = true;
					}
				}
			}
		}

		if (mesh_visible && cull_data.scenario->instance_data[i].flags & InstanceData::FLAG_USES_MESH_INSTANCE) {
			cull_result.mesh_instances.push_back(cull_data.scenario->instance_data[i].instance->mesh_instance);
		}
	}
}

void RendererSceneCull::_scene_particles_set_view_axis(RID p_particles, const Vector3 &p_axis, const Vector3 &p_up_axis) {
	RSG::particles_storage->particles_set_view_axis(p_particles, p_axis, p_up_axis);
}

void RendererSceneCull::_render_scene(const RendererSceneRender::CameraData *p_camera_data, const Ref<RenderSceneBuffers> &p_render_buffers, RID p_environment, RID p_force_camera_attributes, RID p_compositor, uint32_t p_visible_layers, RID p_scenario, RID p_viewport, RID p_shadow_atlas, RID p_reflection_probe, int p_reflection_probe_pass, float p_screen_mesh_lod_threshold, float p_window_output_max_value, bool p_using_shadows, RenderingServerTypes::RenderInfo *r_render_info) {
	Instance *render_reflection_probe = instance_owner.get_or_null(p_reflection_probe); //if null, not rendering to it

	// Prepare the light - camera volume culling system.
	light_culler->prepare_camera(p_camera_data->main_transform, p_camera_data->main_projection);

	Scenario *scenario = scenario_owner.get_or_null(p_scenario);
	Vector3 camera_position = p_camera_data->main_transform.origin;

	ERR_FAIL_COND(p_render_buffers.is_null());

	// GodotNext: ps_mesh_sdf_atlas (#185). Poll runtime SDF jobs once per view;
	// a scene without skinned instances never reaches update_mesh_instances().
	RSG::mesh_storage->mesh_update_sdf();
	// GodotNext: nextgeo_shadow_cuts (#82). Process streaming residency changes
	// before positional shadow dirty evaluation so newly resident/evicted pages
	// dirty intersecting positional lights within 1 frame.
	_process_nextgeo_residency_shadow_dirty();

	render_pass++;

	scene_render->set_scene_pass(render_pass);

	if (p_reflection_probe.is_null()) {
		//no rendering code here, this is only to set up what needs to be done, request regions, etc.
		scene_render->sdfgi_update(p_render_buffers, p_environment, camera_position); //update conditions for SDFGI (whether its used or not)
	}

	RENDER_TIMESTAMP("Update Visibility Dependencies");

	if (scenario->instance_visibility.get_bin_count() > 0) {
		if (!scenario->viewport_visibility_masks.has(p_viewport)) {
			scenario_add_viewport_visibility_mask(scenario->self, p_viewport);
		}

		VisibilityCullData visibility_cull_data;
		visibility_cull_data.scenario = scenario;
		visibility_cull_data.viewport_mask = scenario->viewport_visibility_masks[p_viewport];
		visibility_cull_data.camera_position = camera_position;

		for (int i = scenario->instance_visibility.get_bin_count() - 1; i > 0; i--) { // We skip bin 0
			visibility_cull_data.cull_offset = scenario->instance_visibility.get_bin_start(i);
			visibility_cull_data.cull_count = scenario->instance_visibility.get_bin_size(i);

			if (visibility_cull_data.cull_count == 0) {
				continue;
			}

			if (visibility_cull_data.cull_count > thread_cull_threshold) {
				WorkerThreadPool::GroupID group_task = WorkerThreadPool::get_singleton()->add_template_group_task(this, &RendererSceneCull::_visibility_cull_threaded, &visibility_cull_data, WorkerThreadPool::get_singleton()->get_thread_count(), -1, true, SNAME("VisibilityCullInstances"));
				WorkerThreadPool::get_singleton()->wait_for_group_task_completion(group_task);
			} else {
				_visibility_cull(visibility_cull_data, visibility_cull_data.cull_offset, visibility_cull_data.cull_offset + visibility_cull_data.cull_count);
			}
		}
	}

	RENDER_TIMESTAMP("Cull 3D Scene");

	//rasterizer->set_camera(p_camera_data->main_transform, p_camera_data.main_projection, p_camera_data.is_orthogonal);

	/* STEP 2 - CULL */

	Vector<Plane> planes = p_camera_data->main_projection.get_projection_planes(p_camera_data->main_transform);
	cull.frustum = Frustum(planes);

	Vector<RID> directional_lights;
	// directional lights
	{
		cull.shadow_count = 0;

		Vector<Instance *> lights_with_shadow;

		for (Instance *E : scenario->directional_lights) {
			if (!E->visible || !(E->layer_mask & p_visible_layers)) {
				continue;
			}

			if (directional_lights.size() >= RendererSceneRender::MAX_DIRECTIONAL_LIGHTS) {
				break;
			}

			InstanceLightData *light = static_cast<InstanceLightData *>(E->base_data);

			//check shadow..

			if (light) {
				if (p_using_shadows && p_shadow_atlas.is_valid() && RSG::light_storage->light_has_shadow(E->base) && !(RSG::light_storage->light_get_type(E->base) == RSE::LIGHT_DIRECTIONAL && RSG::light_storage->light_directional_get_sky_mode(E->base) == RSE::LIGHT_DIRECTIONAL_SKY_MODE_SKY_ONLY)) {
					lights_with_shadow.push_back(E);
				}
				//add to list
				directional_lights.push_back(light->instance);
			}
		}

		RSG::light_storage->set_directional_shadow_count(lights_with_shadow.size());

		for (int i = 0; i < lights_with_shadow.size(); i++) {
			_light_instance_setup_directional_shadow(i, lights_with_shadow[i], p_camera_data->main_transform, p_camera_data->main_projection, p_camera_data->is_orthogonal, p_camera_data->vaspect);
		}
	}

	{ //sdfgi
		cull.sdfgi.region_count = 0;

		if (p_reflection_probe.is_null()) {
			cull.sdfgi.cascade_light_count = 0;

			uint32_t prev_cascade = 0xFFFFFFFF;
			uint32_t pending_region_count = scene_render->sdfgi_get_pending_region_count(p_render_buffers);

			for (uint32_t i = 0; i < pending_region_count; i++) {
				cull.sdfgi.region_aabb[i] = scene_render->sdfgi_get_pending_region_bounds(p_render_buffers, i);
				uint32_t region_cascade = scene_render->sdfgi_get_pending_region_cascade(p_render_buffers, i);
				cull.sdfgi.region_cascade[i] = region_cascade;

				if (region_cascade != prev_cascade) {
					cull.sdfgi.cascade_light_index[cull.sdfgi.cascade_light_count] = region_cascade;
					cull.sdfgi.cascade_light_count++;
					prev_cascade = region_cascade;
				}
			}

			cull.sdfgi.region_count = pending_region_count;
		}
	}

	scene_cull_result.clear();

	{
		uint64_t cull_from = 0;
		uint64_t cull_to = scenario->instance_data.size();

		CullData cull_data;

		//prepare for eventual thread usage
		cull_data.cull = &cull;
		cull_data.scenario = scenario;
		cull_data.shadow_atlas = p_shadow_atlas;
		cull_data.cam_transform = p_camera_data->main_transform;
		cull_data.visible_layers = p_visible_layers;
		cull_data.render_reflection_probe = render_reflection_probe;
		cull_data.occlusion_buffer = RendererSceneOcclusionCull::get_singleton()->buffer_get_ptr(p_viewport);
		cull_data.camera_matrix = &p_camera_data->main_projection;
		cull_data.visibility_viewport_mask = scenario->viewport_visibility_masks.has(p_viewport) ? scenario->viewport_visibility_masks[p_viewport] : 0;
#ifdef DEBUG_CULL_TIME
		uint64_t time_from = OS::get_singleton()->get_ticks_usec();
#endif

		if (cull_to > thread_cull_threshold) {
			//multiple threads
			for (InstanceCullResult &thread : scene_cull_result_threads) {
				thread.clear();
			}

			WorkerThreadPool::GroupID group_task = WorkerThreadPool::get_singleton()->add_template_group_task(this, &RendererSceneCull::_scene_cull_threaded, &cull_data, scene_cull_result_threads.size(), -1, true, SNAME("RenderCullInstances"));
			WorkerThreadPool::get_singleton()->wait_for_group_task_completion(group_task);

			for (InstanceCullResult &thread : scene_cull_result_threads) {
				scene_cull_result.append_from(thread);
			}

		} else {
			//single threaded
			_scene_cull(cull_data, scene_cull_result, cull_from, cull_to);
		}

#ifdef DEBUG_CULL_TIME
		static float time_avg = 0;
		static uint32_t time_count = 0;
		time_avg += double(OS::get_singleton()->get_ticks_usec() - time_from) / 1000.0;
		time_count++;
		print_line("time taken: " + rtos(time_avg / time_count));
#endif

		if (scene_cull_result.mesh_instances.size()) {
			for (uint64_t i = 0; i < scene_cull_result.mesh_instances.size(); i++) {
				RSG::mesh_storage->mesh_instance_check_for_update(scene_cull_result.mesh_instances[i]);
			}
			RSG::mesh_storage->update_mesh_instances();
		}
	}

	//render shadows

	max_shadows_used = 0;
	// GodotNext: vsm_local_lights (#216). VSM local lights are counted independently of MAX_UPDATE_SHADOWS.
	uint32_t vsm_local_light_count = 0;

	if (p_using_shadows) { //setup shadow maps
		// GodotNext: vsm_projection (#222), df_shadows (#214), rt_shadows (#141). Whether this view's light loop
		// samples virtual shadow maps, distance-field shadows, or standalone HWRT ray-traced shadows.
		const bool vsm_view_samples = scene_render->vsm_view_samples(p_render_buffers, p_reflection_probe.is_valid(), p_camera_data->view_count);
		const bool vsm_check_casters = vsm_view_samples && scene_render->vsm_raster_check_armed();
		const bool df_view_samples = scene_render->df_view_samples(p_render_buffers, p_reflection_probe.is_valid(), p_camera_data->view_count);
		const bool rt_view_samples = scene_render->rt_view_samples(p_render_buffers, p_reflection_probe.is_valid(), p_camera_data->view_count);

		// Directional Shadows

		for (uint32_t i = 0; i < cull.shadow_count; i++) {
			for (uint32_t j = 0; j < cull.shadows[i].cascade_count; j++) {
				const Cull::Shadow::Cascade &c = cull.shadows[i].cascades[j];
				//			print_line("shadow " + itos(i) + " cascade " + itos(j) + " elements: " + itos(c.cull_result.size()));
				RSG::light_storage->light_instance_set_shadow_transform(cull.shadows[i].light_instance, c.projection, c.transform, c.zfar, c.split, j, c.shadow_texel_size, c.bias_scale, c.range_begin, c.uv_scale);
				if (max_shadows_used == MAX_UPDATE_SHADOWS) {
					continue;
				}
				render_shadow_data[max_shadows_used].light = cull.shadows[i].light_instance;
				render_shadow_data[max_shadows_used].pass = j;
				render_shadow_data[max_shadows_used].instances.merge_unordered(scene_cull_result.directional_shadows[i].cascade_geometry_instances[j]);
				max_shadows_used++;
			}
		}

		// Positional Shadows
		for (uint32_t i = 0; i < (uint32_t)scene_cull_result.lights.size(); i++) {
			Instance *ins = scene_cull_result.lights[i];

			if (!p_shadow_atlas.is_valid()) {
				continue;
			}

			InstanceLightData *light = static_cast<InstanceLightData *>(ins->base_data);

			if (!RSG::light_storage->light_instance_is_shadow_visible_at_position(light->instance, camera_position)) {
				continue;
			}

			// GodotNext: vsm_projection (#222). A light the view samples through its virtual shadow maps gets no
			// atlas tile and no atlas pass. Release any Frame-1 atlas slot once VSM takes over so it does not
			// occupy atlas capacity or leave stale spot-projector transforms. In a raster check's frame its atlas
			// casters are still culled (the renderer draws none of them), for the check's per-light caster diff.
			if (vsm_view_samples && scene_render->vsm_light_skips_atlas(light->instance, p_environment)) {
				if (vsm_check_casters && max_shadows_used < MAX_UPDATE_SHADOWS && light_culler->prepare_regular_light(*ins)) {
					_light_instance_update_shadow(ins, p_camera_data->main_transform, p_camera_data->main_projection, p_camera_data->is_orthogonal, p_camera_data->vaspect, p_shadow_atlas, scenario, p_screen_mesh_lod_threshold, p_visible_layers);
				} else if (!vsm_check_casters) {
					RSG::light_storage->shadow_atlas_remove_light(p_shadow_atlas, light->instance);
				}
				continue;
			}
			// GodotNext: df_shadows (#214). Per-light DISTANCE_FIELD local lights trace the SDF mask instead of
			// drawing into the shadow atlas (unless volumetric fog still reads the atlas).
			if (df_view_samples && scene_render->df_light_skips_atlas(light->instance, p_environment)) {
				RSG::light_storage->shadow_atlas_remove_light(p_shadow_atlas, light->instance);
				continue;
			}
			// GodotNext: rt_shadows (#141). Standalone HWRT ray-traced lights bypass the shadow atlas unless in overflow fallback.
			if (rt_view_samples && scene_render->rt_light_skips_atlas(light->instance, p_environment, p_render_buffers)) {
				RSG::light_storage->shadow_atlas_remove_light(p_shadow_atlas, light->instance);
				continue;
			}

			float coverage = 0.f;

			{ //compute coverage

				Transform3D cam_xf = p_camera_data->main_transform;
				float zn = p_camera_data->main_projection.get_z_near();
				Plane p(-cam_xf.basis.get_column(2), cam_xf.origin + cam_xf.basis.get_column(2) * -zn); //camera near plane

				// near plane half width and height
				Vector2 vp_half_extents = p_camera_data->main_projection.get_viewport_half_extents();

				switch (RSG::light_storage->light_get_type(ins->base)) {
					case RSE::LIGHT_OMNI: {
						float radius = RSG::light_storage->light_get_param(ins->base, RSE::LIGHT_PARAM_RANGE);

						//get two points parallel to near plane
						Vector3 points[2] = {
							ins->transform.origin,
							ins->transform.origin + cam_xf.basis.get_column(0) * radius
						};

						if (!p_camera_data->is_orthogonal) {
							//if using perspetive, map them to near plane
							for (int j = 0; j < 2; j++) {
								if (p.distance_to(points[j]) < 0) {
									points[j].z = -zn; //small hack to keep size constant when hitting the screen
								}

								p.intersects_segment(cam_xf.origin, points[j], &points[j]); //map to plane
							}
						}

						float screen_diameter = points[0].distance_to(points[1]) * 2;
						coverage = screen_diameter / (vp_half_extents.x + vp_half_extents.y);
					} break;
					case RSE::LIGHT_SPOT: {
						float radius = RSG::light_storage->light_get_param(ins->base, RSE::LIGHT_PARAM_RANGE);
						float angle = RSG::light_storage->light_get_param(ins->base, RSE::LIGHT_PARAM_SPOT_ANGLE);

						float w = radius * Math::sin(Math::deg_to_rad(angle));
						float d = radius * Math::cos(Math::deg_to_rad(angle));

						Vector3 base = ins->transform.origin - ins->transform.basis.get_column(2).normalized() * d;

						Vector3 points[2] = {
							base,
							base + cam_xf.basis.get_column(0) * w
						};

						if (!p_camera_data->is_orthogonal) {
							//if using perspetive, map them to near plane
							for (int j = 0; j < 2; j++) {
								if (p.distance_to(points[j]) < 0) {
									points[j].z = -zn; //small hack to keep size constant when hitting the screen
								}

								p.intersects_segment(cam_xf.origin, points[j], &points[j]); //map to plane
							}
						}

						float screen_diameter = points[0].distance_to(points[1]) * 2;
						coverage = screen_diameter / (vp_half_extents.x + vp_half_extents.y);

					} break;
					case RSE::LIGHT_AREA: {
						float diagonal = RSG::light_storage->light_area_get_size(ins->base).length();
						float radius = RSG::light_storage->light_get_param(ins->base, RSE::LIGHT_PARAM_RANGE) + diagonal;

						//get two points parallel to near plane
						Vector3 points[2] = {
							ins->transform.origin,
							ins->transform.origin + cam_xf.basis.get_column(0) * radius
						};

						if (!p_camera_data->is_orthogonal) {
							//if using perspetive, map them to near plane
							for (int j = 0; j < 2; j++) {
								if (p.distance_to(points[j]) < 0) {
									points[j].z = -zn; //small hack to keep size constant when hitting the screen
								}

								p.intersects_segment(cam_xf.origin, points[j], &points[j]); //map to plane
							}
						}

						float screen_diameter = points[0].distance_to(points[1]) * 2;
						coverage = screen_diameter / (vp_half_extents.x + vp_half_extents.y);
					} break;
					default: {
						ERR_PRINT("Invalid Light Type");
					}
				}
			}

			// We can detect whether multiple cameras are hitting this light, whether or not the shadow is dirty,
			// so that we can turn off tighter caster culling.
			light->detect_light_intersects_multiple_cameras(Engine::get_singleton()->get_frames_drawn());

			if (light->is_shadow_dirty()) {
				// Dirty shadows have no need to be drawn if
				// the light volume doesn't intersect the camera frustum.

				// Returns false if the entire light can be culled.
				bool allow_redraw = light_culler->prepare_regular_light(*ins);

				// Directional lights aren't handled here, _light_instance_update_shadow is called from elsewhere.
				// Checking for this in case this changes, as this is assumed.
				DEV_CHECK_ONCE(RSG::light_storage->light_get_type(ins->base) != RSE::LIGHT_DIRECTIONAL);

				// Tighter caster culling to the camera frustum should work correctly with multiple viewports + cameras.
				// The first camera will cull tightly, but if the light is present on more than 1 camera, the second will
				// do a full render, and mark the light as non-dirty.
				// There is however a cost to tighter shadow culling in this situation (2 shadow updates in 1 frame),
				// so we should detect this and switch off tighter caster culling automatically.
				// This is done in the logic for `decrement_shadow_dirty()`.
				if (allow_redraw) {
					light->last_version++;
					light->decrement_shadow_dirty();
				}
			}

			bool redraw = RSG::light_storage->shadow_atlas_update_light(p_shadow_atlas, light->instance, coverage, light->last_version);

			if (redraw && max_shadows_used < MAX_UPDATE_SHADOWS) {
				//must redraw!
				RENDER_TIMESTAMP("> Render Light3D " + itos(i));
				if (_light_instance_update_shadow(ins, p_camera_data->main_transform, p_camera_data->main_projection, p_camera_data->is_orthogonal, p_camera_data->vaspect, p_shadow_atlas, scenario, p_screen_mesh_lod_threshold, p_visible_layers)) {
					light->make_shadow_dirty();
				}
				RENDER_TIMESTAMP("< Render Light3D " + itos(i));
			} else {
				if (redraw) {
					light->make_shadow_dirty();
				}
			}
		}

		// GodotNext: megalights_visibility (#146, plan §21.3 contract M4) / megalights_frame (#143, contract M6).
		// When MegaLights is active for this view and any shadow-casting light routed to MegaLights requests
		// megalights_shadow_method == VIRTUAL, activate VSM on demand (keeping zero allocations when MegaLights is off).
		const bool ml_view_active = p_reflection_probe.is_null() && (RendererRD::MegaLightsInputs::is_requested() || RendererRD::MegaLights::has_pending_check());
		const bool ml_dir_lights = RendererRD::MegaLights::effective_directional_lights();
		if (ml_view_active && !scene_render->is_vsm_active() && RendererRD::VirtualShadowMapStorage::get_singleton() != nullptr) {
			bool ml_wants_vsm = false;
			for (Instance *dir_ins : scenario->directional_lights) {
				if (!dir_ins->visible || !(dir_ins->layer_mask & p_visible_layers)) {
					continue;
				}
				if (RSG::light_storage->light_has_shadow(dir_ins->base) &&
						RSG::light_storage->light_directional_get_sky_mode(dir_ins->base) != RSE::LIGHT_DIRECTIONAL_SKY_MODE_SKY_ONLY &&
						RendererRD::MegaLights::light_uses_megalights(ml_view_active, RSG::light_storage->light_get_megalights(dir_ins->base), RSE::LIGHT_DIRECTIONAL, ml_dir_lights) &&
						RSG::light_storage->light_get_megalights_shadow_method(dir_ins->base) == RSE::LIGHT_MEGALIGHTS_SHADOW_METHOD_VIRTUAL) {
					ml_wants_vsm = true;
					break;
				}
			}
			for (uint32_t i = 0; i < (uint32_t)scene_cull_result.lights.size() && !ml_wants_vsm; i++) {
				Instance *pos_ins = scene_cull_result.lights[i];
				if (RSG::light_storage->light_has_shadow(pos_ins->base) &&
						RendererRD::MegaLights::light_uses_megalights(ml_view_active, RSG::light_storage->light_get_megalights(pos_ins->base), RSG::light_storage->light_get_type(pos_ins->base), false) &&
						RSG::light_storage->light_get_megalights_shadow_method(pos_ins->base) == RSE::LIGHT_MEGALIGHTS_SHADOW_METHOD_VIRTUAL) {
					ml_wants_vsm = true;
				}
			}
			if (ml_wants_vsm) {
				RendererRD::VirtualShadowMapStorage::get_singleton()->request_activation();
			}
		}

		// GodotNext: vsm_non_nanite (#218), vsm_caching (#212). Tick O(D) dynamic VSM casters,
		// publish swept-bounds invalidations once per scenario frame, and collect per-light casters.
		if (p_reflection_probe.is_null() && scene_render->is_vsm_active()) {
			const uint64_t vsm_cur_frame = RSG::rasterizer != nullptr ? RSG::rasterizer->get_frame_number() : 0u;
			if (scenario->vsm_invalidation_frame != vsm_cur_frame) {
				if (!scenario->vsm_dynamic_instances.is_empty()) {
					LocalVector<Instance *> dyn_snapshot;
					dyn_snapshot.reserve(scenario->vsm_dynamic_instances.size());
					for (Instance *dyn_inst : scenario->vsm_dynamic_instances) {
						dyn_snapshot.push_back(dyn_inst);
					}
					for (Instance *dyn_inst : dyn_snapshot) {
						if (dyn_inst == nullptr || !((1 << dyn_inst->base_type) & RSE::INSTANCE_GEOMETRY_MASK) || dyn_inst->base_data == nullptr) {
							scenario->vsm_dynamic_instances.erase(dyn_inst);
							continue;
						}
						InstanceGeometryData *dyn_geom = static_cast<InstanceGeometryData *>(dyn_inst->base_data);
						const uint32_t reasons = _vsm_classify_instance(dyn_inst, dyn_geom, vsm_cur_frame);
						if (reasons == 0u || !dyn_inst->visible || !dyn_geom->can_cast_shadows) {
							// Settled back to static after 8-frame cooldown (or stopped casting): erase layer 1 and bake layer 0.
							_vsm_sync_instance(dyn_inst, scenario, false);
						} else if (dyn_geom->vsm_last_dynamic_emit_frame != vsm_cur_frame) {
							dyn_geom->vsm_dynamic_reasons = reasons;
							// Active stationary dynamic caster (ALWAYS, VERTEX/DEPTH shader, skeleton, particles, etc.): refresh layer 1.
							if (dyn_inst->shadow_cache_invalidation != RSE::SHADOW_CACHE_INVALIDATION_STATIC) {
								_vsm_emit_invalidation(scenario, dyn_geom->vsm_last_aabb, dyn_geom->vsm_last_layer_mask, RendererVirtualShadowMapStorage::ENTRY_DIRTY_DYNAMIC);
							}
							dyn_geom->vsm_last_dynamic_emit_frame = vsm_cur_frame;
						}
					}
				}
				scenario->vsm_invalidation_frame = vsm_cur_frame;
				// Events no view applied (a frame whose views of this scenario do not mark pages) stay published.
				RendererVirtualShadowMapStorage::publish_invalidations(scenario->vsm_invalidations_published, scenario->vsm_invalidations_writing, scenario->vsm_invalidations_applied);
				scenario->vsm_invalidations_applied = false;
				scenario->vsm_invalidation_epoch = ++vsm_invalidation_epoch_counter;
			}

			vsm_shadow_data.clear();
			bool vsm_mesh_instances_checked = false;
			bool vsm_animated_material = false;
			const uint64_t vp_mask = scenario->viewport_visibility_masks.has(p_viewport) ? scenario->viewport_visibility_masks[p_viewport] : 0;

			uint32_t dir_seen = 0;
			for (Instance *dir_ins : scenario->directional_lights) {
				if (!dir_ins->visible || !(dir_ins->layer_mask & p_visible_layers)) {
					continue;
				}
				if (dir_seen >= RendererSceneRender::MAX_DIRECTIONAL_LIGHTS) {
					break;
				}
				dir_seen++;
				InstanceLightData *dir_light = static_cast<InstanceLightData *>(dir_ins->base_data);
				if (dir_light == nullptr || !RSG::light_storage->light_has_shadow(dir_ins->base) || RSG::light_storage->light_directional_get_sky_mode(dir_ins->base) == RSE::LIGHT_DIRECTIONAL_SKY_MODE_SKY_ONLY) {
					continue;
				}
				// GodotNext: vsm_settings_debug (#221) / rt_shadows (#141) / megalights_visibility (#146). Only lights whose shadow method resolves to VIRTUAL
				// (or RT-overflow fallback lights whose underlying fallback method is VIRTUAL, or MegaLights VSM-method lights when MegaLights is active).
				const RSE::LightShadowMethod dir_sm = RSG::light_storage->light_get_shadow_method(dir_ins->base);
				const bool dir_ml_vsm = RendererRD::MegaLights::light_uses_megalights(ml_view_active, RSG::light_storage->light_get_megalights(dir_ins->base), RSE::LIGHT_DIRECTIONAL, ml_dir_lights) &&
						RSG::light_storage->light_get_megalights_shadow_method(dir_ins->base) == RSE::LIGHT_MEGALIGHTS_SHADOW_METHOD_VIRTUAL;
				const bool dir_vsm = dir_ml_vsm || RendererVirtualShadowMapStorage::light_uses_vsm(dir_sm) ||
						(scene_render->rt_light_in_overflow_fallback(dir_light->instance, p_render_buffers) &&
								RendererVirtualShadowMapStorage::light_uses_vsm_fallback(dir_sm));
				if (!dir_vsm) {
					continue;
				}
				HashSet<RenderGeometryInstance *> csm_casters;
				// The cascade casters were moved into render_shadow_data above (merge_unordered empties its
				// source); a cascade past MAX_UPDATE_SHADOWS keeps its list in scene_cull_result.
				for (uint32_t s = 0; s < max_shadows_used; s++) {
					if (render_shadow_data[s].light == dir_light->instance) {
						const PagedArray<RenderGeometryInstance *> &cascade_geoms = render_shadow_data[s].instances;
						for (uint32_t g = 0; g < cascade_geoms.size(); g++) {
							csm_casters.insert(cascade_geoms[g]);
						}
					}
				}
				for (uint32_t s = 0; s < cull.shadow_count; s++) {
					if (cull.shadows[s].light_instance == dir_light->instance) {
						for (uint32_t k = 0; k < cull.shadows[s].cascade_count; k++) {
							const PagedArray<RenderGeometryInstance *> &cascade_geoms = scene_cull_result.directional_shadows[s].cascade_geometry_instances[k];
							for (uint32_t g = 0; g < cascade_geoms.size(); g++) {
								csm_casters.insert(cascade_geoms[g]);
							}
						}
						break;
					}
				}
				float max_dist = RSG::light_storage->light_get_param(dir_ins->base, RSE::LIGHT_PARAM_SHADOW_MAX_DISTANCE);
				if (max_dist <= 0.0f) {
					max_dist = float(Math::INF);
				}
				const uint32_t levels = RendererVirtualShadowMapStorage::clipmap_level_count(max_dist);
				const uint32_t coarsest = levels - 1;
				const float perp_limit = (RendererVirtualShadowMapStorage::clipmap_level_extent(coarsest) * 0.5f + RendererVirtualShadowMapStorage::clipmap_page_world_size(coarsest)) * 1.42f;
				const Vector3 z_axis = dir_ins->transform.basis.get_column(2).normalized();
				const uint32_t caster_mask = RSG::light_storage->light_get_shadow_caster_mask(dir_ins->base);

				RendererSceneRender::RenderVSMShadowData entry;
				entry.light = dir_light->instance;
				// GodotNext: vsm_non_nanite_cache (#318). Visit only the scenario's maintained shadow-casting geometry list.
				for (Instance *caster_inst : scenario->vsm_shadow_casters) {
					if (caster_inst == nullptr || caster_inst->array_index < 0) {
						continue;
					}
					const InstanceData &idata = scenario->instance_data[caster_inst->array_index];
					const uint32_t base_type = idata.flags & InstanceData::FLAG_BASE_TYPE_MASK;
					if (!((1 << base_type) & RSE::INSTANCE_GEOMETRY_MASK) || !(idata.flags & InstanceData::FLAG_CAST_SHADOWS)) {
						continue;
					}
					if (!(p_visible_layers & idata.layer_mask & caster_mask)) {
						continue;
					}
					const uint32_t vis_flags = idata.flags & (InstanceData::FLAG_VISIBILITY_DEPENDENCY_HIDDEN_CLOSE_RANGE | InstanceData::FLAG_VISIBILITY_DEPENDENCY_HIDDEN | InstanceData::FLAG_VISIBILITY_DEPENDENCY_FADE_CHILDREN);
					bool range_hidden = vis_flags == InstanceData::FLAG_VISIBILITY_DEPENDENCY_HIDDEN_CLOSE_RANGE || vis_flags == InstanceData::FLAG_VISIBILITY_DEPENDENCY_HIDDEN;
					if (!range_hidden && vis_flags == InstanceData::FLAG_VISIBILITY_DEPENDENCY_NEEDS_CHECK) {
						if (idata.visibility_index != -1 && _visibility_range_check<false>(scenario->instance_visibility[idata.visibility_index], camera_position, vp_mask) != 0) {
							range_hidden = true;
						} else if (idata.parent_array_index != -1) {
							const uint32_t pf = scenario->instance_data[idata.parent_array_index].flags;
							if (!(((pf & InstanceData::FLAG_VISIBILITY_DEPENDENCY_NEEDS_CHECK) == InstanceData::FLAG_VISIBILITY_DEPENDENCY_HIDDEN_CLOSE_RANGE) || (pf & InstanceData::FLAG_VISIBILITY_DEPENDENCY_FADE_CHILDREN))) {
								range_hidden = true;
							}
						}
					}
					// GodotNext: vsm_caching (#212). A visibility range or HLOD swap adds or removes the caster without a
					// sync: invalidate its cached bounds, as hiding or showing it would. The events are applied from the
					// next frame on (this frame's were published before the casters are collected).
					InstanceGeometryData *range_geom = static_cast<InstanceGeometryData *>(idata.instance->base_data);
					if (range_hidden != range_geom->vsm_range_hidden) {
						range_geom->vsm_range_hidden = range_hidden;
						_vsm_emit_cached_bounds(scenario, range_geom);
					}
					if (range_hidden) {
						continue;
					}
					if (base_type == RSE::INSTANCE_PARTICLES && RSG::particles_storage->particles_is_inactive(idata.base_rid)) {
						continue;
					}
					if (!csm_casters.has(idata.instance_geometry)) {
						const AABB &b = idata.instance->transformed_aabb;
						const Vector3 rel = (b.position + b.size * 0.5f) - camera_position;
						const Vector3 perp = rel - z_axis * z_axis.dot(rel);
						const float radius = float(b.size.length()) * 0.5f;
						if (float(perp.length()) > perp_limit + radius) {
							continue;
						}
					}
					InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(idata.instance->base_data);
					if (geom->material_is_animated || (geom->vsm_shader_dynamic_flags & (RendererVirtualShadowMapStorage::CACHE_DYNAMIC_ANIMATED | RendererVirtualShadowMapStorage::CACHE_DYNAMIC_VERTEX_TIME)) != 0u) {
						vsm_animated_material = true;
					}
					if (idata.instance->mesh_instance.is_valid()) {
						RSG::mesh_storage->mesh_instance_check_for_update(idata.instance->mesh_instance);
						vsm_mesh_instances_checked = true;
					}
					RendererSceneRender::RenderVSMCaster caster;
					caster.geometry_instance = idata.instance_geometry;
					caster.instance = idata.instance->self;
					caster.object_id = uint64_t(idata.instance->object_id);
					caster.extra_margin = idata.instance->extra_margin;
					// GodotNext: vsm_caching (#212).
					caster.shadow_cache_invalidation = idata.instance->shadow_cache_invalidation;
					caster.vsm_last_moved_frame = geom->vsm_last_moved_frame;
					caster.vsm_shader_dynamic_flags = geom->vsm_shader_dynamic_flags;
					caster.vsm_dynamic_reasons = geom->vsm_dynamic_reasons;
					entry.casters.push_back(caster);
				}
				vsm_shadow_data.push_back(entry);
			}

			struct CullVSMBox {
				PagedArray<Instance *> *result = nullptr;
				_FORCE_INLINE_ bool operator()(void *p_data) {
					result->push_back(static_cast<Instance *>(p_data));
					return false;
				}
			};
			// GodotNext: vsm_local_lights (#216). Collect VSM local light casters independently of
			// MAX_UPDATE_SHADOWS = 512 and the 88-slot positional shadow atlas while keeping frustum,
			// distance-fade, visibility-layer and shadow_caster_mask culling.
			for (uint32_t i = 0; i < (uint32_t)scene_cull_result.lights.size(); i++) {
				Instance *pos_ins = scene_cull_result.lights[i];
				InstanceLightData *pos_light = static_cast<InstanceLightData *>(pos_ins->base_data);
				if (pos_light == nullptr || !RSG::light_storage->light_has_shadow(pos_ins->base)) {
					continue;
				}
				// GodotNext: vsm_settings_debug (#221) / rt_shadows (#141) / megalights_visibility (#146). Only lights whose shadow method resolves to VIRTUAL
				// (or RT-overflow fallback lights whose underlying fallback method is VIRTUAL, or MegaLights VSM-method lights when MegaLights is active).
				const RSE::LightShadowMethod pos_sm = RSG::light_storage->light_get_shadow_method(pos_ins->base);
				const bool pos_ml_vsm = RendererRD::MegaLights::light_uses_megalights(ml_view_active, RSG::light_storage->light_get_megalights(pos_ins->base), RSG::light_storage->light_get_type(pos_ins->base), false) &&
						RSG::light_storage->light_get_megalights_shadow_method(pos_ins->base) == RSE::LIGHT_MEGALIGHTS_SHADOW_METHOD_VIRTUAL;
				const bool pos_vsm = pos_ml_vsm || RendererVirtualShadowMapStorage::light_uses_vsm(pos_sm) ||
						(scene_render->rt_light_in_overflow_fallback(pos_light->instance, p_render_buffers) &&
								RendererVirtualShadowMapStorage::light_uses_vsm_fallback(pos_sm));
				if (!pos_vsm) {
					continue;
				}
				if (!RSG::light_storage->light_instance_is_shadow_visible_at_position(pos_light->instance, camera_position)) {
					continue;
				}
				vsm_local_light_count++;
				const uint32_t caster_mask = RSG::light_storage->light_get_shadow_caster_mask(pos_ins->base);
				instance_shadow_cull_result.clear();
				CullVSMBox cull_box;
				cull_box.result = &instance_shadow_cull_result;
				scenario->indexers[Scenario::INDEXER_GEOMETRY].aabb_query(pos_ins->transformed_aabb, cull_box);

				RendererSceneRender::RenderVSMShadowData entry;
				entry.light = pos_light->instance;
				for (uint32_t j = 0; j < instance_shadow_cull_result.size(); j++) {
					Instance *inst = instance_shadow_cull_result[j];
					const bool is_inactive_particle = (inst->base_type == RSE::INSTANCE_PARTICLES) && RSG::particles_storage->particles_is_inactive(inst->base);
					InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(inst->base_data);
					if (!inst->visible || !((1 << inst->base_type) & RSE::INSTANCE_GEOMETRY_MASK) || !geom->can_cast_shadows || !(p_visible_layers & inst->layer_mask & caster_mask) || is_inactive_particle) {
						continue;
					}
					if (geom->material_is_animated || (geom->vsm_shader_dynamic_flags & (RendererVirtualShadowMapStorage::CACHE_DYNAMIC_ANIMATED | RendererVirtualShadowMapStorage::CACHE_DYNAMIC_VERTEX_TIME)) != 0u) {
						vsm_animated_material = true;
					}
					if (inst->mesh_instance.is_valid()) {
						RSG::mesh_storage->mesh_instance_check_for_update(inst->mesh_instance);
						vsm_mesh_instances_checked = true;
					}
					RendererSceneRender::RenderVSMCaster caster;
					caster.geometry_instance = geom->geometry_instance;
					caster.instance = inst->self;
					caster.object_id = uint64_t(inst->object_id);
					caster.extra_margin = inst->extra_margin;
					// GodotNext: vsm_caching (#212).
					caster.shadow_cache_invalidation = inst->shadow_cache_invalidation;
					caster.vsm_last_moved_frame = geom->vsm_last_moved_frame;
					caster.vsm_shader_dynamic_flags = geom->vsm_shader_dynamic_flags;
					caster.vsm_dynamic_reasons = geom->vsm_dynamic_reasons;
					entry.casters.push_back(caster);
				}
				vsm_shadow_data.push_back(entry);
			}

			if (vsm_mesh_instances_checked) {
				RSG::mesh_storage->update_mesh_instances();
			}
			if (vsm_animated_material) {
				RenderingServerDefault::redraw_request();
			}
		}
	}

	//render SDFGI

	{
		// Q: Should this whole block be skipped if we're rendering our reflection probe?

		sdfgi_update_data.update_static = false;
		// GodotNext: vsm_non_nanite (#218), vsm_caching (#212), vsm_local_lights (#216).
		sdfgi_update_data.vsm_shadows = nullptr;
		sdfgi_update_data.vsm_shadow_count = 0;
		sdfgi_update_data.vsm_local_light_count = 0;
		sdfgi_update_data.vsm_invalidations = nullptr;
		sdfgi_update_data.vsm_invalidation_count = 0;
		sdfgi_update_data.vsm_invalidation_epoch = 0;
		sdfgi_update_data.vsm_static_mode_invalidations = 0;

		if (cull.sdfgi.region_count > 0) {
			//update regions
			for (uint32_t i = 0; i < cull.sdfgi.region_count; i++) {
				render_sdfgi_data[i].instances.merge_unordered(scene_cull_result.sdfgi_region_geometry_instances[i]);
				render_sdfgi_data[i].region = i;
			}
			//check if static lights were culled
			bool static_lights_culled = false;
			for (uint32_t i = 0; i < cull.sdfgi.cascade_light_count; i++) {
				if (scene_cull_result.sdfgi_cascade_lights[i].size()) {
					static_lights_culled = true;
					break;
				}
			}

			if (static_lights_culled) {
				sdfgi_update_data.static_cascade_count = cull.sdfgi.cascade_light_count;
				sdfgi_update_data.static_cascade_indices = cull.sdfgi.cascade_light_index;
				sdfgi_update_data.static_positional_lights = scene_cull_result.sdfgi_cascade_lights;
				sdfgi_update_data.update_static = true;
			}
		}

		if (p_reflection_probe.is_null()) {
			sdfgi_update_data.directional_lights = &directional_lights;
			sdfgi_update_data.positional_light_instances = scenario->dynamic_lights.ptr();
			sdfgi_update_data.positional_light_count = scenario->dynamic_lights.size();
			// GodotNext: nextgi_src_relight
			sdfgi_update_data.nextgi_dynamic_light_instances = scenario->nextgi_dynamic_lights.ptr();
			sdfgi_update_data.nextgi_dynamic_light_count = scenario->nextgi_dynamic_lights.size();
			sdfgi_update_data.nextgi_static_light_instances = scenario->static_lights.ptr();
			sdfgi_update_data.nextgi_static_light_count = scenario->static_lights.size();
			// GodotNext: path_tracer_lights_camera (#169).
			sdfgi_update_data.nextgi_disabled_light_instances = scenario->nextgi_disabled_lights.ptr();
			sdfgi_update_data.nextgi_disabled_light_count = scenario->nextgi_disabled_lights.size();
			// GodotNext: vsm_non_nanite (#218), vsm_caching (#212), vsm_local_lights (#216).
			sdfgi_update_data.vsm_shadows = vsm_shadow_data.is_empty() ? nullptr : vsm_shadow_data.ptr();
			sdfgi_update_data.vsm_shadow_count = vsm_shadow_data.size();
			sdfgi_update_data.vsm_local_light_count = vsm_local_light_count;
			sdfgi_update_data.vsm_invalidations = scenario->vsm_invalidations_published.is_empty() ? nullptr : scenario->vsm_invalidations_published.ptr();
			sdfgi_update_data.vsm_invalidation_count = scenario->vsm_invalidations_published.size();
			sdfgi_update_data.vsm_invalidation_epoch = scenario->vsm_invalidation_epoch;
			sdfgi_update_data.vsm_static_mode_invalidations = scenario->vsm_static_mode_invalidations;
			// GodotNext: nextgeo_foliage_wind (#152) & nextgeo_dynamic_wind (#296). Per-scenario World3D wind state & local forces.
			sdfgi_update_data.wind_direction = scenario->wind_direction;
			sdfgi_update_data.wind_strength = scenario->wind_strength;
			sdfgi_update_data.wind_gust_frequency = scenario->wind_gust_frequency;
			scenario->wind_forces_gpu.clear();
			for (uint32_t wf_i = 0u; wf_i < scenario->wind_forces.size(); wf_i++) {
				const Scenario::LocalWindForce &src = scenario->wind_forces[wf_i];
				if (!(src.radius > 1.0e-4f) || !(src.strength > 0.0f)) {
					continue;
				}
				RendererVirtualMeshStorage::WindForceGPU gpu_f;
				gpu_f.position_radius[0] = float(src.position.x);
				gpu_f.position_radius[1] = float(src.position.y);
				gpu_f.position_radius[2] = float(src.position.z);
				gpu_f.position_radius[3] = src.radius;
				const float dlen2 = float(src.direction.length_squared());
				if (dlen2 > 1.0e-10f) {
					const Vector3 nd = src.direction / Math::sqrt(dlen2);
					gpu_f.direction_strength[0] = float(nd.x);
					gpu_f.direction_strength[1] = float(nd.y);
					gpu_f.direction_strength[2] = float(nd.z);
					gpu_f.falloff_flags[1] = 0.0f; // directional
				} else {
					gpu_f.direction_strength[0] = 0.0f;
					gpu_f.direction_strength[1] = 0.0f;
					gpu_f.direction_strength[2] = 0.0f;
					gpu_f.falloff_flags[1] = 1.0f; // radial outward
				}
				gpu_f.direction_strength[3] = src.strength;
				gpu_f.falloff_flags[0] = src.falloff;
				scenario->wind_forces_gpu.push_back(gpu_f);
			}
			sdfgi_update_data.wind_forces = scenario->wind_forces_gpu.is_empty() ? nullptr : scenario->wind_forces_gpu.ptr();
			sdfgi_update_data.wind_force_count = scenario->wind_forces_gpu.size();
		}

		// GodotNext: nextgi_rt_registry / rt_shadows (#141) / megalights_visibility (#146).
		// One selection per scenario per frame, within rt_scene_radius of the first view's camera.
		// No frustum cull: an instance behind the camera and inside the radius stays in the TLAS.
		sdfgi_update_data.nextgi_rt_instances = &scene_cull_result.nextgi_rt_instances;
		const bool nextgi_env = p_environment.is_valid() && scene_render->environment_get_nextgi_enabled(p_environment);
		const bool ml_view_active = p_reflection_probe.is_null() && (RendererRD::MegaLightsInputs::is_requested() || RendererRD::MegaLights::has_pending_check());
		bool rt_shadows_need_tlas = false;
		if (!nextgi_env && p_using_shadows && p_reflection_probe.is_null() && scene_render->rt_view_samples(p_render_buffers, false, p_camera_data->view_count)) {
			for (uint32_t i = 0; i < (uint32_t)scene_cull_result.lights.size() && !rt_shadows_need_tlas; i++) {
				Instance *ins = scene_cull_result.lights[i];
				if (RSG::light_storage->light_has_shadow(ins->base) &&
						RendererVirtualShadowMapStorage::light_uses_rt(RSG::light_storage->light_get_shadow_method(ins->base))) {
					rt_shadows_need_tlas = true;
				}
			}
			for (Instance *dir_ins : scenario->directional_lights) {
				if (rt_shadows_need_tlas) {
					break;
				}
				if (!dir_ins->visible || !(dir_ins->layer_mask & p_visible_layers)) {
					continue;
				}
				if (RSG::light_storage->light_has_shadow(dir_ins->base) &&
						RSG::light_storage->light_directional_get_sky_mode(dir_ins->base) != RSE::LIGHT_DIRECTIONAL_SKY_MODE_SKY_ONLY &&
						RendererVirtualShadowMapStorage::light_uses_rt(RSG::light_storage->light_get_shadow_method(dir_ins->base))) {
					rt_shadows_need_tlas = true;
					break;
				}
			}
		}
		// GodotNext: megalights_visibility (#146). Standalone MegaLights views without NextGI also need the near-field TLAS.
		const bool ml_need_tlas = !nextgi_env && ml_view_active && p_using_shadows && RendererVirtualShadowMapStorage::is_rt_available();
		if (p_reflection_probe.is_null() && (nextgi_env || rt_shadows_need_tlas || ml_need_tlas)) {
			const uint64_t frame = RSG::rasterizer->get_frame_number();
			if (scenario->nextgi_rt_selection_frame != frame) {
				scenario->nextgi_dirty_published = scenario->nextgi_dirty_writing;
				scenario->nextgi_dirty_writing.clear();
				scenario->nextgi_light_published = scenario->nextgi_light_writing;
				scenario->nextgi_light_writing.clear();
				scenario->nextgi_rt_selection.clear();
				scenario->nextgi_rt_selection_frame = frame;
				const float scene_radius = float(GLOBAL_GET("rendering/global_illumination/nextgi/rt_scene_radius"));
				const Vector3 anchor = p_camera_data->main_transform.origin;
				struct RTCandidate {
					Instance *instance = nullptr;
					float angular = 0.0f;
					RID mesh_override;
					Transform3D world;
					bool has_world = false;
					uint32_t element_index = UINT32_MAX;
					// GodotNext: tlas_from_buffer
					RID gpu_source;
					uint32_t gpu_stride = 0;
					uint32_t gpu_count = 0;
					bool gpu_particles = false;
					bool gpu_indirect = false;
				};
				LocalVector<RTCandidate> picked;
				LocalVector<float> angular;
				LocalVector<RendererRD::NextGIRTExclusion> reasons;
				uint32_t not_in_scene = 0;
				uint32_t dynamic_excluded = 0;
				RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
				for (SelfList<Instance> *E = scenario->instances.first(); E; E = E->next()) {
					Instance *instance = E->self();
					const bool standalone_shadow_caster = !nextgi_env && (rt_shadows_need_tlas || ml_need_tlas) && instance->cast_shadows != RSE::SHADOW_CASTING_SETTING_OFF;
					if (!instance->visible || !(instance->baked_light || instance->dynamic_gi || standalone_shadow_caster)) {
						continue;
					}
					const AABB &parent_aabb = instance->transformed_aabb;
					const float parent_distance = parent_aabb.get_center().distance_to(anchor);
					if (instance->base_type == RSE::INSTANCE_PARTICLES) {
						// GodotNext: tlas_from_buffer — one GPU source per system, first draw pass mesh.
						RendererRD::ParticlesStorage *particles_storage = RendererRD::ParticlesStorage::get_singleton();
						if (particles_storage == nullptr || !particles_storage->owns_particles(instance->base) || particles_storage->particles_is_inactive(instance->base)) {
							continue;
						}
						if (parent_distance > scene_radius) {
							continue;
						}
						uint32_t trail_divisor = 1;
						const uint32_t amount = particles_storage->particles_get_amount(instance->base, trail_divisor);
						if (amount == 0) {
							continue;
						}
						RID pass_mesh;
						const int pass_count = particles_storage->particles_get_draw_passes(instance->base);
						for (int pass = 0; pass < pass_count; pass++) {
							const RID pass_rid = particles_storage->particles_get_draw_pass_mesh(instance->base, pass);
							if (pass_rid.is_valid()) {
								pass_mesh = pass_rid;
								break;
							}
						}
						if (pass_mesh.is_null()) {
							continue;
						}
						RTCandidate candidate;
						candidate.instance = instance;
						candidate.angular = RendererRD::nextgi_rt_angular_radius(parent_distance, parent_aabb.size.length() * 0.5f);
						candidate.mesh_override = pass_mesh;
						candidate.world = instance->transform;
						candidate.gpu_source = instance->base;
						candidate.gpu_stride = 20; // Five vec4 per element: three transform rows, colour, custom.
						candidate.gpu_count = amount;
						candidate.gpu_particles = true;
						picked.push_back(candidate);
						angular.push_back(candidate.angular);
						reasons.push_back(RendererRD::NEXTGI_RT_INCLUDED);
						continue;
					}
					if (instance->base_type == RSE::INSTANCE_MULTIMESH) {
						if (mesh_storage == nullptr || !mesh_storage->owns_multimesh(instance->base)) {
							continue;
						}
						if (mesh_storage->multimesh_get_transform_format(instance->base) != RSE::MULTIMESH_TRANSFORM_3D) {
							continue;
						}
						const RID mesh = mesh_storage->multimesh_get_mesh(instance->base);
						if (!mesh_storage->owns_mesh(mesh)) {
							continue;
						}
						const bool indirect = mesh_storage->multimesh_uses_indirect(instance->base);
						const bool excluded = indirect || mesh_storage->multimesh_is_rt_dynamic(instance->base);
						if (excluded) {
							if (parent_distance > scene_radius) {
								continue;
							}
							// The visible count is CPU-known for an animated MultiMesh; an indirect
							// count lives on the GPU and keeps the dynamic exclusion until that lands.
							// -1 means every instance is visible.
							const int visible = mesh_storage->_multimesh_get_visible_instances(instance->base);
							const uint32_t element_count = visible < 0 ? uint32_t(MAX(mesh_storage->_multimesh_get_instance_count(instance->base), 0)) : uint32_t(visible);
							if (element_count == 0) {
								continue;
							}
							RTCandidate candidate;
							candidate.instance = instance;
							candidate.angular = RendererRD::nextgi_rt_angular_radius(parent_distance, parent_aabb.size.length() * 0.5f);
							candidate.mesh_override = mesh;
							candidate.world = instance->transform;
							candidate.gpu_source = instance->base;
							candidate.gpu_stride = mesh_storage->multimesh_get_stride(instance->base);
							candidate.gpu_count = element_count;
							candidate.gpu_indirect = indirect;
							picked.push_back(candidate);
							angular.push_back(candidate.angular);
							reasons.push_back(RendererRD::NEXTGI_RT_INCLUDED);
							continue;
						}
						uint32_t element_count = 0;
						uint32_t stride = 0;
						const float *transforms = mesh_storage->multimesh_get_rt_transforms(instance->base, element_count, stride);
						if (transforms == nullptr || stride < 12) {
							continue;
						}
						// GodotNext: nextgeo_foliage_instancing (#151). Assemblies add one TLAS entry per leaf part.
						const bool mm_has_assembly = RSG::virtual_mesh_storage != nullptr && RSG::virtual_mesh_storage->are_assemblies_enabled() && RSG::virtual_mesh_storage->mesh_has_assembly(mesh);
						LocalVector<RendererVirtualMeshStorage::AssemblyLeafCPU> mm_asm_parts;
						if (mm_has_assembly) {
							RSG::virtual_mesh_storage->mesh_get_assembly_expanded_parts_cpu(mesh, Transform3D(), mm_asm_parts);
						}
						if (mm_has_assembly && !mm_asm_parts.is_empty()) {
							const uint32_t part_stride = uint32_t(mm_asm_parts.size());
							for (uint32_t element = 0; element < element_count; element++) {
								const Transform3D elem_world = RendererRD::nextgi_rt_element_world(instance->transform, transforms + element * stride);
								for (uint32_t p = 0; p < part_stride; p++) {
									const RendererVirtualMeshStorage::AssemblyLeafCPU &leaf = mm_asm_parts[p];
									if (!mesh_storage->owns_mesh(leaf.mesh)) {
										continue;
									}
									const Transform3D world = elem_world * leaf.world_transform;
									const AABB part_aabb = world.xform(leaf.local_aabb.has_surface() ? leaf.local_aabb : mesh_storage->mesh_get_aabb(leaf.mesh));
									const float bound = part_aabb.size.length() * 0.5f;
									const float distance = part_aabb.get_center().distance_to(anchor);
									if (distance > scene_radius) {
										continue;
									}
									if (RendererRD::nextgi_rt_cull_instance(distance, bound, scene_radius) != RendererRD::NEXTGI_RT_INCLUDED) {
										not_in_scene++;
										continue;
									}
									RTCandidate candidate;
									candidate.instance = instance;
									candidate.angular = RendererRD::nextgi_rt_angular_radius(distance, bound);
									candidate.mesh_override = leaf.mesh;
									candidate.world = world;
									candidate.has_world = true;
									candidate.element_index = element * part_stride + p;
									picked.push_back(candidate);
									angular.push_back(candidate.angular);
									reasons.push_back(RendererRD::NEXTGI_RT_INCLUDED);
								}
							}
							continue;
						}
						const AABB mesh_aabb = mesh_storage->mesh_get_aabb(mesh);
						for (uint32_t element = 0; element < element_count; element++) {
							const Transform3D world = RendererRD::nextgi_rt_element_world(instance->transform, transforms + element * stride);
							const AABB element_aabb = world.xform(mesh_aabb);
							const float bound = element_aabb.size.length() * 0.5f;
							const float distance = element_aabb.get_center().distance_to(anchor);
							if (distance > scene_radius) {
								continue;
							}
							if (RendererRD::nextgi_rt_cull_instance(distance, bound, scene_radius) != RendererRD::NEXTGI_RT_INCLUDED) {
								not_in_scene++;
								continue;
							}
							RTCandidate candidate;
							candidate.instance = instance;
							candidate.angular = RendererRD::nextgi_rt_angular_radius(distance, bound);
							candidate.mesh_override = mesh;
							candidate.world = world;
							candidate.has_world = true;
							candidate.element_index = element;
							picked.push_back(candidate);
							angular.push_back(candidate.angular);
							reasons.push_back(RendererRD::NEXTGI_RT_INCLUDED);
						}
						continue;
					}
					const bool skinned = instance->mesh_instance.is_valid();
					if (!RendererRD::nextgi_rt_instance_eligible(instance->base_type == RSE::INSTANCE_MESH, true, true, skinned)) {
						continue;
					}
					// GodotNext: nextgeo_foliage_instancing (#151). Expand active Nanite Assemblies into one TLAS entry per part.
					if (RSG::virtual_mesh_storage != nullptr && RSG::virtual_mesh_storage->are_assemblies_enabled() && RSG::virtual_mesh_storage->mesh_has_assembly(instance->base)) {
						LocalVector<RendererVirtualMeshStorage::AssemblyLeafCPU> asm_parts;
						RSG::virtual_mesh_storage->mesh_get_assembly_expanded_parts_cpu(instance->base, instance->transform, asm_parts);
						if (!asm_parts.is_empty()) {
							for (uint32_t p = 0; p < asm_parts.size(); p++) {
								const RendererVirtualMeshStorage::AssemblyLeafCPU &leaf = asm_parts[p];
								if (mesh_storage == nullptr || !mesh_storage->owns_mesh(leaf.mesh)) {
									continue;
								}
								const AABB part_aabb = leaf.world_transform.xform(leaf.local_aabb.has_surface() ? leaf.local_aabb : mesh_storage->mesh_get_aabb(leaf.mesh));
								const float bound = part_aabb.size.length() * 0.5f;
								const float distance = part_aabb.get_center().distance_to(anchor);
								if (distance > scene_radius) {
									continue;
								}
								if (RendererRD::nextgi_rt_cull_instance(distance, bound, scene_radius) != RendererRD::NEXTGI_RT_INCLUDED) {
									not_in_scene++;
									continue;
								}
								RTCandidate candidate;
								candidate.instance = instance;
								candidate.angular = RendererRD::nextgi_rt_angular_radius(distance, bound);
								candidate.mesh_override = leaf.mesh;
								candidate.world = leaf.world_transform;
								candidate.has_world = true;
								candidate.element_index = p;
								picked.push_back(candidate);
								angular.push_back(candidate.angular);
								reasons.push_back(RendererRD::NEXTGI_RT_INCLUDED);
							}
							continue;
						}
					}
					const float bound = parent_aabb.size.length() * 0.5f;
					if (parent_distance > scene_radius) {
						continue;
					}
					if (RendererRD::nextgi_rt_cull_instance(parent_distance, bound, scene_radius) != RendererRD::NEXTGI_RT_INCLUDED) {
						not_in_scene++;
						continue;
					}
					RTCandidate candidate;
					candidate.instance = instance;
					candidate.angular = RendererRD::nextgi_rt_angular_radius(parent_distance, bound);
					picked.push_back(candidate);
					angular.push_back(candidate.angular);
					reasons.push_back(RendererRD::NEXTGI_RT_INCLUDED);
				}
				if (!reasons.is_empty()) {
					RendererRD::nextgi_rt_apply_instance_cap(angular.ptr(), reasons.ptr(), reasons.size(), RendererRD::NEXTGI_RT_TLAS_CAPACITY);
				}
				uint32_t instance_cap = 0;
				uint32_t selected = 0;
				bool nextgi_rt_mesh_instances_checked = false;
				const float rt_skinned_range = MIN(scene_radius, RendererRD::NEXTGI_RT_ANGULAR_CULL_DISTANCE);
				const float rt_skinned_range_sq = rt_skinned_range * rt_skinned_range;
				for (uint32_t i = 0; i < picked.size(); i++) {
					if (reasons[i] != RendererRD::NEXTGI_RT_INCLUDED) {
						instance_cap++;
						continue;
					}
					Instance *rt_inst = picked[i].instance;
					InstanceGeometryData *geometry_data = static_cast<InstanceGeometryData *>(rt_inst->base_data);
					if (geometry_data == nullptr || geometry_data->geometry_instance == nullptr) {
						continue;
					}
					// GodotNext: nextgeo_skinned_runtime (#160, plan §21.4 contract N8). Off-screen skinned
					// instances inside the NextGI RT range must still run skeleton skinning so their #59 RT
					// proxy BLASes stay current and refit cleanly when frustum-culled from the main view.
					if (rt_inst->mesh_instance.is_valid()) {
						const Vector3 inst_origin = picked[i].has_world ? picked[i].world.origin : rt_inst->transform.origin;
						const Vector3 inst_center = rt_inst->transformed_aabb.has_surface() ? rt_inst->transformed_aabb.get_center() : inst_origin;
						if (anchor.distance_squared_to(inst_origin) <= rt_skinned_range_sq || anchor.distance_squared_to(inst_center) <= rt_skinned_range_sq) {
							RSG::mesh_storage->mesh_instance_check_for_update(rt_inst->mesh_instance);
							nextgi_rt_mesh_instances_checked = true;
						}
					}
					RendererSceneRender::NextGIRTInstance rt_instance;
					rt_instance.geometry_instance = geometry_data->geometry_instance;
					rt_instance.lightmapped = rt_inst->lightmap != nullptr;
					rt_instance.angular_radius = angular[i];
					rt_instance.mesh_override = picked[i].mesh_override;
					rt_instance.rt_transform = picked[i].world;
					rt_instance.has_rt_transform = picked[i].has_world;
					rt_instance.element_index = picked[i].element_index;
					rt_instance.gpu_source = picked[i].gpu_source;
					rt_instance.gpu_stride = picked[i].gpu_stride;
					rt_instance.gpu_count = picked[i].gpu_count;
					rt_instance.gpu_particles = picked[i].gpu_particles;
					rt_instance.gpu_indirect = picked[i].gpu_indirect;
					// GodotNext: nextgi_shadow_policy (#145)
					rt_instance.shadow_layers = rt_inst->cast_shadows != RSE::SHADOW_CASTING_SETTING_OFF ? rt_inst->layer_mask : 0u;
					scenario->nextgi_rt_selection.push_back(rt_instance);
					selected += picked[i].gpu_source.is_valid() ? picked[i].gpu_count : 1;
				}
				if (nextgi_rt_mesh_instances_checked) {
					RSG::mesh_storage->update_mesh_instances();
				}
				scenario->nextgi_rt_not_in_scene = not_in_scene;
				scenario->nextgi_rt_instance_cap = instance_cap;
				scenario->nextgi_rt_dynamic_excluded = dynamic_excluded;
				scenario->nextgi_rt_selected = selected;
				scenario->nextgi_rt_denominator = not_in_scene + instance_cap + dynamic_excluded + selected;
			}
			scene_cull_result.nextgi_far_sources.clear();
			const bool far_field_enabled = bool(GLOBAL_GET("rendering/global_illumination/nextgi/far_field")) ||
					bool(GLOBAL_GET("rendering/megalights/far_field")) ||
					RendererRD::MegaLights::check_wants_far_field();
			if (far_field_enabled) {
				RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
				RendererRD::MaterialStorage *material_storage = RendererRD::MaterialStorage::get_singleton();
				const float near_distance = float(GLOBAL_GET("rendering/global_illumination/nextgi/rt_scene_radius"));
				const float far_distance = float(GLOBAL_GET("rendering/global_illumination/nextgi/far_field_distance"));
				const Vector3 camera = p_camera_data->main_transform.origin;
				for (SelfList<Instance> *E = scenario->instances.first(); E; E = E->next()) {
					const Instance *instance = E->self();
					if (instance->base_type != RSE::INSTANCE_MESH && instance->base_type != RSE::INSTANCE_MULTIMESH) {
						continue;
					}
					const RID mesh = instance->base_type == RSE::INSTANCE_MULTIMESH ? mesh_storage->multimesh_get_mesh(instance->base) : instance->base;
					if (mesh_storage == nullptr || !mesh_storage->owns_mesh(mesh)) {
						continue;
					}
					NextGIFarSource source;
					source.mesh = mesh;
					source.mode = instance->far_field_mode;
					source.visibility_end = MAX(instance->visibility_range_end + instance->visibility_range_end_margin, 0.0f);
					source.revision = mesh_storage->mesh_nextgi_rt_is_blas_dirty(mesh) ? 1u : 0u;
					bool opaque = false;
					const int surface_count = mesh_storage->mesh_get_surface_count(mesh);
					source.materials.resize(surface_count);
					for (int surface = 0; surface < surface_count; surface++) {
						RendererRD::MeshStorage::NextGIRTSurfaceInfo info;
						if (!mesh_storage->mesh_nextgi_rt_get_surface_info(mesh, surface, info) || !info.eligible) {
							continue;
						}
						RID material = instance->material_override.is_valid() ? instance->material_override : (surface < instance->materials.size() && instance->materials[surface].is_valid() ? instance->materials[surface] : info.material);
						if (material_storage != nullptr && material.is_valid() && material_storage->material_get_nextgi_rt_class(material) != RendererRD::MaterialStorage::ShaderData::NEXTGI_RT_OPAQUE) {
							continue;
						}
						source.materials.write[surface] = material;
						opaque = true;
					}
					auto append_source = [&](const Transform3D &p_transform, const AABB &p_bounds) {
						if (!NextGIFarField::include_source(source, instance->visible, instance->baked_light, opaque, instance->mesh_instance.is_valid(), mesh_storage->mesh_nextgi_rt_is_dynamic(mesh), near_distance)) {
							return;
						}
						if (!NextGIFarField::intersects_shell(p_bounds, camera, near_distance, far_distance)) {
							return;
						}
						source.transform = p_transform;
						source.bounds = p_bounds;
						scene_cull_result.nextgi_far_sources.push_back(source);
					};
					if (instance->base_type == RSE::INSTANCE_MESH) {
						append_source(instance->transform, instance->transformed_aabb);
						continue;
					}
					if (mesh_storage->multimesh_get_transform_format(instance->base) != RSE::MULTIMESH_TRANSFORM_3D || mesh_storage->multimesh_is_rt_dynamic(instance->base) || mesh_storage->multimesh_uses_indirect(instance->base)) {
						continue;
					}
					uint32_t count = 0;
					uint32_t stride = 0;
					const float *transforms = mesh_storage->multimesh_get_rt_transforms(instance->base, count, stride);
					if (transforms == nullptr || stride < 12) {
						continue;
					}
					const AABB mesh_bounds = mesh_storage->mesh_get_aabb(mesh);
					for (uint32_t element = 0; element < count; element++) {
						const Transform3D world = RendererRD::nextgi_rt_element_world(instance->transform, transforms + element * stride);
						append_source(world, world.xform(mesh_bounds));
					}
				}
			}
			sdfgi_update_data.nextgi_far_sources = scene_cull_result.nextgi_far_sources.ptr();
			sdfgi_update_data.nextgi_far_source_count = scene_cull_result.nextgi_far_sources.size();
			sdfgi_update_data.nextgi_rt_denominator = scenario->nextgi_rt_denominator;
			sdfgi_update_data.nextgi_rt_not_in_scene = scenario->nextgi_rt_not_in_scene;
			sdfgi_update_data.nextgi_rt_instance_cap = scenario->nextgi_rt_instance_cap;
			sdfgi_update_data.nextgi_rt_dynamic_excluded = scenario->nextgi_rt_dynamic_excluded;
			sdfgi_update_data.nextgi_rt_selected = scenario->nextgi_rt_selected;
			scene_cull_result.nextgi_dirty_volumes.clear();
			scene_cull_result.nextgi_light_volumes.clear();
			scene_cull_result.nextgi_directional_light_dirty = false;
			for (const NextGIRegistryDirtyEvent &event : scenario->nextgi_dirty_published) {
				scene_cull_result.nextgi_dirty_volumes.push_back(RendererRD::nextgi_src_event_bounds(event.old_aabb, event.has_old, event.new_aabb, event.has_new));
			}
			for (const NextGIRegistryLightEvent &event : scenario->nextgi_light_published) {
				if (event.directional) {
					scene_cull_result.nextgi_directional_light_dirty = true;
					continue;
				}
				if (event.bake == int(RendererRD::NEXTGI_LIGHT_DISABLED)) {
					continue;
				}
				scene_cull_result.nextgi_light_volumes.push_back(RendererRD::nextgi_src_event_bounds(event.old_aabb, true, event.new_aabb, true));
			}
			sdfgi_update_data.nextgi_dirty_volumes = scene_cull_result.nextgi_dirty_volumes.ptr();
			sdfgi_update_data.nextgi_dirty_volume_count = scene_cull_result.nextgi_dirty_volumes.size();
			sdfgi_update_data.nextgi_light_volumes = scene_cull_result.nextgi_light_volumes.ptr();
			sdfgi_update_data.nextgi_light_volume_count = scene_cull_result.nextgi_light_volumes.size();
			sdfgi_update_data.nextgi_directional_light_dirty = scene_cull_result.nextgi_directional_light_dirty;
			for (const RendererSceneRender::NextGIRTInstance &rt_instance : scenario->nextgi_rt_selection) {
				scene_cull_result.nextgi_rt_instances.push_back(rt_instance);
			}
		}

		// GodotNext: df_shadows (#214, plan §21.3 contract S7). Collect visible shadow-casting meshes and
		// static 3D MultiMeshes for PS global/mesh SDF shadows whenever this view has any active DF light.
		sdfgi_update_data.df_sdf_instances = nullptr;
		if (p_using_shadows && scene_render->df_view_samples(p_render_buffers, p_reflection_probe.is_valid(), p_camera_data->view_count)) {
			float df_max_radius = 0.0f;
			uint32_t df_dir_seen = 0;
			for (Instance *dir_ins : scenario->directional_lights) {
				if (!dir_ins->visible || !(dir_ins->layer_mask & p_visible_layers)) {
					continue;
				}
				if (df_dir_seen >= RendererSceneRender::MAX_DIRECTIONAL_LIGHTS) {
					break;
				}
				df_dir_seen++;
				if (!RSG::light_storage->light_has_shadow(dir_ins->base) || RSG::light_storage->light_directional_get_sky_mode(dir_ins->base) == RSE::LIGHT_DIRECTIONAL_SKY_MODE_SKY_ONLY) {
					continue;
				}
				const RSE::LightShadowMethod sm = RSG::light_storage->light_get_shadow_method(dir_ins->base);
				const float smax = RSG::light_storage->light_get_param(dir_ins->base, RSE::LIGHT_PARAM_SHADOW_MAX_DISTANCE);
				const float dstart = RSG::light_storage->light_get_param(dir_ins->base, RSE::LIGHT_PARAM_DISTANCE_FIELD_SHADOW_START);
				const float ddist = RSG::light_storage->light_get_param(dir_ins->base, RSE::LIGHT_PARAM_DISTANCE_FIELD_SHADOW_DISTANCE);
				if (RendererVirtualShadowMapStorage::light_uses_df(sm)) {
					df_max_radius = MAX(df_max_radius, ddist > 0.0f ? ddist : (smax > 0.0f ? smax : 2000.0f));
				} else if (RendererVirtualShadowMapStorage::df_directional_handoff_start(dstart, ddist, smax, true) > 0.0f) {
					df_max_radius = MAX(df_max_radius, ddist);
				}
			}
			for (uint32_t i = 0; i < (uint32_t)scene_cull_result.lights.size(); i++) {
				Instance *pos_ins = scene_cull_result.lights[i];
				if (!RSG::light_storage->light_has_shadow(pos_ins->base)) {
					continue;
				}
				if (RendererVirtualShadowMapStorage::light_uses_df(RSG::light_storage->light_get_shadow_method(pos_ins->base))) {
					const float ldist = float(pos_ins->transform.origin.distance_to(camera_position)) + RSG::light_storage->light_get_param(pos_ins->base, RSE::LIGHT_PARAM_RANGE);
					df_max_radius = MAX(df_max_radius, MAX(ldist, 200.0f));
				}
			}
			// GodotNext: megalights_visibility (#146). Collect static SDF instances when MegaLights SWRT continuation is enabled.
			const bool ml_swrt_needed = ml_view_active &&
					(bool(GLOBAL_GET("rendering/megalights/swrt_continuation")) || RendererRD::MegaLights::check_wants_swrt());
			if (ml_swrt_needed) {
				df_max_radius = MAX(df_max_radius, 200.0f);
			}
			if (df_max_radius > 0.0f) {
				const float collect_radius = CLAMP(df_max_radius, 200.0f, 3200.0f);
				const Vector3 anchor = p_camera_data->main_transform.origin;
				RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
				for (SelfList<Instance> *E = scenario->instances.first(); E; E = E->next()) {
					Instance *instance = E->self();
					if (!instance->visible || instance->cast_shadows == RSE::SHADOW_CASTING_SETTING_OFF) {
						continue;
					}
					if (instance->mesh_instance.is_valid()) {
						continue; // Skinned/blend-shape meshes have no static mesh SDF.
					}
					InstanceGeometryData *geometry_data = static_cast<InstanceGeometryData *>(instance->base_data);
					if (geometry_data == nullptr || geometry_data->geometry_instance == nullptr) {
						continue;
					}
					if (instance->base_type == RSE::INSTANCE_MESH) {
						const AABB &box = instance->transformed_aabb;
						const Vector3 closest(CLAMP(anchor.x, box.position.x, box.position.x + box.size.x), CLAMP(anchor.y, box.position.y, box.position.y + box.size.y), CLAMP(anchor.z, box.position.z, box.position.z + box.size.z));
						if (float(closest.distance_to(anchor)) > collect_radius) {
							continue;
						}
						RendererSceneRender::NextGIRTInstance rt_instance;
						rt_instance.geometry_instance = geometry_data->geometry_instance;
						rt_instance.lightmapped = instance->lightmap != nullptr;
						rt_instance.shadow_layers = instance->layer_mask;
						scene_cull_result.df_sdf_instances.push_back(rt_instance);
					} else if (instance->base_type == RSE::INSTANCE_MULTIMESH && mesh_storage != nullptr && mesh_storage->owns_multimesh(instance->base)) {
						if (mesh_storage->multimesh_get_transform_format(instance->base) != RSE::MULTIMESH_TRANSFORM_3D || mesh_storage->multimesh_uses_indirect(instance->base) || mesh_storage->multimesh_is_rt_dynamic(instance->base)) {
							continue;
						}
						const RID mesh = mesh_storage->multimesh_get_mesh(instance->base);
						if (!mesh_storage->owns_mesh(mesh)) {
							continue;
						}
						uint32_t element_count = 0;
						uint32_t stride = 0;
						const float *transforms = mesh_storage->multimesh_get_rt_transforms(instance->base, element_count, stride);
						if (transforms == nullptr || stride < 12) {
							continue;
						}
						const AABB mesh_aabb = mesh_storage->mesh_get_aabb(mesh);
						for (uint32_t element = 0; element < element_count; element++) {
							const Transform3D world = RendererRD::nextgi_rt_element_world(instance->transform, transforms + element * stride);
							const AABB elem_aabb = world.xform(mesh_aabb);
							const Vector3 closest(CLAMP(anchor.x, elem_aabb.position.x, elem_aabb.position.x + elem_aabb.size.x), CLAMP(anchor.y, elem_aabb.position.y, elem_aabb.position.y + elem_aabb.size.y), CLAMP(anchor.z, elem_aabb.position.z, elem_aabb.position.z + elem_aabb.size.z));
							if (float(closest.distance_to(anchor)) > collect_radius) {
								continue;
							}
							RendererSceneRender::NextGIRTInstance rt_instance;
							rt_instance.geometry_instance = geometry_data->geometry_instance;
							rt_instance.mesh_override = mesh;
							rt_instance.rt_transform = world;
							rt_instance.has_rt_transform = true;
							rt_instance.element_index = element;
							rt_instance.lightmapped = instance->lightmap != nullptr;
							rt_instance.shadow_layers = instance->layer_mask;
							scene_cull_result.df_sdf_instances.push_back(rt_instance);
						}
					}
				}
				sdfgi_update_data.df_sdf_instances = &scene_cull_result.df_sdf_instances;
			}
		}
	}

	//append the directional lights to the lights culled
	for (int i = 0; i < directional_lights.size(); i++) {
		scene_cull_result.light_instances.push_back(directional_lights[i]);
	}

	RID camera_attributes;
	if (p_force_camera_attributes.is_valid()) {
		camera_attributes = p_force_camera_attributes;
	} else {
		camera_attributes = scenario->camera_attributes;
	}

	/* PROCESS GEOMETRY AND DRAW SCENE */

	RID occluders_tex;
	const RendererSceneRender::CameraData *prev_camera_data = p_camera_data;
	if (p_viewport.is_valid()) {
		occluders_tex = RSG::viewport->viewport_get_occluder_debug_texture(p_viewport);
		prev_camera_data = RSG::viewport->viewport_get_prev_camera_data(p_viewport);
	}

	RENDER_TIMESTAMP("Render 3D Scene");
	scene_render->render_scene(p_render_buffers, p_camera_data, prev_camera_data, scene_cull_result.geometry_instances, scene_cull_result.light_instances, scene_cull_result.reflections, scene_cull_result.voxel_gi_instances, scene_cull_result.decals, scene_cull_result.lightmaps, scene_cull_result.fog_volumes, p_environment, camera_attributes, p_compositor, p_shadow_atlas, occluders_tex, p_reflection_probe.is_valid() ? RID() : scenario->reflection_atlas, p_reflection_probe, p_reflection_probe_pass, p_screen_mesh_lod_threshold, render_shadow_data, max_shadows_used, render_sdfgi_data, cull.sdfgi.region_count, p_window_output_max_value, &sdfgi_update_data, r_render_info);
	// GodotNext: vsm_caching (#212). Whether a page-marking view applied this scenario's published invalidations;
	// until one has, the next publish keeps them.
	if (scenario->vsm_invalidation_epoch != 0 && RendererVirtualShadowMapStorage::last_applied_invalidation_epoch == scenario->vsm_invalidation_epoch) {
		scenario->vsm_invalidations_applied = true;
	}

	if (p_viewport.is_valid()) {
		RSG::viewport->viewport_set_prev_camera_data(p_viewport, p_camera_data);
	}

	for (uint32_t i = 0; i < max_shadows_used; i++) {
		render_shadow_data[i].instances.clear();
	}
	max_shadows_used = 0;
	// GodotNext: vsm_non_nanite (#218), vsm_caching (#212)
	vsm_shadow_data.clear();
	sdfgi_update_data.vsm_shadows = nullptr;
	sdfgi_update_data.vsm_shadow_count = 0;
	sdfgi_update_data.vsm_invalidations = nullptr;
	sdfgi_update_data.vsm_invalidation_count = 0;
	sdfgi_update_data.vsm_invalidation_epoch = 0;
	sdfgi_update_data.vsm_static_mode_invalidations = 0;

	for (uint32_t i = 0; i < cull.sdfgi.region_count; i++) {
		render_sdfgi_data[i].instances.clear();
	}
}

RID RendererSceneCull::_render_get_environment(RID p_camera, RID p_scenario) {
	Camera *camera = camera_owner.get_or_null(p_camera);
	if (camera && scene_render->is_environment(camera->env)) {
		return camera->env;
	}

	Scenario *scenario = scenario_owner.get_or_null(p_scenario);
	if (!scenario) {
		return RID();
	}
	if (scene_render->is_environment(scenario->environment)) {
		return scenario->environment;
	}

	if (scene_render->is_environment(scenario->fallback_environment)) {
		return scenario->fallback_environment;
	}

	return RID();
}

RID RendererSceneCull::_render_get_compositor(RID p_camera, RID p_scenario) {
	Camera *camera = camera_owner.get_or_null(p_camera);
	if (camera && scene_render->is_compositor(camera->compositor)) {
		return camera->compositor;
	}

	Scenario *scenario = scenario_owner.get_or_null(p_scenario);
	if (scenario && scene_render->is_compositor(scenario->compositor)) {
		return scenario->compositor;
	}

	return RID();
}

void RendererSceneCull::render_empty_scene(const Ref<RenderSceneBuffers> &p_render_buffers, RID p_scenario, RID p_shadow_atlas, float p_window_output_max_value) {
#ifndef _3D_DISABLED
	Scenario *scenario = scenario_owner.get_or_null(p_scenario);

	RID environment;
	if (scenario->environment.is_valid()) {
		environment = scenario->environment;
	} else {
		environment = scenario->fallback_environment;
	}
	RID compositor = scenario->compositor;
	RENDER_TIMESTAMP("Render Empty 3D Scene");

	RendererSceneRender::CameraData camera_data;
	camera_data.set_camera(Transform3D(), Projection(), true, false);

	scene_render->render_scene(p_render_buffers, &camera_data, &camera_data, PagedArray<RenderGeometryInstance *>(), PagedArray<RID>(), PagedArray<RID>(), PagedArray<RID>(), PagedArray<RID>(), PagedArray<RID>(), PagedArray<RID>(), environment, RID(), compositor, p_shadow_atlas, RID(), scenario->reflection_atlas, RID(), 0, 0, nullptr, 0, nullptr, 0, p_window_output_max_value, nullptr);
#endif
}

bool RendererSceneCull::_render_reflection_probe_step(Instance *p_instance, int p_step) {
	InstanceReflectionProbeData *reflection_probe = static_cast<InstanceReflectionProbeData *>(p_instance->base_data);
	Scenario *scenario = p_instance->scenario;
	ERR_FAIL_NULL_V(scenario, true);

	RenderingServerDefault::redraw_request(); //update, so it updates in editor

	if (p_step == 0) {
		if (!RSG::light_storage->reflection_probe_instance_begin_render(reflection_probe->instance, scenario->reflection_atlas)) {
			return true; // All full, no atlas entry to render to.
		}
	} else if (!RSG::light_storage->reflection_probe_has_atlas_index(reflection_probe->instance)) {
		// We don't have an atlas to render to, just round off.
		// This is likely due to the atlas being reset.
		// If so the probe will be marked as dirty and start over.
		return true;
	}

	if (p_step == 0) {
		static const Vector3 view_normals[6] = {
			Vector3(+1, 0, 0),
			Vector3(-1, 0, 0),
			Vector3(0, +1, 0),
			Vector3(0, -1, 0),
			Vector3(0, 0, +1),
			Vector3(0, 0, -1)
		};
		static const Vector3 view_up[6] = {
			Vector3(0, -1, 0),
			Vector3(0, -1, 0),
			Vector3(0, 0, +1),
			Vector3(0, 0, -1),
			Vector3(0, -1, 0),
			Vector3(0, -1, 0)
		};

		Vector3 probe_size = RSG::light_storage->reflection_probe_get_size(p_instance->base);
		Vector3 origin_offset = RSG::light_storage->reflection_probe_get_origin_offset(p_instance->base);
		float max_distance = RSG::light_storage->reflection_probe_get_origin_max_distance(p_instance->base);
		float atlas_size = RSG::light_storage->reflection_atlas_get_size(scenario->reflection_atlas);
		float mesh_lod_threshold = RSG::light_storage->reflection_probe_get_mesh_lod_threshold(p_instance->base) / atlas_size;
		bool use_shadows = RSG::light_storage->reflection_probe_renders_shadows(p_instance->base);
		RID shadow_atlas = use_shadows ? scenario->reflection_probe_shadow_atlas : RID();
		RID environment = scenario->environment.is_valid() ? scenario->environment : scenario->fallback_environment;
		Ref<RenderSceneBuffers> render_buffers = RSG::light_storage->reflection_probe_atlas_get_render_buffers(scenario->reflection_atlas);
		for (uint32_t face = 0; face < 6; face++) {
			// Compute distance from origin offset to the actual view distance limit.
			Vector3 edge = view_normals[face] * probe_size / 2;
			float distance = Math::abs(view_normals[face].dot(edge) - view_normals[face].dot(origin_offset));
			max_distance = MAX(max_distance, distance);

			// Render cubemap side.
			Projection cm;
			cm.set_perspective(90, 1, 0.01, max_distance);

			Transform3D local_view;
			local_view.set_look_at(origin_offset, origin_offset + view_normals[face], view_up[face]);

			RendererSceneRender::CameraData camera_data;
			Transform3D xform = p_instance->transform * local_view;
			camera_data.set_camera(xform, cm, false, false);

			RENDER_TIMESTAMP("Render ReflectionProbe, Face " + itos(face));
			_render_scene(&camera_data, render_buffers, environment, RID(), RID(), RSG::light_storage->reflection_probe_get_cull_mask(p_instance->base), p_instance->scenario->self, RID(), shadow_atlas, reflection_probe->instance, face, mesh_lod_threshold, use_shadows);
		}

		RSG::light_storage->reflection_probe_instance_end_render(reflection_probe->instance, scenario->reflection_atlas);
	} else {
		// Do roughness postprocess step until it believes it's done.
		RENDER_TIMESTAMP("Post-Process ReflectionProbe, Step " + itos(p_step));
		return RSG::light_storage->reflection_probe_instance_postprocess_step(reflection_probe->instance);
	}

	return false;
}

void RendererSceneCull::render_probes() {
	/* REFLECTION PROBES */

	SelfList<InstanceReflectionProbeData> *ref_probe = reflection_probe_render_list.first();
	Vector<SelfList<InstanceReflectionProbeData> *> done_list;

	bool busy = false;

	if (ref_probe) {
		RENDER_TIMESTAMP("Render ReflectionProbes");

		while (ref_probe) {
			SelfList<InstanceReflectionProbeData> *next = ref_probe->next();
			RID base = ref_probe->self()->owner->base;

			switch (RSG::light_storage->reflection_probe_get_update_mode(base)) {
				case RSE::REFLECTION_PROBE_UPDATE_ONCE: {
					if (busy) { // Already rendering something.
						break;
					}

					bool done = _render_reflection_probe_step(ref_probe->self()->owner, ref_probe->self()->render_step);
					if (done) {
						done_list.push_back(ref_probe);
					} else {
						ref_probe->self()->render_step++;
					}

					busy = true; // Do not render another one of this kind.
				} break;
				case RSE::REFLECTION_PROBE_UPDATE_ALWAYS: {
					int step = 0;
					bool done = false;
					while (!done) {
						done = _render_reflection_probe_step(ref_probe->self()->owner, step);
						step++;
					}

					done_list.push_back(ref_probe);
				} break;
			}

			ref_probe = next;
		}

		// Now remove from our list
		for (SelfList<InstanceReflectionProbeData> *rp : done_list) {
			reflection_probe_render_list.remove(rp);
		}
	}

	/* VOXEL GIS */

	SelfList<InstanceVoxelGIData> *voxel_gi = voxel_gi_update_list.first();

	if (voxel_gi) {
		RENDER_TIMESTAMP("Render VoxelGI");
	}

	while (voxel_gi) {
		SelfList<InstanceVoxelGIData> *next = voxel_gi->next();

		InstanceVoxelGIData *probe = voxel_gi->self();
		//Instance *instance_probe = probe->owner;

		//check if probe must be setup, but don't do if on the lighting thread

		bool cache_dirty = false;
		int cache_count = 0;
		{
			int light_cache_size = probe->light_cache.size();
			const InstanceVoxelGIData::LightCache *caches = probe->light_cache.ptr();
			const RID *instance_caches = probe->light_instances.ptr();

			int idx = 0; //must count visible lights
			for (Instance *E : probe->lights) {
				Instance *instance = E;
				InstanceLightData *instance_light = (InstanceLightData *)instance->base_data;
				if (!instance->visible) {
					continue;
				}
				if (cache_dirty) {
					//do nothing, since idx must count all visible lights anyway
				} else if (idx >= light_cache_size) {
					cache_dirty = true;
				} else {
					const InstanceVoxelGIData::LightCache *cache = &caches[idx];

					if (
							instance_caches[idx] != instance_light->instance ||
							cache->has_shadow != RSG::light_storage->light_has_shadow(instance->base) ||
							cache->type != RSG::light_storage->light_get_type(instance->base) ||
							cache->transform != instance->transform ||
							cache->color != RSG::light_storage->light_get_color(instance->base) ||
							cache->energy != RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_ENERGY) ||
							cache->intensity != RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_INTENSITY) ||
							cache->bake_energy != RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_INDIRECT_ENERGY) ||
							cache->radius != RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_RANGE) ||
							cache->attenuation != RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_ATTENUATION) ||
							cache->spot_angle != RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_SPOT_ANGLE) ||
							cache->spot_attenuation != RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_SPOT_ATTENUATION) ||
							cache->area_size != RSG::light_storage->light_area_get_size(instance->base) ||
							cache->area_normalize_energy != RSG::light_storage->light_area_get_normalize_energy(instance->base) ||
							cache->area_texture != RSG::light_storage->light_area_get_texture(instance->base)) {
						cache_dirty = true;
					}
				}

				idx++;
			}

			for (const Instance *instance : probe->owner->scenario->directional_lights) {
				InstanceLightData *instance_light = (InstanceLightData *)instance->base_data;
				if (!instance->visible) {
					continue;
				}
				if (cache_dirty) {
					//do nothing, since idx must count all visible lights anyway
				} else if (idx >= light_cache_size) {
					cache_dirty = true;
				} else {
					const InstanceVoxelGIData::LightCache *cache = &caches[idx];

					if (
							instance_caches[idx] != instance_light->instance ||
							cache->has_shadow != RSG::light_storage->light_has_shadow(instance->base) ||
							cache->type != RSG::light_storage->light_get_type(instance->base) ||
							cache->transform != instance->transform ||
							cache->color != RSG::light_storage->light_get_color(instance->base) ||
							cache->energy != RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_ENERGY) ||
							cache->intensity != RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_INTENSITY) ||
							cache->bake_energy != RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_INDIRECT_ENERGY) ||
							cache->radius != RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_RANGE) ||
							cache->attenuation != RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_ATTENUATION) ||
							cache->spot_angle != RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_SPOT_ANGLE) ||
							cache->spot_attenuation != RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_SPOT_ATTENUATION) ||
							cache->sky_mode != RSG::light_storage->light_directional_get_sky_mode(instance->base)) {
						cache_dirty = true;
					}
				}

				idx++;
			}

			if (idx != light_cache_size) {
				cache_dirty = true;
			}

			cache_count = idx;
		}

		bool update_lights = scene_render->voxel_gi_needs_update(probe->probe_instance);

		if (cache_dirty) {
			probe->light_cache.resize(cache_count);
			probe->light_instances.resize(cache_count);

			if (cache_count) {
				InstanceVoxelGIData::LightCache *caches = probe->light_cache.ptrw();
				RID *instance_caches = probe->light_instances.ptrw();

				int idx = 0; //must count visible lights
				for (Instance *E : probe->lights) {
					Instance *instance = E;
					InstanceLightData *instance_light = (InstanceLightData *)instance->base_data;
					if (!instance->visible) {
						continue;
					}

					InstanceVoxelGIData::LightCache *cache = &caches[idx];

					instance_caches[idx] = instance_light->instance;
					cache->has_shadow = RSG::light_storage->light_has_shadow(instance->base);
					cache->type = RSG::light_storage->light_get_type(instance->base);
					cache->transform = instance->transform;
					cache->color = RSG::light_storage->light_get_color(instance->base);
					cache->energy = RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_ENERGY);
					cache->intensity = RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_INTENSITY);
					cache->bake_energy = RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_INDIRECT_ENERGY);
					cache->radius = RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_RANGE);
					cache->attenuation = RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_ATTENUATION);
					cache->spot_angle = RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_SPOT_ANGLE);
					cache->spot_attenuation = RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_SPOT_ATTENUATION);
					cache->area_size = RSG::light_storage->light_area_get_size(instance->base);
					cache->area_normalize_energy = RSG::light_storage->light_area_get_normalize_energy(instance->base);
					cache->area_texture = RSG::light_storage->light_area_get_texture(instance->base);
					idx++;
				}
				for (const Instance *instance : probe->owner->scenario->directional_lights) {
					InstanceLightData *instance_light = (InstanceLightData *)instance->base_data;
					if (!instance->visible) {
						continue;
					}

					InstanceVoxelGIData::LightCache *cache = &caches[idx];

					instance_caches[idx] = instance_light->instance;
					cache->has_shadow = RSG::light_storage->light_has_shadow(instance->base);
					cache->type = RSG::light_storage->light_get_type(instance->base);
					cache->transform = instance->transform;
					cache->color = RSG::light_storage->light_get_color(instance->base);
					cache->energy = RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_ENERGY);
					cache->intensity = RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_INTENSITY);
					cache->bake_energy = RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_INDIRECT_ENERGY);
					cache->radius = RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_RANGE);
					cache->attenuation = RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_ATTENUATION);
					cache->spot_angle = RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_SPOT_ANGLE);
					cache->spot_attenuation = RSG::light_storage->light_get_param(instance->base, RSE::LIGHT_PARAM_SPOT_ATTENUATION);
					cache->sky_mode = RSG::light_storage->light_directional_get_sky_mode(instance->base);

					idx++;
				}
			}

			update_lights = true;
		}

		scene_cull_result.geometry_instances.clear();

		RID instance_pair_buffer[MAX_INSTANCE_PAIRS];

		for (Instance *E : probe->dynamic_geometries) {
			Instance *ins = E;
			if (!ins->visible) {
				continue;
			}
			InstanceGeometryData *geom = (InstanceGeometryData *)ins->base_data;

			if (ins->scenario && ins->array_index >= 0 && (ins->scenario->instance_data[ins->array_index].flags & InstanceData::FLAG_GEOM_VOXEL_GI_DIRTY)) {
				uint32_t idx = 0;
				for (const Instance *F : geom->voxel_gi_instances) {
					InstanceVoxelGIData *voxel_gi2 = static_cast<InstanceVoxelGIData *>(F->base_data);

					instance_pair_buffer[idx++] = voxel_gi2->probe_instance;
					if (idx == MAX_INSTANCE_PAIRS) {
						break;
					}
				}

				ERR_FAIL_NULL(geom->geometry_instance);
				geom->geometry_instance->pair_voxel_gi_instances(instance_pair_buffer, idx);

				ins->scenario->instance_data[ins->array_index].flags &= ~InstanceData::FLAG_GEOM_VOXEL_GI_DIRTY;
			}

			ERR_FAIL_NULL(geom->geometry_instance);
			scene_cull_result.geometry_instances.push_back(geom->geometry_instance);
		}

		scene_render->voxel_gi_update(probe->probe_instance, update_lights, probe->light_instances, scene_cull_result.geometry_instances);

		voxel_gi_update_list.remove(voxel_gi);

		voxel_gi = next;
	}
}

void RendererSceneCull::render_particle_colliders() {
	while (heightfield_particle_colliders_update_list.begin()) {
		Instance *hfpc = *heightfield_particle_colliders_update_list.begin();

		if (hfpc->scenario && hfpc->base_type == RSE::INSTANCE_PARTICLES_COLLISION && RSG::particles_storage->particles_collision_is_heightfield(hfpc->base)) {
			//update heightfield
			instance_cull_result.clear();
			scene_cull_result.geometry_instances.clear();

			struct CullAABB {
				PagedArray<Instance *> *result;
				uint32_t heightfield_mask;
				_FORCE_INLINE_ bool operator()(void *p_data) {
					Instance *p_instance = (Instance *)p_data;
					if (p_instance->layer_mask & heightfield_mask) {
						result->push_back(p_instance);
					}
					return false;
				}
			};

			CullAABB cull_aabb;
			cull_aabb.result = &instance_cull_result;
			cull_aabb.heightfield_mask = RSG::particles_storage->particles_collision_get_height_field_mask(hfpc->base);
			hfpc->scenario->indexers[Scenario::INDEXER_GEOMETRY].aabb_query(hfpc->transformed_aabb, cull_aabb);
			hfpc->scenario->indexers[Scenario::INDEXER_VOLUMES].aabb_query(hfpc->transformed_aabb, cull_aabb);

			for (int i = 0; i < (int)instance_cull_result.size(); i++) {
				Instance *instance = instance_cull_result[i];
				if (!instance || !((1 << instance->base_type) & (RSE::INSTANCE_GEOMETRY_MASK & (~(1 << RSE::INSTANCE_PARTICLES))))) { //all but particles to avoid self collision
					continue;
				}
				InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(instance->base_data);
				ERR_FAIL_NULL(geom->geometry_instance);
				scene_cull_result.geometry_instances.push_back(geom->geometry_instance);
			}

			scene_render->render_particle_collider_heightfield(hfpc->base, hfpc->transform, scene_cull_result.geometry_instances);
		}
		heightfield_particle_colliders_update_list.remove(heightfield_particle_colliders_update_list.begin());
	}
}

void RendererSceneCull::_update_dirty_instance(Instance *p_instance) const {
	if (p_instance->update_aabb) {
		_update_instance_aabb(p_instance);
	}

	if (p_instance->update_dependencies) {
		p_instance->dependency_tracker.update_begin();

		if (p_instance->base.is_valid()) {
			RSG::utilities->base_update_dependency(p_instance->base, &p_instance->dependency_tracker);
		}

		if (p_instance->material_override.is_valid()) {
			RSG::material_storage->material_update_dependency(p_instance->material_override, &p_instance->dependency_tracker);
		}

		if (p_instance->material_overlay.is_valid()) {
			RSG::material_storage->material_update_dependency(p_instance->material_overlay, &p_instance->dependency_tracker);
		}

		if (p_instance->base_type == RSE::INSTANCE_MESH) {
			//remove materials no longer used and un-own them

			int new_mat_count = RSG::mesh_storage->mesh_get_surface_count(p_instance->base);
			p_instance->materials.resize(new_mat_count);

			_instance_update_mesh_instance(p_instance);
		}

		if (p_instance->base_type == RSE::INSTANCE_PARTICLES) {
			// update the process material dependency

			RID particle_material = RSG::particles_storage->particles_get_process_material(p_instance->base);
			if (particle_material.is_valid()) {
				RSG::material_storage->material_update_dependency(particle_material, &p_instance->dependency_tracker);
			}
		}

		if ((1 << p_instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK) {
			InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(p_instance->base_data);

			bool can_cast_shadows = true;
			bool is_animated = false;
			// GodotNext: vsm_caching (#212). Shader usage flags driving AUTO dynamic layer classification.
			uint32_t vsm_shader_flags = 0u;

			p_instance->instance_uniforms.materials_start();

			if (p_instance->cast_shadows == RSE::SHADOW_CASTING_SETTING_OFF) {
				can_cast_shadows = false;
			}

			if (p_instance->material_override.is_valid()) {
				if (!RSG::material_storage->material_casts_shadows(p_instance->material_override)) {
					can_cast_shadows = false;
				}
				is_animated = RSG::material_storage->material_is_animated(p_instance->material_override);
				vsm_shader_flags |= RSG::material_storage->material_get_vsm_dynamic_flags(p_instance->material_override);
				p_instance->instance_uniforms.materials_append(p_instance->material_override);
			} else {
				if (p_instance->base_type == RSE::INSTANCE_MESH) {
					RID mesh = p_instance->base;

					if (mesh.is_valid()) {
						bool cast_shadows = false;

						for (int i = 0; i < p_instance->materials.size(); i++) {
							RID mat = p_instance->materials[i].is_valid() ? p_instance->materials[i] : RSG::mesh_storage->mesh_surface_get_material(mesh, i);

							if (!mat.is_valid()) {
								cast_shadows = true;
							} else {
								if (RSG::material_storage->material_casts_shadows(mat)) {
									cast_shadows = true;
								}

								if (RSG::material_storage->material_is_animated(mat)) {
									is_animated = true;
								}
								vsm_shader_flags |= RSG::material_storage->material_get_vsm_dynamic_flags(mat);

								p_instance->instance_uniforms.materials_append(mat);

								RSG::material_storage->material_update_dependency(mat, &p_instance->dependency_tracker);
							}
						}

						if (!cast_shadows) {
							can_cast_shadows = false;
						}
					}

				} else if (p_instance->base_type == RSE::INSTANCE_MULTIMESH) {
					RID mesh = RSG::mesh_storage->multimesh_get_mesh(p_instance->base);
					if (mesh.is_valid()) {
						bool cast_shadows = false;

						int sc = RSG::mesh_storage->mesh_get_surface_count(mesh);
						for (int i = 0; i < sc; i++) {
							RID mat = RSG::mesh_storage->mesh_surface_get_material(mesh, i);

							if (!mat.is_valid()) {
								cast_shadows = true;

							} else {
								if (RSG::material_storage->material_casts_shadows(mat)) {
									cast_shadows = true;
								}
								if (RSG::material_storage->material_is_animated(mat)) {
									is_animated = true;
								}
								vsm_shader_flags |= RSG::material_storage->material_get_vsm_dynamic_flags(mat);

								p_instance->instance_uniforms.materials_append(mat);

								RSG::material_storage->material_update_dependency(mat, &p_instance->dependency_tracker);
							}
						}

						if (!cast_shadows) {
							can_cast_shadows = false;
						}

						RSG::utilities->base_update_dependency(mesh, &p_instance->dependency_tracker);
					}
				} else if (p_instance->base_type == RSE::INSTANCE_PARTICLES) {
					bool cast_shadows = false;

					int dp = RSG::particles_storage->particles_get_draw_passes(p_instance->base);

					for (int i = 0; i < dp; i++) {
						RID mesh = RSG::particles_storage->particles_get_draw_pass_mesh(p_instance->base, i);
						if (!mesh.is_valid()) {
							continue;
						}

						int sc = RSG::mesh_storage->mesh_get_surface_count(mesh);
						for (int j = 0; j < sc; j++) {
							RID mat = RSG::mesh_storage->mesh_surface_get_material(mesh, j);

							if (!mat.is_valid()) {
								cast_shadows = true;
							} else {
								if (RSG::material_storage->material_casts_shadows(mat)) {
									cast_shadows = true;
								}

								if (RSG::material_storage->material_is_animated(mat)) {
									is_animated = true;
								}
								vsm_shader_flags |= RSG::material_storage->material_get_vsm_dynamic_flags(mat);

								p_instance->instance_uniforms.materials_append(mat);

								RSG::material_storage->material_update_dependency(mat, &p_instance->dependency_tracker);
							}
						}
					}

					if (!cast_shadows) {
						can_cast_shadows = false;
					}
				}
			}

			if (p_instance->material_overlay.is_valid()) {
				can_cast_shadows = can_cast_shadows && RSG::material_storage->material_casts_shadows(p_instance->material_overlay);
				is_animated = is_animated || RSG::material_storage->material_is_animated(p_instance->material_overlay);
				vsm_shader_flags |= RSG::material_storage->material_get_vsm_dynamic_flags(p_instance->material_overlay);
				p_instance->instance_uniforms.materials_append(p_instance->material_overlay);
			}

			if (can_cast_shadows != geom->can_cast_shadows) {
				//ability to cast shadows change, let lights now
				for (const Instance *E : geom->lights) {
					InstanceLightData *light = static_cast<InstanceLightData *>(E->base_data);
					light->make_shadow_dirty();
				}

				geom->can_cast_shadows = can_cast_shadows;
				// GodotNext: light_source_parity (#140).
				geom->geometry_instance->set_casts_shadows(can_cast_shadows);
			}

			geom->material_is_animated = is_animated;
			geom->vsm_shader_dynamic_flags = vsm_shader_flags;

			if (p_instance->instance_uniforms.materials_finish(p_instance->self)) {
				geom->geometry_instance->set_instance_shader_uniforms_offset(p_instance->instance_uniforms.location());
			}
		}

		if (p_instance->skeleton.is_valid()) {
			RSG::mesh_storage->skeleton_update_dependency(p_instance->skeleton, &p_instance->dependency_tracker);
		}

		p_instance->dependency_tracker.update_end();

		if ((1 << p_instance->base_type) & RSE::INSTANCE_GEOMETRY_MASK) {
			InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(p_instance->base_data);
			ERR_FAIL_NULL(geom->geometry_instance);
			geom->geometry_instance->set_surface_materials(p_instance->materials);
		}
		// GodotNext: nextgeo_foliage_instancing (#151). Re-sync virtual record, MultiMesh GPU range, and Assembly bucket slots on dependency updates.
		_instance_record_attach(p_instance);
		_instance_record_update_state(p_instance);
		// GodotNext: nextgeo_displacement (#150), nextgeo_vertex_offset (#164) & nextgeo_foliage_wind (#152). Re-inflate bounds if changed.
		const float new_disp_bound = _instance_displacement_bound(p_instance);
		const float new_wpo_bound = _instance_vertex_offset_bound(p_instance);
		const float new_wind_bound = _instance_wind_bound(p_instance);
		if (new_disp_bound != p_instance->displacement_bound || new_wpo_bound != p_instance->vertex_offset_bound || new_wind_bound != p_instance->wind_bound) {
			_update_instance_aabb(p_instance);
		}
		if (RSG::virtual_mesh_storage != nullptr && p_instance->virtual_record != UINT32_MAX) {
			RSG::virtual_mesh_storage->instance_record_set_displacement_bound(p_instance->virtual_record, p_instance->displacement_bound);
			RSG::virtual_mesh_storage->instance_record_set_vertex_offset_bound(p_instance->virtual_record, p_instance->vertex_offset_bound);
		}
	}

	_instance_update_list.remove(&p_instance->update_item);

	_update_instance(p_instance);

	p_instance->teleported = false;
	p_instance->update_aabb = false;
	p_instance->update_dependencies = false;
}

void RendererSceneCull::update_dirty_instances() const {
	while (_instance_update_list.first()) {
		_update_dirty_instance(_instance_update_list.first()->self());
	}

	// Update dirty resources after dirty instances as instance updates may affect resources.
	RSG::utilities->update_dirty_resources();
}

void RendererSceneCull::update() {
	//optimize bvhs

	const float current_wpo_default = ProjectSettings::get_singleton() != nullptr ? MAX(0.0f, float(GLOBAL_GET("rendering/nextgeo/vertex_offset_max_default"))) : 0.5f;
	const bool wpo_default_changed = last_vertex_offset_max_default >= 0.0f && current_wpo_default != last_vertex_offset_max_default;
	last_vertex_offset_max_default = current_wpo_default;

	// GodotNext: nextgeo_foliage_instancing (#151). Refresh assembly instances when experimental toggle flips.
	const bool current_assemblies_enabled = RendererVirtualMeshStorage::are_assemblies_enabled();
	const bool assemblies_changed = last_assemblies_enabled >= 0 && (current_assemblies_enabled != (last_assemblies_enabled != 0));
	last_assemblies_enabled = current_assemblies_enabled ? 1 : 0;

	// GodotNext: nextgeo_foliage_wind (#152) & nextgeo_dynamic_wind (#296). Refresh wind instances
	// (AABBs & VSM dynamic layer) when experimental wind toggles or mode flip at runtime.
	const bool current_foliage_wind_enabled = RendererVirtualMeshStorage::is_foliage_wind_enabled();
	const bool current_dynamic_wind_enabled = RendererVirtualMeshStorage::is_dynamic_wind_enabled();
	const int8_t current_dynamic_wind_mode = int8_t(RendererVirtualMeshStorage::get_dynamic_wind_mode());
	const bool foliage_wind_changed = (last_foliage_wind_enabled >= 0 && (current_foliage_wind_enabled != (last_foliage_wind_enabled != 0))) ||
			(last_dynamic_wind_enabled >= 0 && (current_dynamic_wind_enabled != (last_dynamic_wind_enabled != 0))) ||
			(last_dynamic_wind_mode >= 0 && (current_dynamic_wind_mode != last_dynamic_wind_mode));
	last_foliage_wind_enabled = current_foliage_wind_enabled ? 1 : 0;
	last_dynamic_wind_enabled = current_dynamic_wind_enabled ? 1 : 0;
	last_dynamic_wind_mode = current_dynamic_wind_mode;

	uint32_t rid_count = scenario_owner.get_rid_count();
	RID *rids = (RID *)alloca(sizeof(RID) * rid_count);
	scenario_owner.fill_owned_buffer(rids);
	for (uint32_t i = 0; i < rid_count; i++) {
		Scenario *s = scenario_owner.get_or_null(rids[i]);
		s->indexers[Scenario::INDEXER_GEOMETRY].optimize_incremental(indexer_update_iterations);
		s->indexers[Scenario::INDEXER_VOLUMES].optimize_incremental(indexer_update_iterations);
		if (wpo_default_changed || assemblies_changed || foliage_wind_changed) {
			for (SelfList<Instance> *E = s->instances.first(); E; E = E->next()) {
				Instance *inst = E->self();
				if (inst->virtual_record == UINT32_MAX) {
					continue;
				}
				if (wpo_default_changed && (inst->base_type == RSE::INSTANCE_MESH || inst->base_type == RSE::INSTANCE_MULTIMESH)) {
					_instance_queue_update(inst, true, true);
				}
				if (assemblies_changed && RSG::virtual_mesh_storage != nullptr && inst->virtual_record_mesh.is_valid() && RSG::virtual_mesh_storage->mesh_has_assembly(inst->virtual_record_mesh)) {
					_instance_record_attach(inst);
					_instance_queue_update(inst, true, true);
					if (((1 << inst->base_type) & RSE::INSTANCE_GEOMETRY_MASK) && inst->base_data != nullptr) {
						InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(inst->base_data);
						if (geom->geometry_instance != nullptr) {
							geom->geometry_instance->_mark_dirty();
						}
					}
				}
				if (foliage_wind_changed && RSG::virtual_mesh_storage != nullptr && inst->virtual_record_mesh.is_valid() && RSG::virtual_mesh_storage->mesh_has_wind(inst->virtual_record_mesh)) {
					_instance_queue_update(inst, true, true);
					if (((1 << inst->base_type) & RSE::INSTANCE_GEOMETRY_MASK) && inst->base_data != nullptr) {
						InstanceGeometryData *geom = static_cast<InstanceGeometryData *>(inst->base_data);
						if (geom->geometry_instance != nullptr) {
							geom->geometry_instance->_mark_dirty();
						}
					}
				}
			}
		}
	}
	scene_render->update();
	update_dirty_instances();
	_process_nextgeo_residency_shadow_dirty();
	// GodotNext: vsm_caching (#212). After the MultiMesh buffers' updates, before any view collects casters.
	_vsm_sync_changed_multimeshes();
	render_particle_colliders();
}

bool RendererSceneCull::free(RID p_rid) {
	if (p_rid.is_null()) {
		return true;
	}

	if (scene_render->free(p_rid)) {
		return true;
	}

	if (camera_owner.owns(p_rid)) {
		camera_owner.free(p_rid);

	} else if (scenario_owner.owns(p_rid)) {
		Scenario *scenario = scenario_owner.get_or_null(p_rid);

		while (scenario->instances.first()) {
			instance_set_scenario(scenario->instances.first()->self()->self, RID());
		}
		scenario->instance_aabbs.reset();
		scenario->instance_data.reset();
		scenario->instance_visibility.reset();
		scenario->vsm_shadow_casters.clear();

		RSG::light_storage->shadow_atlas_free(scenario->reflection_probe_shadow_atlas);
		RSG::light_storage->reflection_atlas_free(scenario->reflection_atlas);
		scenario_owner.free(p_rid);
		RendererSceneOcclusionCull::get_singleton()->remove_scenario(p_rid);

	} else if (RendererSceneOcclusionCull::get_singleton() && RendererSceneOcclusionCull::get_singleton()->is_occluder(p_rid)) {
		RendererSceneOcclusionCull::get_singleton()->free_occluder(p_rid);
	} else if (instance_owner.owns(p_rid)) {
		// delete the instance

		update_dirty_instances();

		Instance *instance = instance_owner.get_or_null(p_rid);

		instance_geometry_set_lightmap(p_rid, RID(), Rect2(), 0);
		instance_set_scenario(p_rid, RID());
		instance_set_base(p_rid, RID());
		instance_geometry_set_material_override(p_rid, RID());
		instance_geometry_set_material_overlay(p_rid, RID());
		instance_attach_skeleton(p_rid, RID());

		instance->instance_uniforms.free(instance->self);
		update_dirty_instances(); //in case something changed this

		instance_owner.free(p_rid);
	} else {
		return false;
	}

	return true;
}

TypedArray<Image> RendererSceneCull::bake_render_uv2(RID p_base, const TypedArray<RID> &p_material_overrides, const Size2i &p_image_size) {
	return scene_render->bake_render_uv2(p_base, p_material_overrides, p_image_size);
}

PackedByteArray RendererSceneCull::bake_render_area_light_atlas(const TypedArray<RID> &p_area_light_textures, const TypedArray<Rect2> &p_area_light_atlas_texture_rects, const Size2i &p_size, int p_mipmaps) {
	return scene_render->bake_render_area_light_atlas(p_area_light_textures, p_area_light_atlas_texture_rects, p_size, p_mipmaps);
}

void RendererSceneCull::update_visibility_notifiers() {
	SelfList<InstanceVisibilityNotifierData> *E = visible_notifier_list.first();
	while (E) {
		SelfList<InstanceVisibilityNotifierData> *N = E->next();

		InstanceVisibilityNotifierData *visibility_notifier = E->self();
		if (visibility_notifier->just_visible) {
			visibility_notifier->just_visible = false;

			RSG::utilities->visibility_notifier_call(visibility_notifier->base, true, RSG::threaded);
		} else {
			if (visibility_notifier->visible_in_frame != RSG::rasterizer->get_frame_number()) {
				visible_notifier_list.remove(E);

				RSG::utilities->visibility_notifier_call(visibility_notifier->base, false, RSG::threaded);
			}
		}

		E = N;
	}
}

/*******************************/
/* Passthrough to Scene Render */
/*******************************/

/* ENVIRONMENT API */

RendererSceneCull *RendererSceneCull::singleton = nullptr;

void RendererSceneCull::set_scene_render(RendererSceneRender *p_scene_render) {
	scene_render = p_scene_render;
	geometry_instance_pair_mask = scene_render->geometry_instance_get_pair_mask();
}

/* INTERPOLATION API */

void RendererSceneCull::update_interpolation_tick(bool p_process) {
	// MultiMesh: Update interpolation in storage.
	RSG::mesh_storage->update_interpolation_tick(p_process);
}

void RendererSceneCull::update_interpolation_frame(bool p_process) {
	// MultiMesh: Update interpolation in storage.
	RSG::mesh_storage->update_interpolation_frame(p_process);
}

void RendererSceneCull::set_physics_interpolation_enabled(bool p_enabled) {
	_interpolation_data.interpolation_enabled = p_enabled;
}

RendererSceneCull::RendererSceneCull() {
	render_pass = 1;
	singleton = this;

	instance_cull_result.set_page_pool(&instance_cull_page_pool);
	instance_shadow_cull_result.set_page_pool(&instance_cull_page_pool);

	for (uint32_t i = 0; i < MAX_UPDATE_SHADOWS; i++) {
		render_shadow_data[i].instances.set_page_pool(&geometry_instance_cull_page_pool);
	}
	for (uint32_t i = 0; i < SDFGI_MAX_CASCADES * SDFGI_MAX_REGIONS_PER_CASCADE; i++) {
		render_sdfgi_data[i].instances.set_page_pool(&geometry_instance_cull_page_pool);
	}

	scene_cull_result.init(&rid_cull_page_pool, &geometry_instance_cull_page_pool, &instance_cull_page_pool);
	scene_cull_result_threads.resize(WorkerThreadPool::get_singleton()->get_thread_count());
	for (InstanceCullResult &thread : scene_cull_result_threads) {
		thread.init(&rid_cull_page_pool, &geometry_instance_cull_page_pool, &instance_cull_page_pool);
	}

	indexer_update_iterations = GLOBAL_GET("rendering/limits/spatial_indexer/update_iterations_per_frame");
	thread_cull_threshold = GLOBAL_GET("rendering/limits/spatial_indexer/threaded_cull_minimum_instances");
	thread_cull_threshold = MAX(thread_cull_threshold, (uint32_t)WorkerThreadPool::get_singleton()->get_thread_count()); //make sure there is at least one thread per CPU
	RendererSceneOcclusionCull::HZBuffer::occlusion_jitter_enabled = GLOBAL_GET("rendering/occlusion_culling/jitter_projection");

	dummy_occlusion_culling = memnew(RendererSceneOcclusionCull);

	light_culler = memnew(RenderingLightCuller);

	bool tighter_caster_culling = GLOBAL_DEF("rendering/lights_and_shadows/tighter_shadow_caster_culling", true);
	light_culler->set_caster_culling_active(tighter_caster_culling);
	light_culler->set_light_culling_active(tighter_caster_culling);
}

RendererSceneCull::~RendererSceneCull() {
	instance_cull_result.reset();
	instance_shadow_cull_result.reset();

	for (uint32_t i = 0; i < MAX_UPDATE_SHADOWS; i++) {
		render_shadow_data[i].instances.reset();
	}
	for (uint32_t i = 0; i < SDFGI_MAX_CASCADES * SDFGI_MAX_REGIONS_PER_CASCADE; i++) {
		render_sdfgi_data[i].instances.reset();
	}

	scene_cull_result.reset();
	for (InstanceCullResult &thread : scene_cull_result_threads) {
		thread.reset();
	}
	scene_cull_result_threads.clear();

	memdelete(dummy_occlusion_culling);

	if (light_culler) {
		memdelete(light_culler);
		light_culler = nullptr;
	}
}

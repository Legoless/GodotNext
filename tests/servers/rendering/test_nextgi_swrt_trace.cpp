/**************************************************************************/
/*  test_nextgi_swrt_trace.cpp                                            */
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

#include "tests/test_macros.h"

TEST_FORCE_LINK(test_nextgi_swrt_trace)

#include "core/math/face3.h"
#include "core/math/mesh_sdf_builder.h"
#include "core/math/random_number_generator.h"
#include "core/templates/hash_set.h"
#include "scene/resources/3d/primitive_meshes.h"
#include "servers/rendering/renderer_rd/environment/next_gi.h"
#include "servers/rendering/renderer_rd/environment/next_gi_gather.h"
#include "servers/rendering/renderer_rd/environment/next_gi_global_sdf_clipmaps.h"
#include "servers/rendering/renderer_rd/environment/next_gi_global_sdf_gpu.h"
#include "servers/rendering/renderer_rd/environment/next_gi_relight.h"
#include "servers/rendering/renderer_rd/environment/next_gi_rt_scene.h"
#include "servers/rendering/renderer_rd/environment/next_gi_src.h"
#include "servers/rendering/renderer_rd/environment/next_gi_src_relight.h"
#include "servers/rendering/renderer_rd/environment/next_gi_swrt_trace.h"
#include "servers/rendering/renderer_rd/environment/next_gi_view.h"
#include "servers/rendering/renderer_rd/environment/next_gi_wrc.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_data_rd.h"

#include "modules/modules_enabled.gen.h"

#ifdef RD_ENABLED
#include "servers/rendering/renderer_rd/shaders/environment/nextgi_gather.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/environment/nextgi_gather_sdf.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/environment/nextgi_gather_swrt.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/environment/nextgi_src_relight.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/environment/nextgi_src_relight_sdf.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/environment/nextgi_src_relight_swrt.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/environment/nextgi_wrc_update.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/environment/nextgi_wrc_update_swrt.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/forward_clustered/scene_forward_clustered.glsl.gen.h"
#ifdef MODULE_GLSLANG_ENABLED
#include "servers/rendering/rendering_device_commons.h"

#include "modules/glslang/shader_compile.h"
#endif
#endif

namespace {

MeshSDFData _box_sdf(const Vector3 &p_size) {
	Ref<BoxMesh> box;
	box.instantiate();
	box->set_size(p_size);
	MeshSDFSettings settings;
	settings.voxels_per_meter = 8.0f;
	settings.max_voxels_per_axis = 32;
	settings.prefer_static_raycaster = false;
	MeshSDFData data;
	const Error err = MeshSDFBuilder::build(box->get_faces(), settings, data);
	CHECK(err == OK);
	CHECK(data.is_valid());
	return data;
}

// Signed distance from a world point to the image of the unit cube [-0.5, 0.5]^3
// under a transform whose basis columns are orthogonal (a rotated, scaled box).
float _oriented_box_distance(const Transform3D &p_transform, const Vector3 &p_world) {
	const Vector3 offset = p_world - p_transform.origin;
	Vector3 q;
	for (int axis = 0; axis < 3; axis++) {
		const Vector3 column = p_transform.basis.get_column(axis);
		const float length = column.length();
		q[axis] = Math::abs(offset.dot(column / length)) - 0.5f * length;
	}
	const float outside = Vector3(MAX(q.x, 0.0f), MAX(q.y, 0.0f), MAX(q.z, 0.0f)).length();
	return outside + MIN(MAX(q.x, MAX(q.y, q.z)), 0.0f);
}

// The distance from a world point to the image of the unit cube [-0.5, 0.5]^3 under any
// transform (a parallelepiped when the basis is sheared): 0 inside, else the nearest of its
// twelve triangles.
float _parallelepiped_distance(const Transform3D &p_transform, const Vector3 &p_world) {
	const Vector3 local = p_transform.affine_inverse().xform(p_world);
	if (MAX(Math::abs(local.x), MAX(Math::abs(local.y), Math::abs(local.z))) <= 0.5f) {
		return 0.0f;
	}
	Vector3 corners[8];
	for (int corner = 0; corner < 8; corner++) {
		corners[corner] = p_transform.xform(Vector3((corner & 1) ? 0.5f : -0.5f, (corner & 2) ? 0.5f : -0.5f, (corner & 4) ? 0.5f : -0.5f));
	}
	// The six faces, each a quad of the corners with one bit fixed.
	const int faces[6][4] = { { 0, 2, 6, 4 }, { 1, 3, 7, 5 }, { 0, 1, 5, 4 }, { 2, 3, 7, 6 }, { 0, 1, 3, 2 }, { 4, 5, 7, 6 } };
	float nearest = 1e30f;
	for (const auto &face : faces) {
		const Face3 first(corners[face[0]], corners[face[1]], corners[face[2]]);
		const Face3 second(corners[face[0]], corners[face[2]], corners[face[3]]);
		nearest = MIN(nearest, first.get_closest_point_to(p_world).distance_to(p_world));
		nearest = MIN(nearest, second.get_closest_point_to(p_world).distance_to(p_world));
	}
	return nearest;
}

// The world error one 8-bit step of a mesh SDF can make along a local axis.
float _quantum(const MeshSDFData &p_field, float p_axis_scale) {
	return 2.0f * p_field.mip_bands[0] / 255.0f * p_axis_scale;
}

// The renderer's prepass setup: Godot's default perspective camera.
RenderSceneDataRD *_scene_data(bool p_flip_y, const Vector2 &p_jitter) {
	RenderSceneDataRD *scene_data = memnew(RenderSceneDataRD);
	scene_data->cam_projection.set_perspective(75.0f, 16.0f / 9.0f, 0.05f, 4000.0f);
	scene_data->cam_transform = Transform3D(Basis::from_euler(Vector3(-0.3f, 0.7f, 0.0f)), Vector3(1.0f, 2.0f, 8.0f));
	scene_data->flip_y = p_flip_y;
	scene_data->taa_jitter = p_jitter;
	scene_data->prev_cam_projection = scene_data->cam_projection;
	scene_data->prev_cam_transform = Transform3D(Basis::from_euler(Vector3(-0.25f, 0.65f, 0.0f)), Vector3(1.2f, 2.0f, 7.9f));
	scene_data->prev_taa_jitter = -p_jitter;
	return scene_data;
}

} // namespace

#ifdef RD_ENABLED
TEST_CASE("[NextGI][SWRT] The coarse bound and the empty-brick climb use fresh levels only") {
	// GodotNext: global_sdf_coarse_bound (#257). Level L updates on every 2^L-th frame. A dirty
	// volume reaches every resident level at once; until a level applies it, neither its coarse
	// bound nor its empty bricks may carry a ray past the change a finer level already holds.
	NextGIGlobalSDFClipmaps clipmaps;
	CHECK_EQ(NextGISWRTTrace::coarse_level_mask(clipmaps, 3, true), uint32_t(0)); // Nothing resident.
	const Vector3 camera(0.0f, 1.0f, 0.0f);
	NextGIGlobalSDFClipmaps::Plan plan;
	for (uint32_t level = 0; level < 3; level++) {
		clipmaps.plan_level(level, camera, 0, plan);
		REQUIRE(plan.update);
		clipmaps.commit_level(level, plan, true);
	}
	CHECK_EQ(NextGISWRTTrace::coarse_level_mask(clipmaps, 3, true), uint32_t(0x0707));
	CHECK_EQ(NextGISWRTTrace::coarse_level_mask(clipmaps, 3, false), uint32_t(0x0700));
	CHECK_EQ(NextGISWRTTrace::coarse_level_mask(clipmaps, 2, true), uint32_t(0x0303));
	// An instance moves: frame 1 updates level 0 only, so levels 1 and 2 are stale.
	const AABB moved(Vector3(1.0f, 0.0f, 1.0f), Vector3(1.0f, 1.0f, 1.0f));
	clipmaps.add_dirty_volumes(&moved, 1);
	CHECK_EQ(NextGISWRTTrace::coarse_level_mask(clipmaps, 3, true), uint32_t(0));
	clipmaps.plan_level(0, camera, 1, plan);
	REQUIRE(plan.update);
	clipmaps.commit_level(0, plan, true);
	for (uint32_t level = 1; level < 3; level++) {
		clipmaps.plan_level(level, camera, 1, plan);
		CHECK_FALSE(plan.update);
	}
	CHECK_EQ(NextGISWRTTrace::coarse_level_mask(clipmaps, 3, true), uint32_t(0x0101));
	// Frame 2 updates levels 0 and 1; frame 4 all three.
	for (uint32_t level = 0; level < 2; level++) {
		clipmaps.plan_level(level, camera, 2, plan);
		REQUIRE(plan.update);
		clipmaps.commit_level(level, plan, true);
	}
	CHECK_EQ(NextGISWRTTrace::coarse_level_mask(clipmaps, 3, true), uint32_t(0x0303));
	clipmaps.plan_level(2, camera, 4, plan);
	REQUIRE(plan.update);
	clipmaps.commit_level(2, plan, true);
	CHECK_EQ(NextGISWRTTrace::coarse_level_mask(clipmaps, 3, true), uint32_t(0x0707));
}

TEST_CASE("[NextGI][SWRT] A stale level's step ends where a fresh finer level takes the ray over") {
	// GodotNext: global_sdf_stale_step (#264). Level L updates on every 2^L-th frame. While it has a
	// dirty volume pending (bit 8 + L of the fresh-level mask clear), its empty-brick skip and its
	// distance step could carry a ray past an instance a fresh finer level already moved, up to one
	// of its bricks into that level's region. Every kernel that marches the global SDF bounds all
	// three steps; a fresh level is not bounded (no cost while nothing moves).
	const String sources[3] = {
		RendererRD::NextGIGather::build_swrt_shader_source(0),
		RendererRD::NextGIWRC::build_update_swrt_shader_source(0),
		RendererRD::NextGIRelight::build_shader_source(true),
	};
	for (const String &source : sources) {
		REQUIRE_FALSE(source.is_empty());
		CHECK(source.contains("float limit = level > 0u && (uint(SWRT_P.extra.w + 0.5) & (256u << level)) == 0u ? swrt_stale_limit(level, p, direction) : SWRT_FAR;"));
		CHECK(source.contains("t += min(skip + 0.01 * voxel_size, limit);"));
		CHECK(source.contains("t += min(max(band - distance, 0.25 * voxel_size), limit);"));
		CHECK(source.contains("t += min(distance, limit);"));
		CHECK_FALSE(source.contains("\tt += distance;\n"));
		CHECK_FALSE(source.contains("\tt += skip + 0.01 * voxel_size;\n"));
		// Only fresh finer levels bound it, at the region swrt_level_at() picks them in (two voxels
		// inside the clipmap's edge), or where a partial level's trilinear corners (voxels floor(f) - 1
		// to floor(f) + 2, 1.5 voxels past a brick either way) clear its missing bricks.
		CHECK(source.contains("if ((fresh & (256u << finer)) == 0u) {"));
		CHECK(source.contains("if (all(greaterThanEqual(local, vec3(2.0))) && all(lessThan(local, vec3(126.0)))) {"));
		CHECK(source.contains("vec3 region_min = (vec3(SWRT_P.origins[finer].xyz) + vec3(2.0)) * voxel_size;"));
		CHECK(source.contains("vec3 region_max = (vec3(SWRT_P.origins[finer].xyz) + vec3(126.0)) * voxel_size;"));
		CHECK(source.contains("ivec3 lo = clamp(base - ivec3(1), ivec3(0), ivec3(127)) >> 3;\n\tivec3 hi = clamp(base + ivec3(2), ivec3(0), ivec3(127)) >> 3;"));
		CHECK(source.contains("vec3 held_min = vec3(ivec3(x, y, z) * 8) - vec3(1.5);"));
		CHECK(source.contains("vec3 exits = (mix(held_min, held_min + vec3(11.0), greaterThan(safe, vec3(0.0))) - local) / safe;"));
	}
}

TEST_CASE("[NextGI][SWRT] Software trace shaders do not require ray query") {
	CHECK_FALSE(NextgiGatherSdfShaderRD().requires_ray_query());
	CHECK_FALSE(NextgiSrcRelightSdfShaderRD().requires_ray_query());
	CHECK(NextgiGatherShaderRD().requires_ray_query());
	// GodotNext: ps_swrt_trace (#186). The production siblings carry no GL_EXT_ray_query line, so
	// the shader baker and the census treat them as plain compute shaders; their twins stay marked.
	CHECK_FALSE(NextgiGatherSwrtShaderRD().requires_ray_query());
	CHECK_FALSE(NextgiWrcUpdateSwrtShaderRD().requires_ray_query());
	CHECK(NextgiWrcUpdateShaderRD().requires_ray_query());
	CHECK(NextgiSrcRelightShaderRD().requires_ray_query());
	// GodotNext: ps_swrt_trace (#186, #188). The SRC relight's sibling marches SDF shadow rays.
	CHECK_FALSE(NextgiSrcRelightSwrtShaderRD().requires_ray_query());
}

static Vector<String> _swrt_test_gather_defines() {
	return Vector<String>({ "", "#define MODE_INTEGRATE\n", "#define MODE_SRC_FEEDBACK\n", "#define MODE_COVERAGE\n", "#define MODE_HIT_RADIANCE_REFERENCE\n", "#define MODE_REFLECT\n", "#define MODE_FAR_FIELD\n" });
}

TEST_CASE("[NextGI][SWRT] The census counts ray-query ShaderRD versions only") {
	const uint64_t before = ShaderRD::get_ray_query_versions_created();
	{
		NextgiGatherSwrtShaderRD sibling;
		sibling.initialize(_swrt_test_gather_defines());
		const RID version = sibling.version_create(false);
		CHECK(version.is_valid());
		sibling.version_free(version);
	}
	CHECK_EQ(ShaderRD::get_ray_query_versions_created(), before);
	{
		NextgiGatherShaderRD hardware;
		hardware.initialize(_swrt_test_gather_defines());
		const RID version = hardware.version_create(false);
		CHECK(version.is_valid());
		hardware.version_free(version);
	}
	CHECK_EQ(ShaderRD::get_ray_query_versions_created(), before + 1);

	// Since the tier last changed: begin_frame() takes the snapshot when it sees the change.
	RendererRD::NextGI next_gi;
	RendererRD::NextGI::TierInputs hwrt;
	hwrt.project_enabled = true;
	hwrt.ray_query = true;
	hwrt.ray_query_hw = true;
	String line;
	next_gi.update_tier(hwrt, RendererRD::NextGI::QUALITY_HIGH, line);
	REQUIRE_EQ(next_gi.get_tier_result().tier, RendererRD::NextGI::TIER_HWRT);
	next_gi.begin_frame(1);
	CHECK_EQ(next_gi.get_ray_query_versions_since_tier(), 0u);
	{
		NextgiWrcUpdateShaderRD hardware;
		hardware.initialize(Vector<String>({ "" }));
		const RID version = hardware.version_create(false);
		hardware.version_free(version);
	}
	next_gi.begin_frame(2);
	CHECK_EQ(next_gi.get_ray_query_versions_since_tier(), 1u);
	RendererRD::NextGI::TierInputs software = hwrt;
	software.hwrt_setting = RendererRD::NextGI::HARDWARE_RAY_TRACING_OFF;
	next_gi.update_tier(software, RendererRD::NextGI::QUALITY_HIGH, line);
	REQUIRE_EQ(next_gi.get_tier_result().tier, RendererRD::NextGI::TIER_SOFTWARE);
	next_gi.begin_frame(3);
	CHECK_EQ(next_gi.get_ray_query_versions_since_tier(), 0u);
}
#endif

TEST_CASE("[NextGI][View] Depth reconstruction inverts the prepass projection") {
	// What the depth prepass stores for a world point, with the projection the
	// renderer builds for the scene UBO (RenderSceneDataRD::get_cam_projection),
	// reconstructed with the matrix every NextGI pass now uploads.
	for (int flip = 0; flip < 2; flip++) {
		RenderSceneDataRD *scene_data = _scene_data(flip == 1, Vector2(0.4f / 1920.0f, -0.3f / 1080.0f));
		const Projection prepass = scene_data->get_cam_projection() * Projection(scene_data->cam_transform.affine_inverse());
		const Projection view_projection = NextGIView::view_projection(*scene_data);
		for (int column = 0; column < 4; column++) {
			for (int row = 0; row < 4; row++) {
				CHECK(Math::is_equal_approx(view_projection.columns[column][row], prepass.columns[column][row]));
			}
		}
		const Projection inv_view_projection = NextGIView::inv_view_projection(*scene_data);
		const Vector3 forward = -scene_data->cam_transform.basis.get_column(2);
		const Vector3 right = scene_data->cam_transform.basis.get_column(0);
		const Vector3 up = scene_data->cam_transform.basis.get_column(1);
		const float distances[] = { 0.2f, 0.5f, 2.0f, 8.0f, 20.0f, 100.0f, 500.0f };
		for (const float distance : distances) {
			const Vector3 world = scene_data->cam_transform.origin + forward * distance + right * (0.3f * distance) - up * (0.2f * distance);
			const Vector4 clip = prepass.xform(Vector4(world.x, world.y, world.z, 1.0f));
			const Vector2 uv(clip.x / clip.w * 0.5f + 0.5f, clip.y / clip.w * 0.5f + 0.5f);
			const float depth = clip.z / clip.w;
			// Reverse Z with a [0, 1] remap: in front of the camera, never the cleared 0.
			CHECK(depth > 0.0f);
			CHECK(depth < 1.0f);
			CHECK_FALSE(NextGIViewMath::is_background(depth));
			const Vector3 reconstructed = NextGIViewMath::reconstruct(inv_view_projection, uv, depth);
			CHECK(reconstructed.distance_to(world) <= 1.0e-3f * distance + 1.0e-4f);
			const Vector3 projected = NextGIViewMath::project(view_projection, world);
			CHECK(Math::is_equal_approx(projected.x, uv.x));
			CHECK(Math::is_equal_approx(projected.y, uv.y));
			CHECK(Math::is_equal_approx(projected.z, depth));
			if (distance == 8.0f) {
				// The convention the passes used before: the raw OpenGL-style projection
				// fed depth * 2 - 1. Every surface lands on the near plane.
				const Projection raw = (scene_data->cam_projection * Projection(scene_data->cam_transform.affine_inverse())).inverse();
				const Vector4 old_clip(uv.x * 2.0f - 1.0f, uv.y * 2.0f - 1.0f, depth * 2.0f - 1.0f, 1.0f);
				const Vector4 old_world = raw.xform(old_clip);
				const Vector3 old_position = Vector3(old_world.x, old_world.y, old_world.z) / old_world.w;
				CHECK(old_position.distance_to(scene_data->cam_transform.origin) < 0.1f);
				CHECK(old_position.distance_to(world) > 7.0f);
			}
		}
		// The previous view uses the previous camera and jitter, as the scene UBO's previous projection does.
		Projection prev_correction;
		prev_correction.set_depth_correction(scene_data->flip_y);
		prev_correction.add_jitter_offset(scene_data->prev_taa_jitter);
		const Projection prev_prepass = prev_correction * scene_data->prev_cam_projection * Projection(scene_data->prev_cam_transform.affine_inverse());
		const Projection prev_view_projection = NextGIView::prev_view_projection(*scene_data);
		for (int column = 0; column < 4; column++) {
			for (int row = 0; row < 4; row++) {
				CHECK(Math::is_equal_approx(prev_view_projection.columns[column][row], prev_prepass.columns[column][row]));
			}
		}
		// View space (the diffuse denoiser's spatial filter) uses the same depth projection.
		const Vector3 view_point(0.5f, -0.25f, -6.0f);
		const Vector4 view_clip = scene_data->get_cam_projection().xform(Vector4(view_point.x, view_point.y, view_point.z, 1.0f));
		const Vector3 view_reconstructed = NextGIViewMath::reconstruct(NextGIView::inv_projection(*scene_data), Vector2(view_clip.x / view_clip.w * 0.5f + 0.5f, view_clip.y / view_clip.w * 0.5f + 0.5f), view_clip.z / view_clip.w);
		CHECK(view_reconstructed.distance_to(view_point) < 1.0e-3f);
		memdelete(scene_data);
	}
}

TEST_CASE("[NextGI][View] The hardware tier's gather and WRC upload the prepass's matrices") {
	// The HWRT gather (its diffuse and reflect kernels) and the WRC froxels reconstruct from the
	// depth texture, so they must upload the projection the prepass drew with, not the raw
	// OpenGL-style cam_projection (which puts every surface on the near plane).
	for (int flip = 0; flip < 2; flip++) {
		RenderSceneDataRD *scene_data = _scene_data(flip == 1, Vector2(0.4f / 1920.0f, -0.3f / 1080.0f));
		const Projection prepass = scene_data->get_cam_projection() * Projection(scene_data->cam_transform.affine_inverse());
		const RendererRD::NextGIGather::ViewMatrices gather = RendererRD::NextGIGather::view_matrices(*scene_data);
		const RendererRD::NextGIWRC::ViewParams wrc = RendererRD::NextGIWRC::view_params(*scene_data);
		const Transform3D world_to_view = scene_data->cam_transform.affine_inverse();
		const Vector3 forward = -scene_data->cam_transform.basis.get_column(2);
		const Vector3 right = scene_data->cam_transform.basis.get_column(0);
		const Vector3 up = scene_data->cam_transform.basis.get_column(1);
		const float distances[] = { 0.5f, 8.0f, 120.0f };
		for (const float distance : distances) {
			const Vector3 world = scene_data->cam_transform.origin + forward * distance + right * (0.2f * distance) + up * (0.1f * distance);
			const Vector4 clip = prepass.xform(Vector4(world.x, world.y, world.z, 1.0f));
			const Vector2 uv(clip.x / clip.w * 0.5f + 0.5f, clip.y / clip.w * 0.5f + 0.5f);
			const float depth = clip.z / clip.w;
			const float tolerance = 1.0e-3f * distance + 1.0e-4f;
			CHECK(NextGIViewMath::reconstruct(gather.inv_view_proj, uv, depth).distance_to(world) <= tolerance);
			CHECK(NextGIViewMath::reconstruct(wrc.inv_view_proj, uv, depth).distance_to(world) <= tolerance);
			// The WRC history projects into the same uv and depth.
			const Vector3 projected = NextGIViewMath::project(wrc.view_proj, world);
			CHECK(Vector2(projected.x, projected.y).distance_to(uv) <= 1.0e-4f);
			CHECK(Math::is_equal_approx(projected.z, depth, 1.0e-5f));
			// The froxels step in linear depth (view-space -z) and store the depth texture's value.
			const float linear = -world_to_view.xform(world).z;
			CHECK(Math::is_equal_approx(NextGIViewMath::depth_from_linear(wrc.depth_coefficients, linear), depth, 1.0e-5f));
			// The gather's denoiser works in view space.
			const Vector3 view_point = world_to_view.xform(world);
			CHECK(NextGIViewMath::reconstruct(gather.inv_projection, uv, depth).distance_to(view_point) <= tolerance);
		}
		// The gather's history reprojects with the previous camera and jitter.
		Projection prev_correction;
		prev_correction.set_depth_correction(scene_data->flip_y);
		prev_correction.add_jitter_offset(scene_data->prev_taa_jitter);
		const Projection prev_prepass = prev_correction * scene_data->prev_cam_projection * Projection(scene_data->prev_cam_transform.affine_inverse());
		const Vector3 point = scene_data->cam_transform.origin + forward * 6.0f;
		const Vector3 previous = NextGIViewMath::project(gather.prev_view_proj, point);
		const Vector4 prev_clip = prev_prepass.xform(Vector4(point.x, point.y, point.z, 1.0f));
		CHECK(Vector2(previous.x, previous.y).distance_to(Vector2(prev_clip.x / prev_clip.w * 0.5f + 0.5f, prev_clip.y / prev_clip.w * 0.5f + 0.5f)) <= 1.0e-4f);
		CHECK(Math::is_equal_approx(previous.z, prev_clip.z / prev_clip.w, 1.0e-5f));
		// The prepass stores view-space normals; the reflect kernel turns them into world space.
		const Vector3 world_normal = Vector3(0.3f, 0.8f, -0.52f).normalized();
		const Vector3 view_normal = world_to_view.basis.xform(world_normal);
		const Vector3 encoded = view_normal * 0.5f + Vector3(0.5f, 0.5f, 0.5f);
		CHECK(NextGIViewMath::world_normal(gather.view_to_world, encoded).distance_to(world_normal) <= 1.0e-5f);
		memdelete(scene_data);
	}
}

#if defined(RD_ENABLED) && defined(MODULE_GLSLANG_ENABLED)
// The Offset decorations of the members of the struct that declares p_member, by member name.
static HashMap<String, uint32_t> _spirv_struct_offsets(const Vector<uint8_t> &p_spirv, const String &p_member) {
	const int count = p_spirv.size() / 4;
	auto word = [&](int p_index) {
		const uint8_t *bytes = p_spirv.ptr() + p_index * 4;
		return uint32_t(bytes[0]) | (uint32_t(bytes[1]) << 8) | (uint32_t(bytes[2]) << 16) | (uint32_t(bytes[3]) << 24);
	};
	HashMap<uint64_t, String> names;
	HashMap<uint64_t, uint32_t> offsets;
	uint32_t owner = UINT32_MAX;
	for (int index = 5; index < count;) {
		const uint32_t word_count = word(index) >> 16;
		const uint32_t opcode = word(index) & 0xffffu;
		if (word_count == 0 || index + int(word_count) > count) {
			break;
		}
		const uint64_t key = word_count >= 3 ? (uint64_t(word(index + 1)) << 32) | word(index + 2) : 0;
		if (opcode == 6 && word_count >= 4) { // OpMemberName: struct, member, literal string.
			const String name = String::utf8((const char *)(p_spirv.ptr() + (index + 3) * 4));
			names.insert(key, name);
			if (name == p_member) {
				owner = word(index + 1);
			}
		} else if (opcode == 72 && word_count >= 5 && word(index + 3) == 35) { // OpMemberDecorate ... Offset.
			offsets.insert(key, word(index + 4));
		}
		index += int(word_count);
	}
	HashMap<String, uint32_t> result;
	for (const KeyValue<uint64_t, String> &name : names) {
		if (uint32_t(name.key >> 32) == owner && offsets.has(name.key)) {
			result.insert(name.value, offsets[name.key]);
		}
	}
	return result;
}

TEST_CASE("[NextGI][View] The WRC update shader reads its params where the renderer writes them") {
	// NextGIWRCParamsGPU (next_gi_wrc.cpp) pins these std430 offsets with static_asserts. The
	// shader dropped depth_coefficients once, and read previous_view_proj and history 16 bytes off.
	const String source = RendererRD::NextGIWRC::build_update_shader_source();
	REQUIRE_FALSE(source.is_empty());
	String error;
	const Vector<uint8_t> spirv = compile_glslang_shader(RenderingDeviceCommons::SHADER_STAGE_COMPUTE, source, RenderingDeviceCommons::SHADER_LANGUAGE_VULKAN_VERSION_1_1, RenderingDeviceCommons::SHADER_SPIRV_VERSION_1_3, &error);
	if (spirv.is_empty()) {
		FAIL_CHECK(("glslang failed to compile the WRC update shader:\n" + error).utf8().get_data());
	}
	REQUIRE_GE(spirv.size(), 20);
	const HashMap<String, uint32_t> offsets = _spirv_struct_offsets(spirv, "previous_view_proj");
	auto offset_of = [&offsets](const String &p_name) {
		const uint32_t *offset = offsets.getptr(p_name);
		return offset != nullptr ? *offset : UINT32_MAX;
	};
	CHECK_EQ(offset_of("inv_view_proj"), 80u);
	CHECK_EQ(offset_of("volume"), 144u);
	CHECK_EQ(offset_of("depth_coefficients"), 160u);
	CHECK_EQ(offset_of("previous_view_proj"), 176u);
	CHECK_EQ(offset_of("history"), 240u);
	// The froxels turn linear depth into the depth texture's value and back with them.
	CHECK(source.contains("nextgi_view_depth_from_linear(params.depth_coefficients,"));
	CHECK(source.contains("nextgi_view_linear_depth(params.depth_coefficients,"));
}

// GodotNext: ps_swrt_trace (#186). Set and binding of every resource variable, by OpName.
struct SpirvBinding {
	uint32_t set = UINT32_MAX;
	uint32_t binding = UINT32_MAX;
};

static HashMap<String, SpirvBinding> _spirv_bindings(const Vector<uint8_t> &p_spirv) {
	const int count = p_spirv.size() / 4;
	auto word = [&](int p_index) {
		const uint8_t *bytes = p_spirv.ptr() + p_index * 4;
		return uint32_t(bytes[0]) | (uint32_t(bytes[1]) << 8) | (uint32_t(bytes[2]) << 16) | (uint32_t(bytes[3]) << 24);
	};
	HashMap<uint32_t, String> names;
	HashMap<uint32_t, SpirvBinding> decorations;
	for (int index = 5; index < count;) {
		const uint32_t word_count = word(index) >> 16;
		const uint32_t opcode = word(index) & 0xffffu;
		if (word_count == 0 || index + int(word_count) > count) {
			break;
		}
		if (opcode == 5 && word_count >= 3) { // OpName: target, literal string.
			names.insert(word(index + 1), String::utf8((const char *)(p_spirv.ptr() + (index + 2) * 4)));
		} else if (opcode == 71 && word_count >= 4) { // OpDecorate: target, decoration, literal.
			const uint32_t decoration = word(index + 2);
			if (decoration == 34) { // DescriptorSet
				decorations[word(index + 1)].set = word(index + 3);
			} else if (decoration == 33) { // Binding
				decorations[word(index + 1)].binding = word(index + 3);
			}
		}
		index += int(word_count);
	}
	HashMap<String, SpirvBinding> result;
	for (const KeyValue<uint32_t, SpirvBinding> &entry : decorations) {
		if (entry.value.set != UINT32_MAX && entry.value.binding != UINT32_MAX && names.has(entry.key)) {
			result.insert(names[entry.key], entry.value);
		}
	}
	return result;
}

// Whether a SPIR-V module declares ray query: the RayQueryKHR capability or an acceleration
// structure type.
static bool _spirv_declares_ray_query(const Vector<uint8_t> &p_spirv) {
	const int count = p_spirv.size() / 4;
	auto word = [&](int p_index) {
		const uint8_t *bytes = p_spirv.ptr() + p_index * 4;
		return uint32_t(bytes[0]) | (uint32_t(bytes[1]) << 8) | (uint32_t(bytes[2]) << 16) | (uint32_t(bytes[3]) << 24);
	};
	for (int index = 5; index < count;) {
		const uint32_t word_count = word(index) >> 16;
		const uint32_t opcode = word(index) & 0xffffu;
		if (word_count == 0 || index + int(word_count) > count) {
			break;
		}
		if (opcode == 17 && word_count >= 2 && word(index + 1) == 4472) { // OpCapability RayQueryKHR.
			return true;
		}
		if (opcode == 5341) { // OpTypeAccelerationStructureKHR.
			return true;
		}
		index += int(word_count);
	}
	return false;
}

static Vector<uint8_t> _swrt_test_compile(const String &p_source, const String &p_what) {
	String error;
	const Vector<uint8_t> spirv = compile_glslang_shader(RenderingDeviceCommons::SHADER_STAGE_COMPUTE, p_source, RenderingDeviceCommons::SHADER_LANGUAGE_VULKAN_VERSION_1_1, RenderingDeviceCommons::SHADER_SPIRV_VERSION_1_3, &error);
	if (spirv.is_empty()) {
		FAIL_CHECK(("glslang failed to compile " + p_what + ":\n" + error).utf8().get_data());
	}
	return spirv;
}

// Every set-0 resource of the software sibling sits at the hardware twin's binding (apart from
// p_sibling_only, a sibling resource in a binding the twin gives to something else), the twin's
// only extra set-0 bindings are p_hardware_only, and the sibling's set 1 is the SDF trace.
static void _check_sibling_bindings(const HashMap<String, SpirvBinding> &p_hardware, const HashMap<String, SpirvBinding> &p_sibling, const Vector<uint32_t> &p_hardware_only, const String &p_what, const HashMap<String, uint32_t> &p_sibling_only = HashMap<String, uint32_t>()) {
	HashSet<uint32_t> sibling_set0;
	Vector<uint32_t> sibling_set1;
	for (const KeyValue<String, SpirvBinding> &entry : p_sibling) {
		if (entry.value.set == 0) {
			sibling_set0.insert(entry.value.binding);
			const uint32_t *own = p_sibling_only.getptr(entry.key);
			if (own != nullptr) {
				CHECK_MESSAGE(*own == entry.value.binding, (p_what + ": " + entry.key + " moved binding").utf8().get_data());
				CHECK_MESSAGE(p_hardware.getptr(entry.key) == nullptr, (p_what + ": " + entry.key + " is in the hardware shader").utf8().get_data());
				continue;
			}
			const SpirvBinding *hardware = p_hardware.getptr(entry.key);
			CHECK_MESSAGE(hardware != nullptr, (p_what + ": " + entry.key + " is not in the hardware shader").utf8().get_data());
			if (hardware != nullptr) {
				CHECK_MESSAGE(hardware->set == 0, (p_what + ": " + entry.key + " moved set").utf8().get_data());
				CHECK_MESSAGE(hardware->binding == entry.value.binding, (p_what + ": " + entry.key + " moved binding").utf8().get_data());
			}
		} else {
			CHECK_MESSAGE(entry.value.set == 1, (p_what + ": " + entry.key + " is in set " + itos(entry.value.set)).utf8().get_data());
			sibling_set1.push_back(entry.value.binding);
		}
	}
	Vector<uint32_t> hardware_only;
	for (const KeyValue<String, SpirvBinding> &entry : p_hardware) {
		CHECK_MESSAGE(entry.value.set == 0, (p_what + ": the hardware shader uses set " + itos(entry.value.set)).utf8().get_data());
		if (!sibling_set0.has(entry.value.binding)) {
			hardware_only.push_back(entry.value.binding);
		}
	}
	hardware_only.sort();
	CHECK_MESSAGE(hardware_only == p_hardware_only, (p_what + ": hardware-only bindings differ").utf8().get_data());
	sibling_set1.sort();
	// GodotNext: global_sdf_coarse_bound (#257), #329 (binding 2 is combined static+dynamic bordered atlas; binding 3 removed).
	const Vector<uint32_t> expected_set1 = { 1, 2, 4, 5, 6, 7, 8, 9, 10, 11, 12, 21, 22, 23, 24, 25, 26, 30 };
	CHECK_MESSAGE(sibling_set1 == expected_set1, (p_what + ": set 1 is not the SDF trace's bindings").utf8().get_data());
}

TEST_CASE("[NextGI][SWRT] The software siblings keep the hardware twins' set-0 bindings") {
	const Vector<uint32_t> gather_only = { 0, 9, 10, 11, 12, 13, 23, 24, 25 };
	for (const int variant : { 0, 5 }) {
		const Vector<uint8_t> hardware = _swrt_test_compile(RendererRD::NextGIGather::build_shader_source(variant), "the hardware gather");
		const Vector<uint8_t> sibling = _swrt_test_compile(RendererRD::NextGIGather::build_swrt_shader_source(variant), "the software gather");
		REQUIRE_GE(hardware.size(), 20);
		REQUIRE_GE(sibling.size(), 20);
		_check_sibling_bindings(_spirv_bindings(hardware), _spirv_bindings(sibling), gather_only, "gather v" + itos(variant));
	}
	const Vector<uint8_t> wrc_hardware = _swrt_test_compile(RendererRD::NextGIWRC::build_update_shader_source(0), "the hardware WRC update");
	const Vector<uint8_t> wrc_sibling = _swrt_test_compile(RendererRD::NextGIWRC::build_update_swrt_shader_source(0), "the software WRC update");
	REQUIRE_GE(wrc_hardware.size(), 20);
	REQUIRE_GE(wrc_sibling.size(), 20);
	_check_sibling_bindings(_spirv_bindings(wrc_hardware), _spirv_bindings(wrc_sibling), { 0, 9, 10, 11, 12, 13, 14, 15, 16, 17 }, "WRC update v0");
	// GodotNext: ps_swrt_trace (#186, #188). The relight sibling replaces only the TLAS (0), with
	// the per-light candidate lists of its positional shadow rays (#186 step 5).
	const Vector<uint8_t> relight_hardware = _swrt_test_compile(RendererRD::NextGIRelight::build_shader_source(false), "the hardware SRC relight");
	const Vector<uint8_t> relight_sibling = _swrt_test_compile(RendererRD::NextGIRelight::build_shader_source(true), "the software SRC relight");
	REQUIRE_GE(relight_hardware.size(), 20);
	REQUIRE_GE(relight_sibling.size(), 20);
	HashMap<String, uint32_t> relight_sibling_only;
	relight_sibling_only.insert("light_candidates", 0);
	const HashMap<String, SpirvBinding> relight_sibling_bindings = _spirv_bindings(relight_sibling);
	CHECK(relight_sibling_bindings.has("light_candidates"));
	// GodotNext: nextgi_shadow_policy (#145). The hardware relight's shadow rays read the shadow instance words (20),
	// the alpha table (21) and the lights' words (22); the sibling's SDF shadow rays need none of them.
	_check_sibling_bindings(_spirv_bindings(relight_hardware), relight_sibling_bindings, { 20, 21, 22 }, "SRC relight v0", relight_sibling_only);
}

// The built source is not preprocessed, so it is the same text for every variant apart from the
// variant's define line: the token checks run once per sibling. The per-variant check is on the
// compiled SPIR-V, where each variant's own code remains; the hardware twins declare ray query
// there, so that check can fail.
TEST_CASE("[NextGI][SWRT] The software siblings trace the SDF and carry no ray query") {
	const String gather_source = RendererRD::NextGIGather::build_swrt_shader_source(0);
	REQUIRE_FALSE(gather_source.is_empty());
	CHECK_FALSE(gather_source.contains("GL_EXT_ray_query"));
	CHECK_FALSE(gather_source.contains("rayQuery"));
	CHECK_FALSE(gather_source.contains("accelerationStructureEXT"));
	CHECK(gather_source.contains("swrt_trace("));
	CHECK(gather_source.contains("nextgi_sdf_note_gather("));
	const String wrc_source = RendererRD::NextGIWRC::build_update_swrt_shader_source(0);
	REQUIRE_FALSE(wrc_source.is_empty());
	CHECK_FALSE(wrc_source.contains("GL_EXT_ray_query"));
	CHECK_FALSE(wrc_source.contains("rayQuery"));
	CHECK_FALSE(wrc_source.contains("accelerationStructureEXT"));
	CHECK(wrc_source.contains("swrt_trace("));
	CHECK(wrc_source.contains("nextgi_sdf_note_wrc("));

	CHECK(_spirv_declares_ray_query(_swrt_test_compile(RendererRD::NextGIGather::build_shader_source(0), "the hardware gather")));
	CHECK(_spirv_declares_ray_query(_swrt_test_compile(RendererRD::NextGIWRC::build_update_shader_source(0), "the hardware WRC update")));
	const int swrt_variants[] = { 0, 1, 2, 3, 5, 10, 11, 12 };
	for (int variant : swrt_variants) {
		const Vector<uint8_t> spirv = _swrt_test_compile(RendererRD::NextGIGather::build_swrt_shader_source(variant), "software gather v" + itos(variant));
		REQUIRE_GE(spirv.size(), 20);
		CHECK_FALSE_MESSAGE(_spirv_declares_ray_query(spirv), ("software gather v" + itos(variant) + " declares ray query").utf8().get_data());
	}
	for (int variant = 0; variant < 6; variant++) {
		const Vector<uint8_t> spirv = _swrt_test_compile(RendererRD::NextGIWRC::build_update_swrt_shader_source(variant), "software WRC update v" + itos(variant));
		REQUIRE_GE(spirv.size(), 20);
		CHECK_FALSE_MESSAGE(_spirv_declares_ray_query(spirv), ("software WRC update v" + itos(variant) + " declares ray query").utf8().get_data());
	}

	// GodotNext: ps_swrt_trace (#186, #188). The SRC relight's sibling: its shadow rays march the
	// global SDF, and its detail-hit twin in the gather resolves D6 from the instance's record.
	const String relight_source = RendererRD::NextGIRelight::build_shader_source(true);
	REQUIRE_FALSE(relight_source.is_empty());
	CHECK_FALSE(relight_source.contains("GL_EXT_ray_query"));
	CHECK_FALSE(relight_source.contains("rayQuery"));
	CHECK_FALSE(relight_source.contains("accelerationStructureEXT"));
	CHECK(relight_source.contains("return swrt_shadow_ray(origin, direction, tmax);"));
	// #186 step 5: positional rays march the mesh SDFs of the light's candidates (set 0, binding 0),
	// directional rays the global SDF; the hardware relight has neither.
	CHECK(relight_source.contains("lit = !nextgi_shadow_ray_to_light(origin, to_light, tmax, light_type, page_lights.data[page.light_offset + light_slot]);"));
	CHECK(relight_source.contains("int mesh = swrt_shadow_mesh_list(origin, direction, tmax, light_index, from_t);"));
	CHECK(relight_source.contains("layout(set = 0, binding = 0, std430) readonly buffer SWRTLightCandidates"));
	// The shared kernel's text holds both branches; the candidate buffer is the sibling's own.
	const String relight_hardware_source = RendererRD::NextGIRelight::build_shader_source(false);
	CHECK_FALSE(relight_hardware_source.contains("SWRTLightCandidates"));
	// GodotNext: nextgi_shadow_policy (#145). The hardware relight's shadow rays go through the shared include.
	CHECK(relight_hardware_source.contains("lit = !nextgi_shadow_ray(origin, to_light, tmax, light_index);"));
	CHECK(relight_hardware_source.contains("float trace_shadow(vec3 p_origin, vec3 p_direction, float p_tmax, uint p_light_mask_mode, uint p_layer_mask)"));
	CHECK(relight_source.contains("vec3 origin = swrt_offset_origin(world, normal);"));
	// Positional lights are aimed at from the offset origin (the ceiling-fixture GPU row checks it).
	CHECK(relight_source.contains("to_light = light.position_inv_range.xyz - origin;"));
	CHECK(gather_source.contains("resample_src(local, normalize(local_normal), rec.page_table, rec.card_set, resolved, projection)"));
	CHECK(_spirv_declares_ray_query(_swrt_test_compile(RendererRD::NextGIRelight::build_shader_source(false), "the hardware SRC relight")));
	// GodotNext: nextgi_shadow_policy (#145). The alpha variant: the shadow rays' bindless alpha and material retrace.
	CHECK(_spirv_declares_ray_query(_swrt_test_compile(RendererRD::NextGIRelight::build_hardware_shader_source(true), "the hardware SRC relight's alpha variant")));
	const Vector<uint8_t> relight_spirv = _swrt_test_compile(relight_source, "the software SRC relight");
	REQUIRE_GE(relight_spirv.size(), 20);
	CHECK_FALSE_MESSAGE(_spirv_declares_ray_query(relight_spirv), "the software SRC relight declares ray query");
}

TEST_CASE("[NextGI][View] The forward pass's copy of the WRC params matches the update shader") {
	// The forward pass binds the WRC params buffer as NextGIWRCForward (binding 42). Its copy
	// once lacked depth_coefficients, so previous_view_proj and history sat 16 bytes early.
	String error;
	const String update_source = RendererRD::NextGIWRC::build_update_shader_source();
	REQUIRE_FALSE(update_source.is_empty());
	const Vector<uint8_t> update_spirv = compile_glslang_shader(RenderingDeviceCommons::SHADER_STAGE_COMPUTE, update_source, RenderingDeviceCommons::SHADER_LANGUAGE_VULKAN_VERSION_1_1, RenderingDeviceCommons::SHADER_SPIRV_VERSION_1_3, &error);
	REQUIRE_MESSAGE(!update_spirv.is_empty(), ("glslang failed to compile the WRC update shader:\n" + error));
	const HashMap<String, uint32_t> update_offsets = _spirv_struct_offsets(update_spirv, "previous_view_proj");
	REQUIRE_EQ(update_offsets.size(), 13u);

	// The block as the forward shader declares it, cut out of its expanded source and compiled
	// on its own: the forward shader needs a material to compile.
	SceneForwardClusteredShaderRD forward_shader;
	Vector<String> defines;
	defines.push_back("");
	forward_shader.initialize(defines);
	const RID version = forward_shader.version_create(false);
	REQUIRE(version.is_valid());
	const Vector<String> stages = forward_shader.version_build_variant_stage_sources(version, 0);
	forward_shader.version_free(version);
	String block;
	for (const String &stage : stages) {
		const int name = stage.find("buffer NextGIWRCForward {");
		if (name < 0) {
			continue;
		}
		const int begin = stage.rfind("layout(", name);
		const int end = stage.find("nextgi_wrc_fwd;", name);
		REQUIRE(begin >= 0);
		REQUIRE(end > name);
		block = stage.substr(begin, end + int(strlen("nextgi_wrc_fwd;")) - begin);
		break;
	}
	REQUIRE_FALSE(block.is_empty());
	const String stub = "#version 450\nlayout(local_size_x = 1) in;\n" + block.replace_first("set = 1,", "set = 0,") + "\nvoid main() {\n\tif (nextgi_wrc_fwd.history.x < 0.0) {\n\t\treturn;\n\t}\n}\n";
	const Vector<uint8_t> forward_spirv = compile_glslang_shader(RenderingDeviceCommons::SHADER_STAGE_COMPUTE, stub, RenderingDeviceCommons::SHADER_LANGUAGE_VULKAN_VERSION_1_1, RenderingDeviceCommons::SHADER_SPIRV_VERSION_1_3, &error);
	REQUIRE_MESSAGE(!forward_spirv.is_empty(), ("glslang failed to compile the forward WRC params block:\n" + error));
	const HashMap<String, uint32_t> forward_offsets = _spirv_struct_offsets(forward_spirv, "volume");

	// Every member the forward copy declares sits where the update shader has it, and the copy
	// runs through history, the last member.
	REQUIRE_FALSE(forward_offsets.is_empty());
	for (const KeyValue<String, uint32_t> &member : forward_offsets) {
		const uint32_t *update_offset = update_offsets.getptr(member.key);
		CHECK_MESSAGE(update_offset != nullptr, ("NextGIWRCForward declares " + member.key + ", which NextGIWRCParams does not have."));
		if (update_offset != nullptr) {
			CHECK_MESSAGE(member.value == *update_offset, vformat("NextGIWRCForward.%s is at offset %d, NextGIWRCParams has it at %d.", member.key, member.value, *update_offset));
		}
	}
	CHECK_EQ(forward_offsets.size(), update_offsets.size());
	const uint32_t *history = forward_offsets.getptr("history");
	CHECK_EQ(history != nullptr ? *history : UINT32_MAX, 240u);
}
#endif

TEST_CASE("[NextGI][View] Linear depth slices round-trip through the stored depth") {
	RenderSceneDataRD *scene_data = _scene_data(true, Vector2());
	const Projection depth_projection = NextGIView::depth_projection(*scene_data);
	const Vector4 coefficients = NextGIViewMath::depth_coefficients(depth_projection);
	const float distances[] = { 0.05f, 0.5f, 3.0f, 64.0f, 1000.0f };
	for (const float distance : distances) {
		const Vector4 clip = depth_projection.xform(Vector4(0.1f, 0.2f, -distance, 1.0f));
		const float depth = clip.z / clip.w;
		CHECK(Math::is_equal_approx(NextGIViewMath::depth_from_linear(coefficients, distance), depth, 1.0e-6f));
		CHECK(Math::is_equal_approx(NextGIViewMath::linear_depth(coefficients, depth), distance, 1.0e-3f * distance));
	}
	// Reverse Z: nearer is larger.
	CHECK(NextGIViewMath::depth_from_linear(coefficients, 1.0f) > NextGIViewMath::depth_from_linear(coefficients, 2.0f));
	memdelete(scene_data);
}

TEST_CASE("[NextGI][GlobalSDF] Coverage words read the CPU coverage layout") {
	// One bit per voxel, 16 words per slot: a bit set through the CPU BrickSplit
	// layout is the word and bit the trace and the compositing shader use, and
	// no other voxel's bit, also in the next slot.
	for (uint32_t voxel = 0; voxel < NextGIGlobalSDF::BRICK_VOXELS; voxel++) {
		NextGIGlobalSDF::BrickSplit split;
		NextGIGlobalSDF::set_coverage_bit(split, Vector3i(int(voxel % 8), int((voxel / 8) % 8), int(voxel / 64)), true);
		uint32_t words[2 * NextGIGlobalSDFGPU::COVERAGE_BYTES / 4] = {};
		memcpy(words + NextGIGlobalSDFGPU::COVERAGE_BYTES / 4, split.coverage, NextGIGlobalSDFGPU::COVERAGE_BYTES);
		const uint32_t word = NextGIGlobalSDFGPU::coverage_word(1, voxel);
		CHECK(word < 2 * NextGIGlobalSDFGPU::COVERAGE_BYTES / 4);
		CHECK(word >= NextGIGlobalSDFGPU::COVERAGE_BYTES / 4);
		CHECK_EQ(words[word], NextGIGlobalSDFGPU::coverage_bit(voxel));
		uint32_t set_bits = 0;
		for (const uint32_t value : words) {
			for (uint32_t bit = 0; bit < 32; bit++) {
				set_bits += (value >> bit) & 1u;
			}
		}
		CHECK_EQ(set_bits, 1u);
	}
}

TEST_CASE("[NextGI][GlobalSDF] Distances past a mesh SDF's bounds keep growing") {
	// The mesh SDF stores a narrow band and clamps outside its bounds. The global
	// field extends it with a continuous lower bound, so coarse levels do not read
	// "near a surface" a voxel or more away from every mesh.
	const MeshSDFData box = _box_sdf(Vector3(1.0f, 1.0f, 1.0f));
	NextGIGlobalSDF::Instance instance;
	instance.field = &box;
	instance.transform = Transform3D(Basis(), Vector3(2.0f, 0.0f, -1.0f));
	const float band = box.mip_bands[0];
	const float distances[] = { 0.8f, 1.5f, 3.0f, 6.0f };
	float previous = 0.0f;
	for (const float distance : distances) {
		// Straight out of the +x face: the true distance is `distance`.
		const float sampled = NextGIGlobalSDF::sample_instance(instance, instance.transform.origin + Vector3(0.5f + distance, 0.0f, 0.0f));
		CHECK(sampled <= distance + 0.02f);
		CHECK(sampled >= distance - band - 0.02f);
		CHECK(sampled > previous);
		previous = sampled;
	}
	CHECK(previous > 4.0f * band);
	// Continuous across the bounds: just inside and just outside agree.
	const Vector3 local_edge = box.bounds.position + box.bounds.size * Vector3(1.0f, 0.5f, 0.5f);
	const float inner = NextGIGlobalSDF::sample_instance(instance, instance.transform.xform(local_edge - Vector3(1.0e-3f, 0.0f, 0.0f)));
	const float outer = NextGIGlobalSDF::sample_instance(instance, instance.transform.xform(local_edge + Vector3(1.0e-3f, 0.0f, 0.0f)));
	CHECK(Math::abs(outer - inner) < 0.01f);
}

TEST_CASE("[NextGI][GlobalSDF] A brick never reads past an instance it does not list") {
	// A brick composites only the instances whose bounds overlap its cull box. Past their
	// bounds their distances keep growing, so a voxel far from them read their distance even
	// where an unlisted instance just outside the cull box was nearer (the composite check
	// found 0.90 m stored beside a pillar 0.64 m away), and rays stepped into it.
	const MeshSDFData box = _box_sdf(Vector3(1.0f, 1.0f, 1.0f));
	Vector<NextGIGlobalSDF::Instance> instances;
	NextGIGlobalSDF::Instance below; // Its bounds reach into the cull box from below.
	below.field = &box;
	below.transform.origin = Vector3(0.4f, -0.9f, 0.4f);
	instances.push_back(below);
	NextGIGlobalSDF::Instance beside; // Its bounds stop just past the cull box on +x.
	beside.field = &box;
	beside.transform.origin = Vector3(2.0f, 0.4f, 0.4f);
	instances.push_back(beside);

	const Vector3i origin = NextGIGlobalSDF::scrolled_origin(Vector3(), 0);
	const Vector3i brick(8, 8, 8);
	const AABB cull_box = NextGIGlobalSDF::brick_cull_box(0, origin, brick);
	CHECK(cull_box.is_equal_approx(AABB(Vector3(-0.1f, -0.1f, -0.1f), Vector3(1.0f, 1.0f, 1.0f))));
	uint32_t culled[2] = {};
	const uint32_t culled_count = NextGIGlobalSDF::cull_instances_for_brick(instances, 0, origin, brick, culled, 2);
	REQUIRE_EQ(culled_count, 1u);
	REQUIRE_EQ(culled[0], 0u);
	// The cap's clearance is the gap to the unlisted instance's bounds, here on +x only.
	const AABB beside_bounds = beside.transform.xform(box.bounds);
	const float clearance = NextGIGlobalSDF::brick_clearance(instances, 0, origin, brick);
	CHECK(clearance > 0.0f);
	CHECK(clearance < NextGIGlobalSDF::clearance_radius(0));
	CHECK(Math::is_equal_approx(clearance, beside_bounds.position.x - cull_box.get_end().x));
	NextGIGlobalSDF::BrickSplit split;
	NextGIGlobalSDF::compose_brick_split(instances, culled, culled_count, 0, origin, brick, split);

	const float voxel = NextGIGlobalSDF::level_voxel_size(0);
	float worst_listed_excess = 0.0f;
	for (uint32_t index = 0; index < NextGIGlobalSDF::BRICK_VOXELS; index++) {
		const Vector3i local(int(index % 8), int((index / 8) % 8), int(index / 64));
		const Vector3 world = NextGIGlobalSDF::voxel_center(0, origin, brick * 8 + local);
		const float stored = MIN(split.static_distance[index], split.dynamic_distance[index]);
		const float nearest = NextGIGlobalSDF::reference_distance(instances, world);
		const float listed = NextGIGlobalSDF::sample_instance(instances[0], world);
		worst_listed_excess = MAX(worst_listed_excess, listed - nearest);
		// Never past the nearest instance, listed or not.
		CHECK(stored <= nearest + 0.25f * voxel);
		// The CPU twin the GPU composite is validated against.
		CHECK(Math::is_equal_approx(stored, NextGIGlobalSDF::composite_distance(instances, culled, culled_count, cull_box, clearance, world)));
		// The cap is at least 1.5 voxels at a voxel center, so it never makes a surface (the hit
		// band is half a voxel, a voxel for two-sided coverage).
		if (nearest >= 1.5f * voxel) {
			CHECK(stored >= 1.5f * voxel - 1.0e-4f);
		}
	}
	// The listed instance alone reads well past the unlisted one somewhere in the brick.
	CHECK(worst_listed_excess > 0.3f);
}

TEST_CASE("[NextGI][GlobalSDF] A brick beside open space keeps its listed distances") {
	// The cap once held every voxel to 1.5-4.5 voxels of its level, wherever the nearest
	// unlisted instance was. Rays near a large surface then crept through its resident bricks
	// about 3 voxels a step and ran out of the 64-step budget after 25-50 m; a ray out of
	// steps reports a hit, so the low sun cast false shadows on the open floor. With nothing
	// else within the clearance radius, the cap stays above the floor's own distance.
	const MeshSDFData slab = _box_sdf(Vector3(6.0f, 0.2f, 6.0f));
	Vector<NextGIGlobalSDF::Instance> instances;
	NextGIGlobalSDF::Instance ground;
	ground.field = &slab;
	ground.transform.origin = Vector3(0.4f, -0.1f, 0.4f); // Its top is the brick's bottom face.
	instances.push_back(ground);

	const Vector3i origin = NextGIGlobalSDF::scrolled_origin(Vector3(), 0);
	const Vector3i brick(8, 8, 8);
	const float voxel = NextGIGlobalSDF::level_voxel_size(0);
	uint32_t culled[1] = {};
	const uint32_t culled_count = NextGIGlobalSDF::cull_instances_for_brick(instances, 0, origin, brick, culled, 1);
	REQUIRE_EQ(culled_count, 1u);
	const float clearance = NextGIGlobalSDF::brick_clearance(instances, 0, origin, brick);
	CHECK(Math::is_equal_approx(clearance, NextGIGlobalSDF::clearance_radius(0)));
	CHECK(clearance >= 7.0f * voxel - 1.0e-4f);
	NextGIGlobalSDF::BrickSplit split;
	NextGIGlobalSDF::compose_brick_split(instances, culled, culled_count, 0, origin, brick, split);
	uint32_t past_old_cap = 0;
	for (uint32_t index = 0; index < NextGIGlobalSDF::BRICK_VOXELS; index++) {
		const Vector3i local(int(index % 8), int((index / 8) % 8), int(index / 64));
		const Vector3 world = NextGIGlobalSDF::voxel_center(0, origin, brick * 8 + local);
		const float listed = NextGIGlobalSDF::sample_instance(instances[0], world);
		const float stored = MIN(split.static_distance[index], split.dynamic_distance[index]);
		// Every voxel steps the floor's full distance.
		CHECK(Math::is_equal_approx(stored, listed));
		// Where the cull box alone capped it (1.5 voxels at its faces, 4.5 at its center).
		past_old_cap += listed > NextGIGlobalSDF::brick_cap(NextGIGlobalSDF::brick_cull_box(0, origin, brick), 0.0f, world) + 1.0e-4f ? 1 : 0;
	}
	CHECK(past_old_cap > 100u);
}

TEST_CASE("[NextGI][GlobalSDF] Non-uniformly scaled instances read world distances") {
	// A scaled unit box is the common way to build floors and walls. The largest axis
	// scale overestimated distances (0.3 m above a 40 x 0.2 x 40 floor read about 28 m,
	// so rays tunneled), and the smallest one alone reads a stretched box's ends meters
	// too close. With the oriented-bounds bound (plan L4) a box reads its true distance.
	const MeshSDFData box = _box_sdf(Vector3(1.0f, 1.0f, 1.0f));
	const Basis bases[] = {
		Basis().scaled(Vector3(40.0f, 0.2f, 40.0f)),
		Basis().scaled(Vector3(0.3f, 2.0f, 4.0f)),
		Basis::from_euler(Vector3(0.3f, 0.8f, -0.2f)) * Basis().scaled(Vector3(6.0f, 0.25f, 1.5f)),
	};
	for (const Basis &basis : bases) {
		NextGIGlobalSDF::Instance instance;
		instance.field = &box;
		instance.transform = Transform3D(basis, Vector3(1.0f, 2.0f, -3.0f));
		const Vector4 axis_scale = NextGIGlobalSDF::instance_axis_scale(basis);
		const float smallest = axis_scale.w;
		CHECK(Math::is_equal_approx(smallest, MIN(axis_scale.x, MIN(axis_scale.y, axis_scale.z))));
		const float tolerance = 0.01f + 2.0f * _quantum(box, smallest);
		// Straight out of every face, inside and past the mesh SDF's bounds: the true distance.
		const float heights[] = { 0.05f, 0.3f, 1.0f, 2.5f };
		for (int axis = 0; axis < 3; axis++) {
			const Vector3 normal = basis.get_column(axis).normalized();
			const Vector3 face = instance.transform.origin + basis.get_column(axis) * 0.5f;
			for (const float height : heights) {
				const float sampled = NextGIGlobalSDF::sample_instance(instance, face + normal * height);
				CHECK(Math::abs(sampled - height) <= tolerance);
			}
			// Inside, half way to the center: negative.
			CHECK(NextGIGlobalSDF::sample_instance(instance, instance.transform.origin + basis.get_column(axis) * 0.25f) < 0.0f);
		}
		// Around the box, near and far: never farther than the true distance, and outside the
		// box (its oriented bounds) the true distance.
		RandomNumberGenerator rng;
		rng.set_seed(186);
		uint32_t outside = 0;
		for (int sample = 0; sample < 400; sample++) {
			const Vector3 local(rng.randf_range(-1.5f, 1.5f), rng.randf_range(-1.5f, 1.5f), rng.randf_range(-1.5f, 1.5f));
			const Vector3 world = instance.transform.xform(local);
			const float truth = _oriented_box_distance(instance.transform, world);
			const float sampled = NextGIGlobalSDF::sample_instance(instance, world);
			if (truth <= 0.0f) {
				CHECK(sampled <= tolerance);
				continue;
			}
			outside++;
			CHECK(Math::abs(sampled - truth) <= tolerance);
		}
		CHECK(outside > 200);
	}
}

TEST_CASE("[NextGI][GlobalSDF] Non-uniformly scaled curved meshes keep a lower bound") {
	// An ellipsoid from a scaled sphere: inside its bounds the distance may read closer
	// than it is, never farther (brute force over points on the ellipsoid).
	Ref<SphereMesh> sphere;
	sphere.instantiate();
	sphere->set_radius(0.5f);
	sphere->set_height(1.0f);
	MeshSDFSettings settings;
	settings.voxels_per_meter = 16.0f;
	settings.max_voxels_per_axis = 32;
	settings.prefer_static_raycaster = false;
	MeshSDFData field;
	REQUIRE(MeshSDFBuilder::build(sphere->get_faces(), settings, field) == OK);
	NextGIGlobalSDF::Instance instance;
	instance.field = &field;
	instance.transform = Transform3D(Basis::from_euler(Vector3(0.0f, 0.5f, 0.0f)) * Basis().scaled(Vector3(3.0f, 1.0f, 0.5f)), Vector3(0.0f, 1.0f, 0.0f));
	LocalVector<Vector3> surface;
	for (int u = 0; u <= 120; u++) {
		for (int v = 0; v <= 60; v++) {
			const float azimuth = float(u) / 120.0f * Math::TAU;
			const float polar = float(v) / 60.0f * Math::PI;
			surface.push_back(instance.transform.xform(0.5f * Vector3(Math::sin(polar) * Math::cos(azimuth), Math::cos(polar), Math::sin(polar) * Math::sin(azimuth))));
		}
	}
	RandomNumberGenerator rng;
	rng.set_seed(188);
	uint32_t checked = 0;
	for (int sample = 0; sample < 150; sample++) {
		const Vector3 local(rng.randf_range(-1.2f, 1.2f), rng.randf_range(-1.2f, 1.2f), rng.randf_range(-1.2f, 1.2f));
		if (local.length() <= 0.55f) {
			continue;
		}
		const Vector3 world = instance.transform.xform(local);
		float truth = 1e30f;
		for (const Vector3 &point : surface) {
			truth = MIN(truth, world.distance_to(point));
		}
		checked++;
		// The sphere's faceting and the field's voxels: a few centimeters.
		CHECK(NextGIGlobalSDF::sample_instance(instance, world) <= truth + 0.04f);
	}
	CHECK(checked > 100);
}

TEST_CASE("[NextGI][GlobalSDF] Instance axis scales, sheared bases included") {
	const Basis rotated_scaled = Basis::from_euler(Vector3(0.4f, -1.1f, 0.25f)) * Basis().scaled(Vector3(2.0f, 0.5f, 3.0f));
	const Vector4 axis_scale = NextGIGlobalSDF::instance_axis_scale(rotated_scaled);
	CHECK(axis_scale.is_equal_approx(Vector4(2.0f, 0.5f, 3.0f, 0.5f)));
	// A sheared basis: w is its smallest singular value, negative to mark it sheared. The
	// brute-force minimum of |B v| over unit vectors finds the same value.
	Basis sheared;
	sheared.set_column(0, Vector3(1.0f, 0.0f, 0.0f));
	sheared.set_column(1, Vector3(0.8f, 1.0f, 0.0f));
	sheared.set_column(2, Vector3(0.0f, 0.3f, 2.0f));
	const Vector4 sheared_scale = NextGIGlobalSDF::instance_axis_scale(sheared);
	REQUIRE(sheared_scale.w < 0.0f);
	// xyz: the distance between each local axis's face planes per local unit, one over the
	// length of that axis's row of the inverse basis (the row is the face normal over it).
	const Basis inverse = sheared.inverse();
	for (int axis = 0; axis < 3; axis++) {
		CHECK(Math::is_equal_approx(sheared_scale[axis], 1.0f / inverse.rows[axis].length()));
		CHECK(sheared_scale[axis] >= -sheared_scale.w);
	}
	float smallest = 1e30f;
	const int count = 20000;
	for (int index = 0; index < count; index++) {
		// Fibonacci sphere.
		const float y = 1.0f - 2.0f * (float(index) + 0.5f) / float(count);
		const float radius = Math::sqrt(MAX(1.0f - y * y, 0.0f));
		const float angle = float(index) * 2.39996323f;
		smallest = MIN(smallest, sheared.xform(Vector3(Math::cos(angle) * radius, y, Math::sin(angle) * radius)).length());
	}
	CHECK(-sheared_scale.w <= smallest + 1.0e-4f);
	CHECK(-sheared_scale.w >= smallest - 0.02f);

	// A sheared instance's distance stays a lower bound of the distance to its
	// parallelepiped (brute force over points on its six faces).
	const MeshSDFData box = _box_sdf(Vector3(1.0f, 1.0f, 1.0f));
	NextGIGlobalSDF::Instance instance;
	instance.field = &box;
	instance.transform = Transform3D(sheared, Vector3(0.0f, 1.0f, 0.0f));
	LocalVector<Vector3> surface;
	for (int axis = 0; axis < 3; axis++) {
		for (int side = 0; side < 2; side++) {
			for (int u = 0; u <= 40; u++) {
				for (int v = 0; v <= 40; v++) {
					Vector3 local;
					local[axis] = side == 0 ? -0.5f : 0.5f;
					local[(axis + 1) % 3] = float(u) / 40.0f - 0.5f;
					local[(axis + 2) % 3] = float(v) / 40.0f - 0.5f;
					surface.push_back(instance.transform.xform(local));
				}
			}
		}
	}
	RandomNumberGenerator rng;
	rng.set_seed(187);
	for (int sample = 0; sample < 60; sample++) {
		const Vector3 local(rng.randf_range(-1.6f, 1.6f), rng.randf_range(-1.6f, 1.6f), rng.randf_range(-1.6f, 1.6f));
		if (MAX(Math::abs(local.x), MAX(Math::abs(local.y), Math::abs(local.z))) <= 0.5f) {
			continue;
		}
		const Vector3 world = instance.transform.xform(local);
		float truth = 1e30f;
		for (const Vector3 &point : surface) {
			truth = MIN(truth, world.distance_to(point));
		}
		CHECK(NextGIGlobalSDF::sample_instance(instance, world) <= truth + 0.05f);
	}
}

TEST_CASE("[NextGI][GlobalSDF] A sheared instance reads close to its true distance") {
	// A rotated node under a non-uniformly scaled parent has a sheared basis: here a unit box
	// scaled (7, 1.5, 0.3), turned 30 degrees about Y, under a parent scaled (1.5, 1, 1). Its
	// column lengths are 9.74, 1.5 and 0.34 and its smallest singular value 0.32. That value on
	// every axis read a median of 7% of the true distance outside the box, so the trace stopped
	// in the air around it. Each axis's face planes bound the distance to the box (plan L4's
	// oriented bounds) without that collapse.
	const MeshSDFData box = _box_sdf(Vector3(1.0f, 1.0f, 1.0f));
	const Basis basis = Basis().scaled(Vector3(1.5f, 1.0f, 1.0f)) * Basis::from_euler(Vector3(0.0f, Math::PI / 6.0f, 0.0f)) * Basis().scaled(Vector3(7.0f, 1.5f, 0.3f));
	NextGIGlobalSDF::Instance instance;
	instance.field = &box;
	instance.transform = Transform3D(basis, Vector3(0.0f, 0.75f, -4.2f));
	const Vector4 axis_scale = NextGIGlobalSDF::instance_axis_scale(basis);
	REQUIRE(axis_scale.w < 0.0f);
	const float tolerance = 0.01f + 2.0f * _quantum(box, -axis_scale.w);
	// Straight out of the middle of each face, inside and past the mesh SDF's bounds: the
	// nearest point is the face's center, so the face plane's distance is the true distance.
	const Basis inverse = basis.inverse();
	const float heights[] = { 0.05f, 0.3f, 1.0f, 2.5f };
	for (int axis = 0; axis < 3; axis++) {
		for (int side = -1; side <= 1; side += 2) {
			Vector3 center_local;
			center_local[axis] = 0.5f * float(side);
			const Vector3 normal = inverse.rows[axis].normalized() * float(side);
			for (const float height : heights) {
				const Vector3 world = instance.transform.xform(center_local) + normal * height;
				CHECK(_parallelepiped_distance(instance.transform, world) == doctest::Approx(height).epsilon(0.001));
				CHECK(Math::abs(NextGIGlobalSDF::sample_instance(instance, world) - height) <= tolerance);
			}
		}
	}
	// Around the box, near and far: never farther than the true distance, and most of it.
	RandomNumberGenerator rng;
	rng.set_seed(186);
	LocalVector<float> ratios;
	for (int sample = 0; sample < 600; sample++) {
		const Vector3 local(rng.randf_range(-1.5f, 1.5f), rng.randf_range(-1.5f, 1.5f), rng.randf_range(-1.5f, 1.5f));
		const Vector3 world = instance.transform.xform(local);
		const float truth = _parallelepiped_distance(instance.transform, world);
		const float sampled = NextGIGlobalSDF::sample_instance(instance, world);
		CHECK(sampled <= truth + tolerance);
		if (truth > 0.05f) {
			ratios.push_back(sampled / truth);
		}
	}
	REQUIRE(ratios.size() > 300u);
	ratios.sort();
	CHECK(ratios[ratios.size() / 2] >= 0.85f);
}

TEST_CASE("[NextGI][SWRT] Microbenchmark fixture segments are lit or cross a box core") {
	// The microbenchmark checks its trace against these. Checked here by sampling along each
	// segment against the boxes' analytic distance, not by the generator's own box tests.
	LocalVector<AABB> boxes;
	boxes.push_back(AABB(Vector3(-12.0f, -0.2f, -12.0f), Vector3(24.0f, 0.2f, 24.0f)));
	boxes.push_back(AABB(Vector3(11.9f, 0.0f, -12.0f), Vector3(0.2f, 6.0f, 24.0f)));
	boxes.push_back(AABB(Vector3(-0.5f, 0.0f, -0.5f), Vector3(1.0f, 1.0f, 1.0f)));
	LocalVector<NextGISWRTTrace::ShadowRequest> requests;
	LocalVector<RendererRD::NextGILight> lights;
	LocalVector<uint8_t> occluded;
	NextGISWRTTrace::fixture_segments(boxes, 32, requests, lights, occluded);
	REQUIRE_EQ(requests.size(), 64u);
	REQUIRE_EQ(lights.size(), 64u);
	REQUIRE_EQ(occluded.size(), 64u);
	auto distance_to_boxes = [&](const Vector3 &p_point) {
		float nearest = 1e30f;
		for (const AABB &box : boxes) {
			const Vector3 center = box.get_center();
			nearest = MIN(nearest, _oriented_box_distance(Transform3D(Basis().scaled(box.size), center), p_point));
		}
		return nearest;
	};
	uint32_t occluded_count = 0;
	for (uint32_t index = 0; index < requests.size(); index++) {
		const Vector3 from(requests[index].position_offset[0], requests[index].position_offset[1], requests[index].position_offset[2]);
		CHECK_EQ(int(requests[index].normal_light[3]), int(index));
		CHECK(Math::is_equal_approx(lights[index].direction_type[3], 1.0f));
		const Vector3 to(lights[index].position_inv_range[0], lights[index].position_inv_range[1], lights[index].position_inv_range[2]);
		CHECK(distance_to_boxes(from) >= NextGISWRTTrace::FIXTURE_CLEARANCE);
		CHECK(distance_to_boxes(to) >= NextGISWRTTrace::FIXTURE_CLEARANCE);
		float nearest = 1e30f;
		for (int step = 0; step <= 400; step++) {
			nearest = MIN(nearest, distance_to_boxes(from.lerp(to, float(step) / 400.0f)));
		}
		if (occluded[index]) {
			occluded_count++;
			CHECK(nearest <= -NextGISWRTTrace::FIXTURE_CORE_INSET + 0.05f);
		} else {
			CHECK(nearest >= NextGISWRTTrace::FIXTURE_CLEARANCE - 0.05f);
		}
	}
	CHECK_EQ(occluded_count, 32u);
}

TEST_CASE("[NextGI][SWRT] SWRT_REDUCED ends when the tier leaves SOFTWARE") {
	RendererRD::NextGI next_gi;
	RendererRD::NextGI::TierInputs software;
	software.project_enabled = true;
	software.ray_query = false;
	software.driver_reason = RendererRD::NextGI::NO_RAY_QUERY;
	RendererRD::NextGI::TierInputs hardware = software;
	hardware.ray_query = true;
	hardware.ray_query_hw = true;
	hardware.driver_reason = RendererRD::NextGI::TIER_REASON_NONE;
	String line;
	REQUIRE(next_gi.update_tier(software, RendererRD::NextGI::QUALITY_HIGH, line));
	next_gi.note_swrt_reduced(4);
	CHECK(next_gi.get_tier_result().swrt_reduced);
	REQUIRE(next_gi.update_tier(software, RendererRD::NextGI::QUALITY_HIGH, line));
	CHECK(line.contains("SWRT_REDUCED"));
	// The software tracer goes with the tier; the hardware line does not carry its flag.
	REQUIRE(next_gi.update_tier(hardware, RendererRD::NextGI::QUALITY_HIGH, line));
	CHECK(line.begins_with("NextGI: tier=HWRT"));
	CHECK_FALSE(line.contains("SWRT_REDUCED"));
	CHECK_FALSE(next_gi.get_tier_result().swrt_reduced);
	// Back on SWRT the new tracer starts with every level.
	REQUIRE(next_gi.update_tier(software, RendererRD::NextGI::QUALITY_HIGH, line));
	CHECK_FALSE(line.contains("SWRT_REDUCED"));
}

TEST_CASE("[NextGI][GlobalSDF] Scrolling one level keeps every other level's slots") {
	NextGIGlobalSDFGPU gpu(6);
	float voxels[NextGIGlobalSDF::BRICK_VOXELS] = {};
	REQUIRE(gpu.upload_brick(0, Vector3i(0, 0, 0), voxels));
	REQUIRE(gpu.upload_brick(0, Vector3i(5, 5, 5), voxels));
	REQUIRE(gpu.upload_brick(1, Vector3i(2, 2, 2), voxels));
	REQUIRE(gpu.upload_brick(2, Vector3i(3, 3, 3), voxels));
	const int32_t slot_1 = gpu.get_slot(1, Vector3i(2, 2, 2));
	const int32_t slot_2 = gpu.get_slot(2, Vector3i(3, 3, 3));
	const int32_t kept = gpu.get_slot(0, Vector3i(5, 5, 5));
	// Level 0 scrolls one brick on +x: brick 0 leaves, brick 5 shifts to 4.
	gpu.scroll_level(0, Vector3i(1, 0, 0));
	CHECK_EQ(gpu.get_used_bricks(), 3u);
	CHECK_EQ(gpu.get_slot(0, Vector3i(4, 5, 5)), kept);
	CHECK_EQ(gpu.get_slot(1, Vector3i(2, 2, 2)), slot_1);
	CHECK_EQ(gpu.get_slot(2, Vector3i(3, 3, 3)), slot_2);
	// The three free slots stay distinct from the resident ones.
	for (int index = 0; index < 3; index++) {
		REQUIRE(gpu.upload_brick(3, Vector3i(index, 0, 0), voxels));
		const int32_t slot = gpu.get_slot(3, Vector3i(index, 0, 0));
		CHECK(slot != kept);
		CHECK(slot != slot_1);
		CHECK(slot != slot_2);
	}
	CHECK_EQ(gpu.get_used_bricks(), 6u);
	CHECK_FALSE(gpu.upload_brick(3, Vector3i(9, 0, 0), voxels));
}

TEST_CASE("[NextGI][GlobalSDF] Instance bins match the per-brick cull") {
	const MeshSDFData rock = _box_sdf(Vector3(1.0f, 0.6f, 1.4f));
	const MeshSDFData slab = _box_sdf(Vector3(6.0f, 0.2f, 6.0f));
	RandomNumberGenerator rng;
	rng.set_seed(186);
	Vector<NextGIGlobalSDF::Instance> instances;
	for (int index = 0; index < 120; index++) {
		NextGIGlobalSDF::Instance instance;
		instance.field = index % 7 == 0 ? &slab : &rock;
		instance.transform = Transform3D(Basis::from_euler(Vector3(0.0f, rng.randf_range(0.0f, 6.28f), 0.0f)).scaled(Vector3(1.0f, 1.0f, 1.0f) * rng.randf_range(0.5f, 2.0f)), Vector3(rng.randf_range(-40.0f, 40.0f), rng.randf_range(-2.0f, 6.0f), rng.randf_range(-40.0f, 40.0f)));
		instances.push_back(instance);
	}
	LocalVector<uint32_t> culled;
	culled.resize(instances.size());
	for (uint32_t level = 0; level < 3; level++) {
		const Vector3i origin = NextGIGlobalSDF::scrolled_origin(Vector3(3.0f, 1.0f, -2.0f), level);
		LocalVector<uint32_t> offsets;
		LocalVector<uint32_t> indices;
		NextGIGlobalSDF::bin_instances(instances, level, origin, offsets, indices);
		REQUIRE_EQ(offsets.size(), NextGIGlobalSDF::BRICKS_PER_LEVEL + 1);
		NextGIGlobalSDF::ClearanceIndex clearance_index;
		NextGIGlobalSDF::build_clearance_index(instances, level, origin, offsets, indices, clearance_index);
		uint32_t occupied = 0;
		uint32_t near_unlisted = 0;
		uint32_t near_outside = 0;
		for (uint32_t brick = 0; brick < NextGIGlobalSDF::BRICKS_PER_LEVEL; brick++) {
			const Vector3i coordinate(int(brick % 16), int((brick / 16) % 16), int(brick / 256));
			const uint32_t count = NextGIGlobalSDF::cull_instances_for_brick(instances, level, origin, coordinate, culled.ptr(), culled.size());
			CHECK_EQ(offsets[brick + 1] - offsets[brick], count);
			for (uint32_t i = 0; i < count && offsets[brick] + i < indices.size(); i++) {
				CHECK_EQ(indices[offsets[brick] + i], culled[i]);
			}
			occupied += count > 0 ? 1 : 0;
			// GodotNext: ps_swrt_trace (#186). The composite's clearance searches only the bins
			// around the brick (update_bricks()); its CPU twin searches every instance.
			const float binned = NextGIGlobalSDF::brick_clearance(instances, level, origin, coordinate, &clearance_index);
			const float every = NextGIGlobalSDF::brick_clearance(instances, level, origin, coordinate);
			CHECK_EQ(binned, every);
			const bool inner = coordinate.x > 0 && coordinate.y > 0 && coordinate.z > 0 && coordinate.x < 15 && coordinate.y < 15 && coordinate.z < 15;
			const bool limited = every < NextGIGlobalSDF::clearance_radius(level);
			near_unlisted += inner && limited ? 1 : 0;
			near_outside += !inner && limited ? 1 : 0;
		}
		CHECK(occupied > 0);
		// Bricks whose clearance an unlisted instance sets, inside the level and on its shell
		// (where instances reaching out of the level count too), so every search path is used.
		CHECK(near_unlisted > 20);
		CHECK(near_outside > 20);
		CHECK(clearance_index.outside.size() > 0);
	}
}

TEST_CASE("[NextGI][GlobalSDF] Instance bins keep bounds that end at a cull box face") {
	// Bounds that end within float rounding of a brick's cull box face: the per-brick cull
	// keeps the instance, and the bins must too. The bins' brick range once floored past the
	// brick, so the GPU composite missed a pillar its CPU twin listed and, with the cap's
	// clearance, read 0.25 m past it.
	const MeshSDFData pillar = _box_sdf(Vector3(0.6f, 2.4f, 0.6f));
	const Vector3i origin = NextGIGlobalSDF::scrolled_origin(Vector3(0.3f, 3.2f, 4.2f), 0);
	Vector<NextGIGlobalSDF::Instance> instances;
	instances.resize(1);
	instances.write[0].field = &pillar;
	LocalVector<uint32_t> offsets;
	LocalVector<uint32_t> indices;
	uint32_t touching = 0;
	for (int axis = 0; axis < 3; axis++) {
		for (int brick = 1; brick < 15; brick++) {
			Vector3i coordinate(7, 5, 3);
			coordinate[axis] = brick;
			const AABB cull_box = NextGIGlobalSDF::brick_cull_box(0, origin, coordinate);
			// Put the bounds' low face on the cull box's high face, then step it by single ulps.
			Transform3D transform;
			transform.origin = NextGIGlobalSDF::voxel_center(0, origin, coordinate * 8 + Vector3i(4, 4, 4)) - pillar.bounds.get_center();
			transform.origin[axis] = cull_box.get_end()[axis] - pillar.bounds.position[axis];
			for (int step = 0; step < 12; step++) {
				instances.write[0].transform = transform;
				const AABB bounds = transform.xform(pillar.bounds);
				if (bounds.intersects(cull_box) && bounds.position[axis] > cull_box.get_end()[axis] - 1.0e-4f) {
					touching++;
					NextGIGlobalSDF::bin_instances(instances, 0, origin, offsets, indices);
					const uint32_t index = uint32_t(coordinate.x) + 16u * (uint32_t(coordinate.y) + 16u * uint32_t(coordinate.z));
					CHECK_EQ(offsets[index + 1] - offsets[index], 1u);
				}
				transform.origin[axis] = std::nextafter(transform.origin[axis], -1.0e30f);
			}
		}
	}
	CHECK(touching > 50u);
}

TEST_CASE("[NextGI][SWRT] Clipmaps build every brick once, then only scroll edges and dirty volumes") {
	NextGIGlobalSDFClipmaps clipmaps;
	NextGIGlobalSDFClipmaps::Plan plan;
	const Vector3 camera(0.05f, 1.0f, 0.05f);
	clipmaps.plan_level(0, camera, 0, plan);
	CHECK(plan.update);
	CHECK(plan.full);
	CHECK_EQ(plan.bricks.size(), NextGIGlobalSDF::BRICKS_PER_LEVEL);
	clipmaps.commit_level(0, plan, true);
	CHECK(clipmaps.is_level_valid(0));

	// A still camera rebuilds nothing.
	clipmaps.plan_level(0, camera, 1, plan);
	CHECK(plan.update);
	CHECK_FALSE(plan.full);
	CHECK_EQ(plan.bricks.size(), 0u);
	clipmaps.commit_level(0, plan, true);

	// One brick of camera travel on +x shifts the table and rebuilds only the new slab.
	const float brick = NextGIGlobalSDF::level_voxel_size(0) * float(NextGIGlobalSDF::BRICK_SIZE);
	const Vector3 moved = camera + Vector3(brick, 0.0f, 0.0f);
	clipmaps.plan_level(0, moved, 2, plan);
	CHECK_EQ(plan.scroll, Vector3i(1, 0, 0));
	CHECK_EQ(plan.bricks.size(), NextGIGlobalSDF::PAGE_SIZE * NextGIGlobalSDF::PAGE_SIZE);
	for (const Vector3i &edge : plan.bricks) {
		CHECK_EQ(edge.x, int(NextGIGlobalSDF::PAGE_SIZE) - 1);
	}
	clipmaps.commit_level(0, plan, true);
	CHECK_EQ(clipmaps.get_origin(0), NextGIGlobalSDF::scrolled_origin(moved, 0));

	// A dirty volume rebuilds the bricks around it, grown by the mesh-SDF band.
	const AABB rock(Vector3(1.0f, 0.5f, 1.0f), Vector3(0.4f, 0.4f, 0.4f));
	clipmaps.add_dirty_volumes(&rock, 1);
	clipmaps.plan_level(0, moved, 3, plan);
	CHECK_FALSE(plan.full);
	CHECK(plan.bricks.size() > 0);
	const Vector3i origin = clipmaps.get_origin(0);
	const AABB grown = rock.grow(NextGIGlobalSDFClipmaps::dirty_margin(0));
	for (const Vector3i &dirty : plan.bricks) {
		const AABB brick_bounds(Vector3(origin + dirty * int(NextGIGlobalSDF::BRICK_SIZE)) * NextGIGlobalSDF::level_voxel_size(0), Vector3(brick, brick, brick));
		CHECK(brick_bounds.intersects(grown.grow(1.0e-3f)));
	}
	// The brick that holds the rock is among them.
	const Vector3i rock_brick = NextGIGlobalSDF::world_to_voxel(0, origin, rock.get_center()) / int(NextGIGlobalSDF::BRICK_SIZE);
	bool found = false;
	for (const Vector3i &dirty : plan.bricks) {
		found = found || dirty == rock_brick;
	}
	CHECK(found);
	clipmaps.commit_level(0, plan, true);
	CHECK_EQ(clipmaps.get_pending_dirty(0), 0u);

	// Level 1 updates every second frame; a dirty volume waits for it.
	clipmaps.plan_level(1, moved, 0, plan);
	clipmaps.commit_level(1, plan, true);
	clipmaps.add_dirty_volumes(&rock, 1);
	clipmaps.plan_level(1, moved, 5, plan);
	CHECK_FALSE(plan.update);
	clipmaps.commit_level(1, plan, true);
	CHECK_EQ(clipmaps.get_pending_dirty(1), 1u);
	clipmaps.plan_level(1, moved, 6, plan);
	CHECK(plan.update);
	CHECK(plan.bricks.size() > 0);
	clipmaps.commit_level(1, plan, true);
	CHECK_EQ(clipmaps.get_pending_dirty(1), 0u);

	// A failed rebuild and a reset start the level over in full.
	clipmaps.plan_level(0, moved, 8, plan);
	clipmaps.commit_level(0, plan, false);
	CHECK_FALSE(clipmaps.is_level_valid(0));
	clipmaps.plan_level(0, moved, 9, plan);
	CHECK(plan.full);
	clipmaps.commit_level(0, plan, true);
	clipmaps.reset();
	clipmaps.plan_level(0, moved, 10, plan);
	CHECK(plan.full);
}

TEST_CASE("[NextGI][SWRT] An instance moved beside a brick it does not list rebuilds the brick's cap") {
	// A brick's cap depends on the instances within its clearance radius, past its cull box.
	// When one moves there, the dirty volume must reach the brick, or the brick keeps a cap
	// from before and reads past the instance (rays would step through it).
	const MeshSDFData slab = _box_sdf(Vector3(6.0f, 0.2f, 6.0f));
	const MeshSDFData rock = _box_sdf(Vector3(1.0f, 0.6f, 1.4f));
	const uint32_t level = 2; // 0.4 m voxels: the clearance radius (2.8 m) passes the 1 m band margin.
	const float voxel = NextGIGlobalSDF::level_voxel_size(level);
	const Vector3 camera;
	const Vector3i origin = NextGIGlobalSDF::scrolled_origin(camera, level);
	const Vector3i brick(8, 8, 8); // World [0, 3.2]^3, on the slab.

	Vector<NextGIGlobalSDF::Instance> before;
	NextGIGlobalSDF::Instance ground;
	ground.field = &slab;
	ground.transform.origin = Vector3(1.6f, -0.1f, 1.6f);
	before.push_back(ground);
	NextGIGlobalSDF::Instance stone;
	stone.field = &rock;
	stone.dynamic = true;
	stone.transform.origin = Vector3(18.0f, 3.0f, 18.0f);
	before.push_back(stone);
	Vector<NextGIGlobalSDF::Instance> after = before;
	// Beside the brick's top on +x: its bounds stay 1.2 m past the cull box.
	after.write[1].transform.origin = Vector3(5.8f, 3.0f, 1.6f);
	const AABB cull_box = NextGIGlobalSDF::brick_cull_box(level, origin, brick);
	const AABB moved = after[1].transform.xform(rock.bounds);
	REQUIRE_FALSE(moved.intersects(cull_box));
	REQUIRE(NextGIGlobalSDF::brick_clearance(after, level, origin, brick) < NextGIGlobalSDF::brick_clearance(before, level, origin, brick));

	// The level as built before the move: one composite per resident brick.
	HashMap<uint32_t, NextGIGlobalSDF::BrickSplit> stored;
	LocalVector<uint32_t> culled;
	culled.resize(2);
	auto compose = [&](const Vector<NextGIGlobalSDF::Instance> &p_instances, const Vector3i &p_brick) {
		const uint32_t key = uint32_t(p_brick.x) + 16u * (uint32_t(p_brick.y) + 16u * uint32_t(p_brick.z));
		const uint32_t count = NextGIGlobalSDF::cull_instances_for_brick(p_instances, level, origin, p_brick, culled.ptr(), culled.size());
		if (count == 0) {
			stored.erase(key);
			return;
		}
		NextGIGlobalSDF::BrickSplit split;
		NextGIGlobalSDF::compose_brick_split(p_instances, culled.ptr(), count, level, origin, p_brick, split);
		stored[key] = split;
	};
	NextGIGlobalSDFClipmaps clipmaps;
	NextGIGlobalSDFClipmaps::Plan plan;
	clipmaps.plan_level(level, camera, 0, plan);
	REQUIRE(plan.full);
	for (const Vector3i &rebuilt : plan.bricks) {
		compose(before, rebuilt);
	}
	clipmaps.commit_level(level, plan, true);
	REQUIRE(stored.has(8u + 16u * (8u + 16u * 8u)));

	// The move dirties the rock's old and new mesh-SDF bounds, as the SWRT feed does.
	const AABB volumes[2] = { before[1].transform.xform(rock.bounds), moved };
	clipmaps.add_dirty_volumes(volumes, 2);
	clipmaps.plan_level(level, camera, 4, plan);
	REQUIRE(plan.update);
	REQUIRE_FALSE(plan.full);
	for (const Vector3i &rebuilt : plan.bricks) {
		compose(after, rebuilt);
	}
	clipmaps.commit_level(level, plan, true);

	// No resident voxel reads past the moved rock (or anything else).
	uint32_t checked = 0;
	uint32_t overestimates = 0;
	for (const KeyValue<uint32_t, NextGIGlobalSDF::BrickSplit> &entry : stored) {
		const Vector3i coordinate(int(entry.key % 16), int((entry.key / 16) % 16), int(entry.key / 256));
		for (uint32_t index = 0; index < NextGIGlobalSDF::BRICK_VOXELS; index++) {
			const Vector3i local(int(index % 8), int((index / 8) % 8), int(index / 64));
			const Vector3 world = NextGIGlobalSDF::voxel_center(level, origin, coordinate * 8 + local);
			const float value = MIN(entry.value.static_distance[index], entry.value.dynamic_distance[index]);
			overestimates += value > NextGIGlobalSDF::reference_distance(after, world) + 0.25f * voxel ? 1 : 0;
			checked++;
		}
	}
	CHECK(checked > 0u);
	CHECK_EQ(overestimates, 0u);
}

TEST_CASE("[NextGI][SWRT] A brick a scroll keeps holds the composite of its new place") {
	// A scroll shifts the resident bricks and rebuilds only the new edge, so a brick's
	// composite may depend only on its place in the world. The cap's clearance once stopped
	// at the level's edge: a brick that scrolled in kept the bare cull-box cap after it
	// moved inward, and the whole level lost the clearance as the camera travelled.
	const MeshSDFData slab = _box_sdf(Vector3(14.0f, 0.2f, 14.0f));
	Vector<NextGIGlobalSDF::Instance> instances;
	NextGIGlobalSDF::Instance ground;
	ground.field = &slab;
	ground.transform.origin = Vector3(0.0f, -0.1f, 0.0f);
	instances.push_back(ground);
	const float brick = NextGIGlobalSDF::level_voxel_size(0) * float(NextGIGlobalSDF::BRICK_SIZE);
	Vector3 camera(0.05f, 0.4f, 0.05f);
	NextGIGlobalSDFClipmaps clipmaps;
	NextGIGlobalSDFClipmaps::Plan plan;
	clipmaps.plan_level(0, camera, 0, plan);
	REQUIRE(plan.full);
	clipmaps.commit_level(0, plan, true);

	// One brick of travel on +x builds the new slab at x = 15, the floor's row among it.
	camera.x += brick;
	clipmaps.plan_level(0, camera, 1, plan);
	REQUIRE_EQ(plan.scroll, Vector3i(1, 0, 0));
	clipmaps.commit_level(0, plan, true);
	const Vector3i entered_origin = clipmaps.get_origin(0);
	const Vector3i entered(15, 8, 8);
	bool rebuilt_entered = false;
	for (const Vector3i &rebuilt : plan.bricks) {
		rebuilt_entered = rebuilt_entered || rebuilt == entered;
	}
	REQUIRE(rebuilt_entered);
	uint32_t culled[1] = {};
	REQUIRE_EQ(NextGIGlobalSDF::cull_instances_for_brick(instances, 0, entered_origin, entered, culled, 1), 1u);
	NextGIGlobalSDF::BrickSplit stored;
	NextGIGlobalSDF::compose_brick_split(instances, culled, 1, 0, entered_origin, entered, stored);
	const Vector3i world_brick = entered_origin / int(NextGIGlobalSDF::BRICK_SIZE) + entered;

	// Three more bricks of travel: the brick is shifted, never rebuilt.
	for (uint64_t frame = 2; frame <= 4; frame++) {
		camera.x += brick;
		clipmaps.plan_level(0, camera, frame, plan);
		REQUIRE_EQ(plan.scroll, Vector3i(1, 0, 0));
		const Vector3i kept = world_brick - plan.origin / int(NextGIGlobalSDF::BRICK_SIZE);
		for (const Vector3i &rebuilt : plan.bricks) {
			CHECK(rebuilt != kept);
		}
		clipmaps.commit_level(0, plan, true);
	}
	const Vector3i origin = clipmaps.get_origin(0);
	const Vector3i now = world_brick - origin / int(NextGIGlobalSDF::BRICK_SIZE);
	REQUIRE_EQ(now, Vector3i(12, 8, 8));
	CHECK_EQ(NextGIGlobalSDF::brick_clearance(instances, 0, origin, now), NextGIGlobalSDF::brick_clearance(instances, 0, entered_origin, entered));
	REQUIRE_EQ(NextGIGlobalSDF::cull_instances_for_brick(instances, 0, origin, now, culled, 1), 1u);
	NextGIGlobalSDF::BrickSplit fresh;
	NextGIGlobalSDF::compose_brick_split(instances, culled, 1, 0, origin, now, fresh);
	uint32_t differ = 0;
	for (uint32_t index = 0; index < NextGIGlobalSDF::BRICK_VOXELS; index++) {
		differ += Math::is_equal_approx(stored.static_distance[index], fresh.static_distance[index]) ? 0 : 1;
	}
	CHECK_EQ(differ, 0u);
}

TEST_CASE("[NextGI][GlobalSDF] A full level build plans the bricks nearest the camera first") {
	// A level that runs out of pool slots keeps the bricks it allocated first: the ones near
	// the camera (the level's center), not a corner of the level.
	NextGIGlobalSDFClipmaps clipmaps;
	NextGIGlobalSDFClipmaps::Plan plan;
	clipmaps.plan_level(1, Vector3(3.0f, 1.0f, -2.0f), 0, plan);
	REQUIRE(plan.full);
	REQUIRE_EQ(plan.bricks.size(), NextGIGlobalSDF::BRICKS_PER_LEVEL);
	const int page = int(NextGIGlobalSDF::PAGE_SIZE);
	// Twice the offset of a brick's center from the page's center, squared.
	auto distance = [](const Vector3i &p_brick) {
		const int size = int(NextGIGlobalSDF::PAGE_SIZE);
		return Vector3i(2 * p_brick.x + 1 - size, 2 * p_brick.y + 1 - size, 2 * p_brick.z + 1 - size).length_squared();
	};
	LocalVector<uint8_t> seen;
	seen.resize(NextGIGlobalSDF::BRICKS_PER_LEVEL);
	memset(seen.ptr(), 0, seen.size());
	uint32_t unique = 0;
	uint32_t out_of_order = 0;
	for (uint32_t index = 0; index < plan.bricks.size(); index++) {
		const Vector3i &brick = plan.bricks[index];
		const uint32_t key = uint32_t(brick.x + page * (brick.y + page * brick.z));
		unique += seen[key] == 0 ? 1 : 0;
		seen[key] = 1;
		out_of_order += index > 0 && distance(plan.bricks[index - 1]) > distance(brick) ? 1 : 0;
	}
	CHECK_EQ(unique, NextGIGlobalSDF::BRICKS_PER_LEVEL);
	CHECK_EQ(out_of_order, 0u);
	// One of the eight bricks around the center comes first, a corner last.
	CHECK_EQ(distance(plan.bricks[0]), 3);
	CHECK_EQ(distance(plan.bricks[plan.bricks.size() - 1]), 3 * (page - 1) * (page - 1));
}

TEST_CASE("[NextGI][GlobalSDF] A partial level marks its missing bricks until they get a slot") {
	// A brick that holds geometry but got no pool slot is PAGE_MISSING, not empty: the trace
	// reads a coarser level there (swrt_level_missing() in nextgi_sdf_trace_inc.glsl).
	NextGIGlobalSDFGPU gpu(2);
	float voxels[NextGIGlobalSDF::BRICK_VOXELS] = {};
	REQUIRE(gpu.upload_brick(0, Vector3i(1, 1, 1), voxels));
	gpu.mark_missing(0, Vector3i(1, 1, 1)); // A brick with a slot keeps it.
	CHECK(gpu.has_brick(0, Vector3i(1, 1, 1)));
	gpu.mark_missing(0, Vector3i(2, 1, 1));
	gpu.mark_missing(0, Vector3i(3, 1, 1));
	gpu.mark_missing(0, Vector3i(3, 1, 1));
	CHECK_EQ(gpu.get_slot(0, Vector3i(2, 1, 1)), NextGIGlobalSDFGPU::PAGE_MISSING);
	CHECK_FALSE(gpu.has_brick(0, Vector3i(2, 1, 1)));
	CHECK_EQ(gpu.get_missing_bricks(0), 2u);
	CHECK_EQ(gpu.get_missing_bricks(1), 0u);
	// A scroll moves them with the level; it never turns them into empty space.
	gpu.scroll_level(0, Vector3i(1, 0, 0));
	CHECK(gpu.has_brick(0, Vector3i(0, 1, 1)));
	CHECK_EQ(gpu.get_slot(0, Vector3i(1, 1, 1)), NextGIGlobalSDFGPU::PAGE_MISSING);
	CHECK_EQ(gpu.get_slot(0, Vector3i(2, 1, 1)), NextGIGlobalSDFGPU::PAGE_MISSING);
	CHECK_EQ(gpu.get_slot(0, Vector3i(3, 1, 1)), NextGIGlobalSDFGPU::PAGE_UNALLOCATED);
	CHECK_EQ(gpu.get_missing_bricks(0), 2u);
	// A brick that gets a slot is no longer missing; one that cannot stays missing.
	REQUIRE(gpu.upload_brick(0, Vector3i(1, 1, 1), voxels));
	CHECK_EQ(gpu.get_missing_bricks(0), 1u);
	CHECK_FALSE(gpu.upload_brick(0, Vector3i(2, 1, 1), voxels));
	CHECK_EQ(gpu.get_slot(0, Vector3i(2, 1, 1)), NextGIGlobalSDFGPU::PAGE_MISSING);
	// A scroll that moves a missing brick out of the level drops it.
	gpu.scroll_level(0, Vector3i(3, 0, 0));
	CHECK_EQ(gpu.get_missing_bricks(0), 0u);
	gpu.mark_missing(0, Vector3i(5, 5, 5));
	CHECK_EQ(gpu.get_missing_bricks(0), 1u);
	// A full rebuild starts over.
	gpu.release_level(0);
	CHECK_EQ(gpu.get_missing_bricks(0), 0u);
	CHECK_EQ(gpu.get_slot(0, Vector3i(5, 5, 5)), NextGIGlobalSDFGPU::PAGE_UNALLOCATED);
	CHECK_EQ(gpu.get_used_bricks(), 0u);
}

TEST_CASE("[NextGI][SWRT] SWRT_REDUCED drops the top level and frees its slots") {
	NextGIGlobalSDFGPU gpu(NextGISWRTTrace::pool_bricks_for_levels(NextGIGlobalSDF::BASE_LEVELS));
	NextGIGlobalSDFClipmaps clipmaps;
	float voxels[NextGIGlobalSDF::BRICK_VOXELS] = {};
	for (uint32_t level = 0; level < NextGIGlobalSDF::BASE_LEVELS; level++) {
		for (int brick = 0; brick < 10; brick++) {
			REQUIRE(gpu.upload_brick(level, Vector3i(brick, 0, 0), voxels));
		}
		NextGIGlobalSDFClipmaps::Plan plan;
		clipmaps.plan_level(level, Vector3(), 0, plan);
		clipmaps.commit_level(level, plan, true);
	}
	CHECK_EQ(gpu.get_used_bricks(), 60u);
	uint32_t levels = NextGIGlobalSDF::BASE_LEVELS;
	levels = NextGIGlobalSDFClipmaps::drop_top_level(gpu, clipmaps, levels, NextGISWRTTrace::MIN_LEVELS);
	CHECK_EQ(levels, 5u);
	CHECK_EQ(gpu.get_used_bricks(), 50u);
	CHECK_FALSE(gpu.has_brick(5, Vector3i(0, 0, 0)));
	CHECK(gpu.has_brick(4, Vector3i(0, 0, 0)));
	CHECK_FALSE(clipmaps.is_level_valid(5));
	CHECK(clipmaps.is_level_valid(4));
	levels = NextGIGlobalSDFClipmaps::drop_top_level(gpu, clipmaps, levels, NextGISWRTTrace::MIN_LEVELS);
	levels = NextGIGlobalSDFClipmaps::drop_top_level(gpu, clipmaps, levels, NextGISWRTTrace::MIN_LEVELS);
	CHECK_EQ(levels, NextGISWRTTrace::MIN_LEVELS);
	CHECK_EQ(gpu.get_used_bricks(), 30u);
	// The floor holds (#187 step 2: min 3 levels).
	CHECK_EQ(NextGIGlobalSDFClipmaps::drop_top_level(gpu, clipmaps, levels, NextGISWRTTrace::MIN_LEVELS), NextGISWRTTrace::MIN_LEVELS);
	CHECK_EQ(gpu.get_used_bricks(), 30u);

	// A retried allocation sizes the pool for the levels it keeps.
	CHECK_EQ(NextGISWRTTrace::pool_bricks_for_levels(NextGIGlobalSDF::BASE_LEVELS), NextGIGlobalSDFGPU::DEFAULT_POOL_BRICKS);
	CHECK(NextGISWRTTrace::pool_bricks_for_levels(5) < NextGISWRTTrace::pool_bricks_for_levels(6));
	CHECK(NextGISWRTTrace::pool_bricks_for_levels(3) < NextGISWRTTrace::pool_bricks_for_levels(5));
	CHECK_EQ(NextGISWRTTrace::pool_bricks_for_levels(3), NextGIGlobalSDFGPU::DEFAULT_POOL_BRICKS / NextGIGlobalSDF::BASE_LEVELS * 3);
}

TEST_CASE("[NextGI][SWRT] Ray and froxel grids cover the view") {
	CHECK_EQ(NextGISWRTTrace::ray_grid(Vector2i(1920, 1080)), Vector2i(64, 64));
	CHECK_EQ(NextGISWRTTrace::ray_grid(Vector2i(32, 16)), Vector2i(32, 16));
	CHECK_EQ(NextGISWRTTrace::ray_grid(Vector2i(0, 0)), Vector2i(1, 1));
	const Vector3i froxels = NextGISWRTTrace::froxel_cells(Vector2i(1920, 1080));
	CHECK_EQ(froxels, Vector3i(30, 17, int(NextGISWRTTrace::FROXEL_SLICES)));
	CHECK_EQ(NextGISWRTTrace::froxel_cells(Vector2i(1, 1)), Vector3i(1, 1, int(NextGISWRTTrace::FROXEL_SLICES)));
}

// GodotNext: ps_swrt_trace (#186, #188). The SRC on the software tier.
static bool _swrt_test_same(const LocalVector<uint32_t> &p_values, const Vector<uint32_t> &p_expected) {
	if (p_values.size() != uint32_t(p_expected.size())) {
		return false;
	}
	for (uint32_t i = 0; i < p_values.size(); i++) {
		if (p_values[i] != p_expected[i]) {
			return false;
		}
	}
	return true;
}

TEST_CASE("[NextGI][SWRT] SRC card sets cover the surfaces the TLAS would take on the software tier") {
	using RendererRD::NextGISRCSurface;
	// Surfaces 0 (opaque), 1 (alpha), 2 (no CPU copy), 3 (opaque).
	const NextGISRCSurface surfaces[4] = { { true, false }, { true, true }, { false, false }, { true, false } };
	LocalVector<uint32_t> chosen;
	// Without BLAS parts the software tier takes every surface with a CPU copy that is not alpha.
	RendererRD::nextgi_src_card_surfaces(nullptr, 0, true, false, surfaces, 4, chosen);
	CHECK(_swrt_test_same(chosen, { 0, 3 }));
	// The hardware tier waits for its parts, except for a skinned mesh's bind-pose cards (#59).
	RendererRD::nextgi_src_card_surfaces(nullptr, 0, false, false, surfaces, 4, chosen);
	CHECK(chosen.is_empty());
	RendererRD::nextgi_src_card_surfaces(nullptr, 0, false, true, surfaces, 4, chosen);
	CHECK(_swrt_test_same(chosen, { 0, 1, 2, 3 }));
	// With parts both tiers take the parts' surfaces, once each, in order, so a set built on one
	// tier serves the other.
	const uint32_t parts[4] = { 3, 1, 3, 1 };
	RendererRD::nextgi_src_card_surfaces(parts, 4, true, false, surfaces, 4, chosen);
	CHECK(_swrt_test_same(chosen, { 3, 1 }));
	RendererRD::nextgi_src_card_surfaces(parts, 4, false, false, surfaces, 4, chosen);
	CHECK(_swrt_test_same(chosen, { 3, 1 }));
}

TEST_CASE("[NextGI][SWRT] CPU mesh copies stay without ray query, the RT arena does not") {
	CHECK(RendererRD::nextgi_rt_keep_cpu_geometry(true, false));
	CHECK(RendererRD::nextgi_rt_keep_cpu_geometry(true, true));
	CHECK_FALSE(RendererRD::nextgi_rt_keep_cpu_geometry(false, true));
	CHECK_FALSE(RendererRD::nextgi_rt_should_enable(true, false));
	CHECK(RendererRD::nextgi_rt_should_enable(true, true));
	// debug/deny_ray_query takes the device's ray query away.
	CHECK(RendererRD::nextgi_device_has_ray_query(true, false));
	CHECK_FALSE(RendererRD::nextgi_device_has_ray_query(true, true));
	CHECK_FALSE(RendererRD::nextgi_device_has_ray_query(false, false));
}

TEST_CASE("[NextGI][SWRT] Vertex-region updates patch the kept CPU copy and count without ray query") {
	using RendererRD::nextgi_rt_plan_vertex_update;
	using RendererRD::NextGIRTVertexUpdate;
	// A device without ray query keeps the CPU copy but has no arena: the copy follows the vertex
	// buffer and the update is noted, so the mesh can become dynamic in the global SDF's split.
	const NextGIRTVertexUpdate software = nextgi_rt_plan_vertex_update(false, true, true, false, true);
	CHECK(software.patch_cpu_copy);
	CHECK(software.note_update);
	CHECK_FALSE(software.upload_arena);
	CHECK_FALSE(software.mark_blas_dirty);
	// A surface in the RT arena gets the CPU patch, the arena upload and the BLAS flag.
	const NextGIRTVertexUpdate arena = nextgi_rt_plan_vertex_update(true, true, true, true, true);
	CHECK(arena.patch_cpu_copy);
	CHECK(arena.upload_arena);
	CHECK(arena.mark_blas_dirty);
	CHECK(arena.note_update);
	// A CPU copy outside the arena (a deforming surface's bind pose) still follows the buffer.
	const NextGIRTVertexUpdate bind_pose = nextgi_rt_plan_vertex_update(true, true, true, false, true);
	CHECK(bind_pose.patch_cpu_copy);
	CHECK_FALSE(bind_pose.upload_arena);
	CHECK(bind_pose.mark_blas_dirty);
	CHECK(bind_pose.note_update);
	// An update past the copied positions patches nothing but is still an update.
	const NextGIRTVertexUpdate past = nextgi_rt_plan_vertex_update(false, true, false, false, true);
	CHECK_FALSE(past.patch_cpu_copy);
	CHECK(past.note_update);
	// NextGI off: no copies, nothing to do.
	// Compressed positions (16-bit, not the copy's floats) patch neither copy, on either device.
	const NextGIRTVertexUpdate compressed = nextgi_rt_plan_vertex_update(true, true, true, true, false);
	CHECK_FALSE(compressed.patch_cpu_copy);
	CHECK_FALSE(compressed.upload_arena);
	CHECK(compressed.mark_blas_dirty);
	CHECK(compressed.note_update);
	CHECK_FALSE(nextgi_rt_plan_vertex_update(false, true, true, false, false).patch_cpu_copy);
	const NextGIRTVertexUpdate off = nextgi_rt_plan_vertex_update(false, false, false, false, true);
	CHECK_FALSE(off.patch_cpu_copy);
	CHECK_FALSE(off.upload_arena);
	CHECK_FALSE(off.mark_blas_dirty);
	CHECK_FALSE(off.note_update);
}

TEST_CASE("[NextGI][SWRT] debug/deny_ray_query selects the software tier for NO_RAY_QUERY") {
	using RendererRD::NextGI;
	NextGI::TierInputs inputs;
	inputs.project_enabled = true;
	inputs.ray_query = true;
	inputs.ray_query_hw = true;
	inputs.driver_reason = NextGI::TIER_REASON_NONE;
	REQUIRE_EQ(NextGI::evaluate_tier(inputs).tier, NextGI::TIER_HWRT);
	NextGI::apply_ray_query_denial(inputs, false);
	CHECK_EQ(NextGI::evaluate_tier(inputs).tier, NextGI::TIER_HWRT);
	NextGI::apply_ray_query_denial(inputs, true);
	const NextGI::TierResult denied = NextGI::evaluate_tier(inputs);
	CHECK_EQ(denied.tier, NextGI::TIER_SOFTWARE);
	CHECK_EQ(denied.reason, NextGI::NO_RAY_QUERY);
	// Force cannot bring the hardware tier back: the device is treated as one without ray query.
	inputs.hwrt_setting = NextGI::HARDWARE_RAY_TRACING_FORCE;
	const NextGI::TierResult forced = NextGI::evaluate_tier(inputs);
	CHECK_EQ(forced.tier, NextGI::TIER_SOFTWARE);
	CHECK_EQ(forced.reason, NextGI::NO_RAY_QUERY);
	CHECK(forced.warn_force);
}

namespace {

// Fake geometry instances: the record pass and the relight's page keys never dereference them.
RenderGeometryInstance *_swrt_test_instance(uint32_t p_index) {
	return reinterpret_cast<RenderGeometryInstance *>(uintptr_t(0x20000u + p_index * 64u));
}

// The page assigner the doctest injects: the production pass calls NextGIRelight::assign_pages(),
// which copies the card set's cards from the SRC; here every card set has two 64-texel cards.
uint32_t _swrt_test_assign(void *p_relight, RenderGeometryInstance *p_geometry, RendererRD::NextGIInstanceRecord &r_record, uint32_t p_element, float p_solid_angle) {
	if (r_record.card_set == UINT32_MAX) {
		return UINT32_MAX;
	}
	RendererRD::NextGICard cards[2] = {};
	for (RendererRD::NextGICard &card : cards) {
		card.atlas_rect[2] = 64;
		card.atlas_rect[3] = 64;
	}
	return static_cast<RendererRD::NextGIRelight *>(p_relight)->assign_card_pages(p_geometry, r_record, p_element, r_record.card_set * 2, cards, 2, p_solid_angle);
}

} // namespace

TEST_CASE("[NextGI][SWRT] The software record pass gives SWRT instance i record i with its relight pages") {
	using RendererRD::NextGIInstanceRecord;
	RendererRD::NextGIRelight relight;
	relight.set_page_extent(RendererRD::nextgi_src_atlas_budget(false));
	NextGISWRTTrace::RecordSource sources[3];
	// A lightmapped instance with its own card set; one whose card set is its mesh's; a plain one.
	sources[0].geometry = _swrt_test_instance(0);
	sources[0].lightmapped = true;
	sources[0].instance_card_set = 0;
	sources[0].mesh_card_set = 7;
	sources[0].transform = Transform3D(Basis::from_euler(Vector3(0.3f, 0.7f, 0.0f)).scaled(Vector3(1.0f, 2.0f, 0.5f)), Vector3(1.0f, 2.0f, 3.0f));
	sources[1].geometry = _swrt_test_instance(1);
	sources[1].element = 4;
	sources[1].mesh_card_set = 1;
	sources[2].geometry = _swrt_test_instance(2);
	sources[2].instance_card_set = 2;
	LocalVector<NextGIInstanceRecord> records;
	NextGISWRTTrace::build_records(sources, 3, &relight, &_swrt_test_assign, &relight, records);
	REQUIRE_EQ(records.size(), 3u);
	for (uint32_t i = 0; i < 3; i++) {
		CHECK_EQ(records[i].tlas_index, i);
		CHECK_NE(records[i].page_table, UINT32_MAX);
		CHECK_EQ(records[i].page_table, relight.get_instance_page_table(sources[i].geometry, sources[i].element));
		CHECK_EQ(records[i].surface_count, 0u);
	}
	// The instance's own card set wins; without one the mesh's is the fallback (the RT scene's rule).
	CHECK_EQ(records[0].card_set, 0u);
	CHECK_EQ(records[1].card_set, 1u);
	CHECK_EQ(records[2].card_set, 2u);
	// The RT scene's flag rule: STATIC, plus LIGHTMAPPED for a lightmapped instance, so a STATIC
	// light skips only that one.
	CHECK_EQ(records[0].rt_flags, uint32_t(RendererRD::NEXTGI_RT_FLAG_STATIC | RendererRD::NEXTGI_RT_FLAG_LIGHTMAPPED));
	CHECK_EQ(records[1].rt_flags, uint32_t(RendererRD::NEXTGI_RT_FLAG_STATIC));
	CHECK_FALSE(RendererRD::nextgi_light_reaches_receiver(true, records[0].rt_flags));
	CHECK(RendererRD::nextgi_light_reaches_receiver(true, records[1].rt_flags));
	CHECK(RendererRD::nextgi_light_reaches_receiver(false, records[0].rt_flags));
	// object_to_world holds the transform's 3x4 rows.
	const Transform3D &transform = sources[0].transform;
	for (int row = 0; row < 3; row++) {
		for (int column = 0; column < 3; column++) {
			CHECK_EQ(records[0].object_to_world[row * 4 + column], transform.basis.rows[row][column]);
		}
		CHECK_EQ(records[0].object_to_world[row * 4 + 3], transform.origin[row]);
	}
	// The relight schedules exactly these page sets, each found again at its record index.
	LocalVector<uint32_t> current;
	relight.collect_current_page_sets(current);
	REQUIRE_EQ(current.size(), 3u);
	for (uint32_t set : current) {
		const RendererRD::NextGIRelight::PageSetInfo info = relight.get_page_set_info(set);
		REQUIRE_LT(info.record_index, 3u);
		CHECK_EQ(info.page_table, records[info.record_index].page_table);
	}

	// One flag uploads the instance and record buffers together.
	NextGISWRTTrace::UploadState state;
	const uint64_t order = NextGISWRTTrace::instance_order_hash(sources, 3);
	CHECK(NextGISWRTTrace::upload_due(state, order, false, records));
	state.uploaded = true;
	state.order_hash = order;
	state.records = records;
	// The next frame's pass over the same instances changes nothing.
	LocalVector<NextGIInstanceRecord> again;
	NextGISWRTTrace::build_records(sources, 3, &relight, &_swrt_test_assign, &relight, again);
	CHECK_FALSE(NextGISWRTTrace::upload_due(state, order, false, again));
	CHECK(NextGISWRTTrace::upload_due(state, order, true, again));
	// A card set captured later (the instance's own replaces the mesh's) re-dirties both uploads.
	sources[1].instance_card_set = 3;
	NextGISWRTTrace::build_records(sources, 3, &relight, &_swrt_test_assign, &relight, again);
	CHECK_EQ(again[1].card_set, 3u);
	CHECK(NextGISWRTTrace::upload_due(state, order, false, again));
	sources[1].instance_card_set = UINT32_MAX;
	// Two instances swapped in the feed: GPU instance i and record i must follow.
	NextGISWRTTrace::RecordSource swapped[3] = { sources[2], sources[1], sources[0] };
	const uint64_t swapped_order = NextGISWRTTrace::instance_order_hash(swapped, 3);
	CHECK_NE(swapped_order, order);
	NextGISWRTTrace::build_records(swapped, 3, &relight, &_swrt_test_assign, &relight, again);
	CHECK_EQ(again[0].page_table, records[2].page_table);
	CHECK_EQ(again[2].page_table, records[0].page_table);
	CHECK(NextGISWRTTrace::upload_due(state, swapped_order, false, again));
	// Swapped instances with identical records still re-upload: the order hash catches them.
	CHECK(NextGISWRTTrace::upload_due(state, swapped_order, false, records));
}

TEST_CASE("[NextGI][SWRT] Positional lights list the instances inside their range for mesh-SDF shadow rays") {
	using RendererRD::NextGILight;
	using RendererRD::NextGIRelight;
	// #186 step 5: a light's list holds every instance whose world bounds overlap its range sphere.
	const AABB bounds[5] = {
		AABB(Vector3(-0.5, -0.5, -0.5), Vector3(1, 1, 1)), // 0: around the light.
		AABB(Vector3(4.5, -0.5, -0.5), Vector3(2, 1, 1)), // 1: crosses the 5 m range on +x.
		AABB(Vector3(6, -0.5, -0.5), Vector3(1, 1, 1)), // 2: beyond it.
		AABB(), // 3: no mesh SDF (zero size): never listed.
		AABB(Vector3(3.6, 3.6, -0.1), Vector3(1, 1, 0.2)), // 4: corner 5.09 m away: outside.
	};
	NextGILight omni;
	omni.position_inv_range[3] = 1.0f / 5.0f;
	omni.direction_type[3] = 1.0f;
	NextGILight sun;
	sun.direction_type[3] = 0.0f;
	NextGILight rangeless = omni;
	rangeless.position_inv_range[3] = 0.0f;
	NextGILight spot = omni;
	spot.direction_type[3] = 2.0f;
	spot.position_inv_range[0] = 6.5f;
	const NextGILight lights[4] = { omni, sun, rangeless, spot };
	LocalVector<uint32_t> data;
	NextGIRelight::build_light_candidates(bounds, 5, lights, 4, NextGIRelight::SWRT_LIGHT_CANDIDATE_CAP, data);
	REQUIRE_GE(data.size(), 8u);
	// The omni at the origin: instances 0 and 1.
	REQUIRE_EQ(data[1], 2u);
	CHECK_EQ(data[data[0]], 0u);
	CHECK_EQ(data[data[0] + 1], 1u);
	// The sun and the rangeless light cannot be culled: their rays march the global SDF.
	CHECK_EQ(data[3], NextGIRelight::SWRT_LIGHT_CANDIDATES_OVERFLOW);
	CHECK_EQ(data[5], NextGIRelight::SWRT_LIGHT_CANDIDATES_OVERFLOW);
	// The spot at x 6.5 reaches instances 1, 2 and 4 (4.07 m away) but not 0 (6 m away).
	REQUIRE_EQ(data[7], 3u);
	CHECK_EQ(data[data[6]], 1u);
	CHECK_EQ(data[data[6] + 1], 2u);
	CHECK_EQ(data[data[6] + 2], 4u);
	// More overlapping instances than the cap: the light falls back to the global SDF.
	LocalVector<uint32_t> capped;
	NextGIRelight::build_light_candidates(bounds, 5, lights, 1, 1, capped);
	CHECK_EQ(capped[1], NextGIRelight::SWRT_LIGHT_CANDIDATES_OVERFLOW);
	// No lights still gives a bindable buffer.
	LocalVector<uint32_t> empty;
	NextGIRelight::build_light_candidates(bounds, 5, lights, 0, NextGIRelight::SWRT_LIGHT_CANDIDATE_CAP, empty);
	CHECK_EQ(empty.size(), 1u);
}

TEST_CASE("[NextGI][SWRT] Both tiers resume after the screen march with a pull-back, and two-sided shells hit from either side") {
	// #186 step 4 (plan §21.2.6): the screen march stops where the ray leaves the screen or passes
	// behind the depth buffer, and the world trace resumes at the last sample before that, pulled
	// back, on both tiers (gather and reflect).
	for (const bool software : { false, true }) {
		const String gather = software ? RendererRD::NextGIGather::build_swrt_shader_source(0) : RendererRD::NextGIGather::build_shader_source(0);
		REQUIRE_FALSE(gather.is_empty());
		const String what = software ? "software gather" : "hardware gather";
		CHECK_MESSAGE(gather.contains("if (ray_dist >= scene_dist + 0.1 * scene_dist) {\n\t\t\tstopped = true;"), (what + ": the screen march stops behind a surface").utf8().get_data());
		CHECK_MESSAGE(gather.contains("float scene_z = texelFetch(NEXTGI_SCREEN_HIZ_TEX, pixel, 0).r;"), (what + ": coarse Hi-Z hits are confirmed against exact mip-0 depth").utf8().get_data());
		CHECK_MESSAGE(gather.contains("if (!(hiz_z > 0.0) || ray_z > hiz_z) {"), (what + ": coarse Hi-Z skips empty space conservatively in reverse-Z").utf8().get_data());
		CHECK_MESSAGE(gather.contains("if (step >= 1 || t * px_len >= 4.0) {"), (what + ": step-0 hits past the receiver pixel slab are accepted instead of forcing near-origin world traces").utf8().get_data());
		CHECK_MESSAGE(gather.contains("for (int refine = 0; refine < 5; refine++) {"), (what + ": confirmed screen hits bisect back to the exact mip-0 surface crossing").utf8().get_data());
		CHECK_MESSAGE(gather.contains("vec3 sample_pos = mix(origin, far_pos, t * clip0.w / mix(far_w, clip0.w, t));"), (what + ": the sample is the point that projects to the sampled pixel").utf8().get_data());
		CHECK_MESSAGE(gather.contains("if (stopped) {\n\t\tmarch_end = last_clear;"), (what + ": a stopped miss ends on the last sample in front of the depth buffer").utf8().get_data());
		CHECK_MESSAGE(gather.contains("float resume = marched - nextgi_screen_pullback(clearance);"), (what + ": the resume pulls back").utf8().get_data());
		CHECK_MESSAGE(gather.contains("resume = nextgi_screen_resume_tier(origin, dir, traveled, tmax, trace_origin, trace_tmax);"), (what + ": the gather resumes").utf8().get_data());
		CHECK_MESSAGE(gather.contains("resume = nextgi_screen_resume_tier(origin, direction, traveled, world_tmax, trace_origin, trace_tmax);"), (what + ": reflections resume").utf8().get_data());
		CHECK_FALSE_MESSAGE(gather.contains("trace_origin = march_end;"), (what + ": a resume without the pull-back is left").utf8().get_data());
	}
	const String software = RendererRD::NextGIGather::build_swrt_shader_source(0);
	// A resumed ray is in flight: no escape rule in the global or the detail march, and the detail
	// range ends 2 m from the surface the ray left, where its froxel list ends.
	CHECK(software.contains("return swrt_trace_global(origin, d, 0.0, tmax, 0u, resume > 0.0);"));
	CHECK(software.contains("SWRTHit swrt_trace_global(vec3 origin, vec3 direction, float t_start, float tmax, uint steps, bool in_flight) {\n\tuint max_steps = uint(max(SWRT_P.trace.y, 1.0));\n\tfloat t = t_start;\n\tfloat cleared = in_flight ? SWRT_FAR : 0.0;"));
	// A ray has left its surface once a sample was outside the band of the level it is in.
	CHECK(software.contains("cleared = max(cleared, distance);\n\t\tif (cleared < band && (coverage || distance >= 0.0)) {"));
	CHECK(software.contains("bool in_flight = resume > 0.0;\n\tuint found_instances = swrt_froxel_found(froxel_cell);\n\tfloat limit = min(tmax, SWRT_DETAIL_METERS - resume);"));
	CHECK(software.contains("SWRTHit traced = swrt_trace(origin, direction, tmax, detail, detail ? swrt_froxel_cell(nextgi_sdf_surface) : 0xffffffffu, nextgi_sdf_resume);"));
	// #186 step 6: no back-facing-only rule. The instance that was hit resolves the card, and only
	// a flat mesh has a card normal.
	CHECK_FALSE(software.contains("swrt_two_sided_accepts"));
	CHECK(software.contains("swrt_cover_two_sided(p, direction, best_instance, 0.0, normal, flags);"));
	CHECK(software.contains("swrt_cover_two_sided(p, direction, SWRT_NO_INSTANCE, band, normal, flags);"));
	CHECK(software.contains("if (extent[axis] > flat_limit || next_extent <= flat_limit) {"));
	CHECK(software.contains("hit.front_face = (traced.flags & SWRT_HIT_BACKFACE) == 0u;"));
	// A resumed ray's near-origin count and hit distance are measured from the surface it left.
	CHECK(software.contains("return nextgi_sdf_last_clean() && nextgi_sdf_resume + nextgi_sdf_last.t < 2.0 * nextgi_sdf_voxel_at(surface_origin);"));
	CHECK(software.contains("nextgi_sdf_add_hit_cm += uint(min(nextgi_sdf_resume + nextgi_sdf_last.t, 100.0) * 100.0);"));
	CHECK(software.contains("NEXTGI_SUBGROUP_ATOMIC_ADD(counters.sdf_hit_cm_sum, nextgi_sdf_add_hit_cm);"));
}

TEST_CASE("[NextGI][SWRT] Per-ray level slab tracking and 3D texture brick pool contracts") {
	// GodotNext: #315 Part A. Per-ray [enter, leave) level tracking must select the same finest
	// resident clipmap level as direct per-point swrt_level_at() across outward, inward, negative,
	// axis-aligned (including zero and sub-threshold direction axes), and out-of-bounds rays.
	constexpr uint32_t LEVELS = NextGIGlobalSDF::BASE_LEVELS;
	const Vector3 camera(1.37f, -0.82f, 2.45f);
	Vector3i origins[LEVELS];
	float voxels[LEVELS];
	for (uint32_t l = 0; l < LEVELS; l++) {
		origins[l] = NextGIGlobalSDF::scrolled_origin(camera, l);
		voxels[l] = NextGIGlobalSDF::level_voxel_size(l);
	}

	auto direct_level_at = [&](const Vector3 &p_pos, uint32_t p_skip_mask) -> uint32_t {
		for (uint32_t l = 0; l < LEVELS; l++) {
			if ((p_skip_mask & (1u << l)) != 0u) {
				continue;
			}
			const Vector3 local = p_pos / voxels[l] - Vector3(origins[l]);
			if (local.x >= 2.0f && local.y >= 2.0f && local.z >= 2.0f &&
					local.x < 126.0f && local.y < 126.0f && local.z < 126.0f) {
				return l;
			}
		}
		return UINT32_MAX;
	};

	auto verify_ray = [&](const Vector3 &p_origin, const Vector3 &p_dir, float p_t_start, float p_tmax, uint32_t p_skip_mask) {
		Vector4 slabs[LEVELS];
		uint32_t first_level = LEVELS;
		for (uint32_t l = 0; l < LEVELS; l++) {
			if ((p_skip_mask & (1u << l)) == 0u) {
				slabs[l] = NextGISWRTTrace::ray_level_slab(p_origin, p_dir, origins[l], voxels[l], p_t_start, p_tmax);
				if (slabs[l].w > slabs[l].x && first_level == LEVELS) {
					first_level = l;
				}
			} else {
				slabs[l] = Vector4(1.0e30f, 1.0e30f, -1.0e30f, -1.0e30f);
			}
		}
		// Sample uniformly plus exact slab entry/exit boundaries to verify zero edge straddling.
		LocalVector<float> ts;
		ts.reserve(96);
		for (uint32_t step = 0; step < 80; step++) {
			ts.push_back(p_t_start + (p_tmax - p_t_start) * (float(step) / 80.0f));
		}
		for (uint32_t l = 0; l < LEVELS; l++) {
			if (slabs[l].w > slabs[l].x) {
				const float mid_enter = 0.5f * (slabs[l].x + slabs[l].y);
				const float mid_leave = 0.5f * (slabs[l].z + slabs[l].w);
				if (mid_enter >= p_t_start && mid_enter < p_tmax) {
					ts.push_back(mid_enter);
				}
				if (mid_leave >= p_t_start && mid_leave < p_tmax) {
					ts.push_back(mid_leave);
				}
			}
		}
		ts.sort();
		for (uint32_t i = 0; i < ts.size(); i++) {
			const float t = ts[i];
			while (first_level < LEVELS && t >= slabs[first_level].w) {
				first_level++;
			}
			const Vector3 p = p_origin + p_dir * t;
			uint32_t tracked = UINT32_MAX;
			for (uint32_t l = first_level; l < LEVELS; l++) {
				const Vector4 &slab = slabs[l];
				if (t < slab.x || t >= slab.w) {
					continue;
				}
				if (t < slab.y || t >= slab.z) {
					const Vector3 local = p / voxels[l] - Vector3(origins[l]);
					if (!(local.x >= 2.0f && local.y >= 2.0f && local.z >= 2.0f &&
								local.x < 126.0f && local.y < 126.0f && local.z < 126.0f)) {
						continue;
					}
				}
				tracked = l;
				break;
			}
			CHECK_EQ(tracked, direct_level_at(p, p_skip_mask));
		}
	};

	// Axis-aligned rays (exact zeros and sub-1e-20 components) from camera outward.
	verify_ray(camera, Vector3(1.0f, 0.0f, 0.0f), 0.0f, 200.0f, 0u);
	verify_ray(camera, Vector3(-1.0f, 0.0f, 0.0f), 0.0f, 200.0f, 0u);
	verify_ray(camera, Vector3(0.0f, 1.0f, 1.0e-25f), 0.0f, 200.0f, 0u);
	verify_ray(camera, Vector3(0.0f, -1.0e-30f, -1.0f), 0.0f, 200.0f, 0u);
	// Inward ray starting in level 3 heading through levels 2, 1, 0 and back out.
	verify_ray(camera + Vector3(30.0f, -12.0f, 25.0f), Vector3(-30.0f, 12.0f, -25.0f).normalized(), 0.0f, 120.0f, 0u);
	// Partial/missing level 0 fallback to level 1.
	verify_ray(camera, Vector3(0.3f, 0.5f, -0.8f).normalized(), 0.0f, 100.0f, 1u);
	// Ray starting completely outside every clipmap.
	verify_ray(camera + Vector3(500.0f, 0.0f, 0.0f), Vector3(1.0f, 0.0f, 0.0f), 0.0f, 100.0f, 0u);

	// Random ray sweep across origins and directions.
	RandomNumberGenerator rng;
	rng.set_seed(315315);
	for (int i = 0; i < 64; i++) {
		const Vector3 o = camera + Vector3(rng.randf_range(-40.0f, 40.0f), rng.randf_range(-20.0f, 20.0f), rng.randf_range(-40.0f, 40.0f));
		Vector3 d(rng.randf_range(-1.0f, 1.0f), rng.randf_range(-1.0f, 1.0f), rng.randf_range(-1.0f, 1.0f));
		if (d.length_squared() < 1.0e-4f) {
			d = Vector3(1.0f, 0.0f, 0.0f);
		}
		d.normalize();
		verify_ray(o, d, rng.randf_range(0.0f, 2.0f), 150.0f, (i % 7 == 0) ? 1u : 0u);
	}

	// Compiled SWRT shader contracts (#315 Part A + #329 Part B):
	// 1-voxel-bordered combined 3D brick atlas sampled via hardware textureLod(),
	// 4-tap tetrahedral hit normals, per-ray level slab tracking, and reflection WRC handoff cap.
	const String software = RendererRD::NextGIGather::build_swrt_shader_source(0);
	REQUIRE_FALSE(software.is_empty());
	CHECK(software.contains("uniform sampler3D swrt_combined_pool;"));
	CHECK(software.contains("textureLod(swrt_combined_pool, uvw, 0.0).r"));
	CHECK(software.contains("vec3(1.0, -1.0, -1.0) * d0"));
	CHECK(software.contains("vec4 swrt_level_slab("));
	CHECK(software.contains("while (first_level < levels && t >= level_slab[first_level].w)"));
	CHECK_FALSE(software.contains("uniform sampler3D swrt_static_pool;"));
	CHECK_FALSE(software.contains("uniform sampler3D swrt_dynamic_pool;"));
	CHECK_FALSE(software.contains("readonly buffer SWRTStaticPool"));

	const String reflect_swrt = RendererRD::NextGIGather::build_swrt_shader_source(5);
	REQUIRE_FALSE(reflect_swrt.is_empty());
	CHECK(reflect_swrt.contains("float world_tmax = handoff > 0.0 ? min(handoff, params.rt_radius) : params.rt_radius;"));

	// 4-tap tetrahedral gradient identity on linear (plane) and curved (sphere) SDFs.
	const float h = 0.05f;
	const Vector3 k[4] = {
		Vector3(1.0f, -1.0f, -1.0f),
		Vector3(-1.0f, -1.0f, 1.0f),
		Vector3(-1.0f, 1.0f, -1.0f),
		Vector3(1.0f, 1.0f, 1.0f),
	};
	const Vector3 plane_n = Vector3(0.3f, 0.8f, -0.5f).normalized();
	Vector3 plane_grad;
	for (int i = 0; i < 4; i++) {
		plane_grad += k[i] * plane_n.dot(Vector3(1.2f, -0.4f, 2.7f) + k[i] * h);
	}
	CHECK(plane_grad.normalized().dot(plane_n) > 0.99999f);

	const Vector3 sphere_p = Vector3(2.0f, 3.0f, -1.5f).normalized() * 1.5f;
	Vector3 sphere_grad;
	for (int i = 0; i < 4; i++) {
		sphere_grad += k[i] * ((sphere_p + k[i] * h).length() - 1.5f);
	}
	CHECK(sphere_grad.normalized().dot(sphere_p.normalized()) > 0.9995f);
}

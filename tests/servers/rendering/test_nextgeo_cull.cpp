/**************************************************************************/
/*  test_nextgeo_cull.cpp                                                 */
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

TEST_FORCE_LINK(test_nextgeo_cull)

#include "core/io/file_access.h"
#include "core/math/random_pcg.h"
#include "servers/rendering/renderer_rd/environment/nextgeo_cull.h"
#include "servers/rendering/renderer_rd/forward_clustered/nextgeo_sw_raster.h"
#include "servers/rendering/renderer_rd/forward_clustered/nextgeo_voxels.h"

using namespace RendererRD;

TEST_CASE("[NextGeo][Cull] Projected error") {
	const Projection perspective = Projection::create_perspective(70.0f, 16.0f / 9.0f, 0.1f, 100.0f);
	const float height = 1080.0f;
	const float expected = 0.5f * 0.5f * height * perspective.columns[1][1] / 9.5f;
	const float px = nextgeo_projected_error(Vector3(0.0f, 0.0f, -10.0f), 0.5f, Transform3D(), Vector3(), 1.0f, height, perspective);
	CHECK(Math::is_equal_approx(px, expected));

	// Distance and LOD bias scale the error linearly.
	const float far_px = nextgeo_projected_error(Vector3(0.0f, 0.0f, -20.0f), 0.5f, Transform3D(), Vector3(), 1.0f, height, perspective);
	CHECK(far_px < px);
	const float biased_px = nextgeo_projected_error(Vector3(0.0f, 0.0f, -10.0f), 0.5f, Transform3D(), Vector3(), 2.0f, height, perspective);
	CHECK(Math::is_equal_approx(biased_px, px * 2.0f));

	// Instance scale multiplies the radius.
	const Transform3D scaled(Basis().scaled(Vector3(4.0f, 4.0f, 4.0f)), Vector3());
	const float scaled_px = nextgeo_projected_error(Vector3(0.0f, 0.0f, -2.5f), 0.5f, scaled, Vector3(), 1.0f, height, perspective);
	const float scaled_expected = 0.5f * 2.0f * height * perspective.columns[1][1] / 8.0f;
	CHECK(Math::is_equal_approx(scaled_px, scaled_expected));

	// Orthographic views drop the distance division.
	const Projection ortho = Projection::create_orthogonal(-50.0f, 50.0f, -25.0f, 25.0f, 0.1f, 1000.0f);
	const float ortho_px = nextgeo_projected_error(Vector3(0.0f, 0.0f, -10.0f), 0.5f, Transform3D(), Vector3(), 1.0f, height, ortho, true);
	const float ortho_expected = 0.5f * 0.5f * height * ortho.columns[1][1];
	CHECK(Math::is_equal_approx(ortho_px, ortho_expected));

	// The cut accepts at most the pixel budget.
	CHECK_FALSE(nextgeo_cut_passes(px, 1.0f));
	CHECK(nextgeo_cut_passes(0.5f, 1.0f));
}

TEST_CASE("[NextGeo][Cull] Pixel scale uses the camera lens before view rotation") {
	const Size2i size(1280, 720);
	Projection lens = Projection::create_perspective(60.0f, 16.0f / 9.0f, 0.1f, 1000.0f);
	const float expected = 360.0f * lens.columns[1][1];
	lens.columns[1][1] = -lens.columns[1][1]; // Corrected projection.
	lens.columns[2][1] = 0.2f; // Off-axis frustum.
	const Projection rolled = lens * Transform3D(Basis(Vector3(0, 0, 1), Math::deg_to_rad(90.0f)), Vector3());
	CHECK(Math::is_zero_approx(rolled.columns[1][1]));
	CHECK(Math::is_equal_approx(nextgeo_cut_pixel_scale(size, lens, NEXTGEO_CUT_FLAG_MAIN_VIEW), expected));
	CHECK(Math::is_equal_approx(nextgeo_cut_pixel_scale(size, lens, NEXTGEO_CUT_FLAG_SHADOW_VIEW), expected));
	CHECK(Math::is_equal_approx(nextgeo_projected_error(Vector3(0, 0, -11), 1.0f, Transform3D(), Vector3(), 1.0f, size.y, lens), expected / 10.0f));

	// Orthographic cameras use the vertical scale. Directional shadows
	// preserve the coarser of the two texel densities on non-square tiles.
	const Projection ortho = Projection::create_orthogonal(-64.0f, 64.0f, -18.0f, 18.0f, 0.1f, 1000.0f);
	CHECK(Math::is_equal_approx(nextgeo_cut_pixel_scale(size, ortho, NEXTGEO_CUT_FLAG_ORTHOGRAPHIC), 20.0f));
	CHECK(Math::is_equal_approx(nextgeo_cut_pixel_scale(size, ortho, NEXTGEO_CUT_FLAG_ORTHOGRAPHIC | NEXTGEO_CUT_FLAG_SHADOW_VIEW), 10.0f));
	CHECK(Math::is_equal_approx(nextgeo_cut_pixel_scale(size, lens, NEXTGEO_CUT_FLAG_DUAL_PARABOLOID | NEXTGEO_CUT_FLAG_SHADOW_VIEW), 360.0f));
}

TEST_CASE("[NextGeo][Cull][Voxels] A projected disk keeps its route when the viewport widens") {
	const Size2i narrow(1920, 2160);
	const Size2i wide(3840, 2160);
	const Projection a = Projection::create_perspective(60.0f, narrow.aspect(), 0.1f, 1000.0f);
	const Projection b = Projection::create_perspective(60.0f, wide.aspect(), 0.1f, 1000.0f);
	const float vertical_scale = nextgeo_cut_pixel_scale(wide, b, NEXTGEO_CUT_FLAG_MAIN_VIEW);
	const float limit = nextgeo_voxel_brick_limit(10.0f, vertical_scale);
	CHECK_EQ(limit, doctest::Approx(nextgeo_voxel_brick_limit(10.0f, nextgeo_cut_pixel_scale(narrow, a, NEXTGEO_CUT_FLAG_MAIN_VIEW))));

	// A 4 px splat fits both views, although a triangle of the same size
	// stretching at the wide view's corner exceeds the 24 px brick budget.
	const float depth = 400.0f;
	const float voxel_size = 4.0f * depth / vertical_scale;
	const float brick_size = NEXTGEO_VOXEL_BRICK_DIM * voxel_size;
	CHECK_LT(brick_size, limit * depth);
	CHECK_LT(nextgeo_sw_raster_px_scale(a, narrow.x, narrow.y, false) * brick_size / depth, 24.0f);
	CHECK_GT(nextgeo_sw_raster_px_scale(b, wide.x, wide.y, false) * brick_size / depth, 24.0f);
	CHECK_EQ(nextgeo_voxel_projected_brick_px(voxel_size, 1.0f, 5.0f, depth + 5.0f, 0.1f, vertical_scale, false), doctest::Approx(16.0f));
	CHECK_EQ(limit * vertical_scale / NEXTGEO_VOXEL_BRICK_DIM, doctest::Approx(6.0f));
	CHECK_GT(brick_size * 1.51f, limit * depth);
	CHECK_EQ(nextgeo_voxel_brick_limit(1.0f, 0.0f), 0.0f);
}

TEST_CASE("[NextGeo][Cull][Voxels] The main view progressively reveals triangles at the brick size limit") {
	const uint32_t header = nextgeo_voxel_pack_brick_meta(64u, 31u, true);
	CHECK_EQ(nextgeo_voxel_fade_coverage(header), 255u);
	CHECK_EQ(nextgeo_voxel_triangle_fade(0.1f, 0.0f), NEXTGEO_VOXEL_FADE_MAX);
	for (float limit : { 8.0f, 13.5f, 24.0f }) {
		CHECK_EQ(nextgeo_voxel_triangle_fade(0.875f * limit, limit), 0u);
		CHECK_EQ(nextgeo_voxel_triangle_fade(0.9375f * limit, limit), 64u);
		CHECK_EQ(nextgeo_voxel_triangle_fade(limit, limit), NEXTGEO_VOXEL_FADE_MAX);
		uint32_t previous = 255u;
		for (uint32_t i = 0u; i <= 128u; i++) {
			const float width = limit * (0.875f + float(i) / 1024.0f);
			const uint32_t fade = nextgeo_voxel_triangle_fade(width, limit);
			const uint32_t packed = header | (fade << NEXTGEO_VOXEL_FADE_SHIFT);
			CHECK_EQ(packed & ((1u << NEXTGEO_VOXEL_FADE_SHIFT) - 1u), header);
			const uint32_t coverage = nextgeo_voxel_fade_coverage(packed);
			CHECK_LE(coverage, previous);
			CHECK_LE(previous - coverage, 3u);
			previous = coverage;
		}
		CHECK_EQ(previous, 0u);
	}
	// A subpixel step crossing the limit no longer drops an entire group.
	CHECK_EQ(nextgeo_voxel_triangle_fade(23.999f, 24.0f), nextgeo_voxel_triangle_fade(24.018f, 24.0f));
}

TEST_CASE("[NextGeo][Cull] Indirect dispatch group counts") {
	CHECK_EQ(nextgeo_dispatch_group_count(0), 0u);
	CHECK_EQ(nextgeo_dispatch_group_count(1), 1u);
	CHECK_EQ(nextgeo_dispatch_group_count(64), 1u);
	CHECK_EQ(nextgeo_dispatch_group_count(65), 2u);
	CHECK_EQ(nextgeo_dispatch_group_count(4096), 64u);
}

TEST_CASE("[NextGeo][Cull] Instance predicates") {
	using V = RendererVirtualMeshStorage;
	uint32_t flags = V::RECORD_VALID | V::RECORD_VISIBLE;
	CHECK(nextgeo_instance_cullable(flags, 1, 1));
	CHECK_FALSE(nextgeo_instance_cullable(flags, 2, 1));
	CHECK_FALSE(nextgeo_instance_cullable(flags | V::RECORD_HAS_SKELETON, 1, 1));
	CHECK_FALSE(nextgeo_instance_cullable(flags | V::RECORD_HAS_INSTANCE_UNIFORMS, 1, 1));
	CHECK_FALSE(nextgeo_instance_cullable(V::RECORD_VISIBLE, 1, 1));
	CHECK_FALSE(nextgeo_instance_cullable(V::RECORD_VALID, 1, 1));
	CHECK(nextgeo_instance_cullable(flags | V::RECORD_MOVED | V::RECORD_CAST_SHADOW_ON | V::RECORD_RT_STATIC, 1, 1));
	// A layer outside the cull mask is excluded even when everything else passes.
	CHECK_FALSE(nextgeo_instance_cullable(flags, 0x80000000u, 0x00000001u));
}

TEST_CASE("[NextGeo][Cull] Order-independent cut hash") {
	LocalVector<uint64_t> a;
	a.push_back((uint64_t(1) << 32) | 2);
	a.push_back((uint64_t(3) << 32) | 4);
	a.push_back((uint64_t(5) << 32) | 6);
	LocalVector<uint64_t> b;
	b.push_back(a[2]);
	b.push_back(a[0]);
	b.push_back(a[1]);
	CHECK_EQ(nextgeo_cut_hash(a), nextgeo_cut_hash(b));

	LocalVector<uint64_t> c;
	for (uint32_t index = 0; index < a.size(); index++) {
		c.push_back(a[index]);
	}
	c.push_back((uint64_t(7) << 32) | 8);
	CHECK_NE(nextgeo_cut_hash(a), nextgeo_cut_hash(c));
	LocalVector<uint64_t> empty;
	CHECK_EQ(nextgeo_cut_hash(empty), uint64_t(0));
	// A duplicate pair changes the multiset, so the hash differs.
	LocalVector<uint64_t> twice;
	for (uint32_t index = 0; index < a.size(); index++) {
		twice.push_back(a[index]);
	}
	twice.push_back(a[0]);
	CHECK_NE(nextgeo_cut_hash(twice), nextgeo_cut_hash(a));
}

TEST_CASE("[NextGeo][Cull][Shadow] Main vs shadow cast-shadow predicates") {
	using V = RendererVirtualMeshStorage;
	const uint32_t base = V::RECORD_VALID | V::RECORD_VISIBLE;

	// CAST_SHADOW_OFF: drawn in main view, skipped in shadow views.
	CHECK(nextgeo_instance_cullable(base | V::RECORD_CAST_SHADOW_OFF, 1u, 1u));
	CHECK_FALSE(nextgeo_shadow_instance_cullable(base | V::RECORD_CAST_SHADOW_OFF, 1u, 1u));

	// CAST_SHADOW_ON and DOUBLE_SIDED: drawn in both main and shadow views.
	CHECK(nextgeo_instance_cullable(base | V::RECORD_CAST_SHADOW_ON, 1u, 1u));
	CHECK(nextgeo_shadow_instance_cullable(base | V::RECORD_CAST_SHADOW_ON, 1u, 1u));
	CHECK(nextgeo_instance_cullable(base | V::RECORD_CAST_SHADOW_DOUBLE_SIDED, 1u, 1u));
	CHECK(nextgeo_shadow_instance_cullable(base | V::RECORD_CAST_SHADOW_DOUBLE_SIDED, 1u, 1u));

	// CAST_SHADOW_SHADOWS_ONLY: excluded from main view, included in shadow views.
	CHECK_FALSE(nextgeo_instance_cullable(base | V::RECORD_CAST_SHADOW_SHADOWS_ONLY, 1u, 1u));
	CHECK(nextgeo_shadow_instance_cullable(base | V::RECORD_CAST_SHADOW_SHADOWS_ONLY, 1u, 1u));

	// Disqualifying flags and layer masks still exclude shadow instances.
	CHECK_FALSE(nextgeo_shadow_instance_cullable(base | V::RECORD_CAST_SHADOW_ON | V::RECORD_HAS_SKELETON, 1u, 1u));
	CHECK_FALSE(nextgeo_shadow_instance_cullable(base | V::RECORD_CAST_SHADOW_ON | V::RECORD_HAS_INSTANCE_UNIFORMS, 1u, 1u));
	CHECK_FALSE(nextgeo_shadow_instance_cullable(V::RECORD_VALID | V::RECORD_CAST_SHADOW_ON, 1u, 1u));
	CHECK_FALSE(nextgeo_shadow_instance_cullable(V::RECORD_VISIBLE | V::RECORD_CAST_SHADOW_ON, 1u, 1u));
	CHECK_FALSE(nextgeo_shadow_instance_cullable(base | V::RECORD_CAST_SHADOW_ON, 0x2u, 0x1u));
}

TEST_CASE("[NextGeo][Cull][Shadow] Plane conversion and orthographic texel size") {
	// Outward plane x <= 10 (normal=(2,0,0), d=20 before normalization).
	const Plane outward(Vector3(2.0f, 0.0f, 0.0f), 20.0f);
	const Vector4 fp = nextgeo_plane_to_frustum(outward);
	CHECK(Math::is_equal_approx(Vector3(fp.x, fp.y, fp.z).length(), 1.0f));
	const auto eval = [&](const Vector3 &p) {
		return fp.x * p.x + fp.y * p.y + fp.z * p.z + fp.w;
	};
	CHECK_GT(eval(Vector3(9.5f, 3.0f, -4.0f)), 0.0f); // inside
	CHECK(Math::is_zero_approx(eval(Vector3(10.0f, 0.0f, 0.0f)))); // on plane
	CHECK_LT(eval(Vector3(10.5f, 0.0f, 0.0f)), 0.0f); // outside

	// Square 4-split directional tile: 2048x2048 over 100m x 100m -> 1 texel = 100/2048 m.
	const Projection ortho_sq = Projection::create_orthogonal(-50.0f, 50.0f, -50.0f, 50.0f, 0.0f, 500.0f);
	CHECK(Math::is_equal_approx(nextgeo_ortho_inv_texel_size(Size2i(2048, 2048), ortho_sq), 2048.0f / 100.0f));

	// Non-square 2-split directional tile: 4096x2048 over 100m x 100m -> conservative MIN(inv_tx, inv_ty).
	CHECK(Math::is_equal_approx(nextgeo_ortho_inv_texel_size(Size2i(4096, 2048), ortho_sq), 2048.0f / 100.0f));
}

TEST_CASE("[NextGeo][Cull][Shadow] Shadow projected error across light types at 1.0 texel") {
	// 1. Orthographic directional split: distance-invariant.
	const Projection ortho = Projection::create_orthogonal(-50.0f, 50.0f, -50.0f, 50.0f, 0.0f, 500.0f);
	const uint32_t ortho_flags = NEXTGEO_CUT_FLAG_SHADOW_VIEW | NEXTGEO_CUT_FLAG_ORTHOGRAPHIC;
	const float one_texel_world = 100.0f / 2048.0f;
	const float err_near = nextgeo_shadow_projected_error(Vector3(0.0f, 0.0f, -5.0f), 1.0f, one_texel_world, Transform3D(), Vector3(), 1.0f, Size2i(2048, 2048), ortho, ortho_flags);
	const float err_far = nextgeo_shadow_projected_error(Vector3(0.0f, 0.0f, -350.0f), 1.0f, one_texel_world, Transform3D(), Vector3(), 1.0f, Size2i(2048, 2048), ortho, ortho_flags);
	CHECK(Math::is_equal_approx(err_near, 1.0f));
	CHECK(Math::is_equal_approx(err_far, 1.0f));
	CHECK(nextgeo_cut_passes(err_near, 1.0f));
	const Transform3D scaled2(Basis().scaled(Vector3(2.0f, 2.0f, 2.0f)), Vector3());
	const float err_scaled = nextgeo_shadow_projected_error(Vector3(0.0f, 0.0f, -5.0f), 1.0f, one_texel_world, scaled2, Vector3(), 1.0f, Size2i(2048, 2048), ortho, ortho_flags);
	CHECK(Math::is_equal_approx(err_scaled, 2.0f));
	CHECK_FALSE(nextgeo_cut_passes(err_scaled, 1.0f));

	// 2. Perspective spot / cubemap face (90 deg FOV -> abs(P[1][1]) == 1.0), including negative Y-flipped P[1][1].
	Projection cube_proj = Projection::create_perspective(90.0f, 1.0f, 0.025f, 50.0f);
	cube_proj.columns[1][1] = -cube_proj.columns[1][1];
	const uint32_t persp_flags = NEXTGEO_CUT_FLAG_SHADOW_VIEW;
	// At center z = -10.5 with sphere radius 0.5 -> d = 10.0, tile = 512 -> inv_texel = 256 / 10 = 25.6.
	const float persp_err = nextgeo_shadow_projected_error(Vector3(0.0f, 0.0f, -10.5f), 0.5f, 10.0f / 256.0f, Transform3D(), Vector3(), 1.0f, Size2i(512, 512), cube_proj, persp_flags, 0.025f);
	CHECK(Math::is_equal_approx(persp_err, 1.0f));
	CHECK(nextgeo_cut_passes(persp_err, 1.0f));

	// 3. Dual-paraboloid omni / area hemisphere (identity Projection(), conservative 0.5 * H / d).
	const uint32_t dp_flags = NEXTGEO_CUT_FLAG_SHADOW_VIEW | NEXTGEO_CUT_FLAG_DUAL_PARABOLOID;
	const float dp_err = nextgeo_shadow_projected_error(Vector3(10.5f, 0.0f, 0.0f), 0.5f, 10.0f / 255.0f, Transform3D(), Vector3(), 1.0f, Size2i(510, 510), Projection(), dp_flags, 0.025f);
	CHECK(Math::is_equal_approx(dp_err, 1.0f));
	CHECK(nextgeo_cut_passes(dp_err, 1.0f));

	// 4. Sentinel parent error (>= 3.4e38) never passes the 1.0-texel cut budget.
	const float sentinel_err = nextgeo_shadow_projected_error(Vector3(0.0f, 0.0f, -10.0f), 1.0f, 3.4e38f, Transform3D(), Vector3(), 1.0f, Size2i(512, 512), cube_proj, persp_flags, 0.025f);
	CHECK_FALSE(nextgeo_cut_passes(sentinel_err, 1.0f));
}

TEST_CASE("[NextGeo][Cull] Mirrored instance transforms keep positive projected error and MultiMesh visibility") {
	const Projection persp = Projection::create_perspective(90.0f, 1.0f, 0.1f, 100.0f);
	const Projection ortho = Projection::create_orthogonal(-50.0f, 50.0f, -50.0f, 50.0f, 0.0f, 500.0f);
	const uint32_t ortho_flags = NEXTGEO_CUT_FLAG_SHADOW_VIEW | NEXTGEO_CUT_FLAG_ORTHOGRAPHIC;

	const Transform3D mirrored_uniform(Basis().scaled(Vector3(-1.0f, 1.0f, 1.0f)), Vector3(0.0f, 0.0f, -10.0f));
	const Transform3D mirrored_nonuniform(Basis().scaled(Vector3(-1.0f, 4.0f, 1.0f)), Vector3(0.0f, 0.0f, -10.0f));
	const Transform3D positive_nonuniform(Basis().scaled(Vector3(1.0f, 4.0f, 1.0f)), Vector3(0.0f, 0.0f, -10.0f));

	const float err_m1 = nextgeo_projected_error(Vector3(), 1.0f, mirrored_uniform, Vector3(), 1.0f, 1080.0f, persp);
	const float err_m4 = nextgeo_projected_error(Vector3(), 1.0f, mirrored_nonuniform, Vector3(), 1.0f, 1080.0f, persp);
	const float err_p4 = nextgeo_projected_error(Vector3(), 1.0f, positive_nonuniform, Vector3(), 1.0f, 1080.0f, persp);
	CHECK(err_m1 > 0.0f);
	CHECK(Math::is_equal_approx(err_m4, err_p4));

	const float sh_m4 = nextgeo_shadow_projected_error(Vector3(), 1.0f, 1.0f, mirrored_nonuniform, Vector3(), 1.0f, Size2i(2048, 2048), ortho, ortho_flags);
	const float sh_p4 = nextgeo_shadow_projected_error(Vector3(), 1.0f, 1.0f, positive_nonuniform, Vector3(), 1.0f, Size2i(2048, 2048), ortho, ortho_flags);
	CHECK(sh_m4 > 0.0f);
	CHECK(Math::is_equal_approx(sh_m4, sh_p4));

	// Mirrored MultiMesh element must keep RECORD_VISIBLE and positive max_scale in world_aabb_min[3].
	RendererVirtualMeshStorage::Record parent = {};
	parent.flags = RendererVirtualMeshStorage::RECORD_VALID | RendererVirtualMeshStorage::RECORD_VISIBLE | RendererVirtualMeshStorage::RECORD_MULTIMESH_PARENT;
	parent.transform[0][0] = 1.0f;
	parent.transform[1][1] = 1.0f;
	parent.transform[2][2] = 1.0f;
	parent.prev_transform[0][0] = 1.0f;
	parent.prev_transform[1][1] = 1.0f;
	parent.prev_transform[2][2] = 1.0f;
	RendererVirtualMeshStorage::InstanceAttributes parent_attr = {};
	const float elem_cur[12] = { -1.0f, 0.0f, 0.0f, 2.0f, 0.0f, 3.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f };
	RendererVirtualMeshStorage::Record out_rec = {};
	RendererVirtualMeshStorage::InstanceAttributes out_attr = {};
	RendererVirtualMeshStorage::build_multimesh_element_record_cpu(
			parent, parent_attr, 0u, 0u, elem_cur, elem_cur,
			0u, 0u, false, false, true, AABB(Vector3(-1, -1, -1), Vector3(2, 2, 2)), out_rec, out_attr);
	CHECK((out_rec.flags & RendererVirtualMeshStorage::RECORD_VISIBLE) != 0u);
	CHECK(Math::is_equal_approx(out_rec.world_aabb_min[3], 3.0f));
}

TEST_CASE("[NextGeo][Cull] Adaptive overflow error backoff and recovery") {
	uint32_t calm = 0;
	float scale = 1.0f;

	// Normal frames with zero overflow stay strictly at 1.0.
	scale = nextgeo_update_adaptive_error_scale(scale, calm, 0u, 0.80f);
	CHECK(Math::is_equal_approx(scale, 1.0f));
	CHECK_EQ(calm, 0u);

	// Queue overflow backs off multiplicatively and resets calm counter.
	scale = nextgeo_update_adaptive_error_scale(scale, calm, 128u, 1.0f);
	CHECK(Math::is_equal_approx(scale, 1.5f));
	CHECK_EQ(calm, 0u);
	scale = nextgeo_update_adaptive_error_scale(scale, calm, 4u, 1.0f);
	CHECK(Math::is_equal_approx(scale, 2.25f));

	// Near-saturation utilization (>= 0.85) without overflow holds the backed-off scale steady (no oscillation).
	for (int i = 0; i < 12; i++) {
		scale = nextgeo_update_adaptive_error_scale(scale, calm, 0u, 0.90f);
	}
	CHECK(Math::is_equal_approx(scale, 2.25f));
	CHECK_EQ(calm, 0u);

	// Moderate-high utilization (< 0.85, e.g. dense forests after cold-start backoff) recovers smoothly.
	const float before_mod = scale;
	for (int i = 0; i < 12; i++) {
		scale = nextgeo_update_adaptive_error_scale(scale, calm, 0u, 0.78f);
	}
	CHECK_LT(scale, before_mod);

	// Low utilization (< 0.60) recovers smoothly all the way back down to 1.0.
	for (int i = 0; i < 64; i++) {
		scale = nextgeo_update_adaptive_error_scale(scale, calm, 0u, 0.30f);
	}
	CHECK(Math::is_equal_approx(scale, 1.0f));

	// Scale is clamped at the upper safety bound (32.0).
	scale = 30.0f;
	scale = nextgeo_update_adaptive_error_scale(scale, calm, 1u, 1.0f);
	CHECK(Math::is_equal_approx(scale, 32.0f));
}

TEST_CASE("[NextGeo][Cull] A gradual camera move leaves room for the next cluster cut") {
	// Drive the feedback with a slowly increasing triangle footprint, then
	// reverse the move. Dropping clusters even for one frame opens holes.
	float scale = 1.0f;
	uint32_t calm = 0;
	uint32_t dropped = 0;
	uint32_t changes = 0;
	for (int frame = 0; frame <= 240; frame++) {
		const float demand = 0.80f + float(MIN(frame, 240 - frame)) * 0.003f;
		const float utilization = demand / scale;
		const uint32_t overflow = utilization > 1.0f ? 1u : 0u;
		dropped += overflow;
		const float next = nextgeo_update_adaptive_error_scale(scale, calm, overflow, utilization);
		changes += !Math::is_equal_approx(scale, next) ? 1u : 0u;
		scale = next;
	}
	CHECK_EQ(dropped, 0u);
	CHECK_GT(changes, 0u);
	CHECK_LT(changes, 20u);
	CHECK(Math::is_equal_approx(scale, 1.0f));

	// A 12% recovery step at 84.9% usage can consume all the available
	// headroom. Approach the requested detail in smaller steps here.
	scale = 1.6f;
	calm = 0;
	for (int frame = 0; frame < 6; frame++) {
		scale = nextgeo_update_adaptive_error_scale(scale, calm, 0u, 0.849f);
	}
	CHECK_GT(scale, 1.5f);
	CHECK_LT(scale, 1.6f);

	// Only cluster pressure predicts a preventable draw-list overflow.
	calm = 5;
	CHECK_EQ(nextgeo_update_adaptive_error_scale(1.0f, calm, 0u, 0.50f, 0.99f), 1.0f);
	CHECK_EQ(calm, 0u);
	CHECK_EQ(nextgeo_update_adaptive_error_scale(1.3f, calm, 0u, 0.50f, 0.99f), 1.3f);
	CHECK_EQ(calm, 0u);
	CHECK_GT(nextgeo_update_adaptive_error_scale(1.0f, calm, 0u, 0.96f), 1.0f);
	CHECK_EQ(nextgeo_update_adaptive_error_scale(31.5f, calm, 0u, 0.98f), 32.0f);
}

TEST_CASE("[NextGeo][Cull] A box partly off screen is hidden only when no point of it on screen lies in front") {
	// A model of nextgeo_local_aabb_hiz_occluded() against every pixel its box covers. The depth buffer holds near and far tiles
	// and single far pixels, which a mip one level too fine misses. The shader itself is compared as text in the next case.
	RandomPCG rng(20261225);
	uint32_t hidden_count = 0;
	uint32_t hidden_off_screen = 0;
	uint32_t wrong = 0;
	const Size2i sizes[] = { Size2i(256, 144), Size2i(317, 179), Size2i(131, 233) };
	for (const Size2i &size : sizes) {
		for (int ortho = 0; ortho < 2; ortho++) {
			const real_t aspect = real_t(size.x) / size.y;
			Projection correction;
			correction.set_depth_correction(false, true, true); // Reversed Z in 0..1.
			const Projection proj = correction * (ortho ? Projection::create_orthogonal(-20.0 * aspect, 20.0 * aspect, -20.0, 20.0, 0.1, 200.0) : Projection::create_perspective(60.0, aspect, 0.1, 200.0));
			auto depth_at = [&](real_t p_distance) {
				const Vector4 clip = proj.xform(Vector4(0, 0, -p_distance, 1));
				return float(clip.z / clip.w);
			};
			// Mips as hiz_pyramid.glsl builds them: level 0 is half the size and every texel keeps the farthest depth it covers.
			LocalVector<LocalVector<float>> mips;
			LocalVector<Size2i> mip_sizes;
			LocalVector<float> depth;
			depth.resize(size.x * size.y);
			for (int y = 0; y < size.y; y++) {
				for (int x = 0; x < size.x; x++) {
					depth[y * size.x + x] = depth_at((x / 48 + y / 48) % 5 == 0 || (x % 37 == 5 && y % 41 == 7) ? 120.0 : 12.0);
				}
			}
			Size2i from = size;
			for (const LocalVector<float> *source = &depth; mips.is_empty() || from.x > 1 || from.y > 1;) {
				const Size2i to(MAX(from.x / 2, 1), MAX(from.y / 2, 1));
				LocalVector<float> level;
				level.resize(to.x * to.y);
				for (int y = 0; y < to.y; y++) {
					for (int x = 0; x < to.x; x++) {
						float farthest = 1.0f;
						for (int sy = y * from.y / to.y; sy < MIN(((y + 1) * from.y + to.y - 1) / to.y, from.y); sy++) {
							for (int sx = x * from.x / to.x; sx < MIN(((x + 1) * from.x + to.x - 1) / to.x, from.x); sx++) {
								farthest = MIN(farthest, (*source)[sy * from.x + sx]);
							}
						}
						level[y * to.x + x] = farthest;
					}
				}
				mips.push_back(level);
				mip_sizes.push_back(to);
				source = &mips[mips.size() - 1];
				from = to;
			}
			for (uint32_t i = 0; i < 4000; i++) {
				const Vector3 center(rng.random(-30.0, 30.0), rng.random(-25.0, 25.0), -rng.random(2.0, 150.0));
				const Vector3 half(rng.random(0.02, 4.0), rng.random(0.02, 4.0), rng.random(0.02, 4.0));
				Vector2 uv_min(1e20, 1e20);
				Vector2 uv_max(-1e20, -1e20);
				float nearest = 0.0f;
				bool bounded = true;
				for (int c = 0; c < 8; c++) {
					const Vector3 corner = center + half * Vector3(c & 1 ? 1 : -1, c & 2 ? 1 : -1, c & 4 ? 1 : -1);
					const Vector4 clip = proj.xform(Vector4(corner.x, corner.y, corner.z, 1));
					bounded = bounded && clip.w > 0.0 && clip.z < clip.w;
					const Vector2 uv = Vector2(clip.x, clip.y) / clip.w * 0.5 + Vector2(0.5, 0.5);
					uv_min = uv_min.min(uv);
					uv_max = uv_max.max(uv);
					nearest = MAX(nearest, float(clip.z / clip.w));
				}
				if (!bounded || uv_max.x <= 0 || uv_max.y <= 0 || uv_min.x >= 1 || uv_min.y >= 1) {
					continue; // Never hidden.
				}
				const bool off_screen = uv_min.x < 0 || uv_min.y < 0 || uv_max.x > 1 || uv_max.y > 1;
				uv_min = uv_min.max(Vector2());
				uv_max = uv_max.min(Vector2(1, 1));
				const Vector2 span = (uv_max - uv_min) * Vector2(size) * 0.5;
				const uint32_t mip = MIN(uint32_t(Math::ceil(Math::log2(MAX(MAX(span.x, span.y), real_t(1.0))))), mips.size() - 1);
				float stored = 1.0f;
				for (int tap = 0; tap < 4; tap++) {
					const Vector2 uv(tap & 1 ? uv_max.x : uv_min.x, tap & 2 ? uv_max.y : uv_min.y);
					const int tx = CLAMP(int(uv.x * mip_sizes[mip].x), 0, mip_sizes[mip].x - 1);
					const int ty = CLAMP(int(uv.y * mip_sizes[mip].y), 0, mip_sizes[mip].y - 1);
					stored = MIN(stored, mips[mip][ty * mip_sizes[mip].x + tx]);
				}
				if (!(nearest * (1.0f + 1e-5f) < stored)) {
					continue;
				}
				hidden_count++;
				hidden_off_screen += off_screen ? 1 : 0;
				bool in_front = false;
				for (int y = int(uv_min.y * size.y); y < MIN(int(Math::ceil(uv_max.y * size.y)), size.y); y++) {
					for (int x = int(uv_min.x * size.x); x < MIN(int(Math::ceil(uv_max.x * size.x)), size.x); x++) {
						in_front = in_front || nearest >= depth[y * size.x + x];
					}
				}
				wrong += in_front ? 1 : 0;
			}
		}
	}
	CHECK_EQ(wrong, 0u);
	CHECK_GT(hidden_count, 1000u);
	CHECK_GT(hidden_off_screen, 50u);
}

TEST_CASE("[NextGeo][Cull] Conservative Hi-Z occlusion keeps near/eye-plane straddling boxes and NPOT mips") {
	// Verify shader contracts in instance_cull.glsl, cluster_cull.glsl, and hiz_pyramid.glsl.
	const String instance_src = FileAccess::get_file_as_string("servers/rendering/renderer_rd/shaders/nextgeo/instance_cull.glsl");
	REQUIRE_FALSE(instance_src.is_empty());
	CHECK(instance_src.contains("if (clip.w <= 0.0 || clip.z >= clip.w)"));
	CHECK(instance_src.contains("float mip = ceil(log2(max(max(size.x, size.y), 1.0)));"));
	CHECK_FALSE(instance_src.contains("floor(log2(max(max(size.x, size.y), 1.0)))"));

	const String cluster_src = FileAccess::get_file_as_string("servers/rendering/renderer_rd/shaders/nextgeo/cluster_cull.glsl");
	REQUIRE_FALSE(cluster_src.is_empty());
	CHECK(cluster_src.contains("if (clip.w <= 0.0 || clip.z >= clip.w)"));
	CHECK(cluster_src.contains("float mip = ceil(log2(max(max(sz.x, sz.y), 1.0)));"));
	// Each phase asks a Hi-Z with the transform and the view that Hi-Z was drawn with.
	CHECK(cluster_src.contains("nextgeo_local_aabb_hiz_occluded(p_record.prev_transform, p_lmin - expand, p_lmax + expand, cull.prev_view_proj)"));
	CHECK(cluster_src.contains("nextgeo_local_aabb_hiz_occluded(p_record.transform, p_lmin - expand, p_lmax + expand, cull.view_proj)"));
	// Page requests and the used report follow the same rule, or a still view swaps pages for good.
	CHECK(cluster_src.contains("!refined_group_shows(record, mesh, child_g)"));
	CHECK(cluster_src.contains("atomicMax(page_requests.data[4u + page_slot], floatBitsToUint(group_px_err));"));

	const String cull_inc_src = FileAccess::get_file_as_string("servers/rendering/renderer_rd/shaders/nextgeo/nextgeo_cull_inc.glsl");
	REQUIRE_FALSE(cull_inc_src.is_empty());
	CHECK(cull_inc_src.contains("if (clip.w <= 0.0 || clip.z >= clip.w)"));
	CHECK(cull_inc_src.contains("float mip = ceil(log2(max(max(sz.x, sz.y), 1.0)));"));
	CHECK(cull_inc_src.contains("if (any(lessThanEqual(uv_max, vec2(0.0))) || any(greaterThanEqual(uv_min, vec2(1.0))))"));
	CHECK(cull_inc_src.contains("uv_min = max(uv_min, vec2(0.0));"));
	CHECK(cull_inc_src.contains("uv_max = min(uv_max, vec2(1.0));"));
	CHECK(cull_inc_src.contains("occ = min(occ, textureLod(hiz_prev, uv, mip).r);"));
	CHECK(cull_inc_src.contains("return nearest_depth * (1.0 + 1e-5) < occ;"));

	const String hiz_src = FileAccess::get_file_as_string("servers/rendering/renderer_rd/shaders/nextgeo/hiz_pyramid.glsl");
	REQUIRE_FALSE(hiz_src.is_empty());
	CHECK(hiz_src.contains("uvec2 src_begin = (coord * params.source_size) / params.target_size;"));
	CHECK(hiz_src.contains("uvec2 src_end = min(((coord + uvec2(1u)) * params.source_size + params.target_size - uvec2(1u)) / params.target_size, params.source_size);"));

	// Verify the conservative NPOT reduction covers every source texel on odd dimensions
	// (e.g. 1280x720 -> 80x45 -> 40x22, 1920x1080 -> 240x135 -> 120x67 -> 60x33) and stays
	// exact 2x2 on even dimensions.
	const uint32_t odd_cases[][2] = { { 45u, 22u }, { 135u, 67u }, { 67u, 33u }, { 33u, 16u }, { 15u, 7u }, { 5u, 2u } };
	for (const auto &c : odd_cases) {
		const uint32_t s = c[0];
		const uint32_t t = c[1];
		Vector<bool> covered;
		covered.resize(s);
		covered.fill(false);
		for (uint32_t coord = 0; coord < t; coord++) {
			const uint32_t b = (coord * s) / t;
			const uint32_t e = MIN(((coord + 1u) * s + t - 1u) / t, s);
			CHECK_GT(e, b);
			CHECK_LE(e - b, 3u);
			for (uint32_t x = b; x < e; x++) {
				covered.write[x] = true;
			}
		}
		for (uint32_t x = 0; x < s; x++) {
			CHECK(covered[x]);
		}
	}
	for (uint32_t coord = 0; coord < 640u; coord++) {
		const uint32_t b = (coord * 1280u) / 640u;
		const uint32_t e = MIN(((coord + 1u) * 1280u + 639u) / 640u, 1280u);
		CHECK_EQ(b, coord * 2u);
		CHECK_EQ(e, coord * 2u + 2u);
	}
}

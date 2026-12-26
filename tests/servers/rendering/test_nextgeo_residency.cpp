/**************************************************************************/
/*  test_nextgeo_residency.cpp                                            */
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

TEST_FORCE_LINK(test_nextgeo_residency)

#ifndef _3D_DISABLED

#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/resource_format_ngm.h"
#include "core/math/random_pcg.h"
#include "core/os/os.h"
#include "scene/resources/3d/importer_mesh.h"
#include "scene/resources/3d/primitive_meshes.h"
#include "scene/resources/3d/virtual_geometry_data.h"
#include "scene/resources/mesh.h"
#include "servers/rendering/renderer_rd/effects/tsr_presets.h"
#include "servers/rendering/rendering_server.h"
#include "servers/rendering/rendering_server_globals.h"
#include "servers/rendering/storage/virtual_mesh_storage.h"
#include "tests/test_utils.h"

#include "modules/modules_enabled.gen.h"
#ifdef MODULE_NEXTGEO_ENABLED
#include "modules/nextgeo/nextgeo_cut.h"
#include "modules/nextgeo/nextgeo_dag_builder.h"
#endif

namespace TestNextGeoResidency {

class MockVirtualMeshStorage : public RendererVirtualMeshStorage {
public:
	uint32_t page_uploads = 0;
	uint32_t residency_uploads = 0;
	uint32_t cluster_uploads = 0;
	uint32_t page_resizes = 0;
	uint32_t largest_arena = UINT32_MAX;

	bool page_is_staged(RID p_mesh, uint32_t p_page_id) const { return staged_pages.has({ p_mesh, p_page_id }); }
	uint32_t page_read_count() const { return get_recorded_io_delays_usec().size(); }
	// Reads under way look unfinished until release_reads(). Call it right after the flush() that started them.
	void hold_reads() {
		for (IOWorkerBatch *batch : active_batches) {
			if (batch->task_id != WorkerThreadPool::INVALID_TASK_ID && WorkerThreadPool::get_singleton() != nullptr) {
				WorkerThreadPool::get_singleton()->wait_for_task_completion(batch->task_id);
				batch->task_id = WorkerThreadPool::INVALID_TASK_ID;
			}
			batch->done.clear();
		}
	}
	void release_reads() {
		for (IOWorkerBatch *batch : active_batches) {
			batch->done.set();
		}
	}

protected:
	void _upload_records(uint32_t p_first, uint32_t p_count) override {
		(void)p_first;
		(void)p_count;
	}
	void _upload_mesh_records(uint32_t p_first, uint32_t p_count) override {
		(void)p_first;
		(void)p_count;
	}
	bool _resize_dag(uint32_t p_bytes) override {
		(void)p_bytes;
		return true;
	}
	bool _resize_pages(uint32_t p_bytes) override {
		page_resizes++;
		return p_bytes <= largest_arena;
	}
	void _upload_pages(uint32_t p_offset, const uint8_t *p_data, uint32_t p_size) override {
		(void)p_offset;
		(void)p_data;
		if (p_size > 0) {
			page_uploads++;
		}
	}
	bool _resize_clusters(uint32_t p_bytes) override {
		(void)p_bytes;
		return true;
	}
	void _upload_clusters(uint32_t p_offset, const uint8_t *p_data, uint32_t p_size) override {
		(void)p_offset;
		(void)p_data;
		if (p_size > 0) {
			cluster_uploads++;
		}
	}
	bool _resize_residency(uint32_t p_bytes) override {
		(void)p_bytes;
		return true;
	}
	void _upload_residency(uint32_t p_offset, const uint8_t *p_data, uint32_t p_size) override {
		(void)p_offset;
		(void)p_data;
		if (p_size > 0) {
			residency_uploads++;
		}
	}
};

static RID make_test_rid(uint64_t p_id) {
	return RID::from_uint64(p_id);
}

static Vector<uint8_t> make_synthetic_raw_page(int32_t p_refined_group, float p_group_error = 8.0f) {
	// 1 cluster, 3 vertices (stride 3 floats = 36 bytes), 1 triangle (3 bytes), 0 skin bytes.
	// Total raw size = 16 + 80 + 36 + 3 = 135 bytes.
	Vector<uint8_t> raw;
	raw.resize(135);
	memset(raw.ptrw(), 0, raw.size());
	uint32_t hdr[4] = { 1u, 3u, 1u, 0u };
	memcpy(raw.ptrw(), hdr, sizeof(hdr));

	uint8_t *rec = raw.ptrw() + 16;
	const float sphere[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	const float parent_err = 1.0e30f;
	memcpy(rec + 0, sphere, sizeof(sphere));
	memcpy(rec + 20, sphere, sizeof(sphere));
	memcpy(rec + 36, &p_group_error, sizeof(float));
	memcpy(rec + 40, sphere, sizeof(sphere));
	memcpy(rec + 56, &parent_err, sizeof(float));
	memcpy(rec + 60, &p_refined_group, sizeof(int32_t));
	rec[76] = 3u; // vertex_count
	rec[77] = 1u; // triangle_count

	uint8_t *tris = raw.ptrw() + 16 + 80 + 36;
	tris[0] = 0u;
	tris[1] = 1u;
	tris[2] = 2u;
	return raw;
}

static Vector<uint8_t> make_synthetic_dag_header(const LocalVector<uint32_t> &p_group_pages) {
	const uint32_t group_count = p_group_pages.size();
	const uint32_t bvh_count = 1u;
	Vector<uint8_t> dag;
	dag.resize(int(8u + group_count * 60u + bvh_count * 80u));
	memset(dag.ptrw(), 0, dag.size());
	memcpy(dag.ptrw() + 0, &group_count, sizeof(uint32_t));
	memcpy(dag.ptrw() + 4, &bvh_count, sizeof(uint32_t));

	for (uint32_t g = 0; g < group_count; g++) {
		uint8_t *grp = dag.ptrw() + 8u + g * 60u;
		const uint32_t cluster_offset = g;
		const uint32_t cluster_count = 1u;
		const uint32_t page_id = p_group_pages[g];
		const uint32_t depth = g == 0 ? (group_count - 1u) : (group_count - 1u - g);
		const float sphere[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
		const float parent_err = g == 0 ? 3.402823466e+38f : 16.0f;
		memcpy(grp + 0, &cluster_offset, sizeof(uint32_t));
		memcpy(grp + 4, &cluster_count, sizeof(uint32_t));
		memcpy(grp + 8, &page_id, sizeof(uint32_t));
		memcpy(grp + 12, &depth, sizeof(uint32_t));
		memcpy(grp + 16, sphere, sizeof(sphere));
		memcpy(grp + 32, &parent_err, sizeof(float));
	}

	uint8_t *node = dag.ptrw() + 8u + group_count * 60u;
	const float root_sphere[4] = { 0.0f, 0.0f, 0.0f, 2.0f };
	const float root_err = 3.402823466e+38f;
	const uint32_t child_count = MIN(group_count, 8u);
	memcpy(node + 0, root_sphere, sizeof(root_sphere));
	memcpy(node + 16, &root_err, sizeof(float));
	memcpy(node + 44, &child_count, sizeof(uint32_t));
	for (uint32_t c = 0; c < child_count; c++) {
		const uint32_t leaf = 0x80000000u | c;
		memcpy(node + 48u + c * 4u, &leaf, sizeof(uint32_t));
	}
	return dag;
}

#ifdef MODULE_NEXTGEO_ENABLED
static NextGeoBuildOutput build_multipage_wavy_dag() {
	const int nx = 72;
	const int nz = 72;
	NextGeoSurfaceInput surface;
	surface.eligible = true;
	surface.positions.resize((nx + 1) * (nz + 1));
	surface.normals.resize((nx + 1) * (nz + 1));
	surface.uv0.resize((nx + 1) * (nz + 1));
	for (int z = 0; z <= nz; z++) {
		for (int x = 0; x <= nx; x++) {
			const int idx = z * (nx + 1) + x;
			const float fx = (float(x) / float(nx) - 0.5f) * 12.0f;
			const float fz = (float(z) / float(nz) - 0.5f) * 12.0f;
			const float fy = 0.45f * Math::sin(fx * 1.1f) * Math::cos(fz * 0.9f);
			surface.positions.write[idx] = Vector3(fx, fy, fz);
			surface.normals.write[idx] = Vector3(0.0f, 1.0f, 0.0f);
			surface.uv0.write[idx] = Vector2(float(x) / float(nx), float(z) / float(nz));
		}
	}
	surface.indices.resize(nx * nz * 6);
	int w = 0;
	for (int z = 0; z < nz; z++) {
		for (int x = 0; x < nx; x++) {
			const int i0 = z * (nx + 1) + x;
			const int i1 = i0 + 1;
			const int i2 = i0 + (nx + 1);
			const int i3 = i2 + 1;
			surface.indices.write[w++] = i0;
			surface.indices.write[w++] = i1;
			surface.indices.write[w++] = i2;
			surface.indices.write[w++] = i1;
			surface.indices.write[w++] = i3;
			surface.indices.write[w++] = i2;
		}
	}

	NextGeoBuildInput input;
	input.surfaces.push_back(surface);
	// 16 KiB pages hold ~2 full clusters, guaranteeing a deep multi-page DAG.
	input.page_size = 16u * 1024u;
	input.use_threads = true;

	NextGeoBuildOutput dag;
	const Error err = nextgeo_build_dag(input, dag);
	REQUIRE_EQ(err, OK);
	return dag;
}

static float shader_projected_error_f32(const float p_sphere[4], float p_error, const Vector3 &p_eye, float p_scale, float p_znear, float p_height, float p_p11, float p_lod_bias, float p_tau) {
	if (p_error >= 3.4e38f) {
		return p_tau + 1.0f;
	}
	const Vector3 center(p_sphere[0] * p_scale, p_sphere[1] * p_scale, p_sphere[2] * p_scale);
	const float radius = p_sphere[3] * p_scale;
	const float dist = MAX(center.distance_to(p_eye) - radius, p_znear);
	return p_error * p_scale * 0.5f * p_height * p_p11 / dist * p_lod_bias;
}
#endif // MODULE_NEXTGEO_ENABLED

// Root 0 -> leaf 1.
static void make_pair_mesh(MockVirtualMeshStorage &r_storage, RID p_mesh) {
	LocalVector<uint32_t> groups;
	groups.push_back(0u);
	groups.push_back(1u);
	Vector<Vector<uint8_t>> pages;
	pages.push_back(make_synthetic_raw_page(1));
	pages.push_back(make_synthetic_raw_page(-1, 0.0f));
	LocalVector<LocalVector<uint32_t>> parents;
	parents.resize(2u);
	parents[1].push_back(0u);
	RenderingServerTypes::VirtualGeometryDesc desc;
	desc.dag_header = make_synthetic_dag_header(groups);
	desc.root_pages.push_back(pages[0]);
	desc.eligible_surface_mask = 1u;
	desc.vertex_layout = 1u;
	desc.page_size = 256u;
	desc.page_count = 2u;
	r_storage.mesh_set_in_memory_pages(p_mesh, pages);
	r_storage.mesh_set_virtual_geometry(p_mesh, desc);
	r_storage.mesh_set_page_parents(p_mesh, parents);
}

// Root 0 -> leaves 1 to p_pages - 1, or with p_chain root 0 -> page 1 -> page 2 and so on.
static void make_fan_mesh(MockVirtualMeshStorage &r_storage, RID p_mesh, uint32_t p_pages, bool p_chain = false) {
	LocalVector<uint32_t> groups;
	Vector<Vector<uint8_t>> pages;
	LocalVector<LocalVector<uint32_t>> parents;
	pages.resize(int(p_pages));
	parents.resize(p_pages);
	for (uint32_t p = 0; p < p_pages; p++) {
		const bool leaf = p_chain ? p + 1u == p_pages : p > 0u;
		groups.push_back(p);
		pages.write[int(p)] = leaf ? make_synthetic_raw_page(-1, 0.0f) : make_synthetic_raw_page(int32_t(p) + 1);
		if (p > 0u) {
			parents[p].push_back(p_chain ? p - 1u : 0u);
		}
	}
	RenderingServerTypes::VirtualGeometryDesc desc;
	desc.dag_header = make_synthetic_dag_header(groups);
	desc.root_pages.push_back(pages[0]);
	desc.eligible_surface_mask = 1u;
	desc.vertex_layout = 1u;
	desc.page_size = 256u;
	desc.page_count = p_pages;
	r_storage.mesh_set_in_memory_pages(p_mesh, pages);
	r_storage.mesh_set_virtual_geometry(p_mesh, desc);
	r_storage.mesh_set_page_parents(p_mesh, parents);
}

// One frame of a view that sees each page listed for a mesh at its error: a resident page is reported, a missing one is
// requested. Meshes are listed in the order they were registered in.
struct SeenPage {
	uint32_t mesh_index = 0;
	uint32_t page_id = 0;
	float px_error = 0.0f;
};
static void view_frame(MockVirtualMeshStorage &r_storage, const LocalVector<RID> &p_meshes, const LocalVector<SeenPage> &p_seen, bool p_finish_reads = true) {
	LocalVector<float> errors;
	errors.resize_initialized(r_storage.get_page_slot_count());
	LocalVector<RendererVirtualMeshStorage::PageRequest> requests;
	for (const SeenPage &seen : p_seen) {
		const uint32_t slot = r_storage.mesh_get_page_slot(p_meshes[seen.mesh_index], seen.page_id);
		if (slot < errors.size()) {
			errors[slot] = seen.px_error;
		} else {
			requests.push_back({ seen.mesh_index, seen.page_id, true, 5.0f, seen.px_error });
		}
	}
	r_storage.begin_frame();
	r_storage.touch_used_page_slots(errors.ptr(), errors.size());
	r_storage.submit_page_requests(requests.ptr(), requests.size(), true);
	r_storage.flush();
	if (p_finish_reads) {
		r_storage.wait_for_streaming_tasks();
	}
}

} // namespace TestNextGeoResidency

#ifdef MODULE_NEXTGEO_ENABLED
TEST_CASE("[NextGeo][Residency] 10k random parent-closed resident page sets produce valid partitions") {
	using namespace TestNextGeoResidency;

	const NextGeoBuildOutput dag = build_multipage_wavy_dag();
	REQUIRE(dag.pages.size() >= 16);
	REQUIRE(dag.pages.size() > dag.root_page_count);
	REQUIRE(dag.dag_depth >= 3);

	const uint32_t page_count = dag.pages.size();
	const uint32_t group_count = dag.groups.size();

	LocalVector<LocalVector<uint32_t>> group_pages;
	group_pages.resize(group_count);
	for (uint32_t g = 0; g < group_count; g++) {
		group_pages[g].push_back(dag.groups[g].page_id);
	}

	LocalVector<LocalVector<uint32_t>> page_parents;
	page_parents.resize(page_count);
	for (uint32_t c = 0; c < dag.clusters.size(); c++) {
		const NextGeoCluster &cl = dag.clusters[c];
		if (cl.refined_group >= 0) {
			const uint32_t child_page = dag.groups[uint32_t(cl.refined_group)].page_id;
			if (child_page != cl.page_id && !page_parents[child_page].has(cl.page_id)) {
				page_parents[child_page].push_back(cl.page_id);
			}
		}
	}

	RandomPCG rng(0x78A110CAULL);
	LocalVector<uint8_t> resident;
	resident.resize(page_count);
	LocalVector<uint32_t> refine_ok_bits;
	LocalVector<uint32_t> cut_clusters;

	uint32_t invalid_cuts = 0;
	uint32_t partial_cuts = 0;
	for (uint32_t iter = 0; iter < 10000; iter++) {
		const double keep_prob = rng.randd();
		bool all_resident = true;
		for (uint32_t p = 0; p < page_count; p++) {
			bool res = (p < dag.root_page_count) || (rng.randd() < keep_prob);
			for (uint32_t parent_p : page_parents[p]) {
				res = res && (resident[parent_p] != 0u);
			}
			resident[p] = res ? 1u : 0u;
			if (!res) {
				all_resident = false;
			}
		}
		if (!all_resident) {
			partial_cuts++;
		}

		RendererVirtualMeshStorage::compute_refine_ok_bits(
				group_count,
				group_pages,
				dag.root_page_count,
				resident.ptr(),
				page_count,
				refine_ok_bits);

		auto is_refine_ok = [&](uint32_t p_g) -> bool {
			return p_g < group_count && (refine_ok_bits[p_g >> 5u] & (1u << (p_g & 31u))) != 0u;
		};

		const Vector3 eye(
				rng.random(-14.0f, 14.0f),
				rng.random(0.6f, 16.0f),
				rng.random(-14.0f, 14.0f));
		const float scale = rng.random(0.5f, 2.5f);
		const float height = 1080.0f;
		const float fov_y = rng.random(0.7f, 1.4f);
		const float p11 = 1.0f / Math::tan(fov_y * 0.5f);
		const float tau = rng.random(0.25f, 6.0f);
		const float znear = 0.01f;
		const float lod_bias = 1.0f;

		// Traverse BVH + evaluate cluster_cull.glsl's exact float32 refine_ok predicate.
		cut_clusters.clear();
		LocalVector<uint32_t> stack;
		if (!dag.bvh.is_empty()) {
			stack.push_back(0u);
		}
		LocalVector<uint32_t> leaf_groups;
		while (!stack.is_empty()) {
			const uint32_t n_idx = stack[stack.size() - 1];
			stack.remove_at(stack.size() - 1);
			const NextGeoBVHNode &node = dag.bvh[n_idx];
			if (shader_projected_error_f32(node.lod_sphere, node.max_parent_error, eye, scale, znear, height, p11, lod_bias, tau) <= tau) {
				continue;
			}
			for (uint32_t ch = 0; ch < MIN(node.child_count, 8u); ch++) {
				const uint32_t v = node.children[ch];
				if ((v & 0x80000000u) != 0u) {
					leaf_groups.push_back(v & ~0x80000000u);
				} else if (v < dag.bvh.size()) {
					stack.push_back(v);
				}
			}
		}

		for (uint32_t g_idx : leaf_groups) {
			if (g_idx >= group_count || !is_refine_ok(g_idx)) {
				continue;
			}
			const NextGeoGroup &grp = dag.groups[g_idx];
			if (shader_projected_error_f32(grp.parent_lod, grp.parent_error, eye, scale, znear, height, p11, lod_bias, tau) <= tau) {
				continue;
			}
			for (uint32_t c = 0; c < grp.cluster_count; c++) {
				const uint32_t cl_idx = grp.cluster_offset + c;
				const NextGeoCluster &cl = dag.clusters[cl_idx];
				if (cl.refined_group >= 0 && uint32_t(cl.refined_group) < group_count) {
					const float child_px = shader_projected_error_f32(cl.group_lod, cl.group_error, eye, scale, znear, height, p11, lod_bias, tau);
					if (child_px > tau && is_refine_ok(uint32_t(cl.refined_group))) {
						continue;
					}
				}
				cut_clusters.push_back(cl_idx);
			}
		}

		const NextGeoCutCheck check = nextgeo_check_cut(dag, cut_clusters);
		if (!check.is_valid_partition()) {
			invalid_cuts++;
		}
	}

	CHECK_GT(partial_cuts, 8000u);
	CHECK_EQ(invalid_cuts, 0u);
}
#endif // MODULE_NEXTGEO_ENABLED

TEST_CASE("[NextGeo][Residency] Parents-first upload ordering, main-view gating, and residency events") {
	using namespace TestNextGeoResidency;

	// Build a 4-level chain: page 0 (pinned root) -> page 1 -> page 2 -> page 3 (leaf).
	LocalVector<uint32_t> group_pages;
	group_pages.push_back(0u);
	group_pages.push_back(1u);
	group_pages.push_back(2u);
	group_pages.push_back(3u);

	Vector<Vector<uint8_t>> all_pages;
	all_pages.resize(4);
	all_pages.write[0] = make_synthetic_raw_page(1);
	all_pages.write[1] = make_synthetic_raw_page(2);
	all_pages.write[2] = make_synthetic_raw_page(3);
	all_pages.write[3] = make_synthetic_raw_page(-1, 0.0f);

	RenderingServerTypes::VirtualGeometryDesc desc;
	desc.dag_header = make_synthetic_dag_header(group_pages);
	desc.root_pages.push_back(all_pages[0]);
	desc.eligible_surface_mask = 1u;
	desc.vertex_layout = 1u; // position (3 floats)
	desc.page_size = 256u;
	desc.page_count = 4u;

	MockVirtualMeshStorage storage;
	// Allow 16 slots of 256 B, and cap uploads to 1 page (135 B <= 200 B < 270 B) per frame.
	storage.set_page_arena_bytes_override(16u * 256u);
	storage.set_page_upload_bytes_per_frame_override(200u);

	const RID mesh = make_test_rid(101);
	storage.mesh_set_in_memory_pages(mesh, all_pages);
	storage.mesh_set_virtual_geometry(mesh, desc);
	const uint32_t rec_slot = storage.instance_record_allocate(make_test_rid(201), mesh);
	REQUIRE_NE(rec_slot, UINT32_MAX);

	CHECK(storage.mesh_is_page_resident(mesh, 0u));
	CHECK_FALSE(storage.mesh_is_page_resident(mesh, 1u));
	CHECK_FALSE(storage.mesh_is_page_resident(mesh, 2u));
	CHECK_FALSE(storage.mesh_is_page_resident(mesh, 3u));
	CHECK_EQ(storage.get_pinned_page_count(), 1u);

	// Auxiliary / non-main view requests are rejected and counted.
	RendererVirtualMeshStorage::PageRequest aux_req;
	aux_req.mesh_index = 0u;
	aux_req.page_id = 3u;
	aux_req.visible = true;
	aux_req.distance = 2.0f;
	aux_req.px_error = 10.0f;
	storage.submit_page_requests(&aux_req, 1u, false);
	CHECK_EQ(storage.get_non_main_view_request_count(), 1u);

	storage.begin_frame();
	storage.flush();
	storage.wait_for_streaming_tasks();
	CHECK_FALSE(storage.mesh_is_page_resident(mesh, 1u));
	CHECK_EQ(storage.get_residency_changed_records().size(), 0u);

	// Main-view request for ONLY leaf page 3 must automatically expand & upload 1 -> 2 -> 3 in order.
	storage.submit_page_requests(&aux_req, 1u, true);
	CHECK_EQ(storage.get_non_main_view_request_count(), 1u); // Unchanged on main-view request.

	// Kick worker batch on frame N, then upload 1 page per frame over the next 3 frames.
	storage.begin_frame();
	storage.flush();
	storage.wait_for_streaming_tasks();

	// Frame +1: parent page 1 becomes resident first; pages 2 and 3 wait.
	storage.begin_frame();
	storage.flush();
	CHECK(storage.mesh_is_page_resident(mesh, 1u));
	CHECK_FALSE(storage.mesh_is_page_resident(mesh, 2u));
	CHECK_FALSE(storage.mesh_is_page_resident(mesh, 3u));
	CHECK_EQ(storage.get_child_resident_without_parent_count(), 0u);
	REQUIRE_EQ(storage.get_residency_changed_records().size(), 1u);
	CHECK_EQ(storage.get_residency_changed_records()[0], rec_slot);

	// Frame +2: page 2 becomes resident; leaf page 3 waits.
	storage.begin_frame();
	storage.flush();
	CHECK(storage.mesh_is_page_resident(mesh, 1u));
	CHECK(storage.mesh_is_page_resident(mesh, 2u));
	CHECK_FALSE(storage.mesh_is_page_resident(mesh, 3u));
	CHECK_EQ(storage.get_child_resident_without_parent_count(), 0u);
	CHECK_EQ(storage.get_residency_changed_records().size(), 1u);

	// Frame +3: leaf page 3 becomes resident.
	storage.begin_frame();
	storage.flush();
	CHECK(storage.mesh_is_page_resident(mesh, 3u));
	CHECK(storage.mesh_is_group_refine_ok_rid(mesh, 3u));
	CHECK_EQ(storage.get_child_resident_without_parent_count(), 0u);
	CHECK_EQ(storage.get_residency_changed_records().size(), 1u);

	// Frame +4: idle frame emits zero residency change events.
	storage.begin_frame();
	storage.flush();
	CHECK_EQ(storage.get_residency_changed_records().size(), 0u);
}

TEST_CASE("[NextGeo][Residency] A page arena that cannot be created is recovered from at a smaller size") {
	using namespace TestNextGeoResidency;

	LocalVector<uint32_t> groups;
	groups.push_back(0u);
	RenderingServerTypes::VirtualGeometryDesc desc;
	desc.dag_header = make_synthetic_dag_header(groups);
	desc.root_pages.push_back(make_synthetic_raw_page(-1, 0.0f));
	desc.eligible_surface_mask = 1u;
	desc.vertex_layout = 1u;
	desc.page_size = 256u;
	desc.page_count = 1u;

	MockVirtualMeshStorage storage;
	storage.largest_arena = 8u * 256u;
	storage.set_page_arena_bytes_override(4u * 256u);
	const RID before = make_test_rid(311);
	storage.mesh_set_virtual_geometry(before, desc);
	CHECK_EQ(storage.get_mesh_record(before).page_count, 1u);
	CHECK_EQ(storage.get_resident_page_count(), 1u);

	// The larger arena fails, after the old buffer was freed. A mesh that loads meanwhile has no pages.
	ERR_PRINT_OFF;
	storage.set_page_arena_bytes_override(64u * 256u);
	const RID during = make_test_rid(312);
	storage.mesh_set_virtual_geometry(during, desc);
	ERR_PRINT_ON;
	CHECK_EQ(storage.get_mesh_record(during).page_count, 0u);

	// Back at the old size the buffer is created again, and both meshes have their root page.
	const uint32_t resizes = storage.page_resizes;
	const uint32_t uploads = storage.page_uploads;
	storage.set_page_arena_bytes_override(4u * 256u);
	CHECK_EQ(storage.page_resizes, resizes + 1u);
	CHECK_EQ(storage.page_uploads, uploads + 2u);
	CHECK_EQ(storage.get_resident_page_count(), 2u);
	CHECK_EQ(storage.get_mesh_record(before).page_count, 1u);
	CHECK_EQ(storage.get_mesh_record(during).page_count, 1u);
	CHECK_NE(storage.get_mesh_record(during).page_table_offset, storage.get_mesh_record(before).page_table_offset);

	// With nothing to repair, the same size creates nothing.
	storage.set_page_arena_bytes_override(4u * 256u);
	CHECK_EQ(storage.page_resizes, resizes + 1u);
}

TEST_CASE("[NextGeo][Residency] Child-first LRU eviction over unused pages and pinned roots") {
	using namespace TestNextGeoResidency;

	// Mesh A: root 0 -> parent 1 -> leaf 2.
	LocalVector<uint32_t> groups_a;
	groups_a.push_back(0u);
	groups_a.push_back(1u);
	groups_a.push_back(2u);
	Vector<Vector<uint8_t>> pages_a;
	pages_a.resize(3);
	pages_a.write[0] = make_synthetic_raw_page(1);
	pages_a.write[1] = make_synthetic_raw_page(2);
	pages_a.write[2] = make_synthetic_raw_page(-1, 0.0f);

	RenderingServerTypes::VirtualGeometryDesc desc_a;
	desc_a.dag_header = make_synthetic_dag_header(groups_a);
	desc_a.root_pages.push_back(pages_a[0]);
	desc_a.eligible_surface_mask = 1u;
	desc_a.vertex_layout = 1u;
	desc_a.page_size = 256u;
	desc_a.page_count = 3u;

	// Mesh B: root 0 -> leaf 1, leaf 2 (two independent children of root 0).
	LocalVector<uint32_t> groups_b;
	groups_b.push_back(0u);
	groups_b.push_back(1u);
	groups_b.push_back(2u);
	Vector<Vector<uint8_t>> pages_b;
	pages_b.resize(3);
	pages_b.write[0] = make_synthetic_raw_page(1);
	pages_b.write[1] = make_synthetic_raw_page(-1, 0.0f);
	pages_b.write[2] = make_synthetic_raw_page(-1, 0.0f);

	LocalVector<LocalVector<uint32_t>> parents_b;
	parents_b.resize(3);
	parents_b[1].push_back(0u);
	parents_b[2].push_back(0u);

	RenderingServerTypes::VirtualGeometryDesc desc_b;
	desc_b.dag_header = make_synthetic_dag_header(groups_b);
	desc_b.root_pages.push_back(pages_b[0]);
	desc_b.eligible_surface_mask = 1u;
	desc_b.vertex_layout = 1u;
	desc_b.page_size = 256u;
	desc_b.page_count = 3u;

	MockVirtualMeshStorage storage;
	// Exactly 4 slots total: 2 pinned roots (mesh A root 0 + mesh B root 0) + 2 evictable slots!
	storage.set_page_arena_bytes_override(4u * 256u);
	storage.set_page_upload_bytes_per_frame_override(4096u);

	const RID mesh_a = make_test_rid(301);
	const RID mesh_b = make_test_rid(302);
	storage.mesh_set_in_memory_pages(mesh_a, pages_a);
	storage.mesh_set_virtual_geometry(mesh_a, desc_a);
	storage.mesh_set_in_memory_pages(mesh_b, pages_b);
	storage.mesh_set_virtual_geometry(mesh_b, desc_b);
	storage.mesh_set_page_parents(mesh_b, parents_b);

	CHECK_EQ(storage.get_page_slot_count(), 4u);
	CHECK_EQ(storage.get_pinned_page_count(), 2u);

	// Stream Mesh A's parent 1 + leaf 2 into the 2 free slots.
	RendererVirtualMeshStorage::PageRequest req_a2 = { 0u, 2u, true, 5.0f, 8.0f };
	CHECK_FALSE(storage.has_pending_page_work());
	storage.submit_page_requests(&req_a2, 1u, true);
	CHECK(storage.has_pending_page_work());
	storage.begin_frame();
	storage.flush();
	CHECK(storage.has_pending_page_work());
	storage.wait_for_streaming_tasks();
	CHECK(storage.has_pending_page_work()); // Read, but still waiting for upload.
	storage.begin_frame();
	storage.flush();
	CHECK_FALSE(storage.has_pending_page_work());
	CHECK(storage.mesh_is_page_resident(mesh_a, 1u));
	CHECK(storage.mesh_is_page_resident(mesh_a, 2u));

	// Now request Mesh B's leaf 1 (1 page upload cap) on a new frame:
	// Mesh A's parent 1 has resident child 2, so ONLY leaf 2 may be evicted first!
	storage.set_page_upload_bytes_per_frame_override(200u);
	RendererVirtualMeshStorage::PageRequest req_b[2] = {
		{ 1u, 1u, true, 2.0f, 20.0f },
		{ 1u, 2u, true, 3.0f, 15.0f },
	};
	storage.submit_page_requests(req_b, 2u, true);
	storage.begin_frame();
	storage.flush();
	storage.wait_for_streaming_tasks();

	// Upload B.1: must evict A.2 (leaf), keeping A.1 resident!
	storage.begin_frame();
	storage.flush();
	CHECK_FALSE(storage.mesh_is_page_resident(mesh_a, 2u));
	CHECK(storage.mesh_is_page_resident(mesh_a, 1u));
	CHECK(storage.mesh_is_page_resident(mesh_b, 1u));
	CHECK_EQ(storage.get_evictions_with_resident_child_count(), 0u);

	// Next frame: A.1 now has 0 resident children, so B.2 can evict A.1 cleanly.
	storage.begin_frame();
	storage.flush();
	CHECK_FALSE(storage.mesh_is_page_resident(mesh_a, 1u));
	CHECK(storage.mesh_is_page_resident(mesh_b, 1u));
	CHECK(storage.mesh_is_page_resident(mesh_b, 2u));
	// Pinned roots never evict.
	CHECK(storage.mesh_is_page_resident(mesh_a, 0u));
	CHECK(storage.mesh_is_page_resident(mesh_b, 0u));
	CHECK_EQ(storage.get_evictions_with_resident_child_count(), 0u);
	CHECK_EQ(storage.get_child_resident_without_parent_count(), 0u);
	CHECK_EQ(storage.get_total_page_evictions(), 2u);
}

TEST_CASE("[NextGeo][Residency] Priority ordering: visible > projected pixel error > depth > distance") {
	using namespace TestNextGeoResidency;

	LocalVector<uint32_t> groups;
	for (uint32_t g = 0; g < 5u; g++) {
		groups.push_back(g);
	}
	Vector<Vector<uint8_t>> pages;
	pages.resize(5);
	pages.write[0] = make_synthetic_raw_page(1);
	for (int p = 1; p < 5; p++) {
		pages.write[p] = make_synthetic_raw_page(-1, 0.0f);
	}
	LocalVector<LocalVector<uint32_t>> parents;
	parents.resize(5);
	for (uint32_t p = 1; p < 5; p++) {
		parents[p].push_back(0u);
	}

	RenderingServerTypes::VirtualGeometryDesc desc;
	desc.dag_header = make_synthetic_dag_header(groups);
	desc.root_pages.push_back(pages[0]);
	desc.eligible_surface_mask = 1u;
	desc.vertex_layout = 1u;
	desc.page_size = 256u;
	desc.page_count = 5u;

	MockVirtualMeshStorage storage;
	storage.set_page_arena_bytes_override(16u * 256u);
	storage.set_page_upload_bytes_per_frame_override(200u); // 1 page per frame.

	const RID mesh = make_test_rid(401);
	storage.mesh_set_in_memory_pages(mesh, pages);
	storage.mesh_set_virtual_geometry(mesh, desc);
	storage.mesh_set_page_parents(mesh, parents);

	const RendererVirtualMeshStorage::PageRequest reqs[4] = {
		{ 0u, 1u, false, 1.0f, 500.0f }, // Invisible despite closest distance & largest error -> 4th.
		{ 0u, 2u, true, 40.0f, 100.0f }, // Visible, far, but the largest projected error -> 1st.
		{ 0u, 3u, true, 10.0f, 3.0f }, // Visible, near, smallest error -> 3rd.
		{ 0u, 4u, true, 10.0f, 12.0f }, // Visible, near, larger error -> 2nd.
	};
	storage.submit_page_requests(reqs, 4u, true);

	storage.begin_frame();
	storage.flush();
	storage.wait_for_streaming_tasks();

	// Frame 1 -> page 2: screen error, not distance, ranks visible pages.
	storage.begin_frame();
	storage.flush();
	CHECK(storage.mesh_is_page_resident(mesh, 2u));
	CHECK_FALSE(storage.mesh_is_page_resident(mesh, 4u));
	CHECK_FALSE(storage.mesh_is_page_resident(mesh, 3u));
	CHECK_FALSE(storage.mesh_is_page_resident(mesh, 1u));

	// Frame 2 -> page 4.
	storage.begin_frame();
	storage.flush();
	CHECK(storage.mesh_is_page_resident(mesh, 4u));
	CHECK_FALSE(storage.mesh_is_page_resident(mesh, 3u));
	CHECK_FALSE(storage.mesh_is_page_resident(mesh, 1u));

	// Frame 3 -> page 3.
	storage.begin_frame();
	storage.flush();
	CHECK(storage.mesh_is_page_resident(mesh, 3u));
	CHECK_FALSE(storage.mesh_is_page_resident(mesh, 1u));

	// Frame 4 -> page 1 (non-visible).
	storage.begin_frame();
	storage.flush();
	CHECK(storage.mesh_is_page_resident(mesh, 1u));
}

#ifdef MODULE_NEXTGEO_ENABLED
TEST_CASE("[NextGeo][Residency] .ngm streaming and deterministic seeded wall-time IO delay") {
	using namespace TestNextGeoResidency;

	const String ngm_path = TestUtils::get_temp_path("nextgeo_residency_delay.ngm");
	Ref<SphereMesh> sphere;
	sphere.instantiate();
	sphere->set_radius(2.0f);
	sphere->set_height(4.0f);
	sphere->set_radial_segments(96);
	sphere->set_rings(48);

	Ref<ImporterMesh> imp = ImporterMesh::from_mesh(sphere);
	REQUIRE(imp.is_valid());
	REQUIRE_EQ(imp->build_virtual_geometry(ngm_path), OK);
	Ref<VirtualGeometryData> vgd = imp->get_virtual_geometry();
	REQUIRE(vgd.is_valid());

	Ref<NGMFile> check_ngm;
	check_ngm.instantiate();
	REQUIRE_EQ(check_ngm->open(ngm_path), OK);
	const uint32_t page_count = check_ngm->get_page_count();
	const uint32_t root_count = check_ngm->get_header().root_page_count;
	REQUIRE_GT(page_count, root_count + 2u);

	RenderingServerTypes::VirtualGeometryDesc desc;
	desc.dag_header = vgd->get_dag_header();
	const TypedArray<PackedByteArray> roots = vgd->get_root_pages();
	for (int i = 0; i < roots.size(); i++) {
		desc.root_pages.push_back(roots[i]);
	}
	desc.ngm_path = ngm_path;
	desc.eligible_surface_mask = 1u;
	desc.vertex_layout = vgd->get_ngm_vertex_layout();
	desc.page_size = uint32_t(vgd->get_page_size());
	desc.page_count = page_count;
	desc.stripped_to_coarse = true;

	const Variant prev_delay = ProjectSettings::get_singleton()->get_setting("rendering/nextgeo/streaming/debug_io_delay_ms");
	ProjectSettings::get_singleton()->set_setting("rendering/nextgeo/streaming/debug_io_delay_ms", Vector2(2.0f, 7.0f));

	auto run_seeded_stream = [&](uint64_t p_seed, uint64_t &r_elapsed_usec) -> Vector<uint64_t> {
		MockVirtualMeshStorage storage;
		storage.set_io_delay_seed(p_seed);
		const RID mesh = make_test_rid(501);
		storage.mesh_set_virtual_geometry(mesh, desc);

		RendererVirtualMeshStorage::PageRequest req;
		req.mesh_index = 0u;
		req.page_id = page_count - 1u;
		req.visible = true;
		req.distance = 3.0f;
		req.px_error = 24.0f;
		storage.submit_page_requests(&req, 1u, true);

		const uint64_t t0 = OS::get_singleton()->get_ticks_usec();
		// Step 1 scans .ngm cluster headers; step 2 dispatches delayed page reads; step 3 uploads.
		for (int step = 0; step < 6 && !storage.mesh_is_page_resident(mesh, page_count - 1u); step++) {
			storage.begin_frame();
			storage.flush();
			storage.wait_for_streaming_tasks();
		}
		r_elapsed_usec = OS::get_singleton()->get_ticks_usec() - t0;
		CHECK(storage.mesh_is_page_resident(mesh, page_count - 1u));
		CHECK_EQ(storage.get_child_resident_without_parent_count(), 0u);
		return storage.get_recorded_io_delays_usec();
	};

	uint64_t elapsed_a = 0;
	uint64_t elapsed_b = 0;
	const Vector<uint64_t> delays_a = run_seeded_stream(0xC0FFEE78ULL, elapsed_a);
	const Vector<uint64_t> delays_b = run_seeded_stream(0xC0FFEE78ULL, elapsed_b);
	REQUIRE_GE(delays_a.size(), 3);
	CHECK_EQ(delays_a, delays_b); // Same seed, same delays.

	uint64_t sum_delays = 0;
	for (int i = 0; i < delays_a.size(); i++) {
		CHECK_GE(delays_a[i], uint64_t(2000));
		CHECK_LE(delays_a[i], uint64_t(7000));
		sum_delays += delays_a[i];
	}
	CHECK_GE(elapsed_a + 1000ULL, delays_a[0]);
	CHECK_GT(sum_delays, uint64_t(0));

	uint64_t elapsed_c = 0;
	const Vector<uint64_t> delays_other_seed = run_seeded_stream(0x9988776655ULL, elapsed_c);
	CHECK_NE(delays_a, delays_other_seed);

	// Zero delay setting injects 0 usec delays.
	ProjectSettings::get_singleton()->set_setting("rendering/nextgeo/streaming/debug_io_delay_ms", Vector2(0.0f, 0.0f));
	uint64_t elapsed_zero = 0;
	const Vector<uint64_t> delays_zero = run_seeded_stream(0xC0FFEE78ULL, elapsed_zero);
	for (int i = 0; i < delays_zero.size(); i++) {
		CHECK_EQ(delays_zero[i], uint64_t(0));
	}

	ProjectSettings::get_singleton()->set_setting("rendering/nextgeo/streaming/debug_io_delay_ms", prev_delay);
	if (FileAccess::exists(ngm_path)) {
		DirAccess::remove_absolute(ngm_path);
	}
}

TEST_CASE("[NextGeo][Residency] UV-less mesh uses authoritative .ngm vertex_layout on reload") {
	using namespace TestNextGeoResidency;

	const String ngm_path = TestUtils::get_temp_path("nextgeo_uvless_layout.ngm");

	// Build a UV-less surface (POSITION + NORMAL + TANGENT only, no TEX_UV), matching procedural/imported meshes without UVs.
	PackedVector3Array verts;
	PackedVector3Array norms;
	PackedFloat32Array tans;
	PackedInt32Array indices;
	constexpr int SEGMENTS = 8;
	for (int i = 0; i < SEGMENTS; i++) {
		const float a0 = float(i) * (Math::TAU / float(SEGMENTS));
		const float a1 = float((i + 1) % SEGMENTS) * (Math::TAU / float(SEGMENTS));
		const Vector3 p0(Math::cos(a0), 0.0f, Math::sin(a0));
		const Vector3 p1(Math::cos(a1), 0.0f, Math::sin(a1));
		const Vector3 p2(0.0f, 1.5f, 0.0f);
		const Vector3 n = (p1 - p0).cross(p2 - p0).normalized();
		const Vector3 t = (p1 - p0).normalized();
		const int base = verts.size();
		verts.push_back(p0);
		verts.push_back(p1);
		verts.push_back(p2);
		for (int k = 0; k < 3; k++) {
			norms.push_back(n);
			tans.push_back(t.x);
			tans.push_back(t.y);
			tans.push_back(t.z);
			tans.push_back(1.0f);
		}
		indices.push_back(base + 0);
		indices.push_back(base + 1);
		indices.push_back(base + 2);
	}
	Array arrays;
	arrays.resize(Mesh::ARRAY_MAX);
	arrays[Mesh::ARRAY_VERTEX] = verts;
	arrays[Mesh::ARRAY_NORMAL] = norms;
	arrays[Mesh::ARRAY_TANGENT] = tans;
	arrays[Mesh::ARRAY_INDEX] = indices;

	Ref<ImporterMesh> imp;
	imp.instantiate();
	imp->add_surface(Mesh::PRIMITIVE_TRIANGLES, arrays);
	REQUIRE_EQ(imp->build_virtual_geometry(ngm_path), OK);
	Ref<VirtualGeometryData> built_vgd = imp->get_virtual_geometry();
	REQUIRE(built_vgd.is_valid());

	Ref<NGMFile> ngm;
	ngm.instantiate();
	REQUIRE_EQ(ngm->open(ngm_path), OK);
	const uint32_t hdr_layout = ngm->get_header().vertex_layout;
	// DAG builder emits POS | NRM | TAN | UV0 (0x0F) even when source lacks TEX_UV.
	CHECK_EQ(hdr_layout, 0x0Fu);

	// 1) Even if a caller passes a mismatched surface-derived vertex_layout (0x07, missing UV0),
	// mesh_set_virtual_geometry() must prefer hdr.vertex_layout and pin root pages cleanly.
	RenderingServerTypes::VirtualGeometryDesc desc;
	desc.dag_header = built_vgd->get_dag_header();
	const TypedArray<PackedByteArray> roots = built_vgd->get_root_pages();
	REQUIRE_GT(roots.size(), 0);
	for (int i = 0; i < roots.size(); i++) {
		desc.root_pages.push_back(roots[i]);
	}
	desc.ngm_path = ngm_path;
	desc.eligible_surface_mask = 1u;
	desc.vertex_layout = 0x07u; // Intentionally wrong (omits UV0).
	desc.page_size = uint32_t(built_vgd->get_page_size());
	desc.page_count = ngm->get_page_count();

	MockVirtualMeshStorage storage;
	const RID mesh_ngm = make_test_rid(9101);
	storage.mesh_set_virtual_geometry(mesh_ngm, desc);
	CHECK(storage.mesh_is_page_resident(mesh_ngm, 0u));
	CHECK_GT(storage.get_mesh_record(mesh_ngm).page_count, 0u);

	// 2) Embedded root_pages with no .ngm file and vertex_layout == 0 infer exact stride from page bytes.
	RenderingServerTypes::VirtualGeometryDesc embedded_desc = desc;
	embedded_desc.ngm_path = String();
	embedded_desc.vertex_layout = 0u;
	const RID mesh_embedded = make_test_rid(9102);
	storage.mesh_set_virtual_geometry(mesh_embedded, embedded_desc);
	CHECK(storage.mesh_is_page_resident(mesh_embedded, 0u));
	CHECK_GT(storage.get_mesh_record(mesh_embedded).page_count, 0u);

	// 3) Simulate .scn reload on ArrayMesh: transient ngm_vertex_layout is 0 on a fresh VirtualGeometryData,
	// and ArrayMesh surface lacks ARRAY_FORMAT_TEX_UV. Root page must still pin cleanly in RenderingServer.
	Ref<VirtualGeometryData> reloaded_vgd;
	reloaded_vgd.instantiate();
	reloaded_vgd->set_ngm_path(ngm_path);
	reloaded_vgd->set_dag_header(built_vgd->get_dag_header());
	reloaded_vgd->set_root_pages(roots);
	reloaded_vgd->set_surface_eligibility(built_vgd->get_surface_eligibility());
	reloaded_vgd->set_page_size(built_vgd->get_page_size());
	reloaded_vgd->set_source_triangle_count(built_vgd->get_source_triangle_count());
	CHECK_EQ(reloaded_vgd->get_ngm_vertex_layout(), 0u);

	Ref<ArrayMesh> am;
	am.instantiate();
	am->add_surface_from_arrays(Mesh::PRIMITIVE_TRIANGLES, arrays);
	CHECK_FALSE((am->surface_get_format(0) & Mesh::ARRAY_FORMAT_TEX_UV) != 0);
	am->set_virtual_geometry(reloaded_vgd);
	if (RSG::virtual_mesh_storage != nullptr) {
		CHECK(RSG::virtual_mesh_storage->mesh_is_page_resident(am->get_rid(), 0u));
		CHECK_GT(RSG::virtual_mesh_storage->get_mesh_record(am->get_rid()).page_count, 0u);
	}
	am.unref();

	if (FileAccess::exists(ngm_path)) {
		DirAccess::remove_absolute(ngm_path);
	}
}
#endif // MODULE_NEXTGEO_ENABLED

TEST_CASE("[NextGeo][Residency] Q15 memory report and routing counters surface") {
	RenderingServer *rs = RenderingServer::get_singleton();
	REQUIRE(rs != nullptr);

	const Dictionary mem = rs->virtual_geometry_get_memory_report();
	const char *expected_mem_keys[10] = {
		"authored_remainder",
		"lods",
		"shadow_mesh",
		"coarse_fallback",
		"rt_arena",
		"blas",
		"tlas",
		"as_scratch",
		"dag_headers",
		"page_cache",
	};
	for (const char *key : expected_mem_keys) {
		CHECK_MESSAGE(mem.has(key), "Missing memory report key: ", key);
		CHECK_GE(int64_t(mem[key]), 0);
	}
	if (RSG::virtual_mesh_storage != nullptr) {
		CHECK_EQ(int64_t(mem["page_cache"]), int64_t(RSG::virtual_mesh_storage->get_page_arena_allocation_bytes()));
		CHECK_EQ(int64_t(mem["dag_headers"]), int64_t(RSG::virtual_mesh_storage->get_dag_allocation_bytes()));
	}

	const Dictionary routing = rs->virtual_geometry_get_routing_counters();
	const char *expected_routing_keys[10] = {
		"page_upload_ms",
		"double_dispatch",
		"missing",
		"child_resident_without_parent",
		"evictions_with_resident_child",
		"non_main_view_requests",
		"page_uploads",
		"page_evictions",
		"resident_pages",
		"pinned_pages",
	};
	for (const char *key : expected_routing_keys) {
		CHECK_MESSAGE(routing.has(key), "Missing routing counter key: ", key);
	}
	CHECK_GE(double(routing["page_upload_ms"]), 0.0);
	CHECK_EQ(int64_t(routing["child_resident_without_parent"]), 0);
	CHECK_EQ(int64_t(routing["evictions_with_resident_child"]), 0);
}

TEST_CASE("[NextGeo][Residency][Shadow] Residency epoch, instance lookup, and surface cull masks") {
	using namespace TestNextGeoResidency;

	LocalVector<uint32_t> groups;
	groups.push_back(0u);
	groups.push_back(1u);
	Vector<Vector<uint8_t>> pages;
	pages.resize(2);
	pages.write[0] = make_synthetic_raw_page(1);
	pages.write[1] = make_synthetic_raw_page(-1, 0.0f);

	RenderingServerTypes::VirtualGeometryDesc desc;
	desc.dag_header = make_synthetic_dag_header(groups);
	desc.root_pages.push_back(pages[0]);
	desc.eligible_surface_mask = 1u;
	desc.vertex_layout = 1u;
	desc.page_size = 256u;
	desc.page_count = 2u;

	MockVirtualMeshStorage storage;
	storage.set_page_arena_bytes_override(16u * 256u);
	storage.set_page_upload_bytes_per_frame_override(200u);

	const RID mesh = make_test_rid(8201);
	const RID inst = make_test_rid(8202);
	storage.mesh_set_in_memory_pages(mesh, pages);
	storage.mesh_set_virtual_geometry(mesh, desc);

	const uint32_t slot = storage.instance_record_allocate(inst, mesh);
	REQUIRE_NE(slot, UINT32_MAX);
	CHECK_EQ(storage.instance_record_get_instance(slot), inst);
	CHECK_EQ(storage.instance_record_get_instance(9999u), RID());

	storage.instance_record_set_surface_cull_masks(slot, 0x5u, 0x2u);
	CHECK_EQ(storage.get_record(slot).pad1[0], 0x5u);
	CHECK_EQ(storage.get_record(slot).pad1[1], 0x2u);

	// instance_record_set_state clears RECORD_VISIBLE when hidden and preserves transform visibility when re-shown.
	storage.instance_record_set_state(slot, RendererVirtualMeshStorage::RECORD_VALID | RendererVirtualMeshStorage::RECORD_CAST_SHADOW_SHADOWS_ONLY);
	CHECK_EQ(storage.get_record(slot).flags & RendererVirtualMeshStorage::RECORD_VISIBLE, 0u);
	CHECK_EQ(storage.get_record(slot).flags & RendererVirtualMeshStorage::RECORD_CAST_SHADOW_MASK, RendererVirtualMeshStorage::RECORD_CAST_SHADOW_SHADOWS_ONLY);
	storage.instance_record_set_transform(slot, Transform3D(), AABB(Vector3(-1, -1, -1), Vector3(2, 2, 2)), true);
	CHECK_NE(storage.get_record(slot).flags & RendererVirtualMeshStorage::RECORD_VISIBLE, 0u);
	storage.instance_record_set_state(slot, RendererVirtualMeshStorage::RECORD_VALID | RendererVirtualMeshStorage::RECORD_CAST_SHADOW_OFF);
	CHECK_EQ(storage.get_record(slot).flags & RendererVirtualMeshStorage::RECORD_VISIBLE, 0u);
	CHECK_EQ(storage.get_record(slot).flags & RendererVirtualMeshStorage::RECORD_CAST_SHADOW_MASK, RendererVirtualMeshStorage::RECORD_CAST_SHADOW_OFF);
	storage.instance_record_set_transform(slot, Transform3D(), AABB(Vector3(-1, -1, -1), Vector3(2, 2, 2)), true);

	const uint64_t epoch0 = storage.get_residency_event_epoch();

	// Clean frame: process_streaming() does not bump epoch.
	storage.begin_frame();
	storage.process_streaming();
	CHECK_EQ(storage.get_residency_event_epoch(), epoch0);
	CHECK_EQ(storage.get_residency_changed_records().size(), 0u);

	// Request page 1: kick worker on frame N, upload on frame N+1.
	RendererVirtualMeshStorage::PageRequest req;
	req.mesh_index = 0u;
	req.page_id = 1u;
	req.visible = true;
	req.distance = 4.0f;
	req.px_error = 12.0f;
	storage.submit_page_requests(&req, 1u, true);
	storage.begin_frame();
	storage.process_streaming();
	storage.wait_for_streaming_tasks();
	CHECK_EQ(storage.get_residency_event_epoch(), epoch0);

	// Upload frame: process_streaming() bumps epoch once and flush() within the same frame is idempotent.
	storage.begin_frame();
	storage.process_streaming();
	const uint64_t epoch1 = storage.get_residency_event_epoch();
	CHECK_EQ(epoch1, epoch0 + 1u);
	REQUIRE_EQ(storage.get_residency_changed_records().size(), 1u);
	CHECK_EQ(storage.get_residency_changed_records()[0], slot);
	storage.flush();
	CHECK_EQ(storage.get_residency_event_epoch(), epoch1);

	// Subsequent clean frame: epoch stays steady and changed_records clears.
	storage.begin_frame();
	storage.process_streaming();
	CHECK_EQ(storage.get_residency_event_epoch(), epoch1);
	CHECK_EQ(storage.get_residency_changed_records().size(), 0u);
}

TEST_CASE("[NextGeo][Residency][Shadow] Changed records carry the error of the coarsest detail that became drawable or was evicted (#212)") {
	using namespace TestNextGeoResidency;
	auto set_group_error = [](Vector<uint8_t> &r_dag, uint32_t p_group, float p_error) {
		memcpy(r_dag.ptrw() + 8u + p_group * 60u + 32u, &p_error, sizeof(float));
	};

	// Mesh A: root 0 -> page 1 -> page 2, whose groups replace errors of 32 and 16. Mesh B: root 0 -> page 1 (4).
	LocalVector<uint32_t> groups_a;
	groups_a.push_back(0u);
	groups_a.push_back(1u);
	groups_a.push_back(2u);
	Vector<Vector<uint8_t>> pages_a;
	pages_a.resize(3);
	pages_a.write[0] = make_synthetic_raw_page(1);
	pages_a.write[1] = make_synthetic_raw_page(2);
	pages_a.write[2] = make_synthetic_raw_page(-1, 0.0f);
	RenderingServerTypes::VirtualGeometryDesc desc_a;
	desc_a.dag_header = make_synthetic_dag_header(groups_a);
	set_group_error(desc_a.dag_header, 1u, 32.0f);
	set_group_error(desc_a.dag_header, 2u, 16.0f);
	desc_a.root_pages.push_back(pages_a[0]);
	desc_a.eligible_surface_mask = 1u;
	desc_a.vertex_layout = 1u;
	desc_a.page_size = 256u;
	desc_a.page_count = 3u;

	LocalVector<uint32_t> groups_b;
	groups_b.push_back(0u);
	groups_b.push_back(1u);
	Vector<Vector<uint8_t>> pages_b;
	pages_b.resize(2);
	pages_b.write[0] = make_synthetic_raw_page(1);
	pages_b.write[1] = make_synthetic_raw_page(-1, 0.0f);
	RenderingServerTypes::VirtualGeometryDesc desc_b = desc_a;
	desc_b.dag_header = make_synthetic_dag_header(groups_b);
	set_group_error(desc_b.dag_header, 1u, 4.0f);
	desc_b.root_pages.clear();
	desc_b.root_pages.push_back(pages_b[0]);
	desc_b.page_count = 2u;

	MockVirtualMeshStorage storage;
	storage.set_page_arena_bytes_override(4u * 256u); // 2 pinned roots and 2 evictable pages.
	storage.set_page_upload_bytes_per_frame_override(4096u);
	const RID mesh_a = make_test_rid(8301);
	const RID mesh_b = make_test_rid(8302);
	storage.mesh_set_in_memory_pages(mesh_a, pages_a);
	storage.mesh_set_virtual_geometry(mesh_a, desc_a);
	storage.mesh_set_in_memory_pages(mesh_b, pages_b);
	storage.mesh_set_virtual_geometry(mesh_b, desc_b);
	const uint32_t slot_a = storage.instance_record_allocate(make_test_rid(8303), mesh_a);
	const uint32_t slot_b = storage.instance_record_allocate(make_test_rid(8304), mesh_b);
	REQUIRE_NE(slot_a, UINT32_MAX);
	REQUIRE_NE(slot_b, UINT32_MAX);

	// Both pages of mesh A in one frame: the coarser of the two (page 1's group) decides.
	RendererVirtualMeshStorage::PageRequest request_a = { 0u, 2u, true, 5.0f, 8.0f };
	storage.submit_page_requests(&request_a, 1u, true);
	storage.begin_frame();
	storage.flush();
	storage.wait_for_streaming_tasks();
	storage.begin_frame();
	storage.flush();
	REQUIRE(storage.mesh_is_page_resident(mesh_a, 1u));
	REQUIRE(storage.mesh_is_page_resident(mesh_a, 2u));
	REQUIRE_EQ(storage.get_residency_changed_records().size(), 1u);
	REQUIRE_EQ(storage.get_residency_changed_errors().size(), 1u);
	CHECK_EQ(storage.get_residency_changed_records()[0], slot_a);
	CHECK_EQ(storage.get_residency_changed_errors()[0], 32.0f);

	// Mesh B's page replaces mesh A's page 2: B draws something new, and A no longer draws the group it lost.
	RendererVirtualMeshStorage::PageRequest request_b = { 1u, 1u, true, 2.0f, 20.0f };
	storage.submit_page_requests(&request_b, 1u, true);
	storage.begin_frame();
	storage.flush();
	CHECK_EQ(storage.get_residency_changed_errors().size(), 0u);
	storage.wait_for_streaming_tasks();
	storage.begin_frame();
	storage.flush();
	CHECK_FALSE(storage.mesh_is_page_resident(mesh_a, 2u));
	REQUIRE(storage.mesh_is_page_resident(mesh_b, 1u));
	REQUIRE_EQ(storage.get_residency_changed_records().size(), 2u);
	REQUIRE_EQ(storage.get_residency_changed_errors().size(), 2u);
	for (uint32_t i = 0; i < 2u; i++) {
		const uint32_t slot = storage.get_residency_changed_records()[i];
		CHECK_EQ(storage.get_residency_changed_errors()[i], slot == slot_a ? 16.0f : 4.0f);
	}

	// New geometry for a live mesh leaves no cached shadow of it valid.
	storage.mesh_set_virtual_geometry(mesh_b, desc_b);
	storage.begin_frame();
	storage.flush();
	REQUIRE_EQ(storage.get_residency_changed_records().size(), 1u);
	CHECK_EQ(storage.get_residency_changed_records()[0], slot_b);
	CHECK_EQ(storage.get_residency_changed_errors()[0], RendererVirtualMeshStorage::REFINED_ERROR_UNBOUNDED);

	// Voxel groups carry an error the group table does not: with voxels in the mesh there is no bound.
	{
		MockVirtualMeshStorage voxel_storage;
		voxel_storage.set_page_arena_bytes_override(4u * 256u);
		voxel_storage.set_page_upload_bytes_per_frame_override(4096u);
		RenderingServerTypes::VirtualGeometryDesc desc_voxel = desc_b;
		desc_voxel.voxel_brick_count = 1u;
		const RID mesh_voxel = make_test_rid(8305);
		voxel_storage.mesh_set_in_memory_pages(mesh_voxel, pages_b);
		voxel_storage.mesh_set_virtual_geometry(mesh_voxel, desc_voxel);
		REQUIRE_NE(voxel_storage.instance_record_allocate(make_test_rid(8306), mesh_voxel), UINT32_MAX);
		RendererVirtualMeshStorage::PageRequest request = { 0u, 1u, true, 2.0f, 20.0f };
		voxel_storage.submit_page_requests(&request, 1u, true);
		voxel_storage.begin_frame();
		voxel_storage.flush();
		voxel_storage.wait_for_streaming_tasks();
		voxel_storage.begin_frame();
		voxel_storage.flush();
		REQUIRE(voxel_storage.mesh_is_page_resident(mesh_voxel, 1u));
		REQUIRE_EQ(voxel_storage.get_residency_changed_errors().size(), 1u);
		CHECK_EQ(voxel_storage.get_residency_changed_errors()[0], RendererVirtualMeshStorage::REFINED_ERROR_UNBOUNDED);
	}

	// The comparison itself, over 40 groups: only bits that differ count.
	LocalVector<uint32_t> pages_of_groups;
	for (uint32_t g = 0; g < 40u; g++) {
		pages_of_groups.push_back(g);
	}
	Vector<uint8_t> dag = make_synthetic_dag_header(pages_of_groups);
	for (uint32_t g = 1; g < 40u; g++) {
		set_group_error(dag, g, float(g));
	}
	auto bits = [](uint32_t p_low, uint32_t p_high) {
		LocalVector<uint32_t> words;
		words.push_back(p_low);
		words.push_back(p_high);
		return words;
	};
	CHECK_EQ(RendererVirtualMeshStorage::changed_group_error(dag, bits(0x7u, 0x1u), bits(0x7u, 0x1u)), 0.0f);
	CHECK_EQ(RendererVirtualMeshStorage::changed_group_error(dag, bits(0x7u, 0x1u), bits(0x3u, 0x1u)), 2.0f);
	CHECK_EQ(RendererVirtualMeshStorage::changed_group_error(dag, bits(0x1u, 0x2u), bits(0x80000001u, 0x2u)), 31.0f);
	CHECK_EQ(RendererVirtualMeshStorage::changed_group_error(dag, bits(0x1u, 0x0u), bits(0x7u, 0x82u)), 39.0f);
	CHECK_EQ(RendererVirtualMeshStorage::changed_group_error(dag, LocalVector<uint32_t>(), bits(0x4u, 0x0u)), 2.0f);
	// A root group's error is unbounded, and so is a group the table does not hold.
	CHECK_EQ(RendererVirtualMeshStorage::changed_group_error(dag, bits(0x0u, 0x0u), bits(0x1u, 0x0u)), RendererVirtualMeshStorage::REFINED_ERROR_UNBOUNDED);
	CHECK_EQ(RendererVirtualMeshStorage::changed_group_error(Vector<uint8_t>(), bits(0x0u, 0x0u), bits(0x2u, 0x0u)), RendererVirtualMeshStorage::REFINED_ERROR_UNBOUNDED);
}

TEST_CASE("[NextGeo][Residency] High-throughput page streaming uploads full frame budget without 8-item choke") {
	using namespace TestNextGeoResidency;

	constexpr uint32_t PAGE_COUNT = 40u;
	LocalVector<uint32_t> groups;
	for (uint32_t g = 0; g < PAGE_COUNT; g++) {
		groups.push_back(g);
	}
	Vector<Vector<uint8_t>> pages;
	pages.resize(int(PAGE_COUNT));
	pages.write[0] = make_synthetic_raw_page(1);
	for (uint32_t p = 1; p < PAGE_COUNT; p++) {
		pages.write[int(p)] = make_synthetic_raw_page(-1, 0.0f);
	}
	LocalVector<LocalVector<uint32_t>> parents;
	parents.resize(PAGE_COUNT);
	for (uint32_t p = 1; p < PAGE_COUNT; p++) {
		parents[p].push_back(0u);
	}

	RenderingServerTypes::VirtualGeometryDesc desc;
	desc.dag_header = make_synthetic_dag_header(groups);
	desc.root_pages.push_back(pages[0]);
	desc.eligible_surface_mask = 1u;
	desc.vertex_layout = 1u;
	desc.page_size = 256u;
	desc.page_count = PAGE_COUNT;

	MockVirtualMeshStorage storage;
	storage.set_page_arena_bytes_override(64u * 256u);
	storage.set_page_upload_bytes_per_frame_override(64u * 256u);

	const RID mesh = make_test_rid(8301);
	storage.mesh_set_in_memory_pages(mesh, pages);
	storage.mesh_set_virtual_geometry(mesh, desc);
	storage.mesh_set_page_parents(mesh, parents);

	LocalVector<RendererVirtualMeshStorage::PageRequest> reqs;
	for (uint32_t p = 1; p < PAGE_COUNT; p++) {
		reqs.push_back({ 0u, p, true, float(p), 32.0f });
	}
	storage.submit_page_requests(reqs.ptr(), reqs.size(), true);

	// Frame 1 kicks parallel worker batches; waiting completes all 39 reads in one wave.
	storage.begin_frame();
	storage.flush();
	storage.wait_for_streaming_tasks();

	// Frame 2 uploads all 39 streamed pages at once (previously choked to <= 16 across 2x8 batches).
	storage.begin_frame();
	storage.flush();
	uint32_t resident = 0u;
	for (uint32_t p = 1; p < PAGE_COUNT; p++) {
		if (storage.mesh_is_page_resident(mesh, p)) {
			resident++;
		}
	}
	CHECK_EQ(resident, PAGE_COUNT - 1u);
}

TEST_CASE("[NextGeo][Residency] Projected-error priority refines a midground boulder off its root before near low-error leaves") {
	using namespace TestNextGeoResidency;

	// Mesh A (near foreground): root 0 -> depth1 page 1 -> depth2 page 2 -> depth3 page 3.
	// Mesh B (midground boulder): root 0 -> depth1 page 1.
	auto make_chain_mesh = [](MockVirtualMeshStorage &r_storage, RID p_mesh, uint32_t p_pages) {
		LocalVector<uint32_t> groups;
		Vector<Vector<uint8_t>> pages;
		LocalVector<LocalVector<uint32_t>> parents;
		pages.resize(int(p_pages));
		parents.resize(p_pages);
		for (uint32_t p = 0; p < p_pages; p++) {
			groups.push_back(p);
			pages.write[int(p)] = make_synthetic_raw_page(p + 1u < p_pages ? int32_t(p + 1u) : -1, p + 1u < p_pages ? 16.0f : 0.0f);
			if (p > 0u) {
				parents[p].push_back(p - 1u);
			}
		}
		RenderingServerTypes::VirtualGeometryDesc desc;
		desc.dag_header = make_synthetic_dag_header(groups);
		desc.root_pages.push_back(pages[0]);
		desc.eligible_surface_mask = 1u;
		desc.vertex_layout = 1u;
		desc.page_size = 256u;
		desc.page_count = p_pages;
		r_storage.mesh_set_in_memory_pages(p_mesh, pages);
		r_storage.mesh_set_virtual_geometry(p_mesh, desc);
		r_storage.mesh_set_page_parents(p_mesh, parents);
	};

	MockVirtualMeshStorage storage;
	storage.set_page_arena_bytes_override(32u * 256u);
	storage.set_page_upload_bytes_per_frame_override(200u); // 1 page per frame to observe exact order.

	const RID near_mesh = make_test_rid(8401);
	const RID mid_mesh = make_test_rid(8402);
	make_chain_mesh(storage, near_mesh, 4u);
	make_chain_mesh(storage, mid_mesh, 2u);

	const RendererVirtualMeshStorage::PageRequest reqs[2] = {
		{ 0u, 3u, true, 5.0f, 3.0f }, // Near mesh depth 3 (expands ancestors depth 1 & depth 2).
		{ 1u, 1u, true, 40.0f, 60.0f }, // Midground boulder depth 1.
	};
	storage.submit_page_requests(reqs, 2u, true);

	storage.begin_frame();
	storage.flush();
	storage.wait_for_streaming_tasks();

	// Frame 1: the midground boulder's 60 px page loads before every 3 px page of the near mesh.
	storage.begin_frame();
	storage.flush();
	CHECK(storage.mesh_is_page_resident(mid_mesh, 1u));
	CHECK_FALSE(storage.mesh_is_page_resident(near_mesh, 1u));

	// Frame 2: equal errors load coarser parents first: near mesh depth-1 page 1.
	storage.begin_frame();
	storage.flush();
	CHECK(storage.mesh_is_page_resident(near_mesh, 1u));
	CHECK_FALSE(storage.mesh_is_page_resident(near_mesh, 2u));

	// Frame 3: near mesh depth-2 page 2.
	storage.begin_frame();
	storage.flush();
	CHECK(storage.mesh_is_page_resident(near_mesh, 2u));
	CHECK_FALSE(storage.mesh_is_page_resident(near_mesh, 3u));

	// Frame 4: near mesh depth-3 page 3.
	storage.begin_frame();
	storage.flush();
	CHECK(storage.mesh_is_page_resident(near_mesh, 3u));
}

TEST_CASE("[NextGeo][Residency] A full arena replaces a drawn low-error leaf only for a page with over twice its error") {
	using namespace TestNextGeoResidency;

	// Mesh A: root 0 -> leaves 1 and 2. Mesh B: root 0 -> leaf 1.
	MockVirtualMeshStorage storage;
	// 4 slots: 2 pinned roots and 2 slots for leaves.
	storage.set_page_arena_bytes_override(4u * 256u);
	storage.set_page_upload_bytes_per_frame_override(4096u);
	const RID mesh_a = make_test_rid(8501);
	const RID mesh_b = make_test_rid(8502);
	make_fan_mesh(storage, mesh_a, 3u);
	make_fan_mesh(storage, mesh_b, 2u);
	CHECK_EQ(storage.get_page_slot_count(), 4u);
	CHECK_EQ(storage.get_pinned_page_count(), 2u);

	// Every slot is drawn every frame, so plain LRU eviction can never free one.
	auto drawn_frame = [&]() {
		LocalVector<float> errors;
		errors.resize(storage.get_page_slot_count());
		for (float &error : errors) {
			error = 1.0f;
		}
		storage.begin_frame();
		storage.touch_used_page_slots(errors.ptr(), errors.size());
		storage.flush();
	};

	const RendererVirtualMeshStorage::PageRequest fill[2] = {
		{ 0u, 1u, true, 5.0f, 4.0f }, // A.1 fixes 4 px.
		{ 0u, 2u, true, 5.0f, 10.0f }, // A.2 fixes 10 px.
	};
	storage.submit_page_requests(fill, 2u, true);
	drawn_frame();
	storage.wait_for_streaming_tasks();
	drawn_frame();
	CHECK(storage.mesh_is_page_resident(mesh_a, 1u));
	CHECK(storage.mesh_is_page_resident(mesh_a, 2u));
	CHECK_EQ(storage.get_total_page_replacements(), 0u);

	// B.1 at 6 px is less than twice A.1's 4 px: no replacement, so a near tie cannot thrash.
	const RendererVirtualMeshStorage::PageRequest small = { 1u, 1u, true, 5.0f, 6.0f };
	storage.submit_page_requests(&small, 1u, true);
	drawn_frame();
	storage.wait_for_streaming_tasks();
	drawn_frame();
	drawn_frame();
	CHECK_FALSE(storage.mesh_is_page_resident(mesh_b, 1u));
	CHECK(storage.mesh_is_page_resident(mesh_a, 1u));
	CHECK(storage.mesh_is_page_resident(mesh_a, 2u));
	CHECK_EQ(storage.get_total_page_replacements(), 0u);

	// The GPU now asks for B.1 at 9 px, more than twice A.1's error: A.1 (the cheapest leaf) is replaced
	// even though it was drawn this frame, and A.2 (10 px) stays.
	const RendererVirtualMeshStorage::PageRequest large = { 1u, 1u, true, 5.0f, 9.0f };
	storage.submit_page_requests(&large, 1u, true);
	drawn_frame();
	storage.wait_for_streaming_tasks();
	drawn_frame();
	CHECK(storage.mesh_is_page_resident(mesh_b, 1u));
	CHECK_FALSE(storage.mesh_is_page_resident(mesh_a, 1u));
	CHECK(storage.mesh_is_page_resident(mesh_a, 2u));
	CHECK(storage.mesh_is_page_resident(mesh_a, 0u));
	CHECK(storage.mesh_is_page_resident(mesh_b, 0u));
	CHECK_EQ(storage.get_total_page_replacements(), 1u);
	CHECK_EQ(storage.get_evictions_with_resident_child_count(), 0u);
	CHECK_EQ(storage.get_child_resident_without_parent_count(), 0u);
}

TEST_CASE("[NextGeo][Residency] A drawn leaf's peak error decays, so a later smaller request can still replace it") {
	using namespace TestNextGeoResidency;

	// 3 slots: 2 pinned roots and one leaf slot.

	MockVirtualMeshStorage storage;
	storage.set_page_arena_bytes_override(3u * 256u);
	storage.set_page_upload_bytes_per_frame_override(4096u);
	const RID mesh_a = make_test_rid(8601);
	const RID mesh_b = make_test_rid(8602);
	make_pair_mesh(storage, mesh_a);
	make_pair_mesh(storage, mesh_b);
	CHECK_EQ(storage.get_page_slot_count(), 3u);
	CHECK_EQ(storage.get_pinned_page_count(), 2u);

	auto drawn_frame = [&]() {
		LocalVector<float> errors;
		errors.resize(storage.get_page_slot_count());
		for (float &error : errors) {
			error = 2.0f;
		}
		storage.begin_frame();
		storage.touch_used_page_slots(errors.ptr(), errors.size());
		storage.flush();
	};

	// A.1 loads while it fixes 100 px.
	const RendererVirtualMeshStorage::PageRequest peak = { 0u, 1u, true, 5.0f, 100.0f };
	storage.submit_page_requests(&peak, 1u, true);
	drawn_frame();
	storage.wait_for_streaming_tasks();
	drawn_frame();
	REQUIRE(storage.mesh_is_page_resident(mesh_a, 1u));

	// From now on A.1 stays drawn and is only touched at 2 px, while the GPU keeps asking for B.1 at 9 px.
	const RendererVirtualMeshStorage::PageRequest requests[2] = {
		{ 0u, 1u, true, 5.0f, 2.0f },
		{ 1u, 1u, true, 5.0f, 9.0f },
	};
	auto run_frames = [&](uint32_t p_frames) {
		for (uint32_t i = 0; i < p_frames; i++) {
			storage.submit_page_requests(requests, 2u, true);
			drawn_frame();
			storage.wait_for_streaming_tasks();
		}
	};

	// After two half-lives A.1 still holds 25 px, more than twice 9 px: B.1 waits, and the 2 px touches
	// did not drop A.1's priority to 2 px.
	const uint32_t half_life = RendererVirtualMeshStorage::PAGE_PRIORITY_HALF_LIFE_FRAMES;
	run_frames(2u * half_life);
	CHECK(storage.mesh_is_page_resident(mesh_a, 1u));
	CHECK_FALSE(storage.mesh_is_page_resident(mesh_b, 1u));
	CHECK_EQ(storage.get_total_page_replacements(), 0u);

	// After five half-lives in all it holds about 3 px, less than half of 9 px: B.1 replaces it.
	run_frames(3u * half_life);
	drawn_frame();
	CHECK(storage.mesh_is_page_resident(mesh_b, 1u));
	CHECK_FALSE(storage.mesh_is_page_resident(mesh_a, 1u));
	CHECK_EQ(storage.get_total_page_replacements(), 1u);
	CHECK_EQ(storage.get_evictions_with_resident_child_count(), 0u);
	CHECK_EQ(storage.get_child_resident_without_parent_count(), 0u);
}

TEST_CASE("[NextGeo][Residency] A still view with a full arena stops swapping pages") {
	using namespace TestNextGeoResidency;
	MockVirtualMeshStorage storage;
	storage.set_page_arena_bytes_override(3u * 256u); // 2 pinned roots and one leaf slot.
	storage.set_page_upload_bytes_per_frame_override(4096u);
	const RID mesh_a = make_test_rid(8701);
	const RID mesh_b = make_test_rid(8702);
	make_pair_mesh(storage, mesh_a);
	make_pair_mesh(storage, mesh_b);

	// One still frame: the resident leaf is reported at its error, the missing one is requested at its error.
	auto still_frame = [&](float p_a, float p_b, bool p_report) {
		if (p_report) {
			const RendererVirtualMeshStorage::PageRequest a = { 0u, 1u, true, 5.0f, p_a };
			const RendererVirtualMeshStorage::PageRequest b = { 1u, 1u, true, 5.0f, p_b };
			LocalVector<float> errors;
			errors.resize(storage.get_page_slot_count());
			for (float &error : errors) {
				error = 0.0f;
			}
			const uint32_t slot_a = storage.mesh_get_page_slot(mesh_a, 1u);
			const uint32_t slot_b = storage.mesh_get_page_slot(mesh_b, 1u);
			if (slot_a < errors.size()) {
				errors[slot_a] = p_a;
			}
			if (slot_b < errors.size()) {
				errors[slot_b] = p_b;
			}
			storage.touch_used_page_slots(errors.ptr(), errors.size());
			if (p_a > 0.0f && !storage.mesh_is_page_resident(mesh_a, 1u)) {
				storage.submit_page_requests(&a, 1u, true);
			}
			if (p_b > 0.0f && !storage.mesh_is_page_resident(mesh_b, 1u)) {
				storage.submit_page_requests(&b, 1u, true);
			}
		}
		storage.begin_frame();
		storage.flush();
		storage.wait_for_streaming_tasks();
	};
	const uint32_t half_life = RendererVirtualMeshStorage::PAGE_PRIORITY_HALF_LIFE_FRAMES;
	const uint32_t grace = RendererVirtualMeshStorage::PAGE_UNUSED_GRACE_FRAMES;

	// A.1 fixes 8 px and loads first.
	for (uint32_t i = 0; i < 4u; i++) {
		still_frame(8.0f, 0.0f, true);
	}
	REQUIRE(storage.mesh_is_page_resident(mesh_a, 1u));

	// B.1 at 15 px is under twice 8 px: A.1 stays however long the camera holds still.
	const uint64_t uploads = storage.get_total_page_uploads();
	for (uint32_t i = 0; i < 5u * half_life; i++) {
		still_frame(8.0f, 15.0f, true);
	}
	CHECK(storage.mesh_is_page_resident(mesh_a, 1u));
	CHECK_EQ(storage.get_total_page_uploads(), uploads);
	CHECK_EQ(storage.get_total_page_replacements(), 0u);
	CHECK_EQ(storage.get_staged_page_count(), 1u); // Repeated requests merge into one staged page.

	// Frames without a GPU report neither make the drawn page look unused nor lower its priority under the waiting one's.
	for (uint32_t i = 0; i < 3u * half_life; i++) {
		still_frame(8.0f, 15.0f, false);
	}
	CHECK(storage.mesh_is_page_resident(mesh_a, 1u));
	CHECK_EQ(storage.get_total_page_uploads(), uploads);

	// B.1 at 17 px replaces it once, and A.1 at 8 px never comes back.
	for (uint32_t i = 0; i < 3u * half_life; i++) {
		still_frame(8.0f, 17.0f, true);
	}
	CHECK(storage.mesh_is_page_resident(mesh_b, 1u));
	CHECK_EQ(storage.get_total_page_uploads(), uploads + 1u);
	CHECK_EQ(storage.get_total_page_replacements(), 1u);

	// Once reports stop reaching B.1 for longer than the grace window, A.1 takes the slot.
	for (uint32_t i = 0; i < 2u * grace + 4u; i++) {
		still_frame(8.0f, 0.0f, true);
	}
	CHECK(storage.mesh_is_page_resident(mesh_a, 1u));
	CHECK_EQ(storage.get_total_page_replacements(), 1u);

	// Camera jitter shows a group at the edge of an occluder in only some frames of its cycle. Its page must neither look
	// unused in between nor fall to its error in the other frames.
	for (uint32_t phases : { 16u, 18u, 32u }) {
		CAPTURE(phases);
		still_frame(60.0f, 25.0f, true);
		const uint64_t settled = storage.get_total_page_uploads();
		for (uint32_t i = 1; i <= 12u * phases; i++) {
			still_frame(i % phases == 0u ? 60.0f : 0.0f, 25.0f, true);
		}
		CHECK_EQ(storage.get_total_page_uploads(), settled);
		for (uint32_t i = 1; i <= 12u * phases; i++) {
			still_frame(i % phases < 3u ? 45.0f : 8.0f, 20.0f, true);
		}
		CHECK_EQ(storage.get_total_page_uploads(), settled);
		CHECK(storage.mesh_is_page_resident(mesh_a, 1u));
	}
	CHECK_EQ(storage.get_evictions_with_resident_child_count(), 0u);
	CHECK_EQ(storage.get_child_resident_without_parent_count(), 0u);
}

TEST_CASE("[NextGeo][Residency] A drawn child's error protects its parent, and a cleared mesh drops only its own staged pages") {
	using namespace TestNextGeoResidency;

	// Mesh A: root 0 -> page 1 -> page 2. Meshes B and C: root 0 -> leaf 1.
	LocalVector<uint32_t> groups;
	Vector<Vector<uint8_t>> pages;
	LocalVector<LocalVector<uint32_t>> parents;
	pages.resize(3);
	parents.resize(3u);
	for (uint32_t p = 0; p < 3u; p++) {
		groups.push_back(p);
		pages.write[int(p)] = p < 2u ? make_synthetic_raw_page(int32_t(p) + 1) : make_synthetic_raw_page(-1, 0.0f);
		if (p > 0u) {
			parents[p].push_back(p - 1u);
		}
	}
	RenderingServerTypes::VirtualGeometryDesc desc;
	desc.dag_header = make_synthetic_dag_header(groups);
	desc.root_pages.push_back(pages[0]);
	desc.eligible_surface_mask = 1u;
	desc.vertex_layout = 1u;
	desc.page_size = 256u;
	desc.page_count = 3u;

	MockVirtualMeshStorage storage;
	storage.set_page_arena_bytes_override(5u * 256u); // 3 pinned roots and 2 slots for mesh A's chain.
	storage.set_page_upload_bytes_per_frame_override(4096u);
	const RID mesh_a = make_test_rid(8801);
	const RID mesh_b = make_test_rid(8802);
	const RID mesh_c = make_test_rid(8803);
	storage.mesh_set_in_memory_pages(mesh_a, pages);
	storage.mesh_set_virtual_geometry(mesh_a, desc);
	storage.mesh_set_page_parents(mesh_a, parents);
	make_pair_mesh(storage, mesh_b);
	make_pair_mesh(storage, mesh_c);

	auto frame = [&](float p_leaf_error) {
		LocalVector<float> errors;
		errors.resize(storage.get_page_slot_count());
		for (float &error : errors) {
			error = 0.0f;
		}
		const uint32_t slot = storage.mesh_get_page_slot(mesh_a, 2u);
		if (slot < errors.size()) {
			errors[slot] = p_leaf_error;
		}
		storage.begin_frame();
		storage.touch_used_page_slots(errors.ptr(), errors.size());
		storage.flush();
		storage.wait_for_streaming_tasks();
	};
	const RendererVirtualMeshStorage::PageRequest chain[2] = { { 0u, 1u, true, 5.0f, 8.0f }, { 0u, 2u, true, 5.0f, 8.0f } };
	storage.submit_page_requests(chain, 2u, true);
	for (uint32_t i = 0; i < 6u; i++) {
		frame(8.0f);
	}
	REQUIRE(storage.mesh_is_page_resident(mesh_a, 1u));
	REQUIRE(storage.mesh_is_page_resident(mesh_a, 2u));

	// Only the leaf is reported, at 8 px. B.1 and C.1 at 12 px wait, and neither the leaf nor its parent goes.
	const RendererVirtualMeshStorage::PageRequest other[2] = { { 1u, 1u, true, 5.0f, 12.0f }, { 2u, 1u, true, 5.0f, 12.0f } };
	const uint32_t half_life = RendererVirtualMeshStorage::PAGE_PRIORITY_HALF_LIFE_FRAMES;
	for (uint32_t i = 0; i < 3u * half_life; i++) {
		storage.submit_page_requests(other, 2u, true);
		frame(8.0f);
	}
	CHECK(storage.mesh_is_page_resident(mesh_a, 1u));
	CHECK(storage.mesh_is_page_resident(mesh_a, 2u));
	CHECK_EQ(storage.get_total_page_replacements(), 0u);
	CHECK_EQ(storage.get_staged_page_count(), 2u);

	// The leaf's 8 px also went to its parent: once the leaf is gone, the parent still holds its slot against 12 px.
	for (uint32_t i = 0; i < RendererVirtualMeshStorage::PAGE_UNUSED_GRACE_FRAMES + 8u; i++) {
		LocalVector<float> errors;
		errors.resize(storage.get_page_slot_count());
		for (float &error : errors) {
			error = 0.0f;
		}
		const uint32_t slot = storage.mesh_get_page_slot(mesh_a, 1u);
		if (slot < errors.size()) {
			errors[slot] = 1.0f;
		}
		storage.submit_page_requests(other, 2u, true);
		storage.begin_frame();
		storage.touch_used_page_slots(errors.ptr(), errors.size());
		storage.flush();
		storage.wait_for_streaming_tasks();
	}
	CHECK_FALSE(storage.mesh_is_page_resident(mesh_a, 2u));
	CHECK(storage.mesh_is_page_resident(mesh_a, 1u));
	CHECK_EQ(storage.get_total_page_replacements(), 0u);

	const uint32_t waiting = storage.get_staged_page_count();
	storage.mesh_clear_virtual_geometry(storage.mesh_is_page_resident(mesh_b, 1u) ? mesh_c : mesh_b, 0u);
	CHECK_EQ(storage.get_staged_page_count(), waiting - 1u);
	CHECK(storage.mesh_is_page_resident(mesh_a, 1u));
	CHECK_EQ(storage.get_evictions_with_resident_child_count(), 0u);
	CHECK_EQ(storage.get_child_resident_without_parent_count(), 0u);
}

TEST_CASE("[NextGeo][Residency] A late GPU report does not credit the page that took over a slot") {
	using namespace TestNextGeoResidency;
	MockVirtualMeshStorage storage;
	storage.set_page_arena_bytes_override(3u * 256u); // 2 pinned roots and one leaf slot.
	storage.set_page_upload_bytes_per_frame_override(4096u);
	const RID mesh_a = make_test_rid(8901);
	const RID mesh_b = make_test_rid(8902);
	make_pair_mesh(storage, mesh_a);
	make_pair_mesh(storage, mesh_b);
	auto frame = [&](const LocalVector<float> &p_errors, uint32_t p_report_frame) {
		storage.begin_frame();
		storage.touch_used_page_slots(p_errors.ptr(), p_errors.size(), p_report_frame);
		storage.flush();
		storage.wait_for_streaming_tasks();
	};
	LocalVector<float> none;
	none.resize_initialized(storage.get_page_slot_count());

	// A.1 is drawn from inside its LOD sphere, and the GPU report of that frame is still on its way.
	const RendererVirtualMeshStorage::PageRequest a = { 0u, 1u, true, 0.0f, 100000.0f };
	storage.submit_page_requests(&a, 1u, true);
	for (uint32_t i = 0; i < 4u; i++) {
		frame(none, storage.get_frame());
	}
	REQUIRE(storage.mesh_is_page_resident(mesh_a, 1u));
	const uint32_t slot = storage.mesh_get_page_slot(mesh_a, 1u);
	LocalVector<float> late;
	late.resize_initialized(storage.get_page_slot_count());
	late[slot] = 100000.0f;
	const uint32_t late_frame = storage.get_frame();

	// The camera leaves, and B.1 at 5 px takes the slot once A.1 is out of the view: its 100,000 px do not hold it for longer.
	const uint32_t out_of_view = RendererVirtualMeshStorage::PAGE_OUT_OF_VIEW_FRAMES;
	for (uint32_t i = 0; i < out_of_view - 8u; i++) {
		const RendererVirtualMeshStorage::PageRequest b = { 1u, 1u, true, 5.0f, 5.0f };
		storage.submit_page_requests(&b, 1u, true);
		frame(none, storage.get_frame());
	}
	REQUIRE(storage.mesh_is_page_resident(mesh_a, 1u));
	for (uint32_t i = 0; i < 16u; i++) {
		const RendererVirtualMeshStorage::PageRequest b = { 1u, 1u, true, 5.0f, 5.0f };
		storage.submit_page_requests(&b, 1u, true);
		frame(none, storage.get_frame());
	}
	REQUIRE(storage.mesh_is_page_resident(mesh_b, 1u));
	REQUIRE_EQ(storage.mesh_get_page_slot(mesh_b, 1u), slot);

	// The old report arrives. A.1 at 12 px must still be able to take the slot back.
	frame(late, late_frame);
	const RendererVirtualMeshStorage::PageRequest a_far = { 0u, 1u, true, 5.0f, 12.0f };
	storage.submit_page_requests(&a_far, 1u, true);
	LocalVector<float> now;
	now.resize_initialized(storage.get_page_slot_count());
	now[slot] = 5.0f;
	for (uint32_t i = 0; i < 4u; i++) {
		frame(now, storage.get_frame());
	}
	CHECK(storage.mesh_is_page_resident(mesh_a, 1u));
	CHECK_EQ(storage.get_total_page_replacements(), 1u);
}

TEST_CASE("[NextGeo][Residency] A full arena gives up the unseen page worth least, not the oldest") {
	using namespace TestNextGeoResidency;
	const uint32_t grace = RendererVirtualMeshStorage::PAGE_UNUSED_GRACE_FRAMES;
	{
		MockVirtualMeshStorage storage;
		storage.set_page_arena_bytes_override(3u * 256u); // The pinned root and two leaf slots.
		storage.set_page_upload_bytes_per_frame_override(4096u);
		LocalVector<RID> meshes;
		meshes.push_back(make_test_rid(9001));
		make_fan_mesh(storage, meshes[0], 5u);
		auto run_frames = [&](uint32_t p_frames, const LocalVector<SeenPage> &p_seen) {
			for (uint32_t i = 0; i < p_frames; i++) {
				view_frame(storage, meshes, p_seen);
			}
		};

		// Leaf 1 fixes 3 px and leaf 2 fixes 2000 px. Leaf 2 leaves the view first.
		run_frames(4u, { { 0u, 1u, 3.0f }, { 0u, 2u, 2000.0f } });
		REQUIRE(storage.mesh_is_page_resident(meshes[0], 1u));
		REQUIRE(storage.mesh_is_page_resident(meshes[0], 2u));
		run_frames(2u, { { 0u, 1u, 3.0f } });

		// Leaf 3 at 5 px waits until both count as unseen, and takes the 3 px page although the other is older.
		run_frames(grace - 2u, { { 0u, 3u, 5.0f } });
		CHECK(storage.mesh_is_page_resident(meshes[0], 1u));
		run_frames(6u, { { 0u, 3u, 5.0f } });
		CHECK(storage.mesh_is_page_resident(meshes[0], 3u));
		CHECK_FALSE(storage.mesh_is_page_resident(meshes[0], 1u));
		CHECK(storage.mesh_is_page_resident(meshes[0], 2u));

		// Leaf 4 at 5 px cannot have leaf 3, which is drawn. The unseen 2000 px page is not free either while it may still
		// come back in the jitter cycle: its value would fall below 2.5 px only 179 frames after its last use.
		const uint32_t out_of_view = RendererVirtualMeshStorage::PAGE_OUT_OF_VIEW_FRAMES;
		run_frames(out_of_view - grace - 10u, { { 0u, 3u, 5.0f }, { 0u, 4u, 5.0f } });
		CHECK(storage.mesh_is_page_resident(meshes[0], 2u));
		CHECK_FALSE(storage.mesh_is_page_resident(meshes[0], 4u));
		run_frames(12u, { { 0u, 3u, 5.0f }, { 0u, 4u, 5.0f } });
		CHECK(storage.mesh_is_page_resident(meshes[0], 4u));
		CHECK(storage.mesh_is_page_resident(meshes[0], 3u));
		CHECK_FALSE(storage.mesh_is_page_resident(meshes[0], 2u));
		CHECK_EQ(storage.get_total_page_evictions(), 2u);
		CHECK_EQ(storage.get_total_page_replacements(), 0u); // Neither of them was drawn.
	}
	{
		// Before the first GPU report nothing is known about what is drawn: the page used last stays, whatever its error.
		MockVirtualMeshStorage storage;
		storage.set_page_arena_bytes_override(3u * 256u);
		storage.set_page_upload_bytes_per_frame_override(4096u);
		const RID mesh = make_test_rid(9002);
		make_fan_mesh(storage, mesh, 4u);
		auto request = [&](uint32_t p_page, float p_px_error) {
			const RendererVirtualMeshStorage::PageRequest req = { 0u, p_page, true, 5.0f, p_px_error };
			storage.submit_page_requests(&req, 1u, true);
			for (uint32_t i = 0; i < 3u; i++) {
				storage.begin_frame();
				storage.flush();
				storage.wait_for_streaming_tasks();
			}
		};
		request(1u, 2.0f);
		request(2u, 100.0f);
		REQUIRE_LT(storage.mesh_get_page_slot(mesh, 1u), storage.mesh_get_page_slot(mesh, 2u));
		request(1u, 2.0f);
		request(3u, 5.0f);
		CHECK(storage.mesh_is_page_resident(mesh, 1u));
		CHECK_FALSE(storage.mesh_is_page_resident(mesh, 2u));
		CHECK(storage.mesh_is_page_resident(mesh, 3u));
	}
}

TEST_CASE("[NextGeo][Residency] A page the view stops asking for leaves the staging and lets its ancestors go") {
	using namespace TestNextGeoResidency;
	const uint32_t out_of_view = RendererVirtualMeshStorage::PAGE_OUT_OF_VIEW_FRAMES;
	for (bool reported : { true, false }) {
		CAPTURE(reported);
		MockVirtualMeshStorage storage;
		storage.set_page_arena_bytes_override(3u * 256u); // Two pinned roots and one slot.
		storage.set_page_upload_bytes_per_frame_override(4096u);
		LocalVector<RID> meshes;
		meshes.push_back(make_test_rid(9101));
		meshes.push_back(make_test_rid(9102));
		make_fan_mesh(storage, meshes[0], 3u, true); // Mesh A: root 0 -> page 1 -> page 2.
		make_pair_mesh(storage, meshes[1]);

		// A.1 takes the slot, and A.2 waits: it cannot replace its own parent.
		auto frame = [&](uint32_t p_mesh_index, uint32_t p_page_id, float p_px_error) {
			if (reported) {
				view_frame(storage, meshes, { { p_mesh_index, p_page_id, p_px_error } });
				return;
			}
			const RendererVirtualMeshStorage::PageRequest req = { p_mesh_index, p_page_id, true, 5.0f, p_px_error };
			storage.submit_page_requests(&req, 1u, true);
			storage.begin_frame();
			storage.flush();
			storage.wait_for_streaming_tasks();
		};
		for (uint32_t i = 0; i < 5u; i++) {
			frame(0u, 2u, 50.0f);
		}
		REQUIRE(storage.mesh_is_page_resident(meshes[0], 1u));
		REQUIRE(storage.page_is_staged(meshes[0], 2u));

		// The camera turns to B.1 at 5 px. A.2 still waits for as long as a page of the view may stay away.
		for (uint32_t i = 0; i < out_of_view; i++) {
			frame(1u, 1u, 5.0f);
		}
		CHECK(storage.page_is_staged(meshes[0], 2u));
		CHECK(storage.page_is_staged(meshes[1], 1u));
		for (uint32_t i = 0; i < 3u; i++) {
			frame(1u, 1u, 5.0f);
		}
		// Without a GPU report nothing is known about the view, so nothing expires.
		CHECK_EQ(storage.page_is_staged(meshes[0], 2u), !reported);
		CHECK(storage.page_is_staged(meshes[1], 1u));

		// Nothing holds A.1 any more. It counts as unseen from the frame A.2 went, and its 50 px yield to B.1 80 frames later.
		for (uint32_t i = 0; i < 100u; i++) {
			frame(1u, 1u, 5.0f);
		}
		CHECK_EQ(storage.mesh_is_page_resident(meshes[1], 1u), reported);
		CHECK_EQ(storage.mesh_is_page_resident(meshes[0], 1u), !reported);
		CHECK_EQ(storage.page_is_staged(meshes[0], 2u), !reported);
		CHECK_EQ(storage.page_read_count(), 3u);
	}

	// Frames without a report count for nothing after the first report either: the view could not ask. Nor do they count all at
	// once when reports come again and the first of them misses a page (another jitter phase): the drawn page keeps its
	// worth, and the waiting one its time.
	{
		MockVirtualMeshStorage storage;
		storage.set_page_arena_bytes_override(2u * 256u);
		storage.set_page_upload_bytes_per_frame_override(4096u);
		LocalVector<RID> meshes;
		meshes.push_back(make_test_rid(9103));
		make_fan_mesh(storage, meshes[0], 3u);
		for (uint32_t i = 0; i < 4u; i++) {
			view_frame(storage, meshes, { { 0u, 1u, 8.0f }, { 0u, 2u, 6.0f } });
		}
		REQUIRE(storage.page_is_staged(meshes[0], 2u));
		const uint32_t reads = storage.page_read_count();
		for (uint32_t i = 0; i < 3u * out_of_view; i++) {
			storage.begin_frame();
			storage.flush();
		}
		CHECK(storage.page_is_staged(meshes[0], 2u));
		view_frame(storage, meshes, {});
		view_frame(storage, meshes, {});
		CHECK(storage.mesh_is_page_resident(meshes[0], 1u));
		CHECK(storage.page_is_staged(meshes[0], 2u));
		for (uint32_t i = 2; i < out_of_view; i++) {
			view_frame(storage, meshes, { { 0u, 1u, 8.0f } });
		}
		CHECK(storage.page_is_staged(meshes[0], 2u));
		for (uint32_t i = 0; i < 3u; i++) {
			view_frame(storage, meshes, { { 0u, 1u, 8.0f } });
		}
		CHECK_FALSE(storage.page_is_staged(meshes[0], 2u));
		CHECK(storage.mesh_is_page_resident(meshes[0], 1u));
		CHECK_EQ(storage.page_read_count(), reads);
	}
}

TEST_CASE("[NextGeo][Residency] A waiting page that shows in one frame of the jitter cycle is read once") {
	using namespace TestNextGeoResidency;
	const uint32_t longest = nextgi_tsr_jitter_phase_count(Size2i(3840, 2160), Size2i(960, 540)); // At NEXTGI_TSR_MIN_SCALE.
	CHECK_GT(RendererVirtualMeshStorage::PAGE_OUT_OF_VIEW_FRAMES, longest);
	for (uint32_t phases : { 32u, 72u, longest }) {
		CAPTURE(phases);
		MockVirtualMeshStorage storage;
		storage.set_page_arena_bytes_override(2u * 256u); // The pinned root and one leaf slot.
		storage.set_page_upload_bytes_per_frame_override(4096u);
		LocalVector<RID> meshes;
		meshes.push_back(make_test_rid(9151));
		make_fan_mesh(storage, meshes[0], 3u);
		for (uint32_t i = 0; i < 4u; i++) {
			view_frame(storage, meshes, { { 0u, 1u, 8.0f }, { 0u, 2u, 6.0f } });
		}
		REQUIRE(storage.mesh_is_page_resident(meshes[0], 1u));
		REQUIRE(storage.page_is_staged(meshes[0], 2u));

		// Leaf 2 at the edge of an occluder waits for a slot it cannot have.
		const uint32_t reads = storage.page_read_count();
		for (uint32_t i = 1; i <= 10u * phases; i++) {
			if (i % phases == 0u) {
				view_frame(storage, meshes, { { 0u, 1u, 8.0f }, { 0u, 2u, 6.0f } });
			} else {
				view_frame(storage, meshes, { { 0u, 1u, 8.0f } });
			}
		}
		CHECK_EQ(storage.page_read_count(), reads);
		CHECK(storage.page_is_staged(meshes[0], 2u));
		CHECK_EQ(storage.get_total_page_evictions(), 0u);
	}
}

TEST_CASE("[NextGeo][Residency] A waiting page follows its newest request, and a slow read is not dropped on arrival") {
	using namespace TestNextGeoResidency;
	const uint32_t half_life = RendererVirtualMeshStorage::PAGE_PRIORITY_HALF_LIFE_FRAMES;
	MockVirtualMeshStorage storage;
	storage.set_page_arena_bytes_override(2u * 256u); // The pinned root and one leaf slot.
	storage.set_page_upload_bytes_per_frame_override(4096u);
	LocalVector<RID> meshes;
	meshes.push_back(make_test_rid(9201));
	make_fan_mesh(storage, meshes[0], 4u);
	for (uint32_t i = 0; i < 4u; i++) {
		view_frame(storage, meshes, { { 0u, 1u, 8.0f } });
	}
	REQUIRE(storage.mesh_is_page_resident(meshes[0], 1u));

	// Leaf 2 peaks at 15 px, too little for leaf 1's 8 px, and then falls to 5 px while leaf 1 falls to 3 px. Leaf 1's value
	// decays to those 3 px, but leaf 2 no longer has 15 px to offer.
	for (uint32_t i = 0; i < 3u; i++) {
		view_frame(storage, meshes, { { 0u, 1u, 8.0f }, { 0u, 2u, 15.0f } });
	}
	REQUIRE(storage.page_is_staged(meshes[0], 2u));
	for (uint32_t i = 0; i < 3u * half_life; i++) {
		view_frame(storage, meshes, { { 0u, 1u, 3.0f }, { 0u, 2u, 5.0f } });
	}
	CHECK(storage.mesh_is_page_resident(meshes[0], 1u));
	CHECK(storage.page_is_staged(meshes[0], 2u));

	// Several requests of one frame count as the largest, whatever their order: 7 px beat 3 px.
	view_frame(storage, meshes, { { 0u, 1u, 3.0f }, { 0u, 2u, 7.0f }, { 0u, 2u, 1.0f } });
	CHECK(storage.mesh_is_page_resident(meshes[0], 2u));
	CHECK_EQ(storage.get_total_page_replacements(), 1u);

	// Leaf 3 is wanted in every frame, but its read takes far longer than a request lives.
	const uint32_t reads = storage.page_read_count();
	view_frame(storage, meshes, { { 0u, 2u, 7.0f }, { 0u, 3u, 20.0f } }, false);
	storage.hold_reads();
	for (uint32_t i = 0; i < 2u * RendererVirtualMeshStorage::PAGE_OUT_OF_VIEW_FRAMES; i++) {
		view_frame(storage, meshes, { { 0u, 2u, 7.0f }, { 0u, 3u, 20.0f } }, false);
	}
	CHECK_FALSE(storage.mesh_is_page_resident(meshes[0], 3u));
	storage.release_reads();
	view_frame(storage, meshes, { { 0u, 2u, 7.0f }, { 0u, 3u, 20.0f } }, false);
	CHECK(storage.mesh_is_page_resident(meshes[0], 3u));
	CHECK_EQ(storage.page_read_count(), reads + 1u);
}

TEST_CASE("[NextGeo][Residency] A full staging keeps the best pages and does not read the others again and again") {
	using namespace TestNextGeoResidency;
	MockVirtualMeshStorage storage;
	storage.set_page_arena_bytes_override(2u * 256u); // The pinned root and one leaf slot.
	storage.set_page_upload_bytes_per_frame_override(4096u);
	storage.set_max_staged_pages_override(4u);
	LocalVector<RID> meshes;
	meshes.push_back(make_test_rid(9301));
	make_fan_mesh(storage, meshes[0], 14u);
	for (uint32_t i = 0; i < 4u; i++) {
		view_frame(storage, meshes, { { 0u, 1u, 100.0f } });
	}
	REQUIRE(storage.mesh_is_page_resident(meshes[0], 1u));

	// Leaves 2 to 11 at 3 to 12 px cannot replace leaf 1's 100 px. The best four are read, and nothing after them.
	LocalVector<SeenPage> still;
	still.push_back({ 0u, 1u, 100.0f });
	for (uint32_t p = 2; p < 12u; p++) {
		still.push_back({ 0u, p, float(p) + 1.0f });
	}
	const uint32_t reads = storage.page_read_count();
	for (uint32_t i = 0; i < 100u; i++) {
		view_frame(storage, meshes, still);
	}
	CHECK_EQ(storage.get_staged_page_count(), 4u);
	for (uint32_t p = 2; p < 12u; p++) {
		CHECK_EQ(storage.page_is_staged(meshes[0], p), p >= 8u);
	}
	CHECK_EQ(storage.page_read_count(), reads + 4u);

	// The GPU keeps one request of several instances of a page, not always the one with the largest error, so errors vary in a
	// still view. The pages now rank differently in every frame, and still nothing is read.
	RandomPCG rng(0x57A6EDULL);
	for (uint32_t i = 0; i < 200u; i++) {
		LocalVector<SeenPage> varying(still);
		for (uint32_t s = 1; s < varying.size(); s++) {
			varying[s].px_error *= rng.random(0.5f, 1.0f);
		}
		view_frame(storage, meshes, varying);
	}
	CHECK_EQ(storage.get_staged_page_count(), 4u);
	CHECK_EQ(storage.page_read_count(), reads + 4u);

	// Leaf 12 at 150 px ranks above every staged page. It is read once it could have the slot: at over twice leaf 1's error.
	still.push_back({ 0u, 12u, 150.0f });
	for (uint32_t i = 0; i < 20u; i++) {
		view_frame(storage, meshes, still);
	}
	CHECK_EQ(storage.page_read_count(), reads + 4u);
	still[still.size() - 1].px_error = 250.0f;
	for (uint32_t i = 0; i < 3u; i++) {
		view_frame(storage, meshes, still);
	}
	CHECK(storage.mesh_is_page_resident(meshes[0], 12u));
	CHECK_FALSE(storage.mesh_is_page_resident(meshes[0], 1u));

	// Leaf 1 is now the best page that waits. It is no use to read it, and the view settles again.
	const uint32_t settled = storage.page_read_count();
	CHECK_EQ(settled, reads + 5u);
	for (uint32_t i = 0; i < 100u; i++) {
		view_frame(storage, meshes, still);
	}
	CHECK_EQ(storage.page_read_count(), settled);
	CHECK_EQ(storage.get_total_page_replacements(), 1u);
}

TEST_CASE("[NextGeo][Residency] A staging full of pages that wait for their parents still reads the parents") {
	using namespace TestNextGeoResidency;
	MockVirtualMeshStorage storage;
	storage.set_page_arena_bytes_override(3u * 256u); // Two pinned roots and one slot.
	storage.set_page_upload_bytes_per_frame_override(4096u);
	storage.set_max_staged_pages_override(1u);
	LocalVector<RID> meshes;
	meshes.push_back(make_test_rid(9401));
	meshes.push_back(make_test_rid(9402));
	make_fan_mesh(storage, meshes[0], 3u, true); // Mesh A: root 0 -> page 1 -> page 2.
	make_pair_mesh(storage, meshes[1]);
	for (uint32_t i = 0; i < 6u; i++) {
		view_frame(storage, meshes, { { 0u, 2u, 10.0f } });
	}
	REQUIRE(storage.mesh_is_page_resident(meshes[0], 1u));
	REQUIRE(storage.page_is_staged(meshes[0], 2u));

	// B.1 at 50 px takes A.1's slot, so A.2 fills the staging and waits for a page that is gone.
	for (uint32_t i = 0; i < 2u; i++) {
		view_frame(storage, meshes, { { 0u, 2u, 10.0f }, { 1u, 1u, 50.0f } });
	}
	REQUIRE(storage.mesh_is_page_resident(meshes[1], 1u));
	REQUIRE_FALSE(storage.mesh_is_page_resident(meshes[0], 1u));
	REQUIRE(storage.page_is_staged(meshes[0], 2u));

	// B.1 leaves the view, and its 50 px yield to A.1 62 frames later.
	for (uint32_t i = 0; i < 70u; i++) {
		view_frame(storage, meshes, { { 0u, 2u, 10.0f } });
	}
	CHECK(storage.mesh_is_page_resident(meshes[0], 1u));
	CHECK(storage.page_is_staged(meshes[0], 2u));

	const uint32_t reads = storage.page_read_count();
	const uint64_t uploads = storage.get_total_page_uploads();
	for (uint32_t i = 0; i < 100u; i++) {
		view_frame(storage, meshes, { { 0u, 2u, 10.0f } });
	}
	CHECK_EQ(storage.page_read_count(), reads);
	CHECK_EQ(storage.get_total_page_uploads(), uploads);
	CHECK_EQ(storage.get_evictions_with_resident_child_count(), 0u);
	CHECK_EQ(storage.get_child_resident_without_parent_count(), 0u);
}

TEST_CASE("[NextGeo][Residency] Worker read batches scale with high upload budget above legacy 256-page cap") {
	using namespace TestNextGeoResidency;

	constexpr uint32_t PAGE_COUNT = 400u;
	LocalVector<uint32_t> groups;
	Vector<Vector<uint8_t>> pages;
	LocalVector<LocalVector<uint32_t>> parents;
	pages.resize(int(PAGE_COUNT));
	parents.resize(PAGE_COUNT);
	for (uint32_t p = 0; p < PAGE_COUNT; p++) {
		groups.push_back(p);
		pages.write[int(p)] = make_synthetic_raw_page(p == 0u ? 1 : -1, p == 0u ? 16.0f : 0.0f);
		if (p > 0u) {
			parents[p].push_back(0u);
		}
	}

	RenderingServerTypes::VirtualGeometryDesc desc;
	desc.dag_header = make_synthetic_dag_header(groups);
	desc.root_pages.push_back(pages[0]);
	desc.eligible_surface_mask = 1u;
	desc.vertex_layout = 1u;
	desc.page_size = 256u;
	desc.page_count = PAGE_COUNT;

	MockVirtualMeshStorage storage;
	storage.set_page_arena_bytes_override(512u * 256u);
	storage.set_page_upload_bytes_per_frame_override(512u * 256u); // Budget for 512 pages/frame.

	const RID mesh = make_test_rid(8403);
	storage.mesh_set_in_memory_pages(mesh, pages);
	storage.mesh_set_virtual_geometry(mesh, desc);
	storage.mesh_set_page_parents(mesh, parents);

	LocalVector<RendererVirtualMeshStorage::PageRequest> reqs;
	for (uint32_t p = 1; p < PAGE_COUNT; p++) {
		reqs.push_back({ 0u, p, true, float(p), 32.0f });
	}
	storage.submit_page_requests(reqs.ptr(), reqs.size(), true);

	// One worker wave must dispatch and complete all 399 pages (previously hard-capped at 8*32 = 256).
	storage.begin_frame();
	storage.flush();
	storage.wait_for_streaming_tasks();

	storage.begin_frame();
	storage.flush();
	uint32_t resident = 0u;
	for (uint32_t p = 1; p < PAGE_COUNT; p++) {
		if (storage.mesh_is_page_resident(mesh, p)) {
			resident++;
		}
	}
	CHECK_EQ(resident, PAGE_COUNT - 1u);
}

#endif // _3D_DISABLED

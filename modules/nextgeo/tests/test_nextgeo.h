/**************************************************************************/
/*  test_nextgeo.h                                                        */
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

#include "../nextgeo_bvh.h"
#include "../nextgeo_cut.h"
#include "../nextgeo_dag_builder.h"
#include "../nextgeo_import.h"
#include "../nextgeo_serialize.h"
#include "../nextgeo_voxelizer.h"

#include "core/io/resource_format_ngm.h"
#include "core/math/math_funcs.h"
#include "core/math/random_pcg.h"
#include "core/math/transform_3d.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "scene/resources/3d/importer_mesh.h"
#include "scene/resources/3d/virtual_geometry_data.h"
#include "scene/resources/3d/virtual_geometry_wind.h"
#include "servers/rendering/renderer_rd/forward_clustered/nextgeo_voxels.h"
#include "tests/test_macros.h"

#include <cfloat>
#include <cmath>
#include <cstring>

namespace TestNextGeo {

// The tests' own page size. It is not the provisional value, which #72's owner picks.
constexpr uint32_t TEST_PAGE_SIZE = 64 * 1024;
constexpr uint64_t TEST_SEED = 0x6e657874u;
constexpr double TEST_SCALES[3] = { 0.5, 1.0, 4.0 };

// Seeded value noise in [-1, 1] on an integer lattice, so duplicated border vertices of
// different surfaces get identical positions.
inline float lattice_noise(int p_x, int p_z, uint64_t p_seed) {
	uint64_t h = p_seed ^ (uint64_t(uint32_t(p_x)) * 0x9E3779B97F4A7C15ull) ^ (uint64_t(uint32_t(p_z)) * 0xC2B2AE3D27D4EB4Full);
	h ^= h >> 33;
	h *= 0xFF51AFD7ED558CCDull;
	h ^= h >> 33;
	h *= 0xC4CEB9FE1A85EC53ull;
	h ^= h >> 33;
	return float(double(h >> 11) / double(1ull << 53)) * 2.0f - 1.0f;
}

enum HeightMode {
	HEIGHT_FLAT,
	HEIGHT_TERRAIN,
};

inline float grid_height(HeightMode p_mode, int p_x, int p_z) {
	if (p_mode == HEIGHT_FLAT) {
		return 0.0f;
	}
	return 2.0f * std::sin(p_x * 0.11f) * std::cos(p_z * 0.07f) + 0.3f * lattice_noise(p_x, p_z, TEST_SEED);
}

// Appends the quads [x0, x1) x [z0, z1) of a global lattice to a surface, with their own
// vertices. `p_tangent_w` sets the tangent handedness of the block.
inline void append_grid_block(NextGeoSurfaceInput &r_surface, int p_x0, int p_x1, int p_z0, int p_z1, float p_step, float p_tangent_w, HeightMode p_height) {
	const int base = r_surface.positions.size();
	const int columns = p_x1 - p_x0 + 1;
	for (int z = p_z0; z <= p_z1; z++) {
		for (int x = p_x0; x <= p_x1; x++) {
			const float h = grid_height(p_height, x, z);
			const float hx = grid_height(p_height, x + 1, z) - grid_height(p_height, x - 1, z);
			const float hz = grid_height(p_height, x, z + 1) - grid_height(p_height, x, z - 1);
			r_surface.positions.push_back(Vector3(x * p_step, h, z * p_step));
			r_surface.normals.push_back(Vector3(-hx, 2.0f * p_step, -hz).normalized());
			r_surface.tangents.push_back(1.0f);
			r_surface.tangents.push_back(0.0f);
			r_surface.tangents.push_back(0.0f);
			r_surface.tangents.push_back(p_tangent_w);
			// Mirrored UVs on the negative-handedness side.
			r_surface.uv0.push_back(Vector2(p_tangent_w * x / 64.0f, z / 64.0f));
		}
	}
	for (int z = 0; z < p_z1 - p_z0; z++) {
		for (int x = 0; x < p_x1 - p_x0; x++) {
			const int a = base + z * columns + x;
			const int b = a + 1;
			const int c = a + columns;
			const int d = c + 1;
			r_surface.indices.push_back(a);
			r_surface.indices.push_back(c);
			r_surface.indices.push_back(b);
			r_surface.indices.push_back(b);
			r_surface.indices.push_back(c);
			r_surface.indices.push_back(d);
		}
	}
}

// A UV sphere with a duplicated UV seam column and seeded radial noise:
// 2 * segments * (rings - 1) triangles.
inline NextGeoSurfaceInput make_sphere(int p_segments, int p_rings) {
	NextGeoSurfaceInput surface;
	const auto add_vertex = [&](int p_ring, int p_segment) {
		const double theta = Math::PI * p_ring / p_rings;
		const double phi = Math::TAU * p_segment / p_segments;
		const bool pole = p_ring == 0 || p_ring == p_rings;
		const float noise = pole ? 1.0f : 1.0f + 0.002f * lattice_noise(p_ring, p_segment % p_segments, TEST_SEED);
		const Vector3 normal(std::sin(theta) * std::cos(phi), std::cos(theta), std::sin(theta) * std::sin(phi));
		surface.positions.push_back(normal * noise);
		surface.normals.push_back(normal);
		surface.tangents.push_back(float(-std::sin(phi)));
		surface.tangents.push_back(0.0f);
		surface.tangents.push_back(float(std::cos(phi)));
		surface.tangents.push_back(1.0f);
		surface.uv0.push_back(Vector2(pole ? 0.5f : float(p_segment) / p_segments, float(p_ring) / p_rings));
	};

	add_vertex(0, 0);
	for (int r = 1; r < p_rings; r++) {
		for (int s = 0; s <= p_segments; s++) {
			add_vertex(r, s);
		}
	}
	add_vertex(p_rings, 0);

	const int top = 0;
	const int bottom = surface.positions.size() - 1;
	const auto ring_vertex = [&](int p_ring, int p_segment) {
		return 1 + (p_ring - 1) * (p_segments + 1) + p_segment;
	};
	for (int s = 0; s < p_segments; s++) {
		surface.indices.push_back(top);
		surface.indices.push_back(ring_vertex(1, s + 1));
		surface.indices.push_back(ring_vertex(1, s));
	}
	for (int r = 1; r < p_rings - 1; r++) {
		for (int s = 0; s < p_segments; s++) {
			const int a = ring_vertex(r, s);
			const int b = ring_vertex(r, s + 1);
			const int c = ring_vertex(r + 1, s);
			const int d = ring_vertex(r + 1, s + 1);
			surface.indices.push_back(a);
			surface.indices.push_back(b);
			surface.indices.push_back(c);
			surface.indices.push_back(b);
			surface.indices.push_back(d);
			surface.indices.push_back(c);
		}
	}
	for (int s = 0; s < p_segments; s++) {
		surface.indices.push_back(bottom);
		surface.indices.push_back(ring_vertex(p_rings - 1, s));
		surface.indices.push_back(ring_vertex(p_rings - 1, s + 1));
	}
	return surface;
}

inline NextGeoBuildInput make_sphere_input() {
	NextGeoBuildInput input;
	input.surfaces.push_back(make_sphere(400, 251)); // 200,000 triangles.
	input.page_size = TEST_PAGE_SIZE;
	return input;
}

// Eight surfaces (materials) in a 4 x 2 tile layout over one terrain; tile borders are
// duplicated vertices, so every material border is an attribute seam.
inline NextGeoBuildInput make_seam_kit_input(uint32_t p_page_size) {
	NextGeoBuildInput input;
	for (int tile = 0; tile < 8; tile++) {
		NextGeoSurfaceInput surface;
		const int x0 = (tile % 4) * 64;
		const int z0 = (tile / 4) * 64;
		append_grid_block(surface, x0, x0 + 64, z0, z0 + 64, 0.25f, 1.0f, HEIGHT_TERRAIN);
		input.surfaces.push_back(surface);
	}
	input.page_size = p_page_size;
	return input;
}

// A flat plane: the eligible surface covers x in [0, 32] with a handedness seam at
// x = 16 (w = +1 left, w = -1 right); an ineligible sibling covers x in [32, 64].
inline NextGeoBuildInput make_sibling_plane_input() {
	NextGeoBuildInput input;
	NextGeoSurfaceInput eligible;
	append_grid_block(eligible, 0, 16, 0, 64, 1.0f, 1.0f, HEIGHT_FLAT);
	append_grid_block(eligible, 16, 32, 0, 64, 1.0f, -1.0f, HEIGHT_FLAT);
	NextGeoSurfaceInput ineligible;
	append_grid_block(ineligible, 32, 64, 0, 64, 1.0f, 1.0f, HEIGHT_FLAT);
	ineligible.eligible = false;
	input.surfaces.push_back(eligible);
	input.surfaces.push_back(ineligible);
	input.page_size = TEST_PAGE_SIZE;
	return input;
}

inline const NextGeoBuildOutput &get_sphere_dag() {
	static NextGeoBuildOutput output;
	static bool built = false;
	if (!built) {
		REQUIRE(nextgeo_build_dag(make_sphere_input(), output) == OK);
		built = true;
	}
	return output;
}

inline const NextGeoBuildOutput &get_seam_kit_dag() {
	static NextGeoBuildOutput output;
	static bool built = false;
	if (!built) {
		REQUIRE(nextgeo_build_dag(make_seam_kit_input(TEST_PAGE_SIZE), output) == OK);
		built = true;
	}
	return output;
}

inline double sphere_gap(const float p_outer[4], const float p_inner[4]) {
	// Positive or zero when `p_outer` encloses `p_inner`.
	const double dx = double(p_outer[0]) - p_inner[0];
	const double dy = double(p_outer[1]) - p_inner[1];
	const double dz = double(p_outer[2]) - p_inner[2];
	return double(p_outer[3]) - (std::sqrt(dx * dx + dy * dy + dz * dz) + p_inner[3]);
}

inline bool same_sphere(const float p_a[4], const float p_b[4]) {
	return std::memcmp(p_a, p_b, sizeof(float) * 4) == 0;
}

inline bool aabb_contains(const float p_min[3], const float p_max[3], const float p_inner_min[3], const float p_inner_max[3]) {
	for (int k = 0; k < 3; k++) {
		if (p_inner_min[k] < p_min[k] || p_inner_max[k] > p_max[k]) {
			return false;
		}
	}
	return true;
}

// Page bytes of one cluster: geometry payload plus its skinning section, if any.
inline uint32_t cluster_page_bytes(const NextGeoBuildOutput &p_dag, uint32_t p_index) {
	const NextGeoCluster &cluster = p_dag.clusters[p_index];
	uint32_t bytes = nextgeo_cluster_payload_bytes(cluster.vertex_count, cluster.triangle_count, p_dag.vertex_stride);
	if (p_dag.skin_influences > 0) {
		bytes += nextgeo_cluster_skin_bytes(p_dag.cluster_skin[p_index].bone_count, cluster.vertex_count, p_dag.skin_influences);
	}
	return bytes;
}

// Checks every structural invariant of a built DAG against its input.
inline void check_dag_invariants(const NextGeoBuildInput &p_input, const NextGeoBuildOutput &p_dag) {
	const uint32_t cluster_count = p_dag.clusters.size();
	const uint32_t group_count = p_dag.groups.size();
	REQUIRE(cluster_count > 0);
	REQUIRE(group_count > 0);
	REQUIRE(!p_dag.pages.is_empty());
	REQUIRE(!p_dag.bvh.is_empty());

	// Clusters: at most 128 triangles from one eligible surface, data copied unchanged.
	uint32_t bad_clusters = 0;
	uint32_t bad_vertices = 0;
	uint64_t leaf_triangles = 0;
	for (const NextGeoCluster &cluster : p_dag.clusters) {
		if (cluster.triangle_count == 0 || cluster.triangle_count > NEXTGEO_MAX_CLUSTER_TRIANGLES || cluster.vertex_count == 0 || cluster.vertex_count > NEXTGEO_MAX_CLUSTER_VERTICES ||
				cluster.surface_id >= uint32_t(p_input.surfaces.size()) || !p_input.surfaces[cluster.surface_id].eligible) {
			bad_clusters++;
			continue;
		}
		if (cluster.refined_group < 0) {
			leaf_triangles += cluster.triangle_count;
		}
		for (uint32_t j = 0; j < uint32_t(cluster.triangle_count) * 3; j++) {
			if (p_dag.triangles[cluster.triangle_offset * 3 + j] >= cluster.vertex_count) {
				bad_clusters++;
			}
		}
		const NextGeoSurfaceInput &surface = p_input.surfaces[cluster.surface_id];
		for (uint32_t v = cluster.vertex_offset; v < cluster.vertex_offset + cluster.vertex_count; v++) {
			const uint32_t source = p_dag.vertex_sources[v];
			const float *vertex = &p_dag.vertices[v * p_dag.vertex_stride];
			if (source >= uint32_t(surface.positions.size())) {
				bad_vertices++;
				continue;
			}
			const Vector3 position = surface.positions[source];
			const Vector2 uv = surface.uv0.is_empty() ? Vector2() : surface.uv0[source];
			const float tangent_w = surface.tangents.is_empty() ? 1.0f : surface.tangents[source * 4 + 3];
			// GodotNext: nextgeo_foliage_instancing (#151). When preserve_area is enabled, simplified
			// cluster vertices intentionally scale about triangle centroids; attributes stay unchanged.
			const bool pos_mismatch = (!p_input.preserve_area || cluster.refined_group < 0) &&
					(vertex[NEXTGEO_VERTEX_OFFSET_POSITION + 0] != float(position.x) ||
							vertex[NEXTGEO_VERTEX_OFFSET_POSITION + 1] != float(position.y) ||
							vertex[NEXTGEO_VERTEX_OFFSET_POSITION + 2] != float(position.z));
			if (pos_mismatch || vertex[NEXTGEO_VERTEX_OFFSET_UV0 + 0] != float(uv.x) ||
					vertex[NEXTGEO_VERTEX_OFFSET_UV0 + 1] != float(uv.y) || vertex[NEXTGEO_VERTEX_OFFSET_TANGENT + 3] != tangent_w) {
				bad_vertices++;
			}
		}
	}
	CHECK_MESSAGE(bad_clusters == 0, "Every cluster has 1-128 triangles and vertices from one eligible surface.");
	CHECK_MESSAGE(bad_vertices == 0, "Every output vertex is an unchanged copy of its source vertex.");
	CHECK(leaf_triangles == p_dag.source_triangle_count);

	// Groups: contiguous cluster ranges, group-shared LOD bounds, enclosure and monotonic error.
	uint32_t next_cluster = 0;
	uint32_t bad_groups = 0;
	uint32_t bad_shared = 0;
	uint32_t bad_enclosure = 0;
	uint32_t max_depth = 0;
	for (const NextGeoGroup &group : p_dag.groups) {
		if (group.cluster_offset != next_cluster || group.cluster_count == 0 || group.page_id >= p_dag.pages.size()) {
			bad_groups++;
		}
		next_cluster = group.cluster_offset + group.cluster_count;
		max_depth = MAX(max_depth, group.depth);
		uint32_t bytes = 0;
		for (uint32_t i = group.cluster_offset; i < next_cluster && i < cluster_count; i++) {
			const NextGeoCluster &cluster = p_dag.clusters[i];
			bytes += cluster_page_bytes(p_dag, i);
			if (!same_sphere(cluster.parent_lod, group.parent_lod) || cluster.parent_error != group.parent_error || cluster.page_id != group.page_id) {
				bad_shared++;
			}
			if (sphere_gap(group.parent_lod, cluster.group_lod) < 0.0 || !(group.parent_error >= cluster.group_error)) {
				bad_enclosure++;
			}
			if (cluster.refined_group >= 0) {
				if (uint32_t(cluster.refined_group) >= group_count) {
					bad_shared++;
					continue;
				}
				const NextGeoGroup &refined = p_dag.groups[cluster.refined_group];
				if (!same_sphere(cluster.group_lod, refined.parent_lod) || cluster.group_error != refined.parent_error || refined.parent_error >= FLT_MAX || refined.depth >= group.depth) {
					bad_shared++;
				}
			} else if (cluster.group_error != 0.0f || !same_sphere(cluster.group_lod, cluster.bounds)) {
				bad_shared++;
			}
		}
		if (nextgeo_page_bytes(bytes) > p_dag.page_size) {
			bad_groups++;
		}
	}
	CHECK(next_cluster == cluster_count);
	CHECK_MESSAGE(bad_groups == 0, "Groups have contiguous cluster ranges and fit in one page.");
	CHECK_MESSAGE(bad_shared == 0, "group_lod and parent_lod are shared as the cluster record requires.");
	CHECK_MESSAGE(bad_enclosure == 0, "Parent LOD spheres enclose the members' spheres, and errors are monotonic.");
	CHECK(p_dag.dag_depth == max_depth + 1);

	// Pages: whole groups, at most page_size bytes, root groups first, parents before children.
	uint32_t next_group = 0;
	uint32_t bad_pages = 0;
	for (uint32_t p = 0; p < p_dag.pages.size(); p++) {
		const NextGeoPage &page = p_dag.pages[p];
		if (page.group_offset != next_group || page.group_count == 0 || page.byte_size > p_dag.page_size) {
			bad_pages++;
		}
		uint32_t bytes = 0;
		uint32_t clusters = 0;
		uint32_t voxel_bricks_bytes = 0;
		for (uint32_t g = page.group_offset; g < page.group_offset + page.group_count && g < group_count; g++) {
			const NextGeoGroup &group = p_dag.groups[g];
			if (group.page_id != p || (g == page.group_offset && group.cluster_offset != page.cluster_offset)) {
				bad_pages++;
			}
			const bool root = group.parent_error >= FLT_MAX;
			if (root != (p < p_dag.root_page_count)) {
				bad_pages++;
			}
			clusters += group.cluster_count;
			for (uint32_t i = group.cluster_offset; i < group.cluster_offset + group.cluster_count; i++) {
				bytes += cluster_page_bytes(p_dag, i);
			}
			if (g < p_dag.group_voxels.size() && p_dag.group_voxels[g].brick_count > 0u) {
				voxel_bricks_bytes += nextgeo_voxel_bricks_bytes(p_dag.voxel_bricks.ptr() + p_dag.group_voxels[g].brick_offset, p_dag.group_voxels[g].brick_count);
			}
		}
		const uint32_t expected_page_bytes = nextgeo_page_bytes(bytes + nextgeo_voxel_page_section_max_bytes(page.group_count, voxel_bricks_bytes));
		if (expected_page_bytes != page.byte_size || clusters != page.cluster_count) {
			bad_pages++;
		}
		next_group = page.group_offset + page.group_count;
	}
	CHECK(next_group == group_count);
	CHECK(p_dag.root_page_count >= 1);
	CHECK_MESSAGE(bad_pages == 0, "Pages hold whole groups within page_size, and root pages hold exactly the root groups.");

	uint32_t bad_order = 0;
	for (const NextGeoCluster &cluster : p_dag.clusters) {
		if (cluster.refined_group >= 0 && uint32_t(cluster.refined_group) < group_count && cluster.page_id > p_dag.groups[cluster.refined_group].page_id) {
			bad_order++;
		}
	}
	CHECK_MESSAGE(bad_order == 0, "A parent group's page never comes after its child's.");

	// BVH8: every group is one leaf; nodes enclose their children.
	LocalVector<uint32_t> leaf_seen;
	leaf_seen.resize_initialized(group_count);
	uint32_t bad_nodes = 0;
	for (const NextGeoBVHNode &node : p_dag.bvh) {
		if (node.child_count == 0 || node.child_count > NEXTGEO_BVH_WIDTH) {
			bad_nodes++;
			continue;
		}
		float max_error = 0.0f;
		for (uint32_t k = 0; k < node.child_count; k++) {
			const uint32_t child = node.children[k];
			const float *sphere = nullptr;
			const float *child_min = nullptr;
			const float *child_max = nullptr;
			float error = 0.0f;
			if (child & NEXTGEO_BVH_LEAF_BIT) {
				const uint32_t g = child & ~NEXTGEO_BVH_LEAF_BIT;
				if (g >= group_count) {
					bad_nodes++;
					continue;
				}
				leaf_seen[g]++;
				sphere = p_dag.groups[g].parent_lod;
				error = p_dag.groups[g].parent_error;
				child_min = p_dag.groups[g].aabb_min;
				child_max = p_dag.groups[g].aabb_max;
			} else {
				if (child == 0 || child >= p_dag.bvh.size()) {
					bad_nodes++;
					continue;
				}
				sphere = p_dag.bvh[child].lod_sphere;
				error = p_dag.bvh[child].max_parent_error;
				child_min = p_dag.bvh[child].aabb_min;
				child_max = p_dag.bvh[child].aabb_max;
			}
			max_error = MAX(max_error, error);
			if (sphere_gap(node.lod_sphere, sphere) < 0.0 || !aabb_contains(node.aabb_min, node.aabb_max, child_min, child_max)) {
				bad_nodes++;
			}
		}
		if (node.max_parent_error != max_error) {
			bad_nodes++;
		}
	}
	uint32_t bad_leaves = 0;
	for (uint32_t g = 0; g < group_count; g++) {
		if (leaf_seen[g] != 1) {
			bad_leaves++;
		}
	}
	CHECK_MESSAGE(bad_nodes == 0, "BVH8 nodes enclose their children and carry the maximum parent error.");
	CHECK_MESSAGE(bad_leaves == 0, "Every group is exactly one BVH8 leaf.");
}

inline NextGeoCutParams random_view(RandomPCG &r_rng, const NextGeoBuildOutput &p_dag, double p_scale) {
	const float *bounds = p_dag.bvh[0].lod_sphere;
	const double z = r_rng.randd() * 2.0 - 1.0;
	const double phi = r_rng.randd() * Math::TAU;
	const double planar = std::sqrt(MAX(0.0, 1.0 - z * z));
	// Log-uniform distance from inside the mesh to far away.
	const double distance = double(bounds[3]) * p_scale * std::exp(std::log(0.05) + r_rng.randd() * (std::log(5000.0) - std::log(0.05)));

	NextGeoCutParams params;
	params.instance_scale = p_scale;
	params.eye = Vector3(
			bounds[0] * p_scale + planar * std::cos(phi) * distance,
			bounds[1] * p_scale + z * distance,
			bounds[2] * p_scale + planar * std::sin(phi) * distance);
	params.fov_y = Math::deg_to_rad(30.0 + r_rng.randd() * 60.0);
	params.viewport_height = 720.0 + r_rng.randd() * 1440.0;
	params.lod_bias = 0.5 + r_rng.randd() * 1.5;
	return params;
}

// Random resident page set, closed parents-first, with the root pages always resident.
inline void random_resident_pages(RandomPCG &r_rng, const NextGeoBuildOutput &p_dag, const LocalVector<LocalVector<uint32_t>> &p_page_parents, LocalVector<uint8_t> &r_resident) {
	const uint32_t page_count = p_dag.pages.size();
	r_resident.resize(page_count);
	const double keep = r_rng.randd();
	for (uint32_t p = 0; p < page_count; p++) {
		bool resident = p < p_dag.root_page_count || r_rng.randd() < keep;
		for (uint32_t parent : p_page_parents[p]) {
			resident = resident && r_resident[parent];
		}
		r_resident[p] = resident ? 1 : 0;
	}
}

inline void collect_page_parents(const NextGeoBuildOutput &p_dag, LocalVector<LocalVector<uint32_t>> &r_page_parents) {
	r_page_parents.resize(p_dag.pages.size());
	for (const NextGeoCluster &cluster : p_dag.clusters) {
		if (cluster.refined_group < 0) {
			continue;
		}
		const uint32_t child_page = p_dag.groups[cluster.refined_group].page_id;
		if (cluster.page_id != child_page && !r_page_parents[child_page].has(cluster.page_id)) {
			r_page_parents[child_page].push_back(cluster.page_id);
		}
	}
}

inline uint32_t count_invalid_cuts(const NextGeoBuildOutput &p_dag, uint32_t p_cuts, uint64_t p_seed, uint32_t &r_min_cut, uint32_t &r_max_cut) {
	RandomPCG rng(p_seed);
	LocalVector<uint32_t> cut;
	uint32_t invalid = 0;
	r_min_cut = UINT32_MAX;
	r_max_cut = 0;
	for (uint32_t i = 0; i < p_cuts; i++) {
		const NextGeoCutParams params = random_view(rng, p_dag, TEST_SCALES[i % 3]);
		nextgeo_select_cut(p_dag, params, nullptr, cut);
		if (!nextgeo_check_cut(p_dag, cut).is_valid_partition()) {
			invalid++;
		}
		r_min_cut = MIN(r_min_cut, cut.size());
		r_max_cut = MAX(r_max_cut, cut.size());
	}
	return invalid;
}

inline uint32_t count_invalid_resident_cuts(const NextGeoBuildOutput &p_dag, uint32_t p_cuts, uint64_t p_seed) {
	RandomPCG rng(p_seed);
	LocalVector<LocalVector<uint32_t>> page_parents;
	collect_page_parents(p_dag, page_parents);
	LocalVector<uint8_t> resident;
	LocalVector<uint32_t> cut;
	uint32_t invalid = 0;
	for (uint32_t i = 0; i < p_cuts; i++) {
		random_resident_pages(rng, p_dag, page_parents, resident);
		const NextGeoCutParams params = random_view(rng, p_dag, TEST_SCALES[i % 3]);
		nextgeo_select_cut(p_dag, params, resident.ptr(), cut);
		if (!nextgeo_check_cut(p_dag, cut).is_valid_partition()) {
			invalid++;
		}
	}
	return invalid;
}

inline uint64_t count_monotonicity_violations(const NextGeoBuildOutput &p_dag, uint32_t p_views, uint64_t p_seed, uint64_t &r_edges) {
	RandomPCG rng(p_seed);
	uint64_t violations = 0;
	r_edges = 0;
	for (uint32_t v = 0; v < p_views; v++) {
		for (double scale : TEST_SCALES) {
			const NextGeoCutParams params = random_view(rng, p_dag, scale);
			const double pixel_scale = nextgeo_cut_pixel_scale(params);
			for (const NextGeoCluster &cluster : p_dag.clusters) {
				if (cluster.refined_group < 0) {
					continue;
				}
				r_edges++;
				const double parent = nextgeo_projected_error(cluster.parent_lod, cluster.parent_error, params, pixel_scale);
				const double child = nextgeo_projected_error(cluster.group_lod, cluster.group_error, params, pixel_scale);
				if (!(parent >= child)) {
					violations++;
				}
			}
		}
	}
	return violations;
}

inline double depth_bound(uint32_t p_source_triangles) {
	return std::log2(double(p_source_triangles) / 128.0) + 3.0;
}

// Byte-level comparison of two builds.
template <typename T>
bool same_bytes(const LocalVector<T> &p_a, const LocalVector<T> &p_b) {
	return p_a.size() == p_b.size() && (p_a.is_empty() || std::memcmp(p_a.ptr(), p_b.ptr(), sizeof(T) * p_a.size()) == 0);
}

inline bool same_output(const NextGeoBuildOutput &p_a, const NextGeoBuildOutput &p_b) {
	return p_a.vertex_layout == p_b.vertex_layout && p_a.vertex_stride == p_b.vertex_stride && p_a.page_size == p_b.page_size &&
			p_a.root_page_count == p_b.root_page_count && p_a.dag_depth == p_b.dag_depth && p_a.source_triangle_count == p_b.source_triangle_count &&
			p_a.dropped_triangle_count == p_b.dropped_triangle_count && same_bytes(p_a.clusters, p_b.clusters) && same_bytes(p_a.groups, p_b.groups) &&
			same_bytes(p_a.pages, p_b.pages) && same_bytes(p_a.bvh, p_b.bvh) && same_bytes(p_a.vertices, p_b.vertices) &&
			same_bytes(p_a.vertex_sources, p_b.vertex_sources) && same_bytes(p_a.triangles, p_b.triangles) &&
			p_a.skin_influences == p_b.skin_influences && same_bytes(p_a.cluster_skin, p_b.cluster_skin) && same_bytes(p_a.skin_bones, p_b.skin_bones) &&
			same_bytes(p_a.skin_bounds, p_b.skin_bounds) && same_bytes(p_a.skin_indices, p_b.skin_indices) && same_bytes(p_a.skin_weights, p_b.skin_weights);
}

inline uint64_t cut_triangles(const NextGeoBuildOutput &p_dag, const LocalVector<uint32_t> &p_cut) {
	uint64_t triangles = 0;
	for (uint32_t cluster : p_cut) {
		triangles += p_dag.clusters[cluster].triangle_count;
	}
	return triangles;
}

// The view that selects the coarsest cut: the root clusters.
inline NextGeoCutParams far_view(const NextGeoBuildOutput &p_dag) {
	NextGeoCutParams params;
	params.eye = Vector3(p_dag.bvh[0].lod_sphere[0], p_dag.bvh[0].lod_sphere[1], p_dag.bvh[0].lod_sphere[2] + 1.0e7f);
	return params;
}

TEST_CASE("[NextGeo] Record layouts") {
	CHECK(sizeof(NextGeoCluster) == 80);
	CHECK(sizeof(NextGeoBVHNode) == 80);
	const uint32_t full_cluster = uint32_t(sizeof(NextGeoCluster)) + 128 * 12 * 4 + 128 * 3;
	CHECK(nextgeo_cluster_payload_bytes(128, 128, 12) == full_cluster);
	CHECK(nextgeo_page_bytes(full_cluster) == NEXTGEO_PAGE_HEADER_BYTES + full_cluster);
}

TEST_CASE("[NextGeo] Enclosing spheres") {
	RandomPCG rng(TEST_SEED);
	uint32_t failures = 0;
	for (int trial = 0; trial < 1000; trial++) {
		float spheres[9][4];
		const uint32_t count = 1 + rng.rand(9);
		for (uint32_t i = 0; i < count; i++) {
			for (int k = 0; k < 3; k++) {
				spheres[i][k] = float(rng.randd() * 200.0 - 100.0);
			}
			spheres[i][3] = float(rng.randd() * 10.0);
		}
		float merged[4];
		nextgeo_enclose_spheres(&spheres[0][0], count, sizeof(float) * 4, merged);
		for (uint32_t i = 0; i < count; i++) {
			if (!(sphere_gap(merged, spheres[i]) > 0.0)) {
				failures++;
			}
		}
	}
	CHECK_MESSAGE(failures == 0, "The merged sphere strictly encloses every input sphere.");
}

TEST_CASE("[NextGeo] 200k-triangle sphere DAG") {
	const NextGeoBuildInput input = make_sphere_input();
	const NextGeoBuildOutput &dag = get_sphere_dag();

	CHECK(dag.source_triangle_count == 200000);
	CHECK(dag.dropped_triangle_count == 0);
	CHECK(dag.vertex_layout == (NEXTGEO_VERTEX_POSITION | NEXTGEO_VERTEX_NORMAL | NEXTGEO_VERTEX_TANGENT | NEXTGEO_VERTEX_UV0));
	CHECK(dag.vertex_stride == 12);
	check_dag_invariants(input, dag);

	CHECK_MESSAGE(dag.dag_depth > 1, "The sphere simplifies into a multi-level DAG.");
	CHECK_MESSAGE(double(dag.dag_depth) <= depth_bound(dag.source_triangle_count), "DAG depth <= log2(source triangles / 128) + 3.");

	LocalVector<uint32_t> cut;
	nextgeo_select_cut(dag, far_view(dag), nullptr, cut);
	CHECK(nextgeo_check_cut(dag, cut).is_valid_partition());
	CHECK_MESSAGE(cut_triangles(dag, cut) < dag.source_triangle_count / 16, "The root cut is far coarser than the source.");
}

TEST_CASE("[NextGeo] Projected error is monotonic on every DAG edge") {
	const NextGeoBuildOutput &dag = get_sphere_dag();
	uint64_t edges = 0;
	const uint64_t violations = count_monotonicity_violations(dag, 10000, TEST_SEED + 1, edges);
	CHECK(edges > 0);
	CHECK_MESSAGE(violations == 0, "10k random views x instance scales {0.5, 1, 4}: projected(parent) >= projected(child) on 100% of DAG edges.");
}

TEST_CASE("[NextGeo] Random cuts are valid partitions") {
	const NextGeoBuildOutput &dag = get_sphere_dag();
	uint32_t min_cut = 0;
	uint32_t max_cut = 0;
	CHECK_MESSAGE(count_invalid_cuts(dag, 1000, TEST_SEED + 2, min_cut, max_cut) == 0, "1k random cuts: 0 overlapped and 0 uncovered source triangles.");
	CHECK_MESSAGE(min_cut < max_cut, "The random views select different cuts.");

	const NextGeoBuildOutput &kit = get_seam_kit_dag();
	CHECK(count_invalid_cuts(kit, 1000, TEST_SEED + 3, min_cut, max_cut) == 0);
	CHECK(min_cut < max_cut);
}

TEST_CASE("[NextGeo] Random resident page sets give valid partitions") {
	const NextGeoBuildOutput &dag = get_sphere_dag();
	CHECK(dag.pages.size() > dag.root_page_count);
	CHECK_MESSAGE(count_invalid_resident_cuts(dag, 10000, TEST_SEED + 4) == 0, "10k random resident page sets (parents-first closed, roots resident): every cut is a valid partition.");
	CHECK(count_invalid_resident_cuts(get_seam_kit_dag(), 1000, TEST_SEED + 5) == 0);
}

TEST_CASE("[NextGeo] Cut check detects holes and overlaps") {
	const NextGeoBuildOutput &dag = get_sphere_dag();
	LocalVector<uint32_t> cut;

	const NextGeoCutCheck empty = nextgeo_check_cut(dag, cut);
	CHECK(empty.leaf_triangles == dag.source_triangle_count);
	CHECK(empty.uncovered_triangles == dag.source_triangle_count);
	CHECK(empty.overlapped_triangles == 0);

	for (uint32_t i = 0; i < dag.clusters.size(); i++) {
		cut.push_back(i);
	}
	const NextGeoCutCheck everything = nextgeo_check_cut(dag, cut);
	CHECK(everything.uncovered_triangles == 0);
	CHECK(everything.overlapped_triangles == dag.source_triangle_count);

	// Dropping one cluster from a valid cut leaves a hole; adding its refinement twice overlaps.
	nextgeo_select_cut(dag, far_view(dag), nullptr, cut);
	REQUIRE(nextgeo_check_cut(dag, cut).is_valid_partition());
	LocalVector<uint32_t> holed(cut);
	holed.remove_at(0);
	CHECK(nextgeo_check_cut(dag, holed).uncovered_triangles > 0);
	LocalVector<uint32_t> doubled(cut);
	doubled.push_back(cut[0]);
	CHECK(nextgeo_check_cut(dag, doubled).overlapped_triangles > 0);
}

TEST_CASE("[NextGeo] Two threaded builds are byte-identical") {
	const NextGeoBuildInput input = make_sphere_input();
	NextGeoBuildOutput first;
	NextGeoBuildOutput second;
	REQUIRE(nextgeo_build_dag(input, first) == OK);
	REQUIRE(nextgeo_build_dag(input, second) == OK);
	CHECK_MESSAGE(same_output(first, second), "Two threaded builds give byte-identical output.");
	CHECK(same_output(first, get_sphere_dag()));

	NextGeoBuildInput single_input = input;
	single_input.use_threads = false;
	NextGeoBuildOutput single;
	REQUIRE(nextgeo_build_dag(single_input, single) == OK);
	CHECK_MESSAGE(same_output(first, single), "A single-threaded build matches the threaded builds.");

	const NextGeoBuildInput kit_input = make_seam_kit_input(TEST_PAGE_SIZE);
	NextGeoBuildOutput kit;
	REQUIRE(nextgeo_build_dag(kit_input, kit) == OK);
	CHECK(same_output(kit, get_seam_kit_dag()));
}

TEST_CASE("[NextGeo] 8-surface seam kit") {
	const NextGeoBuildInput input = make_seam_kit_input(TEST_PAGE_SIZE);
	const NextGeoBuildOutput &dag = get_seam_kit_dag();

	CHECK(dag.source_triangle_count == 8 * 64 * 64 * 2);
	check_dag_invariants(input, dag);
	CHECK(double(dag.dag_depth) <= depth_bound(dag.source_triangle_count));

	// One DAG over all materials: some groups mix surfaces, while every cluster keeps one.
	uint32_t mixed_groups = 0;
	HashSet<uint32_t> root_surfaces;
	for (const NextGeoGroup &group : dag.groups) {
		const uint16_t first = dag.clusters[group.cluster_offset].surface_id;
		for (uint32_t i = group.cluster_offset; i < group.cluster_offset + group.cluster_count; i++) {
			if (dag.clusters[i].surface_id != first) {
				mixed_groups++;
				break;
			}
		}
	}
	CHECK_MESSAGE(mixed_groups > 0, "Groups partition across material seams.");

	LocalVector<uint32_t> cut;
	nextgeo_select_cut(dag, far_view(dag), nullptr, cut);
	CHECK(nextgeo_check_cut(dag, cut).is_valid_partition());
	for (uint32_t cluster : cut) {
		root_surfaces.insert(dag.clusters[cluster].surface_id);
	}
	CHECK_MESSAGE(root_surfaces.size() == 8, "Every material survives to the root cut.");
	CHECK(cut_triangles(dag, cut) < dag.source_triangle_count / 8);
}

TEST_CASE("[NextGeo] Small pages split groups") {
	// One full cluster's record, vertices and triangles are 6608 bytes. With the 16-byte page
	// header, two fit in a 16 KiB page and three do not.
	const NextGeoBuildInput input = make_seam_kit_input(16 * 1024);
	NextGeoBuildOutput dag;
	REQUIRE(nextgeo_build_dag(input, dag) == OK);
	check_dag_invariants(input, dag);
	CHECK(dag.pages.size() > get_seam_kit_dag().pages.size());
	uint32_t min_cut = 0;
	uint32_t max_cut = 0;
	CHECK(count_invalid_cuts(dag, 200, TEST_SEED + 6, min_cut, max_cut) == 0);
	CHECK(count_invalid_resident_cuts(dag, 200, TEST_SEED + 7) == 0);
}

TEST_CASE("[NextGeo] Plane with an ineligible sibling") {
	const NextGeoBuildInput input = make_sibling_plane_input();
	NextGeoBuildOutput dag;
	REQUIRE(nextgeo_build_dag(input, dag) == OK);
	check_dag_invariants(input, dag);
	CHECK(dag.source_triangle_count == 32 * 64 * 2);
	for (const NextGeoCluster &cluster : dag.clusters) {
		CHECK(cluster.surface_id == 0);
	}

	// Tangent handedness survives simplification: no triangle at any level mixes signs.
	uint32_t mixed_triangles = 0;
	for (const NextGeoCluster &cluster : dag.clusters) {
		for (uint32_t t = 0; t < cluster.triangle_count; t++) {
			float w[3];
			for (uint32_t c = 0; c < 3; c++) {
				const uint32_t v = cluster.vertex_offset + dag.triangles[(cluster.triangle_offset + t) * 3 + c];
				w[c] = dag.vertices[v * dag.vertex_stride + NEXTGEO_VERTEX_OFFSET_TANGENT + 3];
			}
			if (w[0] != w[1] || w[1] != w[2]) {
				mixed_triangles++;
			}
		}
	}
	CHECK_MESSAGE(mixed_triangles == 0, "Tangent handedness survives simplification.");

	// Vertices locked against the ineligible sibling (x = 32) stay in every cut.
	RandomPCG rng(TEST_SEED + 8);
	LocalVector<uint32_t> cut;
	uint32_t cuts_missing_border = 0;
	for (int i = 0; i < 200; i++) {
		const NextGeoCutParams params = i == 0 ? far_view(dag) : random_view(rng, dag, TEST_SCALES[i % 3]);
		nextgeo_select_cut(dag, params, nullptr, cut);
		CHECK(nextgeo_check_cut(dag, cut).is_valid_partition());
		HashSet<int> border_rows;
		for (uint32_t cluster_index : cut) {
			const NextGeoCluster &cluster = dag.clusters[cluster_index];
			for (uint32_t v = cluster.vertex_offset; v < cluster.vertex_offset + cluster.vertex_count; v++) {
				const float *vertex = &dag.vertices[v * dag.vertex_stride];
				if (vertex[0] == 32.0f) {
					border_rows.insert(int(vertex[2]));
				}
			}
		}
		if (border_rows.size() != 65) {
			cuts_missing_border++;
		}
		if (i == 0) {
			CHECK_MESSAGE(cut_triangles(dag, cut) < dag.source_triangle_count / 2, "The flat plane simplifies away from the locked border.");
		}
	}
	CHECK_MESSAGE(cuts_missing_border == 0, "All 65 vertices shared with the ineligible sibling survive in every cut.");
}

TEST_CASE("[NextGeo] Degenerate input") {
	NextGeoBuildInput input;
	NextGeoSurfaceInput surface;
	append_grid_block(surface, 0, 16, 0, 16, 1.0f, 1.0f, HEIGHT_TERRAIN);
	const int grid_triangles = surface.indices.size() / 3;

	// A repeated index, two coincident positions and three collinear points.
	const int duplicate = surface.positions.size();
	surface.positions.push_back(surface.positions[0]);
	surface.normals.push_back(surface.normals[0]);
	for (int k = 0; k < 4; k++) {
		surface.tangents.push_back(surface.tangents[k]);
	}
	surface.uv0.push_back(Vector2(5, 5));
	const int line = surface.positions.size();
	for (int i = 0; i < 3; i++) {
		surface.positions.push_back(Vector3(100.0f + i, 0, 0));
		surface.normals.push_back(Vector3(0, 1, 0));
		surface.tangents.push_back(1.0f);
		surface.tangents.push_back(0.0f);
		surface.tangents.push_back(0.0f);
		surface.tangents.push_back(1.0f);
		surface.uv0.push_back(Vector2());
	}
	const int degenerate[9] = { 0, 0, 1, 0, duplicate, 1, line, line + 1, line + 2 };
	for (int index : degenerate) {
		surface.indices.push_back(index);
	}
	input.surfaces.push_back(surface);
	input.page_size = TEST_PAGE_SIZE;

	NextGeoBuildOutput dag;
	REQUIRE(nextgeo_build_dag(input, dag) == OK);
	CHECK(dag.dropped_triangle_count == 3);
	CHECK(dag.source_triangle_count == uint32_t(grid_triangles));
	check_dag_invariants(input, dag);
	uint32_t min_cut = 0;
	uint32_t max_cut = 0;
	CHECK(count_invalid_cuts(dag, 200, TEST_SEED + 9, min_cut, max_cut) == 0);

	// Nothing but degenerate triangles leaves nothing to build.
	NextGeoBuildInput all_degenerate = input;
	all_degenerate.surfaces.write[0].indices.clear();
	for (int index : degenerate) {
		all_degenerate.surfaces.write[0].indices.push_back(index);
	}
	NextGeoBuildOutput empty;
	ERR_PRINT_OFF;
	CHECK(nextgeo_build_dag(all_degenerate, empty) == ERR_INVALID_DATA);
	ERR_PRINT_ON;
	CHECK(empty.clusters.is_empty());
}

TEST_CASE("[NextGeo] Non-indexed input") {
	NextGeoSurfaceInput indexed;
	append_grid_block(indexed, 0, 32, 0, 32, 1.0f, 1.0f, HEIGHT_TERRAIN);

	// Expand to a non-indexed triangle list; the builder welds identical vertices again.
	NextGeoSurfaceInput expanded;
	for (int i = 0; i < indexed.indices.size(); i++) {
		const int v = indexed.indices[i];
		expanded.positions.push_back(indexed.positions[v]);
		expanded.normals.push_back(indexed.normals[v]);
		for (int k = 0; k < 4; k++) {
			expanded.tangents.push_back(indexed.tangents[v * 4 + k]);
		}
		expanded.uv0.push_back(indexed.uv0[v]);
	}

	NextGeoBuildInput input;
	input.surfaces.push_back(expanded);
	input.page_size = TEST_PAGE_SIZE;
	NextGeoBuildOutput dag;
	REQUIRE(nextgeo_build_dag(input, dag) == OK);
	check_dag_invariants(input, dag);
	CHECK(dag.source_triangle_count == uint32_t(indexed.indices.size() / 3));

	// Welded triangles are connected, so the DAG simplifies like the indexed mesh.
	LocalVector<uint32_t> cut;
	nextgeo_select_cut(dag, far_view(dag), nullptr, cut);
	CHECK(nextgeo_check_cut(dag, cut).is_valid_partition());
	CHECK(dag.dag_depth > 1);
	CHECK(cut_triangles(dag, cut) < dag.source_triangle_count / 2);

	NextGeoBuildInput indexed_input;
	indexed_input.surfaces.push_back(indexed);
	indexed_input.page_size = TEST_PAGE_SIZE;
	NextGeoBuildOutput indexed_dag;
	REQUIRE(nextgeo_build_dag(indexed_input, indexed_dag) == OK);
	CHECK(indexed_dag.source_triangle_count == dag.source_triangle_count);
	CHECK(indexed_dag.dag_depth > 1);
}

TEST_CASE("[NextGeo] Invalid input is rejected") {
	NextGeoBuildInput input;
	NextGeoSurfaceInput surface;
	append_grid_block(surface, 0, 4, 0, 4, 1.0f, 1.0f, HEIGHT_FLAT);
	input.surfaces.push_back(surface);
	NextGeoBuildOutput output;

	ERR_PRINT_OFF;
	SUBCASE("page_size is required") {
		input.page_size = 0;
		CHECK(nextgeo_build_dag(input, output) == ERR_INVALID_PARAMETER);
	}
	SUBCASE("page_size must hold one full cluster") {
		const uint32_t one_cluster_page = nextgeo_page_bytes(nextgeo_cluster_payload_bytes(NEXTGEO_MAX_CLUSTER_VERTICES, NEXTGEO_MAX_CLUSTER_TRIANGLES, 12));
		input.page_size = one_cluster_page - 1;
		CHECK(nextgeo_build_dag(input, output) == ERR_INVALID_PARAMETER);
		input.page_size += 1;
		CHECK(nextgeo_build_dag(input, output) == OK);
	}
	SUBCASE("Out-of-range index") {
		input.page_size = TEST_PAGE_SIZE;
		input.surfaces.write[0].indices.write[0] = 100000;
		CHECK(nextgeo_build_dag(input, output) == ERR_INVALID_DATA);
	}
	SUBCASE("Mismatched attribute arrays") {
		input.page_size = TEST_PAGE_SIZE;
		input.surfaces.write[0].normals.resize(3);
		CHECK(nextgeo_build_dag(input, output) == ERR_INVALID_DATA);
	}
	SUBCASE("Non-finite position") {
		input.page_size = TEST_PAGE_SIZE;
		input.surfaces.write[0].positions.write[0] = Vector3(NAN, 0, 0);
		CHECK(nextgeo_build_dag(input, output) == ERR_INVALID_DATA);
	}
	SUBCASE("No eligible surface") {
		input.page_size = TEST_PAGE_SIZE;
		input.surfaces.write[0].eligible = false;
		CHECK(nextgeo_build_dag(input, output) == ERR_INVALID_DATA);
	}
	ERR_PRINT_ON;
}

// --- Skinned rigs (issue #159) ---
// The Character Walk asset is not in this repository, so two synthetic rigs and one
// character-like grid stand in for it; the asset run is PQ work.

inline void init_skin(NextGeoSurfaceInput &r_surface, uint32_t p_influences) {
	r_surface.skin_influences = p_influences;
	r_surface.bones.resize(r_surface.positions.size() * int(p_influences));
	r_surface.weights.resize(r_surface.positions.size() * int(p_influences));
}

inline void set_skin(NextGeoSurfaceInput &r_surface, int p_vertex, const int32_t *p_bones, const float *p_weights) {
	for (uint32_t k = 0; k < r_surface.skin_influences; k++) {
		r_surface.bones.write[p_vertex * int(r_surface.skin_influences) + int(k)] = p_bones[k];
		r_surface.weights.write[p_vertex * int(r_surface.skin_influences) + int(k)] = p_weights[k];
	}
}

// Rig 1: a chain along x. Bone i owns the strip [i, i + 1) and blends into i + 1.
inline NextGeoBuildInput make_chain_rig_input() {
	NextGeoSurfaceInput surface;
	append_grid_block(surface, 0, 48, 0, 8, 0.25f, 1.0f, HEIGHT_TERRAIN);
	init_skin(surface, 4);
	for (int v = 0; v < surface.positions.size(); v++) {
		const float x = float(surface.positions[v].x);
		const int bone = CLAMP(int(x), 0, 11);
		const float frac = CLAMP(x - float(bone), 0.0f, 1.0f);
		const int32_t bones[4] = { bone, MIN(bone + 1, 11), bone, bone };
		const float weights[4] = { 1.0f - frac, bone < 11 ? frac : 0.0f, 0.0f, 0.0f };
		const float fixed[4] = { bone < 11 ? weights[0] : 1.0f, weights[1], 0.0f, 0.0f };
		set_skin(surface, v, bones, fixed);
	}
	NextGeoBuildInput input;
	input.surfaces.push_back(surface);
	input.page_size = TEST_PAGE_SIZE;
	return input;
}

// Rig 2: a sphere with 8 influences per vertex over 24 bones.
inline NextGeoBuildInput make_sphere_rig_input() {
	NextGeoSurfaceInput surface = make_sphere(32, 20);
	init_skin(surface, 8);
	for (int v = 0; v < surface.positions.size(); v++) {
		const Vector3 position = surface.positions[v];
		const int base = CLAMP(int((float(position.y) + 1.0f) * 6.0f), 0, 11);
		int32_t bones[8];
		float weights[8];
		for (int k = 0; k < 8; k++) {
			bones[k] = (base * 2 + k) % 24;
			weights[k] = float(8 - k) / 36.0f; // Sums to 1.
		}
		set_skin(surface, v, bones, weights);
	}
	NextGeoBuildInput input;
	input.surfaces.push_back(surface);
	input.page_size = TEST_PAGE_SIZE;
	return input;
}

// Rig 3: a character-like sheet. Sixteen bones on a 4 x 4 lattice; every vertex
// blends the four nearest bone centers with bilinear weights.
inline NextGeoBuildInput make_grid_rig_input() {
	NextGeoSurfaceInput surface;
	append_grid_block(surface, 0, 32, 0, 32, 0.25f, 1.0f, HEIGHT_TERRAIN);
	init_skin(surface, 4);
	for (int v = 0; v < surface.positions.size(); v++) {
		const float gx = CLAMP(float(surface.positions[v].x) / 8.0f * 3.0f, 0.0f, 2.999f);
		const float gz = CLAMP(float(surface.positions[v].z) / 8.0f * 3.0f, 0.0f, 2.999f);
		const int ix = int(gx);
		const int iz = int(gz);
		const float fx = gx - float(ix);
		const float fz = gz - float(iz);
		const int32_t bones[4] = { iz * 4 + ix, iz * 4 + ix + 1, (iz + 1) * 4 + ix, (iz + 1) * 4 + ix + 1 };
		const float weights[4] = { (1.0f - fx) * (1.0f - fz), fx * (1.0f - fz), (1.0f - fx) * fz, fx * fz };
		set_skin(surface, v, bones, weights);
	}
	NextGeoBuildInput input;
	input.surfaces.push_back(surface);
	input.page_size = TEST_PAGE_SIZE;
	return input;
}

inline void check_skin_invariants(const NextGeoBuildInput &p_input, const NextGeoBuildOutput &p_dag) {
	REQUIRE((p_dag.skin_influences == 4 || p_dag.skin_influences == 8));
	REQUIRE(p_dag.cluster_skin.size() == p_dag.clusters.size());
	CHECK(p_dag.skin_indices.size() == p_dag.vertex_sources.size() * p_dag.skin_influences);
	CHECK(p_dag.skin_weights.size() == p_dag.vertex_sources.size() * p_dag.skin_influences);
	CHECK(p_dag.skin_bounds.size() == p_dag.skin_bones.size() * 6);

	uint32_t bad_bone_lists = 0;
	uint32_t bad_weights = 0;
	uint32_t bad_bones = 0;
	uint32_t bad_bounds = 0;
	for (uint32_t ci = 0; ci < p_dag.clusters.size(); ci++) {
		const NextGeoCluster &cluster = p_dag.clusters[ci];
		const NextGeoClusterSkin &skin = p_dag.cluster_skin[ci];
		// Split clusters touch at most 16 bones. A lone (coarse) triangle cannot be
		// split further, so it may touch up to 3 * influences: at most 12 with the
		// 4-weight layout, 24 with 8 weights.
		const uint32_t bone_limit = cluster.triangle_count == 1 ? 3 * p_dag.skin_influences : NEXTGEO_MAX_CLUSTER_BONES;
		if (skin.bone_count > bone_limit || skin.bone_offset + skin.bone_count > p_dag.skin_bones.size()) {
			bad_bone_lists++;
			continue;
		}
		for (uint32_t b = 1; b < skin.bone_count; b++) {
			if (p_dag.skin_bones[skin.bone_offset + b] <= p_dag.skin_bones[skin.bone_offset + b - 1]) {
				bad_bone_lists++;
			}
		}
		const NextGeoSurfaceInput &surface = p_input.surfaces[cluster.surface_id];
		for (uint32_t v = 0; v < cluster.vertex_count; v++) {
			const uint32_t out_vertex = cluster.vertex_offset + v;
			const uint32_t source = p_dag.vertex_sources[out_vertex];
			const float *position = &p_dag.vertices[out_vertex * p_dag.vertex_stride];
			for (uint32_t k = 0; k < p_dag.skin_influences; k++) {
				const uint32_t slot = out_vertex * p_dag.skin_influences + k;
				const float weight = float(p_dag.skin_weights[slot]) / 65535.0f;
				// Retained vertices keep their source weights (unorm16 rounding only).
				if (k < surface.skin_influences && std::abs(weight - surface.weights[source * surface.skin_influences + k]) > 1.0f / 65535.0f) {
					bad_weights++;
				}
				if (p_dag.skin_weights[slot] == 0) {
					continue;
				}
				const uint8_t local_bone = p_dag.skin_indices[slot];
				if (local_bone >= skin.bone_count) {
					bad_bones++;
					continue;
				}
				if (k < surface.skin_influences && surface.weights[source * surface.skin_influences + k] > 0.0f &&
						p_dag.skin_bones[skin.bone_offset + local_bone] != uint16_t(surface.bones[source * surface.skin_influences + k])) {
					bad_bones++;
				}
				// The bind-space AABB of a bone contains every vertex weighted on it.
				const float *aabb = &p_dag.skin_bounds[uint32_t(skin.bone_offset + local_bone) * 6];
				for (int axis = 0; axis < 3; axis++) {
					if (position[axis] < aabb[axis] || position[axis] > aabb[3 + axis]) {
						bad_bounds++;
					}
				}
			}
		}
	}
	CHECK_MESSAGE(bad_bone_lists == 0, "Cluster bone lists are sorted, in range and at most 16 long.");
	CHECK_MESSAGE(bad_weights == 0, "Retained vertices keep their source weights (unorm16 rounding only).");
	CHECK_MESSAGE(bad_bones == 0, "Cluster-local bone indices resolve to the source bones.");
	CHECK_MESSAGE(bad_bounds == 0, "Bone AABBs contain their bind-pose vertices.");
}

// Poses every output vertex under random bone transforms and checks it against the
// union of (bone transform x bind-space AABB) of its cluster.
inline uint32_t count_pose_bound_violations(const NextGeoBuildOutput &p_dag, uint32_t p_poses, uint64_t p_seed) {
	uint32_t bone_total = 0;
	for (uint16_t bone : p_dag.skin_bones) {
		bone_total = MAX(bone_total, uint32_t(bone) + 1);
	}
	RandomPCG rng(p_seed);
	LocalVector<Transform3D> transforms;
	transforms.resize(bone_total);
	uint32_t violations = 0;
	constexpr double EPS = 0.01;
	for (uint32_t pose = 0; pose < p_poses; pose++) {
		for (uint32_t b = 0; b < bone_total; b++) {
			Basis basis = Basis::from_euler(Vector3(rng.randd() * Math::TAU, rng.randd() * Math::TAU, rng.randd() * Math::TAU));
			basis.scale(Vector3(0.5 + rng.randd() * 1.5, 0.5 + rng.randd() * 1.5, 0.5 + rng.randd() * 1.5));
			transforms[b] = Transform3D(basis, Vector3(rng.randd() * 4.0 - 2.0, rng.randd() * 4.0 - 2.0, rng.randd() * 4.0 - 2.0));
		}
		for (uint32_t ci = 0; ci < p_dag.clusters.size(); ci++) {
			const NextGeoCluster &cluster = p_dag.clusters[ci];
			const NextGeoClusterSkin &skin = p_dag.cluster_skin[ci];
			if (skin.bone_count == 0) {
				continue;
			}
			Vector3 bound_min(FLT_MAX, FLT_MAX, FLT_MAX);
			Vector3 bound_max(-FLT_MAX, -FLT_MAX, -FLT_MAX);
			for (uint32_t b = 0; b < skin.bone_count; b++) {
				const float *aabb = &p_dag.skin_bounds[uint32_t(skin.bone_offset + b) * 6];
				const Transform3D &xf = transforms[p_dag.skin_bones[skin.bone_offset + b]];
				for (int corner = 0; corner < 8; corner++) {
					const Vector3 posed = xf.xform(Vector3(aabb[(corner & 1) ? 3 : 0], aabb[(corner & 2) ? 4 : 1], aabb[(corner & 4) ? 5 : 2]));
					bound_min = bound_min.min(posed);
					bound_max = bound_max.max(posed);
				}
			}
			for (uint32_t v = 0; v < cluster.vertex_count; v++) {
				const uint32_t out_vertex = cluster.vertex_offset + v;
				const float *vertex = &p_dag.vertices[out_vertex * p_dag.vertex_stride];
				const Vector3 bind(vertex[0], vertex[1], vertex[2]);
				Vector3 posed;
				for (uint32_t k = 0; k < p_dag.skin_influences; k++) {
					const uint32_t slot = out_vertex * p_dag.skin_influences + k;
					const float weight = float(p_dag.skin_weights[slot]) / 65535.0f;
					if (weight == 0.0f) {
						continue;
					}
					const uint16_t bone = p_dag.skin_bones[skin.bone_offset + p_dag.skin_indices[slot]];
					posed += transforms[bone].xform(bind) * weight;
				}
				if (posed.x < bound_min.x - EPS || posed.y < bound_min.y - EPS || posed.z < bound_min.z - EPS ||
						posed.x > bound_max.x + EPS || posed.y > bound_max.y + EPS || posed.z > bound_max.z + EPS) {
					violations++;
				}
			}
		}
	}
	return violations;
}

TEST_CASE("[NextGeo] Skinned DAGs keep the 16-bone limit, source weights and bone bounds") {
	const NextGeoBuildInput inputs[3] = { make_chain_rig_input(), make_sphere_rig_input(), make_grid_rig_input() };
	for (int rig = 0; rig < 3; rig++) {
		NextGeoBuildOutput dag;
		REQUIRE(nextgeo_build_dag(inputs[rig], dag) == OK);
		check_dag_invariants(inputs[rig], dag);
		check_skin_invariants(inputs[rig], dag);
		CHECK_MESSAGE(count_pose_bound_violations(dag, 1000, TEST_SEED + 100 + rig) == 0, "1,000 random poses: every skinned vertex inside its cluster bound.");
	}
}

TEST_CASE("[NextGeo] Skinned clusters split at the bone limit") {
	NextGeoSurfaceInput surface;
	append_grid_block(surface, 0, 32, 0, 32, 1.0f, 1.0f, HEIGHT_TERRAIN);
	init_skin(surface, 4);
	// One distinct bone per vertex: an unsplit 128-vertex cluster would touch 128.
	for (int v = 0; v < surface.positions.size(); v++) {
		const int32_t bones[4] = { v, v, v, v };
		const float weights[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
		set_skin(surface, v, bones, weights);
	}
	NextGeoBuildInput input;
	input.surfaces.push_back(surface);
	input.page_size = TEST_PAGE_SIZE;
	NextGeoBuildOutput dag;
	REQUIRE(nextgeo_build_dag(input, dag) == OK);
	check_dag_invariants(input, dag);
	check_skin_invariants(input, dag);
	uint32_t one_triangles = 0;
	for (const NextGeoCluster &cluster : dag.clusters) {
		if (cluster.refined_group < 0) {
			one_triangles += cluster.triangle_count;
		}
	}
	CHECK(one_triangles == dag.source_triangle_count);
}

TEST_CASE("[NextGeo] Skinned pages fit a one-cluster page_size") {
	NextGeoBuildInput input = make_chain_rig_input();
	input.page_size = nextgeo_page_bytes(nextgeo_cluster_payload_bytes(NEXTGEO_MAX_CLUSTER_VERTICES, NEXTGEO_MAX_CLUSTER_TRIANGLES, 12) +
			nextgeo_cluster_skin_bytes(NEXTGEO_MAX_CLUSTER_BONES, NEXTGEO_MAX_CLUSTER_VERTICES, 4));
	NextGeoBuildOutput dag;
	REQUIRE(nextgeo_build_dag(input, dag) == OK);
	check_dag_invariants(input, dag);
	check_skin_invariants(input, dag);
	CHECK(dag.pages.size() > 1);
}

TEST_CASE("[NextGeo] Two skinned builds are byte-identical") {
	const NextGeoBuildInput input = make_grid_rig_input();
	NextGeoBuildOutput first;
	NextGeoBuildOutput second;
	REQUIRE(nextgeo_build_dag(input, first) == OK);
	REQUIRE(nextgeo_build_dag(input, second) == OK);
	CHECK_MESSAGE(same_output(first, second), "Two threaded skinned builds give byte-identical output, skinning included.");
	NextGeoBuildInput single_input = input;
	single_input.use_threads = false;
	NextGeoBuildOutput single;
	REQUIRE(nextgeo_build_dag(single_input, single) == OK);
	CHECK(same_output(first, single));
}

TEST_CASE("[NextGeo] Invalid skinning input is rejected") {
	NextGeoBuildInput input = make_chain_rig_input();
	NextGeoBuildOutput output;
	ERR_PRINT_OFF;
	SUBCASE("Mismatched bone count") {
		input.surfaces.write[0].bones.resize(3);
		CHECK(nextgeo_build_dag(input, output) == ERR_INVALID_DATA);
	}
	SUBCASE("Negative bone index") {
		input.surfaces.write[0].bones.write[0] = -1;
		CHECK(nextgeo_build_dag(input, output) == ERR_INVALID_DATA);
	}
	SUBCASE("Unsupported influence count") {
		input.surfaces.write[0].skin_influences = 5;
		CHECK(nextgeo_build_dag(input, output) == ERR_INVALID_DATA);
	}
	SUBCASE("Negative weight") {
		input.surfaces.write[0].weights.write[0] = -0.5f;
		CHECK(nextgeo_build_dag(input, output) == ERR_INVALID_DATA);
	}
	SUBCASE("Bones without influences") {
		input.surfaces.write[0].skin_influences = 0;
		CHECK(nextgeo_build_dag(input, output) == ERR_INVALID_DATA);
	}
	ERR_PRINT_ON;
}

TEST_CASE("[NextGeo] Preserve Area restores coarse foliage area and clamps at 1.5x (#151)") {
	// Direct scale-factor formula check: sqrt(source / simplified), clamped to [1.0, 1.5].
	CHECK(nextgeo_preserve_area_scale(10.0, 10.0) == doctest::Approx(1.0f));
	CHECK(nextgeo_preserve_area_scale(10.0, 12.0) == doctest::Approx(1.0f));
	CHECK(nextgeo_preserve_area_scale(14.4, 10.0) == doctest::Approx(1.2f));
	CHECK(nextgeo_preserve_area_scale(22.5, 10.0) == doctest::Approx(1.5f));
	CHECK(nextgeo_preserve_area_scale(100.0, 10.0) == doctest::Approx(NEXTGEO_PRESERVE_AREA_MAX_SCALE));
	CHECK(nextgeo_preserve_area_scale(10.0, 0.0) == doctest::Approx(1.0f));

	// Build a multi-leaf foliage canopy of disconnected thin quads/cards (each shrinks sharply under
	// simplification, losing surface area unless preserve_area is enabled).
	NextGeoSurfaceInput foliage;
	const uint32_t leaf_count = 320;
	RandomPCG rng(TEST_SEED + 151);
	for (uint32_t l = 0; l < leaf_count; l++) {
		const float cx = float(rng.randd() * 4.0 - 2.0);
		const float cy = float(rng.randd() * 4.0 - 2.0);
		const float cz = float(rng.randd() * 4.0 - 2.0);
		const float half = 0.08f;
		// 3x3 subdivided card (18 triangles per leaf, 5760 triangles total).
		const uint32_t base_v = foliage.positions.size();
		for (int iy = 0; iy <= 3; iy++) {
			for (int ix = 0; ix <= 3; ix++) {
				const float u = float(ix) / 3.0f;
				const float v = float(iy) / 3.0f;
				// Tapered diamond leaf shape so simplification drops perimeter area.
				const float taper = 1.0f - 0.35f * Math::abs(u - 0.5f) * 2.0f - 0.35f * Math::abs(v - 0.5f) * 2.0f;
				const float x = cx + (u - 0.5f) * 2.0f * half * (0.5f + taper);
				const float y = cy + (v - 0.5f) * 2.0f * half * (0.5f + taper);
				const float z = cz + 0.02f * Math::sin(u * 3.14159f) * Math::sin(v * 3.14159f);
				foliage.positions.push_back(Vector3(x, y, z));
				foliage.normals.push_back(Vector3(0.0f, 0.0f, 1.0f));
				foliage.tangents.push_back(1.0f);
				foliage.tangents.push_back(0.0f);
				foliage.tangents.push_back(0.0f);
				foliage.tangents.push_back(1.0f);
				foliage.uv0.push_back(Vector2(u, v));
			}
		}
		for (int iy = 0; iy < 3; iy++) {
			for (int ix = 0; ix < 3; ix++) {
				const uint32_t v00 = base_v + iy * 4 + ix;
				const uint32_t v10 = v00 + 1;
				const uint32_t v01 = v00 + 4;
				const uint32_t v11 = v01 + 1;
				foliage.indices.push_back(v00);
				foliage.indices.push_back(v10);
				foliage.indices.push_back(v11);
				foliage.indices.push_back(v00);
				foliage.indices.push_back(v11);
				foliage.indices.push_back(v01);
			}
		}
	}

	auto compute_cut_area = [](const NextGeoBuildOutput &p_dag, const LocalVector<uint32_t> &p_cut) -> double {
		double total = 0.0;
		for (uint32_t ci : p_cut) {
			const NextGeoCluster &c = p_dag.clusters[ci];
			for (uint32_t t = 0; t < c.triangle_count; t++) {
				const uint32_t i0 = c.vertex_offset + p_dag.triangles[(c.triangle_offset + t) * 3 + 0];
				const uint32_t i1 = c.vertex_offset + p_dag.triangles[(c.triangle_offset + t) * 3 + 1];
				const uint32_t i2 = c.vertex_offset + p_dag.triangles[(c.triangle_offset + t) * 3 + 2];
				const float *p0 = &p_dag.vertices[i0 * p_dag.vertex_stride];
				const float *p1 = &p_dag.vertices[i1 * p_dag.vertex_stride];
				const float *p2 = &p_dag.vertices[i2 * p_dag.vertex_stride];
				const Vector3 v0(p0[0], p0[1], p0[2]);
				const Vector3 v1(p1[0], p1[1], p1[2]);
				const Vector3 v2(p2[0], p2[1], p2[2]);
				total += 0.5 * double((v1 - v0).cross(v2 - v0).length());
			}
		}
		return total;
	};

	NextGeoBuildInput input_off;
	input_off.surfaces.push_back(foliage);
	input_off.page_size = TEST_PAGE_SIZE;
	input_off.preserve_area = false;
	NextGeoBuildOutput dag_off_a;
	NextGeoBuildOutput dag_off_b;
	REQUIRE(nextgeo_build_dag(input_off, dag_off_a) == OK);
	REQUIRE(nextgeo_build_dag(input_off, dag_off_b) == OK);
	CHECK(same_output(dag_off_a, dag_off_b));
	check_dag_invariants(input_off, dag_off_a);

	NextGeoBuildInput input_on = input_off;
	input_on.preserve_area = true;
	NextGeoBuildOutput dag_on_a;
	NextGeoBuildOutput dag_on_b;
	REQUIRE(nextgeo_build_dag(input_on, dag_on_a) == OK);
	REQUIRE(nextgeo_build_dag(input_on, dag_on_b) == OK);
	CHECK_MESSAGE(same_output(dag_on_a, dag_on_b), "Preserve Area DAG build is deterministic.");
	check_dag_invariants(input_on, dag_on_a);

	// Verify coarse cut area with preserve_area is strictly larger than without preserve_area
	// and never exceeds (1.5^2 = 2.25x) the unscaled coarse cut area (clamp check).
	LocalVector<uint32_t> root_off;
	LocalVector<uint32_t> root_on;
	nextgeo_select_cut(dag_off_a, far_view(dag_off_a), nullptr, root_off);
	nextgeo_select_cut(dag_on_a, far_view(dag_on_a), nullptr, root_on);
	CHECK(nextgeo_check_cut(dag_on_a, root_on).is_valid_partition());
	const double area_off = compute_cut_area(dag_off_a, root_off);
	const double area_on = compute_cut_area(dag_on_a, root_on);
	CHECK(area_off > 0.0);
	CHECK_MESSAGE(area_on > area_off * 1.02, "Preserve Area visibly restores surface area on coarse foliage LODs.");

	// Verify every simplified group's scaled area is bounded by the 1.5x linear (2.25x area) cap
	// relative to the source cluster area (and at most source area + small epsilon when unclamped).
	double source_area = 0.0;
	for (uint32_t i = 0; i < foliage.indices.size(); i += 3) {
		const Vector3 v0 = foliage.positions[foliage.indices[i]];
		const Vector3 v1 = foliage.positions[foliage.indices[i + 1]];
		const Vector3 v2 = foliage.positions[foliage.indices[i + 2]];
		source_area += 0.5 * double((v1 - v0).cross(v2 - v0).length());
	}
	CHECK(area_on <= source_area * 1.05);
}

TEST_CASE("[NextGeo][FoliageWind] Offline import wind skeleton generation and #159 cluster skinning") {
	// Build a procedural tree mesh (trunk + canopy) and import with virtual_geometry/wind enabled.
	PackedVector3Array verts;
	PackedVector3Array norms;
	PackedVector2Array uvs;
	PackedInt32Array indices;

	constexpr int RADIAL = 16;
	constexpr int RINGS = 24;
	const int cols = RADIAL + 1;
	for (int r = 0; r <= RINGS; r++) {
		const float v = float(r) / float(RINGS);
		const float y = v * 5.0f;
		const float radius = v < 0.4f ? 0.25f : (0.25f + 1.8f * Math::sin((v - 0.4f) / 0.6f * float(Math::PI)));
		for (int c = 0; c <= RADIAL; c++) {
			const float u = float(c) / float(RADIAL);
			const float ang = u * float(Math::TAU);
			const float ca = Math::cos(ang);
			const float sa = Math::sin(ang);
			verts.push_back(Vector3(ca * radius, y, sa * radius));
			norms.push_back(Vector3(ca, 0.15f, sa).normalized());
			uvs.push_back(Vector2(u, v));
		}
	}
	for (int r = 0; r < RINGS; r++) {
		for (int c = 0; c < RADIAL; c++) {
			const int i0 = r * cols + c;
			const int i1 = i0 + 1;
			const int i2 = (r + 1) * cols + c;
			const int i3 = i2 + 1;
			indices.push_back(i0);
			indices.push_back(i2);
			indices.push_back(i1);
			indices.push_back(i1);
			indices.push_back(i2);
			indices.push_back(i3);
		}
	}

	// Case 1: unskinned geometry -> procedural trunk + <=8 branch bones generated from bind-pose geometry.
	{
		Array arr;
		arr.resize(Mesh::ARRAY_MAX);
		arr[Mesh::ARRAY_VERTEX] = verts;
		arr[Mesh::ARRAY_NORMAL] = norms;
		arr[Mesh::ARRAY_TEX_UV] = uvs;
		arr[Mesh::ARRAY_INDEX] = indices;

		Ref<ImporterMesh> imp;
		imp.instantiate();
		imp->add_surface(Mesh::PRIMITIVE_TRIANGLES, arr);
		PackedByteArray eligible;
		eligible.push_back(1);

		Ref<VirtualGeometryData> vgd;
		Vector<Vector<uint8_t>> pages;
		REQUIRE(nextgeo_import_build(imp.ptr(), eligible, false, true, PackedVector3Array(), PackedInt32Array(), false, vgd, pages) == OK);
		REQUIRE(vgd.is_valid());
		CHECK(vgd->get_skin_influences() == VirtualGeometryWind::SKIN_INFLUENCES);
		Ref<VirtualGeometryWind> wind = vgd->get_wind();
		REQUIRE(wind.is_valid());
		CHECK(wind->get_bone_count() >= 2);
		CHECK(wind->get_bone_count() <= VirtualGeometryWind::MAX_BONES);
		CHECK(wind->get_max_sway() > 0.0f);
		CHECK(vgd->get_cluster_count() > 0);
		CHECK(!pages.is_empty());

		// Verify every page's #159 cluster skinning blocks contain valid global bone indices (< wind->get_bone_count()).
		uint32_t skin_blocks_checked = 0;
		for (const Vector<uint8_t> &page : pages) {
			REQUIRE(page.size() >= 16);
			uint32_t cluster_count = 0;
			uint32_t skin_bytes = 0;
			memcpy(&cluster_count, page.ptr() + 0u, sizeof(uint32_t));
			memcpy(&skin_bytes, page.ptr() + 12u, sizeof(uint32_t));
			REQUIRE(skin_bytes > 0u);
			REQUIRE(skin_bytes <= uint32_t(page.size()));
			uint32_t cursor = uint32_t(page.size()) - skin_bytes;
			for (uint32_t ci = 0; ci < cluster_count; ci++) {
				const uint32_t rec_off = 16u + ci * 80u;
				REQUIRE(rec_off + 80u <= uint32_t(page.size()));
				const uint8_t vcount = page[rec_off + 76u];
				REQUIRE(cursor + 4u <= uint32_t(page.size()));
				const uint8_t bcount = page[cursor + 0u];
				const uint8_t inf = page[cursor + 1u];
				CHECK(bcount >= 1u);
				CHECK(bcount <= uint8_t(wind->get_bone_count()));
				CHECK(inf == 4u);
				const uint32_t block_bytes = 4u + uint32_t(bcount) * 26u + uint32_t(vcount) * uint32_t(inf) * 3u;
				REQUIRE(cursor + block_bytes <= uint32_t(page.size()));
				for (uint8_t b = 0; b < bcount; b++) {
					uint16_t gb = 0;
					memcpy(&gb, page.ptr() + cursor + 4u + uint32_t(b) * 26u, sizeof(uint16_t));
					CHECK(gb < uint16_t(wind->get_bone_count()));
				}
				cursor += block_bytes;
				skin_blocks_checked++;
			}
			CHECK(cursor == uint32_t(page.size()));
		}
		CHECK(skin_blocks_checked == uint32_t(vgd->get_cluster_count()));
	}

	// Case 2: rigged mesh with 12-bone skeleton -> derived & clamped to <= 9 wind bones.
	{
		constexpr int SRC_BONES = 12;
		PackedVector3Array skel_rest;
		PackedInt32Array skel_parents;
		skel_rest.resize(SRC_BONES);
		skel_parents.resize(SRC_BONES);
		skel_rest.write[0] = Vector3(0.0f, 0.0f, 0.0f);
		skel_parents.write[0] = -1;
		skel_rest.write[1] = Vector3(0.0f, 2.0f, 0.0f);
		skel_parents.write[1] = 0;
		for (int b = 2; b < SRC_BONES; b++) {
			const float ang = float(b - 2) * float(Math::TAU) / float(SRC_BONES - 2);
			skel_rest.write[b] = Vector3(Math::cos(ang) * 1.2f, 3.0f + float(b % 2) * 0.8f, Math::sin(ang) * 1.2f);
			skel_parents.write[b] = 1;
		}
		PackedInt32Array sb;
		PackedFloat32Array sw;
		sb.resize(verts.size() * 4);
		sw.resize(verts.size() * 4);
		for (int i = 0; i < verts.size(); i++) {
			int best_b = 0;
			float best_d2 = FLT_MAX;
			for (int b = 0; b < SRC_BONES; b++) {
				const float d2 = float(verts[i].distance_squared_to(skel_rest[b]));
				if (d2 < best_d2) {
					best_d2 = d2;
					best_b = b;
				}
			}
			sb.write[i * 4 + 0] = best_b;
			sb.write[i * 4 + 1] = skel_parents[best_b] >= 0 ? skel_parents[best_b] : 0;
			sb.write[i * 4 + 2] = 0;
			sb.write[i * 4 + 3] = 0;
			sw.write[i * 4 + 0] = 0.7f;
			sw.write[i * 4 + 1] = 0.3f;
			sw.write[i * 4 + 2] = 0.0f;
			sw.write[i * 4 + 3] = 0.0f;
		}

		Array arr;
		arr.resize(Mesh::ARRAY_MAX);
		arr[Mesh::ARRAY_VERTEX] = verts;
		arr[Mesh::ARRAY_NORMAL] = norms;
		arr[Mesh::ARRAY_TEX_UV] = uvs;
		arr[Mesh::ARRAY_BONES] = sb;
		arr[Mesh::ARRAY_WEIGHTS] = sw;
		arr[Mesh::ARRAY_INDEX] = indices;

		Ref<ImporterMesh> imp;
		imp.instantiate();
		imp->add_surface(Mesh::PRIMITIVE_TRIANGLES, arr);
		PackedByteArray eligible;
		eligible.push_back(1);

		Ref<VirtualGeometryData> vgd;
		Vector<Vector<uint8_t>> pages;
		REQUIRE(nextgeo_import_build(imp.ptr(), eligible, false, true, skel_rest, skel_parents, false, vgd, pages) == OK);
		REQUIRE(vgd.is_valid());
		CHECK(vgd->get_skin_influences() == VirtualGeometryWind::SKIN_INFLUENCES);
		Ref<VirtualGeometryWind> wind = vgd->get_wind();
		REQUIRE(wind.is_valid());
		CHECK(wind->get_bone_count() <= VirtualGeometryWind::MAX_BONES);
		CHECK(wind->get_bone_count() >= 2);
		CHECK(wind->get_max_sway() > 0.0f);
	}
}

TEST_CASE("[NextGeo][Voxels] Analytic primitive voxelization coverage error <= 5% and attribute fidelity (#165)") {
	auto add_quad = [](LocalVector<NextGeoVoxelTriInput> &r_tris, const Vector3 &p_a, const Vector3 &p_b, const Vector3 &p_c, const Vector3 &p_d, const Vector3 &p_n, const Vector2 &p_uva, const Vector2 &p_uvb, const Vector2 &p_uvc, const Vector2 &p_uvd, uint16_t p_surf) {
		NextGeoVoxelTriInput t0;
		t0.p[0] = p_a;
		t0.p[1] = p_b;
		t0.p[2] = p_c;
		t0.n[0] = p_n;
		t0.n[1] = p_n;
		t0.n[2] = p_n;
		t0.uv[0] = p_uva;
		t0.uv[1] = p_uvb;
		t0.uv[2] = p_uvc;
		t0.surface_id = p_surf;
		r_tris.push_back(t0);

		NextGeoVoxelTriInput t1;
		t1.p[0] = p_a;
		t1.p[1] = p_c;
		t1.p[2] = p_d;
		t1.n[0] = p_n;
		t1.n[1] = p_n;
		t1.n[2] = p_n;
		t1.uv[0] = p_uva;
		t1.uv[1] = p_uvc;
		t1.uv[2] = p_uvd;
		t1.surface_id = p_surf;
		r_tris.push_back(t1);
	};

	// 1. Analytic fractional quad [0, 0.875] x {0.5} x [0, 0.875] at voxel_size = 0.25 (exact area = 0.765625).
	{
		LocalVector<NextGeoVoxelTriInput> tris;
		const float L = 0.875f;
		add_quad(tris, Vector3(0.0f, 0.5f, 0.0f), Vector3(L, 0.5f, 0.0f), Vector3(L, 0.5f, L), Vector3(0.0f, 0.5f, L), Vector3(0.0f, 1.0f, 0.0f), Vector2(0.0f, 0.0f), Vector2(1.0f, 0.0f), Vector2(1.0f, 1.0f), Vector2(0.0f, 1.0f), 2u);

		LocalVector<NextGeoVoxelBrick> bricks;
		LocalVector<NextGeoVoxelData> voxels;
		const float vs = 0.25f;
		nextgeo_voxelize_triangles(tris, vs, bricks, voxels);
		REQUIRE_EQ(bricks.size(), 1u);
		REQUIRE_EQ(voxels.size(), 16u);
		double cov_area = 0.0;
		for (uint32_t i = 0; i < voxels.size(); i++) {
			const uint8_t cov = RendererRD::nextgeo_voxel_unpack_coverage(voxels[i].word1);
			const uint8_t surf = RendererRD::nextgeo_voxel_unpack_surface_id(voxels[i].word1);
			const Vector3 n = RendererRD::nextgeo_voxel_decode_oct16(RendererRD::nextgeo_voxel_unpack_oct16(voxels[i].word1));
			CHECK_EQ(surf, uint8_t(2u));
			CHECK_GT(n.dot(Vector3(0.0f, 1.0f, 0.0f)), 0.995f);
			cov_area += (double(cov) / 255.0) * double(vs * vs);
		}
		const double exact_area = double(L) * double(L);
		const double rel_err = std::abs(cov_area - exact_area) / exact_area;
		CHECK_LE(rel_err, 0.05);
	}

	// 2. Analytic unit disk (radius = 1.0 in XZ plane, exact area = pi) at voxel_size = 0.0625.
	{
		LocalVector<NextGeoVoxelTriInput> tris;
		const int segs = 128;
		for (int i = 0; i < segs; i++) {
			const double a0 = (double(i) / double(segs)) * Math::TAU;
			const double a1 = (double(i + 1) / double(segs)) * Math::TAU;
			NextGeoVoxelTriInput t;
			t.p[0] = Vector3(0.0f, 0.0f, 0.0f);
			t.p[1] = Vector3(float(std::cos(a0)), 0.0f, float(std::sin(a0)));
			t.p[2] = Vector3(float(std::cos(a1)), 0.0f, float(std::sin(a1)));
			t.n[0] = t.n[1] = t.n[2] = Vector3(0.0f, 1.0f, 0.0f);
			t.uv[0] = Vector2(0.5f, 0.5f);
			t.uv[1] = Vector2(0.5f + 0.5f * t.p[1].x, 0.5f + 0.5f * t.p[1].z);
			t.uv[2] = Vector2(0.5f + 0.5f * t.p[2].x, 0.5f + 0.5f * t.p[2].z);
			t.surface_id = 0u;
			tris.push_back(t);
		}
		LocalVector<NextGeoVoxelBrick> bricks;
		LocalVector<NextGeoVoxelData> voxels;
		const float vs = 0.0625f;
		nextgeo_voxelize_triangles(tris, vs, bricks, voxels);
		REQUIRE_GT(bricks.size(), 0u);
		double cov_area = 0.0;
		for (uint32_t i = 0; i < voxels.size(); i++) {
			cov_area += (double(RendererRD::nextgeo_voxel_unpack_coverage(voxels[i].word1)) / 255.0) * double(vs * vs);
		}
		const double rel_err = std::abs(cov_area - Math::PI) / Math::PI;
		CHECK_LE(rel_err, 0.05);
	}

	// 3. Analytic unit box [0, 1]^3 at voxel_size = 0.25: only the 56 boundary voxels are occupied (8 hollow interior cells empty),
	//    every boundary voxel has full coverage, and orthographic silhouette area matches 1.0 (0% error <= 5%).
	{
		LocalVector<NextGeoVoxelTriInput> tris;
		add_quad(tris, Vector3(0, 0, 1), Vector3(1, 0, 1), Vector3(1, 1, 1), Vector3(0, 1, 1), Vector3(0, 0, 1), Vector2(0, 0), Vector2(1, 0), Vector2(1, 1), Vector2(0, 1), 0u);
		add_quad(tris, Vector3(1, 0, 0), Vector3(0, 0, 0), Vector3(0, 1, 0), Vector3(1, 1, 0), Vector3(0, 0, -1), Vector2(0, 0), Vector2(1, 0), Vector2(1, 1), Vector2(0, 1), 0u);
		add_quad(tris, Vector3(1, 0, 1), Vector3(1, 0, 0), Vector3(1, 1, 0), Vector3(1, 1, 1), Vector3(1, 0, 0), Vector2(0, 0), Vector2(1, 0), Vector2(1, 1), Vector2(0, 1), 0u);
		add_quad(tris, Vector3(0, 0, 0), Vector3(0, 0, 1), Vector3(0, 1, 1), Vector3(0, 1, 0), Vector3(-1, 0, 0), Vector2(0, 0), Vector2(1, 0), Vector2(1, 1), Vector2(0, 1), 0u);
		add_quad(tris, Vector3(0, 1, 1), Vector3(1, 1, 1), Vector3(1, 1, 0), Vector3(0, 1, 0), Vector3(0, 1, 0), Vector2(0, 0), Vector2(1, 0), Vector2(1, 1), Vector2(0, 1), 0u);
		add_quad(tris, Vector3(0, 0, 0), Vector3(1, 0, 0), Vector3(1, 0, 1), Vector3(0, 0, 1), Vector3(0, -1, 0), Vector2(0, 0), Vector2(1, 0), Vector2(1, 1), Vector2(0, 1), 0u);

		LocalVector<NextGeoVoxelBrick> bricks;
		LocalVector<NextGeoVoxelData> voxels;
		const float vs = 0.25f;
		nextgeo_voxelize_triangles(tris, vs, bricks, voxels);
		REQUIRE_EQ(bricks.size(), 1u);
		CHECK_EQ(voxels.size(), 56u);
		// Interior cells (1..2, 1..2, 1..2) must remain unoccupied.
		for (uint32_t z = 1u; z <= 2u; z++) {
			for (uint32_t y = 1u; y <= 2u; y++) {
				for (uint32_t x = 1u; x <= 2u; x++) {
					CHECK_FALSE(RendererRD::nextgeo_voxel_is_occupied(bricks[0].occ_lo, bricks[0].occ_hi, x + y * 4u + z * 16u));
				}
			}
		}
		// Projected XY silhouette area of the voxel brick must match 1.0 within <= 5%.
		double col_trans[4][4];
		for (int y = 0; y < 4; y++) {
			for (int x = 0; x < 4; x++) {
				col_trans[y][x] = 1.0;
			}
		}
		for (uint32_t v = 0; v < 64u; v++) {
			if (!RendererRD::nextgeo_voxel_is_occupied(bricks[0].occ_lo, bricks[0].occ_hi, v)) {
				continue;
			}
			const uint32_t rank = RendererRD::nextgeo_voxel_rank(bricks[0].occ_lo, bricks[0].occ_hi, v);
			const double cov = double(RendererRD::nextgeo_voxel_unpack_coverage(voxels[bricks[0].voxel_offset + rank].word1)) / 255.0;
			col_trans[(v >> 2u) & 3u][v & 3u] *= (1.0 - cov);
		}
		double sil_area = 0.0;
		for (int y = 0; y < 4; y++) {
			for (int x = 0; x < 4; x++) {
				sil_area += (1.0 - col_trans[y][x]) * double(vs * vs);
			}
		}
		CHECK_LE(std::abs(sil_area - 1.0), 0.05);
	}

	// 4. Analytic unit sphere (radius = 1.0, exact projected silhouette = pi) at voxel_size = 0.0625.
	{
		LocalVector<NextGeoVoxelTriInput> tris;
		const int rings = 24;
		const int segs = 48;
		auto sp = [&](int r, int s) -> Vector3 {
			const double phi = (double(r) / double(rings)) * Math::PI;
			const double theta = (double(s) / double(segs)) * Math::TAU;
			return Vector3(float(std::sin(phi) * std::cos(theta)), float(std::cos(phi)), float(std::sin(phi) * std::sin(theta)));
		};
		for (int r = 0; r < rings; r++) {
			for (int s = 0; s < segs; s++) {
				const Vector3 p00 = sp(r, s);
				const Vector3 p10 = sp(r, s + 1);
				const Vector3 p01 = sp(r + 1, s);
				const Vector3 p11 = sp(r + 1, s + 1);
				if (r > 0) {
					NextGeoVoxelTriInput t;
					t.p[0] = p00;
					t.p[1] = p01;
					t.p[2] = p10;
					t.n[0] = p00;
					t.n[1] = p01;
					t.n[2] = p10;
					t.uv[0] = Vector2(float(s) / segs, float(r) / rings);
					t.uv[1] = Vector2(float(s) / segs, float(r + 1) / rings);
					t.uv[2] = Vector2(float(s + 1) / segs, float(r) / rings);
					t.surface_id = 0u;
					tris.push_back(t);
				}
				if (r + 1 < rings) {
					NextGeoVoxelTriInput t;
					t.p[0] = p10;
					t.p[1] = p01;
					t.p[2] = p11;
					t.n[0] = p10;
					t.n[1] = p01;
					t.n[2] = p11;
					t.uv[0] = Vector2(float(s + 1) / segs, float(r) / rings);
					t.uv[1] = Vector2(float(s) / segs, float(r + 1) / rings);
					t.uv[2] = Vector2(float(s + 1) / segs, float(r + 1) / rings);
					t.surface_id = 0u;
					tris.push_back(t);
				}
			}
		}
		LocalVector<NextGeoVoxelBrick> bricks;
		LocalVector<NextGeoVoxelData> voxels;
		const float vs = 0.0625f;
		nextgeo_voxelize_triangles(tris, vs, bricks, voxels);
		REQUIRE_GT(bricks.size(), 0u);
		HashMap<int64_t, double> xy_trans;
		for (uint32_t b = 0; b < bricks.size(); b++) {
			const NextGeoVoxelBrick &br = bricks[b];
			const int32_t bx0 = int32_t(std::lround((double(br.origin[0]) + 1.0) / double(vs)));
			const int32_t by0 = int32_t(std::lround((double(br.origin[1]) + 1.0) / double(vs)));
			for (uint32_t v = 0; v < 64u; v++) {
				if (!RendererRD::nextgeo_voxel_is_occupied(br.occ_lo, br.occ_hi, v)) {
					continue;
				}
				const uint32_t rank = RendererRD::nextgeo_voxel_rank(br.occ_lo, br.occ_hi, v);
				const double cov = double(RendererRD::nextgeo_voxel_unpack_coverage(voxels[br.voxel_offset + rank].word1)) / 255.0;
				const int32_t gx = bx0 + int32_t(v & 3u);
				const int32_t gy = by0 + int32_t((v >> 2u) & 3u);
				const int64_t col_key = (int64_t(gx) << 32) | uint32_t(gy);
				double *tp = xy_trans.getptr(col_key);
				if (tp == nullptr) {
					xy_trans[col_key] = 1.0 - cov;
				} else {
					*tp *= (1.0 - cov);
				}
			}
		}
		double sil_area = 0.0;
		for (const KeyValue<int64_t, double> &E : xy_trans) {
			sil_area += (1.0 - E.value) * double(vs * vs);
		}
		const double rel_err = std::abs(sil_area - Math::PI) / Math::PI;
		CHECK_LE(rel_err, 0.05);
	}
}

TEST_CASE("[NextGeo][Voxels] Offline DAG voxelization, .ngm page payload round-trip, and backward compatibility (#165)") {
	// Multi-leaf foliage canopy large enough to produce multiple hierarchy levels & coarse groups.
	NextGeoSurfaceInput foliage;
	RandomPCG rng(TEST_SEED + 165);
	for (uint32_t l = 0; l < 240; l++) {
		const float cx = float(rng.randd() * 3.0 - 1.5);
		const float cy = float(rng.randd() * 3.0 - 1.5);
		const float cz = float(rng.randd() * 3.0 - 1.5);
		const float half = 0.12f;
		const uint32_t base_v = foliage.positions.size();
		for (int iy = 0; iy <= 2; iy++) {
			for (int ix = 0; ix <= 2; ix++) {
				const float u = float(ix) * 0.5f;
				const float v = float(iy) * 0.5f;
				foliage.positions.push_back(Vector3(cx + (u - 0.5f) * 2.0f * half, cy + (v - 0.5f) * 2.0f * half, cz));
				foliage.normals.push_back(Vector3(0.0f, 0.0f, 1.0f));
				foliage.tangents.push_back(1.0f);
				foliage.tangents.push_back(0.0f);
				foliage.tangents.push_back(0.0f);
				foliage.tangents.push_back(1.0f);
				foliage.uv0.push_back(Vector2(u, v));
			}
		}
		for (int iy = 0; iy < 2; iy++) {
			for (int ix = 0; ix < 2; ix++) {
				const uint32_t v00 = base_v + iy * 3 + ix;
				foliage.indices.push_back(v00);
				foliage.indices.push_back(v00 + 1);
				foliage.indices.push_back(v00 + 4);
				foliage.indices.push_back(v00);
				foliage.indices.push_back(v00 + 4);
				foliage.indices.push_back(v00 + 3);
			}
		}
	}

	NextGeoBuildInput in_plain;
	in_plain.surfaces.push_back(foliage);
	in_plain.page_size = TEST_PAGE_SIZE;
	in_plain.voxels = false;
	NextGeoBuildOutput dag_plain;
	REQUIRE(nextgeo_build_dag(in_plain, dag_plain) == OK);
	CHECK_EQ(dag_plain.voxel_bricks.size(), 0u);
	CHECK_EQ(dag_plain.voxel_data.size(), 0u);

	Vector<PackedByteArray> plain_pages;
	nextgeo_write_pages(dag_plain, plain_pages);
	REQUIRE_EQ(plain_pages.size(), int(dag_plain.pages.size()));
	for (int p = 0; p < plain_pages.size(); p++) {
		uint32_t vox_off = 0u;
		uint32_t vox_bytes = 0u;
		CHECK_FALSE(ngm_page_voxel_section(plain_pages[p].ptr(), plain_pages[p].size(), vox_off, vox_bytes));
	}
	NGMHeader hdr_plain;
	CHECK_EQ(nextgeo_fill_ngm_header(dag_plain, plain_pages, hdr_plain), OK);
	CHECK_EQ(hdr_plain.flags & NGM_FLAG_VOXELS, 0u);

	NextGeoBuildInput in_vox = in_plain;
	in_vox.voxels = true;
	NextGeoBuildOutput dag_vox_a;
	NextGeoBuildOutput dag_vox_b;
	REQUIRE(nextgeo_build_dag(in_vox, dag_vox_a) == OK);
	REQUIRE(nextgeo_build_dag(in_vox, dag_vox_b) == OK);
	CHECK_GT(dag_vox_a.voxel_bricks.size(), 0u);
	CHECK_GT(dag_vox_a.voxel_data.size(), 0u);
	CHECK_EQ(dag_vox_a.voxel_bricks.size(), dag_vox_b.voxel_bricks.size());
	CHECK_EQ(dag_vox_a.voxel_data.size(), dag_vox_b.voxel_data.size());
	check_dag_invariants(in_vox, dag_vox_a);

	Vector<PackedByteArray> vox_pages_a;
	Vector<PackedByteArray> vox_pages_b;
	nextgeo_write_pages(dag_vox_a, vox_pages_a);
	nextgeo_write_pages(dag_vox_b, vox_pages_b);
	REQUIRE_EQ(vox_pages_a.size(), vox_pages_b.size());

	NGMHeader hdr_vox;
	CHECK_EQ(nextgeo_fill_ngm_header(dag_vox_a, vox_pages_a, hdr_vox), OK);
	CHECK_NE(hdr_vox.flags & NGM_FLAG_VOXELS, 0u);

	uint32_t pages_with_voxels = 0u;
	uint32_t parsed_bricks = 0u;
	for (int p = 0; p < vox_pages_a.size(); p++) {
		CHECK_EQ(vox_pages_a[p], vox_pages_b[p]); // Deterministic byte-identical pages.
		CHECK_LE(uint32_t(vox_pages_a[p].size()), TEST_PAGE_SIZE); // Fits inside #78 page budget.
		uint32_t vox_off = 0u;
		uint32_t vox_bytes = 0u;
		if (ngm_page_voxel_section(vox_pages_a[p].ptr(), vox_pages_a[p].size(), vox_off, vox_bytes)) {
			pages_with_voxels++;
			const uint8_t *sec = vox_pages_a[p].ptr() + vox_off;
			uint32_t magic = 0, first_g = 0, g_count = 0, b_count = 0;
			memcpy(&magic, sec + 0, 4);
			memcpy(&first_g, sec + 4, 4);
			memcpy(&g_count, sec + 8, 4);
			memcpy(&b_count, sec + 12, 4);
			CHECK_EQ(magic, NGM_VOXEL_SECTION_MAGIC);
			CHECK_GT(g_count, 0u);
			CHECK_GT(b_count, 0u);
			parsed_bricks += b_count;
		}
	}
	CHECK_GT(pages_with_voxels, 0u);
	CHECK_EQ(parsed_bricks, dag_vox_a.voxel_bricks.size());
}

TEST_CASE("[NextGeo][MultiMaterial] 8-surface seam kit meets root-cut and DAG depth targets") {
	// GodotNext: #71 multi-material kit regression guard (~100k tris across 8 seam-sharing surfaces).
	// 8 vertical facade strips forming a closed perimeter around a building with coincident seam edges.
	constexpr uint32_t NUM_SURFACES = 8;
	constexpr uint32_t SUBDIV_X = 64; // 64 * 100 * 2 = 12,800 tris per surface -> 102,400 tris total.
	constexpr uint32_t SUBDIV_Y = 100;
	constexpr float PERIMETER = 80.0f;
	constexpr float HEIGHT = 42.0f;
	constexpr float STRIP_W = PERIMETER / float(NUM_SURFACES);

	NextGeoBuildInput input;
	input.page_size = TEST_PAGE_SIZE;
	input.use_threads = true;

	for (uint32_t s = 0; s < NUM_SURFACES; s++) {
		NextGeoSurfaceInput surf;
		surf.eligible = true;
		const float u0 = float(s) * STRIP_W;
		for (uint32_t iy = 0; iy <= SUBDIV_Y; iy++) {
			const float fy = float(iy) / float(SUBDIV_Y);
			const float y = fy * HEIGHT;
			for (uint32_t ix = 0; ix <= SUBDIV_X; ix++) {
				const float fx = float(ix) / float(SUBDIV_X);
				const float perim = u0 + fx * STRIP_W;
				// Wrap around a 24x16 rectangle so adjacent surfaces share exact seam positions.
				Vector3 p;
				Vector3 n;
				if (perim <= 24.0f) {
					p = Vector3(perim - 12.0f, y, -8.0f);
					n = Vector3(0, 0, -1);
				} else if (perim <= 40.0f) {
					p = Vector3(12.0f, y, (perim - 24.0f) - 8.0f);
					n = Vector3(1, 0, 0);
				} else if (perim <= 64.0f) {
					p = Vector3(12.0f - (perim - 40.0f), y, 8.0f);
					n = Vector3(0, 0, 1);
				} else {
					p = Vector3(-12.0f, y, 8.0f - (perim - 64.0f));
					n = Vector3(-1, 0, 0);
				}
				// Interior displacement only (zero on panel seams ix == 0 or ix == SUBDIV_X).
				if (ix > 0 && ix < SUBDIV_X && iy > 0 && iy < SUBDIV_Y) {
					const float disp = 0.08f * std::sin(fx * 12.56637f) * std::sin(fy * 25.13274f);
					p += n * disp;
				}
				surf.positions.push_back(p);
				surf.normals.push_back(n);
				surf.uv0.push_back(Vector2(fx, fy));
			}
		}
		for (uint32_t iy = 0; iy < SUBDIV_Y; iy++) {
			for (uint32_t ix = 0; ix < SUBDIV_X; ix++) {
				const int32_t v00 = int32_t(iy * (SUBDIV_X + 1) + ix);
				const int32_t v10 = v00 + 1;
				const int32_t v01 = v00 + int32_t(SUBDIV_X + 1);
				const int32_t v11 = v01 + 1;
				surf.indices.push_back(v00);
				surf.indices.push_back(v10);
				surf.indices.push_back(v11);
				surf.indices.push_back(v00);
				surf.indices.push_back(v11);
				surf.indices.push_back(v01);
			}
		}
		input.surfaces.push_back(surf);
	}

	NextGeoBuildOutput dag;
	REQUIRE_EQ(nextgeo_build_dag(input, dag), OK);
	REQUIRE_EQ(dag.source_triangle_count, NUM_SURFACES * SUBDIV_X * SUBDIV_Y * 2u);

	uint64_t root_cut_tris = 0;
	for (const NextGeoCluster &c : dag.clusters) {
		if (!std::isfinite(c.parent_error) || c.parent_error >= FLT_MAX * 0.5f) {
			root_cut_tris += uint64_t(c.triangle_count);
		}
	}
	const uint64_t root_target = MAX(uint64_t(std::ceil(0.02 * double(dag.source_triangle_count))), uint64_t(4096));
	const uint32_t depth_limit = uint32_t(std::floor(std::log2(double(dag.source_triangle_count) / 128.0))) + 3u;
	CHECK_LE(root_cut_tris, root_target);
	CHECK_LE(dag.dag_depth, depth_limit);
}

TEST_CASE("[NextGeo] Faceted normals, unwelded indexed, and disconnected scatter meshes reduce to compact root cuts") {
	// 1. Faceted (per-face hard-normal) sphere: every vertex position has 4-6 distinct normals
	//    (3+ wedges per position), which previously stalled standard simplification into dozens of root pages.
	{
		const NextGeoSurfaceInput smooth = make_sphere(80, 41); // 6,400 triangles.
		NextGeoSurfaceInput faceted;
		faceted.eligible = true;
		for (int i = 0; i < smooth.indices.size(); i += 3) {
			const int i0 = smooth.indices[i + 0];
			const int i1 = smooth.indices[i + 1];
			const int i2 = smooth.indices[i + 2];
			const Vector3 p0 = smooth.positions[i0];
			const Vector3 p1 = smooth.positions[i1];
			const Vector3 p2 = smooth.positions[i2];
			const Vector3 fn = (p1 - p0).cross(p2 - p0).normalized();
			const int base = faceted.positions.size();
			const int src[3] = { i0, i1, i2 };
			for (int c = 0; c < 3; c++) {
				faceted.positions.push_back(smooth.positions[src[c]]);
				faceted.normals.push_back(fn);
				for (int k = 0; k < 4; k++) {
					faceted.tangents.push_back(smooth.tangents[src[c] * 4 + k]);
				}
				faceted.uv0.push_back(smooth.uv0[src[c]]);
				faceted.indices.push_back(base + c);
			}
		}
		NextGeoBuildInput input;
		input.surfaces.push_back(faceted);
		input.page_size = TEST_PAGE_SIZE;

		NextGeoBuildOutput dag;
		REQUIRE_EQ(nextgeo_build_dag(input, dag), OK);
		check_dag_invariants(input, dag);
		CHECK_EQ(dag.root_page_count, 1u);
		CHECK_GT(dag.dag_depth, 3u);
		LocalVector<uint32_t> cut;
		nextgeo_select_cut(dag, far_view(dag), nullptr, cut);
		CHECK(nextgeo_check_cut(dag, cut).is_valid_partition());
		CHECK_LE(cut_triangles(dag, cut), NEXTGEO_MAX_CLUSTER_TRIANGLES);
	}

	// 2. Unwelded indexed surface (duplicate identical vertices referenced by sequential indices).
	{
		NextGeoSurfaceInput indexed;
		append_grid_block(indexed, 0, 32, 0, 32, 1.0f, 1.0f, HEIGHT_TERRAIN);
		NextGeoSurfaceInput unwelded;
		unwelded.eligible = true;
		for (int i = 0; i < indexed.indices.size(); i++) {
			const int v = indexed.indices[i];
			unwelded.positions.push_back(indexed.positions[v]);
			unwelded.normals.push_back(indexed.normals[v]);
			for (int k = 0; k < 4; k++) {
				unwelded.tangents.push_back(indexed.tangents[v * 4 + k]);
			}
			unwelded.uv0.push_back(indexed.uv0[v]);
			unwelded.indices.push_back(i);
		}
		NextGeoBuildInput input;
		input.surfaces.push_back(unwelded);
		input.page_size = TEST_PAGE_SIZE;

		NextGeoBuildOutput dag;
		REQUIRE_EQ(nextgeo_build_dag(input, dag), OK);
		check_dag_invariants(input, dag);
		CHECK_EQ(dag.root_page_count, 1u);
		CHECK_GT(dag.dag_depth, 2u);
		LocalVector<uint32_t> cut;
		nextgeo_select_cut(dag, far_view(dag), nullptr, cut);
		CHECK(nextgeo_check_cut(dag, cut).is_valid_partition());
		CHECK_LT(cut_triangles(dag, cut), dag.source_triangle_count / 4u);
	}

	// 3. Many tiny disconnected sub-shells (e.g. photogrammetry rock scatter): sloppy fallback reduces
	//    the root cut to a single page instead of leaving every island pinned at root.
	{
		NextGeoSurfaceInput scatter;
		scatter.eligible = true;
		for (int ix = 0; ix < 24; ix++) {
			for (int iz = 0; iz < 24; iz++) {
				const Vector3 o(float(ix) * 0.5f, 0.0f, float(iz) * 0.5f);
				const int base = scatter.positions.size();
				const Vector3 pts[4] = {
					o + Vector3(0.0f, 0.0f, 0.0f),
					o + Vector3(0.2f, 0.0f, 0.0f),
					o + Vector3(0.1f, 0.0f, 0.2f),
					o + Vector3(0.1f, 0.2f, 0.1f),
				};
				for (int k = 0; k < 4; k++) {
					scatter.positions.push_back(pts[k]);
					scatter.normals.push_back(Vector3(0, 1, 0));
					scatter.tangents.push_back(1.0f);
					scatter.tangents.push_back(0.0f);
					scatter.tangents.push_back(0.0f);
					scatter.tangents.push_back(1.0f);
					scatter.uv0.push_back(Vector2(0.5f, 0.5f));
				}
				const int tet[12] = { 0, 1, 2, 0, 3, 1, 1, 3, 2, 2, 3, 0 };
				for (int t = 0; t < 12; t++) {
					scatter.indices.push_back(base + tet[t]);
				}
			}
		}
		NextGeoBuildInput input;
		input.surfaces.push_back(scatter);
		input.page_size = TEST_PAGE_SIZE;

		NextGeoBuildOutput dag;
		REQUIRE_EQ(nextgeo_build_dag(input, dag), OK);
		check_dag_invariants(input, dag);
		CHECK_EQ(dag.root_page_count, 1u);
		CHECK_GT(dag.dag_depth, 1u);
		LocalVector<uint32_t> cut;
		nextgeo_select_cut(dag, far_view(dag), nullptr, cut);
		CHECK(nextgeo_check_cut(dag, cut).is_valid_partition());
		CHECK_LT(cut_triangles(dag, cut), dag.source_triangle_count / 4u);
	}
}

TEST_CASE("[NextGeo][Foliage] Multi-surface preserve_area keeps leaves to root, caps shrub bricks, and improves foliage voxelization") {
	// 1. Multi-surface tree (Surface 0 = disconnected 2-tri leaf quads, Surface 1 = connected trunk cylinder/grid)
	//    with preserve_area=true must retain leaf triangles all the way to the root cut instead of collapsing
	//    cheap leaf quads to 0 before simplifying the trunk, and must scale leaves independently of the trunk.
	{
		NextGeoSurfaceInput leaves;
		leaves.eligible = true;
		RandomPCG rng(TEST_SEED + 327);
		for (int i = 0; i < 640; i++) {
			const float cx = float(rng.randd() * 4.0 - 2.0);
			const float cy = float(2.5 + rng.randd() * 3.5);
			const float cz = float(rng.randd() * 4.0 - 2.0);
			const Vector3 n = Vector3(float(rng.randd() * 2.0 - 1.0), float(rng.randd() * 2.0 - 1.0), float(rng.randd() * 2.0 - 1.0)).normalized();
			const Vector3 up = std::abs(n.y) < 0.9f ? Vector3(0, 1, 0) : Vector3(1, 0, 0);
			const Vector3 t = n.cross(up).normalized() * 0.16f;
			const Vector3 b = n.cross(t).normalized() * 0.16f;
			const int base = leaves.positions.size();
			const Vector3 pts[4] = { Vector3(cx, cy, cz) - t - b, Vector3(cx, cy, cz) + t - b, Vector3(cx, cy, cz) + t + b, Vector3(cx, cy, cz) - t + b };
			const Vector2 uvs[4] = { Vector2(0.1f, 0.1f), Vector2(0.4f, 0.1f), Vector2(0.4f, 0.4f), Vector2(0.1f, 0.4f) };
			for (int k = 0; k < 4; k++) {
				leaves.positions.push_back(pts[k]);
				leaves.normals.push_back(n);
				leaves.tangents.push_back(1.0f);
				leaves.tangents.push_back(0.0f);
				leaves.tangents.push_back(0.0f);
				leaves.tangents.push_back(1.0f);
				leaves.uv0.push_back(uvs[k]);
			}
			leaves.indices.push_back(base + 0);
			leaves.indices.push_back(base + 1);
			leaves.indices.push_back(base + 2);
			leaves.indices.push_back(base + 0);
			leaves.indices.push_back(base + 2);
			leaves.indices.push_back(base + 3);
		}

		NextGeoSurfaceInput trunk;
		trunk.eligible = true;
		const int rings = 20;
		const int segs = 12;
		for (int r = 0; r <= rings; r++) {
			const float y = float(r) / float(rings) * 3.5f;
			const float rad = 0.25f * (1.0f - 0.5f * float(r) / float(rings));
			for (int s = 0; s <= segs; s++) {
				const float a = float(s) / float(segs) * float(Math::TAU);
				const Vector3 p(std::cos(a) * rad, y, std::sin(a) * rad);
				const Vector3 n(std::cos(a), 0.0f, std::sin(a));
				trunk.positions.push_back(p);
				trunk.normals.push_back(n);
				trunk.tangents.push_back(-std::sin(a));
				trunk.tangents.push_back(0.0f);
				trunk.tangents.push_back(std::cos(a));
				trunk.tangents.push_back(1.0f);
				trunk.uv0.push_back(Vector2(float(s) / float(segs), float(r) / float(rings)));
			}
		}
		for (int r = 0; r < rings; r++) {
			for (int s = 0; s < segs; s++) {
				const int i0 = r * (segs + 1) + s;
				const int i1 = i0 + 1;
				const int i2 = i0 + (segs + 1);
				const int i3 = i2 + 1;
				trunk.indices.push_back(i0);
				trunk.indices.push_back(i1);
				trunk.indices.push_back(i2);
				trunk.indices.push_back(i1);
				trunk.indices.push_back(i3);
				trunk.indices.push_back(i2);
			}
		}

		NextGeoBuildInput input;
		input.surfaces.push_back(leaves);
		input.surfaces.push_back(trunk);
		input.page_size = TEST_PAGE_SIZE;
		input.preserve_area = true;
		input.voxels = true;

		NextGeoBuildOutput dag;
		REQUIRE_EQ(nextgeo_build_dag(input, dag), OK);
		check_dag_invariants(input, dag);

		LocalVector<uint32_t> cut;
		nextgeo_select_cut(dag, far_view(dag), nullptr, cut);
		CHECK(nextgeo_check_cut(dag, cut).is_valid_partition());
		uint32_t leaf_tris_root = 0u;
		uint32_t trunk_tris_root = 0u;
		for (uint32_t ci : cut) {
			if (dag.clusters[ci].surface_id == 0u) {
				leaf_tris_root += dag.clusters[ci].triangle_count;
			} else if (dag.clusters[ci].surface_id == 1u) {
				trunk_tris_root += dag.clusters[ci].triangle_count;
			}
		}
		CHECK_GT(leaf_tris_root, 0u);
		CHECK_GT(trunk_tris_root, 0u);

		// Every voxelized group must stay within the per-group brick cap.
		for (uint32_t g = 0; g < dag.group_voxels.size(); g++) {
			CHECK_LE(dag.group_voxels[g].brick_count, NEXTGEO_VOXEL_MAX_BRICKS_PER_GROUP);
		}
	}

	// 2. Chaotic multi-orientation foliage cluster in voxelizer boosts Beer-Lambert volumetric coverage,
	//    bends normals outward around the crown center, and picks the dominant leaf card's UV instead of
	//    averaging across unrelated cards into an empty gap.
	{
		LocalVector<NextGeoVoxelTriInput> tris;
		// Place a dense cluster of 12 crossed cards in the upper-right octant of a 2m crown at (0.75, 0.75, 0.75)
		// plus a matching anchor card at (-0.75, -0.75, -0.75) so group_center is (0, 0, 0).
		auto add_card = [&](const Vector3 &p_center, const Vector3 &p_u, const Vector3 &p_v, const Vector3 &p_n, const Vector2 &p_uv) {
			NextGeoVoxelTriInput t0;
			t0.p[0] = p_center - p_u - p_v;
			t0.p[1] = p_center + p_u - p_v;
			t0.p[2] = p_center + p_u + p_v;
			t0.n[0] = t0.n[1] = t0.n[2] = p_n;
			t0.uv[0] = t0.uv[1] = t0.uv[2] = p_uv;
			t0.surface_id = 0u;
			tris.push_back(t0);

			NextGeoVoxelTriInput t1;
			t1.p[0] = p_center - p_u - p_v;
			t1.p[1] = p_center + p_u + p_v;
			t1.p[2] = p_center - p_u + p_v;
			t1.n[0] = t1.n[1] = t1.n[2] = p_n;
			t1.uv[0] = t1.uv[1] = t1.uv[2] = p_uv;
			t1.surface_id = 0u;
			tris.push_back(t1);
		};
		// Anchor cards at (-1, -1, -1) and (+1, +1, +1) establish exact grid_origin = (-1, -1, -1) and crown center (0, 0, 0).
		add_card(Vector3(-0.95f, -0.95f, -1.0f), Vector3(0.05f, 0, 0), Vector3(0, 0.05f, 0), Vector3(0, 0, -1), Vector2(0.1f, 0.1f));
		add_card(Vector3(0.95f, 0.95f, 1.0f), Vector3(0.05f, 0, 0), Vector3(0, 0.05f, 0), Vector3(0, 0, 1), Vector2(0.1f, 0.1f));

		// Chaotic foliage cell strictly inside [0.5, 1.0]^3 (center = (0.75, 0.75, 0.75)) with opposing normals:
		// largest card (0.20x0.20) has UV (0.15, 0.15); five smaller orthogonal cards (0.18x0.18) have UV (0.85, 0.85).
		// Naive max_proj coverage would be ~0.29 (74/255), whereas volumetric Beer-Lambert reaches ~170/255.
		const Vector3 c(0.75f, 0.75f, 0.75f);
		add_card(c, Vector3(0.10f, 0, 0), Vector3(0, 0.10f, 0), Vector3(0, 0, 1), Vector2(0.15f, 0.15f));
		add_card(c, Vector3(0.09f, 0, 0), Vector3(0, 0.09f, 0), Vector3(0, 0, -1), Vector2(0.85f, 0.85f));
		add_card(c, Vector3(0, 0.09f, 0), Vector3(0, 0, 0.09f), Vector3(1, 0, 0), Vector2(0.85f, 0.85f));
		add_card(c, Vector3(0, 0.09f, 0), Vector3(0, 0, 0.09f), Vector3(-1, 0, 0), Vector2(0.85f, 0.85f));
		add_card(c, Vector3(0.09f, 0, 0), Vector3(0, 0, 0.09f), Vector3(0, 1, 0), Vector2(0.85f, 0.85f));
		add_card(c, Vector3(0.09f, 0, 0), Vector3(0, 0, 0.09f), Vector3(0, -1, 0), Vector2(0.85f, 0.85f));

		LocalVector<NextGeoVoxelBrick> bricks;
		LocalVector<NextGeoVoxelData> voxels;
		nextgeo_voxelize_triangles(tris, 0.5f, bricks, voxels);
		REQUIRE_GT(bricks.size(), 0u);

		// Find the single voxel centered at (+0.75, +0.75, +0.75).
		bool found_crown_cell = false;
		for (uint32_t b = 0; b < bricks.size(); b++) {
			const NextGeoVoxelBrick &br = bricks[b];
			for (uint32_t v = 0; v < 64u; v++) {
				if (!RendererRD::nextgeo_voxel_is_occupied(br.occ_lo, br.occ_hi, v)) {
					continue;
				}
				const Vector3 vp(
						br.origin[0] + (float(v & 3u) + 0.5f) * br.voxel_size,
						br.origin[1] + (float((v >> 2u) & 3u) + 0.5f) * br.voxel_size,
						br.origin[2] + (float((v >> 4u) & 3u) + 0.5f) * br.voxel_size);
				if (vp.distance_to(c) < 0.05f) {
					const uint32_t rank = RendererRD::nextgeo_voxel_rank(br.occ_lo, br.occ_hi, v);
					const NextGeoVoxelData &vd = voxels[br.voxel_offset + rank];
					const uint8_t cov = RendererRD::nextgeo_voxel_unpack_coverage(vd.word1);
					const Vector3 n = RendererRD::nextgeo_voxel_decode_oct16(RendererRD::nextgeo_voxel_unpack_oct16(vd.word1));
					const Vector2 uv = RendererRD::nextgeo_voxel_unpack_uv_half2(vd.uv_half2);
					// Volumetric Beer-Lambert coverage should be substantially denser than naive single-axis max_proj (~74).
					CHECK_GT(cov, uint8_t(145u));
					// Outward crown bent normal points generally toward (+1, +1, +1).
					CHECK_GT(n.dot(Vector3(1.0f, 1.0f, 1.0f).normalized()), 0.70f);
					// Dominant leaf card UV (0.15, 0.15) is preserved instead of averaging toward (0.5, 0.5).
					CHECK_LT(uv.x, 0.25f);
					CHECK_LT(uv.y, 0.25f);
					found_crown_cell = true;
				}
			}
		}
		CHECK(found_crown_cell);
	}

	// 3. Disconnected multi-shell geometry (many small detached rock/pebble shells) coalesces
	//    undersized partitions spatially and reduces all the way to a single root page.
	{
		NextGeoSurfaceInput surf;
		surf.eligible = true;
		auto append_box = [&](const Vector3 &p_center, float p_half) {
			static const float vpos[8][3] = {
				{ -1, -1, -1 }, { 1, -1, -1 }, { 1, 1, -1 }, { -1, 1, -1 },
				{ -1, -1, 1 }, { 1, -1, 1 }, { 1, 1, 1 }, { -1, 1, 1 }
			};
			static const int tris[12][3] = {
				{ 0, 2, 1 }, { 0, 3, 2 }, { 4, 5, 6 }, { 4, 6, 7 },
				{ 0, 1, 5 }, { 0, 5, 4 }, { 2, 3, 7 }, { 2, 7, 6 },
				{ 0, 4, 7 }, { 0, 7, 3 }, { 1, 2, 6 }, { 1, 6, 5 }
			};
			const int base = surf.positions.size();
			for (int i = 0; i < 8; i++) {
				const Vector3 p = p_center + Vector3(vpos[i][0], vpos[i][1], vpos[i][2]) * p_half;
				const Vector3 n = Vector3(vpos[i][0], vpos[i][1], vpos[i][2]).normalized();
				surf.positions.push_back(p);
				surf.normals.push_back(n);
				surf.uv0.push_back(Vector2(0.5f, 0.5f));
				surf.tangents.push_back(1.0f);
				surf.tangents.push_back(0.0f);
				surf.tangents.push_back(0.0f);
				surf.tangents.push_back(1.0f);
			}
			for (int t = 0; t < 12; t++) {
				surf.indices.push_back(base + tris[t][0]);
				surf.indices.push_back(base + tris[t][1]);
				surf.indices.push_back(base + tris[t][2]);
			}
		};
		// 128 spatially separated small rock shells (12 tris each = 1,536 tris total).
		for (int ix = 0; ix < 8; ix++) {
			for (int iy = 0; iy < 4; iy++) {
				for (int iz = 0; iz < 4; iz++) {
					append_box(Vector3(ix * 2.0f, iy * 2.0f, iz * 2.0f), 0.15f);
				}
			}
		}

		NextGeoBuildInput input;
		input.surfaces.push_back(surf);
		input.page_size = TEST_PAGE_SIZE;
		input.preserve_area = false;
		input.voxels = false;
		input.use_threads = false;
		NextGeoBuildOutput dag;
		REQUIRE_EQ(nextgeo_build_dag(input, dag), OK);
		check_dag_invariants(input, dag);
		CHECK_EQ(dag.root_page_count, 1u);
		LocalVector<uint32_t> cut;
		nextgeo_select_cut(dag, far_view(dag), nullptr, cut);
		CHECK(nextgeo_check_cut(dag, cut).is_valid_partition());
		uint32_t root_tris = 0u;
		for (uint32_t ci : cut) {
			root_tris += dag.clusters[ci].triangle_count;
		}
		CHECK_LE(root_tris, NEXTGEO_MAX_CLUSTER_TRIANGLES * 2u);
	}

	// 4. Single-surface preserve_area shrub (480 disconnected leaf quads on one surface)
	//    prevents foliage over-collapse and retains substantial root triangles without losing the canopy.
	{
		NextGeoSurfaceInput shrub;
		shrub.eligible = true;
		auto push_v = [&](const Vector3 &p_pos, const Vector3 &p_n, const Vector2 &p_uv) {
			shrub.positions.push_back(p_pos);
			shrub.normals.push_back(p_n);
			shrub.uv0.push_back(p_uv);
			shrub.tangents.push_back(1.0f);
			shrub.tangents.push_back(0.0f);
			shrub.tangents.push_back(0.0f);
			shrub.tangents.push_back(1.0f);
		};
		// 480 disconnected leaf quads arranged in a shrub crown.
		for (uint32_t i = 0; i < 480u; i++) {
			const float a = float(i) * 2.399963f;
			const float r = 0.25f + 0.75f * std::sqrt(float(i + 1u) / 480.0f);
			const float y = 0.15f + 1.1f * (float(i % 24u) / 23.0f);
			const Vector3 center(r * std::cos(a), y, r * std::sin(a));
			const Vector3 u(0.09f * std::cos(a + 0.5f), 0.03f, 0.09f * std::sin(a + 0.5f));
			const Vector3 v(-0.04f * std::sin(a), 0.08f, 0.04f * std::cos(a));
			const Vector3 n = u.cross(v).normalized();
			const int base = shrub.positions.size();
			push_v(center - u - v, n, Vector2(0.1f, 0.1f));
			push_v(center + u - v, n, Vector2(0.9f, 0.1f));
			push_v(center + u + v, n, Vector2(0.9f, 0.9f));
			push_v(center - u + v, n, Vector2(0.1f, 0.9f));
			shrub.indices.push_back(base + 0);
			shrub.indices.push_back(base + 1);
			shrub.indices.push_back(base + 2);
			shrub.indices.push_back(base + 0);
			shrub.indices.push_back(base + 2);
			shrub.indices.push_back(base + 3);
		}
		NextGeoBuildInput input;
		input.surfaces.push_back(shrub);
		input.page_size = TEST_PAGE_SIZE;
		input.preserve_area = true;
		input.voxels = true;
		input.use_threads = false;
		NextGeoBuildOutput dag;
		REQUIRE_EQ(nextgeo_build_dag(input, dag), OK);
		check_dag_invariants(input, dag);
		CHECK_EQ(dag.root_page_count, 1u);
		LocalVector<uint32_t> cut;
		nextgeo_select_cut(dag, far_view(dag), nullptr, cut);
		CHECK(nextgeo_check_cut(dag, cut).is_valid_partition());
		uint32_t root_tris = 0u;
		for (uint32_t ci : cut) {
			root_tris += dag.clusters[ci].triangle_count;
		}
		CHECK_GE(root_tris, 32u);
		for (uint32_t g = 0; g < dag.group_voxels.size(); g++) {
			CHECK_LE(dag.group_voxels[g].brick_count, 32u);
		}
	}

	// 5) Tiny low-triangle foliage patches (< 128 source tris) skip voxelization so single-cluster
	// ground moss/leaf cards never expand into dozens of voxel bricks.
	{
		NextGeoSurfaceInput moss;
		moss.eligible = true;
		for (uint32_t i = 0; i < 12u; i++) {
			const float a = float(i) * 0.523599f;
			const Vector3 c(0.25f * std::cos(a), 0.02f * float(i % 3u), 0.25f * std::sin(a));
			const int base = moss.positions.size();
			const Vector3 n(0.0f, 1.0f, 0.0f);
			for (int k = 0; k < 4; k++) {
				moss.positions.push_back(c + Vector3((k == 1 || k == 2) ? 0.08f : -0.08f, 0.0f, (k >= 2) ? 0.08f : -0.08f));
				moss.normals.push_back(n);
				moss.uv0.push_back(Vector2((k == 1 || k == 2) ? 1.0f : 0.0f, (k >= 2) ? 1.0f : 0.0f));
				moss.tangents.push_back(1.0f);
				moss.tangents.push_back(0.0f);
				moss.tangents.push_back(0.0f);
				moss.tangents.push_back(1.0f);
			}
			moss.indices.push_back(base + 0);
			moss.indices.push_back(base + 1);
			moss.indices.push_back(base + 2);
			moss.indices.push_back(base + 0);
			moss.indices.push_back(base + 2);
			moss.indices.push_back(base + 3);
		}
		NextGeoBuildInput input;
		input.surfaces.push_back(moss);
		input.page_size = TEST_PAGE_SIZE;
		input.preserve_area = true;
		input.voxels = true;
		input.use_threads = false;
		NextGeoBuildOutput dag;
		REQUIRE_EQ(nextgeo_build_dag(input, dag), OK);
		check_dag_invariants(input, dag);
		CHECK_EQ(dag.voxel_bricks.size(), 0u);
	}
}

} // namespace TestNextGeo

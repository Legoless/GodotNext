/**************************************************************************/
/*  next_gi_src.cpp                                                       */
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

#include "next_gi_src.h"

#include "core/config/project_settings.h"
#include "core/io/image.h"
#include "core/io/marshalls.h"
#include "core/math/aabb.h"
#include "core/math/math_funcs.h"
#include "core/math/projection.h"
#include "core/object/callable_mp.h"
#include "core/os/os.h"
#include "core/string/print_string.h"
#include "core/variant/variant.h"
#include "servers/rendering/renderer_geometry_instance.h"
#include "servers/rendering/renderer_rd/environment/next_gi.h"
#include "servers/rendering/renderer_rd/environment/next_gi_far_field.h"
#include "servers/rendering/renderer_rd/environment/next_gi_rt_scene.h"
#include "servers/rendering/renderer_rd/renderer_scene_render_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/mesh_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_server.h"
#include "servers/rendering/rendering_server_globals.h"
#include "servers/rendering/storage/virtual_mesh_storage.h"

#include <algorithm>

namespace RendererRD {

static const Vector3 _nextgi_src_axis_seeds[6] = {
	Vector3(1, 0, 0),
	Vector3(-1, 0, 0),
	Vector3(0, 1, 0),
	Vector3(0, -1, 0),
	Vector3(0, 0, 1),
	Vector3(0, 0, -1),
};

Transform3D NextGICardDesc::get_transform() const {
	return Transform3D(Basis(axis_u, axis_v, axis_n), origin);
}

static uint32_t _nextgi_src_card_texels(float p_extent, float p_texel_size) {
	// The small tolerance keeps an exact multiple of the texel size from rounding up.
	const float texels = Math::ceil(p_extent / p_texel_size - 0.001f);
	return uint32_t(CLAMP(texels, float(NEXTGI_SRC_CARD_MIN_TEXELS), float(NEXTGI_SRC_CARD_MAX_TEXELS)));
}

void nextgi_src_cluster_cards(const float *p_positions, uint32_t p_vertex_count, const uint32_t *p_indices, uint32_t p_index_count, NextGICardClusterResult &r_result) {
	r_result.cards.clear();
	r_result.max_extent = 0.0f;
	r_result.texel_size = 0.0f;
	r_result.total_area = 0.0f;
	if (p_positions == nullptr || p_indices == nullptr || p_vertex_count == 0) {
		return;
	}

	struct Triangle {
		Vector3 normal;
		float area = 0.0f;
		uint32_t index[3] = {};
	};

	auto position = [p_positions](uint32_t p_index) {
		return Vector3(p_positions[p_index * 3 + 0], p_positions[p_index * 3 + 1], p_positions[p_index * 3 + 2]);
	};

	LocalVector<Triangle> triangles;
	triangles.reserve(p_index_count / 3);
	AABB bounds;
	bool has_bounds = false;
	for (uint32_t i = 0; i + 2 < p_index_count; i += 3) {
		const uint32_t a = p_indices[i + 0];
		const uint32_t b = p_indices[i + 1];
		const uint32_t c = p_indices[i + 2];
		if (a >= p_vertex_count || b >= p_vertex_count || c >= p_vertex_count) {
			continue;
		}
		const Vector3 pa = position(a);
		const Vector3 pb = position(b);
		const Vector3 pc = position(c);
		if (!has_bounds) {
			bounds = AABB(pa, Vector3());
			has_bounds = true;
		} else {
			bounds.expand_to(pa);
		}
		bounds.expand_to(pb);
		bounds.expand_to(pc);

		// Godot's front faces wind clockwise (Plane(a, b, c) with CLOCKWISE), so the outward normal
		// is (c - a) x (b - a).
		const Vector3 cross = (pc - pa).cross(pb - pa);
		const real_t length = cross.length();
		if (!(length > CMP_EPSILON2)) {
			continue;
		}
		Triangle triangle;
		triangle.normal = cross / length;
		triangle.area = float(length) * 0.5f;
		triangle.index[0] = a;
		triangle.index[1] = b;
		triangle.index[2] = c;
		triangles.push_back(triangle);
		r_result.total_area += triangle.area;
	}
	if (triangles.is_empty() || !has_bounds) {
		return;
	}
	r_result.max_extent = float(bounds.get_longest_axis_size());
	if (!(r_result.max_extent > 0.0f)) {
		return;
	}
	const float texel_size = r_result.max_extent / float(NEXTGI_SRC_CARD_MAX_TEXELS);
	r_result.texel_size = texel_size;

	// Seeds: the six axes, then the face normals farthest from every seed so far.
	LocalVector<Vector3> centers;
	for (const Vector3 &axis : _nextgi_src_axis_seeds) {
		centers.push_back(axis);
	}
	const real_t seed_cos = Math::cos(Math::deg_to_rad(real_t(NEXTGI_SRC_SEED_MIN_ANGLE_DEGREES)));
	while (centers.size() < NEXTGI_SRC_MAX_CARDS_PER_MESH) {
		real_t worst_dot = 2.0;
		uint32_t worst = 0;
		for (uint32_t t = 0; t < triangles.size(); t++) {
			real_t best_dot = -2.0;
			for (const Vector3 &center : centers) {
				best_dot = MAX(best_dot, triangles[t].normal.dot(center));
			}
			if (best_dot < worst_dot) {
				worst_dot = best_dot;
				worst = t;
			}
		}
		if (worst_dot >= seed_cos) {
			break;
		}
		centers.push_back(triangles[worst].normal);
	}

	// Area-weighted k-means on the face normals.
	const uint32_t cluster_count = centers.size();
	LocalVector<uint32_t> assignment;
	assignment.resize(triangles.size());
	LocalVector<Vector3> sums;
	LocalVector<float> areas;
	sums.resize(cluster_count);
	areas.resize(cluster_count);
	for (uint32_t iteration = 0; iteration < NEXTGI_SRC_KMEANS_ITERATIONS; iteration++) {
		for (uint32_t c = 0; c < cluster_count; c++) {
			sums[c] = Vector3();
			areas[c] = 0.0f;
		}
		for (uint32_t t = 0; t < triangles.size(); t++) {
			uint32_t best = 0;
			real_t best_dot = -2.0;
			for (uint32_t c = 0; c < cluster_count; c++) {
				const real_t d = triangles[t].normal.dot(centers[c]);
				if (d > best_dot) {
					best_dot = d;
					best = c;
				}
			}
			assignment[t] = best;
			sums[best] += triangles[t].normal * triangles[t].area;
			areas[best] += triangles[t].area;
		}
		for (uint32_t c = 0; c < cluster_count; c++) {
			if (areas[c] > 0.0f && sums[c].length() > CMP_EPSILON) {
				centers[c] = sums[c].normalized();
			}
		}
	}

	// Merge clusters under the area fraction into the neighbor with the closest mean normal,
	// smallest first, until none is left or one cluster remains.
	LocalVector<bool> alive;
	alive.resize(cluster_count);
	uint32_t alive_count = 0;
	for (uint32_t c = 0; c < cluster_count; c++) {
		alive[c] = areas[c] > 0.0f;
		alive_count += alive[c] ? 1 : 0;
	}
	const float merge_area = r_result.total_area * NEXTGI_SRC_MERGE_AREA_FRACTION;
	while (alive_count > 1) {
		uint32_t smallest = UINT32_MAX;
		for (uint32_t c = 0; c < cluster_count; c++) {
			if (alive[c] && areas[c] < merge_area && (smallest == UINT32_MAX || areas[c] < areas[smallest])) {
				smallest = c;
			}
		}
		if (smallest == UINT32_MAX) {
			break;
		}
		uint32_t nearest = UINT32_MAX;
		real_t nearest_dot = -2.0;
		for (uint32_t c = 0; c < cluster_count; c++) {
			if (c == smallest || !alive[c]) {
				continue;
			}
			const real_t d = centers[c].dot(centers[smallest]);
			if (d > nearest_dot) {
				nearest_dot = d;
				nearest = c;
			}
		}
		for (uint32_t t = 0; t < triangles.size(); t++) {
			if (assignment[t] == smallest) {
				assignment[t] = nearest;
			}
		}
		sums[nearest] += sums[smallest];
		areas[nearest] += areas[smallest];
		if (sums[nearest].length() > CMP_EPSILON) {
			centers[nearest] = sums[nearest].normalized();
		}
		alive[smallest] = false;
		alive_count--;
	}

	// Split normal clusters that contain (u, v)-occluded interior depth layers (e.g., concave
	// courtyards or single-mesh multi-room shells) up to NEXTGI_SRC_MAX_CARDS_PER_MESH. Convex
	// boxes and non-overlapping step/L meshes have zero (u, v) front-layer occlusion and stay
	// unchanged.
	struct DepthSplitCandidate {
		uint32_t cluster = UINT32_MAX;
		uint32_t depth = UINT32_MAX;
		real_t outer_n_min = Math::INF;
		float occluded_area = 0.0f;
		LocalVector<uint32_t> inner_tris;
	};
	auto cluster_basis = [](const Vector3 &p_n, Vector3 &r_u, Vector3 &r_v) {
		int reference_axis = 0;
		for (int axis = 1; axis < 3; axis++) {
			if (Math::abs(p_n[axis]) < Math::abs(p_n[reference_axis])) {
				reference_axis = axis;
			}
		}
		Vector3 reference;
		reference[reference_axis] = 1.0;
		r_u = (reference - p_n * p_n.dot(reference)).normalized();
		r_v = p_n.cross(r_u);
	};

	LocalVector<bool> is_inner_split;
	LocalVector<real_t> split_outer_n_min;
	LocalVector<uint32_t> split_depth;
	is_inner_split.resize(centers.size());
	split_outer_n_min.resize(centers.size());
	split_depth.resize(centers.size());
	for (uint32_t c = 0; c < centers.size(); c++) {
		is_inner_split[c] = false;
		split_outer_n_min[c] = Math::INF;
		split_depth[c] = 0;
	}

	const real_t min_depth_gap = real_t(texel_size) * 4.0;
	while (alive_count < NEXTGI_SRC_MAX_CARDS_PER_MESH) {
		DepthSplitCandidate best_split;
		for (uint32_t c = 0; c < centers.size(); c++) {
			if (!alive[c]) {
				continue;
			}
			const Vector3 n = centers[c];
			Vector3 u, v;
			cluster_basis(n, u, v);
			real_t pn_min = Math::INF, pn_max = -Math::INF;
			real_t u_min = Math::INF, u_max = -Math::INF;
			real_t v_min = Math::INF, v_max = -Math::INF;
			for (uint32_t t = 0; t < triangles.size(); t++) {
				if (assignment[t] != c) {
					continue;
				}
				const Vector3 p0 = position(triangles[t].index[0]);
				const Vector3 p1 = position(triangles[t].index[1]);
				const Vector3 p2 = position(triangles[t].index[2]);
				const real_t pn = ((p0 + p1 + p2) * (real_t(1.0) / real_t(3.0))).dot(n);
				pn_min = MIN(pn_min, pn);
				pn_max = MAX(pn_max, pn);
				for (const Vector3 &p : { p0, p1, p2 }) {
					const real_t pu = p.dot(u);
					const real_t pv = p.dot(v);
					u_min = MIN(u_min, pu);
					u_max = MAX(u_max, pu);
					v_min = MIN(v_min, pv);
					v_max = MAX(v_max, pv);
				}
			}
			if (pn_max - pn_min < min_depth_gap) {
				continue;
			}
			const real_t u_span = u_max - u_min;
			const real_t v_span = v_max - v_min;
			if (!(u_span > CMP_EPSILON) || !(v_span > CMP_EPSILON)) {
				continue;
			}
			// Area-weighted 1D 2-means along pn initialized at [pn_min, pn_max].
			real_t c_inner = pn_min;
			real_t c_outer = pn_max;
			for (int iter = 0; iter < 6; iter++) {
				real_t sum_in = 0.0, sum_out = 0.0;
				real_t area_in = 0.0, area_out = 0.0;
				const real_t mid = (c_inner + c_outer) * 0.5;
				for (uint32_t t = 0; t < triangles.size(); t++) {
					if (assignment[t] != c) {
						continue;
					}
					const Vector3 p0 = position(triangles[t].index[0]);
					const Vector3 p1 = position(triangles[t].index[1]);
					const Vector3 p2 = position(triangles[t].index[2]);
					const real_t pn = ((p0 + p1 + p2) * (real_t(1.0) / real_t(3.0))).dot(n);
					if (pn > mid) {
						sum_out += pn * triangles[t].area;
						area_out += triangles[t].area;
					} else {
						sum_in += pn * triangles[t].area;
						area_in += triangles[t].area;
					}
				}
				if (!(area_in > 0.0) || !(area_out > 0.0)) {
					break;
				}
				c_inner = sum_in / area_in;
				c_outer = sum_out / area_out;
			}
			const real_t split_pn = (c_inner + c_outer) * 0.5;
			// 32x32 exact 2D front-depth buffer over the entire cluster so:
			// (1) curved/convex single-layer meshes never false-positive from coarse AABB overlap, and
			// (2) unoccluded stepped foreground tiers (such as a colonnade roof inside a courtyard
			//     ring whose outer roof is higher) stay on the outer card rather than falling into the
			//     inner card and occluding the floor beneath them.
			constexpr int OCC_RES = 32;
			real_t front_depth[OCC_RES * OCC_RES];
			for (int oi = 0; oi < OCC_RES * OCC_RES; oi++) {
				front_depth[oi] = -Math::INF;
			}
			auto project_tri_2d = [&](uint32_t p_t, real_t &r_x0, real_t &r_y0, real_t &r_x1, real_t &r_y1, real_t &r_x2, real_t &r_y2, real_t &r_d0, real_t &r_d1, real_t &r_d2) {
				const Vector3 p0 = position(triangles[p_t].index[0]);
				const Vector3 p1 = position(triangles[p_t].index[1]);
				const Vector3 p2 = position(triangles[p_t].index[2]);
				r_d0 = p0.dot(n);
				r_d1 = p1.dot(n);
				r_d2 = p2.dot(n);
				r_x0 = ((p0.dot(u) - u_min) / u_span) * real_t(OCC_RES);
				r_y0 = ((p0.dot(v) - v_min) / v_span) * real_t(OCC_RES);
				r_x1 = ((p1.dot(u) - u_min) / u_span) * real_t(OCC_RES);
				r_y1 = ((p1.dot(v) - v_min) / v_span) * real_t(OCC_RES);
				r_x2 = ((p2.dot(u) - u_min) / u_span) * real_t(OCC_RES);
				r_y2 = ((p2.dot(v) - v_min) / v_span) * real_t(OCC_RES);
			};
			for (uint32_t t = 0; t < triangles.size(); t++) {
				if (assignment[t] != c) {
					continue;
				}
				real_t x0, y0, x1, y1, x2, y2, d0, d1, d2;
				project_tri_2d(t, x0, y0, x1, y1, x2, y2, d0, d1, d2);
				const real_t area2 = (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0);
				if (Math::abs(area2) <= real_t(1e-8)) {
					continue;
				}
				const real_t inv_area2 = real_t(1.0) / area2;
				const int gx0 = CLAMP(int(Math::floor(MIN(x0, MIN(x1, x2)))), 0, OCC_RES - 1);
				const int gx1 = CLAMP(int(Math::floor(MAX(x0, MAX(x1, x2)))), 0, OCC_RES - 1);
				const int gy0 = CLAMP(int(Math::floor(MIN(y0, MIN(y1, y2)))), 0, OCC_RES - 1);
				const int gy1 = CLAMP(int(Math::floor(MAX(y0, MAX(y1, y2)))), 0, OCC_RES - 1);
				for (int gy = gy0; gy <= gy1; gy++) {
					const real_t py = real_t(gy) + real_t(0.5);
					for (int gx = gx0; gx <= gx1; gx++) {
						const real_t px = real_t(gx) + real_t(0.5);
						const real_t w0 = ((x1 - px) * (y2 - py) - (y1 - py) * (x2 - px)) * inv_area2;
						const real_t w1 = ((x2 - px) * (y0 - py) - (y2 - py) * (x0 - px)) * inv_area2;
						const real_t w2 = real_t(1.0) - w0 - w1;
						if (w0 >= real_t(-1e-4) && w1 >= real_t(-1e-4) && w2 >= real_t(-1e-4)) {
							const real_t depth = w0 * d0 + w1 * d1 + w2 * d2;
							real_t &slot = front_depth[gy * OCC_RES + gx];
							if (depth > slot) {
								slot = depth;
							}
						}
					}
				}
			}
			auto is_tri_occluded = [&](uint32_t p_t) -> bool {
				real_t x0, y0, x1, y1, x2, y2, d0, d1, d2;
				project_tri_2d(p_t, x0, y0, x1, y1, x2, y2, d0, d1, d2);
				const real_t area2 = (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0);
				if (Math::abs(area2) > real_t(1e-8)) {
					const real_t inv_area2 = real_t(1.0) / area2;
					const int gx0 = CLAMP(int(Math::floor(MIN(x0, MIN(x1, x2)))), 0, OCC_RES - 1);
					const int gx1 = CLAMP(int(Math::floor(MAX(x0, MAX(x1, x2)))), 0, OCC_RES - 1);
					const int gy0 = CLAMP(int(Math::floor(MIN(y0, MIN(y1, y2)))), 0, OCC_RES - 1);
					const int gy1 = CLAMP(int(Math::floor(MAX(y0, MAX(y1, y2)))), 0, OCC_RES - 1);
					uint32_t total_cells = 0;
					uint32_t occ_cells = 0;
					for (int gy = gy0; gy <= gy1; gy++) {
						const real_t py = real_t(gy) + real_t(0.5);
						for (int gx = gx0; gx <= gx1; gx++) {
							const real_t px = real_t(gx) + real_t(0.5);
							const real_t w0 = ((x1 - px) * (y2 - py) - (y1 - py) * (x2 - px)) * inv_area2;
							const real_t w1 = ((x2 - px) * (y0 - py) - (y2 - py) * (x0 - px)) * inv_area2;
							const real_t w2 = real_t(1.0) - w0 - w1;
							if (w0 >= real_t(-1e-4) && w1 >= real_t(-1e-4) && w2 >= real_t(-1e-4)) {
								total_cells++;
								const real_t depth = w0 * d0 + w1 * d1 + w2 * d2;
								const real_t front_pn = front_depth[gy * OCC_RES + gx];
								if (front_pn > -Math::INF && (front_pn - depth) >= min_depth_gap) {
									occ_cells++;
								}
							}
						}
					}
					if (total_cells > 0) {
						return occ_cells * 4 >= total_cells;
					}
				}
				const real_t cx = (x0 + x1 + x2) * (real_t(1.0) / real_t(3.0));
				const real_t cy = (y0 + y1 + y2) * (real_t(1.0) / real_t(3.0));
				const real_t cd = (d0 + d1 + d2) * (real_t(1.0) / real_t(3.0));
				const int gx = CLAMP(int(Math::floor(cx)), 0, OCC_RES - 1);
				const int gy = CLAMP(int(Math::floor(cy)), 0, OCC_RES - 1);
				const real_t front_pn = front_depth[gy * OCC_RES + gx];
				return front_pn > -Math::INF && (front_pn - cd) >= min_depth_gap;
			};
			float inner_area = 0.0f;
			float outer_area = 0.0f;
			real_t inner_n_max = -Math::INF;
			real_t outer_n_max = -Math::INF;
			LocalVector<uint32_t> inner_tris;
			LocalVector<real_t> outer_tri_n_mins;
			for (uint32_t t = 0; t < triangles.size(); t++) {
				if (assignment[t] != c) {
					continue;
				}
				const Vector3 p0 = position(triangles[t].index[0]);
				const Vector3 p1 = position(triangles[t].index[1]);
				const Vector3 p2 = position(triangles[t].index[2]);
				const real_t d0 = p0.dot(n);
				const real_t d1 = p1.dot(n);
				const real_t d2 = p2.dot(n);
				const real_t pn = (d0 + d1 + d2) * (real_t(1.0) / real_t(3.0));
				const real_t tri_n_max = MAX(d0, MAX(d1, d2));
				const real_t tri_n_min = MIN(d0, MIN(d1, d2));
				if (pn <= split_pn && is_tri_occluded(t)) {
					inner_area += triangles[t].area;
					inner_n_max = MAX(inner_n_max, tri_n_max);
					inner_tris.push_back(t);
				} else {
					outer_area += triangles[t].area;
					outer_n_max = MAX(outer_n_max, tri_n_max);
					outer_tri_n_mins.push_back(tri_n_min);
				}
			}
			if (inner_area < merge_area || outer_area < merge_area || (outer_n_max - inner_n_max) < min_depth_gap) {
				continue;
			}
			real_t outer_n_min = Math::INF;
			for (real_t tn_min : outer_tri_n_mins) {
				if (tn_min > inner_n_max) {
					outer_n_min = MIN(outer_n_min, tn_min);
				}
			}
			const bool better = best_split.cluster == UINT32_MAX || split_depth[c] < best_split.depth || (split_depth[c] == best_split.depth && inner_area > best_split.occluded_area);
			if (better) {
				best_split.cluster = c;
				best_split.depth = split_depth[c];
				best_split.outer_n_min = outer_n_min;
				best_split.occluded_area = inner_area;
				best_split.inner_tris = std::move(inner_tris);
			}
		}
		if (best_split.cluster == UINT32_MAX) {
			break;
		}
		const uint32_t src_c = best_split.cluster;
		const uint32_t dst_c = centers.size();
		const Vector3 n = centers[src_c];
		const uint32_t next_depth = split_depth[src_c] + 1;
		split_depth[src_c] = next_depth;
		centers.push_back(n);
		alive.push_back(true);
		is_inner_split.push_back(true);
		split_outer_n_min.push_back(best_split.outer_n_min);
		split_depth.push_back(next_depth);
		for (uint32_t t : best_split.inner_tris) {
			assignment[t] = dst_c;
		}
		alive_count++;
	}

	// One card per remaining cluster, in seed order.
	for (uint32_t c = 0; c < centers.size(); c++) {
		if (!alive[c]) {
			continue;
		}
		NextGICardDesc card;
		const Vector3 n = centers[c];
		Vector3 u, v;
		cluster_basis(n, u, v);

		real_t u_min = Math::INF, u_max = -Math::INF;
		real_t v_min = Math::INF, v_max = -Math::INF;
		real_t n_min = Math::INF, n_max = -Math::INF;
		real_t mesh_n_min = Math::INF;
		for (uint32_t t = 0; t < triangles.size(); t++) {
			for (uint32_t corner = 0; corner < 3; corner++) {
				const Vector3 p = position(triangles[t].index[corner]);
				const real_t pn = p.dot(n);
				mesh_n_min = MIN(mesh_n_min, pn);
				if (assignment[t] != c) {
					continue;
				}
				const real_t pu = p.dot(u);
				const real_t pv = p.dot(v);
				u_min = MIN(u_min, pu);
				u_max = MAX(u_max, pu);
				v_min = MIN(v_min, pv);
				v_max = MAX(v_max, pv);
				n_min = MIN(n_min, pn);
				n_max = MAX(n_max, pn);
			}
			if (assignment[t] == c) {
				card.area += triangles[t].area;
				card.triangle_count++;
			}
		}

		// One texel of margin in front of the outermost plane, so geometry on it is not clipped by
		// the near plane and gets a depth above 0, and one past the far side. For an inner depth
		// split, skip minor foreground slivers (< 10% cluster area, separated by at least
		// min_depth_gap) such as colonnade columns ahead of a dominant inner wall, and keep the
		// camera strictly behind the occluding outer/skipped geometry so the near plane clips it.
		real_t effective_n_max = n_max;
		real_t clip_front_n_min = split_outer_n_min[c];
		if (is_inner_split[c] && card.area > 0.0f && (n_max - n_min) >= min_depth_gap) {
			struct DepthSlice {
				real_t tri_n_max;
				real_t tri_n_min;
				float area;
			};
			struct DepthSliceCmp {
				_FORCE_INLINE_ bool operator()(const DepthSlice &p_a, const DepthSlice &p_b) const {
					return p_a.tri_n_max > p_b.tri_n_max;
				}
			};
			LocalVector<DepthSlice> slices;
			for (uint32_t t = 0; t < triangles.size(); t++) {
				if (assignment[t] != c) {
					continue;
				}
				const real_t d0 = position(triangles[t].index[0]).dot(n);
				const real_t d1 = position(triangles[t].index[1]).dot(n);
				const real_t d2 = position(triangles[t].index[2]).dot(n);
				slices.push_back({ MAX(d0, MAX(d1, d2)), MIN(d0, MIN(d1, d2)), triangles[t].area });
			}
			slices.sort_custom<DepthSliceCmp>();
			real_t skipped_area = 0.0;
			real_t skipped_n_min = Math::INF;
			for (uint32_t s = 0; s < slices.size(); s++) {
				if (s > 0 && (slices[s - 1].tri_n_max - slices[s].tri_n_max) >= min_depth_gap && skipped_area < card.area * 0.10f) {
					effective_n_max = slices[s].tri_n_max;
					clip_front_n_min = MIN(clip_front_n_min, skipped_n_min);
				}
				skipped_area += slices[s].area;
				skipped_n_min = MIN(skipped_n_min, slices[s].tri_n_min);
				if (skipped_area >= card.area * 0.10f) {
					break;
				}
			}
		}
		real_t margin = texel_size;
		if (is_inner_split[c] && clip_front_n_min > effective_n_max) {
			margin = CLAMP((clip_front_n_min - effective_n_max) * 0.45, real_t(texel_size) * 0.1, real_t(texel_size));
		}
		const real_t far_n = is_inner_split[c] ? n_min : mesh_n_min;
		card.axis_u = u;
		card.axis_v = v;
		card.axis_n = n;
		card.half_u = MAX(float(u_max - u_min) * 0.5f, texel_size * 0.5f);
		card.half_v = MAX(float(v_max - v_min) * 0.5f, texel_size * 0.5f);
		card.origin = u * ((u_min + u_max) * 0.5) + v * ((v_min + v_max) * 0.5) + n * (effective_n_max + margin);
		card.depth_range = float(effective_n_max - far_n + margin * 2.0);
		card.texels_u = _nextgi_src_card_texels(card.half_u * 2.0f, texel_size);
		card.texels_v = _nextgi_src_card_texels(card.half_v * 2.0f, texel_size);
		r_result.cards.push_back(card);
	}
}

uint64_t nextgi_src_atlas_memory_bytes(uint32_t p_size, uint32_t p_fb_depth_bytes_per_texel) {
	return nextgi_src_atlas_memory_bytes(p_size, p_size, p_fb_depth_bytes_per_texel);
}

uint64_t nextgi_src_atlas_memory_bytes(uint32_t p_width, uint32_t p_height, uint32_t p_fb_depth_bytes_per_texel) {
	// albedo, normal and orm (4 B each), emission (8 B), depth (4 B), framebuffer depth.
	const uint64_t bytes_per_texel = 4 + 4 + 4 + 8 + 4 + uint64_t(p_fb_depth_bytes_per_texel);
	return uint64_t(p_width) * uint64_t(p_height) * bytes_per_texel;
}

float nextgi_src_card_coverage(const float *p_depth, uint32_t p_atlas_width, uint32_t p_atlas_height, const Rect2i &p_rect) {
	ERR_FAIL_NULL_V(p_depth, 0.0f);
	if (p_rect.size.x <= 0 || p_rect.size.y <= 0) {
		return 0.0f;
	}
	ERR_FAIL_COND_V(p_rect.position.x < 0 || p_rect.position.y < 0, 0.0f);
	ERR_FAIL_COND_V(uint32_t(p_rect.position.x + p_rect.size.x) > p_atlas_width || uint32_t(p_rect.position.y + p_rect.size.y) > p_atlas_height, 0.0f);
	uint64_t covered = 0;
	for (int y = p_rect.position.y; y < p_rect.position.y + p_rect.size.y; y++) {
		const float *row = p_depth + uint64_t(y) * p_atlas_width;
		for (int x = p_rect.position.x; x < p_rect.position.x + p_rect.size.x; x++) {
			covered += row[x] > 0.0f ? 1 : 0;
		}
	}
	return float(double(covered) / double(int64_t(p_rect.size.x) * p_rect.size.y));
}

bool NextGIShelfPacker::allocate(uint32_t p_width, uint32_t p_height, Rect2i &r_rect) {
	ERR_FAIL_COND_V(p_width == 0 || p_height == 0, false);
	const uint32_t w = p_width + NEXTGI_SRC_ATLAS_GUTTER;
	const uint32_t h = p_height + NEXTGI_SRC_ATLAS_GUTTER;
	if (p_width > width || p_height > height) {
		return false;
	}
	for (uint32_t i = 0; i < free_rects.size(); i++) {
		const Rect2i &free = free_rects[i];
		if (free.size.x < int(p_width) || free.size.y < int(p_height)) {
			continue;
		}
		r_rect = Rect2i(free.position, Vector2i(int(p_width), int(p_height)));
		// Non-overlapping guillotine split of the remainder.
		const Rect2i right(free.position.x + int(p_width), free.position.y, free.size.x - int(p_width), int(p_height));
		const Rect2i bottom(free.position.x, free.position.y + int(p_height), free.size.x, free.size.y - int(p_height));
		free_rects.remove_at(i);
		if (right.size.x > 0 && right.size.y > 0) {
			free_rects.push_back(right);
		}
		if (bottom.size.x > 0 && bottom.size.y > 0) {
			free_rects.push_back(bottom);
		}
		used_texels += uint64_t(p_width) * p_height;
		return true;
	}
	// Best-fit-height shelf selection minimizes vertical fragmentation across varied card sizes.
	uint32_t best_shelf = UINT32_MAX;
	uint32_t best_height = UINT32_MAX;
	for (uint32_t s = 0; s < shelves.size(); s++) {
		Shelf &shelf = shelves[s];
		// A short card otherwise consumes a full-height strip. Reuse the space below
		// the last card without moving any older rects. All three extents include the gutter.
		if (w <= shelf.column_width && shelf.column_used_height + h <= shelf.height) {
			r_rect = Rect2i(int(shelf.used_width - shelf.column_width), int(shelf.y + shelf.column_used_height), int(p_width), int(p_height));
			shelf.column_used_height += h;
			used_texels += uint64_t(p_width) * p_height;
			return true;
		}
		if (shelf.height >= h && shelf.used_width + p_width <= width && shelf.height < best_height) {
			best_height = shelf.height;
			best_shelf = s;
		}
	}
	if (best_shelf != UINT32_MAX) {
		Shelf &shelf = shelves[best_shelf];
		r_rect = Rect2i(int(shelf.used_width), int(shelf.y), int(p_width), int(p_height));
		shelf.used_width += w;
		shelf.column_width = w;
		shelf.column_used_height = h;
		used_texels += uint64_t(p_width) * p_height;
		return true;
	}
	if (top + p_height > height) {
		return false;
	}
	Shelf shelf;
	shelf.y = top;
	shelf.height = h;
	shelf.used_width = w;
	shelves.push_back(shelf);
	top += h;
	r_rect = Rect2i(0, int(shelf.y), int(p_width), int(p_height));
	used_texels += uint64_t(p_width) * p_height;
	return true;
}

bool NextGIShelfPacker::allocate_all(const LocalVector<Vector2i> &p_sizes, LocalVector<Rect2i> &r_rects) {
	LocalVector<uint32_t> order;
	order.resize(p_sizes.size());
	for (uint32_t i = 0; i < p_sizes.size(); i++) {
		order[i] = i;
	}
	// Tallest first, then widest; stable on the input order for equal sizes.
	for (uint32_t i = 1; i < order.size(); i++) {
		const uint32_t key = order[i];
		uint32_t j = i;
		while (j > 0) {
			const Vector2i &a = p_sizes[order[j - 1]];
			const Vector2i &b = p_sizes[key];
			if (a.y > b.y || (a.y == b.y && a.x >= b.x)) {
				break;
			}
			order[j] = order[j - 1];
			j--;
		}
		order[j] = key;
	}

	NextGIShelfPacker trial = *this;
	LocalVector<Rect2i> rects;
	rects.resize(p_sizes.size());
	for (uint32_t i : order) {
		if (p_sizes[i].x <= 0 || p_sizes[i].y <= 0 || !trial.allocate(uint32_t(p_sizes[i].x), uint32_t(p_sizes[i].y), rects[i])) {
			return false;
		}
	}
	*this = trial;
	r_rects = rects;
	return true;
}

void NextGIShelfPacker::free(const Rect2i &p_rect) {
	if (p_rect.size.x <= 0 || p_rect.size.y <= 0) {
		return;
	}
	used_texels -= MIN(used_texels, uint64_t(p_rect.size.x) * uint64_t(p_rect.size.y));
	Rect2i rect = p_rect;
	for (uint32_t i = 0; i < free_rects.size();) {
		const Rect2i &other = free_rects[i];
		if (other.position.y != rect.position.y || other.size.y != rect.size.y) {
			i++;
			continue;
		}
		if (other.position.x + other.size.x == rect.position.x) {
			rect.position.x = other.position.x;
			rect.size.x += other.size.x;
			free_rects.remove_at(i);
		} else if (rect.position.x + rect.size.x == other.position.x) {
			rect.size.x += other.size.x;
			free_rects.remove_at(i);
		} else {
			i++;
		}
	}
	free_rects.push_back(rect);
}

void NextGIShelfPacker::reset() {
	top = 0;
	used_texels = 0;
	shelves.clear();
	free_rects.clear();
}

void NextGIShelfPacker::set_extent(uint32_t p_width, uint32_t p_height) {
	width = p_width;
	height = p_height;
	reset();
}

// NextGI entry points (next_gi.h) for the cards.

void nextgi_src_axis_cards(const AABB &p_bounds, NextGICardClusterResult &r_result) {
	r_result.cards.clear();
	r_result.max_extent = float(p_bounds.get_longest_axis_size());
	r_result.texel_size = r_result.max_extent / float(NEXTGI_SRC_CARD_MAX_TEXELS);
	r_result.total_area = 0.0f;
	if (!(r_result.max_extent > 0.0f)) {
		return;
	}
	const Vector3 center = p_bounds.get_center();
	for (const Vector3 &axis : _nextgi_src_axis_seeds) {
		const int normal_axis = axis.x != 0.0f ? 0 : (axis.y != 0.0f ? 1 : 2);
		const int u_axis = (normal_axis + 1) % 3;
		NextGICardDesc card;
		card.axis_n = axis;
		card.axis_u[u_axis] = 1.0f;
		card.axis_v = card.axis_n.cross(card.axis_u);
		card.half_u = MAX(p_bounds.size[u_axis] * 0.5f, r_result.texel_size * 0.5f);
		const int v_axis = (u_axis + 1) % 3;
		card.half_v = MAX(p_bounds.size[v_axis] * 0.5f, r_result.texel_size * 0.5f);
		card.origin = center + axis * (p_bounds.size[normal_axis] * 0.5f + r_result.texel_size);
		card.depth_range = p_bounds.size[normal_axis] + r_result.texel_size * 2.0f;
		card.texels_u = _nextgi_src_card_texels(card.half_u * 2.0f, r_result.texel_size);
		card.texels_v = _nextgi_src_card_texels(card.half_v * 2.0f, r_result.texel_size);
		card.area = card.half_u * card.half_v * 4.0f;
		r_result.total_area += card.area;
		r_result.cards.push_back(card);
	}
}

void nextgi_src_scale_cards_to_budget(LocalVector<NextGICardDesc> &r_cards, uint64_t p_max_texels, float p_min_texel_meters) {
	if (r_cards.is_empty()) {
		return;
	}
	uint64_t total_texels = 0;
	for (uint32_t i = 0; i < r_cards.size(); i++) {
		NextGICardDesc &card = r_cards[i];
		if (p_min_texel_meters > 0.0f) {
			const uint32_t max_u = _nextgi_src_card_texels(card.half_u * 2.0f, p_min_texel_meters);
			const uint32_t max_v = _nextgi_src_card_texels(card.half_v * 2.0f, p_min_texel_meters);
			card.texels_u = MIN(card.texels_u, max_u);
			card.texels_v = MIN(card.texels_v, max_v);
		}
		card.texels_u = CLAMP(card.texels_u, uint32_t(NEXTGI_SRC_CARD_MIN_TEXELS), uint32_t(NEXTGI_SRC_CARD_MAX_TEXELS));
		card.texels_v = CLAMP(card.texels_v, uint32_t(NEXTGI_SRC_CARD_MIN_TEXELS), uint32_t(NEXTGI_SRC_CARD_MAX_TEXELS));
		total_texels += uint64_t(card.texels_u) * uint64_t(card.texels_v);
	}
	if (p_max_texels > 0 && total_texels > p_max_texels) {
		const float scale = Math::sqrt(float(p_max_texels) / float(total_texels));
		for (uint32_t i = 0; i < r_cards.size(); i++) {
			r_cards[i].texels_u = CLAMP(uint32_t(Math::round(float(r_cards[i].texels_u) * scale)), uint32_t(NEXTGI_SRC_CARD_MIN_TEXELS), uint32_t(NEXTGI_SRC_CARD_MAX_TEXELS));
			r_cards[i].texels_v = CLAMP(uint32_t(Math::round(float(r_cards[i].texels_v) * scale)), uint32_t(NEXTGI_SRC_CARD_MIN_TEXELS), uint32_t(NEXTGI_SRC_CARD_MAX_TEXELS));
		}
	}
}

void NextGI::cluster_cards(const float *p_positions, uint32_t p_vertex_count, const uint32_t *p_indices, uint32_t p_index_count, NextGICardClusterResult &r_result) {
	nextgi_src_cluster_cards(p_positions, p_vertex_count, p_indices, p_index_count, r_result);
}

void NextGI::_capture_src_cards(RenderDataRD *p_render_data) {
	if (src == nullptr) {
		src = memnew(NextGISRC);
		src->init();
	}
	src->capture(p_render_data, shadow_batch_open);
}

// GodotNext: ps_swrt_trace (#186, #188)
void nextgi_src_card_surfaces(const uint32_t *p_part_surfaces, uint32_t p_part_surface_count, bool p_software, bool p_skinned, const NextGISRCSurface *p_surfaces, uint32_t p_surface_count, LocalVector<uint32_t> &r_surfaces) {
	r_surfaces.clear();
	for (uint32_t i = 0; i < p_part_surface_count; i++) {
		if (!r_surfaces.has(p_part_surfaces[i])) {
			r_surfaces.push_back(p_part_surfaces[i]);
		}
	}
	if (!r_surfaces.is_empty()) {
		return;
	}
	if (p_software) {
		for (uint32_t surface = 0; surface < p_surface_count; surface++) {
			if (p_surfaces[surface].cpu_geometry && !p_surfaces[surface].alpha) {
				r_surfaces.push_back(surface);
			}
		}
		return;
	}
	if (p_skinned) {
		for (uint32_t surface = 0; surface < p_surface_count; surface++) {
			r_surfaces.push_back(surface);
		}
	}
}

NextGIAtlasBudget nextgi_src_atlas_budget(bool p_epic, bool p_lite) {
	NextGIAtlasBudget budget;
	if (p_lite && !p_epic) {
		// GodotNext: ps_lumen_lite (#183). "½ size" (plan §21.2 L6) is half of High's texels and
		// bytes for both atlases: 4096x2048 radiance and 2048x1024 material.
		budget.radiance_width = 4096;
		budget.radiance_height = 2048;
		budget.radiance_bytes = uint64_t(budget.radiance_width) * budget.radiance_height * 4;
		budget.material_width = NEXTGI_SRC_ATLAS_SIZE;
		budget.material_height = NEXTGI_SRC_ATLAS_SIZE / 2;
		budget.material_bytes = uint64_t(NEXTGI_SRC_MATERIAL_BUDGET_HIGH) / 2;
		return budget;
	}
	budget.radiance_width = 4096;
	budget.radiance_height = p_epic ? 8192 : 4096;
	budget.radiance_bytes = uint64_t(budget.radiance_width) * budget.radiance_height * 4;
	budget.material_width = NEXTGI_SRC_ATLAS_SIZE;
	budget.material_height = p_epic ? (NEXTGI_SRC_ATLAS_SIZE * 2) : NEXTGI_SRC_ATLAS_SIZE;
	budget.material_bytes = p_epic ? uint64_t(NEXTGI_SRC_MATERIAL_BUDGET_EPIC) : uint64_t(NEXTGI_SRC_MATERIAL_BUDGET_HIGH);
	return budget;
}

NextGIAtlasBudget nextgi_src_current_atlas_budget() {
	NextGI *next_gi = NextGI::get_singleton();
	if (next_gi == nullptr) {
		return nextgi_src_atlas_budget(false);
	}
	const bool lite = NextGI::is_lumen_lite();
	const bool epic = !lite && NextGI::get_quality_params(next_gi->get_quality_setting()).src_material_mib > 128;
	return nextgi_src_atlas_budget(epic, lite);
}

float nextgi_src_solid_angle(float p_radius, float p_distance) {
	if (p_distance <= 0.0f) {
		return Math::PI;
	}
	const float ratio = p_radius / p_distance;
	return Math::PI * ratio * ratio;
}

uint32_t nextgi_src_page_level(float p_solid_angle, uint32_t p_full_texels) {
	if (p_full_texels <= 1) {
		return 0;
	}
	const float fraction = CLAMP(p_solid_angle / Math::PI, 0.0f, 1.0f);
	const float needed = MAX(1.0f, float(p_full_texels) * Math::sqrt(fraction));
	if (needed >= float(p_full_texels)) {
		return 0;
	}
	const int level = int(Math::floor(Math::log(float(p_full_texels) / needed) / Math::log(2.0f)));
	return uint32_t(CLAMP(level, 0, int(NEXTGI_SRC_PAGE_LEVEL_MAX)));
}

uint32_t nextgi_src_page_level_hysteresis(float p_solid_angle, uint32_t p_current_level) {
	const float fraction = CLAMP(p_solid_angle / float(Math::PI), 1.0e-12f, 1.0f);
	const float value = -0.5f * Math::log(fraction) / Math::log(2.0f);
	if (p_current_level <= uint32_t(NEXTGI_SRC_PAGE_LEVEL_MAX) && value >= float(p_current_level) - 0.25f && value < float(p_current_level) + 1.25f) {
		return p_current_level;
	}
	return uint32_t(CLAMP(int(Math::floor(value)), 0, int(NEXTGI_SRC_PAGE_LEVEL_MAX)));
}

uint64_t nextgi_src_material_key(uint64_t p_mesh_id, uint64_t p_override_id, const uint64_t *p_surface_ids, uint32_t p_surface_count) {
	uint64_t hash = 14695981039346656037ull;
	auto mix = [&](uint64_t p_value) {
		hash ^= p_value;
		hash *= 1099511628211ull;
	};
	mix(p_mesh_id);
	mix(p_override_id);
	mix(p_surface_count);
	for (uint32_t i = 0; i < p_surface_count; i++) {
		mix(p_surface_ids != nullptr ? p_surface_ids[i] : 0);
	}
	return hash;
}

uint64_t nextgi_src_material_serial_hash(uint64_t p_override_serial, const uint64_t *p_surface_serials, uint32_t p_surface_count) {
	uint64_t hash = 14695981039346656037ull;
	auto mix = [&](uint64_t p_value) {
		hash ^= p_value;
		hash *= 1099511628211ull;
	};
	mix(p_override_serial);
	mix(p_surface_count);
	for (uint32_t i = 0; i < p_surface_count; i++) {
		mix(p_surface_serials != nullptr ? p_surface_serials[i] : 0);
	}
	return hash;
}

uint32_t NextGIMaterialCaptures::capture(uint64_t p_key, bool &r_new) {
	if (uint32_t *found = ids.getptr(p_key)) {
		r_new = false;
		return *found;
	}
	r_new = true;
	const uint32_t id = count++;
	ids.insert(p_key, id);
	return id;
}

uint32_t NextGIMaterialCaptures::get_id(uint64_t p_key) const {
	const uint32_t *found = ids.getptr(p_key);
	return found != nullptr ? *found : UINT32_MAX;
}

uint32_t nextgi_src_select_captures(const NextGICaptureCandidate *p_items, uint32_t p_count, uint32_t *r_accepted, uint32_t p_card_cap, uint32_t p_texel_cap) {
	LocalVector<uint32_t> order;
	order.resize(p_count);
	for (uint32_t i = 0; i < p_count; i++) {
		order[i] = i;
	}
	std::sort(order.ptr(), order.ptr() + p_count, [&](uint32_t p_a, uint32_t p_b) {
		const NextGICaptureCandidate &a = p_items[p_a];
		const NextGICaptureCandidate &b = p_items[p_b];
		if (a.first_residency != b.first_residency) {
			return a.first_residency;
		}
		return a.solid_angle > b.solid_angle;
	});
	uint32_t accepted = 0;
	uint32_t texels = 0;
	for (uint32_t index : order) {
		if (accepted >= p_card_cap) {
			break;
		}
		const uint32_t cost = p_items[index].texels;
		if (accepted > 0 && texels + cost > p_texel_cap) {
			break;
		}
		r_accepted[accepted++] = p_items[index].id;
		texels += cost;
	}
	return accepted;
}

uint32_t nextgi_src_lru_evict(const NextGIPageUse *p_pages, uint32_t p_count, uint32_t p_need, uint32_t *r_evict) {
	LocalVector<uint32_t> order;
	order.resize(p_count);
	for (uint32_t i = 0; i < p_count; i++) {
		order[i] = i;
	}
	std::sort(order.ptr(), order.ptr() + p_count, [&](uint32_t p_a, uint32_t p_b) {
		return p_pages[p_a].last_used < p_pages[p_b].last_used;
	});
	const uint32_t count = MIN(p_need, p_count);
	for (uint32_t i = 0; i < count; i++) {
		r_evict[i] = p_pages[order[i]].id;
	}
	return count;
}

NextGIBuddyAllocator::NextGIBuddyAllocator(uint32_t p_size, uint32_t p_min) :
		size(p_size), min_block(MAX(p_min, 1u)), width(p_size), height(p_size) {
	reset();
}

void NextGIBuddyAllocator::set_extent(uint32_t p_width, uint32_t p_height) {
	width = p_width;
	height = p_height;
	const uint32_t shorter = MIN(p_width, p_height);
	size = min_block;
	while ((size << 1) <= shorter && _level(size << 1) > _level(size)) {
		size <<= 1;
	}
	reset();
}

uint32_t NextGIBuddyAllocator::_level(uint32_t p_side) const {
	uint32_t level = 0;
	uint32_t side = min_block;
	while (side < p_side && level + 1 < LEVELS) {
		side <<= 1;
		level++;
	}
	return level;
}

uint32_t NextGIBuddyAllocator::_round(uint32_t p_side) const {
	uint32_t side = min_block;
	const uint32_t need = MAX(p_side, min_block);
	while (side < need && side < size) {
		side <<= 1;
	}
	return side;
}

void NextGIBuddyAllocator::reset() {
	for (uint32_t i = 0; i < LEVELS; i++) {
		free_lists[i].clear();
	}
	if (size < min_block || width < size || height < size) {
		return;
	}
	// allocate() takes the last free block, so the roots go in reverse and (0, 0) is used first.
	const uint32_t columns = width / size;
	const uint32_t rows = height / size;
	for (uint32_t i = columns * rows; i > 0; i--) {
		const uint32_t root = i - 1;
		free_lists[_level(size)].push_back(Rect2i(int((root % columns) * size), int((root / columns) * size), int(size), int(size)));
	}
}

bool NextGIBuddyAllocator::_ensure(uint32_t p_side) {
	const uint32_t level = _level(p_side);
	if (!free_lists[level].is_empty()) {
		return true;
	}
	if (p_side >= size) {
		return false;
	}
	if (!_ensure(p_side << 1)) {
		return false;
	}
	const uint32_t parent_level = _level(p_side << 1);
	const Rect2i parent = free_lists[parent_level][free_lists[parent_level].size() - 1];
	free_lists[parent_level].resize(free_lists[parent_level].size() - 1);
	const int x = parent.position.x;
	const int y = parent.position.y;
	const int side = int(p_side);
	free_lists[level].push_back(Rect2i(x, y, side, side));
	free_lists[level].push_back(Rect2i(x + side, y, side, side));
	free_lists[level].push_back(Rect2i(x, y + side, side, side));
	free_lists[level].push_back(Rect2i(x + side, y + side, side, side));
	return true;
}

// GodotNext: nextgi_src_page_levels (#247)
uint64_t NextGIBuddyAllocator::get_free_texels() const {
	uint64_t texels = 0;
	for (uint32_t level = 0; level < LEVELS; level++) {
		for (const Rect2i &block : free_lists[level]) {
			texels += uint64_t(block.size.x) * uint64_t(block.size.y);
		}
	}
	return texels;
}

bool NextGIBuddyAllocator::allocate(uint32_t p_width, uint32_t p_height, Rect2i &r_rect) {
	const uint32_t side = _round(MAX(p_width, p_height));
	if (side > size || !_ensure(side)) {
		return false;
	}
	const uint32_t level = _level(side);
	r_rect = free_lists[level][free_lists[level].size() - 1];
	free_lists[level].resize(free_lists[level].size() - 1);
	return true;
}

void NextGIBuddyAllocator::_merge(const Rect2i &p_block) {
	const uint32_t side = uint32_t(p_block.size.x);
	if (side == 0 || side >= size) {
		return;
	}
	const uint32_t parent = side << 1;
	const int origin_x = p_block.position.x - (p_block.position.x % int(parent));
	const int origin_y = p_block.position.y - (p_block.position.y % int(parent));
	const Rect2i kids[4] = {
		Rect2i(origin_x, origin_y, int(side), int(side)),
		Rect2i(origin_x + int(side), origin_y, int(side), int(side)),
		Rect2i(origin_x, origin_y + int(side), int(side), int(side)),
		Rect2i(origin_x + int(side), origin_y + int(side), int(side), int(side)),
	};
	const uint32_t level = _level(side);
	uint32_t found[4] = { UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX };
	for (uint32_t i = 0; i < free_lists[level].size(); i++) {
		for (uint32_t k = 0; k < 4; k++) {
			if (free_lists[level][i] == kids[k]) {
				found[k] = i;
			}
		}
	}
	for (uint32_t k = 0; k < 4; k++) {
		if (found[k] == UINT32_MAX) {
			return;
		}
	}
	uint32_t drop[4] = { found[0], found[1], found[2], found[3] };
	std::sort(drop, drop + 4);
	for (int i = 3; i >= 0; i--) {
		free_lists[level].remove_at(drop[i]);
	}
	const Rect2i merged(origin_x, origin_y, int(parent), int(parent));
	free_lists[_level(parent)].push_back(merged);
	_merge(merged);
}

bool NextGIBuddyAllocator::free_block(const Rect2i &p_rect) {
	if (p_rect.size.x <= 0 || p_rect.size.x != p_rect.size.y) {
		return false;
	}
	free_lists[_level(uint32_t(p_rect.size.x))].push_back(p_rect);
	_merge(p_rect);
	return true;
}

// NextGISRC

NextGISRC *NextGISRC::singleton = nullptr;

static const char *_nextgi_src_target_names[NextGISRC::ATLAS_TARGET_MAX] = {
	"albedo",
	"normal",
	"orm",
	"emission",
	"depth",
};

String NextGISRC::get_atlas_target_name(AtlasTarget p_target) {
	ERR_FAIL_INDEX_V(p_target, ATLAS_TARGET_MAX, String());
	return _nextgi_src_target_names[p_target];
}

uint32_t NextGISRC::get_mesh_card_set(RID p_mesh) {
	if (singleton == nullptr) {
		return UINT32_MAX;
	}
	const uint32_t *card_set = singleton->mesh_card_sets.getptr(p_mesh);
	return card_set != nullptr ? *card_set : UINT32_MAX;
}

static uint64_t _nextgi_src_instance_key(RenderGeometryInstance *p_instance) {
	RenderGeometryInstanceBase *geometry = static_cast<RenderGeometryInstanceBase *>(p_instance);
	if (geometry == nullptr || geometry->data == nullptr) {
		return 0;
	}
	LocalVector<uint64_t> surfaces;
	surfaces.resize(geometry->data->surface_materials.size());
	for (uint32_t i = 0; i < surfaces.size(); i++) {
		surfaces[i] = geometry->data->surface_materials[i].get_id();
	}
	return nextgi_src_material_key(geometry->data->base.get_id(), geometry->data->material_override.get_id(), surfaces.ptr(), surfaces.size());
}

uint32_t NextGISRC::get_instance_card_set(RenderGeometryInstance *p_instance) {
	if (singleton == nullptr || p_instance == nullptr) {
		return UINT32_MAX;
	}
	const uint64_t key = _nextgi_src_instance_key(p_instance);
	const uint32_t *card_set = singleton->key_card_sets.getptr(key);
	return card_set != nullptr ? *card_set : UINT32_MAX;
}

bool NextGISRC::is_card_set_stage2(uint32_t p_card_set) {
	return singleton != nullptr && p_card_set < singleton->card_set_states.size() && singleton->card_set_states[p_card_set].is_stage2;
}

RID NextGISRC::get_atlas_texture(AtlasTarget p_target) const {
	ERR_FAIL_INDEX_V(p_target, ATLAS_TARGET_MAX, RID());
	return atlas[p_target];
}

void NextGISRC::_create_atlas() {
	RD *rd = RD::get_singleton();
	static const RD::DataFormat formats[ATLAS_TARGET_MAX] = {
		RD::DATA_FORMAT_R8G8B8A8_UNORM, // albedo
		RD::DATA_FORMAT_R8G8B8A8_UNORM, // normal
		RD::DATA_FORMAT_R8G8B8A8_UNORM, // orm
		RD::DATA_FORMAT_R16G16B16A16_SFLOAT, // emission
		RD::DATA_FORMAT_R32_SFLOAT, // depth
	};
	static const char *resource_names[ATLAS_TARGET_MAX] = {
		"NextGI SRC Atlas Albedo",
		"NextGI SRC Atlas Normal",
		"NextGI SRC Atlas ORM",
		"NextGI SRC Atlas Emission",
		"NextGI SRC Atlas Depth",
	};

	// GodotNext: ps_lumen_lite (#183). The texture and the packer share the preset's extent.
	const NextGIAtlasBudget budget = nextgi_src_current_atlas_budget();
	const bool lite = NextGI::get_singleton() != nullptr && NextGI::is_lumen_lite();
	const bool epic = !lite && budget.material_bytes > uint64_t(NEXTGI_SRC_MATERIAL_BUDGET_HIGH);
	atlas_width = budget.material_width;
	atlas_height = budget.material_height;
	packer.set_extent(atlas_width, atlas_height);

	RD::TextureFormat tf;
	tf.width = atlas_width;
	tf.height = atlas_height;
	tf.texture_type = RD::TEXTURE_TYPE_2D;
	tf.usage_bits = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
	Vector<RID> fb_textures;
	for (int i = 0; i < ATLAS_TARGET_MAX; i++) {
		tf.format = formats[i];
		atlas[i] = rd->texture_create(tf, RD::TextureView());
		ERR_FAIL_COND(atlas[i].is_null());
		rd->set_resource_name(atlas[i], resource_names[i]);
		// Coverage reads depth > 0, and the dumps read the whole atlas, so start from 0.
		rd->texture_clear(atlas[i], Color(0, 0, 0, 0), 0, 1, 0, 1);
		fb_textures.push_back(atlas[i]);
	}

	// The VoxelGI dynamic-map choice: 16-bit framebuffer depth when supported.
	const bool d16 = rd->texture_is_format_supported_for_usage(RD::DATA_FORMAT_D16_UNORM, RD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
	tf.format = d16 ? RD::DATA_FORMAT_D16_UNORM : RD::DATA_FORMAT_X8_D24_UNORM_PACK32;
	tf.usage_bits = RD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
	atlas_fb_depth = rd->texture_create(tf, RD::TextureView());
	ERR_FAIL_COND(atlas_fb_depth.is_null());
	rd->set_resource_name(atlas_fb_depth, "NextGI SRC Atlas FB Depth");
	fb_textures.push_back(atlas_fb_depth);

	atlas_fb = rd->framebuffer_create(fb_textures);
	ERR_FAIL_COND(atlas_fb.is_null());

	atlas_memory = nextgi_src_atlas_memory_bytes(atlas_width, atlas_height, d16 ? 2 : 4);
	// GodotNext: nextgi_quality_presets (#55). The material budget follows the preset.
	// GodotNext: ps_lumen_lite (#183). Lite halves the High material budget and the atlas area.
	const uint64_t material_budget = budget.material_bytes;
	const char *budget_name = lite ? "Lite" : (epic ? "Epic" : "High");
	// Worded without the "NextGI:" prefix, so the tier stays the only such line in the log.
	print_line(vformat("NextGI SRC: material atlas %dx%d, %.1f MiB of the %d MiB %s budget (framebuffer depth %s).", atlas_width, atlas_height, double(atlas_memory) / (1024.0 * 1024.0), int(material_budget / (1024 * 1024)), budget_name, d16 ? "D16" : "X8_D24"));
	ERR_FAIL_COND_MSG(atlas_memory > material_budget, "The NextGI SRC material atlas is over the preset budget.");
}

void NextGISRC::init() {
	ERR_FAIL_COND(atlas_fb.is_valid());
	ERR_FAIL_NULL(RD::get_singleton());
	_create_atlas();
	dump_state = bool(GLOBAL_GET("rendering/global_illumination/nextgi/debug/dump_material_atlas")) ? DUMP_WAITING : DUMP_OFF;
}

void NextGISRC::_release_stage2_proxy_instances(CardSetState &r_state) {
	if (!r_state.proxy_instances.is_empty()) {
		RendererSceneRenderRD *scene = RendererSceneRenderRD::get_singleton();
		for (RenderGeometryInstance *instance : r_state.proxy_instances) {
			if (instance != nullptr && scene != nullptr) {
				scene->geometry_instance_free(instance);
			}
		}
		r_state.proxy_instances.clear();
	}
	if (!r_state.proxy_meshes.is_empty()) {
		MeshStorage *mesh_storage = MeshStorage::get_singleton();
		for (const RID &proxy_mesh : r_state.proxy_meshes) {
			if (proxy_mesh.is_valid() && mesh_storage != nullptr) {
				mesh_storage->free(proxy_mesh);
			}
		}
		r_state.proxy_meshes.clear();
	}
}

void NextGISRC::free_stage2_proxy_instances() {
	for (CardSetState &state : card_set_states) {
		_release_stage2_proxy_instances(state);
	}
}

void NextGISRC::free() {
	free_stage2_proxy_instances();
	card_set_states.clear();
	card_sets.clear();
	cards.clear();
	card_descs.clear();
	card_capture_counts.clear();
	mesh_card_sets.clear();
	key_card_sets.clear();
	failed_meshes.clear();
	atlas_full_meshes.clear();
	emissive_warned_meshes.clear();
	card_coverage.clear();
	packer.reset();
	stats = Stats();
	gpu_dirty = false;
	atlas_memory = 0;

	RD *rd = RD::get_singleton();
	if (rd == nullptr) {
		return;
	}
	if (atlas_fb.is_valid() && rd->framebuffer_is_valid(atlas_fb)) {
		rd->free_rid(atlas_fb);
	}
	atlas_fb = RID();
	for (int i = 0; i < ATLAS_TARGET_MAX; i++) {
		if (atlas[i].is_valid()) {
			rd->free_rid(atlas[i]);
			atlas[i] = RID();
		}
	}
	if (atlas_fb_depth.is_valid()) {
		rd->free_rid(atlas_fb_depth);
		atlas_fb_depth = RID();
	}
	if (card_buffer.is_valid()) {
		rd->free_rid(card_buffer);
		card_buffer = RID();
	}
	if (card_set_buffer.is_valid()) {
		rd->free_rid(card_set_buffer);
		card_set_buffer = RID();
	}
	card_capacity = 0;
	card_set_capacity = 0;
}

// GodotNext: nextgi_emissive_contract (#60). Emissive surfaces smaller than four card texels
// cannot be resolved by the SRC; the contract asks for a light instead (plan §8.5). Card texels are
// authored at 1 cm for emissive content, so the threshold is 4 cm, the same rule the testbed
// content uses (build_p3_content.gd, under_four_card_texels).
static constexpr float NEXTGI_SRC_EMISSIVE_MIN_TEXEL_METERS = 0.01f;

static bool _nextgi_src_material_is_emissive(RID p_material) {
	MaterialStorage *storage = MaterialStorage::get_singleton();
	if (storage == nullptr || !storage->owns_material(p_material) || !storage->material_uses_param(p_material, "emission")) {
		return false;
	}
	const Variant emission = storage->material_get_param(p_material, "emission");
	if (emission.get_type() != Variant::COLOR) {
		return false;
	}
	const Color color = emission;
	if (color.r <= 0.0f && color.g <= 0.0f && color.b <= 0.0f) {
		return false;
	}
	const Variant energy = storage->material_get_param(p_material, "emission_energy");
	const float multiplier = (energy.get_type() == Variant::FLOAT || energy.get_type() == Variant::INT) ? float(energy) : 1.0f;
	return (color.r + color.g + color.b) * multiplier > 0.0f;
}

void NextGISRC::_check_emissive_contract(RenderGeometryInstance *p_instance, uint32_t p_set_index) {
	RenderGeometryInstanceBase *geometry = static_cast<RenderGeometryInstanceBase *>(p_instance);
	if (geometry == nullptr || geometry->data == nullptr || p_set_index >= card_set_states.size()) {
		return;
	}
	const CardSetState &state = card_set_states[p_set_index];
	const float min_extent = NEXTGI_SRC_EMISSIVE_MIN_TEXEL_METERS * 4.0f;
	bool below = false;
	if (geometry->data->material_override.is_valid()) {
		below = _nextgi_src_material_is_emissive(geometry->data->material_override);
		if (below) {
			// An override applies to every surface; the largest one decides whether it is resolved.
			float largest = 0.0f;
			for (const KeyValue<uint32_t, float> &entry : state.surface_extents) {
				largest = MAX(largest, entry.value);
			}
			below = largest > 0.0f && largest < min_extent;
		}
	} else {
		for (uint32_t i = 0; i < geometry->data->surface_materials.size(); i++) {
			const float *extent = state.surface_extents.getptr(i);
			if (extent != nullptr && *extent > 0.0f && *extent < min_extent && _nextgi_src_material_is_emissive(geometry->data->surface_materials[i])) {
				below = true;
				break;
			}
		}
	}
	if (!below) {
		return;
	}
	stats.emissive_below_card_res++;
	if (!emissive_warned_meshes.has(state.mesh)) {
		emissive_warned_meshes.insert(state.mesh);
		WARN_PRINT(vformat("NextGI SRC: mesh RID %d has an emissive surface smaller than 4 card texels; author it as a light (plan 8.5).", state.mesh.get_id()));
	}
}

bool NextGISRC::_build_stage2_card_set(RID p_mesh, uint64_t p_key, uint64_t p_max_texels) {
	MeshStorage *mesh_storage = MeshStorage::get_singleton();
	if (mesh_storage == nullptr || !mesh_storage->owns_mesh(p_mesh) || RSG::virtual_mesh_storage == nullptr) {
		return false;
	}
	const RenderingServerTypes::VirtualGeometryDesc *desc = RSG::virtual_mesh_storage->mesh_get_virtual_geometry_desc(p_mesh);
	if (desc == nullptr || desc->card_descriptors.is_empty()) {
		return false;
	}
	const LocalVector<MeshStorage::NextGIRTPart> *parts = mesh_storage->mesh_nextgi_rt_get_parts(p_mesh);
	if (parts == nullptr) {
		return false;
	}
	bool has_built_part = false;
	for (const MeshStorage::NextGIRTPart &part : *parts) {
		if (!part.geometries.is_empty()) {
			has_built_part = true;
			break;
		}
	}
	if (!has_built_part) {
		return false; // No parts yet: the RT scene has not built them; try again next frame.
	}
	if ((desc->card_descriptors.size() % 32) != 0) {
		failed_meshes.insert(p_mesh);
		stats.failed_mesh_count++;
		return false;
	}

	const uint8_t *raw = desc->card_descriptors.ptr();
	const uint32_t descriptor_count = uint32_t(desc->card_descriptors.size() / 32);
	if (descriptor_count > NEXTGI_SRC_STAGE2_MAX_CARDS_PER_MESH) {
		// Fall back to Stage-1 clustered cards so a single dense VG mesh cannot exhaust the atlas.
		return false;
	}
	const float texel_size = MAX(2.0f * desc->rt_proxy_eps, 1e-6f);

	LocalVector<NextGICardDesc> built_descs;
	LocalVector<uint16_t> built_groups;
	LocalVector<uint8_t> built_axes;
	LocalVector<Vector2i> sizes;
	built_descs.reserve(descriptor_count);
	built_groups.reserve(descriptor_count);
	built_axes.reserve(descriptor_count);
	sizes.reserve(descriptor_count);

	for (uint32_t i = 0; i < descriptor_count; i++) {
		const uint8_t *rec = raw + i * 32;
		const uint16_t group = decode_uint16(rec + 0);
		const uint8_t axis = rec[2];
		if (axis >= 6) {
			failed_meshes.insert(p_mesh);
			stats.failed_mesh_count++;
			return false;
		}
		const Vector3 center(decode_float(rec + 4), decode_float(rec + 8), decode_float(rec + 12));
		const Vector3 half_extents(decode_float(rec + 16), decode_float(rec + 20), decode_float(rec + 24));
		const uint16_t res_u = decode_uint16(rec + 28);
		const uint16_t res_v = decode_uint16(rec + 30);

		const Vector3 axis_n = _nextgi_src_axis_seeds[axis];
		const int normal_axis = int(axis / 2);
		const int u_axis = (normal_axis + 1) % 3;
		const int v_axis = (u_axis + 1) % 3;

		NextGICardDesc card_desc;
		card_desc.axis_n = axis_n;
		card_desc.axis_u[u_axis] = 1.0f;
		card_desc.axis_v = card_desc.axis_n.cross(card_desc.axis_u);
		card_desc.half_u = MAX(half_extents[u_axis], texel_size * 0.5f);
		card_desc.half_v = MAX(half_extents[v_axis], texel_size * 0.5f);
		card_desc.origin = center + axis_n * (half_extents[normal_axis] + texel_size);
		card_desc.depth_range = half_extents[normal_axis] * 2.0f + texel_size * 2.0f;
		card_desc.texels_u = CLAMP(uint32_t(res_u), uint32_t(NEXTGI_SRC_CARD_MIN_TEXELS), uint32_t(NEXTGI_SRC_CARD_MAX_TEXELS));
		card_desc.texels_v = CLAMP(uint32_t(res_v), uint32_t(NEXTGI_SRC_CARD_MIN_TEXELS), uint32_t(NEXTGI_SRC_CARD_MAX_TEXELS));
		card_desc.area = card_desc.half_u * card_desc.half_v * 4.0f;

		built_descs.push_back(card_desc);
		built_groups.push_back(group);
		built_axes.push_back(axis);
		sizes.push_back(Vector2i(int(card_desc.texels_u), int(card_desc.texels_v)));
	}
	if (built_descs.is_empty()) {
		failed_meshes.insert(p_mesh);
		stats.failed_mesh_count++;
		return false;
	}

	// Scale each mesh's Stage-2 card set to the adaptive per-mesh atlas budget and cap tiny
	// sub-centimeter props at the 1 cm authored card-texel floor so large multi-mesh scenes retain
	// full SRC coverage without starving later meshes while small scenes keep full detail.
	const uint64_t atlas_texels = uint64_t(packer.get_width()) * uint64_t(packer.get_height());
	const uint64_t stage2_max_texels_per_mesh = p_max_texels > 0 ? p_max_texels : MAX<uint64_t>(atlas_texels / 64u, 4096u);
	nextgi_src_scale_cards_to_budget(built_descs, stage2_max_texels_per_mesh, NEXTGI_SRC_EMISSIVE_MIN_TEXEL_METERS);
	for (uint32_t i = 0; i < built_descs.size(); i++) {
		sizes[i] = Vector2i(int(built_descs[i].texels_u), int(built_descs[i].texels_v));
	}

	LocalVector<Rect2i> rects;
	bool allocated = packer.allocate_all(sizes, rects);
	for (int attempt = 0; !allocated && attempt < 8; attempt++) {
		bool shrank = false;
		for (uint32_t i = 0; i < built_descs.size(); i++) {
			const uint32_t nu = MAX(built_descs[i].texels_u / 2u, uint32_t(NEXTGI_SRC_CARD_MIN_TEXELS));
			const uint32_t nv = MAX(built_descs[i].texels_v / 2u, uint32_t(NEXTGI_SRC_CARD_MIN_TEXELS));
			if (nu < built_descs[i].texels_u || nv < built_descs[i].texels_v) {
				built_descs[i].texels_u = nu;
				built_descs[i].texels_v = nv;
				sizes[i] = Vector2i(int(nu), int(nv));
				shrank = true;
			}
		}
		if (!shrank) {
			break;
		}
		allocated = packer.allocate_all(sizes, rects);
	}
	if (!allocated) {
		// Let _build_card_set try compact Stage-1 clustered cards before giving up on this mesh.
		return false;
	}

	HashMap<uint32_t, float> surface_extents;
	const int mesh_surface_count = mesh_storage->mesh_get_surface_count(p_mesh);
	const uint32_t part_count = uint32_t(desc->rt_proxy_parts.size() / 4);
	const uint32_t vgd_surface_count = part_count > 0 ? uint32_t(desc->rt_proxy_surface_ranges.size() / (part_count * 2)) : 0u;
	const float *pos_ptr = desc->rt_proxy_positions.ptr();
	const uint32_t total_verts = uint32_t(desc->rt_proxy_positions.size() / 3);
	const uint8_t *idx_bytes = desc->rt_proxy_indices.ptr();
	const uint32_t total_indices = uint32_t(desc->rt_proxy_indices.size() / 4);
	for (int s = 0; s < mesh_surface_count; s++) {
		const bool is_virtual = s < 32 && ((desc->eligible_surface_mask & (1u << uint32_t(s))) != 0u);
		if (is_virtual && uint32_t(s) < vgd_surface_count) {
			Vector3 lo(Math::INF, Math::INF, Math::INF);
			Vector3 hi(-Math::INF, -Math::INF, -Math::INF);
			for (uint32_t p = 0; p < part_count; p++) {
				const uint32_t v_off = uint32_t(MAX(desc->rt_proxy_parts[p * 4 + 0], 0));
				const uint32_t i_off = uint32_t(MAX(desc->rt_proxy_parts[p * 4 + 2], 0));
				const uint32_t first_idx = uint32_t(MAX(desc->rt_proxy_surface_ranges[(p * vgd_surface_count + uint32_t(s)) * 2 + 0], 0));
				const uint32_t idx_cnt = uint32_t(MAX(desc->rt_proxy_surface_ranges[(p * vgd_surface_count + uint32_t(s)) * 2 + 1], 0));
				if (uint64_t(i_off) + first_idx + idx_cnt > total_indices) {
					continue;
				}
				for (uint32_t k = 0; k < idx_cnt; k++) {
					const uint32_t local_idx = decode_uint32(idx_bytes + (i_off + first_idx + k) * 4u);
					if (uint64_t(v_off) + local_idx >= total_verts) {
						continue;
					}
					const uint64_t base = (uint64_t(v_off) + local_idx) * 3u;
					const Vector3 vertex(pos_ptr[base + 0], pos_ptr[base + 1], pos_ptr[base + 2]);
					lo = lo.min(vertex);
					hi = hi.max(vertex);
				}
			}
			if (lo.x <= hi.x) {
				const Vector3 extent = hi - lo;
				surface_extents.insert(uint32_t(s), MAX(extent.x, MAX(extent.y, extent.z)));
			}
		} else {
			Vector<float> surface_positions;
			Vector<uint32_t> surface_indices;
			if (mesh_storage->mesh_nextgi_get_cpu_geometry(p_mesh, uint32_t(s), surface_positions, surface_indices)) {
				Vector3 lo(Math::INF, Math::INF, Math::INF);
				Vector3 hi(-Math::INF, -Math::INF, -Math::INF);
				for (int i = 0; i + 2 < surface_positions.size(); i += 3) {
					const Vector3 vertex(surface_positions[i], surface_positions[i + 1], surface_positions[i + 2]);
					lo = lo.min(vertex);
					hi = hi.max(vertex);
				}
				if (lo.x <= hi.x) {
					const Vector3 extent = hi - lo;
					surface_extents.insert(uint32_t(s), MAX(extent.x, MAX(extent.y, extent.z)));
				}
			}
		}
	}

	const uint32_t set_index = card_sets.size();
	NextGICardSet set;
	set.first_card = cards.size();
	set.card_count = built_descs.size();
	set.texel_size = texel_size;
	set.capture_scale = 1.0f;
	for (uint32_t i = 0; i < built_descs.size(); i++) {
		const NextGICardDesc &card_desc = built_descs[i];
		NextGICard card;
		card.origin[0] = card_desc.origin.x;
		card.origin[1] = card_desc.origin.y;
		card.origin[2] = card_desc.origin.z;
		card.origin[3] = float(uint32_t(built_groups[i]) + 1u);
		card.axis_u[0] = card_desc.axis_u.x;
		card.axis_u[1] = card_desc.axis_u.y;
		card.axis_u[2] = card_desc.axis_u.z;
		card.axis_u[3] = card_desc.half_u;
		card.axis_v[0] = card_desc.axis_v.x;
		card.axis_v[1] = card_desc.axis_v.y;
		card.axis_v[2] = card_desc.axis_v.z;
		card.axis_v[3] = card_desc.half_v;
		card.axis_n[0] = card_desc.axis_n.x;
		card.axis_n[1] = card_desc.axis_n.y;
		card.axis_n[2] = card_desc.axis_n.z;
		card.axis_n[3] = card_desc.depth_range;
		card.atlas_rect[0] = uint32_t(rects[i].position.x);
		card.atlas_rect[1] = uint32_t(rects[i].position.y);
		card.atlas_rect[2] = uint32_t(rects[i].size.x);
		card.atlas_rect[3] = uint32_t(rects[i].size.y);
		cards.push_back(card);
		card_descs.push_back(card_desc);
		card_capture_counts.push_back(0);
	}
	card_sets.push_back(set);
	CardSetState state;
	state.mesh = p_mesh;
	state.surface_extents = surface_extents;
	state.is_stage2 = true;
	state.card_groups = built_groups;
	state.card_axes = built_axes;
	card_set_states.push_back(state);
	if (!mesh_card_sets.has(p_mesh)) {
		mesh_card_sets.insert(p_mesh, set_index);
	}
	key_card_sets.insert(p_key, set_index);
	stats.material_capture_count = key_card_sets.size();
	stats.card_set_count++;
	stats.card_count += set.card_count;
	gpu_dirty = true;
	const float max_extent = float(mesh_storage->mesh_get_aabb(p_mesh).get_longest_axis_size());
	print_line(vformat("NextGI SRC: Stage-2 card set %d: %d cards, texel %.4f, mesh extent %.3f.", set_index, set.card_count, set.texel_size, max_extent));
	return true;
}

static bool _nextgi_stage2_dominant_face_axis(const Vector3 &p_a, const Vector3 &p_b, const Vector3 &p_c, uint8_t &r_axis) {
	// Godot front-facing triangles wind clockwise, so the outward face normal is (c - a) x (b - a),
	// matching nextgeo_rt_proxy.cpp:dominant_face_axis.
	const double ux = double(p_c.x) - double(p_a.x);
	const double uy = double(p_c.y) - double(p_a.y);
	const double uz = double(p_c.z) - double(p_a.z);
	const double vx = double(p_b.x) - double(p_a.x);
	const double vy = double(p_b.y) - double(p_a.y);
	const double vz = double(p_b.z) - double(p_a.z);
	const double nx = uy * vz - uz * vy;
	const double ny = uz * vx - ux * vz;
	const double nz = ux * vy - uy * vx;
	const double len2 = nx * nx + ny * ny + nz * nz;
	if (!(len2 > 1e-24)) {
		return false;
	}
	const double anx = Math::abs(nx);
	const double any = Math::abs(ny);
	const double anz = Math::abs(nz);
	if (anx >= any && anx >= anz) {
		r_axis = nx >= 0.0 ? 0 : 1;
	} else if (any >= anz) {
		r_axis = ny >= 0.0 ? 2 : 3;
	} else {
		r_axis = nz >= 0.0 ? 4 : 5;
	}
	return true;
}

bool NextGISRC::_ensure_stage2_proxy_instances(CardSetState &r_state) {
	const uint32_t card_count = r_state.card_groups.size();
	if (card_count == 0 || r_state.card_axes.size() != card_count) {
		return false;
	}
	if (r_state.proxy_instances.size() == card_count) {
		return true;
	}
	_release_stage2_proxy_instances(r_state);

	MeshStorage *mesh_storage = MeshStorage::get_singleton();
	RenderingServer *server = RenderingServer::get_singleton();
	RendererSceneRenderRD *scene = RendererSceneRenderRD::get_singleton();
	if (mesh_storage == nullptr || server == nullptr || scene == nullptr || RSG::virtual_mesh_storage == nullptr || !mesh_storage->owns_mesh(r_state.mesh)) {
		return false;
	}
	const RenderingServerTypes::VirtualGeometryDesc *desc = RSG::virtual_mesh_storage->mesh_get_virtual_geometry_desc(r_state.mesh);
	if (desc == nullptr) {
		return false;
	}
	const int surface_count = mesh_storage->mesh_get_surface_count(r_state.mesh);
	if (surface_count <= 0) {
		return false;
	}

	HashMap<uint32_t, uint32_t> group_axis_to_card;
	for (uint32_t c = 0; c < card_count; c++) {
		const uint32_t ga_key = (uint32_t(r_state.card_groups[c]) << 8u) | uint32_t(r_state.card_axes[c]);
		group_axis_to_card.insert(ga_key, c);
	}

	struct CardTri {
		Vector3 pa;
		Vector3 pb;
		Vector3 pc;
		Vector3 fn;
		Vector2 uva;
		Vector2 uvb;
		Vector2 uvc;
	};
	struct CardSurfaceBucket {
		LocalVector<CardTri> tris;
	};
	LocalVector<CardSurfaceBucket> card_buckets;
	card_buckets.resize(uint64_t(card_count) * uint32_t(surface_count));

	const uint32_t part_count = uint32_t(desc->rt_proxy_parts.size() / 4);
	const uint32_t vgd_surface_count = part_count > 0 ? uint32_t(desc->rt_proxy_surface_ranges.size() / (part_count * 2)) : 0u;
	const float *pos_ptr = desc->rt_proxy_positions.ptr();
	const uint32_t total_verts = uint32_t(desc->rt_proxy_positions.size() / 3);
	const float *uv_ptr = desc->rt_proxy_uvs.ptr();
	const uint32_t total_uv_verts = uint32_t(desc->rt_proxy_uvs.size() / 2);
	const bool has_proxy_uvs = uv_ptr != nullptr && total_uv_verts >= total_verts;
	const uint8_t *idx_bytes = desc->rt_proxy_indices.ptr();
	const uint32_t total_indices = uint32_t(desc->rt_proxy_indices.size() / 4);
	const uint8_t *grp_bytes = desc->rt_proxy_triangle_groups.ptr();
	const uint32_t total_tri_groups = uint32_t(desc->rt_proxy_triangle_groups.size() / 2);

	for (int s = 0; s < surface_count; s++) {
		const bool is_virtual = s < 32 && ((desc->eligible_surface_mask & (1u << uint32_t(s))) != 0u);
		if (!is_virtual || uint32_t(s) >= vgd_surface_count) {
			continue;
		}
		for (uint32_t p = 0; p < part_count; p++) {
			const uint32_t v_off = uint32_t(MAX(desc->rt_proxy_parts[p * 4 + 0], 0));
			const uint32_t i_off = uint32_t(MAX(desc->rt_proxy_parts[p * 4 + 2], 0));
			const uint32_t first_idx = uint32_t(MAX(desc->rt_proxy_surface_ranges[(p * vgd_surface_count + uint32_t(s)) * 2 + 0], 0));
			const uint32_t idx_cnt = uint32_t(MAX(desc->rt_proxy_surface_ranges[(p * vgd_surface_count + uint32_t(s)) * 2 + 1], 0));
			if (uint64_t(i_off) + first_idx + idx_cnt > total_indices) {
				continue;
			}
			for (uint32_t k = 0; k + 2 < idx_cnt; k += 3) {
				const uint32_t global_idx = i_off + first_idx + k;
				const uint32_t global_tri = global_idx / 3u;
				if (global_tri >= total_tri_groups) {
					continue;
				}
				const uint16_t tri_group = decode_uint16(grp_bytes + global_tri * 2u);
				const uint32_t ia = v_off + decode_uint32(idx_bytes + (global_idx + 0) * 4u);
				const uint32_t ib = v_off + decode_uint32(idx_bytes + (global_idx + 1) * 4u);
				const uint32_t ic = v_off + decode_uint32(idx_bytes + (global_idx + 2) * 4u);
				if (ia >= total_verts || ib >= total_verts || ic >= total_verts) {
					continue;
				}
				const Vector3 pa(pos_ptr[uint64_t(ia) * 3u + 0], pos_ptr[uint64_t(ia) * 3u + 1], pos_ptr[uint64_t(ia) * 3u + 2]);
				const Vector3 pb(pos_ptr[uint64_t(ib) * 3u + 0], pos_ptr[uint64_t(ib) * 3u + 1], pos_ptr[uint64_t(ib) * 3u + 2]);
				const Vector3 pc(pos_ptr[uint64_t(ic) * 3u + 0], pos_ptr[uint64_t(ic) * 3u + 1], pos_ptr[uint64_t(ic) * 3u + 2]);
				uint8_t tri_axis = 0;
				if (!_nextgi_stage2_dominant_face_axis(pa, pb, pc, tri_axis)) {
					continue;
				}
				const uint32_t ga_key = (uint32_t(tri_group) << 8u) | uint32_t(tri_axis);
				const uint32_t *card_slot = group_axis_to_card.getptr(ga_key);
				if (card_slot == nullptr) {
					continue;
				}
				const Vector3 cross = (pc - pa).cross(pb - pa);
				const real_t len = cross.length();
				const Vector3 fn = len > CMP_EPSILON2 ? (cross / len) : _nextgi_src_axis_seeds[tri_axis];
				CardTri ct;
				ct.pa = pa;
				ct.pb = pb;
				ct.pc = pc;
				ct.fn = fn;
				if (has_proxy_uvs) {
					ct.uva = Vector2(uv_ptr[uint64_t(ia) * 2u + 0], uv_ptr[uint64_t(ia) * 2u + 1]);
					ct.uvb = Vector2(uv_ptr[uint64_t(ib) * 2u + 0], uv_ptr[uint64_t(ib) * 2u + 1]);
					ct.uvc = Vector2(uv_ptr[uint64_t(ic) * 2u + 0], uv_ptr[uint64_t(ic) * 2u + 1]);
				}
				card_buckets[uint64_t(*card_slot) * uint32_t(surface_count) + uint32_t(s)].tris.push_back(ct);
			}
		}
	}

	r_state.proxy_meshes.reserve(card_count);
	r_state.proxy_instances.reserve(card_count);

	for (uint32_t c = 0; c < card_count; c++) {
		const RID proxy_mesh = mesh_storage->mesh_allocate();
		mesh_storage->mesh_initialize(proxy_mesh);
		mesh_storage->mesh_nextgi_set_skip_rt_arena(proxy_mesh, true);

		Vector<RID> card_surface_materials;
		for (int s = 0; s < surface_count; s++) {
			const LocalVector<CardTri> &tris = card_buckets[uint64_t(c) * uint32_t(surface_count) + uint32_t(s)].tris;
			if (tris.is_empty()) {
				continue;
			}
			const uint32_t vtx_count = tris.size() * 3u;
			PackedVector3Array positions;
			PackedVector3Array normals;
			PackedVector2Array uvs;
			PackedInt32Array indices;
			positions.resize(int(vtx_count));
			normals.resize(int(vtx_count));
			uvs.resize(int(vtx_count));
			indices.resize(int(vtx_count));
			Vector3 *pos_w = positions.ptrw();
			Vector3 *nrm_w = normals.ptrw();
			Vector2 *uv_w = uvs.ptrw();
			int32_t *idx_w = indices.ptrw();
			for (uint32_t t = 0; t < tris.size(); t++) {
				const CardTri &ct = tris[t];
				const uint32_t base = t * 3u;
				pos_w[base + 0] = ct.pa;
				pos_w[base + 1] = ct.pb;
				pos_w[base + 2] = ct.pc;
				nrm_w[base + 0] = ct.fn;
				nrm_w[base + 1] = ct.fn;
				nrm_w[base + 2] = ct.fn;
				uv_w[base + 0] = ct.uva;
				uv_w[base + 1] = ct.uvb;
				uv_w[base + 2] = ct.uvc;
				idx_w[base + 0] = int32_t(base + 0);
				idx_w[base + 1] = int32_t(base + 1);
				idx_w[base + 2] = int32_t(base + 2);
			}
			Array arrays;
			arrays.resize(RSE::ARRAY_MAX);
			arrays[RSE::ARRAY_VERTEX] = positions;
			arrays[RSE::ARRAY_NORMAL] = normals;
			arrays[RSE::ARRAY_TEX_UV] = uvs;
			arrays[RSE::ARRAY_INDEX] = indices;
			RenderingServerTypes::SurfaceData sd;
			if (server->mesh_create_surface_data_from_arrays(&sd, RSE::PRIMITIVE_TRIANGLES, arrays) == OK) {
				const RID override_mat = s < r_state.surface_materials.size() ? r_state.surface_materials[s] : RID();
				sd.material = override_mat.is_valid() ? override_mat : mesh_storage->mesh_surface_get_material(r_state.mesh, s);
				mesh_storage->mesh_add_surface(proxy_mesh, sd);
				card_surface_materials.push_back(override_mat);
			}
		}

		if (mesh_storage->mesh_get_surface_count(proxy_mesh) == 0) {
			PackedVector3Array p_pos;
			PackedVector3Array p_nrm;
			PackedVector2Array p_uvs;
			PackedInt32Array p_idx;
			p_pos.resize(3);
			p_nrm.resize(3);
			p_uvs.resize(3);
			p_idx.resize(3);
			for (int k = 0; k < 3; k++) {
				p_pos.set(k, Vector3());
				p_nrm.set(k, Vector3(0, 1, 0));
				p_uvs.set(k, Vector2());
				p_idx.set(k, k);
			}
			Array arrays;
			arrays.resize(RSE::ARRAY_MAX);
			arrays[RSE::ARRAY_VERTEX] = p_pos;
			arrays[RSE::ARRAY_NORMAL] = p_nrm;
			arrays[RSE::ARRAY_TEX_UV] = p_uvs;
			arrays[RSE::ARRAY_INDEX] = p_idx;
			RenderingServerTypes::SurfaceData sd;
			if (server->mesh_create_surface_data_from_arrays(&sd, RSE::PRIMITIVE_TRIANGLES, arrays) == OK) {
				const RID override_mat = !r_state.surface_materials.is_empty() ? r_state.surface_materials[0] : RID();
				sd.material = override_mat.is_valid() ? override_mat : mesh_storage->mesh_surface_get_material(r_state.mesh, 0);
				mesh_storage->mesh_add_surface(proxy_mesh, sd);
				card_surface_materials.push_back(override_mat);
			}
		}

		RenderGeometryInstance *instance = scene->geometry_instance_create(proxy_mesh);
		if (instance == nullptr) {
			mesh_storage->free(proxy_mesh);
			_release_stage2_proxy_instances(r_state);
			return false;
		}
		const AABB local_bounds = mesh_storage->mesh_get_aabb(proxy_mesh);
		instance->set_material_override(r_state.material_override);
		instance->set_surface_materials(card_surface_materials);
		instance->set_transform(Transform3D(), local_bounds, local_bounds);
		r_state.proxy_meshes.push_back(proxy_mesh);
		r_state.proxy_instances.push_back(instance);
	}
	return true;
}

bool NextGISRC::_build_card_set(RID p_mesh, uint64_t p_key, bool p_axis_cards, uint64_t p_max_texels) {
	MeshStorage *mesh_storage = MeshStorage::get_singleton();
	if (mesh_storage == nullptr || !mesh_storage->owns_mesh(p_mesh)) {
		return false;
	}
	const RenderingServerTypes::VirtualGeometryDesc *vgd_desc = RSG::virtual_mesh_storage != nullptr ? RSG::virtual_mesh_storage->mesh_get_virtual_geometry_desc(p_mesh) : nullptr;
	if (!p_axis_cards && vgd_desc != nullptr && !vgd_desc->card_descriptors.is_empty()) {
		if (_build_stage2_card_set(p_mesh, p_key, p_max_texels)) {
			return true;
		}
		if (failed_meshes.has(p_mesh)) {
			return false;
		}
		// Stage-2 cards were unavailable, exceeded the per-mesh cap, or did not fit the atlas;
		// fall through to Stage-1 clustered cards (which still wait on RT parts when needed).
	}
	// The cards cover exactly the surfaces in the mesh's BLAS parts, so hits always find a card set.
	// No parts yet means the RT scene has not built them; try again next frame.
	const LocalVector<MeshStorage::NextGIRTPart> *parts = mesh_storage->mesh_nextgi_rt_get_parts(p_mesh);
	// GodotNext: ps_swrt_trace (#186, #188). The software tier has no RT scene, so no parts: its
	// cards cover the surfaces the TLAS would take (nextgi_src_card_surfaces()).
	const NextGI *next_gi = NextGI::get_singleton();
	const bool software = next_gi != nullptr && next_gi->get_tier_result().tier == NextGI::TIER_SOFTWARE;
	if (parts == nullptr && !software) {
		return false;
	}
	LocalVector<uint32_t> part_surfaces;
	if (parts != nullptr) {
		for (const MeshStorage::NextGIRTPart &part : *parts) {
			for (const NextGIRTPartGeometry &geometry : part.geometries) {
				part_surfaces.push_back(geometry.surface);
			}
		}
	}
	// GodotNext: nextgi_hit_lighting (#129). When hit lighting admits alpha-blended instances into the TLAS,
	// build SRC cards for their blended surfaces too so they receive indirect GI.
	if (next_gi != nullptr && next_gi->is_hit_lighting_translucent_enabled() && MaterialStorage::get_singleton() != nullptr) {
		if (const LocalVector<MeshStorage::NextGIRTPart> *shadow_parts = mesh_storage->mesh_nextgi_rt_get_shadow_parts(p_mesh)) {
			for (const MeshStorage::NextGIRTPart &part : *shadow_parts) {
				for (const NextGIRTPartGeometry &geometry : part.geometries) {
					const RID mat = mesh_storage->mesh_surface_get_material(p_mesh, int(geometry.surface));
					if (mat.is_valid() && MaterialStorage::get_singleton()->material_get_nextgi_rt_class(mat) == MaterialStorage::ShaderData::NEXTGI_RT_BLENDED) {
						part_surfaces.push_back(geometry.surface);
					}
				}
			}
		}
	}
	const int surface_count = mesh_storage->mesh_get_surface_count(p_mesh);
	LocalVector<NextGISRCSurface> surface_infos;
	surface_infos.resize(uint32_t(MAX(surface_count, 0)));
	if (software && part_surfaces.is_empty()) {
		for (int surface = 0; surface < surface_count; surface++) {
			Vector<float> cpu_positions;
			Vector<uint32_t> cpu_indices;
			surface_infos[surface].cpu_geometry = mesh_storage->mesh_nextgi_get_cpu_geometry(p_mesh, uint32_t(surface), cpu_positions, cpu_indices);
			surface_infos[surface].alpha = nextgi_rt_material_is_alpha(mesh_storage->mesh_surface_get_material(p_mesh, surface));
		}
	}
	LocalVector<uint32_t> surfaces;
	// GodotNext: nextgi_skinned_actors (#59). A skinned mesh has no static BLAS parts; its
	// bind-pose cards come from the mesh's CPU geometry instead.
	nextgi_src_card_surfaces(part_surfaces.ptr(), part_surfaces.size(), software, mesh_storage->mesh_nextgi_rt_is_skinned(p_mesh), surface_infos.ptr(), surface_infos.size(), surfaces);
	if (surfaces.is_empty()) {
		return false; // No parts yet: the RT scene has not built them; try again next frame.
	}

	LocalVector<float> positions;
	LocalVector<uint32_t> indices;
	HashMap<uint32_t, float> surface_extents;
	for (uint32_t surface : surfaces) {
		Vector<float> surface_positions;
		Vector<uint32_t> surface_indices;
		if (!mesh_storage->mesh_nextgi_get_cpu_geometry(p_mesh, surface, surface_positions, surface_indices)) {
			continue;
		}
		const uint32_t base = positions.size() / 3;
		// GodotNext: nextgi_emissive_contract (#60). Track the longest axis of this surface.
		Vector3 lo(Math::INF, Math::INF, Math::INF);
		Vector3 hi(-Math::INF, -Math::INF, -Math::INF);
		for (int i = 0; i + 2 < surface_positions.size(); i += 3) {
			const Vector3 vertex(surface_positions[i], surface_positions[i + 1], surface_positions[i + 2]);
			lo = lo.min(vertex);
			hi = hi.max(vertex);
		}
		if (lo.x <= hi.x) {
			const Vector3 extent = hi - lo;
			surface_extents.insert(surface, MAX(extent.x, MAX(extent.y, extent.z)));
		}
		for (int i = 0; i < surface_positions.size(); i++) {
			positions.push_back(surface_positions[i]);
		}
		for (int i = 0; i < surface_indices.size(); i++) {
			indices.push_back(surface_indices[i] + base);
		}
	}
	if (positions.is_empty() && vgd_desc != nullptr && !vgd_desc->rt_proxy_positions.is_empty() && !vgd_desc->rt_proxy_indices.is_empty()) {
		const uint32_t part_count = uint32_t(vgd_desc->rt_proxy_parts.size() / 4);
		const uint32_t vgd_surface_count = part_count > 0 ? uint32_t(vgd_desc->rt_proxy_surface_ranges.size() / (part_count * 2)) : 0u;
		const float *pos_ptr = vgd_desc->rt_proxy_positions.ptr();
		const uint32_t total_verts = uint32_t(vgd_desc->rt_proxy_positions.size() / 3);
		const uint8_t *idx_bytes = vgd_desc->rt_proxy_indices.ptr();
		const uint32_t total_indices = uint32_t(vgd_desc->rt_proxy_indices.size() / 4);
		positions.resize(total_verts * 3u);
		memcpy(positions.ptr(), pos_ptr, size_t(total_verts) * 3u * sizeof(float));
		for (uint32_t s = 0; s < vgd_surface_count; s++) {
			Vector3 lo(Math::INF, Math::INF, Math::INF);
			Vector3 hi(-Math::INF, -Math::INF, -Math::INF);
			for (uint32_t p = 0; p < part_count; p++) {
				const uint32_t v_off = uint32_t(MAX(vgd_desc->rt_proxy_parts[p * 4 + 0], 0));
				const uint32_t i_off = uint32_t(MAX(vgd_desc->rt_proxy_parts[p * 4 + 2], 0));
				const uint32_t first_idx = uint32_t(MAX(vgd_desc->rt_proxy_surface_ranges[(p * vgd_surface_count + s) * 2 + 0], 0));
				const uint32_t idx_cnt = uint32_t(MAX(vgd_desc->rt_proxy_surface_ranges[(p * vgd_surface_count + s) * 2 + 1], 0));
				if (uint64_t(i_off) + first_idx + idx_cnt > total_indices) {
					continue;
				}
				for (uint32_t k = 0; k < idx_cnt; k++) {
					const uint32_t local_idx = decode_uint32(idx_bytes + (i_off + first_idx + k) * 4u);
					if (uint64_t(v_off) + local_idx >= total_verts) {
						continue;
					}
					const uint32_t v = v_off + local_idx;
					indices.push_back(v);
					const uint64_t base = uint64_t(v) * 3u;
					const Vector3 vertex(pos_ptr[base + 0], pos_ptr[base + 1], pos_ptr[base + 2]);
					lo = lo.min(vertex);
					hi = hi.max(vertex);
				}
			}
			if (lo.x <= hi.x) {
				const Vector3 extent = hi - lo;
				surface_extents.insert(s, MAX(extent.x, MAX(extent.y, extent.z)));
			}
		}
	}

	NextGICardClusterResult result;
	if (p_axis_cards) {
		AABB bounds;
		for (uint32_t i = 0; i < positions.size(); i += 3) {
			bounds.expand_to(Vector3(positions[i], positions[i + 1], positions[i + 2]));
		}
		nextgi_src_axis_cards(bounds, result);
	} else {
		nextgi_src_cluster_cards(positions.ptr(), positions.size() / 3, indices.ptr(), indices.size(), result);
	}
	if (result.cards.is_empty()) {
		// No CPU geometry (already released) or only degenerate triangles.
		failed_meshes.insert(p_mesh);
		stats.failed_mesh_count++;
		return false;
	}

	// Apply the adaptive per-mesh atlas budget and 1 cm texel floor to Stage-1 card sets so large
	// multi-mesh scenes never exhaust the material atlas while small/medium scenes keep crisp cards.
	const uint64_t atlas_texels = uint64_t(packer.get_width()) * uint64_t(packer.get_height());
	const uint64_t stage1_max_texels_per_mesh = p_max_texels > 0 ? p_max_texels : MAX<uint64_t>(atlas_texels / 32u, 4096u);
	nextgi_src_scale_cards_to_budget(result.cards, stage1_max_texels_per_mesh, NEXTGI_SRC_EMISSIVE_MIN_TEXEL_METERS);

	LocalVector<Vector2i> sizes;
	for (const NextGICardDesc &card : result.cards) {
		sizes.push_back(Vector2i(int(card.texels_u), int(card.texels_v)));
	}
	LocalVector<Rect2i> rects;
	bool allocated = packer.allocate_all(sizes, rects);
	for (int attempt = 0; !allocated && attempt < 8; attempt++) {
		bool shrank = false;
		for (uint32_t i = 0; i < result.cards.size(); i++) {
			const uint32_t nu = MAX(result.cards[i].texels_u / 2u, uint32_t(NEXTGI_SRC_CARD_MIN_TEXELS));
			const uint32_t nv = MAX(result.cards[i].texels_v / 2u, uint32_t(NEXTGI_SRC_CARD_MIN_TEXELS));
			if (nu < result.cards[i].texels_u || nv < result.cards[i].texels_v) {
				result.cards[i].texels_u = nu;
				result.cards[i].texels_v = nv;
				sizes[i] = Vector2i(int(nu), int(nv));
				shrank = true;
			}
		}
		if (!shrank) {
			break;
		}
		allocated = packer.allocate_all(sizes, rects);
	}
	if (!allocated) {
		WARN_PRINT_ONCE("The NextGI SRC material atlas is full; meshes without space get no cards (the P1b LRU, #41, evicts).");
		atlas_full_meshes.insert(p_mesh);
		stats.failed_mesh_count++;
		return false;
	}

	const uint32_t set_index = card_sets.size();
	NextGICardSet set;
	set.first_card = cards.size();
	set.card_count = result.cards.size();
	set.texel_size = result.texel_size;
	set.capture_scale = 1.0f;
	for (uint32_t i = 0; i < result.cards.size(); i++) {
		const NextGICardDesc &desc = result.cards[i];
		NextGICard card;
		card.origin[0] = desc.origin.x;
		card.origin[1] = desc.origin.y;
		card.origin[2] = desc.origin.z;
		card.origin[3] = 0.0f;
		card.axis_u[0] = desc.axis_u.x;
		card.axis_u[1] = desc.axis_u.y;
		card.axis_u[2] = desc.axis_u.z;
		card.axis_u[3] = desc.half_u;
		card.axis_v[0] = desc.axis_v.x;
		card.axis_v[1] = desc.axis_v.y;
		card.axis_v[2] = desc.axis_v.z;
		card.axis_v[3] = desc.half_v;
		card.axis_n[0] = desc.axis_n.x;
		card.axis_n[1] = desc.axis_n.y;
		card.axis_n[2] = desc.axis_n.z;
		card.axis_n[3] = desc.depth_range;
		card.atlas_rect[0] = uint32_t(rects[i].position.x);
		card.atlas_rect[1] = uint32_t(rects[i].position.y);
		card.atlas_rect[2] = uint32_t(rects[i].size.x);
		card.atlas_rect[3] = uint32_t(rects[i].size.y);
		cards.push_back(card);
		card_descs.push_back(desc);
		card_capture_counts.push_back(0);
	}
	card_sets.push_back(set);
	CardSetState state;
	state.mesh = p_mesh;
	state.surface_extents = surface_extents;
	card_set_states.push_back(state);
	if (!mesh_card_sets.has(p_mesh)) {
		mesh_card_sets.insert(p_mesh, set_index);
	}
	key_card_sets.insert(p_key, set_index);
	stats.material_capture_count = key_card_sets.size();
	stats.card_set_count++;
	stats.card_count += set.card_count;
	gpu_dirty = true;
	print_line(vformat("NextGI SRC: card set %d: %d cards, texel %.4f, mesh extent %.3f.", set_index, set.card_count, set.texel_size, result.max_extent));
	return true;
}

void NextGISRC::_upload_gpu_data() {
	RD *rd = RD::get_singleton();
	gpu_dirty = false;
	if (cards.size() > card_capacity) {
		if (card_buffer.is_valid()) {
			rd->free_rid(card_buffer);
		}
		card_capacity = MAX(cards.size(), card_capacity * 2);
		card_buffer = rd->storage_buffer_create(card_capacity * sizeof(NextGICard));
		rd->set_resource_name(card_buffer, "NextGI SRC Cards");
	}
	if (card_sets.size() > card_set_capacity) {
		if (card_set_buffer.is_valid()) {
			rd->free_rid(card_set_buffer);
		}
		card_set_capacity = MAX(card_sets.size(), card_set_capacity * 2);
		card_set_buffer = rd->storage_buffer_create(card_set_capacity * sizeof(NextGICardSet));
		rd->set_resource_name(card_set_buffer, "NextGI SRC Card Sets");
	}
	if (card_buffer.is_valid() && !cards.is_empty()) {
		rd->buffer_update(card_buffer, 0, cards.size() * sizeof(NextGICard), cards.ptr());
	}
	if (card_set_buffer.is_valid() && !card_sets.is_empty()) {
		rd->buffer_update(card_set_buffer, 0, card_sets.size() * sizeof(NextGICardSet), card_sets.ptr());
	}
}

void NextGISRC::_refresh_card_set_materials(uint32_t p_set_index, RID p_mesh, RenderGeometryInstance *p_instance, uint64_t p_global_material_serial) {
	if (p_set_index >= card_set_states.size() || p_instance == nullptr) {
		return;
	}
	CardSetState &state = card_set_states[p_set_index];
	if (state.material_serial_initialized && state.checked_material_serial == p_global_material_serial) {
		return;
	}
	MaterialStorage *material_storage = MaterialStorage::get_singleton();
	MeshStorage *mesh_storage = MeshStorage::get_singleton();
	RenderGeometryInstanceBase *geometry = static_cast<RenderGeometryInstanceBase *>(p_instance);
	if (material_storage == nullptr || mesh_storage == nullptr || geometry->data == nullptr || !mesh_storage->owns_mesh(p_mesh)) {
		return;
	}
	uint64_t override_serial = 0;
	LocalVector<uint64_t> surface_serials;
	if (geometry->data->material_override.is_valid()) {
		override_serial = material_storage->material_get_change_serial(geometry->data->material_override);
	} else {
		const int surface_count = mesh_storage->mesh_get_surface_count(p_mesh);
		surface_serials.reserve(uint32_t(MAX(surface_count, 0)) * 2u);
		for (int s = 0; s < surface_count; s++) {
			const RID surface_override = s < geometry->data->surface_materials.size() ? geometry->data->surface_materials[s] : RID();
			const RID mat = surface_override.is_valid() ? surface_override : mesh_storage->mesh_surface_get_material(p_mesh, s);
			surface_serials.push_back(mat.get_id());
			surface_serials.push_back(mat.is_valid() ? material_storage->material_get_change_serial(mat) : 0u);
		}
	}
	const uint64_t serial_hash = nextgi_src_material_serial_hash(override_serial, surface_serials.ptr(), surface_serials.size());
	if (state.material_serial_initialized && state.material_serial_hash != serial_hash) {
		if (state.captured > 0 || !state.proxy_instances.is_empty()) {
			invalidate_captures(p_set_index);
		}
	}
	state.material_serial_hash = serial_hash;
	state.material_serial_initialized = true;
	state.checked_material_serial = p_global_material_serial;
}

void NextGISRC::capture(RenderDataRD *p_render_data, bool p_shadow_batch_open) {
	// Capture shares RENDER_LIST_SECONDARY with the shadow batch (§8.3), so it runs only after
	// _render_shadow_end.
	if (p_shadow_batch_open) {
		stats.shadow_batch_refusals++;
	}
	DEV_ASSERT(!p_shadow_batch_open);
	ERR_FAIL_COND_MSG(p_shadow_batch_open, "NextGI SRC capture must not run inside a shadow batch.");
	ERR_FAIL_NULL(p_render_data);
	if (atlas_fb.is_null()) {
		return;
	}

	MeshStorage *mesh_storage = MeshStorage::get_singleton();
	const uint64_t global_material_serial = MaterialStorage::get_singleton() != nullptr ? MaterialStorage::get_singleton()->get_material_change_serial() : 0u;
	const RendererSceneRender::RenderSDFGIUpdateData *update_data = p_render_data->sdfgi_update_data;
	struct PendingCard {
		RenderGeometryInstance *instance = nullptr;
		Transform3D instance_transform;
		uint32_t card = 0;
		uint32_t set_index = 0;
		float solid_angle = 0.0f;
		uint32_t texels = 0;
		RID mesh;
	};
	LocalVector<PendingCard> pending;
	HashSet<uint32_t> queued_cards;
	// GodotNext: ps_swrt_trace (#186, #188). The cards come from the CPU copies, which a device
	// without ray query keeps too.
	if (update_data != nullptr && update_data->nextgi_rt_instances != nullptr && mesh_storage->mesh_nextgi_cpu_geometry_is_enabled()) {
		const LocalVector<RendererSceneRender::NextGIRTInstance> &rt_instances = *update_data->nextgi_rt_instances;
		// Sort instances by descending angular radius so foreground/large meshes claim material
		// atlas space first, and compute a proportional per-mesh texel budget when many distinct
		// meshes share the atlas (keeping full resolution on small/medium scenes).
		LocalVector<NextGISRCInstancePriority> order;
		order.resize(rt_instances.size());
		HashSet<uint64_t> pending_keys;
		for (uint32_t i = 0; i < rt_instances.size(); i++) {
			order[i] = { i, rt_instances[i].angular_radius };
			RenderGeometryInstanceBase *gi = static_cast<RenderGeometryInstanceBase *>(rt_instances[i].geometry_instance);
			if (gi != nullptr && gi->data != nullptr) {
				const RID m = rt_instances[i].mesh_override.is_valid() ? rt_instances[i].mesh_override : gi->data->base;
				if (mesh_storage->owns_mesh(m) && !failed_meshes.has(m) && !atlas_full_meshes.has(m)) {
					const uint64_t k = _nextgi_src_instance_key(gi);
					if (!key_card_sets.has(k)) {
						pending_keys.insert(k);
					}
				}
			}
		}
		order.sort();
		const uint64_t atlas_texels = uint64_t(packer.get_width()) * uint64_t(packer.get_height());
		const uint64_t remaining_texels = atlas_texels > packer.get_used_texels() ? (atlas_texels - packer.get_used_texels()) : 0u;
		const uint64_t total_sets = uint64_t(card_sets.size()) + uint64_t(pending_keys.size());
		uint64_t per_mesh_budget = 0;
		if (total_sets > 48u && pending_keys.size() > 0u) {
			const uint64_t target_remaining = (remaining_texels * 3u) / 4u;
			const uint64_t max_cap = MAX<uint64_t>(atlas_texels / 256u, 4096u);
			per_mesh_budget = CLAMP(target_remaining / uint64_t(pending_keys.size()), uint64_t(512u), max_cap);
		}
		for (const NextGISRCInstancePriority &priority : order) {
			const RendererSceneRender::NextGIRTInstance &fed = rt_instances[priority.index];
			RenderGeometryInstanceBase *geometry_instance = static_cast<RenderGeometryInstanceBase *>(fed.geometry_instance);
			if (geometry_instance == nullptr || geometry_instance->data == nullptr) {
				continue;
			}
			const RID mesh = fed.mesh_override.is_valid() ? fed.mesh_override : geometry_instance->data->base;
			if (!mesh_storage->owns_mesh(mesh) || failed_meshes.has(mesh) || atlas_full_meshes.has(mesh)) {
				continue;
			}
			const uint64_t key = _nextgi_src_instance_key(geometry_instance);
			const uint32_t *set_index = key_card_sets.getptr(key);
			if (set_index == nullptr) {
				if (!_build_card_set(mesh, key, false, per_mesh_budget)) {
					continue;
				}
				set_index = key_card_sets.getptr(key);
				ERR_CONTINUE(set_index == nullptr);
				_check_emissive_contract(geometry_instance, *set_index);
			}
			CardSetState &state = card_set_states[*set_index];
			_refresh_card_set_materials(*set_index, mesh, geometry_instance, global_material_serial);
			RenderGeometryInstance *capture_instance = geometry_instance;
			Transform3D capture_transform = fed.has_rt_transform ? fed.rt_transform : geometry_instance->transform;
			if (state.is_stage2) {
				state.material_override = geometry_instance->data->material_override;
				state.surface_materials = geometry_instance->data->surface_materials;
			}
			const NextGICardSet &set = card_sets[*set_index];
			for (uint32_t card = set.first_card; card < set.first_card + set.card_count; card++) {
				if (card_capture_counts[card] != 0 || queued_cards.has(card)) {
					continue;
				}
				if (state.is_stage2) {
					if (!_ensure_stage2_proxy_instances(state)) {
						break;
					}
					const uint32_t local_card = card - set.first_card;
					ERR_CONTINUE(local_card >= state.proxy_instances.size());
					capture_instance = state.proxy_instances[local_card];
					capture_transform = Transform3D();
				}
				queued_cards.insert(card);
				PendingCard item;
				item.instance = capture_instance;
				item.instance_transform = capture_transform;
				item.card = card;
				item.set_index = *set_index;
				item.solid_angle = nextgi_src_solid_angle(Math::sin(fed.angular_radius), 1.0f);
				item.texels = cards[card].atlas_rect[2] * cards[card].atlas_rect[3];
				item.mesh = mesh;
				pending.push_back(item);
			}
		}
	}
	NextGI *next_gi = NextGI::get_singleton();
	if (next_gi != nullptr && next_gi->get_rt_scene() != nullptr && next_gi->get_rt_scene()->get_far_field() != nullptr) {
		LocalVector<NextGIFarField::CaptureSource> far_sources;
		next_gi->get_rt_scene()->get_far_field()->capture_sources(far_sources);
		uint64_t far_pending = 0;
		for (const NextGIFarField::CaptureSource &source : far_sources) {
			if (source.instance != nullptr && !failed_meshes.has(source.mesh) && !atlas_full_meshes.has(source.mesh)) {
				const uint64_t k = _nextgi_src_instance_key(source.instance);
				if (!key_card_sets.has(k)) {
					far_pending++;
				}
			}
		}
		uint64_t far_per_mesh_budget = 0;
		if (far_pending > 0u && uint64_t(card_sets.size()) + far_pending > 48u) {
			const uint64_t atlas_texels = uint64_t(packer.get_width()) * uint64_t(packer.get_height());
			const uint64_t remaining_texels = atlas_texels > packer.get_used_texels() ? (atlas_texels - packer.get_used_texels()) : 0u;
			const uint64_t target_remaining = (remaining_texels * 3u) / 4u;
			const uint64_t max_cap = MAX<uint64_t>(atlas_texels / 256u, 4096u);
			far_per_mesh_budget = CLAMP(target_remaining / far_pending, uint64_t(512u), max_cap);
		}
		for (const NextGIFarField::CaptureSource &source : far_sources) {
			if (source.instance == nullptr || failed_meshes.has(source.mesh) || atlas_full_meshes.has(source.mesh)) {
				continue;
			}
			const uint64_t key = _nextgi_src_instance_key(source.instance);
			const uint32_t *set_index = key_card_sets.getptr(key);
			if (set_index == nullptr) {
				if (!_build_card_set(source.mesh, key, true, far_per_mesh_budget)) {
					continue;
				}
				set_index = key_card_sets.getptr(key);
				ERR_CONTINUE(set_index == nullptr);
				_check_emissive_contract(source.instance, *set_index);
			}
			_refresh_card_set_materials(*set_index, source.mesh, source.instance, global_material_serial);
			const NextGICardSet &set = card_sets[*set_index];
			for (uint32_t card = set.first_card; card < set.first_card + set.card_count; card++) {
				if (card_capture_counts[card] != 0 || queued_cards.has(card)) {
					continue;
				}
				queued_cards.insert(card);
				PendingCard item;
				item.instance = source.instance;
				item.instance_transform = source.transform;
				item.card = card;
				item.set_index = *set_index;
				item.solid_angle = nextgi_src_solid_angle(Math::sin(source.angular_radius), 1.0f);
				item.texels = cards[card].atlas_rect[2] * cards[card].atlas_rect[3];
				item.mesh = source.mesh;
				pending.push_back(item);
			}
		}
	}
	LocalVector<NextGICaptureCandidate> candidates;
	candidates.resize(pending.size());
	for (uint32_t i = 0; i < pending.size(); i++) {
		candidates[i].id = i;
		candidates[i].solid_angle = pending[i].solid_angle;
		candidates[i].texels = pending[i].texels;
		candidates[i].first_residency = true;
	}
	LocalVector<uint32_t> accepted;
	accepted.resize(pending.size());
	const uint32_t accepted_count = pending.is_empty() ? 0 : nextgi_src_select_captures(candidates.ptr(), candidates.size(), accepted.ptr(), NEXTGI_SRC_CAPTURE_CARD_CAP, NEXTGI_SRC_CAPTURE_TEXEL_CAP);
	LocalVector<RendererSceneRenderRD::NextGICardCapture> batch;
	uint32_t capture_texels = 0;
	for (uint32_t i = 0; i < accepted_count; i++) {
		const PendingCard &item = pending[accepted[i]];
		const NextGICardDesc &desc = card_descs[item.card];
		RendererSceneRenderRD::NextGICardCapture capture_card;
		capture_card.instance = item.instance;
		capture_card.cam_transform = item.instance_transform * desc.get_transform();
		const double z_near = MIN(0.0001, double(desc.depth_range) * 0.01);
		capture_card.projection.set_orthogonal(-desc.half_u, desc.half_u, -desc.half_v, desc.half_v, z_near, MAX(double(desc.depth_range), z_near * 2.0));
		const NextGICard &card = cards[item.card];
		capture_card.rect = Rect2i(int(card.atlas_rect[0]), int(card.atlas_rect[1]), int(card.atlas_rect[2]), int(card.atlas_rect[3]));
		batch.push_back(capture_card);
		capture_texels += item.texels;
	}
	stats.capture_texels = capture_texels;
	stats.capture_draw_lists = 0;
	stats.capture_cpu_ms = 0.0f;
	if (!batch.is_empty()) {
		RendererSceneRenderRD *scene_render = RendererSceneRenderRD::get_singleton();
		const uint64_t ticks = OS::get_singleton() != nullptr ? OS::get_singleton()->get_ticks_usec() : 0;
		const bool capturing_timestamps = RSG::utilities->capturing_timestamps;
		RSG::utilities->capturing_timestamps = false;
		stats.capture_draw_lists = scene_render->_render_nextgi_card_batch(batch.ptr(), batch.size(), atlas_fb);
		RSG::utilities->capturing_timestamps = capturing_timestamps;
		if (OS::get_singleton() != nullptr && ticks != 0) {
			stats.capture_cpu_ms = float(OS::get_singleton()->get_ticks_usec() - ticks) / 1000.0f;
		}
		for (uint32_t i = 0; i < accepted_count; i++) {
			const PendingCard &item = pending[accepted[i]];
			card_capture_counts[item.card]++;
			stats.capture_count++;
			stats.max_captures_per_card = MAX(stats.max_captures_per_card, card_capture_counts[item.card]);
			CardSetState &state = card_set_states[item.set_index];
			if (card_capture_counts[item.card] == 1) {
				stats.captured_card_count++;
				if (state.is_stage2) {
					stats.stage2_captured_card_count++;
				}
			}
			state.captured++;
			if (state.captured >= card_sets[item.set_index].card_count) {
				if (state.is_stage2) {
					_release_stage2_proxy_instances(state);
				}
				if (!state.released) {
					mesh_storage->mesh_nextgi_release_cpu_geometry(item.mesh);
					state.released = true;
				}
			}
		}
		stats.capture_frames++;
	}
	if (gpu_dirty) {
		_upload_gpu_data();
	}
	if (dump_state == DUMP_WAITING && stats.card_count > 0 && stats.captured_card_count == stats.card_count) {
		_request_dump();
	}
}

void NextGISRC::_request_dump() {
	dump_state = DUMP_REQUESTED;
	dump_pending = 0;
	RD *rd = RD::get_singleton();
	for (int i = 0; i < ATLAS_TARGET_MAX; i++) {
		if (rd->texture_get_data_async(atlas[i], 0, callable_mp_static(&NextGISRC::_dump_data_received).bind(i)) == OK) {
			dump_pending++;
		}
	}
	if (dump_pending == 0) {
		dump_state = DUMP_DONE;
	}
}

void NextGISRC::_dump_data_received(const Vector<uint8_t> &p_data, int p_target) {
	// The download may finish after the SRC is gone.
	if (singleton != nullptr) {
		singleton->_on_dump_data(p_data, p_target);
	}
}

void NextGISRC::_on_dump_data(const Vector<uint8_t> &p_data, int p_target) {
	ERR_FAIL_INDEX(p_target, ATLAS_TARGET_MAX);
	if (dump_pending > 0) {
		dump_pending--;
	}
	if (dump_pending == 0) {
		dump_state = DUMP_DONE;
	}

	static const Image::Format formats[ATLAS_TARGET_MAX] = {
		Image::FORMAT_RGBA8,
		Image::FORMAT_RGBA8,
		Image::FORMAT_RGBA8,
		Image::FORMAT_RGBAH,
		Image::FORMAT_RF,
	};
	const int width = int(atlas_width);
	const int height = int(atlas_height);
	ERR_FAIL_COND_MSG(p_data.size() != Image::get_image_data_size(width, height, formats[p_target], false), vformat("Unexpected NextGI SRC %s atlas download size %d.", _nextgi_src_target_names[p_target], p_data.size()));

	const String path = vformat("user://nextgi_atlas_%s.exr", _nextgi_src_target_names[p_target]);
	const Ref<Image> image = Image::create_from_data(width, height, false, formats[p_target], p_data);
	const Error err = image.is_valid() ? image->save_exr(path) : ERR_CANT_CREATE;
	if (err == OK) {
		print_line(vformat("NextGI SRC: saved %s.", path));
	} else {
		ERR_PRINT(vformat("Could not save the NextGI SRC atlas dump %s (error %d).", path, int(err)));
	}

	if (p_target != ATLAS_DEPTH) {
		return;
	}
	const float *depth = reinterpret_cast<const float *>(p_data.ptr());
	card_coverage.resize(cards.size());
	float coverage_min = 1.0f;
	for (uint32_t i = 0; i < cards.size(); i++) {
		const Rect2i rect(int(cards[i].atlas_rect[0]), int(cards[i].atlas_rect[1]), int(cards[i].atlas_rect[2]), int(cards[i].atlas_rect[3]));
		card_coverage[i] = nextgi_src_card_coverage(depth, width, height, rect);
		coverage_min = MIN(coverage_min, card_coverage[i]);
	}
	for (uint32_t s = 0; s < card_sets.size(); s++) {
		String list;
		for (uint32_t i = card_sets[s].first_card; i < card_sets[s].first_card + card_sets[s].card_count; i++) {
			list += (list.is_empty() ? "" : " ") + String::num(card_coverage[i], 3);
		}
		print_line(vformat("NextGI SRC: card set %d coverage: %s.", s, list));
	}
	print_line(vformat("NextGI SRC: %d cards in %d card sets, minimum coverage %.3f.", cards.size(), card_sets.size(), coverage_min));
}

void NextGISRC::invalidate_captures(uint32_t p_card_set) {
	if (p_card_set >= card_sets.size()) {
		return;
	}
	const NextGICardSet &set = card_sets[p_card_set];
	CardSetState &state = card_set_states[p_card_set];
	for (uint32_t i = 0; i < set.card_count; i++) {
		const uint32_t card = set.first_card + i;
		if (card < card_capture_counts.size() && card_capture_counts[card] > 0) {
			if (stats.captured_card_count > 0) {
				stats.captured_card_count--;
			}
			if (state.is_stage2 && stats.stage2_captured_card_count > 0) {
				stats.stage2_captured_card_count--;
			}
			card_capture_counts[card] = 0;
		}
	}
	if (state.is_stage2) {
		_release_stage2_proxy_instances(state);
	}
	state.captured = 0;
	state.released = false;
	state.capture_generation++;
}

void NextGISRC::fill_info(Dictionary &r_info) const {
	r_info["src_emissive_below_card_res"] = int64_t(stats.emissive_below_card_res);
	r_info["src_card_set_count"] = int64_t(stats.card_set_count);
	r_info["src_card_count"] = int64_t(stats.card_count);
	r_info["src_captured_card_count"] = int64_t(stats.captured_card_count);
	r_info["src_stage2_cards_captured"] = int64_t(stats.stage2_captured_card_count);
	r_info["src_capture_count"] = int64_t(stats.capture_count);
	r_info["src_max_captures_per_card"] = int64_t(stats.max_captures_per_card);
	r_info["src_capture_frames"] = int64_t(stats.capture_frames);
	r_info["src_shadow_batch_refusals"] = int64_t(stats.shadow_batch_refusals);
	r_info["src_failed_mesh_count"] = int64_t(stats.failed_mesh_count);
	r_info["src_atlas_memory"] = int64_t(atlas_memory);
	r_info["src_capture_texels"] = int64_t(stats.capture_texels);
	r_info["src_capture_draw_lists"] = int64_t(stats.capture_draw_lists);
	r_info["capture_cpu_ms"] = stats.capture_cpu_ms;
	r_info["src_material_captures"] = int64_t(stats.material_capture_count);
	r_info["src_atlas_used_texels"] = int64_t(packer.get_used_texels());
	r_info["src_dump_done"] = dump_state == DUMP_DONE;

	PackedInt32Array set_card_counts;
	for (const NextGICardSet &set : card_sets) {
		set_card_counts.push_back(int32_t(set.card_count));
	}
	r_info["src_card_set_card_counts"] = set_card_counts;
	PackedInt32Array card_sizes;
	for (const NextGICard &card : cards) {
		card_sizes.push_back(int32_t(card.atlas_rect[2]));
		card_sizes.push_back(int32_t(card.atlas_rect[3]));
	}
	r_info["src_card_sizes"] = card_sizes; // w, h per card.
	PackedFloat32Array coverage;
	for (float value : card_coverage) {
		coverage.push_back(value);
	}
	r_info["src_card_coverage"] = coverage; // Empty until the debug dump's depth download.
}

NextGISRC::NextGISRC() {
	if (singleton == nullptr) {
		singleton = this;
	}
}

NextGISRC::~NextGISRC() {
	if (singleton == this) {
		singleton = nullptr;
	}
}

} // namespace RendererRD

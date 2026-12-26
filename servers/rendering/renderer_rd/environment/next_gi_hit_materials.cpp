/**************************************************************************/
/*  next_gi_hit_materials.cpp                                             */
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

#include "next_gi_hit_materials.h"

#include "core/config/project_settings.h"
#include "core/math/math_funcs.h"
#include "core/os/os.h"
#include "core/templates/hash_set.h"
#include "core/templates/hashfuncs.h"
#include "servers/rendering/renderer_geometry_instance.h"
#include "servers/rendering/renderer_rd/environment/next_gi_rt_scene.h"
#include "servers/rendering/renderer_rd/environment/next_gi_src.h"
#include "servers/rendering/renderer_rd/forward_clustered/scene_shader_forward_clustered.h"
#include "servers/rendering/renderer_rd/shaders/environment/nextgi_hit_base.glsl.gen.h"
// GodotNext: nextgi_hit_lighting (#129)
#include "servers/rendering/renderer_rd/shaders/environment/nextgi_hit_lighting.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/environment/nextgi_hit_material.glsl.gen.h"
// GodotNext: nextgi_world_cache (#294)
#include "servers/rendering/renderer_rd/shaders/environment/nextgi_world_cache_trace.glsl.gen.h"
// GodotNext: path_tracer (#167)
#include "servers/rendering/renderer_rd/shaders/environment/path_tracer_hit.glsl.gen.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/mesh_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/texture_storage.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_device_rt_pipeline.h"
#include "servers/rendering/rendering_server_enums.h"

namespace RendererRD {

/* Device-free helpers. */

NextGIHitMode nextgi_hit_mode_from_setting(int p_setting) {
	return (p_setting > NEXTGI_HIT_MODE_FULL && p_setting < NEXTGI_HIT_MODE_MAX) ? NextGIHitMode(p_setting) : NEXTGI_HIT_MODE_FULL;
}

const char *nextgi_hit_mode_name(NextGIHitMode p_mode) {
	switch (p_mode) {
		case NEXTGI_HIT_MODE_FULL:
			return "FULL";
		case NEXTGI_HIT_MODE_SIMPLIFIED_MATERIAL:
			return "SIMPLIFIED_MATERIAL";
		case NEXTGI_HIT_MODE_INLINE:
			return "INLINE";
		case NEXTGI_HIT_MODE_MAX:
			break;
	}
	return "UNKNOWN";
}

uint32_t nextgi_hit_mode_consumers(uint32_t p_consumers, NextGIHitMode p_mode) {
	switch (p_mode) {
		case NEXTGI_HIT_MODE_SIMPLIFIED_MATERIAL:
			return p_consumers & NEXTGI_HIT_SIMPLIFIED_CONSUMERS;
		case NEXTGI_HIT_MODE_INLINE:
			return 0;
		case NEXTGI_HIT_MODE_FULL:
		case NEXTGI_HIT_MODE_MAX:
			break;
	}
	return p_consumers;
}

bool nextgi_hit_geometry_uses_material(bool p_material_groups, bool p_has_stream, uint32_t p_attribute_chunk, uint32_t p_arena_chunk, uint32_t p_bound_chunks) {
	return p_material_groups && nextgi_hit_can_request_stream(p_has_stream, p_arena_chunk, p_bound_chunks) && p_attribute_chunk < p_bound_chunks;
}

NextGIHitAvailability nextgi_hit_setting_availability(uint32_t p_consumers, NextGIHitMode p_mode) {
	if (p_consumers == 0) {
		return NEXTGI_HIT_NO_CONSUMER;
	}
	if (nextgi_hit_mode_consumers(p_consumers, p_mode) == 0) {
		return p_mode == NEXTGI_HIT_MODE_INLINE ? NEXTGI_HIT_HWRT_MODE_INLINE : NEXTGI_HIT_HWRT_MODE_SIMPLIFIED_MATERIAL;
	}
	return NEXTGI_HIT_AVAILABLE;
}

NextGIHitAvailability nextgi_hit_consumer_availability(uint32_t p_consumer, uint32_t p_consumers, NextGIHitMode p_mode, NextGIHitAvailability p_last_frame, NextGIHitAvailability p_on_its_own) {
	const NextGIHitAvailability settings = nextgi_hit_setting_availability(p_consumer, p_mode);
	if (settings != NEXTGI_HIT_AVAILABLE) {
		return settings;
	}
	return (p_consumers & p_consumer) == p_consumer ? p_last_frame : p_on_its_own;
}

NextGIHitAvailability nextgi_hit_availability(uint32_t p_consumers, bool p_hwrt_tier, bool p_raytracing_pipeline, bool p_pipeline_library, bool p_bindless, bool p_init_failed, NextGIHitMode p_mode, bool p_releasing) {
	const NextGIHitAvailability settings = nextgi_hit_setting_availability(p_consumers, p_mode);
	if (settings != NEXTGI_HIT_AVAILABLE) {
		return settings;
	}
	if (!p_hwrt_tier) {
		return NEXTGI_HIT_NOT_HWRT;
	}
	if (!p_raytracing_pipeline) {
		return NEXTGI_HIT_NO_RAYTRACING_PIPELINE;
	}
	if (!p_pipeline_library) {
		return NEXTGI_HIT_NO_PIPELINE_LIBRARY;
	}
	if (!p_bindless) {
		return NEXTGI_HIT_NO_BINDLESS;
	}
	if (p_init_failed) {
		return NEXTGI_HIT_INIT_FAILED;
	}
	if (p_releasing) {
		return NEXTGI_HIT_RELEASING;
	}
	return NEXTGI_HIT_AVAILABLE;
}

const char *nextgi_hit_availability_name(NextGIHitAvailability p_availability) {
	switch (p_availability) {
		case NEXTGI_HIT_AVAILABLE:
			return "AVAILABLE";
		case NEXTGI_HIT_NO_CONSUMER:
			return "NO_CONSUMER";
		case NEXTGI_HIT_NOT_HWRT:
			return "NOT_HWRT";
		case NEXTGI_HIT_NO_RAYTRACING_PIPELINE:
			return "NO_RAYTRACING_PIPELINE";
		case NEXTGI_HIT_NO_PIPELINE_LIBRARY:
			return "NO_PIPELINE_LIBRARY";
		case NEXTGI_HIT_NO_BINDLESS:
			return "NO_BINDLESS";
		case NEXTGI_HIT_INIT_FAILED:
			return "INIT_FAILED";
		case NEXTGI_HIT_HWRT_MODE_INLINE:
			return "HWRT_MODE_INLINE";
		case NEXTGI_HIT_HWRT_MODE_SIMPLIFIED_MATERIAL:
			return "HWRT_MODE_SIMPLIFIED_MATERIAL";
		case NEXTGI_HIT_RELEASING:
			return "RELEASING";
		case NEXTGI_HIT_AVAILABILITY_MAX:
			break;
	}
	return "UNKNOWN";
}

int16_t nextgi_hit_snorm16(float p_value) {
	const float clamped = CLAMP(p_value, -1.0f, 1.0f);
	return int16_t(Math::round(clamped * 32767.0f));
}

float nextgi_hit_snorm16_to_float(int16_t p_value) {
	// As unpackSnorm2x16: -32768 clamps to -1.
	return MAX(float(p_value) / 32767.0f, -1.0f);
}

int16_t nextgi_hit_unorm16_to_snorm16(uint16_t p_value) {
	return nextgi_hit_snorm16(float(p_value) / 65535.0f * 2.0f - 1.0f);
}

Vector3 nextgi_hit_oct_decode(const Vector2 &p_oct) {
	Vector3 v(p_oct.x, p_oct.y, 1.0f - Math::abs(p_oct.x) - Math::abs(p_oct.y));
	const float t = MAX(-v.z, 0.0f);
	v.x += t * (v.x > 0.0f ? -1.0f : (v.x < 0.0f ? 1.0f : 0.0f));
	v.y += t * (v.y > 0.0f ? -1.0f : (v.y < 0.0f ? 1.0f : 0.0f));
	return v.normalized();
}

// The tangent's y keeps its sign through the snorm16 conversion: 0 would lose the binormal sign.
static int16_t _nextgi_hit_signed_tangent_y(float p_value) {
	int16_t y = nextgi_hit_snorm16(p_value);
	if (y == 0) {
		y = p_value < 0.0f ? -1 : 1;
	}
	return y;
}

uint16_t nextgi_hit_pack_uv(float p_value, float p_min, float p_extent) {
	if (!(p_extent > 0.0f)) {
		return 0;
	}
	const float unit = CLAMP((p_value - p_min) / p_extent, 0.0f, 1.0f);
	return uint16_t(Math::round(unit * 65535.0f));
}

float nextgi_hit_unpack_uv(uint16_t p_value, float p_min, float p_extent) {
	return p_min + float(p_value) / 65535.0f * p_extent;
}

Vector2 nextgi_hit_unpack_uv0(const NextGIHitStreamHeader &p_header, const NextGIHitAttributes &p_vertex) {
	return Vector2(nextgi_hit_unpack_uv(p_vertex.uv[0], p_header.uv_min[0], p_header.uv_extent[0]), nextgi_hit_unpack_uv(p_vertex.uv[1], p_header.uv_min[1], p_header.uv_extent[1]));
}

Vector2 nextgi_hit_unpack_uv1(const NextGIHitStreamHeader &p_header, const NextGIHitAttributes &p_vertex) {
	return Vector2(nextgi_hit_unpack_uv(p_vertex.uv2[0], p_header.uv2_min[0], p_header.uv2_extent[0]), nextgi_hit_unpack_uv(p_vertex.uv2[1], p_header.uv2_min[1], p_header.uv2_extent[1]));
}

void nextgi_hit_pack_vertex(const NextGIHitStreamHeader &p_header, const Vector3 &p_normal, const Vector3 &p_tangent, float p_binormal_sign, const Vector2 &p_uv, const Vector2 &p_uv2, const Color &p_color, NextGIHitAttributes &r_vertex) {
	// Godot's octahedral encodings ([0, 1]), as the uncompressed vertex buffer stores them, mapped to [-1, 1].
	const Vector3 normal = p_normal.length_squared() > 0.0f ? p_normal.normalized() : Vector3(0, 0, 1);
	const Vector2 n = normal.octahedron_encode();
	r_vertex.normal[0] = nextgi_hit_snorm16(n.x * 2.0f - 1.0f);
	r_vertex.normal[1] = nextgi_hit_snorm16(n.y * 2.0f - 1.0f);
	const Vector3 tangent = p_tangent.length_squared() > 0.0f ? p_tangent.normalized() : Vector3(1, 0, 0);
	const Vector2 t = tangent.octahedron_tangent_encode(p_binormal_sign);
	r_vertex.tangent[0] = nextgi_hit_snorm16(t.x * 2.0f - 1.0f);
	r_vertex.tangent[1] = _nextgi_hit_signed_tangent_y(t.y * 2.0f - 1.0f);
	r_vertex.uv[0] = nextgi_hit_pack_uv(p_uv.x, p_header.uv_min[0], p_header.uv_extent[0]);
	r_vertex.uv[1] = nextgi_hit_pack_uv(p_uv.y, p_header.uv_min[1], p_header.uv_extent[1]);
	r_vertex.uv2[0] = nextgi_hit_pack_uv(p_uv2.x, p_header.uv2_min[0], p_header.uv2_extent[0]);
	r_vertex.uv2[1] = nextgi_hit_pack_uv(p_uv2.y, p_header.uv2_min[1], p_header.uv2_extent[1]);
	r_vertex.color[0] = uint8_t(Math::round(CLAMP(p_color.r, 0.0f, 1.0f) * 255.0f));
	r_vertex.color[1] = uint8_t(Math::round(CLAMP(p_color.g, 0.0f, 1.0f) * 255.0f));
	r_vertex.color[2] = uint8_t(Math::round(CLAMP(p_color.b, 0.0f, 1.0f) * 255.0f));
	r_vertex.color[3] = uint8_t(Math::round(CLAMP(p_color.a, 0.0f, 1.0f) * 255.0f));
}

void nextgi_hit_unpack_tbn(const NextGIHitAttributes &p_vertex, Vector3 &r_normal, Vector3 &r_tangent, float &r_binormal_sign) {
	r_normal = nextgi_hit_oct_decode(Vector2(nextgi_hit_snorm16_to_float(p_vertex.normal[0]), nextgi_hit_snorm16_to_float(p_vertex.normal[1])));
	const float ty = nextgi_hit_snorm16_to_float(p_vertex.tangent[1]);
	r_tangent = nextgi_hit_oct_decode(Vector2(nextgi_hit_snorm16_to_float(p_vertex.tangent[0]), Math::abs(ty) * 2.0f - 1.0f));
	r_binormal_sign = ty < 0.0f ? -1.0f : 1.0f;
}

bool nextgi_hit_pack_arrays(const Array &p_arrays, uint32_t p_vertex_count, Vector<uint8_t> &r_stream) {
	r_stream.clear();
	if (p_arrays.size() != RSE::ARRAY_MAX || p_vertex_count == 0) {
		return false;
	}
	const Vector<Vector3> normals = p_arrays[RSE::ARRAY_NORMAL];
	const Vector<float> tangents = p_arrays[RSE::ARRAY_TANGENT];
	const Vector<Vector2> uvs = p_arrays[RSE::ARRAY_TEX_UV];
	const Vector<Vector2> uv2s = p_arrays[RSE::ARRAY_TEX_UV2];
	const Vector<Color> colors = p_arrays[RSE::ARRAY_COLOR];
	if ((!normals.is_empty() && uint32_t(normals.size()) != p_vertex_count) || (!tangents.is_empty() && uint32_t(tangents.size()) != p_vertex_count * 4) || (!uvs.is_empty() && uint32_t(uvs.size()) != p_vertex_count) || (!uv2s.is_empty() && uint32_t(uv2s.size()) != p_vertex_count) || (!colors.is_empty() && uint32_t(colors.size()) != p_vertex_count)) {
		return false;
	}
	NextGIHitStreamHeader header;
	auto range = [](const Vector<Vector2> &p_uvs, float *r_min, float *r_extent) {
		if (p_uvs.is_empty()) {
			return;
		}
		Vector2 lo = p_uvs[0];
		Vector2 hi = p_uvs[0];
		for (const Vector2 &uv : p_uvs) {
			lo = lo.min(uv);
			hi = hi.max(uv);
		}
		r_min[0] = lo.x;
		r_min[1] = lo.y;
		r_extent[0] = hi.x - lo.x;
		r_extent[1] = hi.y - lo.y;
	};
	range(uvs, header.uv_min, header.uv_extent);
	range(uv2s, header.uv2_min, header.uv2_extent);
	r_stream.resize(nextgi_hit_stream_size(p_vertex_count));
	memcpy(r_stream.ptrw(), &header, sizeof(header));
	NextGIHitAttributes *out = reinterpret_cast<NextGIHitAttributes *>(r_stream.ptrw() + NEXTGI_HIT_ATTRIBUTE_HEADER);
	for (uint32_t i = 0; i < p_vertex_count; i++) {
		const Vector3 normal = normals.is_empty() ? Vector3(0, 0, 1) : normals[i];
		const Vector3 tangent = tangents.is_empty() ? Vector3(1, 0, 0) : Vector3(tangents[i * 4 + 0], tangents[i * 4 + 1], tangents[i * 4 + 2]);
		const float sign = tangents.is_empty() ? 1.0f : (tangents[i * 4 + 3] < 0.0f ? -1.0f : 1.0f);
		nextgi_hit_pack_vertex(header, normal, tangent, sign, uvs.is_empty() ? Vector2() : uvs[i], uv2s.is_empty() ? Vector2() : uv2s[i], colors.is_empty() ? Color(1, 1, 1, 1) : colors[i], out[i]);
	}
	return true;
}

// GodotNext: nextgi_nextgeo_alpha_shadows (#303).
bool nextgi_hit_pack_proxy_uvs(const float *p_uvs, uint32_t p_vertex_count, const float *p_positions, const uint32_t *p_indices, uint32_t p_index_count, Vector<uint8_t> &r_stream) {
	r_stream.clear();
	if (p_uvs == nullptr || p_vertex_count == 0 || p_vertex_count > (UINT32_MAX - NEXTGI_HIT_ATTRIBUTE_HEADER) / sizeof(NextGIHitAttributes)) {
		return false;
	}
	NextGIHitStreamHeader header;
	auto uv_at = [p_uvs](uint32_t p_index) {
		return Vector2(p_uvs[uint64_t(p_index) * 2u], p_uvs[uint64_t(p_index) * 2u + 1u]);
	};
	Vector2 lo = uv_at(0);
	Vector2 hi = lo;
	for (uint32_t i = 0; i < p_vertex_count; i++) {
		const Vector2 uv = uv_at(i);
		if (!uv.is_finite()) {
			return false;
		}
		lo = lo.min(uv);
		hi = hi.max(uv);
	}
	header.uv_min[0] = lo.x;
	header.uv_min[1] = lo.y;
	header.uv_extent[0] = hi.x - lo.x;
	header.uv_extent[1] = hi.y - lo.y;

	struct VertexFrame {
		Vector3 normal;
		Vector3 tangent;
		Vector3 bitangent;
	};
	LocalVector<VertexFrame> frames;
	if (p_positions != nullptr && p_indices != nullptr && p_index_count >= 3u) {
		frames.resize_initialized(p_vertex_count);
		const uint32_t tri_count = p_index_count / 3u;
		for (uint32_t t = 0; t < tri_count; t++) {
			const uint32_t ia = p_indices[uint64_t(t) * 3u + 0];
			const uint32_t ib = p_indices[uint64_t(t) * 3u + 1];
			const uint32_t ic = p_indices[uint64_t(t) * 3u + 2];
			if (ia >= p_vertex_count || ib >= p_vertex_count || ic >= p_vertex_count) {
				continue;
			}
			const Vector3 a(p_positions[uint64_t(ia) * 3u + 0], p_positions[uint64_t(ia) * 3u + 1], p_positions[uint64_t(ia) * 3u + 2]);
			const Vector3 b(p_positions[uint64_t(ib) * 3u + 0], p_positions[uint64_t(ib) * 3u + 1], p_positions[uint64_t(ib) * 3u + 2]);
			const Vector3 c(p_positions[uint64_t(ic) * 3u + 0], p_positions[uint64_t(ic) * 3u + 1], p_positions[uint64_t(ic) * 3u + 2]);
			// Godot front faces wind clockwise: (c - a) x (b - a) points outward.
			const Vector3 fn = (c - a).cross(b - a);
			frames[ia].normal += fn;
			frames[ib].normal += fn;
			frames[ic].normal += fn;
			// Recover the UV frame for normal-mapped material hits. Accumulate
			// area-weighted derivatives so mirrored charts retain their handedness.
			const Vector2 ab = uv_at(ib) - uv_at(ia);
			const Vector2 ac = uv_at(ic) - uv_at(ia);
			const real_t determinant = ab.cross(ac);
			if (Math::abs(determinant) > 1e-12f) {
				const real_t weight = fn.length() / determinant;
				const Vector3 tangent = ((b - a) * ac.y - (c - a) * ab.y) * weight;
				const Vector3 bitangent = ((c - a) * ab.x - (b - a) * ac.x) * weight;
				for (uint32_t vertex : { ia, ib, ic }) {
					frames[vertex].tangent += tangent;
					frames[vertex].bitangent += bitangent;
				}
			}
		}
	}

	r_stream.resize(nextgi_hit_stream_size(p_vertex_count));
	memcpy(r_stream.ptrw(), &header, sizeof(header));
	NextGIHitAttributes *out = reinterpret_cast<NextGIHitAttributes *>(r_stream.ptrw() + NEXTGI_HIT_ATTRIBUTE_HEADER);
	for (uint32_t i = 0; i < p_vertex_count; i++) {
		Vector3 normal(0, 0, 1);
		Vector3 tangent(1, 0, 0);
		float sign = 1.0f;
		if (!frames.is_empty() && frames[i].normal.length_squared() > 1e-12f) {
			const VertexFrame &frame = frames[i];
			normal = frame.normal.normalized();
			tangent = frame.tangent - normal * normal.dot(frame.tangent);
			if (tangent.length_squared() > 1e-12f) {
				sign = normal.cross(tangent).dot(frame.bitangent) < 0.0f ? -1.0f : 1.0f;
			} else {
				tangent = normal.get_any_perpendicular();
			}
		}
		nextgi_hit_pack_vertex(header, normal, tangent, sign, uv_at(i), Vector2(), Color(1, 1, 1, 1), out[i]);
	}
	return true;
}

NextGIHitSourceLayout nextgi_hit_source_layout(uint64_t p_format, uint32_t p_vertex_count) {
	NextGIHitSourceLayout layout;
	if ((p_format & RSE::ARRAY_FLAG_COMPRESS_ATTRIBUTES) || (p_format & RSE::ARRAY_FLAG_USE_2D_VERTICES) || !(p_format & RSE::ARRAY_FORMAT_VERTEX)) {
		return layout;
	}
	layout.valid = true;
	// As RenderingServer::mesh_surface_make_offsets_from_format(): float positions, then the normal block.
	layout.normal_block_offset = p_vertex_count * uint32_t(sizeof(float) * 3);
	if (p_format & RSE::ARRAY_FORMAT_NORMAL) {
		layout.normal_offset = int32_t(layout.normal_stride);
		layout.normal_stride += 4;
	}
	if (p_format & RSE::ARRAY_FORMAT_TANGENT) {
		layout.tangent_offset = int32_t(layout.normal_stride);
		layout.normal_stride += 4;
	}
	if (p_format & RSE::ARRAY_FORMAT_COLOR) {
		layout.color_offset = int32_t(layout.attribute_stride);
		layout.attribute_stride += 4;
	}
	if (p_format & RSE::ARRAY_FORMAT_TEX_UV) {
		layout.uv_offset = int32_t(layout.attribute_stride);
		layout.attribute_stride += 8;
	}
	if (p_format & RSE::ARRAY_FORMAT_TEX_UV2) {
		layout.uv2_offset = int32_t(layout.attribute_stride);
		layout.attribute_stride += 8;
	}
	for (int i = 0; i < RSE::ARRAY_CUSTOM_COUNT; i++) {
		if (!(p_format & (1ULL << (RSE::ARRAY_CUSTOM0 + i)))) {
			continue;
		}
		const uint64_t custom = (p_format >> (RSE::ARRAY_FORMAT_CUSTOM_BASE + RSE::ARRAY_FORMAT_CUSTOM_BITS * i)) & RSE::ARRAY_FORMAT_CUSTOM_MASK;
		switch (custom) {
			case RSE::ARRAY_CUSTOM_RGBA_HALF:
			case RSE::ARRAY_CUSTOM_RG_FLOAT:
				layout.attribute_stride += 8;
				break;
			case RSE::ARRAY_CUSTOM_RGB_FLOAT:
				layout.attribute_stride += 12;
				break;
			case RSE::ARRAY_CUSTOM_RGBA_FLOAT:
				layout.attribute_stride += 16;
				break;
			default:
				layout.attribute_stride += 4;
				break;
		}
	}
	return layout;
}

// Whether [p_start, p_start + p_size) lies inside the update [p_offset, p_offset + p_count).
static _FORCE_INLINE_ bool _nextgi_hit_covered(uint64_t p_start, uint32_t p_size, uint64_t p_offset, uint32_t p_count) {
	return p_start >= p_offset && p_start + p_size <= p_offset + p_count;
}

// Requantizes one UV set of every vertex to a range that also holds p_new_min and p_new_max.
static void _nextgi_hit_widen_uv_range(uint8_t *r_stream, uint32_t p_vertex_count, int p_set, int p_axis, float p_new_min, float p_new_max) {
	NextGIHitStreamHeader &header = *reinterpret_cast<NextGIHitStreamHeader *>(r_stream);
	NextGIHitAttributes *vertices = reinterpret_cast<NextGIHitAttributes *>(r_stream + NEXTGI_HIT_ATTRIBUTE_HEADER);
	float &min = p_set == 0 ? header.uv_min[p_axis] : header.uv2_min[p_axis];
	float &extent = p_set == 0 ? header.uv_extent[p_axis] : header.uv2_extent[p_axis];
	const float old_min = min;
	const float old_extent = extent;
	const float new_min = MIN(old_min, p_new_min);
	const float new_extent = MAX(old_min + old_extent, p_new_max) - new_min;
	for (uint32_t v = 0; v < p_vertex_count; v++) {
		uint16_t &value = p_set == 0 ? vertices[v].uv[p_axis] : vertices[v].uv2[p_axis];
		value = nextgi_hit_pack_uv(nextgi_hit_unpack_uv(value, old_min, old_extent), new_min, new_extent);
	}
	min = new_min;
	extent = new_extent;
}

bool nextgi_hit_patch_stream(const NextGIHitSourceLayout &p_layout, uint32_t p_vertex_count, bool p_attribute_region, uint32_t p_offset, const uint8_t *p_data, uint32_t p_size, uint8_t *r_stream, uint32_t &r_byte_begin, uint32_t &r_byte_end) {
	if (!p_layout.valid || p_data == nullptr || p_size == 0 || r_stream == nullptr || p_vertex_count == 0) {
		return false;
	}
	const uint32_t stride = p_attribute_region ? p_layout.attribute_stride : p_layout.normal_stride;
	if (stride == 0) {
		return false;
	}
	const uint64_t block = p_attribute_region ? 0 : p_layout.normal_block_offset;
	const uint64_t region_end = uint64_t(p_offset) + p_size;
	if (region_end <= block) {
		return false; // Positions only.
	}
	const uint64_t start = MAX(uint64_t(p_offset), block) - block;
	const uint32_t first = uint32_t(MIN(start / stride, uint64_t(p_vertex_count)));
	const uint32_t last = uint32_t(MIN((region_end - block - 1) / stride, uint64_t(p_vertex_count) - 1));
	auto read_u16 = [&](uint64_t p_at) {
		uint16_t value;
		memcpy(&value, p_data + (p_at - p_offset), sizeof(uint16_t));
		return value;
	};
	auto read_f32 = [&](uint64_t p_at) {
		float value;
		memcpy(&value, p_data + (p_at - p_offset), sizeof(float));
		return value;
	};
	const NextGIHitStreamHeader &header = *reinterpret_cast<const NextGIHitStreamHeader *>(r_stream);
	NextGIHitAttributes *vertices = reinterpret_cast<NextGIHitAttributes *>(r_stream + NEXTGI_HIT_ATTRIBUTE_HEADER);

	// A UV the update brings outside its set's range widens the range first (every vertex of that set).
	bool widened = false;
	if (p_attribute_region) {
		for (int set = 0; set < 2; set++) {
			const int32_t offset = set == 0 ? p_layout.uv_offset : p_layout.uv2_offset;
			if (offset < 0) {
				continue;
			}
			for (int axis = 0; axis < 2; axis++) {
				float lo = 0.0f;
				float hi = 0.0f;
				bool any = false;
				for (uint32_t v = first; v <= last && v < p_vertex_count; v++) {
					const uint64_t at = uint64_t(v) * stride + offset + axis * 4;
					if (_nextgi_hit_covered(at, 4, p_offset, p_size)) {
						const float value = read_f32(at);
						lo = any ? MIN(lo, value) : value;
						hi = any ? MAX(hi, value) : value;
						any = true;
					}
				}
				const float min = set == 0 ? header.uv_min[axis] : header.uv2_min[axis];
				const float extent = set == 0 ? header.uv_extent[axis] : header.uv2_extent[axis];
				if (any && (lo < min || hi > min + extent)) {
					_nextgi_hit_widen_uv_range(r_stream, p_vertex_count, set, axis, lo, hi);
					widened = true;
				}
			}
		}
	}

	bool changed = false;
	uint32_t changed_first = UINT32_MAX;
	uint32_t changed_last = 0;
	for (uint32_t v = first; v <= last && v < p_vertex_count; v++) {
		NextGIHitAttributes &out = vertices[v];
		const uint64_t element = block + uint64_t(v) * stride;
		bool vertex_changed = false;
		// One source component at a time: the stream's components map one to one.
		if (!p_attribute_region) {
			if (p_layout.normal_offset >= 0) {
				for (int c = 0; c < 2; c++) {
					const uint64_t at = element + p_layout.normal_offset + c * 2;
					if (_nextgi_hit_covered(at, 2, p_offset, p_size)) {
						out.normal[c] = nextgi_hit_unorm16_to_snorm16(read_u16(at));
						vertex_changed = true;
					}
				}
			}
			if (p_layout.tangent_offset >= 0) {
				for (int c = 0; c < 2; c++) {
					const uint64_t at = element + p_layout.tangent_offset + c * 2;
					if (_nextgi_hit_covered(at, 2, p_offset, p_size)) {
						const uint16_t value = read_u16(at);
						out.tangent[c] = c == 1 ? _nextgi_hit_signed_tangent_y(float(value) / 65535.0f * 2.0f - 1.0f) : nextgi_hit_unorm16_to_snorm16(value);
						vertex_changed = true;
					}
				}
			}
		} else {
			if (p_layout.color_offset >= 0) {
				for (int c = 0; c < 4; c++) {
					const uint64_t at = element + p_layout.color_offset + c;
					if (_nextgi_hit_covered(at, 1, p_offset, p_size)) {
						out.color[c] = p_data[at - p_offset];
						vertex_changed = true;
					}
				}
			}
			if (p_layout.uv_offset >= 0) {
				for (int c = 0; c < 2; c++) {
					const uint64_t at = element + p_layout.uv_offset + c * 4;
					if (_nextgi_hit_covered(at, 4, p_offset, p_size)) {
						out.uv[c] = nextgi_hit_pack_uv(read_f32(at), header.uv_min[c], header.uv_extent[c]);
						vertex_changed = true;
					}
				}
			}
			if (p_layout.uv2_offset >= 0) {
				for (int c = 0; c < 2; c++) {
					const uint64_t at = element + p_layout.uv2_offset + c * 4;
					if (_nextgi_hit_covered(at, 4, p_offset, p_size)) {
						out.uv2[c] = nextgi_hit_pack_uv(read_f32(at), header.uv2_min[c], header.uv2_extent[c]);
						vertex_changed = true;
					}
				}
			}
		}
		if (vertex_changed) {
			changed = true;
			changed_first = MIN(changed_first, v);
			changed_last = MAX(changed_last, v);
		}
	}
	if (widened) {
		// The header and every vertex changed.
		r_byte_begin = 0;
		r_byte_end = nextgi_hit_stream_size(p_vertex_count);
		return true;
	}
	if (!changed) {
		return false;
	}
	r_byte_begin = NEXTGI_HIT_ATTRIBUTE_HEADER + changed_first * NEXTGI_HIT_ATTRIBUTE_STRIDE;
	r_byte_end = NEXTGI_HIT_ATTRIBUTE_HEADER + (changed_last + 1) * NEXTGI_HIT_ATTRIBUTE_STRIDE;
	return true;
}

bool nextgi_hit_allocate_surface_stream(const Array &p_arrays, uint32_t p_vertex_count, NextGIArenaAllocator &r_allocator, uint64_t &r_attribute_bytes, uint32_t &r_chunk, uint32_t &r_offset, uint32_t &r_size, Vector<uint8_t> &r_cpu) {
	if (r_chunk != UINT32_MAX || p_vertex_count == 0) {
		return false;
	}
	const uint64_t required_bytes = uint64_t(NEXTGI_HIT_ATTRIBUTE_HEADER) + uint64_t(p_vertex_count) * uint64_t(NEXTGI_HIT_ATTRIBUTE_STRIDE);
	if (required_bytes > uint64_t(r_allocator.get_chunk_size())) {
		return false;
	}
	Vector<uint8_t> stream;
	if (!nextgi_hit_pack_arrays(p_arrays, p_vertex_count, stream)) {
		return false;
	}
	const NextGIArenaAllocator::Allocation allocation = r_allocator.allocate(uint32_t(stream.size()));
	if (!allocation.is_valid()) {
		return false;
	}
	r_chunk = allocation.chunk;
	r_offset = allocation.offset;
	r_size = allocation.size;
	r_cpu = stream;
	r_attribute_bytes += allocation.size;
	return true;
}

void nextgi_hit_free_surface_stream(NextGIArenaAllocator &r_allocator, uint64_t &r_attribute_bytes, uint32_t &r_chunk, uint32_t &r_offset, uint32_t &r_size, Vector<uint8_t> &r_cpu) {
	if (r_chunk == UINT32_MAX) {
		return;
	}
	NextGIArenaAllocator::Allocation allocation;
	allocation.chunk = r_chunk;
	allocation.offset = r_offset;
	allocation.size = r_size;
	r_allocator.free_range(allocation);
	r_attribute_bytes -= MIN(r_attribute_bytes, uint64_t(r_size));
	r_chunk = UINT32_MAX;
	r_offset = 0;
	r_size = 0;
	r_cpu.clear();
}

uint32_t nextgi_hit_pack_r11g11b10(const Color &p_color) {
	auto bits = [](float p_value, uint32_t p_shift) {
		const float clamped = CLAMP(p_value, 0.0f, 65000.0f);
		return uint32_t(Math::make_half_float(clamped) & 0x7FFFu) >> p_shift;
	};
	return bits(p_color.r, 4) | (bits(p_color.g, 4) << 11) | (bits(p_color.b, 5) << 22);
}

Color nextgi_hit_unpack_r11g11b10(uint32_t p_packed) {
	const float r = Math::half_to_float(uint16_t((p_packed & 0x7FFu) << 4));
	const float g = Math::half_to_float(uint16_t(((p_packed >> 11) & 0x7FFu) << 4));
	const float b = Math::half_to_float(uint16_t(((p_packed >> 22) & 0x3FFu) << 5));
	return Color(r, g, b, 1.0f);
}

// GodotNext: nextgi_world_cache (#294, #286).
void nextgi_hit_pack_simplified_surface(const Color &p_albedo_linear, const Color &p_emission_linear, float p_roughness, float p_metallic, float p_specular, uint32_t &r_packed_albedo, uint32_t &r_packed_emission, uint32_t &r_flags) {
	const uint32_t r = uint32_t(Math::round(CLAMP(p_albedo_linear.r, 0.0f, 1.0f) * 255.0f));
	const uint32_t g = uint32_t(Math::round(CLAMP(p_albedo_linear.g, 0.0f, 1.0f) * 255.0f));
	const uint32_t b = uint32_t(Math::round(CLAMP(p_albedo_linear.b, 0.0f, 1.0f) * 255.0f));
	const uint32_t a = uint32_t(Math::round(CLAMP(p_albedo_linear.a, 0.0f, 1.0f) * 255.0f));
	r_packed_albedo = r | (g << 8u) | (b << 16u) | (a << 24u);
	r_packed_emission = nextgi_hit_pack_r11g11b10(p_emission_linear);
	const uint32_t rough = uint32_t(Math::round(CLAMP(p_roughness, 0.0f, 1.0f) * 255.0f));
	const uint32_t metal = uint32_t(Math::round(CLAMP(p_metallic, 0.0f, 1.0f) * 255.0f));
	const uint32_t spec = uint32_t(Math::round(CLAMP(p_specular, 0.0f, 1.0f) * 254.0f));
	r_flags = NEXTGI_HIT_SURFACE_SIMPLIFIED_COLOR | (rough << 8u) | (metal << 16u) | (spec << 24u);
}

void nextgi_hit_unpack_simplified_surface(uint32_t p_packed_albedo, uint32_t p_packed_emission, uint32_t p_flags, Color &r_albedo_linear, Color &r_emission_linear, float &r_roughness, float &r_metallic, float &r_specular) {
	if ((p_flags & NEXTGI_HIT_SURFACE_SIMPLIFIED_COLOR) == 0u) {
		r_albedo_linear = Color(0.5f, 0.5f, 0.5f, 1.0f);
		r_emission_linear = Color(0.0f, 0.0f, 0.0f, 1.0f);
		r_roughness = 1.0f;
		r_metallic = 0.0f;
		r_specular = 0.5f;
		return;
	}
	r_albedo_linear = Color(
			float(p_packed_albedo & 0xFFu) / 255.0f,
			float((p_packed_albedo >> 8u) & 0xFFu) / 255.0f,
			float((p_packed_albedo >> 16u) & 0xFFu) / 255.0f,
			float((p_packed_albedo >> 24u) & 0xFFu) / 255.0f);
	r_emission_linear = nextgi_hit_unpack_r11g11b10(p_packed_emission);
	r_roughness = float((p_flags >> 8u) & 0xFFu) / 255.0f;
	r_metallic = float((p_flags >> 16u) & 0xFFu) / 255.0f;
	r_specular = float(p_flags >> 24u) / 254.0f;
}

const char *nextgi_hit_ineligible_name(NextGIHitIneligible p_reason) {
	switch (p_reason) {
		case NEXTGI_HIT_ELIGIBLE:
			return "ELIGIBLE";
		case NEXTGI_HIT_INELIGIBLE_SCREEN_READ:
			return "SCREEN_READ";
		case NEXTGI_HIT_INELIGIBLE_DERIVATIVE:
			return "DERIVATIVE";
		case NEXTGI_HIT_INELIGIBLE_DISCARD:
			return "DISCARD";
		case NEXTGI_HIT_INELIGIBLE_DEPTH_WRITE:
			return "DEPTH_WRITE";
		case NEXTGI_HIT_INELIGIBLE_POSITION_WRITE:
			return "POSITION_WRITE";
		case NEXTGI_HIT_INELIGIBLE_TEXTURE_TYPE:
			return "TEXTURE_TYPE";
		case NEXTGI_HIT_INELIGIBLE_INSTANCE_UNIFORM:
			return "INSTANCE_UNIFORM";
		case NEXTGI_HIT_INELIGIBLE_BUILTIN:
			return "BUILTIN";
		case NEXTGI_HIT_INELIGIBLE_RENDER_TARGET:
			return "RENDER_TARGET";
		case NEXTGI_HIT_INELIGIBLE_COMPILE_FAILED:
			return "COMPILE_FAILED";
		case NEXTGI_HIT_INELIGIBLE_NOT_SPATIAL:
			return "NOT_SPATIAL";
		case NEXTGI_HIT_INELIGIBLE_TABLE_FULL:
			return "TABLE_FULL";
		case NEXTGI_HIT_INELIGIBLE_MAX:
			break;
	}
	return "UNKNOWN";
}

// Whether p_code uses p_token as a whole identifier.
static bool _nextgi_hit_uses_token(const String &p_code, const String &p_token) {
	int from = 0;
	while (true) {
		const int at = p_code.find(p_token, from);
		if (at < 0) {
			return false;
		}
		const int end = at + p_token.length();
		const bool start_ok = at == 0 || !(is_ascii_identifier_char(p_code[at - 1]));
		const bool end_ok = end >= p_code.length() || !(is_ascii_identifier_char(p_code[end]));
		if (start_ok && end_ok) {
			return true;
		}
		from = at + 1;
	}
}

NextGIHitIneligible nextgi_hit_classify(const NextGIHitShaderSource &p_source) {
	const String code = p_source.globals + "\n" + p_source.vertex_code + "\n" + p_source.fragment_code;
	// The scene_forward_clustered names (SceneShaderForwardClustered's renames) that read the screen.
	static const char *screen_tokens[] = { "screen_uv", "gl_FragCoord", "color_buffer", "depth_buffer", "normal_roughness_buffer", "multiview_uv", "multiviewSampler" };
	if (p_source.screen_read) {
		return NEXTGI_HIT_INELIGIBLE_SCREEN_READ;
	}
	for (const char *token : screen_tokens) {
		if (_nextgi_hit_uses_token(code, token)) {
			return NEXTGI_HIT_INELIGIBLE_SCREEN_READ;
		}
	}
	static const char *derivative_tokens[] = { "dFdx", "dFdy", "fwidth", "dFdxCoarse", "dFdyCoarse", "fwidthCoarse", "dFdxFine", "dFdyFine", "fwidthFine", "textureQueryLod" };
	for (const char *token : derivative_tokens) {
		if (_nextgi_hit_uses_token(code, token)) {
			return NEXTGI_HIT_INELIGIBLE_DERIVATIVE;
		}
	}
	// GodotNext: nextgi_hit_discard (#304). The hit mode writes discard in fragment() as NEXTGI_HIT_DISCARD; one left
	// in the code sits in a helper function, which the hit stages cannot leave fragment() from.
	if (_nextgi_hit_uses_token(code, "discard")) {
		return NEXTGI_HIT_INELIGIBLE_DISCARD;
	}
	if (p_source.writes_depth || _nextgi_hit_uses_token(code, "gl_FragDepth")) {
		return NEXTGI_HIT_INELIGIBLE_DEPTH_WRITE;
	}
	if (p_source.writes_position) {
		return NEXTGI_HIT_INELIGIBLE_POSITION_WRITE;
	}
	for (const ShaderCompiler::GeneratedCode::Texture &texture : p_source.textures) {
		if (texture.type != ShaderLanguage::TYPE_SAMPLER2D || texture.array_size > 0 || texture.global) {
			return NEXTGI_HIT_INELIGIBLE_TEXTURE_TYPE;
		}
	}
	if (p_source.instance_uniforms) {
		return NEXTGI_HIT_INELIGIBLE_INSTANCE_UNIFORM;
	}
	// Built-ins the hit template has no value for: per-draw data, bones and custom attributes, the scene's
	// view data and the multiview index.
	static const char *builtin_tokens[] = { "gl_FrontFacing", "gl_PointCoord", "point_coord", "INSTANCE_INDEX", "VERTEX_INDEX", "instances", "instance_index_interp", "scene_data", "scene_data_block", "bone_attrib", "weight_attrib", "custom0_attrib", "custom1_attrib", "custom2_attrib", "custom3_attrib", "sc_luminance_multiplier", "frag_to_light", "gl_ViewIndex" };
	for (const char *token : builtin_tokens) {
		if (_nextgi_hit_uses_token(code, token)) {
			return NEXTGI_HIT_INELIGIBLE_BUILTIN;
		}
	}
	return NEXTGI_HIT_ELIGIBLE;
}

uint32_t nextgi_hit_element_inputs(const NextGIHitShaderSource &p_source) {
	const String code = p_source.globals + "\n" + p_source.vertex_code + "\n" + p_source.fragment_code;
	uint32_t inputs = 0;
	// SceneShaderForwardClustered's renames of COLOR, UV2 and INSTANCE_CUSTOM.
	if (_nextgi_hit_uses_token(code, "color_interp")) {
		inputs |= NEXTGI_HIT_READS_COLOR;
	}
	if (_nextgi_hit_uses_token(code, "instance_custom")) {
		inputs |= NEXTGI_HIT_READS_INSTANCE_CUSTOM;
	}
	if (_nextgi_hit_uses_token(code, "uv2_interp")) {
		inputs |= NEXTGI_HIT_READS_UV2;
	}
	return inputs;
}

bool nextgi_hit_element_needs_fallback(uint32_t p_inputs, bool p_element_colors, bool p_element_custom_data) {
	return (p_element_colors && (p_inputs & NEXTGI_HIT_READS_COLOR)) || (p_element_custom_data && (p_inputs & NEXTGI_HIT_READS_INSTANCE_CUSTOM));
}

String nextgi_hit_texture_defines(const NextGIHitShaderSource &p_source) {
	String defines;
	for (int i = 0; i < p_source.textures.size(); i++) {
		defines += vformat("#define m_%s hit_textures[nonuniformEXT(hit_texture_slots.data[hit_texture_base + %du])]\n", String(p_source.textures[i].name), i);
	}
	return defines;
}

uint64_t nextgi_hit_group_list_key(const uint32_t *p_groups, uint32_t p_count) {
	uint64_t key = hash_murmur3_one_64(p_count);
	for (uint32_t i = 0; i < p_count; i++) {
		key = hash_murmur3_one_64(p_groups[i], key);
	}
	return hash_fmix32(uint32_t(key)) | (uint64_t(hash_fmix32(uint32_t(key >> 32))) << 32);
}

uint32_t nextgi_hit_plan_check_jobs(const NextGIHitCheckCard *p_cards, uint32_t p_count, uint32_t p_max_samples, LocalVector<uint32_t> &r_jobs) {
	r_jobs.clear();
	uint32_t samples = 0;
	for (uint32_t i = 0; i < p_count; i++) {
		const NextGIHitCheckCard &card = p_cards[i];
		if (card.width == 0 || card.height == 0 || card.width > 0xFFFF || card.height > 0xFFFF) {
			continue;
		}
		const uint64_t texels = uint64_t(card.width) * card.height;
		if (uint64_t(samples) + texels > p_max_samples) {
			continue;
		}
		r_jobs.push_back(card.record);
		r_jobs.push_back(card.card);
		r_jobs.push_back(samples);
		r_jobs.push_back(card.width | (card.height << 16));
		samples += uint32_t(texels);
	}
	return samples;
}

const char *nextgi_hit_check_counter_name(NextGIHitCheckCounter p_counter) {
	switch (p_counter) {
		case NEXTGI_HIT_CHECK_SAMPLES:
			return "samples";
		case NEXTGI_HIT_CHECK_HITS:
			return "hits";
		case NEXTGI_HIT_CHECK_FALLBACK:
			return "fallback";
		case NEXTGI_HIT_CHECK_ALBEDO:
			return "albedo";
		case NEXTGI_HIT_CHECK_NORMAL:
			return "normal";
		case NEXTGI_HIT_CHECK_ROUGHNESS:
			return "roughness";
		case NEXTGI_HIT_CHECK_METALLIC:
			return "metallic";
		case NEXTGI_HIT_CHECK_OPACITY:
			return "opacity";
		case NEXTGI_HIT_CHECK_RECORD:
			return "record";
		case NEXTGI_HIT_CHECK_ALL:
			return "all";
		case NEXTGI_HIT_CHECK_ANY_HIT_SAMPLES:
			return "any_hit_samples";
		case NEXTGI_HIT_CHECK_ANY_HIT_AGREE:
			return "any_hit_agree";
		case NEXTGI_HIT_CHECK_ALPHA_TESTED:
			return "alpha_tested";
		case NEXTGI_HIT_CHECK_ALPHA_CUT:
			return "alpha_cut";
		case NEXTGI_HIT_CHECK_PROBE_HITS:
			return "probe_hits";
		case NEXTGI_HIT_CHECK_PROBE_GPU_INSTANCES:
			return "probe_gpu_instances";
		case NEXTGI_HIT_CHECK_PROBE_GPU_FALLBACK:
			return "probe_gpu_fallback";
		// GodotNext: nextgi_hit_discard (#304)
		case NEXTGI_HIT_CHECK_DISCARD_CUT:
			return "discard_cut";
		case NEXTGI_HIT_CHECK_DISCARD_IGNORED:
			return "discard_ignored";
		case NEXTGI_HIT_CHECK_DISCARD_COVERED:
			return "discard_covered";
		case NEXTGI_HIT_CHECK_COUNTER_MAX:
			break;
	}
	return "unknown";
}

/* NextGIHitMaterials */

NextGIHitMaterials *NextGIHitMaterials::singleton = nullptr;

struct NextGIHitMaterials::HitShader {
	enum State {
		STATE_COMPILING, // The task generates the hit GLSL, compiles the stages and creates the library.
		STATE_READY, // The library exists; waiting for a link.
		STATE_LINKING,
		STATE_LINKED,
		STATE_INELIGIBLE,
	};
	uint64_t serial = 0;
	uint32_t slot = 0; // The shader record's shader_slot.
	uint32_t refs = 0; // Materials that use this shader. A shader no material uses is dead.
	State state = STATE_COMPILING;
	// The code and path the serial belongs to: the task compiles these, never the live ShaderData.
	String code;
	String path;
	// Written by the compile task; read only once its state has left STATE_COMPILING.
	NextGIHitIneligible reason = NEXTGI_HIT_ELIGIBLE;
	bool any_hit = false;
	bool has_light = false;
	uint32_t inputs = 0; // NEXTGI_HIT_READS_* bits.
	RID library;
	double add_ms = 0.0;
	NextgiHitMaterialShaderRD *shader_rd = nullptr;
	RID version;
	uint32_t group = 0; // 0 is the fallback group until the link.
	WorkerThreadPool::TaskID task = WorkerThreadPool::INVALID_TASK_ID;
};

struct NextGIHitMaterials::LinkJob {
	RID base;
	LocalVector<RID> libraries;
	LocalVector<HitShader *> shaders;
	// A relink: the base library and only the live libraries, into a new hit shader binding table.
	bool relink = false;
	RID result;
	double ms = 0.0;
	WorkerThreadPool::TaskID task = WorkerThreadPool::INVALID_TASK_ID;
};

struct NextGIHitMaterials::Material {
	uint32_t index = UINT32_MAX;
	uint64_t serial = 0;
	HitShader *shader = nullptr;
	NextGIHitIneligible reason = NEXTGI_HIT_ELIGIBLE;
	bool ready_for_hits = false; // False until update_parameters() has filled every texture slot.
	RID params_buffer;
	uint32_t params_size = 0;
	uint32_t params_slot = RDBindless::INVALID_SLOT;
	Vector<uint8_t> params;
	Vector<RID> textures;
	LocalVector<uint32_t> texture_slots;
	uint64_t last_frame = 0;
};

struct NextGIHitMaterials::Internal {
	NextgiHitBaseShaderRD base_shader;
	RID base_version;
	RID base_shader_rid;
	NextgiHitMaterialShaderRD material_shader;
	// GodotNext: path_tracer (#167). The path tracer's ray generation stage, the base library's second one, and
	// the stand-in for its history that the check binds.
	PathTracerHitShaderRD path_tracer_shader;
	RID path_tracer_version;
	RID path_tracer_shader_rid;
	bool path_tracer_raygen = false;
	RID path_tracer_dummy_image;
	// GodotNext: nextgi_hit_lighting (#129). Raygen stage 2 (NEXTGI_HIT_RAYGEN_HIT_LIGHTING) with optional SER,
	// plus format-matched 1x1 dummy images (rgba16f / r16f) for other raygen stages' stand-in bindings.
	NextgiHitLightingShaderRD hit_lighting_shader;
	RID hit_lighting_version;
	RID hit_lighting_shader_rid;
	bool hit_lighting_raygen = false;
	bool hit_lighting_ser = false;
	const char *hit_lighting_ser_mode = "NONE";
	RID dummy_rgba16f_image;
	RID dummy_r16f_image;
	// GodotNext: nextgi_world_cache (#294). Raygen stage 3 (NEXTGI_HIT_RAYGEN_WORLD_CACHE), built only
	// when World Cache is requested, in both Full and Simplified Material HWRT modes.
	NextgiWorldCacheTraceShaderRD world_cache_shader;
	RID world_cache_version;
	RID world_cache_shader_rid;
	bool world_cache_raygen_requested = false;
	bool world_cache_raygen = false;

	RID base_library;
	RID linked;
	uint32_t linked_libraries = 0;
	RID hit_sbt;
	int64_t fallback_range = 0;

	RID texture_table;
	bool texture_table_shared = false; // GodotNext: nextgi_shadow_policy (#145). Owned by NextGIRTScene.
	RID params_table;
	RID texture_table_set;
	RID params_table_set;
	RID dummy_buffer;

	HashMap<uint64_t, HitShader *> shaders;
	uint32_t next_shader_slot = 0;
	LinkJob *link_job = nullptr;

	HashMap<RID, Material> materials;
	LocalVector<uint32_t> free_material_indices;
	uint32_t material_index_count = 0;
	struct TextureSlot {
		uint32_t slot = RDBindless::INVALID_SLOT;
		uint32_t refs = 0;
	};
	NextGIHitTableLatch texture_table_latch;
	NextGIHitTableLatch params_table_latch;
	HashMap<RID, TextureSlot> texture_slots;
	bool tables_dirty = true;
	RID material_table_buffer;
	uint32_t material_table_capacity = 0;
	RID texture_slot_buffer;
	uint32_t texture_slot_capacity = 0;

	struct SurfaceRecord {
		uint32_t attribute_chunk = UINT32_MAX;
		uint32_t attribute_offset = 0;
		uint32_t material = UINT32_MAX;
		uint32_t flags = 0;
	};
	static_assert(sizeof(SurfaceRecord) == 16, "NextGIHitSurface is 16 bytes (nextgi_hit_layout_inc.glsl).");
	struct MaterialRecord {
		uint32_t params_slot = 0;
		uint32_t texture_base = 0;
		uint32_t texture_count = 0;
		uint32_t shader_slot = UINT32_MAX;
	};
	static_assert(sizeof(MaterialRecord) == 16, "NextGIHitMaterial is 16 bytes (nextgi_hit_layout_inc.glsl).");
	LocalVector<SurfaceRecord> surfaces;
	LocalVector<uint32_t> instance_groups;
	struct Range {
		int64_t range = 0;
		uint64_t frame = 0;
	};
	HashMap<uint64_t, Range> ranges;
	struct InstanceCards {
		uint32_t record = 0;
		uint32_t card_set = UINT32_MAX;
	};
	LocalVector<InstanceCards> instance_cards;
	RID hit_surface_buffer;
	uint32_t hit_surface_capacity = 0;

	uint64_t frame = 0;
	uint64_t last_check_frame = 0;
	// The CPU-fed TLAS instances of the last TLAS phase, and the frame that phase ran in.
	uint32_t record_count = 0;
	uint64_t records_frame = UINT64_MAX;
	bool relink_failed = false; // A relink failed: dead groups stay until the hit groups are recreated.
	// False in the Simplified Material mode (#286): no material shader compiles a hit group, and every geometry
	// uses the fallback group, the simplified hit shader.
	bool material_groups = true;
	bool ready = false;
	Counters counters;
};

void NextGIHitMaterials::_compile_task(void *p_userdata) {
	HitShader *shader = static_cast<HitShader *>(p_userdata);
	const uint64_t start = OS::get_singleton()->get_ticks_usec();
	// The hit GLSL comes from the shader compiler as ShaderData::set_code() runs it on resource loading threads
	// (under the compiler's mutex), then the stages compile and the library is created.
	using SceneShaderData = RendererSceneRenderImplementation::SceneShaderForwardClustered::ShaderData;
	NextGIHitShaderSource source;
	if (!SceneShaderData::build_nextgi_hit_source(shader->code, shader->path, source)) {
		shader->reason = NEXTGI_HIT_INELIGIBLE_COMPILE_FAILED;
	} else {
		shader->has_light = source.has_light;
		shader->inputs = nextgi_hit_element_inputs(source);
		shader->reason = nextgi_hit_classify(source);
	}
	if (shader->reason == NEXTGI_HIT_ELIGIBLE) {
		shader->any_hit = nextgi_hit_source_has_any_hit(source); // GodotNext: nextgi_hit_discard (#304)
		HashMap<String, String> code;
		code["vertex"] = source.vertex_code;
		code["fragment"] = source.fragment_code;
		const String globals = nextgi_hit_texture_defines(source) + source.globals;
		shader->shader_rd->version_set_raytracing_code(shader->version, code, source.uniforms, String(), globals, globals, String(), String(), source.defines);
		const RID rd_shader = shader->shader_rd->version_get_shader(shader->version, 0);
		if (rd_shader.is_valid()) {
			RD::HitGroup group;
			group.closest_hit_shader.shader = rd_shader;
			if (shader->any_hit) {
				group.any_hit_shader.shader = rd_shader;
			}
			const uint32_t record[4] = { shader->slot, shader->any_hit ? 1u : 0u, 0u, 0u };
			group.record_data.resize(sizeof(record));
			memcpy(group.record_data.ptrw(), record, sizeof(record));
			shader->library = RD::get_singleton()->raytracing_pipeline_create(Span<RD::PipelineShader>(), Span<RD::PipelineShader>(), Span<RD::HitGroup>(&group, 1), 1, RD::RAYTRACING_PIPELINE_FLAG_LIBRARY);
		}
		if (shader->library.is_null()) {
			shader->reason = NEXTGI_HIT_INELIGIBLE_COMPILE_FAILED;
		}
	}
	shader->add_ms = double(OS::get_singleton()->get_ticks_usec() - start) / 1000.0;
}

void NextGIHitMaterials::_link_task(void *p_userdata) {
	LinkJob *job = static_cast<LinkJob *>(p_userdata);
	const uint64_t start = OS::get_singleton()->get_ticks_usec();
	job->result = RD::get_singleton()->raytracing_pipeline_link(job->base, Span<RID>(job->libraries.ptr(), job->libraries.size()));
	job->ms = double(OS::get_singleton()->get_ticks_usec() - start) / 1000.0;
}

bool NextGIHitMaterials::_initialize() {
	RenderingDevice *rd = RD::get_singleton();
	ERR_FAIL_NULL_V(rd, false);
	Internal &in = *internal;

	in.base_shader.initialize({ "" });
	in.base_version = in.base_shader.version_create(false);
	in.base_shader_rid = in.base_shader.version_get_shader(in.base_version, 0);
	ERR_FAIL_COND_V_MSG(in.base_shader_rid.is_null(), false, "NextGI hit groups: the base hit shader did not compile.");
	if (in.material_groups) {
		in.material_shader.initialize({ "" });
	}

	RD::PipelineShader raygen;
	raygen.shader = in.base_shader_rid;
	RD::PipelineShader miss;
	miss.shader = in.base_shader_rid;
	RD::HitGroup fallback;
	fallback.closest_hit_shader.shader = in.base_shader_rid;
	const uint32_t record[4] = { UINT32_MAX, 0u, 0u, 0u };
	fallback.record_data.resize(sizeof(record));
	memcpy(fallback.record_data.ptrw(), record, sizeof(record));
	// GodotNext: path_tracer (#167), nextgi_hit_lighting (#129). Ray generation stage 1 is the path tracer's
	// (NEXTGI_HIT_RAYGEN_PATH_TRACER) and stage 2 is hit lighting's (NEXTGI_HIT_RAYGEN_HIT_LIGHTING).
	// Both shade hits with the material groups, so Simplified Material (#286) leaves them out.
	bool hit_lighting_ser_requested = false;
	const char *hit_lighting_ser_label = "NONE";
	if (in.material_groups) {
		in.path_tracer_shader.initialize({ "" });
		in.path_tracer_version = in.path_tracer_shader.version_create(false);
		in.path_tracer_shader_rid = in.path_tracer_shader.version_get_shader(in.path_tracer_version, 0);

		const bool has_ser = rd->has_feature(RD::SUPPORTS_RAYTRACING_REORDER);
		const uint32_t ser_exts = has_ser ? uint32_t(rd->limit_get(RD::LIMIT_RAYTRACING_REORDER_EXTENSIONS)) : 0u;
		int ser_variant = 0;
		if (has_ser && (ser_exts & RDRTPipeline::REORDER_USAGE_EXT) != 0) {
			ser_variant = 1;
			hit_lighting_ser_requested = true;
			hit_lighting_ser_label = "EXT";
		} else if (has_ser && (ser_exts & RDRTPipeline::REORDER_USAGE_NV) != 0) {
			ser_variant = 2;
			hit_lighting_ser_requested = true;
			hit_lighting_ser_label = "NV";
		}
		// GodotNext: timing_attribution (#310). Enable WRC visibility ray counting only under the detail profile flag.
		const String detail_def = GLOBAL_GET_CACHED(bool, "debug/settings/profiler/detail_timestamps") ? "#define NEXTGI_DETAIL_COUNTERS\n" : "";
		Vector<String> hl_defines;
		hl_defines.push_back(detail_def);
		hl_defines.push_back(detail_def + "#define NEXTGI_HIT_SER_EXT\n");
		hl_defines.push_back(detail_def + "#define NEXTGI_HIT_SER_NV\n");
		in.hit_lighting_shader.initialize(hl_defines);
		for (int v = 0; v < 3; v++) {
			in.hit_lighting_shader.set_variant_enabled(v, v == ser_variant);
		}
		in.hit_lighting_version = in.hit_lighting_shader.version_create(false);
		if (in.hit_lighting_version.is_valid()) {
			in.hit_lighting_shader_rid = in.hit_lighting_shader.version_get_shader(in.hit_lighting_version, ser_variant);
		}
		// Fall back cleanly to non-SER variant 0 if SER variant compilation failed.
		if (in.hit_lighting_shader_rid.is_null() && ser_variant != 0) {
			if (in.hit_lighting_version.is_valid()) {
				in.hit_lighting_shader.version_free(in.hit_lighting_version);
				in.hit_lighting_version = RID();
			}
			for (int v = 0; v < 3; v++) {
				in.hit_lighting_shader.set_variant_enabled(v, v == 0);
			}
			in.hit_lighting_version = in.hit_lighting_shader.version_create(false);
			if (in.hit_lighting_version.is_valid()) {
				in.hit_lighting_shader_rid = in.hit_lighting_shader.version_get_shader(in.hit_lighting_version, 0);
			}
			hit_lighting_ser_requested = false;
			hit_lighting_ser_label = "NONE";
		}
	}
	// GodotNext: nextgi_world_cache (#294). Stage 3 (NEXTGI_HIT_RAYGEN_WORLD_CACHE) compiles ONLY when
	// World Cache is requested, and works in both Full and Simplified Material HWRT modes.
	if (in.world_cache_raygen_requested) {
		in.world_cache_shader.initialize({ "" });
		in.world_cache_version = in.world_cache_shader.version_create(false);
		if (in.world_cache_version.is_valid()) {
			in.world_cache_shader_rid = in.world_cache_shader.version_get_shader(in.world_cache_version, 0);
		}
	}
	if (in.world_cache_shader_rid.is_valid()) {
		RD::PipelineShader raygens[4];
		raygens[0] = raygen;
		raygens[1].shader = in.path_tracer_shader_rid.is_valid() ? in.path_tracer_shader_rid : in.base_shader_rid;
		raygens[2].shader = in.hit_lighting_shader_rid.is_valid() ? in.hit_lighting_shader_rid : in.base_shader_rid;
		raygens[3].shader = in.world_cache_shader_rid;
		BitField<RD::RaytracingPipelineFlags> flags = RD::RAYTRACING_PIPELINE_FLAG_LIBRARY;
		if (hit_lighting_ser_requested && in.hit_lighting_shader_rid.is_valid()) {
			flags.set_flag(RD::RAYTRACING_PIPELINE_FLAG_REORDER);
		}
		in.base_library = rd->raytracing_pipeline_create(Span<RD::PipelineShader>(raygens, 4), Span<RD::PipelineShader>(&miss, 1), Span<RD::HitGroup>(&fallback, 1), 1, flags);
		if (in.base_library.is_null() && hit_lighting_ser_requested && in.hit_lighting_shader_rid.is_valid()) {
			if (in.hit_lighting_version.is_valid()) {
				in.hit_lighting_shader.version_free(in.hit_lighting_version);
				in.hit_lighting_version = RID();
			}
			for (int v = 0; v < 3; v++) {
				in.hit_lighting_shader.set_variant_enabled(v, v == 0);
			}
			in.hit_lighting_version = in.hit_lighting_shader.version_create(false);
			in.hit_lighting_shader_rid = in.hit_lighting_version.is_valid() ? in.hit_lighting_shader.version_get_shader(in.hit_lighting_version, 0) : RID();
			hit_lighting_ser_requested = false;
			hit_lighting_ser_label = "NONE";
			raygens[2].shader = in.hit_lighting_shader_rid.is_valid() ? in.hit_lighting_shader_rid : in.base_shader_rid;
			in.base_library = rd->raytracing_pipeline_create(Span<RD::PipelineShader>(raygens, 4), Span<RD::PipelineShader>(&miss, 1), Span<RD::HitGroup>(&fallback, 1), 1, RD::RAYTRACING_PIPELINE_FLAG_LIBRARY);
		}
		if (in.base_library.is_valid()) {
			in.path_tracer_raygen = in.path_tracer_shader_rid.is_valid();
			in.hit_lighting_raygen = in.hit_lighting_shader_rid.is_valid();
			in.hit_lighting_ser = hit_lighting_ser_requested && in.hit_lighting_raygen;
			in.hit_lighting_ser_mode = in.hit_lighting_ser ? hit_lighting_ser_label : "NONE";
			in.world_cache_raygen = true;
		}
	}
	if (in.base_library.is_null() && in.hit_lighting_shader_rid.is_valid()) {
		RD::PipelineShader raygens[3];
		raygens[0] = raygen;
		raygens[1].shader = in.path_tracer_shader_rid.is_valid() ? in.path_tracer_shader_rid : in.base_shader_rid;
		raygens[2].shader = in.hit_lighting_shader_rid;
		BitField<RD::RaytracingPipelineFlags> flags = RD::RAYTRACING_PIPELINE_FLAG_LIBRARY;
		if (hit_lighting_ser_requested) {
			flags.set_flag(RD::RAYTRACING_PIPELINE_FLAG_REORDER);
		}
		in.base_library = rd->raytracing_pipeline_create(Span<RD::PipelineShader>(raygens, 3), Span<RD::PipelineShader>(&miss, 1), Span<RD::HitGroup>(&fallback, 1), 1, flags);
		if (in.base_library.is_null() && hit_lighting_ser_requested) {
			// Retry without SER if the driver rejects SER on a linked pipeline library.
			if (in.hit_lighting_version.is_valid()) {
				in.hit_lighting_shader.version_free(in.hit_lighting_version);
				in.hit_lighting_version = RID();
			}
			for (int v = 0; v < 3; v++) {
				in.hit_lighting_shader.set_variant_enabled(v, v == 0);
			}
			in.hit_lighting_version = in.hit_lighting_shader.version_create(false);
			in.hit_lighting_shader_rid = in.hit_lighting_version.is_valid() ? in.hit_lighting_shader.version_get_shader(in.hit_lighting_version, 0) : RID();
			hit_lighting_ser_requested = false;
			hit_lighting_ser_label = "NONE";
			if (in.hit_lighting_shader_rid.is_valid()) {
				raygens[2].shader = in.hit_lighting_shader_rid;
				in.base_library = rd->raytracing_pipeline_create(Span<RD::PipelineShader>(raygens, 3), Span<RD::PipelineShader>(&miss, 1), Span<RD::HitGroup>(&fallback, 1), 1, RD::RAYTRACING_PIPELINE_FLAG_LIBRARY);
			}
		}
		if (in.base_library.is_valid()) {
			in.path_tracer_raygen = in.path_tracer_shader_rid.is_valid();
			in.hit_lighting_raygen = true;
			in.hit_lighting_ser = hit_lighting_ser_requested;
			in.hit_lighting_ser_mode = hit_lighting_ser_label;
		}
	}
	if (in.base_library.is_null() && in.path_tracer_shader_rid.is_valid()) {
		RD::PipelineShader raygens[2];
		raygens[0] = raygen;
		raygens[1].shader = in.path_tracer_shader_rid;
		in.base_library = rd->raytracing_pipeline_create(Span<RD::PipelineShader>(raygens, 2), Span<RD::PipelineShader>(&miss, 1), Span<RD::HitGroup>(&fallback, 1), 1, RD::RAYTRACING_PIPELINE_FLAG_LIBRARY);
		in.path_tracer_raygen = in.base_library.is_valid();
	}
	if (in.base_library.is_null()) {
		in.base_library = rd->raytracing_pipeline_create(Span<RD::PipelineShader>(&raygen, 1), Span<RD::PipelineShader>(&miss, 1), Span<RD::HitGroup>(&fallback, 1), 1, RD::RAYTRACING_PIPELINE_FLAG_LIBRARY);
	}
	ERR_FAIL_COND_V(in.base_library.is_null(), false);
	in.linked = rd->raytracing_pipeline_link(in.base_library, Span<RID>());
	ERR_FAIL_COND_V(in.linked.is_null(), false);
	in.hit_sbt = rd->hit_sbt_create(in.linked, 1024);
	ERR_FAIL_COND_V(in.hit_sbt.is_null(), false);
	// The first range starts at 0, where GPU-written TLAS instances land.
	in.fallback_range = rd->hit_sbt_range_alloc(in.hit_sbt, NEXTGI_HIT_FALLBACK_RANGE);
	ERR_FAIL_COND_V(in.fallback_range == 0, false);
	LocalVector<uint32_t> zeros;
	zeros.resize_initialized(NEXTGI_HIT_FALLBACK_RANGE);
	rd->hit_sbt_range_update(in.hit_sbt, in.fallback_range, 0, Span<uint32_t>(zeros.ptr(), zeros.size()));

	// GodotNext: nextgi_shadow_policy (#145). The shared texture table, when the RT scene gave one.
	if (!in.texture_table_shared) {
		in.texture_table = rd->bindless_table_create(RD::UNIFORM_TYPE_TEXTURE, NEXTGI_HIT_TABLE_SLOTS);
	}
	in.params_table = rd->bindless_table_create(RD::UNIFORM_TYPE_STORAGE_BUFFER, NEXTGI_HIT_TABLE_SLOTS);
	ERR_FAIL_COND_V(in.texture_table.is_null() || in.params_table.is_null(), false);
	{
		RD::Uniform u(RD::UNIFORM_TYPE_BINDLESS_TABLE, 0, in.texture_table);
		in.texture_table_set = rd->uniform_set_create(u, in.base_shader_rid, 1);
	}
	{
		RD::Uniform u(RD::UNIFORM_TYPE_BINDLESS_TABLE, 0, in.params_table);
		in.params_table_set = rd->uniform_set_create(u, in.base_shader_rid, 2);
	}
	ERR_FAIL_COND_V(in.texture_table_set.is_null() || in.params_table_set.is_null(), false);
	// GodotNext: path_tracer (#167), nextgi_hit_lighting (#129). Large enough for HitPTParams (192B) and HitLightParams (160B).
	in.dummy_buffer = rd->storage_buffer_create(512);
	{
		RD::TextureFormat format;
		format.width = 1;
		format.height = 1;
		format.format = RD::DATA_FORMAT_R32G32B32A32_SFLOAT;
		format.usage_bits = RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
		in.path_tracer_dummy_image = rd->texture_create(format, RD::TextureView());
		ERR_FAIL_COND_V(in.path_tracer_dummy_image.is_null(), false);
		rd->texture_clear(in.path_tracer_dummy_image, Color(0, 0, 0, 0), 0, 1, 0, 1);

		format.format = RD::DATA_FORMAT_R16G16B16A16_SFLOAT;
		in.dummy_rgba16f_image = rd->texture_create(format, RD::TextureView());
		ERR_FAIL_COND_V(in.dummy_rgba16f_image.is_null(), false);
		rd->texture_clear(in.dummy_rgba16f_image, Color(0, 0, 0, 0), 0, 1, 0, 1);

		format.format = RD::DATA_FORMAT_R16_SFLOAT;
		in.dummy_r16f_image = rd->texture_create(format, RD::TextureView());
		ERR_FAIL_COND_V(in.dummy_r16f_image.is_null(), false);
		rd->texture_clear(in.dummy_r16f_image, Color(65504.0, 0, 0, 0), 0, 1, 0, 1);
	}
	return true;
}

NextGIHitMaterials::HitShader *NextGIHitMaterials::_get_shader(void *p_shader_data, uint64_t p_serial) {
	Internal &in = *internal;
	HitShader **existing = in.shaders.getptr(p_serial);
	if (existing != nullptr) {
		return *existing;
	}
	using SceneShaderData = RendererSceneRenderImplementation::SceneShaderForwardClustered::ShaderData;
	const SceneShaderData *shader_data = static_cast<const SceneShaderData *>(p_shader_data);
	HitShader *shader = memnew(HitShader);
	shader->serial = p_serial;
	shader->slot = in.next_shader_slot++;
	shader->shader_rd = &in.material_shader;
	shader->code = shader_data->code;
	shader->path = shader_data->path;
	shader->version = in.material_shader.version_create(false);
	shader->state = HitShader::STATE_COMPILING;
	in.shaders.insert(p_serial, shader);
	// Off the render thread: the hit GLSL, the stages and the library (group_add_ms).
	shader->task = WorkerThreadPool::get_singleton()->add_native_task(&NextGIHitMaterials::_compile_task, shader, false, "NextGI hit group");
	return shader;
}

void NextGIHitMaterials::_set_material_shader(Material &r_material, HitShader *p_shader) {
	if (r_material.shader == p_shader) {
		return;
	}
	if (r_material.shader != nullptr && r_material.shader->refs > 0) {
		r_material.shader->refs--;
	}
	r_material.shader = p_shader;
	if (p_shader != nullptr) {
		p_shader->refs++;
	}
}

uint32_t NextGIHitMaterials::_texture_slot(RID p_texture) {
	Internal &in = *internal;
	Internal::TextureSlot *slot = in.texture_slots.getptr(p_texture);
	if (slot != nullptr) {
		slot->refs++;
		return slot->slot;
	}
	Internal::TextureSlot created;
	created.slot = _allocate_slot(true, p_texture);
	created.refs = 1;
	in.texture_slots.insert(p_texture, created);
	return created.slot;
}

// A texture whose slot could not be allocated (the table was full) tries again, keeping its references.
uint32_t NextGIHitMaterials::_retry_texture_slot(RID p_texture) {
	Internal &in = *internal;
	Internal::TextureSlot *slot = in.texture_slots.getptr(p_texture);
	if (slot == nullptr) {
		return RDBindless::INVALID_SLOT;
	}
	if (slot->slot == RDBindless::INVALID_SLOT) {
		slot->slot = _allocate_slot(true, p_texture);
	}
	return slot->slot;
}

void NextGIHitMaterials::_release_texture_slot(RID p_texture) {
	Internal &in = *internal;
	Internal::TextureSlot *slot = in.texture_slots.getptr(p_texture);
	if (slot == nullptr) {
		return;
	}
	if (--slot->refs == 0) {
		_release_slot(true, slot->slot);
		in.texture_slots.erase(p_texture);
	}
}

uint32_t NextGIHitMaterials::_allocate_slot(bool p_texture_table, RID p_resource) {
	Internal &in = *internal;
	NextGIHitTableLatch &latch = p_texture_table ? in.texture_table_latch : in.params_table_latch;
	if (!latch.may_allocate(in.frame)) {
		return RDBindless::INVALID_SLOT;
	}
	RenderingDevice *rd = RD::get_singleton();
	const uint32_t slot = rd->bindless_table_allocate(p_texture_table ? in.texture_table : in.params_table, p_resource);
	latch.allocated(slot != RDBindless::INVALID_SLOT, in.frame, rd->get_frame_delay());
	return slot;
}

void NextGIHitMaterials::_release_slot(bool p_texture_table, uint32_t p_slot) {
	Internal &in = *internal;
	if (p_slot == RDBindless::INVALID_SLOT) {
		return;
	}
	RenderingDevice *rd = RD::get_singleton();
	rd->bindless_table_release(p_texture_table ? in.texture_table : in.params_table, p_slot);
	(p_texture_table ? in.texture_table_latch : in.params_table_latch).released(in.frame, rd->get_frame_delay());
}

void NextGIHitMaterials::_release_material_slots(Material &r_material) {
	for (const RID &texture : r_material.textures) {
		_release_texture_slot(texture);
	}
	r_material.textures.clear();
	r_material.texture_slots.clear();
	_release_slot(false, r_material.params_slot);
	r_material.params_slot = RDBindless::INVALID_SLOT;
	if (r_material.params_buffer.is_valid()) {
		RD::get_singleton()->free_rid(r_material.params_buffer);
		r_material.params_buffer = RID();
	}
	r_material.params.clear();
	r_material.params_size = 0;
}

// The material's parameter buffer and texture slots follow what update_parameters_uniform_set() last wrote.
NextGIHitMaterials::Material *NextGIHitMaterials::_get_material(RID p_material, uint64_t p_frame) {
	Internal &in = *internal;
	RenderingDevice *rd = RD::get_singleton();
	MaterialStorage *material_storage = MaterialStorage::get_singleton();
	Material *material = in.materials.getptr(p_material);
	if (material == nullptr) {
		Material created;
		if (!in.free_material_indices.is_empty()) {
			created.index = in.free_material_indices[in.free_material_indices.size() - 1];
			in.free_material_indices.resize(in.free_material_indices.size() - 1);
		} else {
			created.index = in.material_index_count++;
		}
		in.materials.insert(p_material, created);
		material = in.materials.getptr(p_material);
		in.tables_dirty = true;
	}
	if (material->last_frame == p_frame && p_frame != 0) {
		return material;
	}
	material->last_frame = p_frame;

	using SceneMaterialData = RendererSceneRenderImplementation::SceneShaderForwardClustered::MaterialData;
	MaterialStorage::MaterialData *base_data = material_storage != nullptr ? material_storage->material_get_data(p_material, MaterialStorage::SHADER_TYPE_3D) : nullptr;
	SceneMaterialData *data = static_cast<SceneMaterialData *>(base_data);
	if (data == nullptr || data->shader_data == nullptr || data->shader_data->nextgi_hit_serial == 0) {
		if (material->reason != NEXTGI_HIT_INELIGIBLE_NOT_SPATIAL) {
			_release_material_slots(*material);
			in.tables_dirty = true;
		}
		material->reason = NEXTGI_HIT_INELIGIBLE_NOT_SPATIAL;
		_set_material_shader(*material, nullptr);
		material->serial = 0;
		return material;
	}
	if (material->serial != data->shader_data->nextgi_hit_serial) {
		material->serial = data->shader_data->nextgi_hit_serial;
		_set_material_shader(*material, _get_shader(data->shader_data, material->serial));
		in.tables_dirty = true;
	}
	if (!data->render_target_cache.is_empty()) {
		if (material->reason != NEXTGI_HIT_INELIGIBLE_RENDER_TARGET) {
			_release_material_slots(*material);
			in.tables_dirty = true;
		}
		material->reason = NEXTGI_HIT_INELIGIBLE_RENDER_TARGET;
		return material;
	}
	// The shader's reason is known once its task is done. Until then its geometries use the fallback group,
	// and the material takes no slots (the shader may still be refused).
	const HitShader *shader = material->shader;
	if (shader != nullptr && shader->state == HitShader::STATE_COMPILING) {
		material->reason = NEXTGI_HIT_ELIGIBLE;
		return material;
	}
	material->reason = shader == nullptr ? NEXTGI_HIT_INELIGIBLE_NOT_SPATIAL : (shader->state == HitShader::STATE_INELIGIBLE ? shader->reason : NEXTGI_HIT_ELIGIBLE);
	if (material->reason != NEXTGI_HIT_ELIGIBLE) {
		// Refused (also after the material took its slots for an earlier code): no slots.
		if (material->params_buffer.is_valid() || !material->textures.is_empty()) {
			_release_material_slots(*material);
			in.tables_dirty = true;
		}
		return material;
	}

	// Parameters: a storage buffer with the uniform buffer's std140 bytes, 16-byte aligned.
	const Vector<uint8_t> &ubo = data->get_ubo_data(true);
	const uint32_t params_size = MAX((uint32_t(ubo.size()) + 15u) & ~15u, 16u);
	if (material->params_size != params_size || material->params_buffer.is_null()) {
		_release_slot(false, material->params_slot);
		material->params_slot = RDBindless::INVALID_SLOT;
		if (material->params_buffer.is_valid()) {
			rd->free_rid(material->params_buffer);
		}
		material->params_buffer = rd->storage_buffer_create(params_size);
		material->params_size = params_size;
		material->params.clear();
		in.tables_dirty = true;
	}
	if (material->params_slot == RDBindless::INVALID_SLOT && material->params_buffer.is_valid()) {
		// After the table was full, again once a slot released from it is reusable (_allocate_slot()).
		material->params_slot = _allocate_slot(false, material->params_buffer);
		if (material->params_slot != RDBindless::INVALID_SLOT) {
			in.tables_dirty = true;
		}
	}
	if (material->params != ubo && material->params_buffer.is_valid()) {
		material->params = ubo;
		if (!ubo.is_empty()) {
			rd->buffer_update(material->params_buffer, 0, uint32_t(ubo.size()), ubo.ptr());
		}
	}

	// Textures: the RD textures of the uniform set, in texture order, each in the bindless texture table.
	// update_textures() resolves a missing texture to a default one, so the cache holds no null RID.
	// GodotNext: nextgeo_texture_cache_refresh (#305). TextureStorage::texture_replace_compatible() refreshes
	// texture_cache in place, so streaming swaps update the bindless slots immediately. Acquire the new slots
	// before releasing the old ones so unchanged textures keep their slots, and skip any RD texture cleared or
	// freed mid-frame (queueing a material texture update instead of calling bindless_table_allocate on it).
	const Vector<RID> &textures = data->get_texture_cache();
	if (material->textures != textures) {
		Vector<RID> new_textures;
		new_textures.resize(textures.size());
		RID *new_textures_ptr = new_textures.ptrw();
		LocalVector<uint32_t> new_slots;
		new_slots.reserve(textures.size());
		bool needs_texture_refresh = false;
		for (int i = 0; i < textures.size(); i++) {
			const RID &texture = textures[i];
			if (texture.is_valid() && rd->texture_is_valid(texture)) {
				new_textures_ptr[i] = texture;
				new_slots.push_back(_texture_slot(texture));
			} else {
				new_textures_ptr[i] = RID();
				new_slots.push_back(RDBindless::INVALID_SLOT);
				needs_texture_refresh = true;
			}
		}
		for (const RID &texture : material->textures) {
			if (texture.is_valid()) {
				_release_texture_slot(texture);
			}
		}
		material->textures = new_textures;
		material->texture_slots = new_slots;
		if (needs_texture_refresh && material_storage != nullptr) {
			material_storage->material_queue_texture_update(p_material);
		}
		in.tables_dirty = true;
	}
	bool slots_full = material->params_slot == RDBindless::INVALID_SLOT;
	bool textures_stale = false;
	for (uint32_t i = 0; i < material->texture_slots.size(); i++) {
		const RID &texture = material->textures[i];
		if (material->texture_slots[i] == RDBindless::INVALID_SLOT) {
			if (texture.is_valid() && rd->texture_is_valid(texture)) {
				material->texture_slots[i] = _retry_texture_slot(texture);
				if (material->texture_slots[i] == RDBindless::INVALID_SLOT) {
					slots_full = true;
				} else {
					in.tables_dirty = true;
				}
			} else {
				textures_stale = true;
			}
		}
	}
	if (textures_stale && material_storage != nullptr) {
		material_storage->material_queue_texture_update(p_material);
	}
	material->ready_for_hits = !slots_full && !textures_stale && int(material->texture_slots.size()) >= data->shader_data->texture_uniforms.size();
	if (slots_full) {
		// No parameter or texture slot: the shader would index past its table. The fallback group shades it.
		material->reason = NEXTGI_HIT_INELIGIBLE_TABLE_FULL;
	}
	return material;
}

void NextGIHitMaterials::_upload_material_tables() {
	Internal &in = *internal;
	if (!in.tables_dirty) {
		return;
	}
	in.tables_dirty = false;
	RenderingDevice *rd = RD::get_singleton();
	LocalVector<Internal::MaterialRecord> records;
	records.resize(MAX(in.material_index_count, 1u));
	LocalVector<uint32_t> slots;
	for (const KeyValue<RID, Material> &E : in.materials) {
		const Material &material = E.value;
		Internal::MaterialRecord &record = records[material.index];
		record.params_slot = material.params_slot;
		record.texture_base = slots.size();
		record.texture_count = material.texture_slots.size();
		record.shader_slot = material.shader != nullptr ? material.shader->slot : UINT32_MAX;
		for (uint32_t slot : material.texture_slots) {
			slots.push_back(slot == RDBindless::INVALID_SLOT ? 0u : slot);
		}
	}
	if (slots.is_empty()) {
		slots.push_back(0);
	}
	const uint32_t record_bytes = records.size() * sizeof(Internal::MaterialRecord);
	if (in.material_table_buffer.is_null() || in.material_table_capacity < record_bytes) {
		if (in.material_table_buffer.is_valid()) {
			rd->free_rid(in.material_table_buffer);
		}
		in.material_table_capacity = MAX(record_bytes * 2, 256u);
		in.material_table_buffer = rd->storage_buffer_create(in.material_table_capacity);
	}
	rd->buffer_update(in.material_table_buffer, 0, record_bytes, records.ptr());
	const uint32_t slot_bytes = slots.size() * sizeof(uint32_t);
	if (in.texture_slot_buffer.is_null() || in.texture_slot_capacity < slot_bytes) {
		if (in.texture_slot_buffer.is_valid()) {
			rd->free_rid(in.texture_slot_buffer);
		}
		in.texture_slot_capacity = MAX(slot_bytes * 2, 256u);
		in.texture_slot_buffer = rd->storage_buffer_create(in.texture_slot_capacity);
	}
	rd->buffer_update(in.texture_slot_buffer, 0, slot_bytes, slots.ptr());
}

void NextGIHitMaterials::_poll_tasks() {
	Internal &in = *internal;
	WorkerThreadPool *pool = WorkerThreadPool::get_singleton();
	for (KeyValue<uint64_t, HitShader *> &E : in.shaders) {
		HitShader *shader = E.value;
		if (shader->task == WorkerThreadPool::INVALID_TASK_ID || !pool->is_task_completed(shader->task)) {
			continue;
		}
		pool->wait_for_task_completion(shader->task);
		shader->task = WorkerThreadPool::INVALID_TASK_ID;
		in.counters.group_add_ms_last = shader->add_ms;
		in.counters.group_add_ms_max = MAX(in.counters.group_add_ms_max, shader->add_ms);
		if (shader->reason == NEXTGI_HIT_ELIGIBLE && shader->library.is_valid()) {
			shader->state = HitShader::STATE_READY;
		} else {
			shader->state = HitShader::STATE_INELIGIBLE;
			in.tables_dirty = true;
			// Once per serial: the shader and why its hits use the fallback group.
			print_verbose(vformat("NextGI hit groups: \"%s\" has no hit group (%s); its hits use the fallback group.", shader->path.is_empty() ? String("(no path)") : shader->path, nextgi_hit_ineligible_name(shader->reason)));
		}
	}
	LinkJob *job = in.link_job;
	if (job != nullptr && pool->is_task_completed(job->task)) {
		pool->wait_for_task_completion(job->task);
		in.link_job = nullptr;
		in.counters.link_ms_last = job->ms;
		in.counters.link_ms_max = MAX(in.counters.link_ms_max, job->ms);
		_finish_link(job);
		memdelete(job);
	}
}

void NextGIHitMaterials::_finish_link(LinkJob *p_job) {
	Internal &in = *internal;
	RenderingDevice *rd = RD::get_singleton();
	if (p_job->relink) {
		RID hit_sbt;
		int64_t fallback_range = 0;
		if (p_job->result.is_valid()) {
			hit_sbt = rd->hit_sbt_create(p_job->result, 1024);
		}
		if (hit_sbt.is_valid()) {
			// The first range of the new table starts at 0, where GPU-written TLAS instances land.
			fallback_range = rd->hit_sbt_range_alloc(hit_sbt, NEXTGI_HIT_FALLBACK_RANGE);
		}
		if (fallback_range == 0) {
			if (hit_sbt.is_valid()) {
				rd->free_rid(hit_sbt);
			}
			if (p_job->result.is_valid()) {
				rd->free_rid(p_job->result);
			}
			// The live groups keep their places in the current pipeline; the dead ones stay until the hit groups
			// are created again.
			for (HitShader *shader : p_job->shaders) {
				if (shader->state == HitShader::STATE_LINKING) {
					shader->state = HitShader::STATE_READY;
				}
			}
			in.relink_failed = true;
			return;
		}
		LocalVector<uint32_t> zeros;
		zeros.resize_initialized(NEXTGI_HIT_FALLBACK_RANGE);
		rd->hit_sbt_range_update(hit_sbt, fallback_range, 0, Span<uint32_t>(zeros.ptr(), zeros.size()));
		// The old table and pipeline go first: the pipeline depends on the dead libraries freed below.
		rd->free_rid(in.hit_sbt);
		rd->free_rid(in.linked);
		in.hit_sbt = hit_sbt;
		in.fallback_range = fallback_range;
		in.linked = p_job->result;
		in.ranges.clear();
		HashSet<HitShader *> relinked;
		for (uint32_t i = 0; i < p_job->shaders.size(); i++) {
			p_job->shaders[i]->group = 1 + i;
			p_job->shaders[i]->state = HitShader::STATE_LINKED;
			relinked.insert(p_job->shaders[i]);
		}
		in.linked_libraries = p_job->shaders.size();
		// Linked shaders the relink left out: dead ones are freed; one a material took up again meanwhile links
		// again.
		LocalVector<uint64_t> freed;
		for (KeyValue<uint64_t, HitShader *> &E : in.shaders) {
			HitShader *shader = E.value;
			if (shader->state != HitShader::STATE_LINKED || relinked.has(shader)) {
				continue;
			}
			if (shader->refs == 0) {
				freed.push_back(E.key);
			} else {
				shader->state = HitShader::STATE_READY;
				shader->group = 0;
			}
		}
		for (uint64_t key : freed) {
			_free_shader(in.shaders[key]);
			in.shaders.erase(key);
		}
		in.counters.links++;
		in.counters.relinks++;
		return;
	}
	if (p_job->result.is_valid() && rd->hit_sbt_set_pipeline(in.hit_sbt, p_job->result) == OK) {
		// The groups of a linked pipeline are the base's (the fallback, group 0) and then each library's.
		for (uint32_t i = 0; i < p_job->shaders.size(); i++) {
			p_job->shaders[i]->group = 1 + in.linked_libraries + i;
			p_job->shaders[i]->state = HitShader::STATE_LINKED;
		}
		in.linked_libraries += p_job->shaders.size();
		rd->free_rid(in.linked);
		in.linked = p_job->result;
		in.counters.links++;
	} else {
		if (p_job->result.is_valid()) {
			rd->free_rid(p_job->result);
		}
		for (HitShader *shader : p_job->shaders) {
			shader->state = HitShader::STATE_INELIGIBLE;
			shader->reason = NEXTGI_HIT_INELIGIBLE_COMPILE_FAILED;
		}
		in.tables_dirty = true;
	}
}

void NextGIHitMaterials::_start_link() {
	Internal &in = *internal;
	if (in.link_job != nullptr) {
		return;
	}
	LinkJob *job = nullptr;
	for (KeyValue<uint64_t, HitShader *> &E : in.shaders) {
		HitShader *shader = E.value;
		if (shader->state != HitShader::STATE_READY || shader->refs == 0) {
			continue;
		}
		if (job == nullptr) {
			job = memnew(LinkJob);
			job->base = in.linked;
		}
		shader->state = HitShader::STATE_LINKING;
		job->libraries.push_back(shader->library);
		job->shaders.push_back(shader);
	}
	if (job == nullptr) {
		return;
	}
	in.link_job = job;
	// Off the render thread: a link adds only the new libraries to the previous pipeline (#179).
	job->task = WorkerThreadPool::get_singleton()->add_native_task(&NextGIHitMaterials::_link_task, job, false, "NextGI hit link");
}

// The base library and every live library into a new pipeline, off the render thread. The live linked groups
// keep shading from the current pipeline until _finish_link() swaps in the new one and its table.
void NextGIHitMaterials::_start_relink() {
	Internal &in = *internal;
	LinkJob *job = memnew(LinkJob);
	job->base = in.base_library;
	job->relink = true;
	for (KeyValue<uint64_t, HitShader *> &E : in.shaders) {
		HitShader *shader = E.value;
		if (shader->refs == 0 || (shader->state != HitShader::STATE_LINKED && shader->state != HitShader::STATE_READY)) {
			continue;
		}
		if (shader->state == HitShader::STATE_READY) {
			shader->state = HitShader::STATE_LINKING;
		}
		job->libraries.push_back(shader->library);
		job->shaders.push_back(shader);
	}
	in.link_job = job;
	job->task = WorkerThreadPool::get_singleton()->add_native_task(&NextGIHitMaterials::_link_task, job, false, "NextGI hit relink");
}

// Library first: it depends on the version's shader, and linked pipelines depend on it.
void NextGIHitMaterials::_free_shader(HitShader *p_shader) {
	Internal &in = *internal;
	if (p_shader->library.is_valid()) {
		RD::get_singleton()->free_rid(p_shader->library);
		p_shader->library = RID();
	}
	if (p_shader->version.is_valid()) {
		in.material_shader.version_free(p_shader->version);
		p_shader->version = RID();
	}
	memdelete(p_shader);
}

// Shaders no material uses any more (a code change gives the shader a new serial, or its materials went
// away): those outside the pipeline are freed now; linked ones wait for a relink without them.
void NextGIHitMaterials::_release_dead_shaders() {
	Internal &in = *internal;
	LocalVector<uint64_t> freed;
	uint32_t dead_linked = 0;
	for (KeyValue<uint64_t, HitShader *> &E : in.shaders) {
		const HitShader *shader = E.value;
		if (shader->refs > 0) {
			continue;
		}
		if (shader->state == HitShader::STATE_READY || shader->state == HitShader::STATE_INELIGIBLE) {
			freed.push_back(E.key);
		} else if (shader->state == HitShader::STATE_LINKED) {
			dead_linked++;
		}
		// STATE_COMPILING and STATE_LINKING: a task still uses the shader.
	}
	for (uint64_t key : freed) {
		_free_shader(in.shaders[key]);
		in.shaders.erase(key);
	}
	in.counters.groups_dead = dead_linked;
	if (!in.relink_failed && nextgi_hit_should_relink(dead_linked, in.link_job != nullptr)) {
		_start_relink();
	}
}

bool NextGIHitMaterials::begin_frame(uint64_t p_frame) {
	Internal &in = *internal;
	in.frame = p_frame;
	if (!in.ready) {
		return false;
	}
	_poll_tasks();

	// Materials no hit record used for a while give their slots, index and shader reference back.
	LocalVector<RID> stale;
	for (const KeyValue<RID, Material> &E : in.materials) {
		if (E.value.last_frame + 120 < p_frame) {
			stale.push_back(E.key);
		}
	}
	for (const RID &rid : stale) {
		Material *material = in.materials.getptr(rid);
		_release_material_slots(*material);
		_set_material_shader(*material, nullptr);
		in.free_material_indices.push_back(material->index);
		in.materials.erase(rid);
		in.tables_dirty = true;
	}

	_release_dead_shaders();
	_start_link();

	// Only live shaders count: a dead one is waiting to be freed.
	Counters &c = in.counters;
	c.shaders = 0;
	c.groups_linked = 0;
	c.groups_pending = 0;
	c.light_skipped = 0;
	c.ineligible = 0;
	for (uint32_t i = 0; i < NEXTGI_HIT_INELIGIBLE_MAX; i++) {
		c.ineligible_reasons[i] = 0;
	}
	for (const KeyValue<uint64_t, HitShader *> &E : in.shaders) {
		const HitShader *shader = E.value;
		if (shader->refs == 0) {
			continue;
		}
		c.shaders++;
		if (shader->state == HitShader::STATE_LINKED) {
			c.groups_linked++;
		} else if (shader->state == HitShader::STATE_INELIGIBLE) {
			c.ineligible++;
			c.ineligible_reasons[shader->reason]++;
		} else {
			c.groups_pending++;
		}
		if (shader->state != HitShader::STATE_COMPILING && shader->has_light) {
			c.light_skipped++;
		}
	}
	c.materials = in.materials.size();
	for (const KeyValue<RID, Material> &E : in.materials) {
		// Shader-level reasons are counted with the shaders; these are the material's own.
		if (E.value.reason == NEXTGI_HIT_INELIGIBLE_RENDER_TARGET || E.value.reason == NEXTGI_HIT_INELIGIBLE_NOT_SPATIAL || E.value.reason == NEXTGI_HIT_INELIGIBLE_TABLE_FULL) {
			c.ineligible++;
			c.ineligible_reasons[E.value.reason]++;
		}
	}
	return true;
}

bool NextGIHitMaterials::is_ready() const {
	return internal->ready;
}

void NextGIHitMaterials::begin_records() {
	Internal &in = *internal;
	in.surfaces.clear();
	in.instance_groups.clear();
	in.instance_cards.clear();
	in.record_count = 0;
	in.counters.geometries = 0;
	in.counters.fallback_geometries = 0;
	in.counters.no_stream_geometries = 0;
	in.counters.element_data_geometries = 0;
}

// GodotNext: nextgi_world_cache (#294, #286). Extracts constant surface colour (linear albedo/emissive,
// roughness, metallic, specular) for Simplified Material mode and streamless fallback geometries without compiling
// per-material hit shaders or allocating bindless slots.
static void _nextgi_hit_fill_simplified_surface(RID p_material, uint32_t &r_packed_albedo, uint32_t &r_packed_emission, uint32_t &r_flags) {
	Color albedo_linear(0.5f, 0.5f, 0.5f, 1.0f);
	Color emission_linear(0.0f, 0.0f, 0.0f, 1.0f);
	float roughness = 1.0f;
	float metallic = 0.0f;
	float specular = 0.5f;
	MaterialStorage *storage = MaterialStorage::get_singleton();
	if (p_material.is_valid() && storage != nullptr && storage->owns_material(p_material)) {
		const MaterialStorage::ShaderData *shader_data = storage->material_get_shader_data(p_material);
		auto get_param = [&](const StringName &p_name) -> Variant {
			Variant v = storage->material_get_param(p_material, p_name);
			if (v.get_type() == Variant::NIL && shader_data != nullptr) {
				v = shader_data->get_default_parameter(p_name);
			}
			return v;
		};
		const Variant v_albedo = get_param("albedo");
		if (v_albedo.get_type() == Variant::COLOR) {
			albedo_linear = Color(v_albedo).srgb_to_linear();
		} else {
			albedo_linear = Color(0.8f, 0.8f, 0.8f, 1.0f).srgb_to_linear();
		}
		const Variant v_emission = storage->material_uses_param(p_material, "emission") ? get_param("emission") : Variant();
		if (v_emission.get_type() == Variant::COLOR) {
			const Variant v_energy = get_param("emission_energy");
			const float energy = (v_energy.get_type() == Variant::FLOAT || v_energy.get_type() == Variant::INT) ? MAX(float(v_energy), 0.0f) : 1.0f;
			const Color em = Color(v_emission).srgb_to_linear();
			emission_linear = Color(em.r * energy, em.g * energy, em.b * energy, 1.0f);
		}
		const Variant v_roughness = get_param("roughness");
		if (v_roughness.get_type() == Variant::FLOAT || v_roughness.get_type() == Variant::INT) {
			roughness = float(v_roughness);
		}
		const Variant v_metallic = get_param("metallic");
		if (v_metallic.get_type() == Variant::FLOAT || v_metallic.get_type() == Variant::INT) {
			metallic = float(v_metallic);
		}
		const Variant v_specular = get_param("specular");
		if (v_specular.get_type() == Variant::FLOAT || v_specular.get_type() == Variant::INT) {
			specular = float(v_specular);
		}
	}
	nextgi_hit_pack_simplified_surface(albedo_linear, emission_linear, roughness, metallic, specular, r_packed_albedo, r_packed_emission, r_flags);
}

void NextGIHitMaterials::add_geometry(RenderGeometryInstance *p_instance, RID p_mesh, uint32_t p_surface, uint32_t p_arena_chunk, bool p_has_stream, uint32_t p_attribute_chunk, uint32_t p_attribute_offset, bool p_multimesh_element, bool p_static_proxy) {
	Internal &in = *internal;
	RenderGeometryInstanceBase *instance = static_cast<RenderGeometryInstanceBase *>(p_instance);

	RID material_rid;
	if (instance != nullptr && instance->data != nullptr) {
		if (instance->data->material_override.is_valid()) {
			material_rid = instance->data->material_override;
		} else if (int(p_surface) < instance->data->surface_materials.size() && instance->data->surface_materials[p_surface].is_valid()) {
			material_rid = instance->data->surface_materials[p_surface];
		}
	}
	if (material_rid.is_null() && MeshStorage::get_singleton() != nullptr && p_mesh.is_valid()) {
		material_rid = MeshStorage::get_singleton()->mesh_surface_get_material(p_mesh, int(p_surface));
	}

	Internal::SurfaceRecord record;
	uint32_t group = 0;
	const uint32_t chunk_count = MeshStorage::get_singleton() != nullptr ? MeshStorage::get_singleton()->mesh_nextgi_rt_get_chunk_count() : 0u;
	if (nextgi_hit_geometry_uses_material(in.material_groups, p_has_stream, p_attribute_chunk, p_arena_chunk, chunk_count)) {
		if (material_rid.is_null()) {
			// No material anywhere: the rasterizer draws the scene shader's default material.
			material_rid = RendererSceneRenderImplementation::SceneShaderForwardClustered::get_default_material_for_nextgi();
		}
		record.attribute_chunk = p_attribute_chunk;
		record.attribute_offset = p_attribute_offset;
		record.flags = NEXTGI_HIT_SURFACE_HAS_STREAM;
		const Material *material = material_rid.is_valid() ? _get_material(material_rid, in.frame) : nullptr;
		if (material != nullptr && material->reason == NEXTGI_HIT_ELIGIBLE && material->ready_for_hits) {
			record.material = material->index;
			// A static proxy has UV0 and a tangent frame, but no authored UV2 or vertex color.
			if (material->shader != nullptr && material->shader->state == HitShader::STATE_LINKED && !(p_static_proxy && nextgi_hit_proxy_needs_fallback(material->shader->inputs))) {
				group = material->shader->group;
				// The records carry no MultiMesh element color or custom data: an element whose material reads one
				// its MultiMesh stores uses the fallback group.
				MeshStorage *mesh_storage = MeshStorage::get_singleton();
				if (p_multimesh_element && instance != nullptr && instance->data != nullptr && instance->data->base_type == RSE::INSTANCE_MULTIMESH && mesh_storage != nullptr && mesh_storage->owns_multimesh(instance->data->base)) {
					const RID multimesh = instance->data->base;
					if (nextgi_hit_element_needs_fallback(material->shader->inputs, mesh_storage->multimesh_uses_colors(multimesh), mesh_storage->multimesh_uses_custom_data(multimesh))) {
						group = 0;
						in.counters.element_data_geometries++;
					}
				}
			}
		}
	} else {
		in.counters.no_stream_geometries++;
		// GodotNext: nextgi_world_cache (#294, #286). Pack simplified surface colour into the unused
		// attribute_chunk/attribute_offset/flags words while keeping material = UINT32_MAX and group = 0.
		_nextgi_hit_fill_simplified_surface(material_rid, record.attribute_chunk, record.attribute_offset, record.flags);
	}
	in.surfaces.push_back(record);
	in.instance_groups.push_back(group);
	in.counters.geometries++;
	if (group == 0) {
		in.counters.fallback_geometries++;
	}
}

void NextGIHitMaterials::add_fallback_surfaces(uint32_t p_count) {
	Internal &in = *internal;
	for (uint32_t i = 0; i < p_count; i++) {
		in.surfaces.push_back(Internal::SurfaceRecord());
		in.instance_groups.push_back(0);
		in.counters.geometries++;
		in.counters.fallback_geometries++;
		in.counters.no_stream_geometries++;
	}
}

int64_t NextGIHitMaterials::get_fallback_range() const {
	return internal->fallback_range;
}

int64_t NextGIHitMaterials::end_instance(uint32_t p_record_index, uint32_t p_card_set, bool p_check_cards) {
	Internal &in = *internal;
	in.record_count = MAX(in.record_count, p_record_index + 1);
	if (p_card_set != UINT32_MAX && p_check_cards) {
		Internal::InstanceCards cards;
		cards.record = p_record_index;
		cards.card_set = p_card_set;
		in.instance_cards.push_back(cards);
	}
	bool all_fallback = true;
	for (uint32_t group : in.instance_groups) {
		if (group != 0) {
			all_fallback = false;
			break;
		}
	}
	if (all_fallback || in.instance_groups.size() > NEXTGI_HIT_FALLBACK_RANGE) {
		in.instance_groups.clear();
		return in.fallback_range;
	}
	const uint64_t key = nextgi_hit_group_list_key(in.instance_groups.ptr(), in.instance_groups.size());
	Internal::Range *range = in.ranges.getptr(key);
	if (range == nullptr) {
		RenderingDevice *rd = RD::get_singleton();
		Internal::Range created;
		created.range = rd->hit_sbt_range_alloc(in.hit_sbt, in.instance_groups.size());
		if (created.range == 0) {
			in.instance_groups.clear();
			return in.fallback_range;
		}
		rd->hit_sbt_range_update(in.hit_sbt, created.range, 0, Span<uint32_t>(in.instance_groups.ptr(), in.instance_groups.size()));
		in.ranges.insert(key, created);
		range = in.ranges.getptr(key);
	}
	range->frame = in.frame;
	in.instance_groups.clear();
	return range->range;
}

void NextGIHitMaterials::finish_records(uint32_t p_surface_record_count) {
	Internal &in = *internal;
	RenderingDevice *rd = RD::get_singleton();
	in.instance_groups.clear();
	// Surface records with no hit record of their own (far-field proxies) take the fallback record.
	while (in.surfaces.size() < p_surface_record_count) {
		in.surfaces.push_back(Internal::SurfaceRecord());
	}
	if (in.surfaces.size() > p_surface_record_count) {
		in.surfaces.resize(p_surface_record_count);
	}
	if (in.surfaces.is_empty()) {
		in.surfaces.push_back(Internal::SurfaceRecord());
	}
	const uint32_t bytes = in.surfaces.size() * sizeof(Internal::SurfaceRecord);
	if (in.hit_surface_buffer.is_null() || in.hit_surface_capacity < bytes) {
		if (in.hit_surface_buffer.is_valid()) {
			rd->free_rid(in.hit_surface_buffer);
		}
		in.hit_surface_capacity = MAX(bytes * 2, 1024u);
		in.hit_surface_buffer = rd->storage_buffer_create(in.hit_surface_capacity);
	}
	rd->buffer_update(in.hit_surface_buffer, 0, bytes, in.surfaces.ptr());

	// Ranges no TLAS instance used this frame go back to the table.
	LocalVector<uint64_t> stale;
	for (const KeyValue<uint64_t, Internal::Range> &E : in.ranges) {
		if (E.value.frame != in.frame) {
			stale.push_back(E.key);
		}
	}
	for (uint64_t key : stale) {
		rd->hit_sbt_range_free(in.hit_sbt, in.ranges[key].range);
		in.ranges.erase(key);
	}
	in.counters.sbt_ranges = in.ranges.size() + 1;
	_upload_material_tables();
	in.records_frame = in.frame;
}

String NextGIHitMaterials::build_hit_lighting_shader_source() {
	NextgiHitLightingShaderRD shader;
	shader.initialize(Vector<String>({ "" }));
	const RID version = shader.version_create(false);
	ERR_FAIL_COND_V(!version.is_valid(), String());
	const Vector<String> sources = shader.version_build_variant_stage_sources(version, 0);
	shader.version_free(version);
	if (sources.size() <= RenderingDevice::SHADER_STAGE_RAYGEN) {
		return String();
	}
	return sources[RenderingDevice::SHADER_STAGE_RAYGEN];
}

uint32_t NextGIHitMaterials::get_record_count() const {
	return internal->record_count;
}

bool NextGIHitMaterials::has_current_records() const {
	return internal->ready && internal->records_frame == internal->frame;
}

// GodotNext: nextgi_shadow_policy (#145). Set 0's bindings 0 to 22 (nextgi_hit_layout_inc.glsl), which the check and
// the shadow retrace bind the same way.
static void _nextgi_hit_append_scene_uniforms(NextGIRTScene *p_rt_scene, RID p_hit_surfaces, RID p_materials, RID p_texture_slots, RID p_dummy, LocalVector<RD::Uniform> &r_uniforms) {
	MaterialStorage *material_storage = MaterialStorage::get_singleton();
	MeshStorage *mesh_storage = MeshStorage::get_singleton();
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_ACCELERATION_STRUCTURE, 0, p_rt_scene->get_tlas()));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, p_rt_scene->get_instance_record_buffer()));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, p_rt_scene->get_surface_record_buffer()));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, p_hit_surfaces));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 4, p_materials));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 5, p_texture_slots));
	for (uint32_t i = 0; i < 4; i++) {
		RID chunk = mesh_storage != nullptr && i < mesh_storage->mesh_nextgi_rt_get_chunk_count() ? mesh_storage->mesh_nextgi_rt_get_chunk_buffer(i) : RID();
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 6 + i, chunk.is_valid() ? chunk : p_dummy));
	}
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 10, material_storage->global_shader_uniforms_get_storage_buffer()));
	material_storage->samplers_rd_get_default().append_uniforms(r_uniforms, 11);
}

// GodotNext: nextgi_hit_lighting (#129). Stand-in bindings 37..54 for stages that do not run hit lighting.
static void _nextgi_hit_append_hit_lighting_dummies(RID p_dummy_buffer, RID p_black_texture, RID p_dummy_rgba16f, RID p_dummy_r16f, LocalVector<RD::Uniform> &r_uniforms) {
	for (uint32_t binding = 37; binding <= 46; binding++) {
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, binding, p_dummy_buffer));
	}
	for (uint32_t binding = 47; binding <= 51; binding++) {
		r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, binding, p_black_texture));
	}
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 52, p_dummy_rgba16f));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 53, p_dummy_r16f));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 54, p_dummy_rgba16f));
}

// GodotNext: path_tracer_lights_camera (#169). Stand-in bindings 55..60 for stages other than path_tracer_hit.
static void _nextgi_hit_append_pt_extra_dummies(RID p_dummy_buffer, RID p_black_texture, RID p_white_2d_array, LocalVector<RD::Uniform> &r_uniforms) {
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 55, p_dummy_buffer));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 56, p_dummy_buffer));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 57, p_white_2d_array));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 58, p_black_texture));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 59, p_black_texture));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 60, p_black_texture));
}

// GodotNext: nextgi_world_cache (#294). Stand-in bindings 61..67 for stages other than world_cache_trace.
static void _nextgi_hit_append_world_cache_dummies(RID p_dummy_buffer, RID p_black_texture, LocalVector<RD::Uniform> &r_uniforms, RID p_wc_keys = RID(), RID p_wc_radiance = RID()) {
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 61, p_dummy_buffer));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 62, p_wc_keys.is_valid() ? p_wc_keys : p_dummy_buffer));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 63, p_wc_radiance.is_valid() ? p_wc_radiance : p_dummy_buffer));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 64, p_dummy_buffer));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 65, p_dummy_buffer));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 66, p_black_texture));
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 67, p_black_texture));
}

// Binding 68: the World Radiance Cache's probe offsets, or a black stand-in.
static void _nextgi_hit_append_wrc_offset_uniform(LocalVector<RD::Uniform> &r_uniforms, RID p_offsets = RID()) {
	const RID black_3d = TextureStorage::get_singleton()->texture_rd_get_default(TextureStorage::DEFAULT_RD_TEXTURE_3D_BLACK);
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 68, p_offsets.is_valid() ? p_offsets : black_3d));
}

void NextGIHitMaterials::run_check(NextGIRTScene *p_rt_scene, NextGISRC *p_src, float p_time) {
	Internal &in = *internal;
	if (!has_current_records() || p_rt_scene == nullptr || p_src == nullptr || !p_rt_scene->is_tlas_traceable()) {
		return;
	}
	// Every live shader compiled and linked (or ineligible), and every card captured.
	uint32_t pending = 0;
	for (const KeyValue<uint64_t, HitShader *> &E : in.shaders) {
		if (E.value->refs > 0 && E.value->state != HitShader::STATE_LINKED && E.value->state != HitShader::STATE_INELIGIBLE) {
			pending++;
		}
	}
	in.counters.check_pending_shaders = pending;
	const NextGISRC::Stats &src_stats = p_src->get_stats();
	if (pending > 0 || in.link_job != nullptr || src_stats.card_count == 0 || src_stats.captured_card_count < src_stats.card_count || in.instance_cards.is_empty()) {
		return;
	}
	if (in.counters.check_runs > 0 && in.frame < in.last_check_frame + 30) {
		return;
	}

	LocalVector<NextGIHitCheckCard> cards;
	for (const Internal::InstanceCards &instance : in.instance_cards) {
		NextGICardSet set;
		if (!p_src->copy_card_set(instance.card_set, set)) {
			continue;
		}
		for (uint32_t i = 0; i < set.card_count; i++) {
			NextGICard card;
			if (!p_src->copy_card(set.first_card + i, card)) {
				continue;
			}
			NextGIHitCheckCard check_card;
			check_card.record = instance.record;
			check_card.card = set.first_card + i;
			check_card.width = card.atlas_rect[2];
			check_card.height = card.atlas_rect[3];
			cards.push_back(check_card);
		}
	}
	LocalVector<uint32_t> jobs;
	const uint32_t samples = nextgi_hit_plan_check_jobs(cards.ptr(), cards.size(), NEXTGI_HIT_CHECK_MAX_SAMPLES, jobs);
	if (samples == 0) {
		return;
	}

	RenderingDevice *rd = RD::get_singleton();
	const RID chunk_set = MeshStorage::get_singleton()->mesh_nextgi_rt_get_chunk_set(in.base_shader_rid, 3);
	ERR_FAIL_COND(chunk_set.is_null());
	const uint32_t material_count = MIN(in.material_index_count, uint32_t(NEXTGI_HIT_CHECK_MAX_MATERIALS));
	Vector<uint8_t> zeroed;
	zeroed.resize_initialized((NEXTGI_HIT_CHECK_COUNTERS + MAX(material_count, 1u)) * sizeof(uint32_t));
	const RID counter_buffer = rd->storage_buffer_create(zeroed.size(), zeroed);
	const RID job_buffer = rd->storage_buffer_create(jobs.size() * sizeof(uint32_t), Span<uint8_t>(reinterpret_cast<const uint8_t *>(jobs.ptr()), jobs.size() * sizeof(uint32_t)));

	LocalVector<RD::Uniform> uniforms;
	// GodotNext: nextgi_shadow_policy (#145). Shared with trace_shadow_retrace().
	_nextgi_hit_append_scene_uniforms(p_rt_scene, in.hit_surface_buffer, in.material_table_buffer, in.texture_slot_buffer, in.dummy_buffer, uniforms);
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 23, p_src->get_atlas_texture(NextGISRC::ATLAS_ALBEDO)));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 24, p_src->get_atlas_texture(NextGISRC::ATLAS_NORMAL)));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 25, p_src->get_atlas_texture(NextGISRC::ATLAS_ORM)));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 26, p_src->get_atlas_texture(NextGISRC::ATLAS_DEPTH)));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 27, p_src->get_card_buffer()));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 28, job_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 29, counter_buffer));
	// GodotNext: path_tracer (#167), path_tracer_denoise (#168). The path tracer's bindings, which the check does not read.
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 30, in.path_tracer_dummy_image));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 31, in.dummy_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 32, in.dummy_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 33, in.dummy_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 34, in.dummy_buffer)); // GodotNext: nextgi_shadow_policy (#145)
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 35, in.path_tracer_dummy_image));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 36, in.path_tracer_dummy_image));
	// GodotNext: nextgi_hit_lighting (#129). Stand-ins for hit-lighting bindings 37..54.
	const RID check_black = TextureStorage::get_singleton()->texture_rd_get_default(TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
	const RID check_white_array = TextureStorage::get_singleton()->texture_rd_get_default(TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_WHITE);
	_nextgi_hit_append_hit_lighting_dummies(in.dummy_buffer, check_black, in.dummy_rgba16f_image, in.dummy_r16f_image, uniforms);
	_nextgi_hit_append_pt_extra_dummies(in.dummy_buffer, check_black, check_white_array, uniforms);
	_nextgi_hit_append_world_cache_dummies(in.dummy_buffer, check_black, uniforms);
	_nextgi_hit_append_wrc_offset_uniform(uniforms);
	const RID scene_set = rd->uniform_set_create(uniforms, in.base_shader_rid, 0);

	struct PushConstant {
		float time;
		uint32_t record_count;
		uint32_t job_count;
		uint32_t sample_count;
		uint32_t material_count;
		uint32_t flags;
		uint32_t pad0;
		uint32_t pad1;
	};
	static_assert(sizeof(PushConstant) == 32, "HitParams is 32 bytes (nextgi_hit_layout_inc.glsl).");
	PushConstant push = {};
	push.time = p_time;
	// The CPU-fed instances only: GPU-written ones (custom index past them) have no record.
	push.record_count = in.record_count;
	push.job_count = jobs.size() / 4;
	push.sample_count = samples;
	push.material_count = material_count;
	push.flags = NEXTGI_HIT_PARAMS_CAPTURE_FACING;

	if (scene_set.is_valid()) {
		rd->draw_command_begin_label("NextGI Hit Check");
		RD::RaytracingListID list = rd->raytracing_list_begin();
		rd->raytracing_list_bind_raytracing_pipeline(list, in.linked);
		rd->raytracing_list_bind_uniform_set(list, scene_set, 0);
		rd->raytracing_list_bind_uniform_set(list, in.texture_table_set, 1);
		rd->raytracing_list_bind_uniform_set(list, in.params_table_set, 2);
		rd->raytracing_list_bind_uniform_set(list, chunk_set, 3);
		rd->raytracing_list_set_push_constant(list, &push, sizeof(push));
		rd->raytracing_list_trace_rays(list, 0, in.hit_sbt, samples, 1, 1);
		rd->raytracing_list_end();
		rd->draw_command_end_label();

		const Vector<uint8_t> result = rd->buffer_get_data(counter_buffer);
		if (result.size() >= int64_t(NEXTGI_HIT_CHECK_COUNTERS * sizeof(uint32_t))) {
			const uint32_t *values = reinterpret_cast<const uint32_t *>(result.ptr());
			for (uint32_t i = 0; i < NEXTGI_HIT_CHECK_COUNTERS; i++) {
				in.counters.check[i] = values[i];
			}
			uint32_t sampled = 0;
			for (uint32_t i = 0; i < material_count && NEXTGI_HIT_CHECK_COUNTERS + i < uint32_t(result.size() / sizeof(uint32_t)); i++) {
				if (values[NEXTGI_HIT_CHECK_COUNTERS + i] > 0) {
					sampled++;
				}
			}
			in.counters.check_materials = sampled;
			in.counters.check_runs++;
			in.last_check_frame = in.frame;
		}
		rd->free_rid(scene_set);
	}
	rd->free_rid(job_buffer);
	rd->free_rid(counter_buffer);
}

// GodotNext: path_tracer (#167)
bool NextGIHitMaterials::has_path_tracer_raygen() const {
	return internal->ready && internal->path_tracer_raygen;
}

bool NextGIHitMaterials::can_trace_path_tracer() const {
	return has_path_tracer_raygen() && is_ready() && has_current_records() && internal->linked.is_valid() && internal->hit_surface_buffer.is_valid() && internal->material_table_buffer.is_valid() && internal->texture_slot_buffer.is_valid();
}

uint64_t NextGIHitMaterials::get_pipeline_serial() const {
	return internal->counters.links + (internal->counters.relinks << 32u);
}

bool NextGIHitMaterials::trace_path_tracer(NextGIRTScene *p_rt_scene, const NextGIHitPathTrace &p_trace) {
	Internal &in = *internal;
	if (!can_trace_path_tracer() || p_rt_scene == nullptr || !p_rt_scene->is_tlas_traceable() || p_trace.width == 0 || p_trace.height == 0) {
		return false;
	}
	if (!p_trace.accumulation.is_valid() || !p_trace.params.is_valid() || !p_trace.lights.is_valid() || !p_trace.materials.is_valid()) {
		return false;
	}
	RenderingDevice *rd = RD::get_singleton();
	MaterialStorage *material_storage = MaterialStorage::get_singleton();
	MeshStorage *mesh_storage = MeshStorage::get_singleton();
	TextureStorage *texture_storage = TextureStorage::get_singleton();
	const RID black = texture_storage->texture_rd_get_default(TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
	const RID white_array = texture_storage->texture_rd_get_default(TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_WHITE);
	const RID tlas = p_trace.tlas_override.is_valid() ? p_trace.tlas_override : p_rt_scene->get_tlas();
	const RID records = p_trace.records_override.is_valid() ? p_trace.records_override : p_rt_scene->get_instance_record_buffer();
	const RID surface_records = p_rt_scene->get_surface_record_buffer();

	LocalVector<RD::Uniform> uniforms;
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_ACCELERATION_STRUCTURE, 0, tlas));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, records.is_valid() ? records : in.dummy_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, surface_records.is_valid() ? surface_records : in.dummy_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, in.hit_surface_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 4, in.material_table_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 5, in.texture_slot_buffer));
	for (uint32_t i = 0; i < 4; i++) {
		RID chunk = mesh_storage != nullptr && i < mesh_storage->mesh_nextgi_rt_get_chunk_count() ? mesh_storage->mesh_nextgi_rt_get_chunk_buffer(i) : RID();
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 6 + i, chunk.is_valid() ? chunk : in.dummy_buffer));
	}
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 10, material_storage->global_shader_uniforms_get_storage_buffer()));
	material_storage->samplers_rd_get_default().append_uniforms(uniforms, 11);
	// The check's bindings, which the path tracer does not read.
	for (uint32_t binding = 23; binding <= 26; binding++) {
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, binding, black));
	}
	for (uint32_t binding = 27; binding <= 29; binding++) {
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, binding, in.dummy_buffer));
	}
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 30, p_trace.accumulation));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 31, p_trace.params));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 32, p_trace.lights));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 33, p_trace.materials));
	// GodotNext: nextgi_shadow_policy (#145). The shadow retrace's records, which the path tracer does not read.
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 34, in.dummy_buffer));
	// GodotNext: path_tracer_denoise (#168). First-hit albedo and normal guides.
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 35, p_trace.guide_albedo.is_valid() ? p_trace.guide_albedo : in.path_tracer_dummy_image));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 36, p_trace.guide_normal.is_valid() ? p_trace.guide_normal : in.path_tracer_dummy_image));
	// GodotNext: nextgi_hit_lighting (#129). Stand-ins for hit-lighting bindings 37..54.
	_nextgi_hit_append_hit_lighting_dummies(in.dummy_buffer, black, in.dummy_rgba16f_image, in.dummy_r16f_image, uniforms);
	// GodotNext: path_tracer_lights_camera (#169). Sky CDF, FogVolumes, IES/area/projector atlases and sky octmap.
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 55, p_trace.sky_cdf.is_valid() ? p_trace.sky_cdf : in.dummy_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 56, p_trace.fog_volumes.is_valid() ? p_trace.fog_volumes : in.dummy_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 57, p_trace.ies_atlas.is_valid() ? p_trace.ies_atlas : white_array));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 58, p_trace.area_atlas.is_valid() ? p_trace.area_atlas : black));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 59, p_trace.projector_atlas.is_valid() ? p_trace.projector_atlas : black));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 60, p_trace.sky_octmap.is_valid() ? p_trace.sky_octmap : black));
	_nextgi_hit_append_world_cache_dummies(in.dummy_buffer, black, uniforms);
	_nextgi_hit_append_wrc_offset_uniform(uniforms);
	const RID chunk_set = MeshStorage::get_singleton()->mesh_nextgi_rt_get_chunk_set(in.base_shader_rid, 3);
	ERR_FAIL_COND_V(chunk_set.is_null(), false);
	const RID scene_set = rd->uniform_set_create(uniforms, in.base_shader_rid, 0);
	ERR_FAIL_COND_V(scene_set.is_null(), false);

	struct PushConstant {
		float time;
		uint32_t record_count;
		uint32_t job_count;
		uint32_t sample_count;
		uint32_t material_count;
		uint32_t flags;
		uint32_t pad0;
		uint32_t pad1;
	};
	static_assert(sizeof(PushConstant) == 32, "HitParams is 32 bytes (nextgi_hit_layout_inc.glsl).");
	PushConstant push = {};
	push.time = p_trace.time;
	// The CPU-fed instances only: GPU-written ones (custom index past them) have no record.
	push.record_count = p_trace.record_count_override > 0 ? p_trace.record_count_override : in.record_count;
	push.material_count = in.material_index_count;

	rd->draw_command_begin_label("Path Tracer (hit groups)");
	RD::RaytracingListID list = rd->raytracing_list_begin();
	rd->raytracing_list_bind_raytracing_pipeline(list, in.linked);
	rd->raytracing_list_bind_uniform_set(list, scene_set, 0);
	rd->raytracing_list_bind_uniform_set(list, in.texture_table_set, 1);
	rd->raytracing_list_bind_uniform_set(list, in.params_table_set, 2);
	rd->raytracing_list_bind_uniform_set(list, chunk_set, 3);
	rd->raytracing_list_set_push_constant(list, &push, sizeof(push));
	rd->raytracing_list_trace_rays(list, NEXTGI_HIT_RAYGEN_PATH_TRACER, in.hit_sbt, p_trace.width, p_trace.height, 1);
	rd->raytracing_list_end();
	rd->draw_command_end_label();
	rd->free_rid(scene_set);
	return true;
}

// GodotNext: nextgi_shadow_policy (#145). The retrace evaluates the materials' any-hit stages: none exist without
// material groups (Simplified Material, #286), where NextGI never asks for it.
bool NextGIHitMaterials::trace_shadow_retrace(NextGIRTScene *p_rt_scene, RID p_records, uint32_t p_capacity, float p_time) {
	Internal &in = *internal;
	if (!in.material_groups || !has_current_records() || p_rt_scene == nullptr || !p_rt_scene->is_tlas_traceable() || p_records.is_null() || p_capacity == 0) {
		return false;
	}
	RenderingDevice *rd = RD::get_singleton();
	TextureStorage *texture_storage = TextureStorage::get_singleton();
	ERR_FAIL_COND_V(rd == nullptr || texture_storage == nullptr, false);
	// The check's bindings (23 to 29) and the path tracer's (30 to 33, #167) are not read: any resource will do.
	const RID texture = texture_storage->texture_rd_get_default(TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
	LocalVector<RD::Uniform> uniforms;
	_nextgi_hit_append_scene_uniforms(p_rt_scene, in.hit_surface_buffer, in.material_table_buffer, in.texture_slot_buffer, in.dummy_buffer, uniforms);
	for (uint32_t i = 0; i < 4; i++) {
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 23 + i, texture));
	}
	for (uint32_t i = 0; i < 3; i++) {
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 27 + i, in.dummy_buffer));
	}
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 30, in.path_tracer_dummy_image));
	for (uint32_t i = 0; i < 3; i++) {
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 31 + i, in.dummy_buffer));
	}
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 34, p_records));
	// GodotNext: path_tracer_denoise (#168). Stand-ins for the path tracer's guide images.
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 35, in.path_tracer_dummy_image));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 36, in.path_tracer_dummy_image));
	// GodotNext: nextgi_hit_lighting (#129). Stand-ins for hit-lighting bindings 37..54.
	const RID check_black = TextureStorage::get_singleton()->texture_rd_get_default(TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
	const RID check_white_array = TextureStorage::get_singleton()->texture_rd_get_default(TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_WHITE);
	_nextgi_hit_append_hit_lighting_dummies(in.dummy_buffer, check_black, in.dummy_rgba16f_image, in.dummy_r16f_image, uniforms);
	_nextgi_hit_append_pt_extra_dummies(in.dummy_buffer, check_black, check_white_array, uniforms);
	_nextgi_hit_append_world_cache_dummies(in.dummy_buffer, check_black, uniforms);
	_nextgi_hit_append_wrc_offset_uniform(uniforms);
	const RID chunk_set = MeshStorage::get_singleton()->mesh_nextgi_rt_get_chunk_set(in.base_shader_rid, 3);
	ERR_FAIL_COND_V(chunk_set.is_null(), false);
	const RID scene_set = rd->uniform_set_create(uniforms, in.base_shader_rid, 0);
	ERR_FAIL_COND_V(scene_set.is_null(), false);

	struct PushConstant {
		float time;
		uint32_t record_count;
		uint32_t job_count;
		uint32_t sample_count;
		uint32_t material_count;
		uint32_t flags;
		uint32_t pad0;
		uint32_t pad1;
	};
	static_assert(sizeof(PushConstant) == 32, "HitParams is 32 bytes (nextgi_hit_layout_inc.glsl).");
	PushConstant push = {};
	push.time = p_time;
	push.record_count = in.record_count;
	push.material_count = in.material_index_count;
	push.flags = NEXTGI_HIT_PARAMS_SHADOW_RETRACE;

	// A fixed launch: the records appended this frame are on the GPU only, and records past them return at once.
	// The check's ray generation stage, which the flag turns into the retrace.
	rd->draw_command_begin_label("NextGI Shadow Retrace");
	RD::RaytracingListID list = rd->raytracing_list_begin();
	rd->raytracing_list_bind_raytracing_pipeline(list, in.linked);
	rd->raytracing_list_bind_uniform_set(list, scene_set, 0);
	rd->raytracing_list_bind_uniform_set(list, in.texture_table_set, 1);
	rd->raytracing_list_bind_uniform_set(list, in.params_table_set, 2);
	rd->raytracing_list_bind_uniform_set(list, chunk_set, 3);
	rd->raytracing_list_set_push_constant(list, &push, sizeof(push));
	rd->raytracing_list_trace_rays(list, NEXTGI_HIT_RAYGEN_CHECK, in.hit_sbt, p_capacity, 1, 1);
	rd->raytracing_list_end();
	rd->draw_command_end_label();
	rd->free_rid(scene_set);
	in.counters.shadow_retrace_dispatches++;
	return true;
}

// GodotNext: nextgi_hit_lighting (#129)
bool NextGIHitMaterials::has_hit_lighting_raygen() const {
	return internal->ready && internal->hit_lighting_raygen;
}

bool NextGIHitMaterials::has_hit_lighting_ser() const {
	return internal->ready && internal->hit_lighting_ser;
}

const char *NextGIHitMaterials::get_hit_lighting_ser_mode() const {
	return internal->ready ? internal->hit_lighting_ser_mode : "NONE";
}

bool NextGIHitMaterials::can_trace_hit_lighting() const {
	return has_hit_lighting_raygen() && is_ready() && has_current_records() && internal->linked.is_valid() &&
			internal->hit_surface_buffer.is_valid() && internal->material_table_buffer.is_valid() && internal->texture_slot_buffer.is_valid();
}

RID NextGIHitMaterials::get_hit_surface_buffer() const {
	return internal != nullptr ? internal->hit_surface_buffer : RID();
}

RID NextGIHitMaterials::get_material_table_buffer() const {
	return internal != nullptr ? internal->material_table_buffer : RID();
}

uint32_t NextGIHitMaterials::get_material_count() const {
	return internal != nullptr ? internal->material_index_count : 0u;
}

bool NextGIHitMaterials::trace_hit_lighting(NextGIRTScene *p_rt_scene, const NextGIHitLightTrace &p_trace) {
	Internal &in = *internal;
	if (!can_trace_hit_lighting() || p_rt_scene == nullptr || !p_rt_scene->is_tlas_traceable() || p_trace.max_rays == 0) {
		return false;
	}
	if (p_trace.params.is_null() || p_trace.records.is_null() || p_trace.sorted_indices.is_null() ||
			p_trace.lights.is_null() || p_trace.light_grid.is_null() || p_trace.counters.is_null() ||
			p_trace.reflection_out.is_null()) {
		return false;
	}
	RenderingDevice *rd = RD::get_singleton();
	TextureStorage *texture_storage = TextureStorage::get_singleton();
	ERR_FAIL_COND_V(rd == nullptr || texture_storage == nullptr, false);
	const RID black = texture_storage->texture_rd_get_default(TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
	const RID shadow_instances = p_rt_scene->get_shadow_instance_buffer();
	const RID shadow_alpha = p_rt_scene->get_shadow_alpha_buffer();

	LocalVector<RD::Uniform> uniforms;
	_nextgi_hit_append_scene_uniforms(p_rt_scene, in.hit_surface_buffer, in.material_table_buffer, in.texture_slot_buffer, in.dummy_buffer, uniforms);
	// Bindings 23..29: reuse binding 26 (SRC material depth) and binding 27 (SRC cards) for D6 indirect lookup.
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 23, black));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 24, black));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 25, black));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 26, p_trace.src_material_depth.is_valid() ? p_trace.src_material_depth : black));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 27, p_trace.src_cards.is_valid() ? p_trace.src_cards : in.dummy_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 28, in.dummy_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 29, in.dummy_buffer));
	// Bindings 30..36: path tracer & shadow retrace stand-ins.
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 30, in.path_tracer_dummy_image));
	for (uint32_t binding = 31; binding <= 34; binding++) {
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, binding, in.dummy_buffer));
	}
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 35, in.path_tracer_dummy_image));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 36, in.path_tracer_dummy_image));
	// Bindings 37..54: Hit lighting resources.
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 37, p_trace.params));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 38, p_trace.records));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 39, p_trace.sorted_indices));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 40, p_trace.lights));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 41, p_trace.light_grid));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 42, p_trace.counters));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 43, shadow_instances.is_valid() ? shadow_instances : in.dummy_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 44, shadow_alpha.is_valid() ? shadow_alpha : in.dummy_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 45, p_trace.src_card_sets.is_valid() ? p_trace.src_card_sets : in.dummy_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 46, p_trace.src_page_rects.is_valid() ? p_trace.src_page_rects : in.dummy_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 47, p_trace.src_indirect.is_valid() ? p_trace.src_indirect : black));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 48, p_trace.wrc_radiance.is_valid() ? p_trace.wrc_radiance : black));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 49, p_trace.wrc_visibility.is_valid() ? p_trace.wrc_visibility : black));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 50, p_trace.sky.is_valid() ? p_trace.sky : black));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 51, p_trace.blue_noise.is_valid() ? p_trace.blue_noise : black));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 52, p_trace.reflection_out));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 53, p_trace.hit_distance_out.is_valid() ? p_trace.hit_distance_out : in.dummy_r16f_image));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 54, p_trace.debug_out.is_valid() ? p_trace.debug_out : in.dummy_rgba16f_image));
	// GodotNext: path_tracer_lights_camera (#169). Stand-ins for bindings 55..60.
	const RID white_array = texture_storage->texture_rd_get_default(TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_WHITE);
	_nextgi_hit_append_pt_extra_dummies(in.dummy_buffer, black, white_array, uniforms);
	// GodotNext: nextgi_world_cache (#294). Bind real World Cache buffers when active for indirect fallback.
	_nextgi_hit_append_world_cache_dummies(in.dummy_buffer, black, uniforms, p_trace.wc_keys, p_trace.wc_radiance);
	_nextgi_hit_append_wrc_offset_uniform(uniforms, p_trace.wrc_offsets);

	const RID chunk_set = MeshStorage::get_singleton()->mesh_nextgi_rt_get_chunk_set(in.base_shader_rid, 3);
	ERR_FAIL_COND_V(chunk_set.is_null(), false);
	const RID scene_set = rd->uniform_set_create(uniforms, in.base_shader_rid, 0);
	ERR_FAIL_COND_V(scene_set.is_null(), false);

	struct PushConstant {
		float time;
		uint32_t record_count;
		uint32_t job_count;
		uint32_t sample_count;
		uint32_t material_count;
		uint32_t flags;
		uint32_t pad0;
		uint32_t pad1;
	};
	static_assert(sizeof(PushConstant) == 32, "HitParams is 32 bytes (nextgi_hit_layout_inc.glsl).");
	PushConstant push = {};
	push.time = p_trace.time;
	push.record_count = in.record_count;
	push.material_count = in.material_index_count;
	push.flags = NEXTGI_HIT_PARAMS_GEOMETRY_IDS | (p_trace.gi_pass ? uint32_t(NEXTGI_HIT_PARAMS_GI_LIGHTING) : 0u);

	const char *label = p_trace.gi_pass ? "NextGI Hit Lighting GI" : "NextGI Hit Lighting";
	rd->draw_command_begin_label(Span<char>(label, strlen(label)));
	RD::RaytracingListID list = rd->raytracing_list_begin();
	rd->raytracing_list_bind_raytracing_pipeline(list, in.linked);
	rd->raytracing_list_bind_uniform_set(list, scene_set, 0);
	rd->raytracing_list_bind_uniform_set(list, in.texture_table_set, 1);
	rd->raytracing_list_bind_uniform_set(list, in.params_table_set, 2);
	rd->raytracing_list_bind_uniform_set(list, chunk_set, 3);
	rd->raytracing_list_set_push_constant(list, &push, sizeof(push));
	if (p_trace.indirect_buffer.is_valid() && rd->has_feature(RD::SUPPORTS_RAYTRACING_TRACE_RAYS_INDIRECT)) {
		rd->raytracing_list_trace_rays_indirect(list, NEXTGI_HIT_RAYGEN_HIT_LIGHTING, in.hit_sbt, p_trace.indirect_buffer, p_trace.indirect_offset);
	} else {
		rd->raytracing_list_trace_rays(list, NEXTGI_HIT_RAYGEN_HIT_LIGHTING, in.hit_sbt, p_trace.max_rays, 1, 1);
	}
	rd->raytracing_list_end();
	rd->draw_command_end_label();
	rd->free_rid(scene_set);
	return true;
}

// GodotNext: nextgi_world_cache (#294)
bool NextGIHitMaterials::has_world_cache_raygen() const {
	return internal->ready && internal->world_cache_raygen;
}

bool NextGIHitMaterials::can_trace_world_cache() const {
	return has_world_cache_raygen() && is_ready() && has_current_records() && internal->linked.is_valid() &&
			internal->hit_surface_buffer.is_valid() && internal->material_table_buffer.is_valid() && internal->texture_slot_buffer.is_valid();
}

bool NextGIHitMaterials::trace_world_cache(NextGIRTScene *p_rt_scene, const NextGIHitWorldCacheTrace &p_trace) {
	Internal &in = *internal;
	if (!can_trace_world_cache() || p_rt_scene == nullptr || !p_rt_scene->is_tlas_traceable() || p_trace.grid_w == 0 || p_trace.grid_h == 0) {
		return false;
	}
	if (p_trace.params.is_null() || p_trace.keys.is_null() || p_trace.radiance.is_null() ||
			p_trace.accum.is_null() || p_trace.counters.is_null() || p_trace.lights.is_null() ||
			p_trace.light_grid.is_null() || p_trace.depth.is_null() || p_trace.normal_roughness.is_null()) {
		return false;
	}
	RenderingDevice *rd = RD::get_singleton();
	TextureStorage *texture_storage = TextureStorage::get_singleton();
	ERR_FAIL_COND_V(rd == nullptr || texture_storage == nullptr, false);
	const RID black = texture_storage->texture_rd_get_default(TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
	const RID white_array = texture_storage->texture_rd_get_default(TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_WHITE);
	const RID shadow_instances = p_rt_scene->get_shadow_instance_buffer();
	const RID shadow_alpha = p_rt_scene->get_shadow_alpha_buffer();

	LocalVector<RD::Uniform> uniforms;
	_nextgi_hit_append_scene_uniforms(p_rt_scene, in.hit_surface_buffer, in.material_table_buffer, in.texture_slot_buffer, in.dummy_buffer, uniforms);
	// Bindings 23..36: check, path tracer, and shadow retrace stand-ins.
	for (uint32_t binding = 23; binding <= 26; binding++) {
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, binding, black));
	}
	for (uint32_t binding = 27; binding <= 29; binding++) {
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, binding, in.dummy_buffer));
	}
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 30, in.path_tracer_dummy_image));
	for (uint32_t binding = 31; binding <= 34; binding++) {
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, binding, in.dummy_buffer));
	}
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 35, in.path_tracer_dummy_image));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 36, in.path_tracer_dummy_image));
	// Bindings 37..54: reuse world light grid (40, 41), #145 shadow policy tables (43, 44), sky (50), blue noise (51).
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 37, in.dummy_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 38, in.dummy_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 39, in.dummy_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 40, p_trace.lights));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 41, p_trace.light_grid));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 42, in.dummy_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 43, shadow_instances.is_valid() ? shadow_instances : in.dummy_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 44, shadow_alpha.is_valid() ? shadow_alpha : in.dummy_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 45, in.dummy_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 46, in.dummy_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 47, black));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 48, black));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 49, black));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 50, p_trace.sky.is_valid() ? p_trace.sky : black));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 51, p_trace.blue_noise.is_valid() ? p_trace.blue_noise : black));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 52, in.dummy_rgba16f_image));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 53, in.dummy_r16f_image));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 54, in.dummy_rgba16f_image));
	// Bindings 55..60: path tracer extra stand-ins.
	_nextgi_hit_append_pt_extra_dummies(in.dummy_buffer, black, white_array, uniforms);
	// Bindings 61..67: World Cache resources.
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 61, p_trace.params));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 62, p_trace.keys));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 63, p_trace.radiance));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 64, p_trace.accum));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 65, p_trace.counters));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 66, p_trace.depth));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 67, p_trace.normal_roughness));
	_nextgi_hit_append_wrc_offset_uniform(uniforms);

	const RID chunk_set = MeshStorage::get_singleton()->mesh_nextgi_rt_get_chunk_set(in.base_shader_rid, 3);
	ERR_FAIL_COND_V(chunk_set.is_null(), false);
	const RID scene_set = rd->uniform_set_create(uniforms, in.base_shader_rid, 0);
	ERR_FAIL_COND_V(scene_set.is_null(), false);

	struct PushConstant {
		float time;
		uint32_t record_count;
		uint32_t job_count;
		uint32_t sample_count;
		uint32_t material_count;
		uint32_t flags;
		uint32_t pad0;
		uint32_t pad1;
	};
	static_assert(sizeof(PushConstant) == 32, "HitParams is 32 bytes (nextgi_hit_layout_inc.glsl).");
	PushConstant push = {};
	push.time = p_trace.time;
	push.record_count = in.record_count;
	push.material_count = in.material_index_count;

	rd->draw_command_begin_label("NextGI World Cache Trace");
	RD::RaytracingListID list = rd->raytracing_list_begin();
	rd->raytracing_list_bind_raytracing_pipeline(list, in.linked);
	rd->raytracing_list_bind_uniform_set(list, scene_set, 0);
	rd->raytracing_list_bind_uniform_set(list, in.texture_table_set, 1);
	rd->raytracing_list_bind_uniform_set(list, in.params_table_set, 2);
	rd->raytracing_list_bind_uniform_set(list, chunk_set, 3);
	rd->raytracing_list_set_push_constant(list, &push, sizeof(push));
	rd->raytracing_list_trace_rays(list, NEXTGI_HIT_RAYGEN_WORLD_CACHE, in.hit_sbt, p_trace.grid_w, p_trace.grid_h, 1);
	rd->raytracing_list_end();
	rd->draw_command_end_label();
	rd->free_rid(scene_set);
	return true;
}

// GodotNext: nextgi_hit_discard (#304)
NextGIShadowRetraceVerdict nextgi_hit_shadow_retrace_verdict(bool p_material_groups, bool p_seen, bool p_compiling, bool p_eligible, bool p_any_hit) {
	// Simplified Material (#286): no material compiles a hit group, so nothing can evaluate the shader's alpha.
	if (!p_material_groups) {
		return NEXTGI_SHADOW_VERDICT_OPAQUE;
	}
	if (!p_seen || p_compiling) {
		return NEXTGI_SHADOW_VERDICT_UNKNOWN;
	}
	return p_eligible && p_any_hit ? NEXTGI_SHADOW_VERDICT_RETRACE : NEXTGI_SHADOW_VERDICT_OPAQUE;
}

// GodotNext: nextgi_shadow_policy (#145)
NextGIShadowRetraceVerdict NextGIHitMaterials::get_shadow_retrace_verdict(uint64_t p_serial) const {
	HitShader *const *shader = internal->shaders.getptr(p_serial);
	const bool seen = shader != nullptr;
	const bool compiling = seen && (*shader)->state == HitShader::STATE_COMPILING;
	// The compile task writes the reason and any_hit: read them only once the shader has left STATE_COMPILING.
	const bool done = seen && !compiling;
	return nextgi_hit_shadow_retrace_verdict(internal->material_groups, seen, compiling, done && (*shader)->state != HitShader::STATE_INELIGIBLE, done && (*shader)->any_hit);
}

// GodotNext: nextgi_shadow_policy (#145). Notify the shared texture table latch when the RT scene releases slots.
void NextGIHitMaterials::notify_shared_texture_slot_released() {
	if (internal == nullptr || !internal->texture_table_shared) {
		return;
	}
	RenderingDevice *rd = RD::get_singleton();
	if (rd != nullptr) {
		internal->texture_table_latch.released(internal->frame, rd->get_frame_delay());
	}
}

const NextGIHitMaterials::Counters &NextGIHitMaterials::get_counters() const {
	return internal->counters;
}

void NextGIHitMaterials::fill_counters(Dictionary &r_counters) const {
	const Counters &c = internal->counters;
	r_counters["hit_material_groups"] = int64_t(internal->material_groups ? 1 : 0);
	r_counters["hit_shaders"] = int64_t(c.shaders);
	r_counters["hit_groups_linked"] = int64_t(c.groups_linked);
	r_counters["hit_groups_pending"] = int64_t(c.groups_pending);
	r_counters["hit_ineligible"] = int64_t(c.ineligible);
	for (uint32_t i = 1; i < NEXTGI_HIT_INELIGIBLE_MAX; i++) {
		r_counters[String("hit_ineligible_") + String(nextgi_hit_ineligible_name(NextGIHitIneligible(i))).to_lower()] = int64_t(c.ineligible_reasons[i]);
	}
	r_counters["hit_light_skipped"] = int64_t(c.light_skipped);
	r_counters["hit_materials"] = int64_t(c.materials);
	r_counters["hit_geometries"] = int64_t(c.geometries);
	r_counters["hit_fallback_geometries"] = int64_t(c.fallback_geometries);
	r_counters["hit_no_stream_geometries"] = int64_t(c.no_stream_geometries);
	r_counters["hit_element_data_geometries"] = int64_t(c.element_data_geometries);
	r_counters["hit_groups_dead"] = int64_t(c.groups_dead);
	r_counters["hit_relinks"] = int64_t(c.relinks);
	r_counters["hit_sbt_ranges"] = int64_t(c.sbt_ranges);
	r_counters["hit_links"] = int64_t(c.links);
	r_counters["hit_shadow_retrace_dispatches"] = int64_t(c.shadow_retrace_dispatches); // GodotNext: nextgi_shadow_policy (#145)
	r_counters["hit_group_add_ms_last"] = c.group_add_ms_last;
	r_counters["hit_group_add_ms_max"] = c.group_add_ms_max;
	r_counters["hit_link_ms_last"] = c.link_ms_last;
	r_counters["hit_link_ms_max"] = c.link_ms_max;
	r_counters["hit_check_runs"] = int64_t(c.check_runs);
	for (uint32_t i = 0; i < NEXTGI_HIT_CHECK_COUNTER_MAX; i++) {
		r_counters[String("hit_check_") + nextgi_hit_check_counter_name(NextGIHitCheckCounter(i))] = int64_t(c.check[i]);
	}
	r_counters["hit_check_materials"] = int64_t(c.check_materials);
	r_counters["hit_check_pending_shaders"] = int64_t(c.check_pending_shaders);
	// GodotNext: nextgi_hit_lighting (#129)
	r_counters["hit_lighting_raygen"] = internal->hit_lighting_raygen;
	r_counters["hit_lighting_ser"] = internal->hit_lighting_ser;
	r_counters["hit_lighting_ser_mode"] = String(internal->hit_lighting_ser_mode);
	// GodotNext: nextgi_world_cache (#294)
	r_counters["hit_world_cache_raygen"] = internal->world_cache_raygen;
}

NextGIHitMaterials::NextGIHitMaterials(bool p_material_groups, RID p_texture_table, bool p_world_cache_raygen) {
	internal = memnew(Internal);
	internal->material_groups = p_material_groups;
	internal->world_cache_raygen_requested = p_world_cache_raygen;
	if (singleton == nullptr) {
		singleton = this;
	}
	// GodotNext: nextgi_shadow_policy (#145)
	internal->texture_table = p_texture_table;
	internal->texture_table_shared = p_texture_table.is_valid();
	internal->ready = _initialize();
}

NextGIHitMaterials::~NextGIHitMaterials() {
	Internal &in = *internal;
	RenderingDevice *rd = RD::get_singleton();
	WorkerThreadPool *pool = WorkerThreadPool::get_singleton();
	if (in.link_job != nullptr) {
		pool->wait_for_task_completion(in.link_job->task);
		if (in.link_job->result.is_valid() && rd != nullptr) {
			rd->free_rid(in.link_job->result);
		}
		memdelete(in.link_job);
		in.link_job = nullptr;
	}
	for (KeyValue<uint64_t, HitShader *> &E : in.shaders) {
		if (E.value->task != WorkerThreadPool::INVALID_TASK_ID) {
			pool->wait_for_task_completion(E.value->task);
			E.value->task = WorkerThreadPool::INVALID_TASK_ID;
		}
	}
	if (rd != nullptr) {
		for (KeyValue<RID, Material> &E : in.materials) {
			_release_material_slots(E.value);
		}
		in.materials.clear();
		// The table first: it depends on the linked pipeline, which depends on the libraries.
		if (in.hit_sbt.is_valid()) {
			rd->free_rid(in.hit_sbt);
		}
		if (in.linked.is_valid()) {
			rd->free_rid(in.linked);
		}
		for (KeyValue<uint64_t, HitShader *> &E : in.shaders) {
			if (E.value->library.is_valid()) {
				rd->free_rid(E.value->library);
			}
		}
		if (in.base_library.is_valid()) {
			rd->free_rid(in.base_library);
		}
		// GodotNext: nextgi_shadow_policy (#145). A shared texture table stays with its owner.
		const RID buffers[] = { in.texture_table_set, in.params_table_set, in.texture_table_shared ? RID() : in.texture_table, in.params_table, in.material_table_buffer, in.texture_slot_buffer, in.hit_surface_buffer, in.dummy_buffer, in.path_tracer_dummy_image, in.dummy_rgba16f_image, in.dummy_r16f_image };
		for (const RID &rid : buffers) {
			if (rid.is_valid()) {
				rd->free_rid(rid);
			}
		}
	}
	for (KeyValue<uint64_t, HitShader *> &E : in.shaders) {
		if (E.value->version.is_valid()) {
			in.material_shader.version_free(E.value->version);
		}
		memdelete(E.value);
	}
	in.shaders.clear();
	if (in.base_version.is_valid()) {
		in.base_shader.version_free(in.base_version);
	}
	// GodotNext: path_tracer (#167)
	if (in.path_tracer_version.is_valid()) {
		in.path_tracer_shader.version_free(in.path_tracer_version);
	}
	// GodotNext: nextgi_hit_lighting (#129)
	if (in.hit_lighting_version.is_valid()) {
		in.hit_lighting_shader.version_free(in.hit_lighting_version);
	}
	// GodotNext: nextgi_world_cache (#294)
	if (in.world_cache_version.is_valid()) {
		in.world_cache_shader.version_free(in.world_cache_version);
	}
	memdelete(internal);
	internal = nullptr;
	if (singleton == this) {
		singleton = nullptr;
	}
}

} // namespace RendererRD

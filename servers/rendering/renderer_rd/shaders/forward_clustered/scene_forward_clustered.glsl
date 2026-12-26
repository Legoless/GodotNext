/**************************************************************************/
/*  scene_forward_clustered.glsl                                          */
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

#[vertex]

#version 450

#VERSION_DEFINES

/* Include half precision types. */
#include "../half_inc.glsl"
#include "scene_forward_clustered_inc.glsl"

#define SHADER_IS_SRGB false
#define SHADER_SPACE_FAR 0.0

#ifdef USE_MULTIVIEW
#define OUTPUT_IS_MULTIVIEW true
#else
#define OUTPUT_IS_MULTIVIEW false
#endif

/* INPUT ATTRIBS */

#ifdef MODE_VISIBILITY_RESOLVE

#ifdef MATERIAL_UNIFORMS_USED
/* clang-format off */
layout(set = MATERIAL_UNIFORM_SET, binding = 0, std140) uniform MaterialUniforms {
#MATERIAL_UNIFORMS
} material;
/* clang-format on */
#endif

invariant gl_Position;

#GLOBALS

void main() {
	uint packed_tile = nextgeo_tile_list.data[resolve_push.tile_list_base + uint(gl_InstanceIndex)];
	uvec2 tile = uvec2(packed_tile & 0xFFFFu, packed_tile >> 16u);
	const uvec2 quad_corners[6] = uvec2[6](
			uvec2(0u, 0u),
			uvec2(1u, 0u),
			uvec2(1u, 1u),
			uvec2(0u, 0u),
			uvec2(1u, 1u),
			uvec2(0u, 1u));
	uvec2 corner = quad_corners[uint(gl_VertexIndex) % 6u];
	vec2 min_px = vec2(tile * 8u);
	vec2 max_px = min(min_px + vec2(8.0), scene_data_block.data.viewport_size);
	vec2 px = mix(min_px, max_px, vec2(corner));
	gl_Position = vec4(px * scene_data_block.data.screen_pixel_size * 2.0 - 1.0, resolve_push.bucket_depth, 1.0);
}

#else

// Always contains vertex position in XYZ, can contain tangent angle in W.
layout(location = 0) in vec4 vertex_angle_attrib;

//only for pure render depth when normal is not used

#if defined(NORMAL_USED) || defined(TANGENT_USED)
// Contains Normal/Axis in RG, can contain tangent in BA.
layout(location = 1) in vec4 axis_tangent_attrib;
#endif

// Location 2 is unused.

#if defined(COLOR_USED)
layout(location = 3) in vec4 color_attrib;
#endif

#ifdef UV_USED
layout(location = 4) in vec2 uv_attrib;
#endif

#if defined(UV2_USED) || defined(USE_LIGHTMAP) || defined(MODE_RENDER_MATERIAL)
layout(location = 5) in vec2 uv2_attrib;
#endif

#if defined(CUSTOM0_USED)
layout(location = 6) in vec4 custom0_attrib;
#endif

#if defined(CUSTOM1_USED)
layout(location = 7) in vec4 custom1_attrib;
#endif

#if defined(CUSTOM2_USED)
layout(location = 8) in vec4 custom2_attrib;
#endif

#if defined(CUSTOM3_USED)
layout(location = 9) in vec4 custom3_attrib;
#endif

#if defined(BONES_USED) || defined(USE_PARTICLE_TRAILS)
layout(location = 10) in uvec4 bone_attrib;
#endif

#if defined(WEIGHTS_USED) || defined(USE_PARTICLE_TRAILS)
layout(location = 11) in vec4 weight_attrib;
#endif

#ifdef MOTION_VECTORS
layout(location = 12) in vec4 previous_vertex_attrib;

#if defined(NORMAL_USED) || defined(TANGENT_USED)
layout(location = 13) in vec4 previous_normal_attrib;
#endif

#endif // MOTION_VECTORS

void axis_angle_to_tbn(vec3 axis, float angle, out vec3 tangent, out vec3 binormal, out vec3 normal) {
	float c = cos(angle);
	float s = sin(angle);
	vec3 omc_axis = (1.0 - c) * axis;
	vec3 s_axis = s * axis;
	tangent = omc_axis.xxx * axis + vec3(c, -s_axis.z, s_axis.y);
	binormal = omc_axis.yyy * axis + vec3(s_axis.z, c, -s_axis.x);
	normal = omc_axis.zzz * axis + vec3(-s_axis.y, s_axis.x, c);
}

/* Varyings */

layout(location = 0) out vec3 vertex_interp;

#ifdef NORMAL_USED
layout(location = 1) out vec3 normal_interp;
#endif

#if defined(COLOR_USED)
layout(location = 2) out vec4 color_interp;
#endif

#ifdef UV_USED
layout(location = 3) out vec2 uv_interp;
#endif

#if defined(UV2_USED) || defined(USE_LIGHTMAP)
layout(location = 4) out vec2 uv2_interp;
#endif

#ifdef TANGENT_USED
layout(location = 5) out vec3 tangent_interp;
layout(location = 6) out vec3 binormal_interp;
#endif

#ifdef MOTION_VECTORS
layout(location = 7) out vec4 screen_position;
layout(location = 8) out vec4 prev_screen_position;
#endif

#ifdef MATERIAL_UNIFORMS_USED
/* clang-format off */
layout(set = MATERIAL_UNIFORM_SET, binding = 0, std140) uniform MaterialUniforms {
#MATERIAL_UNIFORMS
} material;
/* clang-format on */
#endif

float global_time;

#ifdef MODE_DUAL_PARABOLOID

layout(location = 9) out float dp_clip;

#endif

layout(location = 10) out flat uint instance_index_interp;

#ifdef USE_MULTIVIEW
#extension GL_EXT_multiview : enable
#define ViewIndex gl_ViewIndex

vec3 multiview_uv(vec2 uv) {
	return vec3(uv, ViewIndex);
}
ivec3 multiview_uv(ivec2 uv) {
	return ivec3(uv, int(ViewIndex));
}
layout(location = 11) out vec4 combined_projected;
#else // USE_MULTIVIEW
#define ViewIndex 0
vec2 multiview_uv(vec2 uv) {
	return uv;
}
ivec2 multiview_uv(ivec2 uv) {
	return uv;
}
#endif //USE_MULTIVIEW

#if !defined(MODE_RENDER_DEPTH) && !defined(MODE_UNSHADED) && defined(USE_VERTEX_LIGHTING)
layout(location = 12) out vec4 diffuse_light_interp;
layout(location = 13) out vec4 specular_light_interp;

#include "../scene_forward_vertex_lights_inc.glsl"

void cluster_get_item_range(uint p_offset, out uint item_min, out uint item_max, out uint item_from, out uint item_to) {
	uint item_min_max = cluster_buffer.data[p_offset];
	item_min = item_min_max & 0xFFFFu;
	item_max = item_min_max >> 16;

	item_from = item_min >> 5;
	item_to = (item_max == 0) ? 0 : ((item_max - 1) >> 5) + 1; //side effect of how it is stored, as item_max 0 means no elements
}

uint cluster_get_range_clip_mask(uint i, uint z_min, uint z_max) {
	int local_min = clamp(int(z_min) - int(i) * 32, 0, 31);
	int mask_width = min(int(z_max) - int(z_min), 32 - local_min);
	return bitfieldInsert(uint(0), uint(0xFFFFFFFF), local_min, mask_width);
}
#endif // !defined(MODE_RENDER_DEPTH) && !defined(MODE_UNSHADED) && defined(USE_VERTEX_LIGHTING)

#if defined(POINT_SIZE_USED) && defined(POINT_COORD_USED)
layout(location = 14) out vec2 point_coord_interp;
#endif

// GodotNext: vsm_non_nanite (#218, #318 step 3).
// Per-page (bit 31 clear): x = (phys_entry & 0x00FFFFFF) | (layer << 24), y = pair_counter, z = map, w = 0.
// Page-routed (bit 31 set): x = mip | (layer << 24) | 0x80000000, y = routed_counter, z = map, w = routed_index.
#ifdef MODE_VSM
layout(location = 12) out flat uvec4 vsm_page_info_interp;
layout(location = 13) out float vsm_depth_interp;
out float gl_ClipDistance[4];
bool vsm_is_routed = false;
uint vsm_pair_dirty = 0u;
uint vsm_pair_counter = 0xFFFFFFFFu;
uint vsm_routed_index = 0u;
uvec4 vsm_pair_record = uvec4(0u); // The pair's dirty page record: map, mip and slot, physical page, flags.
uvec4 vsm_routed_meta0 = uvec4(0u);
uvec4 vsm_routed_meta1 = uvec4(0u);
#endif

invariant gl_Position;

#GLOBALS

#ifdef USE_DOUBLE_PRECISION
// Helper functions for emulating double precision when adding floats.
vec3 quick_two_sum(vec3 a, vec3 b, out vec3 out_p) {
	vec3 s = a + b;
	out_p = b - (s - a);
	return s;
}

vec3 two_sum(vec3 a, vec3 b, out vec3 out_p) {
	vec3 s = a + b;
	vec3 v = s - a;
	out_p = (a - (s - v)) + (b - v);
	return s;
}

vec3 double_add_vec3(vec3 base_a, vec3 prec_a, vec3 base_b, vec3 prec_b, out vec3 out_precision) {
	vec3 s, t, se, te;
	s = two_sum(base_a, base_b, se);
	t = two_sum(prec_a, prec_b, te);
	se += t;
	s = quick_two_sum(s, se, se);
	se += te;
	s = quick_two_sum(s, se, out_precision);
	return s;
}
#endif

uint multimesh_stride() {
	uint stride = sc_multimesh_format_2d() ? 2 : 3;
	stride += sc_multimesh_has_color() ? 1 : 0;
	stride += sc_multimesh_has_custom_data() ? 1 : 0;
	return stride;
}

void vertex_shader(vec3 vertex_input,
#ifdef NORMAL_USED
		in vec3 normal_input,
#endif
#ifdef TANGENT_USED
		in vec3 tangent_input,
		in vec3 binormal_input,
#endif
		in uint instance_index, in uint multimesh_offset, in SceneData scene_data, in mat3x4 in_model_matrix,
#ifdef USE_DOUBLE_PRECISION
		in vec3 model_precision,
#endif
		out vec4 screen_pos) {
	vec4 instance_custom = vec4(0.0);
#if defined(COLOR_USED)
	color_interp = color_attrib;
#endif

	mat4 inv_view_matrix = transpose(mat4(scene_data.inv_view_matrix[0],
			scene_data.inv_view_matrix[1],
			scene_data.inv_view_matrix[2],
			vec4(0.0, 0.0, 0.0, 1.0)));
	// GodotNext: vsm_non_nanite (#218, #318 step 3). The pair's or routed draw's map is the camera.
#ifdef MODE_VSM
	mat4 vsm_view_matrix;
	uint vsm_view_map = vsm_is_routed ? (vsm_routed_meta0.z & 0xFFFFu) : vsm_pair_record.x;
	vsm_map_view(vsm_maps.data[vsm_view_map], scene_data.main_cam_inv_view_matrix[3].xyz, vsm_view_matrix, inv_view_matrix);
#endif

	mat4 model_matrix = transpose(mat4(in_model_matrix[0],
			in_model_matrix[1],
			in_model_matrix[2],
			vec4(0.0, 0.0, 0.0, 1.0)));

#ifdef USE_DOUBLE_PRECISION
	vec3 view_precision = scene_data.inv_view_precision.xyz;
#ifdef MODE_VSM
	view_precision = vec3(0.0); // GodotNext: vsm_non_nanite (#218)
#endif
#endif

	mat3 model_normal_matrix;
	if (bool(instances.data[instance_index].flags & INSTANCE_FLAGS_NON_UNIFORM_SCALE)) {
		model_normal_matrix = transpose(inverse(mat3(model_matrix)));
	} else {
		model_normal_matrix = mat3(model_matrix);
	}

	mat4 matrix;
	mat4 read_model_matrix = model_matrix;

	if (sc_multimesh()) {
		//multimesh, instances are for it

#ifdef USE_PARTICLE_TRAILS
		uint trail_size = (instances.data[instance_index].flags >> INSTANCE_FLAGS_PARTICLE_TRAIL_SHIFT) & INSTANCE_FLAGS_PARTICLE_TRAIL_MASK;
		uint stride = 3 + 1 + 1; //particles always uses this format

		uint offset = trail_size * stride * INSTANCE_INDEX;

#ifdef COLOR_USED
		vec4 pcolor;
#endif
		{
			uint boffset = offset + bone_attrib.x * stride;
			matrix = mat4(transforms.data[boffset + 0], transforms.data[boffset + 1], transforms.data[boffset + 2], vec4(0.0, 0.0, 0.0, 1.0)) * weight_attrib.x;
#ifdef COLOR_USED
			pcolor = transforms.data[boffset + 3] * weight_attrib.x;
#endif
		}
		if (weight_attrib.y > 0.001) {
			uint boffset = offset + bone_attrib.y * stride;
			matrix += mat4(transforms.data[boffset + 0], transforms.data[boffset + 1], transforms.data[boffset + 2], vec4(0.0, 0.0, 0.0, 1.0)) * weight_attrib.y;
#ifdef COLOR_USED
			pcolor += transforms.data[boffset + 3] * weight_attrib.y;
#endif
		}
		if (weight_attrib.z > 0.001) {
			uint boffset = offset + bone_attrib.z * stride;
			matrix += mat4(transforms.data[boffset + 0], transforms.data[boffset + 1], transforms.data[boffset + 2], vec4(0.0, 0.0, 0.0, 1.0)) * weight_attrib.z;
#ifdef COLOR_USED
			pcolor += transforms.data[boffset + 3] * weight_attrib.z;
#endif
		}
		if (weight_attrib.w > 0.001) {
			uint boffset = offset + bone_attrib.w * stride;
			matrix += mat4(transforms.data[boffset + 0], transforms.data[boffset + 1], transforms.data[boffset + 2], vec4(0.0, 0.0, 0.0, 1.0)) * weight_attrib.w;
#ifdef COLOR_USED
			pcolor += transforms.data[boffset + 3] * weight_attrib.w;
#endif
		}

		instance_custom = transforms.data[offset + 4];

#ifdef COLOR_USED
		color_interp *= pcolor;
#endif

#else
		uint stride = multimesh_stride();
		uint offset = stride * (INSTANCE_INDEX + multimesh_offset);

		if (sc_multimesh_format_2d()) {
			matrix = mat4(transforms.data[offset + 0], transforms.data[offset + 1], vec4(0.0, 0.0, 1.0, 0.0), vec4(0.0, 0.0, 0.0, 1.0));
			offset += 2;
		} else {
			matrix = mat4(transforms.data[offset + 0], transforms.data[offset + 1], transforms.data[offset + 2], vec4(0.0, 0.0, 0.0, 1.0));
			offset += 3;
		}

		if (sc_multimesh_has_color()) {
#ifdef COLOR_USED
			color_interp *= transforms.data[offset];
#endif
			offset += 1;
		}

		if (sc_multimesh_has_custom_data()) {
			instance_custom = transforms.data[offset];
		}

#endif
		//transpose
		matrix = transpose(matrix);
#if !defined(USE_DOUBLE_PRECISION) || defined(SKIP_TRANSFORM_USED) || defined(VERTEX_WORLD_COORDS_USED) || defined(MODEL_MATRIX_USED)
		// Normally we can bake the multimesh transform into the model matrix, but when using double precision
		// we avoid baking it in so we can emulate high precision.
		read_model_matrix = model_matrix * matrix;
#if !defined(USE_DOUBLE_PRECISION) || defined(SKIP_TRANSFORM_USED) || defined(VERTEX_WORLD_COORDS_USED)
		model_matrix = read_model_matrix;
#endif // !defined(USE_DOUBLE_PRECISION) || defined(SKIP_TRANSFORM_USED) || defined(VERTEX_WORLD_COORDS_USED)
#endif // !defined(USE_DOUBLE_PRECISION) || defined(SKIP_TRANSFORM_USED) || defined(VERTEX_WORLD_COORDS_USED) || defined(MODEL_MATRIX_USED)
		model_normal_matrix = model_normal_matrix * mat3(matrix);
	}

	vec3 vertex = vertex_input;
#ifdef NORMAL_USED
	vec3 normal_highp = normal_input;
#endif

#ifdef TANGENT_USED
	vec3 tangent = tangent_input;
	vec3 binormal = binormal_input;
#endif

#ifdef UV_USED
	uv_interp = uv_attrib;
#endif

#if defined(UV2_USED) || defined(USE_LIGHTMAP)
	uv2_interp = uv2_attrib;
#endif

	vec4 uv_scale = instances.data[instance_index].uv_scale;

	if (uv_scale != vec4(0.0)) { // Compression enabled
#ifdef UV_USED
		uv_interp = (uv_interp - 0.5) * uv_scale.xy;
#endif
#if defined(UV2_USED) || defined(USE_LIGHTMAP)
		uv2_interp = (uv2_interp - 0.5) * uv_scale.zw;
#endif
	}

#ifdef OVERRIDE_POSITION
	vec4 position = vec4(1.0);
#endif

#ifdef USE_MULTIVIEW
	mat4 combined_projection = scene_data.projection_matrix;
	mat4 projection_matrix = scene_data.projection_matrix_view[ViewIndex];
	mat4 inv_projection_matrix = scene_data.inv_projection_matrix_view[ViewIndex];
	vec3 eye_offset = scene_data.eye_offset[ViewIndex].xyz;
#else
	mat4 projection_matrix = scene_data.projection_matrix;
	mat4 inv_projection_matrix = scene_data.inv_projection_matrix;
	vec3 eye_offset = vec3(0.0, 0.0, 0.0);
#endif //USE_MULTIVIEW

//using world coordinates
#if !defined(SKIP_TRANSFORM_USED) && defined(VERTEX_WORLD_COORDS_USED)

	vertex = (model_matrix * vec4(vertex, 1.0)).xyz;

#ifdef NORMAL_USED
	// For correct non-uniform scale handling, normal has to be transformed by normal matrix, but tangent vectors need to use model matrix as is
	normal_highp = model_normal_matrix * normal_highp;
#endif

#ifdef TANGENT_USED
	// For non-uniform scale, this produces non-orthogonal TBNs; ideally binormal should be reconstructed in fragment shader with cross
	tangent = mat3(model_matrix) * tangent;
	binormal = mat3(model_matrix) * binormal;
#endif
#endif

#ifdef Z_CLIP_SCALE_USED
	float z_clip_scale = 1.0;
#endif

	float roughness_highp = 1.0;

	mat4 read_view_matrix = transpose(mat4(scene_data.view_matrix[0],
			scene_data.view_matrix[1],
			scene_data.view_matrix[2],
			vec4(0.0, 0.0, 0.0, 1.0)));
#ifdef MODE_VSM
	read_view_matrix = vsm_view_matrix; // GodotNext: vsm_non_nanite (#218)
#endif

#ifdef USE_DOUBLE_PRECISION
	mat4 modelview = read_view_matrix * model_matrix;

	// We separate the basis from the origin because the basis is fine with single point precision.
	// Then we combine the translations from the model matrix and the view matrix using emulated doubles.
	// We add the result to the vertex and ignore the final lost precision.
	vec3 model_origin = model_matrix[3].xyz;
	if (sc_multimesh()) {
		modelview = modelview * matrix;

		vec3 instance_origin = mat3(model_matrix) * matrix[3].xyz;
		model_origin = double_add_vec3(model_origin, model_precision, instance_origin, vec3(0.0), model_precision);
	}

	// Overwrite the translation part of modelview with improved precision.
	vec3 temp_precision; // Will be ignored.
	modelview[3].xyz = double_add_vec3(model_origin, model_precision, inv_view_matrix[3].xyz, view_precision, temp_precision);
	modelview[3].xyz = mat3(read_view_matrix) * modelview[3].xyz;
#else
	mat4 modelview = read_view_matrix * model_matrix;
#endif
	mat3 modelview_normal = mat3(read_view_matrix) * model_normal_matrix;
	vec2 read_viewport_size = scene_data.viewport_size;

#ifdef POINT_SIZE_USED
	float point_size = 1.0;
#endif

	{
#CODE : VERTEX
	}

	float roughness = roughness_highp;
#ifdef NORMAL_USED
	vec3 normal = normal_highp;
#endif

// using local coordinates (default)
#if !defined(SKIP_TRANSFORM_USED) && !defined(VERTEX_WORLD_COORDS_USED)

	vertex = (modelview * vec4(vertex, 1.0)).xyz;

#ifdef NORMAL_USED
	// For correct non-uniform scale handling, normal has to be transformed by normal matrix, but tangent vectors need to use model matrix as is
	normal = modelview_normal * normal;
#endif

#ifdef TANGENT_USED
	// For non-uniform scale, this produces non-orthogonal TBNs; ideally binormal should be reconstructed in fragment shader with cross
	tangent = mat3(modelview) * tangent;
	binormal = mat3(modelview) * binormal;
#endif
#endif // !defined(SKIP_TRANSFORM_USED) && !defined(VERTEX_WORLD_COORDS_USED)

//using world coordinates
#if !defined(SKIP_TRANSFORM_USED) && defined(VERTEX_WORLD_COORDS_USED)

	vertex = (read_view_matrix * vec4(vertex, 1.0)).xyz;
#ifdef NORMAL_USED
	normal = (read_view_matrix * vec4(normal, 0.0)).xyz;
#endif

#ifdef TANGENT_USED
	binormal = (read_view_matrix * vec4(binormal, 0.0)).xyz;
	tangent = (read_view_matrix * vec4(tangent, 0.0)).xyz;
#endif
#endif

	vertex_interp = vertex;

	// Normalize TBN vectors to account for model/normal transforms that may have scale
#ifdef NORMAL_USED
	normal_interp = normalize(normal);
#endif

#ifdef TANGENT_USED
	tangent_interp = normalize(tangent);
	binormal_interp = normalize(binormal);
#endif

#ifdef MODE_RENDER_DEPTH

#ifdef MODE_DUAL_PARABOLOID

	vertex_interp.z *= scene_data.dual_paraboloid_side;

	dp_clip = vertex_interp.z; //this attempts to avoid noise caused by objects sent to the other parabolloid side due to bias

	//for dual paraboloid shadow mapping, this is the fastest but least correct way, as it curves straight edges

	vec3 vtx = vertex_interp;
	float distance = length(vtx);
	vtx = normalize(vtx);
	vtx.xy /= 1.0 - vtx.z;
	vtx.z = (distance / scene_data.z_far);
	vtx.z = vtx.z * 2.0 - 1.0;
	vertex_interp = vtx;

#endif

#endif //MODE_RENDER_DEPTH

#ifdef OVERRIDE_POSITION
	gl_Position = position;
#else
	gl_Position = projection_matrix * vec4(vertex_interp, 1.0);
#endif
	// GodotNext: vsm_non_nanite (#218, #318 step 3). Project into one dirty page (64x64 FB) or into the
	// map's (VIRTUAL_SIZE >> mip) window of the 4096x4096 empty FB with dirty-page clip distances.
#ifdef MODE_VSM
	{
		vec3 vsm_world = (inv_view_matrix * vec4(vertex_interp, 1.0)).xyz;
		float vsm_depth = 0.0;
		uint vsm_box_slot = 0xFFFFFFFFu;
		if (!vsm_is_routed) {
			uint layer = vsm_pair_dirty >> 31u;
			uint map = vsm_pair_record.x;
			uint mip = vsm_pair_record.y & 0xFFu;
			uvec2 slot = uvec2((vsm_pair_record.y >> 8u) & 0xFFu, (vsm_pair_record.y >> 16u) & 0xFFu);
			VSMMapData map_data = vsm_maps.data[map];
			gl_Position = vsm_page_clip_position(map_data, mip, slot, vsm_world, vsm_depth);
			gl_ClipDistance[0] = 1.0;
			gl_ClipDistance[1] = 1.0;
			gl_ClipDistance[2] = 1.0;
			gl_ClipDistance[3] = 1.0;
			vsm_page_info_interp = uvec4((vsm_pair_record.z & 0x00FFFFFFu) | (layer << 24u), vsm_pair_counter, map, 0u);
			vsm_box_slot = vsm_pair_counter;
		} else {
			uint map = vsm_routed_meta0.z & 0xFFFFu;
			uint mip = (vsm_routed_meta0.z >> 16u) & 0xFFu;
			uint layer = vsm_routed_meta0.z >> 31u;
			VSMMapData map_data = vsm_maps.data[map];
			gl_Position = vsm_routed_clip_position(map_data, mip, vsm_world, vsm_depth);
			uint bpack = vsm_routed_meta1.x;
			float px0 = max(0.0, float((bpack & 0xFFu) * VSM_PAGE_SIZE) - 0.5);
			float py0 = max(0.0, float(((bpack >> 8u) & 0xFFu) * VSM_PAGE_SIZE) - 0.5);
			float px1 = min(float(VSM_VIRTUAL_SIZE), float((((bpack >> 16u) & 0xFFu) + 1u) * VSM_PAGE_SIZE) + 0.5);
			float py1 = min(float(VSM_VIRTUAL_SIZE), float((((bpack >> 24u) & 0xFFu) + 1u) * VSM_PAGE_SIZE) + 0.5);
			float x0_ndc = (px0 / float(VSM_VIRTUAL_SIZE)) * 2.0 - 1.0;
			float x1_ndc = (px1 / float(VSM_VIRTUAL_SIZE)) * 2.0 - 1.0;
			float y0_ndc = (py0 / float(VSM_VIRTUAL_SIZE)) * 2.0 - 1.0;
			float y1_ndc = (py1 / float(VSM_VIRTUAL_SIZE)) * 2.0 - 1.0;
			gl_ClipDistance[0] = gl_Position.x - x0_ndc * gl_Position.w;
			gl_ClipDistance[1] = x1_ndc * gl_Position.w - gl_Position.x;
			gl_ClipDistance[2] = gl_Position.y - y0_ndc * gl_Position.w;
			gl_ClipDistance[3] = y1_ndc * gl_Position.w - gl_Position.y;
			vsm_page_info_interp = uvec4((mip & 0xFFu) | (layer << 24u) | 0x80000000u, vsm_pair_counter, map, vsm_routed_index);
			if (vsm_pair_counter != 0xFFFFFFFFu) {
				vsm_box_slot = vsm_routed_meta1.z + vsm_pair_counter;
			}
		}
		vsm_depth_interp = vsm_depth;
		// A raster check counts the vertices outside the box that culled the pair/routed draw: a cull box
		// that does not hold its geometry drops shadow from the pages it misses.
		if (vsm_box_slot != 0xFFFFFFFFu) {
			vec3 box_min = vsm_pair_boxes.data[vsm_box_slot * 2u + 0u].xyz;
			vec3 box_max = vsm_pair_boxes.data[vsm_box_slot * 2u + 1u].xyz;
			vec3 box_abs = max(abs(box_min), abs(box_max));
			float box_eps = 1.0e-4 * (1.0 + max(max(box_abs.x, box_abs.y), box_abs.z));
			if (any(lessThan(vsm_world, box_min - vec3(box_eps))) || any(greaterThan(vsm_world, box_max + vec3(box_eps)))) {
				// #277: every atomic's result is used.
				if (atomicAdd(vsm_pair_texels.data[2u + 2u * vsm_box_slot], 1u) == 0xFFFFFFFFu) {
					vsm_pair_texels.data[0] = 1u;
				}
			}
		}
	}
#endif

#ifdef USE_MULTIVIEW
	combined_projected = combined_projection * vec4(vertex_interp, 1.0);
#endif

#ifdef MOTION_VECTORS
	screen_pos = gl_Position;
#endif

#if !defined(MODE_RENDER_DEPTH) && !defined(MODE_UNSHADED) && defined(USE_VERTEX_LIGHTING)
	diffuse_light_interp = vec4(0.0);
	specular_light_interp = vec4(0.0);

#ifdef USE_MULTIVIEW
	vec3 view = -normalize(vertex_interp - eye_offset);
	vec2 clip_pos = clamp((combined_projected.xy / combined_projected.w) * 0.5 + 0.5, 0.0, 1.0);
#else
	vec3 view = -normalize(vertex_interp);
	vec2 clip_pos = clamp((gl_Position.xy / gl_Position.w) * 0.5 + 0.5, 0.0, 1.0);
#endif

	uvec2 screen_size = uvec2(1.0 / scene_data.screen_pixel_size);
	uvec2 screen_pixel = clamp(uvec2(clip_pos * vec2(screen_size)), uvec2(0), screen_size - uvec2(1));
	uvec2 cluster_pos = screen_pixel >> implementation_data.cluster_shift;
	uint cluster_offset = (implementation_data.cluster_width * cluster_pos.y + cluster_pos.x) * (implementation_data.max_cluster_element_count_div_32 + 32);
	uint cluster_z = uint(clamp((-vertex_interp.z / scene_data.z_far) * 32.0, 0.0, 31.0));

#ifdef FORWARD_CLUSTERED_LIGHT_GRID
	if ((implementation_data.light_grid_dims.w & 1u) != 0u) {
		// GodotNext: light_grid (#139). Vertex lighting iteration over packed per-cell list.
		uvec2 lg_tile = min(screen_pixel >> 6u, implementation_data.light_grid_dims.xy - uvec2(1u));
		float lg_depth = max(-vertex_interp.z, implementation_data.light_grid_z_params.x);
		float lg_z_f = ((implementation_data.light_grid_dims.w & 2u) != 0u)
				? (lg_depth * implementation_data.light_grid_z_params.z + implementation_data.light_grid_z_params.w)
				: (log(lg_depth) * implementation_data.light_grid_z_params.z + implementation_data.light_grid_z_params.w);
		uint lg_tz = uint(clamp(floor(lg_z_f), 0.0, float(implementation_data.light_grid_dims.z - 1u)));
		uint lg_cell = (lg_tz * implementation_data.light_grid_dims.y + lg_tile.y) * implementation_data.light_grid_dims.x + lg_tile.x;
		uvec2 lg_hdr = packed_light_grid_headers.data[lg_cell];
		bool lg_use_lightmap = bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_LIGHTMAP);
		uint lg_layer_mask = instances.data[instance_index].layer_mask;

		for (uint k = 0u; k < lg_hdr.y; k++) {
			uint entry = packed_light_grid_indices.data[lg_hdr.x + k];
			if ((entry & (1u << 18u)) != 0u) {
				continue;
			}
			uint ltype = (entry >> 16u) & 3u;
			uint light_index = entry & 0xFFFFu;
			if (ltype == 0u) {
				if (!bool(omni_lights.data[light_index].mask & lg_layer_mask)) {
					continue;
				}
				if (omni_lights.data[light_index].bake_mode == LIGHT_BAKE_STATIC && lg_use_lightmap) {
					continue;
				}
				light_process_omni_vertex(light_index, vertex, view, normal, roughness,
						diffuse_light_interp.rgb, specular_light_interp.rgb);
			} else if (ltype == 1u) {
				if (!bool(spot_lights.data[light_index].mask & lg_layer_mask)) {
					continue;
				}
				if (spot_lights.data[light_index].bake_mode == LIGHT_BAKE_STATIC && lg_use_lightmap) {
					continue;
				}
				light_process_spot_vertex(light_index, vertex, view, normal, roughness,
						diffuse_light_interp.rgb, specular_light_interp.rgb);
			}
		}
	} else
#endif // FORWARD_CLUSTERED_LIGHT_GRID
	{
	{ //omni lights

		uint cluster_omni_offset = cluster_offset;

		uint item_min;
		uint item_max;
		uint item_from;
		uint item_to;

		cluster_get_item_range(cluster_omni_offset + implementation_data.max_cluster_element_count_div_32 + cluster_z, item_min, item_max, item_from, item_to);

		for (uint i = item_from; i < item_to; i++) {
			uint mask = cluster_buffer.data[cluster_omni_offset + i];
			mask &= cluster_get_range_clip_mask(i, item_min, item_max);
			uint merged_mask = mask;

			while (merged_mask != 0) {
				uint bit = findMSB(merged_mask);
				merged_mask &= ~(1u << bit);
				uint light_index = 32 * i + bit;

				if (!bool(omni_lights.data[light_index].mask & instances.data[instance_index].layer_mask)) {
					continue; //not masked
				}

				if (omni_lights.data[light_index].bake_mode == LIGHT_BAKE_STATIC && bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_LIGHTMAP)) {
					continue; // Statically baked light and object uses lightmap, skip
				}

				light_process_omni_vertex(light_index, vertex, view, normal, roughness,
						diffuse_light_interp.rgb, specular_light_interp.rgb);
			}
		}
	}

	{ //spot lights
		uint cluster_spot_offset = cluster_offset + implementation_data.cluster_type_size;

		uint item_min;
		uint item_max;
		uint item_from;
		uint item_to;

		cluster_get_item_range(cluster_spot_offset + implementation_data.max_cluster_element_count_div_32 + cluster_z, item_min, item_max, item_from, item_to);

		for (uint i = item_from; i < item_to; i++) {
			uint mask = cluster_buffer.data[cluster_spot_offset + i];
			mask &= cluster_get_range_clip_mask(i, item_min, item_max);
			uint merged_mask = mask;

			while (merged_mask != 0) {
				uint bit = findMSB(merged_mask);
				merged_mask &= ~(1u << bit);

				uint light_index = 32 * i + bit;

				if (!bool(spot_lights.data[light_index].mask & instances.data[instance_index].layer_mask)) {
					continue; //not masked
				}

				if (spot_lights.data[light_index].bake_mode == LIGHT_BAKE_STATIC && bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_LIGHTMAP)) {
					continue; // Statically baked light and object uses lightmap, skip
				}

				light_process_spot_vertex(light_index, vertex, view, normal, roughness,
						diffuse_light_interp.rgb, specular_light_interp.rgb);
			}
		}
	}
	}

	{ // Directional light.

		// We process the first directional light separately as it may have shadows.
		vec3 directional_diffuse = vec3(0.0);
		vec3 directional_specular = vec3(0.0);

		for (uint i = 0; i < scene_data.directional_light_count; i++) {
			if (!bool(directional_lights.data[i].mask & instances.data[instance_index].layer_mask)) {
				continue; // Not masked, skip.
			}

			if (directional_lights.data[i].bake_mode == LIGHT_BAKE_STATIC && bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_LIGHTMAP)) {
				continue; // Statically baked light and object uses lightmap, skip.
			}
			if (i == 0) {
				light_compute_vertex(normal, directional_lights.data[0].direction, view,
						directional_lights.data[0].color * directional_lights.data[0].energy,
						true, roughness,
						directional_diffuse,
						directional_specular);
			} else {
				light_compute_vertex(normal, directional_lights.data[i].direction, view,
						directional_lights.data[i].color * directional_lights.data[i].energy,
						true, roughness,
						diffuse_light_interp.rgb,
						specular_light_interp.rgb);
			}
		}

		// Calculate the contribution from the shadowed light so we can scale the shadows accordingly.
		float diff_avg = dot(diffuse_light_interp.rgb, vec3(0.33333));
		float diff_dir_avg = dot(directional_diffuse, vec3(0.33333));
		if (diff_avg > 0.0) {
			diffuse_light_interp.a = diff_dir_avg / (diff_avg + diff_dir_avg);
		} else {
			diffuse_light_interp.a = 1.0;
		}

		diffuse_light_interp.rgb += directional_diffuse;

		float spec_avg = dot(specular_light_interp.rgb, vec3(0.33333));
		float spec_dir_avg = dot(directional_specular, vec3(0.33333));
		if (spec_avg > 0.0) {
			specular_light_interp.a = spec_dir_avg / (spec_avg + spec_dir_avg);
		} else {
			specular_light_interp.a = 1.0;
		}

		specular_light_interp.rgb += directional_specular;
	}

#endif //!defined(MODE_RENDER_DEPTH) && !defined(MODE_UNSHADED) && defined(USE_VERTEX_LIGHTING)

#ifdef MODE_RENDER_DEPTH
	if (bool(scene_data.flags & SCENE_DATA_FLAGS_USE_PANCAKE_SHADOWS)) {
		if (gl_Position.z >= 0.9999) {
			gl_Position.z = 0.9999;
		}
	}
#endif
#ifdef MODE_RENDER_MATERIAL
	if (bool(scene_data.flags & SCENE_DATA_FLAGS_USE_UV2_MATERIAL)) {
		vec2 uv_dest_attrib;
		if (uv_scale != vec4(0.0)) {
			uv_dest_attrib = (uv2_attrib.xy - 0.5) * uv_scale.zw;
		} else {
			uv_dest_attrib = uv2_attrib.xy;
		}

		vec2 uv_offset = unpackHalf2x16(draw_call.uv_offset);
		gl_Position.xy = (uv_dest_attrib + uv_offset) * 2.0 - 1.0;
		gl_Position.z = 0.00001;
		gl_Position.w = 1.0;
	}
#endif

#ifdef Z_CLIP_SCALE_USED
	if (!bool(scene_data.flags & SCENE_DATA_FLAGS_IN_SHADOW_PASS)) {
		gl_Position.z = mix(gl_Position.w, gl_Position.z, z_clip_scale);
	}
#endif

#ifdef POINT_SIZE_USED
	if (sc_emulate_point_size) {
		vec2 point_coords[6] = vec2[](
				vec2(0, 1),
				vec2(0, 0),
				vec2(1, 1),
				vec2(0, 0),
				vec2(1, 0),
				vec2(1, 1));

		vec2 point_coord = point_coords[gl_VertexIndex % 6];
		gl_Position.xy += (point_coord * 2.0 - 1.0) * (point_size / scene_data.viewport_size) * gl_Position.w;

#ifdef POINT_COORD_USED
		point_coord_interp = point_coord;
#endif
	} else {
		gl_PointSize = point_size;
	}
#endif
}

void _unpack_vertex_attributes(vec4 p_vertex_in, vec3 p_compressed_aabb_position, vec3 p_compressed_aabb_size,
#if defined(NORMAL_USED) || defined(TANGENT_USED)
		vec4 p_normal_in,
#ifdef NORMAL_USED
		out vec3 r_normal,
#endif
		out vec3 r_tangent,
		out vec3 r_binormal,
#endif
		out vec3 r_vertex) {

	r_vertex = p_vertex_in.xyz * p_compressed_aabb_size + p_compressed_aabb_position;
#ifdef NORMAL_USED
	r_normal = oct_to_vec3(p_normal_in.xy * 2.0 - 1.0);
#endif

#if defined(NORMAL_USED) || defined(TANGENT_USED)

	float binormal_sign;

	// This works because the oct value (0, 1) maps onto (0, 0, -1) which encodes to (1, 1).
	// Accordingly, if p_normal_in.z contains octahedral values, it won't equal (0, 1).
	if (p_normal_in.z > 0.0 || p_normal_in.w < 1.0) {
		// Uncompressed format.
		vec2 signed_tangent_attrib = p_normal_in.zw * 2.0 - 1.0;
		r_tangent = oct_to_vec3(vec2(signed_tangent_attrib.x, abs(signed_tangent_attrib.y) * 2.0 - 1.0));
		binormal_sign = sign(signed_tangent_attrib.y);
		r_binormal = normalize(cross(r_normal, r_tangent) * binormal_sign);
	} else {
		// Compressed format.
		float angle = p_vertex_in.w;
		binormal_sign = angle > 0.5 ? 1.0 : -1.0; // 0.5 does not exist in UNORM16, so values are either greater or smaller.
		angle = abs(angle * 2.0 - 1.0) * M_PI; // 0.5 is basically zero, allowing to encode both signs reliably.
		vec3 axis = r_normal;
		axis_angle_to_tbn(axis, angle, r_tangent, r_binormal, r_normal);
		r_binormal *= binormal_sign;
	}
#endif
}

void main() {
	// GodotNext: vsm_non_nanite (#218, #318 step 3). Per-page (draw_call.instance_index == 0) or
	// page-routed (draw_call.instance_index != 0); draw_call.uv_offset is the group index.
#ifdef MODE_VSM
	uint instance_index = 0u;
	vsm_is_routed = (draw_call.instance_index != 0u);
	if (!vsm_is_routed) {
		uint vsm_pair_index = vsm_group_offsets.data[draw_call.uv_offset] + uint(gl_InstanceIndex);
		uvec4 vsm_pair = vsm_pairs.data[vsm_pair_index];
		instance_index = vsm_pair.x;
		vsm_sub_instance = int(vsm_pair.y);
		vsm_pair_dirty = vsm_pair.z;
		vsm_pair_counter = vsm_pair.w != 0xFFFFFFFFu ? vsm_pair_index : 0xFFFFFFFFu;
		vsm_pair_record = vsm_dirty.data[vsm_pair_dirty & 0x7FFFFFFFu];
	} else {
		vsm_routed_index = vsm_routed_group_offsets.data[draw_call.uv_offset] + uint(gl_InstanceIndex);
		vsm_routed_meta0 = vsm_routed_draws.data[vsm_routed_index * 2u + 0u];
		vsm_routed_meta1 = vsm_routed_draws.data[vsm_routed_index * 2u + 1u];
		instance_index = vsm_routed_meta0.x;
		vsm_sub_instance = int(vsm_routed_meta0.y);
		vsm_pair_counter = vsm_routed_meta0.w != 0xFFFFFFFFu ? vsm_routed_index : 0xFFFFFFFFu;
	}
#else
	uint instance_index = draw_call.instance_index;
	if (!sc_multimesh()) {
		instance_index += INSTANCE_INDEX;
	}
#endif

	instance_index_interp = instance_index;

#ifdef MOTION_VECTORS
	// Previous vertex.
	vec3 prev_vertex;
#ifdef NORMAL_USED
	vec3 prev_normal;
#endif
#if defined(NORMAL_USED) || defined(TANGENT_USED)
	vec3 prev_tangent;
	vec3 prev_binormal;
#endif

	_unpack_vertex_attributes(
			previous_vertex_attrib,
			instances.data[instance_index].compressed_aabb_position_pad.xyz,
			instances.data[instance_index].compressed_aabb_size_pad.xyz,

#if defined(NORMAL_USED) || defined(TANGENT_USED)
			previous_normal_attrib,
#ifdef NORMAL_USED
			prev_normal,
#endif
			prev_tangent,
			prev_binormal,
#endif
			prev_vertex);

	// GodotNext: spline_meshes (#161). Plain MeshInstance3D skips this branch cleanly.
	if (instances.data[instance_index].spline_deform_data.y != 0u) {
		SplineDeformPose prev_spline_pose = spline_deforms.data[instances.data[instance_index].spline_deform_data.x].previous;
#if defined(NORMAL_USED) && defined(TANGENT_USED)
		spline_deform_vertex_full(prev_spline_pose, prev_vertex, prev_normal, prev_tangent, prev_binormal);
#elif defined(NORMAL_USED)
		spline_deform_vertex_pos_nrm(prev_spline_pose, prev_vertex, prev_normal);
#elif defined(TANGENT_USED)
		spline_deform_vertex_pos_tan(prev_spline_pose, prev_vertex, prev_tangent, prev_binormal);
#else
		prev_vertex = spline_deform_position(prev_spline_pose, prev_vertex);
#endif
	}

	global_time = scene_data_block.prev_data.time;
	vertex_shader(prev_vertex,
#ifdef NORMAL_USED
			prev_normal,
#endif
#ifdef TANGENT_USED
			prev_tangent,
			prev_binormal,
#endif
			instance_index, draw_call.multimesh_motion_vectors_previous_offset, scene_data_block.prev_data, instances.data[instance_index].prev_transform,
#ifdef USE_DOUBLE_PRECISION
			instances.data[instance_index].prev_model_precision.xyz,
#endif
			prev_screen_position);
#else
	// Unused output.
	vec4 screen_position;
#endif

	vec3 vertex;
#ifdef NORMAL_USED
	vec3 normal;
#endif
#if defined(NORMAL_USED) || defined(TANGENT_USED)
	vec3 tangent;
	vec3 binormal;
#endif

	_unpack_vertex_attributes(
			vertex_angle_attrib,
			instances.data[instance_index].compressed_aabb_position_pad.xyz,
			instances.data[instance_index].compressed_aabb_size_pad.xyz,
#if defined(NORMAL_USED) || defined(TANGENT_USED)
			axis_tangent_attrib,
#ifdef NORMAL_USED
			normal,
#endif
			tangent,
			binormal,
#endif
			vertex);

	// GodotNext: spline_meshes (#161). Plain MeshInstance3D skips this branch cleanly.
	if (instances.data[instance_index].spline_deform_data.y != 0u) {
		SplineDeformPose cur_spline_pose = spline_deforms.data[instances.data[instance_index].spline_deform_data.x].current;
#if defined(NORMAL_USED) && defined(TANGENT_USED)
		spline_deform_vertex_full(cur_spline_pose, vertex, normal, tangent, binormal);
#elif defined(NORMAL_USED)
		spline_deform_vertex_pos_nrm(cur_spline_pose, vertex, normal);
#elif defined(TANGENT_USED)
		spline_deform_vertex_pos_tan(cur_spline_pose, vertex, tangent, binormal);
#else
		vertex = spline_deform_position(cur_spline_pose, vertex);
#endif
	}

	// Current vertex.
	global_time = scene_data_block.data.time;
	vertex_shader(vertex,
#ifdef NORMAL_USED
			normal,
#endif
#ifdef TANGENT_USED
			tangent,
			binormal,
#endif
			instance_index, draw_call.multimesh_motion_vectors_current_offset, scene_data_block.data, instances.data[instance_index].transform,
#ifdef USE_DOUBLE_PRECISION
			instances.data[instance_index].model_precision.xyz,
#endif

			screen_position);
}

#endif // MODE_VISIBILITY_RESOLVE

#[fragment]

#version 450
#extension GL_EXT_samplerless_texture_functions : enable

#VERSION_DEFINES

// GodotNext: nextgeo_shading_bins (#158, plan §21.4 N7). nextgeo/resolve_compute.glsl compiles this stage as
// compute (NEXTGEO_RESOLVE_COMPUTE): one invocation per pixel of a material shading bin. NEXTGEO_FRAG_COORD
// is the shaded pixel's coordinate, gl_FragCoord here and the bin pixel's center in the compute form, and
// NEXTGEO_RESOLVE_DISCARD drops a pixel; both expand to the pixel stage's own tokens.
#ifdef NEXTGEO_RESOLVE_COMPUTE
#ifdef MODE_NEXTGEO_GBUFFER_LIGHTING
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
#else
layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;
#endif
#define NEXTGEO_FRAG_COORD _ng_fragcoord
#define NEXTGEO_RESOLVE_DISCARD return
#else
#define NEXTGEO_FRAG_COORD gl_FragCoord
#define NEXTGEO_RESOLVE_DISCARD discard
#endif

#define SHADER_IS_SRGB false
#define SHADER_SPACE_FAR 0.0

#ifdef USE_MULTIVIEW
#define OUTPUT_IS_MULTIVIEW true
#else
#define OUTPUT_IS_MULTIVIEW false
#endif

/* Include half precision types. */
#include "../half_inc.glsl"
#include "scene_forward_clustered_inc.glsl"

/* Varyings */

#if defined(TEXTURE_STREAMING) && !defined(MODE_RENDER_DEPTH) && (defined(UV_USED) || defined(STREAMING_LOD_USED))
// Since material feedback writes to a ssbo buffer, early fragment tests likely get disabled by the
// driver so unless we want really bad performance, we need to force enable it again.
//
// To Early-Z, or Not To Early-Z
//  - https://therealmjp.github.io/posts/to-earlyz-or-not-to-earlyz/#uavsstorage-texturesstorage-buffers
#if defined(ALPHA_SCISSOR_USED) || defined(ALPHA_HASH_USED) || defined(ENABLE_CLIP_ALPHA) || defined(UBERSHADER) || defined(DISCARD_USED)
#define TEXTURE_STREAMING_MAY_DISCARD
#endif

#if defined(DEPTH_TEST_DISABLED_USED) || defined(DEPTH_DRAW_NEVER_USED) || (defined(TEXTURE_STREAMING_DEPTH_PREPASS) && !defined(DEPTH_DRAW_ALWAYS_USED))
#define TEXTURE_STREAMING_NO_DEPTH_WRITE
#endif

#if !defined(MODE_VISIBILITY_RESOLVE) && !defined(DEPTH_USED) && !defined(DEPTH_OFFSET_USED) && (!defined(TEXTURE_STREAMING_MAY_DISCARD) || (defined(TEXTURE_STREAMING_NO_DEPTH_WRITE) && !defined(STENCIL_WRITE_USED)))
layout(early_fragment_tests) in;
#endif
#endif // TEXTURE_STREAMING

// GodotNext: nextgeo_resolve (#321). Stage A/B tile quads never write depth or stencil and test
// EQUAL against the material-depth target; force early fragment tests so wrong-bucket and empty
// fragments are rejected before launching the fragment shader (even with material feedback UAVs
// or masked discard).
#if defined(MODE_VISIBILITY_RESOLVE) && !defined(NEXTGEO_RESOLVE_COMPUTE) && !defined(DEPTH_USED)
layout(early_fragment_tests) in;
#endif

// GodotNext: depth_offset (#149, plan §21.4 contract N6). Conservative depth (depth_less in reversed-Z:
// pushing away from camera makes depth smaller) preserves early-Z on Vulkan, Metal (depth(less)), and
// D3D12 (SV_DepthLessEqual) while honoring DEPTH_OFFSET >= 0.0.
#if defined(DEPTH_OFFSET_USED) && !defined(DEPTH_USED) && !defined(MODE_VISIBILITY_RESOLVE) && !defined(MODE_VSM) && !defined(MODE_AVBOIT_BOUNDS) && !defined(MODE_AVBOIT_OCCLUSION) && !defined(MODE_RENDER_NEXTGI_TRANSLUCENCY_MARK)
#define DEPTH_OFFSET_WRITE_FRAG_DEPTH
layout(depth_less) out float gl_FragDepth;
#endif

#include "../scene_forward_streaming_inc.glsl"

#ifdef STREAMING_LOD_USED
float streaming_lod = 32.0; // Defaults to value past the coursest quality.
#endif

#if !defined(MODE_VISIBILITY_RESOLVE) && !defined(MODE_NEXTGEO_GBUFFER_LIGHTING)

layout(location = 0) in vec3 vertex_interp;

#ifdef NORMAL_USED
layout(location = 1) in vec3 normal_interp;
#endif

#if defined(COLOR_USED)
layout(location = 2) in vec4 color_interp;
#endif

#ifdef UV_USED
layout(location = 3) in vec2 uv_interp;
#endif

#if defined(UV2_USED) || defined(USE_LIGHTMAP)
layout(location = 4) in vec2 uv2_interp;
#endif

#ifdef TANGENT_USED
layout(location = 5) in vec3 tangent_interp;
layout(location = 6) in vec3 binormal_interp;
#endif

#ifdef MOTION_VECTORS
layout(location = 7) in vec4 screen_position;
layout(location = 8) in vec4 prev_screen_position;
#endif

#ifdef MODE_DUAL_PARABOLOID

layout(location = 9) in float dp_clip;

#endif

layout(location = 10) in flat uint instance_index_interp;

#elif defined(MODE_NEXTGEO_GBUFFER_LIGHTING) // !MODE_VISIBILITY_RESOLVE && !MODE_NEXTGEO_GBUFFER_LIGHTING

vec3 vertex_interp = vec3(0.0);
vec3 vertex_interp_ddx = vec3(0.0);
vec3 vertex_interp_ddy = vec3(0.0);

vec3 view_ddx = vec3(0.0);
vec3 view_ddy = vec3(0.0);
vec3 geo_normal_ddx = vec3(0.0);
vec3 geo_normal_ddy = vec3(0.0);

vec4 _ng_fragcoord = vec4(0.0, 0.0, 0.0, 1.0);
uint instance_index_interp = 0u;

vec3 _ng_gbuffer_albedo = vec3(1.0);
float _ng_gbuffer_roughness = 1.0;
vec3 _ng_gbuffer_normal = vec3(0.0, 0.0, 1.0);
vec3 _ng_gbuffer_geo_normal = vec3(0.0, 0.0, 1.0);
vec3 _ng_gbuffer_emission = vec3(0.0);
float _ng_gbuffer_metallic = 0.0;
float _ng_gbuffer_specular = 0.5;
float _ng_gbuffer_ao = 1.0;
float _ng_gbuffer_ao_light_affect = 0.0;
uint _ng_gbuffer_flags = 0u;
bool _ng_gbuffer_diffuse_burley = false;

#ifdef MOTION_VECTORS
vec4 screen_position = vec4(0.0, 0.0, 0.0, 1.0);
vec4 prev_screen_position = vec4(0.0, 0.0, 0.0, 1.0);
#endif

#else // MODE_VISIBILITY_RESOLVE

vec3 vertex_interp = vec3(0.0);
vec3 vertex_interp_ddx = vec3(0.0);
vec3 vertex_interp_ddy = vec3(0.0);

vec3 normal_interp = vec3(0.0, 0.0, 1.0);
vec3 normal_interp_ddx = vec3(0.0);
vec3 normal_interp_ddy = vec3(0.0);

vec4 color_interp = vec4(1.0);
vec4 color_interp_ddx = vec4(0.0);
vec4 color_interp_ddy = vec4(0.0);

vec2 uv_interp = vec2(0.0);
vec2 uv_interp_ddx = vec2(0.0);
vec2 uv_interp_ddy = vec2(0.0);

vec2 uv2_interp = vec2(0.0);
vec2 uv2_interp_ddx = vec2(0.0);
vec2 uv2_interp_ddy = vec2(0.0);

vec3 tangent_interp = vec3(1.0, 0.0, 0.0);
vec3 tangent_interp_ddx = vec3(0.0);
vec3 tangent_interp_ddy = vec3(0.0);

vec3 binormal_interp = vec3(0.0, 1.0, 0.0);
vec3 binormal_interp_ddx = vec3(0.0);
vec3 binormal_interp_ddy = vec3(0.0);

vec3 view_ddx = vec3(0.0);
vec3 view_ddy = vec3(0.0);

vec4 _ng_fragcoord = vec4(0.0, 0.0, 0.0, 1.0);
vec4 _ng_fragcoord_ddx = vec4(1.0, 0.0, 0.0, 0.0);
vec4 _ng_fragcoord_ddy = vec4(0.0, 1.0, 0.0, 0.0);
bool _ng_front_facing = true;
bool _ng_skip_masked_discard = false;
bool _ng_skip_vertex_offset = false;
float _ng_voxel_ao = 1.0;
uint instance_index_interp = 0u;

int _ng_vertex_id = 0;
int _ng_instance_id = 0;
uint _ng_record_index = 0u;
vec4 _ng_instance_color = vec4(1.0);
vec4 _ng_instance_custom = vec4(0.0);
mat3x4 _ng_model_xform = mat3x4(vec4(1.0, 0.0, 0.0, 0.0), vec4(0.0, 1.0, 0.0, 0.0), vec4(0.0, 0.0, 1.0, 0.0));
bool _ng_non_uniform_scale = false;
vec4 color_attrib = vec4(1.0);
vec2 uv_attrib = vec2(0.0);
vec2 uv2_attrib = vec2(0.0);
vec4 custom0_attrib = vec4(0.0);
vec4 custom1_attrib = vec4(0.0);
vec4 custom2_attrib = vec4(0.0);
vec4 custom3_attrib = vec4(0.0);
uvec4 bone_attrib = uvec4(0u);
vec4 weight_attrib = vec4(0.0);

#ifdef MOTION_VECTORS
vec4 screen_position = vec4(0.0, 0.0, 0.0, 1.0);
vec4 prev_screen_position = vec4(0.0, 0.0, 0.0, 1.0);
#endif

#endif // !MODE_VISIBILITY_RESOLVE

#ifdef USE_LIGHTMAP
#include "../bicubic_filter_inc.glsl"
#endif //USE_LIGHTMAP

#ifdef USE_MULTIVIEW
#extension GL_EXT_multiview : enable
#define ViewIndex gl_ViewIndex
vec3 multiview_uv(vec2 uv) {
	return vec3(uv, ViewIndex);
}
ivec3 multiview_uv(ivec2 uv) {
	return ivec3(uv, int(ViewIndex));
}
layout(location = 11) in vec4 combined_projected;
#else // USE_MULTIVIEW
#define ViewIndex 0
vec2 multiview_uv(vec2 uv) {
	return uv;
}
ivec2 multiview_uv(ivec2 uv) {
	return uv;
}
#endif // !USE_MULTIVIEW
#if !defined(MODE_RENDER_DEPTH) && !defined(MODE_UNSHADED) && defined(USE_VERTEX_LIGHTING)
#ifdef MODE_VISIBILITY_RESOLVE
vec4 diffuse_light_interp = vec4(0.0);
vec4 specular_light_interp = vec4(0.0);
#else
layout(location = 12) in vec4 diffuse_light_interp;
layout(location = 13) in vec4 specular_light_interp;
#endif
#endif

#if defined(POINT_SIZE_USED) && defined(POINT_COORD_USED)
#ifdef MODE_VISIBILITY_RESOLVE
vec2 point_coord_interp = vec2(0.5);
#else
layout(location = 14) in vec2 point_coord_interp;
#endif
#endif

// GodotNext: vsm_non_nanite (#218). The VSM variant has no depth attachment: a DEPTH write is dropped.
#ifdef MODE_VSM
layout(location = 12) in flat uvec4 vsm_page_info_interp;
layout(location = 13) in float vsm_depth_interp;
float _vsm_unused_frag_depth = 0.0;
#define gl_FragDepth _vsm_unused_frag_depth
#endif

//defines to keep compatibility with vertex

#ifdef USE_MULTIVIEW
#define projection_matrix scene_data.projection_matrix_view[ViewIndex]
#define inv_projection_matrix scene_data.inv_projection_matrix_view[ViewIndex]
#else
#define projection_matrix scene_data.projection_matrix
#define inv_projection_matrix scene_data.inv_projection_matrix
#endif

#define global_time scene_data_block.data.time

#if defined(ENABLE_SSS) && defined(ENABLE_TRANSMITTANCE)
//both required for transmittance to be enabled
#define LIGHT_TRANSMITTANCE_USED
#endif

#ifdef MATERIAL_UNIFORMS_USED
/* clang-format off */
layout(set = MATERIAL_UNIFORM_SET, binding = 0, std140) uniform MaterialUniforms {
#MATERIAL_UNIFORMS
} material;
/* clang-format on */
#endif

#GLOBALS

// GodotNext: nextgeo_shading_bins (#158). The compute form keeps its outputs as globals and stores them.
#ifdef NEXTGEO_RESOLVE_COMPUTE
#include "../nextgeo/resolve_compute_inc.glsl"
#else // !NEXTGEO_RESOLVE_COMPUTE

#ifdef MODE_RENDER_DEPTH

#ifdef MODE_RENDER_MATERIAL

layout(location = 0) out vec4 albedo_output_buffer;
layout(location = 1) out vec4 normal_output_buffer;
layout(location = 2) out vec4 orm_output_buffer;
layout(location = 3) out vec4 emission_output_buffer;
layout(location = 4) out float depth_output_buffer;

#endif // MODE_RENDER_MATERIAL

#ifdef MODE_RENDER_NEXTGEO_FALLBACK
layout(location = 0) out uint nextgeo_fallback_out;
#endif

// GodotNext: avboit (#295). The AVBOIT pre-passes' grids.
#ifdef MODE_AVBOIT_BOUNDS
layout(location = 0) out vec4 avboit_bounds_output;
#endif
#ifdef MODE_AVBOIT_OCCLUSION
layout(location = 0) out vec4 avboit_occlusion_output_0;
layout(location = 1) out vec4 avboit_occlusion_output_1;
layout(location = 2) out vec4 avboit_occlusion_output_2;
layout(location = 3) out vec4 avboit_occlusion_output_3;
#endif

#ifdef MODE_RENDER_NORMAL_ROUGHNESS
layout(location = 0) out vec4 normal_roughness_output_buffer;

// GodotNext: megalights_inputs (#136). Albedo and material sit between normal-roughness and voxel or velocity.
#ifdef MODE_MEGALIGHTS_INPUTS
layout(location = 1) out vec4 ml_albedo_buffer;
layout(location = 2) out vec4 ml_material_buffer;

#ifdef MODE_RENDER_VOXEL_GI
layout(location = 3) out uvec2 voxel_gi_buffer;
#endif

#ifdef MODE_VISIBILITY_RESOLVE
#ifdef MODE_RENDER_VOXEL_GI
layout(location = 4) out uint nextgeo_instance_id;
#ifdef MOTION_VECTORS
layout(location = 5) out vec2 motion_vector;
#ifdef MODE_NEXTGEO_GBUFFER_WRITE
layout(location = 6) out vec4 nextgeo_gbuffer_0_out;
layout(location = 7) out uvec4 nextgeo_gbuffer_1_out;
#endif
#else
#ifdef MODE_NEXTGEO_GBUFFER_WRITE
layout(location = 5) out vec4 nextgeo_gbuffer_0_out;
layout(location = 6) out uvec4 nextgeo_gbuffer_1_out;
#endif
#endif
#else
layout(location = 3) out uint nextgeo_instance_id;
#ifdef MOTION_VECTORS
layout(location = 4) out vec2 motion_vector;
#ifdef MODE_NEXTGEO_GBUFFER_WRITE
layout(location = 5) out vec4 nextgeo_gbuffer_0_out;
layout(location = 6) out uvec4 nextgeo_gbuffer_1_out;
#endif
#else
#ifdef MODE_NEXTGEO_GBUFFER_WRITE
layout(location = 4) out vec4 nextgeo_gbuffer_0_out;
layout(location = 5) out uvec4 nextgeo_gbuffer_1_out;
#endif
#endif
#endif
#elif defined(MOTION_VECTORS)
#ifdef MODE_RENDER_VOXEL_GI
layout(location = 4) out vec2 motion_vector;
#else
layout(location = 3) out vec2 motion_vector;
#endif
#endif

#else

#ifdef MODE_RENDER_VOXEL_GI
layout(location = 1) out uvec2 voxel_gi_buffer;
#endif

#ifdef MODE_VISIBILITY_RESOLVE
#ifdef MODE_RENDER_VOXEL_GI
layout(location = 2) out uint nextgeo_instance_id;
#ifdef MOTION_VECTORS
layout(location = 3) out vec2 motion_vector;
#ifdef MODE_NEXTGEO_GBUFFER_WRITE
layout(location = 4) out vec4 nextgeo_gbuffer_0_out;
layout(location = 5) out uvec4 nextgeo_gbuffer_1_out;
#endif
#else
#ifdef MODE_NEXTGEO_GBUFFER_WRITE
layout(location = 3) out vec4 nextgeo_gbuffer_0_out;
layout(location = 4) out uvec4 nextgeo_gbuffer_1_out;
#endif
#endif
#else
layout(location = 1) out uint nextgeo_instance_id;
#ifdef MOTION_VECTORS
layout(location = 2) out vec2 motion_vector;
#ifdef MODE_NEXTGEO_GBUFFER_WRITE
layout(location = 3) out vec4 nextgeo_gbuffer_0_out;
layout(location = 4) out uvec4 nextgeo_gbuffer_1_out;
#endif
#else
#ifdef MODE_NEXTGEO_GBUFFER_WRITE
layout(location = 2) out vec4 nextgeo_gbuffer_0_out;
layout(location = 3) out uvec4 nextgeo_gbuffer_1_out;
#endif
#endif
#endif
#elif defined(MOTION_VECTORS)
#ifdef MODE_RENDER_VOXEL_GI
layout(location = 2) out vec2 motion_vector;
#else
layout(location = 1) out vec2 motion_vector;
#endif
#endif

#endif // MODE_MEGALIGHTS_INPUTS

#endif //MODE_RENDER_NORMAL
#else // RENDER DEPTH

#ifdef MODE_SEPARATE_SPECULAR

layout(location = 0) out vec4 diffuse_buffer; //diffuse (rgb) and roughness
layout(location = 1) out vec4 specular_buffer; //specular and SSS (subsurface scatter)
#else

layout(location = 0) out vec4 frag_color;
#endif // MODE_SEPARATE_SPECULAR

#endif // RENDER DEPTH

#ifndef MODE_RENDER_DEPTH
#ifdef MOTION_VECTORS
layout(location = 2) out vec2 motion_vector;
#endif
// GodotNext: rr_guides (#205). DLSS-RR albedo guides of the opaque passes, linear RGBA8.
// Pixels no surface covers keep the clear values: 0.5 diffuse, 0 specular, alpha 0.
#ifdef MODE_RR_GUIDES
layout(location = 3) out vec4 rr_diffuse_albedo_buffer;
layout(location = 4) out vec4 rr_specular_albedo_buffer;
#endif
#endif

#endif // !NEXTGEO_RESOLVE_COMPUTE

#include "../scene_forward_aa_inc.glsl"

#if !defined(MODE_RENDER_DEPTH) && !defined(MODE_UNSHADED)

// Default to SPECULAR_SCHLICK_GGX.
#if !defined(SPECULAR_DISABLED) && !defined(SPECULAR_SCHLICK_GGX) && !defined(SPECULAR_TOON)
#define SPECULAR_SCHLICK_GGX
#endif

#include "../environment/nextgi_reflect_inc.glsl"
#include "../scene_forward_gi_inc.glsl"
#include "../scene_forward_lights_inc.glsl"

// GodotNext: nextgi_near_visibility. The share of its ambient light a surface keeps in a crevice. The light that bounces
// between the crevice's walls lifts bright materials more than dark ones: the multi-bounce fit of Jimenez et al.,
// "Practical Real-Time Strategies for Accurate Indirect Occlusion" (2016), never below the visibility itself.
// Surfaces count as at most .5 bright, so white crevices keep their shape. The bounce strength scales each bounce.
vec3 nextgi_near_occlusion(float p_visibility, vec3 p_albedo, float p_bounce_strength) {
	vec3 rho = min(p_albedo, vec3(0.5)) * p_bounce_strength;
	vec3 a = 2.0404 * rho - 0.3324;
	vec3 b = -4.7951 * rho + 0.6417;
	vec3 c = 2.7552 * rho + 0.6903;
	return max(vec3(p_visibility), ((p_visibility * a + b) * p_visibility + c) * p_visibility);
}

#endif //!defined(MODE_RENDER_DEPTH) && !defined(MODE_UNSHADED)

#ifndef MODE_RENDER_DEPTH

vec4 volumetric_fog_process(vec2 screen_uv, float z) {
	vec3 fog_pos = vec3(screen_uv, z * implementation_data.volumetric_fog_inv_length);
	if (fog_pos.z < 0.0) {
		return vec4(0.0, 0.0, 0.0, 1.0);
	} else if (fog_pos.z < 1.0) {
		fog_pos.z = pow(fog_pos.z, implementation_data.volumetric_fog_detail_spread);
	}

#if defined(MODE_VISIBILITY_RESOLVE) || defined(MODE_NEXTGEO_GBUFFER_LIGHTING)
	return textureLod(sampler3D(volumetric_fog_texture, SAMPLER_LINEAR_CLAMP), fog_pos, 0.0);
#else
	return texture(sampler3D(volumetric_fog_texture, SAMPLER_LINEAR_CLAMP), fog_pos);
#endif
}

vec4 fog_process(vec3 vertex) {
	vec3 fog_color = scene_data_block.data.fog_light_color;

	if (scene_data_block.data.fog_aerial_perspective > 0.0) {
		vec3 sky_fog_color = vec3(0.0);
		vec3 cube_view = scene_data_block.data.radiance_inverse_xform * vertex;
		// mip_level always reads from the second mipmap and higher so the fog is always slightly blurred
		float mip_level = mix(1.0 / MAX_ROUGHNESS_LOD, 1.0, 1.0 - (abs(vertex.z) - scene_data_block.data.z_near) / (scene_data_block.data.z_far - scene_data_block.data.z_near));
#ifdef USE_RADIANCE_OCTMAP_ARRAY
		float roughness_lod, blend;
		blend = modf(mip_level * MAX_ROUGHNESS_LOD, roughness_lod);
#if defined(MODE_VISIBILITY_RESOLVE) || defined(MODE_NEXTGEO_GBUFFER_LIGHTING)
		float cube_lod = vec3_to_oct_lod(scene_data_block.data.radiance_inverse_xform * vertex_interp_ddx, scene_data_block.data.radiance_inverse_xform * vertex_interp_ddy, scene_data_block.data.radiance_pixel_size);
#else
		float cube_lod = vec3_to_oct_lod(dFdx(cube_view), dFdy(cube_view), scene_data_block.data.radiance_pixel_size);
#endif
		vec2 cube_uv = vec3_to_oct_with_border(cube_view, vec2(scene_data_block.data.radiance_border_size, 1.0 - scene_data_block.data.radiance_border_size * 2.0));
		vec3 sky_sample_a = textureLod(sampler2DArray(radiance_octmap, DEFAULT_SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP), vec3(cube_uv, roughness_lod), cube_lod).rgb;
		vec3 sky_sample_b = textureLod(sampler2DArray(radiance_octmap, DEFAULT_SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP), vec3(cube_uv, roughness_lod + 1), cube_lod).rgb;
		sky_fog_color = mix(sky_sample_a, sky_sample_b, blend);
#else
		float roughness_lod = mip_level * MAX_ROUGHNESS_LOD;
		vec2 cube_uv = vec3_to_oct_with_border(cube_view, vec2(scene_data_block.data.radiance_border_size, 1.0 - scene_data_block.data.radiance_border_size * 2.0));
		sky_fog_color = textureLod(sampler2D(radiance_octmap, DEFAULT_SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP), cube_uv, roughness_lod).rgb;
#endif //USE_RADIANCE_OCTMAP_ARRAY
		sky_fog_color *= scene_data_block.data.IBL_exposure_normalization;
		fog_color = mix(fog_color, sky_fog_color, scene_data_block.data.fog_aerial_perspective);
	}

	if (scene_data_block.data.fog_sun_scatter > 0.001) {
		vec4 sun_scatter = vec4(0.0);
		float sun_total = 0.0;
		vec3 view = normalize(vertex);

		for (uint i = 0; i < scene_data_block.data.directional_light_count; i++) {
			vec3 light_color = directional_lights.data[i].color * directional_lights.data[i].energy;
			float light_amount = pow(max(dot(view, directional_lights.data[i].direction), 0.0), 8.0);
			fog_color += light_color * light_amount * scene_data_block.data.fog_sun_scatter;
		}
	}

	float fog_amount = 0.0;

	if (sc_use_depth_fog()) {
		float fog_z = smoothstep(scene_data_block.data.fog_depth_begin, scene_data_block.data.fog_depth_end, length(vertex));
		float fog_quad_amount = pow(fog_z, scene_data_block.data.fog_depth_curve) * scene_data_block.data.fog_density;
		fog_amount = fog_quad_amount;
	} else {
		fog_amount = 1 - exp(min(0.0, -length(vertex) * scene_data_block.data.fog_density));
	}

	if (abs(scene_data_block.data.fog_height_density) >= 0.0001) {
		mat4 inv_view_matrix = transpose(mat4(scene_data_block.data.inv_view_matrix[0],
				scene_data_block.data.inv_view_matrix[1],
				scene_data_block.data.inv_view_matrix[2],
				vec4(0.0, 0.0, 0.0, 1.0)));

		float y = (inv_view_matrix * vec4(vertex, 1.0)).y;

		float y_dist = y - scene_data_block.data.fog_height;

		float vfog_amount = 1.0 - exp(min(0.0, y_dist * scene_data_block.data.fog_height_density));

		fog_amount = max(vfog_amount, fog_amount);
	}

	return vec4(fog_color, fog_amount);
}

// GodotNext: megalights_decals (#136), nextgeo_gbuffer_resolve (#322). The MegaLights input
// prepass and Stage A G-buffer write run the decal loop, so the cluster helpers compile for them.
#endif //!MODE_RENDER DEPTH
#if !defined(MODE_RENDER_DEPTH) || defined(MODE_MEGALIGHTS_INPUTS) || defined(MODE_NEXTGEO_GBUFFER_WRITE)

void cluster_get_item_range(uint p_offset, out uint item_min, out uint item_max, out uint item_from, out uint item_to) {
	uint item_min_max = cluster_buffer.data[p_offset];
	item_min = item_min_max & 0xFFFFu;
	item_max = item_min_max >> 16;

	item_from = item_min >> 5;
	item_to = (item_max == 0) ? 0 : ((item_max - 1) >> 5) + 1; //side effect of how it is stored, as item_max 0 means no elements
}

uint cluster_get_range_clip_mask(uint i, uint z_min, uint z_max) {
	int local_min = clamp(int(z_min) - int(i) * 32, 0, 31);
	int mask_width = min(int(z_max) - int(z_min), 32 - local_min);
	return bitfieldInsert(uint(0), uint(0xFFFFFFFF), local_min, mask_width);
}

#endif //!MODE_RENDER DEPTH

#if defined(MODE_RENDER_NORMAL_ROUGHNESS) || defined(MODE_RENDER_MATERIAL)
// https://advances.realtimerendering.com/s2010/Kaplanyan-CryEngine3(SIGGRAPH%202010%20Advanced%20RealTime%20Rendering%20Course).pdf
vec3 encode24(vec3 v) {
	// Unsigned normal (handles most symmetry)
	vec3 vNormalUns = abs(v);
	// Get the major axis for our collapsed cubemap lookup
	float maxNAbs = max(vNormalUns.z, max(vNormalUns.x, vNormalUns.y));
	// Get the collapsed cubemap texture coordinates
	vec2 vTexCoord = vNormalUns.z < maxNAbs ? (vNormalUns.y < maxNAbs ? vNormalUns.yz : vNormalUns.xz) : vNormalUns.xy;
	vTexCoord /= maxNAbs;
	vTexCoord = vTexCoord.x < vTexCoord.y ? vTexCoord.yx : vTexCoord.xy;
	// Stretch:
	vTexCoord.y /= vTexCoord.x;
#ifdef MODE_VISIBILITY_RESOLVE
	float fFittingScale = textureLod(sampler2D(best_fit_normal_texture, SAMPLER_NEAREST_CLAMP), vTexCoord, 0.0).r;
#else
	float fFittingScale = texture(sampler2D(best_fit_normal_texture, SAMPLER_NEAREST_CLAMP), vTexCoord).r;
#endif
	// Make vector touch unit cube
	vec3 result = v / maxNAbs;
	// scale the normal to get the best fit
	result *= fFittingScale;
	return result;
}
#endif // MODE_RENDER_NORMAL_ROUGHNESS

#if defined(MODE_VISIBILITY_RESOLVE) || defined(MODE_NEXTGEO_GBUFFER_LIGHTING)

vec3 _ng_safe_normalize(vec3 v, vec3 fallback) {
	float l = length(v);
	return l > 1e-12 ? (v / l) : fallback;
}

vec3 _ng_d_normalize(vec3 u, vec3 n, vec3 du) {
	return (du - n * dot(n, du)) / max(length(u), 1e-8);
}

vec3 _ng_d_reflect(vec3 i, vec3 di, vec3 n, vec3 dn) {
	return di - 2.0 * ((dot(dn, i) + dot(n, di)) * n + dot(n, i) * dn);
}

#endif // MODE_VISIBILITY_RESOLVE || MODE_NEXTGEO_GBUFFER_LIGHTING

#ifdef MODE_VISIBILITY_RESOLVE

#ifdef USE_DOUBLE_PRECISION
vec3 _ng_quick_two_sum(vec3 a, vec3 b, out vec3 out_p) {
	vec3 s = a + b;
	out_p = b - (s - a);
	return s;
}

vec3 _ng_two_sum(vec3 a, vec3 b, out vec3 out_p) {
	vec3 s = a + b;
	vec3 v = s - a;
	out_p = (a - (s - v)) + (b - v);
	return s;
}

vec3 _ng_double_add_vec3(vec3 base_a, vec3 prec_a, vec3 base_b, vec3 prec_b, out vec3 out_precision) {
	vec3 s, t, se, te;
	s = _ng_two_sum(base_a, base_b, se);
	t = _ng_two_sum(prec_a, prec_b, te);
	se += t;
	s = _ng_quick_two_sum(s, se, se);
	se += te;
	s = _ng_quick_two_sum(s, se, out_precision);
	return s;
}
#endif

#undef projection_matrix
#undef inv_projection_matrix
#undef global_time

// GodotNext: nextgeo_resolve (#323). Per-pixel matrix setup hoisted out of the 3-corner loop
// (built once for current frame, once for previous frame when velocity is written).
struct _NgResolveVertexMatrices {
	mat4 inv_view_matrix;
	mat4 model_matrix;
	mat3 model_normal_matrix;
	mat4 read_view_matrix;
	mat4 modelview;
	mat3 modelview_normal;
};

_NgResolveVertexMatrices _ng_resolve_vertex_setup(
		in uint instance_index,
		in SceneData scene_data,
		in mat3x4 in_model_matrix
#ifdef USE_DOUBLE_PRECISION
		,
		in vec3 model_precision
#endif
) {
	_NgResolveVertexMatrices m;
	m.inv_view_matrix = transpose(mat4(scene_data.inv_view_matrix[0],
			scene_data.inv_view_matrix[1],
			scene_data.inv_view_matrix[2],
			vec4(0.0, 0.0, 0.0, 1.0)));

	m.model_matrix = transpose(mat4(in_model_matrix[0],
			in_model_matrix[1],
			in_model_matrix[2],
			vec4(0.0, 0.0, 0.0, 1.0)));

#ifdef USE_DOUBLE_PRECISION
	vec3 view_precision = scene_data.inv_view_precision.xyz;
#endif

	if (_ng_non_uniform_scale || bool(instances.data[instance_index].flags & INSTANCE_FLAGS_NON_UNIFORM_SCALE)) {
		m.model_normal_matrix = transpose(inverse(mat3(m.model_matrix)));
	} else {
		m.model_normal_matrix = mat3(m.model_matrix);
	}

	m.read_view_matrix = transpose(mat4(scene_data.view_matrix[0],
			scene_data.view_matrix[1],
			scene_data.view_matrix[2],
			vec4(0.0, 0.0, 0.0, 1.0)));

#ifdef USE_DOUBLE_PRECISION
	m.modelview = m.read_view_matrix * m.model_matrix;
	vec3 model_origin = m.model_matrix[3].xyz;
	vec3 temp_precision;
	m.modelview[3].xyz = _ng_double_add_vec3(model_origin, model_precision, m.inv_view_matrix[3].xyz, view_precision, temp_precision);
	m.modelview[3].xyz = mat3(m.read_view_matrix) * m.modelview[3].xyz;
#else
	m.modelview = m.read_view_matrix * m.model_matrix;
#endif
	m.modelview_normal = mat3(m.read_view_matrix) * m.model_normal_matrix;
	return m;
}

void _ng_resolve_vertex_corner(
		in vec3 vertex_input,
		in vec3 normal_input,
		in vec3 tangent_input,
		in vec3 binormal_input,
		in uint instance_index,
		in SceneData scene_data,
		in _NgResolveVertexMatrices _ng_mats,
		out vec4 r_clip_pos) {
	vec4 instance_custom = _ng_instance_custom;
#if defined(COLOR_USED)
	color_interp = color_attrib * _ng_instance_color;
#endif

	mat4 inv_view_matrix = _ng_mats.inv_view_matrix;
	mat4 model_matrix = _ng_mats.model_matrix;
	mat3 model_normal_matrix = _ng_mats.model_normal_matrix;
	mat4 read_model_matrix = model_matrix;

	vec3 vertex = vertex_input;
	vec3 normal_highp = normal_input;
	vec3 tangent = tangent_input;
	vec3 binormal = binormal_input;

	uv_interp = uv_attrib;
	uv2_interp = uv2_attrib;

	vec4 position = vec4(1.0);
	mat4 projection_matrix = scene_data.projection_matrix;
	mat4 inv_projection_matrix = scene_data.inv_projection_matrix;
	vec3 eye_offset = vec3(0.0, 0.0, 0.0);
	float global_time = scene_data.time;

#if !defined(SKIP_TRANSFORM_USED) && defined(VERTEX_WORLD_COORDS_USED)
	vertex = (model_matrix * vec4(vertex, 1.0)).xyz;
#ifdef NORMAL_USED
	normal_highp = model_normal_matrix * normal_highp;
#endif
#ifdef TANGENT_USED
	tangent = mat3(model_matrix) * tangent;
	binormal = mat3(model_matrix) * binormal;
#endif
#endif

	float z_clip_scale = 1.0;
	float roughness_highp = 1.0;
	float point_size = 1.0;

	mat4 read_view_matrix = _ng_mats.read_view_matrix;
	mat4 modelview = _ng_mats.modelview;
	mat3 modelview_normal = _ng_mats.modelview_normal;
	vec2 read_viewport_size = scene_data.viewport_size;

	vec3 _ng_vertex_before_wpo = vertex;
	{
#CODE : RESOLVE_VERTEX
	}

	// GodotNext: nextgeo_vertex_offset (#164, plan §21.4 contract N5). Skip WPO past
	// vertex_offset_disable_distance and clamp offsets to Material.vertex_offset_max so
	// visibility resolve matches the programmable rasterizers.
	if (_ng_skip_vertex_offset) {
		vertex = _ng_vertex_before_wpo;
	} else if ((resolve_push.flags & NEXTGEO_RESOLVE_FLAG_VERTEX_OFFSET) != 0u) {
		vec3 _ng_wpo_delta = vertex - _ng_vertex_before_wpo;
#if !defined(SKIP_TRANSFORM_USED) && defined(VERTEX_WORLD_COORDS_USED)
		float _ng_wpo_scale = max(length(model_matrix[0].xyz), max(length(model_matrix[1].xyz), length(model_matrix[2].xyz)));
		float _ng_wpo_limit = max(resolve_push.vertex_offset_max, 0.0) * _ng_wpo_scale;
#else
		float _ng_wpo_limit = max(resolve_push.vertex_offset_max, 0.0);
#endif
		float _ng_wpo_tol = max(_ng_wpo_limit * 1e-5, 1e-6);
		float _ng_wpo_thresh = _ng_wpo_limit + _ng_wpo_tol;
		float _ng_wpo_len_sq = dot(_ng_wpo_delta, _ng_wpo_delta);
		if (_ng_wpo_len_sq > _ng_wpo_thresh * _ng_wpo_thresh) {
			if (_ng_wpo_limit > 0.0) {
				vertex = _ng_vertex_before_wpo + _ng_wpo_delta * (_ng_wpo_limit * inversesqrt(_ng_wpo_len_sq));
			} else {
				vertex = _ng_vertex_before_wpo;
			}
		}
	}

	vec3 normal = normal_highp;

#if !defined(SKIP_TRANSFORM_USED) && !defined(VERTEX_WORLD_COORDS_USED)
	vertex = (modelview * vec4(vertex, 1.0)).xyz;
#ifdef NORMAL_USED
	normal = modelview_normal * normal;
#endif
#ifdef TANGENT_USED
	tangent = mat3(modelview) * tangent;
	binormal = mat3(modelview) * binormal;
#endif
#endif

#if !defined(SKIP_TRANSFORM_USED) && defined(VERTEX_WORLD_COORDS_USED)
	vertex = (read_view_matrix * vec4(vertex, 1.0)).xyz;
#ifdef NORMAL_USED
	normal = (read_view_matrix * vec4(normal, 0.0)).xyz;
#endif
#ifdef TANGENT_USED
	binormal = (read_view_matrix * vec4(binormal, 0.0)).xyz;
	tangent = (read_view_matrix * vec4(tangent, 0.0)).xyz;
#endif
#endif

	vertex_interp = vertex;
#ifdef NORMAL_USED
	normal_interp = _ng_safe_normalize(normal, vec3(0.0, 0.0, 1.0));
#endif
#ifdef TANGENT_USED
	tangent_interp = _ng_safe_normalize(tangent, vec3(1.0, 0.0, 0.0));
	binormal_interp = _ng_safe_normalize(binormal, vec3(0.0, 1.0, 0.0));
#endif

#ifdef OVERRIDE_POSITION
	r_clip_pos = position;
#else
	r_clip_pos = projection_matrix * vec4(vertex_interp, 1.0);
#endif

#ifdef Z_CLIP_SCALE_USED
	if (!bool(scene_data.flags & SCENE_DATA_FLAGS_IN_SHADOW_PASS)) {
		r_clip_pos.z = mix(r_clip_pos.w, r_clip_pos.z, z_clip_scale);
	}
#endif
}

// GodotNext: nextgeo_displacement (#150, plan §21.4 N11). Evaluates optional spatial displacement()
// with edge-length derivatives for textureGrad() lowering in visibility resolve.
float _ng_eval_displacement(
		in vec3 _ng_disp_vertex,
		in vec3 _ng_disp_normal,
		in vec2 _ng_disp_uv,
		in vec2 _ng_disp_uv2,
		in vec4 _ng_disp_color,
		in vec4 _ng_disp_instance_custom,
		in vec3 _ng_disp_vertex_ddx,
		in vec3 _ng_disp_vertex_ddy,
		in vec3 _ng_disp_normal_ddx,
		in vec3 _ng_disp_normal_ddy,
		in vec2 _ng_disp_uv_ddx,
		in vec2 _ng_disp_uv_ddy,
		in vec2 _ng_disp_uv2_ddx,
		in vec2 _ng_disp_uv2_ddy,
		in vec4 _ng_disp_color_ddx,
		in vec4 _ng_disp_color_ddy,
		in SceneData scene_data) {
	float _ng_displacement = 0.0;
	float global_time = scene_data.time;
	{
#CODE : RESOLVE_DISPLACEMENT
	}
	return _ng_displacement;
}

#ifdef USE_MULTIVIEW
#define projection_matrix scene_data.projection_matrix_view[ViewIndex]
#define inv_projection_matrix scene_data.inv_projection_matrix_view[ViewIndex]
#else
#define projection_matrix scene_data.projection_matrix
#define inv_projection_matrix scene_data.inv_projection_matrix
#endif
#define global_time scene_data_block.data.time

#endif // MODE_VISIBILITY_RESOLVE

void fragment_shader(in SceneData scene_data) {
	uint instance_index = instance_index_interp;

#ifdef PREMUL_ALPHA_USED
	float premul_alpha = 1.0;
#endif // PREMUL_ALPHA_USED
	//lay out everything, whatever is unused is optimized away anyway
	vec3 vertex = vertex_interp;
#ifdef USE_MULTIVIEW
	vec3 eye_offset = scene_data.eye_offset[ViewIndex].xyz;
	vec3 view_highp = -normalize(vertex_interp - eye_offset);

	// UV in our combined frustum space is used for certain screen uv processes where it's
	// overkill to render separate left and right eye views
	vec2 combined_uv = (combined_projected.xy / combined_projected.w) * 0.5 + 0.5;
#else
	vec3 eye_offset = vec3(0.0, 0.0, 0.0);
	vec3 view_highp = -normalize(vertex_interp);
#endif
	vec3 albedo_highp = vec3(1.0);
	vec3 backlight = vec3(0.0);
	vec4 transmittance_color = vec4(0.0, 0.0, 0.0, 1.0);
	float transmittance_depth = 0.0;
	float transmittance_boost = 0.0;
	float metallic_highp = 0.0;
	float specular = 0.5;
	vec3 emission = vec3(0.0);
	float roughness_highp = 1.0;
	float rim = 0.0;
	float rim_tint = 0.0;
	float clearcoat = 0.0;
	float clearcoat_roughness = 0.0;
	float anisotropy = 0.0;
	vec2 anisotropy_flow = vec2(1.0, 0.0);
	vec3 energy_compensation = vec3(1.0);
	vec4 fog = vec4(0.0, 0.0, 0.0, 1.0);
#ifdef MODE_RR_GUIDES
	// GodotNext: rr_guides (#205). The factor the indirect specular light is scaled by.
	vec3 rr_specular_albedo = vec3(0.0);
#endif
#if defined(CUSTOM_RADIANCE_USED)
	vec4 custom_radiance = vec4(0.0);
#endif
#if defined(CUSTOM_IRRADIANCE_USED)
	vec4 custom_irradiance = vec4(0.0);
#endif

	float ao = 1.0;
	float ao_light_affect = 0.0;

	float alpha_highp = float(instances.data[instance_index].flags >> INSTANCE_FLAGS_FADE_SHIFT) / float(255.0);

#ifdef MODE_NEXTGEO_GBUFFER_LIGHTING
	vec3 binormal = vec3(0.0);
	vec3 tangent = vec3(0.0);
	vec2 screen_uv = NEXTGEO_FRAG_COORD.xy * scene_data.screen_pixel_size;
	float sss_strength = 0.0;
	mat4 inv_view_matrix = transpose(mat4(scene_data.inv_view_matrix[0],
			scene_data.inv_view_matrix[1],
			scene_data.inv_view_matrix[2],
			vec4(0.0, 0.0, 0.0, 1.0)));
	mat4 read_view_matrix = transpose(mat4(scene_data.view_matrix[0],
			scene_data.view_matrix[1],
			scene_data.view_matrix[2],
			vec4(0.0, 0.0, 0.0, 1.0)));
	vec2 read_viewport_size = scene_data.viewport_size;
	vec3 albedo = _ng_gbuffer_albedo;
	float roughness = _ng_gbuffer_roughness;
	vec3 normal = _ng_gbuffer_normal;
	vec3 geo_normal = _ng_gbuffer_geo_normal;
	emission = _ng_gbuffer_emission;
	float metallic = _ng_gbuffer_metallic;
	specular = _ng_gbuffer_specular;
	ao = _ng_gbuffer_ao;
	ao_light_affect = _ng_gbuffer_ao_light_affect;
	float alpha = 1.0;
	vec3 view = view_highp;
#else // !MODE_NEXTGEO_GBUFFER_LIGHTING
#ifdef TANGENT_USED
	vec3 binormal = binormal_interp;
	vec3 tangent = tangent_interp;
#else
	vec3 binormal = vec3(0.0);
	vec3 tangent = vec3(0.0);
#endif

#ifdef NORMAL_USED
	vec3 normal_highp = normal_interp;
#if defined(DO_SIDE_CHECK)
#ifdef MODE_VISIBILITY_RESOLVE
	if (!_ng_front_facing) {
		normal_highp = -normal_highp;
		normal_interp_ddx = -normal_interp_ddx;
		normal_interp_ddy = -normal_interp_ddy;
	}
#else
	if (!gl_FrontFacing) {
		normal_highp = -normal_highp;
	}
#endif
#endif // DO_SIDE_CHECK
#endif // NORMAL_USED

#ifdef UV_USED
	vec2 uv = uv_interp;
#endif

#if defined(UV2_USED) || defined(USE_LIGHTMAP)
	vec2 uv2 = uv2_interp;
#endif

#if defined(COLOR_USED)
	vec4 color = color_interp;
#endif

#if defined(NORMAL_MAP_USED)

	vec3 normal_map = vec3(0.5);
#endif

#if defined(BENT_NORMAL_MAP_USED)
	vec3 bent_normal_vector = vec3(0.5);
	vec3 bent_normal_map = vec3(0.5);
#endif

	float normal_map_depth = 1.0;

	vec2 screen_uv = NEXTGEO_FRAG_COORD.xy * scene_data.screen_pixel_size; // GodotNext: nextgeo_shading_bins (#158)

	float sss_strength = 0.0;

#ifdef ALPHA_SCISSOR_USED
	float alpha_scissor_threshold = 1.0;
#endif // ALPHA_SCISSOR_USED

#ifdef ALPHA_HASH_USED
	float alpha_hash_scale = 1.0;
#endif // ALPHA_HASH_USED

#ifdef ALPHA_ANTIALIASING_EDGE_USED
	float alpha_antialiasing_edge = 0.0;
	vec2 alpha_texture_coordinate = vec2(0.0, 0.0);
#endif // ALPHA_ANTIALIASING_EDGE_USED

	mat4 inv_view_matrix = transpose(mat4(scene_data.inv_view_matrix[0],
			scene_data.inv_view_matrix[1],
			scene_data.inv_view_matrix[2],
			vec4(0.0, 0.0, 0.0, 1.0)));
#ifdef MODE_VISIBILITY_RESOLVE
	mat4 read_model_matrix = transpose(mat4(_ng_model_xform[0],
			_ng_model_xform[1],
			_ng_model_xform[2],
			vec4(0.0, 0.0, 0.0, 1.0)));
#else
	mat4 read_model_matrix = transpose(mat4(instances.data[instance_index].transform[0],
			instances.data[instance_index].transform[1],
			instances.data[instance_index].transform[2],
			vec4(0.0, 0.0, 0.0, 1.0)));
#endif

#ifdef LIGHT_VERTEX_USED
	vec3 light_vertex = vertex;
#endif //LIGHT_VERTEX_USED

	mat3 model_normal_matrix;
#ifdef MODE_VISIBILITY_RESOLVE
	if (_ng_non_uniform_scale || bool(instances.data[instance_index].flags & INSTANCE_FLAGS_NON_UNIFORM_SCALE)) {
#else
	if (bool(instances.data[instance_index].flags & INSTANCE_FLAGS_NON_UNIFORM_SCALE)) {
#endif
		model_normal_matrix = transpose(inverse(mat3(read_model_matrix)));
	} else {
		model_normal_matrix = mat3(read_model_matrix);
	}

	mat4 read_view_matrix = transpose(mat4(scene_data.view_matrix[0],
			scene_data.view_matrix[1],
			scene_data.view_matrix[2],
			vec4(0.0, 0.0, 0.0, 1.0)));
	vec2 read_viewport_size = scene_data.viewport_size;
	// GodotNext: vsm_non_nanite (#218). The vertex stage's camera: VERTEX is in the light's view space.
#ifdef MODE_VSM
	vsm_map_view(vsm_maps.data[vsm_page_info_interp.z], scene_data.main_cam_inv_view_matrix[3].xyz, read_view_matrix, inv_view_matrix);
#endif

#ifdef MODE_RENDER_NEXTGI_TRANSLUCENCY_MARK
	frag_color = vec4(mat3(inv_view_matrix) * vertex, 1.0);
	return;
#endif

#ifdef POINT_COORD_USED
#ifdef POINT_SIZE_USED
	vec2 point_coord;
	if (sc_emulate_point_size) {
		point_coord = point_coord_interp;
	} else {
#ifdef MODE_VISIBILITY_RESOLVE
		point_coord = vec2(0.5);
#else
		point_coord = gl_PointCoord;
#endif
	}
#else // !POINT_SIZE_USED
	vec2 point_coord = vec2(0.5);
#endif
#endif

#ifdef DEPTH_OFFSET_USED
	float depth_offset = 0.0;
#endif

	{
#CODE : FRAGMENT
	}

#ifdef DEPTH_OFFSET_USED
	float depth_offset_clamped = (depth_offset > 0.0) ? min(depth_offset, 1e15) : 0.0;
#endif

	float roughness = roughness_highp;
	float metallic = metallic_highp;
	vec3 albedo = albedo_highp;
	float alpha = alpha_highp;
#ifdef NORMAL_USED
	vec3 normal = normal_highp;
#endif

#ifdef LIGHT_TRANSMITTANCE_USED
	transmittance_color.a *= sss_strength;
#endif

#ifdef LIGHT_VERTEX_USED
	vertex = light_vertex;
#ifdef USE_MULTIVIEW
	vec3 view = -normalize(vertex - eye_offset);
#else
	vec3 view = -normalize(vertex);
#endif //USE_MULTIVIEW
#else
	vec3 view = view_highp;
#endif //LIGHT_VERTEX_USED

#ifdef NORMAL_USED
	vec3 geo_normal = normalize(normal);
#ifdef MODE_VISIBILITY_RESOLVE
	vec3 geo_normal_ddx = _ng_d_normalize(normal, geo_normal, normal_interp_ddx);
	vec3 geo_normal_ddy = _ng_d_normalize(normal, geo_normal, normal_interp_ddy);
#endif
#endif // NORMAL_USED
#ifdef MODE_VISIBILITY_RESOLVE
	ao *= _ng_voxel_ao;
#if defined(LIGHT_BACKLIGHT_USED) || defined(ALPHA_SCISSOR_USED)
	if (_ng_skip_masked_discard) {
		// Multi-leaf volumetric foliage voxels integrate many leaf orientations per cell;
		// broaden effective microfacet roughness to suppress sub-texel mirror fireflies
		// and damp specular inside occluded interior crown voxels.
		roughness = max(roughness, 0.62);
		specular *= _ng_voxel_ao;
	}
#endif
#endif

#ifndef USE_SHADOW_TO_OPACITY

#ifdef ALPHA_SCISSOR_USED
#ifdef MODE_RENDER_MATERIAL
	if (alpha < alpha_scissor_threshold) {
		alpha = 0.0;
	} else {
		alpha = 1.0;
	}
#elif defined(NEXTGEO_RESOLVE_COMPUTE)
	// GodotNext: nextgeo_shading_bins (#321 Part 2). Programmable raster bins already decided coverage.
#elif defined(MODE_VISIBILITY_RESOLVE)
	if (!_ng_skip_masked_discard && alpha < alpha_scissor_threshold) {
		discard;
	}
#else
	if (alpha < alpha_scissor_threshold) {
		discard;
	}
#endif // MODE_RENDER_MATERIAL
#endif // ALPHA_SCISSOR_USED

#if defined(UV_USED) || defined(STREAMING_LOD_USED)
#if defined(TEXTURE_STREAMING)
#if !defined(MODE_RENDER_DEPTH) || defined(MODE_NEXTGEO_GBUFFER_WRITE)
	if (sc_material_feedback()) {
		// Instance has materials which require feedback.
#if !defined(STREAMING_LOD_USED)
#ifdef MODE_VISIBILITY_RESOLVE
		vec2 uv_ddx = uv_interp_ddx;
		vec2 uv_ddy = uv_interp_ddy;
#else
		vec2 uv_ddx = dFdx(uv_interp);
		vec2 uv_ddy = dFdy(uv_interp);
#endif
#endif

		// GodotNext: nextgeo_shading_bins (#158). A compute invocation is never a helper invocation.
#ifdef NEXTGEO_RESOLVE_COMPUTE
		if (true) {
#else
		if (!gl_HelperInvocation) {
#endif
#if defined(STREAMING_LOD_USED)
			// The shader supplied the level itself.
			float footprint_sq = streaming_footprint_sq_from_lod(streaming_lod);
#else
			// Calculate the mip level needed for the current fragment based on UV derivatives.
			float footprint_sq = streaming_footprint_sq(uv_ddx, uv_ddy);
#endif

			// Bitwise NOT inverts the ordering so that smaller footprint_sq (higher quality)
			// maps to larger uint values, allowing atomicMax with a 0-cleared buffer.
			uint required_mip = ~floatBitsToUint(footprint_sq);

			// Reduce atomic contention using subgroup operations.
			// Find maximum inverted mip level across all invocations in the subgroup, then only
			// one invocation performs the atomic write.
			// Right now this assumes all invocations will have the same instance index.
			// If that is not true then probably need a subgroupAllEqual check first + fallback.
			uint subgroup_max_mip = subgroupMax(required_mip);
			if (subgroupElect()) {
#ifdef MODE_VISIBILITY_RESOLVE
				const uint material_feedback_index = resolve_push.material_feedback_index;
				if (material_feedback_index != 0xFFFFFFFFu) {
					atomicMax(material_feedback.data[material_feedback_index], subgroup_max_mip);
				}
#else
				const uint material_feedback_index = instances.data[instance_index].material_feedback_index;
				atomicMax(material_feedback.data[material_feedback_index], subgroup_max_mip);
#endif
			}
		}
	}
#endif // MODE_RENDER_DEPTH
#endif // TEXTURE_STREAMING
#endif // UV_USED || STREAMING_LOD_USED

// alpha hash can be used in unison with alpha antialiasing
#if defined(ALPHA_HASH_USED) && !defined(NEXTGEO_RESOLVE_COMPUTE)
	mat4 _ng_inv_model = inverse(read_model_matrix);
	vec3 object_pos = (_ng_inv_model * inv_view_matrix * vec4(vertex, 1.0)).xyz;
#ifdef MODE_RENDER_MATERIAL
	if (alpha < compute_alpha_hash_threshold(object_pos, alpha_hash_scale)) {
		alpha = 0.0;
	} else {
		alpha = 1.0;
	}
#elif defined(MODE_VISIBILITY_RESOLVE)
	if (!_ng_skip_masked_discard) {
		mat3 _ng_view_to_object = mat3(_ng_inv_model) * mat3(inv_view_matrix);
		vec3 _ng_object_pos_ddx = _ng_view_to_object * vertex_interp_ddx;
		vec3 _ng_object_pos_ddy = _ng_view_to_object * vertex_interp_ddy;
		if (alpha < compute_alpha_hash_threshold_grad(object_pos, _ng_object_pos_ddx, _ng_object_pos_ddy, alpha_hash_scale)) {
			discard;
		}
	}
#else
	if (alpha < compute_alpha_hash_threshold(object_pos, alpha_hash_scale)) {
		discard;
	}
#endif // MODE_RENDER_MATERIAL
#endif // ALPHA_HASH_USED && !NEXTGEO_RESOLVE_COMPUTE

// If we are not edge antialiasing, we need to remove the output alpha channel from scissor and hash
#if (defined(ALPHA_SCISSOR_USED) || defined(ALPHA_HASH_USED)) && !defined(ALPHA_ANTIALIASING_EDGE_USED) && !defined(MODE_RENDER_MATERIAL)
	alpha = 1.0;
#endif

#ifdef ALPHA_ANTIALIASING_EDGE_USED
// If alpha scissor is used, we must further the edge threshold, otherwise we won't get any edge feather
#ifdef ALPHA_SCISSOR_USED
	alpha_antialiasing_edge = clamp(alpha_scissor_threshold + alpha_antialiasing_edge, 0.0, 1.0);
#endif
	alpha = compute_alpha_antialiasing_edge(alpha, alpha_texture_coordinate, alpha_antialiasing_edge);
#endif // ALPHA_ANTIALIASING_EDGE_USED

#ifdef MODE_RENDER_DEPTH
// GodotNext: avboit (#295). The AVBOIT pre-passes record translucency, which this threshold would drop.
#if (defined(USE_OPAQUE_PREPASS) || defined(ALPHA_ANTIALIASING_EDGE_USED)) && !defined(MODE_AVBOIT_PREPASS)
	if (alpha < scene_data.opaque_prepass_threshold) {
		discard;
	}
#endif // USE_OPAQUE_PREPASS || ALPHA_ANTIALIASING_EDGE_USED
// GodotNext: nextgeo_shading_bins (#158). NextGeo's compute shading bins never run in the front-layer pass.
#if defined(MODE_RENDER_NORMAL_ROUGHNESS) && !defined(NEXTGEO_RESOLVE_COMPUTE)
	if (bool(scene_data.flags & SCENE_DATA_FLAGS_NEXTGI_FRONT_LAYER)) {
		float opaque_depth = texelFetch(nextgi_front_layer_opaque_depth, ivec2(gl_FragCoord.xy), 0).r;
		if (alpha < 0.1 || gl_FragCoord.z < opaque_depth) {
			discard;
		}
	}
#endif
#endif // MODE_RENDER_DEPTH

#endif // !USE_SHADOW_TO_OPACITY

#if defined(NORMAL_MAP_USED)
	normal_map.xy = normal_map.xy * 2.0 - 1.0;
	normal_map.z = sqrt(max(0.0, 1.0 - dot(normal_map.xy, normal_map.xy))); //always ignore Z, as it can be RG packed, Z may be pos/neg, etc.

	// Tangent-space transformation is performed using unnormalized TBN vectors, per MikkTSpace.
	// See: http://www.mikktspace.com/
	normal = normalize(mix(normal, tangent * normal_map.x + binormal * normal_map.y + normal * normal_map.z, normal_map_depth));
#elif defined(NORMAL_USED)
	normal = geo_normal;
#endif // NORMAL_MAP_USED

#ifdef BENT_NORMAL_MAP_USED
	bent_normal_map.xy = bent_normal_map.xy * 2.0 - 1.0;
	bent_normal_map.z = sqrt(max(0.0, 1.0 - dot(bent_normal_map.xy, bent_normal_map.xy)));

	bent_normal_vector = normalize(tangent * bent_normal_map.x + binormal * bent_normal_map.y + normal * bent_normal_map.z);
#endif

#ifdef LIGHT_ANISOTROPY_USED

	if (anisotropy > 0.01) {
		mat3 rot = mat3(normalize(tangent), normalize(binormal), normal);
		// Make local to space.
		tangent = normalize(rot * vec3(anisotropy_flow.x, anisotropy_flow.y, 0.0));
		binormal = normalize(rot * vec3(-anisotropy_flow.y, anisotropy_flow.x, 0.0));
	}

#endif

#ifdef ENABLE_CLIP_ALPHA
#ifdef MODE_RENDER_MATERIAL
	if (albedo.a < 0.99) {
		// Used for doublepass and shadowmapping.
		albedo.a = 0.0;
		alpha = 0.0;
	} else {
		albedo.a = 1.0;
		alpha = 1.0;
	}
#else
	if (albedo.a < 0.99) {
		//used for doublepass and shadowmapping
		discard;
	}
#endif // MODE_RENDER_MATERIAL
#endif // ENABLE_CLIP_ALPHA
#endif // !MODE_NEXTGEO_GBUFFER_LIGHTING

	/////////////////////// FOG //////////////////////
#ifndef MODE_RENDER_DEPTH

#ifndef FOG_DISABLED
#ifdef MODE_NEXTGEO_GBUFFER_LIGHTING
	if ((_ng_gbuffer_flags & NEXTGEO_GBUFFER_FLAG_FOG_DISABLED) == 0u) {
#endif
#ifndef CUSTOM_FOG_USED
	// fog must be processed as early as possible and then packed.
	// to maximize VGPR usage
	// Draw "fixed" fog before volumetric fog to ensure volumetric fog can appear in front of the sky.

	if (bool(scene_data.flags & SCENE_DATA_FLAGS_USE_FOG)) {
		fog = fog_process(vertex);
		// Premultiply by opacity and convert opacity to transmittance to match volumetric fog.
		fog.rgb *= fog.a;
		fog.a = 1.0 - fog.a;
	}

	if (implementation_data.volumetric_fog_enabled) {
#ifdef USE_MULTIVIEW
		vec4 volumetric_fog = volumetric_fog_process(combined_uv, -vertex.z);
#else
		vec4 volumetric_fog = volumetric_fog_process(screen_uv, -vertex.z);
#endif
		vec4 res = vec4(0.0);
		if (bool(scene_data.flags & SCENE_DATA_FLAGS_USE_FOG)) {
			//must use the full blending equation here to blend fogs
			if (sc_fog_use_legacy_blending()) {
				res.a = mix(0.0, fog.a, volumetric_fog.a);
				res.rgb = mix(volumetric_fog.rgb, fog.rgb, volumetric_fog.a);
			} else {
				res.a = fog.a * volumetric_fog.a;
				res.rgb = fog.rgb * volumetric_fog.a + volumetric_fog.rgb;
			}
		} else {
			res = volumetric_fog;
			if (sc_fog_use_legacy_blending()) {
				res.rgb *= 1.0 - res.a;
			}
		}
		fog = res;
	}
#else
	// Premultiply by opacity and convert opacity to transmittance to match volumetric fog.
	fog.rgb *= fog.a;
	fog.a = 1.0 - fog.a;
#endif //!CUSTOM_FOG_USED
#ifdef MODE_NEXTGEO_GBUFFER_LIGHTING
	}
#endif

	uint fog_rg = packHalf2x16(fog.rg);
	uint fog_ba = packHalf2x16(fog.ba);

#endif //!FOG_DISABLED
#endif //!MODE_RENDER_DEPTH

	/////////////////////// DECALS ////////////////////////////////

// GodotNext: megalights_decals (#136), nextgeo_gbuffer_resolve (#322). The MegaLights input
// prepass and Stage A G-buffer write apply decal albedo, normal, ORM and emission so ml_albedo,
// ml_material and the compact G-buffer hold post-decal values while normal-roughness keeps its
// pre-decal §6.3 encoding.
#if !defined(MODE_RENDER_DEPTH) || defined(MODE_MEGALIGHTS_INPUTS) || defined(MODE_NEXTGEO_GBUFFER_WRITE)
#if defined(MODE_MEGALIGHTS_INPUTS) || defined(MODE_NEXTGEO_GBUFFER_WRITE)
	vec3 ml_pre_decal_normal = normal;
	float ml_pre_decal_roughness = roughness;
#endif

#ifdef USE_MULTIVIEW
	uvec2 cluster_pos = uvec2(combined_uv.xy / scene_data.screen_pixel_size) >> implementation_data.cluster_shift;
#else
	uvec2 cluster_pos = uvec2(NEXTGEO_FRAG_COORD.xy) >> implementation_data.cluster_shift; // GodotNext: nextgeo_shading_bins (#158)
#endif
	uint cluster_offset = (implementation_data.cluster_width * cluster_pos.y + cluster_pos.x) * (implementation_data.max_cluster_element_count_div_32 + 32);

	uint cluster_z = uint(clamp((-vertex.z / scene_data.z_far) * 32.0, 0.0, 31.0));

	//used for interpolating anything cluster related
#if defined(MODE_VISIBILITY_RESOLVE) || defined(MODE_NEXTGEO_GBUFFER_LIGHTING)
	vec3 vertex_ddx = vertex_interp_ddx;
	vec3 vertex_ddy = vertex_interp_ddy;
#else
	vec3 vertex_ddx = dFdx(vertex);
	vec3 vertex_ddy = dFdy(vertex);
#endif

#ifndef MODE_NEXTGEO_GBUFFER_LIGHTING
	{ // process decals

		uint cluster_decal_offset = cluster_offset + implementation_data.cluster_type_size * 3;

		uint item_min;
		uint item_max;
		uint item_from;
		uint item_to;

		cluster_get_item_range(cluster_decal_offset + implementation_data.max_cluster_element_count_div_32 + cluster_z, item_min, item_max, item_from, item_to);

		item_from = subgroupBroadcastFirst(subgroupMin(item_from));
		item_to = subgroupBroadcastFirst(subgroupMax(item_to));

		for (uint i = item_from; i < item_to; i++) {
			uint mask = cluster_buffer.data[cluster_decal_offset + i];
			mask &= cluster_get_range_clip_mask(i, item_min, item_max);

			uint merged_mask = subgroupBroadcastFirst(subgroupOr(mask));
			while (merged_mask != 0) {
				uint bit = findMSB(merged_mask);
				merged_mask &= ~(1u << bit);

				if (((1u << bit) & mask) == 0) { //do not process if not originally here
					continue;
				}

				uint decal_index = 32 * i + bit;

				if (!bool(decals.data[decal_index].mask & instances.data[instance_index].layer_mask)) {
					continue; //not masked
				}

				vec3 uv_local = (decals.data[decal_index].xform * vec4(vertex, 1.0)).xyz;
				if (any(lessThan(uv_local, vec3(0.0, -1.0, 0.0))) || any(greaterThan(uv_local, vec3(1.0)))) {
					continue; //out of decal
				}

				float fade = pow(1.0 - (uv_local.y > 0.0 ? uv_local.y : -uv_local.y), uv_local.y > 0.0 ? decals.data[decal_index].upper_fade : decals.data[decal_index].lower_fade);

				if (decals.data[decal_index].normal_fade > 0.0) {
					fade *= smoothstep(decals.data[decal_index].normal_fade, 1.0, dot(geo_normal, decals.data[decal_index].normal) * 0.5 + 0.5);
				}

				//we need ddx/ddy for mipmaps, so simulate them
				vec2 ddx = (decals.data[decal_index].xform * vec4(vertex_ddx, 0.0)).xz;
				vec2 ddy = (decals.data[decal_index].xform * vec4(vertex_ddy, 0.0)).xz;

				if (decals.data[decal_index].albedo_rect != vec4(0.0)) {
					//has albedo
					vec4 decal_albedo;
					if (sc_decal_use_mipmaps()) {
						decal_albedo = textureGrad(sampler2D(decal_atlas_srgb, decal_sampler), uv_local.xz * decals.data[decal_index].albedo_rect.zw + decals.data[decal_index].albedo_rect.xy, ddx * decals.data[decal_index].albedo_rect.zw, ddy * decals.data[decal_index].albedo_rect.zw);
					} else {
						decal_albedo = textureLod(sampler2D(decal_atlas_srgb, decal_sampler), uv_local.xz * decals.data[decal_index].albedo_rect.zw + decals.data[decal_index].albedo_rect.xy, 0.0);
					}
					decal_albedo *= decals.data[decal_index].modulate;
					decal_albedo.a *= fade;
					albedo = mix(albedo, decal_albedo.rgb, decal_albedo.a * decals.data[decal_index].albedo_mix);

					if (decals.data[decal_index].normal_rect != vec4(0.0)) {
						vec3 decal_normal;
						if (sc_decal_use_mipmaps()) {
							decal_normal = textureGrad(sampler2D(decal_atlas, decal_sampler), uv_local.xz * decals.data[decal_index].normal_rect.zw + decals.data[decal_index].normal_rect.xy, ddx * decals.data[decal_index].normal_rect.zw, ddy * decals.data[decal_index].normal_rect.zw).xyz;
						} else {
							decal_normal = textureLod(sampler2D(decal_atlas, decal_sampler), uv_local.xz * decals.data[decal_index].normal_rect.zw + decals.data[decal_index].normal_rect.xy, 0.0).xyz;
						}
						decal_normal.xy = decal_normal.xy * vec2(2.0, -2.0) - vec2(1.0, -1.0); //users prefer flipped y normal maps in most authoring software
						decal_normal.z = sqrt(max(0.0, 1.0 - dot(decal_normal.xy, decal_normal.xy)));
						//convert to view space, use xzy because y is up
						decal_normal = (decals.data[decal_index].normal_xform * decal_normal.xzy).xyz;

						normal = normalize(mix(normal, decal_normal, decal_albedo.a));
					}

					if (decals.data[decal_index].orm_rect != vec4(0.0)) {
						vec3 decal_orm;
						if (sc_decal_use_mipmaps()) {
							decal_orm = textureGrad(sampler2D(decal_atlas, decal_sampler), uv_local.xz * decals.data[decal_index].orm_rect.zw + decals.data[decal_index].orm_rect.xy, ddx * decals.data[decal_index].orm_rect.zw, ddy * decals.data[decal_index].orm_rect.zw).xyz;
						} else {
							decal_orm = textureLod(sampler2D(decal_atlas, decal_sampler), uv_local.xz * decals.data[decal_index].orm_rect.zw + decals.data[decal_index].orm_rect.xy, 0.0).xyz;
						}
						ao = mix(ao, decal_orm.r, decal_albedo.a);
						roughness = mix(roughness, decal_orm.g, decal_albedo.a);
						metallic = mix(metallic, decal_orm.b, decal_albedo.a);
					}
				}

				if (decals.data[decal_index].emission_rect != vec4(0.0)) {
					//emission is additive, so its independent from albedo
					if (sc_decal_use_mipmaps()) {
						emission += textureGrad(sampler2D(decal_atlas_srgb, decal_sampler), uv_local.xz * decals.data[decal_index].emission_rect.zw + decals.data[decal_index].emission_rect.xy, ddx * decals.data[decal_index].emission_rect.zw, ddy * decals.data[decal_index].emission_rect.zw).xyz * decals.data[decal_index].modulate.rgb * decals.data[decal_index].emission_energy * fade;
					} else {
						emission += textureLod(sampler2D(decal_atlas_srgb, decal_sampler), uv_local.xz * decals.data[decal_index].emission_rect.zw + decals.data[decal_index].emission_rect.xy, 0.0).xyz * decals.data[decal_index].modulate.rgb * decals.data[decal_index].emission_energy * fade;
					}
				}
			}
		}
	}
#endif // !MODE_NEXTGEO_GBUFFER_LIGHTING

	//pack albedo until needed again, saves 2 VGPRs in the meantime

	// GodotNext: megalights_decals (#136), nextgeo_gbuffer_resolve (#322).
#ifdef MODE_NEXTGEO_GBUFFER_WRITE
	vec3 _ng_gb_normal = normal;
	float _ng_gb_roughness = roughness;
#endif
#if defined(MODE_MEGALIGHTS_INPUTS) || defined(MODE_NEXTGEO_GBUFFER_WRITE)
	normal = ml_pre_decal_normal;
	roughness = ml_pre_decal_roughness;
#endif
#endif //not render depth
	/////////////////////// LIGHTING //////////////////////////////

#if defined(NORMAL_USED) && !defined(MODE_NEXTGEO_GBUFFER_LIGHTING)
	if (bool(scene_data.flags & SCENE_DATA_FLAGS_USE_ROUGHNESS_LIMITER)) {
		//https://www.jp.square-enix.com/tech/library/pdf/ImprovedGeometricSpecularAA.pdf
		float roughness2 = roughness * roughness;
#ifdef MODE_VISIBILITY_RESOLVE
		vec3 dndu = geo_normal_ddx, dndv = geo_normal_ddy;
#else
		vec3 dndu = dFdx(normal), dndv = dFdy(normal);
#endif
		float variance = scene_data.roughness_limiter_amount * (dot(dndu, dndu) + dot(dndv, dndv));
		float kernelRoughness2 = min(2.0 * variance, scene_data.roughness_limiter_limit); //limit effect
		float filteredRoughness2 = min(1.0, roughness2 + kernelRoughness2);
		roughness = sqrt(filteredRoughness2);

		// Reject very small roughness values. Lack of precision can collapse
		// roughness^4 to 0 in GGX specular equations and cause divisions by zero.
		if (roughness < 0.00000001) {
			roughness = 0.0;
		}
#ifdef MODE_NEXTGEO_GBUFFER_WRITE
		{
			float gb_r2 = _ng_gb_roughness * _ng_gb_roughness;
			float gb_fr2 = min(1.0, gb_r2 + kernelRoughness2);
			_ng_gb_roughness = sqrt(gb_fr2);
			if (_ng_gb_roughness < 0.00000001) {
				_ng_gb_roughness = 0.0;
			}
		}
#endif
	}
#endif
	//apply energy conservation

	vec3 direct_specular_light = vec3(0.0, 0.0, 0.0);
	vec3 indirect_specular_light = vec3(0.0, 0.0, 0.0);
	vec3 diffuse_light = vec3(0.0, 0.0, 0.0);
	vec3 ambient_light = vec3(0.0, 0.0, 0.0);
#if !defined(MODE_UNSHADED) && !defined(MODE_NEXTGEO_GBUFFER_LIGHTING)
	// Used in regular draw pass and when drawing SDFs for SDFGI and materials for VoxelGI.
	emission *= scene_data.emissive_exposure_normalization;
#endif

#if !defined(MODE_RENDER_DEPTH) && !defined(MODE_UNSHADED)
#ifdef MODE_NEXTGEO_GBUFFER_LIGHTING
	if ((_ng_gbuffer_flags & NEXTGEO_GBUFFER_FLAG_UNSHADED) == 0u) {
#endif

#ifndef AMBIENT_LIGHT_DISABLED
// Use bent normal for indirect lighting where possible
#ifdef BENT_NORMAL_MAP_USED
	vec3 indirect_normal = bent_normal_vector;
#else
	vec3 indirect_normal = normal;
#endif

	if (bool(scene_data.flags & SCENE_DATA_FLAGS_USE_REFLECTION_CUBEMAP)) {
#ifdef LIGHT_ANISOTROPY_USED
		// https://google.github.io/filament/Filament.html#lighting/imagebasedlights/anisotropy
		vec3 anisotropic_direction = anisotropy >= 0.0 ? binormal : tangent;
		vec3 anisotropic_tangent = cross(anisotropic_direction, view);
		vec3 anisotropic_normal = cross(anisotropic_tangent, anisotropic_direction);
		vec3 bent_normal = normalize(mix(normal, anisotropic_normal, abs(anisotropy) * clamp(5.0 * roughness, 0.0, 1.0)));
		vec3 ref_vec = reflect(-view, bent_normal);
		ref_vec = mix(ref_vec, bent_normal, roughness * roughness);
#else
		vec3 ref_vec = reflect(-view, normal);
		ref_vec = mix(ref_vec, normal, roughness * roughness);
#endif

		float horizon = min(1.0 + dot(ref_vec, normal), 1.0);
		ref_vec = scene_data.radiance_inverse_xform * ref_vec;

#ifdef USE_RADIANCE_OCTMAP_ARRAY

		float roughness_lod, blend;

		blend = modf(sqrt(roughness) * MAX_ROUGHNESS_LOD, roughness_lod);

#if defined(MODE_VISIBILITY_RESOLVE) || defined(MODE_NEXTGEO_GBUFFER_LIGHTING)
		vec3 ref_vec_ddx = scene_data.radiance_inverse_xform * mix(_ng_d_reflect(-view, -view_ddx, normal, geo_normal_ddx), geo_normal_ddx, roughness * roughness);
		vec3 ref_vec_ddy = scene_data.radiance_inverse_xform * mix(_ng_d_reflect(-view, -view_ddy, normal, geo_normal_ddy), geo_normal_ddy, roughness * roughness);
		float ref_lod = vec3_to_oct_lod(ref_vec_ddx, ref_vec_ddy, scene_data_block.data.radiance_pixel_size);
#else
		float ref_lod = vec3_to_oct_lod(dFdx(ref_vec), dFdy(ref_vec), scene_data_block.data.radiance_pixel_size);
#endif
		vec2 ref_uv = vec3_to_oct_with_border(ref_vec, vec2(scene_data_block.data.radiance_border_size, 1.0 - scene_data_block.data.radiance_border_size * 2.0));
		vec3 indirect_sample_a = textureLod(sampler2DArray(radiance_octmap, DEFAULT_SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP), vec3(ref_uv, roughness_lod), ref_lod).rgb;
		vec3 indirect_sample_b = textureLod(sampler2DArray(radiance_octmap, DEFAULT_SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP), vec3(ref_uv, roughness_lod + 1), ref_lod).rgb;
		indirect_specular_light = mix(indirect_sample_a, indirect_sample_b, blend);

#else
		float roughness_lod = sqrt(roughness) * MAX_ROUGHNESS_LOD;
		vec2 ref_uv = vec3_to_oct_with_border(ref_vec, vec2(scene_data_block.data.radiance_border_size, 1.0 - scene_data_block.data.radiance_border_size * 2.0));
		indirect_specular_light = textureLod(sampler2D(radiance_octmap, DEFAULT_SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP), ref_uv, roughness_lod).rgb;

#endif //USE_RADIANCE_OCTMAP_ARRAY
		indirect_specular_light *= scene_data.IBL_exposure_normalization;
		indirect_specular_light *= horizon * horizon;
		indirect_specular_light *= scene_data.ambient_light_color_energy.a;
	} else if (bool(scene_data.flags & SCENE_DATA_FLAGS_USE_REFLECTION_COLOR)) {
		indirect_specular_light = scene_data.reflection_color.rgb;
	}

#if defined(CUSTOM_RADIANCE_USED)
	indirect_specular_light = mix(indirect_specular_light, custom_radiance.rgb, custom_radiance.a);
#endif

#ifndef USE_LIGHTMAP
	//lightmap overrides everything
#if defined(MODE_VISIBILITY_RESOLVE) || defined(MODE_NEXTGEO_GBUFFER_LIGHTING)
	if (!bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_LIGHTMAP_CAPTURE) && bool(scene_data.flags & SCENE_DATA_FLAGS_USE_AMBIENT_LIGHT)) {
#else
	if (bool(scene_data.flags & SCENE_DATA_FLAGS_USE_AMBIENT_LIGHT)) {
#endif
		ambient_light = scene_data.ambient_light_color_energy.rgb;

		if (bool(scene_data.flags & SCENE_DATA_FLAGS_USE_AMBIENT_CUBEMAP)) {
			vec3 ambient_dir = scene_data.radiance_inverse_xform * indirect_normal;
#ifdef USE_RADIANCE_OCTMAP_ARRAY
#if defined(MODE_VISIBILITY_RESOLVE) || defined(MODE_NEXTGEO_GBUFFER_LIGHTING)
			float ambient_lod = vec3_to_oct_lod(scene_data.radiance_inverse_xform * geo_normal_ddx, scene_data.radiance_inverse_xform * geo_normal_ddy, scene_data_block.data.radiance_pixel_size);
#else
			float ambient_lod = vec3_to_oct_lod(dFdx(ambient_dir), dFdy(ambient_dir), scene_data_block.data.radiance_pixel_size);
#endif
			vec2 ambient_uv = vec3_to_oct_with_border(ambient_dir, vec2(scene_data_block.data.radiance_border_size, 1.0 - scene_data_block.data.radiance_border_size * 2.0));
			vec3 cubemap_ambient = textureLod(sampler2DArray(radiance_octmap, DEFAULT_SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP), vec3(ambient_uv, MAX_ROUGHNESS_LOD), ambient_lod).rgb;
#else
			float roughness_lod = MAX_ROUGHNESS_LOD;
			vec2 ambient_uv = vec3_to_oct_with_border(ambient_dir, vec2(scene_data_block.data.radiance_border_size, 1.0 - scene_data_block.data.radiance_border_size * 2.0));
			vec3 cubemap_ambient = textureLod(sampler2D(radiance_octmap, DEFAULT_SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP), ambient_uv, roughness_lod).rgb;
#endif //USE_RADIANCE_OCTMAP_ARRAY
			cubemap_ambient *= scene_data.IBL_exposure_normalization;
			ambient_light = mix(ambient_light, cubemap_ambient * scene_data.ambient_light_color_energy.a, scene_data.ambient_color_sky_mix);
		}
	}
#endif // USE_LIGHTMAP
#if defined(CUSTOM_IRRADIANCE_USED)
	ambient_light = mix(ambient_light, custom_irradiance.rgb, custom_irradiance.a);
#endif

#ifdef LIGHT_CLEARCOAT_USED
	vec3 cc_specular_light = vec3(0.0);
	vec3 cc_ref_vec = vec3(0.0);

	if (bool(scene_data.flags & SCENE_DATA_FLAGS_USE_REFLECTION_CUBEMAP)) {
		cc_ref_vec = reflect(-view, geo_normal);
		cc_ref_vec = mix(cc_ref_vec, geo_normal, mix(0.001, 0.1, clearcoat_roughness));

		vec3 cc_radiance_ref_vec = scene_data.radiance_inverse_xform * cc_ref_vec;
		float roughness_lod = sqrt(mix(0.001, 0.1, clearcoat_roughness)) * MAX_ROUGHNESS_LOD;
#ifdef USE_RADIANCE_OCTMAP_ARRAY

		float lod, blend;
		blend = modf(roughness_lod, lod);

#ifdef MODE_VISIBILITY_RESOLVE
		float cc_mix = mix(0.001, 0.1, clearcoat_roughness);
		vec3 cc_ref_ddx = scene_data.radiance_inverse_xform * mix(_ng_d_reflect(-view, -view_ddx, geo_normal, geo_normal_ddx), geo_normal_ddx, cc_mix);
		vec3 cc_ref_ddy = scene_data.radiance_inverse_xform * mix(_ng_d_reflect(-view, -view_ddy, geo_normal, geo_normal_ddy), geo_normal_ddy, cc_mix);
		float ref_lod = vec3_to_oct_lod(cc_ref_ddx, cc_ref_ddy, scene_data_block.data.radiance_pixel_size);
#else
		float ref_lod = vec3_to_oct_lod(dFdx(cc_radiance_ref_vec), dFdy(cc_radiance_ref_vec), scene_data_block.data.radiance_pixel_size);
#endif
		vec2 ref_uv = vec3_to_oct_with_border(cc_radiance_ref_vec, vec2(scene_data_block.data.radiance_border_size, 1.0 - scene_data_block.data.radiance_border_size * 2.0));
		vec3 clearcoat_sample_a = textureLod(sampler2DArray(radiance_octmap, DEFAULT_SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP), vec3(ref_uv, lod), ref_lod).rgb;
		vec3 clearcoat_sample_b = textureLod(sampler2DArray(radiance_octmap, DEFAULT_SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP), vec3(ref_uv, lod + 1), ref_lod).rgb;
		vec3 clearcoat_light = mix(clearcoat_sample_a, clearcoat_sample_b, blend);

#else
		vec2 ref_uv = vec3_to_oct_with_border(cc_radiance_ref_vec, vec2(scene_data_block.data.radiance_border_size, 1.0 - scene_data_block.data.radiance_border_size * 2.0));
		vec3 clearcoat_light = textureLod(sampler2D(radiance_octmap, DEFAULT_SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP), ref_uv, roughness_lod).rgb;

#endif //USE_RADIANCE_OCTMAP_ARRAY
		cc_specular_light += clearcoat_light * scene_data.IBL_exposure_normalization * scene_data.ambient_light_color_energy.a;
	} else if (bool(scene_data.flags & SCENE_DATA_FLAGS_USE_REFLECTION_COLOR)) {
		cc_specular_light = scene_data.reflection_color.rgb;
	}
#endif // LIGHT_CLEARCOAT_USED
#endif // !AMBIENT_LIGHT_DISABLED
#endif //!defined(MODE_RENDER_DEPTH) && !defined(MODE_UNSHADED)

	//radiance

/// GI ///
#if !defined(MODE_RENDER_DEPTH) && !defined(MODE_UNSHADED)
#ifndef AMBIENT_LIGHT_DISABLED
#if defined(USE_LIGHTMAP) || defined(MODE_VISIBILITY_RESOLVE) || defined(MODE_NEXTGEO_GBUFFER_LIGHTING)

	//lightmap
	if (bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_LIGHTMAP_CAPTURE)) { //has lightmap capture
		uint index = instances.data[instance_index].gi_offset;

		// The world normal.
		vec3 wnormal = mat3(inv_view_matrix) * indirect_normal;

		// The SH coefficients used for evaluating diffuse data from SH probes.
		const float c[5] = float[](
				0.886227, // l0 				sqrt(1.0/(4.0*PI)) 	* PI
				1.023327, // l1 				sqrt(3.0/(4.0*PI)) 	* PI*2.0/3.0
				0.858086, // l2n2, l2n1, l2p1	sqrt(15.0/(4.0*PI)) * PI*1.0/4.0
				0.247708, // l20 				sqrt(5.0/(16.0*PI)) * PI*1.0/4.0
				0.429043 // l2p2 				sqrt(15.0/(16.0*PI))* PI*1.0/4.0
		);

		ambient_light += (c[0] * lightmap_captures.data[index].sh[0].rgb +
								 c[1] * lightmap_captures.data[index].sh[1].rgb * wnormal.y +
								 c[1] * lightmap_captures.data[index].sh[2].rgb * wnormal.z +
								 c[1] * lightmap_captures.data[index].sh[3].rgb * wnormal.x +
								 c[2] * lightmap_captures.data[index].sh[4].rgb * wnormal.x * wnormal.y +
								 c[2] * lightmap_captures.data[index].sh[5].rgb * wnormal.y * wnormal.z +
								 c[3] * lightmap_captures.data[index].sh[6].rgb * (3.0 * wnormal.z * wnormal.z - 1.0) +
								 c[2] * lightmap_captures.data[index].sh[7].rgb * wnormal.x * wnormal.z +
								 c[4] * lightmap_captures.data[index].sh[8].rgb * (wnormal.x * wnormal.x - wnormal.y * wnormal.y)) *
				scene_data.IBL_exposure_normalization;
	}
#ifdef USE_LIGHTMAP
	else if (bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_LIGHTMAP)) { // has actual lightmap
		bool uses_sh = bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_SH_LIGHTMAP);
		uint ofs = instances.data[instance_index].gi_offset & 0xFFFF;
		uint slice = instances.data[instance_index].gi_offset >> 16;
		vec3 uvw;
		uvw.xy = uv2 * instances.data[instance_index].lightmap_uv_scale.zw + instances.data[instance_index].lightmap_uv_scale.xy;
		uvw.z = float(slice);

		if (uses_sh) {
			uvw.z *= 4.0; //SH textures use 4 times more data
			vec3 lm_light_l0;
			vec3 lm_light_l1n1;
			vec3 lm_light_l1_0;
			vec3 lm_light_l1p1;

			if (sc_use_lightmap_bicubic_filter()) {
				lm_light_l0 = texture_array_bicubic(lightmap_textures[ofs], uvw + vec3(0.0, 0.0, 0.0), lightmaps.data[ofs].light_texture_size).rgb;
				lm_light_l1n1 = (texture_array_bicubic(lightmap_textures[ofs], uvw + vec3(0.0, 0.0, 1.0), lightmaps.data[ofs].light_texture_size).rgb - vec3(0.5)) * 2.0;
				lm_light_l1_0 = (texture_array_bicubic(lightmap_textures[ofs], uvw + vec3(0.0, 0.0, 2.0), lightmaps.data[ofs].light_texture_size).rgb - vec3(0.5)) * 2.0;
				lm_light_l1p1 = (texture_array_bicubic(lightmap_textures[ofs], uvw + vec3(0.0, 0.0, 3.0), lightmaps.data[ofs].light_texture_size).rgb - vec3(0.5)) * 2.0;
			} else {
				lm_light_l0 = textureLod(sampler2DArray(lightmap_textures[ofs], SAMPLER_LINEAR_CLAMP), uvw + vec3(0.0, 0.0, 0.0), 0.0).rgb;
				lm_light_l1n1 = (textureLod(sampler2DArray(lightmap_textures[ofs], SAMPLER_LINEAR_CLAMP), uvw + vec3(0.0, 0.0, 1.0), 0.0).rgb - vec3(0.5)) * 2.0;
				lm_light_l1_0 = (textureLod(sampler2DArray(lightmap_textures[ofs], SAMPLER_LINEAR_CLAMP), uvw + vec3(0.0, 0.0, 2.0), 0.0).rgb - vec3(0.5)) * 2.0;
				lm_light_l1p1 = (textureLod(sampler2DArray(lightmap_textures[ofs], SAMPLER_LINEAR_CLAMP), uvw + vec3(0.0, 0.0, 3.0), 0.0).rgb - vec3(0.5)) * 2.0;
			}

			mat3 normal_xform = mat3(lightmaps.data[ofs].normal_xform_and_specular_intensity);
			vec3 n = normalize(normal_xform * indirect_normal);
			float en = lightmaps.data[ofs].exposure_normalization;

			vec3 sh_light = lm_light_l0;
			sh_light += lm_light_l0 * lm_light_l1n1 * n.y * 4.0;
			sh_light += lm_light_l0 * lm_light_l1_0 * n.z * 4.0;
			sh_light += lm_light_l0 * lm_light_l1p1 * n.x * 4.0;
			sh_light *= lightmaps.data[ofs].exposure_normalization;
			ambient_light += sh_light;

			if (sc_use_lightmap_specular()) {
				// fake specular light to create some direct light specular lobes for directional lightmaps.
				// https://media.contentapi.ea.com/content/dam/eacom/frostbite/files/gdc2018-precomputedgiobalilluminationinfrostbite.pdf (slides 66-71)
				const vec3 luminance_weights = vec3(0.2126, 0.7152, 0.0722);
				vec3 l1 = vec3(
						dot(lm_light_l0 * lm_light_l1p1, luminance_weights),
						dot(lm_light_l0 * lm_light_l1n1, luminance_weights),
						dot(lm_light_l0 * lm_light_l1_0, luminance_weights));
				float l1_len = length(l1);
				float l0_luminance = dot(lm_light_l0, luminance_weights);

				if (l1_len > 1e-5 && l0_luminance > 1e-5) {
					vec3 lightmap_direction = l1 / l1_len;
					vec3 L_view = normalize(lightmap_direction * normal_xform);
					float NdotL = max(dot(normal, L_view), 0.0);

					if (NdotL > 1e-4) {
						vec3 specular_lightmap_normal = normalize(normal_xform * normal);
						vec3 specular_irradiance = lm_light_l0;
						specular_irradiance += lm_light_l0 * lm_light_l1n1 * specular_lightmap_normal.y * 4.0;
						specular_irradiance += lm_light_l0 * lm_light_l1_0 * specular_lightmap_normal.z * 4.0;
						specular_irradiance += lm_light_l0 * lm_light_l1p1 * specular_lightmap_normal.x * 4.0;
						specular_irradiance *= lightmaps.data[ofs].exposure_normalization;
						vec3 specular_light_color = max(specular_irradiance, vec3(0.0)) / max(NdotL, 0.1);

						vec3 f0 = F0(metallic, specular, albedo);

						vec3 diffuse_light_discarded = diffuse_light;
						float directionality = clamp(l1_len / l0_luminance, 0.0, 1.0);
						float specular_intensity = directionality * lightmaps.data[ofs].normal_xform_and_specular_intensity[0][3] * 2.0;

						light_compute(normal, L_view, view, 0.0, specular_light_color, true, 1.0, f0, roughness, metallic, specular_intensity, albedo, alpha, screen_uv, energy_compensation,
#ifdef LIGHT_BACKLIGHT_USED
								backlight,
#endif
#ifdef LIGHT_TRANSMITTANCE_USED
								transmittance_color,
								transmittance_depth,
								transmittance_boost,
								0.0,
#endif
#ifdef LIGHT_RIM_USED
								rim, rim_tint,
#endif
#ifdef LIGHT_CLEARCOAT_USED
								clearcoat, clearcoat_roughness, geo_normal,
#endif // LIGHT_CLEARCOAT_USED
#ifdef LIGHT_ANISOTROPY_USED
								binormal,
								tangent, anisotropy,
#endif
								diffuse_light_discarded,
								direct_specular_light);
					}
				}
			}

		} else {
			if (sc_use_lightmap_bicubic_filter()) {
				ambient_light += texture_array_bicubic(lightmap_textures[ofs], uvw, lightmaps.data[ofs].light_texture_size).rgb * lightmaps.data[ofs].exposure_normalization;
			} else {
				ambient_light += textureLod(sampler2DArray(lightmap_textures[ofs], SAMPLER_LINEAR_CLAMP), uvw, 0.0).rgb * lightmaps.data[ofs].exposure_normalization;
			}
		}
	}
#endif // USE_LIGHTMAP
#endif // USE_LIGHTMAP || MODE_VISIBILITY_RESOLVE

#ifndef USE_LIGHTMAP
	if (sc_use_forward_gi() && bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_SDFGI)) { //has lightmap capture

		//make vertex orientation the world one, but still align to camera
		vec3 cam_pos = mat3(inv_view_matrix) * vertex;
		vec3 cam_normal = mat3(inv_view_matrix) * indirect_normal;
		vec3 cam_reflection = mat3(inv_view_matrix) * reflect(-view, indirect_normal);

		//apply y-mult
		cam_pos.y *= sdfgi.y_mult;
		cam_normal.y *= sdfgi.y_mult;
		cam_normal = normalize(cam_normal);
		cam_reflection.y *= sdfgi.y_mult;
		cam_normal = normalize(cam_normal);
		cam_reflection = normalize(cam_reflection);

		vec4 light_accum = vec4(0.0);
		float weight_accum = 0.0;

		vec4 light_blend_accum = vec4(0.0);
		float weight_blend_accum = 0.0;

		float blend = -1.0;

		// helper constants, compute once

		uint cascade = 0xFFFFFFFF;
		vec3 cascade_pos;
		vec3 cascade_normal;

		for (uint i = 0; i < sdfgi.max_cascades; i++) {
			cascade_pos = (cam_pos - sdfgi.cascades[i].position) * sdfgi.cascades[i].to_probe;

			if (any(lessThan(cascade_pos, vec3(0.0))) || any(greaterThanEqual(cascade_pos, sdfgi.cascade_probe_size))) {
				continue; //skip cascade
			}

			cascade = i;
			break;
		}

		if (cascade < SDFGI_MAX_CASCADES) {
			bool use_specular = true;
			float blend;
			vec3 diffuse, specular;
			sdfgi_process(cascade, cascade_pos, cam_pos, cam_normal, cam_reflection, use_specular, roughness, diffuse, specular, blend);

			if (blend > 0.0) {
				//blend
				if (cascade == sdfgi.max_cascades - 1) {
					diffuse = mix(diffuse, ambient_light, blend);
					if (use_specular) {
						indirect_specular_light = mix(specular, indirect_specular_light, blend);
					}
				} else {
					vec3 diffuse2, specular2;
					float blend2;
					cascade_pos = (cam_pos - sdfgi.cascades[cascade + 1].position) * sdfgi.cascades[cascade + 1].to_probe;
					sdfgi_process(cascade + 1, cascade_pos, cam_pos, cam_normal, cam_reflection, use_specular, roughness, diffuse2, specular2, blend2);
					diffuse = mix(diffuse, diffuse2, blend);
					if (use_specular) {
						specular = mix(specular, specular2, blend);
					}
				}
			}

			ambient_light = diffuse;
			if (use_specular) {
				indirect_specular_light = specular;
			}
		}
	}

	if (sc_use_forward_gi() && bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_VOXEL_GI)) { // process voxel_gi_instances
		uint index1 = instances.data[instance_index].gi_offset & 0xFFFF;
		// Make vertex orientation the world one, but still align to camera.
		vec3 cam_pos = mat3(inv_view_matrix) * vertex;
		vec3 cam_normal = mat3(inv_view_matrix) * indirect_normal;
		vec3 ref_vec = mat3(inv_view_matrix) * normalize(reflect(-view, indirect_normal));

		//find arbitrary tangent and bitangent, then build a matrix
		vec3 v0 = abs(cam_normal.z) < 0.999 ? vec3(0.0, 0.0, 1.0) : vec3(0.0, 1.0, 0.0);
		vec3 tangent = normalize(cross(v0, cam_normal));
		vec3 bitangent = normalize(cross(tangent, cam_normal));
		mat3 normal_mat = mat3(tangent, bitangent, cam_normal);

		vec4 amb_accum = vec4(0.0);
		vec4 spec_accum = vec4(0.0);
		voxel_gi_compute(index1, cam_pos, cam_normal, ref_vec, normal_mat, roughness * roughness, ambient_light, indirect_specular_light, spec_accum, amb_accum);

		uint index2 = instances.data[instance_index].gi_offset >> 16;

		if (index2 != 0xFFFF) {
			voxel_gi_compute(index2, cam_pos, cam_normal, ref_vec, normal_mat, roughness * roughness, ambient_light, indirect_specular_light, spec_accum, amb_accum);
		}

		if (amb_accum.a > 0.0) {
			amb_accum.rgb /= amb_accum.a;
		}

		if (spec_accum.a > 0.0) {
			spec_accum.rgb /= spec_accum.a;
		}

		indirect_specular_light = spec_accum.rgb;
		ambient_light = amb_accum.rgb;
	}
#endif // !USE_LIGHTMAP

	vec4 nextgi_buffer_ambient = vec4(0.0);
	vec4 nextgi_buffer_reflection = vec4(0.0);
	vec3 nextgi_near_ambient_occlusion = vec3(1.0);
	vec3 nextgi_near_ambient_loss = vec3(0.0); // What the near visibility takes from ambient_light.
	float nextgi_specular_floor = 0.0;
	if (!sc_use_forward_gi() && (bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_GI_BUFFERS) || (bool(implementation_data.ss_effects_flags & SCREEN_SPACE_EFFECTS_FLAGS_USE_NEXTGI) && bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_LIGHTMAP)))) { //use GI buffers

		vec2 coord;

		if (implementation_data.gi_upscale_for_msaa) {
			vec2 base_coord = screen_uv;
			vec2 closest_coord = base_coord;
#ifdef USE_MULTIVIEW
			float closest_ang = dot(indirect_normal, normalize(textureLod(sampler2DArray(normal_roughness_buffer, SAMPLER_LINEAR_CLAMP), vec3(base_coord, ViewIndex), 0.0).xyz * 2.0 - 1.0));
#else // USE_MULTIVIEW
			float closest_ang = dot(indirect_normal, normalize(textureLod(sampler2D(normal_roughness_buffer, SAMPLER_LINEAR_CLAMP), base_coord, 0.0).xyz * 2.0 - 1.0));
#endif // USE_MULTIVIEW

			for (int i = 0; i < 4; i++) {
				const vec2 neighbors[4] = vec2[](vec2(-1, 0), vec2(1, 0), vec2(0, -1), vec2(0, 1));
				vec2 neighbour_coord = base_coord + neighbors[i] * scene_data.screen_pixel_size;
#ifdef USE_MULTIVIEW
				float neighbour_ang = dot(indirect_normal, normalize(textureLod(sampler2DArray(normal_roughness_buffer, SAMPLER_LINEAR_CLAMP), vec3(neighbour_coord, ViewIndex), 0.0).xyz * 2.0 - 1.0));
#else // USE_MULTIVIEW
				float neighbour_ang = dot(indirect_normal, normalize(textureLod(sampler2D(normal_roughness_buffer, SAMPLER_LINEAR_CLAMP), neighbour_coord, 0.0).xyz * 2.0 - 1.0));
#endif // USE_MULTIVIEW
				if (neighbour_ang > closest_ang) {
					closest_ang = neighbour_ang;
					closest_coord = neighbour_coord;
				}
			}

			coord = closest_coord;

		} else {
			coord = screen_uv;
		}

#ifdef USE_MULTIVIEW
		vec4 buffer_ambient = textureLod(sampler2DArray(ambient_buffer, SAMPLER_LINEAR_CLAMP), vec3(coord, ViewIndex), 0.0);
		vec4 buffer_reflection = textureLod(sampler2DArray(reflection_buffer, SAMPLER_LINEAR_CLAMP), vec3(coord, ViewIndex), 0.0);
#else // USE_MULTIVIEW
		vec4 buffer_ambient = textureLod(sampler2D(ambient_buffer, SAMPLER_LINEAR_CLAMP), coord, 0.0);
		vec4 buffer_reflection = textureLod(sampler2D(reflection_buffer, SAMPLER_LINEAR_CLAMP), coord, 0.0);
#endif // USE_MULTIVIEW

		// GodotNext: nextgi_near_visibility. Read like the ambient it belongs to. SSAO stays a separate term.
		if (bool(implementation_data.ss_effects_flags & SCREEN_SPACE_EFFECTS_FLAGS_NEXTGI_NEAR_VISIBILITY)) {
#ifdef USE_MULTIVIEW
			float near_visibility = textureLod(sampler2DArray(nextgi_near_visibility_buffer, SAMPLER_LINEAR_CLAMP), vec3(coord, ViewIndex), 0.0).r;
			float prepass_roughness = textureLod(sampler2DArray(normal_roughness_buffer, SAMPLER_NEAREST_CLAMP), vec3(coord, ViewIndex), 0.0).a;
#else // USE_MULTIVIEW
			float near_visibility = textureLod(sampler2D(nextgi_near_visibility_buffer, SAMPLER_LINEAR_CLAMP), coord, 0.0).r;
			float prepass_roughness = textureLod(sampler2D(normal_roughness_buffer, SAMPLER_NEAREST_CLAMP), coord, 0.0).a;
#endif // USE_MULTIVIEW
			nextgi_near_ambient_occlusion = nextgi_near_occlusion(near_visibility, albedo, implementation_data.nextgi_bounce_strength);
			if (!bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_LIGHTMAP)) {
				nextgi_near_ambient_loss = buffer_ambient.rgb * (1.0 - nextgi_near_ambient_occlusion) * buffer_ambient.a;
			}
			buffer_ambient.rgb *= nextgi_near_ambient_occlusion;
			// Reflections too rough to trace hold the screen probes' light, like the ambient, and keep the same share of it.
			// Traced ones stay as they are: their rays hit the crevice's walls. The reflection pass decides by the roughness
			// of the prepass. The one here can be higher, from the roughness limiter or a decal.
			if (nextgi_reflect_decode_roughness(prepass_roughness) > implementation_data.nextgi_max_trace_roughness) {
				buffer_reflection.rgb *= nextgi_near_ambient_occlusion;
			} else if (!bool(implementation_data.ss_effects_flags & SCREEN_SPACE_EFFECTS_FLAGS_NEXTGI_ROUGH_REFLECTION) && !bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_LIGHTMAP)) {
				// Less bounced light does not mean more occlusion. Limit the ambient-based estimate below
				// on the traced part of the reflection, or a mirror goes black at zero bounce strength.
				nextgi_specular_floor = buffer_reflection.a * (1.0 - implementation_data.nextgi_bounce_strength);
			}
		}

		nextgi_buffer_ambient = buffer_ambient;
		nextgi_buffer_reflection = buffer_reflection;
		if (bool(implementation_data.ss_effects_flags & SCREEN_SPACE_EFFECTS_FLAGS_NEXTGI_ROUGH_REFLECTION)) {
			if (!bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_LIGHTMAP)) {
				ambient_light = mix(ambient_light, buffer_ambient.rgb, buffer_ambient.a);
			}
			// GodotNext: nextgi_reflection_behaviours (#132). With NextGI
			// reflections and SSR both off, the GI probe radiance is the rough
			// specular term instead of unshadowed sky.
			float rough_reflection_lod = clamp(roughness, 0.0, 1.0);
			rough_reflection_lod *= rough_reflection_lod * 6.0;
#ifdef USE_MULTIVIEW
			indirect_specular_light = textureLod(sampler2DArray(ambient_buffer, SAMPLER_LINEAR_CLAMP), vec3(coord, ViewIndex), rough_reflection_lod).rgb;
#else // USE_MULTIVIEW
			indirect_specular_light = textureLod(sampler2D(ambient_buffer, SAMPLER_LINEAR_CLAMP), coord, rough_reflection_lod).rgb;
#endif // USE_MULTIVIEW
			indirect_specular_light *= nextgi_near_ambient_occlusion;
		} else if (!bool(implementation_data.ss_effects_flags & SCREEN_SPACE_EFFECTS_FLAGS_USE_NEXTGI)) {
#ifndef USE_LIGHTMAP
			// GodotNext: legacy_gi_buffers (#248). A view without NextGI mixes the SDFGI and VoxelGI
			// buffers as upstream does; #132 had moved the mix behind NextGI's flags.
			ambient_light = mix(ambient_light, buffer_ambient.rgb, buffer_ambient.a);
			indirect_specular_light = mix(indirect_specular_light, buffer_reflection.rgb, buffer_reflection.a);
#endif // !USE_LIGHTMAP
		}
	}

	// GodotNext: megalights_frame (#143, plan §21.3 contract M1, M6).
	// ml_albedo.a already folded material+decal mix(1, ao, ao_light_affect) into MegaLights direct radiance.
	// Track the additional direct-light AO factor contributed by SSAO so the composite applies SSAO once.
	float ml_mat_direct_ao = 1.0;
	bool ml_ssao_applied = false;
	float ml_ssao_direct_scale = 1.0;
	if (bool(implementation_data.ss_effects_flags & SCREEN_SPACE_EFFECTS_FLAGS_USE_SSAO)) {
		ml_mat_direct_ao = mix(1.0, ao, ao_light_affect);
		ml_ssao_applied = true;
#if defined(MODE_VISIBILITY_RESOLVE) || defined(MODE_NEXTGEO_GBUFFER_LIGHTING)
#ifdef USE_MULTIVIEW
		float ssao = textureLod(sampler2DArray(ao_buffer, SAMPLER_LINEAR_CLAMP), vec3(screen_uv, ViewIndex), 0.0).r;
#else
		float ssao = textureLod(sampler2D(ao_buffer, SAMPLER_LINEAR_CLAMP), screen_uv, 0.0).r;
#endif
#else
#ifdef USE_MULTIVIEW
		float ssao = texture(sampler2DArray(ao_buffer, SAMPLER_LINEAR_CLAMP), vec3(screen_uv, ViewIndex)).r;
#else
		float ssao = texture(sampler2D(ao_buffer, SAMPLER_LINEAR_CLAMP), screen_uv).r;
#endif
#endif
		ao = min(ao, ssao);
		ao_light_affect = mix(ao_light_affect, max(ao_light_affect, implementation_data.ssao_light_affect), implementation_data.ssao_ao_affect);
	}

	{ // process reflections

		vec4 reflection_accum = vec4(0.0, 0.0, 0.0, 0.0);
		vec4 ambient_accum = vec4(0.0, 0.0, 0.0, 0.0);
#ifdef LIGHT_CLEARCOAT_USED
		vec4 cc_reflection_accum = vec4(0.0, 0.0, 0.0, 0.0);
#endif

		uint cluster_reflection_offset = cluster_offset + implementation_data.cluster_type_size * 4;

		uint item_min;
		uint item_max;
		uint item_from;
		uint item_to;

		cluster_get_item_range(cluster_reflection_offset + implementation_data.max_cluster_element_count_div_32 + cluster_z, item_min, item_max, item_from, item_to);

		item_from = subgroupBroadcastFirst(subgroupMin(item_from));
		item_to = subgroupBroadcastFirst(subgroupMax(item_to));

#ifdef LIGHT_ANISOTROPY_USED
		// https://google.github.io/filament/Filament.html#lighting/imagebasedlights/anisotropy
		vec3 anisotropic_direction = anisotropy >= 0.0 ? binormal : tangent;
		vec3 anisotropic_tangent = cross(anisotropic_direction, view);
		vec3 anisotropic_normal = cross(anisotropic_tangent, anisotropic_direction);
		vec3 bent_normal = normalize(mix(normal, anisotropic_normal, abs(anisotropy) * clamp(5.0 * roughness, 0.0, 1.0)));
#else
		vec3 bent_normal = normal;
#endif
		vec3 ref_vec = normalize(reflect(-view, bent_normal));
		// Interpolate between mirror and rough reflection by using linear_roughness * linear_roughness.
		ref_vec = mix(ref_vec, bent_normal, roughness * roughness * roughness * roughness);

		for (uint i = item_from; i < item_to; i++) {
			uint mask = cluster_buffer.data[cluster_reflection_offset + i];
			mask &= cluster_get_range_clip_mask(i, item_min, item_max);

			uint merged_mask = subgroupBroadcastFirst(subgroupOr(mask));
			while (merged_mask != 0) {
				uint bit = findMSB(merged_mask);
				merged_mask &= ~(1u << bit);

				if (((1u << bit) & mask) == 0) { //do not process if not originally here
					continue;
				}

				uint reflection_index = 32 * i + bit;

				if (!bool(reflections.data[reflection_index].mask & instances.data[instance_index].layer_mask)) {
					continue; //not masked
				}

#ifndef LIGHT_CLEARCOAT_USED
				if (reflection_accum.a >= 1.0 && ambient_accum.a >= 1.0) {
					break;
				}
#else
				if (reflection_accum.a >= 1.0 && cc_reflection_accum.a >= 1.0 && ambient_accum.a >= 1.0) {
					break;
				}
#endif // LIGHT_CLEARCOAT_USED

				reflection_process(reflection_index, vertex, ref_vec, normal, roughness, ambient_light,
#ifdef LIGHT_CLEARCOAT_USED
						cc_ref_vec, mix(0.001, 0.1, clearcoat_roughness), cc_reflection_accum,
#endif
						ambient_accum, reflection_accum);
			}
		}

		if (ambient_accum.a < 1.0) {
			ambient_accum.rgb = ambient_light * (1.0 - ambient_accum.a) + ambient_accum.rgb;
		}

		if (reflection_accum.a < 1.0) {
			reflection_accum.rgb = indirect_specular_light * (1.0 - reflection_accum.a) + reflection_accum.rgb;
		}

#ifdef LIGHT_CLEARCOAT_USED
		if (cc_reflection_accum.a < 1.0) {
			cc_reflection_accum.rgb = cc_specular_light * (1.0 - cc_reflection_accum.a) + cc_reflection_accum.rgb;
		}
#endif

		// GodotNext: nextgi_alpha_policy (#61). Cut fallback for transparent reflections: fill the
		// remaining ReflectionProbe weight with the WRC irradiance at the instance origin.
		if (reflection_accum.a < 1.0 && bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_NEXTGI_TRANSLUCENCY)) {
			reflection_accum.rgb += nextgi_translucency_volume(screen_uv, -vertex_interp.z, mat3(inv_view_matrix) * ref_vec) * (1.0 - reflection_accum.a);
			reflection_accum.a = 1.0;
		}
		if (reflection_accum.a > 0.0) {
			indirect_specular_light = reflection_accum.rgb;
		}
		// GodotNext: nextgeo_shading_bins (#158). NEXTGEO_FRAG_COORD: compiled in the compute form, never set there.
		if (bool(scene_data.flags & SCENE_DATA_FLAGS_NEXTGI_FRONT_LAYER)) {
			float layer_depth = texelFetch(nextgi_front_layer_depth, ivec2(NEXTGEO_FRAG_COORD.xy), 0).r;
			vec2 ndc = NEXTGEO_FRAG_COORD.xy / scene_data.viewport_size * 2.0 - 1.0;
			vec4 view_position = inv_projection_matrix * vec4(ndc, layer_depth, 1.0);
			float layer_view_z = view_position.z / view_position.w;
			if (abs(vertex_interp.z - layer_view_z) <= 0.0001) {
				indirect_specular_light = texelFetch(nextgi_front_layer_reflection, ivec2(NEXTGEO_FRAG_COORD.xy), 0).rgb;
			}
		}

#ifdef LIGHT_CLEARCOAT_USED
		if (cc_reflection_accum.a > 0.0) {
			cc_specular_light = cc_reflection_accum.rgb;
		}
#endif

		if (!bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_LIGHTMAP) && ambient_accum.a > 0.0) {
			ambient_light = ambient_accum.rgb;
		}
		if (bool(implementation_data.ss_effects_flags & SCREEN_SPACE_EFFECTS_FLAGS_USE_NEXTGI) && !bool(implementation_data.ss_effects_flags & SCREEN_SPACE_EFFECTS_FLAGS_NEXTGI_ROUGH_REFLECTION)) {
			if (!bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_LIGHTMAP)) {
				// Reflection probes stay in the mix by (1 - NextGI confidence). Confidence is RB_TEX_AMBIENT.a.
				ambient_light = mix(ambient_light, nextgi_buffer_ambient.rgb, nextgi_buffer_ambient.a);
			}
			vec4 nextgi_rough_reflection = nextgi_buffer_reflection;
			// GodotNext: ps_lumen_lite (#183). Lite's alpha 0 keeps the forward specular.
			if (nextgi_rough_reflection.a <= 0.0 && !bool(implementation_data.ss_effects_flags & SCREEN_SPACE_EFFECTS_FLAGS_NEXTGI_LITE)) {
				nextgi_rough_reflection = nextgi_buffer_ambient;
			}
			indirect_specular_light = mix(indirect_specular_light, nextgi_rough_reflection.rgb, nextgi_rough_reflection.a);
		}
		// GodotNext: nextgi_alpha_policy (#61). Cut fallback: WRC irradiance at the object center.
		if (!bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_LIGHTMAP) && bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_NEXTGI_TRANSLUCENCY)) {
			ambient_light = nextgi_translucency_volume(screen_uv, -vertex_interp.z, mat3(inv_view_matrix) * normal);
		}
	}

	//finalize ambient light here
	{
		// GodotNext: nextgi_near_visibility. The specular occlusion below takes a dark ambient as a sign of occlusion.
		// Rough reflections already have the near visibility and traced ones do not need it, so it reads the ambient
		// without it.
		vec3 open_ambient_light = ambient_light + nextgi_near_ambient_loss;
#ifdef MULTI_BOUNCE_OCCLUSION_ENABLED
		// Apply multi-bounce ambient-occlusion approximation to ambient light:
		// https://blog.selfshadow.com/publications/s2016-shading-course/activision/s2016_pbs_activision_occlusion.pdf#page=78
		{
			vec3 a = vec3(2.0404) * albedo - vec3(0.3324);
			vec3 b = vec3(-4.7951) * albedo + vec3(0.6417);
			vec3 c = vec3(2.7552) * albedo + vec3(0.6903);
			vec3 x = vec3(ao);
			vec3 bounce_occlusion = max(x, ((x * a + b) * x + c) * x);
			ambient_light *= bounce_occlusion;
			open_ambient_light *= bounce_occlusion;
		}
#else // MULTI_BOUNCE_OCCLUSION_ENABLED
		ambient_light *= ao;
		open_ambient_light *= ao;
#endif // MULTI_BOUNCE_OCCLUSION_ENABLED
#ifndef SPECULAR_OCCLUSION_DISABLED
#ifdef BENT_NORMAL_MAP_USED
		// Apply cone to cone intersection with cosine weighted assumption:
		// https://blog.selfshadow.com/publications/s2016-shading-course/activision/s2016_pbs_activision_occlusion.pdf
		float cos_a_v = sqrt(1.0 - ao);
		float limited_roughness = max(roughness, 0.01); // Avoid artifacts at really low roughness.
		float cos_a_s = exp2((-log(10.0) / log(2.0)) * limited_roughness * limited_roughness);
		float cos_b = dot(bent_normal_vector, reflect(-view, normal));

		// Intersection between the spherical caps of the visibility and specular cone.
		// Based on Christopher Oat and Pedro V. Sander's "Ambient aperture lighting":
		// https://advances.realtimerendering.com/s2006/Chapter8-Ambient_Aperture_Lighting.pdf
		float r1 = acos(cos_a_v);
		float r2 = acos(cos_a_s);
		float d = acos(cos_b);
		float area = 0.0;

		if (d <= max(r1, r2) - min(r1, r2)) {
			// One cap is enclosed in the other.
			area = M_TAU - M_TAU * max(cos_a_v, cos_a_s);
		} else if (d >= r1 + r2) {
			// No intersection.
			area = 0.0;
		} else {
			float delta = abs(r1 - r2);
			float x = 1.0 - clamp((d - delta) / (r1 + r2 - delta), 0.0, 1.0);
			area = smoothstep(0.0, 1.0, x);
			area *= M_TAU - M_TAU * max(cos_a_v, cos_a_s);
		}

		float specular_occlusion = area / (M_TAU * (1.0 - cos_a_s));
		indirect_specular_light *= specular_occlusion;
#else // BENT_NORMAL_MAP_USED
		float specular_occlusion = (open_ambient_light.r * 0.3 + open_ambient_light.g * 0.59 + open_ambient_light.b * 0.11) * 2.0; // Luminance of ambient light.
		specular_occlusion = min(specular_occlusion * 4.0, 1.0); // This multiplication preserves speculars on bright areas.

		float reflective_f = (1.0 - roughness) * metallic;
		// 10.0 is a magic number, it gives the intended effect in most scenarios.
		// Low enough for occlusion, high enough for reaction to lights and shadows.
		specular_occlusion = max(min(reflective_f * specular_occlusion * 10.0, 1.0), specular_occlusion);
		specular_occlusion = max(specular_occlusion, nextgi_specular_floor * ao);
		indirect_specular_light *= specular_occlusion;
#endif // BENT_NORMAL_MAP_USED
#endif // SPECULAR_OCCLUSION_DISABLED
		ambient_light *= albedo.rgb;
#ifdef LIGHT_BACKLIGHT_USED
		// Two-sided foliage indirect transmission: sample directional indirect irradiance arriving on
		// the back side (-normal) via the NextGI WRC L1-SH volume (or sky octmap fallback) and weight
		// by single-pass thin-leaf transmittance sqrt(albedo) * backlight so dark emerald fronds lit
		// from behind by sky or sunlit canopy retain natural subsurface translucency without crushing.
		{
			vec3 back_ambient = vec3(0.0);
			if (bool(implementation_data.ss_effects_flags & SCREEN_SPACE_EFFECTS_FLAGS_USE_NEXTGI)) {
				vec3 back_world_normal = normalize(mat3(inv_view_matrix) * (-normal));
				back_ambient = nextgi_translucency_volume(screen_uv, -vertex_interp.z, back_world_normal);
			} else if (bool(scene_data.flags & SCENE_DATA_FLAGS_USE_AMBIENT_LIGHT)) {
				back_ambient = scene_data.ambient_light_color_energy.rgb;
				if (bool(scene_data.flags & SCENE_DATA_FLAGS_USE_AMBIENT_CUBEMAP)) {
					vec3 back_ambient_dir = scene_data.radiance_inverse_xform * (-normal);
					vec2 back_ambient_uv = vec3_to_oct_with_border(back_ambient_dir, vec2(scene_data_block.data.radiance_border_size, 1.0 - scene_data_block.data.radiance_border_size * 2.0));
#ifdef USE_RADIANCE_OCTMAP_ARRAY
					vec3 back_cubemap = textureLod(sampler2DArray(radiance_octmap, DEFAULT_SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP), vec3(back_ambient_uv, MAX_ROUGHNESS_LOD), 0.0).rgb;
#else
					vec3 back_cubemap = textureLod(sampler2D(radiance_octmap, DEFAULT_SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP), back_ambient_uv, MAX_ROUGHNESS_LOD).rgb;
#endif
					back_cubemap *= scene_data.IBL_exposure_normalization;
					back_ambient = mix(back_ambient, back_cubemap * scene_data.ambient_light_color_energy.a, scene_data.ambient_color_sky_mix);
				}
			}
			vec3 leaf_transmittance = sqrt(max(albedo.rgb, vec3(0.0)));
			ambient_light += back_ambient * backlight * leaf_transmittance * mix(1.0, ao, 0.7);
		}
#endif // LIGHT_BACKLIGHT_USED

		if (bool(implementation_data.ss_effects_flags & SCREEN_SPACE_EFFECTS_FLAGS_USE_SSIL)) {
#ifdef USE_MULTIVIEW
			vec4 ssil = textureLod(sampler2DArray(ssil_buffer, SAMPLER_LINEAR_CLAMP), vec3(screen_uv, ViewIndex), 0.0);
#else
			vec4 ssil = textureLod(sampler2D(ssil_buffer, SAMPLER_LINEAR_CLAMP), screen_uv, 0.0);
#endif // USE_MULTIVIEW
			ambient_light *= 1.0 - ssil.a;
			ambient_light += ssil.rgb * albedo.rgb;
		}

		//process ssr
		if (bool(implementation_data.ss_effects_flags & SCREEN_SPACE_EFFECTS_FLAGS_USE_SSR)) {
			bool resolve_ssr = bool(implementation_data.ss_effects_flags & SCREEN_SPACE_EFFECTS_FLAGS_RESOLVE_SSR);

			float ssr_mip_level = 0.0;
			if (resolve_ssr) {
#ifdef USE_MULTIVIEW
				ssr_mip_level = textureLod(sampler2DArray(ssr_mip_level_buffer, SAMPLER_NEAREST_CLAMP), vec3(screen_uv, ViewIndex), 0.0).x;
#else
				ssr_mip_level = textureLod(sampler2D(ssr_mip_level_buffer, SAMPLER_NEAREST_CLAMP), screen_uv, 0.0).x;
#endif // USE_MULTIVIEW

				ssr_mip_level *= 14.0;
			}

#ifdef USE_MULTIVIEW
			vec4 ssr = textureLod(sampler2DArray(ssr_buffer, SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP), vec3(screen_uv, ViewIndex), ssr_mip_level);
#else
			vec4 ssr = textureLod(sampler2D(ssr_buffer, SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP), screen_uv, ssr_mip_level);
#endif // USE_MULTIVIEW

			if (resolve_ssr) {
				const vec3 rec709_luminance_weights = vec3(0.2126, 0.7152, 0.0722);
				ssr.rgb /= 1.0 - dot(ssr.rgb, rec709_luminance_weights);
			}

			// Apply fade when approaching 0.7 roughness to smoothen the harsh cutoff in the main SSR trace pass.
			ssr *= smoothstep(0.0, 1.0, 1.0 - clamp((roughness - 0.6) / (0.7 - 0.6), 0.0, 1.0));

			// Alpha is premultiplied.
			indirect_specular_light = indirect_specular_light * (1.0 - ssr.a) + ssr.rgb;
		}
	}
#endif // AMBIENT_LIGHT_DISABLED

	// convert ao to direct light ao
	ao = mix(1.0, ao, ao_light_affect);
#ifndef AMBIENT_LIGHT_DISABLED
	if (ml_ssao_applied) {
		ml_ssao_direct_scale = (ml_mat_direct_ao > 1e-4) ? clamp(ao / ml_mat_direct_ao, 0.0, 1.0) : 1.0;
	}
#endif

	//this saves some VGPRs
	vec3 f0 = F0(metallic, specular, albedo);

#ifdef LIGHT_CLEARCOAT_USED
	// The base layer's f0 is computed assuming an interface from air to an IOR
	// of 1.5, but the clear coat layer forms an interface from IOR 1.5 to IOR
	// 1.5. We recompute f0 by first computing its IOR, then reconverting to f0
	// by using the correct interface
	f0 = mix(f0, f0_Clear_Coat_To_Surface(f0), clearcoat);
#endif

#ifndef AMBIENT_LIGHT_DISABLED
	{
#if defined(DIFFUSE_TOON)
		//simplify for toon, as
		indirect_specular_light *= specular * metallic * albedo * 2.0;
#ifdef MODE_RR_GUIDES
		rr_specular_albedo = specular * metallic * albedo * 2.0;
#endif
#else
		// Base Layer
		float NdotV = clamp(dot(normal, view), 0.0001, 1.0);
		vec2 envBRDF = prefiltered_dfg(roughness, NdotV);
		// Multiscattering
		energy_compensation = get_energy_compensation(f0, envBRDF.y);

		// cheap luminance approximation
		float f90 = clamp(50.0 * f0.g, metallic, 1.0);
		indirect_specular_light *= energy_compensation * ((f90 - f0) * envBRDF.x + f0 * envBRDF.y);
#ifdef MODE_RR_GUIDES
		rr_specular_albedo = energy_compensation * ((f90 - f0) * envBRDF.x + f0 * envBRDF.y);
#endif

#ifdef LIGHT_CLEARCOAT_USED
		float geo_NdotV = max(dot(geo_normal, view), 0.0001); // We want to use geometric normal, not normal_map
		// The clearcoat layer assumes an IOR of 1.5 (4% reflectance).
		// Attenuate underlying diffuse/specular by clearcoat fresnel (ONLY fresnel, hence we don't just invert the BRDF below).
		float NdotV5 = SchlickFresnel(geo_NdotV);
		float F = mix(0.04, 1.0, NdotV5) * clearcoat;
		float cc_attenuation = 1.0 - F;

		ambient_light *= cc_attenuation;
		indirect_specular_light *= cc_attenuation;
#ifdef MODE_RR_GUIDES
		rr_specular_albedo *= cc_attenuation;
#endif

		// Clearcoat Layer
		// We don't need DFG for clearcoat, so we can use the fresnel directly.
		indirect_specular_light += cc_specular_light * F;
#endif

#endif // DIFFUSE_TOON
	}

#endif // !AMBIENT_LIGHT_DISABLED
#endif //GI !defined(MODE_RENDER_DEPTH) && !defined(MODE_UNSHADED)

// LIGHTING
#if !defined(MODE_RENDER_DEPTH) && !defined(MODE_UNSHADED)

	// GodotNext: megalights_frame (#143, plan §21.3 contract M1, M6, GM-9) & megalights_fog_translucency (#137, M7).
	// Non-fallback opaque pixels composite denoised MegaLights direct radiance and skip lights
	// carrying LIGHT_FLAG_MEGALIGHTS in the Forward+ loops. Transparent pixels with MegaLights
	// active sample the D17 direct SH-L1 volume (or front-layer targets when depth matches).
	// Fallback materials (#136 model 3 or MEGALIGHTS_FALLBACK) bypass MegaLights and shade in Forward+.
	bool ml_pixel_active = false;
	bool ml_translucent_active = false;
#if !defined(MEGALIGHTS_FALLBACK) && !defined(USE_VERTEX_LIGHTING) && !defined(MODE_RENDER_SDF) && !defined(MODE_VSM)
	if (sc_use_megalights()) {
		vec4 ml_mat_px = texelFetch(sampler2D(megalights_material, SAMPLER_NEAREST_CLAMP), ivec2(NEXTGEO_FRAG_COORD.xy), 0);
		uint ml_model_px = uint(clamp(round(ml_mat_px.b * 255.0), 0.0, 255.0)) & 3u;
		ml_pixel_active = (ml_model_px != 3u);
	} else if (sc_use_megalights_translucent()) {
		ml_pixel_active = true;
		ml_translucent_active = true;
	}
#endif

#ifdef USE_VERTEX_LIGHTING
	diffuse_light += diffuse_light_interp.rgb;
	direct_specular_light += specular_light_interp.rgb * f0;
#endif

	{ // Directional light.

		// Do shadow and lighting in two passes to reduce register pressure.
#ifndef SHADOWS_DISABLED
		uint shadow0 = 0;
		uint shadow1 = 0;

		float shadowmask = 1.0;

#ifdef USE_LIGHTMAP
		uint shadowmask_mode = LIGHTMAP_SHADOWMASK_MODE_NONE;

		if (bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_LIGHTMAP)) {
			const uint ofs = instances.data[instance_index].gi_offset & 0xFFFF;
			shadowmask_mode = lightmaps.data[ofs].flags;

			if (shadowmask_mode != LIGHTMAP_SHADOWMASK_MODE_NONE) {
				const uint slice = instances.data[instance_index].gi_offset >> 16;
				const vec2 scaled_uv = uv2 * instances.data[instance_index].lightmap_uv_scale.zw + instances.data[instance_index].lightmap_uv_scale.xy;
				const vec3 uvw = vec3(scaled_uv, float(slice));

				if (sc_use_lightmap_bicubic_filter()) {
					shadowmask = texture_array_bicubic(lightmap_textures[MAX_LIGHTMAP_TEXTURES + ofs], uvw, lightmaps.data[ofs].light_texture_size).x;
				} else {
					shadowmask = textureLod(sampler2DArray(lightmap_textures[MAX_LIGHTMAP_TEXTURES + ofs], SAMPLER_LINEAR_CLAMP), uvw, 0.0).x;
				}
			}
		}

		if (shadowmask_mode != LIGHTMAP_SHADOWMASK_MODE_ONLY) {
#endif // USE_LIGHTMAP

#ifdef USE_VERTEX_LIGHTING
			// Only process the first light's shadow for vertex lighting.
			for (uint i = 0; i < 1; i++) {
#else
		for (uint i = 0; i < 8; i++) {
			if (i >= scene_data.directional_light_count) {
				break;
			}
#endif

				if (!bool(directional_lights.data[i].mask & instances.data[instance_index].layer_mask)) {
					continue; //not masked
				}

				if (directional_lights.data[i].bake_mode == LIGHT_BAKE_STATIC && bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_LIGHTMAP)) {
					continue; // Statically baked light and object uses lightmap, skip
				}

				if (ml_pixel_active && (directional_lights.data[i].light_flags & LIGHT_FLAG_MEGALIGHTS) != 0u) {
					continue; // Handled by MegaLights direct-light composite.
				}

				float shadow = 1.0;

				if (directional_lights.data[i].shadow_opacity > 0.001) {
					float depth_z = -vertex.z;
					vec3 light_dir = directional_lights.data[i].direction;
					vec3 base_normal_bias = geo_normal * (1.0 - max(0.0, dot(light_dir, -geo_normal)));

#define BIAS_FUNC(m_var, m_idx) \
	m_var.xyz += light_dir * directional_lights.data[i].shadow_bias[m_idx]; \
	vec3 normal_bias = base_normal_bias * directional_lights.data[i].shadow_normal_bias[m_idx]; \
	normal_bias -= light_dir * dot(light_dir, normal_bias); \
	m_var.xyz += normal_bias;

#ifdef VSM_PROJECTION
					// GodotNext: vsm_projection (#222), vsm_fog_translucency (#215), df_shadows (#214), rt_shadows (#141).
					// Standalone RT shadows take priority when resolved to RAY_TRACED; otherwise VSM/DF/atlas.
					const uint dir_vsm_flags = directional_lights.data[i].vsm_flags;
#ifdef RT_SHADOW_SAMPLING
					const bool dir_rt_sampled = rt_shadow_light_sampled(directional_lights.data[i].rt_shadow_flags);
#else
					const bool dir_rt_sampled = false;
#endif
					const bool dir_df_sampled = !dir_rt_sampled && df_light_sampled(dir_vsm_flags);
					const bool dir_df_full = dir_df_sampled && df_light_full(dir_vsm_flags);
					const float dir_df_blend = dir_df_full ? 1.0 : (dir_df_sampled ? df_directional_blend(depth_z, directional_lights.data[i].df_shadow_start, directional_lights.data[i].df_shadow_distance) : 0.0);
#ifdef RT_SHADOW_SAMPLING
					if (dir_rt_sampled) {
						shadow = rt_shadow_sample(directional_lights.data[i].rt_shadow_tile_base, uvec2(NEXTGEO_FRAG_COORD.xy));
					} else
#endif
					if (dir_df_blend < 0.999) {
						if (vsm_light_sampled(dir_vsm_flags)) {
							if (sc_use_vsm_coarse()) {
								shadow = vsm_shadow_coarse_directional(vsm_projection.data.counts.x, directional_lights.data[i].vsm_map_base, dir_vsm_flags, vsm_world_position(vertex), vsm_world_normal(geo_normal), depth_z);
#if defined(VSM_MASK_SAMPLING) && VSM_CULL_BACKFACES
							} else if (sc_use_vsm_mask() && directional_lights.data[i].vsm_shadow_mask_layer != 0xFFFFFFFFu) {
								shadow = texelFetch(sampler2DArray(vsm_dir_shadow_mask, SAMPLER_NEAREST_CLAMP), ivec3(ivec2(NEXTGEO_FRAG_COORD.xy), int(directional_lights.data[i].vsm_shadow_mask_layer)), 0).r;
#endif
							} else {
								float vsm_size = clamp(directional_lights.data[i].size, 0.0, 1.0);
								uint vsm_unused_rays;
								vec3 vsm_normal = geo_normal;
#if !VSM_CULL_BACKFACES
								// A leaf lit from behind: the offset and the receiver's plane belong to its side that faces the light.
								if (dot(geo_normal, light_dir) < 0.0) {
									vsm_normal = -geo_normal;
								}
#endif
								shadow = vsm_shadow_directional_ex(directional_lights.data[i].vsm_map_base, dir_vsm_flags, vsm_world_position(vertex), vsm_world_normal(vsm_normal), sqrt(vsm_size / (2.0 - vsm_size)), depth_z, vsm_pixel_noise(), vsm_level_noise(), bool(VSM_CULL_BACKFACES), true, vsm_unused_rays);
							}
						} else if (sc_use_directional_soft_shadows() && directional_lights.data[i].softshadow_angle > 0) {
#else
				//version with soft shadows, more expensive
				if (sc_use_directional_soft_shadows() && directional_lights.data[i].softshadow_angle > 0) {
#endif
						uint blend_count = 0;
						const uint blend_max = directional_lights.data[i].blend_splits ? 2 : 1;

						if (depth_z < directional_lights.data[i].shadow_split_offsets.x) {
							vec4 v = vec4(vertex, 1.0);

							BIAS_FUNC(v, 0)

							vec4 pssm_coord = (directional_lights.data[i].shadow_matrix1 * v);
							pssm_coord /= pssm_coord.w;

							float range_pos = dot(directional_lights.data[i].direction, v.xyz);
							float range_begin = directional_lights.data[i].shadow_range_begin.x;
							float test_radius = (range_pos - range_begin) * directional_lights.data[i].softshadow_angle;
							vec2 tex_scale = directional_lights.data[i].uv_scale1 * test_radius;
							shadow = sample_directional_soft_shadow(directional_shadow_atlas, pssm_coord.xyz, tex_scale * directional_lights.data[i].soft_shadow_scale, scene_data.taa_frame_count);
							blend_count++;
						}

						if (blend_count < blend_max && depth_z < directional_lights.data[i].shadow_split_offsets.y) {
							vec4 v = vec4(vertex, 1.0);

							BIAS_FUNC(v, 1)

							vec4 pssm_coord = (directional_lights.data[i].shadow_matrix2 * v);
							pssm_coord /= pssm_coord.w;

							float range_pos = dot(directional_lights.data[i].direction, v.xyz);
							float range_begin = directional_lights.data[i].shadow_range_begin.y;
							float test_radius = (range_pos - range_begin) * directional_lights.data[i].softshadow_angle;
							vec2 tex_scale = directional_lights.data[i].uv_scale2 * test_radius;
							float s = sample_directional_soft_shadow(directional_shadow_atlas, pssm_coord.xyz, tex_scale * directional_lights.data[i].soft_shadow_scale, scene_data.taa_frame_count);

							if (blend_count == 0) {
								shadow = s;
							} else {
								//blend
								float blend = smoothstep(0.0, directional_lights.data[i].shadow_split_offsets.x, depth_z);
								shadow = mix(shadow, s, blend);
							}

							blend_count++;
						}

						if (blend_count < blend_max && depth_z < directional_lights.data[i].shadow_split_offsets.z) {
							vec4 v = vec4(vertex, 1.0);

							BIAS_FUNC(v, 2)

							vec4 pssm_coord = (directional_lights.data[i].shadow_matrix3 * v);
							pssm_coord /= pssm_coord.w;

							float range_pos = dot(directional_lights.data[i].direction, v.xyz);
							float range_begin = directional_lights.data[i].shadow_range_begin.z;
							float test_radius = (range_pos - range_begin) * directional_lights.data[i].softshadow_angle;
							vec2 tex_scale = directional_lights.data[i].uv_scale3 * test_radius;
							float s = sample_directional_soft_shadow(directional_shadow_atlas, pssm_coord.xyz, tex_scale * directional_lights.data[i].soft_shadow_scale, scene_data.taa_frame_count);

							if (blend_count == 0) {
								shadow = s;
							} else {
								//blend
								float blend = smoothstep(directional_lights.data[i].shadow_split_offsets.x, directional_lights.data[i].shadow_split_offsets.y, depth_z);
								shadow = mix(shadow, s, blend);
							}

							blend_count++;
						}

						if (blend_count < blend_max && depth_z < directional_lights.data[i].shadow_split_offsets.w) {
							vec4 v = vec4(vertex, 1.0);

							BIAS_FUNC(v, 3)

							vec4 pssm_coord = (directional_lights.data[i].shadow_matrix4 * v);
							pssm_coord /= pssm_coord.w;

							float range_pos = dot(directional_lights.data[i].direction, v.xyz);
							float range_begin = directional_lights.data[i].shadow_range_begin.w;
							float test_radius = (range_pos - range_begin) * directional_lights.data[i].softshadow_angle;
							vec2 tex_scale = directional_lights.data[i].uv_scale4 * test_radius;
							float s = sample_directional_soft_shadow(directional_shadow_atlas, pssm_coord.xyz, tex_scale * directional_lights.data[i].soft_shadow_scale, scene_data.taa_frame_count);

							if (blend_count == 0) {
								shadow = s;
							} else {
								//blend
								float blend = smoothstep(directional_lights.data[i].shadow_split_offsets.y, directional_lights.data[i].shadow_split_offsets.z, depth_z);
								shadow = mix(shadow, s, blend);
							}
						}

					} else { //no soft shadows

						vec4 pssm_coord;
						float blur_factor;

						if (depth_z < directional_lights.data[i].shadow_split_offsets.x) {
							vec4 v = vec4(vertex, 1.0);

							BIAS_FUNC(v, 0)

							pssm_coord = (directional_lights.data[i].shadow_matrix1 * v);
							blur_factor = 1.0;
						} else if (depth_z < directional_lights.data[i].shadow_split_offsets.y) {
							vec4 v = vec4(vertex, 1.0);

							BIAS_FUNC(v, 1)

							pssm_coord = (directional_lights.data[i].shadow_matrix2 * v);
							// Adjust shadow blur with reference to the first split to reduce discrepancy between shadow splits.
							blur_factor = directional_lights.data[i].shadow_split_offsets.x / directional_lights.data[i].shadow_split_offsets.y;
						} else if (depth_z < directional_lights.data[i].shadow_split_offsets.z) {
							vec4 v = vec4(vertex, 1.0);

							BIAS_FUNC(v, 2)

							pssm_coord = (directional_lights.data[i].shadow_matrix3 * v);
							// Adjust shadow blur with reference to the first split to reduce discrepancy between shadow splits.
							blur_factor = directional_lights.data[i].shadow_split_offsets.x / directional_lights.data[i].shadow_split_offsets.z;
						} else {
							vec4 v = vec4(vertex, 1.0);

							BIAS_FUNC(v, 3)

							pssm_coord = (directional_lights.data[i].shadow_matrix4 * v);
							// Adjust shadow blur with reference to the first split to reduce discrepancy between shadow splits.
							blur_factor = directional_lights.data[i].shadow_split_offsets.x / directional_lights.data[i].shadow_split_offsets.w;
						}

						pssm_coord /= pssm_coord.w;

						shadow = sample_directional_pcf_shadow(directional_shadow_atlas, scene_data.directional_shadow_pixel_size * directional_lights.data[i].soft_shadow_scale * (blur_factor + (1.0 - blur_factor) * float(directional_lights.data[i].blend_splits)), pssm_coord, scene_data.taa_frame_count);

						if (directional_lights.data[i].blend_splits) {
							float pssm_blend;
							float blur_factor2;

							if (depth_z < directional_lights.data[i].shadow_split_offsets.x) {
								vec4 v = vec4(vertex, 1.0);
								BIAS_FUNC(v, 1)
								pssm_coord = (directional_lights.data[i].shadow_matrix2 * v);
								pssm_blend = smoothstep(directional_lights.data[i].shadow_split_offsets.x - directional_lights.data[i].shadow_split_offsets.x * 0.1, directional_lights.data[i].shadow_split_offsets.x, depth_z);
								// Adjust shadow blur with reference to the first split to reduce discrepancy between shadow splits.
								blur_factor2 = directional_lights.data[i].shadow_split_offsets.x / directional_lights.data[i].shadow_split_offsets.y;
							} else if (depth_z < directional_lights.data[i].shadow_split_offsets.y) {
								vec4 v = vec4(vertex, 1.0);
								BIAS_FUNC(v, 2)
								pssm_coord = (directional_lights.data[i].shadow_matrix3 * v);
								pssm_blend = smoothstep(directional_lights.data[i].shadow_split_offsets.y - directional_lights.data[i].shadow_split_offsets.y * 0.1, directional_lights.data[i].shadow_split_offsets.y, depth_z);
								// Adjust shadow blur with reference to the first split to reduce discrepancy between shadow splits.
								blur_factor2 = directional_lights.data[i].shadow_split_offsets.x / directional_lights.data[i].shadow_split_offsets.z;
							} else if (depth_z < directional_lights.data[i].shadow_split_offsets.z) {
								vec4 v = vec4(vertex, 1.0);
								BIAS_FUNC(v, 3)
								pssm_coord = (directional_lights.data[i].shadow_matrix4 * v);
								pssm_blend = smoothstep(directional_lights.data[i].shadow_split_offsets.z - directional_lights.data[i].shadow_split_offsets.z * 0.1, directional_lights.data[i].shadow_split_offsets.z, depth_z);
								// Adjust shadow blur with reference to the first split to reduce discrepancy between shadow splits.
								blur_factor2 = directional_lights.data[i].shadow_split_offsets.x / directional_lights.data[i].shadow_split_offsets.w;
							} else {
								pssm_blend = 0.0; //if no blend, same coord will be used (divide by z will result in same value, and already cached)
								blur_factor2 = 1.0;
							}

							pssm_coord /= pssm_coord.w;

							float shadow2 = sample_directional_pcf_shadow(directional_shadow_atlas, scene_data.directional_shadow_pixel_size * directional_lights.data[i].soft_shadow_scale * (blur_factor2 + (1.0 - blur_factor2) * float(directional_lights.data[i].blend_splits)), pssm_coord, scene_data.taa_frame_count);
							shadow = mix(shadow, shadow2, pssm_blend);
						}
					}
#ifdef VSM_PROJECTION
					} // dir_df_blend < 0.999
					if (dir_df_blend > 0.001) {
						float df_shadow = df_shadow_upsample(df_light_layer(dir_vsm_flags), depth_z, geo_normal);
						shadow = dir_df_blend >= 0.999 ? df_shadow : mix(shadow, df_shadow, dir_df_blend);
					}
#endif

#ifdef USE_LIGHTMAP
					if (shadowmask_mode == LIGHTMAP_SHADOWMASK_MODE_REPLACE) {
						shadow = mix(shadow, shadowmask, smoothstep(directional_lights.data[i].fade_from, directional_lights.data[i].fade_to, vertex.z)); //done with negative values for performance
					} else if (shadowmask_mode == LIGHTMAP_SHADOWMASK_MODE_OVERLAY) {
						shadow = shadowmask * mix(shadow, 1.0, smoothstep(directional_lights.data[i].fade_from, directional_lights.data[i].fade_to, vertex.z)); //done with negative values for performance
					} else {
#endif
						shadow = mix(shadow, 1.0, smoothstep(directional_lights.data[i].fade_from, directional_lights.data[i].fade_to, vertex.z)); //done with negative values for performance
#ifdef USE_LIGHTMAP
					}
#endif

#ifdef USE_VERTEX_LIGHTING
					diffuse_light *= mix(1.0, shadow, diffuse_light_interp.a);
					direct_specular_light *= mix(1.0, shadow, specular_light_interp.a);
#endif

#undef BIAS_FUNC
				} // shadows

				if (i < 4) {
					shadow0 |= uint(clamp(shadow * 255.0, 0.0, 255.0)) << (i * 8);
				} else {
					shadow1 |= uint(clamp(shadow * 255.0, 0.0, 255.0)) << ((i - 4) * 8);
				}
			}

#ifdef USE_LIGHTMAP
		} else { // shadowmask_mode == LIGHTMAP_SHADOWMASK_MODE_ONLY

#ifdef USE_VERTEX_LIGHTING
			diffuse_light *= mix(1.0, shadowmask, diffuse_light_interp.a);
			direct_specular_light *= mix(1.0, shadowmask, specular_light_interp.a);
#endif

			shadow0 |= uint(clamp(shadowmask * 255.0, 0.0, 255.0));
		}
#endif // USE_LIGHTMAP

#endif // SHADOWS_DISABLED

#ifndef USE_VERTEX_LIGHTING

		for (uint i = 0; i < 8; i++) {
			if (i >= scene_data.directional_light_count) {
				break;
			}

			if (!bool(directional_lights.data[i].mask & instances.data[instance_index].layer_mask)) {
				continue; //not masked
			}

			if (directional_lights.data[i].bake_mode == LIGHT_BAKE_STATIC && bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_LIGHTMAP)) {
				continue; // Statically baked light and object uses lightmap, skip
			}

			if (ml_pixel_active && (directional_lights.data[i].light_flags & LIGHT_FLAG_MEGALIGHTS) != 0u) {
				continue; // Handled by MegaLights direct-light composite.
			}

#ifdef LIGHT_TRANSMITTANCE_USED
			float transmittance_z = transmittance_depth;
#ifndef SHADOWS_DISABLED
#ifdef VSM_PROJECTION
			// GodotNext: vsm_projection (#222), rt_shadows (#141).
#ifdef RT_SHADOW_SAMPLING
			const bool rt_transmittance = rt_shadow_light_sampled(directional_lights.data[i].rt_shadow_flags);
#else
			const bool rt_transmittance = false;
#endif
			const bool vsm_transmittance = !rt_transmittance && vsm_light_sampled(directional_lights.data[i].vsm_flags);
#ifdef RT_SHADOW_SAMPLING
			if (rt_transmittance && directional_lights.data[i].shadow_opacity > 0.001) {
				float rt_thickness = rt_shadow_sample_hit_dist(directional_lights.data[i].rt_shadow_tile_base, uvec2(NEXTGEO_FRAG_COORD.xy));
				if (rt_thickness >= 0.0) {
					transmittance_z = rt_thickness;
				}
			} else
#endif
			if (vsm_transmittance && directional_lights.data[i].shadow_opacity > 0.001) {
				float vsm_thickness = vsm_transmittance_directional(directional_lights.data[i].vsm_map_base, directional_lights.data[i].vsm_flags, vsm_world_position(vertex - geo_normal * directional_lights.data[i].shadow_transmittance_bias.x), -vertex.z, vsm_level_noise());
				if (vsm_thickness >= 0.0) {
					transmittance_z = vsm_thickness;
				}
			}
			if (!rt_transmittance && !vsm_transmittance && directional_lights.data[i].shadow_opacity > 0.001) {
#else
			if (directional_lights.data[i].shadow_opacity > 0.001) {
#endif
				float depth_z = -vertex.z;

				if (depth_z < directional_lights.data[i].shadow_split_offsets.x) {
					vec4 trans_vertex = vec4(vertex - geo_normal * directional_lights.data[i].shadow_transmittance_bias.x, 1.0);
					vec4 trans_coord = directional_lights.data[i].shadow_matrix1 * trans_vertex;
					trans_coord /= trans_coord.w;

					float shadow_z = textureLod(sampler2D(directional_shadow_atlas, SAMPLER_LINEAR_CLAMP), trans_coord.xy, 0.0).r;
					shadow_z *= directional_lights.data[i].shadow_z_range.x;
					float z = trans_coord.z * directional_lights.data[i].shadow_z_range.x;

					transmittance_z = z - shadow_z;
				} else if (depth_z < directional_lights.data[i].shadow_split_offsets.y) {
					vec4 trans_vertex = vec4(vertex - geo_normal * directional_lights.data[i].shadow_transmittance_bias.y, 1.0);
					vec4 trans_coord = directional_lights.data[i].shadow_matrix2 * trans_vertex;
					trans_coord /= trans_coord.w;

					float shadow_z = textureLod(sampler2D(directional_shadow_atlas, SAMPLER_LINEAR_CLAMP), trans_coord.xy, 0.0).r;
					shadow_z *= directional_lights.data[i].shadow_z_range.y;
					float z = trans_coord.z * directional_lights.data[i].shadow_z_range.y;

					transmittance_z = z - shadow_z;
				} else if (depth_z < directional_lights.data[i].shadow_split_offsets.z) {
					vec4 trans_vertex = vec4(vertex - geo_normal * directional_lights.data[i].shadow_transmittance_bias.z, 1.0);
					vec4 trans_coord = directional_lights.data[i].shadow_matrix3 * trans_vertex;
					trans_coord /= trans_coord.w;

					float shadow_z = textureLod(sampler2D(directional_shadow_atlas, SAMPLER_LINEAR_CLAMP), trans_coord.xy, 0.0).r;
					shadow_z *= directional_lights.data[i].shadow_z_range.z;
					float z = trans_coord.z * directional_lights.data[i].shadow_z_range.z;

					transmittance_z = z - shadow_z;
				} else {
					vec4 trans_vertex = vec4(vertex - geo_normal * directional_lights.data[i].shadow_transmittance_bias.w, 1.0);
					vec4 trans_coord = directional_lights.data[i].shadow_matrix4 * trans_vertex;
					trans_coord /= trans_coord.w;

					float shadow_z = textureLod(sampler2D(directional_shadow_atlas, SAMPLER_LINEAR_CLAMP), trans_coord.xy, 0.0).r;
					shadow_z *= directional_lights.data[i].shadow_z_range.w;
					float z = trans_coord.z * directional_lights.data[i].shadow_z_range.w;

					transmittance_z = z - shadow_z;
				}
			}
#endif // !SHADOWS_DISABLED
#endif // LIGHT_TRANSMITTANCE_USED

			float shadow = 1.0;
#ifndef SHADOWS_DISABLED
			if (i < 4) {
				shadow = float(shadow0 >> (i * 8u) & 0xFFu) / 255.0;
			} else {
				shadow = float(shadow1 >> ((i - 4u) * 8u) & 0xFFu) / 255.0;
			}

			shadow = mix(1.0, shadow, directional_lights.data[i].shadow_opacity);

			// GodotNext: light_source_parity (#140). Per-light contact shadows with casting/non-casting intensities.
			if (bool(implementation_data.ss_effects_flags & SCREEN_SPACE_EFFECTS_FLAGS_USE_SSCS) && directional_lights.data[i].sscs_index != 0xFFFFFFFFu) {
				bool casts_shadows = bool(instances.data[instance_index].flags & INSTANCE_FLAGS_CASTS_SHADOWS);
				float cs_intensity = casts_shadows
						? directional_lights.data[i].contact_shadow_casting_intensity
						: directional_lights.data[i].contact_shadow_non_casting_intensity;
				if (cs_intensity > 0.0) {
#ifdef USE_MULTIVIEW
					float sscs_layer = float(directional_lights.data[i].sscs_index * 2u + uint(ViewIndex));
#else
					float sscs_layer = float(directional_lights.data[i].sscs_index);
#endif // USE_MULTIVIEW
					float sscs_shadow = textureLod(sampler2DArray(sscs_buffer, SAMPLER_LINEAR_CLAMP), vec3(screen_uv, sscs_layer), 0.0).r;
					shadow = min(shadow, mix(1.0, sscs_shadow, cs_intensity));
				}
			}
#endif

			blur_shadow(shadow);

#ifdef DEBUG_DRAW_PSSM_SPLITS
			vec3 tint = vec3(1.0);
			if (-vertex.z < directional_lights.data[i].shadow_split_offsets.x) {
				tint = vec3(1.0, 0.0, 0.0);
			} else if (-vertex.z < directional_lights.data[i].shadow_split_offsets.y) {
				tint = vec3(0.0, 1.0, 0.0);
			} else if (-vertex.z < directional_lights.data[i].shadow_split_offsets.z) {
				tint = vec3(0.0, 0.0, 1.0);
			} else {
				tint = vec3(1.0, 1.0, 0.0);
			}
			tint = mix(tint, vec3(1.0), shadow);
			shadow = 1.0;
#endif

			float size_A = sc_use_directional_soft_shadows() ? directional_lights.data[i].size : 0.0;

			vec3 dir_light_color = directional_lights.data[i].color * directional_lights.data[i].energy;
#ifdef LIGHT_FUNCTION_ATLAS
			if (sc_use_light_function() && directional_lights.data[i].light_function_index != LIGHT_FUNCTION_NONE) {
				dir_light_color *= light_function_mask(light_function_data.data[directional_lights.data[i].light_function_index], light_function_atlas, SAMPLER_LINEAR_CLAMP, lf_world_position(vertex));
			}
#endif

			light_compute(normal, directional_lights.data[i].direction, normalize(view), size_A,
#ifndef DEBUG_DRAW_PSSM_SPLITS
					dir_light_color,
#else
					dir_light_color * tint,
#endif
					true, shadow, f0, roughness, metallic, directional_lights.data[i].specular, albedo, alpha, screen_uv, energy_compensation,
#ifdef LIGHT_BACKLIGHT_USED
					backlight,
#endif
#ifdef LIGHT_TRANSMITTANCE_USED
					transmittance_color,
					transmittance_depth,
					transmittance_boost,
					transmittance_z,
#endif
#ifdef LIGHT_RIM_USED
					rim, rim_tint,
#endif
#ifdef LIGHT_CLEARCOAT_USED
					clearcoat, clearcoat_roughness, geo_normal,
#endif // LIGHT_CLEARCOAT_USED
#ifdef LIGHT_ANISOTROPY_USED
					binormal,
					tangent, anisotropy,
#endif
					diffuse_light,
					direct_specular_light);
		}
#endif // USE_VERTEX_LIGHTING
	}

#ifndef USE_VERTEX_LIGHTING
#ifdef FORWARD_CLUSTERED_LIGHT_GRID
	if (light_grid_is_active()) {
		// GodotNext: light_grid (#139, plan §21.3 contract M2).
		// Iterate packed per-cell light list for non-MegaLights lights when grid mode is active.
#ifdef USE_MULTIVIEW
		uvec2 lg_screen_pixel = uvec2(combined_uv.xy / scene_data.screen_pixel_size);
#else
		uvec2 lg_screen_pixel = uvec2(NEXTGEO_FRAG_COORD.xy);
#endif
		light_grid_process_lights(ml_pixel_active, lg_screen_pixel, instances.data[instance_index].layer_mask, instances.data[instance_index].flags, vertex, view, normal, vertex_ddx, vertex_ddy, f0, roughness, metallic, scene_data.taa_frame_count, albedo, alpha, screen_uv, energy_compensation,
#ifdef LIGHT_BACKLIGHT_USED
				backlight,
#endif
#ifdef LIGHT_TRANSMITTANCE_USED
				transmittance_color,
				transmittance_depth,
				transmittance_boost,
#endif
#ifdef LIGHT_RIM_USED
				rim,
				rim_tint,
#endif
#ifdef LIGHT_CLEARCOAT_USED
				clearcoat, clearcoat_roughness, geo_normal,
#endif // LIGHT_CLEARCOAT_USED
#ifdef LIGHT_ANISOTROPY_USED
				binormal, tangent, anisotropy,
#endif
				diffuse_light, direct_specular_light);
	} else
#endif // FORWARD_CLUSTERED_LIGHT_GRID
	{
	{ //omni lights

		uint cluster_omni_offset = cluster_offset;

		uint item_min;
		uint item_max;
		uint item_from;
		uint item_to;

		cluster_get_item_range(cluster_omni_offset + implementation_data.max_cluster_element_count_div_32 + cluster_z, item_min, item_max, item_from, item_to);

		item_from = subgroupBroadcastFirst(subgroupMin(item_from));
		item_to = subgroupBroadcastFirst(subgroupMax(item_to));

		for (uint i = item_from; i < item_to; i++) {
			uint mask = cluster_buffer.data[cluster_omni_offset + i];
			mask &= cluster_get_range_clip_mask(i, item_min, item_max);

			uint merged_mask = subgroupBroadcastFirst(subgroupOr(mask));
			while (merged_mask != 0) {
				uint bit = findMSB(merged_mask);
				merged_mask &= ~(1u << bit);

				if (((1u << bit) & mask) == 0) { //do not process if not originally here
					continue;
				}

				uint light_index = 32 * i + bit;

				if (!bool(omni_lights.data[light_index].mask & instances.data[instance_index].layer_mask)) {
					continue; //not masked
				}

				if (omni_lights.data[light_index].bake_mode == LIGHT_BAKE_STATIC && bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_LIGHTMAP)) {
					continue; // Statically baked light and object uses lightmap, skip
				}

				if (ml_pixel_active && (omni_lights.data[light_index].light_flags & LIGHT_FLAG_MEGALIGHTS) != 0u) {
					continue; // Handled by MegaLights direct-light composite.
				}

				light_process_omni(light_index, vertex, view, normal, vertex_ddx, vertex_ddy, f0, roughness, metallic, scene_data.taa_frame_count, albedo, alpha, screen_uv, energy_compensation,
#ifdef LIGHT_BACKLIGHT_USED
						backlight,
#endif
#ifdef LIGHT_TRANSMITTANCE_USED
						transmittance_color,
						transmittance_depth,
						transmittance_boost,
#endif
#ifdef LIGHT_RIM_USED
						rim,
						rim_tint,
#endif
#ifdef LIGHT_CLEARCOAT_USED
						clearcoat, clearcoat_roughness, geo_normal,
#endif // LIGHT_CLEARCOAT_USED
#ifdef LIGHT_ANISOTROPY_USED
						binormal, tangent, anisotropy,
#endif
						diffuse_light, direct_specular_light);
			}
		}
	}

	{ //spot lights

		uint cluster_spot_offset = cluster_offset + implementation_data.cluster_type_size;

		uint item_min;
		uint item_max;
		uint item_from;
		uint item_to;

		cluster_get_item_range(cluster_spot_offset + implementation_data.max_cluster_element_count_div_32 + cluster_z, item_min, item_max, item_from, item_to);

		item_from = subgroupBroadcastFirst(subgroupMin(item_from));
		item_to = subgroupBroadcastFirst(subgroupMax(item_to));

		for (uint i = item_from; i < item_to; i++) {
			uint mask = cluster_buffer.data[cluster_spot_offset + i];
			mask &= cluster_get_range_clip_mask(i, item_min, item_max);

			uint merged_mask = subgroupBroadcastFirst(subgroupOr(mask));
			while (merged_mask != 0) {
				uint bit = findMSB(merged_mask);
				merged_mask &= ~(1u << bit);

				if (((1u << bit) & mask) == 0) { //do not process if not originally here
					continue;
				}

				uint light_index = 32 * i + bit;

				if (!bool(spot_lights.data[light_index].mask & instances.data[instance_index].layer_mask)) {
					continue; //not masked
				}

				if (spot_lights.data[light_index].bake_mode == LIGHT_BAKE_STATIC && bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_LIGHTMAP)) {
					continue; // Statically baked light and object uses lightmap, skip
				}

				if (ml_pixel_active && (spot_lights.data[light_index].light_flags & LIGHT_FLAG_MEGALIGHTS) != 0u) {
					continue; // Handled by MegaLights direct-light composite.
				}

				light_process_spot(light_index, vertex, view, normal, vertex_ddx, vertex_ddy, f0, roughness, metallic, scene_data.taa_frame_count, albedo, alpha, screen_uv, energy_compensation,
#ifdef LIGHT_BACKLIGHT_USED
						backlight,
#endif
#ifdef LIGHT_TRANSMITTANCE_USED
						transmittance_color,
						transmittance_depth,
						transmittance_boost,
#endif
#ifdef LIGHT_RIM_USED
						rim,
						rim_tint,
#endif
#ifdef LIGHT_CLEARCOAT_USED
						clearcoat, clearcoat_roughness, geo_normal,
#endif // LIGHT_CLEARCOAT_USED
#ifdef LIGHT_ANISOTROPY_USED
						binormal, tangent, anisotropy,
#endif
						diffuse_light, direct_specular_light);
			}
		}
	}

	if (sc_cluster_has_area_light()) { // area lights

		uint cluster_area_offset = cluster_offset + implementation_data.cluster_type_size * 2;

		uint item_min;
		uint item_max;
		uint item_from;
		uint item_to;

		cluster_get_item_range(cluster_area_offset + implementation_data.max_cluster_element_count_div_32 + cluster_z, item_min, item_max, item_from, item_to);

		item_from = subgroupBroadcastFirst(subgroupMin(item_from));
		item_to = subgroupBroadcastFirst(subgroupMax(item_to));

		for (uint i = item_from; i < item_to; i++) {
			uint mask = cluster_buffer.data[cluster_area_offset + i];
			mask &= cluster_get_range_clip_mask(i, item_min, item_max);

			uint merged_mask = subgroupBroadcastFirst(subgroupOr(mask));
			while (merged_mask != 0) {
				uint bit = findMSB(merged_mask);
				merged_mask &= ~(1u << bit);

				if (((1u << bit) & mask) == 0) { //do not process if not originally here
					continue;
				}

				uint light_index = 32 * i + bit;

				if (!bool(area_lights.data[light_index].mask & instances.data[instance_index].layer_mask)) {
					continue; //not masked
				}

				if (area_lights.data[light_index].bake_mode == LIGHT_BAKE_STATIC && bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_LIGHTMAP)) {
					continue; // Statically baked light and object uses lightmap, skip
				}

				if (ml_pixel_active && (area_lights.data[light_index].light_flags & LIGHT_FLAG_MEGALIGHTS) != 0u) {
					continue; // Handled by MegaLights direct-light composite.
				}

				light_process_area(light_index, vertex, view, normal, vertex_ddx, vertex_ddy, f0, roughness, metallic, scene_data.taa_frame_count, albedo, alpha, screen_uv, energy_compensation,
#ifdef LIGHT_BACKLIGHT_USED
						backlight,
#endif
#ifdef LIGHT_TRANSMITTANCE_USED
						transmittance_color,
						transmittance_depth,
						transmittance_boost,
#endif
#ifdef LIGHT_RIM_USED
						rim,
						rim_tint,
#endif
#ifdef LIGHT_CLEARCOAT_USED
						clearcoat, clearcoat_roughness, geo_normal,
#endif
#ifdef LIGHT_ANISOTROPY_USED
						binormal, tangent, anisotropy,
#endif
						diffuse_light, direct_specular_light);
			}
		}
	}
	}
#endif // !USE_VERTEX_LIGHTING
#endif //!defined(MODE_RENDER_DEPTH) && !defined(MODE_UNSHADED)

#ifdef USE_SHADOW_TO_OPACITY
#ifndef MODE_RENDER_DEPTH
	alpha = min(alpha, clamp(length(ambient_light), 0.0, 1.0));

#if defined(ALPHA_SCISSOR_USED) && !defined(NEXTGEO_RESOLVE_COMPUTE)
#ifdef MODE_RENDER_MATERIAL
	if (alpha < alpha_scissor_threshold) {
		alpha = 0.0;
	} else {
		alpha = 1.0;
	}
#else
	if (alpha < alpha_scissor_threshold) {
		discard;
	}
#endif // MODE_RENDER_MATERIAL
#endif // ALPHA_SCISSOR_USED && !NEXTGEO_RESOLVE_COMPUTE

#endif // !MODE_RENDER_DEPTH
#endif // USE_SHADOW_TO_OPACITY

#ifdef MODE_RENDER_DEPTH

#ifdef MODE_AVBOIT_PREPASS
	// GodotNext: avboit (#295). One sample per grid cell, at its center: the bounds pass keeps the
	// cell's nearest and farthest depth by its min and max blend, the occlusion pass adds the surface's
	// optical depth to its slice between them by an additive blend.
	{
		float avboit_alpha = clamp(alpha * scene_data.pass_alpha_multiplier, 0.0, 1.0);
		if (!(avboit_alpha > 0.0)) {
			discard;
		}
		float avboit_depth = avboit_view_depth(inv_projection_matrix, gl_FragCoord.xy, scene_data.viewport_size, gl_FragCoord.z);
#ifdef MODE_AVBOIT_BOUNDS
		avboit_bounds_output = vec4(avboit_depth);
#else
		vec4 avboit_cell_bounds = texelFetch(sampler2D(avboit_bounds, SAMPLER_NEAREST_CLAMP), ivec2(gl_FragCoord.xy), 0);
		uint avboit_own = avboit_slice(avboit_depth, avboit_cell_bounds.r, avboit_cell_bounds.a);
		float avboit_od = avboit_optical_depth(avboit_alpha);
		avboit_occlusion_output_0 = avboit_slice_lanes(avboit_own, 0u) * avboit_od;
		avboit_occlusion_output_1 = avboit_slice_lanes(avboit_own, 1u) * avboit_od;
		avboit_occlusion_output_2 = avboit_slice_lanes(avboit_own, 2u) * avboit_od;
		avboit_occlusion_output_3 = avboit_slice_lanes(avboit_own, 3u) * avboit_od;
#endif
	}
#endif // MODE_AVBOIT_PREPASS

#ifdef MODE_RENDER_SDF

	{
		vec3 local_pos = (implementation_data.sdf_to_bounds * vec4(vertex, 1.0)).xyz;
		ivec3 grid_pos = implementation_data.sdf_offset + ivec3(local_pos * vec3(implementation_data.sdf_size));

		uint albedo16 = 0x1; //solid flag
		albedo16 |= clamp(uint(albedo.r * 31.0), 0, 31) << 11;
		albedo16 |= clamp(uint(albedo.g * 31.0), 0, 31) << 6;
		albedo16 |= clamp(uint(albedo.b * 31.0), 0, 31) << 1;

		imageStore(albedo_volume_grid, grid_pos, uvec4(albedo16));

		uint facing_bits = 0;
		const vec3 aniso_dir[6] = vec3[](
				vec3(1, 0, 0),
				vec3(0, 1, 0),
				vec3(0, 0, 1),
				vec3(-1, 0, 0),
				vec3(0, -1, 0),
				vec3(0, 0, -1));

		vec3 cam_normal = mat3(inv_view_matrix) * normalize(normal_interp);

		float closest_dist = -1e20;

		for (uint i = 0; i < 6; i++) {
			float d = dot(cam_normal, aniso_dir[i]);
			if (d > closest_dist) {
				closest_dist = d;
				facing_bits = (1 << i);
			}
		}

#ifdef NO_IMAGE_ATOMICS
		imageStore(geom_facing_grid, grid_pos, uvec4(imageLoad(geom_facing_grid, grid_pos).r | facing_bits)); //store facing bits
#else
		imageAtomicOr(geom_facing_grid, grid_pos, facing_bits); //store facing bits
#endif

		if (length(emission) > 0.001) {
			float lumas[6];
			vec3 light_total = vec3(0);

			for (int i = 0; i < 6; i++) {
				float strength = max(0.0, dot(cam_normal, aniso_dir[i]));
				vec3 light = emission * strength;
				light_total += light;
				lumas[i] = max(light.r, max(light.g, light.b));
			}

			float luma_total = max(light_total.r, max(light_total.g, light_total.b));

			uint light_aniso = 0;

			for (int i = 0; i < 6; i++) {
				light_aniso |= min(31, uint((lumas[i] / luma_total) * 31.0)) << (i * 5);
			}

			//compress to RGBE9995 to save space

			const float pow2to9 = 512.0f;
			const float B = 15.0f;
			const float N = 9.0f;
			const float LN2 = 0.6931471805599453094172321215;

			float cRed = clamp(light_total.r, 0.0, 65408.0);
			float cGreen = clamp(light_total.g, 0.0, 65408.0);
			float cBlue = clamp(light_total.b, 0.0, 65408.0);

			float cMax = max(cRed, max(cGreen, cBlue));

			float expp = max(-B - 1.0f, floor(log(cMax) / LN2)) + 1.0f + B;

			float sMax = floor((cMax / pow(2.0f, expp - B - N)) + 0.5f);

			float exps = expp + 1.0f;

			if (0.0 <= sMax && sMax < pow2to9) {
				exps = expp;
			}

			float sRed = floor((cRed / pow(2.0f, exps - B - N)) + 0.5f);
			float sGreen = floor((cGreen / pow(2.0f, exps - B - N)) + 0.5f);
			float sBlue = floor((cBlue / pow(2.0f, exps - B - N)) + 0.5f);
			//store as 8985 to have 2 extra neighbor bits
			uint light_rgbe = ((uint(sRed) & 0x1FFu) >> 1) | ((uint(sGreen) & 0x1FFu) << 8) | (((uint(sBlue) & 0x1FFu) >> 1) << 17) | ((uint(exps) & 0x1Fu) << 25);

			imageStore(emission_grid, grid_pos, uvec4(light_rgbe));
			imageStore(emission_aniso_grid, grid_pos, uvec4(light_aniso));
		}
	}

#endif

	// GodotNext: vsm_non_nanite (#218, #318 step 3). After the alpha discard: the nearest depth wins the texel.
#ifdef MODE_VSM
	if (!gl_HelperInvocation) {
		float vsm_depth = vsm_depth_interp;
#ifdef DEPTH_OFFSET_USED
		vsm_depth += depth_offset_clamped;
#endif
		uint packed_depth = vsm_depth_pack(vsm_depth);
		if (packed_depth != 0u) {
			int layer = int((vsm_page_info_interp.x >> 24u) & 1u);
			uint counter = vsm_page_info_interp.y;
			if ((vsm_page_info_interp.x & 0x80000000u) == 0u) {
				ivec2 local_px = ivec2(gl_FragCoord.xy);
				if (all(greaterThanEqual(local_px, ivec2(0))) && all(lessThan(local_px, ivec2(int(VSM_PAGE_SIZE))))) {
					uvec2 phys_page = vsm_raster_entry_page(vsm_page_info_interp.x);
					ivec3 pool_coord = ivec3(ivec2(phys_page * VSM_PAGE_SIZE) + local_px, layer);
					uint prev_depth = imageAtomicMax(vsm_pool, pool_coord, packed_depth);
					uint prev_count = 0u;
					if (counter != 0xFFFFFFFFu) {
						prev_count = atomicAdd(vsm_pair_texels.data[1u + 2u * counter], 1u);
					}
					// #277: every atomic's result is used.
					if (prev_depth == 0xFFFFFFFFu || prev_count == 0xFFFFFFFFu) {
						vsm_pair_texels.data[0] = 1u;
					}
				}
			} else {
				ivec2 rel_px = ivec2(gl_FragCoord.xy);
				uint mip = vsm_page_info_interp.x & 0xFFu;
				int dim = int(VSM_VIRTUAL_SIZE >> mip);
				if (all(greaterThanEqual(rel_px, ivec2(0))) && all(lessThan(rel_px, ivec2(dim)))) {
					uvec4 rmeta1 = vsm_routed_draws.data[vsm_page_info_interp.w * 2u + 1u];
					uint bpack = rmeta1.x;
					uvec2 win_page = uvec2(rel_px) >> VSM_PAGE_SIZE_SHIFT;
					uvec2 p0 = uvec2(bpack & 0xFFu, (bpack >> 8u) & 0xFFu);
					uvec2 p1 = uvec2((bpack >> 16u) & 0xFFu, (bpack >> 24u) & 0xFFu);
					if (win_page.x >= p0.x && win_page.x <= p1.x && win_page.y >= p0.y && win_page.y <= p1.y) {
						uint map = vsm_page_info_interp.z;
						uint side = VSM_PAGES_PER_SIDE >> mip;
						VSMMapData md = vsm_maps.data[map];
						uvec2 slot = (md.kind == VSM_MAP_KIND_DIRECTIONAL) ? (uvec2((md.origin >> int(mip)) + ivec2(win_page)) & uvec2(side - 1u)) : win_page;
						uint local_entry = vsm_raster_mip_entry_offset(mip) + slot.y * side + slot.x;
						uint mask_word = vsm_dirty_mask.data[map * VSM_DIRTY_MASK_WORDS_PER_MAP + (local_entry >> 5u)];
						if ((mask_word & (1u << (local_entry & 31u))) != 0u) {
							uint entry = vsm_page_table.entries[map * VSM_ENTRIES_PER_MAP + local_entry];
							if ((entry & VSM_ENTRY_ALLOCATED) != 0u) {
								uvec2 phys_page = vsm_raster_entry_page(entry);
								uint p = phys_page.y * rmeta1.y + phys_page.x;
								uint d = vsm_dirty_index.data[p];
								uint req_dirty = layer != 0 ? VSM_ENTRY_DIRTY_DYNAMIC : VSM_ENTRY_DIRTY_STATIC;
								if ((vsm_dirty.data[d].w & req_dirty) != 0u) {
									ivec2 local_px = rel_px & ivec2(int(VSM_PAGE_SIZE - 1u));
									ivec3 pool_coord = ivec3(ivec2(phys_page * VSM_PAGE_SIZE) + local_px, layer);
									uint prev_depth = imageAtomicMax(vsm_pool, pool_coord, packed_depth);
									uint prev_count = 0u;
									uint prev_page_count = 0u;
									if (counter != 0xFFFFFFFFu) {
										uint box_slot = rmeta1.z + counter;
										prev_count = atomicAdd(vsm_pair_texels.data[1u + 2u * box_slot], 1u);
										prev_page_count = atomicAdd(vsm_pair_texels.data[1u + 2u * (rmeta1.z + rmeta1.w) + 2u * d + uint(layer)], 1u);
									}
									// #277: every atomic's result is used.
									if (prev_depth == 0xFFFFFFFFu || prev_count == 0xFFFFFFFFu || prev_page_count == 0xFFFFFFFFu) {
										vsm_pair_texels.data[0] = 1u;
									}
								}
							}
						}
					}
				}
			}
		}
	}
#endif

#ifdef MODE_RENDER_MATERIAL

	albedo_output_buffer.rgb = albedo;
	albedo_output_buffer.a = alpha;

	normal_output_buffer.rgb = encode24(normal) * 0.5 + 0.5;
	normal_output_buffer.a = 0.0;
	depth_output_buffer.r = -vertex.z;

	orm_output_buffer.r = ao;
	orm_output_buffer.g = roughness;
	orm_output_buffer.b = metallic;
	orm_output_buffer.a = sss_strength;

	emission_output_buffer.rgb = emission;
	emission_output_buffer.a = 0.0;
#endif

#ifdef MODE_RENDER_NEXTGEO_FALLBACK
	nextgeo_fallback_out = draw_call.uv_offset;
#endif

#ifdef MODE_RENDER_NORMAL_ROUGHNESS
	normal_roughness_output_buffer = vec4(encode24(normal) * 0.5 + 0.5, roughness);

	// We encode the dynamic static into roughness.
	// Values over 0.5 are dynamic, under 0.5 are static.
	normal_roughness_output_buffer.w = normal_roughness_output_buffer.w * (127.0 / 255.0);
	if (bool(instances.data[instance_index].flags & INSTANCE_FLAGS_DYNAMIC)) {
		normal_roughness_output_buffer.w = 1.0 - normal_roughness_output_buffer.w;
	}
	normal_roughness_output_buffer.w = normal_roughness_output_buffer.w;

	// GodotNext: megalights_inputs (#136).
	// RGB is diffuse albedo: albedo * (1 - metallic). A is the direct-light occlusion
	// the clustered loop applies, mix(1, ao, ao_light_affect). The bent-normal cone
	// affects indirect specular only, so it is not stored. F0 uses the base albedo.
	// albedo, metallic and ao already include the decals (megalights_decals above).
	// A material without fragment() reads the shader defaults here, which fold to
	// constants, so it needs no separate path that would skip the decals.
	// Pack constants and ML_QUANTIZE_CHROMA come from MegaLightsInputs::glsl_pack_prelude().
#ifdef MODE_MEGALIGHTS_INPUTS
	{
		vec3 ml_base_albedo = albedo;
		float ml_metallic = metallic;
		float ml_specular = specular;
		float ml_direct_occ = mix(1.0, ao, ao_light_affect);
		ml_albedo_buffer = vec4(ml_base_albedo * (1.0 - ml_metallic), ml_direct_occ);

		float ml_dielectric = ML_DIELECTRIC_SCALE * ml_specular * ml_specular;
		vec3 ml_f0 = mix(vec3(ml_dielectric), ml_base_albedo, vec3(ml_metallic));
		float ml_luma = dot(ml_f0, vec3(ML_LUMA_R, ML_LUMA_G, ML_LUMA_B));
		float ml_cb = (ml_f0.b - ml_luma) / ML_CB_SCALE;
		float ml_cr = (ml_f0.r - ml_luma) / ML_CR_SCALE;
		float ml_cb4 = ML_QUANTIZE_CHROMA(ml_cb);
		float ml_cr4 = ML_QUANTIZE_CHROMA(ml_cr);
		float ml_tint = (ml_cb4 * 16.0 + ml_cr4) / 255.0;

		uint ml_model = 0u;
#ifdef MEGALIGHTS_FALLBACK
		ml_model = uint(ML_MODEL_FALLBACK);
#else
		uint ml_flags = 0u;
#ifdef LIGHT_CLEARCOAT_USED
		ml_flags |= uint(ML_FLAG_CLEARCOAT);
#endif
#ifdef LIGHT_TRANSMITTANCE_USED
		ml_flags |= uint(ML_FLAG_TRANSMISSION);
#endif
#ifdef ENABLE_SSS
		ml_flags |= uint(ML_FLAG_SSS);
		ml_model = uint(ML_MODEL_SSS);
#elif defined(LIGHT_CLEARCOAT_USED)
		ml_model = uint(ML_MODEL_CLEARCOAT);
#endif
#ifdef MEGALIGHTS_DIFFUSE_LAMBERT
		ml_flags |= uint(ML_FLAG_DIFFUSE_LAMBERT);
#endif
		ml_model |= ml_flags;
#endif
		uint ml_layer_group = uint(instances.data[instance_index].compressed_aabb_position_pad.w + 0.5);
		ml_material_buffer = vec4(ml_luma, ml_tint, float(ml_model) / 255.0, float(ml_layer_group) / 255.0);
	}
#endif

#ifdef MODE_RENDER_VOXEL_GI
	if (bool(instances.data[instance_index].flags & INSTANCE_FLAGS_USE_VOXEL_GI)) { // process voxel_gi_instances
		uint index1 = instances.data[instance_index].gi_offset & 0xFFFF;
		uint index2 = instances.data[instance_index].gi_offset >> 16;
		voxel_gi_buffer.x = index1 & 0xFFu;
		voxel_gi_buffer.y = index2 & 0xFFu;
	} else {
		voxel_gi_buffer.x = 0xFF;
		voxel_gi_buffer.y = 0xFF;
	}
#endif

#ifdef MODE_VISIBILITY_RESOLVE
	nextgeo_instance_id = _ng_record_index;
#ifdef MODE_NEXTGEO_GBUFFER_WRITE
	// GodotNext: nextgeo_gbuffer_resolve (#322). Pack post-decal, roughness-limited PBR attributes
	// for Stage B's single material-free lighting pass while normal_roughness keeps pre-decal §6.3 encoding.
	{
		uint _ng_gb_flags = NEXTGEO_GBUFFER_FLAG_VALID;
#ifdef DIFFUSE_BURLEY
		_ng_gb_flags |= NEXTGEO_GBUFFER_FLAG_DIFFUSE_BURLEY;
#endif
#ifdef MODE_UNSHADED
		_ng_gb_flags |= NEXTGEO_GBUFFER_FLAG_UNSHADED;
#endif
#ifdef FOG_DISABLED
		_ng_gb_flags |= NEXTGEO_GBUFFER_FLAG_FOG_DISABLED;
#endif
		nextgeo_gbuffer_0_out = vec4(albedo, _ng_gb_roughness);
		nextgeo_gbuffer_1_out = uvec4(
				nextgeo_gbuffer_pack_oct16(_ng_gb_normal),
				nextgeo_gbuffer_pack_oct12_ao_la(geo_normal, ao_light_affect),
				nextgeo_gbuffer_pack_rgb9e5(emission),
				nextgeo_gbuffer_pack_w(metallic, specular, ao, _ng_gb_flags));
	}
#endif
#endif

#endif //MODE_RENDER_NORMAL_ROUGHNESS

//nothing happens, so a tree-ssa optimizer will result in no fragment shader :)
#else

	// multiply by albedo
	diffuse_light *= albedo; // ambient must be multiplied by albedo at the end

	// apply direct light AO
	diffuse_light *= ao;
	direct_specular_light *= ao;

	// apply metallic
	diffuse_light *= 1.0 - metallic;
	ambient_light *= 1.0 - metallic;

	// GodotNext: megalights_frame (#143, plan §21.3 contract M6) & megalights_fog_translucency (#137, M7).
	// Opaque pixels composite denoised demodulated direct diffuse & specular radiance.
	// Transparent pixels composite high-quality per-pixel front-layer MegaLights when front-layer
	// depth matches, or fall back to the shared D17 translucency volume direct SH-L1 channel.
#if !defined(MODE_RENDER_DEPTH) && !defined(MODE_UNSHADED) && !defined(MEGALIGHTS_FALLBACK) && !defined(USE_VERTEX_LIGHTING) && !defined(MODE_RENDER_SDF) && !defined(MODE_VSM)
	if (ml_pixel_active) {
		float ml_nov = clamp(dot(normal, view), 0.0001, 1.0);
		vec2 ml_dfg = prefiltered_dfg(roughness, ml_nov);
		vec3 ml_energy_comp = 1.0 + f0 * (1.0 / max(ml_dfg.y, 1e-4) - 1.0);
		float ml_f90 = clamp(dot(f0, vec3(50.0 * 0.33)), 0.0, 1.0);
		vec3 ml_spec_env_brdf = max(ml_energy_comp * ((vec3(ml_f90) - f0) * ml_dfg.x + f0 * ml_dfg.y), vec3(0.0));
		if (ml_translucent_active) {
			bool ml_used_front_layer = false;
			if (sc_use_megalights_front_layer()) {
				float ml_fl_depth = texelFetch(nextgi_front_layer_depth, ivec2(NEXTGEO_FRAG_COORD.xy), 0).r;
				if (ml_fl_depth > 0.0) {
					vec2 ml_fl_ndc = NEXTGEO_FRAG_COORD.xy / scene_data.viewport_size * 2.0 - 1.0;
					vec4 ml_fl_view = inv_projection_matrix * vec4(ml_fl_ndc, ml_fl_depth, 1.0);
					float ml_fl_view_z = ml_fl_view.z / ml_fl_view.w;
					if (abs(vertex_interp.z - ml_fl_view_z) <= max(0.001, abs(vertex_interp.z) * 0.001)) {
						ivec2 ml_px = ivec2(NEXTGEO_FRAG_COORD.xy);
						vec3 ml_fl_diff = max(texelFetch(sampler2D(megalights_front_layer_diffuse, SAMPLER_NEAREST_CLAMP), ml_px, 0).rgb, vec3(0.0));
						vec3 ml_fl_spec = max(texelFetch(sampler2D(megalights_front_layer_specular, SAMPLER_NEAREST_CLAMP), ml_px, 0).rgb, vec3(0.0));
						diffuse_light += ml_fl_diff * albedo * (1.0 - metallic) * ao;
						direct_specular_light += ml_fl_spec * ml_spec_env_brdf * ao;
						ml_used_front_layer = true;
					}
				}
			}
			if (!ml_used_front_layer) {
				vec3 ml_world_n = mat3(inv_view_matrix) * normal;
				vec3 ml_world_ref = mat3(inv_view_matrix) * reflect(-view, normal);
				vec3 ml_d17_diff;
				vec3 ml_d17_spec;
				megalights_translucency_volume(screen_uv, -vertex_interp.z, ml_world_n, ml_world_ref, roughness, ml_d17_diff, ml_d17_spec);
				diffuse_light += ml_d17_diff * albedo * (1.0 - metallic) * ao;
				direct_specular_light += ml_d17_spec * ml_spec_env_brdf * ao;
			}
		} else {
			ivec2 ml_px = ivec2(NEXTGEO_FRAG_COORD.xy);
			vec3 ml_diff_demod = max(texelFetch(sampler2D(megalights_diffuse, SAMPLER_NEAREST_CLAMP), ml_px, 0).rgb, vec3(0.0));
			vec3 ml_spec_demod = max(texelFetch(sampler2D(megalights_specular, SAMPLER_NEAREST_CLAMP), ml_px, 0).rgb, vec3(0.0));
			vec3 ml_diff_factor = max(albedo * (1.0 - metallic), vec3(0.01));
			vec3 ml_spec_factor = max(ml_spec_env_brdf, vec3(0.01));
#ifndef AMBIENT_LIGHT_DISABLED
			float ml_direct_ssao = ml_ssao_direct_scale;
#else
			float ml_direct_ssao = 1.0;
#endif
			diffuse_light += ml_diff_demod * ml_diff_factor * ml_direct_ssao;
			direct_specular_light += ml_spec_demod * ml_spec_factor * ml_direct_ssao;
		}
	}
#endif

#ifdef MODE_NEXTGEO_GBUFFER_LIGHTING
	} // (_ng_gbuffer_flags & NEXTGEO_GBUFFER_FLAG_UNSHADED) == 0u
#endif

#ifndef FOG_DISABLED
	//restore fog
	fog = vec4(unpackHalf2x16(fog_rg), unpackHalf2x16(fog_ba));
#endif //!FOG_DISABLED

#ifdef MODE_SEPARATE_SPECULAR

#ifdef MODE_UNSHADED
	diffuse_buffer = vec4(albedo.rgb, 0.0);
	specular_buffer = vec4(0.0);

#elif defined(MODE_NEXTGEO_GBUFFER_LIGHTING)
	if ((_ng_gbuffer_flags & NEXTGEO_GBUFFER_FLAG_UNSHADED) != 0u) {
		diffuse_buffer = vec4(albedo.rgb, 0.0);
		specular_buffer = vec4(0.0);
	} else {
		diffuse_buffer = vec4(emission + diffuse_light + ambient_light, sss_strength);
		specular_buffer = vec4(direct_specular_light + indirect_specular_light, metallic);
	}
#else

#ifdef SSS_MODE_SKIN
	sss_strength = -sss_strength;
#endif
	diffuse_buffer = vec4(emission + diffuse_light + ambient_light, sss_strength);
	specular_buffer = vec4(direct_specular_light + indirect_specular_light, metallic);
#endif

#ifndef FOG_DISABLED
	diffuse_buffer.rgb = diffuse_buffer.rgb * fog.a + fog.rgb;
	specular_buffer.rgb = specular_buffer.rgb * fog.a;
#endif //!FOG_DISABLED

#else //MODE_SEPARATE_SPECULAR

	alpha *= scene_data.pass_alpha_multiplier;

#ifdef MODE_UNSHADED
	frag_color = vec4(albedo, alpha);
#elif defined(MODE_NEXTGEO_GBUFFER_LIGHTING)
	if ((_ng_gbuffer_flags & NEXTGEO_GBUFFER_FLAG_UNSHADED) != 0u) {
		frag_color = vec4(albedo, alpha);
	} else {
		frag_color = vec4(emission + ambient_light + diffuse_light + direct_specular_light + indirect_specular_light, alpha);
	}
#else
	frag_color = vec4(emission + ambient_light + diffuse_light + direct_specular_light + indirect_specular_light, alpha);
//frag_color = vec4(1.0);
#endif //USE_NO_SHADING

#ifndef FOG_DISABLED
	frag_color.rgb = frag_color.rgb * fog.a + fog.rgb;
#endif //!FOG_DISABLED

#if defined(PREMUL_ALPHA_USED) && !defined(MODE_RENDER_DEPTH)
	frag_color.rgb *= premul_alpha;
#endif //PREMUL_ALPHA_USED

	// GodotNext: avboit (#295). The AVBOIT composite: the shaded surface weighted by the
	// transmittance in front of it, for an accumulation that sums the same in any draw order
	// (RendererRD::AVBOIT::CompositeMode: 1 mix, 2 premultiplied alpha, 3 add, 4 subtract, 5 and 6 as
	// 1 and 2 for surfaces the pre-passes do not record).
	// GodotNext: avboit (#295) with nextgeo_shading_bins (#158). NextGeo's compute shading bins shade
	// opaque surfaces only, and a compute stage has no gl_FragCoord or screen derivatives.
#ifndef NEXTGEO_RESOLVE_COMPUTE
	if (sc_avboit_composite() != 0u) {
		uint avboit_mode = sc_avboit_composite();
		float avboit_alpha = clamp(frag_color.a, 0.0, 1.0);
		bool avboit_recorded = avboit_mode <= 2u;
		bool avboit_covers = avboit_recorded || avboit_mode >= 5u;
		vec2 avboit_grid = vec2(textureSize(sampler2D(avboit_bounds, SAMPLER_NEAREST_CLAMP), 0));
		ivec2 avboit_cell = clamp(ivec2(gl_FragCoord.xy * scene_data.screen_pixel_size * avboit_grid), ivec2(0), ivec2(avboit_grid) - 1);
		// The surface's depth at the cell's center, where the pre-passes sampled it: its window depth,
		// which is linear in screen space across a triangle, extrapolated there.
		vec2 avboit_center = (vec2(avboit_cell) + 0.5) / avboit_grid / scene_data.screen_pixel_size;
		vec2 avboit_offset = avboit_center - gl_FragCoord.xy;
		float avboit_center_window_depth = gl_FragCoord.z + dFdx(gl_FragCoord.z) * avboit_offset.x + dFdy(gl_FragCoord.z) * avboit_offset.y;
		float avboit_depth = avboit_view_depth(inv_projection_matrix, avboit_center, scene_data.viewport_size, avboit_center_window_depth);
		float avboit_t = avboit_transmittance_front(avboit_cell, avboit_depth, avboit_recorded ? avboit_optical_depth(avboit_alpha) : 0.0);
		vec3 avboit_rgb = (avboit_mode == 2u || avboit_mode == 6u) ? frag_color.rgb : frag_color.rgb * avboit_alpha;
		if (avboit_mode == 4u) {
			avboit_rgb = -avboit_rgb;
		}
		frag_color = vec4(avboit_rgb * avboit_t, avboit_covers ? avboit_alpha : 0.0);
	}
#endif // !NEXTGEO_RESOLVE_COMPUTE

#endif //MODE_SEPARATE_SPECULAR

#ifdef MODE_RR_GUIDES
	// GodotNext: rr_guides (#205). albedo and metallic already include the decals.
	rr_diffuse_albedo_buffer = vec4(albedo * (1.0 - metallic), 1.0);
	rr_specular_albedo_buffer = vec4(rr_specular_albedo, 1.0);
#endif

#endif //MODE_RENDER_DEPTH
#ifdef MOTION_VECTORS
#ifdef MODE_NEXTGEO_GBUFFER_LIGHTING
	motion_vector = vec2(0.0);
#elif defined(MODE_VISIBILITY_RESOLVE)
	if ((resolve_push.flags & NEXTGEO_RESOLVE_FLAG_WRITE_VELOCITY) != 0u) {
		if ((resolve_push.flags & NEXTGEO_RESOLVE_FLAG_RESET_VELOCITY) != 0u) {
			motion_vector = vec2(0.0);
		} else {
			vec2 position_clip = (screen_position.xy / screen_position.w) - scene_data.taa_jitter;
			vec2 prev_position_clip = (prev_screen_position.xy / prev_screen_position.w) - scene_data_block.prev_data.taa_jitter;

			vec2 position_uv = position_clip * vec2(0.5, 0.5);
			vec2 prev_position_uv = prev_position_clip * vec2(0.5, 0.5);

			motion_vector = prev_position_uv - position_uv;
			if (motion_vector.x == -1.0 && motion_vector.y == -1.0) {
				motion_vector.x = -0.9990234375;
			}
		}
	} else {
		motion_vector = vec2(0.0);
	}
#else
	vec2 position_clip = (screen_position.xy / screen_position.w) - scene_data.taa_jitter;
	vec2 prev_position_clip = (prev_screen_position.xy / prev_screen_position.w) - scene_data_block.prev_data.taa_jitter;

	vec2 position_uv = position_clip * vec2(0.5, 0.5);
	vec2 prev_position_uv = prev_position_clip * vec2(0.5, 0.5);

	motion_vector = prev_position_uv - position_uv;
#endif
#endif

// GodotNext: depth_offset (#149, plan §21.4 contract N6). Recompute conservative depth from view-space
// z - max(depth_offset, 0.0); DEPTH_OFFSET == 0.0 preserves gl_FragCoord.z bit-identically.
#ifdef DEPTH_OFFSET_WRITE_FRAG_DEPTH
	if (depth_offset_clamped > 0.0) {
#ifdef MODE_DUAL_PARABOLOID
		float pdo_depth = gl_FragCoord.z - depth_offset_clamped / max(scene_data.z_far, 1e-5);
#else
		vec4 pdo_clip = projection_matrix * vec4(vertex_interp.xy, vertex_interp.z - depth_offset_clamped, 1.0);
		float pdo_depth = (abs(pdo_clip.w) > 1e-20) ? (pdo_clip.z / pdo_clip.w) : 0.0;
#endif
		gl_FragDepth = (pdo_depth > 0.0) ? min(pdo_depth, gl_FragCoord.z) : 0.0;
	} else {
		gl_FragDepth = gl_FragCoord.z;
	}
#endif
}

void main() {
#ifdef MODE_VISIBILITY_RESOLVE
#ifdef NEXTGEO_RESOLVE_COMPUTE
	// GodotNext: nextgeo_shading_bins (#158). This invocation's pixel of its bin's list (the bin is the
	// bucket); a slot past the bin's count shades nothing. The dispatch's width is the one PREFIX folded
	// the bin's count to.
	uint _ng_bin_word = resolve_push.bucket_id * NEXTGEO_SHADING_BIN_STATE_WORDS;
	uint _ng_bin_count = nextgeo_shading_bins.data[_ng_bin_word + NEXTGEO_SHADING_BIN_STATE_COUNT];
	uint _ng_slot = nextgeo_shading_slot(gl_WorkGroupID, nextgeo_shading_dispatch_args(_ng_bin_count).x, gl_LocalInvocationIndex);
	if (_ng_slot >= _ng_bin_count) {
		return;
	}
	ivec2 _ng_px = ivec2(nextgeo_shading_unpack_pixel(nextgeo_tile_list.data[nextgeo_shading_bins.data[_ng_bin_word + NEXTGEO_SHADING_BIN_STATE_OFFSET] + _ng_slot]));
	_ng_fragcoord.xy = vec2(_ng_px) + 0.5;
#else
	ivec2 _ng_px = ivec2(gl_FragCoord.xy);
#endif
	uint _ng_vis_id = texelFetch(nextgeo_visibility_tex, _ng_px, 0).r;
	if (_ng_vis_id == 0xFFFFFFFFu) {
		NEXTGEO_RESOLVE_DISCARD;
	}

	uint _ng_vis_cluster = _ng_vis_id >> 7u;
	uint _ng_tri_idx = _ng_vis_id & 0x7Fu;
	// GodotNext: nextgeo_tessellation (#163) & nextgeo_voxels (#165). Decode reserved 25-bit visibility
	// cluster partition: normal [0..0x017FFFFF], diced patches [0x01800000..0x01BFFFFF], voxels [0x01C00000..0x01FFFFFF].
	bool _ng_is_voxel = nextgeo_vis_is_voxel(_ng_vis_cluster);
	bool _ng_is_patch = nextgeo_vis_is_patch(_ng_vis_cluster);
	vec3 _ng_bary = vec3(1.0, 0.0, 0.0);
	vec3 _ng_dbary_dx = vec3(0.0);
	vec3 _ng_dbary_dy = vec3(0.0);

	if (_ng_is_voxel) {
		uint _ng_brick_idx = nextgeo_vis_voxel_brick_from_id(_ng_vis_id);
		uint _ng_voxel_idx = _ng_vis_id & 0x3Fu;
		uvec4 _ng_brick_entry = nextgeo_visible_voxel_bricks.data[_ng_brick_idx];
		NextGeoInstanceRecord _ng_record = nextgeo_records.data[_ng_brick_entry.x];
		if ((_ng_record.flags & NEXTGEO_RECORD_VALID) == 0u) {
			NEXTGEO_RESOLVE_DISCARD;
		}
		uint _ng_brick_word = _ng_brick_entry.y;
		uint _ng_occ_lo = nextgeo_pages.data[_ng_brick_word + 4u];
		uint _ng_occ_hi = nextgeo_pages.data[_ng_brick_word + 5u];
		if (!nextgeo_voxel_is_occupied(_ng_occ_lo, _ng_occ_hi, _ng_voxel_idx)) {
			NEXTGEO_RESOLVE_DISCARD;
		}
		uint _ng_rank = nextgeo_voxel_rank(_ng_occ_lo, _ng_occ_hi, _ng_voxel_idx);
		uint _ng_vword = _ng_brick_word + NEXTGEO_VOXEL_BRICK_HEADER_WORDS + _ng_rank * NEXTGEO_VOXEL_DATA_WORDS;
		uint _ng_w0 = nextgeo_pages.data[_ng_vword + 0u];
		uint _ng_w1 = nextgeo_pages.data[_ng_vword + 1u];
		uint _ng_surface_id = (_ng_w1 >> 24u) & 0xFFu;
		if (_ng_surface_id >= 32u || (_ng_record.surface_mask & (1u << _ng_surface_id)) == 0u) {
			NEXTGEO_RESOLVE_DISCARD;
		}
		if ((resolve_push.flags & NEXTGEO_RESOLVE_FLAG_SKIP_BUCKET_CHECK) == 0u) {
			uint _ng_bucket_entry = nextgeo_bucket_table.data[_ng_record.bucket_base + _ng_surface_id];
			if ((_ng_bucket_entry & NEXTGEO_BUCKET_ID_MASK) != resolve_push.bucket_id) {
				NEXTGEO_RESOLVE_DISCARD;
			}
		}

		vec3 _ng_origin = vec3(
				uintBitsToFloat(nextgeo_pages.data[_ng_brick_word + 0u]),
				uintBitsToFloat(nextgeo_pages.data[_ng_brick_word + 1u]),
				uintBitsToFloat(nextgeo_pages.data[_ng_brick_word + 2u]));
		float _ng_voxel_size = uintBitsToFloat(nextgeo_pages.data[_ng_brick_word + 3u]);
		float _ng_uv_footprint = uintBitsToFloat(nextgeo_pages.data[_ng_brick_word + 7u]);
		uvec3 _ng_vc = nextgeo_voxel_coord(_ng_voxel_idx);
		vec3 _ng_vox_pos = _ng_origin + (vec3(_ng_vc) + 0.5) * _ng_voxel_size;
		vec3 _ng_vox_nrm = nextgeo_voxel_decode_oct16(_ng_w1 & 0xFFFFu);
		vec3 _ng_vox_tan;
		vec3 _ng_vox_bin;
		nextgeo_voxel_tangent_basis(_ng_vox_nrm, _ng_vox_tan, _ng_vox_bin);
		vec2 _ng_vox_uv = unpackHalf2x16(_ng_w0);

		// Hemisphere-aware 6-neighbor brick self-AO: only neighbors in front of the voxel normal
		// occlude it, keeping flat planes and convex hulls at 1.0 while shading interior crown voxels.
		float _ng_occ_sum = 0.0;
		float _ng_occ_max = 0.0;
		if (_ng_vox_nrm.x > 0.1) {
			_ng_occ_max += _ng_vox_nrm.x;
			if (_ng_vc.x < 3u && nextgeo_voxel_is_occupied(_ng_occ_lo, _ng_occ_hi, _ng_voxel_idx + 1u)) {
				_ng_occ_sum += _ng_vox_nrm.x;
			}
		} else if (_ng_vox_nrm.x < -0.1) {
			_ng_occ_max += -_ng_vox_nrm.x;
			if (_ng_vc.x > 0u && nextgeo_voxel_is_occupied(_ng_occ_lo, _ng_occ_hi, _ng_voxel_idx - 1u)) {
				_ng_occ_sum += -_ng_vox_nrm.x;
			}
		}
		if (_ng_vox_nrm.y > 0.1) {
			_ng_occ_max += _ng_vox_nrm.y;
			if (_ng_vc.y < 3u && nextgeo_voxel_is_occupied(_ng_occ_lo, _ng_occ_hi, _ng_voxel_idx + 4u)) {
				_ng_occ_sum += _ng_vox_nrm.y;
			}
		} else if (_ng_vox_nrm.y < -0.1) {
			_ng_occ_max += -_ng_vox_nrm.y;
			if (_ng_vc.y > 0u && nextgeo_voxel_is_occupied(_ng_occ_lo, _ng_occ_hi, _ng_voxel_idx - 4u)) {
				_ng_occ_sum += -_ng_vox_nrm.y;
			}
		}
		if (_ng_vox_nrm.z > 0.1) {
			_ng_occ_max += _ng_vox_nrm.z;
			if (_ng_vc.z < 3u && nextgeo_voxel_is_occupied(_ng_occ_lo, _ng_occ_hi, _ng_voxel_idx + 16u)) {
				_ng_occ_sum += _ng_vox_nrm.z;
			}
		} else if (_ng_vox_nrm.z < -0.1) {
			_ng_occ_max += -_ng_vox_nrm.z;
			if (_ng_vc.z > 0u && nextgeo_voxel_is_occupied(_ng_occ_lo, _ng_occ_hi, _ng_voxel_idx - 16u)) {
				_ng_occ_sum += -_ng_vox_nrm.z;
			}
		}
		float _ng_hemi_occ = (_ng_occ_max > 1e-4) ? clamp(_ng_occ_sum / _ng_occ_max, 0.0, 1.0) : 0.0;
		_ng_voxel_ao = mix(1.0, 0.55, _ng_hemi_occ);

		_ng_record_index = _ng_brick_entry.x;
		NextGeoInstanceAttributes _ng_attr = nextgeo_instance_attrs.data[_ng_brick_entry.x];
		instance_index_interp = _ng_record.bucket_base >> 5u;
		_ng_instance_id = int(_ng_attr.meta.y);
		_ng_instance_color = ((_ng_record.flags & NEXTGEO_RECORD_HAS_INSTANCE_COLOR) != 0u) ? _ng_attr.color : vec4(1.0);
		_ng_instance_custom = ((_ng_record.flags & NEXTGEO_RECORD_HAS_INSTANCE_CUSTOM) != 0u) ? _ng_attr.custom_data : vec4(0.0);
		_ng_non_uniform_scale = (_ng_record.flags & NEXTGEO_RECORD_NON_UNIFORM_SCALE) != 0u;
		// Coverage was stochastically evaluated during SW splat; skip masked discard and WPO at voxel distance.
		_ng_skip_masked_discard = true;
		_ng_skip_vertex_offset = true;

		mat3x4 _ng_cur_xform = mat3x4(_ng_record.transform[0], _ng_record.transform[1], _ng_record.transform[2]);
		_ng_model_xform = _ng_cur_xform;
		_ng_vertex_id = int(_ng_voxel_idx);
		uv_attrib = _ng_vox_uv;
		uv2_attrib = vec2(0.0);
		color_attrib = vec4(1.0);

#ifdef MOTION_VECTORS
		vec4 _ng_vox_prev_clip = vec4(0.0, 0.0, 0.0, 1.0);
		if ((resolve_push.flags & NEXTGEO_RESOLVE_FLAG_WRITE_VELOCITY) != 0u && (resolve_push.flags & NEXTGEO_RESOLVE_FLAG_RESET_VELOCITY) == 0u) {
			mat3x4 _ng_prev_xform = mat3x4(_ng_record.prev_transform[0], _ng_record.prev_transform[1], _ng_record.prev_transform[2]);
			_NgResolveVertexMatrices _ng_vox_prev_mats = _ng_resolve_vertex_setup(
					instance_index_interp,
					scene_data_block.prev_data,
					_ng_prev_xform
#ifdef USE_DOUBLE_PRECISION
					,
					_ng_record.prev_model_precision.xyz
#endif
			);
			_ng_resolve_vertex_corner(
					_ng_vox_pos,
					_ng_vox_nrm,
					_ng_vox_tan,
					_ng_vox_bin,
					instance_index_interp,
					scene_data_block.prev_data,
					_ng_vox_prev_mats,
					_ng_vox_prev_clip);
		}
#endif
		vec4 _ng_vox_clip = vec4(0.0, 0.0, 0.0, 1.0);
		_NgResolveVertexMatrices _ng_vox_cur_mats = _ng_resolve_vertex_setup(
				instance_index_interp,
				scene_data_block.data,
				_ng_cur_xform
#ifdef USE_DOUBLE_PRECISION
				,
				_ng_record.model_precision.xyz
#endif
		);
		_ng_resolve_vertex_corner(
				_ng_vox_pos,
				_ng_vox_nrm,
				_ng_vox_tan,
				_ng_vox_bin,
				instance_index_interp,
				scene_data_block.data,
				_ng_vox_cur_mats,
				_ng_vox_clip);

		// Populate corner 0 for any shader-generated user varyings (interpolated with bary = (1, 0, 0)).
		uint _ng_corner = 0u;
		{
#CODE : RESOLVE_VERTEX_STORE
		}

		SceneData scene_data = scene_data_block.data;
		float _ng_inv_w = abs(_ng_vox_clip.w) > 1e-6 ? (1.0 / _ng_vox_clip.w) : 1.0;
		// A splat has no triangle winding. Use its transformed surface normal
		// for FRONT_FACING and the same two-sided normal flip as triangles.
		vec3 _ng_vox_to_eye = abs(projection_matrix[2][3]) > 1e-4 ? -vertex_interp : vec3(0.0, 0.0, 1.0);
		_ng_front_facing = dot(_ng_vox_cur_mats.modelview_normal * _ng_vox_nrm, _ng_vox_to_eye) >= 0.0;
		_ng_fragcoord = vec4(NEXTGEO_FRAG_COORD.xy, _ng_vox_clip.z * _ng_inv_w, _ng_inv_w);
		_ng_fragcoord_ddx = vec4(1.0, 0.0, 0.0, 0.0);
		_ng_fragcoord_ddy = vec4(0.0, 1.0, 0.0, 0.0);

		// Analytic derivatives derived from the projected voxel footprint.
		float _ng_z_view = max(-vertex_interp.z, 1e-4);
		vec2 _ng_view_per_px = vec2(
				2.0 * scene_data.screen_pixel_size.x / max(abs(projection_matrix[0][0]), 1e-6),
				2.0 * scene_data.screen_pixel_size.y / max(abs(projection_matrix[1][1]), 1e-6));
		if (abs(projection_matrix[2][3]) > 1e-4) {
			_ng_view_per_px *= _ng_z_view;
		}
		float _ng_voxel_world = max(_ng_voxel_size * max(abs(_ng_record.world_aabb_min.w), 1e-6), 1e-6);
		float _ng_footprint_world = max(_ng_voxel_world, max(_ng_view_per_px.x, _ng_view_per_px.y));
		// Clamp UV derivative so distant multi-leaf voxels sample crisp mid-level atlas mips rather
		// than collapsing to the 1x1 mip where leaf color averages with background padding.
		float _ng_uv_deriv = min(max(_ng_uv_footprint, 1.0 / 256.0) * (_ng_footprint_world / _ng_voxel_world), 0.03125);

		vertex_interp_ddx = vec3(_ng_view_per_px.x, 0.0, 0.0);
		vertex_interp_ddy = vec3(0.0, -_ng_view_per_px.y, 0.0);
		normal_interp_ddx = vec3(0.0);
		normal_interp_ddy = vec3(0.0);
		tangent_interp_ddx = vec3(0.0);
		tangent_interp_ddy = vec3(0.0);
		binormal_interp_ddx = vec3(0.0);
		binormal_interp_ddy = vec3(0.0);
		uv_interp_ddx = vec2(_ng_uv_deriv, 0.0);
		uv_interp_ddy = vec2(0.0, _ng_uv_deriv);
		uv2_interp_ddx = vec2(0.0);
		uv2_interp_ddy = vec2(0.0);
		color_interp_ddx = vec4(0.0);
		color_interp_ddy = vec4(0.0);

		vec3 _ng_view_init = -_ng_safe_normalize(vertex_interp, vec3(0.0, 0.0, -1.0));
		view_ddx = _ng_d_normalize(-vertex_interp, _ng_view_init, -vertex_interp_ddx);
		view_ddy = _ng_d_normalize(-vertex_interp, _ng_view_init, -vertex_interp_ddy);
#ifdef MOTION_VECTORS
		screen_position = _ng_vox_clip;
		prev_screen_position = _ng_vox_prev_clip;
#endif
	} else {
		uint _ng_cluster_slot = _ng_vis_cluster;
		uint _ng_src_tri_idx = _ng_tri_idx;
		NextGeoDicedPatchRecord _ng_patch;
		if (_ng_is_patch) {
			_ng_patch = nextgeo_diced_patches.data[nextgeo_vis_patch_index(_ng_vis_cluster)];
			if (_ng_tri_idx >= (_ng_patch.tri_and_sub >> 16u)) {
				NEXTGEO_RESOLVE_DISCARD;
			}
			_ng_cluster_slot = _ng_patch.cluster_slot;
			_ng_src_tri_idx = _ng_patch.tri_and_sub & 0xFFu;
		} else if (!nextgeo_vis_is_normal(_ng_vis_cluster)) {
			NEXTGEO_RESOLVE_DISCARD;
		}
		uvec2 _ng_entry = nextgeo_visible_clusters.data[_ng_cluster_slot];
		NextGeoInstanceRecord _ng_record = nextgeo_records.data[_ng_entry.x];
		if ((_ng_record.flags & NEXTGEO_RECORD_VALID) == 0u) {
			NEXTGEO_RESOLVE_DISCARD;
		}

		NextGeoMeshRecord _ng_mesh = nextgeo_meshes.data[_ng_record.virtual_mesh];
		if (_ng_mesh.page_count == 0u || _ng_entry.y < _ng_mesh.cluster_offset) {
			NEXTGEO_RESOLVE_DISCARD;
		}
		uint _ng_local_cluster = _ng_entry.y - _ng_mesh.cluster_offset;
		if (_ng_local_cluster >= _ng_mesh.cluster_count) {
			NEXTGEO_RESOLVE_DISCARD;
		}

		uvec4 _ng_desc = nextgeo_cluster_table.data[_ng_mesh.page_table_offset + _ng_local_cluster];
		uint _ng_surface_id = _ng_desc.w & 0xFFFFu;
		if (_ng_surface_id >= 32u || (_ng_record.surface_mask & (1u << _ng_surface_id)) == 0u) {
			NEXTGEO_RESOLVE_DISCARD;
		}

		if ((resolve_push.flags & NEXTGEO_RESOLVE_FLAG_SKIP_BUCKET_CHECK) == 0u) {
			uint _ng_bucket_entry = nextgeo_bucket_table.data[_ng_record.bucket_base + _ng_surface_id];
			if ((_ng_bucket_entry & NEXTGEO_BUCKET_ID_MASK) != resolve_push.bucket_id) {
				NEXTGEO_RESOLVE_DISCARD;
			}
		}

		uint _ng_stride = _ng_desc.z & 0xFFu;
		uint _ng_vert_count = (_ng_desc.z >> 8u) & 0xFFu;
		uint _ng_tri_count = (_ng_desc.z >> 16u) & 0xFFu;
		uint _ng_layout = (_ng_desc.z >> 24u) & 0xFFu;
		if (_ng_src_tri_idx >= _ng_tri_count || _ng_stride < 3u || _ng_vert_count == 0u) {
			NEXTGEO_RESOLVE_DISCARD;
		}
		if (_ng_layout == 0u) {
			if (_ng_stride == 3u) {
				_ng_layout = 0x01u;
			} else if (_ng_stride == 5u) {
				_ng_layout = 0x09u;
			} else if (_ng_stride == 6u) {
				_ng_layout = 0x03u;
			} else if (_ng_stride == 7u) {
				_ng_layout = 0x21u;
			} else if (_ng_stride == 8u) {
				_ng_layout = 0x0Bu;
			} else if (_ng_stride == 10u) {
				_ng_layout = 0x07u;
			} else if (_ng_stride == 12u) {
				_ng_layout = 0x0Fu;
			} else if (_ng_stride == 14u) {
				_ng_layout = 0x1Fu;
			} else if (_ng_stride == 16u) {
				_ng_layout = 0x2Fu;
			} else if (_ng_stride >= 18u) {
				_ng_layout = 0x3Fu;
			}
		}

		_ng_record_index = _ng_entry.x;
		NextGeoInstanceAttributes _ng_attr = nextgeo_instance_attrs.data[_ng_entry.x];
		instance_index_interp = _ng_record.bucket_base >> 5u;
		_ng_instance_id = int(_ng_attr.meta.y);
		_ng_instance_color = ((_ng_record.flags & NEXTGEO_RECORD_HAS_INSTANCE_COLOR) != 0u) ? _ng_attr.color : vec4(1.0);
		_ng_instance_custom = ((_ng_record.flags & NEXTGEO_RECORD_HAS_INSTANCE_CUSTOM) != 0u) ? _ng_attr.custom_data : vec4(0.0);
		_ng_non_uniform_scale = (_ng_record.flags & NEXTGEO_RECORD_NON_UNIFORM_SCALE) != 0u;
		// GodotNext: nextgeo_masked_two_sided (#153), nextgeo_vertex_offset (#164). Past
		// programmable_raster_distance or vertex_offset_disable_distance, clusters were demoted to FIXED;
		// skip masked discards or WPO in resolve so distant surfaces stay consistent with raster.
		_ng_skip_masked_discard = false;
		_ng_skip_vertex_offset = false;
		_ng_voxel_ao = 1.0;
		float _ng_wpo_disable_dist = uintBitsToFloat(_ng_record.page_table_offset);
		if (_ng_record.prev_world_aabb_min.w > 0.0 || _ng_wpo_disable_dist > 0.0) {
			vec3 _ng_cam_pos = vec3(
					scene_data_block.data.inv_view_matrix[0].w,
					scene_data_block.data.inv_view_matrix[1].w,
					scene_data_block.data.inv_view_matrix[2].w);
			vec3 _ng_closest = clamp(_ng_cam_pos, _ng_record.world_aabb_min.xyz, _ng_record.world_aabb_max.xyz);
			float _ng_dist = length(_ng_cam_pos - _ng_closest);
			if (_ng_record.prev_world_aabb_min.w > 0.0 && _ng_dist > _ng_record.prev_world_aabb_min.w) {
				_ng_skip_masked_discard = true;
			}
			if (_ng_wpo_disable_dist > 0.0 && _ng_dist > _ng_wpo_disable_dist) {
				_ng_skip_vertex_offset = true;
			}
		}
		mat3x4 _ng_cur_xform = mat3x4(_ng_record.transform[0], _ng_record.transform[1], _ng_record.transform[2]);
		_ng_model_xform = _ng_cur_xform;
#ifdef MOTION_VECTORS
		mat3x4 _ng_prev_xform = mat3x4(_ng_record.prev_transform[0], _ng_record.prev_transform[1], _ng_record.prev_transform[2]);
		vec4 _ng_prev_clip_c[3];
#endif
		vec4 _ng_clip_c[3];
		vec3 _ng_vtx_c[3];
		vec3 _ng_nrm_c[3];
		vec3 _ng_tan_c[3];
		vec3 _ng_bin_c[3];
		vec2 _ng_uv_c[3];
		vec2 _ng_uv2_c[3];
		vec4 _ng_col_c[3];
		bool _ng_is_skinned = (_ng_record.flags & NEXTGEO_RECORD_SKINNED_PALETTE) != 0u;
		bool _ng_is_wind = !_ng_is_skinned && nextgeo_wind_mesh_active(_ng_record.virtual_mesh);
		uint _ng_cluster_table_idx = _ng_mesh.page_table_offset + _ng_local_cluster;

		vec3 _ng_s_pos[3];
		vec3 _ng_s_nrm[3];
		vec3 _ng_s_tan[3];
		vec3 _ng_s_bin[3];
		vec2 _ng_s_uv[3];
		vec2 _ng_s_uv2[3];
		vec4 _ng_s_col[3];
		uint _ng_s_vidx[3];
		float _ng_s_tan_sign[3];

		// GodotNext: nextgeo_resolve (#323). Vectorize 16-byte aligned corner attribute loads via
		// nextgeo_pages_vec4; keep scalar loads for unaligned bases/strides or uncommon layouts.
		bool _ng_vec4_aligned = ((_ng_desc.x & 3u) == 0u) && ((_ng_stride & 3u) == 0u);
		for (uint _ng_corner = 0u; _ng_corner < 3u; _ng_corner++) {
			uint _ng_idx_byte = _ng_desc.y + _ng_src_tri_idx * 3u + _ng_corner;
			uint _ng_v_idx = (nextgeo_pages.data[_ng_idx_byte >> 2u] >> ((_ng_idx_byte & 3u) * 8u)) & 0xFFu;
			if (_ng_v_idx >= _ng_vert_count) {
				NEXTGEO_RESOLVE_DISCARD;
			}
			_ng_s_vidx[_ng_corner] = _ng_v_idx;
			uint _ng_w = _ng_desc.x + _ng_v_idx * _ng_stride;

			vec3 _ng_c_pos;
			vec3 _ng_c_nrm = vec3(0.0, 0.0, 1.0);
			vec3 _ng_c_tan = vec3(1.0, 0.0, 0.0);
			vec3 _ng_c_bin = vec3(0.0, 1.0, 0.0);
			float _ng_tan_sign = 1.0;
			vec2 _ng_c_uv = vec2(0.0);
			vec2 _ng_c_uv2 = vec2(0.0);
			vec4 _ng_c_col = vec4(1.0);

			if (_ng_vec4_aligned && _ng_layout == 0x0Fu && _ng_stride == 12u) {
				uint _ng_q = _ng_w >> 2u;
				uvec4 _ng_v0 = nextgeo_pages_vec4.data[_ng_q + 0u];
				uvec4 _ng_v1 = nextgeo_pages_vec4.data[_ng_q + 1u];
				uvec4 _ng_v2 = nextgeo_pages_vec4.data[_ng_q + 2u];
				_ng_c_pos = uintBitsToFloat(_ng_v0.xyz);
				_ng_c_nrm = uintBitsToFloat(uvec3(_ng_v0.w, _ng_v1.xy));
				vec4 _ng_tan4 = uintBitsToFloat(uvec4(_ng_v1.zw, _ng_v2.xy));
				_ng_c_tan = _ng_tan4.xyz;
				_ng_tan_sign = _ng_tan4.w;
				_ng_c_bin = _ng_safe_normalize(cross(_ng_c_nrm, _ng_tan4.xyz) * _ng_tan_sign, vec3(0.0, 1.0, 0.0));
				_ng_c_uv = uintBitsToFloat(_ng_v2.zw);
			} else if (_ng_vec4_aligned && _ng_layout == 0x0Bu && _ng_stride == 8u) {
				uint _ng_q = _ng_w >> 2u;
				uvec4 _ng_v0 = nextgeo_pages_vec4.data[_ng_q + 0u];
				uvec4 _ng_v1 = nextgeo_pages_vec4.data[_ng_q + 1u];
				_ng_c_pos = uintBitsToFloat(_ng_v0.xyz);
				_ng_c_nrm = uintBitsToFloat(uvec3(_ng_v0.w, _ng_v1.xy));
				_ng_c_uv = uintBitsToFloat(_ng_v1.zw);
			} else if (_ng_vec4_aligned && _ng_layout == 0x2Fu && _ng_stride == 16u) {
				uint _ng_q = _ng_w >> 2u;
				uvec4 _ng_v0 = nextgeo_pages_vec4.data[_ng_q + 0u];
				uvec4 _ng_v1 = nextgeo_pages_vec4.data[_ng_q + 1u];
				uvec4 _ng_v2 = nextgeo_pages_vec4.data[_ng_q + 2u];
				uvec4 _ng_v3 = nextgeo_pages_vec4.data[_ng_q + 3u];
				_ng_c_pos = uintBitsToFloat(_ng_v0.xyz);
				_ng_c_nrm = uintBitsToFloat(uvec3(_ng_v0.w, _ng_v1.xy));
				vec4 _ng_tan4 = uintBitsToFloat(uvec4(_ng_v1.zw, _ng_v2.xy));
				_ng_c_tan = _ng_tan4.xyz;
				_ng_tan_sign = _ng_tan4.w;
				_ng_c_bin = _ng_safe_normalize(cross(_ng_c_nrm, _ng_tan4.xyz) * _ng_tan_sign, vec3(0.0, 1.0, 0.0));
				_ng_c_uv = uintBitsToFloat(_ng_v2.zw);
				_ng_c_col = uintBitsToFloat(_ng_v3);
			} else {
				_ng_c_pos = vec3(
						uintBitsToFloat(nextgeo_pages.data[_ng_w + 0u]),
						uintBitsToFloat(nextgeo_pages.data[_ng_w + 1u]),
						uintBitsToFloat(nextgeo_pages.data[_ng_w + 2u]));
				_ng_w += 3u;

				if ((_ng_layout & 0x02u) != 0u) {
					_ng_c_nrm = vec3(
							uintBitsToFloat(nextgeo_pages.data[_ng_w + 0u]),
							uintBitsToFloat(nextgeo_pages.data[_ng_w + 1u]),
							uintBitsToFloat(nextgeo_pages.data[_ng_w + 2u]));
					_ng_w += 3u;
				}

				if ((_ng_layout & 0x04u) != 0u) {
					vec4 _ng_tan4 = vec4(
							uintBitsToFloat(nextgeo_pages.data[_ng_w + 0u]),
							uintBitsToFloat(nextgeo_pages.data[_ng_w + 1u]),
							uintBitsToFloat(nextgeo_pages.data[_ng_w + 2u]),
							uintBitsToFloat(nextgeo_pages.data[_ng_w + 3u]));
					_ng_w += 4u;
					_ng_c_tan = _ng_tan4.xyz;
					_ng_tan_sign = _ng_tan4.w;
					_ng_c_bin = _ng_safe_normalize(cross(_ng_c_nrm, _ng_tan4.xyz) * _ng_tan_sign, vec3(0.0, 1.0, 0.0));
				}

				if ((_ng_layout & 0x08u) != 0u) {
					_ng_c_uv = vec2(
							uintBitsToFloat(nextgeo_pages.data[_ng_w + 0u]),
							uintBitsToFloat(nextgeo_pages.data[_ng_w + 1u]));
					_ng_w += 2u;
				}

				if ((_ng_layout & 0x10u) != 0u) {
					_ng_c_uv2 = vec2(
							uintBitsToFloat(nextgeo_pages.data[_ng_w + 0u]),
							uintBitsToFloat(nextgeo_pages.data[_ng_w + 1u]));
					_ng_w += 2u;
				}

				if ((_ng_layout & 0x20u) != 0u) {
					_ng_c_col = vec4(
							uintBitsToFloat(nextgeo_pages.data[_ng_w + 0u]),
							uintBitsToFloat(nextgeo_pages.data[_ng_w + 1u]),
							uintBitsToFloat(nextgeo_pages.data[_ng_w + 2u]),
							uintBitsToFloat(nextgeo_pages.data[_ng_w + 3u]));
					_ng_w += 4u;
				}
			}

			_ng_s_pos[_ng_corner] = _ng_c_pos;
			_ng_s_nrm[_ng_corner] = _ng_c_nrm;
			_ng_s_tan[_ng_corner] = _ng_c_tan;
			_ng_s_bin[_ng_corner] = _ng_c_bin;
			_ng_s_uv[_ng_corner] = _ng_c_uv;
			_ng_s_uv2[_ng_corner] = _ng_c_uv2;
			_ng_s_col[_ng_corner] = _ng_c_col;
			_ng_s_tan_sign[_ng_corner] = _ng_tan_sign;
		}

		NextGeoTessVertexCoord _ng_mcoords[3];
		uint _ng_n_in = 1u;
		if (_ng_is_patch) {
			uint _ng_f0 = _ng_patch.packed_factors & 0xFFu;
			uint _ng_f1 = (_ng_patch.packed_factors >> 8u) & 0xFFu;
			uint _ng_f2 = (_ng_patch.packed_factors >> 16u) & 0xFFu;
			_ng_n_in = nextgeo_tess_interior_factor(_ng_f0, _ng_f1, _ng_f2);
			nextgeo_tess_micro_tri_coords(_ng_f0, _ng_f1, _ng_f2, _ng_patch.micro_tri_base + _ng_tri_idx, _ng_mcoords[0], _ng_mcoords[1], _ng_mcoords[2]);
		}

		// GodotNext: nextgeo_resolve (#323). Build instance/view matrices once per pixel before the 3-corner loop.
		_NgResolveVertexMatrices _ng_cur_mats = _ng_resolve_vertex_setup(
				instance_index_interp,
				scene_data_block.data,
				_ng_cur_xform
#ifdef USE_DOUBLE_PRECISION
				,
				_ng_record.model_precision.xyz
#endif
		);
#ifdef MOTION_VECTORS
		bool _ng_write_vel = (resolve_push.flags & NEXTGEO_RESOLVE_FLAG_WRITE_VELOCITY) != 0u && (resolve_push.flags & NEXTGEO_RESOLVE_FLAG_RESET_VELOCITY) == 0u;
		_NgResolveVertexMatrices _ng_prev_mats;
		if (_ng_write_vel) {
			_ng_prev_mats = _ng_resolve_vertex_setup(
					instance_index_interp,
					scene_data_block.prev_data,
					_ng_prev_xform
#ifdef USE_DOUBLE_PRECISION
					,
					_ng_record.prev_model_precision.xyz
#endif
			);
		}
#endif

		for (uint _ng_corner = 0u; _ng_corner < 3u; _ng_corner++) {
			vec3 _ng_c_pos = _ng_s_pos[_ng_corner];
			vec3 _ng_c_prev_pos = _ng_c_pos;
			vec3 _ng_c_nrm = _ng_s_nrm[_ng_corner];
			vec3 _ng_c_tan = _ng_s_tan[_ng_corner];
			vec3 _ng_c_bin = _ng_s_bin[_ng_corner];
			vec2 _ng_c_uv = _ng_s_uv[_ng_corner];
			vec2 _ng_c_uv2 = _ng_s_uv2[_ng_corner];
			vec4 _ng_c_col = _ng_s_col[_ng_corner];
			uint _ng_v_idx = _ng_s_vidx[_ng_corner];
			float _ng_tan_sign = _ng_s_tan_sign[_ng_corner];

			if (_ng_is_patch) {
				vec3 _ng_p_ddx;
				vec3 _ng_p_ddy;
				vec3 _ng_n_ddx;
				vec3 _ng_n_ddy;
				vec2 _ng_u_ddx;
				vec2 _ng_u_ddy;
				vec2 _ng_u2_ddx;
				vec2 _ng_u2_ddy;
				vec4 _ng_c_ddx;
				vec4 _ng_c_ddy;
				nextgeo_tess_eval_vertex_attribs(
						_ng_s_pos, _ng_s_nrm, _ng_s_tan, _ng_s_bin, _ng_s_uv, _ng_s_uv2, _ng_s_col,
						_ng_mcoords[_ng_corner], _ng_n_in,
						_ng_c_pos, _ng_c_nrm, _ng_c_tan, _ng_c_bin, _ng_c_uv, _ng_c_uv2, _ng_c_col,
						_ng_p_ddx, _ng_p_ddy, _ng_n_ddx, _ng_n_ddy, _ng_u_ddx, _ng_u_ddy, _ng_u2_ddx, _ng_u2_ddy, _ng_c_ddx, _ng_c_ddy);
				_ng_c_nrm = _ng_safe_normalize(_ng_c_nrm, vec3(0.0, 0.0, 1.0));
				_ng_c_tan = _ng_safe_normalize(_ng_c_tan, vec3(1.0, 0.0, 0.0));
				_ng_c_bin = _ng_safe_normalize(_ng_c_bin, vec3(0.0, 1.0, 0.0));
				_ng_c_prev_pos = _ng_c_pos;
				if (_ng_patch.disp_magnitude > 0.0) {
					float _ng_disp_val = _ng_eval_displacement(
							_ng_c_pos, _ng_c_nrm, _ng_c_uv, _ng_c_uv2, _ng_c_col, vec4(0.0),
							_ng_p_ddx, _ng_p_ddy, _ng_n_ddx, _ng_n_ddy, _ng_u_ddx, _ng_u_ddy, _ng_u2_ddx, _ng_u2_ddy, _ng_c_ddx, _ng_c_ddy,
							scene_data_block.data);
					if (!isnan(_ng_disp_val) && !isinf(_ng_disp_val)) {
						_ng_c_pos += _ng_c_nrm * ((_ng_disp_val - _ng_patch.disp_center) * _ng_patch.disp_magnitude);
					}
#ifdef MOTION_VECTORS
					float _ng_prev_disp_val = _ng_eval_displacement(
							_ng_c_prev_pos, _ng_c_nrm, _ng_c_uv, _ng_c_uv2, _ng_c_col, vec4(0.0),
							_ng_p_ddx, _ng_p_ddy, _ng_n_ddx, _ng_n_ddy, _ng_u_ddx, _ng_u_ddy, _ng_u2_ddx, _ng_u2_ddy, _ng_c_ddx, _ng_c_ddy,
							scene_data_block.prev_data);
					if (!isnan(_ng_prev_disp_val) && !isinf(_ng_prev_disp_val)) {
						_ng_c_prev_pos += _ng_c_nrm * ((_ng_prev_disp_val - _ng_patch.disp_center) * _ng_patch.disp_magnitude);
					}
#endif
				}
				_ng_v_idx = _ng_mcoords[_ng_corner].kind < 3u ? _ng_s_vidx[_ng_mcoords[_ng_corner].kind] : _ng_s_vidx[0];
			}

			_ng_vertex_id = int(_ng_v_idx);
			uv_attrib = _ng_c_uv;
			uv2_attrib = _ng_c_uv2;
			color_attrib = _ng_c_col;

#ifdef MOTION_VECTORS
			if (_ng_write_vel) {
				vec3 _ng_p_pos = _ng_c_prev_pos;
				vec3 _ng_p_nrm = _ng_c_nrm;
				vec3 _ng_p_tan = _ng_c_tan;
				vec3 _ng_p_bin = _ng_c_bin;
				if (_ng_is_skinned && !_ng_is_patch) {
					nextgeo_skin_vertex(_ng_p_pos, _ng_p_nrm, _ng_p_tan, _ng_entry.x, _ng_cluster_table_idx, _ng_v_idx, _ng_vert_count, true);
					if ((_ng_layout & 0x04u) != 0u) {
						_ng_p_bin = _ng_safe_normalize(cross(_ng_p_nrm, _ng_p_tan) * _ng_tan_sign, vec3(0.0, 1.0, 0.0));
					}
				} else if (_ng_is_wind && !_ng_is_patch) {
					nextgeo_wind_vertex(_ng_p_pos, _ng_p_nrm, _ng_p_tan, _ng_record.virtual_mesh, _ng_record.prev_transform, _ng_cluster_table_idx, _ng_v_idx, _ng_vert_count, true);
					if ((_ng_layout & 0x04u) != 0u) {
						_ng_p_bin = _ng_safe_normalize(cross(_ng_p_nrm, _ng_p_tan) * _ng_tan_sign, vec3(0.0, 1.0, 0.0));
					}
				}
				if ((_ng_record.flags & NEXTGEO_RECORD_HAS_SPLINE) != 0u && !_ng_is_patch) {
					spline_deform_vertex_full(nextgeo_spline_deforms.data[_ng_record.flags >> NEXTGEO_RECORD_SPLINE_INDEX_SHIFT].previous, _ng_p_pos, _ng_p_nrm, _ng_p_tan, _ng_p_bin);
				}
				_ng_resolve_vertex_corner(
						_ng_p_pos,
						_ng_p_nrm,
						_ng_p_tan,
						_ng_p_bin,
						instance_index_interp,
						scene_data_block.prev_data,
						_ng_prev_mats,
						_ng_prev_clip_c[_ng_corner]);
			} else {
				_ng_prev_clip_c[_ng_corner] = vec4(0.0, 0.0, 0.0, 1.0);
			}
#endif

			if (_ng_is_skinned && !_ng_is_patch) {
				nextgeo_skin_vertex(_ng_c_pos, _ng_c_nrm, _ng_c_tan, _ng_entry.x, _ng_cluster_table_idx, _ng_v_idx, _ng_vert_count, false);
				if ((_ng_layout & 0x04u) != 0u) {
					_ng_c_bin = _ng_safe_normalize(cross(_ng_c_nrm, _ng_c_tan) * _ng_tan_sign, vec3(0.0, 1.0, 0.0));
				}
			} else if (_ng_is_wind && !_ng_is_patch) {
				nextgeo_wind_vertex(_ng_c_pos, _ng_c_nrm, _ng_c_tan, _ng_record.virtual_mesh, _ng_record.transform, _ng_cluster_table_idx, _ng_v_idx, _ng_vert_count, false);
				if ((_ng_layout & 0x04u) != 0u) {
					_ng_c_bin = _ng_safe_normalize(cross(_ng_c_nrm, _ng_c_tan) * _ng_tan_sign, vec3(0.0, 1.0, 0.0));
				}
			}
			if ((_ng_record.flags & NEXTGEO_RECORD_HAS_SPLINE) != 0u && !_ng_is_patch) {
				spline_deform_vertex_full(nextgeo_spline_deforms.data[_ng_record.flags >> NEXTGEO_RECORD_SPLINE_INDEX_SHIFT].current, _ng_c_pos, _ng_c_nrm, _ng_c_tan, _ng_c_bin);
			}
			_ng_resolve_vertex_corner(
					_ng_c_pos,
					_ng_c_nrm,
					_ng_c_tan,
					_ng_c_bin,
					instance_index_interp,
					scene_data_block.data,
					_ng_cur_mats,
					_ng_clip_c[_ng_corner]);

			_ng_vtx_c[_ng_corner] = vertex_interp;
			_ng_nrm_c[_ng_corner] = normal_interp;
			_ng_tan_c[_ng_corner] = tangent_interp;
			_ng_bin_c[_ng_corner] = binormal_interp;
			_ng_uv_c[_ng_corner] = uv_interp;
			_ng_uv2_c[_ng_corner] = uv2_interp;
			_ng_col_c[_ng_corner] = color_interp;
			{
#CODE : RESOLVE_VERTEX_STORE
			}
		}

		// GodotNext: nextgeo_masked_two_sided (#153). Homogeneous 2D clip-space barycentrics and
		// screen-space winding matching raster_material_inc.glsl so near-plane-clipped triangles
		// (with corner w <= 0) never divide by corner w or flip _ng_front_facing.
		mat3 _ng_m = mat3(_ng_clip_c[0].xyw, _ng_clip_c[1].xyw, _ng_clip_c[2].xyw);
		vec3 _ng_u0 = cross(_ng_m[1], _ng_m[2]);
		vec3 _ng_u1 = cross(_ng_m[2], _ng_m[0]);
		vec3 _ng_u2 = cross(_ng_m[0], _ng_m[1]);
		float _ng_det = dot(_ng_m[0], _ng_u0);
		_ng_front_facing = (_ng_det > 0.0);

		float _ng_inv_det = abs(_ng_det) > 1e-20 ? (1.0 / _ng_det) : 0.0;
		vec2 _ng_pixel_size = scene_data_block.data.screen_pixel_size;
		vec3 _ng_p = vec3(NEXTGEO_FRAG_COORD.xy * _ng_pixel_size * 2.0 - 1.0, 1.0);
		vec3 _ng_q = vec3(dot(_ng_u0, _ng_p), dot(_ng_u1, _ng_p), dot(_ng_u2, _ng_p)) * _ng_inv_det;
		float _ng_inv_w_sum = _ng_q.x + _ng_q.y + _ng_q.z;
		float _ng_w_interp = abs(_ng_inv_w_sum) > 1e-20 ? (1.0 / _ng_inv_w_sum) : 1.0;
		_ng_bary = abs(_ng_inv_w_sum) > 1e-20 ? (_ng_q * _ng_w_interp) : vec3(1.0, 0.0, 0.0);

		vec3 _ng_dq_dx = vec3(_ng_u0.x, _ng_u1.x, _ng_u2.x) * (_ng_inv_det * 2.0 * _ng_pixel_size.x);
		vec3 _ng_dq_dy = vec3(_ng_u0.y, _ng_u1.y, _ng_u2.y) * (_ng_inv_det * 2.0 * _ng_pixel_size.y);
		_ng_dbary_dx = (_ng_dq_dx - _ng_bary * (_ng_dq_dx.x + _ng_dq_dx.y + _ng_dq_dx.z)) * _ng_w_interp;
		_ng_dbary_dy = (_ng_dq_dy - _ng_bary * (_ng_dq_dy.x + _ng_dq_dy.y + _ng_dq_dy.z)) * _ng_w_interp;

		vec3 _ng_z_c = vec3(_ng_clip_c[0].z, _ng_clip_c[1].z, _ng_clip_c[2].z);
		_ng_fragcoord = vec4(NEXTGEO_FRAG_COORD.xy, dot(_ng_q, _ng_z_c), _ng_inv_w_sum);
		_ng_fragcoord_ddx = vec4(1.0, 0.0, dot(_ng_dq_dx, _ng_z_c), _ng_dq_dx.x + _ng_dq_dx.y + _ng_dq_dx.z);
		_ng_fragcoord_ddy = vec4(0.0, 1.0, dot(_ng_dq_dy, _ng_z_c), _ng_dq_dy.x + _ng_dq_dy.y + _ng_dq_dy.z);

		vertex_interp = _ng_vtx_c[0] * _ng_bary.x + _ng_vtx_c[1] * _ng_bary.y + _ng_vtx_c[2] * _ng_bary.z;
		vertex_interp_ddx = _ng_vtx_c[0] * _ng_dbary_dx.x + _ng_vtx_c[1] * _ng_dbary_dx.y + _ng_vtx_c[2] * _ng_dbary_dx.z;
		vertex_interp_ddy = _ng_vtx_c[0] * _ng_dbary_dy.x + _ng_vtx_c[1] * _ng_dbary_dy.y + _ng_vtx_c[2] * _ng_dbary_dy.z;

		normal_interp = _ng_nrm_c[0] * _ng_bary.x + _ng_nrm_c[1] * _ng_bary.y + _ng_nrm_c[2] * _ng_bary.z;
		normal_interp_ddx = _ng_nrm_c[0] * _ng_dbary_dx.x + _ng_nrm_c[1] * _ng_dbary_dx.y + _ng_nrm_c[2] * _ng_dbary_dx.z;
		normal_interp_ddy = _ng_nrm_c[0] * _ng_dbary_dy.x + _ng_nrm_c[1] * _ng_dbary_dy.y + _ng_nrm_c[2] * _ng_dbary_dy.z;

		tangent_interp = _ng_tan_c[0] * _ng_bary.x + _ng_tan_c[1] * _ng_bary.y + _ng_tan_c[2] * _ng_bary.z;
		tangent_interp_ddx = _ng_tan_c[0] * _ng_dbary_dx.x + _ng_tan_c[1] * _ng_dbary_dx.y + _ng_tan_c[2] * _ng_dbary_dx.z;
		tangent_interp_ddy = _ng_tan_c[0] * _ng_dbary_dy.x + _ng_tan_c[1] * _ng_dbary_dy.y + _ng_tan_c[2] * _ng_dbary_dy.z;

		binormal_interp = _ng_bin_c[0] * _ng_bary.x + _ng_bin_c[1] * _ng_bary.y + _ng_bin_c[2] * _ng_bary.z;
		binormal_interp_ddx = _ng_bin_c[0] * _ng_dbary_dx.x + _ng_bin_c[1] * _ng_dbary_dx.y + _ng_bin_c[2] * _ng_dbary_dx.z;
		binormal_interp_ddy = _ng_bin_c[0] * _ng_dbary_dy.x + _ng_bin_c[1] * _ng_dbary_dy.y + _ng_bin_c[2] * _ng_dbary_dy.z;

		uv_interp = _ng_uv_c[0] * _ng_bary.x + _ng_uv_c[1] * _ng_bary.y + _ng_uv_c[2] * _ng_bary.z;
		uv_interp_ddx = _ng_uv_c[0] * _ng_dbary_dx.x + _ng_uv_c[1] * _ng_dbary_dx.y + _ng_uv_c[2] * _ng_dbary_dx.z;
		uv_interp_ddy = _ng_uv_c[0] * _ng_dbary_dy.x + _ng_uv_c[1] * _ng_dbary_dy.y + _ng_uv_c[2] * _ng_dbary_dy.z;

		uv2_interp = _ng_uv2_c[0] * _ng_bary.x + _ng_uv2_c[1] * _ng_bary.y + _ng_uv2_c[2] * _ng_bary.z;
		uv2_interp_ddx = _ng_uv2_c[0] * _ng_dbary_dx.x + _ng_uv2_c[1] * _ng_dbary_dx.y + _ng_uv2_c[2] * _ng_dbary_dx.z;
		uv2_interp_ddy = _ng_uv2_c[0] * _ng_dbary_dy.x + _ng_uv2_c[1] * _ng_dbary_dy.y + _ng_uv2_c[2] * _ng_dbary_dy.z;

		color_interp = _ng_col_c[0] * _ng_bary.x + _ng_col_c[1] * _ng_bary.y + _ng_col_c[2] * _ng_bary.z;
		color_interp_ddx = _ng_col_c[0] * _ng_dbary_dx.x + _ng_col_c[1] * _ng_dbary_dx.y + _ng_col_c[2] * _ng_dbary_dx.z;
		color_interp_ddy = _ng_col_c[0] * _ng_dbary_dy.x + _ng_col_c[1] * _ng_dbary_dy.y + _ng_col_c[2] * _ng_dbary_dy.z;

		vec3 _ng_view_init = -_ng_safe_normalize(vertex_interp, vec3(0.0, 0.0, -1.0));
		view_ddx = _ng_d_normalize(-vertex_interp, _ng_view_init, -vertex_interp_ddx);
		view_ddy = _ng_d_normalize(-vertex_interp, _ng_view_init, -vertex_interp_ddy);

#ifdef MOTION_VECTORS
		screen_position = _ng_clip_c[0] * _ng_bary.x + _ng_clip_c[1] * _ng_bary.y + _ng_clip_c[2] * _ng_bary.z;
		prev_screen_position = _ng_prev_clip_c[0] * _ng_bary.x + _ng_prev_clip_c[1] * _ng_bary.y + _ng_prev_clip_c[2] * _ng_bary.z;
#endif
	}

	{
#CODE : RESOLVE_INTERPOLATE
	}
#elif defined(MODE_NEXTGEO_GBUFFER_LIGHTING)
	// GodotNext: nextgeo_gbuffer_resolve (#322, plan v3.9.27 §5 D7, §7.4).
	// Single material-free Stage B lighting pass over all G-buffer-eligible NextGeo pixels:
	// zero visibility decode, zero vertex()/fragment() rerun.
#ifdef NEXTGEO_RESOLVE_COMPUTE
	if (gl_GlobalInvocationID.x >= gbuffer_lighting_push.region_w || gl_GlobalInvocationID.y >= gbuffer_lighting_push.region_h) {
		return;
	}
	ivec2 _ng_px = ivec2(gbuffer_lighting_push.region_x + gl_GlobalInvocationID.x, gbuffer_lighting_push.region_y + gl_GlobalInvocationID.y);
	_ng_fragcoord.xy = vec2(_ng_px) + 0.5;
#else
	ivec2 _ng_px = ivec2(gl_FragCoord.xy);
#endif
	uint _ng_bkt = texelFetch(nextgeo_gbuffer_bucket_tex, _ng_px, 0).r;
	if (_ng_bkt >= gbuffer_lighting_push.bucket_count || nextgeo_gbuffer_bucket_eligible.data[_ng_bkt] == 0u) {
		NEXTGEO_RESOLVE_DISCARD;
	}
	uvec4 _ng_gb1 = texelFetch(nextgeo_gbuffer_1_tex, _ng_px, 0);
	nextgeo_gbuffer_unpack_w(_ng_gb1.w, _ng_gbuffer_metallic, _ng_gbuffer_specular, _ng_gbuffer_ao, _ng_gbuffer_flags);
	if ((_ng_gbuffer_flags & NEXTGEO_GBUFFER_FLAG_VALID) == 0u) {
		NEXTGEO_RESOLVE_DISCARD;
	}
	vec4 _ng_gb0 = texelFetch(nextgeo_gbuffer_0_tex, _ng_px, 0);
	_ng_gbuffer_albedo = _ng_gb0.rgb;
	_ng_gbuffer_roughness = _ng_gb0.a;
	_ng_gbuffer_normal = nextgeo_gbuffer_unpack_oct16(_ng_gb1.x);
	nextgeo_gbuffer_unpack_oct12_ao_la(_ng_gb1.y, _ng_gbuffer_geo_normal, _ng_gbuffer_ao_light_affect);
	_ng_gbuffer_emission = nextgeo_gbuffer_unpack_rgb9e5(_ng_gb1.z);
	_ng_gbuffer_diffuse_burley = (_ng_gbuffer_flags & NEXTGEO_GBUFFER_FLAG_DIFFUSE_BURLEY) != 0u;

	uint _ng_rec_idx = texelFetch(nextgeo_gbuffer_instance_id_tex, _ng_px, 0).r;
	instance_index_interp = nextgeo_records.data[_ng_rec_idx].bucket_base >> 5u;

	SceneData scene_data = scene_data_block.data;
	float _ng_depth = texelFetch(nextgeo_gbuffer_depth, _ng_px, 0).r;
	vec2 _ng_ndc = (vec2(_ng_px) + 0.5) * scene_data.screen_pixel_size * 2.0 - 1.0;
	mat4 _ng_inv_proj = inv_projection_matrix;
	vec4 _ng_vp = _ng_inv_proj * vec4(_ng_ndc, _ng_depth, 1.0);
	vertex_interp = _ng_vp.xyz / _ng_vp.w;

	// Analytic tangent-plane ray derivatives (exact for flat faces, works identically in compute & fragment,
	// avoids screen-space finite-difference spikes across depth discontinuities and infinite-far w == 0).
	vec2 _ng_ndc_step = scene_data.screen_pixel_size * 2.0;
	{
		vec2 _ng_ndc_x = _ng_ndc + vec2(_ng_ndc_step.x, 0.0);
		vec4 _ng_ox = _ng_inv_proj * vec4(_ng_ndc_x, 1.0, 1.0);
		vec4 _ng_fx = _ng_inv_proj * vec4(_ng_ndc_x, 0.5, 1.0);
		vec3 _ng_p0x = _ng_ox.xyz / _ng_ox.w;
		vec3 _ng_rx = (_ng_fx.xyz / _ng_fx.w) - _ng_p0x;
		float _ng_dx_denom = dot(_ng_rx, _ng_gbuffer_geo_normal);
		if (abs(_ng_dx_denom) > 1e-4) {
			vertex_interp_ddx = (_ng_p0x + _ng_rx * (dot(vertex_interp - _ng_p0x, _ng_gbuffer_geo_normal) / _ng_dx_denom)) - vertex_interp;
		} else {
			vec4 _ng_cx = _ng_inv_proj * vec4(_ng_ndc_x, _ng_depth, 1.0);
			vertex_interp_ddx = (_ng_cx.xyz / _ng_cx.w) - vertex_interp;
		}
	}
	{
		vec2 _ng_ndc_y = _ng_ndc + vec2(0.0, _ng_ndc_step.y);
		vec4 _ng_oy = _ng_inv_proj * vec4(_ng_ndc_y, 1.0, 1.0);
		vec4 _ng_fy = _ng_inv_proj * vec4(_ng_ndc_y, 0.5, 1.0);
		vec3 _ng_p0y = _ng_oy.xyz / _ng_oy.w;
		vec3 _ng_ry = (_ng_fy.xyz / _ng_fy.w) - _ng_p0y;
		float _ng_dy_denom = dot(_ng_ry, _ng_gbuffer_geo_normal);
		if (abs(_ng_dy_denom) > 1e-4) {
			vertex_interp_ddy = (_ng_p0y + _ng_ry * (dot(vertex_interp - _ng_p0y, _ng_gbuffer_geo_normal) / _ng_dy_denom)) - vertex_interp;
		} else {
			vec4 _ng_cy = _ng_inv_proj * vec4(_ng_ndc_y, _ng_depth, 1.0);
			vertex_interp_ddy = (_ng_cy.xyz / _ng_cy.w) - vertex_interp;
		}
	}
	vec3 _ng_view_init = -_ng_safe_normalize(vertex_interp, vec3(0.0, 0.0, -1.0));
	view_ddx = _ng_d_normalize(-vertex_interp, _ng_view_init, -vertex_interp_ddx);
	view_ddy = _ng_d_normalize(-vertex_interp, _ng_view_init, -vertex_interp_ddy);
	geo_normal_ddx = vec3(0.0);
	geo_normal_ddy = vec3(0.0);
#endif // MODE_VISIBILITY_RESOLVE / MODE_NEXTGEO_GBUFFER_LIGHTING

#ifdef UBERSHADER
	bool front_facing = gl_FrontFacing;
	if (uc_cull_mode() == POLYGON_CULL_BACK && !front_facing) {
		discard;
	} else if (uc_cull_mode() == POLYGON_CULL_FRONT && front_facing) {
		discard;
	}
#endif
#ifdef MODE_DUAL_PARABOLOID

	if (dp_clip > 0.0) {
		discard;
	}
#endif

	fragment_shader(scene_data_block.data);
#ifdef NEXTGEO_RESOLVE_COMPUTE
	nextgeo_resolve_compute_store(_ng_px); // GodotNext: nextgeo_shading_bins (#158)
#endif
}

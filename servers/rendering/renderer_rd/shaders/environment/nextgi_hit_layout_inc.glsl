/**************************************************************************/
/*  nextgi_hit_layout_inc.glsl                                            */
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

// GodotNext: nextgi_hit_groups (#130). Not a standalone shader.
//
// The one layout every stage of the NextGI hit pipeline declares: the base library's ray generation, miss
// and fallback closest-hit stages and every material's closest-hit and any-hit stages. Pipeline libraries
// are linked only when their layouts are identical (#179), so every stage declares every binding here,
// also the ones it does not read. Set 2, the material parameter table, is declared by each stage with its
// own block (the descriptor layout is the same).

#ifndef NEXTGI_HIT_LAYOUT_INC_GLSL
#define NEXTGI_HIT_LAYOUT_INC_GLSL

#extension GL_EXT_ray_tracing : require
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_samplerless_texture_functions : require

#include "nextgi_hit_lighting_common_inc.glsl"
#include "nextgi_records_inc.glsl"
#include "nextgi_world_cache_common_inc.glsl"

// GodotNext: nextgi_world_cache (#294, #286). Bit 1 of NextGIHitSurface.flags: when bit 0 (attribute stream)
// is clear (e.g. Simplified Material mode), attribute_chunk holds packed RGBA8 linear albedo + opacity,
// attribute_offset holds packed R11G11B10F emission, bits 8..15 hold roughness (unorm8), and bits 16..23
// hold metallic (unorm8) and bits 24..31 the specular (in steps of 1/254), giving the simplified hit shader surface colour without compiling material groups.
#define NEXTGI_HIT_SURFACE_HAS_STREAM 1u
#define NEXTGI_HIT_SURFACE_SIMPLIFIED_COLOR 2u

// NextGIHitMaterials' records (next_gi_hit_materials.cpp), std430.
// One per NextGISurfaceRecord, at the same index: where the geometry's attribute stream is and which
// material shades it.
struct NextGIHitSurface {
	uint attribute_chunk;
	uint attribute_offset; // Bytes in the chunk (or R11G11B10F emission when NEXTGI_HIT_SURFACE_SIMPLIFIED_COLOR).
	uint material_id; // Index into hit_materials, or 0xFFFFFFFF. Not "material": the hit template defines that name.
	uint flags; // Bit 0: attribute stream; bit 1: simplified surface colour (bits 8..15 roughness, 16..23 metallic, 24..31 specular).
};

// One per material: its parameter buffer's slot in the set 2 table and its textures' slots.
struct NextGIHitMaterial {
	uint params_slot;
	uint texture_base; // First entry in hit_texture_slots.
	uint texture_count;
	uint shader_slot; // The material shader's hit group record names this slot.
};

layout(set = 0, binding = 0) uniform accelerationStructureEXT hit_tlas;

layout(set = 0, binding = 1, std430) restrict readonly buffer HitInstanceRecords {
	NextGIInstanceRecord data[];
}
hit_records;

layout(set = 0, binding = 2, std430) restrict readonly buffer HitSurfaceRecords {
	NextGISurfaceRecord data[];
}
hit_surface_records;

layout(set = 0, binding = 3, std430) restrict readonly buffer HitSurfaces {
	NextGIHitSurface data[];
}
hit_surfaces;

layout(set = 0, binding = 4, std430) restrict readonly buffer HitMaterials {
	NextGIHitMaterial data[];
}
hit_materials;

layout(set = 0, binding = 5, std430) restrict readonly buffer HitTextureSlots {
	uint data[];
}
hit_texture_slots;

layout(set = 0, binding = 6, std430) restrict readonly buffer HitChunk0 {
	uint data[];
}
hit_chunk0;

layout(set = 0, binding = 7, std430) restrict readonly buffer HitChunk1 {
	uint data[];
}
hit_chunk1;

layout(set = 0, binding = 8, std430) restrict readonly buffer HitChunk2 {
	uint data[];
}
hit_chunk2;

layout(set = 0, binding = 9, std430) restrict readonly buffer HitChunk3 {
	uint data[];
}
hit_chunk3;

layout(set = 0, binding = 10, std430) restrict readonly buffer GlobalShaderUniformData {
	vec4 data[];
}
global_shader_uniforms;

#define SAMPLERS_BINDING_FIRST_INDEX 11
#include "../samplers_inc.glsl"

// The check (nextgi_hit_base.glsl's ray generation stage): the SRC material atlas, its cards, the jobs and
// the counters.
layout(set = 0, binding = 23) uniform texture2D hit_check_albedo;
layout(set = 0, binding = 24) uniform texture2D hit_check_normal;
layout(set = 0, binding = 25) uniform texture2D hit_check_orm;
layout(set = 0, binding = 26) uniform texture2D hit_check_depth;

layout(set = 0, binding = 27, std430) restrict readonly buffer HitCheckCards {
	NextGICard data[];
}
hit_check_cards;

layout(set = 0, binding = 28, std430) restrict readonly buffer HitCheckJobs {
	uvec4 data[];
}
hit_check_jobs;

layout(set = 0, binding = 29, std430) restrict buffer HitCheckCounters {
	uint data[];
}
hit_check_counters;

// GodotNext: path_tracer (#167). The path tracer's ray generation stage (path_tracer_hit.glsl): the view's history,
// its params (PathTracerGPUParams in path_tracer.cpp), the D16 light table and the D16 material table, one entry
// per surface record. The check binds stand-ins, as the path tracer does for the check's bindings.
struct NextGIPTMaterial {
	vec4 albedo_metal;
	vec4 emission_roughness;
	vec4 specular_mode; // specular, mode, cull mode (RSE::CullMode), unused
};

layout(rgba32f, set = 0, binding = 30) restrict uniform image2D hit_pt_accumulation;

layout(set = 0, binding = 31, std430) restrict readonly buffer HitPTParams {
	vec4 cam_origin_fov;
	vec4 cam_forward_aspect;
	vec4 cam_up;
	vec4 cam_right;
	uvec4 dispatch; // width, height, sample_index, mode (0 full)
	uvec4 counts; // seed, light_count, surface_count, record_count
	vec4 sky_color;
	vec4 exposure_clear; // x exposure, y clear, z samples_per_pixel, w unused
	uvec4 product; // x max bounces, y flags, z firefly clamp (float bits), w fog volume count
	// The product's camera rays (PathTracerGPURays): the near-plane point at the view's center (w: 1 orthogonal) and
	// its change per normalized device x and y (w: the ray cone's width at its origin and its spread).
	vec4 ray_center;
	vec4 ray_dx;
	vec4 ray_dy;
	// GodotNext: path_tracer_lights_camera (#169). Sky octmap/CDF, volumetric fog, legacy fog, DOF, motion blur.
	vec4 sky_params; // x radiance_scale, y border_pad, z border_scale, w unused
	vec4 sky_orient_row0; // xyz inverse sky orientation row 0, w bg_sky_enabled
	vec4 sky_orient_row1; // xyz inverse sky orientation row 1, w sky_cdf_dim
	vec4 sky_orient_row2; // xyz inverse sky orientation row 2, w sky_direct_scale
	vec4 vfog_params0; // x world_density, y anisotropy, z vfog_length, w vfog_sky_affect
	vec4 vfog_scattering; // rgb scattering albedo, w majorant_world
	vec4 vfog_emission; // rgb emission * energy, w fog_mode (0 off, 1 volumetric, 2 legacy)
	vec4 fog_legacy0; // rgb fog_light_color * energy, w fog_density
	vec4 fog_legacy1; // x fog_height, y fog_height_density, z fog_depth_begin, w fog_depth_end
	vec4 fog_legacy2; // x fog_depth_curve, y fog_sky_affect, z fog_depth_mode, w fog_sun_scatter
	vec4 dof_params; // x focus_distance, y aperture_radius, z near_plane_dist, w dof_enabled
	uvec4 motion_params; // x motion_slices (0 or 8), y shutter_bits, z sky_cdf_enabled, w pad
}
hit_pt_params;

layout(set = 0, binding = 32, std430) restrict readonly buffer HitPTLights {
	vec4 data[];
}
hit_pt_lights;

layout(set = 0, binding = 33, std430) restrict readonly buffer HitPTMaterials {
	NextGIPTMaterial data[];
}
hit_pt_materials;

// GodotNext: nextgi_shadow_policy (#145). The shadow rays' material retrace (the ray generation stage with
// NEXTGI_HIT_PARAMS_SHADOW_RETRACE): next_gi_shadow_policy.h's NextGIShadowRetraceRecord, three uvec4 per ray.
// header = (records appended, capacity). A dummy buffer when the check or the path tracer runs.
layout(set = 0, binding = 34, std430) restrict buffer HitShadowRetrace {
	uvec4 header;
	uvec4 data[];
}
hit_shadow_retrace;

// GodotNext: path_tracer_denoise (#168). First-hit albedo and world normal guides accumulated by path_tracer_hit.glsl.
layout(rgba32f, set = 0, binding = 35) restrict uniform image2D hit_pt_guide_albedo;
layout(rgba32f, set = 0, binding = 36) restrict uniform image2D hit_pt_guide_normal;

// GodotNext: nextgi_hit_lighting (#129). Hit lighting for reflections (and future GI / World Cache consumers):
// sorted hit records, 64^3 world light grid, D14 scenario lights, #145 shadow policy tables, SRC/WRC indirect
// sources, and reflection output images. Other raygen stages bind stand-ins for these slots.
layout(set = 0, binding = 37, std430) restrict readonly buffer HitLightParams {
	vec4 camera_pos_radius; // xyz camera pos, w rt_scene_radius
	vec4 grid_min_inv_cell; // xyz grid_min, w = 64.0 / (2.0 * rt_scene_radius)
	vec4 ambient_color_sky; // rgb ambient color, a sky_enabled (0/1)
	vec4 fog_params0; // x enabled, y depth_mode, z density, w height
	vec4 fog_params1; // x height_density, y depth_begin, z depth_end, w depth_curve
	vec4 fog_light_color; // rgb color, a energy
	vec4 wrc_camera; // xyz camera, w valid (0/1)
	vec4 wrc_origin_bounce; // xyz WRC origin, w bounce strength
	uvec4 counts0; // x max_rays, y light_count, z max_reflection_bounces, w frame
	uvec4 counts1; // x trace_w, y trace_h, z page_rect_count, w flags (NEXTGI_HL_PARAM_FLAG_*)
}
hit_light_params;

layout(set = 0, binding = 38, std430) restrict readonly buffer HitLightRecords {
	NextGIHitLightRecord data[];
}
hit_light_records;

layout(set = 0, binding = 39, std430) restrict readonly buffer HitLightSortedIndices {
	uint data[];
}
hit_light_sorted_indices;

layout(set = 0, binding = 40, std430) restrict readonly buffer HitLightLights {
	NextGIHitLightGPU data[];
}
hit_light_lights;

layout(set = 0, binding = 41, std430) restrict readonly buffer HitLightGrid {
	uint data[];
}
hit_light_grid;

layout(set = 0, binding = 42, std430) restrict buffer HitLightCounters {
	NextGIHitLightCounters data;
}
hit_light_counters;

struct NextGIShadowAlpha {
	uvec4 info; // flags, bindless texture slot, attribute stream chunk, attribute stream offset.
	vec2 params; // threshold, albedo alpha.
	uvec2 index; // The geometry's triangles: arena chunk, byte offset.
	vec4 uv_transform; // UV1 scale (xy) and offset (zw).
};

layout(set = 0, binding = 43, std430) restrict readonly buffer NextGIShadowInstances {
	uvec2 data[];
}
nextgi_shadow_instances;

layout(set = 0, binding = 44, std430) restrict readonly buffer NextGIShadowAlphaTable {
	NextGIShadowAlpha data[];
}
nextgi_shadow_alpha;

layout(set = 0, binding = 45, std430) restrict readonly buffer HitLightCardSets {
	NextGICardSet data[];
}
hit_light_card_sets;

layout(set = 0, binding = 46, std430) restrict readonly buffer HitLightPageRects {
	uvec2 data[];
}
hit_light_page_rects;

layout(set = 0, binding = 47) uniform texture2D hit_light_src_indirect;
layout(set = 0, binding = 48) uniform texture2D hit_light_wrc_radiance;
layout(set = 0, binding = 49) uniform texture2D hit_light_wrc_visibility;
layout(set = 0, binding = 50) uniform texture2D hit_light_sky;
layout(set = 0, binding = 51) uniform texture2D hit_light_blue_noise;

layout(rgba16f, set = 0, binding = 52) restrict uniform image2D hit_light_reflection_out;
layout(r16f, set = 0, binding = 53) restrict uniform image2D hit_light_hit_distance_out;
layout(rgba16f, set = 0, binding = 54) restrict uniform image2D hit_light_debug_out;

// GodotNext: path_tracer_lights_camera (#169). Sky CDF, FogVolume table, and light/sky textures for path_tracer_hit.glsl.
layout(set = 0, binding = 55, std430) restrict readonly buffer HitPTSkyCdf {
	float data[];
}
hit_pt_sky_cdf;

layout(set = 0, binding = 56, std430) restrict readonly buffer HitPTFogVolumes {
	vec4 data[];
}
hit_pt_fog_volumes;

layout(set = 0, binding = 57) uniform texture2DArray hit_pt_ies_atlas;
layout(set = 0, binding = 58) uniform texture2D hit_pt_area_atlas;
layout(set = 0, binding = 59) uniform texture2D hit_pt_projector_atlas;
layout(set = 0, binding = 60) uniform texture2D hit_pt_sky_octmap;

// GodotNext: nextgi_world_cache (#294). World Cache update raygen (stage 3) and indirect lookup resources.
// Other raygen stages bind stand-in buffers/textures for these slots so pipeline libraries link identically.
layout(set = 0, binding = 61, std430) restrict readonly buffer HitWCParams {
	mat4 inv_view_proj;
	vec4 camera_pos_radius;
	vec4 grid_min_inv_cell;
	vec4 ambient_color_sky;
	vec4 view_to_world[3];
	uvec4 counts0;
	uvec4 counts1;
}
hit_wc_params;

layout(set = 0, binding = 62, std430) restrict buffer HitWCKeys {
	uint data[];
}
hit_wc_keys;

layout(set = 0, binding = 63, std430) restrict readonly buffer HitWCRadiance {
	vec4 data[];
}
hit_wc_radiance;

layout(set = 0, binding = 64, std430) restrict buffer HitWCAccum {
	uvec4 data[];
}
hit_wc_accum;

layout(set = 0, binding = 65, std430) restrict buffer HitWCCounters {
	NextGIWorldCacheCounters data;
}
hit_wc_counters;

layout(set = 0, binding = 66) uniform texture2D hit_wc_depth;
layout(set = 0, binding = 67) uniform texture2D hit_wc_normal_roughness;

// The World Radiance Cache's probe offsets (w: 1 when the probe is usable), for hit lighting. Other raygen stages bind
// a stand-in.
layout(set = 0, binding = 68) uniform texture3D hit_light_wrc_offset;

layout(set = 1, binding = 0) uniform texture2D hit_textures[];

// Indexes the texture table with a run-time index. glslang sizes an unsized array that no code indexes
// that way to one element, which is not a bindless table: this keeps it a run-time array in every stage,
// whether the stage reads it or not.
vec4 nextgi_hit_texture_table_probe(uint p_slot) {
	return texelFetch(hit_textures[nonuniformEXT(p_slot)], ivec2(0), 0);
}

layout(push_constant, std430) uniform HitParams {
	float time;
	// The CPU-fed TLAS instances (NextGIHitMaterials::get_record_count()): an instance with a custom index at or
	// past it was written by the GPU (particles, dynamic MultiMesh) and has no record.
	uint record_count;
	uint job_count;
	uint sample_count;
	uint material_count;
	uint flags; // NEXTGI_HIT_PARAMS_* bits.
	uint pad0;
	uint pad1;
}
hit_params;

// The caller compares with the surface cache's material capture (the check). The capture renders its cards
// without the camera's Y flip, so its gl_FrontFacing is inverted; the material stages then decide the side
// the same way. Consumers that shade hits never set it.
#define NEXTGI_HIT_PARAMS_CAPTURE_FACING 1u
// GodotNext: nextgi_shadow_policy (#145). The ray generation stage traces the shadow retrace records
// (hit_shadow_retrace) instead of the check's samples.
#define NEXTGI_HIT_PARAMS_SHADOW_RETRACE 2u
// GodotNext: nextgi_hit_lighting_gi (#128). The hit-lighting raygen shades the diffuse GI hit slice
// (1 shadowed light per hit) and writes hit-lit radiance into probe_image bound at slot 52.
#define NEXTGI_HIT_PARAMS_GI_LIGHTING 4u
#define NEXTGI_HIT_PARAMS_GEOMETRY_IDS 8u

// The payload (32 bytes): shading = (albedo RGBA8 with the opacity in alpha, octahedral normal
// 2x snorm16, roughness | metallic << 8 | ao << 16 | flags << 24, emission R11G11B10F); hit = (t, material
// index, the group record's shader slot, instance custom index | specular << 24). Hit lighting requests (geometry index,
// primitive index) in hit.yz instead, to address the actual triangle's SRC cards. The caller passes the ray cone in hit.xy
// (width at the origin, spread angle per unit length), which the hit shaders read before they write. No
// member is called "material": the material stages define that name for the material code.
struct NextGIHitPayload {
	uvec4 shading;
	uvec4 hit;
};

// An instance custom index has 24 bits. The material's specular, 0 to 1, takes the rest in steps of 1/254, which hold
// the default of 0.5 exactly.
uint nextgi_hit_pack_instance(uint p_custom_index, float p_specular) {
	return (p_custom_index & 0xFFFFFFu) | (uint(round(clamp(p_specular, 0.0, 1.0) * 254.0)) << 24u);
}

uint nextgi_hit_payload_instance(uvec4 p_hit) {
	return p_hit.w & 0xFFFFFFu;
}

float nextgi_hit_payload_specular(uvec4 p_hit) {
	return min(float(p_hit.w >> 24u) / 254.0, 1.0);
}

#define NEXTGI_HIT_PAYLOAD_HIT 1u
#define NEXTGI_HIT_PAYLOAD_FALLBACK 2u
// The ray hit the triangle's front face as the rasterizer's gl_FrontFacing decides it: by the winding of the
// transformed corners (Godot's front faces wind clockwise as seen from the viewer).
#define NEXTGI_HIT_PAYLOAD_FRONT_FACE 4u
// Bit 3: the group has an any-hit stage.
#define NEXTGI_HIT_PAYLOAD_ANY_HIT_GROUP 8u
// GodotNext: nextgi_hit_discard (#304). Bit 4: the material's fragment() discarded at the hit, which a forced-opaque
// trace (no any-hit stage) still reaches. It comes with the fallback flag: fragment() stopped at the discard, so the
// material outputs are incomplete, and the caller shades the hit as it shades a fallback-group hit.
#define NEXTGI_HIT_PAYLOAD_DISCARDED 16u
// GodotNext: two-sided foliage hit lighting. Bit 5: payload.shading.w holds backlight (R11G11B10F)
// instead of emission (set only for non-emissive backlit surfaces, so emission is 0).
#define NEXTGI_HIT_PAYLOAD_BACKLIGHT 32u

// NextGIHitCheckCounter (next_gi_hit_materials.h); the per-material sample counts follow the counters.
#define NEXTGI_HIT_CHECK_SAMPLES_COUNTER 0u
#define NEXTGI_HIT_CHECK_HITS_COUNTER 1u
#define NEXTGI_HIT_CHECK_FALLBACK_COUNTER 2u
#define NEXTGI_HIT_CHECK_ALBEDO_COUNTER 3u
#define NEXTGI_HIT_CHECK_NORMAL_COUNTER 4u
#define NEXTGI_HIT_CHECK_ROUGHNESS_COUNTER 5u
#define NEXTGI_HIT_CHECK_METALLIC_COUNTER 6u
#define NEXTGI_HIT_CHECK_OPACITY_COUNTER 7u
#define NEXTGI_HIT_CHECK_RECORD_COUNTER 8u
#define NEXTGI_HIT_CHECK_ALL_COUNTER 9u
#define NEXTGI_HIT_CHECK_ANY_HIT_SAMPLES_COUNTER 10u
#define NEXTGI_HIT_CHECK_ANY_HIT_AGREE_COUNTER 11u
#define NEXTGI_HIT_CHECK_ALPHA_TESTED_COUNTER 12u
#define NEXTGI_HIT_CHECK_ALPHA_CUT_COUNTER 13u
#define NEXTGI_HIT_CHECK_PROBE_HITS_COUNTER 14u
#define NEXTGI_HIT_CHECK_PROBE_GPU_INSTANCES_COUNTER 15u
#define NEXTGI_HIT_CHECK_PROBE_GPU_FALLBACK_COUNTER 16u
// GodotNext: nextgi_hit_discard (#304)
#define NEXTGI_HIT_CHECK_DISCARD_CUT_COUNTER 17u
#define NEXTGI_HIT_CHECK_DISCARD_IGNORED_COUNTER 18u
#define NEXTGI_HIT_CHECK_DISCARD_COVERED_COUNTER 19u
#define NEXTGI_HIT_CHECK_MATERIALS_BASE 32u

// The hit pipeline already uses sets 1 and 2 for material resources.
#define NEXTGI_ARENA_TABLE
#define NEXTGI_ARENA_TABLE_SET 3
#define chunk0 hit_chunk0
#define chunk1 hit_chunk1
#define chunk2 hit_chunk2
#define chunk3 hit_chunk3
#include "nextgi_arena_inc.glsl"
#undef chunk0
#undef chunk1
#undef chunk2
#undef chunk3

uint nextgi_hit_chunk_uint(uint chunk, uint byte_offset) {
	return nextgi_arena_uint(chunk, byte_offset);
}

vec2 nextgi_hit_oct_encode(vec3 n) {
	n /= abs(n.x) + abs(n.y) + abs(n.z);
	vec2 e = n.xy;
	if (n.z < 0.0) {
		e = (1.0 - abs(n.yx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
	}
	return e;
}

vec3 nextgi_hit_oct_decode(vec2 e) {
	vec3 v = vec3(e.xy, 1.0 - abs(e.x) - abs(e.y));
	float t = max(-v.z, 0.0);
	v.xy += t * -sign(v.xy);
	return normalize(v);
}

// Positive floats as R11G11B10F: the half float's bits, truncated to 6 and 5 mantissa bits.
uint nextgi_hit_pack_r11g11b10(vec3 c) {
	c = clamp(c, vec3(0.0), vec3(65000.0));
	uint r = packHalf2x16(vec2(c.r, 0.0)) & 0x7FFFu;
	uint g = packHalf2x16(vec2(c.g, 0.0)) & 0x7FFFu;
	uint b = packHalf2x16(vec2(c.b, 0.0)) & 0x7FFFu;
	return (r >> 4u) | ((g >> 4u) << 11u) | ((b >> 5u) << 22u);
}

vec3 nextgi_hit_unpack_r11g11b10(uint p) {
	float r = unpackHalf2x16((p & 0x7FFu) << 4u).x;
	float g = unpackHalf2x16(((p >> 11u) & 0x7FFu) << 4u).x;
	float b = unpackHalf2x16(((p >> 22u) & 0x3FFu) << 5u).x;
	return vec3(r, g, b);
}

// The emission of a payload's hit. A backlit material without emission stores its backlight in the same
// word (NEXTGI_HIT_PAYLOAD_BACKLIGHT), which is not light the surface emits.
vec3 nextgi_hit_payload_emission(uvec4 p_shading) {
	return ((p_shading.z >> 24u) & NEXTGI_HIT_PAYLOAD_BACKLIGHT) != 0u ? vec3(0.0) : nextgi_hit_unpack_r11g11b10(p_shading.w);
}

// Whether a hit has records to read: its instance was fed from the CPU, its geometry is one of the record's
// surfaces and its triangles sit in a bound arena chunk. GPU-written instances have none.
bool nextgi_hit_fetch_record(uint p_custom_index, uint p_geometry_index, out NextGIInstanceRecord r_record) {
	if (p_custom_index >= hit_params.record_count) {
		return false;
	}
	r_record = hit_records.data[p_custom_index];
	return p_geometry_index < r_record.surface_count && nextgi_arena_has_chunk(r_record.arena_chunk);
}

uvec2 nextgi_hit_result_ids(uint p_material, uint p_shader_slot, uint p_geometry, uint p_primitive) {
	return (hit_params.flags & NEXTGI_HIT_PARAMS_GEOMETRY_IDS) != 0u ? uvec2(p_geometry, p_primitive) : uvec2(p_material, p_shader_slot);
}

// The payload of a hit without records: a fallback hit facing the ray, with no material.
NextGIHitPayload nextgi_hit_unrecorded_payload(vec3 p_ray_dir, float p_t, uint p_shader_slot, uint p_custom_index, uvec2 p_triangle) {
	NextGIHitPayload p;
	uint flags = NEXTGI_HIT_PAYLOAD_HIT | NEXTGI_HIT_PAYLOAD_FALLBACK | NEXTGI_HIT_PAYLOAD_FRONT_FACE;
	p.shading = uvec4(packUnorm4x8(vec4(0.5, 0.5, 0.5, 1.0)), packSnorm2x16(nextgi_hit_oct_encode(-p_ray_dir)), 255u | (255u << 16u) | (flags << 24u), 0u);
	p.hit = uvec4(floatBitsToUint(p_t), nextgi_hit_result_ids(0xFFFFFFFFu, p_shader_slot, p_triangle.x, p_triangle.y), nextgi_hit_pack_instance(p_custom_index, 0.5));
	return p;
}

#endif // NEXTGI_HIT_LAYOUT_INC_GLSL

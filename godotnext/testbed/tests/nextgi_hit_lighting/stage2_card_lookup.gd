extends SceneTree

## Exercise the renderer's hit-lighting D6 lookup in a compute shader with overlapping
## cards. Run from a source checkout with --path godotnext/testbed --script
## res://tests/nextgi_hit_lighting/stage2_card_lookup.gd. Software Vulkan is sufficient.

const SHADER_DIR := "../../servers/rendering/renderer_rd/shaders/environment"
const HEADER := """#version 450
layout(local_size_x = 1) in;
layout(set = 0, binding = 0, std430) writeonly buffer Results { uint values[]; } results;
"""
const FIXTURE := """
const uint NEXTGI_HL_PARAM_FLAG_SRC_INDIRECT = 8u;
struct Params { uvec4 counts1; };
Params hit_light_params = Params(uvec4(0, 0, 144, 8));
struct Surfaces { NextGISurfaceRecord data[3]; };
struct Cards { NextGICard data[130]; };
struct Sets { NextGICardSet data[1]; };
struct Pages { uvec2 data[144]; };
Surfaces hit_surface_records;
Cards hit_check_cards;
Sets hit_light_card_sets;
Pages hit_light_page_rects;
const uint hit_check_depth = 0u;
const uint hit_light_src_indirect = 1u;
const uint first_card = 2u;
const uint page_table = 5u;
uint group_word;
float stored_depth = 1.0;
bool nextgi_hit_fetch_record(uint instance, uint geometry, out NextGIInstanceRecord rec) {
	if (instance != 0u || geometry >= 3u) { return false; }
	for (uint i = 0u; i < 12u; i++) { rec.object_to_world[i] = 0.0; }
	rec.object_to_world[0] = 1.0; rec.object_to_world[5] = 1.0; rec.object_to_world[10] = 1.0;
	rec.card_set = 0u; rec.page_table = page_table; rec.surface_base = 0u; rec.surface_count = 3u; rec.arena_chunk = 2u;
	return true;
}
uint nextgi_hit_chunk_uint(uint chunk, uint address) {
	return chunk == 2u && address == 16u ? group_word : 0xffffffffu;
}
// The depth plane is 1 unit from each card; each page stores its distinct relative index + 1.
vec4 sample_atlas(uint atlas, ivec2 coord, int lod) {
	return atlas == hit_check_depth ? vec4(stored_depth) : vec4(float(coord.x));
}
#define texelFetch sample_atlas
"""
const CHECKS := """
uint sample_hit(uint surface, uint triangle, vec3 normal) {
	vec3 light;
	return hl_src_indirect_lookup(uvec3(surface, triangle, 0u), vec3(0), normal, light) ? uint(light.r) : 0u;
}
void main() {
	hit_light_card_sets.data[0] = NextGICardSet(first_card, 128u, 0.001, 1.0);
	hit_surface_records.data[0] = NextGISurfaceRecord(0u, 0u, 2u, 16u | 2u);
	hit_surface_records.data[1] = NextGISurfaceRecord(0u, 0u, 2u, 4u);
	hit_surface_records.data[2] = NextGISurfaceRecord(0u, 0u, 2u, 0u);
	for (uint i = 0u; i < 128u; i++) {
		// Three overlapping cards per group; only the last axis faces this query.
		NextGICard card = NextGICard(vec4(0, 0, 1, i / 3u + 1u), vec4(1, 0, 0, 1),
				vec4(0, 1, 0, 1), vec4(0, 0, 1, 1), uvec4(0, 0, 8, 8));
		if (i % 3u != 2u && i != 127u) { card.axis_n.xyz = vec3(1, 0, 0); }
		hit_check_cards.data[first_card + i] = card;
		hit_light_page_rects.data[page_table + i] = uvec2(8u * (i + 1u), 1u | (1u << 16u));
	}
	group_word = 9u | (42u << 16u);
	vec3 forward = vec3(0, 0, 1);
	results.values[0] = sample_hit(0u, 0u, forward); // Low halfword: card 29.
	results.values[1] = sample_hit(0u, 1u, forward); // High halfword: last card, 127.
	results.values[2] = sample_hit(1u, 1u, forward); // NO_CARDS, even though a card overlaps.
	results.values[3] = sample_hit(2u, 1u, forward); // Legacy ignores group tags.
	results.values[4] = sample_hit(0u, 2u, forward); // Out-of-range triangle.
	group_word = 250u;
	results.values[5] = sample_hit(0u, 0u, forward); // Absent cluster group.
	group_word = 9u;
	hit_light_page_rects.data[page_table + 29u].y = 0u;
	results.values[6] = sample_hit(0u, 0u, forward); // Its only facing card is unpaged.
	results.values[7] = sample_hit(4u, 0u, forward); // Unrecorded geometry.
	stored_depth = 3.0;
	results.values[8] = sample_hit(2u, 0u, forward); // Uncovered legacy hit.
}
"""


func _initialize() -> void:
	var root := ProjectSettings.globalize_path("res://").path_join(SHADER_DIR)
	var records := FileAccess.get_file_as_string(root.path_join("nextgi_records_inc.glsl"))
	var ranges := FileAccess.get_file_as_string(root.path_join("nextgi_src_card_range_inc.glsl"))
	var lookup := FileAccess.get_file_as_string(root.path_join("nextgi_hit_src_indirect_inc.glsl"))
	var rd := RenderingServer.create_local_rendering_device()
	if rd == null or records.is_empty() or ranges.is_empty() or lookup.is_empty():
		push_error("The card lookup test requires a local RenderingDevice and a GodotNext checkout")
		quit(1)
		return
	var source := RDShaderSource.new()
	source.source_compute = HEADER + records + FIXTURE + lookup.replace('#include "nextgi_src_card_range_inc.glsl"', ranges) + CHECKS
	var spirv := rd.shader_compile_spirv_from_source(source)
	if not spirv.compile_error_compute.is_empty():
		push_error(spirv.compile_error_compute)
		rd.free()
		quit(1)
		return
	var shader := rd.shader_create_from_spirv(spirv)
	var expected := PackedInt32Array([30, 128, 0, 3, 0, 0, 0, 0, 0])
	var buffer := rd.storage_buffer_create(expected.size() * 4)
	var uniform := RDUniform.new()
	uniform.uniform_type = RenderingDevice.UNIFORM_TYPE_STORAGE_BUFFER
	uniform.binding = 0
	uniform.add_id(buffer)
	var u_set := rd.uniform_set_create([uniform], shader, 0)
	var pipeline := rd.compute_pipeline_create(shader)
	var list := rd.compute_list_begin()
	rd.compute_list_bind_compute_pipeline(list, pipeline)
	rd.compute_list_bind_uniform_set(list, u_set, 0)
	rd.compute_list_dispatch(list, 1, 1, 1)
	rd.compute_list_end()
	rd.submit()
	rd.sync()
	var actual := rd.buffer_get_data(buffer).to_int32_array()
	for rid: RID in [pipeline, u_set, shader, buffer]:
		rd.free_rid(rid)
	rd.free()
	print("GODOTNEXT_RESULT " + JSON.stringify({"pass": actual == expected, "page_values": Array(actual), "expected": Array(expected)}))
	quit(0 if actual == expected else 1)

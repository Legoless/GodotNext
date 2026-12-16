extends SceneTree

## Check WRC probe addressing, projection and history lookup against a moving camera.
## Run with --path godotnext/testbed --script res://tests/wrc/volume_history.gd.

const PARAMS := """
struct Params { vec4 depth_coefficients; vec4 volume; };
const Params params = Params(vec4(0.0, 0.0625, -1.0, 0.0), vec4(1.0, 1.0, 0.0625, 64.0));
"""
const CHECK := """
layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;
layout(set = 0, binding = 0, std430) buffer Results { uint ok[16]; };

void main() {
	// Infinite reverse-Z perspective with a finite lighting volume.
	const vec4 depth = params.depth_coefficients;
	mat4 projection = mat4(1.0);
	projection[2] = vec4(0.0, 0.0, depth.x, depth.z);
	projection[3] = vec4(0.0, 0.0, depth.y, depth.w);
	vec3 coord;
	vec3 behind = nextgi_view_project(projection, vec3(0.0, 0.0, 1.0));
	ok[0] = uint(!nextgi_wrc_history_coordinate(behind, coord));
	ok[1] = uint(!nextgi_wrc_history_coordinate(vec3(-0.1, 0.5, 0.25), coord));
	ok[2] = uint(!nextgi_wrc_history_coordinate(vec3(0.5, 1.1, 0.25), coord));
	ok[3] = uint(!nextgi_wrc_history_coordinate(vec3(0.5, 0.5, 2.0), coord));
	ok[4] = uint(!nextgi_wrc_history_coordinate(vec3(0.5, 0.5, 0.0005), coord));
	bool first = nextgi_wrc_history_coordinate(vec3(0.0, 0.0, 1.0), coord);
	ok[5] = uint(first && length(coord) < 0.0001);
	bool last = nextgi_wrc_history_coordinate(vec3(1.0, 1.0, 0.0625 / 64.0), coord);
	ok[6] = uint(last && length(coord - vec3(1.0)) < 0.0001);
	vec3 center = nextgi_view_project(projection, vec3(0.0, 0.0, -2.0));
	bool middle = nextgi_wrc_history_coordinate(center, coord);
	ok[7] = uint(middle && length(coord - vec3(0.5)) < 0.0001);

	// Match the CPU probe indices, including positions in the outer half
	// of each clipmap and the coarser Lite volume.
	const vec4 grid = vec4(0.0, 0.0, 0.0, 1.0);
	ivec3 cell = nextgi_wrc_volume_cell(vec3(9.0, 0.0, 0.0), grid, 9.0, false);
	ok[8] = uint(cell.x + 16 * cell.y + 256 * cell.z == 6284);
	cell = nextgi_wrc_volume_cell(vec3(-15.0, 0.0, 0.0), grid, 15.0, false);
	ok[9] = uint(cell.x + 16 * cell.y + 256 * cell.z == 6272);
	ok[10] = uint(nextgi_wrc_volume_level(8.0, false) == 0u && nextgi_wrc_volume_level(8.01, false) == 1u);
	ok[11] = uint(nextgi_wrc_volume_level(16.0, false) == 1u && nextgi_wrc_volume_level(16.01, false) == 2u);
	ok[12] = uint(nextgi_wrc_volume_level(32.0, false) == 2u && nextgi_wrc_volume_level(32.01, false) == 3u);
	ok[13] = uint(nextgi_wrc_volume_level(12.0, true) == 2u && nextgi_wrc_volume_level(64.0, true) == 3u);
	vec4 shifted = vec4(-2.0, 1.0, -3.0, 1.0);
	ok[14] = uint(all(equal(nextgi_wrc_volume_cell(vec3(0.5), shifted, 4.0, false), ivec3(8))));
	ok[15] = uint(all(equal(nextgi_wrc_volume_cell(vec3(1.0), grid, 1.732, false), ivec3(9))));
}
"""


func _initialize() -> void:
	var root := ProjectSettings.globalize_path("res://../../servers/rendering/renderer_rd/shaders/environment")
	var source := RDShaderSource.new()
	var code := FileAccess.get_file_as_string(root.path_join("nextgi_wrc_update_inc.glsl"))
	var start := code.find("bool nextgi_wrc_history_coordinate(")
	var end := code.find("\n}", start)
	if start < 0 or end < 0:
		push_error("Missing volume history lookup")
		quit(1)
		return
	source.source_compute = "#version 450\n" + FileAccess.get_file_as_string(root.path_join("nextgi_view_inc.glsl"))
	source.source_compute += FileAccess.get_file_as_string(root.path_join("nextgi_wrc_grid_inc.glsl"))
	source.source_compute += PARAMS + code.substr(start, end + 2 - start) + CHECK
	var rd := RenderingServer.create_local_rendering_device()
	if rd == null:
		push_error("A local RenderingDevice is required")
		quit(1)
		return
	var spirv := rd.shader_compile_spirv_from_source(source)
	if not spirv.compile_error_compute.is_empty():
		push_error(spirv.compile_error_compute)
		rd.free()
		quit(1)
		return
	var shader := rd.shader_create_from_spirv(spirv)
	var expected := PackedInt32Array()
	expected.resize(16)
	var buffer := rd.storage_buffer_create(expected.size() * 4, expected.to_byte_array())
	var uniform := RDUniform.new()
	uniform.uniform_type = RenderingDevice.UNIFORM_TYPE_STORAGE_BUFFER
	uniform.binding = 0
	uniform.add_id(buffer)
	var descriptors := rd.uniform_set_create([uniform], shader, 0)
	var pipeline := rd.compute_pipeline_create(shader)
	var list := rd.compute_list_begin()
	rd.compute_list_bind_compute_pipeline(list, pipeline)
	rd.compute_list_bind_uniform_set(list, descriptors, 0)
	rd.compute_list_dispatch(list, 1, 1, 1)
	rd.compute_list_end()
	rd.submit()
	rd.sync()
	var results := rd.buffer_get_data(buffer).to_int32_array()
	for rid: RID in [pipeline, descriptors, buffer, shader]:
		rd.free_rid(rid)
	rd.free()
	expected.fill(1)
	var passed := results == expected
	print("GODOTNEXT_RESULT " + JSON.stringify({"pass": passed, "checks": Array(results)}))
	quit(0 if passed else 1)

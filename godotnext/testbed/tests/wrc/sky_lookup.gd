extends SceneTree

## Compare the actual NextGI gather and WRC lookups with a sky whose RGB encodes direction.
## Run with --path godotnext/testbed --script res://tests/wrc/sky_lookup.gd in a source checkout.

const HEADER := """#version 450
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2D sky_tex;
layout(set = 0, binding = 1, std430) writeonly buffer Results { vec2 errors[64]; float border[100]; } results;
#define sky_radiance_tex sky_tex
struct Params { uint sky_enabled; vec4 sky; vec4 ambient_color; };
const Params params = Params(1u, vec4(1.0), vec4(1.0));
"""
const PROBE := """
// Replace the probe image with analytic directions and compare the writes with the sky renderer's fold.
const uint radiance_image = 0u;
const uvec2 test_tile = uvec2(3, 2);
vec4 load_dir(uint img, ivec2 at) {
	vec2 p = vec2(at - ivec2(test_tile) * 10);
	return vec4(oct_to_vec3((p - 0.5) / 4.0 - 1.0), 1.0);
}
void check_dir(uint img, ivec2 at, vec4 v) {
	ivec2 p = at - ivec2(test_tile) * 10;
	vec3 wanted = oct_to_vec3_with_border((vec2(p) + 0.5) / 10.0, 0.8);
	results.border[p.y * 10 + p.x] = length(wanted - v.xyz);
}
#define imageStore check_dir
#define imageLoad load_dir
"""
const CHECK := """
void main() {
	if (gl_LocalInvocationIndex == 0u) {
		nextgi_wrc_pad_radiance(test_tile);
	}
	vec3 d = oct_to_vec3((vec2(gl_LocalInvocationID.xy) + 0.5) * 0.25 - 1.0);
	vec3 gather = 2.0 * nextgi_miss_radiance(d) - 1.0;
	vec3 cache = 2.0 * nextgi_wrc_miss_radiance(d) - 1.0;
	results.errors[gl_LocalInvocationIndex] = vec2(length(gather - d), length(cache - d));
}
"""


func _check(rd: RenderingDevice, shader: RID, levels: int) -> Array:
	# SkyRD doubles the sky size, then pads one texel at the coarsest mip on each edge.
	var pad := 1 << (levels - 1)
	var width := 128 + 2 * pad
	var pixels := Image.create_empty(width, width, false, Image.FORMAT_RGBAH)
	for y in range(width):
		for x in range(width):
			var uv := (Vector2(x, y) + Vector2(0.5, 0.5) - Vector2(pad, pad)) / 128.0
			if uv.x < 0.0 or uv.x > 1.0:
				uv = Vector2(2.0 * clampf(uv.x, 0.0, 1.0) - uv.x, 1.0 - uv.y)
			if uv.y < 0.0 or uv.y > 1.0:
				uv = Vector2(1.0 - uv.x, 2.0 * clampf(uv.y, 0.0, 1.0) - uv.y)
			var d := Vector3.octahedron_decode(uv) * 0.5 + Vector3.ONE * 0.5
			pixels.set_pixel(x, y, Color(d.x, d.y, d.z))
	var data := pixels.get_data()
	for level in range(1, levels):
		var side := width >> level
		data.resize(data.size() + side * side * 8)
	var format := RDTextureFormat.new()
	format.format = RenderingDevice.DATA_FORMAT_R16G16B16A16_SFLOAT
	format.width = width
	format.height = width
	format.mipmaps = levels
	format.usage_bits = RenderingDevice.TEXTURE_USAGE_SAMPLING_BIT
	var texture := rd.texture_create(format, RDTextureView.new(), [data])
	var state := RDSamplerState.new()
	state.min_filter = RenderingDevice.SAMPLER_FILTER_LINEAR
	state.mag_filter = RenderingDevice.SAMPLER_FILTER_LINEAR
	var sampler := rd.sampler_create(state)
	var sky := RDUniform.new()
	sky.uniform_type = RenderingDevice.UNIFORM_TYPE_SAMPLER_WITH_TEXTURE
	sky.binding = 0
	sky.add_id(sampler)
	sky.add_id(texture)
	var initial := PackedFloat32Array()
	initial.resize(64 * 2 + 100)
	initial.fill(-1.0)
	var buffer := rd.storage_buffer_create(initial.size() * 4, initial.to_byte_array())
	var result := RDUniform.new()
	result.uniform_type = RenderingDevice.UNIFORM_TYPE_STORAGE_BUFFER
	result.binding = 1
	result.add_id(buffer)
	var u_set := rd.uniform_set_create([sky, result], shader, 0)
	var pipeline := rd.compute_pipeline_create(shader)
	var list := rd.compute_list_begin()
	rd.compute_list_bind_compute_pipeline(list, pipeline)
	rd.compute_list_bind_uniform_set(list, u_set, 0)
	rd.compute_list_dispatch(list, 1, 1, 1)
	rd.compute_list_end()
	rd.submit()
	rd.sync()
	var errors := rd.buffer_get_data(buffer).to_float32_array()
	for rid: RID in [pipeline, u_set, sampler, texture, buffer]:
		rd.free_rid(rid)
	if errors.size() != initial.size():
		return [INF, INF, INF]
	var maxima := [0.0, 0.0, 0.0]
	for i in range(64 * 2):
		if not is_finite(errors[i]) or errors[i] < 0.0:
			return [INF, INF, INF]
		maxima[i % 2] = maxf(maxima[i % 2], errors[i])
	for i in range(100):
		var error := errors[128 + i]
		if i < 10 or i >= 90 or i % 10 == 0 or i % 10 == 9:
			maxima[2] = maxf(maxima[2], error) if is_finite(error) and error >= 0.0 else INF
		elif error != -1.0:
			maxima[2] = INF # Padding must leave all 64 interior texels untouched.
	return maxima


func _initialize() -> void:
	var root := ProjectSettings.globalize_path("res://../../servers/rendering/renderer_rd/shaders")
	var oct := FileAccess.get_file_as_string(root.path_join("oct_inc.glsl"))
	var helpers := FileAccess.get_file_as_string(root.path_join("environment/nextgi_sky_inc.glsl")).replace('#include "../oct_inc.glsl"', oct)
	var source := RDShaderSource.new()
	source.source_compute = HEADER + helpers + PROBE
	for item in [
		["nextgi_gather_body_inc", "vec3 nextgi_miss_radiance"],
		["nextgi_wrc_update_inc", "vec3 nextgi_wrc_miss_radiance"],
		["nextgi_wrc_update_inc", "void nextgi_wrc_pad_radiance"],
	]:
		var code := FileAccess.get_file_as_string(root.path_join("environment/" + item[0] + ".glsl"))
		var start := code.find(item[1] + "(")
		var end := code.find("\n}", start)
		if start < 0 or end < 0:
			push_error("Missing sky lookup in " + item[0])
			quit(1)
			return
		source.source_compute += code.substr(start, end + 2 - start) + "\n"
	source.source_compute += CHECK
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
	var passed := true
	for levels in [5, 6]:
		var maxima := _check(rd, shader, levels)
		print("levels=", levels, " peak directional error (gather, WRC, probe border)=", maxima)
		if maxima[0] > 0.02 or maxima[1] > 0.02 or maxima[2] > 0.00001:
			passed = false
	rd.free_rid(shader)
	rd.free()
	print("GODOTNEXT_RESULT " + JSON.stringify({"pass": passed}))
	quit(0 if passed else 1)

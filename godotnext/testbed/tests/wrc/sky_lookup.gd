extends SceneTree

## Compare the actual NextGI gather and WRC lookups with a sky whose RGB encodes direction. A WRC texel must read the
## sky's mean over the texel, a probe's ray the mean over its width. Both read by width only from a sky whose levels are
## plain means. Levels filtered for a roughness hold zero here, so reading one of them fails the check.
## Run with --path godotnext/testbed --script res://tests/wrc/sky_lookup.gd in a source checkout.

const HEADER := """#version 450
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2D sky_tex;
layout(set = 0, binding = 1, std430) writeonly buffer Results { vec4 errors[64]; float border[100]; } results;
#define sky_radiance_tex sky_tex
"""
const PARAMS := """
struct Params { uint sky_enabled; vec4 sky; vec4 ambient_color; };
const Params params = Params(SKY_ENABLED, vec4(1.0), vec4(1.0));
"""
# Gather, WRC, narrow ray, wide ray and probe border. The rays may be off by a fifth of their radius, sqrt(sr / PI): a
# sky level one step too coarse is off by about a third.
const LIMITS: Array[float] = [0.02, 0.02, 0.025, 0.071, 0.00001]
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
	vec2 corner = vec2(gl_LocalInvocationID.xy);
	vec3 d = oct_to_vec3((corner + 0.5) * 0.25 - 1.0);
	// The mean direction over the texel, by the solid angle of each of its 32x32 parts.
	vec4 sum = vec4(0.0);
	for (int i = 0; i < 1024; i++) {
		vec2 at = corner + (vec2(ivec2(i % 32, i / 32)) + 0.5) / 32.0;
		vec3 here = oct_to_vec3(at * 0.25 - 1.0);
		vec3 across = oct_to_vec3((at + vec2(0.01, 0.0)) * 0.25 - 1.0) - here;
		vec3 along = oct_to_vec3((at + vec2(0.0, 0.01)) * 0.25 - 1.0) - here;
		sum += vec4(here, 1.0) * length(cross(across, along));
	}
	vec3 gather = 2.0 * nextgi_miss_radiance(d) - 1.0;
	vec3 cache = 2.0 * nextgi_wrc_miss_radiance(ivec2(gl_LocalInvocationID.xy)) - 1.0;
	// The mean direction over a cone is shorter by a share of the sphere that the cone covers.
	float shorter = params.sky_enabled == NEXTGI_SKY_WITH_MEANS ? 1.0 / 12.56637 : 0.0;
	vec3 narrow_ray = 2.0 * nextgi_probe_miss_radiance(d, 0.05) - 1.0;
	vec3 wide_ray = 2.0 * nextgi_probe_miss_radiance(d, 0.4) - 1.0;
	results.errors[gl_LocalInvocationIndex] = vec4(length(gather - d), length(cache - sum.xyz / sum.w), length(narrow_ray - d * (1.0 - 0.05 * shorter)), length(wide_ray - d * (1.0 - 0.4 * shorter)));
}
"""


## The plain mean of every 2x2 pixels.
func _half(image: Image) -> Image:
	var half := Image.create_empty(image.get_width() / 2, image.get_height() / 2, false, image.get_format())
	for y in range(half.get_height()):
		for x in range(half.get_width()):
			var sum := Color(0.0, 0.0, 0.0, 0.0)
			for i in range(4):
				sum += image.get_pixel(2 * x + i % 2, 2 * y + i / 2)
			half.set_pixel(x, y, sum / 4.0)
	return half


func _check(rd: RenderingDevice, shader: RID, levels: int, means: bool) -> Array:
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
		if means:
			pixels = _half(pixels)
			data.append_array(pixels.get_data())
		else:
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
	initial.resize(64 * 4 + 100)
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
		return [INF, INF, INF, INF, INF]
	var maxima := [0.0, 0.0, 0.0, 0.0, 0.0]
	for i in range(64 * 4):
		if not is_finite(errors[i]) or errors[i] < 0.0:
			return [INF, INF, INF, INF, INF]
		maxima[i % 4] = maxf(maxima[i % 4], errors[i])
	for i in range(100):
		var error := errors[256 + i]
		if i < 10 or i >= 90 or i % 10 == 0 or i % 10 == 9:
			maxima[4] = maxf(maxima[4], error) if is_finite(error) and error >= 0.0 else INF
		elif error != -1.0:
			maxima[4] = INF # Padding must leave all 64 interior texels untouched.
	return maxima


func _initialize() -> void:
	var root := ProjectSettings.globalize_path("res://../../servers/rendering/renderer_rd/shaders")
	var oct := FileAccess.get_file_as_string(root.path_join("oct_inc.glsl"))
	var helpers := FileAccess.get_file_as_string(root.path_join("environment/nextgi_sky_inc.glsl")).replace('#include "../oct_inc.glsl"', oct)
	helpers += FileAccess.get_file_as_string(root.path_join("environment/nextgi_sky_mean_inc.glsl"))
	var lookups := ""
	for item in [
		["nextgi_gather_body_inc", "vec3 nextgi_miss_radiance"],
		["nextgi_gather_body_inc", "vec3 nextgi_probe_miss_radiance"],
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
		lookups += code.substr(start, end + 2 - start) + "\n"
	var rd := RenderingServer.create_local_rendering_device()
	if rd == null:
		push_error("A local RenderingDevice is required")
		quit(1)
		return
	var passed := true
	for means: bool in [false, true]:
		var source := RDShaderSource.new()
		source.source_compute = HEADER + helpers + PARAMS.replace("SKY_ENABLED", "NEXTGI_SKY_WITH_MEANS" if means else "1u") + PROBE + lookups + CHECK
		var spirv := rd.shader_compile_spirv_from_source(source)
		if not spirv.compile_error_compute.is_empty():
			push_error(spirv.compile_error_compute)
			rd.free()
			quit(1)
			return
		var shader := rd.shader_create_from_spirv(spirv)
		for levels in [5, 6]:
			var maxima := _check(rd, shader, levels, means)
			print("levels=", levels, " means=", means, " peak error (gather, WRC, narrow ray, wide ray, probe border)=", maxima)
			for i in range(5):
				passed = passed and maxima[i] <= LIMITS[i]
		rd.free_rid(shader)
	rd.free()
	print("GODOTNEXT_RESULT " + JSON.stringify({"pass": passed}))
	quit(0 if passed else 1)

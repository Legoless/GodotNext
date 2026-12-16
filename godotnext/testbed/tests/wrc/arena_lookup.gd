extends SceneTree

## Check direct and bindless NextGI geometry reads in one wave, with a different
## triangle in each chunk. Run on a device with bindless storage buffers.

const INPUT := """
layout(local_size_x = 16, local_size_y = 1, local_size_z = 1) in;
layout(set = 0, binding = 0, std430) readonly buffer C0 { uint data[]; } chunk0;
layout(set = 0, binding = 1, std430) readonly buffer C1 { uint data[]; } chunk1;
layout(set = 0, binding = 2, std430) readonly buffer C2 { uint data[]; } chunk2;
layout(set = 0, binding = 3, std430) readonly buffer C3 { uint data[]; } chunk3;
layout(set = 0, binding = 4, std430) writeonly buffer Result { uint checks[16]; };
#define NEXTGI_ARENA_CHUNK_BYTES 128u
"""

const CHECK := """
void main() {
	uint lane = gl_LocalInvocationID.x;
	uint chunk = lane;
	uint primitive = 0u;
	NextGISurfaceRecord surface = NextGISurfaceRecord(12u, 0u, 1u, 0u);
	if (lane >= 8u) {
		chunk = 0u;
		switch (lane) {
			case 8u: primitive = 1u; break;
			case 9u: surface.index_offset = 120u; break;
			case 10u: surface.vertex_offset = 120u; break;
			case 11u: surface.index_offset = 60u; break; // Last vertex would cross the end.
			case 12u: surface.index_offset = 48u; break; // Vertex index wraps when multiplied.
			case 13u: surface.triangle_count = 0xFFFFFFFFu; primitive = 0x40000000u; break;
			case 14u: surface.flags = 128u | 2u; break;
			case 15u: chunk = 0xFFFFFFFFu; break;
		}
	}
	vec3 a, b, c;
	bool found = nextgi_arena_triangle(chunk, surface, primitive, surface.vertex_offset, a, b, c);
	bool expected = lane < 4u;
#ifdef NEXTGI_ARENA_TABLE
	expected = lane < 7u;
#endif
	bool ok = found == expected;
	if (found) {
		ok = ok && a == vec3(float(lane + 1u), 0.0, 0.0) && b == vec3(0.0, 2.0, 0.0) && c == vec3(0.0, 0.0, 3.0);
	}
	// Shadow geometry uses separate index and attribute chunks. The first
	// three pairs fit the direct bindings, the next four need the table.
	uint attr = (lane + 1u) % 7u;
	uvec2 index_stream = uvec2(lane, 80u);
	uvec2 attr_stream = uvec2(attr, 32u);
	primitive = 0u;
	if (lane >= 8u) {
		index_stream.x = 0u;
		attr_stream.x = 0u;
		switch (lane) {
			case 8u: index_stream.y = 120u; break;
			case 9u: primitive = 0x40000000u; break;
			case 10u: attr_stream.y = 0xFFFFFFF0u; break;
			case 11u: attr_stream.y = 40u; break;
			case 12u: attr_stream.x = 7u; break;
			case 13u: index_stream.y = 48u; break;
			case 14u: index_stream.y = 60u; break;
			case 15u: attr_stream.x = 0xFFFFFFFFu; break;
		}
	}
	vec2 uv;
	bool sampleable = nextgi_arena_shadow_uv(index_stream, attr_stream, primitive, vec2(0.125, 0.375), uv);
	bool shadow_expected = lane < 3u;
#ifdef NEXTGI_ARENA_TABLE
	shadow_expected = lane < 7u;
#endif
	ok = ok && sampleable == shadow_expected;
	if (sampleable) {
		// Header at byte 32 uses the triangle data above: minimum (0,0), extent (0,3).
		vec3 values = vec3(float(attr + 1u) / 255.0, 1.0, 0.0);
		float y = 3.0 * (0.5 * values[lane % 3u] + 0.125 * values[(lane + 1u) % 3u] + 0.375 * values[(lane + 2u) % 3u]);
		ok = ok && uv.x == 0.0 && abs(uv.y - y) < 0.00001;
	}
	checks[lane] = uint(ok);
}
"""


func _uniform(kind: RenderingDevice.UniformType, binding: int, id: RID) -> RDUniform:
	var u := RDUniform.new()
	u.uniform_type = kind
	u.binding = binding
	u.add_id(id)
	return u


func _exercise(rd: RenderingDevice, bindless: bool) -> bool:
	var root := ProjectSettings.globalize_path("res://../../servers/rendering/renderer_rd/shaders/environment")
	var source := RDShaderSource.new()
	source.source_compute = "#version 460\n"
	if bindless:
		source.source_compute += "#extension GL_EXT_nonuniform_qualifier : require\n#define NEXTGI_ARENA_TABLE\n"
	source.source_compute += FileAccess.get_file_as_string(root.path_join("nextgi_records_inc.glsl"))
	source.source_compute += INPUT + FileAccess.get_file_as_string(root.path_join("nextgi_arena_inc.glsl")) + CHECK
	var spirv := rd.shader_compile_spirv_from_source(source)
	if not spirv.compile_error_compute.is_empty():
		push_error(spirv.compile_error_compute)
		return false
	var shader := rd.shader_create_from_spirv(spirv)
	var buffers: Array[RID] = []
	var uniforms: Array[RDUniform] = []
	for i in range(7):
		var data := PackedInt32Array([0, 1, 2]).to_byte_array()
		data.append_array(PackedFloat32Array([i + 1.0, 0, 0, 0, 2, 0, 0, 0, 3]).to_byte_array())
		data.append_array(PackedInt32Array([0, 1, 0x40000000, 0, 1, 9]).to_byte_array())
		data.resize(128)
		# 32-byte header, then the packed UV at byte 8 of each 20-byte vertex.
		data.encode_u32(72, ((i + 1) * 257) << 16)
		data.encode_u32(92, 0xffff0000)
		data.encode_u32(112, 0)
		for v in 3:
			data.encode_u32(80 + 4 * v, (i + v) % 3)
		buffers.append(rd.storage_buffer_create(data.size(), data))
		if i < 4:
			uniforms.append(_uniform(RenderingDevice.UNIFORM_TYPE_STORAGE_BUFFER, i, buffers[i]))
	var expected := PackedInt32Array()
	expected.resize(16)
	var output := rd.storage_buffer_create(64, expected.to_byte_array())
	uniforms.append(_uniform(RenderingDevice.UNIFORM_TYPE_STORAGE_BUFFER, 4, output))
	var direct_set := rd.uniform_set_create(uniforms, shader, 0)
	var table := RID()
	var table_set := RID()
	var valid := true
	if bindless:
		table = rd.bindless_table_create(RenderingDevice.UNIFORM_TYPE_STORAGE_BUFFER, 4)
		var header := rd.storage_buffer_create(16, PackedInt32Array([7, 0, 0, 0]).to_byte_array())
		buffers.append(header)
		valid = rd.bindless_table_allocate(table, header) == 0
		for i in range(4, 7):
			if rd.bindless_table_allocate(table, buffers[i]) != i - 3:
				valid = false
		table_set = rd.uniform_set_create([_uniform(RenderingDevice.UNIFORM_TYPE_BINDLESS_TABLE, 0, table)], shader, 1)
	var pipeline := rd.compute_pipeline_create(shader)
	var list := rd.compute_list_begin()
	rd.compute_list_bind_compute_pipeline(list, pipeline)
	rd.compute_list_bind_uniform_set(list, direct_set, 0)
	if bindless:
		rd.compute_list_bind_uniform_set(list, table_set, 1)
	rd.compute_list_dispatch(list, 1, 1, 1)
	rd.compute_list_end()
	rd.submit()
	rd.sync()
	var checks := rd.buffer_get_data(output).to_int32_array()
	for id: RID in [pipeline, direct_set, table_set, table, output, shader]:
		if id.is_valid():
			rd.free_rid(id)
	for id in buffers:
		rd.free_rid(id)
	expected.fill(1)
	print("arena bindless=", bindless, " checks=", checks)
	return valid and checks == expected


func _initialize() -> void:
	var rd := RenderingServer.create_local_rendering_device()
	if rd == null or not rd.has_feature(RenderingDevice.SUPPORTS_BINDLESS):
		push_error("A local rendering device with bindless storage buffers is required.")
		if rd != null:
			rd.free()
		quit(1)
		return
	var direct := _exercise(rd, false)
	var bindless := _exercise(rd, true)
	rd.free()
	print("GODOTNEXT_RESULT " + JSON.stringify({"pass": direct and bindless, "direct": direct, "bindless": bindless}))
	quit(0 if direct and bindless else 1)

extends SceneTree

## Decode both banks through the same include as the raster and resolve passes.
## All 64 elements of two bricks sharing a cluster tag must read distinct records.

const BANK := 0x003FFFFF
const INDICES := [0, 1, 3355439, BANK - 1, BANK, BANK + 1, 6707607, 2 * BANK - 1]
const CHECK := """
layout(local_size_x = 64) in;
layout(set = 0, binding = 0, std430) readonly buffer Bricks { uint records[]; };
layout(set = 0, binding = 1, std430) readonly buffer Indices { uint indices[]; };
layout(set = 0, binding = 2, std430) writeonly buffer Output { uvec4 results[]; };

void main() {
	uint index = indices[gl_WorkGroupID.x];
	uint element = gl_LocalInvocationID.x;
	uint id = nextgeo_vis_pack_voxel_id(index, element);
	uint brick = nextgeo_vis_voxel_brick_from_id(id);
	uint tag = id >> 7u;
	bool valid = id != 0xffffffffu && nextgeo_vis_is_voxel(tag) && !nextgeo_vis_is_normal(tag) && !nextgeo_vis_is_patch(tag);
	uint value = valid && brick < NEXTGEO_VIS_VOXEL_MAX_COUNT ? records[brick] : 0u;
	results[gl_GlobalInvocationID.x] = uvec4(id, brick, id & 63u, value);
}
"""


func _check(rd: RenderingDevice) -> bool:
	var path := ProjectSettings.globalize_path("res://../../servers/rendering/renderer_rd/shaders/nextgeo/visibility_inc.glsl")
	var source := RDShaderSource.new()
	source.source_compute = "#version 450\n" + FileAccess.get_file_as_string(path) + "\n" + CHECK
	var spirv := rd.shader_compile_spirv_from_source(source)
	if not spirv.compile_error_compute.is_empty():
		push_error(spirv.compile_error_compute)
		return false
	var shader := rd.shader_create_from_spirv(spirv)
	var pipeline := rd.compute_pipeline_create(shader)
	var indices := PackedInt32Array(INDICES)
	var bricks := rd.storage_buffer_create(2 * BANK * 4)
	var inputs := rd.storage_buffer_create(indices.size() * 4, indices.to_byte_array())
	var output := rd.storage_buffer_create(indices.size() * 64 * 16)
	var buffers: Array[RID] = [bricks, inputs, output]
	var uniforms: Array[RDUniform] = []
	for i in buffers.size():
		var uniform := RDUniform.new()
		uniform.binding = i
		uniform.uniform_type = RenderingDevice.UNIFORM_TYPE_STORAGE_BUFFER
		uniform.add_id(buffers[i])
		uniforms.append(uniform)
	var descriptors := rd.uniform_set_create(uniforms, shader, 0)
	var passed := true
	for i in indices.size():
		if rd.buffer_update(bricks, indices[i] * 4, 4, PackedInt32Array([9000 + i]).to_byte_array()) != OK:
			passed = false
	var list := rd.compute_list_begin()
	rd.compute_list_bind_compute_pipeline(list, pipeline)
	rd.compute_list_bind_uniform_set(list, descriptors, 0)
	rd.compute_list_dispatch(list, indices.size(), 1, 1)
	rd.compute_list_end()
	rd.submit()
	rd.sync()
	var result := rd.buffer_get_data(output)
	for rid: RID in [pipeline, descriptors, shader]:
		rd.free_rid(rid)
	for buffer in buffers:
		rd.free_rid(buffer)
	if result.size() != indices.size() * 64 * 16:
		return false
	for i in indices.size():
		var index := indices[i]
		for element in 64:
			var offset := (i * 64 + element) * 16
			var id := ((0x01C00000 | (index % BANK)) << 7) | (64 if index >= BANK else 0) | element
			if result.decode_u32(offset) != id or result.decode_u32(offset + 4) != index or result.decode_u32(offset + 8) != element or result.decode_u32(offset + 12) != 9000 + i:
				print("Incorrect visible brick or element at ", index, ", ", element)
				return false
	return passed


func _initialize() -> void:
	var rd := RenderingServer.create_local_rendering_device()
	if rd == null:
		push_error("A local RenderingDevice is required")
		quit(1)
		return
	var passed := _check(rd)
	rd.free()
	print("GODOTNEXT_RESULT " + JSON.stringify({"pass": passed, "elements": INDICES.size() * 64}))
	quit(0 if passed else 1)

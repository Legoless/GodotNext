extends SceneTree

## A bright strip covering the same fraction of the frame must meter identically on all four edges.
## Run with --fixed-fps 30 --path godotnext/testbed --script res://tests/post_process/exposure_edges.gd.

var view: SubViewport
var material: ShaderMaterial


func _initialize() -> void:
	_run.call_deferred()


func _check(size: Vector2i, scale_factor: float) -> bool:
	view.size = size
	view.scaling_3d_mode = Viewport.SCALING_3D_MODE_TSR if scale_factor < 1.0 else Viewport.SCALING_3D_MODE_BILINEAR
	view.scaling_3d_scale = scale_factor
	var values := PackedInt32Array()
	for side in [0, 1, 2, 3, 4, 0]:
		material.set_shader_parameter("side", side)
		for frame in range(22):
			await RenderingServer.frame_post_draw
		var image := view.get_texture().get_image()
		if image == null or image.get_size() != size:
			return false
		values.append(roundi(image.get_pixel(size.x / 2, size.y / 2).r * 255.0))

	print("metering size=", size, " scale=", scale_factor, " center samples=", values)
	# At middle gray 0.18 the unlit center is sRGB 118. With 5% of the image
	# at 5.0, it becomes 0.18 * 0.1 / (0.95 * 0.1 + 0.05 * 5.0), or sRGB 65.
	for i in range(values.size()):
		var expected := 118 if i == 0 or i == 5 else 65
		if absi(values[i] - expected) > 2:
			return false
	return absi(values[1] - values[2]) <= 1 and absi(values[3] - values[4]) <= 1


func _run() -> void:
	view = SubViewport.new()
	view.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	view.world_3d = World3D.new()
	root.add_child(view)
	var camera := Camera3D.new()
	camera.projection = Camera3D.PROJECTION_ORTHOGONAL
	camera.size = 2.0
	view.add_child(camera)
	var environment := Environment.new()
	environment.tonemap_mode = Environment.TONE_MAPPER_LINEAR
	camera.environment = environment
	var attributes := CameraAttributesPractical.new()
	attributes.auto_exposure_enabled = true
	attributes.auto_exposure_min_sensitivity = 0.1
	attributes.auto_exposure_max_sensitivity = 20000.0
	attributes.auto_exposure_scale = 0.18
	attributes.auto_exposure_speed = 20.0
	camera.attributes = attributes
	camera.make_current()

	var mesh := MeshInstance3D.new()
	mesh.position = Vector3(0, 0, -1)
	var quad := QuadMesh.new()
	quad.size = Vector2(7, 4)
	mesh.mesh = quad
	material = ShaderMaterial.new()
	material.shader = Shader.new()
	material.shader.code = """
shader_type spatial;
render_mode unshaded, cull_disabled, fog_disabled;
uniform int side = 0;
void fragment() {
	vec2 uv = SCREEN_UV;
	bool bright = (side == 1 && uv.x < 0.05) || (side == 2 && uv.x > 0.95) ||
			(side == 3 && uv.y < 0.05) || (side == 4 && uv.y > 0.95);
	ALBEDO = vec3(bright ? 5.0 : 0.1);
	if (side == 5 && uv.x < 0.05) {
		ALBEDO = vec3(0.0);
	}
	if (side == 6 && uv.x < 0.5) {
		ALBEDO = vec3(0.4);
	}
}
"""
	mesh.material_override = material
	view.add_child(mesh)
	var native := await _check(Vector2i(3840, 2160), 1.0)
	var odd := await _check(Vector2i(641, 361), 1.0)
	var upscaled := await _check(Vector2i(1280, 720), 0.75)
	var passed := native and odd and upscaled
	view.queue_free()
	await process_frame
	print("GODOTNEXT_RESULT " + JSON.stringify({"pass": passed, "native": native, "odd": odd, "upscaled": upscaled}))
	quit(0 if passed else 1)

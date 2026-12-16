extends SceneTree

## A linear ramp in the sharpening filter's perceptual domain has no local
## detail at its center. Strong sharpening should leave the ramp unchanged
## and increase the contrast of small convex and concave features equally.

const SIZE := Vector2i(3840, 2160)
var _view: SubViewport
var _environment: Environment
var _failures: Array[String] = []


func _initialize() -> void:
	_run.call_deferred()


func _read(sharpen: float) -> Array[float]:
	_environment.tonemap_sharpen = sharpen
	for _frame in 6:
		await RenderingServer.frame_post_draw
	var image := _view.get_texture().get_image()
	var levels: Array[float] = []
	if image == null or image.get_size() != SIZE:
		_failures.append("Missing 4K sharpening readback")
		return levels
	for row in 4:
		var total := 0.0
		for i in 200:
			var pixel := image.get_pixel(328 + 16 * i, 270 + 540 * row)
			total += pixel.r
			if absf(pixel.r - pixel.g) > 0.005 or absf(pixel.r - pixel.b) > 0.005:
				_failures.append("Sharpening added color to a neutral ramp")
				return []
		levels.append(total * 255.0 / 200.0)
	return levels


func _run() -> void:
	_view = SubViewport.new()
	_view.world_3d = World3D.new()
	_view.size = SIZE
	_view.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	root.add_child(_view)
	var camera := Camera3D.new()
	camera.projection = Camera3D.PROJECTION_ORTHOGONAL
	camera.size = 2.0
	_view.add_child(camera)
	_environment = Environment.new()
	_environment.tonemap_mode = Environment.TONE_MAPPER_LINEAR
	camera.environment = _environment
	camera.make_current()
	var panel := MeshInstance3D.new()
	var quad := QuadMesh.new()
	quad.size = Vector2(7.0, 4.0)
	panel.mesh = quad
	panel.position.z = -1.0
	var material := ShaderMaterial.new()
	material.shader = Shader.new()
	material.shader.code = """
shader_type spatial;
render_mode unshaded, cull_disabled, fog_disabled;
void fragment() {
	float delta = mod(floor(FRAGCOORD.x), 16.0) - 8.0;
	int row = int(floor(SCREEN_UV.y * 4.0));
	float p = (row == 3 ? 0.32 : 0.18) + clamp(delta, -2.0, 2.0) * 0.03;
	if (delta == 0.0) {
		p += row == 1 ? 0.012 : (row == 2 ? -0.012 : 0.0);
	}
	ALBEDO = vec3(p / (1.0 - p));
}
"""
	panel.material_override = material
	_view.add_child(panel)
	var baseline := await _read(0.0)
	var results := {"off": baseline}
	for strength in [1.0, 1.5, 2.0]:
		var levels := await _read(strength)
		results[str(strength)] = levels
		if levels.size() == 4 and baseline.size() == 4:
			for i in [0, 3]:
				if absf(levels[i] - baseline[i]) > 1.5:
					_failures.append("Strength %.1f moved neutral ramp %d by %.2f levels" % [strength, i, levels[i] - baseline[i]])
			if levels[1] < baseline[1] + 1.0 or levels[2] > baseline[2] - 1.0:
				_failures.append("Strength %.1f did not increase both peaks and troughs" % strength)
	_view.queue_free()
	await process_frame
	print("GODOTNEXT_RESULT " + JSON.stringify({"pass": _failures.is_empty(), "levels": results, "failures": _failures}))
	quit(0 if _failures.is_empty() else 1)

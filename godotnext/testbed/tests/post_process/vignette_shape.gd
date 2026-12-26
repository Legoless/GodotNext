extends SceneTree

## The lens vignette darkens the light before white balance and grading, and falls off in circles on the screen. So a plain
## panel seen with the vignette looks like a panel whose own light falls off that way, seen without it. A vignette after
## the grade, or one stretched to the frame, does not.

const SIZES: Array[Vector2i] = [Vector2i(640, 360), Vector2i(360, 360), Vector2i(360, 640)]
const INTENSITY := 1.5
const MAX_LEVELS := 1.01
var _view: SubViewport
var _environment: Environment
var _material: ShaderMaterial
var _failures: Array[String] = []


func _initialize() -> void:
	_run.call_deferred()


func _read(p_lens: float, p_panel: float) -> Image:
	_environment.vignette_intensity = p_lens
	_material.set_shader_parameter("intensity", p_panel)
	for _frame in 6:
		await RenderingServer.frame_post_draw
	return _view.get_texture().get_image()


func _run() -> void:
	_view = SubViewport.new()
	_view.world_3d = World3D.new()
	_view.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	root.add_child(_view)
	var camera := Camera3D.new()
	camera.projection = Camera3D.PROJECTION_ORTHOGONAL
	camera.size = 2.0
	_view.add_child(camera)
	_environment = Environment.new()
	_environment.tonemap_mode = Environment.TONE_MAPPER_LINEAR
	_environment.white_balance_enabled = true
	_environment.white_balance_temperature = 5000.0
	_environment.color_grading_enabled = true
	_environment.color_grading_global_contrast = Color(1.6, 1.6, 1.6, 1.0)
	camera.environment = _environment
	camera.make_current()
	var panel := MeshInstance3D.new()
	var quad := QuadMesh.new()
	quad.size = Vector2(8.0, 8.0)
	panel.mesh = quad
	panel.position.z = -1.0
	_material = ShaderMaterial.new()
	_material.shader = Shader.new()
	_material.shader.code = """
shader_type spatial;
render_mode unshaded, cull_disabled, fog_disabled;
uniform float intensity = 0.0;
void fragment() {
	vec2 from_center = (FRAGCOORD.xy - 0.5 * VIEWPORT_SIZE) / max(VIEWPORT_SIZE.x, VIEWPORT_SIZE.y);
	float falloff = 1.0 / (1.0 + 1.4 * intensity * dot(from_center, from_center));
	ALBEDO = vec3(0.35) * falloff * falloff;
}
"""
	panel.material_override = _material
	_view.add_child(panel)
	var results := {}
	for size in SIZES:
		_view.size = size
		var plain := await _read(0.0, 0.0)
		var lens := await _read(INTENSITY, 0.0)
		var truth := await _read(0.0, INTENSITY)
		var label := "%dx%d" % [size.x, size.y]
		if lens == null or truth == null or lens.get_size() != size or truth.get_size() != size:
			_failures.append("%s: no image" % label)
			continue
		var worst := 0.0
		for y in range(2, size.y, 7):
			for x in range(2, size.x, 7):
				var a := lens.get_pixel(x, y)
				var b := truth.get_pixel(x, y)
				worst = maxf(worst, maxf(absf(a.r - b.r), maxf(absf(a.g - b.g), absf(a.b - b.b))) * 255.0)
		var edge := lens.get_pixel(2, size.y / 2).g * 255.0
		var open := plain.get_pixel(2, size.y / 2).g * 255.0
		results[label] = {"worst_levels": snappedf(worst, 0.01), "left_edge": snappedf(edge, 0.1), "left_edge_without": snappedf(open, 0.1)}
		if not worst <= MAX_LEVELS:
			_failures.append("%s: %.2f levels from light that falls off by itself" % [label, worst])
		# At the left edge of the wide and the square frame the falloff is the full one. If it is not visible, the test is empty.
		if size.x >= size.y and not edge < open - 20.0:
			_failures.append("%s: the vignette is missing" % label)
	_view.queue_free()
	await process_frame
	print("GODOTNEXT_RESULT " + JSON.stringify({"pass": _failures.is_empty(), "sizes": results, "failures": _failures}))
	quit(0 if _failures.is_empty() else 1)

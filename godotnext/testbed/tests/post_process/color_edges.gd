extends SceneTree

## Measure the color centroids of neutral lines on both axes at native 4K.
## Run with --fixed-fps 30 --path godotnext/testbed --script res://tests/post_process/color_edges.gd.

const SIZE := Vector2i(3840, 2160)
const RADIUS := 0.85

var _view: SubViewport
var _environment: Environment
var _failures: Array[String] = []
var _measurements := {}


func _initialize() -> void:
	_run.call_deferred()


func _centroid(image: Image, axis: int, offset: float) -> Vector3:
	var center := SIZE / 2
	var pixel := center
	var total := Vector3.ZERO
	var weighted := Vector3.ZERO
	var expected := float(center[axis]) * (1.0 + offset)
	for i in range(roundi(expected) - 24, roundi(expected) + 24):
		pixel[axis] = i
		var color := image.get_pixelv(pixel).srgb_to_linear()
		var rgb := Vector3(color.r, color.g, color.b)
		total += rgb
		weighted += rgb * (float(i) + 0.5 - expected)
	if minf(total.x, minf(total.y, total.z)) < 1.0:
		_failures.append("Missing neutral line on axis %d at %f" % [axis, offset])
		return Vector3.ZERO
	return weighted / total


func _measure(label: String, intensity: float, start: float, sharpen: float) -> void:
	_environment.chromatic_aberration_intensity = intensity
	_environment.chromatic_aberration_start_offset = start
	_environment.tonemap_sharpen = sharpen
	for _frame in 6:
		await RenderingServer.frame_post_draw
	var image := _view.get_texture().get_image()
	if image == null or image.get_size() != SIZE:
		_failures.append(label + " has no 4K readback")
		return
	var offsets := []
	for axis in 2:
		for side in [-1.0, 1.0]:
			var shift := _centroid(image, axis, side * RADIUS) * float(side)
			var expected := 0.0
			if start < RADIUS:
				expected = 0.5 * float(SIZE[axis]) * intensity * 0.01 * (RADIUS - start) / (1.0 - start)
			if absf(shift.x - expected) > 0.13 or absf(shift.y - 0.54 * expected) > 0.13 or absf(shift.z) > 0.08:
				_failures.append("%s axis %d side %d measured %s, expected %.3f red" % [label, axis, side, shift, expected])
			if _centroid(image, axis, side * 0.1).abs().length() > 0.1:
				_failures.append(label + " shifted a line inside the clear center")
			offsets.append([shift.x, shift.y, shift.z])
	_measurements[label] = offsets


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
	vec2 d = abs(SCREEN_UV - 0.5);
	vec2 delta = min(abs(d - 0.425), abs(d - 0.05)) * VIEWPORT_SIZE;
	float r = min(delta.x, delta.y);
	ALBEDO = vec3(0.7 * exp(-r * r / 18.0));
}
"""
	panel.material_override = material
	_view.add_child(panel)
	await _measure("off", 0.0, 0.25, 0.0)
	await _measure("subpixel", 0.05, 0.25, 0.0)
	await _measure("wide", 0.2, 0.25, 0.0)
	await _measure("sharpen", 0.2, 0.25, 0.3)
	await _measure("full_center", 0.2, 1.0, 0.0)
	_view.queue_free()
	await process_frame
	print("GODOTNEXT_RESULT " + JSON.stringify({"pass": _failures.is_empty(), "offsets": _measurements, "failures": _failures}))
	quit(0 if _failures.is_empty() else 1)

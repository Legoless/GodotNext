extends SceneTree

## A centered mesh stays inside the frustum as the camera rolls. At a fixed
## distance its cut must stay identical. An orthographic dolly must also
## preserve the cut, even though the view matrix changes.

var _results := {}
var _failures: Array[String] = []
var _camera: Camera3D


func _initialize() -> void:
	_run.call_deferred()


func _measure(label: String, roll: float, distance: float, orthographic: bool) -> void:
	_camera.position.z = distance
	_camera.rotation_degrees.z = roll
	_camera.projection = Camera3D.PROJECTION_ORTHOGONAL if orthographic else Camera3D.PROJECTION_PERSPECTIVE
	var first_frame := Engine.get_frames_drawn() + 8
	var last_frame := -1
	var last_hash := 0
	var stable := 0
	for _i in 180:
		await RenderingServer.frame_post_draw
		var stats := RenderingServer.virtual_geometry_get_debug_stats(root.get_viewport_rid())
		var frame := int(stats.get("render_frame", -1))
		if frame < first_frame or frame == last_frame or not stats.has("cut_match"):
			continue
		last_frame = frame
		if stats.get("page_streaming_pending", false):
			stable = 0
			continue
		var cut := int(stats["cut_hash"])
		stable = stable + 1 if cut == last_hash else 1
		last_hash = cut
		if stable >= 4:
			var count := int(stats["clusters"])
			_results[label] = {"clusters": count, "hash": str(cut)}
			if not stats["cut_match"] or int(stats["overflow"]) != 0 or count <= 0:
				_failures.append("%s has a missing, overflowing or mismatched GPU cut" % label)
			return
	_failures.append("%s did not produce a stable GPU cut" % label)


func _check_mesh(_instance: MeshInstance3D) -> void:
	await _measure("level", 0.0, 7.0, false)
	await _measure("rolled", 90.0, 7.0, false)
	await _measure("ortho", 0.0, 7.0, true)
	await _measure("dolly", 0.0, 700.0, true)
	if _results.get("level") != _results.get("rolled"):
		_failures.append("Camera roll changed the projected error")
	if _results.get("ortho") != _results.get("dolly"):
		_failures.append("Distance changed the orthographic cut")


func _run() -> void:
	ProjectSettings.set_setting("rendering/nextgeo/debug_stats", true)
	ProjectSettings.set_setting("rendering/nextgeo/debug_stats_interval", 1)
	ProjectSettings.set_setting("rendering/nextgeo/occlusion", false)
	ProjectSettings.set_setting("rendering/nextgeo/max_pixel_error", 1.0)
	var world := Node3D.new()
	root.add_child(world)
	_camera = Camera3D.new()
	_camera.fov = 60.0
	_camera.size = 6.0
	world.add_child(_camera)
	_camera.current = true
	var sphere := SphereMesh.new()
	sphere.radial_segments = 128
	sphere.rings = 64
	sphere.radius = 2.0
	sphere.height = 4.0
	sphere.material = StandardMaterial3D.new()
	var source := ImporterMesh.from_mesh(sphere)
	var path := "user://nextgeo_cut_projection_%d.ngm" % OS.get_process_id()
	var err := source.build_virtual_geometry(path)
	var mesh := source.get_mesh()
	if err != OK or mesh == null or mesh.virtual_geometry == null or mesh.virtual_geometry.dag_depth < 2:
		_failures.append("Could not build a multilevel test mesh (%d)" % err)
	else:
		var instance := MeshInstance3D.new()
		instance.mesh = mesh
		world.add_child(instance)
		await _check_mesh(instance)
	world.free()
	if FileAccess.file_exists(path):
		DirAccess.remove_absolute(ProjectSettings.globalize_path(path))
	_results["failures"] = _failures
	_results["pass"] = _failures.is_empty()
	print("GODOTNEXT_RESULT " + JSON.stringify(_results))
	quit(0 if _failures.is_empty() else 1)

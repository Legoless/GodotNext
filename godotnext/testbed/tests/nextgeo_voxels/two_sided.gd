extends SceneTree

## A flat two-sided surface keeps its front/back classification when it switches
## from triangles to voxels. Its shading normal should always face the camera.

var _failures: Array[String] = []
var _results := {}
var _panel: MeshInstance3D
var _camera: Camera3D


func _initialize() -> void:
	_run.call_deferred()


func _measure(label: String, voxels: bool, back: bool, ortho: bool, overlap: bool = false) -> void:
	ProjectSettings.set_setting("rendering/nextgeo/experimental/voxels", voxels)
	_panel.rotation.y = PI if back else 0.0
	_camera.projection = Camera3D.PROJECTION_ORTHOGONAL if ortho else Camera3D.PROJECTION_PERSPECTIVE
	var first_frame := Engine.get_frames_drawn() + 8
	var ready := 0
	var last_frame := -1
	for _i in 180:
		await RenderingServer.frame_post_draw
		var stats := RenderingServer.virtual_geometry_get_debug_stats(root.get_viewport_rid())
		var frame := int(stats.get("render_frame", -1))
		if frame < first_frame or frame == last_frame:
			continue
		last_frame = frame
		var bricks := int(stats.get("voxel_bricks", 0))
		var clusters := int(stats.get("clusters", 0))
		var route_ok := (bricks > 0) == voxels and (clusters > 0) == (not voxels or overlap)
		ready = ready + 1 if route_ok and int(stats.get("overflow", -1)) == 0 and not stats.get("page_streaming_pending", true) else 0
		if ready < 4:
			continue
		var image := root.get_texture().get_image()
		var center := image.get_size() / 2
		var samples := 0
		var wrong := 0
		for y in range(center.y - 32, center.y + 32):
			for x in range(center.x - 32, center.x + 32):
				var color := image.get_pixel(x, y)
				if maxf(color.r, maxf(color.g, color.b)) < 0.5:
					continue
				samples += 1
				if color.b > 0.5 or (color.r > color.g) != back:
					wrong += 1
		_results[label] = {"samples": samples, "wrong": wrong, "bricks": bricks, "clusters": clusters}
		if samples < 32 or wrong != 0:
			_failures.append("%s has %d incorrect sides or normals in %d samples" % [label, wrong, samples])
		if overlap and samples != 64 * 64:
			_failures.append("%s left holes in the center of the solid panel" % label)
		return
	_failures.append("%s did not reach the requested geometry path" % label)


func _run() -> void:
	ProjectSettings.set_setting("rendering/nextgeo/debug_stats", true)
	ProjectSettings.set_setting("rendering/nextgeo/debug_stats_interval", 1)
	ProjectSettings.set_setting("rendering/nextgeo/occlusion", false)
	ProjectSettings.set_setting("rendering/nextgeo/max_pixel_error", 3.0)
	root.use_taa = false
	root.msaa_3d = Viewport.MSAA_DISABLED
	root.scaling_3d_mode = Viewport.SCALING_3D_MODE_BILINEAR
	root.scaling_3d_scale = 1.0
	var world := Node3D.new()
	root.add_child(world)
	var sky := WorldEnvironment.new()
	sky.environment = Environment.new()
	sky.environment.background_mode = Environment.BG_COLOR
	sky.environment.background_color = Color.BLACK
	world.add_child(sky)
	var mat := ShaderMaterial.new()
	mat.shader = Shader.new()
	mat.shader.code = """
shader_type spatial;
render_mode cull_disabled, unshaded;
void fragment() {
	ALBEDO = NORMAL.z < 0.9 ? vec3(0.0, 0.0, 1.0) : (FRONT_FACING ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0));
}
"""
	var plane := PlaneMesh.new()
	plane.size = Vector2(4.0, 4.0)
	plane.orientation = PlaneMesh.FACE_Z
	plane.subdivide_width = 31
	plane.subdivide_depth = 31
	plane.material = mat
	var source := ImporterMesh.from_mesh(plane)
	var path := OS.get_user_data_dir().path_join("nextgeo_two_sided.ngm")
	var error := source.build_virtual_geometry(path, false, false, false, true)
	if error != OK or source.get_mesh().virtual_geometry == null or source.get_mesh().virtual_geometry.voxel_brick_count == 0:
		_failures.append("Could not build the voxel test panel")
	else:
		_panel = MeshInstance3D.new()
		_panel.mesh = source.get_mesh()
		world.add_child(_panel)
		_camera = Camera3D.new()
		_camera.fov = 60.0
		_camera.size = 135.0
		_camera.position.z = 117.0
		world.add_child(_camera)
		_camera.current = true
		await _measure("tri_front", false, false, false)
		await _measure("tri_back", false, true, false)
		await _measure("vox_front", true, false, false)
		await _measure("vox_back", true, true, false)
		await _measure("ortho_front", true, false, true)
		await _measure("ortho_back", true, true, true)
		# The panel's 0.6 m bricks project to 12.6 px. At a 3 px error
		# the transition occupies the last eighth of the 13.5 px limit.
		_camera.size = root.get_texture().get_height() / 21.0
		await _measure("transition_front", true, false, true, true)
		await _measure("transition_back", true, true, true, true)
	world.free()
	if FileAccess.file_exists(path):
		DirAccess.remove_absolute(path)
	_results["failures"] = _failures
	_results["pass"] = _failures.is_empty()
	print("GODOTNEXT_RESULT " + JSON.stringify(_results))
	quit(0 if _failures.is_empty() else 1)

extends SceneTree

## Exercise the renderer's motion blur with both native and upscaled TSR.
## Run with --fixed-fps 30 --path godotnext/testbed --script res://tests/post_process/motion_blur_tsr.gd.

const SIZE := Vector2i(640, 360)


func _initialize() -> void:
	_run.call_deferred()


func _plane(size: Vector2, position: Vector3, color: Color) -> MeshInstance3D:
	var mesh := QuadMesh.new()
	mesh.size = size
	var material := StandardMaterial3D.new()
	material.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED
	material.albedo_color = color
	var instance := MeshInstance3D.new()
	instance.mesh = mesh
	instance.material_override = material
	instance.position = position
	return instance


func _check(scale_factor: float) -> bool:
	var view := SubViewport.new()
	view.size = SIZE
	view.world_3d = World3D.new()
	view.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	view.scaling_3d_mode = Viewport.SCALING_3D_MODE_TSR
	view.scaling_3d_scale = scale_factor
	root.add_child(view)
	var camera := Camera3D.new()
	camera.fov = 65.0
	camera.environment = Environment.new()
	camera.environment.tonemap_mode = Environment.TONE_MAPPER_LINEAR
	camera.environment.motion_blur_enabled = true
	camera.environment.motion_blur_amount = 0.75
	camera.environment.motion_blur_max = 8.0
	camera.environment.motion_blur_sample_count = 63
	camera.environment.motion_blur_target_fps = 30.0
	view.add_child(camera)
	camera.make_current()
	view.add_child(_plane(Vector2(29, 20), Vector3(0, 0, -6), Color.BLUE))
	var foreground := _plane(Vector2(6, 5), Vector3(-3.48, 0, -2), Color.RED)
	view.add_child(foreground)

	# Warm up at rest. The edge then moves about 17 output pixels per frame.
	# Its shutter spans about 13 pixels. Red should decrease toward the blue
	# background without a second peak from temporal filtering.
	var passed := true
	var peak := 0
	var last_edges := PackedInt32Array()
	last_edges.resize(12)
	for frame in range(6):
		await process_frame
		await RenderingServer.frame_post_draw
	for frame in range(8):
		foreground.position.x += 0.12
		await process_frame
		await RenderingServer.frame_post_draw
		var image := view.get_texture().get_image()
		if image == null or image.get_size() != SIZE:
			passed = false
			break
		for line in range(12):
			var y := 72 + 18 * line
			var edge := 0
			var previous := 255
			var transition := 0
			for x in range(144, 496):
				var red := roundi(image.get_pixel(x, y).r * 255.0)
				peak = maxi(peak, red - previous)
				previous = red
				if red > 180:
					edge += 1
				if red > 48 and red < 239:
					transition += 1
			# Check both motion and width so an empty view or a disabled
			# blur cannot pass by producing a perfectly clean step.
			if transition < 6 or transition > 16:
				passed = false
			if frame > 0 and absi(edge - last_edges[line] - 17) > 3:
				passed = false
			last_edges[line] = edge

	view.queue_free()
	await process_frame
	await RenderingServer.frame_post_draw
	print("TSR scale=", scale_factor, " largest reversed red step=", peak)
	return passed and peak <= 5


func _run() -> void:
	var native := await _check(1.0)
	var upscaled := await _check(0.67)
	var passed := native and upscaled
	print("GODOTNEXT_RESULT " + JSON.stringify({"pass": passed, "native": native, "upscaled": upscaled}))
	quit(0 if passed else 1)

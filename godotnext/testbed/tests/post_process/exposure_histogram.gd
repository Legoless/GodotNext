extends "res://tests/post_process/exposure_edges.gd"

## Run on Forward+ with rendering/camera/auto_exposure/use_histogram enabled at startup.
## Reuse the native, odd-size and upscaled viewports from exposure_edges.gd.


func _check(size: Vector2i, scale_factor: float) -> bool:
	view.size = size
	view.scaling_3d_mode = Viewport.SCALING_3D_MODE_TSR if scale_factor < 1.0 else Viewport.SCALING_3D_MODE_BILINEAR
	view.scaling_3d_scale = scale_factor
	var values := PackedInt32Array()
	var passed := bool(ProjectSettings.get_setting("rendering/camera/auto_exposure/use_histogram", false))
	for side in [0, 1, 2, 3, 4, 5, 6, 0]:
		material.set_shader_parameter("side", side)
		for frame in range(22):
			await RenderingServer.frame_post_draw
		var image := view.get_texture().get_image()
		if image == null or image.get_size() != size:
			return false
		var value := roundi(image.get_pixel(3 * size.x / 4, size.y / 2).r * 255.0)
		values.append(value)
		# A 5% highlight or shadow is outside the retained range. The
		# half-bright case meters sqrt(0.1 * 0.4) = 0.2, giving sRGB 85.
		var expected := 85 if side == 6 else 118
		if absi(value - expected) > 2:
			passed = false
	print("histogram size=", size, " scale=", scale_factor, " samples=", values)
	return passed

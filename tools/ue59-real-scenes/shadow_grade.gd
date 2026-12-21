extends RefCounted

## Optional display-space grading control for matched camera experiments.
## Supply the same RGB black levels (0–255) for every frame in a take.

const WIDTH := 4096


static func make_image(levels: Vector3) -> Image:
	var image := Image.create_empty(WIDTH, 1, false, Image.FORMAT_RGBAF)
	var black := levels.clampf(0.0, 255.0)
	for i in WIDTH:
		# The lookup uses normalized texture coordinates. Sample at texel centers.
		var encoded := (i + 0.5) / WIDTH
		var color := Color.BLACK
		for channel in 3:
			# A smooth maximum retains gradients that a hard minimum would flatten.
			var floor_level := black[channel] / 255.0
			color[channel] = minf(1.0, pow(pow(encoded, 4.0) + pow(floor_level, 4.0), 0.25))
		image.set_pixel(i, 0, color)
	return image


static func apply(environment: Environment, levels: Vector3) -> void:
	environment.adjustment_color_correction = ImageTexture.create_from_image(make_image(levels))
	environment.adjustment_enabled = true

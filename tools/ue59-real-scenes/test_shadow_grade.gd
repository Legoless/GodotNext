extends SceneTree

const ShadowGrade = preload("shadow_grade.gd")


func _init() -> void:
	var levels := Vector3(16, 12, 8)
	var image := ShadowGrade.make_image(levels)
	var neutral := ShadowGrade.make_image(Vector3.ZERO)
	var previous := Color.BLACK
	for i in image.get_width():
		var encoded := (i + 0.5) / image.get_width()
		var color := image.get_pixel(i, 0)
		var original := neutral.get_pixel(i, 0)
		for channel in 3:
			if not is_equal_approx(original[channel], encoded):
				fail("Neutral curve changed the input", i)
				return
			if color[channel] < previous[channel] or color[channel] < encoded or color[channel] > 1.0:
				fail("Expected a bounded, monotonic lift", i)
				return
			if i == 0 and not is_equal_approx(color[channel], levels[channel] / 255.0):
				fail("Incorrect black level or channel order", i)
				return
			if encoded > 0.4 and color[channel] - encoded > 0.0001:
				fail("Changed midtones or highlights", i)
				return
		previous = color

	if image.get_pixel(192, 0).r <= image.get_pixel(128, 0).r:
		fail("Flattened distinct shadow levels below the red floor", 192)
		return
	var environment := Environment.new()
	ShadowGrade.apply(environment, levels)
	if not environment.adjustment_enabled or environment.adjustment_color_correction.get_width() != image.get_width():
		fail("Missing 1D correction texture", 0)
		return
	print("Shadow grade passed across ", image.get_width(), " texels.")
	quit()


func fail(message: String, index: int) -> void:
	push_error("%s at texel %d" % [message, index])
	quit(1)

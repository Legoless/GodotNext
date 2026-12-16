extends SceneTree

## Exercise the renderer's motion-blur reconstruction on depth discontinuities.
## Run with --path godotnext/testbed --script res://tests/post_process/motion_blur_edges.gd.

const SIZE := 64


func _texture(rd: RenderingDevice, image: Image, output: bool = false) -> RID:
	var format := RDTextureFormat.new()
	format.format = RenderingDevice.DATA_FORMAT_R16G16B16A16_SFLOAT
	format.width = image.get_width()
	format.height = image.get_height()
	format.usage_bits = RenderingDevice.TEXTURE_USAGE_SAMPLING_BIT
	if output:
		format.usage_bits = RenderingDevice.TEXTURE_USAGE_STORAGE_BIT | RenderingDevice.TEXTURE_USAGE_CAN_COPY_FROM_BIT
	return rd.texture_create(format, RDTextureView.new(), [image.get_data()])


func _check(rd: RenderingDevice, shader: RID, flags: int, taps: int = 19, span: float = 16.0, neighbor_span: float = 0.0, tangent: bool = false, resolved: bool = false) -> bool:
	var colors := Image.create_empty(SIZE, SIZE, false, Image.FORMAT_RGBAH)
	var depth := colors.duplicate() as Image
	var velocity := colors.duplicate() as Image
	var neighbor := Image.create_empty(4, 4, false, Image.FORMAT_RGBAH)
	# Four 16-pixel bands. A red foreground moves, a blue background moves, both
	# are static, then the blue foreground moves the other way. Depth is reversed Z.
	for y in range(SIZE):
		var band := y >> 4
		var motion: float = [1.0, 1.0, 0.0, -1.0][band] * span / SIZE
		for x in range(SIZE):
			var left := x < SIZE / 2
			var near_side := left != (band == 3)
			var moving := left if band == 0 else not left
			colors.set_pixel(x, y, Color(1, 0, 0, 0.5) if left else Color(0, 0, 1, 0.5))
			depth.set_pixel(x, y, Color(0.85 if near_side else 0.05, 0, 0))
			var speed := motion if moving else 0.0
			velocity.set_pixel(x, y, Color(0, speed, 0) if tangent else Color(speed, 0, 0))
			neighbor.set_pixel(x >> 4, band, Color(neighbor_span / SIZE if neighbor_span > 0.0 else motion, 0, 0))

	var unfiltered := colors.duplicate() as Image
	if resolved:
		# The temporal filter carried foreground color across the edge by
		# two pixels. The slower background still has its original depth.
		for y in range(SIZE):
			var band := y >> 4
			if band == 0 or band == 3:
				for i in range(2):
					var x := 32 + i if band == 0 else 31 - i
					var near_color := Color(1, 0, 0, 0.5) if band == 0 else Color(0, 0, 1, 0.5)
					colors.set_pixel(x, y, colors.get_pixel(x, y).lerp(near_color, 0.6 if i == 0 else 0.2))

	var state := RDSamplerState.new()
	var nearest := rd.sampler_create(state)
	state.min_filter = RenderingDevice.SAMPLER_FILTER_LINEAR
	state.mag_filter = RenderingDevice.SAMPLER_FILTER_LINEAR
	var linear := rd.sampler_create(state)
	var textures: Array[RID] = [_texture(rd, colors), _texture(rd, depth), _texture(rd, velocity), _texture(rd, neighbor), _texture(rd, colors, true), _texture(rd, unfiltered)]
	var uniforms: Array[RDUniform] = []
	for binding in range(textures.size()):
		var u := RDUniform.new()
		u.binding = binding
		if binding == 4:
			u.uniform_type = RenderingDevice.UNIFORM_TYPE_IMAGE
		else:
			u.uniform_type = RenderingDevice.UNIFORM_TYPE_SAMPLER_WITH_TEXTURE
			u.add_id(linear if binding == 0 else nearest)
		u.add_id(textures[binding])
		uniforms.append(u)
	var descriptors := rd.uniform_set_create(uniforms, shader, 0)
	var pipeline := rd.compute_pipeline_create(shader)
	var params := PackedInt32Array([SIZE, SIZE, 4, 4]).to_byte_array()
	params.append_array(PackedFloat32Array([1.0, 0.5, 0.1, 100.0]).to_byte_array())
	params.append_array(PackedInt32Array([flags | (4 if resolved else 0), 0, taps, 16]).to_byte_array())
	var list := rd.compute_list_begin()
	rd.compute_list_bind_compute_pipeline(list, pipeline)
	rd.compute_list_bind_uniform_set(list, descriptors, 0)
	rd.compute_list_set_push_constant(list, params, params.size())
	rd.compute_list_dispatch(list, 8, 8, 1)
	rd.compute_list_end()
	rd.submit()
	rd.sync()
	var data := rd.texture_get_data(textures[4], 0)
	for rid: RID in [pipeline, descriptors, nearest, linear]:
		rd.free_rid(rid)
	for texture in textures:
		rd.free_rid(texture)
	if data.size() != SIZE * SIZE * 8:
		return false
	var result := Image.create_from_data(SIZE, SIZE, false, Image.FORMAT_RGBAH, data)
	var passed := true
	var moving_sum := 0.0
	var moving_count := 0
	for y in range(SIZE):
		var band := y >> 4
		var crosses := (flags & 2) == 0 and not tangent and band in [0, 3]
		# A stationary occluder must stay sharp. When the nearer object moves,
		# its silhouette sweeps over pixels on both sides of the depth edge.
		for x in [29, 34]:
			var c := result.get_pixel(x, y)
			var other := c.b if x < 32 else c.r
			var valid := is_finite(c.r) and is_finite(c.b) and is_finite(c.a) and absf(c.a - 0.5) <= 0.001 and absf(c.r + c.b - 1.0) <= 0.002
			# The edge is 2.5 pixels from either sample. More taps should
			# reduce coverage error even on a three times longer sweep.
			var expected := (0.5 * span - 2.5) / span if crosses else 0.0
			var tolerance := 0.025 if taps == 63 else 0.09
			if neighbor_span > span:
				# At most one sample can straddle the edge. Also check the
				# combined exposure across the different sampling offsets.
				tolerance = 0.04 if taps == 63 else 0.125
				if crosses:
					moving_sum += other
					moving_count += 1
			if not valid or absf(other - expected) > (tolerance if crosses else 0.002):
				print("edge mismatch at ", Vector2i(x, y), " flags=", flags, " color=", c)
				passed = false
		if resolved and band in [0, 3]:
			for i in range(2):
				var x := 32 + i if band == 0 else 31 - i
				var c := result.get_pixel(x, y)
				var amount := c.r if band == 0 else c.b
				var expected := 0.5 - (float(i) + 0.5) / span
				if (flags & 2) != 0:
					expected = 0.6 if i == 0 else 0.2
				if not is_finite(amount) or absf(amount - expected) > 0.055:
					print("receiver mismatch at ", Vector2i(x, y), " flags=", flags, " color=", c)
					passed = false
		if y % 16 == 8:
			print("flags=", flags, " neighbor=", neighbor_span, " tangent=", tangent, " taps=", taps, " band=", band, " left blue=", result.get_pixel(29, y).b, " right red=", result.get_pixel(34, y).r)
	if moving_count > 0:
		var expected := (0.5 * span - 2.5) / span
		var mean := moving_sum / moving_count
		if absf(mean - expected) > 0.04:
			print("exposure mismatch at ", taps, " taps. Expected ", expected, ", got ", mean)
			passed = false
	return passed


func _check_velocity(rd: RenderingDevice, code: String) -> bool:
	# A 6.25% radius spans 16 pixels at this width on either axis. Max
	# selection must use pixel speeds even on a non-square viewport.
	var velocities := Image.create_empty(128, 64, false, Image.FORMAT_RGBAH)
	velocities.set_pixel(0, 0, Color(12.0 / 128, 0, 0))
	velocities.set_pixel(16, 0, Color(0, 8.0 / 64, 0))
	velocities.set_pixel(48, 0, Color(14.0 / 128, 0, 0))
	velocities.set_pixel(51, 2, Color(0, 9.0 / 64, 0))
	velocities.set_pixel(80, 0, Color(48.0 / 128, 0, 0))
	velocities.set_pixel(112, 0, Color(0, -48.0 / 64, 0))
	var tiles := {Vector2i(3, 0): Vector2(14, 0), Vector2i(5, 0): Vector2(16, 0), Vector2i(7, 0): Vector2(0, -16)}
	var neighbors := {Vector2i(1, 0): Vector2(12, 0)}
	var passed := _check_tiles(rd, code, velocities, 16, 0.0625, tiles, neighbors)

	# A 46-pixel radius reaches the third tile along the direction of
	# travel, but cannot move a horizontal edge into a different row.
	velocities.fill(Color.BLACK)
	velocities.set_pixel(15, 0, Color(92.0 / 128, 0, 0))
	velocities.set_pixel(64, 15, Color(0, -94.0 / 64, 0))
	tiles = {Vector2i(0, 0): Vector2(92, 0), Vector2i(4, 0): Vector2(0, -94)}
	neighbors = tiles.duplicate()
	neighbors[Vector2i(3, 0)] = Vector2(92, 0)
	neighbors[Vector2i(4, 3)] = Vector2(0, -94)
	neighbors[Vector2i(0, 1)] = Vector2.ZERO
	neighbors[Vector2i(5, 1)] = Vector2.ZERO
	if not _check_tiles(rd, code, velocities, 16, 0.375, tiles, neighbors):
		passed = false

	# The last 8x8 block of a 24-pixel tile and the last pixel of a
	# partial tile both contribute. The diagonal must miss its off-axis neighbor.
	velocities = Image.create_empty(4096, 128, false, Image.FORMAT_RGBAH)
	velocities.set_pixel(23, 23, Color(128.0 / 4096, 0, 0))
	velocities.set_pixel(4095, 127, Color(240.0 / 4096, 192.0 / 128, 0))
	tiles = {Vector2i(0, 0): Vector2(128, 0), Vector2i(170, 5): Vector2(240, 192)}
	neighbors = {Vector2i(3, 0): Vector2(128, 0), Vector2i(165, 1): Vector2(240, 192), Vector2i(166, 5): Vector2.ZERO}
	if not _check_tiles(rd, code, velocities, 24, 0.05, tiles, neighbors):
		passed = false
	return passed


func _check_tiles(rd: RenderingDevice, code: String, velocities: Image, extent: int, radius: float, tiles: Dictionary, neighbors: Dictionary) -> bool:
	var size := velocities.get_size()
	var grid := Vector2i(ceili(float(size.x) / extent), ceili(float(size.y) / extent))
	var params := PackedInt32Array([size.x, size.y, grid.x, grid.y]).to_byte_array()
	params.append_array(PackedFloat32Array([1.0, radius, 0.1, 100.0]).to_byte_array())
	params.append_array(PackedInt32Array([0, 0, 19, extent]).to_byte_array())
	var format := RDTextureFormat.new()
	format.format = RenderingDevice.DATA_FORMAT_R16G16_SFLOAT
	format.width = grid.x
	format.height = grid.y
	format.usage_bits = RenderingDevice.TEXTURE_USAGE_SAMPLING_BIT | RenderingDevice.TEXTURE_USAGE_STORAGE_BIT | RenderingDevice.TEXTURE_USAGE_CAN_COPY_FROM_BIT
	var input := _texture(rd, velocities)
	var sampler := rd.sampler_create(RDSamplerState.new())
	var passed := true
	for mode in ["MODE_TILE_MAX", "MODE_NEIGHBOR_MAX"]:
		var source := RDShaderSource.new()
		source.source_compute = code.replace("#VERSION_DEFINES", "#define " + mode)
		var spirv := rd.shader_compile_spirv_from_source(source)
		if not spirv.compile_error_compute.is_empty():
			push_error(spirv.compile_error_compute)
			passed = false
			break
		var shader := rd.shader_create_from_spirv(spirv)
		var output := rd.texture_create(format, RDTextureView.new())
		var src := RDUniform.new()
		src.uniform_type = RenderingDevice.UNIFORM_TYPE_SAMPLER_WITH_TEXTURE
		src.binding = 0
		src.add_id(sampler)
		src.add_id(input)
		var dst := RDUniform.new()
		dst.uniform_type = RenderingDevice.UNIFORM_TYPE_IMAGE
		dst.binding = 1
		dst.add_id(output)
		var descriptors := rd.uniform_set_create([src, dst], shader, 0)
		var pipeline := rd.compute_pipeline_create(shader)
		var list := rd.compute_list_begin()
		rd.compute_list_bind_compute_pipeline(list, pipeline)
		rd.compute_list_bind_uniform_set(list, descriptors, 0)
		rd.compute_list_set_push_constant(list, params, params.size())
		if mode == "MODE_TILE_MAX":
			rd.compute_list_dispatch(list, grid.x, grid.y, 1)
		else:
			rd.compute_list_dispatch(list, ceili(grid.x / 8.0), ceili(grid.y / 8.0), 1)
		rd.compute_list_end()
		rd.submit()
		rd.sync()
		var values := rd.texture_get_data(output, 0)
		for rid: RID in [pipeline, descriptors, shader, input]:
			rd.free_rid(rid)
		input = output
		if values.size() != grid.x * grid.y * 4:
			passed = false
			break
		var image := Image.create_from_data(grid.x, grid.y, false, Image.FORMAT_RGH, values)
		var expected := tiles if mode == "MODE_TILE_MAX" else neighbors
		for tile in expected:
			var color := image.get_pixelv(tile)
			var actual := Vector2(color.r * size.x, color.g * size.y)
			if not actual.is_equal_approx(expected[tile]):
				print(mode, " tile ", tile, " got ", actual, " expected ", expected[tile])
				passed = false
	rd.free_rid(input)
	rd.free_rid(sampler)
	return passed


func _initialize() -> void:
	var path := ProjectSettings.globalize_path("res://../../servers/rendering/renderer_rd/shaders/effects/motion_blur.glsl")
	var code := FileAccess.get_file_as_string(path).replace("#[compute]", "")
	var source := RDShaderSource.new()
	source.source_compute = code.replace("#VERSION_DEFINES", "#define MODE_RECONSTRUCT")
	var rd := RenderingServer.create_local_rendering_device()
	if rd == null:
		push_error("A local RenderingDevice is required")
		quit(1)
		return
	var spirv := rd.shader_compile_spirv_from_source(source)
	if not spirv.compile_error_compute.is_empty():
		push_error(spirv.compile_error_compute)
		rd.free()
		quit(1)
		return
	var shader := rd.shader_create_from_spirv(spirv)
	var passed := _check_velocity(rd, code)
	for flags in [0, 1, 2]: # Perspective, orthographic, temporal reset.
		if not _check(rd, shader, flags):
			passed = false
		if not _check(rd, shader, flags, 63, 48.0):
			passed = false
		# A different object has three times the local speed. The 16 px
		# foreground sweep must retain its exposure. Motion parallel to
		# the edge must leave the background sharp.
		if not _check(rd, shader, flags, 63, 16.0, 0.0, false, true):
			passed = false
		for count in [13, 19, 63]:
			if not _check(rd, shader, flags, count, 16.0, 48.0):
				passed = false
			if not _check(rd, shader, flags, count, 16.0, 48.0, true):
				passed = false
	rd.free_rid(shader)
	rd.free()
	print("GODOTNEXT_RESULT " + JSON.stringify({"pass": passed}))
	quit(0 if passed else 1)

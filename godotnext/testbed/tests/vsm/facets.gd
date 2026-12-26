extends Node3D

## The sun's shadow edge on smooth surfaces made of flat triangles, in the virtual shadow mask pass (#222;
## vsm_smrt_dir_facet() and mask_nearby_normal(); docs/godotnext/source-log/vsm.md, "Triangles at the
## shadow edge"). The unit tests cover the CPU model; this renders the shader's copy.
##
## Every case is a shape that does not change along Z, lit by a sun whose shadow map is turned 0.31 rad
## against it, with shadow texels 8 pixels wide (a resolution bias of 3). An image row then shows one
## place of the shape's outline, and what changes along the row is the texels of the shadow map. Each
## case is drawn once with the shape casting no shadow and once with it casting; s is the second over the
## first (1 lit, 0 shadowed), averaged over FRAMES frames, since the mask pass jitters every frame.
## - Cylinders of 48 flat sides whose edge of light falls between a side that just faces the sun and one
##   that just faces away. Their normals are the smooth ones, turned 20 degrees to the sun so that both
##   sides show their shadow. On the side that faces away the texels must not show (spread), and the two
##   sides must not either (step). Drawn at a normal size with an orthogonal and a perspective camera, off
##   the axis of an orthogonal camera that is close to it, with pixels of 0.12 mm, and almost along its
##   length (4 degrees off it), as flat ground is seen far away. Once more with normals turned 70 degrees, as
##   on some scanned rocks: they face the sun all the way around the edge.
## - A card that leans 15 degrees away from the sun with normals straight up, as grass and leaves have: its
##   shaded side must be nearly dark. When it casts no shadow it must be as bright as without shadows (uncast),
##   also with something that casts one 10 texels behind it (uncast_near).
## - Upright cards 2 to 9 pixels tall on flat ground seen at 14 degrees, with the ground's normals and shadow
##   texels of half a pixel (the finest there are). The sun is behind them: they must be dark. The top row of pixels, whose
##   upper neighbors are the ground far behind, gets some light where the shadow texel shows that ground.
## - Sunlit blades 1.2 pixels tall in front of a wall that faces away from the sun and is seen at 14 degrees: they
##   must stay lit. The pixels around them are the wall's, further back row by row.
## - A box in a low sun: its roof must stay lit up to the edge it shares with a shaded wall.
## - A ridge of 38 degrees between a side that faces the sun (N.L 0.35) and one that faces away: the lit side must
##   not darken toward the ridge.
##
## Prints one "GODOTNEXT_RESULT <json>" line and exits 0 on pass, 1 on failure.
## User arguments: --out=<dir> (saves each case's s as <case>.exr).

const SceneArgs = preload("res://scenes/scene_args.gd")

const SIZE := 640
const SETTLE_FRAMES := 16
const FRAMES := 48
const TEXEL_PIXELS := 8.0
const PIXEL := 1.03 / TEXEL_PIXELS # In texels; not on the limit between two shadow resolutions.
const TURN := 0.31
const SIDES := 48
const RADIUS := 40.3 # Texels.
const STEP := TAU / SIDES
# The middle of the first side that faces away, as an angle from +X to +Y. The next one is at 0.99 degrees.
const AWAY := -0.11362
const GRASS_VIEW := 0.25
const GRASS_PIXELS: Array[int] = [2, 3, 4, 5, 6, 9]
const BLADES: Array[Vector2i] = [Vector2i(5, 30), Vector2i(20, 100), Vector2i(60, 300)] # The row, and pixels to the wall.
const CASES: Array[Dictionary] = [
	{"name": "cylinder", "shape": "cylinder", "texel": 0.015625, "view": -0.05, "distance": 60.0},
	{"name": "cylinder_perspective", "shape": "cylinder", "texel": 0.015625, "view": -0.05, "distance": 120.0, "perspective": true},
	{"name": "cylinder_orthogonal_close", "shape": "cylinder", "texel": 0.015625, "view": -0.9, "distance": 17.0, "lift": -22.0},
	{"name": "cylinder_bent_normals", "shape": "cylinder", "texel": 0.015625, "view": -0.05, "distance": 60.0, "bend": 70.0},
	{"name": "cylinder_small_pixels", "shape": "cylinder", "texel": 0.0009765625, "view": -0.05, "distance": 60.0},
	{"name": "cylinder_grazing", "shape": "cylinder", "texel": 0.015625, "view": -0.05, "graze": 0.07, "distance": 857.0, "far": 1600.0},
	{"name": "card", "shape": "card", "texel": 0.015625, "view": 0.5236, "distance": 60.0},
	{"name": "roof", "shape": "box", "texel": 0.015625, "view": 0.7854, "distance": 60.0},
	{"name": "ridge", "shape": "ridge", "texel": 0.015625, "view": 0.0, "distance": 60.0},
	{"name": "blades", "shape": "blades", "texel": 0.015625, "view": GRASS_VIEW, "distance": 60.0, "resolution_bias": -2.0},
	{"name": "grass", "shape": "grass", "texel": 0.015625, "view": GRASS_VIEW, "distance": 20.0, "resolution_bias": -2.0},
]
const SUNS := {
	"cylinder": Vector3(0.0, 1.0, 0.0),
	"card": Vector3(-0.70710678, 0.70710678, 0.0),
	"box": Vector3(-0.98480775, 0.17364818, 0.0),
	"ridge": Vector3(0.0, 1.0, 0.0),
	"grass": Vector3(-0.70710678, 0.70710678, 0.0),
	"blades": Vector3(0.8479983, -0.5299989, 0.0),
}

var _out := ""
var _viewport: SubViewport
var _camera: Camera3D
var _shape: MeshInstance3D
var _light: DirectionalLight3D
var _points := PackedVector2Array() # The outline, in texels.
var _failures := PackedStringArray()
var _result := {}


func _ready() -> void:
	_out = SceneArgs.value("--out", "")
	_result["driver"] = RenderingServer.get_current_rendering_driver_name()
	_result["device"] = RenderingServer.get_video_adapter_name()
	for quality in ["low", "medium", "high", "epic"]:
		ProjectSettings.set_setting("rendering/lights_and_shadows/virtual_shadows/resolution_lod_bias_directional." + quality, 0)
	ProjectSettings.set_setting("rendering/lights_and_shadows/virtual_shadows/smrt_rays_directional", 8)
	ProjectSettings.set_setting("rendering/lights_and_shadows/virtual_shadows/smrt_steps", 6)
	_run.call_deferred()


func _build_scene() -> void:
	var environment := Environment.new()
	environment.background_mode = Environment.BG_COLOR
	environment.background_color = Color.BLACK
	environment.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	environment.ambient_light_color = Color.BLACK
	environment.ambient_light_energy = 0.0
	environment.reflected_light_source = Environment.REFLECTION_SOURCE_DISABLED
	environment.tonemap_mode = Environment.TONE_MAPPER_LINEAR
	var world := WorldEnvironment.new()
	world.environment = environment
	add_child(world)
	_viewport = SubViewport.new()
	_viewport.size = Vector2i(SIZE, SIZE)
	_viewport.use_hdr_2d = true
	_viewport.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	_viewport.use_taa = true # A new jitter every frame.
	add_child(_viewport)
	_camera = Camera3D.new()
	_viewport.add_child(_camera)
	_camera.current = true


func _run() -> void:
	_build_scene()
	await _frames(4)
	var cases := {}
	for case: Dictionary in CASES:
		cases[case.name] = await _run_case(case)
	_result["cases"] = cases
	_check(cases)
	_result["failures"] = _failures
	_result["pass"] = _failures.is_empty()
	print("GODOTNEXT_RESULT " + JSON.stringify(_result))
	get_tree().quit(0 if _failures.is_empty() else 1)


func _frames(p_count: int) -> void:
	for i in p_count:
		await RenderingServer.frame_post_draw


# The outline as points in texels and, for every segment, its two normals.
func _outline(p_shape: String, p_bend: float) -> Array:
	var points := PackedVector2Array()
	var normals := PackedVector2Array()
	match p_shape:
		"cylinder":
			for i in SIDES:
				var from := AWAY + (i - SIDES / 2.0 - 0.5) * STEP
				points.append(Vector2.from_angle(from) * RADIUS)
				points.append(Vector2.from_angle(from + STEP) * RADIUS)
				normals.append(_bent(from, p_bend))
				normals.append(_bent(from + STEP, p_bend))
		"card":
			# Its visible side faces 30 degrees up, away from the sun.
			var along := Vector2.from_angle(PI / 6.0 + PI / 2.0) * 30.0
			points.append_array([-along, along])
			normals.append_array([Vector2(0.0, 1.0), Vector2(0.0, 1.0)])
		"box":
			var corners := [Vector2(0.0, -60.0), Vector2.ZERO, Vector2(-60.0, 0.0), Vector2(-60.0, -60.0)]
			for i in 4:
				var from: Vector2 = corners[i]
				var to: Vector2 = corners[(i + 1) % 4]
				var normal := (to - from).normalized()
				normal = Vector2(normal.y, -normal.x)
				points.append_array([from, to])
				normals.append_array([normal, normal])
		"ridge":
			# The side that faces away from the sun, up to the ridge, and the lit one above it.
			var away := Vector2.from_angle(asin(-0.3))
			var lit := Vector2.from_angle(asin(0.35))
			points.append_array([Vector2(away.y, -away.x) * 60.0, Vector2.ZERO, Vector2.ZERO, Vector2(-lit.y, lit.x) * 60.0])
			normals.append_array([away, away, lit, lit])
		"blades":
			points.append_array([Vector2.ZERO, Vector2(-300.0, 0.0)])
			normals.append_array([Vector2(0.0, 1.0), Vector2(0.0, 1.0)])
			var back := Vector2.from_angle(GRASS_VIEW)
			for blade in BLADES:
				# A tenth of a pixel past its row of pixels on both sides.
				var from := Vector2(-(blade.x - 0.1) * PIXEL / sin(GRASS_VIEW), 0.0) + back * blade.y * PIXEL
				points.append_array([from, from + Vector2(-back.y, back.x) * 1.2 * PIXEL])
				normals.append_array([back, back])
		"grass":
			points.append_array([Vector2(100.0, 0.0), Vector2(-300.0, 0.0)])
			for i in GRASS_PIXELS.size():
				# The card's foot and top lie between two rows of pixels.
				var foot := Vector2(-(10.0 + 12.0 * i) * PIXEL / sin(GRASS_VIEW), 0.0)
				points.append_array([foot, foot + Vector2(0.0, GRASS_PIXELS[i] * PIXEL / cos(GRASS_VIEW))])
			for i in points.size():
				normals.append(Vector2(0.0, 1.0))
	return [points, normals]


# The cylinder's smooth normal at an angle, turned to the sun (+Y) by p_bend degrees at most.
func _bent(p_angle: float, p_bend: float) -> Vector2:
	var to_sun := wrapf(PI / 2.0 - p_angle, -PI, PI)
	return Vector2.from_angle(p_angle + clampf(to_sun, -deg_to_rad(p_bend), deg_to_rad(p_bend)))


func _build_shape(p_case: Dictionary) -> void:
	var outline := _outline(p_case.shape, float(p_case.get("bend", 20.0)))
	_points = outline[0]
	var normals: PackedVector2Array = outline[1]
	var texel := float(p_case.texel)
	var half := 0.5 * float(p_case.get("far", 400.0)) * texel
	var tool := SurfaceTool.new()
	tool.begin(Mesh.PRIMITIVE_TRIANGLES)
	for i in range(0, _points.size(), 2):
		var a := _points[i] * texel
		var b := _points[i + 1] * texel
		var corners := [Vector3(a.x, a.y, -half), Vector3(b.x, b.y, -half), Vector3(b.x, b.y, half), Vector3(a.x, a.y, half)]
		for k: int in [0, 2, 1, 0, 3, 2]:
			var normal := normals[i + (0 if k == 0 or k == 3 else 1)]
			tool.set_normal(Vector3(normal.x, normal.y, 0.0))
			tool.add_vertex(corners[k])
	var white := StandardMaterial3D.new()
	white.albedo_color = Color.WHITE
	white.roughness = 1.0
	white.metallic_specular = 0.0
	if _shape != null:
		remove_child(_shape)
		_shape.queue_free()
	_shape = MeshInstance3D.new()
	_shape.mesh = tool.commit()
	_shape.material_override = white
	add_child(_shape)


# A new light has new virtual maps, drawn with the casters it finds.
func _new_sun(p_case: Dictionary) -> void:
	if _light != null:
		remove_child(_light)
		_light.queue_free()
	_light = DirectionalLight3D.new()
	_light.directional_shadow_mode = DirectionalLight3D.SHADOW_ORTHOGONAL
	_light.directional_shadow_max_distance = 1.75 * float(p_case.get("far", 400.0)) * float(p_case.texel)
	_light.light_angular_distance = 0.53
	_light.shadow_enabled = true
	_light.shadow_resolution_bias = float(p_case.get("resolution_bias", 3.0))
	add_child(_light)
	var to_sun: Vector3 = SUNS[p_case.shape]
	_light.basis = Basis.looking_at(-to_sun, Vector3(0.0, 0.0, 1.0).rotated(to_sun, TURN))


# Where the image's rows look: from a point (Vector2, in texels) along a direction.
func _row_ray(p_case: Dictionary, p_row: int) -> Array:
	var view := float(p_case.view)
	var back := Vector2.from_angle(view)
	var up := Vector2(-back.y, back.x)
	var target := up * float(p_case.get("lift", 0.0)) + (Vector2(RADIUS, 0.0) if p_case.shape == "cylinder" else Vector2.ZERO)
	var from := target + back * float(p_case.distance)
	var height := (0.5 * SIZE - p_row - 0.5) * PIXEL
	if p_case.get("perspective", false):
		return [from, (target + up * height - from).normalized()]
	return [from + up * height, -back]


func _place_camera(p_case: Dictionary) -> void:
	var texel := float(p_case.texel)
	var back := Vector2.from_angle(float(p_case.view))
	var from: Vector2 = (_row_ray(p_case, 0)[0] + _row_ray(p_case, SIZE - 1)[0]) * 0.5
	_camera.near = texel
	_camera.far = float(p_case.get("far", 400.0)) * texel
	if p_case.get("perspective", false):
		_camera.projection = Camera3D.PROJECTION_PERSPECTIVE
		_camera.fov = rad_to_deg(2.0 * atan(0.5 * SIZE * PIXEL / float(p_case.distance)))
	else:
		_camera.projection = Camera3D.PROJECTION_ORTHOGONAL
		_camera.size = SIZE * PIXEL * texel
	var away := Vector3(back.x, back.y, 0.0)
	var place := Vector3(from.x, from.y, 0.0)
	if p_case.has("graze"): # Tilted to look along Z. A row still shows one place of the outline.
		var tilted := away * sin(float(p_case.graze)) + Vector3(0.0, 0.0, cos(float(p_case.graze)))
		place += (tilted - away) * float(p_case.distance)
		away = tilted
	_camera.transform = Transform3D(Basis.looking_at(-away, Vector3(-back.y, back.x, 0.0)), place * texel)


func _average() -> PackedFloat32Array:
	var sum := PackedFloat32Array()
	sum.resize(SIZE * SIZE)
	await _frames(SETTLE_FRAMES)
	for i in FRAMES:
		await _frames(1)
		var image := _viewport.get_texture().get_image()
		image.convert(Image.FORMAT_RF)
		var frame := image.get_data().to_float32_array()
		for k in SIZE * SIZE:
			sum[k] += frame[k]
	return sum


func _run_case(p_case: Dictionary) -> Dictionary:
	_build_shape(p_case)
	_place_camera(p_case)
	_shape.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	_new_sun(p_case)
	var reference := await _average()
	_shape.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_DOUBLE_SIDED
	_new_sun(p_case)
	var shadowed := await _average()
	var projection: Dictionary = RenderingServer.virtual_shadow_maps_get_debug_info().get("projection", {})
	if int(projection.get("lights_sampled", 0)) < 1:
		_failures.append("%s: the view sampled no virtual shadow maps" % p_case.name)
	var factor := _over_reference(shadowed, reference)
	if _out != "":
		DirAccess.make_dir_recursive_absolute(_out)
		Image.create_from_data(SIZE, SIZE, false, Image.FORMAT_RF, factor.to_byte_array()).save_exr(_out.path_join("%s.exr" % p_case.name), true)
	var values := _measure(p_case, _rows(p_case, factor))
	if p_case.shape == "card":
		var behind := MeshInstance3D.new()
		behind.mesh = _shape.mesh
		behind.position = SUNS[p_case.shape] * -10.0 * float(p_case.texel)
		behind.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_SHADOWS_ONLY
		add_child(behind)
		_shape.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
		_new_sun(p_case)
		var near := await _average()
		remove_child(behind)
		behind.queue_free()
		_light.shadow_enabled = false
		var unshadowed := await _average()
		values["uncast"] = _over(_rows(p_case, _over_reference(reference, unshadowed)), 0, 15.0, 45.0, "mean")
		values["uncast_near"] = _over(_rows(p_case, _over_reference(near, unshadowed)), 0, 15.0, 45.0, "mean")
	return values


func _over_reference(p_image: PackedFloat32Array, p_reference: PackedFloat32Array) -> PackedFloat32Array:
	var factor := PackedFloat32Array()
	factor.resize(SIZE * SIZE)
	for i in SIZE * SIZE:
		factor[i] = clampf(p_image[i] / p_reference[i], 0.0, 1.0) if p_reference[i] > 0.01 * FRAMES else -1.0
	return factor


# Every image row's place on the outline (the segment and the distance in texels from its start), with the mean of
# p_factor along the row and how much it varies.
func _rows(p_case: Dictionary, p_factor: PackedFloat32Array) -> Array[Dictionary]:
	var rows: Array[Dictionary] = []
	for y in SIZE:
		var ray := _row_ray(p_case, y)
		var nearest := INF
		var hit := {}
		for i in range(0, _points.size(), 2):
			var side := _points[i + 1] - _points[i]
			var across: float = ray[1].cross(side)
			if absf(across) < 1.0e-9:
				continue
			var gap: Vector2 = _points[i] - ray[0]
			var t: float = gap.cross(side) / across
			var u: float = gap.cross(ray[1]) / across
			if t > 0.0 and t < nearest and u >= 0.0 and u <= 1.0:
				nearest = t
				hit = {"segment": i / 2, "at": u * side.length()}
		if hit.is_empty():
			continue
		var sum := 0.0
		var squares := 0.0
		var count := 0
		for x in range(SIZE / 8, SIZE * 7 / 8):
			var s := p_factor[y * SIZE + x]
			if s >= 0.0:
				sum += s
				squares += s * s
				count += 1
		if count < SIZE / 2:
			continue
		var mean := sum / count
		hit["mean"] = mean
		hit["spread"] = sqrt(maxf(squares / count - mean * mean, 0.0))
		rows.append(hit)
	return rows


# The mean of a value over the rows of a segment between two places.
func _over(p_rows: Array[Dictionary], p_segment: int, p_from: float, p_to: float, p_value: String) -> float:
	var sum := 0.0
	var count := 0
	for row in p_rows:
		if row.segment == p_segment and row.at >= p_from and row.at <= p_to:
			sum += row[p_value]
			count += 1
	return sum / count if count > 0 else NAN


func _measure(p_case: Dictionary, p_rows: Array[Dictionary]) -> Dictionary:
	match p_case.shape:
		"cylinder":
			var away := SIDES / 2
			var length := _points[0].distance_to(_points[1])
			return {
				"away_spread": _over(p_rows, away, 0.3, length - 0.3, "spread"),
				"away_mean": _over(p_rows, away, 0.3, length - 0.3, "mean"),
				"step": _over(p_rows, away + 1, 0.0, 0.5, "mean") - _over(p_rows, away, length - 0.5, length, "mean"),
			}
		"card":
			return {"mean": _over(p_rows, 0, 15.0, 45.0, "mean")}
		"blades":
			var least := 1.0
			for i in BLADES.size():
				var value := _over(p_rows, i + 1, 0.0, 1.0, "mean")
				least = minf(least, -1.0 if is_nan(value) else value) # NAN: no row shows it.
			return {"least": least}
		"grass":
			var top := 0.0
			for i in GRASS_PIXELS.size():
				var length := _points[2 * i + 2].distance_to(_points[2 * i + 3])
				var value := _over(p_rows, i + 1, length - PIXEL, length, "mean")
				top = maxf(top, 2.0 if is_nan(value) else value)
			return {"top": top, "ground": _over(p_rows, 0, 0.0, 400.0, "mean")}
	return {"edge": _over(p_rows, 1, 0.0, 1.0, "mean"), "middle": _over(p_rows, 1, 10.0, 20.0, "mean")}


# On an M5 Ultra: spread 0.04 to 0.05, mean 0.35 and step 0.13 to 0.17 on the cylinders, 0.18 on the card, 0.33 on
# the grass's top row, 1.00 on the blades and at the roof's edge and 0.94 at the ridge. Without the rules the spread
# is 0.32 to 0.40; with normals taken around the box's edge, the roof's edge falls to 0.87. With neighbors chosen by
# the direction of two steps the grass's top row gets 1.00 and the blades 0.04. When a surface seen almost edge-on
# never counts, the grazing cylinder's step is 0.33.
func _check(p_cases: Dictionary) -> void:
	for name: String in p_cases:
		var values: Dictionary = p_cases[name]
		if name.begins_with("cylinder"):
			_limit(name, values, "away_spread", 0.0, 0.12)
			_limit(name, values, "away_mean", 0.1, 0.45)
			_limit(name, values, "step", -0.17, 0.17)
		elif name == "card":
			_limit(name, values, "mean", 0.0, 0.2)
			_limit(name, values, "uncast", 0.99, 1.0)
			_limit(name, values, "uncast_near", 0.99, 1.0)
		elif name == "blades":
			_limit(name, values, "least", 0.95, 1.0)
		elif name == "grass":
			_limit(name, values, "top", 0.0, 0.4)
			_limit(name, values, "ground", 0.95, 1.0)
		else:
			_limit(name, values, "edge", 0.95 if name == "roof" else 0.85, 1.0)
			_limit(name, values, "middle", 0.99, 1.0)


func _limit(p_case: String, p_values: Dictionary, p_value: String, p_low: float, p_high: float) -> void:
	var value: float = p_values[p_value]
	if not (value >= p_low and value <= p_high):
		_failures.append("%s: %s is %.4f, want %.2f to %.2f" % [p_case, p_value, value, p_low, p_high])

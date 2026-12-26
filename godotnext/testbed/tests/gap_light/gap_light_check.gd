extends Node

## Sky light in narrow gaps: NextGI's diffuse light on the hardware tier against the path tracer.
##
## Four walls, 1 m thick, 4 m high and 16 m long, stand on a floor and leave gaps 2 m, 1 m and 3 m wide. A sky with a
## bright side is the only light, and every surface is Lambert without specular, so the path tracer's frame with 16
## bounces is the right answer, and its frame without bounces tells how much of the sky a pixel sees. The pixels are
## sorted by that share, and each group's mean light is compared.
##
## "along" looks down the gaps: both walls of a gap are visible.
## "across" looks over the walls: each gap's near wall is hidden, so a ray from the ground to that wall passes behind
## the wall's top edge on screen. If the screen trace takes the color of that edge, or lets rays slip past it, the gaps
## are far too bright.
## "near" does the same from a few meters, over the widest gap. There the ray tracing scene is only traced for 2.25 m, so
## the hidden wall is past the end of most rays, and the world radiance cache has its light. The tops of the walls glow
## red here. That light goes up, so none of it may reach the gaps: a ray that takes the color of the edge turns them red.
## Close to the glow some red is expected, because the cache's grid of 1 m cannot follow the edge. Those pixels are left out.
## "dark" looks along the gaps with nearly black surfaces, so the light is what comes straight from the sky. In a gap
## few of a probe's rays see it. If the probe's firefly clamp takes them for outliers, the gaps are too dark.
##
## Prints one GODOTNEXT_RESULT JSON line and exits 0 or 1.

const VIEW := Vector2i(960, 540)
const SAMPLES := 256
const SETTLE_FRAMES := 200
const MAX_TRACE_FRAMES := 1500
const ROCK := Color(0.4, 0.25, 0.18)
## The lowest and highest share of the light on open ground in each group. Between 55 and 80% there is little more than
## the edges of the bright part's shadows.
const GROUPS: Array[Vector2] = [Vector2(0.1, 0.2), Vector2(0.2, 0.35), Vector2(0.35, 0.55), Vector2(0.8, 1.1)]
## The same for the case "near", which has nearly no pixels between 35 and 55% far enough from the glow.
const NEAR_GROUPS: Array[Vector2] = [Vector2(0.1, 0.2), Vector2(0.2, 0.35), Vector2(0.8, 1.1)]
## How far the pixels of the case "near" are from the glow, in pixels of the reduced image.
const GLOW_DISTANCE := 16
## Where more of the sky is visible, the bounced light is too small a part of the total to compare on its own.
const MAX_BOUNCE_SHARE := 0.2
## A group with fewer pixels of the reduced image is a broken scene.
const MIN_PIXELS := 100
## total: the lowest and highest ratio of the light to the path tracer's. bounce: the same for the bounced part alone,
## in the groups that start below MAX_BOUNCE_SHARE. The world radiance cache blurs the bright side of the sky, which costs
## open ground about 5%: the totals may be a little further below 1 than above.
## stray: the highest ratio of the red total to the green one.
const CASES: Array[Dictionary] = [
	{ "name": "along", "albedo": ROCK, "total": Vector2(0.9, 1.05), "bounce": Vector2(0.65, 1.2) },
	{ "name": "across", "albedo": ROCK, "total": Vector2(0.92, 1.05), "bounce": Vector2(0.75, 1.2) },
	{ "name": "near", "albedo": ROCK, "total": Vector2(0.9, 1.05), "bounce": Vector2(0.65, 1.2), "stray": 1.03 },
	{ "name": "dark", "albedo": Color(0.02, 0.02, 0.02), "total": Vector2(0.93, 1.05) },
]
const SKY_CODE := "
shader_type sky;

void sky() {
	vec3 light = mix(vec3(0.5, 0.45, 0.4), vec3(0.25, 0.45, 0.9), max(EYEDIR.y, 0.0));
	light += vec3(5.0, 4.0, 3.0) * pow(max(dot(EYEDIR, normalize(vec3(0.5, 0.7, 0.4))), 0.0), 40.0);
	COLOR = EYEDIR.y > 0.0 ? light : vec3(0.0);
}
"

var _viewport: SubViewport
var _camera: Camera3D
var _material: StandardMaterial3D
var _tops: Array[MeshInstance3D] = []
## The light of the sky on open ground, from the first case. The same in all of them.
var _open := 0.0
var _case := 0
var _stage := 0
var _stage_frames := 0
var _images: Array[Image] = []
var _failures: PackedStringArray = []
var _results: Dictionary = {}


func _ready() -> void:
	_viewport = SubViewport.new()
	_viewport.size = VIEW
	_viewport.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	_viewport.use_hdr_2d = true
	add_child(_viewport)
	var sky_shader := Shader.new()
	sky_shader.code = SKY_CODE
	var sky_material := ShaderMaterial.new()
	sky_material.shader = sky_shader
	var environment := Environment.new()
	environment.background_mode = Environment.BG_SKY
	environment.sky = Sky.new()
	environment.sky.sky_material = sky_material
	environment.ambient_light_source = Environment.AMBIENT_SOURCE_SKY
	environment.tonemap_mode = Environment.TONE_MAPPER_LINEAR
	environment.nextgi_enabled = true
	var world := WorldEnvironment.new()
	world.environment = environment
	_viewport.add_child(world)
	_material = StandardMaterial3D.new()
	_material.diffuse_mode = BaseMaterial3D.DIFFUSE_LAMBERT
	_material.metallic_specular = 0.0
	_material.roughness = 1.0
	_add_box(Vector3(80.0, 1.0, 80.0), Vector3(0.0, -0.5, 0.0))
	for x: float in [-5.0, -2.0, 0.0, 4.0]:
		_add_box(Vector3(1.0, 4.0, 16.0), Vector3(x, 2.0, 0.0))
		_add_glowing_top(Vector3(x, 4.005, 0.0))
	_camera = Camera3D.new()
	_viewport.add_child(_camera)
	_camera.current = true
	_start_case()


func _add_box(p_size: Vector3, p_position: Vector3) -> void:
	var mesh := BoxMesh.new()
	mesh.size = p_size
	mesh.material = _material
	var instance := MeshInstance3D.new()
	instance.mesh = mesh
	instance.position = p_position
	_viewport.add_child(instance)


func _add_glowing_top(p_position: Vector3) -> void:
	var material := StandardMaterial3D.new()
	material.albedo_color = Color.BLACK
	material.metallic_specular = 0.0
	material.emission_enabled = true
	material.emission = Color.RED
	material.emission_energy_multiplier = 8.0
	var mesh := PlaneMesh.new()
	mesh.size = Vector2(1.0, 16.0)
	mesh.material = material
	var top := MeshInstance3D.new()
	top.mesh = mesh
	top.position = p_position
	_viewport.add_child(top)
	_tops.append(top)


func _start_case() -> void:
	for top in _tops:
		top.visible = CASES[_case]["name"] == "near"
	_material.albedo_color = (CASES[_case]["albedo"] as Color).linear_to_srgb()
	match CASES[_case]["name"]:
		"across":
			_camera.fov = 40.0
			_camera.look_at_from_position(Vector3(-9.0, 16.0, 3.0), Vector3(0.5, 0.5, 0.0))
		"near":
			_camera.fov = 60.0
			_camera.look_at_from_position(Vector3(-1.0, 7.0, 1.0), Vector3(2.5, 1.0, 0.0))
		_:
			_camera.fov = 50.0
			_camera.look_at_from_position(Vector3(-0.6, 9.0, 13.0), Vector3(-0.6, 0.5, 0.0))
	_images.clear()
	_set_stage(0)


## Stage 0 is the real-time frame, 1 the path tracer without bounces, 2 the path tracer with 16.
func _set_stage(p_stage: int) -> void:
	_stage = p_stage
	_stage_frames = 0
	_viewport.path_tracing_enabled = p_stage > 0
	if p_stage > 0:
		_viewport.path_tracing_denoiser = Viewport.PATH_TRACING_DENOISER_OFF
		_viewport.path_tracing_max_bounces = 0 if p_stage == 1 else 16
		_viewport.path_tracing_samples = SAMPLES


func _process(_delta: float) -> void:
	if _case >= CASES.size():
		return
	_stage_frames += 1
	if _stage == 0:
		if _stage_frames < SETTLE_FRAMES:
			return
	else:
		if _stage_frames < 5:
			return
		var status := str(_viewport.get_path_tracing_info().get("status", ""))
		if status != "CONVERGED":
			if _stage_frames > MAX_TRACE_FRAMES:
				_failures.append("%s: the path tracer did not finish (%s)" % [CASES[_case]["name"], status])
				_finish()
			return
	var image := _viewport.get_texture().get_image()
	image.convert(Image.FORMAT_RGBAF)
	image.resize(VIEW.x / 4, VIEW.y / 4, Image.INTERPOLATE_TRILINEAR)
	_images.append(image)
	if _stage < 2:
		_set_stage(_stage + 1)
		return
	_compare()
	_case += 1
	if _case < CASES.size():
		_start_case()
	else:
		_finish()


func _compare() -> void:
	var options := CASES[_case]
	var albedo: Color = options["albedo"]
	var light: Array[PackedVector3Array] = []
	for image in _images:
		var pixels := image.get_data().to_float32_array()
		var values := PackedVector3Array()
		values.resize(pixels.size() / 4)
		for i in values.size():
			values[i] = Vector3(pixels[4 * i] / albedo.r, pixels[4 * i + 1] / albedo.g, pixels[4 * i + 2] / albedo.b)
		light.append(values)
	var sky := PackedFloat32Array()
	for value in light[1]:
		sky.append(value.dot(Vector3(0.2126, 0.7152, 0.0722)))
	if _case == 0:
		var sorted := sky.duplicate()
		sorted.sort()
		_open = sorted[int(sorted.size() * 0.99)]
	if options["name"] == "near":
		_leave_out_glow(sky)
	var groups: Array[Dictionary] = []
	for borders: Vector2 in NEAR_GROUPS if options["name"] == "near" else GROUPS:
		var sums: Array[Vector3] = [Vector3.ZERO, Vector3.ZERO, Vector3.ZERO]
		var count := 0
		for i in sky.size():
			if sky[i] >= borders.x * _open and sky[i] < borders.y * _open:
				count += 1
				for k in 3:
					sums[k] += light[k][i]
		var label := "%s, %d-%d%% of the sky" % [options["name"], roundi(borders.x * 100.0), roundi(borders.y * 100.0)]
		if count < MIN_PIXELS:
			_failures.append("%s: only %d pixels" % [label, count])
			continue
		var group := { "sky": "%d-%d%%" % [roundi(borders.x * 100.0), roundi(borders.y * 100.0)], "pixels": count }
		_check(label, "total", sums[0] / sums[2], group)
		if options.has("bounce") and borders.x < MAX_BOUNCE_SHARE:
			_check(label, "bounce", (sums[0] - sums[1]) / (sums[2] - sums[1]), group)
		if options.has("stray"):
			var total := sums[0] / sums[2]
			group["stray"] = snappedf(total.x / total.y, 0.001)
			if not (total.x / total.y <= options["stray"]):
				_failures.append("%s: %.3f times as much of the red light as of the green, not at most %.2f" % [label, total.x / total.y, options["stray"]])
		groups.append(group)
	_results[options["name"]] = groups


## Takes the glowing pixels and those within GLOW_DISTANCE of them out of all groups.
func _leave_out_glow(r_sky: PackedFloat32Array) -> void:
	var size := _images[0].get_size()
	for i in r_sky.size():
		if r_sky[i] > 1.5 * _open:
			r_sky[i] = -1.0
	for vertical: bool in [false, true]:
		var stride := size.x if vertical else 1
		var last := size.y - 1 if vertical else size.x - 1
		var left_out := PackedInt32Array()
		for i in r_sky.size():
			if r_sky[i] < 0.0:
				left_out.append(i)
		for i in left_out:
			var at := i / size.x if vertical else i % size.x
			for k in range(-mini(GLOW_DISTANCE, at), mini(GLOW_DISTANCE, last - at) + 1):
				r_sky[i + k * stride] = -1.0


func _check(p_label: String, p_what: String, p_ratio: Vector3, r_group: Dictionary) -> void:
	var limits: Vector2 = CASES[_case][p_what]
	r_group[p_what] = [snappedf(p_ratio.x, 0.001), snappedf(p_ratio.y, 0.001), snappedf(p_ratio.z, 0.001)]
	for k in 3:
		# A ratio that is not a number fails too.
		if not (p_ratio[k] >= limits.x and p_ratio[k] <= limits.y):
			_failures.append("%s: %s light %.3f of the path tracer's in %s, not %.2f to %.2f" % [p_label, p_what, p_ratio[k], ["red", "green", "blue"][k], limits.x, limits.y])


func _finish() -> void:
	_case = CASES.size()
	var tier := str(RenderingServer.nextgi_get_tier_info().get("tier", ""))
	if tier != "HWRT":
		_failures.append("the tier is %s, not HWRT" % tier)
	for failure in _failures:
		print("GAP_LIGHT_FAIL ", failure)
	print("GODOTNEXT_RESULT ", JSON.stringify({ "check": "gap_light", "pass": _failures.is_empty(), "tier": tier, "failures": _failures, "cases": _results }))
	get_tree().quit(0 if _failures.is_empty() else 1)

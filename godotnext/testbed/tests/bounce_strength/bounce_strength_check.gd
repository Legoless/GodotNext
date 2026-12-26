extends Node

## Environment.nextgi_bounce_strength: how the light of surfaces and that of the sky follow it.
##
## "sun": the sun shines along a wall, so the wall gets no direct light and all of its light comes from the sunlit floor.
## With half the strength it must be about half as bright. If the last step of the light's path to the wall applied the
## strength twice, it would be a quarter, and if that step left it out, the light would not change. The parts of the wall
## get their light in different ways:
##   "low"   from the floor on the screen, right in front of the wall,
##   "off"   from the same floor when the camera does not see it, through the world trace,
##   "high"  from floor that is farther away than those rays go, through the world radiance cache.
## Light that goes back and forth between wall and floor takes the strength more than once, so the light may fall a little
## below half. Without any bounce the wall is black.
## "sky": the same wall, nearly black, under an even sky. Almost all light comes straight from the sky, so the strength must
## not change it.
## "room": a bright, closed room. A lamp lights only a spot on the floor, and most of the light on the wall has bounced
## several times. It takes the strength at each bounce, so it falls far below half.
## "mirror": the floor behind the camera, seen in the wall as a mirror. The strength must not change it: a mirror shows what
## a surface sends out. The software tier shows distant surfaces from the cache, at the lower strength.
##
## The cache keeps old light for hundreds of frames. The strength is changed in a running view here, so the check also fails
## if the cache does not refresh for it. The room also compares that view with one that started with the lower strength.
##
## Prints one GODOTNEXT_RESULT JSON line and exits 0 or 1.

const VIEW := Vector2i(640, 640)
const SETTLE_FRAMES := 240
## The first picture from each camera waits longer: the software tier fills its voxel lighting first.
const FILL_FRAMES := 900
const MAX_FILL_FRAMES := 6000
const FLOOR_ALBEDO := 0.4
const SUN_ENERGY := 3.0
const SUN_ELEVATION := 60.0
## Per part: the camera that sees it, the heights on the wall and half its width, in meters.
const PARTS := {
	"low": { "camera": 0, "from": 0.3, "to": 1.0, "side": 4.0 },
	"high": { "camera": 0, "from": 9.0, "to": 12.0, "side": 4.0 },
	"off": { "camera": 1, "from": 0.4, "to": 1.0, "side": 4.0 },
	"wall": { "camera": 2, "from": 1.0, "to": 3.0, "side": 2.0 },
	"behind": { "camera": 3, "from": 3.9, "to": 4.3, "side": 2.0 },
}
## Camera height, distance from the wall and field of view. The world trace's rays get longer with the distance: the second
## camera stays more than 16 m from the wall, so that they reach the floor. The floor itself is just outside its picture.
## The third is in the room. The last sees floor 20 to 26 m from the wall in the mirror, which is behind the camera.
const CAMERAS: Array[Vector3] = [Vector3(7.0, 16.0, 60.0), Vector3(3.0, 17.0, 18.0), Vector3(2.0, 5.5, 60.0), Vector3(7.0, 16.0, 60.0)]
## The lowest and highest light for a strength, as a share of the light at full strength.
const HALF := Vector2(0.4, 0.52)
const NONE := Vector2(0.0, 0.01)
const SKY := Vector2(0.94, 1.02)
const ROOM := Vector2(0.1, 0.4)
const MIRROR := Vector2(0.97, 1.03)
## The room after a change of the strength, as a share of the room that started with it.
const SAME := Vector2(0.93, 1.07)
## Below this the wall has no light worth comparing: the scene is broken.
const MIN_LIGHT := 0.002

var _steps: Array[Dictionary] = [
	{ "case": "sky", "camera": 0, "strength": 1.0 },
	{ "case": "sky", "camera": 0, "strength": 0.0, "limits": SKY },
	{ "case": "sun", "camera": 0, "strength": 1.0 },
	{ "case": "sun", "camera": 0, "strength": 0.5, "limits": HALF },
	{ "case": "sun", "camera": 0, "strength": 0.0, "limits": NONE },
	{ "case": "sun", "camera": 1, "strength": 1.0 },
	{ "case": "sun", "camera": 1, "strength": 0.5, "limits": HALF },
	{ "case": "sun", "camera": 1, "strength": 0.0, "limits": NONE },
	{ "case": "room, started low", "camera": 2, "strength": 0.5 },
	{ "case": "room", "camera": 2, "strength": 1.0 },
	{ "case": "room", "camera": 2, "strength": 0.5, "limits": ROOM, "same_as": "room, started low" },
	{ "case": "mirror", "camera": 3, "strength": 1.0 },
	{ "case": "mirror", "camera": 3, "strength": 0.5, "limits": HALF },
	{ "case": "mirror", "camera": 3, "strength": 0.0, "limits": NONE },
]
var _step := -1
var _frames := 0
var _wait := 0
var _case := ""
var _viewport: SubViewport
var _camera: Camera3D
var _environment: Environment
var _full: Dictionary = {}
var _results: Dictionary = {}
var _failures: PackedStringArray = []
var _tier := OS.get_environment("GODOTNEXT_BOUNCE_TIER")


func _ready() -> void:
	_next_step()


## A new view per case, because the cache of the old one holds the other case's light.
func _build(p_case: String) -> void:
	if _viewport != null:
		_viewport.queue_free()
	var sky_case := p_case == "sky"
	var room_case := p_case.begins_with("room")
	_viewport = SubViewport.new()
	_viewport.size = VIEW
	_viewport.own_world_3d = true
	_viewport.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	_viewport.use_hdr_2d = true
	add_child(_viewport)
	_environment = Environment.new()
	_environment.background_mode = Environment.BG_COLOR
	_environment.background_color = Color.BLACK
	if sky_case:
		var sky_material := ShaderMaterial.new()
		sky_material.shader = Shader.new()
		sky_material.shader.code = "shader_type sky;\nvoid sky() {\n\tCOLOR = vec3(1.0);\n}\n"
		_environment.background_mode = Environment.BG_SKY
		_environment.sky = Sky.new()
		_environment.sky.sky_material = sky_material
		_environment.ambient_light_source = Environment.AMBIENT_SOURCE_SKY
	_environment.tonemap_mode = Environment.TONE_MAPPER_LINEAR
	_environment.nextgi_enabled = true
	var world := WorldEnvironment.new()
	world.environment = _environment
	_viewport.add_child(world)
	var material := StandardMaterial3D.new()
	material.diffuse_mode = BaseMaterial3D.DIFFUSE_LAMBERT
	material.metallic_specular = 0.0
	material.roughness = 1.0
	var albedo := 0.02 if sky_case else (0.7 if room_case else FLOOR_ALBEDO)
	material.albedo_color = Color(albedo, albedo, albedo).linear_to_srgb()
	if room_case:
		_add_room(material)
	else:
		var wall_material := material
		if p_case == "mirror":
			wall_material = StandardMaterial3D.new()
			wall_material.metallic = 1.0
			wall_material.roughness = 0.0
		_add_box(Vector3(80.0, 1.0, 80.0), Vector3(0.0, -0.5, 0.0), material)
		_add_box(Vector3(1.0, 16.0, 40.0), Vector3(-0.5, 8.0, 0.0), wall_material)
	if not sky_case and not room_case:
		var sun := DirectionalLight3D.new()
		sun.shadow_enabled = true
		# The wall faces +X, and the sun has no part along X.
		sun.rotation_degrees = Vector3(-SUN_ELEVATION, 0.0, 0.0)
		sun.light_energy = SUN_ENERGY
		sun.light_specular = 0.0
		_viewport.add_child(sun)
	_camera = Camera3D.new()
	_viewport.add_child(_camera)
	_camera.current = true


## 6 x 4 x 6 m, with a lamp under the ceiling that shines straight down.
func _add_room(p_material: Material) -> void:
	for y: float in [-0.25, 4.25]:
		_add_box(Vector3(7.0, 0.5, 7.0), Vector3(3.0, y, 0.0), p_material)
	for side: float in [-3.25, 3.25]:
		_add_box(Vector3(0.5, 5.0, 7.0), Vector3(3.0 + side, 2.0, 0.0), p_material)
		_add_box(Vector3(7.0, 5.0, 0.5), Vector3(3.0, 2.0, side), p_material)
	var lamp := SpotLight3D.new()
	lamp.position = Vector3(3.0, 3.8, 0.0)
	lamp.rotation_degrees = Vector3(-90.0, 0.0, 0.0)
	lamp.spot_angle = 30.0
	lamp.spot_range = 10.0
	lamp.light_energy = 20.0
	lamp.light_specular = 0.0
	lamp.shadow_enabled = true
	_viewport.add_child(lamp)


func _add_box(p_size: Vector3, p_position: Vector3, p_material: Material) -> void:
	var mesh := BoxMesh.new()
	mesh.size = p_size
	mesh.material = p_material
	var instance := MeshInstance3D.new()
	instance.mesh = mesh
	instance.position = p_position
	_viewport.add_child(instance)


func _next_step() -> void:
	_step += 1
	_frames = 0
	if _step == _steps.size():
		_finish()
		return
	var step := _steps[_step]
	# Allow the first measurement of each view to fill its caches.
	_wait = SETTLE_FRAMES if step.has("limits") else FILL_FRAMES
	if step["case"] != _case:
		_case = step["case"]
		_build(_case)
	var view := CAMERAS[step["camera"]]
	_camera.fov = view.z
	_camera.look_at_from_position(Vector3(view.y, view.x, 0.0), Vector3(0.0, view.x, 0.0))
	_environment.nextgi_bounce_strength = step["strength"]


func _process(_delta: float) -> void:
	if _step >= _steps.size():
		return
	_frames += 1
	# On the software tier a change of scene can leave thousands of bricks queued. Measure only after
	# the last brick has been traced and the probes have had time to gather the new light.
	if _tier == "SWRT" and _wait >= FILL_FRAMES and _frames % 30 == 0:
		var info := RenderingServer.nextgi_get_tier_info()
		if int(info.get("voxel_lighting_retrace", -1)) != 0:
			if _frames >= MAX_FILL_FRAMES:
				_failures.append("%s: voxel lighting did not finish tracing" % _case)
				_finish()
				return
			_wait = maxi(_wait, _frames + SETTLE_FRAMES)
	if _frames < _wait:
		return
	var step := _steps[_step]
	var image := _viewport.get_texture().get_image()
	image.convert(Image.FORMAT_RGBAF)
	for part: String in PARTS:
		if PARTS[part]["camera"] == step["camera"]:
			_measure(image, step, part)
	_next_step()


## The mean light of a part of the wall.
func _measure(p_image: Image, p_step: Dictionary, p_part: String) -> void:
	var side: float = PARTS[p_part]["side"]
	var top := _camera.unproject_position(Vector3(0.0, PARTS[p_part]["to"], side))
	var bottom := _camera.unproject_position(Vector3(0.0, PARTS[p_part]["from"], -side))
	var left := clampi(int(minf(top.x, bottom.x)), 0, VIEW.x - 1)
	var right := clampi(int(maxf(top.x, bottom.x)), 0, VIEW.x - 1)
	var sum := 0.0
	var count := 0
	for y in range(clampi(int(top.y), 0, VIEW.y - 1), clampi(int(bottom.y), 0, VIEW.y - 1) + 1):
		for x in range(left, right + 1):
			sum += p_image.get_pixel(x, y).g
			count += 1
	var light := sum / maxi(count, 1)
	var label := "%s, %s" % [p_step["case"], p_part]
	if not p_step.has("limits"):
		_full[label] = light
		_results[label] = { "initial": snappedf(light, 0.00001) }
		if not (light >= MIN_LIGHT):
			_failures.append("%s: only %.5f of light" % [label, light])
		return
	var share := light / maxf(_full[label], 1e-9)
	_results[label][str(p_step["strength"])] = snappedf(share, 0.0001)
	if p_step["case"] == "mirror" and _tier == "HWRT":
		# At full strength the ray can stop at the coarse cache. Below it, test the traced reflection
		# against the sunlit Lambert floor itself, including when there is no ambient light at all.
		var direct := FLOOR_ALBEDO * SUN_ENERGY * sin(deg_to_rad(SUN_ELEVATION))
		_expect(light / direct, MIRROR, "%s: reflected share of direct sunlight at strength %.1f" % [label, p_step["strength"]])
	else:
		_expect(share, p_step["limits"], "%s: the light at strength %.1f, as a share of the full light" % [label, p_step["strength"]])
	if p_step.has("same_as"):
		share = light / maxf(_full["%s, %s" % [p_step["same_as"], p_part]], 1e-9)
		_results[label]["against a new view"] = snappedf(share, 0.0001)
		_expect(share, SAME, "%s: the light after the change, as a share of a new view's" % label)


func _expect(p_value: float, p_limits: Vector2, p_what: String) -> void:
	# A value that is not a number fails too.
	if not (p_value >= p_limits.x and p_value <= p_limits.y):
		_failures.append("%s: %.3f, not %.2f to %.2f" % [p_what, p_value, p_limits.x, p_limits.y])


func _finish() -> void:
	var info := RenderingServer.nextgi_get_tier_info()
	var tier := str(info.get("tier", ""))
	if tier != _tier:
		_failures.append("the tier is %s, not %s" % [tier, _tier])
	# Without hit lighting the surface cache would light the hits, and the check would pass without testing it.
	var hit_rays := int(info.get("hit_lighting_gi_rays", 0)) if bool(info.get("hit_lighting_gi_active", false)) else 0
	if (hit_rays > 0) != (OS.get_environment("GODOTNEXT_BOUNCE_HIT_LIGHTING") == "true"):
		_failures.append("hit lighting shaded %d rays (%s)" % [hit_rays, info.get("hit_lighting_gi_reason", "")])
	for failure in _failures:
		print("BOUNCE_STRENGTH_FAIL ", failure)
	print("GODOTNEXT_RESULT ", JSON.stringify({ "check": "bounce_strength", "pass": _failures.is_empty(), "tier": tier, "hit_lighting_rays": hit_rays, "failures": _failures, "light": _results }))
	get_tree().quit(0 if _failures.is_empty() else 1)

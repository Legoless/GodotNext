extends Node3D

## Virtual Shadow Map x Nanite dirty-page slice under the debug cap (#335 steps 4 and 6).
##
## NextGeo (virtual geometry) casters, two directional lights and SPOT_COUNT spot lights over a white floor, seen
## straight down by an orthographic camera in one fixed-size SubViewport (the only 3D view, so the NextGeo counters
## belong to it). Every light moves or turns a little every frame, which dirties all of its pages, with
## deferred_invalidation_budget 0. The runner sets GODOT_DEV_VSM=1 and caps every chain's dirty-page slice with
## GODOT_DEV_VSM_DIRTY_PAGE_SLICE, and passes the same cap as --dirty-page-slice, so VSM_DEFER defers pages in both
## chains on any device.
##
## Each spot light shines straight down through its own caster onto a patch of floor that no other spot light reaches,
## from SPOT_HEIGHT, wide enough that its moving receivers request pages finer than its root page. The spot lights
## are green, the first directional light red and the second blue, so each test point reads one light: per light, a
## few points deep in its shadow are compared with a capture without the casters (as projection.gd does), and a point
## at more than half its unshadowed value counts as lit. The lit counts are only reported. The casters cast shadows
## only, so the floor under them stays in view.
##
## The lights are added one at a time, the suns first, so their maps are allocated in that order. Once the counters
## of the moving, shadowed scene arrive (a few frames late), the scene checks in every sample:
## - [code]nanite.dirty_page_slice_cap[/code] is the argument, and each chain's dirty_page_slice equals it (a chain
##   above it fails);
## - each chain defers pages ([code]directional_deferred_pages[/code] and [code]local_deferred_pages[/code] > 0, equal to
##   its dirty pages minus the slice), the deferral totals never decrease, and no cull list overflowed since start
##   ([code]overflow_total + overflow[/code] = 0);
## - [code]dirty_maps[/code] holds every spot light's map with at least 2 dirty pages and both directional lights, and
##   its pages add up to each chain's dirty pages;
## - with --run=roots the cap is at least the spot light count and both directional lights' coarsest levels' dirty
##   pages, and at most local_dirty_pages minus the highest-index spot map's dirty pages and the higher-index
##   directional light's dirty pages; with --run=tier1 it is at least 2 and below the spot light count.
## In the last sample, each chain's deferral total is above its deferred_pages: VSM_SETUP adds every view's deferral to
## it.
##
## With --partial-deferred=true (#336's stress case; run with GODOT_DEV_VSM_PAIR_CAPACITY set small), after those
## samples the floor casts shadows too, with non-Nanite page routing off: a non-Nanite caster with a pair on every dirty
## page. The non-Nanite cull runs before the NextGeo one over the whole dirty list, so in the first view the small pair
## list overflows (until a read-back grows it) and marks pages partly rendered, and VSM_DEFER then defers the ones past
## each chain's slice, which get none of their NextGeo casters and must become plain scrolled. The scene checks that
## partial_deferred is 0 in every sample before (no non-Nanite caster can mark a page), and, polled every frame after,
## that its peak is above 0, no more than non_nanite.partial_pages_total, and that the pair list dropped pairs.
##
## Prints one "GODOTNEXT_RESULT <json>" line and exits 0 on pass, 1 on failure: also without --dirty-page-slice.
## User arguments: --run=roots|tier1, --dirty-page-slice=<cap>, --partial-deferred=true, --out=<dir> (saves both
## captures as EXR).

const SceneArgs = preload("res://scenes/scene_args.gd")

const SIZE := 768
const EXTENT := 17.0
const SPOT_COLUMNS := 5
const SPOT_ROWS := 4
const SPOT_COUNT := SPOT_COLUMNS * SPOT_ROWS
const SPOT_SPACING := 3.2
const SPOT_HEIGHT := 2.5
# The cone's radius on the floor is SPOT_HEIGHT * tan(SPOT_ANGLE), 1.5 m: the patches do not touch.
const SPOT_ANGLE := 31.0
const SPOT_CASTER_HEIGHT := 1.25
const SPOT_CASTER_HALF := 0.35
# The directional lights' own casters lie in the band beyond the spot patches.
const SUN_CASTER_CENTERS: Array[Vector3] = [Vector3(-3.0, 0.4, 7.4), Vector3(3.0, 0.4, 7.4)]
const SUN_CASTER_HALF := 1.0
const SUN_TILT_DEGREES := 20.0
const SUN_MAX_DISTANCE := 20.0
const SPOT_POINT_OFFSET := 0.3
const SUN_POINT_OFFSET := 0.45
const LIT_FRACTION := 0.5
const ADD_FRAMES := 2
const SETTLE_FRAMES := 12
const SHADOW_FRAMES := 16
const SAMPLE_FRAMES := 8
# Spot lights move by this much and directional lights turn by this many radians every frame, back and forth.
const SPOT_JITTER := 0.0005
const SUN_JITTER := 0.0001
# GodotNext: vsm_partial_pages (#336). Frames polled after the floor starts casting (--partial-deferred=true).
const PARTIAL_FRAMES := 16

var _run := ""
var _cap := 0
var _out := ""
var _partial_deferred := false
var _viewport: SubViewport
var _camera: Camera3D
var _floor: MeshInstance3D
var _casters: Array[MeshInstance3D] = []
var _suns: Array[DirectionalLight3D] = []
var _sun_bases: Array[Basis] = []
var _spots: Array[SpotLight3D] = []
var _spot_origins: Array[Vector3] = []
var _jitter_sign := 1.0
var _temp_files: Array[String] = []
var _failures := PackedStringArray()
var _result := {}


func _ready() -> void:
	_run = SceneArgs.value("--run", "roots")
	_out = SceneArgs.value("--out", "")
	_partial_deferred = SceneArgs.value("--partial-deferred", "false") == "true"
	var cap_text := SceneArgs.value("--dirty-page-slice", "")
	_cap = int(cap_text) if cap_text.is_valid_int() else 0
	_result["run"] = _run
	_result["dirty_page_slice"] = _cap
	if _partial_deferred:
		_result["partial_deferred_run"] = true
	_result["driver"] = RenderingServer.get_current_rendering_driver_name()
	_result["device"] = RenderingServer.get_video_adapter_name()
	if _cap <= 0:
		_failures.append("--dirty-page-slice=<cap> (a whole number from 1, the GODOT_DEV_VSM_DIRTY_PAGE_SLICE value) is required")
	if _run != "roots" and _run != "tier1":
		_failures.append("--run must be roots or tier1, got '%s'" % _run)
	if not _failures.is_empty():
		_finish.call_deferred()
		return
	ProjectSettings.set_setting("rendering/nextgeo/visibility_only", false)
	ProjectSettings.set_setting("rendering/nextgeo/max_pixel_error", 1.0)
	ProjectSettings.set_setting("rendering/lights_and_shadows/virtual_shadows/deferred_invalidation_budget", 0)
	ProjectSettings.set_setting("rendering/lights_and_shadows/virtual_shadows/distant_light_screen_radius", 0.0)
	ProjectSettings.set_setting("rendering/lights_and_shadows/virtual_shadows/smrt_rays_local", 0)
	ProjectSettings.set_setting("rendering/lights_and_shadows/virtual_shadows/smrt_rays_directional", 0)
	ProjectSettings.set_setting("rendering/lights_and_shadows/virtual_shadows/prefiltered_distant", false)
	_build_scene()
	_run_check.call_deferred()


func _process(_delta: float) -> void:
	# Every light moves or turns every frame: all of its pages are dirty in every view.
	_jitter_sign = -_jitter_sign
	for i in _spots.size():
		_spots[i].position = _spot_origins[i] + Vector3(SPOT_JITTER * _jitter_sign, 0.0, 0.0)
	for i in _suns.size():
		_suns[i].basis = _sun_bases[i].rotated(Vector3.UP, SUN_JITTER * _jitter_sign)


func _make_virtual_box(p_size: Vector3, p_tag: String) -> ArrayMesh:
	var box := BoxMesh.new()
	box.size = p_size
	box.subdivide_width = 8
	box.subdivide_depth = 8
	var path := "user://vsm_dirty_slice_%s.ngm" % p_tag
	_temp_files.append(path)
	var importer := ImporterMesh.from_mesh(box)
	var err := importer.build_virtual_geometry(path)
	if err != OK:
		_failures.append("%s: build_virtual_geometry failed (err=%d)" % [p_tag, err])
		return null
	var mesh := importer.get_mesh()
	if mesh == null or mesh.get_virtual_geometry() == null:
		_failures.append("%s: the built mesh has no virtual geometry" % p_tag)
		return null
	return mesh


func _build_scene() -> void:
	var environment := Environment.new()
	environment.background_mode = Environment.BG_COLOR
	environment.background_color = Color(0.0, 0.0, 0.0)
	environment.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	environment.ambient_light_color = Color(0.0, 0.0, 0.0)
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
	_viewport.msaa_3d = Viewport.MSAA_DISABLED
	_viewport.screen_space_aa = Viewport.SCREEN_SPACE_AA_DISABLED
	_viewport.use_taa = false
	add_child(_viewport)
	_camera = Camera3D.new()
	_camera.projection = Camera3D.PROJECTION_ORTHOGONAL
	_camera.size = EXTENT
	_camera.near = 0.05
	_camera.far = 20.0
	_camera.transform = Transform3D(Basis.looking_at(Vector3.DOWN, Vector3.FORWARD), Vector3(0.0, 10.0, 0.0))
	_viewport.add_child(_camera)
	_camera.current = true

	var white := StandardMaterial3D.new()
	white.albedo_color = Color(1.0, 1.0, 1.0)
	white.roughness = 1.0
	white.metallic = 0.0
	white.metallic_specular = 0.0
	var floor_instance := MeshInstance3D.new()
	var plane := PlaneMesh.new()
	plane.size = Vector2(40.0, 40.0)
	floor_instance.mesh = plane
	floor_instance.material_override = white
	floor_instance.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	add_child(floor_instance)
	_floor = floor_instance

	var spot_box := _make_virtual_box(Vector3(SPOT_CASTER_HALF * 2.0, 0.04, SPOT_CASTER_HALF * 2.0), "spot")
	var sun_box := _make_virtual_box(Vector3(SUN_CASTER_HALF * 2.0, 0.04, SUN_CASTER_HALF * 2.0), "sun")
	for i in SPOT_COUNT:
		var origin := _spot_center(i)
		_add_caster(spot_box, white, Vector3(origin.x, SPOT_CASTER_HEIGHT, origin.z))
	for center in SUN_CASTER_CENTERS:
		_add_caster(sun_box, white, center)


func _add_caster(p_mesh: ArrayMesh, p_material: Material, p_position: Vector3) -> void:
	var caster := MeshInstance3D.new()
	caster.mesh = p_mesh
	caster.material_override = p_material
	caster.position = p_position
	# Hidden for the reference capture; the shadowed capture shows them as shadows only, so the floor under them stays
	# in view.
	caster.visible = false
	caster.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_SHADOWS_ONLY
	add_child(caster)
	_casters.append(caster)


# The spot light i's patch center on the floor, row-major (x first, then z) from -x, -z.
func _spot_center(p_index: int) -> Vector3:
	var column := p_index % SPOT_COLUMNS
	var row := floori(float(p_index) / float(SPOT_COLUMNS))
	return Vector3((float(column) - float(SPOT_COLUMNS - 1) * 0.5) * SPOT_SPACING, 0.0, (float(row) - float(SPOT_ROWS - 1) * 0.5) * SPOT_SPACING)


# Sun 0 tilts toward +x and sun 1 toward +z, SUN_TILT_DEGREES from straight down.
func _sun_direction(p_index: int) -> Vector3:
	var tilt := deg_to_rad(SUN_TILT_DEGREES)
	if p_index == 0:
		return Vector3(sin(tilt), -cos(tilt), 0.0)
	return Vector3(0.0, -cos(tilt), sin(tilt))


func _add_sun(p_index: int) -> void:
	var sun := DirectionalLight3D.new()
	sun.directional_shadow_mode = DirectionalLight3D.SHADOW_ORTHOGONAL
	sun.directional_shadow_max_distance = SUN_MAX_DISTANCE
	sun.light_color = Color(1.0, 0.0, 0.0) if p_index == 0 else Color(0.0, 0.0, 1.0)
	sun.light_energy = 1.0
	sun.shadow_enabled = true
	var basis := Basis.looking_at(_sun_direction(p_index), Vector3.FORWARD if p_index == 0 else Vector3.RIGHT)
	sun.transform = Transform3D(basis, Vector3(0.0, 8.0, 0.0))
	add_child(sun)
	_suns.append(sun)
	_sun_bases.append(basis)


func _add_spot(p_index: int) -> void:
	var spot := SpotLight3D.new()
	spot.spot_angle = SPOT_ANGLE
	spot.spot_range = SPOT_HEIGHT * 2.0
	spot.spot_attenuation = 0.0
	spot.light_color = Color(0.0, 1.0, 0.0)
	spot.light_energy = 4.0
	spot.shadow_enabled = true
	var origin := _spot_center(p_index) + Vector3(0.0, SPOT_HEIGHT, 0.0)
	spot.transform = Transform3D(Basis.looking_at(Vector3.DOWN, Vector3.FORWARD), origin)
	add_child(spot)
	_spots.append(spot)
	_spot_origins.append(origin)


func _frames(p_count: int) -> void:
	for _i in p_count:
		await RenderingServer.frame_post_draw


func _capture() -> Image:
	var image := _viewport.get_texture().get_image()
	image.convert(Image.FORMAT_RGBAF)
	return image


func _show_casters() -> void:
	for caster in _casters:
		caster.visible = true


func _run_check() -> void:
	if not _failures.is_empty():
		_finish()
		return
	# One light per step, suns first, so the maps are allocated in this order.
	for i in 2:
		_add_sun(i)
		await _frames(ADD_FRAMES)
	for i in SPOT_COUNT:
		_add_spot(i)
		await _frames(ADD_FRAMES)
	await _frames(SETTLE_FRAMES)
	var reference := _capture()

	_show_casters()
	await _frames(SHADOW_FRAMES)
	var samples := []
	for _i in SAMPLE_FRAMES:
		await _frames(1)
		var info := RenderingServer.virtual_shadow_maps_get_debug_info()
		samples.append(info)
	var shadowed := _capture()
	if _out != "":
		DirAccess.make_dir_recursive_absolute(_out)
		reference.save_exr(_out.path_join("reference.exr"))
		shadowed.save_exr(_out.path_join("shadowed.exr"))
	if _partial_deferred:
		await _run_partial_deferred(samples)

	_check_samples(samples)
	_report_lit_points(reference, shadowed)
	_finish()


func _check_samples(p_samples: Array) -> void:
	var valid := 0
	var last_totals := [-1, -1]
	var last := {}
	var record := []
	for sample in p_samples.size():
		var info: Dictionary = p_samples[sample]
		if not bool(info.get("active", false)):
			_failures.append("VSM is not active")
			return
		var nanite: Dictionary = info.get("nanite", {})
		if not bool(nanite.get("active", false)):
			_failures.append("the NextGeo VSM pass did not run")
			return
		if not bool(nanite.get("gpu_counters_valid", false)):
			continue
		valid += 1
		last = nanite
		var row := {}
		for key in ["dirty_page_slice_cap", "directional_dirty_pages", "local_dirty_pages", "directional_dirty_page_slice", "local_dirty_page_slice",
				"directional_deferred_pages", "local_deferred_pages", "directional_deferred_pages_total", "local_deferred_pages_total", "overflow_total", "overflow"]:
			row[key] = int(nanite.get(key, -1))
		record.append(row)
		if int(nanite.get("dirty_page_slice_cap", -1)) != _cap:
			_failures.append("nanite.dirty_page_slice_cap is %d, not the argument %d (is GODOT_DEV_VSM_DIRTY_PAGE_SLICE set?)" % [int(nanite.get("dirty_page_slice_cap", -1)), _cap])
		var chain_index := 0
		for chain in ["directional", "local"]:
			var slice := int(nanite.get(chain + "_dirty_page_slice", -1))
			var dirty := int(nanite.get(chain + "_dirty_pages", -1))
			var deferred := int(nanite.get(chain + "_deferred_pages", -1))
			var total := int(nanite.get(chain + "_deferred_pages_total", -1))
			if slice > _cap:
				_failures.append("%s dirty_page_slice %d exceeds the cap %d" % [chain, slice, _cap])
			elif slice != _cap:
				_failures.append("%s dirty_page_slice %d is below the cap %d without an overflow" % [chain, slice, _cap])
			if deferred <= 0:
				_failures.append("%s_deferred_pages is %d: the cap deferred nothing (%d dirty pages)" % [chain, deferred, dirty])
			if deferred != maxi(dirty - slice, 0):
				_failures.append("%s_deferred_pages %d is not its %d dirty pages past the slice %d" % [chain, deferred, dirty, slice])
			if total < last_totals[chain_index]:
				_failures.append("%s_deferred_pages_total went down from %d to %d" % [chain, last_totals[chain_index], total])
			last_totals[chain_index] = total
			chain_index += 1
		var overflow_sum := int(nanite.get("overflow_total", -1)) + int(nanite.get("overflow", -1))
		if overflow_sum != 0:
			_failures.append("a NextGeo VSM cull list overflowed: overflow_total + overflow = %d" % overflow_sum)
		# The rules and rows reported are the last valid sample's.
		_check_dirty_maps(nanite, sample)
	_result["samples"] = record
	_result["valid_samples"] = valid
	if valid == 0:
		_failures.append("no sample had NextGeo VSM counters (gpu_counters_valid)")
		return
	# VSM_SETUP adds every view's deferral to the run total, so after the earlier frames of moving lights it is well above
	# one view's deferred_pages (equal if the shader assigned it instead).
	for chain in ["directional", "local"]:
		var deferred := int(last.get(chain + "_deferred_pages", -1))
		var total := int(last.get(chain + "_deferred_pages_total", -1))
		if total <= deferred:
			_failures.append("%s_deferred_pages_total %d is not above the last view's %d deferred pages: VSM_SETUP must add every view's deferral to it" % [chain, total, deferred])


func _check_dirty_maps(p_nanite: Dictionary, p_sample: int) -> void:
	var dirty_maps: Array = p_nanite.get("dirty_maps", [])
	var lights := {}
	var chain_pages := [0, 0]
	for entry: Dictionary in dirty_maps:
		var light := int(entry.get("light", -1))
		var pages := int(entry.get("dirty_pages", 0))
		var chain := int(entry.get("chain", -1))
		if chain == 0 or chain == 1:
			chain_pages[chain] += pages
		if not lights.has(light):
			lights[light] = {"kind": int(entry.get("kind", -1)), "pages": 0, "maps": []}
		lights[light].pages += pages
		lights[light].maps.append(entry)
	var dir_dirty := int(p_nanite.get("directional_dirty_pages", -1))
	var local_dirty := int(p_nanite.get("local_dirty_pages", -1))
	if chain_pages[0] != dir_dirty or chain_pages[1] != local_dirty:
		_failures.append("sample %d: dirty_maps adds up to %d directional and %d local pages, the counters to %d and %d" % [p_sample, chain_pages[0], chain_pages[1], dir_dirty, local_dirty])

	var spot_maps := []
	var suns := []
	for light: int in lights:
		var kind := int(lights[light].kind)
		if kind == 1:
			for entry: Dictionary in lights[light].maps:
				spot_maps.append(entry)
		elif kind == 0:
			suns.append(light)
	spot_maps.sort_custom(func(a: Dictionary, b: Dictionary) -> bool: return int(a.map) < int(b.map))
	suns.sort()
	var spot_pages := []
	for entry: Dictionary in spot_maps:
		spot_pages.append(int(entry.dirty_pages))
	var sun_rows := []
	for light: int in suns:
		var coarsest := {}
		for entry: Dictionary in lights[light].maps:
			if coarsest.is_empty() or int(entry.level) > int(coarsest.level):
				coarsest = entry
		sun_rows.append({"light": light, "pages": int(lights[light].pages), "levels": lights[light].maps.size(), "coarsest_level": int(coarsest.get("level", -1)), "coarsest_pages": int(coarsest.get("dirty_pages", 0))})
	_result["spot_map_pages"] = spot_pages
	_result["directional_lights"] = sun_rows

	if spot_maps.size() != SPOT_COUNT:
		_failures.append("sample %d: %d spot maps have dirty pages, not %d" % [p_sample, spot_maps.size(), SPOT_COUNT])
	for entry: Dictionary in spot_maps:
		if int(entry.dirty_pages) < 2:
			_failures.append("sample %d: spot map %d has %d dirty page(s): its receivers must request a page finer than its root" % [p_sample, int(entry.map), int(entry.dirty_pages)])
	if suns.size() != 2:
		_failures.append("sample %d: %d directional lights have dirty maps, not 2" % [p_sample, suns.size()])
		return
	if spot_maps.is_empty():
		return
	var spot_count := spot_maps.size()
	var last_spot_pages := int(spot_maps[spot_maps.size() - 1].dirty_pages)
	var coarsest_sum := int(sun_rows[0].coarsest_pages) + int(sun_rows[1].coarsest_pages)
	var higher_sun_pages := int(sun_rows[1].pages)
	var rules := {
		"spot_lights": spot_count,
		"coarsest_levels_pages": coarsest_sum,
		"local_minus_last_spot": local_dirty - last_spot_pages,
		"higher_directional_pages": higher_sun_pages,
	}
	_result["rules"] = rules
	if _run == "roots":
		if _cap < spot_count:
			_failures.append("sample %d: roots: the cap %d is below the %d spot lights" % [p_sample, _cap, spot_count])
		if _cap < coarsest_sum:
			_failures.append("sample %d: roots: the cap %d is below both directional coarsest levels' %d dirty pages" % [p_sample, _cap, coarsest_sum])
		if _cap > local_dirty - last_spot_pages:
			_failures.append("sample %d: roots: the cap %d is above local_dirty_pages %d minus the highest-index spot map's %d" % [p_sample, _cap, local_dirty, last_spot_pages])
		if _cap > higher_sun_pages:
			_failures.append("sample %d: roots: the cap %d is above the higher-index directional light's %d dirty pages" % [p_sample, _cap, higher_sun_pages])
	else:
		if _cap < 2 or _cap >= spot_count:
			_failures.append("sample %d: tier1: the cap %d is not from 2 to below the %d spot lights" % [p_sample, _cap, spot_count])


# GodotNext: vsm_partial_pages (#336). The --partial-deferred=true stage (see the header): p_samples are the NextGeo-only
# samples. The view where the floor first casts is read back a few frames late, so every frame is polled.
func _run_partial_deferred(p_samples: Array) -> void:
	for sample in p_samples.size():
		var nanite: Dictionary = p_samples[sample].get("nanite", {})
		if bool(nanite.get("gpu_counters_valid", false)) and int(nanite.get("partial_deferred", -1)) != 0:
			_failures.append("partial_deferred: sample %d has partial_deferred %d with no non-Nanite caster: VSM_DEFER must count only the partial markers it clears" % [sample, int(nanite.get("partial_deferred", -1))])
	# The floor covers at least 3 dirty pages per map and mip, so page routing would draw it through the routed-draw
	# list, which no override caps: turn it off so its pairs go to the small pair list.
	ProjectSettings.set_setting("rendering/lights_and_shadows/virtual_shadows/non_nanite_page_routing", false)
	_floor.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_ON
	var peak := 0
	var frames := []
	for i in PARTIAL_FRAMES:
		await RenderingServer.frame_post_draw
		var nanite: Dictionary = RenderingServer.virtual_shadow_maps_get_debug_info().get("nanite", {})
		if not bool(nanite.get("gpu_counters_valid", false)):
			continue
		var value := int(nanite.get("partial_deferred", -1))
		peak = maxi(peak, value)
		if value != 0:
			frames.append({"frame": i, "partial_deferred": value, "deferred_pages": int(nanite.get("deferred_pages", -1))})
	var non_nanite: Dictionary = RenderingServer.virtual_shadow_maps_get_debug_info().get("non_nanite", {})
	var partial_pages_total := int(non_nanite.get("partial_pages_total", -1))
	var dropped_pairs_total := int(non_nanite.get("dropped_pairs_total", -1))
	_result["partial_deferred"] = {"peak": peak, "frames": frames, "partial_pages_total": partial_pages_total, "dropped_pairs_total": dropped_pairs_total, "redraw_marks_total": int(non_nanite.get("redraw_marks_total", -1)), "overflow_frames": int(non_nanite.get("overflow_frames", -1))}
	if dropped_pairs_total <= 0:
		_failures.append("partial_deferred: the non-Nanite pair list dropped no pair (dropped_pairs_total=%d; is GODOT_DEV_VSM_PAIR_CAPACITY set?)" % dropped_pairs_total)
	if peak <= 0:
		_failures.append("partial_deferred: no polled view had partial_deferred above 0: VSM_DEFER cleared no partial marker that the non-Nanite overflow set")
	elif peak > partial_pages_total:
		_failures.append("partial_deferred: its peak %d is above non_nanite.partial_pages_total %d: VSM_DEFER can only clear markers the non-Nanite cull set" % [peak, partial_pages_total])


# Lit test points per light (reported only): the light's channel at points deep in its shadow, against the capture
# without the casters.
func _report_lit_points(p_reference: Image, p_shadowed: Image) -> void:
	var spots := []
	var shadowed_spots := 0
	for i in SPOT_COUNT:
		var center := _spot_center(i)
		var points: Array[Vector3] = [center]
		for offset in [Vector3(SPOT_POINT_OFFSET, 0.0, 0.0), Vector3(-SPOT_POINT_OFFSET, 0.0, 0.0), Vector3(0.0, 0.0, SPOT_POINT_OFFSET), Vector3(0.0, 0.0, -SPOT_POINT_OFFSET)]:
			points.append(center + offset)
		var lit := _lit_points(p_reference, p_shadowed, points, 1)
		spots.append(lit)
		if lit == 0:
			shadowed_spots += 1
	var suns := []
	for s in 2:
		var direction := _sun_direction(s)
		var points: Array[Vector3] = []
		for center in SUN_CASTER_CENTERS:
			# Where the caster's center projects along the light onto the floor.
			var shadow := center + direction * (center.y / -direction.y)
			points.append(shadow)
			for offset in [Vector3(SUN_POINT_OFFSET, 0.0, 0.0), Vector3(-SUN_POINT_OFFSET, 0.0, 0.0), Vector3(0.0, 0.0, SUN_POINT_OFFSET), Vector3(0.0, 0.0, -SUN_POINT_OFFSET)]:
				points.append(shadow + offset)
		suns.append(_lit_points(p_reference, p_shadowed, points, 0 if s == 0 else 2))
	_result["lit_points"] = {"spots": spots, "spot_points": 5, "shadowed_spot_lights": shadowed_spots, "directional": suns, "directional_points": 5 * SUN_CASTER_CENTERS.size()}


func _lit_points(p_reference: Image, p_shadowed: Image, p_points: Array[Vector3], p_channel: int) -> int:
	var lit := 0
	for point in p_points:
		var pixel := _camera.unproject_position(point)
		var x := clampi(int(pixel.x), 0, SIZE - 1)
		var y := clampi(int(pixel.y), 0, SIZE - 1)
		var reference := p_reference.get_pixel(x, y)
		var shadowed := p_shadowed.get_pixel(x, y)
		var ref_value: float = [reference.r, reference.g, reference.b][p_channel]
		var value: float = [shadowed.r, shadowed.g, shadowed.b][p_channel]
		if ref_value <= 0.0:
			_failures.append("test point %s gets no light in channel %d without casters" % [str(point), p_channel])
			continue
		if value > LIT_FRACTION * ref_value:
			lit += 1
	return lit


func _cleanup_temp_files() -> void:
	for path in _temp_files:
		if FileAccess.file_exists(path):
			DirAccess.remove_absolute(ProjectSettings.globalize_path(path))
	_temp_files.clear()


func _finish() -> void:
	_cleanup_temp_files()
	_result["ok"] = _failures.is_empty()
	_result["failures"] = Array(_failures)
	print("GODOTNEXT_RESULT " + JSON.stringify(_result))
	get_tree().quit(0 if _failures.is_empty() else 1)

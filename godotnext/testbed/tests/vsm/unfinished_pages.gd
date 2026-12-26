extends Node3D

## Virtual Shadow Map pages that the NextGeo shadow cull cannot finish in one view: still casters get their old depth
## back every time, moving casters for one view only.
##
## A sun and a sheet of six bumpy slats (NextGeo) over a white floor, seen straight down by a still camera in one
## SubViewport (the only 3D view, so the counters belong to it). The casters cast shadows only, so the view shows
## nothing but the floor and their shadows. The runner caps the shadow cull's lists with GODOT_DEV_VSM_CULL_CAPACITY
## and passes the same cap as --cull-capacity; this script sets nanite_retry_rounds to 0, so nothing but the
## restore can save a page whose casters did not fit.
##
## The burst shows COPIES more slats in exactly the same place. They invalidate the pages under the sheet and
## overflow the cull's lists by far, but the finished shadow is the same, so every view of the burst must look like
## the view before it. The cap is read once per process. The load gives the lists their room back: hiding the copies
## leaves the one sheet, which fits.
##
## 1. fill: one sheet, until no static page is left to draw. The view is then equal to itself one frame later, and the
##    sheet shadows a part of the floor.
## 2. still burst: the copies are shown for BURST_FRAMES views, then hidden.
##    - The lists overflow and mark pages partly rendered ([code]nanite.overflow_total[/code], [code]partial_pages[/code]).
##    - [code]pages.total_restored[/code] rises during the burst.
##    - No kept page stays unusable: [code]pages.forced[/code] counts the requested pages the previous view left scrolled
##      or partly rendered, and must be 0 in every view (the camera is still, so nothing scrolls and no page is new).
##    - Every view of the burst and of the redraws equals the view before the burst.
##    - The redraws finish once the copies are hidden: no static page is dirty or deferred, none is forced, and
##      nothing overflows.
##    - The GPU allocation check ([method RenderingServer.virtual_shadow_maps_get_check_result]) agrees with the CPU model,
##      at least once while the learned NextGeo budget weighs the pages ([code]deferral_weight_budget[/code]).
## 3. moving caster: a NextGeo slab appears and moves under the sheet, first without a burst (the reference), then with
##    the copies shown for BURST_FRAMES views while it is under the slats. A page under it keeps overflowing, and its old
##    depth holds the slab where it was. That may come back once; after that the page holds what the view drew of the
##    moving casters, over the slats' old depth. After 32 such views in a row it takes a coarser level, but the burst and
##    its redraws end before that. So the slab may lose its shadow during the burst, but
##    - it must not leave one behind: no pixel may be dark only because the slab was there more than MAX_OLD_VIEWS views
##      ago,
##    - the slats keep theirs: no pixel may be lighter than both without the burst and before the slab moved, and no kept
##      page may stay unusable ([code]pages.forced[/code] is 0 in every view),
##    - in the last MOVE_TAIL views the slab's shadow must be exactly where it belongs.
##    This scene cannot show a shadow Hi-Z built before the restore: a half-drawn sheet only lacks casters, so its Hi-Z
##    hides less, not more. A doctest guards that order ("An unfinished page gets its old depth back").
## 4. lasting burst: the slab stands still under the slats and the copies stay shown for LASTING_FRAMES views, so the
##    pages under it never finish.
##    - No page becomes unusable before view MISSED_VIEWS: until then they show the slats' shadow at full resolution.
##    - After that they do (a lookup takes a coarser level): the slab must not go without its shadow for good.
##    - Once the copies are hidden, the view is again what it was before the burst.
##
## Why a build without the restore fails: a page that lost a caster to a full list keeps VSM_ENTRY_SCROLLED until a
## later view redraws it whole.
## - [code]pages.forced[/code] is above 0 in the views after each overflow, because the allocation finds those pages.
## - Lookups skip such a page and take a coarser one. All pages under the sheet are in the same overflow, so the
##   shadow gets blocky edges or disappears: the views of the burst differ from the one before it.
## - [code]pages.total_restored[/code] and the allocation check's [code]deferral_weight_budget[/code] do not exist there.
## A build that restores moving casters' depth in every view fails the third part: their shadow stands still. So does one
## that drops the still casters' depth with it. That one fails the second part too: the copies count as moving casters
## for a few views after they are shown.
##
## Prints one "GODOTNEXT_RESULT <json>" line and exits 0 on pass, 1 on failure: also without --cull-capacity.
## User arguments: --cull-capacity=<n>, --copies=<n> (default COPIES), --out=<dir> (saves the views before, in and after
## the bursts as PNG).

const SceneArgs = preload("res://scenes/scene_args.gd")

const SIZE := 768
const CAMERA_HEIGHT := 9.0
const COPIES := 1000
const SLATS := 6
const SLAT_WIDTH := 0.6
const SLAT_LENGTH := 6.0
const SLAT_HEIGHT := 1.4
const SLAT_CELLS := Vector2i(16, 160)
# Above the shadow texels' size here (about 1 cm), so the cut keeps the slats' fine clusters.
const SLAT_BUMPS := 0.05
const MOVER_SIZE := Vector3(1.0, 0.1, 1.0)
const MOVER_HEIGHT := 0.4
const MOVER_REACH := 4.4
const SUN_DIRECTION := Vector3(0.35, -1.0, 0.2)
const SUN_MAX_DISTANCE := 20.0
const OPEN_FRAMES := 30
const MIN_FILL_FRAMES := 60
const CLEAN_FRAMES := 20
const SETTLE_LIMIT := 900
const BURST_FRAMES := 12
const DRAIN_LIMIT := 400
const CHECK_FROM := 5 # The learned budget needs a few views of read-backs.
const MAX_CHECKS := 3
const MOVE_FRAMES := 160
const MOVE_BURST := 40
const MOVE_TAIL := 40
const MISSED_VIEWS := 32 # RendererVirtualShadowMapStorage::PAGE_MISSED_VIEWS.
const LASTING_FRAMES := 48
const TOLERANCE := 2 # Of 255.
# One view of old depth, the view before it that drew the page, and some room for the wider edges of a filtered lookup.
const MAX_OLD_VIEWS := 4
# A pixel between two pages can blend the slab's shadow at two of its positions.
const MAX_BLENDED_PIXELS := 64
const MIN_SHADOWED_PIXELS := 20000

var _cap := 0
var _copy_count := COPIES
var _out := ""
var _viewport: SubViewport
var _sheet: MeshInstance3D
var _copies: Array[MeshInstance3D] = []
var _mover: MeshInstance3D
var _check_armed := false
var _checks := []
var _temp_files: Array[String] = []
var _failures := PackedStringArray()
var _result := {}


func _ready() -> void:
	_out = SceneArgs.value("--out", "")
	_cap = SceneArgs.int_value("--cull-capacity", 0)
	_copy_count = SceneArgs.int_value("--copies", COPIES)
	_result["cull_capacity"] = _cap
	_result["copies"] = _copy_count
	_result["driver"] = RenderingServer.get_current_rendering_driver_name()
	_result["device"] = RenderingServer.get_video_adapter_name()
	if _cap <= 0:
		_failures.append("--cull-capacity=<n> (a whole number from 1, the GODOT_DEV_VSM_CULL_CAPACITY value) is required")
	if _copy_count <= 0:
		_failures.append("--copies must be above 0, got %d" % _copy_count)
	if not _failures.is_empty():
		_finish.call_deferred()
		return
	ProjectSettings.set_setting("rendering/nextgeo/visibility_only", false)
	ProjectSettings.set_setting("rendering/nextgeo/max_pixel_error", 1.0)
	ProjectSettings.set_setting("rendering/lights_and_shadows/virtual_shadows/nanite_retry_rounds", 0)
	ProjectSettings.set_setting("rendering/lights_and_shadows/virtual_shadows/deferred_invalidation_budget", 0)
	ProjectSettings.set_setting("rendering/lights_and_shadows/virtual_shadows/smrt_rays_directional", 0)
	ProjectSettings.set_setting("rendering/lights_and_shadows/virtual_shadows/prefiltered_distant", false)
	_build_scene()
	_run_check.call_deferred()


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
	_viewport.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	_viewport.msaa_3d = Viewport.MSAA_DISABLED
	_viewport.screen_space_aa = Viewport.SCREEN_SPACE_AA_DISABLED
	_viewport.use_taa = false
	add_child(_viewport)
	var camera := Camera3D.new()
	camera.fov = 60.0
	camera.near = 0.05
	camera.far = 20.0
	camera.transform = Transform3D(Basis.looking_at(Vector3.DOWN, Vector3.FORWARD), Vector3(0.0, CAMERA_HEIGHT, 0.0))
	_viewport.add_child(camera)
	camera.current = true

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

	var sun := DirectionalLight3D.new()
	sun.directional_shadow_mode = DirectionalLight3D.SHADOW_ORTHOGONAL
	sun.directional_shadow_max_distance = SUN_MAX_DISTANCE
	sun.shadow_enabled = true
	sun.transform = Transform3D(Basis.looking_at(SUN_DIRECTION.normalized(), Vector3.FORWARD), Vector3(0.0, 8.0, 0.0))
	add_child(sun)

	var slats := _build_virtual(ImporterMesh.from_mesh(_make_slats()), "slats")
	var box := BoxMesh.new()
	box.size = MOVER_SIZE
	box.subdivide_width = 8
	box.subdivide_depth = 8
	var slab := _build_virtual(ImporterMesh.from_mesh(box), "slab")
	if slats == null or slab == null:
		return
	_result["sheet_clusters"] = slats.get_virtual_geometry().cluster_count
	_sheet = _add_caster(slats, white, Vector3(0.0, SLAT_HEIGHT, 0.0))
	for _i in _copy_count:
		_copies.append(_add_caster(slats, white, Vector3(0.0, SLAT_HEIGHT, 0.0)))
	_mover = _add_caster(slab, white, _mover_position(0))
	# Always in the dynamic layer: entering and leaving the static one would draw static pages outside the burst.
	_mover.shadow_cache_invalidation = GeometryInstance3D.SHADOW_CACHE_INVALIDATION_ALWAYS


func _make_slats() -> ArrayMesh:
	var rng := RandomNumberGenerator.new()
	rng.seed = 336
	var tool := SurfaceTool.new()
	tool.begin(Mesh.PRIMITIVE_TRIANGLES)
	var pitch := SLAT_LENGTH / float(SLATS)
	var row := SLAT_CELLS.x + 1
	for slat in SLATS:
		var left := (float(slat) + 0.5) * pitch - 0.5 * SLAT_LENGTH - 0.5 * SLAT_WIDTH
		for z in SLAT_CELLS.y + 1:
			for x in row:
				tool.add_vertex(Vector3(left + SLAT_WIDTH * float(x) / SLAT_CELLS.x, rng.randf_range(-SLAT_BUMPS, SLAT_BUMPS), SLAT_LENGTH * (float(z) / SLAT_CELLS.y - 0.5)))
		var first := slat * row * (SLAT_CELLS.y + 1)
		for z in SLAT_CELLS.y:
			for x in SLAT_CELLS.x:
				var i := first + z * row + x
				for corner in [i, i + 1, i + row, i + 1, i + row + 1, i + row]:
					tool.add_index(corner)
	tool.generate_normals()
	return tool.commit()


func _build_virtual(p_importer: ImporterMesh, p_tag: String) -> ArrayMesh:
	var path := "user://vsm_unfinished_pages_%s.ngm" % p_tag
	_temp_files.append(path)
	var err := p_importer.build_virtual_geometry(path)
	if err != OK:
		_failures.append("%s: build_virtual_geometry failed (err=%d)" % [p_tag, err])
		return null
	var mesh := p_importer.get_mesh()
	if mesh == null or mesh.get_virtual_geometry() == null:
		_failures.append("%s: the built mesh has no virtual geometry" % p_tag)
		return null
	return mesh


func _add_caster(p_mesh: ArrayMesh, p_material: Material, p_position: Vector3) -> MeshInstance3D:
	var caster := MeshInstance3D.new()
	caster.mesh = p_mesh
	caster.material_override = p_material
	caster.position = p_position
	caster.visible = false
	caster.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_SHADOWS_ONLY
	add_child(caster)
	return caster


func _mover_position(p_frame: int) -> Vector3:
	return Vector3(lerpf(-MOVER_REACH, MOVER_REACH, float(p_frame) / float(MOVE_FRAMES - 1)), MOVER_HEIGHT, 0.0)


func _show_copies(p_visible: bool) -> void:
	for copy in _copies:
		copy.visible = p_visible


# The view's red channel. White light on a white floor: the other channels hold the same.
func _capture(p_name: String = "") -> PackedByteArray:
	var image := _viewport.get_texture().get_image()
	if p_name != "" and _out != "":
		DirAccess.make_dir_recursive_absolute(_out)
		image.save_png(_out.path_join(p_name + ".png"))
	image.convert(Image.FORMAT_R8)
	return image.get_data()


func _changed_pixels(p_a: PackedByteArray, p_b: PackedByteArray) -> int:
	if p_a == p_b:
		return 0
	if p_a.size() != p_b.size():
		return maxi(p_a.size(), p_b.size())
	var changed := 0
	for i in p_a.size():
		if absi(p_a[i] - p_b[i]) > TOLERANCE:
			changed += 1
	return changed


func _info() -> Dictionary:
	return RenderingServer.virtual_shadow_maps_get_debug_info()


# The slab's dynamic layer is drawn in every view, so only the static layer comes to rest.
func _is_clean(p_pages: Dictionary) -> bool:
	return int(p_pages.get("dirty_static", -1)) == 0 and int(p_pages.get("deferred_static", -1)) == 0 and int(p_pages.get("forced", -1)) == 0


# Every overflow since the start. The counters arrive a few views late.
func _overflow_total(p_info: Dictionary) -> int:
	var nanite: Dictionary = p_info.get("nanite", {})
	return int(nanite.get("overflow_total", 0)) + int(nanite.get("overflow", 0))


# Renders until the static layer was complete for CLEAN_FRAMES views in a row.
func _settle(p_label: String) -> void:
	var clean := 0
	var pages := {}
	for i in SETTLE_LIMIT:
		await RenderingServer.frame_post_draw
		pages = _info().get("pages", {})
		clean = clean + 1 if _is_clean(pages) else 0
		if clean >= CLEAN_FRAMES and i >= MIN_FILL_FRAMES:
			_result[p_label + "_frames"] = i + 1
			return
	_failures.append("%s: still drawing pages after %d views: %s" % [p_label, SETTLE_LIMIT, str(pages)])


func _run_check() -> void:
	if not _failures.is_empty():
		_finish()
		return
	for _i in OPEN_FRAMES:
		await RenderingServer.frame_post_draw
	if not bool(_info().get("active", false)):
		_failures.append("virtual shadow maps are not active (run with GODOT_DEV_VSM=1)")
		_finish()
		return
	var open := _capture("open")
	_sheet.visible = true
	await _settle("fill")
	_check_setup(_info().get("nanite", {}))
	if not _failures.is_empty():
		_finish()
		return
	var before := _capture("before")
	await RenderingServer.frame_post_draw
	var unstable := _changed_pixels(before, _capture())
	if unstable > 0:
		_failures.append("the still view changes by itself (%d pixels): it cannot tell what the burst changed" % unstable)
	_result["shadowed_pixels"] = _changed_pixels(open, before)
	if int(_result["shadowed_pixels"]) < MIN_SHADOWED_PIXELS:
		_failures.append("the sheet shadows only %d pixels, expected at least %d" % [_result["shadowed_pixels"], MIN_SHADOWED_PIXELS])

	await _run_still_burst(before)
	_mover.visible = true
	await _settle("slab")
	await _run_moving_caster(_capture("before_moving"))
	await _run_lasting_burst()
	_finish()


func _check_setup(p_nanite: Dictionary) -> void:
	if not bool(p_nanite.get("active", false)) or not bool(p_nanite.get("gpu_counters_valid", false)):
		_failures.append("the NextGeo shadow pass did not run or returned no counters")
		return
	if int(p_nanite.get("cull_capacity_override", -1)) != _cap:
		_failures.append("nanite.cull_capacity_override is %d, not the argument %d (is GODOT_DEV_VSM_CULL_CAPACITY set?)" % [int(p_nanite.get("cull_capacity_override", -1)), _cap])
	if int(p_nanite.get("retry_rounds_configured", -1)) != 0:
		_failures.append("nanite.retry_rounds_configured is %d, expected 0 (is GODOT_DEV_VSM_RETRY_ROUNDS set?)" % int(p_nanite.get("retry_rounds_configured", -1)))


# Counts one view of a burst or of its redraws: p_seen collects what the checks need over all of them.
func _record_view(p_seen: Dictionary, p_frame: int) -> Dictionary:
	var info := _info()
	var pages: Dictionary = info.get("pages", {})
	var nanite: Dictionary = info.get("nanite", {})
	var forced := int(pages.get("forced", -1))
	if forced != 0:
		p_seen["unusable_views"] = int(p_seen.get("unusable_views", 0)) + 1
		p_seen["most_unusable"] = maxi(int(p_seen.get("most_unusable", 0)), forced)
		p_seen.get_or_add("first_unusable_view", p_frame)
	p_seen["new_pages"] = int(p_seen.get("new_pages", 0)) + int(pages.get("new", 0))
	p_seen["most_dirty"] = maxi(int(p_seen.get("most_dirty", 0)), int(pages.get("dirty", 0)))
	p_seen["most_deferred"] = maxi(int(p_seen.get("most_deferred", 0)), int(pages.get("deferred_static", 0)))
	p_seen["most_partial"] = maxi(int(p_seen.get("most_partial", 0)), int(nanite.get("partial_pages", 0)))
	p_seen["most_clusters"] = maxi(int(p_seen.get("most_clusters", 0)), int(nanite.get("directional_clusters", 0)))
	p_seen["most_nodes"] = maxi(int(p_seen.get("most_nodes", 0)), int(nanite.get("directional_peak_nodes", 0)))
	return info


# What a burst must have done (p_first and p_last: the debug info before it and after its redraws).
func _check_burst(p_label: String, p_seen: Dictionary, p_first: Dictionary, p_last: Dictionary, p_first_fallback: int = -1) -> void:
	p_seen["overflows"] = _overflow_total(p_last) - _overflow_total(p_first)
	if int(p_seen["overflows"]) <= 0 or int(p_seen["most_partial"]) <= 0:
		_failures.append("%s: %d copies did not overflow the capped lists (overflows=%d, partial_pages=%d): raise --copies" % [p_label, _copy_count, p_seen["overflows"], p_seen["most_partial"]])
	if int(p_seen["new_pages"]) != 0:
		_failures.append("%s: %d new pages in a view that stands still" % [p_label, p_seen["new_pages"]])
	if p_seen.has("unusable_views") and (p_first_fallback < 0 or int(p_seen["first_unusable_view"]) < p_first_fallback):
		_failures.append("%s: %d views found kept pages that the view before left unusable, up to %d pages (first: view %d)" % [p_label, p_seen["unusable_views"], p_seen["most_unusable"], p_seen["first_unusable_view"]])
	if int(p_seen["restored"]) <= 0:
		_failures.append("%s: pages.total_restored did not rise during the burst (%d)" % [p_label, p_seen["restored"]])


func _total_restored(p_info: Dictionary) -> int:
	return int(p_info.get("pages", {}).get("total_restored", -1))


func _run_still_burst(p_before: PackedByteArray) -> void:
	var seen := {}
	var first := _info()
	var info := first
	var changed_views := 0
	var most_changed := 0
	var clean := 0
	var finished := -1
	_show_copies(true)
	for i in BURST_FRAMES + DRAIN_LIMIT:
		if i == BURST_FRAMES:
			seen["restored"] = _total_restored(info) - _total_restored(first)
			_show_copies(false)
		if i >= CHECK_FROM and not _check_armed and _checks.size() < MAX_CHECKS:
			RenderingServer.virtual_shadow_maps_request_check()
			_check_armed = true
		await RenderingServer.frame_post_draw
		info = _record_view(seen, i)
		var view := _capture("still_burst_%d" % i if i == 0 or i == BURST_FRAMES - 1 else "")
		var changed := _changed_pixels(p_before, view)
		if changed > 0:
			changed_views += 1
			most_changed = maxi(most_changed, changed)
			seen.get_or_add("first_changed_view", i)
		_read_check(i)
		if i >= BURST_FRAMES:
			clean = clean + 1 if _is_clean(info.get("pages", {})) else 0
			if clean == CLEAN_FRAMES:
				finished = i - BURST_FRAMES - CLEAN_FRAMES + 1
				break
	_capture("still_after")
	seen["changed_views"] = changed_views
	seen["most_changed_pixels"] = most_changed
	seen["redraw_views"] = finished
	_result["still_burst"] = seen
	_check_burst("still burst", seen, first, info)
	if changed_views > 0:
		_failures.append("still burst: %d views differ from the one before the burst, by up to %d pixels (first: view %d)" % [changed_views, most_changed, seen["first_changed_view"]])
	if finished < 0:
		_failures.append("still burst: the redraws did not finish within %d views after the copies were hidden: %s" % [DRAIN_LIMIT, str(info.get("pages", {}))])
	elif int(info.get("nanite", {}).get("overflow", -1)) != 0:
		_failures.append("still burst: the lists still overflow with one sheet: raise --cull-capacity")
	_check_allocation_checks()


func _read_check(p_frame: int) -> void:
	if not _check_armed:
		return
	var check := RenderingServer.virtual_shadow_maps_get_check_result()
	if not bool(check.get("captured", false)):
		return
	_check_armed = false
	var allocation: Dictionary = check.get("allocation", {})
	_checks.append({"view": p_frame, "deferred_static": int(allocation.get("deferred_static", 0)), "weight": int(allocation.get("deferral_weight", -1)), "weight_budget": int(allocation.get("deferral_weight_budget", -1))})
	for failure in check.get("failures", PackedStringArray()):
		_failures.append("allocation check, view %d: %s" % [p_frame, failure])


func _check_allocation_checks() -> void:
	_result["allocation_checks"] = _checks
	var weighed := 0
	for check: Dictionary in _checks:
		weighed += 1 if int(check["weight_budget"]) >= 0 else 0
	if weighed == 0:
		_failures.append("no allocation check ran while the NextGeo budget weighed the pages (%d checks)" % _checks.size())


# One pass of the slab under the sheet, one step per view, with the copies shown from view p_burst on (-1: never).
func _move_slab(p_burst: int, r_seen: Dictionary) -> Array[PackedByteArray]:
	var views: Array[PackedByteArray] = []
	var first := _info()
	var info := first
	for i in MOVE_FRAMES:
		_mover.position = _mover_position(i)
		if p_burst >= 0 and i == p_burst:
			first = info
			_show_copies(true)
		if p_burst >= 0 and i == p_burst + BURST_FRAMES:
			r_seen["restored"] = _total_restored(info) - _total_restored(first)
			_show_copies(false)
		await RenderingServer.frame_post_draw
		info = _record_view(r_seen, i)
		var capture := p_burst >= 0 and (i == p_burst + BURST_FRAMES - 1 or i == MOVE_FRAMES - 1)
		views.append(_capture("moving_%d" % i if capture else ""))
	r_seen["first_info"] = first
	return views


func _run_moving_caster(p_before: PackedByteArray) -> void:
	var failures_before := _failures.size()
	var overflows_before := _overflow_total(_info())
	var reference := await _move_slab(-1, {})
	var moved := _changed_pixels(reference[0], reference[MOVE_FRAMES - 1])
	_mover.position = _mover_position(0)
	await _settle("slab_back")
	if _overflow_total(_info()) != overflows_before:
		_failures.append("moving caster: the lists overflow without the copies: raise --cull-capacity")
	if moved <= 0:
		_failures.append("moving caster: the slab's shadow does not move")
	var returned := _changed_pixels(p_before, _capture())
	if returned > 0:
		_failures.append("moving caster: the view differs by %d pixels with the slab back at its start" % returned)
	if _failures.size() > failures_before:
		return

	var seen := {}
	var views := await _move_slab(MOVE_BURST, seen)
	await _settle("after_moving_burst")
	var first: Dictionary = seen["first_info"]
	seen.erase("first_info")
	var most_wrong := 0
	var last_wrong_view := -1
	var most_left := 0
	var left_view := -1
	var most_lost := 0
	var lost_view := -1
	for i in MOVE_FRAMES:
		var wrong := _wrong_pixels(views, reference, p_before, i)
		if wrong["slats_lost"] > most_lost:
			most_lost = wrong["slats_lost"]
			lost_view = i
		if wrong["left_behind"] > most_left:
			most_left = wrong["left_behind"]
			left_view = i
		if wrong["all"] > 0:
			most_wrong = maxi(most_wrong, wrong["all"])
			last_wrong_view = i
		if i < MOVE_BURST and wrong["all"] > 0:
			_failures.append("moving caster: view %d differs from the reference pass before the burst starts" % i)
			break
	seen["most_wrong_pixels"] = most_wrong
	seen["last_wrong_view"] = last_wrong_view
	seen["most_left_behind_pixels"] = most_left
	seen["most_slats_lost_pixels"] = most_lost
	_result["moving_caster"] = seen
	_check_burst("moving caster", seen, first, _info())
	if most_left > MAX_BLENDED_PIXELS:
		_failures.append("moving caster: in view %d, %d pixels are still in the shadow of a slab that left them more than %d views before" % [left_view, most_left, MAX_OLD_VIEWS])
	if most_lost > 0:
		_failures.append("moving caster: in view %d, %d pixels lost the shadow of the slats, which stand still" % [lost_view, most_lost])
	if last_wrong_view >= MOVE_FRAMES - MOVE_TAIL:
		_failures.append("moving caster: the slab's shadow is still wrong in view %d, %d views after the burst" % [last_wrong_view, last_wrong_view - MOVE_BURST - BURST_FRAMES + 1])


func _run_lasting_burst() -> void:
	_mover.position = Vector3(0.0, MOVER_HEIGHT, 0.0)
	await _settle("slab_centered")
	var before := _capture("before_lasting")
	var seen := {}
	var first := _info()
	var info := first
	var most_lost := 0
	var lost_view := -1
	_show_copies(true)
	for i in LASTING_FRAMES:
		await RenderingServer.frame_post_draw
		info = _record_view(seen, i)
		var view := _capture("lasting_%d" % i if i == MISSED_VIEWS - 1 or i == LASTING_FRAMES - 1 else "")
		if i < MISSED_VIEWS:
			var lost := _slats_lost(before, view)
			if lost > most_lost:
				most_lost = lost
				lost_view = i
	seen["restored"] = _total_restored(info) - _total_restored(first)
	seen["most_slats_lost_pixels"] = most_lost
	_show_copies(false)
	await _settle("after_lasting_burst")
	seen["pixels_changed_after"] = _changed_pixels(before, _capture("after_lasting"))
	_result["lasting_burst"] = seen
	_check_burst("lasting burst", seen, first, _info(), MISSED_VIEWS)
	if most_lost > 0:
		_failures.append("lasting burst: in view %d, %d pixels lost the shadow of the slats" % [lost_view, most_lost])
	if not seen.has("unusable_views"):
		_failures.append("lasting burst: no page took a coarser level in %d views: the slab can stay without its shadow for good" % LASTING_FRAMES)
	if int(seen["pixels_changed_after"]) > 0:
		_failures.append("lasting burst: the view differs by %d pixels after the burst" % seen["pixels_changed_after"])


# Pixels lighter than in p_before that the slab does not shadow: x and z of the floor point under the slab's own shadow.
func _slats_lost(p_before: PackedByteArray, p_view: PackedByteArray) -> int:
	if p_view == p_before:
		return 0
	var texels_per_meter := 0.5 * SIZE / (CAMERA_HEIGHT * tan(deg_to_rad(30.0)))
	var drift := SUN_DIRECTION / -SUN_DIRECTION.y * MOVER_HEIGHT
	var half := 0.5 * Vector2(MOVER_SIZE.x, MOVER_SIZE.z) + Vector2(0.15, 0.15)
	var center := Vector2(SIZE, SIZE) * 0.5 + Vector2(drift.x, drift.z) * texels_per_meter
	var slab := Rect2(center - half * texels_per_meter, 2.0 * half * texels_per_meter)
	var lost := 0
	for i in p_view.size():
		if p_view[i] - p_before[i] > TOLERANCE and not slab.has_point(Vector2(i % SIZE, floori(i / float(SIZE)))):
			lost += 1
	return lost


# The pixels of view p_view that differ from the reference pass, and of those:
# - left_behind: too dark, and the slab last shadowed them like this more than MAX_OLD_VIEWS views earlier (but after
#   the burst started).
# - slats_lost: lighter than in p_before as well, the view of the slats with the slab at its start.
func _wrong_pixels(p_views: Array[PackedByteArray], p_reference: Array[PackedByteArray], p_before: PackedByteArray, p_view: int) -> Dictionary:
	var view := p_views[p_view]
	var expected := p_reference[p_view]
	var result := {"all": 0, "left_behind": 0, "slats_lost": 0}
	if view == expected:
		return result
	for i in view.size():
		if absi(view[i] - expected[i]) <= TOLERANCE:
			continue
		result["all"] += 1
		if view[i] > expected[i]:
			result["slats_lost"] += 1 if view[i] - p_before[i] > TOLERANCE else 0
			continue
		for earlier in range(p_view - 1, MOVE_BURST - 2, -1):
			if absi(view[i] - p_reference[earlier][i]) <= TOLERANCE:
				result["left_behind"] += 1 if p_view - earlier > MAX_OLD_VIEWS else 0
				break
	return result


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

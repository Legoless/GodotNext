extends Node3D
## NextGeo check of the two-phase Hi-Z test on BVH nodes and leaf groups, and of the page streaming that follows it.
##
## Every case plays the same frames twice, with rendering/nextgeo/occlusion off and on, at the same resident pages, and
## compares the frames bit for bit in half float: the settled view, then the very first frame after each change and the
## one after it. Occlusion may only drop what cannot be seen, so any differing pixel is a failure. Nothing in the scene
## is temporal or noisy (no TAA, no GI, no shadows, fixed exposure, time stopped), so both runs draw the same frame.
## The counters must also show that the new path ran: hidden children deferred and fewer clusters in the settled view,
## and leaf groups brought back by phase 2 on the frame that uncovers them.
##
## Then two streaming runs with occlusion on: from an empty pool, which must load fewer pages than without occlusion and
## end at the same picture, and with a pool too small for the view, whose uploads must stop and stay stopped.
##
## The meshes are built here, so the check needs no generated asset. It renders through its own SubViewports, so the
## window size does not matter. Everything it needs is set at run time; the occlusion setting is read every frame.
##
## Options after "--": --capture-dir=<dir> saves both images of every differing capture as PNG.
## Prints one line per case and NEXTGEO_GROUP_OCCLUSION_SUMMARY, and exits 0 on pass, 1 on failure.

const OCCLUSION := "rendering/nextgeo/occlusion"
const PIXEL_ERROR_SETTING := "rendering/nextgeo/max_pixel_error"
const TESSELLATION := "rendering/nextgeo/experimental/tessellation"
const FOLIAGE_WIND := "rendering/nextgeo/experimental/foliage_wind"
const POOL_MB := "rendering/limits/nextgeo/geometry_cache_mb"

const VIEW_SIZE := Vector2i(960, 540)
const FOV := 50.0
const WALL_SIZE := Vector2(16.0, 9.0)
const PIXEL_ERROR := 0.5
## Nearly the full-detail cut: small groups, so the offset cases have groups hidden close below the occluder's edge.
const FINE_PIXEL_ERROR := 0.1
## How far the vertex offset and the displacement may move the surface, in meters. Several groups wide.
const OFFSET_BOUND := 2.5

const SETTLE_FRAMES := 8
## A new material or view size may take a while to compile: a case starts once its image has not changed for this long.
const STABLE_MSEC := 500
const TIMEOUT_MSEC := 300000

const BIG_POOL_MB := 512
const SMALL_POOL_MB := 4
## Two half-lives of a page's replacement priority (240 frames each), so old priorities have decayed.
const STREAM_SETTLE_FRAMES := 480
const STREAM_QUIET_FRAMES := 60
const STREAM_MAX_FRAMES := 1800
## Longer than one half-life, so a slow cycle of replacements shows.
const STREAM_WATCH_FRAMES := 300
## Only for the run from an empty pool. A hidden group is not loaded, and its coarser stand-in may reach past the
## group's box by the simplification error, under a pixel, at the occluder's outline. 0.01% of the frame.
const MAX_STAND_IN_PIXELS := 51

const OFFSET_SHADER := """
shader_type spatial;
uniform sampler2D albedo_tex : source_color, filter_linear;
uniform float shift = 0.0;
void vertex() {
	VERTEX.x += shift;
}
void fragment() {
	ALBEDO = texture(albedo_tex, UV).rgb;
	ROUGHNESS = 1.0;
}
"""

const WORLD_OFFSET_SHADER := """
shader_type spatial;
render_mode world_vertex_coords;
uniform sampler2D albedo_tex : source_color, filter_linear;
uniform float shift = 0.0;
void vertex() {
	VERTEX.y += shift;
}
void fragment() {
	ALBEDO = texture(albedo_tex, UV).rgb;
	ROUGHNESS = 1.0;
}
"""

const DISPLACEMENT_SHADER := """
shader_type spatial;
uniform sampler2D albedo_tex : source_color, filter_linear;
void displacement() {
	DISPLACEMENT = 0.95 + 0.05 * sin(UV.x * 20.0);
}
void fragment() {
	ALBEDO = texture(albedo_tex, UV).rgb;
	ROUGHNESS = 1.0;
}
"""

var _view_a: SubViewport
var _view_b: SubViewport
var _camera_a: Camera3D
var _camera_b: Camera3D
var _wall: MeshInstance3D
var _sheet: MeshInstance3D
var _occluder: MeshInstance3D
var _offset_material: ShaderMaterial
var _world_offset_material: ShaderMaterial
var _displacement_material: ShaderMaterial

var _total_pages := 0
var _page_size := 0
var _capture_dir := ""
var _temp_files: Array[String] = []
var _failures: Array[String] = []
var _cases := 0
var _captures := 0
var _start_msec := 0
var _doing := "setup"
var _finished := false


func _ready() -> void:
	_start_msec = Time.get_ticks_msec()
	for argument in OS.get_cmdline_user_args():
		if argument.begins_with("--capture-dir="):
			_capture_dir = argument.trim_prefix("--capture-dir=")
			DirAccess.make_dir_recursive_absolute(_capture_dir)
	Engine.time_scale = 0.0 # Wind and TIME stand still, so a replayed frame is the same frame.
	DisplayServer.window_set_vsync_mode(DisplayServer.VSYNC_DISABLED)
	ProjectSettings.set_setting("rendering/nextgeo/debug_stats", true)
	ProjectSettings.set_setting("rendering/nextgeo/debug_stats_interval", 1)
	ProjectSettings.set_setting("rendering/nextgeo/visibility_only", false)
	ProjectSettings.set_setting("rendering/nextgeo/experimental/voxels", false) # Voxels turn the node and group test off.
	ProjectSettings.set_setting(POOL_MB, BIG_POOL_MB)
	_build_scene()
	if _failures.is_empty():
		_run()
	else:
		_finish()


func _process(_delta: float) -> void:
	if not _finished and Time.get_ticks_msec() - _start_msec > TIMEOUT_MSEC:
		_fail("%s did not end within %d s of the start" % [_doing, TIMEOUT_MSEC / 1000])
		_finish()


func _run() -> void:
	await _load_every_page()
	await _check_still("still", VIEW_SIZE)
	await _check_still("odd_size", Vector2i(641, 359))
	await _check_resize()
	await _check_orthographic()
	await _check_camera_cut()
	await _check_moving_object()
	await _check_mirrored()
	await _check_vertex_offset()
	await _check_world_offset()
	await _check_displacement()
	await _check_wind()
	await _check_two_views()
	await _check_empty_pool()
	await _check_small_pool()
	_check_page_order()
	_finish()


# ---------------------------------------------------------------- Scene


func _build_scene() -> void:
	get_viewport().disable_3d = true # So that the first SubViewport is the main 3D view, the one with occlusion.

	var texture := _make_texture()
	var material := StandardMaterial3D.new()
	material.albedo_texture = texture
	material.texture_filter = BaseMaterial3D.TEXTURE_FILTER_LINEAR
	material.roughness = 1.0
	_offset_material = _shader_material(OFFSET_SHADER, texture)
	_offset_material.vertex_offset_max = OFFSET_BOUND
	_world_offset_material = _shader_material(WORLD_OFFSET_SHADER, texture)
	_world_offset_material.vertex_offset_max = OFFSET_BOUND
	_displacement_material = _shader_material(DISPLACEMENT_SHADER, texture)
	_displacement_material.displacement_magnitude = OFFSET_BOUND
	_displacement_material.displacement_center = 0.0

	_wall = MeshInstance3D.new()
	_wall.mesh = _build_mesh("wall", WALL_SIZE, Vector2i(384, 216), material, false)
	add_child(_wall)
	_sheet = MeshInstance3D.new()
	_sheet.mesh = _build_mesh("sheet", Vector2(10.0, 10.0), Vector2i(288, 288), material, true)
	add_child(_sheet)

	# The occluder is an ordinary mesh: a unit box, placed and sized by its transform.
	var box := BoxMesh.new()
	var box_material := StandardMaterial3D.new()
	box_material.albedo_color = Color(0.75, 0.2, 0.15)
	box.material = box_material
	_occluder = MeshInstance3D.new()
	_occluder.mesh = box
	add_child(_occluder)

	var sun := DirectionalLight3D.new()
	sun.rotation_degrees = Vector3(-35.0, 25.0, 0.0)
	sun.shadow_enabled = false
	add_child(sun)
	var environment := Environment.new()
	environment.background_mode = Environment.BG_COLOR
	environment.background_color = Color(0.1, 0.25, 0.5)
	environment.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	environment.ambient_light_color = Color(0.4, 0.4, 0.4)
	environment.tonemap_mode = Environment.TONE_MAPPER_LINEAR
	var world_environment := WorldEnvironment.new()
	world_environment.environment = environment
	add_child(world_environment)

	_view_a = _add_view()
	_camera_a = _add_camera(_view_a)
	_view_b = _add_view()
	_camera_b = _add_camera(_view_b)
	_view_b.render_target_update_mode = SubViewport.UPDATE_DISABLED


func _add_view() -> SubViewport:
	var view := SubViewport.new()
	view.size = VIEW_SIZE
	view.world_3d = get_viewport().find_world_3d()
	view.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	view.use_hdr_2d = true # Half-float images: an 8-bit image would hide small differences.
	view.use_taa = false
	view.use_debanding = false
	view.msaa_3d = Viewport.MSAA_DISABLED
	view.screen_space_aa = Viewport.SCREEN_SPACE_AA_DISABLED
	view.scaling_3d_mode = Viewport.SCALING_3D_MODE_BILINEAR
	view.scaling_3d_scale = 1.0
	add_child(view)
	return view


func _add_camera(p_view: SubViewport) -> Camera3D:
	var camera := Camera3D.new()
	p_view.add_child(camera)
	camera.current = true
	return camera


func _shader_material(p_code: String, p_texture: Texture2D) -> ShaderMaterial:
	var shader := Shader.new()
	shader.code = p_code
	var material := ShaderMaterial.new()
	material.shader = shader
	material.set_shader_parameter("albedo_tex", p_texture)
	return material


## Random colored texels, so a surface that is missing or out of place changes the picture.
func _make_texture() -> ImageTexture:
	var random := RandomNumberGenerator.new()
	random.seed = 7
	var image := Image.create(256, 256, false, Image.FORMAT_RGBA8)
	for y in 256:
		for x in 256:
			image.set_pixel(x, y, Color(random.randf_range(0.2, 1.0), random.randf_range(0.2, 1.0), random.randf_range(0.2, 1.0)))
	return ImageTexture.create_from_image(image)


## A bumpy sheet facing +Z, centered on the origin. The fine jitter keeps every simplification step from being free. The
## normals lean towards +X, so the displacement moves the surface mostly sideways, past an occluder's edge.
func _build_mesh(p_name: String, p_size: Vector2, p_cells: Vector2i, p_material: Material, p_wind: bool) -> ArrayMesh:
	var columns := p_cells.x + 1
	var rows := p_cells.y + 1
	var vertices := PackedVector3Array()
	var normals := PackedVector3Array()
	var tangents := PackedFloat32Array()
	var uvs := PackedVector2Array()
	vertices.resize(columns * rows)
	normals.resize(columns * rows)
	tangents.resize(columns * rows * 4)
	uvs.resize(columns * rows)
	for row in rows:
		for column in columns:
			var index := row * columns + column
			var uv := Vector2(float(column) / float(p_cells.x), float(row) / float(p_cells.y))
			var x := (uv.x - 0.5) * p_size.x
			var y := (uv.y - 0.5) * p_size.y
			var jitter := fposmod(sin(float(column * 127 + row * 311)) * 43758.5453, 1.0) - 0.5
			var z := 0.22 * sin(2.1 * x + 0.7) * cos(1.7 * y) + 0.1 * sin(5.3 * x + 1.3 * y) + 0.024 * jitter
			var normal := Vector3(0.9 + 0.1 * sin(3.1 * x), 0.12 * cos(2.3 * y), 0.43).normalized()
			var tangent := Vector3(normal.z, 0.0, -normal.x).normalized()
			vertices[index] = Vector3(x, y, z)
			normals[index] = normal
			tangents[index * 4] = tangent.x
			tangents[index * 4 + 1] = tangent.y
			tangents[index * 4 + 2] = tangent.z
			tangents[index * 4 + 3] = 1.0
			uvs[index] = uv
	var indices := PackedInt32Array()
	indices.resize(p_cells.x * p_cells.y * 6)
	var next := 0
	for row in p_cells.y:
		for column in p_cells.x:
			var corner := row * columns + column
			indices[next] = corner
			indices[next + 1] = corner + columns
			indices[next + 2] = corner + 1
			indices[next + 3] = corner + 1
			indices[next + 4] = corner + columns
			indices[next + 5] = corner + columns + 1
			next += 6
	var arrays := []
	arrays.resize(Mesh.ARRAY_MAX)
	arrays[Mesh.ARRAY_VERTEX] = vertices
	arrays[Mesh.ARRAY_NORMAL] = normals
	arrays[Mesh.ARRAY_TANGENT] = tangents
	arrays[Mesh.ARRAY_TEX_UV] = uvs
	arrays[Mesh.ARRAY_INDEX] = indices

	var path := "user://nextgeo_group_occlusion_%d_%s.ngm" % [OS.get_process_id(), p_name]
	_temp_files.append(path)
	var importer := ImporterMesh.new()
	importer.add_surface(Mesh.PRIMITIVE_TRIANGLES, arrays, [], {}, p_material)
	var error := importer.build_virtual_geometry(path, false, false, p_wind)
	var mesh := importer.get_mesh()
	if error != OK or mesh == null or mesh.get_virtual_geometry() == null:
		_fail("build_virtual_geometry(%s) failed (error %d)" % [p_name, error])
		return mesh
	var data := mesh.get_virtual_geometry()
	print("NEXTGEO_GROUP_OCCLUSION_MESH name=%s triangles=%d clusters=%d groups=%d pages=%d page_size=%d dag_depth=%d" % [
		p_name, indices.size() / 3, data.cluster_count, data.group_count, data.page_count, data.page_size, data.dag_depth])
	if data.group_count < 100 or data.page_count < 64:
		_fail("%s has %d groups in %d pages; this check needs at least 100 in 64" % [p_name, data.group_count, data.page_count])
	_total_pages += data.page_count
	_page_size = maxi(_page_size, data.page_size)
	return mesh


# ---------------------------------------------------------------- Stage


## The scene every case starts from: the wall fills the view and a plain box hides the left two thirds of it.
func _reset(p_size: Vector2i, p_pixel_error: float, p_material: Material = null) -> void:
	ProjectSettings.set_setting(PIXEL_ERROR_SETTING, p_pixel_error)
	ProjectSettings.set_setting(TESSELLATION, false)
	ProjectSettings.set_setting(FOLIAGE_WIND, false)
	get_world_3d().wind_strength = 0.0
	_view_a.size = p_size
	_view_a.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	_view_b.render_target_update_mode = SubViewport.UPDATE_DISABLED
	_camera_a.set_perspective(FOV, 0.1, 200.0)
	_camera_a.look_at_from_position(Vector3(0.0, 0.0, 10.5), Vector3.ZERO)
	_wall.visible = true
	_wall.transform = Transform3D.IDENTITY
	_wall.material_override = p_material
	_sheet.visible = false
	_place_occluder(Vector3(-3.0, 0.0, 3.0), Vector3(9.0, 12.0, 0.5))


func _place_occluder(p_centre: Vector3, p_size: Vector3) -> void:
	_occluder.visible = true
	_occluder.transform = Transform3D(Basis.from_scale(p_size), p_centre)


## The wall turned upright (its +X points up) and wholly behind the occluder, which spans the view and ends just above
## the wall's top. What the vertex shader or the displacement lifts past that edge must be drawn.
func _reset_upright(p_material: Material) -> void:
	_reset(VIEW_SIZE, FINE_PIXEL_ERROR, p_material)
	_camera_a.look_at_from_position(Vector3(0.0, 0.0, 18.0), Vector3.ZERO)
	_wall.transform = Transform3D(Basis(Vector3(0.0, 0.0, 1.0), PI * 0.5), Vector3(0.0, -3.5, 0.0))
	_place_occluder_below(4.8, 4.5, 18.0)


## A box across the whole view, at depth p_z, that hides what lies below height p_top at z = 0.
func _place_occluder_below(p_top: float, p_z: float, p_camera_z: float) -> void:
	var edge := p_top * (p_camera_z - p_z) / p_camera_z
	_place_occluder(Vector3(0.0, edge - 15.0, p_z), Vector3(60.0, 30.0, 0.5))


func _uncover() -> void:
	_occluder.visible = false


func _cover() -> void:
	_occluder.visible = true


## A change played on one frame. p_reveals: it uncovers hidden groups, so phase 2 must bring some back on that frame.
## p_hides: the frame after it must hide groups again.
func _step(p_label: String, p_change: Callable, p_reveals: bool, p_hides := false) -> Dictionary:
	return { "label": p_label, "change": p_change, "reveals": p_reveals, "hides": p_hides }


# ---------------------------------------------------------------- Cases


func _check_still(p_name: String, p_size: Vector2i) -> void:
	await _compare(p_name, _reset.bind(p_size, PIXEL_ERROR), [
		_step("uncover", _uncover, true),
		_step("cover", _cover, false, true),
	])


func _check_resize() -> void:
	var shrink_and_cover := func() -> void:
		_view_a.size = Vector2i(641, 359)
		_cover()
	await _compare("resize", _reset.bind(VIEW_SIZE, PIXEL_ERROR), [
		_step("to_800x600", func() -> void: _view_a.size = Vector2i(800, 600), false, true),
		_step("uncover", _uncover, true),
		_step("to_641x359_covered", shrink_and_cover, false, true),
	])


func _check_orthographic() -> void:
	var reset := func() -> void:
		_reset(VIEW_SIZE, PIXEL_ERROR)
		_camera_a.set_orthogonal(9.8, 0.1, 200.0)
	await _compare("orthographic", reset, [
		_step("uncover", _uncover, true),
	])


func _check_camera_cut() -> void:
	await _compare("camera_cut", _reset.bind(VIEW_SIZE, PIXEL_ERROR), [
		_step("cut", func() -> void: _camera_a.look_at_from_position(Vector3(-9.0, 1.0, 9.0), Vector3(-2.0, 0.0, 0.0)), true, true),
		_step("cut_back", func() -> void: _camera_a.look_at_from_position(Vector3(0.0, 0.0, 10.5), Vector3.ZERO), true, true),
	])


## A small copy of the wall shows a strip past the occluder's edge, jumps out into the open and turns, then goes back.
func _check_moving_object() -> void:
	var small := Basis.from_scale(Vector3(0.45, 0.45, 0.45))
	var hidden := Transform3D(small, Vector3(-1.2, 0.0, 0.0))
	var shown := Transform3D(Basis(Vector3(0.0, 0.0, 1.0), deg_to_rad(10.0)) * small, Vector3(4.5, 0.5, 0.0))
	var reset := func() -> void:
		_reset(VIEW_SIZE, PIXEL_ERROR)
		_wall.transform = hidden
	await _compare("moving_object", reset, [
		_step("move_out", func() -> void: _wall.transform = shown, true),
		_step("move_back", func() -> void: _wall.transform = hidden, false, true),
	])


func _check_mirrored() -> void:
	var turn := Basis(Vector3.UP, deg_to_rad(20.0)) * Basis(Vector3(0.0, 0.0, 1.0), deg_to_rad(8.0))
	var reset := func() -> void:
		_reset(VIEW_SIZE, PIXEL_ERROR)
		_wall.transform = Transform3D(turn * Basis.from_scale(Vector3(-1.15, 0.8, 1.4)), Vector3.ZERO)
	await _compare("scaled_mirrored", reset, [
		_step("uncover", _uncover, true),
	])


func _check_vertex_offset() -> void:
	var reset := func() -> void:
		_offset_material.set_shader_parameter("shift", 2.4)
		_reset_upright(_offset_material)
	await _compare("vertex_offset", reset, [
		_step("offset_changes", func() -> void: _offset_material.set_shader_parameter("shift", 1.6), false),
		_step("uncover", _uncover, true),
	])


## The wall squashed to half its height, its top where it was, and lifted in world space. The bound allows a world offset by
## the largest scale, here twice what it is along the squashed axis, so the boxes must grow by that much there.
func _check_world_offset() -> void:
	var reset := func() -> void:
		_world_offset_material.set_shader_parameter("shift", 2.4)
		_reset_upright(_world_offset_material)
		_wall.transform = Transform3D(_wall.transform.basis * Basis.from_scale(Vector3(0.5, 1.0, 1.0)), _wall.transform.origin + Vector3(0.0, WALL_SIZE.x * 0.25, 0.0))
	await _compare("world_offset_squashed", reset, [
		_step("offset_changes", func() -> void: _world_offset_material.set_shader_parameter("shift", 1.6), false),
		_step("uncover", _uncover, true),
	])


func _check_displacement() -> void:
	var reset := func() -> void:
		_reset_upright(_displacement_material)
		ProjectSettings.set_setting(TESSELLATION, true)
	await _compare("displacement", reset, [
		_step("uncover", _uncover, true),
	])


## The sheet's trunk lies along the view's horizontal, so wind from below lifts its far end past the occluder's edge.
func _check_wind() -> void:
	var reset := func() -> void:
		_reset(VIEW_SIZE, FINE_PIXEL_ERROR)
		_wall.visible = false
		_sheet.visible = true
		_sheet.transform = Transform3D(Basis(Vector3(0.0, 0.0, 1.0), PI * 0.5), Vector3(0.0, -1.0, 0.0))
		_camera_a.look_at_from_position(Vector3(0.0, 0.0, 16.0), Vector3.ZERO)
		_place_occluder_below(4.15, 3.5, 16.0)
		ProjectSettings.set_setting(FOLIAGE_WIND, true)
		get_world_3d().wind_direction = Vector3.UP
		get_world_3d().wind_strength = 20.0
	await _compare("wind", reset, [
		_step("wind_turns", func() -> void: get_world_3d().wind_direction = Vector3.DOWN, false),
		_step("wind_turns_back", func() -> void: get_world_3d().wind_direction = Vector3.UP, false),
		_step("uncover", _uncover, true),
	])


## Two views of the same size with different cameras. Only the main view has a Hi-Z, and there is one for both: when
## the other view becomes the main one, the Hi-Z of the first must not be used for it.
func _check_two_views() -> void:
	var reset := func() -> void:
		_reset(VIEW_SIZE, PIXEL_ERROR)
		_camera_b.set_perspective(FOV, 0.1, 200.0)
		_camera_b.look_at_from_position(Vector3(-9.0, 1.0, 9.0), Vector3(-2.0, 0.0, 0.0))
		_view_b.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	var swap_views := func() -> void:
		_view_a.render_target_update_mode = SubViewport.UPDATE_ALWAYS
		_view_b.render_target_update_mode = SubViewport.UPDATE_DISABLED
	await _compare("two_views", reset, [
		_step("only_b", func() -> void: _view_a.render_target_update_mode = SubViewport.UPDATE_DISABLED, false, true),
		_step("only_a", swap_views, false, true),
		_step("both", func() -> void: _view_b.render_target_update_mode = SubViewport.UPDATE_ALWAYS, false),
		_step("uncover", _uncover, false),
	], true)


# ---------------------------------------------------------------- Comparison


func _compare(p_name: String, p_reset: Callable, p_steps: Array, p_both_views := false) -> void:
	_doing = p_name
	_cases += 1
	var failures_before := _failures.size()
	ProjectSettings.set_setting(OCCLUSION, false)
	p_reset.call()
	await _wait_until_stable()
	_check_route(p_name, _wall if _wall.visible else _sheet)

	var pages_before := RenderingServer.virtual_geometry_get_routing_counters()
	var off: Array[Dictionary] = await _play(false, p_reset, p_steps, p_both_views)
	var on: Array[Dictionary] = await _play(true, p_reset, p_steps, p_both_views)
	var pages_after := RenderingServer.virtual_geometry_get_routing_counters()
	for key: String in ["resident_pages", "page_uploads", "page_evictions"]:
		if int(pages_before.get(key, -1)) != int(pages_after.get(key, -2)):
			_fail("%s: %s went from %s to %s, so the two runs did not have the same pages" % [p_name, key, pages_before.get(key), pages_after.get(key)])

	var pixels_off := 0
	var revealed := PackedStringArray()
	for index in off.size():
		var label := "%s/%s" % [p_name, off[index]["label"]]
		_captures += 1
		_check_counters(label, off[index], on[index])
		pixels_off += _compare_images(label, off[index], on[index])
		if index == 0:
			_check_hides(label, off[index], on[index])
			continue
		var step: Dictionary = p_steps[(index - 1) / 2]
		var first_frame := index % 2 == 1
		if first_frame and bool(step["reveals"]):
			revealed.append("%s:%d" % [step["label"], _stat(on[index], "phase2_groups")])
			if _stat(on[index], "phase2_groups") <= 0:
				_fail("%s: phase 2 brought no leaf group back on the frame that uncovers the mesh" % label)
			_check_change(label, off[index - 1], off[index])
		if not first_frame and bool(step["hides"]):
			_check_hides(label, off[index], on[index])

	if pixels_off > 0:
		# Tell a fault of occlusion from a scene that never draws the same frame twice.
		var again: Array[Dictionary] = await _play(false, p_reset, p_steps, p_both_views)
		var unstable := 0
		for index in off.size():
			for view in off[index]["images"].size():
				unstable += _count_different(off[index]["images"][view], again[index]["images"][view])
		print("NEXTGEO_GROUP_OCCLUSION_CONTROL case=%s different_px_between_two_runs_without_occlusion=%d" % [p_name, unstable])

	print("NEXTGEO_GROUP_OCCLUSION case=%s captures=%d different_px=%d clusters_off=%d clusters_on=%d deferred_children=%d phase2_groups=[%s] resident_pages=%s result=%s" % [
		p_name, off.size(), pixels_off, _stat(off[0], "clusters"), _stat(on[0], "clusters"), _stat(on[0], "hiz_deferred_children"),
		", ".join(revealed), pages_after.get("resident_pages"), "PASS" if _failures.size() == failures_before else "FAIL"])


## Plays a case once: the settled view, then for every step the frame it lands on and the next one.
func _play(p_occlusion: bool, p_reset: Callable, p_steps: Array, p_both_views: bool) -> Array[Dictionary]:
	var captures: Array[Dictionary] = []
	ProjectSettings.set_setting(OCCLUSION, p_occlusion)
	p_reset.call()
	await _frames(SETTLE_FRAMES)
	_grab("", p_both_views) # Reading back drains the older stats, so the next read gets its own frame's.
	await _frames(1)
	captures.append(_grab("settled", p_both_views))
	for step: Dictionary in p_steps:
		(step["change"] as Callable).call()
		await _frames(1)
		captures.append(_grab(step["label"], p_both_views))
		await _frames(1)
		captures.append(_grab("%s+1" % step["label"], p_both_views))
	return captures


func _frames(p_count: int) -> void:
	for i in p_count:
		await RenderingServer.frame_post_draw


## Runs until the first view's image has not changed for STABLE_MSEC.
func _wait_until_stable() -> void:
	var last := PackedByteArray()
	var since := Time.get_ticks_msec()
	while Time.get_ticks_msec() - since < STABLE_MSEC and not _finished:
		await _frames(4)
		var data := _view_a.get_texture().get_image().get_data()
		if data != last:
			last = data
			since = Time.get_ticks_msec()


## The images and counters of the frame just drawn. Call it straight after RenderingServer.frame_post_draw.
func _grab(p_label: String, p_both_views: bool) -> Dictionary:
	var images: Array[Image] = []
	var views: Array[SubViewport] = [_view_a]
	if p_both_views:
		views.append(_view_b)
	for view in views:
		var image := view.get_texture().get_image()
		if image.get_format() != Image.FORMAT_RGBAH:
			image.convert(Image.FORMAT_RGBAH)
		images.append(image)
	return {
		"label": p_label,
		"frame": Engine.get_frames_drawn(),
		"images": images,
		"stats": RenderingServer.virtual_geometry_get_debug_stats(_view_a.get_viewport_rid()),
	}


func _stat(p_capture: Dictionary, p_key: String) -> int:
	return int((p_capture["stats"] as Dictionary).get(p_key, -1))


func _check_counters(p_label: String, p_off: Dictionary, p_on: Dictionary) -> void:
	for occlusion: bool in [false, true]:
		var mode := "occlusion on" if occlusion else "occlusion off"
		var capture := p_on if occlusion else p_off
		if _stat(capture, "render_frame") != int(capture["frame"]):
			_fail("%s, %s: the counters are of frame %d, not of frame %d" % [p_label, mode, _stat(capture, "render_frame"), capture["frame"]])
		if _stat(capture, "overflow") != 0 or _stat(capture, "dicing_overflow") > 0:
			_fail("%s, %s: overflow=%d dicing_overflow=%d" % [p_label, mode, _stat(capture, "overflow"), _stat(capture, "dicing_overflow")])
		if _stat(capture, "clusters") <= 0:
			_fail("%s, %s: no cluster was drawn" % [p_label, mode])
	var off: Dictionary = p_off["stats"]
	var on: Dictionary = p_on["stats"]
	if bool(off.get("occlusion", true)) or not bool(on.get("occlusion", false)):
		_fail("%s: the occlusion setting did not take effect (off run %s, on run %s)" % [p_label, off.get("occlusion"), on.get("occlusion")])
	if not bool(off.get("cut_match", false)):
		_fail("%s: without occlusion the cut differs from the CPU reference, so its image is no reference" % p_label)
	if _stat(p_off, "hiz_deferred_children") != 0 or _stat(p_off, "phase2_groups") != 0:
		_fail("%s: children were deferred with occlusion off" % p_label)
	if _stat(p_on, "clusters") > _stat(p_off, "clusters"):
		_fail("%s: occlusion draws more clusters (%d) than its absence (%d)" % [p_label, _stat(p_on, "clusters"), _stat(p_off, "clusters")])
	if float(off.get("adaptive_error_scale", -1.0)) != float(on.get("adaptive_error_scale", -2.0)):
		_fail("%s: the two runs used different error scales (%s, %s)" % [p_label, off.get("adaptive_error_scale"), on.get("adaptive_error_scale")])


## The occluder is in front: the node and group test must hide part of the mesh.
func _check_hides(p_label: String, p_off: Dictionary, p_on: Dictionary) -> void:
	if _stat(p_on, "hiz_deferred_children") <= 0:
		_fail("%s: no BVH node or leaf group was deferred" % p_label)
	if _stat(p_on, "clusters") >= _stat(p_off, "clusters"):
		_fail("%s: occlusion saved no cluster (%d with it, %d without)" % [p_label, _stat(p_on, "clusters"), _stat(p_off, "clusters")])


## A reveal that changes less than 1% of the frame would prove nothing.
func _check_change(p_label: String, p_before: Dictionary, p_after: Dictionary) -> void:
	var before: Image = p_before["images"][0]
	var changed := _count_different(before, p_after["images"][0])
	if changed * 100 < before.get_width() * before.get_height():
		_fail("%s: only %d pixels change, so the case shows nothing" % [p_label, changed])


func _compare_images(p_label: String, p_off: Dictionary, p_on: Dictionary) -> int:
	var total := 0
	for view in p_off["images"].size():
		var a: Image = p_off["images"][view]
		var b: Image = p_on["images"][view]
		var different := _count_different(a, b)
		if different == 0:
			continue
		total += different
		_fail("%s, view %d: %s" % [p_label, view, _describe_difference(a, b)])
		_save_images("%s_view%d" % [p_label.replace("/", "_"), view], a, b)
	return total


## Pixels whose bits differ; the whole image when the sizes differ.
func _count_different(p_a: Image, p_b: Image) -> int:
	if p_a.get_size() != p_b.get_size():
		return p_a.get_width() * p_a.get_height()
	var bytes_a := p_a.get_data()
	var bytes_b := p_b.get_data()
	if bytes_a == bytes_b:
		return 0
	var a := bytes_a.to_int64_array() # One half-float RGBA pixel is 8 bytes.
	var b := bytes_b.to_int64_array()
	var different := 0
	for i in a.size():
		if a[i] != b[i]:
			different += 1
	return different


func _describe_difference(p_a: Image, p_b: Image) -> String:
	if p_a.get_size() != p_b.get_size():
		return "the images are %s and %s" % [p_a.get_size(), p_b.get_size()]
	var count := 0
	var largest := 0.0
	var low := p_a.get_size()
	var high := Vector2i(-1, -1)
	for y in p_a.get_height():
		for x in p_a.get_width():
			var a := p_a.get_pixel(x, y)
			var b := p_b.get_pixel(x, y)
			if a == b:
				continue
			count += 1
			largest = maxf(largest, maxf(absf(a.r - b.r), maxf(absf(a.g - b.g), absf(a.b - b.b))))
			low = Vector2i(mini(low.x, x), mini(low.y, y))
			high = Vector2i(maxi(high.x, x), maxi(high.y, y))
	return "%d pixels differ between occlusion off and on, by up to %.4f, within %s to %s" % [count, largest, low, high]


func _save_images(p_name: String, p_off: Image, p_on: Image) -> void:
	if _capture_dir.is_empty():
		return
	for entry: Array in [["off", p_off], ["on", p_on]]:
		var image: Image = (entry[1] as Image).duplicate()
		image.convert(Image.FORMAT_RGBA8)
		image.linear_to_srgb()
		image.save_png(_capture_dir.path_join("%s_%s.png" % [p_name, entry[0]]))


func _check_route(p_label: String, p_instance: MeshInstance3D) -> void:
	var stats := RenderingServer.virtual_geometry_get_debug_stats(p_instance.get_instance())
	var surfaces: Array = stats.get("surfaces", [])
	var surface: Dictionary = (surfaces[0] as Dictionary) if not surfaces.is_empty() else stats
	if String(surface.get("route", "")) != "virtual":
		_fail("%s: the mesh is not drawn as virtual geometry (route '%s', reason '%s')" % [p_label, surface.get("route", ""), surface.get("reason", "")])


# ---------------------------------------------------------------- Streaming


func _counter(p_key: String) -> int:
	return int(RenderingServer.virtual_geometry_get_routing_counters().get(p_key, -1))


func _pages_pending() -> bool:
	return bool(RenderingServer.virtual_geometry_get_debug_stats(_view_a.get_viewport_rid()).get("page_streaming_pending", true))


## Waits at least p_least frames and until no page was uploaded for STREAM_QUIET_FRAMES. With p_until_idle no request may
## be open either. Returns the frames waited, or -1 when uploads never stop.
func _wait_for_quiet(p_least: int, p_until_idle: bool) -> int:
	var uploads := _counter("page_uploads")
	var quiet := 0
	for frame in STREAM_MAX_FRAMES:
		await _frames(1)
		var now := _counter("page_uploads")
		quiet = quiet + 1 if now == uploads else 0
		uploads = now
		if frame >= p_least and quiet >= STREAM_QUIET_FRAMES and not (p_until_idle and _pages_pending()):
			return frame + 1
	return -1


## Asks for every page of both meshes, so that the compared runs never stream.
func _load_every_page() -> void:
	_doing = "loading every page"
	ProjectSettings.set_setting(OCCLUSION, false)
	_reset(VIEW_SIZE, 0.0)
	_uncover()
	_camera_a.look_at_from_position(Vector3(0.0, 0.0, 30.0), Vector3.ZERO)
	_wall.transform = Transform3D(Basis.IDENTITY, Vector3(-9.0, 0.0, 0.0))
	_sheet.visible = true
	_sheet.transform = Transform3D(Basis.IDENTITY, Vector3(7.0, 0.0, 0.0))
	var waited := await _wait_for_quiet(STREAM_QUIET_FRAMES, true)
	_check_route("wall", _wall)
	_check_route("sheet", _sheet)
	print("NEXTGEO_GROUP_OCCLUSION_LOAD frames=%d resident_pages=%d total_pages=%d bvh_levels=%s" % [
		waited, _counter("resident_pages"), _total_pages,
		RenderingServer.virtual_geometry_get_debug_stats(_view_a.get_viewport_rid()).get("bvh_levels")])
	if waited < 0:
		_fail("the pages of both meshes never finished loading")
	if _counter("resident_pages") <= _counter("pinned_pages"):
		_fail("no page was streamed in")


## From an empty pool with room for everything: occlusion must load fewer pages and still end at the picture drawn with
## every page resident. This is what shows a page that is needed and never asked for.
func _check_empty_pool() -> void:
	_doing = "empty_pool"
	_cases += 1
	var failures_before := _failures.size()
	ProjectSettings.set_setting(OCCLUSION, false)
	_reset(VIEW_SIZE, PIXEL_ERROR)
	await _wait_until_stable()
	var reference := _grab("reference", false)
	var resident := PackedInt64Array()
	var different := PackedInt64Array()
	for occlusion: bool in [false, true]:
		var mode := "on" if occlusion else "off"
		ProjectSettings.set_setting(OCCLUSION, occlusion)
		await _frames(SETTLE_FRAMES)
		# Another pool size empties the pool; only the pinned root pages stay.
		ProjectSettings.set_setting(POOL_MB, BIG_POOL_MB if occlusion else BIG_POOL_MB - 1)
		await _frames(1)
		if _counter("resident_pages") * 2 > _total_pages:
			_fail("empty_pool, occlusion %s: the new pool size left %d pages resident" % [mode, _counter("resident_pages")])
		var waited := await _wait_for_quiet(STREAM_QUIET_FRAMES, true)
		if waited < 0:
			_fail("empty_pool, occlusion %s: loading did not end within %d frames" % [mode, STREAM_MAX_FRAMES])
		var result := _grab("empty_pool_%s" % mode, false)
		_captures += 1
		resident.append(_counter("resident_pages"))
		var pixels := _count_different(reference["images"][0], result["images"][0])
		different.append(pixels)
		if pixels > MAX_STAND_IN_PIXELS:
			_fail("empty_pool, occlusion %s, against every page resident: %s" % [mode, _describe_difference(reference["images"][0], result["images"][0])])
			_save_images("empty_pool_%s" % mode, reference["images"][0], result["images"][0])
	if resident[1] >= resident[0]:
		_fail("empty_pool: occlusion loaded %d pages, its absence %d" % [resident[1], resident[0]])
	print("NEXTGEO_GROUP_OCCLUSION case=empty_pool resident_off=%d resident_on=%d different_px_off=%d different_px_on=%d allowed_px=%d result=%s" % [
		resident[0], resident[1], different[0], different[1], MAX_STAND_IN_PIXELS, "PASS" if _failures.size() == failures_before else "FAIL"])


## A still view that wants more pages than the pool holds: once settled, no page may be loaded or evicted any more. Then
## the same after the occluder is gone and the view wants other pages.
func _check_small_pool() -> void:
	ProjectSettings.set_setting(OCCLUSION, true)
	_reset(VIEW_SIZE, FINE_PIXEL_ERROR)
	await _frames(SETTLE_FRAMES)
	ProjectSettings.set_setting(POOL_MB, SMALL_POOL_MB)
	for case_name: String in ["small_pool", "small_pool_uncovered"]:
		_doing = case_name
		_cases += 1
		var failures_before := _failures.size()
		if case_name == "small_pool_uncovered":
			_uncover()
		var waited := await _wait_for_quiet(STREAM_SETTLE_FRAMES, false)
		if waited < 0:
			_fail("%s: uploads did not pause for %d frames within %d frames" % [case_name, STREAM_QUIET_FRAMES, STREAM_MAX_FRAMES])
		var uploads := _counter("page_uploads")
		var evictions := _counter("page_evictions")
		await _frames(STREAM_WATCH_FRAMES)
		uploads = _counter("page_uploads") - uploads
		evictions = _counter("page_evictions") - evictions
		if uploads != 0 or evictions != 0:
			_fail("%s: %d uploads and %d evictions in %d frames of a settled still view" % [case_name, uploads, evictions, STREAM_WATCH_FRAMES])
		# Without these two the pool was not too small and the quiet proves nothing.
		var slots := int(RenderingServer.virtual_geometry_get_memory_report().get("page_cache", 0)) / maxi(_page_size, 1)
		var resident := _counter("resident_pages")
		if resident * 10 < slots * 9:
			_fail("%s: only %d of the pool's %d slots are filled" % [case_name, resident, slots])
		if not _pages_pending():
			_fail("%s: no page request is left open, so the pool of %d slots holds all the view needs" % [case_name, slots])
		print("NEXTGEO_GROUP_OCCLUSION case=%s slots=%d resident_pages=%d total_pages=%d settle_frames=%d watched_frames=%d uploads=%d evictions=%d result=%s" % [
			case_name, slots, resident, _total_pages, waited, STREAM_WATCH_FRAMES, uploads, evictions, "PASS" if _failures.size() == failures_before else "FAIL"])


func _check_page_order() -> void:
	for key: String in ["child_resident_without_parent", "evictions_with_resident_child", "non_main_view_requests", "double_dispatch", "missing"]:
		if _counter(key) != 0:
			_fail("%s is %d, not 0" % [key, _counter(key)])


# ---------------------------------------------------------------- Result


func _fail(p_message: String) -> void:
	_failures.append(p_message)
	print("NEXTGEO_GROUP_OCCLUSION FAIL: %s" % p_message)


func _finish() -> void:
	if _finished:
		return
	_finished = true
	for path in _temp_files:
		DirAccess.remove_absolute(ProjectSettings.globalize_path(path))
	print("NEXTGEO_GROUP_OCCLUSION_SUMMARY result=%s cases=%d captures=%d failures=%d seconds=%.1f driver=%s adapter=%s" % [
		"PASS" if _failures.is_empty() else "FAIL", _cases, _captures, _failures.size(),
		float(Time.get_ticks_msec() - _start_msec) / 1000.0, RenderingServer.get_current_rendering_driver_name(), RenderingServer.get_video_adapter_name()])
	get_tree().quit(0 if _failures.is_empty() else 1)

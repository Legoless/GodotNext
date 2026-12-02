extends SceneTree
## Exports a testbed scene for its UE 5.9 comparison port (#235, plan §23.7): every unique mesh
## once as glTF, and every placement, material, light, the environment, the sky and the camera
## path as JSON, CSV and a Radiance HDR panorama. ue_export_schema.md describes the files.
##
## Run it rendered, not with --headless: the dummy renderer keeps no MultiMesh instance
## transforms, so a headless export would lose every MultiMesh placement.
##
##   godot --path godotnext/testbed --script res://tools/ue_export/ue_export.gd -- \
##     --scene=res://scenes/swrt_kitbash/swrt_kitbash.tscn --camera=CaptureCam \
##     --warmup=120 --frames=600 --out=/absolute/dir [--fps=60] [--source-commit=<sha>]
##     [--approximate=<id>[,<id>]] [--camera-cuts=<frame>[,<frame>]]
##
## Other user arguments (for example --instances) reach the scene as in a harness run. The scene
## runs as in a timing run: every _ready runs, so seeded generators spawn their content, and the
## camera and every mesh instance are sampled while the harness publishes frame index N for row N
## (Harness.drive_frame), the pose a timing run shows at measured row N. A mesh instance that
## moves gets a per-frame transform track. A skinned mesh becomes a skeletal mesh with a clip of the
## bone poses it showed on every row (#230); GridMap cells are placed as drawn. A directional light
## with SKY_MODE_LIGHT_ONLY gets a per-frame transform track (#231). Content the format does not
## carry yet (moving local lights, moving suns that light the sky, MultiMeshes or other nodes,
## unsupported materials, other visual nodes) stops the export instead of being left out. Content the UE import builds only approximately
## (Lib.APPROXIMATIONS) is refused too, unless --approximate names it: scene.json then lists it.
## A scene that resets the temporal history (Viewport.reset_temporal_history) does so in its own
## script, which the export cannot see: --camera-cuts names those frames, and scene.json carries
## them so the UE Level Sequence cuts there too.
##
## Exit codes: 0 written, 1 the scene has content the format does not carry, 2 bad arguments.

const Lib := preload("res://tools/ue_export/ue_export_lib.gd")
const SceneArgs := preload("res://scenes/scene_args.gd")

const SETTLE_FRAMES := 2
## Project settings written to scene.json "rendering.project".
const PROJECT_PREFIXES: Array[String] = [
	"rendering/global_illumination/",
	"rendering/nextgeo/",
	"rendering/anti_aliasing/",
	"rendering/scaling_3d/",
	"rendering/lights_and_shadows/",
	"rendering/environment/",
	"rendering/renderer/rendering_method",
	"rendering/rendering_device/driver",
	"display/window/size/viewport_",
]
## Project settings and the row of docs/godotnext/ue-bar/settings-map.md that maps them to UE.
const RECORD_ROWS := {
	"rendering/global_illumination/nextgi/quality": "`quality = high`, HWRT / `quality = epic`, HWRT / `quality = medium`",
	"rendering/global_illumination/nextgi/hardware_ray_tracing": "`TIER_SOFTWARE`, forced (`hardware_ray_tracing = off`)",
	"rendering/global_illumination/nextgi/software_ray_tracing_mode": "`software_ray_tracing_mode = detail`",
	"rendering/global_illumination/nextgi/medium_gather": "`medium_gather = screen_probes`",
	"rendering/global_illumination/nextgi/mode": "`nextgi/mode = reflections_only` over LightmapGI",
	"rendering/global_illumination/nextgi/far_field": "Far field",
	"rendering/global_illumination/mesh_sdf/keep_when_hwrt": "`meshes/generate_distance_fields`; `mesh_sdf/keep_when_hwrt`",
	"rendering/scaling_3d/mode": "1080p internal, the line's output resolution, `scaling_3d_scale`",
	"rendering/scaling_3d/scale": "1080p internal, the line's output resolution, `scaling_3d_scale`",
}

var _scene_path := ""
var _camera_name := ""
var _out := ""
var _frames := 0
var _warmup := 0
var _fps := 60
var _source_commit := ""
var _approximate: Array[String] = []
var _cuts: Array[int] = []
var _scene: Node
var _camera: Camera3D
var _harness: Node
var _ticks := 0
var _row := -1
var _done := false
var _track := PackedStringArray()
var _baseline := {}
## Directional-light path -> every sampled world transform. Moving lights with a static sky
## contribution (SKY_MODE_LIGHT_ONLY) become schema-5 transform tracks.
var _directional_rows := {}
var _pending_light_tracks: Array = []
var _moving_lights := 0

# Per-frame sampling (#232), filled from row 0 on. A slot is one MeshInstance3D's world transform
# (bind -1) or one rigid part of a skinned one (its skin bind).
## "<node path>|<bind>" -> slot index.
var _slots := {}
## Each slot's row-0 transform.
var _slot_row0: Array[Transform3D] = []
## Slot index -> Array of Transform3D, one per row so far, for the slots that moved.
var _slot_moves := {}
## [node, path, skeleton, skin, [[bind, bone], ...]] per MeshInstance3D (skeleton and skin null
## when it is not skinned).
var _sampled_nodes: Array = []
## [node, path, global transform, visible, light energy or -1, MultiMesh state or null] per light
## and per other geometry node, and the visibility of every mesh instance: compared with row 0 on
## every row. A MultiMesh's state is [its MultiMesh, its instance buffer, its visible instance count],
## a GridMap's [its mesh library, its drawn cells (GridMap.get_meshes)].
var _watched: Array = []
var _motion_errors: Array[String] = []
## The largest distance between a rigid part's vertex and the same vertex skinned by the renderer
## (MeshInstance3D.bake_mesh_from_current_skeleton_pose), over every row, in meters, and how many
## vertices that compared.
var _rigid_skin_error := 0.0
var _rigid_skin_compared := 0
## Track files to write: [file name, Array of Transform3D].
var _pending_tracks: Array = []
## "<mesh instance id>:<bind>" -> the ArrayMesh of that rigid part.
var _part_meshes := {}
var _movers := 0
## Skeletal export (#230): per skinned MeshInstance3D path, its skeleton's bone poses on every row
## (Lib.pose_row).
var _bone_rows := {}
## Rigid-part splits (rigid_skin), made once per mesh: mesh instance id -> Lib.rigid_skin_parts.
var _rigid_splits := {}

# Filled by _walk().
var _mesh_ids := {}
var _meshes: Array = []
var _material_ids := {}
var _materials: Array = []
var _material_count := 0
var _texture_ids := {}
var _textures: Array = []
var _instances: Array = []
var _lights: Array = []
var _suns: Array = []
var _environment_node: WorldEnvironment
var _world_transforms: Array = []
var _triangles_total := 0
var _aabb := AABB()
var _aabb_set := false
var _node_instances := 0
var _multimesh_instances := 0
var _multimesh_nodes := 0
var _gridmap_cells := 0
var _gridmap_entries := 0
var _skeletal_instances := 0
## Skeletal mesh assets (#230): "<mesh id>:<skin id>:<bone layout>" -> index in _skeletal.
var _skeletal_ids := {}
## Per asset: its scene.json entry, plus "_mesh", "_skin" and "_clips" ([clip name, rows]) for the glb.
var _skeletal: Array = []
## Pose track files to write: [file name, bone count, rows].
var _pending_poses: Array = []
var _unsupported: Array[String] = []
## Lib.APPROXIMATIONS id -> the items (material or node names) that need it.
var _approximation_items := {}
## Light entries and their nodes, for the mask effects resolved once every layer is known.
var _light_nodes: Array = []
var _layers_in_use := 0
## The far-plane test (camera_far): per camera row [world transform, fov, far, KEEP_HEIGHT]; the
## world box of every placement that holds still and their union; [local box, Array of Transform3D
## per row] per mover; and the number of rows on which a placement reaches past the far plane.
var _camera_poses: Array = []
var _still_boxes: Array[AABB] = []
var _still_union := AABB()
var _still_union_set := false
var _moving_boxes: Array = []
var _camera_far_rows := 0


func _initialize() -> void:
	var error := _parse_args()
	if not error.is_empty():
		_fail(2, error)
		return
	if DisplayServer.get_name() == "headless":
		_fail(2, "run it with a rendering driver, not --headless: the dummy renderer keeps no MultiMesh instance transforms")
		return
	var packed := load(_scene_path) as PackedScene
	if packed == null:
		_fail(2, "cannot load %s" % _scene_path)
		return
	_harness = get_root().get_node_or_null("Harness")
	if _harness == null:
		_harness = (load("res://harness/harness.gd") as GDScript).new()
		_harness.name = "Harness"
		get_root().add_child(_harness)
	if not _harness.has_method("drive_frame"):
		_fail(2, "the harness has no drive_frame(); this exporter needs the matching harness.gd")
		return
	_scene = packed.instantiate()
	get_root().add_child(_scene)
	current_scene = _scene
	var found := _scene.get_node_or_null(NodePath(_camera_name))
	if found == null:
		found = _scene.find_child(_camera_name, true, false)
	if not (found is Camera3D):
		_fail(2, "no Camera3D named %s in %s" % [_camera_name, _scene_path])
		return
	_camera = found


func _process(_delta: float) -> bool:
	if _done:
		return false
	_ticks += 1
	if _ticks < SETTLE_FRAMES:
		return false
	if _row < 0:
		_publish(0)
		return false
	# The nodes processed frame _row in the previous tick.
	_track.append(_camera_row(_row))
	if _row == 0:
		_baseline = _motion_state()
		_start_sampling()
	_sample_row()
	if _row + 1 < _frames:
		_publish(_row + 1)
		return false
	_finish()
	return false


func _parse_args() -> String:
	_scene_path = SceneArgs.value("--scene")
	_camera_name = SceneArgs.value("--camera")
	_out = SceneArgs.value("--out")
	_frames = SceneArgs.int_value("--frames", 0)
	_warmup = SceneArgs.int_value("--warmup", 0)
	_fps = SceneArgs.int_value("--fps", 60)
	_source_commit = SceneArgs.value("--source-commit")
	for id in SceneArgs.value("--approximate").split(",", false):
		if not Lib.APPROXIMATIONS.has(id):
			return "--approximate takes %s, not %s" % [", ".join(PackedStringArray(Lib.APPROXIMATIONS.keys())), id]
		_approximate.append(id)
	for cut in SceneArgs.value("--camera-cuts").split(",", false):
		if not cut.is_valid_int():
			return "--camera-cuts takes frame numbers, not %s" % cut
		_cuts.append(int(cut))
	_cuts.sort()
	if not _scene_path.begins_with("res://"):
		return "--scene=res://... is required"
	if _camera_name.is_empty():
		return "--camera=<name or path> is required"
	if _out.is_empty() or _out.begins_with("res://") or _out.begins_with("user://") or not _out.is_absolute_path():
		return "--out has to be an absolute filesystem path"
	if _frames < 1:
		return "--frames has to be at least 1"
	if _warmup < 0 or _fps < 1:
		return "--warmup has to be at least 0 and --fps at least 1"
	for index in _cuts.size():
		if _cuts[index] < 1 or _cuts[index] >= _frames or (index > 0 and _cuts[index] == _cuts[index - 1]):
			return "--camera-cuts takes distinct frames from 1 to --frames - 1"
	return ""


func _publish(p_frame: int) -> void:
	_row = p_frame
	_harness.call("drive_frame", p_frame)


func _finish() -> void:
	_done = true
	_harness.call("drive_frame", -1)
	var moved := _motion_error(_baseline, _motion_state())
	if moved.is_empty() and not _motion_errors.is_empty():
		moved = _motion_errors[0]
	if not moved.is_empty():
		_fail(1, moved)
		return
	var error := _export()
	if not error.is_empty():
		_fail(1, error)
		return
	quit(0)


## A run that ends before the export is written (a scene that quits the tree at its own --frames
## limit, for example) is a failure, not an empty success.
func _finalize() -> void:
	if not _done:
		printerr("ue_export: the tree quit at camera row %d of %d, before the export was written (a scene's own --frames limit, for example)" % [_row, _frames])
		quit(1)


func _fail(p_code: int, p_message: String) -> void:
	_done = true
	printerr("ue_export: " + p_message)
	quit(p_code)


func _camera_row(p_frame: int) -> String:
	var transform := _camera.global_transform.orthonormalized()
	_camera_poses.append([transform, _camera.fov, _camera.far, _camera.keep_aspect == Camera3D.KEEP_HEIGHT])
	var q := transform.basis.get_rotation_quaternion()
	var values := [transform.origin.x, transform.origin.y, transform.origin.z, q.x, q.y, q.z, q.w, _camera.fov, _camera.near, _camera.far]
	var cells := PackedStringArray([str(p_frame)])
	for value: float in values:
		cells.append("%.9f" % value)
	return ",".join(cells)


## Transforms of every geometry node other than a mesh instance (mesh instances are sampled on
## every row and exported as tracks when they move) and light, the visibility of every one of
## them, every MultiMesh's instances, and light energies: compared between the first and the last
## sampled frame. _sample_row() compares the same things with row 0 on every row.
func _motion_state() -> Dictionary:
	var state := {}
	var stack: Array[Node] = [_scene]
	while not stack.is_empty():
		var node: Node = stack.pop_back()
		if node is GeometryInstance3D or node is Light3D or node is GridMap:
			var key := str(_scene.get_path_to(node))
			var placed: Variant = null if node is MeshInstance3D or node is DirectionalLight3D else (node as Node3D).global_transform
			var entry := [placed, (node as Node3D).is_visible_in_tree()]
			if node is GridMap:
				var cells: Array = []
				var pairs := (node as GridMap).get_meshes()
				for index in range(0, pairs.size() - 1, 2):
					cells.append(pairs[index])
				entry.append(Lib.transforms_sha256(cells))
			if node is Light3D:
				entry.append((node as Light3D).light_energy)
			if node is MultiMeshInstance3D and (node as MultiMeshInstance3D).multimesh != null:
				var multimesh := (node as MultiMeshInstance3D).multimesh
				var transforms: Array = []
				for index in multimesh.instance_count:
					transforms.append(multimesh.get_instance_transform(index))
				entry.append(Lib.transforms_sha256(transforms))
			state[key] = entry
		for child in node.get_children():
			stack.append(child)
	return state


func _motion_error(p_first: Dictionary, p_last: Dictionary) -> String:
	if p_first.size() != p_last.size():
		return "the scene added or removed geometry or lights while the camera path ran; that is not exported yet"
	for key: String in p_first:
		if not p_last.has(key) or p_first[key] != p_last[key]:
			return "%s moved or changed while the camera path ran; only mesh instance and directional-light transforms are exported as tracks" % key
	return ""


## Row 0: the mesh instances to sample and the other nodes to watch.
func _start_sampling() -> void:
	var stack: Array[Node] = [_scene]
	while not stack.is_empty():
		var node: Node = stack.pop_back()
		for child in node.get_children():
			stack.append(child)
		if not (node is GeometryInstance3D or node is Light3D or node is GridMap):
			continue
		var path := str(_scene.get_path_to(node))
		var node_3d := node as Node3D
		if node is GridMap:
			var grid := node as GridMap
			_watched.append([node_3d, path, node_3d.global_transform, node_3d.is_visible_in_tree(), -1.0, [grid.mesh_library, grid.get_meshes()]])
			continue
		if node is DirectionalLight3D:
			_directional_rows[path] = []
		if node is MeshInstance3D:
			var instance := node as MeshInstance3D
			var skeleton: Skeleton3D = null
			var binds: Array = []
			_slots["%s|-1" % path] = _slots.size()
			if instance.skin != null and instance.mesh != null:
				skeleton = instance.get_node_or_null(instance.skeleton) as Skeleton3D
				if skeleton != null:
					_bone_rows[path] = []
				# Rigid parts (rigid_skin) get a slot per skin bind; a skeletal mesh only its pose rows.
				if skeleton != null and "rigid_skin" in _approximate:
					for bind in instance.skin.get_bind_count():
						var bone := instance.skin.get_bind_bone(bind)
						if instance.skin.get_bind_name(bind) != StringName():
							bone = skeleton.find_bone(instance.skin.get_bind_name(bind))
						binds.append([bind, bone])
						_slots["%s|%d" % [path, bind]] = _slots.size()
			_sampled_nodes.append([instance, path, skeleton, instance.skin if skeleton != null else null, binds])
			_watched.append([node_3d, path, null, node_3d.is_visible_in_tree(), -1.0, null])
		else:
			var energy := (node as Light3D).light_energy if node is Light3D else -1.0
			var initial_transform: Variant = null if node is DirectionalLight3D else node_3d.global_transform
			var multimesh_state: Variant = null
			if node is MultiMeshInstance3D and (node as MultiMeshInstance3D).multimesh != null:
				var multimesh := (node as MultiMeshInstance3D).multimesh
				multimesh_state = [multimesh, multimesh.buffer, multimesh.visible_instance_count]
			_watched.append([node_3d, path, initial_transform, node_3d.is_visible_in_tree(), energy, multimesh_state])


## One row: every mesh instance's world transform (and its rigid parts when skinned), and the
## other nodes against row 0.
func _sample_row() -> void:
	for path: String in _directional_rows:
		var light := _scene.get_node_or_null(NodePath(path)) as DirectionalLight3D
		if light != null:
			(_directional_rows[path] as Array).append(light.global_transform)
	var slot := 0
	for entry: Array in _sampled_nodes:
		var instance: MeshInstance3D = entry[0]
		var world := instance.global_transform
		_sample_slot(slot, world)
		slot += 1
		var skeleton: Skeleton3D = entry[2]
		if skeleton == null:
			continue
		(_bone_rows[entry[1]] as Array).append(Lib.pose_row(skeleton))
		if not ("rigid_skin" in _approximate):
			continue
		var skin: Skin = entry[3]
		var part_transforms := {}
		for pair: Array in entry[4]:
			var bind: int = pair[0]
			var bone: int = pair[1]
			var part := world
			if bone >= 0 and bone < skeleton.get_bone_count():
				part = world * skeleton.get_bone_global_pose(bone) * skin.get_bind_pose(bind)
				part_transforms[bind] = part
			_sample_slot(slot, part)
			slot += 1
		_check_rigid_skin(instance, world, part_transforms)
	for entry: Array in _watched:
		var node: Node3D = entry[0]
		var changed: bool = node.is_visible_in_tree() != bool(entry[3])
		if entry[2] != null and node.global_transform != entry[2]:
			changed = true
		if float(entry[4]) >= 0.0 and (node as Light3D).light_energy != float(entry[4]):
			changed = true
		if entry[5] != null and node is GridMap:
			var grid_state: Array = entry[5]
			var grid := node as GridMap
			if grid.mesh_library != grid_state[0] or grid.get_meshes() != grid_state[1]:
				changed = true
		elif entry[5] != null:
			var state: Array = entry[5]
			var multimesh := (node as MultiMeshInstance3D).multimesh
			if multimesh != state[0] or multimesh.visible_instance_count != int(state[2]) or multimesh.buffer != state[1]:
				changed = true
		if changed and _motion_errors.is_empty():
			_motion_errors.append("%s moved or changed at row %d; only mesh instance and directional-light transforms are exported as tracks" % [entry[1], _row])


## Row _row of one slot. Only slots that move keep every row; a still slot keeps its row 0.
func _sample_slot(p_slot: int, p_transform: Transform3D) -> void:
	if _row == 0:
		_slot_row0.append(p_transform)
		return
	if _slot_moves.has(p_slot):
		(_slot_moves[p_slot] as Array).append(p_transform)
	elif p_transform != _slot_row0[p_slot]:
		var rows: Array = []
		for row in _row:
			rows.append(_slot_row0[p_slot])
		rows.append(p_transform)
		_slot_moves[p_slot] = rows


## The rigid parts against the renderer's own skinning of the same pose (Lib.rigid_skin_error):
## every vertex of a part, moved by its part transform, must sit where the skinned mesh puts it.
func _check_rigid_skin(p_instance: MeshInstance3D, p_world: Transform3D, p_parts: Dictionary) -> void:
	var key := p_instance.mesh.get_instance_id()
	if not _rigid_splits.has(key):
		_rigid_splits[key] = Lib.rigid_skin_parts(p_instance.mesh)
	var split: Dictionary = _rigid_splits[key]
	if split.has("error"):
		return
	var to_local := p_world.affine_inverse()
	var local_parts := {}
	for bind: int in p_parts:
		local_parts[bind] = to_local * (p_parts[bind] as Transform3D)
	var result := Lib.rigid_skin_error(split, p_instance.bake_mesh_from_current_skeleton_pose(), local_parts)
	_rigid_skin_error = maxf(_rigid_skin_error, float(result["max_m"]))
	_rigid_skin_compared += int(result["compared"])


func _export() -> String:
	_walk(_scene)
	_resolve_light_masks()
	_check_camera_far()
	if Lib.mask_effect(_camera.cull_mask, _layers_in_use) != "all":
		_unsupported.append("a camera cull mask that hides some placed layers (not exported yet)")
	var environment_refusals := Lib.environment_refusals(_environment_node.environment if _environment_node != null else null, _camera)
	for refusal in environment_refusals:
		_unsupported.append(refusal)
	var approximations: Array = []
	var ids: Array = _approximation_items.keys()
	ids.sort()
	for id: String in ids:
		var items: Array = _approximation_items[id]
		if id in _approximate:
			approximations.append({"id": id, "description": Lib.APPROXIMATIONS[id], "items": items})
		else:
			_unsupported.append("%s on %s (pass --approximate=%s to export it as a recorded approximation)" % [id, ", ".join(PackedStringArray(items)), id])
	if not _unsupported.is_empty():
		return "not exported yet: " + "; ".join(_unsupported)
	DirAccess.make_dir_recursive_absolute(_out)
	var files: Array[String] = []

	var library: Array = []
	for mesh_entry: Dictionary in _meshes:
		library.append({"name": mesh_entry["id"], "mesh": mesh_entry["library_mesh"]})
	var error := _write_glb(_out.path_join("library.glb"), library)
	if not error.is_empty():
		return error
	files.append("library.glb")
	error = _write_glb(_out.path_join("axes.glb"), _axes_fixture())
	if not error.is_empty():
		return error
	files.append("axes.glb")
	var texture_entries: Array = []
	for texture_entry: Dictionary in _textures:
		var entry := texture_entry.duplicate()
		DirAccess.make_dir_recursive_absolute(_out.path_join("textures"))
		error = _write_bytes(String(entry["file"]), entry["png"])
		if not error.is_empty():
			return error
		files.append(String(entry["file"]))
		entry.erase("png")
		texture_entries.append(entry)
	for pending: Array in _pending_tracks:
		DirAccess.make_dir_recursive_absolute(_out.path_join("tracks"))
		error = _write_text(String(pending[0]), _track_csv(pending[1]))
		if not error.is_empty():
			return error
		files.append(String(pending[0]))
	for pending: Array in _pending_light_tracks:
		DirAccess.make_dir_recursive_absolute(_out.path_join("tracks"))
		error = _write_text(String(pending[0]), _track_csv(pending[1]))
		if not error.is_empty():
			return error
		files.append(String(pending[0]))
	for pending: Array in _pending_poses:
		DirAccess.make_dir_recursive_absolute(_out.path_join("tracks"))
		error = _write_text(String(pending[0]), _pose_csv(int(pending[1]), pending[2]))
		if not error.is_empty():
			return error
		files.append(String(pending[0]))
	var skeletal_entries: Array = []
	for asset: Dictionary in _skeletal:
		DirAccess.make_dir_recursive_absolute(_out.path_join("skinned"))
		error = _write_skeletal_glb(asset)
		if not error.is_empty():
			return error
		files.append(String(asset["file"]))
		var entry := {}
		for key: String in asset:
			if not key.begins_with("_"):
				entry[key] = asset[key]
		skeletal_entries.append(entry)

	var csv := "frame,px,py,pz,qx,qy,qz,qw,fov_deg,near,far\n" + "\n".join(_track) + "\n"
	error = _write_text("camera_track.csv", csv)
	if not error.is_empty():
		return error
	files.append("camera_track.csv")

	var environment: Variant = null
	if _environment_node != null and _environment_node.environment != null:
		var sky_entry: Variant = null
		var env := _environment_node.environment
		if env.sky != null:
			var material := env.sky.sky_material
			sky_entry = {
				"properties": Lib.storage_properties(env.sky),
				"material": {"class": material.get_class() if material != null else "", "properties": Lib.storage_properties(material) if material != null else {}},
			}
			if material is ProceduralSkyMaterial:
				var pixels := Lib.procedural_sky_panorama(material, _suns, Lib.SKY_WIDTH, Lib.SKY_HEIGHT)
				error = _write_bytes("sky.hdr", Lib.encode_hdr(Lib.SKY_WIDTH, Lib.SKY_HEIGHT, pixels))
				if not error.is_empty():
					return error
				files.append("sky.hdr")
				sky_entry["panorama"] = "sky.hdr"
				sky_entry["panorama_size"] = [Lib.SKY_WIDTH, Lib.SKY_HEIGHT]
				sky_entry["panorama_projection"] = "godot_equirect"
			elif material != null:
				return "not exported yet: sky material %s (only ProceduralSkyMaterial is baked)" % material.get_class()
		environment = {
			"node": str(_scene.get_path_to(_environment_node)),
			"properties": Lib.storage_properties(env),
			"sky": sky_entry,
			"camera_attributes": Lib.storage_properties(_environment_node.camera_attributes) if _environment_node.camera_attributes != null else null,
		}

	var aabb_end := _aabb.end
	var mesh_entries: Array = []
	for mesh_entry: Dictionary in _meshes:
		var entry := mesh_entry.duplicate()
		entry.erase("library_mesh")
		mesh_entries.append(entry)
	var scene := {
		"schema": Lib.SCHEMA,
		"scene": _scene_path,
		"units": {"length": "m", "up": "+Y", "handedness": "right", "camera_forward": "-Z", "light_forward": "-Z"},
		"fps": _fps,
		"warmup": _warmup,
		"frames": _frames,
		"camera": {
			"node": str(_scene.get_path_to(_camera)),
			"track": "camera_track.csv",
			"fov_deg": _camera.fov,
			"fov_axis": "vertical" if _camera.keep_aspect == Camera3D.KEEP_HEIGHT else "horizontal",
			"near": _camera.near,
			"far": _camera.far,
			"projection": "perspective" if _camera.projection == Camera3D.PROJECTION_PERSPECTIVE else "unsupported",
			"attributes": Lib.storage_properties(_camera.attributes) if _camera.attributes != null else null,
			"cuts": _cuts,
		},
		"meshes": mesh_entries,
		"skeletal_meshes": skeletal_entries,
		"materials": _materials,
		"textures": texture_entries,
		"instances": _instances,
		"lights": _lights,
		"approximations": approximations,
		"environment": environment,
		"rendering": _rendering(),
		"checks": {
			"instances_total": _node_instances + _multimesh_instances + _gridmap_cells + _skeletal_instances,
			"node_instances": _node_instances,
			"multimesh_instances": _multimesh_instances,
			"multimesh_nodes": _multimesh_nodes,
			"gridmap_cells": _gridmap_cells,
			"gridmap_entries": _gridmap_entries,
			"skeletal_instances": _skeletal_instances,
			"skeletal_meshes": _skeletal.size(),
			"meshes": _meshes.size(),
			"materials": _materials.size(),
			"lights": _lights.size(),
			"light_types": _light_types(),
			"textures": _textures.size(),
			"triangles_total": _triangles_total,
			"aabb": {"min": Lib.json_value(_aabb.position), "max": Lib.json_value(aabb_end)},
			"instances_sha256": Lib.transforms_sha256(_world_transforms),
			"positions_sha256": Lib.positions_sha256(_world_transforms),
			"camera_rows": _track.size(),
			"movers": _movers,
			"rigid_skin_max_error_m": Lib.json_value(_rigid_skin_error),
			"rigid_skin_vertices_compared": _rigid_skin_compared,
			"camera_far_rows": _camera_far_rows,
			"moving_lights": _moving_lights,
		},
	}
	if _camera.projection != Camera3D.PROJECTION_PERSPECTIVE:
		return "not exported yet: a camera projection other than perspective"
	error = _write_text("scene.json", JSON.stringify(scene, "\t", true, true) + "\n")
	if not error.is_empty():
		return error
	files.append("scene.json")

	var checksums := {}
	for file_name in files:
		checksums[file_name] = FileAccess.get_sha256(_out.path_join(file_name))
	var version := Engine.get_version_info()
	var manifest := {
		"schema": Lib.SCHEMA,
		"tool": "res://tools/ue_export/ue_export.gd",
		"engine": {"version": String(version["string"]), "hash": String(version["hash"])},
		"source_commit": _source_commit,
		"scene": _scene_path,
		"scene_sha256": FileAccess.get_sha256(_scene_path),
		"user_args": Array(OS.get_cmdline_user_args()),
		"files": checksums,
	}
	error = _write_text("export_manifest.json", JSON.stringify(manifest, "\t", true, true) + "\n")
	if not error.is_empty():
		return error
	print("GODOTNEXT_UE_EXPORT " + JSON.stringify({
		"scene": _scene_path,
		"instances": _node_instances + _multimesh_instances + _gridmap_cells + _skeletal_instances,
		"gridmap_cells": _gridmap_cells,
		"skeletal": _skeletal_instances,
		"meshes": _meshes.size(),
		"materials": _materials.size(),
		"lights": _lights.size(),
		"textures": _textures.size(),
		"approximations": approximations.map(func(entry: Dictionary) -> String: return String(entry["id"])),
		"camera_rows": _track.size(),
		"movers": _movers,
		"moving_lights": _moving_lights,
		"files": files.size() + 1,
	}, "", true))
	return ""


func _walk(p_node: Node) -> void:
	if p_node is Node3D and not (p_node as Node3D).is_visible_in_tree():
		return
	if p_node is GeometryInstance3D and (p_node as GeometryInstance3D).material_overlay != null:
		_unsupported.append("%s has a material overlay" % _scene.get_path_to(p_node))
	elif p_node is MeshInstance3D:
		_add_mesh_instance(p_node)
	elif p_node is MultiMeshInstance3D:
		_add_multimesh(p_node)
	elif p_node is GridMap:
		_add_gridmap(p_node)
	elif p_node is DirectionalLight3D or p_node is OmniLight3D or p_node is SpotLight3D or p_node is AreaLight3D:
		_add_light(p_node)
	elif p_node is GPUParticles3D or p_node is CPUParticles3D:
		_need_approximation("particles", str(_scene.get_path_to(p_node)))
	elif p_node is VisualInstance3D:
		_unsupported.append("%s (%s)" % [_scene.get_path_to(p_node), p_node.get_class()])
	elif p_node is WorldEnvironment:
		if _environment_node != null:
			_unsupported.append("a second WorldEnvironment at %s" % _scene.get_path_to(p_node))
		_environment_node = p_node
	for child in p_node.get_children():
		_walk(child)


func _add_mesh_instance(p_node: MeshInstance3D) -> void:
	var mesh := p_node.mesh
	if mesh == null:
		return
	var path := str(_scene.get_path_to(p_node))
	if p_node.skin == null and p_node.get_node_or_null(p_node.skeleton) is Skeleton3D and _has_bones(mesh):
		_unsupported.append("skinned mesh %s has no Skin: the renderer skins it with one made from its Skeleton3D's rest transforms (not exported yet)" % path)
		return
	if p_node.skin != null:
		if "rigid_skin" in _approximate:
			_add_skinned(p_node, path)
		else:
			_add_skeletal(p_node, path)
		return
	var id := _mesh_id(mesh)
	if id.is_empty():
		return
	var materials: Array = []
	var sources: Array = []
	for surface in mesh.get_surface_count():
		sources.append(p_node.get_active_material(surface))
		materials.append(_material_id(sources[-1]))
	_check_translucent_shadow(p_node, sources)
	_add_node_instance(p_node, path, id, materials, "%s|-1" % path, mesh, null)


## One placed mesh: at its row-0 transform, with a per-frame track when it moves.
func _add_node_instance(p_node: MeshInstance3D, p_path: String, p_id: String, p_materials: Array, p_slot_key: String, p_mesh: Mesh, p_skin_part: Variant) -> void:
	var slot := int(_slots.get(p_slot_key, -1))
	var transform := p_node.global_transform
	if slot >= 0 and slot < _slot_row0.size():
		transform = _slot_row0[slot]
	var entry := {
		"kind": "node",
		"node": p_path,
		"mesh": p_id,
		"materials": p_materials,
		"transform": Lib.transform_rows(transform),
		"track": _track_for(slot),
		"cast_shadow": p_node.cast_shadow,
		"gi_mode": p_node.gi_mode,
		"visibility_range": [p_node.visibility_range_begin, p_node.visibility_range_end],
		"layers": p_node.layers,
	}
	if p_skin_part != null:
		entry["skin_part"] = p_skin_part
	_instances.append(entry)
	_layers_in_use |= p_node.layers
	_add_placement(transform, p_mesh, -1, _slot_moves.get(slot))
	_node_instances += 1


## The track file of a mover (its transform differs from row 0 on some row), queued for _export;
## null for an instance that holds still.
func _track_for(p_slot: int) -> Variant:
	if not _slot_moves.has(p_slot):
		return null
	var rows: Array = _slot_moves[p_slot]
	if rows.size() != _frames:
		_unsupported.append("a mover's track has %d rows, not %d" % [rows.size(), _frames])
		return null
	var file := "tracks/t%04d.csv" % _pending_tracks.size()
	_pending_tracks.append([file, rows])
	_movers += 1
	return file


## A track as CSV: frame, then the 12 numbers of the world transform (row-major 3x4, as scene.json).
func _track_csv(p_rows: Array) -> String:
	var lines := PackedStringArray(["frame,m00,m01,m02,m03,m10,m11,m12,m13,m20,m21,m22,m23"])
	for row in p_rows.size():
		var cells := PackedStringArray([str(row)])
		for value: float in Lib.transform_rows(p_rows[row]):
			cells.append("%.9f" % value)
		lines.append(",".join(cells))
	return "\n".join(lines) + "\n"


## A pose track as CSV: frame, then per bone (by index in the asset's bones) its local position,
## rotation quaternion and scale (Lib.pose_row).
func _pose_csv(p_bones: int, p_rows: Array) -> String:
	var header := PackedStringArray(["frame"])
	for bone in p_bones:
		for part in ["px", "py", "pz", "qx", "qy", "qz", "qw", "sx", "sy", "sz"]:
			header.append("b%d_%s" % [bone, part])
	var lines := PackedStringArray([",".join(header)])
	for row in p_rows.size():
		var cells := PackedStringArray([str(row)])
		for value: float in (p_rows[row] as PackedFloat32Array):
			cells.append("%.9f" % value)
		lines.append(",".join(cells))
	return "\n".join(lines) + "\n"


## skinned/<id>.glb: the asset's skeleton at its rest pose, the skinned mesh under it, and an
## AnimationPlayer with one clip per instance (Lib.pose_clip).
func _write_skeletal_glb(p_asset: Dictionary) -> String:
	var root_node := Node3D.new()
	root_node.name = String(p_asset["id"])
	var skeleton := Skeleton3D.new()
	skeleton.name = "Skeleton3D"
	var bones: Array = p_asset["bones"]
	for bone: Dictionary in bones:
		skeleton.add_bone(String(bone["name"]))
	for index in bones.size():
		var bone: Dictionary = bones[index]
		if int(bone["parent"]) >= 0:
			skeleton.set_bone_parent(index, int(bone["parent"]))
		skeleton.set_bone_rest(index, Lib.rows_to_transform(bone["rest"]))
	skeleton.reset_bone_poses()
	root_node.add_child(skeleton)
	skeleton.owner = root_node
	var instance := MeshInstance3D.new()
	instance.name = String(p_asset["id"]) + "_mesh"
	instance.mesh = p_asset["_mesh"]
	instance.skin = p_asset["_skin"]
	# Informative materials (the UE import builds its own from scene.json): the first instance's.
	var sources: Array = p_asset["_materials"]
	for surface in instance.mesh.get_surface_count():
		var material: Material = sources[surface] if surface < sources.size() else null
		instance.set_surface_override_material(surface, material if material != null else StandardMaterial3D.new())
	skeleton.add_child(instance)
	instance.owner = root_node
	instance.skeleton = NodePath("..")
	var player := AnimationPlayer.new()
	player.name = "AnimationPlayer"
	var library := AnimationLibrary.new()
	for clip: Array in p_asset["_clips"]:
		library.add_animation(StringName(clip[0]), Lib.pose_clip(bones, clip[1], _fps))
	player.add_animation_library(&"", library)
	root_node.add_child(player)
	player.owner = root_node
	var document := GLTFDocument.new()
	var state := GLTFState.new()
	var error := document.append_from_scene(root_node, state)
	if error == OK:
		error = document.write_to_filesystem(state, _out.path_join(String(p_asset["file"])))
	root_node.free()
	if error != OK:
		return "glTF export of %s failed (%s)" % [p_asset["file"], error_string(error)]
	return ""


## A skinned mesh as rigid parts, one per skin bind (APPROXIMATIONS.rigid_skin): each part is the
## triangles bound to that bind, placed and tracked with the bone's per-frame transform.
func _add_skinned(p_node: MeshInstance3D, p_path: String) -> void:
	var skeleton := p_node.get_node_or_null(p_node.skeleton) as Skeleton3D
	if skeleton == null:
		_unsupported.append("skinned mesh %s without a Skeleton3D" % p_path)
		return
	if not skeleton.global_transform.is_equal_approx(p_node.global_transform):
		_unsupported.append("skinned mesh %s whose Skeleton3D is not at the mesh instance's transform (not exported yet)" % p_path)
		return
	var skeleton_refusals := Lib.skeleton_refusals(skeleton)
	if not skeleton_refusals.is_empty():
		_unsupported.append("skinned mesh %s: %s (not exported yet)" % [p_path, ", ".join(skeleton_refusals)])
		return
	var split := Lib.rigid_skin_parts(p_node.mesh)
	if split.has("error"):
		_unsupported.append("skinned mesh %s: %s (a skinned mesh is exported only as rigid parts: triangle lists without blend shapes, every vertex on one bone at full weight)" % [p_path, split["error"]])
		return
	if _rigid_skin_error > 1e-4:
		_unsupported.append("skinned mesh %s: its rigid parts are up to %s m off the renderer's skinning" % [p_path, _rigid_skin_error])
		return
	_need_approximation("rigid_skin", p_path)
	var bones := {}
	for pair: Array in _sampled_nodes:
		if pair[1] == p_path:
			for bind_bone: Array in pair[4]:
				bones[int(bind_bone[0])] = int(bind_bone[1])
	for part: Dictionary in split["parts"]:
		var bind := int(part["bind"])
		var key := "%d:%d" % [p_node.mesh.get_instance_id(), bind]
		if not _part_meshes.has(key):
			var part_mesh := ArrayMesh.new()
			part_mesh.resource_name = "%s bind %d" % [p_node.mesh.resource_name, bind]
			for arrays: Array in part["arrays"]:
				part_mesh.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
			_part_meshes[key] = part_mesh
		var mesh: ArrayMesh = _part_meshes[key]
		var id := _mesh_id(mesh)
		if id.is_empty():
			return
		var materials: Array = []
		var sources: Array = []
		for surface: int in part["surfaces"]:
			sources.append(p_node.get_active_material(surface))
			materials.append(_material_id(sources[-1]))
		_check_translucent_shadow(p_node, sources)
		var bone := int(bones.get(bind, -1))
		var skin_part := {
			"bind": bind,
			"bone": skeleton.get_bone_name(bone) if bone >= 0 and bone < skeleton.get_bone_count() else "",
			"surfaces": part["surfaces"],
		}
		if bone < 0 or bone >= skeleton.get_bone_count():
			_unsupported.append("skinned mesh %s: skin bind %d has no bone" % [p_path, bind])
			return
		_add_node_instance(p_node, p_path, id, materials, "%s|%d" % [p_path, bind], mesh, skin_part)


## A skinned mesh as a skeletal mesh (#230). The mesh, its skin and its skeleton's bones go once per
## asset into skinned/<id>.glb; each instance adds a clip there that holds the bone poses it showed
## on every row (keyed at every row, so sampling the row times gives the rows exactly), a pose track
## with the same numbers, and its world transform as a mover track when it moves.
func _add_skeletal(p_node: MeshInstance3D, p_path: String) -> void:
	var skeleton := p_node.get_node_or_null(p_node.skeleton) as Skeleton3D
	if skeleton == null:
		_unsupported.append("skinned mesh %s without a Skeleton3D" % p_path)
		return
	if not skeleton.global_transform.is_equal_approx(p_node.global_transform):
		_unsupported.append("skinned mesh %s whose Skeleton3D is not at the mesh instance's transform (not exported yet)" % p_path)
		return
	var refusals := Lib.skeletal_refusals(p_node.mesh)
	refusals.append_array(Lib.skeleton_refusals(skeleton))
	if not refusals.is_empty():
		_unsupported.append("skinned mesh %s: %s (not exported yet)" % [p_path, ", ".join(refusals)])
		return
	var rows: Array = _bone_rows.get(p_path, [])
	if rows.size() != _frames:
		_unsupported.append("skinned mesh %s: %d pose rows, not %d" % [p_path, rows.size(), _frames])
		return
	var bones := Lib.skeleton_bones(skeleton)
	var key := "%d:%d:%s" % [p_node.mesh.get_instance_id(), p_node.skin.get_instance_id(), JSON.stringify(bones).sha256_text()]
	if not _skeletal_ids.has(key):
		var id := "s%04d" % _skeletal.size()
		var mesh := p_node.mesh as ArrayMesh
		var surfaces: Array = []
		var triangles := 0
		var vertices := 0
		for surface in mesh.get_surface_count():
			var arrays := mesh.surface_get_arrays(surface)
			var surface_vertices := (arrays[Mesh.ARRAY_VERTEX] as PackedVector3Array).size()
			var indices: Variant = arrays[Mesh.ARRAY_INDEX]
			var surface_triangles := (indices as PackedInt32Array).size() / 3 if indices != null else surface_vertices / 3
			surfaces.append({"triangles": surface_triangles, "vertices": surface_vertices})
			triangles += surface_triangles
			vertices += surface_vertices
		var binds: Array = []
		for bind in p_node.skin.get_bind_count():
			var bone := p_node.skin.get_bind_bone(bind)
			if p_node.skin.get_bind_name(bind) != StringName():
				bone = skeleton.find_bone(p_node.skin.get_bind_name(bind))
			if bone < 0 or bone >= skeleton.get_bone_count():
				_unsupported.append("skinned mesh %s: skin bind %d has no bone" % [p_path, bind])
				return
			binds.append({"bone": String(skeleton.get_bone_name(bone)), "pose": Lib.transform_rows(p_node.skin.get_bind_pose(bind))})
		var sk_nextgeo := false
		if mesh.has_method("get_virtual_geometry"):
			sk_nextgeo = mesh.call("get_virtual_geometry") != null
		_skeletal_ids[key] = _skeletal.size()
		_skeletal.append({
			"id": id,
			"file": "skinned/%s.glb" % id,
			"name": String(mesh.resource_name),
			"nextgeo": sk_nextgeo,
			"surfaces": surfaces,
			"triangles": triangles,
			"vertices": vertices,
			"aabb": Lib.json_value(mesh.get_aabb()),
			"bones": bones,
			"binds": binds,
			"clips": [],
			"_mesh": mesh,
			"_skin": p_node.skin,
			"_clips": [],
			"_materials": [],
		})
	var asset: Dictionary = _skeletal[int(_skeletal_ids[key])]
	var clip := "c%04d" % _skeletal_instances
	(asset["clips"] as Array).append(clip)
	(asset["_clips"] as Array).append([clip, rows])
	var pose_track := "tracks/p%04d.csv" % _pending_poses.size()
	_pending_poses.append([pose_track, bones.size(), rows])
	var materials: Array = []
	var sources: Array = []
	for surface in p_node.mesh.get_surface_count():
		sources.append(p_node.get_active_material(surface))
		materials.append(_material_id(sources[-1]))
	_check_translucent_shadow(p_node, sources)
	if (asset["_materials"] as Array).is_empty():
		asset["_materials"] = sources
	var slot := int(_slots.get("%s|-1" % p_path, -1))
	var transform := p_node.global_transform
	if slot >= 0 and slot < _slot_row0.size():
		transform = _slot_row0[slot]
	_instances.append({
		"kind": "skeletal",
		"node": p_path,
		"skeletal": asset["id"],
		"clip": clip,
		"pose_track": pose_track,
		"materials": materials,
		"transform": Lib.transform_rows(transform),
		"track": _track_for(slot),
		"cast_shadow": p_node.cast_shadow,
		"gi_mode": p_node.gi_mode,
		"visibility_range": [p_node.visibility_range_begin, p_node.visibility_range_end],
		"layers": p_node.layers,
	})
	_layers_in_use |= p_node.layers
	_world_transforms.append(transform)
	_triangles_total += int(asset["triangles"])
	_add_bounds(p_node.mesh.get_aabb(), transform, _slot_moves.get(slot))
	_skeletal_instances += 1


## A GridMap's cells as drawn (#230): one entry per mesh library mesh with every cell that shows it,
## at the GridMap's transform times the cell's (GridMap.get_meshes). The renderer draws each octant's
## cells of one item as a MultiMesh; the UE import places each entry as instanced meshes. (Baked
## GridMap meshes draw the same cells merged; GridMap.get_bake_meshes would bake them, so they are
## not probed. No testbed scene bakes its GridMap.)
func _add_gridmap(p_node: GridMap) -> void:
	var path := str(_scene.get_path_to(p_node))
	var library := p_node.mesh_library
	if library == null:
		return
	var groups := Lib.gridmap_cells(p_node)
	var meshes: Array = groups.keys()
	meshes.sort_custom(func(a: Mesh, b: Mesh) -> bool: return _gridmap_item(library, a) < _gridmap_item(library, b))
	for mesh: Mesh in meshes:
		var items := PackedInt32Array()
		var shadows := {}
		for item in library.get_item_list():
			if library.get_item_mesh(item) == mesh:
				items.append(item)
				shadows[library.get_item_mesh_cast_shadow(item)] = true
		if shadows.size() != 1:
			_unsupported.append("GridMap %s: items %s share a mesh with different shadow settings (not exported yet)" % [path, items])
			return
		var id := _mesh_id(mesh)
		if id.is_empty():
			return
		var materials: Array = []
		var cast_shadow := int(shadows.keys()[0])
		var translucent_shadow := false
		for surface in mesh.get_surface_count():
			materials.append(_material_id(mesh.surface_get_material(surface)))
			translucent_shadow = translucent_shadow or Lib.translucent_shadow(mesh.surface_get_material(surface), cast_shadow)
		# The items' cast shadow setting applies to every cell, as an instance's does.
		if translucent_shadow:
			_need_approximation("translucent_shadow", path)
		var rows: Array = []
		for local: Transform3D in groups[mesh]:
			var world := p_node.global_transform * local
			rows.append(Lib.transform_rows(world))
			_add_placement(world, mesh)
		_instances.append({
			"kind": "gridmap",
			"node": path,
			"items": Array(items),
			"mesh": id,
			"materials": materials,
			"transform": Lib.transform_rows(p_node.global_transform),
			"count": rows.size(),
			"instances": rows,
			"octant_size": p_node.cell_octant_size,
			"cast_shadow": cast_shadow,
			"gi_mode": GeometryInstance3D.GI_MODE_STATIC,
			"visibility_range": [0.0, 0.0],
			"layers": 1,
		})
		_layers_in_use |= 1
		_gridmap_cells += rows.size()
		_gridmap_entries += 1


static func _gridmap_item(p_library: MeshLibrary, p_mesh: Mesh) -> int:
	for item in p_library.get_item_list():
		if p_library.get_item_mesh(item) == p_mesh:
			return item
	return -1


func _add_multimesh(p_node: MultiMeshInstance3D) -> void:
	var multimesh := p_node.multimesh
	if multimesh == null or multimesh.mesh == null:
		return
	var path := str(_scene.get_path_to(p_node))
	if multimesh.transform_format != MultiMesh.TRANSFORM_3D:
		_unsupported.append("2D MultiMesh %s" % path)
		return
	var id := _mesh_id(multimesh.mesh)
	if id.is_empty():
		return
	var materials: Array = []
	var sources: Array = []
	for surface in multimesh.mesh.get_surface_count():
		var material := p_node.material_override if p_node.material_override != null else multimesh.mesh.surface_get_material(surface)
		sources.append(material)
		materials.append(_material_id(material))
	_check_translucent_shadow(p_node, sources)
	var count := multimesh.instance_count
	if multimesh.visible_instance_count >= 0:
		count = mini(count, multimesh.visible_instance_count)
	var rows: Array = []
	var distinct := {}
	for index in count:
		var world := p_node.global_transform * multimesh.get_instance_transform(index)
		rows.append(Lib.transform_rows(world))
		distinct[world] = true
		_add_placement(world, multimesh.mesh)
	if count > 1 and distinct.size() == 1:
		_unsupported.append("%s: every MultiMesh instance has the same transform (the renderer kept no instance data)" % path)
		return
	if multimesh.use_colors:
		_unsupported.append("%s: per-instance MultiMesh colors (not exported yet)" % path)
		return
	_instances.append({
		"kind": "multimesh",
		"node": path,
		"mesh": id,
		"materials": materials,
		"transform": Lib.transform_rows(p_node.global_transform),
		"count": count,
		"instances": rows,
		"use_colors": multimesh.use_colors,
		"use_custom_data": multimesh.use_custom_data,
		"cast_shadow": p_node.cast_shadow,
		"gi_mode": p_node.gi_mode,
		"visibility_range": [p_node.visibility_range_begin, p_node.visibility_range_end],
		"layers": p_node.layers,
	})
	_layers_in_use |= p_node.layers
	_multimesh_instances += count
	_multimesh_nodes += 1


## One placement at its row-0 world transform; p_rows holds a mover's transform on every row.
func _add_placement(p_world: Transform3D, p_mesh: Mesh, p_triangles: int = -1, p_rows: Variant = null) -> void:
	_world_transforms.append(p_world)
	_triangles_total += p_triangles if p_triangles >= 0 else int(_meshes[_mesh_ids[p_mesh]["index"]]["triangles"])
	_add_bounds(p_mesh.get_aabb(), p_world, p_rows)


## A placement's bounds: merged into checks.aabb at row 0, and kept for the far-plane test.
func _add_bounds(p_local: AABB, p_world: Transform3D, p_rows: Variant) -> void:
	var box := p_world * p_local
	if _aabb_set:
		_aabb = _aabb.merge(box)
	else:
		_aabb = box
		_aabb_set = true
	if p_rows == null:
		_still_boxes.append(box)
		_still_union = _still_union.merge(box) if _still_union_set else box
		_still_union_set = true
	else:
		_moving_boxes.append([p_local, p_rows])


## camera_far: counts the camera rows on which some placement reaches past the camera's far plane
## inside the view (Lib.box_past_far), at the project's viewport aspect (the comparison renders at
## that aspect). Godot clips that geometry; the UE import does not. The test of the still
## placements is repeated only when the camera's pose or projection changes.
func _check_camera_far() -> void:
	var width := float(ProjectSettings.get_setting("display/window/size/viewport_width", 1920))
	var height := float(ProjectSettings.get_setting("display/window/size/viewport_height", 1080))
	var aspect := width / maxf(height, 1.0)
	var still_past := false
	for row in _camera_poses.size():
		var pose: Array = _camera_poses[row]
		var planes := Lib.far_planes(pose[0], float(pose[1]), bool(pose[3]), aspect, float(pose[2]))
		if row == 0 or pose != (_camera_poses[row - 1] as Array):
			still_past = false
			if _still_union_set and Lib.box_past_far(_still_union, planes):
				for box: AABB in _still_boxes:
					if Lib.box_past_far(box, planes):
						still_past = true
						break
		var past := still_past
		for moving: Array in _moving_boxes:
			if past:
				break
			var rows: Array = moving[1]
			if row < rows.size() and Lib.box_past_far((rows[row] as Transform3D) * (moving[0] as AABB), planes):
				past = true
		if past:
			_camera_far_rows += 1
	if _camera_far_rows > 0:
		_need_approximation("camera_far", str(_scene.get_path_to(_camera)))


static func _has_bones(p_mesh: Mesh) -> bool:
	if not (p_mesh is ArrayMesh):
		return false
	for surface in p_mesh.get_surface_count():
		if ((p_mesh as ArrayMesh).surface_get_format(surface) & Mesh.ARRAY_FORMAT_BONES) != 0:
			return true
	return false


func _mesh_id(p_mesh: Mesh) -> String:
	if _mesh_ids.has(p_mesh):
		return String(_mesh_ids[p_mesh]["id"])
	var id := "m%04d" % _meshes.size()
	var library_mesh := ArrayMesh.new()
	library_mesh.resource_name = id
	var surfaces: Array = []
	var triangles := 0
	var vertices := 0
	if not (p_mesh is ArrayMesh or p_mesh is PrimitiveMesh):
		_unsupported.append("%s mesh %s" % [p_mesh.get_class(), id])
		return ""
	if p_mesh is ArrayMesh and (p_mesh as ArrayMesh).get_blend_shape_count() > 0:
		_unsupported.append("blend shapes on mesh %s" % id)
		return ""
	for surface in p_mesh.get_surface_count():
		if p_mesh is ArrayMesh and (p_mesh as ArrayMesh).surface_get_primitive_type(surface) != Mesh.PRIMITIVE_TRIANGLES:
			_unsupported.append("a non-triangle surface on mesh %s" % id)
			return ""
		var arrays := p_mesh.surface_get_arrays(surface)
		var surface_vertices := (arrays[Mesh.ARRAY_VERTEX] as PackedVector3Array).size()
		var indices: Variant = arrays[Mesh.ARRAY_INDEX]
		var surface_triangles := (indices as PackedInt32Array).size() / 3 if indices != null else surface_vertices / 3
		if arrays[Mesh.ARRAY_BONES] != null:
			_unsupported.append("skinned surface on mesh %s" % id)
			return ""
		library_mesh.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
		library_mesh.surface_set_material(surface, p_mesh.surface_get_material(surface))
		surfaces.append({"triangles": surface_triangles, "vertices": surface_vertices})
		triangles += surface_triangles
		vertices += surface_vertices
	var nextgeo := false
	var preserve_area := bool(p_mesh.get_meta("preserve_area", false))
	var voxel_lod := false
	var foliage_wind := false
	if p_mesh.has_method("get_virtual_geometry"):
		var vgd: Variant = p_mesh.call("get_virtual_geometry")
		if vgd != null:
			nextgeo = true
			voxel_lod = int(vgd.voxel_brick_count) > 0
			foliage_wind = vgd.wind != null
	var source := p_mesh.resource_path if not p_mesh.resource_path.is_empty() and not p_mesh.resource_path.contains("::") else ""
	_mesh_ids[p_mesh] = {"id": id, "index": _meshes.size()}
	_meshes.append({
		"id": id,
		"gltf_node": id,
		"class": p_mesh.get_class(),
		"name": String(p_mesh.resource_name),
		"source": source,
		"surfaces": surfaces,
		"triangles": triangles,
		"vertices": vertices,
		"aabb": Lib.json_value(p_mesh.get_aabb()),
		"nextgeo": nextgeo,
		"preserve_area": preserve_area,
		"voxel_lod": voxel_lod,
		"foliage_wind": foliage_wind,
		"library_mesh": library_mesh,
	})
	return id


func _material_id(p_material: Material) -> String:
	var key: Variant = p_material if p_material != null else "default"
	if _material_ids.has(key):
		return String(_material_ids[key])
	var material := p_material
	var id := "default"
	if material == null:
		material = StandardMaterial3D.new()
	else:
		id = "mat%04d" % _material_count
		_material_count += 1
	_material_ids[key] = id
	var label := id if material.resource_name.is_empty() else "%s (%s)" % [id, material.resource_name]
	if material is ShaderMaterial:
		_add_shader_material(material as ShaderMaterial, id, label)
		return id
	if not (material is BaseMaterial3D):
		_unsupported.append("%s material %s" % [material.get_class(), label])
		return id
	var base := material as BaseMaterial3D
	if base.next_pass != null:
		_unsupported.append("material %s has a next pass" % label)
		return id
	var refusals := Lib.material_refusals(base)
	if not refusals.is_empty():
		_unsupported.append("material %s: %s (not exported yet)" % [label, ", ".join(refusals)])
		return id
	for approximation in Lib.material_approximations(base):
		_need_approximation(approximation, label)
	var albedo_texture: Variant = null
	if base.albedo_texture != null:
		albedo_texture = _texture_id(base.albedo_texture, "albedo")
	var displacement: Variant = null
	if base.heightmap_enabled and base.heightmap_mode == BaseMaterial3D.HEIGHTMAP_MODE_DISPLACEMENT:
		var disp_tex: Variant = null
		if base.heightmap_texture != null:
			disp_tex = _texture_id(base.heightmap_texture, "displacement")
		displacement = {
			"texture": disp_tex,
			"magnitude": base.displacement_magnitude,
			"center": base.displacement_center,
		}
	var emission := base.emission.srgb_to_linear() * base.emission_energy_multiplier if base.emission_enabled else Color(0, 0, 0)
	_materials.append({
		"id": id,
		"name": String(base.resource_name),
		"class": base.get_class(),
		"blend": Lib.material_blend(base),
		"alpha_scissor_threshold": base.alpha_scissor_threshold,
		"two_sided": base.cull_mode == BaseMaterial3D.CULL_DISABLED,
		"albedo_linear": Lib.json_value(base.albedo_color.srgb_to_linear()),
		"albedo_texture": albedo_texture,
		"displacement": displacement,
		"uv1_scale": Lib.json_value(base.uv1_scale),
		"uv1_offset": Lib.json_value(base.uv1_offset),
		"texture_filter": Lib.texture_filter_name(base),
		"texture_repeat": base.texture_repeat,
		"emission_linear": [emission.r, emission.g, emission.b],
		"properties": Lib.storage_properties(base),
	})
	return id


## A ShaderMaterial (APPROXIMATIONS.shader_material): its code, the code's SHA-256 and every
## uniform's value (the material's own, or the shader's default when the material leaves it
## unset); texture uniforms are written as textures. The UE import builds only shaders it knows.
func _add_shader_material(p_material: ShaderMaterial, p_id: String, p_label: String) -> void:
	var shader := p_material.shader
	if shader == null or shader.get_mode() != Shader.MODE_SPATIAL:
		_unsupported.append("ShaderMaterial %s without a spatial shader" % p_label)
		return
	if p_material.next_pass != null or p_material.render_priority != 0:
		_unsupported.append("ShaderMaterial %s with a next pass or a render priority" % p_label)
		return
	_need_approximation("shader_material", p_label)
	var uniforms := {}
	for info: Dictionary in shader.get_shader_uniform_list():
		var name := String(info["name"])
		var value: Variant = p_material.get_shader_parameter(name)
		var is_set := value != null
		if not is_set:
			value = RenderingServer.shader_get_parameter_default(shader.get_rid(), name)
		var entry := {"type": int(info["type"]), "set": is_set}
		if value is Texture2D:
			entry["texture"] = _texture_id(value as Texture2D, "shader")
		elif value is Object:
			_unsupported.append("ShaderMaterial %s uniform %s holds a %s" % [p_label, name, (value as Object).get_class()])
			continue
		else:
			entry["value"] = Lib.json_value(value)
		uniforms[name] = entry
	_materials.append({
		"id": p_id,
		"name": String(p_material.resource_name),
		"class": p_material.get_class(),
		"blend": "shader",
		"shader": {"code": shader.code, "sha256": shader.code.sha256_text(), "uniforms": uniforms},
		"properties": Lib.storage_properties(p_material),
	})


## A texture written as textures/<id>.png (RGBA8, the pixels as stored).
func _texture_id(p_texture: Texture2D, p_usage: String) -> Variant:
	if _texture_ids.has(p_texture):
		var known: Dictionary = _textures[int(_texture_ids[p_texture])]
		if not (p_usage in known["usages"]):
			(known["usages"] as Array).append(p_usage)
		return known["id"]
	var png := Lib.texture_png(p_texture)
	if png.is_empty():
		_unsupported.append("a %s texture (%s) without image data" % [p_usage, p_texture.get_class()])
		return null
	var id := "tex%04d" % _textures.size()
	_texture_ids[p_texture] = _textures.size()
	_textures.append({
		"id": id,
		"file": "textures/%s.png" % id,
		"class": p_texture.get_class(),
		"name": String(p_texture.resource_name),
		"size": [p_texture.get_width(), p_texture.get_height()],
		"mipmaps": p_texture.get_image() != null and p_texture.get_image().has_mipmaps(),
		"usages": [p_usage],
		"png": png,
	})
	return id


## An instance that casts shadows with an alpha-blended surface needs translucent_shadow: Godot
## draws no shadow for it, and the UE import keeps the instance's Cast Shadow on.
func _check_translucent_shadow(p_node: GeometryInstance3D, p_materials: Array) -> void:
	for material: Variant in p_materials:
		if Lib.translucent_shadow(material as Material, p_node.cast_shadow):
			_need_approximation("translucent_shadow", str(_scene.get_path_to(p_node)))
			return


func _need_approximation(p_id: String, p_item: String) -> void:
	if not _approximation_items.has(p_id):
		_approximation_items[p_id] = []
	(_approximation_items[p_id] as Array).append(p_item)


func _add_light(p_light: Light3D) -> void:
	var path := str(_scene.get_path_to(p_light))
	var type := "directional"
	if p_light is OmniLight3D:
		type = "omni"
	elif p_light is SpotLight3D:
		type = "spot"
	elif p_light is AreaLight3D:
		type = "area"
	var transform := p_light.global_transform
	var track: Variant = null
	if p_light is DirectionalLight3D:
		var rows: Array = _directional_rows.get(path, [])
		if rows.size() != _frames:
			_unsupported.append("directional light %s has %d sampled rows, not %d" % [path, rows.size(), _frames])
		elif not rows.is_empty():
			transform = rows[0]
			var moves := false
			for row: Transform3D in rows:
				if row != transform:
					moves = true
					break
			if moves:
				if (p_light as DirectionalLight3D).sky_mode != DirectionalLight3D.SKY_MODE_LIGHT_ONLY:
					_unsupported.append("moving directional light %s must use SKY_MODE_LIGHT_ONLY so the exported sky does not go stale" % path)
				else:
					track = "tracks/l%04d.csv" % _pending_light_tracks.size()
					_pending_light_tracks.append([track, rows])
					_moving_lights += 1
	var color := p_light.light_color.srgb_to_linear()
	var entry := {
		"node": path,
		"type": type,
		"transform": Lib.transform_rows(transform),
		"track": track,
		"direction": Lib.json_value(-transform.basis.z.normalized()),
		"color_linear": [color.r, color.g, color.b],
		"projector": null,
		"properties": Lib.storage_properties(p_light),
	}
	if p_light.light_projector != null:
		_need_approximation("light_projector", path)
		entry["projector"] = _texture_id(p_light.light_projector, "light_projector")
	if p_light is AreaLight3D:
		var area := p_light as AreaLight3D
		entry["area"] = {
			"size": Lib.json_value(area.area_size),
			"texture": _texture_id(area.area_texture, "area_light") if area.area_texture != null else null,
			"normalize_energy": area.area_normalize_energy,
		}
	_lights.append(entry)
	_light_nodes.append([entry, p_light])
	if p_light is DirectionalLight3D and (p_light as DirectionalLight3D).sky_mode != DirectionalLight3D.SKY_MODE_LIGHT_ONLY:
		var energy := p_light.light_energy
		if bool(ProjectSettings.get_setting("rendering/lights_and_shadows/use_physical_light_units", false)):
			energy *= p_light.light_intensity_lux
		_suns.append({
			"direction": transform.basis.z.normalized(),
			"color": color,
			"energy": energy,
			"size": deg_to_rad(p_light.light_angular_distance),
		})


## The light masks against the layers the placed instances use. A cull mask that lights every
## placed layer is carried. One that lights none of them is an approximation
## (APPROXIMATIONS.light_cull_mask): the UE import's lighting channel does not keep it off the
## Static meshes. One that lights some of them is not exported yet. A shadow caster mask that
## leaves out a placed layer has no UE equivalent (APPROXIMATIONS.shadow_caster_mask).
func _resolve_light_masks() -> void:
	for pair: Array in _light_nodes:
		var entry: Dictionary = pair[0]
		var light: Light3D = pair[1]
		var cull := Lib.mask_effect(light.light_cull_mask, _layers_in_use)
		entry["cull_mask_effect"] = cull
		if cull == "some":
			_unsupported.append("%s: a light cull mask that lights some of the placed layers but not all (not exported yet)" % entry["node"])
		elif cull == "none":
			_need_approximation("light_cull_mask", String(entry["node"]))
		var caster := Lib.mask_effect(light.shadow_caster_mask, _layers_in_use) if light.shadow_enabled else "all"
		entry["caster_mask_effect"] = caster
		if caster != "all":
			_need_approximation("shadow_caster_mask", String(entry["node"]))


func _light_types() -> Dictionary:
	var counts := {}
	for light: Dictionary in _lights:
		counts[light["type"]] = int(counts.get(light["type"], 0)) + 1
	return counts


func _rendering() -> Dictionary:
	var project := {}
	for property: Dictionary in ProjectSettings.get_property_list():
		var name := String(property["name"])
		for prefix in PROJECT_PREFIXES:
			if name.begins_with(prefix):
				project[name] = Lib.json_value(ProjectSettings.get_setting(name))
				break
	var rows := {}
	for key: String in RECORD_ROWS:
		if project.has(key):
			rows[key] = RECORD_ROWS[key]
	return {"project": project, "record_rows": rows}


## Calibration markers for the UE import: small boxes whose vertices sit at the origin and 1 m
## along +X, +Y and +Z, so the importer's axis and unit conversion can be read from their bounds.
func _axes_fixture() -> Array:
	var markers := {"axis_o": Vector3.ZERO, "axis_x": Vector3.RIGHT, "axis_y": Vector3.UP, "axis_z": Vector3.BACK}
	var entries: Array = []
	for name: String in markers:
		var box := BoxMesh.new()
		box.size = Vector3(0.1, 0.1, 0.1)
		var arrays := box.get_mesh_arrays()
		var vertices: PackedVector3Array = arrays[Mesh.ARRAY_VERTEX]
		for index in vertices.size():
			vertices[index] += markers[name]
		arrays[Mesh.ARRAY_VERTEX] = vertices
		var mesh := ArrayMesh.new()
		mesh.resource_name = name
		mesh.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
		entries.append({"name": name, "mesh": mesh})
	return entries


func _write_glb(p_path: String, p_entries: Array) -> String:
	var root_node := Node3D.new()
	root_node.name = "library"
	for entry: Dictionary in p_entries:
		var instance := MeshInstance3D.new()
		instance.name = String(entry["name"])
		instance.mesh = entry["mesh"]
		root_node.add_child(instance)
		instance.owner = root_node
	var document := GLTFDocument.new()
	var state := GLTFState.new()
	var error := document.append_from_scene(root_node, state)
	if error == OK:
		error = document.write_to_filesystem(state, p_path)
	root_node.free()
	if error != OK:
		return "glTF export of %s failed (%s)" % [p_path.get_file(), error_string(error)]
	return ""


func _write_text(p_name: String, p_text: String) -> String:
	return _write_bytes(p_name, p_text.to_utf8_buffer())


func _write_bytes(p_name: String, p_bytes: PackedByteArray) -> String:
	var file := FileAccess.open(_out.path_join(p_name), FileAccess.WRITE)
	if file == null:
		return "cannot write %s (%s)" % [p_name, error_string(FileAccess.get_open_error())]
	file.store_buffer(p_bytes)
	file.close()
	return ""

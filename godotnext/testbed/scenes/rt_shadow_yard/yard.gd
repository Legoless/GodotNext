extends Node3D
## RT Shadow Yard (#213, #233). The committed scene holds the sun plus 64
## local lights (20 caster-mask matrix spots and 44 omnis). `--lights=8`
## trims to GM-3's sun + 8 local lights variant (4 matrix spots + 4 omnis).
## `--camera=FlightCam` or `--flight=1` drives FlightCam along FlightPath
## deterministically over 600 frames. `--frames=N` quits unless driven by
## the harness.

const FlightHelper := preload("res://scenes/flight_path_helper.gd")
const SceneArgs := preload("res://scenes/scene_args.gd")

const COUNTS: Array[int] = [8, 64]
const FLIGHT_FRAMES := 600

var _local_frame := 0
var _saw := false
var _limit := -1
var _hold := -1
var _requested := 64
var _fly := false


func _ready() -> void:
	if bool(get_meta("skip_runtime", false)):
		return
	process_priority = 1
	_limit = SceneArgs.int_value("--frames", -1)
	_hold = SceneArgs.int_value("--hold-frame", -1)
	_fly = FlightHelper.should_fly(self)
	var requested := SceneArgs.int_value("--lights", 64)
	if requested in COUNTS:
		_requested = requested
	else:
		push_warning("rt_shadow_yard: unknown light count %d, using 64." % requested)
	if _requested == 8:
		_trim_to_eight_lights()
	if _fly:
		FlightHelper.apply_flight(self, maxi(_hold, 0), FLIGHT_FRAMES)


func _process(_delta: float) -> void:
	if bool(get_meta("skip_runtime", false)):
		return
	var stepped: Dictionary = SceneArgs.step_frame(self, _local_frame, _saw, _hold)
	_local_frame = int(stepped["local_frame"])
	_saw = bool(stepped["saw"])
	if _fly:
		FlightHelper.apply_flight(self, int(stepped["frame"]), FLIGHT_FRAMES)
	var harness := get_node_or_null("/root/Harness")
	if harness != null and (
		(harness.has_method("is_driving_animation") and bool(harness.call("is_driving_animation")))
		or (harness.has_method("is_settling") and bool(harness.call("is_settling")))
	):
		return
	if _limit >= 0 and _local_frame >= _limit:
		get_tree().quit(0)


func _trim_to_eight_lights() -> void:
	# Keep MatrixLight00..03 (4 spots) and YardOmni00..03 (4 omnis); free the remaining 56 local lights.
	var keep := {
		"MatrixLight00": true,
		"MatrixLight01": true,
		"MatrixLight02": true,
		"MatrixLight03": true,
		"YardOmni00": true,
		"YardOmni01": true,
		"YardOmni02": true,
		"YardOmni03": true,
	}
	var removed := 0
	var to_remove: Array[Node] = []
	for child in get_children():
		if child is Light3D and not (child is DirectionalLight3D):
			if not keep.has(String(child.name)):
				to_remove.append(child)
	for node in to_remove:
		remove_child(node)
		node.free()
		removed += 1
	print("rt_shadow_yard: trimmed to 8 local lights (removed %d)." % removed)

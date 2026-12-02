extends Node3D
## Deterministic FlightCam runtime for PN scenes (#148, #234).
## Keeps cam_main current by default; --camera=FlightCam or --flight=1
## drives FlightCam along FlightPath over 600 frames via SceneArgs.step_frame.
## --frames=N quits unless driven by the harness.

const FlightHelper := preload("res://scenes/flight_path_helper.gd")
const SceneArgs := preload("res://scenes/scene_args.gd")

const FLIGHT_FRAMES := 600

var _local_frame := 0
var _saw := false
var _limit := -1
var _hold := -1
var _fly := false


func _ready() -> void:
	if bool(get_meta("skip_runtime", false)):
		return
	process_priority = 1
	_limit = SceneArgs.int_value("--frames", -1)
	_hold = SceneArgs.int_value("--hold-frame", -1)
	_fly = FlightHelper.should_fly(self)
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

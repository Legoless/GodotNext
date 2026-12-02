extends RefCounted
## Deterministic FlightCam helper along a scene's Path3D ("FlightPath") (#233, #234).
## Keeps cam_main current by default; activates FlightCam only when --camera=FlightCam,
## --flight=1, or the scene root carries flight=true metadata.

const SceneArgs := preload("res://scenes/scene_args.gd")

const DEFAULT_FRAMES := 600


static func should_fly(p_root: Node) -> bool:
	return bool(p_root.get_meta("flight", false)) \
			or SceneArgs.value("--flight", "0") == "1" \
			or SceneArgs.value("--camera", "") == "FlightCam"


static func _node_transform(p_node: Node3D) -> Transform3D:
	if p_node.is_inside_tree():
		return p_node.global_transform
	var tf := p_node.transform
	var parent := p_node.get_parent()
	while parent is Node3D:
		tf = (parent as Node3D).transform * tf
		parent = parent.get_parent()
	return tf


static func camera_transform(p_path: Path3D, p_frame: int, p_total_frames: int = DEFAULT_FRAMES) -> Transform3D:
	if p_path == null or p_path.curve == null:
		return Transform3D.IDENTITY
	var path_tf := _node_transform(p_path)
	var length := p_path.curve.get_baked_length()
	if length <= 0.001:
		return path_tf
	var span := maxi(p_total_frames - 1, 1)
	var wrapped := posmod(maxi(p_frame, 0), maxi(p_total_frames, 1))
	var t := float(wrapped) / float(span)
	var dist := clampf(t * length, 0.0, length)
	var look_step := maxf(length * 0.02, 0.5)
	var origin_local := p_path.curve.sample_baked(dist, true)
	var ahead_local: Vector3
	if dist + look_step <= length:
		ahead_local = p_path.curve.sample_baked(dist + look_step, true)
	else:
		var back_local := p_path.curve.sample_baked(maxf(dist - look_step, 0.0), true)
		ahead_local = origin_local + (origin_local - back_local)
	var origin := path_tf * origin_local
	var target := path_tf * ahead_local
	var forward := target - origin
	if forward.length_squared() < 1e-6:
		return Transform3D(path_tf.basis, origin)
	var up := Vector3.UP
	if absf(forward.normalized().dot(up)) > 0.99:
		up = Vector3.FORWARD
	return Transform3D(Basis.looking_at(forward.normalized(), up), origin)


static func apply_flight(p_root: Node3D, p_frame: int, p_total_frames: int = DEFAULT_FRAMES) -> void:
	var camera := p_root.get_node_or_null("FlightCam") as Camera3D
	var path := p_root.get_node_or_null("FlightPath") as Path3D
	if camera == null or path == null:
		return
	camera.global_transform = camera_transform(path, p_frame, p_total_frames)
	camera.current = true
	var main_camera := p_root.get_node_or_null("cam_main") as Camera3D
	if main_camera != null:
		main_camera.current = false
	camera.set_meta("flight_frame", p_frame)

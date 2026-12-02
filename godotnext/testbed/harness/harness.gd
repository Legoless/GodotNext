extends Node

## Capture and timing harness. Idle unless the user arguments contain --mode,
## so other testbed scenes are left alone.

const ArgsScript = preload("res://harness/args.gd")
const ManifestScript = preload("res://harness/manifest.gd")
const ReferencePTScript = preload("res://harness/reference_pt.gd")

const SETTLE_FLAT := 30
const SETTLE_BUDGET := 900
const SETTLE_HARD_STOP := 1020

enum Phase { BOOT, WAIT_SCENE, SETTLE, RELOAD, CAPTURE, TIMING, REFERENCE }
enum WaitGoal { INITIAL, RELOAD }

var _active := false
var _failed := false
var _finalized := false
var _mode := ""
var _scene := ""
var _camera := ""
var _out := ""
var _seed_value := 1
var _frames := 0
var _warmup := 0
var _capture_frames: Array = []
## The output size check (#270) has run, or decided it cannot run.
var _output_size_checked := false
var _hold_frame := -1
## --mask (#95, #190): a content-mask run. Its kept frames are rewritten as single-channel PNGs.
var _mask := ""
var _camera_node: Camera3D
## --reference=pt (#263): the path-traced reference capture, or null.
var _reference_pt: ReferencePTScript
## --nextgi=on (#229): NextGI is forced on in the scene's Environments, and how many were changed.
var _force_nextgi := false
var _nextgi_environments := 0
## --profile-detail / --smrt-off (#310): report-only profiling flags.
var _profile_detail := false
var _smrt_off := false

var _phase := Phase.BOOT
var _wait_goal := WaitGoal.INITIAL
var _reload_from_id := 0

var _settle_draws := 0
var _watch_specialization := true
var _dropped_specialization := false
var _counter_value := {}
var _streak_by_counter := {}

var _capture_index := 0
var _movie_origin := -1
var _exr_saved := 0

var _last_usec := 0
var _timing_seen := 0
var _rows: Array = []
var _pending_timing_row := -1
var _seen_stamp_frames := {}
var _manifest_written := false
var _job := {}
var _driving := false
var _animation_frame := 0
var _nextgi_counters_present := false
## A frame index published by drive_frame() outside a capture or timing run, or -1.
var _external_frame := -1


func _ready() -> void:
	var parsed: Dictionary = ArgsScript.parse(OS.get_cmdline_user_args(), OS.get_cmdline_args())
	if not bool(parsed["present"]):
		set_process(false)
		return
	if not bool(parsed["ok"]):
		_active = true
		_fail(String(parsed["error"]))
		return
	var args: Dictionary = parsed["args"]
	_active = true
	_mode = String(args["mode"])
	_scene = String(args["scene"])
	_camera = String(args["camera"])
	_out = String(args["out"])
	_seed_value = int(args["seed"])
	_frames = int(args["frames"])
	_warmup = int(args["warmup"])
	_capture_frames = args["capture_frames"]
	_hold_frame = int(args.get("hold_frame", -1))
	_mask = String(args.get("mask", ""))
	_force_nextgi = String(args.get("nextgi", "")) == "on"
	_profile_detail = String(args.get("profile_detail", "0")) == "1"
	_smrt_off = String(args.get("smrt_off", "0")) == "1"
	if _profile_detail:
		ProjectSettings.set_setting("debug/settings/profiler/detail_timestamps", true)
		var current_max_ts := int(ProjectSettings.get_setting("debug/settings/profiler/max_timestamp_query_elements", 256))
		if current_max_ts < 2048:
			ProjectSettings.set_setting("debug/settings/profiler/max_timestamp_query_elements", 2048)
	if _smrt_off:
		# Report-only profiling run (#310): 0 rays takes a single 2x2 tap so SMRT projection
		# cost can be sized by difference. Never used for verdict runs.
		ProjectSettings.set_setting("rendering/lights_and_shadows/virtual_shadows/smrt_rays_directional", 0)
		ProjectSettings.set_setting("rendering/lights_and_shadows/virtual_shadows/smrt_rays_local", 0)
	if String(args.get("reference", "")) == "pt":
		_reference_pt = ReferencePTScript.new(self, _out, _scene, _seed_value, int(args["spp"]), maxi(_hold_frame, 0))
	_load_job()
	_job["velocity_dump"] = args.get("velocity_dump", "0")
	if String(_job["velocity_dump"]) == "1" and _mode != "capture":
		_fail("--velocity-dump requires --mode=capture")
		return
	DirAccess.make_dir_recursive_absolute(_out)
	OS.low_processor_usage_mode = false
	RenderingServer.frame_post_draw.connect(_on_frame_post_draw)


func is_driving_animation() -> bool:
	return _external_frame >= 0 or (_active and not _failed and _driving)


func is_settling() -> bool:
	return _active and not _failed and _phase == Phase.SETTLE


func get_animation_frame() -> int:
	return _external_frame if _external_frame >= 0 else _animation_frame


## Publishes a frame index without a capture or timing run. The UE exporter (#235) steps a scene's
## frame-indexed animation through it, so its row N is the pose a timing run shows at measured
## row N. A negative frame stops it.
func drive_frame(p_frame: int) -> void:
	_external_frame = p_frame if p_frame >= 0 else -1


func _process(_delta: float) -> void:
	if not _active or _failed:
		return
	if _phase == Phase.CAPTURE:
		_driving = true
		_animation_frame = _capture_index
	elif _phase == Phase.REFERENCE:
		# The reference accumulates one held frame (#263): the index never advances.
		_driving = true
		_animation_frame = maxi(_hold_frame, 0)
	match _phase:
		Phase.BOOT:
			_boot()
		Phase.WAIT_SCENE:
			_poll_wait_scene()
		Phase.RELOAD:
			_start_reload()
		Phase.TIMING:
			_timing_tick()
		_:
			pass


func _exit_tree() -> void:
	if not _active or _finalized:
		return
	_finalized = true
	if _mode == "capture" and _reference_pt == null:
		_trim_movie_frames()
	_write_manifest()
	if _mode == "timing":
		_write_timing_files()
	if _failed:
		var tree := get_tree()
		if tree != null:
			tree.quit(1)


func _boot() -> void:
	_seed_window()
	if _mode == "capture":
		var viewport := get_viewport()
		if viewport != null:
			viewport.use_hdr_2d = true
	var current := get_tree().current_scene
	if current != null and current.scene_file_path == _scene:
		_enter_loaded_scene()
		return
	_request_scene(current)


func _attach_velocity_dump(record_csv: bool) -> bool:
	if String(_job.get("velocity_dump", "0")) != "1":
		return true
	var scene := get_tree().current_scene
	if scene == null:
		_fail("--velocity-dump requires a loaded scene")
		return false
	var environments := scene.find_children("*", "WorldEnvironment", true, true)
	if environments.is_empty():
		_fail("--velocity-dump requires a WorldEnvironment")
		return false
	var world := environments[0] as WorldEnvironment
	if world.compositor == null:
		world.compositor = Compositor.new()
	else:
		world.compositor = world.compositor.duplicate() as Compositor
	var effect = load("res://harness/velocity_dump.gd").new()
	effect.output_dir = _out if record_csv else ""
	effect.max_frames = (_warmup + _frames) if record_csv else 0
	var effects: Array[CompositorEffect] = world.compositor.compositor_effects.duplicate()
	effects.append(effect)
	world.compositor.compositor_effects = effects
	return true


func _enter_loaded_scene() -> void:
	if _mode == "capture":
		_phase = Phase.SETTLE
		_reset_settle()
		if not _attach_velocity_dump(false):
			return
		_apply_capture_view()
		print("harness: settling until pipeline compilations stay flat for %d frames" % SETTLE_FLAT)
	else:
		_begin_timing()


func _request_scene(current: Node) -> void:
	_reload_from_id = current.get_instance_id() if current != null else 0
	var err := get_tree().change_scene_to_file(_scene)
	if err != OK:
		_fail("cannot load scene %s (%s)" % [_scene, error_string(err)])
		return
	_phase = Phase.WAIT_SCENE
	_wait_goal = WaitGoal.INITIAL


func _poll_wait_scene() -> void:
	var current := get_tree().current_scene
	if current == null or current.scene_file_path != _scene:
		return
	if current.get_instance_id() == _reload_from_id:
		return
	if _wait_goal == WaitGoal.RELOAD and _reference_pt != null:
		_begin_reference()
		return
	if _wait_goal == WaitGoal.RELOAD:
		_phase = Phase.CAPTURE
		_capture_index = 0
		_driving = true
		_animation_frame = 0
		_seed_window()
		if not _attach_velocity_dump(true):
			return
		_apply_capture_view()
		return
	_enter_loaded_scene()


func _start_reload() -> void:
	var current := get_tree().current_scene
	_reload_from_id = current.get_instance_id() if current != null else 0
	_seed_window()
	var err := get_tree().change_scene_to_file(_scene)
	if err != OK:
		_fail("cannot reload scene %s (%s)" % [_scene, error_string(err)])
		return
	_phase = Phase.WAIT_SCENE
	_wait_goal = WaitGoal.RELOAD


## --reference=pt (#263). The reloaded instance accumulates the full pass, then the
## direct-only pass. reference_pt.gd forces a fresh accumulation for each pass.
func _begin_reference() -> void:
	_phase = Phase.REFERENCE
	_driving = true
	_animation_frame = maxi(_hold_frame, 0)
	_seed_window()
	_apply_capture_view()
	if _failed:
		return
	_reference_pt.begin()


## Called by reference_pt.gd when both passes and the reference folder are written.
func finish_reference() -> void:
	_write_manifest()
	var tree := get_tree()
	if tree != null:
		tree.quit(0 if not _failed else 1)


## Called by reference_pt.gd. Fails the run with the harness's usual message.
func fail_reference(message: String) -> void:
	_fail(message)


func get_host_label() -> String:
	return String(_job.get("host", OS.get_name()))


func get_reference_camera() -> Camera3D:
	if _camera_node != null and is_instance_valid(_camera_node):
		return _camera_node
	return get_viewport().get_camera_3d()


func _begin_timing() -> void:
	_check_output_size()
	if _failed:
		return
	_apply_nextgi_flag(get_tree().current_scene)
	if _failed:
		return
	_phase = Phase.TIMING
	_timing_seen = 0
	_driving = true
	_animation_frame = 0
	_nextgi_counters_present = RenderingServer.has_method("nextgi_get_counters")
	_last_usec = Time.get_ticks_usec()
	DisplayServer.window_set_vsync_mode(DisplayServer.VSYNC_DISABLED)
	if RenderingServer.get_rendering_device() == null:
		print("harness: no RenderingDevice; timing.csv will contain wall_ms only")


func _timing_tick() -> void:
	var now := Time.get_ticks_usec()
	var wall_ms := float(now - _last_usec) / 1000.0
	_last_usec = now
	if _timing_seen < _warmup:
		_animation_frame = 0
		_timing_seen += 1
		return
	if _rows.size() >= _frames:
		return
	_rows.append({"wall_ms": wall_ms, "passes": [], "counters": {}})
	_animation_frame = _rows.size() - 1
	_pending_timing_row = _rows.size() - 1
	if _rows.size() >= _frames:
		get_tree().quit(0 if not _failed else 1)


func _on_frame_post_draw() -> void:
	if not _active or _failed:
		return
	if _phase == Phase.SETTLE:
		_poll_settle()
		return
	if _phase == Phase.CAPTURE:
		_on_capture_presented()
		return
	if _phase == Phase.REFERENCE:
		_reference_pt.poll()
		return
	if _pending_timing_row >= 0:
		var row_index := _pending_timing_row
		_pending_timing_row = -1
		var sample := _read_timing_sample()
		_rows[row_index]["passes"] = sample["passes"]
		if sample.has("render_thread_cpu_ms"):
			_rows[row_index]["render_thread_cpu_ms"] = sample["render_thread_cpu_ms"]
		_rows[row_index]["counters"] = _read_nextgi_counters()
		if row_index == 0:
			_write_manifest()


func _poll_settle() -> void:
	_check_output_size()
	if _failed:
		return
	_settle_draws += 1
	var canvas := _counter_streak(RenderingServer.RENDERING_INFO_PIPELINE_COMPILATIONS_CANVAS)
	var mesh := _counter_streak(RenderingServer.RENDERING_INFO_PIPELINE_COMPILATIONS_MESH)
	var surface := _counter_streak(RenderingServer.RENDERING_INFO_PIPELINE_COMPILATIONS_SURFACE)
	var draw := _counter_streak(RenderingServer.RENDERING_INFO_PIPELINE_COMPILATIONS_DRAW)
	var spec := 0
	if _watch_specialization:
		spec = _counter_streak(RenderingServer.RENDERING_INFO_PIPELINE_COMPILATIONS_SPECIALIZATION)
	if _settle_draws % 60 == 0:
		print("harness: settle draws=%d streaks canvas=%d mesh=%d surface=%d draw=%d specialization=%d values canvas=%d mesh=%d surface=%d draw=%d specialization=%d" % [
			_settle_draws,
			canvas,
			mesh,
			surface,
			draw,
			spec,
			int(_counter_value.get(RenderingServer.RENDERING_INFO_PIPELINE_COMPILATIONS_CANVAS, 0)),
			int(_counter_value.get(RenderingServer.RENDERING_INFO_PIPELINE_COMPILATIONS_MESH, 0)),
			int(_counter_value.get(RenderingServer.RENDERING_INFO_PIPELINE_COMPILATIONS_SURFACE, 0)),
			int(_counter_value.get(RenderingServer.RENDERING_INFO_PIPELINE_COMPILATIONS_DRAW, 0)),
			int(_counter_value.get(RenderingServer.RENDERING_INFO_PIPELINE_COMPILATIONS_SPECIALIZATION, 0)),
		])
	var core_flat := canvas >= SETTLE_FLAT and mesh >= SETTLE_FLAT and surface >= SETTLE_FLAT and draw >= SETTLE_FLAT
	var spec_flat := (not _watch_specialization) or spec >= SETTLE_FLAT
	if core_flat and spec_flat:
		print("harness: pipeline counters stayed flat for %d frames after %d draws" % [SETTLE_FLAT, _settle_draws])
		_phase = Phase.RELOAD
		return
	if _watch_specialization and _settle_draws >= SETTLE_BUDGET and core_flat:
		_watch_specialization = false
		_dropped_specialization = true
		print("harness: specialization counter did not stay flat for %d frames within %d draws; settling on canvas, mesh, surface, and draw" % [SETTLE_FLAT, SETTLE_BUDGET])
		_phase = Phase.RELOAD
		return
	if _settle_draws >= SETTLE_HARD_STOP:
		_fail("pipeline compilations did not settle within %d draws" % SETTLE_HARD_STOP)


func _counter_streak(key: int) -> int:
	var value := int(RenderingServer.get_rendering_info(key))
	if not _counter_value.has(key) or int(_counter_value[key]) != value:
		_counter_value[key] = value
		_streak_by_counter[key] = 1
	else:
		_streak_by_counter[key] = int(_streak_by_counter[key]) + 1
	return int(_streak_by_counter[key])


func _reset_settle() -> void:
	_settle_draws = 0
	_watch_specialization = true
	_counter_value = {}
	_streak_by_counter = {}


func _on_capture_presented() -> void:
	var window := _warmup + _frames
	if _capture_index >= window:
		return
	var slot := _capture_index
	_capture_index += 1
	_on_capture_drawn(slot)
	if _capture_index >= window:
		var tree := get_tree()
		if tree != null:
			tree.quit(0 if not _failed else 1)


func _on_capture_drawn(slot: int) -> void:
	if slot == 0:
		# MovieWriterPNGWAV numbers PNGs from zero, one file per drawn iteration.
		# get_frames_drawn() is still the count of draws completed before this one
		# while frame_post_draw is running, which is the PNG index about to be written.
		_movie_origin = int(Engine.get_frames_drawn())
		print("harness: captured window started at movie frame %d" % _movie_origin)
	if _capture_frames.has(slot):
		_save_exr(slot)
	if slot == 0:
		_write_manifest()


func _save_exr(slot: int) -> void:
	var viewport := get_viewport()
	if viewport == null or viewport.get_texture() == null:
		_fail("viewport texture is missing")
		return
	var image := viewport.get_texture().get_image()
	if image == null:
		_fail("viewport image is missing")
		return
	var path := _out.path_join("hdr_%05d.exr" % slot)
	# color_image false keeps the linear viewport values, including negatives.
	var err := image.save_exr(path, false, false, -1.0)
	if err != OK:
		_fail("failed to save %s (%s)" % [path, error_string(err)])
		return
	_exr_saved += 1


## Fails the run when the viewport is not the output size the run asked for (#270), so a window
## that the desktop clamped cannot pass as that size. The engine consumes --resolution, so it is
## never among the harness's arguments. The size comes from the runner record, which the runners
## fill from --resolution. A capture without one uses the size of the first PNG movie frame: the
## engine writes every frame at --resolution (or at the project window size) and resamples the
## viewport into it when the two differ. A timing run without a runner record is not checked.
func _check_output_size() -> void:
	if _output_size_checked:
		return
	var requested := requested_size_from_job(_job)
	var source := "the runner record"
	if requested == Vector2i.ZERO and _mode == "capture":
		var stem := _movie_stem()
		if not stem.is_empty() and Engine.get_write_movie_path().get_extension().to_lower() == "png":
			# This process writes the first frame after its first draw. Before that, a file with
			# the same name can be left over from an earlier run into the same folder.
			if Engine.get_frames_drawn() < 1:
				return
			requested = movie_frame_size(stem)
			source = "the first movie frame"
	_output_size_checked = true
	if requested == Vector2i.ZERO:
		print("harness: output size not checked: no runner record of --resolution and no PNG movie frame")
		return
	var viewport := get_viewport()
	var visible := Vector2i(viewport.get_visible_rect().size) if viewport != null else Vector2i.ZERO
	var error := output_size_error(requested, visible)
	if not error.is_empty():
		_fail(error)
		return
	print("harness: output size %dx%d matches %s" % [visible.x, visible.y, source])


## The runner record's "resolution" ([width, height], from --resolution), or zero without one.
static func requested_size_from_job(job: Dictionary) -> Vector2i:
	var value = job.get("resolution")
	if typeof(value) != TYPE_ARRAY or (value as Array).size() != 2:
		return Vector2i.ZERO
	var size := Vector2i(int(value[0]), int(value[1]))
	if size.x <= 0 or size.y <= 0:
		return Vector2i.ZERO
	return size


## The size of the first movie frame (<stem>00000000.png), or zero when it is not readable.
static func movie_frame_size(stem: String) -> Vector2i:
	var path := "%s%08d.png" % [stem, 0]
	if not FileAccess.file_exists(path):
		return Vector2i.ZERO
	var image := Image.load_from_file(path)
	if image == null or image.is_empty():
		return Vector2i.ZERO
	return image.get_size()


## Empty when the viewport has the requested output size, else the failure message naming both.
static func output_size_error(requested: Vector2i, visible: Vector2i) -> String:
	if requested == visible:
		return ""
	return "output size mismatch: the viewport is %dx%d but the run asked for %dx%d (--resolution), for example because the desktop clamped the window" % [visible.x, visible.y, requested.x, requested.y]


func _read_timing_sample() -> Dictionary:
	var device := RenderingServer.get_rendering_device()
	if device == null:
		return {"passes": []}
	var count := int(device.get_captured_timestamps_count())
	if count <= 1:
		return {"passes": []}
	var stamp_frame := int(device.get_captured_timestamps_frame())
	if _seen_stamp_frames.has(stamp_frame):
		return {"passes": []}
	_seen_stamp_frames[stamp_frame] = true
	var names := PackedStringArray()
	var times: Array = []
	for index in count:
		names.append(device.get_captured_timestamp_name(index))
		times.append(int(device.get_captured_timestamp_gpu_time(index)))
	var cpu_start := int(device.get_captured_timestamp_cpu_time(0))
	var cpu_end := int(device.get_captured_timestamp_cpu_time(count - 1))
	var cpu_delta := maxi(cpu_end - cpu_start, 0)
	var pass_names := PackedStringArray()
	for index in count - 1:
		pass_names.append(names[index])
	var columns := ManifestScript.columns_for_passes(pass_names)
	var passes: Array = []
	for index in count - 1:
		var delta := int(times[index + 1]) - int(times[index])
		if delta < 0:
			delta = 0
		passes.append({
			"column": String(columns[index]),
			"ms": float(delta) / 1000000.0,
		})
	return {
		"passes": passes,
		"render_thread_cpu_ms": float(cpu_delta) / 1000.0,
	}


func _read_nextgi_counters() -> Dictionary:
	var result := {}
	if RenderingServer.has_method("nextgi_get_counters"):
		var value = RenderingServer.call("nextgi_get_counters")
		if typeof(value) == TYPE_DICTIONARY:
			result = (value as Dictionary).duplicate()
	if _profile_detail:
		# Async VSM page counts from RenderingServer.get_rendering_info (#310); never call
		# virtual_shadow_maps_get_debug_info() which reads GPU buffers synchronously.
		result["vsm_pages_allocated"] = int(RenderingServer.get_rendering_info(RenderingServer.RENDERING_INFO_VSM_PAGES_ALLOCATED))
		result["vsm_pages_requested"] = int(RenderingServer.get_rendering_info(RenderingServer.RENDERING_INFO_VSM_PAGES_REQUESTED))
		result["vsm_pages_rerendered"] = int(RenderingServer.get_rendering_info(RenderingServer.RENDERING_INFO_VSM_PAGES_RERENDERED))
		result["vsm_pages_overflow"] = int(RenderingServer.get_rendering_info(RenderingServer.RENDERING_INFO_VSM_PAGES_OVERFLOW))
		for ray_key in ["wrc_vis_rays", "src_coarse_vis_rays", "src_relight_sep_rays", "src_relight_wall_rays"]:
			if not result.has(ray_key):
				result[ray_key] = 0
	else:
		# Keep default runs' summary.json["counters"] keys unchanged when detail profiling is off.
		for ray_key in ["wrc_vis_rays", "src_coarse_vis_rays", "src_relight_sep_rays", "src_relight_wall_rays"]:
			result.erase(ray_key)
	return result


func _apply_capture_view() -> void:
	var viewport := get_viewport()
	if viewport == null:
		return
	viewport.use_hdr_2d = true
	viewport.use_debanding = false
	viewport.use_taa = bool(ProjectSettings.get_setting("rendering/anti_aliasing/quality/use_taa", false))
	viewport.screen_space_aa = Viewport.SCREEN_SPACE_AA_DISABLED
	viewport.msaa_3d = Viewport.MSAA_DISABLED
	var scene := get_tree().current_scene
	if scene == null:
		return
	var environments := 0
	for node in scene.find_children("*", "WorldEnvironment", true, true):
		var world := node as WorldEnvironment
		var environment := world.environment
		if environment == null:
			continue
		if _reference_pt != null:
			# The reference path tracer runs inside NextGI (#27), as the reference_scene checks set it up.
			environment = environment.duplicate() as Environment
			environment.nextgi_enabled = true
			environment.sdfgi_enabled = false
			world.environment = environment
		environments += 1
		apply_capture_environment(environment)
		print("harness: capture fog_enabled=%s volumetric_fog_enabled=%s" % [environment.fog_enabled, environment.volumetric_fog_enabled])
	if _reference_pt != null and environments == 0:
		_fail("--reference=pt needs a WorldEnvironment with an Environment to enable NextGI on")
		return
	_apply_nextgi_flag(scene)
	if _failed:
		return
	_activate_camera(scene)
	var ssaa := get_node_or_null("/root/SSAAReference")
	if ssaa != null and ssaa.has_method("apply_if_active"):
		ssaa.call("apply_if_active", viewport, scene)


## --nextgi=on (#229): turns NextGI on in every Environment of the scene, on a copy, so the
## committed scene is unchanged. The project settings still choose the tier and quality (an
## override.cfg); the manifest records NextGI's status at the end of the run.
func _apply_nextgi_flag(scene: Node) -> void:
	if not _force_nextgi or scene == null:
		return
	_nextgi_environments = force_nextgi(scene)
	if _nextgi_environments == 0:
		_fail("--nextgi=on needs a WorldEnvironment with an Environment to enable NextGI on")
		return
	print("harness: nextgi forced on in %d environment(s)" % _nextgi_environments)


## Sets nextgi_enabled on a copy of each WorldEnvironment's Environment, including those inside
## instanced sub-scenes or added by a scene script. Returns how many.
static func force_nextgi(scene: Node) -> int:
	var count := 0
	for node in scene.find_children("*", "WorldEnvironment", true, false):
		var world := node as WorldEnvironment
		if world.environment == null:
			continue
		var environment := world.environment.duplicate() as Environment
		environment.nextgi_enabled = true
		world.environment = environment
		count += 1
	return count


## Capture-mode environment (§13, #240): linear tonemap at exposure 1,
## glow and adjustments off. The scene's fog and volumetric fog stay as
## authored. Depth fog is evaluated per frame, so it is already
## deterministic under --fixed-fps. Volumetric fog temporal
## reprojection is the one history-carrying part: its accumulated
## history would depend on how many settle frames ran before the
## captured window. Pinning it off gives every captured frame the
## fixed state of no history, in both the settle pass and the
## reloaded instance this is applied to, so two same-seed captures
## stay byte-identical with fog on.
static func apply_capture_environment(environment: Environment) -> void:
	environment.tonemap_mode = Environment.TONE_MAPPER_LINEAR
	environment.tonemap_exposure = 1.0
	environment.glow_enabled = false
	environment.adjustment_enabled = false
	environment.ssao_enabled = false
	environment.ssil_enabled = false
	environment.ssr_enabled = false
	environment.volumetric_fog_temporal_reprojection_enabled = false


func _activate_camera(scene: Node) -> void:
	if _camera.is_empty():
		return
	var node := scene.get_node_or_null(NodePath(_camera))
	if node == null:
		var matches := scene.find_children(_camera, "Camera3D", true, true)
		if matches.is_empty():
			_fail("camera not found: %s" % _camera)
			return
		node = matches[0]
	if node is Camera3D:
		_camera_node = node as Camera3D
		_camera_node.current = true


func _seed_window() -> void:
	seed(_seed_value)
	var root := get_tree().root if get_tree() != null else null
	if root != null:
		_seed_nodes(root)


func _seed_nodes(node: Node) -> void:
	for property in node.get_property_list():
		if String(property["name"]) == "seed" and int(property["type"]) == TYPE_INT:
			node.set("seed", _seed_value)
			if node is GPUParticles3D:
				(node as GPUParticles3D).restart(true)
			break
	for child in node.get_children():
		_seed_nodes(child)


func _load_job() -> void:
	var path := OS.get_environment("GODOTNEXT_HARNESS_JOB")
	if path.is_empty():
		_job = {}
		return
	var text := FileAccess.get_file_as_string(path)
	if text.is_empty():
		_fail("runner job file is empty: %s" % path)
		return
	var parsed = JSON.parse_string(text)
	if typeof(parsed) != TYPE_DICTIONARY:
		_fail("runner job file is not an object: %s" % path)
		return
	_job = parsed


func _build_manifest() -> Dictionary:
	var viewport := get_viewport()
	var scaling_mode := 0
	var scaling_scale := 1.0
	var output_size: Array = [0, 0]
	if viewport != null:
		scaling_mode = int(viewport.scaling_3d_mode)
		scaling_scale = float(viewport.scaling_3d_scale)
		var visible := viewport.get_visible_rect().size
		output_size = [int(visible.x), int(visible.y)]
	var version := Engine.get_version_info()
	var host := String(_job.get("host", OS.get_name()))
	var clock: Dictionary = _job.get("clock", {"locked": false, "detail": "no runner job"})
	var power: Dictionary = _job.get("power", {
		"on_ac": false,
		"powermode": -1,
		"powermode_name": "unknown",
		"thermal": "unknown",
		"before": {},
	})
	if not power.has("after") or typeof(power["after"]) != TYPE_DICTIONARY:
		power = power.duplicate(true)
		power["after"] = {}
	var manifest := {
		"schema": ManifestScript.SCHEMA,
		"host": host,
		"adapter": {
			"name": RenderingServer.get_video_adapter_name(),
			"api_version": RenderingServer.get_video_adapter_api_version(),
		},
		"commit": String(version.get("hash", "")),
		"debug": OS.has_feature("debug"),
		"command_line": {
			"engine": _string_array(OS.get_cmdline_args()),
			"user": _string_array(OS.get_cmdline_user_args()),
		},
		"seed": _seed_value,
		"mode": _mode,
		"scene": _scene,
		"camera": _camera,
		"frames": _frames,
		"warmup": _warmup,
		"capture_frames": _capture_frames.duplicate(),
		"runner": {
			"clock": clock,
			"power": power,
		},
		"scaling_3d_mode": scaling_mode,
		"scaling_3d_scale": scaling_scale,
		"output_size": output_size,
		"msaa_3d": int(viewport.msaa_3d) if viewport != null else 0,
		"video_memory_used": int(RenderingServer.get_rendering_info(RenderingServer.RENDERING_INFO_VIDEO_MEM_USED)),
		# An editor binary, not a release export (§23.4 wants the export for the UE comparison).
		"editor_binary": OS.has_feature("editor"),
		# VSM quality and effective SMRT rays/steps (#310).
		"vsm": ManifestScript.vsm_settings_record(
			int(ProjectSettings.get_setting("rendering/lights_and_shadows/virtual_shadows/quality", 2)),
			int(ProjectSettings.get_setting("rendering/lights_and_shadows/virtual_shadows/smrt_rays_directional", -1)),
			int(ProjectSettings.get_setting("rendering/lights_and_shadows/virtual_shadows/smrt_rays_local", -1)),
			int(ProjectSettings.get_setting("rendering/lights_and_shadows/virtual_shadows/smrt_steps", -1)),
			_smrt_off,
		),
	}
	if _profile_detail:
		manifest["profile_detail"] = true
	if _profile_detail or _smrt_off:
		manifest["report_only"] = true
	if _job.has("source") and typeof(_job["source"]) == TYPE_DICTIONARY:
		manifest["runner"]["source"] = (_job["source"] as Dictionary).duplicate(true)
	if _reference_pt != null:
		manifest["reference"] = "pt"
		manifest["spp"] = _reference_pt.spp
	if _job.has("dlss") and typeof(_job["dlss"]) == TYPE_DICTIONARY:
		manifest["dlss"] = (_job["dlss"] as Dictionary).duplicate(true)
	if _job.has("override") and typeof(_job["override"]) == TYPE_DICTIONARY:
		manifest["override"] = (_job["override"] as Dictionary).duplicate(true)
	if _force_nextgi:
		# The status is project-wide (tier, quality, mode); the UE comparison report also needs the
		# NextGI pass columns in timing.csv to show that the scene's view ran it.
		manifest["nextgi"] = {
			"forced": true,
			"environments": _nextgi_environments,
			"status": RenderingServer.nextgi_get_status(),
		}
	return manifest


func _write_manifest() -> void:
	if _out.is_empty():
		return
	var manifest := _build_manifest()
	var errors := ManifestScript.validate(manifest)
	if errors.size() > 0:
		_fail("manifest failed validation: %s" % ", ".join(errors))
		return
	var path := _out.path_join("manifest.json")
	var file := FileAccess.open(path, FileAccess.WRITE)
	if file == null:
		_fail("cannot write %s" % path)
		return
	file.store_string(JSON.stringify(manifest, "\t"))
	file.store_string("\n")
	file.close()
	_manifest_written = true


func _write_timing_files() -> void:
	if _out.is_empty():
		return
	if _rows.size() != _frames:
		_fail("timing recorded %d rows, expected %d" % [_rows.size(), _frames])
	var csv_path := _out.path_join("timing.csv")
	var csv_file := FileAccess.open(csv_path, FileAccess.WRITE)
	if csv_file == null:
		_fail("cannot write %s" % csv_path)
		return
	csv_file.store_string(ManifestScript.render_csv(_rows))
	csv_file.close()
	var host := String(_job.get("host", OS.get_name()))
	var adapter := RenderingServer.get_video_adapter_name()
	var summary := ManifestScript.summarize(_rows, _warmup, host, adapter, _nextgi_counters_present)
	var summary_path := _out.path_join("summary.json")
	var summary_file := FileAccess.open(summary_path, FileAccess.WRITE)
	if summary_file == null:
		_fail("cannot write %s" % summary_path)
		return
	summary_file.store_string(JSON.stringify(summary, "\t"))
	summary_file.store_string("\n")
	summary_file.close()
	if _profile_detail:
		var counters_path := _out.path_join("counters.csv")
		var counters_file := FileAccess.open(counters_path, FileAccess.WRITE)
		if counters_file == null:
			_fail("cannot write %s" % counters_path)
			return
		counters_file.store_string(ManifestScript.render_counters_csv(_rows))
		counters_file.close()
	if not _failed:
		print("harness: timing complete rows=%d columns=%d" % [_rows.size(), summary["columns"].size()])


func _trim_movie_frames() -> void:
	if _failed and _movie_origin < 0:
		return
	var stem := _movie_stem()
	if stem.is_empty():
		print("harness: capture had no movie writer path; PNG trim skipped")
		return
	var keep := _warmup + _frames
	if _movie_origin < 0:
		_fail("captured window never started")
		return
	for index in keep:
		var source := "%s%08d.png" % [stem, _movie_origin + index]
		var temp := "%s.keep_%08d.png" % [stem, index]
		if not FileAccess.file_exists(source):
			_fail("missing movie frame %s" % source.get_file())
			return
		var err := DirAccess.rename_absolute(source, temp)
		if err != OK:
			_fail("cannot stage %s (%s)" % [source.get_file(), error_string(err)])
			return
	_delete_movie_pngs(stem)
	for index in keep:
		var temp := "%s.keep_%08d.png" % [stem, index]
		var final_path := "%s%08d.png" % [stem, index]
		var err := DirAccess.rename_absolute(temp, final_path)
		if err != OK:
			_fail("cannot rename kept frame %s" % final_path.get_file())
			return
	var wav_path := stem + ".wav"
	if FileAccess.file_exists(wav_path):
		DirAccess.remove_absolute(wav_path)
	if not _mask.is_empty():
		_write_single_channel_masks(stem, keep)
	if not _failed:
		var expected_exr := 0
		for slot in _capture_frames:
			if int(slot) < keep:
				expected_exr += 1
		if _exr_saved != expected_exr:
			_fail("saved %d EXR files, expected %d" % [_exr_saved, expected_exr])
			return
		print("harness: capture complete kept=%d exr=%d" % [keep, _exr_saved])
		if _dropped_specialization:
			print("harness: capture settled without the specialization counter")


## The absolute --write-movie path without its extension, or empty when no movie is written.
func _movie_stem() -> String:
	var movie_path := Engine.get_write_movie_path()
	if movie_path.is_empty():
		return ""
	if movie_path.is_relative_path():
		movie_path = ProjectSettings.globalize_path("res://".path_join(movie_path))
	return movie_path.get_basename()


## --mask runs: each kept frame becomes a single-channel 8-bit PNG (the R8 mask), white where the
## masked content is visible and black elsewhere, beside the run's manifest.
func _write_single_channel_masks(stem: String, keep: int) -> void:
	for index in keep:
		var path := "%s%08d.png" % [stem, index]
		var image := Image.load_from_file(path)
		if image == null or image.is_empty():
			_fail("cannot read mask frame %s" % path.get_file())
			return
		image.convert(Image.FORMAT_L8)
		var err := image.save_png(path)
		if err != OK:
			_fail("cannot write mask frame %s (%s)" % [path.get_file(), error_string(err)])
			return
	print("harness: wrote %d single-channel %s mask frames" % [keep, _mask])


func _delete_movie_pngs(stem: String) -> void:
	var dir_path := stem.get_base_dir()
	var prefix := stem.get_file()
	var dir := DirAccess.open(dir_path)
	if dir == null:
		_fail("cannot open movie directory")
		return
	var doomed: Array = []
	dir.list_dir_begin()
	var file_name := dir.get_next()
	while file_name != "":
		if not dir.current_is_dir() and _is_movie_png(prefix, file_name):
			doomed.append(file_name)
		file_name = dir.get_next()
	dir.list_dir_end()
	for doomed_name in doomed:
		DirAccess.remove_absolute(dir_path.path_join(String(doomed_name)))


func _is_movie_png(prefix: String, file_name: String) -> bool:
	if not file_name.begins_with(prefix) or not file_name.ends_with(".png"):
		return false
	var middle := file_name.substr(prefix.length(), file_name.length() - prefix.length() - 4)
	return middle.length() == 8 and middle.is_valid_int()


func _string_array(values: PackedStringArray) -> Array:
	var out: Array = []
	for value in values:
		out.append(String(value))
	return out


func _fail(message: String) -> void:
	if not _failed:
		_failed = true
		print("harness: " + message)
	var tree := get_tree()
	if tree != null:
		tree.quit(1)

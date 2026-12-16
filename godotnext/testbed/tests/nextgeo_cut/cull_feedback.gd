extends "res://tests/nextgeo_cut/camera_projection.gd"

## Check that the normal GPU culling readback reports draw pressure without
## running the slower CPU reference cut on every frame.


func _check_mesh(_instance: MeshInstance3D) -> void:
	ProjectSettings.set_setting("rendering/nextgeo/debug_stats", false)
	_camera.position.z = 7.0
	var first := Engine.get_frames_drawn() + 8
	var previous := -1
	var seen := 0
	for _i in 60:
		await RenderingServer.frame_post_draw
		var stats := RenderingServer.virtual_geometry_get_debug_stats(root.get_viewport_rid())
		var frame := int(stats.get("last_cull_frame", -1))
		if frame < first or frame == previous:
			continue
		var peak := int(stats.get("last_cull_clusters", 0))
		var limit := int(stats.get("phase_cluster_capacity", 0))
		var requested := int(ProjectSettings.get_setting("rendering/limits/nextgeo/max_clusters_per_phase", 1966080))
		var path := str(stats.get("hw_raster_path", ""))
		var expected := 1966080 if path == "mesh" else clampi(requested, 1966080, 4194240)
		if limit != expected or path not in ["mesh", "vertex"]:
			_failures.append("Unexpected %s phase limit %d for %d requested" % [path, limit, requested])
		_results["path"] = path
		_results["limit"] = limit
		if frame < previous or frame > Engine.get_frames_drawn() or peak <= 0 or peak > limit or int(stats.get("last_cull_overflow", -1)) != 0:
			_failures.append("Invalid GPU cull at frame %d, peak %d, limit %d" % [frame, peak, limit])
		previous = frame
		seen += 1
		if seen == 8:
			break
	if seen != 8:
		_failures.append("Missing GPU pressure samples with debug checks off")
	_results["readbacks"] = seen

extends "res://tests/nextgeo_voxels/two_sided.gd"

## The lightweight readback must count voxels in a recording with the CPU
## reference cut off, including at the transition where both routes draw.


func _measure(label: String, voxels: bool, back: bool, ortho: bool, overlap: bool = false) -> void:
	ProjectSettings.set_setting("rendering/nextgeo/debug_stats", false)
	ProjectSettings.set_setting("rendering/nextgeo/experimental/voxels", voxels)
	_panel.rotation.y = PI if back else 0.0
	_camera.projection = Camera3D.PROJECTION_ORTHOGONAL if ortho else Camera3D.PROJECTION_PERSPECTIVE
	var first := Engine.get_frames_drawn() + 8
	var previous := -1
	var consecutive := 0
	for _i in 90:
		await RenderingServer.frame_post_draw
		var stats := RenderingServer.virtual_geometry_get_debug_stats(root.get_viewport_rid())
		var frame := int(stats.get("last_cull_frame", -1))
		if frame < first or frame == previous:
			continue
		previous = frame
		var bricks := int(stats.get("voxel_bricks", -1))
		var cap := int(stats.get("voxel_brick_capacity", 0))
		var count := int(stats.get("voxel_bricks_phase1", -1)) + int(stats.get("voxel_bricks_phase2", -1))
		var clusters := int(stats.get("last_cull_clusters", -1))
		var ok := bricks >= 0 and bricks == count and bricks <= cap and (bricks > 0) == voxels
		ok = ok and clusters >= 0 and (clusters > 0) == (not voxels or overlap)
		consecutive = consecutive + 1 if ok and int(stats.get("last_cull_overflow", -1)) == 0 else 0
		if consecutive == 4:
			_results[label] = {"bricks": bricks, "clusters": clusters, "capacity": cap}
			return
	_failures.append("%s did not report the active geometry with debug statistics off" % label)

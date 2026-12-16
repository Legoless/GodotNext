extends "res://tests/nextgeo_cut/camera_projection.gd"

## Only the full-detail top of the sphere enters the bottom of the view.
## Stripping to a small fallback must keep both the draw and each batch element.


func _batch(mesh: Mesh, position: Vector3) -> MultiMesh:
	var batch := MultiMesh.new()
	batch.transform_format = MultiMesh.TRANSFORM_3D
	batch.mesh = mesh
	batch.instance_count = 1
	batch.set_instance_transform(0, Transform3D(Basis.IDENTITY, position))
	return batch


func _check_mesh(instance: MeshInstance3D) -> void:
	var original := instance.mesh as ArrayMesh
	var stripped := ArrayMesh.new()
	var small := BoxMesh.new()
	small.size = Vector3(0.5, 0.5, 0.5)
	stripped.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, small.get_mesh_arrays())
	stripped.surface_set_material(0, original.surface_get_material(0))
	var geometry := original.virtual_geometry.duplicate(true) as VirtualGeometryData
	geometry.set_coarse_fallback([])
	stripped.virtual_geometry = geometry
	var offset := Vector3(0.0, -4.0, 0.0)
	instance.mesh = stripped
	instance.position = offset
	await _measure("mesh_edge", 0.0, 7.0, true)

	instance.visible = false
	var group := MultiMeshInstance3D.new()
	group.multimesh = _batch(stripped, offset)
	instance.get_parent().add_child(group)
	await _measure("batch_edge", 0.0, 7.0, true)
	var bounds := group.multimesh.get_aabb()
	_results["batch_top"] = bounds.end.y
	if bounds.end.y < -2.01 or bounds.position.y > -5.99:
		_failures.append("Batch bounds exclude full geometry at the frustum edge")

	# Explicit custom bounds still take precedence over automatic culling bounds.
	stripped.custom_aabb = AABB(Vector3(-1, -3, -1), Vector3(2, 6, 2))
	var custom := _batch(stripped, offset)
	await RenderingServer.frame_post_draw
	var overridden := custom.get_aabb()
	if not is_equal_approx(overridden.end.y, -1.0) or not is_equal_approx(overridden.position.y, -7.0):
		_failures.append("Explicit mesh bounds did not override the virtual bounds")

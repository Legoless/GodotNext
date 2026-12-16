extends "res://tests/nextgeo_cut/camera_projection.gd"

## A stationary instance must pick the same geometry after restoring its
## LOD bias, even if the transform did not change between draws.


func _check_bias(subject: GeometryInstance3D, label: String, ortho: bool) -> void:
	subject.lod_bias = 1.0
	await _measure(label + "_default", 0.0, 7.0, ortho)
	subject.lod_bias = 0.0
	await _measure(label + "_coarse", 0.0, 7.0, ortho)
	subject.lod_bias = 8.0
	await _measure(label + "_fine", 0.0, 7.0, ortho)
	subject.lod_bias = 1.0
	await _measure(label + "_restored", 0.0, 7.0, ortho)
	var coarse := int(_results.get(label + "_coarse", {}).get("clusters", 0))
	var normal := int(_results.get(label + "_default", {}).get("clusters", 0))
	var fine := int(_results.get(label + "_fine", {}).get("clusters", 0))
	if coarse <= 0 or coarse >= normal or normal >= fine:
		_failures.append("%s did not refine with bias: %d / %d / %d" % [label, coarse, normal, fine])
	if _results.get(label + "_default") != _results.get(label + "_restored"):
		_failures.append("%s did not restore the default cut" % label)


func _check_mesh(instance: MeshInstance3D) -> void:
	await _check_bias(instance, "mesh", false)
	await _check_bias(instance, "ortho", true)
	var batch := MultiMeshInstance3D.new()
	batch.multimesh = MultiMesh.new()
	batch.multimesh.transform_format = MultiMesh.TRANSFORM_3D
	batch.multimesh.mesh = instance.mesh
	batch.multimesh.instance_count = 1
	batch.multimesh.set_instance_transform(0, Transform3D.IDENTITY)
	instance.visible = false
	instance.get_parent().add_child(batch)
	await _check_bias(batch, "multimesh", false)

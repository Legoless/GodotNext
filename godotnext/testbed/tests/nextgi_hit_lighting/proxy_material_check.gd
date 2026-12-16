extends SceneTree

## Run with full hardware ray tracing and material shaders enabled. The only
## object in the scene is a virtualized opaque mesh with a static ray proxy.

var _failures: Array[String] = []
var _results := {}
var _instance: MeshInstance3D


func _initialize() -> void:
	_run.call_deferred()


func _measure(label: String, expect_fallback: bool) -> void:
	var deadline := Time.get_ticks_msec() + 60000
	var stable := 0
	var observed := {}
	while Time.get_ticks_msec() < deadline:
		await RenderingServer.frame_post_draw
		var info := RenderingServer.nextgi_get_tier_info()
		var counters := RenderingServer.nextgi_get_counters()
		var geometries := int(counters.get("hit_geometries", 0))
		var fallback := int(counters.get("hit_fallback_geometries", -1))
		var streams := int(counters.get("hit_no_stream_geometries", -1))
		var linked := int(counters.get("hit_groups_linked", 0))
		observed = {"geometry": geometries, "fallback": fallback, "missing_stream": streams, "linked": linked}
		var ready: bool = info.get("tier") == "HWRT" and info.get("hardware_ray_tracing_mode") == "FULL"
		ready = ready and int(info.get("proxy_blas_parts", 0)) > 0 and bool(info.get("hit_lighting_gi_active", false))
		ready = ready and int(counters.get("hit_groups_pending", -1)) == 0 and linked > 0 and geometries > 0 and streams == 0
		stable = stable + 1 if ready and fallback == (geometries if expect_fallback else 0) else 0
		if stable >= 8:
			break
	_results[label] = observed
	if stable < 8:
		_failures.append("%s did not reach the expected proxy material route: %s" % [label, observed])


func _run() -> void:
	ProjectSettings.set_setting("rendering/global_illumination/nextgi/quality", 3)
	ProjectSettings.set_setting("rendering/global_illumination/nextgi/hit_lighting_gi", true)
	var world := Node3D.new()
	root.add_child(world)
	var environment := WorldEnvironment.new()
	environment.environment = Environment.new()
	environment.environment.nextgi_enabled = true
	environment.environment.nextgi_ray_lighting_mode = Environment.NEXTGI_RAY_LIGHTING_MODE_HIT_LIGHTING_FOR_REFLECTIONS
	world.add_child(environment)
	var camera := Camera3D.new()
	world.add_child(camera)
	camera.look_at_from_position(Vector3(0, 1, 4), Vector3.ZERO, Vector3.UP)
	camera.make_current()

	var box := BoxMesh.new()
	box.subdivide_width = 16
	box.subdivide_height = 16
	box.subdivide_depth = 16
	var surface := StandardMaterial3D.new()
	surface.albedo_color = Color(0.7, 0.3, 0.1)
	var importer := ImporterMesh.new()
	importer.add_surface(Mesh.PRIMITIVE_TRIANGLES, box.get_mesh_arrays(), [] as Array[Array], {}, surface)
	var path := "user://proxy_material_%s.ngm" % OS.get_process_id()
	var err := importer.build_virtual_geometry(path)
	var mesh := importer.get_mesh()
	if err != OK or mesh == null or mesh.virtual_geometry == null or mesh.virtual_geometry.rt_proxy_uvs.is_empty():
		_failures.append("Could not build an opaque proxy with UVs (%d)" % err)
	else:
		_instance = MeshInstance3D.new()
		_instance.mesh = mesh
		_instance.gi_mode = GeometryInstance3D.GI_MODE_STATIC
		world.add_child(_instance)
		await _measure("opaque", false)

		# The proxy only carries UV0. A material that reads UV2 must fall back
		# even after its hit shader links. Restoring the material must recover.
		var material := ShaderMaterial.new()
		material.shader = Shader.new()
		material.shader.code = "shader_type spatial; void fragment() { ALBEDO = vec3(UV2, 0.5); }"
		_instance.material_override = material
		await _measure("secondary_uv", true)
		_instance.material_override = null
		await _measure("restored", false)

	world.free()
	if FileAccess.file_exists(path):
		DirAccess.remove_absolute(ProjectSettings.globalize_path(path))
	_results["failures"] = _failures
	_results["pass"] = _failures.is_empty()
	print("GODOTNEXT_RESULT " + JSON.stringify(_results))
	quit(0 if _failures.is_empty() else 1)

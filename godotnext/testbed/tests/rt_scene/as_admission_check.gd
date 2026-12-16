extends Node

## NextGI AS-budget admission stress check (#334 step 8; plan §8.2, §8.4 and §2.1 line 1b).
##
## Records how master's AS admission behaves under budget pressure. Each case asserts today's behavior, and each of
## #334's steps 2 to 5 switches its case when it lands:
## - A: a compacted static mesh whose material changes at a budget just above rt_as_bytes is refused every frame and
##   held out of the TLAS (rt_as_held_dirty_bytes stays above 0).
## - B: at the same budget, two refused new meshes under the line-1b cap, ahead of a small one that fits and together
##   with it over the cap, keep the small one from building.
## - C: at a budget of rt_as_bytes plus one full proxy part's estimate, a NextGeo mesh of four full 128k-triangle proxy
##   parts builds one part and holds it out of the TLAS (proxy_blas_parts stays 1).
## - D: a GPUParticles3D draw-pass mesh's BLAS is not in rt_as_bytes (with and without the particles it is the same).
## - E: evicting an absent mesh preserves the visible scene's lighting. The evicted mesh is not rebuilt when
##   it is shown again, and stays out of the TLAS.
## Every case starts from a fresh world with every other mesh in view, and sets its budget through
## rendering/global_illumination/nextgi/debug/as_budget_bytes. It needs the HWRT tier and fails on any other.
##
## Run it through its runner:
##   godotnext/testbed/tests/rt_scene/run_as_admission_check.sh -- <godot> --path godotnext/testbed \
##     --rendering-driver vulkan res://tests/rt_scene/as_admission_check.tscn
## It prints one "GODOTNEXT_RESULT <json>" line and exits 0 when every check passes, 1 otherwise.

const BUDGET_SETTING := "rendering/global_illumination/nextgi/debug/as_budget_bytes"
const LINE_1B_TRIANGLE_CAP := 250000 # NEXTGI_RT_BUILD_TRIANGLE_CAP.
const ABSENT_FRAMES := 120 # NEXTGI_RT_ABSENT_FRAMES.
const PART_TRIANGLES := 131072 # NEXTGEO_RT_PROXY_MAX_PART_TRIANGLES.
const SETTLE_FRAMES := 300
const STABLE_FRAMES := 8
const WATCH_FRAMES := 60 # Well within ABSENT_FRAMES, so no held mesh ages into an eviction.

const SUBJECT_CELLS := Vector2i(250, 200) # 100,000 triangles.
const STATIC_CELLS := Vector2i(100, 100) # 20,000 triangles.
const LARGE_CELLS := Vector2i(240, 256) # 122,880 triangles: two fit the cap, both refused.
const SMALL_CELLS := Vector2i(64, 64) # 8,192 triangles: with the two large ones over the cap.
const E_CELLS := Vector2i(40, 25) # 2,000 triangles.
const SHEET_QUADS := 512 # 524,288 triangles: four full proxy parts.

var _failures := PackedStringArray()
var _temp_files: Array[String] = []
var _viewport: SubViewport


func _ready() -> void:
	var result := await run()
	ProjectSettings.set_setting(BUDGET_SETTING, 0)
	for path in _temp_files:
		DirAccess.remove_absolute(ProjectSettings.globalize_path(path))
	print("GODOTNEXT_RESULT " + JSON.stringify(result))
	get_tree().quit(0 if bool(result["pass"]) else 1)


func _check(p_condition: bool, p_what: String) -> void:
	if not p_condition:
		_failures.append(p_what)


## nextgi_rt_estimate_blas_bytes(): 160 bytes per triangle and a 16 KiB header.
func _estimate(p_triangles: int) -> int:
	return p_triangles * 160 + 16384


func _frame() -> Dictionary:
	await RenderingServer.frame_post_draw
	return RenderingServer.nextgi_get_tier_info()


## The TLAS instances the CPU fed in the last TLAS phase: rt_instance_count without the GPU-written particle elements.
func _cpu_instances(p_info: Dictionary) -> int:
	return int(p_info.get("rt_instance_count", 0)) - int(RenderingServer.nextgi_get_counters().get("rt_gpu_written_instances", 0))


func _frames(p_count: int) -> Dictionary:
	var info: Dictionary = {}
	for _i in p_count:
		info = await _frame()
	return info


## Waits until no BLAS builds or compacts, nothing is held dirty and rt_as_bytes stays put for STABLE_FRAMES frames.
func _settle(p_label: String) -> Dictionary:
	var info: Dictionary = {}
	var stable := 0
	var last_bytes := -1
	for _i in SETTLE_FRAMES:
		info = await _frame()
		var bytes := int(info.get("rt_as_bytes", -1))
		var quiet := int(info.get("rt_blas_build_count", -1)) == 0 and int(info.get("rt_compaction_copies", -1)) == 0 and int(info.get("rt_as_held_dirty_bytes", -1)) == 0
		stable = stable + 1 if quiet and bytes == last_bytes else 0
		last_bytes = bytes
		if stable >= STABLE_FRAMES:
			return info
	_check(false, "%s: the RT scene did not settle in %d frames" % [p_label, SETTLE_FRAMES])
	return info


func _material(p_color: Color) -> StandardMaterial3D:
	var material := StandardMaterial3D.new()
	material.albedo_color = p_color
	return material


## A flat grid of 2 * p_cells.x * p_cells.y triangles with its own resource and an opaque material.
func _grid_mesh(p_cells: Vector2i, p_size: Vector2, p_color: Color) -> ArrayMesh:
	var vertices := PackedVector3Array()
	var normals := PackedVector3Array()
	var indices := PackedInt32Array()
	for z in p_cells.y + 1:
		for x in p_cells.x + 1:
			vertices.append(Vector3((float(x) / float(p_cells.x) - 0.5) * p_size.x, 0.0, (float(z) / float(p_cells.y) - 0.5) * p_size.y))
			normals.append(Vector3.UP)
	for z in p_cells.y:
		for x in p_cells.x:
			var i0 := z * (p_cells.x + 1) + x
			indices.append_array([i0, i0 + 1, i0 + p_cells.x + 1, i0 + 1, i0 + p_cells.x + 2, i0 + p_cells.x + 1])
	var arrays := []
	arrays.resize(Mesh.ARRAY_MAX)
	arrays[Mesh.ARRAY_VERTEX] = vertices
	arrays[Mesh.ARRAY_NORMAL] = normals
	arrays[Mesh.ARRAY_INDEX] = indices
	var mesh := ArrayMesh.new()
	mesh.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
	mesh.surface_set_material(0, _material(p_color))
	return mesh


## A 1 m sheet of SHEET_QUADS^2 quads with 2 cm of noise and matching normals, so its RT proxy keeps every triangle:
## four full PART_TRIANGLES parts.
func _nextgeo_sheet() -> ArrayMesh:
	var n := SHEET_QUADS
	var vertices := PackedVector3Array()
	var normals := PackedVector3Array()
	var indices := PackedInt32Array()
	vertices.resize((n + 1) * (n + 1))
	normals.resize(vertices.size())
	for z in n + 1:
		for x in n + 1:
			var h := fposmod(sin(float(x) * 12.9898 + float(z) * 78.233) * 43758.5453, 1.0)
			vertices[z * (n + 1) + x] = Vector3(float(x) / float(n) - 0.5, 0.02 * (h - 0.5), float(z) / float(n) - 0.5)
	for z in n + 1:
		for x in n + 1:
			var hx := vertices[z * (n + 1) + mini(x + 1, n)].y - vertices[z * (n + 1) + maxi(x - 1, 0)].y
			var hz := vertices[mini(z + 1, n) * (n + 1) + x].y - vertices[maxi(z - 1, 0) * (n + 1) + x].y
			normals[z * (n + 1) + x] = Vector3(-hx, 2.0 / float(n), -hz).normalized()
	indices.resize(n * n * 6)
	var write := 0
	for z in n:
		for x in n:
			var i0 := z * (n + 1) + x
			indices[write] = i0
			indices[write + 1] = i0 + 1
			indices[write + 2] = i0 + n + 1
			indices[write + 3] = i0 + 1
			indices[write + 4] = i0 + n + 2
			indices[write + 5] = i0 + n + 1
			write += 6
	var arrays := []
	arrays.resize(Mesh.ARRAY_MAX)
	arrays[Mesh.ARRAY_VERTEX] = vertices
	arrays[Mesh.ARRAY_NORMAL] = normals
	arrays[Mesh.ARRAY_INDEX] = indices
	var source := ArrayMesh.new()
	source.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
	source.surface_set_material(0, _material(Color(0.7, 0.7, 0.7)))
	var importer := ImporterMesh.from_mesh(source)
	var path := "user://as_admission_sheet.ngm"
	_temp_files.append(path)
	var err := importer.build_virtual_geometry(path)
	var mesh := importer.get_mesh()
	if err != OK or mesh == null or mesh.get_virtual_geometry() == null:
		_check(false, "C: build_virtual_geometry failed (err=%d)" % err)
		return null
	return mesh


func _add_instance(p_parent: Node3D, p_mesh: Mesh, p_position: Vector3, p_scale: float = 1.0) -> MeshInstance3D:
	var instance := MeshInstance3D.new()
	instance.mesh = p_mesh
	instance.position = p_position
	instance.scale = Vector3.ONE * p_scale
	p_parent.add_child(instance)
	return instance


## A fresh world in the check's viewport: environment, camera, light, three static meshes, the E mesh (its own
## resource, one instance) and, unless p_particles is false, a GPUParticles3D with an opaque, unshared draw-pass mesh.
func _make_world(p_particles: bool = true) -> Dictionary:
	var root := Node3D.new()
	_viewport.add_child(root)
	var environment := Environment.new()
	environment.nextgi_enabled = true
	environment.sdfgi_enabled = false
	environment.background_mode = Environment.BG_COLOR
	environment.background_color = Color(0.4, 0.5, 0.6)
	var world_environment := WorldEnvironment.new()
	world_environment.environment = environment
	root.add_child(world_environment)
	var camera := Camera3D.new()
	camera.position = Vector3(0.0, 6.0, 10.0)
	camera.rotation_degrees = Vector3(-30.0, 0.0, 0.0)
	camera.current = true
	root.add_child(camera)
	var sun := DirectionalLight3D.new()
	sun.rotation_degrees = Vector3(-50.0, 30.0, 0.0)
	root.add_child(sun)
	for index in 3:
		_add_instance(root, _grid_mesh(STATIC_CELLS, Vector2(2.0, 2.0), Color(0.6, 0.3 + 0.2 * index, 0.3)), Vector3(-4.0 + 4.0 * index, 0.0, -4.0))
	var e_instance := _add_instance(root, _grid_mesh(E_CELLS, Vector2(1.0, 1.0), Color(0.3, 0.6, 0.3)), Vector3(3.5, 0.5, 1.0))
	var particles: GPUParticles3D = null
	if p_particles:
		particles = GPUParticles3D.new()
		particles.amount = 16
		particles.lifetime = 4.0
		particles.process_material = ParticleProcessMaterial.new()
		var draw_mesh := BoxMesh.new()
		draw_mesh.size = Vector3(0.2, 0.2, 0.2)
		draw_mesh.material = _material(Color(0.8, 0.8, 0.2))
		particles.draw_pass_1 = draw_mesh
		particles.position = Vector3(-3.5, 1.0, 1.0)
		root.add_child(particles)
	return {"root": root, "e_instance": e_instance, "particles": particles}


func _free_world(p_world: Dictionary) -> void:
	ProjectSettings.set_setting(BUDGET_SETTING, 0)
	var root: Node3D = p_world["root"]
	root.queue_free()
	await _frames(8)


## Adds the A subject (a static mesh well inside the line-1b cap) once the world has settled, and measures its
## compacted BLAS bytes as the change in rt_as_bytes.
func _add_subject(p_world: Dictionary, p_label: String) -> Dictionary:
	var before := await _settle(p_label + ": before the subject")
	var mesh := _grid_mesh(SUBJECT_CELLS, Vector2(3.0, 3.0), Color(0.3, 0.3, 0.7))
	var instance := _add_instance(p_world["root"], mesh, Vector3(0.0, 0.0, 0.0))
	var after := await _settle(p_label + ": the subject built and compacted")
	var compacted := int(after.get("rt_as_bytes", 0)) - int(before.get("rt_as_bytes", 0))
	var estimate := _estimate(2 * SUBJECT_CELLS.x * SUBJECT_CELLS.y)
	_check(compacted > 0 and compacted < estimate, "%s: the subject's compacted BLAS (%d bytes) is under its estimate (%d bytes)" % [p_label, compacted, estimate])
	return {"mesh": mesh, "instance": instance, "info": after, "compacted": compacted, "estimate": estimate}


func run() -> Dictionary:
	_viewport = SubViewport.new()
	_viewport.size = Vector2i(64, 64)
	_viewport.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	add_child(_viewport)

	# The HWRT tier first: anywhere else there is no AS admission to check, so the check fails.
	var probe := _make_world(false)
	var info := await _frames(4)
	var tier := String(info.get("tier", ""))
	await _free_world(probe)
	_check(tier == "HWRT", "the check needs the HWRT tier; it runs on '%s' (reason '%s')" % [tier, String(info.get("reason", ""))])
	if not _failures.is_empty():
		return {"pass": false, "tier": tier, "failures": _failures}
	for key in ["rt_as_bytes", "rt_as_admission_refusals", "rt_as_admission_reserved_bytes", "rt_as_held_dirty_bytes"]:
		_check(info.has(key), "nextgi_get_tier_info() reports %s" % key)
	if not _failures.is_empty():
		return {"pass": false, "tier": tier, "failures": _failures}

	var results := {}
	results["a"] = await _case_a()
	results["b"] = await _case_b()
	results["c"] = await _case_c()
	results["d"] = await _case_d()
	results["e"] = await _case_e()
	results["pass"] = _failures.is_empty()
	results["device"] = RenderingServer.get_video_adapter_name()
	results["driver"] = RenderingServer.get_current_rendering_driver_name()
	results["failures"] = _failures
	return results


## A: a compacted static mesh made dirty at a budget above rt_as_bytes by less than its estimate minus its compacted
## size. Today the rebuild weighs the estimate against the compacted credit and is refused every frame. Fixed (step 2):
## back in the TLAS well within ABSENT_FRAMES.
func _case_a() -> Dictionary:
	var world := _make_world()
	var subject := await _add_subject(world, "A")
	var settled: Dictionary = subject["info"]
	var margin := (int(subject["estimate"]) - int(subject["compacted"])) / 2
	ProjectSettings.set_setting(BUDGET_SETTING, int(settled.get("rt_as_bytes", 0)) + margin)
	var base := await _frames(3)
	var base_instances := _cpu_instances(base)
	(subject["mesh"] as ArrayMesh).surface_set_material(0, _material(Color(0.7, 0.3, 0.3)))
	var info: Dictionary = {}
	var held_frames := 0
	var min_refusals := 1 << 30
	var max_instances := 0
	var exceeded := false
	for frame in WATCH_FRAMES:
		info = await _frame()
		if frame < 2:
			continue
		held_frames += 1 if int(info.get("rt_as_held_dirty_bytes", 0)) > 0 else 0
		min_refusals = mini(min_refusals, int(info.get("rt_as_admission_refusals", 0)))
		max_instances = maxi(max_instances, _cpu_instances(info))
		exceeded = exceeded or bool(info.get("rt_as_memory_exceeded", true))
	_check(held_frames == WATCH_FRAMES - 2, "A: today the dirty subject is held out of the TLAS on every frame (%d of %d)" % [held_frames, WATCH_FRAMES - 2])
	_check(min_refusals >= 1, "A: today its rebuild is refused every frame (min refusals %d)" % min_refusals)
	_check(max_instances < base_instances, "A: today the subject stays out of the TLAS (%d instances, %d before)" % [max_instances, base_instances])
	_check(not exceeded, "A: rt_as_memory_exceeded stays false")
	await _free_world(world)
	return {"margin": margin, "compacted": subject["compacted"], "estimate": subject["estimate"], "held_frames": held_frames, "min_refusals": min_refusals, "base_instances": base_instances, "max_instances": max_instances}


## B: at A's budget, two new meshes under the cap that are refused, scheduled ahead of a small one that fits, the
## three together over the cap. Today the refused ones spend the cap and the small one never builds. Fixed (step 3):
## the small one builds.
func _case_b() -> Dictionary:
	var world := _make_world()
	var subject := await _add_subject(world, "B")
	var settled: Dictionary = subject["info"]
	var margin := (int(subject["estimate"]) - int(subject["compacted"])) / 2
	var large_triangles := 2 * LARGE_CELLS.x * LARGE_CELLS.y
	var small_triangles := 2 * SMALL_CELLS.x * SMALL_CELLS.y
	_check(2 * large_triangles <= LINE_1B_TRIANGLE_CAP and 2 * large_triangles + small_triangles > LINE_1B_TRIANGLE_CAP, "B: the two large meshes fit the cap and the small one with them does not")
	_check(_estimate(small_triangles) <= margin and _estimate(large_triangles) > margin, "B: the small mesh fits the %d-byte margin and a large one does not" % margin)
	ProjectSettings.set_setting(BUDGET_SETTING, int(settled.get("rt_as_bytes", 0)) + margin)
	var base := await _frames(3)
	var base_instances := _cpu_instances(base)
	# Near and large, so they go first; the small one is far and small.
	_add_instance(world["root"], _grid_mesh(LARGE_CELLS, Vector2(3.0, 3.0), Color(0.5, 0.5, 0.2)), Vector3(-2.0, 1.0, 4.0))
	_add_instance(world["root"], _grid_mesh(LARGE_CELLS, Vector2(3.0, 3.0), Color(0.2, 0.5, 0.5)), Vector3(2.0, 1.0, 4.0))
	_add_instance(world["root"], _grid_mesh(SMALL_CELLS, Vector2(0.5, 0.5), Color(0.5, 0.2, 0.5)), Vector3(0.0, 0.0, -8.0))
	var info: Dictionary = {}
	var builds := 0
	var min_refusals := 1 << 30
	var max_instances := 0
	for frame in WATCH_FRAMES:
		info = await _frame()
		builds += int(info.get("rt_blas_build_count", 0))
		max_instances = maxi(max_instances, _cpu_instances(info))
		if frame >= 2:
			min_refusals = mini(min_refusals, int(info.get("rt_as_admission_refusals", 0)))
	_check(builds == 0, "B: today the small mesh never builds (%d BLAS builds)" % builds)
	_check(min_refusals >= 2, "B: today both large meshes are refused every frame (min refusals %d)" % min_refusals)
	_check(max_instances == base_instances, "B: today no new mesh enters the TLAS (%d instances, %d before)" % [max_instances, base_instances])
	await _free_world(world)
	return {"margin": margin, "builds": builds, "min_refusals": min_refusals, "base_instances": base_instances, "max_instances": max_instances}


## C: a budget of rt_as_bytes + R, R being a full part's estimate, set before the NextGeo instance is added. Its first
## part fits R, and a second part's estimate exceeds R minus the first part's bytes. Today one part is built and held
## out of the TLAS. Fixed (step 4): proxy_blas_parts stays 0.
func _case_c() -> Dictionary:
	var sheet := _nextgeo_sheet()
	if sheet == null:
		return {}
	var parts := sheet.get_virtual_geometry().get_rt_proxy_parts()
	var part_triangles := PackedInt32Array()
	for p in parts.size() / 4:
		part_triangles.append(parts[p * 4 + 3] / 3)
	var full := part_triangles.size() >= 3
	for triangles in part_triangles:
		full = full and triangles == PART_TRIANGLES
	_check(full, "C: the sheet's RT proxy has three or more full parts (%s)" % str(part_triangles))
	var world := _make_world()
	var settled := await _settle("C: before the NextGeo instance")
	var reserve := _estimate(PART_TRIANGLES)
	ProjectSettings.set_setting(BUDGET_SETTING, int(settled.get("rt_as_bytes", 0)) + reserve)
	var base := await _frames(3)
	var base_bytes := int(base.get("rt_as_bytes", 0))
	var base_instances := _cpu_instances(base)
	_add_instance(world["root"], sheet, Vector3(0.0, 0.5, 2.0), 3.0)
	var info: Dictionary = {}
	var max_parts := 0
	var held := 0
	var refused_frames := 0
	var max_instances := 0
	var max_bytes := 0
	var exceeded := false
	for frame in WATCH_FRAMES:
		info = await _frame()
		max_parts = maxi(max_parts, int(info.get("proxy_blas_parts", 0)))
		max_instances = maxi(max_instances, _cpu_instances(info))
		max_bytes = maxi(max_bytes, int(info.get("rt_as_bytes", 0)))
		exceeded = exceeded or bool(info.get("rt_as_memory_exceeded", true))
		if frame >= 8:
			held = int(info.get("rt_as_held_dirty_bytes", 0))
			refused_frames += 1 if int(info.get("rt_as_admission_refusals", 0)) >= 1 else 0
	_check(max_parts == 1, "C: today one proxy part is built and held (proxy_blas_parts %d)" % max_parts)
	_check(held > 0, "C: today the built part's bytes are held out of the TLAS (rt_as_held_dirty_bytes %d)" % held)
	_check(refused_frames == WATCH_FRAMES - 8, "C: today the other parts are refused every frame (%d of %d)" % [refused_frames, WATCH_FRAMES - 8])
	_check(max_bytes == base_bytes, "C: the held part is not in rt_as_bytes (%d, %d before)" % [max_bytes, base_bytes])
	_check(max_instances == base_instances, "C: the half-built mesh adds no TLAS instance (%d, %d before)" % [max_instances, base_instances])
	_check(not exceeded, "C: rt_as_memory_exceeded stays false")
	await _free_world(world)
	return {"part_triangles": Array(part_triangles), "reserve": reserve, "max_parts": max_parts, "held": held, "refused_frames": refused_frames, "base_bytes": base_bytes, "max_bytes": max_bytes}


## D: rt_as_bytes with and without the particles. Today the GPU GI source loop never stamps their mesh, so the
## difference is 0 although their BLAS exists. Fixed (step 5): the difference is their mesh's BLAS bytes.
func _case_d() -> Dictionary:
	var world := _make_world()
	var with_particles := await _settle("D: with the particles")
	var counters := RenderingServer.nextgi_get_counters()
	var gpu_written := int(counters.get("rt_gpu_written_instances", 0))
	var particles: GPUParticles3D = world["particles"]
	particles.queue_free()
	world["particles"] = null
	var without_particles := await _settle("D: without the particles")
	var difference := int(with_particles.get("rt_as_bytes", 0)) - int(without_particles.get("rt_as_bytes", 0))
	var blas_difference := int(with_particles.get("blas_bytes_uncompacted", 0)) - int(without_particles.get("blas_bytes_uncompacted", 0))
	_check(gpu_written > 0, "D: the particles are in the TLAS (%d GPU-written instances)" % gpu_written)
	_check(blas_difference > 0, "D: the particles' draw-pass mesh has a BLAS (%d bytes)" % blas_difference)
	_check(difference == 0, "D: today rt_as_bytes leaves the particles' BLAS out (difference %d)" % difference)
	await _free_world(world)
	return {"gpu_written": gpu_written, "difference": difference, "blas_difference": blas_difference}


## E: the E instance hidden for longer than ABSENT_FRAMES, the budget set a byte below rt_as_bytes (which evicts it),
## then the default budget restored and the instance shown again. Today the evicted mesh is clean, so nothing rebuilds
## it and it stays out of the TLAS. Fixed (step 5): back in the TLAS.
func _case_e() -> Dictionary:
	var world := _make_world()
	var settled := await _settle("E: before hiding")
	var base_instances := _cpu_instances(settled)
	var e_instance: MeshInstance3D = world["e_instance"]
	e_instance.visible = false
	var hidden := await _frames(ABSENT_FRAMES + 10)
	var hidden_bytes := int(hidden.get("rt_as_bytes", 0))
	ProjectSettings.set_setting(BUDGET_SETTING, hidden_bytes - 1)
	# A skipped gather clears ambient light for one frame even when the HWRT
	# tier and the visible instance count stay unchanged. Check every draw
	# across the budget change, including the draw that retires the BLAS.
	var evicted := hidden
	var gather_before := int(hidden.get("gather_diffuse_dispatches", -1))
	for i in 3:
		evicted = await _frame()
		var gather := int(evicted.get("gather_diffuse_dispatches", -1))
		_check(gather_before >= 0 and gather == gather_before + i + 1, "E: lighting interrupted at eviction frame %d (%d gathers since budget change)" % [i, gather - gather_before])
	var evicted_bytes := int(evicted.get("rt_as_bytes", 0))
	_check(evicted_bytes < hidden_bytes, "E: the absent mesh is evicted (rt_as_bytes %d, %d before)" % [evicted_bytes, hidden_bytes])
	_check(not bool(evicted.get("rt_as_memory_exceeded", true)), "E: the eviction brings rt_as_bytes under the budget")
	ProjectSettings.set_setting(BUDGET_SETTING, 0)
	e_instance.visible = true
	var info: Dictionary = {}
	var builds := 0
	var max_instances := 0
	for _i in WATCH_FRAMES:
		info = await _frame()
		builds += int(info.get("rt_blas_build_count", 0))
		max_instances = maxi(max_instances, _cpu_instances(info))
	_check(builds == 0, "E: today nothing rebuilds the evicted mesh (%d BLAS builds)" % builds)
	_check(max_instances == base_instances - 1, "E: today the shown mesh stays out of the TLAS (%d instances, %d before hiding)" % [max_instances, base_instances])
	await _free_world(world)
	return {"base_instances": base_instances, "hidden_bytes": hidden_bytes, "evicted_bytes": evicted_bytes, "builds": builds, "max_instances": max_instances}

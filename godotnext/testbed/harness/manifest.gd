extends RefCounted

## Manifest schema, percentile math, and timing-file writers.
## Static on purpose so tests can load it without a window or a GPU.

const SCHEMA := 1

# Keep in sync with godotnext_metrics/timing_summary.py.
# Each entry is [line_key, line_name, exact_columns, detail_prefixes].
# Sub-stamps emitted under --profile-detail keep their slot prefix so they roll up
# into the same §2.1 line as the unsplit slot stamp without double counting (#310).
const TIMING_LINES: Array = [
	["1a", "AS updates", ["nextgi_as_updates_ms", "as_updates_ms", "tlas_rebuild_ms", "skinned_refit_ms"], ["nextgi_as_updates_"]],
	["1b", "AS builds", ["nextgi_as_builds_ms", "as_builds_ms", "blas_build_ms", "compaction_copies_ms", "compaction_copy_ms", "line_1b_ms", "as_updates_amortized_ms", "1b_ms"], ["nextgi_as_builds_"]],
	["2a", "SRC capture", ["nextgi_src_capture_ms", "src_capture_ms"], ["nextgi_src_capture_"]],
	["2b", "SRC relight", ["nextgi_src_relight_ms", "src_relight_ms"], ["nextgi_src_relight_"]],
	["3", "WRC update", ["nextgi_wrc_ms", "nextgi_wrc_update_ms", "wrc_update_ms", "translucency_volume_ms"], ["nextgi_wrc_update_"]],
	["4", "Screen traces", ["nextgi_screen_traces_ms", "screen_traces_ms"], ["nextgi_screen_traces_"]],
	["5", "HWRT diffuse gather", ["nextgi_diffuse_gather_ms", "hwrt_diffuse_gather_ms"], ["nextgi_diffuse_gather_"]],
	["7", "Gather integration", ["nextgi_gather_integration_ms", "nextgi_integration_ms", "gather_integration_ms"], ["nextgi_integration_"]],
]
const DIFFUSE_LINE_KEYS: Array[String] = ["1a", "2a", "2b", "3", "4", "5", "7"]
const COUNTER_FIELDS: Array = [
	["relight_texels", ["relight_texels", "src_relight_texels"]],
	["shadow_rays", ["shadow_rays", "shadow_rays_traced"]],
	["q18", ["q18", "rt_coverage"]],
	["tlas_fill_ms", ["tlas_fill_ms"]],
	["capture_cpu_ms", ["capture_cpu_ms"]],
]
# Optional detail-profile counters (#310): included in summary.json["counters"] when
# present on rows and written per measured frame to counters.csv.
const DETAIL_COUNTER_FIELDS: Array = [
	["vsm_pages_allocated", ["vsm_pages_allocated"]],
	["vsm_pages_requested", ["vsm_pages_requested"]],
	["vsm_pages_rerendered", ["vsm_pages_rerendered"]],
	["vsm_pages_overflow", ["vsm_pages_overflow"]],
	["wrc_vis_rays", ["wrc_vis_rays"]],
	["src_coarse_vis_rays", ["src_coarse_vis_rays"]],
	["src_relight_sep_rays", ["src_relight_sep_rays"]],
	["src_relight_wall_rays", ["src_relight_wall_rays"]],
]
const VSM_QUALITY_NAMES: Array[String] = ["Low", "Medium", "High", "Epic"]

const DLSS_FIELDS: Array = [
	"dll_path",
	"dll_version",
	"dll_sha256",
	"dll_sha_matches_manifest",
	"preset",
	"allow_ota_updates",
	"nvidia_driver",
	"override_checklist",
	"ngx_log",
]


## The res:// path of the per-scene override next to a scene (#240).
## The runners copy that file to res://override.cfg for one launch.
## Keep in sync with runners/scene_override.sh.
static func override_source_for_scene(scene: String) -> String:
	if not scene.begins_with("res://"):
		return ""
	return scene.get_base_dir().path_join("override.cfg")


static func percentile(values: PackedFloat64Array, percent: float) -> float:
	# Linear interpolation, numpy-style. Rank is (percent/100) * (n-1).
	var count := values.size()
	if count <= 0:
		return 0.0
	if count == 1:
		return float(values[0])
	var ordered := values.duplicate()
	ordered.sort()
	var rank := (percent / 100.0) * float(count - 1)
	var low := int(floor(rank))
	var high := int(ceil(rank))
	if low < 0:
		low = 0
	if high > count - 1:
		high = count - 1
	if low == high:
		return float(ordered[low])
	var fraction := rank - float(low)
	return float(ordered[low]) * (1.0 - fraction) + float(ordered[high]) * fraction


static func sanitize_pass_name(raw: String) -> String:
	var lower := raw.to_lower()
	var out := ""
	var pending_break := false
	for index in lower.length():
		var code := lower.unicode_at(index)
		var is_letter := code >= 97 and code <= 122
		var is_digit := code >= 48 and code <= 57
		if is_letter or is_digit:
			if pending_break and not out.is_empty():
				out += "_"
			pending_break = false
			out += char(code)
		else:
			pending_break = true
	if out.is_empty():
		return "pass"
	return out


static func columns_for_passes(names: PackedStringArray) -> PackedStringArray:
	# End-marker stamps ("< ...") name the span after a block "after_<name>_ms" so no
	# prefix group absorbs them; repeated pass names map to the same column and sum
	# within a frame (#310).
	var columns := PackedStringArray()
	for raw in names:
		var text := String(raw)
		var base := sanitize_pass_name(text)
		if text.strip_edges().begins_with("<"):
			columns.append("after_" + base + "_ms")
		else:
			columns.append(base + "_ms")
	return columns


static func column_stats(values: PackedFloat64Array) -> Dictionary:
	return {
		"p50": percentile(values, 50.0),
		"p95": percentile(values, 95.0),
		"p99": percentile(values, 99.0),
		"n": values.size(),
	}


static func summarize(rows: Array, warmup: int, host: String = "", adapter: String = "", counters_present: bool = false) -> Dictionary:
	var wall := PackedFloat64Array()
	var render_cpu := PackedFloat64Array()
	var order: Array = []
	var series := {}
	for row in rows:
		wall.append(float(row["wall_ms"]))
		if row.has("render_thread_cpu_ms") and _is_number(row["render_thread_cpu_ms"]):
			render_cpu.append(float(row["render_thread_cpu_ms"]))
		var row_totals := {}
		var row_order: Array = []
		for sample in row["passes"]:
			var column := String(sample["column"])
			if not row_totals.has(column):
				row_totals[column] = 0.0
				row_order.append(column)
			row_totals[column] = float(row_totals[column]) + float(sample["ms"])
		for column in row_order:
			if not series.has(column):
				series[column] = PackedFloat64Array()
				order.append(column)
			series[column].append(float(row_totals[column]))
	var columns := {"wall_ms": column_stats(wall)}
	if not render_cpu.is_empty():
		columns["render_thread_cpu_ms"] = column_stats(render_cpu)
	for column in order:
		columns[column] = column_stats(series[column])
	var summary := {
		"schema": SCHEMA,
		"frames": rows.size(),
		"warmup": warmup,
		"columns": columns,
	}
	var extra := timing_fields(rows, host, adapter, counters_present)
	for key in extra:
		summary[key] = extra[key]
	return summary


## Extra summary.json fields (#33). Column stats above are unchanged.
## Repeated passes of one column within a row are summed (#310).
static func timing_fields(rows: Array, host: String = "", adapter: String = "", counters_present: bool = false) -> Dictionary:
	var steady: Array[int] = []
	var tagged: Array[int] = []
	var parsed: Array = []
	for index in rows.size():
		var row: Dictionary = rows[index]
		var columns := _timing_columns(row)
		var sums := _timing_line_sums(columns)
		var is_tagged := _timing_is_line_1b(columns, _timing_counters(row))
		parsed.append({"columns": columns, "sums": sums})
		if is_tagged:
			tagged.append(index)
		else:
			steady.append(index)
	var lines := {}
	for spec_value in TIMING_LINES:
		var spec: Array = spec_value
		var key := String(spec[0])
		var samples := PackedFloat64Array()
		var source: Array[int] = tagged if key == "1b" else steady
		for index in source:
			var sums: Dictionary = parsed[index]["sums"]
			samples.append(float(sums[key]))
		var stats: Dictionary = column_stats(samples)
		lines[key] = {
			"name": String(spec[1]),
			"p50": stats["p50"],
			"p95": stats["p95"],
			"p99": stats["p99"],
			"n": stats["n"],
		}
	var diffuse := PackedFloat64Array()
	for index in steady:
		var sums: Dictionary = parsed[index]["sums"]
		var total := 0.0
		for key in DIFFUSE_LINE_KEYS:
			total += float(sums[key])
		diffuse.append(total)
	var diffuse_stats: Dictionary = column_stats(diffuse)
	var gpu := PackedFloat64Array()
	for index in tagged:
		var columns: Dictionary = parsed[index]["columns"]
		var total := 0.0
		for column in columns:
			total += float(columns[column])
		gpu.append(total)
	var gpu_stats: Dictionary = column_stats(gpu)
	var budget := _timing_device_budget(host, adapter)
	var p99 := float(gpu_stats["p99"])
	var limit = budget["limit_ms"]
	var within = null
	if limit != null:
		within = p99 <= float(limit) + 1e-9
	return {
		"lines": lines,
		"diffuse_path": {
			"name": "diffuse path",
			"columns": DIFFUSE_LINE_KEYS.duplicate(),
			"p50": diffuse_stats["p50"],
			"p95": diffuse_stats["p95"],
			"p99": diffuse_stats["p99"],
			"n": diffuse_stats["n"],
		},
		"line_1b_frames": {
			"count": tagged.size(),
			"frames": tagged,
			"p99": p99,
			"high_total_ms": budget["high_total_ms"],
			"line_1b_budget_ms": budget["line_1b_budget_ms"],
			"limit_ms": limit,
			"device": budget["device"],
			"within_limit": within,
		},
		"counters": _timing_counter_block(rows, counters_present),
	}


static func _timing_columns(row: Dictionary) -> Dictionary:
	var found := {}
	for sample in row.get("passes", []):
		if typeof(sample) != TYPE_DICTIONARY:
			continue
		var column = sample.get("column", null)
		if typeof(column) != TYPE_STRING:
			continue
		var ms = sample.get("ms", 0.0)
		if not _is_number(ms):
			continue
		var key := String(column)
		found[key] = float(found.get(key, 0.0)) + float(ms)
	return found


static func _timing_column_matches_line(column: String, exact: Array, prefixes: Array) -> bool:
	if exact.has(column):
		return true
	if not column.ends_with("_ms"):
		return false
	for prefix_value in prefixes:
		if column.begins_with(String(prefix_value)):
			return true
	return false


static func _timing_line_sums(columns: Dictionary) -> Dictionary:
	var sums := {}
	for spec_value in TIMING_LINES:
		var spec: Array = spec_value
		var exact: Array = spec[2]
		var prefixes: Array = spec[3]
		var total := 0.0
		for column_key in columns:
			var key := String(column_key)
			if _timing_column_matches_line(key, exact, prefixes):
				total += float(columns[key])
		sums[String(spec[0])] = total
	return sums


static func _timing_counters(row: Dictionary) -> Dictionary:
	var counters = row.get("counters", {})
	if typeof(counters) != TYPE_DICTIONARY:
		return {}
	return counters


static func _timing_counter_number(counters: Dictionary, keys: Array) -> float:
	for key in keys:
		if not counters.has(key):
			continue
		var value = counters[key]
		if _is_number(value):
			return float(value)
	return 0.0


static func _timing_has_counter_number(counters: Dictionary, keys: Array) -> bool:
	for key in keys:
		if counters.has(key) and _is_number(counters[key]):
			return true
	return false


static func _timing_is_line_1b(columns: Dictionary, counters: Dictionary) -> bool:
	var has_blas := _timing_has_counter_number(counters, ["blas_builds", "blas_build_count"])
	var has_copies := _timing_has_counter_number(counters, ["compaction_copies", "compaction_copy_count"])
	if has_blas or has_copies:
		if _timing_counter_number(counters, ["blas_builds", "blas_build_count"]) > 0.0:
			return true
		if _timing_counter_number(counters, ["compaction_copies", "compaction_copy_count"]) > 0.0:
			return true
		return false
	return float(_timing_line_sums(columns)["1b"]) > 0.0


static func _timing_device_budget(host: String, adapter: String) -> Dictionary:
	var text := host + " " + adapter
	if text.contains("5090"):
		return {"device": "RTX 5090", "high_total_ms": null, "line_1b_budget_ms": null, "limit_ms": null}
	if text.contains("4080"):
		return {"device": "RTX 4080 SUPER", "high_total_ms": 1.6, "line_1b_budget_ms": 0.1, "limit_ms": 1.7}
	if text.contains("M5 Max"):
		return {"device": "Apple M5 Max", "high_total_ms": 4.0, "line_1b_budget_ms": 0.25, "limit_ms": 4.25}
	return {"device": "", "high_total_ms": null, "line_1b_budget_ms": null, "limit_ms": null}


static func _timing_counter_block(rows: Array, counters_present: bool) -> Dictionary:
	var present := counters_present
	if not present:
		for row_value in rows:
			var row: Dictionary = row_value
			var counters := _timing_counters(row)
			if not counters.is_empty():
				present = true
				break
	var block := {"source": "nextgi_get_counters" if present else "absent"}
	for field_value in COUNTER_FIELDS:
		var field: Array = field_value
		var name := String(field[0])
		if not present:
			block[name] = null
			continue
		var samples := PackedFloat64Array()
		for row_value in rows:
			var row: Dictionary = row_value
			samples.append(_timing_counter_number(_timing_counters(row), field[1]))
		var stats: Dictionary = column_stats(samples)
		block[name] = {
			"p50": stats["p50"],
			"p95": stats["p95"],
			"p99": stats["p99"],
			"n": stats["n"],
		}
	# Detail counters (#310): include when present on any row so default runs keep their exact keys.
	for field_value in DETAIL_COUNTER_FIELDS:
		var field: Array = field_value
		var name := String(field[0])
		var aliases: Array = field[1]
		var any_present := false
		for row_value in rows:
			if _timing_has_counter_number(_timing_counters(row_value), aliases):
				any_present = true
				break
		if not any_present:
			continue
		var samples := PackedFloat64Array()
		for row_value in rows:
			samples.append(_timing_counter_number(_timing_counters(row_value), aliases))
		var stats: Dictionary = column_stats(samples)
		block[name] = {
			"p50": stats["p50"],
			"p95": stats["p95"],
			"p99": stats["p99"],
			"n": stats["n"],
		}
	return block


static func render_counters_csv(rows: Array) -> String:
	var header := PackedStringArray(["frame"])
	for field_value in DETAIL_COUNTER_FIELDS:
		header.append(String((field_value as Array)[0]))
	var lines: Array = [",".join(header)]
	for index in rows.size():
		var counters := _timing_counters(rows[index])
		var cells: Array = [str(index)]
		for field_value in DETAIL_COUNTER_FIELDS:
			var aliases: Array = (field_value as Array)[1]
			if _timing_has_counter_number(counters, aliases):
				cells.append(str(int(round(_timing_counter_number(counters, aliases)))))
			else:
				cells.append("0")
		lines.append(",".join(cells))
	return "\n".join(lines) + "\n"


## VSM quality and effective SMRT rays/steps record (#310), matching virtual_shadow_map_storage.h.
static func vsm_settings_record(quality: int, rays_dir_setting: int, rays_local_setting: int, steps_setting: int, smrt_off: bool = false) -> Dictionary:
	var q := clampi(quality, 0, VSM_QUALITY_NAMES.size() - 1)
	var preset_rays := 2 if q == 0 else (4 if q <= 2 else 8)
	var preset_steps := 4 if q <= 1 else 6
	var eff_dir := preset_rays if rays_dir_setting < 0 else mini(rays_dir_setting, 32)
	var eff_local := preset_rays if rays_local_setting < 0 else mini(rays_local_setting, 32)
	var eff_steps := maxi(preset_steps if steps_setting < 0 else mini(steps_setting, 16), 1)
	return {
		"quality": q,
		"quality_name": VSM_QUALITY_NAMES[q],
		"smrt_rays_directional_setting": rays_dir_setting,
		"smrt_rays_local_setting": rays_local_setting,
		"smrt_steps_setting": steps_setting,
		"smrt_rays_directional": eff_dir,
		"smrt_rays_local": eff_local,
		"smrt_steps": eff_steps,
		"smrt_off": smrt_off,
	}


static func csv_header(rows: Array) -> PackedStringArray:
	var header := PackedStringArray(["frame", "wall_ms"])
	var seen := {"frame": true, "wall_ms": true}
	var has_render_cpu := false
	for row in rows:
		if row.has("render_thread_cpu_ms") and _is_number(row["render_thread_cpu_ms"]):
			has_render_cpu = true
			break
	if has_render_cpu:
		header.append("render_thread_cpu_ms")
		seen["render_thread_cpu_ms"] = true
	for row in rows:
		for sample in row["passes"]:
			var column := String(sample["column"])
			if not seen.has(column):
				seen[column] = true
				header.append(column)
	return header


static func render_csv(rows: Array) -> String:
	var header := csv_header(rows)
	var lines: Array = [",".join(header)]
	for index in rows.size():
		var row: Dictionary = rows[index]
		var by_column := {}
		for sample in row["passes"]:
			var column_key := String(sample["column"])
			by_column[column_key] = float(by_column.get(column_key, 0.0)) + float(sample["ms"])
		var cells: Array = []
		for column in header:
			if column == "frame":
				cells.append(str(index))
			elif column == "wall_ms":
				cells.append("%.6f" % float(row["wall_ms"]))
			elif column == "render_thread_cpu_ms":
				if row.has("render_thread_cpu_ms") and _is_number(row["render_thread_cpu_ms"]):
					cells.append("%.6f" % float(row["render_thread_cpu_ms"]))
				else:
					cells.append("")
			elif by_column.has(column):
				cells.append("%.6f" % float(by_column[column]))
			else:
				cells.append("")
		lines.append(",".join(cells))
	return "\n".join(lines) + "\n"


static func validate(data: Dictionary) -> PackedStringArray:
	var errors := PackedStringArray()
	_require_keys(data, [
		"schema",
		"host",
		"adapter",
		"commit",
		"command_line",
		"seed",
		"mode",
		"scene",
		"camera",
		"frames",
		"warmup",
		"capture_frames",
		"runner",
		"scaling_3d_mode",
		"scaling_3d_scale",
		"output_size",
	], "", errors)
	if not _is_number(data.get("schema", null)) or int(data.get("schema", -1)) != SCHEMA:
		errors.append("schema must be 1")
	var mode := String(data.get("mode", ""))
	if mode != "capture" and mode != "timing":
		errors.append("mode must be capture or timing")
	if not _is_string(data.get("host", null)):
		errors.append("host must be a string")
	if not _is_string(data.get("commit", null)):
		errors.append("commit must be a string")
	if not _is_string(data.get("scene", null)) or String(data.get("scene", "")).is_empty():
		errors.append("scene must be a non-empty string")
	if not _is_string(data.get("camera", null)):
		errors.append("camera must be a string")
	if not _is_number(data.get("seed", null)):
		errors.append("seed must be a number")
	if not _is_number(data.get("frames", null)) or int(data.get("frames", 0)) < 1:
		errors.append("frames must be a positive number")
	if not _is_number(data.get("warmup", null)) or int(data.get("warmup", -1)) < 0:
		errors.append("warmup must be a non-negative number")
	if not _is_number(data.get("scaling_3d_mode", null)):
		errors.append("scaling_3d_mode must be a number")
	if not _is_number(data.get("scaling_3d_scale", null)):
		errors.append("scaling_3d_scale must be a number")
	_validate_output_size(data.get("output_size", null), errors)
	_validate_capture_frames(data.get("capture_frames", null), errors)
	_validate_adapter(data.get("adapter", null), errors)
	_validate_command_line(data.get("command_line", null), errors)
	_validate_runner(data.get("runner", null), errors)
	if data.has("dlss"):
		_validate_dlss(data["dlss"], errors)
	if data.has("override"):
		_validate_override(data["override"], errors)
	return errors


static func _validate_output_size(value, errors: PackedStringArray) -> void:
	if typeof(value) != TYPE_ARRAY or value.size() != 2:
		errors.append("output_size must be [width, height]")
		return
	if not _is_number(value[0]) or not _is_number(value[1]):
		errors.append("output_size values must be numbers")


static func _validate_capture_frames(value, errors: PackedStringArray) -> void:
	if typeof(value) != TYPE_ARRAY:
		errors.append("capture_frames must be an array")
		return
	for frame in value:
		if not _is_number(frame) or int(frame) < 0:
			errors.append("capture_frames values must be non-negative numbers")
			return


static func _validate_adapter(value, errors: PackedStringArray) -> void:
	if typeof(value) != TYPE_DICTIONARY:
		errors.append("adapter must be an object")
		return
	_require_keys(value, ["name", "api_version"], "adapter", errors)
	if value.has("name") and not _is_string(value["name"]):
		errors.append("adapter.name must be a string")
	if value.has("api_version") and not _is_string(value["api_version"]):
		errors.append("adapter.api_version must be a string")


static func _validate_command_line(value, errors: PackedStringArray) -> void:
	if typeof(value) != TYPE_DICTIONARY:
		errors.append("command_line must be an object")
		return
	_require_keys(value, ["engine", "user"], "command_line", errors)
	if value.has("engine") and typeof(value["engine"]) != TYPE_ARRAY:
		errors.append("command_line.engine must be an array")
	if value.has("user") and typeof(value["user"]) != TYPE_ARRAY:
		errors.append("command_line.user must be an array")


static func _validate_runner(value, errors: PackedStringArray) -> void:
	if typeof(value) != TYPE_DICTIONARY:
		errors.append("runner must be an object")
		return
	_require_keys(value, ["clock", "power"], "runner", errors)
	var clock = value.get("clock", null)
	if typeof(clock) != TYPE_DICTIONARY:
		errors.append("runner.clock must be an object")
	else:
		_require_keys(clock, ["locked", "detail"], "runner.clock", errors)
		if clock.has("locked") and typeof(clock["locked"]) != TYPE_BOOL:
			errors.append("runner.clock.locked must be a bool")
		if clock.has("detail") and not _is_string(clock["detail"]):
			errors.append("runner.clock.detail must be a string")
	var power = value.get("power", null)
	if typeof(power) != TYPE_DICTIONARY:
		errors.append("runner.power must be an object")
		return
	_require_keys(power, ["on_ac", "powermode", "powermode_name", "thermal", "before", "after"], "runner.power", errors)
	if power.has("on_ac") and typeof(power["on_ac"]) != TYPE_BOOL:
		errors.append("runner.power.on_ac must be a bool")
	if power.has("powermode") and not _is_number(power["powermode"]):
		errors.append("runner.power.powermode must be a number")
	if power.has("powermode_name") and not _is_string(power["powermode_name"]):
		errors.append("runner.power.powermode_name must be a string")
	if power.has("thermal") and not _is_string(power["thermal"]):
		errors.append("runner.power.thermal must be a string")
	if power.has("before") and typeof(power["before"]) != TYPE_DICTIONARY:
		errors.append("runner.power.before must be an object")
	if power.has("after") and typeof(power["after"]) != TYPE_DICTIONARY:
		errors.append("runner.power.after must be an object")


## Per-scene override record (#240). Optional like dlss: a manifest
## without it is valid, a partial record is not.
static func _validate_override(value, errors: PackedStringArray) -> void:
	if typeof(value) != TYPE_DICTIONARY:
		errors.append("override must be an object when present")
		return
	_require_keys(value, ["applied", "source", "sha256"], "override", errors)
	if value.has("applied") and typeof(value["applied"]) != TYPE_BOOL:
		errors.append("override.applied must be a bool")
	if value.has("source") and not _is_string(value["source"]):
		errors.append("override.source must be a string")
	if value.has("sha256") and not _is_string(value["sha256"]):
		errors.append("override.sha256 must be a string")
	if value.get("applied", false) == true:
		if String(value.get("source", "")).is_empty():
			errors.append("override.source must name the applied file")
		if String(value.get("sha256", "")).length() != 64:
			errors.append("override.sha256 must be a SHA-256 hex digest")
	elif value.has("source") and value.has("sha256"):
		if not String(value["source"]).is_empty() or not String(value["sha256"]).is_empty():
			errors.append("unused override must leave source and sha256 empty")


static func _validate_dlss(value, errors: PackedStringArray) -> void:
	if typeof(value) != TYPE_DICTIONARY:
		errors.append("dlss must be an object when present")
		return
	for field in DLSS_FIELDS:
		if not value.has(field):
			errors.append("dlss missing %s" % field)
	if value.has("dll_path") and not _is_string(value["dll_path"]):
		errors.append("dlss.dll_path must be a string")
	if value.has("dll_version") and not _is_string(value["dll_version"]):
		errors.append("dlss.dll_version must be a string")
	if value.has("dll_sha256") and not _is_string(value["dll_sha256"]):
		errors.append("dlss.dll_sha256 must be a string")
	if value.has("dll_sha_matches_manifest") and typeof(value["dll_sha_matches_manifest"]) != TYPE_BOOL:
		errors.append("dlss.dll_sha_matches_manifest must be a bool")
	if value.has("preset") and not _is_string(value["preset"]):
		errors.append("dlss.preset must be a string")
	if value.has("allow_ota_updates") and typeof(value["allow_ota_updates"]) != TYPE_BOOL:
		errors.append("dlss.allow_ota_updates must be a bool")
	if value.has("nvidia_driver") and not _is_string(value["nvidia_driver"]):
		errors.append("dlss.nvidia_driver must be a string")
	if value.has("ngx_log") and not _is_string(value["ngx_log"]):
		errors.append("dlss.ngx_log must be a string")
	var checklist = value.get("override_checklist", null)
	if typeof(checklist) != TYPE_DICTIONARY:
		errors.append("dlss.override_checklist must be an object")
		return
	if not checklist.has("screenshot") or not checklist.has("state"):
		errors.append("dlss.override_checklist needs screenshot and state")
		return
	if not _is_string(checklist["screenshot"]) or not _is_string(checklist["state"]):
		errors.append("dlss.override_checklist screenshot and state must be strings")


static func _require_keys(data: Dictionary, keys: Array, prefix: String, errors: PackedStringArray) -> void:
	for key in keys:
		if data.has(key):
			continue
		if prefix.is_empty():
			errors.append("missing %s" % key)
		else:
			errors.append("missing %s.%s" % [prefix, key])


static func _is_number(value) -> bool:
	var kind := typeof(value)
	return kind == TYPE_INT or kind == TYPE_FLOAT


static func _is_string(value) -> bool:
	return typeof(value) == TYPE_STRING

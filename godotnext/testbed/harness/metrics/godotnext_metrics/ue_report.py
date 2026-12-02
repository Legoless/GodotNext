"""Report for one interleaved GodotNext/UE set (#229, plan §23.3 and §23.4).

    python3 -m godotnext_metrics.ue_report --compare <dir> [--out <dir>] [--judge]

``<dir>`` is what ``harness/runners/ue_compare.ps1`` wrote: ``plan.json``
(``python3 -m godotnext_metrics.ue_compare plan``), ``results.json`` (each
job's exit code) and ``runs/<job>/``. A GodotNext run holds the harness's
``timing.csv`` and ``manifest.json``. A UE run holds the runner's
``runner_job.json``, ``ue_profile.csv`` (the one CSV profile the editor wrote
for that launch, found by its ``godotnextrun`` metadata token) and ``ue.log``.

Every UE fact the report checks comes from what the run left, not from the
command line: the GPU, the RHI, the feature level, the resolution, VSync and
the build from the capture's metadata; the console variables from their echo
in the log; the run mode from the executable the runner launched and the
capture's command line; the clean exit from the runner's record, which must
also show the launch ran DPI-aware (the runner's per-launch
``__COMPAT_LAYER``, lead decision 2026-11-16); the features a set relies on
from the config's ``window_active_columns``, which must hold values in the
window (such as Lumen in the lights and shadows sets). A GodotNext run that the config
expects to run NextGI must record the forced NextGI with the configured tier
and quality in its manifest, and a line on a NextGI column group must find
those columns with values in ``timing.csv``.

UE's internal resolution comes from the GPU profiler: no column or metadata
key of a game-mode capture records the size UE renders at before it upscales
(#232), so a set that upscales runs ``ProfileGPU`` once at start-up and the
report reads the rendering and display resolutions of the TSR draw event from
the log (``ue_csv.read_log_upscale_sizes``). A logged size that is not the
GodotNext runs' internal size (the output times their ``scaling_3d_scale``,
within 1 pixel per axis for rounding) and the set's output size refuses the set. A set whose GodotNext runs record a
``scaling_3d_scale`` other than 1.0 and whose UE runs logged no such event is
noted in a dry run and refused when judged.

Without ``--judge`` the report is a build-time dry run: numbers and ratios,
no verdict, not a measurement (§22). Fewer than 5 runs per engine are allowed
then. ``--judge`` is for PQ: it needs 5 runs per engine, every column named,
the lead's sign-off reference, timing jobs with the warm-up launches, a pinned
UE build and a GodotNext release export (§23.4).

The UE captures stay in the private UE comparison storage on the RTX 4080
SUPER machine, so the report runs there; ``--out`` defaults to nothing (JSON on
stdout). Gate reports under ``docs/godotnext/gates/`` are written in PQ, from
judged reports, as data.

Exit 0 when a report was produced, 2 when the set is refused or an input is
missing. Both print JSON.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from collections.abc import Sequence
from pathlib import Path
from typing import cast

from godotnext_metrics.jsonutil import as_dict, as_int, as_list
from godotnext_metrics.result import json_ready
from godotnext_metrics.timing_metrics import read_timing_csv
from godotnext_metrics.ue_bar import (
    DRY_RUN_NOTE,
    LINUX_REASON,
    MAX_MISSING_SHARE,
    UE_BAR,
    ComparisonError,
    LineSpec,
    RunRecord,
    bar_passes,
    bar_ratio,
    check_set,
    evaluate_line,
    run_statistic,
)
from godotnext_metrics.ue_compare import UE_EDITOR_EXE, UE_EDITOR_EXES, ComparisonConfig, parse_config
from godotnext_metrics.ue_csv import (
    CsvProfile,
    CsvProfileError,
    group_ms,
    read_csv_profile,
    read_log_cvars,
    read_log_upscale_sizes,
    window_activity,
)

UE_PROFILE = "ue_profile.csv"
UE_LOG = "ue.log"
SCHEMA = 1
RUN_MODE_NOTE = (
    "UE ran the comparison project in the installed editor in game mode (plan v3.9.3). The editor's"
    " overhead and uncooked content favor GodotNext, most on the render-thread lines (GM-5, GN-13)."
)
# The capture metadata keys the report reads (lower-case, as the profiler writes them).
_META_TOKEN = "godotnextrun"
# No capture column or metadata key records UE's internal resolution (#232); the TSR draw event of a
# ProfileGPU dump in the log does.
INTERNAL_SIZE_UNVERIFIED = (
    "the GodotNext runs render at scaling_3d_scale {scale:g} of the output, and UE run(s) {runs} logged no"
    " TemporalSuperResolution draw event with its rendering and display resolutions (ProfileGPU in the set's"
    " exec_cmds), so the report cannot show that both engines upscaled from the same internal size"
)
# The runner makes every UE launch DPI-aware in its own environment (lead decision 2026-11-16).
UE_DPI_LAYER = "HighDpiAware"


def build_report(compare_dir: Path, *, judge: bool) -> dict[str, object]:
    plan = _json(compare_dir / "plan.json")
    config = parse_config(plan.get("config"))
    if judge and not config.sign_off:
        raise ComparisonError("--judge needs the lead's sign-off reference in the comparison config (§23.4)")
    results = _results(_json_any(compare_dir / "results.json"))
    jobs = [as_dict(item) for item in as_list(plan.get("jobs"))]
    records: list[RunRecord] = []
    godotnext_runs: list[Path] = []
    ue_runs: list[tuple[Path, CsvProfile]] = []
    platforms: set[str] = set()
    notes: list[str] = []
    ue_runs_facts: list[dict[str, object]] = []
    godotnext_facts: list[dict[str, object]] = []
    scales: set[float] = set()
    for job in jobs:
        name = str(job.get("name"))
        if name not in results:
            raise ComparisonError(f"run {name} has no result; the set did not finish")
        exit_code = as_int(results[name].get("exit_code"))
        engine = str(job.get("engine"))
        role = str(job.get("role"))
        index = as_int(job.get("index"))
        run_dir = compare_dir / "runs" / name
        if exit_code != 0 or role != "timing":
            records.append(RunRecord(engine, role, index, exit_code, None, False))
            continue
        if engine == "godotnext":
            manifest = _json(run_dir / "manifest.json")
            platforms.add(_platform(manifest))
            scales.add(_scaling_scale(manifest, name))
            godotnext_facts.append(_check_godotnext_run(config, manifest, name, judge=judge, notes=notes))
            records.append(_godotnext_record(manifest, index))
            godotnext_runs.append(run_dir)
        elif engine == "ue":
            profile = read_csv_profile(run_dir / UE_PROFILE)
            needed = config.ue.warmup_frames + config.frames
            if profile.frames < needed:
                raise ComparisonError(
                    f"run {name}: the UE capture has {profile.frames} frames; the window needs {needed}"
                )
            runner = _json(run_dir / "runner_job.json")
            log = run_dir / UE_LOG
            log_text = log.read_text(encoding="utf-8", errors="replace") if log.is_file() else ""
            facts = _check_ue_run(config, name, runner, profile, log_text, judge=judge, notes=notes)
            ue_runs_facts.append(facts)
            records.append(_ue_record(runner, profile.metadata, facts, index))
            ue_runs.append((run_dir, profile))
        else:
            raise ComparisonError(f"run {name}: unknown engine {engine!r}")
    facts = check_set(
        records,
        judge=judge,
        ue_run_mode=config.ue.run_mode,
        ue_build_version=config.ue.build_version,
        job_kind=str(plan.get("job_kind") or "timing"),
    )
    if len(platforms) != 1:
        raise ComparisonError(f"the GodotNext runs ran on different platforms: {sorted(platforms)}")
    platform = next(iter(platforms))
    if len(scales) != 1:
        raise ComparisonError(f"the GodotNext runs differ in scaling_3d_scale: {sorted(scales)}")
    scale = next(iter(scales))
    source_commits = {str(run.get("source_commit") or "") for run in godotnext_facts}
    if judge and len(source_commits) != 1:
        raise ComparisonError(f"the GodotNext runs do not share one source commit: {sorted(source_commits)}")
    _check_internal_size(config, scale, ue_runs_facts, judge=judge, notes=notes)
    lines = []
    for spec in config.lines:
        godotnext_values, godotnext_missing, selected = _godotnext_statistics(spec, config, godotnext_runs)
        for run in godotnext_facts:
            run_name = str(run["run"])
            if run_name in selected:
                resolved = run.get("resolved_columns")
                if not isinstance(resolved, dict):
                    resolved = {}
                    run["resolved_columns"] = resolved
                resolved[spec.id] = selected[run_name]
        ue_values, ue_missing = _ue_statistics(spec, config, ue_runs)
        lines.append(
            evaluate_line(
                spec,
                godotnext_values,
                ue_values,
                judge=judge,
                platform=platform,
                godotnext_missing=godotnext_missing,
                ue_missing=ue_missing,
            )
        )
    facts["notes"] = [RUN_MODE_NOTE, *as_list(facts.get("notes", [])), *_unique(notes)]
    facts["godotnext_scaling_3d_scale"] = scale
    facts["godotnext_source_commit"] = next(iter(source_commits)) if len(source_commits) == 1 else ""
    facts["godotnext_source_dirty"] = (
        None
        if any(type(run.get("source_dirty")) is not bool for run in godotnext_facts)
        else any(run.get("source_dirty") is True for run in godotnext_facts)
    )
    facts["ue_runs"] = ue_runs_facts
    facts["godotnext_runs"] = godotnext_facts
    first_profile = ue_runs[0][1] if ue_runs else None
    return {
        "schema": SCHEMA,
        "kind": "ue_compare_report",
        "mode": "judged" if judge else "dry_run",
        "note": "Judged against the UE bar (PQ)."
        if judge
        else "Functional dry run: not a measurement, no verdict (§22).",
        "comparison": config.name,
        "title": config.title,
        "config_path": plan.get("config_path"),
        "config_sha256": plan.get("config_sha256"),
        "settings_record": config.settings_record,
        "sign_off": config.sign_off,
        "device": config.device,
        "platform": platform,
        "ue_bar": UE_BAR,
        "window": {
            "godotnext_warmup": config.warmup_frames,
            "ue_warmup": config.ue.warmup_frames,
            "frames": config.frames,
            "path_frames": config.ue.path_frames,
        },
        "job_kind": plan.get("job_kind"),
        "set": facts,
        "lines": lines,
        "ue_columns_seen": [] if first_profile is None else list(first_profile.headers),
    }


def render_markdown(report: dict[str, object]) -> str:
    lines_out = [
        f"# UE comparison: {report['title']}",
        "",
        str(report["note"]),
        "",
        f"- Comparison config: `{report['config_path']}` (sha256 {str(report['config_sha256'])[:12]})",
        f"- Settings record: `{report['settings_record']}`; lead sign-off: {report['sign_off'] or 'none yet'}",
        f"- Device: {report['device']} ({report['platform']})",
    ]
    facts = as_dict(report["set"])
    window = as_dict(report["window"])
    resolution = as_list(facts["resolution"])
    godotnext_build = "release export" if facts.get("godotnext_release_export") else "editor binary"
    lines_out += [
        f"- Runs per engine: {facts['runs_per_engine']}, interleaved; warm-up launches: {facts['warmup_launches']};"
        f" jobs: {facts['job_kind']}",
        f"- Resolution {resolution[0]}x{resolution[1]}; clocks locked: {facts['clocks_locked']}",
        f"- Window: GodotNext warm-up {window['godotnext_warmup']}, UE warm-up {window['ue_warmup']},"
        f" {window['frames']} measured frames",
        f"- GodotNext build {facts['godotnext_commit']} ({godotnext_build});"
        f" source {facts['godotnext_source_commit'] or 'unrecorded'}, dirty: {facts['godotnext_source_dirty']};"
        f" UE {facts['ue_build_version']}, run mode {facts['ue_run_mode']}",
        *[f"- {note}" for note in as_list(facts.get("notes", []))],
        "",
        "| Line | Gates | Status | Statistic | GodotNext (median; runs) | UE (median; runs) | Ratio | Verdict |",
        "|---|---|---|---|---|---|---|---|",
    ]
    for item in as_list(report["lines"]):
        line = as_dict(item)
        godotnext = as_dict(line["godotnext"])
        ue = as_dict(line["ue"])
        lines_out.append(
            "| "
            + " | ".join([
                str(line["name"]),
                ", ".join(str(gate) for gate in as_list(line["gates"])) or "-",
                str(line["status"]),
                str(line["statistic"]),
                _side(godotnext),
                _side(ue),
                "-" if line["ratio"] is None else f"{float(cast(float, line['ratio'])):.3f}",
                str(line["verdict"] or "-"),
            ])
            + " |"
        )
    notes = [
        f"- {line['name']}: {note}"
        for line in (as_dict(item) for item in as_list(report["lines"]))
        for note in [str(line["reason"])] + [str(n) for n in as_list(line["notes"])]
        if note
    ]
    if notes:
        lines_out += ["", "Notes:", "", *notes]
    seen = as_list(report["ue_columns_seen"])
    lines_out += ["", f"The first UE capture has {len(seen)} columns; the JSON report lists them."]
    return "\n".join(lines_out) + "\n"


def combine_summed_line(
    components: Sequence[tuple[dict[str, object], str]],
    *,
    line_id: str,
    name: str,
    gates: Sequence[str],
    judge: bool,
) -> dict[str, object]:
    """Combine per-set medians across multiple comparison reports into one summed line (e.g. GN-13)."""
    if len(components) < 2:
        raise ComparisonError("combining a cross-set line needs at least two component reports")
    devices = {str(report.get("device") or "") for report, _ in components}
    if len(devices) != 1 or "" in devices:
        raise ComparisonError(f"component reports differ in device: {sorted(devices)}")
    platforms = {str(report.get("platform") or "") for report, _ in components}
    if len(platforms) != 1 or "" in platforms:
        raise ComparisonError(f"component reports differ in platform: {sorted(platforms)}")
    platform = next(iter(platforms))
    if judge:
        for report, _ in components:
            if report.get("mode") != "judged":
                raise ComparisonError("combining a judged line requires judged component reports")
        commits = {str(as_dict(report.get("set") or {}).get("godotnext_commit") or "") for report, _ in components}
        if len(commits) != 1 or "" in commits:
            raise ComparisonError(f"component reports differ in GodotNext commit: {sorted(commits)}")
        ue_versions = {str(as_dict(report.get("set") or {}).get("ue_build_version") or "") for report, _ in components}
        if len(ue_versions) != 1 or "" in ue_versions:
            raise ComparisonError(f"component reports differ in UE build version: {sorted(ue_versions)}")
    gn_parts: list[float] = []
    ue_parts: list[float] = []
    gn_complete = True
    ue_complete = True
    part_records: list[dict[str, object]] = []
    statistics_seen: set[str] = set()
    for report, comp_id in components:
        lines = [as_dict(item) for item in as_list(report.get("lines"))]
        match = next((item for item in lines if str(item.get("id")) == comp_id), None)
        if match is None:
            raise ComparisonError(f"report {report.get('comparison')!r} has no line {comp_id!r}")
        statistics_seen.add(str(match.get("statistic") or ""))
        gn_med = as_dict(match.get("godotnext") or {}).get("median")
        ue_med = as_dict(match.get("ue") or {}).get("median")
        if isinstance(gn_med, (int, float)) and not isinstance(gn_med, bool):
            gn_parts.append(float(gn_med))
        else:
            gn_complete = False
        if isinstance(ue_med, (int, float)) and not isinstance(ue_med, bool):
            ue_parts.append(float(ue_med))
        else:
            ue_complete = False
        part_records.append({
            "comparison": str(report.get("comparison") or ""),
            "line_id": comp_id,
            "godotnext_median": gn_med,
            "ue_median": ue_med,
        })
    if len(statistics_seen) != 1:
        raise ComparisonError(f"component lines differ in statistic: {sorted(statistics_seen)}")
    gn_sum = sum(gn_parts) if gn_complete else None
    ue_sum = sum(ue_parts) if ue_complete else None
    status = "report_only" if platform == "linux" else "ue_bar"
    reason = LINUX_REASON if platform == "linux" else ""
    ratio = bar_ratio(gn_sum, ue_sum) if (gn_sum is not None and ue_sum is not None) else None
    verdict: str | None = None
    notes: list[str] = []
    if status == "ue_bar":
        if not judge:
            notes.append(DRY_RUN_NOTE)
        elif gn_sum is None or ue_sum is None:
            missing = "GodotNext" if gn_sum is None else "UE"
            raise ComparisonError(f"combined line {line_id}: missing {missing} median in a component report")
        else:
            verdict = "pass" if bar_passes(gn_sum, ue_sum, "lower") else "fail"
    return {
        "schema": SCHEMA,
        "kind": "ue_compare_combined_line",
        "mode": "judged" if judge else "dry_run",
        "id": line_id,
        "name": name,
        "gates": list(gates),
        "device": next(iter(devices)),
        "platform": platform,
        "status": status,
        "reason": reason,
        "statistic": next(iter(statistics_seen)),
        "direction": "lower",
        "godotnext_median_sum": gn_sum,
        "ue_median_sum": ue_sum,
        "ratio": ratio,
        "bar": UE_BAR if status == "ue_bar" else None,
        "verdict": verdict,
        "components": part_records,
        "notes": notes,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="python3 -m godotnext_metrics.ue_report")
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--compare", help="the directory ue_compare.ps1 or ue_compare_macos.sh wrote")
    group.add_argument(
        "--combine-gn13",
        nargs=2,
        metavar=("DENSE_CITY_DIR", "FOLIAGE_FIELD_DIR"),
        help="combine Dense City and Foliage Field compare directories for GN-13 render-thread CPU",
    )
    parser.add_argument("--out", help="directory for ue_compare_report.json and .md")
    parser.add_argument("--judge", action="store_true", help="PQ: judge the UE-bar lines")
    try:
        args = parser.parse_args(argv)
    except SystemExit as exc:
        code = exc.code
        return int(code) if isinstance(code, int) else 2
    try:
        if args.combine_gn13:
            dc = build_report(Path(args.combine_gn13[0]), judge=args.judge)
            ff = build_report(Path(args.combine_gn13[1]), judge=args.judge)
            combined = combine_summed_line(
                [(dc, "gn13_render_thread_dense_city"), (ff, "gn13_render_thread_foliage")],
                line_id="gn13_render_thread_total",
                name="Render-thread CPU total (Dense City + Foliage Field)",
                gates=("GN-13",),
                judge=args.judge,
            )
            _emit(combined)
            if args.out:
                out_dir = Path(args.out)
                out_dir.mkdir(parents=True, exist_ok=True)
                text = json.dumps(json_ready(combined), indent=2, sort_keys=True, allow_nan=False) + "\n"
                (out_dir / "gn13_combined_report.json").write_text(text, encoding="utf-8")
            return 0
        report = build_report(Path(args.compare), judge=args.judge)
    except (OSError, ValueError, KeyError, json.JSONDecodeError) as exc:
        _emit({"kind": "ue_compare_report", "error": str(exc)})
        return 2
    _emit(report)
    if args.out:
        out_dir = Path(args.out)
        out_dir.mkdir(parents=True, exist_ok=True)
        text = json.dumps(json_ready(report), indent=2, sort_keys=True, allow_nan=False) + "\n"
        (out_dir / "ue_compare_report.json").write_text(text, encoding="utf-8")
        (out_dir / "ue_compare_report.md").write_text(render_markdown(report), encoding="utf-8")
    return 0


def _godotnext_statistics(
    spec: LineSpec, config: ComparisonConfig, runs: list[Path]
) -> tuple[list[float] | None, list[int] | None, dict[str, list[str]]]:
    if spec.godotnext is None:
        return None, None, {}
    values: list[float] = []
    missing: list[int] = []
    selected: dict[str, list[str]] = {}
    for run_dir in runs:
        columns = read_timing_csv(run_dir / "timing.csv")
        names = spec.godotnext.select(list(columns))
        selected[run_dir.name] = names
        if not names:
            raise ComparisonError(
                f"{run_dir.name}: line {spec.id}: timing.csv has no column {spec.godotnext.to_json()}"
            )
        for name in names:
            if name not in columns:
                raise ComparisonError(f"{run_dir.name}: timing.csv has no column {name!r}")
            if spec.godotnext.columns and all(value is None for value in columns[name]):
                raise ComparisonError(f"{run_dir.name}: column {name!r} has no value")
        length = len(columns.get("frame", []))
        # A frame whose selected cells are all blank is a frame the harness skipped (a repeated
        # timestamp frame): it has no value for the line, not 0 ms.
        totals: list[float | None] = []
        for row in range(length):
            cells = [columns[name][row] for name in names]
            totals.append(None if all(cell is None for cell in cells) else sum(cell or 0.0 for cell in cells))
        if all(total is None or total == 0.0 for total in totals):
            raise ComparisonError(f"{run_dir.name}: line {spec.id}: the selected columns {names} have no value")
        try:
            statistic, dropped = run_statistic(totals, spec.statistic, config.frames)
        except ComparisonError as exc:
            raise ComparisonError(f"{run_dir.name}: line {spec.id}: {exc}") from None
        values.append(statistic)
        missing.append(dropped)
    return values, missing, selected


def _ue_statistics(
    spec: LineSpec, config: ComparisonConfig, runs: list[tuple[Path, CsvProfile]]
) -> tuple[list[float] | None, list[int] | None]:
    if spec.ue is None or spec.ue.columns is None:
        return None, None
    values: list[float] = []
    missing: list[int] = []
    for run_dir, profile in runs:
        try:
            frames = group_ms(profile, spec.ue.columns, config.ue.warmup_frames, config.frames)
            statistic, dropped = run_statistic(frames, spec.statistic, config.frames)
        except (CsvProfileError, ComparisonError) as exc:
            raise ComparisonError(f"{run_dir.name}: line {spec.id}: {exc}") from None
        values.append(statistic)
        missing.append(dropped)
    return values, missing


def _adapter_matches_device(adapter: str, device: str, driver: str) -> bool:
    """Godot's Metal driver appends the Apple GPU family suffix (e.g. 'Apple M5 Max (Apple10)'),
    while UE Metal records 'Apple M5 Max'."""
    if adapter == device:
        return True
    if driver == "metal" and re.fullmatch(re.escape(device) + r" \(Apple\d+\)", adapter):
        return True
    return False


def _check_godotnext_run(
    config: ComparisonConfig, manifest: dict[str, object], name: str, *, judge: bool, notes: list[str]
) -> dict[str, object]:
    """The GodotNext run's device, build and source-tree facts, including the judged-run requirements."""
    adapter = str(as_dict(manifest.get("adapter") or {}).get("name") or "")
    if not _adapter_matches_device(adapter, config.device, config.godotnext.driver):
        raise ComparisonError(f"GodotNext run {name} records adapter {adapter!r}, not {config.device!r}")
    debug = manifest.get("debug")
    if judge and debug is not False:
        raise ComparisonError(
            f"GodotNext run {name} is a debug export or does not record its debug state; --judge needs a release export"
        )
    runner_data = as_dict(manifest.get("runner") or {})
    source = as_dict(runner_data.get("source") or {})
    source_commit = str(source.get("commit") or "")
    source_dirty = source.get("dirty")
    if judge and (not source_commit or type(source_dirty) is not bool):
        raise ComparisonError(f"GodotNext run {name} does not record its source commit and dirty flag")
    if judge and source_dirty:
        raise ComparisonError(
            f"GodotNext run {name} has a dirty source tree; --judge needs a clean release-export source"
        )
    if not source_commit or type(source_dirty) is not bool:
        notes.append(
            f"GodotNext run {name} does not record its source commit and dirty flag; a judged report refuses it."
        )
    elif source_dirty:
        notes.append(f"GodotNext run {name} has a dirty source tree; a judged report refuses it.")
    if debug is not False:
        notes.append(
            f"GodotNext run {name} is a debug export or does not record its debug state; a judged report refuses it."
        )
    return {
        "run": name,
        "adapter": adapter,
        "debug": debug if type(debug) is bool else None,
        "source_commit": source_commit,
        "source_dirty": source_dirty if type(source_dirty) is bool else None,
        **_check_nextgi(config, manifest, name),
    }


def _check_nextgi(config: ComparisonConfig, manifest: dict[str, object], name: str) -> dict[str, object]:
    """A run the config expects to run NextGI records it forced on, at the configured tier and quality."""
    expected = config.godotnext.nextgi
    if expected is None:
        return {}
    record = manifest.get("nextgi")
    if not isinstance(record, dict) or record.get("forced") is not True or as_int(record.get("environments", 0)) < 1:
        raise ComparisonError(f"GodotNext run {name} did not force NextGI on in the scene's Environment (--nextgi=on)")
    status = as_dict(record.get("status") or {})
    tier = str(status.get("tier", ""))
    quality = str(status.get("quality", ""))
    if tier != expected.tier or quality != expected.quality:
        raise ComparisonError(
            f"GodotNext run {name} ran NextGI at tier {tier or '?'} and quality {quality or '?'};"
            f" the comparison config expects {expected.tier} at {expected.quality}"
        )
    return {"nextgi_tier": tier, "nextgi_quality": quality, "nextgi_reason": str(status.get("reason", ""))}


def _check_internal_size(
    config: ComparisonConfig, scale: float, ue_facts: list[dict[str, object]], *, judge: bool, notes: list[str]
) -> None:
    """Every TSR draw event a UE run logged renders at the GodotNext runs' internal size and shows the
    set's output size; a set that upscales needs one in every UE run when judged.

    The manifest records the scale, not the size GodotNext rendered at, and either engine may round a
    fractional scale's size down (0.667 of 1080 is 720.36), so the rendering size may differ from
    round(output * scale) by 1 pixel per axis. The output size must match exactly."""
    width, height = config.resolution
    internal = (round(width * scale), round(height * scale))
    silent: list[str] = []
    for facts in ue_facts:
        sizes = [tuple(as_int(value) for value in as_list(item)) for item in as_list(facts.get("upscale_sizes", []))]
        if not sizes:
            silent.append(str(facts.get("run")))
        for size in sizes:
            near = abs(size[0] - internal[0]) <= 1 and abs(size[1] - internal[1]) <= 1
            if not near or size[2:] != (width, height):
                raise ComparisonError(
                    f"run {facts.get('run')}: UE rendered at {size[0]}x{size[1]} for {size[2]}x{size[3]};"
                    f" the GodotNext runs render at {internal[0]}x{internal[1]} (scaling_3d_scale {scale:g})"
                    f" for {width}x{height}"
                )
    if scale != 1.0 and silent:
        message = INTERNAL_SIZE_UNVERIFIED.format(scale=scale, runs=", ".join(silent))
        if judge:
            raise ComparisonError(f"UE's internal resolution is not verified: {message}")
        notes.append(f"UE's internal resolution is not verified: {message}; a judged report refuses the set.")


def _check_ue_run(
    config: ComparisonConfig,
    name: str,
    runner: dict[str, object],
    profile: CsvProfile,
    log_text: str,
    *,
    judge: bool,
    notes: list[str],
) -> dict[str, object]:
    """The UE run's observed facts, refused when they break the config (names and values only)."""
    metadata = profile.metadata
    ue = config.ue
    token = str(as_dict(runner.get("csv") or {}).get("token") or "")
    if not token or metadata.get(_META_TOKEN) != token:
        raise ComparisonError(f"run {name}: the capture does not carry this launch's csvMetadata token")
    exit_record = as_dict(runner.get("exit") or {})
    if exit_record.get("csv_exit") is not True or exit_record.get("fatal") is not False:
        raise ComparisonError(
            f"run {name}: the UE run did not end cleanly through -ExitAfterCsvProfiling"
            f" (csv_exit {exit_record.get('csv_exit')}, fatal {exit_record.get('fatal')})"
        )
    # The runner counts the log lines that report a material without its usage flag or the default
    # material in its place (content that did not draw as imported); only 0 counts.
    fallback = exit_record.get("material_fallback_lines")
    if type(fallback) is not int or fallback != 0:
        raise ComparisonError(
            f"run {name}: the UE log reports a material without its usage flag or the default material"
            f" in its place (material_fallback_lines {fallback}), so the capture is not of the imported content"
        )
    exe = str(runner.get("exe") or "")
    layer = as_dict(runner.get("env") or {}).get("__COMPAT_LAYER")
    # __COMPAT_LAYER=HighDpiAware is Windows-specific (lead decision 2026-11-16); on macOS/Linux the
    # capture's recorded systemresolution.resx/.resy still enforces exact output size below.
    if exe.lower() == UE_EDITOR_EXE.lower() and layer != UE_DPI_LAYER:
        raise ComparisonError(
            f"run {name}: the UE launch was not DPI-aware (__COMPAT_LAYER {layer!r}, not {UE_DPI_LAYER!r}),"
            " so on a scaled desktop it may not render the requested size"
        )
    expected = {
        "gpu": config.device,
        "rhiname": ue.rhi,
        "rhifeaturelevel": ue.feature_level,
        "vsyncenabled": "0",
    }
    for key, value in expected.items():
        if metadata.get(key) != value:
            raise ComparisonError(f"run {name}: the capture records {key} {metadata.get(key)!r}, not {value!r}")
    # The recorded output size is the set's, so a UE run is refused on its own, without a GodotNext run
    # beside it (a capture that records none is refused by the set check).
    recorded = (metadata.get("systemresolution.resx", ""), metadata.get("systemresolution.resy", ""))
    if all(value.isdigit() for value in recorded) and (int(recorded[0]), int(recorded[1])) != config.resolution:
        width, height = config.resolution
        raise ComparisonError(
            f"run {name}: the capture records {recorded[0]}x{recorded[1]}, not the set's {width}x{height}"
        )
    wanted = ue.checked_cvars()
    echoed = read_log_cvars(log_text, list(wanted))
    for cvar, value in wanted.items():
        seen = echoed.get(cvar)
        if seen is None:
            raise ComparisonError(f"run {name}: the UE log has no echo of {cvar}; the report cannot check it")
        if not _same_value(seen, value):
            raise ComparisonError(f"run {name}: {cvar} was {seen!r} in the run, not {value!r}")
    for header in ue.window_quiet_columns:
        if not profile.columns_named(header):
            raise ComparisonError(f"run {name}: the capture has no {header!r} column, which must stay quiet")
    activity = window_activity(profile, ue.window_quiet_columns, ue.warmup_frames, config.frames)
    busy = {header: rows for header, rows in activity.items() if rows}
    if busy:
        message = f"run {name}: stats that must be quiet after the warm-up are not: {busy}"
        if judge:
            raise ComparisonError(message)
        notes.append(message[0].upper() + message[1:] + ".")
    active = _check_active_columns(config, name, profile)
    run_mode = _observed_run_mode(runner, metadata)
    if run_mode != ue.run_mode:
        raise ComparisonError(f"run {name}: the UE run was {run_mode}, not {ue.run_mode} (plan v3.9.3)")
    editor = as_dict(runner.get("ue_editor") or {})
    return {
        "run": name,
        "run_mode": run_mode,
        "buildversion": metadata.get("buildversion", ""),
        "config": metadata.get("config", ""),
        "deviceprofile": metadata.get("deviceprofile", ""),
        "editor_product_version": str(editor.get("product_version", "")),
        "changelist": _changelist(str(editor.get("product_version", "")) or metadata.get("buildversion", "")),
        "rhi": metadata.get("rhiname", ""),
        "feature_level": metadata.get("rhifeaturelevel", ""),
        "cvars": {cvar: echoed[cvar] for cvar in wanted},
        "dpi_layer": layer,
        "upscale_sizes": [list(size) for size in read_log_upscale_sizes(log_text)],
        "quiet_columns_active_rows": activity,
        "active_columns_rows": active,
        "exit_code": exit_record.get("code"),
        "children_alive_after": as_list(exit_record.get("children_alive_after", [])),
        "priority": str(runner.get("priority", "")),
        "gpu_after": runner.get("gpu_after"),
    }


def _check_active_columns(config: ComparisonConfig, name: str, profile: CsvProfile) -> dict[str, int]:
    """Rows of the window where each ``window_active_columns`` column has a value: a missing column, or
    one without a value on more than the missed-sample share of the window, refuses the run (dry run
    included), because the set's settings did not take effect."""
    ue = config.ue
    rows = window_activity(profile, ue.window_active_columns, ue.warmup_frames, config.frames)
    needed = config.frames - int(MAX_MISSING_SHARE * config.frames)
    for header in ue.window_active_columns:
        if not profile.columns_named(header):
            raise ComparisonError(f"run {name}: the capture has no {header!r} column, which the set needs active")
        if rows[header] < needed:
            raise ComparisonError(
                f"run {name}: {header!r} has a value on {rows[header]} of {config.frames} window rows; the set"
                f" needs it active (at least {needed})"
            )
    return rows


def _observed_run_mode(runner: dict[str, object], metadata: dict[str, str]) -> str:
    """editor_game when the runner launched the installed editor and the run's command line has -game."""
    exe = str(runner.get("exe") or "")
    command = metadata.get("commandline")
    source = command if command is not None else " ".join(str(arg) for arg in as_list(runner.get("args", [])))
    allowed = {name.lower() for name in UE_EDITOR_EXES}
    if exe.lower() in allowed and re.search(r"(^|\s)-game(\s|$)", source, re.IGNORECASE):
        return "editor_game"
    return f"unknown ({exe or 'no exe recorded'})"


def _changelist(version: str) -> str:
    match = re.search(r"CL-(\d+)", version)
    return match.group(1) if match else ""


# A boolean console variable echoes true or false (observed: r.ProfileGPU.ShowUI 0 echoes "false").
_BOOLEAN_ECHO = {"false": "0", "true": "1"}


def _same_value(seen: str, wanted: str) -> bool:
    if seen == wanted:
        return True
    seen = _BOOLEAN_ECHO.get(seen.lower(), seen)
    try:
        return float(seen) == float(wanted)
    except ValueError:
        return False


def _scaling_scale(manifest: dict[str, object], name: str) -> float:
    value = manifest.get("scaling_3d_scale")
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        raise ComparisonError(f"GodotNext run {name} does not record its scaling_3d_scale")
    return float(value)


def _godotnext_record(manifest: dict[str, object], index: int) -> RunRecord:
    if manifest.get("mode") != "timing":
        raise ComparisonError(f"GodotNext run {index} is not a harness timing run")
    runner = as_dict(manifest.get("runner") or {})
    clock = as_dict(runner.get("clock") or {})
    size = manifest.get("output_size")
    resolution = None
    if isinstance(size, list) and len(size) == 2:
        resolution = (as_int(size[0]), as_int(size[1]))
    editor = manifest.get("editor_binary")
    gpu_after = runner.get("gpu_after")
    return RunRecord(
        engine="godotnext",
        role="timing",
        index=index,
        exit_code=0,
        resolution=resolution,
        clocks_locked=clock.get("locked") is True,
        godotnext_commit=str(manifest.get("commit") or ""),
        godotnext_editor_binary=editor if isinstance(editor, bool) else None,
        gpu_after=gpu_after if isinstance(gpu_after, dict) else None,
    )


def _ue_record(runner: dict[str, object], metadata: dict[str, str], facts: dict[str, object], index: int) -> RunRecord:
    clock = as_dict(runner.get("clock") or {})
    resolution = None
    width = metadata.get("systemresolution.resx", "")
    height = metadata.get("systemresolution.resy", "")
    if width.isdigit() and height.isdigit():
        resolution = (int(width), int(height))
    gpu_after = runner.get("gpu_after")
    return RunRecord(
        engine="ue",
        role="timing",
        index=index,
        exit_code=0,
        resolution=resolution,
        clocks_locked=clock.get("locked") is True,
        ue_build_version=metadata.get("buildversion", ""),
        ue_run_mode=str(facts.get("run_mode", "")),
        ue_vsync=metadata.get("vsyncenabled", ""),
        gpu_after=gpu_after if isinstance(gpu_after, dict) else None,
    )


def _platform(manifest: dict[str, object]) -> str:
    """The runners' host labels: a fleet.md device name on Windows, "Apple M5 Max", "Linux VM"."""
    host = str(manifest.get("host") or "").lower()
    if not host:
        return "unknown"
    if "linux" in host:
        return "linux"
    if "apple" in host or "macos" in host:
        return "macos"
    return "windows"


def _results(value: object) -> dict[str, dict[str, object]]:
    """results.json is a list of {name, exit_code, ...}; PowerShell may write a lone result as an object."""
    items = [value] if isinstance(value, dict) else as_list(value)
    return {str(as_dict(item).get("name")): as_dict(item) for item in items}


def _side(side: dict[str, object]) -> str:
    median = side.get("median")
    if median is None:
        return "-"
    runs = ", ".join(f"{float(cast(float, value)):.3f}" for value in as_list(side.get("runs")))
    return f"{float(cast(float, median)):.3f}; {runs}"


def _unique(items: list[str]) -> list[str]:
    return list(dict.fromkeys(items))


def _json(path: Path) -> dict[str, object]:
    return as_dict(_json_any(path))


def _json_any(path: Path) -> object:
    if not path.is_file():
        raise ComparisonError(f"missing {path.name} in {path.parent}")
    return cast(object, json.loads(path.read_text(encoding="utf-8-sig")))


def _emit(report: dict[str, object]) -> None:
    json.dump(json_ready(report), sys.stdout, sort_keys=True, allow_nan=False)
    sys.stdout.write("\n")


if __name__ == "__main__":
    sys.exit(main())

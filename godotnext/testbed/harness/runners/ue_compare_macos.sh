#!/usr/bin/env bash
# Interleaved GodotNext/UE 5.9 comparison set on the Apple M5 Max (#229, plan §23.4).
#
# Usage:
#   ue_compare_macos.sh --config <config.json> --out <dir> --ue-project <project.uproject>
#       [--ue-exe <UnrealEditor>] [--ue-csv-dir <dir>] [--python <python3>]
#       [--godot <binary>] [--runs N] [--kind timing|run] [--no-warmup] [--judge]
#       [--busy-wait-minutes N] [--busy-retry-seconds N]
#
# 1. `python3 -m godotnext_metrics.ue_compare plan` writes <out>/plan.json and the job files
#    from the comparison config (godotnext/testbed/ue_compare/<set>.json).
# 2. Each job runs in the §23.4 order: one unmeasured warm-up launch each, then
#    GodotNext, UE, GodotNext, UE ... GodotNext launches go through macos_local.sh
#    (with GODOTNEXT_BACKGROUND=1). UE launches run the installed macOS editor in game mode
#    (UnrealEditor <project> -game, plan v3.9.3), waiting on the editor PID alone so the
#    shared Zen/derived-data server is never killed or waited on.
# 3. `python3 -m godotnext_metrics.ue_report` writes <out>/report/ue_compare_report.json
#    and .md: a dry run unless --judge (PQ only).
#
# Exit codes: 0 when every job ran and the report was written, 2 for bad arguments or a
# refused plan/report, otherwise the failed job's exit code (3 timeout, 5 missing CSV,
# 6 GPU busy, 7 unclean UE exit / material fallback).

set -euo pipefail

export GODOTNEXT_BACKGROUND="${GODOTNEXT_BACKGROUND:-1}"

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo_root=$(cd "$script_dir/../../../.." && pwd)
metrics_dir="$repo_root/godotnext/testbed/harness/metrics"
macos_runner="$script_dir/macos_local.sh"

usage() {
	sed -n '2,22p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

read_local_setting() {
	local key=$1
	local env_file="$repo_root/local/ue_bench.env"
	if [[ ! -f "$env_file" ]]; then
		return 0
	fi
	awk -F= -v k="$key" '
		$0 ~ "^[[:space:]]*" k "[[:space:]]*=" {
			val = substr($0, index($0, "=") + 1)
			gsub(/^[[:space:]]+|[[:space:]]+$/, "", val)
			gsub(/^"|"$/, "", val)
			print val
			exit
		}
	' "$env_file"
}

config=""
out_dir=""
ue_project=""
ue_exe=""
ue_csv_dir=""
py_bin=""
godot_bin=""
runs=0
kind="timing"
no_warmup=0
judge=0
busy_wait_minutes=20
busy_retry_seconds=5

while [[ $# -gt 0 ]]; do
	case "$1" in
	--config)
		config=${2:-}
		shift 2
		;;
	--config=*)
		config=${1#--config=}
		shift
		;;
	--out)
		out_dir=${2:-}
		shift 2
		;;
	--out=*)
		out_dir=${1#--out=}
		shift
		;;
	--ue-project)
		ue_project=${2:-}
		shift 2
		;;
	--ue-project=*)
		ue_project=${1#--ue-project=}
		shift
		;;
	--ue-exe)
		ue_exe=${2:-}
		shift 2
		;;
	--ue-exe=*)
		ue_exe=${1#--ue-exe=}
		shift
		;;
	--ue-csv-dir)
		ue_csv_dir=${2:-}
		shift 2
		;;
	--ue-csv-dir=*)
		ue_csv_dir=${1#--ue-csv-dir=}
		shift
		;;
	--python)
		py_bin=${2:-}
		shift 2
		;;
	--python=*)
		py_bin=${1#--python=}
		shift
		;;
	--godot)
		godot_bin=${2:-}
		shift 2
		;;
	--godot=*)
		godot_bin=${1#--godot=}
		shift
		;;
	--runs)
		runs=${2:-0}
		shift 2
		;;
	--runs=*)
		runs=${1#--runs=}
		shift
		;;
	--kind)
		kind=${2:-}
		shift 2
		;;
	--kind=*)
		kind=${1#--kind=}
		shift
		;;
	--no-warmup)
		no_warmup=1
		shift
		;;
	--judge)
		judge=1
		shift
		;;
	--busy-wait-minutes)
		busy_wait_minutes=${2:-20}
		shift 2
		;;
	--busy-wait-minutes=*)
		busy_wait_minutes=${1#--busy-wait-minutes=}
		shift
		;;
	--busy-retry-seconds)
		busy_retry_seconds=${2:-5}
		shift 2
		;;
	--busy-retry-seconds=*)
		busy_retry_seconds=${1#--busy-retry-seconds=}
		shift
		;;
	--help|-h)
		usage
		exit 0
		;;
	*)
		echo "ue_compare_macos.sh: unknown argument '$1'" >&2
		usage >&2
		exit 2
		;;
	esac
done

if [[ -z "$config" || -z "$out_dir" || -z "$ue_project" ]]; then
	echo "ue_compare_macos.sh: --config, --out and --ue-project are required" >&2
	usage >&2
	exit 2
fi
if [[ "$kind" != "timing" && "$kind" != "run" ]]; then
	echo "ue_compare_macos.sh: --kind must be timing or run, not '$kind'" >&2
	exit 2
fi
case "$out_dir" in
/*) ;;
*)
	echo "ue_compare_macos.sh: --out must be an absolute directory" >&2
	exit 2
	;;
esac
case "$config" in
/*) ;;
*) config="$repo_root/$config" ;;
esac
if [[ ! -f "$config" ]]; then
	echo "ue_compare_macos.sh: comparison config '$config' not found" >&2
	exit 2
fi

if [[ -z "$py_bin" ]]; then
	py_bin=$(read_local_setting "GODOTNEXT_UE_PYTHON")
fi
if [[ -z "$py_bin" ]]; then
	if [[ -x "$HOME/.cache/godotnext-venv/bin/python" ]]; then
		py_bin="$HOME/.cache/godotnext-venv/bin/python"
	else
		py_bin="python3"
	fi
fi
if [[ -z "$ue_exe" ]]; then
	ue_exe=$(read_local_setting "GODOTNEXT_UE_EDITOR")
fi
if [[ -z "$ue_exe" ]]; then
	ue_exe="/Users/Shared/Epic Games/UE_5.9/Engine/Binaries/Mac/UnrealEditor.app/Contents/MacOS/UnrealEditor"
fi
if [[ -z "$ue_csv_dir" ]]; then
	ue_csv_dir="$HOME/Library/Application Support/Epic/UnrealEngine/5.9/Saved/Profiling/CSV"
fi
if [[ -z "$godot_bin" ]]; then
	godot_bin="$repo_root/bin/godot.macos.editor.arm64"
fi

mkdir -p "$out_dir"

plan_args=(
	-m godotnext_metrics.ue_compare plan
	--config "$config"
	--out "$out_dir"
	--ue-exe "$ue_exe"
	--ue-project "$ue_project"
	--ue-csv-dir "$ue_csv_dir"
	--godot "$godot_bin"
	--kind "$kind"
)
if [[ "$runs" -gt 0 ]]; then
	plan_args+=(--runs "$runs")
fi
if [[ $no_warmup -eq 1 ]]; then
	plan_args+=(--no-warmup)
fi

if ! (cd "$metrics_dir" && "$py_bin" "${plan_args[@]}"); then
	echo "ue_compare_macos.sh: the plan was refused" >&2
	exit 2
fi

REPO_ROOT="$repo_root" \
	OUT_DIR="$out_dir" \
	MACOS_RUNNER="$macos_runner" \
	DEFAULT_GODOT="$godot_bin" \
	BUSY_WAIT_MINUTES="$busy_wait_minutes" \
	BUSY_RETRY_SECONDS="$busy_retry_seconds" \
	"$py_bin" - <<'PY'
import datetime
import json
import os
import plistlib
import re
import shutil
import signal
import subprocess
import sys
import time
import uuid
from pathlib import Path

repo_root = Path(os.environ["REPO_ROOT"])
out_dir = Path(os.environ["OUT_DIR"])
macos_runner = os.environ["MACOS_RUNNER"]
default_godot = os.environ["DEFAULT_GODOT"]
busy_wait_s = float(os.environ["BUSY_WAIT_MINUTES"]) * 60.0
busy_retry_s = float(os.environ["BUSY_RETRY_SECONDS"])

plan = json.loads((out_dir / "plan.json").read_text(encoding="utf-8"))
results_path = out_dir / "results.json"


def filter_pmset(raw: str) -> str:
    return "\n".join(line for line in raw.splitlines() if "/" not in line and "prevented by" not in line)


def read_power() -> dict[str, object]:
    pmset_raw = filter_pmset(subprocess.check_output(["pmset", "-g"], text=True, errors="replace"))
    batt_raw = filter_pmset(subprocess.check_output(["pmset", "-g", "batt"], text=True, errors="replace"))
    therm_raw = filter_pmset(subprocess.check_output(["pmset", "-g", "therm"], text=True, errors="replace"))
    powermode = -1
    for line in pmset_raw.splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[0] == "powermode":
            try:
                powermode = int(parts[1])
            except ValueError:
                pass
            break
    mode_names = {0: "Automatic", 1: "Low Power", 2: "High Power"}
    notes = [line[6:] for line in therm_raw.splitlines() if line.startswith("Note: ")]
    on_ac = "Now drawing from 'AC Power'" in batt_raw
    return {
        "on_ac": on_ac,
        "powermode": powermode,
        "powermode_name": mode_names.get(powermode, "unknown"),
        "thermal": "; ".join(notes) if notes else "unparsed",
        "before": {"pmset": pmset_raw, "batt": batt_raw, "therm": therm_raw},
    }


def check_busy_gpu(strict: bool) -> list[str]:
    out = subprocess.check_output(["ps", "-axo", "pid=,comm=,args="], text=True, errors="replace")
    busy = []
    self_pid = os.getpid()
    for line in out.splitlines():
        parts = line.strip().split(None, 2)
        if len(parts) < 3:
            continue
        try:
            pid = int(parts[0])
        except ValueError:
            continue
        if pid == self_pid:
            continue
        comm = os.path.basename(parts[1])
        args = parts[2]
        is_engine = bool(re.match(r"^(godot|UnrealEditor|UnrealGame)", comm))
        is_tool = bool(re.match(r"^(ShaderCompileWorker|UnrealBuildTool|clang|clang\+\+|scons)$", comm))
        if strict:
            if not (is_engine or is_tool):
                continue
        else:
            if not is_engine or re.search(r"(^|\s)(--headless|-nullrhi)(\s|$)", args):
                continue
        busy.append(f"{comm} (pid {pid})")
    return busy


def read_ue_bundle_version(exe_path: Path) -> dict[str, str]:
    info_plist = exe_path.parent.parent / "Info.plist"
    if not info_plist.is_file():
        return {"file_version": "", "product_version": ""}
    try:
        with info_plist.open("rb") as fh:
            data = plistlib.load(fh)
        return {
            "file_version": str(data.get("CFBundleVersion") or ""),
            "product_version": str(data.get("CFBundleShortVersionString") or ""),
        }
    except Exception:
        return {"file_version": "", "product_version": ""}


def find_tagged_csv(csv_dir: Path, token: str, since_ts: float) -> list[Path]:
    if not csv_dir.is_dir():
        return []
    pattern = re.compile(r"\[godotnextrun\]," + re.escape(token) + r"(,|$)")
    found = []
    for path in csv_dir.glob("Profile*.csv"):
        if not path.is_file() or path.stat().st_mtime < since_ts:
            continue
        try:
            lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
            tail = "\n".join(lines[-2:])
        except OSError:
            continue
        if pattern.search(tail):
            found.append(path)
    return found


def run_godotnext_job(job: dict[str, object]) -> int:
    run_out = str(job["out"])
    driver = str(job["driver"])
    kind = str(job.get("kind", "timing"))
    godot = str(job.get("godot") or default_godot)
    args = [str(a).replace("{out}", run_out) for a in job["args"]]  # type: ignore[index]
    cmd = [macos_runner, "--kind", kind]
    if job.get("exclusive_gpu"):
        cmd.append("--exclusive-gpu")
    override = str(job.get("override") or "")
    if override:
        cmd.extend(["--override", override])
    timeout_minutes = job.get("timeout_minutes")
    if timeout_minutes:
        cmd.extend(["--timeout-minutes", str(timeout_minutes)])
    cmd.extend(["--", godot, "--rendering-driver", driver, *args])
    proc = subprocess.run(cmd, cwd=str(repo_root))
    return int(proc.returncode)


def run_ue_job(job: dict[str, object]) -> int:
    run_out = Path(str(job["out"]))
    run_out.mkdir(parents=True, exist_ok=True)
    kind = str(job.get("kind", "timing"))
    power = read_power()
    if kind == "timing" and (power["powermode"] != 2 or not power["on_ac"]):
        sys.stderr.write("ue_compare_macos.sh: refusing UE timing run. Need AC power and High Power mode (powermode 2).\n")
        return 1
    if job.get("exclusive_gpu"):
        busy = check_busy_gpu(kind == "timing")
        if busy:
            sys.stderr.write("ue_compare_macos.sh: another engine process is running: " + "; ".join(busy) + "\n")
            return 6
    exe = Path(str(job["exe"]))
    project = Path(str(job["project"]))
    csv_dir = Path(str(job["csv_dir"]))
    timeout_s = float(job.get("timeout_minutes", 30)) * 60.0
    ok_exit_codes = [int(c) for c in job.get("ok_exit_codes", [0])]  # type: ignore[union-attr]
    token = uuid.uuid4().hex[:12]
    user_args = [str(a).replace("{out}", str(run_out)) for a in job["args"]]  # type: ignore[index]
    launch_args = [str(exe), str(project), *user_args, f"-csvMetadata=GodotNextRun={token}"]

    runner_job: dict[str, object] = {
        "host": "Apple M5 Max",
        "engine": "ue",
        "device": {"name": str(job.get("device", "Apple M5 Max")), "driver": "metal"},
        "kind": kind,
        "clock": {"locked": False, "detail": "Clock locks are not supported on Apple Silicon (fleet.md)."},
        "power": power,
        "override": {"applied": False, "source": "", "sha256": ""},
        "env": {},
        "exe": exe.name,
        "args": user_args,
        "ue_editor": read_ue_bundle_version(exe),
        "run_mode": "editor_game",
        "priority": str(job.get("priority", "BelowNormal")),
        "exclusive_gpu": bool(job.get("exclusive_gpu", False)),
    }
    runner_job_path = run_out / "runner_job.json"
    runner_job_path.write_text(json.dumps(runner_job, indent=2) + "\n", encoding="utf-8")

    started_ts = time.time()
    # Close pipes so detached UE helpers (zenserver / crashpad) never inherit stdout/stderr.
    proc = subprocess.Popen(
        launch_args,
        cwd=str(project.parent),
        stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        close_fds=True,
    )
    timed_out = False
    try:
        engine_code = int(proc.wait(timeout=timeout_s))
    except subprocess.TimeoutExpired:
        timed_out = True
        try:
            os.kill(proc.pid, signal.SIGKILL)
        except OSError:
            pass
        proc.wait()
        engine_code = 3
        sys.stderr.write(f"ue_compare_macos.sh: stopped timed-out UE editor (pid {proc.pid})\n")

    power_after = read_power()["before"]
    runner_job["power"]["after"] = power_after  # type: ignore[index]
    if timed_out:
        runner_job["engine_exit_code"] = engine_code
        runner_job_path.write_text(json.dumps(runner_job, indent=2) + "\n", encoding="utf-8")
        return 3

    tagged = find_tagged_csv(csv_dir, token, started_ts - 5.0)
    csv_record: dict[str, object] = {"token": token, "collected": False, "tagged_files": len(tagged)}
    csv_problem = ""
    if len(tagged) == 1:
        shutil.move(str(tagged[0]), str(run_out / "ue_profile.csv"))
        csv_record["collected"] = True
    else:
        csv_problem = f"the UE run left {len(tagged)} CSV profiles tagged {token}; expected one"

    ue_log = run_out / "ue.log"
    exit_record: dict[str, object] = {
        "code": engine_code,
        "log": False,
        "csv_exit": False,
        "log_exit": False,
        "fatal": None,
        "material_fallback_lines": None,
        "children_alive_after": [],
    }
    if ue_log.is_file():
        text = ue_log.read_text(encoding="utf-8", errors="replace")
        exit_record["log"] = True
        exit_record["csv_exit"] = "CsvProfiler.ExitAfterCsvProfiling" in text
        exit_record["log_exit"] = "LogExit: Exiting." in text
        exit_record["fatal"] = bool(re.search(r"Fatal error|=== Critical error ===|Unhandled Exception", text))
        exit_record["material_fallback_lines"] = sum(
            1 for line in text.splitlines() if re.search(r"usage flag|default ?material", line, re.IGNORECASE)
        )

    exit_problem = ""
    if not exit_record["csv_exit"] or exit_record["fatal"] is not False:
        exit_problem = (
            f"the UE run did not end through -ExitAfterCsvProfiling or logged a fatal error"
            f" (csv_exit {exit_record['csv_exit']}, fatal {exit_record['fatal']})"
        )
    elif exit_record["material_fallback_lines"] != 0:
        exit_problem = (
            f"the UE log has {exit_record['material_fallback_lines']} line(s) reporting a material without its"
            " usage flag or the default material in its place, so some content did not draw as imported"
        )

    runner_job["csv"] = csv_record
    runner_job["exit"] = exit_record
    runner_job["engine_exit_code"] = engine_code
    runner_job["ok_exit_codes"] = ok_exit_codes
    runner_job_path.write_text(json.dumps(runner_job, indent=2) + "\n", encoding="utf-8")

    code = engine_code
    if code != 0 and code in ok_exit_codes:
        print(f"ue_compare_macos.sh: the UE editor exited with {code}, listed in ok_exit_codes", flush=True)
        code = 0
    if exit_problem and code == 0:
        sys.stderr.write(f"ue_compare_macos.sh: {exit_problem}\n")
        code = 7
    if csv_problem and code == 0:
        sys.stderr.write(f"ue_compare_macos.sh: {csv_problem}\n")
        code = 5
    return code


results: list[dict[str, object]] = []
failed_code = 0
for entry in plan["jobs"]:
    started_at = datetime.datetime.now(datetime.timezone.utc).isoformat()
    print(f"ue_compare_macos: {entry['name']}: {entry['role']} {entry['engine']} {entry['index']}", flush=True)
    job = json.loads(Path(entry["job"]).read_text(encoding="utf-8"))
    deadline = time.time() + busy_wait_s
    busy_retries = 0
    while True:
        code = run_godotnext_job(job) if entry["engine"] == "godotnext" else run_ue_job(job)
        if code != 6 or time.time() > deadline:
            break
        busy_retries += 1
        time.sleep(busy_retry_s)
    results.append({
        "name": entry["name"],
        "role": entry["role"],
        "engine": entry["engine"],
        "index": entry["index"],
        "exit_code": code,
        "busy_retries": busy_retries,
        "started": started_at,
        "finished": datetime.datetime.now(datetime.timezone.utc).isoformat(),
    })
    results_path.write_text(json.dumps(results, indent=2) + "\n", encoding="utf-8")
    if code != 0:
        sys.stderr.write(
            f"ue_compare_macos.sh: job {entry['name']} failed with exit code {code}; results.json lists the runs so far\n"
        )
        failed_code = code
        break

sys.exit(failed_code)
PY

report_dir="$out_dir/report"
report_args=(-m godotnext_metrics.ue_report --compare "$out_dir" --out "$report_dir")
if [[ $judge -eq 1 ]]; then
	report_args+=(--judge)
fi
if ! (cd "$metrics_dir" && "$py_bin" "${report_args[@]}"); then
	echo "ue_compare_macos.sh: the report was refused" >&2
	exit 2
fi
cat "$report_dir/ue_compare_report.md"
exit 0

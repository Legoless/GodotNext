#!/usr/bin/env bash
# Runs res://tests/swrt_trace/swrt_trace_check.tscn (#186) with debug/swrt_trace_readback on, the way its
# override.cfg sets it up: the software tracer checked ray by ray against physics. Two fresh processes: the
# default scene, then "--detail --dense" (the detail froxels with more instances than they can list). With
# readback on, the trace also runs the #259 microbenchmark (the WRC update's software sibling over its
# fixture), so the leak counts cover that path's temporary resources.
#
# Usage:
#   run_swrt_trace_check.sh [--work=<dir>] -- <godot> <godot arguments without a scene>
#
# Writes godotnext/testbed/override.cfg (git ignores it) from tests/swrt_trace/override.cfg, runs Godot and
# removes the file again. It refuses to overwrite an existing override.cfg. Prints one GODOTNEXT_SWRT_TRACE
# line per run with its status and its "ERROR:", "SCRIPT ERROR:", "Invalid Metal usage", "Error detected in",
# "Validation Error" and leak line counts (RenderingDevice's leaked RIDs and ObjectDB's leaked instances at
# exit). Exits non-zero when a run fails or logs any of those lines.
#
# Example on the RTX 5090 machine with the validation layers:
#   godotnext/testbed/tests/swrt_trace/run_swrt_trace_check.sh -- ./bin/godot.linuxbsd.editor.x86_64 \
#     --path godotnext/testbed --rendering-driver vulkan --gpu-validation

set -uo pipefail

# Rendered runs on the M5 Max must not take the desktop's focus (docs/godotnext/fleet.md).
export GODOTNEXT_BACKGROUND="${GODOTNEXT_BACKGROUND:-1}"

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
testbed_dir=$(cd "$script_dir/../.." && pwd)
override="$testbed_dir/override.cfg"

work=""
while [[ $# -gt 0 ]]; do
	case "$1" in
	--work=*) work="${1#--work=}" ;;
	--)
		shift
		break
		;;
	*)
		echo "run_swrt_trace_check.sh: unknown argument '$1'" >&2
		exit 2
		;;
	esac
	shift
done
if [[ $# -eq 0 ]]; then
	echo "run_swrt_trace_check.sh: pass the Godot command after --" >&2
	exit 2
fi
if [[ -e "$override" ]]; then
	echo "run_swrt_trace_check.sh: $override already exists; not overwriting it" >&2
	exit 2
fi
if [[ -z "$work" ]]; then
	work=$(mktemp -d)
fi
mkdir -p "$work"

cp "$script_dir/override.cfg" "$override"
trap 'rm -f "$override"' EXIT

status=0
for run in default detail_dense; do
	log="$work/swrt_trace_$run.log"
	if [[ $run == detail_dense ]]; then
		"$@" res://tests/swrt_trace/swrt_trace_check.tscn -- --detail --dense >"$log" 2>&1
	else
		"$@" res://tests/swrt_trace/swrt_trace_check.tscn >"$log" 2>&1
	fi
	rc=$?
	errors=$(grep -cE '^(SCRIPT )?ERROR' "$log")
	metal=$(grep -c 'Invalid Metal usage' "$log")
	detected=$(grep -c 'Error detected in' "$log")
	validation=$(grep -ci 'Validation Error' "$log")
	leaked=$(grep -cE 'was leaked|were leaked|leaked at exit|Leaked instance' "$log")
	results=$(grep -c '^GODOTNEXT_RESULT' "$log")
	echo "GODOTNEXT_SWRT_TRACE run=$run exit=$rc errors=$errors invalid_metal=$metal error_detected=$detected validation=$validation leaked=$leaked results=$results log=$log"
	grep -m1 '^GODOTNEXT_RESULT' "$log" | cut -c1-400
	if [[ $rc -ne 0 || $errors -ne 0 || $metal -ne 0 || $detected -ne 0 || $validation -ne 0 || $leaked -ne 0 || $results -ne 1 ]]; then
		status=1
	fi
done
exit $status

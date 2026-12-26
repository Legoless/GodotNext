#!/usr/bin/env bash
# Runs res://tests/vsm/facets.tscn (#222): the sun's shadow edge on smooth surfaces made of flat triangles,
# rendered with virtual shadow maps (GODOT_DEV_VSM=1). One fresh process.
#
# Usage:
#   run_vsm_facets_check.sh [--work=<dir>] -- <godot> <godot arguments without a scene>
#
# Prints one GODOTNEXT_VSM_FACETS line with its status and its "ERROR:", "SCRIPT ERROR:", "Invalid Metal
# usage", "Error detected in", "Validation Error" and leak line counts. Exits non-zero when the run fails,
# logs any of those lines or does not print exactly one GODOTNEXT_RESULT line.
#
# Example on the Apple M5 Max:
#   godotnext/testbed/tests/vsm/run_vsm_facets_check.sh -- \
#     ./bin/godot.macos.editor.arm64 --path godotnext/testbed --rendering-driver metal

set -uo pipefail

# Rendered runs on the M5 Max must not take the desktop's focus (docs/godotnext/fleet.md).
export GODOTNEXT_BACKGROUND="${GODOTNEXT_BACKGROUND:-1}"

work=""
while [[ $# -gt 0 ]]; do
	case "$1" in
	--work=*) work="${1#--work=}" ;;
	--)
		shift
		break
		;;
	*)
		echo "run_vsm_facets_check.sh: unknown argument '$1'" >&2
		exit 2
		;;
	esac
	shift
done
if [[ $# -eq 0 ]]; then
	echo "run_vsm_facets_check.sh: pass the Godot command after --" >&2
	exit 2
fi
if [[ -z "$work" ]]; then
	work=$(mktemp -d)
fi
mkdir -p "$work"

log="$work/vsm_facets.log"
GODOT_DEV_VSM=1 "$@" res://tests/vsm/facets.tscn -- --out="$work" >"$log" 2>&1
rc=$?
errors=$(grep -c '^ERROR' "$log")
script_errors=$(grep -c 'SCRIPT ERROR' "$log")
# The script prints its result once and exits 1 when it fails; a run that never got there has none.
results=$(grep -c '^GODOTNEXT_RESULT' "$log")
metal=$(grep -c 'Invalid Metal usage' "$log")
detected=$(grep -c 'Error detected in' "$log")
validation=$(grep -ci 'Validation Error' "$log")
leaked=$(grep -cE 'was leaked|were leaked|leaked at exit|Leaked instance' "$log")
echo "GODOTNEXT_VSM_FACETS exit=$rc errors=$errors script_errors=$script_errors invalid_metal=$metal error_detected=$detected validation=$validation leaked=$leaked results=$results log=$log"
grep -m1 '^GODOTNEXT_RESULT' "$log" | cut -c1-1500
[[ $rc -eq 0 && $errors -eq 0 && $script_errors -eq 0 && $metal -eq 0 && $detected -eq 0 && $validation -eq 0 && $leaked -eq 0 && $results -eq 1 ]]

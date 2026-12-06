#!/usr/bin/env bash
# Runs res://tests/vsm/dirty_slice.tscn (#335 steps 4 and 6): the Virtual Shadow Map x Nanite dirty-page slice under
# the debug cap. Two fresh processes with GODOT_DEV_VSM=1, each capping every chain's slice with
# GODOT_DEV_VSM_DIRTY_PAGE_SLICE and passing the same cap as --dirty-page-slice:
# - roots (cap ROOTS_CAP): at least the spot light count and both directional lights' coarsest levels' dirty pages, at
#   most local_dirty_pages minus the highest-index spot map's dirty pages and the higher-index directional light's
#   dirty pages;
# - tier1 (cap TIER1_CAP): from 2 to below the spot light count.
# The scene checks the rules and the 2-page minimum with the per-map dirty counts, that each chain defers pages at the
# cap and that no cull list overflowed, and reports its lit test points per light.
#
# Usage:
#   run_vsm_dirty_slice_check.sh [--work=<dir>] -- <godot> <godot arguments without a scene>
#
# Prints one GODOTNEXT_VSM_DIRTY_SLICE line per run with its status and its "ERROR:", "SCRIPT ERROR:",
# "Invalid Metal usage", "Error detected in", "Validation Error", leak and GODOT_DEV_VSM_DIRTY_PAGE_SLICE line counts.
# Exits non-zero when a run fails, logs any of the error lines, does not print exactly one GODOTNEXT_RESULT line or
# does not print the GODOT_DEV_VSM_DIRTY_PAGE_SLICE line once (a build without DEBUG_ENABLED ignores the variable).
#
# Example on Linux Vulkan:
#   godotnext/testbed/tests/vsm/run_vsm_dirty_slice_check.sh -- \
#     ./bin/godot.linuxbsd.editor.x86_64 --path godotnext/testbed --rendering-driver vulkan --gpu-validation

set -uo pipefail

# Rendered runs on the M5 Max must not take the desktop's focus (docs/godotnext/fleet.md).
export GODOTNEXT_BACKGROUND="${GODOTNEXT_BACKGROUND:-1}"

ROOTS_CAP=48
TIER1_CAP=8

work=""
while [[ $# -gt 0 ]]; do
	case "$1" in
	--work=*) work="${1#--work=}" ;;
	--)
		shift
		break
		;;
	*)
		echo "run_vsm_dirty_slice_check.sh: unknown argument '$1'" >&2
		exit 2
		;;
	esac
	shift
done
if [[ $# -eq 0 ]]; then
	echo "run_vsm_dirty_slice_check.sh: pass the Godot command after --" >&2
	exit 2
fi
if [[ -z "$work" ]]; then
	work=$(mktemp -d)
fi
mkdir -p "$work"

status=0
for run_kind in roots tier1; do
	log="$work/vsm_dirty_slice_$run_kind.log"
	case $run_kind in
	roots) cap=$ROOTS_CAP ;;
	tier1) cap=$TIER1_CAP ;;
	esac
	GODOT_DEV_VSM=1 GODOT_DEV_VSM_DIRTY_PAGE_SLICE=$cap "$@" res://tests/vsm/dirty_slice.tscn -- --run=$run_kind --dirty-page-slice=$cap >"$log" 2>&1
	rc=$?
	errors=$(grep -c '^ERROR' "$log")
	script_errors=$(grep -c 'SCRIPT ERROR' "$log")
	# The script prints its result once and exits 1 when it fails; a run that never got there has none.
	results=$(grep -c '^GODOTNEXT_RESULT' "$log")
	metal=$(grep -c 'Invalid Metal usage' "$log")
	detected=$(grep -c 'Error detected in' "$log")
	validation=$(grep -ci 'Validation Error' "$log")
	leaked=$(grep -cE 'was leaked|were leaked|leaked at exit|Leaked instance' "$log")
	cap_line=$(grep -c "GODOT_DEV_VSM_DIRTY_PAGE_SLICE is set: each NextGeo shadow chain rasterizes at most $cap dirty pages per view" "$log")
	echo "GODOTNEXT_VSM_DIRTY_SLICE run=$run_kind cap=$cap exit=$rc errors=$errors script_errors=$script_errors invalid_metal=$metal error_detected=$detected validation=$validation leaked=$leaked cap_line=$cap_line results=$results log=$log"
	grep -m1 '^GODOTNEXT_RESULT' "$log" | cut -c1-600
	if [[ $rc -ne 0 || $errors -ne 0 || $script_errors -ne 0 || $metal -ne 0 || $detected -ne 0 || $validation -ne 0 || $leaked -ne 0 || $results -ne 1 || $cap_line -ne 1 ]]; then
		status=1
	fi
done
exit $status

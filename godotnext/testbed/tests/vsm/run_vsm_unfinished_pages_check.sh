#!/usr/bin/env bash
# Runs res://tests/vsm/unfinished_pages.tscn: pages the NextGeo shadow cull cannot finish in one view get their old
# depth back. One fresh process with virtual shadow maps (GODOT_DEV_VSM=1) and the cull's node, group and cluster lists
# capped at CULL_CAPACITY entries (GODOT_DEV_VSM_CULL_CAPACITY and --cull-capacity). One sheet of casters fits the
# lists; a burst of 1,000 more in the same place does not. The scene sets nanite_retry_rounds to 0. It fails on a build
# without the restore, for the reasons the scene's script lists.
#
# Usage:
#   run_vsm_unfinished_pages_check.sh [--work=<dir>] -- <godot> <godot arguments without a scene>
#
# Prints one GODOTNEXT_VSM_UNFINISHED_PAGES line with its status and its "ERROR:", "SCRIPT ERROR:", "Invalid Metal
# usage", "Error detected in", "Validation Error", leak and override line counts. Exits non-zero when the run fails,
# logs any of the error lines, does not print exactly one GODOTNEXT_RESULT line or does not print the override's line
# once (override_line=1; a build without DEBUG_ENABLED ignores the variable). Views before, in and after the bursts are
# saved to the work directory as PNG.
#
# Example on the Apple M5 Max:
#   godotnext/testbed/tests/vsm/run_vsm_unfinished_pages_check.sh -- \
#     ./bin/godot.macos.editor.arm64 --path godotnext/testbed --rendering-driver metal

set -uo pipefail

# Rendered runs on the M5 Max must not take the desktop's focus (docs/godotnext/fleet.md).
export GODOTNEXT_BACKGROUND="${GODOTNEXT_BACKGROUND:-1}"

CULL_CAPACITY=4096

work=""
while [[ $# -gt 0 ]]; do
	case "$1" in
	--work=*) work="${1#--work=}" ;;
	--)
		shift
		break
		;;
	*)
		echo "run_vsm_unfinished_pages_check.sh: unknown argument '$1'" >&2
		exit 2
		;;
	esac
	shift
done
if [[ $# -eq 0 ]]; then
	echo "run_vsm_unfinished_pages_check.sh: pass the Godot command after --" >&2
	exit 2
fi
if [[ -z "$work" ]]; then
	work=$(mktemp -d)
fi
mkdir -p "$work"

log="$work/vsm_unfinished_pages.log"
env -u GODOT_DEV_VSM_DIRTY_PAGE_SLICE -u GODOT_DEV_VSM_PAIR_CAPACITY -u GODOT_DEV_VSM_RETRY_ROUNDS GODOT_DEV_VSM=1 GODOT_DEV_VSM_CULL_CAPACITY=$CULL_CAPACITY "$@" res://tests/vsm/unfinished_pages.tscn -- --cull-capacity=$CULL_CAPACITY --out="$work" >"$log" 2>&1
rc=$?
errors=$(grep -c '^ERROR' "$log")
script_errors=$(grep -c 'SCRIPT ERROR' "$log")
# The script prints its result once and exits 1 when it fails; a run that never got there has none.
results=$(grep -c '^GODOTNEXT_RESULT' "$log")
metal=$(grep -c 'Invalid Metal usage' "$log")
detected=$(grep -c 'Error detected in' "$log")
validation=$(grep -ci 'Validation Error' "$log")
leaked=$(grep -cE 'was leaked|were leaked|leaked at exit|Leaked instance' "$log")
override_line=$(grep -c "GODOT_DEV_VSM_CULL_CAPACITY is set: the NextGeo shadow cull holds at most $CULL_CAPACITY nodes, groups and clusters per list" "$log")
echo "GODOTNEXT_VSM_UNFINISHED_PAGES exit=$rc errors=$errors script_errors=$script_errors invalid_metal=$metal error_detected=$detected validation=$validation leaked=$leaked override_line=$override_line results=$results log=$log"
grep -m1 '^GODOTNEXT_RESULT' "$log" | cut -c1-2500
[[ $rc -eq 0 && $errors -eq 0 && $script_errors -eq 0 && $metal -eq 0 && $detected -eq 0 && $validation -eq 0 && $leaked -eq 0 && $override_line -eq 1 && $results -eq 1 ]]

#!/usr/bin/env bash
# Runs #336's stress case: cull-list overflows that leave Virtual Shadow Map pages partly rendered. Three fresh
# processes with GODOT_DEV_VSM=1, each with the other runs' override variables unset:
# - nanite: res://tests/vsm/nanite.tscn with the NextGeo shadow cull's node, group and cluster lists capped at
#   CULL_CAPACITY entries (GODOT_DEV_VSM_CULL_CAPACITY and --cull-capacity): for each light kind the cull must overflow
#   and mark partly rendered pages (overflow and partial_pages above 0), and VSM_DEFER clears no marker
#   (partial_deferred 0: nothing else casts);
# - non_nanite: res://tests/vsm/non_nanite.tscn with a 4,096-pair list (GODOT_DEV_VSM_PAIR_CAPACITY=4096 --overflow=true):
#   the list overflows, the dropped pairs' pages are marked and drawn again, the run's dropped_pairs_total and
#   partial_pages_total are above 0, and partial_pages_total is at most the pages its captures marked;
# - deferred: res://tests/vsm/dirty_slice.tscn --run=tier1 with every NextGeo chain's slice capped at DEFER_SLICE dirty
#   pages (GODOT_DEV_VSM_DIRTY_PAGE_SLICE and --dirty-page-slice) and a DEFER_PAIR_CAPACITY-pair non-Nanite list
#   (GODOT_DEV_VSM_PAIR_CAPACITY, --partial-deferred=true): once the NextGeo casters defer pages, the floor starts
#   casting, the non-Nanite overflow marks pages partly rendered and VSM_DEFER must clear the marker on the ones it
#   defers (partial_deferred 0 before, above 0 after and at most partial_pages_total).
# The nanite and non_nanite runs record which samples in shadow read lit while pages are partly rendered; occlusion is
# not checked yet.
# The routed-draw overflow site (vsm_write_routed_draw() in vsm_instance_cull.glsl) has no runtime check yet: no override
# lowers the routed-draw capacity, which keeps its buffer's size (at least 262,144 draws, more than these scenes route),
# so only a doctest pins its marking.
#
# Usage:
#   run_vsm_partial_pages_check.sh [--work=<dir>] -- <godot> <godot arguments without a scene>
#
# Prints one GODOTNEXT_VSM_PARTIAL_PAGES line per run with its status and its "ERROR:", "SCRIPT ERROR:",
# "Invalid Metal usage", "Error detected in", "Validation Error", leak and override line counts. Exits non-zero when a
# run fails, logs any of the error lines, does not print exactly one GODOTNEXT_RESULT line or does not print each of its
# overrides' lines once (override_line=1; a build without DEBUG_ENABLED ignores the variables).
#
# Example on Linux Vulkan:
#   godotnext/testbed/tests/vsm/run_vsm_partial_pages_check.sh -- \
#     ./bin/godot.linuxbsd.editor.x86_64 --path godotnext/testbed --rendering-driver vulkan --gpu-validation

set -uo pipefail

# Rendered runs on the M5 Max must not take the desktop's focus (docs/godotnext/fleet.md).
export GODOTNEXT_BACKGROUND="${GODOTNEXT_BACKGROUND:-1}"

CULL_CAPACITY=16
RETRY_ABSORB_CAPACITY=32
PAIR_CAPACITY=4096
DEFER_SLICE=8
DEFER_PAIR_CAPACITY=64

work=""
while [[ $# -gt 0 ]]; do
	case "$1" in
	--work=*) work="${1#--work=}" ;;
	--)
		shift
		break
		;;
	*)
		echo "run_vsm_partial_pages_check.sh: unknown argument '$1'" >&2
		exit 2
		;;
	esac
	shift
done
if [[ $# -eq 0 ]]; then
	echo "run_vsm_partial_pages_check.sh: pass the Godot command after --" >&2
	exit 2
fi
if [[ -z "$work" ]]; then
	work=$(mktemp -d)
fi
mkdir -p "$work"

status=0
for run_kind in nanite nanite_retry nanite_retry_off non_nanite deferred; do
	log="$work/vsm_partial_pages_$run_kind.log"
	case $run_kind in
	nanite)
		env -u GODOT_DEV_VSM_DIRTY_PAGE_SLICE -u GODOT_DEV_VSM_PAIR_CAPACITY -u GODOT_DEV_VSM_RETRY_ROUNDS GODOT_DEV_VSM=1 GODOT_DEV_VSM_CULL_CAPACITY=$CULL_CAPACITY "$@" res://tests/vsm/nanite.tscn -- --shadows=vsm --cull-capacity=$CULL_CAPACITY >"$log" 2>&1
		rc=$?
		override_line=$(grep -c "GODOT_DEV_VSM_CULL_CAPACITY is set: the NextGeo shadow cull holds at most $CULL_CAPACITY nodes, groups and clusters per list" "$log")
		;;
	nanite_retry)
		env -u GODOT_DEV_VSM_DIRTY_PAGE_SLICE -u GODOT_DEV_VSM_PAIR_CAPACITY -u GODOT_DEV_VSM_RETRY_ROUNDS GODOT_DEV_VSM=1 GODOT_DEV_VSM_CULL_CAPACITY=$RETRY_ABSORB_CAPACITY "$@" res://tests/vsm/nanite.tscn -- --shadows=vsm --cull-capacity=$RETRY_ABSORB_CAPACITY --expect-retry-absorb=true >"$log" 2>&1
		rc=$?
		override_line=$(grep -c "GODOT_DEV_VSM_CULL_CAPACITY is set: the NextGeo shadow cull holds at most $RETRY_ABSORB_CAPACITY nodes, groups and clusters per list" "$log")
		;;
	nanite_retry_off)
		env -u GODOT_DEV_VSM_DIRTY_PAGE_SLICE -u GODOT_DEV_VSM_PAIR_CAPACITY GODOT_DEV_VSM=1 GODOT_DEV_VSM_CULL_CAPACITY=$RETRY_ABSORB_CAPACITY GODOT_DEV_VSM_RETRY_ROUNDS=0 "$@" res://tests/vsm/nanite.tscn -- --shadows=vsm --cull-capacity=$RETRY_ABSORB_CAPACITY >"$log" 2>&1
		rc=$?
		cap_line=$(grep -c "GODOT_DEV_VSM_CULL_CAPACITY is set: the NextGeo shadow cull holds at most $RETRY_ABSORB_CAPACITY nodes, groups and clusters per list" "$log")
		retry_line=$(grep -c "GODOT_DEV_VSM_RETRY_ROUNDS is set: NextGeo shadow overflow recovery runs at most 0 retry rounds per chain" "$log")
		override_line=0
		if [[ $cap_line -eq 1 && $retry_line -eq 1 ]]; then
			override_line=1
		fi
		;;
	non_nanite)
		env -u GODOT_DEV_VSM_CULL_CAPACITY -u GODOT_DEV_VSM_DIRTY_PAGE_SLICE GODOT_DEV_VSM=1 GODOT_DEV_VSM_PAIR_CAPACITY=$PAIR_CAPACITY "$@" res://tests/vsm/non_nanite.tscn -- --expect-active=true --overflow=true >"$log" 2>&1
		rc=$?
		override_line=$(grep -c "GODOT_DEV_VSM_PAIR_CAPACITY is set: the non-Nanite pair list starts at $PAIR_CAPACITY pairs" "$log")
		;;
	deferred)
		env -u GODOT_DEV_VSM_CULL_CAPACITY GODOT_DEV_VSM=1 GODOT_DEV_VSM_PAIR_CAPACITY=$DEFER_PAIR_CAPACITY GODOT_DEV_VSM_DIRTY_PAGE_SLICE=$DEFER_SLICE "$@" res://tests/vsm/dirty_slice.tscn -- --run=tier1 --dirty-page-slice=$DEFER_SLICE --partial-deferred=true >"$log" 2>&1
		rc=$?
		pair_line=$(grep -c "GODOT_DEV_VSM_PAIR_CAPACITY is set: the non-Nanite pair list starts at $DEFER_PAIR_CAPACITY pairs" "$log")
		slice_line=$(grep -c "GODOT_DEV_VSM_DIRTY_PAGE_SLICE is set: each NextGeo shadow chain rasterizes at most $DEFER_SLICE dirty pages per view" "$log")
		override_line=0
		if [[ $pair_line -eq 1 && $slice_line -eq 1 ]]; then
			override_line=1
		fi
		;;
	esac
	errors=$(grep -c '^ERROR' "$log")
	script_errors=$(grep -c 'SCRIPT ERROR' "$log")
	# The scripts print their result once and exit 1 when they fail; a run that never got there has none.
	results=$(grep -c '^GODOTNEXT_RESULT' "$log")
	metal=$(grep -c 'Invalid Metal usage' "$log")
	detected=$(grep -c 'Error detected in' "$log")
	validation=$(grep -ci 'Validation Error' "$log")
	leaked=$(grep -cE 'was leaked|were leaked|leaked at exit|Leaked instance' "$log")
	echo "GODOTNEXT_VSM_PARTIAL_PAGES run=$run_kind exit=$rc errors=$errors script_errors=$script_errors invalid_metal=$metal error_detected=$detected validation=$validation leaked=$leaked override_line=$override_line results=$results log=$log"
	grep -m1 '^GODOTNEXT_RESULT' "$log" | cut -c1-600
	if [[ $rc -ne 0 || $errors -ne 0 || $script_errors -ne 0 || $metal -ne 0 || $detected -ne 0 || $validation -ne 0 || $leaked -ne 0 || $results -ne 1 || $override_line -ne 1 ]]; then
		status=1
	fi
done
exit $status

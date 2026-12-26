#!/usr/bin/env bash
# Runs res://tests/bounce_strength/bounce_strength_check.tscn: how the light of surfaces and that of the sky follow
# Environment.nextgi_bounce_strength, once per way of lighting a ray's hit.
#
# Usage:
#   run_bounce_strength_check.sh [hit_lighting|surface_cache|software|all] -- <godot> <godot arguments without a scene>

set -euo pipefail

export GODOTNEXT_BACKGROUND="${GODOTNEXT_BACKGROUND:-1}"

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
testbed_dir=$(cd "$script_dir/../.." && pwd)
override="$testbed_dir/override.cfg"

modes="${1:-}"
if [[ "$modes" != "--" ]]; then
	shift || true
else
	modes=all
fi
if [[ "${1:-}" != "--" ]]; then
	echo "run_bounce_strength_check.sh: pass the Godot command after --" >&2
	exit 2
fi
shift
case "$modes" in
	all) modes="hit_lighting surface_cache software" ;;
	hit_lighting | surface_cache | software) ;;
	*)
		echo "run_bounce_strength_check.sh: unknown mode $modes" >&2
		exit 2
		;;
esac
if [[ -e "$override" ]]; then
	echo "run_bounce_strength_check.sh: $override already exists; not overwriting it" >&2
	exit 2
fi

log=$(mktemp)
cleanup() {
	rm -f "$override" "$log"
}
trap cleanup EXIT

failed=0
for mode in $modes; do
	hardware=0
	hit_lighting=true
	ray_lighting_mode=1
	export GODOTNEXT_BOUNCE_TIER=HWRT
	if [[ "$mode" == surface_cache ]]; then
		hit_lighting=false
		ray_lighting_mode=0
	elif [[ "$mode" == software ]]; then
		hardware=1
		hit_lighting=false
		ray_lighting_mode=0
		export GODOTNEXT_BOUNCE_TIER=SWRT
	fi
	export GODOTNEXT_BOUNCE_HIT_LIGHTING=$hit_lighting
	cat >"$override" <<CFG
[application]

config/use_custom_user_dir=true
config/custom_user_dir_name="godotnext-bounce-strength"

[rendering]

global_illumination/nextgi/enabled=true
global_illumination/nextgi/hardware_ray_tracing=$hardware
global_illumination/nextgi/hardware_ray_tracing.macos=$hardware
global_illumination/nextgi/quality=3
global_illumination/nextgi/ray_lighting_mode=$ray_lighting_mode
global_illumination/nextgi/hit_lighting_gi=$hit_lighting
raytracing/metal_ray_shaders=$hit_lighting
CFG
	set +e
	"$@" res://tests/bounce_strength/bounce_strength_check.tscn 2>&1 | tee "$log"
	status=${PIPESTATUS[0]}
	set -e
	result=$(grep -m1 '^GODOTNEXT_RESULT ' "$log" || true)
	errors=$(grep -c 'ERROR:' "$log" || true)
	validation=$(grep -ci 'Validation Error' "$log" || true)
	metal_usage=$(grep -c 'Invalid Metal usage' "$log" || true)
	metal_shader=$(grep -c 'Error detected in' "$log" || true)
	echo "GODOTNEXT_BOUNCE_STRENGTH_LOG {\"mode\":\"$mode\",\"errors\":$errors,\"validation_errors\":$validation,\"invalid_metal_usage\":$metal_usage,\"shader_validation\":$metal_shader,\"status\":$status}"
	if [[ "$result" != *'"pass":true'* || "$status" -ne 0 ]]; then
		echo "run_bounce_strength_check.sh: the check did not pass with $mode" >&2
		failed=1
	fi
	if [[ "$errors" -ne 0 || "$validation" -ne 0 || "$metal_usage" -ne 0 || "$metal_shader" -ne 0 ]]; then
		echo "run_bounce_strength_check.sh: the $mode run logged errors or validation lines; the bar is 0" >&2
		failed=1
	fi
done
exit "$failed"

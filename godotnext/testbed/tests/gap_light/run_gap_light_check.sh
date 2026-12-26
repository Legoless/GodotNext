#!/usr/bin/env bash
# Runs res://tests/gap_light/gap_light_check.tscn: the hardware tier's sky light in narrow gaps against the path tracer.
#
# Usage:
#   run_gap_light_check.sh -- <godot> <godot arguments without a scene>

set -euo pipefail

export GODOTNEXT_BACKGROUND="${GODOTNEXT_BACKGROUND:-1}"

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
testbed_dir=$(cd "$script_dir/../.." && pwd)
override="$testbed_dir/override.cfg"

if [[ "${1:-}" != "--" ]]; then
	echo "run_gap_light_check.sh: pass the Godot command after --" >&2
	exit 2
fi
shift
if [[ -e "$override" ]]; then
	echo "run_gap_light_check.sh: $override already exists; not overwriting it" >&2
	exit 2
fi

log=$(mktemp)
cleanup() {
	rm -f "$override" "$log"
}
trap cleanup EXIT

cat >"$override" <<CFG
[application]

config/use_custom_user_dir=true
config/custom_user_dir_name="godotnext-gap-light"

[rendering]

global_illumination/nextgi/enabled=true
global_illumination/nextgi/hardware_ray_tracing=0
global_illumination/nextgi/hardware_ray_tracing.macos=0
global_illumination/nextgi/quality=3
global_illumination/nextgi/ray_lighting_mode=1
global_illumination/nextgi/hit_lighting_gi=true
raytracing/metal_ray_shaders=true
CFG

set +e
"$@" res://tests/gap_light/gap_light_check.tscn 2>&1 | tee "$log"
status=${PIPESTATUS[0]}
set -e

result=$(grep -m1 '^GODOTNEXT_RESULT ' "$log" || true)
errors=$(grep -c 'ERROR:' "$log" || true)
validation=$(grep -ci 'Validation Error' "$log" || true)
metal_usage=$(grep -c 'Invalid Metal usage' "$log" || true)
metal_shader=$(grep -c 'Error detected in' "$log" || true)
echo "GODOTNEXT_GAP_LIGHT_LOG {\"errors\":$errors,\"validation_errors\":$validation,\"invalid_metal_usage\":$metal_usage,\"shader_validation\":$metal_shader,\"status\":$status}"
if [[ "$result" != *'"pass":true'* ]]; then
	echo "run_gap_light_check.sh: the gap light check did not pass" >&2
	exit 1
fi
if [[ "$status" -ne 0 ]]; then
	exit "$status"
fi
if [[ "$errors" -ne 0 || "$validation" -ne 0 || "$metal_usage" -ne 0 || "$metal_shader" -ne 0 ]]; then
	echo "run_gap_light_check.sh: the run logged errors or validation lines; the bar is 0" >&2
	exit 1
fi

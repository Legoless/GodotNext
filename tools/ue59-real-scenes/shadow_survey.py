"""Read public shadow properties from a live UE game world during a private camera capture.

Call export_world(unreal, world, directory) after streaming settles, once per
camera. No assets are edited. The destination must be a new private directory.
Transforms are world-space centimetres, quaternion XYZW, then scale XYZ, in
the same binary format as the original placement survey.
"""

import json
import struct
from pathlib import Path

TRANSFORM = struct.Struct("<3d7f")
SHADOW_FIELDS = (
    "cast_shadow cast_hidden_shadow cast_dynamic_shadow cast_static_shadow "
    "cast_shadow_as_two_sided affect_distance_field_lighting render_in_main_pass "
    "hidden_in_game visible visible_in_ray_tracing"
).split()
SUN_FIELDS = (
    "light_function_material light_function_scale light_function_fade_distance "
    "disabled_brightness contact_shadow_length contact_shadow_length_in_ws "
    "contact_shadow_casting_intensity contact_shadow_non_casting_intensity "
    "dynamic_shadow_distance_movable_light distance_field_shadow_distance "
    "use_ray_traced_distance_field_shadows far_shadow_cascade_count "
    "cast_raytraced_shadow cast_ray_traced_shadows cast_shadows cast_cloud_shadows "
    "light_source_angle shadow_bias shadow_slope_bias indirect_lighting_intensity"
).split()


def _xyz(value):
    return [float(value.x), float(value.y), float(value.z)]


def _properties(obj, fields):
    # A missing property is different from an available, unassigned material.
    values = {}
    for key in fields:
        try:
            value = obj.get_editor_property(key)
        except Exception:
            continue
        if hasattr(value, "get_path_name"):
            value = value.get_path_name()
        elif all(hasattr(value, axis) for axis in "xyz"):
            value = _xyz(value)
        elif value is not None and not isinstance(value, (bool, int, float, str)):
            value = str(value)
        values[key] = value
    return values


def _pack(transform):
    if isinstance(transform, tuple):
        transform = next(t for t in transform if hasattr(t, "rotation"))
    location = transform.translation if hasattr(transform, "translation") else transform.location
    rotation = transform.rotation
    scale = transform.scale3d if hasattr(transform, "scale3d") else transform.scale_3d
    return TRANSFORM.pack(*_xyz(location), *_xyz(rotation), rotation.w, *_xyz(scale))


def _component(ue, component, owner, stream):
    instanced = isinstance(component, ue.InstancedStaticMeshComponent)
    count = component.get_instance_count() if instanced else 1
    center, extent, _ = ue.SystemLibrary.get_component_bounds(component)
    row = {
        "path": component.get_path_name(),
        "kind": component.get_class().get_name(),
        "actor": owner.get_class().get_name(),
        "owner_hidden": _properties(owner, ["hidden"]).get("hidden"),
        "is_visible": component.is_visible(),
        "center": _xyz(center),
        "extent": _xyz(extent),
        "begin": stream.tell() // TRANSFORM.size,
        "count": count,
        **_properties(component, SHADOW_FIELDS),
    }
    if isinstance(component, ue.StaticMeshComponent):
        row.update(_properties(component, ["static_mesh"]))
        row["mats"] = [
            material.get_name() if material else None
            for material in (component.get_material(i) for i in range(component.get_num_materials()))
        ]
    if instanced:
        for i in range(count):
            stream.write(_pack(component.get_instance_transform(i, True)))
    else:
        stream.write(_pack(component.get_world_transform()))
    return row


def export_world(ue, world, directory):
    """Include hidden, non-static, instanced and HLOD primitives without a mesh allowlist."""
    directory = Path(directory)
    directory.mkdir(mode=0o700, exist_ok=False)
    report = {"world": world.get_name(), "lights": [], "components": 0, "transforms": 0, "errors": []}
    for light in ue.ObjectIterator(ue.DirectionalLightComponent):
        owner = light.get_owner()
        if owner and owner.get_world() == world:
            report["lights"].append({
                "path": light.get_path_name(),
                "direction": _xyz(light.get_forward_vector()),
                "is_visible": light.is_visible(),
                **_properties(light, SUN_FIELDS),
            })
    with (directory / "placement.bin").open("xb") as stream, (directory / "groups.jsonl").open("x") as groups:
        for component in ue.ObjectIterator(ue.PrimitiveComponent):
            owner = component.get_owner()
            if not owner or owner.get_world() != world:
                continue
            offset = stream.tell()
            try:
                row = _component(ue, component, owner, stream)
                groups.write(json.dumps(row, allow_nan=False, separators=(",", ":")) + "\n")
            except Exception as error:
                stream.seek(offset)
                stream.truncate()
                report["errors"].append([component.get_path_name(), str(error)])
                if len(report["errors"]) >= 20:
                    break
                continue
            report["components"] += 1
            report["transforms"] += row["count"]
    (directory / "summary.json").write_text(json.dumps(report, indent=2, allow_nan=False))
    if report["errors"] or not report["lights"] or not report["transforms"]:
        raise RuntimeError("Incomplete shadow survey. Inspect summary.json in the capture directory.")
    return report

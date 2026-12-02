"""Unified UE 5.9 vs. GodotNext GPU timing group definitions (#310).

Shared by ``run_real_scenes_compare.py``, ``build_comparison_viewer.py``, and
``build_comparison_viewer_4k.py`` so every comparison report and viewer aggregates
the exact same columns.

Every ``nextgi_`` and ``vsm_`` column is listed explicitly (no prefix wildcards)
so end-marker spans (``after_*_ms`` and legacy ``*_2_ms``), post-block boundary
stamps (``post_vsm_ms``, ``nextgi_post_ms``), and unrelated passes are never
absorbed by accident.

Open mapping confirmations tracked in #228 and #229:
- Whether UE's ``GPU/NaniteBasePass`` includes lighting comparable to Stage B's
  Forward+ light loop.
- Whether UE's ``GPU/ShadowProjection`` holds SMRT comparable to GodotNext's
  Forward+ SMRT loop (sized separately by the report-only ``--smrt-off`` run).
- Whether ``nextgi_rt_shadows_ms`` and ``nextgi_front_layer_*_ms`` belong in the
  Lumen comparison group.
- Whether the non-VSM ``nextgeo_shadow_cull_ms`` / ``nextgeo_shadow_raster_ms``
  spans belong against UE's VSM group.
"""

from __future__ import annotations

import configparser
import statistics
from collections.abc import Iterable, Mapping
from pathlib import Path
from typing import Any

UE_GROUPS: dict[str, tuple[str, ...]] = {
    "whole_frame_gpu": ("GPUTime",),
    "lumen_total": (
        "GPU/RayTracingScene",
        "GPU/LumenSceneUpdate",
        "GPU/UpdateLumenSceneBuffers",
        "GPU/LumenSceneLighting",
        "GPU/LumenScreenProbeGather",
        "GPU/LumenReflections",
    ),
    "nanite_visbuffer": ("GPU/NaniteVisBuffer",),
    "nanite_basepass": ("GPU/NaniteBasePass",),
    "vsm_total": ("GPU/ShadowDepths", "GPU/ShadowProjection"),
}

# Explicit GodotNext NextGI columns. Excludes ``nextgi_as_builds_ms`` (amortized
# line 1b), ``nextgi_post_ms`` (reference / path tracer / verification checks),
# and ``after_nextgi_ms`` / legacy ``nextgi_2_ms`` (work after ``< NextGI``).
# Keeps ``compaction_copy_ms`` and ``skinned_refit_ms`` explicitly.
NEXTGI_COLUMNS: tuple[str, ...] = (
    "nextgi_ms",
    "nextgi_src_capture_ms",
    "nextgi_as_updates_ms",
    "skinned_refit_ms",
    "compaction_copy_ms",
    "nextgi_src_relight_ms",
    "nextgi_src_relight_relight_ms",
    "nextgi_src_relight_voxel_lighting_ms",
    "nextgi_wrc_update_ms",
    "nextgi_wrc_update_trace_ms",
    "nextgi_wrc_update_project_ms",
    "nextgi_wrc_update_translucency_mark_ms",
    "nextgi_wrc_update_translucency_trace_ms",
    "nextgi_wrc_update_translucency_project_ms",
    "nextgi_wrc_update_translucency_volume_ms",
    "nextgi_screen_traces_ms",
    "nextgi_diffuse_gather_ms",
    "nextgi_diffuse_gather_anchor_ms",
    "nextgi_diffuse_gather_trace_ms",
    "nextgi_diffuse_gather_clamp_ms",
    "nextgi_diffuse_gather_feedback_ms",
    "nextgi_diffuse_gather_coverage_ms",
    "nextgi_diffuse_gather_probe_denoise_ms",
    "nextgi_diffuse_gather_reflection_trace_ms",
    "nextgi_diffuse_gather_far_field_ms",
    "nextgi_diffuse_gather_specular_denoise_ms",
    "nextgi_hit_sort_ms",
    "nextgi_hit_lighting_ms",
    "nextgi_hit_lighting_gi_ms",
    "nextgi_reflection_traces_ms",
    "nextgi_integration_ms",
    "nextgi_integration_integrate_ms",
    "nextgi_integration_stabilize_ms",
    "nextgi_integration_ambient_mipmaps_ms",
    "nextgi_denoise_ms",
    # Standalone RT shadows and front-layer reflections: mapping against UE's
    # Lumen group is to confirm in #228 and #229.
    "nextgi_rt_shadows_ms",
    "nextgi_front_layer_ms",
    "nextgi_front_layer_reflection_trace_ms",
    "nextgi_front_layer_far_field_ms",
    "nextgi_front_layer_specular_denoise_ms",
    # Software-tier internal stamps.
    "nextgi_sdf_detail_froxels_ms",
    "nextgi_sdf_trace_ms",
    "nextgi_sdf_shadow_ms",
)

NEXTGEO_CULL_RASTER_COLUMNS: tuple[str, ...] = (
    "nextgeo_instance_cull_ms",
    "nextgeo_bvh_ms",
    "nextgeo_cluster_cull_ms",
    "nextgeo_raster_p1_ms",
    "nextgeo_hiz_ms",
    "nextgeo_phase2_cull_ms",
    "nextgeo_raster_p2_ms",
)

NEXTGEO_RESOLVE_CLASSIFY_COLUMNS: tuple[str, ...] = ("nextgeo_resolve_classify_ms",)
NEXTGEO_SHADING_BINS_COLUMNS: tuple[str, ...] = ("nextgeo_shading_bins_ms",)
NEXTGEO_STAGE_A_COLUMNS: tuple[str, ...] = ("nextgeo_stage_a_ms",)
NEXTGEO_STAGE_B_COLUMNS: tuple[str, ...] = ("nextgeo_stage_b_ms",)
NEXTGEO_RESOLVE_COLUMNS: tuple[str, ...] = (
    *NEXTGEO_RESOLVE_CLASSIFY_COLUMNS,
    *NEXTGEO_SHADING_BINS_COLUMNS,
    *NEXTGEO_STAGE_A_COLUMNS,
    *NEXTGEO_STAGE_B_COLUMNS,
)

# Explicit GodotNext VSM columns. Excludes ``post_vsm_ms``,
# ``after_nextgeo_shadow_cull_ms``, ``after_nextgeo_shadow_raster_ms``, and
# legacy ``nextgeo_shadow_*_2_ms`` end-marker spans.
VSM_COLUMNS: tuple[str, ...] = (
    "vsm_page_marking_ms",
    "vsm_page_marking_invalidate_ms",
    "vsm_page_marking_mark_ms",
    "vsm_page_marking_allocate_ms",
    "vsm_page_marking_clear_ms",
    "vsm_shadow_mask_ms",
    "vsm_non_nanite_raster_ms",
    "vsm_nanite_raster_ms",
    "vsm_nanite_raster_dir_seed_ms",
    "vsm_nanite_raster_dir_bvh_ms",
    "vsm_nanite_raster_dir_cluster_cull_ms",
    "vsm_nanite_raster_dir_sw_raster_ms",
    "vsm_nanite_raster_dir_hw_raster_ms",
    "vsm_nanite_raster_dir_bins_ms",
    "vsm_nanite_raster_dir_voxels_ms",
    "vsm_nanite_raster_local_seed_ms",
    "vsm_nanite_raster_local_bvh_ms",
    "vsm_nanite_raster_local_cluster_cull_ms",
    "vsm_nanite_raster_local_sw_raster_ms",
    "vsm_nanite_raster_local_hw_raster_ms",
    "vsm_nanite_raster_local_bins_ms",
    "vsm_nanite_raster_local_voxels_ms",
    "vsm_nanite_raster_hi_z_ms",
    # NextGeo shadow-map spans (mapping against UE VSM to confirm in #228/#229).
    "nextgeo_shadow_cull_ms",
    "nextgeo_shadow_raster_ms",
)

GN_GROUPS: dict[str, tuple[str, ...] | None] = {
    # None means every timing pass column except ``frame`` and ``wall_ms``.
    "whole_frame_gpu": None,
    "nextgi_total": NEXTGI_COLUMNS,
    "nextgeo_cull_raster": NEXTGEO_CULL_RASTER_COLUMNS,
    "nextgeo_resolve_classify": NEXTGEO_RESOLVE_CLASSIFY_COLUMNS,
    "nextgeo_shading_bins": NEXTGEO_SHADING_BINS_COLUMNS,
    "nextgeo_stage_a": NEXTGEO_STAGE_A_COLUMNS,
    "nextgeo_stage_b": NEXTGEO_STAGE_B_COLUMNS,
    "nextgeo_resolve": NEXTGEO_RESOLVE_COLUMNS,
    "vsm_total": VSM_COLUMNS,
}

# Pairs compared against UE 5.9 groups (None means GodotNext-only breakdown line).
COMPARISON_PAIRS: tuple[tuple[str, str | None], ...] = (
    ("whole_frame_gpu", "whole_frame_gpu"),
    ("nextgi_total", "lumen_total"),
    ("nextgeo_cull_raster", "nanite_visbuffer"),
    ("nextgeo_resolve", "nanite_basepass"),
    ("nextgeo_resolve_classify", None),
    ("nextgeo_shading_bins", None),
    ("nextgeo_stage_a", None),
    ("nextgeo_stage_b", None),
    ("vsm_total", "vsm_total"),
)

_NON_PASS_COLUMNS = frozenset({"frame", "wall_ms"})
_VSM_QUALITY_NAMES = ("Low", "Medium", "High", "Epic")


def gn_select_columns(available: Iterable[str], group_name: str) -> list[str]:
    """Return the columns from ``available`` that belong to ``group_name``."""
    spec = GN_GROUPS[group_name]
    if spec is None:
        return [c for c in available if c not in _NON_PASS_COLUMNS]
    allowed = set(spec)
    return [c for c in available if c in allowed]


def gn_group_series(cols: Mapping[str, list[float | None]], group_name: str) -> list[float | None]:
    """Per-frame summed milliseconds for ``group_name`` across a parsed ``timing.csv``."""
    selected = gn_select_columns(cols.keys(), group_name)
    if not selected:
        return []
    n = len(cols.get("frame", []))
    totals: list[float | None] = []
    for i in range(n):
        vals = [cols[c][i] for c in selected]
        totals.append(None if all(v is None for v in vals) else sum(v or 0.0 for v in vals))
    return totals


def gn_group_p50(cols: Mapping[str, list[float | None]], group_name: str) -> float | None:
    """Median (p50) milliseconds for ``group_name`` across a parsed ``timing.csv``."""
    series = gn_group_series(cols, group_name)
    clean = [v for v in series if v is not None]
    return round(statistics.median(clean), 3) if clean else None


def gn_viewer_metrics(cols: Mapping[str, list[float | None]]) -> dict[str, float | None]:
    """Unified metrics dictionary consumed by both comparison HTML viewers."""
    return {
        "whole_frame_ms": gn_group_p50(cols, "whole_frame_gpu"),
        "nextgi_ms": gn_group_p50(cols, "nextgi_total"),
        "nextgeo_cull_raster_ms": gn_group_p50(cols, "nextgeo_cull_raster"),
        "nextgeo_resolve_classify_ms": gn_group_p50(cols, "nextgeo_resolve_classify"),
        "nextgeo_shading_bins_ms": gn_group_p50(cols, "nextgeo_shading_bins"),
        "nextgeo_stage_a_ms": gn_group_p50(cols, "nextgeo_stage_a"),
        "nextgeo_stage_b_ms": gn_group_p50(cols, "nextgeo_stage_b"),
        "nextgeo_resolve_ms": gn_group_p50(cols, "nextgeo_resolve"),
        "vsm_ms": gn_group_p50(cols, "vsm_total"),
    }


def vsm_settings_record(
    quality: int = 2,
    smrt_rays_directional_setting: int = -1,
    smrt_rays_local_setting: int = -1,
    smrt_steps_setting: int = -1,
    smrt_off: bool = False,
) -> dict[str, Any]:
    """VSM quality and effective SMRT rays/steps matching ``virtual_shadow_map_storage.h``."""
    q = max(0, min(int(quality), len(_VSM_QUALITY_NAMES) - 1))
    preset_rays = 2 if q == 0 else (4 if q <= 2 else 8)
    preset_steps = 4 if q <= 1 else 6
    rays_dir = (
        0
        if smrt_off
        else (preset_rays if smrt_rays_directional_setting < 0 else min(int(smrt_rays_directional_setting), 32))
    )
    rays_local = (
        0 if smrt_off else (preset_rays if smrt_rays_local_setting < 0 else min(int(smrt_rays_local_setting), 32))
    )
    steps = max(preset_steps if smrt_steps_setting < 0 else min(int(smrt_steps_setting), 16), 1)
    return {
        "quality": q,
        "quality_name": _VSM_QUALITY_NAMES[q],
        "smrt_rays_directional_setting": 0 if smrt_off else int(smrt_rays_directional_setting),
        "smrt_rays_local_setting": 0 if smrt_off else int(smrt_rays_local_setting),
        "smrt_steps_setting": int(smrt_steps_setting),
        "smrt_rays_directional": rays_dir,
        "smrt_rays_local": rays_local,
        "smrt_steps": steps,
        "smrt_off": bool(smrt_off),
    }


def read_project_vsm_settings(project_dir: Path, smrt_off: bool = False) -> dict[str, Any]:
    """Read VSM quality and SMRT settings from ``project.godot`` and optional ``override.cfg``."""
    quality = 2
    rays_dir = -1
    rays_local = -1
    steps = -1
    for filename in ("project.godot", "override.cfg"):
        cfg_path = project_dir / filename
        if not cfg_path.is_file():
            continue
        parser = configparser.RawConfigParser(strict=False)
        try:
            parser.read(cfg_path, encoding="utf-8")
        except Exception:
            continue
        if not parser.has_section("rendering"):
            continue
        section = parser["rendering"]
        if "lights_and_shadows/virtual_shadows/quality" in section:
            try:
                quality = int(section["lights_and_shadows/virtual_shadows/quality"].strip())
            except ValueError:
                pass
        if "lights_and_shadows/virtual_shadows/smrt_rays_directional" in section:
            try:
                rays_dir = int(section["lights_and_shadows/virtual_shadows/smrt_rays_directional"].strip())
            except ValueError:
                pass
        if "lights_and_shadows/virtual_shadows/smrt_rays_local" in section:
            try:
                rays_local = int(section["lights_and_shadows/virtual_shadows/smrt_rays_local"].strip())
            except ValueError:
                pass
        if "lights_and_shadows/virtual_shadows/smrt_steps" in section:
            try:
                steps = int(section["lights_and_shadows/virtual_shadows/smrt_steps"].strip())
            except ValueError:
                pass
    return vsm_settings_record(quality, rays_dir, rays_local, steps, smrt_off=smrt_off)

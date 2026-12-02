"""Unit tests for the unified UE 5.9 vs. GodotNext comparison groups (#310)."""

from __future__ import annotations

import importlib.util
import re
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[5]
REAL_SCENES_DIR = REPO_ROOT / "tools" / "ue59-real-scenes"


def _load_timing_groups():
    spec = importlib.util.spec_from_file_location("timing_groups", REAL_SCENES_DIR / "timing_groups.py")
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def test_explicit_groups_exclude_end_markers_and_post_blocks() -> None:
    tg = _load_timing_groups()
    available = [
        "frame",
        "wall_ms",
        "nextgi_ms",
        "nextgi_as_updates_ms",
        "nextgi_as_builds_ms",
        "nextgi_src_relight_ms",
        "nextgi_diffuse_gather_ms",
        "nextgi_denoise_ms",
        "nextgi_post_ms",
        "compaction_copy_ms",
        "skinned_refit_ms",
        "nextgi_2_ms",
        "after_nextgi_ms",
        "vsm_page_marking_ms",
        "vsm_shadow_mask_ms",
        "vsm_non_nanite_raster_ms",
        "vsm_nanite_raster_ms",
        "post_vsm_ms",
        "after_vsm_shadow_mask_ms",
        "nextgeo_shadow_cull_ms",
        "nextgeo_shadow_cull_2_ms",
        "after_nextgeo_shadow_cull_ms",
        "nextgeo_shadow_raster_ms",
        "nextgeo_shadow_raster_2_ms",
        "after_nextgeo_shadow_raster_ms",
    ]
    nextgi = set(tg.gn_select_columns(available, "nextgi_total"))
    assert "compaction_copy_ms" in nextgi
    assert "skinned_refit_ms" in nextgi
    assert "nextgi_diffuse_gather_ms" in nextgi
    assert "nextgi_as_builds_ms" not in nextgi
    assert "nextgi_post_ms" not in nextgi
    assert "nextgi_2_ms" not in nextgi
    assert "after_nextgi_ms" not in nextgi

    vsm = set(tg.gn_select_columns(available, "vsm_total"))
    assert vsm == {
        "vsm_page_marking_ms",
        "vsm_shadow_mask_ms",
        "vsm_non_nanite_raster_ms",
        "vsm_nanite_raster_ms",
        "nextgeo_shadow_cull_ms",
        "nextgeo_shadow_raster_ms",
    }
    assert "post_vsm_ms" not in vsm
    assert "after_nextgeo_shadow_cull_ms" not in vsm
    assert "after_nextgeo_shadow_raster_ms" not in vsm
    assert "nextgeo_shadow_cull_2_ms" not in vsm
    assert "nextgeo_shadow_raster_2_ms" not in vsm


def test_resolve_reports_four_components_and_combined_total() -> None:
    tg = _load_timing_groups()
    cols = {
        "frame": [0.0, 1.0],
        "wall_ms": [10.0, 10.0],
        "nextgeo_resolve_classify_ms": [0.1, 0.2],
        "nextgeo_shading_bins_ms": [0.3, 0.4],
        "nextgeo_stage_a_ms": [0.5, 0.6],
        "nextgeo_stage_b_ms": [1.0, 1.2],
        "legacy_opaque_pass_ms": [2.0, 2.0],
        "motion_vectors_store_ms": [0.4, 0.4],
    }
    metrics = tg.gn_viewer_metrics(cols)
    assert metrics["nextgeo_resolve_classify_ms"] == 0.15
    assert metrics["nextgeo_shading_bins_ms"] == 0.35
    assert metrics["nextgeo_stage_a_ms"] == 0.55
    assert metrics["nextgeo_stage_b_ms"] == 1.1
    assert metrics["nextgeo_resolve_ms"] == round(0.15 + 0.35 + 0.55 + 1.1, 3)


def test_detail_sub_stamps_match_flag_off_totals() -> None:
    tg = _load_timing_groups()
    cols_off = {
        "frame": [0.0],
        "wall_ms": [8.0],
        "nextgi_src_relight_ms": [0.5],
        "nextgi_wrc_update_ms": [0.6],
        "nextgi_diffuse_gather_ms": [1.5],
        "nextgi_integration_ms": [0.4],
        "vsm_page_marking_ms": [0.3],
        "vsm_nanite_raster_ms": [0.8],
    }
    cols_on = {
        "frame": [0.0],
        "wall_ms": [8.0],
        "nextgi_src_relight_ms": [0.05],
        "nextgi_src_relight_relight_ms": [0.30],
        "nextgi_src_relight_voxel_lighting_ms": [0.15],
        "nextgi_wrc_update_ms": [0.05],
        "nextgi_wrc_update_trace_ms": [0.35],
        "nextgi_wrc_update_project_ms": [0.20],
        "nextgi_diffuse_gather_ms": [0.05],
        "nextgi_diffuse_gather_anchor_ms": [0.15],
        "nextgi_diffuse_gather_trace_ms": [0.80],
        "nextgi_diffuse_gather_clamp_ms": [0.10],
        "nextgi_diffuse_gather_probe_denoise_ms": [0.20],
        "nextgi_diffuse_gather_reflection_trace_ms": [0.10],
        "nextgi_diffuse_gather_specular_denoise_ms": [0.10],
        "nextgi_integration_ms": [0.05],
        "nextgi_integration_integrate_ms": [0.20],
        "nextgi_integration_stabilize_ms": [0.10],
        "nextgi_integration_ambient_mipmaps_ms": [0.05],
        "vsm_page_marking_ms": [0.02],
        "vsm_page_marking_invalidate_ms": [0.05],
        "vsm_page_marking_mark_ms": [0.10],
        "vsm_page_marking_allocate_ms": [0.08],
        "vsm_page_marking_clear_ms": [0.05],
        "vsm_nanite_raster_ms": [0.05],
        "vsm_nanite_raster_dir_seed_ms": [0.10],
        "vsm_nanite_raster_dir_bvh_ms": [0.15],
        "vsm_nanite_raster_dir_cluster_cull_ms": [0.15],
        "vsm_nanite_raster_dir_sw_raster_ms": [0.20],
        "vsm_nanite_raster_dir_hw_raster_ms": [0.10],
        "vsm_nanite_raster_hi_z_ms": [0.05],
    }
    m_off = tg.gn_viewer_metrics(cols_off)
    m_on = tg.gn_viewer_metrics(cols_on)
    assert m_off["nextgi_ms"] == m_on["nextgi_ms"] == 3.0
    assert m_off["vsm_ms"] == m_on["vsm_ms"] == 1.1


def test_vsm_settings_record_defaults_and_smrt_off(tmp_path: Path) -> None:
    tg = _load_timing_groups()
    high = tg.vsm_settings_record(2, -1, -1, -1, smrt_off=False)
    assert high["quality_name"] == "High"
    assert high["smrt_rays_directional"] == 4
    assert high["smrt_rays_local"] == 4
    assert high["smrt_steps"] == 6

    epic = tg.vsm_settings_record(3, -1, -1, -1, smrt_off=False)
    assert epic["quality_name"] == "Epic"
    assert epic["smrt_rays_directional"] == 8
    assert epic["smrt_steps"] == 6

    off = tg.vsm_settings_record(2, -1, -1, -1, smrt_off=True)
    assert off["smrt_off"] is True
    assert off["smrt_rays_directional"] == 0
    assert off["smrt_rays_local"] == 0

    (tmp_path / "project.godot").write_text(
        "[rendering]\nlights_and_shadows/virtual_shadows/quality=3\n",
        encoding="utf-8",
    )
    loaded = tg.read_project_vsm_settings(tmp_path)
    assert loaded["quality_name"] == "Epic"
    assert loaded["smrt_rays_directional"] == 8


def test_real_scenes_scripts_share_groups_and_have_no_machine_paths() -> None:
    machine_path_re = re.compile(r"(/Users/|/home/|/data\d*/|[A-Za-z]:\\)")
    for filename in (
        "timing_groups.py",
        "build_comparison_viewer.py",
        "build_comparison_viewer_4k.py",
        "run_real_scenes_compare.py",
    ):
        text = (REAL_SCENES_DIR / filename).read_text(encoding="utf-8")
        assert machine_path_re.search(text) is None, f"machine path found in {filename}"
        if filename != "timing_groups.py":
            assert "from timing_groups import" in text

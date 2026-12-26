# NextGeo source log

The plan's clean-room protocol (§19) requires a source log per subsystem. This file
records every input used to write NextGeo code: what it is, where it came from, its
license, and how it was used.

## Approved inputs

### meshoptimizer `demo/clusterlod.h`

| Field | Value |
|---|---|
| What | `clusterlod`, a small cluster-LOD (DAG) builder example on top of meshoptimizer |
| Upstream | https://github.com/zeux/meshoptimizer/blob/9d9890c73011d75920af614485296d1e03e95448/demo/clusterlod.h |
| Commit | `9d9890c73011d75920af614485296d1e03e95448`, the same commit as the vendored `thirdparty/meshoptimizer` (v1.2, see `thirdparty/README.md`) |
| File SHA-256 | `143461d2863a8abb979faca1b702c971498d9627c9f8f83c4d62c0aa4bc2a271` |
| License | MIT, Copyright (c) 2016-2026 Arseny Kapoulkine. The same license and author as `thirdparty/meshoptimizer`, already listed in `COPYRIGHT.txt`. |
| Read on | 2026-11-03, for issue #65 (NextGeo offline DAG builder) |
| Consulted by | The #65 implementer, while writing the builder |
| Used in | `modules/nextgeo/nextgeo_dag_builder.cpp` (the file header names the source) |
| Copied files | None. The file is not vendored. |

How it was used: the issue (#65, step 4) names this file as the reference for the DAG
build. `nextgeo_dag_builder.cpp` is a new implementation in Godot style that follows its
structure:

- position-only remap for cluster connectivity (`meshopt_generatePositionRemap`);
- `meshopt_partitionClusters` over remapped indices, with positions;
- locking vertex positions shared by more than one group before simplifying;
- `meshopt_simplifyWithAttributes` with `meshopt_SimplifySparse | meshopt_SimplifyErrorAbsolute`,
  a 50% target and the 85% "stuck" threshold that makes a group terminal;
- group LOD bounds merged from the members' bounds with `meshopt_computeSphereBounds`,
  never from the simplified geometry, with error = max(simplification error, members' errors);
- terminal groups with error `FLT_MAX`.

GodotNext's own additions, not taken from the file: one merged stream over several
surfaces with single-surface re-clusterization, permanent locks against ineligible
sibling surfaces, locks against clusters of earlier terminal groups, page-size splitting
of groups, deterministic levels on `WorkerThreadPool`, exact sphere enclosure in double
precision, the page assignment, the BVH8 layout, the 80-byte cluster record and the CPU
cut reference and checker.

The file's own config defaults (permissive simplification, sloppy fallback, 16-cluster
partitions, flexible cluster sizes) were not adopted; the issue's parameters were used.

### meshoptimizer library (vendored)

`thirdparty/meshoptimizer` (v1.2, commit `9d9890c73011d75920af614485296d1e03e95448`,
MIT) is already vendored. #65 adds `meshletcodec.cpp` and `meshletutils.cpp`, both
unmodified upstream files that were vendored but not compiled, to
`modules/meshoptimizer/SCsub` (decision D3).

### Rasterization rules for the software rasterizer (#162)

The hybrid HW/SW rasterizer (#162, plan §21.4 N2) rasterizes small triangles in a compute
shader, so its coverage, facing and depth must agree with the hardware rasterizer's.

| Field | Value |
|---|---|
| What | Direct3D's triangle rasterization rules: pixel centers are sampled, and a center on an edge is inside under the top-left rule (a top edge is exactly horizontal and above the other edges; a left edge is not horizontal and on the triangle's left side). The Vulkan specification's rasterization chapter: single-sample rasterization samples the fragment center; a sample on an edge shared by two polygons is covered by exactly one of them; the front face is chosen by the sign of the polygon's framebuffer-space area (`VK_FRONT_FACE_CLOCKWISE`: negative area is front-facing); polygon depth is interpolated linearly in screen space. |
| Upstream | https://learn.microsoft.com/en-us/windows/win32/direct3d11/d3d10-graphics-programming-guide-rasterizer-stage-rules and https://docs.vulkan.org/spec/latest/chapters/primsrast.html |
| Version | The Microsoft Learn page dated 2026-09-08; the "latest" Vulkan specification page, which shows no revision or date, as read on 2026-11-16 |
| License | Microsoft Learn documentation (CC-BY 4.0); the Vulkan specification (CC-BY 4.0, per https://github.com/KhronosGroup/Vulkan-Docs/blob/main/LICENSE.adoc). Consulted, not copied |
| Read on | 2026-11-16, for issue #162 |
| Consulted by | The #162 implementer |
| Used in | `servers/rendering/renderer_rd/forward_clustered/nextgeo_sw_raster.h`, `servers/rendering/renderer_rd/shaders/nextgeo/sw_raster_setup_inc.glsl`, `tests/servers/rendering/test_nextgeo_sw_raster.cpp` |
| Copied files | None |

How it was used: the software setup samples pixel centers, keeps a center on an edge
when the edge is a top or left edge (framebuffer y points down), keeps the faces the
v2.4 pipeline keeps (cull back, front face clockwise) and interpolates depth linearly
from the integer edge functions. The test's reference rasterizer restates the top-left
rule as "the sample moved by an infinitely small (e, e^2) is inside" and checks the
shared-edge property on watertight meshes. Vertex snapping to 1/256 pixel and the
coarser grid for large triangles are this implementation's own choice. The hybrid
design itself (the 64-bit depth and ID buffer written with atomic max by both paths,
the per-cluster triangle-size switch and the export pass) comes from plan §21.4 N1 to
N3; no Unreal Engine documentation beyond what the plan already cites was read for it.

### Programmable raster bins (#155)

The programmable raster bins (#155, plan §21.4 N3, N4) run a material's raster program in the
hybrid raster's software and hardware paths.

| Field | Value |
|---|---|
| What | The Vulkan specification's valid-usage rule VUID-RuntimeSpirv-NonWritable-06341 (appendix "Vulkan Environment for SPIR-V"): without the `vertexPipelineStoresAndAtomics` feature, every storage image, storage texel buffer and storage buffer variable in the vertex, tessellation and geometry stages must be decorated NonWritable. |
| Upstream | https://docs.vulkan.org/spec/latest/appendices/spirvenv.html |
| Version | The "latest" Vulkan specification page, which shows no revision or date, as read on 2026-11-16 |
| License | The Vulkan specification (CC-BY 4.0, per https://github.com/KhronosGroup/Vulkan-Docs/blob/main/LICENSE.adoc). Consulted, not copied |
| Read on | 2026-11-16, for issue #155 |
| Consulted by | The #155 implementer |
| Used in | `servers/rendering/renderer_rd/shaders/nextgeo/raster_material_inc.glsl` |
| Copied files | None |

How it was used: the hardware form's vertex stage declares the visibility buffer only in the
pixel stage, so the vertex stage holds no writable storage resource. Everything else comes from
the plan (§21.4 N3, N4) and from GodotNext's own code: the raster target reuses #80's
visibility-resolve output and its analytic derivatives, and #162's triangle setup, edge rules,
winding and visibility packing. The bin key, the per-(instance, surface) bin table, the cull
append with a per-bin prefix and scatter, and the per-bin dispatch and draw are this
implementation's own design. No Unreal Engine documentation beyond what the plan already cites
was read for them.

### Material shading bins (#158)

No outside input. The material shading bins (#158, plan §21.4 N7, GN-11, N3) were written from
the plan and the issue: that Unreal Engine shades Nanite pixels through shading bins and compute
is the plan's parity row (§21.4), which cites UE's public documentation; no UE page is recorded as
read for this issue. The per-bucket bin words read through the v2.4 bucket table, the per-8x8-tile
counts in shared memory, the exclusive prefix sum, the scatter of packed 16+16-bit pixel coordinates,
the indirect arguments of ceil(count / 64) folded into balanced rows (65,535 workgroups per
dimension is the minimum `maxComputeWorkGroupCount` Vulkan requires and Direct3D 12's
per-dimension dispatch limit, values known to the implementer, not looked up), and the compute form of the Stage A/B resolve, which
compiles the Forward+ fragment template itself (`#include_stage`) from the code the scene shader's
version already holds, are this implementation's own design on GodotNext's #80 visibility resolve,
following #155's pattern of a separate ShaderRD for a material's compute form. Copied files: none.

## Native Nanite ray tracing (#156)

No outside input. `rendering/nextgeo/ray_tracing_mode`, the per-band cut buckets and
their shared set pool, the extraction pass `rt_cut_extract.glsl`, the N7 rebuild cap,
the MN4 memory cap (inside the AS memory line) with its whole-set admission, reclaim
and release, the per-triangle Stage-2 card choice and the exclusions were written from
the plan (§21.4 N13, N7, MN4, GN-9 and its parity rows) and the issue. That Unreal Engine
keeps native Nanite ray tracing Experimental and off, with the fallback mesh as the
default, is the plan's parity row (§21.4), which cites UE's public documentation; no UE
page is recorded as read for this issue. The card choice follows GodotNext's own #77
card layers (`modules/nextgeo/nextgeo_rt_proxy.cpp`). Copied files: none.

## Mesh-shader HW rasterizer (#154)

No outside input beyond the public graphics API specifications recorded in
`docs/godotnext/source-log/rhi-mesh-shaders.md`. The task/mesh HW raster path for NextGeo (#154, plan
§21.4 contract N9, GN-10) — one 32-thread task workgroup per 32 compacted HW clusters with a 128-byte
payload, one 128-thread mesh workgroup per cluster capped at 128 vertices and 128 primitives with
per-primitive visibility IDs (`visibility_raster_mesh.glsl`, `raster_material_hw_mesh.glsl`, and the VSM
variant `vsm_raster_nextgeo_mesh.glsl`), indirect-count task dispatch per bin, and
`rendering/nextgeo/hw_raster_path` (`auto` | `vertex` | `mesh`, keeping VS intact until GN-10 passes per
driver in PQ) — is an original implementation built directly on GodotNext's #178 RHI mesh shaders, #162
hybrid visibility raster, #155 programmable raster bins, and #217 VSM x Nanite pass. Copied files: none.

## Pixel depth offset (#149)

No outside input beyond the public graphics API specifications for conservative fragment depth:
GLSL 4.50 (`layout(depth_less) out float gl_FragDepth`), SPIR-V (`ExecutionMode DepthLess`),
Metal Shading Language (`[[depth(less)]]`, emitted automatically by vendored SPIRV-Cross from
`ExecutionModeDepthLess`), and Direct3D 12 / DXIL (`SV_DepthLessEqual`, emitted by Mesa's
`spirv_to_nir` / `nir_to_dxil` from `ExecutionModeDepthLess`). The `DEPTH_OFFSET` spatial fragment
built-in (view-space meters clamped `>= 0.0`, mutually exclusive with absolute `DEPTH`), its
conservative-depth epilogue across Forward+ and Forward Mobile, plain `gl_FragDepth` epilogue in
Compatibility (GLES3), NextGeo programmable raster-bin integration (`RASTER_FEATURE_DEPTH_OFFSET`
in SW compute, HW vertex-pulling, and HW mesh-shader rasterizers), and VSM light-view-space offset
(both NextGeo VSM programmable bins and Forward+ non-Nanite `MODE_VSM`, with `#212` dynamic-layer
classification) are original implementations built on GodotNext's #155, #153, #154, #217, and #218
infrastructure. Copied files: none.

## Vertex offset (WPO) on Nanite (#164)

No outside input. NextGeo vertex offset (#164, plan §21.4 contract N5, GN-3, GN-4, GN-12) —
`Material.vertex_offset_max` with `rendering/nextgeo/vertex_offset_max_default` inheritance, default
admission of `VERTEX`-writing spatial shaders into the `VERTEX_OFFSET` programmable raster bin while
keeping `POSITION`/`MODELVIEW_MATRIX`/`PROJECTION_MATRIX` writes on legacy raster, instance/cluster
bounds inflation by `vertex_offset_max * instance_max_scale` and per-vertex offset clamping with
`#277`-safe clamping counters across SW/HW/mesh/VSM/resolve paths, `GeometryInstance3D.vertex_offset_disable_distance`
demotion to the fixed-function bin in main and VSM views, Stage A visibility-resolve motion vectors
evaluating `vertex()` at previous `TIME` and previous model transform (following Godot's own
`scene_forward_clustered.glsl` motion-pass precedent), VSM dynamic invalidation and VSM `VERTEX_OFFSET`
bins, and opt-in `GeometryInstance3D.rt_evaluate_vertex_offset` proxy compute evaluation
(`rt_vertex_offset.glsl`) with budgeted BLAS `UPDATE` refit (`#45`) — is an original implementation
built directly on GodotNext's #155 programmable raster bins, #153 masked/two-sided distance cutoff,
#154 mesh-shader HW raster, #212/#217 VSM x Nanite, #80/#158 visibility resolve, and #45/#52 NextGI
RT scene. Copied files: none.

## Spline meshes (#161)

No outside input. `SplineMeshInstance3D` (`scene/3d/spline_mesh_instance_3d.{h,cpp}`), the
`RenderingServer.instance_geometry_set_spline_deform()` API, the shared cubic Hermite frame and
16-sample swept-AABB reference (`servers/rendering/storage/spline_deform.h` and
`servers/rendering/renderer_rd/shaders/spline_deform_inc.glsl`), the zero-variant legacy Forward+
SSBO path, NextGeo cull/SW/HW-VS/HW-mesh/resolve integration (`RASTER_FEATURE_SPLINE`), VSM shadow
integration (Nanite and non-Nanite), and per-instance deformed NextGI RT proxy BLAS rebuilds were
implemented directly from GodotNext's plan (§21.4 contract N12, GN-8, GN-12, N8) and standard
cubic Hermite spline mathematics. Copied files: none.

## Skinned Nanite runtime (#160)

No outside input. The skinned Nanite runtime (#160, plan §21.4 contract N8, GN-5, GN-12, N4) —
contiguous skeleton palette arena with previous-frame snapshot copy (`VirtualMeshStorage` +
`MeshStorage::_update_dirty_skeletons`), zero-bindless per-record skin side table (`SkinInstanceInfo`)
and per-cluster skin-block offset table, Arvo bone-bound union AABB culling and max-bone-scale LOD
error scaling across main, shadow, and VSM cluster cull, shared GPU linear-blend skinning
(`servers/rendering/renderer_rd/shaders/nextgeo/skinning_inc.glsl`) across SW compute, HW vertex
pulling, HW task/mesh, programmable raster bins, visibility resolve (current + previous pose
velocity), and VSM dynamic-layer rasterization, plus off-screen RT-range `mesh_instance_check_for_update`
scheduling for `#59` RT proxy BLAS refit — is an original implementation built directly on GodotNext's
#159 offline skinned `.ngm` format, #162 hybrid raster, #154 mesh-shader HW raster, #155 programmable
bins, #59 skinned RT actors, and #217/#212 VSM pipeline. Copied files: none.

## Nanite tessellation (#163)

No outside input beyond the public graphics API specifications already logged above (Vulkan `VUID-RuntimeSpirv-NonWritable-06341`, Vulkan/D3D12 rasterization rules, and Metal/D3D12/Vulkan atomic rules). The experimental runtime displacement tessellation pipeline (#163, plan §21.4 contract N11, GN-6, GN-12, N5) — the shared 25-bit visibility cluster ID partition reserving `[0x01800000, 0x01BFFFFF]` for diced sub-patches and `[0x01C00000, 0x01FFFFFF]` for Nanite voxels (#165), canonical endpoint-sorted crack-free edge factors and edge-only attribute interpolation, inner-grid plus three outer monotone zipper-strip zero-degenerate triangulation with O(1) closed-form micro-triangle indexing, `<= 128` micro-triangle sub-patch splitting into `NextGeoDicedPatchRecord`, overflow coarsening with the `dicing_overflow` stat counter, workgroup-cooperative SW dicing and rasterization (`tessellation_dice.glsl`) paired with a bounded HW patch stream (`tessellation_hw.glsl`), deterministic patch reconstruction in visibility resolve (`scene_forward_clustered.glsl`), export/classify/bin/debug passes, and per-chain VSM tessellation toggles (`tessellation_directional` / `tessellation_local`) — is an original clean-room implementation built directly on GodotNext's #150 displacement compiler hook, #155 programmable raster bins, #162 hybrid visibility raster, and #217 VSM x Nanite pass. Copied files: none.

## Foliage instancing, MultiMesh GPU records, Nanite Assemblies, and Preserve Area (#151)

No outside input. Nanite foliage instancing (#151, plan §21.4 contract N10, GN-7, GN-12, N6) —
contiguous persistent per-element GPU record ranges in `VirtualMeshStorage` expanded via compute
(`multimesh_expand.glsl`) on MultiMesh buffer/state dirty updates while keeping non-virtualized
MultiMeshes untouched, O(scene nodes) `bucket_slot` decoupling for resolve and raster-bin tables,
per-instance frustum/Hi-Z/distance culling with coarse MultiMesh AABB pre-test in
`instance_cull.glsl`, `INSTANCE_CUSTOM` and `COLOR` delivery via `NextGeoInstanceAttributes`
across programmable raster bins (HW VS, SW, HW mesh, VSM) and visibility resolve (Tile Quads and
Compute Bins), experimental 2-level `VirtualGeometryAssembly` payloads behind
`rendering/nextgeo/experimental/assemblies` (default `false`) expanded on GPU (`ASSEMBLY_EXPAND`),
the `meshes/virtual_geometry_assembly` repeated-node glTF/scene importer builder, the
`virtual_geometry/preserve_area` DAG simplifier centroid triangle scaling clamped at `1.5x`,
per-part RT TLAS expansion, and VSM `ASSEMBLY` / `VSM_ASSEMBLY` table parity — is an original
implementation built directly on GodotNext's #75, #76, #80, #154, #155, #158, #162, #164, #217,
and #43/#52 infrastructure. Copied files: none.

## Foliage wind through Nanite skinning (#152)

No outside input. Procedural foliage wind through Nanite skinning (#152, plan §21.4 contract N10, GN-7, GN-12) — the `VirtualGeometryWind` resource (`scene/resources/3d/virtual_geometry_wind.{h,cpp}`) storing 1 trunk bone plus `<= 8` branch bones (`<= 9` total) with a conservative `max_sway` bound, offline generation from bind-pose geometry or imported glTF skeletons via the `virtual_geometry/wind` import option writing into `#159`'s `.ngm` cluster skinning blocks, `World3D` wind properties (`wind_direction`, `wind_strength`, `wind_gust_frequency`) and `RenderingServer::scenario_set_wind()`, compact per-mesh GPU wind descriptors (`WindMeshGPU`) plus per-scenario wind parameters (`WindParamsGPU`) behind `rendering/nextgeo/experimental/foliage_wind` (default `false`), in-shader procedural bone evaluation (`skinning_inc.glsl`, matching `nextgeo_skinning.h`'s CPU reference) using 0 bytes of per-instance skin palette arena memory across SW/HW-VS/HW-mesh/programmable raster bins, visibility export and Stage A/B resolve (current + previous-time velocity), conservative `max_sway` cull bounds inflation on CPU and GPU (`instance_cull.glsl`, `cluster_cull.glsl`, `CPU_cut_hash`), and VSM dynamic-layer routing (`CACHE_DYNAMIC_FOLIAGE_WIND`) — is an original implementation built directly on GodotNext's #159/#160 skinning format and shaders, #151 MultiMesh instancing, #154/#155/#162 rasterizers, and #212/#217 VSM x Nanite pipeline. Copied files: none.

## Nanite Voxels (#165)

No outside input. Experimental Nanite Voxels (#165, plan §21.4 contract N10, GN-7, GN-12, N6, MN3) —
the `virtual_geometry/voxels` import option (default `false`) in `ResourceImporterScene`,
`ResourceImporterOBJ`, and `ImporterMesh`, deterministic offline sparse `4^3` (64-voxel) brick
voxelization via exact 6-plane Sutherland-Hodgman triangle-vs-AABB clipping (`modules/nextgeo/nextgeo_voxelizer.{h,cpp}`)
storing per-voxel `(surface_id, fp16x2 mean UV, oct16 normal, 8-bit coverage)` plus 64-bit sparse
occupancy masks inside each group's `.ngm` page payload with a backward-compatible self-describing
trailer (`NGM_FLAG_VOXELS`, `NGM_VOXEL_SECTION_MAGIC`) so `#78` page streaming and residency stay
unchanged, `rendering/nextgeo/experimental/voxels` (default `false`, zero voxel buffers allocated
and zero voxel dispatches when off), group-to-brick swap in main and VSM `cluster_cull.glsl`,
software-only compute splat (`voxel_raster.glsl` supporting both `u64image2D` and `VIS64_BUFFER`)
clamped to `<= 2x2` px with frame-stable stochastic coverage hash and visibility IDs in the reserved
25-bit partition `[0x01C00000, 0x01FFFFFF]` (`VIS_VOXEL_BASE`) plus 6-bit voxel index `0..63`,
visibility export/classify/binning/debug and shading-bin decode (both compute shading bins and
tile-quad fallback) to `(surface, UV, normal)` with voxel-footprint derivatives, and the VSM depth-only
SW voxel splat (`vsm_raster_voxel.glsl`, `VOXEL` / `VSM_VOXEL` raster-bin table entries) while
keeping existing RT proxies unchanged — is an original clean-room implementation built directly on
GodotNext's #65, #76, #78, #80, #155, #158, #162, #163, and #217 infrastructure. Provisional
parameters left for PQ measurement: `NEXTGEO_VOXEL_PROVISIONAL_ERROR_RATIO = 0.005`,
`NEXTGEO_VOXEL_TERMINAL_ERROR_FRACTION = 0.04`, `NEXTGEO_VOXEL_ERROR_TO_SIZE_SCALE = 1.0`,
and `NEXTGEO_VOXEL_PROVISIONAL_SCREEN_THRESHOLD_PX = 8.0`. Copied files: none.

## Dynamic Wind for Nanite Foliage (#296)

No outside input. Experimental GPU per-bone dynamic wind for skinned NextGeo foliage (#296, plan §25 / §21.4) — `rendering/nextgeo/experimental/dynamic_wind` (default `false`) and `rendering/nextgeo/experimental/dynamic_wind_mode` (`0 = Force Based`, `1 = Parametric`), the hardware/feature floor check (`NextGeoDynamicWindSim::evaluate_floor`) with one-time session reason logging (`FloorLogger`), import-time per-bone `mass` and `wind_catch` calculation from bind-pose triangle surface area and vertex distribution in `VirtualGeometryWind` (`compute_bone_physics_from_geometry`) and `modules/nextgeo/nextgeo_import.cpp`, the dedicated ping-pong GPU compute pass (`servers/rendering/renderer_rd/shaders/nextgeo/nextgeo_dynamic_wind.glsl`) simulating per-bone damped harmonic slow sway plus high-frequency flutter clamped within `max_sway` and writing current and previous `mat3x4` palettes directly into `#160`'s skin palette arena (zero new bindings in NextGeo cull/raster/resolve/VSM shaders), shared simulation pooling (`4` phase-varied shared slots per wind mesh), local spherical directional/radial wind force scenario API (`RenderingServer.scenario_{add,update,remove,clear}_wind_force` and `World3D` wrappers) with seamless warm-started promotion of overlapping foliage instances to dedicated per-instance slots and settled demotion back to the shared pool, CPU mirror parity for `CPU_cut_hash`, and Parametric mode routing through `#152`'s procedural shader bones with zero palette memory — is an original clean-room implementation built directly on GodotNext's #152 foliage wind, #160 skinned Nanite runtime, #151 MultiMesh instancing, and #212/#217 VSM pipeline. Copied files: none.

## Nanite parity product surface, fallback reasons, and visualization modes (#157)

No outside input. The Nanite parity product surface (#157, plan §21.4, §21.4.1, N1, N3, GN-14) —
auditing all §21.4.1 project settings and defaults, attaching XML `experimental` attributes to
Experimental PN settings, classes, and properties (`VirtualGeometryAssembly`, `VirtualGeometryWind`,
`VirtualGeometryData`, `ResourceImporterScene`, `ResourceImporterOBJ`, `ProjectSettings`), wiring
all four §6.3 PN fallback reasons (`NO_INT64_ATOMICS`, `UNSUPPORTED_RASTER_FEATURE`,
`SW_RASTER_UNAVAILABLE`, `BLEND_SHAPES`) into `NextGeoFallback`, `nextgeo_route.h`,
`virtual_geometry_fallback.h`, the 5-bit `fallback_class_tex` packing, and the P5 Exclusion Matrix,
implementing all eight Nanite visualization `ViewportDebugDraw` modes (`RASTER_BINS`, `HW_SW`,
`SHADING_BINS`, `PROGRAMMABLE`, `VERTEX_OFFSET`, `SKINNED`, `TESSELLATION`, `VOXELS`) in
`nextgeo_debug.{h,cpp}`, `nextgeo_debug.glsl`, and the 3D editor Display menu, and exposing
consistent per-frame NextGeo stats (`sw_clusters`, `hw_clusters`, per-phase counts,
`programmable_bins`, `shading_bins`, `vertex_offset_clamped`, `dicing_overflow`, `native_rt_rebuilds`,
`voxel_bricks`) in `RenderingServer.virtual_geometry_get_debug_stats()` — is an original clean-room
implementation built directly on GodotNext's #74, #79, #80, #151, #152, #154, #155, #156, #158, #160,
#162, #163, #164, and #165 infrastructure. Copied files: none.

## Occlusion inside a mesh and drawn-page reports

No outside input beyond the two-phase Hi-Z test of #76. The tree walk asks the last
frame's depth pyramid about every node and leaf group; what it hides goes on the second phase's list
and is asked again with this frame's depth (`nextgeo_local_aabb_hiz_occluded()`, `hiz_skip_child()`,
`instance_cull.glsl`). A finer group requests its page only when the same test would draw it
(`refined_group_shows()`). Skinned and spline meshes, and all meshes while voxels are on, are only
tested as whole instances, so they still request pages for hidden parts. The GPU reports the largest projected error per page slot instead of one
bit, and the CPU keeps a drawn page by that error, with a 40-frame wait before a page counts as
unused (`PAGE_UNUSED_GRACE_FRAMES`, longer than the jitter cycle of TAA and of TSR down to a scale of 0.45). Boxes grow per axis for a
world-space vertex offset on a stretched instance (`nextgeo_record_vertex_offset_growth()`). The
design and the numbers come from GodotNext's own measurements. The geometry cache may be up to
4095 MiB instead of 2047 (`PAGE_ARENA_MAX_BYTES`): shaders and `RenderingDevice` use unsigned 32-bit
byte offsets, and the used report has a word for each of its 65,520 slots. The default stays 512 MiB.
Copied files: none.

## Page streaming under pool pressure

No outside input. A full geometry cache gives up the page worth least, seen or not, instead of the oldest
unseen one (`_page_slot_replace_value()`): the value is the page's projected error, and once the page counts as
unused it halves for every 20 frames since its last use (`PAGE_UNSEEN_HALF_LIFE_FRAMES`). An incoming
page must have over twice that error, as before. The candidates are a heap, because a frame takes a few of up to
65,520.

A page counts as out of the view 136 frames after the view last asked for it (`PAGE_OUT_OF_VIEW_FRAMES`):
a resident one is then free for any request, and a waiting one is dropped, read or not
(`_drop_expired_page_requests()`). This is longer than TSR's longest jitter cycle, 128 frames at a scale of 0.25. A
group at the edge of the view may show in only one frame of the cycle, and a shorter limit would read its page again
in every cycle. Gaps of up to 8 frames without a report count as frames. After a longer one, for example a paused view, all stamps
move by the gap (`_skip_unreported_frames()`). A newer request replaces a waiting page's error
(`_merge_page_request()`).

At most 2048 pages, or two frames' uploads, are read ahead of their slot (`MAX_STAGED_PAGES`). Past that, only a
page that could take a slot at once is read (`staged_read_error`), at most 8 batches of 256 on top. Comparing with the last waiting page instead would read and drop the same
pages for good in a still view, because request errors vary between frames. The design and the numbers come from
GodotNext's own logs, a CPU model and doctests. Two 180-frame flights ran with it at a 4,095 MiB pool, together with the
shadow page fix; its own effect on page loads and evictions has not been measured. Copied files: none.

## Forbidden inputs

No Unreal Engine source or shaders, UE plugin source, NvRTX, DLSS sample or Donut
source, or any NVIDIA SDK file was read or used for NextGeo.

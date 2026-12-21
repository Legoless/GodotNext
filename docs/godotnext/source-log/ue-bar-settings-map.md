# UE comparison settings map source log

The plan's clean-room protocol (§19, §23.7) requires a source log when outside
input is used. This file records the input for the UE settings map (#228).

## Outside input

Public Epic documentation only. No Unreal Engine source, shader, plugin source,
NvRTX sample, Donut sample or decompile was opened. `Engine/Config/BaseScalability.ini`
was not opened. No editor UI was observed, and no packaged Test build was run.
API pages below display a header path; those headers were not opened.

- https://dev.epicgames.com/documentation/unreal-engine/lumen-performance-guide-for-unreal-engine
- https://dev.epicgames.com/documentation/unreal-engine/lumen-global-illumination-and-reflections-in-unreal-engine?application_version=5.8
- https://dev.epicgames.com/documentation/unreal-engine/unreal-engine-5-8-release-notes
- https://dev.epicgames.com/documentation/unreal-engine/virtual-shadow-maps-in-unreal-engine
- https://dev.epicgames.com/documentation/unreal-engine/unreal-engine-console-variables-reference
- https://dev.epicgames.com/documentation/unreal-engine/megalights-in-unreal-engine
- https://dev.epicgames.com/documentation/unreal-engine/working-with-naniteenabled-content
- https://dev.epicgames.com/documentation/unreal-engine/nanite-virtualized-geometry-in-unreal-engine
- https://dev.epicgames.com/documentation/unreal-engine/path-tracer-in-unreal-engine
- https://dev.epicgames.com/documentation/unreal-engine/volumetric-fog-in-unreal-engine
- https://dev.epicgames.com/documentation/unreal-engine/anti-aliasing-and-upscaling-in-unreal-engine
- https://dev.epicgames.com/documentation/unreal-engine/scalability-reference-for-unreal-engine?application_version=5.4
- https://dev.epicgames.com/documentation/unreal-engine/API/Runtime/Engine/ELumenRayLightingMode
- https://dev.epicgames.com/documentation/unreal-engine/API/Runtime/Engine/FPostProcessSettings
- https://docs.unrealengine.com/4.27/en-US/TestingAndOptimization/PerformanceAndProfiling/CSVProfiler
- https://docs.unrealengine.com/5.3/en-US/stat-commands-in-unreal-engine/

## Copied files

None.

## Correction pass (2026-11-09, plan v3.6.1)

Public Epic documentation only, read again for the #228 correction. No Unreal
Engine install, source, shader, plugin source, `.ini` file or decompile was
opened.

| Field | Value |
|---|---|
| What | Console-variable reference rows `r.Nanite.MeshShaderRasterization` (default 1, "If available, use mesh shaders for hardware rasterization.") and `r.RayTracing.Shadows` (default 0, "0: use traditional rasterized shadow map (default) 1: use ray tracing shadows") |
| URL | https://dev.epicgames.com/documentation/unreal-engine/unreal-engine-console-variables-reference?application_version=5.8 |
| Version | The page titled "Unreal Engine 5.8 Documentation", read on 2026-11-09. The unversioned URL now serves the page titled "Unreal Engine 5.9 Documentation"; both print the same two rows |
| License | Epic Games public documentation. Consulted, not copied: only the cvar names, default values and their one-line descriptions are quoted |
| Consulted by | The #228 fixer |
| How used | Answers the two "not stated" defaults in `docs/godotnext/ue-bar/settings-map.md` (GN-10 and GM-3 rows) and in plan §21.1, §21.3, §21.4 and §23.5 |

| Field | Value |
|---|---|
| What | The Lumen performance guide's pass descriptions: "Lumen Scene Lighting for evaluating surface cache lighting", "Lumen Screen Probe Gather for evaluating diffuse global illumination and rough reflections, and translucency global illumination", and "Hardware Ray Tracing requires rebuilding the Top Level Acceleration Structure (TLAS) every frame" |
| URL | https://dev.epicgames.com/documentation/unreal-engine/lumen-performance-guide-for-unreal-engine?application_version=5.8 |
| Version | The page titled "Unreal Engine 5.8 Documentation", read on 2026-11-09 |
| License | Epic Games public documentation. Consulted, not copied beyond the quoted pass descriptions |
| Consulted by | The #228 fixer |
| How used | Shows that Lumen Screen Probe Gather alone does not cover the GodotNext diffuse path (lines 1a and 2), so the G1-3/G2-4 row keeps the plan's condition and fallback |

| Field | Value |
|---|---|
| What | The page title and heading of the UE 5.9 release notes ("Unreal Engine 5.9 Preview Release Notes") |
| URL | https://dev.epicgames.com/documentation/unreal-engine/unreal-engine-5-9-release-notes |
| Version | Read on 2026-11-09 (page marked last updated 11/9/26) |
| License | Epic Games public documentation. Consulted, not copied |
| Consulted by | The #228 fixer |
| How used | Only to record that UE 5.9 Preview documentation is now public, so #228's UE 5.9 pass can start. No 5.9 setting was taken from it |

## Shadow parity investigation, 2026-12-18

The lead asked on 2026-12-17 to look at how Unreal Engine renders shadows for hints. Under §19 that
means public material only: the pages below were read on 2026-12-18 by the shadow parity
investigation, together with the cvar dumps and light exports of the black-box UE 5.9 captures. No
Unreal Engine source, shader, plugin source or decompile was opened, nothing was recalled from such
source, and search queries named no project. Third-party cvar wikis, gists and forums that came up in
searches were not opened. They inform UE-side settings and exports: colour grading, exposure, fog, sky and the sample levels' setup. No code has been written from these inputs yet; the findings are
investigation notes. Copied files: none.

| What | Upstream | Version | License |
|---|---|---|---|
| Color Grading and the Filmic Tonemapper: Offset, scene-linear grading, Toe and Black Clip, caption defaults | https://dev.epicgames.com/documentation/en-us/unreal-engine/color-grading-and-the-filmic-tonemapper-in-unreal-engine | UE 5.9 docs | Public documentation; consulted, not copied |
| Auto Exposure: min = max disables it, luminance units, local exposure, Pixel Inspector | https://dev.epicgames.com/documentation/en-us/unreal-engine/auto-exposure-in-unreal-engine | UE 5.9 docs | Public documentation; consulted, not copied |
| Sky Atmosphere Component: additive height-fog contribution, LUT cvars | https://dev.epicgames.com/documentation/en-us/unreal-engine/sky-atmosphere-component-in-unreal-engine | UE 5.9 docs | Public documentation; consulted, not copied |
| Sky Atmosphere Component Properties: aerial perspective start depth | https://dev.epicgames.com/documentation/en-us/unreal-engine/sky-atmosphere-component-properties-in-unreal-engine | UE 5.9 docs | Public documentation; consulted, not copied |
| Exponential Height Fog: ambient contribution needs the project setting | https://dev.epicgames.com/documentation/en-us/unreal-engine/exponential-height-fog-in-unreal-engine | UE 5.9 docs | Public documentation; consulted, not copied |
| Volumetric Fog: supported lights (directional light with light function, one sky light) | https://dev.epicgames.com/documentation/en-us/unreal-engine/volumetric-fog-in-unreal-engine | UE 5.9 docs | Public documentation; consulted, not copied |
| Sky Lights: lower hemisphere, real-time capture, cloud AO, Indirect Lighting Intensity | https://dev.epicgames.com/documentation/en-us/unreal-engine/sky-lights-in-unreal-engine | UE 5.9 docs | Public documentation; consulted, not copied |
| Volumetric Cloud Component: Cloud Ambient Occlusion, Cast Cloud Shadows | https://dev.epicgames.com/documentation/en-us/unreal-engine/volumetric-cloud-component-in-unreal-engine | UE 5.9 docs | Public documentation; consulted, not copied |
| UE 5.9 release notes: Tone Curve setting ("Existing content keeps Filmic.") | https://dev.epicgames.com/documentation/en-us/unreal-engine/unreal-engine-5-9-release-notes | UE 5.9 | Public documentation; consulted, not copied |
| Electric Dreams Environment: keypress sequences, World Partition with streaming disabled | https://dev.epicgames.com/documentation/en-us/unreal-engine/electric-dreams-environment-in-unreal-engine | UE 5.9 docs | Public documentation; consulted, not copied |
| Animate Materials in Cinematics: an MPC track drives every referencing material | https://dev.epicgames.com/documentation/en-us/unreal-engine/animate-materials-in-unreal-engine-cinematic | UE 5.9 docs | Public documentation; consulted, not copied |
| World Partition: Enable Streaming, unloaded cells | https://dev.epicgames.com/documentation/en-us/unreal-engine/world-partition-in-unreal-engine | UE 5.9 docs | Public documentation; consulted, not copied |
| Viewport Show Flags: Light Functions flag | https://dev.epicgames.com/documentation/en-us/unreal-engine/viewport-show-flags-in-unreal-engine | UE 5.9 docs | Public documentation; consulted, not copied |
| Python API, LightComponent, DirectionalLightComponent, PrimitiveComponent: property names for the export asks (`cast_hidden_shadow` etc.) | https://dev.epicgames.com/documentation/en-us/unreal-engine/python-api/class/PrimitiveComponent (and `.../class/LightComponent`, `.../class/DirectionalLightComponent`) | Unreal Python 5.8 (Experimental) | Public API reference; consulted, not copied |

## Shadow replay and receiver diagnostics, 2026-12-19 and 2026-12-20

The comparison used the UE 5.9 binary, public runtime properties and the following Epic documentation.
The cache settings isolate diagnostic runs. A secondary camera can inspect geometry and shading
attributes separately from the original colour recordings.

| What the investigation checked | Public reference | Version | Use |
|---|---|---|---|
| Project-specific derived data cache graphs | [Using Derived Data Cache](https://dev.epicgames.com/documentation/en-us/unreal-engine/using-derived-data-cache-in-unreal-engine) | 5.9 | Isolate the cache after service restarts invalidated a recording |
| Per-launch configuration overrides | [Configuration Files](https://dev.epicgames.com/documentation/en-us/unreal-engine/configuration-files-in-unreal-engine) | 5.9 | Preserve the sample projects during diagnosis |
| Local cache placement | [Using Zen Storage Server as Cooked Output Store](https://dev.epicgames.com/documentation/en-us/unreal-engine/using-zen-storage-server-as-cooked-output-store-for-unreal-engine) | 5.9 | Check the cache directory in the runtime log |
| Capture channel identifiers | [SceneCaptureSource](https://dev.epicgames.com/documentation/en-us/unreal-engine/python-api/class/SceneCaptureSource?application_version=5.0) | Python API 5.0 | Identify depth, base colour and normal capture modes |
| Raw render target pixel and rectangle readback | [RenderingLibrary](https://dev.epicgames.com/documentation/en-us/unreal-engine/python-api/class/RenderingLibrary) | Python API 5.8 | Check signed measurements at the same image coordinates |

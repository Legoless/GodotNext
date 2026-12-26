# NextGI hit lighting source log

The plan's clean-room protocol (§19) requires a source log per subsystem. This file records the outside
inputs used for hit lighting for reflections (#129, plan §21.2 contract L7, GL-1 to GL-3) and hit lighting
for GI (#128, plan §21.2 contract L7, GL-4): the Ray Lighting Mode project setting and per-`Environment`
override, the advanced Epic-only `hit_lighting_gi` toggle, reflection and diffuse screen-probe hit marking,
16-bit material-key counting sort with disjoint reflection (`[0x0000..0x7FFF]`) and diffuse GI
(`[0x8000..0xFFFF]`) key ranges, the 64^3 world-space light grid, sorted-deferred re-trace into #130
material hit groups with optional Shader Execution Reordering (SER), inline ray-query area shadows via
#145 `trace_shadow()` (4 shadowed lights for reflections, 1 shadowed light for diffuse GI), multi-bounce
mirror reflections, and translucent TLAS admission with tinted skipping.

## No Unreal Engine input

The mark shader, screen-probe GI hit-marking variant, 16-bit counting sort, 64^3 world light grid builder,
raygen shader, BRDF shading, translucent TLAS mask bit reservation, and verification tests were written
from the plan (§21.2 L7), issues #129 and #128, and public specifications/talks listed below. No Unreal
Engine source, shader, plugin, NvRTX sample, or decompile was opened.

## Sorted-deferred hit lighting architecture (public talk)

| Field | Value |
|---|---|
| What | Daniel Wright, Krzysztof Narkowicz, Patrick Kelly, "Lumen: Real-time Global Illumination in Unreal Engine 5", SIGGRAPH 2022 Advances in Real-Time Rendering course (public presentation slides): high-level two-stage ray lighting concept — trace primary rays to record hits and material IDs, compact and sort active hits by material, and evaluate full material shading and direct lights with shadows on the sorted hits, with an optional fallback to the Surface Radiance Cache. |
| Upstream | https://advances.realtimerendering.com/s2022/ |
| Version | SIGGRAPH 2022 published course notes |
| License | Public SIGGRAPH course slides; high-level algorithm concept only. Consulted, not copied |
| Read on | 2026-11-24, for issues #129 and #128 (known published algorithm) |
| Consulted by | The #129 and #128 implementers |
| Used in | `servers/rendering/renderer_rd/environment/next_gi_hit_lighting.{h,cpp}`, `next_gi_gather.{h,cpp}`, `servers/rendering/renderer_rd/shaders/environment/nextgi_reflect.glsl`, `nextgi_gather.glsl`, `nextgi_gather_body_inc.glsl`, `nextgi_hit_sort.glsl`, `nextgi_light_grid.glsl`, `nextgi_hit_lighting.glsl` |
| Copied files | None |

## GLSL Shader Execution Reordering extensions

| Field | Value |
|---|---|
| What | `GL_EXT_shader_invocation_reorder` (`hitObjectEXT`, `hitObjectTraceRayEXT`, `reorderThreadEXT`, `hitObjectExecuteShaderEXT`) and `GL_NV_shader_invocation_reorder` (`hitObjectNV`, `hitObjectTraceRayNV`, `reorderThreadNV`, `hitObjectExecuteShaderNV`) for reordering raygen shader invocations by hit object and a 16-bit coherence hint (material key). |
| Upstream | https://github.com/KhronosGroup/GLSL/tree/main/extensions/ext and https://github.com/KhronosGroup/GLSL/tree/main/extensions/nv |
| Version | Khronos GLSL extension specifications supported by the vendored glslang and #179 RT pipelines |
| License | Khronos specifications. Consulted, not copied |
| Read on | 2026-11-24, for issue #129 |
| Consulted by | The #129 implementer |
| Used in | `servers/rendering/renderer_rd/shaders/environment/nextgi_hit_lighting.glsl`, `servers/rendering/renderer_rd/environment/next_gi_hit_materials.cpp` |
| Copied files | None |

## Existing repository components reused

- Material hit groups, bindless tables, and pipeline library linking (#130, `next_gi_hit_materials.{h,cpp}`, `nextgi_hit_layout_inc.glsl`).
- Shared RT shadow visibility policy and inline `trace_shadow()` (#145, `next_gi_shadow_policy.{h,cpp}`, `nextgi_shadow_ray_inc.glsl`).
- D14 scenario light set filtering, physical light energy conversion, and omni/spot attenuation (`next_gi_relight.cpp`, `next_gi_src_relight.h`).
- SRC indirect texture and WRC probe sampling (`next_gi_src.h`, `next_gi_relight.h`, `next_gi_wrc.h`, `nextgi_wrc_sample_inc.glsl`).
- Forward+ GGX PBR BRDF formulation (Trowbridge-Reitz NDF, height-correlated Smith-GGX visibility, Schlick Fresnel, Lambertian diffuse) and reflection fog (`nextgi_gather_body_inc.glsl`).

## Shadow parity investigation, 2026-12-18

The lead asked on 2026-12-17 to look at how Unreal Engine renders shadows for hints. Under §19 that
means public material only: the pages below were read on 2026-12-18 by the shadow parity
investigation, together with the cvar dumps and light exports of the black-box UE 5.9 captures. No
Unreal Engine source, shader, plugin source or decompile was opened, nothing was recalled from such
source, and search queries named no project. Third-party cvar wikis, gists and forums that came up in
searches were not opened. They inform the foliage GI gaps: masked foliage in GI rays, two-sided foliage back-face lighting, and hit lighting on foliage. No code has been written from these inputs yet; the findings are
investigation notes. Copied files: none.

| What | Upstream | Version | License |
|---|---|---|---|
| Lumen GI and Reflections: Two-Sided Foliage backface gather, hit lighting for GI, Skylight Leaking, light functions | https://dev.epicgames.com/documentation/en-us/unreal-engine/lumen-global-illumination-and-reflections-in-unreal-engine?application_version=5.9 | UE 5.9 docs (updated 2026-11-11) | Public documentation; consulted, not copied |
| Lumen Technical Details: foliage in the surface cache needs Nanite, coverage colors, Indirect Lighting Scale, culling radius and Max Trace Distance, HWRT platforms | https://dev.epicgames.com/documentation/en-us/unreal-engine/lumen-technical-details-in-unreal-engine?application_version=5.9 | UE 5.9 docs | Public documentation; consulted, not copied |
| Lumen Performance Guide: Two-Sided Foliage and Subsurface pixels classed as foliage | https://dev.epicgames.com/documentation/en-us/unreal-engine/lumen-performance-guide-for-unreal-engine?application_version=5.9 | UE 5.9 docs | Public documentation; consulted, not copied |
| Ray Tracing Performance Guide: culling modes, coverage gaps | https://dev.epicgames.com/documentation/en-us/unreal-engine/ray-tracing-performance-guide-in-unreal-engine?application_version=5.9 | UE 5.9 docs | Public documentation; consulted, not copied |
| Shading Models: Subsurface Color as transmission mask | https://dev.epicgames.com/documentation/en-us/unreal-engine/shading-models-in-unreal-engine | UE 5.9 docs | Public documentation; consulted, not copied |
| Substrate overview: Two-Sided Wrap equals legacy Two-Sided Foliage | https://dev.epicgames.com/documentation/en-us/unreal-engine/overview-of-substrate-materials-in-unreal-engine | UE 5.9 docs | Public documentation; consulted, not copied |
| Release notes 5.0, 5.1, 5.2, 5.3, 5.5, 5.6, 5.7, 5.8: foliage backface, screen-trace skip, AO cap, hit-lighting foliage, AHS, surface-cache alpha removal | https://dev.epicgames.com/documentation/en-us/unreal-engine/unreal-engine-5.0-release-notes?application_version=5.0 (and the same pattern with `5.1`, `5.2`, `5.3`, `5.5`; `5-6`, `5-7`, `5-8` with matching `application_version`) | UE 5.0-5.8 | Public documentation; consulted, not copied |
| Wright, Narkowicz, Kelly, Lumen course (new read; already logged) | https://advances.realtimerendering.com/s2022/SIGGRAPH2022-Advances-Lumen-Wright%20et%20al.pdf | SIGGRAPH 2022 (UE 5.0 era) | Public course slides; consulted, not copied |
| Wright, Radiance Caching for Real-time GI: screen probes on pixels, adaptive 16/8/4 placement | https://advances.realtimerendering.com/s2021/Radiance%20Caching%20for%20real-time%20Global%20Illumination%20(SIGGRAPH%202021).pptx | SIGGRAPH 2021 (UE5 early access) | Public course slides; consulted, not copied |
| Console Variables Reference (cross-reference to the `vsm.md` row) | as above | as above | Public documentation; consulted, not copied |

## Hit irradiance, blocked sky rays and the short-range occlusion switch, 2026-12-22

Three confirmed defects in the light a ray hit receives. The changes were written from this repository's own
code and standard radiometry. No Unreal Engine source, shader, plugin source or decompile was opened or
recalled. Copied files: none.

### A hit reads the cache's irradiance

A diffuse surface reflects `albedo * E / PI`, where `E / PI` is the cosine-weighted mean of the incoming
radiance. Hit lighting multiplied the albedo by the World Radiance Cache's radiance along the normal instead,
for the front side and for the backlight term. The two agree only when the radiance is the same in every
direction: with a bright upper half and a black lower half, a surface tilted 80 degrees from straight up got 1
where the exact value is 0.587.

- `hl_wrc_irradiance()` averages the 8x8 texels of a probe's radiance tile, each weighted by its cosine and its
  solid angle. One bilinear tap reads 2x2 texels, from the point between them that their weights give, so a probe
  costs 8 to 12 filtered samples where the lookup along a direction costs one. `hl_wrc_irradiance_taps()` computes the
  taps once per lookup.
- No weight is negative and they sum to 1. The result is exact for constant radiance and never leaves the range of
  the probe's texels, so `nextgi_hl_wrc_gain_scale()` keeps one bounce of the cache's own feedback at or below 0.95.
- In a CPU comparison with the exact integral over the texels, the largest error was 0.008 for a probe with one bright
  half along X, 0.025 along Z, and 0.07 for a sky of radiance 1 over dark ground with a patch of radiance 5. Averaged over all
  facings, a texel's light counts 0.86 to 1.21 times what its solid angle gives.
- `hl_wrc_lookup()` holds the probe selection for both forms. It now moves each probe by its relocation offset
  and leaves out probes that were not traced yet or lie inside geometry, as `nextgi_wrc_sample()` does.
- The mirror fallback and ray misses still read the radiance along a direction (`hl_wrc_sample()`), with the
  same offsets and validity.
- The offsets are binding 68 of the shared hit layout. Every ray tracing stage declares it, and passes that do not
  light hits bind a black 3D texture.

A first version evaluated the L1 spherical harmonics that the cache also stores per probe (three fetches, no taps).
Review found three faults in it:

- A surface that faces away from a small bright source got less light than the darkest texel, or none: in a room of
  albedo 0.5 with one opening, 0 where the exact value is 0.71.
- `nextgi_wrc_project()` averages the 64 texels without their solid angles, which differ by a factor of 2.7. A source
  straight up came out about twice as bright as the same source on a diagonal.
- The harmonics are not the cache's own near translucent surfaces. `NextGIWRC::update()` leaves bindings 3 to 5 of
  the translucency probes' uniform set at the cache's textures, so their projection overwrites them, and
  `translucency_sh_*` is never written. That fault is older and still there. It affects the fog and forward
  translucency that read the harmonics, not hit lighting any more.

### A blocked sky ray returns the blocker's light

A hit outside the cache, without a surface cache page or a world cache entry, takes one cosine-weighted ray. A
blocked ray returned black, so the light its blocker reflects was lost. The ray is now a closest-hit material
ray. If the world cache has an entry where it hits, `hl_sky_bounce()` returns that light without the surface's own
emission. Otherwise `hl_blocker_radiance()` estimates the diffuse light that the surface reflects:

- the lights of its light grid cell, with the same attenuation and `indirect_energy` as other diffuse hits;
- one shadow ray at most. One light is picked in proportion to the luminance the surface reflects from it, and its
  light is divided by the chance of the pick, as `hl_shade_surface()` does for the lights past its budget. The mean
  is right in every channel, and no sample is brighter than the fully lit surface. A sample's hue is that of the
  picked light;
- the indirect light from its surface cache page, else from the World Radiance Cache if the surface lies inside it,
  else the flat ambient color in a scene without a sky.

It starts no further bounce. A bounce costs one material ray and at most one shadow ray (one any-hit query before),
plus the lookup's visibility rays (one if the nearest probe is visible, else up to eight) for a blocker inside the
World Radiance Cache. Emission, specular and transmission are left out. A blocker that no cache knows still returns
black when no light reaches it directly. In a scene without a sky the ray is now traced too: a blocked ray returns
the blocker's light where the flat ambient color used to pass through walls. The mirror fallback outside the cache
still returns black when blocked (`hl_visible_sky()`).

### A switch for the short-range occlusion

`rendering/global_illumination/nextgi/debug/short_range_ao` (0 to 1, default 1) scales the darkening of crevices, the
near visibility described below. The default is the full term, and 0 turns it off for A/B captures. It uses a free word
of the gather's parameters.

### Checks

CPU tests in `test_nextgi_hit_lighting.cpp`, `test_nextgi_hit_materials.cpp` and `test_nextgi.cpp` cover the
irradiance of constant, half-black and small-source probes, the blocker's bound and mean on colored surfaces, the
occlusion scale, and the compilation of the changed shaders with glslang, the Vulkan container and the Metal
container. None of the three changes has been rendered or timed on a GPU yet, and the Direct3D 12 container was not
run.

## The diffuse gather's probe denoiser, 2026-12-22

The probe denoiser (`NextGIGather::_denoise_probes()`, `nextgi_denoise_diffuse.glsl`) blurred the indirect light in
crevices. The change was written from this repository's own code, elementary statistics and CPU simulations of the
gather. Filtering by the measured noise is a known published idea (Schied et al., "Spatiotemporal Variance-Guided
Filtering", HPG 2017); the paper was not opened for this change. No Unreal Engine source, shader, plugin source or
decompile was opened or recalled. Copied files: none.

### The fault

Two 3x3 spatial passes ran before the temporal pass, so the history only ever held blurred probes. In a simulation
with 64-ray probes on a real depth buffer, 26% of the contrast between neighboring probes was left. The plane weight
rarely rejects a neighbor, because most of the blur comes from probes on the same surface. The third weight compared
the two probes' distances from the camera, which says nothing about their light.

### The order now

`nextgi_probe_denoise_steps()` holds the order, and a CPU test follows the data through it.

1. The temporal pass accumulates this frame's unfiltered probe means. Without a history they seed it.
2. The same pass accumulates the directional dipoles, which had no accumulation. It leaves the history length and the
   noise estimate alone. Its rejection tests are the same, so both signals always have the same length.
3. One spatial pass filters the accumulated means into `probe_mean_image`, which integration and rough reflections
   read. Its output never enters the history.

The temporal pass looks a probe up in the history with the previous view at this frame's jitter
(`NextGIView::prev_view_projection_same_jitter()`). Probe tiles are fixed on the screen, so the jitter must not move
them. With the previous frame's jitter a still camera read the history about half a pixel off in every frame, and the
2x2 lookup blurred it again each time: the contrast fell to 0.72.

The lookup measures the motion from the pixel the probe takes its surface from (`nextgi_denoise_anchor()`). Where the
edge of the image cuts a tile above its middle, that is the last row or column and not the middle of the tile. Measured
from the middle, a still camera read the last row at 1080 lines 6% of a probe off in every frame, and at 900 lines 31%.
Those probes settled at only 50% and 17% of their own light.

### The gate

- The temporal pass measures how much one frame of a probe differs from its average, as a relative variance of the
  luminance. An average of n frames already holds 1 / n of the frame, which shrinks the squared difference by
  1 - 1 / n, so it divides by that.
- The estimate is averaged over the same history, in a pair of RG16F textures with one texel per probe. The red
  channel is this estimate, and the green channel is the one of the history clamp below. `taa_resolve.glsl` and the
  world radiance cache already read and write RG16F storage images on every backend. The first design took the estimate
  from the current frame only. In the simulation that made the gate open and close by itself: the
  denoised probes changed by 1.8% RMS from frame to frame, against 1.0% for the unfiltered history and 0.9% now.
- The spatial pass averages the estimate over the 3x3 ring, weighted by each probe's history length, so newly
  revealed probes do not make the ring look quiet. Divided by n it is the noise left in the accumulated probe.
- A neighbor's weight is the plane and normal weight times `exp(-D^2 / (2 k^2 * 2 s^2))`: `D` is the relative
  difference of the two probes, `s^2` the noise left in one, `2 s^2` the variance of a difference, and `k = 2`.
- Up to 3 frames the gate is off and the probe gets the full 3x3 average. It closes in five steps up to frame 8. Once
  the noise estimate is right, closing it at once moved the contrast from 0.34 to 0.90 in a single frame.
- An average with a fixed weight of 1/17 does not stay at 1/17 of the noise. It goes on to 1/33. So the history length
  counts to twice the cap (`nextgi_gate_history_length()`), while the weight stops at the cap. At 1 / (length + 1) the
  estimate is within 15% of the true value at every length. Before, the settled probes had twice the noise estimate
  they should have, and the filter was wider than intended.
- Relative differences divide by at least 5% of the mean luminance around the probe. A fixed value would tie the
  filter to the exposure: in the simulation 0.02 lost contrast in a scene 500 times darker.

### Simulated result

Contrast is the slope of the probe-to-probe detail against converged probes. Noise is relative, RMS / typical. The
camera stands still.

| Frames | Contrast | Noise after the filter | Noise of the history alone |
|---|---|---|---|
| 1 to 3 | 0.34 | 0.058 / 0.044 at 1, 0.035 / 0.025 at 3 | 0.139 / 0.108 at 1, 0.080 / 0.062 at 3 |
| 4 | 0.42 | 0.032 / 0.023 | 0.069 / 0.054 |
| 6 | 0.67 | 0.038 / 0.026 | 0.057 / 0.044 |
| 8 | 0.94 | 0.045 / 0.028 | 0.050 / 0.038 |
| 48 | 0.98 | 0.025 / 0.017 | 0.025 / 0.019 |

The old order gave 0.26 contrast.

### A moving camera

A moving camera reads the history between probes, and every frame blurs it a little more. A 2x2 average lost up to
half of the contrast at ordinary speeds. The lookup is now a Catmull-Rom curve through the 4x4 probes around the
position (`nextgi_history_lookup()`), from the textbook formula. After 48 frames in which the lookup is off by the motion,
back and forth so that it stays on the same surfaces:

| Motion per frame | Contrast, 2x2 average | Contrast, 4x4 curve |
|---|---|---|
| none | 0.98 | 0.98 |
| 1 pixel, along one axis | 0.79 | 0.90 |
| 2 pixels, along one axis | 0.72 | 0.83 |
| 5 pixels, along one axis | 0.62 | 0.71 |
| 8 pixels (half a probe), along one axis | 0.59 | 0.67 |
| 2 and 1 pixels | 0.51 | 0.76 |
| 5 and 2 pixels | 0.36 | 0.55 |
| 8 and 8 pixels, the worst case | 0.25 | 0.31 |

- Every probe of the 4x4 passes the same depth and normal tests as before. A rejected outer probe takes the light of the
  inner one beside it, and no outer probe counts more than that one. The weights then always add up to more than 0
  (0.25 at least in the simulation).
- The curve overshoots at edges. A dark probe beside a lamp could go below zero, so the result stays within the range of
  the matching probes. That costs about 0.05 of the contrast at 2 and 1 pixels.
- The inner 2x2 alone decides whether a probe has a history, and gives its length and its noise.
- The 2x2 average also filtered noise. The filtered probes have 0.020 instead of 0.015 relative noise at 2 and 1 pixels.
  A still camera has 0.025.

Crevices still get softer when the camera starts to move, by about a fifth at 2 and 1 pixels per frame and by almost
half at 5 and 2, and sharpen again over 20 to 40 frames after it stops. The near visibility below is not part of the
history and stays sharp. This needs a look at a start and a stop in a moving test run.

### The history clamp

The clamp holds the history within the 3x3 mean of this frame, plus or minus 2.5 sigma. A small lamp reaches so few
rays that most frames miss it in the whole neighborhood. Those frames look dark and quiet, and the clamp cut the lamp's
light out of the history. The old order hid a part of this by blurring first.

The range is now at least 2.5 times the noise of a mean of the same probes: the history's own relative noise times its
light, divided by the square root of the number of probes on the same surface.

- This noise is measured in the largest color component, because the clamp limits each component. A blue lamp hardly
  changes the luminance: with the luminance's noise, a simulated room kept 34% to 72% of a blue lamp's light and 77% to
  100% of a red one's. The spatial filter compares luminances and still uses the luminance's noise.
- The clamp of the dipoles uses the same value. In the simulation the dipoles then keep 99% to 105% of a lamp's part,
  and 91% to 101% with the luminance's noise.
- A history of one frame has no noise estimate, so the second frame is not clamped. Clamping it cut the light of a lamp
  that 10% or 3% of the probes hit to 78% or 60% of the plain average of the same frames.
- A frame darker than the average adds at most 4 times the current estimate (two standard deviations) to the clamp's
  noise, once the history holds four frames. Light that goes out would otherwise count as noise and hold its own clamp open.
- For a probe without a matching neighbor the range follows the largest component of the light, because a dipole has
  components near and below zero.
- With fewer than four matching probes, itself included, one frame can hit a lamp with all of them. They then show no
  spread, and the noise of a dark history is small too. The clamp pulled the history up to the hit, whose light left only
  at 1/17 per frame. So the noise there scales with the larger of the history and this frame's mean. Four or more probes
  keep the history's light alone, because light that turns on reaches them faster that way.

The light kept from a lamp in one of seven colors, by how many probes hit the lamp in a frame. All probes lie on one
surface, in a room with gray light of 0.2, 0.5 and 1 times the lamp's:

| Probes that hit the lamp | Accumulated | After the filter |
|---|---|---|
| 90% | 1.01 to 1.05 | 1.01 to 1.05 |
| 70% | 1.01 | 1.01 |
| 50% | 1.00 | 1.00 |
| 30% | 1.00 | 1.00 |
| 10% | 1.00 | 0.99 to 1.00 |
| 3% | 1.00 | 0.97 to 0.99 |
| 1% | 1.01 | 0.86 to 0.92 |

The limit on dark frames causes the surplus at 90%: without it a white lamp has 1.00 there and not 1.05. In frames 2 to
12 after a start the accumulated light of white, red and blue lamps is 0.97 to 1.00 of the plain average of the same
frames, for 30%, 10% and 3%. The spatial filter takes more while its gate closes: for a lamp that 3% of the probes hit
the output falls to 0.77 in frames 5 and 6 and is back at 0.88 to 0.92 in frame 12.

The same for probes with fewer matches on their surface, in gray light of 0.2 times the lamp's:

| Probes that hit the lamp | 1 matching probe | 2 | 3 | 4 | 5 |
|---|---|---|---|---|---|
| 90% | 0.87 | 0.97 | 1.01 | 1.03 | 1.04 |
| 70% | 1.00 | 0.98 | 0.97 | 0.99 | 1.00 |
| 50% | 1.00 | 1.00 | 1.00 | 1.02 | 1.02 |
| 30% | 1.00 | 1.00 | 1.00 | 1.07 | 1.03 |
| 10% | 1.03 | 1.00 | 1.00 | 1.01 | 1.00 |
| 3% | 1.58 | 1.00 | 1.01 | 1.00 | 1.00 |
| 1% | 1.89 | 1.00 | 1.01 | 1.00 | 1.00 |

With the noise of the history's light alone, one matching probe (the probe itself) got 1.15, 3.18 and 5.96 times the
lamp's light at 30%, 10% and 3%, two got 1.20, 1.64 and 1.31 times, and three 1.14, 1.08 and 1.01 times.

How fast light goes out depends on the noise of one frame and on the number of probes to compare with. Light that falls
from 1 to 0.1 everywhere:

| Matching probes, itself included | Noise of one frame | After 2 frames | 5 | 10 | 20 | 30 |
|---|---|---|---|---|---|---|
| 9 | 14% | 0.13 | 0.12 | 0.11 | 0.11 | 0.10 |
| 9 | 30% | 0.18 | 0.15 | 0.13 | 0.12 | 0.11 |
| 9 | 50% | 0.29 | 0.19 | 0.16 | 0.13 | 0.12 |
| 2 | 14% | 0.18 | 0.13 | 0.12 | 0.11 | 0.11 |
| 2 | 30% | 0.41 | 0.29 | 0.24 | 0.18 | 0.14 |
| 2 | 50% | 0.80 | 0.68 | 0.53 | 0.33 | 0.23 |
| 1 | 14% | 0.25 | 0.17 | 0.15 | 0.13 | 0.12 |
| 1 | 30% | 0.69 | 0.57 | 0.45 | 0.29 | 0.20 |
| 1 | 50% | 0.89 | 0.76 | 0.59 | 0.37 | 0.25 |

Without the limit on dark frames a probe with no matching neighbor has 0.34 and 0.25 left after 2 and 10 frames at 14%
noise, and 0.74 and 0.50 at 30%. The limit raises the settled noise of such a probe by 1% and 2%, and does not change it
for 9 matching probes.

Light that rises from 0.1 to 1 everywhere. The last column is the value after 10 frames with the noise of the history's
light alone:

| Matching probes, itself included | Noise of one frame | After 2 frames | 5 | 10 | 20 | 30 | 10, history alone |
|---|---|---|---|---|---|---|---|
| 9 | 14% | 0.76 | 0.83 | 0.88 | 0.93 | 0.96 | 0.88 |
| 9 | 30% | 0.48 | 0.62 | 0.73 | 0.86 | 0.92 | 0.73 |
| 9 | 50% | 0.27 | 0.43 | 0.59 | 0.78 | 0.88 | 0.59 |
| 2 | 14% | 0.78 | 0.82 | 0.87 | 0.93 | 0.96 | 0.94 |
| 2 | 30% | 0.49 | 0.58 | 0.69 | 0.83 | 0.91 | 0.90 |
| 2 | 50% | 0.25 | 0.38 | 0.54 | 0.75 | 0.87 | 0.88 |
| 1 | 14% | 0.71 | 0.76 | 0.82 | 0.90 | 0.95 | 0.92 |
| 1 | 30% | 0.35 | 0.46 | 0.60 | 0.78 | 0.88 | 0.96 |
| 1 | 50% | 0.21 | 0.34 | 0.51 | 0.74 | 0.86 | 1.03 |

So probes with few matches wait longer for new light, about as long as the others.

Known errors:

- A small lamp that goes out looks the same as frames that miss it. Its light leaves only with the average, 1/17 per
  frame: 0.89, 0.74, 0.55, 0.30 and 0.16 are left after 2, 5, 10, 20 and 30 frames, for every color and for lamps that
  3% to 30% of the probes hit. At 60 frames per second half of it is gone after 0.2 seconds.
- A probe with no matching neighbor (foliage, rough rock) still gets too much light from a lamp that it hits only once
  in many frames. By the next hit it has forgotten most of its noise, so the hit pulls its history up: 1.58 and 1.89
  times the lamp's light where 3% and 1% of the probes hit it. In its first 12 frames it holds up to 1.7 times the plain
  average.
- The firefly clamp trims two of 16 rays, so a frame with three hits comes through much brighter than the others, about
  once in 200 frames at 30%. With a lamp of 20 in a room of 0.05, 16 rays and no matching neighbor the total light is
  1.43 times the true one for a white lamp that 30% of the probes hit (2.48 with the noise of the history's light alone),
  1.00 for a red or blue one, and 1.06, 1.17 and 1.27 at 3% (1.08, 1.44 and 2.13). With one matching neighbor it is 1.00
  to 1.01. Bright patches of 100 times the shade on 3% of the rays, like sun through leaves, give 1.05 (2.02), and the
  spread over probes and frames is 0.32 times the mean light (1.85).
- Plain noise makes a probe with no matching neighbor 0.8% too dark at 14% and 1.7% at 30%, and a probe with one 0.4% and
  1%.

### Checks

The arithmetic is in `nextgi_probe_gate_inc.glsl`, which the unit tests compile as C++ through a small header of GLSL
types (`tests/servers/rendering/glsl_shim.h`). So the tests run the shader's own lines and not a copy of them. The
probe rays, the directional factor and the near visibility below are tested in the same way.

CPU tests in `test_nextgi.cpp` cover the order of the passes, the gate (identical probes, a 40% step, new probes, the
fade, the width, a known variance before and after the cap, the exposure), the clamp (white, red, blue and neon lamps
that 3% to 90% of the probes hit, frames 2 to 12, lamps for 1, 2 and 3 matching probes, light that turns on for 1 and 2
and goes out for 1, 2 and 9, a direction), the lookup with a cut last row or column (1080, 900 and 1081 lines) and
without one (1440), the lookup between probes (a ramp along both axes, rejected probes, the range, the contrast after
48 frames of motion), and the compilation of all four modes with glslang and the Metal container. A test in
`test_nextgi_view.cpp` moves only the jitter and expects every probe to find its own history. Nothing has been rendered
or timed on a GPU yet, and the Direct3D 12 container was not run.

## The blue-noise tile, 2026-12-22

`godotnext/tools/blue_noise/generate.py` writes the 64x64 tile with two channels (`nextgi_blue_noise.h`) that the
gather, the near visibility, the reflections, hit lighting, the world cache, the ray traced shadows and the virtual
shadow maps share. It had two faults:

- 36% of the values were 255. The void-and-cluster pass marked a used texel with a value that later texels could
  exceed, so it ranked the same texels again and left the rest at the end.
- The distance in the kernel did not wrap around the tile's edges, which left a ridge. The order of the texels then was
  no better than random.

The tile now has each of the 256 values 16 times in each channel. Neighbors differ (a correlation of -0.25 to -0.30, 0
for white noise), and a 3x3 filter leaves 0.44 to 0.45 of the noise it leaves of white noise. The two channels are
unrelated (0.03). A test checks all of this.

`nextgi_blue_noise_inc.glsl` holds what the gather, the near visibility, the reflections, hit lighting and the world
cache share when they read the tile. Each of these passes only does its own fetch:

- A stored value becomes the middle of its level, `(value + 0.5) / 256`, so a ray never lands on the edge of its
  stratum. The shadow filters and the ray traced shadows use the stored value.
- The tile moves every frame by the fraction of the frame number times two constants. The frame number runs for as long
  as the application does, so its low 10 bits are used. A float has too few digits for the full number: 64 frames in a
  row had 16 different offsets after 4.2 million frames (19 hours at 60 frames per second) and 2 after 11.2 million. The
  white-noise paths of the gather, the jitter of the world cache's tiles and MegaLights' shadow map samples
  (`ml_trace_vsm.glsl`) mask the number too.

The probes and the near visibility on the canyon, against uniform random numbers:

| | Old tile | New tile | Random |
|---|---|---|---|
| Light of a probe, 64 rays, error of the mean | -3.5% | 0.0% | 0.0% |
| Light of a probe, 16 rays, error of the mean | -8.1% | +0.1% | +0.1% |
| Light, 64 rays, RMS error after 64 frames | 0.074 | 0.027 | 0.027 |
| Dipole, 64 rays, RMS error after 17 frames | 0.056 | 0.040 | 0.040 |
| Near visibility, error of the mean | -0.006 | 0.000 | 0.000 |
| Near visibility, RMS error after 64 frames | 0.016 | 0.005 | 0.005 |

Every reader's noise pattern changes with the tile, so images taken before the change are no reference for the grain.

## The screen probes' directional light, 2026-12-22

A probe gathers its light around the average normal of its 16x16 tile. `nextgi_probe_dir_scale()`
(`nextgi_probe_inc.glsl`) turns that into the light on a pixel with its own normal, from the dipole that
`MODE_PROBE_MEAN` stores per probe. Both parts were wrong and are replaced. No Unreal Engine source, shader, plugin
source or decompile was opened or recalled.

| Field | Value |
|---|---|
| What | Graham Hazel, "Converting SH Radiance to Irradiance", 2017: the nonlinear reconstruction of irradiance from the first two bands of spherical harmonics, with its derivation. The same model in the Geomerics talk "Reconstructing Diffuse Lighting from Spherical Harmonic Data", CEDEC 2015, with the cases it lies between. |
| Upstream | https://grahamhazel.com/blog/2017/12/22/converting-sh-radiance-to-irradiance/ and http://www.geomerics.com/wp-content/uploads/2015/08/CEDEC_Geomerics_ReconstructingDiffuseLighting1.pdf (read from the Internet Archive) |
| License | Public article and talk; formulas only. Consulted, not copied |
| Read on | 2026-12-22 |
| Used in | `nextgi_probe_inc.glsl`, `nextgi_gather_body_inc.glsl`, `nextgi_reflect.glsl`, `next_gi_gather.h`, `test_nextgi.cpp` |
| Copied files | None |

### The dipole

The dipole is the integral of luminance * direction over the integral of luminance, over the solid angle of the
hemisphere. Its length `r` goes from 0 (no direction) to 1 (all light from one direction), as Hazel's `|R1| / R0`.

The rays are cosine distributed, so each one was weighted by `1 / max(cos, 0.25)`. The limit dropped half of the solid
angle below 14.5 degrees of elevation: constant light gave 0.56 of the normal instead of 0.5. Without the limit the
weight is right on average, but its variance has no bound. The rays are also stratified, so
`nextgi_probe_ray_stratum()` now gives each ray the exact solid angle of its stratum and spreads the direction evenly
over that solid angle. Averaged over the jitter, constant light then gives half the normal, with 8, 16 and 64 rays.

The rows of strata follow the number of rays (`nextgi_probe_strata()`). The Medium preset's 8 rays on a stride of 4 took
two rows out of four, so they covered only the half of the cosine-weighted hemisphere around the normal and never saw
light near the horizon. They now fill two rows of twice the height.

In a simulation of 64-ray probes on a real depth buffer (a canyon in shadow, where `r` is 0.76 at the median), the
error against converged dipoles went from 0.059 to 0.041 after 17 frames, and the pull toward the normal from +0.034
to -0.005. With 16 rays the error went from 0.120 to 0.107.

### The irradiance

With `q = (1 + cos) / 2`, where cos is the angle between the dipole and the normal:

    E(n) = a + (1 - a) * (p + 1) * q^p,  p = 1 + 2r,  a = (1 - r) / (1 + r)
    factor = clamp(max(E(pixel normal), 0.05) / max(E(tile normal), 0.05), 0.05, 4)

- `(1 - a) * (p + 1)` is `4r`, which is how the shader writes it. The mean of `q^p` over the sphere is `1 / (p + 1)`,
  so the mean of `E` is 1: the total light is kept.
- The range is `4r`. At `r = 1` it goes from 0 to 4, the irradiance of a point light facing toward it.
- For a small `r` it becomes `1 + 2r cos`, the exact irradiance of the first two bands.
- `E` is never negative and grows with cos. The upper limit of the factor is the model's own maximum.

It replaces `1 + 0.85 dot`, which has less than half of the exact slope, and it uses the pixel's own normal. The normal
bent toward open space hid most of the relief: occlusion already has its own term, the near visibility below.

### Simulated result

The light of a probe at every shadow pixel, turned to the pixel's normal, against 144 rays around that normal
(897,464 pixels). The errors are of the logarithm.

| Factor | RMS | Mean error | Slope (1 is exact) |
|---|---|---|---|
| None | 0.312 | +0.112 | 0 |
| `1 + 0.85 dot`, bent normal (before) | 0.302 | +0.129 | 0.05 |
| `1 + 0.85 dot`, pixel normal | 0.246 | +0.083 | 0.22 |
| `1 + 2 dot` (linear L1) | 0.196 | +0.060 | 0.43 |
| Now | 0.155 | +0.021 | 0.71 |

- The rough reflections read the same factor along the reflected direction. Against 256 rays of a GGX lobe on 30,000
  pixels the RMS error went from 1.114 to 0.720 at roughness 0.4, from 0.580 to 0.419 at 0.6, from 0.314 to 0.241 at
  0.8, and from 0.245 to 0.191 at 1.0.
- Hit lighting has its own reflection pass (`nextgi_reflect.glsl`), which used the probes' light without any factor. It
  now reads the dipoles too. Without them a rough reflection at the roughness limit was on average 1.35 times as bright
  as a traced one on open ground and up to 1.6 times in crevices, with the near visibility of the next section applied.
- With hit lighting for diffuse GI, the rays of both passes are marked before the probes have their light, so the rough
  pixels never read them and took the world cache instead. `shade_reflections_combined()` now marks the rough pixels
  in a second dispatch, after the probes are denoised. The first dispatch writes only the traced pixels and the
  background, so every pixel is written once. The second one is timed with the reflections, as "NextGI Hit Lighting".
- After 17 frames of accumulation the noise of the factor at the probes is 0.007, against 0.003 before.
- Known error: the model lies between the exact answers for an even hemisphere and for one bright direction. Under an
  even sky it is too dark: 0.89 instead of 0.93 for a normal tilted by 30 degrees, 0.63 instead of 0.75 at 60 degrees.
  The old factor was too bright there by about as much (0.96 and 0.85). A rough reflection of an even sky at a grazing
  angle gets too dark in the same way.
- The history averages dipoles, not light, so a frame that misses a small bright light counts as much as one that hits
  it. With 64 rays this adds little (an error of 0.0225 against 0.0205), with 16 rays more (0.062 against 0.041).

### Checks

CPU tests in `test_nextgi.cpp` cover the strata, the dipole of known lights, the mean, range, slope and sign of the
irradiance, and the factor (equal normals, limits, even light, a gap in a canopy). The probe mean, integrate and
reflection passes of both ray tracing tiers compile with glslang and the Metal container. Nothing has been rendered or
timed on a GPU yet, and the Direct3D 12 container was not run.

## Near visibility: the darkening of crevices, 2026-12-22

A screen probe holds the light of a 16x16 pixel tile, so gaps between blades, bricks or pebbles that are narrower than
that get the light of the open ground next to them. `nextgi_near_visibility()` (`nextgi_near_visibility_inc.glsl`)
measures how much of the light over a pixel the depth buffer leaves open within 16 pixels, and
`nextgi_near_occlusion()` (`scene_forward_clustered.glsl`) darkens the light with it. They replace the gather's
short-range occlusion, which had a fixed weight of 0.78 and treated every depth sample as a wall of endless depth. The
code was written from the publications below and from this repository's own code. No Unreal Engine source, shader,
plugin source or decompile was opened or recalled.

| Field | Value |
|---|---|
| What | Jorge Jimenez, Xian-Chun Wu, Angelo Pesce, Adrian Jarabo, "Practical Real-Time Strategies for Accurate Indirect Occlusion", 2016: the cosine-weighted integral of a slice (Equation 7) and the multi-bounce fit (Equation 33). Olivier Therrien, Yannick Levesque, Guillaume Gilet, "Screen Space Indirect Lighting with Visibility Bitmask", 2023: a bit mask of sectors, and occluders with a finite thickness. Daniel Wright et al., "Radiance Caching for Real-Time Global Illumination", SIGGRAPH 2021 Advances: small-scale occlusion as a separate term next to screen probes. Unreal Engine 5.2 release notes (public documentation): the albedo of the multi-bounce fit is limited, for more occlusion where bright and dark surfaces meet; the public list of console variables gives 0.5 |
| Upstream | https://www.activision.com/cdn/research/Practical_Real_Time_Strategies_for_Accurate_Indirect_Occlusion_NEW%20VERSION_COLOR.pdf, https://arxiv.org/pdf/2301.11376, https://advances.realtimerendering.com/s2021/index.html, https://dev.epicgames.com/documentation/en-us/unreal-engine/unreal-engine-5.2-release-notes?application_version=5.2 and https://dev.epicgames.com/documentation/en-us/unreal-engine/unreal-engine-console-variables-reference |
| License | Public papers, talk and documentation; formulas and published settings only. Consulted, not copied |
| Read on | 2026-12-22 |
| Used in | `nextgi_near_visibility_inc.glsl`, `next_gi_gather.h`, `scene_forward_clustered.glsl`, `test_nextgi.cpp` |
| Copied files | None |

### The visibility

- Three slices through the view direction per pixel, turned by blue noise, with four steps to each side. The steps
  grow with the square, from 1.5 to 16 pixels. The probes hold the occlusion of everything larger, so the reach is
  their spacing and not a length in the world.
- A slice has 32 sectors, and each holds the same share of the slice's light. The paper's sectors have equal angles.
  With equal shares the visibility is the number of open sectors. The share below an angle is Equation 7 divided by
  the whole slice, `cos(gamma) + gamma sin(gamma)`, where gamma is the angle of the normal in the slice. The rounding
  to sectors is dithered, so it is right on average.
- A depth sample covers the angles between its front and its back. The depth buffer does not show the back, so an
  occluder is taken to be as deep as it is wide: twice its distance from the view ray. Light passes behind a thin
  blade. A length in the world would need tuning per scene and would change with the distance.
- The slices are averaged by the light each one holds.
- The normal is the one of the depth buffer, from the nearer neighbor on each axis. The probe light already follows the
  normal map. Samples within 1 degree of the surface's plane do not count, so a flat surface is exactly 1 at every
  angle to the camera.
- Positions are in view space. World positions lose the precision of a pixel far from the origin.

### Where it applies

- The gather's last pass writes it to its own R8 image (`RB_TEX_NEAR_VISIBILITY`), at the size of the ambient image. It
  is not part of the ambient image, because the albedo is not known there and because the ambient's temporal filter
  would smear it.
- The opaque pass reads it with the ambient image's coordinate, in every shader variant that reads NextGI's ambient, and
  multiplies the ambient light by `max(V, G(V, albedo))`. G is the multi-bounce fit: light that bounces between the
  walls lifts a bright crevice more than a dark one. The albedo counts as at most 0.5.
- Reflections rougher than the limit for reflection rays come from the same screen probes, so they take the same factor.
  Traced reflections do not: their rays already hit the crevice's walls. The next section has the details.
- Transparent surfaces, views without NextGI, the Reflections Only mode and Lumen Lite do not use it.
- SSAO has its own texture and stays a separate term. With both on, each darkens once, and the image gets darker than
  with NextGI alone.
- `rendering/global_illumination/nextgi/debug/short_range_ao` scales it.

### Rough reflections at the roughness limit

A reflection above the limit (`nextgi_max_roughness_to_trace`, capped by the quality preset) is the light of the screen
probes. The opaque pass multiplies it by the same `max(V, G(V, albedo))` as the ambient.

- It is applied in the opaque pass and not in the reflection image. The specular denoiser filters rough and traced
  pixels together where a tile has both, and it would carry the darkening into traced pixels.
- The image's alpha stays 1 for rough pixels. Alpha 0 would select the ambient image as the reflection, but the upsample
  averages alpha, so pixels next to a traced surface would mix in the sky.
- The choice reads the prepass's roughness, as the reflection pass does. The opaque pass's own roughness can be higher:
  the roughness limiter, on by default, runs only there and raises it on bumpy surfaces. Decals change it too. With the
  normals of the canyon below at 4K, the limiter alone takes 36% of the pixels in crevices (V below 0.7) from a roughness
  of 0.3 to above 0.4.
- The factor does not fade in above the limit. A traced reflection just below it is already dark in a crevice, so with a
  factor of 1 at the limit the step would depend on V: from -12% on open ground to +62% in the deepest crevices, instead
  of -12% to -29%.

The simulation is the canyon of the previous section: the light of the probes along the reflected direction against 256
rays of a GGX lobe at roughness 0.4, on 40,000 shadow pixels. The step is the change from a traced reflection to a rough
one at the limit.

| V | Pixels | Step without the factor | Step with it |
|---|---|---|---|
| Below 0.5 | 2% | +62% | -29% |
| 0.5 to 0.6 | 2% | +28% | -23% |
| 0.6 to 0.7 | 4% | +14% | -21% |
| 0.7 to 0.8 | 7% | +2% | -20% |
| 0.8 to 0.9 | 12% | -4% | -16% |
| 0.9 to 0.97 | 22% | -9% | -14% |
| Above 0.97 | 51% | -12% | -12% |

- Open ground has a step of -12% from the probes themselves, which hold a blurred light. The factor adds at most 17
  points to it, in the deepest 2%. Without it the step is smaller where V is between 0.6 and 0.97 and changes sign below.
- In endless grooves under an even sky, a test finds the same: with the factor the step is less than 0.7 of the step
  without it, for openings from 60 to 170 degrees, and it goes to 0 for flat ground.
- The lobe loses about as much light in a crevice as the diffuse light does, relative to open ground: 0.55 for the
  reflection and 0.68 for the diffuse light at V below 0.5 and roughness 0.4, 0.62 at 0.6 and 0.67 at 0.8. So the factor
  does not depend on the roughness.
- Known error, the same as for the diffuse light: the probes already hold a part of the occlusion. Where V is below 0.7
  the mean error of the logarithm goes from +0.26 to -0.26 for the diffuse light, from +0.23 to -0.30 at roughness 0.6
  and from +0.20 to -0.32 at 0.8.
- `specular_occlusion` in the opaque pass, which is upstream's, takes a dark ambient as a sign of occlusion and darkens
  the reflections of non-metals with it. It now reads the ambient without the near visibility
  (`nextgi_near_ambient_loss`). With the darkened ambient, a rough reflection in a crevice lost the same light twice, and
  a traced one lost it once although its rays already hit the walls. In an earlier frame of the engine, 36% of the
  canyon's shadow pixels were dark enough for that.

### Simulated result

The shader's own functions, run on the CPU on known surfaces and on a depth buffer of a canyon in shadow.

| Surface | Result | Reference |
|---|---|---|
| Planes from 0 to 85 degrees, 0.3 to 2000 m away | 1 | 1 |
| Groove, 90 degrees | 0.64 | 0.50 |
| Groove, 60 degrees | 0.40 | 0.25 |
| Canyon, 520x520 pixels, 16 frames, mean | 0.917 | 0.923 |

- The references of the grooves are exact, for walls of endless depth. The reference of the canyon is a second
  implementation of the same method in Python. The two differ by 0.020 per pixel (root mean square), against 0.012
  between two runs of the reference with different noise.
- Known error: narrow grooves come out too open, because light passes behind an occluder of a finite depth. The error
  keeps thin objects from casting wide dark halos.
- The noise of one frame is 0.054 (standard deviation of the logarithm). Only the temporal filter of the image (TSR,
  TAA or Ray Reconstruction) averages it. Under a camera jitter the noise takes a new pattern every frame
  (`nextgi_near_noise_frame()`), so the average goes on past the period of the jitter: with the 8 patterns of an 8-frame
  jitter the RMS error would stay at 0.011, and it falls to 0.005 in 64 frames. Without a jitter nothing averages the
  noise, so it holds still.
- An orthographic camera with a size of 5 m and a far plane at 4000 m does not have the depth precision for it at 4K:
  flat surfaces fall to 0.99 on average. A size of 20 m, or a far plane at 500 m, gives 1.
- A pixel with neither neighbor on one axis (between the sky and the edge of the image) has no normal and uses the
  view direction.

### Checks

CPU tests in `test_nextgi.cpp` cover the integral against a numeric one, the sectors of an occluder, planes, grooves,
depth steps and the sky, the multi-bounce curve, the layout and the binding of the pass, and the rules for when a view
uses it, for reflections too. The integrate and reflection passes of both ray tracing tiers compile with glslang and the
Metal container, and the scene shader compiles with glslang in ten variants that read it (ubershader, lightmap,
multiview, visibility resolve and G-buffer lighting among them), the two compute forms also with the Metal container.
Nothing has been rendered or timed on a GPU yet, and the Direct3D 12 container was not run.

## The specular of a hit, 2026-12-25

A hit now reflects what its material says. Until then every hit used a head-on reflectance (F0) of 4%, the value of the
default `specular` of 0.5, for the light that bounces off it and for its mirror bounces. Rock with a specular of 0.25
reflects 1%, so its bounced light came out too strong and too white.

- `nextgi_hit_brdf_inc.glsl` holds the BRDF. Its F0 and its Fresnel term, with F90 falling below 1 when F0 is under 2%, are
  those of the rasterizer (`F0()` and `light_compute()` in `scene_forward_lights_inc.glsl`) and of the path tracer
  (`nextgi_reference_pt_inc.glsl`). No outside input was read.
- The specular travels in the upper 8 bits of the payload's instance word, because an instance custom index has 24 bits.
  Steps of 1/254 hold the default of 0.5 exactly, so materials with the default specular are shaded as before.
- Simplified materials carry it in the free upper 8 bits of `NextGIHitSurface.flags`.
- For the red rock of a canyon (albedo 0.30, 0.17, 0.12, roughness 0.9, specular 0.25, sun at 45 degrees) the constant
  4% added 0.020 of white to the albedo; the material's own value adds 0.005.

A doctest in `test_nextgi_hit_lighting.cpp` runs the shader's own functions on the CPU.

## Sky light in narrow gaps, 2026-12-25

`tests/gap_light` compares the light between walls with the path tracer, in groups by how much of the sky a pixel sees.
Five changes came from it. All are this project's own; no outside input was read.

- **The firefly clamp left the sky out.** In a gap a few of a probe's 64 rays see the sky and the others see dark rock, so
  the clamp (mean plus 3 sigma, without the two brightest rays) cut the sky's rays: ground that sees 5% to 35% of the sky
  lost 12% to 22% of its direct sky light. A ray that sees the sky is now marked (`NEXTGI_PROBE_RAY_SKY`), stays out of the
  clamp's statistics, and is limited only at 16. A ray that reads the world radiance cache gets the mark when cache rays
  that left the scene (the visibility atlas holds 0 for those) make up at least half of the interpolation weight and the
  light is at most twice as bright as the sky. Everything else is a surface or a lamp and goes through the clamp.
- **The two brightest hits never judge themselves.** The clamp leaves them out of its mean and spread however few rays hit
  something (with 8 rays per probe only the brightest: two of eight are no accident). The sky's rays count as usual light
  where they are more than an eighth of the probe, in full from three eighths on, and always when under four hits are
  left. So a lone lamp over open ground still has something to stand out from, and sunlit ground beside shade is not cut
  for being brighter than the shade alone (`NextGIProbeRays`).
- **Three or more bright rays are no accident.** For the rays that hit something the limit is now at least twice the third
  brightest ray (`nextgi_probe_ray_limit()`), so a sunlit patch in a dark place keeps its light.
- **The sky is read at the width of the ray.** The world radiance cache read the sky once per texel, always in the same 64
  directions, though a texel covers 25 degrees. A sky with a bright side came out up to 11% too bright or too dark,
  depending on where that side was. A texel now holds the mean of 4x4 directions weighted by solid angle, and a gather ray
  reads the sky map's level that matches the angle between two rays (`nextgi_sky_mean_inc.glsl`). That needs the default
  `rendering/reflections/sky_reflections/texture_array_reflections`: without it the map's levels are filtered for
  roughness, and both read its first level. A sky shader's NaN or infinite texels are removed when the map is drawn.
- **A screen hit on a hidden side is not used blindly.** See the screen march in `nextgi-swrt-trace.md`.

What remains: the cache blurs the sky over its 25 degree texels, which costs open ground about 5% under the check's very
uneven sky and at most 4% under the Valley sky, and thin dark lines stay where a wall meets the floor.

## Bounce strength, 2026-12-26

`Environment.nextgi_bounce_strength` (0 to 1, default 1) controls how much light NextGI transfers from one surface
to another. In the canyon, black-box UE 5.9 captures show less bounce light than a path-traced reference. The comparison
scenes use 0.7. The renderer defaults to full transfer after accounting for the material. The implementation uses this
project's own measurements and code.

- **Each bounce scales the incoming light once.** A camera or a mirror sees the full light leaving the surface. The
  surface cache gather, world radiance cache, screen probes, blocked sky rays in hit lighting, the multi-bounce term
  in `nextgi_near_occlusion()` and each step of the optional world cache scale light arriving from surfaces. Light
  arriving directly from the sky keeps its full strength.
- **The world radiance cache stores scaled light.** Each texel can mix the sky with several surfaces. A probe ray that
  misses and reads the cache records `NEXTGI_PROBE_RAY_CACHED` in its alpha so the clamp pass leaves that light alone.
  The first experiment applied 70% twice, passing only 49% of the cached light. A hit on a surface with no cache page
  uses the light arriving there as a fallback. Passing it on to another surface counts as one more bounce.
- **Traced reflections.** Below full strength a hardware ray continues to the surface, even past the usual cache
  handoff. The final shading pass limits the occlusion it infers from dark ambient light on the traced part of a
  reflection. At zero strength this prevents a sunlit floor from disappearing in a mirror. Material occlusion still
  applies. Uncached surfaces and distant software ray hits can use the dimmer cache value.
- **Changing the strength** restarts the same settling sequence as streaming surface cache pages. One sweep can
  still gather light at the old strength from the other cache. The translucency volume also drops its old history.
- **At the default** the scale factors are 1, the usual reflection handoff applies and the specular floor is zero.

The Metal check in `tests/bounce_strength` measures a wall facing a sunlit floor, a dark wall under an even sky,
a closed room lit through several bounces and a mirror looking behind the camera. It compares a running view after
a change with one that started at the lower strength. The software tier waits for the voxel lighting to finish tracing
before measuring. Two deliberate errors failed the wall check at half strength. Scaling cached light twice yielded
0.27 of the original light, while leaving the rays unscaled yielded 0.92.

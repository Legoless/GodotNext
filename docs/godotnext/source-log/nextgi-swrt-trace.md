# NextGI software ray trace source log

The plan's clean-room protocol (§19) requires a source log per subsystem. This file
records every outside input used for the software trace of gather, reflection and
SDF shadow rays (#186).

## No outside input

The march, the screen-to-SDF order, the 1.5-voxel self offset, the 2 m detail
range, the froxel grid and the WRC handoff were written from the plan (§21.2 L5)
and the issue. No Unreal Engine source, shader, plugin, NvRTX sample or
decompile was opened.

## Public documentation (2026-11-12, #186 steps 4 and 6)

- Epic, Unreal Engine 5.9 console variable reference
  (https://dev.epicgames.com/documentation/unreal-engine/unreal-engine-console-variables-reference,
  read 2026-11-12): `r.Lumen.HardwareRayTracing.PullbackBias` default 8.0,
  "the pull-back bias when resuming screen-traced rays". The plan's §21.2.6 row
  cites the 5.8 console-variable page for the same variable. Unreal's default
  unit is a centimeter, so the start value of the bias is 0.08 m. The Lumen
  technical-details page
  (https://dev.epicgames.com/documentation/unreal-engine/lumen-technical-details-in-unreal-engine?application_version=5.8)
  says screen traces hand over "if no hit is found, or the ray passes behind a
  surface"; the march here stops where the ray leaves the screen or is behind
  the depth buffer (beyond the hit thickness). No shader or source was
  opened. The rest is this project's own: the bias is taken back from the last
  point before the stop, which the march saw in front of the depth buffer;
  each point is the point of the ray that projects to the pixel
  (perspective division, textbook); on the software tier the bias grows to one
  voxel of the SDF level at that point, a resume point within that voxel of
  the origin starts at the origin, a resumed ray has no start-of-ray escape
  rule, and Detail mode's 2 m range still ends 2 m from the surface the ray
  left.
- Epic, Mesh Distance Fields in Unreal Engine 5.8
  (https://dev.epicgames.com/documentation/en-us/unreal-engine/mesh-distance-fields-in-unreal-engine?application_version=5.8,
  read 2026-11-12): two-sided distance fields for foliage, a translucent shell
  rather than a solid. Used only to confirm the plan's §21.2.6 row that a
  two-sided shell is traced from either side. The card's back face, which
  relocates a world-radiance probe, follows the hardware tier's back-face hit
  on `cull_disabled` triangles. The card rule is this project's: a two-sided
  mesh whose own bounds are thinner than two of its finest SDF voxels along one
  local axis is a flat card with that axis as its normal, resolved from the
  instance that was hit (the detail march's instance, else the two-sided
  instance whose mesh SDF is nearest the hit); any other two-sided mesh keeps
  the SDF gradient normal and has no back face. No shader or source was opened.

## The screen march through the depth pyramid (2026-12-25)

`nextgi_screen_march_inc.glsl` replaced 24 even samples per ray, which stepped
over ledges and posts. It walks the cells of the existing Hi-Z pyramid
(`screen_space_reflection_hiz.glsl`): it skips a cell when the ray stays in front
of the nearest depth in it and looks one level finer otherwise, down to single
pixels, for at most 64 cells. That is the common hierarchical-Z traversal; the
reference was this repository's own `screen_space_reflection.glsl` (Godot, MIT),
which names the articles it follows. The rest is this project's own: the slope of
the depth inside a pixel with a minmod limiter (a textbook slope limiter), the
10% hit thickness kept from the sampled march, the rule that goes coarser only in
a new parent cell, and the returned end of a miss. A ray that stays free to its
end is traced from its origin, because the ray tracing scene also holds what the
camera does not draw. On the hardware tier the gather's march starts at the
visible surface, while its world trace starts at the origin that is pulled clear
of the coarser ray tracing mesh. Checked in `test_nextgi.cpp` ("The screen march
...") and by `tests/screen_pullback`.

A diffuse ray can also meet a surface from behind: a ray from the ground to the
near wall of a gap passes behind the wall's top edge on screen. The color there is
that of the sunlit top, not of the dark side the ray met, and gaps seen from above
got up to 1.4 times their bounced light. When the normal at the hit pixel points
along the ray, the world trace now looks for a surface up to the hit thickness
behind that point and its shading is used. When that place is beyond the world
trace's end, the ray reads the world radiance cache there, as any other ray does.
The screen's color stays only when the trace covered the place and found nothing. Reflections do not have this test yet.
Checked by `tests/gap_light`.

Global hits shade through `nextgi_voxel_lighting_inc.glsl`. That include's
R11G11B10 layout is already logged in
`docs/godotnext/source-log/nextgi-voxel-lighting.md` (Khronos EXT_packed_float,
consulted, not copied). This change does not re-copy that layout.

## Copied files

None.

## Mesh-SDF shadow rays of the SRC relight (#186 step 5)

Epic's public console-variable reference (Unreal Engine 5.8 and 5.9 documentation):

- https://dev.epicgames.com/documentation/unreal-engine/unreal-engine-console-variables-reference?application_version=5.8

Consulted 2026-11-12 (the plan's §21.2.6 row cites it).
`r.LumenScene.DirectLighting.OffscreenShadowing.TraceMeshSDFs` defaults to 1: Lumen's
surface-cache direct lighting traces off-screen shadows against mesh signed distance
fields instead of the lower-resolution global SDF. How UE selects the meshes it traces is
not described there. The per-light candidate lists (the instances whose mesh-SDF bounds
overlap the light's range sphere), the per-ray cap of 8, the 192-step march, the
inside-the-solid occlusion rule and the global-SDF fallback are this change's own design
and start values. No Unreal Engine source, shader, plugin, NvRTX sample or decompile was
opened.

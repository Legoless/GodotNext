# Tools

Scripts for the UE 5.9 versus GodotNext comparisons and the GPU soak.

The heavy files stay in the gitignored `local/godotnext-tools` directory: photogrammetry scenes, the Godot project, Unreal projects, renders, Blender, Mesa, SCons, Python virtualenvs, and the Vulkan validation layers. These scripts read and write that directory.

- `ue59-real-scenes/` builds the comparison scenes and runs the 4K captures.
- `ue59-compare/` drives the small Unreal comparison project stored with the scene data.
- `soak_1h.py` runs the one-hour GPU soak.

## Paths

The scripts work out their paths when they run. These environment variables override them:

- `GODOTNEXT_ROOT`: the repository root. Default: the checkout the script is in.
- `GODOTNEXT_TOOLS_DIR`: the heavy-data directory. Default: `<repo>/local/godotnext-tools`. The paths in `scene_specs.json` and `scene_specs_4k.json` are relative to it; an absolute path is used as it is.
- `UE_ROOT`: the Unreal Engine 5.9 install, the folder that holds `Engine/`. Every step that runs Unreal needs it, and there is no default. The runners also look in its `Engine/Saved` folders for screenshots and CSV profiles.
- `UE_EDITOR` and `UE_EDITOR_CMD`: the `UnrealEditor` and `UnrealEditor-Cmd` binaries. Default: `$UE_ROOT/Engine/Binaries/Linux/`.
- `GODOTNEXT_DROP_DIR`: the folder the comparison viewers copy their pages into, `godotnext-ue59-comparison` (4K) and `godotnext-ue59-comparison-v3` (1080p). Each build replaces its own page folder. Default: `<repo>/local/comparison-page`.

The Blender and Unreal scripts read the same variables. The capture runners start the Unreal scripts from this folder and pass them `GODOTNEXT_TOOLS_DIR`.

## Diagnosing shadow differences

For a black-box UE game capture, call `shadow_survey.export_world(unreal, world, directory)` at a settled camera pose. Use a fresh directory under the ignored `local/` tree for each pose. The survey reads public component properties, including hidden primitives. It records light settings in `summary.json` and world bounds and transform ranges in `groups.jsonl`. Each range starts at record `begin` in `placement.bin` and spans `count` records. A bounds intersection only identifies a candidate caster. Confirm it with a controlled render. Reject incomplete surveys and exclude frames with streaming failures from image comparisons.

To separate display grading from shadow visibility, `ue59-real-scenes/shadow_grade.gd` provides an optional 1D curve for a private copy of the GodotNext camera environment. Call `apply(environment, levels)` with a `Vector3` of display RGB minimums in 8-bit levels. It enables adjustments and replaces the color correction texture. Keep the levels fixed for the take and retain an unmodified control. Compare local shadow detail alongside the full-frame scores.

Run `python3 -m unittest discover -s tools/ue59-real-scenes -p 'test_shadow_survey.py'` for the survey tests. Run the GodotNext editor with `--headless --path <test-project> --script <absolute-path-to-test_shadow_grade.gd>` for the curve checks. Neither test needs Epic sample content.

## Reviewing two recordings

Use the same camera transforms, field of view, resolution and frame order in both engines. Confirm the capture settings and camera poses from the run manifests before comparing. Keep the frames and reports in `local/`.

```sh
python3 tools/ue59-real-scenes/compare_recordings.py local/reference/frames local/candidate/frames > local/comparison.json
```

The script requires NumPy and OpenCV with FFmpeg support (`opencv-python-headless`). It expects 180 frames at 3840×2160 and 30 fps by default. Use `--frames`, `--width`, `--height` and `--fps` for other captures. PNG folders need consecutively numbered opaque RGB or RGBA files starting at 0 or 1. PNGs have no timestamps, so the frame rate comes from the capture settings. Video inputs are decoded for review and may include compression and color conversion errors.

For live comparisons, `compare_frame_pairs` accepts an iterator of `(reference, candidate)` pairs in OpenCV's unsigned 8-bit BGR format. Check timestamps and camera poses before yielding each pair. The function measures the same native pixels and motion as the file reader. It keeps at most two prior frame pairs for pixel comparisons, so the capture loop can reuse its buffers without saving two entire image sequences.

Pass an `on_measurement` callback to inspect a completed frame record while the original pixels are still available in the producer's rolling buffer. Frame N is reported when N + 1 arrives, after the flash checks. The final frame is reported at the end of a complete sequence. Check that the comparison returned successfully before accepting any partial evidence.

RGB error and PSNR use all native pixels. The motion check compares 8×8 block luminance with both neighbors. `flash_candidates` ranks one-frame changes that also appear in the difference between recordings. `repeat_candidates` lists frames where only the candidate repeats its previous frame. Step through each flagged frame and its neighbors to distinguish lighting glitches from moving edges or newly visible surfaces. The script does not align, crop or recolor either recording.

Use `--track-steps` to look for brightness jumps that persist beyond the next frame, such as a shadow or mesh popping in. The extra check tracks motion between successive luminance grids within each recording. It rejects inconsistent forward and backward tracks and averages changes over 5×5 blocks. `step_candidates` ranks frames by the area of changes above the threshold after accounting for a similar change nearby in the reference. Check `tracked_step` for the peak location, tracking coverage and median motion in pixels. Inspect disocclusions separately, especially when tracking coverage is low.

With `--track-steps`, `return_candidates` also looks for light leaks and shadows that change abruptly and then change back after 2–30 frames. It follows affected blocks back through consistent motion tracks. Inspect the frame before `start`, the affected interval, and `end`, the first frame after the reversal. A pair of opposite steps is a review cue and can occur naturally as an object moves.

Use `--flicker-threshold 10` to find small patches that alternate between bright and dark for at least four consecutive changes. This enables step tracking. Each change must exceed the matching reference change by at least 10 luma levels. The `flicker_candidates` list reports the weakest change on the strongest track, its final pixel location, and the number of affected blocks at that frame. A long run can appear at several consecutive end frames. Inspect the marked interval in motion to rule out occlusion or a moving edge.

Use `--channel-flicker-threshold 12` to check for repeated changes in individual color channels. A pulsing red reflection can appear steady in the brightness check. The `channel_flicker_candidates` list names the affected channel for each interval. Like the luma check, it follows moving blocks and discounts corresponding changes in the reference.

Use `--spot-threshold 96` to flag brief colored specks that can disappear in a block average. The check compares each native RGB channel to the range within five pixels in both adjacent frames. It subtracts any matching change in the reference within one pixel, using the same channel and direction. `spot_candidates` ranks frames by the number of pixels with at least the requested excess. Check the peak coordinates in `native_spots` at full resolution. Fast motion and newly visible highlights can also trigger this check.

Add `--track-spots` to inspect fast motion without changing the original counts or ranking. Each interior frame gains a `native_spots.motion` record with matched and unresolved pixel counts and the median travel of matched samples in pixels per frame. The tracker follows each flagged pixel into both neighbors. A match needs a reliable round trip within 1.5 pixels and a difference below half the spot threshold in all three color channels in at least one neighbor. A match suggests motion. An unresolved point may also be a disocclusion or a feature leaving the frame. Review both groups before calling a flash a rendering defect.

Use `--region-threshold 32` to find larger patches that flicker for a single frame, such as a gap in a cliff. The `region_candidates` list ranks frames by the area of their largest connected patch, including diagonal neighbors. Each frame’s `native_spots.largest_region` gives the pixel count and the bounding box as `[x, y, width, height]`, or `null` if no patch qualified. With both options, the spot and region lists use their own thresholds. With only the region option, both lists use the region threshold. Check the surrounding frames for fast foreground motion before attributing a patch to a rendering error.

Use `--detail-frames 0 21 42 63 90 120 150 179` to compare fine detail at the start and during motion. The `detail` field reports the median candidate-to-reference ratio of fine contrast within roughly 120-pixel tiles. It measures the mean absolute luma difference from a 0.75-pixel Gaussian blur. `absolute_contrast` uses that difference directly. `relative_contrast` first normalizes it by local luma standard deviation with a one-level floor. Tiles need at least five levels of contrast and 0.05 levels of fine detail in the reference. If none qualify the ratios are `null`. Values below one can indicate lost detail. Noise and unstable edges can raise the ratio, so inspect the motion alongside the pixel errors.

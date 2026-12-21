"""Review matched, display-referred recordings without rescaling or aligning frames.

Use separate folders of numbered 8-bit PNGs for pixel comparisons. Decoded
video is also accepted for review and may include compression and range errors.
Confirm the two camera paths and capture settings independently. Use both the raw
flash and unmatched flash lists as pointers for visual inspection. Independently
check moving foreground edges and disocclusions. Frame numbers are zero-based. Requires numpy and opencv-python-headless.
"""

import argparse
import copy
import json
import math
import re
from collections import deque
from collections.abc import Callable, Iterable, Iterator
from pathlib import Path
from typing import Any, TypeAlias

import cv2
import numpy as np
from numpy.typing import NDArray

Frame: TypeAlias = NDArray[np.uint8]
Grid: TypeAlias = NDArray[np.float32]
BLOCK = 8


def frames(path: Path, fps: float) -> Iterator[Frame]:
    if path.is_dir():
        numbered = []
        for image in path.iterdir():
            if image.suffix.lower() != ".png":
                continue
            match = re.search(r"(\d+)$", image.stem)
            if not match:
                raise ValueError(f"Missing frame number in {image.name}")
            numbered.append((int(match[1]), image))
        numbered.sort()
        if not numbered or numbered[0][0] not in (0, 1):
            raise ValueError(f"{path} needs numbered PNGs starting at 0 or 1")
        for index, (number, image) in enumerate(numbered, start=numbered[0][0]):
            if index != number:
                raise ValueError(f"Missing or duplicate frame in {path} at {image.name}")
            frame = cv2.imread(str(image), cv2.IMREAD_UNCHANGED)
            if frame is None or frame.ndim != 3 or frame.dtype != np.uint8 or frame.shape[2] not in (3, 4):
                raise ValueError(f"Expected an 8-bit color PNG at {image}")
            if frame.shape[2] == 4:
                if not np.all(frame[:, :, 3] == 255):
                    raise ValueError(f"Transparent input at {image}, composite both inputs first")
                frame = cv2.cvtColor(frame, cv2.COLOR_BGRA2BGR)
            yield frame
        return

    if not path.is_file():
        raise ValueError(f"Missing recording {path}")
    capture = cv2.VideoCapture(str(path), cv2.CAP_FFMPEG)
    try:
        if not capture.isOpened():
            raise ValueError(f"Could not open video {path}")
        rate = capture.get(cv2.CAP_PROP_FPS)
        if not math.isclose(rate, fps, abs_tol=0.001):
            raise ValueError(f"Frame rate mismatch at {path}, got {rate}, expected {fps}")
        index = 0
        while True:
            ok, frame = capture.read()
            if not ok:
                return
            actual_ms = capture.get(cv2.CAP_PROP_POS_MSEC)
            if not math.isfinite(actual_ms) or abs(actual_ms - index * 1000 / fps) > 1.1:
                raise ValueError(f"Unexpected timestamp {actual_ms} ms at frame {index} in {path}")
            yield frame
            index += 1
    finally:
        capture.release()


def color_grid(frame: Frame) -> Grid:
    # Block colors are used for temporal screening only. RGB errors use native pixels.
    h, w = frame.shape[:2]
    small = cv2.resize(frame, (w // BLOCK, h // BLOCK), interpolation=cv2.INTER_AREA)
    return small.astype(np.float32)


def grid_luma(colors: Grid) -> Grid:
    return colors @ np.array([0.0722, 0.7152, 0.2126], dtype=np.float32)


def luma_grid(frame: Frame) -> Grid:
    return grid_luma(color_grid(frame))


def spatial_detail(reference: Frame, candidate: Frame) -> dict[str, Any]:
    """Compare native fine detail in reference regions with measurable contrast."""
    h, w = reference.shape[:2]
    size = (max(1, round(w / 120)), max(1, round(h / 120)))

    def average(values: Grid) -> Grid:
        return cv2.resize(values, size, interpolation=cv2.INTER_AREA)

    def measure(image: Frame) -> tuple[Grid, Grid]:
        y = grid_luma(image.astype(np.float32))
        contrast = np.sqrt(np.maximum(average(y * y) - average(y) ** 2, 0))
        fine = average(cv2.absdiff(y, cv2.GaussianBlur(y, (0, 0), 0.75)))
        return contrast, fine

    ref, ref_fine = measure(reference)
    test, test_fine = measure(candidate)
    # A missing surface or blurred candidate must not remove a reference tile.
    valid = (ref >= 5.0) & (ref_fine >= 0.05)
    count = int(valid.sum())
    if not count:
        return {"reference_tiles": 0, "relative_contrast": None, "absolute_contrast": None}
    absolute = test_fine[valid] / ref_fine[valid]
    relative = absolute * ref[valid] / np.maximum(test[valid], 1.0)
    return {
        "reference_tiles": count,
        "relative_contrast": float(np.median(relative)),
        "absolute_contrast": float(np.median(absolute)),
    }


def excursion(prev: Grid, center: Grid, following: Grid) -> Grid:
    """Minimum change out and back, zero for monotone motion."""
    left, right = center - prev, center - following
    return np.maximum(0, np.maximum(np.minimum(left, right), np.minimum(-left, -right)))


def peak(grid: Grid, threshold: float) -> dict[str, Any]:
    _, maximum, _, (x, y) = cv2.minMaxLoc(grid)
    return {
        "blocks": int(np.count_nonzero(grid >= threshold)),
        "peak": maximum,
        "xy": [x * BLOCK + BLOCK // 2, y * BLOCK + BLOCK // 2] if maximum > 0 else None,
    }


def tracked_change(previous: Grid, current: Grid) -> tuple[Grid, dict[str, Any], Grid, Grid]:
    """Measure signed light changes after following surfaces across a frame boundary."""
    old = np.rint(previous).astype(np.uint8)
    new = np.rint(current).astype(np.uint8)
    h, w = old.shape
    x, y = np.meshgrid(np.arange(w, dtype=np.float32), np.arange(h, dtype=np.float32))
    flow = cv2.DISOpticalFlow_create(cv2.DISOPTICAL_FLOW_PRESET_MEDIUM)
    backward = flow.calc(new, old, None)
    forward = flow.calc(old, new, None)
    mx, my = x + backward[:, :, 0], y + backward[:, :, 1]

    # A track must land inside both images and come back to the same block.
    # Reject unreliable tracks at most disocclusions. Newly visible edges still need review.
    check = backward + cv2.remap(forward, mx, my, cv2.INTER_LINEAR)
    speed = cv2.magnitude(backward[:, :, 0], backward[:, :, 1])
    valid = (mx >= 2) & (mx < w - 2) & (my >= 2) & (my < h - 2) & (x >= 2) & (x < w - 2) & (y >= 2) & (y < h - 2)
    valid &= cv2.magnitude(check[:, :, 0], check[:, :, 1]) < 0.6 + 0.03 * speed
    before = cv2.remap(cv2.GaussianBlur(previous, (5, 5), 0.75), mx, my, cv2.INTER_LINEAR)
    delta = cv2.GaussianBlur(current, (5, 5), 0.75) - before
    support = cv2.blur(valid.astype(np.float32), (5, 5))
    signed = cv2.blur(np.where(valid, delta, 0.0), (5, 5))
    local = np.where(support >= 0.8, signed / np.maximum(support, 0.8), 0.0)
    summary = {
        "valid_fraction": float(valid.mean()),
        "median_speed_px": float(np.median(speed[valid])) * BLOCK if valid.any() else None,
        "mean_change": float(delta[valid].mean()) if valid.any() else None,
    }
    backward[~valid] = np.nan
    return local, summary, backward, np.where(valid, delta, 0.0)


def excess_change(reference: Grid, candidate: Grid) -> Grid:
    # Allow for silhouette differences of one block. A matching change must
    # have the same sign. Keep the candidate's direction for temporal checks.
    matched = np.where(candidate > 0, cv2.dilate(reference, None), -cv2.erode(reference, None))
    return np.copysign(np.maximum(np.abs(candidate) - np.maximum(matched, 0.0), 0.0), candidate)


def tracked_color_delta(previous: Grid, current: Grid, backward: Grid) -> Grid:
    """Use the same motion for all three channels, including low-luma color flicker."""
    h, w = previous.shape[:2]
    x, y = np.meshgrid(np.arange(w, dtype=np.float32), np.arange(h, dtype=np.float32))
    valid = np.isfinite(backward).all(axis=2)
    coords = np.stack((x, y), axis=2) + np.where(valid[:, :, None], backward, 0.0)
    before = cv2.remap(cv2.GaussianBlur(previous, (5, 5), 0.75), coords, None, cv2.INTER_LINEAR)
    return np.where(valid[:, :, None], cv2.GaussianBlur(current, (5, 5), 0.75) - before, 0.0)


class FlickerHistory:
    """Track four or more alternating brightness changes on the same surface."""

    def __init__(self, threshold: float):
        self.threshold = threshold
        self.previous: Grid | None = None

    def update(self, frame: int, excess: Grid, backward: Grid) -> dict[str, Any] | None:
        # A compact patch can flicker without moving a neighborhood average.
        # Track the sign, length and weakest change at each individual block.
        valid = np.isfinite(backward).all(axis=2)
        amplitude = np.where(valid, np.abs(excess), 0.0)
        sign = np.where(amplitude >= self.threshold, np.sign(excess), 0.0)
        length = (sign != 0).astype(np.float32)
        if self.previous is not None:
            h, w = excess.shape
            x, y = np.meshgrid(np.arange(w, dtype=np.float32), np.arange(h, dtype=np.float32))
            coords = np.stack((x, y), axis=2) + np.where(valid[:, :, None], backward, 0.0)
            prior = cv2.remap(self.previous, coords, None, cv2.INTER_NEAREST)
            alternate = prior[:, :, 0] * sign < 0
            length += np.where(alternate, prior[:, :, 1], 0.0)
            amplitude = np.where(alternate, np.minimum(prior[:, :, 2], amplitude), amplitude)
        self.previous = np.stack((sign, length, amplitude), axis=2)
        if length.max() < 4:
            return None
        event = peak(np.where(length >= 4, amplitude, 0.0), self.threshold)
        x, y = event["xy"]
        event["start"] = frame - int(length[y // BLOCK, x // BLOCK])
        event["end"] = frame
        return event


class StepHistory:
    """Find a jump followed by the opposite change on the same moving surface."""

    def __init__(self, threshold: float):
        self.threshold = threshold
        self.history: deque[tuple[Grid, Grid, Grid]] = deque(maxlen=30)

    def update(self, frame: int, excess: Grid, backward: Grid) -> list[dict[str, Any]]:
        # Walk only the changed blocks back through reliable optical flow. Keep
        # sub-block positions across frames, allowing one block of drift at onset.
        rows, cols = np.nonzero(np.abs(excess) >= self.threshold)
        x, y = cols.astype(np.float32), rows.astype(np.float32)
        events = []
        flow = backward
        for duration, (low, high, previous_flow) in enumerate(reversed(self.history), 1):
            if not len(rows):
                break
            dx, dy = flow[np.rint(y).astype(int), np.rint(x).astype(int)].T
            x += dx
            y += dy
            keep = (x >= 0) & (x <= excess.shape[1] - 1) & (y >= 0) & (y <= excess.shape[0] - 1)
            x, y, cols, rows = x[keep], y[keep], cols[keep], rows[keep]
            loc = np.rint(y).astype(int), np.rint(x).astype(int)
            current = excess[rows, cols]
            onset = np.where(current > 0, -low[loc], high[loc])
            strength = np.minimum(np.abs(current), onset)
            matched = strength >= self.threshold
            # Single-frame returns have their own flash checks. Stop at the
            # first opposite step so one block cannot count toward several spans.
            if duration > 1 and matched.any():
                i = int(np.argmax(strength))
                events.append({
                    "start": frame - duration,
                    "end": frame,
                    "blocks": int(matched.sum()),
                    "peak": float(strength[i]),
                    "xy": [int(cols[i]) * BLOCK + BLOCK // 2, int(rows[i]) * BLOCK + BLOCK // 2],
                    "start_xy": [int(loc[1][i]) * BLOCK + BLOCK // 2, int(loc[0][i]) * BLOCK + BLOCK // 2],
                    "first_change": "brighter" if current[i] < 0 else "darker",
                })
            x, y, cols, rows = x[~matched], y[~matched], cols[~matched], rows[~matched]
            flow = previous_flow
        self.history.append((cv2.erode(excess, None), cv2.dilate(excess, None), backward))
        return events


def spot_motion(
    frames: tuple[Frame, Frame, Frame], mask: NDArray[np.uint8], threshold: int
) -> dict[str, int | float | None]:
    """Test flagged samples against motion in either neighbor. Never remove a flag from the original metric."""
    before, center, after = frames
    height, width = mask.shape
    count = cv2.countNonZero(mask)
    if not count or min(height, width) < 17:
        return {"matched": 0, "unresolved": count, "median_travel_px": None}

    gray = cv2.cvtColor(center, cv2.COLOR_BGR2GRAY)
    adjacent = [cv2.cvtColor(image, cv2.COLOR_BGR2GRAY) for image in (before, after)]
    indices = np.flatnonzero(mask)
    speeds = np.full(count, np.inf, dtype=np.float32)
    # OpenCV remap limits the destination height. Batch points across rows
    # so a few widely spaced spots need only one set of flow pyramids.
    for start in range(0, count, 16384):
        part = slice(start, start + 16384)
        y, x = np.divmod(indices[part], width)
        points = np.column_stack((x, y)).astype(np.float32)
        colors = center[y, x].astype(np.int16)
        travel = speeds[part]
        for other, image in zip(adjacent, (before, after), strict=True):
            found, ok, error = cv2.calcOpticalFlowPyrLK(gray, other, points, None, winSize=(17, 17), maxLevel=4)
            back, returned, _ = cv2.calcOpticalFlowPyrLK(other, gray, found, None, winSize=(17, 17), maxLevel=4)
            valid = (ok.ravel() != 0) & (returned.ravel() != 0) & (error.ravel() < 30)
            valid &= np.linalg.norm(back - points, axis=1) < 1.5
            # Require the full tracking window to lie within each image.
            for coords in (points, found):
                valid &= (coords >= 8).all(axis=1) & (coords <= (width - 9, height - 9)).all(axis=1)
            sampled = cv2.remap(image, found[:, None], None, cv2.INTER_LINEAR)[:, 0]
            valid &= np.abs(colors - sampled).max(axis=1) < threshold * 0.5
            # Prefer the following frame for a consistent travel estimate when both match.
            travel[valid] = np.linalg.norm(found[valid] - points[valid], axis=1)
    speeds = speeds[np.isfinite(speeds)]
    return {
        "matched": len(speeds),
        "unresolved": count - len(speeds),
        "median_travel_px": float(np.median(speeds)) if len(speeds) else None,
    }


def native_spots(
    reference: tuple[Frame, Frame, Frame],
    candidate: tuple[Frame, Frame, Frame],
    threshold: int,
    region_threshold: int | None = None,
    *,
    track_spots: bool = False,
) -> dict[str, Any]:
    """Find single-frame color changes too small for the block luminance tests."""
    kernel = cv2.getStructuringElement(cv2.MORPH_RECT, (11, 11))

    def excursions(frames: tuple[Frame, Frame, Frame]) -> tuple[Frame, Frame]:
        before, center, after = frames
        # A nearby texel with the same color in either neighbor can explain motion.
        high = cv2.dilate(cv2.max(before, after), kernel)
        low = cv2.erode(cv2.min(before, after), kernel)
        return cv2.subtract(center, high), cv2.subtract(low, center)

    def describe(up: Frame, down: Frame) -> dict[str, Any]:
        # Count each pixel just once, even when several channels changed.
        score = cv2.max(up, down)
        height, width = score.shape[:2]
        below = cv2.inRange(score, (0, 0, 0), (threshold - 1,) * 3)
        _, maximum, _, (index, y) = cv2.minMaxLoc(score.reshape(height, -1))
        x, channel = divmod(index, 3)
        return {
            "pixels": height * width - cv2.countNonZero(below),
            "peak": int(maximum),
            "xy": [x, y] if maximum else None,
            "channel": "BGR"[channel] if maximum else None,
            "direction": ("up" if up[y, x, channel] else "down") if maximum else None,
        }

    ref_up, ref_down = excursions(reference)
    test_up, test_down = excursions(candidate)
    # Cancel only changes of the same sign and channel, allowing one pixel of jitter.
    excess_up = cv2.subtract(test_up, cv2.dilate(ref_up, None))
    excess_down = cv2.subtract(test_down, cv2.dilate(ref_down, None))
    result: dict[str, Any] = {
        "reference": describe(ref_up, ref_down),
        "candidate": describe(test_up, test_down),
        "excess": describe(excess_up, excess_down),
    }
    if track_spots:
        score = cv2.max(excess_up, excess_down)
        mask = cv2.bitwise_not(cv2.inRange(score, (0, 0, 0), (threshold - 1,) * 3))
        result["motion"] = spot_motion(candidate, mask, threshold)
    if region_threshold is not None:
        # A patch of missing geometry can be less intense than isolated
        # specular pixels. Rank its connected area independently of the peak.
        score = cv2.max(excess_up, excess_down)
        mask = cv2.bitwise_not(cv2.inRange(score, (0, 0, 0), (region_threshold - 1,) * 3))
        region = None
        if cv2.countNonZero(mask):
            _, _, stats, _ = cv2.connectedComponentsWithStats(mask, connectivity=8)
            largest = stats[1 + int(np.argmax(stats[1:, cv2.CC_STAT_AREA]))]
            region = {"pixels": int(largest[cv2.CC_STAT_AREA]), "xywh": largest[:4].tolist()}
        result["largest_region"] = region
    return result


def compare(
    reference: Path,
    candidate: Path,
    count: int,
    fps: float,
    width: int,
    height: int,
    threshold: float,
    track_steps: bool = False,
    spot_threshold: int | None = None,
    flicker_threshold: float | None = None,
    channel_flicker_threshold: float | None = None,
    region_threshold: int | None = None,
    detail_frames: list[int] | None = None,
    track_spots: bool = False,
) -> dict[str, Any]:
    if not reference.exists() or not candidate.exists():
        raise ValueError("Both input recordings must exist")
    if reference.samefile(candidate):
        raise ValueError("Choose distinct input recordings")
    scores = compare_frame_pairs(
        zip(frames(reference, fps), frames(candidate, fps), strict=True),
        count,
        fps,
        width,
        height,
        threshold,
        track_steps=track_steps,
        spot_threshold=spot_threshold,
        flicker_threshold=flicker_threshold,
        channel_flicker_threshold=channel_flicker_threshold,
        region_threshold=region_threshold,
        detail_frames=detail_frames,
        track_spots=track_spots,
    )
    return {
        "reference": reference.name,
        "candidate": candidate.name,
        "input": "PNG" if reference.is_dir() and candidate.is_dir() else "decoded video involved",
        "timing": "numbered PNG order assumes requested fps"
        if reference.is_dir() or candidate.is_dir()
        else "decoded timestamps checked",
        **scores,
    }


def compare_frame_pairs(
    pairs: Iterable[tuple[Frame, Frame]],
    count: int,
    fps: float,
    width: int,
    height: int,
    threshold: float,
    *,
    track_steps: bool = False,
    spot_threshold: int | None = None,
    flicker_threshold: float | None = None,
    channel_flicker_threshold: float | None = None,
    region_threshold: int | None = None,
    detail_frames: list[int] | None = None,
    on_measurement: Callable[[dict[str, Any]], None] | None = None,
    track_spots: bool = False,
) -> dict[str, Any]:
    """Measure a single pass of synchronized (reference, candidate) BGR8 arrays.

    The producer checks timestamps and frame order. It may reuse both arrays
    on the next iteration. Only the two most recent pairs need pixel history.
    The optional callback receives a separate copy of each completed record
    once the following pair has arrived. The last record is delivered at EOF.
    """
    if min(width, height) < BLOCK or width % BLOCK or height % BLOCK:
        raise ValueError("Both dimensions must be positive multiples of 8")
    for level in (flicker_threshold, channel_flicker_threshold):
        if level is None:
            continue
        if isinstance(level, bool) or not 0 < level <= 255 or count < 5:
            raise ValueError("Flicker threshold must be in (0, 255] with at least five frames")
        track_steps = True
    if track_steps and min(width, height) < 16 * BLOCK:
        raise ValueError("Optical flow needs at least 16 luminance blocks in both dimensions")
    if spot_threshold is not None and (type(spot_threshold) is not int or not 1 <= spot_threshold <= 255):
        raise ValueError("Native spot threshold must be an integer from 1 through 255")
    if region_threshold is not None:
        if type(region_threshold) is not int or not 1 <= region_threshold <= 255:
            raise ValueError("Region threshold must be an integer from 1 through 255")
        if spot_threshold is None:
            spot_threshold = region_threshold
    if track_spots and spot_threshold is None:
        raise ValueError("Tracking spots requires a spot or region threshold")
    if count < 3 or not (math.isfinite(fps) and fps > 0 and 0 < threshold <= 255):
        raise ValueError("Need at least three frames, positive fps and a threshold in (0, 255]")
    if detail_frames and any(type(i) is not int or not 0 <= i < count for i in detail_frames):
        raise ValueError("Detail frame indices must be integers within the recording")
    detail = set(detail_frames or [])
    records: list[dict[str, Any]] = []
    steps = StepHistory(threshold)
    returns: list[dict[str, Any]] = []
    flicker = FlickerHistory(flicker_threshold) if flicker_threshold is not None else None
    oscillations: list[dict[str, Any]] = []
    color_tracks = (
        [FlickerHistory(channel_flicker_threshold) for _ in range(3)] if channel_flicker_threshold is not None else []
    )
    color_events: list[dict[str, Any]] = []
    prev_colors: tuple[Grid, Grid] | None = None
    previous_ref = previous_test = None
    older_ref = older_test = None
    history: list[tuple[Grid, Grid]] = []
    pixels = width * height
    for i, (ref, test) in enumerate(pairs):
        if i >= count:
            raise ValueError(f"More than {count} frames")
        if ref.dtype != np.uint8 or test.dtype != np.uint8:
            raise ValueError(f"Frame {i} needs unsigned 8-bit channels on both sides")
        if ref.shape != (height, width, 3) or test.shape != ref.shape:
            raise ValueError(f"Frame {i} needs {width}x{height} on both sides, got {ref.shape} and {test.shape}")
        error = cv2.absdiff(test, ref)
        mae = sum(cv2.mean(error)[:3]) / 3
        squared = cv2.norm(error, cv2.NORM_L2SQR) / (3 * pixels)
        equal = cv2.countNonZero(cv2.inRange(error, (0, 0, 0), (0, 0, 0)))
        bias = np.subtract(cv2.mean(test)[:3], cv2.mean(ref)[:3])[::-1]
        record = {
            "frame": i,
            "seconds": i / fps,
            "mae": mae,
            "mse": squared,
            "bias_rgb": bias.tolist(),
            "unequal_pixels": pixels - equal,
            "max_error": int(error.max()),
            "candidate_repeat": previous_test is not None and cv2.norm(test, previous_test, cv2.NORM_INF) == 0,
            "reference_repeat": previous_ref is not None and cv2.norm(ref, previous_ref, cv2.NORM_INF) == 0,
        }
        if i in detail:
            record["detail"] = spatial_detail(ref, test)
        records.append(record)
        ref_colors, test_colors = color_grid(ref), color_grid(test)
        ref_grid, test_grid = grid_luma(ref_colors), grid_luma(test_colors)
        if history:
            old_ref, old_test = history[-1]
            record["change_error"] = peak(np.abs((test_grid - old_test) - (ref_grid - old_ref)), threshold)
            if track_steps:
                ref_step, ref_track, ref_backward, ref_delta = tracked_change(old_ref, ref_grid)
                test_step, test_track, backward, test_delta = tracked_change(old_test, test_grid)
                excess = excess_change(ref_step, test_step)
                returns.extend(steps.update(i, excess, backward))
                if flicker is not None:
                    event = flicker.update(i, excess_change(ref_delta, test_delta), backward)
                    if event is not None:
                        oscillations.append(event)
                if color_tracks and prev_colors is not None:
                    ref_rgb = tracked_color_delta(prev_colors[0], ref_colors, ref_backward)
                    test_rgb = tracked_color_delta(prev_colors[1], test_colors, backward)
                    diff = excess_change(ref_rgb, test_rgb)
                    for c, tracker in enumerate(color_tracks):
                        event = tracker.update(i, diff[:, :, c], backward)
                        if event is not None:
                            color_events.append(dict(event, channel="BGR"[c]))
                record["tracked_step"] = {
                    "reference": ref_track,
                    "candidate": test_track,
                    "excess": peak(np.abs(excess), threshold),
                }
        if color_tracks:
            prev_colors = ref_colors, test_colors
        history.append((ref_grid, test_grid))
        if len(history) == 3:
            ref_flash = excursion(*(pair[0] for pair in history))
            test_flash = excursion(*(pair[1] for pair in history))
            records[i - 1]["flash"] = peak(test_flash, threshold)
            records[i - 1]["reference_flash"] = peak(ref_flash, threshold)
            # Ignore a matching excursion in the same direction in the reference.
            # A static brightness offset should cancel here.
            residual = excursion(*(b - a for a, b in history))
            records[i - 1]["unmatched_flash"] = peak(np.minimum(test_flash, residual), threshold)
            if spot_threshold is not None:
                assert older_ref is not None and older_test is not None
                assert previous_ref is not None and previous_test is not None
                records[i - 1]["native_spots"] = native_spots(
                    (older_ref, previous_ref, ref),
                    (older_test, previous_test, test),
                    spot_threshold,
                    region_threshold,
                    track_spots=track_spots,
                )
            history.pop(0)
        if spot_threshold is not None:
            older_ref, older_test = previous_ref, previous_test
        # A capture loop can preserve a native crop around an unexpected
        # flash before its short window of original pixels is overwritten.
        if i and on_measurement is not None:
            on_measurement(copy.deepcopy(records[i - 1]))
        # A capture device can write the next frame into the same buffer.
        previous_ref, previous_test = ref.copy(), test.copy()
    if len(records) != count:
        raise ValueError(f"Expected {count} frames, decoded {len(records)}")
    if on_measurement is not None:
        on_measurement(copy.deepcopy(records[-1]))
    mse = sum(r["mse"] for r in records) / count
    result = {
        "width": width,
        "height": height,
        "fps": fps,
        "frame_count": count,
        "block_side": BLOCK,
        "luma_threshold": threshold,
        "mae": sum(r["mae"] for r in records) / count,
        "decoded_rgb_equal": all(r["unequal_pixels"] == 0 for r in records),
        "psnr_db": 10 * math.log10(255**2 / mse) if mse > 0 else None,
        "unequal_pixel_fraction": sum(r["unequal_pixels"] for r in records) / (count * pixels),
        "worst_mae_frame": max(records, key=lambda x: x["mae"])["frame"],
        "repeat_candidates": [r["frame"] for r in records if r["candidate_repeat"] and not r["reference_repeat"]],
        "raw_flash_candidates": [r["frame"] for r in records[1:-1] if r["flash"]["blocks"]],
        "flash_candidates": [
            r["frame"]
            for r in sorted(records[1:-1], key=lambda x: -x["unmatched_flash"]["blocks"])
            if r["unmatched_flash"]["blocks"]
        ],
        "frames": records,
    }
    if track_steps:
        result["return_candidates"] = sorted(returns, key=lambda event: -event["blocks"])
        result["step_candidates"] = [
            r["frame"]
            for r in sorted(records[1:], key=lambda x: -x["tracked_step"]["excess"]["blocks"])
            if r["tracked_step"]["excess"]["blocks"]
        ]
    if flicker is not None:
        result["flicker_threshold"] = flicker_threshold
        result["flicker_candidates"] = sorted(oscillations, key=lambda event: -event["blocks"])
    if color_tracks:
        result["channel_flicker_threshold"] = channel_flicker_threshold
        result["channel_flicker_candidates"] = sorted(color_events, key=lambda event: -event["blocks"])
    if spot_threshold is not None:
        result["spot_threshold"] = spot_threshold
        result["spot_candidates"] = [
            r["frame"]
            for r in sorted(records[1:-1], key=lambda x: -x["native_spots"]["excess"]["pixels"])
            if r["native_spots"]["excess"]["pixels"]
        ]
    if region_threshold is not None:
        regions = [r for r in records[1:-1] if r["native_spots"]["largest_region"] is not None]
        result["region_threshold"] = region_threshold
        result["region_candidates"] = [
            r["frame"] for r in sorted(regions, key=lambda x: -x["native_spots"]["largest_region"]["pixels"])
        ]
    return result


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--frames", type=int, default=180)
    parser.add_argument("--fps", type=float, default=30)
    parser.add_argument("--width", type=int, default=3840)
    parser.add_argument("--height", type=int, default=2160)
    parser.add_argument("--threshold", type=float, default=18)
    parser.add_argument(
        "--detail-frames", type=int, nargs="+", help="Compare native fine contrast at zero-based frames"
    )
    parser.add_argument(
        "--spot-threshold", type=int, help="Check isolated native RGB changes of at least this many codes (1 to 255)"
    )
    parser.add_argument("--region-threshold", type=int, help="Rank connected areas of unmatched RGB changes (1 to 255)")
    parser.add_argument(
        "--track-spots", action="store_true", help="Check if optical flow explains flagged pixels in adjacent frames"
    )
    parser.add_argument(
        "--track-steps", action="store_true", help="Also check persistent brightness steps using optical flow"
    )
    parser.add_argument(
        "--flicker-threshold",
        type=float,
        help="Track repeated alternating luma changes above this threshold (enables --track-steps)",
    )
    parser.add_argument(
        "--channel-flicker-threshold",
        type=float,
        help="Track alternating changes in each RGB channel separately (enables --track-steps)",
    )
    args = parser.parse_args()
    try:
        report = compare(
            args.reference,
            args.candidate,
            args.frames,
            args.fps,
            args.width,
            args.height,
            args.threshold,
            args.track_steps,
            args.spot_threshold,
            args.flicker_threshold,
            args.channel_flicker_threshold,
            args.region_threshold,
            args.detail_frames,
            track_spots=args.track_spots,
        )
        print(json.dumps(report, indent=2, allow_nan=False))
    except (ValueError, OSError, cv2.error) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()

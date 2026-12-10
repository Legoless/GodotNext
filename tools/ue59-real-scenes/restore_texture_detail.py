#!/usr/bin/env python3
"""Restore fine detail from an aligned source albedo when a material bake sampled a coarse mip.

Pass the dimensions of the mip that the bake actually sampled. Both inputs are
opaque sRGB images with the same UV layout. The result combines the source's
fine detail and the baked material's broad color. Procedural details missing
from both inputs require a new material bake.
"""

import argparse
import os
import tempfile
from pathlib import Path

import numpy as np
from numpy.typing import NDArray
from PIL import Image


def validate_image(image: Image.Image, coarse_mip: tuple[int, int]) -> None:
    if image.mode not in ("RGB", "RGBA"):
        raise ValueError("Both inputs must be 8-bit RGB or opaque RGBA")
    if image.mode == "RGBA" and image.getchannel("A").getextrema() != (255, 255):
        raise ValueError("Albedo with transparency needs a separate opacity treatment")
    if coarse_mip[0] > image.width or coarse_mip[1] > image.height:
        raise ValueError("The coarse mip must fit within both input images")


def decode_srgb(channel: Image.Image) -> NDArray[np.float32]:
    x = np.asarray(channel, dtype=np.float32) / 255.0
    return np.where(x <= 0.04045, x / 12.92, ((x + 0.055) / 1.055) ** 2.4)


def resize_linear(
    values: NDArray[np.float32], size: tuple[int, int], resample: Image.Resampling
) -> NDArray[np.float32]:
    return np.asarray(Image.fromarray(values).resize(size, resample))


def restore_albedo_detail(source: Image.Image, bake: Image.Image, coarse_mip: tuple[int, int]) -> Image.Image:
    if min(coarse_mip) < 1:
        raise ValueError("Both coarse mip dimensions must be positive")
    validate_image(source, coarse_mip)
    validate_image(bake, coarse_mip)

    channels = []
    for channel in "RGB":
        restored = decode_srgb(source.getchannel(channel))
        target = resize_linear(decode_srgb(bake.getchannel(channel)), coarse_mip, Image.Resampling.BOX)
        # Interpolating the gain prevents block seams. Refine the cell means
        # after interpolation and clipping. The floor handles black source texels.
        floor = 1e-5
        for _ in range(4):
            current = resize_linear(np.clip(restored, 0.0, 1.0), coarse_mip, Image.Resampling.BOX)
            gain = resize_linear((target + floor) / (current + floor), source.size, Image.Resampling.BILINEAR)
            restored = (restored + floor) * gain - floor
        x = np.clip(restored, 0.0, 1.0)
        srgb = np.where(x <= 0.0031308, 12.92 * x, 1.055 * x ** (1 / 2.4) - 0.055)
        channels.append(Image.fromarray(np.uint8(np.rint(srgb * 255.0))))
    return Image.merge("RGB", channels)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="Full-resolution source albedo")
    parser.add_argument("bake", type=Path, help="Aligned material bake with the desired broad color")
    parser.add_argument("output", type=Path, help="Destination PNG")
    parser.add_argument("--coarse-mip", nargs=2, type=int, required=True, metavar=("WIDTH", "HEIGHT"))
    args = parser.parse_args()
    if args.output.resolve() in (args.source.resolve(), args.bake.resolve()):
        parser.error("Choose an output path distinct from the inputs")
    with Image.open(args.source) as source, Image.open(args.bake) as bake:
        try:
            result = restore_albedo_detail(source, bake, (args.coarse_mip[0], args.coarse_mip[1]))
        except ValueError as error:
            parser.error(str(error))

    with tempfile.NamedTemporaryFile(dir=args.output.parent, delete=False) as temp:
        temp_path = Path(temp.name)
    try:
        result.save(temp_path, format="PNG")
        os.replace(temp_path, args.output)
    finally:
        temp_path.unlink(missing_ok=True)


if __name__ == "__main__":
    main()

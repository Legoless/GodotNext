#!/usr/bin/env python3
"""Run with python3 tools/ue59-real-scenes/test_restore_texture_detail.py."""

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import numpy as np
from PIL import Image
from restore_texture_detail import restore_albedo_detail


class RestoreTextureDetailTest(unittest.TestCase):
    def test_cli_preserves_coarse_color_and_native_detail(self) -> None:
        source = np.zeros((32, 64, 3), dtype=np.uint8)
        pattern = np.indices((32, 64)).sum(axis=0) % 2 == 0
        source[pattern, :2] = [95, 55]
        source[~pattern, :2] = [145, 85]
        bake = np.empty((8, 16, 3), dtype=np.uint8)
        bake[:, :8] = [100, 120, 25]
        bake[:, 8:] = [150, 100, 70]

        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)
            src, target, out = (directory / name for name in ("source.png", "bake.png", "result.png"))
            Image.fromarray(source).save(src)
            Image.fromarray(bake).save(target)
            subprocess.run(
                [
                    sys.executable,
                    Path(__file__).with_name("restore_texture_detail.py"),
                    src,
                    target,
                    out,
                    "--coarse-mip",
                    "4",
                    "2",
                ],
                check=True,
            )
            with Image.open(out) as result:
                pixels = np.asarray(result)
            self.assertEqual(pixels.shape, source.shape)
            self.assertGreater(int(pixels[3, 4, 0]) - int(pixels[3, 3, 0]), 30)
            self.assertGreater(int(pixels[3, 4, 1]) - int(pixels[3, 3, 1]), 30)

            def linear(values):
                srgb = values / 255.0
                return np.where(srgb <= 0.04045, srgb / 12.92, ((srgb + 0.055) / 1.055) ** 2.4)

            got = linear(pixels).reshape(2, 16, 4, 16, 3).mean(axis=(1, 3))
            expected = linear(bake).reshape(2, 4, 4, 4, 3).mean(axis=(1, 3))
            np.testing.assert_allclose(got, expected, atol=0.005)

    def test_rejects_transparency_and_invalid_mips(self) -> None:
        image = Image.new("RGB", (4, 8))
        transparent = Image.new("RGBA", (4, 8), (0, 0, 0, 128))
        with self.assertRaisesRegex(ValueError, "transparency"):
            restore_albedo_detail(image, transparent, (1, 1))
        for dimensions in ((0, 1), (5, 1), (1, 9)):
            with self.subTest(dimensions=dimensions), self.assertRaises(ValueError):
                restore_albedo_detail(image, image, dimensions)


if __name__ == "__main__":
    unittest.main()

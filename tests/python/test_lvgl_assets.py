# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

import io
import re
import struct
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from types import SimpleNamespace

from PIL import Image

from ove.configure.assets import generate_app_sources


ROOT = Path(__file__).resolve().parents[2]
GALLERY = ROOT / "apps/cpp/heap/lvgl_gallery"


class LvglAssetsTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.out = Path(tmp.name)
        self.header = self.out / "lv_conf.h"
        self.ws = SimpleNamespace(ove_dir=str(ROOT), app_dir=str(GALLERY),
                                  gen_dir=tmp.name, board_dir=tmp.name,
                                  board_name=None, rtos="freertos")

    def check_badge(self, depth):
        with redirect_stdout(io.StringIO()):
            files = generate_app_sources(self.ws)
        images = self.out / "generated_images"
        source = images / "badge.c"
        self.assertIn(str(source), files)
        self.assertIn('#include "badge.h"', (images / "lvgl_images.h").read_text())
        self.assertIn("pub static badge: ImageDsc;", (images / "lvgl_images.rs").read_text())
        cmake = (self.out / "app_sources.cmake").read_text()
        self.assertIn(str(source), cmake)
        self.assertIn("list(APPEND APP_SOURCES ${APP_GENERATED_IMAGE_SOURCES})", cmake)

        code = source.read_text()
        fields = dict(re.findall(r"\.(\w+)\s*=\s*(\w+),", code))
        stride = 48 * (depth // 8)
        self.assertEqual(int(fields["cf"]), {16: 18, 24: 15, 32: 17}[depth])
        self.assertEqual((int(fields["w"]), int(fields["h"])), (48, 48))
        self.assertEqual(int(fields["stride"]), stride)
        self.assertEqual(int(fields["data_size"]), 48 * stride)
        self.assertEqual(fields["data"], "badge_map")
        body = code.split("badge_map[] = {", 1)[1].split("};", 1)[0]
        data = bytes.fromhex("".join(re.findall(r"0x([\da-fA-F]{2})", body)))
        self.assertEqual(len(data), 48 * stride)
        if depth == 16:
            with Image.open(GALLERY / "assets/badge.png") as image:
                pixels = struct.iter_unpack("BBB", image.convert("RGB").tobytes())
                expected = b"".join(struct.pack("<H", (r >> 3) << 11 | (g >> 2) << 5 | (b >> 3))
                                    for r, g, b in pixels)
            self.assertEqual(data, expected)

    def test_gallery_board_headers(self):
        self.ws.board_dir = None
        for board in ("stm32f746g-discovery", "qemu-mps2-an500"):
            for rtos in ("freertos", "nuttx", "zephyr"):
                with self.subTest(board=board, rtos=rtos):
                    self.ws.board_name = board
                    self.ws.rtos = rtos
                    self.check_badge(16)

    def test_reconfigure_after_included_header_changes(self):
        self.header.write_text('#if 0\n#define LV_COLOR_DEPTH 32\n#endif\n#include "depth.h"\n')
        for depth in (24, 16, 32):
            with self.subTest(depth=depth):
                (self.out / "depth.h").write_text(
                    f"#define BITS {depth}\n#define LV_COLOR_DEPTH (BITS + 0)\n")
                self.check_badge(depth)

    def test_invalid_board_header(self):
        for text in ('#include "missing-depth.h"', "/* missing depth */", "#define LV_COLOR_DEPTH 8"):
            with self.subTest(text=text):
                self.header.write_text(text + "\n")
                with redirect_stdout(io.StringIO()) as output, self.assertRaises(SystemExit) as error:
                    generate_app_sources(self.ws)
                self.assertEqual(error.exception.code, 1)
                self.assertIn(str(self.header), output.getvalue())
                self.assertIn("LV_COLOR_DEPTH", output.getvalue())

    def test_no_header_defaults_to_xrgb8888(self):
        self.check_badge(32)

    def test_no_images_skips_header(self):
        self.header.write_text("#error unused\n")
        self.ws.app_dir = str(ROOT / "apps/c/heap/example")
        with redirect_stdout(io.StringIO()):
            self.assertEqual(generate_app_sources(self.ws), [str(self.out / "app_sources.cmake")])

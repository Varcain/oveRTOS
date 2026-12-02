# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Check how ove drives Buildroot to build the Linux personality rootfs."""

import os
import shutil
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

from ove import buildroot
from ove.utils import rev_hash

# Logs "cwd|outer make variables seen|argv"; a non-defconfig call makes the image.
FAKE_MAKE = """#!/bin/sh
for a; do case "$a" in O=*) out="${a#O=}";; esac; done
mkdir -p "$out"
printf '%s|%s|%s\\n' "$(pwd -P)" "${MAKEFLAGS+F}${MAKELEVEL+L}${MFLAGS+M}" "$*" >> "$FAKE_MAKE_LOG"
case "$*" in *_defconfig) exit 0;; esac
[ "${FAKE_MAKE_RC:-0}" = 0 ] || exit "$FAKE_MAKE_RC"
mkdir -p "$out/images" && : > "$out/images/rootfs.cpio"
"""


class EnsureRootfsTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = root = Path(tmp.name).resolve()
        # Workspace.linux_guest_float_abi is None outside FreeRTOS.
        self.ws = SimpleNamespace(ove_dir=str(root), dl_dir=str(root / "dl"),
                                  output_dir=str(root / "output"), config={},
                                  linux_guest_float_abi=None)
        self.lvgl = root / "dl" / f"lvgl-{rev_hash('v9')}"
        self.lvgl.mkdir(parents=True)
        (root / "modules/lxp/include/uapi").mkdir(parents=True)
        self.log = root / "make.log"
        self.sha = "a" * 40
        self.src = self._source(self.sha)
        self._script(root / "bin/make", FAKE_MAKE)
        for patch in (
                mock.patch.dict(os.environ, {
                    "PATH": f"{root / 'bin'}:{os.environ['PATH']}",
                    "FAKE_MAKE_LOG": str(self.log),
                    "MAKEFLAGS": "j4", "MAKELEVEL": "1", "MFLAGS": "-j4"}),
                mock.patch.object(buildroot, "load_manifest", lambda _: {
                    "tools": {"buildroot": {"version": self.sha}},
                    "libraries": {"lvgl": {"version": "v9"}}})):
            patch.start()
            self.addCleanup(patch.stop)
        self.out = root / "output/buildroot/overtos_fdpic"
        self.stamp, self.marker = self.out / ".ove-build", self.out / "marker"

    @staticmethod
    def _script(path, text):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        path.chmod(0o755)

    def _source(self, sha):
        src = self.root / "dl" / f"buildroot-{rev_hash(sha)}"
        self._script(src / "utils/brmake", '#!/bin/sh\nexec make "$@"\n')
        return src

    def _calls(self):
        lines = self.log.read_text().splitlines() if self.log.exists() else []
        self.log.unlink(missing_ok=True)
        return [line.split("|", 2) for line in lines]

    def test_first_build_runs_defconfig_then_brmake(self):
        image = buildroot.ensure_rootfs(self.ws)
        self.assertEqual(image, str(self.out / "images/rootfs.cpio"))
        args = (f"-C {self.src} O={self.out} BR2_DL_DIR={self.root}/dl/br2-downloads "
                f"OVERTOS_LVBENCH_SITE={self.lvgl} "
                f"OVERTOS_LVBENCH_LXP_UAPI={self.root}/modules/lxp/include/uapi")
        calls = self._calls()
        self.assertEqual([c[1:] for c in calls],
                         [["", args + " overtos_fdpic_defconfig"], ["", args]])
        self.assertEqual(calls[1][0], str(self.out))
        self.assertEqual(self.stamp.read_text(), self.sha)

    def test_matching_stamp_skips_make(self):
        image = buildroot.ensure_rootfs(self.ws)
        self._calls()
        self.marker.touch()
        self.assertEqual(buildroot.ensure_rootfs(self.ws), image)
        self.assertEqual(self._calls(), [])
        buildroot.ensure_rootfs(self.ws, force=True)
        self.assertEqual(len(self._calls()), 2)
        self.assertTrue(self.marker.exists())

    def test_pin_change_wipes_output(self):
        self.out.mkdir(parents=True)
        self.stamp.write_text("b" * 40)
        self.marker.touch()
        buildroot.ensure_rootfs(self.ws)
        self.assertFalse(self.marker.exists())
        self.assertEqual(len(self._calls()), 2)
        self.assertEqual(self.stamp.read_text(), self.sha)

    def test_failed_build_is_wiped_after_a_pin_change(self):
        with mock.patch.dict(os.environ, {"FAKE_MAKE_RC": "2"}), \
                self.assertLogs("ove", "ERROR"), self.assertRaises(SystemExit):
            buildroot.ensure_rootfs(self.ws)
        self.assertEqual(self.stamp.read_text(), self.sha)
        self.marker.touch()
        self._calls()
        buildroot.ensure_rootfs(self.ws)  # same pin: resume, no wipe
        self.assertEqual(len(self._calls()), 2)
        self.assertTrue(self.marker.exists())
        self.sha = "b" * 40
        self._source(self.sha)
        buildroot.ensure_rootfs(self.ws)
        self.assertFalse(self.marker.exists())

    def test_failure_shows_the_final_log_lines(self):
        # Like brmake, the log writer outlives the script but keeps stdout open.
        self._script(self.src / "utils/brmake",
                     "#!/bin/sh\n(sleep 0.3; echo ERROR-LINE >> br.log) &\nexit 1\n")
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            buildroot.ensure_rootfs(self.ws)
        self.assertIn("ERROR-LINE", "\n".join(logs.output))

    def test_hard_choice_selects_hardfloat_profile(self):
        hard = self.root / "output/buildroot/overtos_fdpic_hardfloat/images/rootfs.cpio"
        for rtos in ("NUTTX", "ZEPHYR"):
            self.ws.config = {f"CONFIG_OVE_RTOS_{rtos}": True,
                              "CONFIG_OVE_LINUX_GUEST_FLOAT_ABI_HARD": True}
            self.assertEqual(buildroot.rootfs_path(self.ws), str(hard))
        self.ws.config = {}
        self.assertEqual(buildroot.profile(self.ws), "overtos_fdpic")

    def test_missing_source_says_run_download(self):
        shutil.rmtree(self.src)
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            buildroot.ensure_rootfs(self.ws)
        self.assertIn("ove download", "\n".join(logs.output))
        self.assertEqual(self._calls(), [])


if __name__ == "__main__":
    unittest.main()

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

import yaml

from ove import buildroot
from ove.utils import rev_hash

# Logs "cwd|outer make variables seen|argv". defconfig writes .config as
# BR2_DEFCONFIG without the FAKE_DROP symbols; the build call makes the image.
FAKE_MAKE = """#!/bin/sh
for a; do case "$a" in O=*) out="${a#O=}";; BR2_DEFCONFIG=*) defc="${a#*=}";; esac; done
mkdir -p "$out"
printf '%s|%s|%s\\n' "$(pwd -P)" "${MAKEFLAGS+F}${MAKELEVEL+L}${MFLAGS+M}" "$*" >> "$FAKE_MAKE_LOG"
drop=$(echo ${FAKE_DROP:-NONE} | tr ' ' '|')
case "$*" in *" defconfig") grep -vE "^($drop)=" "$defc" > "$out/.config"; exit 0;; esac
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
                                  linux_guest_float_abi=None,
                                  board_dir=str(root / "brd"), board_name="brd",
                                  app_dir=str(root / "app"), app_name="app")
        self.lvgl = root / "dl" / f"lvgl-{rev_hash('v9')}"
        self.lvgl.mkdir(parents=True)
        (root / "modules/lxp/include/uapi").mkdir(parents=True)
        self.log = root / "make.log"
        self.sha, self.lvgl_tag = "a" * 40, "v9"
        self.src = self._source(self.sha)
        self._script(root / "bin/make", FAKE_MAKE)
        for patch in (
                mock.patch.dict(os.environ, {
                    "PATH": f"{root / 'bin'}:{os.environ['PATH']}",
                    "FAKE_MAKE_LOG": str(self.log),
                    "MAKEFLAGS": "j4", "MAKELEVEL": "1", "MFLAGS": "-j4"}),
                mock.patch.object(buildroot, "load_manifest", lambda _: {
                    "tools": {"buildroot": {"version": self.sha}},
                    "libraries": {"lvgl": {"version": self.lvgl_tag}}})):
            patch.start()
            self.addCleanup(patch.stop)
        self.out = root / "output/buildroot/overtos_fdpic"
        self.stamp, self.marker = self.out / ".ove-build", self.out / "marker"
        self.app_image = str(root / "output/buildroot/overtos_fdpic-app/images/rootfs.cpio")

    @staticmethod
    def _script(path, text):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        path.chmod(0o755)

    def _source(self, sha):
        src = self.root / "dl" / f"buildroot-{rev_hash(sha)}"
        self._script(src / "utils/brmake", '#!/bin/sh\nexec make "$@"\n')
        (src / "configs").mkdir()
        (src / "configs/overtos_fdpic_defconfig").write_text("BR2_A=y\nBR2_B=y\n")
        return src

    def _yaml(self, name, *lines):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(yaml.safe_dump({"buildroot_defconfig": list(lines)}))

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
                         [["", f"{args} BR2_DEFCONFIG={self.out}/ove_defconfig defconfig"],
                          ["", f"{args} BR_FORCE_CHECK_DEPENDENCIES=YES "
                               "overtos-lvbench-dirclean all"]])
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

    def test_changed_inputs_warn_until_a_successful_build(self):
        def check(warns):
            with (self.assertLogs if warns else self.assertNoLogs)("ove", "WARNING") as logs:
                self.assertEqual(buildroot.ensure_rootfs(self.ws), str(image))
            if warns:
                self.assertIn("ove buildroot", "\n".join(logs.output))
            self.assertEqual(self._calls(), [])

        self._yaml("brd/board.yaml", "BR2_D=1")
        self._yaml("app/app.yaml", "BR2_C=1")
        header = self.root / "modules/lxp/include/uapi/sub/a.h"
        header.parent.mkdir()
        header.write_text("1")
        (self.root / "dl" / f"lvgl-{rev_hash('v10')}").mkdir()
        image = self.root / "output/buildroot/overtos_fdpic-brd-app/images/rootfs.cpio"
        buildroot.ensure_rootfs(self.ws)
        self._calls()
        for name, change in (
                ("board line", lambda: self._yaml("brd/board.yaml", "BR2_D=2")),
                ("app line", lambda: self._yaml("app/app.yaml", "BR2_C=2")),
                ("LVGL", lambda: setattr(self, "lvgl_tag", "v10")),
                ("uapi", lambda: header.write_text("2")),
                ("base", lambda: (self.src / "configs/overtos_fdpic_defconfig").write_text("BR2_A=y\n"))):
            with self.subTest(name):
                check(warns=False)
                change()
                check(warns=True)
                with mock.patch.dict(os.environ, {"FAKE_MAKE_RC": "2"}), \
                        self.assertLogs("ove", "ERROR"), self.assertRaises(SystemExit):
                    buildroot.ensure_rootfs(self.ws, force=True)
                self._calls()
                check(warns=True)  # a failed rebuild keeps the warning
                buildroot.ensure_rootfs(self.ws, force=True)
                self._calls()
        check(warns=False)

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

    def test_profile_names_the_contributing_layers(self):
        self.assertEqual(buildroot.profile(self.ws), "overtos_fdpic")
        self._yaml("app/app.yaml", "BR2_C=1")
        self.assertEqual(buildroot.profile(self.ws), "overtos_fdpic-app")
        self._yaml("brd/board.yaml", "BR2_C=1")
        self.assertEqual(buildroot.rootfs_path(self.ws), str(
            self.root / "output/buildroot/overtos_fdpic-brd-app/images/rootfs.cpio"))
        (self.root / "app/app.yaml").write_text("name: app\n")
        self.assertEqual(buildroot.profile(self.ws), "overtos_fdpic-brd")

    def test_app_layer_overrides_board_layer_over_a_copied_base(self):
        base = (self.src / "configs/overtos_fdpic_defconfig").read_bytes()
        self._yaml("brd/board.yaml", "BR2_A=n", "BR2_C=1")
        self._yaml("app/app.yaml", "BR2_A=y")
        buildroot.ensure_rootfs(self.ws)
        merged = self.root / "output/buildroot/overtos_fdpic-brd-app/ove_defconfig"
        self.assertEqual(sorted(merged.read_text().splitlines()),
                         ["BR2_A=y", "BR2_B=y", "BR2_C=1"])
        self.assertEqual((self.src / "configs/overtos_fdpic_defconfig").read_bytes(), base)

    def test_unlanded_line_stops_before_the_build(self):
        self._yaml("app/app.yaml", "BR2_TYPO=y")
        with mock.patch.dict(os.environ, {"FAKE_DROP": "BR2_TYPO"}), \
                self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            buildroot.ensure_rootfs(self.ws)
        self.assertIn("BR2_TYPO", "\n".join(logs.output))
        self.assertEqual(len(self._calls()), 1)
        self.assertFalse((self.root / "output/buildroot/overtos_fdpic-app/.ove-build").exists())

    def test_unlanded_board_line_fails_and_the_rerun_starts_afresh(self):
        self._yaml("brd/board.yaml", "BR2_TYPO=y")
        with mock.patch.dict(os.environ, {"FAKE_DROP": "BR2_TYPO"}), \
                self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            buildroot.ensure_rootfs(self.ws)
        self.assertIn("BR2_TYPO", "\n".join(logs.output))
        self._yaml("brd/board.yaml", "BR2_C=1")
        with self.assertLogs("ove", "INFO") as logs:
            buildroot.ensure_rootfs(self.ws)
        self.assertIn("no finished configuration: removing", "\n".join(logs.output))

    def test_malformed_layer_is_an_error(self):
        (self.root / "app").mkdir()
        for text in ("buildroot_defconfig: BR2_A=y\n",
                     "buildroot_defconfig:\n  - # BR2_A is not set\n"):
            (self.root / "app/app.yaml").write_text(text)
            with self.subTest(text=text):
                with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
                    buildroot.profile(self.ws)
                self.assertIn("app/app.yaml", "\n".join(logs.output))

    def test_hard_float_layers_over_the_hardfloat_base(self):
        (self.src / "configs/overtos_fdpic_hardfloat_defconfig").write_text("BR2_HARD=y\n")
        self.ws.config = {"CONFIG_OVE_LINUX_GUEST_FLOAT_ABI_HARD": True}
        self._yaml("app/app.yaml", "BR2_C=1")
        buildroot.ensure_rootfs(self.ws)
        merged = self.root / "output/buildroot/overtos_fdpic_hardfloat-app/ove_defconfig"
        self.assertEqual(merged.read_text(), "BR2_HARD=y\nBR2_C=1\n")

    def test_optional_line_may_be_dropped(self):
        self._yaml("app/app.yaml", "# ove:optional", "BR2_TYPO=y")
        with mock.patch.dict(os.environ, {"FAKE_DROP": "BR2_TYPO"}):
            self.assertEqual(buildroot.ensure_rootfs(self.ws), self.app_image)

    def test_base_lines_are_not_checked(self):
        self._yaml("app/app.yaml", "BR2_C=1")
        with mock.patch.dict(os.environ, {"FAKE_DROP": "BR2_B"}):
            self.assertEqual(buildroot.ensure_rootfs(self.ws), self.app_image)

    def test_missing_source_says_run_download(self):
        shutil.rmtree(self.src)
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            buildroot.ensure_rootfs(self.ws)
        self.assertIn("ove download", "\n".join(logs.output))
        self.assertEqual(self._calls(), [])


if __name__ == "__main__":
    unittest.main()

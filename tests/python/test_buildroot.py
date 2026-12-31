# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Check how ove drives Buildroot to build the Linux personality rootfs."""

import contextlib
import hashlib
import io
import itertools
import json
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

import yaml

from ove import buildroot, dev_tree, doctor, download
from ove.manifest import invalidate_manifest_cache, load_manifest
from ove.utils import rev_hash
from ove.workspace import find_ove_dir

ROOT = Path(__file__).resolve().parents[2]

# Logs "cwd|outer make variables seen, B if bytecode may be written|argv".
# defconfig writes .config as BR2_DEFCONFIG without the FAKE_DROP symbols,
# with BR2_P defaulting to "usr" when BR2_M=y and to "bin" otherwise;
# menuconfig applies the sed script FAKE_MENU_EDIT to .config and exits
# FAKE_MENU_RC, and <pkg>-menuconfig does so to the package's .config after
# rewriting its first (date) line; printvars prints <O>/build/<pkg>-x for each
# <PKG>_DIR in VARS but those in FAKE_UNDEFINED; a dirclean call exits
# FAKE_DIRCLEAN_RC; <dir>/.stamp_kconfig_fixup_done writes <dir>/.config as a
# date line, CONFIG_B set as BR2_B is in <O>/.config and the package's listed
# fragments without the FAKE_DROP symbols, with CONFIG_P defaulting like BR2_P;
# the build call makes the image and, unless FAKE_NO_PKG_CONFIG is set, each
# package's .config there from its listed fragments without the FAKE_DROP
# symbols. A <PKG>_OVERRIDE_SRCDIR word makes every -x a -custom.
FAKE_MAKE = """#!/bin/sh
for a; do case "$a" in O=*) out="${a#O=}";; BR2_DEFCONFIG=*) defc="${a#*=}";;
    VARS=*) vars="${a#VARS=}";; *_OVERRIDE_SRCDIR=*) ver=custom;;
    busybox-menuconfig|uclibc-menuconfig) edit="${a%-*}";;
    */.stamp_kconfig_fixup_done) d="${a%/*}";; esac; done
frags() { sed -n "s/^BR2_$1_CONFIG_FRAGMENT_FILES=\\"\\(.*\\)\\"$/\\1/p" "$out/.config"; }
mkdir -p "$out"
[ -n "$PYTHONDONTWRITEBYTECODE" ] || pyc=B
printf '%s|%s|%s\\n' "$(pwd -P)" "${MAKEFLAGS+F}${MAKELEVEL+L}${MFLAGS+M}$pyc" "$*" >> "$FAKE_MAKE_LOG"
drop=$(echo ${FAKE_DROP:-NONE} | tr ' ' '|')
case "$*" in *" defconfig") grep -vE "^($drop)=" "$defc" > "$out/.config"
    grep -q ^BR2_P= "$defc" || { grep -q ^BR2_M=y "$defc" && echo BR2_P=usr || echo BR2_P=bin; } >> "$out/.config"
    exit 0;; esac
case "$*" in *" menuconfig "*) [ -z "$FAKE_MENU_EDIT" ] || sed -i "$FAKE_MENU_EDIT" "$out/.config"
    exit "${FAKE_MENU_RC:-0}";; esac
[ -z "$edit" ] || { sed -i "1s/.*/# $(date +%N)/;$FAKE_MENU_EDIT" "$out/build/$edit-x/.config"
    exit "${FAKE_MENU_RC:-0}"; }
case "$*" in *" printvars "*) for v in $vars; do
    case " $FAKE_UNDEFINED " in *" $v "*) continue;; esac
    echo "$v=$out/build/$(echo "${v%_DIR}" | tr A-Z a-z)-${ver:-x}"; done; exit 0;; esac
[ -z "$d" ] || { mkdir -p "$d"
    case "$d" in */uclibc-*) p=UCLIBC;; *) p=PACKAGE_BUSYBOX;; esac
    { date "+# %s%N"; sed -n "s/^BR2_B=/CONFIG_B=/p" "$out/.config"; cat $(frags $p) </dev/null; } | grep -vE "^($drop)=" > "$d/.config"
    grep -q ^CONFIG_P= "$d/.config" || { grep -q ^CONFIG_M=y "$d/.config" && echo CONFIG_P=usr || echo CONFIG_P=bin; } >> "$d/.config"
    exit 0; }
case "$*" in *" all") ;; *-dirclean*) exit "${FAKE_DIRCLEAN_RC:-0}";; esac
[ "${FAKE_MAKE_RC:-0}" = 0 ] || exit "$FAKE_MAKE_RC"
mkdir -p "$out/images" && : > "$out/images/rootfs.cpio"
for p in PACKAGE_BUSYBOX:busybox UCLIBC:uclibc; do
    files=$(frags ${p%:*})
    [ -n "$files" ] && [ -z "$FAKE_NO_PKG_CONFIG" ] || continue
    d="$out/build/${p#*:}-${ver:-x}"
    mkdir -p "$d" && cat $files | grep -vE "^($drop)=" > "$d/.config"
done
exit 0
"""


class EnsureRootfsTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = root = Path(tmp.name).resolve()
        self.addCleanup(lambda: invalidate_manifest_cache(str(root)))
        # Workspace.linux_guest_float_abi is None outside FreeRTOS.
        self.ws = SimpleNamespace(ove_dir=str(root), dl_dir=str(root / "dl"),
                                  output_dir=str(root / "output"), config={},
                                  linux_guest_float_abi=None,
                                  board_dir=str(root / "brd"), board_name="brd",
                                  app_dir=str(root / "app"), app_name="app",
                                  workspace_dir=str(root / "ws"),
                                  build_dir=str(root / "ws/build"),
                                  require_config=lambda: None)
        self.sha, self.lvgl_tag, self.lxp_sha = "a" * 40, "v9", "c" * 40
        self.lvgl = root / "dl" / f"lvgl-{rev_hash(self.lvgl_tag)}"
        self.lvgl.mkdir(parents=True)
        self.lxp_uapi = root / "dl" / f"lxp-{rev_hash(self.lxp_sha)}" / "include/uapi"
        self.lxp_uapi.mkdir(parents=True)
        self.log = root / "make.log"
        self.src = self._source(self.sha)
        self._script(root / "bin/make", FAKE_MAKE)
        for patch in (
                mock.patch.dict(os.environ, {
                    "PATH": f"{root / 'bin'}:{os.environ['PATH']}",
                    "FAKE_MAKE_LOG": str(self.log),
                    "MAKEFLAGS": "j4", "MAKELEVEL": "1", "MFLAGS": "-j4"}),
                mock.patch.object(buildroot, "load_manifest", lambda _: {
                    "tools": {"buildroot": {"version": self.sha, "branch": "lxp",
                                            "url": "https://github.com/Varcain/buildroot.git"}},
                    "libraries": {"lvgl": {"version": self.lvgl_tag},
                                  "lxp": {"version": self.lxp_sha, "branch": "main",
                                          "url": "https://github.com/Varcain/lxp.git"}}})):
            patch.start()
            self.addCleanup(patch.stop)
        os.environ.pop("PYTHONDONTWRITEBYTECODE", None)
        self.out = root / "output/buildroot/overtos_fdpic"
        self.stamp, self.marker = self.out / ".ove-build", self.out / "marker"
        self.app_image = str(root / "output/buildroot/overtos_fdpic-app/images/rootfs.cpio")
        self.private = root / "ws/build/buildroot/overtos_fdpic"
        self.switch = root / "output/buildroot-dev/.ove-dev"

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

    def _yaml(self, name, *lines, **kconfig):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(yaml.safe_dump({"buildroot_defconfig": list(lines),
                                        "buildroot_kconfig": kconfig}))

    def _ws_config(self, *lines, name="buildroot.config"):
        path = self.root / "ws" / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text("".join(f"{line}\n" for line in lines))

    def _calls(self):
        lines = self.log.read_text().splitlines() if self.log.exists() else []
        self.log.unlink(missing_ok=True)
        return [line.split("|", 2) for line in lines]

    def test_first_build_runs_defconfig_then_brmake(self):
        image = buildroot.ensure_rootfs(self.ws)
        self.assertEqual(image, str(self.out / "images/rootfs.cpio"))
        args = (f"-C {self.src} O={self.out} BR2_DL_DIR={self.root}/dl/br2-downloads "
                f"OVERTOS_LVBENCH_SITE={self.lvgl} "
                f"OVERTOS_LVBENCH_LXP_UAPI={self.lxp_uapi}")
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
        header = self.lxp_uapi / "sub/a.h"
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

    def test_qtmusic_app_layer(self):
        ws = self.ws
        ws.app_name = "linux_interop"
        ws.app_dir = str(ROOT / "apps/c/linux_interop")
        self.assertEqual(buildroot.profile(ws), "overtos_fdpic")
        ws.config["CONFIG_OVE_LINUX_QTMUSIC"] = True
        self.assertEqual(buildroot.profile(ws), "overtos_fdpic-linux_interop")
        app = buildroot._layers(ws)["app"]
        self.assertIn("BR2_PACKAGE_OVERTOS_QTMUSIC=y", app)
        self.assertNotIn("# BR2_PACKAGE_MICROPYTHON is not set", app)
        self._ws_config("# BR2_PACKAGE_OVERTOS_QTMUSIC is not set")
        self.assertEqual(buildroot._output(ws), str(self.private.parent / "overtos_fdpic-linux_interop"))
        self.assertEqual(buildroot._layers(ws)["workspace"],
                         ["# BR2_PACKAGE_OVERTOS_QTMUSIC is not set"])
        ws.config["CONFIG_OVE_LINUX_QTMUSIC"] = False
        self.assertEqual(buildroot._output(ws), str(self.private))

    def test_hardfloat_qtmusic_layer(self):
        ws = self.ws
        ws.app_name = "linux_interop"
        ws.app_dir = str(ROOT / "apps/c/linux_interop")
        ws.config["CONFIG_OVE_LINUX_GUEST_FLOAT_ABI_HARD"] = True
        self.assertEqual(buildroot.profile(ws), "overtos_fdpic_hardfloat")
        ws.config["CONFIG_OVE_LINUX_QTMUSIC"] = True
        self.assertEqual(buildroot.profile(ws), "overtos_fdpic_hardfloat-linux_interop")
        app = buildroot._layers(ws)["app"]
        self.assertIn("BR2_TOOLCHAIN_BUILDROOT_WCHAR=y", app)
        self.assertIn("BR2_PACKAGE_OVERTOS_QTMUSIC=y", app)
        hooks = next(line for line in app if line.startswith("BR2_ROOTFS_POST_BUILD_SCRIPT="))
        self.assertIn("board/overtos/post-build.sh board/overtos/post-build-hardfloat.sh "
                      "board/overtos/qt/post-build.sh", hooks)
        ws.config["CONFIG_OVE_LINUX_GUEST_FLOAT_ABI_HARD"] = False
        soft = buildroot._layers(ws)["app"]
        self.assertNotIn("BR2_TOOLCHAIN_BUILDROOT_WCHAR=y", soft)
        self.assertNotIn("post-build-hardfloat.sh", " ".join(soft))

    def test_qtmusic_post_build_commands(self):
        target = self.root / "target"
        hook = ROOT / "apps/c/linux_interop/qtmusic/post-build.py"
        subprocess.run([hook, target], check=True)  # Optional packages absent.
        scripts = target / "usr/share/lua/5.4"
        scripts.mkdir(parents=True)
        commands = target / "usr/bin"
        commands.mkdir()
        converters = ("json2lua", "lua2json")
        for name in converters:
            (scripts / f"{name}.lua").write_text(f"#!/usr/bin/env lua\n-- {name}\n")
            (commands / name).write_text("#!/bin/sh\nexec /host/bin/lua\n")
        init = target / "etc/init.d"
        init.mkdir(parents=True)
        obsolete = (commands / "wcurl", init / "rcK", init / "S01seedrng")
        kept = (commands / "curl", commands / "wget", init / "rcS", init / "S11modules")
        for path in obsolete + kept:
            path.touch()
        inittab = target / "etc/inittab"
        mounts = "::sysinit:/bin/mount -a\n"
        shutdown = "::shutdown:/bin/umount -a -r\n"
        inittab.write_text(mounts + "::sysinit:/bin/mount -o remount,rw /\n" + shutdown)

        for _ in range(2):
            subprocess.run([hook, target], check=True)
            for name in converters:
                command = commands / name
                self.assertEqual(command.read_bytes(), (scripts / f"{name}.lua").read_bytes())
                self.assertEqual(command.stat().st_mode & 0o777, 0o755)
            for path in obsolete:
                self.assertFalse(path.exists())
            for path in kept:
                self.assertTrue(path.exists())
            self.assertEqual(inittab.read_text(), mounts + shutdown)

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
                     "buildroot_defconfig:\n  - # BR2_A is not set\n",
                     "buildroot_defconfig:\n  - FOO=1\n"):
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

    def test_buildroot_config_builds_in_a_private_output(self):
        self._yaml("app/app.yaml", "BR2_C=1")
        self._ws_config("# a comment", "", "BR2_D=1", "# ove:optional", "BR2_OPT=y")
        image = str(self.private / "images/rootfs.cpio")
        self.assertEqual(buildroot.profile(self.ws), "overtos_fdpic-app")
        self.assertEqual(buildroot.rootfs_path(self.ws), image)
        with mock.patch.dict(os.environ, {"FAKE_DROP": "BR2_OPT"}):
            self.assertEqual(buildroot.ensure_rootfs(self.ws), image)
        self.assertEqual((self.private / "ove_workspace_defconfig").read_text(),
                         "BR2_D=1\n# ove:optional\nBR2_OPT=y\n")
        self.assertEqual(self._calls()[1][0], str(self.private))
        self.assertTrue(Path(f"{self.private}.lock").exists())
        self.assertFalse((self.root / "output/buildroot").exists())

    def test_workspace_layer_is_merged_last(self):
        self._yaml("brd/board.yaml", "BR2_A=n", "BR2_C=1", "BR2_D=1")
        self._yaml("app/app.yaml", "BR2_C=2", "BR2_D=2")
        self._ws_config("BR2_D=3", "# BR2_B is not set")
        buildroot.ensure_rootfs(self.ws)
        self.assertEqual(sorted((self.private / "ove_defconfig").read_text().splitlines()),
                         ["# BR2_B is not set", "BR2_A=n", "BR2_C=2", "BR2_D=3"])

    def test_unlanded_workspace_line_stops_before_the_build(self):
        self._ws_config("BR2_TYPO=y")
        with mock.patch.dict(os.environ, {"FAKE_DROP": "BR2_TYPO"}), \
                self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            buildroot.ensure_rootfs(self.ws)
        self.assertIn("BR2_TYPO", "\n".join(logs.output))
        self.assertEqual(len(self._calls()), 1)

    def test_malformed_workspace_line_is_an_error(self):
        for line in ("BR2_X = y", "CONFIG_X=y"):
            with self.subTest(line):
                self._ws_config("# fine", line)
                with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
                    buildroot.ensure_rootfs(self.ws)
                self.assertIn(f"ws/buildroot.config:2: not a BR2_ line: {line}",
                              "\n".join(logs.output))
                self.assertEqual(self._calls(), [])

    def test_digest_leaves_out_an_empty_workspace_layer(self):
        args = (self.ws, str(self.src), "v9", str(self.lxp_uapi))
        with mock.patch.object(buildroot, "_layers",
                               return_value={"board": [], "app": []}):
            without = buildroot._inputs_digest(*args)
        self.assertEqual(buildroot._inputs_digest(*args), without)

    def test_edited_buildroot_config_warns_without_make(self):
        self._ws_config("BR2_E=1")
        image = buildroot.ensure_rootfs(self.ws)
        self._calls()
        self._ws_config("BR2_E=2")
        with self.assertLogs("ove", "WARNING") as logs:
            self.assertEqual(buildroot.ensure_rootfs(self.ws), image)
        self.assertIn("buildroot.config", "\n".join(logs.output))
        self.assertEqual(self._calls(), [])

    def test_pin_change_wipes_the_private_output_only(self):
        buildroot.ensure_rootfs(self.ws)
        self.marker.touch()
        self._ws_config("BR2_E=1")
        buildroot.ensure_rootfs(self.ws)
        (self.private / "marker").touch()
        self.sha = "b" * 40
        self._source(self.sha)
        buildroot.ensure_rootfs(self.ws)
        self.assertFalse((self.private / "marker").exists())
        self.assertEqual((self.private / ".ove-build").read_text(), self.sha)
        self.assertTrue(self.marker.exists())

    def test_hard_float_gets_its_own_private_output(self):
        (self.src / "configs/overtos_fdpic_hardfloat_defconfig").write_text("BR2_HARD=y\n")
        self._ws_config("BR2_E=1")
        soft = buildroot.ensure_rootfs(self.ws)
        self.ws.config = {"CONFIG_OVE_LINUX_GUEST_FLOAT_ABI_HARD": True}
        hard = self.root / "ws/build/buildroot/overtos_fdpic_hardfloat"
        self.assertEqual(buildroot.ensure_rootfs(self.ws), str(hard / "images/rootfs.cpio"))
        self.assertEqual((hard / "ove_defconfig").read_text(), "BR2_HARD=y\nBR2_E=1\n")
        self.assertTrue(os.path.isfile(soft))

    def _cmd(self, *targets, key=False, modify=False, reset=False, finish=False, **config):
        self.ws.config = {"CONFIG_OVE_LINUX": True, **config}
        with mock.patch.object(buildroot, "Workspace", lambda: self.ws):
            buildroot.cmd_buildroot(SimpleNamespace(targets=list(targets), cache_key=key,
                                                    modify=modify, reset=reset, finish=finish))

    def _key(self, *targets, **config):
        """What 'ove buildroot --cache-key' prints."""
        with contextlib.redirect_stdout(io.StringIO()) as out:
            self._cmd(*targets, key=True, **config)
        return out.getvalue()

    def test_cache_key_matches_the_build_stamps(self):
        self._yaml("app/app.yaml", "BR2_C=1")
        header = self.lxp_uapi / "a.h"
        header.write_text("1")
        self._cmd()
        self._calls()
        out = self.root / "output/buildroot/overtos_fdpic-app"
        key = self._key()
        self.assertEqual(key, f"overtos_fdpic-app-{(out / '.ove-build').read_text()}-"
                              f"{(out / '.ove-inputs').read_text()}\n")
        for name, change in (
                ("app line", lambda: self._yaml("app/app.yaml", "BR2_C=2")),
                ("uapi", lambda: header.write_text("2"))):
            with self.subTest(name):
                change()
                self.assertNotEqual(self._key(), key)
                key = self._key()
        self.assertEqual(self._calls(), [])

    def test_cache_key_runs_no_make_and_writes_nothing(self):
        before = sorted(self.root.rglob("*"))
        self.assertRegex(self._key(), rf"^overtos_fdpic-{self.sha}-[0-9a-f]{{64}}\n$")
        self.assertEqual(sorted(self.root.rglob("*")), before)
        self.assertFalse((self.root / "output").exists())

    def test_cache_key_refuses_targets(self):
        with self.assertLogs("ove", "ERROR") as logs, \
                self.assertRaises(SystemExit) as exit_:
            self._key("printvars")
        self.assertEqual(exit_.exception.code, 1)
        self.assertIn("takes no targets", "\n".join(logs.output))
        self.assertEqual(self._calls(), [])

    def _args(self):
        return (f"O={self.out} BR2_DL_DIR={self.root}/dl/br2-downloads "
                f"OVERTOS_LVBENCH_SITE={self.lvgl} "
                f"OVERTOS_LVBENCH_LXP_UAPI={self.lxp_uapi}")

    def test_targets_run_after_configure_with_ove_variables_last(self):
        with self.assertRaises(SystemExit) as exit_:
            self._cmd("busybox-rebuild", "V=1", f"O={self.root}/x")
        self.assertEqual(exit_.exception.code, 0)
        args = self._args()
        self.assertEqual([c[1:] for c in self._calls()],
                         [["", f"-C {self.src} {args} BR2_DEFCONFIG="
                               f"{self.out}/ove_defconfig defconfig"],
                          ["", f"-C {self.src} busybox-rebuild V=1 "
                               f"O={self.root}/x {args}"]])
        self.assertEqual(self.stamp.read_text(), self.sha)
        self.assertFalse((self.out / ".ove-inputs").exists())
        # The image exists now; a target still configures and runs make.
        with mock.patch.dict(os.environ, {"FAKE_MAKE_RC": "3"}), \
                self.assertRaises(SystemExit) as exit_:
            self._cmd("busybox-rebuild")
        self.assertEqual(exit_.exception.code, 3)
        self.assertEqual(len(self._calls()), 2)

    def test_variables_alone_go_to_the_normal_build(self):
        self._cmd("V=1")
        self.assertEqual([c[1:] for c in self._calls()][1],
                         ["", f"-C {self.src} V=1 {self._args()} "
                              "BR_FORCE_CHECK_DEPENDENCIES=YES "
                              "overtos-lvbench-dirclean all"])
        self.assertTrue((self.out / ".ove-inputs").exists())

    def test_refused_targets_run_no_make(self):
        menu = "buildroot-menuconfig' (it saves buildroot.config)"
        for why, words in (
                (f"regenerates the defconfig from the layers; use 'make {menu}",
                 ("savedefconfig", "update-defconfig")),
                ("the Buildroot source tree; set BusyBox and uClibc options",
                 ("busybox-update-config", "linux-update-defconfig")),
                ("the Buildroot source tree\n", ("release", ".checkpackageignore")),
                ("runs alone", ("menuconfig", "nconfig", "xconfig", "gconfig")),
                (f"lost at the next configure; use 'make {menu}", (
                    "config", "oldconfig", "defconfig", "qemu_defconfig", "randconfig",
                    "allyesconfig", "allnoconfig", "alldefconfig", "randpackageconfig",
                    "allyespackageconfig", "allnopackageconfig"))):
            for word in words:
                with self.subTest(word):
                    with self.assertLogs("ove", "ERROR") as logs, \
                            self.assertRaises(SystemExit) as exit_:
                        self._cmd("printvars", word)
                    self.assertNotEqual(exit_.exception.code, 0)
                    self.assertIn(why, "\n".join(logs.output) + "\n")
                    self.assertEqual(self._calls(), [])
        with mock.patch.dict(os.environ, {"OVE_LINUX_ROOTFS": "/r.cpio"}), \
                self.assertLogs("ove", "WARNING") as logs, self.assertRaises(SystemExit):
            self._cmd("olddefconfig", "syncconfig", "VARS=savedefconfig",
                      "X=a-update-config")
        self.assertIn("/r.cpio", "\n".join(logs.output))
        self.assertEqual(len(self._calls()), 2)

    def test_a_saved_local_tree_line_is_ignored(self):
        stale = {"CONFIG_OVE_BUILDROOT": "../buildroot"}
        self.assertEqual(self._key(**stale), self._key())
        self._cmd(**stale)
        self.assertEqual([c[2].split()[-1] for c in self._calls()],
                         ["defconfig", "all"])

    def _edit(self, sed, rc=0, editor="menuconfig"):
        """Run 'ove buildroot <editor> V=1' with the given edit; its output."""
        with mock.patch.dict(os.environ, {"FAKE_MENU_EDIT": sed, "FAKE_MENU_RC": str(rc)}), \
                contextlib.redirect_stdout(io.StringIO()) as out:
            self._cmd(editor, "V=1")
        return out.getvalue()

    def _gone(self):
        self.assertFalse(self.private.parent.exists())
        self.assertFalse(Path(f"{self.private}.lock").exists())
        self.assertFalse((self.root / "ws/buildroot.config").exists())

    def test_editor_saves_the_delta_in_the_private_output(self):
        self._yaml("app/app.yaml", "BR2_D=1")
        self.assertIn("1 options changed", self._edit("$a BR2_C=1"))
        self.assertEqual((self.root / "ws/buildroot.config").read_text(),
                         "# Workspace Buildroot customizations (from menuconfig)\n"
                         "# Regenerate with: make buildroot-menuconfig\nBR2_C=1\n")
        self.assertEqual(buildroot._layers(self.ws)["workspace"], ["BR2_C=1"])
        args = self._args().replace(str(self.out), str(self.private))
        defconfig = f"-C {self.src} {args} BR2_DEFCONFIG={self.private}/ove_defconfig defconfig"
        self.assertEqual([c[2] for c in self._calls()],
                         [defconfig, f"-C {self.src} menuconfig V=1 {args}", defconfig])
        self.assertFalse((self.root / "output/buildroot").exists())

    def test_editor_without_changes_leaves_nothing(self):
        self.assertIn("No changes made.", self._edit(""))
        self.assertEqual(len(self._calls()), 2)
        self._gone()

    def test_editor_keeps_lines_and_a_full_revert_removes_them(self):
        self._ws_config("BR2_D=1")
        self._edit("s/^BR2_B=y/BR2_B=2/")
        self.assertEqual(buildroot._layers(self.ws)["workspace"], ["BR2_B=2", "BR2_D=1"])
        self.assertEqual(len(self._calls()), 4)
        out = self._edit("s/^BR2_B=2/BR2_B=y/; /^BR2_D=/d")
        self.assertIn("All changes reverted", out)
        self._gone()

    def test_editor_saves_a_default_the_next_configure_would_change(self):
        out = self._edit("$a BR2_M=y")
        self.assertEqual(buildroot._layers(self.ws)["workspace"], ["BR2_M=y", "BR2_P=bin"])
        self.assertIn("2 options changed", out)
        self.assertIn("The first build", out)
        self.assertEqual(len(self._calls()), 4)
        self.assertEqual((self.private / ".ove-build").read_text(), self.sha)

    def test_editor_keeps_a_built_private_output(self):
        self._ws_config("BR2_D=1")
        buildroot.ensure_rootfs(self.ws)
        (self.private / "marker").touch()
        text = (self.root / "ws/buildroot.config").read_text()
        self.assertIn("No changes made.", self._edit(""))
        with self.assertLogs("ove", "ERROR"), self.assertRaises(SystemExit):
            self._edit("$a BR2_C=1", rc=3)
        self.assertEqual((self.root / "ws/buildroot.config").read_text(), text)
        self.assertTrue((self.private / "marker").exists())
        self.assertNotIn("The first build", self._edit("$a BR2_C=1"))

    def test_editor_warns_about_a_value_it_cannot_reproduce(self):
        with self.assertNoLogs("ove", "WARNING"):
            self._edit("$a BR2_M=y")
        with mock.patch.dict(os.environ, {"FAKE_DROP": "BR2_C"}), \
                self.assertLogs("ove", "WARNING") as logs:
            self._edit("$a BR2_C=1")
        self.assertIn("BR2_C", "\n".join(logs.output))

    def test_editor_failure_writes_nothing(self):
        with self.assertLogs("ove", "ERROR"), self.assertRaises(SystemExit) as exit_:
            self._edit("$a BR2_C=1", rc=3)
        self.assertEqual(exit_.exception.code, 3)
        self._gone()

    def _fragments(self, out):
        """The package fragment files in out, and the BR2_ lines listing them."""
        files = {f.name: f.read_text() for f in out.glob("ove_*.config")}
        listed = [x for x in (out / "ove_defconfig").read_text().splitlines()
                  if "_CONFIG_FRAGMENT_FILES=" in x]
        return files, listed

    def _listed(self, out, pkg):
        symbol = dict(busybox="BR2_PACKAGE_BUSYBOX", uclibc="BR2_UCLIBC")[pkg]
        paths = " ".join(f"{out}/ove_{pkg}_{x}.config" for x in ("board", "app", "workspace"))
        return f'{symbol}_CONFIG_FRAGMENT_FILES="{paths}"'

    def test_package_lines_go_to_one_fragment_per_layer(self):
        buildroot.ensure_rootfs(self.ws)
        self.assertEqual((self.out / "ove_defconfig").read_text(), "BR2_A=y\nBR2_B=y\n")
        self.assertEqual(self._fragments(self.out), ({}, []))
        self._yaml("brd/board.yaml", busybox=["CONFIG_A=y"])
        self._yaml("app/app.yaml", "BR2_C=1", busybox=["# CONFIG_A is not set"],
                   uclibc=["UCLIBC_HAS_IPV6=y"])
        buildroot.ensure_rootfs(self.ws)
        out = self.root / "output/buildroot/overtos_fdpic-brd-app"
        files, listed = self._fragments(out)
        self.assertEqual(files, {
            "ove_busybox_board.config": "CONFIG_A=y\n",
            "ove_busybox_app.config": "# CONFIG_A is not set\n",
            "ove_busybox_workspace.config": "", "ove_uclibc_board.config": "",
            "ove_uclibc_app.config": "UCLIBC_HAS_IPV6=y\n", "ove_uclibc_workspace.config": ""})
        self.assertEqual(listed, [self._listed(out, "busybox"), self._listed(out, "uclibc")])
        self.assertEqual((out / "ove_defconfig").read_text().splitlines()[-2:], listed)

    def test_fragments_are_written_only_when_they_change(self):
        self._yaml("app/app.yaml", busybox=["CONFIG_A=y"], uclibc=["UCLIBC_X=y"])
        buildroot.ensure_rootfs(self.ws)
        out = Path(self.app_image).parents[1]
        for f in out.glob("ove_*.config"):
            os.utime(f, ns=(1, 1))
        buildroot.ensure_rootfs(self.ws, force=True)
        self._yaml("app/app.yaml", busybox=["CONFIG_A=y"], uclibc=["UCLIBC_X=n"])
        with self.assertLogs("ove", "WARNING"):  # the uClibc change
            buildroot.ensure_rootfs(self.ws, force=True)
        self.assertEqual({f.name for f in out.glob("ove_*.config")
                          if f.stat().st_mtime_ns != 1}, {"ove_uclibc_app.config"})

    def test_fragments_stay_listed_once_an_output_had_package_lines(self):
        self._ws_config("BR2_E=1")
        self._ws_config("CONFIG_A=y", name="busybox.config")
        buildroot.ensure_rootfs(self.ws)
        listed = [self._listed(self.private, "busybox")]
        for change in (lambda: self._ws_config(name="busybox.config"),
                       lambda: (self.root / "ws/busybox.config").unlink()):
            change()
            buildroot.ensure_rootfs(self.ws, force=True)
            self.assertEqual(self._fragments(self.private), (dict.fromkeys(
                (f"ove_busybox_{x}.config" for x in ("board", "app", "workspace")), ""), listed))

    def test_package_lines_choose_the_output(self):
        self._yaml("app/app.yaml", uclibc=["UCLIBC_X=y"])
        self.assertEqual(buildroot.rootfs_path(self.ws), self.app_image)
        for name in ("busybox.config", "uclibc.config"):
            with self.subTest(name):
                self._ws_config(name=name)
                self.assertEqual(buildroot.rootfs_path(self.ws),
                                 str(self.private / "images/rootfs.cpio"))
                (self.root / "ws" / name).unlink()

    def test_digest_covers_package_lines_only_when_there_are_some(self):
        args = (self.ws, str(self.src), "v9", str(self.lxp_uapi))
        self._yaml("app/app.yaml", "BR2_C=1")
        self._ws_config(name="busybox.config")
        old = hashlib.sha256(b"BR2_A=y\nBR2_B=y\n" + repr(
            ({"board": [], "app": ["BR2_C=1"]}, "v9")).encode()).hexdigest()
        self.assertEqual(buildroot._inputs_digest(*args), old)
        self._ws_config("CONFIG_A=y", name="busybox.config")
        self.assertNotEqual(buildroot._inputs_digest(*args), old)

    def test_malformed_package_lines_are_errors(self):
        for kconfig, error in (
                ({"glibc": []}, "app/app.yaml: buildroot_kconfig: unknown package glibc"),
                ({"busybox": "CONFIG_A=y"}, "buildroot_kconfig.busybox must be a list"),
                ({"busybox": ["A=y"]}, "buildroot_kconfig.busybox: not a valid line: A=y")):
            self._yaml("app/app.yaml", **kconfig)
            with self.subTest(error), self.assertLogs("ove", "ERROR") as logs, \
                    self.assertRaises(SystemExit):
                buildroot.profile(self.ws)
            self.assertIn(error, "\n".join(logs.output))
        (self.root / "app/app.yaml").unlink()
        self._ws_config("# fine", "BR2_X=y", name="busybox.config")
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            buildroot.ensure_rootfs(self.ws)
        self.assertIn("ws/busybox.config:2: not a BusyBox line: BR2_X=y", "\n".join(logs.output))

    def test_a_user_fragment_line_is_overridden_and_fails_the_check(self):
        self._yaml("app/app.yaml", 'BR2_PACKAGE_BUSYBOX_CONFIG_FRAGMENT_FILES="/x"',
                   busybox=["CONFIG_A=y"])
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            buildroot.ensure_rootfs(self.ws)
        self.assertIn("BR2_PACKAGE_BUSYBOX_CONFIG_FRAGMENT_FILES", "\n".join(logs.output))
        self.assertEqual(len(self._calls()), 1)

    def test_a_package_line_that_did_not_land_fails_after_the_build(self):
        inputs = self.private / ".ove-inputs"
        self._ws_config("CONFIG_A=y", name="busybox.config")
        buildroot.ensure_rootfs(self.ws)
        self._calls()
        self._yaml("brd/board.yaml", busybox=["CONFIG_TYPO=y"])
        with mock.patch.dict(os.environ, {"FAKE_DROP": "CONFIG_TYPO"}), \
                self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            buildroot.ensure_rootfs(self.ws, force=True)
        self.assertIn("BusyBox did not take", "\n".join(logs.output))
        self.assertIn("CONFIG_TYPO: requested y, got absent", "\n".join(logs.output))
        self.assertFalse(inputs.exists())
        calls = self._calls()
        self.assertEqual(len(calls), 3)
        args = self._args().replace(str(self.out), str(self.private))
        self.assertEqual(calls[2][1:], ["", f"-s -C {self.src} {args} printvars "
                                            "VARS=BUSYBOX_DIR"])
        # Back to the lines last built: the failed image is still out of date.
        self._yaml("brd/board.yaml")
        with self.assertLogs("ove", "WARNING"):
            buildroot.ensure_rootfs(self.ws)
        self.assertEqual(self._calls(), [])
        buildroot.ensure_rootfs(self.ws, force=True)
        self.assertTrue(inputs.exists())

    def test_the_check_sees_the_package_dirs_the_build_used(self):
        self._yaml("app/app.yaml", busybox=["CONFIG_A=y"])
        buildroot.ensure_rootfs(self.ws, words=("BUSYBOX_OVERRIDE_SRCDIR=/x",))
        args = self._args().replace(str(self.out), str(Path(self.app_image).parents[1]))
        self.assertEqual(self._calls()[-1][1:], [
            "", f"-s -C {self.src} BUSYBOX_OVERRIDE_SRCDIR=/x {args} printvars VARS=BUSYBOX_DIR"])

    def test_uclibc_lines_are_checked_without_a_prefix(self):
        self._yaml("app/app.yaml", uclibc=["UCLIBC_TYPO=y"])
        with mock.patch.dict(os.environ, {"FAKE_DROP": "UCLIBC_TYPO"}), \
                self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            buildroot.ensure_rootfs(self.ws)
        self.assertIn("UCLIBC_TYPO: requested y, got absent", "\n".join(logs.output))
        self._yaml("app/app.yaml", uclibc=["UCLIBC_X=y", "# UCLIBC_Y is not set"])
        with self.assertLogs("ove", "WARNING"):  # the image was built
            self.assertEqual(buildroot.ensure_rootfs(self.ws, force=True), self.app_image)

    def test_an_optional_package_line_may_be_dropped(self):
        self._yaml("app/app.yaml", busybox=["# ove:optional", "CONFIG_TYPO=y"])
        with mock.patch.dict(os.environ, {"FAKE_DROP": "CONFIG_TYPO"}):
            self.assertEqual(buildroot.ensure_rootfs(self.ws), self.app_image)
        self.assertIn("printvars", self._calls()[-1][2])

    def test_package_lines_without_a_package_config_are_an_error(self):
        self._yaml("app/app.yaml", busybox=["CONFIG_A=y"])
        with mock.patch.dict(os.environ, {"FAKE_NO_PKG_CONFIG": "1"}), \
                self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            buildroot.ensure_rootfs(self.ws)
        out = Path(self.app_image).parents[1]
        self.assertIn(f"BusyBox has config lines but no .config in {out}/build/busybox-x",
                      "\n".join(logs.output))
        self.assertFalse((out / ".ove-inputs").exists())

    def test_a_uclibc_change_in_a_built_output_warns(self):
        out = Path(self.app_image).parents[1]
        for name, kconfig, warns in (
                ("first build", dict(busybox=["CONFIG_A=y"], uclibc=["UCLIBC_X=y"]), False),
                ("busybox", dict(busybox=["CONFIG_A=n"], uclibc=["UCLIBC_X=y"]), False),
                ("uclibc", dict(busybox=["CONFIG_A=n"], uclibc=["UCLIBC_X=n"]), True)):
            self._yaml("app/app.yaml", **kconfig)
            with self.subTest(name), \
                    (self.assertLogs if warns else self.assertNoLogs)("ove", "WARNING") as logs:
                buildroot.ensure_rootfs(self.ws, force=True)
            if warns:
                self.assertIn(f"The uClibc configuration changed; packages already built "
                              f"keep the old C library. Delete {out}", "\n".join(logs.output))

    def test_editor_keeps_an_output_a_package_file_needs(self):
        self._ws_config("CONFIG_A=y", name="busybox.config")
        buildroot.ensure_rootfs(self.ws)
        (self.private / "marker").touch()
        self.assertIn("No changes made.", self._edit(""))
        self._edit("$a BR2_C=1")
        self.assertIn("All changes reverted", self._edit("/^BR2_C=/d"))
        self.assertFalse((self.root / "ws/buildroot.config").exists())
        self.assertTrue((self.private / "marker").exists())

    def _package_calls(self, pkg, *steps):
        """The make calls of a package editor session, one per step name."""
        args = self._args().replace(str(self.out), str(self.private))
        calls = {
            "defconfig": f"-C {self.src} {args} BR2_DEFCONFIG={self.private}/ove_defconfig "
                         "defconfig",
            "printvars": f"-s -C {self.src} V=1 {args} printvars VARS={pkg.upper()}_DIR",
            "stage": f"-C {self.src} V=1 {args} "
                     f"{self.private}/build/{pkg}-x/.stamp_kconfig_fixup_done",
            "editor": f"-C {self.src} {pkg}-menuconfig V=1 {args}"}
        return [calls[step] for step in steps]

    def test_package_editor_saves_the_delta_in_a_workspace_file(self):
        self._yaml("app/app.yaml", busybox=["CONFIG_D=1"])
        out = self._edit("$a CONFIG_C=1", editor="busybox-menuconfig")
        self.assertIn(f"1 options changed, saved to {self.root}/ws/busybox.config", out)
        self.assertEqual((self.root / "ws/busybox.config").read_text(),
                         "# Workspace BusyBox customizations (from busybox-menuconfig)\n"
                         "# Regenerate with: make buildroot-busybox-menuconfig\nCONFIG_C=1\n")
        self.assertEqual([c[2] for c in self._calls()], self._package_calls(
            "busybox", "defconfig", "printvars", "stage", "editor", "defconfig", "stage"))
        self.assertFalse((self.root / "ws/buildroot.config").exists())
        self.assertFalse((self.root / "output/buildroot").exists())

    def test_uclibc_editor_saves_lines_without_a_prefix(self):
        self._edit("$a UCLIBC_Y=y", editor="uclibc-menuconfig")
        self.assertEqual(buildroot._kconfig_layers(self.ws)["uclibc"]["workspace"],
                         ["UCLIBC_Y=y"])
        self.assertIn("(from uclibc-menuconfig)", (self.root / "ws/uclibc.config").read_text())

    def test_package_editor_without_changes_leaves_nothing(self):
        # The editor rewrites the date line, as BusyBox's does.
        self.assertIn("No changes made.", self._edit("", editor="busybox-menuconfig"))
        self.assertEqual(len(self._calls()), 4)
        self._gone()
        self.assertFalse((self.root / "ws/busybox.config").exists())

    def test_package_editor_keeps_lines_and_a_full_revert_removes_them(self):
        self._ws_config("CONFIG_D=1", name="busybox.config")
        self._edit("s/^CONFIG_B=y/CONFIG_B=2/", editor="busybox-menuconfig")
        self.assertEqual(buildroot._kconfig_layers(self.ws)["busybox"]["workspace"],
                         ["CONFIG_B=2", "CONFIG_D=1"])
        self.assertEqual([c[2] for c in self._calls()], self._package_calls(
            "busybox", "defconfig", "printvars", "stage", "stage", "editor", "defconfig",
            "stage"))
        out = self._edit("s/^CONFIG_B=2/CONFIG_B=y/; /^CONFIG_D=/d", editor="busybox-menuconfig")
        self.assertIn("All changes reverted to the board and app configuration. "
                      "busybox.config removed.", out)
        self._gone()
        self.assertFalse((self.root / "ws/busybox.config").exists())

    def test_package_editor_saves_a_default_the_stage_would_change(self):
        out = self._edit("$a CONFIG_M=y", editor="busybox-menuconfig")
        self.assertEqual(buildroot._kconfig_layers(self.ws)["busybox"]["workspace"],
                         ["CONFIG_M=y", "CONFIG_P=bin"])
        self.assertIn("2 options changed", out)
        self.assertEqual([c[2] for c in self._calls()][-3:],
                         self._package_calls("busybox", "defconfig", "stage", "stage"))

    def test_package_editor_applies_buildroot_config_throughout(self):
        self._ws_config("BR2_B=2")
        self._edit("$a CONFIG_C=1", editor="busybox-menuconfig")
        self.assertEqual(buildroot._kconfig_layers(self.ws)["busybox"]["workspace"],
                         ["CONFIG_C=1"])

    def test_a_failed_reference_stage_restores_the_fragment(self):
        self._ws_config("UCLIBC_X=y", name="uclibc.config")
        buildroot.ensure_rootfs(self.ws)
        fragment = self.private / "ove_uclibc_workspace.config"
        stamp = self.private / "build/uclibc-x/.stamp_dotconfig"
        stamp.touch()

        def fail(*_):
            self.assertEqual(fragment.read_text(), "")
            raise SystemExit(1)
        with mock.patch.object(buildroot, "_stage", fail), self.assertRaises(SystemExit):
            self._edit("", editor="uclibc-menuconfig")
        self.assertEqual(fragment.read_text(), "UCLIBC_X=y\n")
        self.assertFalse(stamp.exists())  # so the next merge runs
        with self.assertNoLogs("ove", "WARNING"):
            buildroot.ensure_rootfs(self.ws, force=True)

    def test_a_failed_stage_logs_its_output_tail(self):
        self._script(self.root / "bin/make", "#!/bin/sh\nseq 30; echo bad-merge >&2; exit 2\n")
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            buildroot._stage(str(self.src), str(self.root / "b"), [], os.environ)
        out = "\n".join(logs.output)
        self.assertIn(f"Buildroot {self.root}/b/.stamp_kconfig_fixup_done failed:\n12\n", out)
        self.assertIn("30\nbad-merge", out)
        self.assertNotIn("\n11\n", out)

    def test_package_editors_run_alone_and_edit_a_workspace_file(self):
        for word in ("busybox-menuconfig", "busybox-xconfig", "busybox-gconfig",
                     "uclibc-menuconfig", "uclibc-nconfig"):
            with self.subTest(word):
                with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
                    self._cmd("printvars", word)
                self.assertIn("runs alone", "\n".join(logs.output))
                with mock.patch.object(buildroot, "edit_config") as edit:
                    self._cmd(word, "V=1")
                edit.assert_called_once_with(self.ws, word, ["V=1"])
                self.assertEqual(self._calls(), [])
        with mock.patch.object(buildroot, "edit_config") as edit, \
                self.assertRaises(SystemExit) as exit_:
            self._cmd("uclibc-xconfig")
        self.assertEqual(exit_.exception.code, 0)
        edit.assert_not_called()
        self.assertTrue(self._calls()[-1][2].startswith(f"-C {self.src} uclibc-xconfig "))

    def test_uclibc_editor_warns_once_and_only_on_a_save(self):
        self._ws_config("UCLIBC_X=y", name="uclibc.config")
        buildroot.ensure_rootfs(self.ws)
        with self.assertNoLogs("ove", "WARNING"):
            self.assertIn("No changes made.", self._edit("", editor="uclibc-menuconfig"))
        # The add-back pass runs too, and the warning is still given once.
        with self.assertLogs("ove", "WARNING") as logs:
            self.assertIn("3 options changed", self._edit("$a CONFIG_M=y",
                                                          editor="uclibc-menuconfig"))
        self.assertEqual(logs.output, [
            f"WARNING:ove:The uClibc configuration changed; packages already built keep "
            f"the old C library. Delete {self.private} for a clean rebuild "
            "(about 15-20 minutes)."])

    def _git(self, cwd, *args):
        return subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@t",
                               "-c", "commit.gpgsign=false", "-C", str(cwd), *args],
                              check=True, capture_output=True, text=True).stdout.strip()

    def _dev(self):
        """A committed copy in output/dev/buildroot, with the dev switch on."""
        copy = self.root / "output/dev/buildroot"
        shutil.copytree(self.src, copy)
        (copy / ".gitignore").write_text("/output*\n")
        (copy / "README").write_text("1")
        self._git(copy, "init", "-q")
        self._git(copy, "add", "-A")
        self._git(copy, "commit", "-qm", "base")
        self.switch.parent.mkdir(parents=True, exist_ok=True)
        self.switch.touch()
        return copy

    def test_dev_mode_builds_the_copy_into_its_own_output(self):
        buildroot.ensure_rootfs(self.ws)
        self.marker.touch()
        copy = self._dev()
        shutil.rmtree(self.src)
        self._calls()
        dev = self.root / "output/buildroot-dev/overtos_fdpic"
        with self.assertLogs("ove", "INFO") as logs:
            self.assertEqual(buildroot.ensure_rootfs(self.ws), str(dev / "images/rootfs.cpio"))
        self.assertIn(f"from the dev copy {copy}", "\n".join(logs.output))
        self.assertEqual([c[2].split()[:3] for c in self._calls()],
                         [["-C", str(copy), f"O={dev}"]] * 2)
        self.assertEqual((dev / ".ove-build").read_text(), "dev")
        self.assertTrue(self.marker.exists())

    def test_changes_to_the_dev_copy_warn(self):
        copy = self._dev()
        buildroot.ensure_rootfs(self.ws)
        readme = copy / "README"
        for name, change, warns in (
                ("tracked edit", lambda: readme.write_text("2"), True),
                ("untracked file", lambda: (copy / "new").touch(), True),
                ("deletion", readme.unlink, True),
                ("staged change", lambda: (readme.write_text("2"),
                                           self._git(copy, "add", "README")), True),
                ("ignored file", lambda: (copy / "output-x").touch(), False)):
            with self.subTest(name):
                change()
                with (self.assertLogs if warns else self.assertNoLogs)("ove", "WARNING"):
                    buildroot.ensure_rootfs(self.ws)
                self._git(copy, "reset", "-q", "--hard")
                self._git(copy, "clean", "-qfdx")
                with self.assertNoLogs("ove", "WARNING"):
                    buildroot.ensure_rootfs(self.ws)
        self.assertEqual(len(self._calls()), 2)
        # The same status with other content, then a clean tree at another HEAD.
        for change, prepare in ((lambda: readme.write_text("3"), lambda: readme.write_text("2")),
                                (lambda: self._git(copy, "checkout", "-q", "HEAD~"),
                                 lambda: self._git(copy, "commit", "-qam", "2"))):
            prepare()
            with self.assertLogs("ove", "WARNING"):  # README is no package's
                buildroot.ensure_rootfs(self.ws, force=True)
            change()
            with self.assertLogs("ove", "WARNING"):
                buildroot.ensure_rootfs(self.ws)

    def test_the_output_path_not_the_switch_picks_the_source(self):
        out = buildroot._output(self.ws)
        copy = self._dev()
        dev = buildroot._output(self.ws)
        self.assertEqual(buildroot._setup(self.ws, out)[:2], (self.sha, str(self.src)))
        self.switch.unlink()
        self.assertEqual(buildroot._setup(self.ws, dev)[:2], ("dev", str(copy)))

    def test_reset_gives_the_pinned_image_back_and_dev_mode_has_no_key(self):
        key = self._key()
        image = buildroot.ensure_rootfs(self.ws)
        self._dev()
        buildroot.ensure_rootfs(self.ws)
        self._calls()
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit) as exit_:
            self._key()
        self.assertEqual(exit_.exception.code, 1)
        self.assertIn("run 'ove buildroot --reset' first", "\n".join(logs.output))
        self.switch.unlink()
        self.assertEqual(buildroot.ensure_rootfs(self.ws), image)
        self.assertEqual(self._key(), key)
        self.assertEqual(self._calls(), [])

    def test_dev_mode_private_output(self):
        self._ws_config("BR2_E=1")
        copy = self._dev()
        priv = self.root / "ws/build/buildroot-dev/overtos_fdpic"
        self.assertEqual(buildroot.ensure_rootfs(self.ws), str(priv / "images/rootfs.cpio"))
        self.assertEqual((priv / ".ove-build").read_text(), "dev")
        self._edit("$a BR2_C=1")
        self.assertTrue(all(c[2].startswith(f"-C {copy} O={priv} ") or
                            c[2].startswith(f"-C {copy} menuconfig V=1 O={priv} ")
                            for c in self._calls()))

    def _dev_packages(self, *names, dirs=()):
        """A recorded dev build of a copy with the given files committed;
        dirs are the package build dirs that exist."""
        copy, out = self._dev(), self.root / "output/buildroot-dev/overtos_fdpic"
        self._touch(copy, *names)
        self._git(copy, "add", "-A")
        self._git(copy, "commit", "-qm", "packages")
        self._dev_build(copy)
        for name in dirs:
            (out / "build" / f"{name}-x").mkdir(parents=True)
        return copy, out

    @staticmethod
    def _touch(copy, *names):
        for name in names:
            path = copy / name
            path.parent.mkdir(parents=True, exist_ok=True)
            with path.open("a") as f:
                f.write("#\n")

    def _dev_build(self, copy, *changes, **env):
        """Append to the changed files and build: the dirclean goals, the
        printvars VARS and the warnings."""
        self._touch(copy, *changes)
        with mock.patch.dict(os.environ, env), self.assertLogs("ove", "INFO") as logs:
            buildroot.ensure_rootfs(self.ws, force=True)
        calls = [c[2] for c in self._calls()]
        return ([w for c in calls if not c.endswith(" all")
                 for w in c.split() if w.endswith("-dirclean")],
                " ".join(c.partition("VARS=")[2] for c in calls if " printvars " in c),
                [x for x in logs.output if x.startswith("WARNING")])

    def test_dev_build_dircleans_the_changed_packages(self):
        copy, _ = self._dev_packages(
            "package/foo/foo.mk", "package/bar/bar.mk", "package/mp/mp.mk",
            "package/mp/usermod/m/x.c", "package/lua-ove-process/lua-ove-process.mk",
            "package/hx/hx.mk",
            dirs=("foo", "host_foo", "bar", "mp", "lua_ove_process", "host_hx"))
        self.assertEqual(self._dev_build(
            copy, "package/foo/foo.mk", "package/bar/0001.patch", "package/hx/hx.mk",
            "package/mp/usermod/m/x.c", "package/lua-ove-process/lua-ove-process.mk",
            FAKE_UNDEFINED="HX_DIR"),  # a host-only package
            (["bar-dirclean", "foo-dirclean", "host-foo-dirclean", "host-hx-dirclean",
              "lua-ove-process-dirclean", "mp-dirclean"],
             "BAR_DIR HOST_BAR_DIR FOO_DIR HOST_FOO_DIR HX_DIR HOST_HX_DIR "
             "LUA_OVE_PROCESS_DIR HOST_LUA_OVE_PROCESS_DIR MP_DIR HOST_MP_DIR", []))
        self.assertEqual(self._dev_build(copy), ([], "", []))
        # Committed changes count too.
        self._touch(copy, "package/foo/foo.mk", "package/bar/bar.mk")
        self._git(copy, "commit", "-qam", "edits")
        self.assertEqual(self._dev_build(copy)[0],
                         ["bar-dirclean", "foo-dirclean", "host-foo-dirclean"])

    def test_dev_build_warns_about_other_changes_in_the_copy(self):
        copy, out = self._dev_packages("package/gcc/gcc.mk", dirs=("gcc", "host_gcc"))
        for name, warns in (("package/pkg-generic.mk", True), ("Makefile", True),
                            ("toolchain/x", True), ("package/gcc/x", True),
                            ("board/x", False), ("configs/x", False), ("fs/x", False),
                            ("package/Config.in", False), ("package/Config.in.host", False),
                            ("DEVELOPERS", False), ("support/testing/x", False), ("docs/x", False),
                            ("package/new/new.mk", False)):
            with self.subTest(name):
                goals, _, warnings = self._dev_build(
                    copy, name, FAKE_UNDEFINED="GCC_DIR HOST_GCC_DIR")
                self.assertEqual(goals, [])
                self.assertEqual(warnings, [
                    "WARNING:ove:Buildroot infrastructure in the dev copy changed "
                    f"({name}); delete {out} for a clean rebuild"] if warns else [])

    def test_dev_build_compares_with_the_copy_as_last_recorded(self):
        copy, out = self._dev_packages("package/foo/foo.mk", dirs=("foo",))
        record = (out / ".ove-copy").read_text()
        with self.assertRaises(SystemExit):
            self._dev_build(copy, "package/foo/foo.mk", FAKE_DIRCLEAN_RC="2")
        self.assertEqual((out / ".ove-copy").read_text(), record)
        self._calls()
        # A failed build keeps the dirclean, so reverting it rebuilds again.
        with self.assertRaises(SystemExit):
            self._dev_build(copy, "package/foo/foo.mk", FAKE_MAKE_RC="2")
        self.assertIn("foo-dirclean", "\n".join(c[2] for c in self._calls()))
        self._git(copy, "checkout", "--", "package/foo/foo.mk")
        self.assertEqual(self._dev_build(copy)[0], ["foo-dirclean"])
        for name, change, goals in (
                ("committed unchanged", lambda: self._git(copy, "commit", "-qam", "x"), []),
                ("stashed", lambda: self._git(copy, "stash", "-q"), ["foo-dirclean"])):
            with self.subTest(name):
                self.assertEqual(self._dev_build(copy, "package/foo/foo.mk")[0],
                                 ["foo-dirclean"])
                change()
                self.assertEqual(self._dev_build(copy)[0], goals)

    def test_dev_record_without_a_comparison(self):
        buildroot.ensure_rootfs(self.ws)
        self.assertFalse((self.out / ".ove-copy").exists())
        copy, out = self._dev(), self.root / "output/buildroot-dev/overtos_fdpic"
        record, head = out / ".ove-copy", self._git(copy, "rev-parse", "HEAD")
        mk = "package/foo/foo.mk"
        self.assertEqual(self._dev_build(copy, mk), ([], "", []))
        sha = hashlib.sha256((copy / mk).read_bytes()).hexdigest()
        self.assertEqual(json.loads(record.read_text()), {"head": head, "files": {mk: sha}})
        record.write_text(json.dumps({"head": "f" * 40, "files": {}}))
        goals, _, warnings = self._dev_build(copy, mk)
        self.assertEqual(goals, [])
        self.assertIn("The dev copy's history changed", warnings[0])
        self.assertEqual(json.loads(record.read_text())["head"], head)

    def test_a_goal_or_an_editor_records_a_fresh_dev_output(self):
        copy = self._dev()
        self._touch(copy, "package/foo/foo.mk")
        self._git(copy, "add", "-A")
        self._git(copy, "commit", "-qm", "foo")
        with self.assertRaises(SystemExit):
            self._cmd("foo-rebuild")
        (self.root / "output/buildroot-dev/overtos_fdpic/build/foo-x").mkdir(parents=True)
        self.assertEqual(self._dev_build(copy, "package/foo/foo.mk")[0], ["foo-dirclean"])
        # A goal keeps an existing record.
        self._touch(copy, "package/foo/foo.mk")
        with self.assertRaises(SystemExit):
            self._cmd("foo-rebuild")
        self.assertEqual(self._dev_build(copy)[0], ["foo-dirclean"])
        self._edit("$a BR2_C=1")
        self.assertTrue((self.root / "ws/build/buildroot-dev/overtos_fdpic/.ove-copy").is_file())

    def test_modify_refuses_a_copy_that_is_not_a_clone(self):
        self._manifest()
        self._git(self.root, "init", "-q")
        self._git(self.root, "remote", "add", "origin", "x")
        copy = self.root / "output/dev/buildroot"
        copy.mkdir(parents=True)
        with self.assertLogs("ove", "ERROR"), self.assertRaises(SystemExit) as exit_:
            self._cmd(modify=True)
        self.assertEqual(exit_.exception.code, 1)
        self.assertFalse(self.switch.exists())
        copy.rmdir()

        # Regular file at output/dev/buildroot
        copy.write_text("not a dir\n")
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit) as exit_:
            self._cmd(modify=True)
        self.assertEqual(exit_.exception.code, 1)
        self.assertIn("exists and is not a git clone", "\n".join(logs.output))
        self.assertFalse(self.switch.exists())
        self.assertEqual(sorted(p.name for p in copy.parent.glob("buildroot.part*")), [])
        copy.unlink()

        # Broken symlink at output/dev/buildroot
        copy.symlink_to(self.root / "nonexistent-target")
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit) as exit_:
            self._cmd(modify=True)
        self.assertEqual(exit_.exception.code, 1)
        self.assertIn("exists and is not a git clone", "\n".join(logs.output))
        self.assertFalse(self.switch.exists())
        copy.unlink()

        # Non-directory parent at output/dev
        copy.parent.rmdir()
        copy.parent.write_text("not a dir\n")
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit) as exit_:
            self._cmd(modify=True)
        self.assertEqual(exit_.exception.code, 1)
        self.assertIn("Cannot create", "\n".join(logs.output))
        self.assertFalse(self.switch.exists())
        copy.parent.unlink()

    def test_modify_clones_the_pin_once_with_layered_branches_and_reset_keeps_it(self):
        url, work, bare = ("https://github.com/Varcain/buildroot.git",
                           self.root / "fork", self.root / "fork.git")
        self._git(self.root, "init", "-q", "-b", "lxp", str(work))
        for text in ("1", "2"):
            (work / "a").write_text(text)
            self._git(work, "add", "a")
            self._git(work, "commit", "-qm", text)
        self.sha = self._git(work, "rev-parse", "HEAD~")
        self._git(self.root, "clone", "-q", "--bare", str(work), str(bare))
        self._manifest(url=url)
        copy, kept = self.root / "output/dev/buildroot", self.root / "output/buildroot-dev/p"
        self.ws.require_config = mock.Mock(side_effect=AssertionError)
        self.assertFalse(copy.parent.exists())

        def run(src=bare, **flag):
            with mock.patch.dict(os.environ, {
                    "GIT_CONFIG_COUNT": "1", "GIT_CONFIG_KEY_0": f"url.{src}.insteadOf",
                    "GIT_CONFIG_VALUE_0": url, "GIT_ALLOW_PROTOCOL": "file"}), \
                    contextlib.redirect_stdout(io.StringIO()) as out:
                self._cmd(**flag)
            return out.getvalue()
        out = run(modify=True)
        self.assertIn("run 'ove build'", out)
        self.assertIn("Active branch: ove/global", out)
        self.assertEqual(self._git(copy, "rev-parse", "HEAD"), self.sha)
        self.assertEqual(self._git(copy, "rev-parse", "ove-base^{commit}"), self.sha)
        self.assertEqual(self._git(copy, "branch", "--show-current"), "ove/global")
        self.assertEqual(self._git(copy, "config", "remote.origin.url"), url)
        self.assertEqual(self._git(copy, "config", "remote.origin.pushurl"),
                         "git@github.com:Varcain/buildroot.git")
        self.assertTrue(self.switch.exists())
        # State file lives outside the git clone so git status stays clean
        self.assertTrue(Path(dev_tree.state_path(str(self.root), buildroot.SPEC)).is_file())
        self.assertEqual(self._git(copy, "status", "--porcelain"), "")

        self._git(copy, "checkout", "-q", "--orphan", "other")
        self._git(copy, "commit", "-qm", "no pin")
        with self.assertLogs("ove", "WARNING") as logs:
            run(modify=True)
        self.assertIn("leaving 1 committed change(s)", "\n".join(logs.output))
        self.assertEqual(self._git(copy, "branch", "--show-current"), "ove/global")
        kept.mkdir()
        reset_out = run(reset=True)
        self.assertIn(str(copy), reset_out)
        self.assertIn(str(kept.parent), reset_out)
        self.assertFalse(self.switch.exists())
        self.assertTrue(kept.is_dir())
        self.assertIn("dev mode is off", run(reset=True))
        shutil.rmtree(copy)
        with self.assertLogs("ove", "ERROR"), self.assertRaises(SystemExit):
            run(src=self.root / "missing", modify=True)
        self.assertFalse(self.switch.exists())
        self.assertEqual(sorted(p.name for p in copy.parent.glob("buildroot*")), [])

    def _manifest(self, url="https://github.com/Varcain/buildroot.git"):
        path = self.root / "manifest.yaml"
        path.write_text(
            "tools:\n"
            "  # The fork.\n"
            "  buildroot:\n"
            f'    url: "{url}"\n'
            '    branch: "lxp"\n'
            f'    version: "{self.sha}"\n'
        )
        invalidate_manifest_cache(str(self.root))
        return path

    def _make_remote_and_dev(self):
        """Create a bare Buildroot remote, write manifest, and run --modify."""
        work = self.root / "br-upstream-work"
        bare = self.root / "br-upstream.git"
        copy = self.root / "output/dev/buildroot"
        shutil.rmtree(work, ignore_errors=True)
        shutil.rmtree(bare, ignore_errors=True)
        shutil.rmtree(copy, ignore_errors=True)
        state = Path(dev_tree.state_path(str(self.root), buildroot.SPEC))
        if state.exists():
            state.unlink()
        shutil.copytree(self.src, work)
        (work / ".gitignore").write_text("/output*\n")
        (work / "README").write_text("1")
        self._git(work, "init", "-q", "-b", "lxp")
        self._git(work, "add", "-A")
        self._git(work, "commit", "-qm", "base")
        self.sha = self._git(work, "rev-parse", "HEAD")
        self._git(self.root, "clone", "-q", "--bare", str(work), str(bare))
        manifest = self._manifest(url=f"file://{bare}")
        with contextlib.redirect_stdout(io.StringIO()):
            self._cmd(modify=True)
        return work, bare, copy, manifest

    def _pinned(self, *, push=True):
        """A dev copy one commit beyond its base, optionally pushed to origin."""
        _work, _bare, copy, manifest = self._make_remote_and_dev()
        (copy / "new").write_text("1")
        self._git(copy, "add", "new")
        self._git(copy, "commit", "-qm", "add new")
        head = self._git(copy, "rev-parse", "HEAD")
        if push:
            self._git(copy, "push", "-q", "origin", "HEAD:lxp")
        return copy, manifest, head

    def test_finish_pushed_pins_the_copy_head_and_switches_dev_mode_off(self):
        copy, manifest, new = self._pinned(push=True)
        text = manifest.read_text()
        (copy / "output-x").touch()  # ignored
        shutil.rmtree(self.root / "dl")  # as after make distclean
        self.ws.require_config = mock.Mock(side_effect=AssertionError)
        with contextlib.redirect_stdout(io.StringIO()) as out:
            self._cmd(finish=True)
        self.assertEqual(manifest.read_text(), text.replace(self.sha, new))
        dest = self.root / "dl" / f"buildroot-{rev_hash(new)}"
        self.assertEqual(self._git(dest, "rev-parse", "HEAD"), new)
        self.assertEqual(self._git(dest, "rev-list", "--count", "HEAD"), "1")
        self.assertEqual(os.path.realpath(self.root / "dl/buildroot"), str(dest))
        self.assertFalse(self.switch.exists())
        self.assertIn(f"Pinned Buildroot {self.sha} -> {new}", out.getvalue())
        self.assertNotIn("Tip: to pin", out.getvalue())
        self.assertEqual(self._calls(), [])

    def test_finish_unpushed_exports_patches_and_partial_push_splits(self):
        _work, _bare, copy, manifest = self._make_remote_and_dev()
        (copy / "README").write_text("unpushed 1\n")
        self._git(copy, "add", "README")
        self._git(copy, "commit", "-qm", "br: first tweak")
        first_sha = self._git(copy, "rev-parse", "HEAD")

        with contextlib.redirect_stdout(io.StringIO()) as out:
            self._cmd(finish=True)
        self.assertEqual(load_manifest(str(self.root))["tools"]["buildroot"]["version"], self.sha)
        pdir = self.root / "config/patches/buildroot"
        patches = sorted(p.name for p in pdir.glob("*.patch"))
        self.assertEqual(len(patches), 1)
        self.assertIn("br-first-tweak", patches[0])
        self.assertIn(f"git -C {copy} push origin HEAD:lxp", out.getvalue())
        self.assertFalse(self.switch.exists())

        # Partial push: push first commit, add a second local commit
        with contextlib.redirect_stdout(io.StringIO()):
            self._cmd(modify=True)
        self._git(copy, "push", "-q", "origin", f"{first_sha}:lxp")
        (copy / "README").write_text("unpushed 2\n")
        self._git(copy, "add", "README")
        self._git(copy, "commit", "-qm", "br: second local tweak")
        with contextlib.redirect_stdout(io.StringIO()) as out2:
            self._cmd(finish=True)
        self.assertIn(f"Pinned Buildroot {self.sha} -> {first_sha}", out2.getvalue())
        self.assertEqual(load_manifest(str(self.root))["tools"]["buildroot"]["version"], first_sha)
        patches2 = sorted(p.name for p in pdir.glob("*.patch"))
        self.assertEqual(len(patches2), 1)
        self.assertIn("br-second-local-tweak", patches2[0])

    def test_finish_refusals_change_nothing(self):
        for name, change, says in (
                ("untracked file", lambda c, _: (c / "u").touch(), "(u)"),
                ("staged edit", lambda c, _: ((c / "README").write_text("2"),
                                              self._git(c, "add", "README")), "(README)"),
                ("no changes", lambda c, _: (self._git(c, "reset", "-q", "--hard", "ove-base"),
                                             self._git(c, "push", "-q", "-f", "origin", "ove-base:lxp")),
                 "Nothing to finish"),
                ("detached HEAD", lambda c, _: self._git(c, "checkout", "-q", "--detach"),
                 "HEAD is detached"),
                ("non-ove branch", lambda c, _: self._git(c, "checkout", "-q", "-b", "topic"),
                 "not an ove/* patch branch"),
                ("pin not in the copy", lambda *_: (setattr(self, "sha", "b" * 40),
                                                    self._manifest(url=f"file://{self.root / 'br-upstream.git'}")),
                 "does not have the pin"),
                ("no copy", lambda c, _: shutil.rmtree(c), "No Buildroot dev copy"),
                ("not a clone", lambda c, _: (shutil.rmtree(c), c.mkdir(),
                                              self._git(self.root, "init", "-q")),
                 "is not a git clone")):
            with self.subTest(name):
                copy, manifest, new = self._pinned(push=True)
                change(copy, manifest)
                text = manifest.read_text()
                with self.assertLogs("ove", "ERROR") as logs, \
                        self.assertRaises(SystemExit) as exit_:
                    self._cmd(finish=True)
                self.assertEqual(exit_.exception.code, 1)
                self.assertIn(says, "\n".join(logs.output))
                self.assertEqual(manifest.read_text(), text)
                self.assertFalse((self.root / "dl" / f"buildroot-{rev_hash(new)}").exists())
                self.assertTrue(self.switch.exists())

    def test_finish_keeps_the_pin_when_the_fetch_fails(self):
        _, manifest, _ = self._pinned(push=True)
        text = manifest.read_text()
        with mock.patch("ove.download.git_fetch_commit", return_value=False), \
                self.assertRaises(SystemExit) as exit_:
            self._cmd(finish=True)
        self.assertEqual(exit_.exception.code, 1)
        self.assertEqual(manifest.read_text(), text)
        self.assertFalse(os.path.lexists(self.root / "dl/buildroot"))
        self.assertTrue(self.switch.exists())

    def test_pinned_buildroot_and_lxp_patches_apply_via_worktree_and_update_cache_key(self):
        # Turn self.src and pinned LXP into git repos so shared patched worktrees can attach
        self._git(self.src, "init", "-q", "-b", "lxp")
        self._git(self.src, "add", "-A")
        self._git(self.src, "commit", "-qm", "base br")
        lxp_root = self.lxp_uapi.parents[1]
        (self.lxp_uapi / "lxp.h").write_text("#define LXP_VER 1\n")
        self._git(lxp_root, "init", "-q", "-b", "main")
        self._git(lxp_root, "add", "-A")
        self._git(lxp_root, "commit", "-qm", "base lxp")

        # Without patches: direct dl/ path and original sha
        base_key = self._key()
        sha0, src0, _, _, _ = buildroot._setup(self.ws, str(self.out))
        self.assertEqual((sha0, src0), (self.sha, str(self.src)))

        # Create a global Buildroot patch modifying configs/overtos_fdpic_defconfig
        (self.src / "configs/overtos_fdpic_defconfig").write_text("BR2_A=y\nBR2_B=y\nBR2_PATCHED=y\n")
        br_diff = self._git(self.src, "diff")
        self._git(self.src, "checkout", "-q", "--", "configs/overtos_fdpic_defconfig")
        br_pdir = self.root / "config/patches/buildroot"
        br_pdir.mkdir(parents=True)
        (br_pdir / "0001-patched-defconfig.patch").write_text(br_diff + "\n")

        sha1, src1, _, _, _ = buildroot._setup(self.ws, str(self.out))
        self.assertIn(".ove-worktrees", src1)
        self.assertTrue(sha1.startswith(f"{self.sha}-"))
        self.assertIn("BR2_PATCHED=y", (Path(src1) / "configs/overtos_fdpic_defconfig").read_text())
        key1 = self._key()
        self.assertNotEqual(key1, base_key)
        self.assertIn(sha1, key1)

        # Create a global LXP patch modifying include/uapi/lxp.h -> Buildroot picks up patched UAPI
        (self.lxp_uapi / "lxp.h").write_text("#define LXP_VER 2\n")
        lxp_diff = self._git(lxp_root, "diff")
        self._git(lxp_root, "checkout", "-q", "--", "include/uapi/lxp.h")
        lxp_pdir = self.root / "config/patches/lxp"
        lxp_pdir.mkdir(parents=True)
        (lxp_pdir / "0001-uapi.patch").write_text(lxp_diff + "\n")

        _, _, _, args2, _ = buildroot._setup(self.ws, str(self.out))
        uapi_arg = next(a for a in args2 if a.startswith("OVERTOS_LVBENCH_LXP_UAPI="))
        uapi_path = Path(uapi_arg.split("=", 1)[1])
        self.assertIn(".ove-worktrees", str(uapi_path))
        self.assertEqual((uapi_path / "lxp.h").read_text(), "#define LXP_VER 2\n")
        self.assertNotEqual(self._key(), key1)

    def test_buildroot_dev_branch_auto_switch_and_guards(self):
        work, bare, copy, _ = self._make_remote_and_dev()
        # Add a board-specific Buildroot patch for 'stm32' on a distinct file
        (work / "configs/overtos_fdpic_defconfig").write_text("BR2_A=y\nBR2_B=y\nBR2_STM32=y\n")
        b_diff = self._git(work, "diff")
        self._git(work, "checkout", "-q", "--", "configs/overtos_fdpic_defconfig")
        stm_dir = self.root / "boards/stm32"
        (stm_dir / "patches/buildroot").mkdir(parents=True)
        (stm_dir / "patches/buildroot/0001-stm32.patch").write_text(b_diff + "\n")

        stm_ws = SimpleNamespace(**{**vars(self.ws), "board_name": "stm32",
                                    "board_dir": str(stm_dir)})
        self.assertEqual(self._git(copy, "branch", "--show-current"), "ove/global")

        # Dirty cross-branch switch fails fast
        (copy / "README").write_text("dirty\n")
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            buildroot.ensure_dev_branch(stm_ws)
        self.assertIn("README", "\n".join(logs.output))

        # Commit on ove/global, switch to stm32 -> warns leaving commit and creates ove/board/stm32
        self._git(copy, "add", "README")
        self._git(copy, "commit", "-qm", "wip: br global")
        with self.assertLogs("ove", "WARNING") as logs:
            buildroot.ensure_dev_branch(stm_ws)
        self.assertIn("leaving 1 committed change(s)", "\n".join(logs.output))
        self.assertEqual(self._git(copy, "branch", "--show-current"), "ove/board/stm32")

        # Detached HEAD and custom branch are left alone
        self._git(copy, "checkout", "-q", "--detach", "HEAD")
        buildroot.ensure_dev_branch(self.ws)
        self.assertIsNone(dev_tree._current_branch(str(copy)))
        self._git(copy, "checkout", "-q", "-b", "custom-br")
        buildroot.ensure_dev_branch(self.ws)
        self.assertEqual(self._git(copy, "branch", "--show-current"), "custom-br")

    def test_download_buildroot_and_doctor_check_dev_and_pinned_states(self):
        self._manifest()
        manifest = load_manifest(str(self.root))
        self.switch.parent.mkdir(parents=True, exist_ok=True)
        self.switch.touch()

        # download_buildroot in dev mode: missing copy -> False; present copy -> True
        with mock.patch.object(download, "git_fetch_commit") as fetch, \
                self.assertLogs("ove", "ERROR"):
            self.assertFalse(download.download_buildroot(
                manifest, str(self.root / "dl"), ove_dir=str(self.root)))
        fetch.assert_not_called()

        copy = Path(buildroot.dev_copy(str(self.root)))
        copy.mkdir(parents=True)
        with mock.patch.object(download, "git_fetch_commit") as fetch, \
                self.assertLogs("ove", "INFO") as logs:
            self.assertTrue(download.download_buildroot(
                manifest, str(self.root / "dl"), ove_dir=str(self.root)))
        fetch.assert_not_called()
        self.assertIn("Buildroot (dev mode)", "\n".join(logs.output))

        # doctor dl:buildroot checks
        def check_br():
            with mock.patch.object(doctor, "find_ove_dir", return_value=str(self.root)), \
                    mock.patch.object(doctor, "load_manifest", return_value=manifest), \
                    mock.patch.object(doctor, "_check_binary", return_value={"name": "b", "status": "OK"}), \
                    mock.patch.object(doctor, "_check_downloaded_binary", return_value={"name": "d", "status": "OK"}), \
                    mock.patch.object(doctor, "_check_venv_python", return_value={"name": "v", "status": "OK"}), \
                    mock.patch.object(doctor, "_check_workspace", return_value={"name": "w", "status": "OK"}), \
                    mock.patch.object(doctor, "qemu_dir", return_value=None):
                results = doctor._checks()
            return next(r for r in results if r["name"] == "dl:buildroot")

        # Dev mode present -> OK (dev mode)
        res = check_br()
        self.assertEqual(res["status"], "OK")
        self.assertEqual(res["version"], "dev mode")

        # Dev mode missing -> WARN
        shutil.rmtree(copy)
        res = check_br()
        self.assertEqual(res["status"], "WARN")
        self.assertIn("output/dev/buildroot/", res["detail"])

        # Pinned present -> OK; pinned missing -> WARN
        self.switch.unlink()
        self.assertEqual(check_br()["status"], "OK")
        shutil.rmtree(self.src)
        self.assertEqual(check_br()["status"], "WARN")

    def test_profile_includes_board_and_app_buildroot_patches(self):
        # Baseline without defconfig lines or patches
        self.assertEqual(buildroot.profile(self.ws), "overtos_fdpic")

        # Board Buildroot patch alone isolates profile in both pinned and dev modes
        board_pdir = self.root / "brd/patches/buildroot"
        board_pdir.mkdir(parents=True)
        (board_pdir / "0001-board.patch").write_text("diff\n")
        self.assertEqual(buildroot.profile(self.ws), "overtos_fdpic-brd")
        self.switch.parent.mkdir(parents=True, exist_ok=True)
        self.switch.touch()
        self.assertEqual(buildroot.profile(self.ws), "overtos_fdpic-brd")
        self.switch.unlink()

        # App Buildroot patch adds -app (alone or with board patch)
        app_pdir = self.root / "app/patches/buildroot"
        app_pdir.mkdir(parents=True)
        (app_pdir / "0001-app.patch").write_text("diff\n")
        self.assertEqual(buildroot.profile(self.ws), "overtos_fdpic-brd-app")
        shutil.rmtree(board_pdir)
        self.assertEqual(buildroot.profile(self.ws), "overtos_fdpic-app")
        shutil.rmtree(app_pdir)

        # Board/app LXP patches touching include/uapi/ also isolate profile;
        # non-uapi LXP patches do not.
        lxp_board_pdir = self.root / "brd/patches/lxp"
        lxp_board_pdir.mkdir(parents=True)
        (lxp_board_pdir / "0001-non-uapi.patch").write_text(
            "diff --git a/src/core.c b/src/core.c\n--- a/src/core.c\n+++ b/src/core.c\n")
        self.assertEqual(buildroot.profile(self.ws), "overtos_fdpic")
        (lxp_board_pdir / "0002-uapi.patch").write_text(
            "diff --git a/include/uapi/lxp.h b/include/uapi/lxp.h\n"
            "--- a/include/uapi/lxp.h\n+++ b/include/uapi/lxp.h\n")
        self.assertEqual(buildroot.profile(self.ws), "overtos_fdpic-brd")
        lxp_app_pdir = self.root / "app/patches/lxp"
        lxp_app_pdir.mkdir(parents=True)
        (lxp_app_pdir / "0001-app-uapi.patch").write_text(
            "diff --git a/include/uapi/app.h b/include/uapi/app.h\n"
            "--- a/include/uapi/app.h\n+++ b/include/uapi/app.h\n")
        self.assertEqual(buildroot.profile(self.ws), "overtos_fdpic-brd-app")

    def test_cache_key_and_ensure_lxp_subprocess_stdout_clean_and_no_build_dir(self):
        # Turn Buildroot + LXP into real git checkouts with fresh patches on an unbuilt ws
        self._git(self.src, "init", "-q", "-b", "lxp")
        self._git(self.src, "add", "-A")
        self._git(self.src, "commit", "-qm", "base br")
        lxp_root = self.lxp_uapi.parents[1]
        (self.lxp_uapi / "lxp.h").write_text("#define LXP_VER 1\n")
        self._git(lxp_root, "init", "-q", "-b", "main")
        self._git(lxp_root, "add", "-A")
        self._git(lxp_root, "commit", "-qm", "base lxp")

        # Create real Buildroot and LXP patches
        (self.src / "configs/overtos_fdpic_defconfig").write_text("BR2_A=y\nBR2_B=y\nBR2_P=y\n")
        br_diff = self._git(self.src, "diff")
        self._git(self.src, "checkout", "-q", "--", "configs/overtos_fdpic_defconfig")
        (self.root / "config/patches/buildroot").mkdir(parents=True)
        (self.root / "config/patches/buildroot/0001-p.patch").write_text(br_diff + "\n")

        (self.lxp_uapi / "lxp.h").write_text("#define LXP_VER 9\n")
        lxp_diff = self._git(lxp_root, "diff")
        self._git(lxp_root, "checkout", "-q", "--", "include/uapi/lxp.h")
        (self.root / "config/patches/lxp").mkdir(parents=True)
        (self.root / "config/patches/lxp/0001-uapi.patch").write_text(lxp_diff + "\n")

        # Write a real manifest.yaml + minimal workspace .config so subprocess `ove` runs cleanly
        (self.root / "manifest.yaml").write_text(
            "tools:\n"
            "  buildroot:\n"
            '    url: "https://example.invalid/br.git"\n'
            '    branch: "lxp"\n'
            f'    version: "{self.sha}"\n'
            "libraries:\n"
            "  lvgl:\n"
            f'    version: "{self.lvgl_tag}"\n'
            '    url: "https://example.invalid/lvgl.git"\n'
            "  lxp:\n"
            '    url: "https://example.invalid/lxp.git"\n'
            '    branch: "main"\n'
            f'    version: "{self.lxp_sha}"\n'
        )
        (self.root / "Config.in").touch()
        ws_dir = self.root / "unbuilt-ws"
        ws_dir.mkdir()
        (ws_dir / ".config").write_text(
            'CONFIG_OVE_LINUX=y\nCONFIG_OVE_BOARD_NAME="brd"\nCONFIG_OVE_APP_NAME="app"\n'
        )
        env = {
            **os.environ,
            "PYTHONPATH": str(ROOT / "config/ove-cli"),
            "OVE_WORKSPACE_DIR": str(ws_dir),
        }
        import sys as _sys
        res = subprocess.run(
            [_sys.executable, "-m", "ove.cli", "buildroot", "--cache-key"],
            cwd=str(self.root), env=env, capture_output=True, text=True, check=True,
        )
        # Stdout must contain ONLY the single cache-key line (no git worktree noise)
        lines = res.stdout.splitlines()
        self.assertEqual(len(lines), 1, f"Unexpected stdout: {res.stdout!r}")
        self.assertRegex(lines[0], rf"^overtos_fdpic-{self.sha}-[0-9a-f]{{16}}-[0-9a-f]{{64}}$")
        # --cache-key must NOT create ws_dir/build or .ove-source-trees
        self.assertFalse((ws_dir / "build").exists())

        # Also test ensure_lxp on a fresh uncached worktree in a subprocess -> clean stdout
        shutil.rmtree(self.root / "dl/.ove-worktrees", ignore_errors=True)
        res2 = subprocess.run(
            [_sys.executable, "-c",
             f"from ove import lxp; print(lxp.ensure_lxp({str(self.root)!r}))"],
            cwd=str(self.root), env=env, capture_output=True, text=True, check=True,
        )
        lxp_lines = res2.stdout.splitlines()
        self.assertEqual(len(lxp_lines), 1, f"Unexpected stdout: {res2.stdout!r}")
        self.assertIn(".ove-worktrees", lxp_lines[0])
        self.assertNotIn("HEAD is now at", res2.stdout)

    def test_download_dry_run_annotates_dev_mode_components(self):
        ws = SimpleNamespace(
            ove_dir=str(self.root), ws_dl_dir=str(self.root / "dl"),
            config={"CONFIG_OVE_RTOS_ZEPHYR": True, "CONFIG_OVE_LINUX": True},
            require_config=lambda: None,
        )
        for sw_name in ("zephyr-dev", "lxp-dev", "buildroot-dev"):
            sw = self.root / "output" / sw_name / ".ove-dev"
            sw.parent.mkdir(parents=True, exist_ok=True)
            sw.touch()
        with mock.patch.object(download, "Workspace", lambda: ws), \
                contextlib.redirect_stdout(io.StringIO()) as out:
            download.cmd_download(SimpleNamespace(dry_run=True, quiet=False))
        text = out.getvalue()
        self.assertIn("zephyr-workspace (dev mode)", text)
        self.assertIn("lxp (dev mode)", text)
        self.assertIn("buildroot (dev mode)", text)

    def test_missing_source_says_run_download(self):
        shutil.rmtree(self.src)
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            buildroot.ensure_rootfs(self.ws)
        self.assertIn("ove download", "\n".join(logs.output))
        self.assertEqual(self._calls(), [])

    def test_lxp_dev_mode_uses_dev_uapi_and_refuses_cache_key(self):
        lxp_switch = self.root / "output/lxp-dev/.ove-dev"
        lxp_switch.parent.mkdir(parents=True, exist_ok=True)
        lxp_switch.touch()
        with self.assertLogs("ove", "ERROR") as logs, \
                self.assertRaises(SystemExit) as exit_:
            self._key()
        self.assertEqual(exit_.exception.code, 1)
        self.assertIn("run 'ove lxp --reset' first", "\n".join(logs.output))
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            buildroot.ensure_rootfs(self.ws)
        self.assertIn("ove lxp --modify", "\n".join(logs.output))
        dev_uapi = self.root / "output/dev/lxp/include/uapi"
        dev_uapi.mkdir(parents=True)
        buildroot.ensure_rootfs(self.ws)
        self.assertIn(f"OVERTOS_LVBENCH_LXP_UAPI={dev_uapi}", self._calls()[0][2])


class FindOveDirTest(unittest.TestCase):
    def test_a_buildroot_tree_inside_the_repo_is_not_its_root(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name).resolve()
        nested = root / "output/dev/buildroot/package/x"
        nested.mkdir(parents=True)
        for path in (root / "Config.in", root / "manifest.yaml",
                     root / "output/dev/buildroot/Config.in", nested / "Config.in"):
            path.touch()
        self.addCleanup(os.chdir, os.getcwd())
        os.chdir(nested)
        self.assertEqual(find_ove_dir(), str(root))


@unittest.skipUnless(shutil.which("make"), "make is not available")
class MakeBuildrootTest(unittest.TestCase):
    def test_make_targets_reach_ove_buildroot(self):
        with tempfile.TemporaryDirectory() as tmp:
            venv, app = Path(tmp), Path(tmp) / "app"
            app.mkdir()
            (app / "Makefile").write_text(
                f"APP_DIR := {app}\nOVE_DIR := {ROOT}\n"
                "include $(OVE_DIR)/config/make/ove_app.mk\n")
            (venv / "bin").mkdir()
            ove = venv / "bin/ove"
            ove.write_text(f'#!/bin/sh\nprintf "%s\\n" "$@" > {venv}/argv\n')
            ove.chmod(0o755)
            (venv / ".stamp").touch()
            env = {k: v for k, v in os.environ.items()
                   if k not in ("MAKEFLAGS", "MFLAGS", "MAKELEVEL")}
            for (goal, extra, argv), cwd in itertools.product((
                    ("buildroot", [], ["buildroot"]),
                    ("buildroot", ["V=1"], ["buildroot"]),
                    ("buildroot-x_defconfig", [], ["buildroot", "x_defconfig"]),
                    ("buildroot-busybox-menuconfig", [],
                     ["buildroot", "busybox-menuconfig"]),
                    ("buildroot-printvars", ["VARS=A B"], ["buildroot", "printvars"]),
                    ("buildroot-.checkpackageignore", [],
                     ["buildroot", ".checkpackageignore"])), (ROOT, app)):
                with self.subTest(goal=goal, extra=extra, cwd=cwd):
                    subprocess.run(["make", "-s", f"VENV_DIR={venv}", goal, *extra],
                                   cwd=cwd, env=env, check=True, timeout=30,
                                   capture_output=True)
                    got = [w for w in (venv / "argv").read_text().splitlines()
                           if not w.startswith("VENV_DIR=")]
                    self.assertEqual(got, argv + extra)


if __name__ == "__main__":
    unittest.main()

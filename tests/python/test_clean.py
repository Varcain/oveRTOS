# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Regression tests for ove clean --all and --dist preserving output/dev/."""

import contextlib
import io
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

from ove import buildroot, completion, dev_tree, download, lxp, nuttx, zephyr
from ove.cli import _cmd_clean
from ove.manifest import invalidate_manifest_cache
from ove.utils import rev_hash
from ove.workspace import WORKSPACE_DIR_ENV

ROOT = Path(__file__).resolve().parents[2]


def _setup_tree(root, *, with_dev=True):
    output = root / "output"
    ws_dir = output / "qemu" / "freertos" / "example_c"
    ws_dir.mkdir(parents=True)
    ws_cfg = ws_dir / ".config"
    ws_cfg.write_text("CONFIG_OVE_BOARD_QEMU=y\n", encoding="utf-8")
    (output / "toolchains" / "arm").mkdir(parents=True)
    (output / "buildroot-dev").mkdir(parents=True)
    (output / "buildroot-dev" / ".ove-dev").touch()
    (output / "lxp-dev").mkdir(parents=True)
    (output / "lxp-dev" / ".ove-dev").touch()
    (output / "zephyr-dev").mkdir(parents=True)
    (output / "zephyr-dev" / ".ove-dev").touch()
    (output / "nuttx-dev").mkdir(parents=True)
    (output / "nuttx-dev" / ".ove-dev").touch()
    (output / "nuttx-apps-dev").mkdir(parents=True)
    (output / "nuttx-apps-dev" / ".ove-dev").touch()
    (output / "stray.lock").write_text("", encoding="utf-8")
    (output / ".hidden").write_text("dot\n", encoding="utf-8")
    (output / "current").symlink_to(ws_dir)
    (output / "broken-link").symlink_to(root / "does-not-exist")

    (root / "dl" / "cache").mkdir(parents=True)
    (root / ".venv" / "bin").mkdir(parents=True)
    (root / ".config").symlink_to(ws_cfg)
    (root / ".config.old").write_text("old\n", encoding="utf-8")

    if with_dev:
        br = output / "dev" / "buildroot"
        lxp = output / "dev" / "lxp"
        zep = output / "dev" / "zephyr"
        ntx = output / "dev" / "nuttx"
        ntx_apps = output / "dev" / "nuttx-apps"
        for d, label in (
            (br, "br-dev\n"),
            (lxp, "lxp-dev\n"),
            (zep, "zephyr-dev\n"),
            (ntx, "nuttx-dev\n"),
            (ntx_apps, "nuttx-apps-dev\n"),
        ):
            d.mkdir(parents=True)
            (d / "README").write_text(label, encoding="utf-8")
        for state_name in (
            ".buildroot-state.json",
            ".lxp-state.json",
            ".zephyr-state.json",
            ".nuttx-state.json",
            ".nuttx-apps-state.json",
        ):
            (output / "dev" / state_name).write_text('{"base_commit": "abc"}\n', encoding="utf-8")


class CleanPreservesOutputDevTest(unittest.TestCase):
    def _run_clean(self, root, **flags):
        args = SimpleNamespace(
            dist=flags.get("dist", False),
            all=flags.get("all", False),
            sources=flags.get("sources", False),
        )
        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop(WORKSPACE_DIR_ENV, None)
            with mock.patch("ove.workspace.find_ove_dir", return_value=str(root)), \
                    self.assertLogs("ove", "INFO"):
                _cmd_clean(args)

    def test_clean_all_preserves_output_dev_and_clears_other_outputs(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            _setup_tree(root, with_dev=True)

            self._run_clean(root, all=True)

            self.assertEqual(sorted(os.listdir(root / "output")), ["dev"])
            self.assertEqual(
                (root / "output/dev/buildroot/README").read_text(encoding="utf-8"),
                "br-dev\n",
            )
            self.assertEqual(
                (root / "output/dev/lxp/README").read_text(encoding="utf-8"),
                "lxp-dev\n",
            )
            self.assertEqual(
                (root / "output/dev/zephyr/README").read_text(encoding="utf-8"),
                "zephyr-dev\n",
            )
            self.assertEqual(
                (root / "output/dev/nuttx/README").read_text(encoding="utf-8"),
                "nuttx-dev\n",
            )
            self.assertEqual(
                (root / "output/dev/nuttx-apps/README").read_text(encoding="utf-8"),
                "nuttx-apps-dev\n",
            )
            for state_name in (
                ".buildroot-state.json",
                ".lxp-state.json",
                ".zephyr-state.json",
                ".nuttx-state.json",
                ".nuttx-apps-state.json",
            ):
                self.assertTrue((root / "output/dev" / state_name).is_file())
            self.assertFalse((root / "output/zephyr-dev").exists())
            self.assertFalse((root / "output/nuttx-dev").exists())
            self.assertFalse((root / "output/nuttx-apps-dev").exists())
            self.assertFalse(os.path.lexists(root / ".config"))
            self.assertTrue((root / "dl/cache").is_dir())
            self.assertTrue((root / ".venv/bin").is_dir())

    def test_clean_all_removes_output_dir_when_no_dev(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            _setup_tree(root, with_dev=False)

            self._run_clean(root, all=True)

            self.assertFalse((root / "output").exists())
            self.assertFalse(os.path.lexists(root / ".config"))

    def test_clean_dist_preserves_output_dev_and_unlinks_symlinked_config(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            _setup_tree(root, with_dev=True)

            self._run_clean(root, dist=True)

            self.assertEqual(sorted(os.listdir(root / "output")), ["dev"])
            self.assertEqual(
                (root / "output/dev/buildroot/README").read_text(encoding="utf-8"),
                "br-dev\n",
            )
            self.assertEqual(
                (root / "output/dev/lxp/README").read_text(encoding="utf-8"),
                "lxp-dev\n",
            )
            self.assertEqual(
                (root / "output/dev/zephyr/README").read_text(encoding="utf-8"),
                "zephyr-dev\n",
            )
            self.assertEqual(
                (root / "output/dev/nuttx/README").read_text(encoding="utf-8"),
                "nuttx-dev\n",
            )
            self.assertEqual(
                (root / "output/dev/nuttx-apps/README").read_text(encoding="utf-8"),
                "nuttx-apps-dev\n",
            )
            for state_name in (
                ".buildroot-state.json",
                ".lxp-state.json",
                ".zephyr-state.json",
                ".nuttx-state.json",
                ".nuttx-apps-state.json",
            ):
                self.assertTrue((root / "output/dev" / state_name).is_file())
            self.assertFalse((root / "output/zephyr-dev").exists())
            self.assertFalse((root / "output/nuttx-dev").exists())
            self.assertFalse((root / "output/nuttx-apps-dev").exists())
            self.assertFalse((root / "dl").exists())
            self.assertFalse((root / ".venv").exists())
            self.assertFalse(os.path.lexists(root / ".config"))
            self.assertFalse(os.path.lexists(root / ".config.old"))

    def test_clean_dist_removes_output_dir_when_no_dev(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            _setup_tree(root, with_dev=False)

            self._run_clean(root, dist=True)

            self.assertFalse((root / "output").exists())
            self.assertFalse((root / "dl").exists())
            self.assertFalse((root / ".venv").exists())
            self.assertFalse(os.path.lexists(root / ".config"))
            self.assertFalse(os.path.lexists(root / ".config.old"))


@unittest.skipUnless(shutil.which("make"), "make is not available")
class MakefileCleanFallbackTest(unittest.TestCase):
    def _run_make(self, cwd, target):
        subprocess.run(
            ["make", "-f", str(ROOT / "Makefile"), "OVE=false", target],
            cwd=str(cwd),
            check=True,
            capture_output=True,
            text=True,
        )

    def test_fallback_clean_all_and_distclean_preserve_dev_and_handle_absent_output(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            # Idempotent when output/ does not exist
            self._run_make(root, "clean-all")
            self._run_make(root, "distclean")

            # clean-all preserves output/dev/ and removes subdirs, dotfiles, symlinks
            _setup_tree(root, with_dev=True)
            self._run_make(root, "clean-all")
            self.assertEqual(sorted(os.listdir(root / "output")), ["dev"])
            self.assertEqual(
                (root / "output/dev/buildroot/README").read_text(encoding="utf-8"),
                "br-dev\n",
            )
            self.assertFalse(os.path.lexists(root / ".config"))
            self.assertTrue((root / "dl/cache").is_dir())
            self.assertTrue((root / ".venv/bin").is_dir())

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            # distclean preserves output/dev/ and removes dl/, .venv/, .config*
            _setup_tree(root, with_dev=True)
            self._run_make(root, "distclean")
            self.assertEqual(sorted(os.listdir(root / "output")), ["dev"])
            self.assertEqual(
                (root / "output/dev/lxp/README").read_text(encoding="utf-8"),
                "lxp-dev\n",
            )
            self.assertEqual(
                (root / "output/dev/zephyr/README").read_text(encoding="utf-8"),
                "zephyr-dev\n",
            )
            self.assertEqual(
                (root / "output/dev/nuttx/README").read_text(encoding="utf-8"),
                "nuttx-dev\n",
            )
            self.assertEqual(
                (root / "output/dev/nuttx-apps/README").read_text(encoding="utf-8"),
                "nuttx-apps-dev\n",
            )
            for state_name in (
                ".buildroot-state.json",
                ".lxp-state.json",
                ".zephyr-state.json",
                ".nuttx-state.json",
                ".nuttx-apps-state.json",
            ):
                self.assertTrue((root / "output/dev" / state_name).is_file())
            self.assertFalse((root / "output/zephyr-dev").exists())
            self.assertFalse((root / "output/nuttx-dev").exists())
            self.assertFalse((root / "output/nuttx-apps-dev").exists())
            self.assertFalse((root / "dl").exists())
            self.assertFalse((root / ".venv").exists())
            self.assertFalse(os.path.lexists(root / ".config"))
            self.assertFalse(os.path.lexists(root / ".config.old"))

    def test_fallback_removes_output_dir_when_no_dev(self):
        for target in ("clean-all", "distclean"):
            with self.subTest(target), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp).resolve()
                _setup_tree(root, with_dev=False)
                self._run_make(root, target)
                self.assertFalse((root / "output").exists())
                self.assertFalse(os.path.lexists(root / ".config"))

    def test_fallback_traverses_symlinked_output_without_following_inner_links(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            real_out = root / "real-output"
            ext_target = root / "external-keep"
            ext_target.mkdir()
            (ext_target / "precious").write_text("keep\n", encoding="utf-8")

            (real_out / "dev" / "lxp").mkdir(parents=True)
            (real_out / "dev" / "lxp" / "README").write_text("lxp\n", encoding="utf-8")
            (real_out / "ws").mkdir(parents=True)
            (real_out / ".dot").write_text("x\n", encoding="utf-8")
            (real_out / "ext-link").symlink_to(ext_target)
            (root / "output").symlink_to(real_out)

            self._run_make(root, "clean-all")

            self.assertEqual(sorted(os.listdir(real_out)), ["dev"])
            self.assertEqual(
                (real_out / "dev/lxp/README").read_text(encoding="utf-8"),
                "lxp\n",
            )
            self.assertTrue((ext_target / "precious").is_file())


class CleanSourcesAndCompletionTest(unittest.TestCase):
    def test_all_dev_specs_registry_is_complete_and_unique(self):
        specs = dev_tree.all_dev_specs()
        self.assertEqual(
            specs,
            (zephyr.SPEC, nuttx.KERNEL_SPEC, nuttx.APPS_SPEC, lxp.SPEC, buildroot.SPEC),
        )
        names = [spec.name for spec in specs]
        prefixes = [spec.dl_prefix for spec in specs]
        self.assertEqual(len(names), len(set(names)))
        self.assertEqual(len(prefixes), len(set(prefixes)))

    def test_discard_old_dev_trees_covers_every_spec(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            dl_dir = root / "dl"
            dl_dir.mkdir()
            pins = {
                zephyr.SPEC: "v4.4.0",
                nuttx.KERNEL_SPEC: "nuttx-12.12.0",
                nuttx.APPS_SPEC: "nuttx-12.12.0",
                lxp.SPEC: "a" * 40,
                buildroot.SPEC: "b" * 40,
            }
            (root / "manifest.yaml").write_text(
                "rtos:\n"
                "  zephyr:\n"
                f'    version: "{pins[zephyr.SPEC]}"\n'
                "  nuttx:\n"
                "    kernel:\n"
                f'      version: "{pins[nuttx.KERNEL_SPEC]}"\n'
                "    apps:\n"
                f'      version: "{pins[nuttx.APPS_SPEC]}"\n'
                "libraries:\n"
                "  lxp:\n"
                f'    version: "{pins[lxp.SPEC]}"\n'
                "tools:\n"
                "  buildroot:\n"
                f'    version: "{pins[buildroot.SPEC]}"\n',
                encoding="utf-8",
            )
            invalidate_manifest_cache(str(root))
            self.addCleanup(invalidate_manifest_cache, str(root))

            for spec, pin in pins.items():
                keep = dl_dir / f"{spec.dl_prefix}-{rev_hash(pin)}"
                stale = dl_dir / f"{spec.dl_prefix}-deadbeef"
                keep.mkdir()
                stale.mkdir()
                self.assertEqual(
                    download.discard_old_dev_trees(str(root), str(dl_dir), spec), 1
                )
                self.assertTrue(keep.is_dir())
                self.assertFalse(stale.exists())

    def test_completion_includes_clean_sources_for_all_shells(self):
        for shell, token in (
            ("bash", "--sources"),
            ("zsh", "'--sources'"),
            ("fish", "-l sources"),
        ):
            with self.subTest(shell):
                with contextlib.redirect_stdout(io.StringIO()) as out:
                    completion._emit(shell)
                text = out.getvalue()
                self.assertIn(token, text)


if __name__ == "__main__":
    unittest.main()

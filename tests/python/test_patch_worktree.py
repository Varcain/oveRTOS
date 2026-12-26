# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Regression tests for content-addressed RTOS patch worktrees."""

import os
import subprocess
import tempfile
import unittest

from ove.patch_tree import (
    _prepare_patched_git_tree,
    _record_source_tree,
    check_source_trees_unchanged,
    discard_all_patch_worktrees,
    discard_unreferenced_source_trees,
    patch_files,
    prepare_shared_patched_tree,
    shared_patched_tree,
)


def _run(*args, cwd):
    subprocess.run(args, cwd=cwd, check=True, capture_output=True, text=True)


class _GitSourceCase(unittest.TestCase):
    """A one-commit Git source and a patch directory."""

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = self.temp.name
        self.source = os.path.join(self.root, "source")
        self.worktree = os.path.join(self.root, "worktree")
        self.patches = os.path.join(self.root, "patches")
        os.makedirs(self.source)
        os.makedirs(self.patches)

        _run("git", "init", "-q", cwd=self.source)
        _run("git", "config", "user.name", "ove test", cwd=self.source)
        _run("git", "config", "user.email", "ove@example.invalid",
             cwd=self.source)
        self._write(os.path.join(self.source, "a.txt"), "alpha\n")
        self._write(os.path.join(self.source, "b.txt"), "base\n")
        _run("git", "add", "a.txt", "b.txt", cwd=self.source)
        _run("git", "commit", "-qm", "base", cwd=self.source)

    def tearDown(self):
        self.temp.cleanup()

    @staticmethod
    def _write(path, value):
        with open(path, "w") as f:
            f.write(value)

    def _patch_a(self, value):
        self._write(
            os.path.join(self.patches, "0001-value.patch"),
            "diff --git a/a.txt b/a.txt\n"
            "index 4a58007..0000000 100644\n"
            "--- a/a.txt\n"
            "+++ b/a.txt\n"
            "@@ -1 +1 @@\n"
            "-alpha\n"
            f"+{value}\n")


class PatchWorktreeTest(_GitSourceCase):
    def _prepare(self, layers=None):
        if layers is None:
            layers = [("test patch", self.patches)]
        return _prepare_patched_git_tree(
            self.source, self.worktree, layers)

    def _read_worktree(self, name):
        with open(os.path.join(self.worktree, name)) as f:
            return f.read()

    def test_modified_and_deleted_patch_refresh_from_base(self):
        self._patch_a("bravo")
        self._prepare()
        self.assertEqual(self._read_worktree("a.txt"), "bravo\n")

        # A content edit under the same filename must not hit the old stamp.
        self._patch_a("charlie")
        self._prepare()
        self.assertEqual(self._read_worktree("a.txt"), "charlie\n")

        # Removing the patch must restore the pristine source revision.
        os.unlink(os.path.join(self.patches, "0001-value.patch"))
        self._prepare()
        self.assertEqual(self._read_worktree("a.txt"), "alpha\n")
        self.assertEqual(
            subprocess.run(
                ["git", "status", "--short"], cwd=self.source,
                check=True, capture_output=True, text=True).stdout,
            "")

    def test_failing_git_apply_with_no_log_file_logs_diagnostics_and_success_is_silent(self):
        import contextlib
        import io

        # Valid patch with log_file=None produces zero stdout
        self._patch_a("bravo")
        with contextlib.redirect_stdout(io.StringIO()) as out:
            self._prepare()
        self.assertEqual(out.getvalue(), "")

        # Bad patch with log_file=None surfaces actual git apply stderr in ERROR logs
        self._write(
            os.path.join(self.patches, "0002-bad.patch"),
            "diff --git a/a.txt b/a.txt\n"
            "--- a/a.txt\n"
            "+++ b/a.txt\n"
            "@@ -1 +1 @@\n"
            "-wrong-context\n"
            "+broken\n")
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            self._prepare()
        combined = "\n".join(logs.output)
        self.assertIn("git apply", combined)
        self.assertIn("patch does not apply", combined)

    def test_damaged_patch_owned_path_is_rebuilt(self):
        self._patch_a("bravo")
        self._prepare()
        self._write(os.path.join(self.worktree, "a.txt"), "damaged\n")

        self._prepare()
        self.assertEqual(self._read_worktree("a.txt"), "bravo\n")

    def test_dangling_patch_symlink_fails_loudly(self):
        os.symlink(
            os.path.join(self.root, "missing.patch"),
            os.path.join(self.patches, "0001-dangling.patch"),
        )
        with self.assertRaises(FileNotFoundError):
            self._prepare()
        with self.assertRaises(FileNotFoundError):
            prepare_shared_patched_tree(
                self.source, [("test patch", self.patches)])

    def test_patch_symlink_to_directory_fails_loudly(self):
        os.symlink(self.source, os.path.join(self.patches, "directory.patch"))
        with self.subTest("direct"), self.assertRaises(IsADirectoryError):
            self._prepare()
        with self.subTest("shared"), self.assertRaises(IsADirectoryError):
            prepare_shared_patched_tree(
                self.source, [("test patch", self.patches)])

    def test_patch_files_lists_only_regular_files_and_links_to_files(self):
        regular = os.path.join(self.patches, "original.patch")
        link = os.path.join(self.patches, "link.patch")
        self._write(regular, "")
        os.symlink(regular, link)
        os.mkdir(os.path.join(self.patches, "directory.patch"))
        os.symlink(self.source, os.path.join(self.patches, "dirlink.patch"))
        os.symlink("missing", os.path.join(self.patches, "dangling.patch"))
        os.mkfifo(os.path.join(self.patches, "pipe.patch"))

        self.assertEqual(patch_files(self.patches), [link, regular])

    def test_equal_basenames_in_distinct_layers_are_not_collapsed(self):
        second = os.path.join(self.root, "second-patches")
        os.makedirs(second)
        self._patch_a("bravo")
        self._write(
            os.path.join(second, "0001-value.patch"),
            "diff --git a/b.txt b/b.txt\n"
            "index df967b9..0000000 100644\n"
            "--- a/b.txt\n"
            "+++ b/b.txt\n"
            "@@ -1 +1 @@\n"
            "-base\n"
            "+second\n")

        self._prepare([
            ("first layer", self.patches),
            ("second layer", second),
        ])
        self.assertEqual(self._read_worktree("a.txt"), "bravo\n")
        self.assertEqual(self._read_worktree("b.txt"), "second\n")

    def test_global_cleanup_removes_generated_worktree_registration(self):
        dl_dir = os.path.join(self.root, "dl")
        west_topdir = os.path.join(dl_dir, "zephyr-workspace-test")
        os.makedirs(west_topdir)
        os.symlink(self.source, os.path.join(west_topdir, "zephyr"))
        generated = os.path.join(west_topdir, ".ove-worktrees", "test")
        self._patch_a("bravo")
        _prepare_patched_git_tree(
            self.source, generated, [("test patch", self.patches)])

        discard_all_patch_worktrees(dl_dir)

        self.assertFalse(os.path.exists(generated))
        worktrees = subprocess.run(
            ["git", "worktree", "list", "--porcelain"], cwd=self.source,
            check=True, capture_output=True, text=True).stdout
        self.assertNotIn(generated, worktrees)



class SharedSourceTreeTest(_GitSourceCase):
    """Workspaces with the same patch set share one tree under dl/."""

    def setUp(self):
        super().setUp()
        self.dl_dir = os.path.join(self.root, "dl")
        os.makedirs(self.dl_dir)
        os.rename(self.source, os.path.join(self.dl_dir, "source"))
        self.source = os.path.join(self.dl_dir, "source")

    def _workspace(self, name):
        class Ws:
            build_dir = os.path.join(self.root, "output", "board", "rtos", name, "build")
        return Ws()

    def _shared(self, ws):
        return shared_patched_tree(ws, self.source, [("test patch", self.patches)])

    @staticmethod
    def _records(ws):
        with open(os.path.join(ws.build_dir, ".ove-source-trees")) as f:
            return f.read().split()

    def test_same_patch_set_shares_one_tree(self):
        self._patch_a("bravo")
        first, second = self._workspace("a"), self._workspace("b")
        tree = self._shared(first)
        self.assertEqual(self._shared(second), tree)
        self.assertEqual(os.path.dirname(tree), os.path.join(self.dl_dir, ".ove-worktrees"))
        with open(os.path.join(tree, "a.txt")) as f:
            self.assertEqual(f.read(), "bravo\n")
        self.assertEqual(self._records(first), [tree])
        self.assertEqual(self._records(second), [tree])

    def test_patch_content_selects_another_tree(self):
        ws = self._workspace("a")
        self._patch_a("bravo")
        bravo = self._shared(ws)
        self._patch_a("charlie")
        charlie = self._shared(ws)
        self.assertNotEqual(bravo, charlie)
        with open(os.path.join(bravo, "a.txt")) as f:
            self.assertEqual(f.read(), "bravo\n")
        self.assertEqual(self._records(ws), [charlie])
        self.assertEqual(discard_unreferenced_source_trees(self.root, self.dl_dir), 1)
        self.assertFalse(os.path.exists(bravo))
        self.assertTrue(os.path.isdir(charlie))

    def test_rerecording_current_tree_prunes_legacy_entries(self):
        ws = self._workspace("a")
        root = os.path.join(self.dl_dir, ".ove-worktrees")
        west_root = os.path.join(self.dl_dir, "zephyr-workspace-test", ".ove-worktrees")
        stale = os.path.join(root, "zephyr-0123456789abcdef")
        current = os.path.join(root, "zephyr-abcdef0123456789")
        other_source = os.path.join(root, "zephyr-apps-0123456789abcdef")
        other_root = os.path.join(west_root, "zephyr-0123456789abcdef")
        for tree in (current, other_source, other_root):
            _record_source_tree(ws, tree)
        kept = sorted([current, other_source, other_root])
        self.assertEqual(self._records(ws), kept)
        with open(os.path.join(ws.build_dir, ".ove-source-trees"), "a") as f:
            f.write(f"{stale}\n")

        _record_source_tree(ws, current)

        self.assertEqual(self._records(ws), kept)

    def test_clean_sources_keeps_recorded_trees_only(self):
        kept, dropped = self._workspace("kept"), self._workspace("dropped")
        self._patch_a("bravo")
        used = self._shared(kept)
        self._patch_a("charlie")
        unused = self._shared(dropped)
        os.unlink(os.path.join(dropped.build_dir, ".ove-source-trees"))

        self.assertEqual(discard_unreferenced_source_trees(self.root, self.dl_dir), 1)
        self.assertTrue(os.path.isdir(used))
        self.assertFalse(os.path.exists(unused))
        worktrees = subprocess.run(
            ["git", "worktree", "list", "--porcelain"], cwd=self.source,
            check=True, capture_output=True, text=True).stdout
        self.assertNotIn(unused, worktrees)

    def test_clean_sources_ignores_buildroot_outputs(self):
        self._patch_a("bravo")
        ws = self._workspace("a")
        tree = self._shared(ws)
        os.unlink(os.path.join(ws.build_dir, ".ove-source-trees"))
        for profile in (os.path.join(self.root, "output", "buildroot", "p"),
                        os.path.join(self.root, "output", "buildroot-dev", "p"),
                        os.path.join(ws.build_dir, "buildroot", "overtos_fdpic"),
                        os.path.join(ws.build_dir, "buildroot-dev", "overtos_fdpic")):
            os.makedirs(os.path.join(profile, "host"))
            os.symlink(".", os.path.join(profile, "host", "usr"))
            self._write(os.path.join(profile, ".ove-source-trees"), f"{tree}\n")

        self.assertEqual(discard_unreferenced_source_trees(self.root, self.dl_dir), 1)
        self.assertFalse(os.path.exists(tree))

    def test_clean_sources_ignores_output_dev(self):
        self._patch_a("bravo")
        ws = self._workspace("a")
        tree = self._shared(ws)
        os.unlink(os.path.join(ws.build_dir, ".ove-source-trees"))
        for clone in (os.path.join(self.root, "output", "dev", "buildroot"),
                      os.path.join(self.root, "output", "dev", "lxp")):
            os.makedirs(clone)
            self._write(os.path.join(clone, ".ove-source-trees"), f"{tree}\n")

        self.assertEqual(discard_unreferenced_source_trees(self.root, self.dl_dir), 1)
        self.assertFalse(os.path.exists(tree))

    def test_clean_sources_keeps_the_active_external_workspace_trees(self):
        self._patch_a("bravo")
        external = os.path.join(self.root, "app", "output", "board", "rtos", "app")
        tree = self._shared(type("Ws", (), {"build_dir": os.path.join(external, "build")}))
        os.makedirs(os.path.join(self.root, "output"))
        os.symlink(external, os.path.join(self.root, "output", "current"))

        self.assertEqual(discard_unreferenced_source_trees(self.root, self.dl_dir), 0)
        self.assertTrue(os.path.isdir(tree))

    def test_a_build_writing_into_a_shared_tree_fails(self):
        self._patch_a("bravo")
        ws = self._workspace("a")
        tree = self._shared(ws)
        check_source_trees_unchanged(ws)  # patches alone are fine

        self._write(os.path.join(tree, "b.txt"), "changed\n")
        with self.assertRaises(SystemExit):
            check_source_trees_unchanged(ws)
        _run("git", "checkout", "--", "b.txt", cwd=tree)

        self._write(os.path.join(tree, "generated.txt"), "new\n")
        with self.assertRaises(SystemExit):
            check_source_trees_unchanged(ws)

    def test_check_source_trees_unchanged_allows_rename_patch(self):
        # Create a patch that renames a.txt -> renamed.txt
        _run("git", "mv", "a.txt", "renamed.txt", cwd=self.source)
        diff = subprocess.run(
            ["git", "diff", "--cached", "-M"], cwd=self.source,
            check=True, capture_output=True, text=True).stdout
        _run("git", "reset", "-q", "--hard", "HEAD", cwd=self.source)
        self._write(os.path.join(self.patches, "0001-rename.patch"), diff)

        ws = self._workspace("rename")
        tree = self._shared(ws)
        self.assertTrue(os.path.isfile(os.path.join(tree, "renamed.txt")))
        self.assertFalse(os.path.exists(os.path.join(tree, "a.txt")))
        check_source_trees_unchanged(ws)

    def test_clean_all_removes_shared_trees(self):
        self._patch_a("bravo")
        tree = self._shared(self._workspace("a"))
        discard_all_patch_worktrees(self.dl_dir)
        self.assertFalse(os.path.exists(tree))


if __name__ == "__main__":
    unittest.main()

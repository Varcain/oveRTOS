# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

import os
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from ove import allconfigs, appgen, docs_demos, kconfig


class AppDiscoveryTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.enterContext(patch.dict(os.environ, {
            "OVE_EXTERNAL_APPS": f" {self.root / 'external'} {os.pathsep}",
        }))

    def manifest(self, directory, name):
        path = self.root / directory / "app.yaml"
        path.parent.mkdir(parents=True)
        path.write_text(f"description: Example\nconfig_name: {name}\n")
        return str(path)

    def test_roots_and_external_apps(self):
        other = self.manifest("apps/zig/example", "other")
        first = self.manifest("apps/c/example", "first")
        bench = self.manifest("tests/benchmarks/c", "bench")
        infer = self.manifest("tests/infer_target/example", "infer")
        external = self.manifest("external", "custom")
        self.manifest("external/vendor", "nested")
        apps = list(appgen.discover_apps(self.root))
        self.assertEqual([a.yaml_path for a in apps], [first, other, bench, infer])
        self.assertEqual(apps[0].app_dir, os.path.dirname(first))
        self.assertEqual(apps[0].data["config_name"], "first")
        apps = appgen.discover_apps(self.root, roots=["apps"], include_external=True)
        self.assertEqual([a.yaml_path for a in apps], [first, other, external])
        self.assertEqual(kconfig._find_app_yaml(self.root, "custom"), external)
        appgen.generate_app_kconfig(self.root)
        self.assertEqual(kconfig._find_app_yaml(self.root, "bench"), bench)

    def test_external_path_normalized_before_manifest_check(self):
        expected = self.manifest("external", "custom")
        target = self.root / "elsewhere/child"
        target.mkdir(parents=True)
        link = self.root / "link"
        link.symlink_to(target)
        os.environ["OVE_EXTERNAL_APPS"] = str(link / ".." / "external")
        apps = appgen.discover_apps(self.root, include_external=True)
        self.assertEqual([app.yaml_path for app in apps], [expected])

    def test_unindexed_directory_name_precedes_heap_alias(self):
        heap = self.manifest("apps/c/heap/demo", "demo_heap")
        exact = self.root / "apps/zig/demo/app.yaml"
        exact.parent.mkdir(parents=True)
        exact.write_text("description: Example\n")
        self.assertEqual(kconfig._find_app_yaml(self.root, "demo"), str(exact))
        self.assertEqual(kconfig._find_app_yaml(self.root, "demo_heap"), heap)

    def test_nested_manifests_only_appear_in_metadata_listings(self):
        self.manifest("apps/c/demo", "demo")
        self.manifest("apps/c/demo/vendor", "nested")
        self.assertEqual([app.data["config_name"] for app in appgen.discover_apps(self.root)],
                         ["demo"])
        self.assertEqual(set(docs_demos._app_metadata(self.root)), {"demo", "nested"})
        self.assertEqual([name for name, _, _ in allconfigs._discover_apps(self.root)],
                         ["demo", "nested"])

    def test_lookup_and_apps_only_metadata(self):
        heap = self.manifest("apps/c/heap/demo", "demo_heap")
        self.assertEqual(kconfig._find_app_yaml(self.root, "demo"), heap)
        exact = self.manifest("apps/zig/demo", "demo")
        self.assertEqual(kconfig._find_app_yaml(self.root, "demo"), exact)
        self.manifest("apps/c/unnamed", "")
        self.manifest("tests/benchmarks/c", "bench")
        self.manifest("tests/infer_target/example", "infer")
        self.manifest("external", "custom")
        with open(exact, "a") as f:
            f.write("incompatible_boards: [web, qemu]\nallconfigs_skip: expensive\n")
        self.assertEqual(allconfigs._discover_apps(self.root), [
            ("demo", ["qemu", "web"], "expensive"), ("demo_heap", [], None)])
        metadata = docs_demos._app_metadata(self.root)
        self.assertEqual(set(metadata), {"demo", "demo_heap"})
        self.assertEqual(metadata["demo"]["incompatible_boards"], ["web", "qemu"])

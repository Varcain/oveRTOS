# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

import os
import unittest
from pathlib import Path
from tempfile import TemporaryDirectory
from unittest import mock

from ove.test import TEST_TARGETS
from ove.testing import rtos_sim as sim

ROOT = str(Path(__file__).resolve().parents[2])
QEMU = ["qemu-system-arm", "-M", "mps2-an500", "-cpu", "cortex-m7", "-m", "16",
        "-nographic", "-semihosting", "-kernel"]


class BusHarnesses(unittest.TestCase):
    def setUp(self):
        temp = TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.out = temp.name
        self.patch(sim, "_ensure_arm_toolchain", "/tc")
        self.patch(sim.download, "ensure_freertos_kernel", "/kernel")
        self.patch(sim.download, "ensure_stm32cubef7", "/cube")
        self.run = self.patch(sim, "run")
        self.process = self.patch(sim, "_run_owned_test_process", 0)

    def patch(self, module, name, value=None):
        patcher = mock.patch.object(module, name, return_value=value)
        self.addCleanup(patcher.stop)
        return patcher.start()

    def test_rust_arm(self):
        for bus, binary in (("spi", "ove_test_spi_freertos"), ("i2c", "ove_test_i2c_stm32")):
            with self.subTest(bus=bus), mock.patch.dict(os.environ, DOCS_RS="1"):
                self.process.reset_mock()
                label = f"rust-async-{bus}-arm"
                self.assertEqual(TEST_TARGETS[label](ROOT, self.out), sim.TestResults(label, passed=1))
                build = f"{self.out}/tests/rust_async_{bus}_arm"
                configure = self.run.call_args_list[-2].args[0]
                self.assertIn(f"-DOVE_RUST_{bus.upper()}_TEST=ON", configure)
                self.assertEqual("-DOVE_ARM=ON" in configure, bus == "spi")
                self.assertEqual("-DSTM32_CUBE_PATH=/cube" in configure, bus == "i2c")
                cargo, cmake, qemu = self.process.call_args_list
                self.assertEqual(cargo.args[0], [
                    "cargo", "build", "--release", "--target", "thumbv7em-none-eabihf",
                    "--manifest-path", f"{ROOT}/tests/rust_async_{bus}/arm/Cargo.toml"])
                self.assertNotIn("DOCS_RS", cargo.kwargs["env"])
                self.assertEqual(cmake.args[0], ["cmake", "--build", build, "-j", str(os.cpu_count() or 1)])
                self.assertEqual(qemu.args[0], [*QEMU, f"{build}/{binary}"])
                self.assertEqual([c.kwargs["timeout"] for c in (cargo, cmake, qemu)], [300, 180, 30])

    def test_freertos_spi_runs_arm_even_after_host_failure(self):
        build = self.patch(sim, "_cmake_build")
        self.process.side_effect = [1, 0, 0]
        result = TEST_TARGETS["spi-retirement-freertos"](ROOT, self.out)
        self.assertEqual((result.failed, result.passed), (1, 1))
        TEST_TARGETS["i2c-retirement-freertos"](ROOT, self.out)
        spi = f"{self.out}/tests/spi_async_freertos"
        i2c = f"{self.out}/tests/i2c_async_freertos"
        self.assertEqual([c.args[0] for c in self.process.call_args_list], [
            [spi + "/ove_test_spi_freertos"], [*QEMU, spi + "_arm/ove_test_spi_freertos"],
            [*QEMU, i2c + "/ove_test_i2c_stm32"]])
        self.assertIn("-DSTM32_CUBE_PATH=/cube", build.call_args.kwargs["extra_args"])

    def test_nuttx_modes_and_failure_names(self):
        self.patch(sim, "_nuttx_fetch_sources", ("/kernel", "/apps", None))
        stage = self.patch(sim, "_nuttx_stage_test_apps")
        build = self.patch(sim, "_nuttx_cmake_build")
        for bus in ("i2c", "spi"):
            label = f"{bus}-retirement-nuttx"
            self.process.side_effect = [0, 1, 0]
            result = TEST_TARGETS[label](ROOT, self.out)
            self.assertEqual(result, sim.TestResults(label, passed=2, failed=1, failed_names=["zeroheap"]))
            stage.assert_called_with(ROOT, "/apps", mock.ANY, label)
            self.assertEqual([c.kwargs["cmake_extra_args"] for c in build.call_args_list[-3:]],
                             [[f"-DOVE_{bus.upper()}_ZERO_HEAP={v}"] for v in ("OFF", "ON", "ON")])
            self.assertEqual(build.call_args.kwargs["defconfig_overlays"][-1],
                             f"{ROOT}/tests/sim/{label}/debug_defconfig")

    def test_zephyr_native_cache_switch(self):
        self.patch(sim, "_require_zephyr_python")
        self.patch(sim, "_resolve_zephyr_test_workspace", "/dev-tree")
        for bus in ("spi", "i2c"):
            build = Path(self.out) / "tests" / f"{bus}_async_zephyr"
            build.mkdir(parents=True)
            cache = build / "CMakeCache.txt"
            cache.write_text("ZEPHYR_BASE:PATH=/pinned/zephyr\n")
            self.process.return_value = int(bus == "i2c")
            result = TEST_TARGETS[f"{bus}-retirement-zephyr"](ROOT, self.out)
            self.assertEqual(result.failed, self.process.return_value)
            self.assertFalse(cache.exists())
            self.assertEqual(self.run.call_args.kwargs["env"]["ZEPHYR_BASE"], "/dev-tree/zephyr")
            self.assertEqual(self.run.call_args.args[0][1:], [
                "build", "-b", "native_sim/native/64", "-d", str(build), f"{ROOT}/tests/{bus}_async_zephyr"])

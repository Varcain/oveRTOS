# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later
"""Ordered firmware sources and build options across boards and engines."""

import os
import tempfile
import unittest
from itertools import product
from unittest.mock import patch

from ove_config_cmake import ROOT, evaluate

STM = "STM32F746G_DISCO"
AN500 = "QEMU_MPS2_AN500"
AN521 = "QEMU_MPS2_AN521"
COMMON = "backends/common/"
HEADER = COMMON + "ove_net_httpd_ui_gz.h"
UI = COMMON + "httpd_ui/"
BUNDLE = ["OUTPUT", HEADER, "COMMAND", "bash", UI + "bundle.sh", HEADER, "DEPENDS",
          UI + "index.html", UI + "style.css", UI + "app.js", UI + "vendor/alpine.min.js",
          "COMMENT", "Bundling httpd dashboard assets"]

PROFILES = {
    "minimal": "",
    "zero": "ZERO_HEAP",
    "fb": "FB",
    "fb_zero": "FB ZERO_HEAP",
    "dashboard": "THREAD_STATE_STATS TRACE_STREAM PROFILER NET NET_TLS NET_HTTPD",
    "linux": "LINUX",
    "psram": "LINUX LINUX_QEMU_PSRAM_256M",
    "slots": "LINUX LINUX_QEMU_PSRAM_256M",
    "display": "LINUX FB LINUX_DEV LINUX_DEV_FB LINUX_DEV_DMA2D LINUX_DEV_INPUT FT5336",
    "pointer": "LINUX LINUX_DEV LINUX_DEV_INPUT LINUX_DEV_INPUT_DASHBOARD LINUX_DEV_INPUT_TESTPAD",
    "remote": "LINUX LINUX_NET LINUX_NETFS LINUX_NETFS_EXEC LINUX_FS LINUX_PTY LINUX_RT_SCOPE "
              "LINUX_GUEST_FLOAT_ABI_HARD LINUX_LATENCY THREAD_STATE_STATS",
}


def layout(rtos, board, profile):
    defs = []
    remote = profile == "remote"
    if rtos == "zephyr":
        size = "0x20000u" if board == STM and not remote else "0x40000u"
        defs += [f"LXP_PROG_REGION_SIZE={size}", "LXP_PIPE_BUF=2048", "LXP_PTY_BUF=512"]
    if board == AN500:
        defs.append("LXP_NPIPE=12")
    if board == STM:
        defs.append("LXP_WFS_POOL=0x40000u")
        if rtos == "nuttx":
            defs += ["LXP_NSLOT=10", "LXP_NPIPE=8"]
            defs += ["LXP_PIPE_BUF=2048", "LXP_WFS_POOL_BASE=0xC07C0000u"]
        else:
            defs.append("LXP_NPIPE=12")
            section = "SDRAM1" if rtos == "zephyr" else ".sdram_bss"
            defs.append(f'LXP_FAR_BSS=__attribute__((section("{section}")))')
        if not remote and rtos != "zephyr":
            defs.append("LXP_PROG_REGION_SIZE=0x20000u")
        regions = {"nuttx": 8, "freertos": 11, "zephyr": 11 if profile == "display" else 12}
        defs.append(f"LXP_NREG={9 if remote else regions[rtos]}")
        if rtos == "freertos":
            defs.append("OVE_LXP_CONSOLE_NATIVE_TRANSLATES_NEWLINES=1")
    elif board == AN500 and profile == "slots":
        defs += ["LXP_NREG=8", "LXP_DYN_POOL_SIZE=0x200000u", "OVE_LXP_POOL_BYTES=0x580000u",
                 "OVE_LXP_POOL_CLASSES={0x200000u, 1u}, {0x80000u, 7u}"]
    elif board == AN500 and rtos == "freertos":
        defs += ["LXP_NREG=7", "LXP_DYN_POOL_SIZE=0x400000u"] if profile == "psram" else ["LXP_NREG=10"]
    else:
        defs.append("LXP_NREG=6")
    return defs


class FirmwareConfigTest(unittest.TestCase):
    def test_terminal_output_with_in_tree_tmpdir(self):
        config = {"CONFIG_OVE_RTOS_NUTTX": True, "CONFIG_OVE_BOARD_QEMU_MPS2_AN500": True,
                  "CONFIG_OVE_LINUX": True}
        output = ROOT / "output"
        output.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=output) as tmp:
            env = dict(MAKE_TERMERR="/dev/tty", CLICOLOR_FORCE="1", TMPDIR=tmp)
            with patch.dict(os.environ, env), patch.object(tempfile, "tempdir", None):
                os.environ.pop("NO_COLOR", None)
                result = evaluate(config)
        self.assertEqual(result["OVE_LINUX"], ["ON"])
        self.assertIn("lxp/ports/common/lxp_cortex_m_port.c", result["OVE_BACKEND_SOURCES"])

    def test_optional_settings(self):
        off = evaluate({"CONFIG_OVE_RTOS_NUTTX": True})
        self.assertEqual(off["OVE_LINUX"], ["OFF"])
        for key in ("CONFIG_OVE_INFER_CMSIS_NN", "OVE_CONFIG_ARM_FLOAT_ABI",
                    "OVE_LINUX_GUEST_FLOAT_ABI", "OVE_NET_TLS_OUT_CONTENT_LEN"):
            self.assertNotIn(key, off)

    def test_disabled_flags_override_cache(self):
        flags = ("OVE_THREAD_STATE_STATS", "OVE_LINUX_RT_SCOPE", "OVE_LINUX_DEV_INPUT_DASHBOARD")
        config = {"CONFIG_OVE_RTOS_NUTTX": True, "CONFIG_OVE_BOARD_QEMU_MPS2_AN500": True,
                  "CONFIG_OVE_LINUX": True, "CONFIG_OVE_LINUX_DEV": True,
                  "CONFIG_OVE_LINUX_DEV_INPUT": True}
        result = evaluate(config, *(f"-D{flag}=ON" for flag in flags),
                          "-DOVE_LINUX_GUEST_SLOTS=ON", "-DOVE_LXP_REGIONS=99")
        sources = result["OVE_BACKEND_SOURCES"]
        self.assertFalse(any(src.endswith("_state_stats.c") for src in sources))
        self.assertNotIn(COMMON + "ove_lxp_metrics.c", sources)
        self.assertNotIn("LXP_ENABLE_RT_METRICS=1", result["definitions"])
        self.assertNotIn("LXP_ENABLE_TOUCH=1", result["definitions"])
        self.assertIn("LXP_NREG=6", result["definitions"])
        for flag in flags:
            self.assertEqual(result[flag], ["OFF"])

    def test_no_rtos_overrides_cache(self):
        result = evaluate({}, "-DOVE_RTOS=freertos")
        self.assertEqual(result["OVE_RTOS"], [""])
        self.assertEqual(result["OVE_BACKEND_SOURCES"], ["src/ove_app.c"])

    def test_lvgl_sources(self):
        result = evaluate({"CONFIG_OVE_RTOS_NUTTX": True, "CONFIG_OVE_LVGL": True})
        self.assertEqual(result["OVE_BACKEND_SOURCES"], [
            "src/ove_app.c", "src/ove_lvgl_indev.c", "src/ove_lvgl_text.c",
            "src/ove_lvgl_canvas.c", "src/ove_lvgl_assert.c", "backends/nuttx/nuttx_thread.c",
            "backends/nuttx/nuttx_lvgl.c", "backends/nuttx/nuttx_irq.c",
        ])

    def test_ft5336_without_linux_devices(self):
        engines = ("freertos", "nuttx", "zephyr")
        for rtos, zero, linux, touch in product(engines, (False, True), (False, True), (False, True)):
            with self.subTest(rtos=rtos, zero=zero, linux=linux, touch=touch):
                result = evaluate({
                    f"CONFIG_OVE_RTOS_{rtos.upper()}": True, f"CONFIG_OVE_BOARD_{STM}": True,
                    "CONFIG_OVE_ZERO_HEAP": zero, "CONFIG_OVE_LINUX": linux,
                    "CONFIG_OVE_I2C": True, "CONFIG_OVE_FT5336": touch,
                })
                sources = result["OVE_BACKEND_SOURCES"]
                self.assertIn("src/ove_i2c.c", sources)
                self.assertEqual(sources.count("src/ove_ft5336.c"), int(touch))
                self.assertNotIn("LXP_ENABLE_TOUCH=1", result["definitions"])
                self.assertNotIn("LXP_ENABLE_DEV_INPUT=1", result["definitions"])

    def test_profiles(self):
        for rtos, board, profile in product(("freertos", "nuttx", "zephyr"), (STM, AN500, AN521), PROFILES):
            with self.subTest(rtos=rtos, board=board, profile=profile):
                self.check_profile(rtos, board, profile)

    def check_profile(self, rtos, board, profile):
        flags = PROFILES[profile].split()
        config = {"CONFIG_OVE_" + key: True for key in [f"RTOS_{rtos.upper()}", f"BOARD_{board}", *flags]}
        config["CONFIG_OVE_LINUX_GUEST_POOL_BASE"] = 0x61000000
        if profile == "slots":
            config["CONFIG_OVE_LINUX_GUEST_SLOTS"] = "1x2M 7x512K"
        result = evaluate(config)
        backend = f"backends/{rtos}/{rtos}_"
        sources = ["src/ove_app.c"]
        definitions, links = [], []
        dashboard = profile == "dashboard"
        if dashboard:
            sources.append("src/ove_net.c")
        if "ZERO_HEAP" in flags and rtos != "zephyr":
            sources.append(COMMON + "ove_heap_lock.c")
        if "FB" in flags:
            sources.append("src/ove_fb.c")
            if "FT5336" in flags:
                sources.append("src/ove_ft5336.c")
            if "LINUX" not in flags:
                for module in ("BOARD", "BSP", "QSPI", "I2C", "FT5336"):
                    self.assertEqual(result["OVE_" + module], ["OFF"])
            native = board == STM or (board == AN500 and "LINUX" in flags)
            if rtos != "nuttx" or not native:
                sources.append("src/ove_fb_stub.c")
        sources.append(backend + "thread.c")
        if "ZERO_HEAP" in flags and rtos != "zephyr":
            sources.append(backend + "heap_lock.c")
            if rtos == "nuttx":
                sources.append(backend + "zh_reserved_heap.c")
        elif rtos == "freertos":
            sources.append(backend + "libc_malloc.c")
        if dashboard:
            sources.append(backend + "net.c")
        sources.append(backend + "irq.c")

        if "LINUX" in flags:
            remote = profile == "remote"
            self.assertEqual(result["OVE_LINUX_GUEST_FLOAT_ABI"], ["hard" if remote else "soft"])
            self.assertEqual(result["LXP_CORE_SOURCES"], ["CORE"])
            sources += ["CORE", "COORDINATOR", COMMON + "lxp_ove_thread_adapter.c",
                        COMMON + "lxp_ove_host.c", COMMON + "lxp_ove_observability.c",
                        COMMON + "lxp_ove_rt_scope.c", COMMON + "lxp_ove_console.c",
                        COMMON + "lxp_ove_console_native.c" if board == STM else "boards/qemu-mps2/lxp_console.c"]
            if remote:
                sources.append(COMMON + "lxp_ove_storage_adapter.c")
            sources.append("PORT_SUPPORT")
            if profile == "display":
                definitions += ["LXP_ENABLE_DEV=1", "LXP_ENABLE_DEV_FB=1", "LXP_ENABLE_DEV_DMA2D=1",
                                "LXP_ENABLE_DEV_INPUT=1", "LXP_ENABLE_TOUCH=1"]
                dma = (f"drivers/{rtos}/stm32f7/stm32f7_dma2d.c" if board == STM and rtos != "freertos"
                       else COMMON + "ove_hal_dma2d.c")
                sources += ["DEV", COMMON + "lxp_ove_display_adapter.c", "DEV_FB", "DEV_DMA2D",
                            dma, "DEV_INPUT"]
            if profile == "pointer":
                self.assertEqual(result["OVE_LINUX_DEV_INPUT_DASHBOARD"], ["ON"])
                definitions += ["LXP_ENABLE_DEV=1", "LXP_ENABLE_DEV_INPUT=1",
                                "LXP_ENABLE_DEV_INPUT_TESTPAD=1", "LXP_ENABLE_TOUCH=1"]
                sources += ["DEV", COMMON + "lxp_ove_display_adapter.c", "DEV_INPUT"]
            if remote:
                self.assertEqual(result["OVE_LINUX_RT_SCOPE"], ["ON"])
                definitions += ["LXP_ENABLE_RT_METRICS=1", "LXP_ENABLE_FPU_CONTEXT=1", "LXP_ENABLE_FS=1",
                                "LXP_ENABLE_NET=1", "LXP_ENABLE_NETFS=1", "LXP_ENABLE_NETFS_EXEC=1",
                                "LXP_ENABLE_PTY=1"]
                sources += ["NET", COMMON + "lxp_ove_net_adapter.c", "NETFS", "PTY", COMMON + "ove_lxp_metrics.c"]
            definitions += layout(rtos, board, profile)
            if remote:
                definitions.append("LXP_ENABLE_LATENCY=1")
            if board == AN500 and rtos == "freertos":
                links.append(f"LINKER:--defsym=__ove_lxp_pool_base={0x61000000}")
            sources += ["lxp/ports/common/lxp_cortex_m_port.c", f"lxp/ports/{rtos}/lxp_{rtos}_port.c",
                        backend + "lxp_host.c"]

        if dashboard or profile == "remote":
            sources.append(backend + "state_stats.c")
        if dashboard:
            sources += [COMMON + "ove_trace_ring.c", COMMON + "ove_trace.c", backend + "trace.c",
                        COMMON + "ove_profiler_ring.c"]
            if rtos != "nuttx":
                sources.append(COMMON + "ove_arm_backtrace.c")
            sources += [backend + "profiler.c", COMMON + "ove_net_tls.c"]
            if rtos != "freertos":
                sources.append(backend + "entropy.c")
            sources += [COMMON + "ove_net_httpd.c", COMMON + "ove_net_httpd_routes.c"]

        self.assertEqual(result["OVE_BACKEND_SOURCES"], sources)
        self.assertEqual(result["definitions"], definitions)
        self.assertEqual(result["links"], links)
        self.assertEqual(result["commands"], BUNDLE if dashboard else [])
        self.assertEqual(result["targets"], ["httpd_ui_bundle", "DEPENDS", HEADER] if dashboard else [])

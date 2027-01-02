# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Tests for the build terminal UI, progress parsing, and pipeline wiring."""

import contextlib
import io
import json
import logging
import os
import re
import select
import signal
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from types import SimpleNamespace
from unittest import mock

from ove import build, buildroot, configure, download, ui, utils
from ove.workspace import ConfigError, Workspace


_OPEN_DCS = b"\x90HIDDEN\nfoo.c:1: warning: FAKE\n"
_RAW_DCS = _OPEN_DCS + b"END\x9c\nreal error\n"


class _FakeTTY(io.StringIO):
    def __init__(self, *, encoding="utf-8"):
        super().__init__()
        self._encoding = encoding

    @property
    def encoding(self):
        return self._encoding

    def isatty(self):
        return True


class _FailAfterFirstWriteTTY:
    """Succeeds on header write so ticker starts, then raises BrokenPipeError."""

    def __init__(self):
        self.writes = 0

    def isatty(self):
        return True

    def write(self, _text):
        self.writes += 1
        if self.writes > 1:
            raise BrokenPipeError("pipe closed")
        return len(_text)

    def flush(self):
        if self.writes > 1:
            raise BrokenPipeError("pipe closed")


def _clean_tty_env(**extra):
    env = dict(os.environ)
    for k in ("NO_COLOR", "OVE_VERBOSE", "CI", "COLUMNS", "LINES",
              "OVE_WORKSPACE_DIR"):
        env.pop(k, None)
    env["TERM"] = "xterm-256color"
    env.update(extra)
    return env


def _pin_size(cols=100, lines=24):
    return mock.patch(
        "ove.ui.shutil.get_terminal_size",
        return_value=os.terminal_size((cols, lines)),
    )


def _replay_tty(raw: str) -> str:
    """Replay ANSI cursor-up + clear-to-EOS sequences into final visible lines."""
    screen: list[str] = []
    pos = 0
    clear_re = re.compile(r"\x1b\[(\d+)A\r\x1b\[J")
    while pos < len(raw):
        m = clear_re.search(raw, pos)
        chunk = raw[pos:m.start()] if m else raw[pos:]
        if chunk:
            screen.extend(ui.strip_ansi(chunk).splitlines())
        if not m:
            break
        del screen[-int(m.group(1)):]
        pos = m.end()
    return "\n".join(screen)


class ProgressParserTest(unittest.TestCase):
    def test_cmake_percentage(self):
        p = ui.parse_progress_line(
            "[ 42%] Building C object CMakeFiles/app.dir/main.c.obj"
        )
        self.assertEqual(p.pct, 42)
        self.assertIsNone(p.count)
        self.assertFalse(p.is_milestone)
        self.assertIn("Building C object", p.text)

    def test_ninja_fraction(self):
        p = ui.parse_progress_line("[89/120] Building C object tasks.c.obj")
        self.assertEqual(p.pct, 74)
        self.assertEqual(p.count, "89/120")
        self.assertEqual(p.text, "Building C object tasks.c.obj")

    def test_buildroot_with_and_without_timestamp(self):
        p1 = ui.parse_progress_line(
            "2026-12-19T20:10:01 >>> busybox 1.36.1 Building"
        )
        self.assertEqual(p1.text, "busybox 1.36.1 Building")
        self.assertIsNone(p1.pct)
        self.assertTrue(p1.is_milestone)

        p2 = ui.parse_progress_line(">>> host-cmake 3.28.3 Installing")
        self.assertEqual(p2.text, "host-cmake 3.28.3 Installing")
        self.assertTrue(p2.is_milestone)

        p3 = ui.parse_progress_line("2026-12-19T20:10:01.123Z >>> busybox Building")
        self.assertEqual(p3.text, "busybox Building")
        self.assertTrue(p3.is_milestone)

    def test_buildroot_timezone_offsets(self):
        for offset in ("+02:00", "-0500", "+23:59"):
            line = f"2026-12-19T20:10:01{offset} >>> busybox Building"
            self.assertTrue(ui.parse_progress_line(line).is_milestone)
        for offset in ("+99:99", "+25:70", "+12:60", "+24:00"):
            with self.subTest(offset=offset):
                line = f"2026-12-19T20:10:01{offset} >>> busybox Building"
                self.assertIsNone(ui.parse_progress_line(line))

    def test_buildroot_rejects_unrelated_prefixes(self):
        for line in (
            "warning: >>> fake", "foo >>> not a milestone",
            "2026-12-19T20:10:01warning: >>> fake",
            "2026-12-19T20:10:01foo >>> not a milestone",
        ):
            with self.subTest(line=line):
                self.assertIsNone(ui.parse_progress_line(line))

    def test_cargo_and_cmake_notes(self):
        p1 = ui.parse_progress_line("   Compiling ove-rs v0.1.0 (/src)")
        self.assertEqual(p1.text, "Compiling ove-rs v0.1.0 (/src)")

        p2 = ui.parse_progress_line("-- Configuring done (1.2s)")
        self.assertEqual(p2.text, "Configuring done (1.2s)")

    def test_strips_ansi_osc_and_control_chars(self):
        p = ui.parse_progress_line(
            "\x1b]8;;file:///x\x07\x1b[38:2:0:255:0m[100%] Linking\tfoo.elf\x1b[0m"
        )
        self.assertEqual(p.pct, 100)
        self.assertEqual(p.text, "Linking foo.elf")
        self.assertIsNone(ui.parse_progress_line("plain compiler output"))


class WarningExtractorTest(unittest.TestCase):
    def test_gcc_warning_shortens_ove_dir(self):
        line = (
            "\x1b[1m/repo/apps/c/demo/main.c:42:9: "
            "\x1b[35mwarning:\x1b[0m unused variable 'tmp'"
        )
        w = ui.extract_warning(line, ove_dir="/repo")
        self.assertEqual(
            w, "apps/c/demo/main.c:42:9: warning: unused variable 'tmp'"
        )

    def test_rust_warning_skips_summary_and_cargo_fix_hint(self):
        self.assertEqual(
            ui.extract_warning("warning: unused import: `foo`"),
            "warning: unused import: `foo`",
        )
        self.assertIsNone(ui.extract_warning("warning: 3 warnings emitted"))
        self.assertIsNone(
            ui.extract_warning("warning: `ove` (lib) generated 2 warnings")
        )
        self.assertIsNone(
            ui.extract_warning(
                "warning: `ove` (lib) generated 2 warnings "
                "(run `cargo fix --lib -p ove` to apply 1 suggestion)"
            )
        )

    def test_multiline_and_dev_cmake_warnings(self):
        buf = io.StringIO()
        stderr = io.StringIO()
        with _pin_size(), mock.patch.dict(os.environ, _clean_tty_env(), clear=True):
            with ui.BuildUI(["Firmware"], stream=buf) as u:
                u.start_phase("Firmware", "FreeRTOS")
                u.consume_line("CMake Warning at CMakeLists.txt:12 (message):\n")
                u.consume_line("  Actual warning text\n")
                u.consume_line("  Set -DFOO=1 to fix\n")
                u.consume_line("\n")
                u.consume_line("CMake Warning (dev):\n")
                u.consume_line("  Developer policy notice\n")
                u.finish_phase("FreeRTOS")
            with contextlib.redirect_stderr(stderr), \
                    ui.BuildUI(["Firmware"], json_mode=True, stream=io.StringIO()) as u:
                u.start_phase("Firmware", "FreeRTOS")
                u.consume_line("CMake Warning at CMakeLists.txt:12 (message):\n")
                u.consume_line("  Missing library.\n")
                u.consume_line("\n")
                u.consume_line("  Set -DFOO=1 to fix.\n")
                u.consume_line("Call Stack (most recent call first):\n")
                u.consume_line("  CMakeLists.txt:3 (include)\n")
                u.finish_phase("FreeRTOS")
        out = buf.getvalue()
        self.assertIn("CMake (CMakeLists.txt:12 (message)): Actual warning text", out)
        self.assertIn("Set -DFOO=1 to fix", out)
        self.assertIn("CMake: Developer policy notice", out)
        self.assertIn("(2 warnings)", out)
        self.assertIn("Missing library.", stderr.getvalue())
        self.assertIn("Set -DFOO=1 to fix.", stderr.getvalue())
        self.assertNotIn("CMakeLists.txt:3 (include)", stderr.getvalue())


class BuildUIRenderTest(unittest.TestCase):
    def test_distinct_warnings_keep_first_seen_order_per_phase(self):
        buf = io.StringIO()
        a = "src/a.c:1: warning: unused x"
        b = "src/b.c:2: warning: unused y"
        with _pin_size(), ui.BuildUI(["Configure", "Firmware"], stream=buf) as u:
            u.start_phase("Configure")
            for warning in (a, b, f"\x1b[33m{a}\x1b[0m"):
                u.warn(warning)
            u.finish_phase()
            u.start_phase("Firmware")
            for warning in (b, b, a, a, b, a):
                u.warn(warning)
            u.finish_phase()

        out = ui.strip_ansi(buf.getvalue())
        self.assertEqual(re.findall(r"src/.*warning: unused [xy]", out), [a, b, b, a])
        self.assertEqual(out.count("(2 warnings)"), 2)

    def test_tty_renders_checklist_and_bitbake_footer(self):
        buf = _FakeTTY()
        with _pin_size(), mock.patch.dict(os.environ, _clean_tty_env(), clear=True):
            with ui.BuildUI(
                ["Download", "Firmware"],
                title="web / freertos / demo",
                tags=["softfp", "web"],
                stream=buf,
                ove_dir="/repo",
            ) as u:
                self.assertTrue(u.live)
                u.start_phase("Download", "checking sources")
                u.finish_phase("6 sources up to date")

                u.start_phase("Firmware", "FreeRTOS")
                u.set_task("Building C object main.c.obj", pct=50, count="5/10")
                u.warn("apps/main.c:10: warning: unused 'x'")
                u.warn("apps/main.c:10: warning: unused 'x'")  # deduped
                u.finish_phase("FreeRTOS")
                u.print_summary(
                    ["firmware.elf 312 KiB"],
                    meta=[("Build ID", "abc123")],
                )

        out = ui.strip_ansi(buf.getvalue())
        self.assertIn("oveRTOS  web / freertos / demo  (softfp, web)", out)
        self.assertIn("Pipeline  [2/2]", out)
        self.assertIn("Running   [ 50% 5/10] Building C object main.c.obj", out)
        self.assertIn("✓ Download", out)
        self.assertIn("6 sources up to date", out)
        self.assertIn("✓ Firmware", out)
        self.assertIn("(1 warning)", out)
        self.assertIn("Build complete in", out)
        self.assertIn("firmware.elf 312 KiB", out)
        self.assertIn("Build ID:", out)

    def test_unterminated_control_strings_in_ui_fields(self):
        for suffix in ("\x1b]HIDDEN", "\x1bPHIDDEN"):
            with self.subTest(suffix=suffix), _pin_size():
                buf = io.StringIO()
                with ui.BuildUI(["Firmware"], title="demo" + suffix, stream=buf) as u:
                    u.start_phase("Firmware")
                    u.fail_phase("failed" + suffix, log_path="build.log" + suffix)
                    u.print_summary([], meta=[("ID" + suffix, "abc" + suffix)])
                for visible in ("demo", "failed", "build.log", "ID:", "abc"):
                    self.assertIn(visible, buf.getvalue())
                self.assertNotIn("HIDDEN", buf.getvalue())

    def test_set_task_clears_stale_pct_and_count(self):
        buf = _FakeTTY()
        with _pin_size(), mock.patch.dict(os.environ, _clean_tty_env(), clear=True):
            with ui.BuildUI(["Firmware"], stream=buf) as u:
                u.start_phase("Firmware", "FreeRTOS")
                u.set_task("picolibc", pct=100, count="50/50")
                self.assertEqual((u._task_pct, u._task_count), (100, "50/50"))
                u.set_task("Building main.c", pct=12)
                self.assertEqual((u._task_pct, u._task_count), (12, None))
                u.set_task("Linking firmware.elf")
                self.assertEqual((u._task_pct, u._task_count), (None, None))

    def test_non_tty_emits_plain_lines_and_buildroot_milestones(self):
        buf = io.StringIO()
        with _pin_size(), mock.patch.dict(os.environ, _clean_tty_env(), clear=True):
            with ui.BuildUI(
                ["Download", "Linux Rootfs"],
                title="qemu / freertos / linux_interop",
                stream=buf,
            ) as u:
                self.assertFalse(u.interactive)
                self.assertFalse(u.live)
                u.start_phase("Download")
                u.finish_phase("3 sources up to date")
                u.start_phase("Linux Rootfs", "overtos_fdpic")
                u.consume_line("2026-12-19T20:10:01 >>> busybox 1.36.1 Building\n")
                u.finish_phase("rootfs.cpio (15.8 MiB)")

        raw = buf.getvalue()
        self.assertNotIn("\x1b[", raw)
        self.assertNotIn("Pipeline", raw)
        self.assertIn("✓ Download", raw)
        self.assertIn("● Linux Rootfs", raw)
        self.assertIn("└─ busybox 1.36.1 Building", raw)
        self.assertIn("✓ Linux Rootfs", raw)

    def test_ci_dumb_narrow_no_color_and_ascii_fallback(self):
        buf = _FakeTTY()
        with _pin_size(), mock.patch.dict(os.environ, _clean_tty_env(CI="true"), clear=True):
            with ui.BuildUI(["Firmware"], stream=buf) as u:
                self.assertFalse(u.interactive)
                self.assertFalse(u.live)

        with _pin_size(), mock.patch.dict(os.environ, _clean_tty_env(TERM="dumb"), clear=True):
            with ui.BuildUI(["Firmware"], stream=buf) as u:
                self.assertFalse(u.interactive)
                self.assertFalse(u.live)

        with _pin_size(16, 24), mock.patch.dict(os.environ, _clean_tty_env(), clear=True):
            with ui.BuildUI(["Firmware"], stream=buf) as u:
                self.assertFalse(u.interactive)
                self.assertFalse(u.live)
                self.assertFalse(u.color)

        with _pin_size(), mock.patch.dict(os.environ, _clean_tty_env(NO_COLOR="1"), clear=True):
            with ui.BuildUI(["Firmware"], stream=buf) as u:
                self.assertTrue(u.live)
                self.assertFalse(u.color)

        # Wide CJK characters obey display-cell width limit.
        trunc = ui._truncate_visible("中文测试abcdef", 7)
        self.assertLessEqual(ui._display_width(trunc), 7)

        # ASCII-only stream renders UI glyphs and non-ASCII diagnostics safely
        # in normal, JSON, and verbose modes.
        raw_bytes = io.BytesIO()
        ascii_stream = io.TextIOWrapper(raw_bytes, encoding="ascii")
        err_bytes = io.BytesIO()
        ascii_err = io.TextIOWrapper(err_bytes, encoding="ascii")
        verb_bytes = io.BytesIO()
        ascii_verb = io.TextIOWrapper(verb_bytes, encoding="ascii")
        with _pin_size(), mock.patch.dict(os.environ, _clean_tty_env(), clear=True):
            with ui.BuildUI(["Download"], title="t", stream=ascii_stream) as u:
                u.start_phase("Download")
                u.consume_line("src/a.c:4:1: warning: unused \u2018tmp\u2019\n")
                u.finish_phase("done")
            with contextlib.redirect_stderr(ascii_err), \
                    ui.BuildUI(["Firmware"], json_mode=True, stream=io.StringIO()) as u:
                u.start_phase("Firmware")
                u.consume_line("src/a.c:4:1: warning: unused \u2018tmp\u2019\n")
                u.finish_phase("done")
            with contextlib.redirect_stdout(ascii_verb), \
                    tempfile.TemporaryFile(mode="w+") as lf, \
                    ui.BuildUI(["Firmware"], verbose=True, stream=ascii_verb) as u:
                u.start_phase("Firmware")
                utils.run(
                    [sys.executable, "-c",
                     "print('src/a.c:4:1: warning: unused \\u2018tmp\\u2019')"],
                    log_file=lf,
                )
                u.finish_phase("done")
        ascii_stream.flush()
        ascii_err.flush()
        ascii_verb.flush()
        rendered = raw_bytes.getvalue().decode("ascii")
        self.assertIn("+ Download", rendered)
        self.assertIn("|- ! src/a.c:4:1: warning: unused ?tmp?", rendered)
        self.assertIn("unused ?tmp?", err_bytes.getvalue().decode("ascii"))
        self.assertIn("unused ?tmp?", verb_bytes.getvalue().decode("ascii"))

    def test_forced_stream_keeps_stderr_and_tail_without_ui(self):
        with mock.patch.object(sys, "__stdout__", None), contextlib.redirect_stdout(io.StringIO()) as out:
            result = utils.run(["sh", "-c", "echo start; echo 'error  ' >&2; exit 7"],
                               stream=True, check=False)
        self.assertEqual(result.returncode, 7)
        self.assertEqual(out.getvalue(), "start\nerror  \n")
        self.assertEqual(result.stdout, "start\nerror  ")

    def test_stream_only_tracks_milestones_without_warnings(self):
        with _pin_size(), mock.patch.dict(os.environ, _clean_tty_env(), clear=True), \
                ui.BuildUI(["Linux Rootfs"], stream=_FakeTTY()) as u:
            u.start_phase("Linux Rootfs")
            utils.run(["sh", "-c", "echo '>>> busybox Building'; echo '[1/2] nested'; "
                       "echo 'src/a.c:1: warning: ignored'"],
                      stream=True, extract_warnings=False, milestones_only=True)
            self.assertEqual(u._task_text, "busybox Building")
            self.assertFalse(u._phase_warnings)

    def test_milestones_only_ignores_nested_progress(self):
        with _pin_size(), mock.patch.dict(os.environ, _clean_tty_env(), clear=True):
            with ui.BuildUI(["Linux Rootfs"], stream=_FakeTTY()) as u:
                u.start_phase("Linux Rootfs")
                u.set_task("busybox", pct=15)
                u.consume_line("[12/20] unrelated\n", extract_warnings=False, milestones_only=True)
                self.assertEqual((u._task_text, u._task_pct), ("busybox", 15))

    def test_narrow_start_recovers_live_footer_after_resize(self):
        buf = _FakeTTY()
        with _pin_size(12) as size, mock.patch.dict(os.environ, _clean_tty_env(), clear=True):
            with ui.BuildUI(["Linux Rootfs"], stream=buf) as u:
                self.assertFalse(u.live)
                self.assertFalse(u.color)
                self.assertIsNone(u._ticker)
                u.start_phase("Linux Rootfs")
                u.set_task("previous", pct=50, count="1/2")
                u.consume_line(">>> busybox Building")
                self.assertIn("busybox Building", buf.getvalue())
                before = buf.tell()
                size.return_value = os.terminal_size((90, 24))
                with u._lock:
                    u._render_live(force=True)
                self.assertTrue(u.live)
                self.assertTrue(u.color)
                self.assertTrue(u.style.enabled)
                ticker = u._ticker
                self.assertTrue(ticker.is_alive())
                footer = ui.strip_ansi(buf.getvalue()[before:])
                self.assertIn("Running   busybox Building", footer)
                self.assertNotIn("previous", footer)
            self.assertFalse(ticker.is_alive())

    def test_download_progress_recovers_after_resize(self):
        buf = _FakeTTY()
        with _pin_size(12) as size, mock.patch.dict(os.environ, _clean_tty_env(), clear=True):
            with ui.BuildUI(["Download"], stream=buf) as u:
                u.start_phase("Download")
                self.assertFalse(u.live)
                self.assertIsNone(u._ticker)
                download._download_progress(1, 1024 * 1024, 4 * 1024 * 1024)
                self.assertEqual(u._task_pct, 25)
                before = buf.tell()
                size.return_value = os.terminal_size((90, 24))
                download._download_progress(3, 1024 * 1024, 4 * 1024 * 1024)
                self.assertTrue(u.live)
                ticker = u._ticker
                self.assertTrue(ticker.is_alive())
                self.assertEqual(u._task_pct, 75)
                footer = buf.getvalue()[before:]
                self.assertIn("75%", ui.strip_ansi(footer))
                self.assertRegex(footer, r"\x1b\[[0-9;]+m")
            self.assertFalse(ticker.is_alive())

    def test_refresh_remaining_phases_after_configure(self):
        buf = _FakeTTY()
        phases = ["Download", "Configure", "Linux Rootfs", "Firmware"]
        with _pin_size(), mock.patch.dict(os.environ, _clean_tty_env(), clear=True):
            with ui.BuildUI(phases, stream=buf) as u:
                for phase in phases[:2]:
                    u.start_phase(phase)
                    u.finish_phase()
                u.set_remaining_phases(["Download", "Configure", "Firmware"])
                before = buf.tell()
                u.start_phase("Firmware")
                footer = ui.strip_ansi(buf.getvalue()[before:])
                self.assertIn("Pipeline  [3/3]", footer)
                self.assertNotIn("[4/4]", footer)

    def test_resize_below_20_cols_falls_back_to_milestone_notes(self):
        buf = _FakeTTY()
        cols = [90]
        with mock.patch(
            "ove.ui.shutil.get_terminal_size",
            side_effect=lambda *a, **kw: os.terminal_size((cols[0], 24)),
        ), mock.patch.dict(os.environ, _clean_tty_env(), clear=True):
            with ui.BuildUI(["Linux Rootfs"], stream=buf) as u:
                self.assertTrue(u.live)
                u.start_phase("Linux Rootfs", "overtos_fdpic")
                u.set_task("previous", pct=50, count="1/2")
                before = buf.tell()
                cols[0] = 12
                u.consume_line("2026-12-19T20:10:01 >>> busybox 1.36.1 Building\n")
                narrow = buf.getvalue()[before:]
                self.assertNotIn("\x1b[", narrow)
                self.assertIn("busybox 1.36.1 Building", narrow)
                self.assertFalse(u.style.enabled)
                self.assertEqual(u._task_text, "busybox 1.36.1 Building")
                self.assertEqual((u._task_pct, u._task_count), (None, None))
                before = buf.tell()
                cols[0] = 90
                with u._lock:
                    u._render_live(force=True)
                self.assertTrue(u.style.enabled)
                self.assertIn("busybox 1.36.1 Building", buf.getvalue()[before:])
                u.finish_phase("rootfs.cpio")

    def test_json_mode_suppresses_stdout_and_routes_diagnostics_to_stderr(self):
        buf = _FakeTTY()
        stdout = io.StringIO()
        stderr = io.StringIO()
        with _pin_size(), mock.patch.dict(os.environ, _clean_tty_env(), clear=True), \
                contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            with ui.BuildUI(
                ["Download", "Firmware"], title="qemu / freertos / example_c",
                json_mode=True, stream=buf,
            ) as u:
                self.assertFalse(u.enabled)
                u.start_phase("Download")
                download._download_progress(1, 1024 * 1024, 2 * 1024 * 1024)
                download._end_download_progress()
                u.finish_phase("1 source downloaded")
                u.start_phase("Firmware", "FreeRTOS")
                u.consume_line("app/main.c:4:1: warning: unused x\n")
                u.fail_phase("exit 2", tail=["\x1b[2Jfatal error: missing.h"])
        self.assertEqual(buf.getvalue(), "")
        self.assertEqual(stdout.getvalue(), "")
        self.assertIn("WARNING: app/main.c:4:1: warning: unused x", stderr.getvalue())
        self.assertIn("fatal error: missing.h", stderr.getvalue())
        self.assertNotIn("\x1b[2J", stderr.getvalue())

    def test_json_mode_emits_ok_false_on_missing_config_and_runtime_error(self):
        stdout = io.StringIO()
        with tempfile.TemporaryDirectory() as tmp, \
                mock.patch.dict(os.environ, _clean_tty_env(), clear=True):
            ws = Workspace(ove_dir=tmp)
            args = SimpleNamespace(json=True, verbose=False, quiet=False)
            with contextlib.redirect_stdout(stdout), \
                    self.assertRaises(FileNotFoundError):
                build._run_build_with_json(
                    ws, args, lambda _w: None, phases_fn=build.build_phases
                )
        payload = json.loads(stdout.getvalue())
        self.assertFalse(payload["ok"])

        for include_phases in (False, True):
            dry_out = io.StringIO()
            with tempfile.TemporaryDirectory() as tmp, \
                    mock.patch.dict(os.environ, _clean_tty_env(), clear=True):
                ws = Workspace(ove_dir=tmp)
                with contextlib.redirect_stdout(dry_out), \
                        self.assertRaises(FileNotFoundError):
                    build._run_dry_run_json(ws, include_phases=include_phases)
            dry_payload = json.loads(dry_out.getvalue())
            self.assertFalse(dry_payload["ok"])
            self.assertTrue(dry_payload["dry_run"])

        # Malformed .config (invalid hex or invalid UTF-8) emits ok=false JSON.
        for bad_bytes in (
            b"CONFIG_FOO=0xZZ\n",
            b'CONFIG_OVE_BOARD_NAME="bad\xff"\n',
        ):
            with tempfile.TemporaryDirectory() as tmp:
                bad_ws = os.path.join(tmp, "bad")
                os.makedirs(bad_ws)
                with open(os.path.join(bad_ws, ".config"), "wb") as f:
                    f.write(bad_bytes)
                with mock.patch.dict(
                    os.environ, _clean_tty_env(OVE_WORKSPACE_DIR=bad_ws),
                    clear=True,
                ):
                    ws = Workspace(ove_dir=tmp)
                    bad_out = io.StringIO()
                    with contextlib.redirect_stdout(bad_out), \
                            self.assertRaises(ConfigError):
                        build._run_build_with_json(
                            ws, args, lambda _w: None,
                            phases_fn=build.build_phases,
                        )
                    self.assertFalse(json.loads(bad_out.getvalue())["ok"])
                    for include_phases in (False, True):
                        dry_bad = io.StringIO()
                        with contextlib.redirect_stdout(dry_bad), \
                                self.assertRaises(ConfigError):
                            build._run_dry_run_json(
                                ws, include_phases=include_phases
                            )
                        self.assertFalse(json.loads(dry_bad.getvalue())["ok"])

                # CLI reports concise error on stderr (no Python traceback).
                proc = subprocess.run(
                    [sys.executable, "-m", "ove.cli", "build", "--dry-run", "--json"],
                    capture_output=True, text=True,
                    env=_clean_tty_env(OVE_WORKSPACE_DIR=bad_ws),
                )
                self.assertEqual(proc.returncode, 1)
                self.assertFalse(json.loads(proc.stdout)["ok"])
                self.assertIn("[ove] ERROR:", proc.stderr)
                self.assertNotIn("Traceback", proc.stderr)

        stdout2 = io.StringIO()
        with tempfile.TemporaryDirectory() as tmp:
            ws2 = SimpleNamespace(
                ove_dir=tmp, rtos="freertos", board_name="qemu",
                workspace_dir=tmp, images_dir=tmp, images_base_dir=tmp,
                config={}, require_config=lambda: None,
            )
            with contextlib.redirect_stdout(stdout2), \
                    self.assertRaises(RuntimeError):
                build._run_build_with_json(
                    ws2, args,
                    lambda _w: (_ for _ in ()).throw(RuntimeError("boom")),
                    phases_fn=lambda _w: ["Firmware"],
                )
        self.assertFalse(json.loads(stdout2.getvalue())["ok"])

    def test_cli_with_missing_stdio(self):
        with tempfile.TemporaryDirectory() as tmp:
            with open(os.path.join(tmp, ".config"), "w") as f:
                f.write('CONFIG_OVE_RTOS_FREERTOS=y\nCONFIG_OVE_BOARD_NAME="qemu"\n')
            cli = [sys.executable, "-m", "ove.cli"]
            env = _clean_tty_env(OVE_WORKSPACE_DIR=tmp)
            proc = subprocess.run(
                cli + ["build", "--dry-run", "--json"], env=env, capture_output=True,
                preexec_fn=lambda: os.close(2),
            )
            self.assertEqual(proc.returncode, 0)
            self.assertTrue(json.loads(proc.stdout)["ok"])
            proc = subprocess.run(
                cli + ["all", "--help"], env=env, capture_output=True,
                preexec_fn=lambda: os.close(1),
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_verbose_child_after_stdout_pipe_closes(self):
        script = """
import os, sys
from ove import ui, utils

r, w = os.pipe()
os.dup2(w, 1)
if sys.argv[1] == "merged":
    os.dup2(w, 2)
os.close(w)
with ui.BuildUI(["Firmware"], verbose=True) as u:
    u.start_phase("Firmware")
    os.close(r)
    utils.run([sys.executable, "-c", "print('out')"])
"""
        for stderr in ("separate", "merged"):
            with self.subTest(stderr=stderr):
                proc = subprocess.run(
                    [sys.executable, "-c", script, stderr],
                    capture_output=True, timeout=5,
                )
                self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_verbose_children_with_missing_stdio(self):
        script = """
import sys
from ove import build, cli, ui, utils

def run_child(args):
    with ui.BuildUI(["Firmware"], verbose=True):
        utils.run(["sh", "-c", "set -e; echo out; echo err >&2"])

if len(sys.argv) > 1:
    build.cmd_build = run_child
    cli.main()
else:
    run_child(None)
"""
        for args in ([], ["-v", "build"]):
            for fd in (1, 2):
                with self.subTest(args=args, fd=fd):
                    proc = subprocess.run(
                        [sys.executable, "-c", script, *args], capture_output=True,
                        preexec_fn=lambda: os.close(fd),
                    )
                    self.assertEqual(proc.returncode, 0, proc.stderr)
                    if fd == 1:
                        self.assertIn(b"err", proc.stderr)
                    else:
                        self.assertIn(b"out", proc.stdout)

    def test_verbose_child_with_missing_stdout_and_broken_stderr(self):
        script = """
import sys
from ove import ui, utils

with ui.BuildUI(["Firmware"], verbose=True):
    utils.run([sys.executable, "-c", sys.argv[1]])
"""
        child = """
import sys
print("ready", file=sys.stderr, flush=True)
sys.stdin.read()
print("done", file=sys.stderr, flush=True)
"""
        with subprocess.Popen(
            [sys.executable, "-c", script, child], preexec_fn=lambda: os.close(1),
            stdin=subprocess.PIPE, stderr=subprocess.PIPE,
        ) as proc:
            try:
                self.assertTrue(select.select([proc.stderr], [], [], 5)[0])
                self.assertEqual(proc.stderr.readline(), b"ready\n")
            finally:
                proc.stderr.close()
                proc.stdin.close()
            self.assertEqual(proc.wait(timeout=5), 0)

    def test_verbose_child_drains_stderr_on_enospc(self):
        script = """
import errno, sys
from unittest import mock
from ove import ui, utils

if sys.argv[1] == "mock":
    sys.stderr.write = mock.Mock(side_effect=OSError(errno.ENOSPC, "full"))
with ui.BuildUI(["Firmware"], verbose=True):
    utils.run([sys.executable, "-c", sys.argv[2]])
"""
        child = r"import sys; sys.stderr.write(('x' * 1023 + '\n') * 4096)"
        full = os.access("/dev/full", os.W_OK)
        with open("/dev/full" if full else os.devnull, "wb") as err:
            proc = subprocess.run(
                [sys.executable, "-c", script, "full" if full else "mock", child],
                preexec_fn=lambda: os.close(1), stderr=err, timeout=10,
            )
        self.assertEqual(proc.returncode, 0)

    def test_verbose_logged_child_with_missing_stdout(self):
        script = """
import io
from ove import ui, utils

log = io.StringIO()
with ui.BuildUI(["Firmware"], verbose=True):
    utils.run(["sh", "-c", "echo out; echo fatal-error >&2"], log_file=log)
assert "fatal-error" in log.getvalue().splitlines()
"""
        proc = subprocess.run(
            [sys.executable, "-c", script], capture_output=True,
            preexec_fn=lambda: os.close(1), timeout=10,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn(b"fatal-error", proc.stderr.splitlines())

    def test_workspace_log_preserves_utf8_in_c_locale(self):
        script = """
import sys
from ove import utils
from ove.workspace import Workspace

with Workspace().open_build_log(sys.argv[1]) as log:
    utils.run(["sh", "-c", r"printf '\\303\\251\\n' >&2"], log_file=log)
"""
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "build.log")
            proc = subprocess.run(
                [sys.executable, "-c", script, path],
                env=_clean_tty_env(LC_ALL="C", PYTHONUTF8="0"),
                preexec_fn=lambda: os.close(1), capture_output=True, timeout=10,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            with open(path, "rb") as log:
                self.assertIn(b"\xc3\xa9\n", log.readlines())

    def test_logged_stderr_drains_after_encoding_error(self):
        script = """
import io, sys
from ove import utils

with io.TextIOWrapper(io.BytesIO(), encoding="ascii") as log:
    try:
        utils.run([sys.executable, "-c", sys.argv[1]], log_file=log)
    except UnicodeEncodeError:
        sys.exit(0)
    sys.exit(1)
"""
        child = r"import sys; sys.stderr.buffer.write((b'\xc3\xa9' * 511 + b'x\n') * 4096)"
        proc = subprocess.run(
            [sys.executable, "-c", script, child], stderr=subprocess.DEVNULL,
            preexec_fn=lambda: os.close(1), timeout=10,
        )
        self.assertEqual(proc.returncode, 0)

    def test_logged_stderr_closed_at_runtime(self):
        script = """
import io, os, sys
from ove import utils

log = io.StringIO()
os.close(2)
utils.run([sys.executable, "-c", sys.argv[1]], log_file=log)
assert len(log.getvalue()) >= 4 * 1024 * 1024
"""
        child = r"import sys; sys.stderr.write(('x' * 1023 + '\n') * 4096)"
        proc = subprocess.run(
            [sys.executable, "-c", script, child],
            preexec_fn=lambda: os.close(1), timeout=10,
        )
        self.assertEqual(proc.returncode, 0)

    def test_sigterm_during_logged_stderr_join(self):
        script = """
import io, os, signal, sys, threading
from ove import utils

join = threading.Thread.join
def interrupt(thread):
    threading.Thread.join = join
    os.kill(os.getpid(), signal.SIGTERM)
threading.Thread.join = interrupt
utils.run(["sh", "-c", 'echo $$ > "$1"; sleep 60 1>&- &', "sh", sys.argv[1]],
          log_file=io.StringIO())
"""
        with tempfile.TemporaryDirectory() as tmp:
            pid_file = os.path.join(tmp, "pgid")
            try:
                proc = subprocess.run(
                    [sys.executable, "-c", script, pid_file],
                    preexec_fn=lambda: os.close(1), stderr=subprocess.DEVNULL, timeout=6,
                )
                self.assertEqual(proc.returncode, 128 + signal.SIGTERM)
                with open(pid_file) as f:
                    self.assertFalse(utils._pgid_has_live_member(int(f.read())))
            finally:
                with contextlib.suppress(FileNotFoundError, ProcessLookupError):
                    with open(pid_file) as f:
                        os.killpg(int(f.read()), signal.SIGKILL)

    def test_cli_logged_child_after_stderr_closed(self):
        script = """
import io, os, sys
from ove import cli, utils

def dispatch(parser, args):
    log = io.StringIO()
    os.close(2)
    utils.run([sys.executable, "-c", child], log_file=log)
    assert "x" * (4 * 1024 * 1024) in log.getvalue().splitlines()

child = sys.argv.pop()
cli._dispatch = dispatch
cli.main()
"""
        child = 'import sys; print("err", file=sys.stderr); print("x" * (4 * 1024 * 1024))'
        proc = subprocess.run(
            [sys.executable, "-c", script, "build", child],
            preexec_fn=lambda: os.close(1), capture_output=True, timeout=10,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_cli_reports_broken_build_log_pipe(self):
        script = """
import contextlib, io, os, subprocess, sys
from ove import cli, ui, utils
from ove.workspace import Workspace

def dispatch(parser, args):
    reader, writer = os.pipe()
    if mode == "workspace":
        stream = Workspace().open_build_log(f"/dev/fd/{writer}")
    elif mode != "unbuffered":
        stream = os.fdopen(writer, "w")
    else:
        stream = io.TextIOWrapper(os.fdopen(writer, "wb", buffering=0), write_through=True)
    terminal = (ui.BuildUI(["Firmware"], quiet=True)
                if mode in ("closed", "readerless") else contextlib.nullcontext())
    with terminal, stream as log:
        popen = subprocess.Popen
        def start(*args, **kwargs):
            assert os.read(reader, 1024).startswith(b"$ ")
            os.close(reader)
            if mode == "closed":
                os.close(1)
            elif mode == "readerless":
                r, w = os.pipe()
                os.close(r)
                os.dup2(w, 1)
                os.close(w)
            return popen(*args, **kwargs)
        subprocess.Popen = start
        utils.run(["echo", "output"], log_file=log)

mode = sys.argv.pop()
cli._dispatch = dispatch
cli.main()
"""
        for mode in ("workspace", "unbuffered", "buffered", "closed", "readerless"):
            with self.subTest(mode=mode):
                proc = subprocess.run(
                    [sys.executable, "-c", script, "build", mode],
                    capture_output=True, timeout=10,
                )
                self.assertEqual(proc.returncode, 1, proc.stderr)
                self.assertIn(b"RuntimeError: build log write failed", proc.stderr)
                if mode in ("buffered", "closed", "readerless"):
                    self.assertIn(b"BrokenPipeError", proc.stderr.splitlines()[-1])

    def test_child_inherits_repaired_stderr(self):
        script = r"""
import os
from ove import ui, utils

os.close(2)
ui._write_stderr("Warning!\n")
raise SystemExit(utils.run(["sh", "-c", "echo test >&2"], check=False).returncode)
"""
        proc = subprocess.run(
            [sys.executable, "-c", script], capture_output=True, timeout=10,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_preflight_error_with_missing_stdout(self):
        script = """
import logging
from ove import ui

logger = logging.getLogger("ove")
logger.addHandler(ui.OveLogHandler())
with ui.BuildUI(["Firmware"]):
    logger.error("preflight failed")
"""
        proc = subprocess.run(
            [sys.executable, "-c", script], capture_output=True,
            preexec_fn=lambda: os.close(1), timeout=10,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn(b"preflight failed", proc.stderr)

    def test_ui_without_stdout(self):
        with contextlib.redirect_stdout(None), ui.BuildUI(["Firmware"], title="demo"):
            pass

    def test_all_dry_run_ascii_workspace(self):
        with tempfile.TemporaryDirectory(prefix="\x1b[2Jgén") as tmp:
            with open(os.path.join(tmp, ".config"), "w") as f:
                f.write('CONFIG_OVE_RTOS_FREERTOS=y\nCONFIG_OVE_BOARD_NAME="qemu"\n')
            proc = subprocess.run(
                [sys.executable, "-m", "ove.cli", "all", "--dry-run"],
                env=_clean_tty_env(OVE_WORKSPACE_DIR=tmp, PYTHONIOENCODING="ascii"),
                capture_output=True, timeout=5,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn(b"g?n", proc.stdout)
            self.assertNotIn(b"\x1b", proc.stdout)

    def test_build_dry_run_sanitizes_board(self):
        with mock.patch("ove.build.Workspace") as workspace, \
                contextlib.redirect_stdout(io.StringIO()) as stdout:
            ws = workspace.return_value
            ws.rtos = "freertos"
            ws.workspace_dir, ws.build_dir, ws.images_dir = "ws", "build", "images"
            ws.toolchain_dir = "toolchain"
            ws.board_name = "an\x1b[2J500"
            ws.app_dir = "apps/hello"
            build.cmd_build(SimpleNamespace(dry_run=True))
        self.assertIn("board=an500 app=hello", stdout.getvalue())

    def test_quiet_all_dry_run(self):
        with tempfile.TemporaryDirectory() as tmp:
            with open(os.path.join(tmp, ".config"), "w") as f:
                f.write('CONFIG_OVE_RTOS_FREERTOS=y\nCONFIG_OVE_BOARD_NAME="qemu"\n')
            proc = subprocess.run(
                [sys.executable, "-m", "ove.cli", "-q", "all", "--dry-run"],
                env=_clean_tty_env(OVE_WORKSPACE_DIR=tmp), capture_output=True,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertEqual(proc.stdout, b"")

    def test_closed_json_stdout_pipe_never_exits_120(self):
        with tempfile.TemporaryDirectory() as tmp:
            cfg_ws = os.path.join(tmp, "configured")
            os.makedirs(cfg_ws)
            with open(os.path.join(cfg_ws, ".config"), "w") as f:
                f.write("CONFIG_OVE_RTOS_FREERTOS=y\nCONFIG_OVE_BOARD_NAME=\"qemu\"\n")
            missing_ws = os.path.join(tmp, "missing")
            os.makedirs(missing_ws)

            cases = [
                (cfg_ws, ["build", "--dry-run", "--json"], 0),
                (cfg_ws, ["all", "--dry-run", "--json"], 0),
                (cfg_ws, ["build", "--help"], 0),
                (cfg_ws, ["all", "--help"], 0),
                (cfg_ws, ["build", "--invalid"], 2),
                (missing_ws, ["build", "--json"], 1),
                (missing_ws, ["all", "--json"], 1),
                (missing_ws, ["build", "--dry-run", "--json"], 1),
                (missing_ws, ["all", "--dry-run", "--json"], 1),
            ]
            for ws_dir, cli_args, expected_rc in cases:
                env = _clean_tty_env(OVE_WORKSPACE_DIR=ws_dir)
                for combine_stderr in (False, True):
                    r_fd, w_fd = os.pipe()
                    os.close(r_fd)
                    try:
                        proc = subprocess.run(
                            [sys.executable, "-m", "ove.cli", *cli_args],
                            stdout=w_fd,
                            stderr=w_fd if combine_stderr else subprocess.DEVNULL,
                            env=env,
                        )
                    finally:
                        os.close(w_fd)
                    self.assertEqual(
                        proc.returncode, expected_rc,
                        f"ove {' '.join(cli_args)} (2>&1={combine_stderr}) "
                        f"exited {proc.returncode} on closed pipe",
                    )

    def test_ansi_sanitized_in_headers_paths_and_summary(self):
        buf = io.StringIO()
        err = io.StringIO()
        with _pin_size(), mock.patch.dict(os.environ, _clean_tty_env(), clear=True):
            with ui.BuildUI(
                ["Firmware"],
                title="board\x1b[2J\x9b2J/app",
                tags=["tag\x9d0;t\x9c"],
                stream=buf,
            ) as u:
                u.start_phase("Firmware", "FreeRTOS")
                u.warn("msg \x9b2J\x9d\x9c ok")
                u.warn("left\x1bPSECRET\nMORE\x1b\\right a\x9d0;HIDE\nLINE\x9cb")
                u.fail_phase(
                    "exit 1",
                    tail=["\x9b2Jbad tail"],
                    log_path="/tmp/\x1b[2J\x9b2Jbuild.log",
                )
                u.print_summary(
                    ["fw\x1b[2J\x9b2J.elf"],
                    meta=[("Log", "/tmp/\x9d\x9cbuild.log")],
                )
            with contextlib.redirect_stderr(err), \
                    ui.BuildUI(["Firmware"], json_mode=True, stream=io.StringIO()) as u:
                u.start_phase("Firmware", "FreeRTOS")
                u.warn("warn \x9b2J\x9d\x9c left\x1bPSECRET\nMORE\x1b\\right")
                u.fail_phase("exit 1", log_path="/tmp/\x1b[2J\x9b2Jbuild.log")
        for text in (buf.getvalue(), err.getvalue()):
            for seq in ("\x1b[2J", "\x9b", "\x9d", "\x9c", "SECRET", "MORE", "HIDE"):
                self.assertNotIn(seq, text)
            self.assertIn("leftright", text)
            self.assertIn("/tmp/build.log", text)

        # Streamed multiline DCS/OSC across subprocess lines drops payloads.
        stream_err = io.StringIO()
        script = (
            "import sys\n"
            "sys.stdout.write('ok\\x1bPSECRET\\n')\n"
            "sys.stdout.write('src/a.c:1:1: warning: FAKE_WARN\\n')\n"
            "sys.stdout.write('MORE\\x1b\\\\after\\n')\n"
            "sys.stdout.write('x\\x9d0;C1HIDE\\n')\n"
            "sys.stdout.write('src/b.c:2:1: warning: C1_FAKE\\n')\n"
            "sys.stdout.write('END\\x9cy\\n')\n"
            "sys.stdout.write('real error line\\n')\n"
            "sys.exit(2)\n"
        )
        with _pin_size(), contextlib.redirect_stderr(stream_err):
            with ui.BuildUI(["Firmware"], json_mode=True, stream=io.StringIO()) as u:
                u.start_phase("Firmware", "FreeRTOS")
                with self.assertRaises(SystemExit):
                    utils.run([sys.executable, "-c", script])
        se = stream_err.getvalue()
        for hidden in ("SECRET", "FAKE_WARN", "MORE", "C1HIDE", "C1_FAKE"):
            self.assertNotIn(hidden, se)
        self.assertIn("real error line", se)

    def test_sanitize_text_discards_unterminated_dcs(self):
        self.assertEqual(ui.sanitize_text(ui.decode_stream_bytes(_OPEN_DCS)), "")

    def test_decode_stream_bytes_preserves_utf8_and_raw_c1(self):
        self.assertEqual(ui.decode_stream_bytes("Аé".encode() + b"\x90\xff"), "Аé\x90\ufffd")

    def test_raw_dcs_in_subprocess_output(self):
        err = io.StringIO()
        script = f"import sys; sys.stdout.buffer.write({_RAW_DCS!r}); sys.exit(1)"
        with contextlib.redirect_stderr(err), ui.BuildUI(["Firmware"], json_mode=True) as u:
            u.start_phase("Firmware", "test")
            with self.assertRaises(SystemExit):
                utils.run([sys.executable, "-c", script])
        self.assertIn("real error", err.getvalue())
        self.assertNotRegex(err.getvalue(), "HIDDEN|FAKE|END")

    def test_unterminated_osc_ends_with_subprocess(self):
        err = io.StringIO()
        with contextlib.redirect_stderr(err), ui.BuildUI(["Firmware"], json_mode=True) as u:
            u.start_phase("Firmware", "test")
            utils.run([sys.executable, "-c", r"print('\x1b]unfinished')"])
            utils.run([sys.executable, "-c", "print('foo.c:1: warning: real')"])
        self.assertIn("warning: real", err.getvalue())

    def test_cmake_warning_ends_with_subprocess(self):
        err = io.StringIO()
        with contextlib.redirect_stderr(err), ui.BuildUI(["Firmware"], json_mode=True) as u:
            u.start_phase("Firmware", "test")
            script = r"print('CMake Warning (dev):\n  warning from CMake\n')"
            utils.run([sys.executable, "-c", script])
            utils.run([sys.executable, "-c", "print('  CC foo.o')"])
        self.assertIn("warning from CMake", err.getvalue())
        self.assertNotIn("CC foo.o", err.getvalue())

    def test_image_converter_verbose_output_is_ascii_safe(self):
        from ove.configure import assets

        with tempfile.TemporaryDirectory() as tmp:
            app_dir = os.path.join(tmp, "app")
            gen_dir = os.path.join(tmp, "g\u00e9n\x1b[2J")
            scripts_dir = os.path.join(tmp, "scripts")
            os.makedirs(app_dir)
            os.makedirs(gen_dir)
            os.makedirs(scripts_dir)
            open(os.path.join(app_dir, "logo.png"), "wb").close()
            open(os.path.join(scripts_dir, "lvgl_img_conv.py"), "w").close()
            ws = SimpleNamespace(
                ove_dir=tmp, gen_dir=gen_dir, board_dir=None, board_name="",
                rtos="freertos",
                config={"CONFIG_OVE_LVGL_COLOR_DEPTH": 16},
            )
            fake_ok = SimpleNamespace(
                returncode=0,
                stdout="  Converted \x1b[2J\x9b2J\u2018logo\u2019.png\n",
                stderr="",
            )
            fake_err = SimpleNamespace(
                returncode=1, stdout="",
                stderr="\x1b[2Jbad \u2018logo\u2019.png\n",
            )
            raw_bytes = io.BytesIO()
            ascii_stream = io.TextIOWrapper(raw_bytes, encoding="ascii")
            with _pin_size(), \
                    mock.patch.dict(os.environ, _clean_tty_env(), clear=True), \
                    mock.patch.object(assets.subprocess, "run", return_value=fake_ok) as run_m:
                with ui.BuildUI(["Configure"], verbose=True, stream=ascii_stream) as u:
                    u.start_phase("Configure")
                    assets._process_app_images(ws, {"images": ["logo.png"]}, app_dir)
                    u.finish_phase("done")
            self.assertEqual(run_m.call_args.kwargs["env"]["PYTHONIOENCODING"], "utf-8")
            ascii_stream.flush()
            rendered = raw_bytes.getvalue().decode("ascii")
            self.assertIn("Converted ?logo?.png", rendered)
            self.assertNotIn("\x1b[2J", rendered)
            self.assertNotIn("\x9b", rendered)

            # Non-UI success (including non-ASCII/ANSI gen_dir) and failure.
            plain_ok = io.BytesIO()
            ascii_plain = io.TextIOWrapper(plain_ok, encoding="ascii")
            with contextlib.redirect_stdout(ascii_plain), \
                    mock.patch.object(assets.subprocess, "run", return_value=fake_ok):
                assets._process_app_images(ws, {"images": ["logo.png"]}, app_dir)
            ascii_plain.flush()
            plain_text = plain_ok.getvalue().decode("ascii")
            self.assertIn("Converted ?logo?.png", plain_text)
            self.assertIn("Generated: g?n/generated_images/ (1 images)", plain_text)
            self.assertNotIn("\x1b[2J", plain_text)

            plain_err = io.BytesIO()
            ascii_err = io.TextIOWrapper(plain_err, encoding="ascii")
            with contextlib.redirect_stdout(ascii_err), \
                    mock.patch.object(assets.subprocess, "run", return_value=fake_err), \
                    self.assertRaises(SystemExit):
                assets._process_app_images(ws, {"images": ["logo.png"]}, app_dir)
            ascii_err.flush()
            err_text = plain_err.getvalue().decode("ascii")
            self.assertIn("bad ?logo?.png", err_text)
            self.assertNotIn("\x1b[2J", err_text)

            raw_err = io.StringIO()
            failed = subprocess.CompletedProcess([], 1, b"", _RAW_DCS + _OPEN_DCS)
            with contextlib.redirect_stdout(raw_err), \
                    mock.patch.object(assets.subprocess, "run", return_value=failed), \
                    self.assertRaises(SystemExit):
                assets._process_app_images(ws, {"images": ["logo.png"]}, app_dir)
            self.assertIn("real error", raw_err.getvalue())
            self.assertNotRegex(raw_err.getvalue(), "HIDDEN|FAKE|END")

    def test_qemu_build_failure_sanitizes_ansi_on_json_stderr(self):
        stderr = io.StringIO()
        with tempfile.TemporaryDirectory() as tmp, \
                contextlib.redirect_stderr(stderr):
            dl_dir = os.path.join(tmp, "dl")
            os.makedirs(dl_dir)
            with open(os.path.join(dl_dir, "qemu.tar.xz"), "wb") as f:
                f.write(b"fake")
            manifest = {
                "tools": {
                    "qemu-wasm": {
                        "version": "1.0",
                        "url": "https://example.invalid/qemu.tar.xz",
                    }
                }
            }
            recipe = os.path.join(tmp, "build-qemu.sh")
            with open(recipe, "w") as f:
                f.write("#!/bin/sh\nexit 1\n")
            fake_ret = SimpleNamespace(
                returncode=1, stdout="\x1b[2Jfatal qemu failure\n"
            )
            handler = ui.OveLogHandler()
            ove_logger = logging.getLogger("ove")
            old_handlers = list(ove_logger.handlers)
            ove_logger.handlers = [handler]
            try:
                with ui.BuildUI(["Download"], json_mode=True, stream=io.StringIO()) as u:
                    u.start_phase("Download")
                    with mock.patch.object(download, "ove_run", return_value=fake_ret), \
                            mock.patch.object(download, "_qemu_recipe", return_value=(recipe,)):
                        res = download.build_qemu(
                            tmp, dl_dir, os.path.join(tmp, "tools"), "native",
                            manifest=manifest,
                        )
            finally:
                ove_logger.handlers = old_handlers
        self.assertIsNone(res)
        self.assertIn("fatal qemu failure", stderr.getvalue())
        self.assertNotIn("\x1b[2J", stderr.getvalue())

    def test_broken_pipe_after_ticker_start_joins_cleanly(self):
        tty = _FailAfterFirstWriteTTY()
        with _pin_size(), mock.patch.dict(os.environ, _clean_tty_env(), clear=True):
            u = ui.BuildUI(["Firmware"], title="test", stream=tty)
            with u:
                self.assertIsNotNone(u._ticker)
                self.assertTrue(u._ticker.is_alive())
                u.start_phase("Firmware", "FreeRTOS")
                self.assertTrue(u._broken_pipe)
            self.assertIsNone(u._ticker)
            self.assertIsNone(ui.current_ui())

    def test_ticker_start_failure_does_not_mask_or_leak(self):
        buf = _FakeTTY()
        with _pin_size(), mock.patch.dict(os.environ, _clean_tty_env(), clear=True), \
                mock.patch.object(threading.Thread, "start", side_effect=KeyboardInterrupt):
            with self.assertRaises(KeyboardInterrupt):
                with ui.BuildUI(["Firmware"], title="t", stream=buf):
                    pass
        self.assertIsNone(ui.current_ui())

    def test_nested_ui_suspends_parent_ticker(self):
        buf = _FakeTTY()
        with _pin_size(), mock.patch.dict(os.environ, _clean_tty_env(), clear=True):
            with ui.BuildUI(["Outer"], stream=buf) as outer:
                outer.start_phase("Outer", "running")
                with ui.BuildUI(["Inner"], stream=buf) as inner:
                    self.assertTrue(outer._suspended)
                    self.assertFalse(inner.live)
                    inner.start_phase("Inner")
                    inner.finish_phase("ok")
                self.assertFalse(outer._suspended)
                outer.finish_phase("done")
        self.assertIsNone(ui.current_ui())

    def test_quiet_mode_extracts_subprocess_warnings_and_failure_tail_to_stderr(self):
        out_buf = io.StringIO()
        err_buf = io.StringIO()
        with _pin_size(), contextlib.redirect_stderr(err_buf):
            with ui.BuildUI(["Firmware"], quiet=True, stream=out_buf) as u:
                u.start_phase("Firmware", "FreeRTOS")
                utils.run([
                    sys.executable, "-c",
                    "print('src/a.c:3:1: warning: unused y')",
                ])
                with self.assertRaises(SystemExit) as ctx:
                    utils.run([
                        sys.executable, "-c",
                        "import sys; print('\\x1b[2Jboom line'); sys.exit(3)",
                    ])
                self.assertEqual(ctx.exception.code, 3)
        self.assertEqual(out_buf.getvalue(), "")
        self.assertIn("WARNING: src/a.c:3:1: warning: unused y", err_buf.getvalue())
        self.assertIn("boom line", err_buf.getvalue())
        self.assertNotIn("\x1b[2J", err_buf.getvalue())

    def test_ove_log_handler_surfaces_info_in_live_tty(self):
        buf = _FakeTTY()
        handler = ui.OveLogHandler()
        rec = logging.LogRecord(
            "ove", logging.INFO, __file__, 1,
            "Waiting for another build...", (), None,
        )
        with _pin_size(), mock.patch.dict(os.environ, _clean_tty_env(), clear=True):
            with ui.BuildUI(["Linux Rootfs"], stream=buf) as u:
                u.start_phase("Linux Rootfs", "overtos_fdpic")
                handler.emit(rec)
                u.finish_phase("rootfs.cpio")
        self.assertIn("Waiting for another build...", ui.strip_ansi(buf.getvalue()))

    def test_run_quiet_ui_captures_log_and_check_false_tail(self):
        buf = _FakeTTY()
        with _pin_size(), tempfile.TemporaryDirectory() as tmp:
            log_path = os.path.join(tmp, "build.log")
            with mock.patch.dict(os.environ, _clean_tty_env(), clear=True), \
                    ui.BuildUI(
                        ["Firmware"], title="test", stream=buf, ove_dir=tmp
                    ) as u:
                u.start_phase("Firmware", "FreeRTOS")
                res = utils.run(
                    [sys.executable, "-c",
                     "import sys; print('soft fail detail'); sys.exit(1)"],
                    check=False,
                )
                self.assertEqual(res.returncode, 1)
                self.assertIn("soft fail detail", res.stdout)

                with open(log_path, "w") as lf:
                    with self.assertRaises(SystemExit) as ctx:
                        utils.run(
                            [
                                sys.executable, "-c",
                                "import sys\n"
                                "print('[ 50%] Building a.c')\n"
                                "print('a.c:4:1: warning: unused x')\n"
                                "print('a.c:9:1: error: boom')\n"
                                "sys.exit(2)\n",
                            ],
                            log_file=lf,
                        )
                self.assertEqual(ctx.exception.code, 2)

            with open(log_path) as f:
                log_text = f.read()
            self.assertIn("[ 50%] Building a.c", log_text)
            self.assertIn("a.c:9:1: error: boom", log_text)

        out = ui.strip_ansi(buf.getvalue())
        self.assertIn("✗ Firmware", out)
        self.assertIn("a.c:9:1: error: boom", out)
        self.assertIn("Full log: build.log", out)

    def test_interrupt_terminates_descendant_process_group(self):
        with tempfile.TemporaryDirectory() as tmp:
            pid_file = os.path.join(tmp, "child.pid")
            script = (
                "import subprocess, sys, time\n"
                "p = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)'])\n"
                f"open({pid_file!r}, 'w').write(str(p.pid))\n"
                "print('READY', flush=True)\n"
                "time.sleep(60)\n"
            )
            buf = io.StringIO()
            with _pin_size(), ui.BuildUI(["Firmware"], stream=buf) as u:
                u.start_phase("Firmware", "FreeRTOS")
                orig_consume = u.consume_line

                def _interrupt_on_ready(line, **kwargs):
                    if "READY" in line:
                        raise KeyboardInterrupt()
                    return orig_consume(line, **kwargs)

                with mock.patch.object(u, "consume_line", side_effect=_interrupt_on_ready):
                    with self.assertRaises(KeyboardInterrupt):
                        utils.run([sys.executable, "-c", script])

            with open(pid_file) as f:
                child_pid = int(f.read().strip())
            deadline = time.monotonic() + 2.0
            alive = True
            while time.monotonic() < deadline:
                try:
                    with open(f"/proc/{child_pid}/stat") as f:
                        state = f.read().rsplit(")", 1)[1].split()[0]
                    if state == "Z":
                        alive = False
                        break
                except (FileNotFoundError, ProcessLookupError):
                    alive = False
                    break
                time.sleep(0.02)
            if alive:
                os.kill(child_pid, signal.SIGKILL)
            self.assertFalse(alive, f"descendant pid {child_pid} survived interrupt")

    def test_sigterm_terminates_detached_child_process_group(self):
        for verbose in (False, True):
            with tempfile.TemporaryDirectory() as tmp:
                pid_file = os.path.join(tmp, "grandchild.pid")
                ready_file = os.path.join(tmp, "ready")
                child_script = (
                    "import subprocess, sys, time\n"
                    "p = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)'])\n"
                    f"open({pid_file!r}, 'w').write(str(p.pid))\n"
                    f"open({ready_file!r}, 'w').write('ok')\n"
                    "print('READY', flush=True)\n"
                    "time.sleep(60)\n"
                )
                parent_script = (
                    "import io, sys\n"
                    "from ove import ui, utils\n"
                    f"with ui.BuildUI(['Firmware'], verbose={verbose!r}, stream=io.StringIO()) as u:\n"
                    "    u.start_phase('Firmware', 'FreeRTOS')\n"
                    f"    utils.run([sys.executable, '-c', {child_script!r}])\n"
                )
                parent = subprocess.Popen(
                    [sys.executable, "-c", parent_script],
                    start_new_session=True,
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                )
                try:
                    deadline = time.monotonic() + 5.0
                    while not os.path.isfile(ready_file) and time.monotonic() < deadline:
                        time.sleep(0.02)
                    self.assertTrue(os.path.isfile(ready_file), "child did not start")
                    with open(pid_file) as f:
                        grandchild_pid = int(f.read().strip())
                    # Send SIGTERM to the parent PID specifically (covers both
                    # process-group and single-PID termination).
                    os.kill(parent.pid, signal.SIGTERM)
                    rc = parent.wait(timeout=5.0)
                    self.assertEqual(rc, 128 + signal.SIGTERM)

                    deadline = time.monotonic() + 2.0
                    alive = True
                    while time.monotonic() < deadline:
                        try:
                            with open(f"/proc/{grandchild_pid}/stat") as f:
                                state = f.read().rsplit(")", 1)[1].split()[0]
                            if state == "Z":
                                alive = False
                                break
                        except (FileNotFoundError, ProcessLookupError):
                            alive = False
                            break
                        time.sleep(0.02)
                    if alive:
                        os.kill(grandchild_pid, signal.SIGKILL)
                    self.assertFalse(
                        alive,
                        f"detached grandchild {grandchild_pid} survived SIGTERM "
                        f"(verbose={verbose})",
                    )
                finally:
                    if parent.poll() is None:
                        os.killpg(parent.pid, signal.SIGKILL)
                        parent.wait()

    def test_sigterm_and_sigint_during_popen_startup_terminate_detached_child(self):
        orig_popen = subprocess.Popen
        for sig, expected_exc in (
            (signal.SIGTERM, SystemExit),
            (signal.SIGINT, KeyboardInterrupt),
        ):
            spawned: list[int] = []

            class _SignalOnInitPopen(orig_popen):
                def __init__(self, *args, _sig=sig, **kwargs):
                    super().__init__(*args, **kwargs)
                    spawned.append(self.pid)
                    os.kill(os.getpid(), _sig)

            buf = io.StringIO()
            with _pin_size(), \
                    mock.patch.object(utils.subprocess, "Popen", _SignalOnInitPopen), \
                    ui.BuildUI(["Firmware"], stream=buf) as u:
                u.start_phase("Firmware", "FreeRTOS")
                with self.assertRaises(expected_exc) as ctx:
                    utils.run([sys.executable, "-c", "import time; time.sleep(60)"])
            if sig == signal.SIGTERM:
                self.assertEqual(ctx.exception.code, 128 + signal.SIGTERM)
            self.assertEqual(len(spawned), 1)
            child_pid = spawned[0]
            deadline = time.monotonic() + 2.0
            alive = True
            while time.monotonic() < deadline:
                try:
                    with open(f"/proc/{child_pid}/stat") as f:
                        state = f.read().rsplit(")", 1)[1].split()[0]
                    if state == "Z":
                        alive = False
                        break
                except (FileNotFoundError, ProcessLookupError):
                    alive = False
                    break
                time.sleep(0.02)
            if alive:
                os.kill(child_pid, signal.SIGKILL)
            self.assertFalse(
                alive, f"detached child {child_pid} survived startup {sig.name}"
            )

    def test_tty_preserves_all_notes_and_warnings_without_clipping(self):
        """Simulate ANSI cursor-up + clear-to-EOS and verify zero entries vanish."""
        buf = _FakeTTY()
        with _pin_size(), mock.patch.dict(os.environ, _clean_tty_env(), clear=True):
            with ui.BuildUI(
                ["Download", "Firmware"],
                title="qemu / freertos / demo",
                stream=buf,
            ) as u:
                u.start_phase("Download", "checking sources")
                for i in range(10):
                    u.note(f"pkg-{i}: cloning...")
                    u.set_task(f"pkg-{i}", pct=i * 10)
                u.finish_phase("10 sources downloaded")

                u.start_phase("Firmware", "FreeRTOS")
                for i in range(10):
                    u.warn(f"src/f{i}.c:{i}: warning: unused v{i}")
                u.warn("src/f0.c:0: warning: unused v0")
                u.finish_phase("FreeRTOS")

        raw = buf.getvalue()
        screen: list[str] = []
        pos = 0
        clear_re = re.compile(r"\x1b\[(\d+)A\r\x1b\[J")
        while pos < len(raw):
            m = clear_re.search(raw, pos)
            chunk = raw[pos:m.start()] if m else raw[pos:]
            if chunk:
                for line in ui.strip_ansi(chunk).splitlines():
                    screen.append(line)
            if not m:
                break
            n = int(m.group(1))
            del screen[-n:]
            pos = m.end()

        rendered = "\n".join(screen)
        for i in range(10):
            self.assertIn(f"pkg-{i}: cloning...", rendered)
            self.assertEqual(rendered.count(f"src/f{i}.c:{i}: warning: unused v{i}"), 1)
        self.assertIn("✓ Download", rendered)
        self.assertIn("✓ Firmware", rendered)
        self.assertNotIn("● Download", rendered)
        self.assertNotIn("● Firmware", rendered)
        self.assertIn("(10 warnings)", rendered)

    def test_tty_notes_and_warnings_keep_spinner_and_single_phase_row(self):
        buf = _FakeTTY()
        long_warn = (
            "./confdata.c:762:35: warning: assignment discards 'const' "
            "qualifier from pointer target type [-Wdiscarded-qualifiers]"
        )
        with _pin_size(100, 24), mock.patch.dict(os.environ, _clean_tty_env(), clear=True):
            with ui.BuildUI(
                ["Download", "Configure", "Linux Rootfs", "Firmware"],
                title="qemu-mps2-an500 / freertos / linux_interop",
                stream=buf,
            ) as u:
                u.start_phase("Download", "checking sources")
                u.note("Toolchain: extracting...")
                self.assertFalse(u._header_committed)
                u.finish_phase("1 downloaded, 5 up to date")

                u.start_phase("Configure", "generating files")
                u.finish_phase("6 files generated")

                u.start_phase("Linux Rootfs", "staging rootfs")
                u.warn(long_warn)
                self.assertFalse(u._header_committed)
                frames: list[str] = []
                with u._lock:
                    for _ in range(3):
                        u._spin_idx = (u._spin_idx + 1) % len(u._g["spinner"])
                        before = buf.tell()
                        u._render_live(force=True)
                        frames.append(ui.strip_ansi(buf.getvalue()[before:]))
                self.assertEqual(len(set(frames)), 3)
                for frame in frames:
                    self.assertNotIn("● Linux Rootfs", frame)
                    self.assertIn("Linux Rootfs", frame)
                u.finish_phase("rootfs.cpio (15.8 MiB)")

                u.start_phase("Firmware", "FreeRTOS")
                u.warn("app/main.c:7: warning: unused x")
                u.fail_phase("exit 2", tail=["fatal error"])

        rendered = _replay_tty(buf.getvalue())
        self.assertEqual(rendered.count("Download"), 1)
        self.assertEqual(rendered.count("Linux Rootfs"), 1)
        self.assertEqual(rendered.count("Firmware"), 1)
        self.assertNotIn("● Download", rendered)
        self.assertNotIn("● Linux Rootfs", rendered)
        self.assertNotIn("● Firmware", rendered)
        self.assertIn("✓ Download", rendered)
        self.assertIn("└─ Toolchain: extracting...", rendered)
        self.assertIn("✓ Linux Rootfs", rendered)
        self.assertIn(long_warn, rendered)
        self.assertIn("✗ Firmware", rendered)
        self.assertIn("app/main.c:7: warning: unused x", rendered)

    def test_tty_live_events_bounded_to_terminal_height_and_narrow_flush(self):
        buf = _FakeTTY()
        with _pin_size(80, 10), mock.patch.dict(os.environ, _clean_tty_env(), clear=True):
            with ui.BuildUI(["Firmware"], stream=buf) as u:
                u.start_phase("Firmware", "FreeRTOS")
                for i in range(12):
                    u.warn(f"src/w{i}.c:{i}: warning: w{i}")
                    self.assertLess(u._live_lines, 10)
                self.assertIn("(+8 earlier)", ui.strip_ansi(buf.getvalue()))
                with u._lock:
                    before_finish = buf.tell()
                    u.finish_phase("FreeRTOS")
        flushed = ui.strip_ansi(buf.getvalue()[before_finish:])
        for i in range(12):
            self.assertIn(f"src/w{i}.c:{i}: warning: w{i}", flushed)

        buf2 = _FakeTTY()
        cols = [90]
        with mock.patch(
            "ove.ui.shutil.get_terminal_size",
            side_effect=lambda *a, **kw: os.terminal_size((cols[0], 24)),
        ), mock.patch.dict(os.environ, _clean_tty_env(), clear=True):
            with ui.BuildUI(["Linux Rootfs"], stream=buf2) as u:
                u.start_phase("Linux Rootfs", "staging rootfs")
                u.warn("confdata.c:1: warning: early")
                with u._lock:
                    cols[0] = 12
                    before_narrow = buf2.tell()
                u.consume_line(">>> busybox Building\n")
                u.finish_phase("rootfs.cpio")
        narrow_out = ui.strip_ansi(buf2.getvalue()[before_narrow:])
        self.assertEqual(narrow_out.count("confdata.c:1: warning: early"), 1)
        self.assertIn("busybox Building", narrow_out)

    def test_tty_flushes_live_events_on_clean_exit_close_and_start_phase(self):
        # Clean __exit__() and direct close() retain live warnings and pending
        # multiline CMake warnings in the final replayed screen.
        for use_ctx in (True, False):
            with self.subTest(use_ctx=use_ctx):
                buf = _FakeTTY()
                with _pin_size(80, 24), mock.patch.dict(
                    os.environ, _clean_tty_env(), clear=True
                ):
                    u = ui.BuildUI(["Firmware"], stream=buf)
                    if use_ctx:
                        with u:
                            u.start_phase("Firmware", "FreeRTOS")
                            u.warn("src/a.c:1: warning: unused a")
                            u.consume_line("CMake Warning at CMakeLists.txt:9 (message):\n")
                            u.consume_line("  missing foo\n")
                            u.consume_line("  set -DFOO=1\n")
                    else:
                        u.start_phase("Firmware", "FreeRTOS")
                        u.warn("src/a.c:1: warning: unused a")
                        u.consume_line("CMake Warning at CMakeLists.txt:9 (message):\n")
                        u.consume_line("  missing foo\n")
                        u.consume_line("  set -DFOO=1\n")
                        u.close()
                rendered = _replay_tty(buf.getvalue())
                self.assertIn("● Firmware", rendered)
                self.assertIn("src/a.c:1: warning: unused a", rendered)
                self.assertIn("CMake (CMakeLists.txt:9 (message)): missing foo", rendered)
                self.assertIn("set -DFOO=1", rendered)

        # start_phase() while a previous phase is active flushes its live
        # warnings and pending CMake warning before starting the next phase.
        buf = _FakeTTY()
        with _pin_size(80, 24), mock.patch.dict(os.environ, _clean_tty_env(), clear=True):
            with ui.BuildUI(["Download", "Firmware"], stream=buf) as u:
                u.start_phase("Download", "fetching")
                u.warn("dl.c:2: warning: dl issue")
                u.consume_line("CMake Warning at dl.cmake:4 (message):\n")
                u.consume_line("  dl line 1\n")
                u.consume_line("  dl line 2\n")
                u.start_phase("Firmware", "FreeRTOS")
                u.warn("fw.c:3: warning: fw issue")
                u.finish_phase("FreeRTOS")
        rendered = _replay_tty(buf.getvalue())
        self.assertIn("● Download", rendered)
        self.assertIn("dl.c:2: warning: dl issue", rendered)
        self.assertIn("CMake (dl.cmake:4 (message)): dl line 1", rendered)
        self.assertIn("dl line 2", rendered)
        self.assertIn("✓ Firmware", rendered)
        self.assertIn("fw.c:3: warning: fw issue", rendered)

    def test_tty_live_height_edge_cases_and_bounded_redraw_work(self):
        # max_event_lines == 0 (rows=5) and max_event_lines == 1 (rows=6) with
        # a multiline CMake warning keep _live_lines < rows and flush in full.
        for rows in (5, 6):
            with self.subTest(rows=rows):
                buf = _FakeTTY()
                with _pin_size(80, rows), mock.patch.dict(
                    os.environ, _clean_tty_env(), clear=True
                ):
                    with ui.BuildUI(["Firmware"], stream=buf) as u:
                        u.start_phase("Firmware", "FreeRTOS")
                        u.consume_line("CMake Warning at CMakeLists.txt:7 (message):\n")
                        u.consume_line("  cmake line 1\n")
                        u.consume_line("  cmake line 2\n")
                        u.consume_line("plain output to flush cmake warn\n")
                        self.assertLess(u._live_lines, rows)
                        self.assertEqual(u._unflushed_line_count, 2)
                        with u._lock:
                            before_finish = buf.tell()
                            u.finish_phase("FreeRTOS")
                flushed = ui.strip_ansi(buf.getvalue()[before_finish:])
                self.assertIn("CMake (CMakeLists.txt:7 (message)): cmake line 1", flushed)
                self.assertIn("cmake line 2", flushed)
                rendered = _replay_tty(buf.getvalue())
                self.assertIn("CMake (CMakeLists.txt:7 (message)): cmake line 1", rendered)
                self.assertIn("cmake line 2", rendered)

        # Redraws only format the bounded tail of unflushed events (O(1) work).
        buf = _FakeTTY()
        with _pin_size(80, 10), mock.patch.dict(os.environ, _clean_tty_env(), clear=True):
            with ui.BuildUI(["Firmware"], stream=buf) as u:
                u.start_phase("Firmware", "FreeRTOS")
                for i in range(50):
                    u.warn(f"src/p{i}.c:{i}: warning: p{i}")
                self.assertEqual(u._unflushed_line_count, 50)
                with u._lock, mock.patch.object(
                    u, "_format_phase_event", wraps=u._format_phase_event
                ) as fmt:
                    u._render_live(force=True)
                self.assertLessEqual(fmt.call_count, 5)
                u.finish_phase("FreeRTOS")
                self.assertEqual(u._unflushed_line_count, 0)


class PipelineIntegrityTest(unittest.TestCase):
    def test_configure_reloads_config_changed_during_download(self):
        with tempfile.TemporaryDirectory() as tmp:
            ws_dir = os.path.join(tmp, "ws")
            os.makedirs(ws_dir)
            cfg_path = os.path.join(ws_dir, ".config")
            with open(cfg_path, "w") as f:
                f.write("# CONFIG_OVE_ZERO_HEAP is not set\n")
            with mock.patch.dict(os.environ, {"OVE_WORKSPACE_DIR": ws_dir}):
                ws = Workspace(ove_dir=tmp)
            self.assertFalse(ws.config["CONFIG_OVE_ZERO_HEAP"])

            # Mutate .config after initial load (simulating edit during download).
            with open(cfg_path, "w") as f:
                f.write("CONFIG_OVE_ZERO_HEAP=y\n")

            seen = {}

            def _fake_gen(w):
                seen["zero_heap"] = w.config.get("CONFIG_OVE_ZERO_HEAP")
                return []

            with mock.patch.object(configure, "generate_board_desc", return_value=None), \
                    mock.patch.object(configure, "generate_app_sources", return_value=[]), \
                    mock.patch.object(configure, "generate_configs", side_effect=_fake_gen), \
                    mock.patch.object(configure, "_emit_cmake_user_presets", return_value=None):
                configure.configure_all(ws)

            self.assertTrue(seen["zero_heap"])

            # Mutating .config back to config A mid-configure must refuse to
            # stamp AND leave the prior stamp invalidated so build rejects it.
            with open(cfg_path, "w") as f:
                f.write("# CONFIG_OVE_ZERO_HEAP is not set\n")
            with mock.patch.object(configure, "generate_board_desc", return_value=None), \
                    mock.patch.object(configure, "generate_app_sources", return_value=[]), \
                    mock.patch.object(configure, "generate_configs", return_value=[]), \
                    mock.patch.object(configure, "_emit_cmake_user_presets", return_value=None):
                configure.configure_all(ws)
            build._check_generated_current(ws)  # A is stamped cleanly

            with open(cfg_path, "w") as f:
                f.write("CONFIG_OVE_ZERO_HEAP=y\n")

            def _revert_to_a_during_gen(_w):
                with open(cfg_path, "w") as f:
                    f.write("# CONFIG_OVE_ZERO_HEAP is not set\n")
                return []

            with mock.patch.object(configure, "generate_board_desc", return_value=None), \
                    mock.patch.object(configure, "generate_app_sources", return_value=[]), \
                    mock.patch.object(configure, "generate_configs", side_effect=_revert_to_a_during_gen), \
                    mock.patch.object(configure, "_emit_cmake_user_presets", return_value=None), \
                    self.assertLogs("ove", "ERROR"), \
                    self.assertRaises(SystemExit):
                configure.configure_all(ws)

            with self.assertLogs("ove", "ERROR"), self.assertRaises(SystemExit):
                build._check_generated_current(ws)

    def test_repointing_root_config_symlink_does_not_cross_contaminate(self):
        with tempfile.TemporaryDirectory() as tmp:
            ws_a = os.path.join(tmp, "output", "board", "nuttx", "app")
            ws_b = os.path.join(tmp, "output", "board", "zephyr", "app")
            os.makedirs(ws_a)
            os.makedirs(ws_b)
            with open(os.path.join(ws_a, ".config"), "w") as f:
                f.write("CONFIG_OVE_RTOS_NUTTX=y\n")
            with open(os.path.join(ws_b, ".config"), "w") as f:
                f.write("CONFIG_OVE_RTOS_ZEPHYR=y\n")
            root_cfg = os.path.join(tmp, ".config")
            os.symlink(os.path.join(ws_a, ".config"), root_cfg)

            with mock.patch.dict(os.environ, _clean_tty_env(), clear=True):
                ws = Workspace(ove_dir=tmp)
            self.assertEqual(ws.rtos, "nuttx")

            # Another defconfig repoints repo .config to ws_b during download.
            os.unlink(root_cfg)
            os.symlink(os.path.join(ws_b, ".config"), root_cfg)

            seen_rtos = {}

            def _capture(w):
                seen_rtos["rtos"] = w.rtos
                return []

            with mock.patch.object(configure, "generate_board_desc", return_value=None), \
                    mock.patch.object(configure, "generate_app_sources", return_value=[]), \
                    mock.patch.object(configure, "generate_configs", side_effect=_capture), \
                    mock.patch.object(configure, "_emit_cmake_user_presets", return_value=None):
                configure.configure_all(ws)

            self.assertEqual(seen_rtos["rtos"], "nuttx")
            build._check_generated_current(ws)

    def test_package_dirs_captures_printvars(self):
        env = {"PATH": "/bin"}
        with mock.patch.object(buildroot, "ove_run") as run, \
                mock.patch.object(buildroot.subprocess, "run"):
            run.return_value = subprocess.CompletedProcess([], 0, "FOO_DIR=/foo\n", "")
            self.assertEqual(buildroot._package_dirs("src", "out", [], env, ["foo"]), ["/foo"])
        run.assert_called_once_with(["make", "-s", "-C", "src", "printvars", "VARS=FOO_DIR"],
                                    env=env, capture=True, check=False)

    def test_package_dirs_filters_raw_dcs_on_failure(self):
        err = io.StringIO()
        with tempfile.TemporaryDirectory() as tmp:
            make = os.path.join(tmp, "make")
            with open(make, "wb") as f:
                f.write(b"#!/bin/sh\nprintf '" + _RAW_DCS + _OPEN_DCS + b"' >&2\nexit 1\n")
            os.chmod(make, 0o755)
            with contextlib.redirect_stderr(err), \
                    mock.patch.object(buildroot.logger, "handlers", [ui.OveLogHandler()]), \
                    ui.BuildUI(["Linux Rootfs"], json_mode=True) as u:
                u.start_phase("Linux Rootfs")
                with self.assertRaises(SystemExit):
                    buildroot._package_dirs("src", "out", [], {"PATH": tmp}, ["foo"])
        self.assertIn("real error", err.getvalue())
        self.assertNotRegex(err.getvalue(), "HIDDEN|FAKE|END")

    def test_brmake_interrupt_during_wait_terminates_process_group(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = os.path.join(tmp, "br-src")
            out = os.path.join(tmp, "out")
            os.makedirs(os.path.join(src, "utils"))
            os.makedirs(out)
            ws = SimpleNamespace(
                ove_dir=tmp, workspace_dir=tmp, build_dir=tmp,
                config={"CONFIG_OVE_LINUX": True},
            )
            fake_proc = mock.MagicMock()
            fake_proc.__enter__.return_value = fake_proc
            fake_proc.__exit__.return_value = False
            fake_proc.stdout = iter([])
            fake_proc.wait.side_effect = KeyboardInterrupt()
            with mock.patch.object(buildroot, "_output", return_value=out), \
                    mock.patch.object(buildroot, "_setup", return_value=("a" * 40, src, "d", [], dict(os.environ))), \
                    mock.patch.object(buildroot, "_configure", return_value=[]), \
                    mock.patch.object(buildroot, "_layers", return_value={}), \
                    mock.patch.object(build, "_check_config_landed"), \
                    mock.patch.object(utils.subprocess, "Popen", return_value=fake_proc), \
                    mock.patch.object(utils, "terminate_process_group") as term:
                with self.assertRaises(KeyboardInterrupt):
                    buildroot.ensure_rootfs(ws, force=True)
            term.assert_called_once_with(fake_proc)

    def test_buildroot_failure_ignores_stale_br_log(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = os.path.join(tmp, "br-src")
            out = os.path.join(tmp, "out")
            os.makedirs(os.path.join(src, "utils"))
            os.makedirs(out)
            # Write .ove-build matching sha so _locked() preserves out/ and
            # br.log, genuinely exercising log_offset slicing.
            with open(os.path.join(out, ".ove-build"), "w") as f:
                f.write("a" * 40)
            log_path = os.path.join(out, "br.log")
            with open(log_path, "w") as f:
                f.write("STALE-PREVIOUS-ERROR\n")
            brmake = os.path.join(src, "utils", "brmake")
            with open(brmake, "wb") as f:
                f.write(
                    b"#!/bin/sh\n"
                    b"echo '>>> fake.c:1: warning: FAKE'\n"
                    b"printf '" + _RAW_DCS + b"' >> br.log\n"
                    b"printf 'CURRENT-BR-LOG-ERROR\\n' >> br.log\n"
                    b"echo CURRENT-FAILURE >&2\n"
                    b"exit 1\n"
                )
            os.chmod(brmake, 0o755)
            ws = SimpleNamespace(
                ove_dir=tmp, workspace_dir=tmp, build_dir=tmp,
                config={"CONFIG_OVE_LINUX": True},
            )
            buf = io.StringIO()
            with _pin_size(), \
                    mock.patch.object(buildroot, "_output", return_value=out), \
                    mock.patch.object(buildroot, "_setup", return_value=("a" * 40, src, "d", [], dict(os.environ))), \
                    mock.patch.object(buildroot, "_configure", return_value=[]), \
                    mock.patch.object(buildroot, "_layers", return_value={}), \
                    mock.patch.object(build, "_check_config_landed"):
                with ui.BuildUI(["Linux Rootfs"], stream=buf) as u:
                    u.start_phase("Linux Rootfs", "test")
                    with self.assertRaises(SystemExit):
                        buildroot.ensure_rootfs(ws, force=True)
                err = io.StringIO()
                with contextlib.redirect_stderr(err), ui.BuildUI(["Linux Rootfs"], json_mode=True) as u:
                    u.start_phase("Linux Rootfs", "test")
                    with self.assertRaises(SystemExit):
                        buildroot.ensure_rootfs(ws, force=True)
                self.assertNotIn("fake.c", err.getvalue())
            rendered = buf.getvalue()
            self.assertIn("real error", rendered)
            self.assertNotRegex(rendered, "HIDDEN|foo.c|END")
            self.assertIn("CURRENT-BR-LOG-ERROR", rendered)
            self.assertNotIn("STALE-PREVIOUS-ERROR", rendered)


class DownloadDedupeTest(unittest.TestCase):
    def test_linux_freertos_calls_lvgl_exactly_once(self):
        with tempfile.TemporaryDirectory() as tmp:
            ws = SimpleNamespace(
                ove_dir=tmp,
                dl_dir=os.path.join(tmp, "dl"),
                ws_dl_dir=os.path.join(tmp, "ws", "dl"),
                build_dir=os.path.join(tmp, "ws", "build"),
                workspace_dir=os.path.join(tmp, "ws"),
                toolchains_dir=os.path.join(tmp, "tc"),
                config={
                    "CONFIG_OVE_RTOS_FREERTOS": True,
                    "CONFIG_OVE_BOARD_QEMU_MPS2_AN500": True,
                    "CONFIG_OVE_LINUX": True,
                },
                require_config=lambda: None,
            )
            manifest = {
                "rtos": {"freertos": {"kernel": {"url": "u", "version": "v1"}}},
                "libraries": {"lvgl": {"url": "u", "version": "v9"}},
            }
            with mock.patch.object(download, "load_manifest", return_value=manifest), \
                    mock.patch.object(download, "warn_if_dirty"), \
                    mock.patch.object(download, "download_picolibc", return_value=True), \
                    mock.patch.object(download, "git_clone", return_value=True), \
                    mock.patch.object(download, "download_lvgl", return_value=True) as d_lvgl, \
                    mock.patch.object(download, "download_lxp", return_value=True) as d_lxp, \
                    mock.patch.object(download, "download_buildroot", return_value=True) as d_br:
                download.download_all(ws)

            d_lvgl.assert_called_once()
            d_lxp.assert_called_once()
            d_br.assert_called_once()


if __name__ == "__main__":
    unittest.main()

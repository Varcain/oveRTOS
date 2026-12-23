# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Zero-dependency terminal UI for build pipelines.

Renders a compact checklist/tree of build phases above a BitBake-style
2-line sticky footer (overall pipeline progress + active sub-task) on
interactive TTYs, while automatically degrading to plain linear output
in CI, pipes, TERM=dumb, narrow terminals, --quiet, or --json runs.
"""

from __future__ import annotations

import io
import logging
import os
import re
import select
import shutil
import sys
import threading
import time
import unicodedata
from dataclasses import dataclass

from .workspace import get_bool

_ANSI_RE = re.compile(
    r"(?:\x1b\[|\x9b)[\x30-\x3f]*[\x20-\x2f]*[\x40-\x7e]"
    r"|(?:\x1b\]|\x9d)[^\x07\x1b\x9c]*(?:\x07|\x1b\\|\x9c)"
    r"|(?:\x1b[PX^_]|[\x90\x98\x9e\x9f])[^\x1b\x9c]*(?:\x1b\\|\x9c)"
)
_CTRL_STR_OPEN_RE = re.compile(r"\x1b[\]PX^_]|[\x90\x98\x9d\x9e\x9f]")
_OSC_TERM_RE = re.compile(r"\x07|\x1b\\|\x9c")
_ST_TERM_RE = re.compile(r"\x1b\\|\x9c")
_CTRL_RE = re.compile(r"[\x00-\x1f\x7f-\x9f]+")
_CMAKE_PCT_RE = re.compile(r"^\[\s*(\d+)%\]\s+(.+)$")
_NINJA_STEP_RE = re.compile(r"^\[(\d+)/(\d+)\]\s+(.+)$")
_BUILDROOT_STEP_RE = re.compile(r"^(?:\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d+)?(?:Z|[+-](?:[01]\d|2[0-3]):?[0-5]\d)?\s+)?>>>\s+(.+)$")
_CARGO_STEP_RE = re.compile(
    r"^\s*(Compiling|Checking|Downloading|Building|Linking|Finished)\s+(.+)$"
)
_CMAKE_NOTE_RE = re.compile(r"^--\s+(.+)$")

_CC_WARN_RE = re.compile(r"^(.+?:\d+(?::\d+)?:\s+warning:\s+.+)$")
_RUST_WARN_RE = re.compile(r"^warning(?:\[[^\]]+\])?:\s+(.+)$")
_RUST_WARN_SUMMARY_RE = re.compile(
    r"^(?:\d+\s+warnings?\s+emitted|"
    r"`[^`]+`.*generated\s+\d+\s+warnings?(?:\s*\(.*\))?)$"
)
_CMAKE_WARN_RE = re.compile(
    r"^CMake Warning(?:\s+\(dev\))?(?:\s+at\s+([^:]+:\d+[^:]*))?:\s*(.*)$"
)

_UNICODE_GLYPHS = {
    "ok": "✓",
    "active": "●",
    "pending": "○",
    "fail": "✗",
    "warn": "⚠",
    "fill": "█",
    "empty": "░",
    "branch": "└─ ",
    "pipe": "│",
    "dot": "·",
    "ellipsis": "…",
    "spinner": ("⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"),
}
_ASCII_GLYPHS = {
    "ok": "+",
    "active": "*",
    "pending": "-",
    "fail": "x",
    "warn": "!",
    "fill": "#",
    "empty": ".",
    "branch": "|- ",
    "pipe": "|",
    "dot": "|",
    "ellipsis": "...",
    "spinner": ("|", "/", "-", "\\"),
}

_ui_stack: list[BuildUI] = []
_ui_stack_lock = threading.Lock()


def current_ui() -> BuildUI | None:
    """Return the active BuildUI instance, if any."""
    with _ui_stack_lock:
        return _ui_stack[-1] if _ui_stack else None


@dataclass(frozen=True)
class ProgressUpdate:
    """Parsed progress information from a build tool line."""

    text: str
    pct: int | None = None
    count: str | None = None
    is_milestone: bool = False


_STREAM_BYTES = {
    0xDC00 + b: b if b < 0xA0 else 0xFFFD for b in range(0x80, 0x100)
}


def decode_stream_bytes(data: bytes) -> str:
    """Preserve raw C1 controls for filtering when decoding UTF-8 output."""
    return data.decode("utf-8", errors="surrogateescape").translate(_STREAM_BYTES)


def strip_ansi(text: str) -> str:
    """Remove ANSI/C1 escape sequences from text."""
    return AnsiStreamFilter().feed(text)


def _strip_csi(text: str) -> str:
    return _ANSI_RE.sub("", text)


class AnsiStreamFilter:
    """Strip single- and multi-line ANSI/C1 control strings across streamed lines."""

    def __init__(self) -> None:
        self._mode: str | None = None

    def reset(self) -> None:
        self._mode = None

    def feed(self, text: str) -> str:
        out: list[str] = []
        pos = 0
        n = len(text)
        while pos < n:
            if self._mode is not None:
                term_re = _OSC_TERM_RE if self._mode == "osc" else _ST_TERM_RE
                m = term_re.search(text, pos)
                if m is None:
                    break
                self._mode = None
                pos = m.end()
                continue
            m = _CTRL_STR_OPEN_RE.search(text, pos)
            if m is None:
                out.append(_strip_csi(text[pos:]))
                break
            out.append(_strip_csi(text[pos:m.start()]))
            self._mode = "osc" if m.group(0) in ("\x1b]", "\x9d") else "st"
            pos = m.end()
        return "".join(out)


def _sanitize_inline(text: str) -> str:
    """Collapse control chars/CR/LF/tabs so a single live line never breaks."""
    if "\r" in text:
        parts = [p for p in text.split("\r") if p.strip()]
        text = parts[-1] if parts else ""
    return _CTRL_RE.sub(" ", text).strip()


def sanitize_text(text: str) -> str:
    """Strip ANSI/C1 escapes and control characters from *text*."""
    if not text:
        return ""
    stripped = AnsiStreamFilter().feed(text)
    out: list[str] = []
    for line in stripped.splitlines():
        if "\r" in line:
            parts = [p for p in line.split("\r") if p.strip()]
            line = parts[-1] if parts else ""
        out.append(_CTRL_RE.sub(" ", line).rstrip())
    return "\n".join(out)


def _encode_safe(stream, text: str) -> str:
    """Replace characters that *stream*'s encoding cannot represent."""
    enc = getattr(stream, "encoding", None)
    if not isinstance(enc, str) or not enc:
        return text
    try:
        text.encode(enc)
        return text
    except LookupError:
        return text
    except UnicodeEncodeError:
        return text.encode(enc, errors="replace").decode(enc)


def _write_stderr(text: str) -> bool:
    if sys.stderr is None:
        return False
    try:
        sys.stderr.write(_encode_safe(sys.stderr, text))
        sys.stderr.flush()
        return True
    except OSError:
        silence_broken_stderr()
        return False


def write_stdout_safe(text: str) -> None:
    """Write *text* to stdout replacing characters unencodable by the stream."""
    if sys.stdout is None:
        return
    sys.stdout.write(_encode_safe(sys.stdout, text))
    sys.stdout.flush()


def ensure_open_stdio_fds() -> None:
    """Keep subprocess pipes from reusing a closed stdout or stderr fd."""
    for fd in (1, 2):
        try:
            os.fstat(fd)
        except OSError:
            devnull = os.open(os.devnull, os.O_WRONLY)
            if devnull != fd:
                try:
                    os.dup2(devnull, fd)
                finally:
                    os.close(devnull)
            os.set_inheritable(fd, True)


def stdio_pipe_broken() -> bool:
    for stream in (sys.stdout, sys.stderr):
        if stream is None:
            continue
        try:
            poller = select.poll()
            poller.register(stream.fileno(), select.POLLERR)
            if any(ev & select.POLLERR for _, ev in poller.poll(0)):
                return True
        except (AttributeError, OSError, ValueError):
            pass
        try:
            stream.flush()
        except BrokenPipeError:
            return True
        except (OSError, ValueError):
            pass
    return False


def silence_broken_stream(stream) -> None:
    """Redirect a broken stdio fd to /dev/null to avoid shutdown exit 120."""
    if stream is None:
        return
    try:
        fd = stream.fileno()
        devnull = os.open(os.devnull, os.O_WRONLY)
        if devnull != fd:
            try:
                os.dup2(devnull, fd)
            finally:
                os.close(devnull)
        os.set_inheritable(fd, True)
        stream.flush()
    except (OSError, ValueError, io.UnsupportedOperation):
        pass


def silence_broken_stdout() -> None:
    """Redirect a broken stdout fd to /dev/null to avoid shutdown exit 120."""
    silence_broken_stream(sys.stdout)


def silence_broken_stderr() -> None:
    """Redirect a broken stderr fd to /dev/null to avoid shutdown exit 120."""
    silence_broken_stream(sys.stderr)


def parse_progress_line(line: str) -> ProgressUpdate | None:
    """Extract progress info from CMake, Ninja/West/Meson, Buildroot, or Cargo."""
    clean = _sanitize_inline(strip_ansi(line))
    if not clean:
        return None

    m = _CMAKE_PCT_RE.match(clean)
    if m:
        pct = max(0, min(100, int(m.group(1))))
        return ProgressUpdate(text=m.group(2).strip(), pct=pct)

    m = _NINJA_STEP_RE.match(clean)
    if m:
        cur, total = int(m.group(1)), int(m.group(2))
        pct = max(0, min(100, (cur * 100) // total)) if total > 0 else None
        return ProgressUpdate(
            text=m.group(3).strip(), pct=pct, count=f"{cur}/{total}"
        )

    m = _BUILDROOT_STEP_RE.match(clean)
    if m:
        return ProgressUpdate(text=m.group(1).strip(), is_milestone=True)

    m = _CARGO_STEP_RE.match(clean)
    if m:
        return ProgressUpdate(text=f"{m.group(1)} {m.group(2).strip()}")

    m = _CMAKE_NOTE_RE.match(clean)
    if m:
        return ProgressUpdate(text=m.group(1).strip())

    return None


def _cmake_warning_header(clean: str) -> tuple[str, str] | None:
    """Parse a CMake Warning header into (prefix, inline_message)."""
    m = _CMAKE_WARN_RE.match(clean)
    if not m:
        return None
    loc, rest = m.group(1), m.group(2).strip()
    prefix = f"CMake ({loc})" if loc else "CMake"
    return prefix, rest


def extract_warning(line: str, ove_dir: str | None = None) -> str | None:
    """Return a concise warning string if *line* is a compiler/CMake warning."""
    clean = _sanitize_inline(strip_ansi(line))
    if not clean:
        return None

    msg = None
    m = _CC_WARN_RE.match(clean)
    if m:
        msg = m.group(1)
    else:
        m = _RUST_WARN_RE.match(clean)
        if m and not _RUST_WARN_SUMMARY_RE.match(m.group(1).strip()):
            msg = clean
        else:
            cm = _cmake_warning_header(clean)
            if cm is not None:
                prefix, rest = cm
                msg = f"{prefix}: {rest}" if rest else f"{prefix} warning"

    if msg and ove_dir:
        prefix = os.path.abspath(ove_dir).rstrip(os.sep) + os.sep
        if msg.startswith(prefix):
            msg = msg[len(prefix):]
    return msg


def format_duration(seconds: float) -> str:
    """Format elapsed seconds for checklist rows (e.g. 0.2s, 14.6s, 1m 12s)."""
    if seconds < 60.0:
        return f"{seconds:.1f}s"
    mins, secs = divmod(int(seconds), 60)
    return f"{mins}m {secs:02d}s"


def format_clock(seconds: float) -> str:
    """Format elapsed seconds as MM:SS for the sticky footer."""
    mins, secs = divmod(max(0, int(seconds)), 60)
    return f"{mins:02d}:{secs:02d}"


def format_size(num_bytes: int) -> str:
    """Format byte counts concisely (B, KiB, MiB)."""
    if num_bytes < 1024:
        return f"{num_bytes} B"
    if num_bytes < 1024 * 1024:
        return f"{num_bytes / 1024:.0f} KiB"
    return f"{num_bytes / (1024 * 1024):.1f} MiB"


def rel_path(path: str, base: str | None) -> str:
    """Return *path* relative to *base* when it sits inside *base*."""
    if not base:
        return path
    try:
        rel = os.path.relpath(os.path.abspath(path), os.path.abspath(base))
    except ValueError:
        return path
    if rel == ".." or rel.startswith(".." + os.sep):
        return path
    return rel


def target_header(ws) -> tuple[str, list[str]]:
    """Return (title, tags) describing the active workspace target."""
    board = getattr(ws, "board_name", None) or ""
    rtos = getattr(ws, "rtos", None) or ""
    app_dir = getattr(ws, "app_dir", None)
    app = getattr(ws, "app_name", None) or (
        os.path.basename(app_dir) if app_dir else ""
    )
    parts = [p for p in (board, rtos, app) if p]
    title = " / ".join(parts) or "workspace"

    cfg = getattr(ws, "config", None) or {}
    tags: list[str] = []
    if rtos == "freertos":
        abi = getattr(ws, "arm_float_abi", None)
        if abi:
            tags.append(abi)
    guest_abi = getattr(ws, "linux_guest_float_abi", None)
    if guest_abi:
        tags.append(f"guest-{guest_abi}")
    if get_bool(cfg, "CONFIG_OVE_ZERO_HEAP"):
        tags.append("zero-heap")
    if get_bool(cfg, "CONFIG_OVE_LINUX"):
        tags.append("linux")
    if get_bool(cfg, "CONFIG_OVE_SIM_WEB"):
        tags.append("web")
    lang = getattr(ws, "app_lang", None)
    if lang and lang != "c":
        tags.append("c++" if lang == "cpp" else lang)
    return title, tags


class _Style:
    """Minimal ANSI color helper (no-op when color is disabled)."""

    def __init__(self, enabled: bool):
        self.enabled = enabled

    def _wrap(self, code: str, text: str) -> str:
        if not self.enabled or not text:
            return text
        return f"\x1b[{code}m{text}\x1b[0m"

    def bold(self, text: str) -> str:
        return self._wrap("1", text)

    def dim(self, text: str) -> str:
        return self._wrap("2", text)

    def red(self, text: str) -> str:
        return self._wrap("31", text)

    def green(self, text: str) -> str:
        return self._wrap("32", text)

    def yellow(self, text: str) -> str:
        return self._wrap("33", text)

    def cyan(self, text: str) -> str:
        return self._wrap("36", text)


def _char_width(ch: str) -> int:
    """Return terminal display cell width (0, 1, or 2) for a character."""
    if unicodedata.combining(ch):
        return 0
    if unicodedata.east_asian_width(ch) in ("W", "F"):
        return 2
    return 1


def _display_width(text: str) -> int:
    """Return terminal display cell width of *text* ignoring ANSI escapes."""
    return sum(_char_width(ch) for ch in strip_ansi(text))


def _truncate_visible(
    text: str, max_cols: int, ellipsis: str = "…"
) -> str:
    """Truncate *text* to at most *max_cols* display cells, preserving ANSI."""
    if max_cols <= 0:
        return ""
    if _display_width(text) <= max_cols:
        return text
    ell_w = _display_width(ellipsis)
    if max_cols <= ell_w:
        return ellipsis[:max_cols]
    limit = max_cols - ell_w
    out: list[str] = []
    seen = 0
    i = 0
    has_ansi = False
    n = len(text)
    while i < n:
        if text[i] == "\x1b":
            m = _ANSI_RE.match(text, i)
            if m:
                out.append(m.group(0))
                has_ansi = True
                i = m.end()
                continue
        cw = _char_width(text[i])
        if seen + cw > limit:
            break
        out.append(text[i])
        seen += cw
        i += 1
    out.append(ellipsis)
    if has_ansi:
        out.append("\x1b[0m")
    return "".join(out)


def _align_row(
    left: str, right: str, width: int, ellipsis: str = "…"
) -> str:
    """Join *left* and right-aligned *right* within *width* display cells."""
    rlen = _display_width(right)
    if not right:
        return _truncate_visible(left, width, ellipsis)
    avail = width - rlen - 2
    if avail <= 4:
        return _truncate_visible(left, width, ellipsis)
    left_fit = _truncate_visible(left, avail, ellipsis)
    llen = _display_width(left_fit)
    gap = max(2, width - llen - rlen)
    return f"{left_fit}{' ' * gap}{right}"


def _format_multiline(
    first_prefix: str, cont_prefix: str, text: str, style_fn=None
) -> str:
    """Prefix first and continuation lines of a potentially multiline message."""
    parts = text.splitlines() or [""]
    fmt = style_fn if style_fn is not None else (lambda s: s)
    out = [first_prefix + fmt(parts[0])]
    for extra in parts[1:]:
        out.append(cont_prefix + fmt(extra))
    return "\n".join(out)


def _supports_unicode(stream) -> bool:
    enc = getattr(stream, "encoding", None)
    if not isinstance(enc, str) or not enc:
        enc = "utf-8"
    try:
        "✓●○✗⚠█░└─…⠋".encode(enc)
        return True
    except (UnicodeEncodeError, LookupError):
        return False


class BuildUI:
    """Checklist + BitBake-style 2-line sticky footer for ove build pipelines."""

    def __init__(
        self,
        phases: list[str],
        *,
        title: str | None = None,
        tags: list[str] | None = None,
        verbose: bool = False,
        quiet: bool = False,
        json_mode: bool = False,
        stream=None,
        ove_dir: str | None = None,
    ):
        self.phases = [_sanitize_inline(strip_ansi(p)) for p in phases]
        self.title = (
            _sanitize_inline(strip_ansi(title)) if title else None
        )
        self.tags = [
            t for t in (_sanitize_inline(strip_ansi(tag)) for tag in (tags or []))
            if t
        ]
        self.verbose = verbose or os.environ.get("OVE_VERBOSE") == "1"
        self.quiet = quiet
        self.json_mode = json_mode
        self._diag_to_stderr = self.json_mode or self.quiet or (
            stream is None and sys.__stdout__ is None
        )
        self.stream = stream if stream is not None else sys.stdout
        self.ove_dir = ove_dir
        self._g = (
            _UNICODE_GLYPHS if _supports_unicode(self.stream) else _ASCII_GLYPHS
        )

        self.enabled = not self.quiet and not self.json_mode
        is_tty = bool(getattr(self.stream, "isatty", lambda: False)())
        dumb = os.environ.get("TERM") == "dumb"
        in_ci = bool(os.environ.get("CI"))
        self._tty_capable = self.enabled and is_tty and not dumb and not in_ci
        self._live_capable = self._tty_capable and not self.verbose
        self._color_capable = self._tty_capable and not os.environ.get("NO_COLOR")
        narrow = self._raw_cols() < 20
        self.interactive = self._tty_capable and not narrow
        self.live = self._live_capable and not narrow
        self.color = self._color_capable and not narrow
        self.style = _Style(self.color)

        self._lock = threading.RLock()
        self._start_time = time.monotonic()
        self._phase_idx: int | None = None
        self._phase_start = 0.0
        self._phase_detail = ""
        self._header_committed = False
        self._phase_warnings: list[str] = []
        self._phase_events: list[tuple[str, str]] = []
        self._flushed_events = 0
        self._unflushed_line_count = 0
        self._pending_cmake_prefix: str | None = None
        self._pending_cmake_lines: list[str] = []
        self._stream_filter = AnsiStreamFilter()
        self._completed: set[int] = set()

        self._task_text = ""
        self._task_pct: int | None = None
        self._task_count: str | None = None
        self._live_lines = 0
        self._last_draw = 0.0
        self._spin_idx = 0
        self._stop_event = threading.Event()
        self._ticker: threading.Thread | None = None
        self._col_width = max((len(p) for p in self.phases), default=10) + 2
        self._broken_pipe = False
        self._suspended = False
        self._parent: BuildUI | None = None
        self._entered = False
        self._closed = False

    def __enter__(self) -> BuildUI:
        with _ui_stack_lock:
            parent = _ui_stack[-1] if _ui_stack else None
            if parent is not None:
                with parent._lock:
                    parent._suspended = True
                    parent._sync_width_style()
                    parent._clear_live()
                self._parent = parent
                self.live = False
            _ui_stack.append(self)
        try:
            if self.enabled and self.title:
                tag_str = f"  ({', '.join(self.tags)})" if self.tags else ""
                header = (
                    f"{self.style.bold(self.style.cyan('oveRTOS'))}  "
                    f"{self.style.bold(self.title)}"
                    f"{self.style.dim(tag_str)}"
                )
                self._write_line(header)
            with self._lock:
                self._entered = True
                self._start_ticker()
        except BaseException:
            try:
                self.close()
            finally:
                self._detach_stack()
            raise
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        try:
            with self._lock:
                self._flush_pending_cmake_warn()
            failed = (
                exc_type is not None
                and exc_type is not BrokenPipeError
                and not (
                    exc_type is SystemExit
                    and getattr(exc, "code", 0) in (0, None)
                )
            )
            if failed and self._phase_idx is not None and self.enabled:
                reason = (
                    "interrupted" if exc_type is KeyboardInterrupt else "failed"
                )
                self.fail_phase(reason)
        finally:
            try:
                self.close()
            finally:
                self._detach_stack()

    def _detach_stack(self) -> None:
        parent = self._parent
        self._parent = None
        with _ui_stack_lock:
            for i in range(len(_ui_stack) - 1, -1, -1):
                if _ui_stack[i] is self:
                    _ui_stack.pop(i)
                    break
        if parent is not None:
            with parent._lock:
                parent._suspended = False
                if parent._phase_idx is not None:
                    parent._render_live(force=True)

    def close(self) -> None:
        """Stop ticker thread and clear any transient sticky footer."""
        with self._lock:
            if self._closed:
                return
            self._closed = True
            self._stop_event.set()
            ticker = self._ticker
            self._ticker = None
        if ticker is not None and ticker.is_alive():
            ticker.join(timeout=1.0)
        with self._lock:
            self._sync_width_style()
            self._flush_pending_cmake_warn()
            self._flush_phase_events()
            self._clear_live()

    def _raw_size(self) -> tuple[int, int]:
        try:
            fileno = getattr(self.stream, "fileno", None)
            if callable(fileno):
                size = os.get_terminal_size(fileno())
                return size.columns, size.lines or 24
        except (OSError, ValueError, io.UnsupportedOperation):
            pass
        try:
            size = shutil.get_terminal_size(fallback=(100, 24))
            return size.columns, size.lines or 24
        except OSError:
            return 100, 24

    def _raw_cols(self) -> int:
        return self._raw_size()[0]

    def _raw_rows(self) -> int:
        return self._raw_size()[1]

    def _start_ticker(self) -> None:
        if (self.live and self._entered and not self._closed
                and not self._broken_pipe and not self._suspended
                and self._ticker is None):
            ticker = threading.Thread(
                target=self._tick_loop, name="ove-ui-ticker", daemon=True
            )
            ticker.start()
            self._ticker = ticker

    def _sync_width_style(self) -> bool:
        narrow = self._raw_cols() < 20
        self.interactive = self._tty_capable and not narrow
        self.live = self._live_capable and self._parent is None and not narrow
        self.color = self._color_capable and not narrow
        self.style.enabled = self.color
        if narrow:
            self._live_lines = 0
        else:
            self._start_ticker()
        return narrow

    def _width(self) -> int:
        cols = self._raw_cols()
        return max(1, min(cols, 120) - 1)

    def _write(self, text: str) -> bool:
        if self._broken_pipe or self.stream is None:
            return False
        try:
            self.stream.write(_encode_safe(self.stream, text))
            self.stream.flush()
            return True
        except BrokenPipeError:
            self._broken_pipe = True
            self._stop_event.set()
            if self.stream is sys.stdout:
                silence_broken_stdout()
            return False

    def _write_line(self, text: str) -> bool:
        return self._write(text + "\n")

    def _clear_live(self) -> None:
        if self._live_lines > 0:
            self._write(f"\x1b[{self._live_lines}A\r\x1b[J")
            self._live_lines = 0

    def _tick_loop(self) -> None:
        spinner = self._g["spinner"]
        while not self._stop_event.wait(0.4):
            with self._lock:
                if (
                    self._phase_idx is not None
                    and not self._closed
                    and not self._broken_pipe
                    and not self._suspended
                ):
                    self._spin_idx = (self._spin_idx + 1) % len(spinner)
                    self._render_live(force=True)

    def _format_phase_event(self, kind: str, clean: str) -> str:
        br = self._g["branch"]
        if kind == "warn":
            lead = f"{br}{self._g['warn']} "
            return _format_multiline(
                f"    {self.style.yellow(lead)}",
                f"    {self.style.yellow(' ' * len(lead))}",
                clean,
                self.style.yellow,
            )
        if kind == "error":
            lead = f"{br}{self._g['fail']} "
            return _format_multiline(
                f"    {self.style.red(lead)}",
                f"    {self.style.red(' ' * len(lead))}",
                clean,
                self.style.red,
            )
        return _format_multiline(
            f"    {self.style.dim(br)}",
            f"    {self.style.dim(' ' * len(br))}",
            clean,
            self.style.dim,
        )

    def _flush_phase_events(self) -> None:
        """Commit the active phase header and flush pending live events."""
        if (
            not self.enabled
            or self._phase_idx is None
            or self._flushed_events >= len(self._phase_events)
        ):
            return
        self._commit_active_header()
        self._clear_live()
        for ev_kind, ev_text in self._phase_events[self._flushed_events:]:
            self._write_line(self._format_phase_event(ev_kind, ev_text))
        self._flushed_events = len(self._phase_events)
        self._unflushed_line_count = 0

    def _record_phase_event(self, kind: str, clean: str) -> None:
        self._phase_events.append((kind, clean))
        self._unflushed_line_count += len(clean.splitlines()) or 1
        if self.live and not self._header_committed:
            self._render_live(force=True)
            return
        self._flush_phase_events()
        if self.live:
            self._render_live(force=True)

    def _commit_active_header(self) -> None:
        """Promote the active phase header to permanent scrollback once."""
        if not self.enabled or self._phase_idx is None or self._header_committed:
            return
        self._clear_live()
        name = self.phases[self._phase_idx]
        pad = name.ljust(self._col_width)
        self._write_line(
            f"  {self.style.cyan(self._g['active'])} "
            f"{self.style.bold(pad)}{self._phase_detail}"
        )
        self._header_committed = True

    def _render_live(self, *, force: bool = False) -> None:
        self._sync_width_style()
        if (
            not self.live
            or self._closed
            or self._broken_pipe
            or self._suspended
            or self._phase_idx is None
        ):
            return
        now = time.monotonic()
        if not force and (now - self._last_draw) < 0.08:
            return
        self._last_draw = now
        self._clear_live()

        w = self._width()
        ell = self._g["ellipsis"]
        lines: list[str] = []

        idx = self._phase_idx
        name = self.phases[idx]
        if not self._header_committed:
            pad = name.ljust(self._col_width)
            spinner = self._g["spinner"]
            spin = spinner[self._spin_idx % len(spinner)]
            active_left = (
                f"  {self.style.cyan(spin)} {self.style.bold(pad)}"
                f"{self._phase_detail}"
            )
            lines.append(_truncate_visible(active_left, w, ell))
            total_event_lines = self._unflushed_line_count
            if total_event_lines > 0:
                fixed_lines = 1 + (len(self.phases) - idx - 1) + 3
                max_event_lines = max(
                    0, min(self._raw_rows() - fixed_lines - 1, 8)
                )
                if max_event_lines > 0:
                    start = max(
                        self._flushed_events,
                        len(self._phase_events) - max_event_lines,
                    )
                    tail_lines = [
                        ln
                        for kind, text in self._phase_events[start:]
                        for ln in self._format_phase_event(kind, text).splitlines()
                    ]
                    if total_event_lines > max_event_lines:
                        if max_event_lines >= 2:
                            keep = max_event_lines - 1
                            hidden = total_event_lines - keep
                            br = self._g["branch"]
                            more = (
                                f"    {self.style.dim(f'{br}{ell} (+{hidden} earlier)')}"
                            )
                            lines.append(_truncate_visible(more, w, ell))
                            shown = tail_lines[-keep:]
                        else:
                            shown = tail_lines[-1:]
                    else:
                        shown = tail_lines
                    lines.extend(
                        _truncate_visible(ln, w, ell) for ln in shown
                    )

        for p_idx in range(idx + 1, len(self.phases)):
            p_pad = self.phases[p_idx].ljust(self._col_width)
            lines.append(
                _truncate_visible(
                    f"  {self.style.dim(self._g['pending'] + ' ' + p_pad + 'pending')}",
                    w,
                    ell,
                )
            )

        # BitBake-style 2-line sticky footer
        lines.append("")
        total = max(1, len(self.phases))
        done_frac = len(self._completed) / total
        sub_frac = ((self._task_pct or 0) / 100.0) / total
        overall = min(1.0, done_frac + sub_frac)
        bar_w = 20
        filled = int(round(overall * bar_w))
        bar = (
            self.style.cyan(self._g["fill"] * filled)
            + self.style.dim(self._g["empty"] * (bar_w - filled))
        )
        phase_label = (
            f"{name} ({self._phase_detail})" if self._phase_detail else name
        )
        clock = self.style.dim(format_clock(now - self._start_time))
        line1_left = (
            f"{self.style.bold('Pipeline')}  [{idx + 1}/{total}] {bar}  "
            f"{self.style.bold(phase_label)}"
        )
        lines.append(_align_row(line1_left, clock, w, ell))

        if self._task_text:
            if self._task_pct is not None and self._task_count:
                badge = f"[{self._task_pct:3d}% {self._task_count}] "
            elif self._task_pct is not None:
                badge = f"[{self._task_pct:3d}%] "
            else:
                badge = ""
            line2 = (
                f"{self.style.dim('Running')}   "
                f"{self.style.cyan(badge)}{self._task_text}"
            )
        else:
            line2 = (
                f"{self.style.dim('Running')}   "
                f"{self.style.dim(name + ell)}"
            )
        lines.append(_truncate_visible(line2, w, ell))

        if self._write("\n".join(lines) + "\n"):
            self._live_lines = len(lines)

    def set_remaining_phases(self, phases: list[str]) -> None:
        """Refresh upcoming phases while keeping completed and active phases."""
        with self._lock:
            kept = [
                i for i in range(len(self.phases))
                if i in self._completed or i == self._phase_idx
            ]
            self._completed = {j for j, i in enumerate(kept) if i in self._completed}
            if self._phase_idx is not None:
                self._phase_idx = kept.index(self._phase_idx)
            self.phases = [self.phases[i] for i in kept]
            for phase in phases:
                name = _sanitize_inline(strip_ansi(phase))
                if name and name not in self.phases:
                    self.phases.append(name)
            self._col_width = max((len(p) for p in self.phases), default=10) + 2

    def start_phase(self, name: str, detail: str = "") -> None:
        """Begin a named pipeline phase."""
        clean_name = _sanitize_inline(strip_ansi(name))
        with self._lock:
            self._sync_width_style()
            self._flush_pending_cmake_warn()
            self._flush_phase_events()
            if clean_name in self.phases:
                idx = self.phases.index(clean_name)
            else:
                idx = len(self.phases)
                self.phases.append(clean_name)
                self._col_width = max(self._col_width, len(clean_name) + 2)
            self._phase_idx = idx
            self._phase_start = time.monotonic()
            self._phase_detail = _sanitize_inline(strip_ansi(detail))
            self._header_committed = False
            self._phase_warnings = []
            self._phase_events = []
            self._flushed_events = 0
            self._unflushed_line_count = 0
            self._pending_cmake_prefix = None
            self._pending_cmake_lines = []
            self._stream_filter.reset()
            self._task_text = ""
            self._task_pct = None
            self._task_count = None

            if not self.enabled:
                return
            if self.verbose:
                self._commit_active_header()
            else:
                self._render_live(force=True)

    def set_task(
        self,
        text: str,
        *,
        pct: int | None = None,
        count: str | None = None,
    ) -> None:
        """Update the active sub-task displayed in the bottom Running line."""
        with self._lock:
            self._task_text = _sanitize_inline(strip_ansi(text))
            self._task_pct = max(0, min(100, pct)) if pct is not None else None
            self._task_count = (
                _sanitize_inline(strip_ansi(count))
                if count is not None else None
            )
            self._render_live()

    def note(self, message: str) -> None:
        """Record an informational line under the active phase (or scrollback)."""
        clean = sanitize_text(message)
        with self._lock:
            self._sync_width_style()
            if not self.enabled:
                return
            if self._phase_idx is not None:
                self._record_phase_event("note", clean)
            else:
                self._write_line(
                    _format_multiline("  ", "  ", clean, self.style.dim)
                )

    def warn(self, message: str) -> None:
        """Record a warning line under the active phase (or stderr)."""
        clean = sanitize_text(message)
        with self._lock:
            self._sync_width_style()
            if self._diag_to_stderr:
                _write_stderr(
                    _format_multiline("[ove] WARNING: ", "  ", clean) + "\n"
                )
                return
            w_sym = self._g["warn"]
            if self._phase_idx is not None:
                if self._phase_warnings and self._phase_warnings[-1] == clean:
                    return
                self._phase_warnings.append(clean)
                self._record_phase_event("warn", clean)
            else:
                self._clear_live()
                self._write_line(
                    _format_multiline(
                        f"  {self.style.yellow(w_sym + ' ')}",
                        "    ",
                        clean,
                        self.style.yellow,
                    )
                )

    def error(self, message: str) -> None:
        """Record an error line under the active phase (or stderr)."""
        clean = sanitize_text(message)
        with self._lock:
            self._sync_width_style()
            if self._diag_to_stderr:
                _write_stderr(
                    _format_multiline("[ove] ERROR: ", "  ", clean) + "\n"
                )
                return
            x_sym = self._g["fail"]
            if self._phase_idx is not None:
                self._record_phase_event("error", clean)
            else:
                self._clear_live()
                self._write_line(
                    _format_multiline(
                        f"  {self.style.red(x_sym + ' ')}",
                        "    ",
                        clean,
                        self.style.red,
                    )
                )

    def finish_phase(self, summary: str = "") -> None:
        """Mark the active phase complete and commit its permanent checklist row."""
        with self._lock:
            self._sync_width_style()
            self._flush_pending_cmake_warn()
            if self._phase_idx is None:
                return
            idx = self._phase_idx
            name = self.phases[idx]
            elapsed = time.monotonic() - self._phase_start
            warns = list(self._phase_warnings)
            unflushed = self._phase_events[self._flushed_events:]
            detail = (
                _sanitize_inline(strip_ansi(summary))
                if summary else self._phase_detail
            )

            self._completed.add(idx)
            self._phase_idx = None
            self._header_committed = False
            self._phase_warnings = []
            self._phase_events = []
            self._flushed_events = 0
            self._unflushed_line_count = 0
            self._stream_filter.reset()
            self._task_text = ""
            self._task_pct = None
            self._task_count = None

            if not self.enabled:
                return

            self._clear_live()
            pad = name.ljust(self._col_width)
            warn_badge = ""
            if warns:
                noun = "warning" if len(warns) == 1 else "warnings"
                warn_badge = "  " + self.style.yellow(f"({len(warns)} {noun})")
            left = (
                f"  {self.style.green(self._g['ok'])} {self.style.bold(pad)}"
                f"{detail}{warn_badge}"
            )
            dur = self.style.dim(format_duration(elapsed))
            self._write_line(
                _align_row(left, dur, self._width(), self._g["ellipsis"])
            )
            for kind, text in unflushed:
                self._write_line(self._format_phase_event(kind, text))

    def fail_phase(
        self,
        summary: str = "",
        *,
        tail: list[str] | None = None,
        log_path: str | None = None,
    ) -> None:
        """Mark the active phase failed, dumping any captured failure tail."""
        with self._lock:
            self._sync_width_style()
            self._flush_pending_cmake_warn()
            if self._phase_idx is None:
                return
            idx = self._phase_idx
            name = self.phases[idx]
            elapsed = time.monotonic() - self._phase_start
            detail = _sanitize_inline(strip_ansi(summary or self._phase_detail))
            unflushed = self._phase_events[self._flushed_events:]

            self._phase_idx = None
            self._header_committed = False
            self._phase_warnings = []
            self._phase_events = []
            self._flushed_events = 0
            self._unflushed_line_count = 0
            self._stream_filter.reset()
            self._clear_live()

            clean_tail = [
                ln.strip()
                for ln in sanitize_text("\n".join(tail or [])).splitlines()
                if ln.strip()
            ]

            if self._diag_to_stderr:
                lines = [f"[ove] ERROR: {name} failed ({detail})"]
                lines.extend(f"  {line}" for line in clean_tail)
                if log_path:
                    shown = _sanitize_inline(
                        strip_ansi(rel_path(log_path, self.ove_dir))
                    )
                    lines.append(f"  Full log: {shown}")
                _write_stderr("\n".join(lines) + "\n")
                return

            pad = name.ljust(self._col_width)
            left = (
                f"  {self.style.red(self._g['fail'])} {self.style.bold(pad)}"
                f"{self.style.red(detail)}"
            )
            dur = self.style.dim(format_duration(elapsed))
            self._write_line(
                _align_row(left, dur, self._width(), self._g["ellipsis"])
            )
            for kind, text in unflushed:
                self._write_line(self._format_phase_event(kind, text))

            pipe = self._g["pipe"]
            for line in clean_tail:
                self._write_line(f"    {self.style.dim(pipe)} {line}")
            if log_path:
                shown = _sanitize_inline(
                    strip_ansi(rel_path(log_path, self.ove_dir))
                )
                br = self._g["branch"]
                self._write_line(
                    f"    {self.style.dim(br + 'Full log: ' + shown)}"
                )

    def _flush_pending_cmake_warn(self) -> None:
        if self._pending_cmake_prefix is not None:
            prefix = self._pending_cmake_prefix
            lines = self._pending_cmake_lines
            self._pending_cmake_prefix = None
            self._pending_cmake_lines = []
            if lines:
                self.warn(f"{prefix}: " + "\n".join(lines))
            else:
                self.warn(f"{prefix} warning")

    def reset_stream_filter(self) -> None:
        with self._lock:
            self._flush_pending_cmake_warn()
            self._stream_filter.reset()

    def consume_line(
        self, raw_line: str, *, extract_warnings: bool = True, milestones_only: bool = False
    ) -> bool:
        """Process one line of subprocess output.

        Returns True when the caller should echo *raw_line* directly to stdout
        (verbose non-JSON/non-quiet mode); returns False when handled quietly.
        """
        if self.verbose and self.enabled:
            return True

        stripped_ansi = self._stream_filter.feed(raw_line)
        if extract_warnings:
            clean = _sanitize_inline(stripped_ansi)

            # Pair multiline CMake warnings, including paragraphs separated by
            # blank lines ("CMake Warning at ...:\n  line1\n\n  line2").
            if self._pending_cmake_prefix is not None:
                if not clean:
                    return False
                if (
                    stripped_ansi[:1].isspace()
                    and not _CMAKE_WARN_RE.match(clean)
                    and not _CC_WARN_RE.match(clean)
                ):
                    self._pending_cmake_lines.append(clean)
                    return False
                self._flush_pending_cmake_warn()

            cm = _cmake_warning_header(clean)
            if cm is not None:
                prefix, rest = cm
                if rest:
                    self.warn(f"{prefix}: {rest}")
                else:
                    self._pending_cmake_prefix = prefix
                    self._pending_cmake_lines = []
                return False

            warn = extract_warning(stripped_ansi, ove_dir=self.ove_dir)
            if warn:
                self.warn(warn)

        if self.json_mode or self.quiet:
            return False

        prog = parse_progress_line(stripped_ansi)
        if prog and (prog.is_milestone or not milestones_only):
            with self._lock:
                if self._live_capable and self._parent is None:
                    self.set_task(prog.text, pct=prog.pct, count=prog.count)
                if prog.is_milestone and not self.live:
                    self.note(prog.text)
        return False

    def print_summary(
        self,
        headline_parts: list[str],
        *,
        meta: list[tuple[str, str]] | None = None,
    ) -> None:
        """Emit the final build summary block after clearing any live footer."""
        with self._lock:
            self._sync_width_style()
            self._flush_pending_cmake_warn()
            self._flush_phase_events()
            self._clear_live()
            if not self.enabled:
                return
            total = format_duration(time.monotonic() - self._start_time)
            clean_parts = [
                _sanitize_inline(strip_ansi(p)) for p in headline_parts
            ]
            parts = [f"Build complete in {total}", *[p for p in clean_parts if p]]
            sep = f"  {self.style.dim(self._g['dot'])}  "
            self._write_line("")
            self._write_line(
                self.style.bold(self.style.green(parts[0]))
                + (sep + sep.join(parts[1:]) if len(parts) > 1 else "")
            )
            for key, val in meta or []:
                clean_key = _sanitize_inline(strip_ansi(key))
                clean_val = _sanitize_inline(strip_ansi(val))
                label = f"{clean_key}:".ljust(11)
                self._write_line(f"  {self.style.dim(label)}{clean_val}")


class OveLogHandler(logging.Handler):
    """Route ``ove`` logger output through BuildUI when active, else stderr."""

    def emit(self, record: logging.LogRecord) -> None:
        ui = current_ui()
        msg = record.getMessage()
        if ui is None:
            clean = sanitize_text(msg)
            _write_stderr(
                _format_multiline(f"[ove] {record.levelname}: ", "  ", clean)
                + "\n"
            )
            return
        if record.levelno >= logging.ERROR:
            ui.error(msg)
        elif record.levelno >= logging.WARNING:
            ui.warn(msg)
        elif record.levelno >= logging.INFO:
            if ui.enabled:
                ui.note(msg)
        elif ui.verbose and ui.enabled:
            ui.note(msg)

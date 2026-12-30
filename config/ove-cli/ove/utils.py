# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Shared CLI utilities."""

import contextlib
import hashlib
import logging
import os
import signal
import subprocess
import sys
import threading
import time

CARGO_CLIPPY_COMMAND = (
    "cargo", "clippy", "--all-targets", "--locked",
    "--features", "std", "--",
    "-D", "warnings",
    "-W", "clippy::pedantic",
    "-W", "clippy::nursery",
    "-A", "clippy::module-name-repetitions",
    "-A", "clippy::missing-errors-doc",
)

logger = logging.getLogger("ove")


def rev_hash(revision: str) -> str:
    """Return first 8 hex chars of SHA-256 of revision string."""
    return hashlib.sha256(revision.encode()).hexdigest()[:8]


def hash_file(path: str) -> str:
    """SHA-256 hex digest of a file's contents (chunked read)."""
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(8192), b""):
            h.update(chunk)
    return h.hexdigest()


def hashed_dir(dl_dir, base_name, revision, ws_dl_dir=None):
    """Return (hashed_path, link_path, global_link) for a versioned download.

    hashed_path:  dl/<base_name>-<hash>  (actual content)
    link_path:    <ws_dl_dir>/<base_name> or dl/<base_name> (symlink)
    global_link:  dl/<base_name> when ws_dl_dir is set (else None)
    """
    h = rev_hash(revision)
    link_dir = ws_dl_dir if ws_dl_dir else dl_dir
    global_link = (os.path.join(dl_dir, base_name)
                   if ws_dl_dir else None)
    return (os.path.join(dl_dir, f"{base_name}-{h}"),
            os.path.join(link_dir, base_name),
            global_link)


def atomic_symlink(target, link_path):
    """Atomically create or replace a symlink: `link_path` -> `target`.

    Race-safe across concurrent processes.  Uses a per-pid tempfile in
    the link's parent directory and POSIX ``rename(2)`` (via
    ``os.replace``) for an atomic flip — concurrent writers never
    observe an absent or half-replaced symlink, and none can crash on
    ``FileNotFoundError`` / ``FileExistsError`` against the
    unlink+symlink TOCTOU window that bare ``os.symlink`` patterns
    have.

    The last writer wins on `link_path` (acceptable because each
    caller was setting up a valid target; non-determinism on which
    valid target sticks is the user's problem to avoid by serialising).
    """
    tmp = f"{link_path}.tmp.{os.getpid()}"
    # Defensive: a previous crashed attempt by this pid may have left
    # the tmp slot occupied.
    if os.path.islink(tmp) or os.path.exists(tmp):
        os.unlink(tmp)
    os.symlink(target, tmp)
    os.replace(tmp, link_path)


def update_symlink(link_path, target_path):
    """Create or update a symlink from link_path -> target_path (relative).

    Computes the relative path internally, short-circuits when the
    link already points at the right place, and falls back to a
    backup rename if `link_path` exists as a regular file (legacy
    migration path).  Atomically replaces the symlink when a change
    is needed.
    """
    rel = os.path.relpath(target_path, os.path.dirname(link_path))
    if os.path.islink(link_path):
        try:
            if os.readlink(link_path) == rel:
                return
        except OSError:
            # Link disappeared between islink() and readlink() —
            # fall through to atomic replace.
            pass
    elif os.path.exists(link_path):
        backup = link_path + ".old"
        logger.debug(f"NOTE: moving legacy {link_path} -> {backup}")
        os.rename(link_path, backup)
    atomic_symlink(rel, link_path)


def nproc() -> int:
    """Number of parallel jobs for build / download steps.

    Honours the `OVE_BUILD_JOBS` env var so CI runners with limited
    memory can cap parallelism on memory-heavy targets — TFLM C++
    template compilation on `_keyword_live_*` apps blows past 7 GB
    RAM at -j4 on ubuntu-latest, which the runner kills as an OOM
    mid-build. Default falls back to `os.cpu_count()`.
    """
    override = os.environ.get("OVE_BUILD_JOBS")
    if override:
        try:
            n = int(override)
            if n > 0:
                return n
        except ValueError:
            pass
    try:
        return os.cpu_count() or 1
    except Exception:
        return 1


def _pgid_has_live_member(pgid: int) -> bool:
    """Return True if *pgid* has any non-zombie member process."""
    if os.path.isdir("/proc"):
        for entry in os.listdir("/proc"):
            if not entry.isdigit():
                continue
            try:
                with open(f"/proc/{entry}/stat") as f:
                    fields = f.read().rsplit(")", 1)[1].split()
                if fields[0] != "Z" and int(fields[2]) == pgid:
                    return True
            except (OSError, IndexError, ValueError):
                continue
        return False
    try:
        os.killpg(pgid, 0)
        return True
    except (ProcessLookupError, PermissionError):
        return False


def _group_survived(pgid, deadline):
    while _pgid_has_live_member(pgid):
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            return True
        time.sleep(min(0.05, remaining))
    return False


def terminate_process_group(proc: subprocess.Popen,
                            timeout: float = 3.0) -> None:
    """Terminate *proc* and its entire POSIX process group with escalation."""
    pgid = proc.pid
    if os.name == "posix":
        try:
            os.killpg(pgid, signal.SIGTERM)
        except ProcessLookupError:
            pass
        except PermissionError:
            if proc.poll() is None:
                proc.terminate()
    elif proc.poll() is None:
        proc.terminate()

    deadline = time.monotonic() + timeout
    if proc.poll() is None:
        rem = max(0.0, deadline - time.monotonic())
        try:
            proc.wait(timeout=rem)
        except subprocess.TimeoutExpired:
            pass

    if os.name == "posix" and _group_survived(pgid, deadline):
        with contextlib.suppress(ProcessLookupError, PermissionError):
            os.killpg(pgid, signal.SIGKILL)

    if proc.poll() is None:
        proc.kill()
        proc.wait()


@contextlib.contextmanager
def signal_guard(*, handle_sigterm=None):
    """Defer SIGTERM and SIGINT until armed so detached children are owned.

    Call the yielded arm() inside the child's cleanup scope. By default
    SIGTERM raises SystemExit. Owned processes request KeyboardInterrupt
    (True) or the caller's SIGTERM handler (False).
    """
    if (
        os.name != "posix"
        or threading.current_thread() is not threading.main_thread()
    ):
        yield lambda: None
        return
    prev_term = signal.getsignal(signal.SIGTERM)
    prev_int = signal.getsignal(signal.SIGINT)
    armed = False
    pending = []
    raised = False
    resend = None

    def _handler(signum, frame):
        nonlocal raised, resend
        if raised:
            return
        if not armed:
            if not any(sig == signum for sig, _ in pending):
                pending.append((signum, frame))
            return
        raised = True
        if signum == signal.SIGTERM:
            if handle_sigterm is True:
                raise KeyboardInterrupt
            if handle_sigterm is None or not callable(prev_term):
                # Unwind child cleanup before restoring the default action.
                if handle_sigterm is False and prev_term == signal.SIG_DFL:
                    resend = signum
                raise SystemExit(128 + signum)
            prev_term(signum, frame)
        elif prev_int == signal.SIG_DFL:
            resend = signum
            raise SystemExit(128 + signum)
        elif handle_sigterm is not None and callable(prev_int):
            prev_int(signum, frame)
        else:
            raise KeyboardInterrupt
        raised = False

    def _arm():
        nonlocal armed, pending
        armed = True
        queued, pending = pending, []
        for args in queued:
            _handler(*args)

    if handle_sigterm is True or prev_term is not signal.SIG_IGN:
        signal.signal(signal.SIGTERM, _handler)
    if prev_int is not signal.SIG_IGN:
        signal.signal(signal.SIGINT, _handler)
    try:
        yield _arm
    finally:
        signal.signal(signal.SIGTERM, prev_term)
        signal.signal(signal.SIGINT, prev_int)
        if resend is not None:
            signal.raise_signal(resend)


def git_capture(repo, *args, **kwargs):
    """Capture git output in a repository using subprocess.run options."""
    if kwargs.get("text") or kwargs.get("universal_newlines") or kwargs.get("encoding"):
        kwargs.setdefault("errors", "surrogateescape")
    return subprocess.run(["git", "-C", repo, *args], capture_output=True, **kwargs)


def run_git(repo, *args, check=True):
    """Capture raw git output, exiting on failure unless check=False."""
    run = git_capture(repo, *args)
    if check and run.returncode:
        logger.error(f"git {' '.join(args)} failed in {repo}:\n"
                     f"{run.stderr.decode(errors='replace')}")
        sys.exit(1)
    return run


def run_owned_process(command, *, env, timeout=None, cleanup_timeout=5,
                      stdin=None, stdout=None, cwd=None, handle_sigterm=True, kill_strays=True):
    """Run a new process group, returning the exit status or 124 on timeout.

    By default SIGTERM raises KeyboardInterrupt and even a normal exit
    kills remaining group members. Matrix builds manage SIGTERM themselves
    and only escalate when the interrupted command fails to stop.
    """
    with signal_guard(handle_sigterm=handle_sigterm) as arm_signals:
        interrupted = False
        process = subprocess.Popen(command, env=env, cwd=cwd, start_new_session=True, stdin=stdin,
                                   stdout=stdout, stderr=subprocess.STDOUT if stdout is not None else None)
        try:
            arm_signals()
            return process.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            interrupted = True
            logger.error('Test process exceeded %s seconds: %s', timeout, command)
            return 124
        except BaseException:
            interrupted = True
            raise
        finally:
            try:
                if process is not None and (process.poll() is None or interrupted):
                    with contextlib.suppress(ProcessLookupError):
                        os.killpg(process.pid, signal.SIGTERM)
                    deadline = time.monotonic() + cleanup_timeout
                    try:
                        process.wait(timeout=cleanup_timeout)
                    except subprocess.TimeoutExpired:
                        kill_strays = True
                    else:
                        kill_strays = _group_survived(process.pid, deadline)
            finally:
                if process is not None and kill_strays:
                    with contextlib.suppress(ProcessLookupError):
                        os.killpg(process.pid, signal.SIGKILL)
                    # Interrupted wait() can leave Popen's wait lock held.
                    if process.returncode is None:
                        with contextlib.suppress(ChildProcessError):
                            process.returncode = os.waitstatus_to_exitcode(os.waitpid(process.pid, 0)[1])


def run(cmd: list[str], *, env: dict | None = None, cwd: str | None = None,
        check: bool = True, capture: bool = False,
        log_file=None, stream: bool = False, extract_warnings: bool = True,
        milestones_only: bool = False) -> subprocess.CompletedProcess:
    """Unified subprocess runner with consistent error handling.

    Args:
        cmd: Command and arguments
        env: Environment variables (defaults to os.environ)
        cwd: Working directory
        check: If True, exit on non-zero return code
        capture: If True, capture stdout/stderr
        log_file: If provided, stream output to terminal AND this file object
        stream: Force merged output streaming and return the tail with check=False
        extract_warnings: Report warnings from streamed lines in the UI
        milestones_only: Ignore nested progress updates in the UI
    """
    import collections
    from .ui import (AnsiStreamFilter, _write_stderr, current_ui, decode_stream_bytes,
                     ensure_open_stdio_fds, silence_broken_stdout, write_stdout_safe)

    ui = current_ui()
    quiet_ui = ui is not None and ui.enabled and not ui.verbose
    capture_ui = ui is not None and (quiet_ui or ui.json_mode or ui.quiet)
    tail: collections.deque[str] = collections.deque(maxlen=25)
    tail_filter = AnsiStreamFilter()
    stdout_broken = False

    if stream or log_file or (ui is not None and not capture):
        # The CLI substitutes /dev/null for missing stdout. Keep verbose
        # diagnostics on stderr when there was no stdout at startup.
        keep_stderr = not stream and not capture_ui and sys.__stdout__ is None
        stderr_thread = None
        log_lock = threading.Lock()
        log_error = None

        def write_log(text):
            nonlocal log_error
            with log_lock:
                if log_error is None:
                    try:
                        log_file.write(text)
                    except (OSError, UnicodeEncodeError) as exc:
                        # Drain both pipes before reporting a failed log write.
                        log_error = exc

        def write_log_marker(text):
            try:
                if log_error is not None:
                    raise log_error
                log_file.write(text)
                log_file.flush()
            except BrokenPipeError as err:
                # The CLI treats a broken terminal pipe as successful exit.
                raise RuntimeError(f"build log write failed: {err}") from err

        if log_file:
            write_log_marker(f"$ {' '.join(cmd)}\n")

        with signal_guard() as arm_signals:
            ensure_open_stdio_fds()
            with subprocess.Popen(
                cmd, env=env, cwd=cwd,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE if keep_stderr else subprocess.STDOUT,
                start_new_session=(os.name == "posix"),
            ) as proc:
                try:
                    if keep_stderr:
                        def forward_stderr():
                            forwarding = True
                            for raw_line in proc.stderr:
                                if forwarding or log_file:
                                    text = decode_stream_bytes(raw_line)
                                    if log_file:
                                        write_log(text)
                                    if forwarding:
                                        forwarding = _write_stderr(text)

                        stderr_thread = threading.Thread(target=forward_stderr, daemon=True)
                        stderr_thread.start()
                    arm_signals()
                    for line in proc.stdout:
                        text = decode_stream_bytes(line)
                        if log_file:
                            write_log(text)
                        stripped = tail_filter.feed(text).rstrip("\n" if stream else None)
                        if stripped:
                            tail.append(stripped)
                        if not stdout_broken and (ui is None or ui.consume_line(
                            text, extract_warnings=extract_warnings, milestones_only=milestones_only
                        )):
                            try:
                                write_stdout_safe(text)
                            except BrokenPipeError:
                                stdout_broken = True
                                silence_broken_stdout()
                    proc.wait()
                    if stderr_thread is not None and stderr_thread.ident is not None:
                        stderr_thread.join()
                except BaseException:
                    terminate_process_group(proc)
                    raise
                finally:
                    if stderr_thread is not None and stderr_thread.ident is not None:
                        stderr_thread.join()
                    if ui is not None:
                        ui.reset_stream_filter()
        if log_file:
            write_log_marker(f"# exit {proc.returncode}\n\n")
        captured_tail = "\n".join(tail) if (stream or capture_ui) and not check else None
        result = subprocess.CompletedProcess(
            cmd, proc.returncode, stdout=captured_tail
        )
    elif capture:
        with signal_guard() as arm_signals:
            ensure_open_stdio_fds()
            with subprocess.Popen(
                cmd, env=env, cwd=cwd,
                stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                start_new_session=(os.name == "posix"),
            ) as proc:
                try:
                    arm_signals()
                    out, err = proc.communicate()
                except BaseException:
                    terminate_process_group(proc)
                    raise
        result = subprocess.CompletedProcess(
            cmd, proc.returncode,
            stdout=decode_stream_bytes(out), stderr=decode_stream_bytes(err),
        )
    else:
        with signal_guard() as arm_signals:
            ensure_open_stdio_fds()
            with subprocess.Popen(
                cmd, env=env, cwd=cwd,
                stdout=subprocess.DEVNULL if sys.stdout is None else None,
                stderr=subprocess.DEVNULL if sys.stderr is None else None,
                start_new_session=(os.name == "posix"),
            ) as proc:
                try:
                    arm_signals()
                    proc.wait()
                except BaseException:
                    terminate_process_group(proc)
                    raise
        result = subprocess.CompletedProcess(cmd, proc.returncode)
    if check and result.returncode != 0:
        if capture_ui:
            log_path = getattr(log_file, "name", None)
            ui.fail_phase(
                f"exit {result.returncode}",
                tail=list(tail),
                log_path=log_path,
            )
        else:
            logger.error(f"command failed with exit code {result.returncode}")
            logger.error(f"  command: {' '.join(cmd)}")
        sys.exit(result.returncode)
    return result


def apply_defconfig_overlay(config_path: str, overlay_path: str,
                            prefix: str = "CONFIG_") -> None:
    """Apply defconfig overlay by stripping existing keys and appending.

    Reads the overlay file, extracts <prefix>* keys, removes matching lines
    from config_path, then appends the overlay content.
    """
    import re

    overlay_keys: set[str] = set()
    with open(overlay_path) as f:
        for line in f:
            m = re.match(rf'^({prefix}\w+)', line)
            if m:
                overlay_keys.add(m.group(1))
            else:
                m = re.match(rf'^# ({prefix}\w+) is not set', line)
                if m:
                    overlay_keys.add(m.group(1))

    lines: list[str] = []
    with open(config_path) as f:
        for line in f:
            key = None
            m = re.match(rf'^({prefix}\w+)', line)
            if m:
                key = m.group(1)
            else:
                m = re.match(rf'^# ({prefix}\w+) is not set', line)
                if m:
                    key = m.group(1)
            if key and key in overlay_keys:
                continue
            lines.append(line)

    with open(config_path, "w") as f:
        f.writelines(lines)
        with open(overlay_path) as ov:
            f.write(ov.read())

    # Validate no duplicate keys
    seen_keys = set()
    with open(config_path) as f:
        for line in f:
            m = re.match(rf'^({prefix}\w+)', line)
            if m:
                k = m.group(1)
                if k in seen_keys:
                    logger.warning(f"Duplicate config key after overlay: {k}")
                seen_keys.add(k)
            else:
                m = re.match(rf'^# ({prefix}\w+) is not set', line)
                if m:
                    k = m.group(1)
                    if k in seen_keys:
                        logger.warning(f"Duplicate config key after overlay: {k}")
                    seen_keys.add(k)


CONFIG_OPTIONAL_MARKER = "# ove:optional"


def config_assignments(*paths: str,
                       prefix: str = "CONFIG_") -> dict[str, str]:
    """The <prefix>* assignments in Kconfig files, later files winning.

    A value is its text after '='; '# CONFIG_X is not set' reads as 'n'. An
    assignment right after a '# ove:optional' line is left out: it is meant
    to apply only where its dependencies are met (unlanded_assignments).
    """
    import re

    values: dict[str, str] = {}
    for path in paths:
        optional = False
        with open(path) as f:
            for line in f:
                line = line.strip()
                if line == CONFIG_OPTIONAL_MARKER:
                    optional = True
                    continue
                m = re.match(rf'^({prefix}\w+)=(.*)$', line)
                if m:
                    key, value = m.group(1), m.group(2)
                else:
                    m = re.match(rf'^# ({prefix}\w+) is not set$', line)
                    if not m:
                        continue
                    key, value = m.group(1), "n"
                if optional:
                    values.pop(key, None)
                else:
                    values[key] = value
                optional = False
    return values


def unlanded_assignments(requested: dict[str, str], config_path: str,
                         prefix: str = "CONFIG_"
                         ) -> list[tuple[str, str, str | None]]:
    """Requested assignments a resolved .config does not hold.

    Returns (symbol, requested, final) for each, final None when the symbol
    is absent (unknown, or its dependencies are unmet). An 'n' request is
    met by an absent symbol too.
    """
    final = config_assignments(config_path, prefix=prefix)
    missed = []
    for key, want in requested.items():
        got = final.get(key)
        if want == "n" and got in (None, "n"):
            continue
        if got != want:
            missed.append((key, want, got))
    return missed


def diff_configs(reference_path: str, current_path: str,
                 prefix: str = "CONFIG_", header: str | None = None) -> str:
    """Compute the delta between two Kconfig .config files.

    Operates on raw text lines to preserve '# <prefix>X is not set' syntax.
    Returns a defconfig/Kconfig fragment string with only the <prefix> lines
    that differ between reference and current, after header (by default
    the RTOS menuconfig one).
    """
    import re

    def _parse_config_lines(path):
        """Parse .config into {key: raw_line} dict."""
        entries = {}
        with open(path) as f:
            for line in f:
                line = line.rstrip("\n")
                m = re.match(rf'^({prefix}\w+)=', line)
                if m:
                    entries[m.group(1)] = line
                    continue
                m = re.match(rf'^# ({prefix}\w+) is not set', line)
                if m:
                    entries[m.group(1)] = line
        return entries

    ref = _parse_config_lines(reference_path)
    cur = _parse_config_lines(current_path)

    delta_lines = []
    # Keys changed or added in current
    for key in sorted(set(cur.keys()) | set(ref.keys())):
        cur_line = cur.get(key)
        ref_line = ref.get(key)
        if cur_line != ref_line and cur_line is not None:
            delta_lines.append(cur_line)

    if not delta_lines:
        return ""

    if header is None:
        header = (
            "# User RTOS customizations (from native menuconfig)\n"
            "# Regenerate with: make <rtos>-menuconfig\n"
        )
    return header + "\n".join(delta_lines) + "\n"

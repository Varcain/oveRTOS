# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Shared CLI utilities."""

import hashlib
import logging
import os
import subprocess
import sys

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


def run(cmd: list[str], *, env: dict | None = None, cwd: str | None = None,
        check: bool = True, capture: bool = False,
        log_file=None) -> subprocess.CompletedProcess:
    """Unified subprocess runner with consistent error handling.

    Args:
        cmd: Command and arguments
        env: Environment variables (defaults to os.environ)
        cwd: Working directory
        check: If True, exit on non-zero return code
        capture: If True, capture stdout/stderr
        log_file: If provided, stream output to terminal AND this file object
    """
    if log_file:
        log_file.write(f"$ {' '.join(cmd)}\n")
        log_file.flush()
        proc = subprocess.Popen(
            cmd, env=env, cwd=cwd,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        for line in proc.stdout:
            text = line.decode("utf-8", errors="replace")
            sys.stdout.write(text)
            log_file.write(text)
        proc.wait()
        log_file.write(f"# exit {proc.returncode}\n\n")
        log_file.flush()
        result = subprocess.CompletedProcess(cmd, proc.returncode)
    elif capture:
        result = subprocess.run(cmd, env=env, cwd=cwd,
                                capture_output=True, text=True)
    else:
        result = subprocess.run(cmd, env=env, cwd=cwd)
    if check and result.returncode != 0:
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

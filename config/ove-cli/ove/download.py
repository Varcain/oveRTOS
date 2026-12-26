# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Download RTOS sources and dependencies based on .config.

Absorbs config/scripts/download.py into the ove CLI package.
"""

import fcntl
import glob
import hashlib
import logging
import os
import re
import shutil
import subprocess
import sys
import time
import urllib.request

from . import dev_tree, venv
from .manifest import get_component, load_manifest, warn_if_dirty
from .ui import BuildUI, current_ui, sanitize_text, target_header, write_stdout_safe
from .utils import hashed_dir, rev_hash, run as ove_run, update_symlink, atomic_symlink
from .workspace import Workspace, get_bool, get_str

logger = logging.getLogger("ove")

ZEPHYR_SDK_TARGET = "arm-zephyr-eabi"

_dl_tracker: list[tuple[str, str]] | None = None
_dl_label = "Downloading"


def _note_up_to_date(name: str) -> None:
    ui = current_ui()
    if ui is not None:
        if _dl_tracker is not None:
            _dl_tracker.append((name, "cached"))
        ui.set_task(f"Checking {name}")
        logger.debug(f"{name}: up to date")
    else:
        logger.info(f"{name}: up to date")


def _note_fetching(name: str, detail: str) -> None:
    global _dl_label
    _dl_label = name
    ui = current_ui()
    if ui is not None:
        ui.set_task(f"{name}: {detail}")
        ui.note(f"{name}: {detail}")
    else:
        logger.info(f"{name}: {detail}")


def _note_fetched(name: str) -> None:
    ui = current_ui()
    if ui is not None:
        if _dl_tracker is not None:
            _dl_tracker.append((name, "fetched"))
        ui.set_task(f"{name}: done")
    else:
        logger.info(f"{name}: done")


def _end_download_progress() -> None:
    if current_ui() is None:
        print()


def _retry(fn, description, attempts=3, backoff=2):
    """Retry fn() with exponential backoff. Returns fn()'s result."""
    for i in range(attempts):
        try:
            return fn()
        except Exception as e:
            if i == attempts - 1:
                raise
            delay = backoff * (2 ** i)
            logger.warning(f"{description}: {e}, retrying in {delay}s ({i+1}/{attempts})")
            time.sleep(delay)


def _git_clone_into(url, tag, target, name, *, clean_on_retry=False):
    """Shallow-clone *url* at *tag* into *target* with retries."""
    _note_fetching(name, f"cloning (tag: {tag})...")
    cmd = ["git", "clone", "--depth", "1", "--branch", tag, url, target]

    def _do_clone():
        if clean_on_retry:
            shutil.rmtree(target, ignore_errors=True)
        ret = subprocess.run(cmd, capture_output=True, text=True)
        if ret.returncode != 0:
            raise RuntimeError(ret.stderr.strip())
        return ret

    try:
        _retry(_do_clone, f"git clone {name}")
    except Exception as e:
        logger.error(f"git clone failed for {name}: {e}")
        return False
    return True


def git_clone(url, tag, dest, name, submodules=None):
    """Clone a git repository to dest with shallow depth."""
    if os.path.isdir(dest):
        _note_up_to_date(name)
        return True

    abs_dest = os.path.abspath(dest)
    parent, base = os.path.dirname(abs_dest), os.path.basename(abs_dest)
    os.makedirs(parent, exist_ok=True)
    lock_path = os.path.join(parent, f".{base}.lock")
    part = os.path.join(parent, f".{base}.part")

    with open(lock_path, "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if os.path.isdir(dest):
            _note_up_to_date(name)
            return True
        shutil.rmtree(part, ignore_errors=True)
        try:
            if not _git_clone_into(url, tag, part, name, clean_on_retry=True):
                shutil.rmtree(part, ignore_errors=True)
                return False
            if submodules:
                _note_fetching(name, "initializing submodules...")
                cmd = ["git", "-C", part, "submodule", "update",
                       "--init", "--depth", "1"] + submodules
                ret = subprocess.run(cmd, capture_output=True, text=True)
                if ret.returncode != 0:
                    shutil.rmtree(part, ignore_errors=True)
                    logger.error(f"submodule init failed for {name}")
                    logger.error(f"{ret.stderr}")
                    return False
            os.rename(part, dest)
        except BaseException:
            shutil.rmtree(part, ignore_errors=True)
            raise

    _note_fetched(name)
    return True


def git_fetch_commit(url, sha, dest, name):
    """Fetch one commit of a git repository into dest with shallow depth."""
    if os.path.isdir(dest):
        _note_up_to_date(name)
        return True

    os.makedirs(os.path.dirname(os.path.abspath(dest)), exist_ok=True)
    # Concurrent first fetches in two workspaces share the .part name.
    with open(dest + ".lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if os.path.isdir(dest):
            _note_up_to_date(name)
            return True
        return _fetch_commit_locked(url, sha, dest, name)


def _fetch_commit_locked(url, sha, dest, name):
    _note_fetching(name, f"fetching (commit: {sha[:12]})...")
    # Unlike git clone, init+fetch leaves a partial tree on failure.
    tmp = dest + ".part"
    shutil.rmtree(tmp, ignore_errors=True)

    def _git(*args):
        ret = subprocess.run(["git", *args], capture_output=True, text=True)
        if ret.returncode != 0:
            raise RuntimeError(ret.stderr.strip())

    try:
        _git("init", "-q", tmp)
        fetch_args = ["-C", tmp, "fetch", "-q", "--depth", "1"]
        if os.path.isdir(url) or url.startswith("file://"):
            fetch_args.append(
                "--upload-pack=git -c uploadpack.allowReachableSHA1InWant=true upload-pack"
            )
        fetch_args += [url, sha]
        _retry(lambda: _git(*fetch_args), f"git fetch {name}")
        _git("-C", tmp, "checkout", "-q", "FETCH_HEAD")
        os.rename(tmp, dest)
    except Exception as e:
        shutil.rmtree(tmp, ignore_errors=True)
        logger.error(f"git fetch failed for {name}: {e}")
        return False

    _note_fetched(name)
    return True


_SHA40_RE = re.compile(r"^[0-9a-fA-F]{40}$")


def _git_fetch_rev(url, rev, dest, name):
    """Fetch a 40-char commit SHA via git_fetch_commit, or clone a tag/branch."""
    if isinstance(rev, str) and _SHA40_RE.fullmatch(rev):
        return git_fetch_commit(url, rev, dest, name)
    return git_clone(url, rev, dest, name)


def _download_progress(block_count, block_size, total_size):
    """Simple progress indicator for urlretrieve.  Callers own the
    "Downloading X" log line that precedes this; we just print the
    incrementing counter to the same stderr/stdout line. """
    downloaded = block_count * block_size
    if total_size > 0:
        pct = min(100, downloaded * 100 // total_size)
        mb_done = downloaded // (1024 * 1024)
        mb_total = total_size // (1024 * 1024)
        ui = current_ui()
        if ui is not None:
            ui.set_task(f"{_dl_label}  {mb_done}/{mb_total} MB", pct=pct)
        else:
            print(f"\r  {mb_done}/{mb_total} MB ({pct}%)",
                  end="", flush=True)


def _sha256_file(path):
    """Return the hex SHA-256 of a file."""
    digest = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _download_tarball(url, tarball_path, label, *, extract_to=None,
                      sha256=None, fatal=True):
    """Download a tarball (if absent), verify optional SHA-256, and extract."""
    log = logger.error if fatal else logger.warning

    if not os.path.isfile(tarball_path):
        parent = os.path.dirname(tarball_path)
        if parent:
            os.makedirs(parent, exist_ok=True)
        filename = os.path.basename(tarball_path)
        _note_fetching(label, f"downloading {filename}...")
        try:
            _retry(
                lambda: urllib.request.urlretrieve(
                    url, tarball_path, _download_progress),
                f"download {label}")
            _end_download_progress()
        except Exception as e:  # noqa: BLE001
            _end_download_progress()
            log(f"{label} download failed: {e}")
            if os.path.isfile(tarball_path):
                os.unlink(tarball_path)
            return False

    if sha256 and _sha256_file(tarball_path) != sha256:
        logger.error(
            f"{label}: {tarball_path} does not match the manifest sha256"
            " — delete it to download again")
        return False

    if extract_to is not None:
        _note_fetching(label, "extracting...")
        os.makedirs(extract_to, exist_ok=True)
        ret = subprocess.run(
            ["tar", "xf", tarball_path, "-C", extract_to],
            capture_output=True, text=True)
        if ret.returncode != 0:
            log(f"{label} extraction failed: {ret.stderr.strip()}")
            return False

    return True


def _check_dev_copy(ove_dir, dev_spec):
    """Return None if not in dev mode, True if copy exists, False if missing."""
    if (dev_spec is None or not ove_dir
            or not dev_tree.is_dev_mode(ove_dir, dev_spec)):
        return None
    copy = dev_tree.dev_repo(ove_dir, dev_spec)
    if not os.path.isdir(copy):
        cmd = dev_tree.cli_cmd(dev_spec)
        logger.error(
            f"{dev_spec.display_name} dev mode is enabled but {copy} is "
            f"missing; run '{cmd} --modify' (or '{cmd} --reset')")
        return False
    return True


def _link_download(dest, link, global_link):
    """Update workspace and global symlinks to *dest*."""
    update_symlink(link, dest)
    if global_link:
        update_symlink(global_link, dest)


def _download_git_component(manifest, path, dl_prefix, label, dl_dir,
                            ws_dl_dir=None, *, ove_dir=None, dev_spec=None,
                            submodules=None):
    """Fetch a manifest-pinned git component (or skip when in dev mode)."""
    dev_ok = _check_dev_copy(ove_dir, dev_spec)
    if dev_ok is not None:
        if dev_ok:
            _note_up_to_date(f"{dev_spec.display_name} (dev mode)")
        return dev_ok

    url = get_component(manifest, *path, "url")
    rev = get_component(manifest, *path, "version")
    if not url or not rev:
        comp = " ".join(path[1:]) if len(path) > 1 else " ".join(path)
        logger.error(f"{comp} version/url missing from manifest.yaml")
        return False

    dest, link, global_link = hashed_dir(dl_dir, dl_prefix, rev, ws_dl_dir)
    if submodules:
        ok = git_clone(url, rev, dest, label, submodules=submodules)
    else:
        ok = _git_fetch_rev(url, rev, dest, label)
    if ok and os.path.isdir(dest):
        _link_download(dest, link, global_link)
    return ok


def _write_toolchain_sentinel(extract_dir, toolchain_dir):
    """Write sentinel file so the build system can find the toolchain path."""
    sentinel = os.path.join(extract_dir, "path.txt")
    with open(sentinel, "w") as f:
        f.write(os.path.abspath(toolchain_dir))


def download_toolchain(config, dl_dir, toolchains_dir, manifest=None):
    """Download and extract prebuilt ARM GNU toolchain."""
    url = get_component(manifest, "toolchains", "arm-gnu", "url")
    if not url:
        logger.error("arm-gnu toolchain URL not set in manifest.yaml")
        return False

    filename = url.rsplit("/", 1)[-1]
    tarball_path = os.path.join(dl_dir, filename)

    dir_name = filename
    for ext in (".tar.xz", ".tar.gz", ".tar.bz2"):
        if dir_name.endswith(ext):
            dir_name = dir_name[:-len(ext)]
            break
    extract_dir = toolchains_dir
    toolchain_dir = os.path.join(extract_dir, dir_name)

    if os.path.isdir(toolchain_dir) and os.path.isfile(
            os.path.join(toolchain_dir, "bin", "arm-none-eabi-gcc")):
        _note_up_to_date("Toolchain")
        _write_toolchain_sentinel(extract_dir, toolchain_dir)
        return True

    if not _download_tarball(url, tarball_path, "Toolchain",
                             extract_to=extract_dir):
        return False

    _write_toolchain_sentinel(extract_dir, toolchain_dir)
    _note_fetched("Toolchain")
    return True


def download_picolibc(config, dl_dir, ws_dl_dir=None, manifest=None):
    """Download picolibc source (FreeRTOS unified-libc dependency).

    The arm-gnu-toolchain 15.x distribution oveRTOS uses ships newlib
    only (no picolibc.specs, no libpicolibc.a).  To stay on a single
    toolchain across Zephyr+FreeRTOS, we vendor picolibc separately and
    build it in-tree via meson against the same arm-none-eabi-gcc.  See
    backends/freertos/picolibc/CMakeLists.txt for the build wrapper.
    """
    return _download_git_component(
        manifest, ("libraries", "picolibc"), "picolibc", "picolibc",
        dl_dir, ws_dl_dir)


def download_buildroot(manifest, dl_dir, ws_dl_dir=None, ove_dir=None):
    """Download the Buildroot fork that builds the Linux personality rootfs."""
    from . import buildroot as buildroot_dev
    return _download_git_component(
        manifest, ("tools", "buildroot"), "buildroot", "buildroot",
        dl_dir, ws_dl_dir, ove_dir=ove_dir, dev_spec=buildroot_dev.SPEC)


def download_lxp(manifest, dl_dir, ws_dl_dir=None, ove_dir=None):
    """Download LXP (the Linux personality core and RTOS ports)."""
    from . import lxp as lxp_dev
    return _download_git_component(
        manifest, ("libraries", "lxp"), "lxp", "lxp",
        dl_dir, ws_dl_dir, ove_dir=ove_dir, dev_spec=lxp_dev.SPEC)


def _discard_old_pinned_trees(dl_dir, prefix, sha):
    """Remove hashed checkouts of *prefix* for pins other than *sha*."""
    if not sha or not os.path.isdir(dl_dir):
        return 0
    pattern = re.compile(rf"{re.escape(prefix)}-([0-9a-f]{{8}})(\.part|\.lock)?")
    worktrees_dir = os.path.join(dl_dir, ".ove-worktrees")
    removed = 0
    for name in sorted(os.listdir(dl_dir)):
        m = pattern.fullmatch(name)
        if not m or m.group(1) == rev_hash(sha):
            continue
        if not m.group(2) and os.path.isdir(worktrees_dir):
            wt_prefix = f"{prefix}-{m.group(1)}-"
            for wt_name in sorted(os.listdir(worktrees_dir)):
                if not wt_name.startswith(wt_prefix) or wt_name.endswith(".lock"):
                    continue
                wt_path = os.path.join(worktrees_dir, wt_name)
                if not os.path.isdir(wt_path):
                    continue
                with open(wt_path + ".lock", "w") as lock:
                    fcntl.flock(lock, fcntl.LOCK_EX)
                    shutil.rmtree(wt_path, ignore_errors=True)
        path = os.path.join(dl_dir, name)
        if os.path.islink(path) or not os.path.isdir(path):
            os.unlink(path)
        else:
            shutil.rmtree(path)
            if not m.group(2):
                removed += 1
    return removed


def discard_old_buildroot_trees(ove_dir, dl_dir):
    """Remove Buildroot fork checkouts of pins other than the manifest's."""
    sha = get_component(load_manifest(ove_dir), "tools", "buildroot",
                        "version")
    return _discard_old_pinned_trees(dl_dir, "buildroot", sha)


def discard_old_lxp_trees(ove_dir, dl_dir):
    """Remove LXP checkouts of pins other than the manifest's."""
    sha = get_component(load_manifest(ove_dir), "libraries", "lxp",
                        "version")
    return _discard_old_pinned_trees(dl_dir, "lxp", sha)


def discard_old_zephyr_trees(ove_dir, dl_dir):
    """Remove Zephyr workspaces of pins other than the manifest's."""
    rev = get_component(load_manifest(ove_dir), "rtos", "zephyr",
                        "version")
    return _discard_old_pinned_trees(dl_dir, "zephyr-workspace", rev)


def discard_old_nuttx_trees(ove_dir, dl_dir):
    """Remove NuttX kernel and apps checkouts of pins other than the manifest's."""
    manifest = load_manifest(ove_dir)
    kernel_rev = get_component(manifest, "rtos", "nuttx", "kernel", "version")
    apps_rev = get_component(manifest, "rtos", "nuttx", "apps", "version")
    return (_discard_old_pinned_trees(dl_dir, "nuttx", kernel_rev)
            + _discard_old_pinned_trees(dl_dir, "nuttx-apps", apps_rev))


STM32CUBE_SUBMODULES = [
    "Drivers/STM32F7xx_HAL_Driver",
    "Drivers/CMSIS/Device/ST/STM32F7xx",
    "Drivers/BSP/STM32746G-Discovery",
    "Drivers/BSP/Components/Common",
    "Drivers/BSP/Components/wm8994",
    "Drivers/BSP/Components/ft5336",
    "Drivers/BSP/Components/stmpe811",
    "Drivers/BSP/Components/rk043fn48h",
]

CMOCKA_URL = "https://gitlab.com/cmocka/cmocka.git"
CMOCKA_TAG = "cmocka-1.1.7"


def download_lvgl(manifest, dl_dir, ws_dl_dir=None):
    """Download LVGL and link it as dl/lvgl."""
    return _download_git_component(
        manifest, ("libraries", "lvgl"), "lvgl", "LVGL", dl_dir, ws_dl_dir)


def _ensure_git_component(ove_dir, path, dl_prefix, label, *, manifest=None,
                          submodules=None):
    """Ensure a manifest-pinned git checkout in dl/ and return its path."""
    dl_dir = os.path.join(ove_dir, "dl")
    os.makedirs(dl_dir, exist_ok=True)
    if manifest is None:
        manifest = load_manifest(ove_dir)
    if not _download_git_component(
            manifest, path, dl_prefix, label, dl_dir, submodules=submodules):
        sys.exit(1)
    rev = get_component(manifest, *path, "version")
    dest, _, _ = hashed_dir(dl_dir, dl_prefix, rev)
    return dest


def ensure_freertos_kernel(ove_dir, *, manifest=None):
    """Ensure pinned FreeRTOS-Kernel checkout in dl/ and return its path."""
    return _ensure_git_component(
        ove_dir, ("rtos", "freertos", "kernel"),
        "FreeRTOS-Kernel", "FreeRTOS-Kernel", manifest=manifest)


def ensure_stm32cubef7(ove_dir, *, manifest=None):
    """Ensure pinned STM32CubeF7 checkout in dl/ and return its path."""
    return _ensure_git_component(
        ove_dir, ("rtos", "freertos", "stm32cubef7"),
        "STM32CubeF7", "STM32CubeF7", manifest=manifest,
        submodules=STM32CUBE_SUBMODULES)


def ensure_lwip(ove_dir, *, manifest=None):
    """Ensure pinned lwIP checkout in dl/ and return its path."""
    return _ensure_git_component(
        ove_dir, ("libraries", "lwip"), "lwip", "lwIP", manifest=manifest)


def ensure_lvgl(ove_dir, *, manifest=None):
    """Ensure pinned LVGL checkout in dl/ (and dl/lvgl symlink) and return its path."""
    return _ensure_git_component(
        ove_dir, ("libraries", "lvgl"), "lvgl", "LVGL", manifest=manifest)


def ensure_cmocka(ove_dir):
    """Ensure CMocka checkout in dl/cmocka and return its path."""
    dl_dir = os.path.join(ove_dir, "dl")
    os.makedirs(dl_dir, exist_ok=True)
    dest = os.path.join(dl_dir, "cmocka")
    if not git_clone(CMOCKA_URL, CMOCKA_TAG, dest, "CMocka"):
        sys.exit(1)
    return dest


def download_freertos(config, dl_dir, build_dir, ws_dl_dir=None,
                      manifest=None):
    """Download the FreeRTOS kernel, STM32CubeF7 (STM32 HAL/BSP), picolibc, LVGL."""
    ok = download_picolibc(config, dl_dir, ws_dl_dir, manifest=manifest)
    is_qemu = get_bool(config, "CONFIG_OVE_BOARD_QEMU_MPS2_AN500")

    # Every board builds the standalone kernel; STM32 takes only its HAL and
    # BSP from STM32CubeF7 below.
    ok = _download_git_component(
        manifest, ("rtos", "freertos", "kernel"), "FreeRTOS-Kernel",
        "FreeRTOS-Kernel", dl_dir, ws_dl_dir) and ok

    if not is_qemu:
        ok = _download_git_component(
            manifest, ("rtos", "freertos", "stm32cubef7"), "STM32CubeF7",
            "STM32CubeF7", dl_dir, ws_dl_dir,
            submodules=STM32CUBE_SUBMODULES) and ok

    return download_lvgl(manifest, dl_dir, ws_dl_dir) and ok


def _find_west(ove_dir):
    """Find the west tool."""
    west = shutil.which("west")
    if west:
        return west
    venv_west = venv.bin_path(ove_dir, "west")
    if os.path.isfile(venv_west):
        return venv_west
    return "west"


def _first_symlink_parent(root_dir, *parts):
    """Return the first symlink along *root_dir* and *parts*, or None."""
    if os.path.islink(root_dir):
        return root_dir
    cur = root_dir
    for part in parts:
        cur = os.path.join(cur, part)
        if os.path.islink(cur):
            return cur
    return None


def _has_symlink_parent(root_dir, *parts):
    """Return True if *root_dir* or any component in *parts* is a symlink."""
    return _first_symlink_parent(root_dir, *parts) is not None


def _ensure_lvgl(manifest, dl_dir, ws_dl_dir, zephyr_dir, *, replace_dir=True):
    """Clone LVGL and wire up the workspace symlinks.

    Called on both the fast (cache-hit) and slow paths. CI caches
    dl/zephyr-workspace-<hash>/ but not dl/lvgl-<tag>/, so after a
    cache restore the workspace contains a symlink at
    modules/lib/gui/lvgl pointing to a non-existent target. That
    leaves the LVGL module unregistered and LV_* Kconfig symbols
    undefined, so we must re-clone and re-link every time.
    """
    if not download_lvgl(manifest, dl_dir, ws_dl_dir):
        return False

    lvgl_tag = get_component(manifest, "libraries", "lvgl", "version")
    lvgl_dest, _, _ = hashed_dir(dl_dir, "lvgl", lvgl_tag, ws_dl_dir)

    if _has_symlink_parent(zephyr_dir, "modules", "lib", "gui"):
        return True

    # Replace bundled LVGL (from west update) with a symlink so all
    # backends compile the same LVGL version. Zephyr's module glue
    # under zephyr/modules/lvgl stays intact.
    zephyr_lvgl = os.path.join(zephyr_dir, "modules", "lib", "gui", "lvgl")
    if os.path.isdir(zephyr_lvgl) and not os.path.islink(zephyr_lvgl):
        if not replace_dir:
            return True
        shutil.rmtree(zephyr_lvgl)
    os.makedirs(os.path.dirname(zephyr_lvgl), exist_ok=True)
    update_symlink(zephyr_lvgl, lvgl_dest)
    return True


def _west_manifest_valid(zephyr_dir, zephyr_repo, west):
    """Return True if *west* resolves *zephyr_dir*'s manifest inside *zephyr_repo*."""
    west_dir = os.path.join(zephyr_dir, ".west")
    cfg_path = os.path.join(west_dir, "config")
    if (os.path.islink(west_dir) or not os.path.isdir(west_dir)
            or os.path.islink(cfg_path) or not os.path.isfile(cfg_path)):
        return False
    env = {k: v for k, v in os.environ.items() if k != "ZEPHYR_BASE"}
    res = subprocess.run(
        [west, "manifest", "--path"],
        cwd=zephyr_dir, env=env, capture_output=True, text=True)
    if res.returncode != 0:
        return False
    manifest_path = res.stdout.strip()
    if not manifest_path or not os.path.isfile(manifest_path):
        return False
    zephyr_real = os.path.realpath(zephyr_repo)
    try:
        return os.path.commonpath(
            [zephyr_real, os.path.realpath(manifest_path)]) == zephyr_real
    except ValueError:
        return False


def _zephyr_repo_valid(zephyr_repo):
    """Return True if *zephyr_repo* is the root of its own non-symlink git repo."""
    if os.path.islink(zephyr_repo) or not os.path.isdir(zephyr_repo):
        return False
    dot_git = os.path.join(zephyr_repo, ".git")
    if os.path.islink(dot_git) or not os.path.exists(dot_git):
        return False
    res = subprocess.run(
        ["git", "-C", zephyr_repo, "rev-parse", "--show-toplevel"],
        capture_output=True, text=True)
    if res.returncode != 0:
        return False
    return os.path.realpath(res.stdout.strip()) == os.path.realpath(zephyr_repo)


def _zephyr_workspace_ready(zephyr_dir, zephyr_repo, west):
    """Return True if *zephyr_dir* has a valid git zephyr/ repo and west manifest."""
    return (_zephyr_repo_valid(zephyr_repo)
            and _west_manifest_valid(zephyr_dir, zephyr_repo, west))


def download_zephyr(config, dl_dir, build_dir, ws_dl_dir=None,
                    ove_dir=None, manifest=None, *, west=None):
    """Download Zephyr sources via west."""
    from . import zephyr as zephyr_dev
    dev_ok = _check_dev_copy(ove_dir, zephyr_dev.SPEC)
    if dev_ok is not None:
        if not dev_ok:
            return False
        dev_ws = zephyr_dev.dev_workspace(ove_dir)
        if os.path.islink(dev_ws):
            logger.error(f"Zephyr workspace path must not be a symlink: {dev_ws}")
            return False
        _note_up_to_date("Zephyr (dev mode)")
        return _ensure_lvgl(manifest, dl_dir, ws_dl_dir, dev_ws,
                            replace_dir=False)

    url = get_component(manifest, "rtos", "zephyr", "url")
    branch = get_component(manifest, "rtos", "zephyr", "branch")
    rev = get_component(manifest, "rtos", "zephyr", "version")
    if not url or not rev:
        logger.error("zephyr version/url missing from manifest.yaml")
        return False

    west = west or _find_west(ove_dir or ".")
    zephyr_dir, link, global_link = hashed_dir(dl_dir, "zephyr-workspace", rev,
                                               ws_dl_dir)
    if os.path.islink(zephyr_dir):
        logger.error(f"Zephyr workspace path must not be a symlink: {zephyr_dir}")
        return False

    zephyr_repo = os.path.join(zephyr_dir, "zephyr")
    west_done_marker = os.path.join(zephyr_dir, ".west_update_done")
    try:
        if (os.path.isfile(west_done_marker)
                and _zephyr_workspace_ready(zephyr_dir, zephyr_repo, west)):
            _note_up_to_date("Zephyr")
            _link_download(zephyr_dir, link, global_link)
            return _ensure_lvgl(manifest, dl_dir, ws_dl_dir, zephyr_dir)
    except OSError as exc:
        logger.error(f"west failed to execute ({west}): {exc}")
        return False

    abs_dir = os.path.abspath(zephyr_dir)
    parent, base = os.path.dirname(abs_dir), os.path.basename(abs_dir)
    os.makedirs(parent, exist_ok=True)
    lock_path = os.path.join(parent, f".{base}.lock")

    with open(lock_path, "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if os.path.islink(zephyr_dir):
            logger.error(f"Zephyr workspace path must not be a symlink: {zephyr_dir}")
            return False
        try:
            ready = _zephyr_workspace_ready(zephyr_dir, zephyr_repo, west)
        except OSError as exc:
            logger.error(f"west failed to execute ({west}): {exc}")
            return False
        if os.path.isfile(west_done_marker) and ready:
            _note_up_to_date("Zephyr")
            _link_download(zephyr_dir, link, global_link)
            return _ensure_lvgl(manifest, dl_dir, ws_dl_dir, zephyr_dir)

        init_branch = (branch if branch
                       else rev if '/' not in rev and len(rev) < 40
                       else "main")

        # Run west init if .west/config or zephyr/ git repo is missing/corrupt
        west_config = os.path.join(zephyr_dir, ".west")
        fresh_init = False
        if not ready:
            try:
                ver = subprocess.run(
                    [west, "--version"], capture_output=True, text=True)
            except OSError as exc:
                logger.error(f"west failed to execute ({west}): {exc}")
                return False
            if ver.returncode != 0:
                logger.error(f"west failed to execute ({west}): {ver.stderr}")
                return False
            if os.path.islink(west_config) or os.path.isfile(west_config):
                os.unlink(west_config)
            elif os.path.isdir(west_config):
                shutil.rmtree(west_config)
            if os.path.islink(zephyr_repo) or os.path.isfile(zephyr_repo):
                os.unlink(zephyr_repo)
            elif os.path.isdir(zephyr_repo):
                shutil.rmtree(zephyr_repo)
            if os.path.isfile(west_done_marker):
                os.unlink(west_done_marker)
            _note_fetching("Zephyr", f"initializing west workspace (rev: {rev})...")
            os.makedirs(zephyr_dir, exist_ok=True)
            try:
                ret = subprocess.run(
                    [west, "init", "-m", url, "--mr", init_branch, zephyr_dir],
                    capture_output=True, text=True)
            except OSError as exc:
                logger.error(f"west failed to execute ({west}): {exc}")
                return False
            if ret.returncode != 0:
                logger.error(f"west init failed: {ret.stderr}")
                return False
            fresh_init = True
        else:
            _note_fetching("Zephyr", "running west update...")

        # Ensure rev is checked out before west update, including after an
        # interrupted init where .west/config and zephyr/ exist without
        # .west_update_done.
        if not fresh_init or init_branch != rev:
            if not _zephyr_repo_valid(zephyr_repo):
                logger.error(f"Zephyr repository invalid after init: {zephyr_repo}")
                return False
            if subprocess.run(
                    ["git", "cat-file", "-e", f"{rev}^{{commit}}"],
                    cwd=zephyr_repo, capture_output=True).returncode != 0:
                fetch_ret = subprocess.run(
                    ["git", "fetch", "-q", "origin", rev],
                    cwd=zephyr_repo, capture_output=True, text=True)
                if fetch_ret.returncode != 0:
                    logger.error(f"git fetch {rev} failed: {fetch_ret.stderr}")
                    return False
            ret = subprocess.run(
                ["git", "checkout", rev],
                cwd=zephyr_repo, capture_output=True, text=True)
            if ret.returncode != 0:
                logger.error(f"git checkout {rev} failed: {ret.stderr}")
                return False

        # Unlink any symlink along modules/lib/gui/lvgl before west update so
        # west writes into zephyr_dir rather than mutating an external target.
        sym = _first_symlink_parent(zephyr_dir, "modules", "lib", "gui", "lvgl")
        if sym and sym != zephyr_dir:
            os.unlink(sym)

        # Always run west update if marker is missing
        try:
            ret = subprocess.run(
                [west, "update"],
                cwd=zephyr_dir, capture_output=True, text=True)
        except OSError as exc:
            logger.error(f"west failed to execute ({west}): {exc}")
            return False
        if ret.returncode != 0:
            logger.error(f"west update failed: {ret.stderr}")
            return False

        if not _ensure_lvgl(manifest, dl_dir, ws_dl_dir, zephyr_dir):
            return False

        # Mark as complete
        with open(west_done_marker, "w") as f:
            f.write(rev + "\n")

        _link_download(zephyr_dir, link, global_link)
        _note_fetched("Zephyr")
        return True


def ensure_zephyr_workspace(ove_dir, *, manifest=None, west=None):
    """Ensure the active Zephyr west workspace (dev tree or pinned) and return its path."""
    from . import zephyr as zephyr_dev

    if zephyr_dev.is_dev_mode(ove_dir):
        zephyr_dev.require_zephyr(ove_dir)
        return zephyr_dev.dev_workspace(ove_dir)

    dl_dir = os.path.join(ove_dir, "dl")
    os.makedirs(dl_dir, exist_ok=True)
    if manifest is None:
        manifest = load_manifest(ove_dir)
    if not download_zephyr({}, dl_dir, build_dir=None, ws_dl_dir=None,
                           ove_dir=ove_dir, manifest=manifest, west=west):
        sys.exit(1)
    return zephyr_dev.pinned_workspace(ove_dir, manifest=manifest)


def download_nuttx(config, dl_dir, build_dir, ws_dl_dir=None, manifest=None,
                   ove_dir=None):
    """Download NuttX kernel, apps, and CMSIS dependencies."""
    from . import nuttx as nuttx_dev

    if ove_dir:
        for spec in (nuttx_dev.KERNEL_SPEC, nuttx_dev.APPS_SPEC):
            if _check_dev_copy(ove_dir, spec) is False:
                return False

    ok = _download_git_component(
        manifest, ("rtos", "nuttx", "kernel"), "nuttx", "NuttX",
        dl_dir, ws_dl_dir, ove_dir=ove_dir, dev_spec=nuttx_dev.KERNEL_SPEC)
    ok = _download_git_component(
        manifest, ("rtos", "nuttx", "apps"), "nuttx-apps", "NuttX apps",
        dl_dir, ws_dl_dir, ove_dir=ove_dir, dev_spec=nuttx_dev.APPS_SPEC) and ok
    ok = _download_git_component(
        manifest, ("libraries", "cmsis5"), "CMSIS_5", "CMSIS-5",
        dl_dir, ws_dl_dir) and ok
    ok = _download_git_component(
        manifest, ("libraries", "cmsis-dsp"), "CMSIS-DSP", "CMSIS-DSP",
        dl_dir, ws_dl_dir) and ok

    # External LVGL — NuttX no longer uses bundled nuttx-apps LVGL.
    return download_lvgl(manifest, dl_dir, ws_dl_dir) and ok


def ensure_nuttx_sources(ove_dir, *, manifest=None):
    """Ensure NuttX kernel, apps (dev trees or manifest pins), and CMocka.

    Returns ``(nuttx_dir, apps_dir, cmocka_dir)``.
    """
    from . import nuttx as nuttx_dev

    if nuttx_dev.is_dev_mode(ove_dir):
        nuttx_src = nuttx_dev.require_nuttx(ove_dir, manifest=manifest)
    else:
        if manifest is None:
            manifest = load_manifest(ove_dir)
        nuttx_src = _ensure_git_component(
            ove_dir, ("rtos", "nuttx", "kernel"), "nuttx", "NuttX",
            manifest=manifest)

    if nuttx_dev.is_apps_dev_mode(ove_dir):
        apps_src = nuttx_dev.require_apps(ove_dir, manifest=manifest)
    else:
        if manifest is None:
            manifest = load_manifest(ove_dir)
        apps_src = _ensure_git_component(
            ove_dir, ("rtos", "nuttx", "apps"), "nuttx-apps", "NuttX apps",
            manifest=manifest)

    cmocka_src = ensure_cmocka(ove_dir)
    return nuttx_src, apps_src, cmocka_src


def ensure_rust_target(config, dl_dir):
    """Ensure Rust toolchain and target are available."""
    target = get_str(config, "CONFIG_OVE_RUST_TARGET",
                     "thumbv7em-none-eabihf")

    # Install both soft-float and hard-float variants — at download time
    # CONFIG_ARCH_FPU isn't known yet (NuttX config is generated later),
    # and ove_rust.cmake picks the actual target based on FPU config.
    targets = [target]
    if target == "thumbv7em-none-eabihf":
        targets.append("thumbv7em-none-eabi")
    elif target == "thumbv7em-none-eabi":
        targets.append("thumbv7em-none-eabihf")

    if get_bool(config, "CONFIG_OVE_RUST_TOOLCHAIN_CUSTOM"):
        custom_path = get_str(config,
                              "CONFIG_OVE_RUST_TOOLCHAIN_CUSTOM_PATH")
        cargo = os.path.join(custom_path, "cargo") if custom_path else "cargo"
        rustc = os.path.join(custom_path, "rustc") if custom_path else "rustc"
    else:
        cargo = "cargo"
        rustc = "rustc"

    if not shutil.which(cargo):
        logger.error(f"cargo not found: {cargo}")
        logger.error("Install Rust via https://rustup.rs/ or set a custom path.")
        return False

    if not shutil.which(rustc):
        logger.error(f"rustc not found: {rustc}")
        return False

    logger.info("Rust: cargo and rustc found")

    if get_bool(config, "CONFIG_OVE_RUST_TOOLCHAIN_SYSTEM"):
        rustup = shutil.which("rustup")
        if rustup:
            # Check what's already installed so we can skip the `add` call
            # when nothing is missing.  Two reasons:
            #   1. CI matrices running many app builds in parallel against
            #      a shared $RUSTUP_HOME race on `rustup target add` —
            #      rustup writes `bin/cargo` etc. as part of its toolchain
            #      sync, and the second invocation hits
            #      `detected conflict: 'bin/cargo'` and rolls back.
            #   2. The `add` path triggers a toolchain channel re-sync
            #      that's slow and doesn't add value when the targets are
            #      already present.
            installed = subprocess.run(
                [rustup, "target", "list", "--installed"],
                capture_output=True, text=True)
            installed_set = set()
            if installed.returncode == 0:
                installed_set = set(installed.stdout.split())

            missing = [t for t in targets if t not in installed_set]
            if not missing:
                _note_up_to_date("Rust targets")
            else:
                _note_fetching("Rust targets", f"adding {missing}...")
                ret = subprocess.run(
                    [rustup, "target", "add"] + missing,
                    capture_output=True, text=True)
                # rust-toolchain.toml mandates `rust-src` for our cross
                # builds, so any rustup invocation triggers a channel
                # sync that ensures the component is present.  If a
                # prior install left rust-src half-extracted (CI
                # symptom: `detected conflict: 'lib/rustlib/src/rust/library/Cargo.lock'`),
                # remove the broken component and retry once.
                if (ret.returncode != 0
                        and "detected conflict" in ret.stderr
                        and "rust-src" in ret.stderr):
                    logger.warning(
                        "Rust: rust-src component install conflicted, "
                        "removing and retrying")
                    subprocess.run([rustup, "component", "remove", "rust-src"],
                                   capture_output=True, text=True)
                    ret = subprocess.run(
                        [rustup, "target", "add"] + missing,
                        capture_output=True, text=True)
                if ret.returncode != 0:
                    logger.error(f"rustup target add failed: {ret.stderr}")
                    return False
                _note_fetched("Rust targets")
        else:
            logger.warning("rustup not found, cannot add target "
                  "automatically")
            logger.debug(f"Ensure targets {targets} are installed.")

    return True


def _zig_arch():
    """Return Zig release architecture name for this host, or None."""
    import platform

    arch = platform.machine()
    if arch in ("x86_64", "aarch64"):
        return arch
    return None


def download_zig_toolchain(config, dl_dir, toolchains_dir, manifest=None):
    """Download and extract Zig toolchain."""
    version = get_component(manifest, "toolchains", "zig", "version")
    if not version:
        logger.error("zig version missing from manifest.yaml")
        return False
    zig_arch = _zig_arch()
    if not zig_arch:
        import platform
        logger.error(f"unsupported architecture for Zig: {platform.machine()}")
        return False

    dirname = f"zig-{zig_arch}-linux-{version}"
    filename = f"{dirname}.tar.xz"
    url = f"https://ziglang.org/download/{version}/{filename}"
    tarball_path = os.path.join(dl_dir, filename)
    zig_dir = os.path.join(toolchains_dir, dirname)

    if os.path.isdir(zig_dir) and os.path.isfile(
            os.path.join(zig_dir, "zig")):
        _note_up_to_date("Zig")
        return True

    if not _download_tarball(url, tarball_path, "Zig",
                             extract_to=toolchains_dir):
        return False

    _note_fetched("Zig")
    return True


def _find_installed_zig(toolchains_dir, version=None):
    """Return executable zig under *toolchains_dir* for this host arch and *version*."""
    if not os.path.isdir(toolchains_dir):
        return None
    zig_arch = _zig_arch()
    if not zig_arch:
        return None
    if version:
        p = os.path.join(toolchains_dir, f"zig-{zig_arch}-linux-{version}", "zig")
        if os.path.isfile(p) and os.access(p, os.X_OK):
            return p
        return None
    prefix = f"zig-{zig_arch}-linux-"
    for name in sorted(os.listdir(toolchains_dir)):
        if not name.startswith(prefix):
            continue
        p = os.path.join(toolchains_dir, name, "zig")
        if os.path.isfile(p) and os.access(p, os.X_OK):
            return p
    return None


def find_zig(ove_dir, *, allow_download=False, manifest=None):
    """Locate the Zig binary: pinned toolchain dir, optional download, then PATH.

    When ``toolchains.zig.version`` is present in ``manifest.yaml``, in-tree
    discovery strictly matches ``zig-<host-arch>-linux-<version>/zig`` and
    ignores mismatched versions or foreign architectures before falling back
    to optional download and ``PATH``.
    """
    if manifest is None:
        try:
            manifest = load_manifest(ove_dir)
        except FileNotFoundError:
            manifest = {}
    version = get_component(manifest, "toolchains", "zig", "version")
    toolchains_dir = os.path.join(ove_dir, "output", "toolchains")

    zig = _find_installed_zig(toolchains_dir, version)
    if zig:
        return zig

    if allow_download and version:
        dl_dir = os.path.join(ove_dir, "dl")
        os.makedirs(dl_dir, exist_ok=True)
        os.makedirs(toolchains_dir, exist_ok=True)
        if download_zig_toolchain({}, dl_dir, toolchains_dir, manifest=manifest):
            zig = _find_installed_zig(toolchains_dir, version)
            if zig:
                return zig

    return shutil.which("zig")


def _zephyr_sdk_arch():
    """Return Zephyr SDK release architecture name for this host."""
    import platform

    arch = platform.machine().lower()
    if arch in ("x86_64", "amd64"):
        return "x86_64"
    if arch in ("aarch64", "arm64"):
        return "aarch64"
    logger.error(f"unsupported architecture for Zephyr SDK: {arch}")
    return None


def _zephyr_sdk_compiler_candidates(sdk_dir):
    return [
        os.path.join(sdk_dir, ZEPHYR_SDK_TARGET, "bin",
                     f"{ZEPHYR_SDK_TARGET}-gcc"),
        os.path.join(sdk_dir, "gnu", ZEPHYR_SDK_TARGET, "bin",
                     f"{ZEPHYR_SDK_TARGET}-gcc"),
    ]


def _zephyr_sdk_compiler(sdk_dir):
    for compiler in _zephyr_sdk_compiler_candidates(sdk_dir):
        if os.path.isfile(compiler):
            return compiler
    return None


def _zephyr_sdk_bin_dir(sdk_dir):
    compiler = _zephyr_sdk_compiler(sdk_dir)
    if compiler:
        return os.path.dirname(compiler)
    return os.path.join(sdk_dir, "gnu", ZEPHYR_SDK_TARGET, "bin")


def _zephyr_sdk_paths(dl_dir, toolchains_dir, manifest=None):
    """Resolve manifest-pinned Zephyr SDK paths for this host."""
    version = get_component(manifest, "toolchains", "zephyr-sdk", "version")
    if not version:
        logger.error("Zephyr SDK version missing from manifest.yaml")
        return None

    arch = _zephyr_sdk_arch()
    if not arch:
        return None

    dirname = f"zephyr-sdk-{version}"
    filename = f"{dirname}_linux-{arch}_minimal.tar.xz"
    url = get_component(manifest, "toolchains", "zephyr-sdk", "url")
    if not url:
        url = (
            "https://github.com/zephyrproject-rtos/sdk-ng/releases/download/"
            f"v{version}/{filename}"
        )

    sdk_dir = os.path.join(toolchains_dir, dirname)
    setup = os.path.join(sdk_dir, "setup.sh")
    cmake_config = os.path.join(sdk_dir, "cmake", "Zephyr-sdkConfig.cmake")
    stamp = os.path.join(sdk_dir, f".ove_setup_{ZEPHYR_SDK_TARGET}")
    return {
        "version": version,
        "filename": filename,
        "url": url,
        "tarball": os.path.join(dl_dir, filename),
        "sdk_dir": sdk_dir,
        "compiler_candidates": _zephyr_sdk_compiler_candidates(sdk_dir),
        "cmake_config": cmake_config,
        "setup": setup,
        "stamp": stamp,
    }


def find_zephyr_sdk(toolchains_dir, manifest=None):
    """Return the local Zephyr SDK dir if the pinned SDK is installed."""
    paths = _zephyr_sdk_paths("", toolchains_dir, manifest=manifest)
    if not paths:
        return None
    if _zephyr_sdk_compiler(paths["sdk_dir"]):
        return paths["sdk_dir"]
    return None


def zephyr_sdk_env(env, sdk_dir):
    """Inject local Zephyr SDK discovery into a subprocess environment."""
    env = dict(env or os.environ)
    sdk_bin = _zephyr_sdk_bin_dir(sdk_dir)
    env["ZEPHYR_TOOLCHAIN_VARIANT"] = "zephyr"
    env["ZEPHYR_SDK_INSTALL_DIR"] = sdk_dir
    env["PATH"] = sdk_bin + os.pathsep + env.get("PATH", "")
    prefix = env.get("CMAKE_PREFIX_PATH", "")
    env["CMAKE_PREFIX_PATH"] = (
        sdk_dir if not prefix else sdk_dir + os.pathsep + prefix)
    return env


def download_zephyr_sdk(dl_dir, toolchains_dir, manifest=None):
    """Download, extract, and set up the manifest-pinned Zephyr SDK."""
    paths = _zephyr_sdk_paths(dl_dir, toolchains_dir, manifest=manifest)
    if not paths:
        return None

    label = f"Zephyr SDK {paths['version']}"
    if (_zephyr_sdk_compiler(paths["sdk_dir"])
            and os.path.isfile(paths["cmake_config"])
            and os.path.isfile(paths["stamp"])):
        _note_up_to_date(label)
        return paths["sdk_dir"]

    if not os.path.isdir(paths["sdk_dir"]):
        if not _download_tarball(paths["url"], paths["tarball"], label,
                                 extract_to=toolchains_dir):
            return None

    if (_zephyr_sdk_compiler(paths["sdk_dir"])
            and os.path.isfile(paths["cmake_config"])):
        with open(paths["stamp"], "w") as f:
            f.write(paths["version"] + "\n")
        _note_fetched(label)
        return paths["sdk_dir"]

    if not os.path.isfile(paths["setup"]):
        logger.error(f"Zephyr SDK setup script not found: {paths['setup']}")
        return None

    if not _zephyr_sdk_compiler(paths["sdk_dir"]):
        _note_fetching(label, f"setting up {ZEPHYR_SDK_TARGET}...")
        ret = subprocess.run(
            [paths["setup"], "-t", ZEPHYR_SDK_TARGET],
            cwd=paths["sdk_dir"], capture_output=True, text=True)
        if ret.returncode != 0:
            detail = "\n".join(
                part.strip() for part in (ret.stderr, ret.stdout)
                if part and part.strip())
            logger.error(f"Zephyr SDK setup failed (exit "
                         f"{ret.returncode}): {detail or 'no output'}")
            return None

    if not _zephyr_sdk_compiler(paths["sdk_dir"]):
        logger.error("Zephyr SDK compiler not found; checked:")
        for compiler in paths["compiler_candidates"]:
            logger.error(f"  {compiler}")
        return None
    if not os.path.isfile(paths["cmake_config"]):
        logger.error(f"Zephyr SDK CMake config not found: "
                     f"{paths['cmake_config']}")
        return None

    with open(paths["stamp"], "w") as f:
        f.write(paths["version"] + "\n")

    _note_fetched(label)
    return paths["sdk_dir"]


def download_renode(dl_dir, tools_dir, manifest=None):
    """Download and extract a portable Renode build from the manifest.

    Layout:
        <dl_dir>/renode-<version>.linux-portable.tar.gz        — cached tarball
        <tools_dir>/renode/renode_<version>_portable/           — extracted
        <tools_dir>/renode/renode_<version>_portable/renode     — launcher

    Returns the absolute path to the `renode` launcher on success, or
    None if the manifest is missing the tools.renode entry, the URL
    lookup fails, or the download itself fails.  Callers (currently
    `test.py::_ensure_renode` and `ove ensure-toolchain renode`) treat
    None as "skip Renode-dependent work" rather than a hard error —
    Renode is a nice-to-have for STM32 tests, not a required build dep.
    """
    version = get_component(manifest, "tools", "renode", "version")
    url = get_component(manifest, "tools", "renode", "url")
    if not version or not url:
        logger.warning("Renode: not in manifest (tools.renode) — skipping")
        return None

    renode_root = os.path.join(tools_dir, "renode")
    extract_dir = os.path.join(renode_root, f"renode_{version}_portable")
    launcher = os.path.join(extract_dir, "renode")
    label = f"Renode {version}"
    if os.path.isfile(launcher):
        _note_up_to_date(label)
        return launcher

    tarball = os.path.join(dl_dir, url.rsplit("/", 1)[-1])
    if not _download_tarball(url, tarball, label,
                             extract_to=renode_root, fatal=False):
        return None

    if not os.path.isfile(launcher):
        logger.warning(
            f"Renode: extraction completed but launcher not found at {launcher}")
        return None

    _note_fetched(label)
    return launcher


# What each QEMU kind builds: its script, patch directory and output files.
_QEMU_KINDS = {
    "wasm": ("build-qemu-wasm.sh", "qemu-wasm",
             ("qemu-system-arm.js", "qemu-system-arm.wasm")),
    "native": ("build-qemu-native.sh", "qemu-native", ("qemu-system-arm",)),
}


def _qemu_recipe(ove_dir, kind):
    """Paths of the files that define how a QEMU of *kind* is built.

    The build script comes first; the device list and the patches follow,
    so a changed patch set builds a new emulator too.
    """
    script, recipe, _ = _QEMU_KINDS[kind]
    patches = sorted(glob.glob(os.path.join(ove_dir, "config", recipe, "patches",
                                            "*.patch")))
    return (os.path.join(ove_dir, "config", "scripts", script),
            os.path.join(ove_dir, "config", "qemu-wasm", "mps2.mak"), *patches)


def qemu_dir(ove_dir, tools_dir, kind, manifest=None):
    """Return where the QEMU of *kind* for this tree lives (built or not).

    The directory name carries the QEMU version and a short hash of the
    build recipe, so changing either one builds a new emulator instead of
    reusing a stale binary.  Both kinds build the tools.qemu-wasm release;
    returns None without that entry.
    """
    version = get_component(manifest, "tools", "qemu-wasm", "version")
    if not version:
        return None
    digest = hashlib.sha256()
    for path in _qemu_recipe(ove_dir, kind):
        with open(path, "rb") as f:
            digest.update(f.read())
    return os.path.join(tools_dir, _QEMU_KINDS[kind][1],
                        f"qemu-{version}-{digest.hexdigest()[:8]}")


def qemu_ready(emulator_dir, kind):
    """True when *emulator_dir* holds a complete QEMU of *kind*."""
    return bool(emulator_dir) and all(
        os.path.isfile(os.path.join(emulator_dir, name))
        for name in _QEMU_KINDS[kind][2])


def build_qemu(ove_dir, dl_dir, tools_dir, kind, manifest=None):
    """Build a QEMU of *kind*: "wasm" runs qemu-mps2 firmware in a browser,
    "native" is a qemu-system-arm whose AN500 and AN521 take more than
    16 MiB of PSRAM.

    Layout:
        <dl_dir>/qemu-<version>.tar.xz                    — cached tarball
        <tools_dir>/qemu-<kind>/qemu-<version>-<recipe>/  — the emulator
            (wasm: qemu-system-arm.js, .wasm, SOURCE.txt; native:
            qemu-system-arm)
        <tools_dir>/qemu-<kind>/work/                     — source and build
                                                            tree, removed
                                                            after a good build

    Returns the emulator directory on success.  Returns None when the
    manifest has no tools.qemu-wasm entry, the download or its checksum
    fails, or the build fails (see config/scripts/build-qemu-<kind>.sh; the
    wasm build needs Docker or Podman and several minutes).
    """
    version = get_component(manifest, "tools", "qemu-wasm", "version")
    url = get_component(manifest, "tools", "qemu-wasm", "url")
    sha256 = get_component(manifest, "tools", "qemu-wasm", "sha256")
    if not version or not url:
        logger.warning(f"QEMU-{kind}: not in manifest (tools.qemu-wasm) — "
                       "skipping")
        return None

    label = f"QEMU-{kind} {version}"
    out_dir = qemu_dir(ove_dir, tools_dir, kind, manifest)
    if qemu_ready(out_dir, kind):
        _note_up_to_date(label)
        return out_dir

    tarball = os.path.join(dl_dir, url.rsplit("/", 1)[-1])
    if not _download_tarball(url, tarball, label, sha256=sha256, fatal=False):
        return None

    script = _qemu_recipe(ove_dir, kind)[0]
    work_dir = os.path.join(tools_dir, _QEMU_KINDS[kind][1], "work")
    hint = (" (this takes several minutes; the container image is cached "
            "afterwards)" if kind == "wasm" else "")
    _note_fetching(label, f"building{hint}")
    cmd = [script, tarball, work_dir, out_dir]
    ret = (ove_run(cmd, check=False) if current_ui() is not None
           else subprocess.run(cmd))
    if ret.returncode != 0 or not qemu_ready(out_dir, kind):
        raw_out = getattr(ret, "stdout", None) or ""
        clean_out = sanitize_text(raw_out)
        detail = f":\n{clean_out}" if clean_out else ""
        logger.warning(f"QEMU-{kind} build failed{detail}")
        # Leave nothing that a later qemu_ready() could take for a build.
        shutil.rmtree(out_dir, ignore_errors=True)
        return None

    shutil.rmtree(work_dir, ignore_errors=True)
    _note_fetched(label)
    return out_dir


def native_qemu(ove_dir):
    """ove's native qemu-system-arm, built on first use.

    MPS2 Linux builds need it: their PSRAM may exceed the 16 MiB stock QEMU
    accepts.  Exits when it cannot be built.
    """
    emulator = build_qemu(ove_dir, os.path.join(ove_dir, "dl"),
                          os.path.join(ove_dir, "output", "tools"), "native",
                          manifest=load_manifest(ove_dir))
    if emulator is None:
        logger.error("Linux builds need ove's QEMU, which could not be built; "
                     "see 'ove ensure-toolchain qemu-native'")
        sys.exit(1)
    return os.path.join(emulator, "qemu-system-arm")


def download_tflm(config, dl_dir, ws_dl_dir=None, manifest=None):
    """Download TensorFlow Lite Micro sources for ML inference."""
    if not _download_git_component(
            manifest, ("libraries", "tflm"), "tflite-micro", "TFLM",
            dl_dir, ws_dl_dir):
        return False

    tflm_rev = get_component(manifest, "libraries", "tflm", "version")
    dest, _, _ = hashed_dir(dl_dir, "tflite-micro", tflm_rev, ws_dl_dir)

    if os.path.isdir(dest):
        # Download TFLM third-party dependencies (flatbuffers, gemmlowp, etc.)
        downloads_dir = os.path.join(
            dest, "tensorflow", "lite", "micro", "tools", "make", "downloads")
        if not os.path.isdir(os.path.join(downloads_dir, "flatbuffers")):
            _note_fetching("TFLM", "downloading third-party dependencies...")
            ret = subprocess.run(
                ["make", "-f",
                 "tensorflow/lite/micro/tools/make/Makefile",
                 "third_party_downloads"],
                cwd=dest, capture_output=True, text=True)
            if ret.returncode != 0:
                logger.error(f"TFLM third-party download failed: {ret.stderr}")
                return False
            _note_fetched("TFLM third-party")
    return True


def _download_summary(records: list[tuple[str, str]]) -> str:
    """Summarize tracked source checks for the Download checklist row."""
    fetched = [n for n, st in records if st == "fetched"]
    cached = [n for n, st in records if st == "cached"]
    if fetched and cached:
        return f"{len(fetched)} downloaded, {len(cached)} up to date"
    if fetched:
        noun = "source" if len(fetched) == 1 else "sources"
        return f"{len(fetched)} {noun} downloaded"
    if cached:
        noun = "source" if len(cached) == 1 else "sources"
        return f"{len(cached)} {noun} up to date"
    return "up to date"


def download_all(ws):
    """Download all sources based on current .config."""
    global _dl_tracker

    ws.require_config()
    manifest = load_manifest(ws.ove_dir)
    warn_if_dirty(ws.ove_dir)
    config = ws.config
    os.makedirs(ws.dl_dir, exist_ok=True)
    os.makedirs(ws.ws_dl_dir, exist_ok=True)
    os.makedirs(ws.build_dir, exist_ok=True)

    ui = current_ui()
    if ui is not None:
        ui.start_phase("Download", "checking sources")
    else:
        logger.info("Downloading sources...")

    ok = True
    prev_tracker = _dl_tracker
    _dl_tracker = []
    try:
        if get_bool(config, "CONFIG_OVE_TOOLCHAIN_DOWNLOAD"):
            ok = download_toolchain(config, ws.dl_dir, ws.toolchains_dir,
                                    manifest=manifest) and ok
            # Create workspace toolchain symlink
            if os.path.isfile(os.path.join(ws.toolchains_dir, "path.txt")):
                with open(os.path.join(ws.toolchains_dir, "path.txt")) as f:
                    tc_path = f.read().strip()
                tc_name = os.path.basename(tc_path)
                tc_link = os.path.join(ws.workspace_dir, "toolchain")
                rel = os.path.relpath(
                    os.path.join(ws.toolchains_dir, tc_name),
                    ws.workspace_dir)
                atomic_symlink(rel, tc_link)

        lvgl_checked = False
        if get_bool(config, "CONFIG_OVE_RTOS_FREERTOS"):
            ok = download_freertos(config, ws.dl_dir, ws.build_dir,
                                   ws.ws_dl_dir, manifest=manifest) and ok
            lvgl_checked = True
        elif get_bool(config, "CONFIG_OVE_RTOS_ZEPHYR"):
            ok = download_zephyr_sdk(ws.dl_dir, ws.toolchains_dir,
                                     manifest=manifest) is not None and ok
            ok = download_zephyr(config, ws.dl_dir, ws.build_dir,
                                 ws.ws_dl_dir, ws.ove_dir,
                                 manifest=manifest) and ok
            lvgl_checked = True
        elif get_bool(config, "CONFIG_OVE_RTOS_NUTTX"):
            ok = download_nuttx(config, ws.dl_dir, ws.build_dir,
                                ws.ws_dl_dir, manifest=manifest,
                                ove_dir=ws.ove_dir) and ok
            lvgl_checked = True

        # The Linux personality rootfs builds the same way on every RTOS. Its
        # lvbench package needs LVGL even if no RTOS backend was downloaded above.
        if get_bool(config, "CONFIG_OVE_LINUX"):
            if not lvgl_checked:
                ok = download_lvgl(manifest, ws.dl_dir, ws.ws_dl_dir) and ok
            ok = download_lxp(manifest, ws.dl_dir, ws.ws_dl_dir,
                              ove_dir=ws.ove_dir) and ok
            ok = download_buildroot(manifest, ws.dl_dir, ws.ws_dl_dir,
                                    ove_dir=ws.ove_dir) and ok

        if get_bool(config, "CONFIG_OVE_INFER"):
            ok = download_tflm(config, ws.dl_dir, ws.ws_dl_dir,
                               manifest=manifest) and ok

        # lwIP for FreeRTOS networking
        if (get_bool(config, "CONFIG_OVE_NET") and
                get_bool(config, "CONFIG_OVE_RTOS_FREERTOS")):
            ok = _download_git_component(
                manifest, ("libraries", "lwip"), "lwip", "lwIP",
                ws.dl_dir, ws.ws_dl_dir) and ok

        # mbedTLS for TLS support
        if get_bool(config, "CONFIG_OVE_NET_TLS"):
            ok = _download_git_component(
                manifest, ("libraries", "mbedtls"), "mbedtls", "mbedTLS",
                ws.dl_dir, ws.ws_dl_dir) and ok

        # ETL (Embedded Template Library) — header-only fixed-capacity
        # containers for C++ apps.  Header-only, no build, no link.  Always
        # pulled in when the app language is C++ regardless of RTOS backend.
        if get_bool(config, "CONFIG_OVE_APP_LANG_CXX"):
            ok = _download_git_component(
                manifest, ("libraries", "etl"), "etl", "ETL",
                ws.dl_dir, ws.ws_dl_dir) and ok

        if get_bool(config, "CONFIG_OVE_APP_LANG_RUST"):
            ok = ensure_rust_target(config, ws.dl_dir) and ok

        if get_bool(config, "CONFIG_OVE_APP_LANG_ZIG"):
            ok = download_zig_toolchain(config, ws.dl_dir,
                                        ws.toolchains_dir,
                                        manifest=manifest) and ok

        records = list(_dl_tracker)
    finally:
        _dl_tracker = prev_tracker

    if not ok:
        if ui is not None:
            ui.fail_phase("some downloads failed")
        else:
            logger.error("Some downloads failed.")
        sys.exit(1)

    if ui is not None:
        ui.finish_phase(_download_summary(records))
    else:
        logger.info("All downloads complete.")


def planned_downloads(ws):
    """Return the ordered component labels that download_all(ws) will check."""
    from . import (buildroot as buildroot_dev, lxp as lxp_dev,
                   nuttx as nuttx_dev, zephyr as zephyr_dev)

    config = ws.config
    ove_dir = ws.ove_dir
    wanted = []

    def _dev_label(label, check):
        return f"{label} (dev mode)" if (ove_dir and check(ove_dir)) else label

    if get_bool(config, "CONFIG_OVE_TOOLCHAIN_DOWNLOAD"):
        wanted.append("arm-gnu")

    lvgl_checked = False
    if get_bool(config, "CONFIG_OVE_RTOS_FREERTOS"):
        wanted += ["picolibc", "FreeRTOS-Kernel"]
        if not get_bool(config, "CONFIG_OVE_BOARD_QEMU_MPS2_AN500"):
            wanted.append("STM32CubeF7")
        wanted.append("lvgl")
        lvgl_checked = True
    elif get_bool(config, "CONFIG_OVE_RTOS_ZEPHYR"):
        wanted += [
            "zephyr-sdk",
            _dev_label("zephyr-workspace", zephyr_dev.is_dev_mode),
            "lvgl",
        ]
        lvgl_checked = True
    elif get_bool(config, "CONFIG_OVE_RTOS_NUTTX"):
        wanted += [
            _dev_label("nuttx", nuttx_dev.is_dev_mode),
            _dev_label("nuttx-apps", nuttx_dev.is_apps_dev_mode),
            "CMSIS_5",
            "CMSIS-DSP",
            "lvgl",
        ]
        lvgl_checked = True

    if get_bool(config, "CONFIG_OVE_LINUX"):
        if not lvgl_checked:
            wanted.append("lvgl")
        wanted += [
            _dev_label("lxp", lxp_dev.is_dev_mode),
            _dev_label("buildroot", buildroot_dev.is_dev_mode),
        ]

    if get_bool(config, "CONFIG_OVE_INFER"):
        wanted.append("tflite-micro")

    if (get_bool(config, "CONFIG_OVE_NET") and
            get_bool(config, "CONFIG_OVE_RTOS_FREERTOS")):
        wanted.append("lwip")

    if get_bool(config, "CONFIG_OVE_NET_TLS"):
        wanted.append("mbedtls")

    if get_bool(config, "CONFIG_OVE_APP_LANG_CXX"):
        wanted.append("etl")

    if get_bool(config, "CONFIG_OVE_APP_LANG_RUST"):
        wanted.append("rust")

    if get_bool(config, "CONFIG_OVE_APP_LANG_ZIG"):
        wanted.append("zig")

    return wanted


def cmd_download(args):
    """CLI entry point for 'ove download'."""
    ws = Workspace()
    if getattr(args, "dry_run", False):
        ws.require_config()
        if getattr(args, "quiet", False):
            return
        write_stdout_safe(
            f"[dry-run] would download into {sanitize_text(ws.ws_dl_dir)}\n")
        for name in planned_downloads(ws):
            write_stdout_safe(f"[dry-run]   {sanitize_text(name)}\n")
        return
    ws.require_config()
    title, tags = target_header(ws)
    with BuildUI(
        ["Download"],
        title=title,
        tags=tags,
        verbose=getattr(args, "verbose", False),
        quiet=getattr(args, "quiet", False),
        ove_dir=ws.ove_dir,
    ):
        download_all(ws)


def cmd_ensure_toolchain(args):
    """CLI entry point for 'ove ensure-toolchain <name>'.

    Workspace-independent — used by `make docs` to fetch a host Zig
    before .config exists, by Zephyr build/test paths to fetch the
    Zephyr SDK, by `make test-renode-*` to grab the Renode emulator on
    demand, and to build the WebAssembly QEMU for the browser demos or
    the native QEMU whose AN500 and AN521 take more than 16 MiB of PSRAM.
    Supported names: `zig`, `zephyr-sdk`, `renode`, `qemu-wasm`,
    `qemu-native`.
    """
    ws = Workspace()
    manifest = load_manifest(ws.ove_dir)
    warn_if_dirty(ws.ove_dir)
    if args.name == "zig":
        os.makedirs(ws.toolchains_dir, exist_ok=True)
        if not download_zig_toolchain({}, ws.dl_dir, ws.toolchains_dir,
                                      manifest=manifest):
            sys.exit(1)
    elif args.name == "zephyr-sdk":
        os.makedirs(ws.toolchains_dir, exist_ok=True)
        if download_zephyr_sdk(ws.dl_dir, ws.toolchains_dir,
                               manifest=manifest) is None:
            sys.exit(1)
    elif args.name == "renode":
        tools_dir = os.path.join(ws.ove_dir, "output", "tools")
        os.makedirs(tools_dir, exist_ok=True)
        if download_renode(ws.dl_dir, tools_dir, manifest=manifest) is None:
            sys.exit(1)
    elif args.name in ("qemu-wasm", "qemu-native"):
        tools_dir = os.path.join(ws.ove_dir, "output", "tools")
        os.makedirs(tools_dir, exist_ok=True)
        if build_qemu(ws.ove_dir, ws.dl_dir, tools_dir, args.name.removeprefix("qemu-"),
                      manifest=manifest) is None:
            sys.exit(1)
    else:
        logger.error(f"unknown toolchain: {args.name} "
                     "(supported: zig, zephyr-sdk, renode, qemu-wasm, qemu-native)")
        sys.exit(2)

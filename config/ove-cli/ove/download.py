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
import tarfile
import time
import urllib.request

from . import venv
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


def git_clone(url, tag, dest, name, submodules=None):
    """Clone a git repository to dest with shallow depth."""
    if os.path.isdir(dest):
        _note_up_to_date(name)
        return True

    _note_fetching(name, f"cloning (tag: {tag})...")
    cmd = ["git", "clone", "--depth", "1", "--branch", tag, url, dest]

    def _do_clone():
        ret = subprocess.run(cmd, capture_output=True, text=True)
        if ret.returncode != 0:
            raise RuntimeError(ret.stderr.strip())
        return ret

    try:
        _retry(_do_clone, f"git clone {name}")
    except Exception as e:
        logger.error(f"git clone failed for {name}: {e}")
        return False

    if submodules:
        _note_fetching(name, "initializing submodules...")
        cmd = ["git", "-C", dest, "submodule", "update",
               "--init", "--depth", "1"] + submodules
        ret = subprocess.run(cmd, capture_output=True, text=True)
        if ret.returncode != 0:
            logger.error(f"submodule init failed for {name}")
            logger.error(f"{ret.stderr}")
            return False

    _note_fetched(name)
    return True


def git_fetch_commit(url, sha, dest, name):
    """Fetch one commit of a git repository into dest with shallow depth."""
    if os.path.isdir(dest):
        _note_up_to_date(name)
        return True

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


def extract_tarball(tarball_path, dest_dir, name):
    """Extract a tarball to dest_dir."""
    if not os.path.isfile(tarball_path):
        logger.error(f"tarball not found: {tarball_path}")
        return False

    logger.debug(f"{name}: extracting to {dest_dir}...")
    os.makedirs(dest_dir, exist_ok=True)
    try:
        with tarfile.open(tarball_path) as tf:
            kwargs = {"filter": "data"} if sys.version_info >= (3, 12) else {}
            tf.extractall(dest_dir, **kwargs)
    except Exception as e:
        logger.error(f"extraction failed: {e}")
        return False
    return True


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

    if not os.path.isfile(tarball_path):
        _note_fetching("Toolchain", f"downloading {filename}...")
        try:
            _retry(
                lambda: urllib.request.urlretrieve(url, tarball_path,
                                                   _download_progress),
                "download toolchain")
            _end_download_progress()
        except Exception as e:
            _end_download_progress()
            logger.error(f"download failed: {e}")
            if os.path.isfile(tarball_path):
                os.unlink(tarball_path)
            return False

    _note_fetching("Toolchain", "extracting...")
    os.makedirs(extract_dir, exist_ok=True)
    ret = subprocess.run(
        ["tar", "xf", tarball_path, "-C", extract_dir],
        capture_output=True, text=True)
    if ret.returncode != 0:
        logger.error(f"extraction failed: {ret.stderr}")
        return False

    _write_toolchain_sentinel(extract_dir, toolchain_dir)
    _note_fetched("Toolchain")
    return True


def symlink_local(src, dest, name):
    """Create a symlink from src to dest."""
    src = os.path.abspath(src)
    if not os.path.exists(src):
        logger.error(f"local path does not exist: {src}")
        return False

    if os.path.exists(dest) and not os.path.islink(dest):
        # Regular file/dir already present — refuse to overwrite.
        logger.debug(f"{name}: destination already exists: {dest}")
        return True

    os.makedirs(os.path.dirname(dest), exist_ok=True)
    atomic_symlink(src, dest)
    logger.debug(f"{name}: linked {src} -> {dest}")
    return True


def download_picolibc(config, dl_dir, ws_dl_dir=None, manifest=None):
    """Download picolibc source (FreeRTOS unified-libc dependency).

    The arm-gnu-toolchain 15.x distribution oveRTOS uses ships newlib
    only (no picolibc.specs, no libpicolibc.a).  To stay on a single
    toolchain across Zephyr+FreeRTOS, we vendor picolibc separately and
    build it in-tree via meson against the same arm-none-eabi-gcc.  See
    backends/freertos/picolibc/CMakeLists.txt for the build wrapper.
    """
    url = get_component(manifest, "libraries", "picolibc", "url")
    tag = get_component(manifest, "libraries", "picolibc", "version")
    if not url or not tag:
        logger.error("picolibc version/url missing from manifest.yaml")
        return False

    dest, link, global_link = hashed_dir(dl_dir, "picolibc", tag, ws_dl_dir)
    ok = git_clone(url, tag, dest, "picolibc")
    if os.path.isdir(dest):
        update_symlink(link, dest)
        if global_link:
            update_symlink(global_link, dest)
    return ok


def download_buildroot(manifest, dl_dir, ws_dl_dir=None, ove_dir=None):
    """Download the Buildroot fork that builds the Linux personality rootfs."""
    from . import buildroot as buildroot_dev
    if ove_dir and buildroot_dev.is_dev_mode(ove_dir):
        copy = buildroot_dev.dev_copy(ove_dir)
        if not os.path.isdir(copy):
            logger.error(
                f"Buildroot dev mode is enabled but {copy} is missing; "
                "run 'ove buildroot --modify' (or 'ove buildroot --reset')")
            return False
        _note_up_to_date("Buildroot (dev mode)")
        return True

    url = get_component(manifest, "tools", "buildroot", "url")
    sha = get_component(manifest, "tools", "buildroot", "version")
    if not url or not sha:
        logger.error("buildroot version/url missing from manifest.yaml")
        return False

    dest, link, global_link = hashed_dir(dl_dir, "buildroot", sha, ws_dl_dir)
    ok = git_fetch_commit(url, sha, dest, "buildroot")
    if os.path.isdir(dest):
        update_symlink(link, dest)
        if global_link:
            update_symlink(global_link, dest)
    return ok


def download_lxp(manifest, dl_dir, ws_dl_dir=None, ove_dir=None):
    """Download LXP (the Linux personality core and RTOS ports)."""
    from . import lxp as lxp_dev
    if ove_dir and lxp_dev.is_dev_mode(ove_dir):
        copy = lxp_dev.dev_copy(ove_dir)
        if not os.path.isdir(copy):
            logger.error(
                f"LXP dev mode is enabled but {copy} is missing; "
                "run 'ove lxp --modify' (or 'ove lxp --reset')")
            return False
        _note_up_to_date("LXP (dev mode)")
        return True

    url = get_component(manifest, "libraries", "lxp", "url")
    sha = get_component(manifest, "libraries", "lxp", "version")
    if not url or not sha:
        logger.error("lxp version/url missing from manifest.yaml")
        return False

    dest, link, global_link = hashed_dir(dl_dir, "lxp", sha, ws_dl_dir)
    ok = git_fetch_commit(url, sha, dest, "lxp")
    if os.path.isdir(dest):
        update_symlink(link, dest)
        if global_link:
            update_symlink(global_link, dest)
    return ok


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


def download_lvgl(manifest, dl_dir, ws_dl_dir=None):
    """Download LVGL and link it as dl/lvgl."""
    url = get_component(manifest, "libraries", "lvgl", "url")
    tag = get_component(manifest, "libraries", "lvgl", "version")
    dest, link, global_link = hashed_dir(dl_dir, "lvgl", tag, ws_dl_dir)
    ok = git_clone(url, tag, dest, "LVGL")
    if os.path.isdir(dest):
        update_symlink(link, dest)
        if global_link:
            update_symlink(global_link, dest)
    return ok


def download_freertos(config, dl_dir, build_dir, ws_dl_dir=None,
                      manifest=None):
    """Download the FreeRTOS kernel, STM32CubeF7 (STM32 HAL/BSP), picolibc, LVGL."""
    ok = download_picolibc(config, dl_dir, ws_dl_dir, manifest=manifest)
    is_qemu = get_bool(config, "CONFIG_OVE_BOARD_QEMU_MPS2_AN500")

    # Every board builds the standalone kernel; STM32 takes only its HAL and
    # BSP from STM32CubeF7 below.
    freertos_tag = get_component(
        manifest, "rtos", "freertos", "kernel", "version")
    freertos_url = get_component(
        manifest, "rtos", "freertos", "kernel", "url")
    dest, link, global_link = hashed_dir(dl_dir, "FreeRTOS-Kernel",
                            freertos_tag, ws_dl_dir)
    ok = git_clone(freertos_url,
        freertos_tag, dest, "FreeRTOS-Kernel") and ok
    if os.path.isdir(dest):
        update_symlink(link, dest)

    if not is_qemu:
        url = get_component(
            manifest, "rtos", "freertos", "stm32cubef7", "url")
        tag = get_component(
            manifest, "rtos", "freertos", "stm32cubef7", "version")
        stm32cube_submodules = [
            "Drivers/STM32F7xx_HAL_Driver",
            "Drivers/CMSIS/Device/ST/STM32F7xx",
            "Drivers/BSP/STM32746G-Discovery",
            "Drivers/BSP/Components/Common",
            "Drivers/BSP/Components/wm8994",
            "Drivers/BSP/Components/ft5336",
            "Drivers/BSP/Components/stmpe811",
            "Drivers/BSP/Components/rk043fn48h",
        ]
        dest, link, global_link = hashed_dir(dl_dir, "STM32CubeF7", tag, ws_dl_dir)
        ok = git_clone(url, tag, dest, "STM32CubeF7",
                       submodules=stm32cube_submodules) and ok
        if os.path.isdir(dest):
            update_symlink(link, dest)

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


def _ensure_lvgl(manifest, dl_dir, ws_dl_dir, zephyr_dir):
    """Clone LVGL and wire up the workspace symlinks.

    Called on both the fast (cache-hit) and slow paths. CI caches
    dl/zephyr-workspace-<hash>/ but not dl/lvgl-<tag>/, so after a
    cache restore the workspace contains a symlink at
    modules/lib/gui/lvgl pointing to a non-existent target. That
    leaves the LVGL module unregistered and LV_* Kconfig symbols
    undefined, so we must re-clone and re-link every time.
    """
    lvgl_url = get_component(manifest, "libraries", "lvgl", "url")
    lvgl_tag = get_component(manifest, "libraries", "lvgl", "version")
    lvgl_dest, _, _ = hashed_dir(dl_dir, "lvgl", lvgl_tag, ws_dl_dir)
    if not git_clone(lvgl_url, lvgl_tag, lvgl_dest, "LVGL"):
        return False

    # Replace bundled LVGL (from west update) with a symlink so all
    # backends compile the same LVGL version. Zephyr's module glue
    # under zephyr/modules/lvgl stays intact.
    zephyr_lvgl = os.path.join(zephyr_dir, "modules", "lib", "gui", "lvgl")
    os.makedirs(os.path.dirname(zephyr_lvgl), exist_ok=True)
    if os.path.isdir(zephyr_lvgl) and not os.path.islink(zephyr_lvgl):
        shutil.rmtree(zephyr_lvgl)
    update_symlink(zephyr_lvgl, lvgl_dest)

    if ws_dl_dir:
        update_symlink(os.path.join(ws_dl_dir, "lvgl"), lvgl_dest)
    update_symlink(os.path.join(dl_dir, "lvgl"), lvgl_dest)
    return True


def download_zephyr(config, dl_dir, build_dir, ws_dl_dir=None,
                    ove_dir=None, manifest=None):
    """Download Zephyr sources via west or local path."""
    if get_bool(config, "CONFIG_ZEPHYR_SOURCE_WEST"):
        from . import zephyr as zephyr_dev
        if ove_dir and zephyr_dev.is_dev_mode(ove_dir):
            dev_ws = zephyr_dev.dev_workspace(ove_dir)
            dev_repo = zephyr_dev.dev_copy(ove_dir)
            if not os.path.isdir(dev_repo):
                logger.error(
                    f"Zephyr dev mode is enabled but {dev_repo} is missing; "
                    "run 'ove zephyr --modify' (or 'ove zephyr --reset')")
                return False
            _note_up_to_date("Zephyr (dev mode)")
            return _ensure_lvgl(manifest, dl_dir, ws_dl_dir, dev_ws)

        url = get_component(manifest, "rtos", "zephyr", "url")
        branch = get_component(manifest, "rtos", "zephyr", "branch")
        rev = get_component(manifest, "rtos", "zephyr", "version")

        zephyr_dir, link, global_link = hashed_dir(dl_dir, "zephyr-workspace", rev,
                                      ws_dl_dir)
        west_done_marker = os.path.join(zephyr_dir, ".west_update_done")
        if os.path.isfile(west_done_marker):
            _note_up_to_date("Zephyr")
            update_symlink(link, zephyr_dir)
            return _ensure_lvgl(manifest, dl_dir, ws_dl_dir, zephyr_dir)

        west = _find_west(ove_dir or ".")

        # Run west init if not already initialized
        west_config = os.path.join(zephyr_dir, ".west")
        if not os.path.isdir(west_config):
            _note_fetching("Zephyr", f"initializing west workspace (rev: {rev})...")
            os.makedirs(zephyr_dir, exist_ok=True)

            init_branch = (branch if branch
                           else rev if '/' not in rev and len(rev) < 40
                           else "main")
            ret = subprocess.run(
                [west, "init", "-m", url, "--mr", init_branch, zephyr_dir],
                capture_output=True, text=True)
            if ret.returncode != 0:
                logger.error(f"west init failed: {ret.stderr}")
                return False

            if init_branch != rev:
                zephyr_repo = os.path.join(zephyr_dir, "zephyr")
                if subprocess.run(
                        ["git", "cat-file", "-e", f"{rev}^{{commit}}"],
                        cwd=zephyr_repo, capture_output=True).returncode != 0:
                    subprocess.run(
                        ["git", "fetch", "-q", "origin", rev],
                        cwd=zephyr_repo, capture_output=True, text=True)
                ret = subprocess.run(
                    ["git", "checkout", rev],
                    cwd=zephyr_repo, capture_output=True, text=True)
                if ret.returncode != 0:
                    logger.error(f"git checkout {rev} failed: {ret.stderr}")
                    return False
        else:
            _note_fetching("Zephyr", "running west update...")

        # Always run west update if marker is missing
        ret = subprocess.run(
            [west, "update"],
            cwd=zephyr_dir, capture_output=True, text=True)
        if ret.returncode != 0:
            logger.error(f"west update failed: {ret.stderr}")
            return False

        if not _ensure_lvgl(manifest, dl_dir, ws_dl_dir, zephyr_dir):
            return False

        # Mark as complete
        with open(west_done_marker, "w") as f:
            f.write(rev + "\n")

        update_symlink(link, zephyr_dir)
        _note_fetched("Zephyr")
        return True

    elif get_bool(config, "CONFIG_ZEPHYR_SOURCE_LOCAL"):
        path = get_str(config, "CONFIG_ZEPHYR_LOCAL_PATH")
        if path:
            return symlink_local(path,
                                 os.path.join(build_dir, "zephyr"), "Zephyr")
        logger.error("ZEPHYR_LOCAL_PATH not set")
        return False

    return False


def download_nuttx(config, dl_dir, build_dir, ws_dl_dir=None, manifest=None,
                   ove_dir=None):
    """Download NuttX kernel, apps, and CMSIS dependencies."""
    ok = True

    if get_bool(config, "CONFIG_NUTTX_SOURCE_GIT"):
        from . import nuttx as nuttx_dev

        kernel_dev = bool(ove_dir and nuttx_dev.is_dev_mode(ove_dir))
        apps_dev = bool(ove_dir and nuttx_dev.is_apps_dev_mode(ove_dir))
        if kernel_dev and not os.path.isdir(nuttx_dev.dev_copy(ove_dir)):
            logger.error(
                f"NuttX dev mode is enabled but {nuttx_dev.dev_copy(ove_dir)} "
                "is missing; run 'ove nuttx --modify' (or 'ove nuttx --reset')")
            return False
        if apps_dev and not os.path.isdir(nuttx_dev.apps_dev_copy(ove_dir)):
            logger.error(
                "NuttX apps dev mode is enabled but "
                f"{nuttx_dev.apps_dev_copy(ove_dir)} is missing; "
                "run 'ove nuttx --apps --modify' (or 'ove nuttx --apps --reset')")
            return False

        if kernel_dev:
            _note_up_to_date("NuttX (dev mode)")
        else:
            nuttx_url = get_component(manifest, "rtos", "nuttx", "kernel", "url")
            nuttx_rev = get_component(
                manifest, "rtos", "nuttx", "kernel", "version")
            if not nuttx_url or not nuttx_rev:
                logger.error("nuttx kernel version/url missing from manifest.yaml")
                ok = False
            else:
                dest, link, global_link = hashed_dir(
                    dl_dir, "nuttx", nuttx_rev, ws_dl_dir)
                ok = _git_fetch_rev(nuttx_url, nuttx_rev, dest, "NuttX") and ok
                if os.path.isdir(dest):
                    update_symlink(link, dest)
                    if global_link:
                        update_symlink(global_link, dest)

        if apps_dev:
            _note_up_to_date("NuttX apps (dev mode)")
        else:
            apps_url = get_component(manifest, "rtos", "nuttx", "apps", "url")
            apps_rev = get_component(
                manifest, "rtos", "nuttx", "apps", "version")
            if not apps_url or not apps_rev:
                logger.error("nuttx apps version/url missing from manifest.yaml")
                ok = False
            else:
                dest, link, global_link = hashed_dir(
                    dl_dir, "nuttx-apps", apps_rev, ws_dl_dir)
                ok = _git_fetch_rev(apps_url, apps_rev, dest, "NuttX apps") and ok
                if os.path.isdir(dest):
                    update_symlink(link, dest)
                    if global_link:
                        update_symlink(global_link, dest)

        cmsis5_url = get_component(manifest, "libraries", "cmsis5", "url")
        cmsis5_tag = get_component(
            manifest, "libraries", "cmsis5", "version")
        dest, link, global_link = hashed_dir(dl_dir, "CMSIS_5", cmsis5_tag, ws_dl_dir)
        ok = git_clone(cmsis5_url, cmsis5_tag, dest, "CMSIS-5") and ok
        if os.path.isdir(dest):
            update_symlink(link, dest)
            if global_link:
                update_symlink(global_link, dest)

        cmsis_dsp_url = get_component(
            manifest, "libraries", "cmsis-dsp", "url")
        cmsis_dsp_tag = get_component(
            manifest, "libraries", "cmsis-dsp", "version")
        dest, link, global_link = hashed_dir(dl_dir, "CMSIS-DSP", cmsis_dsp_tag, ws_dl_dir)
        ok = git_clone(cmsis_dsp_url, cmsis_dsp_tag, dest, "CMSIS-DSP") and ok
        if os.path.isdir(dest):
            update_symlink(link, dest)
            if global_link:
                update_symlink(global_link, dest)

        # External LVGL — NuttX no longer uses bundled nuttx-apps LVGL.
        ok = download_lvgl(manifest, dl_dir, ws_dl_dir) and ok

    elif get_bool(config, "CONFIG_NUTTX_SOURCE_LOCAL"):
        path = get_str(config, "CONFIG_NUTTX_LOCAL_PATH")
        if path:
            ok = symlink_local(path,
                               os.path.join(build_dir, "nuttx"), "NuttX") and ok
        else:
            logger.error("NUTTX_LOCAL_PATH not set")
            ok = False

    return ok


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


def download_zig_toolchain(config, dl_dir, toolchains_dir, manifest=None):
    """Download and extract Zig toolchain."""
    import platform

    version = get_component(manifest, "toolchains", "zig", "version")
    arch = platform.machine()
    if arch == "x86_64":
        zig_arch = "x86_64"
    elif arch == "aarch64":
        zig_arch = "aarch64"
    else:
        logger.error(f"unsupported architecture for Zig: {arch}")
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

    if not os.path.isfile(tarball_path):
        os.makedirs(dl_dir, exist_ok=True)
        _note_fetching("Zig", f"downloading {filename}...")
        try:
            _retry(
                lambda: urllib.request.urlretrieve(url, tarball_path,
                                                   _download_progress),
                "download Zig")
            _end_download_progress()
        except Exception as e:
            _end_download_progress()
            logger.error(f"download failed: {e}")
            if os.path.isfile(tarball_path):
                os.unlink(tarball_path)
            return False

    _note_fetching("Zig", "extracting...")
    os.makedirs(toolchains_dir, exist_ok=True)
    ret = subprocess.run(
        ["tar", "xf", tarball_path, "-C", toolchains_dir],
        capture_output=True, text=True)
    if ret.returncode != 0:
        logger.error(f"extraction failed: {ret.stderr}")
        return False

    _note_fetched("Zig")
    return True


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

    if (_zephyr_sdk_compiler(paths["sdk_dir"])
            and os.path.isfile(paths["cmake_config"])
            and os.path.isfile(paths["stamp"])):
        _note_up_to_date(f"Zephyr SDK {paths['version']}")
        return paths["sdk_dir"]

    os.makedirs(dl_dir, exist_ok=True)
    os.makedirs(toolchains_dir, exist_ok=True)

    if not os.path.isfile(paths["tarball"]):
        _note_fetching(f"Zephyr SDK {paths['version']}",
                       f"downloading {paths['filename']}...")
        try:
            _retry(
                lambda: urllib.request.urlretrieve(
                    paths["url"], paths["tarball"], _download_progress),
                "download Zephyr SDK")
            _end_download_progress()
        except Exception as e:
            _end_download_progress()
            logger.error(f"Zephyr SDK download failed: {e}")
            if os.path.isfile(paths["tarball"]):
                os.unlink(paths["tarball"])
            return None

    if not os.path.isdir(paths["sdk_dir"]):
        _note_fetching(f"Zephyr SDK {paths['version']}", "extracting...")
        ret = subprocess.run(
            ["tar", "xf", paths["tarball"], "-C", toolchains_dir],
            capture_output=True, text=True)
        if ret.returncode != 0:
            logger.error(f"Zephyr SDK extraction failed: {ret.stderr}")
            return None

    if (_zephyr_sdk_compiler(paths["sdk_dir"])
            and os.path.isfile(paths["cmake_config"])):
        with open(paths["stamp"], "w") as f:
            f.write(paths["version"] + "\n")
        _note_fetched(f"Zephyr SDK {paths['version']}")
        return paths["sdk_dir"]

    if not os.path.isfile(paths["setup"]):
        logger.error(f"Zephyr SDK setup script not found: {paths['setup']}")
        return None

    if not _zephyr_sdk_compiler(paths["sdk_dir"]):
        _note_fetching(f"Zephyr SDK {paths['version']}",
                       f"setting up {ZEPHYR_SDK_TARGET}...")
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

    _note_fetched(f"Zephyr SDK {paths['version']}")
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
    if os.path.isfile(launcher):
        _note_up_to_date(f"Renode {version}")
        return launcher

    os.makedirs(dl_dir, exist_ok=True)
    os.makedirs(renode_root, exist_ok=True)

    filename = url.rsplit("/", 1)[-1]
    tarball = os.path.join(dl_dir, filename)

    if not os.path.isfile(tarball):
        _note_fetching(f"Renode {version}", f"downloading {filename}...")
        try:
            _retry(
                lambda: urllib.request.urlretrieve(url, tarball,
                                                   _download_progress),
                "download renode")
            _end_download_progress()
        except Exception as e:  # noqa: BLE001
            _end_download_progress()
            logger.warning(f"Renode download failed: {e}")
            if os.path.isfile(tarball):
                os.unlink(tarball)
            return None

    _note_fetching(f"Renode {version}", "extracting...")
    ret = subprocess.run(["tar", "xzf", tarball, "-C", renode_root],
                         capture_output=True, text=True)
    if ret.returncode != 0:
        logger.warning(f"Renode extraction failed: {ret.stderr.strip()}")
        return None

    if not os.path.isfile(launcher):
        logger.warning(
            f"Renode: extraction completed but launcher not found at {launcher}")
        return None

    _note_fetched(f"Renode {version}")
    return launcher


def _sha256_file(path):
    """Return the hex SHA-256 of a file."""
    digest = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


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

    out_dir = qemu_dir(ove_dir, tools_dir, kind, manifest)
    if qemu_ready(out_dir, kind):
        _note_up_to_date(f"QEMU-{kind} {version}")
        return out_dir

    os.makedirs(dl_dir, exist_ok=True)
    tarball = os.path.join(dl_dir, url.rsplit("/", 1)[-1])
    if not os.path.isfile(tarball):
        _note_fetching(f"QEMU-{kind} {version}",
                       f"downloading {os.path.basename(tarball)}...")
        try:
            _retry(
                lambda: urllib.request.urlretrieve(url, tarball,
                                                   _download_progress),
                "download qemu")
            _end_download_progress()
        except Exception as e:  # noqa: BLE001
            _end_download_progress()
            logger.warning(f"QEMU download failed: {e}")
            if os.path.isfile(tarball):
                os.unlink(tarball)
            return None

    if sha256 and _sha256_file(tarball) != sha256:
        logger.error(f"QEMU-{kind}: {tarball} does not match the manifest "
                     "sha256 — delete it to download again")
        return None

    script = _qemu_recipe(ove_dir, kind)[0]
    work_dir = os.path.join(tools_dir, _QEMU_KINDS[kind][1], "work")
    hint = (" (this takes several minutes; the container image is cached "
            "afterwards)" if kind == "wasm" else "")
    _note_fetching(f"QEMU-{kind} {version}", f"building{hint}")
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
    _note_fetched(f"QEMU-{kind} {version}")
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
    tflm_url = get_component(manifest, "libraries", "tflm", "url")
    tflm_rev = get_component(manifest, "libraries", "tflm", "version")
    if not tflm_url or not tflm_rev:
        logger.error("TFLM URL or version not set in manifest.yaml")
        return False

    dest, link, global_link = hashed_dir(dl_dir, "tflite-micro",
                                         tflm_rev, ws_dl_dir)
    # TFLM uses a commit hash, not a tag — can't shallow clone.
    # Do a full clone then checkout the specific commit.
    ok = True
    fetched = False
    if not os.path.isdir(dest):
        _note_fetching("TFLM", f"cloning ({tflm_rev[:12]})...")
        ret = subprocess.run(
            ["git", "clone", tflm_url, dest],
            capture_output=True, text=True)
        if ret.returncode != 0:
            logger.error(f"TFLM clone failed: {ret.stderr}")
            return False
        ret = subprocess.run(
            ["git", "checkout", tflm_rev],
            cwd=dest, capture_output=True, text=True)
        if ret.returncode != 0:
            logger.error(f"TFLM checkout {tflm_rev[:12]} failed: {ret.stderr}")
            return False
        logger.debug(f"TFLM: checked out {tflm_rev[:12]}")
        fetched = True

    if os.path.isdir(dest):
        update_symlink(link, dest)
        if global_link:
            update_symlink(global_link, dest)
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
                ok = False
            else:
                fetched = True
    if ok:
        if fetched:
            _note_fetched("TFLM")
        else:
            _note_up_to_date("TFLM")
    return ok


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
            lvgl_checked = get_bool(config, "CONFIG_ZEPHYR_SOURCE_WEST")
        elif get_bool(config, "CONFIG_OVE_RTOS_NUTTX"):
            ok = download_nuttx(config, ws.dl_dir, ws.build_dir,
                                ws.ws_dl_dir, manifest=manifest,
                                ove_dir=ws.ove_dir) and ok
            lvgl_checked = get_bool(config, "CONFIG_NUTTX_SOURCE_GIT")

        # The Linux personality rootfs builds the same way on every RTOS. Its
        # lvbench package needs LVGL even when the RTOS sources are local.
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
            lwip_url = get_component(manifest, "libraries", "lwip", "url")
            lwip_ver = get_component(manifest, "libraries", "lwip", "version")
            if lwip_url and lwip_ver:
                dest, link, glink = hashed_dir(ws.dl_dir, "lwip",
                                               lwip_ver, ws.ws_dl_dir)
                ok = git_clone(lwip_url, lwip_ver, dest, "lwIP") and ok
                if os.path.isdir(dest):
                    update_symlink(link, dest)
                    if glink:
                        update_symlink(glink, dest)

        # mbedTLS for TLS support
        if get_bool(config, "CONFIG_OVE_NET_TLS"):
            mbed_url = get_component(manifest, "libraries", "mbedtls", "url")
            mbed_ver = get_component(manifest, "libraries", "mbedtls", "version")
            if mbed_url and mbed_ver:
                dest, link, glink = hashed_dir(ws.dl_dir, "mbedtls",
                                               mbed_ver, ws.ws_dl_dir)
                ok = git_clone(mbed_url, mbed_ver, dest, "mbedTLS") and ok
                if os.path.isdir(dest):
                    update_symlink(link, dest)
                    if glink:
                        update_symlink(glink, dest)

        # ETL (Embedded Template Library) — header-only fixed-capacity
        # containers for C++ apps.  Header-only, no build, no link.  Always
        # pulled in when the app language is C++ regardless of RTOS backend.
        if get_bool(config, "CONFIG_OVE_APP_LANG_CXX"):
            etl_url = get_component(manifest, "libraries", "etl", "url")
            etl_ver = get_component(manifest, "libraries", "etl", "version")
            if etl_url and etl_ver:
                dest, link, glink = hashed_dir(ws.dl_dir, "etl",
                                               etl_ver, ws.ws_dl_dir)
                ok = git_clone(etl_url, etl_ver, dest, "ETL") and ok
                if os.path.isdir(dest):
                    update_symlink(link, dest)
                    if glink:
                        update_symlink(glink, dest)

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


def cmd_download(args):
    """CLI entry point for 'ove download'."""
    ws = Workspace()
    if getattr(args, "dry_run", False):
        ws.require_config()
        if getattr(args, "quiet", False):
            return
        from . import (buildroot as buildroot_dev, lxp as lxp_dev,
                       nuttx as nuttx_dev, zephyr as zephyr_dev)
        wanted = []
        if get_bool(ws.config, "CONFIG_OVE_RTOS_FREERTOS"):
            wanted += ["FreeRTOS-Kernel", "STM32CubeF7", "lvgl"]
        elif get_bool(ws.config, "CONFIG_OVE_RTOS_ZEPHYR"):
            z_label = ("zephyr-workspace (dev mode)"
                       if zephyr_dev.is_dev_mode(ws.ove_dir)
                       else "zephyr-workspace")
            wanted += ["zephyr-sdk", z_label, "lvgl"]
        elif get_bool(ws.config, "CONFIG_OVE_RTOS_NUTTX"):
            n_label = ("nuttx (dev mode)"
                       if nuttx_dev.is_dev_mode(ws.ove_dir)
                       else "nuttx")
            a_label = ("nuttx-apps (dev mode)"
                       if nuttx_dev.is_apps_dev_mode(ws.ove_dir)
                       else "nuttx-apps")
            wanted += [n_label, a_label, "lvgl",
                       "CMSIS_5", "CMSIS-DSP"]
        if get_bool(ws.config, "CONFIG_OVE_INFER"):
            wanted.append("tflite-micro")
        if get_bool(ws.config, "CONFIG_OVE_NET"):
            wanted += ["lwip", "mbedtls"]
        if get_bool(ws.config, "CONFIG_OVE_LINUX"):
            lxp_label = "lxp (dev mode)" if lxp_dev.is_dev_mode(ws.ove_dir) else "lxp"
            br_label = ("buildroot (dev mode)"
                        if buildroot_dev.is_dev_mode(ws.ove_dir)
                        else "buildroot")
            for item in ("lvgl", lxp_label, br_label):
                if item not in wanted:
                    wanted.append(item)
        write_stdout_safe(f"[dry-run] would download into {sanitize_text(ws.ws_dl_dir)}\n")
        for name in wanted:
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

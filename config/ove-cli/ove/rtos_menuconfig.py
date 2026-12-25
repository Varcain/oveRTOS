# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""RTOS native menuconfig — Buildroot-style nested config layering."""

import os
import shutil
import sys

from . import venv
from .configure import configure_all
from .board_yaml import nuttx_board_config, zephyr_board as yaml_zephyr_board
from .utils import apply_defconfig_overlay, diff_configs, run
from .workspace import Workspace, get_bool


def merge_rtos_config_layers(ws, rtos):
    """Merge config layers 1-3 into a single file.

    Layer stack (lowest to highest priority):
      1. oveRTOS template base  (generated/nuttx_defconfig or generated/prj.conf)
      2. Board overlay          (NuttX only — Zephyr auto-detects boards/*.conf)
      3. App overlay            (apps/<app>/nuttx_defconfig or apps/<app>/prj.conf)

    Layer 4 (rtos.config) is NOT included here. Callers apply it separately
    so the reference snapshot (layers 1-3 only) can be taken first.

    Returns the path to the merged file in ws.gen_dir.
    """
    os.makedirs(ws.gen_dir, exist_ok=True)

    if rtos == "nuttx":
        return _merge_nuttx_layers(ws)
    elif rtos == "zephyr":
        return _merge_zephyr_layers(ws)
    else:
        return None


def _merge_nuttx_layers(ws):
    """Merge NuttX defconfig layers 1-3 into gen_dir/merged_nuttx_defconfig.

    Board overlay layer:
      ove_board_defconfig            — always applied
      ove_board_defconfig.<feature>  — applied only when CONFIG_OVE_<FEATURE>
                                       is set in the oveRTOS workspace config
                                       (e.g. ove_board_defconfig.net loads
                                       when CONFIG_OVE_NET=y).  Lets a board
                                       contribute hardware-specific NuttX
                                       symbols (e.g. STM32F7_ETHMAC) only
                                       when the relevant oveRTOS feature is
                                       enabled — without those guards the
                                       extra symbols would `select` other
                                       NuttX options (NETDEVICES) and break
                                       olddefconfig for apps that don't
                                       enable the feature.
    """
    base = os.path.join(ws.gen_dir, "nuttx_defconfig")
    merged = os.path.join(ws.gen_dir, "merged_nuttx_defconfig")

    if not os.path.isfile(base):
        print("error: generated/nuttx_defconfig not found. "
              "Run 'ove configure' first.")
        sys.exit(1)

    shutil.copy2(base, merged)

    # Layer 2: board overlay
    if ws.board_dir:
        board_nuttx_dir = os.path.join(ws.board_dir, "nuttx")
        board_overlay = os.path.join(board_nuttx_dir, "ove_board_defconfig")
        if os.path.isfile(board_overlay):
            apply_defconfig_overlay(merged, board_overlay)

        # Layer 2b: feature-conditional board overlays.  Loaded when
        # CONFIG_OVE_<FEATURE> is true in the oveRTOS workspace config.
        if os.path.isdir(board_nuttx_dir):
            for fname in sorted(os.listdir(board_nuttx_dir)):
                if not fname.startswith("ove_board_defconfig."):
                    continue
                feature = fname[len("ove_board_defconfig."):]
                if not feature:
                    continue
                kconfig_key = f"CONFIG_OVE_{feature.upper()}"
                if get_bool(ws.config, kconfig_key):
                    apply_defconfig_overlay(merged,
                        os.path.join(board_nuttx_dir, fname))

    # Layer 3: app overlay (board-specific takes priority over generic)
    if ws.app_dir:
        board_specific = os.path.join(ws.app_dir, "nuttx",
                                      ws.board_name + "_defconfig")
        generic = os.path.join(ws.app_dir, "nuttx_defconfig")
        app_overlay = board_specific if os.path.isfile(board_specific) \
            else generic
        if os.path.isfile(app_overlay):
            apply_defconfig_overlay(merged, app_overlay)

    return merged


def _merge_zephyr_layers(ws):
    """Merge Zephyr prj.conf layers 1+3 into gen_dir/merged_prj.conf.

    Layer 2 (board overlay) is skipped — Zephyr auto-detects
    boards/<boardname>.conf via its CMake build system.
    """
    base = os.path.join(ws.gen_dir, "prj.conf")
    merged = os.path.join(ws.gen_dir, "merged_prj.conf")

    if not os.path.isfile(base):
        print("error: generated/prj.conf not found. "
              "Run 'ove configure' first.")
        sys.exit(1)

    shutil.copy2(base, merged)

    # Layer 3: app overlay (concatenate — later values override)
    if ws.app_dir:
        app_overlay = os.path.join(ws.app_dir, "prj.conf")
        if os.path.isfile(app_overlay):
            with open(merged, "a") as out, open(app_overlay) as inp:
                out.write("\n# --- App overlay ---\n")
                out.write(inp.read())

    return merged


def write_zephyr_merged_conf(ws):
    """Merge layers 1, 3, and optional 4 (rtos.config) into merged_prj.conf.

    Returns the absolute path to the merged file for -DEXTRA_CONF_FILE,
    or None if no base config was produced.
    """
    merged = merge_rtos_config_layers(ws, "zephyr")
    if not merged:
        return None

    # Layer 4: user customizations (append to merged)
    if os.path.isfile(ws.rtos_config_path):
        with open(merged, "a") as out, open(ws.rtos_config_path) as inp:
            out.write("\n# --- User customizations ---\n")
            out.write(inp.read())

    return os.path.abspath(merged)


def _run_menuconfig_and_save_delta(ws, label, config_path, ref_path, cmd, env):
    """Launch native menuconfig and persist any delta against ref_path."""
    with open(config_path) as f:
        pre_content = f.read()

    print(f"=== Launching {label} native menuconfig ===")
    print("  Save and exit to apply changes. Exit without saving to cancel.")
    result = run(cmd, env=env, check=False)

    if result.returncode != 0:
        print(f"error: {label} menuconfig exited with code {result.returncode}")
        sys.exit(result.returncode)

    with open(config_path) as f:
        post_content = f.read()

    if pre_content == post_content:
        print("No changes made.")
        return

    delta = diff_configs(ref_path, config_path)
    if delta:
        with open(ws.rtos_config_path, "w") as f:
            f.write(delta)
        n = sum(1 for line in delta.splitlines()
                if line.startswith("CONFIG_") or line.startswith("# CONFIG_"))
        print(f"{n} options changed, saved to {ws.rtos_config_path}")
    else:
        if os.path.isfile(ws.rtos_config_path):
            os.unlink(ws.rtos_config_path)
        print("All changes reverted to base config. rtos.config removed.")


def _run_nuttx_menuconfig(ws, env):
    """NuttX native menuconfig flow (CMake-based)."""
    from .build import (_check_rtos_sources, _drop_stale_cmake_cache,
                        _find_cmake, _nuttx_build_env,
                        _nuttx_cmake_configure_args, _setup_nuttx_build_tree,
                        _write_nuttx_defconfig)

    _check_rtos_sources(ws, "nuttx")
    nuttx_src, apps_src = _setup_nuttx_build_tree(ws, env)
    cmake_build = os.path.join(ws.build_dir, "nuttx-cmake")
    _drop_stale_cmake_cache(cmake_build, nuttx_src, apps_dir=apps_src)
    os.makedirs(cmake_build, exist_ok=True)

    # Resolve NuttX board config
    nuttx_board_cfg = nuttx_board_config(ws.board_dir)
    if not nuttx_board_cfg:
        print(f"error: no rtos.nuttx in {ws.board_name}/board.yaml")
        sys.exit(1)

    # Layers 1-3 over the board defconfig, in the workspace
    defconfig = _write_nuttx_defconfig(ws, nuttx_src, nuttx_board_cfg,
                                       user_layer=False)

    env = _nuttx_build_env(ws, env)

    # Ensure cmake is configured (creates .config from merged defconfig)
    cmake = _find_cmake()
    # Remove cached .config to force re-init from modified defconfig
    nuttx_config = os.path.join(cmake_build, ".config")
    if os.path.isfile(nuttx_config):
        os.unlink(nuttx_config)
    run(_nuttx_cmake_configure_args(cmake, ws, nuttx_src, apps_src,
                                    nuttx_board_cfg, defconfig),
        env=env, cwd=nuttx_src)

    # Snapshot reference (layers 1-3 only, no user customizations)
    ref_tmp = os.path.join(ws.gen_dir, ".nuttx_reference_config")
    shutil.copy2(nuttx_config, ref_tmp)

    # Layer 4: overlay existing rtos.config so menuconfig shows current state
    if os.path.isfile(ws.rtos_config_path):
        apply_defconfig_overlay(nuttx_config, ws.rtos_config_path)

    _run_menuconfig_and_save_delta(
        ws, "NuttX", nuttx_config, ref_tmp,
        [cmake, "--build", os.path.abspath(cmake_build), "-t", "menuconfig"],
        env)


def _run_zephyr_menuconfig(ws, env):
    """Zephyr native menuconfig flow."""
    venv.require_zephyr_python(ws.ove_dir)
    from .manifest import load_manifest
    from .build import (_check_rtos_sources, _prepare_zephyr_build_dir,
                        _resolve_zephyr_source, _zephyr_build_env)

    _check_rtos_sources(ws, "zephyr")
    manifest = load_manifest(ws.ove_dir)
    env = _zephyr_build_env(ws, env, manifest=manifest)

    board_dir = os.path.join(ws.board_dir, "zephyr")
    fw_build = os.path.join(ws.build_dir, "firmware")

    west = venv.bin_path(ws.ove_dir, "west")
    zephyr_ws = _resolve_zephyr_source(ws, manifest=manifest)
    if os.path.isdir(zephyr_ws):
        env["ZEPHYR_BASE"] = zephyr_ws
    _prepare_zephyr_build_dir(fw_build, zephyr_ws)

    zephyr_board = yaml_zephyr_board(ws.board_dir)
    if not zephyr_board:
        print(f"error: no rtos.zephyr.board in {ws.board_name}/board.yaml")
        sys.exit(1)

    # Layers 1-3: merge into gen_dir/merged_prj.conf (NO user layer yet)
    merged = os.path.abspath(merge_rtos_config_layers(ws, "zephyr"))

    cmake_only_cmd = [
        west, "build", "--cmake-only",
        "-b", zephyr_board, "-d", fw_build, board_dir,
        "--", f"-DOVE_DIR={ws.ove_dir}",
        f"-DOVE_APP_DIR={ws.app_dir}",
        f"-DOVE_GEN_DIR={ws.gen_dir}",
        f"-DEXTRA_CONF_FILE={merged}",
    ]

    # cmake-only build with base config -> generates reference .config
    print("  Preparing Zephyr build tree (cmake-only)...")
    run(cmake_only_cmd, env=env)

    # Snapshot reference (base only)
    zephyr_config = os.path.join(fw_build, "zephyr", ".config")
    ref_tmp = os.path.join(ws.gen_dir, ".zephyr_reference_config")
    shutil.copy2(zephyr_config, ref_tmp)

    # Layer 4: if rtos.config exists, append to merged and re-run cmake-only
    if os.path.isfile(ws.rtos_config_path):
        with open(merged, "a") as out, open(ws.rtos_config_path) as inp:
            out.write("\n# --- User customizations ---\n")
            out.write(inp.read())
        run(cmake_only_cmd, env=env)

    _run_menuconfig_and_save_delta(
        ws, "Zephyr", zephyr_config, ref_tmp,
        [west, "build", "-t", "menuconfig", "-d", fw_build],
        env)


def cmd_rtos_menuconfig(args):
    """CLI entry point for 'ove rtos-menuconfig'."""
    # Check explicit RTOS argument before requiring config
    explicit_rtos = getattr(args, "rtos", None)

    if explicit_rtos == "freertos":
        print(f"Note: {explicit_rtos} does not have native menuconfig.")
        print("Use 'make menuconfig' to configure via oveRTOS.")
        sys.exit(0)

    if explicit_rtos and explicit_rtos not in ("nuttx", "zephyr"):
        print(f"error: unknown RTOS '{explicit_rtos}'. Supported: nuttx, zephyr")
        sys.exit(1)

    ws = Workspace()
    ws.require_config()
    ws.ensure_dirs()

    rtos = explicit_rtos or ws.rtos
    if not rtos:
        print("error: no RTOS selected in .config")
        sys.exit(1)

    if rtos == "freertos":
        print(f"Note: {rtos} does not have native menuconfig.")
        print("Use 'make menuconfig' to configure via oveRTOS.")
        sys.exit(0)

    if rtos not in ("nuttx", "zephyr"):
        print(f"error: unknown RTOS '{rtos}'. Supported: nuttx, zephyr")
        sys.exit(1)

    # Regenerate templates (fresh by construction)
    print("=== Regenerating config templates ===")
    configure_all(ws)
    # The board CMake configure embeds the staged Linux rootfs.
    if get_bool(ws.config, "CONFIG_OVE_LINUX"):
        from .build import _stage_linux_rootfs
        _stage_linux_rootfs(ws)

    env = ws.toolchain_env()

    if rtos == "nuttx":
        _run_nuttx_menuconfig(ws, env)
    elif rtos == "zephyr":
        _run_zephyr_menuconfig(ws, env)

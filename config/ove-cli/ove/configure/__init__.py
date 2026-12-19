# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Configuration generation package.

Split out of the original ``configure.py`` for navigability:

- :mod:`templates`   — Jinja2 rendering of ove_config.h / .cmake / RTOS configs
- :mod:`board_desc`  — board.yaml -> board_desc.h
- :mod:`assets`      — app.yaml + image pipeline -> app_sources.cmake
"""

import json
import os

from .templates import render_template, generate_configs
from .board_desc import generate_board_desc
from .assets import generate_app_sources

# Records the .config that generated/ was rendered from; read back by
# ove build to refuse a stale configuration.
CONFIG_SENTINEL = ".config_generated_sha256"

__all__ = [
    "render_template",
    "generate_configs",
    "generate_board_desc",
    "generate_app_sources",
    "configure_all",
    "cmd_configure",
]


def configure_all(ws):
    """Run full configuration: board desc + app sources + template generation."""
    from ..ui import current_ui, rel_path

    if hasattr(ws, "reload_config"):
        ws.reload_config()
    ws.require_config()
    rendered_sha = getattr(ws, "config_sha256", None)
    ws.ensure_dirs()
    _invalidate_generated_config(ws)
    ui = current_ui()
    if ui is not None:
        ui.start_phase("Configure", "generating files")

    generated: list[str] = []
    board_path = generate_board_desc(ws)
    if board_path:
        generated.append(board_path)
    app_paths = generate_app_sources(ws)
    if app_paths:
        generated.extend(app_paths)
    if ui is None:
        print("=== Generating configuration ===")
    else:
        ui.set_task("Rendering templates")
    tmpl_paths = generate_configs(ws)
    if tmpl_paths:
        generated.extend(tmpl_paths)
    preset_path = _emit_cmake_user_presets(ws)
    if preset_path:
        generated.append(preset_path)
    _record_generated_config(ws, expected_sha=rendered_sha)

    if ui is not None:
        if ui.verbose:
            for p in generated:
                ui.note(f"generated {rel_path(p, ws.ove_dir)}")
        noun = "file" if len(generated) == 1 else "files"
        ui.finish_phase(f"{len(generated)} {noun} generated")


def _invalidate_generated_config(ws):
    """Mark generated/ incomplete before modifying any generated files."""
    os.makedirs(ws.workspace_dir, exist_ok=True)
    path = os.path.join(ws.workspace_dir, CONFIG_SENTINEL)
    with open(path, "w") as f:
        f.write("incomplete\n")


def _record_generated_config(ws, expected_sha=None):
    """Stamp which .config the files in generated/ were rendered from.

    Nothing re-runs configure automatically, and a generated header left over
    from a previous configuration is still perfectly valid C — so a build after
    a .config change silently compiles the old configuration. 'ove build'
    compares this stamp to catch that.

    Hash rather than mtime: .config is a symlink that defconfig repoints
    between workspaces, so its timestamp does not advance monotonically and an
    older-but-different config would compare as current.
    """
    import logging
    import sys
    from ..utils import hash_file

    cfg_path = getattr(ws, "workspace_config_path", ws.config_path)
    on_disk = hash_file(cfg_path)
    if expected_sha is not None and on_disk != expected_sha:
        logging.getLogger("ove").error(
            ".config changed while 'ove configure' was rendering; "
            "re-run 'ove configure'.")
        sys.exit(1)
    stamp = expected_sha or on_disk
    path = os.path.join(ws.workspace_dir, CONFIG_SENTINEL)
    with open(path, "w") as f:
        f.write(stamp + "\n")


def _emit_cmake_user_presets(ws):
    """Write a CMakeUserPresets.json at repo root for IDE consumption.

    The preset points at whichever workspace was just configured. IDEs
    (VS Code CMake Tools, CLion) pick this up automatically and can
    configure / build without going through `make` or `ove build`.
    """
    if ws.is_isolated or ws.rtos == "nuttx":
        # NuttX wraps cmake itself; an external preset would just confuse
        # CLion when it tries to invoke without nuttx-cmake's build glue.
        return
    board_dir = ws.board_dir
    if not board_dir:
        return

    binary_dir = os.path.join(ws.build_dir, "firmware")
    cache_vars = {
        "OVE_DIR": ws.ove_dir,
        "OVE_GEN_DIR": ws.gen_dir,
        "OVE_DL_DIR": ws.ws_dl_dir,
        "BOARD_DIR": board_dir,
    }
    if ws.app_dir:
        cache_vars["OVE_APP_DIR"] = ws.app_dir
    if ws.toolchain_dir:
        cache_vars["OVE_TOOLCHAIN_DIR"] = ws.toolchain_dir
    if ws.rtos == "freertos":
        # The compiler ABI is consumed by CMake's toolchain file before
        # project() and before generated ove_config.cmake can be included.
        cache_vars["OVE_ARM_FLOAT_ABI"] = ws.arm_float_abi
    toolchain_file = os.path.join(board_dir, "cmake", "arm-none-eabi.cmake")
    if os.path.isfile(toolchain_file):
        cache_vars["CMAKE_TOOLCHAIN_FILE"] = toolchain_file

    preset_name = (
        f"ove-{ws.board_name or 'unknown'}-{ws.rtos or 'unknown'}"
        f"-{os.path.basename(ws.app_dir) if ws.app_dir else 'noapp'}"
    )
    presets = {
        "version": 6,
        "cmakeMinimumRequired": {
            "major": 3, "minor": 25, "patch": 0,
        },
        "configurePresets": [{
            "name": preset_name,
            "displayName": f"oveRTOS - {preset_name}",
            "description": (
                "Generated by `ove configure`. Re-run after switching "
                "workspace; this file is gitignored."),
            "binaryDir": binary_dir,
            "generator": "Unix Makefiles",
            "cacheVariables": cache_vars,
        }],
        "buildPresets": [{
            "name": preset_name,
            "configurePreset": preset_name,
        }],
    }
    from ..ui import current_ui, rel_path

    out = os.path.join(ws.ove_dir, "CMakeUserPresets.json")
    with open(out, "w") as f:
        json.dump(presets, f, indent=2)
        f.write("\n")
    if current_ui() is None:
        print(f"  Generated: {rel_path(out, ws.ove_dir)}")
    return out


def cmd_configure(args):
    """CLI entry point for 'ove configure'."""
    from ..ui import BuildUI, sanitize_text, target_header, write_stdout_safe
    from ..workspace import Workspace

    ws = Workspace()
    if getattr(args, "dry_run", False):
        ws.require_config()
        if getattr(args, "quiet", False):
            return
        write_stdout_safe(
            f"[dry-run] would generate config for {sanitize_text(ws.rtos)}\n"
            f"[dry-run] gen dir:    {sanitize_text(ws.gen_dir)}\n"
        )
        targets = ["ove_config.h", "ove_config.cmake"]
        if ws.rtos == "freertos":
            targets.append("FreeRTOSConfig.h")
        elif ws.rtos == "zephyr":
            targets.append("prj.conf")
        elif ws.rtos == "nuttx":
            targets.append("nuttx_defconfig")
        if ws.app_dir:
            targets.append("app_sources.cmake")
        if ws.board_dir:
            targets.append("board_desc.h")
        for target in targets:
            path = os.path.join(ws.gen_dir, target)
            write_stdout_safe(f"[dry-run]   -> {sanitize_text(path)}\n")
        return
    ws.require_config()
    title, tags = target_header(ws)
    with BuildUI(
        ["Configure"],
        title=title,
        tags=tags,
        verbose=getattr(args, "verbose", False),
        quiet=getattr(args, "quiet", False),
        ove_dir=ws.ove_dir,
    ):
        configure_all(ws)

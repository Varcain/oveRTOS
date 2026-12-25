# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Jinja2-based rendering of the ove / RTOS configuration files.

Produces: ``ove_config.h``, ``ove_config.cmake``, ``FreeRTOSConfig.h``,
``prj.conf``, ``nuttx_defconfig`` and (when inference is enabled) the
generated model C arrays under ``gen_dir/generated_models/``.
"""

import glob
import json
import os
import re
import subprocess
import sys

import yaml
from jinja2 import Environment, FileSystemLoader

from ..workspace import get_bool, get_str


def _gcc_sysroot_cached(cc, cxx, cache_path):
    """Cache `gcc -print-*` output keyed on compiler path + mtime.

    The four subprocess calls aren't slow individually but they're waste
    on an otherwise-untouched configure run, and cross compilers on
    network filesystems add latency.
    """
    cc_mtime = os.path.getmtime(cc)
    cxx_mtime = os.path.getmtime(cxx)
    key = {"cc": cc, "cxx": cxx, "cc_mtime": cc_mtime, "cxx_mtime": cxx_mtime}
    if os.path.isfile(cache_path):
        try:
            with open(cache_path) as f:
                cached = json.load(f)
            if all(cached.get(k) == v for k, v in key.items()):
                return (cached["builtin"], cached["sysroot"],
                        cached["ver"], cached["machine"])
        except (OSError, json.JSONDecodeError, KeyError):
            pass

    builtin = subprocess.check_output(
        [cc, "-print-file-name=include"], text=True).strip()
    sysroot = os.path.realpath(subprocess.check_output(
        [cxx, "-print-sysroot"], text=True).strip())
    ver = subprocess.check_output(
        [cxx, "-dumpversion"], text=True).strip()
    machine = subprocess.check_output(
        [cxx, "-dumpmachine"], text=True).strip()

    os.makedirs(os.path.dirname(cache_path), exist_ok=True)
    with open(cache_path, "w") as f:
        json.dump({**key, "builtin": builtin, "sysroot": sysroot,
                   "ver": ver, "machine": machine}, f)
    return builtin, sysroot, ver, machine


def render_template(env, template_name, output_path, config):
    """Render a Jinja2 template to a file."""
    try:
        template = env.get_template(template_name)
    except Exception as e:
        from ..ui import current_ui
        msg = f"Error loading template {template_name}: {e}"
        ui = current_ui()
        if ui is not None:
            ui.error(msg)
        else:
            print(msg)
        sys.exit(1)

    content = template.render(config=config)
    with open(output_path, "w") as f:
        f.write(content)


def guest_slots(text):
    """Parse CONFIG_OVE_LINUX_GUEST_SLOTS ("1x2M 6x512K") into pool classes.

    Returns None for an empty string, else the classes as (size, count)
    pairs with equal sizes merged, largest first, as LXP requires.
    """
    counts = {}
    for token in text.split():
        m = re.fullmatch(r"(\d+)x(\d+)([KM])", token)
        size = int(m[2]) << (10 if m[3] == "K" else 20) if m else 0
        if not m or int(m[1]) < 1 or size < 32 or size & (size - 1):
            from ..ui import current_ui
            msg = (
                f"Error: CONFIG_OVE_LINUX_GUEST_SLOTS: bad slot class '{token}'"
                " (want <count>x<size>K|M with a power-of-two size, e.g. 1x2M)"
            )
            ui = current_ui()
            if ui is not None:
                ui.error(msg)
            else:
                print(msg)
            sys.exit(1)
        counts[size] = counts.get(size, 0) + int(m[1])
    if not counts:
        return None
    classes = sorted(counts.items(), reverse=True)
    return {"classes": classes, "regions": sum(c for _, c in classes),
            "largest": classes[0][0], "bytes": sum(s * c for s, c in classes)}


def generate_configs(ws):
    """Generate configuration files from .config using Jinja2 templates."""
    config = ws.config
    output_dir = ws.gen_dir
    templates_dir = os.path.join(ws.ove_dir, "config", "templates")
    os.makedirs(output_dir, exist_ok=True)

    env = Environment(
        loader=FileSystemLoader(templates_dir),
        keep_trailing_newline=True,
        trim_blocks=True,
        lstrip_blocks=True,
    )

    # Helper functions available in templates
    env.globals["get_bool"] = lambda k, d=False: get_bool(config, k, d)
    from ..workspace import get_int
    env.globals["get_int"] = lambda k, d=0: get_int(config, k, d)
    env.globals["get_str"] = lambda k, d="": get_str(config, k, d)
    env.globals["config"] = config
    # board.yaml, for settings the RTOS config takes from the board.
    board = {}
    if ws.board_dir:
        board_yaml = os.path.join(ws.board_dir, "board.yaml")
        if os.path.isfile(board_yaml):
            with open(board_yaml) as f:
                board = yaml.safe_load(f) or {}
    env.globals["board"] = board
    # Kept out of `config`, whose every key ove_config.h defines.
    slots = get_str(config, "CONFIG_OVE_LINUX_GUEST_SLOTS")
    if not slots and get_bool(config, "CONFIG_OVE_LINUX_QTMUSIC"):
        slots = "1x2M 7x512K"
    env.globals["lxp_slots"] = guest_slots(slots)

    # NuttX + C++/inference: discover GCC C++ sysroot paths so cmake
    # doesn't have to introspect the compiler on every invocation.
    is_nuttx = get_bool(config, "CONFIG_OVE_RTOS_NUTTX")
    needs_cxx = (get_bool(config, "CONFIG_OVE_APP_LANG_CXX")
                 or get_bool(config, "CONFIG_OVE_INFER"))
    if is_nuttx and needs_cxx and ws.toolchain_dir:
        cross = get_str(config, "CONFIG_OVE_CROSS_COMPILE", "arm-none-eabi-")
        cc = os.path.join(ws.toolchain_dir, "bin", cross + "gcc")
        cxx = os.path.join(ws.toolchain_dir, "bin", cross + "g++")
        if os.path.isfile(cc) and os.path.isfile(cxx):
            cache_path = os.path.join(ws.gen_dir, ".gcc_sysroot_cache.json")
            builtin, sysroot, ver, machine = _gcc_sysroot_cached(
                cc, cxx, cache_path)
            cxx_base = os.path.join(sysroot, "include", "c++", ver)
            cxx_mach = os.path.join(cxx_base, machine)
            cxx_dirs = [cxx_base, cxx_mach]
            for d in glob.glob(os.path.join(cxx_mach, "thumb", "*", "*")):
                if os.path.isdir(d) and os.path.isfile(
                        os.path.join(d, "bits", "c++config.h")):
                    cxx_dirs.append(d)
            config["_GCC_BUILTIN_INC"] = builtin
            config["_GCC_CXX_DIRS"] = cxx_dirs
            from .. import nuttx as nuttx_dev
            nuttx_src = (
                nuttx_dev.nuttx_dir(ws.ove_dir)
                if nuttx_dev.is_dev_mode(ws.ove_dir)
                else nuttx_dev.pinned_nuttx_dir(ws)
            )
            config["_NUTTX_INC"] = os.path.join(nuttx_src, "include")
            libm = glob.glob(os.path.join(
                nuttx_src, "libs", "libm", "*", "include"))
            config["_NUTTX_LIBM_INC"] = libm[0] if libm else ""

    # Resolve lv_conf.h directory once so cmake doesn't repeat the search.
    if get_bool(config, "CONFIG_OVE_LVGL"):
        from .assets import find_board_lv_conf
        lv_conf = find_board_lv_conf(ws)
        if lv_conf:
            config["_LV_CONF_DIR"] = os.path.dirname(lv_conf)

    from ..ui import current_ui, rel_path

    ui = current_ui()
    generated: list[str] = []

    def _emit(path: str, label: str | None = None) -> None:
        generated.append(path)
        if ui is None:
            shown = label or rel_path(path, ws.ove_dir)
            print(f"  Generated: {shown}")

    # Always generate core config files
    p_h = os.path.join(output_dir, "ove_config.h")
    render_template(env, "ove_config.h.j2", p_h, config)
    _emit(p_h)

    p_cmake = os.path.join(output_dir, "ove_config.cmake")
    render_template(env, "ove_config.cmake.j2", p_cmake, config)
    _emit(p_cmake)

    # RTOS-specific config
    if get_bool(config, "CONFIG_OVE_RTOS_FREERTOS"):
        p_rtos = os.path.join(output_dir, "FreeRTOSConfig.h")
        render_template(env, "FreeRTOSConfig.h.j2", p_rtos, config)
        _emit(p_rtos)

    elif get_bool(config, "CONFIG_OVE_RTOS_ZEPHYR"):
        p_rtos = os.path.join(output_dir, "prj.conf")
        render_template(env, "prj.conf.j2", p_rtos, config)
        _emit(p_rtos)

    elif get_bool(config, "CONFIG_OVE_RTOS_NUTTX"):
        p_rtos = os.path.join(output_dir, "nuttx_defconfig")
        render_template(env, "nuttx_defconfig.j2", p_rtos, config)
        _emit(p_rtos)
        # ove_sources.mk is no longer needed — NuttX uses CMake with
        # ove_config.cmake (OVE_BACKEND_SOURCES) like the other RTOSes.

    # Generate model C arrays from .tflite files (pre-generated so they
    # are available at CMake configure time for all RTOSes).
    if get_bool(config, "CONFIG_OVE_INFER"):
        model_dir = os.path.join(ws.ove_dir, "models")
        gen_models_dir = os.path.join(output_dir, "generated_models")
        convert_script = os.path.join(model_dir, "convert.py")
        if os.path.isdir(model_dir) and os.path.isfile(convert_script):
            tflite_files = glob.glob(os.path.join(model_dir, "**/*.tflite"),
                                     recursive=True)
            if tflite_files:
                os.makedirs(gen_models_dir, exist_ok=True)
                result = subprocess.run(
                    [sys.executable, convert_script,
                     "--model-dir", model_dir,
                     "--output-dir", gen_models_dir],
                    capture_output=True, text=True)
                if result.returncode == 0:
                    model_files = sorted(
                        os.path.join(gen_models_dir, name)
                        for name in os.listdir(gen_models_dir)
                        if os.path.isfile(os.path.join(gen_models_dir, name))
                    )
                    generated.extend(model_files or [gen_models_dir])
                    if ui is None:
                        print(
                            f"  Generated: {rel_path(gen_models_dir, ws.ove_dir)}/ "
                            f"({len(tflite_files)} models)"
                        )
                else:
                    msg = f"model conversion failed: {result.stderr.strip()}"
                    if ui is not None:
                        ui.warn(msg)
                    else:
                        print(f"  Warning: {msg}")

    if ui is None:
        print("Config generation complete.")
    return generated

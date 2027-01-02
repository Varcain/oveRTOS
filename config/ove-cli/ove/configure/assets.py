# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""App-level asset pipeline.

- Image pipeline: PNG -> lv_image_dsc_t C arrays (+ aggregate .h / .rs)
- ``app_sources.cmake`` emission from ``app.yaml``
- Platform/board-specific source resolution
"""

import json
import os
import shutil
import subprocess
import sys

import jsonschema
import yaml
from jinja2 import Environment, FileSystemLoader


# ── lv_conf.h discovery ──────────────────────────────────────────────────

def find_board_lv_conf(ws):
    """Locate the board's lv_conf.h for LV_COLOR_DEPTH discovery.

    Returns the absolute path or None if not found. Searches the same
    candidate locations that `config/cmake/ove_rust.cmake` uses.
    """
    candidates = []
    board_dir = getattr(ws, "board_dir", None) or (
        os.path.join(ws.ove_dir, "boards", ws.board_name or "")
        if ws.board_name else None)
    if board_dir:
        rtos = ws.rtos
        subs = (rtos, f"{rtos}/inc") if rtos else ()
        for sub in subs + ("inc", "freertos/inc"):
            candidates.append(os.path.join(board_dir, sub, "lv_conf.h"))
        candidates.append(os.path.join(board_dir, "lv_conf.h"))

    for c in candidates:
        if c and os.path.isfile(c):
            return c
    return None


def _image_color_depth(ws):
    """Evaluate the board's LV_COLOR_DEPTH after includes and conditionals."""
    from ..ui import current_ui, decode_stream_bytes, sanitize_text, write_stdout_safe

    header = find_board_lv_conf(ws)
    if not header:
        return 32
    header = os.path.abspath(header)

    def fail(reason):
        message = sanitize_text(f"Cannot determine LV_COLOR_DEPTH from {header}: {reason}")
        ui = current_ui()
        if ui is not None:
            ui.error(message)
        else:
            write_stdout_safe(f"  Error: {message}\n")
        sys.exit(1)

    cc = shutil.which("gcc") or shutil.which("clang") or shutil.which("cc")
    if not cc:
        fail("install GCC or Clang on the host")

    probe = b"""
#ifndef LV_COLOR_DEPTH
#error LV_COLOR_DEPTH is missing
#elif (LV_COLOR_DEPTH) == 16
OVE_IMAGE_DEPTH_16
#elif (LV_COLOR_DEPTH) == 24
OVE_IMAGE_DEPTH_24
#elif (LV_COLOR_DEPTH) == 32
OVE_IMAGE_DEPTH_32
#else
#error unsupported LV_COLOR_DEPTH (expected 16, 24 or 32)
#endif
"""
    try:
        result = subprocess.run(
            [cc, "-E", "-P", "-x", "c", "-I", os.path.join(ws.ove_dir, "include"),
             "-include", header, "-"],
            input=probe, capture_output=True, timeout=10)
    except (OSError, subprocess.TimeoutExpired) as exc:
        fail(str(exc))
    if result.returncode:
        fail(decode_stream_bytes(result.stderr).strip() or "preprocessing failed")

    # Included system headers can emit declarations before the probe.
    lines = result.stdout.rstrip().splitlines()
    for depth in (16, 24, 32):
        if lines and lines[-1].strip() == f"OVE_IMAGE_DEPTH_{depth}".encode():
            return depth
    fail("unexpected preprocessor output")


def _pick_image_format(color_depth):
    """Map LVGL color depth to a converter format name."""
    if color_depth == 16:
        return "rgb565"
    if color_depth == 24:
        return "rgb888"
    return "xrgb8888"


def _image_symbol_name(path):
    """Derive a C symbol name from an image path."""
    base = os.path.basename(path)
    name = os.path.splitext(base)[0]
    safe = "".join(c if c.isalnum() else "_" for c in name)
    if safe and safe[0].isdigit():
        safe = "_" + safe
    return safe


def _process_app_images(ws, app, app_dir):
    """Convert every image listed in app.yaml to a C array.

    Returns ``(generated_c, generated_files)`` — the generated ``.c`` paths
    (for ``APP_GENERATED_IMAGE_SOURCES``) and all generated image files (``.c``,
    ``.h``, aggregate header, and Rust glue) — or ``[]`` when no images are
    configured or the converter script is missing.
    """
    images = app.get("images") or []
    if not images:
        return []

    color_depth = _image_color_depth(ws)
    fmt = _pick_image_format(color_depth)

    gen_images_dir = os.path.join(ws.gen_dir, "generated_images")
    os.makedirs(gen_images_dir, exist_ok=True)

    from ..ui import current_ui, decode_stream_bytes, rel_path, sanitize_text, write_stdout_safe

    ui = current_ui()
    convert_script = os.path.join(
        ws.ove_dir, "scripts", "lvgl_img_conv.py")
    if not os.path.isfile(convert_script):
        msg = f"image converter missing at {convert_script}"
        if ui is not None:
            ui.warn(msg)
        else:
            write_stdout_safe(f"Warning: {sanitize_text(msg)}\n")
        return []

    if ui is not None:
        ui.set_task(f"Generating {len(images)} image assets ({fmt})")
    else:
        print("=== Generating image assets ===")
        print(f"  Format: {fmt} (LV_COLOR_DEPTH={color_depth})")

    generated_c = []
    h_symbols = []
    conv_env = {**os.environ, "PYTHONIOENCODING": "utf-8"}
    for rel_path_img in images:
        abs_path = rel_path_img if os.path.isabs(rel_path_img) else \
            os.path.join(app_dir, rel_path_img)
        if not os.path.isfile(abs_path):
            if ui is not None:
                ui.error(f"image not found: {abs_path}")
            else:
                write_stdout_safe(
                    f"  Error: image not found: {sanitize_text(abs_path)}\n"
                )
            sys.exit(1)
        sym = _image_symbol_name(rel_path_img)
        result = subprocess.run(
            [sys.executable, convert_script,
             "--input", abs_path,
             "--output-dir", gen_images_dir,
             "--format", fmt,
             "--name", sym],
            capture_output=True, env=conv_env)
        stdout, stderr = result.stdout, result.stderr
        stdout = decode_stream_bytes(stdout) if isinstance(stdout, bytes) else (stdout or "")
        stderr = decode_stream_bytes(stderr) if isinstance(stderr, bytes) else (stderr or "")
        if result.returncode != 0:
            if ui is not None:
                ui.error(f"error converting {abs_path}: {stderr.strip()}")
            else:
                write_stdout_safe(
                    f"  Error converting {sanitize_text(abs_path)}:\n"
                    f"{sanitize_text(stderr.strip())}\n"
                )
            sys.exit(1)
        if stdout:
            if ui is None:
                write_stdout_safe(sanitize_text(stdout.rstrip()) + "\n")
            elif ui.enabled and ui.verbose:
                ui.note(stdout.rstrip())
        generated_c.append(os.path.join(gen_images_dir, f"{sym}.c"))
        h_symbols.append(sym)

    # Emit an aggregate header users can `#include "generated_images/lvgl_images.h"`.
    agg_h = os.path.join(gen_images_dir, "lvgl_images.h")
    with open(agg_h, "w") as f:
        f.write("/* Auto-generated by ove configure — do not edit. */\n")
        f.write("#ifndef OVE_LVGL_IMAGES_H\n")
        f.write("#define OVE_LVGL_IMAGES_H\n")
        for sym in h_symbols:
            f.write(f'#include "{sym}.h"\n')
        f.write("#endif\n")

    # Emit a Rust glue module with extern declarations so Rust apps can
    # pull the images in via `include!(...)` from their lib.rs. Outer
    # attributes only — `include!` into a module rejects inner attrs.
    #
    # The `unsafe extern "C"` block is unavoidable (Rust 2024 syntax for
    # foreign static declarations). Apps that `#![deny(unsafe_code)]`
    # should wrap the `include!` in `#[allow(unsafe_code)] mod images { ... }`.
    agg_rs = os.path.join(gen_images_dir, "lvgl_images.rs")
    with open(agg_rs, "w") as f:
        f.write("// Auto-generated by ove configure — do not edit.\n\n")
        f.write("use ove::lvgl::ImageDsc;\n\n")
        f.write("unsafe extern \"C\" {\n")
        for sym in h_symbols:
            f.write("    #[allow(non_upper_case_globals)]\n")
            f.write(f"    pub static {sym}: ImageDsc;\n")
        f.write("}\n")

    if ui is None:
        shown = sanitize_text(rel_path(gen_images_dir, ws.ove_dir))
        write_stdout_safe(f"  Generated: {shown}/ ({len(images)} images)\n")
    return generated_c, [
        *generated_c,
        *(os.path.join(gen_images_dir, f"{sym}.h") for sym in h_symbols),
        agg_h,
        agg_rs,
    ]


# ── app.yaml -> app_sources.cmake ────────────────────────────────────────

def generate_app_sources(ws):
    """Generate app_sources.cmake from app.yaml."""
    from ..ui import current_ui, rel_path

    app_dir = ws.app_dir
    if not app_dir:
        return []

    app_yaml_path = os.path.join(app_dir, "app.yaml")
    if not os.path.isfile(app_yaml_path):
        return []

    ui = current_ui()
    if ui is not None:
        ui.set_task("Generating app build files")
    else:
        print("=== Generating app build files ===")
    with open(app_yaml_path) as f:
        app = yaml.safe_load(f)

    # Validate against schema
    schema_path = os.path.join(ws.ove_dir, "config", "schemas",
                               "app_schema.json")
    if os.path.isfile(schema_path):
        with open(schema_path) as f:
            schema = json.load(f)
        try:
            jsonschema.validate(instance=app, schema=schema)
        except jsonschema.ValidationError as e:
            if ui is not None:
                ui.error(f"App YAML validation error: {e.message}")
            else:
                print(f"App YAML validation error: {e.message}")
            sys.exit(1)

    # Resolve platform/board-specific sources
    platform_sources = app.pop("platform_sources", None)
    board_sources = app.pop("board_sources", None)
    if platform_sources or board_sources:
        rtos = ws.rtos or ""
        board = ws.board_name or ""
        # Board-specific sources take priority over platform-specific
        if board_sources and board in board_sources:
            extra = board_sources[board]
        elif platform_sources:
            if rtos in platform_sources:
                extra = platform_sources[rtos]
            elif "default" in platform_sources:
                extra = platform_sources["default"]
            else:
                extra = []
        else:
            extra = []
        app.setdefault("sources", [])
        app["sources"] = list(app["sources"]) + extra

    # Normalize defaults
    if app.get("lang") == "rust":
        app.setdefault("rust", {})
        app["rust"].setdefault("crate_dir", ".")
    elif app.get("lang") == "zig":
        app.setdefault("zig", {})
        app["zig"].setdefault("src_dir", "src")

    # Process images → generated lv_image_dsc_t C arrays
    image_result = _process_app_images(ws, app, app_dir)
    if isinstance(image_result, tuple):
        generated_image_sources, generated_image_files = image_result
    else:
        generated_image_sources = image_result
        generated_image_files = list(image_result)
    if generated_image_sources:
        app["generated_image_sources"] = generated_image_sources

    templates_dir = os.path.join(ws.ove_dir, "config", "templates")
    env = Environment(
        loader=FileSystemLoader(templates_dir),
        keep_trailing_newline=True,
        trim_blocks=True,
        lstrip_blocks=True,
    )

    # Render app_sources.cmake
    cmake_template = env.get_template("app_sources.cmake.j2")
    cmake_content = cmake_template.render(app=app)
    cmake_path = os.path.join(ws.gen_dir, "app_sources.cmake")
    with open(cmake_path, "w") as f:
        f.write(cmake_content)
    if ui is None:
        print(f"  Generated: {rel_path(cmake_path, ws.ove_dir)}")
    return [cmake_path, *generated_image_files]

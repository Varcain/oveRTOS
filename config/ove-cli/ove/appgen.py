# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""App Kconfig generation — produces Config.in files from app.yaml descriptors."""

import json
import os
import re
from typing import NamedTuple

import yaml

_CONFIG_NAME_RE = re.compile(r"^[a-z][a-z0-9_]*$")


class AppManifestError(ValueError):
    """An app manifest cannot be represented unambiguously in Kconfig."""


class AppManifest(NamedTuple):
    app_dir: str
    yaml_path: str
    data: dict


def _read_manifest(app_dir):
    path = os.path.join(app_dir, "app.yaml")
    with open(path) as f:
        return AppManifest(app_dir, path, yaml.safe_load(f) or {})


def discover_apps(ove_dir, *, roots=None, include_external=False, nested=False):
    """Yield raw manifests in root order, then explicitly listed external apps.

    Roots are relative to ove_dir or absolute. Only metadata listings need
    to descend into directories that already contain an app.
    """
    if roots is None:
        roots = ("apps", "tests/benchmarks", "tests/infer_target")
    for root in roots:
        start = os.path.abspath(os.path.join(ove_dir, root))
        for directory, dirs, files in os.walk(start):
            dirs.sort()
            if "app.yaml" in files:
                if not nested:
                    dirs.clear()
                yield _read_manifest(directory)

    if include_external:
        for entry in os.environ.get("OVE_EXTERNAL_APPS", "").split(os.pathsep):
            directory = entry.strip()
            if not directory:
                continue
            directory = os.path.abspath(directory)
            if os.path.isfile(os.path.join(directory, "app.yaml")):
                yield _read_manifest(directory)


def _kconfig_apps(manifests):
    apps = []
    paths = {}
    for path, yaml_path, data in manifests:
        name = data.get("config_name", os.path.basename(path))
        if not isinstance(name, str) or not _CONFIG_NAME_RE.fullmatch(name):
            raise AppManifestError(
                f"invalid config_name {name!r} in {yaml_path}; "
                "use lowercase letters, digits, and underscores"
            )
        if name in paths:
            raise AppManifestError(
                f"duplicate config_name '{name}': {paths[name]} and {path}"
            )
        apps.append(dict(data, name=name, config_name=name.upper()))
        paths[name] = path
    return apps, paths


def generate_app_kconfig(ove_dir):
    """Scan in-tree app.yaml files and external apps, generate Kconfig.

    Must be called before kconfiglib parses Config.in, since the root
    Config.in sources output/kconfig/apps/Config.in.
    """
    try:
        apps, app_paths = _kconfig_apps(discover_apps(ove_dir, include_external=True))
    except AppManifestError as exc:
        print(f"Error: {exc}")
        raise SystemExit(1) from None

    if not apps:
        return

    # Write app path mapping so workspace can resolve external apps
    kconfig_base = os.path.join(ove_dir, "output", "kconfig")
    os.makedirs(kconfig_base, exist_ok=True)
    with open(os.path.join(kconfig_base, "app_paths.json"), "w") as f:
        json.dump(app_paths, f, indent=2)

    # Ensure output directory
    kconfig_dir = os.path.join(ove_dir, "output", "kconfig", "apps")
    os.makedirs(kconfig_dir, exist_ok=True)

    # Generate per-app Config.in fragments
    for app in apps:
        app_kconfig_dir = os.path.join(kconfig_dir, app["name"])
        os.makedirs(app_kconfig_dir, exist_ok=True)
        app_config_in = os.path.join(app_kconfig_dir, "Config.in")

        lines = []
        lines.append(f'menu "{app["description"]}"')
        lines.append("")
        if app.get("kconfig"):
            lines.append(app["kconfig"].rstrip())
            lines.append("")
        lines.append("endmenu")
        lines.append("")

        with open(app_config_in, "w") as f:
            f.write("\n".join(lines))

    # Generate parent apps/Config.in
    _generate_parent_config_in(kconfig_dir, apps)


def _generate_parent_config_in(kconfig_dir, apps):
    """Generate the parent Config.in that lists all app choices."""
    lines = []
    lines.append("# Auto-generated from app.yaml files — do not edit.")
    lines.append("")
    lines.append('menu "Application"')
    lines.append("")

    # App selection choice
    lines.append("choice")
    lines.append('    prompt "Application to build"')
    # Default to the first app
    lines.append(f"    default OVE_APP_{apps[0]['config_name']}")
    lines.append("")

    for app in apps:
        lines.append(f"config OVE_APP_{app['config_name']}")
        lines.append(f'    bool "{app["name"]} — {app["description"]}"')
        lines.append("")

    lines.append("endchoice")
    lines.append("")

    # OVE_APP_NAME derived config
    lines.append("config OVE_APP_NAME")
    lines.append("    string")
    for app in apps:
        lines.append(
            f'    default "{app["name"]}" if OVE_APP_{app["config_name"]}'
        )
    lines.append("")

    # App language choice (static — same as original)
    lines.append("choice")
    lines.append('    prompt "Application language"')
    lines.append("    default OVE_APP_LANG_C")
    lines.append("")
    lines.append("config OVE_APP_LANG_C")
    lines.append('    bool "C"')
    lines.append("")
    lines.append("config OVE_APP_LANG_CXX")
    lines.append('    bool "C++"')
    lines.append("")
    lines.append("config OVE_APP_LANG_RUST")
    lines.append('    bool "Rust"')
    lines.append("")
    lines.append("config OVE_APP_LANG_ZIG")
    lines.append('    bool "Zig"')
    lines.append("")
    lines.append("endchoice")
    lines.append("")

    # OVE_APP_LANG derived config
    lines.append("config OVE_APP_LANG")
    lines.append("    string")
    lines.append('    default "c" if OVE_APP_LANG_C')
    lines.append('    default "cpp" if OVE_APP_LANG_CXX')
    lines.append('    default "rust" if OVE_APP_LANG_RUST')
    lines.append('    default "zig" if OVE_APP_LANG_ZIG')
    lines.append("")

    # Conditional per-app Kconfig includes
    for app in apps:
        lines.append(f"if OVE_APP_{app['config_name']}")
        lines.append(
            f'source "output/kconfig/apps/{app["name"]}/Config.in"'
        )
        lines.append("endif")
        lines.append("")

    lines.append("endmenu")
    lines.append("")

    config_in_path = os.path.join(kconfig_dir, "Config.in")
    with open(config_in_path, "w") as f:
        f.write("\n".join(lines))

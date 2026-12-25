# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""oveRTOS CLI — entry point with argparse subcommands."""

import argparse
import logging
import os
import shutil
import sys
import traceback

from .test import SIM_TESTS, cmd_test


def _ensure_stdio_fd(fd: int, attr: str) -> None:
    if getattr(sys, attr) is None:
        null_fd = os.open(os.devnull, os.O_WRONLY)
        if null_fd != fd:
            try:
                os.dup2(null_fd, fd)
            finally:
                os.close(null_fd)
        os.set_inheritable(fd, True)
        setattr(sys, attr, os.fdopen(fd, "w", closefd=False))


def main():
    _ensure_stdio_fd(1, "stdout")
    _ensure_stdio_fd(2, "stderr")

    parser = argparse.ArgumentParser(
        prog="ove",
        description=(
            "oveRTOS — write embedded RTOS applications in C++, Rust, "
            "Zig, or C; deploy on FreeRTOS, Zephyr, or Apache NuttX."
        ),
    )
    parser.add_argument("-v", "--verbose", action="store_true",
                        help="Enable debug logging")
    parser.add_argument("-q", "--quiet", action="store_true",
                        help="Suppress non-error output")
    sub = parser.add_subparsers(dest="command", help="Available commands")

    # ── defconfig ──────────────────────────────────────────────────────
    p = sub.add_parser("defconfig", help="Apply a defconfig and set up workspace")
    p.add_argument("name", help="Defconfig name (e.g. qemu_freertos_example_c)")
    p.add_argument("--no-activate", action="store_true",
                   help="Write the workspace without selecting it globally")

    # ── defconfig-fragments ──────────────────────────────────────────
    p = sub.add_parser("defconfig-fragments",
                       help="Configure from hierarchical fragments "
                            "(board.rtos.app)")
    p.add_argument("spec", help="board.rtos.app (e.g. qemu.freertos.example_c)")
    p.add_argument("--no-activate", action="store_true",
                   help="Write the workspace without selecting it globally")

    # ── menuconfig ─────────────────────────────────────────────────────
    sub.add_parser("menuconfig", help="Interactive configuration (TUI)")

    # ── rtos-menuconfig ────────────────────────────────────────────────
    p = sub.add_parser("rtos-menuconfig",
                       help="Launch native RTOS kernel menuconfig")
    p.add_argument("rtos", nargs="?",
                   help="RTOS to configure (nuttx, zephyr). "
                        "Auto-detected from .config if omitted.")

    # ── savedefconfig ──────────────────────────────────────────────────
    sub.add_parser("savedefconfig", help="Save current config as minimal defconfig")

    # ── download ───────────────────────────────────────────────────────
    p = sub.add_parser("download",
                       help="Download RTOS sources and dependencies")
    p.add_argument("--dry-run", action="store_true",
                   help="List components that would be downloaded "
                        "and exit")

    # ── ensure-toolchain ───────────────────────────────────────────────
    p = sub.add_parser("ensure-toolchain",
                       help="Download a single toolchain / tool "
                            "(workspace-independent)")
    p.add_argument("name",
                   choices=["zig", "zephyr-sdk", "renode", "qemu-wasm",
                            "qemu-native"],
                   help="Toolchain/tool to ensure "
                        "(zig, zephyr-sdk, renode, qemu-wasm, qemu-native)")

    # ── configure ──────────────────────────────────────────────────────
    p = sub.add_parser("configure", help="Generate config files from .config")
    p.add_argument("--dry-run", action="store_true",
                   help="Print what would be generated, do not write files")

    # ── build ──────────────────────────────────────────────────────────
    p = sub.add_parser("build", help="Build firmware (auto-detects RTOS)")
    p.add_argument("--json", action="store_true",
                   help="Emit JSON build summary on stdout")
    p.add_argument("--dry-run", action="store_true",
                   help="Print the build target and exit without invoking "
                        "cmake/ninja")

    # ── all ────────────────────────────────────────────────────────────
    p = sub.add_parser("all",
                       help="Run full pipeline (download + configure + build)")
    p.add_argument("--json", action="store_true",
                   help="Emit JSON build summary on stdout")
    p.add_argument("--dry-run", action="store_true",
                   help="Print planned download/configure/build steps and exit")

    # ── buildroot ──────────────────────────────────────────────────────
    p = sub.add_parser("buildroot",
                       help="Rebuild the Linux personality rootfs from the "
                            "pinned Buildroot fork, or from its editable copy "
                            "in output/dev/buildroot/ (--modify)")
    p.add_argument("targets", nargs="*",
                   help="Buildroot targets to run in this workspace's output "
                        "(default: build the rootfs)")
    g = p.add_mutually_exclusive_group()
    g.add_argument("--cache-key", action="store_true",
                   help="Print <profile>-<pin>-<inputs digest>, a key for "
                        "caching the rootfs, and exit")
    g.add_argument("--modify", action="store_true",
                   help="Prepare output/dev/buildroot/ with layered patch "
                        "branches (ove/global, ove/board/<board>, "
                        "ove/app/...) and switch Buildroot dev mode on")
    g.add_argument("--reset", action="store_true",
                   help="Build from the pinned Buildroot fork again (keeps "
                        "output/dev/buildroot/ and its outputs)")
    g.add_argument("--finish", action="store_true",
                   help="Pin latest upstream commit in manifest.yaml, export "
                        "unpushed commits as patches, and switch dev mode off")

    # ── lxp ────────────────────────────────────────────────────────────
    p = sub.add_parser("lxp",
                       help="Switch between pinned LXP (manifest.yaml) and "
                            "an editable dev copy in output/dev/lxp/ (--modify)")
    g = p.add_mutually_exclusive_group()
    g.add_argument("--modify", action="store_true",
                   help="Prepare output/dev/lxp/ with layered patch "
                        "branches (ove/global, ove/board/<board>, "
                        "ove/app/...) and switch LXP dev mode on")
    g.add_argument("--reset", action="store_true",
                   help="Build from pinned LXP again (keeps output/dev/lxp/)")
    g.add_argument("--finish", action="store_true",
                   help="Pin latest upstream commit in manifest.yaml, export "
                        "unpushed commits as patches, and switch dev mode off")

    # ── zephyr ─────────────────────────────────────────────────────────
    p = sub.add_parser("zephyr",
                       help="Switch between pinned Zephyr (manifest.yaml) and "
                            "an editable west workspace in output/dev/zephyr/ "
                            "(--modify)")
    g = p.add_mutually_exclusive_group()
    g.add_argument("--modify", action="store_true",
                   help="Prepare output/dev/zephyr/ with layered patch "
                        "branches (ove/global, ove/board/<board>, "
                        "ove/app/...) and switch Zephyr dev mode on")
    g.add_argument("--reset", action="store_true",
                   help="Build from pinned Zephyr again (keeps "
                        "output/dev/zephyr/)")
    g.add_argument("--finish", action="store_true",
                   help="Pin latest upstream commit in manifest.yaml, export "
                        "unpushed commits as patches, and switch dev mode off")

    # ── nuttx ──────────────────────────────────────────────────────────
    p = sub.add_parser("nuttx",
                       help="Switch between pinned NuttX (manifest.yaml) and "
                            "editable dev copies in output/dev/nuttx/ and "
                            "output/dev/nuttx-apps/ (--modify)")
    p.add_argument("--apps", action="store_true",
                   help="Operate on nuttx-apps instead of the NuttX kernel")
    g = p.add_mutually_exclusive_group()
    g.add_argument("--modify", action="store_true",
                   help="Prepare output/dev/nuttx/ (or nuttx-apps/ with "
                        "--apps) with layered patch branches (ove/global, "
                        "ove/board/<board>, ove/app/...) and switch dev mode on")
    g.add_argument("--reset", action="store_true",
                   help="Build from pinned NuttX again (keeps "
                        "output/dev/nuttx/ or nuttx-apps/)")
    g.add_argument("--finish", action="store_true",
                   help="Pin latest upstream commit in manifest.yaml, export "
                        "unpushed commits as patches, and switch dev mode off")

    # ── allconfigs ─────────────────────────────────────────────────────
    from .allconfigs import add_subcommands as _add_allconfigs
    _add_allconfigs(sub)

    # ── docs-demos ─────────────────────────────────────────────────────
    from .docs_demos import add_subcommands as _add_docs_demos
    _add_docs_demos(sub)

    # ── run ────────────────────────────────────────────────────────────
    p = sub.add_parser("run", help="Run firmware (QEMU or native)")
    p.add_argument("--headless", action="store_true",
                   help="No display viewer (QEMU)")
    p.add_argument("extra", nargs="*", help="Extra arguments")

    # ── flash ──────────────────────────────────────────────────────────
    p = sub.add_parser("flash", help="Flash firmware to hardware")
    p.add_argument("--force", action="store_true",
                   help="Flash even if the image does not match this "
                        "workspace's configuration")

    # ── test ───────────────────────────────────────────────────────────
    p = sub.add_parser("test", help="Run tests")
    p.add_argument("names", nargs="*",
                   help="Test targets or groups. Groups: sim (the default: "
                        f"{', '.join(SIM_TESTS)}), "
                        "qemu (qemu-<rtos>[-zeroheap]), renode "
                        "(renode-stm32f746-<rtos>[-zeroheap]), hw "
                        "(hw-stm32f746-<rtos>[-zeroheap], needs a board), "
                        "all (sim + qemu + renode). Single targets add the "
                        "-sanitize, -coverage and -zeroheap variants and the "
                        "opt-in qemu-<rtos>-linux-* tests; an unknown name "
                        "lists every target.")
    p.add_argument("--json", action="store_true",
                   help="Emit JSON test summary on stdout")

    # ── benchmarks ─────────────────────────────────────────────────────
    p = sub.add_parser(
        "benchmarks",
        help="Build + run the benchmark suite across all bindings on a "
             "platform, then write a comparison report")
    p.add_argument("platform",
                   choices=["stm32f746g-discovery",
                            "stm32f746g-discovery-nuttx",
                            "stm32f746g-discovery-zephyr"],
                   help="Target platform — "
                        "'stm32f746g-discovery' flashes the FreeRTOS "
                        "build, '*-nuttx' the NuttX build, '*-zephyr' "
                        "the Zephyr build.  All STM32 paths flash via "
                        "openocd and tail $OVE_SERIAL_LOG (default "
                        "/tmp/serial.log) for a picocom-recorded run.")
    p.add_argument("--skip-build", action="store_true",
                   help="Skip building (assume firmware already built)")
    p.add_argument("--binding", choices=["c", "cpp", "rust", "zig"],
                   action="append",
                   help="Restrict the run to one binding (repeatable).  "
                        "Other bindings' previously-captured logs are "
                        "left in place and the report is regenerated "
                        "from the union.  Useful for re-running a single "
                        "truncated binding without redoing the whole "
                        "suite.")
    p.add_argument("--zeroheap", action="store_true",
                   help="Build and run the zero-heap variants "
                        "(benchmark_zh / benchmark_cpp_zh / …) instead "
                        "of the default heap variants.  Logs land under "
                        "output/<board>/<rtos>/_benchmarks_zeroheap/ "
                        "and the report uses --page-mode zeroheap.")

    # ── clean ──────────────────────────────────────────────────────────
    p = sub.add_parser("clean", help="Clean build artifacts")
    p.add_argument("--all", action="store_true",
                   help="Clean all workspaces (output/, preserving output/dev/)")
    p.add_argument("--sources", action="store_true",
                   help="Remove shared patched RTOS source trees no workspace "
                        "under output/ uses, and Buildroot/LXP/Zephyr/NuttX "
                        "checkouts of other pins")
    p.add_argument("--dist", action="store_true",
                   help="Full reset (output/ except output/dev/, dl/, .venv, "
                        ".config)")

    # ── manifest ──────────────────────────────────────────────────────
    p = sub.add_parser("manifest",
                       help="Show manifest versions and integrity status")
    p.add_argument("--check", action="store_true",
                   help="Exit non-zero if manifest has uncommitted changes")

    # ── doctor ────────────────────────────────────────────────────────
    p = sub.add_parser("doctor",
                       help="Check host environment (toolchains, deps, venv)")
    p.add_argument("--json", action="store_true",
                   help="Emit JSON instead of text")

    # ── completion ────────────────────────────────────────────────────
    p = sub.add_parser("completion",
                       help="Emit shell completion script (bash/zsh/fish)")
    p.add_argument("shell", choices=["bash", "zsh", "fish"])

    # ── lint / format ─────────────────────────────────────────────────
    p = sub.add_parser("lint",
                       help="Check formatting (clang-format / cargo fmt / "
                            "zig fmt / ruff)")
    p.add_argument("--only", default=None,
                   help="Run only the named check (e.g. clang-tidy-backends)")
    sub.add_parser("format",
                   help="Apply formatters in place (rewrites sources)")

    # ── ci ────────────────────────────────────────────────────────────
    p = sub.add_parser("ci",
                       help="Run pre-merge gates (doctor + lint + test all)")
    p.add_argument("--keep-going", action="store_true",
                   help="Run all stages even if earlier ones fail")

    # ── board ──────────────────────────────────────────────────────────
    p = sub.add_parser("board", help="Board import tools")
    board_sub = p.add_subparsers(dest="board_action")
    board_sub.add_parser("list", help="List all boards")
    p_import = board_sub.add_parser("import", help="Import board from RTOS")
    p_import.add_argument("--rtos", required=True,
                          help="RTOS to import from (zephyr, nuttx)")
    p_import.add_argument("--name", required=True, help="Board name in RTOS")
    p_import.add_argument("--ove-name", help="oveRTOS board name")
    p_import.add_argument("--config", help="NuttX config variant (default: nsh)")
    p_import.add_argument("--non-interactive", action="store_true",
                          help="Skip prompts for existing board.yaml")
    p_import.add_argument("--overwrite", action="store_true",
                          help="Replace existing board.yaml in non-interactive mode")

    # ── vscode ────────────────────────────────────────────────────────
    p = sub.add_parser("vscode",
                       help="Generate a VSCode project for the active "
                            "workspace and launch 'code'")
    p.add_argument("--no-open", action="store_true",
                   help="Generate .vscode/ files only, do not launch code")

    # ── app ────────────────────────────────────────────────────────────
    p = sub.add_parser("app", help="External-app scaffolding")
    app_sub = p.add_subparsers(dest="app_action")
    p_new = app_sub.add_parser(
        "new",
        help="Stamp a new external app from a template")
    p_new.add_argument("--lang", required=True,
                       choices=["c", "cpp", "rust", "zig"],
                       help="Application language")
    p_new.add_argument("--name", required=True,
                       help="App name (letters, digits, underscores, "
                            "hyphens; must start with a letter)")
    p_new.add_argument("--template", default="hello",
                       choices=["hello", "lvgl", "net", "audio"],
                       help="Template to stamp (default: hello)")
    p_new.add_argument("--dir", default=None,
                       help="Destination directory (default: ./<name>)")
    p_new.add_argument("--ove-dir", default=None,
                       help="Path to the oveRTOS checkout "
                            "(default: $OVE_DIR or the running checkout)")
    p_new.add_argument("--no-git", action="store_true",
                       help="Skip 'git init' inside the new app")
    p_new.add_argument("--force", action="store_true",
                       help="Overwrite a non-empty destination directory")

    # ── Parse and dispatch ─────────────────────────────────────────────
    from .ui import (OveLogHandler, _write_stderr, sanitize_text,
                     silence_broken_stderr, silence_broken_stdout, stdio_pipe_broken)
    from .workspace import ConfigError, MissingConfigError

    def _flush_stdio(*, post_dispatch=False):
        for stream, silencer in (
            (sys.stdout, silence_broken_stdout),
            (sys.stderr, silence_broken_stderr),
        ):
            if stream is None:
                continue
            try:
                stream.flush()
            except OSError as exc:
                if post_dispatch and isinstance(exc, BrokenPipeError):
                    silence_broken_stdout()
                    silence_broken_stderr()
                    sys.exit(0)
                silencer()

    try:
        args = parser.parse_args()

        if args.verbose:
            level = logging.DEBUG
        elif args.quiet:
            level = logging.WARNING
        else:
            level = logging.INFO
        logging.basicConfig(level=level, handlers=[OveLogHandler()])

        if not args.command:
            parser.print_help()
            sys.stdout.flush()
            sys.exit(0)

        _dispatch(parser, args)
        _flush_stdio(post_dispatch=True)
    except (ConfigError, MissingConfigError) as e:
        _write_stderr(f"[ove] ERROR: {sanitize_text(str(e))}\n")
        _flush_stdio()
        sys.exit(1)
    except SystemExit as e:
        if isinstance(e.code, str):
            try:
                sys.stderr.write(e.code + "\n")
                sys.stderr.flush()
            except BrokenPipeError:
                silence_broken_stderr()
            _flush_stdio()
            sys.exit(1)
        _flush_stdio()
        raise
    except KeyboardInterrupt:
        try:
            traceback.print_exc(file=sys.stderr)
            sys.stderr.flush()
        except BrokenPipeError:
            silence_broken_stderr()
        _flush_stdio()
        sys.exit(130)
    except Exception as exc:
        if (isinstance(exc, BrokenPipeError)
                and exc.__context__ is None and exc.__cause__ is None
                and stdio_pipe_broken()):
            silence_broken_stdout()
            silence_broken_stderr()
            sys.exit(0)
        _write_stderr(traceback.format_exc())
        _flush_stdio()
        sys.exit(1)


def _dispatch(parser, args):
    """Dispatch parsed CLI arguments to the selected subcommand."""

    if args.command == "defconfig":
        from .kconfig import cmd_defconfig
        cmd_defconfig(args)

    elif args.command == "defconfig-fragments":
        from .kconfig import cmd_defconfig_fragments
        from .workspace import Workspace
        ws = Workspace()
        cmd_defconfig_fragments(args, workspace_dir=ws.workspace_dir if ws.is_isolated else None)

    elif args.command == "menuconfig":
        from .kconfig import cmd_menuconfig
        cmd_menuconfig(args)

    elif args.command == "rtos-menuconfig":
        from .rtos_menuconfig import cmd_rtos_menuconfig
        cmd_rtos_menuconfig(args)

    elif args.command == "savedefconfig":
        from .kconfig import cmd_savedefconfig
        cmd_savedefconfig(args)

    elif args.command == "download":
        from .download import cmd_download
        cmd_download(args)

    elif args.command == "ensure-toolchain":
        from .download import cmd_ensure_toolchain
        cmd_ensure_toolchain(args)

    elif args.command == "configure":
        from .configure import cmd_configure
        cmd_configure(args)

    elif args.command == "build":
        from .build import cmd_build
        cmd_build(args)

    elif args.command == "all":
        from .build import cmd_all
        cmd_all(args)

    elif args.command == "buildroot":
        from .buildroot import cmd_buildroot
        cmd_buildroot(args)

    elif args.command == "lxp":
        from .lxp import cmd_lxp
        cmd_lxp(args)

    elif args.command == "zephyr":
        from .zephyr import cmd_zephyr
        cmd_zephyr(args)

    elif args.command == "nuttx":
        from .nuttx import cmd_nuttx
        cmd_nuttx(args)

    elif args.command == "allconfigs":
        from .allconfigs import cmd_allconfigs
        cmd_allconfigs(args)

    elif args.command == "alldefconfigs":
        from .allconfigs import cmd_alldefconfigs
        cmd_alldefconfigs(args)

    elif args.command == "docs-demos":
        from .docs_demos import cmd_docs_demos
        cmd_docs_demos(args)

    elif args.command == "run":
        from .run import cmd_run
        cmd_run(args)

    elif args.command == "flash":
        from .run import cmd_flash
        cmd_flash(args)

    elif args.command == "test":
        cmd_test(args)

    elif args.command == "benchmarks":
        from .benchmarks import cmd_benchmarks
        cmd_benchmarks(args)

    elif args.command == "clean":
        _cmd_clean(args)

    elif args.command == "manifest":
        from .manifest import cmd_manifest
        cmd_manifest(args)

    elif args.command == "doctor":
        from .doctor import cmd_doctor
        cmd_doctor(args)

    elif args.command == "completion":
        from .completion import cmd_completion
        cmd_completion(args)

    elif args.command == "lint":
        from .lint import cmd_lint
        cmd_lint(args)

    elif args.command == "format":
        from .lint import cmd_format
        cmd_format(args)

    elif args.command == "ci":
        from .ci import cmd_ci
        cmd_ci(args)

    elif args.command == "board":
        from .board import cmd_board
        cmd_board(args)

    elif args.command == "vscode":
        from .vscode import cmd_vscode
        cmd_vscode(args)

    elif args.command == "app":
        if args.app_action == "new":
            from .app_new import cmd_app_new
            cmd_app_new(args)
        else:
            parser.print_help()
            sys.exit(1)

    else:
        parser.print_help()
        sys.exit(1)


def _clean_output_dir(output_dir):
    """Remove everything under *output_dir* except ``dev``."""
    if not os.path.isdir(output_dir):
        return
    with os.scandir(output_dir) as entries:
        for entry in entries:
            if entry.name == "dev":
                continue
            if entry.is_symlink() or not entry.is_dir():
                os.unlink(entry.path)
            else:
                shutil.rmtree(entry.path)
    try:
        os.rmdir(output_dir)
    except OSError:
        pass


def _cmd_clean(args):
    """Clean build artifacts."""
    from .workspace import Workspace
    logger = logging.getLogger("ove")
    ws = Workspace()

    if args.dist:
        logger.info("Cleaning everything (output except output/dev, downloads, venv, config)...")
        _clean_output_dir(ws.output_dir)
        for d in (ws.dl_dir, ws.venv_dir):
            if os.path.isdir(d):
                shutil.rmtree(d)
        for f in (ws.config_path, ws.config_path + ".old"):
            if os.path.lexists(f):
                os.unlink(f)

    elif args.all:
        logger.info("Cleaning all workspaces and toolchains...")
        from .build import discard_all_patch_worktrees
        discard_all_patch_worktrees(ws.dl_dir)
        _clean_output_dir(ws.output_dir)
        if os.path.islink(ws.config_path) or os.path.isfile(ws.config_path):
            os.unlink(ws.config_path)

    elif args.sources:
        from .build import discard_unreferenced_source_trees
        removed = discard_unreferenced_source_trees(ws.ove_dir, ws.dl_dir)
        logger.info(f"Removed {removed} unused shared source tree(s)")
        from .download import (discard_old_buildroot_trees,
                               discard_old_lxp_trees,
                               discard_old_nuttx_trees,
                               discard_old_zephyr_trees)
        removed = discard_old_buildroot_trees(ws.ove_dir, ws.dl_dir)
        logger.info(f"Removed {removed} old Buildroot tree(s)")
        removed = discard_old_lxp_trees(ws.ove_dir, ws.dl_dir)
        logger.info(f"Removed {removed} old LXP tree(s)")
        removed = discard_old_zephyr_trees(ws.ove_dir, ws.dl_dir)
        logger.info(f"Removed {removed} old Zephyr workspace(s)")
        removed = discard_old_nuttx_trees(ws.ove_dir, ws.dl_dir)
        logger.info(f"Removed {removed} old NuttX tree(s)")

    else:
        # Shared patched source trees stay: other workspaces may use them
        # (ove clean --sources removes the unused ones).
        logger.info("Cleaning active workspace build artifacts...")
        # images_base_dir, not images_dir: clean every ABI variant, and stay
        # usable when .config is absent (images_dir has to read it).
        for d in (ws.build_dir, ws.gen_dir, ws.images_base_dir):
            if os.path.isdir(d):
                shutil.rmtree(d)
        tc_link = os.path.join(ws.workspace_dir, "toolchain")
        if os.path.islink(tc_link):
            os.unlink(tc_link)


if __name__ == "__main__":
    main()

# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""`ove completion <shell>` — emit shell completion script.

Static, dependency-free completion for bash, zsh and fish. Tab-completes
top-level subcommands plus the most commonly typed positional values
(defconfig names, defconfig-fragments specs, test names). Boards / RTOSes
/ apps are read from the live tree so the completion stays in sync as
new ones are added.

Install (one of):
  ove completion bash >> ~/.bashrc
  ove completion zsh  > ~/.zfunc/_ove           (and add ~/.zfunc to fpath)
  ove completion fish > ~/.config/fish/completions/ove.fish
"""

import sys

from .test import TEST_TARGETS


_SUBCOMMANDS = [
    "defconfig", "defconfig-fragments", "menuconfig", "rtos-menuconfig",
    "savedefconfig", "download", "ensure-toolchain", "configure", "build", "all",
    "buildroot", "lxp", "zephyr", "nuttx", "allconfigs", "alldefconfigs", "docs-demos",
    "run", "flash", "test", "benchmarks", "clean", "lint", "format", "ci",
    "manifest", "doctor", "board", "completion", "vscode", "app",
]

_APP_LANGS = ["c", "cpp", "rust", "zig"]
_APP_TEMPLATES = ["hello", "lvgl", "net", "audio"]

_TEST_NAMES = sorted(TEST_TARGETS) + ["sim", "qemu", "renode", "hw", "all"]


_BASH = """\
_ove_complete() {
    local cur prev words cword
    _init_completion || return

    local subcmds="%(subcmds)s"
    if [[ $cword -eq 1 ]]; then
        COMPREPLY=( $(compgen -W "$subcmds" -- "$cur") )
        return
    fi

    case "${words[1]}" in
        test)
            COMPREPLY=( $(compgen -W "%(tests)s" -- "$cur") )
            ;;
        ensure-toolchain)
            COMPREPLY=( $(compgen -W "zig zephyr-sdk renode qemu-wasm qemu-native" -- "$cur") )
            ;;
        completion)
            COMPREPLY=( $(compgen -W "bash zsh fish" -- "$cur") )
            ;;
        clean)
            COMPREPLY=( $(compgen -W "--all --sources --dist" -- "$cur") )
            ;;
        manifest)
            COMPREPLY=( $(compgen -W "--check" -- "$cur") )
            ;;
        doctor|test)
            COMPREPLY=( $(compgen -W "--json" -- "$cur") )
            ;;
        build|all)
            COMPREPLY=( $(compgen -W "--json --dry-run" -- "$cur") )
            ;;
        buildroot)
            COMPREPLY=( $(compgen -W "--cache-key --modify --reset --finish" -- "$cur") )
            ;;
        lxp|zephyr)
            COMPREPLY=( $(compgen -W "--modify --reset --finish" -- "$cur") )
            ;;
        nuttx)
            COMPREPLY=( $(compgen -W "--apps --modify --reset --finish" -- "$cur") )
            ;;
        board)
            COMPREPLY=( $(compgen -W "list import" -- "$cur") )
            ;;
        app)
            if [[ $cword -eq 2 ]]; then
                COMPREPLY=( $(compgen -W "new" -- "$cur") )
            elif [[ "$prev" == "--lang" ]]; then
                COMPREPLY=( $(compgen -W "%(app_langs)s" -- "$cur") )
            elif [[ "$prev" == "--template" ]]; then
                COMPREPLY=( $(compgen -W "%(app_tpls)s" -- "$cur") )
            else
                COMPREPLY=( $(compgen -W "--lang --name --template --dir --ove-dir --no-git --force" -- "$cur") )
            fi
            ;;
        *)
            COMPREPLY=()
            ;;
    esac
}
complete -F _ove_complete ove
"""


_ZSH = """\
#compdef ove

_ove() {
    local -a subcmds tests
    subcmds=(%(subcmds_q)s)
    tests=(%(tests_q)s)

    if (( CURRENT == 2 )); then
        _describe 'subcommand' subcmds
        return
    fi

    case "${words[2]}" in
        test)
            _describe 'test target' tests
            ;;
        ensure-toolchain)
            _values 'toolchain' 'zig' 'zephyr-sdk' 'renode' 'qemu-wasm' 'qemu-native'
            ;;
        completion)
            _values 'shell' 'bash' 'zsh' 'fish'
            ;;
        clean)
            _values 'option' '--all' '--sources' '--dist'
            ;;
        manifest)
            _values 'option' '--check'
            ;;
        doctor|test)
            _values 'option' '--json'
            ;;
        build|all)
            _values 'option' '--json' '--dry-run'
            ;;
        buildroot)
            _values 'option' '--cache-key' '--modify' '--reset' '--finish'
            ;;
        lxp|zephyr)
            _values 'option' '--modify' '--reset' '--finish'
            ;;
        nuttx)
            _values 'option' '--apps' '--modify' '--reset' '--finish'
            ;;
        board)
            _values 'subcommand' 'list' 'import'
            ;;
        app)
            if (( CURRENT == 3 )); then
                _values 'app subcommand' 'new'
            else
                _values 'app option' \
                    '--lang' '--name' '--template' '--dir' \
                    '--ove-dir' '--no-git' '--force'
            fi
            ;;
    esac
}

_ove "$@"
"""


_FISH = """\
complete -c ove -n '__fish_use_subcommand' -a '%(subcmds)s'
complete -c ove -n '__fish_seen_subcommand_from test' -a '%(tests)s'
complete -c ove -n '__fish_seen_subcommand_from ensure-toolchain' -a 'zig zephyr-sdk renode qemu-wasm qemu-native'
complete -c ove -n '__fish_seen_subcommand_from completion' -a 'bash zsh fish'
complete -c ove -n '__fish_seen_subcommand_from clean' -l all -d 'Clean all workspaces'
complete -c ove -n '__fish_seen_subcommand_from clean' -l sources -d 'Remove unused shared source trees and old pins'
complete -c ove -n '__fish_seen_subcommand_from clean' -l dist -d 'Full reset'
complete -c ove -n '__fish_seen_subcommand_from manifest' -l check
complete -c ove -n '__fish_seen_subcommand_from doctor build all test' -l json
complete -c ove -n '__fish_seen_subcommand_from download configure build all' -l dry-run
complete -c ove -n '__fish_seen_subcommand_from buildroot' -l cache-key -d 'Print rootfs cache key'
complete -c ove -n '__fish_seen_subcommand_from nuttx' -l apps -d 'Operate on nuttx-apps'
complete -c ove -n '__fish_seen_subcommand_from buildroot lxp zephyr nuttx' -l modify -d 'Clone dev copy and enable dev mode'
complete -c ove -n '__fish_seen_subcommand_from buildroot lxp zephyr nuttx' -l reset -d 'Switch back to pinned revision'
complete -c ove -n '__fish_seen_subcommand_from buildroot lxp zephyr nuttx' -l finish -d 'Pin upstream commit or export patches'
complete -c ove -n '__fish_seen_subcommand_from board' -a 'list import'
complete -c ove -n '__fish_seen_subcommand_from app' -a 'new'
complete -c ove -n '__fish_seen_subcommand_from app' -l lang -a '%(app_langs)s'
complete -c ove -n '__fish_seen_subcommand_from app' -l template -a '%(app_tpls)s'
complete -c ove -n '__fish_seen_subcommand_from app' -l name -d 'App name'
complete -c ove -n '__fish_seen_subcommand_from app' -l dir -d 'Destination directory'
complete -c ove -n '__fish_seen_subcommand_from app' -l ove-dir -d 'oveRTOS checkout path'
complete -c ove -n '__fish_seen_subcommand_from app' -l no-git -d 'Skip git init'
complete -c ove -n '__fish_seen_subcommand_from app' -l force -d 'Overwrite non-empty dir'
"""


def _emit(shell):
    if shell == "bash":
        sys.stdout.write(_BASH % {
            "subcmds": " ".join(_SUBCOMMANDS),
            "tests": " ".join(_TEST_NAMES),
            "app_langs": " ".join(_APP_LANGS),
            "app_tpls": " ".join(_APP_TEMPLATES),
        })
    elif shell == "zsh":
        sys.stdout.write(_ZSH % {
            "subcmds_q": " ".join(f"'{s}'" for s in _SUBCOMMANDS),
            "tests_q": " ".join(f"'{t}'" for t in _TEST_NAMES),
        })
    elif shell == "fish":
        sys.stdout.write(_FISH % {
            "subcmds": " ".join(_SUBCOMMANDS),
            "tests": " ".join(_TEST_NAMES),
            "app_langs": " ".join(_APP_LANGS),
            "app_tpls": " ".join(_APP_TEMPLATES),
        })
    else:
        print(f"unknown shell: {shell} (want bash/zsh/fish)", file=sys.stderr)
        sys.exit(2)


def cmd_completion(args):
    """CLI entry point for 'ove completion <shell>'."""
    _emit(args.shell)

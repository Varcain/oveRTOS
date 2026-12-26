# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

# ============================================================================
# oveRTOS Build System — Thin Makefile delegating to ove CLI
# ============================================================================
#
# Usage:
#   make menuconfig                       # Configure via TUI
#   make stm32f746_freertos_example_c_defconfig  # Load predefined config
#   make                                  # Full build
#   make flash                            # Flash to target
#   make test                             # Run sim tests
#
# All commands delegate to the 'ove' CLI installed in .venv.

OVE_DIR := $(CURDIR)
VENV_DIR    := $(OVE_DIR)/.venv
VENV_PYTHON := $(VENV_DIR)/bin/python
VENV_PIP    := $(VENV_DIR)/bin/pip
VENV_STAMP  := $(VENV_DIR)/.stamp
OVE     := $(VENV_DIR)/bin/ove
REQUIREMENTS := $(OVE_DIR)/config/requirements.txt
CLI_DIR     := $(OVE_DIR)/config/ove-cli

export PATH := $(OVE_DIR)/config/scripts:$(VENV_DIR)/bin:$(PATH)

# ── Python venv + CLI installation ─────────────────────────────────────────

$(VENV_STAMP): $(REQUIREMENTS) $(CLI_DIR)/pyproject.toml
	@# Reuse the target venv before looking for a base interpreter on PATH.
	@python="$(OVE_PYTHON)"; \
	too_old='sys.version_info < (3, 12)'; \
	check_version="import sys; sys.exit($$too_old)"; \
	if [ -z "$$python" ] && "$(VENV_PYTHON)" -c "$$check_version" 2>/dev/null; then \
		python="$(VENV_PYTHON)"; \
	elif [ -z "$$python" ]; then \
		python=$$(IFS=:; set -f; path="$$PATH:"; fallback=; \
			for name in python3.15 python3.14 python3.13 python3.12 python3; do \
				for dir in $$path; do \
					candidate="$${dir:-.}/$$name"; \
					[ -x "$$candidate" ] || continue; \
					status=0; \
					"$$candidate" -c "import sys; sys.exit(2 if sys.prefix != sys.base_prefix else $$too_old)" 2>/dev/null || status=$$?; \
					case $$status in \
						0) printf '%s\n' "$$candidate"; exit ;; \
						1) if [ "$$name" = python3 ] && [ -z "$$fallback" ]; then fallback="$$candidate"; fi ;; \
					esac; \
				done; \
			done; printf '%s\n' "$$fallback"); \
	fi; \
	if [ -z "$$python" ] || ! "$$python" -c "$$check_version"; then \
		echo "ERROR: Python >= 3.12 is required (Zephyr 4.4 needs it)."; \
		if [ -n "$$python" ]; then \
			echo "       $$python is $$("$$python" --version 2>/dev/null || echo unknown)."; \
		fi; \
		echo "  Install a base Python 3.12 or newer, or point OVE_PYTHON at one:"; \
		echo "    make OVE_PYTHON=/path/to/python3.12 setup"; \
		exit 1; \
	fi; \
	"$$python" -c 'import venv' 2>/dev/null || { \
		echo "ERROR: python3-venv module not available."; \
		echo "  Ubuntu/Debian:  sudo apt install python3-venv"; \
		echo "  Fedora:         sudo dnf install python3-libs"; \
		exit 1; \
	}; \
	echo "=== Setting up Python virtual environment ===" >&2; \
	version='import sys; print(sys.version_info[:2])'; \
	if [ "$$("$(VENV_PYTHON)" -c "$$version" 2>/dev/null)" = "$$("$$python" -c "$$version")" ]; then \
		"$$python" -m venv "$(VENV_DIR)"; \
	else \
		"$$python" -m venv --clear "$(VENV_DIR)"; \
	fi
	@$(VENV_PIP) install --quiet --upgrade pip
	@$(VENV_PIP) install --quiet -r $(REQUIREMENTS)
	@PYTHONWARNINGS="$${PYTHONWARNINGS:+$$PYTHONWARNINGS,}ignore:Editable installation.:UserWarning:setuptools.command.editable_wheel" $(VENV_PIP) install --quiet -e $(CLI_DIR)
	@touch $@

.PHONY: setup
setup:
	@rm -f $(VENV_STAMP)
	@$(MAKE) $(VENV_STAMP)

# ── Configuration ──────────────────────────────────────────────────────────

.PHONY: menuconfig
menuconfig: $(VENV_STAMP)
	@$(OVE) menuconfig

_DEV_DEPS := buildroot lxp zephyr nuttx nuttx-apps
_DEV_TARGETS := $(foreach dep,$(_DEV_DEPS),$(addprefix $(dep)-,modify reset finish))

# Multiple finish actions can update the same manifest.
ifneq ($(filter $(_DEV_TARGETS),$(MAKECMDGOALS)),)
.NOTPARALLEL:
endif

# For example, nuttx-apps-modify runs ove nuttx --apps --modify.
.PHONY: $(_DEV_TARGETS)
$(_DEV_TARGETS): $(VENV_STAMP)
	@$(OVE) $(subst -, --,$@)

# Linux personality rootfs: make buildroot, or a Buildroot target in the
# workspace's output (make buildroot-busybox-rebuild); VAR=value passes on.
# The shell re-reads the values, so pass plain ones only; use
# 'ove buildroot <target> VAR=...' for values with shell characters.
# Defined before %_defconfig so that buildroot-<x>_defconfig reaches ove.
.PHONY: buildroot
buildroot: $(VENV_STAMP)
	@$(OVE) buildroot $(MAKEOVERRIDES)

buildroot-%: $(VENV_STAMP) FORCE
	@$(OVE) buildroot "$*" $(MAKEOVERRIDES)

%_defconfig: $(VENV_STAMP)
	@$(OVE) defconfig $@

# Fragment-based configuration: make <board>.<rtos>.<app>
# Examples:
#   make qemu.freertos.example_c
#   make stm32f746.zephyr.benchmark_rust
#   make qemu.nuttx.example_net_cpp_zh
#   make web.freertos.example_c      (the qemu board's browser variant)
#
# Detect dot-separated targets in MAKECMDGOALS and generate rules for them.
# Exclude paths (slashes) — `setup`'s recursive make passes the absolute
# $(VENV_STAMP) path through MAKECMDGOALS, which would otherwise match here
# and shadow the venv-build rule. Also exclude allconfigs-* / alldefconfigs
# and buildroot-* which have their own pattern rules.
_DOT_TARGETS := $(foreach t,$(MAKECMDGOALS),$(if $(findstring /,$(t)),,$(if $(findstring .,$(t)),$(if $(filter allconfigs-% alldefconfigs buildroot-%,$(t)),,$(t)))))
ifneq ($(_DOT_TARGETS),)
# Each goal calls `ove defconfig-fragments`, which rewrites the single shared
# .config. Running multiple goals in parallel would race on that file, so
# serialize when we see more than one dot-target on the command line.
.NOTPARALLEL:
.PHONY: $(_DOT_TARGETS)
$(_DOT_TARGETS): $(VENV_STAMP)
	@$(OVE) defconfig-fragments "$@"
endif

.PHONY: savedefconfig
savedefconfig: $(VENV_STAMP)
	@$(OVE) savedefconfig

.PHONY: nuttx-menuconfig
nuttx-menuconfig: $(VENV_STAMP)
	@$(OVE) rtos-menuconfig nuttx

.PHONY: zephyr-menuconfig
zephyr-menuconfig: $(VENV_STAMP)
	@$(OVE) rtos-menuconfig zephyr

# ── Build pipeline ─────────────────────────────────────────────────────────

.PHONY: download
download: $(VENV_STAMP)
	@$(OVE) $(if $(filter 1,$(V)),-v) download $(if $(filter 1,$(DRYRUN)),--dry-run)

.PHONY: configure
configure: $(VENV_STAMP)
	@$(OVE) $(if $(filter 1,$(V)),-v) configure $(if $(filter 1,$(DRYRUN)),--dry-run)

.PHONY: build
build: $(VENV_STAMP)
	@$(OVE) $(if $(filter 1,$(V)),-v) build $(if $(filter 1,$(JSON)),--json) $(if $(filter 1,$(DRYRUN)),--dry-run)

.PHONY: all
all: $(VENV_STAMP)
	@$(OVE) $(if $(filter 1,$(V)),-v) all $(if $(filter 1,$(JSON)),--json) $(if $(filter 1,$(DRYRUN)),--dry-run)

# Build all app configurations for a given board.rtos pair.
# Usage: make allconfigs-qemu.freertos
#        make allconfigs-stm32f746.zephyr
.PHONY: allconfigs-%
allconfigs-%: $(VENV_STAMP)
	@$(OVE) allconfigs "$*"

.PHONY: alldefconfigs
alldefconfigs: $(VENV_STAMP)
	@RTOSES="freertos nuttx zephyr"; \
	for d in "$(OVE_DIR)/boards"/*; do \
		[ -f "$$d/board.yaml" ] || continue; \
		board="$${d##*/}"; \
		for rtos in $$RTOSES; do \
			echo ""; \
			echo "############################################################"; \
			echo "# allconfigs-$$board.$$rtos"; \
			echo "############################################################"; \
			$(OVE) allconfigs "$$board.$$rtos" || true; \
		done; \
	done

# ── Run / Flash / Debug ───────────────────────────────────────────────────

.PHONY: run
run: $(VENV_STAMP)
	@$(OVE) run $(if $(filter 1,$(HEADLESS)),--headless) $(EXTRA)

.PHONY: flash
flash: $(VENV_STAMP)
	@$(OVE) flash

# ── Tests ──────────────────────────────────────────────────────────────────

.PHONY: test
test: $(VENV_STAMP)
	@$(OVE) test $(if $(filter 1,$(JSON)),--json)

# Unit tests for the ove CLI and its tooling scripts.
.PHONY: test-python
test-python: $(VENV_STAMP)
	@$(VENV_PYTHON) -m unittest discover -s $(OVE_DIR)/tests/python

# Dashboard trace/profiler decoder tests run app.js under a DOM shim.
# Requires Node 18 or later (node:test).
.PHONY: test-js
test-js:
	@node --test $(OVE_DIR)/tests/js/*.test.mjs

# ── Benchmarks ─────────────────────────────────────────────────────────────
# `make benchmarks-<platform>` — build all 4 bindings (c, cpp, rust, zig)
# of the benchmark app for the given platform, run each, and emit a
# cross-binding comparison report.  See `ove benchmarks --help`.
#
#   stm32f746g-discovery   — flashes via openocd and tails the
#                            picocom-written serial log
#                            ($OVE_SERIAL_LOG, default /tmp/serial.log).
#                            Report at
#                            output/stm32f746/freertos/_benchmarks/report.md
#
# Use SKIPBUILD=1 to skip the per-binding builds (re-flash + re-run only).
# Use ZEROHEAP=1 to build and run the *_zh variants and write the
# generated report to docs-site/docs/benchmarks/<rtos>-zeroheap.md.
.PHONY: benchmarks-%
benchmarks-%: $(VENV_STAMP)
	@$(OVE) benchmarks \
		$(if $(filter 1,$(SKIPBUILD)),--skip-build) \
		$(if $(filter 1,$(ZEROHEAP)),--zeroheap) \
		$(foreach b,$(BINDING),--binding $(b)) \
		"$*"

test-%: $(VENV_STAMP) FORCE
	@$(OVE) test $* $(if $(filter 1,$(JSON)),--json)

.PHONY: FORCE
FORCE:

TEST_CMAKE = LXP_DIR="$$($(VENV_PYTHON) -c 'import sys; from ove.lxp import ensure_lxp; print(ensure_lxp(sys.argv[1]))' "$(OVE_DIR)")" && \
	OVE_LXP_DIR="$$LXP_DIR" cmake -S $(OVE_DIR)/tests

ASAN_BUILD_DIR := $(OVE_DIR)/output/tests/stub_asan

.PHONY: asan
asan: $(VENV_STAMP)
	@$(TEST_CMAKE) -B $(ASAN_BUILD_DIR)
	@cmake --build $(ASAN_BUILD_DIR) --target ove_test_stub_asan -j$$(nproc)
	@$(ASAN_BUILD_DIR)/ove_test_stub_asan

COVERAGE_OUTPUT_DIR        := $(OVE_DIR)/output/tests/coverage
COVERAGE_STUB_DIR          := $(OVE_DIR)/output/tests/stub_coverage
COVERAGE_CPP_DIR           := $(OVE_DIR)/output/tests/cpp_coverage
COVERAGE_RUST_DIR          := $(OVE_DIR)/output/tests/rust_coverage
COVERAGE_QEMU_FREERTOS_DIR := $(OVE_DIR)/output/tests/qemu_freertos_coverage
COVERAGE_REQUIRE_ALL       ?=
COVERAGE_TRACEFILES        := $(COVERAGE_STUB_DIR)/coverage/coverage.filtered.info \
	$(COVERAGE_CPP_DIR)/coverage/coverage.filtered.info \
	$(COVERAGE_RUST_DIR)/coverage.filtered.info \
	$(COVERAGE_QEMU_FREERTOS_DIR)/coverage.filtered.info

.PHONY: test-stub-coverage
test-stub-coverage: $(VENV_STAMP)
	@$(TEST_CMAKE) -B $(COVERAGE_STUB_DIR) -DOVE_TEST_BUILD_COVERAGE=ON
	@cmake --build $(COVERAGE_STUB_DIR) --target coverage -j$$(nproc)

.PHONY: test-cpp-coverage
test-cpp-coverage:
	@cmake -S $(OVE_DIR)/tests/cpp -B $(COVERAGE_CPP_DIR) -DOVE_TEST_BUILD_COVERAGE=ON
	@cmake --build $(COVERAGE_CPP_DIR) --target coverage -j$$(nproc)

.PHONY: coverage
coverage: $(VENV_STAMP)
	@command -v lcov >/dev/null 2>&1 && command -v genhtml >/dev/null 2>&1 || { \
		echo ""; \
		echo "ERROR: lcov/genhtml not found."; \
		echo ""; \
		echo "  Ubuntu/Debian:  sudo apt install lcov"; \
		echo ""; \
		exit 1; \
	}
	@$(MAKE) --no-print-directory test-stub-coverage
	@$(MAKE) --no-print-directory test-cpp-coverage
	@$(OVE) test rust-coverage
	@$(OVE) test qemu-freertos-coverage
	@$(MAKE) --no-print-directory coverage-merge

# Merge available tracefiles and generate the HTML report and summary.
# COVERAGE_REQUIRE_ALL=1 fails after reporting if a tracefile is missing
# or empty.
.PHONY: coverage-merge
coverage-merge:
	@command -v lcov >/dev/null 2>&1 && command -v genhtml >/dev/null 2>&1 || { \
		echo "ERROR: lcov/genhtml not found (Ubuntu/Debian: sudo apt install lcov)"; \
		exit 1; \
	}
	@mkdir -p $(COVERAGE_OUTPUT_DIR)
	@lcov \
		$(foreach tracefile,$(wildcard $(COVERAGE_TRACEFILES)),--add-tracefile $(tracefile)) \
		--rc branch_coverage=1 \
		--output-file   $(COVERAGE_OUTPUT_DIR)/coverage.info \
		--ignore-errors inconsistent,format,empty
	@genhtml $(COVERAGE_OUTPUT_DIR)/coverage.info \
		--branch-coverage \
		--output-directory $(COVERAGE_OUTPUT_DIR)/html \
		--ignore-errors source,mismatch
	@lcov --summary $(COVERAGE_OUTPUT_DIR)/coverage.info \
		--rc branch_coverage=1 \
		--ignore-errors inconsistent,format,empty || true
	@echo ""
	@echo "Combined coverage report: $(COVERAGE_OUTPUT_DIR)/html/index.html"
ifeq ($(COVERAGE_REQUIRE_ALL),1)
	@status=0; \
	for tracefile in $(COVERAGE_TRACEFILES); do \
		if ! test -s "$$tracefile"; then \
			echo "ERROR: missing or empty coverage tracefile: $$tracefile" >&2; \
			status=1; \
		fi; \
	done; \
	exit $$status
endif

# ── Quality / CI ──────────────────────────────────────────────────────────

.PHONY: doctor
doctor: $(VENV_STAMP)
	@$(OVE) doctor $(if $(filter 1,$(JSON)),--json)

.PHONY: lint
lint: $(VENV_STAMP)
	@$(OVE) ensure-toolchain zig
	@$(OVE) lint
	@# Fail lint on Rust bindings stub drift.
	@# Generated doc attributes can vary by libclang version.
	@$(OVE_DIR)/scripts/regen-bindings-stub.sh --check

# Run clang-tidy against supported firmware or native backend commands. Reuses
# any existing output/<board>/<rtos>/<app>/build/firmware/compile_commands.json
# (or output/tests/{qemu,renode}-<rtos>*/build/compile_commands.json) and
# scopes to backends/<rtos>/*.c.  SKIPs cleanly if no firmware build is
# present — bootstrap one first via e.g. `make stm32f746.freertos.benchmark_c`.
.PHONY: lint-backends
lint-backends: $(VENV_STAMP)
	@$(OVE) lint --only clang-tidy-backends

.PHONY: format
format: $(VENV_STAMP)
	@$(OVE) format

.PHONY: ci
ci: $(VENV_STAMP)
	@$(OVE) ci $(if $(filter 1,$(KEEPGOING)),--keep-going)

# Run Miri (Rust UB detector) over the allocator and pure-Rust binding tests.
# Uses DOCS_RS=1 to take build.rs's stub-bindings path so we don't need a
# configured C workspace; FFI-calling tests live in tests/rust and are
# unreachable under Miri by design (Miri can't execute extern "C" calls
# into the stub library).  Requires nightly + the `miri` component.
.PHONY: miri
miri:
	@cargo +nightly miri test --manifest-path bindings/rust/ove-allocator/Cargo.toml
	@DOCS_RS=1 cargo +nightly miri test \
		--manifest-path bindings/rust/ove/Cargo.toml \
		--features std

# Run GCC -fanalyzer over the C source tree.  Closest C analog of Rust's
# Miri / C++'s UBSan+ASan job: catches null deref, use-after-free,
# double-free, leak-on-realloc, uninitialized-read defects via abstract
# interpretation rather than runtime checks.  Output is filtered to
# ove-only paths because the third-party cmocka harness has known
# analyzer false-positives that aren't actionable here.  Run on demand;
# not gated in CI to avoid noise from any future toolchain bump.
.PHONY: c-analyze
c-analyze: $(VENV_STAMP)
	@$(TEST_CMAKE) -B output/tests/c_analyzer \
		-DCMAKE_C_COMPILER=gcc \
		-DCMAKE_C_FLAGS="-fanalyzer -Wno-analyzer-too-complex" \
		-DCMAKE_BUILD_TYPE=Debug
	@cmake --build output/tests/c_analyzer -j$$(nproc) 2>&1 \
		| grep -E "(include/ove|backends|tests/include|tests/src).*analyzer-" \
		| (grep . && echo "FAIL: see analyzer findings above" && exit 1) \
		|| echo "OK: no -fanalyzer findings in ove sources"

.PHONY: manifest
manifest: $(VENV_STAMP)
	@$(OVE) manifest $(if $(filter 1,$(CHECK)),--check)

# Shell completion scripts — `make completion-bash > ~/.bash_completion.d/ove`.
.PHONY: completion-%
completion-%: $(VENV_STAMP)
	@$(OVE) completion $*

# Workspace-independent toolchain fetch — `make ensure-toolchain-zig`.
.PHONY: ensure-toolchain-%
ensure-toolchain-%: $(VENV_STAMP)
	@$(OVE) ensure-toolchain $*

# ── Documentation ────────────────────────────────────────────────────────────

.PHONY: docs docs-demos docs-serve docs-clean

docs: $(VENV_STAMP) ## Build complete documentation site
	@echo "==> Generating Doxyfile.predefined from Kconfig..."
	python3 scripts/kconfig_doxyfile_gen.py
	@echo "==> Generating C API docs (Doxygen)..."
	@mkdir -p output/docs/doxygen
	doxygen Doxyfile
	@echo "==> Generating C++ API docs (Doxygen)..."
	@mkdir -p output/docs/doxygen-cpp
	doxygen Doxyfile.cpp
	@echo "==> Generating Rust API docs..."
	# DOCS_RS=1 sets the `docsrs` cfg via the ove crate's build.rs (it
	# emits `cargo:rustc-cfg=docsrs` itself). We deliberately do NOT
	# pass `--cfg docsrs` in RUSTDOCFLAGS — that would propagate to
	# every transitive dep, and some (e.g. proc-macro2) gate
	# `#![feature(doc_cfg)]` on `cfg(docsrs)` which needs nightly.
	DOCS_RS=1 cargo doc \
		--features std,async,async-net,async-net-qemu-shm,async-net-stm32f7-eth,embedded-hal,embedded-hal-async,embedded-io,embedded-io-async,fugit \
		--manifest-path bindings/rust/ove/Cargo.toml
	@$(VENV_PYTHON) -c 'import sys; from ove.download import ensure_lvgl; ensure_lvgl(sys.argv[1])' "$(OVE_DIR)"
	@echo "==> Generating Zig API docs (autodoc)..."
	@mkdir -p output/docs/zig-staging
	@cp bindings/zig/ove/ove_config_docs.h output/docs/zig-staging/ove_config.h
	@$(MAKE) ensure-toolchain-zig
	@ZIG=$$(find $(OVE_DIR)/output/toolchains -maxdepth 2 -name zig -type f 2>/dev/null | head -1); \
	if [ -z "$$ZIG" ]; then ZIG=$$(command -v zig 2>/dev/null); fi; \
	if [ -z "$$ZIG" ]; then echo "ERROR: zig not found"; exit 1; fi; \
	echo "  Using: $$ZIG"; \
	$$ZIG build-lib bindings/zig/ove/src/root.zig \
		-femit-docs=output/docs/zig -fno-emit-bin \
		-isystem include -isystem output/docs/zig-staging \
		-lc -isystem dl -isystem tests/host
	@echo "==> Extracting Kconfig reference..."
	python3 scripts/kconfig_doc_extract.py
	@echo "==> Building MkDocs site..."
	cd docs-site && mkdocs build
	@echo "==> Copying C API (Doxygen) into site..."
	cp -r output/docs/doxygen/html docs-site/site/api/c
	@echo "==> Copying C++ API (Doxygen) into site..."
	cp -r output/docs/doxygen-cpp/html docs-site/site/api/cpp
	@echo "==> Copying rustdoc HTML into site..."
	cp -r output/cargo/doc docs-site/site/api/rust
	@echo "==> Copying Zig autodoc HTML into site..."
	cp -r output/docs/zig docs-site/site/api/zig
	@echo "==> Documentation built: docs-site/site/"

# The browser demos the pages link to: the configurations
# docs-site/demos.yml lists, added to the built site.  Run after `docs`,
# which starts the site from scratch.
docs-demos: $(VENV_STAMP) ## Build the browser demos into the docs site
	@$(OVE) docs-demos

# DEMOS=0 serves the pages alone (the demos need the WebAssembly QEMU, and
# so Docker or Podman the first time).
docs-serve: docs ## Build docs + browser demos and start local preview server
	@$(if $(filter 0,$(DEMOS)),echo "==> Skipping the browser demos (DEMOS=0)",$(MAKE) docs-demos)
	@echo "==> Serving docs at http://localhost:8000"
	cd docs-site/site && python3 -m http.server 8000

docs-clean: ## Remove generated documentation
	rm -rf output/docs docs-site/site docs-site/docs/build-system/kconfig.md

# ── IDE integration ────────────────────────────────────────────────────────

.PHONY: vscode
vscode: $(VENV_STAMP)
	@$(OVE) vscode $(if $(filter 1,$(NO_OPEN)),--no-open)

# ── Board tools ────────────────────────────────────────────────────────────

.PHONY: board-import-zephyr
board-import-zephyr: $(VENV_STAMP)
	@if [ -z "$(BOARD)" ]; then \
		echo "Error: BOARD not set. Usage: make board-import-zephyr BOARD=<name>"; \
		exit 1; \
	fi
	@$(OVE) board import --rtos zephyr --name $(BOARD) \
		$(if $(OVE_NAME),--ove-name $(OVE_NAME))

.PHONY: board-import-nuttx
board-import-nuttx: $(VENV_STAMP)
	@if [ -z "$(BOARD)" ]; then \
		echo "Error: BOARD not set. Usage: make board-import-nuttx BOARD=<name>"; \
		exit 1; \
	fi
	@$(OVE) board import --rtos nuttx --name $(BOARD) \
		$(if $(OVE_NAME),--ove-name $(OVE_NAME))

.PHONY: board-list
board-list: $(VENV_STAMP)
	@$(OVE) board list

# ── Clean ──────────────────────────────────────────────────────────────────

.PHONY: clean
clean:
	@$(OVE) clean 2>/dev/null || { \
		ws="$${OVE_WORKSPACE_DIR:-output/current}"; \
		echo "Cleaning build artifacts in $$ws..."; \
		if [ -d "$$ws" ]; then \
			rm -rf -- "$$ws/build" "$$ws/generated" "$$ws/images" && \
			if [ -L "$$ws/toolchain" ] || [ -f "$$ws/toolchain" ]; then \
				rm -f -- "$$ws/toolchain"; \
			fi; \
		fi; \
	}

.PHONY: clean-sources
clean-sources:
	@$(OVE) clean --sources

.PHONY: clean-all
clean-all:
	@$(OVE) clean --all 2>/dev/null || { \
		echo "Cleaning all workspaces..."; \
		if [ -d output ]; then find -H output -mindepth 1 -maxdepth 1 ! -name dev -exec rm -rf {} +; rmdir output 2>/dev/null || true; fi; \
		rm -f .config; \
	}

.PHONY: distclean
distclean:
	@$(OVE) clean --dist 2>/dev/null || { \
		echo "Cleaning everything (output except output/dev, downloads, venv, config)..."; \
		if [ -d output ]; then find -H output -mindepth 1 -maxdepth 1 ! -name dev -exec rm -rf {} +; rmdir output 2>/dev/null || true; fi; \
		rm -rf dl .venv; \
		rm -f .config .config.old; \
	}

# ── Help ───────────────────────────────────────────────────────────────────

.PHONY: help
help:
	@echo ""
	@echo "oveRTOS Build System"
	@echo "===================="
	@echo ""
	@echo "Configuration:  make <board>.<rtos>.<app>"
	@echo ""
	@echo "  Boards:"
	@for d in "$(OVE_DIR)/boards"/*; do \
		[ -f "$$d/board.yaml" ] || continue; \
		board="$${d##*/}"; \
		rtoses=$$(find "$$d" -maxdepth 1 -mindepth 1 -type d -not -name src -not -name cmake -not -name common | \
			  sed 's|.*/||' | sort | tr '\n' ' '); \
		printf "    %-28s  [%s]\n" "$$board" "$$rtoses"; \
	done
	@echo ""
	@echo "  Apps:"
	@for lang in c cpp rust zig; do \
		langdir="$(OVE_DIR)/apps/$$lang"; \
		[ -d "$$langdir" ] || continue; \
		printf "    [%s]\n" "$$lang"; \
		for f in $$(find "$$langdir" -name "app.yaml" -type f | sort); do \
			cname=$$(grep 'config_name:' $$f | head -1 | sed 's/.*config_name: *//'); \
			desc=$$(grep 'description:' $$f | head -1 | sed 's/.*description: *"*//;s/"*$$//'); \
			if [ -n "$$cname" ]; then printf "      %-26s  %s\n" "$$cname" "$$desc"; fi; \
		done; \
	done
	@echo ""
	@echo "  Examples:"
	@echo "    make qemu.freertos.example_c"
	@echo "    make stm32f746.zephyr.benchmark_rust"
	@echo "    make qemu.nuttx.example_net_zh"
	@echo "    make web.freertos.example_c       (qemu, packaged for a browser)"
	@echo ""
	@echo "  Other:"
	@echo "    menuconfig              - Interactive configuration (TUI)"
	@echo "    savedefconfig           - Save current config as minimal defconfig"
	@echo "    nuttx-menuconfig        - NuttX native kernel menuconfig"
	@echo "    zephyr-menuconfig       - Zephyr native kernel menuconfig"
	@echo "    buildroot               - Rebuild the Linux personality rootfs"
	@echo "    buildroot-<target>      - Run a Buildroot goal or package action"
	@echo ""
	@echo "  Buildroot examples (Linux personality workspace):"
	@echo "    make buildroot-help                           - List upstream targets"
	@echo "    make buildroot-menuconfig                     - Configure Buildroot"
	@echo "    make buildroot-busybox-menuconfig             - Configure BusyBox"
	@echo "    make buildroot-busybox-rebuild                - Rebuild BusyBox"
	@echo "    make buildroot-printvars VARS=BUSYBOX_VERSION - Show BusyBox version"
	@echo "  ove blocks some upstream targets, such as savedefconfig."
	@echo "  Run make buildroot after package changes to regenerate the image."
	@echo ""
	@echo "Build:"
	@echo "  all (default)           - Full pipeline: download, configure, build"
	@echo "  build                   - Build firmware only (skip download/configure)"
	@echo "  download                - Download RTOS sources to dl/"
	@echo "  configure               - Generate config files from .config"
	@echo "  allconfigs-<board>.<rtos> - Build all apps for a board/RTOS pair"
	@echo "  alldefconfigs           - Build every configuration (all boards/RTOSes)"
	@echo "  setup                   - (Re)create Python venv and install CLI"
	@echo "  flash                   - Flash firmware to target board"
	@echo "  run                     - Run firmware (QEMU, or serve a web bundle)"
	@echo "  run HEADLESS=1          - Run firmware without display viewer"
	@echo "  run EXTRA=\"<args>\"      - Forward extra args to runner (e.g. QEMU flags)"
	@echo ""
	@echo "  Build flags:"
	@echo "    V=1                   - Stream verbose build output (Buildroot uses brmake milestones)"
	@echo "    DRYRUN=1              - Dry-run for download/configure/build"
	@echo "    JSON=1                - Emit JSON summary for build/test/doctor"
	@echo ""
	@echo "Dev mode:"
	@echo "  <dep> = buildroot, lxp, zephyr, nuttx (kernel), or nuttx-apps"
	@echo "  make <dep>-modify       - Switch to an editable checkout in output/dev/"
	@echo "  make <dep>-reset        - Use the pinned revision and keep the checkout"
	@echo "  make <dep>-finish       - Update the pin if needed, export unpushed"
	@echo "                            commits as patches and leave dev mode"
	@echo "  Examples:"
	@echo "    make buildroot-modify"
	@echo "    make nuttx-apps-modify"
	@echo ""
	@echo "Tests:"
	@echo "  test                    - Run the default sim group"
	@echo "  test-<name>             - Run a test target or group (see ove test --help)"
	@echo "  test-stub               - Stub backend tests"
	@echo "  test-cpp                - C++ binding tests"
	@echo "  test-rust               - Rust binding tests"
	@echo "  test-zig                - Zig binding tests"
	@echo "  test-python             - ove CLI and tooling unit tests"
	@echo "  test-js                 - Dashboard trace/profiler parser tests (Node)"
	@echo "  test-nuttx              - NuttX simulator tests"
	@echo "  test-nuttx-sanitize     - NuttX simulator tests (ASan and UBSan)"
	@echo "  test-zephyr             - Zephyr native_sim tests"
	@echo "  test-qemu               - All QEMU ARM tests"
	@echo "  test-qemu-freertos      - FreeRTOS QEMU ARM tests"
	@echo "  test-qemu-freertos-zeroheap - FreeRTOS QEMU ARM tests (zero-heap)"
	@echo "  test-qemu-nuttx         - NuttX QEMU ARM tests"
	@echo "  test-qemu-nuttx-zeroheap  - NuttX QEMU ARM tests (zero-heap)"
	@echo "  test-qemu-nuttx-cpuload - NuttX QEMU ARM tests (cpuload accounting, as apps)"
	@echo "  test-qemu-nuttx-kasan   - NuttX QEMU ARM heap tests (KASan and app UBSan)"
	@echo "  test-qemu-zephyr        - Zephyr QEMU ARM tests"
	@echo "  test-qemu-zephyr-zeroheap - Zephyr QEMU ARM tests (zero-heap)"
	@echo "  test-kconfig-matrix-<rtos> - QEMU trace and profiler configuration builds"
	@echo "  test-qemu-<rtos>-trace - Check trace and profiler streams from the QEMU example"
	@echo "  test-renode             - All Renode STM32F746 targets (FreeRTOS / Zephyr / NuttX)"
	@echo "  test-hw-stm32f746-<rtos>{,-zeroheap} - Manual HIL on real Discovery board."
	@echo "                            Requires OVE_HW_SERIAL_PORT=/dev/ttyACMx and"
	@echo "                            an installed openocd; never run by test-all/CI."
	@echo "  test-all                - All tests (sim + QEMU + Renode; excludes HW)"
	@echo "  asan                    - Build and run stub with AddressSanitizer + UBSan"
	@echo "  coverage                - HTML coverage for stub, C++, Rust and QEMU FreeRTOS"
	@echo ""
	@echo "Quality / CI:"
	@echo "  doctor                  - Check host environment (toolchains, deps, venv)"
	@echo "  doctor JSON=1           - Emit JSON diagnostic report"
	@echo "  lint                    - Formatters (check) + correctness linters"
	@echo "                            (clang-format -n, clang-tidy, cargo fmt --check,"
	@echo "                             cargo clippy, zig fmt --check, zig ast-check,"
	@echo "                             ruff, backend-struct guard)"
	@echo "  format                  - Apply formatters in place (no linters)"
	@echo "  ci                      - Run pre-merge gates (doctor + lint + test all)"
	@echo "  ci KEEPGOING=1          - Keep running CI stages after a failure"
	@echo "  manifest                - Show manifest versions and integrity status"
	@echo "  manifest CHECK=1        - Exit non-zero if manifest has uncommitted changes"
	@echo "  completion-bash|zsh|fish  - Emit shell completion script on stdout"
	@echo "  ensure-toolchain-zig    - Install the zig toolchain"
	@echo "  ensure-toolchain-zephyr-sdk - Install the Zephyr SDK"
	@echo "  ensure-toolchain-qemu-wasm - Build QEMU for WebAssembly (web variant)"
	@echo "  ensure-toolchain-qemu-native - Build the native QEMU with a larger AN500/AN521 PSRAM"
	@echo ""
	@echo "Documentation:"
	@echo "  docs                    - Build complete documentation site"
	@echo "  docs-demos              - Build the browser demos into the docs site"
	@echo "  docs-serve              - Build docs + demos and start local preview server"
	@echo "  docs-serve DEMOS=0      - Same, without the browser demos"
	@echo "  docs-clean              - Remove generated documentation"
	@echo ""
	@echo "IDE:"
	@echo "  vscode                  - Generate .vscode/ for the active workspace and launch VSCode"
	@echo "  vscode NO_OPEN=1        - Generate .vscode/ only; do not launch 'code'"
	@echo ""
	@echo "Board tools:"
	@echo "  board-import-zephyr BOARD=<name>  - Import board from Zephyr"
	@echo "  board-import-nuttx  BOARD=<name>  - Import board from NuttX"
	@echo "  board-list                        - List all boards"
	@echo ""
	@echo "Clean:"
	@echo "  clean                   - Clean active workspace"
	@echo "  clean-sources           - Remove unused shared sources and old development trees"
	@echo "  clean-all               - Remove all workspaces (output/, keeps output/dev/)"
	@echo "  distclean               - Full reset (output/ except output/dev/, dl/, .venv, .config)"
	@echo ""
	@echo "Scaffolding:"
	@echo "  ove app new --lang {c,cpp,rust,zig} --name <name>"
	@echo "                          - Stamp a new external app from the bundled template"
	@echo ""
	@echo "CLI:"
	@echo "  .venv/bin/ove <command> - Direct CLI usage (after 'make setup')"
	@echo ""
	@echo "New to oveRTOS?  Visit the quickstart:"
	@echo "  https://varcain.github.io/oveRTOS/getting-started/quickstart/"
	@echo "Hit a wall?  Run 'make doctor' or browse:"
	@echo "  https://varcain.github.io/oveRTOS/getting-started/troubleshooting/"
	@echo ""

# Default target
.DEFAULT_GOAL := all

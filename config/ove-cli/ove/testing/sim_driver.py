# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Owned QEMU launches for standalone Linux simulator drivers."""

import os
import subprocess
import sys
import tempfile
from pathlib import Path

from ove import utils

REPO = Path(__file__).resolve().parents[4]


def run_sim(log, *, qemu_timeout, timeout, seq=None):
    """Return console text and the persistent log path after a successful run."""
    env = os.environ.copy()
    # Keep QEMU_TIMEOUT for compatibility. The board launcher clears it,
    # so run_owned_process enforces the deadline.
    if seq is None:
        command = [".venv/bin/ove", "run", "--headless"]
        env["QEMU_TIMEOUT"] = str(qemu_timeout)
        stdin = subprocess.DEVNULL
    else:
        pipeline = f"( {seq} ) | QEMU_TIMEOUT={qemu_timeout} .venv/bin/ove run --headless"
        command = ["/bin/sh", "-c", pipeline]
        stdin = None

    try:
        with (open(log, "w+b") if log is not None else tempfile.NamedTemporaryFile(
                mode="w+b", prefix=f"{Path(sys.argv[0]).stem}_", suffix=".log", delete=False)) as output:
            print(f"Simulator log: {output.name}", flush=True)
            rc = utils.run_owned_process(command, env=env, timeout=timeout, cwd=REPO,
                                         stdin=stdin, stdout=output)
            if rc != 0:
                print(f"RESULT: FAIL (rc={rc} timed_out={rc == 124})", file=sys.stderr)
                raise SystemExit(1)
            output.seek(0)
            return output.read().decode("latin-1"), output.name
    except OSError as exc:
        print(f"RESULT: FAIL (simulator launch or log error: {exc})", file=sys.stderr)
        raise SystemExit(1) from exc

# SPDX-License-Identifier: MIT
"""Extract the production AGX3 boot path used by the J813 host replays."""

import re
from pathlib import Path

SOURCE = Path(__file__).resolve()


def check_dispatch(text, fn, operation):
    """Verify the backend used by the public wrapper before isolating its body."""
    wrapper = fn(text, "agxw_g17_boot_" + operation)
    assert f"agxw_boot_ops(b)->{operation}(" in wrapper, operation
    assert f".{operation} = PFX##_{operation}," in text, operation
    assert re.search(
        r'static const struct agxw_boot_backend_ops g_agx3_boot_ops\s*=\s*'
        r'AGXW_BOOT_BACKEND_ENTRY\(\s*"agx3",\s*agx3_boot,', text
    ), "AGX3 backend binding"
    run = fn(text, "agxw_g17_boot_run")
    assert "agxw_boot_backend_for_config(config)" in run and "b->backend_ops = be;" in run
    ops = fn(text, "agxw_boot_ops")
    assert "b->backend_ops" in ops and "agxw_boot_backend_for_config(&b->config)" in ops
    assert "return &g_agx3_boot_ops;" in fn(text, "agxw_boot_backend_for_config")
    return fn(text, "agx3_boot_" + operation)


def stop_retained(text, fn, mac, *, cpu_constants):
    stop = check_dispatch(text, fn, "stop_retained")
    assert "return stop_confirm(b, 0);" in stop
    macros = ["BACKSTOP", "STOP_WAIT_US", "STOP_STEP_US", "hw_read32", "hw_write32"]
    if cpu_constants:
        macros.extend(("CPU_CONTROL", "CPU_RUN", "CPU_STOP_SECOND_CLEAR"))
    parts = ['#include "agxw_boot_common.h"']
    parts.extend(mac(text, key) for key in macros)
    parts.extend(fn(text, name) for name in (
        "ticks", "wait_elapsed_us", "wait_expired", "wait_record", "wait_done",
        "wait_timeout", "cpu_stop_all", "stop_confirm",
    ))
    parts.append(stop)
    # Only the AGX3 stop callback is linked into these J813 models. Use the
    # production selectors so an unexpected backend cannot pass as AGX3.
    parts.append("""
static const struct agxw_boot_backend_ops g_agx3_boot_ops = {
    .name = "agx3", .stop_retained = agx3_boot_stop_retained,
};
static const struct agxw_boot_backend_ops g_g15_boot_ops, g_g14_v27_2_boot_ops,
    g_g18_boot_ops, g_g16x_boot_ops;
""")
    parts.extend(fn(text, name) for name in (
        "agxw_boot_backend_for_config", "agxw_boot_ops", "agxw_g17_boot_stop_retained",
    ))
    return parts

#!/usr/bin/env python3
"""Host regression tests for EchoSync outdoor battery BLE keepalive policy (Plan A).

- Always validates policy constants in components/ble_config/include/ble_keepalive_policy.h
  and runs the full Python reference state-machine test suite.
- When a host C compiler (gcc/clang/cc) is available in PATH, also compiles and executes
  tests/test_ble_keepalive.c with -Wall -Wextra -Werror directly against the real C header.
"""

from __future__ import annotations

from dataclasses import dataclass
from enum import Enum
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
POLICY_HEADER = REPO_ROOT / "components" / "ble_config" / "include" / "ble_keepalive_policy.h"
C_TEST_SRC = REPO_ROOT / "tests" / "test_ble_keepalive.c"

BOOT_WINDOW_MS = 180_000
DISCONNECT_GRACE_MS = 30_000
IDLE_TIMEOUT_MS = 600_000


class Mode(Enum):
    SLEEP_FORCED = "sleep_forced"
    USB = "usb"
    BOOT_WINDOW = "boot_window"
    BATTERY_CONNECTED = "battery_connected"
    DISCONNECT_GRACE = "disconnect_grace"
    IDLE_TIMEOUT = "idle_timeout"
    BATTERY_IDLE = "battery_idle"


@dataclass
class PolicyInput:
    sleep_pending: bool = False
    usb_present: bool = False
    connected: bool = False
    now_ms: int = 0
    boot_ready_ms: int = 0
    boot_ready_valid: bool = True
    last_activity_ms: int = 0
    disconnect_grace_until_ms: int = 0


@dataclass
class PolicyDecision:
    mode: Mode
    should_disconnect: bool
    should_advertise: bool
    use_battery_adv_interval: bool
    clear_disconnect_grace: bool
    remaining_ms: int = 0


def compute_disconnect_grace_until(
    now_ms: int, usb_present: bool, sleep_pending: bool, suppress_grace: bool
) -> int:
    if usb_present or sleep_pending or suppress_grace:
        return 0
    return now_ms + DISCONNECT_GRACE_MS


def evaluate_policy(inp: PolicyInput) -> PolicyDecision:
    if inp.sleep_pending:
        return PolicyDecision(
            mode=Mode.SLEEP_FORCED,
            should_disconnect=inp.connected,
            should_advertise=False,
            use_battery_adv_interval=True,
            clear_disconnect_grace=True,
        )
    if inp.usb_present:
        return PolicyDecision(
            mode=Mode.USB,
            should_disconnect=False,
            should_advertise=not inp.connected,
            use_battery_adv_interval=False,
            clear_disconnect_grace=(inp.disconnect_grace_until_ms != 0),
        )
    if inp.connected:
        idle_elapsed = max(0, inp.now_ms - inp.last_activity_ms)
        if idle_elapsed >= IDLE_TIMEOUT_MS:
            return PolicyDecision(
                mode=Mode.IDLE_TIMEOUT,
                should_disconnect=True,
                should_advertise=False,
                use_battery_adv_interval=True,
                clear_disconnect_grace=True,
                remaining_ms=0,
            )
        return PolicyDecision(
            mode=Mode.BATTERY_CONNECTED,
            should_disconnect=False,
            should_advertise=False,
            use_battery_adv_interval=True,
            clear_disconnect_grace=(inp.disconnect_grace_until_ms != 0),
            remaining_ms=IDLE_TIMEOUT_MS - idle_elapsed,
        )
    if inp.boot_ready_valid:
        boot_elapsed = max(0, inp.now_ms - inp.boot_ready_ms)
        if boot_elapsed < BOOT_WINDOW_MS:
            return PolicyDecision(
                mode=Mode.BOOT_WINDOW,
                should_disconnect=False,
                should_advertise=True,
                use_battery_adv_interval=True,
                clear_disconnect_grace=False,
                remaining_ms=BOOT_WINDOW_MS - boot_elapsed,
            )
    if inp.disconnect_grace_until_ms != 0 and inp.now_ms < inp.disconnect_grace_until_ms:
        return PolicyDecision(
            mode=Mode.DISCONNECT_GRACE,
            should_disconnect=False,
            should_advertise=True,
            use_battery_adv_interval=True,
            clear_disconnect_grace=False,
            remaining_ms=inp.disconnect_grace_until_ms - inp.now_ms,
        )
    return PolicyDecision(
        mode=Mode.BATTERY_IDLE,
        should_disconnect=False,
        should_advertise=False,
        use_battery_adv_interval=True,
        clear_disconnect_grace=(inp.disconnect_grace_until_ms != 0),
        remaining_ms=0,
    )


def verify_header_constants() -> None:
    text = POLICY_HEADER.read_text(encoding="utf-8")
    expected = {
        "BLE_KEEPALIVE_BOOT_WINDOW_MS": "180000ULL",
        "BLE_KEEPALIVE_DISCONNECT_GRACE_MS": "30000ULL",
        "BLE_KEEPALIVE_IDLE_TIMEOUT_MS": "600000ULL",
        "BLE_KEEPALIVE_BATTERY_ADV_ITVL_MIN": "160U",
        "BLE_KEEPALIVE_BATTERY_ADV_ITVL_MAX": "240U",
    }
    for macro, val in expected.items():
        pattern = rf"#define\s+{macro}\s+\({re.escape(val)}\)"
        assert re.search(pattern, text), f"Missing or unexpected macro {macro} in {POLICY_HEADER}"
    print("[PASS] header constants verified")


def run_python_tests() -> None:
    # 1. USB mode
    d = evaluate_policy(PolicyInput(usb_present=True, now_ms=500_000, boot_ready_ms=1_000, disconnect_grace_until_ms=520_000))
    assert d.mode == Mode.USB and d.should_advertise and not d.use_battery_adv_interval and d.clear_disconnect_grace
    d = evaluate_policy(PolicyInput(usb_present=True, connected=True, now_ms=500_000, boot_ready_ms=1_000))
    assert d.mode == Mode.USB and not d.should_advertise and not d.should_disconnect

    # 2. Boot window (180s)
    d = evaluate_policy(PolicyInput(now_ms=1_000, boot_ready_ms=1_000))
    assert d.mode == Mode.BOOT_WINDOW and d.should_advertise and d.use_battery_adv_interval and d.remaining_ms == BOOT_WINDOW_MS
    d = evaluate_policy(PolicyInput(now_ms=1_000 + BOOT_WINDOW_MS - 1, boot_ready_ms=1_000))
    assert d.mode == Mode.BOOT_WINDOW and d.should_advertise and d.remaining_ms == 1
    d = evaluate_policy(PolicyInput(now_ms=1_000 + BOOT_WINDOW_MS, boot_ready_ms=1_000))
    assert d.mode == Mode.BATTERY_IDLE and not d.should_advertise

    # 3. Battery connected past boot window + 10-minute idle timeout
    d = evaluate_policy(PolicyInput(connected=True, now_ms=250_000, boot_ready_ms=1_000, last_activity_ms=100_000))
    assert d.mode == Mode.BATTERY_CONNECTED and not d.should_disconnect and d.remaining_ms == IDLE_TIMEOUT_MS - 150_000
    d = evaluate_policy(PolicyInput(connected=True, now_ms=100_000 + IDLE_TIMEOUT_MS - 1, boot_ready_ms=1_000, last_activity_ms=100_000))
    assert d.mode == Mode.BATTERY_CONNECTED and not d.should_disconnect
    d = evaluate_policy(PolicyInput(connected=True, now_ms=100_000 + IDLE_TIMEOUT_MS, boot_ready_ms=1_000, last_activity_ms=100_000))
    assert d.mode == Mode.IDLE_TIMEOUT and d.should_disconnect and d.clear_disconnect_grace
    assert compute_disconnect_grace_until(700_000, False, False, True) == 0

    # 4. Disconnect 30s grace window
    grace = compute_disconnect_grace_until(300_000, False, False, False)
    assert grace == 330_000
    d = evaluate_policy(PolicyInput(now_ms=329_999, boot_ready_ms=1_000, disconnect_grace_until_ms=grace))
    assert d.mode == Mode.DISCONNECT_GRACE and d.should_advertise and d.use_battery_adv_interval and d.remaining_ms == 1
    d = evaluate_policy(PolicyInput(now_ms=330_000, boot_ready_ms=1_000, disconnect_grace_until_ms=grace))
    assert d.mode == Mode.BATTERY_IDLE and not d.should_advertise and d.clear_disconnect_grace

    # 5. USB unplug transitions
    d = evaluate_policy(PolicyInput(connected=True, now_ms=900_000, boot_ready_ms=1_000, last_activity_ms=900_000))
    assert d.mode == Mode.BATTERY_CONNECTED and not d.should_disconnect and d.remaining_ms == IDLE_TIMEOUT_MS
    d = evaluate_policy(PolicyInput(connected=False, now_ms=900_000, boot_ready_ms=1_000))
    assert d.mode == Mode.BATTERY_IDLE and not d.should_advertise
    d = evaluate_policy(PolicyInput(connected=False, now_ms=60_000, boot_ready_ms=1_000))
    assert d.mode == Mode.BOOT_WINDOW and d.should_advertise and d.use_battery_adv_interval

    # 6. Low-battery sleep pending highest priority
    d = evaluate_policy(PolicyInput(sleep_pending=True, usb_present=True, connected=True, now_ms=5_000, boot_ready_ms=1_000, disconnect_grace_until_ms=35_000))
    assert d.mode == Mode.SLEEP_FORCED and d.should_disconnect and not d.should_advertise and d.clear_disconnect_grace
    assert compute_disconnect_grace_until(5_000, False, True, False) == 0
    print("[PASS] Python keepalive state-machine tests")


def run_c_unit_tests() -> None:
    cc = shutil.which("gcc") or shutil.which("clang") or shutil.which("cc")
    if not cc:
        print("[SKIP] No host C compiler (gcc/clang/cc) in PATH; run tests/test_ble_keepalive.c on Linux/GCC for native C check")
        return

    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / ("test_ble_keepalive.exe" if sys.platform == "win32" else "test_ble_keepalive")
        cmd = [
            cc,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{POLICY_HEADER.parent}",
            str(C_TEST_SRC),
            "-o",
            str(exe),
        ]
        subprocess.run(cmd, check=True)
        subprocess.run([str(exe)], check=True)


def main() -> None:
    verify_header_constants()
    run_python_tests()
    run_c_unit_tests()


if __name__ == "__main__":
    main()

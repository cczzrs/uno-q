#!/usr/bin/env python3
"""Hold the UNO Q POWER key for 2 s to start or stop the desktop."""

from pathlib import Path
import select
import struct
import subprocess
import time

INPUT_EVENT = struct.Struct("@llHHi")  # Linux struct input_event on UNO Q
EV_KEY = 1
KEY_POWER = 116
HOLD_SECONDS = 2
DESKTOP = "/usr/local/sbin/uno-q-desktop"


def power_key_path():
    for name_path in Path("/sys/class/input").glob("event*/device/name"):
        if name_path.read_text().strip() == "pm8941_pwrkey":
            return Path("/dev/input") / name_path.parents[1].name
    raise FileNotFoundError("UNO Q POWER key input device not found")


def main():
    path = power_key_path()
    with path.open("rb", buffering=0) as key:
        print(f"Listening on {path}", flush=True)
        deadline = None  # set while the key is held and not yet acted on
        while True:
            timeout = None if deadline is None else max(0, deadline - time.monotonic())
            if not select.select([key], [], [], timeout)[0]:
                deadline = None
                result = subprocess.run([DESKTOP, "toggle"], check=False)
                print(f"Desktop toggled, exit {result.returncode}", flush=True)
                continue
            _, _, kind, code, value = INPUT_EVENT.unpack(key.read(INPUT_EVENT.size))
            if (kind, code) == (EV_KEY, KEY_POWER) and value in (0, 1):
                deadline = time.monotonic() + HOLD_SECONDS if value else None


if __name__ == "__main__":
    main()

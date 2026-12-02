#!/usr/bin/env python3
"""Forward the UNO Q Linux POWER key press to the SPI matrix sketch."""

from pathlib import Path
import socket
import struct
import sys

ROUTER_SOCKET = "/var/run/arduino-router.sock"
INPUT_EVENT = struct.Struct("@llHHi")  # Linux struct input_event on UNO Q
EV_KEY = 1
KEY_POWER = 116
# MessagePack RPC [0, 1, "spi_matrix_clear", []], and success [1, 1, nil, true].
METHOD = b"spi_matrix_clear"
CLEAR_REQUEST = bytes([0x94, 0, 1, 0xA0 | len(METHOD)]) + METHOD + b"\x90"
CLEAR_SUCCESS = b"\x94\x01\x01\xc0\xc3"


def power_key_path():
    for name_path in Path("/sys/class/input").glob("event*/device/name"):
        if name_path.read_text().strip() == "pm8941_pwrkey":
            return Path("/dev/input") / name_path.parents[1].name
    raise FileNotFoundError("UNO Q POWER key input device not found")


def clear_queue():
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as conn:
        conn.settimeout(1)
        conn.connect(ROUTER_SOCKET)
        conn.sendall(CLEAR_REQUEST)
        with conn.makefile("rb") as reply:
            if reply.read(len(CLEAR_SUCCESS)) != CLEAR_SUCCESS:
                raise RuntimeError("SPI matrix did not acknowledge queue clear")


def main():
    path = power_key_path()
    with path.open("rb", buffering=0) as key:
        print(f"Listening on {path}", flush=True)
        while event := key.read(INPUT_EVENT.size):
            _, _, kind, code, value = INPUT_EVENT.unpack(event)
            if (kind, code, value) == (EV_KEY, KEY_POWER, 1):
                try:
                    clear_queue()
                    print("Display queue cleared", flush=True)
                except (OSError, RuntimeError) as error:
                    print(f"Could not clear display queue: {error}", file=sys.stderr, flush=True)


if __name__ == "__main__":
    main()

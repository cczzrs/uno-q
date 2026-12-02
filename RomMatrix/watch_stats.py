#!/usr/bin/env python3
"""Display UNO Q RomMatrix receive statistics in the terminal."""

import argparse
import json
import socket
import subprocess
import sys
import time

import msgpack


ROUTER_SOCKET = "/var/run/arduino-router.sock"
REJECT_REASONS = {0: "无", 1: "长度不是 8n+1", 2: "超过 49 位", 3: "done 为 0",
                  4: "帧内有 0x00", 5: "字节超过 0x7f"}
SENDER_CAUSES = {0: "缓冲溢出", 1: "多根线同时为 1"}


def reports(connection):
    unpacker = msgpack.Unpacker(raw=False, max_buffer_size=65536)
    request_id = 0
    while True:
        request_id += 1
        connection.sendall(msgpack.packb([0, request_id, "spi_matrix_stats", []]))
        while True:
            try:
                reply = next(unpacker)
            except StopIteration:
                chunk = connection.recv(4096)
                if not chunk:
                    raise ConnectionError("Arduino Router connection closed")
                unpacker.feed(chunk)
                continue
            if isinstance(reply, list) and len(reply) == 4 and reply[:2] == [1, request_id]:
                if reply[2] is not None:
                    raise RuntimeError(f"spi_matrix_stats: {reply[2]}")
                yield json.loads(reply[3])
                break
        time.sleep(0.25)


def display(snapshots):
    previous = None
    previous_raw = None
    for data in snapshots:
        if data.get("protocol") != "rom-pssi":
            raise RuntimeError(f"板上运行的不是 RomMatrix（protocol={data.get('protocol')}）")
        uptime, frames = data["uptime_ms"], data["frames"]
        rate = ""
        if previous is not None and uptime > previous[0] and frames >= previous[1]:
            rate = f"  {(frames - previous[1]) * 1000 / (uptime - previous[0]):.1f} 帧/秒"
        previous = uptime, frames
        latest = bytes.fromhex(data["last_hex"]).decode("ascii", errors="backslashreplace")
        sender = "无"
        if data["sender_errors"]:
            sender = f"{data['sender_errors']} 次（{SENDER_CAUSES.get(data['sender_cause'], data['sender_cause'])}）"
        reject = ""
        if data["rejected"]:
            reject = (f"  最近坏帧 {data['reject_bits']} 位 {data['reject_data']}"
                      f"（{REJECT_REASONS.get(data['reject_reason'], data['reject_reason'])}）")
        print(
            f"有效帧 {frames}{rate}  字节 {data['bytes']}  0x00 帧 {data['nul_frames']}  "
            f"最近帧 {latest!r}（{data['last_hex']}）  "
            f"坏帧 {data['rejected']}：长度 {data['unaligned']} 过长 {data['too_long']} "
            f"done {data['no_done']} 0x00 {data['zero_byte']} 非 ASCII {data['not_ascii']}  "
            f"帧间隔错误 {data['bad_gap']}  发送端报错帧 {sender}{reject}  "
            f"采样 {data['samples']}  跳过采样 {data['skipped_samples']}  "
            f"溢出 {data['overruns']}  DMA 错误 {data['dma_errors']}  重启 {data['capture_restarts']}  "
            f"同步 {data['synchronized']}  待滚动 {data['display_queued']}  "
            f"显示丢字 {data['display_dropped']}  滚动 {data['scroll_ms']} ms/列",
            flush=True,
        )
        raw = data.get("raw_sdo"), data.get("raw_frame")
        if raw[0] and raw != previous_raw:
            previous_raw = raw
            print(f"  最近帧前后原始样本（先到在左）\n  sdo   {raw[0]}\n  frame {raw[1]}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--adb", default="adb", help="ADB executable")
    parser.add_argument("--server-port", type=int, help="ADB server port")
    parser.add_argument("--serial", help="UNO Q ADB device serial")
    args = parser.parse_args()

    adb = [args.adb]
    if args.server_port is not None:
        adb.extend(("-P", str(args.server_port)))
    if args.serial is not None:
        adb.extend(("-s", args.serial))

    port = None
    try:
        port = int(subprocess.check_output(
            adb + ["forward", "tcp:0", f"localfilesystem:{ROUTER_SOCKET}"],
            text=True,
        ).strip())
        with socket.create_connection(("127.0.0.1", port), timeout=3) as connection:
            display(reports(connection))
    except KeyboardInterrupt:
        return 0
    except (OSError, subprocess.CalledProcessError, RuntimeError, ValueError, KeyError, TypeError) as exc:
        print(f"RomMatrix: {exc}", file=sys.stderr)
        return 1
    finally:
        if port is not None:
            subprocess.run(
                adb + ["forward", "--remove", f"tcp:{port}"], check=False,
                stderr=subprocess.DEVNULL,
            )
    return 0


if __name__ == "__main__":
    sys.exit(main())

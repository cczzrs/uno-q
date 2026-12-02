#!/usr/bin/env python3
"""Display UNO Q PSSI receive statistics in the terminal."""

import argparse
import json
import socket
import subprocess
import sys
import time

import msgpack


ROUTER_SOCKET = "/var/run/arduino-router.sock"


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
    for data in snapshots:
        uptime = data["uptime_ms"]
        frames = data["frames"]
        latest = bytes.fromhex(data["last_hex"]).decode("ascii", errors="backslashreplace")
        rate = ""
        if previous is not None:
            previous_uptime, previous_frames = previous
            if uptime > previous_uptime and frames >= previous_frames:
                elapsed = (uptime - previous_uptime) / 1000
                rate = f"  {((frames - previous_frames) / elapsed):.1f} 帧/秒"
        previous = uptime, frames
        print(
            f"有效帧 {frames}  ASCII 字节 {data['bytes']}{rate}  "
            f"采样 {data['samples']}  FRAME 高电平组 {data['active_groups']}  "
            f"跳过采样 {data['skipped_samples']}  溢出 {data['overruns']}  "
            f"DMA 错误 {data['dma_errors']}  重启 {data['capture_restarts']}  "
            f"长度错误 {data['bad_length']}  "
            f"过短 {data.get('short_frames', 0)}  过长 {data.get('long_frames', 0)}  "
            f"位数不符 {data.get('unaligned_frames', 0)}  ASCII 错误 {data.get('bad_ascii', 0)}  "
            f"done 错误 {data['bad_done']}  ASCII 最高位恢复 {data.get('ascii_msb_recovered', 0)}  "
            f"帧间隔错误 {data['bad_gap']}  矩阵绘制 {data['matrix_updates']}  "
            f"待滚动 {data['display_queued']}  滚动 {data['scroll_ms']} ms/列  "
            f"显示丢字 {data['display_dropped']}  清空 {data['display_clears']} 次  "
            f"最近帧 {latest!r}  原始字节 {data.get('last_raw_hex', '')}",
            flush=True,
        )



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
        print(f"SPI Matrix: {exc}", file=sys.stderr)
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

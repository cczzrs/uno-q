#!/usr/bin/env python3
"""Display UNO Q SPI receive statistics in the terminal."""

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
        raw_tail = data.get("raw_tail_hex", "")
        raw_tail = " ".join(raw_tail[index:index + 2] for index in range(0, len(raw_tail), 2))
        candidates = bin(data.get("alignment_candidates", 0)).count("1")
        rate = ""
        if previous is not None:
            previous_uptime, previous_frames = previous
            if uptime > previous_uptime and frames >= previous_frames:
                elapsed = (uptime - previous_uptime) / 1000
                rate = f"  {((frames - previous_frames) / elapsed):.1f} 帧/秒"
        previous = uptime, frames
        print(
            f"有效帧 {frames}  有效字节 {data['bytes']}  SPI接收字节 {data.get('rx_bytes', 0)}{rate}  "
            f"长度错误 {data['bad_length']}  done 错误 {data['bad_done']}  "
            f"SPI溢出 {data['overruns']}  DMA错误 {data.get('dma_errors', 0)}  "
            f"时钟数据 {data.get('data_lane_bytes', 0)}/{data.get('frame_lane_bytes', 0)}  "
            f"FRAME 高电平组 {data.get('frame_high_groups', 0)}  "
            f"跳过采样组 {data.get('skipped_groups', 0)}  "
            f"对齐候选 {candidates}  对齐等待 {data.get('alignment_waits', 0)}  "
            f"帧间隔错误 {data.get('bad_gap', 0)}  采集故障 {data.get('capture_fault', 0)}  "
            f"采集重启 {data.get('capture_restarts', 0)}  "
            f"最近故障 {data.get('last_capture_fault', 0)}  "
            f"同步 {data.get('synchronized', 0)}  矩阵绘制 {data.get('matrix_updates', 0)}  "
            f"待滚动 {data.get('display_queued', 0)}  "
            f"滚动 {data.get('scroll_ms', 0)} ms/列  "
            f"显示丢字 {data.get('display_dropped', 0)}  "
            f"清空 {data.get('display_clears', 0)} 次  最近帧 {latest!r}  "
            f"原始尾部[{raw_tail}]",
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

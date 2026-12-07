#!/usr/bin/env python3
"""Display UNO Q SpiText receive statistics in the terminal."""

import argparse
import json
import socket
import subprocess
import sys
import time

import msgpack


ROUTER_SOCKET = "/var/run/arduino-router.sock"
SENDER_CAUSES = {0x80: "溢出", 0x81: "多根线"}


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
        time.sleep(0.5)


def alignment(data):
    if data["clear_waiting"]:
        return "清零中"
    if data["misaligned"]:
        return f"已错位（坏字节 {data['bad_bytes']:x}），可自动对齐，或清零后重新下载 FPGA"
    return "正常"


def sender_errors(data):
    if not data["sender_errors"]:
        return "无"
    cause = SENDER_CAUSES.get(data["sender_cause"], hex(data["sender_cause"]))
    return f"{data['sender_errors']} 次（{cause}）"


def tail_text(data):
    return bytes.fromhex(data["tail_hex"]).decode("ascii", errors="backslashreplace")


def display(snapshots):
    previous = None
    for data in snapshots:
        if data.get("protocol") != "spi-text":
            raise RuntimeError(f"板上运行的不是 SpiText（protocol={data.get('protocol')}）")
        uptime, received = data["uptime_ms"], data["rx_bytes"]
        rate = ""
        if previous is not None and uptime > previous[0] and received >= previous[1]:
            rate = f"  {(received - previous[1]) / (uptime - previous[0]) / 1000:.3f} MB/s"
        previous = uptime, received
        tail = tail_text(data)
        state = alignment(data)
        sender = sender_errors(data)
        print(
            f"字节 {received}{rate}  对齐 {state}  位移 {data.get('bit_shift', 0)}  "
            f"错位后丢弃 {data['skipped']}  "
            f"发送端报错 {sender}  溢出 {data['overruns']}  DMA 错误 {data['dma_errors']}  "
            f"缓冲覆盖 {data['ring_overflows']} 次丢 {data['ring_lost']}  "
            f"周期比对 {data['period_checked']} 不一致 {data['period_mismatch']}  "
            f"处理 {data['consume_cycles'] / max(1, data['dma_bytes']):.1f} 周期/字节  "
            f"查看间隔 {data['poll_gaps']}  停钟对齐丢字 {data.get('partial_lost', 0)}  "
            f"待滚动 {data['display_queued']}  显示丢字 {data['display_dropped']}  "
            f"滚动 {data['scroll_ms']} ms/列  最近 {tail!r}",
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
        print(f"SpiText: {exc}", file=sys.stderr)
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

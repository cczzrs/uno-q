#!/usr/bin/env python3
"""SpiText receive statistics on the UNO Q touch screen."""

from collections import deque
import socket
import threading
import time

import gi
import msgpack

gi.require_version("Gtk", "3.0")
from gi.repository import GLib, Gtk, Pango  # noqa: E402

from power_button import ROUTER_SOCKET, clear_queue  # noqa: E402
from watch_stats import alignment, reports, sender_errors  # noqa: E402

HISTORY = 120  # rate samples kept for the graph, one per 0.5 s report
RATE_WINDOWS_MS = (1000, 5000, 15000, 60000)
RATE_MIN_BYTES = 16  # a window needs this many bytes before its rate is shown
RECENT_MAX = 256  # spi_text_recent returns at most this many bytes
CSS = b"""
* { font-size: 20px; }
.banner { padding: 8px 8px 8px 12px; }
.banner label { color: white; font-size: 26px; font-weight: bold; }
.ok { background: #2e7d32; }
.wait { background: #ef6c00; }
.bad { background: #c62828; }
.offline { background: #616161; }
.tile { background: alpha(currentColor, 0.06); border-radius: 8px; padding: 8px 12px; }
.name { font-size: 16px; opacity: 0.7; }
.value { font-size: 26px; font-weight: bold; }
.tail { font-family: monospace; font-size: 24px; padding: 8px 12px; }
button { padding: 8px 24px; font-size: 22px; }
.urgent { background: #c62828; color: white; }
"""
TILES = (
    ("rate", "速率"),
    ("bytes", "字节"),
    ("skipped", "错位后丢弃 / 停钟对齐丢字"),
    ("sender", "发送端报错"),
    ("overruns", "溢出 / DMA 错误"),
    ("ring", "缓冲覆盖"),
    ("period", "周期比对 / 不一致"),
    ("cycles", "处理（周期/字节）"),
    ("gaps", "查看间隔"),
    ("queued", "待滚动 / 显示丢字"),
    ("scroll", "滚动（ms/列）"),
    ("uptime", "STM32 运行"),
)


def call(method, *params):
    """Send an RPC to the sketch and return its result."""
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as conn:
        conn.settimeout(1)
        conn.connect(ROUTER_SOCKET)
        conn.sendall(msgpack.packb([0, 1, method, list(params)]))
        unpacker = msgpack.Unpacker(raw=False)
        while True:
            chunk = conn.recv(4096)
            if not chunk:
                raise ConnectionError("Arduino Router connection closed")
            unpacker.feed(chunk)
            for reply in unpacker:
                if reply[2] is not None:
                    raise RuntimeError(f"{method}: {reply[2]}")
                return reply[3]


def align_text(data, waiting_for):
    """Auto-align result, or None while a request is pending."""
    if data.get("align_waiting") or (waiting_for is not None and data.get("auto_aligns", 0) <= waiting_for):
        return None
    return {1: "（自动对齐）", 2: "    自动对齐失败：没有候选"}.get(data.get("align_result", 0), "")


def rate_text(bytes_per_second):
    """Rate in the largest unit that keeps it at 1 or more, down to bit/min."""
    bits = bytes_per_second * 8
    if bytes_per_second >= 1e6:
        return f"{bytes_per_second / 1e6:.3f} MB/s"
    if bytes_per_second >= 1e3:
        return f"{bytes_per_second / 1e3:.1f} kB/s"
    if bytes_per_second >= 1:
        return f"{bytes_per_second:.1f} B/s"
    if bits >= 1:
        return f"{bits:.1f} bit/s"
    return f"{bits * 60:.1f} bit/min"


def label(text, *classes):
    widget = Gtk.Label(label=text, xalign=0)
    for name in classes:
        widget.get_style_context().add_class(name)
    return widget


class Window(Gtk.Window):
    def __init__(self):
        super().__init__(title="SpiText")
        self.rates = deque(maxlen=HISTORY)
        self.counts = deque(maxlen=HISTORY + 1)  # (uptime_ms, rx_bytes), last 60 s
        self.align_count = 0
        self.align_error = ""
        self.align_from = None  # auto_aligns count when 自动对齐 was pressed

        self.banner_text = label("连接中…")
        self.banner_text.set_ellipsize(Pango.EllipsizeMode.END)
        self.banner = Gtk.Box(spacing=12)
        self.banner.get_style_context().add_class("banner")
        self.banner.get_style_context().add_class("offline")
        self.banner.pack_start(self.banner_text, True, True, 0)
        self.values = {}
        grid = Gtk.Grid(column_spacing=10, row_spacing=10, column_homogeneous=True)
        for index, (key, name) in enumerate(TILES):
            tile = Gtk.Box(orientation=Gtk.Orientation.VERTICAL)
            tile.get_style_context().add_class("tile")
            tile.add(label(name, "name"))
            self.values[key] = label("—", "value")
            # Counters grow past what a quarter of the screen fits; wrap them
            # instead of widening the window beyond the screen.
            self.values[key].set_line_wrap(True)
            self.values[key].set_line_wrap_mode(Pango.WrapMode.WORD_CHAR)
            tile.add(self.values[key])
            grid.attach(tile, index % 4, index // 4, 1, 1)

        self.graph = Gtk.DrawingArea()
        self.graph.set_vexpand(True)
        self.graph.connect("draw", self.draw_graph)
        # One fixed line of the latest bytes, as many as fit; control
        # characters show as one "·" so every byte takes one cell.
        self.tail = label(" ", "tail", "tile")
        self.tail.set_ellipsize(Pango.EllipsizeMode.START)  # never widens the window
        self.tail_capacity = 32
        self.tail.connect("size-allocate", self.measure_tail)
        self.graph_title = label("速率（最近 60 s）", "name")

        self.align = Gtk.Button(label="自动对齐")
        self.align.connect("clicked", self.auto_align)
        clear = Gtk.Button(label="清零")
        clear.connect("clicked", self.confirm_clear)
        close = Gtk.Button(label="退出")
        close.connect("clicked", lambda _: self.close())
        for button in (close, clear, self.align):
            self.banner.pack_end(button, False, False, 0)

        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=10, margin=12)
        box.add(self.banner)
        box.add(grid)
        box.add(self.graph_title)
        box.pack_start(self.graph, True, True, 0)
        box.add(self.tail)
        self.add(box)

        threading.Thread(target=self.poll, daemon=True).start()
        threading.Thread(target=self.poll_recent, daemon=True).start()

    def measure_tail(self, widget, allocation):
        layout = widget.create_pango_layout("0" * 10)
        cell = layout.get_pixel_size()[0] / 10
        padding = widget.get_style_context().get_padding(widget.get_state_flags())
        self.tail_capacity = max(1, int((allocation.width - padding.left - padding.right) // cell))

    def poll_recent(self):
        """Fetch the latest bytes once a second, as many as the text line holds."""
        while True:
            try:
                recent = bytes.fromhex(call("spi_text_recent", min(self.tail_capacity, RECENT_MAX)))
                text = "".join(chr(b) if 0x20 <= b < 0x7f else "·" for b in recent)
                GLib.idle_add(self.tail.set_text, text[-self.tail_capacity:] or " ")
            except (OSError, RuntimeError, ValueError, TypeError):
                pass  # the statistics banner already reports connection problems
            time.sleep(1)

    def poll(self):
        """Ask the sketch for statistics every 0.5 s; reconnect after failures."""
        while True:
            try:
                with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as connection:
                    connection.settimeout(3)
                    connection.connect(ROUTER_SOCKET)
                    for data in reports(connection):
                        GLib.idle_add(self.show, data)
            except (OSError, RuntimeError, ValueError) as error:
                GLib.idle_add(self.offline, str(error))
            time.sleep(2)

    def offline(self, reason):
        self.set_banner(f"未连接：{reason}", "offline")
        self.counts.clear()

    def set_banner(self, text, state):
        context = self.banner.get_style_context()
        for name in ("ok", "wait", "bad", "offline"):
            context.remove_class(name)
        context.add_class(state)
        self.banner_text.set_text(text)

    def show(self, data):
        if data.get("protocol") != "spi-text":
            self.offline(f"板上运行的不是 SpiText（protocol={data.get('protocol')}）")
            return
        uptime, received = data["uptime_ms"], data["rx_bytes"]
        if self.counts and (uptime <= self.counts[-1][0] or received < self.counts[-1][1]):
            self.counts.clear()  # cleared (POWER or 清零) or the STM32 restarted
            self.rates.clear()
        self.counts.append((uptime, received))
        rate = self.rate()
        if len(self.counts) >= 2:  # graph: rate between consecutive reports
            (t0, b0), (t1, b1) = self.counts[-2], self.counts[-1]
            self.rates.append((b1 - b0) * 1000 / (t1 - t0))

        self.align_count = data.get("auto_aligns", 0)
        state = "wait" if data["clear_waiting"] else "bad" if data["misaligned"] else "ok"
        result = align_text(data, self.align_from)
        if result is None:
            result = "    对齐中…"
        else:
            self.align_from = None
        self.set_banner(f"对齐：{alignment(data)}    位移 {data.get('bit_shift', 0)}"
                        f"{result}{self.align_error}", state)
        context = self.align.get_style_context()
        (context.add_class if data["misaligned"] else context.remove_class)("urgent")
        values = {
            "rate": "—" if rate is None else rate_text(rate),
            "bytes": f"{received:,}",
            "skipped": f"{data['skipped']:,} / {data.get('partial_lost', 0)}",
            "sender": sender_errors(data),
            "overruns": f"{data['overruns']} / {data['dma_errors']}",
            "ring": f"{data['ring_overflows']} 次 丢 {data['ring_lost']:,}",
            "period": f"{data['period_checked']:,} / {data['period_mismatch']:,}",
            "cycles": f"{data['consume_cycles'] / max(1, data['dma_bytes']):.1f}",
            "gaps": str(data["poll_gaps"]),
            "queued": f"{data['display_queued']} / {data['display_dropped']:,}",
            "scroll": str(data["scroll_ms"]),
            "uptime": "{}:{:02}:{:02}".format(uptime // 3600000, uptime // 60000 % 60, uptime // 1000 % 60),
        }
        for key, text in values.items():
            self.values[key].set_text(text)
        self.graph_title.set_text(f"速率（最近 60 s，峰值 {rate_text(max(self.rates, default=0))}）")
        self.graph.queue_draw()

    def rate(self):
        """Bytes per second over the shortest window that holds enough bytes.

        Reports come every 0.5 s, so at a few bytes per second one report
        holds 0 or 1 byte; longer windows resolve rates down to bit/min.
        """
        if len(self.counts) < 2:
            return None
        now, latest = self.counts[-1]
        for window in RATE_WINDOWS_MS:
            older = [c for c in self.counts if now - c[0] >= window]
            start = older[-1] if older else self.counts[0]
            if now > start[0] and (latest - start[1] >= RATE_MIN_BYTES or not older):
                return (latest - start[1]) * 1000 / (now - start[0])
        return (latest - start[1]) * 1000 / (now - start[0])

    def draw_graph(self, widget, cr):
        width, height = widget.get_allocated_width(), widget.get_allocated_height()
        cr.set_source_rgba(0.5, 0.5, 0.5, 0.1)
        cr.rectangle(0, 0, width, height)
        cr.fill()
        top = max(self.rates, default=0)
        if top <= 0:
            return
        step = width / (HISTORY - 1)
        x0 = width - step * (len(self.rates) - 1)
        cr.set_source_rgb(0.2, 0.5, 0.9)
        cr.set_line_width(3)
        for i, rate in enumerate(self.rates):
            cr.line_to(x0 + i * step, height - 4 - (height - 28) * rate / top)
        cr.stroke()

    def auto_align(self, _button):
        try:
            call("spi_text_align")
        except (OSError, RuntimeError, ValueError) as error:
            self.align_error = f"    自动对齐失败：{error}"
            return
        self.align_error = ""
        self.align_from = self.align_count

    def confirm_clear(self, _button):
        dialog = Gtk.MessageDialog(
            transient_for=self, modal=True, message_type=Gtk.MessageType.QUESTION,
            buttons=Gtk.ButtonsType.OK_CANCEL, text="清零？",
            secondary_text="丢掉还没处理的数据，清空矩阵、待滚动队列和所有统计，然后接着接收。"
                           "不重启 SPI2，当前位移保留。和短按 POWER 相同。",
        )
        answer = dialog.run()
        dialog.destroy()
        if answer != Gtk.ResponseType.OK:
            return
        try:
            clear_queue()
            self.rates.clear()
            self.counts.clear()
            self.align_from = None
        except (OSError, RuntimeError) as error:
            self.set_banner(f"清零失败：{error}", "bad")


def main():
    provider = Gtk.CssProvider()
    provider.load_from_data(CSS)
    Gtk.StyleContext.add_provider_for_screen(
        Gtk.Window().get_screen(), provider, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION)
    window = Window()
    window.connect("destroy", Gtk.main_quit)
    window.show_all()
    window.fullscreen()
    Gtk.main()


if __name__ == "__main__":
    main()

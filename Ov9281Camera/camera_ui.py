#!/usr/bin/env python3
"""OV9281 live picture, settings and frame data on the UNO Q touch screen."""

from collections import Counter
import os
import struct
import subprocess
import threading
import time
import zlib

import cairo
import gi

gi.require_version("Gtk", "3.0")
from gi.repository import GLib, Gtk, Pango  # noqa: E402

from camera import (EXPOSURE, FORMATS, GAIN, HFLIP, SIZES, VBLANK, VFLIP,  # noqa: E402
                    Camera, to_16bit, top_bits)

PICTURES = os.path.expanduser("~/Pictures")
START = (1280, 800, 8)
START_FPS = 30
START_EXPOSURE_MS = 10
GAIN_UNIT = 16  # register value of gain 1x
SAMPLE_STEP = 61  # statistics use every 61st pixel; prime, so it hits all columns
CSS = b"""
* { font-size: 18px; }
.banner { padding: 6px 12px; color: white; font-weight: bold; }
.ok { background: #2e7d32; }
.bad { background: #c62828; }
.name { font-size: 16px; opacity: 0.7; }
.data { font-family: monospace; font-size: 17px; }
button { padding: 8px 10px; }
scale { padding: 10px 14px; }
scale slider { min-width: 30px; min-height: 30px; }
"""


def write_png(path, width, height, bits, rows):
    """Greyscale PNG; rows holds 8-bit or big-endian 16-bit samples."""
    stride = width * bits // 8
    raw = b"".join(b"\0" + rows[y * stride:(y + 1) * stride] for y in range(height))

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

    with open(path, "wb") as file:
        file.write(b"\x89PNG\r\n\x1a\n"
                   + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, bits, 0, 0, 0, 0))
                   + chunk(b"IDAT", zlib.compress(raw, 1)) + chunk(b"IEND", b""))


def label(text, *classes):
    widget = Gtk.Label(label=text, xalign=0)
    for name in classes:
        widget.get_style_context().add_class(name)
    return widget


class Window(Gtk.Window):
    def __init__(self):
        super().__init__(title="OV9281")
        self.camera = Camera()
        self.surface = None
        self.frame = None  # (width, height, bits, raw bytes, top 8 bits)
        self.sequence = 0
        self.point = None  # picture pixel picked by touch
        self.histogram = [0] * 64
        self.shown = 0
        self.shown_since = time.monotonic()
        self.updating = False
        self.note = ""

        self.banner = label("启动中…", "banner", "ok")
        self.banner.set_ellipsize(Pango.EllipsizeMode.END)
        self.picture = Gtk.DrawingArea()
        self.picture.connect("draw", self.draw_picture)
        self.picture.add_events(1 << 8)  # GDK_BUTTON_PRESS_MASK
        self.picture.connect("button-press-event", self.pick)
        self.data = label(" ", "data")
        self.graph = Gtk.DrawingArea()
        self.graph.set_size_request(-1, 90)
        self.graph.connect("draw", self.draw_histogram)
        left = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8)
        left.add(self.banner)
        left.pack_start(self.picture, True, True, 0)
        left.add(self.data)
        left.add(self.graph)

        panel = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=6)
        panel.set_size_request(320, -1)
        self.size = self.choice(panel, "分辨率", [(f"{w}×{h}", (w, h)) for w, h in SIZES], START[:2])
        self.bits = self.choice(panel, "位深", [(f"{b} 位", b) for b in FORMATS], START[2])
        self.fps_name, self.fps = self.slider(panel, self.set_fps)
        self.exposure_name, self.exposure = self.slider(panel, self.set_exposure)
        self.gain_name, self.gain = self.slider(panel, self.set_gain)
        flips = Gtk.Box(spacing=6, homogeneous=True)
        self.flips = {}
        for text, control in (("左右翻转", HFLIP), ("上下翻转", VFLIP)):
            button = Gtk.ToggleButton(label=text)
            button.connect("toggled", self.set_flip, control)
            flips.add(button)
            self.flips[control] = button
        panel.add(flips)
        actions = Gtk.Box(spacing=6, homogeneous=True)
        self.pause = Gtk.ToggleButton(label="暂停")
        save = Gtk.Button(label="保存")
        save.connect("clicked", self.save)
        close = Gtk.Button(label="退出")
        close.connect("clicked", lambda _: self.close())
        for button in (self.pause, save, close):
            actions.add(button)
        panel.pack_end(actions, False, False, 0)

        box = Gtk.Box(spacing=10, margin=10)
        box.pack_start(left, True, True, 0)
        box.pack_start(panel, False, False, 0)
        self.add(box)

        self.connect("destroy", self.quit)
        self.restart(START_FPS, START_EXPOSURE_MS / 1000)
        GLib.timeout_add(15, self.refresh)
        GLib.timeout_add(250, self.statistics)

    # Widgets

    def choice(self, panel, name, options, active):
        """Row of radio buttons; returns a dict value -> button."""
        panel.add(label(name, "name"))
        row = Gtk.Box(homogeneous=True)
        row.get_style_context().add_class("linked")
        buttons, group = {}, None
        for text, value in options:
            button = Gtk.RadioButton.new_with_label_from_widget(group, text)
            button.set_mode(False)
            group = group or button
            buttons[value] = button
            row.add(button)
        buttons[active].set_active(True)
        for button in buttons.values():
            button.connect("toggled", self.mode_changed)
        panel.add(row)
        return buttons

    def slider(self, panel, handler):
        """Slider with − and + for single steps; returns its label and scale."""
        name = label(" ", "name")
        scale = Gtk.Scale.new_with_range(Gtk.Orientation.HORIZONTAL, 0, 1, 1)
        scale.set_draw_value(False)
        scale.connect("value-changed", lambda s: self.updating or handler(round(s.get_value())))
        row = Gtk.Box()
        for text, step in (("−", -1), ("＋", 1)):
            button = Gtk.Button(label=text)
            button.connect("clicked", lambda _, s=step: scale.set_value(scale.get_value() + s))
            (row.pack_start if step < 0 else row.pack_end)(button, False, False, 0)
        row.pack_start(scale, True, True, 0)
        panel.add(name)
        panel.add(row)
        return name, scale

    def show_settings(self):
        """Read limits and values back from the sensor into the sliders."""
        camera = self.camera
        self.updating = True
        slowest, fastest = (camera.fps(v) for v in reversed(camera.limits(VBLANK)))
        self.fps.set_range(int(slowest) + 1, int(fastest) + 1)  # the top step means "fastest"
        self.fps.set_value(round(camera.fps()))
        self.fps_name.set_text(f"帧率  {camera.fps():.1f} fps（最高 {fastest:.1f}）")
        low, high = camera.limits(EXPOSURE)
        lines, line_ms = camera.get(EXPOSURE), camera.line_seconds() * 1000
        self.exposure.set_range(low, high)
        self.exposure.set_value(lines)
        self.exposure_name.set_text(f"曝光  {lines * line_ms:.3f} ms（最长 {high * line_ms:.1f}）")
        self.gain.set_range(*camera.limits(GAIN))
        self.gain.set_value(camera.get(GAIN))
        self.gain_name.set_text(f"模拟增益  {camera.get(GAIN) / GAIN_UNIT:.2f}×")
        for control, button in self.flips.items():
            button.set_active(bool(camera.get(control)))
        self.updating = False

    # Settings

    def change(self, action):
        try:
            action()
            self.show_settings()
        except OSError as error:
            self.note = f"设置失败：{error}"

    def set_fps(self, fps):
        seconds = self.camera.get(EXPOSURE) * self.camera.line_seconds()
        self.change(lambda: (self.camera.set_fps(fps), self.set_seconds(seconds)))

    def set_seconds(self, seconds):
        self.camera.set(EXPOSURE, round(seconds / self.camera.line_seconds()))

    def set_exposure(self, lines):
        self.change(lambda: self.camera.set(EXPOSURE, lines))

    def set_gain(self, value):
        self.change(lambda: self.camera.set(GAIN, value))

    def set_flip(self, button, control):
        if not self.updating:
            self.change(lambda: self.camera.set(control, int(button.get_active())))

    def mode_changed(self, button):
        if button.get_active():  # the button being left also emits "toggled"
            camera = self.camera
            self.restart(camera.fps(), camera.get(EXPOSURE) * camera.line_seconds())

    def restart(self, fps, exposure_seconds):
        """Start streaming with the selected mode, keeping rate and exposure time."""
        size = next(value for value, button in self.size.items() if button.get_active())
        bits = next(value for value, button in self.bits.items() if button.get_active())
        self.point = None
        try:
            self.camera.stop()
            self.camera.start(*size, bits)
            self.camera.set_fps(fps)
            self.set_seconds(exposure_seconds)
            self.show_settings()
        except subprocess.CalledProcessError as error:
            self.camera.error = f"media-ctl：{error.stderr.strip()}"
        except (OSError, RuntimeError) as error:
            self.camera.error = str(error)

    # Picture and data

    def refresh(self):
        if not self.pause.get_active():
            taken = self.camera.take()
            if taken:
                camera = self.camera
                self.sequence, raw = taken
                grey = top_bits(raw, camera.bits)
                self.frame = camera.width, camera.height, camera.bits, raw, grey
                # An A8 surface used as a mask over black shows the grey picture.
                self.surface = cairo.ImageSurface.create_for_data(
                    grey, cairo.FORMAT_A8, camera.width, camera.height, camera.width)
                self.shown += 1
                self.picture.queue_draw()
        return True

    def placement(self):
        """Scale and offset that fit the picture into its area."""
        area = self.picture.get_allocation()
        width, height = self.frame[:2]
        scale = min(area.width / width, area.height / height)
        return scale, (area.width - width * scale) / 2, (area.height - height * scale) / 2

    def draw_picture(self, _widget, cr):
        cr.set_source_rgb(0, 0, 0)
        cr.paint()
        if self.surface is None:
            return
        scale, x, y = self.placement()
        cr.translate(x, y)
        cr.scale(scale, scale)
        cr.rectangle(0, 0, *self.frame[:2])
        cr.clip()
        cr.set_source_rgb(1, 1, 1)
        pattern = cairo.SurfacePattern(self.surface)
        pattern.set_filter(cairo.FILTER_FAST)
        cr.mask(pattern)
        if self.point:
            cr.set_source_rgb(1, 0.3, 0)
            cr.set_line_width(2 / scale)
            for dx, dy in ((1, 0), (0, 1)):
                cr.move_to(self.point[0] + 0.5 - 15 * dx, self.point[1] + 0.5 - 15 * dy)
                cr.rel_line_to(30 * dx, 30 * dy)
            cr.stroke()

    def pick(self, _widget, event):
        if self.frame:
            scale, x, y = self.placement()
            column, row = int((event.x - x) // scale), int((event.y - y) // scale)
            inside = 0 <= column < self.frame[0] and 0 <= row < self.frame[1]
            self.point = (column, row) if inside else None
            self.picture.queue_draw()

    def pixel(self):
        """Full-depth value of the picked pixel."""
        width, _, bits, raw, _ = self.frame
        index = self.point[1] * width + self.point[0]
        if bits == 8:
            return raw[index]
        group, position = divmod(index, 4)
        return raw[group * 5 + position] << 2 | raw[group * 5 + 4] >> position * 2 & 3

    def statistics(self):
        now = time.monotonic()
        displayed = self.shown / (now - self.shown_since)
        self.shown, self.shown_since = 0, now
        camera = self.camera
        context = self.banner.get_style_context()
        if camera.error:
            context.remove_class("ok")
            context.add_class("bad")
            self.banner.set_text(f"错误：{camera.error}")
            return True
        context.remove_class("bad")
        context.add_class("ok")
        self.banner.set_text(f"采集 {camera.rate:.1f} fps    显示 {displayed:.0f} fps    "
                             f"帧数 {camera.frames}    丢帧 {camera.lost}")
        if self.frame:
            sample = self.frame[4][::SAMPLE_STEP]
            counts = Counter(sample)
            self.histogram = [sum(counts[v] for v in range(i, i + 4)) for i in range(0, 256, 4)]
            text = (f"帧 #{self.sequence}  {len(self.frame[3]):,} 字节  8 位灰度：最小 {min(sample)}"
                    f"  平均 {sum(sample) / len(sample):.1f}  最大 {max(sample)}"
                    f"  过曝 {counts[255] * 100 / len(sample):.1f}%\n")
            if self.point:
                text += (f"像素 ({self.point[0]}, {self.point[1]}) = {self.pixel()}"
                         f" / {(1 << self.frame[2]) - 1}")
            else:
                text += "点画面查看像素值"
            self.data.set_text(f"{text}    {self.note}")
            self.graph.queue_draw()
        return True

    def draw_histogram(self, widget, cr):
        width, height = widget.get_allocated_width(), widget.get_allocated_height()
        cr.set_source_rgba(0.5, 0.5, 0.5, 0.1)
        cr.paint()
        top = max(self.histogram) or 1
        cr.set_source_rgb(0.2, 0.5, 0.9)
        step = width / len(self.histogram)
        for i, count in enumerate(self.histogram):
            bar = height * count / top
            cr.rectangle(i * step, height - bar, step - 1, bar)
        cr.fill()

    def save(self, _button):
        if self.frame is None:
            return
        width, height, bits, raw, _ = self.frame
        path = time.strftime(f"{PICTURES}/ov9281-%Y%m%d-%H%M%S-{self.sequence}.png")

        def work():
            try:
                os.makedirs(PICTURES, exist_ok=True)
                if bits == 8:
                    write_png(path, width, height, 8, raw)
                else:
                    write_png(path, width, height, 16, to_16bit(raw))
                self.note = f"已保存 {os.path.basename(path)}"
            except OSError as error:
                self.note = f"保存失败：{error}"

        threading.Thread(target=work).start()

    def quit(self, _widget):
        self.camera.stop()
        Gtk.main_quit()


def main():
    provider = Gtk.CssProvider()
    provider.load_from_data(CSS)
    Gtk.StyleContext.add_provider_for_screen(
        Gtk.Window().get_screen(), provider, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION)
    try:
        window = Window()
    except (OSError, RuntimeError, StopIteration) as error:
        dialog = Gtk.MessageDialog(message_type=Gtk.MessageType.ERROR, buttons=Gtk.ButtonsType.CLOSE,
                                   text="无法打开摄像头", secondary_text=str(error))
        dialog.run()
        return
    window.show_all()
    window.fullscreen()
    Gtk.main()


if __name__ == "__main__":
    main()

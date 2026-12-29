"""OV9281 capture on the UNO Q through the Qualcomm CAMSS V4L2 nodes."""

import ctypes
import fcntl
import glob
import mmap
import os
import select
import struct
import subprocess
import threading
import time

VIDIOC_S_FMT = 0xC0D05605
VIDIOC_REQBUFS = 0xC0145608
VIDIOC_QUERYBUF = 0xC0585609
VIDIOC_QBUF = 0xC058560F
VIDIOC_DQBUF = 0xC0585611
VIDIOC_STREAMON = 0x40045612
VIDIOC_STREAMOFF = 0x40045613
VIDIOC_G_CTRL = 0xC008561B
VIDIOC_S_CTRL = 0xC008561C
VIDIOC_QUERYCTRL = 0xC0445624
CAPTURE_MPLANE = 9
MEMORY_MMAP = 1
BUF_FLAG_ERROR = 0x40

EXPOSURE = 0x00980911
HFLIP = 0x00980914
VFLIP = 0x00980915
VBLANK = 0x009E0901
HBLANK = 0x009E0902
GAIN = 0x009E0903

SIZES = ((1280, 800), (1280, 720), (640, 400))
FORMATS = {8: ("Y8_1X8", b"GREY"), 10: ("Y10_1X10", b"Y10P")}  # bits: (bus, memory)
# The driver reports 200 MHz for 8 bits; measured frame rates are 0.96 of what
# that gives in every setting, so the sensor really runs at 192 MHz.
PIXEL_RATE = {8: 192e6, 10: 160e6}
# Measured: 1280x720 and 640x400 turn black from the second frame on when
# vertical blanking is at the driver's minimum (41 and 22). 110 works in all modes.
MIN_VBLANK = 110
BUFFERS = 4
NAMES = "/sys/class/video4linux/*/name"
LOW_BITS = [bytes((b >> shift & 3) << 6 for b in range(256)) for shift in (0, 2, 4, 6)]


def read(path):
    with open(path) as file:
        return file.read().strip()


def find_node(match):
    """(entity name, /dev path) of the V4L2 node whose name satisfies match."""
    for path in glob.glob(NAMES):
        name = read(path)
        if match(name):
            return name, "/dev/" + path.split("/")[-2]
    raise RuntimeError("没有找到 OV9281，请检查驱动、设备树和排线")


def top_bits(frame, bits):
    """The 8 most significant bits of every pixel, one byte each."""
    if bits == 8:
        return bytearray(frame)
    # Y10P: 4 bytes with the high bits, then 1 byte with four 2-bit low parts.
    out = bytearray(len(frame) * 4 // 5)
    for i in range(4):
        out[i::4] = frame[i::5]
    return out


def to_16bit(frame):
    """Y10P frame as big-endian 16-bit samples, value in the top 10 bits."""
    out = bytearray(len(frame) * 8 // 5)
    low = frame[4::5]
    for i in range(4):
        out[i * 2::8] = frame[i::5]
        out[i * 2 + 1::8] = low.translate(LOW_BITS[i])
    return out


class Camera:
    def __init__(self):
        self.sensor_name, sensor = find_node(lambda name: name.startswith("ov9281 "))
        self.video = find_node(lambda name: name == "msm_vfe0_video0")[1]
        self.media = next("/dev/" + path.split("/")[-2]
                          for path in glob.glob("/sys/bus/media/devices/*/model")
                          if read(path) == "Qualcomm Camera Subsystem")
        self.sensor_fd = os.open(sensor, os.O_RDWR)
        self.thread = None

    # Sensor controls

    def limits(self, control):
        data = bytearray(struct.pack("II60x", control, 0))
        fcntl.ioctl(self.sensor_fd, VIDIOC_QUERYCTRL, data)
        low, high = struct.unpack_from("ii", data, 40)
        if control == VBLANK:
            low = max(low, MIN_VBLANK)
        elif control == EXPOSURE:
            # The driver's own rule; it keeps a stale limit when this is below
            # its default exposure of 642 lines (short frames at 640x400).
            high = self.height + self.get(VBLANK) - 25
        return low, high

    def get(self, control):
        data = bytearray(struct.pack("Ii", control, 0))
        fcntl.ioctl(self.sensor_fd, VIDIOC_G_CTRL, data)
        return struct.unpack("Ii", data)[1]

    def set(self, control, value):
        low, high = self.limits(control)
        fcntl.ioctl(self.sensor_fd, VIDIOC_S_CTRL,
                    bytearray(struct.pack("Ii", control, min(max(value, low), high))))

    def line_seconds(self):
        return (self.width + self.get(HBLANK)) / PIXEL_RATE[self.bits]

    def fps(self, vblank=None):
        """Frame rate the sensor produces with the given or current blanking."""
        lines = self.height + (self.get(VBLANK) if vblank is None else vblank)
        return 1 / (self.line_seconds() * lines)

    def set_fps(self, fps):
        self.set(VBLANK, round(1 / (fps * self.line_seconds())) - self.height)

    # Streaming

    def start(self, width, height, bits):
        self.width, self.height, self.bits = width, height, bits
        bus, pixels = FORMATS[bits]
        entities = (self.sensor_name, "msm_csiphy0", "msm_csid0", "msm_vfe0_rdi0")
        formats = ",".join(f'"{name}":0[fmt:{bus}/{width}x{height} field:none]' for name in entities)
        links = '"msm_csiphy0":1->"msm_csid0":0[1],"msm_csid0":1->"msm_vfe0_rdi0":0[1]'
        for option, value in (("-l", links), ("-V", formats)):
            subprocess.run(["media-ctl", "-d", self.media, option, value],
                           check=True, capture_output=True, text=True)
        self.set(HBLANK, 0)  # clamps to the shortest line

        self.frames = self.lost = 0
        self.rate = 0.0
        self.error = None
        self.latest = None  # (sequence, frame bytes)
        self.wanted = threading.Event()
        self.wanted.set()
        self.stopping = False
        self.video_fd = os.open(self.video, os.O_RDWR | os.O_NONBLOCK)
        self.maps = []
        try:
            fmt = bytearray(208)
            struct.pack_into("I4x5I", fmt, 0, CAPTURE_MPLANE, width, height,
                             int.from_bytes(pixels, "little"), 1, 0)
            fmt[8 + 180] = 1  # num_planes
            fcntl.ioctl(self.video_fd, VIDIOC_S_FMT, fmt)
            got = struct.unpack_from("3I", fmt, 8)
            size, stride = struct.unpack_from("2I", fmt, 28)
            self.frame_bytes = width * height * bits // 8
            if (got != (width, height, int.from_bytes(pixels, "little"))
                    or stride * height != self.frame_bytes or size < self.frame_bytes):
                raise RuntimeError(f"驱动不接受 {width}x{height} {bits} 位")
            request = bytearray(struct.pack("5I", BUFFERS, CAPTURE_MPLANE, MEMORY_MMAP, 0, 0))
            fcntl.ioctl(self.video_fd, VIDIOC_REQBUFS, request)
            for index in range(struct.unpack_from("I", request)[0]):
                _, plane = self.buffer_ioctl(VIDIOC_QUERYBUF, index)
                length, offset = struct.unpack_from("II", plane, 4)
                self.maps.append(mmap.mmap(self.video_fd, length, offset=offset))
                self.buffer_ioctl(VIDIOC_QBUF, index)
            fcntl.ioctl(self.video_fd, VIDIOC_STREAMON, struct.pack("i", CAPTURE_MPLANE))
        except BaseException:
            self.close_video()
            raise
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def buffer_ioctl(self, request, index=0):
        plane = ctypes.create_string_buffer(64)
        data = bytearray(88)
        struct.pack_into("2I", data, 0, index, CAPTURE_MPLANE)
        struct.pack_into("I", data, 60, MEMORY_MMAP)
        struct.pack_into("QI", data, 64, ctypes.addressof(plane), 1)
        fcntl.ioctl(self.video_fd, request, data)
        return data, plane

    def run(self):
        """Dequeue every frame; copy one only when the last was taken."""
        expected = None
        marks = []  # (time, frames) for the rate over the last second
        try:
            while not self.stopping:
                # The slowest setting is about 2 frames per second.
                if not select.select([self.video_fd], [], [], 0.2)[0]:
                    if marks and time.monotonic() - marks[-1][0] > 3:
                        raise RuntimeError("3 秒没有收到图像")
                    if not marks:
                        marks.append((time.monotonic(), 0))
                    continue
                data, _ = self.buffer_ioctl(VIDIOC_DQBUF)
                index, _, _, flags = struct.unpack_from("4I", data)
                sequence = struct.unpack_from("I", data, 56)[0]
                if expected is not None:
                    self.lost += (sequence - expected) & 0xFFFFFFFF
                expected = sequence + 1
                if flags & BUF_FLAG_ERROR:
                    self.lost += 1
                else:
                    self.frames += 1
                    if self.wanted.is_set():
                        self.latest = sequence, self.maps[index][:self.frame_bytes]
                        self.wanted.clear()
                self.buffer_ioctl(VIDIOC_QBUF, index)
                now = time.monotonic()
                marks.append((now, self.frames))
                while len(marks) > 2 and now - marks[1][0] >= 1:
                    marks.pop(0)
                if now > marks[0][0]:
                    self.rate = (self.frames - marks[0][1]) / (now - marks[0][0])
        except (OSError, RuntimeError) as error:
            self.error = str(error)

    def take(self):
        """The newest copied frame as (sequence, bytes), or None if there is none yet."""
        if self.wanted.is_set():
            return None
        frame = self.latest
        self.wanted.set()
        return frame

    def close_video(self):
        for buffer in self.maps:
            buffer.close()
        os.close(self.video_fd)

    def stop(self):
        if self.thread is None:
            return
        self.stopping = True
        self.thread.join()
        self.thread = None
        fcntl.ioctl(self.video_fd, VIDIOC_STREAMOFF, struct.pack("i", CAPTURE_MPLANE))
        self.close_video()
        # The sensor finishes its current frame before it stops; started again
        # sooner (seen at 5 fps) it sends no frames at all.
        time.sleep(1.2 / self.fps())

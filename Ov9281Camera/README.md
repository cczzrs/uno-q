# Ov9281Camera

在 UNO Q 触屏上显示 OV9281 摄像头的画面，调节参数，查看和保存帧数据。程序在 Linux 上运行，不需要上传草图。

OV9281 是黑白全局快门传感器，接在 Media Carrier 的 **CSI0**，2 通道，I2C 地址 `0x60`（芯片 ID 寄存器 `0x300A` = `0x9281`）。

## 界面

| 位置 | 内容 |
| --- | --- |
| 顶部色条 | 采集帧率、显示帧率、帧数、丢帧（按驱动的帧序号计算）；出错时变红并显示原因 |
| 画面 | 完整画面，按比例缩放；点一下显示该像素的坐标和数值 |
| 画面下方 | 帧序号、字节数、灰度最小/平均/最大、过曝比例（每 61 个像素取 1 个）和直方图 |
| 右侧 | 分辨率、位深、帧率、曝光、模拟增益、左右/上下翻转 |
| 右下 | 暂停画面、保存、退出 |

- **保存：** 把当前画面存为 `~/Pictures/ov9281-日期-时间-帧序号.png`。10 位模式存为 16 位 PNG，像素值在高 10 位，除以 64 得到原始值。
- **曝光：** 最长不超过一帧的时间，要更长先降低帧率。改帧率或分辨率时保持曝光时间，超出上限则截短。
- **没有自动曝光：** 驱动不提供，画面过亮或过暗要手动调。

## 帧率

实测（2026-12-28），全部模式丢帧为 0：

| 分辨率 | 8 位最高 | 10 位最高 |
| --- | --- | --- |
| 1280×800 | 144.7 fps | 120.4 fps |
| 1280×720 | 158.7 fps | 132.2 fps |
| 640×400 | 258.1 fps | 214.6 fps |

屏幕刷新率 60 Hz，更高的帧率只采集、不逐帧显示。

## 部署

标准内核没有编译 OV9281 驱动，`arduino-linux-config` 也只有 IMX219 选项，所以要编译驱动并修改启动设备树。以下命令在本目录执行；若使用独立 ADB 服务或指定设备，请加上对应的 `-P`、`-s` 参数。

1. 驱动和设备树，装好后重启：

```sh
adb shell 'sudo apt-get install -y --no-install-recommends linux-headers-$(uname -r) gcc make && mkdir -p ~/ov9281-driver'
adb push driver/. /home/arduino/ov9281-driver/
adb shell 'cd ~/ov9281-driver && sh install.sh && sudo reboot'
```

2. 程序和桌面图标：

```sh
adb shell 'mkdir -p ~/.local/share/ov9281-camera ~/.local/share/applications'
adb push camera.py camera_ui.py /home/arduino/.local/share/ov9281-camera/
adb push ov9281-camera.desktop /home/arduino/.local/share/applications/
adb shell 'F=~/Desktop/ov9281-camera.desktop; cp ~/.local/share/applications/ov9281-camera.desktop $F && chmod +x $F && DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$(id -u)/bus gio set $F metadata::xfce-exe-checksum $(sha256sum $F | cut -d" " -f1)'
```

双击桌面或菜单"开发"里的 **OV9281 摄像头** 启动。

**升级内核，或运行 `arduino-linux-config hw enable`、`disable`、`reload` 之后**，启动设备树会重新生成，要重做第 1 步。

## 恢复原来的设备树

```sh
adb shell 'D=/boot/efi/dtb/qcom/qrb2210-arduino-imola.dtb; sudo cp $D.before-ov9281 $D && sudo rm /lib/modules/$(uname -r)/updates/ov9282.ko && sudo depmod && sudo sync && sudo reboot'
```

## 文件

- [camera.py](camera.py)：配置 CAMSS 链路（`ov9281 → msm_csiphy0 → msm_csid0 → msm_vfe0_rdi0`），用 V4L2 采集和设置参数。
- [camera_ui.py](camera_ui.py)：触屏界面。
- [driver/ov9282.c](driver/ov9282.c)：Linux 7.0 原版驱动（GPL-2.0），未修改；OV9281 和 OV9282 共用。
- [driver/ov9281-csi0.dtso](driver/ov9281-csi0.dtso)：设备树叠加层。
- [driver/install.sh](driver/install.sh)：在板上编译安装驱动，备份并修改启动设备树。

## 程序绕开的问题

- **帧消隐不小于 110 行：** 驱动允许更小，但实测 1280×720（41 行）和 640×400（22 行）从第 2 帧起画面变黑，110 行以上正常。
- **停止后等一帧再启动：** 传感器走完当前帧才停。5 fps 时停止后立即启动，收不到图像。
- **8 位像素时钟按 192 MHz 算：** 驱动报告 200 MHz，实测帧率始终是按它计算的 0.96 倍。
- **曝光上限自己算：** 上限低于 642 行时驱动不更新，程序按"高 + 帧消隐 − 25"计算。

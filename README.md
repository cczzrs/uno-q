# Arduino UNO Q 示例

![Arduino UNO Q 开发板与包装，2 GB RAM / 16 GB eMMC](uno-q.JPG)

本项目包含在 UNO Q 的 STM32 上运行的 Arduino 示例，以及在 Linux 上运行的摄像头程序。可以先用跑灯确认板载 LED 矩阵和烧录流程，再用 SPI 示例接收外部字符串。

| 示例 | 用途 | 所需连接 |
| --- | --- | --- |
| [MatrixChase](MatrixChase/README.md) | 逐个点亮 8×13 矩阵的 104 个像素 | USB-C，无需外接信号 |
| [SpiMatrix](SpiMatrix/README.md) | 接收 25 MHz 三线 SPI 字符帧，追加滚动显示，并在电脑终端查看统计 | USB-C，以及发送端的 `clk_out`、`sdo` 和 `GND` |
| [SpiMatrixFramed](SpiMatrixFramed/README.md) | 按独立 FRAME 信号分帧，在外部时钟下降沿采样 | USB-C，以及发送端的 `ext_clk`、`sdo`、`frame` 和 `GND` |
| [PssiMatrix](PssiMatrix/README.md) | 用一个 PSSI 接口同步采样 50 MHz 数据和帧有效信号 | USB-C 和板底 PSSI 接口 |
| [RomMatrix](RomMatrix/README.md) | 接收 rom.jkm.json 发送端（ODDR 输出、sdo 在 L1）的帧，含 0x00 单位帧和报错帧 | USB-C 和板底 PSSI 接口 |
| [SpiText](SpiText/README.md) | 接收 rom-2wire 发送端：门控 50 MHz `clk_out`＋`sdo` 的连续 ASCII 文本，可自动对齐，带板载触屏界面 | USB-C 和数字排针 D13、D11 |
| [Ov9281Camera](Ov9281Camera/README.md) | 在 Linux 侧采集 OV9281 黑白摄像头，触屏显示画面、调节参数、查看帧数据 | Media Carrier 的 CSI0 接口和 DSI 触屏 |

## 编译与烧录

1. 在 Arduino IDE 的开发板管理器安装包含 Arduino UNO Q 的开发板包，并用支持数据传输的 USB-C 线连接 UNO Q。
2. 打开要运行的示例的 `.ino` 文件。选择 **Arduino UNO Q**（`arduino:zephyr:unoq`）和该板对应的端口。
3. 点击**上传**，把示例写入 STM32 Flash。各示例使用同一个草图位置，后一次上传会替换当前草图。

## Linux 桌面

按住 POWER 键 2 秒进入或退出 Linux 桌面，见 [DesktopToggle](DesktopToggle/README.md)。

**SpiText 触屏界面：** 桌面上的 **SpiText** 图标（或菜单"开发"→ SpiText）打开 [touch_ui.py](SpiText/touch_ui.py)，在板子屏幕上全屏显示 SpiText 的接收统计，不需要电脑。
- 顶部色条显示对齐状态和位移，右侧有"自动对齐""清零""退出"三个按钮。
- 中间是各项计数和最近 60 秒的速率曲线，速率从 MB/s 自动换到 bit/min。
- 底部一行显示最后收到的 88 个字符，每秒更新。
- 部署命令和各项含义见 [SpiText 说明](SpiText/README.md#板载触屏界面)。

**OV9281 摄像头：** 桌面上的 **OV9281 摄像头** 图标打开 [camera_ui.py](Ov9281Camera/camera_ui.py)，全屏显示黑白实时画面。
- 右侧调节分辨率、位深、帧率、曝光、增益和翻转，可暂停画面、保存 PNG。
- 画面下方显示帧数据和直方图，点画面查看像素值。
- 标准内核没有编译这个摄像头的驱动，首次使用要安装驱动并修改启动设备树，见 [Ov9281Camera 说明](Ov9281Camera/README.md#部署)。

本项目已用 `arduino:zephyr` 0.53.0 构建。SPI 示例所需的库、终端监控及板载 POWER 键服务见 [SpiMatrix 说明](SpiMatrix/README.md)。

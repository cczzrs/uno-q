# Arduino UNO Q 示例

![Arduino UNO Q 开发板与包装，2 GB RAM / 16 GB eMMC](uno-q.JPG)

本项目包含两个在 UNO Q 的 STM32 上运行的 Arduino 示例。可以先用跑灯确认板载 LED 矩阵和烧录流程，再用 SPI 示例接收外部字符串。

| 示例 | 用途 | 所需连接 |
| --- | --- | --- |
| [MatrixChase](MatrixChase/README.md) | 逐个点亮 8×13 矩阵的 104 个像素 | USB-C，无需外接信号 |
| [SpiMatrix](SpiMatrix/README.md) | 接收 25 MHz 三线 SPI 字符帧，追加滚动显示，并在电脑终端查看统计 | USB-C，以及发送端的 `clk_out`、`sdo` 和 `GND` |

## 编译与烧录

1. 在 Arduino IDE 的开发板管理器安装包含 Arduino UNO Q 的开发板包，并用支持数据传输的 USB-C 线连接 UNO Q。
2. 打开要运行的示例的 `.ino` 文件。选择 **Arduino UNO Q**（`arduino:zephyr:unoq`）和该板对应的端口。
3. 点击**上传**，把示例写入 STM32 Flash。两个示例使用同一个草图位置，后一次上传会替换当前草图。

本项目已用 `arduino:zephyr` 0.53.0 构建。SPI 示例所需的库、终端监控及板载 POWER 键服务见 [SpiMatrix 说明](SpiMatrix/README.md)。

# RomMatrix 接收 rom.jkm.json 发送端

接收 JK 项目 FPGA 实例 `fpga/rom/`（ASCII 与拼音并行级联，`rom.jkm.json`，见 JK 的 FPGA.md 3.8）的输出。UNO Q 用 STM32 的 PSSI 在每个 50 MHz `clk_out` 下降沿同时采样 `sdo` 和 `frame`，GPDMA 把样本送入内存，程序按 `frame` 分帧、校验，把字符追加到板载 LED 矩阵滚动显示。采集部分沿用 [PssiMatrix](../PssiMatrix/README.md)。

## 接线

| 发送端（Icepi Zero，3.3 V） | UNO Q MCU 信号 | 板底连接器脚号 |
| --- | --- | --- |
| J1 `clk_out` | PD9 / PSSI_PDCK | 17 |
| L1 `sdo` | PC6 / PSSI_D0 | 1 |
| L2 `frame` | PC7 / PSSI_D1 | 3 |
| GND | GND | 27 |

脚号见 [板底官方引脚图](https://docs.arduino.cc/resources/pinouts/ABX00162-full-pinout.pdf#page=4)。断电接线，按图确认 1 脚方向和相邻触点。DE、RDY 不接。发送端的 `sdo` 已从 J2 改到 L1，旧接法要改线。

## 帧格式

- `clk_out` 是板载 50 MHz 时钟，连续翻转。三个输出都由引脚单元的 ODDR 同时输出，接收端在下降沿采样。
- 一帧 = 结果中的非 0x00 字节（MSB 先发）＋ `done=1`，9–49 位；帧内 `frame=1`，帧间 `frame=0` 两个周期。
- 单字符 0x00 只发 `done` 一位，接收端记为字节 0x00，计入 `0x00 帧`。0x00 和其他控制字符在矩阵上显示为空白列。
- 报错帧 50 位：49 个 1 加原因位（0 缓冲溢出，1 多根线同时为 1）。之后发送端停止，要复位发送端才恢复。
- 以下帧判为坏帧，不显示：长度不是 8n+1、超过 49 位、末位不是 1、帧内有 0x00 字节、字节超过 0x7f。不做任何纠正，最近一个坏帧的位数、原始数据和原因保留在统计中。

启动、采集重启或跳过积压样本后，接收器等到两个空闲样本再开始分帧，不会把半帧当成一帧。

## 烧录和监控

在 Arduino IDE 或 App Lab 选择 Arduino UNO Q（`arduino:zephyr:unoq`），上传 [RomMatrix.ino](RomMatrix.ino) 到 STM32 Flash。所需库和电脑端 ADB 环境同 [SpiMatrix](../SpiMatrix/README.md)。进入本目录运行：

```sh
python3 watch_stats.py
```

| 终端字段 | 含义 |
| --- | --- |
| 有效帧、字节、0x00 帧 | 通过校验的帧数、字节数，其中只有 `done` 一位的帧数 |
| 最近帧 | 最近一个有效帧的字符串和十六进制 |
| 坏帧 | 按原因分开计数；有坏帧时显示最近一个的位数、原始数据（十六进制，末位是 done）和原因 |
| 帧间隔错误 | 两帧之间 `frame=0` 少于两个采样点 |
| 发送端报错帧 | 收到 50 位报错帧的次数和原因 |
| 采样、跳过采样 | DMA 收到的样本数；接收线程落后时丢弃的积压样本数，跳过的部分可能整帧丢失 |
| 溢出、DMA 错误、重启 | PSSI 溢出、DMA 错误及由此自动重启采集的次数 |
| 最近帧前后原始样本 | 最近一帧（有效或坏帧）结束后再多一个 DMA 字为止的 64 个采样点，先到的在左，`sdo`、`frame` 各一行，包括帧前帧后的空闲样本；内容变化时才打印。帧前若是被整块跳过的空闲段，只保留该段最后 4 个样本 |
| 待滚动、显示丢字、滚动 | 矩阵队列（10240 字符）中的字符数、队列满时丢弃的字符数、每列间隔（15–100 ms，积压越多越快） |

## POWER 键清空

已按 [SpiMatrix](../SpiMatrix/README.md#板载-power-键清空队列) 部署 POWER 监听服务时，短按 POWER 清空矩阵画面和待滚动队列，丢弃未处理的样本，所有统计归零。本目录的 `power_button.py` 和服务文件与之前相同，RPC 名称仍是 `spi_matrix_stats`、`spi_matrix_clear`。

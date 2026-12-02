# PssiMatrix 同步并行接收

Uno Q 用 STM32 的 PSSI 在每个 50 MHz 时钟下降沿同时采样 `sdo` 和 `frame`。GPDMA 把样本送入内存，程序按 `frame` 分帧并检查 ASCII 字节和最后一位 `done=1`。有效字符依次加入矩阵滚动队列。

| 发送端 | UNO Q MCU 信号 | 板底连接器脚号 |
| --- | --- | --- |
| J2 `sdo` | PC6 / PSSI_D0 | 1 |
| L2 `frame` | PC7 / PSSI_D1 | 3 |
| `clk_out` | PD9 / PSSI_PDCK | 17 |
| GND | GND | 27 |

以上为 [板底官方引脚图](https://docs.arduino.cc/resources/pinouts/ABX00162-full-pinout.pdf#page=4) 中的 MCU 信号，使用 3.3 V 逻辑。断电接线，按图确认 1 脚方向和相邻触点。DE、RDY 不接。

帧为 1–6 个非零 ASCII 字节（MSB 先发）及末尾一位 `done=1`，整个帧的 `frame=1`。帧间 `frame=0` 两个周期。启动或恢复时接收器等待帧间空闲再开始接收，发送端无需为接收器停钟。若最后一帧后要停钟，建议至少送四个空闲时钟，让最后的样本进入 DMA。

`ascii_msb_recovered` 统计载荷字节最高位从 1 恢复为 0 的次数。协议规定载荷是 ASCII，因此每个字节的最高位都应为 0；`last_raw_hex` 保留修正前的最近帧原始字节，`last_hex` 是用于显示的字节。该恢复只修复这一位，不会纠正其他采样错误；若显示内容仍不正确，应结合原始值和帧长度继续检查采样边沿/位对齐。

在 Arduino IDE 选择 Arduino UNO Q（`arduino:zephyr:unoq`），上传 `PssiMatrix.ino` 到 STM32 Flash。使用与 [SpiMatrix](../SpiMatrix/README.md) 相同的库和电脑端 ADB 环境。进入本目录运行 `python3 watch_stats.py` 查看统计。按下 POWER 按钮会清空矩阵画面和待滚动队列，丢弃尚未处理的 DMA 样本，并把已收帧/字节、样本、跳过样本、坏帧、修正、溢出、DMA、显示更新和显示丢字等累计记录全部归零；按键后的新输入从零重新累计。

采样环形缓冲区在持续 50 MHz 时可能因软件消费落后而跳过旧样本；`skipped_samples` 是累计丢弃量，若继续增长会造成整帧丢失。它与 `first_msb_corrected`（首位采样修正）及其他坏帧计数分开统计。矩阵滚动队列为 10240 字符，输入长期超过屏幕可显示的速度时会产生独立的显示丢字计数。

终端分别统计短于 9 位、长于 49 位、长度不满足 `8n+1`、ASCII 无效和 `done` 错误。LED 根据待滚动数调节速度，最慢约 100 ms/列，最快约 15 ms/列。采样和显示的计数可以分开判断，显示丢字只表示队列满。

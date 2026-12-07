# SpiText 接收门控时钟的连续文本

接收 JK 项目 [fpga/rom-2wire](../../JK/fpga/rom-2wire/README.md) 的两根线：门控 `clk_out`（50 MHz）和 `sdo`。数据是连续的 ASCII 文本，每 8 个脉冲一个字节，高位先发，不标边界。STM32 用 SPI2 从机接收，GPDMA 把字节送进 32 KB 环形缓冲区，程序检查后追加到板载 LED 矩阵滚动显示。

## 接线

| 发送端（Icepi Zero 排针） | UNO Q | STM32 |
| --- | --- | --- |
| `clk_out`，40 号针 | D13 / SCK | PB13 |
| `sdo`，13 号针 | D11 / MOSI | PB15 |
| GND，39 号或 14 号针 | GND（紧挨 D13） | — |

D10、D12 不接。信号线和地线成对走，线要短。`clk_out` 空闲为低，`sdo` 在上升沿后变化，接收端在下降沿采样（SPI 模式 1）。SPI2 从机接收上限 100 MHz（STM32U585 数据手册 DS13086 表 150）。

## 字节对齐

- **靠数脉冲：** SPI2 每 8 个脉冲交出一个字节。FPGA 只发完整字节、只在字节边界停钟，所以 UNO Q 一直运行时，FPGA 重新下载也不会错位。UNO Q 重新上传或复位时如果 FPGA 正在发送，就从中途接上，会错位。
- **判断错位：** 收到最高位为 1、又不是 0xFF 后跟 0x80／0x81 的字节。之后的字节全部丢弃，计入"错位后丢弃"。错位后仍落在 0x00–0x7f 的字节无法识别。
- **自动对齐：** 触屏点"自动对齐"或调用 RPC `spi_text_align`。取最近 8 KB 原始字节，ASCII 最高位总是 0，所以正确的位移 j 让每个字节的第 7−j 位都为 0；排除会解出 0x00 的候选（发送端不发 0x00），剩下的取可打印字符最多的。之后在软件里按 j 位平移，SPI2 不重启。收到不足 1024 字节时等数据；最近 8 KB 里有报错帧或干扰造成的高位 1 时没有候选，结果为"对齐失败"。
- **停钟改为硬件对齐：** 位移不为 0 时，每次停钟后最后一个字节的尾部卡在 SPI2 移位寄存器里，要等下次发送才出来。所以位移不为 0、字节都已处理、时钟停了 1 ms 以上时，按 RM0456 68.4.14 的顺序重启 SPI2，位移改为 0。卡住的那个字节丢失，计入"停钟对齐丢字"。

## 发送端报错

0xFF 后跟 0x80（溢出）或 0x81（多根线）。记下次数和原因，不显示。之后发送端停止发脉冲。

## 速度与丢数据

- **实测（暂停 0 档，6.25 MB/s）：** 处理速率 = DMA 实收 = 6.26 MB/s，环形缓冲区覆盖 0，周期比对 0 不一致。处理每字节约 12.7 个时钟周期（位移 0）或 21.3 个（软件平移），160 MHz 下上限约 25.6。
- **处理：** 每次读 4 字节，最高位都为 0 就整组接受；软件平移也每次 4 字节。
- **线程：** 接收线程优先级 4，高于 Bridge 更新线程和 `loop()`（都是 5），否则 RPC 查询会让它停过一整圈环形缓冲区（5.2 ms）。积压超过 4 KB 时连续处理，追上后睡 100 µs。
- **SPI2 溢出 / DMA 错误：** 整字节丢失、计次数，位计数不受影响；DMA 错误时只重启 DMA 通道。
- **环形缓冲区被覆盖：** 落后超过 28 KB 时跳到最新位置，记次数和丢失字节。两次查看 DMA 相隔超过 4 ms 时记入"查看间隔"，这时可能整圈被覆盖而查不出。
- **矩阵：** 每秒只能滚出几十个字符，待滚动队列 10240 个字符，满后丢弃，计入"显示丢字"。

## 清零

短按 POWER（需按 [SpiMatrix](../SpiMatrix/README.md#板载-power-键清空队列) 部署监听服务）、触屏点"清零"或调用 RPC `spi_matrix_clear`：立即丢掉未处理的数据，清空矩阵、待滚动队列和全部统计，接着接收。SPI2 不重启，位移保留，所以发送中清零也不会错位。

## RPC

| 名称 | 作用 |
| --- | --- |
| `spi_matrix_stats` | 返回 JSON 统计（字段见下表） |
| `spi_matrix_clear` | 清零 |
| `spi_text_align` | 自动对齐 |
| `spi_text_recent(n)` | 最近最多 256 字节（平移后，先到在前）的十六进制，清零后重新累积 |

## 电脑端监控

上传 [SpiText.ino](SpiText.ino)（`arduino:zephyr:unoq`），库和 ADB 环境同 [SpiMatrix](../SpiMatrix/README.md)。在本目录运行 `python3 watch_stats.py`。

| 终端字段 | 含义 |
| --- | --- |
| 字节、MB/s | 接受的 ASCII 字节数和速率 |
| 对齐 | 正常，或已错位及暴露错位的字节（前面是 ff 表示 0xFF 后跟的字节） |
| 位移 | 软件平移位数（0–7），停钟后变为 0，清零不改变 |
| 错位后丢弃、停钟对齐丢字 | 错位后丢掉的字节；停钟改为硬件对齐时丢掉的字节 |
| 发送端报错 | 0xFF 0x80／0x81 的次数和原因 |
| 溢出、DMA 错误、缓冲覆盖 | 整字节丢失的次数；环形缓冲区覆盖次数和丢失字节 |
| 周期比对 | 与 1618 字节前的字节比较的次数和不一致数；正序档每遍 1618 字节，只有正序档时不一致应为 0 |
| 处理、查看间隔 | 每字节平均时钟周期（低速时偏大，无意义）；查看 DMA 相隔超过 4 ms 的次数，应为 0 |
| 待滚动、显示丢字、滚动 | 矩阵队列字符数、丢弃数、每列间隔（15–100 ms） |
| 最近 | 最后收到的最多 32 个字节（平移后） |

## 板载触屏界面

[touch_ui.py](touch_ui.py) 在 UNO Q 屏幕上全屏显示，直接连接板上的 Arduino Router，约占 54 MB 内存。

- **顶部色条：** 对齐状态和位移（绿正常、红错位、灰未连接），右侧按钮"自动对齐"（不确认，错位时变红）、"清零"（需确认）、"退出"。
- **数据格：** 上表各项计数和 STM32 运行时间。速率按大小换单位，从 MB/s 到 bit/min，取 1/5/15/60 s 中最短的、至少含 16 字节的时间窗计算。
- **速率曲线：** 最近 60 秒，每 0.5 秒一个点（相邻两次报告之间的速率），标题显示峰值。
- **底部文字框：** 固定一行全屏宽（88 个字符），每秒调用 `spi_text_recent` 填满，新的在右边；控制字符和 0x7f 以上显示为 `·`。

部署（板上需 `python3-msgpack`，并按 [SpiMatrix](../SpiMatrix/README.md#板载-power-键清空队列) 把 `arduino` 加进 `arduino-router` 组）：

```sh
adb shell 'sudo apt-get install -y python3-msgpack && mkdir -p ~/.local/share/spi-matrix ~/.local/share/applications'
adb push touch_ui.py watch_stats.py power_button.py /home/arduino/.local/share/spi-matrix/
adb push spi-text.desktop /home/arduino/.local/share/applications/
adb shell 'F=~/Desktop/spi-text.desktop; cp ~/.local/share/applications/spi-text.desktop $F && chmod +x $F && DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$(id -u)/bus gio set $F metadata::xfce-exe-checksum $(sha256sum $F | cut -d" " -f1)'
```

最后一条把启动图标放到桌面并标记为 XFCE 可信启动器。双击桌面或菜单"开发"里的 **SpiText** 启动；启动命令经 `sg arduino-router` 运行，加组后不用重启也能连上。

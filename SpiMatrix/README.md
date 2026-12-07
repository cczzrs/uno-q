# SpiMatrix 三线 SPI 接收与滚动显示

UNO Q 的 STM32 通过 SPI2 和 DMA 接收外部 ASCII 字符帧，将每个有效帧的字符追加到板载 LED 矩阵的滚动队列。电脑可以通过 USB 在终端查看接收和显示统计。

## 接线

| 发送端（3.3 V） | UNO Q 数字排针 |
| --- | --- |
| `clk_out` | `D13 / SCK`（STM32 PB13） |
| `sdo` | `D11 / MOSI`（STM32 PB15） |
| `GND` | `GND`（数字排针上紧邻 D13） |

使用短线并共地。D10（SS）和 D12（MISO）留空。UNO Q 通过 USB-C 与电脑相连。

## 帧格式与显示

- 发送时钟为 25 MHz，SPI 模式 0，时钟空闲低，上升沿采样，MSB 先发。
- 每帧包含 1–6 个可打印 ASCII 字节（`0x20`–`0x7e`），末尾加 1 位 `done=1`，共 9–49 位。例如 `Hi` 在总线上是 `01001000 01101001 1`。
- DMA 把 SPI2 收到的 8 位组送入内存。接收程序按位解析，在字符边界看到 0 就继续读下一个 ASCII 字节，看到 1 就提交当前帧。帧边界由 `done` 决定，已对齐时无需为此增加毫秒级间隔。
- 每个有效帧的字符按顺序追加，帧之间不自动加分隔符。例如发送端依次发出 `h`、`ha`、`hao` 时，三者各有一个 `done=1`，矩阵会滚过 `hhahao`。协议没有额外的“词已定稿”标记。
- 待显示字符越多，滚动越快，每列约 15–100 ms。队列播完后保留最后一屏。队列最多存 **10240 个待滚动字符**。新帧放不下时，整帧跳过显示，已经排队的字符和接收统计保留。

接收器启动时，以看到的第一个时钟沿作为帧起点。解析出错后，程序尝试用连续 4 个可打印帧重新同步。没有片选或帧头，重同步可能选错起点。SPI2 只交付完整的 8 位组。发送端停钟时，如果最后的 `done` 落在不足 8 位的组里，这一帧要等后续时钟补齐后才可能提交。

## 烧录与终端监控

在 Arduino IDE 打开 [SpiMatrix.ino](SpiMatrix.ino)，选择 **Arduino UNO Q**（`arduino:zephyr:unoq`）和对应端口，上传到 STM32 Flash。已用 `arduino:zephyr` 0.53.0、板包自带的 `Arduino_RouterBridge` 和 `Arduino_LED_Matrix`、`MsgPack` 0.4.2 及其依赖构建。

电脑需安装 ADB、Python 3 和 Python 的 `msgpack` 库。确认 `adb devices` 能识别板子，然后在本目录运行：

```sh
python3 watch_stats.py
```

ADB 不在 PATH 时，传入 `--adb /path/to/adb`。使用独立 ADB 服务时，加 `--server-port 端口号`。连接多台设备时，加 `--serial 设备序列号`。脚本通过 USB 访问板载 Arduino Router，每约 250 ms 显示一行数据，按 Ctrl+C 退出。

| 终端字段 | 含义 |
| --- | --- |
| 有效帧、有效字节 | 已成功解码的帧数和 ASCII 字符数，包括因队列满而跳过显示的字符 |
| 最近帧、原始尾部 | 最新有效帧的字符串，以及最近收到的最多 32 个 SPI 原始字节 |
| 矩阵绘制、滚动 | 累计调用矩阵绘制的次数，以及最近一次滚动的每列间隔 |
| 待滚动、显示丢字 | 队列中等待显示的字符数，以及因队列容量不足而跳过的字符累计数 |
| 清空 | 固件收到的清空请求累计次数 |
| 同步、长度错误、done 错误、SPI 溢出、DMA 错误 | 当前解码同步状态，以及接收和解析相关的错误计数 |

开启发送端后，先看 `有效帧` 是否增长、`最近帧` 是否符合发送内容，再看矩阵滚动。若只看到 `SPI接收字节` 增长，检查接线和帧格式。

## 板载 POWER 键清空队列

短按板载 **POWER** 键清空仍在排队的字符。已经开始滚动的字符会播完，累计接收统计和显示丢字计数保留。发送端持续发送时，新帧会重新入队，可以用终端里的 `清空` 次数确认按键生效。长按按板子的系统设置处理。

该功能需要在 UNO Q 的 Linux 侧部署一个用户服务。服务通过 Arduino Router 通知 STM32，电脑端监控可以关闭。第一次部署或重装板载 Linux 后，在本目录执行以下命令。若监控使用独立 ADB 服务或指定设备，请给每条 `adb` 命令加上对应的 `-P`、`-s` 参数。

```sh
adb shell 'mkdir -p ~/.local/share/spi-matrix ~/.config/systemd/user'
adb push power_button.py /home/arduino/.local/share/spi-matrix/
adb push spi-matrix-power-button.service /home/arduino/.config/systemd/user/
adb shell 'sudo usermod -aG arduino-router arduino'
adb shell 'loginctl enable-linger arduino'
adb shell 'export XDG_RUNTIME_DIR=/run/user/$(id -u); systemctl --user daemon-reload && systemctl --user enable --now spi-matrix-power-button.service'
```

Arduino Router 的套接字 `/var/run/arduino-router.sock` 只允许 root 和 `arduino-router` 组访问，`usermod` 把 `arduino` 加进这个组，重启板子后生效；不加时服务日志报 `Permission denied`，按键没有作用。`enable-linger` 让板载 `arduino` 用户的服务在开机时启动，无需手动登录。部署后短按一次 POWER，确认 `清空` 计数增加。

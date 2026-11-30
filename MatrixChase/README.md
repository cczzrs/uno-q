# MatrixChase 板载矩阵跑灯

[MatrixChase.ino](MatrixChase.ino) 用来检查 Arduino UNO Q 的板载 8×13 LED 矩阵及烧录流程。程序按矩阵的行列索引依次点亮 104 个像素，每次点亮一个像素约 90 ms。走完一轮后，全屏熄灭约 400 ms，然后重头循环。

## 烧录与验证

1. 用支持数据传输的 USB-C 线把 UNO Q 接到电脑。该示例无需外接 LED 或其他信号线。
2. 在 Arduino IDE 打开 `MatrixChase.ino`，选择 **Arduino UNO Q**（`arduino:zephyr:unoq`）和板子对应的端口，然后上传。草图使用开发板包提供的 `Arduino_LED_Matrix` 库。
3. 上传完成后观察板载矩阵。一轮约 10 秒，可以用完整一轮检查是否有不亮的像素。无需打开串口监视器。

点阵验证完成后，可上传 [SpiMatrix](../SpiMatrix/README.md) 切换到外部 SPI 接收和字符显示。

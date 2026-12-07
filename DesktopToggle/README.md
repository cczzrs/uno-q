# DesktopToggle

按住板载 **POWER** 键 2 秒，进入或退出完整桌面（lightdm + Xfce）。开机时检测到屏幕才进入桌面。本目录只有 Linux 侧的脚本和服务，不需要上传草图。

## 行为

- **开机：** lightdm 启动前运行 `uno-q-desktop check`。15 秒内检测到屏幕就进入桌面，否则不启动桌面。
- **判断屏幕：** 存在 Goodix 触摸芯片（在 Waveshare 10.1" DSI 屏的屏幕板上），或者有非 DSI 的显示接口状态为 `connected`。DSI 屏没有插拔检测，它的接口状态一直是 `connected`，所以不用它判断。
- **按住 2 秒：** 桌面运行时停止 lightdm 并关闭屏幕背光（`bl_power=4`），否则打开背光（`bl_power=0`）再启动 lightdm。亮度值不变。按满 2 秒立即切换，不用等松手。没有屏幕时，启动会被开机检查拦下。
- **按住 5 秒以上：** 板子的 logind 设置为 `HandlePowerKeyLongPress=reboot`，会重启。
- **短按：** 已部署 [SpiMatrix 的 POWER 键服务](../SpiMatrix/README.md#板载-power-键清空队列)时，按下就清空矩阵队列，长按切换桌面时也会清空一次。

实测（2026-12-06，2 GB 板）已用内存约 391 MB，进入桌面后约 612 MB。

## 部署

在本目录执行以下命令。若使用独立 ADB 服务或指定设备，请给每条 `adb` 命令加上对应的 `-P`、`-s` 参数。

```sh
adb shell 'mkdir -p /tmp/dt'
adb push uno-q-desktop desktop_button.py uno-q-desktop-button.service lightdm-display-check.conf /tmp/dt/
adb shell 'cd /tmp/dt && sudo install -m 755 uno-q-desktop /usr/local/sbin/uno-q-desktop && sudo install -D -m 644 desktop_button.py /usr/local/lib/uno-q-desktop/desktop_button.py && sudo install -m 644 uno-q-desktop-button.service /etc/systemd/system/ && sudo install -D -m 644 lightdm-display-check.conf /etc/systemd/system/lightdm.service.d/uno-q-desktop.conf && sync'
adb shell 'sudo systemctl daemon-reload && sudo systemctl enable --now uno-q-desktop-button.service'
```

不按键也可以手动切换：`sudo uno-q-desktop toggle`。

## 卸载

```sh
adb shell 'sudo systemctl disable --now uno-q-desktop-button.service && sudo rm /etc/systemd/system/uno-q-desktop-button.service /etc/systemd/system/lightdm.service.d/uno-q-desktop.conf /usr/local/sbin/uno-q-desktop && sudo rm -r /usr/local/lib/uno-q-desktop && sudo systemctl daemon-reload'
```

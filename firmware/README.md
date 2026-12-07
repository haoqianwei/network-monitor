# ESP32-C3 监控屏上板指南

在仓库根目录运行 `make check`。已激活 ESP-IDF 5.5.4 后运行 `make firmware`。CI 使用锁定的 ESP-IDF 5.5.4 编译 ESP32-C3 固件。

ESP-IDF 的安装与环境激活见 [Espressif ESP32-C3 入门指南](https://docs.espressif.com/projects/esp-idf/en/v5.5.4/esp32c3/get-started/index.html)。

实拍板卡为 ESP32-C3 SuperMini，ROM 读数为 ESP32-C3 v0.4 和 4 MB 内置 Flash。屏幕侧、供电侧和背光侧接线照片在 [TFT](../docs/images/wiring-tft-side.jpg)、[供电](../docs/images/wiring-esp32-power-side.jpg) 和 [背光](../docs/images/wiring-esp32-backlight-side.jpg)。实屏丝印、线序与颜色以所用板卡为准。GPIO2 和 GPIO8 同时是启动绑带脚。

| TFT 或按键 | 默认 ESP32-C3 连接 |
| --- | --- |
| VCC | 按 TFT 模块额定电压供电，SPI 信号使用 3.3 V 逻辑 |
| GND | GND，与 TFT 电源共地 |
| SCK | GPIO4 |
| SDA / MOSI | GPIO8 |
| CS | GPIO3 |
| AO / DC | GPIO2 |
| RESET | GPIO1 |
| LED / BL | GPIO10，接模块的背光控制输入 |
| BOOT | GPIO9，低电平有效 |

在 `firmware/` 运行 `idf.py menuconfig`，于 **Desk Monitor Board** 调整引脚、时钟、色序、方向和偏移。首次连接时使用 `Boot into an LCD color and border diagnostic`，在实屏确认四色、边框和方向后关闭诊断并重新构建。

查看这次枚举的 USB 串口，将路径设置为 `PORT` 后分段烧录。

```sh
export PORT=/dev/cu.usbmodem1101
cd firmware
idf.py -p "$PORT" flash monitor
```

需要保留 NVS 配置时使用分段烧录及匹配的分区布局。全量合并镜像会覆盖 NVS 所在区间。

## 首次配网

1. 上电后扫描设备屏幕上的二维码。手机加入设备热点后可打开 `http://192.168.4.1`。
2. 填写 2.4 GHz Wi-Fi 名称、密码和自己的 WSS 地址。数据源格式见 [WSS 快照协议](../docs/feed-protocol.md)。
3. 设备连上 Wi-Fi、完成校时并收到第一条有效快照后，将保存 WSS 地址。手机切回同一 Wi-Fi 后，短按 BOOT 查看设备 IP。需要修改地址时，长按 BOOT 两秒，在浏览器打开设备 IP 并输入屏幕显示的配对码。局域网配置页使用 HTTP，请在可信网络内访问。

## 实机验收

1. 用 iOS 和 Android 验证扫码加入热点及手动打开 `192.168.4.1`。用错误密码验证可重试，成功后将手机切回同一 Wi-Fi。
2. 短按 BOOT 查看 IP。长按打开配对窗口，并在手机上输入屏幕显示的 PIN。用无效 WSS 验证回滚，用可用地址验证保存，重启后确认仍可连接。
3. 中断 Wi-Fi 和 WSS，检查数据年龄、重连与新快照恢复。连续运行 24 小时，记录最低可用堆，并从常用桌面距离确认字形、对比度和刷新效果。

AI 指令、技能、规格陈述分类与盲测证据见 [智能体文本审计](../docs/agent-context-audit.md) 和 [完整陈述清单](../docs/agent-context-claims.tsv)。

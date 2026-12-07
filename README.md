# Network Monitor

Network Monitor 是一个基于 ESP32-C3 和 128 × 160 ST7735 TFT 的桌面监控屏。它接收 WSS 推送的节点快照，显示在线数量、离线节点、实时收发速率和当日流量。数据中断时，屏幕保留最后一次快照并标注数据时间，设备会尝试重连。

| 全部在线 | 部分节点离线 | 数据断流 |
| --- | --- | --- |
| ![全部在线](docs/images/screen-live.png) | ![部分节点离线](docs/images/screen-offline.png) | ![数据断流](docs/images/screen-stale.png) |

上图由固件的 C 绘制代码在宿主机生成。

## 无硬件体验

需要 Make、C 编译器（GCC 或 Clang）和 Python 3。从仓库根目录运行：

```sh
make check
make preview
firmware/tests/run-host.sh docs/examples/snapshot.json
```

`make check` 验证快照解析、重连与地址试用、显示像素和局部刷新。`make preview` 将屏幕画面写入 `preview/frames/`。最后一条命令用固件的解析器读取示例快照。

## 上板运行

实拍硬件为 ESP32-C3 SuperMini（4 MB Flash）和 1.8 英寸 SPI TFT。使用 2.4 GHz Wi-Fi，ESP-IDF 构建版本与 CI 一致为 5.5.4。

1. 按[上板指南](firmware/README.md)接线、编译并烧录。
2. 扫描屏幕上的配网二维码，连接设备热点，在配置页填入 Wi-Fi 与自备 WSS 地址。
3. 数据服务按[快照协议](docs/feed-protocol.md)推送 JSON。设备收到有效快照后保存地址，并在屏幕上显示节点状态。

## 许可证

项目自有代码和文档采用 [MIT](LICENSE)。随附的 [coreJSON](firmware/components/corejson/LICENSE) 保留上游 MIT 许可证。位图字体的来源见[字体头文件](firmware/main/font_readable.h)和[小字字体头文件](firmware/main/font5x7.h)。ESP-IDF 托管组件及其他第三方材料遵循各自的许可证。

# 开发入口

固件代码在 `firmware/main/`。`app.c` 编排状态，`feed_session.c` 处理 WSS 重连和地址试用，`feed.c` 和 `ws_message.c` 处理连接与帧组装，`fleet.c` 汇总快照，`display.c` 绘制界面，`panel.c` 驱动 SPI，`portal.c` 与 `config.html` 实现本地配置页。

从仓库根目录运行 `make check`。用 `make preview` 将 C 绘制的在线、离线和断流画面导出到 `preview/frames/`，现有 HTML 是概念预览。构建与上板步骤见 `firmware/README.md`。接线、颜色和可读性依据实物照片与测量确认。

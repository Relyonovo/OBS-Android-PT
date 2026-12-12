# RTMP / SRT / WHIP 推流与协议说明

依托 Android **进程内 FFmpeg 封装器**、原生 `obs-outputs` 与 `obs-webrtc`，OBS for Android 在推流与拉流两端均具备现代直播协议支持：

| 场景 | 支持协议 | 说明 |
| --- | --- | --- |
| **直播推流（设置 → 直播）** | `RTMP` / `RTMPS`、`SRT (srt://)`、`RIST (rist://)`、`WHIP`（WebRTC）、`HLS`（以及局域网 `NDI®`） | RTMP(S) 走原生 `obs-outputs` + MbedTLS（支持 H.264 / HEVC / AV1）；`SRT` / `RIST` / `HLS` 走 Android 进程内 FFmpeg 封装器；`WHIP` 走原生 `obs-webrtc`（支持系统 CA 证书）。 |
| **媒体拉流（添加「媒体」源）** | `SRT`、`RIST`、`RTSP(S)`、`RTMP(S)`、`HLS`、`DASH`、`HTTP(S)` | 基于内置 FFmpeg（含 `srt-1.5.4`、`librist` 与 `mbedtls`），详见 [网络媒体源](../scenes-and-sources/network-media-source.md)。 |

> [!TIP]
> 在弱网移动场景或向电脑端低延迟回传时，除了局域网 [NDI® 主程序输出](../advanced/ndi-and-recipes.md) 外，现在也可以直接在 **设置 → 直播** 选择 **自定义...** 并填入 `srt://`、`rist://` 地址，或选择 **WHIP** 进行亚秒级 WebRTC 推流。

## 1. 配置自定义 RTMP / RTMPS 推流

因为 Twitch / YouTube OAuth 一键登录已禁用，所有平台均统一使用手动填写模式：

![推流服务选择自定义入口](../images/fig08-settings-stream.webp)

1. 打开 **设置 → 直播**。
2. 在 **服务** 下拉菜单选择 **`自定义...`**。
3. 从你的直播平台（B站、抖音、虎牙、斗鱼、YouTube Studio、自建 SRS/Nginx-RTMP 等）复制参数：
   * **服务器**：填写 `rtmp://...` 或 `rtmps://...` 地址。
   * **推流码**：粘贴平台分配的密钥（若平台提供的是完整单行 URL，可按最后一个 `/` 拆分为服务器和推流码）。
4. 若服务器需要鉴权，可勾选 **使用身份认证** 并填写用户名与密码。

## 2. 弱网断线重连与动态码率

建议在 **设置 → 高级 → 网络** 中检查两项实用保护：
* **自动重连**：默认启用（可调重试间隔与最大次数），Wi-Fi 切 5G 或进电梯短暂断网后自动恢复推流。
* **动态变更比特率**：在移动网络户外直播时建议勾选。检测到发送队列积压时会自动临时下调视频码率，优先保证不掉线、不卡成幻灯片。

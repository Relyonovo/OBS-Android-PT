# RTMP / SRT / WHIP Streaming & Protocols

Powered by the native Android **in-process FFmpeg muxer**, `obs-outputs`, and `obs-webrtc`, OBS for Android supports modern broadcast protocols for both outbound streaming and inbound media playback:

| Direction | Supported Protocols | Notes |
| --- | --- | --- |
| **Live Streaming (`Settings → Stream`)** | `RTMP` / `RTMPS`, `SRT (srt://)`, `RIST (rist://)`, `WHIP` (WebRTC), `HLS` (plus LAN `NDI®`) | `RTMP(S)` uses native `obs-outputs` + MbedTLS (H.264 / HEVC / AV1); `SRT` / `RIST` / `HLS` run through the Android in-process FFmpeg muxer; `WHIP` uses native `obs-webrtc` with Android system CA certificates. |
| **Media Pull (Media Source)** | `SRT`, `RIST`, `RTSP(S)`, `RTMP(S)`, `HLS`, `DASH`, `HTTP(S)` | Powered by built-in FFmpeg (`srt-1.5.4`, `librist`, `mbedtls`). See [Network Media Sources](../scenes-and-sources/network-media-source.md). |

> [!TIP]
> For resilient cellular streaming or low-latency handoff to a desktop switcher, in addition to LAN [NDI® Program Output](../advanced/ndi-and-recipes.md), you can now enter `srt://` or `rist://` destinations directly under **Settings → Stream → Custom...**, or choose **WHIP** for sub-second WebRTC publishing.

## 1. Custom RTMP / RTMPS Stream Setup

Since OAuth platform logins (Twitch/YouTube) are disabled, all platforms share one straightforward manual flow:

![Stream Settings Custom Service](../../images/fig08-settings-stream.webp)

1. Open **Settings → Stream**.
2. Set **Service** to **`Custom...`**.
3. Copy your ingest details from your streaming platform:
   * **Server**: Enter `rtmp://...` or `rtmps://...`.
   * **Stream Key**: Paste the stream key (if your platform gives one combined URL, split at the last `/`).
4. If the endpoint requires login credentials, check **Use authentication** and fill in **Username** and **Password**.

## 2. Unstable Networks: Auto-Reconnect & Dynamic Bitrate

Check two vital protections under **Settings → Advanced → Network**:
* **Automatically reconnect**: Enabled by default (adjustable retry delay and max retries) to recover cleanly across Wi-Fi/5G handoffs or elevator dead zones.
* **Dynamically change bitrate to manage congestion**: Recommended for cellular outdoor streaming—temporarily lowers video bitrate when send buffers back up instead of dropping the stream.

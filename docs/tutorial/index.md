---
layout: home

hero:
  name: "OBS for Android"
  text: "手机与平板上的专业导播台"
  tagline: "基于 OBS Studio 33.0.3 · MediaCodec 零拷贝 · SRT / RIST / WHIP / HLS 全协议推流 · obs-websocket 与 Lua 脚本"
  image:
    src: /obs-logo.png
    alt: OBS for Android Logo
  actions:
    - theme: brand
      text: 快速入门
      link: /quick-start/download-and-install
    - theme: alt
      text: 第一次直播
      link: /quick-start/first-stream
    - theme: alt
      text: 完整目录
      link: /README

features:
  - icon: ⚡
    title: MediaCodec 零拷贝硬编与 10-bit HDR
    details: 支持 H.264 / HEVC / AV1 / VP9 硬件编码与 GPU Surface 直连输入，支持 Rec. 2100 PQ/HLG、CBR / VBR / CQ 与软编回退。
  - icon: 🎛️
    title: 自适应布局与悬浮窗快捷控制
    details: 平板展开完整多停靠栏、手机切换紧凑模式，支持通知栏快捷操作、SYSTEM_ALERT_WINDOW 全局悬浮控制球与全面屏安全区。
  - icon: 🎮
    title: 屏幕采集与单应用录制
    details: 基于 MediaProjection 原生 AImageReader GPU 采集与不断流系统内录，Android 14+ 支持共享单个应用并自适应尺寸。
  - icon: 💬
    title: 安卓浏览器与页面权限
    details: 内置 WebView RGBA 透明采集，支持本地 HTML、自定义 CSS、自定义帧率、场景生命周期控制与六档 window.obsstudio 页面权限。
  - icon: 🎥
    title: UVC 采集卡与 Camera2 直通
    details: 支持双后端 USB UVC（H.264/HEVC 硬解、帧平滑与 UAC 自动伴音）、内置 Camera2 GPU 直通、高速会话与实时变焦。
  - icon: 🌈
    title: 多协议推流、外接投影与自动化
    details: 进程内封装支持 SRT / RIST / WHIP / HLS 推流与全容器录制重封装，内置外接 HDMI/DP 投影、NDI®、obs-websocket 与 Lua 脚本。
---

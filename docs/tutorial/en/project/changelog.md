# Changelog

Highlights compiled from major repository releases and commit milestones (full history on [GitHub Commits](https://github.com/Keee7/OBS-for-Android/commits/main) and [Releases](https://github.com/Keee7/OBS-for-Android/releases)).

## v0.3.1 (Current Release)

* **Notification Quick Actions & Floating Quick Controls**: Added foreground-service notification quick actions and a `SYSTEM_ALERT_WINDOW` floating bubble/control pill (Stream, Record, Pause/Resume, Save Replay, Settings, Open Main UI); floating controls stay visible by default during screen capture in a low-profile edge-tucked style (with an optional auto-hide toggle in Settings), alongside background keepalive watchdog hardening and non-modal background alert notifications.
* **Screen Capture Native `AImageReader` GPU Refactor & Audio Hardening**: Refactored Android screen capture to acquire `AHardwareBuffer` natively with automatic CPU fallback on sustained failures, simplified properties, and clarified Surface ownership; preserved system audio capture across capture surface/orientation rebuilds, drained audio callbacks before unload, and fixed consent state lockups on failed token acquisition or proxy activity teardown.
* **Android Browser Source Overhaul**: Switched the browser plugin to direct JNI with unified RGBA frame acquisition, aligned default URL/CSS with desktop OBS Browser Source, and added scene lifecycle hooks, custom FPS control, and all six OBS browser page permission levels.
* **Unified Plugin JNI, Camera2 & NDI Hardening**: Introduced shared `android-common/plugin-jni.hpp`, unified Camera2 hosting in Java (defaulting to 1080p/30fps while preserving selected modes during fallback), connected Screen and NDI plugins directly to their Java hosts, and fixed an NDI start-failure UAF plus camera/screen cross-thread state synchronization.
* **WHIP Pacing, Stability & Android UI Insets**: Added Android WHIP RTP pacing and keyframe header injection, hardened teardown concurrency, malformed SDP handling, and RTP duration clamping; enabled `ExpandedClientAreaHint` while excluding system gesture zones and hardened nested-layout dialog wrapping for `obs-websocket` and oversized dialogs.
* **Rendering, Stability & Qt 6.12 Android QPA Fixes**: Added GLES 3D texture shader support (`sampler3D`/`obs_load_3d`) and BGRA R/B channel swap for PNG LUT volume textures; fixed `obs_reset_video` graphics leak, PBO unmap error paths, invalid `EGLSurface` fallback, and `content://` SAF remuxing; fixed extra/custom dock drag crashes, projector touch context menu, external display JNI callback lifetime races, Android Safe Mode restart (`--safe-mode`), and Qt 6.12 `AndroidDeadlockProtector` `qFatal` crashes between IME/drag callbacks and `eglSurface()`.
* **CI & Build Script Parity**: Added fail-fast release secret validation and `release_tag` support for manual releases, enabled `--native-dir` verification in `package-android-apk.py`, and aligned Windows/WSL build scripts with CI.

## v0.3.0

* **OBS Studio 33.0.3 Upgrade**: Updated the upstream OBS Studio baseline to `33.0.3`.
* **In-Process FFmpeg Mux, Remux & Multi-Protocol Streaming**: Implemented `android-inproc-mux` inside the Android sandbox, unlocking outbound `SRT`, `RIST`, `WHIP` (WebRTC via native `obs-webrtc`), and `HLS` streaming, full recording containers (`MKV`, `FLV`, `MP4`, `MOV`, `MPEG-TS`, Custom FFmpeg), Replay Buffer, and SAF-aware **Remux Recordings**.
* **Camera2 GPU Zero-Copy & 60+ fps High-Speed Capture**: Added **GPU Zero-Copy Passthrough** (with automatic CPU fallback) and a Java high-speed session bridge for 60+ fps canvases; added optical lens labels (Ultra-Wide / Wide / Standard / Telephoto), live **Zoom Ratio** control without interrupting video, resolved Auto resolution/FPS readout, and event-driven dynamic FPS renegotiation matching canvas rate.
* **obs-websocket, Lua Scripting & FDK-AAC**: Bundled **obs-websocket** for remote control, **LuaJIT / `obslua`** scripting (`Tools → Scripts`), Android **Automatic Scene Switcher**, and the **FDK-AAC** audio encoder, along with cleartext HTTP manifest support and APK `DT_NEEDED` verification.
* **External HDMI/DP Presentation Projector**: Added full-screen external HDMI/DP display projection via Android `Presentation` with saved display identity, plus draggable windowed projectors and floating Stats that stay above the main window when active.
* **Media Playlist Source**: Added **Media Playlist** with Android SAF folder expansion, shuffle, visibility playback behaviors, and default MediaCodec hardware decoding.
* **UVC H.264 / HEVC Hardware Decode & Planar YUV MJPEG**: Added a dedicated Android MediaCodec H.264/HEVC decoder for compressed UVC streams, optimized MJPEG decoding directly to planar YUV (with BGRA fallback), included chroma in MJPEG black-frame detection, and fixed `libuvc` compatibility issues.
* **Screen Capture & UI/UX Refinements**: Added live negotiated FPS readout and **Show touch cursor** (system Show taps with ADB/Shizuku `WRITE_SECURE_SETTINGS` auto-control and Developer Options shortcut), reduced idle polling and hardened capture recovery, added touch-scrollable editable lists, standalone **Floating Stats**, pre-show dialog fitting, JNI-pushed browser audio preserving Web Audio sample rates, and default hardware video encoder selection out of the box.

## v0.2.11

* **Screen Capture Upgrades**: Added custom VirtualDisplay resolution, dynamic fill scaling, and custom FPS options (with descending presets); refactored screen audio to push directly via JNI and hardened rotation sizing and bounds.
* **Cold Start, Theme Sync & Dock Upgrades**: Sped up cold start, fixed startup surface flicker and occasional cold-start black screen, synced Android splash screen and system bars with the active OBS theme, fixed the Controls hamburger icon color after switching themes, added free drag-to-tabify merging for any number of docks on both phones and tablets, and persisted dock layouts, active scenes, and UI toggles when backgrounding/swiping away the app.
* **Touch & Browser Improvements**: Added two-finger pinch-to-zoom to the Android browser source and enlarged touch targets for preview handles and transition buttons.
* **NDI, Audio & URI Stability**: Fixed NDI `NsdManager` extra-IP discovery, hardened NDI parsing, AAudio callbacks, and foreground service sync, and preserved percent-encoded `content://` URIs across file pickers.
* **MediaCodec CQ Capability Detection**: Probed active hardware encoder components for `BITRATE_MODE_CQ` and a valid quality range at the configured output resolution, disabling CQ in Settings with a clear tooltip and error message when unsupported, and added null guards for `getComplexityRange()` / `getQualityRange()`.
* **Build & Packaging Maintenance**: Extracted a shared Android APK packaging script, optimized Windows local NDK/ccache builds, and hardened signing and verification scripts.

## v0.2.10

* **MediaCodec Hardware Encoder Compatibility**: Added relaxed hardware fallback probing via real `configure()` for devices with quirky capability declarations, detailed capability logs, and clearer per-cause error messages.
* **MediaCodec Surface Decoding Fixes**: Fixed EGLImage import, acquire-fence handling, and GL texture/FBO cleanup on Android; added a MediaCodec Surface zero-copy toggle and staged diagnostic logs for media sources.
* **NDI®|HX Hardware Decoding & Safety**: Added MediaCodec hardware decoding for NDI®|HX, fixed IME input for extra IPs, and restricted NDI runtime loading to app-private storage.
* **Browser, Screen Capture & Streaming Defaults**: Added Back/Refresh buttons and touch gestures to browser Interact, fixed landscape screen-capture sizing and consent error handling, and defaulted streaming service to Custom.
* **Studio Mode Stacked Layout**: Added an "Enable portrait/vertical layout" toggle to the Studio Mode transition `⋮` menu (synced with General Settings) so tablets can switch to a compact top/bottom layout for larger 16:9 previews, and fixed a Qt focus crash when switching back to side-by-side.
* **Code & CI Maintenance**: Modularized Android frontend and Java host classes, unified JNI context and manifest versioning, and updated CI toolchains to JDK 21.

## v0.2.9

* **UVC Low-Latency Smoothing**: Added time-budgeted buffering with automatic backlog recovery and upgraded batch timestamp smoothing, significantly improving capture smoothness and stall recovery.
* **UVC Controls & Safe USB Eject**: Split UVC settings into cascading Format → Resolution → Frame Rate selectors, aligned `libuvc` frame-rate locking with the native engine, filtered non-video USB devices on auto-select, and added Safe Eject / Reconnect for UVC and Nikon USB sources while fixing repeated USB permission prompts.
* **Browser Desktop Mode**: Added Desktop Mode (with Client Hints and desktop-scale viewport) and Fit Width options to the Android browser source.
* **NDI® & Maintenance**: Linked NDI® Settings directly to the official NDI v6 Android SDK archive, deduplicated discovered NDI sources, hardened USB/storage bridges, and cleaned up Android plugin docs and SPDX headers.

## v0.2.8

* **UVC Dual-Backend & Large-Payload Bulk Support**: Added selectable Built-in Native (default) and Android-hardened `libuvc 0.0.9` backends with instant mode refresh; added large-payload Bulk reassembly with ZLP handling, `UYVY` support, `P010` capability filtering, refreshed USB permission paths after replug, and hardened `libuvc` teardown and fallback.
* **Native NDI® LAN I/O (BYOR)**: Added NDI® Input Source (mDNS + manual IP discovery) and Main Program NDI® Output with an in-app official `libndi.so` importer.
* **Keep Screen On & UVC YUV Polish**: Added a keep-screen-on toggle for long sessions and refined UVC YUV lock / lowest-latency option hints.

## v0.2.7

* **UVC Isochronous Capture**: Added UVC isochronous transfer support alongside hardened Bulk transfers and safer USB disconnect cleanup.
* **SRT Playback Stability**: Improved MediaCodec Surface decoding and GPU synchronization when pulling SRT streams in Media Source.
* **Color Range & Encoder Fallbacks**: Added `Limited / Full` probing per color space and bitrate mode, with graceful fallback to ByteBuffer YUV or software encoding (plus UI and status-bar notices) when Full Range or HDR Main10 isn't supported in hardware.
* **UI Rendering Efficiency**: Added Android RHI `BackingStore` partial dirty-region uploads and snapshot-based partial repaints for `VolumeMeter`, `MediaControls`, and `AbsoluteSlider`, lowering idle and active-mixer CPU overhead.
* **About Dialog & Visuals**: Updated About dialog info and `AUTHORS` packaging, refreshed bilingual READMEs, and added annotated WebP UI documentation previews.

## v0.2.6

* **In-App Update Checker**: Added automatic startup and manual GitHub Releases update checks.
* **Hardened UVC Audio Auto-Match**: Matched companion UAC audio endpoints strictly by USB path topology and `VID:PID`, moving audio retry work off the video capture thread.
* **Media Source Upgrades**: Enabled zero-copy MediaCodec Surface decode, improved P010 HDR, async filters, and end-frame retention, and redacted stream URLs / FFmpeg options from logs.
* **RTMP Disconnect Cleanup**: Fixed RTMP disconnect cleanup and buffered control packet handling.

## v0.2.5

* **Qt 6.12.0 LTS Upgrade**: Upgraded the Android UI stack to Qt 6.12.0 for faster settings dialogs and smoother combo-box scrolling.
* **MediaProjection / HDR / SAF Polish**: Added Android 14+ single-app capture resize handling and alpha compositing, 10-bit HDR (`Rec. 2100 PQ/HLG` + `P010`/`I010`), and SAF export/import for profiles and scene collections.
* **SRT Media Ingest**: Bundled MbedTLS, SRT, librist, and libxml2 into the Android dependency chain.
* **Phone Compact & Studio Mode**: Stabilized top/bottom Studio Mode on phones while keeping media playback controls accessible in the compact toolbar.

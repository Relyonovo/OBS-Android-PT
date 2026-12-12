# Android Browser Source (`android-browser`)

`android-browser` hosts Android System WebView inside an app-owned `VirtualDisplay` + `Presentation` window and imports rendered frames directly into the OBS OpenGL ES pipeline via `AImageReader (AIMAGE_FORMAT_RGBA_8888)` and `AHardwareBuffer` (`gs_android_external_texture` / fenced `EGLImage`), with zero per-frame CPU readback.

## Architecture & Capabilities

* **Direct Plugin JNI (`browser-jni.cpp` ↔ `ObsBrowserHost.java`)**: Uses shared `android-common/plugin-jni.hpp` helpers to manage `ObsBrowserHost` lifecycle, audio PCM callbacks, and `window.obsstudio` page queries directly from the plugin without forwarding through `libobs` or Qt.
* **Always-On RGBA Transparency**: The `Presentation` window uses `PixelFormat.TRANSLUCENT` with a transparent `WebView` background and default desktop-aligned CSS (`body { background-color: rgba(0, 0, 0, 0); margin: 0px auto; overflow: hidden; }`). Frames are acquired from `AImageReader` with per-image acquire/release fences so alpha channels composite cleanly without a separate transparency toggle.
* **Frame Pacing & Scene Lifecycle**:
  * Defaults to OBS's video frame tick; checking **Use custom frame rate** (`fps_custom`) caps frame acquisition to `1–60` fps (`fps`, default `30`).
  * Supports **Shutdown source when not visible** (`shutdown`) and **Refresh browser when scene becomes active** (`restart_when_active`).
* **Local Files & Desktop Mode**:
  * Supports remote URLs and local HTML/XHTML files (`content://` SAF URIs served over an isolated virtual `https://<hash>.obs-local.invalid/` origin, or `file://` URIs when **Local file** is enabled).
  * **Request desktop site** sends a desktop User-Agent, non-mobile Client Hints (`UserAgentMetadata`), and renders the virtual display at `160 dpi`; **Fit to width** enables wide viewport and overview zoom.
* **Audio Routing ("Control audio via OBS")**: Intercepts Web Audio (`AudioContext`) and `<audio>`/`<video>` elements via injected JavaScript and pushes stereo 16-bit PCM via JNI (`nativeOnPcm`) at the Web Audio context sample rate. Cross-origin media elements require server CORS headers.
* **OBS Page Permissions (`webpage_control_level`)**: Exposes all 6 OBS Browser permission levels (`0` No access through `5` Full access) to `window.obsstudio` over `https://` and loopback `http://` (`localhost`, `127.0.0.1`, `[::1]`) origins using `WebViewCompat.addWebMessageListener` and `addDocumentStartJavaScript`.
* **Interaction**: Supports single-finger touch, two-finger pinch-to-zoom (`browser_touch_multi`), secondary mouse button right-click, mouse wheel scrolling, plus Back (`browser_go_back`) and Refresh (`browser_reload`) controls.

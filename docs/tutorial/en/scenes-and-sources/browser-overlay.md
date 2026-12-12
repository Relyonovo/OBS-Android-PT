# Android Browser & Chat Overlays

**Android Browser** is powered by Android System WebView, rendering web pages via an isolated virtual display and zero-copy `AImageReader (RGBA_8888)` + `AHardwareBuffer` textures—suited for **transparent chat overlays, alert boxes, subscriber widgets, or local HTML animations**.

![Android Browser Properties](../../images/fig12-prop-browser.webp)

## 1. Features & Settings

* **URL vs. Local File**: Uncheck **Local file** to enter a URL (defaults to the official OBS browser source sample page); check **Local file** to pick a `.html` or `.xhtml` file from storage via SAF. A status notice appears at the top only while starting or retrying, and clears once frames arrive normally.
* **Width / Height & Custom Frame Rate**: Defaults to `1280×720`. By default, frames follow OBS's video tick; check **Use custom frame rate** to set a **Maximum frame rate** (`1–60`, default `30`).
* **Built-In Transparency & Custom CSS**: Alpha transparency is always enabled on the RGBA capture path, and **Custom CSS** defaults to `body { background-color: rgba(0, 0, 0, 0); margin: 0px auto; overflow: hidden; }`, letting transparent overlays composite directly without a chroma key.
* **Scene Lifecycle**:
  * **Shutdown source when not visible**: Tears down the WebView and capture surface while hidden or off-scene (off by default).
  * **Refresh browser when scene becomes active**: Reloads the page automatically whenever its scene becomes active (off by default).
* **Page Permissions (`window.obsstudio`)**: Matches desktop OBS's 6 permission levels, defaulting to **No access to OBS**. Only `https://` and loopback `http://` pages receive the injected API, allowing status reads, scene switches, or output/replay control according to the selected tier.
* **Request desktop site & Fit to width**: **Request desktop site** sends a desktop User-Agent, non-mobile Client Hints, and a `160 dpi` viewport; **Fit to width** enables wide-viewport overview scaling.
* **Control audio via OBS**: Checking this reloads the page and routes WebView audio via JNI directly into the OBS **Audio Mixer** (preserving Web Audio sample rates) for independent volume and filter control.
* **Interaction**: Select the Android Browser source and tap **Interact** on the quick toolbar to scroll, tap buttons, use **two-finger pinch-to-zoom**, send secondary right-clicks or mouse wheel scrolls, and navigate with built-in Back/Refresh controls.

## 2. Usage Tips

* **Widget Sizing & Battery Savings**: Size the source to match your widget (e.g., `480×800` for a vertical chat column). For chat or clock overlays, enable **Use custom frame rate** with **Maximum frame rate** set to `30` (or `15–20`), and consider enabling **Shutdown source when not visible** to save memory and battery.
* **Transparent Background Override**: If a page explicitly paints an opaque background color, override it in **Custom CSS** with `body { background-color: transparent !important; }`.
* **Cross-Origin Audio**: Cross-origin `<audio>`/`<video>` elements require the remote server to send valid CORS headers before WebView can capture their audio.

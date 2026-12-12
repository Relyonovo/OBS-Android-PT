# Camera & Screen Capture

This guide covers the three core built-in capture inputs on Android: **Screen Capture (MediaProjection)**, **Built-in Camera (Camera2)**, and **Nikon Webcam (Z Series)**.

## 1. Screen Capture (MediaProjection)

Ideal for mobile gaming streams and app demos, with built-in internal system audio capture.

![Android 14+ Single-App Screen Sharing Consent](../../images/fig11-screen-consent.webp)

* **Single App vs. Entire Screen**: On Android 14 and later, the system consent prompt lets you choose **Share one app** or **Share entire screen**. Sharing a single app keeps your launcher, notifications, and private messages hidden when switching apps, and OBS automatically adapts to orientation or window-size changes.
* **Capture Resolution & Fill Mode**: Keeping **`1080p cap (keep aspect, reduce memory bandwidth)`** is recommended; custom VirtualDisplay resolution, auto-crop black bars (rotation without restarting), and center-crop fill are also supported.
* **Capture Frame Rate & Live Negotiated FPS**: Supports `Auto (follow display & canvas)` and `Custom frame rate`. In Auto mode, Properties displays the live negotiated rate (e.g., `Auto (60 fps · display 120 Hz / canvas 60 fps)`).
* **Show Touch Cursor (System Show Taps)**: Displays global touch dots during tutorials or gameplay captures using Android's native **Show taps** layer:
  * Tap **Open "Show taps" in Developer Options** inside Properties to toggle it manually;
  * When `WRITE_SECURE_SETTINGS` is granted via ADB or Shizuku, OBS automatically enables Show taps when capture starts and restores the original state on stop.
* **Automatic capture backend**: OBS uses `AImageReader` to receive GPU buffers by default and switches to CPU capture if GPU capture keeps failing. The log records which backend is active and why it switched.
* **Transparency**: Screen capture automatically preserves transparent areas provided by Android. Backgrounds already composited by Android remain opaque.
* **System Audio**: Screen capture automatically adds internal system audio.

## 2. Built-in Camera (Camera2)

* **Camera and Lens**: Choose a front or rear lens from **Camera** in the source properties. New sources prefer a rear camera. The list shows available lens types, equivalent focal lengths, and logical multi-camera indicators.
* **Live Zoom Ratio**: Adjust **Zoom Ratio** in real time without interrupting capture; logical multi-camera phones automatically switch between ultra-wide, main, and telephoto lenses.
* **GPU Passthrough and High-Speed Capture**: **Use GPU Passthrough When Available** is enabled by default. Select a high-speed option under **Frame Rate** when your camera and resolution support it. OBS uses CPU conversion for color overrides, deinterlacing, async filters, or when GPU passthrough is unavailable.
* **Resolution and Frame Rate**: OBS prefers 1920×1080 at a fixed 30 fps by default. Choose a supported resolution and frame rate in the source properties. If the current capture path needs a compatible fallback, the capture status at the bottom shows the settings in use.
* **Rotation & Color Matrix**: Correct orientation using **Rotation** (90°/180°/270°), or switch between `Rec. 709` and `Rec. 601` if skin tones look shifted.
* **Background Policy**: Android requires apps to release camera hardware when backgrounded. OBS pauses the camera session automatically and resumes cleanly when you return to the foreground.

## 3. Nikon Webcam (Z Series Direct USB)

With a Nikon Z-series mirrorless camera, a single USB cable brings live view directly into OBS without an HDMI capture card:

1. Set the camera's USB mode to **MTP/PTP** and connect it to your phone or tablet.
2. Add **Nikon Webcam (Z Series)**, tap **Request USB Permission**, and confirm the Android USB prompt.
3. **Live View Resolution** supports `QVGA 320×240`, `VGA 640×480`, and `XGA 1024×768 (default cap)`, with **JPEG Quality (0–5)** to balance sharpness and USB bandwidth.
4. If OBS warns that the camera refused Live View, make sure the camera is not in menus/playback, has sufficient battery, is not overheating, and is not recording internally.

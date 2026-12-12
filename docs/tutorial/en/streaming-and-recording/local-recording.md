# Local Recording

OBS for Android writes recordings straight into shared storage through **MediaStore / SAF (Storage Access Framework)** using seekable file descriptors—requiring **no "All files access" permission** and **zero private temporary copies**.

![Recording Path and Hybrid MP4 Settings](../../images/fig07-settings-output-record.webp)

## 1. Recording Path

* **Default Folder**: `/storage/emulated/0/Movies/OBS` (visible under `Movies/OBS` in your file manager and automatically indexed in your gallery).
* **Custom Shared Folder (SAF)**: To save to `Download/obs` or external storage, tap **Browse** beside Recording Path, select the folder in Android's file picker, and confirm access to persist permission.

## 2. Recording Formats (In-Process Full Mux Support)

OBS for Android implements a native **in-process FFmpeg muxer**, unlocking desktop recording containers inside the Android sandbox without spawning external helper processes:

* **`Hybrid MP4 (.mp4)`** (Recommended): Written natively by `obs-outputs`, combining standard MP4 player compatibility with **crash and power-loss resilience**—even if your phone shuts off mid-recording, footage written up to that moment remains playable.
* **`Hybrid MOV (.mov)`**: Crash-safe container suited for editing workflows.
* **`MKV (.mkv)` / `FLV (.flv)` / `MP4 (.mp4)` / `MOV (.mov)` / `MPEG-TS (.ts)` / `HLS`**: Written directly via the in-process FFmpeg muxer; Advanced output mode also supports **Custom Output (FFmpeg)** and **Replay Buffer**.

## 3. Remux Recordings

To losslessly repackage `MKV`, `FLV`, or `TS` recordings into standard `MP4` files for mobile galleries and editors, open **`☰` → File (F) → Remux Recordings**:
* Fully integrated with Android **SAF (`content://` URIs)**, converting containers in seconds with zero re-encoding.

## 4. Recording Quality & Pausing

* **Same as stream**: Saves an exact local copy while streaming with zero extra encoding cost (**pause is unavailable** in this mode).
* **High Quality, Medium File Size** (`8 Mbps CBR` under MediaCodec) or **Indistinguishable Quality, Large File Size** (`12 Mbps CBR`): Best for standalone recordings and supports pausing/resuming mid-recording.
* **Auto-Record While Streaming**: Enable **Automatically record when streaming** under **Settings → General → Output**.

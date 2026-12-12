# Contributing

Contributions of code, documentation, and device compatibility reports are welcome in either English or Chinese!

## 1. Filing Issues

When reporting a bug, please include (**attaching logs is strongly recommended**):

1. **Device & version**: Device model, Android version, and APK version (shown in **About**).
2. **Steps & behavior**: How to reproduce and what went wrong (screenshots or recordings help).
3. **OBS log (strongly recommended)**: Export via **`☰` → Help (H) → Log Files** (use **Last Log** after a crash); strip any URLs containing stream keys/tokens or private paths before uploading.

## 2. Pull Requests

* **Target Branch**: Open pull requests against `main`, keeping changes focused and modular.
* **License Compliance**: All code contributions must be licensed under **GPL-2.0-or-later** with upstream headers intact and no GPLv2-incompatible dependencies.
* **Build Verification**: Test APK builds following [BUILDING.md](https://github.com/Keee7/OBS-for-Android/blob/main/BUILDING.md).
* **Keep the Repo Clean**: Never commit build outputs (`.apk`, intermediate `.so` binaries, build caches) or signing keystores (`.jks` / `.keystore`).

See [CONTRIBUTING.md](https://github.com/Keee7/OBS-for-Android/blob/main/CONTRIBUTING.md) in the repository root for complete guidelines.

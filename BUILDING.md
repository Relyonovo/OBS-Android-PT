# Building OBS for Android / 构建说明

[English](#english) | [简体中文](#简体中文)

---

<a name="english"></a>
## English

This guide describes how to build OBS for Android on Ubuntu / WSL, via GitHub Actions CI, and on native Windows.

* **Target Architecture**: `arm64-v8a`
* **API Level**: Minimum Android 10 (API 29), compile SDK 36 and target SDK 35
* **Default Package Name**: `com.obsproject.studio`

### Build Routes

| Route | Requirements | Output Artifact | Purpose |
| --- | --- | --- | --- |
| **GitHub Actions** | Hosted Ubuntu Runner | `obs-android-apk-<sha>` workflow artifact | Automated CI builds |
| **Ubuntu / WSL CI Build Script** | Ubuntu 24.04 (or WSL2) with the toolchain installed | APK located in `build-fe-arm64-v8a-ci/` | Build native dependencies and package the APK using the CI entry point |
| **WSL / Linux Existing Toolchain** | Configured NDK r30 & Qt 6.12.0 | `releases/OBS-Android-arm64-v8a-wsl-*.apk` | Local day-to-day incremental development |
| **Native Windows** | Windows 10/11 + MSYS2 + PowerShell | `releases/OBS-Android-arm64-obs-*.apk` | Native Windows cross-compilation & packaging |

### Toolchain Requirements

* **Android SDK**: Build-Tools `36.0.0`, Platform `android-36`, Platform-Tools (ADB)
* **Android NDK**: `r30` (30.0.16248370)
* **Qt**: `6.12.0` (Android arm64 package + matching host Qt with `androiddeployqt`)
* **Java**: JDK 21 (shared defaults in [scripts/toolchain-versions.env](scripts/toolchain-versions.env))
* **Build System**: CMake 3.31+ and Ninja
* **Gradle**: 9.5.1
* **Host Tools**: Python 3; MSYS2 (for compiling specific native dependencies on Windows)

Dependency versions are tracked in [deps-android/versions.sh](deps-android/versions.sh).

<a name="ci-toolchain-setup"></a>
### Ubuntu / WSL CI Build Script

On Ubuntu 24.04 or WSL2, first install the [Android SDK command-line tools](https://developer.android.com/tools/sdkmanager) under `$HOME/Android/Sdk/cmdline-tools/latest` and unpack [Gradle 9.5.1](https://gradle.org/releases/) under `$HOME/toolchain`. Adjust the paths below if installed elsewhere.

```sh
sudo apt-get update
sudo apt-get install -y 7zip ninja-build meson build-essential curl unzip zip ca-certificates \
  patch pkg-config dpkg-dev autoconf automake libtool nasm yasm python3-venv openjdk-21-jdk \
  libgl1-mesa-dev libegl1-mesa-dev libxkbcommon-dev

python3 -m venv "$HOME/.venvs/obs-android"
source "$HOME/.venvs/obs-android/bin/activate"
export JAVA_HOME=/usr/lib/jvm/java-21-openjdk-amd64
export ANDROID_SDK_ROOT="$HOME/Android/Sdk"
export QT_ROOT="$HOME/Qt"
export GRADLE_VERSION=9.5.1
export PATH="$HOME/toolchain/gradle-9.5.1/bin:$PATH"

python -m pip install 'cmake==3.31.6' aqtinstall
SDKMANAGER="$ANDROID_SDK_ROOT/cmdline-tools/latest/bin/sdkmanager"
"$SDKMANAGER" --sdk_root="$ANDROID_SDK_ROOT" --licenses
"$SDKMANAGER" --sdk_root="$ANDROID_SDK_ROOT" \
  "platform-tools" "platforms;android-36" "build-tools;36.0.0" "ndk;30.0.16248370"
aqt install-qt all_os android 6.12.0 android_arm64_v8a -O "$QT_ROOT"
aqt install-qt linux desktop 6.12.0 linux_gcc_64 -O "$QT_ROOT"
```

From the repository root, run the build with the configured environment. The script builds the native dependencies and packages the APK.

```sh
bash scripts/ci-build-android.sh
cat build-fe-arm64-v8a-ci/.final-apk-path
```

<a name="existing-toolchain"></a>
### WSL / Linux with an existing toolchain

Run the commands from the repository root. Point the variables at your installed Linux kits.

```sh
export ANDROID_SDK_ROOT="$HOME/Android/Sdk"
export NDK_ROOT="$ANDROID_SDK_ROOT/ndk/30.0.16248370"
export QT_DIR="$HOME/Qt/6.12.0"
export QT_HOST_PATH="$QT_DIR/gcc_64"
export JAVA_HOME=/usr/lib/jvm/java-21-openjdk-amd64
export GRADLE_BIN="$HOME/toolchain/gradle-9.5.1/bin"

bash deps-android/fetch.sh
NDK="$NDK_ROOT" bash deps-android/build.sh arm64-v8a
bash scripts/build-frontend-apk-wsl.sh
```

[scripts/build-frontend-apk-wsl.sh](scripts/build-frontend-apk-wsl.sh) accepts `[configure|build|all]` (defaults to `build`), `--skip-verify` (or `SKIP_VERIFY=1`, skips Gradle `lintVitalRelease` and post-build APK checks), `-j N` / `--jobs N` (or `JOBS=N`), and automatically enables `ccache` when found on `PATH` (`CCACHE_DIR` defaults to `$HOME/.ccache`; pass `--no-ccache` or `USE_CCACHE=0` to disable).

CMake, Ninja and the host tools must be on PATH. Install the `nlohmann_json` CMake package (3.11+) in the dependency prefix if it is missing. The automated build installs it for you. To refresh the AV1 software decoder in an older prefix, run `NDK="$NDK_ROOT" bash deps-android/build.sh arm64-v8a aom ffmpeg --clean` before packaging.

For HTTPS, SRT, RIST and DASH playback in Media Sources, install Meson on the host and refresh an older dependency prefix with `bash deps-android/fetch.sh` and `NDK="$NDK_ROOT" bash deps-android/build.sh arm64-v8a ffmpeg`. This builds FFmpeg with Mbed TLS, SRT, librist and libxml2.

For 10-bit x265 and AV1, rebuild an older prefix with `NDK="$NDK_ROOT" bash deps-android/build.sh arm64-v8a x265 aom ffmpeg`. The x265 archive includes both Main and Main10, and libaom enables high-bit-depth encoding and decoding.

### Native Windows Build

#### 1. Tool and Dependency Layout
The Windows build script [scripts/build-frontend-apk-windows.ps1](scripts/build-frontend-apk-windows.ps1) accepts `-ToolsRoot` (defaults to a `build-tools` directory adjacent to the repository) and honors `ANDROID_SDK_ROOT`, `ANDROID_NDK_ROOT` and `JAVA_HOME` when set:

```text
build-tools/
  android-sdk/                  # Contains platforms/android-36, build-tools/36.0.0, and optional ndk/30.0.16248370/
  ndk/android-ndk-r30/          # Fallback Windows NDK r30 layout if android-sdk/ndk/30.0.16248370 is absent
  Qt/6.12.0/android_arm64_v8a/  # Qt Android ARM64
  Qt/6.12.0/msvc2022_64/        # Host Qt with bin/androiddeployqt.exe
  jdk-21/                       # JDK 21 (or jdk-21.x; falls back to jdk-17*)
  gradle/gradle-9.5.1/          # Gradle
  cmake/cmake-3.31.6-windows-x86_64/
  ninja/                        # ninja.exe
  ccache/ccache.exe             # Optional compiler cache (or discovered via PATH)
  android-deps-ffmpeg8/arm64-v8a/       # Precompiled ARM64 native headers and libraries
```

The dependency prefix must include the full Android ARM64 dependency set and the `nlohmann_json` CMake package (3.11+). Use `-NativeDeps` to point at another prefix. If an older APK lacks the libaom AV1 decoder, rebuild both `aom` and `ffmpeg` with [the Windows dependency script](scripts/build-deps-windows.sh). The FFmpeg network dependencies are built with Meson and CMake from `mbedtls-3.6.4`, `srt-1.5.4`, `cJSON-1.7.19`, `librist-v0.2.11` and `libxml2-2.15.4` under `SOURCES_ROOT`. `deps-android/versions.sh` lists the source archives.

#### 2. Compiling and Packaging
Execute the build script in PowerShell:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build-frontend-apk-windows.ps1 -Action all -ToolsRoot D:/build-tools
```

* `-Action configure`: Toolchain discovery and CMake configuration check.
* `-Action build`: Native C/C++ compilation only.
* `-Action package`: Incremental native build, asset staging, Qt IME patching, Gradle packaging, 16 KB alignment and signing.
* `-Action all`: Executes the entire end-to-end pipeline. Output APK is placed in `releases/`.
* `-Jobs`: Parallel compilation jobs (defaults to CPU logical processor count).
* `-SkipVerify`: Optional switch for local iteration that skips Gradle `lintVitalRelease` and post-packaging verification checks (`apksigner`, `zipalign`, `verify-android-apk.py`, etc.).
* `ccache` is enabled automatically when `ccache` is found on `PATH` or at `<ToolsRoot>/ccache/ccache.exe` (`CCACHE_DIR` defaults to `<ToolsRoot>/ccache-cache`). Other toolchain defaults come from [scripts/toolchain-versions.env](scripts/toolchain-versions.env) and can be overridden via `-QtVersion`, `-GradleVersion`, or `-CompileSdkVersion`.

### Signing and Release Packaging

The Android APK CI builds and verifies WHIP by default. To enable WHIP in a manual Android CMake build, check out libdatachannel v0.24.2 with its submodules and set `OBS_ANDROID_LIBDATACHANNEL_SOURCE` to that checkout when configuring the Android build. Set `OPENSSL_ROOT_DIR` to the Android OpenSSL 3 static installation, with DTLS and SRTP enabled. The plugin links the WebRTC libraries statically and is included in the APK by the Android plugin staging step. Clear the CMake cache entry to build without WHIP.

The Windows script accepts `-DebugSigning` for local testing with the repository’s public development key. The WSL script uses that key when signing is needed. PR artifacts also use the public development key.

For release signing:
1. Configure the `OBS_ANDROID_SIGNING_CONFIG` environment variable or pass `-SigningConfigFile`.
2. The configuration file (JSON or key-value format) defines `ANDROID_KEYSTORE_BASE64`, `ANDROID_KEY_ALIAS`, `ANDROID_KEYSTORE_PASSWORD`, and `ANDROID_KEY_PASSWORD`.
3. Keystore passwords are securely passed to `apksigner` via process environment variables and are never logged or committed.

### Optional Windows application ID

Pass `-AntutuPackage` to stage the alternate application ID `com.antutu.ABenchMark` for a Windows test build. Android installs it separately from `com.obsproject.studio`. Java and JNI classes retain the `com.obsproject.studio` namespace.

---

<a name="简体中文"></a>
## 简体中文

本文档指导如何在 Ubuntu / WSL、GitHub Actions CI 以及原生 Windows 环境下编译 OBS for Android。

* **目标架构**：`arm64-v8a`
* **API 等级**：最低支持 Android 10 (API 29)，编译 SDK 36，目标 SDK 35
* **默认包名**：`com.obsproject.studio`

### 构建方式概览

| 构建途径 | 环境要求 | 输出产物 | 适用场景 |
| --- | --- | --- | --- |
| **GitHub Actions** | 托管 Ubuntu 运行器 | 工作流产物 `obs-android-apk-<sha>` | 持续集成与自动化流水线 |
| **Ubuntu / WSL CI 构建脚本** | Ubuntu 24.04（或 WSL2），已安装工具链 | `build-fe-arm64-v8a-ci/` 下的安装包 | 使用 CI 构建入口编译依赖并打包 APK |
| **WSL / Linux 本地现有工具链** | 已配置 NDK r30 与 Qt 6.12.0 | `releases/OBS-Android-arm64-v8a-wsl-*.apk` | 日常本地增量开发与调试 |
| **Windows 原生环境** | Windows 10/11 + MSYS2 + PowerShell | `releases/OBS-Android-arm64-obs-*.apk` | 原生 Windows 交叉编译与自动化打包 |

### 基础工具链要求

* **Android SDK**：Build-Tools `36.0.0`，Platform `android-36`，Platform-Tools (ADB)
* **Android NDK**：`r30` (30.0.16248370)
* **Qt**：`6.12.0` (Android arm64 预编译包 + 对应宿主工具，包含 `androiddeployqt`)
* **Java**：JDK 21（版本号统一定义在 [scripts/toolchain-versions.env](scripts/toolchain-versions.env)）
* **构建系统**：CMake 3.31+ 与 Ninja
* **Gradle**：9.5.1
* **宿主依赖库**：Python 3，MSYS2 环境（用于 Windows 下编译部分 C/C++ 原生依赖）

依赖版本的完整定义见 [deps-android/versions.sh](deps-android/versions.sh)。

### Ubuntu / WSL 快速构建

在 Ubuntu 24.04 或 WSL2 上，先按[工具链安装步骤](#ci-toolchain-setup)准备 JDK 21、CMake、Gradle 9.5.1、Android SDK（含 API 36、Build-Tools 36.0.0、ADB 和 NDK r30）以及 Qt 6.12.0 的宿主和 arm64 套件。按安装位置设置 `JAVA_HOME`、`ANDROID_SDK_ROOT`、`QT_ROOT` 和 `PATH`。

在同一终端进入仓库根目录。脚本会编译原生依赖并打包 APK。

```sh
bash scripts/ci-build-android.sh
cat build-fe-arm64-v8a-ci/.final-apk-path
```

### WSL / Linux 已有工具链

按 [已有工具链命令](#existing-toolchain) 设置 SDK、NDK、Qt、JDK 和 Gradle 路径。先构建 `deps-android/prebuilt/arm64-v8a/` 依赖前缀，再运行 WSL 打包脚本。[scripts/build-frontend-apk-wsl.sh](scripts/build-frontend-apk-wsl.sh) 支持 `[configure|build|all]`（默认 `build`）、`--skip-verify`（或 `SKIP_VERIFY=1`，跳过 `lintVitalRelease` 与打包后 APK 校验）、`-j N` / `--jobs N`（或 `JOBS=N`），并在 `PATH` 存在 `ccache` 时自动启用编译缓存（`CCACHE_DIR` 默认 `$HOME/.ccache`，可用 `--no-ccache` 或 `USE_CCACHE=0` 关闭）。

若前缀缺少 `nlohmann_json` CMake 包，需先安装 3.11 或更新版本。自动化脚本会安装该依赖。旧前缀需要同时重编 AOM 和 FFmpeg 才能加入 AV1 软解。

如需为旧依赖前缀补齐媒体源的 HTTPS、SRT、RIST 和 DASH 拉流支持，先在构建主机安装 Meson，再运行 `bash deps-android/fetch.sh` 和 `NDK="$NDK_ROOT" bash deps-android/build.sh arm64-v8a ffmpeg`。构建 FFmpeg 时会一并构建 Mbed TLS、SRT、librist 和 libxml2。

旧依赖前缀可运行 `NDK="$NDK_ROOT" bash deps-android/build.sh arm64-v8a x265 aom ffmpeg` 加入 10-bit 软件编码。x265 静态库包含 Main 和 Main10，libaom 启用高位深编码和解码。

### Windows 环境原生构建

#### 1. 工具与依赖目录结构
Windows 构建脚本 [scripts/build-frontend-apk-windows.ps1](scripts/build-frontend-apk-windows.ps1) 接受 `-ToolsRoot` 参数（默认为同级或指定路径下的 `build-tools` 目录），并优先读取已设置的 `ANDROID_SDK_ROOT`、`ANDROID_NDK_ROOT` 与 `JAVA_HOME` 环境变量：

```text
build-tools/
  android-sdk/                  # 包含 platforms/android-36、build-tools/36.0.0 与可选 ndk/30.0.16248370/
  ndk/android-ndk-r30/          # 若未安装 android-sdk/ndk/30.0.16248370，兼容回退到旧版 NDK 目录
  Qt/6.12.0/android_arm64_v8a/  # Qt Android ARM64
  Qt/6.12.0/msvc2022_64/        # Qt 宿主工具 (含 androiddeployqt.exe)
  jdk-21/                       # JDK 21（或 jdk-21.x；兼容回退到 jdk-17*）
  gradle/gradle-9.5.1/          # Gradle
  cmake/cmake-3.31.6-windows-x86_64/
  ninja/                        # ninja.exe
  ccache/ccache.exe             # 可选编译缓存（也可从 PATH 自动探测）
  android-deps-ffmpeg8/arm64-v8a/       # 预编译好的 ARM64 原生头文件与库
```

依赖前缀须包含完整的 Android ARM64 依赖与 `nlohmann_json` CMake 包（3.11 或更新版本）。可用 `-NativeDeps` 指定其他前缀。旧包缺少 libaom AV1 软解时，使用 [Windows 依赖脚本](scripts/build-deps-windows.sh) 同时重编 `aom` 与 `ffmpeg`。FFmpeg 的网络依赖经由 Meson 和 CMake 构建，需要 `SOURCES_ROOT` 下的 `mbedtls-3.6.4`、`srt-1.5.4`、`cJSON-1.7.19`、`librist-v0.2.11` 和 `libxml2-2.15.4` 源码目录。源码包见 `deps-android/versions.sh`。

#### 2. 编译与打包
在 PowerShell 中执行构建命令：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build-frontend-apk-windows.ps1 -Action all -ToolsRoot D:/build-tools
```

* `-Action configure`：仅进行工具链探测与 CMake 配置检查；
* `-Action build`：仅执行 C/C++ 原生模块编译；
* `-Action package`：增量编译、资源暂存、Qt 补丁、Gradle 打包、16 KB 对齐与签名；
* `-Action all`：一键执行完整流程。最终安装包输出至 `releases/` 目录；
* `-Jobs`：指定并行编译线程数（默认使用逻辑 CPU 核心数）；
* `-SkipVerify`：可选开关，用于本地快速迭代，跳过 Gradle `lintVitalRelease` 与打包后的校验（`apksigner`、`zipalign`、`verify-android-apk.py` 等）；
* `ccache`：在 `PATH` 或 `<ToolsRoot>/ccache/ccache.exe` 存在时自动启用（`CCACHE_DIR` 默认 `<ToolsRoot>/ccache-cache`）。其余工具链默认版本来自 [scripts/toolchain-versions.env](scripts/toolchain-versions.env)，必要时可通过 `-QtVersion`、`-GradleVersion`、`-CompileSdkVersion` 覆盖。

### 签名与发布配置

Windows 测试包可用 `-DebugSigning` 选择仓库公开开发密钥。WSL 脚本在需要签名时使用该密钥，PR 构建也使用公开开发签名。

若需进行正式发布签名：
1. 配置环境变量 `OBS_ANDROID_SIGNING_CONFIG` 或通过参数 `-SigningConfigFile` 指定外部签名配置文件；
2. 配置文件可为 JSON 或键值对格式，包含 `ANDROID_KEYSTORE_BASE64`、`ANDROID_KEY_ALIAS`、`ANDROID_KEYSTORE_PASSWORD`、`ANDROID_KEY_PASSWORD`；
3. 签名过程安全调用 `apksigner`，密钥信息不会记录在日志或提交至仓库。

### Windows 可选应用 ID

Windows 测试构建可通过 `-AntutuPackage` 将暂存的应用 ID 切换为 `com.antutu.ABenchMark`。Android 将其作为独立应用安装。Java/JNI 命名空间仍为 `com.obsproject.studio`。

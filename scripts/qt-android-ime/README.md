# Qt Android Runtime Patches / Qt Android 运行时补丁说明

[English](#english) | [简体中文](#简体中文)

---

<a name="english"></a>
## English

This directory contains targeted `.patch` files for Qt Android runtime Java components, applied on top of the pinned Qt 6.12.0 `qtbase` source tree:
* `qt-6.12.0-ime.patch`: patches [`QtInputDelegate.java`](https://github.com/qt/qtbase/blob/v6.12.0/src/android/jar/src/org/qtproject/qt/android/QtInputDelegate.java)
* `qt-6.12.0-root-layout.patch`: patches [`QtRootLayout.java`](https://github.com/qt/qtbase/blob/v6.12.0/src/android/jar/src/org/qtproject/qt/android/QtRootLayout.java)
* `qt-6.12.0-window-insets.patch`: patches [`QtWindowInsetsController.java`](https://github.com/qt/qtbase/blob/v6.12.0/src/android/jar/src/org/qtproject/qt/android/QtWindowInsetsController.java)

### Key Modifications

1. **`QtInputDelegate` Redundant Show Suppression**:
   * Skips redundant Android 11+ `InsetsController.show(ime)` requests when the IME is confirmed visible, focus generation matches, and input hints have not changed.
   * Tracks edit-view popup ownership and automatically dismisses cursor handles when views detach or dialogs close.
2. **`QtRootLayout` Geometry Synchronization**:
   * Registers a Qt application-state listener and synchronizes current attached root dimensions to Qt once native integration is fully initialized, resolving startup layout mismatch issues in split-screen and floating window modes.
3. **`QtWindowInsetsController` Phone Landscape Status Bar**:
   * Hides the status bar on landscape phones outside Android multi-window mode. The navigation bar stays visible and a swipe down from the top temporarily reveals the status bar.

### Usage Example

```sh
python scripts/qt-android-ime/patch-qt-android-jar.py \
  --qt-version 6.12.0 --jar "$QT/android_arm64_v8a/jar/Qt6Android.jar" \
  --qtbase-src "$BUILD/_deps/obs_qtbase_android-src" \
  --android-jar "$ANDROID_SDK_ROOT/platforms/android-36/android.jar" \
  --javac "$JAVA_HOME/bin/javac" --output "$BUILD/Qt6Android-patched.jar"
```

The patched jar replaces the staged `libs/Qt6Android.jar` before invoking Gradle during packaging. The installed Qt SDK jar remains untouched.

The Android build also compiles the Qt 6.12.0 platform plugin from a SHA-256-pinned source archive with three targeted patches under `android-platform/`:
* `qt-6.12.0-accessibility.patch`: keeps the Qt accessibility bridge enabled and bounds queries that would otherwise block Android's UI thread during EGL window creation. [Upstream Qt bug](https://bugreports.qt.io/browse/QTBUG-140674)
* `qt-6.12.0-backingstore.patch`: enables partial-damage RHI backingstore updates on Android.
* `qt-6.12.0-deadlock-protector.patch`: replaces blocking `AndroidDeadlockProtector` + `Qt::BlockingQueuedConnection` calls in `QAndroidInputContext::runOnQtThread()`, `QAndroidPlatformDrag::handleDragEvent()`, and `handleLocationChanged` with bounded queued dispatch so IME/drag callbacks on the Android UI thread never trigger `eglSurface()` `qFatal` aborts or UI↔Qt deadlocks.

Packaging replaces the staged plugin alongside the jar, and `verify-runtime-apk.py` checks that every runtime patch marker is present in the final APK.

Set `OBS_ANDROID_IME_DIAGNOSTICS=1` or start OBS with `--android-ime-diagnostics` to log focus and cursor geometry without recording typed text.

---

<a name="简体中文"></a>
## 简体中文

本目录包含针对 Qt 6.12.0 Android 运行时 Java 组件的专用 `.patch` 补丁，构建时会自动应用到 SHA-256 校验过的 `qtbase` 源码树上：
* `qt-6.12.0-ime.patch`：修补 [`QtInputDelegate.java`](https://github.com/qt/qtbase/blob/v6.12.0/src/android/jar/src/org/qtproject/qt/android/QtInputDelegate.java)；
* `qt-6.12.0-root-layout.patch`：修补 [`QtRootLayout.java`](https://github.com/qt/qtbase/blob/v6.12.0/src/android/jar/src/org/qtproject/qt/android/QtRootLayout.java)；
* `qt-6.12.0-window-insets.patch`：修补 [`QtWindowInsetsController.java`](https://github.com/qt/qtbase/blob/v6.12.0/src/android/jar/src/org/qtproject/qt/android/QtWindowInsetsController.java)。

### 核心修改点

1. **`QtInputDelegate` 多余弹起请求拦截**：
   * 在 Android 11+ 环境下，当软键盘已被系统确认为可见、当前编辑框焦点与输入选项未变时，跳过多余的 `InsetsController.show(ime)` 调用；
   * 准确跟踪手柄所有权视图，在失焦、对话框关闭或视图解绑时自动清理光标手柄，避免残影。
2. **`QtRootLayout` 根布局尺寸同步**：
   * 注册应用状态监听器，在原生初始化完成后主动读取当前实际附加的非零根布局尺寸并上报给 Qt，解决系统分屏与小窗冷启动时的初始几何错位问题。
3. **`QtWindowInsetsController` 手机横屏状态栏**
   * 手机横屏且未进入分屏或小窗时隐藏状态栏，保留底部导航栏。从屏幕顶部下滑可临时呼出状态栏。

### 打包应用流程

```sh
python scripts/qt-android-ime/patch-qt-android-jar.py \
  --qt-version 6.12.0 --jar "$QT/android_arm64_v8a/jar/Qt6Android.jar" \
  --qtbase-src "$BUILD/_deps/obs_qtbase_android-src" \
  --android-jar "$ANDROID_SDK_ROOT/platforms/android-36/android.jar" \
  --javac "$JAVA_HOME/bin/javac" --output "$BUILD/Qt6Android-patched.jar"
```

构建脚本在执行 Gradle 打包前，会自动生成已修补的 Jar 包并替换暂存目录下的 `libs/Qt6Android.jar`，本机安装的原生 Qt SDK 目录不会被修改。

Android 构建也会从校验过 SHA-256 的源码包编译 Qt 6.12.0 平台插件，并应用 `android-platform/` 下的三份补丁：
* `qt-6.12.0-accessibility.patch`：保留 Qt 无障碍功能，并为 EGL 创建期间可能阻塞 Android 界面线程的查询设置等待上限。[Qt 上游问题](https://bugreports.qt.io/browse/QTBUG-140674)
* `qt-6.12.0-backingstore.patch`：为 Android RHI 后端启用局部脏区更新。
* `qt-6.12.0-deadlock-protector.patch`：将 `QAndroidInputContext::runOnQtThread()`、`QAndroidPlatformDrag::handleDragEvent()` 与 `handleLocationChanged` 中的 `AndroidDeadlockProtector` + 无界 `BlockingQueuedConnection` 替换为有界队列派发，避免软键盘或拖拽回调与 `eglSurface()` 撞锁触发 `qFatal` 闪退或 UI/Qt 线程互锁。

打包时会一并替换暂存的插件，并由 `verify-runtime-apk.py` 核验所有运行时补丁标记均已打入最终 APK。

设置 `OBS_ANDROID_IME_DIAGNOSTICS=1` 或用 `--android-ime-diagnostics` 启动 OBS，可记录焦点和光标位置，日志不含输入的文字。

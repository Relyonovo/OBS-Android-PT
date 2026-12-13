cmake_minimum_required(VERSION 3.28...3.30)

if(NOT TARGET libobs)
  message(FATAL_ERROR "OBS Core modules require 'libobs' target.")
endif()

option(ENABLE_CORE_MODULES "Enable building OBS Core Modules" ON)
set_property(GLOBAL PROPERTY ENABLE_PLUGINS ${ENABLE_CORE_MODULES})

# FIXME: Remove with OBS 34.0.0
if(DEFINED ENABLE_PLUGINS)
  message(DEPRECATION "The ENABLE_PLUGINS cache variable is deprecated, use 'ENABLE_CORE_MODULES' instead")
  set(ENABLE_CORE_MODULES ${ENABLE_PLUGINS})
endif()

if(NOT ENABLE_CORE_MODULES)
  set_property(GLOBAL APPEND PROPERTY OBS_FEATURES_DISABLED "Core Modules")
  set_obs_core_modules()
  return()
endif()

set_property(GLOBAL APPEND PROPERTY OBS_FEATURES_ENABLED "Core Modules")

if(OS_ANDROID)
  # 移植期白名单：下面那批 add_obs_plugin() 大多没写 PLATFORMS 门禁，一旦
  # ENABLE_PLUGINS=ON 就会被无条件加进来（obs-ffmpeg / text-freetype2 / rtmp-services /
  # obs-outputs … 都还没移植），所以在这里提前 return，只放行当前阶段需要的少数几个：
  #   image-source     —— 阶段 1 第 5 项要的 color source（libobs 内部没有颜色源）
  #   obs-x264         —— 阶段 1 里程碑要的"x264 编码一帧"
  #   obs-encode-sink  —— 只有 obs_output 才会去 obs_encoder_start()（该符号不在
  #                       libobs 的 .dynsym 里），所以编码验证需要一个视频专用 sink
  #   android-audio    —— 阶段 2 第 1 项：AAudio 采集源（内置麦克风/有线耳机）
  #   android-capture  —— 基于 libusb 的 UVC 摄像头采集源
  #   android-camera   —— P-17：内置摄像头采集源（Camera2 NDK，纯 native 取流，不需要 Java 侧
  #                       相机代码；只有"CAMERA 权限问得到吗"这一格走 libobs 的相机总线，
  #                       注册方是前端 OBSAndroidPermissions.cpp）。依赖实测（b93 arm64，尺子见
  #                       .qoder/p17b-verify.sh）：只链 OBS::libobs + 裸名 camera2ndk，包内
  #                       android-camera.so 的 DT_NEEDED 恰为 liblibobs/libcamera2ndk/libm/libdl/libc
  #                       五项 —— camera2ndk 是 NDK 桩库，运行时由 linker 从系统分区取真身，
  #                       所以 APK 里不多一枚 .so，打包账不变。28 条 UNDEF 里 OBS 域**未解析 0 条**
  #                       （"等 dlopen 才炸"那类坑静态排掉），Camera2 侧 7 条 ACameraManager_*/
  #                       ACameraMetadata_* 由桩库提供；装载清单 android-plugin-modules.h 已含 "android-camera"。
  #   android-screen   —— P-18：屏幕采集源（MediaProjection）。依赖面与相机同一档：只链 OBS::libobs
  #                       + 裸名 mediandk（AImageReader_* / AImage_* 都在 libmediandk.so 那枚桩库里，
  #                       运行时由 linker 从系统分区取真身，APK 里不多一枚 .so）。
  #                       **不链 android**：这一路确实要用 ANativeWindow_toSurface，但那一步在
  #                       前端 OBSAndroidPermissions.cpp（前端本来就 link libandroid）—— 插件只把
  #                       AImageReader_getWindow 拿到的指针当不透明 void* 递过总线。
  #                       装载清单不需要在本文件之外再改一处：SAFE_MODULES 是 cmake 全局属性
  #                       OBS_MODULES_ENABLED 拼出来的（frontend/CMakeLists.txt:125-127），
  #                       而 obs_add_safe_module / obs_add_core_module 读的就是它
  #                       （frontend/widgets/OBSBasic.cpp:225-259）⇒ 下面这一行同时进构建、
  #                       进白名单、进核心装载清单，三处一本账，不会漏一处。
  #   obs-transitions  —— 阶段 4 P-1：InitDefaultTransitions 需要的转场源（含 fade/slide/
  #                       swipe/luma_wipe/stinger）。它只链 OBS::libobs，但 .so 之外的
  #                       data/*.effect 必须随 APK 走"Qt 资源 → 私有目录"那条路才找得到
  #                       （obs_module_file 拼的是 module->data_path，PackageManager 不会
  #                       把非 .so 文件解到 nativeLibraryDir），配套改动见
  #                       frontend/cmake/os-android.cmake 的 obsplugindata 与
  #                       OBSBasic.cpp 的 AddExtraModulePaths
  #   obs-filters      —— 阶段 4 P-1：视频/音频滤镜集（色彩校正、缩放、裁剪、增益、压缩器…），
  #                       源右键菜单里的"滤镜"只有装载它之后才有内容。依赖面实测很窄：只链
  #                       OBS::libobs，外加 cmake/speexdsp.cmake 的 find_package(Libspeexdsp REQUIRED)
  #                       与 cmake/rnnoise.cmake 的 Librnnoise —— 两个 .a 在
  #                       deps-android/prebuilt/<abi>/lib 里都已存在（libspeexdsp.a / librnnoise.a），
  #                       所以不需要额外裁剪。注意它同时也是 P-6 的前置：画面要过滤镜再进编码器。
  #   text-freetype2   —— 阶段 4 P-1：Freetype2 文本源。CMake 侧零裁剪（find_package(Freetype)
  #                       由 deps-android 的 include/freetype2 + libfreetype.a 满足；Fontconfig
  #                       只在 Linux/FreeBSD/OpenBSD 分支才 find_package，Android 不碰，正是决策 10
  #                       "不移植 fontconfig"的落点）。真正的坑在源文件：target_sources 里四个
  #                       find-font* 的 PLATFORM_ID 门禁没有 Android 一档，直接放开会得到一个
  #                       get_font_path/load_os_font_list/free_os_font_list 全未定义的 .so，
  #                       dlopen 时才炸 —— 所以新增 find-font-android.c（扫 /system/fonts 等三个目录
  #                       + 内置兜底家族，匹配算法沿用 find-font.c）。实测 libfreetype.a 除 bionic
  #                       libc 外无外部符号（自带 gzip、不依赖 png/bz2/brotli）。
  # 后续阶段按需要在下面逐条放开，别一次全开。
  add_subdirectory(image-source)
  add_subdirectory(obs-x264)
  add_subdirectory(obs-encode-sink)
  add_subdirectory(android-common)
  add_subdirectory(android-audio)
  add_subdirectory(android-capture)
  add_subdirectory(android-camera)
  add_subdirectory(android-screen)
  #   android-fcl-capture —— 「FCL 游戏源」：接收 FCL（fork 构建，包名 com.tungsten.fcl.debug）
  #                       在 eglSwapBuffers 前送来的 RGBA 帧（TCP 127.0.0.1:39187）。
  #                       客户端送帧路线，帧不进系统合成器；只链 OBS::libobs + log。
  add_subdirectory(android-fcl-capture)
  add_subdirectory(android-mediacodec)
  add_subdirectory(android-browser)
  #   nikon-source     —— Nikon Webcam 采集源（Z 系列，自实现 PTP/MTP 客户端经 libusb 拉
  #                       Live View JPEG，turbojpeg 解 BGRA 推异步帧）。依赖面与 android-capture
  #                       同一档：静态链 deps 的 libusb-1.0.a + libturbojpeg.a，不链 libandroid，
  #                       APK 里不多一枚 .so；本行同时进构建、白名单与核心装载清单。
  add_subdirectory(nikon-source)
  add_subdirectory(android-ndi)
  add_subdirectory(obs-transitions)
  add_subdirectory(obs-filters)
  add_subdirectory(text-freetype2)
  add_subdirectory(frontend-tools)
  #   rtmp-services    —— 阶段 4 P-2：注册 rtmp_common / rtmp_custom 两个服务源类型。
  #                       现已在 Android 上开启 ENABLE_SERVICE_UPDATES=ON 并直接链接
  #                       OBS::file-updater（libcurl/mbedTLS + curl-helper.h 自动挂载 Android 系统
  #                       CA 信任目录 /apex/com.android.conscrypt/cacerts 或 /system/etc/security/cacerts），
  #                       同时保留随包 data/services.json 作为离线与首次启动兜底。
  add_subdirectory(rtmp-services)
  #   obs-outputs      —— 阶段 4 P-5：核心输出集。`obs_module_load()` 注册 5 个输出
  #                       rtmp_output / null_output / flv_output / mp4_output / mov_output
  #                       （`plugins/obs-outputs/obs-outputs.c:58-62`）。它是两件事的前置：
  #                       ① rtmp-services 的服务下拉要"协议可用"才放行条目，RTMP 协议的注册者
  #                          就是这里（P-2 实测 83 条 JSON 全被闸门滤空、闸门放行=0）；
  #                       ② 录制走原生容器 muxer（mp4/flv/mov 全在插件内），**不碰** obs-ffmpeg-mux
  #                          子进程那条路（决策 8：Android 上 fork+exec 起不了伴生进程）。
  #                       依赖面实测：MbedTLS 3 + ZLIB + jansson 三个 find_package 都能由
  #                       deps-android/prebuilt/<abi> 满足（MbedTLS::mbedtls 目标在
  #                       lib/cmake/MbedTLS 里导出，连带 mbedcrypto/mbedx509/everest/p256m），
  #                       外加三个共享 OBJECT 目标 happy-eyeballs / opts-parser / bpm（无平台门禁）。
  #                       Windows 专属的那份 `rtmp-windows.c` 整文件包在 `#ifdef _WIN32` 里，
  #                       无条件加进 target_sources 也编成空 TU，不用裁。
  add_subdirectory(obs-outputs)
  #   obs-ffmpeg       —— 阶段 4 P-6：FFmpeg 系的源/输出/编码器。进白名单的真正理由是**音频**：
  #                       `aac_encoder_info`（id = ffmpeg_aac）在 obs_module_load() 里无条件注册
  #                       （plugins/obs-ffmpeg/obs-ffmpeg-audio-encoders.c:466）。libobs 自己不带
  #                       任何音频编码器实现 ⇒ 没有这个插件就选不到 aac，
  #                       SimpleOutput.cpp:206 会先 throw，
  #                       录制/推流一个输出对象都建不出来；设置对话框那支空了的"音频编码器"下拉
  #                       （OBSBasicSettings.cpp:5004）导致"确定"永远弹 CodecMissingOnExit（P-4 实测）
  #                       也是同一件事。顺带带来 ffmpeg_source（媒体文件源）与
  #                       ffmpeg_output/ffmpeg_muxer/ffmpeg_mpegts_muxer/ffmpeg_hls_muxer/replay_buffer。
  #                       CMake 侧说明（见 plugins/obs-ffmpeg/CMakeLists.txt）：
  #                       ①OS_ANDROID 已开启 ENABLE_NEW_MPEGTS_OUTPUT=ON，由 android-deps-main
  #                          里的 libsrt.a / librist.a 提供原生 SRT / RIST 进程内推流，并附带
  #                          android-srt-lifecycle.c 管理 Android 侧 SRT 生命周期。
  #                       ②不 add_subdirectory(ffmpeg-mux)（决策 8：Android 上 fork+exec 起不了
  #                          伴生可执行文件）。没有任何 target 链 OBS::ffmpeg-mux，所以跳过这个
  #                          INTERFACE 目标不会重演 rtmp-services 丢传递依赖的坑。
  #                       ③补链 log/android/mediandk 再加 -Wl,--exclude-libs,ALL：FFmpeg 在
  #                          deps-android 里是**静态** .a（libobs 靠 libobs/cmake/os-android.cmake
  #                          的同一对措施），其 x86/arm 汇编用 adrp+add 引用内部数据表，
  #                          不 exclude 会在链接期炸 R_AARCH64_ADR_PREL_PG_HI21 重定位。
  #                       源码侧一处：obs-ffmpeg.c 的 VAAPI 门禁补 !defined(__ANDROID__)。
  #                       已知代价：ffmpeg_muxer 照样注册，但它一 start 就要拉起 obs-ffmpeg-mux
  #                       子进程 ⇒ 在 Android 上必失败，所以录制必须走 obs-outputs 的原生容器
  #                       （P-5 已闭环），设置里那 7 个只有 ffmpeg muxer 才支持的封装格式
  #                       （mkv/flv/mov/mpegts/hls…）在 Android 上仍不可选 —— 归 P-6 前端清单。
  add_subdirectory(obs-ffmpeg)
  add_subdirectory(obs-libfdk)

  set(OBS_ANDROID_LIBDATACHANNEL_SOURCE "$ENV{OBS_ANDROID_LIBDATACHANNEL_SOURCE}" CACHE PATH
    "Android WHIP dependency: libdatachannel checkout with its submodules")
  if(OBS_ANDROID_LIBDATACHANNEL_SOURCE)
    add_subdirectory(obs-webrtc)
  endif()

  option(ENABLE_WEBSOCKET "Enable building OBS with websocket plugin" ON)
  set(OBS_ANDROID_WEBSOCKET_SOURCE "$ENV{OBS_ANDROID_WEBSOCKET_SOURCE}" CACHE PATH
    "Android obs-websocket plugin source checkout")
  set(OBS_ANDROID_WEBSOCKET_DEPS_DIR "$ENV{OBS_ANDROID_WEBSOCKET_DEPS_DIR}" CACHE PATH
    "Android obs-websocket dependencies root (json, asio, websocketpp, qrcodegencpp)")
  if(NOT OBS_ANDROID_WEBSOCKET_SOURCE AND NOT "$ENV{OBS_ANDROID_WEBSOCKET_SOURCE}" STREQUAL "")
    set(OBS_ANDROID_WEBSOCKET_SOURCE "$ENV{OBS_ANDROID_WEBSOCKET_SOURCE}" CACHE PATH
      "Android obs-websocket plugin source checkout" FORCE)
  endif()
  if(NOT OBS_ANDROID_WEBSOCKET_DEPS_DIR AND NOT "$ENV{OBS_ANDROID_WEBSOCKET_DEPS_DIR}" STREQUAL "")
    set(OBS_ANDROID_WEBSOCKET_DEPS_DIR "$ENV{OBS_ANDROID_WEBSOCKET_DEPS_DIR}" CACHE PATH
      "Android obs-websocket dependencies root (json, asio, websocketpp, qrcodegencpp)" FORCE)
  endif()
  if(ENABLE_WEBSOCKET)
    if(NOT OBS_ANDROID_WEBSOCKET_SOURCE OR NOT EXISTS "${OBS_ANDROID_WEBSOCKET_SOURCE}/CMakeLists.txt")
      message(FATAL_ERROR
        "ENABLE_WEBSOCKET=ON on Android requires OBS_ANDROID_WEBSOCKET_SOURCE pointing to a valid "
        "obs-websocket checkout (missing: '${OBS_ANDROID_WEBSOCKET_SOURCE}/CMakeLists.txt'). "
        "Pass -DENABLE_WEBSOCKET=OFF to disable.")
    endif()
    if(OBS_ANDROID_WEBSOCKET_DEPS_DIR)
      set(_ws_cmake_dir "${CMAKE_CURRENT_BINARY_DIR}/obs-websocket-cmake")
      file(MAKE_DIRECTORY "${_ws_cmake_dir}")
      set(Asio_INCLUDE_DIR "${OBS_ANDROID_WEBSOCKET_DEPS_DIR}/asio/asio/include" CACHE PATH "" FORCE)
      set(Websocketpp_INCLUDE_DIR "${OBS_ANDROID_WEBSOCKET_DEPS_DIR}/websocketpp" CACHE PATH "" FORCE)
      if(NOT TARGET nlohmann_json::nlohmann_json
         AND EXISTS "${OBS_ANDROID_WEBSOCKET_DEPS_DIR}/json/single_include/nlohmann/json.hpp")
        add_library(obs_android_nlohmann_json INTERFACE)
        target_include_directories(obs_android_nlohmann_json INTERFACE
          "${OBS_ANDROID_WEBSOCKET_DEPS_DIR}/json/single_include")
        add_library(nlohmann_json::nlohmann_json ALIAS obs_android_nlohmann_json)
        file(WRITE "${_ws_cmake_dir}/nlohmann_jsonConfig.cmake" "set(nlohmann_json_FOUND TRUE)\n")
        file(WRITE "${_ws_cmake_dir}/nlohmann_jsonConfigVersion.cmake"
          "set(PACKAGE_VERSION \"3.11.3\")\nset(PACKAGE_VERSION_COMPATIBLE TRUE)\n")
        set(nlohmann_json_DIR "${_ws_cmake_dir}" CACHE PATH "" FORCE)
      endif()
      if(NOT TARGET qrcodegencpp::qrcodegencpp
         AND EXISTS "${OBS_ANDROID_WEBSOCKET_DEPS_DIR}/qrcodegencpp/cpp/qrcodegen.cpp")
        add_library(obs_android_qrcodegencpp STATIC
          "${OBS_ANDROID_WEBSOCKET_DEPS_DIR}/qrcodegencpp/cpp/qrcodegen.cpp")
        set_target_properties(obs_android_qrcodegencpp PROPERTIES POSITION_INDEPENDENT_CODE ON)
        target_include_directories(obs_android_qrcodegencpp PUBLIC
          "${OBS_ANDROID_WEBSOCKET_DEPS_DIR}/qrcodegencpp/cpp")
        add_library(qrcodegencpp::qrcodegencpp ALIAS obs_android_qrcodegencpp)
        file(WRITE "${_ws_cmake_dir}/qrcodegencppConfig.cmake" "set(qrcodegencpp_FOUND TRUE)\n")
        set(qrcodegencpp_DIR "${_ws_cmake_dir}" CACHE PATH "" FORCE)
      endif()
    endif()
    add_subdirectory("${OBS_ANDROID_WEBSOCKET_SOURCE}" obs-websocket)
  endif()

  # 可选采集插件不进 core 清单：core 模块会被 PluginManager 跳过（不进插件管理器）、
  # 且不受用户 disabled 配置影响；而 android-* / nikon 这些是可选项，应该让用户看到并
  # 能禁用。剔出后由 PluginModuleLoader_Android.cpp 以 PLUGIN 装载 → 出现在管理器里。
  # 必须在 add_subdirectory() 之后做：target_install_resources() 是在那期间按"是否在
  # OBS_MODULES_ENABLED 里"决定插件数据放 share/obs/obs-plugins/<模块> 的。
  get_property(_android_noncore_modules GLOBAL PROPERTY OBS_MODULES_ENABLED)
  # 完整清单另存一份：frontend/cmake/os-android.cmake 要用它收集**插件数据**资源
  # （可选插件虽不进 core，但它们的 data/ 仍必须打进 APK）。
  set_property(GLOBAL PROPERTY OBS_ANDROID_ALL_MODULES ${_android_noncore_modules})
  list(REMOVE_ITEM _android_noncore_modules android-audio android-camera android-capture android-screen nikon-source obslua)
  set_property(GLOBAL PROPERTY OBS_MODULES_ENABLED ${_android_noncore_modules})
  # OBS 33.0 起 obs-core-modules.c 由 set_obs_core_modules() 用 configure_file 生成到 libobs 的
  # binary 目录，而 libobs/cmake/obs-core-modules.cmake:4 的 target_sources 引用的是相对名
  # obs-core-modules.c —— 不生成就在 Generate 阶段报 "Cannot find source file: obs-core-modules.c"。
  # 上游在文件末尾（:259）调用它，本分支提前 return 会跳过，因此这里补一次。
  set_obs_core_modules()
  return()
endif()

macro(check_obs_browser)
  if((OS_WINDOWS AND CMAKE_VS_PLATFORM_NAME MATCHES "(ARM64|x64)") OR OS_MACOS OR OS_LINUX)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/obs-browser/CMakeLists.txt")
      message(FATAL_ERROR "Required submodule 'obs-browser' not available.")
    else()
      add_core_module(obs-browser)
    endif()
  else()
    add_custom_target(obs-browser)
    target_disable(obs-browser)
  endif()
endmacro()

macro(check_obs_websocket)
  if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/obs-websocket/CMakeLists.txt")
    message(FATAL_ERROR "Required submodule 'obs-websocket' not available.")
  else()
    add_core_module(obs-websocket)
  endif()
endmacro()

# Add plugins in alphabetical order to retain order in IDE projects
add_core_module(
    aja
    PLATFORMS WINDOWS MACOS LINUX
    WITH_MESSAGE
)
add_core_module(aja-output-ui PLATFORMS WINDOWS MACOS LINUX WITH_MESSAGE)
add_core_module(coreaudio-encoder PLATFORMS WINDOWS MACOS)
add_core_module(
    decklink
    PLATFORMS WINDOWS MACOS LINUX
    WITH_MESSAGE
)
add_core_module(
    decklink-captions
    PLATFORMS WINDOWS MACOS LINUX
    WITH_MESSAGE
)
add_core_module(
    decklink-output-ui
    PLATFORMS WINDOWS MACOS LINUX
    WITH_MESSAGE
)
add_core_module(
    frontend-tools
    PLATFORMS WINDOWS MACOS LINUX
    WITH_MESSAGE
)
add_core_module(image-source)
add_core_module(linux-alsa PLATFORMS LINUX FREEBSD OPENBSD)
add_core_module(linux-capture PLATFORMS LINUX FREEBSD OPENBSD)
add_core_module(linux-jack PLATFORMS LINUX FREEBSD OPENBSD)
add_core_module(linux-pipewire PLATFORMS LINUX FREEBSD OPENBSD)
add_core_module(linux-pulseaudio PLATFORMS LINUX FREEBSD OPENBSD)
add_core_module(linux-v4l2 PLATFORMS LINUX FREEBSD OPENBSD)
add_core_module(mac-avcapture PLATFORMS MACOS)
add_core_module(mac-capture PLATFORMS MACOS)
add_core_module(mac-syphon PLATFORMS MACOS)
add_core_module(mac-videotoolbox PLATFORMS MACOS)
add_core_module(mac-virtualcam PLATFORMS MACOS)
add_core_module(nv-filters PLATFORMS WINDOWS)

check_obs_browser()

add_core_module(obs-ffmpeg)
add_core_module(obs-filters)
add_core_module(obs-libfdk)
add_core_module(obs-nvenc PLATFORMS WINDOWS LINUX)
add_core_module(obs-outputs)
add_core_module(
    obs-qsv11
    PLATFORMS WINDOWS LINUX
    ARCHITECTURES x64 x86_64
)
add_core_module(obs-text PLATFORMS WINDOWS)
add_core_module(obs-transitions)
add_core_module(
    obs-vst
    PLATFORMS WINDOWS MACOS LINUX
    WITH_MESSAGE
)
add_core_module(obs-webrtc)

check_obs_websocket()

add_core_module(obs-x264)
add_core_module(oss-audio PLATFORMS FREEBSD OPENBSD)
add_core_module(rtmp-services)
add_core_module(sndio PLATFORMS LINUX FREEBSD OPENBSD)
add_core_module(text-freetype2)
add_core_module(vlc-video WITH_MESSAGE)
add_core_module(win-capture PLATFORMS WINDOWS)
add_core_module(win-dshow PLATFORMS WINDOWS)
add_core_module(win-wasapi PLATFORMS WINDOWS)

set_obs_core_modules()

cmake_minimum_required(VERSION 3.28...3.30)

option(ENABLE_FFMPEG_LOGGING "Enables obs-ffmpeg logging" OFF)

option(ENABLE_NEW_MPEGTS_OUTPUT "Use native SRT/RIST mpegts output" ON)

if(OS_LINUX OR OS_WINDOWS)
  option(ENABLE_FFMPEG_NVENC "Enable legacy FFmpeg NVENC encoder" OFF)
endif()

include(cmake/dependencies.cmake)

add_library(obs-ffmpeg MODULE)
add_library(OBS::ffmpeg ALIAS obs-ffmpeg)

# Android uses native SRT/RIST muxing and Hybrid MP4/MOV recording in process.
if(NOT OS_ANDROID)
  add_subdirectory(ffmpeg-mux)
endif()

target_sources(
  obs-ffmpeg
  PRIVATE
    $<$<OR:$<BOOL:${ENABLE_FFMPEG_LOGGING}>,$<BOOL:${OS_ANDROID}>>:obs-ffmpeg-logging.c>
    $<$<BOOL:${ENABLE_FFMPEG_NVENC}>:obs-ffmpeg-nvenc.c>
    $<$<BOOL:${ENABLE_NEW_MPEGTS_OUTPUT}>:obs-ffmpeg-mpegts.c>
    $<$<BOOL:${ENABLE_NEW_MPEGTS_OUTPUT}>:obs-ffmpeg-rist.h>
    $<$<BOOL:${ENABLE_NEW_MPEGTS_OUTPUT}>:obs-ffmpeg-srt.h>
    $<$<BOOL:${ENABLE_NEW_MPEGTS_OUTPUT}>:obs-ffmpeg-url.h>
    $<$<PLATFORM_ID:Linux,FreeBSD,OpenBSD>:obs-ffmpeg-vaapi.c>
    $<$<PLATFORM_ID:Linux,FreeBSD,OpenBSD>:vaapi-utils.c>
    $<$<PLATFORM_ID:Linux,FreeBSD,OpenBSD>:vaapi-utils.h>
    $<$<BOOL:${OS_ANDROID}>:android-inproc-mux.c>
    $<$<BOOL:${OS_ANDROID}>:android-inproc-mux.h>
    obs-ffmpeg-audio-encoders.c
    obs-ffmpeg-av1.c
    obs-ffmpeg-x265.c
    obs-ffmpeg-compat.h
    obs-ffmpeg-formats.h
    obs-ffmpeg-openh264.c
    obs-ffmpeg-hls-mux.c
    obs-ffmpeg-mux.c
    obs-ffmpeg-mux.h
    obs-ffmpeg-output.c
    obs-ffmpeg-output.h
    obs-ffmpeg-playlist-logic.h
    obs-ffmpeg-playlist-source.c
    obs-ffmpeg-source.c
    obs-ffmpeg-video-encoders.c
    ffmpeg-submit-frame.h
    obs-ffmpeg.c
)

target_compile_options(obs-ffmpeg PRIVATE $<$<COMPILE_LANG_AND_ID:C,AppleClang,Clang>:-Wno-shorten-64-to-32>)
target_compile_definitions(
  obs-ffmpeg
  PRIVATE
    $<$<OR:$<BOOL:${ENABLE_FFMPEG_LOGGING}>,$<BOOL:${OS_ANDROID}>>:ENABLE_FFMPEG_LOGGING>
    $<$<BOOL:${ENABLE_FFMPEG_NVENC}>:ENABLE_FFMPEG_NVENC>
    $<$<BOOL:${ENABLE_NEW_MPEGTS_OUTPUT}>:NEW_MPEGTS_OUTPUT>
)

target_link_libraries(
  obs-ffmpeg
  PRIVATE
    OBS::libobs
    OBS::media-playback
    OBS::opts-parser
    FFmpeg::avcodec
    FFmpeg::avfilter
    FFmpeg::avformat
    FFmpeg::avdevice
    FFmpeg::avutil
    FFmpeg::swscale
    FFmpeg::swresample
    $<$<PLATFORM_ID:Windows>:OBS::w32-pthreads>
    $<$<PLATFORM_ID:Windows>:ws2_32>
    $<$<PLATFORM_ID:Linux,FreeBSD,OpenBSD>:Libva::va>
    $<$<PLATFORM_ID:Linux,FreeBSD,OpenBSD>:Libva::drm>
    $<$<PLATFORM_ID:Linux,FreeBSD,OpenBSD>:Libpci::pci>
    $<$<PLATFORM_ID:Linux,FreeBSD,OpenBSD>:Libdrm::Libdrm>
    $<$<BOOL:${ENABLE_NEW_MPEGTS_OUTPUT}>:Librist::Librist>
    $<$<BOOL:${ENABLE_NEW_MPEGTS_OUTPUT}>:Libsrt::Libsrt>
)

if(OS_WINDOWS)
  if(CMAKE_VS_PLATFORM_NAME STREQUAL x64)
    target_sources(obs-ffmpeg PRIVATE texture-amf-opts.hpp texture-amf.cpp)
    target_link_libraries(obs-ffmpeg PRIVATE AMF::AMF)
  endif()

  configure_file(cmake/windows/obs-module.rc.in obs-ffmpeg.rc)
  target_sources(obs-ffmpeg PRIVATE obs-ffmpeg.rc)
endif()

set_target_properties_obs(obs-ffmpeg PROPERTIES FOLDER plugins/obs-ffmpeg PREFIX "")

if(OS_ANDROID)
  target_sources(
    obs-ffmpeg
    PRIVATE
      android-srt-lifecycle.c
      android-surface-health.h
      ../obs-outputs/mp4-mux.c
      ../obs-outputs/rtmp-av1.c
      $<$<BOOL:${ENABLE_HEVC}>:../obs-outputs/rtmp-hevc.c>
  )

  # 这份插件把静态 FFmpeg **又编了一份进自己的 .so**，所以 libobs 与前端那两处 Android 专属处理
  # 必须原样复刻（不复制就会在这里重现已经解决过的错误）：
  # ① 链接 `log android mediandk` —— libavcodec 是 `--enable-mediacodec` 构建的，引用
  #    AMediaCodec_*/AMediaFormat_*（NDK 的 libmediandk.so，minSdk 29 就是为它定的）与
  #    ANativeWindow_*（libandroid.so），NDK 日志符号在 liblog。同 libobs/cmake/os-android.cmake:31
  #    与 frontend/cmake/os-android.cmake:49 那两条。
  # ② `-Wl,--exclude-libs,ALL` —— 静态 FFmpeg 的汇编用 adrp+add 直接引 ff_* 数据表，这些符号一旦
  #    进 .dynsym 就成了可抢占符号，lld 会报
  #    `relocation R_AARCH64_ADR_PREL_PG_HI21 cannot be used against symbol`（libobs 当年就是这条，
  #    见 os-android.cmake:33-36 的注释）。
  # ③ `ZLIB::ZLIB` 与 `camera2ndk` —— build 48 实测的链接错误，两条都是 **build.ninja 的 LINK_FLAGS
  #    里带着 NDK 默认的 `-Wl,--no-undefined`** 才暴露的（"共享库允许未定义符号、dlopen 时才炸"这个
  #    想当然不成立，报错直接停在链接期）：
  #      · `inflate/inflateReset/deflate/deflateBound/uncompress` ⇒ 静态 FFmpeg 的 muxer/demuxer
  #        （matroska 的 zlib 压缩块等）要 zlib。libobs 与 obs-outputs 也都是
  #        `find_package(ZLIB REQUIRED)` + `ZLIB::ZLIB`（libobs/CMakeLists.txt:15,253；
  #        plugins/obs-outputs/CMakeLists.txt:6,83），这里沿用同一写法，实解析到 NDK sysroot 的
  #        libz.so。
  #      · `ACameraManager_* / ACaptureSession* / ACameraDevice_* / ACameraMetadata_*` ⇒
  #        deps-android 的 FFmpeg 带 Android Camera2 输入设备，引用点在 **libavdevice.a**
  #        （llvm-nm --undefined-only 逐个归档扫出来的；obs-ffmpeg 经 shared/media-playback 这个
  #        INTERFACE 目标链了 FFmpeg::avdevice，而 libobs 没链 avdevice，所以那两处从没撞上）。
  #        NDK 侧的提供者是 libcamera2ndk.so（API 24+，本文件全树唯一一处用它的地方）。
  #    两条的完整判据不是"猜"出来的：先拿 `.qoder/p6-undef-scan.sh` 把七个归档的未定义符号并集
  #    减去【归档自身 + libobs.so 导出 + 候选 NDK .so】，剩下的只有 zlib/Camera2 这两批与 4 个
  #    `__*tf3` 编译器内建（clang 驱动自带的 libclang_rt 静态库提供，实测未报错）。
  find_package(ZLIB REQUIRED)
  target_link_libraries(obs-ffmpeg PRIVATE log android mediandk ZLIB::ZLIB camera2ndk)
  target_link_options(obs-ffmpeg PRIVATE -Wl,--exclude-libs,ALL -Wl,--wrap=srt_startup -Wl,--wrap=srt_cleanup)
endif()

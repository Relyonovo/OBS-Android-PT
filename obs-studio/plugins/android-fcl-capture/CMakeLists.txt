cmake_minimum_required(VERSION 3.28...3.30)

add_library(android-fcl-capture MODULE)
add_library(OBS::android-fcl-capture ALIAS android-fcl-capture)

target_sources(android-fcl-capture PRIVATE fcl-capture.c)
target_link_libraries(android-fcl-capture PRIVATE OBS::libobs)

if(OS_ANDROID)
  # 只需要 sockets 与线程；不链接 android 或 mediandk，打包账与 android-screen 不同档。
  # android：AHardwareBuffer 句柄收发；log：日志
  target_link_libraries(android-fcl-capture PRIVATE android log)
endif()

set_target_properties_obs(android-fcl-capture PROPERTIES FOLDER plugins/android-fcl-capture PREFIX "")

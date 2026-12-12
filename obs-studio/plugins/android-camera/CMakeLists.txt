cmake_minimum_required(VERSION 3.28...3.30)

add_library(android-camera MODULE)
add_library(OBS::android-camera ALIAS android-camera)

target_sources(android-camera PRIVATE camera2-input.c camera2-jni.cpp)
target_link_libraries(android-camera PRIVATE OBS::libobs)

if(OS_ANDROID)
  # 相机枚举、能力查询与会话控制由插件通过直接 JNI 调用 Java 宿主（ObsCameraHost），
  # 不再链接 camera2ndk 或经 libobs 中转；链接 mediandk/android 供 AImageReader 与 Surface 转换。
  target_link_libraries(android-camera PRIVATE mediandk android dl OBS::android-common)
endif()

set_target_properties_obs(android-camera PROPERTIES FOLDER plugins/android-camera PREFIX "")

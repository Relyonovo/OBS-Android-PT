cmake_minimum_required(VERSION 3.28...3.30)

add_library(android-screen MODULE)
add_library(OBS::android-screen ALIAS android-screen)

target_sources(android-screen PRIVATE screen-capture.c screen-audio.c screen-jni.cpp screen-jni.h)
target_link_libraries(android-screen PRIVATE OBS::libobs)

if(OS_ANDROID)
  target_link_libraries(android-screen PRIVATE mediandk android OBS::android-common)
endif()

set_target_properties_obs(android-screen PROPERTIES FOLDER plugins/android-screen PREFIX "")

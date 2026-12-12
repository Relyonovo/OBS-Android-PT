cmake_minimum_required(VERSION 3.28...3.30)

option(ENABLE_WEBRTC "Enable WebRTC Output support" ON)
if(NOT ENABLE_WEBRTC)
  return()
endif()

if(OS_ANDROID AND OBS_ANDROID_LIBDATACHANNEL_SOURCE)
  if(NOT EXISTS "${OBS_ANDROID_LIBDATACHANNEL_SOURCE}/deps/libjuice/CMakeLists.txt"
     OR NOT EXISTS "${OBS_ANDROID_LIBDATACHANNEL_SOURCE}/deps/libsrtp/CMakeLists.txt"
     OR NOT EXISTS "${OBS_ANDROID_LIBDATACHANNEL_SOURCE}/deps/plog/CMakeLists.txt"
     OR NOT EXISTS "${OBS_ANDROID_LIBDATACHANNEL_SOURCE}/deps/usrsctp/CMakeLists.txt")
    message(FATAL_ERROR "Android WHIP requires a libdatachannel checkout with initialized submodules")
  endif()

  block(SCOPE_FOR VARIABLES)
    set(BUILD_SHARED_LIBS OFF)
    set(BUILD_SHARED_DEPS_LIBS OFF)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
    set(OPENSSL_USE_STATIC_LIBS TRUE)
    # Keep host pkg-config results out of the Android OpenSSL linkage.
    set(CMAKE_DISABLE_FIND_PACKAGE_PkgConfig TRUE)
    find_package(OpenSSL 3 REQUIRED CONFIG HINTS "${OPENSSL_ROOT_DIR}")
    set(USE_MBEDTLS OFF)
    set(NO_EXAMPLES ON)
    set(NO_TESTS ON)
    set(NO_WEBSOCKET ON)
    set(sctp_werror OFF)
    set(ENABLE_WARNINGS_AS_ERRORS OFF)
    set(WARNINGS_AS_ERRORS OFF)
    # Some vendored dependencies have an older CMake policy minimum.
    set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
    add_subdirectory("${OBS_ANDROID_LIBDATACHANNEL_SOURCE}" libdatachannel EXCLUDE_FROM_ALL)
  endblock()
  target_compile_options(usrsctp PRIVATE -Wno-error=unused-parameter -Wno-error=unreachable-code)
  target_compile_options(datachannel PRIVATE -Wno-error=unreachable-code)
else()
  find_package(LibDataChannel 0.20 REQUIRED)
endif()
find_package(CURL REQUIRED)

add_library(obs-webrtc MODULE)
add_library(OBS::webrtc ALIAS obs-webrtc)

target_sources(
  obs-webrtc
  PRIVATE obs-webrtc.cpp whip-output.cpp whip-output.h whip-service.cpp whip-service.h whip-utils.h
)

target_link_libraries(obs-webrtc PRIVATE OBS::libobs LibDataChannel::LibDataChannel CURL::libcurl)

if(OS_WINDOWS)
  configure_file(cmake/windows/obs-module.rc.in obs-webrtc.rc)
  target_sources(obs-webrtc PRIVATE obs-webrtc.rc)
endif()

set_target_properties_obs(obs-webrtc PROPERTIES FOLDER plugins PREFIX "")

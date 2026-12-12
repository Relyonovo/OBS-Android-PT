# Build the patched QPA plugin against the same Qt used by androiddeployqt.
include(FetchContent)
find_package(Qt6 6.12.0 EXACT CONFIG REQUIRED COMPONENTS CorePrivate GuiPrivate)
set(_obs_qtbase_url "https://codeload.github.com/qt/qtbase/tar.gz/refs/tags/v6.12.0")
if(DEFINED OBS_QTBASE_ARCHIVE AND EXISTS "${OBS_QTBASE_ARCHIVE}")
  set(_obs_qtbase_url "${OBS_QTBASE_ARCHIVE}")
endif()
FetchContent_Declare(
  obs_qtbase_android
  URL "${_obs_qtbase_url}"
  URL_HASH SHA256=dff6570582c272cbe744d2e460700318262af505460f4215276459970ae31b46
  SOURCE_SUBDIR obs-no-cmake
)

# Reuse Qt's source list and conditions without depending on QtBuildInternals.
function(qt_find_package name)
  if(name STREQUAL "EGL" AND NOT TARGET EGL::EGL)
    add_library(EGL::EGL INTERFACE IMPORTED)
    target_link_libraries(EGL::EGL INTERFACE EGL)
  endif()
endfunction()

function(qt_internal_add_plugin target)
  cmake_parse_arguments(PARSE_ARGV 1 plugin "" "OUTPUT_NAME;PLUGIN_TYPE;DEFAULT_IF"
    "SOURCES;NO_UNITY_BUILD_SOURCES;INCLUDE_DIRECTORIES;LIBRARIES")
  add_library(${target} MODULE ${plugin_SOURCES})
  target_include_directories(${target} PRIVATE ${plugin_INCLUDE_DIRECTORIES})
  target_compile_options(${target} PRIVATE -Wno-error=cpp)
  target_link_libraries(${target} PRIVATE ${plugin_LIBRARIES} log)
  set_target_properties(
    ${target}
    PROPERTIES
      AUTOMOC ON
      UNITY_BUILD OFF
      OUTPUT_NAME "plugins_platforms_qtforandroid_${ANDROID_ABI}"
      LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/qt-android-platform"
  )
endfunction()

function(qt_internal_extend_target target)
  cmake_parse_arguments(PARSE_ARGV 1 plugin "" "" "CONDITION;SOURCES;NO_UNITY_BUILD_SOURCES;LIBRARIES")
  if(${plugin_CONDITION})
    target_sources(${target} PRIVATE ${plugin_SOURCES})
    if(plugin_LIBRARIES)
      target_link_libraries(${target} PRIVATE ${plugin_LIBRARIES})
    endif()
  endif()
endfunction()

FetchContent_MakeAvailable(obs_qtbase_android)
set(QtBase_SOURCE_DIR "${obs_qtbase_android_SOURCE_DIR}")

set(accessibility_patch "${CMAKE_CURRENT_LIST_DIR}/qt-6.12.0-accessibility.patch")
set(backingstore_patch "${CMAKE_CURRENT_LIST_DIR}/qt-6.12.0-backingstore.patch")
set(deadlock_patch "${CMAKE_CURRENT_LIST_DIR}/qt-6.12.0-deadlock-protector.patch")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${accessibility_patch}" "${backingstore_patch}" "${deadlock_patch}")
file(SHA256 "${accessibility_patch}" accessibility_hash)
file(SHA256 "${backingstore_patch}" backingstore_hash)
file(SHA256 "${deadlock_patch}" deadlock_hash)
string(SHA256 patch_hash "${accessibility_hash}${backingstore_hash}${deadlock_hash}")
string(SUBSTRING "${patch_hash}" 0 16 patch_hash)
set(patched_source "${CMAKE_CURRENT_BINARY_DIR}/qtbase-${patch_hash}")
if(NOT EXISTS "${patched_source}/applied")
  file(COPY "${QtBase_SOURCE_DIR}/src/plugins/platforms/android" DESTINATION "${patched_source}/src/plugins/platforms")
  execute_process(
    COMMAND git -c core.longpaths=true apply "${accessibility_patch}" "${backingstore_patch}" "${deadlock_patch}"
    WORKING_DIRECTORY "${patched_source}"
    COMMAND_ERROR_IS_FATAL ANY
  )
  file(TOUCH "${patched_source}/applied")
endif()
set(QT_FEATURE_android_style_assets ON)
add_subdirectory("${patched_source}/src/plugins/platforms/android" "${CMAKE_CURRENT_BINARY_DIR}/qpa")

# The built-in Qt plugin remains the SDK's deployment source. Packaging
# replaces only its staged copy after androiddeployqt finishes.
add_dependencies(obs-studio QAndroidIntegrationPlugin)

cmake_minimum_required(VERSION 3.22)
project(splatquest_native C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

set(COMMON_SOURCES
  src/accessories.cpp
  src/app.cpp
  src/app_ball.cpp
  src/app_mirror.cpp
  src/avatar_model.cpp
  src/ball.cpp
  src/net.cpp
  src/panel.cpp
  src/renderer.cpp
  src/room.cpp
  src/sorter.cpp
  src/splat_scene.cpp
  src/together.cpp
  src/voice.cpp)

set(OPENXR_INCLUDE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/OpenXR-SDK/include)

if(ANDROID)
  # Quest 3: NativeActivity shared library. Vulkan comes from the NDK; the OpenXR loader is
  # Khronos' Android loader (from the openxr_loader_for_android .aar).
  set(GLUE ${ANDROID_NDK}/sources/android/native_app_glue)
  add_library(splatquest SHARED ${COMMON_SOURCES} src/main_android.cpp ${GLUE}/android_native_app_glue.c)
  target_include_directories(splatquest PRIVATE src src/gen ${OPENXR_INCLUDE} ${GLUE})
  add_library(openxr_loader SHARED IMPORTED)
  set_target_properties(openxr_loader PROPERTIES IMPORTED_LOCATION
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/openxr-android/jni/${ANDROID_ABI}/libopenxr_loader.so)
  target_link_libraries(splatquest PRIVATE openxr_loader vulkan android log z OpenSLES)
  target_link_options(splatquest PRIVATE -u ANativeActivity_onCreate)
else()
  # Linux (Steam Frame: arm64). The OpenXR loader is built from the SDK and shipped next to the
  # binary in lib/, since the Steam runtime doesn't include one.
  set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(BUILD_API_LAYERS OFF CACHE BOOL "" FORCE)
  set(BUILD_WITH_SYSTEM_JSONCPP OFF CACHE BOOL "" FORCE)
  add_subdirectory(third_party/OpenXR-SDK EXCLUDE_FROM_ALL)
  find_package(Vulkan REQUIRED)
  find_package(ZLIB REQUIRED)
  find_package(Threads REQUIRED)
  add_executable(splatquest ${COMMON_SOURCES} src/main_linux.cpp src/render_test.cpp)
  target_include_directories(splatquest PRIVATE src src/gen ${OPENXR_INCLUDE})
  target_link_libraries(splatquest PRIVATE openxr_loader Vulkan::Vulkan ZLIB::ZLIB Threads::Threads ${CMAKE_DL_LIBS} m)
  set_target_properties(splatquest PROPERTIES BUILD_RPATH "$ORIGIN/lib" INSTALL_RPATH "$ORIGIN/lib")
endif()

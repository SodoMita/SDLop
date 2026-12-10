# Android packaging half of the reference shell in this directory.
#
# The Java side (org.sdlop.SDLOPActivity + org.sdlop.SDLOPJNI) loads ONE shared
# library and expects it to contain both SDLop and the application's main().
# This builds that library from the android_vulkan_window example so the whole
# thing can be dropped into an app; point ANDROID_APP_SOURCE at your own main().
#
#   cmake -S . -B build-android -G Ninja \
#         -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake \
#         -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-24 \
#         -DCMAKE_BUILD_TYPE=Release
#
# The result, libsdlop_app.so, must be named exactly as NATIVE_LIBRARY in
# SDLOPActivity.java ("sdlop_app").
cmake_minimum_required(VERSION 3.13)
project(SDLopAndroidHost C)

set(SDLOP_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.." CACHE PATH "SDLop checkout root")
set(ANDROID_APP_SOURCE "${SDLOP_SOURCE_DIR}/examples/android_vulkan_window/android_vulkan_window.c"
    CACHE FILEPATH "C file holding the application's main()")

set(SDLop_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SDLop_BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory("${SDLOP_SOURCE_DIR}" sdlop-build)

add_library(sdlop_app SHARED "${ANDROID_APP_SOURCE}")
target_link_libraries(sdlop_app PRIVATE sdlop log android)

# Minimal Android Vulkan smoke test for the SDLop Android backend: opens the
# one window the backend provides, creates a Vulkan swapchain against it, and
# clears the screen every frame while logging touch input. Packaged as
# libdriftkeys_sdlop.so and loaded by the io.driftkeys.sdlop Java shell
# (../../android-project).
add_library(driftkeys_sdlop SHARED android_vulkan_window.c)
target_link_libraries(driftkeys_sdlop PRIVATE sdlop log android)
target_include_directories(driftkeys_sdlop PRIVATE
  ${ANDROID_NDK}/sysroot/usr/include)

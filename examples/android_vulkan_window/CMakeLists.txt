# Minimal Android Vulkan smoke test for the SDLop Android backend: opens the
# one window the backend provides, creates a Vulkan swapchain against it, and
# clears the screen every frame while logging touch input.
#
# The library name is the example's own, not a library convention: a host app
# picks whatever it likes and calls System.loadLibrary() with that name. This
# is what android-project/CMakeLists.txt builds when the reference shell runs
# this example as-is.
add_library(sdlop_vulkan_window SHARED android_vulkan_window.c)
target_link_libraries(sdlop_vulkan_window PRIVATE sdlop log android)
target_include_directories(sdlop_vulkan_window PRIVATE ${ANDROID_NDK}/sysroot/usr/include)

/*
  SDLop - host-side dl* shim for the Android *test* build only.

  Why this exists, measured rather than assumed: bionic's libdl.a is a stub.
  A statically linked Android binary gets

      dlopen("libc.so", ...)      -> NULL, dlerror() = "libdl.a is a stub ---
                                      use libdl.so instead"
      dlsym(RTLD_DEFAULT, "printf") -> NULL

  so a static binary cannot open a library or look a symbol up in itself. That
  matters here because four translation units call dl* (SDL_thread.c for
  pthread_setname_np, SDL_vulkan.c, sdlop_egl_dyn.c, sdlop_gl_offload.c) and a
  static link therefore fails to resolve them.

  What this shim claims, and why it is honest for the purpose it serves:

    - dlopen() fails. That is exactly what the stub already does, and it is
      also true on a device where libvulkan.so / libEGL.so are genuinely
      absent. Every caller in this tree checks the handle and reports
      "could not load ...", so behaviour is unchanged: Vulkan and EGL are
      unavailable, as they are in the stub build too.
    - dlsym(RTLD_DEFAULT, ...) fails. Same reasoning. SDL_thread.c falls back
      to skipping pthread_setname_np, which is a cosmetic facility.
    - dlerror() returns a fixed message so the error text above is not a lie.

  It is NOT a way to make dynamic loading work on Android, and it is not
  compiled into the Android library or into a shipped binary -- only into the
  test executables that this workspace runs on its x86_64 host. The device
  build (SDLop_ANDROID_STATIC_TESTS=OFF) links against real libdl.so and gets
  bionic's real behaviour.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include <dlfcn.h>

void *SDLOP_HostDlopen(const char *filename, int flag)
{
    (void)filename;
    (void)flag;
    return NULL;
}

void *SDLOP_HostDlsym(void *handle, const char *symbol)
{
    (void)handle;
    (void)symbol;
    return NULL;
}

int SDLOP_HostDlclose(void *handle)
{
    (void)handle;
    return 0;
}

char *SDLOP_HostDlerror(void)
{
    return (char *)"dynamic loading is not available in this test build";
}

# SDLop web build toolchain: plain LLVM WebAssembly (wasm32-wasi).
#
# There is no Emscripten here: any C compiler that can target wasm32-wasi and
# ships wasi-libc will do (the wasi-sdk, a distro clang with a wasi sysroot,
# or zig's bundled clang + wasi-libc).
#
#   # wasi-sdk (https://github.com/WebAssembly/wasi-sdk)
#   cmake -S . -B build-web -G Ninja \
#         -DCMAKE_TOOLCHAIN_FILE=cmake/wasm32-wasi.cmake \
#         -DWASI_SDK_PATH=/opt/wasi-sdk
#
#   # zig (bundles wasi-libc; `pip install ziglang` works) - the default when
#   # zig is on PATH, since it needs nothing installed
#   cmake -S . -B build-web -G Ninja \
#         -DCMAKE_TOOLCHAIN_FILE=cmake/wasm32-wasi.cmake
#
#   # any other clang with a wasi sysroot
#   cmake ... -DSDLOP_WASM_COMPILER=/path/to/clang -DWASI_SYSROOT=/path/to/sysroot
#
# The resulting module is a wasm32-wasi *reactor*: the host runtime
# (web/sdlop.mjs) instantiates it, calls _initialize, then calls the exported
# sdlop_web_entry(). See docs/web.md.
#
# Toolchain requirements: a C11 compiler, wasm-ld, and a wasi-libc. Nothing
# newer is needed than what first shipped wasm32-wasi support (zig 0.11 or
# wasi-sdk 20 both work); the build only uses the plain wasi-libc surface -
# clock_time_get, fd_read/fd_write/poll_oneoff, args/environ - and deliberately
# does not touch wasi-libc's optional pthread shims (pthread_mutex_init,
# pthread_once, pthread_key_create, ...). A module runs on one thread, so the
# mutex/once/TLS primitives compile to plain code in src/internal/sdlop_platform.h
# and src/SDL_thread.c instead, and SDL_CreateThread() reports that threads are
# unsupported. That keeps the link independent of how complete a wasi-libc's
# single-threaded pthread stubs happen to be, which is what a toolchain too old
# to ship them fails on ("undefined symbol: pthread_mutex_init" and friends).
#
# Checked: zig 0.11.0 through 0.17.1 (`pip install ziglang==...`). The web
# objects reference no pthread symbol at all - grep the built .obj files for
# `pthread_` to re-check.

set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR wasm32)
set(SDLOP_WEB_BUILD ON CACHE INTERNAL "SDLop web (wasm32-wasi) build")

set(SDLOP_WASM_TARGET "wasm32-wasi" CACHE STRING "LLVM target triple for the web build")

# try_compile() re-runs this file in a throw-away project with its own cache:
# forward the settings that pick the compiler, or the compiler check fails
set(CMAKE_TRY_COMPILE_PLATFORM_VARIABLES
    SDLOP_WASM_COMPILER SDLOP_WASM_CC WASI_SDK_PATH SDLOP_WASM_SYSROOT SDLOP_WASM_TARGET)

if(NOT SDLOP_WASM_COMPILER AND NOT SDLOP_WASM_CC AND NOT WASI_SDK_PATH)
  # nothing selected: prefer zig, it needs no sysroot installed
  find_program(SDLOP_WASM_ZIG_DEFAULT NAMES zig HINTS ENV ZIG_PATH)
  if(SDLOP_WASM_ZIG_DEFAULT)
    set(SDLOP_WASM_COMPILER "zig")
  endif()
endif()

if(SDLOP_WASM_COMPILER STREQUAL "zig")
  find_program(SDLOP_WASM_ZIG NAMES zig HINTS ENV ZIG_PATH)
  if(NOT SDLOP_WASM_ZIG)
    message(FATAL_ERROR "SDLOP_WASM_COMPILER=zig, but no 'zig' was found; "
                        "`pip install ziglang`, or set ZIG_PATH to the "
                        "directory that holds zig")
  endif()
  set(CMAKE_C_COMPILER "${SDLOP_WASM_ZIG}")
  set(CMAKE_C_COMPILER_ARG1 "cc")
  set(CMAKE_C_FLAGS_INIT "--target=${SDLOP_WASM_TARGET}")

  # An archiver has to be named explicitly, or CMake leaves CMAKE_C_COMPILER_AR
  # as NOTFOUND and the LTO build dies on "CMAKE_C_COMPILER_AR-NOTFOUND: not
  # found". It only shows up with LTO on, because that is when CMake starts
  # asking for the compiler's own archiver instead of plain `ar`. zig ships
  # LLVM's archiver as `zig ar`, which handles LTO bitcode; wrap it because the
  # two-word command cannot be put in one cache variable.
  if(NOT CMAKE_AR)
    # CMAKE_CURRENT_BINARY_DIR is empty this early in a toolchain file.
    set(_sdlop_ar "${CMAKE_BINARY_DIR}/sdlop-zig-ar")
    file(WRITE "${_sdlop_ar}"
      "#!/bin/sh\nexec \"${SDLOP_WASM_ZIG}\" ar \"\$@\"\n")
    file(CHMOD "${_sdlop_ar}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
                                          GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
    set(CMAKE_AR "${_sdlop_ar}" CACHE FILEPATH "LLVM archiver via zig")
    set(CMAKE_C_COMPILER_AR "${_sdlop_ar}" CACHE FILEPATH "LLVM archiver via zig")
    # Same one-word restriction for ranlib.
    set(_sdlop_ranlib "${CMAKE_BINARY_DIR}/sdlop-zig-ranlib")
    file(WRITE "${_sdlop_ranlib}"
      "#!/bin/sh\nexec \"${SDLOP_WASM_ZIG}\" ranlib \"\$@\"\n")
    file(CHMOD "${_sdlop_ranlib}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
                                             GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
    set(CMAKE_RANLIB "${_sdlop_ranlib}" CACHE FILEPATH "ranlib via zig")
    set(CMAKE_C_COMPILER_RANLIB "${_sdlop_ranlib}" CACHE FILEPATH "ranlib via zig")
  endif()
elseif(SDLOP_WASM_CC)
  # a compiler given by path/name that takes --target= like clang (SDLOP_WASM_CC
  # is accepted as an alias kept for symmetry with the runtime flags)
  set(CMAKE_C_COMPILER "${SDLOP_WASM_CC}")
  set(CMAKE_C_FLAGS_INIT "--target=${SDLOP_WASM_TARGET}")
else()
  if(NOT WASI_SDK_PATH AND DEFINED ENV{WASI_SDK_PATH})
    set(WASI_SDK_PATH "$ENV{WASI_SDK_PATH}")
  endif()
  if(NOT WASI_SDK_PATH)
    message(FATAL_ERROR
      "Set WASI_SDK_PATH (a wasi-sdk checkout), put zig on PATH "
      "(`pip install ziglang`), or set SDLOP_WASM_CC/SDLOP_WASM_SYSROOT for "
      "another clang.")
  endif()
  set(CMAKE_C_COMPILER "${WASI_SDK_PATH}/bin/clang")
  set(CMAKE_C_COMPILER_TARGET "${SDLOP_WASM_TARGET}")
  if(SDLOP_WASM_SYSROOT)
    set(CMAKE_SYSROOT "${SDLOP_WASM_SYSROOT}")
  else()
    set(CMAKE_SYSROOT "${WASI_SDK_PATH}/share/wasi-sysroot")
  endif()
endif()

# no compiler sanity link test: cross-compiling a wasm module for a Generic
# system cannot link a host executable
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

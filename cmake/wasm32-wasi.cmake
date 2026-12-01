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

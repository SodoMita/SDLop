cmake_minimum_required(VERSION 3.13)
option(SDLOP_SANITIZERS "Build with ASan+UBSan and tune leak checks for GPU tests" OFF)
option(SDLOP_LTO "Link-time optimisation (thin LTO where the toolchain offers it)" OFF)
# Which library the tests link against. Both are built either way; this only
# decides what the suite exercises. Static is the default because it needs no
# rpath and cannot accidentally test a stale copy in the loader path. "shared"
# is what catches the failures static-only testing cannot: a symbol that is
# compiled but not exported, a version-script that hides something the API
# promises, an initialiser that runs in the wrong order, and anything that only
# shows up when the code is relocated at load time.
set(SDLOP_TEST_LINK "static" CACHE STRING "Library the tests link against: static|shared|both")
set_property(CACHE SDLOP_TEST_LINK PROPERTY STRINGS static shared both)

# ---------------------------------------------------------------------------
# Link-time optimisation
#
# A macro rather than a plain block, because the web and Android branches both
# end with return(): code placed after them never runs for those targets, which
# is exactly the sort of silent no-op this would otherwise be (SDLOP_LTO=ON
# would produce a non-LTO wasm build and say nothing).
#
# The objects come from sdlop_objects, so the compile side of LTO has to be set
# there. Setting INTERPROCEDURAL_OPTIMIZATION on sdlop/sdlop_shared alone would
# at best enable the link side of a link that receives bytecode nobody produced.
# Both are set, because the libraries and their consumers have to agree.
macro(sdlop_enable_lto target)
  # NB: no return() here. A macro is expanded inline, and `return()` inside one
  # returns from the *enclosing file*, not from the macro - it silently ended
  # cmake configure at the first call site, so everything after it (all the
  # test targets) vanished while configure still reported success.
  # Debug builds never get LTO. Link-time optimisation is a size and runtime
  # optimisation of optimised code: at -O0 it buys nothing (there is no inlining
  # to do cross-TU), and the flag makes the Debug build far more expensive -
  # measured here, 6.3 s -> 54.8 s on 2 cores - which is the opposite of what a
  # debug build is for. Debug is meant to be the fast one to iterate on.
  if(SDLOP_LTO AND NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
  if(NOT SDLOP_LTO_CHECKED)
    set(SDLOP_LTO_CHECKED TRUE)
    # check_ipo_supported() links a probe executable, which the zig/wasm
    # toolchain cannot do here even though zig does support LTO for wasm: it
    # emits LLVM bitcode (magic 42 43 c0 de) with -flto and links it fine. Ask
    # the compiler directly in that case rather than trusting a probe that fails
    # for an unrelated reason.
    if(CMAKE_C_COMPILER_ID MATCHES "Clang" AND CMAKE_SYSTEM_NAME STREQUAL "Generic")
      include(CheckCCompilerFlag)
      check_c_compiler_flag("-flto=thin" _sdlop_flto_ok)
      if(NOT _sdlop_flto_ok)
        message(FATAL_ERROR "SDLOP_LTO=ON but this compiler rejects -flto=thin")
      endif()
    else()
      include(CheckIPOSupported)
      check_ipo_supported(RESULT _sdlop_ipo_ok OUTPUT _sdlop_ipo_msg LANGUAGES C)
      if(NOT _sdlop_ipo_ok)
        message(FATAL_ERROR
          "SDLOP_LTO=ON but this toolchain has no usable IPO support: ${_sdlop_ipo_msg}")
      endif()
    endif()
    # Thin LTO where the compiler actually has it. GCC does not: -flto=thin is a
    # Clang argument and gcc rejects it outright ("unrecognized argument to
    # '-flto=' option"). GCC's nearest equivalent is -flto=auto plus fat objects,
    # which is not the same thing - fat objects carry machine code alongside the
    # bytecode, so the archive stays linkable by a non-LTO toolchain.
    if(MSVC)
      # MSVC spells it /GL (whole-program optimisation at compile) and /LTCG
      # (at link). There is no thin/full distinction and no bitcode archive:
      # the .obj stays machine code plus IL, which is closer to GCC's fat
      # objects than to LLVM thin LTO. CMake's INTERPROCEDURAL_OPTIMIZATION
      # already maps to /GL + /LTCG for MSVC, so these are mostly belt and
      # braces - but they are spelled out because the link-time half is what
      # the export-table behaviour depends on.
      add_compile_options(/GL)
      add_link_options(/LTCG)
      message(STATUS "SDLop: LTO enabled (MSVC /GL + /LTCG)")
    elseif(CMAKE_C_COMPILER_ID MATCHES "Clang")
      add_compile_options(-flto=thin)
      add_link_options(-flto=thin)
      message(STATUS "SDLop: LTO enabled (thin)")
    elseif(CMAKE_C_COMPILER_ID STREQUAL "GNU")
      # Plain -flto=auto, no -ffat-lto-objects. Fat objects were the instinct -
      # they keep machine code beside the bytecode so a non-LTO toolchain can
      # still link the archive - but CMake's own IPO support adds
      # -fno-fat-lto-objects on top, so asking for fat objects only produces a
      # flag that fights the one CMake already emitted. Verified in the generated
      # build.ninja: "-flto=auto -fno-fat-lto-objects".
      add_compile_options(-flto=auto)
      add_link_options(-flto=auto)
      message(STATUS "SDLop: LTO enabled (gcc, -flto=auto)")
    else()
      message(STATUS "SDLop: LTO enabled (toolchain default)")
    endif()
  endif()
  set_property(TARGET ${target} PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
  elseif(SDLOP_LTO AND NOT SDLOP_LTO_DEBUG_NOTED)
    # Asked for LTO on a Debug build: say so once, rather than quietly building
    # something other than what was requested.
    set(SDLOP_LTO_DEBUG_NOTED TRUE)
    message(STATUS "SDLop: SDLOP_LTO=ON ignored for a Debug build "
                   "(Debug is unoptimised by definition and LTO only makes it slower)")
  endif()
endmacro()


project(SDLop VERSION 0.2.0 LANGUAGES C)

if (SDLOP_SANITIZERS)
  string(APPEND CMAKE_C_FLAGS " -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer")
  string(APPEND CMAKE_EXE_LINKER_FLAGS " -fsanitize=address,undefined")
  string(APPEND CMAKE_SHARED_LINKER_FLAGS " -fsanitize=address,undefined")
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(SDLop_BUILD_EXAMPLES "Build SDLop examples" ON)
option(SDLop_BUILD_TESTS "Build SDLop tests" ON)
option(SDLop_BUILD_BENCHMARKS "Build SDLop benchmarks (incl. SDL3 comparison)" ON)
option(SDLop_BUILD_TOOLS "Build developer tools (wl_injector, behaviour probes)" ${SDLop_BUILD_TESTS})
option(SDLOP_KOS_BUILD "Build the KolibriOS (int 0x40) backend; needs a kos32-gcc toolchain" OFF)

# Linux input worker backend. epoll (default) multiplexes all device fds on
# one thread; threads uses one poll/blocking-read thread per device instead.
set(SDLop_INPUT_BACKEND "epoll" CACHE STRING "Linux input backend: epoll or threads")
set_property(CACHE SDLop_INPUT_BACKEND PROPERTY STRINGS epoll threads)
if(NOT SDLop_INPUT_BACKEND STREQUAL "epoll" AND NOT SDLop_INPUT_BACKEND STREQUAL "threads")
  message(FATAL_ERROR "SDLop_INPUT_BACKEND must be 'epoll' or 'threads'")
endif()

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

# ---------------------------------------------------------------------------
# Compiler cache (ccache / sccache), opt-out.
#
# A clean build of this tree is one compile per source per platform, which is
# already the floor - but a *branch switch* or a reconfigure recompiles
# everything, and that is the case a cache turns from a minute into a second.
# This is the one optimisation here that helps every platform the same way:
# the wrapper sits in front of zig cc, gcc, clang and MSVC alike.
#
# Off by default only when the tool is absent; SDLOP_COMPILER_CACHE=OFF turns
# it off explicitly, and CCACHE_DIR follows ccache's own environment.
#
# Deliberately not done: -DCMAKE_C_COMPILER_LAUNCHER is also accepted from the
# command line, so a packaging script that sets it keeps control - this only
# fills in the default when the user has not.
# ---------------------------------------------------------------------------
set(SDLOP_COMPILER_CACHE "auto" CACHE STRING
    "Compiler cache: auto, ccache, sccache, or off")
set_property(CACHE SDLOP_COMPILER_CACHE PROPERTY STRINGS auto ccache sccache off)
if(NOT CMAKE_C_COMPILER_LAUNCHER AND NOT SDLOP_COMPILER_CACHE STREQUAL "off")
  if(SDLOP_COMPILER_CACHE STREQUAL "sccache")
    find_program(SDLOP_COMPILER_CACHE_PROGRAM sccache)
  elseif(SDLOP_COMPILER_CACHE STREQUAL "ccache")
    find_program(SDLOP_COMPILER_CACHE_PROGRAM ccache)
  else()
    find_program(SDLOP_COMPILER_CACHE_PROGRAM ccache)
    if(NOT SDLOP_COMPILER_CACHE_PROGRAM)
      find_program(SDLOP_COMPILER_CACHE_PROGRAM sccache)
    endif()
  endif()
  if(SDLOP_COMPILER_CACHE_PROGRAM)
    set(CMAKE_C_COMPILER_LAUNCHER ${SDLOP_COMPILER_CACHE_PROGRAM})
    message(STATUS "Compiler cache: ${SDLOP_COMPILER_CACHE_PROGRAM}")
  else()
    message(STATUS "Compiler cache: none found (install ccache for faster rebuilds)")
  endif()
endif()

# ---------------------------------------------------------------------------
# Subsystem switches, the same shape as SDL's own build:
#
#   cmake -DSDL_JOYSTICK=OFF -DSDL_HAPTIC=OFF ...
#
# A disabled subsystem drops its sources and its backend, and compiles to the
# "no devices" stub instead of disappearing: the public API stays callable and
# linked, reporting an empty device list, which is what SDL does with its dummy
# driver when a subsystem is off. That keeps a build with -DSDL_JOYSTICK=OFF a
# valid SDL3 drop-in for an application that merely queries joysticks.
#
# Names match SDL's so a build script can pass the same flags to either library.
# Dependencies are enforced, not silently ignored: Haptic needs Joystick (it
# borrows joystick-private state), which SDL states as a hard error too.
# ---------------------------------------------------------------------------
option(SDL_JOYSTICK "Enable the joystick subsystem" ON)
option(SDL_HAPTIC   "Enable the haptic subsystem (requires SDL_JOYSTICK)" ON)
option(SDL_SENSOR   "Enable the sensor subsystem" ON)
option(SDL_VIDEO    "Enable the video subsystem" ON)
option(SDL_DIALOG   "Enable the dialog subsystem" ON)
option(SDL_VULKAN   "Enable Vulkan support" ON)
option(SDL_OPENGL   "Enable OpenGL support" ON)
# Video drivers. The driver sources are the bulk of the library, so these are
# the options that actually shrink a build. Names follow SDL's.
option(SDL_WAYLAND  "Use the Wayland video driver" ON)
option(SDL_X11      "Use the X11 video driver" ON)
option(SDL_KMSDRM   "Use the KMS/DRM video driver" ON)
option(SDL_FBDEV    "Use the fbdev video driver" ON)

if(SDL_HAPTIC AND NOT SDL_JOYSTICK)
  message(FATAL_ERROR "SDL_HAPTIC requires SDL_JOYSTICK, which is not enabled")
endif()
if((SDL_VULKAN OR SDL_OPENGL) AND NOT SDL_VIDEO)
  message(FATAL_ERROR "SDL_VULKAN and SDL_OPENGL require SDL_VIDEO, which is not enabled")
endif()

# _GNU_SOURCE and -Wall/-Wextra are GNU-style; MSVC has no notion of the first
# and spells the second /W3. Emitting them unconditionally made every MSVC
# compile fail on an unknown option before it ever reached the code.
if(MSVC)
  add_compile_options(/W3)
  # MSVC ships <stdatomic.h> but leaves C11 atomics switched off unless asked:
  # including it without this gives
  #   vcruntime_c11_stdatomic.h(12): fatal error C1189:
  #   #error: "C atomic support is not enabled"
  # The library includes it in sdlop_internal.h and the ring header, so nothing
  # compiles without it. It is genuinely still experimental in MSVC, which is
  # why it is opt-in rather than default.
  add_compile_options(/experimental:c11atomics)
  # Sources use the POSIX spellings (strcasecmp, no <strings.h> on MSVC) and
  # eleven files include <strings.h>. Force-include a shim rather than putting
  # an #ifdef in each one; see the header for why it is not a fake strings.h.
  add_compile_options(/FI${CMAKE_CURRENT_SOURCE_DIR}/src/internal/sdlop_msvc_compat.h)
else()
  add_compile_definitions(_GNU_SOURCE)
  add_compile_options(-Wall -Wextra)
endif()

# ---------------------------------------------------------------------------
# Web build (WebAssembly / wasm32-wasi): canvas + WebGL driver.
#
# No Emscripten: the library is compiled to a plain wasm32-wasi module with
# any LLVM wasm toolchain (see cmake/wasm32-wasi.cmake) and the browser side
# lives in web/sdlop.mjs. No xkbcommon/evdev/wayland, no GL headers - the GL
# entry points are generated imports (tools/gen_webgl.py).
# ---------------------------------------------------------------------------
if(SDLOP_WEB_BUILD)
  find_package(Python3 COMPONENTS Interpreter REQUIRED)

  # Opt-in threaded web variant (docs/web-threads-design.md): a second library
  # and separate test artifacts, so the default web build stays threadless
  # with zero pthread references and SDL_CreateThread keeps failing clearly.
  # Only honoured in this branch; ignored elsewhere.
  option(SDLOP_WEB_THREADS
         "Build the threaded web variant (workers on wasm shared memory)" OFF)

  set(SDLOP_WEB_GENERATED ${CMAKE_CURRENT_BINARY_DIR}/generated)
  add_custom_command(
    OUTPUT ${SDLOP_WEB_GENERATED}/webgl_glue.h
           ${SDLOP_WEB_GENERATED}/webgl_glue.c
           ${SDLOP_WEB_GENERATED}/webgl_glue.mjs
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_webgl.py
            ${CMAKE_CURRENT_SOURCE_DIR}/src/video/web/webgl_api.def
            ${SDLOP_WEB_GENERATED}
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_webgl.py
            ${CMAKE_CURRENT_SOURCE_DIR}/src/video/web/webgl_api.def
    COMMENT "Generating the WebGL glue"
    VERBATIM)
  add_custom_target(sdlop_webgl_glue DEPENDS
    ${SDLOP_WEB_GENERATED}/webgl_glue.h
    ${SDLOP_WEB_GENERATED}/webgl_glue.c
    ${SDLOP_WEB_GENERATED}/webgl_glue.mjs)

  add_custom_command(
    OUTPUT ${SDLOP_WEB_GENERATED}/webgpu_enums.mjs
           ${SDLOP_WEB_GENERATED}/webgpu_procs.inc
           ${SDLOP_WEB_GENERATED}/webgpu_limits.inc
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_webgpu.py
            ${CMAKE_CURRENT_SOURCE_DIR}/src/video/web/webgpu.json
            ${SDLOP_WEB_GENERATED}
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_webgpu.py
            ${CMAKE_CURRENT_SOURCE_DIR}/src/video/web/webgpu.json
            ${CMAKE_CURRENT_SOURCE_DIR}/include/webgpu/webgpu.h
    COMMENT "Generating the WebGPU ABI tables"
    VERBATIM)
  add_custom_target(sdlop_webgpu_codegen DEPENDS
    ${SDLOP_WEB_GENERATED}/webgpu_enums.mjs
    ${SDLOP_WEB_GENERATED}/webgpu_procs.inc
    ${SDLOP_WEB_GENERATED}/webgpu_limits.inc)

  set(SDLop_WEB_SOURCES
    src/SDLop_core.c
    src/SDL_stdlib.c
    src/SDL_malloc.c
    src/SDL_qsort.c
    src/SDL_random.c
    src/SDL_crc.c
    src/SDL_getenv.c
    src/SDL_string.c
    src/SDL_iconv.c
    src/SDL_error.c
    src/SDL_log.c
    src/SDL_timer.c
    src/SDL_events.c
    src/SDL_events_queue.c
    src/SDL_properties.c
    src/SDL_hints.c
    src/SDL_events_desc.c
    src/SDL_events_categories.c
    src/SDL_clipboard.c
    src/SDL_dropevents.c
    src/SDL_thread.c
    src/SDL_tls.c
    src/SDL_atomic.c
    src/SDL_mutex.c
    src/SDL_misc.c
    src/SDL_guid.c
    src/SDL_power.c
    src/SDL_assert.c
    src/SDL_messagebox.c
    src/SDL_dbus.c
    src/SDL_dbus_marshal.c
    src/SDL_desktop.c
    src/SDL_dialog.c
    src/SDL_ime_dbus.c
    src/SDL_joystick.c
    src/SDL_joystick_objects.c
    src/SDL_gamepad.c
    src/SDL_joystick_dummy_backend.c
    src/SDL_haptic.c
    src/SDL_haptic_dummy.c
    src/sensor/SDL_sensor.c
    src/sensor/SDL_sensor_windows.c
    src/sensor/SDL_sensor_web.c
    src/SDL_filesystem.c
    src/SDL_filesystem_ops.c
    src/SDL_userfolders.c
    src/SDL_main.c
    src/internal/sdlop_platform.c
    src/SDL_rect.c
    src/SDL_pixels.c
    src/SDL_pixels_colorspace.c
    src/SDL_palette.c
    src/SDL_blit.c
    src/SDL_blit_float.c
    src/SDL_rotate.c
    src/SDL_keyboard_web.c
    src/SDL_keynames.c
    src/SDL_mouse.c
    src/SDL_cursor.c
    src/SDL_pen.c
    src/SDL_devices.c
    src/SDL_video.c
    src/SDL_window.c
    src/SDL_display.c
    src/SDL_surface.c
    src/SDL_window_surface.c
    src/SDL_surface_convert.c
    src/SDL_stretch.c
    src/SDL_fillrect.c
    src/SDL_surface_pixels.c
    src/SDL_gl.c
    src/SDL_vulkan.c
    src/video/web/sdlop_web.c
    src/video/web/sdlop_web_events.c
    src/video/web/sdlop_webgl.c
    src/video/web/sdlop_web_framebuffer.c
    src/video/web/sdlop_webgpu.c
    ${SDLOP_WEB_GENERATED}/webgl_glue.c
    src/video/dummy/sdlop_dummy.c
    src/video/offscreen/sdlop_offscreen.c
    src/video/offscreen/sdlop_offscreen_gl.c)

  add_library(sdlop STATIC ${SDLop_WEB_SOURCES})
  add_library(SDLop::SDLop ALIAS sdlop)
  add_dependencies(sdlop sdlop_webgl_glue sdlop_webgpu_codegen)
  target_include_directories(sdlop PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
  target_include_directories(sdlop PRIVATE src ${SDLOP_WEB_GENERATED})
  # Only a static library exists on the web target, whatever SDLOP_TEST_LINK
  # says. Set here, before the test loops below use it: leaving it to the end
  # of the branch left ${SDLOP_TEST_LIB} empty in those loops, which silently
  # linked the tests against *no* library and only failed later on a missing
  # header.
  #
  # LTO has to be turned on HERE, not at the end of the branch: add_link_options
  # is directory-scoped and only reaches targets created after it, so switching
  # it on after the test targets existed gave them LTO'd bitcode inputs with no
  # -flto link flag - and zig's linker then aborts with no message at all.
  sdlop_enable_lto(sdlop)
  set(SDLOP_TEST_LIB sdlop)
  target_compile_definitions(sdlop PUBLIC SDLOP_WEB=1 SDLop_VIDEO_WEB=1)
  target_link_libraries(sdlop PUBLIC m)

  # The threaded variant: the same sources compiled with SDLOP_WEB_THREADS=1
  # plus atomics/bulk-memory codegen. A separate target with a separate
  # artifact name (libsdlop_threads.a), so nothing in the default build can
  # pick it up. Shared-memory *link* flags belong to the executables that
  # link this library - a static library is never linked itself.
  if(SDLOP_WEB_THREADS)
    add_library(sdlop_threads STATIC ${SDLop_WEB_SOURCES})
    add_dependencies(sdlop_threads sdlop_webgl_glue sdlop_webgpu_codegen)
    target_include_directories(sdlop_threads PUBLIC
      $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
    target_include_directories(sdlop_threads PRIVATE src ${SDLOP_WEB_GENERATED})
    target_compile_definitions(sdlop_threads PUBLIC
      SDLOP_WEB=1 SDLop_VIDEO_WEB=1 SDLOP_WEB_THREADS=1)
    target_compile_options(sdlop_threads PRIVATE -pthread -matomics -mbulk-memory)
    target_link_libraries(sdlop_threads PUBLIC m)
    sdlop_enable_lto(sdlop_threads)

    # The interposed allocator as a DIRECT object, linked into every threaded
    # executable: an archive member would lose the malloc symbol to wasi's
    # libc before the linker ever looked at it (Phase 0 interposition was
    # proven with a direct object), and without the interposition malloc
    # returns NULL once memory is pre-grown for the stack bands (see
    # src/internal/sdlop_web_alloc.c).
    add_library(sdlop_web_alloc OBJECT src/internal/sdlop_web_alloc.c)
    target_include_directories(sdlop_web_alloc PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/include src ${SDLOP_WEB_GENERATED})
    target_compile_definitions(sdlop_web_alloc PRIVATE
      SDLOP_WEB=1 SDLop_VIDEO_WEB=1 SDLOP_WEB_THREADS=1)
    target_compile_options(sdlop_web_alloc PRIVATE -pthread -matomics -mbulk-memory)
  endif()

  # The browser runtime: web/*.mjs plus the generated WebGL glue, so a module
  # in this build tree can be loaded with ./web/sdlop.mjs. Copied per file so
  # that editing the runtime only re-copies what changed (a `file(COPY)` would
  # only run at configure time).
  file(GLOB SDLOP_WEB_RUNTIME_FILES CONFIGURE_DEPENDS
       ${CMAKE_CURRENT_SOURCE_DIR}/web/*.mjs)
  set(SDLOP_WEB_RUNTIME_OUTPUTS "")
  foreach(runtime_file ${SDLOP_WEB_RUNTIME_FILES})
    get_filename_component(runtime_name ${runtime_file} NAME)
    set(runtime_dest ${CMAKE_CURRENT_BINARY_DIR}/web/${runtime_name})
    add_custom_command(OUTPUT ${runtime_dest}
      COMMAND ${CMAKE_COMMAND} -E copy_if_different ${runtime_file} ${runtime_dest}
      DEPENDS ${runtime_file}
      COMMENT "Copying web/${runtime_name}"
      VERBATIM)
    list(APPEND SDLOP_WEB_RUNTIME_OUTPUTS ${runtime_dest})
  endforeach()
  add_custom_target(sdlop_web_runtime ALL DEPENDS ${SDLOP_WEB_RUNTIME_OUTPUTS})
  configure_file(${CMAKE_CURRENT_SOURCE_DIR}/tests/web/shell.html
                 ${CMAKE_CURRENT_BINARY_DIR}/shell.html COPYONLY)
  add_custom_command(TARGET sdlop_webgl_glue POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${SDLOP_WEB_GENERATED}/webgl_glue.mjs
            ${CMAKE_CURRENT_BINARY_DIR}/web/webgl_glue.mjs)

  # A wasm module is a reactor: no _start, the host calls the exported
  # sdlop_web_entry(). That wrapper lives in the video driver object (see
  # src/video/web/sdlop_web.c): it is an export, so the linker keeps it, and it
  # calls into SDL_main.c, which pulls the rest of the library in. Without a
  # reference from an object file the archive member would simply never be
  # linked - the host is the only caller.
  set(SDLOP_WEB_LINK_OPTIONS
      -mexec-model=reactor -Wl,-z,stack-size=1048576)
  # zig/clang emit debug info by default and it dwarfs the code (2.3 MB vs
  # 190 KB for test_web): drop it from the shipping configurations, keep it
  # when the user asked for a debug build. (Single-config generators only -
  # that is what the toolchain file is used with.)
  if(CMAKE_BUILD_TYPE STREQUAL "Release" OR CMAKE_BUILD_TYPE STREQUAL "MinSizeRel")
    list(APPEND SDLOP_WEB_LINK_OPTIONS -Wl,--strip-debug)
  endif()
  # Threaded link line (flags verified in docs/web-threads-feasibility.md):
  # shared imported memory with a maximum (without --max-memory a shared
  # memory gets max == min and can never grow), and the three globals the
  # per-instance bootstrap protocol needs (__stack_pointer and __tls_base are
  # set per worker by web/sdlop_thread_worker.mjs; __tls_size sizes the TLS
  # image snapshot).
  # The CPU-feature flags are needed at link time too, not only when
  # compiling: "shared memory requires atomics and bulk_memory CPU features"
  # comes from the linker (Phase 0 link line has them in one zig cc call).
  set(SDLOP_WEB_THREAD_LINK_OPTIONS
      ${SDLOP_WEB_LINK_OPTIONS}
      -pthread -matomics -mbulk-memory
      -Wl,--shared-memory -Wl,--import-memory -Wl,--export-memory
      -Wl,--max-memory=268435456
      -Wl,--export=__stack_pointer -Wl,--export=__tls_base -Wl,--export=__tls_size
      -Wl,--export=__heap_base)

  if(SDLop_BUILD_TESTS)
    enable_testing()
    # the runners are node programs (the scripts are executable, but running
    # them through the interpreter also works when the bit is lost, e.g. in a
    # source zip)
    find_program(SDLOP_NODE_EXECUTABLE NAMES node nodejs)
    if(NOT SDLOP_NODE_EXECUTABLE)
      message(WARNING "SDLop: node was not found, the web tests cannot run")
      set(SDLOP_NODE_EXECUTABLE node)
    endif()
    # Every browser test launches its own Chromium with a software Vulkan
    # adapter and spends most of its time waiting for one to start. Running the
    # suite serially leaves the machine idle (35 processes, ~0.8 s of fixed
    # cost each); running too many at once starves them - on a 2-core box,
    # 8 concurrent Chromiums miss their navigation timeouts and fail for
    # reasons that have nothing to do with the code under test.
    #
    # Two Chromiums per core is comfortable; the cap keeps a big machine from
    # starting a dozen at once, where memory rather than CPU is what runs out.
    # ctest needs to be TOLD to use more than one worker (see the wrapper
    # below), and PROCESSORS on each test keeps it from over-subscribing once
    # it has been told.
    include(ProcessorCount)
    ProcessorCount(SDLOP_CORES)
    if(SDLOP_CORES EQUAL 0)
      set(SDLOP_CORES 2)
    endif()
    math(EXPR SDLOP_TEST_JOBS "${SDLOP_CORES} * 2")
    if(SDLOP_TEST_JOBS GREATER 6)
      set(SDLOP_TEST_JOBS 6)
    endif()
    # CPU is not the only constraint here - memory is the other. A headless
    # Chromium holding a WebGPU device on SwiftShader costs several hundred MB.
    # Measured on 2 cores / 1982 MB: the WebGPU batch at -j4 peaks at 1880 MB,
    # i.e. inside 5% of the machine, with nothing left for the rest of the
    # suite that follows it. At that margin an unrelated leak (a crashed run
    # that left Chromiums behind, a full /tmp) tips the whole run into swap and
    # the tests miss their timeouts, which looks exactly like a code failure.
    # One browser per ~600 MB leaves that headroom: same batch at -j3 peaks
    # around 1500 MB and the full suite runs in 17.6 s.
    # (Not keyed on CMAKE_SYSTEM_NAME: the web toolchain sets it to "Generic",
    # so the wasm build - which is where these browser tests live - would skip
    # this entirely. /proc/meminfo being readable is the actual question.)
    if(EXISTS "/proc/meminfo")
      file(READ /proc/meminfo _sdlop_meminfo)
      if(_sdlop_meminfo MATCHES "MemTotal:[ \t]+([0-9]+) kB")
        math(EXPR _sdlop_mem_mb "${CMAKE_MATCH_1} / 1024")
        math(EXPR _sdlop_mem_jobs "${_sdlop_mem_mb} / 600")
        if(_sdlop_mem_jobs LESS 1)
          set(_sdlop_mem_jobs 1)
        endif()
        if(SDLOP_TEST_JOBS GREATER _sdlop_mem_jobs)
          message(STATUS "SDLop: ${_sdlop_mem_mb} MB of RAM allows "
                         "${_sdlop_mem_jobs} concurrent browser(s); "
                         "capping the parallel level accordingly")
          set(SDLOP_TEST_JOBS ${_sdlop_mem_jobs})
        endif()
      endif()
    endif()
    message(STATUS "SDLop: browser tests will run ${SDLOP_TEST_JOBS} at a time "
                   "(2 per core, ${SDLOP_CORES} core(s)); use ctest -j to override")
    # ctest only uses several workers when told to with -j, and there is no test
    # property that raises that ceiling on its own. CTEST_PARALLEL_LEVEL is the
    # environment variable ctest reads, so install a ctest wrapper ahead of the
    # real one on PATH: it supplies the level and passes every other argument
    # through untouched. `ctest -j N` still wins, and
    # SDLOP_NO_PARALLEL_TESTS=1 restores the old behaviour.
    if(NOT DEFINED SDLOP_CTEST_WRAPPER)
      set(SDLOP_CTEST_WRAPPER "${CMAKE_BINARY_DIR}/bin/ctest")
      file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
      find_program(SDLOP_REAL_CTEST NAMES ctest HINTS "${CMAKE_CTEST_COMMAND}")
      if(SDLOP_REAL_CTEST)
        file(WRITE "${SDLOP_CTEST_WRAPPER}"
"#!/bin/sh
# Generated by CMake. Supplies a DEFAULT parallelism level to ctest.
#
# Three things it must not do: override an explicit -j on the command line,
# override a CTEST_PARALLEL_LEVEL the caller already exported (a CI job or an
# IDE may be limiting the load on purpose - this is a default, not a policy),
# or get in the way when disabled.
if [ -n \"\$SDLOP_NO_PARALLEL_TESTS\" ]; then
  exec \"${SDLOP_REAL_CTEST}\" \"\$@\"
fi
for arg in \"\$@\"; do
  case \"\$arg\" in
    -j*|--parallel*) exec \"${SDLOP_REAL_CTEST}\" \"\$@\" ;;
  esac
done
if [ -n \"\$CTEST_PARALLEL_LEVEL\" ]; then
  exec \"${SDLOP_REAL_CTEST}\" \"\$@\"
fi
exec env CTEST_PARALLEL_LEVEL=${SDLOP_TEST_JOBS} \"${SDLOP_REAL_CTEST}\" \"\$@\"
")
        file(CHMOD "${SDLOP_CTEST_WRAPPER}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
                                                GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
      endif()
    endif()
    foreach(t test_ring test_events test_surface test_web test_web_frames test_web_gl
              test_web_rate test_web_dom_sleep test_web_sensor test_web_hidpi)
      add_executable(${t} tests/${t}.c)
      set_target_properties(${t} PROPERTIES SUFFIX ".wasm")
      target_link_libraries(${t} PRIVATE ${SDLOP_TEST_LIB})
      target_include_directories(${t} PRIVATE src ${SDLOP_WEB_GENERATED})
      target_compile_options(${t} PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      target_link_options(${t} PRIVATE ${SDLOP_WEB_LINK_OPTIONS})
      # node (no DOM: the dummy driver) and a real browser, both through the
      # same runtime
      add_test(NAME ${t}
               COMMAND ${SDLOP_NODE_EXECUTABLE}
                       ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/run_node_test.mjs ${t}.wasm)
    endforeach()
    add_executable(test_web_webgpu tests/test_web_webgpu.c)
    set_target_properties(test_web_webgpu PROPERTIES SUFFIX ".wasm")
    target_link_libraries(test_web_webgpu PRIVATE sdlop)
    target_include_directories(test_web_webgpu PRIVATE src ${SDLOP_WEB_GENERATED})
    target_compile_options(test_web_webgpu PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    target_link_options(test_web_webgpu PRIVATE ${SDLOP_WEB_LINK_OPTIONS})
    add_test(NAME test_web_webgpu
             COMMAND ${SDLOP_NODE_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/run_webgpu_mock_test.mjs test_web_webgpu.wasm)
    # A real depth-tested pass on a real device, read back pixel by pixel. The
    # depth/stencil path is generic descriptor marshalling with no dedicated
    # helper, so a dropped field silently invalidates the whole command buffer
    # and a mock cannot catch it.
    add_executable(test_web_webgpu_depth tests/test_web_webgpu_depth.c)
    set_target_properties(test_web_webgpu_depth PROPERTIES SUFFIX ".wasm")
    target_link_libraries(test_web_webgpu_depth PRIVATE sdlop)
    target_include_directories(test_web_webgpu_depth PRIVATE src ${SDLOP_WEB_GENERATED})
    target_compile_options(test_web_webgpu_depth PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    target_link_options(test_web_webgpu_depth PRIVATE ${SDLOP_WEB_LINK_OPTIONS})
    add_test(NAME test_web_webgpu_depth_browser
             COMMAND ${SDLOP_NODE_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/run_browser_test.mjs .
                     --module test_web_webgpu_depth.wasm --timeout 60)

    # Canvas surface configuration on a real device: the format the browser
    # will actually present, and the composite alpha modes that have no canvas
    # equivalent, checked by configuring a surface and using it afterwards.
    add_executable(test_web_webgpu_surface tests/test_web_webgpu_surface.c)
    set_target_properties(test_web_webgpu_surface PROPERTIES SUFFIX ".wasm")
    target_link_libraries(test_web_webgpu_surface PRIVATE sdlop)
    target_include_directories(test_web_webgpu_surface PRIVATE src ${SDLOP_WEB_GENERATED})
    target_compile_options(test_web_webgpu_surface PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    target_link_options(test_web_webgpu_surface PRIVATE ${SDLOP_WEB_LINK_OPTIONS})
    add_test(NAME test_web_webgpu_surface_browser
             COMMAND ${SDLOP_NODE_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/run_browser_test.mjs .
                     --module test_web_webgpu_surface.wasm --timeout 60)

    # Depth/stencil attachment translation for read-only aspects, lone load or
    # store ops, and depth-only vs stencil-bearing formats - checked by
    # validation error scopes on a real device, with a deliberately invalid
    # shape as the control.
    add_executable(test_web_webgpu_aspects tests/test_web_webgpu_aspects.c)
    set_target_properties(test_web_webgpu_aspects PROPERTIES SUFFIX ".wasm")
    target_link_libraries(test_web_webgpu_aspects PRIVATE sdlop)
    target_include_directories(test_web_webgpu_aspects PRIVATE src ${SDLOP_WEB_GENERATED})
    target_compile_options(test_web_webgpu_aspects PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    target_link_options(test_web_webgpu_aspects PRIVATE ${SDLOP_WEB_LINK_OPTIONS})
    # The two log checks are the point of cases 10 and 11: a depth-only view of
    # depth24plus (a single-aspect format) is a VALID pass, so the bridge must
    # not claim it will be rejected. The forbidden substring is that exact
    # complaint; the required one proves the genuinely invalid depth-only view
    # of depth24plus-stencil8 still gets its explanation, so "warn about
    # nothing" cannot pass this test.
    add_test(NAME test_web_webgpu_aspects_browser
             COMMAND ${SDLOP_NODE_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/run_browser_test.mjs .
                     --module test_web_webgpu_aspects.wasm --timeout 60
                     --forbid-log "aspect of 'depth24plus', which has no such aspect"
                     --forbid-log "aspect of 'stencil8', which has no such aspect"
                     --forbid-log "'depth-only' of 'depth24plus', but"
                     --forbid-log "'stencil-only' of 'stencil8', but"
                     --require-log "'depth-only' of 'depth24plus-stencil8'")

    # Every descriptor field that names an enum, fed a code that is not in the
    # enum. The class of bug behind four separate review findings: enumStr()
    # returns undefined both for the _Undefined member and for garbage, so a
    # decoder that only checks `!== undefined` gives garbage the device's
    # default. Required fields must refuse the create(); the defaults that
    # applications actually rely on must keep working (the control cases).
    add_executable(test_web_webgpu_enums tests/test_web_webgpu_enums.c)
    set_target_properties(test_web_webgpu_enums PROPERTIES SUFFIX ".wasm")
    target_link_libraries(test_web_webgpu_enums PRIVATE sdlop)
    target_include_directories(test_web_webgpu_enums PRIVATE src ${SDLOP_WEB_GENERATED})
    target_compile_options(test_web_webgpu_enums PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    target_link_options(test_web_webgpu_enums PRIVATE ${SDLOP_WEB_LINK_OPTIONS})
    add_test(NAME test_web_webgpu_enums_browser
             COMMAND ${SDLOP_NODE_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/run_browser_test.mjs .
                     --module test_web_webgpu_enums.wasm --timeout 60
                     --require-log "is not a member of WGPUTextureFormat"
                     --require-log "is not a member of WGPUFilterMode"
                     --require-log "is not a member of WGPUAddressMode"
                     --require-log "is not a member of WGPUVertexFormat"
                     --require-log "is not a member of WGPUQueryType"
                     --require-log "is not a member of WGPUTextureAspect"
                     --require-log "is not a member of WGPUFeatureName")

    # A buffer mapped, unmapped and mapped again: WebGPU allows this, and a
    # buffer left mapped rejects the second map. Covers the MapWrite +
    # WriteMappedRange + Unmap path the readback test never touches.
    add_executable(test_web_webgpu_remap tests/test_web_webgpu_remap.c)
    set_target_properties(test_web_webgpu_remap PROPERTIES SUFFIX ".wasm")
    target_link_libraries(test_web_webgpu_remap PRIVATE sdlop)
    target_include_directories(test_web_webgpu_remap PRIVATE src ${SDLOP_WEB_GENERATED})
    target_compile_options(test_web_webgpu_remap PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    target_link_options(test_web_webgpu_remap PRIVATE ${SDLOP_WEB_LINK_OPTIONS})
    add_test(NAME test_web_webgpu_remap_browser
             COMMAND ${SDLOP_NODE_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/run_browser_test.mjs .
                     --module test_web_webgpu_remap.wasm --timeout 60)

    add_executable(test_web_webgpu_compute tests/test_web_webgpu_compute.c)
    set_target_properties(test_web_webgpu_compute PROPERTIES SUFFIX ".wasm")
    target_link_libraries(test_web_webgpu_compute PRIVATE sdlop)
    target_include_directories(test_web_webgpu_compute PRIVATE src ${SDLOP_WEB_GENERATED})
    target_compile_options(test_web_webgpu_compute PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    target_link_options(test_web_webgpu_compute PRIVATE ${SDLOP_WEB_LINK_OPTIONS})
    # Exercise real compute dispatch, storage binding, GPU buffer copy, and
    # asynchronous map readback in the browser (the Node test uses mocks).
    add_test(NAME test_web_webgpu_compute_browser
             COMMAND ${SDLOP_NODE_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/run_browser_test.mjs .
                     --module test_web_webgpu_compute.wasm --timeout 60)
    # test_ring is a pure container test: it never touches the video driver, so
    # the module has no sdlop_web_entry. Export the plain C entry point so the
    # runner can call it directly.
    target_link_options(test_ring PRIVATE -Wl,--export=__main_void)
    add_test(NAME test_webgpu_codegen
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_webgpu.py
                     ${CMAKE_CURRENT_SOURCE_DIR}/src/video/web/webgpu.json
                     ${CMAKE_CURRENT_SOURCE_DIR}/web --check)
    add_test(NAME test_webgpu_api_coverage
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_webgpu_api.py
                     ${CMAKE_CURRENT_SOURCE_DIR}/include/webgpu/webgpu.h
                     ${CMAKE_CURRENT_SOURCE_DIR}/src/video/web/sdlop_webgpu.c)
    # The browser test's visible-pixel check must itself be checkable: it has
    # to accept the picture webgpu_triangle.c draws and reject every empty one.
    # This is a plain Node test, so it runs without a browser.
    add_test(NAME test_webgpu_pixel_check
             COMMAND ${SDLOP_NODE_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/run_webgpu_pixel_check_test.mjs)
    add_test(NAME test_web_browser
             COMMAND ${SDLOP_NODE_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/run_browser_test.mjs .)
    # The module is single-threaded, so nothing in it may reference pthread_*:
    # that is what keeps the build free of wasi-libc's pthread shims (and lets a
    # toolchain that ships none of them link). Runs on the objects, because the
    # final link would hide a reference behind a libc that does define them.
    add_test(NAME test_web_no_pthread
             COMMAND ${SDLOP_NODE_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/check_no_pthread.mjs .)
    # The default (threadless) build must still refuse SDL_CreateThread with
    # the documented error: the threaded variant is a different library with
    # different artifacts, and this is the threadless contract it must not
    # silently break. run_node_test.mjs loads it like any other module.
    add_executable(test_web_no_threads tests/test_web_no_threads.c)
    set_target_properties(test_web_no_threads PROPERTIES SUFFIX ".wasm")
    target_link_libraries(test_web_no_threads PRIVATE ${SDLOP_TEST_LIB})
    target_include_directories(test_web_no_threads PRIVATE src ${SDLOP_WEB_GENERATED})
    target_compile_options(test_web_no_threads PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    # same entry-point export as test_ring: a pure C test with no video driver
    target_link_options(test_web_no_threads PRIVATE
                        ${SDLOP_WEB_LINK_OPTIONS} -Wl,--export=__main_void)
    add_test(NAME test_web_no_threads
             COMMAND ${SDLOP_NODE_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/run_node_test.mjs
                     test_web_no_threads.wasm)
    # Policies that protect the page rather than the module: sdlop_host_eval()
    # is opt-in, SDL_OpenURL() only opens http(s), and the iOS motion-permission
    # state machine does not cache a request that was refused for want of a
    # gesture. Pure JavaScript, so it needs no wasm module.
    add_test(NAME test_host_policy
             COMMAND ${SDLOP_NODE_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/test_host_policy.mjs .)
    # Canvas sizing and pixel density: the backing store, the CSS box, the unit
    # SDL is told about and the unit mouse events arrive in - the half of the
    # HiDPI path that lives in the runtime, checked against a stub DOM.
    add_test(NAME test_canvas_size
             COMMAND ${SDLOP_NODE_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/test_canvas_size.mjs .)
    # The WebGL bridge itself, against a mock context: every Khronos WebGL 1/2
    # IDL method has an entry point, every entry point reaches a WebGL method
    # that exists, the marshalling kinds forward the right arguments, and no
    # call - hostile arguments, a lost context, a bad pointer - throws out of
    # the wasm import (which would abort the module). Runs in node: the mock is
    # the context.
    add_test(NAME test_gl_dispatch
             COMMAND ${SDLOP_NODE_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/test_gl_dispatch.mjs .)
    # WebGL extension reporting: the app must see GLES spellings (GL_EXT_sRGB,
    # not GL_WEBGL_*), GL_NUM_EXTENSIONS must agree with the list, and the
    # context must be created with what it reports enabled - WebGL extensions
    # are opt-in, while a GL extension string describes what already works.
    add_test(NAME test_web_extensions
             COMMAND ${SDLOP_NODE_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/test_web_extensions.mjs .)
    # the SDL_MAIN_USE_CALLBACKS loop needs the host's requestAnimationFrame,
    # which only a browser has: run that one there as well
    add_test(NAME test_web_frames_browser
             COMMAND ${SDLOP_NODE_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/run_browser_test.mjs .
                     --module test_web_frames.wasm)
    # the GL object names only exist where there is a WebGL context
    add_test(NAME test_web_gl_browser
             COMMAND ${SDLOP_NODE_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/run_browser_test.mjs .
                     --module test_web_gl.wasm)
    # the sensors only exist where there is a page: node has no
    # DeviceMotionEvent, so its half of this test asserts the empty list
    # ... and the same module at devicePixelRatio 2, where a backend that
    # ignores it reports density 1 while the page says 2: the high-density path
    # is checked, not just compiled
    add_test(NAME test_web_hidpi_browser
             COMMAND ${SDLOP_NODE_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/run_browser_test.mjs .
                     --module test_web_hidpi.wasm)
    add_test(NAME test_web_hidpi_scale2_browser
             COMMAND ${SDLOP_NODE_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/run_browser_test.mjs .
                     --module test_web_hidpi.wasm --scale 2)
    add_test(NAME test_web_sensor_browser
             COMMAND ${SDLOP_NODE_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/run_browser_test.mjs .
                     --module test_web_sensor.wasm)
    add_test(NAME test_web_rate_browser
             COMMAND ${SDLOP_NODE_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/run_browser_test.mjs .
                     --module test_web_rate.wasm)
    # A classic blocking main() (no SDL_MAIN_USE_CALLBACKS): only the browser can
    # show that SDL_Delay() suspends the wasm stack instead of freezing the tab,
    # so this one has no node test. --alive asks the page a question while the
    # loop sleeps, --finish then wants the module to exit cleanly.
    add_executable(test_web_block tests/test_web_block.c)
    set_target_properties(test_web_block PROPERTIES SUFFIX ".wasm")
    target_include_directories(test_web_block PRIVATE src ${SDLOP_WEB_GENERATED})
    target_link_libraries(test_web_block PRIVATE sdlop m)
    target_link_options(test_web_block PRIVATE ${SDLOP_WEB_LINK_OPTIONS})
    # a sleep on a DOM callback path: the watch runs inside SDL_PushEvent() from
    # sdlop_web_on_key(), so with JSPI that handler has to be called through
    # WebAssembly.promising as well (without it the sleep spins instead)
    add_test(NAME test_web_dom_sleep_browser
             COMMAND ${SDLOP_NODE_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/run_browser_test.mjs .
                     --module test_web_dom_sleep.wasm)
    add_test(NAME test_web_block_browser
             COMMAND ${SDLOP_NODE_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/run_browser_test.mjs .
                     --module test_web_block.wasm --alive 2 --finish --timeout 60)
    # ---- threaded web tests (only with -DSDLOP_WEB_THREADS=ON) ----
    # Separate artifacts (test_threads_web.wasm) linked against sdlop_threads
    # with the shared-memory link line; the C assertions are a subset of
    # tests/test_threads.c that Phase 0 actually proved on wasm (see
    # docs/web-threads-feasibility.md for what is and is not measured).
    if(SDLOP_WEB_THREADS)
      add_executable(test_threads_web tests/test_threads_web.c)
      set_target_properties(test_threads_web PROPERTIES SUFFIX ".wasm")
      target_link_libraries(test_threads_web PRIVATE sdlop_threads sdlop_web_alloc)
      target_include_directories(test_threads_web PRIVATE src ${SDLOP_WEB_GENERATED})
      target_compile_options(test_threads_web PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      target_link_options(test_threads_web PRIVATE ${SDLOP_WEB_THREAD_LINK_OPTIONS})
      # node: no headers needed, same C assertions (run_node_test loads the
      # bytes, so the threaded path in loadSDLop runs exactly as in a browser)
      add_test(NAME test_threads_web
               COMMAND ${SDLOP_NODE_EXECUTABLE}
                       ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/run_node_test.mjs
                       test_threads_web.wasm)
      # the mechanism itself, without a browser: the module imports
      # env.memory (shared), imports sdlop_host_thread_spawn, and carries the
      # atomics target feature - and the default test_web.wasm does none of
      # that, so a "threaded" artifact that is secretly threadless fails here.
      add_test(NAME test_threaded_module
               COMMAND ${SDLOP_NODE_EXECUTABLE}
                       ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/check_threaded_module.mjs .)
      # browser, on a cross-origin isolated page (--threads adds the COEP
      # header; COOP is already sent): the same C assertions plus main-thread
      # joins through JSPI
      add_test(NAME test_threads_web_browser
               COMMAND ${SDLOP_NODE_EXECUTABLE}
                       ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/run_browser_test.mjs .
                       --module test_threads_web.wasm --threads --timeout 120)
      # the same threaded module on a page WITHOUT isolation headers must be
      # refused with a readable error (loadSDLop throws before instantiation)
      add_test(NAME test_threads_web_no_isolation_browser
               COMMAND ${SDLOP_NODE_EXECUTABLE}
                       ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/run_browser_test.mjs .
                       --module test_threads_web.wasm --no-isolation
                       --expect-error "cross-origin isolated" --timeout 60)
    endif()
    set(SDLOP_BROWSER_TESTS
        test_web_browser test_web_frames_browser test_web_gl_browser
        test_web_rate_browser test_web_dom_sleep_browser
        test_web_block_browser test_web_webgpu_compute_browser
        test_web_webgpu_remap_browser test_web_webgpu_depth_browser
        test_web_webgpu_aspects_browser test_web_webgpu_surface_browser)
    if(SDLOP_WEB_THREADS)
      list(APPEND SDLOP_BROWSER_TESTS
           test_threads_web_browser test_threads_web_no_isolation_browser)
    endif()
    set_tests_properties(${SDLOP_BROWSER_TESTS} PROPERTIES TIMEOUT 180)
    # Each of these owns a Chromium with a software Vulkan adapter, so each one
    # claims a single slot: ctest then runs min(-j, slots) of them and never
    # more, which is the budget the parallelism note above is about. (Declaring
    # the *whole* budget on every test would make each one reserve the machine
    # and force the suite back to serial.)
    set_tests_properties(${SDLOP_BROWSER_TESTS} PROPERTIES PROCESSORS 1)
  endif()

  if(SDLop_BUILD_EXAMPLES)
    # The examples are what someone opens first on the web target, so they use
    # SDL_MAIN_USE_CALLBACKS there: a blocking main() loop freezes the tab.
    foreach(ex window surface_plasma snake webgpu_triangle)
      add_executable(${ex} examples/${ex}.c)
      set_target_properties(${ex} PROPERTIES SUFFIX ".wasm")
      target_link_libraries(${ex} PRIVATE sdlop m)
      target_link_options(${ex} PRIVATE ${SDLOP_WEB_LINK_OPTIONS})
    endforeach()
    # ... and that is tested, not assumed: load each example in a browser, wait
    # a few seconds and ask the page a question. A blocked module never answers.
    # (The harness exits as soon as the verdict is printed; it used to idle for
    # another ~8 s on Chromium's pipe handles, which is most of what these cost.)
    foreach(ex window surface_plasma snake webgpu_triangle)
      add_test(NAME example_${ex}_browser
               COMMAND ${SDLOP_NODE_EXECUTABLE}
                       ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/run_browser_test.mjs .
                       --module ${ex}.wasm --alive 3)
    endforeach()
    set_tests_properties(example_window_browser example_surface_plasma_browser
                         example_snake_browser example_webgpu_triangle_browser
                         PROPERTIES TIMEOUT 180 PROCESSORS 1)
  endif()

  return()
endif()

# ---------------------------------------------------------------------------
# Android build: single-window Vulkan video driver, JNI-surface-backed.
# No X11/Wayland/xkb/evdev/dbus - those are desktop Linux session concerns
# that do not exist in an Android app sandbox. Cross-compile with the NDK's
# own CMake toolchain file, e.g.:
#   cmake -B build-android -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK/build/cmake/android.toolchain.cmake \
#         -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-28 -DSDLop_BUILD_EXAMPLES=OFF -DSDLop_BUILD_TESTS=OFF
# ---------------------------------------------------------------------------
if(ANDROID)
  set(SDLop_ANDROID_SOURCES
    src/SDLop_core.c
    src/SDL_stdlib.c
    src/SDL_malloc.c
    src/SDL_qsort.c
    src/SDL_random.c
    src/SDL_crc.c
    src/SDL_getenv.c
    src/SDL_string.c
    src/SDL_iconv.c
    src/SDL_error.c
    src/SDL_log.c
    src/SDL_timer.c
    src/SDL_events.c
    src/SDL_events_queue.c
    src/SDL_properties.c
    src/SDL_hints.c
    src/SDL_events_desc.c
    src/SDL_events_categories.c
    src/SDL_clipboard.c
    src/SDL_dropevents.c
    src/SDL_thread.c
    src/SDL_tls.c
    src/SDL_atomic.c
    src/SDL_mutex.c
    src/SDL_misc.c
    src/SDL_guid.c
    src/SDL_power.c
    src/SDL_assert.c
    src/SDL_messagebox.c
    src/SDL_joystick.c
    src/SDL_joystick_objects.c
    src/SDL_gamepad.c
    # The joystick backend the rest of the tree links against. Without it
    # SDLOP_JoystickPump() (called from SDL_PumpEvents and SDL_joystick.c) has
    # no definition, and every Android consumer fails at link time with
    # "undefined symbol: SDLOP_JoystickPump" - which is what happened to the
    # bundled example the first time this configuration was built. evdev, not
    # the dummy backend: Android's /dev/input/event* nodes are the same evdev
    # devices desktop Linux has.
    src/SDL_joystick_evdev.c
    src/internal/sdlop_hidraw_ps.c
    src/internal/sdlop_hidraw_conn.c
    src/SDL_joystick_hidraw.c
    src/SDL_gamepad_mapping.c
    src/SDL_haptic.c
    src/SDL_haptic_dummy.c
    src/sensor/SDL_sensor.c
    src/sensor/SDL_sensor_windows.c
    src/sensor/SDL_sensor_web.c
    src/SDL_filesystem.c
    src/SDL_filesystem_ops.c
    src/SDL_userfolders.c
    src/SDL_main.c
    src/SDL_rect.c
    src/SDL_pixels.c
    src/SDL_pixels_colorspace.c
    src/SDL_palette.c
    src/SDL_blit.c
    src/SDL_blit_float.c
    src/SDL_rotate.c
    src/SDL_keyboard.c
    src/SDL_keyboard_layout.c
    src/SDL_keynames.c
    src/SDL_mouse.c
    src/SDL_cursor.c
    src/SDL_pen.c
    src/SDL_devices.c
    src/SDL_video.c
    src/SDL_window.c
    src/SDL_display.c
    src/SDL_desktop.c
    src/SDL_dialog.c
    src/SDL_ime_dbus.c
    src/internal/sdlop_platform.c
    src/internal/sdlop_evdev.c
    src/internal/sdlop_evdev_sensor.c
    src/internal/sdlop_evdev_worker.c
    src/internal/sdlop_evdev_poll.c
    src/internal/sdlop_dbus_stub_android.c
    src/SDL_surface.c
    src/SDL_window_surface.c
    src/SDL_surface_convert.c
    src/SDL_stretch.c
    src/SDL_fillrect.c
    src/SDL_surface_pixels.c
    src/SDL_gl.c
    src/SDL_vulkan.c
    src/video/dummy/sdlop_dummy.c
    src/video/offscreen/sdlop_offscreen.c
    src/video/offscreen/sdlop_offscreen_gl.c
    src/video/sdlop_vk_offload.c
    src/video/sdlop_vk_offload_readback.c
    src/video/sdlop_vk_offload_wrap.c
    src/video/sdlop_gl_offload.c
    src/video/sdlop_gl_offload_probe.c
    src/video/sdlop_gl_offload_readback.c
    src/video/sdlop_gpu_select.c
    src/video/sdlop_egl_dyn.c
    src/video/android/sdlop_android.c
    src/video/android/sdlop_android_window.c
    src/video/android/sdlop_android_vulkan.c
    src/video/android/sdlop_android_compat.c
    src/core/android/sdlop_android_jni.c
  )

  add_library(sdlop STATIC ${SDLop_ANDROID_SOURCES})
  add_library(SDLop::SDLop ALIAS sdlop)
  target_include_directories(sdlop PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
  target_include_directories(sdlop PRIVATE src)
  target_compile_definitions(sdlop PUBLIC SDLop_VIDEO_ANDROID=1)
  # Bionic lacks memfd_create() below API 30 and shm_open() entirely; neither
  # is reachable from the Android backend (no Wayland shm path), but
  # sdlop_portable.h's generic Linux fallback still has to compile. The
  # GNU-signature qsort_r() shim (sdlop_android_compat.c) is prototyped in
  # sdlop_internal.h under __ANDROID__, so no blanket warning suppression is
  # needed (a missing prototype anywhere else must still be a hard error).
  target_compile_definitions(sdlop PRIVATE SDLOP_HAVE_MEMFD_CREATE=0 SDLOP_HAVE_SHM_OPEN=0)
  target_link_libraries(sdlop PUBLIC m log android)

  if(SDLop_BUILD_EXAMPLES)
    add_subdirectory(examples/android_vulkan_window)
  endif()

  # This branch returns too - see the web branch above.
  sdlop_enable_lto(sdlop)
  set(SDLOP_TEST_LIB sdlop)
  return()
endif()

# ---------------------------------------------------------------------------
# HarmonyOS / OpenHarmony build: single-window video driver fed by ArkUI
# XComponent callbacks. Cross-compile with the SDK's own CMake and toolchain
# file (the NDK's, not the host's - see docs/harmonyos-research.md section 2):
#   $OHOS_SDK/native/build/cmake/
#   cmake -B build-ohos -DCMAKE_TOOLCHAIN_FILE=$OHOS_SDK/native/build/cmake/ohos.toolchain.cmake \
#         -DOHOS_ARCH=arm64-v8a -DOHOS_STL=c++_shared -DSDLop_BUILD_TESTS=OFF
#
# No X11, no Wayland, no xkbcommon and - unlike every other branch in this
# file - no evdev and no real D-Bus either (the shared Android stub supplies
# not-connected refusals; see the source list). An OHOS application has no /dev/input to read: the
# multimodal-input service owns the device nodes, and the ArkUI callbacks are
# the only input a sandboxed app can receive. That is a platform fact, not a
# configuration choice, which is why sdlop_evdev*.c and SDL_joystick_evdev.c are
# absent from the source list below and sdlop_rawinput_stub_ohos.c supplies the
# raw-input entry points instead (docs/harmonyos-status.md has the consequences
# for what SDLop guarantees on this platform).
# ---------------------------------------------------------------------------
if(OHOS OR CMAKE_SYSTEM_NAME STREQUAL "OHOS" OR CMAKE_SYSTEM_NAME STREQUAL "OpenHarmony")
  # SDLop_INPUT_BACKEND selects between two evdev worker designs, and neither
  # exists here. Saying so beats letting the option silently do nothing.
  if(NOT SDLop_INPUT_BACKEND STREQUAL "epoll")
    message(FATAL_ERROR
      "SDLop_INPUT_BACKEND=${SDLop_INPUT_BACKEND} is meaningless for HarmonyOS: this build has no "
      "evdev worker at all (input comes from ArkUI XComponent callbacks). Use -DSDLop_INPUT_BACKEND=epoll.")
  endif()

  set(SDLop_OHOS_SOURCES
    src/SDLop_core.c
    src/SDL_stdlib.c
    src/SDL_malloc.c
    src/SDL_qsort.c
    src/SDL_random.c
    src/SDL_crc.c
    src/SDL_getenv.c
    src/SDL_string.c
    src/SDL_iconv.c
    src/SDL_error.c
    src/SDL_log.c
    src/SDL_timer.c
    src/SDL_events.c
    src/SDL_events_queue.c
    src/SDL_properties.c
    src/SDL_hints.c
    src/SDL_events_desc.c
    src/SDL_events_categories.c
    src/SDL_clipboard.c
    src/SDL_dropevents.c
    src/SDL_thread.c
    src/SDL_tls.c
    src/SDL_atomic.c
    src/SDL_mutex.c
    src/SDL_misc.c
    src/SDL_guid.c
    src/SDL_power.c
    src/SDL_assert.c
    src/SDL_messagebox.c
    src/SDL_joystick.c
    src/SDL_joystick_objects.c
    # The dummy joystick backend, not evdev: HarmonyOS gamepads reach an app
    # through GameControllerKit (libohgame_controller), which is a later
    # milestone. SDLOP_JoystickPump() must exist for the link either way - the
    # Android branch above documents what happens when it does not.
    src/SDL_joystick_dummy_backend.c
    src/SDL_gamepad.c
    # SDL_gamepad.c references the mapping tables: the Android and generic
    # branches both carry this file, and omitting it loses the link.
    src/SDL_gamepad_mapping.c
    src/SDL_haptic.c
    src/SDL_haptic_dummy.c
    src/sensor/SDL_sensor.c
    src/sensor/SDL_sensor_windows.c
    src/sensor/SDL_sensor_web.c
    src/SDL_filesystem.c
    src/SDL_filesystem_ops.c
    src/SDL_userfolders.c
    src/SDL_main.c
    src/SDL_rect.c
    src/SDL_pixels.c
    src/SDL_pixels_colorspace.c
    src/SDL_palette.c
    src/SDL_blit.c
    src/SDL_blit_float.c
    src/SDL_rotate.c
    src/SDL_keyboard.c
    src/SDL_keyboard_layout.c
    src/SDL_keynames.c
    src/SDL_mouse.c
    src/SDL_cursor.c
    src/SDL_pen.c
    src/SDL_devices.c
    src/SDL_video.c
    src/SDL_window.c
    src/SDL_display.c
    src/SDL_desktop.c
    src/SDL_dialog.c
    src/SDL_ime_dbus.c
    # D-Bus session bus: there is no real one on OHOS, but SDL_desktop.c,
    # SDL_dialog.c and SDL_ime_dbus.c call into it unconditionally. The
    # shared Android stub (its guard also covers __OHOS__; the refusals are
    # platform-neutral) supplies the not-connected answers they fall back on.
    src/internal/sdlop_dbus_stub_android.c
    src/internal/sdlop_platform.c
    # Raw input: stubbed, not compiled (see the branch comment).
    src/internal/sdlop_rawinput_stub_ohos.c
    src/SDL_surface.c
    src/SDL_window_surface.c
    src/SDL_surface_convert.c
    src/SDL_stretch.c
    src/SDL_fillrect.c
    src/SDL_surface_pixels.c
    src/SDL_gl.c
    src/SDL_vulkan.c
    src/video/dummy/sdlop_dummy.c
    src/video/offscreen/sdlop_offscreen.c
    src/video/offscreen/sdlop_offscreen_gl.c
    src/video/sdlop_vk_offload.c
    src/video/sdlop_vk_offload_readback.c
    src/video/sdlop_vk_offload_wrap.c
    src/video/sdlop_gl_offload.c
    src/video/sdlop_gl_offload_probe.c
    src/video/sdlop_gl_offload_readback.c
    src/video/sdlop_gpu_select.c
    src/video/sdlop_egl_dyn.c
    src/video/ohos/sdlop_ohos.c
    src/video/ohos/sdlop_ohos_window.c
    src/video/ohos/sdlop_ohos_vulkan.c
    src/video/ohos/sdlop_ohos_opengl.c
    src/video/ohos/sdlop_ohos_clipboard.c
    src/core/ohos/sdlop_ohos_napi.c
  )

  add_library(sdlop STATIC ${SDLop_OHOS_SOURCES})
  add_library(SDLop::SDLop ALIAS sdlop)
  target_include_directories(sdlop PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
  target_include_directories(sdlop PRIVATE src)
  target_compile_definitions(sdlop PUBLIC SDLop_VIDEO_OHOS=1)
  # The SDK's musl sysroot exports neither <iconv.h> nor a shared-memory
  # namespace this build needs; SDLOP_HAVE_EVDEV is 0 (sdlop_portable.h), so no
  # evdev symbol is referenced. Setting these to 0 here - not probed, the OHOS
  # sysroot is known to lack all three - rather than relying on the fallback
  # block keeps the definition in one place, as the Android branch does.
  target_compile_definitions(sdlop PRIVATE
    SDLOP_HAVE_MEMFD_CREATE=0 SDLOP_HAVE_SHM_OPEN=0 SDLOP_HAVE_ICONV=0)
  # NDK libraries, by the names the SDK's link directories use. Each one is
  # load-bearing: ace_napi (Node-API), ace_ndk (ArkUI XComponent + UIInputEvent),
  # native_window (OHNativeWindow refcounting), native_display_manager (display
  # metrics), window_manager (system bars, keep-screen-on, cursor lock),
  # pasteboard + udmf (clipboard). hilog is not linked because nothing calls
  # OH_LOG_Print: SDL_Log() writes to stderr, and `hdc shell hilog` / the device
  # console already capture that for an app.
  #
  # Verified by CI at link time (tests/run_abi_check.sh plus `nm -u` on the
  # result); if the SDK renames one, that is the build that says so.
  target_link_libraries(sdlop PUBLIC
    libace_napi.z.so
    libace_ndk.z.so
    libnative_window.so
    libnative_display_manager.so
    libnative_window_manager.so
    libpasteboard.so
    libudmf.so
    m
    pthread)

  # Relative mouse mode needs OH_WindowManager_LockCursor, which is @since 22;
  # off unless the SDK being used actually has it (the CMake probe below is what
  # decides, so an API-16 build cannot accidentally gain a link dependency).
  include(CheckCSourceCompiles)
  check_c_source_compiles("
    #include <window_manager/oh_window.h>
    int main(void) { return (int)OH_WindowManager_LockCursor(0, 0); }
  " SDLOP_OHOS_HAVE_LOCK_CURSOR)
  if(SDLOP_OHOS_HAVE_LOCK_CURSOR)
    target_compile_definitions(sdlop PRIVATE SDLOP_OHOS_HAVE_LOCK_CURSOR=1)
  endif()

  # No example here yet. examples/android_vulkan_window/ is the model, but an
  # OHOS example needs an hvigor project (module.json5, EntryAbility.ets,
  # build-profile.json5) next to the C++, which is the packaging step described
  # in docs/harmonyos-research.md section 11 and not built yet.

  # This branch returns too - see the web branch above.
  sdlop_enable_lto(sdlop)
  set(SDLOP_TEST_LIB sdlop)
  return()
endif()

# ---------------------------------------------------------------------------
# KolibriOS build (i686, kos32-gcc + kolibri-libc): int 0x40 video + events.
#
# KolibriOS is a single-threaded target (the web model): no pthreads - the
# platform primitives are no-ops, the event pump polls SysFn10/11/23 and
# timers run on the main thread. Enable with the KolibriOS gcc toolchain in
# PATH, e.g.:
#   cmake -B build-kos -DCMAKE_SYSTEM_NAME=Generic -DSDLOP_KOS_BUILD=ON
#         -DCMAKE_C_COMPILER=kos32-gcc -DSDLop_BUILD_TESTS=OFF
# ---------------------------------------------------------------------------
if(SDLOP_KOS_BUILD)
  set(SDLop_KOS_SOURCES
    src/SDLop_core.c
    src/SDL_stdlib.c
    src/SDL_malloc.c
    src/SDL_qsort.c
    src/SDL_random.c
    src/SDL_crc.c
    src/SDL_getenv.c
    src/SDL_string.c
    src/SDL_iconv.c
    src/SDL_error.c
    src/SDL_log.c
    src/SDL_timer.c
    src/SDL_events.c
    src/SDL_events_queue.c
    src/SDL_properties.c
    src/SDL_hints.c
    src/SDL_events_desc.c
    src/SDL_events_categories.c
    src/SDL_clipboard.c
    src/SDL_dropevents.c
    src/SDL_thread.c
    src/SDL_tls.c
    src/SDL_atomic.c
    src/SDL_mutex.c
    src/SDL_misc.c
    src/SDL_guid.c
    src/SDL_power.c
    src/SDL_assert.c
    src/SDL_messagebox.c
    src/SDL_dbus.c
    src/SDL_dbus_marshal.c
    src/SDL_desktop.c
    src/SDL_dialog.c
    src/SDL_ime_dbus.c
    src/SDL_joystick.c
    src/SDL_joystick_objects.c
    src/SDL_gamepad.c
    src/SDL_gamepad_mapping.c
    src/SDL_joystick_dummy_backend.c
    src/SDL_haptic.c
    src/SDL_haptic_dummy.c
    src/sensor/SDL_sensor.c
    src/SDL_filesystem.c
    src/SDL_filesystem_ops.c
    src/SDL_userfolders.c
    src/SDL_main.c
    src/internal/sdlop_platform.c
    src/SDL_rect.c
    src/SDL_pixels.c
    src/SDL_pixels_colorspace.c
    src/SDL_palette.c
    src/SDL_blit.c
    src/SDL_blit_float.c
    src/SDL_rotate.c
    src/SDL_keyboard.c
    src/SDL_keyboard_layout.c
    src/SDL_keynames.c
    src/SDL_mouse.c
    src/SDL_cursor.c
    src/SDL_pen.c
    src/SDL_devices.c
    src/SDL_video.c
    src/SDL_window.c
    src/SDL_display.c
    src/SDL_surface.c
    src/SDL_window_surface.c
    src/SDL_surface_convert.c
    src/SDL_stretch.c
    src/SDL_fillrect.c
    src/SDL_surface_pixels.c
    src/video/dummy/sdlop_dummy.c
    src/video/offscreen/sdlop_offscreen.c
    src/video/offscreen/sdlop_offscreen_gl.c
    src/video/kolibri/sdlop_kolibri.c
    src/video/kolibri/sdlop_kolibri_events.c
    src/video/kolibri/sdlop_kolibri_stubs.c)

  add_library(sdlop STATIC ${SDLop_KOS_SOURCES})
  add_library(SDLop::SDLop ALIAS sdlop)
  target_include_directories(sdlop PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
  target_include_directories(sdlop PRIVATE src)
  target_compile_definitions(sdlop PUBLIC
    SDLOP_KOS=1 SDLop_VIDEO_KOLIBRI=1 SDLop_VIDEO_DUMMY=1)
  set(SDLop_KOS_SUBSYSTEM_DEFS)
  foreach(_sub JOYSTICK HAPTIC SENSOR VIDEO DIALOG)
    if(NOT SDL_${_sub})
      list(APPEND SDLop_KOS_SUBSYSTEM_DEFS SDL_${_sub}_DISABLED=1)
    endif()
  endforeach()
  target_compile_definitions(sdlop PRIVATE ${SDLop_KOS_SUBSYSTEM_DEFS})
  # kolibri-libc supplies libc/libm; no pthread, no dl, nothing else to link.
  sdlop_enable_lto(sdlop)
  set(SDLOP_TEST_LIB sdlop)
  return()
endif()

# ---------------------------------------------------------------------------
# Dependencies
#
# SDLop dlopen-s every optional library at run time (wayland-client,
# xkbcommon, EGL, libdrm, libgbm, libvulkan - see the *_dyn.c loaders), so the
# sdlop/sdlop_shared targets link ONLY pthread, dl and m. No -dev package may
# be required just to produce the library on systems where the corresponding
# library is absent.
#
# The checks below are build-time *header* probes for the drivers that are
# compiled into the core (mirrors SDL3: headers are needed to build a driver,
# the library is loaded with dlopen when the driver initializes):
#   wayland-client - headers + wayland.xml consumed by wayland-scanner
#   xkbcommon      - xkbcommon.h (enums/types for the dlopen'd symbols)
#   egl            - EGL/egl.h + eglext.h
#   gbm            - gbm.h
#   libdrm         - xf86drm.h + xf86drmMode.h (headers only: the libdrm
#                    library itself is dlopen'ed at run time - never linked)
#   xcb, xcb-shm, xcb-xkb, xcb-xinput, xcb-randr, xkbcommon-x11
#                  - X11 driver headers (optional: the driver is skipped when
#                    they are missing; SDLOP_VIDEO_X11=OFF disables it). The
#                    libraries are dlopen'ed when the driver initializes.
# libvulkan / glesv2 / wayland-server are needed ONLY by tests, examples and
# benchmarks; those targets are skipped (with a message) when absent - see
# below.
# ---------------------------------------------------------------------------
if(NOT WIN32)
  # Everything in this block needs pkg-config and POSIX system libraries; the
  # Windows build links only Win32 system libraries (see the WIN32 block below).
  find_package(PkgConfig REQUIRED)
# Each driver's headers are only required when that driver is being built, so
# -DSDL_WAYLAND=OFF really does build without wayland-client installed.
if(SDL_WAYLAND)
  pkg_check_modules(WAYLAND_CLIENT REQUIRED wayland-client)
else()
  message(STATUS "SDL_WAYLAND=OFF - not requiring wayland-client")
endif()
if(SDL_VIDEO)
  pkg_check_modules(XKBCOMMON REQUIRED xkbcommon)
else()
  # sdlop_xkb_dyn.h falls back to SDLOP_HAVE_XKBCOMMON 0 without the headers,
  # so a video-less build does not need them at all.
  message(STATUS "SDL_VIDEO=OFF - not requiring xkbcommon")
  pkg_check_modules(XKBCOMMON xkbcommon)
endif()
if(SDL_OPENGL)
  pkg_check_modules(EGL REQUIRED egl)
else()
  message(STATUS "SDL_OPENGL=OFF - not requiring egl")
endif()
if(SDL_KMSDRM)
  pkg_check_modules(GBM REQUIRED gbm)
  pkg_check_modules(LIBDRM REQUIRED libdrm)
else()
  message(STATUS "SDL_KMSDRM=OFF - not requiring gbm/libdrm")
endif()
# X11 keeps its older name SDLOP_VIDEO_X11 as an alias for SDL_X11, so existing
# build scripts that pass -DSDLOP_VIDEO_X11=OFF keep working.
if(DEFINED SDLOP_VIDEO_X11)
  set(SDL_X11 ${SDLOP_VIDEO_X11})
endif()
set(SDLOP_VIDEO_X11 ${SDL_X11})
if(SDL_X11)
  pkg_check_modules(X11_XCB xcb xcb-shm xcb-xkb xcb-xinput xcb-randr xcb-render xkbcommon-x11)
  if(NOT X11_XCB_FOUND)
    message(STATUS "xcb headers not found - building without the X11 driver")
    set(SDLOP_VIDEO_X11 OFF)
    set(SDL_X11 OFF)
  endif()
endif()
# GLES2 / Vulkan / wayland-server: optional, for tests/examples/benchmarks
pkg_check_modules(GLESV2 glesv2)
find_package(Vulkan QUIET)
pkg_check_modules(WAYLAND_SERVER wayland-server)

# wayland-scanner and the protocol descriptions are only needed to generate the
# Wayland driver's protocol glue, so SDL_WAYLAND=OFF must not require them.
if(SDL_WAYLAND)
  find_program(WAYLAND_SCANNER_EXECUTABLE wayland-scanner REQUIRED)
  pkg_check_modules(WAYLAND_PROTOCOLS REQUIRED wayland-protocols)
  pkg_get_variable(WAYLAND_PROTOCOLS_DIR wayland-protocols pkgdatadir)
  pkg_get_variable(WAYLAND_CLIENT_DIR wayland-client pkgdatadir)
else()
  message(STATUS "SDL_WAYLAND=OFF - skipping wayland-scanner and protocol generation")
endif()

# --- Wayland protocol generation (only when the driver is built) ---
if(SDL_WAYLAND)
  set(WL_GEN_DIR ${CMAKE_CURRENT_BINARY_DIR}/wayland-gen)
  file(MAKE_DIRECTORY ${WL_GEN_DIR})

  add_custom_command(
    OUTPUT ${WL_GEN_DIR}/wayland-client-protocol.h ${WL_GEN_DIR}/wayland-client-protocol.c
    COMMAND ${WAYLAND_SCANNER_EXECUTABLE} client-header
            ${WAYLAND_CLIENT_DIR}/wayland.xml
            ${WL_GEN_DIR}/wayland-client-protocol.h
    COMMAND ${WAYLAND_SCANNER_EXECUTABLE} code
            ${WAYLAND_CLIENT_DIR}/wayland.xml
            ${WL_GEN_DIR}/wayland-client-protocol.c
    DEPENDS ${WAYLAND_CLIENT_DIR}/wayland.xml)

  add_custom_command(
    OUTPUT ${WL_GEN_DIR}/xdg-shell-client-protocol.h ${WL_GEN_DIR}/xdg-shell-protocol.c
    COMMAND ${WAYLAND_SCANNER_EXECUTABLE} client-header
            ${WAYLAND_PROTOCOLS_DIR}/stable/xdg-shell/xdg-shell.xml
            ${WL_GEN_DIR}/xdg-shell-client-protocol.h
    COMMAND ${WAYLAND_SCANNER_EXECUTABLE} private-code
            ${WAYLAND_PROTOCOLS_DIR}/stable/xdg-shell/xdg-shell.xml
            ${WL_GEN_DIR}/xdg-shell-protocol.c
    DEPENDS ${WAYLAND_PROTOCOLS_DIR}/stable/xdg-shell/xdg-shell.xml)

  add_custom_command(
    OUTPUT ${WL_GEN_DIR}/pointer-constraints-client-protocol.h ${WL_GEN_DIR}/pointer-constraints-protocol.c
    COMMAND ${WAYLAND_SCANNER_EXECUTABLE} client-header
            ${WAYLAND_PROTOCOLS_DIR}/unstable/pointer-constraints/pointer-constraints-unstable-v1.xml
            ${WL_GEN_DIR}/pointer-constraints-client-protocol.h
    COMMAND ${WAYLAND_SCANNER_EXECUTABLE} private-code
            ${WAYLAND_PROTOCOLS_DIR}/unstable/pointer-constraints/pointer-constraints-unstable-v1.xml
            ${WL_GEN_DIR}/pointer-constraints-protocol.c
    DEPENDS ${WAYLAND_PROTOCOLS_DIR}/unstable/pointer-constraints/pointer-constraints-unstable-v1.xml)

  add_custom_command(
    OUTPUT ${WL_GEN_DIR}/relative-pointer-client-protocol.h ${WL_GEN_DIR}/relative-pointer-protocol.c
    COMMAND ${WAYLAND_SCANNER_EXECUTABLE} client-header
            ${WAYLAND_PROTOCOLS_DIR}/unstable/relative-pointer/relative-pointer-unstable-v1.xml
            ${WL_GEN_DIR}/relative-pointer-client-protocol.h
    COMMAND ${WAYLAND_SCANNER_EXECUTABLE} private-code
            ${WAYLAND_PROTOCOLS_DIR}/unstable/relative-pointer/relative-pointer-unstable-v1.xml
            ${WL_GEN_DIR}/relative-pointer-protocol.c
    DEPENDS ${WAYLAND_PROTOCOLS_DIR}/unstable/relative-pointer/relative-pointer-unstable-v1.xml)

  # optional window-management protocols (bound when the compositor offers
  # them): server-side decorations, idle inhibit, keyboard-shortcuts inhibit,
  # activation/attention
  set(SDLOP_WL_EXTRA_PROTOCOLS
    "xdg-decoration|unstable/xdg-decoration/xdg-decoration-unstable-v1.xml"
    "idle-inhibit|unstable/idle-inhibit/idle-inhibit-unstable-v1.xml"
    "keyboard-shortcuts-inhibit|unstable/keyboard-shortcuts-inhibit/keyboard-shortcuts-inhibit-unstable-v1.xml"
    "xdg-activation|staging/xdg-activation/xdg-activation-v1.xml"
    "viewporter|stable/viewporter/viewporter.xml"
    "primary-selection|unstable/primary-selection/primary-selection-unstable-v1.xml")
  set(SDLOP_WL_EXTRA_OUTPUTS)
  foreach(entry ${SDLOP_WL_EXTRA_PROTOCOLS})
    string(REPLACE "|" ";" parts "${entry}")
    list(GET parts 0 proto_name)
    list(GET parts 1 proto_xml)
    add_custom_command(
      OUTPUT ${WL_GEN_DIR}/${proto_name}-client-protocol.h ${WL_GEN_DIR}/${proto_name}-protocol.c
      COMMAND ${WAYLAND_SCANNER_EXECUTABLE} client-header
              ${WAYLAND_PROTOCOLS_DIR}/${proto_xml}
              ${WL_GEN_DIR}/${proto_name}-client-protocol.h
      COMMAND ${WAYLAND_SCANNER_EXECUTABLE} private-code
              ${WAYLAND_PROTOCOLS_DIR}/${proto_xml}
              ${WL_GEN_DIR}/${proto_name}-protocol.c
      DEPENDS ${WAYLAND_PROTOCOLS_DIR}/${proto_xml})
    list(APPEND SDLOP_WL_EXTRA_OUTPUTS
      ${WL_GEN_DIR}/${proto_name}-client-protocol.h ${WL_GEN_DIR}/${proto_name}-protocol.c)
  endforeach()

  # protocols newer than some distributions' wayland-protocols, vendored
  # like stock SDL3 does (src/video/wayland/protocols)
  set(SDLOP_WL_VENDORED_DIR ${CMAKE_SOURCE_DIR}/src/video/wayland/protocols)
  set(SDLOP_WL_VENDORED_PROTOCOLS
    fractional-scale-v1
    text-input-unstable-v3
    tablet-v2
    cursor-shape-v1
    xdg-toplevel-icon-v1
    xdg-dialog-v1
    alpha-modifier-v1
    pointer-warp-v1
    pointer-gestures-unstable-v1
    xdg-foreign-unstable-v2)
  foreach(proto_name ${SDLOP_WL_VENDORED_PROTOCOLS})
    set(proto_xml ${SDLOP_WL_VENDORED_DIR}/${proto_name}.xml)
    add_custom_command(
      OUTPUT ${WL_GEN_DIR}/${proto_name}-client-protocol.h ${WL_GEN_DIR}/${proto_name}-protocol.c
      COMMAND ${WAYLAND_SCANNER_EXECUTABLE} client-header ${proto_xml} ${WL_GEN_DIR}/${proto_name}-client-protocol.h
      COMMAND ${WAYLAND_SCANNER_EXECUTABLE} private-code ${proto_xml} ${WL_GEN_DIR}/${proto_name}-protocol.c
      DEPENDS ${proto_xml})
    add_custom_command(
      OUTPUT ${WL_GEN_DIR}/${proto_name}-server-protocol.h ${WL_GEN_DIR}/${proto_name}-server-protocol.c
      COMMAND ${WAYLAND_SCANNER_EXECUTABLE} server-header ${proto_xml} ${WL_GEN_DIR}/${proto_name}-server-protocol.h
      COMMAND ${WAYLAND_SCANNER_EXECUTABLE} private-code ${proto_xml} ${WL_GEN_DIR}/${proto_name}-server-protocol.c
      DEPENDS ${proto_xml})
    list(APPEND SDLOP_WL_EXTRA_OUTPUTS
      ${WL_GEN_DIR}/${proto_name}-client-protocol.h ${WL_GEN_DIR}/${proto_name}-protocol.c
      ${WL_GEN_DIR}/${proto_name}-server-protocol.h ${WL_GEN_DIR}/${proto_name}-server-protocol.c)
  endforeach()

  # server-side codegen (used only by tests/test_pointer_lock's mini compositor)
  add_custom_command(
    OUTPUT ${WL_GEN_DIR}/xdg-shell-server-protocol.h ${WL_GEN_DIR}/xdg-shell-server-protocol.c
    COMMAND ${WAYLAND_SCANNER_EXECUTABLE} server-header
            ${WAYLAND_PROTOCOLS_DIR}/stable/xdg-shell/xdg-shell.xml
            ${WL_GEN_DIR}/xdg-shell-server-protocol.h
    COMMAND ${WAYLAND_SCANNER_EXECUTABLE} private-code
            ${WAYLAND_PROTOCOLS_DIR}/stable/xdg-shell/xdg-shell.xml
            ${WL_GEN_DIR}/xdg-shell-server-protocol.c
    DEPENDS ${WAYLAND_PROTOCOLS_DIR}/stable/xdg-shell/xdg-shell.xml)

  add_custom_command(
    OUTPUT ${WL_GEN_DIR}/viewporter-server-protocol.h ${WL_GEN_DIR}/viewporter-server-protocol.c
    COMMAND ${WAYLAND_SCANNER_EXECUTABLE} server-header
            ${WAYLAND_PROTOCOLS_DIR}/stable/viewporter/viewporter.xml
            ${WL_GEN_DIR}/viewporter-server-protocol.h
    COMMAND ${WAYLAND_SCANNER_EXECUTABLE} private-code
            ${WAYLAND_PROTOCOLS_DIR}/stable/viewporter/viewporter.xml
            ${WL_GEN_DIR}/viewporter-server-protocol.c
    DEPENDS ${WAYLAND_PROTOCOLS_DIR}/stable/viewporter/viewporter.xml)

  add_custom_command(
    OUTPUT ${WL_GEN_DIR}/pointer-constraints-server-protocol.h ${WL_GEN_DIR}/pointer-constraints-server-protocol.c
    COMMAND ${WAYLAND_SCANNER_EXECUTABLE} server-header
            ${WAYLAND_PROTOCOLS_DIR}/unstable/pointer-constraints/pointer-constraints-unstable-v1.xml
            ${WL_GEN_DIR}/pointer-constraints-server-protocol.h
    COMMAND ${WAYLAND_SCANNER_EXECUTABLE} private-code
            ${WAYLAND_PROTOCOLS_DIR}/unstable/pointer-constraints/pointer-constraints-unstable-v1.xml
            ${WL_GEN_DIR}/pointer-constraints-server-protocol.c
    DEPENDS ${WAYLAND_PROTOCOLS_DIR}/unstable/pointer-constraints/pointer-constraints-unstable-v1.xml)

  add_custom_command(
    OUTPUT ${WL_GEN_DIR}/primary-selection-server-protocol.h ${WL_GEN_DIR}/primary-selection-server-protocol.c
    COMMAND ${WAYLAND_SCANNER_EXECUTABLE} server-header
            ${WAYLAND_PROTOCOLS_DIR}/unstable/primary-selection/primary-selection-unstable-v1.xml
            ${WL_GEN_DIR}/primary-selection-server-protocol.h
    COMMAND ${WAYLAND_SCANNER_EXECUTABLE} private-code
            ${WAYLAND_PROTOCOLS_DIR}/unstable/primary-selection/primary-selection-unstable-v1.xml
            ${WL_GEN_DIR}/primary-selection-server-protocol.c
    DEPENDS ${WAYLAND_PROTOCOLS_DIR}/unstable/primary-selection/primary-selection-unstable-v1.xml)

  add_custom_command(
    OUTPUT ${WL_GEN_DIR}/relative-pointer-server-protocol.h ${WL_GEN_DIR}/relative-pointer-server-protocol.c
    COMMAND ${WAYLAND_SCANNER_EXECUTABLE} server-header
            ${WAYLAND_PROTOCOLS_DIR}/unstable/relative-pointer/relative-pointer-unstable-v1.xml
            ${WL_GEN_DIR}/relative-pointer-server-protocol.h
    COMMAND ${WAYLAND_SCANNER_EXECUTABLE} private-code
            ${WAYLAND_PROTOCOLS_DIR}/unstable/relative-pointer/relative-pointer-unstable-v1.xml
            ${WL_GEN_DIR}/relative-pointer-server-protocol.c
    DEPENDS ${WAYLAND_PROTOCOLS_DIR}/unstable/relative-pointer/relative-pointer-unstable-v1.xml)

  # wlr virtual-pointer / zwp virtual-keyboard (vendored XMLs, not part of
  # wayland-protocols): used only by test_virtual_input and the developer
  # tools, generated on demand when one of them is built
  set(SDLOP_WL_VIRTUAL_POINTER_XML ${CMAKE_SOURCE_DIR}/tests/protocols/wlr-virtual-pointer-unstable-v1.xml)
  set(SDLOP_WL_VIRTUAL_KEYBOARD_XML ${CMAKE_SOURCE_DIR}/tests/protocols/virtual-keyboard-unstable-v1.xml)
  if (EXISTS ${SDLOP_WL_VIRTUAL_POINTER_XML} AND EXISTS ${SDLOP_WL_VIRTUAL_KEYBOARD_XML})
    set(SDLOP_WL_VIRTUAL_INPUT_PROTOCOLS ON)
    add_custom_command(
      OUTPUT ${WL_GEN_DIR}/wlr-virtual-pointer-client-protocol.h ${WL_GEN_DIR}/wlr-virtual-pointer-protocol.c
      COMMAND ${WAYLAND_SCANNER_EXECUTABLE} client-header ${SDLOP_WL_VIRTUAL_POINTER_XML}
              ${WL_GEN_DIR}/wlr-virtual-pointer-client-protocol.h
      COMMAND ${WAYLAND_SCANNER_EXECUTABLE} private-code ${SDLOP_WL_VIRTUAL_POINTER_XML}
              ${WL_GEN_DIR}/wlr-virtual-pointer-protocol.c
      DEPENDS ${SDLOP_WL_VIRTUAL_POINTER_XML})
    add_custom_command(
      OUTPUT ${WL_GEN_DIR}/virtual-keyboard-client-protocol.h ${WL_GEN_DIR}/virtual-keyboard-protocol.c
      COMMAND ${WAYLAND_SCANNER_EXECUTABLE} client-header ${SDLOP_WL_VIRTUAL_KEYBOARD_XML}
              ${WL_GEN_DIR}/virtual-keyboard-client-protocol.h
      COMMAND ${WAYLAND_SCANNER_EXECUTABLE} private-code ${SDLOP_WL_VIRTUAL_KEYBOARD_XML}
              ${WL_GEN_DIR}/virtual-keyboard-protocol.c
      DEPENDS ${SDLOP_WL_VIRTUAL_KEYBOARD_XML})
  else()
    set(SDLOP_WL_VIRTUAL_INPUT_PROTOCOLS OFF)
  endif()

  add_custom_target(sdlop_wayland_protocols
    DEPENDS ${WL_GEN_DIR}/wayland-client-protocol.h
            ${WL_GEN_DIR}/xdg-shell-client-protocol.h
            ${WL_GEN_DIR}/xdg-shell-protocol.c
            ${WL_GEN_DIR}/pointer-constraints-client-protocol.h
            ${WL_GEN_DIR}/pointer-constraints-protocol.c
            ${WL_GEN_DIR}/relative-pointer-client-protocol.h
            ${WL_GEN_DIR}/relative-pointer-protocol.c
            ${WL_GEN_DIR}/xdg-shell-server-protocol.h
            ${WL_GEN_DIR}/xdg-shell-server-protocol.c
            ${WL_GEN_DIR}/pointer-constraints-server-protocol.h
            ${WL_GEN_DIR}/pointer-constraints-server-protocol.c
            ${WL_GEN_DIR}/relative-pointer-server-protocol.h
            ${WL_GEN_DIR}/relative-pointer-server-protocol.c
            ${WL_GEN_DIR}/primary-selection-server-protocol.h
            ${WL_GEN_DIR}/primary-selection-server-protocol.c
            ${SDLOP_WL_EXTRA_OUTPUTS})

endif()
# ---------------------------------------------------------------------------
# Library
# ---------------------------------------------------------------------------
endif()  # NOT WIN32: POSIX dependencies

set(SDLop_SOURCES
  src/SDLop_core.c
  src/SDL_stdlib.c
  src/SDL_malloc.c
  src/SDL_qsort.c
  src/SDL_random.c
  src/SDL_crc.c
  src/SDL_getenv.c
  src/SDL_string.c
  src/SDL_iconv.c
  src/SDL_error.c
  src/SDL_log.c
  src/SDL_timer.c
  src/SDL_events.c
  src/SDL_events_queue.c
  src/SDL_properties.c
  src/SDL_hints.c
  src/SDL_events_desc.c
  src/SDL_events_categories.c
  src/SDL_clipboard.c
  src/SDL_dropevents.c
  src/SDL_thread.c
  src/SDL_tls.c
  src/SDL_atomic.c
  src/SDL_mutex.c
  src/SDL_misc.c
  src/SDL_guid.c
  src/SDL_power.c
  src/SDL_assert.c
  src/SDL_messagebox.c
  src/SDL_joystick.c
  src/SDL_joystick_objects.c
  src/SDL_gamepad.c
  src/SDL_gamepad_mapping.c
  src/SDL_haptic.c
  src/SDL_haptic_dummy.c
  src/sensor/SDL_sensor.c
  src/sensor/SDL_sensor_windows.c
  src/sensor/SDL_sensor_web.c
  src/SDL_filesystem.c
  src/SDL_filesystem_ops.c
  src/SDL_userfolders.c
  src/SDL_main.c
  src/SDL_rect.c
  src/SDL_pixels.c
  src/SDL_pixels_colorspace.c
  src/SDL_palette.c
  src/SDL_blit.c
  src/SDL_blit_float.c
  src/SDL_rotate.c
  src/SDL_keyboard.c
  src/SDL_keyboard_layout.c
  src/SDL_keynames.c
  src/SDL_mouse.c
  src/SDL_cursor.c
  src/SDL_pen.c
  src/SDL_devices.c
  src/SDL_video.c
  src/SDL_window.c
  src/SDL_display.c
  src/SDL_dbus.c
  src/SDL_dbus_marshal.c
  src/SDL_ime_dbus.c
  src/SDL_desktop.c
  src/internal/sdlop_platform.c
  src/SDL_dialog.c
  src/SDL_surface.c
  src/SDL_window_surface.c
  src/SDL_surface_convert.c
  src/SDL_stretch.c
  src/SDL_fillrect.c
  src/SDL_surface_pixels.c
  src/SDL_gl.c
  src/SDL_vulkan.c
  src/internal/sdlop_evdev.c
  src/internal/sdlop_evdev_sensor.c
  src/internal/sdlop_evdev_worker.c
  src/internal/sdlop_evdev_poll.c
  src/sdlop_xkb_dyn.c
  src/video/sdlop_gl_offload.c
  src/video/sdlop_gl_offload_probe.c
  src/video/sdlop_gl_offload_readback.c
  src/video/sdlop_gpu_select.c
  src/video/sdlop_vk_offload.c
  src/video/sdlop_vk_offload_readback.c
  src/video/sdlop_vk_offload_wrap.c
  src/video/sdlop_egl_dyn.c
  src/video/sdlop_xcursor.c
  src/video/sdlop_xcursor_system.c
  src/video/dummy/sdlop_dummy.c
  src/video/offscreen/sdlop_offscreen.c
  src/video/offscreen/sdlop_offscreen_gl.c
)

if(SDL_WAYLAND)
  list(APPEND SDLop_SOURCES
    src/video/wayland/sdlop_wayland.c
    src/video/wayland/sdlop_wayland_xdg.c
    src/video/wayland/sdlop_wayland_keyboard.c
    src/video/wayland/sdlop_wayland_pointer.c
    src/video/wayland/sdlop_wayland_touch.c
    src/video/wayland/sdlop_wayland_output.c
    src/video/wayland/sdlop_wayland_seat.c
    src/video/wayland/sdlop_wayland_shm.c
    src/video/wayland/sdlop_wayland_window.c
    src/video/wayland/sdlop_wayland_clipboard.c
    src/video/wayland/sdlop_wayland_textinput.c
    src/video/wayland/sdlop_wayland_tablet.c
    src/video/wayland/sdlop_wayland_dyn.c
    src/video/wayland/sdlop_wayland_gl.c
    src/video/wayland/sdlop_wayland_vulkan.c
    src/video/wayland/sdlop_wayland_protos.c)
endif()
if(SDL_KMSDRM)
  list(APPEND SDLop_SOURCES
    src/video/kmsdrm/sdlop_kmsdrm.c
    src/video/kmsdrm/sdlop_kmsdrm_events.c
    src/video/kmsdrm/sdlop_kmsdrm_vt.c
    src/video/kmsdrm/sdlop_kmsdrm_display.c
    src/video/kmsdrm/sdlop_kmsdrm_scanout.c
    src/video/kmsdrm/sdlop_kmsdrm_cursor.c
    src/video/kmsdrm/sdlop_kmsdrm_atomic.c
    src/video/kmsdrm/sdlop_kmsdrm_dyn.c
    src/video/kmsdrm/sdlop_kmsdrm_gl.c
    src/video/kmsdrm/sdlop_kmsdrm_present.c
    src/video/kmsdrm/sdlop_kmsdrm_vulkan.c)
endif()
if(SDL_FBDEV)
  list(APPEND SDLop_SOURCES src/video/fbdev/sdlop_fbdev.c)
  list(APPEND SDLop_SOURCES src/video/fbdev/sdlop_fbdev_paint.c src/video/fbdev/sdlop_fbdev_vt.c)
endif()
# Which joystick backend gets compiled. SDL_JOYSTICK=OFF still keeps the core
# (src/SDL_joystick.c) so the public API stays callable and linked -- that is
# what SDL does with its dummy driver when a subsystem is disabled -- but the
# evdev backend is not built at all.
if(SDL_JOYSTICK AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  list(APPEND SDLop_SOURCES src/SDL_joystick_evdev.c)
  # The hidraw backend is Linux-only for the same reason evdev is: it reads
  # /sys/class/hidraw and /dev/hidraw*, and linux/hidraw.h does not exist on
  # MinGW. The decoder is portable and stays available on every platform.
  list(APPEND SDLop_SOURCES
       src/internal/sdlop_hidraw_ps.c
       src/internal/sdlop_hidraw_conn.c
       src/SDL_joystick_hidraw.c)
else()
  list(APPEND SDLop_SOURCES src/SDL_joystick_dummy_backend.c)
endif()

# The subsystem switches reach the C code as SDL's own DISABLED macros, so a
# source file can ask "is this subsystem off?" exactly as it would in SDL3.
set(SDLop_SUBSYSTEM_DEFS)
foreach(_sub JOYSTICK HAPTIC SENSOR VIDEO DIALOG)
  if(NOT SDL_${_sub})
    list(APPEND SDLop_SUBSYSTEM_DEFS SDL_${_sub}_DISABLED=1)
  endif()
endforeach()

set(SDLop_VIDEO_DEFS SDLop_VIDEO_DUMMY=1)
if(SDL_WAYLAND)
  list(APPEND SDLop_VIDEO_DEFS SDLop_VIDEO_WAYLAND=1)
endif()
if(SDL_KMSDRM)
  list(APPEND SDLop_VIDEO_DEFS SDLop_VIDEO_KMSDRM=1)
endif()
if(SDL_FBDEV)
  list(APPEND SDLop_VIDEO_DEFS SDLop_VIDEO_FBDEV=1)
endif()
if(SDL_X11)
  list(APPEND SDLop_SOURCES
    src/video/x11/sdlop_x11.c
    src/video/x11/sdlop_x11_framebuffer.c
    src/video/x11/sdlop_x11_keyboard.c
    src/video/x11/sdlop_x11_modes.c
    src/video/x11/sdlop_x11_window.c
    src/video/x11/sdlop_x11_window_mgmt.c
    src/video/x11/sdlop_x11_mouse.c
    src/video/x11/sdlop_x11_events.c
    src/video/x11/sdlop_x11_dyn.c
    src/video/x11/sdlop_x11_gl.c
    src/video/x11/sdlop_x11_glx.c
    src/video/x11/sdlop_x11_clipboard.c
    src/video/x11/sdlop_x11_dnd.c
    src/video/x11/sdlop_x11_xsettings.c
    src/video/x11/sdlop_x11_pen.c
    src/video/x11/sdlop_x11_xim.c
    src/video/x11/sdlop_x11_vulkan.c)
  list(APPEND SDLop_VIDEO_DEFS SDLop_VIDEO_X11=1)
endif()

if(WIN32)
  # The Win32 driver, the POSIX-name shims it needs, and the VK -> SDL3 keycode
  # table. Everything above is POSIX-only and is removed here.
  list(APPEND SDLop_SOURCES
    src/internal/sdlop_win32_compat.c
    src/internal/sdlop_rawinput_win32.c
    src/SDL_win32_keymap.c
    src/video/windows/sdlop_windows.c
    src/video/windows/sdlop_windows_clipboard.c
    src/video/windows/sdlop_windows_keyboard.c
    src/video/windows/sdlop_windows_msg.c
    src/video/windows/sdlop_windows_window.c
    src/video/windows/sdlop_windows_framebuffer.c
    src/video/windows/sdlop_windows_mouse.c
    src/video/windows/sdlop_windows_gl.c
    src/video/windows/sdlop_windows_ime.c
    src/video/windows/sdlop_windows_vulkan.c
    src/video/sdlop_gl_offload_win32.c
    src/video/sdlop_vk_offload_win32.c
    src/internal/sdlop_dbus_stub_win32.c)
  list(REMOVE_ITEM SDLop_SOURCES
    src/video/wayland/sdlop_wayland.c
    src/video/wayland/sdlop_wayland_xdg.c
    src/video/wayland/sdlop_wayland_keyboard.c
    src/video/wayland/sdlop_wayland_pointer.c
    src/video/wayland/sdlop_wayland_touch.c
    src/video/wayland/sdlop_wayland_output.c
    src/video/wayland/sdlop_wayland_seat.c
    src/video/wayland/sdlop_wayland_shm.c
    src/video/wayland/sdlop_wayland_window.c
    src/video/wayland/sdlop_wayland_dyn.c
    src/video/wayland/sdlop_wayland_protos.c
    src/video/wayland/sdlop_wayland_gl.c
    src/video/wayland/sdlop_wayland_vulkan.c
    src/video/wayland/sdlop_wayland_clipboard.c
    src/video/wayland/sdlop_wayland_tablet.c
    src/video/wayland/sdlop_wayland_textinput.c
    src/video/kmsdrm/sdlop_kmsdrm.c
    src/video/kmsdrm/sdlop_kmsdrm_events.c
    src/video/kmsdrm/sdlop_kmsdrm_vt.c
    src/video/kmsdrm/sdlop_kmsdrm_display.c
    src/video/kmsdrm/sdlop_kmsdrm_scanout.c
    src/video/kmsdrm/sdlop_kmsdrm_cursor.c
    src/video/kmsdrm/sdlop_kmsdrm_atomic.c
    src/video/kmsdrm/sdlop_kmsdrm_dyn.c
    src/video/kmsdrm/sdlop_kmsdrm_gl.c
    src/video/kmsdrm/sdlop_kmsdrm_present.c
    src/video/kmsdrm/sdlop_kmsdrm_vulkan.c
    src/video/fbdev/sdlop_fbdev.c
    src/video/fbdev/sdlop_fbdev_paint.c
    src/video/fbdev/sdlop_fbdev_vt.c
    src/video/x11/sdlop_x11.c
    src/video/x11/sdlop_x11_framebuffer.c
    src/video/x11/sdlop_x11_keyboard.c
    src/video/x11/sdlop_x11_modes.c
    src/video/x11/sdlop_x11_window.c
    src/video/x11/sdlop_x11_window_mgmt.c
    src/video/x11/sdlop_x11_mouse.c
    src/video/x11/sdlop_x11_events.c
    src/video/x11/sdlop_x11_dyn.c
    src/video/x11/sdlop_x11_gl.c
    src/video/x11/sdlop_x11_glx.c
    src/video/x11/sdlop_x11_clipboard.c
    src/video/x11/sdlop_x11_dnd.c
    src/video/x11/sdlop_x11_xsettings.c
    src/video/x11/sdlop_x11_pen.c
    src/video/x11/sdlop_x11_xim.c
    src/video/x11/sdlop_x11_vulkan.c
    src/video/sdlop_evdev.c
    src/video/sdlop_xcursor.c
    src/video/sdlop_xcursor_system.c
    src/internal/sdlop_evdev.c
    src/internal/sdlop_evdev_sensor.c
    src/internal/sdlop_evdev_worker.c
    src/internal/sdlop_evdev_poll.c
    src/sdlop_xkb_dyn.c
    src/video/sdlop_egl_dyn.c
    src/video/sdlop_gl_offload.c
    src/video/sdlop_gl_offload_probe.c
    src/video/sdlop_gl_offload_readback.c
    src/video/sdlop_gpu_select.c
    src/video/sdlop_vk_offload.c
    src/video/sdlop_vk_offload_readback.c
    src/video/sdlop_vk_offload_wrap.c
    src/SDL_dbus.c)
  set(SDLop_VIDEO_DEFS SDLop_VIDEO_WINDOWS=1)
endif()

# SDL3-style dynamic loading: wayland-client, xkbcommon and EGL are dlopen-ed
# at runtime, NOT linked - SDLop loads (and its other drivers work) on systems
# where those libraries are absent.
if(WIN32)
  # dlopen/pthread are emulated on Win32; these are the system libraries the
  # Win32 driver and the compat layer call into.
  set(SDLop_LIB_DEPS
    user32
    gdi32
    opengl32
    ws2_32
    shell32
    ole32
    uuid
    version
    imm32
    winmm
    dwmapi
    setupapi
    sensorsapi)
else()
  set(SDLop_LIB_DEPS
    pthread
    dl
    m)
endif()
# dlopen-ed at run time - the core targets link none of these libraries.
# Only their header search paths are needed.
set(SDLop_LIB_INCS
  ${WAYLAND_CLIENT_INCLUDE_DIRS}
  ${XKBCOMMON_INCLUDE_DIRS}
  ${EGL_INCLUDE_DIRS}
  ${GBM_INCLUDE_DIRS}
  ${LIBDRM_INCLUDE_DIRS}
  ${X11_XCB_INCLUDE_DIRS})

# ---------------------------------------------------------------------------
# One compilation, two libraries.
#
# The static and shared libraries are built from the same 51 sources, and until
# this was an OBJECT library each source was compiled TWICE - on a 2-core
# machine that was 13.5 s of a 19.3 s clean build, i.e. more than the entire
# rest of the build put together. The objects are compiled once here and both
# libraries link the same ones.
#
# What this constrains: an OBJECT library's objects are shared, so the two
# libraries can no longer differ in anything that changes code generation -
# defines, include paths, options. They already agreed on the video/subsystem
# defines; per-target defines that remain (DLL_EXPORT, SDLOP_THREADS_BACKEND,
# SDLOP_EXPORT_LINUX_API) were checked and are applied to the object library
# only where both targets need them, or left on the consuming target when they
# affect nothing that is compiled here (DLL_EXPORT only decorates declarations
# that the linker resolves; see the Windows note below).
# ---------------------------------------------------------------------------
# These have to be known before the object library is declared: they change
# code generation, and an OBJECT library's objects are compiled once and shared
# by both libraries, so a per-target define on sdlop_shared now does nothing.
# DLL_EXPORT changes SDL_DECLSPEC to __declspec(dllexport), which is emitted
# into every object that includes a public header, so it is a property of the
# compilation. SDLOP_EXPORT_LINUX_API gives the two Linux-only
# SDL_SetLinuxThreadPriority* stubs a dllexport declaration to define against;
# it does not make them visible to applications.
set(SDLOP_NEEDS_DLL_EXPORT FALSE)
set(SDLOP_NEEDS_EXPORT_LINUX_API FALSE)
if(WIN32)
  set(SDLOP_NEEDS_DLL_EXPORT TRUE)
  set(SDLOP_NEEDS_EXPORT_LINUX_API TRUE)
endif()

add_library(sdlop_objects OBJECT ${SDLop_SOURCES})
if(SDL_WAYLAND AND NOT WIN32)
  add_dependencies(sdlop_objects sdlop_wayland_protocols)
endif()
target_include_directories(sdlop_objects PRIVATE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  src
  src/video/wayland
  src/video/kmsdrm
  ${WL_GEN_DIR}
  ${SDLop_LIB_INCS})
# An undefined variable in target_compile_definitions expands to nothing and
# configures happily: typing SDL_VIDEO_DEFS instead of SDLop_VIDEO_DEFS here
# compiled the whole library with no per-driver defines at all, which looked
# like a working build until the fbdev test could not find its driver. Say so
# now instead of debugging it later.
# A variable name CMake has never heard of expands to nothing and configures
# happily - that is how the whole library once got compiled with no per-driver
# defines at all (SDL_VIDEO_DEFS typed for SDLop_VIDEO_DEFS), which looked like
# a working build until a test could not find its driver. Check the names this
# block depends on exist at all, rather than trusting the spelling at the call.
foreach(_var SDLop_SOURCES)
  if(NOT DEFINED ${_var})
    message(FATAL_ERROR "${_var} is not set - the library would be built empty")
  endif()
endforeach()
target_compile_definitions(sdlop_objects PRIVATE
  ${SDLop_VIDEO_DEFS} ${SDLop_SUBSYSTEM_DEFS})
if(SDLOP_NEEDS_DLL_EXPORT)
  target_compile_definitions(sdlop_objects PRIVATE DLL_EXPORT)
endif()
if(SDLOP_NEEDS_EXPORT_LINUX_API)
  target_compile_definitions(sdlop_objects PRIVATE SDLOP_EXPORT_LINUX_API)
endif()

add_library(sdlop STATIC $<TARGET_OBJECTS:sdlop_objects>)
add_library(SDLop::SDLop ALIAS sdlop)
if(SDL_WAYLAND AND NOT WIN32)
  add_dependencies(sdlop sdlop_wayland_protocols)
endif()

target_include_directories(sdlop PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_link_libraries(sdlop PUBLIC ${SDLop_LIB_DEPS})
target_compile_definitions(sdlop PUBLIC ${SDLop_VIDEO_DEFS} ${SDLop_SUBSYSTEM_DEFS})

add_library(sdlop_shared SHARED $<TARGET_OBJECTS:sdlop_objects>)
if(SDL_WAYLAND AND NOT WIN32)
  add_dependencies(sdlop_shared sdlop_wayland_protocols)
endif()
set_target_properties(sdlop_shared PROPERTIES OUTPUT_NAME SDLop)
if(WIN32)
  # The static library is sdlop.lib; a DLL named SDLop produces the import
  # library SDLop.lib. NTFS is case-insensitive, so those are the SAME FILE and
  # whichever links last overwrites the other. The symptom is confusing
  # rather than obvious: sdlop.lib becomes a 2 KB import library, so every
  # test linking the static target suddenly has hundreds of unresolved SDLOP_*
  # and libc symbols that are plainly defined in the sources.
  # Give the DLL an ARCHIVE output name that cannot collide. The DLL itself
  # stays SDLop.dll, which is what users load.
  set_target_properties(sdlop_shared PROPERTIES ARCHIVE_OUTPUT_NAME SDLop_import)
endif()
if(WIN32)
  # See SDLOP_NEEDS_DLL_EXPORT above: the flag is computed before the object
  # library so that it applies to the compilation, and documented here.
  # Without this SDL_DECLSPEC is empty on Windows and the exports come from
  # auto-export, which not every linker pairs with tools/sdlop.sym: GNU ld
  # applies the version script to PE and lld ignores it silently, so the same
  # tree could export 318 internal SDLOP_* symbols or not depending on who
  # linked it. With DLL_EXPORT every exported function says so itself.
  # The two SDL_SetLinuxThreadPriority* functions exist in the Windows DLL as
  # "only available on Linux" stubs, so they need a dllexport declaration to
  # define against. This macro only adds those two declarations; it does not
  # make them visible to applications, which is why it is private here and is
  # not part of the installed/public header set.
endif()
target_include_directories(sdlop_shared PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_link_libraries(sdlop_shared PUBLIC ${SDLop_LIB_DEPS})
target_compile_definitions(sdlop_shared PUBLIC ${SDLop_VIDEO_DEFS} ${SDLop_SUBSYSTEM_DEFS})

# These change code generation in src/SDL_thread.c, so they have to reach the
# object library - a per-target define on sdlop/sdlop_shared would now do
# nothing at all, which is exactly the silent-kind of breakage a shared object
# library introduces.
if(SDLop_INPUT_BACKEND STREQUAL "threads" AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_compile_definitions(sdlop_objects PRIVATE SDLOP_THREADS_BACKEND)
endif()

# The library is what LTO is for. The tests are not.
#
# sdlop_enable_lto() calls add_compile_options/add_link_options, which are
# directory-scoped, so every test and example compiled after this point used to
# inherit -flto=auto as well. With CMake's INTERPROCEDURAL_OPTIMIZATION on the
# object library the archive holds *only* bitcode (-fno-fat-lto-objects), so each
# one of the 86 test links had to re-run the whole link-time optimiser over the
# library: measured at 2.85 s per test against 35 ms without, and 415 s of the
# 430 s Release+LTO build. Nothing is gained - a test's own code is one
# translation unit and the assertions are the same either way.
#
# So: the library keeps LTO, and the archive is built with fat objects, which
# carry machine code *and* bytecode. The library link still finds the bytecode
# and optimises across it; a test link finds machine code and links in
# milliseconds, without invoking LTO at all.
#
# This has to be spelled out rather than left to INTERPROCEDURAL_OPTIMIZATION:
# CMake appends -fno-fat-lto-objects *after* any user flags when IPO is enabled
# (verified in build.ninja), and last flag wins, so the fat flag has to be added
# after that and IPO has to be off.
if(SDLOP_LTO AND NOT CMAKE_BUILD_TYPE STREQUAL "Debug" AND CMAKE_C_COMPILER_ID STREQUAL "GNU")
  # GNU: keep the object archive fat, then do the LTO work at link time.
  target_compile_options(sdlop_objects PRIVATE -flto=auto -ffat-lto-objects)
  set_target_properties(sdlop_objects PROPERTIES INTERPROCEDURAL_OPTIMIZATION FALSE)
  target_compile_options(sdlop PRIVATE -flto=auto)
  set_target_properties(sdlop PROPERTIES INTERPROCEDURAL_OPTIMIZATION FALSE)
  target_link_options(sdlop PRIVATE -flto=auto)
  target_compile_options(sdlop_shared PRIVATE -flto=auto)
  set_target_properties(sdlop_shared PROPERTIES INTERPROCEDURAL_OPTIMIZATION FALSE)
  target_link_options(sdlop_shared PRIVATE -flto=auto)
  message(STATUS "SDLop: LTO enabled (gcc -flto=auto, fat objects so tests link without LTO)")
else()
  sdlop_enable_lto(sdlop_objects)
  sdlop_enable_lto(sdlop)
  sdlop_enable_lto(sdlop_shared)
endif()

# Tests link this target. See SDLOP_TEST_LINK above for why shared is worth
# building at all: it is the only configuration where a missing export is a
# link error rather than a silently-inlined call.
# 95 of the 127 test sources call nothing but public SDL_* API, so they can be
# built against the shared library as-is. The other 32 reach into internals
# (SDLOP_SendKeyboardKey, the D-Bus parser, the event queue...) that the
# version script deliberately hides, so they can only ever link statically -
# that is not a limitation to work around, it is what "internal" means.
if(SDLOP_TEST_LINK STREQUAL "static")
  set(SDLOP_TEST_LIB sdlop)
elseif(SDLOP_TEST_LINK STREQUAL "shared")
  set(SDLOP_TEST_LIB sdlop_shared)
  # Tests linked against the shared library have to find it at run time. Set
  # RPATH on the build tree rather than installing anything: without this every
  # test fails at exec with "error while loading shared libraries: libSDLop.so.0",
  # which looks like a broken suite rather than a missing search path.
  set(CMAKE_BUILD_RPATH "${CMAKE_BINARY_DIR}" CACHE STRING "" FORCE)
  set(CMAKE_INSTALL_RPATH_USE_LINK_PATH ON CACHE BOOL "" FORCE)
elseif(SDLOP_TEST_LINK STREQUAL "both")
  set(SDLOP_TEST_LIB sdlop)
  option(SDLOP_TEST_SHARED_VARIANT
    "Also build a _shared variant of every test that uses only public API" ON)
  set(CMAKE_BUILD_RPATH "${CMAKE_BINARY_DIR}" CACHE STRING "" FORCE)
  set(CMAKE_INSTALL_RPATH_USE_LINK_PATH ON CACHE BOOL "" FORCE)
else()
  message(FATAL_ERROR "SDLOP_TEST_LINK='${SDLOP_TEST_LINK}' is not static, shared or both")
endif()
message(STATUS "SDLop: tests link the ${SDLOP_TEST_LINK} library (${SDLOP_TEST_LIB})")
# A Debug library and a Release test (or the reverse) is a configuration that
# builds happily and then asserts on its own build flags - src/internal grows
# SDLOP_ASSERT_LEVEL differences that the tests read back. Say which one is in
# play so a CI matrix that got the pairing wrong is obvious in the log.
if(NOT CMAKE_BUILD_TYPE)
  message(WARNING "SDLop: CMAKE_BUILD_TYPE is empty - neither a debug nor an "
                  "optimised build; set it explicitly in CI")
endif()

# Build <name>_shared alongside <name>, linked against libSDLop.so. Only used by
# SDLOP_TEST_LINK=both, and only for sources that touch no internals: linking a
# test that calls SDLOP_* against a library that hides them fails with 200
# undefined references, so "just build everything twice" does not work and the
# choice has to be made per test.
function(sdlop_add_shared_variant name)
  if(NOT SDLOP_TEST_SHARED_VARIANT)
    return()
  endif()
  if(NOT SDLOP_TEST_LIB STREQUAL "sdlop")
    return()
  endif()
  set(_src "${CMAKE_CURRENT_SOURCE_DIR}/tests/${name}.c")
  if(NOT EXISTS "${_src}")
    set(_src "${CMAKE_CURRENT_SOURCE_DIR}/examples/${name}.c")
  endif()
  # Internals in the source means this one cannot be a shared-library test.
  file(READ "${_src}" _body)
  if(_body MATCHES "SDLOP_[A-Za-z0-9_]+[ \t]*\\(")
    return()
  endif()
  # So does the linker --wrap trick: __real_ioctl only exists when the wrapped
  # call is statically resolvable, so a -shared test cannot define it. Tests
  # that interpose libc this way are inherently static builds.
  if(_body MATCHES "__real_")
    return()
  endif()
  add_executable(${name}_shared "${_src}")
  target_link_libraries(${name}_shared PRIVATE sdlop_shared)
  target_include_directories(${name}_shared PRIVATE src)
  target_compile_options(${name}_shared PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
  add_test(NAME ${name}_shared COMMAND ${name}_shared)
  set_property(TEST ${name}_shared PROPERTY SKIP_RETURN_CODE 77)
endfunction()

# Drop-in packaging for applications built against stock SDL3.
#  - SDLOP_SYMBOL_VERSIONING (default ON): export only SDL_*, tagged with
#    stock SDL3's version node SDL3_0.0.0 (tools/sdlop.sym). With it, a
#    libSDL3.so.0 -> libSDLop.so symlink loads without the dynamic loader's
#    "no version information available" warning.
#  - SDLOP_SDL3_SONAME (default OFF): build the shared library as
#    libSDL3.so.0.<minor>.<micro> with SONAME libSDL3.so.0, exactly like
#    stock SDL3, so it can replace it in a library path. Opt-in because it
#    conflicts with an installed SDL3.
option(SDLOP_SYMBOL_VERSIONING "Tag exports with SDL3's version node SDL3_0.0.0 and hide internals" ON)
option(SDLOP_SDL3_SONAME "Name the shared library libSDL3.so.0 (SONAME) like stock SDL3" OFF)
# Also not MSVC: -Wl,--version-script is a GNU ld option and link.exe chokes on
# it ("/out:... -Wl,--version-script=... " is passed through verbatim). MSVC
# uses a .def file or __declspec(dllexport), and this project already does the
# latter for Windows.
if (SDLOP_SYMBOL_VERSIONING AND NOT APPLE AND NOT MSVC)
  target_link_options(sdlop_shared PRIVATE "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/tools/sdlop.sym")
  set_property(TARGET sdlop_shared APPEND PROPERTY LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tools/sdlop.sym)
endif()
# On Windows the export list is the .drectve directives DLL_EXPORT emits, not a
# version script - there is no -fvisibility to hide anything with, so LTO's
# function splitting is visible in the DLL's export table:
# SDL_Quit.part.0, SDL_PumpEvents.part.0, SDL_DestroyWindow.part.0 and four more
# appear as exports, because the split fragment inherits the dllexport of
# SDL_DECLSPEC. api_exports_check catches it (correctly - they are not declared
# in any header), and an application could bind to one.
#
# -fno-reorder-blocks-and-partition stops gcc from splitting hot and cold parts
# of a function into separate symbols, which is what creates the fragments; the
# cost is giving up the cold-section placement for a handful of functions, which
# is worth an export table that means what it says.
if(WIN32 AND SDLOP_LTO AND CMAKE_C_COMPILER_ID STREQUAL "GNU")
  target_compile_options(sdlop_objects PRIVATE -fno-reorder-blocks-and-partition)
endif()
if (SDLOP_SDL3_SONAME)
  file(STRINGS ${CMAKE_CURRENT_SOURCE_DIR}/include/SDL3/SDL_version.h _sdl_minor REGEX "^#define SDL_MINOR_VERSION +[0-9]+")
  file(STRINGS ${CMAKE_CURRENT_SOURCE_DIR}/include/SDL3/SDL_version.h _sdl_micro REGEX "^#define SDL_MICRO_VERSION +[0-9]+")
  string(REGEX REPLACE ".* ([0-9]+)$" "\\1" _sdl_minor "${_sdl_minor}")
  string(REGEX REPLACE ".* ([0-9]+)$" "\\1" _sdl_micro "${_sdl_micro}")
  set_target_properties(sdlop_shared PROPERTIES OUTPUT_NAME SDL3 SOVERSION 0 VERSION 0.${_sdl_minor}.${_sdl_micro})
  message(STATUS "SDLop shared library: libSDL3.so.0.${_sdl_minor}.${_sdl_micro} (SONAME libSDL3.so.0)")
endif()

# ---------------------------------------------------------------------------
# Examples
# ---------------------------------------------------------------------------
if(SDLop_BUILD_EXAMPLES)
  # raw_latency installs a SIGINT handler, which Win32 does not have
  if(WIN32)
    set(SDLOP_EXAMPLES window surface_plasma)
  else()
    set(SDLOP_EXAMPLES window wasd raw_latency surface_plasma)
  endif()
  # m only exists on POSIX; on Windows these resolve from the CRT
  set(SDLOP_EXAMPLE_LIBS sdlop)
  if(NOT WIN32)
    list(APPEND SDLOP_EXAMPLE_LIBS m)
  endif()
  foreach(ex ${SDLOP_EXAMPLES})
    add_executable(${ex} examples/${ex}.c)
    target_link_libraries(${ex} PRIVATE ${SDLOP_EXAMPLE_LIBS})
  endforeach()

  if(Vulkan_FOUND)
    add_executable(vulkan_clear examples/vulkan_clear.c)
    target_link_libraries(vulkan_clear PRIVATE sdlop Vulkan::Vulkan m)

    add_executable(vulkan_stress examples/vulkan_stress.c)
    target_link_libraries(vulkan_stress PRIVATE sdlop Vulkan::Vulkan m)

    # Tilt-to-joystick on-screen keyboard demo. keyboard_core.h (the
    # navigation/typing logic) has no OS dependency; on Linux this links
    # tests/uinput_synth.c so it can exercise the real SDL_Sensor evdev
    # path via a synthetic accelerometer when no physical one exists. The
    # same keyboard_core.h is reused verbatim by the Android example.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
      add_executable(keyboard_demo examples/keyboard_demo.c tests/uinput_synth.c)
      target_include_directories(keyboard_demo PRIVATE tests)
    else()
      add_executable(keyboard_demo examples/keyboard_demo.c)
    endif()
    target_link_libraries(keyboard_demo PRIVATE sdlop Vulkan::Vulkan m)

    # Same stress scene against a stock SDL3 build, for direct comparison.
    # The reference SDL3 must be built with Vulkan enabled; CI's headless
    # reference intentionally is not, so this target is not exercised there.
    if (SDL3_REFERENCE_INCLUDE AND SDL3_REFERENCE_LIB)
      add_executable(vulkan_stress_sdl3 examples/vulkan_stress.c)
      target_include_directories(vulkan_stress_sdl3 BEFORE PRIVATE ${SDL3_REFERENCE_INCLUDE})
      target_link_libraries(vulkan_stress_sdl3 PRIVATE ${SDL3_REFERENCE_LIB} Vulkan::Vulkan m)
      get_filename_component(_sdl3_ref_lib_dir ${SDL3_REFERENCE_LIB} DIRECTORY)
      set_target_properties(vulkan_stress_sdl3 PROPERTIES BUILD_RPATH ${_sdl3_ref_lib_dir})
    endif()
  else()
    message(STATUS "Vulkan not found - skipping Vulkan examples")
  endif()

  # GL example talks GLES2 directly
  if(GLESV2_FOUND)
    add_executable(gl_triangle examples/gl_triangle.c)
    target_link_libraries(gl_triangle PRIVATE sdlop ${GLESV2_LIBRARIES})
    target_include_directories(gl_triangle PRIVATE ${GLESV2_INCLUDE_DIRS})

    add_executable(gl_gpu_stress examples/gl_gpu_stress.c)
    target_link_libraries(gl_gpu_stress PRIVATE sdlop ${GLESV2_LIBRARIES})
    target_include_directories(gl_gpu_stress PRIVATE ${GLESV2_INCLUDE_DIRS})
  else()
    message(STATUS "GLESv2 not found - skipping GL examples")
  endif()
endif()

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
# ---------------------------------------------------------------------------
# From here on, everything is tests, examples, benchmarks and tools: none of it
# should be LTO'd.
#
# sdlop_enable_lto() uses add_compile_options/add_link_options, which are
# DIRECTORY-scoped, so every target created after this point inherited
# -flto=auto. And even a test compiled without -flto still paid the full
# link-time optimiser: the archive keeps .gnu.lto_* sections, and gcc's driver
# spots them at link time and runs LTO over the whole library anyway.
# Measured: 2.85 s per test link vs 35 ms with -fno-lto, and 86 test links were
# 350 s of a 430 s build - spent optimising one file of assertions.
#
# -fno-lto on both sides cancels it: compile the test plainly, and tell the
# driver not to re-optimise the archive it is about to link. The library keeps
# its own LTO at its link step, so what ships is still optimised across
# translation units.
if(NOT MSVC AND CMAKE_C_COMPILER_ID STREQUAL "GNU")
  add_compile_options(-fno-lto)
  add_link_options(-fno-lto)
endif()

# The same hole existed for MSVC and was missed for a whole round: /GL and
# /LTCG are added directory-wide by sdlop_enable_lto(), so every test compiled
# with /GL and linked with /LTCG too. /LTCG reads the library's IL and
# re-optimises it in every one of the 49 test links - measured on the CI runner,
# 93 s of a 106 s MSVC Release+LTO build was linking, 21.4 s of it just
# SDLop.dll and 11.6 s the static archive; the tests themselves were 1-3 s each
# and one was 11.9 s.
#
# /GL- and /LTCG- on the test side is the MSVC equivalent of -fno-lto: compile
# the test plainly and tell the linker not to run whole-program optimisation
# for that link. The library still gets its own /GL + /LTCG at its link step, so
# what ships is unchanged - only the test links stop re-optimising it.
#
# Removed per-directory with the "remove" form rather than adding a negative
# flag: MSVC has no /GL- , and removing the option is what CMake documents for
# exactly this.
if(MSVC AND SDLOP_LTO AND NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
  # Only /GL and /LTCG are removed - not the whole list. Clearing the directory
  # properties outright would also drop anything else a parent or a toolchain
  # file put there, which is the sort of silent loss this file keeps having to
  # be fixed for.
  get_directory_property(_sdlop_compile_opts COMPILE_OPTIONS)
  if(_sdlop_compile_opts)
    list(REMOVE_ITEM _sdlop_compile_opts /GL)
    set_property(DIRECTORY PROPERTY COMPILE_OPTIONS "${_sdlop_compile_opts}")
  endif()
  get_directory_property(_sdlop_link_opts LINK_OPTIONS)
  if(_sdlop_link_opts)
    list(REMOVE_ITEM _sdlop_link_opts /LTCG)
    set_property(DIRECTORY PROPERTY LINK_OPTIONS "${_sdlop_link_opts}")
  endif()
  message(STATUS "SDLop: tests and examples built without /GL + /LTCG")
endif()

if(SDLop_BUILD_TESTS)
  enable_testing()
  # Portable tests build and pass on every platform SDLop targets. The rest
  # drive POSIX-only backends (evdev, fbdev, KMS, X11, Wayland, D-Bus) and are
  # registered further down.
  if(WIN32)
    set(SDLOP_PORTABLE_TESTS test_ring test_events test_layouts
        test_core test_main_callbacks test_threads test_iconv)
  else()
    set(SDLOP_PORTABLE_TESTS test_ring test_scancode test_events test_surface
        test_offscreen
        test_web test_keycodes test_layouts test_core test_main_callbacks
        test_misc test_threads test_vt_mask test_options
        test_dropin_compat test_iconv test_raw_translate test_dbus test_ime_dbus test_ime_txn)
    # Both of these name a driver in SDL_VIDEODRIVER (or SDLOP_FBDEV_PATH) and
    # fail on SDL_Init when that driver is not built, so they follow the
    # switch the way test_gl follows GLESV2_FOUND.
    if(SDL_FBDEV)
      list(APPEND SDLOP_PORTABLE_TESTS test_fbdev_device)
    endif()
  endif()
  # The six cheapest portable tests run as one executable.
  #
  # Under Wine a process costs ~1.3 s to bring up, and under CTest each test is
  # a process, so six assertions-free suites still cost six startups. Their
  # bodies are unchanged: each is compiled with -Dmain=<name>_main so the
  # symbol becomes a callable function, and test_quick_suite.c calls them in
  # turn, combining exit codes (77 = skip) rather than overwriting them.
  #
  # Only tests that are genuinely cheap and use no global desktop state go in
  # here. test_core is deliberately left out: it is RUN_SERIAL, and merging a
  # serial test into a process that also runs parallel-safe ones would make the
  # whole bundle serial.
  # test_main_callbacks is not in here on purpose: its main() is supplied by
  # SDL_main.h (SDL_EnterAppMainCallbacks), so there is no function to rename
  # and bundling it means shipping a second real main().
  set(SDLOP_QUICK_SUITE test_ring test_events test_layouts test_iconv
                        test_threads)
  if(WIN32)
    # These are exactly the portable tests minmus the rest; the suites that
    # cannot be bundled below stay standalone.
    set(_sdlop_bundled ${SDLOP_QUICK_SUITE})
  else()
    # On Linux there are 20 portable tests; bundling only pays where process
    # startup is the cost, and most of these have their own fixtures. Bundle
    # the same six so both platforms run identical coverage.
    set(_sdlop_bundled ${SDLOP_QUICK_SUITE})
  endif()

  add_executable(test_quick_suite tests/test_quick_suite.c)
  foreach(t ${_sdlop_bundled})
    target_sources(test_quick_suite PRIVATE tests/${t}.c)
    # Per-file, not target-wide: a target-level -Dmain would rename the
    # aggregator's own main() as well, and the link then fails with
    # "undefined reference to test_layouts_main" while helpfully having renamed
    # the very function that was supposed to call it.
    set_source_files_properties(tests/${t}.c PROPERTIES
                                COMPILE_DEFINITIONS "main=${t}_main")
  endforeach()
  target_link_libraries(test_quick_suite PRIVATE ${SDLOP_TEST_LIB})
  target_include_directories(test_quick_suite PRIVATE src)
  target_compile_options(test_quick_suite PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
  add_test(NAME test_quick_suite COMMAND test_quick_suite)

  # Deliberately no _shared variant. sdlop_add_shared_variant() would skip it
  # anyway - the bundle contains test_events, which calls SDLOP_SendKeyboardKey
  # and friends - and building it by hand fails with exactly those undefined
  # references, because the shared library keeps internals local. The individual
  # sources that *can* link against the shared library (test_ring, test_layouts,
  # test_iconv, test_threads) still do so as standalone tests, so shared-library
  # coverage is unchanged.
  message(STATUS "SDLop: test_quick_suite is static-only (bundles internals-using tests)")

  # Everything else stays a standalone test.
  set(_sdlop_standalone ${SDLOP_PORTABLE_TESTS})
  list(REMOVE_ITEM _sdlop_standalone ${_sdlop_bundled})
  foreach(t ${_sdlop_standalone})
    add_executable(${t} tests/${t}.c)
    target_link_libraries(${t} PRIVATE ${SDLOP_TEST_LIB})
    target_include_directories(${t} PRIVATE src)
    target_compile_options(${t} PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME ${t} COMMAND ${t})
    sdlop_add_shared_variant(${t})
  endforeach()
  set_tests_properties(test_core PROPERTIES RUN_SERIAL TRUE)

  if(NOT WIN32 AND TARGET test_fbdev_device)
    target_link_options(test_fbdev_device PRIVATE -Wl,--wrap=ioctl)
  endif()

  if(WIN32)
    # The DualShock 4 / DualSense decoder is pure arithmetic and says so: it
    # must decode the same bytes identically wherever it is built, so it is
    # tested here too rather than only on Linux. No hidraw node is involved.
    add_executable(test_hidraw_ps tests/test_hidraw_ps.c src/internal/sdlop_hidraw_ps.c)
    target_link_libraries(test_hidraw_ps PRIVATE sdlop)
    target_include_directories(test_hidraw_ps PRIVATE src tests include)
    target_compile_options(test_hidraw_ps PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME test_hidraw_ps COMMAND test_hidraw_ps)

    # The Win32 driver, WGL, Vulkan and the VK -> SDL3 keycode table.
    foreach(t test_win32_keycodes test_win32_scancodes test_win32_icc
              test_win32_raw_keyboard test_win32_raw_input
              test_win32_raw_input_events test_win32_raw_coexist
              test_win32_raw_keyboard_once)
      add_executable(${t} tests/${t}.c)
      target_link_libraries(${t} PRIVATE ${SDLOP_TEST_LIB})
      target_include_directories(${t} PRIVATE src)
      target_compile_options(${t} PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      add_test(NAME ${t} COMMAND ${t})
      # Input-injection tests return 77 when there is no visible desktop
      # (e.g. an SSH/service session on Windows), like the Vulkan skip.
      set_tests_properties(${t} PROPERTIES SKIP_RETURN_CODE 77)
    endforeach()
    set_tests_properties(test_win32_scancodes PROPERTIES ENVIRONMENT "SDL_VIDEODRIVER=dummy")
    # These two inject keyboard input through SendInput and assert exactly one
    # delivery: run beside a test that steals the foreground window and the
    # injected keys go to the other window, so every event count reads 0.
    set_tests_properties(test_win32_raw_keyboard_once test_win32_raw_input_events
                         PROPERTIES RUN_SERIAL TRUE)
    # These inject input or drive global OS state (clipboard, foreground
    # window, system-wide button mask), so they must not run beside anything.
    foreach(t test_win32_cursor test_win32_hittest test_win32_shape
              test_win32_close test_win32_windowsize test_win32_windowmgmt
              test_win32_fileops
              test_win32_raw_keyboard_e2e test_win32_raw_mouse_e2e
              test_win32_gl test_win32_vulkan test_win32_clipboard
              test_win32_ime test_win32_attention test_win32_dnd_exposed)
      add_executable(${t} tests/${t}.c)
      target_link_libraries(${t} PRIVATE ${SDLOP_TEST_LIB})
      target_include_directories(${t} PRIVATE src)
      target_compile_options(${t} PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      add_test(NAME ${t} COMMAND ${t})
      set_tests_properties(${t} PROPERTIES RUN_SERIAL TRUE SKIP_RETURN_CODE 77)
      sdlop_add_shared_variant(${t})
      if(TEST ${t}_shared)
        set_tests_properties(${t}_shared PROPERTIES RUN_SERIAL TRUE)
      endif()
    endforeach()
    target_link_libraries(test_win32_shape PRIVATE gdi32)
    target_link_libraries(test_win32_gl PRIVATE opengl32)
    target_link_libraries(test_win32_ime PRIVATE imm32)
    set_tests_properties(test_win32_gl test_win32_vulkan PROPERTIES SKIP_RETURN_CODE 77)
  endif()

  if(NOT WIN32)  # POSIX-only tests: dummy+xcb/wayland/egl integrations
    # SDL 3.4 window/cursor/grab/device API on the dummy driver (and on X11
    # below, verified from a second xcb connection)
    add_executable(test_window_api tests/test_window_api.c)
    target_link_libraries(test_window_api PRIVATE sdlop)
    target_compile_options(test_window_api PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME test_window_api COMMAND test_window_api dummy)
    # Wayland run: needs a compositor (WAYLAND_DISPLAY), skips otherwise
    add_test(NAME test_window_api_wayland COMMAND test_window_api wayland)
    # SDL_EGL_* / SDL_GL_ExtensionSupported against Mesa (skips without a
    # display server; the X11 run is registered with the X11 tests)
    add_executable(test_egl_api tests/test_egl_api.c)
    target_link_libraries(test_egl_api PRIVATE sdlop)
    target_compile_options(test_egl_api PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME test_egl_api_wayland COMMAND test_egl_api wayland)
    # the generated headers must be valid C++ with C linkage
    include(CheckLanguage)
    check_language(CXX)
    if(CMAKE_CXX_COMPILER)
      enable_language(CXX)
      add_executable(test_cxx_link tests/test_cxx_link.cpp)
      target_link_libraries(test_cxx_link PRIVATE sdlop)
      set_target_properties(test_cxx_link PROPERTIES CXX_STANDARD 11 CXX_STANDARD_REQUIRED ON)
      target_compile_options(test_cxx_link PRIVATE -Wall -Wextra -pedantic -Werror $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      add_test(NAME test_cxx_link COMMAND test_cxx_link)
    endif()
    # same keycode checks through the built-in US table (no libxkbcommon)
    add_test(NAME test_keycodes_noxkb COMMAND test_keycodes)
    set_tests_properties(test_keycodes_noxkb PROPERTIES ENVIRONMENT "SDLOP_LIB_XKB=none")

    # integration tests that need real subsystems (auto-skip when unavailable)
    add_executable(test_evdev_uinput tests/test_evdev_uinput.c tests/uinput_synth.c)
    target_link_libraries(test_evdev_uinput PRIVATE sdlop)
    target_include_directories(test_evdev_uinput PRIVATE src tests)
    target_compile_options(test_evdev_uinput PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME test_evdev_uinput COMMAND test_evdev_uinput)

    add_executable(test_evdev_quit_poll tests/test_evdev_quit_poll.c tests/uinput_synth.c)
    target_link_libraries(test_evdev_quit_poll PRIVATE sdlop)
    target_include_directories(test_evdev_quit_poll PRIVATE src tests)
    target_compile_options(test_evdev_quit_poll PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME test_evdev_quit_poll COMMAND test_evdev_quit_poll)
    set_tests_properties(test_evdev_quit_poll PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)

    add_executable(test_sensor_evdev tests/test_sensor_evdev.c tests/uinput_synth.c)
    target_link_libraries(test_sensor_evdev PRIVATE sdlop)
    target_include_directories(test_sensor_evdev PRIVATE src tests)
    target_compile_options(test_sensor_evdev PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME test_sensor_evdev COMMAND test_sensor_evdev)

    # The gamepad mapping database: no hardware needed, dummy video driver.
    add_executable(test_gamepad_mapping tests/test_gamepad_mapping.c)
    target_link_libraries(test_gamepad_mapping PRIVATE sdlop)
    target_include_directories(test_gamepad_mapping PRIVATE src tests)
    target_compile_options(test_gamepad_mapping PRIVATE -Wall -Wextra $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME test_gamepad_mapping COMMAND test_gamepad_mapping)
    set_tests_properties(test_gamepad_mapping PROPERTIES ENVIRONMENT "SDL_VIDEODRIVER=dummy")

    # The value transforms (inversion, half-axes, button<->axis, hat->button) on
    # a virtual pad, so this needs no /dev/uinput either. Asserts the events as
    # well as the getters: every one of these paths once had a correct getter
    # and a dead (or duplicated) event path, which a getter-only test cannot see.
    add_executable(test_gamepad_transform tests/test_gamepad_transform.c)
    target_link_libraries(test_gamepad_transform PRIVATE sdlop)
    target_include_directories(test_gamepad_transform PRIVATE src tests)
    target_compile_options(test_gamepad_transform PRIVATE -Wall -Wextra $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME test_gamepad_transform COMMAND test_gamepad_transform)
    set_tests_properties(test_gamepad_transform PROPERTIES ENVIRONMENT "SDL_VIDEODRIVER=dummy")

    # Force feedback end to end: a synthetic pad advertising FF_RUMBLE.
    add_executable(test_gamepad_rumble tests/test_gamepad_rumble.c tests/uinput_synth.c)
    target_link_libraries(test_gamepad_rumble PRIVATE sdlop)
    target_include_directories(test_gamepad_rumble PRIVATE src tests)
    target_compile_options(test_gamepad_rumble PRIVATE -Wall -Wextra $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME test_gamepad_rumble COMMAND test_gamepad_rumble)
    set_tests_properties(test_gamepad_rumble PROPERTIES TIMEOUT 30)

    # Gamepad motion sensors end to end: a synthetic pad carrying ABS_RX/RY/RZ.
    add_executable(test_gamepad_sensors tests/test_gamepad_sensors.c tests/uinput_synth.c)
    target_link_libraries(test_gamepad_sensors PRIVATE sdlop)
    target_include_directories(test_gamepad_sensors PRIVATE src tests)
    target_compile_options(test_gamepad_sensors PRIVATE -Wall -Wextra $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME test_gamepad_sensors COMMAND test_gamepad_sensors)

    # The virtual joystick API: no hardware, no privileges, so it runs everywhere.
    add_executable(test_virtual_joystick tests/test_virtual_joystick.c)
    target_link_libraries(test_virtual_joystick PRIVATE sdlop)
    target_include_directories(test_virtual_joystick PRIVATE src tests)
    target_compile_options(test_virtual_joystick PRIVATE -Wall -Wextra $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME test_virtual_joystick COMMAND test_virtual_joystick)

    # DualShock 4 / DualSense report parsing. Pure functions, so this runs
    # anywhere: no hidraw node and no privileges needed.
    add_executable(test_hidraw_ps tests/test_hidraw_ps.c src/internal/sdlop_hidraw_ps.c)
    target_link_libraries(test_hidraw_ps PRIVATE sdlop m)
    target_include_directories(test_hidraw_ps PRIVATE src tests include)
    target_compile_options(test_hidraw_ps PRIVATE -Wall -Wextra $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME test_hidraw_ps COMMAND test_hidraw_ps)

    # hidraw discovery: uevent parsing and sysfs enumeration, driven against a
    # fake /sys/class/hidraw tree the test builds itself. Its source names
    # linux/input.h constants, so it is built only where the hidraw backend is.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
      add_executable(test_hidraw_conn tests/test_hidraw_conn.c
                     src/internal/sdlop_hidraw_ps.c src/internal/sdlop_hidraw_conn.c)
      target_link_libraries(test_hidraw_conn PRIVATE sdlop m)
      target_include_directories(test_hidraw_conn PRIVATE src tests include)
      target_compile_options(test_hidraw_conn PRIVATE -Wall -Wextra $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      add_test(NAME test_hidraw_conn COMMAND test_hidraw_conn)
    endif()
    # These two skip when /dev/uinput or /dev/input/event* is not accessible, which
    # is the normal case for an unprivileged CI container. Exit 77 lets ctest print
    # "Skipped" instead of a green tick for a run that asserted nothing -- the
    # distinction the round-6 review called out.
    set_tests_properties(test_gamepad_sensors PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77)

    # End-to-end evdev joystick/gamepad backend through uinput.
    add_executable(test_evdev_joystick tests/test_evdev_joystick.c tests/uinput_synth.c)
    target_link_libraries(test_evdev_joystick PRIVATE sdlop)
    target_include_directories(test_evdev_joystick PRIVATE src tests)
    target_compile_options(test_evdev_joystick PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME test_evdev_joystick COMMAND test_evdev_joystick)
    set_tests_properties(test_evdev_joystick PROPERTIES TIMEOUT 20 SKIP_RETURN_CODE 77)

    add_executable(test_wayland tests/test_wayland.c)
    target_link_libraries(test_wayland PRIVATE sdlop)
    target_include_directories(test_wayland PRIVATE src)
    target_compile_options(test_wayland PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME test_wayland COMMAND test_wayland)

    # X11 driver integration test (needs a running X server, e.g. xvfb-run;
    # skips without DISPLAY). Only the *test* links xcb/xcb-xtest - it drives
    # input through XTest and verifies state from its own connection.
    if(SDL_X11)
      pkg_check_modules(X11_TEST_DEPS xcb xcb-xtest)
      if(X11_TEST_DEPS_FOUND)
        add_executable(test_x11 tests/test_x11.c)
        target_link_libraries(test_x11 PRIVATE sdlop ${X11_TEST_DEPS_LIBRARIES})
        target_include_directories(test_x11 PRIVATE ${X11_TEST_DEPS_INCLUDE_DIRS})
        target_compile_options(test_x11 PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
        add_test(NAME test_x11 COMMAND test_x11)
        target_compile_definitions(test_window_api PRIVATE SDLOP_TEST_HAVE_XCB=1)
        target_link_libraries(test_window_api PRIVATE ${X11_TEST_DEPS_LIBRARIES})
        target_include_directories(test_window_api PRIVATE ${X11_TEST_DEPS_INCLUDE_DIRS})
        add_test(NAME test_window_api_x11 COMMAND test_window_api x11)
        set_tests_properties(test_window_api_x11 PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
        add_test(NAME test_egl_api_x11 COMMAND test_egl_api x11)
        # same suite through the xcb_put_image fallback (no MIT-SHM)
        add_test(NAME test_x11_noshm COMMAND test_x11)
        # and with only libxcb itself: no SHM / XKB / XInput2 / RandR, i.e.
        # put_image, core keymap + timestamp repeat detection, warp-based
        # relative mode and a single root-window display
        add_test(NAME test_x11_minimal COMMAND test_x11)
        set_tests_properties(test_x11 test_x11_noshm test_x11_minimal PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
        # system clipboard / primary selection against other X clients (raw
        # xcb requestor + owner thread), with and without XFixes
        add_executable(test_x11_clipboard tests/test_x11_clipboard.c)
        target_link_libraries(test_x11_clipboard PRIVATE sdlop ${X11_TEST_DEPS_LIBRARIES} pthread)
        target_include_directories(test_x11_clipboard PRIVATE ${X11_TEST_DEPS_INCLUDE_DIRS})
        target_compile_options(test_x11_clipboard PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
        add_test(NAME test_x11_clipboard COMMAND test_x11_clipboard)
        add_test(NAME test_x11_clipboard_noxfixes COMMAND test_x11_clipboard)
        set_tests_properties(test_x11_clipboard test_x11_clipboard_noxfixes PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
        set_tests_properties(test_x11_clipboard_noxfixes PROPERTIES ENVIRONMENT "SDLOP_LIB_XCB_XFIXES=none")
        # SDL_SetWindowHitTest / SDL_ShowWindowSystemMenu: EWMH messages to the root
        add_executable(test_x11_hittest tests/test_x11_hittest.c)
        target_link_libraries(test_x11_hittest PRIVATE sdlop ${X11_TEST_DEPS_LIBRARIES})
        target_include_directories(test_x11_hittest PRIVATE ${X11_TEST_DEPS_INCLUDE_DIRS})
        target_compile_options(test_x11_hittest PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
        add_test(NAME test_x11_hittest COMMAND test_x11_hittest)
        set_tests_properties(test_x11_hittest PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
        # SDL_WINDOW_TRANSPARENT: ARGB visual, surface alpha read back
        add_executable(test_x11_transparent tests/test_x11_transparent.c)
        target_link_libraries(test_x11_transparent PRIVATE sdlop ${X11_TEST_DEPS_LIBRARIES})
        target_include_directories(test_x11_transparent PRIVATE ${X11_TEST_DEPS_INCLUDE_DIRS})
        target_compile_options(test_x11_transparent PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
        add_test(NAME test_x11_transparent COMMAND test_x11_transparent)
        add_test(NAME test_x11_transparent_noshm COMMAND test_x11_transparent)
        set_tests_properties(test_x11_transparent test_x11_transparent_noshm PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
        set_tests_properties(test_x11_transparent_noshm PROPERTIES ENVIRONMENT "SDLOP_X11_NO_SHM=1")
        # SDL_SetWindowShape: XShape input shapes (the test itself needs xcb-shape)
        pkg_check_modules(X11_SHAPE_TEST_DEPS xcb xcb-shape)
        if(X11_SHAPE_TEST_DEPS_FOUND)
          add_executable(test_x11_shape tests/test_x11_shape.c)
          target_link_libraries(test_x11_shape PRIVATE sdlop ${X11_SHAPE_TEST_DEPS_LIBRARIES})
          target_include_directories(test_x11_shape PRIVATE ${X11_SHAPE_TEST_DEPS_INCLUDE_DIRS})
          target_compile_options(test_x11_shape PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
          add_test(NAME test_x11_shape COMMAND test_x11_shape)
          add_test(NAME test_x11_shape_nomodule COMMAND test_x11_shape)
          set_tests_properties(test_x11_shape test_x11_shape_nomodule PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
          set_tests_properties(test_x11_shape_nomodule PROPERTIES ENVIRONMENT "SDLOP_LIB_XCB_SHAPE=none")
        else()
          message(STATUS "xcb-shape not found: test_x11_shape not built")
        endif()
        # SDL_GetWindowICCProfile / SDL_EVENT_WINDOW_ICCPROF_CHANGED (_ICC_PROFILE)
        add_executable(test_x11_icc tests/test_x11_icc.c)
        target_link_libraries(test_x11_icc PRIVATE sdlop ${X11_TEST_DEPS_LIBRARIES})
        target_include_directories(test_x11_icc PRIVATE ${X11_TEST_DEPS_INCLUDE_DIRS})
        target_compile_options(test_x11_icc PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
        add_test(NAME test_x11_icc COMMAND test_x11_icc)
        set_tests_properties(test_x11_icc PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
        # SDL_SetWindowMouseRect via XFixes pointer barriers (+ warp-back fallback)
        pkg_check_modules(X11_XFIXES_TEST xcb-xfixes)
        if(X11_XFIXES_TEST_FOUND)
          add_executable(test_x11_barriers tests/test_x11_barriers.c)
          target_link_libraries(test_x11_barriers PRIVATE sdlop ${X11_TEST_DEPS_LIBRARIES} ${X11_XFIXES_TEST_LIBRARIES})
          target_include_directories(test_x11_barriers PRIVATE ${X11_TEST_DEPS_INCLUDE_DIRS} ${X11_XFIXES_TEST_INCLUDE_DIRS})
          target_compile_options(test_x11_barriers PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
          add_test(NAME test_x11_barriers COMMAND test_x11_barriers)
          add_test(NAME test_x11_barriers_nomodule COMMAND test_x11_barriers)
          set_tests_properties(test_x11_barriers test_x11_barriers_nomodule PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
          set_tests_properties(test_x11_barriers_nomodule PROPERTIES ENVIRONMENT "SDLOP_LIB_XCB_XFIXES=none")
        endif()
        # exclusive fullscreen modes via XRandR (adds a user mode to Xvfb)
        pkg_check_modules(X11_RANDR_TEST xcb-randr)
        if(X11_RANDR_TEST_FOUND)
          add_executable(test_x11_modes tests/test_x11_modes.c)
          target_link_libraries(test_x11_modes PRIVATE sdlop ${X11_TEST_DEPS_LIBRARIES} ${X11_RANDR_TEST_LIBRARIES})
          target_include_directories(test_x11_modes PRIVATE ${X11_TEST_DEPS_INCLUDE_DIRS} ${X11_RANDR_TEST_INCLUDE_DIRS})
          target_compile_options(test_x11_modes PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
          add_test(NAME test_x11_modes COMMAND test_x11_modes)
          set_tests_properties(test_x11_modes PROPERTIES RUN_SERIAL TRUE TIMEOUT 90)
        endif()
        # XSETTINGS content scale against a raw xcb settings manager
        add_executable(test_x11_xsettings tests/test_x11_xsettings.c)
        target_link_libraries(test_x11_xsettings PRIVATE sdlop m ${X11_TEST_DEPS_LIBRARIES})
        target_include_directories(test_x11_xsettings PRIVATE ${X11_TEST_DEPS_INCLUDE_DIRS})
        target_compile_options(test_x11_xsettings PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
        add_test(NAME test_x11_xsettings COMMAND test_x11_xsettings)
        add_test(NAME test_x11_xsettings_off COMMAND test_x11_xsettings)
        set_tests_properties(test_x11_xsettings test_x11_xsettings_off PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
        set_tests_properties(test_x11_xsettings_off PROPERTIES ENVIRONMENT "SDLOP_X11_NO_XSETTINGS=1")
        # _NET_WM_SYNC_REQUEST resize sync (the test itself needs xcb-sync)
        pkg_check_modules(X11_SYNC_TEST_DEPS xcb xcb-sync)
        if(X11_SYNC_TEST_DEPS_FOUND)
          add_executable(test_x11_sync tests/test_x11_sync.c)
          target_link_libraries(test_x11_sync PRIVATE sdlop ${X11_SYNC_TEST_DEPS_LIBRARIES})
          target_include_directories(test_x11_sync PRIVATE ${X11_SYNC_TEST_DEPS_INCLUDE_DIRS})
          target_compile_options(test_x11_sync PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
          add_test(NAME test_x11_sync COMMAND test_x11_sync)
          add_test(NAME test_x11_sync_nomodule COMMAND test_x11_sync)
          set_tests_properties(test_x11_sync test_x11_sync_nomodule PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
          set_tests_properties(test_x11_sync_nomodule PROPERTIES ENVIRONMENT "SDLOP_LIB_XCB_SYNC=none")
        else()
          message(STATUS "xcb-sync not found: test_x11_sync not built")
        endif()
        # XDND drag-and-drop target against a raw xcb drag source
        add_executable(test_x11_dnd tests/test_x11_dnd.c)
        target_link_libraries(test_x11_dnd PRIVATE sdlop ${X11_TEST_DEPS_LIBRARIES})
        target_include_directories(test_x11_dnd PRIVATE ${X11_TEST_DEPS_INCLUDE_DIRS})
        target_compile_options(test_x11_dnd PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
        add_test(NAME test_x11_dnd COMMAND test_x11_dnd)
        set_tests_properties(test_x11_dnd PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
        # XIM input method against a fake XIM server (xcb-imdkit, test only)
        pkg_check_modules(XIM_TEST_DEPS xcb-imdkit)
        if(XIM_TEST_DEPS_FOUND)
          add_executable(test_x11_xim tests/test_x11_xim.c)
          target_link_libraries(test_x11_xim PRIVATE sdlop ${X11_TEST_DEPS_LIBRARIES} ${XIM_TEST_DEPS_LIBRARIES})
          target_include_directories(test_x11_xim PRIVATE ${X11_TEST_DEPS_INCLUDE_DIRS} ${XIM_TEST_DEPS_INCLUDE_DIRS})
          target_compile_options(test_x11_xim PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
          add_test(NAME test_x11_xim COMMAND test_x11_xim root)
          add_test(NAME test_x11_xim_composition COMMAND test_x11_xim composition)
          set_tests_properties(test_x11_xim test_x11_xim_composition PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
        else()
          message(STATUS "xcb-imdkit not found: test_x11_xim not built")
        endif()
        # SDLOP_RAW_INPUT on X11: optional, never mixed (fake /dev/input in-process)
        add_executable(test_x11_raw_source tests/test_x11_raw_source.c)
        target_link_libraries(test_x11_raw_source PRIVATE sdlop ${X11_TEST_DEPS_LIBRARIES} ${CMAKE_DL_LIBS})
        target_include_directories(test_x11_raw_source PRIVATE ${X11_TEST_DEPS_INCLUDE_DIRS})
        target_compile_options(test_x11_raw_source PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
        add_test(NAME test_x11_raw_source COMMAND test_x11_raw_source)
        set_tests_properties(test_x11_raw_source PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
        # desktop GL on X11 is GLX (GLEW & co. need glXGetCurrentDisplay);
        # GLES / SDL_VIDEO_FORCE_EGL use EGL. libGL is dlopen-ed at run time.
        add_executable(test_glx tests/test_glx.c)
        target_link_libraries(test_glx PRIVATE sdlop ${CMAKE_DL_LIBS})
        target_compile_options(test_glx PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
        add_test(NAME test_glx COMMAND test_glx)
        set_tests_properties(test_glx PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
        set_tests_properties(test_x11_noshm PROPERTIES ENVIRONMENT "SDLOP_X11_NO_SHM=1")
        set_tests_properties(test_x11_minimal PROPERTIES ENVIRONMENT
          "SDLOP_LIB_XCB_SHM=none;SDLOP_LIB_XCB_XKB=none;SDLOP_LIB_XKBCOMMON_X11=none;SDLOP_LIB_XCB_XINPUT=none;SDLOP_LIB_XCB_RANDR=none;SDLOP_LIB_XCB_RENDER=none;SDLOP_LIB_XCB_XFIXES=none")
      endif()
      # keyboard layouts end-to-end (setxkbmap + XKB group locking; the test
      # restores the server layout). Skips where the keymap cannot be set.
      pkg_check_modules(X11_LAYOUT_DEPS xcb xcb-xtest xcb-xkb)
      if(X11_LAYOUT_DEPS_FOUND)
        add_executable(test_x11_layout tests/test_x11_layout.c)
        target_link_libraries(test_x11_layout PRIVATE sdlop ${X11_LAYOUT_DEPS_LIBRARIES})
        target_include_directories(test_x11_layout PRIVATE ${X11_LAYOUT_DEPS_INCLUDE_DIRS})
        target_compile_options(test_x11_layout PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
        add_test(NAME test_x11_layout COMMAND test_x11_layout)
        set_tests_properties(test_x11_layout PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
      endif()
      # XI2.2 multitouch: an in-test X protocol proxy injects touch events
      # (Xvfb has no touch devices)
      pkg_check_modules(X11_TOUCH_DEPS xcb xcb-xinput)
      if(X11_TOUCH_DEPS_FOUND)
        add_executable(test_x11_touch tests/test_x11_touch.c)
        target_link_libraries(test_x11_touch PRIVATE sdlop ${X11_TOUCH_DEPS_LIBRARIES} pthread m)
        target_include_directories(test_x11_touch PRIVATE ${X11_TOUCH_DEPS_INCLUDE_DIRS})
        target_compile_options(test_x11_touch PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
        add_test(NAME test_x11_touch COMMAND test_x11_touch)
        set_tests_properties(test_x11_touch PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
        # XI2 pens: the same kind of proxy adds a fake tablet to XIQueryDevice
        add_executable(test_x11_pen tests/test_x11_pen.c)
        target_link_libraries(test_x11_pen PRIVATE sdlop ${X11_TOUCH_DEPS_LIBRARIES} pthread m)
        target_include_directories(test_x11_pen PRIVATE ${X11_TOUCH_DEPS_INCLUDE_DIRS})
        target_compile_options(test_x11_pen PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
        add_test(NAME test_x11_pen COMMAND test_x11_pen on)
        add_test(NAME test_x11_pen_off COMMAND test_x11_pen off)
        set_tests_properties(test_x11_pen test_x11_pen_off PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
      endif()
    endif()

    # framebuffer (fbdev) driver: needs no device - SDLOP_FBDEV_DUMP makes the
    # driver render into RAM and dump each presented frame as a PPM we check.
    # Without SDL_FBDEV there is no driver to name, and the test fails on
    # SDL_Init rather than skipping, so it is only registered when built.
    if(SDL_FBDEV)
    add_executable(test_fbdev tests/test_fbdev.c)
    target_link_libraries(test_fbdev PRIVATE sdlop)
    target_include_directories(test_fbdev PRIVATE src)
    target_compile_options(test_fbdev PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME test_fbdev COMMAND test_fbdev)
    set_tests_properties(test_fbdev PROPERTIES
      ENVIRONMENT "SDLOP_DISABLE_RAW_INPUT=1;SDLOP_TEST_STRICT=1;SDLOP_FBDEV_SIZE=320x240;SDLOP_FBDEV_DUMP=${CMAKE_CURRENT_BINARY_DIR}/test_fbdev_frame.ppm"
      TIMEOUT 60)
    else()
      message(STATUS "SDL_FBDEV=OFF - skipping test_fbdev")
    endif()

    add_executable(test_kmsdrm tests/test_kmsdrm.c)
    target_link_libraries(test_kmsdrm PRIVATE sdlop)
    target_include_directories(test_kmsdrm PRIVATE src)
    target_compile_options(test_kmsdrm PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME test_kmsdrm COMMAND test_kmsdrm)

    add_executable(test_gl_offload tests/test_gl_offload.c)
    target_link_libraries(test_gl_offload PRIVATE sdlop)
    target_include_directories(test_gl_offload PRIVATE src)
    target_compile_options(test_gl_offload PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME test_gl_offload COMMAND test_gl_offload)
    # Exercise the same centralized generic GL readback path through the new
    # offscreen driver. This live portion skips cleanly without an eligible
    # hardware EGL device; on GPU runners it verifies rendered surface pixels.
    add_test(NAME test_gl_offload_offscreen COMMAND test_gl_offload)
    set_tests_properties(test_gl_offload_offscreen PROPERTIES
      ENVIRONMENT "SDLOP_TEST_GL_DRIVER=offscreen")

    # A swap must not announce an expose: stock does not, and the spurious
    # event makes an app that presents inside its EXPOSED handler loop forever.
    add_executable(test_gl_exposed tests/test_gl_exposed.c)
    target_link_libraries(test_gl_exposed PRIVATE sdlop)
    target_include_directories(test_gl_exposed PRIVATE src)
    target_compile_options(test_gl_exposed PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME test_gl_exposed COMMAND test_gl_exposed)

    add_executable(test_vk_offload tests/test_vk_offload.c)
    target_link_libraries(test_vk_offload PRIVATE sdlop)
    target_include_directories(test_vk_offload PRIVATE src)
    target_compile_options(test_vk_offload PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME test_vk_offload COMMAND test_vk_offload)

    # KMS present-path benchmark (not a ctest gate; skips without KMS)
    add_executable(bench_kmsdrm tests/bench_kmsdrm.c)
    target_link_libraries(bench_kmsdrm PRIVATE sdlop)
    target_include_directories(bench_kmsdrm PRIVATE src)
    target_compile_options(bench_kmsdrm PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)

    if(GLESV2_FOUND)
      add_executable(test_gl tests/test_gl.c)
      target_link_libraries(test_gl PRIVATE sdlop ${GLESV2_LIBRARIES})
      target_include_directories(test_gl PRIVATE src ${GLESV2_INCLUDE_DIRS})
      target_compile_options(test_gl PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      add_test(NAME test_gl COMMAND test_gl)
    else()
      message(STATUS "GLESv2 not found - skipping test_gl")
    endif()

    # pointer lock integration test (runs against tests/mini_compositor.c).
    # Needs both the server protocol library *and* the generated protocol
    # sources, and those only exist when the driver is built: with
    # -DSDL_WAYLAND=OFF WL_GEN_DIR is unset, so without this the all-off
    # configure died in add_executable on a source called "//xdg-shell-...".
    if(SDL_WAYLAND AND WAYLAND_SERVER_FOUND)
      add_executable(mini_compositor tests/mini_compositor.c
        ${WL_GEN_DIR}/xdg-shell-server-protocol.c
        ${WL_GEN_DIR}/pointer-constraints-server-protocol.c
        ${WL_GEN_DIR}/relative-pointer-server-protocol.c
        ${WL_GEN_DIR}/viewporter-server-protocol.c
        ${WL_GEN_DIR}/primary-selection-server-protocol.c
        ${WL_GEN_DIR}/fractional-scale-v1-server-protocol.c
        ${WL_GEN_DIR}/text-input-unstable-v3-server-protocol.c
        ${WL_GEN_DIR}/tablet-v2-server-protocol.c
        ${WL_GEN_DIR}/cursor-shape-v1-server-protocol.c
        ${WL_GEN_DIR}/xdg-toplevel-icon-v1-server-protocol.c
        ${WL_GEN_DIR}/xdg-dialog-v1-server-protocol.c
        ${WL_GEN_DIR}/alpha-modifier-v1-server-protocol.c
        ${WL_GEN_DIR}/pointer-warp-v1-server-protocol.c
        ${WL_GEN_DIR}/pointer-gestures-unstable-v1-server-protocol.c
        ${WL_GEN_DIR}/xdg-foreign-unstable-v2-server-protocol.c)
      add_dependencies(mini_compositor sdlop_wayland_protocols)
      target_include_directories(mini_compositor PRIVATE ${WL_GEN_DIR} ${WAYLAND_SERVER_INCLUDE_DIRS})
      target_link_libraries(mini_compositor PRIVATE ${WAYLAND_SERVER_LIBRARIES})

      add_executable(test_pointer_lock tests/test_pointer_lock.c)
      target_link_libraries(test_pointer_lock PRIVATE sdlop m)
      target_include_directories(test_pointer_lock PRIVATE src)
      target_compile_options(test_pointer_lock PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      add_dependencies(test_pointer_lock mini_compositor)
      add_test(NAME test_pointer_lock COMMAND test_pointer_lock $<TARGET_FILE:mini_compositor>)

      add_executable(test_touch tests/test_touch.c)
      target_link_libraries(test_touch PRIVATE sdlop m)
      target_include_directories(test_touch PRIVATE src)
      target_compile_options(test_touch PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      add_dependencies(test_touch mini_compositor)
      add_test(NAME test_touch COMMAND test_touch $<TARGET_FILE:mini_compositor>)

      # wl_buffer release contract of software presentation
      add_executable(test_wayland_buffers tests/test_wayland_buffers.c)
      target_include_directories(test_wayland_buffers PRIVATE ${WAYLAND_CLIENT_INCLUDE_DIRS})
      target_link_libraries(test_wayland_buffers PRIVATE sdlop ${WAYLAND_CLIENT_LIBRARIES})
      target_compile_options(test_wayland_buffers PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      add_dependencies(test_wayland_buffers mini_compositor)
      add_test(NAME test_wayland_buffers COMMAND test_wayland_buffers $<TARGET_FILE:mini_compositor>)
      add_test(NAME test_wayland_buffers_viewporter COMMAND test_wayland_buffers $<TARGET_FILE:mini_compositor> viewporter)

      # interactive resizes: configure throttling, lazy window surface resize
      add_executable(test_wayland_resize tests/test_wayland_resize.c)
      target_link_libraries(test_wayland_resize PRIVATE sdlop)
      target_compile_options(test_wayland_resize PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      add_dependencies(test_wayland_resize mini_compositor)
      add_test(NAME test_wayland_resize COMMAND test_wayland_resize $<TARGET_FILE:mini_compositor>)

      # clipboard + primary selection between two SDL processes
      add_executable(test_wayland_clipboard tests/test_wayland_clipboard.c)
      target_link_libraries(test_wayland_clipboard PRIVATE sdlop)
      target_compile_options(test_wayland_clipboard PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      add_dependencies(test_wayland_clipboard mini_compositor)
      add_test(NAME test_wayland_clipboard COMMAND test_wayland_clipboard $<TARGET_FILE:mini_compositor>)
      set_tests_properties(test_wayland_clipboard PROPERTIES TIMEOUT 60)

      # drag-and-drop target (synthetic drags from the mini compositor)
      add_executable(test_wayland_dnd tests/test_wayland_dnd.c)
      target_link_libraries(test_wayland_dnd PRIVATE sdlop)
      target_compile_options(test_wayland_dnd PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      add_dependencies(test_wayland_dnd mini_compositor)
      # HiDPI: fractional / preferred buffer / output scales
      add_executable(test_wayland_cursor tests/test_wayland_cursor.c)
      target_link_libraries(test_wayland_cursor PRIVATE sdlop)
      target_compile_options(test_wayland_cursor PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      add_dependencies(test_wayland_cursor mini_compositor)
      foreach(cursor_mode shape noshape theme)
        add_test(NAME test_wayland_cursor_${cursor_mode}
                 COMMAND test_wayland_cursor $<TARGET_FILE:mini_compositor> ${cursor_mode})
        set_tests_properties(test_wayland_cursor_${cursor_mode} PROPERTIES TIMEOUT 60)
      endforeach()

      add_executable(test_wayland_toplevel tests/test_wayland_toplevel.c)
      target_link_libraries(test_wayland_toplevel PRIVATE sdlop)
      target_compile_options(test_wayland_toplevel PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      add_dependencies(test_wayland_toplevel mini_compositor)
      foreach(toplevel_mode all none)
        add_test(NAME test_wayland_toplevel_${toplevel_mode}
                 COMMAND test_wayland_toplevel $<TARGET_FILE:mini_compositor> ${toplevel_mode})
        set_tests_properties(test_wayland_toplevel_${toplevel_mode} PROPERTIES TIMEOUT 60)
      endforeach()

      add_executable(test_wayland_pen tests/test_wayland_pen.c)
      target_link_libraries(test_wayland_pen PRIVATE sdlop m)
      target_compile_options(test_wayland_pen PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      add_dependencies(test_wayland_pen mini_compositor)
      foreach(pen_mode on off)
        add_test(NAME test_wayland_pen_${pen_mode} COMMAND test_wayland_pen $<TARGET_FILE:mini_compositor> ${pen_mode})
        set_tests_properties(test_wayland_pen_${pen_mode} PROPERTIES TIMEOUT 60)
      endforeach()

      add_executable(test_wayland_wheel tests/test_wayland_wheel.c)
      target_link_libraries(test_wayland_wheel PRIVATE sdlop m)
      target_compile_options(test_wayland_wheel PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      add_dependencies(test_wayland_wheel mini_compositor)
      foreach(wheel_mode v9 v7 v4)
        add_test(NAME test_wayland_wheel_${wheel_mode}
                 COMMAND test_wayland_wheel $<TARGET_FILE:mini_compositor> ${wheel_mode})
        set_tests_properties(test_wayland_wheel_${wheel_mode} PROPERTIES TIMEOUT 60)
      endforeach()
      add_executable(test_wayland_pinch tests/test_wayland_pinch.c)
      target_link_libraries(test_wayland_pinch PRIVATE sdlop m)
      target_compile_options(test_wayland_pinch PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      add_dependencies(test_wayland_pinch mini_compositor)
      foreach(pinch_mode v3 v1 off)
        add_test(NAME test_wayland_pinch_${pinch_mode}
                 COMMAND test_wayland_pinch $<TARGET_FILE:mini_compositor> ${pinch_mode})
        set_tests_properties(test_wayland_pinch_${pinch_mode} PROPERTIES TIMEOUT 60)
      endforeach()

      add_executable(test_wayland_warp tests/test_wayland_warp.c)
      target_link_libraries(test_wayland_warp PRIVATE sdlop)
      target_compile_options(test_wayland_warp PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      add_dependencies(test_wayland_warp mini_compositor)
      foreach(warp_mode warp hint)
        add_test(NAME test_wayland_warp_${warp_mode}
                 COMMAND test_wayland_warp $<TARGET_FILE:mini_compositor> ${warp_mode})
        set_tests_properties(test_wayland_warp_${warp_mode} PROPERTIES TIMEOUT 60)
      endforeach()

      add_executable(test_wayland_textinput tests/test_wayland_textinput.c)
      target_link_libraries(test_wayland_textinput PRIVATE sdlop)
      target_compile_options(test_wayland_textinput PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      add_dependencies(test_wayland_textinput mini_compositor)
      add_test(NAME test_wayland_textinput COMMAND test_wayland_textinput $<TARGET_FILE:mini_compositor>)
      set_tests_properties(test_wayland_textinput PROPERTIES TIMEOUT 60)

      add_executable(test_wayland_hidpi tests/test_wayland_hidpi.c)
      target_link_libraries(test_wayland_hidpi PRIVATE sdlop)
      target_compile_options(test_wayland_hidpi PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      add_dependencies(test_wayland_hidpi mini_compositor)
      foreach(hidpi_mode fractional lowdpi buffer output noviewport)
        add_test(NAME test_wayland_hidpi_${hidpi_mode}
                 COMMAND test_wayland_hidpi $<TARGET_FILE:mini_compositor> ${hidpi_mode})
        set_tests_properties(test_wayland_hidpi_${hidpi_mode} PROPERTIES TIMEOUT 60)
      endforeach()

      foreach(dnd_mode files text bigtext refuse disabled)
        add_test(NAME test_wayland_dnd_${dnd_mode} COMMAND test_wayland_dnd $<TARGET_FILE:mini_compositor> ${dnd_mode})
        set_tests_properties(test_wayland_dnd_${dnd_mode} PROPERTIES TIMEOUT 60)
      endforeach()
    else()
      message(STATUS "wayland-server not found - skipping mini_compositor, test_pointer_lock, test_touch, test_wayland_buffers")
    endif()

    add_executable(smoke_relative_mode tests/smoke_relative_mode.c)
    target_link_libraries(smoke_relative_mode PRIVATE sdlop)
    add_test(NAME smoke_relative_mode COMMAND smoke_relative_mode)

    if(GLESV2_FOUND)
      add_executable(test_gl_matrix tests/test_gl_matrix.c)
      target_link_libraries(test_gl_matrix PRIVATE sdlop ${GLESV2_LIBRARIES})
      target_include_directories(test_gl_matrix PRIVATE src ${GLESV2_INCLUDE_DIRS})
      target_compile_options(test_gl_matrix PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      add_test(NAME test_gl_matrix COMMAND test_gl_matrix)
    else()
      message(STATUS "GLESv2 not found - skipping test_gl_matrix")
    endif()

    if(Vulkan_FOUND)
      add_executable(test_vulkan tests/test_vulkan.c)
      target_link_libraries(test_vulkan PRIVATE sdlop Vulkan::Vulkan)
      target_include_directories(test_vulkan PRIVATE src)
      target_compile_options(test_vulkan PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      add_test(NAME test_vulkan COMMAND test_vulkan)

      add_executable(test_vulkan_compute tests/test_vulkan_compute.c)
      target_link_libraries(test_vulkan_compute PRIVATE sdlop Vulkan::Vulkan)
      target_include_directories(test_vulkan_compute PRIVATE src tests)
      target_compile_options(test_vulkan_compute PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      add_test(NAME test_vulkan_compute COMMAND test_vulkan_compute)

      # Explicit GPU selection: parsing, the strict-miss contract, the offscreen
      # driver's EGL device pick, and the Vulkan device reorder.
      add_executable(test_gpu_select tests/test_gpu_select.c)
      target_link_libraries(test_gpu_select PRIVATE sdlop Vulkan::Vulkan)
      target_include_directories(test_gpu_select PRIVATE src)
      target_compile_options(test_gpu_select PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      add_test(NAME test_gpu_select COMMAND test_gpu_select)

      add_executable(test_vk_offload_live tests/test_vk_offload_live.c)
      target_link_libraries(test_vk_offload_live PRIVATE sdlop Vulkan::Vulkan)
      target_include_directories(test_vk_offload_live PRIVATE src)
      target_compile_options(test_vk_offload_live PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      add_test(NAME test_vk_offload_live COMMAND test_vk_offload_live)
      # Verify VK_EXT_headless_surface swapchain/present readback using the
      # offscreen driver's RAM framebuffer. Skips when the loader/extension is
      # unavailable unless SDLOP_TEST_STRICT=1 is set.
      add_test(NAME test_vk_offload_live_offscreen COMMAND test_vk_offload_live)
      set_tests_properties(test_vk_offload_live_offscreen PROPERTIES
        ENVIRONMENT "SDLOP_TEST_VIDEO_DRIVER=offscreen")
    else()
      message(STATUS "Vulkan not found - skipping test_vulkan, test_vulkan_compute, test_vk_offload_live")
    endif()

    if(WAYLAND_CLIENT_FOUND AND SDLOP_WL_VIRTUAL_INPUT_PROTOCOLS)
      add_executable(test_virtual_input tests/test_virtual_input.c
        ${WL_GEN_DIR}/wlr-virtual-pointer-protocol.c
        ${WL_GEN_DIR}/virtual-keyboard-protocol.c)
      target_link_libraries(test_virtual_input PRIVATE sdlop ${WAYLAND_CLIENT_LIBRARIES})
      target_include_directories(test_virtual_input PRIVATE src ${WL_GEN_DIR} ${WAYLAND_CLIENT_INCLUDE_DIRS})
      target_compile_options(test_virtual_input PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
      add_test(NAME test_virtual_input COMMAND test_virtual_input)
    else()
      message(STATUS "wayland-client or the virtual-input protocol XMLs not found - skipping test_virtual_input")
    endif()
  endif()

  # ---------------------------------------------------------------------------
  # Benchmarks (SDLop vs SDL3)
  # ---------------------------------------------------------------------------
  if(SDLop_BUILD_BENCHMARKS AND NOT WIN32)  # benchmarks diff against system SDL3
    pkg_check_modules(SDL3 sdl3)
    add_executable(bench_events bench/bench_events.c)
    target_link_libraries(bench_events PRIVATE sdlop)
    if(SDL3_FOUND)
      add_executable(bench_events_sdl3 bench/bench_events.c)
      target_compile_definitions(bench_events_sdl3 PRIVATE SDLOP_BENCH_SDL3=1)
      target_include_directories(bench_events_sdl3 PRIVATE ${SDL3_INCLUDE_DIRS})
      target_link_directories(bench_events_sdl3 PRIVATE ${SDL3_LIBRARY_DIRS})
      target_link_libraries(bench_events_sdl3 PRIVATE ${SDL3_LIBRARIES})
    else()
      message(STATUS "SDL3 not found - skipping comparison benchmark")
    endif()
    if(GLESV2_FOUND)
      add_executable(bench_render bench/bench_render.c)
      target_link_libraries(bench_render PRIVATE sdlop ${GLESV2_LIBRARIES})
      target_include_directories(bench_render PRIVATE ${GLESV2_INCLUDE_DIRS})
    else()
      message(STATUS "GLESv2 not found - skipping bench_render")
    endif()
    add_executable(bench_raw_latency bench/bench_raw_latency.c tests/uinput_synth.c)
    target_link_libraries(bench_raw_latency PRIVATE sdlop)
    target_include_directories(bench_raw_latency PRIVATE src tests)
  endif()

  # ABI parity gate: builds tools/abi_probe.c against these headers and against
  # stock SDL3 headers (-DSDL3_REFERENCE_INCLUDE=/path/to/SDL3/include) and
  # diffs every size/offset/enum value. Skipped when no reference is provided.
  if (SDL3_REFERENCE_INCLUDE)
    # Invoked through `sh` so a lost exec bit cannot turn the gate into a
    # CTest failure (or worse, a vacuous pass); the mode is preserved too.
    add_test(NAME abi_check COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_abi_check.sh ${SDL3_REFERENCE_INCLUDE})
  endif()

  # Developer tools (not CTests). SDLop_BUILD_TOOLS=OFF skips them; the
  # injectors are also skipped (with a message) when wayland-client,
  # libxkbcommon or the vendored virtual-input protocol XMLs are missing.
  if (SDLop_BUILD_TOOLS)
    # Manual, externally driven trace tool: waits for a compositor-side input
    # script after READY-INPUT.
    add_executable(behaviour_probe_wayland tools/behaviour_probe_wayland.c)
    target_link_libraries(behaviour_probe_wayland PRIVATE sdlop)
    target_include_directories(behaviour_probe_wayland PRIVATE src)

    if (WAYLAND_CLIENT_FOUND AND XKBCOMMON_FOUND AND SDLOP_WL_VIRTUAL_INPUT_PROTOCOLS)
      # Reference compositor-side driver for the probe: injects the scripted
      # pointer/key sequence once READY-INPUT appears.
      add_executable(behaviour_probe_inject tools/behaviour_probe_inject.c
        ${WL_GEN_DIR}/wlr-virtual-pointer-protocol.c
        ${WL_GEN_DIR}/virtual-keyboard-protocol.c)
      add_dependencies(behaviour_probe_inject sdlop_wayland_protocols)
      target_include_directories(behaviour_probe_inject PRIVATE
        ${WL_GEN_DIR} ${WAYLAND_CLIENT_INCLUDE_DIRS} ${XKBCOMMON_INCLUDE_DIRS})
      target_link_libraries(behaviour_probe_inject PRIVATE
        ${WAYLAND_CLIENT_LIBRARIES} ${XKBCOMMON_LIBRARIES})

      # Wayland behaviour injector (virtual pointer + keyboard script driver);
      # pairs with tests/run_behaviour_wayland.sh
      add_executable(wl_injector tools/wl_injector.c ${WL_GEN_DIR}/virtual-keyboard-protocol.c ${WL_GEN_DIR}/wlr-virtual-pointer-protocol.c)
      target_include_directories(wl_injector PRIVATE ${WL_GEN_DIR} ${WAYLAND_CLIENT_INCLUDE_DIRS} ${XKBCOMMON_INCLUDE_DIRS})
      target_link_libraries(wl_injector PRIVATE ${WAYLAND_CLIENT_LIBRARIES} ${XKBCOMMON_LIBRARIES})
    else()
      message(STATUS "wayland-client, libxkbcommon or the virtual-input protocol XMLs not found - skipping wl_injector, behaviour_probe_inject")
    endif()
  endif()

  # Options gate: SDLOP_* options are read through hints (settable from code)
  if (SDLop_BUILD_TESTS)
    add_test(NAME options_check COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tools/options_check.sh ${CMAKE_CURRENT_SOURCE_DIR})
  endif()

  # Export gate: every function declared in include/SDL3 is exported by the
  # shared library and nothing undeclared is exported.
  if (SDLop_BUILD_TESTS)
    add_test(NAME api_exports_check
             COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tools/api_exports_check.sh
                     $<TARGET_FILE:sdlop_shared> ${CMAKE_CURRENT_SOURCE_DIR}/include)
  endif()

  # Surface differential test: tests/surface_diff.c hashes the result of every
  # blit / conversion / fill / transform case. Built against stock SDL3 as well
  # when both -DSDL3_REFERENCE_INCLUDE and -DSDL3_REFERENCE_LIB are given, the
  # outputs must match exactly; otherwise it runs as a smoke test.
  # (Windows has no run_surface_diff.sh: sh scripts are POSIX-only here.)
  if (SDLop_BUILD_TESTS AND NOT WIN32)
    add_executable(surface_diff tests/surface_diff.c)
    target_link_libraries(surface_diff PRIVATE sdlop)
    if (SDL3_REFERENCE_INCLUDE AND SDL3_REFERENCE_LIB)
      add_executable(surface_diff_ref tests/surface_diff.c)
      target_include_directories(surface_diff_ref BEFORE PRIVATE ${SDL3_REFERENCE_INCLUDE})
      target_link_libraries(surface_diff_ref PRIVATE ${SDL3_REFERENCE_LIB})
      get_filename_component(_sdl3_ref_dir ${SDL3_REFERENCE_LIB} DIRECTORY)
      set_target_properties(surface_diff_ref PROPERTIES BUILD_RPATH ${_sdl3_ref_dir})
      # Invoked through `sh` (like abi_check/options_check) so a lost exec bit
      # cannot turn this gate into a spurious CTest failure.
      add_test(NAME surface_diff
               COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_surface_diff.sh
                       $<TARGET_FILE:surface_diff> $<TARGET_FILE:surface_diff_ref>)
    else()
      add_test(NAME surface_diff
               COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_surface_diff.sh $<TARGET_FILE:surface_diff>)
    endif()
  endif()

  # API subset gate: every SDL_* symbol exported by SDLop must also be exported
  # by stock SDL3 (strict-subset property). Skipped when no reference .so given.
  if (SDL3_REFERENCE_LIB)
    add_test(NAME api_subset_check
             COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tools/api_subset_check.sh
                     $<TARGET_FILE:sdlop_shared> ${SDL3_REFERENCE_LIB})
  endif()

  if (SDLOP_SANITIZERS)
    # llvmpipe/lavapipe leak inside libLLVM under LSan (verified: leak frames are
    # entirely Mesa/LLVM internals); disable leak detection for the GPU tests
    # only - every other test keeps full leak checking
    foreach(t test_gl test_gl_matrix test_glx test_vulkan_compute test_egl_api_x11 test_egl_api_wayland)
      if (TEST ${t})
        set_tests_properties(${t} PROPERTIES ENVIRONMENT "ASAN_OPTIONS=detect_leaks=0")
      endif()
    endforeach()
    # test_vulkan / test_vk_offload_live / test_gl_offload keep leak checking,
    # minus allocations made inside Mesa / the Vulkan loader (tests/lsan_gpu.supp)
    # test_offscreen / test_gl_offload_offscreen reach Mesa's EGL loader too:
    # when libEGL is dlclose'd at shutdown Mesa's own per-device state is
    # reported as leaked through a stack that cannot be symbolized at that
    # point (the library is already unmapped). It is Mesa's allocation, not
    # SDLop's -- the same 2696-byte block appears on the wayland driver and in
    # a standalone dlopen harness with no SDLop in it at all.
    # test_gpu_select drives the same loader (it enumerates physical devices to
    # check the selector), so it needs the same treatment: Ubuntu 24.04's
    # lavapipe leaves one 128-byte block per VkInstance behind, and without this
    # the suppression file is simply not loaded for it.
    # ENVIRONMENT is one property, so this appends to whatever the test already
    # has. Replacing it was a real bug: test_vk_offload_live_offscreen sets
    # SDLOP_TEST_VIDEO_DRIVER earlier, and the plain set_tests_properties() here
    # silently dropped its LSAN_OPTIONS -- so the suppression file was never
    # loaded for the one test whose whole job is to run under the offscreen
    # driver, and its Mesa/lavapipe leaks were reported as ours.
    foreach(t test_vulkan test_vk_offload_live test_gl_offload test_gpu_select
            test_offscreen test_gl_offload_offscreen test_vk_offload_live_offscreen)
      if (TEST ${t})
        get_test_property(${t} ENVIRONMENT _env)
        if (_env STREQUAL "NOTFOUND")
          set(_env "")
        endif()
        set_tests_properties(${t} PROPERTIES ENVIRONMENT
          "${_env};LSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tests/lsan_gpu.supp:print_suppressions=0")
      endif()
    endforeach()
    # test_surface asserts the alloc-failure contract (CreateSurface must
    # return NULL); ASan's allocator aborts on OOM unless allowed to return null
    set_tests_properties(test_surface
      PROPERTIES ENVIRONMENT "ASAN_OPTIONS=allocator_may_return_null=1")
  endif()  # NOT WIN32

  # Exit 77 means "this test could not run here": no DISPLAY, no compositor, no
  # /dev/fb0, no /dev/dri/cardN, no libGL, no Vulkan ICD, no /dev/uinput. The
  # test sources return 77 from those paths. Applying it globally means ctest
  # prints "Skipped" instead of a green tick and 0.00s for a run that asserted
  # nothing -- the difference between a missing capability and a working test,
  # which is how test_window_api_wayland stayed green for its whole life. Set
  # here rather than per-add_test so every registration path is covered.
  get_property(_sdlop_tests DIRECTORY PROPERTY TESTS)
  foreach(t ${_sdlop_tests})
    set_property(TEST ${t} PROPERTY SKIP_RETURN_CODE 77)
  endforeach()
endif()

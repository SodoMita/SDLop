# The web (WebAssembly) build

SDLop's web backend is a plain **wasm32-wasi reactor** plus a small JavaScript
runtime. There is no Emscripten: no `emcc`, no `emscripten.h`, no toolchain
generated JS glue. Any C compiler that can target wasm32-wasi and ships a
wasi-libc works - zig's bundled clang, the wasi-sdk, or a distro clang with a
wasi sysroot. `src/video/web/sdlop_web_host.h` is the whole contract between the
two halves.

## Building

```sh
# zig (bundles wasi-libc; `pip install ziglang` puts it on PATH)
cmake -S . -B build-web -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/wasm32-wasi.cmake
cmake --build build-web

# wasi-sdk
cmake -S . -B build-web -G Ninja \
      -DCMAKE_TOOLCHAIN_FILE=cmake/wasm32-wasi.cmake \
      -DWASI_SDK_PATH=/opt/wasi-sdk
```

The build writes the modules (`test_web.wasm`, `example_*.wasm`, ...) and a
`web/` directory holding the runtime (`sdlop.mjs`, `gl_handles.mjs`) and the
generated WebGL glue (`webgl_glue.mjs`, from `tools/gen_webgl.py`).

Two test tiers:

```sh
ctest --test-dir build-web -E browser   # node: the runtime, the WASI shim,
                                        # the WebGL dispatcher against a mock context
ctest --test-dir build-web -R browser   # headless Chromium: a real DOM, a real
                                        # WebGL 1/2 context, real input events
```

The browser tier needs a Chromium binary (`CHROME_PATH`) and
`tests/web/node_modules` (`npm install` in `tests/web`); without them the
browser tests fail rather than skip.

## Running a module

```js
import { boot } from "./build-web/web/sdlop.mjs";

await boot({ wasm: "./build-web/example_window.wasm" });
```

`boot()` instantiates the module, runs `_initialize`, installs the DOM listeners
and calls the application's entry point. It resolves with the exit code.
`loadSDLop()` is the same without the entry point, for a page that wants to
drive the module itself.

A page that embeds somebody else's module should pass the options that keep the
host from acting on the module's behalf: `allowEval: false` (the default) leaves
`sdlop_host_eval()` - the test hook that evaluates JavaScript in the page -
disabled, and `autoMotionPermission: false` stops the runtime from re-asking for
the iOS motion permission on the first press.

## The pieces

| file | what it is |
|---|---|
| `src/video/web/sdlop_web.c` | the video driver: canvas windows, input, the software-framebuffer presenter, GL context creation |
| `src/video/web/sdlop_web_host.h` | the host ABI: 27 `sdlop_host_*` imports, three sleep imports, and the `sdlop_web_*` exports the page calls |
| `src/video/web/webgl_api.def` | the GL entry-point table (name, C signature, marshalling kind) |
| `tools/gen_webgl.py` | turns the def into C trampolines, the import table and the JS entry-point list |
| `web/sdlop.mjs` | the runtime: WASI, DOM input, WebGL dispatch, sensors, frames |
| `web/gl_handles.mjs` | GL name <-> WebGL object registry, and GL's deferred delete rules |
| `web/webgl_glue.mjs` | generated (in the build tree, not in the source tree) |
| `src/SDL_keyboard_web.c` | a US layout keymap: there is no xkbcommon on the web |

## WebGL

GL is not linked. Every GL entry point is a wasm import from the module `gl`,
and the runtime forwards it to the current `WebGLRenderingContext`. The
generated C trampoline of the same name is what `SDL_GL_GetProcAddress()`
returns, so an app links against the numbers it gets from SDL exactly as on the
desktop.

* **Context selection.** `SDL_GL_CONTEXT_MAJOR_VERSION >= 3` asks for `webgl2`,
  everything else for `webgl`. A request the browser cannot satisfy fails
  (`SDL_GL_CreateContext()` returns NULL with an error) - never a quiet
  downgrade - and profiles other than ES, or ES above 3.0, are refused.
  `SDL_GL_GetAttribute()` reports the version of the context that is current,
  not the attributes left over from the request.
* **Object names.** WebGL returns and takes JavaScript objects where GL uses
  `GLuint`s. A per-context registry (`web/gl_handles.mjs`) maps one to the
  other, so `glCreateShader`/`glGenBuffers`/... hand the app a name and
  `glBindTexture`/`glUseProgram`/... get it back. `0` is never handed out: it
  means "no object", like GL. A name only resolves in the context that issued
  it.
* **Generated names are reserved, not objects.** ES: the names `glGen*` returns
  "acquire state and type only when they are first bound", so `glIsBuffer()`
  answers false for a fresh name and true from the first *successful* bind on.
  A bind that the context rejects (`glBindBuffer(0xDEAD, name)` is
  `GL_INVALID_ENUM` and binds nothing) does not realize the name either.
  The runtime also pre-checks the state it can see: a `glBeginQuery` on a
  target that already has an active query, or a transform-feedback buffer
  rebind while transform feedback is active, is `GL_INVALID_OPERATION` and
  leaves the name reserved too. Checks it does not model - buffer sizes and
  offset alignment for `glBindBufferRange`, for instance - are the
  context's to raise, and a name may still be realized for those.
* **One class per name.** A name carries the class its creator gave it
  (`buffer`, `texture`, `vertexarray`, ...). Handing it to a call of another
  class is `GL_INVALID_OPERATION` and nothing reaches WebGL - a wrong WebIDL
  type would throw a `TypeError` through the wasm import and abort the module.
  Object-valued queries (`GL_ARRAY_BUFFER_BINDING`, `GL_CURRENT_PROGRAM`,
  `GL_VERTEX_ARRAY_BINDING`, a framebuffer attachment name, ...) return the name
  of the object they find, classified with the same vocabulary the generated
  glue uses, so a name that came back from a query answers its own `glIs*()`
  and reaches its own deleter. An object whose class cannot be determined is a
  `GL_INVALID_OPERATION` for that query rather than a name nothing can use.
* **Deferred deletion.** `glDeleteShader()` and `glDeleteProgram()` do not end
  the object while GL keeps it alive: an attached shader and the current program
  stay valid (and keep rendering) until they are detached / no longer current.
  `glIsShader`/`glIsProgram` agree, because a test that says "the name is dead"
  while the app still draws with it is a lie.
* **Client arrays.** WebGL has no client-side vertex or index arrays:
  `glVertexAttribPointer`/`glDrawElements` take a byte offset into the bound
  buffer, so an app has to `glBufferData()` its data first. The software
  presenter does exactly that.
* **PBO and buffer mapping.** GLES 3 pixel-pack/unpack buffers are byte offsets
  in WebGL, so the C pointer is forwarded as an offset when one is bound.
  `glMapBufferRange`/`glFlushMappedBufferRange`/`glUnmapBuffer` are emulated on
  top of `getBufferSubData`/`bufferSubData` (with the ES state queries
  `GL_BUFFER_MAPPED`, `GL_BUFFER_ACCESS_FLAGS`, `GL_BUFFER_MAP_LENGTH`,
  `GL_BUFFER_MAP_OFFSET` answered from the emulation), and drawing from a mapped
  buffer raises `GL_INVALID_OPERATION` as GL requires. Deleting a mapped buffer
  (`glDeleteBuffers`) implicitly unmaps it and frees its mapping block, so the
  block can be reused by another buffer - ES 3.0 2.10.3.1, "Buffers are
  implicitly unmapped as a side effect of deletion", and it reports no error.
* **Pixel transfers.** The typed array offered to WebGL is sized from the
  ES pixel-store layout (alignment, row length, row/pixel skips, and for 3D
  uploads image height/image skips) and uses the array class the type demands -
  a `GL_UNSIGNED_SHORT_5_6_5` upload must be a `Uint16Array`. The same applies
  to `glReadPixels` and its pack state.
* **State queries.** `glGetIntegerv`/`glGetFloatv`/`glGetBooleanv` go through
  `getParameter()`; a result that is an object (a binding, an attachment) comes
  back as the GL name the app knows.
* **Extensions.** `glGetStringi(GL_EXTENSIONS, i)` + `GL_NUM_EXTENSIONS` on
  WebGL 2, the `GL_EXTENSIONS` string on WebGL 1. Names are reported in
  their GLES spelling through a WebGL-to-GLES mirror (`WEBGL_draw_buffers`
  appears as `GL_EXT_draw_buffers`). The mirror is a one-to-one transcription
  of names that exist in a Khronos GLES header, not an inference from the
  WebGL name: `WEBGL_compressed_texture_s3tc_srgb` is
  `GL_EXT_texture_compression_s3tc_srgb` (not `..._compression_srgb`),
  `WEBGL_compressed_texture_atc` is `GL_AMD_compressed_ATC_texture` (an AMD
  extension, not EXT), and `WEBGL_compressed_texture_etc` reports *no* GLES
  name at all - ETC2/EAC is core in ES 3.0, and calling it
  `GL_OES_compressed_ETC1_RGB8_texture` would claim the ETC1 token
  (`GL_ETC1_RGB8_OES`) that the extension does not provide. ETC1 is reported
  only for `WEBGL_compressed_texture_etc1`. A stale or invented name is an
  error rather than a compatibility favour: unlike ES 2.0's
  generate-on-bind, a name an app could not have obtained from a driver is
  not passed through. Names with no GLES spelling, and
  extensions whose methods this bridge cannot dispatch (they live on the
  extension object, which SDL has no API to reach), are not reported at
  all: "supported" never means `SDL_GL_GetProcAddress()` answers NULL.
  Every reported extension is enabled when the context is created, so
  `#extension` directives, extension enums and compressed formats work
  without probing; probing through `SDL_GL_ExtensionSupported()` still
  works and still enables (WebGL extensions are opt-in). The extension
  methods themselves - suffixed entry points like `glBindVertexArrayOES`,
  `glDrawBuffersEXT`, `glQueryCounterEXT` - are not bridged, so timestamp
  queries are out of scope too: WebGL has no core `queryCounter` (neither
  the WebGL 2 IDL nor `gl3.h` declares one). On WebGL 1 the core-named
  ES 3 parity functions (instancing, VAOs, draw buffers) are gated to
  WebGL 2 as before, so those three extensions are not advertised there.
* **A lost context is not an exception.** The runtime keeps answering the calls
  WebGL still serves and turns the rest into no-ops, so the app's loop keeps
  running until it hears about the loss.

What is *not* there, and why: WebGL 2 is GLES 3.0, so the four GLES 3.0
functions WebGL 2 deliberately lacks (`glGetProgramBinary`, `glProgramBinary`,
`glProgramParameteri`, `glShaderBinary`) are not bridged - `GetProcAddress`
returns NULL - and nothing from GLES 3.1/3.2 is (no SSBOs, atomics, compute,
`glMemoryBarrier`, no `glGetBooleani_v`, which is 3.1 and not 3.0). GLES 2.0 is
complete by name: 141 of 142 functions, the only gap `glShaderBinary`, which
WebGL 1 does not provide - and every one of those names is reachable on the
context version that needs it (the eight ES 2.0 getters that sit after the
ES 3 marker in `webgl_api.def` are level 2 like the rest). "Complete" is
name coverage, not a claim about the extension-provided ES 3 parity
functions on WebGL 1; see Extensions above.

`SDL_GL_GetProcAddress()` fails closed: an ES 3 entry point answers NULL unless
a WebGL 2 context this driver created is current, so an app that probes before
creating its context cannot end up with an ES 3 pointer it will call against
WebGL 1.

Counts and pointers are checked before WebGL sees them, because WebGL cannot
express either error: a negative count (`glGenBuffers`, `glDeleteBuffers`,
`glShaderSource`, `glTransformFeedbackVaryings`, `glGetUniformIndices`,
`glGetActiveUniformsiv`, `glDrawArrays[Instanced]`,
`glDrawElements[Instanced]`, `glDrawRangeElements`, `glDrawBuffers`,
`glInvalidate[Sub]Framebuffer`, `glUniform*[v]`, `glUniformMatrix*`, and the
`bufSize` of `glGetShaderInfoLog`/`glGetProgramInfoLog`/`glGetShaderSource`/
`glGetActive[Attrib|Uniform]`/`glGetActiveUniformBlockName`/`glGetSynciv`)
is `GL_INVALID_VALUE`, and a count the C pointer cannot address is
`GL_INVALID_OPERATION` rather than a silently shortened array. A count of zero
stays legal: it is the "nothing to do" form GL defines.

Object names get one more GL-compatibility rule: `glIsBuffer()` and friends
answer from the name registry, with the object class the name was created as.
WebGL only realizes an object when it is first *bound*, so it answers `false`
for a name `glGenBuffers()` has just handed out - and so does this bridge,
because that is the ES rule too ("they acquire state and type only when they
are first bound"). The registry's answer and the browser's therefore agree, and
the name answers `true` from the first successful bind on. A `glCreate*()` name
(`glCreateShader`, `glCreateProgram`) is an object from the moment it is
returned, also as in ES.

## Software-framebuffer windows

A canvas has exactly one WebGL context. Calling `SDL_GL_CreateContext()`
again on a window that already has one returns `NULL` with the error
`This window already has a WebGL context`; each window keeps its own
context. The software presenter counts as that context: presenting a
window's surface before any app context exists makes the presenter create
one, and a later `SDL_GL_CreateContext()` on the same window is refused
the same way - create the GL context first and the presenter reuses it,
which is the order the blit path itself prefers. `SDL_GetWindowSurface()` on a window
that also has an `SDL_GLContext` therefore blits through the app's context: the
runtime snapshots the app's state before the blit (program, viewport, the
texture bindings of the active unit and unit 0, the array-buffer binding, the
unpack layout, the vertex attrib arrays it uses, the enable bits a full-screen
quad must not inherit, the colour mask) and restores all of it afterwards, along
with the context that was current. A software-only window gets a WebGL 1 context
of its own, created on first present.

## Characteristics worth knowing

* one thread: `SDL_CreateThread()` fails as on any threadless platform and
  semaphores are counters. The mutex/once/rwlock/TLS primitives compile to plain
  code, so the link does not depend on a wasi-libc's pthread stubs. (An opt-in
  threaded variant exists: `-DSDLOP_WEB_THREADS=ON` builds real WebAssembly
  threads on shared memory - see the "Threads (opt-in)" section in the README
  and `docs/web-threads-design.md`. The default build described here stays
  threadless.)
* sleeping needs the host. With JSPI (`WebAssembly.Suspending`/`promising`,
  auto-detected) `SDL_Delay` really is a timer and the page keeps running;
  without it the same call spins and blocks the page. `SDL_MAIN_USE_CALLBACKS`
  is the entry point that never needs to block.
* there are no files: stdin/stdout/stderr work, everything else answers
  `ENOSYS`, and `fd_seek` answers `ESPIPE` rather than pretending.
* `SDL_OpenURL()` only opens `http:`/`https:` URLs - a `javascript:` or `data:`
  URL executes in the page's own origin, and a page that runs a module it does
  not fully trust must not be talked into that.
* strings handed to the page (titles, URLs) are copied into a fixed 4096-byte
  arena with a bound, so a very long title is truncated rather than running off
  the end of it.

## Tests

| test | what it covers |
|---|---|
| `test_web` (node + browser) | the driver: windows, canvas sizing, resize, title, display modes, the GL-string cache, GL context rejections |
| `test_web_gl` (browser) | the GL object model end to end: shaders, programs, uniforms, buffers, textures, FBOs, VAOs, queries, samplers, syncs, transform feedback, 3D textures, ES 3.0 attributes and uniforms, deletion |
| `test_web_frames`, `test_web_block`, `test_web_dom_sleep`, `test_web_rate` | the frame loop, blocking `SDL_Delay` with and without JSPI |
| `test_web_sensor`, `test_web_hidpi` | DeviceMotion sensors, and high-density canvases at ratio 2 |
| `test_web_dom_sleep` | `SDL_Delay` from a DOM handler must spin, not suspend |
| `test_canvas_size` (node) | backing store vs CSS box vs logical size, and mouse coordinates |
| `test_host_policy` (node) | `sdlop_host_eval` off by default, URL policy, the iOS motion-permission state machine |
| `test_gl_dispatch` (node) | the WebGL bridge against a mock context: full IDL/GLES coverage, every entry point reaches a real method, argument marshalling, hostile arguments and lost contexts never throw |
| `check_no_pthread` (node) | the web objects reference no `pthread_*` symbol |

/*
  SDLop - explicit GPU selection shared by the Vulkan and OpenGL backends.

  Stock SDL3 has no way to say "use the second GPU": every path takes whatever
  the platform hands back first, which on a multi-GPU machine is whichever the
  driver enumerates first, and on a machine with a software rasterizer may be
  llvmpipe/lavapipe even when a real GPU exists.

  SDLop already reorders its device lists so hardware comes first (see
  wrap_vkEnumeratePhysicalDevices and probe_egl_devices). This file adds the
  ability to name a device instead of trusting that order.

  Selection is by name first, index second:

    SDLOP_VULKAN_GPU / SDLOP_VK_GPU    Vulkan only
    SDLOP_GL_GPU                       OpenGL/EGL only (offscreen, kmsdrm, ...)
    SDLOP_GPU / SDLOP_GPU_DEVICE       both, unless a per-API name is set

  Each variable accepts:
    <n>              index into the *sorted* device list (hardware first)
    "software"       the first device reported as a CPU/software renderer
    "hardware"       the first device reported as a real GPU (the default)
    <substring>      first device whose name contains this, case-insensitively
                     e.g. "AMD", "NVIDIA", "llvmpipe", "RADV"

  The same names work through SDL_Hint:
    SDL_SetHint(SDLOP_HINT_GPU, "NVIDIA");
  because every SDLOP_* option is a hint, so code and environment share one
  syntax.

  A name that matches nothing is an error on the path that needed the device,
  not a silent fallback: silently rendering on the wrong GPU is exactly the
  failure this feature exists to prevent. SDLOP_GPU_STRICT=0 downgrades that
  to a warning for apps that would rather start anyway.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#ifndef sdlop_gpu_select_h_
#define sdlop_gpu_select_h_

#include "internal/sdlop_internal.h"
#include <stdbool.h>
#include <stdint.h>

/* Which API is asking. A GPU can be both, so the answer is per-call. */
typedef enum SDLOP_GPUApi
{
    SDLOP_GPU_API_VULKAN = 0,
    SDLOP_GPU_API_OPENGL = 1,
} SDLOP_GPUApi;

/* What the configured selector means for one API. */
typedef enum SDLOP_GPUSelectionKind
{
    /* no selector set: keep the existing behaviour (hardware first) */
    SDLOP_GPU_SELECT_DEFAULT = 0,
    /* an explicit index into the sorted device list */
    SDLOP_GPU_SELECT_INDEX,
    /* symbolic: first hardware device (the default ordering already does this) */
    SDLOP_GPU_SELECT_HARDWARE,
    /* symbolic: first software/CPU device */
    SDLOP_GPU_SELECT_SOFTWARE,
    /* a case-insensitive substring of the device/renderer name */
    SDLOP_GPU_SELECT_NAME,
} SDLOP_GPUSelectionKind;

typedef struct SDLOP_GPUSelection
{
    SDLOP_GPUSelectionKind kind;
    int index;          /* valid when kind == INDEX */
    const char *name;   /* valid when kind == NAME; points into the hint value */
} SDLOP_GPUSelection;

/* Which env/hint names apply to `api`, in precedence order, and the value.
 * Returns NULL when nothing is set. `*source` (optional) receives the name
 * that supplied it, for logging and error messages. */
const char *SDLOP_GPU_GetSelector(SDLOP_GPUApi api, const char **source);

/* Parse the selector for `api`. Never fails; an unparseable value yields
 * SDLOP_GPU_SELECT_DEFAULT and logs a warning naming the variable. */
SDLOP_GPUSelection SDLOP_GPU_GetSelection(SDLOP_GPUApi api);

/* True when a selector was configured for this API (any kind but DEFAULT). */
bool SDLOP_GPU_HasSelection(SDLOP_GPUApi api);

/* Whether a selector that matched nothing should abort instead of warning.
 * SDLOP_GPU_STRICT=0 turns it off; the default is on. */
bool SDLOP_GPU_SelectionIsStrict(void);

/* ------------------------------------------------------------------ */
/* Selection over a device list                                       */
/* ------------------------------------------------------------------ */

/* A device as the selection code sees it. Callers fill these in; the fields
 * are what both backends can supply cheaply.
 *
 * `is_software` must be the backend's own verdict (Vulkan deviceType
 * CPU/OTHER, or the EGL_MESA_device_software marker / renderer name), because
 * that is what "software" and "hardware" resolve against. */
typedef struct SDLOP_GPUDeviceInfo
{
    const char *name;   /* deviceName / EGL renderer string; may be NULL */
    bool is_software;
    /* opaque: the backend's own handle, returned by the pick */
    void *handle;
} SDLOP_GPUDeviceInfo;

typedef enum SDLOP_GPUPickResult
{
    /* `index` is the chosen device */
    SDLOP_GPU_PICK_OK = 0,
    /* no selector configured: caller keeps whatever it would have done */
    SDLOP_GPU_PICK_NO_SELECTION,
    /* a selector was configured and nothing matched (see SDL_GetError) */
    SDLOP_GPU_PICK_NO_MATCH,
} SDLOP_GPUPickResult;

/* Choose an index into `devices` for `api`.
 *
 * `devices` is expected in the backend's preference order (hardware first),
 * because INDEX is documented as indexing that order. Returns the index in
 * `*chosen`. On NO_MATCH the error is set when strict, and a warning is logged
 * either way. */
SDLOP_GPUPickResult SDLOP_GPU_PickDevice(SDLOP_GPUApi api,
                                         const SDLOP_GPUDeviceInfo *devices,
                                         int count,
                                         int *chosen);

/* Human-readable device list for logs and error messages, e.g.
 * "0: AMD Radeon RX 7900 (hardware), 1: llvmpipe (software)".
 * Writes at most `cap` bytes. */
void SDLOP_GPU_DescribeDevices(const SDLOP_GPUDeviceInfo *devices, int count,
                               char *out, size_t cap);

#endif /* sdlop_gpu_select_h_ */

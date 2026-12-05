/*
  SDLop - explicit GPU selection shared by the Vulkan and OpenGL backends.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "internal/sdlop_internal.h"
#include <video/sdlop_gpu_select.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int ascii_lower(int c)
{
    return (c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c;
}

/* Case-insensitive substring test without pulling in locale-dependent
 * strcasestr (which is a GNU extension and not available on every target). */
static bool contains_nocase(const char *haystack, const char *needle)
{
    if (!haystack || !needle || !*needle) {
        return false;
    }
    const size_t nlen = strlen(needle);
    for (const char *h = haystack; *h; h++) {
        size_t i = 0;
        while (i < nlen && h[i] && ascii_lower((unsigned char)h[i]) == ascii_lower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) {
            return true;
        }
    }
    return false;
}

static bool is_integer(const char *s)
{
    if (!s || !*s) {
        return false;
    }
    if (*s == '+' || *s == '-') {
        s++;
    }
    if (!*s) {
        return false;
    }
    for (; *s; s++) {
        if (*s < '0' || *s > '9') {
            return false;
        }
    }
    return true;
}

const char *SDLOP_GPU_GetSelector(SDLOP_GPUApi api, const char **source)
{
    static const char *const vulkan_names[] = {
        SDLOP_HINT_VULKAN_GPU, SDLOP_HINT_VK_GPU, SDLOP_HINT_GPU, SDLOP_HINT_GPU_DEVICE, NULL
    };
    static const char *const opengl_names[] = {
        SDLOP_HINT_GL_GPU, SDLOP_HINT_GPU, SDLOP_HINT_GPU_DEVICE, NULL
    };
    const char *const *names = (api == SDLOP_GPU_API_VULKAN) ? vulkan_names : opengl_names;

    for (int i = 0; names[i]; i++) {
        const char *v = SDLOP_HintFirst((const char *const[]){ names[i], NULL });
        if (v && *v) {
            if (source) {
                *source = names[i];
            }
            return v;
        }
    }
    if (source) {
        *source = NULL;
    }
    return NULL;
}

SDLOP_GPUSelection SDLOP_GPU_GetSelection(SDLOP_GPUApi api)
{
    SDLOP_GPUSelection sel = { SDLOP_GPU_SELECT_DEFAULT, 0, NULL };
    const char *source = NULL;
    const char *v = SDLOP_GPU_GetSelector(api, &source);
    if (!v) {
        return sel;
    }

    if (is_integer(v)) {
        sel.kind = SDLOP_GPU_SELECT_INDEX;
        sel.index = atoi(v);
        if (sel.index < 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO,
                        "SDLop: %s=\"%s\" is negative; ignoring the GPU selector", source, v);
            sel.kind = SDLOP_GPU_SELECT_DEFAULT;
        }
        return sel;
    }
    if (strcasecmp(v, "hardware") == 0 || strcasecmp(v, "auto") == 0 ||
        strcasecmp(v, "default") == 0) {
        sel.kind = SDLOP_GPU_SELECT_HARDWARE;
        return sel;
    }
    if (strcasecmp(v, "software") == 0 || strcasecmp(v, "llvmpipe") == 0 ||
        strcasecmp(v, "lavapipe") == 0 || strcasecmp(v, "cpu") == 0) {
        /* These four all mean "the software device", and the name forms also
         * work as substrings below; handled here so they need no match. */
        sel.kind = SDLOP_GPU_SELECT_SOFTWARE;
        return sel;
    }
    sel.kind = SDLOP_GPU_SELECT_NAME;
    sel.name = v;
    return sel;
}

bool SDLOP_GPU_HasSelection(SDLOP_GPUApi api)
{
    return SDLOP_GPU_GetSelection(api).kind != SDLOP_GPU_SELECT_DEFAULT;
}

bool SDLOP_GPU_SelectionIsStrict(void)
{
    return SDLOP_HintFlag(SDLOP_HINT_GPU_STRICT, true);
}

void SDLOP_GPU_DescribeDevices(const SDLOP_GPUDeviceInfo *devices, int count, char *out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    size_t used = 0;
    for (int i = 0; i < count; i++) {
        const char *name = devices[i].name && devices[i].name[0] ? devices[i].name : "(unnamed)";
        const int n = snprintf(out + used, cap - used, "%s%d: %s (%s)",
                               i == 0 ? "" : ", ", i, name,
                               devices[i].is_software ? "software" : "hardware");
        if (n < 0 || (size_t)n >= cap - used) {
            return; /* truncated: the caller still gets a usable prefix */
        }
        used += (size_t)n;
    }
}

SDLOP_GPUPickResult SDLOP_GPU_PickDevice(SDLOP_GPUApi api,
                                         const SDLOP_GPUDeviceInfo *devices,
                                         int count,
                                         int *chosen)
{
    const char *source = NULL;
    const char *selector = SDLOP_GPU_GetSelector(api, &source);
    if (!selector) {
        return SDLOP_GPU_PICK_NO_SELECTION;
    }
    const SDLOP_GPUSelection sel = SDLOP_GPU_GetSelection(api);
    if (sel.kind == SDLOP_GPU_SELECT_DEFAULT) {
        return SDLOP_GPU_PICK_NO_SELECTION;
    }

    int pick = -1;
    switch (sel.kind) {
    case SDLOP_GPU_SELECT_INDEX:
        if (sel.index < count) {
            pick = sel.index;
        }
        break;
    case SDLOP_GPU_SELECT_HARDWARE:
        for (int i = 0; i < count; i++) {
            if (!devices[i].is_software) {
                pick = i;
                break;
            }
        }
        break;
    case SDLOP_GPU_SELECT_SOFTWARE:
        for (int i = 0; i < count; i++) {
            if (devices[i].is_software) {
                pick = i;
                break;
            }
        }
        break;
    case SDLOP_GPU_SELECT_NAME:
        for (int i = 0; i < count; i++) {
            if (contains_nocase(devices[i].name, sel.name)) {
                pick = i;
                break;
            }
        }
        break;
    case SDLOP_GPU_SELECT_DEFAULT:
    default:
        return SDLOP_GPU_PICK_NO_SELECTION;
    }

    if (pick >= 0) {
        if (chosen) {
            *chosen = pick;
        }
        return SDLOP_GPU_PICK_OK;
    }

    char list[512];
    SDLOP_GPU_DescribeDevices(devices, count, list, sizeof(list));
    if (SDLOP_GPU_SelectionIsStrict()) {
        SDL_SetError("%s=\"%s\" matched no %s device (available: %s)",
                     source, selector,
                     api == SDLOP_GPU_API_VULKAN ? "Vulkan" : "OpenGL",
                     list[0] ? list : "none");
        return SDLOP_GPU_PICK_NO_MATCH;
    }
    SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO,
                "SDLop: %s=\"%s\" matched no %s device (available: %s); continuing with the default order",
                source, selector, api == SDLOP_GPU_API_VULKAN ? "Vulkan" : "OpenGL",
                list[0] ? list : "none");
    return SDLOP_GPU_PICK_NO_MATCH;
}

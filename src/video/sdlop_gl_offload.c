/*
  SDLop - Headless GPU OpenGL offload for software-rendered outputs.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "sdlop_gl_offload_internal.h"

/* ------------------------------------------------------------------ */
/* Policy + string helpers                                             */
/* ------------------------------------------------------------------ */

SDLOP_GLOffloadPolicy SDLOP_GLOffload_GetPolicy(void)
{
    /* SDL_SetHint or the environment; the GL option before the global one */
    static const char *const names[] = { SDLOP_HINT_GL_OFFLOAD, SDLOP_HINT_OFFLOAD, NULL };
    const char *v = SDLOP_HintFirst(names);
    if (!v || !*v || strcasecmp(v, "auto") == 0) {
        return SDLOP_GL_OFFLOAD_AUTO;
    }
    if (strcmp(v, "0") == 0 || strcasecmp(v, "off") == 0 ||
        strcasecmp(v, "false") == 0 || strcasecmp(v, "no") == 0) {
        return SDLOP_GL_OFFLOAD_NEVER;
    }
    if (strcmp(v, "1") == 0 || strcasecmp(v, "on") == 0 ||
        strcasecmp(v, "true") == 0 || strcasecmp(v, "yes") == 0 ||
        strcasecmp(v, "force") == 0) {
        return SDLOP_GL_OFFLOAD_FORCE;
    }
    return SDLOP_GL_OFFLOAD_AUTO;
}

static bool strcasestr_ascii(const char *haystack, const char *needle)
{
    if (!haystack || !needle || !*needle) {
        return false;
    }
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) {
            return true;
        }
    }
    return false;
}

bool SDLOP_GLOffload_IsSoftwareRenderer(const char *renderer)
{
    if (!renderer || !*renderer) {
        return false;
    }
    if (strcasestr_ascii(renderer, "llvmpipe") ||
        strcasestr_ascii(renderer, "softpipe") ||
        strcasestr_ascii(renderer, "swrast") ||
        strcasestr_ascii(renderer, "software rasterizer") ||
        strcasestr_ascii(renderer, "openswr") ||
        strcasestr_ascii(renderer, "lavapipe")) {
        return true;
    }
    /* Match "SWR" as a whole token (e.g. "SWR ..." or "Mesa SWR") without
     * false-positives on arbitrary hardware names. */
    for (const char *p = renderer; *p; p++) {
        if ((p == renderer || (!isalnum((unsigned char)p[-1]) && p[-1] != '_')) &&
            tolower((unsigned char)p[0]) == 's' &&
            tolower((unsigned char)p[1]) == 'w' &&
            tolower((unsigned char)p[2]) == 'r' &&
            !isalnum((unsigned char)p[3]) && p[3] != '_') {
            return true;
        }
    }
    return false;
}

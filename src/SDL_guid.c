/* SDLop - GUID string conversion (SDL_GUIDToString/SDL_StringToGUID),
   split from SDL_misc.c (SDL3: src/SDL_guid.c). Zlib license, see LICENSE. */

#include "internal/sdlop_internal.h"

/* ------------------------------------------------------------------ */
/* GUID                                                                */
/* ------------------------------------------------------------------ */

void SDL_GUIDToString(SDL_GUID guid, char *pszGUID, int cbGUID)
{
    static const char k_rgchHexToASCII[] = "0123456789abcdef";
    if (!pszGUID || cbGUID <= 0) {
        return;
    }
    for (int i = 0; i < (int)sizeof(guid.data) && i < (cbGUID - 1) / 2; i++) {
        const unsigned char c = guid.data[i];
        *pszGUID++ = k_rgchHexToASCII[c >> 4];
        *pszGUID++ = k_rgchHexToASCII[c & 0x0F];
    }
    *pszGUID = '\0';
}

static unsigned char guid_nibble(unsigned char c)
{
    if (c >= '0' && c <= '9') {
        return (unsigned char)(c - '0');
    }
    if (c >= 'A' && c <= 'F') {
        return (unsigned char)(c - 'A' + 0x0a);
    }
    if (c >= 'a' && c <= 'f') {
        return (unsigned char)(c - 'a' + 0x0a);
    }
    return 0; /* invalid characters read as 0, like stock */
}

SDL_GUID SDL_StringToGUID(const char *pchGUID)
{
    SDL_GUID guid;
    SDL_zero(guid);
    if (!pchGUID) {
        return guid;
    }
    size_t len = strlen(pchGUID) & ~(size_t)1; /* even */
    Uint8 *p = guid.data;
    for (size_t i = 0; i < len && p < guid.data + sizeof(guid.data); i += 2, p++) {
        *p = (Uint8)((guid_nibble((unsigned char)pchGUID[i]) << 4) | guid_nibble((unsigned char)pchGUID[i + 1]));
    }
    return guid;
}


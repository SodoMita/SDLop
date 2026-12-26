/*
  SDLop - HarmonyOS / OpenHarmony clipboard.

  Reads and writes through the pasteboard + UDMF C APIs, which is what SDL3's
  SDL_openharmonyclipboard.c does (libsdl-org/SDL#16281, zlib licensed) rather
  than the ArkTS @ohos.pasteboard bridge the Android backend has to use.

  Two platform facts shape this file:

  - The pasteboard holds UDMF records, not bytes. The only portable content type
    SDLop's clipboard contract needs is plain text, so a "text/plain;charset=utf-8"
    offer is written as one plain-text record and read back from one.
  - Reading another app's clipboard content requires ohos.permission.READ_PASTEBOARD,
    which is a *system* grant: a normal AppGallery application cannot request it,
    and every read fails with a permission error code instead. That is why
    GetClipboardData returns NULL quietly (SDL_GetClipboardText then reports the
    error) rather than treating it as a driver bug, and why HasClipboardData
    prefers the metadata calls, which do not need the permission.

  Portions Copyright (C) 1997-2026 Sam Lantinga <slouken@libsdl.org> (SDL3).
  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#include "sdlop_ohos_internal.h"

#include <database/pasteboard/oh_pasteboard.h>
#include <database/udmf/udmf.h>
#include <database/udmf/uds.h>

#include <stdlib.h>
#include <string.h>

/* UDMF MIME types, spelled as the platform spells them. */
#define OHOS_MIME_TEXT_PLAIN "text/plain"

/* SDL's mime for UTF-8 text (SDL_clipboard.c). */
static const char *const ohos_offer_mime_types[] = { "text/plain;charset=utf-8" };

static OH_Pasteboard *ohos_pasteboard(void)
{
    /* Created per call on purpose. OH_Pasteboard_Create() is cheap (it does not
     * open a session) and holding one across SDL_Quit() would outlive the
     * ability that owns it; the subscribe/unsubscribe API needs a long-lived
     * object, which is a later milestone (see docs/harmonyos-status.md). */
    return OH_Pasteboard_Create();
}

/* The pasteboard's primary plain-text content, malloc'd; NULL when there is
 * none (empty clipboard, non-text content, or a denied read).
 *
 * OH_UdmfData_GetPrimaryPlainText() fills a caller-created UDS object, which is
 * the shape this SDK's C API uses for every record getter - the object is
 * created and destroyed here, the data owns nothing of it. Doing it through
 * OH_UdmfData_GetRecords() instead would need the caller to know whether the
 * returned array is owned by the data or malloc'd per call, and the headers
 * document neither; the primary-content helper avoids the question entirely. */
static char *ohos_read_text(OH_Pasteboard *pb)
{
    int status = 0;
    OH_UdmfData *data = OH_Pasteboard_GetData(pb, &status);
    if (!data) {
        SDL_SetError("ohos: OH_Pasteboard_GetData failed (%d); reading another app's clipboard needs "
                     "ohos.permission.READ_PASTEBOARD", status);
        return NULL;
    }

    char *result = NULL;
    OH_UdsPlainText *plain = OH_UdsPlainText_Create();
    if (plain) {
        if (OH_UdmfData_GetPrimaryPlainText(data, plain) == 0) {
            const char *content = OH_UdsPlainText_GetContent(plain);
            if (content) {
                result = strdup(content);
            }
        }
        OH_UdsPlainText_Destroy(plain);
    }
    if (!result) {
        SDL_SetError("ohos: clipboard holds no plain text");
    }
    OH_UdmfData_Destroy(data);
    return result;
}

bool SDLOP_OHOS_SetClipboardData(SDLop_VideoDevice *device)
{
    (void)device;
    /* The offer list is consulted before the data because the data is lazy: the
     * core calls back into the application on demand, so an app that offered
     * only text/html has no text to give, and an app that offered an empty
     * string does have one (NULL from the callback). Telling those two apart is
     * the difference between a correct refusal and SDL_SetClipboardText("")
     * failing. */
    size_t num_offered = 0;
    const char *const *offered = SDLOP_GetClipboardOfferMimeTypes(&num_offered);
    bool offers_text = false;
    for (size_t i = 0; i < num_offered; i++) {
        if (offered[i] && SDL_strcasecmp(offered[i], "text/plain;charset=utf-8") == 0) {
            offers_text = true;
            break;
        }
    }
    if (!offers_text) {
        return SDL_SetError("ohos: the pasteboard holds plain text only, and this clipboard offer has no text/plain");
    }
    size_t size = 0;
    char *text = (char *)SDLOP_GetInternalClipboardData("text/plain;charset=utf-8", &size);
    bool owned = true;
    if (!text) {
        text = (char *)""; /* a legitimately empty offer */
        owned = false;
    }

    OH_Pasteboard *pb = ohos_pasteboard();
    if (!pb) {
        if (owned) {
            free(text);
        }
        return SDL_SetError("ohos: OH_Pasteboard_Create failed");
    }

    bool ok = false;
    OH_UdsPlainText *plain = OH_UdsPlainText_Create();
    OH_UdmfRecord *record = OH_UdmfRecord_Create();
    OH_UdmfData *data = OH_UdmfData_Create();
    if (plain && record && data && OH_UdsPlainText_SetContent(plain, (const char *)text) == 0 &&
        OH_UdmfRecord_AddPlainText(record, plain) == 0 && OH_UdmfData_AddRecord(data, record) == 0) {
        ok = OH_Pasteboard_SetData(pb, data) == 0;
    }
    if (!ok) {
        SDL_SetError("ohos: writing the pasteboard failed");
    }
    /* All three objects are released after the write whatever the outcome. That
     * is SDL3's verified sequence (SDL_openharmonyclipboard.c
     * OPENHARMONY_SetClipboardText): the pasteboard copies the content rather
     * than taking ownership. */
    if (data) {
        OH_UdmfData_Destroy(data);
    }
    if (record) {
        OH_UdmfRecord_Destroy(record);
    }
    if (plain) {
        OH_UdsPlainText_Destroy(plain);
    }
    OH_Pasteboard_Destroy(pb);
    if (owned) {
        free(text);
    }

    /* No SDLOP_SendClipboardUpdate() here: SDL_clipboard.c sends the owner=true
     * update itself once this returns successfully, and sending it twice would
     * hand the application two SDL_EVENT_CLIPBOARD_UPDATE for one copy. */
    return ok;
}

void *SDLOP_OHOS_GetClipboardData(SDLop_VideoDevice *device, const char *mime_type, size_t *size)
{
    (void)device;
    if (!mime_type || SDL_strcasecmp(mime_type, "text/plain;charset=utf-8") != 0) {
        return NULL; /* plain text is all this backend offers; HTML stays unread */
    }
    OH_Pasteboard *pb = ohos_pasteboard();
    if (!pb) {
        return NULL;
    }
    char *text = ohos_read_text(pb);
    OH_Pasteboard_Destroy(pb);
    if (!text) {
        return NULL;
    }
    if (size) {
        *size = strlen(text);
    }
    return text; /* malloc'd, which is what the core expects */
}

bool SDLOP_OHOS_HasClipboardData(SDLop_VideoDevice *device, const char *mime_type)
{
    (void)device;
    if (!mime_type || SDL_strcasecmp(mime_type, "text/plain;charset=utf-8") != 0) {
        return false;
    }
    OH_Pasteboard *pb = ohos_pasteboard();
    if (!pb) {
        return false;
    }
    /* HasType describes the pasteboard without transferring its content, so
     * unlike reading it does not need the restricted permission. That is the
     * difference between SDL_HasClipboardText() being truthful and being
     * wrong. There is deliberately no HasData fallback: HasData is true for
     * any content at all, so an image-only clipboard would claim to hold
     * text that GetClipboardData then cannot produce. */
    const bool has = OH_Pasteboard_HasType(pb, OHOS_MIME_TEXT_PLAIN);
    OH_Pasteboard_Destroy(pb);
    return has;
}

const char *const *SDLOP_OHOS_GetTextMimeTypes(SDLop_VideoDevice *device, size_t *num_mime_types)
{
    (void)device;
    if (num_mime_types) {
        *num_mime_types = SDL_arraysize(ohos_offer_mime_types);
    }
    return ohos_offer_mime_types;
}

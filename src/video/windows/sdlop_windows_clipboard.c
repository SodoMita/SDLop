/* SDLop - Windows clipboard (text/HTML/image via the Win32 clipboard,
   CF_UNICODETEXT/CF_DIB and the HTML Format), split from
   sdlop_windows.c (SDL3 layout: SDL_windowsclipboard.c).
   Zlib license, see LICENSE. */

#include "internal/sdlop_internal.h"

#ifdef _WIN32

#include "sdlop_windows.h"


/* Formats a caller should see as text when reading the clipboard. */
static bool win32_is_text_mime_type(const char *mime_type)
{
    /* SDL3 uses the same prefix test (SDL_IsTextMimeType). */
    return SDL_strncmp(mime_type, "text", 4) == 0;
}

/* Any window of ours will do as the clipboard owner; NULL is also valid (the
 * clipboard is then owned by the task), so this never fails the operation. */
static HWND win32_clipboard_window(void)
{
    SDL_Window *window = sdlop.keyboard_focus;
    if (!window) {
        window = sdlop.windows;
    }
    if (window && window->driverdata) {
        return ((SDLop_Win32WindowData *)window->driverdata)->hwnd;
    }
    return NULL;
}

/* The clipboard is a shared resource: another process may hold it open, so
 * retry briefly instead of failing outright (as SDL3 does). */
bool win32_open_clipboard(void)
{
    HWND owner = win32_clipboard_window();
    int attempt;

    for (attempt = 0; attempt < 3; ++attempt) {
        if (OpenClipboard(owner)) {
            return true;
        }
        SDL_Delay(10);
    }
    return SDL_SetError("Couldn't open clipboard");
}

UINT win32_clipboard_format_png(void)
{
    static UINT format;
    if (!format) {
        format = RegisterClipboardFormatW(L"PNG");
    }
    return format;
}

static bool win32_set_clipboard_text(const char *mime_type)
{
    size_t size = 0;
    wchar_t *wide;
    HGLOBAL memory;
    int length;
    bool result = false;

    /* One fetch: SDLOP_GetInternalClipboardData runs the application's data
     * callback, and asking twice for the size and then the bytes called it
     * twice for a single copy. */
    void *utf8 = SDLOP_GetInternalClipboardData(mime_type, &size);
    if (!utf8) {
        return true; /* the app offered no text under this type */
    }
    if (!size) {
        SDL_free(utf8);
        return true;
    }

    length = MultiByteToWideChar(CP_UTF8, 0, (const char *)utf8, (int)size, NULL, 0);
    if (length > 0) {
        memory = GlobalAlloc(GMEM_MOVEABLE, ((SIZE_T)length + 1) * sizeof(wchar_t));
        if (memory) {
            wide = (wchar_t *)GlobalLock(memory);
            if (wide) {
                MultiByteToWideChar(CP_UTF8, 0, (const char *)utf8, (int)size, wide, length);
                wide[length] = L'\0';
                GlobalUnlock(memory);
                if (SetClipboardData(CF_UNICODETEXT, memory)) {
                    result = true; /* the system owns the block now */
                } else {
                    GlobalFree(memory);
                    SDL_SetError("Couldn't set clipboard data");
                }
            } else {
                GlobalFree(memory);
                SDL_SetError("Couldn't lock clipboard memory");
            }
        } else {
            SDL_SetError("Couldn't allocate clipboard memory");
        }
    }
    SDL_free(utf8);
    return result;
}

/* text/html is exposed to Windows apps as CF_HTML: a header of byte offsets,
 * then the markup. The offsets are ten-digit fixed width fields, so they can be
 * patched after the header is laid out. They are located by name rather than by
 * hardcoded positions -- an earlier version used positions I had counted by
 * hand, and every one was wrong, which overwrote "StartHTML" with digits. */
static void win32_patch_offset(char *buffer, const char *field, size_t value)
{
    char *at = SDL_strstr(buffer, field);
    if (at) {
        char digits[16];
        SDL_snprintf(digits, sizeof(digits), "%010lu", (unsigned long)value);
        SDL_memcpy(at + SDL_strlen(field), digits, 10);
    }
}

static bool win32_set_clipboard_html(const char *mime_type)
{
    static const char header[] =
        "Version:0.9\r\n"
        "StartHTML:" "0000000000" "\r\n"
        "EndHTML:" "0000000000" "\r\n"
        "StartFragment:" "0000000000" "\r\n"
        "EndFragment:" "0000000000" "\r\n";
    static const char open_marker[] = "<!--StartFragment-->";
    static const char close_marker[] = "<!--EndFragment-->";
    size_t size = 0;
    void *html;
    char *buffer;
    HGLOBAL memory = NULL;
    const size_t header_len = sizeof(header) - 1;
    const size_t open_len = sizeof(open_marker) - 1;
    const size_t close_len = sizeof(close_marker) - 1;
    const size_t fragment_start = header_len + open_len;
    size_t total;
    UINT format;
    bool result = false;

    html = SDLOP_GetInternalClipboardData(mime_type, &size);
    if (!html) {
        return true; /* the app offered no HTML under this type */
    }
    if (!size) {
        SDL_free(html);
        return true;
    }
    total = header_len + open_len + size + close_len;

    buffer = (char *)SDL_malloc(total);
    if (!buffer) {
        SDL_free(html);
        return SDL_SetError("Out of memory");
    }
    SDL_memcpy(buffer, header, header_len);
    SDL_memcpy(buffer + header_len, open_marker, open_len);
    SDL_memcpy(buffer + fragment_start, html, size);
    SDL_memcpy(buffer + fragment_start + size, close_marker, close_len);
    SDL_free(html);

    /* StartHTML is the offset of the HTML *context*, not of the "Version:"
     * header: the spec starts it at "<html>" (or at the fragment when that is
     * omitted, as here), and readers that take 0 literally try to parse the
     * Version/StartHTML lines as markup. */
    win32_patch_offset(buffer, "StartHTML:", fragment_start);
    win32_patch_offset(buffer, "EndHTML:", total);
    win32_patch_offset(buffer, "StartFragment:", fragment_start);
    win32_patch_offset(buffer, "EndFragment:", fragment_start + size);

    memory = GlobalAlloc(GMEM_MOVEABLE, total);
    if (memory) {
        void *locked = GlobalLock(memory);
        if (locked) {
            SDL_memcpy(locked, buffer, total);
            GlobalUnlock(memory);
            format = RegisterClipboardFormatW(L"HTML Format");
            if (format && SetClipboardData(format, memory)) {
                result = true;
                SDL_free(buffer);
                return result;
            }
            GlobalFree(memory);
        } else {
            GlobalFree(memory);
        }
    } else {
        SDL_SetError("Out of memory");
    }
    SDL_free(buffer);
    if (!result) {
        /* A FALSE return with no error set leaves callers with a stale
         * SDL_GetError() from something unrelated. */
        SDL_SetError("Couldn't set clipboard data");
    }
    return result;
}

static bool win32_set_clipboard_image(const char *mime_type)
{
    size_t size = 0;
    void *data;
    HGLOBAL memory;
    bool result = false;

    data = SDLOP_GetInternalClipboardData(mime_type, &size);
    if (!data) {
        return true;
    }
    if (!size) {
        SDL_free(data);
        return true;
    }

    memory = GlobalAlloc(GMEM_MOVEABLE, size);
    if (memory) {
        void *locked = GlobalLock(memory);
        if (locked) {
            SDL_memcpy(locked, data, size);
            GlobalUnlock(memory);
            if (SetClipboardData(win32_clipboard_format_png(), memory)) {
                result = true;
            } else {
                GlobalFree(memory);
            }
        } else {
            GlobalFree(memory);
        }
    }
    SDL_free(data);
    return result;
}

bool win32_SetClipboardData(SDLop_VideoDevice *device)
{
    const char *const *mime_types = NULL;
    size_t count = 0;
    size_t i;
    bool result = true;

    (void)device;
    mime_types = SDLOP_GetClipboardOfferMimeTypes(&count);
    if (!win32_open_clipboard()) {
        return false;
    }
    EmptyClipboard();
    for (i = 0; i < count; ++i) {
        const char *mime_type = mime_types[i];
        if (win32_is_text_mime_type(mime_type)) {
            /* Windows has one text flavour; offer the first text type only,
             * as SDL3 does. */
            if (!win32_set_clipboard_text(mime_type)) {
                result = false;
            }
            break;
        }
    }
    for (i = 0; i < count; ++i) {
        const char *mime_type = mime_types[i];
        if (SDL_strcmp(mime_type, "text/html") == 0) {
            if (!win32_set_clipboard_html(mime_type)) {
                result = false;
            }
        } else if (SDL_strcmp(mime_type, "image/png") == 0) {
            if (!win32_set_clipboard_image(mime_type)) {
                result = false;
            }
        }
    }
    CloseClipboard();
    /* Own change: adopt the new sequence number, or the next SDL_PumpEvents
     * sees a foreign sequence, concludes the clipboard changed hands and
     * cancels the application's own offer (cleanup callback, MIME data freed,
     * plus a spurious CLIPBOARD_UPDATE with owner == false). */
    win32_clipboard_sequence = GetClipboardSequenceNumber();
    return result;
}

/* CF_UNICODETEXT is an HGLOBAL owned by another process. -1 makes
 * WideCharToMultiByte scan for a NUL, so first bound that scan with
 * GlobalSize() (dropping an odd trailing byte that is not a wchar_t). */
static char *win32_clipboard_text_from_unicode(HANDLE handle)
{
    const size_t chars = (size_t)GlobalSize(handle) / sizeof(wchar_t);
    const wchar_t *wide = (const wchar_t *)GlobalLock(handle);
    char *utf8 = NULL;
    size_t len;

    if (!wide) {
        return NULL;
    }
    for (len = 0; len < chars && wide[len]; ++len) {
        /* require a terminator inside the block before using cb = -1 */
    }
    if (len < chars) {
        const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide, -1, NULL, 0, NULL, NULL);
        if (bytes > 0) {
            utf8 = (char *)SDL_malloc((size_t)bytes);
            if (utf8) {
                WideCharToMultiByte(CP_UTF8, 0, wide, -1, utf8, bytes, NULL, NULL);
            }
        }
    }
    GlobalUnlock(handle);
    return utf8;
}

/* CF_TEXT is the ANSI flavour. Wine and Windows both still expose it, and an
 * app that only understands CF_TEXT has nothing otherwise. */
static char *win32_clipboard_text_from_ansi(HANDLE handle)
{
    const size_t available = (size_t)GlobalSize(handle);
    const char *ansi = (const char *)GlobalLock(handle);
    char *utf8 = NULL;

    if (ansi) {
        /* MultiByteToWideChar takes an int count, so refuse a block that
         * cannot be described by one. */
        if (available <= 0x7FFFFFFFu) {
            size_t len = 0;

            /* Bound the conversion by GlobalSize(): cb = -1 on a foreign
             * HGLOBAL can walk past its end if the other app omitted NUL. */
            while (len < available && ansi[len]) {
                len++;
            }
            if (len < available) {
                const int needed = MultiByteToWideChar(CP_ACP, 0, ansi, (int)len, NULL, 0);
                if (needed > 0) {
                    wchar_t *wide = (wchar_t *)SDL_malloc(((size_t)needed + 1) * sizeof(wchar_t));
                    if (wide && MultiByteToWideChar(CP_ACP, 0, ansi, (int)len, wide, needed) == needed) {
                        wide[needed] = 0; /* -1 now stops inside our own buffer */
                        const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide, -1, NULL, 0, NULL, NULL);
                        if (bytes > 0) {
                            utf8 = (char *)SDL_malloc((size_t)bytes);
                            if (utf8) {
                                WideCharToMultiByte(CP_UTF8, 0, wide, -1, utf8, bytes, NULL, NULL);
                            }
                        }
                    }
                    SDL_free(wide);
                }
            }
        }
        GlobalUnlock(handle);
    }
    return utf8;
}

void *win32_GetClipboardData(SDLop_VideoDevice *device, const char *mime_type, size_t *size)
{
    void *data = NULL;

    (void)device;
    *size = 0;
    if (win32_is_text_mime_type(mime_type)) {
        if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
            if (win32_open_clipboard()) {
                HANDLE handle = GetClipboardData(CF_UNICODETEXT);
                if (handle) {
                    char *utf8 = win32_clipboard_text_from_unicode(handle);
                    if (utf8) {
                        *size = SDL_strlen(utf8);
                        data = utf8;
                    }
                }
                CloseClipboard();
            }
        } else if (IsClipboardFormatAvailable(CF_TEXT)) {
            if (win32_open_clipboard()) {
                HANDLE handle = GetClipboardData(CF_TEXT);
                if (handle) {
                    char *utf8 = win32_clipboard_text_from_ansi(handle);
                    if (utf8) {
                        *size = SDL_strlen(utf8);
                        data = utf8;
                    }
                }
                CloseClipboard();
            }
        }
        return data;
    }
    if (SDL_strcmp(mime_type, "image/png") == 0) {
        const UINT format = win32_clipboard_format_png();
        if (format && IsClipboardFormatAvailable(format) && win32_open_clipboard()) {
            HANDLE handle = GetClipboardData(format);
            if (handle) {
                const size_t bytes = (size_t)GlobalSize(handle);
                const void *locked = GlobalLock(handle);
                if (locked) {
                    data = SDL_malloc(bytes);
                    if (data) {
                        SDL_memcpy(data, locked, bytes);
                        *size = bytes;
                    }
                    GlobalUnlock(handle);
                }
            }
            CloseClipboard();
        }
        return data;
    }
    return SDLOP_GetInternalClipboardData(mime_type, size);
}

bool win32_HasClipboardData(SDLop_VideoDevice *device, const char *mime_type)
{
    (void)device;
    if (win32_is_text_mime_type(mime_type)) {
        return (IsClipboardFormatAvailable(CF_UNICODETEXT) ||
                IsClipboardFormatAvailable(CF_TEXT)) ? true : false;
    }
    if (SDL_strcmp(mime_type, "image/png") == 0) {
        const UINT format = win32_clipboard_format_png();
        return (format && IsClipboardFormatAvailable(format)) ? true : false;
    }
    return SDLOP_HasInternalClipboardData(mime_type);
}


#endif /* _WIN32 */

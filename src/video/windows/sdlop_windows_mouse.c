/*
  SDLop - Windows cursors (mouse), split from sdlop_windows.c (SDL3 layout).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "internal/sdlop_internal.h"
#include "internal/sdlop_win32_keymap.h"

#ifdef _WIN32

#include "sdlop_windows.h"

#include <windowsx.h>
#include <imm.h>
#include <shellapi.h>

/* ------------------------------------------------------------------ */
/* Cursors                                                             */
/* ------------------------------------------------------------------ */

/* Map an SDL system cursor onto the Win32 stock cursor id. SDL3 does the same
 * through WINCURSORTYPE; the diagonal resizes have no Win32 stock cursor, so
 * they fall back to the double arrow pair, as SDL3 does. */
static LPCTSTR win32_cursor_name(SDL_SystemCursor id)
{
    switch (id) {
    case SDL_SYSTEM_CURSOR_TEXT: return IDC_IBEAM;
    case SDL_SYSTEM_CURSOR_WAIT: return IDC_WAIT;
    case SDL_SYSTEM_CURSOR_CROSSHAIR: return IDC_CROSS;
    case SDL_SYSTEM_CURSOR_PROGRESS: return IDC_APPSTARTING;
    case SDL_SYSTEM_CURSOR_NWSE_RESIZE: return IDC_SIZENWSE;
    case SDL_SYSTEM_CURSOR_NESW_RESIZE: return IDC_SIZENESW;
    case SDL_SYSTEM_CURSOR_EW_RESIZE: return IDC_SIZEWE;
    case SDL_SYSTEM_CURSOR_NS_RESIZE: return IDC_SIZENS;
    case SDL_SYSTEM_CURSOR_MOVE: return IDC_SIZEALL;
    case SDL_SYSTEM_CURSOR_NOT_ALLOWED: return IDC_NO;
    case SDL_SYSTEM_CURSOR_POINTER: return IDC_HAND;
    case SDL_SYSTEM_CURSOR_NW_RESIZE:
    case SDL_SYSTEM_CURSOR_SE_RESIZE: return IDC_SIZENWSE;
    case SDL_SYSTEM_CURSOR_NE_RESIZE:
    case SDL_SYSTEM_CURSOR_SW_RESIZE: return IDC_SIZENESW;
    case SDL_SYSTEM_CURSOR_E_RESIZE:
    case SDL_SYSTEM_CURSOR_W_RESIZE: return IDC_SIZEWE;
    case SDL_SYSTEM_CURSOR_N_RESIZE:
    case SDL_SYSTEM_CURSOR_S_RESIZE: return IDC_SIZENS;
    case SDL_SYSTEM_CURSOR_DEFAULT:
    default: return IDC_ARROW;
    }
}

/* Build a Win32 cursor from the ARGB8888 image the core prepared. Win32 wants
 * a 1-bit AND mask plus a 1-bit XOR mask, so alpha is thresholded: pixels that
 * are more than half opaque become part of the image, the rest stay
 * transparent (AND mask 1, XOR mask 0). */
static HCURSOR win32_create_cursor_from_surface(SDL_Surface *surface, int hot_x, int hot_y)
{
    const int w = surface->w;
    const int h = surface->h;
    ICONINFO info;
    HBITMAP color = NULL, mask = NULL;
    HCURSOR cursor = NULL;
    const size_t mask_stride = (((size_t)w + 15) / 16) * 2;
    const size_t color_stride = (((size_t)w * 32 + 31) / 32) * 4;
    Uint8 *mask_bits = (Uint8 *)SDL_calloc(mask_stride, (size_t)h);
    Uint8 *color_bits = (Uint8 *)SDL_calloc(color_stride, (size_t)h);

    if (!mask_bits || !color_bits) {
        SDL_free(mask_bits);
        SDL_free(color_bits);
        return NULL;
    }

    for (int y = 0; y < h; y++) {
        const Uint32 *row = (const Uint32 *)((const Uint8 *)surface->pixels + y * surface->pitch);
        for (int x = 0; x < w; x++) {
            const Uint32 argb = row[x];
            const Uint8 alpha = (Uint8)(argb >> 24);
            const Uint8 r = (Uint8)(argb >> 16);
            const Uint8 g = (Uint8)(argb >> 8);
            const Uint8 b = (Uint8)(argb);
            /* 1bpp, MSB first, rows are DWORD-aligned */
            const size_t bit = mask_stride * (size_t)y + (size_t)x / 8;
            const Uint8 bit_mask = (Uint8)(0x80 >> (x % 8));
            const size_t cbit = color_stride * (size_t)y + ((size_t)x * 4);
            const Uint32 rgb = ((Uint32)r << 16) | ((Uint32)g << 8) | (Uint32)b;
            if (alpha >= 0x80) {
                mask_bits[bit] &= (Uint8)~bit_mask; /* opaque: AND 0 */
                SDL_memcpy(&color_bits[cbit], &rgb, 4);
            } else {
                mask_bits[bit] |= bit_mask;        /* transparent: AND 1, XOR 0 */
            }
        }
    }

    color = CreateBitmap(w, h, 1, 32, color_bits);
    mask = CreateBitmap(w, h, 1, 1, mask_bits);
    if (color && mask) {
        SDL_zero(info);
        info.fIcon = FALSE;
        info.xHotspot = (DWORD)hot_x;
        info.yHotspot = (DWORD)hot_y;
        info.hbmMask = mask;
        info.hbmColor = color;
        cursor = CreateIconIndirect(&info);
    }
    if (color) {
        DeleteObject(color);
    }
    if (mask) {
        DeleteObject(mask);
    }
    SDL_free(mask_bits);
    SDL_free(color_bits);
    return cursor;
}

/* Show/hide by installing the cursor itself, the way SDL3 does, instead of
 * moving Win32's ShowCursor() counter: the counter is process-global state
 * that no longer matches when application threads call ShowCursor(), and a
 * NULL cursor leaves nothing on screen anyway. */
 bool win32_ShowCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor)
{
    (void)device;
    if (sdlop.keyboard_focus == NULL && sdlop.mouse_focus == NULL) {
        return true; /* no window of ours to install it on */
    }
    SetCursor(cursor ? (HCURSOR)cursor->internal : NULL);
    return true;
}

/* Warp to a point in window coordinates. The window messages report the
 * motion, so the core does not need a synthetic event. */
 bool win32_WarpMouse(SDLop_VideoDevice *device, SDL_Window *window, float x, float y)
{
    (void)device;
    SDLop_Win32WindowData *data = window ? (SDLop_Win32WindowData *)window->driverdata : NULL;
    POINT pt;
    if (!data || !data->hwnd) {
        return false;
    }
    pt.x = (LONG)SDL_lroundf(x);
    pt.y = (LONG)SDL_lroundf(y);
    if (!ClientToScreen(data->hwnd, &pt)) {
        return false;
    }
    /* Windows occasionally ignores a SetCursorPos() to the position the cursor
     * is already at (and over RDP it coalesces them), so nudge by one pixel
     * and come back -- same trick as SDL3's WIN_SetCursorPos(). */
    SetCursorPos(pt.x, pt.y);
    SetCursorPos(pt.x + 1, pt.y);
    return SetCursorPos(pt.x, pt.y) ? true : false;
}

 bool win32_WarpMouseGlobal(SDLop_VideoDevice *device, float x, float y)
{
    (void)device;
    /* the desktop is in physical pixels and so is SetCursorPos, so these are
     * already the right units once the process is DPI aware */
    return SetCursorPos((int)SDL_lroundf(x), (int)SDL_lroundf(y)) ? true : false;
}

/* The real buttons, even when the window is not focused: this is what
 * SDL_GetGlobalMouseState() is for. */
 SDL_MouseButtonFlags win32_GetGlobalMouseState(SDLop_VideoDevice *device, float *x, float *y)
{
    (void)device;
    POINT pt;
    SDL_MouseButtonFlags flags = 0;

    if (GetCursorPos(&pt)) {
        if (x) {
            *x = (float)pt.x;
        }
        if (y) {
            *y = (float)pt.y;
        }
    }
    if (GetAsyncKeyState(VK_LBUTTON) & 0x8000) {
        flags |= SDL_BUTTON_LMASK;
    }
    if (GetAsyncKeyState(VK_MBUTTON) & 0x8000) {
        flags |= SDL_BUTTON_MMASK;
    }
    if (GetAsyncKeyState(VK_RBUTTON) & 0x8000) {
        flags |= SDL_BUTTON_RMASK;
    }
    if (GetAsyncKeyState(VK_XBUTTON1) & 0x8000) {
        flags |= SDL_BUTTON_X1MASK;
    }
    if (GetAsyncKeyState(VK_XBUTTON2) & 0x8000) {
        flags |= SDL_BUTTON_X2MASK;
    }
    if (GetSystemMetrics(SM_SWAPBUTTON)) {
        /* swap left and right */
        if (flags & SDL_BUTTON_LMASK) {
            flags &= ~SDL_BUTTON_LMASK;
            flags |= SDL_BUTTON_RMASK;
        } else if (flags & SDL_BUTTON_RMASK) {
            flags &= ~SDL_BUTTON_RMASK;
            flags |= SDL_BUTTON_LMASK;
        }
    }
    return flags;
}

 bool win32_CreateCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor)
{
    (void)device;
    HCURSOR hcursor;
    if (cursor->surface) {
        hcursor = win32_create_cursor_from_surface(cursor->surface, cursor->hot_x, cursor->hot_y);
        if (!hcursor) {
            return SDL_SetError("Couldn't create a Windows cursor from the image");
        }
    } else {
        /* shared stock cursors are owned by the system: copy them so FreeCursor
         * can treat every cursor the same way, as SDL3 does */
        /* IDC_* are MAKEINTRESOURCE(), narrow unless UNICODE is defined, so
         * go through the resource id rather than the macro's type. */
        hcursor = CopyCursor(LoadCursorW(NULL,
                                         (LPCWSTR)win32_cursor_name(cursor->system_id)));
        if (!hcursor) {
            return SDL_SetError("Couldn't load the Windows system cursor");
        }
    }
    cursor->internal = (void *)hcursor;
    return true;
}

 void win32_FreeCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor)
{
    (void)device;
    HCURSOR hcursor = (HCURSOR)cursor->internal;
    if (hcursor && SDLOP_GetCurrentCursor() == cursor) {
        SetCursor(NULL);
    }
    if (hcursor) {
        DestroyCursor(hcursor);
    }
    cursor->internal = NULL;
}

 bool win32_SetWindowMouseRect(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (!data || !data->hwnd) {
        return true;
    }
    /* SDL_SetWindowMouseRect: clip the cursor to the rect, or the window */
    RECT clip;
    if (window->mouse_rect.w > 0 && window->mouse_rect.h > 0) {
        clip.left = window->mouse_rect.x;
        clip.top = window->mouse_rect.y;
        clip.right = clip.left + window->mouse_rect.w;
        clip.bottom = clip.top + window->mouse_rect.h;
        MapWindowPoints(data->hwnd, NULL, (POINT *)&clip, 2);
    } else if (window->flags & (SDL_WINDOW_MOUSE_GRABBED | SDL_WINDOW_MOUSE_RELATIVE_MODE)) {
        /* No rect but the pointer is grabbed: clip to the window, as before. */
        GetWindowRect(data->hwnd, &clip);
    } else {
        /* SDL_SetWindowMouseRect(w, NULL) on an ungrabbed window means "stop
         * confining the pointer", not "confine it to the whole window". */
        release_cursor_clip(data);
        return true;
    }
    ClipCursor(&clip);
    data->cursor_clipped_rect = clip;
    return true;
}

 bool win32_SetWindowMouseGrab(SDLop_VideoDevice *device, SDL_Window *window, bool grabbed)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (!data || !data->hwnd) {
        return true;
    }
    if (grabbed) {
        RECT rc;
        GetWindowRect(data->hwnd, &rc);
        ClipCursor(&rc);
        data->cursor_clipped_rect = rc;
        SetCapture(data->hwnd);
    } else {
        release_cursor_clip(data);
        ReleaseCapture();
    }
    return true;
}

 bool win32_SetWindowKeyboardGrab(SDLop_VideoDevice *device, SDL_Window *window, bool grabbed)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (!data || !data->hwnd) {
        return true;
    }
    if (grabbed) {
        SetFocus(data->hwnd);
    }
    return true;
}

 bool win32_FlashWindow(SDLop_VideoDevice *device, SDL_Window *window, SDL_FlashOperation operation)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (!data || !data->hwnd) {
        return SDL_SetError("Window has no HWND");
    }
    FLASHWINFO fi;
    SDL_zero(fi);
    fi.cbSize = sizeof(fi);
    fi.hwnd = data->hwnd;
    switch (operation) {
    case SDL_FLASH_CANCEL:
        fi.dwFlags = FLASHW_STOP;
        break;
    case SDL_FLASH_BRIEFLY:
        fi.dwFlags = FLASHW_TRAY;
        fi.uCount = 1;
        break;
    case SDL_FLASH_UNTIL_FOCUSED:
        fi.dwFlags = FLASHW_TRAY | FLASHW_TIMERNOFG;
        break;
    default:
        return SDL_Unsupported();
    }
    /* FlashWindowEx() returns the window's *previous* active state, not a
     * success flag. Treating FALSE as failure reported an error for every
     * flash of a window that did not have focus -- which is the whole point of
     * flashing -- and left SDL_GetError() describing a flash that worked. */
    FlashWindowEx(&fi);
    return true;
}

 void win32_AcceptDragAndDrop(SDL_Window *window, bool accept)
{
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (data && data->hwnd) {
        DragAcceptFiles(data->hwnd, accept ? TRUE : FALSE);
    }
}

 bool win32_SetWindowFocusable(SDLop_VideoDevice *device, SDL_Window *window, bool focusable)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (!data || !data->hwnd) {
        return true;
    }
    LONG_PTR exstyle = GetWindowLongPtrW(data->hwnd, GWL_EXSTYLE);
    if (focusable) {
        exstyle &= ~WS_EX_NOACTIVATE;
    } else {
        exstyle |= WS_EX_NOACTIVATE;
    }
    SetWindowLongPtrW(data->hwnd, GWL_EXSTYLE, exstyle);
    return true;
}

 bool win32_SetWindowParent(SDLop_VideoDevice *device, SDL_Window *window, SDL_Window *parent)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (!data || !data->hwnd) {
        return true;
    }
    HWND parent_hwnd = NULL;
    if (parent && parent->driverdata) {
        parent_hwnd = ((SDLop_Win32WindowData *)parent->driverdata)->hwnd;
    }
    SetWindowLongPtrW(data->hwnd, GWLP_HWNDPARENT, (LONG_PTR)parent_hwnd);
    return true;
}

 bool win32_SetWindowModal(SDLop_VideoDevice *device, SDL_Window *window, bool modal)
{
    (void)device;
    /* Modality in Win32 is the parent being *disabled*: with the owner window
     * blocked, clicks and input go nowhere, which is what "modal" means to the
     * user. Returning true without touching it -- as this did -- made
     * SDL_SetWindowModal a no-op that reported success, while stock SDL3
     * (WIN_SetWindowModal) disables the parent. Re-enable on the way out,
     * unless the window is hidden: SDL hides a modal window before clearing
     * the flag, and re-enabling there would leave the parent live with no
     * dialog on screen. */
    if (!window->parent || !window->parent->driverdata || !window->driverdata) {
        return true;
    }
    {
        SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
        SDLop_Win32WindowData *pdata = (SDLop_Win32WindowData *)window->parent->driverdata;
        if (!data->hwnd || !pdata->hwnd) {
            return true;
        }
        if (modal) {
            EnableWindow(pdata->hwnd, FALSE);
        } else if (!(window->flags & SDL_WINDOW_HIDDEN)) {
            EnableWindow(pdata->hwnd, TRUE);
        }
    }
    return true;
}

 bool win32_SetWindowIcon(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface *icon)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (!data || !data->hwnd) {
        return true;
    }
    if (!icon) {
        return SDL_InvalidParamError("icon");
    }
    /* Build a 32-bpp DIB and hand it to SetIcon; Windows keeps the bitmap. */
    SDL_Surface *argb = SDL_ConvertSurface(icon, SDL_PIXELFORMAT_ARGB8888);
    if (!argb) {
        return false;
    }
    BITMAPV5HEADER bi;
    SDL_zero(bi);
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = argb->w;
    bi.bV5Height = -argb->h;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;
    void *bits = NULL;
    HDC hdc = GetDC(data->hwnd);
    HBITMAP color = CreateDIBSection(hdc, (BITMAPINFO *)&bi, DIB_RGB_COLORS, &bits, NULL, 0);
    ReleaseDC(data->hwnd, hdc);
    HBITMAP mask = CreateBitmap(argb->w, argb->h, 1, 1, NULL);
    if (!color || !mask || !bits) {
        if (color) DeleteObject(color);
        if (mask) DeleteObject(mask);
        SDL_DestroySurface(argb);
        return SDL_SetError("Couldn't create icon bitmap");
    }
    for (int y = 0; y < argb->h; y++) {
        const Uint8 *src = (const Uint8 *)argb->pixels + (size_t)y * argb->pitch;
        Uint8 *dst = (Uint8 *)bits + (size_t)y * argb->w * 4;
        for (int x = 0; x < argb->w; x++) {
            const Uint32 px = ((const Uint32 *)src)[x];
            const Uint8 a = (Uint8)(px >> 24);
            if (a == 0) {
                dst[x * 4 + 0] = 0;
                dst[x * 4 + 1] = 0;
                dst[x * 4 + 2] = 0;
                dst[x * 4 + 3] = 0;
            } else {
                /* premultiply; Windows uses straight alpha but tolerates both */
                dst[x * 4 + 0] = (Uint8)((((px >> 0) & 0xFF) * a) / 255);
                dst[x * 4 + 1] = (Uint8)((((px >> 8) & 0xFF) * a) / 255);
                dst[x * 4 + 2] = (Uint8)((((px >> 16) & 0xFF) * a) / 255);
                dst[x * 4 + 3] = a;
            }
        }
    }
    SDL_DestroySurface(argb);
    ICONINFO ii;
    SDL_zero(ii);
    ii.fIcon = TRUE;
    ii.hbmColor = color;
    ii.hbmMask = mask;
    HICON handle = CreateIconIndirect(&ii);
    DeleteObject(color);
    DeleteObject(mask);
    if (!handle) {
        return SDL_SetError("CreateIconIndirect() failed");
    }
    HICON old_small = (HICON)SendMessageW(data->hwnd, WM_SETICON, ICON_SMALL, (LPARAM)handle);
    HICON old_big = (HICON)SendMessageW(data->hwnd, WM_SETICON, ICON_BIG, (LPARAM)handle);
    /* Both slots held the same handle (the previous call set both), so only
     * destroy it once; Icons are refcounted by user32, but double-destroying
     * the same HICON is still a bug. */
    if (old_small && old_small == old_big) {
        DestroyIcon(old_small);
    } else {
        if (old_small) DestroyIcon(old_small);
        if (old_big) DestroyIcon(old_big);
    }
    /* Replacing an icon must release the one this window owned. */
    if (data->icon && data->icon != handle && data->icon != old_small && data->icon != old_big) {
        DestroyIcon(data->icon);
    }
    data->icon = handle;
    return true;
}

 SDL_SystemTheme win32_GetSystemTheme(SDLop_VideoDevice *device)
{
    (void)device;
    HKEY key;
    DWORD value = 1, size = sizeof(value);
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                      0, KEY_READ, &key) == ERROR_SUCCESS) {
        const LONG rc = RegQueryValueExW(key, L"AppsUseLightTheme", NULL, NULL, (LPBYTE)&value, &size);
        RegCloseKey(key);
        if (rc == ERROR_SUCCESS) {
            return value ? SDL_SYSTEM_THEME_LIGHT : SDL_SYSTEM_THEME_DARK;
        }
    }
    return SDL_SYSTEM_THEME_UNKNOWN;
}


#endif /* _WIN32 */

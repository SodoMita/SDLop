/* SDLop - KMSDRM event pumping (epoll wake fd over the VT pipe and
   the DRM fd, page-flip completion dispatch), split from
   sdlop_kmsdrm.c (SDL3 layout: SDL_kmsdrmevents.c).
   Zlib license, see LICENSE. */

#include "sdlop_kmsdrm.h"

#include <poll.h>

/* ------------------------------------------------------------------ */
/* Events                                                              */
/* ------------------------------------------------------------------ */

/* Expose both wait sources through one pollable fd. SDL's event loop only
 * takes a single video fd, and previously saw the VT pipe but not the DRM fd,
 * so a pageflip completion could not wake SDL_WaitEventTimeout() until the
 * next 10 ms polling tick. epoll is level-triggered: once PumpEvents drains
 * the pipe and drmHandleEvent(), the epoll fd stops being readable. */
void kmsdrm_event_wake_init(KMSDRM_DeviceData *vid)
{
    vid->event_fd = -1;
#ifdef __linux__
    int ep = epoll_create1(EPOLL_CLOEXEC);
    if (ep < 0) {
        return;
    }
    struct epoll_event event;
    memset(&event, 0, sizeof(event));
    event.events = EPOLLIN;
    int added = 0;
    if (kmsdrm_vt_pipe[0] >= 0 &&
        epoll_ctl(ep, EPOLL_CTL_ADD, kmsdrm_vt_pipe[0], &event) == 0) {
        added++;
    }
    if (vid->drm_fd >= 0 &&
        epoll_ctl(ep, EPOLL_CTL_ADD, vid->drm_fd, &event) == 0) {
        added++;
    }
    if (!added) {
        close(ep);
        return;
    }
    vid->event_fd = ep;
#endif /* __linux__ */
}

void kmsdrm_event_wake_quit(KMSDRM_DeviceData *vid)
{
    if (vid->event_fd >= 0) {
        close(vid->event_fd);
        vid->event_fd = -1;
    }
}

void kmsdrm_PumpEvents(SDLop_VideoDevice *device, int timeout_ms)
{
    (void)device;
    (void)timeout_ms;
    KMSDRM_DeviceData *vid = &sdlop_kmsdrm;

    /* connector hotplug (netlink uevents); no-op when nothing changed.
     * Never reconfigure CRTCs while another VT owns the screen. */
    if (vid->vt_active) {
        KMSDRM_HotplugCheck(vid);
    }

    /* handle VT switch requests (self-pipe; release: drop master,
     * acquire: re-take) */
    kmsdrm_vt_check();

    /* A VT acquire that could not take DRM master immediately is retried
     * here; present paths stay gated until it succeeds. */
    if (vid->vt_acquire_pending && !vid->vt_active && kmsdrm_ensure_master(vid)) {
        kmsdrm_vt_finish_acquire(vid);
    }

    /* drain pending DRM events (page flip completions), non-blocking */
    if (vid->drm_fd >= 0) {
        struct pollfd pfd = { vid->drm_fd, POLLIN, 0 };
        int ret = poll(&pfd, 1, 0);
        if (ret > 0 && (pfd.revents & POLLIN)) {
            drmEventContext ev = { 0 };
            ev.version = DRM_EVENT_CONTEXT_VERSION;
            ev.page_flip_handler2 = KMSDRM_FlipHandler;
            SDLOP_DRM_drmHandleEvent(vid->drm_fd, &ev);
        }
    }
    kmsdrm_flip_reap(vid);

    SDLOP_KeyboardProcessRepeats();

    /* deliver any armed deferred notifications (one-shot, coalesced) */
    KMSDRM_FlushDeferred();

    /* move the hardware cursor to the logically tracked mouse position
     * (SDLop's evdev worker already tracks window-relative coordinates) */
    SDL_Window *focus = sdlop.mouse_focus;
    if (focus && focus->driverdata) {
        KMSDRM_WindowData *windata = (KMSDRM_WindowData *)focus->driverdata;
        float mx = sdlop.mouse_x, my = sdlop.mouse_y;
        if (!sdlop.relative_mode_window && windata->display &&
            (!windata->cursor_pos_valid ||
             windata->cursor_x != mx || windata->cursor_y != my)) {
            kmsdrm_move_cursor(windata->display, mx, my);
            windata->cursor_x = mx;
            windata->cursor_y = my;
            windata->cursor_pos_valid = true;
        }
    }
}

int kmsdrm_GetEventFD(SDLop_VideoDevice *device)
{
    (void)device;
    /* VT requests and DRM flip completions are both registered on this epoll
     * fd; input arrives via the evdev worker's wake fd. */
    return sdlop_kmsdrm.event_fd >= 0 ? sdlop_kmsdrm.event_fd : kmsdrm_vt_pipe[0];
}


/*
  SDLop - KMSDRM GL presentation (page-flip present, MakeCurrent,
  SwapBuffers), split from sdlop_kmsdrm_gl.c (SDL3 layout).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

/*
  SDLop - KMS/DRM OpenGL support via GBM + EGL.

  A port of SDL3's kmsdrmopengles.c merged with SDLop's wayland EGL style
  (dlopen-ed libEGL, attributes from sdlop_glattrs, config lookup helpers).
  Software apps that never call SDL_GL_CreateContext never touch this file -
  they use the zero-copy dumb-buffer path in sdlop_kmsdrm.c.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "sdlop_kmsdrm.h"

#include "../sdlop_egl_dyn.h"
#include "../sdlop_gl_offload.h"

#if SDLOP_HAVE_EGL

#include <errno.h>
#include <string.h>
#include <dlfcn.h>
#include <stdint.h>
#include <limits.h>
#include <stdbool.h>
#include <sys/ioctl.h>
#include <unistd.h>

#ifndef DRM_IOCTL_GEM_CLOSE
struct sdlop_drm_gem_close {
    uint32_t handle;
    uint32_t pad;
};
#define SDLOP_DRM_IOCTL_GEM_CLOSE _IOW('d', 0x09, struct sdlop_drm_gem_close)
#endif

#ifndef EGL_OPENGL_ES3_BIT
#define EGL_OPENGL_ES3_BIT 0x0040
#endif
#ifndef EGL_CONTEXT_MAJOR_VERSION_KHR
#define EGL_CONTEXT_MAJOR_VERSION_KHR 0x3098
#endif
#ifndef EGL_CONTEXT_MINOR_VERSION_KHR
#define EGL_CONTEXT_MINOR_VERSION_KHR 0x30FB
#endif
#ifndef EGL_CONTEXT_OPENGL_PROFILE_MASK_KHR
#define EGL_CONTEXT_OPENGL_PROFILE_MASK_KHR 0x30FD
#endif
#ifndef EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT_KHR
#define EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT_KHR 0x00000001
#endif
#ifndef EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT_KHR
#define EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT_KHR 0x00000002
#endif
#ifndef EGL_CONTEXT_OPENGL_DEBUG_BIT_KHR
#define EGL_CONTEXT_OPENGL_DEBUG_BIT_KHR 0x00000001
#endif
#ifndef EGL_CONTEXT_OPENGL_FORWARD_COMPATIBLE_BIT_KHR
#define EGL_CONTEXT_OPENGL_FORWARD_COMPATIBLE_BIT_KHR 0x00000002
#endif


static EGLDisplay egl_display = EGL_NO_DISPLAY;
static bool egl_initialized;

static bool kmsdrm_present_fb(KMSDRM_DeviceData *dev, KMSDRM_WindowData *windata,
                              uint32_t fb_id, bool need_modeset)
{
    if (!dev->vt_active) {
        return true; /* another VT owns the screen; drop the frame */
    }
    KMSDRM_DisplayData *dd = windata->display;
    uint32_t flip_flags = DRM_MODE_PAGE_FLIP_EVENT;
    bool present_ok = true;
    int ret = 0;
    const bool use_atomic = dd->atomic.available;

    /* GL previously never recovered DRM master after a Vulkan handover or a
     * failed VT acquire; only the software path retried. */
    if (windata->lost_master) {
        if (!kmsdrm_ensure_master(dev)) {
            windata->lost_master = true;
            return SDL_SetError("KMSDRM: GL present: no DRM master on %s", dev->devpath);
        }
        windata->lost_master = false;
        windata->crtc_programmed = false;
    }

    if (need_modeset) {
        /* first swap: the CRTC must be told what to scan out */
        if (use_atomic) {
            if (!KMSDRM_AtomicModeset(dev, dd, fb_id)) {
                int merr = errno;
                SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO,
                            "KMSDRM: atomic modeset failed (%s); using legacy modeset for GL present",
                            strerror(merr));
                if (merr == EINVAL || merr == ENOSYS) {
                    dd->atomic.available = false; /* stop trying atomic every frame */
                }
                ret = -1;
            }
        } else {
            ret = -1; /* go straight to the legacy path below */
        }
        if (ret == 0) {
            windata->crtc_programmed = true;
        } else {
            ret = SDLOP_DRM_drmModeSetCrtc(dev->drm_fd, dd->crtc->crtc_id, fb_id, 0, 0,
                                           &dd->connector->connector_id, 1, &dd->mode);
            if (ret) {
                return SDL_SetError("Could not set videomode on CRTC");
            }
            windata->crtc_programmed = true;
        }
    } else if (use_atomic) {
        /* swap_interval 0 async flips are a legacy-path refinement; the
         * atomic flip below is vsync'd (NONBLOCK without ASYNC), which is
         * the conservative behavior for the GL path here */
        (void)flip_flags;
        ret = KMSDRM_QueueFlip(dev, windata, fb_id, true, 0);
        if (ret == 0) {
            /* immediate wait (SDL_HINT_VIDEO_DOUBLE_BUFFER) */
            if (kmsdrm_double_buffer() && !KMSDRM_WaitPageflip(dev, windata, 1500)) {
                present_ok = false;
            }
        } else {
            int err = errno;
            if (err == EBUSY && KMSDRM_WaitPageflip(dev, windata, 1500)) {
                ret = KMSDRM_QueueFlip(dev, windata, fb_id, true, 0);
                err = errno;
            }
            if (ret != 0) {
                if (gl_is_permission_error(err)) {
                    windata->lost_master = true;
                    present_ok = false;
                    SDL_LogError(SDL_LOG_CATEGORY_VIDEO, "KMSDRM: atomic flip lost DRM master");
                } else {
                    SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO,
                                "KMSDRM: atomic flip failed (%s); using modeset for GL present",
                                strerror(err));
                    /* Do NOT latch atomic.available=false on EINVAL: after a
                     * VT switch/hotplug it is transient and the modeset below
                     * restores the CRTC state. */
                    if (windata->flip) {
                        present_ok = false; /* a kernel flip is still pending */
                    } else {
                        ret = SDLOP_DRM_drmModeSetCrtc(dev->drm_fd, dd->crtc->crtc_id, fb_id,
                                                       0, 0, &dd->connector->connector_id, 1, &dd->mode);
                        if (ret == 0) {
                            windata->crtc_programmed = true;
                        } else {
                            SDL_LogError(SDL_LOG_CATEGORY_VIDEO,
                                         "KMSDRM: atomic flip failed and modeset fallback failed: %s",
                                         strerror(errno));
                            present_ok = false;
                        }
                    }
                }
            }
        }
    } else {
        if (swap_interval == 0 && dev->async_pageflip_support) {
            flip_flags |= DRM_MODE_PAGE_FLIP_ASYNC;
        }
        ret = KMSDRM_QueueFlip(dev, windata, fb_id, false, flip_flags);
        if (ret == 0) {
            /* immediate wait (SDL_HINT_VIDEO_DOUBLE_BUFFER) */
            if (kmsdrm_double_buffer() && !KMSDRM_WaitPageflip(dev, windata, 1500)) {
                present_ok = false;
            }
        } else {
            int err = errno;
            if (err == EINVAL && (flip_flags & DRM_MODE_PAGE_FLIP_ASYNC)) {
                /* some drivers claim async flips but can't (or fail
                 * intermittently): retry synchronously without the async
                 * flag (SDL3 commit 69dd29e) */
                flip_flags &= ~DRM_MODE_PAGE_FLIP_ASYNC;
                ret = KMSDRM_QueueFlip(dev, windata, fb_id, false, flip_flags);
                err = errno;
                if (ret == 0 && kmsdrm_double_buffer() &&
                    !KMSDRM_WaitPageflip(dev, windata, 1500)) {
                    present_ok = false;
                }
            }
            if (ret != 0 && err == EBUSY && KMSDRM_WaitPageflip(dev, windata, 1500)) {
                ret = KMSDRM_QueueFlip(dev, windata, fb_id, false, flip_flags);
                err = errno;
                if (ret == 0 && kmsdrm_double_buffer() &&
                    !KMSDRM_WaitPageflip(dev, windata, 1500)) {
                    present_ok = false;
                }
            }
            if (ret != 0) {
                if (gl_is_permission_error(err)) {
                    windata->lost_master = true;
                    present_ok = false;
                    SDL_LogError(SDL_LOG_CATEGORY_VIDEO, "KMSDRM: pageflip lost DRM master");
                } else if (err == EINVAL || err == ENOSYS || err == EBUSY) {
                    /* this driver cannot page flip right now (e.g. virtio-gpu
                     * 2D: the flip ioctl always returns EBUSY, even with a
                     * flip event requested), so present with a modeset like
                     * the software path does instead of leaving the CRTC on a
                     * stale framebuffer */
                    if (err == EINVAL || err == ENOSYS) {
                        dev->no_flip = true;
                        SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO,
                                    "KMSDRM: pageflip unsupported (%s); using modeset for GL present",
                                    strerror(err));
                    }
                    if (windata->flip) {
                        present_ok = false;
                    } else {
                        ret = SDLOP_DRM_drmModeSetCrtc(dev->drm_fd, dd->crtc->crtc_id, fb_id,
                                                       0, 0, &dd->connector->connector_id, 1, &dd->mode);
                        if (ret == 0) {
                            windata->crtc_programmed = true;
                        } else {
                            SDL_LogError(SDL_LOG_CATEGORY_VIDEO,
                                         "KMSDRM: pageflip failed and modeset fallback failed: %s",
                                         strerror(errno));
                            present_ok = false;
                        }
                    }
                } else {
                    SDL_LogError(SDL_LOG_CATEGORY_VIDEO, "KMSDRM: pageflip failed: %s", strerror(err));
                    present_ok = false;
                }
            }
        }
    }

    if (!present_ok) {
        return SDL_SetError("KMSDRM: unable to present the frame to the scanout");
    }
    return true;
}

static bool kmsdrm_offload_ensure_surface(KMSDRM_DeviceData *dev, SDL_Window *window,
                                        KMSDRM_WindowData *windata, KMSDRM_DisplayData *dd,
                                        SDLOP_GLOffloadContext *octx)
{
    int w = (int)dd->mode.hdisplay;
    int h = (int)dd->mode.vdisplay;

    if (windata->gl_offload_surface && !windata->egl_surface_dirty) {
        if (!windata->gl_offload_prime && !KMSDRM_EnsureSwScanout(window)) {
            return false;
        }
        return true;
    }

    if (windata->gl_offload_prime || (!windata->gl_offload_surface && kmsdrm_can_try_prime(dev))) {
        if (windata->gl_offload_surface) {
            kmsdrm_release_prime_bos(windata);
            if (!SDLOP_GLOffload_ResizeSurface(octx,
                                               (SDLOP_GLOffloadSurface **)&windata->gl_offload_surface,
                                               w, h)) {
                SDLOP_GLOffload_DestroySurface((SDLOP_GLOffloadSurface *)windata->gl_offload_surface);
                windata->gl_offload_surface = NULL;
            }
        } else if (kmsdrm_can_try_prime(dev)) {
            windata->gl_offload_surface = SDLOP_GLOffload_CreatePrimeSurface(octx, w, h);
        }
        if (windata->gl_offload_surface &&
            SDLOP_GLOffload_IsPrimeSurface((SDLOP_GLOffloadSurface *)windata->gl_offload_surface)) {
            windata->gl_offload_prime = true;
            windata->egl_surface_dirty = false;
            return true;
        }
        windata->gl_offload_prime = false;
    }

    if (!KMSDRM_EnsureSwScanout(window)) {
        return false;
    }
    if (!windata->gl_offload_surface) {
        windata->gl_offload_surface = SDLOP_GLOffload_CreateSurface(octx, w, h);
        if (!windata->gl_offload_surface) {
            return false;
        }
    } else if (windata->egl_surface_dirty) {
        if (!SDLOP_GLOffload_ResizeSurface(
                octx,
                (SDLOP_GLOffloadSurface **)&windata->gl_offload_surface,
                w, h)) {
            return false;
        }
    }
    windata->egl_surface_dirty = false;
    return true;
}

bool KMSDRM_GL_MakeCurrent(SDLop_VideoDevice *device, SDL_Window *window, void *context)
{
    (void)device;
    if (!context) {
        if (kmsdrm_use_offload) {
            SDLOP_GLOffload_MakeCurrent(NULL, NULL);
        }
        if (egl_initialized) {
            SDLOP_EGL_eglMakeCurrent(egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        }
        return true;
    }
    KMSDRMGLContext *glctx = (KMSDRMGLContext *)context;
    if (glctx->is_offload) {
        SDLOP_GLOffloadSurface *osurf = NULL;
        if (window) {
            KMSDRM_DeviceData *dev = vid();
            KMSDRM_WindowData *windata = (KMSDRM_WindowData *)window->driverdata;
            KMSDRM_DisplayData *dd = windata ? windata->display : NULL;
            if (!windata || !dd) {
                return SDL_SetError("Invalid window");
            }
            windata->gl_active = true;
            windata->gl_offload_active = true;
            windata->gl_offload_ctx = glctx->offload_ctx;
            if (!kmsdrm_offload_ensure_surface(dev, window, windata, dd, glctx->offload_ctx)) {
                return false;
            }
            osurf = (SDLOP_GLOffloadSurface *)windata->gl_offload_surface;
        }
        return SDLOP_GLOffload_MakeCurrent(glctx->offload_ctx, osurf);
    }

    if (!egl_initialized && !ensure_egl_display()) {
        return false;
    }
    if (!SDLOP_EGL_eglBindAPI(glctx->api)) {
        return SDL_SetError("eglBindAPI failed: 0x%x", SDLOP_EGL_eglGetError());
    }

    EGLSurface surface = EGL_NO_SURFACE;
    if (window) {
        KMSDRM_WindowData *windata = (KMSDRM_WindowData *)window->driverdata;
        KMSDRM_DeviceData *dev = vid();
        if (!windata || !windata->display || !windata->display->connected) {
            return SDL_SetError("KMSDRM: window has no live display");
        }
        if (windata->egl_surface_dirty || !windata->gs ||
            windata->egl_surface == EGL_NO_SURFACE) {
            /* Destroying a GBM surface releases its BOs; never do that while
             * the kernel may still flip to one of them (VT switch/hotplug). */
            if (!KMSDRM_WaitPageflip(dev, windata, 1500)) {
                return SDL_SetError("KMSDRM: wait for previous pageflip failed");
            }
            KMSDRM_DestroyGLSurfaces(windata);
            windata->gl_active = true;
            if (!kmsdrm_gl_create_surfaces(device, window)) {
                return false;
            }
        }
        surface = windata->egl_surface;
    }

    if (!SDLOP_EGL_eglMakeCurrent(egl_display, surface, surface, glctx->ctx)) {
        return SDL_SetError("eglMakeCurrent failed: 0x%x", SDLOP_EGL_eglGetError());
    }
    SDLOP_EGL_eglSwapInterval(egl_display, swap_interval);
    return true;
}

bool KMSDRM_GL_SwapBuffers(SDLop_VideoDevice *device, SDL_Window *window)
{
    KMSDRM_DeviceData *dev = vid();
    KMSDRM_WindowData *windata = (KMSDRM_WindowData *)window->driverdata;
    KMSDRM_DisplayData *dd = windata ? windata->display : NULL;
    if (!windata || !dd) {
        return SDL_SetError("Invalid window");
    }
    if (!dd->connected) {
        return SDL_SetError("KMSDRM: display disconnected (window has no live output)");
    }
    /* While switched away, do not swap EGL buffers or lock/release GBM BOs:
     * the kernel/fbcon owns the CRTC and a pending flip may still reference
     * our front buffer. The VT acquire arms an EXPOSED event for a redraw. */
    if (!dev->vt_active) {
        return true;
    }

    if (windata->gl_offload_active) {
        KMSDRMGLContext *cur = (KMSDRMGLContext *)SDLOP_GL_CurrentContext();
        SDLOP_GLOffloadContext *octx = (cur && cur->is_offload)
            ? cur->offload_ctx
            : (SDLOP_GLOffloadContext *)windata->gl_offload_ctx;
        if (!octx) {
            return SDL_SetError("No offload GL context bound for swap");
        }
        if (windata->gl_offload_prime) {
            if (windata->egl_surface_dirty || !windata->gl_offload_surface) {
                if (!kmsdrm_offload_ensure_surface(dev, window, windata, dd, octx)) {
                    return false;
                }
                if (cur && cur->is_offload &&
                    !SDLOP_GLOffload_MakeCurrent(octx, (SDLOP_GLOffloadSurface *)windata->gl_offload_surface)) {
                    return false;
                }
            }
            if (windata->gl_offload_prime) {
                if (!KMSDRM_WaitPageflip(dev, windata, 1500)) {
                    return SDL_SetError("Wait for previous pageflip failed");
                }
                if (windata->prime_bo) {
                    SDLOP_GLOffload_ReleasePrimeBO((SDLOP_GLOffloadSurface *)windata->gl_offload_surface,
                                                   windata->prime_bo);
                    windata->prime_bo = NULL;
                }
                windata->prime_bo = windata->prime_next_bo;
                windata->prime_next_bo = SDLOP_GLOffload_SwapAndLockPrimeBO(
                    octx, (SDLOP_GLOffloadSurface *)windata->gl_offload_surface);

                KMSDRM_PrimeFBInfo *pfb = windata->prime_next_bo
                    ? kmsdrm_prime_fb_from_bo(dev->drm_fd, windata->prime_next_bo)
                    : NULL;
                bool prime_ok = pfb != NULL &&
                    kmsdrm_present_fb(dev, windata, pfb->fb_id,
                                      !windata->prime_bo || !windata->crtc_programmed);
                if (prime_ok) {
                    return true;
                }

                /* PRIME import or scanout was rejected by the display controller:
                 * permanently fall back to headless GPU readback -> dumb buffers. */
                SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO,
                            "KMSDRM: PRIME BO scanout unavailable (%s); falling back to dumb-buffer readback",
                            SDL_GetError());
                kmsdrm_prime_disabled = true;
                windata->gl_offload_prime = false;

                bool salvaged = false;
                if (KMSDRM_EnsureSwScanout(window) && windata->gl_offload_surface) {
                    salvaged = SDLOP_GLOffload_ReadToXRGB8888(
                        octx,
                        (SDLOP_GLOffloadSurface *)windata->gl_offload_surface,
                        windata->sw_map[windata->sw_draw],
                        (int)windata->sw_pitch,
                        (int)dd->mode.hdisplay,
                        (int)dd->mode.vdisplay);
                }

                kmsdrm_release_prime_bos(windata);
                if (windata->gl_offload_surface) {
                    SDLOP_GLOffload_DestroySurface((SDLOP_GLOffloadSurface *)windata->gl_offload_surface);
                    windata->gl_offload_surface = NULL;
                }
                if (!KMSDRM_EnsureSwScanout(window)) {
                    return false;
                }
                windata->gl_offload_surface = SDLOP_GLOffload_CreateSurface(
                    octx, (int)dd->mode.hdisplay, (int)dd->mode.vdisplay);
                if (!windata->gl_offload_surface) {
                    return false;
                }
                if (cur && cur->is_offload) {
                    SDLOP_GLOffload_MakeCurrent(octx, (SDLOP_GLOffloadSurface *)windata->gl_offload_surface);
                }
                if (!salvaged) {
                    return false;
                }
                return KMSDRM_PresentSw(dev, window);
            }
        }

        if (!KMSDRM_EnsureSwScanout(window)) {
            return false;
        }
        if (!windata->gl_offload_surface) {
            windata->gl_offload_surface = SDLOP_GLOffload_CreateSurface(
                octx, (int)dd->mode.hdisplay, (int)dd->mode.vdisplay);
            if (!windata->gl_offload_surface) {
                return false;
            }
            windata->egl_surface_dirty = false;
        }
        if (!KMSDRM_WaitPageflip(dev, windata, 1500)) {
            return SDL_SetError("Wait for previous pageflip failed");
        }
        if (!SDLOP_GLOffload_ReadToXRGB8888(octx,
                                            (SDLOP_GLOffloadSurface *)windata->gl_offload_surface,
                                            windata->sw_map[windata->sw_draw],
                                            (int)windata->sw_pitch,
                                            (int)dd->mode.hdisplay,
                                            (int)dd->mode.vdisplay)) {
            return false;
        }
        if (!KMSDRM_PresentSw(dev, window)) {
            return false;
        }
        if (windata->egl_surface_dirty) {
            if (!SDLOP_GLOffload_ResizeSurface(
                    octx,
                    (SDLOP_GLOffloadSurface **)&windata->gl_offload_surface,
                    (int)dd->mode.hdisplay, (int)dd->mode.vdisplay)) {
                return false;
            }
            windata->egl_surface_dirty = false;
        }
        return true;
    }

    /* Wait for a previously issued flip before destroying or reusing any
     * GBM buffer it may still be scanning out. */
    if (!KMSDRM_WaitPageflip(dev, windata, 1500)) {
        return SDL_SetError("Wait for previous pageflip failed");
    }

    /* switched away from this VT, or the mode changed: (re)create the
     * GBM/EGL scanout surfaces for the current mode */
    if (windata->egl_surface_dirty || !windata->gs || windata->egl_surface == EGL_NO_SURFACE) {
        KMSDRM_DestroyGLSurfaces(windata);
        windata->gl_active = true;
        if (!kmsdrm_gl_create_surfaces(device, window)) {
            return false;
        }
        /* rebind the current context to the fresh surface */
        SDL_GLContext cur = SDLOP_GL_CurrentContext();
        if (cur && !KMSDRM_GL_MakeCurrent(device, window, cur)) {
            return false;
        }
    }

    /* release the previous front buffer: it can now be reused as back buffer */
    if (windata->bo) {
        SDLOP_GBM_gbm_surface_release_buffer(windata->gs, windata->bo);
        windata->bo = NULL;
    }
    windata->bo = windata->next_bo;

    if (!SDLOP_EGL_eglSwapBuffers(egl_display, windata->egl_surface)) {
        return SDL_SetError("eglSwapBuffers failed: 0x%x", SDLOP_EGL_eglGetError());
    }

    windata->next_bo = SDLOP_GBM_gbm_surface_lock_front_buffer(windata->gs);
    if (!windata->next_bo) {
        return SDL_SetError("Could not lock front buffer on GBM surface");
    }

    KMSDRM_FBInfo *fb_info = KMSDRM_FBFromBO(dev->drm_fd, windata->next_bo);
    if (!fb_info) {
        return SDL_SetError("Could not get a framebuffer");
    }

    return kmsdrm_present_fb(dev, windata, fb_info->fb_id, !windata->bo || !windata->crtc_programmed);
}

void KMSDRM_GL_DeleteContext(SDLop_VideoDevice *device, void *context)
{
    (void)device;
    KMSDRMGLContext *glctx = (KMSDRMGLContext *)context;
    if (!glctx) {
        return;
    }
    if (glctx->is_offload) {
        SDLOP_GLOffload_DeleteContext(glctx->offload_ctx);
        free(glctx);
        return;
    }
    if (egl_initialized) {
        SDLOP_EGL_eglMakeCurrent(egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        SDLOP_EGL_eglDestroyContext(egl_display, glctx->ctx);
    }
    free(glctx);
}

SDL_FunctionPointer KMSDRM_GL_GetProcAddress(SDLop_VideoDevice *device, const char *proc)
{
    (void)device;
    if (kmsdrm_offload_decided && kmsdrm_use_offload) {
        return SDLOP_GLOffload_GetProcAddress(proc);
    }
    if (!egl_initialized && !ensure_egl_display()) {
        if (SDLOP_GLOffload_GetPolicy() != SDLOP_GL_OFFLOAD_NEVER) {
            SDLOP_GLOffload_SetPreferGBM(true);
            if (SDLOP_GLOffload_HasHardwareGPU()) {
                return SDLOP_GLOffload_GetProcAddress(proc);
            }
        }
        return NULL;
    }
    SDL_FunctionPointer fn = SDLOP_EGL_eglGetProcAddress(proc);
    if (fn) {
        return fn;
    }
    return (SDL_FunctionPointer)dlsym(RTLD_DEFAULT, proc);
}

bool KMSDRM_GL_SetSwapInterval(SDLop_VideoDevice *device, int interval)
{
    (void)device;
    if (interval < 0 || interval > 1) {
        return SDL_SetError("Only swap intervals 0 and 1 are supported");
    }
    swap_interval = interval;
    if (egl_initialized) {
        SDLOP_EGL_eglSwapInterval(egl_display, interval);
    }
    return true;
}

bool KMSDRM_GL_GetSwapInterval(SDLop_VideoDevice *device, int *interval)
{
    (void)device;
    *interval = swap_interval;
    return true;
}


#endif /* SDLOP_HAVE_EGL */

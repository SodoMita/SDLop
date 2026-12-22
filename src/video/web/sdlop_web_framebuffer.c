/*
  SDLop - web (WebAssembly) video driver: the software-framebuffer
  presenter (canvas 2d fallback blitted through an internal WebGL1
  context). Split from sdlop_web.c.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "internal/sdlop_internal.h"
#include "video/web/sdlop_web_host.h"
#include "video/web/sdlop_web_internal.h"

#if SDLOP_WEB

#include "webgl_glue.h"

#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* software framebuffer (WebGL texture blit)                           */
/* ------------------------------------------------------------------ */

bool SDLOP_WebCreateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface **surface)
{
    (void)device;
    int pw = 0, ph = 0;
    SDLOP_WebWindowPixelSize(window, &pw, &ph);
    SDL_Surface *s = SDL_CreateSurface(pw, ph, SDL_PIXELFORMAT_ARGB8888);
    if (!s) {
        return false;
    }
    window->surface = s;
    *surface = s;
    return true;
}

/* The presenter's attributes are pinned before the link, so the state it saves
 * and restores around a blit is always these two indices. */
#define SW_ATTRIB_POS 0
#define SW_ATTRIB_UV 1

/* Acquire the presenter's context (or reuse the app's existing one; a canvas
 * has exactly one WebGL context) and make it current. Nothing is drawn with it
 * yet: resources are created inside the app-state save/restore of the blit. */
static bool sw_ensure_gl(SDL_Window *window)
{
    WebWindowData *d = (WebWindowData *)window->driverdata;
    if (!d) {
        return SDL_SetError("No window data");
    }
    if (!d->sw_context) {
        if (d->gl_context) {
            /* A canvas cannot be both WebGL1 and WebGL2. Reuse the app's
             * context (and its object-name registry) for the software blitter
             * instead of trying to acquire a second context type. */
            d->sw_context = d->gl_context;
            d->sw_context_is_app = true;
        } else {
            d->sw_context = sdlop_host_gl_create(d->host, 1 /* WebGL1 is enough */, 0, 0, 0, 0);
            if (d->sw_context <= 0) {
                d->sw_context = 0;
                return SDL_SetError("WebGL context creation failed for software rendering");
            }
            d->sw_context_is_app = false;
        }
        d->sw_gl_ready = false;
    }
    if (!sdlop_host_gl_make_current(d->sw_context)) {
        return SDL_SetError("WebGL make-current failed");
    }
    return true;
}

/* First blit: compile the program and upload the quad and its texture. Runs
 * with the app's GL state saved, so the bindings it makes are not the app's. */
static bool sw_create_resources(WebWindowData *d)
{
    static const char *vs_es2 = "attribute vec2 p; attribute vec2 uv; varying vec2 vuv; void main() { vuv = uv; gl_Position = vec4(p, 0.0, 1.0); }";
    static const char *fs_es2 = "precision mediump float; varying vec2 vuv; uniform sampler2D t; void main() { vec4 c = texture2D(t, vuv); gl_FragColor = vec4(c.b, c.g, c.r, 1.0); }";
    static const char *vs_es3 = "#version 300 es\nin vec2 p; in vec2 uv; out vec2 vuv; void main() { vuv = uv; gl_Position = vec4(p, 0.0, 1.0); }";
    /* the window surface is ARGB8888, which little-endian memory stores as
     * B,G,R,A bytes: sample and swap back so red stays red */
    static const char *fs_es3 = "#version 300 es\nprecision mediump float; in vec2 vuv; out vec4 fragColor; uniform sampler2D t; void main() { vec4 c = texture(t, vuv); fragColor = vec4(c.b, c.g, c.r, 1.0); }";
    const bool webgl2 = d->gl_major >= 3;
    const char *vs = webgl2 ? vs_es3 : vs_es2;
    const char *fs = webgl2 ? fs_es3 : fs_es2;
    GLuint v = glCreateShader(GL_VERTEX_SHADER);
    glShaderSource(v, 1, &vs, NULL);
    glCompileShader(v);
    GLuint f = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(f, 1, &fs, NULL);
    glCompileShader(f);
    d->sw_prog = glCreateProgram();
    glAttachShader(d->sw_prog, v);
    glAttachShader(d->sw_prog, f);
    glBindAttribLocation(d->sw_prog, SW_ATTRIB_POS, "p");
    glBindAttribLocation(d->sw_prog, SW_ATTRIB_UV, "uv");
    glLinkProgram(d->sw_prog);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint linked = 0;
    glGetProgramiv(d->sw_prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        glDeleteProgram(d->sw_prog);
        d->sw_prog = 0;
        return SDL_SetError("web: the presenter's program failed to link");
    }
    /* the quad lives in a buffer object: glVertexAttribPointer takes an
     * offset into the bound GL_ARRAY_BUFFER, never a client-side array */
    static const float quad[16] = { -1, -1, 0, 1, 1, -1, 1, 1, -1, 1, 0, 0, 1, 1, 1, 0 };
    glGenBuffers(1, &d->sw_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, d->sw_vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)sizeof(quad), quad, GL_STATIC_DRAW);
    glGenTextures(1, &d->sw_tex);
    glBindTexture(GL_TEXTURE_2D, d->sw_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    d->sw_gl_ready = true;
    return true;
}

bool SDLOP_WebUpdateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, const SDL_Rect *rects, int numrects)
{
    (void)device;
    (void)rects;
    (void)numrects;
    SDL_Surface *s = window->surface;
    if (!s || !s->pixels) {
        return true;
    }
    WebWindowData *d = (WebWindowData *)window->driverdata;
    if (!d) {
        return SDL_SetError("No window data");
    }
    /* Which context was current before the presenter touched anything: an app
     * drawing on this window with SDL_WINDOW_OPENGL gets it back at the end. */
    const int previous_gl = sdlop_host_gl_get_current();
    if (!sw_ensure_gl(window)) {
        return false;
    }
    /* The canvas has exactly one WebGL context, and an app's GL context on this
     * window is a handle on that same one. Everything below - the program, the
     * viewport, the texture and buffer bindings, the unpack alignment, the
     * vertex attrib arrays, and the enable bits a full-screen quad must not
     * inherit (depth test, blending, scissor, culling, stencil) - is therefore
     * the app's state: the runtime saves it here and puts it back afterwards,
     * so a blit renders the surface and leaves the app's GL exactly as it was
     * (stock SDL: a window surface and a GL context share a window). */
    sdlop_host_present_begin(d->sw_context, SW_ATTRIB_POS, SW_ATTRIB_UV);

    bool ok = d->sw_gl_ready || sw_create_resources(d);
    if (ok) {
        /* ARGB8888 in memory is little-endian B,G,R,A; WebGL1 has no BGRA upload,
         * so the shader swaps the channels back while blitting */
        glBindTexture(GL_TEXTURE_2D, d->sw_tex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, s->w, s->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, s->pixels);
        /* the drawing buffer is the canvas' backing store, so the viewport is
         * the window's pixel size (== s->w at any pixel ratio) */
        glViewport(0, 0, s->w, s->h);
        glUseProgram(d->sw_prog);
        /* fullscreen quad from the VBO, v flipped (surface row 0 = top) */
        glBindBuffer(GL_ARRAY_BUFFER, d->sw_vbo);
        glVertexAttribPointer(SW_ATTRIB_POS, 2, GL_FLOAT, GL_FALSE, 16, (const void *)0);
        glEnableVertexAttribArray(SW_ATTRIB_POS);
        glVertexAttribPointer(SW_ATTRIB_UV, 2, GL_FLOAT, GL_FALSE, 16, (const void *)(2 * sizeof(float)));
        glEnableVertexAttribArray(SW_ATTRIB_UV);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }

    sdlop_host_present_end(d->sw_context, previous_gl);
    return ok;
}

void SDLOP_WebDestroyWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    WebWindowData *d = (WebWindowData *)window->driverdata;
    if (d && d->sw_gl_ready && d->sw_context) {
        const int previous_gl = sdlop_host_gl_get_current();
        if (sdlop_host_gl_make_current(d->sw_context)) {
            glDeleteTextures(1, &d->sw_tex);
            glDeleteBuffers(1, &d->sw_vbo);
            glDeleteProgram(d->sw_prog);
            d->sw_tex = d->sw_vbo = d->sw_prog = 0;
        }
        d->sw_gl_ready = false;
        if (previous_gl && previous_gl != d->sw_context) {
            sdlop_host_gl_make_current(previous_gl);
        }
    }
}


#endif /* SDLOP_WEB */

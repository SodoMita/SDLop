/* SDLop - D-Bus message writing (serialisation buffers). Split
   from SDL_dbus.c at its section banners. */
#include "internal/sdlop_dbus_internal.h"

#if !defined(SDLOP_WEB)

/* ------------------------------------------------------------------ */
/* writing                                                             */
/* ------------------------------------------------------------------ */


static void w_reserve(WBuf *w, size_t n)
{
    if (w->oom || n == 0 || w->len + n <= w->cap) {
        return;
    }
    size_t cap = w->cap ? w->cap : 128;
    while (cap < w->len + n) {
        cap *= 2;
    }
    Uint8 *nb = (Uint8 *)realloc(w->buf, cap);
    if (!nb) {
        w->oom = true;
        return;
    }
    w->buf = nb;
    w->cap = cap;
}

void w_pad(WBuf *w, size_t a)
{
    const size_t n = align_up(w->len, a) - w->len;
    w_reserve(w, n);
    if (!w->oom && n) {
        memset(w->buf + w->len, 0, n);
        w->len += n;
    }
}

void w_raw(WBuf *w, const void *p, size_t n)
{
    w_reserve(w, n);
    if (!w->oom && n) { /* empty body: p may be NULL */
        memcpy(w->buf + w->len, p, n);
        w->len += n;
    }
}

void w_u32(WBuf *w, Uint32 v)
{
    const Uint8 b[4] = { (Uint8)v, (Uint8)(v >> 8), (Uint8)(v >> 16), (Uint8)(v >> 24) };
    w_pad(w, 4);
    w_raw(w, b, 4);
}

void w_string(WBuf *w, const char *s, bool short_len)
{
    const size_t n = strlen(s);
    if (short_len) {
        const Uint8 l = (Uint8)(n > 255 ? 255 : n);
        w_raw(w, &l, 1);
        w_raw(w, s, l);
    } else {
        w_u32(w, (Uint32)n);
        w_raw(w, s, n);
    }
    w_raw(w, "", 1);
}

/* the body writer works on the message's body buffer */
static WBuf body_of(SDLop_DBusMsg *m)
{
    WBuf w = { m->body, m->body_len, m->body_cap, m->oom };
    return w;
}

static void body_back(SDLop_DBusMsg *m, const WBuf *w)
{
    m->body = w->buf;
    m->body_len = w->len;
    m->body_cap = w->cap;
    m->oom = w->oom;
}

void SDLOP_DBus_PutByte(SDLop_DBusMsg *m, Uint8 v)
{
    WBuf w = body_of(m);
    w_raw(&w, &v, 1);
    body_back(m, &w);
}

void SDLOP_DBus_PutBool(SDLop_DBusMsg *m, bool v)
{
    SDLOP_DBus_PutU32(m, v ? 1 : 0);
}

void SDLOP_DBus_PutU32(SDLop_DBusMsg *m, Uint32 v)
{
    WBuf w = body_of(m);
    w_u32(&w, v);
    body_back(m, &w);
}

void SDLOP_DBus_PutU64(SDLop_DBusMsg *m, Uint64 v)
{
    WBuf w = body_of(m);
    w_pad(&w, 8);
    w_u32(&w, (Uint32)v); /* little endian on output */
    w_u32(&w, (Uint32)(v >> 32));
    body_back(m, &w);
}

void SDLOP_DBus_PutDouble(SDLop_DBusMsg *m, double v)
{
    Uint64 bits;
    memcpy(&bits, &v, sizeof(bits));
    WBuf w = body_of(m);
    w_pad(&w, 8);
    w_u32(&w, (Uint32)bits);
    w_u32(&w, (Uint32)(bits >> 32));
    body_back(m, &w);
}

void SDLOP_DBus_PutString(SDLop_DBusMsg *m, const char *s)
{
    WBuf w = body_of(m);
    w_string(&w, s ? s : "", false);
    body_back(m, &w);
}

void SDLOP_DBus_PutSignature(SDLop_DBusMsg *m, const char *sig)
{
    WBuf w = body_of(m);
    w_string(&w, sig, true);
    body_back(m, &w);
}

SDLop_DBusArray SDLOP_DBus_OpenArray(SDLop_DBusMsg *m, char elem_type)
{
    SDLop_DBusArray a;
    WBuf w = body_of(m);
    w_u32(&w, 0);
    a.len_pos = w.len - 4;
    w_pad(&w, type_align(elem_type));
    a.start = w.len;
    body_back(m, &w);
    return a;
}

void SDLOP_DBus_CloseArray(SDLop_DBusMsg *m, const SDLop_DBusArray *a)
{
    if (m->oom) {
        return;
    }
    const Uint32 n = (Uint32)(m->body_len - a->start);
    const Uint8 b[4] = { (Uint8)n, (Uint8)(n >> 8), (Uint8)(n >> 16), (Uint8)(n >> 24) };
    memcpy(m->body + a->len_pos, b, 4);
}

void SDLOP_DBus_OpenStruct(SDLop_DBusMsg *m)
{
    WBuf w = body_of(m);
    w_pad(&w, 8);
    body_back(m, &w);
}

/* dict entry {sv}: key, then the variant's signature; write the value next */
void SDLOP_DBus_PutDictVariantKey(SDLop_DBusMsg *m, const char *key, const char *value_sig)
{
    SDLOP_DBus_OpenStruct(m);
    SDLOP_DBus_PutString(m, key);
    SDLOP_DBus_PutSignature(m, value_sig);
}

#endif /* !SDLOP_WEB */

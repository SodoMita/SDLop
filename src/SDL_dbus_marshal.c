/* SDLop - D-Bus wire marshalling (signatures, reading, writing), split from SDL_dbus.c (SDL3 layout). Zlib license, see LICENSE. */

#if defined(SDLOP_KOS) && !defined(SDLOP_WEB)
/* No session bus on KolibriOS: the D-Bus marshaller takes the web path. */
#define SDLOP_WEB 1
#endif
#include "internal/sdlop_dbus_internal.h"

#if !defined(SDLOP_WEB) && !defined(_WIN32)

/* ------------------------------------------------------------------ */
/* signatures                                                          */
/* ------------------------------------------------------------------ */

static size_t type_align(char t)
{
    switch (t) {
    case 'n':
    case 'q':
        return 2;
    case 'b':
    case 'i':
    case 'u':
    case 's':
    case 'o':
    case 'a':
    case 'h':
        return 4;
    case 'x':
    case 't':
    case 'd':
    case '(':
    case '{':
        return 8;
    default: /* y g v */
        return 1;
    }
}

/* past one complete type, NULL if malformed. Iterative: a peer-supplied
 * signature must not be able to exhaust the stack through nesting. */
static const char *sig_skip(const char *s, const char *end)
{
    struct {
        char close; /* 0 for an array (no closing delimiter) */
    } stack[64];
    size_t depth = 0, elements = 0;

    if (!s || s >= end) {
        return NULL;
    }
    for (;;) {
        char t;
        /* a struct/dict may end right here (including an empty one) */
        if (depth && stack[depth - 1].close && s < end && *s == stack[depth - 1].close) {
            s++;
            depth--;
            goto complete;
        }
        if (s >= end || elements++ >= DBUS_MAX_SIG_LEN || depth >= SDL_arraysize(stack)) {
            return NULL;
        }
        t = *s++;
        if (t && strchr("ybnqiuxtdsogvh", t)) {
            goto complete;
        }
        if (t == 'a') {
            stack[depth].close = 0;
        } else if (t == '(') {
            stack[depth].close = ')';
        } else if (t == '{') {
            stack[depth].close = '}';
        } else {
            return NULL;
        }
        depth++;
        continue;

    complete:
        /* one type is complete: close any finished array/container and
         * check whether the enclosing struct/dict ends or needs a next type */
        for (;;) {
            if (!depth) {
                return s;
            }
            if (stack[depth - 1].close) {
                if (s >= end) {
                    return NULL;
                }
                if (*s != stack[depth - 1].close) {
                    break; /* another type in the struct/dict */
                }
                s++;
            }
            depth--;
        }
    }
}

/* ------------------------------------------------------------------ */
/* reading                                                             */
/* ------------------------------------------------------------------ */

 size_t SDLOP_align_up(size_t v, size_t a)
{
    return (v + a - 1) & ~(a - 1);
}

static bool take(SDLop_DBusIter *it, size_t align, size_t n, const Uint8 **p)
{
    const size_t pos = SDLOP_align_up(it->pos, align);
    if (pos > it->end || n > it->end - pos) {
        return false;
    }
    *p = it->data + pos;
    it->pos = pos + n;
    return true;
}

 Uint32 SDLOP_rd32(const SDLop_DBusIter *it, const Uint8 *p)
{
    if (it->swap) {
        return ((Uint32)p[0] << 24) | ((Uint32)p[1] << 16) | ((Uint32)p[2] << 8) | p[3];
    }
    return (Uint32)p[0] | ((Uint32)p[1] << 8) | ((Uint32)p[2] << 16) | ((Uint32)p[3] << 24);
}

static Uint64 rd64(const SDLop_DBusIter *it, const Uint8 *p)
{
    const Uint64 a = SDLOP_rd32(it, p), b = SDLOP_rd32(it, p + 4);
    return it->swap ? (a << 32) | b : (b << 32) | a;
}

static const char *cur_sig(const SDLop_DBusIter *it)
{
    return it->array ? it->elem : it->sig;
}

int SDLOP_DBus_IterType(const SDLop_DBusIter *it)
{
    if (it->array) {
        return it->pos < it->end ? *it->elem : 0;
    }
    return it->sig && it->sig < it->sig_end ? *it->sig : 0;
}

static bool read_string(SDLop_DBusIter *it, bool short_len, const char **out)
{
    const Uint8 *p;
    Uint32 len;
    if (short_len) {
        if (!take(it, 1, 1, &p)) {
            return false;
        }
        len = *p;
    } else {
        if (!take(it, 4, 4, &p)) {
            return false;
        }
        len = SDLOP_rd32(it, p);
    }
    if (len >= DBUS_MAX_MESSAGE || !take(it, 1, (size_t)len + 1, &p) || p[len] != '\0' || memchr(p, '\0', len)) {
        return false;
    }
    *out = (const char *)p;
    return true;
}

 bool SDLOP_skip_value(SDLop_DBusIter *it);

 bool SDLOP_advance(SDLop_DBusIter *it)
{
    if (!it->array) {
        it->sig = sig_skip(it->sig, it->sig_end);
    }
    return it->array || it->sig != NULL;
}

 bool SDLOP_skip_value(SDLop_DBusIter *it)
{
    const char t = (char)SDLOP_DBus_IterType(it);
    const Uint8 *p;
    const char *s;
    switch (t) {
    case 'y':
        if (!take(it, 1, 1, &p)) {
            return false;
        }
        break;
    case 'n':
    case 'q':
        if (!take(it, 2, 2, &p)) {
            return false;
        }
        break;
    case 'b':
    case 'i':
    case 'u':
    case 'h':
        if (!take(it, 4, 4, &p)) {
            return false;
        }
        break;
    case 'x':
    case 't':
    case 'd':
        if (!take(it, 8, 8, &p)) {
            return false;
        }
        break;
    case 's':
    case 'o':
    case 'g':
        if (!read_string(it, t == 'g', &s)) {
            return false;
        }
        break;
    case 'v':
    case '(':
    case '{': {
        SDLop_DBusIter sub;
        if (!SDLOP_DBus_IterRecurse(it, &sub)) {
            return false;
        }
        while (SDLOP_DBus_IterType(&sub)) {
            if (!SDLOP_skip_value(&sub)) {
                return false;
            }
        }
        if (sub.sig != sub.sig_end) {
            return false;
        }
        it->pos = sub.pos;
        break;
    }
    case 'a': {
        SDLop_DBusIter sub;
        if (!SDLOP_DBus_IterRecurse(it, &sub)) {
            return false;
        }
        it->pos = sub.end;
        break;
    }
    default:
        return false;
    }
    return SDLOP_advance(it);
}

bool SDLOP_DBus_IterNext(SDLop_DBusIter *it)
{
    return SDLOP_skip_value(it) && SDLOP_DBus_IterType(it) != 0;
}

bool SDLOP_DBus_IterRecurse(const SDLop_DBusIter *it, SDLop_DBusIter *sub)
{
    const char *s = cur_sig(it);
    const char *s_end = it->array ? it->elem_end : it->sig_end;
    SDLop_DBusIter tmp = *it;
    const Uint8 *p;
    if (!SDLOP_DBus_IterType(it)) {
        return false;
    }
    memset(sub, 0, sizeof(*sub));
    sub->data = it->data;
    sub->swap = it->swap;
    switch (*s) {
    case 'a': {
        if (!take(&tmp, 4, 4, &p)) {
            return false;
        }
        const Uint32 n = SDLOP_rd32(it, p);
        const char *elem = s + 1;
        const char *elem_end = sig_skip(elem, s_end);
        if (!elem_end) {
            return false;
        }
        const size_t start = SDLOP_align_up(tmp.pos, type_align(*elem));
        if (n > DBUS_MAX_MESSAGE || start > tmp.end || n > tmp.end - start) {
            return false;
        }
        sub->pos = start;
        sub->end = start + n;
        sub->array = true;
        sub->elem = elem;
        sub->elem_end = elem_end;
        return true;
    }
    case 'v': {
        const char *vs;
        if (!read_string(&tmp, true, &vs)) {
            return false;
        }
        const char *ve = vs + strlen(vs);
        if (sig_skip(vs, ve) != ve) {
            return false; /* exactly one complete type */
        }
        sub->pos = tmp.pos;
        sub->end = it->end;
        sub->sig = vs;
        sub->sig_end = ve;
        return true;
    }
    case '(':
    case '{': {
        const char *e = sig_skip(s, s_end);
        if (!e) {
            return false;
        }
        sub->pos = SDLOP_align_up(it->pos, 8);
        if (sub->pos > it->end) {
            return false;
        }
        sub->end = it->end;
        sub->sig = s + 1;
        sub->sig_end = e - 1;
        return true;
    }
    default:
        return false;
    }
}

static bool get_fixed(const SDLop_DBusIter *it, char want, size_t size, const Uint8 **p)
{
    SDLop_DBusIter tmp = *it;
    return SDLOP_DBus_IterType(it) == want && take(&tmp, size, size, p);
}

bool SDLOP_DBus_IterGetByte(const SDLop_DBusIter *it, Uint8 *v)
{
    const Uint8 *p;
    if (!get_fixed(it, 'y', 1, &p)) {
        return false;
    }
    *v = *p;
    return true;
}

bool SDLOP_DBus_IterGetBool(const SDLop_DBusIter *it, bool *v)
{
    const Uint8 *p;
    if (!get_fixed(it, 'b', 4, &p)) {
        return false;
    }
    *v = SDLOP_rd32(it, p) != 0;
    return true;
}

bool SDLOP_DBus_IterGetU32(const SDLop_DBusIter *it, Uint32 *v)
{
    const Uint8 *p;
    const int t = SDLOP_DBus_IterType(it);
    if ((t != 'u' && t != 'i') || !get_fixed(it, (char)t, 4, &p)) {
        return false;
    }
    *v = SDLOP_rd32(it, p);
    return true;
}

bool SDLOP_DBus_IterGetI32(const SDLop_DBusIter *it, Sint32 *v)
{
    Uint32 u;
    if (!SDLOP_DBus_IterGetU32(it, &u)) {
        return false;
    }
    *v = (Sint32)u;
    return true;
}

bool SDLOP_DBus_IterGetU64(const SDLop_DBusIter *it, Uint64 *v)
{
    const Uint8 *p;
    const int t = SDLOP_DBus_IterType(it);
    if ((t != 't' && t != 'x') || !get_fixed(it, (char)t, 8, &p)) {
        return false;
    }
    *v = rd64(it, p);
    return true;
}

bool SDLOP_DBus_IterGetDouble(const SDLop_DBusIter *it, double *v)
{
    const Uint8 *p;
    if (!get_fixed(it, 'd', 8, &p)) {
        return false;
    }
    const Uint64 bits = rd64(it, p);
    memcpy(v, &bits, sizeof(*v));
    return true;
}

bool SDLOP_DBus_IterGetString(const SDLop_DBusIter *it, const char **v)
{
    const int t = SDLOP_DBus_IterType(it);
    SDLop_DBusIter tmp = *it;
    return (t == 's' || t == 'o' || t == 'g') && read_string(&tmp, t == 'g', v);
}

bool SDLOP_DBus_IterInit(const SDLop_DBusMsg *msg, SDLop_DBusIter *it)
{
    memset(it, 0, sizeof(*it));
    if (!msg || (msg->sig && strlen(msg->sig) > DBUS_MAX_SIG_LEN)) {
        return false; /* reject over-long signatures before walking them */
    }
    it->data = msg->body;
    it->end = msg->body_len;
    it->swap = msg->swap;
    it->sig = msg->sig ? msg->sig : "";
    it->sig_end = it->sig + strlen(it->sig);
    return true;
}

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

 void SDLOP_w_pad(WBuf *w, size_t a)
{
    const size_t n = SDLOP_align_up(w->len, a) - w->len;
    w_reserve(w, n);
    if (!w->oom && n) {
        memset(w->buf + w->len, 0, n);
        w->len += n;
    }
}

 void SDLOP_w_raw(WBuf *w, const void *p, size_t n)
{
    w_reserve(w, n);
    if (!w->oom && n) { /* empty body: p may be NULL */
        memcpy(w->buf + w->len, p, n);
        w->len += n;
    }
}

 void SDLOP_w_u32(WBuf *w, Uint32 v)
{
    const Uint8 b[4] = { (Uint8)v, (Uint8)(v >> 8), (Uint8)(v >> 16), (Uint8)(v >> 24) };
    SDLOP_w_pad(w, 4);
    SDLOP_w_raw(w, b, 4);
}

 void SDLOP_w_string(WBuf *w, const char *s, bool short_len)
{
    const size_t n = strlen(s);
    if (short_len) {
        const Uint8 l = (Uint8)(n > 255 ? 255 : n);
        SDLOP_w_raw(w, &l, 1);
        SDLOP_w_raw(w, s, l);
    } else {
        SDLOP_w_u32(w, (Uint32)n);
        SDLOP_w_raw(w, s, n);
    }
    SDLOP_w_raw(w, "", 1);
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
    SDLOP_w_raw(&w, &v, 1);
    body_back(m, &w);
}

void SDLOP_DBus_PutBool(SDLop_DBusMsg *m, bool v)
{
    SDLOP_DBus_PutU32(m, v ? 1 : 0);
}

void SDLOP_DBus_PutU32(SDLop_DBusMsg *m, Uint32 v)
{
    WBuf w = body_of(m);
    SDLOP_w_u32(&w, v);
    body_back(m, &w);
}

void SDLOP_DBus_PutU64(SDLop_DBusMsg *m, Uint64 v)
{
    WBuf w = body_of(m);
    SDLOP_w_pad(&w, 8);
    SDLOP_w_u32(&w, (Uint32)v); /* little endian on output */
    SDLOP_w_u32(&w, (Uint32)(v >> 32));
    body_back(m, &w);
}

void SDLOP_DBus_PutDouble(SDLop_DBusMsg *m, double v)
{
    Uint64 bits;
    memcpy(&bits, &v, sizeof(bits));
    WBuf w = body_of(m);
    SDLOP_w_pad(&w, 8);
    SDLOP_w_u32(&w, (Uint32)bits);
    SDLOP_w_u32(&w, (Uint32)(bits >> 32));
    body_back(m, &w);
}

void SDLOP_DBus_PutString(SDLop_DBusMsg *m, const char *s)
{
    WBuf w = body_of(m);
    SDLOP_w_string(&w, s ? s : "", false);
    body_back(m, &w);
}

void SDLOP_DBus_PutSignature(SDLop_DBusMsg *m, const char *sig)
{
    WBuf w = body_of(m);
    SDLOP_w_string(&w, sig, true);
    body_back(m, &w);
}

SDLop_DBusArray SDLOP_DBus_OpenArray(SDLop_DBusMsg *m, char elem_type)
{
    SDLop_DBusArray a;
    WBuf w = body_of(m);
    SDLOP_w_u32(&w, 0);
    a.len_pos = w.len - 4;
    SDLOP_w_pad(&w, type_align(elem_type));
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
    SDLOP_w_pad(&w, 8);
    body_back(m, &w);
}

/* dict entry {sv}: key, then the variant's signature; write the value next */
void SDLOP_DBus_PutDictVariantKey(SDLop_DBusMsg *m, const char *key, const char *value_sig)
{
    SDLOP_DBus_OpenStruct(m);
    SDLOP_DBus_PutString(m, key);
    SDLOP_DBus_PutSignature(m, value_sig);
}

#endif /* !SDLOP_WEB && !_WIN32 */

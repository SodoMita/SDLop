/* SDLop - D-Bus client internals shared by SDL_dbus.c and SDL_dbus_marshal.c. Zlib license, see LICENSE. */

#ifndef sdlop_dbus_internal_h_
#define sdlop_dbus_internal_h_

#include "internal/sdlop_internal.h"

#if !defined(SDLOP_WEB) && !defined(_WIN32)

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define DBUS_MAX_MESSAGE (64u * 1024u * 1024u)
#define DBUS_MAX_SIG_LEN 255u /* D-Bus spec: a signature is at most 255 bytes */

struct SDLop_DBusMsg
{
    Uint8 type;
    Uint8 flags;
    Uint32 serial;
    Uint32 reply_serial;
    char *path, *iface, *member, *error_name, *dest, *sender, *sig;
    Uint8 *body;
    size_t body_len, body_cap;
    bool swap; /* body is big endian */
    bool oom;
};

/* Write buffer (shared: SDL_dbus.c serializes headers with it). */
typedef struct
{
    Uint8 *buf;
    size_t len, cap;
    bool oom;
} WBuf;

/* Shared between the split TUs. */
size_t SDLOP_align_up(size_t v, size_t a);
Uint32 SDLOP_rd32(const SDLop_DBusIter *it, const Uint8 *p);
bool SDLOP_skip_value(SDLop_DBusIter *it);
void SDLOP_w_pad(WBuf *w, size_t a);
void SDLOP_w_raw(WBuf *w, const void *p, size_t n);
void SDLOP_w_u32(WBuf *w, Uint32 v);
void SDLOP_w_string(WBuf *w, const char *s, bool short_len);

#endif

/* Shared between the split driver TUs. */
bool SDLOP_advance(SDLop_DBusIter *it);

#endif /* sdlop_dbus_internal_h_ */

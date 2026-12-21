/* SDLop - shared GL state across SDL_gl.c / SDL_gl_offload_api.c */
#ifndef sdlop_gl_internal_h_
#define sdlop_gl_internal_h_

#include "internal/sdlop_internal.h"

extern SDLOP_GLAttributes sdlop_glattrs;
void init_glattrs(void);
bool query_realised_attribute(SDL_GLAttr attr, int *value);

extern SDL_GLContext current_context;
extern SDL_Window *current_window;

#endif /* sdlop_gl_internal_h_ */

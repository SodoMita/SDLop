/*
  SDLop test: the default (threadless) web build still refuses SDL_CreateThread
  with the documented error, and does it through both entry points.

  The threaded variant is a different library with different artifacts; this
  is the threadless contract that must not move. Verified as a requirement of
  Phase 0 - the exact message is what run_node_test prints.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include <SDL3/SDL.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

static int SDLCALL no_thread(void *data)
{
    (void)data;
    return 0;
}

int main(void)
{
    SDL_ClearError();
    SDL_Thread *thread = SDL_CreateThread(no_thread, "nope", NULL);
    assert(thread == NULL);
    assert(SDL_GetError() != NULL);
    assert(strstr(SDL_GetError(), "SDL threads are not supported on the web") != NULL);

    SDL_ClearError();
    SDL_PropertiesID props = SDL_CreateProperties();
    assert(props);
    SDL_SetPointerProperty(props, SDL_PROP_THREAD_CREATE_ENTRY_FUNCTION_POINTER, (void *)no_thread);
    SDL_SetStringProperty(props, SDL_PROP_THREAD_CREATE_NAME_STRING, "nope2");
    assert(SDL_CreateThreadWithProperties(props) == NULL);
    SDL_DestroyProperties(props);
    assert(strstr(SDL_GetError(), "SDL threads are not supported on the web") != NULL);

    /* the rest of the threadless contract: join/detach of NULL stay no-ops */
    SDL_WaitThread(NULL, NULL);
    SDL_DetachThread(NULL);
    assert(SDL_GetThreadState(NULL) == SDL_THREAD_UNKNOWN);

    printf("test_web_no_threads: OK\n");
    return 0;
}

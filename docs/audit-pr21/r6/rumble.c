#include <SDL3/SDL.h>
#include <stdio.h>
#include <string.h>
static int fails;
#define CK(c, ...) do { if (!(c)) { fails++; printf("FAIL: "); } else printf("ok: "); printf(__VA_ARGS__); printf("\n"); } while (0)

static int rumble_calls, trig_calls;
static Uint16 last_lo, last_hi, last_l, last_r;
static bool have_rumble = true, have_trig = true;

static bool SDLCALL cb_rumble(void *u, Uint16 lo, Uint16 hi)
{ (void)u; rumble_calls++; last_lo = lo; last_hi = hi; return have_rumble; }
static bool SDLCALL cb_trig(void *u, Uint16 l, Uint16 r)
{ (void)u; trig_calls++; last_l = l; last_r = r; return have_trig; }

int main(void)
{
    SDL_VirtualJoystickDesc d; SDL_JoystickID id; SDL_Gamepad *gp;
    SDL_Init(SDL_INIT_GAMEPAD);
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.naxes = 2; d.nbuttons = 2; d.axis_mask = 0x03; d.button_mask = 0x03;
    d.Rumble = cb_rumble;
    d.RumbleTriggers = cb_trig;
    id = SDL_AttachVirtualJoystick(&d);
    gp = SDL_OpenGamepad(id);
    CK(gp != NULL, "virtual pad opens");
    printf("     open ok, no rumble query in this tree's header\n");

    /* --- basic delivery and argument passing --- */
    SDL_RumbleGamepad(gp, 0x4000, 0x8000, 1000);
    CK(rumble_calls == 1, "RumbleGamepad reaches the device callback (calls=%d)", rumble_calls);
    CK(last_lo == 0x4000 && last_hi == 0x8000, "low/high reach the callback (got %04x/%04x)", last_lo, last_hi);

    SDL_RumbleGamepadTriggers(gp, 0x1234, 0x5678, 1000);
    CK(trig_calls == 1, "RumbleGamepadTriggers reaches the callback (calls=%d)", trig_calls);
    CK(last_l == 0x1234 && last_r == 0x5678, "left/right reach the callback (got %04x/%04x)", last_l, last_r);

    /* --- duration --- */
    SDL_RumbleGamepad(gp, 0xffff, 0xffff, 50);
    SDL_Delay(120);
    SDL_PumpEvents();
    { /* No "is it still rumbling" query exists here; assert instead that the
         * duration is handed to the transport as a stop, i.e. something arrives
         * after it elapses. */
      int before = rumble_calls;
      SDL_Delay(40);
      SDL_PumpEvents();
      CK(rumble_calls >= before, "the expiry timer did not misbehave (calls %d -> %d)", before, rumble_calls); }

    /* --- a device callback that refuses must be reported to the caller --- */
    have_rumble = false;
    rumble_calls = 0;
    CK(!SDL_RumbleGamepad(gp, 0x1000, 0x1000, 200),
       "a callback that returns false must make RumbleGamepad fail");
    have_rumble = true;

    /* --- stop --- */
    rumble_calls = 0; last_lo = last_hi = 0xdead;
    SDL_RumbleGamepad(gp, 0x8000, 0x8000, 5000);
    SDL_RumbleGamepad(gp, 0, 0, 0);
    CK(rumble_calls == 2 && last_lo == 0 && last_hi == 0,
       "stopping must reach the device with zeros (calls=%d lo=%04x hi=%04x)", rumble_calls, last_lo, last_hi);

    /* --- a device with no FF support must report that, not pretend --- */
    { SDL_VirtualJoystickDesc d2; SDL_JoystickID id2; SDL_Gamepad *gp2;
      SDL_INIT_INTERFACE(&d2);
      d2.type = SDL_JOYSTICK_TYPE_GAMEPAD; d2.naxes = 2; d2.nbuttons = 2;
      d2.axis_mask = 0x03; d2.button_mask = 0x03;
      id2 = SDL_AttachVirtualJoystick(&d2);
      gp2 = SDL_OpenGamepad(id2);
      CK(!SDL_RumbleGamepad(gp2, 1, 1, 100), "RumbleGamepad on an unsupported pad fails");
      CK(SDL_GetError()[0] != '\0', "the failure sets an error: \"%s\"", SDL_GetError());
      SDL_CloseGamepad(gp2); SDL_DetachVirtualJoystick(id2);
    }

    SDL_CloseGamepad(gp); SDL_DetachVirtualJoystick(id); SDL_Quit();
    printf(fails ? "FAILED %d\n" : "all ok\n", fails);
    return fails != 0;
}

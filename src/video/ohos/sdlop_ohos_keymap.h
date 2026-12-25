/*
  SDLop - HarmonyOS / OpenHarmony key code -> SDL_Scancode table.

  Ported from SDL3's MapOHKeycodeToSDLScancode() in
  src/video/openharmony/SDL_openharmonyevents.c (libsdl-org/SDL#16281, zlib
  licensed) and extended: upstream's table carries its own "!!! FIXME: this
  needs a serious looking-over" comment and stops at the function keys, so the
  numpad, editing and media groups are filled in here.

  OH's KeyCode values are its own numbering (KEY_A = 2017, KEY_0 = 2000), not
  the evdev codes SDL's scancodes derive from. The *names* mostly match
  input-event-codes.h, the numbers do not, so this is a name-keyed switch
  rather than an indexed table. Each case spells an SDK enumerator, so a rename
  in a future NDK is a compile error here instead of a silently dead key.

  Deliberately unmapped (they reach SDL_SCANCODE_UNKNOWN and are dropped, as
  upstream does): the CJK input-mode keys (HENKAN/MUHENKAN/KATAKANA/HIRAGANA/
  ZENKAKU_HANKAKU/HANGUEL/HANJA), whose SDL3 destination depends on which
  platform table you read, the app-launcher keys (CALC/CALENDAR/DASHBOARD)
  that have no SDL scancode at all, and the consumer keys SDL has no
  scancode for either (KEY_PLAY - MEDIA_PLAY above covers the play
  transport -, KEY_PLAYER, KEY_BRIGHTNESS_DOWN/CYCLE and kin). Wiring
  these needs a device to check the
  key events against - see docs/harmonyos-status.md.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#ifndef SDLOP_OHOS_KEYMAP_H
#define SDLOP_OHOS_KEYMAP_H

#include <ace/xcomponent/native_xcomponent_key_event.h>

static SDL_Scancode SDLOP_OHOS_ScancodeForKeyCode(OH_NativeXComponent_KeyCode code)
{
    switch (code) {
    #define OHKEYMAP(oh, sdl) case KEY_##oh: return SDL_SCANCODE_##sdl
    /* letters */
    OHKEYMAP(A, A);
    OHKEYMAP(B, B);
    OHKEYMAP(C, C);
    OHKEYMAP(D, D);
    OHKEYMAP(E, E);
    OHKEYMAP(F, F);
    OHKEYMAP(G, G);
    OHKEYMAP(H, H);
    OHKEYMAP(I, I);
    OHKEYMAP(J, J);
    OHKEYMAP(K, K);
    OHKEYMAP(L, L);
    OHKEYMAP(M, M);
    OHKEYMAP(N, N);
    OHKEYMAP(O, O);
    OHKEYMAP(P, P);
    OHKEYMAP(Q, Q);
    OHKEYMAP(R, R);
    OHKEYMAP(S, S);
    OHKEYMAP(T, T);
    OHKEYMAP(U, U);
    OHKEYMAP(V, V);
    OHKEYMAP(W, W);
    OHKEYMAP(X, X);
    OHKEYMAP(Y, Y);
    OHKEYMAP(Z, Z);

    /* top-row digits (OH's KEY_0..KEY_9 are the number row; the numpad has its
     * own NUMPAD_* enumerators, mapped separately below) */
    OHKEYMAP(0, 0);
    OHKEYMAP(1, 1);
    OHKEYMAP(2, 2);
    OHKEYMAP(3, 3);
    OHKEYMAP(4, 4);
    OHKEYMAP(5, 5);
    OHKEYMAP(6, 6);
    OHKEYMAP(7, 7);
    OHKEYMAP(8, 8);
    OHKEYMAP(9, 9);

    /* punctuation */
    OHKEYMAP(COMMA, COMMA);
    OHKEYMAP(PERIOD, PERIOD);
    OHKEYMAP(MINUS, MINUS);
    OHKEYMAP(EQUALS, EQUALS);
    OHKEYMAP(GRAVE, GRAVE);
    OHKEYMAP(LEFT_BRACKET, LEFTBRACKET);
    OHKEYMAP(RIGHT_BRACKET, RIGHTBRACKET);
    OHKEYMAP(BACKSLASH, BACKSLASH);
    OHKEYMAP(SEMICOLON, SEMICOLON);
    OHKEYMAP(APOSTROPHE, APOSTROPHE);
    OHKEYMAP(SLASH, SLASH);
    OHKEYMAP(102ND, NONUSBACKSLASH);
    OHKEYMAP(STAR, KP_MULTIPLY);
    OHKEYMAP(PLUS, KP_PLUS);
    OHKEYMAP(AT, KP_AT);

    /* whitespace / editing */
    OHKEYMAP(SPACE, SPACE);
    OHKEYMAP(TAB, TAB);
    OHKEYMAP(ENTER, RETURN);
    OHKEYMAP(LINEFEED, RETURN);
    OHKEYMAP(DEL, BACKSPACE);   /* OH's DEL is backspace, as on Android */
    OHKEYMAP(FORWARD_DEL, DELETE);
    OHKEYMAP(ESCAPE, ESCAPE);
    OHKEYMAP(INSERT, INSERT);
    OHKEYMAP(MOVE_HOME, HOME);
    OHKEYMAP(MOVE_END, END);
    OHKEYMAP(PAGE_UP, PAGEUP);
    OHKEYMAP(PAGE_DOWN, PAGEDOWN);
    OHKEYMAP(COPY, COPY);
    OHKEYMAP(CUT, CUT);
    OHKEYMAP(PASTE, PASTE);
    OHKEYMAP(UNDO, UNDO);
    OHKEYMAP(AGAIN, AGAIN);
    OHKEYMAP(FIND, FIND);
    OHKEYMAP(HELP, HELP);
    OHKEYMAP(ALTERASE, ALTERASE);
    OHKEYMAP(CANCEL, CANCEL);
    OHKEYMAP(FRONT, FRONT);

    /* modifiers and locks */
    OHKEYMAP(SHIFT_LEFT, LSHIFT);
    OHKEYMAP(SHIFT_RIGHT, RSHIFT);
    OHKEYMAP(CTRL_LEFT, LCTRL);
    OHKEYMAP(CTRL_RIGHT, RCTRL);
    OHKEYMAP(ALT_LEFT, LALT);
    OHKEYMAP(ALT_RIGHT, RALT);
    OHKEYMAP(META_LEFT, LGUI);
    OHKEYMAP(META_RIGHT, RGUI);
    OHKEYMAP(CAPS_LOCK, CAPSLOCK);
    OHKEYMAP(NUM_LOCK, NUMLOCKCLEAR);
    OHKEYMAP(SCROLL_LOCK, SCROLLLOCK);

    /* arrows: OH has no KEY_ARROW_*, the D-pad codes are the arrow keys */
    OHKEYMAP(DPAD_UP, UP);
    OHKEYMAP(DPAD_DOWN, DOWN);
    OHKEYMAP(DPAD_LEFT, LEFT);
    OHKEYMAP(DPAD_RIGHT, RIGHT);
    OHKEYMAP(DPAD_CENTER, RETURN);

    /* function and system keys */
    OHKEYMAP(F1, F1);
    OHKEYMAP(F2, F2);
    OHKEYMAP(F3, F3);
    OHKEYMAP(F4, F4);
    OHKEYMAP(F5, F5);
    OHKEYMAP(F6, F6);
    OHKEYMAP(F7, F7);
    OHKEYMAP(F8, F8);
    OHKEYMAP(F9, F9);
    OHKEYMAP(F10, F10);
    OHKEYMAP(F11, F11);
    OHKEYMAP(F12, F12);
    OHKEYMAP(F13, F13);
    OHKEYMAP(F14, F14);
    OHKEYMAP(F15, F15);
    OHKEYMAP(F16, F16);
    OHKEYMAP(F17, F17);
    OHKEYMAP(F18, F18);
    OHKEYMAP(F19, F19);
    OHKEYMAP(F20, F20);
    OHKEYMAP(F21, F21);
    OHKEYMAP(F22, F22);
    OHKEYMAP(F23, F23);
    OHKEYMAP(F24, F24);
    OHKEYMAP(MENU, MENU);
    OHKEYMAP(SYM, APPLICATION);
    OHKEYMAP(SYSRQ, SYSREQ);
    OHKEYMAP(PRINT, PRINTSCREEN);
    OHKEYMAP(BREAK, PAUSE);

    /* numpad */
    OHKEYMAP(NUMPAD_0, KP_0);
    OHKEYMAP(NUMPAD_1, KP_1);
    OHKEYMAP(NUMPAD_2, KP_2);
    OHKEYMAP(NUMPAD_3, KP_3);
    OHKEYMAP(NUMPAD_4, KP_4);
    OHKEYMAP(NUMPAD_5, KP_5);
    OHKEYMAP(NUMPAD_6, KP_6);
    OHKEYMAP(NUMPAD_7, KP_7);
    OHKEYMAP(NUMPAD_8, KP_8);
    OHKEYMAP(NUMPAD_9, KP_9);
    OHKEYMAP(NUMPAD_DIVIDE, KP_DIVIDE);
    OHKEYMAP(NUMPAD_MULTIPLY, KP_MULTIPLY);
    OHKEYMAP(NUMPAD_SUBTRACT, KP_MINUS);
    OHKEYMAP(NUMPAD_ADD, KP_PLUS);
    OHKEYMAP(NUMPAD_DOT, KP_PERIOD);
    OHKEYMAP(NUMPAD_COMMA, KP_COMMA);
    OHKEYMAP(NUMPAD_ENTER, KP_ENTER);
    OHKEYMAP(NUMPAD_EQUALS, KP_EQUALS);
    OHKEYMAP(NUMPAD_LEFT_PAREN, KP_LEFTPAREN);
    OHKEYMAP(NUMPAD_RIGHT_PAREN, KP_RIGHTPAREN);
    OHKEYMAP(NUMPAD_PLUSMINUS, KP_PLUSMINUS);

    /* media */
    OHKEYMAP(MEDIA_PLAY_PAUSE, MEDIA_PLAY_PAUSE);
    OHKEYMAP(PLAYPAUSE, MEDIA_PLAY_PAUSE);
    OHKEYMAP(MEDIA_PLAY, MEDIA_PLAY);
    OHKEYMAP(MEDIA_PAUSE, MEDIA_PAUSE);
    OHKEYMAP(MEDIA_STOP, MEDIA_STOP);
    OHKEYMAP(STOPCD, MEDIA_STOP);
    OHKEYMAP(STOP, STOP);
    OHKEYMAP(MEDIA_NEXT, MEDIA_NEXT_TRACK);
    OHKEYMAP(MEDIA_PREVIOUS, MEDIA_PREVIOUS_TRACK);
    OHKEYMAP(MEDIA_REWIND, MEDIA_REWIND);
    OHKEYMAP(MEDIA_FAST_FORWARD, MEDIA_FAST_FORWARD);
    OHKEYMAP(MEDIA_EJECT, MEDIA_EJECT);
    OHKEYMAP(EJECTCLOSECD, MEDIA_EJECT);
    OHKEYMAP(MEDIA_RECORD, MEDIA_RECORD);
    OHKEYMAP(VOLUME_UP, VOLUMEUP);
    OHKEYMAP(VOLUME_DOWN, VOLUMEDOWN);
    OHKEYMAP(VOLUME_MUTE, MUTE);
    OHKEYMAP(MUTE, MUTE);

    /* device keys */
    OHKEYMAP(POWER, POWER);
    OHKEYMAP(SLEEP, SLEEP);
    OHKEYMAP(WAKEUP, WAKE);
    OHKEYMAP(HOME, AC_HOME);
    OHKEYMAP(BACK, AC_BACK);
    OHKEYMAP(FORWARD, AC_FORWARD);
    OHKEYMAP(REFRESH, AC_REFRESH);
    OHKEYMAP(BOOKMARKS, AC_BOOKMARKS);
    #undef OHKEYMAP
    default:
        return SDL_SCANCODE_UNKNOWN;
    }
}

#endif /* SDLOP_OHOS_KEYMAP_H */

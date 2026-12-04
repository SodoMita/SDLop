/* Fuzz the mapping string parser: a gamecontrollerdb.txt is untrusted input from
 * the network, so this entry point takes arbitrary bytes. Run under ASan+UBSan.
 * Two modes: random mutations of valid lines, and completely random bytes. */
#include <SDL3/SDL.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static unsigned long long rng = 0x243F6A8885A308D3ULL;
static unsigned rnd(void) { rng = rng * 6364136223846793005ULL + 1442695040888963407ULL; return (unsigned)(rng >> 33); }

static const char *seeds[] = {
    "341a0000000000000000000000000000,Pad,a:b0,b:b1,leftx:a0,lefty:a1,lefttrigger:b2~",
    "341a0000000000000000000000000000,P2,leftx:+a0,lefty:-a0,righttrigger:-a4~,dpup:h0.4",
    "xinput,Xbox,a:b0,back:b4,start:b6,platform:Windows,hint:X:=1,crc:1",
    "341a0000000000000000000000000000,P3,leftx:a0~,dy:-a1,rightx:h0.2,a:b0,dpup:a2",
};

int main(void)
{
    char buf[512];
    int accepted = 0, rejected = 0;

    if (!SDL_Init(SDL_INIT_GAMEPAD)) return 77;

    /* (1) mutations of valid lines */
    for (int i = 0; i < 200000; ++i) {
        const char *s = seeds[rnd() % (sizeof(seeds) / sizeof(seeds[0]))];
        size_t n = SDL_strlen(s);
        char *p = buf;
        SDL_memcpy(buf, s, n + 1);
        /* 1-4 random byte writes, plus occasional truncation */
        for (unsigned k = 0; k < 1 + (rnd() % 4); ++k) {
            buf[rnd() % n] = (char)(rnd() % 256);
        }
        if ((rnd() % 8) == 0) buf[rnd() % n] = '\0';
        (void)p;
        if (SDL_AddGamepadMapping(buf) >= 0) accepted++; else rejected++;
    }

    /* (2) completely random bytes, including embedded NULs */
    for (int i = 0; i < 100000; ++i) {
        size_t n = rnd() % 200;
        for (size_t k = 0; k < n; ++k) buf[k] = (char)(rnd() % 256);
        buf[n] = '\0';
        if (SDL_AddGamepadMapping(buf) >= 0) accepted++; else rejected++;
    }

    /* (3) long input: the parser walks fields, so a long valid preamble with no
     * separators exercises the "no comma" path */
    for (int i = 0; i < 2000; ++i) {
        size_t n = 400 + (rnd() % 100);
        SDL_memset(buf, 'a', n);
        buf[0] = '0'; buf[1] = '0';
        buf[n - 1] = '\0';
        if (SDL_AddGamepadMapping(buf) >= 0) accepted++; else rejected++;
    }

    printf("fuzz: %d accepted, %d rejected, no crash\n", accepted, rejected);
    SDL_Quit();
    return 0;
}

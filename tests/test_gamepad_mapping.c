/*
  SDLop test: the gamepad mapping database (src/SDL_gamepad_mapping.c).

  This is the part of #19 that needs no hardware: the table itself, its
  validation, its priority rules and the SDL3 return contract. Everything here
  runs on the dummy video driver with no joystick plugged in.

  What is asserted, each against the SDL 3.4.20 contract:

    - SDL_AddGamepadMapping returns 1 when a mapping is added, 0 when an
      existing GUID is updated, -1 on a bad mapping (SDL_gamepad.h:330-351).
    - a matching-priority later mapping overwrites the earlier one, so
      SDL_GetGamepadMappingForGUID returns the later text
    - malformed input is rejected with -1, never stored: bad GUID text,
      a binding naming an axis/button SDL does not have, missing fields
    - SDL_GetGamepadMappings returns a non-NULL, NULL-terminated array even
      when empty, and the array is the caller's to free (SDL_gamepad.h:437-455)
    - SDL_AddGamepadMappingsFromFile skips lines that do not parse, keeps the
      good ones, returns how many were added (SDL_gamepad.h:400-425)
    - SDL_SetGamepadMapping on an unknown instance id fails with an error
    - the "xinput" pseudo-GUID is accepted, since SDL3 accepts it

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#include <SDL3/SDL.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures = 0;

#define CHECK(cond, ...)                                          \
    do {                                                          \
        if (!(cond)) {                                            \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);  \
            fprintf(stderr, __VA_ARGS__);                         \
            fprintf(stderr, " [SDL: %s]\n", SDL_GetError());      \
            failures++;                                           \
        }                                                         \
    } while (0)

/* A GUID with a known hex spelling, so the table key is unambiguous. */
#define GUID_TEXT "341a0000000000000000000000000000"
#define MAPPING_A GUID_TEXT ",Test Pad A,a:b0,b:b1,back:b4,start:b6,leftx:a0,lefty:a1,"
#define MAPPING_B GUID_TEXT ",Test Pad B,a:b0,b:b1,back:b4,start:b6,leftx:a0,lefty:a1,rightx:a2,righty:a3,"

static int g_find(const char *guid_text, char **out)
{
    int count = 0;
    char **list = SDL_GetGamepadMappings(&count);
    int found = 0;

    if (out) {
        *out = NULL;
    }
    CHECK(list != NULL, "SDL_GetGamepadMappings returned NULL list");
    if (!list) {
        return 0;
    }
    for (int i = 0; i < count; i++) {
        if (list[i] && SDL_strncmp(list[i], guid_text, SDL_strlen(guid_text)) == 0) {
            found++;
            if (out && !*out) {
                *out = SDL_strdup(list[i]);
            }
        }
    }
    for (int i = 0; i < count; i++) {
        SDL_free(list[i]);
    }
    SDL_free(list);
    return found;
}

/* ---- the return contract: 1 added, 0 updated, -1 rejected ---- */
static void test_return_contract(void)
{
    int count = 0;
    char **empty;

    /* Empty database still yields a NULL-terminated array, not NULL. */
    empty = SDL_GetGamepadMappings(&count);
    CHECK(empty != NULL, "empty database must still return an array");
    CHECK(count == 0, "expected 0 mappings at start, got %d", count);
    if (empty) {
        CHECK(empty[0] == NULL, "array must be NULL-terminated");
        SDL_free(empty);
    }

    CHECK(SDL_AddGamepadMapping(MAPPING_A) == 1, "first add must return 1");
    CHECK(SDL_AddGamepadMapping(MAPPING_A) == 0, "same mapping again must return 0 (updated)");
    CHECK(SDL_AddGamepadMapping(MAPPING_B) == 0, "different text, same GUID must return 0 (updated)");
    CHECK(g_find(GUID_TEXT, NULL) == 1, "the GUID must appear exactly once after updates");

    CHECK(SDL_AddGamepadMapping(NULL) == -1, "NULL mapping must return -1");
    CHECK(SDL_AddGamepadMapping("") == -1, "empty mapping must return -1");
    CHECK(SDL_AddGamepadMapping("not-a-mapping") == -1, "garbage must return -1");
}

/* ---- the newer mapping wins, and the guid lookup agrees ---- */
static void test_priority_replace(void)
{
    SDL_GUID guid;
    char *looked_up;
    char *stored = NULL;

    guid = SDL_StringToGUID(GUID_TEXT);

    looked_up = SDL_GetGamepadMappingForGUID(guid);
    CHECK(looked_up != NULL, "lookup of a stored GUID must succeed");
    if (looked_up) {
        CHECK(SDL_strstr(looked_up, "Test Pad B") != NULL,
              "the later mapping must replace the earlier one, got: %s", looked_up);
        CHECK(SDL_strstr(looked_up, "rightx:a2") != NULL,
              "the replacing text must be the one returned, got: %s", looked_up);
        SDL_free(looked_up);
    }
    CHECK(g_find(GUID_TEXT, &stored) == 1, "still exactly one entry for the GUID");
    if (stored) {
        CHECK(SDL_strstr(stored, "Test Pad B") != NULL, "stored text is the newer one");
        SDL_free(stored);
    }

    /* An unknown GUID must not invent a mapping. */
    looked_up = SDL_GetGamepadMappingForGUID(SDL_StringToGUID("ffffffffffffffffffffffffffffffff"));
    CHECK(looked_up == NULL, "unknown GUID must not resolve to a mapping");
    SDL_free(looked_up);
}

/* ---- bindings and GUIDs are validated before anything is stored ---- */
static void test_validation(void)
{
    /* GUID that is not 32 hex digits and is not the xinput spelling. */
    CHECK(SDL_AddGamepadMapping("zzzz" ",Bad,a:b0,") == -1, "short/garbage GUID must be rejected");
    CHECK(SDL_AddGamepadMapping("0123456789abcdef0123456789abcde," ",Bad,a:b0,") == -1,
          "31-hex-digit GUID must be rejected");

    /* Well-formed GUID, binding names a button SDL does not have. */
    CHECK(SDL_AddGamepadMapping(GUID_TEXT ",Bad,a:nosuchbutton,") == -1,
          "unknown button name must be rejected");
    CHECK(SDL_AddGamepadMapping(GUID_TEXT ",Bad,leftx:nosuchaxis,") == -1,
          "unknown axis name must be rejected");
    /* Binding target with no source. */
    CHECK(SDL_AddGamepadMapping(GUID_TEXT ",Bad,a:,") == -1,
          "empty binding source must be rejected");
    /* No bindings at all, just name + GUID. */
    CHECK(SDL_AddGamepadMapping(GUID_TEXT ",OnlyName") == -1,
          "a mapping with no bindings must be rejected");

    /* None of the rejects may have been stored. */
    CHECK(g_find("zzzz", NULL) == 0, "rejected GUID must not be in the table");
    CHECK(g_find(GUID_TEXT, NULL) == 1, "rejects must not have added or removed the good entry");

    /* An index that cannot fit the Uint8 the tables use must be a parse error,
     * not a binding that maps nothing: (Uint8)300 wraps to 44. */
    CHECK(SDL_AddGamepadMapping(GUID_TEXT ",Bad,leftx:a300,") == -1,
          "an axis index above 255 must be rejected rather than wrapped");

    /* SDL3 accepts the xinput pseudo-GUID. */
    CHECK(SDL_AddGamepadMapping("xinput,Xbox Test,a:b0,b:b1,back:b4,start:b6,") == 1,
          "the xinput pseudo-GUID must be accepted");
    CHECK(SDL_AddGamepadMapping("xinput,Xbox Test,a:b0,b:b1,back:b4,start:b6,") == 0,
          "re-adding xinput must return 0");
}

/* ---- "xinput" is a pseudo-GUID, not the all-zero GUID ---- */
static void test_xinput_is_not_the_zero_guid(void)
{
    /* Collapsing xinput to the all-zero GUID made the two collide: whichever
     * was added second replaced the first, so a gamecontrollerdb.txt carrying
     * both lost a line without saying so. They must be separate entries. */
    CHECK(SDL_AddGamepadMapping("00000000000000000000000000000000,Zero GUID,a:b2,") == 1,
          "a real all-zero GUID mapping must be accepted alongside xinput");
    CHECK(g_find("xinput", NULL) == 1, "the xinput entry must still be there");
    CHECK(g_find("00000000000000000000000000000000", NULL) == 1,
          "the all-zero GUID entry must be there too");

    /* And they must answer with their own text, not each other's. */
    {
        char *zero = SDL_GetGamepadMappingForGUID(SDL_StringToGUID("00000000000000000000000000000000"));
        CHECK(zero != NULL && SDL_strstr(zero, "Zero GUID") != NULL,
              "the all-zero GUID must return its own mapping, got %s", zero ? zero : "(null)");
        SDL_free(zero);
    }
    /* No duplicate crept in behind the collision. */
    CHECK(g_find("xinput", NULL) == 1, "exactly one xinput entry must exist");
}

/* ---- hints and platform fields are tolerated, not treated as bindings ---- */
static void test_extended_fields(void)
{
    char *looked_up;
    const char *text = "0f0f0000000000000000000000000000,Hinted Pad,"
                       "a:b0,b:b1,platform:Linux,crc:1234,hint:!SDL_TEST_HINT:1,";

    CHECK(SDL_AddGamepadMapping(text) == 1, "platform/crc/hint fields must be accepted");
    looked_up = SDL_GetGamepadMappingForGUID(SDL_StringToGUID("0f0f0000000000000000000000000000"));
    CHECK(looked_up != NULL, "extended-field mapping must be retrievable");
    SDL_free(looked_up);
}

/* ---- file loading skips what does not parse and counts what it used ---- */
static void test_from_file(void)
{
    char path[] = "/tmp/sdlop_gp_mapping_XXXXXX";
    int fd;
    FILE *f;
    char good1[] = "11110000000000000000000000000000,File Pad One,a:b0,b:b1,";
    char good2[] = "22220000000000000000000000000000,File Pad Two,a:b0,b:b1,leftx:a0,";

    fd = mkstemp(path);
    CHECK(fd >= 0, "could not make a temp file");
    if (fd < 0) {
        return;
    }
    f = fdopen(fd, "w");
    CHECK(f != NULL, "could not open temp file for writing");
    if (f) {
        fputs("# a comment line\n", f);
        fputs("\n", f);
        fputs(good1, f);
        fputc('\n', f);
        fputs("this line is nonsense\n", f);
        fputs("33330000000000000000000000000000,Broken,a:nosuchbutton,\n", f);
        fputs(good2, f);
        fputc('\n', f);
        fclose(f);

        CHECK(SDL_AddGamepadMappingsFromFile(path) == 2,
              "the file has 2 good lines and 3 that must be skipped");
        CHECK(g_find("11110000000000000000000000000000", NULL) == 1, "first good line must be loaded");
        CHECK(g_find("22220000000000000000000000000000", NULL) == 1, "second good line must be loaded");
        CHECK(g_find("33330000000000000000000000000000", NULL) == 0, "the broken line must not be loaded");
    }
    /* A missing file is an error, not a silent zero. */
    CHECK(SDL_AddGamepadMappingsFromFile("/nonexistent/sdlop/mappings.txt") == -1,
          "missing file must return -1");
    CHECK(SDL_AddGamepadMappingsFromFile(NULL) == -1, "NULL path must return -1");

    unlink(path);
}

/* ---- setting a mapping needs a live instance ---- */
static void test_set_needs_instance(void)
{
    /* No joystick is connected, so no instance id can be valid. SDL3 fails
     * here rather than storing a mapping nothing can use. */
    CHECK(SDL_SetGamepadMapping((SDL_JoystickID)12345, MAPPING_A) == false,
          "SDL_SetGamepadMapping on an unknown instance must fail");
    CHECK(SDL_GetError()[0] != '\0', "failing to set a mapping must set an error");
}

/* ---- the empty-input path of the IO variant ---- */
static void test_from_io_refuses(void)
{
    /* This tree implements no SDL_IOStream, so the only thing that can be
     * asserted is that the function does not pretend to succeed. */
    CHECK(SDL_AddGamepadMappingsFromIO(NULL, false) == -1,
          "SDL_AddGamepadMappingsFromIO(NULL) must return -1");
}

int main(void)
{
    /* SDL3's SDL_Init returns true on success; SDL2 returned 0, and mixing the
     * two up here is exactly how a test ends up asserting nothing. */
    CHECK(SDL_Init(SDL_INIT_GAMEPAD) == true, "SDL_Init failed");

    test_return_contract();
    test_priority_replace();
    test_validation();
    test_xinput_is_not_the_zero_guid();
    test_extended_fields();
    test_from_file();
    test_set_needs_instance();
    test_from_io_refuses();

    SDL_Quit();

    if (failures == 0) {
        printf("test_gamepad_mapping: all checks passed\n");
        return 0;
    }
    printf("test_gamepad_mapping: %d check(s) failed\n", failures);
    return 1;
}

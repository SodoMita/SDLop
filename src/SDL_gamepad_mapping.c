/*
  SDLop - gamepad mapping database.

  Up to now SDL_AddGamepadMapping() accepted any string containing two commas
  and threw it away, and SDL_GetGamepadMappings() always reported zero. That is
  the wrong kind of forgiving: an app that loads gamecontrollerdb.txt and then
  reads its mappings back saw an empty list, and a typo in a mapping string was
  reported as a success rather than an error.

  This keeps the mappings, validates them, and answers questions about them.
  The rules follow SDL 3.4.20 (src/joystick/SDL_gamepad.c), narrowed to what
  this tree can act on:

    "GUID,name,binding,binding,..."

  Return values are SDL3's: 1 when a mapping is added, 0 when one for the same
  GUID replaces an existing entry, -1 on a parse failure.

  Priorities exist because the same GUID can be described by several sources --
  gamecontrollerdb.txt shipped with the app, a built-in default, the
  SDL_GAMECONTROLLERCONFIG hint. SDL3 ranks API > hint > environment > builtin
  and keeps the highest; when a new mapping has *equal* priority it still wins,
  which is what lets an app reload its own mapping file and see the new text.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#include "internal/sdlop_internal.h"
#include "internal/sdlop_joystick_internal.h"

#include <SDL3/SDL_joystick.h>

/* --- names SDL3's mapping format uses --------------------------------- *
 * Only names this tree can map onto SDL_gpadow/pad axes and buttons are
 * accepted. A binding naming something else is a parse error rather than
 * something silently ignored, because silently ignoring it is how a device
 * ends up half-configured with no explanation. */

static const char *const sdlop_gp_axis_names[] = {
    "leftx", "lefty", "rightx", "righty", "lefttrigger", "righttrigger"
};
static const char *const sdlop_gp_button_names[] = {
    "a", "b", "x", "y", "back", "guide", "start", "leftstick", "rightstick",
    "leftshoulder", "rightshoulder", "dpup", "dpdown", "dpleft", "dpright",
    "misc1", "rightpaddle1", "leftpaddle1", "rightpaddle2", "leftpaddle2",
    "touchpad", "misc2", "misc3", "misc4", "misc5", "misc6"
};

#define SDLOP_GP_AXIS_COUNT  ((int)SDL_arraysize(sdlop_gp_axis_names))
#define SDLOP_GP_BUTTON_COUNT ((int)SDL_arraysize(sdlop_gp_button_names))

typedef struct SDLop_GamepadMapping
{
    SDL_GUID guid;
    char *text;          /* the whole mapping string, including the GUID */
    int priority;
    struct SDLop_GamepadMapping *next;
} SDLop_GamepadMapping;

static SDLop_GamepadMapping *sdlop_gp_mappings;

/* --- parsing ---------------------------------------------------------- */

/* A 32-character GUID in SDL_GUIDToString() form, or the reserved names SDL3
 * accepts. "default" is not supported here: it needs a whole-device fallback
 * path this tree does not have, and accepting it silently would be the same
 * mistake as the old code. */
static bool sdlop_gp_parse_guid(const char *text, size_t len, SDL_GUID *guid)
{
    char buf[40];

    if (len == 0 || len >= sizeof(buf)) {
        return false;
    }
    SDL_memcpy(buf, text, len);
    buf[len] = '\0';
    if (SDL_strcasecmp(buf, "xinput") == 0) {
        /* No XInput on this tree's platforms; SDL3 only honours it on Windows.
         * Parsing it is still correct: it just never matches a device. */
        *guid = (SDL_GUID){ 0 };
        return true;
    }
    /* SDL_StringToGUID() cannot fail visibly: it returns a zero GUID for junk.
     * Check the shape first so a typo is an error, not a silent zero. */
    for (size_t i = 0; i < len; ++i) {
        const char c = text[i];
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!hex) {
            return false;
        }
    }
    *guid = SDL_StringToGUID(buf);
    return true;
}

static int sdlop_gp_find_axis(const char *name, size_t len)
{
    for (int i = 0; i < SDLOP_GP_AXIS_COUNT; ++i) {
        if (SDL_strlen(sdlop_gp_axis_names[i]) == len && SDL_strncasecmp(sdlop_gp_axis_names[i], name, len) == 0) {
            return i;
        }
    }
    return -1;
}

static int sdlop_gp_find_button(const char *name, size_t len)
{
    for (int i = 0; i < SDLOP_GP_BUTTON_COUNT; ++i) {
        if (SDL_strlen(sdlop_gp_button_names[i]) == len && SDL_strncasecmp(sdlop_gp_button_names[i], name, len) == 0) {
            return i;
        }
    }
    return -1;
}

/* Is `value` a legal binding source? This mirrors the grammar SDL3 itself
 * accepts in SDL_PrivateParseGamepadConfigString() (src/joystick/SDL_gamepad.c
 * 1726-1762): an optional half-axis sign, then an axis "a<N>", a button
 * "b<N>", or a hat "h<N>.<M>", with an optional trailing '~' to invert.
 * Validating it here is a deliberate divergence from SDL3, which stores
 * anything and only discovers a bad line when a device is opened; failing at
 * add time means a typo in a mapping file is reported instead of silently
 * leaving a control dead. */
static bool sdlop_gp_valid_value(const char *v, size_t len)
{
    size_t i = 0;

    if (len == 0) {
        return false;
    }
    if (v[0] == '+' || v[0] == '-') {
        ++i;
    }
    if (i >= len) {
        return false;
    }
    if (len - i >= 2 && (v[i] == 'a' || v[i] == 'b') &&
        v[i + 1] >= '0' && v[i + 1] <= '9') {
        for (size_t k = i + 1; k < len; ++k) {
            if (v[k] == '~') {
                /* invert flag only means anything on an axis, but an inverted
                 * button is harmless and SDL3 tolerates it */
                return k == len - 1;
            }
            if (v[k] < '0' || v[k] > '9') {
                return false;
            }
        }
        return true;
    }
    if (len - i >= 4 && v[i] == 'h') {
        /* h<N>.<M> */
        size_t k = i + 1;
        size_t digits = 0;
        while (k < len && v[k] >= '0' && v[k] <= '9') {
            ++k;
            ++digits;
        }
        if (digits == 0 || k >= len || v[k] != '.') {
            return false;
        }
        ++k;
        digits = 0;
        while (k < len && v[k] >= '0' && v[k] <= '9') {
            ++k;
            ++digits;
        }
        if (digits == 0) {
            return false;
        }
        if (k < len && v[k] == '~') {
            ++k;
        }
        return k == len;
    }
    return false;
}

/* Validate the binding list. Returns false and sets the error on a bad one. */
static bool sdlop_gp_validate_bindings(const char *bindings)
{
    const char *p = bindings;

    if (!p || !*p) {
        SDL_SetError("Mapping has no bindings");
        return false;
    }
    while (*p) {
        const char *field_end, *colon;
        const char *name = p;
        size_t name_len;

        /* one binding: name:value, terminated by a comma or the end */
        field_end = SDL_strchr(p, ',');
        if (!field_end) {
            field_end = p + SDL_strlen(p);
        }
        if (field_end == name) {
            /* an empty field, e.g. a doubled or trailing comma: skip it rather
             * than failing, which is what SDL3's own parser does */
            p = (*field_end) ? field_end + 1 : field_end;
            continue;
        }
        colon = SDL_strchr(name, ':');
        if (!colon || colon >= field_end) {
            SDL_SetError("Mapping binding \"%.*s\" has no ':'",
                         (int)(field_end - name), name);
            return false;
        }
        name_len = (size_t)(colon - name);

        /* platform / hint / crc are accepted and not acted on: SDL3 uses them
         * to decide whether a mapping applies, which needs a device to test
         * against. Rejecting them would break real gamecontrollerdb files. */
        if ((name_len == 8 && SDL_strncasecmp(name, "platform", 8) == 0) ||
            (name_len == 4 && SDL_strncasecmp(name, "hint", 4) == 0) ||
            (name_len == 3 && SDL_strncasecmp(name, "crc", 3) == 0)) {
            p = (*field_end) ? field_end + 1 : field_end;
            continue;
        }
        if (sdlop_gp_find_axis(name, name_len) < 0 && sdlop_gp_find_button(name, name_len) < 0) {
            SDL_SetError("Mapping names unknown control \"%.*s\"",
                         (int)name_len, name);
            return false;
        }
        if (!sdlop_gp_valid_value(colon + 1, (size_t)(field_end - colon - 1))) {
            SDL_SetError("Mapping binding \"%.*s\" has an unusable source \"%.*s\"",
                         (int)name_len, name,
                         (int)(field_end - colon - 1), colon + 1);
            return false;
        }
        p = (*field_end) ? field_end + 1 : field_end;
    }
    return true;
}

/* Split "GUID,name,bindings" and validate. On success *guid and *text are set
 * and the caller owns a copy of the whole string. */
static bool sdlop_gp_parse(const char *mapping, SDL_GUID *guid)
{
    const char *comma1, *comma2;
    size_t guid_len;

    if (!mapping) {
        SDL_InvalidParamError("mapping");
        return false;
    }
    comma1 = SDL_strchr(mapping, ',');
    if (!comma1) {
        SDL_SetError("Mapping has no ',' after the GUID: \"%s\"", mapping);
        return false;
    }
    comma2 = SDL_strchr(comma1 + 1, ',');
    if (!comma2) {
        SDL_SetError("Mapping has no bindings: \"%s\"", mapping);
        return false;
    }
    guid_len = (size_t)(comma1 - mapping);
    if (!sdlop_gp_parse_guid(mapping, guid_len, guid)) {
        SDL_SetError("Mapping has an unparseable GUID: \"%.*s\"",
                     (int)guid_len, mapping);
        return false;
    }
    /* the name between the commas may be empty in a hand-written file; SDL3
     * tolerates that and so does this */
    return sdlop_gp_validate_bindings(comma2 + 1);
}

/* --- storage ---------------------------------------------------------- */

static int sdlop_gp_add(const char *mapping, int priority)
{
    SDL_GUID guid;
    SDLop_GamepadMapping *entry, **link;

    if (!sdlop_gp_parse(mapping, &guid)) {
        return -1;
    }

    /* An existing entry for this GUID is replaced when the new one is at least
     * as authoritative. Replacing on equal priority is deliberate: it is what
     * makes reloading the same file take effect. */
    for (link = &sdlop_gp_mappings; *link; link = &(*link)->next) {
        entry = *link;
        if (SDL_memcmp(&entry->guid, &guid, sizeof(guid)) == 0) {
            if (priority < entry->priority) {
                return 0; /* lower priority: existing one stands, still "updated" */
            }
            {
                char *copy = SDL_strdup(mapping);
                if (!copy) {
                    return -1;
                }
                SDL_free(entry->text);
                entry->text = copy;
                entry->priority = priority;
            }
            return 0;
        }
    }

    entry = (SDLop_GamepadMapping *)SDL_calloc(1, sizeof(*entry));
    if (!entry) {
        return -1;
    }
    entry->text = SDL_strdup(mapping);
    if (!entry->text) {
        SDL_free(entry);
        return -1;
    }
    entry->guid = guid;
    entry->priority = priority;
    entry->next = sdlop_gp_mappings;
    sdlop_gp_mappings = entry;
    return 1;
}

SDLop_GamepadMapping *SDLOP_GamepadMappingForGUID(SDL_GUID guid)
{
    for (SDLop_GamepadMapping *m = sdlop_gp_mappings; m; m = m->next) {
        if (SDL_memcmp(&m->guid, &guid, sizeof(guid)) == 0) {
            return m;
        }
    }
    return NULL;
}

const char *SDLOP_GamepadMappingText(SDLop_GamepadMapping *mapping)
{
    return mapping ? mapping->text : NULL;
}

void SDLOP_GamepadMappingsQuit(void)
{
    while (sdlop_gp_mappings) {
        SDLop_GamepadMapping *next = sdlop_gp_mappings->next;
        SDL_free(sdlop_gp_mappings->text);
        SDL_free(sdlop_gp_mappings);
        sdlop_gp_mappings = next;
    }
}

/* --- public API ------------------------------------------------------- */

int SDL_AddGamepadMapping(const char *mapping)
{
    return sdlop_gp_add(mapping, SDLOP_GAMEPAD_MAPPING_PRIORITY_API);
}

int SDL_AddGamepadMappingsFromFile(const char *file)
{
    FILE *f;
    char line[4096];
    int added = 0;

    if (!file) {
        SDL_InvalidParamError("file");
        return -1;
    }
    f = fopen(file, "r");
    if (!f) {
        SDL_SetError("Couldn't open %s", file);
        return -1;
    }
    /* A file is a mixed bag: skip what does not parse rather than failing the
     * whole load, and report how many were used. SDL3 behaves the same way. */
    while (fgets(line, sizeof(line), f)) {
        char *nl = SDL_strchr(line, '\n');
        if (nl) {
            *nl = '\0';
        }
        if (line[0] == '#' || line[0] == '\0') {
            continue;
        }
        if (sdlop_gp_add(line, SDLOP_GAMEPAD_MAPPING_PRIORITY_BUILTIN) >= 0) {
            added++;
        }
    }
    fclose(f);
    return added;
}

/* SDL_AddGamepadMappingsFromIO takes an SDL_IOStream, and this tree implements
 * no SDL_IOStream at all (include/SDL3/SDL_iostream.h declares the type but no
 * backend exists, so no stream can legitimately reach here). This is a real
 * remaining gap, not something the mapping table can paper over: it would need
 * the SDL_iostream subsystem first. Kept as an explicit refusal rather than a
 * silent 0, so a caller is told why. */
int SDL_AddGamepadMappingsFromIO(SDL_IOStream *src, bool closeio)
{
    (void)closeio;
    if (!src) {
        SDL_InvalidParamError("src");
        return -1;
    }
    SDL_SetError("SDL_AddGamepadMappingsFromIO: SDL_IOStream is not implemented in SDLop");
    return -1;
}

char **SDL_GetGamepadMappings(int *count)
{
    int n = 0;
    int i = 0;
    char **list;

    for (SDLop_GamepadMapping *m = sdlop_gp_mappings; m; m = m->next) {
        n++;
    }
    /* SDL3 returns a non-NULL NULL-terminated array even when empty, so an app
     * that iterates it unconditionally does not have to special-case zero. */
    list = (char **)SDL_calloc((size_t)n + 1, sizeof(*list));
    if (!list) {
        if (count) {
            *count = 0;
        }
        SDL_OutOfMemory();
        return NULL;
    }
    for (SDLop_GamepadMapping *m = sdlop_gp_mappings; m; m = m->next) {
        list[i] = SDL_strdup(m->text);
        if (!list[i]) {
            for (int k = 0; k < i; ++k) {
                SDL_free(list[k]);
            }
            SDL_free(list);
            if (count) {
                *count = 0;
            }
            SDL_OutOfMemory();
            return NULL;
        }
        i++;
    }
    if (count) {
        *count = n;
    }
    return list;
}

char *SDL_GetGamepadMappingForGUID(SDL_GUID guid)
{
    SDLop_GamepadMapping *m = SDLOP_GamepadMappingForGUID(guid);

    if (m) {
        return SDL_strdup(m->text);
    }
    /* No stored mapping: fall back to the one synthesised from a connected
     * device, which is what this function answered with before the table
     * existed. */
    {
        SDL_Joystick *j = SDLOP_JoystickForGUID(guid);
        if (j && j->is_gamepad) {
            return SDLOP_GamepadMappingString(j);
        }
    }
    SDL_SetError("Mapping not available");
    return NULL;
}

bool SDL_ReloadGamepadMappings(void)
{
    /* Every mapping this tree keeps came from the app (SDL_AddGamepadMapping or
     * a file the app named), so there is nothing of SDL's own to re-read. The
     * table survives, which is what the call promises. */
    return true;
}

bool SDL_SetGamepadMapping(SDL_JoystickID instance_id, const char *mapping)
{
    SDL_Joystick *j;
    SDL_GUID guid;

    if (!mapping) {
        SDL_InvalidParamError("mapping");
        return false;
    }
    if (!sdlop_gp_parse(mapping, &guid)) {
        return false;
    }
    j = SDL_GetJoystickFromID(instance_id);
    if (!j) {
        return SDL_SetError("Joystick instance ID %u is invalid", (unsigned)instance_id);
    }
    /* The mapping must describe this device, or it is someone's typo. */
    if (SDL_memcmp(&guid, &j->guid, sizeof(guid)) != 0) {
        return SDL_SetError("Mapping GUID does not match the joystick");
    }
    return sdlop_gp_add(mapping, SDLOP_GAMEPAD_MAPPING_PRIORITY_API) >= 0;
}

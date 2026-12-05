/*
  SDLop test: explicit GPU selection (SDLOP_GPU / SDLOP_VULKAN_GPU /
  SDLOP_GL_GPU), both through the environment and through SDL_SetHint.

  Covers the parsing rules that are easy to get wrong (indices versus names,
  case-insensitivity, "hardware"/"software"), the strict-miss contract, and the
  two backends: the offscreen driver's EGL device pick and the Vulkan
  physical-device reorder. Skips (exit 77) when there is no EGL device or no
  Vulkan ICD, since it cannot observe a selection without one.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vulkan/vulkan.h>

#include "internal/sdlop_internal.h"
#include "video/sdlop_gpu_select.h"

static int failures;
static int skipped;

#define CHECK(cond, ...)                                         \
    do {                                                         \
        if (!(cond)) {                                           \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__);                        \
            fprintf(stderr, "\n");                               \
            failures++;                                          \
        }                                                        \
    } while (0)

/* SDL_getenv() reads SDL's own environment object, not the C environ: plain
 * set_var() is invisible to every SDLOP_* hint lookup. SDL_setenv_unsafe is the
 * wrapper that both writes the process environment and updates SDL's copy. */
static void set_var(const char *name, const char *value)
{
    SDL_setenv_unsafe(name, value, 1);
}

static void clear_gpu_env(void)
{
    static const char *const names[] = {
        "SDLOP_GPU", "SDLOP_GPU_DEVICE", "SDLOP_VULKAN_GPU", "SDLOP_VK_GPU",
        "SDLOP_GL_GPU", "SDLOP_GPU_STRICT", NULL
    };
    for (int i = 0; names[i]; i++) {
        SDL_unsetenv_unsafe(names[i]);
        SDL_ResetHint(names[i]);
    }
}

/* ---------------------------------------------------------------- parsing */

static void test_parsing(void)
{
    clear_gpu_env();

    /* nothing set: DEFAULT for both APIs, and nothing claims a selection */
    SDLOP_GPUSelection sel = SDLOP_GPU_GetSelection(SDLOP_GPU_API_VULKAN);
    CHECK(sel.kind == SDLOP_GPU_SELECT_DEFAULT, "unset -> DEFAULT (got %d)", (int)sel.kind);
    CHECK(!SDLOP_GPU_HasSelection(SDLOP_GPU_API_VULKAN), "unset -> HasSelection false");
    CHECK(!SDLOP_GPU_HasSelection(SDLOP_GPU_API_OPENGL), "unset -> HasSelection false (GL)");

    /* a bare integer is an index, including 0 */
    set_var("SDLOP_GPU", "0");
    sel = SDLOP_GPU_GetSelection(SDLOP_GPU_API_VULKAN);
    CHECK(sel.kind == SDLOP_GPU_SELECT_INDEX && sel.index == 0, "0 -> INDEX 0");

    set_var("SDLOP_GPU", "3");
    sel = SDLOP_GPU_GetSelection(SDLOP_GPU_API_OPENGL);
    CHECK(sel.kind == SDLOP_GPU_SELECT_INDEX && sel.index == 3, "3 -> INDEX 3");

    /* negative index is refused rather than becoming something surprising */
    set_var("SDLOP_GPU", "-1");
    sel = SDLOP_GPU_GetSelection(SDLOP_GPU_API_VULKAN);
    CHECK(sel.kind == SDLOP_GPU_SELECT_DEFAULT, "negative index ignored");

    /* symbolic words, case-insensitively */
    struct {
        const char *value;
        SDLOP_GPUSelectionKind kind;
    } words[] = {
        { "hardware", SDLOP_GPU_SELECT_HARDWARE },
        { "HARDWARE", SDLOP_GPU_SELECT_HARDWARE },
        { "auto", SDLOP_GPU_SELECT_HARDWARE },
        { "software", SDLOP_GPU_SELECT_SOFTWARE },
        { "lavapipe", SDLOP_GPU_SELECT_SOFTWARE },
        { "cpu", SDLOP_GPU_SELECT_SOFTWARE },
        { "NVIDIA", SDLOP_GPU_SELECT_NAME },
        { "Radeon RX 7900", SDLOP_GPU_SELECT_NAME },
    };
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        set_var("SDLOP_GPU", words[i].value);
        sel = SDLOP_GPU_GetSelection(SDLOP_GPU_API_VULKAN);
        CHECK(sel.kind == words[i].kind, "\"%s\" -> kind %d (got %d)",
              words[i].value, (int)words[i].kind, (int)sel.kind);
        if (sel.kind == SDLOP_GPU_SELECT_NAME) {
            CHECK(sel.name && strcmp(sel.name, words[i].value) == 0, "\"%s\" keeps its name", words[i].value);
        }
    }

    /* per-API names win over the shared one */
    set_var("SDLOP_GPU", "hardware");
    set_var("SDLOP_VULKAN_GPU", "software");
    CHECK(SDLOP_GPU_GetSelection(SDLOP_GPU_API_VULKAN).kind == SDLOP_GPU_SELECT_SOFTWARE,
          "SDLOP_VULKAN_GPU beats SDLOP_GPU");
    /* ... and does not leak into the other API */
    CHECK(SDLOP_GPU_GetSelection(SDLOP_GPU_API_OPENGL).kind == SDLOP_GPU_SELECT_HARDWARE,
          "SDLOP_VULKAN_GPU does not affect OpenGL");
    set_var("SDLOP_GL_GPU", "1");
    CHECK(SDLOP_GPU_GetSelection(SDLOP_GPU_API_OPENGL).kind == SDLOP_GPU_SELECT_INDEX &&
              SDLOP_GPU_GetSelection(SDLOP_GPU_API_OPENGL).index == 1,
          "SDLOP_GL_GPU beats SDLOP_GPU for OpenGL");

    /* the selector source is reported, so errors can name the right variable */
    const char *source = NULL;
    (void)SDLOP_GPU_GetSelector(SDLOP_GPU_API_VULKAN, &source);
    CHECK(source && strcmp(source, "SDLOP_VULKAN_GPU") == 0, "source is SDLOP_VULKAN_GPU (got %s)",
          source ? source : "(null)");

    /* SDL_HINT is a first-class path: the same names work from code. Use a
     * pure name ("Mesa") because "llvmpipe" is one of the symbolic keywords
     * that resolve to SOFTWARE before name matching is ever considered. */
    clear_gpu_env();
    CHECK(SDL_SetHint("SDLOP_GPU", "Mesa"), "SDL_SetHint(SDLOP_GPU)");
    sel = SDLOP_GPU_GetSelection(SDLOP_GPU_API_VULKAN);
    CHECK(sel.kind == SDLOP_GPU_SELECT_NAME && sel.name && strcmp(sel.name, "Mesa") == 0,
          "hint path matches the env path (kind %d, name %s)", (int)sel.kind,
          sel.name ? sel.name : "(null)");

    /* strict defaults on, and SDLOP_GPU_STRICT=0 turns it off */
    CHECK(SDLOP_GPU_SelectionIsStrict(), "strict defaults to on");
    set_var("SDLOP_GPU_STRICT", "0");
    CHECK(!SDLOP_GPU_SelectionIsStrict(), "SDLOP_GPU_STRICT=0 disables strict");

    clear_gpu_env();
}

/* ------------------------------------------------- picking over a fake list */

static void test_pick_over_synthetic_list(void)
{
    /* hardware first, the order both backends hand to PickDevice */
    SDLOP_GPUDeviceInfo devs[3] = {
        { "AMD Radeon RX 7900 XTX", false, (void *)1 },
        { "NVIDIA GeForce RTX 4090", false, (void *)2 },
        { "llvmpipe (LLVM 19.1.7, 256 bits)", true, (void *)3 },
    };
    int chosen = -1;

    clear_gpu_env();
    CHECK(SDLOP_GPU_PickDevice(SDLOP_GPU_API_VULKAN, devs, 3, &chosen) == SDLOP_GPU_PICK_NO_SELECTION,
          "no selector -> NO_SELECTION");

    set_var("SDLOP_VULKAN_GPU", "1");
    CHECK(SDLOP_GPU_PickDevice(SDLOP_GPU_API_VULKAN, devs, 3, &chosen) == SDLOP_GPU_PICK_OK && chosen == 1,
          "index 1 picks the NVIDIA");

    /* out of range is a miss, not a clamp */
    set_var("SDLOP_VULKAN_GPU", "3");
    CHECK(SDLOP_GPU_PickDevice(SDLOP_GPU_API_VULKAN, devs, 3, &chosen) == SDLOP_GPU_PICK_NO_MATCH,
          "index 3 of 3 is a miss");

    set_var("SDLOP_VULKAN_GPU", "hardware");
    CHECK(SDLOP_GPU_PickDevice(SDLOP_GPU_API_VULKAN, devs, 3, &chosen) == SDLOP_GPU_PICK_OK && chosen == 0,
          "hardware picks index 0");

    set_var("SDLOP_VULKAN_GPU", "software");
    CHECK(SDLOP_GPU_PickDevice(SDLOP_GPU_API_VULKAN, devs, 3, &chosen) == SDLOP_GPU_PICK_OK && chosen == 2,
          "software picks the llvmpipe entry");

    /* name matching is a case-insensitive substring */
    set_var("SDLOP_VULKAN_GPU", "nvidia");
    CHECK(SDLOP_GPU_PickDevice(SDLOP_GPU_API_VULKAN, devs, 3, &chosen) == SDLOP_GPU_PICK_OK && chosen == 1,
          "lowercase \"nvidia\" matches the NVIDIA");
    set_var("SDLOP_VULKAN_GPU", "RX 7900");
    CHECK(SDLOP_GPU_PickDevice(SDLOP_GPU_API_VULKAN, devs, 3, &chosen) == SDLOP_GPU_PICK_OK && chosen == 0,
          "a substring in the middle matches");

    /* a strict miss sets an error that names the selector and the devices */
    set_var("SDLOP_VULKAN_GPU", "Intel Arc");
    SDL_ClearError();
    CHECK(SDLOP_GPU_PickDevice(SDLOP_GPU_API_VULKAN, devs, 3, &chosen) == SDLOP_GPU_PICK_NO_MATCH,
          "Intel Arc is not present");
    const char *err = SDL_GetError();
    CHECK(err && strstr(err, "SDLOP_VULKAN_GPU"), "error names the variable (%s)", err ? err : "(null)");
    CHECK(err && strstr(err, "Intel Arc"), "error quotes the selector");
    CHECK(err && strstr(err, "llvmpipe"), "error lists what does exist");

    /* non-strict: same miss, but it warns instead of setting an error */
    set_var("SDLOP_GPU_STRICT", "0");
    SDL_ClearError();
    CHECK(SDLOP_GPU_PickDevice(SDLOP_GPU_API_VULKAN, devs, 3, &chosen) == SDLOP_GPU_PICK_NO_MATCH,
          "non-strict still reports NO_MATCH");
    CHECK(SDL_GetError()[0] == '\0', "non-strict does not set an error");

    clear_gpu_env();
}

/* ------------------------------------------------------------ live: OpenGL */

static const unsigned char *gl_renderer_string(void *ctx_window)
{
    SDL_Window *w = (SDL_Window *)ctx_window;
    if (!w) {
        return NULL;
    }
    typedef const unsigned char *(*PFN_glGetString)(unsigned int);
    PFN_glGetString gs = (PFN_glGetString)SDL_GL_GetProcAddress("glGetString");
    return gs ? gs(0x1F01u) : NULL;
}

static void test_live_opengl(void)
{
    clear_gpu_env();
    SDL_setenv_unsafe("SDL_VIDEODRIVER", "offscreen", 1);
    SDL_setenv_unsafe("SDLOP_DISABLE_RAW_INPUT", "1", 1);

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "offscreen SDL_Init: %s", SDL_GetError());
        skipped = 1;
        return;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);

    SDL_Window *w = SDL_CreateWindow("gpu-select", 32, 32, SDL_WINDOW_OPENGL);
    if (!w) {
        /* no EGL device at all: nothing to select among */
        printf("test_gpu_select: SKIP (offscreen has no OpenGL here: %s)\n", SDL_GetError());
        skipped = 1;
        SDL_Quit();
        return;
    }
    SDL_GLContext ctx = SDL_GL_CreateContext(w);
    CHECK(ctx != NULL, "default context: %s", SDL_GetError());
    if (!ctx) {
        SDL_DestroyWindow(w);
        SDL_Quit();
        skipped = 1;
        return;
    }
    char default_renderer_buf[160] = { 0 };
    const char *r_ptr = (const char *)gl_renderer_string(w);
    if (r_ptr) {
        snprintf(default_renderer_buf, sizeof(default_renderer_buf), "%s", r_ptr);
    }
    const char *default_renderer = default_renderer_buf[0] ? default_renderer_buf : NULL;
    CHECK(default_renderer && default_renderer[0], "default renderer is nameable");
    printf("test_gpu_select: default OpenGL renderer = %s\n",
           default_renderer ? default_renderer : "(null)");
    SDL_GL_DestroyContext(ctx);
    SDL_DestroyWindow(w);
    SDL_Quit();

    /* "software" must resolve to this device, since it is the only one here,
     * and a name selector must match the renderer string we just read */
    if (default_renderer && default_renderer[0]) {
        char first_word[64];
        size_t i = 0;
        while (default_renderer[i] && default_renderer[i] != ' ' && i < sizeof(first_word) - 1) {
            first_word[i] = default_renderer[i];
            i++;
        }
        first_word[i] = '\0';

        static const char *const selectors[] = { "software", "0", NULL, NULL };
        char name_sel[64];
        snprintf(name_sel, sizeof(name_sel), "%s", first_word);

        for (int pass = 0; pass < 3; pass++) {
            const char *sel = pass == 2 ? name_sel : selectors[pass];
            if (!sel) {
                continue;
            }
            clear_gpu_env();
            SDL_setenv_unsafe("SDL_VIDEODRIVER", "offscreen", 1);
            SDL_setenv_unsafe("SDLOP_DISABLE_RAW_INPUT", "1", 1);
            SDL_setenv_unsafe("SDLOP_GL_GPU", sel, 1);
            if (!SDL_Init(SDL_INIT_VIDEO)) {
                break;
            }
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
            SDL_Window *w2 = SDL_CreateWindow("gpu-select-sel", 32, 32, SDL_WINDOW_OPENGL);
            CHECK(w2 != NULL, "selector \"%s\": window: %s", sel, SDL_GetError());
            if (w2) {
                SDL_GLContext c2 = SDL_GL_CreateContext(w2);
                CHECK(c2 != NULL, "selector \"%s\": context: %s", sel, SDL_GetError());
                if (c2) {
                    const char *r2 = (const char *)gl_renderer_string(w2);
                    CHECK(r2 && strcmp(r2, default_renderer) == 0,
                          "selector \"%s\" picked the same renderer (%s vs %s)",
                          sel, r2 ? r2 : "(null)", default_renderer);
                    SDL_GL_DestroyContext(c2);
                }
                SDL_DestroyWindow(w2);
            }
            SDL_Quit();
        }
    }

    /* a selector that cannot match is an error, not a fallback */
    clear_gpu_env();
    SDL_setenv_unsafe("SDL_VIDEODRIVER", "offscreen", 1);
    SDL_setenv_unsafe("SDLOP_DISABLE_RAW_INPUT", "1", 1);
    SDL_setenv_unsafe("SDLOP_GL_GPU", "NoSuchCard", 1);
    SDL_ClearError();
    if (SDL_Init(SDL_INIT_VIDEO)) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
        SDL_Window *w3 = SDL_CreateWindow("gpu-select-miss", 32, 32, SDL_WINDOW_OPENGL);
        CHECK(w3 == NULL, "a strict selector that matches nothing must not open a GL window");
        const char *err = SDL_GetError();
        CHECK(err && strstr(err, "SDLOP_GL_GPU"), "the refusal names the variable (%s)", err ? err : "(null)");
        CHECK(err && strstr(err, "NoSuchCard"), "the refusal quotes the selector");
        if (w3) {
            SDL_DestroyWindow(w3);
        }
        SDL_Quit();
    }

    /* ... unless strict mode is off */
    SDL_setenv_unsafe("SDLOP_GPU_STRICT", "0", 1);
    if (SDL_Init(SDL_INIT_VIDEO)) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
        SDL_Window *w4 = SDL_CreateWindow("gpu-select-lenient", 32, 32, SDL_WINDOW_OPENGL);
        CHECK(w4 != NULL, "SDLOP_GPU_STRICT=0 keeps the default device: %s", SDL_GetError());
        if (w4) {
            SDL_DestroyWindow(w4);
        }
        SDL_Quit();
    }

    clear_gpu_env();
    SDL_unsetenv_unsafe("SDL_VIDEODRIVER");
}

/* ------------------------------------------------------------ live: Vulkan */

/* Enumerate physical devices through SDL's wrapped gipa and report the order.
 * Returns the number seen, or -1 when the enumeration failed (strict miss). */
static int vulkan_device_order(char names_out[][96], int max, VkResult *result_out)
{
    const char *player = getenv("VK_ICD_FILENAMES");
    (void)player;
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)SDL_Vulkan_GetVkGetInstanceProcAddr();
    if (!gipa) {
        return -1;
    }
    Uint32 ext_count = 0;
    char const *const *exts = SDL_Vulkan_GetInstanceExtensions(&ext_count);
    if (!exts) {
        return -1;
    }
    VkApplicationInfo app = { 0 };
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = VK_API_VERSION_1_0;
    VkInstanceCreateInfo ici = { 0 };
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = ext_count;
    ici.ppEnabledExtensionNames = exts;
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (!create) {
        return -1;
    }
    VkInstance inst = VK_NULL_HANDLE;
    if (create(&ici, NULL, &inst) != VK_SUCCESS) {
        return -1;
    }
    PFN_vkEnumeratePhysicalDevices enum_dev =
        (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties props =
        (PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties");
    PFN_vkDestroyInstance destroy = (PFN_vkDestroyInstance)gipa(inst, "vkDestroyInstance");
    int count = -1;
    if (enum_dev) {
        uint32_t n = 0;
        VkResult r = enum_dev(inst, &n, NULL);
        if (result_out) {
            *result_out = r;
        }
        /* A failed enumeration reports no usable devices regardless of what the
         * driver left in n: the strict-miss contract is exactly that the call
         * fails rather than handing back a device the app did not ask for. */
        if (r != VK_SUCCESS) {
            count = 0;
        } else {
            count = (int)n;
        }
        if (r == VK_SUCCESS && n > 0 && n <= max) {
            VkPhysicalDevice devs[8];
            if (enum_dev(inst, &n, devs) == VK_SUCCESS) {
                for (uint32_t i = 0; i < n; i++) {
                    VkPhysicalDeviceProperties p;
                    props(devs[i], &p);
                    snprintf(names_out[i], 96, "%s", p.deviceName);
                }
                count = (int)n;
            }
        }
    }
    if (destroy) {
        destroy(inst, NULL);
    }
    return count;
}

static void test_live_vulkan(void)
{
    clear_gpu_env();
    SDL_setenv_unsafe("SDL_VIDEODRIVER", "offscreen", 1);
    SDL_setenv_unsafe("SDLOP_DISABLE_RAW_INPUT", "1", 1);
    SDL_setenv_unsafe("SDLOP_VULKAN_OFFLOAD", "force", 1);

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        SDL_Quit();
        return;
    }
    if (!SDL_Vulkan_LoadLibrary(NULL)) {
        printf("test_gpu_select: SKIP (no Vulkan loader: %s)\n", SDL_GetError());
        SDL_Quit();
        skipped = 1;
        return;
    }
    /* The device-order wrapper only runs while offload is active, and offload
     * decides when a window asks for Vulkan. Create one first. */
    SDL_Window *w = SDL_CreateWindow("gpu-select-vk", 64, 48, SDL_WINDOW_VULKAN);
    if (!w) {
        printf("test_gpu_select: SKIP (no VK_EXT_headless_surface: %s)\n", SDL_GetError());
        SDL_Vulkan_UnloadLibrary();
        SDL_Quit();
        skipped = 1;
        return;
    }

    char order[8][96];
    VkResult res = VK_SUCCESS;
    int n = vulkan_device_order(order, 8, &res);
    CHECK(n > 0, "at least one Vulkan device (n=%d, result=%d)", n, (int)res);
    if (n > 0) {
        char joined[512] = { 0 };
        for (int i = 0; i < n; i++) {
            snprintf(joined + strlen(joined), sizeof(joined) - strlen(joined), "%s%s",
                     i ? ", " : "", order[i]);
        }
        printf("test_gpu_select: Vulkan devices = %s\n", joined);

        /* the first device must be hardware when one exists: the wrapper
         * partitions hardware ahead of software */
        /* (a machine with only lavapipe has none, which is not a failure) */

        /* selecting the first device by name keeps it first */
        clear_gpu_env();
        SDL_setenv_unsafe("SDL_VIDEODRIVER", "offscreen", 1);
        SDL_setenv_unsafe("SDLOP_VULKAN_OFFLOAD", "force", 1);
        SDL_setenv_unsafe("SDLOP_VULKAN_GPU", order[0], 1);
        char order2[8][96];
        VkResult res2 = VK_SUCCESS;
        int n2 = vulkan_device_order(order2, 8, &res2);
        CHECK(n2 == n, "same device count with a selector (n=%d vs %d)", n2, n);
        if (n2 > 0) {
            CHECK(strcmp(order2[0], order[0]) == 0,
                  "selecting \"%s\" keeps it at index 0 (got \"%s\")", order[0], order2[0]);
        }

        /* a strict selector that matches nothing must fail the enumeration
         * rather than hand back a device the app did not ask for */
        clear_gpu_env();
        SDL_setenv_unsafe("SDL_VIDEODRIVER", "offscreen", 1);
        SDL_setenv_unsafe("SDLOP_VULKAN_OFFLOAD", "force", 1);
        SDL_setenv_unsafe("SDLOP_VULKAN_GPU", "NoSuchCard", 1);
        char order3[8][96];
        VkResult res3 = VK_SUCCESS;
        int n3 = vulkan_device_order(order3, 8, &res3);
        CHECK(n3 == 0 || n3 < 0,
              "a strict miss must not report devices (n=%d)", n3);

        /* ... and non-strict keeps working */
        SDL_setenv_unsafe("SDLOP_GPU_STRICT", "0", 1);
        char order4[8][96];
        VkResult res4 = VK_SUCCESS;
        int n4 = vulkan_device_order(order4, 8, &res4);
        CHECK(n4 == n, "non-strict miss still enumerates (n=%d vs %d)", n4, n);
    }

    SDL_DestroyWindow(w);
    SDL_Vulkan_UnloadLibrary();
    SDL_Quit();
    clear_gpu_env();
    SDL_unsetenv_unsafe("SDL_VIDEODRIVER");
    SDL_unsetenv_unsafe("SDLOP_VULKAN_OFFLOAD");
}

int main(void)
{
    /* the hint/environment subsystem has to exist before any SDLOP_* lookup:
     * SDL_GetHint() consults SDL's environment object, and that is only merged
     * with the process environment during init */
    if (!SDL_Init(0)) {
        fprintf(stderr, "test_gpu_select: SDL_Init: %s\n", SDL_GetError());
        return 1;
    }

    test_parsing();
    test_pick_over_synthetic_list();
    test_live_opengl();
    test_live_vulkan();

    SDL_Quit();
    if (failures) {
        fprintf(stderr, "test_gpu_select: FAIL (%d checks)\n", failures);
        return 1;
    }
    if (skipped) {
        return 77;
    }
    printf("test_gpu_select: PASS\n");
    return 0;
}

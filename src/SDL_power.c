/* SDLop - power/battery status (SDL_power.h). Split from SDL_misc.c
   at its section banners. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define SDL_MAIN_NOIMPL

#include "internal/sdlop_internal.h"
/* SDL_RegisterApp / SDL_UnregisterApp / SDL_GDKSuspendComplete are declared
 * under #if defined(SDL_PLATFORM_WINDOWS) in SDL_main.h, and without this
 * include their definitions here compile without a dllexport prototype, so
 * they drop out of the DLL's export list as soon as the build stops relying
 * on auto-export. SDL_MAIN_NOIMPL above keeps the header from emitting main. */
#include <SDL3/SDL_main.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
/* Win32 has no posix_spawn/dirent/unistd; the few places that need them
 * (SDL_OpenURL, the file dialogs) use ShellExecuteExW instead. */
#include <shellapi.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#endif

#if defined(SDLOP_WEB)
#include "video/web/sdlop_web_host.h"
#elif defined(__ANDROID__)
/* bionic has no <spawn.h> and no posix_spawn: Android apps do not fork and
 * exec helper programs, they send Intents. Everything below that shells out
 * (zenity message boxes, xdg-open, portal dialogs) is excluded on Android
 * instead of failing to compile - see the stubs further down. */
#elif !defined(_WIN32)
#include <spawn.h>
#include <sys/wait.h>
#ifdef __HAIKU__
#include <drivers/Drivers.h>
#include <sys/ioctl.h>
#endif
#ifdef __APPLE__
#include <crt_externs.h>
#define environ (*_NSGetEnviron())
#else
extern char **environ;
#endif
#endif

/* ------------------------------------------------------------------ */
/* Power                                                                */
/* ------------------------------------------------------------------ */

#if !defined(SDLOP_WEB) && !defined(_WIN32)
static bool read_power_file(const char *base, const char *node, const char *key, char *buf, size_t buflen)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s/%s", base, node, key);
    int fd = open(path, O_RDONLY | SDLOP_O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    ssize_t r = read(fd, buf, buflen - 1);
    close(fd);
    if (r < 0) {
        return false;
    }
    buf[r] = '\0';
    return true;
}

/* /sys/class/power_supply, exactly like SDL3's Linux backend (and
 * SDLOP_POWER_SUPPLY_PATH hint for tests on any POSIX target). */
static bool power_sys_class(SDL_PowerState *state, int *seconds, int *percent)
{
    const char *base = SDL_GetHint("SDLOP_POWER_SUPPLY_PATH"); /* tests */
    if (!base) {
#ifdef __linux__
        base = "/sys/class/power_supply";
#else
        return false;
#endif
    }
    DIR *dirp = opendir(base);
    if (!dirp) {
        return false;
    }
    *state = SDL_POWERSTATE_NO_BATTERY; /* assume we're just plugged in */
    *seconds = -1;
    *percent = -1;
    struct dirent *dent;
    while ((dent = readdir(dirp)) != NULL) {
        const char *name = dent->d_name;
        char str[64];
        SDL_PowerState st;
        int secs, pct;
        bool choose = false;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
            continue;
        } else if (!read_power_file(base, name, "type", str, sizeof(str))) {
            continue;
        } else if (strcasecmp(str, "Battery\n") != 0) {
            continue; /* not UPS and such */
        }
        if (read_power_file(base, name, "scope", str, sizeof(str)) && strcasecmp(str, "Device\n") == 0) {
            continue; /* a peripheral's own battery */
        }
        if (read_power_file(base, name, "present", str, sizeof(str)) && strcmp(str, "0\n") == 0) {
            st = SDL_POWERSTATE_NO_BATTERY;
        } else if (!read_power_file(base, name, "status", str, sizeof(str))) {
            st = SDL_POWERSTATE_UNKNOWN;
        } else if (strcasecmp(str, "Charging\n") == 0) {
            st = SDL_POWERSTATE_CHARGING;
        } else if (strcasecmp(str, "Discharging\n") == 0) {
            st = SDL_POWERSTATE_ON_BATTERY;
        } else if (strcasecmp(str, "Full\n") == 0 || strcasecmp(str, "Not charging\n") == 0) {
            st = SDL_POWERSTATE_CHARGED;
        } else {
            st = SDL_POWERSTATE_UNKNOWN;
        }
        if (!read_power_file(base, name, "capacity", str, sizeof(str))) {
            pct = -1;
        } else {
            pct = atoi(str);
            pct = pct > 100 ? 100 : pct;
        }
        if (read_power_file(base, name, "time_to_empty_now", str, sizeof(str))) {
            secs = atoi(str);
            secs = secs <= 0 ? -1 : secs;
        } else if (st == SDL_POWERSTATE_ON_BATTERY) {
            /* energy is Watt*hours and power is Watts */
            int energy = read_power_file(base, name, "energy_now", str, sizeof(str)) ? atoi(str) : -1;
            int power = read_power_file(base, name, "power_now", str, sizeof(str)) ? atoi(str) : -1;
            secs = (energy >= 0 && power > 0) ? (int)((3600LL * energy) / power) : -1;
        } else {
            secs = -1;
        }
        /* the battery with the most time left (else the highest percent) */
        if (secs < 0 && *seconds < 0) {
            if (pct < 0 && *percent < 0) {
                choose = true;
            } else if (pct > *percent) {
                choose = true;
            }
        } else if (secs > *seconds) {
            choose = true;
        }
        if (choose) {
            *seconds = secs;
            *percent = pct;
            *state = st;
        }
    }
    closedir(dirp);
    return true;
}
#ifdef __HAIKU__
/* Ported from SDL 3.4.20 (src/power/haiku/SDL_syspower.c), zlib license. */
static bool power_haiku(SDL_PowerState *state, int *seconds, int *percent)
{
    const int fd = open("/dev/misc/apm", O_RDONLY | SDLOP_O_CLOEXEC);
    bool need_details = false;
    uint16_t regs[6];
    uint8_t ac_status;
    uint8_t battery_status;
    uint8_t battery_flags;
    uint8_t battery_life;
    uint32_t battery_time;

    if (fd == -1) {
        return false;
    }
    SDLOP_EnsureCloexec(fd);

    SDL_zeroa(regs);
    regs[0] = 0x5300 + 10; /* APM_FUNC_OFFSET + APM_FUNC_GET_POWER_STATUS */
    regs[1] = 1;           /* APM_DEVICE_ALL */
    int rc = ioctl(fd, B_DEVICE_OP_CODES_END + 3, regs);
    close(fd);
    if (rc < 0) {
        return false;
    }

    ac_status = (uint8_t)(regs[1] >> 8);
    battery_status = (uint8_t)(regs[1] & 0xFF);
    battery_flags = (uint8_t)(regs[2] >> 8);
    battery_life = (uint8_t)(regs[2] & 0xFF);
    battery_time = (uint32_t)regs[3];

    if (battery_flags == 0x00) {
        battery_time = 0xFFFF;
        battery_flags = (battery_status == 0xFF) ? 0xFF : (uint8_t)(1u << battery_status);
    }
    if ((battery_time != 0xFFFF) && (battery_time & (1u << 15))) {
        battery_time = (battery_time & 0x7FFF) * 60;
    }

    if (battery_flags == 0xFF) {
        *state = SDL_POWERSTATE_UNKNOWN;
    } else if (battery_flags & (1u << 7)) {
        *state = SDL_POWERSTATE_NO_BATTERY;
    } else if (battery_flags & (1u << 3)) {
        *state = SDL_POWERSTATE_CHARGING;
        need_details = true;
    } else if (ac_status == 1) {
        *state = SDL_POWERSTATE_CHARGED;
        need_details = true;
    } else {
        *state = SDL_POWERSTATE_ON_BATTERY;
        need_details = true;
    }

    *percent = -1;
    *seconds = -1;
    if (need_details) {
        const int pct = (int)battery_life;
        const int secs = (int)battery_time;
        if (pct != 255) {
            *percent = (pct > 100) ? 100 : pct;
        }
        if (secs != 0xFFFF) {
            *seconds = secs;
        }
    }
    return true;
}
#endif /* __HAIKU__ */
#endif

SDL_PowerState SDL_GetPowerInfo(int *seconds, int *percent)
{
    int s_, p_;
    if (!seconds) {
        seconds = &s_;
    }
    if (!percent) {
        percent = &p_;
    }
#if defined(_WIN32)
    /* GetSystemPowerStatus covers battery/AC; Win32 has no time estimate that
     * SDL3 trusts, so seconds stays -1 like stock SDL's Windows backend. */
    SYSTEM_POWER_STATUS status;
    if (GetSystemPowerStatus(&status)) {
        *seconds = -1;
        *percent = status.BatteryLifePercent <= 100 ? (int)status.BatteryLifePercent : -1;
        if (status.ACLineStatus == 255) {
            return SDL_POWERSTATE_UNKNOWN;
        }
        if (status.BatteryFlag == 128) {
            return SDL_POWERSTATE_NO_BATTERY;
        }
        if (status.BatteryFlag == 255) {
            return SDL_POWERSTATE_UNKNOWN;
        }
        if (status.BatteryFlag & 8) {
            return SDL_POWERSTATE_CHARGING;
        }
        if (status.ACLineStatus == 1) {
            return SDL_POWERSTATE_CHARGED;
        }
        return SDL_POWERSTATE_ON_BATTERY;
    }
#elif defined(SDLOP_WEB)
    /* the runtime caches navigator.getBattery() at start-up; level < 0 means
     * the browser does not expose battery state (most desktops do not) */
    const double level = sdlop_host_battery_level();
    if (level >= 0.0) {
        *seconds = -1;
        *percent = (int)(level * 100.0);
        if (sdlop_host_battery_charging()) {
            return level >= 1.0 ? SDL_POWERSTATE_CHARGED : SDL_POWERSTATE_CHARGING;
        }
        return SDL_POWERSTATE_ON_BATTERY;
    }
#else
    SDL_PowerState state;
    if (power_sys_class(&state, seconds, percent)) {
        return state;
    }
#ifdef __HAIKU__
    if (power_haiku(&state, seconds, percent)) {
        return state;
    }
#endif
#endif
    *seconds = -1;
    *percent = -1;
    return SDL_POWERSTATE_UNKNOWN;
}

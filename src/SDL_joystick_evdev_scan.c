/* SDLop - Linux evdev joystick device discovery / hotplug scanning.
   Split from SDL_joystick_evdev.c. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "internal/sdlop_joystick_evdev_internal.h"

static bool device_known(const char *path, dev_t rdev)
{
    for (SDLOP_EvdevJoystick *d = devices; d; d = d->next) {
        if ((rdev && d->rdev == rdev) || strcmp(d->path, path) == 0) {
            return true;
        }
    }
    return false;
}

static bool rejected_matches(const SDLOP_RejectedDevice *r, const struct stat *st)
{
    return r->rdev == st->st_rdev && r->ino == st->st_ino &&
           r->ctime.tv_sec == st->st_ctim.tv_sec &&
           r->ctime.tv_nsec == st->st_ctim.tv_nsec;
}

static bool rejected_known(const char *path, const struct stat *st)
{
    for (SDLOP_RejectedDevice *r = rejected; r; r = r->next) {
        if (strcmp(r->path, path) == 0 && rejected_matches(r, st)) {
            return true;
        }
    }
    return false;
}

static void reject_device(const char *path, const struct stat *st)
{
    if (rejected_known(path, st)) {
        return;
    }
    SDLOP_RejectedDevice *r = (SDLOP_RejectedDevice *)SDL_calloc(1, sizeof(*r));
    if (!r) {
        return;
    }
    SDL_snprintf(r->path, sizeof(r->path), "%s", path);
    r->rdev = st->st_rdev;
    r->ino = st->st_ino;
    r->ctime = st->st_ctim;
    r->next = rejected;
    rejected = r;
}

static void prune_rejected_devices(void)
{
    for (SDLOP_RejectedDevice **link = &rejected; *link;) {
        SDLOP_RejectedDevice *r = *link;
        struct stat st;
        if (stat(r->path, &st) != 0 || !S_ISCHR(st.st_mode) || !rejected_matches(r, &st)) {
            *link = r->next;
            SDL_free(r);
        } else {
            link = &r->next;
        }
    }
}

void clear_rejected_devices(void)
{
    while (rejected) {
        SDLOP_RejectedDevice *r = rejected;
        rejected = r->next;
        SDL_free(r);
    }
}

static void forget_rejected_device(const char *path)
{
    for (SDLOP_RejectedDevice **link = &rejected; *link;) {
        SDLOP_RejectedDevice *r = *link;
        if (strcmp(r->path, path) == 0) {
            *link = r->next;
            SDL_free(r);
        } else {
            link = &r->next;
        }
    }
}

static bool is_event_node(const char *name)
{
    if (!name || strncmp(name, "event", 5) != 0 || name[5] < '0' || name[5] > '9') {
        return false;
    }
    for (const char *p = name + 5; *p; ++p) {
        if (*p < '0' || *p > '9') {
            return false;
        }
    }
    return true;
}

void remove_device(SDLOP_EvdevJoystick *dev)
{
    SDL_LockJoysticks();
    SDLOP_EvdevJoystick **link = &devices;
    while (*link && *link != dev) {
        link = &(*link)->next;
    }
    if (*link) {
        *link = dev->next;
    }
    SDL_UnlockJoysticks();

    SDL_Joystick *joystick = dev->joystick;
    if (joystick) {
        joystick->driverdata = NULL;
    }
    /* Stop and free any uploaded rumble effect before the descriptor goes.
     * Without this the kernel keeps the effect allocated for as long as the
     * device exists, and a rumble still playing when the joystick is closed
     * carries on. EVIOCRMFF is best effort: a dead node is the usual reason it
     * fails here, and there is nothing to report at teardown. */
    if (dev->fd >= 0) {
        if (dev->ff_effect_id >= 0) {
            struct input_event stop;
            SDL_zero(stop);
            stop.type = EV_FF;
            stop.code = (Uint16)dev->ff_effect_id;
            stop.value = 0;
            (void)write(dev->fd, &stop, sizeof(stop));
            (void)ioctl(dev->fd, EVIOCRMFF, (int)dev->ff_effect_id);
            dev->ff_effect_id = -1;
        }
        close(dev->fd);
    }
    SDL_free(dev);
    if (joystick) {
        SDLOP_JoystickRemoveDevice(joystick);
    }
}

static void remove_device_by_path(const char *path)
{
    for (SDLOP_EvdevJoystick *d = devices; d; d = d->next) {
        if (strcmp(d->path, path) == 0) {
            remove_device(d);
            return;
        }
    }
}

static void add_device(const char *path)
{
    struct stat st;
    dev_t rdev = 0;
    bool have_stat = (stat(path, &st) == 0 && S_ISCHR(st.st_mode));
    if (have_stat) {
        rdev = st.st_rdev;
    }
    if (suppressed_known(path)) {
        return; /* the hidraw backend owns this pad */
    }
    if (device_known(path, rdev)) {
        return;
    }
    if (have_stat && rejected_known(path, &st)) {
        return;
    }

    /* Read *and* write. Force feedback needs both: EVIOCSFF uploads an effect
     * and the EV_FF write starts or stops it, and the kernel rejects both on a
     * read-only descriptor with EBADF. Opening read-only was invisible until
     * rumble was implemented -- every rumble call failed at the write with
     * "Bad file descriptor", which reads like a device problem rather than a
     * descriptor one. Falls back to read-only for a node that cannot be
     * written (a device whose permissions are stricter than its parent), and
     * then reports no rumble instead of claiming it. */
    int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    bool fd_writable = true;
    if (fd < 0) {
        fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        fd_writable = false;
    }
    if (fd < 0) {
        return;
    }

    SDLop_JoystickDeviceDesc desc;
    char name[SDLOP_MAX_NAME];
    SDLop_JoystickAxisInfo axes[SDLOP_MAX_AXES];
    SDLop_JoystickHatInfo hats[SDLOP_MAX_HATS];
    Sint16 axes_initial[SDLOP_MAX_AXES];
    Uint16 buttons[SDLOP_MAX_BUTTONS];
    bool buttons_initial[SDLOP_MAX_BUTTONS];
    Uint8 hats_initial[SDLOP_MAX_HATS];
    int hat_min[SDLOP_MAX_HATS][2], hat_max[SDLOP_MAX_HATS][2];
    int num_axes = 0, num_buttons = 0, num_hats = 0;
    bool probed = probe_device(path, fd_writable, &desc, name, axes, axes_initial, &num_axes,
                               buttons, buttons_initial, &num_buttons,
                               hats, hats_initial, hat_min, hat_max, &num_hats, fd);
    if (!probed) {
        if (have_stat) {
            reject_device(path, &st);
        }
        close(fd);
        return;
    }

    SDLOP_EvdevJoystick *dev = (SDLOP_EvdevJoystick *)SDL_calloc(1, sizeof(*dev));
    if (!dev) {
        close(fd);
        return;
    }
    dev->fd = fd;
    dev->rdev = rdev;
    dev->ff_effect_id = -1;
    SDL_snprintf(dev->path, sizeof(dev->path), "%s", path);
    /* Per-pad identity, best effort: not every driver provides uniq or phys,
     * and an empty string is not an error. */
    if (ioctl(fd, EVIOCGUNIQ(sizeof(dev->uniq) - 1), dev->uniq) < 0) {
        dev->uniq[0] = '\0';
    }
    if (ioctl(fd, EVIOCGPHYS(sizeof(dev->phys) - 1), dev->phys) < 0) {
        dev->phys[0] = '\0';
    }
    for (int slot = 0; slot < 2; ++slot) {
        for (int a = 0; a < 3; ++a) {
            dev->sensor_res[slot][a] = slot == 0 ? SDLOP_EVDEV_ACCEL_RES_DEFAULT
                                                 : SDLOP_EVDEV_GYRO_RES_DEFAULT;
        }
    }
    for (int s2 = 0; s2 < desc.num_sensors; ++s2) {
        const int slot = desc.sensor_types[s2] == SDL_SENSOR_ACCEL ? 0 : 1;
        for (int a = 0; a < 3; ++a) {
            struct input_absinfo info;
            SDL_zero(info);
            /* ABS_X is 0, so there is no "unset" value to test against: all
             * three codes are always valid for a sensor we announced. */
            if (ioctl(fd, EVIOCGABS(desc.sensor_codes[s2][a]), &info) >= 0 && info.resolution > 0) {
                dev->sensor_res[slot][a] = (float)info.resolution;
            }
        }
    }
    for (int i = 0; i < num_hats; ++i) {
        dev->hat_min[i][0] = hat_min[i][0];
        dev->hat_max[i][0] = hat_max[i][0];
        dev->hat_min[i][1] = hat_min[i][1];
        dev->hat_max[i][1] = hat_max[i][1];
        dev->hat_raw[i][0] = hat_min[i][0];
        dev->hat_raw[i][1] = hat_min[i][1];
    }
    dev->joystick = SDLOP_JoystickAddDevice(&desc, dev);
    if (!dev->joystick) {
        close(fd);
        SDL_free(dev);
        return;
    }
    SDL_LockJoysticks();
    dev->next = devices;
    devices = dev;
    SDL_UnlockJoysticks();
}

void scan_devices(void)
{
    struct stat dir_st;
    bool have_dir_st = (stat("/dev/input", &dir_st) == 0);

    last_scan_ns = SDL_GetTicksNS();
    if (have_dir_st) {
        last_input_dir_mtime = dir_st.st_mtime;
    }

    /* Drop cached negative probes for nodes that vanished or were recreated. */
    prune_rejected_devices();

    /* Remove devices whose node disappeared. */
    for (SDLOP_EvdevJoystick *dev = devices; dev;) {
        SDLOP_EvdevJoystick *next = dev->next;
        struct stat st;
        if (stat(dev->path, &st) != 0 || (dev->rdev && st.st_rdev != dev->rdev)) {
            remove_device(dev);
        }
        dev = next;
    }

    DIR *dir = opendir("/dev/input");
    if (!dir) {
        return;
    }
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (!is_event_node(entry->d_name)) {
            continue;
        }
        char path[PATH_MAX];
        SDL_snprintf(path, sizeof(path), "/dev/input/%s", entry->d_name);
        add_device(path);
    }
    closedir(dir);
}

/* SDL3's fallback: only walk /dev/input again when the directory changed, and
 * never more often than the detection interval. Inotify makes this a safety
 * net rather than the primary hotplug mechanism. */
void maybe_scan_devices(void)
{
    Uint64 now = SDL_GetTicksNS();
    if (now - last_scan_ns < SDLOP_RESCAN_NS) {
        return;
    }
    struct stat st;
    if (stat("/dev/input", &st) == 0 && st.st_mtime == last_input_dir_mtime) {
        last_scan_ns = now;
        return;
    }
    scan_devices();
}

void init_inotify(void)
{
    inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (inotify_fd < 0) {
        return;
    }
    /* SDL3 also watches IN_ATTRIB: udev may change permissions after node
     * creation, which is exactly when a previously unreadable node becomes
     * openable. */
    if (inotify_add_watch(inotify_fd, "/dev/input",
                          IN_CREATE | IN_DELETE | IN_MOVE | IN_ATTRIB) < 0) {
        close(inotify_fd);
        inotify_fd = -1;
    }
}

void quit_inotify(void)
{
    if (inotify_fd >= 0) {
        close(inotify_fd);
        inotify_fd = -1;
    }
}

void drain_inotify(void)
{
    if (inotify_fd < 0) {
        return;
    }

    union
    {
        struct inotify_event event;
        char storage[4096];
    } buf;
    bool overflow = false;

    for (;;) {
        ssize_t bytes = read(inotify_fd, &buf, sizeof(buf));
        if (bytes <= 0) {
            break;
        }
        size_t remain = (size_t)bytes;
        char *p = buf.storage;
        while (remain >= sizeof(struct inotify_event)) {
            struct inotify_event *ev = (struct inotify_event *)p;
            size_t len = sizeof(struct inotify_event) + ev->len;
            if (len > remain) {
                break;
            }
            if (ev->mask & IN_Q_OVERFLOW) {
                overflow = true;
            } else if (ev->len > 0 && is_event_node(ev->name)) {
                char path[PATH_MAX];
                SDL_snprintf(path, sizeof(path), "/dev/input/%s", ev->name);
                if (ev->mask & (IN_CREATE | IN_MOVED_TO | IN_ATTRIB)) {
                    forget_rejected_device(path);
                    add_device(path);
                } else if (ev->mask & (IN_DELETE | IN_MOVED_FROM)) {
                    forget_rejected_device(path);
                    remove_device_by_path(path);
                }
            }
            p += len;
            remain -= len;
        }
    }
    if (overflow) {
        scan_devices();
    }
}

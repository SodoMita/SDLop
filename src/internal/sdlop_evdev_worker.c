/* SDLop - evdev worker thread, split from sdlop_evdev.c (SDL3 layout). Zlib license, see LICENSE. */

#include "internal/sdlop_evdev_internal.h"

/* ------------------------------------------------------------------ */
/* Worker thread                                                       */
/* ------------------------------------------------------------------ */

#ifndef SDLOP_THREADS_BACKEND
static void dispatch_callbacks(const SDLop_RawEvent *event)
{
    SDLOP_CallbackSet *set = atomic_load_explicit(&sdlop_evdev_raw.callbacks, memory_order_acquire);
    if (!set || set->count == 0) {
        return;
    }
    for (int i = 0; i < set->count; i++) {
        set->entries[i].cb(event, set->entries[i].userdata);
    }
}
#endif

/* Cold error path only: never change native publication/callback behavior.
 * Keep descriptors alive until join, so the main thread never races close/reuse. */
static void retire_device(SDLOP_RawDevice *dev)
{
    if (dev->fd < 0 || dev->dead_fd) { return; }
#ifndef SDLOP_THREADS_BACKEND
    (void)epoll_ctl(sdlop_evdev_raw.epoll_fd, EPOLL_CTL_DEL, dev->fd, NULL);
#endif
    dev->dead_fd = true;
    atomic_store_explicit(&dev->disconnected, true, memory_order_release);
}

/* Publish one already-read batch. Shared by the epoll worker and by the
 * optional per-device blocking-read threads. */
static void process_batch(SDLOP_RawDevice *dev, const struct input_event *batch, int count,
                          Uint64 mono_now, Uint64 rt_offset_ns, uint64_t *event_count)
{
    /* UINT64_MAX disables guessing without adding a clock-mode branch to each
     * event. Clock negotiation is per device. */
    const Uint64 device_rt_offset = dev->clock_monotonic ? UINT64_MAX : rt_offset_ns;
#ifdef SDLOP_THREADS_BACKEND
    if (SDLOP_PREDICT_FALSE(atomic_load_explicit(&dev->is_sensor, memory_order_acquire))) {
        for (int j = 0; j < count; ++j) {
            const struct input_event *ie = &batch[j];
            if (ie->type == EV_MSC && ie->code == MSC_SCAN) {
                continue;
            }
            sdlop_sensor_record(dev, ie);
        }
        return;
    }
    SDLop_RawEvent out[SDLOP_MAX_EVENTS_PER_READ];
    uint32_t n_out = 0;
    for (int j = 0; j < count; ++j) {
        const struct input_event *ie = &batch[j];
        if (ie->type == EV_MSC && ie->code == MSC_SCAN) {
            continue; /* redundant */
        }
        SDLop_RawEvent *ev2 = &out[n_out++];
        ev2->device = dev->index;
        ev2->type = ie->type;
        ev2->code = ie->code;
        ev2->value = ie->value;
        ev2->timestamp_ns = (Uint64)ie->input_event_sec * 1000000000ull + (Uint64)ie->input_event_usec * 1000ull;
        if (ev2->timestamp_ns > mono_now + 2000000000ull && ev2->timestamp_ns > device_rt_offset) {
            ev2->timestamp_ns -= device_rt_offset; /* realtime-stamped source */
        }
    }
    if (!n_out) {
        return;
    }
    /* Per-device lock-free SPSC bulk push: one release store per ring. */
    SDLOP_RingPushBatch(&dev->sdl_ring, out, n_out);
    SDLOP_RingPushBatch(&dev->poll_ring, out, n_out);
    SDLOP_CallbackSet *set = atomic_load_explicit(&sdlop_evdev_raw.callbacks, memory_order_acquire);
    if (SDLOP_PREDICT_FALSE(set && set->count > 0)) {
        for (uint32_t k = 0; k < n_out; ++k) {
            for (int c = 0; c < set->count; ++c) {
                set->entries[c].cb(&out[k], set->entries[c].userdata);
            }
            atomic_store_explicit(&dev->event_count, ++(*event_count), memory_order_relaxed);
        }
    } else {
        *event_count += n_out;
        atomic_store_explicit(&dev->event_count, *event_count, memory_order_relaxed);
    }
#else
    for (int j = 0; j < count; ++j) {
        const struct input_event *ie = &batch[j];
        if (ie->type == EV_MSC && ie->code == MSC_SCAN) {
            continue; /* redundant */
        }
        /* Sensor devices are handled entirely on the read thread. */
        if (SDLOP_PREDICT_FALSE(atomic_load_explicit(&dev->is_sensor, memory_order_acquire))) {
            sdlop_sensor_record(dev, ie);
            continue;
        }
        SDLop_RawEvent ev2;
        ev2.device = dev->index;
        ev2.type = ie->type;
        ev2.code = ie->code;
        ev2.value = ie->value;
        ev2.timestamp_ns = (Uint64)ie->input_event_sec * 1000000000ull + (Uint64)ie->input_event_usec * 1000ull;
        if (ev2.timestamp_ns > mono_now + 2000000000ull && ev2.timestamp_ns > device_rt_offset) {
            ev2.timestamp_ns -= device_rt_offset; /* realtime-stamped source */
        }

        SDLOP_RingPush(&sdlop_evdev_raw.sdl_ring, &ev2);
        SDLOP_RingPush(&sdlop_evdev_raw.poll_ring, &ev2);
        dispatch_callbacks(&ev2);
        atomic_store_explicit(&sdlop_evdev_raw.event_count, ++(*event_count), memory_order_relaxed);
    }
#endif
}

#ifndef SDLOP_THREADS_BACKEND
/* max_reads bounds a permanently readable source so it cannot starve other
 * devices or shutdown. */
static bool drain_device_events(SDLOP_RawDevice *dev, struct input_event *batch,
                                Uint64 mono_now, Uint64 rt_offset_ns, int max_reads)
{
    uint64_t event_count = 0;
#ifndef SDLOP_THREADS_BACKEND
    /* The single worker is the only writer until it joins, so it keeps the
     * counter in a register instead of doing RMW atomics per event. */
    event_count = atomic_load_explicit(&sdlop_evdev_raw.event_count, memory_order_relaxed);
#endif
    for (int reads = 0; reads < max_reads; ++reads) {
        ssize_t got = read(dev->fd, batch, SDLOP_MAX_EVENTS_PER_READ * sizeof(*batch));
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            bool empty = got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
            if (!empty) { retire_device(dev); }
            return empty;
        }
        int count = (int)(got / (ssize_t)sizeof(struct input_event));
        process_batch(dev, batch, count, mono_now, rt_offset_ns, &event_count);
    }
    return false;
}
#endif /* !SDLOP_THREADS_BACKEND */

#ifndef SDLOP_THREADS_BACKEND
 void *sdlop_evdev_worker_main(void *arg)
{
    (void)arg;

    /* The KMSDRM driver consumes its VT-switch signals via signalfd; block
     * them here as well so they are never delivered to (or default-acted on
     * by) this thread. They are published via sdlop.vt_signals before this
     * thread starts (video init runs before raw-input init). */
    if (sdlop.vt_signals[0] > 0 || sdlop.vt_signals[1] > 0) {
        sigset_t vt_mask;
        sigemptyset(&vt_mask);
        if (sdlop.vt_signals[0] > 0) {
            sigaddset(&vt_mask, sdlop.vt_signals[0]);
        }
        if (sdlop.vt_signals[1] > 0) {
            sigaddset(&vt_mask, sdlop.vt_signals[1]);
        }
        pthread_sigmask(SIG_BLOCK, &vt_mask, NULL);
    }
    struct epoll_event evs[SDLOP_MAX_EPOLL_EVENTS];
    struct input_event batch[SDLOP_MAX_EVENTS_PER_READ];

    /* Fallback for devices that rejected EVIOCSCLOCKID: preserve the old
     * realtime -> monotonic heuristic. Successfully negotiated devices
     * bypass it entirely. The offset is sampled only at worker startup. */
    Uint64 rt_offset_ns = 0;
    {
        struct timespec mono, real;
        clock_gettime(CLOCK_MONOTONIC, &mono);
        clock_gettime(CLOCK_REALTIME, &real);
        Uint64 m = (Uint64)mono.tv_sec * 1000000000ull + (Uint64)mono.tv_nsec;
        Uint64 r = (Uint64)real.tv_sec * 1000000000ull + (Uint64)real.tv_nsec;
        rt_offset_ns = r - m;
    }

    uint64_t published_sdl_dropped = 0, published_poll_dropped = 0;
    while (sdlop_evdev_raw.running) {
        int n = epoll_wait(sdlop_evdev_raw.epoll_fd, evs, SDLOP_MAX_EPOLL_EVENTS, -1);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        /* Only this thread writes head. Comparing publication snapshots
         * detects a successful push even if the consumer empties the ring
         * mid-batch. No extra operations on the per-event publication path. */
        uint64_t sdl_head_before = atomic_load_explicit(&sdlop_evdev_raw.sdl_ring.head, memory_order_relaxed);
        bool quit_requested = false, recovered = false;
        Uint64 mono_now = SDLOP_MonotonicNS();
        for (int i = 0; i < n; i++) {
            if (evs[i].data.u32 == 0xFFFFFFFFu) {
                uint64_t control;
                ssize_t result;
                do {
                    result = read(sdlop_evdev_raw.control_fd, &control, sizeof(control));
                } while (result < 0 && errno == EINTR);
                if (!sdlop_evdev_raw.running) {
                    quit_requested = true;
                    break;
                }
                if (control == SDLOP_CONTROL_RESCAN) {
                    /* Worker-owned re-scan: main must not touch the device
                     * array while this thread can read it. */
                    (void)sdlop_evdev_open_input_devices(true);
                    atomic_store_explicit(&sdlop_evdev_raw.sensor_rescan_request, false, memory_order_release);
                }
                continue;
            }
            if (evs[i].data.u32 == 0xFFFFFFFEu) {
                /* evdev hotplug (inotify on /dev/input): drain the events and
                 * additive re-scan for newly appeared devices. */
                char inbuf[4096] __attribute__((aligned(8)));
                while (read(sdlop_evdev_raw.hotplug_fd, inbuf, sizeof(inbuf)) > 0) { }
                (void)sdlop_evdev_open_input_devices(sdlop_evdev_raw.sensors_on);
                recovered = true;
                continue;
            }
            SDLOP_RawDevice *dev = &sdlop_evdev_raw.devices[evs[i].data.u32];
            if (!dev->dead_fd) {
                bool drained = drain_device_events(dev, batch, mono_now, rt_offset_ns, SDLOP_MAX_READS_PER_DEVICE);
                if (drained && (evs[i].events & (EPOLLHUP | EPOLLERR))) { retire_device(dev); }
                recovered |= dev->dead_fd; /* wake even when no native record arrived */
            }
        }
        unsigned int requests = atomic_load_explicit(&sdlop_evdev_raw.resync_requests, memory_order_acquire);
        if (requests && !quit_requested && sdlop_evdev_raw.running) {
            requests = atomic_exchange_explicit(&sdlop_evdev_raw.resync_requests, 0, memory_order_acquire);
            for (int i = 0; i < sdlop_evdev_raw.num_devices; i++) {
                if (!(requests & (1u << i))) {
                    continue;
                }
                SDLOP_RawDevice *dev = &sdlop_evdev_raw.devices[i];
                if (dev->dead_fd) { continue; } /* main handles terminal state */
                bool drained = drain_device_events(dev, batch, SDLOP_MonotonicNS(), rt_offset_ns, SDLOP_MAX_READS_PER_DEVICE);
                if (dev->dead_fd) { recovered = true; continue; }
                memset(dev->snapshot_keys, 0, sizeof(dev->snapshot_keys));
                int result = -1;
                if (drained) {
                    do {
                        result = ioctl(dev->fd, EVIOCGKEY(sizeof(dev->snapshot_keys)), dev->snapshot_keys);
                    } while (result < 0 && errno == EINTR);
                }
                if (result >= 0 && dev->has_abs) {
                    for (int axis = 0; axis < 2; axis++) {
                        int queried;
                        do {
                            queried = ioctl(dev->fd, EVIOCGABS(ABS_X + axis), &dev->snapshot_abs[axis]);
                        } while (queried < 0 && errno == EINTR);
                        if (queried < 0 || dev->snapshot_abs[axis].maximum <= dev->snapshot_abs[axis].minimum) {
                            result = -1;
                        }
                    }
                }
                dev->snapshot_ok = result >= 0;
                dev->snapshot_boundary = atomic_load_explicit(&sdlop_evdev_raw.sdl_ring.head, memory_order_relaxed);
                dev->snapshot_dropped = atomic_load_explicit(&sdlop_evdev_raw.sdl_ring.dropped, memory_order_relaxed);
                atomic_store_explicit(&dev->snapshot_ready, true, memory_order_release);
                recovered = true;
            }
        }
        /* Publish only changed counters at batch boundaries. Unconditional
         * zero stores would invalidate the consumer's cache on every pump. */
        if (atomic_load_explicit(&sdlop_evdev_raw.sdl_ring.dropped, memory_order_relaxed) != published_sdl_dropped) {
            published_sdl_dropped = atomic_load_explicit(&sdlop_evdev_raw.sdl_ring.dropped, memory_order_relaxed);
            atomic_store_explicit(&sdlop_evdev_raw.sdl_dropped, published_sdl_dropped, memory_order_release);
        }
        if (atomic_load_explicit(&sdlop_evdev_raw.poll_ring.dropped, memory_order_relaxed) != published_poll_dropped) {
            published_poll_dropped = atomic_load_explicit(&sdlop_evdev_raw.poll_ring.dropped, memory_order_relaxed);
            atomic_store_explicit(&sdlop_evdev_raw.poll_dropped, published_poll_dropped, memory_order_relaxed);
        }
        if (((atomic_load_explicit(&sdlop_evdev_raw.sdl_ring.head, memory_order_relaxed) != sdl_head_before &&
              !SDLOP_RingEmpty(&sdlop_evdev_raw.sdl_ring)) || recovered) && sdlop.wake_fd >= 0) {
            /* Notify after successful publication regardless of the INITIAL
             * empty state. If already empty now, the consumer has consumed
             * all published records and has no pending raw work to wake for.
             * This avoids unnecessary syscalls while actively polling.
             * EAGAIN means the eventfd is already readable; retry EINTR. */
            uint64_t one = 1;
            ssize_t result;
            do {
                result = write(sdlop.wake_fd, &one, sizeof(one));
            } while (result < 0 && errno == EINTR);
        }
        if (quit_requested || !sdlop_evdev_raw.running) {
            break;
        }
    }
    return NULL;
}
#else /* SDLOP_THREADS_BACKEND */

/* Optional backend: one thread per device doing a plain blocking read() -
 * no epoll, no poll, no per-device wake fd. Shutdown is owned by a supervisor
 * thread that cancels the readers; snapshot queries run on the main thread,
 * so readers never need interruption for control traffic. Each reader
 * publishes only to its own SPSC rings; readers do not serialize with each
 * other on the event path. */
 void sdlop_evdev_device_snapshot(SDLOP_RawDevice *dev)
{
    if (dev->dead_fd) { return; }
    memset(dev->snapshot_keys, 0, sizeof(dev->snapshot_keys));
    int result = -1;
    do {
        result = ioctl(dev->fd, EVIOCGKEY(sizeof(dev->snapshot_keys)), dev->snapshot_keys);
    } while (result < 0 && errno == EINTR);
    if (result >= 0 && dev->has_abs) {
        for (int axis = 0; axis < 2; ++axis) {
            int queried;
            do {
                queried = ioctl(dev->fd, EVIOCGABS(ABS_X + axis), &dev->snapshot_abs[axis]);
            } while (queried < 0 && errno == EINTR);
            if (queried < 0 || dev->snapshot_abs[axis].maximum <= dev->snapshot_abs[axis].minimum) {
                result = -1;
            }
        }
    }
    dev->snapshot_ok = result >= 0;
    dev->snapshot_boundary = atomic_load_explicit(&dev->sdl_ring.head, memory_order_acquire);
    dev->snapshot_dropped = atomic_load_explicit(&dev->sdl_ring.dropped, memory_order_relaxed);
    atomic_store_explicit(&dev->snapshot_ready, true, memory_order_release);
    atomic_fetch_and_explicit(&sdlop_evdev_raw.resync_requests, ~(1u << dev->index), memory_order_relaxed);
    if (sdlop.wake_fd >= 0) {
        uint64_t one = 1;
        ssize_t r;
        do { r = write(sdlop.wake_fd, &one, sizeof(one)); } while (r < 0 && errno == EINTR);
    }
}

 void *sdlop_evdev_device_thread_main(void *arg)
{
    int index = (int)(intptr_t)arg;
    SDLOP_RawDevice *dev = &sdlop_evdev_raw.devices[index];
    struct input_event batch[SDLOP_MAX_EVENTS_PER_READ];
    uint64_t published_sdl_dropped = 0, published_poll_dropped = 0;
    uint64_t event_count = 0;
    const unsigned int dev_bit = 1u << dev->index;

    if (sdlop.vt_signals[0] > 0 || sdlop.vt_signals[1] > 0) {
        sigset_t vt_mask;
        sigemptyset(&vt_mask);
        if (sdlop.vt_signals[0] > 0) sigaddset(&vt_mask, sdlop.vt_signals[0]);
        if (sdlop.vt_signals[1] > 0) sigaddset(&vt_mask, sdlop.vt_signals[1]);
        pthread_sigmask(SIG_BLOCK, &vt_mask, NULL);
    }

    while (atomic_load_explicit(&sdlop_evdev_raw.running, memory_order_acquire)) {
        ssize_t got;
        /* Cancellation is enabled only while blocked in read(): the
         * supervisor can always stop us, but no publication is interrupted. */
        pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
        got = read(dev->fd, batch, sizeof(batch));
        pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);

        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) {
            retire_device(dev);
            if (sdlop.wake_fd >= 0) {
                uint64_t one = 1;
                ssize_t r;
                do { r = write(sdlop.wake_fd, &one, sizeof(one)); } while (r < 0 && errno == EINTR);
            }
            break;
        }
        uint64_t sdl_head_before = atomic_load_explicit(&dev->sdl_ring.head, memory_order_relaxed);
        uint64_t poll_head_before = atomic_load_explicit(&dev->poll_ring.head, memory_order_relaxed);
        int count = (int)(got / (ssize_t)sizeof(struct input_event));
        Uint64 mono_now = dev->clock_monotonic ? 0 : SDLOP_MonotonicNS();
        process_batch(dev, batch, count, mono_now, sdlop_evdev_raw.rt_offset_ns, &event_count);

        uint64_t sdl_dropped = atomic_load_explicit(&dev->sdl_ring.dropped, memory_order_relaxed);
        if (sdl_dropped != published_sdl_dropped) {
            published_sdl_dropped = sdl_dropped;
            atomic_store_explicit(&dev->sdl_dropped, published_sdl_dropped, memory_order_release);
        }
        uint64_t poll_dropped = atomic_load_explicit(&dev->poll_ring.dropped, memory_order_relaxed);
        if (poll_dropped != published_poll_dropped) {
            published_poll_dropped = poll_dropped;
            atomic_store_explicit(&dev->poll_dropped, published_poll_dropped, memory_order_relaxed);
        }
        bool sdl_pushed = atomic_load_explicit(&dev->sdl_ring.head, memory_order_relaxed) != sdl_head_before;
        bool poll_pushed = atomic_load_explicit(&dev->poll_ring.head, memory_order_relaxed) != poll_head_before;
        if (sdl_pushed) {
            atomic_fetch_or_explicit(&sdlop_evdev_raw.sdl_dirty_mask, dev_bit, memory_order_release);
        }
        if (poll_pushed) {
            atomic_fetch_or_explicit(&sdlop_evdev_raw.poll_dirty_mask, dev_bit, memory_order_release);
        }
        if (sdl_pushed && !SDLOP_RingEmpty(&dev->sdl_ring) && sdlop.wake_fd >= 0) {
            uint64_t one = 1;
            ssize_t r;
            do { r = write(sdlop.wake_fd, &one, sizeof(one)); } while (r < 0 && errno == EINTR);
        }
    }
    return NULL;
}

/* Waits for the shutdown token, then cancels and joins every reader. Keeps
 * control traffic out of the blocking-read threads entirely. */
 void *sdlop_evdev_supervisor_main(void *arg)
{
    (void)arg;
    uint64_t token;
    ssize_t r;
    do { r = read(sdlop_evdev_raw.supervisor_fd, &token, sizeof(token)); } while (r < 0 && errno == EINTR);
    for (int i = 0; i < sdlop_evdev_raw.num_devices; ++i) {
        if (sdlop_evdev_raw.devices[i].thread_started) pthread_cancel(sdlop_evdev_raw.devices[i].thread);
    }
    for (int i = 0; i < sdlop_evdev_raw.num_devices; ++i) {
        if (sdlop_evdev_raw.devices[i].thread_started) {
            pthread_join(sdlop_evdev_raw.devices[i].thread, NULL);
            sdlop_evdev_raw.devices[i].thread_started = false;
        }
    }
    return NULL;
}
#endif /* SDLOP_THREADS_BACKEND */


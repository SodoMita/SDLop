/* SDLop - evdev input worker internals, shared by the split TUs. Zlib license, see LICENSE. */

#ifndef sdlop_evdev_internal_h_
#define sdlop_evdev_internal_h_

#include "internal/sdlop_internal.h"
#include "internal/sdlop_ring.h"
#include "internal/scancode_evdev.h"

#include <SDL3/SDL_sensor.h>

#define SDLOP_EV_SENSOR 0xFFFD
#define SDLOP_CONTROL_RESCAN 2

#if defined(__GNUC__) || defined(__clang__)
#define SDLOP_PREDICT_FALSE(x) __builtin_expect(!!(x), 0)
#else
#define SDLOP_PREDICT_FALSE(x) (x)
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <linux/vt.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define SDLOP_MAX_DEVICES     32
#define SDLOP_MAX_EPOLL_EVENTS 16
#define SDLOP_SDL_RING_SIZE   32768
#define SDLOP_POLL_RING_SIZE  32768
#define SDLOP_MAX_CALLBACKS   8
#define SDLOP_MAX_EVENTS_PER_READ 64
#define SDLOP_MAX_READS_PER_DEVICE 32
#define SDLOP_KEY_WORDS (KEY_MAX / (8 * sizeof(unsigned long)) + 1)

typedef struct SDLOP_RawDevice
{
    _Alignas(SDLOP_CACHELINE) int fd;
    Uint32 index;
    bool is_keyboard;
    bool is_pointer;
    bool clock_monotonic; /* EVIOCSCLOCKID succeeded for this fd */
    bool has_abs;
    _Atomic bool is_sensor; /* published before epoll_ctl ADD; worker acquires */
    SDL_SensorType sensor_type;
    int sensor_non_portable;  /* -1 when unknown */
    int sensor_axis_base;     /* ABS_X (accel) or ABS_RX (gyro): axis code 0 */
    int sensor_axes;          /* bitmask relative to sensor_axis_base */
    int sensor_axis_count;
    char *sensor_name;        /* main-owned, worker never touches */
    float sensor_accum[6];    /* worker-only: current report accumulation */
    float sensor_data[16];    /* worker writes, main reads after ring acquire */
    Uint64 sensor_timestamp_ns;
    _Atomic SDL_SensorID sensor_instance_id; /* main assigns, worker reads */
    dev_t devnum;             /* st_rdev; duplicate skip on re-scan */
    bool wheel_highres_x, wheel_highres_y; /* immutable capabilities */
    bool dead_fd; /* worker only; fd kept open until join */
    atomic_bool disconnected; /* worker release -> main acquire */
#ifdef SDLOP_THREADS_BACKEND
    pthread_t thread;
    bool thread_started;
    /* Per-device lock-free SPSC rings: sole writer is this device's read
     * thread, sole reader is the main thread. Zero mutexes on the hot path. */
    SDLop_RawEvent *sdl_ring_storage;
    SDLop_RawEvent *poll_ring_storage;
    SDLOP_Ring sdl_ring;
    SDLOP_Ring poll_ring;
    _Alignas(SDLOP_CACHELINE) atomic_uint_least64_t event_count;
    _Alignas(SDLOP_CACHELINE) atomic_uint_least64_t sdl_dropped;
    _Alignas(SDLOP_CACHELINE) atomic_uint_least64_t poll_dropped;
    uint64_t observed_dropped; /* main thread only */
#endif

    /* Main-thread SDL adapter state (never touched by the worker). */
    unsigned long keys[SDLOP_KEY_WORDS];
    float hi_res_x, hi_res_y;
    SDL_Window *wheel_focus; /* owner of a partial SDL wheel frame */
    bool removal_done; /* main-thread state release completed */
    int abs_min[2], abs_max[2];
    int abs_range[2]; /* abs_max - abs_min, kept for the abs_motion scaling */
    bool touch_is_left; /* BTN_TOUCH with no BTN_LEFT is this device's left button */
    bool abs_recovered;
    bool syncing, wait_report, requested;
    Uint64 retry_ns;
    unsigned int sync_code;
    uint64_t sync_generation, request_generation;

    /* Worker writes only after a request, then release-publishes ready.
     * Main does not request again until it has finished reading the snapshot.
     * The boundary is the SDL ring head after draining/querying this fd. */
    atomic_bool snapshot_ready;
    bool snapshot_ok;
    unsigned long snapshot_keys[SDLOP_KEY_WORDS];
    struct input_absinfo snapshot_abs[2];
    uint64_t snapshot_boundary, snapshot_dropped;
} SDLOP_RawDevice;

typedef struct SDLOP_CallbackSet
{
    int count;
    struct {
        SDLop_RawEventCallback cb;
        void *userdata;
    } entries[SDLOP_MAX_CALLBACKS];
    /* Immutable ownership chain. The worker never traverses it; reclaim all
     * published versions only after it has joined, without per-event epochs. */
    struct SDLOP_CallbackSet *previous;
} SDLOP_CallbackSet;

typedef struct SDLOP_RawState
{
    _Atomic bool running; /* worker loop flag: written by main, read by worker */
    pthread_t thread;
    int epoll_fd;
    int control_fd; /* shutdown and slow-path state-query requests */
    int hotplug_fd; /* inotify on /dev/input; -1 if unavailable */
    SDLOP_RawDevice devices[SDLOP_MAX_DEVICES];
    int num_devices;
    bool have_keyboard;
    bool have_pointer;
    bool sensors_on; /* main-thread: SDL_INIT_SENSOR requested the sensor source */
    /* Hot re-scan is performed by the worker itself (see SDLOP_RawInputAddSensors)
     * so main never mutates the device array under the worker's feet. */
    _Atomic bool sensor_rescan_request;
    bool fallback_pending, source_lost; /* main-thread only, all-or-nothing */
    Uint16 alias_head[SDL_SCANCODE_COUNT], alias_next[SDLOP_EVDEV_KEY_MAX + 1];
    Uint16 delivered_code[SDL_SCANCODE_COUNT]; /* native code owning logical down */
    bool winsys; /* started for X11/Wayland: the only SDL input source there */

#ifndef SDLOP_THREADS_BACKEND
    /* rings: single producer (worker), single consumer (main thread) */
    _Alignas(SDLOP_CACHELINE) SDLop_RawEvent sdl_ring_storage[SDLOP_SDL_RING_SIZE];
    SDLOP_Ring sdl_ring;
    _Alignas(SDLOP_CACHELINE) SDLop_RawEvent poll_ring_storage[SDLOP_POLL_RING_SIZE];
    SDLOP_Ring poll_ring;

    _Alignas(SDLOP_CACHELINE) atomic_uint_least64_t event_count;
    /* Drop snapshots change only after a lossy batch. Keep these separately
     * cached from the per-event count and from main-thread recovery state. */
    _Alignas(SDLOP_CACHELINE) atomic_uint_least64_t sdl_dropped, poll_dropped;
    _Alignas(SDLOP_CACHELINE) uint64_t observed_dropped; /* main thread */
#endif
    _Alignas(SDLOP_CACHELINE) atomic_uint resync_requests; /* main -> worker */
    bool have_sync; /* main-thread slow path active */

    /* callbacks (RCU-style snapshot pointer swap) */
    _Alignas(SDLOP_CACHELINE) _Atomic(SDLOP_CallbackSet *) callbacks;
    pthread_mutex_t cb_mutex;
#ifdef SDLOP_THREADS_BACKEND
    /* Atomic dirty bitmasks (bit i => devices[i] has unread ring records).
     * Producers set their bit with release; consumer exchanges to 0 with acquire. */
    _Alignas(SDLOP_CACHELINE) atomic_uint sdl_dirty_mask;
    _Alignas(SDLOP_CACHELINE) atomic_uint poll_dirty_mask;
    Uint64 rt_offset_ns; /* sampled once at init, shared by device threads */
    int supervisor_fd;   /* shutdown token for the supervisor thread */
    pthread_t supervisor_thread;
    bool supervisor_started;
    /* Preserved across SDLOP_RawInputQuit() so SDLop_GetRawEventCount(),
     * SDLop_GetRawInputStats(), and unread SDLop_PollRawEvents() survive quit. */
    Uint64 final_event_count;
    Uint64 final_sdl_dropped;
    Uint64 final_poll_dropped;
    SDLop_RawEvent *quit_poll_buf;
    int quit_poll_head;
    int quit_poll_count;
#endif
} SDLOP_RawState;

extern SDLOP_RawState sdlop_evdev_raw;

typedef struct SDLOP_ChordState
{
    bool kb_owns_off;        /* the console keyboard is in K_OFF because of us */
    int vt_fd;               /* console the chord applies to, or -1 */
    unsigned int modifiers; /* left/right Ctrl and Alt bits */
    Uint16 fn_swallowed;     /* consumed Fn code; swallow its release too */
} SDLOP_ChordState;

extern SDLOP_ChordState sdlop_evdev_chord;

typedef struct SDLop_SensorCallbackSet
{
    struct SDLop_SensorCallbackSet *previous; /* RCU: reclaimed only after worker join */
    int count;
    struct
    {
        SDL_SensorID id; /* 0 = all sensors */
        SDLop_SensorCallback cb;
        void *userdata;
    } entries[4];
} SDLop_SensorCallbackSet;

typedef struct
{
    int cur[2];  /* latest raw X/Y */
    int last[2]; /* raw X/Y of the last motion sent */
    bool has_cur[2];
    bool has_last;
    bool dirty;
} SDLOP_AbsState;

/* Shared between the split TUs. */
extern SDLOP_AbsState sdlop_evdev_abs_state[SDLOP_MAX_DEVICES];
bool sdlop_evdev_raw_input_init(bool sensors_on);
bool sdlop_evdev_raw_input_wanted(bool winsys, bool sensors_on);
bool sdlop_evdev_test_bit(const unsigned long *bits, unsigned int bit);
extern SDLop_SensorCallbackSet * _Atomic sdlop_sensor_callbacks;
extern pthread_mutex_t sdlop_sensor_cb_mutex;
int sdlop_evdev_open_input_devices(bool sensors_on);
bool sdlop_evdev_spawn_device_thread(int index);
void *sdlop_evdev_device_thread_main(void *arg);
void *sdlop_evdev_supervisor_main(void *arg);
void *sdlop_evdev_worker_main(void *arg);
void sdlop_evdev_device_snapshot(SDLOP_RawDevice *dev);
void sdlop_pump_sensor(const SDLop_RawEvent *ev);
void sdlop_sensor_record(SDLOP_RawDevice *dev, const struct input_event *ie);

#endif /* sdlop_evdev_internal_h_ */

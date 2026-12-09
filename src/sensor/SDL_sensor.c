/*
  SDLop - sensor subsystem core.

  Adapted from SDL 3.4.20 src/sensor/SDL_sensor.c (C) Sam Lantinga, zlib
  license. Differences from upstream, on purpose:

  - No mutex. SDLop delivers events on the main thread (see SDL_pen.c:
    "Single-threaded ... so no lock"); the evdev worker never touches the
    SDL_Sensor list or sensor->data - it writes raw device slots
    (sdlop_evdev.c owns those) and publishes readings through the existing
    lock-free SPSC ring that SDL_PumpEvents() already drains. The main thread
    is the only reader of the list and the only writer of sensor->data, so
    there is nothing to lock. The upstream SDL_LockSensors/SDL_GUARDED_BY
    machinery is gone.
  - The driver table is evdev (Linux, a thin read-only view of the raw input
    worker's already-open sensor devices) + the web backend (the page's
    DeviceMotionEvent, via the sdlop_web host ABI) + the stock dummy backend
    (everywhere, including Linux when /dev/input is not readable, and the web
    when the browser has no motion API). Stock SDL3 ships no Linux sensor
    driver at all, so this is strictly more.
  - SDL_GetSensorDataRate does not exist in SDL 3.4.20; not implemented.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "internal/sdlop_internal.h"

#include <SDL3/SDL_mutex.h>
#include <SDL3/SDL_sensor.h>

#define SDLOP_SENSOR_MAGIC 0x20261129

/* ------------------------------------------------------------------ */
/* Types                                                               */
/* ------------------------------------------------------------------ */

typedef struct SDL_SensorDriver
{
    bool (*Init)(void);
    int (*GetCount)(void);
    void (*Detect)(void);
    const char *(*GetDeviceName)(int device_index);
    SDL_SensorType (*GetDeviceType)(int device_index);
    int (*GetDeviceNonPortableType)(int device_index);
    SDL_SensorID (*GetDeviceInstanceID)(int device_index);
    bool (*Open)(struct SDL_Sensor *sensor, int device_index);
    void (*Update)(struct SDL_Sensor *sensor);
    void (*Close)(struct SDL_Sensor *sensor);
    void (*Quit)(void);
} SDL_SensorDriver;

struct SDL_Sensor
{
    SDL_SensorID instance_id;   /* list key, monotonically increasing, > 0 */
    char *name;                 /* sensor name - system dependent */
    SDL_SensorType type;        /* type of the sensor */
    int non_portable_type;      /* platform dependent type of the sensor */
    float data[16];             /* current state (main-thread copy) */
    SDL_SensorDriver *driver;
    int device_index;           /* index into the evdev worker slots, -1 if none */
    SDL_PropertiesID props;
    int ref_count;              /* reference count for multiple opens */
    struct SDL_Sensor *next;    /* pointer to next sensor we have allocated */
};

/* ------------------------------------------------------------------ */
/* The dummy backend (stock SDL3 logic, verbatim)                      */
/* ------------------------------------------------------------------ */

static bool SDL_DUMMY_SensorInit(void) { return true; }
static int SDL_DUMMY_SensorGetCount(void) { return 0; }
static void SDL_DUMMY_SensorDetect(void) {}
static const char *SDL_DUMMY_SensorGetDeviceName(int device_index) { (void)device_index; return NULL; }
static SDL_SensorType SDL_DUMMY_SensorGetDeviceType(int device_index) { (void)device_index; return SDL_SENSOR_INVALID; }
static int SDL_DUMMY_SensorGetDeviceNonPortableType(int device_index) { (void)device_index; return -1; }
static SDL_SensorID SDL_DUMMY_SensorGetDeviceInstanceID(int device_index) { (void)device_index; return 0; }
static bool SDL_DUMMY_SensorOpen(struct SDL_Sensor *sensor, int device_index)
{
    (void)sensor; (void)device_index;
    return SDL_Unsupported();
}
static void SDL_DUMMY_SensorUpdate(struct SDL_Sensor *sensor) { (void)sensor; }
static void SDL_DUMMY_SensorClose(struct SDL_Sensor *sensor) { (void)sensor; }
static void SDL_DUMMY_SensorQuit(void) {}

static SDL_SensorDriver SDL_DUMMY_SensorDriver = {
    SDL_DUMMY_SensorInit,
    SDL_DUMMY_SensorGetCount,
    SDL_DUMMY_SensorDetect,
    SDL_DUMMY_SensorGetDeviceName,
    SDL_DUMMY_SensorGetDeviceType,
    SDL_DUMMY_SensorGetDeviceNonPortableType,
    SDL_DUMMY_SensorGetDeviceInstanceID,
    SDL_DUMMY_SensorOpen,
    SDL_DUMMY_SensorUpdate,
    SDL_DUMMY_SensorClose,
    SDL_DUMMY_SensorQuit,
};

/* ------------------------------------------------------------------ */
/* The evdev backend: a read-only view of the raw input worker's       */
/* already-open sensor devices (sdlop_evdev.c owns classification,     */
/* opening and reading). Main thread only.                             */
/* ------------------------------------------------------------------ */

#ifdef __linux__

static bool SDL_EVDEV_SensorInit(void) { return true; }
static int SDL_EVDEV_SensorGetCount(void) { return SDLOP_EvdevSensorCount(); }
static void SDL_EVDEV_SensorDetect(void) {}
static const char *SDL_EVDEV_SensorGetDeviceName(int device_index) { return SDLOP_EvdevSensorName(device_index); }
static SDL_SensorType SDL_EVDEV_SensorGetDeviceType(int device_index) { return SDLOP_EvdevSensorType(device_index); }
static int SDL_EVDEV_SensorGetDeviceNonPortableType(int device_index) { return SDLOP_EvdevSensorNonPortableType(device_index); }
static SDL_SensorID SDL_EVDEV_SensorGetDeviceInstanceID(int device_index) { return SDLOP_EvdevSensorInstanceID(device_index); }

static bool SDL_EVDEV_SensorOpen(struct SDL_Sensor *sensor, int device_index)
{
    /* The device is already open in the worker. The driver index is an
     * ordinal among sensors; SDL_Sensors are keyed by the raw device slot,
     * so map it back or GetSensorData/events will look up the wrong sensor. */
    if (sensor) {
        sensor->device_index = SDLOP_EvdevSensorDeviceIndex(device_index);
    }
    return true;
}

static void SDL_EVDEV_SensorUpdate(struct SDL_Sensor *sensor) { (void)sensor; }
static void SDL_EVDEV_SensorClose(struct SDL_Sensor *sensor) { (void)sensor; }
static void SDL_EVDEV_SensorQuit(void) {}

static SDL_SensorDriver SDL_EVDEV_SensorDriver = {
    SDL_EVDEV_SensorInit,
    SDL_EVDEV_SensorGetCount,
    SDL_EVDEV_SensorDetect,
    SDL_EVDEV_SensorGetDeviceName,
    SDL_EVDEV_SensorGetDeviceType,
    SDL_EVDEV_SensorGetDeviceNonPortableType,
    SDL_EVDEV_SensorGetDeviceInstanceID,
    SDL_EVDEV_SensorOpen,
    SDL_EVDEV_SensorUpdate,
    SDL_EVDEV_SensorClose,
    SDL_EVDEV_SensorQuit,
};

#endif /* __linux__ */

/* ------------------------------------------------------------------ */
/* The Android backend: a thin read-only view of the one accelerometer    */
/* android_PumpEvents() keeps latched in sdlop_android.accel[] (that file  */
/* owns receiving SensorEvent samples bridged over JNI from Java's        */
/* SensorEventListener - see sdlop_android_jni.c:nativeAccel() and         */
/* SDLOPActivity.java). This JNI bridge is the only path on a stock,       */
/* unrooted device: phone accelerometers normally aren't exposed to apps   */
/* as /dev/input (evdev) nodes the way touchscreens/keyboards/gamepads     */
/* are, only through android.hardware.SensorManager. On a rooted device    */
/* where /dev/input is actually readable, though, the real evdev node       */
/* (when present) IS preferred over this bridge - see                      */
/* SDL_ANDROID_SensorGetCount()'s SDLOP_EvdevHasAccelerometer() check and   */
/* raw_input_wanted()'s sensors_on carve-out in sdlop_evdev.c - since real  */
/* evdev data skips the JNI hop and avoids reporting the same physical      */
/* sensor twice. GetCount()/Open() otherwise only report real presence     */
/* (SDLOP_AndroidState.has_accel, set once from Java before this subsystem */
/* can even be queried - see nativeInit()), so an Android device/emulator  */
/* with no accelerometer at all still correctly reports zero sensors       */
/* instead of a fake always-present one.                                   */
/* ------------------------------------------------------------------ */

#ifdef __ANDROID__

#include "../video/android/sdlop_android_internal.h"

#define SDLOP_ANDROID_ACCEL_INSTANCE_ID 900001u

static bool SDL_ANDROID_SensorInit(void) { return true; }
static int SDL_ANDROID_SensorGetCount(void)
{
    /* Prefer a real evdev accelerometer when the device is rooted enough to
     * make /dev/input readable (SDLOP_EvdevSensorsInit always attempts this,
     * including on Android - see raw_input_wanted()'s sensors_on carve-out
     * in sdlop_evdev.c - and silently finds nothing without root, the same
     * as every other Linux evdev consumer). Real evdev data skips the
     * SensorManager JNI hop entirely, and suppressing this driver's count
     * avoids reporting the same physical accelerometer twice when both
     * paths can see it. Re-checked on every call, so this tracks evdev
     * live, not just at startup. */
    if (SDLOP_EvdevHasAccelerometer()) {
        return 0;
    }
    return sdlop_android.has_accel ? 1 : 0;
}
static void SDL_ANDROID_SensorDetect(void) {}
static const char *SDL_ANDROID_SensorGetDeviceName(int device_index) { (void)device_index; return "Android Accelerometer"; }
static SDL_SensorType SDL_ANDROID_SensorGetDeviceType(int device_index) { (void)device_index; return SDL_SENSOR_ACCEL; }
static int SDL_ANDROID_SensorGetDeviceNonPortableType(int device_index) { (void)device_index; return -1; }
static SDL_SensorID SDL_ANDROID_SensorGetDeviceInstanceID(int device_index) { (void)device_index; return SDLOP_ANDROID_ACCEL_INSTANCE_ID; }

static bool SDL_ANDROID_SensorOpen(struct SDL_Sensor *sensor, int device_index)
{
    (void)device_index;
    if (sensor) {
        /* Matched by android_PumpEvents()'s SDLOP_FindSensorByDeviceIndex()
         * call when a fresh SDLOP_ANDROID_EVENT_ACCEL sample is drained. */
        sensor->device_index = SDLOP_ANDROID_ACCEL_DEVICE_INDEX;
        /* Seed with whatever the last-known reading is (zero before the
         * first SensorEvent has arrived) so a caller that reads data right
         * after SDL_OpenSensor doesn't see uninitialized memory. */
        sensor->data[0] = sdlop_android.accel[0];
        sensor->data[1] = sdlop_android.accel[1];
        sensor->data[2] = sdlop_android.accel[2];
    }
    return true;
}

static void SDL_ANDROID_SensorUpdate(struct SDL_Sensor *sensor) { (void)sensor; }
static void SDL_ANDROID_SensorClose(struct SDL_Sensor *sensor) { (void)sensor; }
static void SDL_ANDROID_SensorQuit(void) {}

static SDL_SensorDriver SDL_ANDROID_SensorDriver = {
    SDL_ANDROID_SensorInit,
    SDL_ANDROID_SensorGetCount,
    SDL_ANDROID_SensorDetect,
    SDL_ANDROID_SensorGetDeviceName,
    SDL_ANDROID_SensorGetDeviceType,
    SDL_ANDROID_SensorGetDeviceNonPortableType,
    SDL_ANDROID_SensorGetDeviceInstanceID,
    SDL_ANDROID_SensorOpen,
    SDL_ANDROID_SensorUpdate,
    SDL_ANDROID_SensorClose,
    SDL_ANDROID_SensorQuit,
};

#endif /* __ANDROID__ */

/* ------------------------------------------------------------------ */
/* The Windows backend (adapted from SDL 3.4.20                       */
/* src/sensor/windows/SDL_windowssensor.c, zlib license).             */
/* Uses the Win7 Sensor COM API (ISensorManager / ISensor). COM       */
/* callbacks arrive on background threads, so SDLOP_LockSensors()     */
/* protects the backend and core sensor state.                         */
/* ------------------------------------------------------------------ */

#ifdef _WIN32

#define COBJMACROS
#include <initguid.h>
#include <sensorsapi.h>
#include <sensors.h>

/* SENSOR_TYPE_ACCELEROMETER_3D / GYROMETER_3D are provided by sensors.h */
DEFINE_GUID(SDL_CLSID_SensorManager, 0x77A1C827, 0xFCD2, 0x4689, 0x89, 0x15, 0x9D, 0x61, 0x3C, 0xC5, 0xFA, 0x3E);
DEFINE_GUID(SDL_IID_SensorManager, 0xBD77DB67, 0x45A8, 0x42DC, 0x8D, 0x00, 0x6D, 0xCF, 0x15, 0xF8, 0x37, 0x7A);
DEFINE_GUID(SDL_IID_SensorManagerEvents, 0x9B3B0B86, 0x266A, 0x4AAD, 0xB2, 0x1F, 0xFD, 0xE5, 0x50, 0x10, 0x01, 0xB7);
DEFINE_GUID(SDL_IID_SensorEvents, 0x5D8DCC91, 0x4641, 0x47E7, 0xB7, 0xC3, 0xB7, 0x4F, 0x48, 0xA6, 0xC3, 0x91);

DEFINE_PROPERTYKEY(SDL_SENSOR_DATA_TYPE_ANGULAR_VELOCITY_X_DEGREES_PER_SECOND, 0X3F8A69A2, 0X7C5, 0X4E48, 0XA9, 0X65, 0XCD, 0X79, 0X7A, 0XAB, 0X56, 0XD5, 10); //[VT_R8]
DEFINE_PROPERTYKEY(SDL_SENSOR_DATA_TYPE_ANGULAR_VELOCITY_Y_DEGREES_PER_SECOND, 0X3F8A69A2, 0X7C5, 0X4E48, 0XA9, 0X65, 0XCD, 0X79, 0X7A, 0XAB, 0X56, 0XD5, 11); //[VT_R8]
DEFINE_PROPERTYKEY(SDL_SENSOR_DATA_TYPE_ANGULAR_VELOCITY_Z_DEGREES_PER_SECOND, 0X3F8A69A2, 0X7C5, 0X4E48, 0XA9, 0X65, 0XCD, 0X79, 0X7A, 0XAB, 0X56, 0XD5, 12); //[VT_R8]

typedef struct
{
    SDL_SensorID id;
    ISensor *sensor;
    SENSOR_ID sensor_id;
    char *name;
    SDL_SensorType type;
    SDL_Sensor *sensor_opened;
} SDL_Windows_Sensor;

static bool SDL_windowscoinit;
static ISensorManager *SDL_sensor_manager;
static int SDL_num_sensors;
static SDL_Windows_Sensor *SDL_windows_sensors;
static SDL_SensorID SDL_windows_next_sensor_id = 1;

static bool ConnectSensor(ISensor *sensor);
static bool DisconnectSensor(ISensor *sensor);

static char *SDLOP_WindowsStringToUTF8(BSTR bstr)
{
    int len = WideCharToMultiByte(CP_UTF8, 0, bstr, -1, NULL, 0, NULL, NULL);
    if (len <= 0) {
        return SDL_strdup("Unknown Sensor");
    }
    char *str = (char *)SDL_malloc((size_t)len);
    if (!str) {
        return NULL;
    }
    if (WideCharToMultiByte(CP_UTF8, 0, bstr, -1, str, len, NULL, NULL) <= 0) {
        SDL_free(str);
        return SDL_strdup("Unknown Sensor");
    }
    return str;
}

static bool SDLOP_WindowsHRESULTError(const char *msg, HRESULT hr)
{
    return SDL_SetError("%s (HRESULT 0x%08lx)", msg, (unsigned long)hr);
}

static HRESULT STDMETHODCALLTYPE ISensorManagerEventsVtbl_QueryInterface(ISensorManagerEvents *This, REFIID riid, void **ppvObject)
{
    if (!ppvObject) {
        return E_INVALIDARG;
    }
    *ppvObject = NULL;
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &SDL_IID_SensorManagerEvents)) {
        *ppvObject = This;
        return S_OK;
    }
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE ISensorManagerEventsVtbl_AddRef(ISensorManagerEvents *This) { (void)This; return 1; }
static ULONG STDMETHODCALLTYPE ISensorManagerEventsVtbl_Release(ISensorManagerEvents *This) { (void)This; return 1; }

static HRESULT STDMETHODCALLTYPE ISensorManagerEventsVtbl_OnSensorEnter(ISensorManagerEvents *This, ISensor *pSensor, SensorState state)
{
    (void)This; (void)state;
    ConnectSensor(pSensor);
    return S_OK;
}

static ISensorManagerEventsVtbl sensor_manager_events_vtbl = {
    ISensorManagerEventsVtbl_QueryInterface,
    ISensorManagerEventsVtbl_AddRef,
    ISensorManagerEventsVtbl_Release,
    ISensorManagerEventsVtbl_OnSensorEnter
};
static ISensorManagerEvents sensor_manager_events = { &sensor_manager_events_vtbl };

static HRESULT STDMETHODCALLTYPE ISensorEventsVtbl_QueryInterface(ISensorEvents *This, REFIID riid, void **ppvObject)
{
    if (!ppvObject) {
        return E_INVALIDARG;
    }
    *ppvObject = NULL;
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &SDL_IID_SensorEvents)) {
        *ppvObject = This;
        return S_OK;
    }
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE ISensorEventsVtbl_AddRef(ISensorEvents *This) { (void)This; return 1; }
static ULONG STDMETHODCALLTYPE ISensorEventsVtbl_Release(ISensorEvents *This) { (void)This; return 1; }

static HRESULT STDMETHODCALLTYPE ISensorEventsVtbl_OnStateChanged(ISensorEvents *This, ISensor *pSensor, SensorState state)
{
    (void)This; (void)pSensor; (void)state;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE ISensorEventsVtbl_OnDataUpdated(ISensorEvents *This, ISensor *pSensor, ISensorDataReport *pNewData)
{
    (void)This;
    Uint64 timestamp = SDL_GetTicksNS();

    SDLOP_LockSensors();
    for (int i = 0; i < SDL_num_sensors; ++i) {
        if (pSensor == SDL_windows_sensors[i].sensor) {
            SDL_Sensor *opened = SDL_windows_sensors[i].sensor_opened;
            SDL_SensorType type = SDL_windows_sensors[i].type;
            if (opened) {
                HRESULT hrX, hrY, hrZ;
                PROPVARIANT valueX = { 0 }, valueY = { 0 }, valueZ = { 0 };
                SYSTEMTIME sensor_systemtime;
                FILETIME sensor_filetime;
                Uint64 sensor_timestamp;

                if (SUCCEEDED(ISensorDataReport_GetTimestamp(pNewData, &sensor_systemtime)) &&
                    SystemTimeToFileTime(&sensor_systemtime, &sensor_filetime)) {
                    ULARGE_INTEGER sensor_time;
                    sensor_time.u.HighPart = sensor_filetime.dwHighDateTime;
                    sensor_time.u.LowPart = sensor_filetime.dwLowDateTime;
                    sensor_timestamp = sensor_time.QuadPart * 100;
                } else {
                    sensor_timestamp = timestamp;
                }

                switch (type) {
                case SDL_SENSOR_ACCEL:
                    hrX = ISensorDataReport_GetSensorValue(pNewData, &SENSOR_DATA_TYPE_ACCELERATION_X_G, &valueX);
                    hrY = ISensorDataReport_GetSensorValue(pNewData, &SENSOR_DATA_TYPE_ACCELERATION_Y_G, &valueY);
                    hrZ = ISensorDataReport_GetSensorValue(pNewData, &SENSOR_DATA_TYPE_ACCELERATION_Z_G, &valueZ);
                    if (SUCCEEDED(hrX) && SUCCEEDED(hrY) && SUCCEEDED(hrZ) &&
                        valueX.vt == VT_R8 && valueY.vt == VT_R8 && valueZ.vt == VT_R8) {
                        float values[3];
                        values[0] = (float)valueX.dblVal * SDL_STANDARD_GRAVITY;
                        values[1] = (float)valueY.dblVal * SDL_STANDARD_GRAVITY;
                        values[2] = (float)valueZ.dblVal * SDL_STANDARD_GRAVITY;
                        SDLOP_UnlockSensors();
                        SDLOP_SendSensorUpdate(timestamp, opened, sensor_timestamp, values, 3);
                        return S_OK;
                    }
                    break;
                case SDL_SENSOR_GYRO:
                    hrX = ISensorDataReport_GetSensorValue(pNewData, &SDL_SENSOR_DATA_TYPE_ANGULAR_VELOCITY_X_DEGREES_PER_SECOND, &valueX);
                    hrY = ISensorDataReport_GetSensorValue(pNewData, &SDL_SENSOR_DATA_TYPE_ANGULAR_VELOCITY_Y_DEGREES_PER_SECOND, &valueY);
                    hrZ = ISensorDataReport_GetSensorValue(pNewData, &SDL_SENSOR_DATA_TYPE_ANGULAR_VELOCITY_Z_DEGREES_PER_SECOND, &valueZ);
                    if (SUCCEEDED(hrX) && SUCCEEDED(hrY) && SUCCEEDED(hrZ) &&
                        valueX.vt == VT_R8 && valueY.vt == VT_R8 && valueZ.vt == VT_R8) {
                        const float DEGREES_TO_RADIANS = (SDL_PI_F / 180.0f);
                        float values[3];
                        values[0] = (float)valueX.dblVal * DEGREES_TO_RADIANS;
                        values[1] = (float)valueY.dblVal * DEGREES_TO_RADIANS;
                        values[2] = (float)valueZ.dblVal * DEGREES_TO_RADIANS;
                        SDLOP_UnlockSensors();
                        SDLOP_SendSensorUpdate(timestamp, opened, sensor_timestamp, values, 3);
                        return S_OK;
                    }
                    break;
                default:
                    break;
                }
            }
            break;
        }
    }
    SDLOP_UnlockSensors();
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE ISensorEventsVtbl_OnEvent(ISensorEvents *This, ISensor *pSensor, REFGUID eventID, IPortableDeviceValues *pEventData)
{
    (void)This; (void)pSensor; (void)eventID; (void)pEventData;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE ISensorEventsVtbl_OnLeave(ISensorEvents *This, REFSENSOR_ID ID)
{
    (void)This;
    SDLOP_LockSensors();
    for (int i = 0; i < SDL_num_sensors; ++i) {
        if (IsEqualIID(ID, &SDL_windows_sensors[i].sensor_id)) {
            ISensor *sensor = SDL_windows_sensors[i].sensor;
            SDLOP_UnlockSensors();
            DisconnectSensor(sensor);
            return S_OK;
        }
    }
    SDLOP_UnlockSensors();
    return S_OK;
}

static ISensorEventsVtbl sensor_events_vtbl = {
    ISensorEventsVtbl_QueryInterface,
    ISensorEventsVtbl_AddRef,
    ISensorEventsVtbl_Release,
    ISensorEventsVtbl_OnStateChanged,
    ISensorEventsVtbl_OnDataUpdated,
    ISensorEventsVtbl_OnEvent,
    ISensorEventsVtbl_OnLeave
};
static ISensorEvents sensor_events = { &sensor_events_vtbl };

static bool ConnectSensor(ISensor *sensor)
{
    HRESULT hr;
    SENSOR_ID sensor_id;
    SENSOR_TYPE_ID type_id;
    SDL_SensorType type;
    BSTR bstr_name = NULL;
    char *name;

    hr = ISensor_GetID(sensor, &sensor_id);
    if (FAILED(hr)) {
        return SDLOP_WindowsHRESULTError("Couldn't get sensor ID", hr);
    }

    hr = ISensor_GetType(sensor, &type_id);
    if (FAILED(hr)) {
        return SDLOP_WindowsHRESULTError("Couldn't get sensor type", hr);
    }

    if (IsEqualIID(&type_id, &SENSOR_TYPE_ACCELEROMETER_3D)) {
        type = SDL_SENSOR_ACCEL;
    } else if (IsEqualIID(&type_id, &SENSOR_TYPE_GYROMETER_3D)) {
        type = SDL_SENSOR_GYRO;
    } else {
        return false; /* unknown sensor type, not an error */
    }

    hr = ISensor_GetFriendlyName(sensor, &bstr_name);
    if (SUCCEEDED(hr) && bstr_name) {
        name = SDLOP_WindowsStringToUTF8(bstr_name);
    } else {
        name = SDL_strdup("Unknown Sensor");
    }
    if (bstr_name) {
        SysFreeString(bstr_name);
    }
    if (!name) {
        return false;
    }

    SDLOP_LockSensors();
    SDL_Windows_Sensor *new_sensors = (SDL_Windows_Sensor *)SDL_realloc(SDL_windows_sensors,
        (size_t)(SDL_num_sensors + 1) * sizeof(SDL_Windows_Sensor));
    if (!new_sensors) {
        SDLOP_UnlockSensors();
        SDL_free(name);
        return false;
    }

    ISensor_AddRef(sensor);
    ISensor_SetEventSink(sensor, &sensor_events);

    SDL_windows_sensors = new_sensors;
    SDL_Windows_Sensor *new_sensor = &SDL_windows_sensors[SDL_num_sensors];
    ++SDL_num_sensors;

    SDL_zerop(new_sensor);
    new_sensor->id = SDL_windows_next_sensor_id++;
    if (new_sensor->id == 0) {
        new_sensor->id = SDL_windows_next_sensor_id++;
    }
    new_sensor->sensor = sensor;
    new_sensor->sensor_id = sensor_id;
    new_sensor->type = type;
    new_sensor->name = name;
    SDLOP_UnlockSensors();
    return true;
}

static bool DisconnectSensor(ISensor *sensor)
{
    SDLOP_LockSensors();
    for (int i = 0; i < SDL_num_sensors; ++i) {
        SDL_Windows_Sensor *old_sensor = &SDL_windows_sensors[i];
        if (sensor == old_sensor->sensor) {
            /* This call hangs for some reason: https://github.com/libsdl-org/SDL/issues/5288 */
            // ISensor_SetEventSink(sensor, NULL);
            ISensor_Release(sensor);
            SDL_free(old_sensor->name);
            --SDL_num_sensors;
            if (i < SDL_num_sensors) {
                SDL_memmove(&SDL_windows_sensors[i], &SDL_windows_sensors[i + 1],
                            (size_t)(SDL_num_sensors - i) * sizeof(SDL_windows_sensors[i]));
            }
            SDLOP_UnlockSensors();
            return true;
        }
    }
    SDLOP_UnlockSensors();
    return true;
}

static bool SDL_WINDOWS_SensorInit(void)
{
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr)) {
        SDL_windowscoinit = true;
    } else if (hr == RPC_E_CHANGED_MODE) {
        /* Already initialized with a different model; still try to use COM. */
    } else if (FAILED(hr)) {
        return SDLOP_WindowsHRESULTError("Couldn't initialize COM for sensors", hr);
    }

    hr = CoCreateInstance(&SDL_CLSID_SensorManager, NULL, CLSCTX_INPROC_SERVER, &SDL_IID_SensorManager, (LPVOID *)&SDL_sensor_manager);
    if (FAILED(hr)) {
        /* No sensor manager (e.g. on Wine/Server Core) - no sensors, not fatal. */
        if (SDL_windowscoinit) {
            CoUninitialize();
            SDL_windowscoinit = false;
        }
        return true;
    }

    hr = ISensorManager_SetEventSink(SDL_sensor_manager, &sensor_manager_events);
    if (FAILED(hr)) {
        ISensorManager_Release(SDL_sensor_manager);
        SDL_sensor_manager = NULL;
        if (SDL_windowscoinit) {
            CoUninitialize();
            SDL_windowscoinit = false;
        }
        return SDLOP_WindowsHRESULTError("Couldn't set sensor manager event sink", hr);
    }

    ISensorCollection *sensor_collection = NULL;
    hr = ISensorManager_GetSensorsByCategory(SDL_sensor_manager, &SENSOR_CATEGORY_ALL, &sensor_collection);
    if (SUCCEEDED(hr)) {
        ULONG count = 0;
        hr = ISensorCollection_GetCount(sensor_collection, &count);
        if (SUCCEEDED(hr)) {
            for (ULONG i = 0; i < count; ++i) {
                ISensor *sensor = NULL;
                hr = ISensorCollection_GetAt(sensor_collection, i, &sensor);
                if (SUCCEEDED(hr)) {
                    SensorState state;
                    hr = ISensor_GetState(sensor, &state);
                    if (SUCCEEDED(hr)) {
                        ISensorManagerEventsVtbl_OnSensorEnter(&sensor_manager_events, sensor, state);
                    }
                    ISensor_Release(sensor);
                }
            }
        }
        ISensorCollection_Release(sensor_collection);
    }
    return true;
}

static int SDL_WINDOWS_SensorGetCount(void)
{
    return SDL_num_sensors;
}

static void SDL_WINDOWS_SensorDetect(void)
{
}

static const char *SDL_WINDOWS_SensorGetDeviceName(int device_index)
{
    return SDL_windows_sensors[device_index].name;
}

static SDL_SensorType SDL_WINDOWS_SensorGetDeviceType(int device_index)
{
    return SDL_windows_sensors[device_index].type;
}

static int SDL_WINDOWS_SensorGetDeviceNonPortableType(int device_index)
{
    (void)device_index;
    return -1;
}

static SDL_SensorID SDL_WINDOWS_SensorGetDeviceInstanceID(int device_index)
{
    return SDL_windows_sensors[device_index].id;
}

static bool SDL_WINDOWS_SensorOpen(SDL_Sensor *sensor, int device_index)
{
    SDLOP_LockSensors();
    SDL_windows_sensors[device_index].sensor_opened = sensor;
    SDLOP_UnlockSensors();
    return true;
}

static void SDL_WINDOWS_SensorUpdate(SDL_Sensor *sensor)
{
    (void)sensor;
}

static void SDL_WINDOWS_SensorClose(SDL_Sensor *sensor)
{
    SDLOP_LockSensors();
    for (int i = 0; i < SDL_num_sensors; ++i) {
        if (sensor == SDL_windows_sensors[i].sensor_opened) {
            SDL_windows_sensors[i].sensor_opened = NULL;
            break;
        }
    }
    SDLOP_UnlockSensors();
}

static void SDL_WINDOWS_SensorQuit(void)
{
    while (SDL_num_sensors > 0) {
        DisconnectSensor(SDL_windows_sensors[0].sensor);
    }
    if (SDL_windows_sensors) {
        SDL_free(SDL_windows_sensors);
        SDL_windows_sensors = NULL;
        SDL_num_sensors = 0;
    }

    if (SDL_sensor_manager) {
        ISensorManager_SetEventSink(SDL_sensor_manager, NULL);
        ISensorManager_Release(SDL_sensor_manager);
        SDL_sensor_manager = NULL;
    }

    if (SDL_windowscoinit) {
        CoUninitialize();
        SDL_windowscoinit = false;
    }
}

static SDL_SensorDriver SDL_WINDOWS_SensorDriver = {
    SDL_WINDOWS_SensorInit,
    SDL_WINDOWS_SensorGetCount,
    SDL_WINDOWS_SensorDetect,
    SDL_WINDOWS_SensorGetDeviceName,
    SDL_WINDOWS_SensorGetDeviceType,
    SDL_WINDOWS_SensorGetDeviceNonPortableType,
    SDL_WINDOWS_SensorGetDeviceInstanceID,
    SDL_WINDOWS_SensorOpen,
    SDL_WINDOWS_SensorUpdate,
    SDL_WINDOWS_SensorClose,
    SDL_WINDOWS_SensorQuit,
};

#endif /* _WIN32 */

/* ------------------------------------------------------------------ */
/* The web backend: the page's DeviceMotionEvent, shaped like SDL3's    */
/* emscripten backend (src/sensor/emscripten/SDL_emscriptensensor.c):   */
/* two devices always present, "Accelerometer" and "Gyroscope", the     */
/* non-portable type is the sensor type, readings are collected in      */
/* SDLOP_WebOnSensor() and delivered by Update() - which the event      */
/* pump calls through SDL_UpdateSensors(), exactly as SDL3 does.        */
/*                                                                      */
/* A wasm module has no device access of its own, so the numbers come   */
/* from the runtime (web/sdlop.mjs), already converted the way SDL3     */
/* converts them: accelerationIncludingGravity re-normalized so its     */
/* gravity part is SDL_STANDARD_GRAVITY, rotationRate in rad/s with the */
/* DOM's (alpha, beta, gamma) mapped to SDL's (x, y, z).                */
/*                                                                      */
/* Instance ids are tagged (0x5745 = "WE") instead of being handed out  */
/* by a global object-id counter (SDLop has none): the value is opaque, */
/* and the tag keeps a page sensor from ever looking like an evdev slot */
/* index, which is what the Linux backend keys on.                      */
/* ------------------------------------------------------------------ */

#ifdef SDLOP_WEB

#include "video/web/sdlop_web_host.h"

#define SDLOP_WEB_SENSOR_ID(kind) (0x57450000u | (Uint32)(kind))
#define SDLOP_WEB_SENSOR_COUNT 2

typedef struct SDLOP_WebSensor
{
    SDL_SensorType type;
    float data[3];
    bool new_data;
    int open_count; /* how many SDL_Sensor objects are open on this kind */
} SDLOP_WebSensor;

static SDLOP_WebSensor SDLOP_web_sensors[SDLOP_WEB_SENSOR_COUNT] = {
    { SDL_SENSOR_ACCEL, { 0, 0, 0 }, false, 0 },
    { SDL_SENSOR_GYRO, { 0, 0, 0 }, false, 0 },
};

static bool SDLOP_web_sensor_present(SDL_SensorType kind)
{
    return sdlop_host_sensor_available(kind) != 0;
}

static SDL_SensorType SDLOP_web_sensor_kind_at(int device_index)
{
    int index = 0;
    for (int i = 0; i < SDLOP_WEB_SENSOR_COUNT; i++) {
        if (!SDLOP_web_sensor_present(SDLOP_web_sensors[i].type)) {
            continue;
        }
        if (index == device_index) {
            return SDLOP_web_sensors[i].type;
        }
        index++;
    }
    return SDL_SENSOR_INVALID;
}

static bool SDL_WEB_SensorInit(void)
{
    /* SDL_INIT_SENSOR succeeds even when the page has no motion API: that is a
     * session with no sensors, not an error (the dummy driver behaves the same
     * way), and GetCount() reports nothing then. A browser that needs a
     * permission prompt still answers yes here; the prompt happens when a watch
     * starts. */
    return true;
}

static int SDL_WEB_SensorGetCount(void)
{
    int count = 0;
    for (int i = 0; i < SDLOP_WEB_SENSOR_COUNT; i++) {
        if (SDLOP_web_sensor_present(SDLOP_web_sensors[i].type)) {
            count++;
        }
    }
    return count;
}

static void SDL_WEB_SensorDetect(void)
{
    /* the set of kinds does not change while the page runs */
}

static const char *SDL_WEB_SensorGetDeviceName(int device_index)
{
    switch (SDLOP_web_sensor_kind_at(device_index)) {
    case SDL_SENSOR_ACCEL:
        return "Accelerometer"; /* the names SDL3's emscripten backend uses */
    case SDL_SENSOR_GYRO:
        return "Gyroscope";
    default:
        return NULL;
    }
}

static SDL_SensorType SDL_WEB_SensorGetDeviceType(int device_index)
{
    return SDLOP_web_sensor_kind_at(device_index);
}

static int SDL_WEB_SensorGetDeviceNonPortableType(int device_index)
{
    /* SDL3's emscripten backend reports the sensor type as the platform type */
    const SDL_SensorType kind = SDLOP_web_sensor_kind_at(device_index);
    return (kind == SDL_SENSOR_INVALID) ? -1 : (int)kind;
}

static SDL_SensorID SDL_WEB_SensorGetDeviceInstanceID(int device_index)
{
    const SDL_SensorType kind = SDLOP_web_sensor_kind_at(device_index);
    return (kind == SDL_SENSOR_INVALID) ? 0 : SDLOP_WEB_SENSOR_ID(kind);
}

static bool SDL_WEB_SensorOpen(SDL_Sensor *sensor, int device_index)
{
    const SDL_SensorType kind = SDLOP_web_sensor_kind_at(device_index);
    if (kind == SDL_SENSOR_INVALID) {
        return SDL_SetError("No such web sensor");
    }
    SDLOP_WebSensor *entry = &SDLOP_web_sensors[kind == SDL_SENSOR_ACCEL ? 0 : 1];
    if (entry->open_count++ == 0) {
        /* A page may refuse the watch (a motion permission that was never
         * granted): opening still succeeds, the sensor just never delivers a
         * reading, and the next open asks again. */
        sdlop_host_sensor_watch(kind, 1);
    }
    sensor->device_index = device_index;
    return true;
}

static void SDL_WEB_SensorUpdate(SDL_Sensor *sensor)
{
    /* SDL3's emscripten backend: the callback stores the reading, Update()
     * publishes it once. This is what SDL_UpdateSensors() - and so the event
     * pump - drives. */
    const SDL_SensorType kind = (SDL_SensorType)sensor->type;
    if (kind != SDL_SENSOR_ACCEL && kind != SDL_SENSOR_GYRO) {
        return;
    }
    SDLOP_WebSensor *entry = &SDLOP_web_sensors[kind == SDL_SENSOR_ACCEL ? 0 : 1];
    if (!entry->new_data) {
        return;
    }
    entry->new_data = false;
    const Uint64 timestamp = SDL_GetTicksNS();
    SDLOP_SendSensorUpdate(SDLOP_MonotonicNS(), sensor, timestamp, entry->data, SDL_arraysize(entry->data));
}

static void SDL_WEB_SensorClose(SDL_Sensor *sensor)
{
    const SDL_SensorType kind = (SDL_SensorType)sensor->type;
    if (kind != SDL_SENSOR_ACCEL && kind != SDL_SENSOR_GYRO) {
        return;
    }
    SDLOP_WebSensor *entry = &SDLOP_web_sensors[kind == SDL_SENSOR_ACCEL ? 0 : 1];
    if (entry->open_count > 0 && --entry->open_count == 0) {
        entry->new_data = false;
        sdlop_host_sensor_watch(kind, 0);
    }
}

static void SDL_WEB_SensorQuit(void)
{
    for (int i = 0; i < SDLOP_WEB_SENSOR_COUNT; i++) {
        if (SDLOP_web_sensors[i].open_count > 0) {
            SDLOP_web_sensors[i].open_count = 0;
            SDLOP_web_sensors[i].new_data = false;
            sdlop_host_sensor_watch(SDLOP_web_sensors[i].type, 0);
        }
    }
}

static SDL_SensorDriver SDL_WEB_SensorDriver = {
    SDL_WEB_SensorInit,
    SDL_WEB_SensorGetCount,
    SDL_WEB_SensorDetect,
    SDL_WEB_SensorGetDeviceName,
    SDL_WEB_SensorGetDeviceType,
    SDL_WEB_SensorGetDeviceNonPortableType,
    SDL_WEB_SensorGetDeviceInstanceID,
    SDL_WEB_SensorOpen,
    SDL_WEB_SensorUpdate,
    SDL_WEB_SensorClose,
    SDL_WEB_SensorQuit,
};

#endif /* SDLOP_WEB */

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */

static bool SDL_sensor_driver_enabled[4];

static SDL_SensorDriver *SDL_sensor_drivers[] = {
#ifdef __linux__
    &SDL_EVDEV_SensorDriver,
#endif
#ifdef __ANDROID__
    &SDL_ANDROID_SensorDriver,
#endif
#ifdef _WIN32
    &SDL_WINDOWS_SensorDriver,
#endif
#ifdef SDLOP_WEB
    &SDL_WEB_SensorDriver,
#endif
    &SDL_DUMMY_SensorDriver,
};

static SDL_Sensor *SDL_sensors = NULL;
static bool SDL_sensors_initialized = false;
static SDL_Mutex *SDL_sensor_lock = NULL;
#ifdef __linux__
static SDL_SensorID SDL_next_sensor_instance_id = 1;
#endif

/* Mirrors SDL_SetEventEnabled(SDL_EVENT_SENSOR_UPDATE) for the evdev
   worker (main thread writes via SDLOP_SetSensorEventsEnabled, the worker
   reads relaxed - a stale value only drops or spills one ring marker,
   never a callback). Defined here (core) so the flag exists on every
   platform; the worker only exists on Linux. SDL_EVENT_SENSOR_UPDATE is
   enabled by default, so the worker must arm its marker path at sensor
   init even if the application never calls SDL_SetEventEnabled(). */
static _Atomic bool sdlop_sensor_events_enabled = true;

void SDLOP_LockSensors(void)
{
    if (SDL_sensor_lock) {
        SDL_LockMutex(SDL_sensor_lock);
    }
}

void SDLOP_UnlockSensors(void)
{
    if (SDL_sensor_lock) {
        SDL_UnlockMutex(SDL_sensor_lock);
    }
}

void SDLOP_SetSensorEventsEnabled(bool enabled)
{
    atomic_store_explicit(&sdlop_sensor_events_enabled, enabled, memory_order_relaxed);
}

bool SDLOP_SensorEventsEnabled(void)
{
    return atomic_load_explicit(&sdlop_sensor_events_enabled, memory_order_relaxed);
}

#define CHECK_SENSOR_MAGIC(sensor, result)                          \
    CHECK_PARAM(!SDLOP_SensorValid(sensor)) {                       \
        SDL_InvalidParamError("sensor");                            \
        return result;                                              \
    }

/* ------------------------------------------------------------------ */
/* Internal helpers (main thread owns the list)                        */
/* ------------------------------------------------------------------ */

#ifdef __linux__

SDL_SensorID SDLOP_AddSensor(const char *name, SDL_SensorType type, int non_portable_type, int device_index)
{
    SDL_Sensor *sensor = (SDL_Sensor *)SDL_calloc(1, sizeof(*sensor));
    if (!sensor) {
        return 0;
    }
    sensor->instance_id = SDL_next_sensor_instance_id++;
    if (sensor->instance_id == 0) {
        sensor->instance_id = SDL_next_sensor_instance_id++;
    }
    sensor->name = SDL_strdup(name ? name : "Unnamed sensor");
    if (!sensor->name) {
        SDL_free(sensor);
        return 0;
    }
    sensor->type = type;
    sensor->non_portable_type = non_portable_type;
    sensor->device_index = device_index;
    sensor->driver = &SDL_EVDEV_SensorDriver;
    sensor->ref_count = 1;
    sensor->next = SDL_sensors;
    SDL_sensors = sensor;
    return sensor->instance_id;
}

void SDLOP_RemoveSensor(SDL_SensorID instance_id)
{
    SDL_Sensor *sensor = SDL_sensors;
    SDL_Sensor *prev = NULL;
    while (sensor) {
        if (sensor->instance_id == instance_id) {
            if (prev) {
                prev->next = sensor->next;
            } else {
                SDL_sensors = sensor->next;
            }
            SDL_free(sensor->name);
            SDL_DestroyProperties(sensor->props);
            SDL_free(sensor);
            return;
        }
        prev = sensor;
        sensor = sensor->next;
    }
}

void SDLOP_RemoveAllSensors(void)
{
    while (SDL_sensors) {
        SDL_Sensor *next = SDL_sensors->next;
        SDL_free(SDL_sensors->name);
        SDL_DestroyProperties(SDL_sensors->props);
        SDL_free(SDL_sensors);
        SDL_sensors = next;
    }
}

#endif /* __linux__ */

SDL_Sensor *SDLOP_FindSensorByID(SDL_SensorID instance_id)
{
    SDL_Sensor *sensor;
    SDLOP_LockSensors();
    sensor = SDL_sensors;
    while (sensor) {
        if (sensor->instance_id == instance_id) {
            break;
        }
        sensor = sensor->next;
    }
    SDLOP_UnlockSensors();
    return sensor;
}

SDL_Sensor *SDLOP_FindSensorByDeviceIndex(int device_index)
{
    SDL_Sensor *sensor;
    SDLOP_LockSensors();
    sensor = SDL_sensors;
    while (sensor) {
        if (sensor->device_index == device_index) {
            break;
        }
        sensor = sensor->next;
    }
    SDLOP_UnlockSensors();
    return sensor;
}

bool SDLOP_SensorValid(SDL_Sensor *sensor)
{
    return sensor && sensor->instance_id != 0;
}

/* Main thread. Never fails for lack of /dev/input: that just means no
   sensors, like SDL3's dummy backend on Linux. */
bool SDLOP_InitSensors(void)
{
    if (SDL_sensors_initialized) {
        return true;
    }
    if (!SDL_sensor_lock) {
        SDL_sensor_lock = SDL_CreateMutex();
        if (!SDL_sensor_lock) {
            return false;
        }
    }
    /* Sync the worker's marker flag with the public event mask: sensor
       events are enabled by default, and an app may also have disabled
       them before this (late) subsystem init. */
    SDLOP_SetSensorEventsEnabled(SDL_EventEnabled(SDL_EVENT_SENSOR_UPDATE));
    for (int i = 0; i < (int)SDL_arraysize(SDL_sensor_drivers); ++i) {
        if (SDL_sensor_drivers[i] && SDL_sensor_drivers[i]->Init()) {
            SDL_sensor_driver_enabled[i] = true;
        }
    }
    SDL_sensors_initialized = true;
#ifdef __linux__
    SDLOP_EvdevSensorsInit();
#endif
    return true;
}

void SDLOP_QuitSensors(void)
{
#ifdef __linux__
    SDLOP_EvdevSensorsQuit();
#endif
    if (!SDL_sensors_initialized) {
        return;
    }
    for (int i = 0; i < (int)SDL_arraysize(SDL_sensor_drivers); ++i) {
        if (SDL_sensor_drivers[i] && SDL_sensor_driver_enabled[i]) {
            SDL_sensor_drivers[i]->Quit();
            SDL_sensor_driver_enabled[i] = false;
        }
    }
    /* The list is rebuilt from the worker's slots on the next init. Without
     * this, stale sensors survive SDL_Quit/SDL_Init cycles and leak. */
    SDLOP_RemoveAllSensors();
    SDL_sensors_initialized = false;
    if (SDL_sensor_lock) {
        SDL_DestroyMutex(SDL_sensor_lock);
        SDL_sensor_lock = NULL;
    }
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

/* SDL 3.4.20's SDL_SensorsInitialized()/SDL_QuitSensors() are internal
 * globals, not part of the public headers: exporting them would make the
 * api_exports_check gate fail. SDLop's subsystem teardown is handled by
 * SDLOP_QuitSensors() above, so they are intentionally absent here. */

SDL_SensorID *SDL_GetSensors(int *count)
{
    int total_sensors = 0;
    for (int i = 0; i < (int)SDL_arraysize(SDL_sensor_drivers); ++i) {
        total_sensors += SDL_sensor_drivers[i]->GetCount();
    }

    SDL_SensorID *sensors = (SDL_SensorID *)SDL_malloc((size_t)(total_sensors + 1) * sizeof(*sensors));
    if (!sensors) {
        if (count) {
            *count = 0;
        }
        return NULL;
    }
    if (count) {
        *count = total_sensors;
    }

    int sensor_index = 0;
    for (int i = 0; i < (int)SDL_arraysize(SDL_sensor_drivers); ++i) {
        int num_sensors = SDL_sensor_drivers[i]->GetCount();
        for (int device_index = 0; device_index < num_sensors; ++device_index) {
            SDL_assert(sensor_index < total_sensors);
            sensors[sensor_index] = SDL_sensor_drivers[i]->GetDeviceInstanceID(device_index);
            SDL_assert(sensors[sensor_index] > 0);
            ++sensor_index;
        }
    }
    SDL_assert(sensor_index == total_sensors);
    sensors[sensor_index] = 0;
    return sensors;
}

static bool SDL_GetDriverAndSensorIndex(SDL_SensorID instance_id, SDL_SensorDriver **driver, int *driver_index)
{
    if (instance_id > 0) {
        for (int i = 0; i < (int)SDL_arraysize(SDL_sensor_drivers); ++i) {
            int num_sensors = SDL_sensor_drivers[i]->GetCount();
            for (int device_index = 0; device_index < num_sensors; ++device_index) {
                if (SDL_sensor_drivers[i]->GetDeviceInstanceID(device_index) == instance_id) {
                    *driver = SDL_sensor_drivers[i];
                    *driver_index = device_index;
                    return true;
                }
            }
        }
    }
    SDL_SetError("Sensor %" SDL_PRIu32 " not found", instance_id);
    return false;
}

const char *SDL_GetSensorNameForID(SDL_SensorID instance_id)
{
    SDL_SensorDriver *driver;
    int device_index;
    const char *name = NULL;
    if (SDL_GetDriverAndSensorIndex(instance_id, &driver, &device_index)) {
        name = SDLOP_GetPersistentString(driver->GetDeviceName(device_index));
    }
    return name;
}

SDL_SensorType SDL_GetSensorTypeForID(SDL_SensorID instance_id)
{
    SDL_SensorDriver *driver;
    int device_index;
    SDL_SensorType type = SDL_SENSOR_INVALID;
    if (SDL_GetDriverAndSensorIndex(instance_id, &driver, &device_index)) {
        type = driver->GetDeviceType(device_index);
    }
    return type;
}

int SDL_GetSensorNonPortableTypeForID(SDL_SensorID instance_id)
{
    SDL_SensorDriver *driver;
    int device_index;
    int type = -1;
    if (SDL_GetDriverAndSensorIndex(instance_id, &driver, &device_index)) {
        type = driver->GetDeviceNonPortableType(device_index);
    }
    return type;
}

SDL_PropertiesID SDL_GetSensorProperties(SDL_Sensor *sensor)
{
    if (!SDLOP_SensorValid(sensor)) {
        SDL_InvalidParamError("sensor");
        return 0;
    }
    if (sensor->props == 0) {
        sensor->props = SDL_CreateProperties();
    }
    return sensor->props;
}

SDL_Sensor *SDL_GetSensorFromID(SDL_SensorID instance_id)
{
    return SDLOP_FindSensorByID(instance_id);
}

SDL_Sensor *SDL_OpenSensor(SDL_SensorID instance_id)
{
    SDL_SensorDriver *driver;
    int device_index;

    if (!SDL_GetDriverAndSensorIndex(instance_id, &driver, &device_index)) {
        return NULL;
    }

    SDL_Sensor *sensorlist = SDL_sensors;
    while (sensorlist) {
        if (instance_id == sensorlist->instance_id) {
            ++sensorlist->ref_count;
            return sensorlist;
        }
        sensorlist = sensorlist->next;
    }

    SDL_Sensor *sensor = (SDL_Sensor *)SDL_calloc(1, sizeof(*sensor));
    if (!sensor) {
        return NULL;
    }
    sensor->instance_id = instance_id;
    sensor->driver = driver;
    sensor->type = driver->GetDeviceType(device_index);
    sensor->non_portable_type = driver->GetDeviceNonPortableType(device_index);
    sensor->device_index = -1;

    const char *sensorname = driver->GetDeviceName(device_index);
    if (sensorname) {
        sensor->name = SDL_strdup(sensorname);
        if (!sensor->name) {
            SDL_free(sensor);
            return NULL;
        }
    }

    if (!driver->Open(sensor, device_index)) {
        SDL_free(sensor->name);
        SDL_free(sensor);
        return NULL;
    }

    ++sensor->ref_count;
    sensor->next = SDL_sensors;
    SDL_sensors = sensor;

    driver->Update(sensor);
    return sensor;
}

const char *SDL_GetSensorName(SDL_Sensor *sensor)
{
    if (!SDLOP_SensorValid(sensor)) {
        SDL_InvalidParamError("sensor");
        return NULL;
    }
    return SDLOP_GetPersistentString(sensor->name);
}

SDL_SensorType SDL_GetSensorType(SDL_Sensor *sensor)
{
    if (!SDLOP_SensorValid(sensor)) {
        SDL_InvalidParamError("sensor");
        return SDL_SENSOR_INVALID;
    }
    return sensor->type;
}

int SDL_GetSensorNonPortableType(SDL_Sensor *sensor)
{
    if (!SDLOP_SensorValid(sensor)) {
        SDL_InvalidParamError("sensor");
        return -1;
    }
    return sensor->non_portable_type;
}

SDL_SensorID SDL_GetSensorID(SDL_Sensor *sensor)
{
    if (!SDLOP_SensorValid(sensor)) {
        SDL_InvalidParamError("sensor");
        return 0;
    }
    return sensor->instance_id;
}

bool SDL_GetSensorData(SDL_Sensor *sensor, float *data, int num_values)
{
    if (!SDLOP_SensorValid(sensor)) {
        SDL_InvalidParamError("sensor");
        return false;
    }
    if (!data) {
        SDL_InvalidParamError("data");
        return false;
    }
    SDLOP_LockSensors();
    num_values = SDL_min(num_values, (int)SDL_arraysize(sensor->data));
    SDL_memcpy(data, sensor->data, (size_t)num_values * sizeof(*data));
    SDLOP_UnlockSensors();
    return true;
}

void SDL_CloseSensor(SDL_Sensor *sensor)
{
    SDL_Sensor *sensorlist;
    SDL_Sensor *sensorlistprev;

    if (!SDLOP_SensorValid(sensor)) {
        SDL_InvalidParamError("sensor");
        return;
    }

    if (--sensor->ref_count > 0) {
        return;
    }

    SDL_DestroyProperties(sensor->props);
    sensor->driver->Close(sensor);
    sensor->device_index = -1;

    sensorlist = SDL_sensors;
    sensorlistprev = NULL;
    while (sensorlist) {
        if (sensor == sensorlist) {
            if (sensorlistprev) {
                sensorlistprev->next = sensorlist->next;
            } else {
                SDL_sensors = sensorlist->next;
            }
            break;
        }
        sensorlistprev = sensorlist;
        sensorlist = sensorlist->next;
    }

    SDL_free(sensor->name);
    SDL_free(sensor);
}

/* Not a public SDL 3.4.20 API; keep it internal so no undeclared symbol is
 * exported by the shared library (see tools/api_exports_check.sh). */
static void update_sensor(SDL_Sensor *sensor)
{
    if (!SDLOP_SensorValid(sensor)) {
        SDL_InvalidParamError("sensor");
        return;
    }
    sensor->driver->Update(sensor);
}

void SDL_UpdateSensors(void)
{
    if (!SDL_WasInit(SDL_INIT_SENSOR)) {
        return;
    }
    for (SDL_Sensor *sensor = SDL_sensors; sensor; sensor = sensor->next) {
        update_sensor(sensor);
    }
    for (int i = 0; i < (int)SDL_arraysize(SDL_sensor_drivers); ++i) {
        SDL_sensor_drivers[i]->Detect();
    }
}

/* Called by platform backends (evdev worker, Windows COM callbacks) and the
 * main thread. sensor->data and instance_id are protected by the sensor lock. */
void SDLOP_SendSensorUpdate(Uint64 timestamp, SDL_Sensor *sensor, Uint64 sensor_timestamp, const float *data, int num_values)
{
    SDL_Event event;
    bool send_event = SDL_EventEnabled(SDL_EVENT_SENSOR_UPDATE);
    int sensor_n = SDL_min(num_values, (int)SDL_arraysize(sensor->data));

    SDLOP_LockSensors();
    SDL_memcpy(sensor->data, data, (size_t)sensor_n * sizeof(*data));
    if (send_event) {
        SDL_zero(event);
        event.type = SDL_EVENT_SENSOR_UPDATE;
        event.common.timestamp = SDLOP_MonoToSDLTicks(timestamp);
        event.sensor.which = sensor->instance_id;
        sensor_n = SDL_min(num_values, (int)SDL_arraysize(event.sensor.data));
        SDL_memcpy(event.sensor.data, data, (size_t)sensor_n * sizeof(*data));
        event.sensor.sensor_timestamp = sensor_timestamp;
    }
    SDLOP_UnlockSensors();

    if (send_event) {
        SDLOP_PushEventInternal(&event);
    }
}

#ifdef SDLOP_WEB
/* One reading from the page (web/sdlop.mjs -> sdlop_web_on_sensor). It arrives
 * on the DOM path - a plain stack, since the runtime counts every handler that
 * way - so it only stores the numbers: Update() publishes them from the event
 * pump, which is where SDL3's emscripten backend hands them over too. The
 * values are already in SDL units and axes (m/s^2 with the gravity part
 * re-normalized to SDL_STANDARD_GRAVITY, rad/s for the gyroscope). */
void SDLOP_WebOnSensor(int kind, double x, double y, double z)
{
    if (kind != SDL_SENSOR_ACCEL && kind != SDL_SENSOR_GYRO) {
        return; /* not a kind this backend reports */
    }
    SDLOP_WebSensor *entry = &SDLOP_web_sensors[kind == SDL_SENSOR_ACCEL ? 0 : 1];
    entry->data[0] = (float)x;
    entry->data[1] = (float)y;
    entry->data[2] = (float)z;
    entry->new_data = true;
}
#endif /* SDLOP_WEB */

#ifndef __linux__
bool SDLop_SetSensorCallback(SDL_SensorID instance_id, SDLop_SensorCallback cb, void *userdata)
{
    (void)instance_id;
    (void)userdata;
    if (!cb) {
        return SDL_SetError("NULL callback");
    }
    return SDL_SetError("Sensor callbacks are not supported on this platform");
}

void SDLop_UnsetSensorCallback(SDLop_SensorCallback cb)
{
    (void)cb;
}

void SDLOP_SensorCallbacksQuit(void)
{
}
#endif

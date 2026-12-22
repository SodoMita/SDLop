/*
  SDLop - sensor Windows backend (Win7 Sensor COM API), split from SDL_sensor.c (SDL3 layout).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/


#include "sensor/SDL_sensor_internal.h"

#include <SDL3/SDL_mutex.h>
#include <SDL3/SDL_sensor.h>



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

SDL_SensorDriver SDL_WINDOWS_SensorDriver = {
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


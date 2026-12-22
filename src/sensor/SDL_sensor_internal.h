/*
  SDLop - sensor internals shared by the split sensor TUs.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#ifndef sdlop_sensor_internal_h_
#define sdlop_sensor_internal_h_

#include "internal/sdlop_internal.h"

#include <SDL3/SDL_mutex.h>
#include <SDL3/SDL_sensor.h>

#define SDLOP_SENSOR_MAGIC 0x20261129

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


#ifdef SDLOP_WEB
#define SDLOP_WEB_SENSOR_COUNT 2
typedef struct SDLOP_WebSensor
{
    SDL_SensorType type;
    float data[3];
    bool new_data;
    int open_count; /* how many SDL_Sensor objects are open on this kind */
} SDLOP_WebSensor;
extern SDLOP_WebSensor SDLOP_web_sensors[SDLOP_WEB_SENSOR_COUNT];
#endif

/* Shared between the split TUs. */

#endif /* sdlop_sensor_internal_h_ */

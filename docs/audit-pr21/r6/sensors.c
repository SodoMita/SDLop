#include <SDL3/SDL.h>
#include <stdio.h>
static int fails;
#define CK(c, ...) do { if (!(c)) { fails++; printf("FAIL: "); } else printf("ok: "); printf(__VA_ARGS__); printf("\n"); } while (0)

int main(void)
{
    SDL_VirtualJoystickDesc d; SDL_JoystickID id; SDL_Gamepad *gp; SDL_Joystick *j;
    SDL_Event e; int n;
    SDL_Init(SDL_INIT_GAMEPAD | SDL_INIT_SENSOR);
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.naxes = 2; d.nbuttons = 2; d.axis_mask = 0x03; d.button_mask = 0x03;
    d.nsensors = 2;
    d.sensors = (SDL_VirtualJoystickSensorDesc[]){
        { SDL_SENSOR_ACCEL, 250.0f }, { SDL_SENSOR_GYRO, 250.0f }
    };
    id = SDL_AttachVirtualJoystick(&d);
    CK(id != 0, "virtual pad with two sensors attaches");
    gp = SDL_OpenGamepad(id);
    j = SDL_GetGamepadJoystick(gp);

    CK(SDL_GamepadHasSensor(gp, SDL_SENSOR_ACCEL), "HasSensor(ACCEL)");
    CK(SDL_GamepadHasSensor(gp, SDL_SENSOR_GYRO), "HasSensor(GYRO)");
    CK(!SDL_GamepadHasSensor(gp, SDL_SENSOR_ACCEL_L), "HasSensor(LEFT) is false for an unsupported type");
    printf("     accel rate=%f gyro rate=%f\n",
           SDL_GetGamepadSensorDataRate(gp, SDL_SENSOR_ACCEL),
           SDL_GetGamepadSensorDataRate(gp, SDL_SENSOR_GYRO));

    /* Data must not be delivered until the sensor is enabled. */
    { const float a[3]={1,2,3}; SDL_SendJoystickVirtualSensorData(j, SDL_SENSOR_ACCEL, 1000ULL, a, 3); }
    SDL_UpdateJoysticks(); SDL_PumpEvents();
    n = 0; while (SDL_PollEvent(&e)) if (e.type == SDL_EVENT_GAMEPAD_SENSOR_UPDATE) n++;
    CK(n == 0, "no sensor events before the sensor is enabled (got %d)", n);

    CK(SDL_SetGamepadSensorEnabled(gp, SDL_SENSOR_ACCEL, true), "enabling ACCEL succeeds");
    CK(SDL_GamepadSensorEnabled(gp, SDL_SENSOR_ACCEL), "ACCEL reports enabled");
    CK(!SDL_GamepadSensorEnabled(gp, SDL_SENSOR_GYRO), "GYRO still reports disabled");

    { const float a[3]={1,2,3}; SDL_SendJoystickVirtualSensorData(j, SDL_SENSOR_ACCEL, 2000ULL, a, 3); }
    SDL_UpdateJoysticks(); SDL_PumpEvents();
    n = 0; float got[3] = { 0, 0, 0 };
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_EVENT_GAMEPAD_SENSOR_UPDATE) {
            n++;
            if (e.gsensor.sensor == SDL_SENSOR_ACCEL) {
                SDL_GetGamepadSensorData(gp, SDL_SENSOR_ACCEL, got, 3);
            }
        }
    }
    CK(n == 1, "one accel update event once enabled (got %d)", n);
    printf("     accel data = %f %f %f\n", got[0], got[1], got[2]);

    /* Reading a sensor that is not enabled must fail rather than invent data. */
    { float v[3] = { 9, 9, 9 };
      bool ok = SDL_GetGamepadSensorData(gp, SDL_SENSOR_GYRO, v, 3);
      printf("     GetSensorData(GYRO, disabled) -> %d errors=\"%s\"\n", ok, SDL_GetError());
    }
    /* Disabling must stop delivery. */
    CK(SDL_SetGamepadSensorEnabled(gp, SDL_SENSOR_ACCEL, false), "disabling ACCEL succeeds");
    SDL_PumpEvents(); while (SDL_PollEvent(&e)) {}
    { const float a[3]={5,5,5}; SDL_SendJoystickVirtualSensorData(j, SDL_SENSOR_ACCEL, 3000ULL, a, 3); }
    SDL_UpdateJoysticks(); SDL_PumpEvents();
    n = 0; while (SDL_PollEvent(&e)) if (e.type == SDL_EVENT_GAMEPAD_SENSOR_UPDATE) n++;
    CK(n == 0, "no accel events after disabling (got %d)", n);

    SDL_CloseGamepad(gp); SDL_DetachVirtualJoystick(id); SDL_Quit();
    printf(fails ? "FAILED %d\n" : "all ok\n", fails);
    return fails != 0;
}

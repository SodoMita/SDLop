/*
  SDLop example: Snake (keyboard OR accelerometer).

  Contributed as part of the sensor-backend review: it is the end-to-end
  consumer of the web sensor path (SDL_GetSensors -> SDL_OpenSensor ->
  SDL_EVENT_SENSOR_UPDATE / SDL_GetSensorData -> SDL_CloseSensor), and it falls
  back to the keyboard when there is no motion source (node, a desktop, or a
  browser that refuses the permission).

  Classic snake: eat the food, grow, don't hit walls or yourself.
  Builds for POSIX desktops and for the wasm32-wasi web target.

  On the web, if the browser exposes DeviceMotionEvent (the host runtime
  already wires it up; see web/sdlop.mjs sensorAvailable/sensorWatch/
  onDeviceMotion and src/sensor/SDL_sensor.c's SDL_WEB_SensorDriver),
  opening an SDL_SENSOR_ACCEL lets you steer by tilting the device:

      tilt X < -TILT  -> LEFT
      tilt X >  TILT  -> RIGHT
      tilt Y < -TILT  -> UP      (top of device tilted away from you)
      tilt Y >  TILT  -> DOWN    (top tilted toward you)

  Arrow keys / WASD always work as a fallback. R restarts after death, Esc
  quits.
*/

#if defined(SDLOP_WEB)
#define SDL_MAIN_USE_CALLBACKS 1
#endif
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <time.h>

#define GRID_W 32
#define GRID_H 24
#define CELL 20
#define WIN_W (GRID_W * CELL)
#define WIN_H (GRID_H * CELL)

/* Tilt threshold (m/s^2) for an axis to register as steering input.
 * ~2.5 m/s^2 is about 15 degrees of tilt. */
#define TILT_ON  2.5f
/* Hysteresis: need to return closer to level before allowing a new turn on
 * the same axis, so a single held tilt does not flail back and forth. */
#define TILT_OFF 1.0f
/* Minimum nanoseconds between sensor-driven turns, same reason. */
#define SENSOR_COOLDOWN_NS (220 * 1000 * 1000ULL)

typedef struct { int x, y; } Point;
typedef enum { UP, DOWN, LEFT, RIGHT } Dir;

typedef struct
{
    Point body[GRID_W * GRID_H];
    int len;
    Dir dir;
    Dir next_dir;
    Point food;
    bool alive;
    bool quit;
    Uint64 last_step;
    Uint64 step_interval;
    int score;
    SDL_Window *window;
    SDL_Surface *surface;

    /* sensor state */
    SDL_Sensor *accel;
    SDL_Sensor *gyro;
    bool have_accel;
    bool have_gyro;
    float tilt_x;
    float tilt_y;
    float tilt_z;
    float gyro_z; /* yaw rate from gyro, used for a subtle turn effect */
    bool sensor_latched_x; /* hysteresis latches */
    bool sensor_latched_y;
    Uint64 last_sensor_turn;
} Game;

static void set_cell(Game *g, int cx, int cy, Uint32 col)
{
    SDL_Surface *s = g->surface;
    Uint32 *pixels = (Uint32 *)s->pixels;
    int pitch = s->pitch / 4;
    int x0 = cx * CELL, y0 = cy * CELL;
    for (int dy = 0; dy < CELL; dy++) {
        for (int dx = 0; dx < CELL; dx++) {
            int x = x0 + dx, y = y0 + dy;
            Uint32 c;
            if (dx == 0 || dy == 0 || dx == CELL - 1 || dy == CELL - 1)
                c = 0xFF0A0A12u;
            else
                c = 0xFF000000u | col;
            pixels[y * pitch + x] = c;
        }
    }
}

static void place_food(Game *g)
{
    while (1) {
        int x = rand() % GRID_W, y = rand() % GRID_H;
        bool hit = false;
        for (int i = 0; i < g->len; i++)
            if (g->body[i].x == x && g->body[i].y == y) { hit = true; break; }
        if (!hit) { g->food.x = x; g->food.y = y; return; }
    }
}

static void reset(Game *g)
{
    g->len = 3;
    g->dir = RIGHT;
    g->next_dir = RIGHT;
    g->alive = true;
    g->score = 0;
    g->step_interval = 130 * 1000 * 1000ULL;
    for (int i = 0; i < g->len; i++) {
        g->body[i].x = GRID_W / 2 - i;
        g->body[i].y = GRID_H / 2;
    }
    place_food(g);
    g->last_step = SDL_GetTicksNS();
    g->tilt_x = g->tilt_y = g->tilt_z = 0.0f;
    g->gyro_z = 0.0f;
    g->sensor_latched_x = g->sensor_latched_y = false;
    g->last_sensor_turn = 0;
}

static void try_turn(Game *g, Dir d)
{
    if ((d == UP && g->dir == DOWN) || (d == DOWN && g->dir == UP) ||
        (d == LEFT && g->dir == RIGHT) || (d == RIGHT && g->dir == LEFT))
        return;
    g->next_dir = d;
}

static void game_step(Game *g)
{
    if (!g->alive) return;
    g->dir = g->next_dir;
    Point head = g->body[0];
    switch (g->dir) {
        case UP:    head.y--; break;
        case DOWN:  head.y++; break;
        case LEFT:  head.x--; break;
        case RIGHT: head.x++; break;
    }
    if (head.x < 0 || head.x >= GRID_W || head.y < 0 || head.y >= GRID_H) {
        g->alive = false; return;
    }
    for (int i = 0; i < g->len; i++)
        if (g->body[i].x == head.x && g->body[i].y == head.y) {
            g->alive = false; return;
        }
    int grow = (head.x == g->food.x && head.y == g->food.y);
    for (int i = g->len; i > 0; i--) g->body[i] = g->body[i - 1];
    g->body[0] = head;
    if (grow) {
        g->len++;
        g->score++;
        place_food(g);
        if (g->step_interval > 50 * 1000 * 1000ULL)
            g->step_interval -= 3 * 1000 * 1000ULL;
    }
}

static void fill_rect(Game *g, int x0, int y0, int w, int h, Uint32 col)
{
    SDL_Surface *s = g->surface;
    Uint32 *pixels = (Uint32 *)s->pixels;
    int pitch = s->pitch / 4;
    Uint32 c = 0xFF000000u | col;
    for (int y = y0; y < y0 + h; y++)
        for (int x = x0; x < x0 + w; x++)
            if ((unsigned)x < (unsigned)s->w && (unsigned)y < (unsigned)s->h)
                pixels[y * pitch + x] = c;
}

/* 5x7 digits */
static const unsigned char font_digits[10][7] = {
    {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E},
    {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E},
    {0x0E,0x11,0x01,0x06,0x08,0x10,0x1F},
    {0x0E,0x11,0x01,0x06,0x01,0x11,0x0E},
    {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02},
    {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},
    {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E},
    {0x1F,0x01,0x02,0x04,0x08,0x08,0x08},
    {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E},
    {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C},
};

static void draw_char(Game *g, int ch, int x, int y, Uint32 col, int scale)
{
    const unsigned char *glyph = NULL;
    if (ch >= '0' && ch <= '9') glyph = font_digits[ch - '0'];
    if (!glyph) return;
    for (int dy = 0; dy < 7; dy++) {
        unsigned char row = glyph[dy];
        for (int dx = 0; dx < 5; dx++)
            if (row & (1 << (4 - dx)))
                fill_rect(g, x + dx * scale, y + dy * scale, scale, scale, col);
    }
}

static void draw_text(Game *g, const char *txt, int x, int y, Uint32 col, int scale)
{
    int cx = x;
    while (*txt) {
        if (*txt >= '0' && *txt <= '9') {
            draw_char(g, *txt, cx, y, col, scale);
            cx += 6 * scale;
        } else if (*txt == ' ') {
            cx += 4 * scale;
        } else {
            fill_rect(g, cx, y, 4 * scale, 7 * scale, col);
            cx += 6 * scale;
        }
        txt++;
    }
}

static void open_sensors(Game *g)
{
    g->accel = NULL;
    g->gyro = NULL;
    g->have_accel = false;
    g->have_gyro = false;

    int count = 0;
    SDL_SensorID *ids = SDL_GetSensors(&count);
    SDL_Log("Sensors: %d available", count);
    for (int i = 0; i < count; i++) {
        SDL_SensorType t = SDL_GetSensorTypeForID(ids[i]);
        const char *name = SDL_GetSensorNameForID(ids[i]);
        SDL_Log("  [%d] type=%d name='%s' id=0x%08x", i, (int)t, name ? name : "?", (unsigned)ids[i]);
        SDL_Sensor *s = SDL_OpenSensor(ids[i]);
        if (!s) { SDL_Log("    open failed: %s", SDL_GetError()); continue; }
        if (!g->accel && (t == SDL_SENSOR_ACCEL || t == SDL_SENSOR_ACCEL_L || t == SDL_SENSOR_ACCEL_R)) {
            g->accel = s;
            g->have_accel = true;
        } else if (!g->gyro && (t == SDL_SENSOR_GYRO || t == SDL_SENSOR_GYRO_L || t == SDL_SENSOR_GYRO_R)) {
            g->gyro = s;
            g->have_gyro = true;
        }
    }
    if (ids) SDL_free(ids);
    if (g->have_accel) {
        SDL_Log("Accelerometer steering: ON (tilt threshold %.1f m/s^2)", TILT_ON);
    } else {
        SDL_Log("No accelerometer; keyboard only (arrows / WASD)");
    }
}

/* Pull latest sensor data and possibly set a new direction. */
static void sensor_steer(Game *g, Uint64 now_ns)
{
    if (!g->accel) return;
    float data[3] = {0,0,0};
    if (SDL_GetSensorData(g->accel, data, 3)) {
        g->tilt_x = data[0];
        g->tilt_y = data[1];
        g->tilt_z = data[2];
    }
    if (g->gyro) {
        float gd[3] = {0,0,0};
        if (SDL_GetSensorData(g->gyro, gd, 3)) g->gyro_z = gd[2];
    }

    if (!g->alive) return;
    if (now_ns - g->last_sensor_turn < SENSOR_COOLDOWN_NS) return;

    Dir want = g->dir;
    bool have = false;

    /* X axis: left/right */
    float ax = g->tilt_x;
    if (!g->sensor_latched_x) {
        if (ax > TILT_ON)       { want = RIGHT; have = true; g->sensor_latched_x = true; }
        else if (ax < -TILT_ON) { want = LEFT;  have = true; g->sensor_latched_x = true; }
    } else if (fabsf(ax) < TILT_OFF) {
        g->sensor_latched_x = false;
    }
    /* Y axis: up/down (device-tilt). Prefer the axis with the larger
     * magnitude when both are deflected, to avoid picking at random. */
    float ay = g->tilt_y;
    Dir ywant = g->dir;
    bool yhave = false;
    if (!g->sensor_latched_y) {
        /* Web DeviceMotionEvent y: when the top of the device tilts toward
         * the user (beta positive in portrait), SDL reports +y; when tilted
         * away, -y. We want "top away" = UP, "top toward" = DOWN. */
        if (ay > TILT_ON)       { ywant = DOWN; yhave = true; g->sensor_latched_y = true; }
        else if (ay < -TILT_ON) { ywant = UP;   yhave = true; g->sensor_latched_y = true; }
    } else if (fabsf(ay) < TILT_OFF) {
        g->sensor_latched_y = false;
    }

    if (yhave && (!have || fabsf(ay) > fabsf(ax))) {
        want = ywant;
        have = yhave;
    }

    if (have) {
        try_turn(g, want);
        g->last_sensor_turn = now_ns;
    }
}

static void draw(Game *g)
{
    SDL_Surface *s = g->surface;
    Uint32 *pixels = (Uint32 *)s->pixels;
    int pitch = s->pitch / 4;

    for (int i = 0; i < s->h * pitch; i++) pixels[i] = 0xFF101018u;
    for (int y = 0; y < GRID_H; y++)
        for (int x = 0; x < GRID_W; x++)
            fill_rect(g, x*CELL+1, y*CELL+1, CELL-2, CELL-2, 0x161624);

    set_cell(g, g->food.x, g->food.y, 0xff4444);
    for (int i = 0; i < g->len; i++) {
        Uint32 col = (i == 0) ? 0x66ffaa
                              : (Uint32)(0x33cc66u - (unsigned)(i * 0x000808u) & 0x003322u);
        set_cell(g, g->body[i].x, g->body[i].y, col);
    }

    char buf[16];
    snprintf(buf, sizeof(buf), "%d", g->score);
    draw_text(g, buf, 8, 6, 0xffffff, 2);

    if (g->have_accel && g->alive) {
        int bx = WIN_W - 80, by = 8;
        fill_rect(g, bx - 2, by - 2, 72, 32, 0x202030);
        fill_rect(g, bx + 32, by,      2, 28, 0x444455);
        fill_rect(g, bx,      by + 13, 68, 2,  0x444455);
        float normx = g->tilt_x / SDL_STANDARD_GRAVITY;
        float normy = -g->tilt_y / SDL_STANDARD_GRAVITY;
        int dx = (int)(normx * 28.0f);
        int dy = (int)(normy * 12.0f);
        if (dx > 28) dx = 28; if (dx < -28) dx = -28;
        if (dy > 12) dy = 12; if (dy < -12) dy = -12;
        Uint32 dot = (fabsf(g->tilt_x) > TILT_ON || fabsf(g->tilt_y) > TILT_ON)
                     ? 0xffee55 : 0x66ffaa;
        fill_rect(g, bx + 32 + dx - 2, by + 13 + dy - 2, 5, 5, dot);
    }

    if (!g->alive) {
        for (int y = WIN_H/2 - CELL*3; y < WIN_H/2 + CELL*3; y++) {
            for (int x = 0; x < WIN_W; x++) {
                Uint32 p = pixels[y * pitch + x];
                Uint32 r  = ((p >> 16) & 0xFF) / 3;
                Uint32 g0 = ((p >>  8) & 0xFF) / 3;
                Uint32 b  = ( p        & 0xFF) / 3;
                pixels[y * pitch + x] = 0xFF000000u | (r << 16) | (g0 << 8) | b;
            }
        }
        char sbuf[8];
        snprintf(sbuf, sizeof(sbuf), "%d", g->score);
        int slen = (int)strlen(sbuf);
        int sx = (WIN_W - slen * 6 * 4) / 2;
        draw_text(g, sbuf, sx, WIN_H/2 - 14, 0xffffff, 4);
    }
    SDL_UpdateWindowSurface(g->window);
}

static void handle_key(Game *g, SDL_Scancode sc, bool down)
{
    if (!down) return;
    if (sc == SDL_SCANCODE_ESCAPE) { g->quit = true; return; }
    if (sc == SDL_SCANCODE_R && !g->alive) { reset(g); return; }
    if (!g->alive) return;
    Dir d;
    switch (sc) {
        case SDL_SCANCODE_UP:    case SDL_SCANCODE_W: d = UP;    break;
        case SDL_SCANCODE_DOWN:  case SDL_SCANCODE_S: d = DOWN;  break;
        case SDL_SCANCODE_LEFT:  case SDL_SCANCODE_A: d = LEFT;  break;
        case SDL_SCANCODE_RIGHT: case SDL_SCANCODE_D: d = RIGHT; break;
        default: return;
    }
    try_turn(g, d);
}

#if defined(SDLOP_WEB)
static Game g;

SDL_AppResult SDL_AppInit(void **appstate, int argc, char *argv[])
{
    (void)appstate; (void)argc; (void)argv;
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_SENSOR)) {
        SDL_Log("SDL_Init failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    g.window = SDL_CreateWindow("SDLop Snake (tilt or arrows)", WIN_W, WIN_H, 0);
    if (!g.window) return SDL_APP_FAILURE;
    g.surface = SDL_GetWindowSurface(g.window);
    if (!g.surface) return SDL_APP_FAILURE;
    srand((unsigned)(SDL_GetTicks() & 0x7FFFFFFF));
    reset(&g);
    open_sensors(&g);
    return SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppIterate(void *appstate)
{
    (void)appstate;
    Uint64 now = SDL_GetTicksNS();
    sensor_steer(&g, now);
    if (now - g.last_step >= g.step_interval) {
        game_step(&g);
        g.last_step = now;
    }
    draw(&g);
    return g.quit ? SDL_APP_SUCCESS : SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppEvent(void *appstate, SDL_Event *event)
{
    (void)appstate;
    switch (event->type) {
        case SDL_EVENT_QUIT:
        case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
            return SDL_APP_SUCCESS;
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP:
            handle_key(&g, event->key.scancode, event->key.down);
            if (g.quit) return SDL_APP_SUCCESS;
            break;
        default:
            break;
    }
    return SDL_APP_CONTINUE;
}

void SDL_AppQuit(void *appstate, SDL_AppResult result)
{
    (void)appstate; (void)result;
    if (g.accel) SDL_CloseSensor(g.accel);
    if (g.gyro)  SDL_CloseSensor(g.gyro);
    SDL_Log("Snake quit. Score: %d", g.score);
    SDL_Quit();
}
#else
int main(int argc, char *argv[])
{
    (void)argc; (void)argv;
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_SENSOR)) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    SDL_Window *window = SDL_CreateWindow("SDLop Snake", WIN_W, WIN_H, 0);
    if (!window) { SDL_Quit(); return 1; }
    SDL_Surface *surface = SDL_GetWindowSurface(window);
    if (!surface) { SDL_DestroyWindow(window); SDL_Quit(); return 1; }
    Game g; memset(&g, 0, sizeof(g));
    g.window = window;
    g.surface = surface;
    srand((unsigned)time(NULL));
    reset(&g);
    open_sensors(&g);
    bool done = false;
    while (!done) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            switch (e.type) {
                case SDL_EVENT_QUIT:
                case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                    done = true; break;
                case SDL_EVENT_KEY_DOWN:
                case SDL_EVENT_KEY_UP:
                    handle_key(&g, e.key.scancode, e.key.down);
                    if (g.quit) done = true;
                    break;
                default:
                    break;
            }
        }
        Uint64 now = SDL_GetTicksNS();
        sensor_steer(&g, now);
        if (now - g.last_step >= g.step_interval) { game_step(&g); g.last_step = now; }
        draw(&g);
        SDL_Delay(8);
    }
    if (g.accel) SDL_CloseSensor(g.accel);
    if (g.gyro)  SDL_CloseSensor(g.gyro);
    printf("Final score: %d\n", g.score);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
#endif


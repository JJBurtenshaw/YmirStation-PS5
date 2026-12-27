/*
 * YmirStation - a Logitech G29 steering wheel as a Saturn controller: what its reports mean, and which of the Saturn
 * controller's parts the steering, the pedals and the paddles become. src/platform/ps5_wheel_game.c reads it, src/controls.c
 * decides when it is used.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Plain C, no SDL and nothing of the PS5's: tests/test_wheel.c tries it on a PC.
 */
#ifndef SwanStationPS5_WHEEL_H
#define SwanStationPS5_WHEEL_H

#include "SwanStationPS5.h"

/* The wheel as it is now */
typedef struct
{
    float angle;        /* degrees, left negative (the G29 turns 900 lock to lock) */
    uint16_t gas, brake; /* 0 at rest, 65535 floored */
    uint32_t buttons;   /* BTN_* bits: the paddles are L1 and R1 */
} WheelState;

/* The pedals read 65535 until the wheel's first report: each counts from when it is first seen below that */
typedef struct
{
    bool gas, brake;
} WheelPedalsLive;

/* scePadReadState's data and what scePadDeviceClassParseData made of it -> the wheel. False (and the pedals wait for a
 * first report again) while no wheel is connected. */
bool wheel_connected(const uint8_t *data);
bool wheel_decode(const uint8_t *data, const uint8_t *parsed, WheelPedalsLive *live, WheelState *out);

/* The Saturn controller it plays as (Settings > Controls > Player 1 controller, or by the game: wheel_layout) */
enum WheelPad
{
    WHEEL_CONTROL_PAD,  /* steering on the D-pad */
    WHEEL_3D_PAD,       /* steering on the stick, the pedals on the analog R and L */
    WHEEL_ARCADE_RACER, /* the Saturn's own wheel */
};

/* What the pedals and paddles press: BTN_* numbers, -1 for nothing */
typedef struct
{
    int pad;               /* enum WheelPad */
    int gas, brake;
    int brake_light;       /* pressed instead of `brake` while the pedal is only part of the way down */
    int paddle_l, paddle_r; /* gear down, gear up */
} WheelLayout;

/* Whether the game takes the Arcade Racer: its disc says so (`codes`, its header's: S), or it is known to. */
bool wheel_game(const char *title, const char *codes);
/* The controller that suits the game best with a wheel. */
int wheel_best_pad(const char *title, const char *codes);
/* What the wheel presses on `pad` in this game, with the choices of Settings > Controls (Wheel gas, brake and paddles;
 * 0: automatic). */
WheelLayout wheel_layout(int pad, const char *title, int gas, int brake, int paddles);

/* The wheel's own buttons, but not the paddles and L2 / R2, which wheel_apply gives their parts in a game */
#define WHEEL_DRIVE_BUTTONS (BIT(BTN_L1) | BIT(BTN_R1) | BIT(BTN_L2) | BIT(BTN_R2))
/* The steering, pedals and paddles onto player 1's controller. `range`: degrees lock to lock. The controller's own
 * stick, triggers and buttons still work. */
void wheel_apply(PadState *p, const WheelState *w, const WheelLayout *l, int range);

#endif

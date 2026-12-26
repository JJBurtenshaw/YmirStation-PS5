/*
 * YmirStation - a Logitech G29 steering wheel as a Saturn controller (wheel.h).
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * How the console reports the wheel (the offsets, the buttons in the DualSense's bits) comes from Shadow1363's
 * WheelSupport (https://github.com/Shadow1363/WheelSupport, GPL-3.0-or-later) and thenayr's VIVR
 * (https://github.com/thenayr/vivr, GPL-3.0), by way of Supermodel-PS5's PS5Wheel.cpp.
 */
#include "wheel.h"

#include <ctype.h>
#include <math.h>
#include <string.h>

/* ---------------------------------------------------------------- the console's report */

#define DATA_CONNECTED 0x4c /* in scePadReadState's data */
/* in scePadDeviceClassParseData's, for a wheel */
#define PARSED_VALID 0x04
#define PARSED_ANGLE 0x08
#define PARSED_GAS 0x0e
#define PARSED_BRAKE 0x10

static const struct
{
    uint32_t bit;
    int button;
} WHEEL_BUTTONS[] = {
    {0x4000, BTN_CROSS}, {0x2000, BTN_CIRCLE}, {0x8000, BTN_SQUARE}, {0x1000, BTN_TRIANGLE},
    {0x0400, BTN_L1},    {0x0800, BTN_R1},     {0x0100, BTN_L2},     {0x0200, BTN_R2},
    {0x0008, BTN_START}, {0x0002, BTN_L3},     {0x0004, BTN_R3},     {0x0010, BTN_UP},
    {0x0020, BTN_RIGHT}, {0x0040, BTN_DOWN},   {0x0080, BTN_LEFT},
};

static uint16_t pedal(uint16_t raw, bool *live)
{
    if (raw < 0xff00)
        *live = true;
    return *live ? raw : 0;
}

bool wheel_connected(const uint8_t *data)
{
    return data[DATA_CONNECTED] != 0;
}

bool wheel_decode(const uint8_t *data, const uint8_t *parsed, WheelPedalsLive *live, WheelState *out)
{
    memset(out, 0, sizeof(*out));
    if (!wheel_connected(data) || !parsed[PARSED_VALID])
    {
        live->gas = live->brake = false;
        return false;
    }
    uint32_t bits;
    uint16_t gas, brake;
    memcpy(&bits, data, sizeof(bits));
    memcpy(&out->angle, parsed + PARSED_ANGLE, sizeof(out->angle));
    memcpy(&gas, parsed + PARSED_GAS, sizeof(gas));
    memcpy(&brake, parsed + PARSED_BRAKE, sizeof(brake));
    if (!(out->angle > -3600.0f && out->angle < 3600.0f)) /* (not a number, too) */
        out->angle = 0.0f;
    out->gas = pedal(gas, &live->gas);
    out->brake = pedal(brake, &live->brake);
    /* (bit 31, which libScePad sets after the PS button, is none of these) */
    for (size_t i = 0; i < sizeof(WHEEL_BUTTONS) / sizeof(WHEEL_BUTTONS[0]); ++i)
        if (bits & WHEEL_BUTTONS[i].bit)
            out->buttons |= BIT(WHEEL_BUTTONS[i].button);
    return true;
}

/* ---------------------------------------------------------------- the games */

/* The Saturn's buttons on the RetroPad, as cores/ymir/ymir_libretro.cpp reads them */
enum
{
    SAT_A = BTN_CROSS,
    SAT_B = BTN_CIRCLE,
    SAT_C = BTN_R1,
    SAT_X = BTN_SQUARE,
    SAT_Y = BTN_TRIANGLE,
    SAT_Z = BTN_L1,
    SAT_L = BTN_L2,
    SAT_R = BTN_R2,
};

/* Games whose wheel controls are known. All take the Arcade Racer with C the gas, Z the brake and its shift levers, which
 * are the D-pad's up (gear down) and down (gear up). */
typedef struct
{
    const char *title, *also; /* both in the game's title, whatever the case */
    bool analog_pad;          /* plays better as the 3D Control Pad: its R and L are analog gas and brake */
    int down, up;             /* the gears on the 3D Control Pad */
    int brake_light;          /* the Arcade Racer's light brake */
} WheelGame;

static const WheelGame GAMES[] = {
    {"Daytona USA", "Circuit Edition", true, SAT_B, SAT_Y, -1},
    {"Daytona USA", "C.C.E", true, SAT_B, SAT_Y, -1}, /* the Net Link Edition */
    {"Daytona USA", "CCE", true, SAT_B, SAT_Y, -1},
    {"Sega Touring Car", NULL, true, SAT_Y, SAT_B, SAT_Y},
    {"Daytona USA", NULL, false, -1, -1, -1},
    {"Sega Rally", NULL, false, -1, -1, SAT_Y},
};

static bool contains(const char *text, const char *part)
{
    const size_t n = strlen(part);
    for (; *text; ++text)
    {
        size_t i = 0;
        while (i < n && text[i] && tolower((unsigned char)text[i]) == tolower((unsigned char)part[i]))
            ++i;
        if (i == n)
            return true;
    }
    return false;
}

static const WheelGame *known_game(const char *title)
{
    for (size_t i = 0; title && i < sizeof(GAMES) / sizeof(GAMES[0]); ++i)
        if (contains(title, GAMES[i].title) && (!GAMES[i].also || contains(title, GAMES[i].also)))
            return &GAMES[i];
    return NULL;
}

bool wheel_game(const char *title, const char *codes)
{
    return (codes && strchr(codes, 'S')) || known_game(title);
}

int wheel_best_pad(const char *title, const char *codes)
{
    const WheelGame *g = known_game(title);
    if (g)
        return g->analog_pad ? WHEEL_3D_PAD : WHEEL_ARCADE_RACER;
    if (codes && strchr(codes, 'S'))
        return WHEEL_ARCADE_RACER;
    if (codes && strchr(codes, 'E'))
        return WHEEL_3D_PAD;
    return WHEEL_CONTROL_PAD;
}

WheelLayout wheel_layout(int pad, const char *title, int gas, int brake, int paddles)
{
    static const int BUTTONS[] = {SAT_A, SAT_B, SAT_C, SAT_X, SAT_Y, SAT_Z, SAT_L, SAT_R};
    const WheelGame *g = known_game(title);
    WheelLayout l = {pad, SAT_C, SAT_B, -1, SAT_L, SAT_R}; /* the Control Pad: C and B, L and R in most games */
    if (pad == WHEEL_3D_PAD)
        l = (WheelLayout){pad, SAT_R, SAT_L, -1, g && g->analog_pad ? g->down : SAT_B, g && g->analog_pad ? g->up : SAT_Y};
    else if (pad == WHEEL_ARCADE_RACER)
        l = (WheelLayout){pad, SAT_C, SAT_Z, g ? g->brake_light : -1, BTN_UP, BTN_DOWN};
    if (gas > 0 && gas <= 8)
        l.gas = BUTTONS[gas - 1];
    if (brake > 0 && brake <= 8)
    {
        l.brake = BUTTONS[brake - 1];
        l.brake_light = -1;
    }
    if (paddles == 1)
        l.paddle_l = BTN_UP, l.paddle_r = BTN_DOWN;
    else if (paddles == 2)
        l.paddle_l = BTN_DOWN, l.paddle_r = BTN_UP;
    else if (paddles == 3)
        l.paddle_l = SAT_L, l.paddle_r = SAT_R;
    else if (paddles == 4)
        l.paddle_l = SAT_B, l.paddle_r = SAT_Y;
    else if (paddles == 5)
        l.paddle_l = SAT_Y, l.paddle_r = SAT_B;
    return l;
}

/* ---------------------------------------------------------------- playing */

#define PEDAL_PRESSED 0x3000 /* about a fifth of the way: a foot resting on it presses nothing */
#define PEDAL_FULL 0x9000    /* the brake past its light part; the 3D Control Pad's R and L click about here too */

static void press(PadState *p, int button)
{
    if (button >= 0)
        p->buttons |= BIT(button);
}

/* A pedal on `button`: the 3D Control Pad's R and L as far as it is pressed, any other from a fifth of the way */
static void apply_pedal(PadState *p, const WheelLayout *l, uint16_t value, int button, int light)
{
    if (l->pad == WHEEL_3D_PAD && (button == SAT_L || button == SAT_R))
    {
        uint8_t *trigger = button == SAT_L ? &p->l2 : &p->r2;
        const uint8_t travel = (uint8_t)(value >> 8);
        if (travel > *trigger)
            *trigger = travel;
        if (value >= PEDAL_FULL)
            press(p, button);
    }
    else if (value >= PEDAL_PRESSED)
        press(p, light >= 0 && value < PEDAL_FULL ? light : button);
}

void wheel_apply(PadState *p, const WheelState *w, const WheelLayout *l, int range)
{
    const uint32_t dpad = p->buttons;
    float turn = range > 0 ? w->angle / ((float)range * 0.5f) : 0.0f;
    turn = turn > 1.0f ? 1.0f : turn < -1.0f ? -1.0f : turn;
    const int steer = (int)lroundf(turn * 32767.0f);
    if (p->lx > -8000 && p->lx < 8000) /* the controller's own stick, while it is pushed */
        p->lx = (int16_t)steer;
    if (l->pad == WHEEL_CONTROL_PAD)
    {
        if (steer < -4000)
            press(p, BTN_LEFT);
        else if (steer > 4000)
            press(p, BTN_RIGHT);
    }
    else if (l->pad == WHEEL_ARCADE_RACER)
    {
        /* the Arcade Racer's left and right are the wheel's: the D-pad turns it all the way, for the menus */
        if (dpad & BIT(BTN_LEFT))
            p->lx = -32767;
        else if (dpad & BIT(BTN_RIGHT))
            p->lx = 32767;
    }
    /* the wheel's own R2 and L2: the pedals floored */
    apply_pedal(p, l, w->buttons & BIT(BTN_R2) ? 0xffff : w->gas, l->gas, -1);
    apply_pedal(p, l, w->buttons & BIT(BTN_L2) ? 0xffff : w->brake, l->brake, l->brake_light);
    if (w->buttons & BIT(BTN_L1))
        press(p, l->paddle_l);
    if (w->buttons & BIT(BTN_R1))
        press(p, l->paddle_r);
}

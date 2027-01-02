/*
 * YmirStation - src/wheel.c on a PC: the G29's reports read, and what it presses on each Saturn controller.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 *   make test-wheel
 */
#include "wheel.h"

#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(cond)                                                                                                    \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(cond))                                                                                                   \
        {                                                                                                              \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                                     \
            ++failures;                                                                                                \
        }                                                                                                              \
    } while (0)

static uint8_t data[0x400], parsed[0x40];

static void report(bool connected, uint32_t buttons, float angle, uint16_t gas, uint16_t brake)
{
    memset(data, 0, sizeof(data));
    memset(parsed, 0, sizeof(parsed));
    memcpy(data, &buttons, 4);
    data[0x4c] = connected;
    parsed[4] = connected;
    memcpy(parsed + 0x08, &angle, 4);
    memcpy(parsed + 0x0e, &gas, 2);
    memcpy(parsed + 0x10, &brake, 2);
}

static PadState drive(int pad, const char *title, WheelState w)
{
    PadState p;
    memset(&p, 0, sizeof(p));
    const WheelLayout l = wheel_layout(pad, title, 0, 0, 0);
    wheel_apply(&p, &w, &l, 270);
    return p;
}

static void test_decode(void)
{
    WheelPedalsLive live = {false, false};
    WheelState w;
    /* before the first report both pedals read floored: at rest until seen below that, each on its own */
    report(true, 0, 0.0f, 65535, 65535);
    CHECK(wheel_decode(data, parsed, &live, &w) && w.gas == 0 && w.brake == 0);
    report(true, 0, 0.0f, 100, 65535);
    CHECK(wheel_decode(data, parsed, &live, &w) && w.gas == 100 && w.brake == 0);
    report(true, 0, 0.0f, 65535, 0);
    CHECK(wheel_decode(data, parsed, &live, &w) && w.gas == 65535 && w.brake == 0);
    /* unplugged: false, and the pedals wait again */
    report(false, 0, 0.0f, 0, 0);
    CHECK(!wheel_decode(data, parsed, &live, &w) && !live.gas && !live.brake);
    /* the buttons, with bit 31 as libScePad leaves it after the PS button */
    report(true, 0x80004000u | 0x0800 | 0x0008 | 0x0080, -45.5f, 0, 0);
    CHECK(wheel_decode(data, parsed, &live, &w));
    CHECK(w.buttons == (BIT(BTN_CROSS) | BIT(BTN_R1) | BIT(BTN_START) | BIT(BTN_LEFT)));
    CHECK(w.angle == -45.5f);
}

static void test_games(void)
{
    CHECK(wheel_game("Some Racer", "JAS") && !wheel_game("NiGHTS into Dreams...", "JAE") && !wheel_game("", ""));
    CHECK(wheel_game("Sega Rally Championship", "J")); /* known, whatever its disc says */
    CHECK(wheel_best_pad("DAYTONA USA", "JS") == WHEEL_ARCADE_RACER);
    CHECK(wheel_best_pad("Daytona USA - Championship Circuit Edition", "JSE") == WHEEL_3D_PAD);
    CHECK(wheel_best_pad("Daytona USA - C.C.E. Net Link Edition", "JSE") == WHEEL_3D_PAD);
    CHECK(wheel_best_pad("Sega Touring Car Championship", "JSE") == WHEEL_3D_PAD);
    CHECK(wheel_best_pad("Some Racer", "JSE") == WHEEL_ARCADE_RACER);
    CHECK(wheel_best_pad("Some Game", "JE") == WHEEL_3D_PAD);
    CHECK(wheel_best_pad("Some Game", "J") == WHEEL_CONTROL_PAD);
}

static void test_arcade_racer(void)
{
    const char *const title = "Daytona USA";
    PadState p = drive(WHEEL_ARCADE_RACER, title, (WheelState){.angle = 0});
    CHECK(p.lx == 0 && p.buttons == 0);
    p = drive(WHEEL_ARCADE_RACER, title, (WheelState){.angle = -135.0f, .gas = 65535});
    CHECK(p.lx == -32767 && p.buttons == BIT(BTN_R1)); /* C */
    p = drive(WHEEL_ARCADE_RACER, title, (WheelState){.angle = 67.5f, .brake = 0x4000});
    CHECK(p.lx > 16000 && p.lx < 16800 && p.buttons == BIT(BTN_L1)); /* half way, Z */
    p = drive(WHEEL_ARCADE_RACER, title, (WheelState){.angle = 400.0f, .gas = 0x1000});
    CHECK(p.lx == 32767 && p.buttons == 0); /* past the range; a foot resting on the gas */
    p = drive(WHEEL_ARCADE_RACER, title, (WheelState){.buttons = BIT(BTN_L1)});
    CHECK(p.buttons == BIT(BTN_UP)); /* gear down */
    p = drive(WHEEL_ARCADE_RACER, title, (WheelState){.buttons = BIT(BTN_R1)});
    CHECK(p.buttons == BIT(BTN_DOWN)); /* gear up */
    /* Sega Rally's light brake is Y, on its own */
    p = drive(WHEEL_ARCADE_RACER, "Sega Rally Championship", (WheelState){.brake = 0x4000});
    CHECK(p.buttons == BIT(BTN_TRIANGLE));
    p = drive(WHEEL_ARCADE_RACER, "Sega Rally Championship", (WheelState){.brake = 0xc000});
    CHECK(p.buttons == BIT(BTN_L1));
    /* the D-pad works the menus, and the controller's own stick beats the wheel */
    const WheelLayout l = wheel_layout(WHEEL_ARCADE_RACER, title, 0, 0, 0);
    const WheelState right = {.angle = 100.0f};
    memset(&p, 0, sizeof(p));
    p.buttons = BIT(BTN_LEFT);
    wheel_apply(&p, &right, &l, 270);
    CHECK(p.lx == -32767);
    memset(&p, 0, sizeof(p));
    p.lx = -20000;
    wheel_apply(&p, &right, &l, 270);
    CHECK(p.lx == -20000);
}

static void test_other_pads(void)
{
    PadState p = drive(WHEEL_3D_PAD, "Daytona USA - Championship Circuit Edition",
                       (WheelState){.gas = 0x4000, .brake = 65535, .buttons = BIT(BTN_R1)});
    CHECK(p.r2 == 0x40 && p.l2 == 0xff);
    CHECK(p.buttons == (BIT(BTN_L2) | BIT(BTN_TRIANGLE))); /* the brake's L clicks, the gas's R not yet; Y gear up */
    p = drive(WHEEL_3D_PAD, "Sega Touring Car Championship", (WheelState){.buttons = BIT(BTN_R1) | BIT(BTN_R2)});
    CHECK(p.r2 == 0xff && p.buttons == (BIT(BTN_R2) | BIT(BTN_CIRCLE))); /* the wheel's R2: the gas floored */
    p = drive(WHEEL_CONTROL_PAD, "", (WheelState){.angle = -30.0f, .gas = 65535, .brake = 65535, .buttons = BIT(BTN_L1)});
    CHECK(p.buttons == (BIT(BTN_LEFT) | BIT(BTN_R1) | BIT(BTN_CIRCLE) | BIT(BTN_L2)));
    p = drive(WHEEL_CONTROL_PAD, "", (WheelState){.angle = 5.0f});
    CHECK(p.buttons == 0); /* near the middle: straight on */
}

static void test_choices(void)
{
    WheelLayout l = wheel_layout(WHEEL_ARCADE_RACER, "Sega Rally Championship", 1, 2, 2);
    CHECK(l.gas == BTN_CROSS && l.brake == BTN_CIRCLE && l.brake_light == -1);
    CHECK(l.paddle_l == BTN_DOWN && l.paddle_r == BTN_UP);
    l = wheel_layout(WHEEL_CONTROL_PAD, "", 8, 7, 5);
    CHECK(l.gas == BTN_R2 && l.brake == BTN_L2 && l.paddle_l == BTN_TRIANGLE && l.paddle_r == BTN_CIRCLE);
}

int main(void)
{
    test_decode();
    test_games();
    test_arcade_racer();
    test_other_pads();
    test_choices();
    printf(failures ? "wheel: %d failed\n" : "wheel: all passed\n", failures);
    return failures != 0;
}

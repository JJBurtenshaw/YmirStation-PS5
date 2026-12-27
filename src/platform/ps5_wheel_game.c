/*
 * YmirStation - the steering wheel (a Logitech G29) in the games driven with one, as libScePad gives it: on a user's
 * special port, device class 6, read by a thread of its own. In the shelf and the menus of the other games ps5_wheel.c,
 * every Station app's, reads it instead.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * From Supermodel-PS5's PS5Wheel.cpp. How the console reports the wheel was found by Shadow1363's WheelSupport
 * (https://github.com/Shadow1363/WheelSupport, GPL-3.0-or-later) and thenayr's VIVR (https://github.com/thenayr/vivr,
 * GPL-3.0).
 */
#include "platform.h"

#if defined(__PROSPERO__) && defined(SwanStationPS5_CORE_YMIR)
#include <pthread.h>
#include <string.h>

#define PAD_TYPE_SPECIAL 2 /* the port wheels and sticks are on */
#define CLASS_WHEEL 6      /* scePadGetControllerInformation's device class, at 0x10 */
#define ERR_ALREADY_OPEN 0x80920004u

int sceUserServiceGetLoginUserIdList(int ids[4]);
int scePadOpen(int user_id, int type, int index, const void *param);
int scePadClose(int handle);
int scePadGetHandle(int user_id, int type, int index);
int scePadReadState(int handle, void *data);
int scePadGetControllerInformation(int handle, void *info);
int scePadDeviceClassParseData(int handle, const void *data, void *out);

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
static bool started, active, connected;
static WheelState state;

static bool is_active(void)
{
    pthread_mutex_lock(&lock);
    const bool on = active;
    pthread_mutex_unlock(&lock);
    return on;
}

static void publish(bool on, const WheelState *now)
{
    pthread_mutex_lock(&lock);
    connected = on;
    if (on)
        state = *now;
    pthread_mutex_unlock(&lock);
}

/* `ms` of waiting, cut short when the wheel is no longer wanted */
static void pause_ms(int ms)
{
    for (; ms > 0 && is_active(); ms -= 50)
        plat_sleep_us(50000);
}

/* The wheel's handle, -1 without one. `ours`: opened here, so to be closed here */
static int wheel_open(bool say, bool *ours)
{
    int ids[4] = {-1, -1, -1, -1};
    if (sceUserServiceGetLoginUserIdList(ids) != 0)
        return -1;
    for (int k = 0; k < 4; ++k)
    {
        if (ids[k] == -1)
            continue;
        *ours = true;
        int h = scePadOpen(ids[k], PAD_TYPE_SPECIAL, 0, NULL);
        if ((unsigned)h == ERR_ALREADY_OPEN)
        {
            h = scePadGetHandle(ids[k], PAD_TYPE_SPECIAL, 0);
            *ours = false;
        }
        if (h < 0)
        {
            if (say)
                SwanStationPS5_log("[ps5-wheel] user %d has no special port (0x%08x)", k + 1, (unsigned)h);
            continue;
        }
        _Alignas(16) uint8_t info[0x100];
        memset(info, 0, sizeof(info));
        const int err = scePadGetControllerInformation(h, info);
        int device = -1;
        memcpy(&device, info + 0x10, sizeof(device));
        if (err == 0 && device == CLASS_WHEEL)
        {
            SwanStationPS5_log("[ps5-wheel] user %d's steering wheel, handle %d", k + 1, h);
            return h;
        }
        if (say)
            SwanStationPS5_log("[ps5-wheel] user %d's special port is device class %d (0x%08x), not a wheel (yet)", k + 1,
                               device, (unsigned)err);
        if (*ours)
            scePadClose(h);
    }
    return -1;
}

static void wheel_read(int h)
{
    WheelPedalsLive live = {false, false};
    bool was = false;
    while (is_active())
    {
        _Alignas(16) uint8_t data[0x400], parsed[0x40];
        memset(data, 0, sizeof(data));
        memset(parsed, 0, sizeof(parsed));
        const int err = scePadReadState(h, data);
        if (err != 0)
        {
            SwanStationPS5_log("[ps5-wheel] reading it failed (0x%08x): looked for again", (unsigned)err);
            return;
        }
        if (wheel_connected(data) && scePadDeviceClassParseData(h, data, parsed) != 0)
            memset(parsed, 0, sizeof(parsed)); /* not valid */
        WheelState now;
        const bool on = wheel_decode(data, parsed, &live, &now);
        if (on != was)
            SwanStationPS5_log("[ps5-wheel] %s", on ? "connected" : "disconnected");
        was = on;
        publish(on, &now);
        plat_sleep_us(4000);
    }
}

static void *wheel_main(void *arg)
{
    (void)arg;
    bool say = true; /* what each port holds, once a game */
    for (;;)
    {
        pthread_mutex_lock(&lock);
        while (!active)
        {
            say = true;
            pthread_cond_wait(&wake, &lock);
        }
        pthread_mutex_unlock(&lock);
        plat_sleep_us(100000); /* ps5_wheel.c, reading it in the shelf, lets go of it first */
        /* the console can take some seconds to say the port holds a wheel: looked for until it does */
        bool ours = false;
        const int h = wheel_open(say, &ours);
        say = false;
        if (h < 0)
        {
            pause_ms(5000);
            continue;
        }
        wheel_read(h);
        publish(false, NULL);
        if (ours)
            scePadClose(h);
        pause_ms(2000);
    }
    return NULL;
}

void plat_wheel_active(bool on)
{
    pthread_mutex_lock(&lock);
    active = on;
    /* a thread of its own: a libScePad call that hangs, as one can on the special port, holds up only the wheel */
    if (on && !started)
    {
        pthread_t thread;
        started = pthread_create(&thread, NULL, wheel_main, NULL) == 0;
        if (started)
            pthread_detach(thread);
        else
            SwanStationPS5_log("[ps5-wheel] no thread to read it");
    }
    pthread_cond_signal(&wake);
    pthread_mutex_unlock(&lock);
}

bool plat_wheel_get(WheelState *out)
{
    pthread_mutex_lock(&lock);
    const bool on = active && connected;
    if (on)
        *out = state;
    pthread_mutex_unlock(&lock);
    return on;
}

#else

void plat_wheel_active(bool on)
{
    (void)on;
}

bool plat_wheel_get(WheelState *out)
{
    (void)out;
    return false;
}

#endif

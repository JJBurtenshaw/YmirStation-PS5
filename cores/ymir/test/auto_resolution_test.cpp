// SPDX-License-Identifier: GPL-3.0-or-later
// Internal resolution's Auto (auto_resolution.hpp) against made-up games: g++ -std=c++20 auto_resolution_test.cpp
#include "../auto_resolution.hpp"

#include <cstdio>
#include <functional>

using namespace auto_resolution;

namespace {
constexpr double kPeriod = 16.683;
int failures = 0;

struct Result {
    int scale, changes, late, latest; // late: frames over 14 ms; latest: the last of them
};

Result Play(Controller &auto_, int frames, const std::function<double(int frame, int scale)> &cost) {
    Result r{0, 0, 0, -1};
    for (int i = 0; i < frames; ++i) {
        const double ms = cost(i, auto_.Scale());
        if (ms > 14) {
            ++r.late;
            r.latest = i;
        }
        r.changes += auto_.Frame(ms, kPeriod) != Change::None;
    }
    r.scale = auto_.Scale();
    return r;
}

void Check(const char *name, bool ok, const Result &r) {
    std::printf("%s %s: %dx after %d changes, %d late frames, the last at %d\n", ok ? "ok  " : "FAIL", name, r.scale,
                r.changes, r.late, r.latest);
    failures += !ok;
}
} // namespace

int main() {
    { // a light game stays at the highest
        Controller c;
        const auto r = Play(c, 3600, [](int, int s) { return 4.0 + 1.5 * s; });
        Check("light", r.scale == 4 && r.changes == 0, r);
    }
    { // Sega Rally in beta3: 4.7 ms at 1x, 14 at 4x
        Controller c;
        const auto r = Play(c, 36000, [](int, int s) { return 4.7 + 3.1 * (s - 1) + (s == 4 ? 0.3 : 0); });
        Check("too much at 4x", r.scale == 3 && r.late < 250 && r.changes < 20, r);
    }
    { // every second frame heavy: its average is fine, half its frames are late
        Controller c;
        const auto r = Play(c, 3600, [](int i, int s) { return i % 2 ? 6.0 : 4.0 + 3.0 * s; });
        Check("heavy every second frame", r.scale == 3 && r.late < 90, r);
    }
    { // a heavy stretch, then light again: back up
        Controller c;
        const auto r = Play(c, 6000, [](int i, int s) { return (i < 1200 ? 6.0 : 2.0) + 2.5 * (s - 1); });
        Check("heavy, then light", r.scale == 4 && r.late == 0, r);
    }
    { // changes its mind every 8 s: it doesn't follow for ever
        Controller c;
        const auto r = Play(c, 60 * 600, [](int i, int s) { return (i / 480 % 2 ? 7.5 : 3.0) + 2.5 * (s - 1); });
        Check("back and forth", r.changes < 30, r);
    }
    { // the game itself is slow, whatever the resolution
        Controller c;
        const auto r = Play(c, 3600, [](int, int) { return 15.0; });
        Check("slow whatever the resolution", r.scale == 4 && r.changes < 14, r);
    }
    { // slow at every resolution, less so at the lowest: that one
        Controller c;
        const auto r = Play(c, 3600, [](int, int s) { return 15.0 + s; });
        Check("slow, more so when higher", r.scale == 1 && r.changes == 3, r);
    }
    { // doubled both ways by the Saturn: the highest, a step between, or its own; and the other kind keeps its own
        Controller c;
        c.SetPicture(true, true);
        auto r = Play(c, 1200, [](int, int s) { return s > 1 ? 15.0 : 12.9; });
        Check("high resolution, too much", r.scale == 1 && r.changes == 2, r);
        c.SetPicture(false, false);
        r = Play(c, 1200, [](int, int s) { return 2.0 * s; });
        Check("then an ordinary picture", r.scale == 4 && r.changes == 0, r);
        c.SetPicture(true, true);
        Check("and back", c.Scale() == 1, {c.Scale(), 0, 0, -1});
    }
    { // Virtua Fighter 2 in beta4: a hitch as a fight loads, over a game that is close to the limit; it comes back
        Controller c;
        c.SetPicture(true, true);
        auto r = Play(c, 1500, [](int i, int s) { return i > 300 && i < 360 ? 18.0 : s == 4 ? 12.6 : s == 2 ? 12.3 : 12.0; });
        Check("a hitch", r.changes > 0, r);
        r = Play(c, 60 * 60, [](int, int s) { return s == 4 ? 12.6 : s == 2 ? 12.3 : 12.0; });
        Check("back up after it", r.scale == 4, r);
        r = Play(c, 3000, [](int i, int s) { return i > 300 && i < 320 ? 30.0 : s == 4 ? 12.6 : 12.0; });
        Check("a short one", r.changes == 0, r);
    }
    { // a few long frames (loading, a save) change nothing
        Controller c;
        const auto r = Play(c, 3600, [](int i, int s) { return i % 300 < 3 ? 40.0 : 4.0 + 1.5 * s; });
        Check("a few long frames", r.scale == 4 && r.changes == 0, r);
    }
    return failures != 0;
}

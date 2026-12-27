// SPDX-License-Identifier: GPL-3.0-or-later
// Internal resolution's Auto: the highest one the console draws in time.
//
// It starts at the highest and measures every frame. Over the time there is, it steps down within a second or so; it
// steps up again only after a long stretch with room for what that step cost before, and waits longer each time a step
// up turns out too much. What a step cost counts for less as time goes by: it may have been the game loading. Each kind of picture (ordinary, high-resolution, interlaced) keeps its own, as one game shows
// several: a menu in high resolution, then the game.
#pragma once

#include <algorithm>
#include <array>
#include <functional>

namespace auto_resolution {

// Shares of a frame's time (16.7 ms at 60 Hz). The core's part isn't all of it: the picture still goes to the screen
// after. On the PS5, a game at 12.3 to 13.3 ms a frame was on time, and one at 14 ms late in every frame.
inline constexpr double kAverageLimit = 0.82; // stepping down: the average over kWindow is above this,
inline constexpr double kFrameLimit = 0.85;   // or kSlowFrames of the last window's frames are above this
inline constexpr double kRoom = 0.77;         // stepping up: what the heavier frames should take higher up is below this
inline constexpr double kNoGain = 0.04;       // a lower one that saves less than this doesn't help

inline constexpr int kWindow = 60;
inline constexpr int kSlowFrames = 12;
inline constexpr int kSettle = 10;       // frames after a change that aren't counted: it allocates and fills caches
inline constexpr int kSettlePicture = 60; // and after the kind of picture changes: the game is loading what it shows
inline constexpr int kOverWindows = 2;   // over the time, in a row, before a step down: not for a hitch
inline constexpr int kCalmWindows = 5;   // with room, before a step up
inline constexpr int kMaxCalmWindows = 160;
inline constexpr int kTrialWindows = 10; // a step up undone within these was too much
inline constexpr int kFirstPin = 1200;    // frames without stepping down after it didn't help, doubled each time
inline constexpr int kMaxPin = 9600;

enum class Change { None, Slow, Room, NoGain };

class Controller {
public:
    // The picture drawn next: whether the Saturn itself already doubles it across and down.
    void SetPicture(bool wide, bool tall) {
        const int kind = (wide ? 1 : 0) + (tall ? 2 : 0);
        if (kind != m_kind) {
            m_kind = kind;
            Restart();
            m_settle = kSettlePicture;
        }
    }

    int Scale() const {
        return m_kinds[m_kind].scale;
    }

    // The average of the window the last change was decided on, in the unit of Frame's times.
    double Average() const {
        return m_average;
    }

    // A frame took `time` of the `period` there is.
    Change Frame(double time, double period) {
        if (m_settle > 0) {
            --m_settle;
            return Change::None;
        }
        const double share = time / period;
        m_sum += share;
        m_capped += std::min(share, 1.0); // a few very long frames are not a slow game
        m_slow += share > kFrameLimit;
        m_shares[m_frames++] = share;
        const bool full = m_frames >= kWindow;
        if (!full && m_slow < kSlowFrames) {
            return Change::None;
        }
        const double average = m_sum / m_frames;
        const bool over = m_slow >= kSlowFrames || m_capped / m_frames > kAverageLimit;
        const double heavy = Heavy();
        const int frames = m_frames;
        m_average = average * period;
        m_sum = m_capped = 0;
        m_slow = m_frames = 0;
        return Decide(m_kinds[m_kind], heavy, over, frames);
    }

private:
    struct Kind {
        int scale = 4;
        std::array<double, 5> cost{};  // of each scale, over the one below it
        double before = 0;             // the heavier frames before the last step down, until its cost is known
        double descentCost = 0;        // the heavier frames where this way down started
        bool descending = false;
        int over = 0;                  // windows over the time, in a row
        int calm = 0;                  // windows with room, in a row
        int wait = kCalmWindows;       // how many a step up takes
        int trial = 0;                 // windows left of the last step up's trial
        int pinned = 0;                // frames left without stepping down: it didn't help
        int pin = kFirstPin;           // how many the next time
    };

    // The window's heavier half on average, without its few longest: many games draw only every second or third frame,
    // which the average of all of them hides.
    double Heavy() {
        std::sort(m_shares.begin(), m_shares.begin() + m_frames, std::greater<>());
        const int first = m_frames / 16, last = std::max(m_frames / 2, first + 1);
        double sum = 0;
        for (int i = first; i < last; ++i) {
            sum += m_shares[i];
        }
        return sum / (last - first);
    }

    // A picture doubled both ways is drawn at the same size by 3x and 4x.
    int Below(int scale) const {
        return m_kind == 3 && scale == 4 ? 2 : scale - 1;
    }
    int Above(int scale) const {
        return m_kind == 3 && scale == 2 ? 4 : scale + 1;
    }

    void Restart() {
        m_sum = m_capped = 0;
        m_slow = m_frames = 0;
        m_settle = kSettle;
        m_kinds[m_kind].before = 0;
        m_kinds[m_kind].descending = false;
        m_kinds[m_kind].over = m_kinds[m_kind].calm = 0;
    }

    Change Decide(Kind &kind, double heavy, bool over, int frames) {
        if (kind.before > 0) { // the first window after a step down
            kind.cost[Above(kind.scale)] = std::max(kind.before - heavy, 0.0);
            kind.before = 0;
        }
        if (over) {
            kind.calm = 0;
            if (++kind.over < kOverWindows && kind.trial == 0 && !kind.descending) {
                return Change::None;
            }
            if (kind.pinned > 0) {
                kind.pinned -= frames;
                return Change::None;
            }
            if (kind.scale == 1) {
                // Too slow at the Saturn's own too, and by as much: the game is what's slow. Higher costs nothing then.
                if (kind.descending && kind.descentCost - heavy < kNoGain) {
                    kind.descending = false;
                    kind.scale = 4;
                    kind.pinned = kind.pin;
                    kind.pin = std::min(kind.pin * 2, kMaxPin);
                    m_settle = kSettle;
                    return Change::NoGain;
                }
                kind.descending = false;
                return Change::None;
            }
            if (kind.trial > 0) {
                kind.wait = std::min(kind.wait * 2, kMaxCalmWindows);
                kind.trial = 0;
            }
            if (!kind.descending) {
                kind.descending = true;
                kind.descentCost = heavy;
            }
            kind.before = heavy;
            kind.scale = Below(kind.scale);
            m_settle = kSettle;
            return Change::Slow;
        }
        kind.descending = false;
        kind.over = 0;
        kind.pinned = std::max(kind.pinned - frames, 0);
        if (kind.trial > 0 && --kind.trial == 0) {
            kind.wait = std::max(kind.wait / 2, kCalmWindows); // it held
        }
        if (kind.scale == 4) {
            return Change::None;
        }
        double &cost = kind.cost[Above(kind.scale)];
        kind.calm = heavy + cost < kRoom ? kind.calm + 1 : 0;
        cost *= 1 - 0.5 / kind.wait;
        if (kind.calm < kind.wait) {
            return Change::None;
        }
        kind.calm = 0;
        kind.trial = kTrialWindows;
        kind.scale = Above(kind.scale);
        m_settle = kSettle;
        return Change::Room;
    }

    std::array<Kind, 4> m_kinds{};
    int m_kind = 0;
    std::array<double, kWindow> m_shares{};
    double m_sum = 0, m_capped = 0, m_average = 0;
    int m_frames = 0, m_slow = 0, m_settle = kSettle;
};

} // namespace auto_resolution

#pragma once
#include <algorithm>

namespace artc {

// The reading interval starts after text and synchronized voices finish.
// Use the engine's paused clock, and preserve elapsed reading time when a
// menu suspends the scenario instead of counting time spent in that menu.
class AutoReadTimer {
public:
    bool Ready(double now, double delay, bool blocked) {
        if (blocked) { Reset(); return false; }
        if (!active_) {
            active_ = true;
            since_ = now;
        }
        return now - since_ >= std::max(0.0, delay);
    }
    void Reset() { active_ = false; since_ = 0.0; }
    double Elapsed(double now) const { return active_ ? (now - since_) : -1.0; }
    void Restore(double now, double elapsed) {
        if (elapsed < 0.0) {
            Reset();
        } else {
            active_ = true;
            since_ = now - elapsed;
        }
    }
private:
    bool active_ = false;
    double since_ = 0.0;
};

} // namespace artc

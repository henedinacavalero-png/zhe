#pragma once

#include <algorithm>

// One complete measurement per second. Repeats are never counted as throughput.
class AutoFluentGuard {
public:
    void Reset() { warm_ = streak_ = 0; }
    void Decline() { declined_ = true; Reset(); }
    bool Observe(bool streaming, bool reducible, double seconds, int target, double input,
                 double processed, double fresh, double chainMs) {
        if (declined_ || !streaming || !reducible || seconds < 1 || seconds > 1.5 ||
            target <= 20 || input <= 21 || input < target*0.8 || input > target*1.3 ||
            processed <= 0 || fresh <= 0) {
            Reset();
            return false;
        }
        if (warm_ < 3) { ++warm_; return false; }
        const double supply = std::min(input, double(target));
        const bool fallingBehind = processed < supply*0.9 && fresh < supply*0.9;
        const bool busy = chainMs > 1080.0/supply ||
                          (chainMs > 900.0/supply && processed < supply*0.74);
        streak_ = fallingBehind && busy ? streak_+1 : 0;
        return streak_ == 5;
    }
private:
    bool declined_ = false;
    int warm_ = 0, streak_ = 0;
};

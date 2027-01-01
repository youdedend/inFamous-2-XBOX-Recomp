#ifndef IF2_GAMEPAD_MATH_H
#define IF2_GAMEPAD_MATH_H

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace if2_gamepad_math {

inline uint8_t AxisToPs3(double value, bool invert)
{
    if (!std::isfinite(value)) return 128;
    value = std::max(-1.0, std::min(1.0, value));
    const double scaled = value * 128.0;
    /* lround is half-away-from-zero for both signs.  floor(x - 0.5) is not
     * the negative equivalent and shifts every negative axis by one. */
    const long rounded = std::lround(scaled);
    const int result = invert ? 128 - (int)rounded : 128 + (int)rounded;
    return (uint8_t)std::max(0, std::min(255, result));
}

inline uint8_t TriggerToByte(double value)
{
    if (!std::isfinite(value) || value <= 0.0) return 0;
    if (value >= 1.0) return 255;
    return (uint8_t)std::floor(value * 255.0 + 0.5);
}

} // namespace if2_gamepad_math

#endif /* IF2_GAMEPAD_MATH_H */

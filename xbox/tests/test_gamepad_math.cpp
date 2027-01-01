#include "if2_gamepad_math.h"

#include <cmath>
#include <cstdio>

static int failures;
#define CHECK(condition, message) do { \
    const int if2_check_ok_ = !!(condition); \
    std::printf("%s %s\n", if2_check_ok_ ? "PASS" : "FAIL", message); \
    if (!if2_check_ok_) ++failures; \
} while (0)

int main()
{
    using if2_gamepad_math::AxisToPs3;
    using if2_gamepad_math::TriggerToByte;

    CHECK(AxisToPs3(0.0, false) == 128, "centred axis is neutral");
    CHECK(AxisToPs3(-1.0, false) == 0 && AxisToPs3(1.0, false) == 255,
          "axis endpoints clamp to the PS3 byte range");
    CHECK(AxisToPs3(-0.5, false) == 64 && AxisToPs3(0.5, false) == 192,
          "negative and positive axis rounding is symmetric");
    CHECK(AxisToPs3(-0.5, true) == 192 && AxisToPs3(0.5, true) == 64,
          "vertical inversion preserves rounding");
    CHECK(AxisToPs3(NAN, false) == 128 && AxisToPs3(4.0, false) == 255,
          "non-finite and out-of-range axes fail safe");
    CHECK(TriggerToByte(-1.0) == 0 && TriggerToByte(0.5) == 128 &&
          TriggerToByte(1.0) == 255, "trigger conversion clamps and rounds");
    CHECK(TriggerToByte(NAN) == 0, "non-finite trigger is neutral");

    std::printf("gamepad math: %s (%d failure(s))\n",
                failures ? "FAIL" : "OK", failures);
    return failures ? 1 : 0;
}

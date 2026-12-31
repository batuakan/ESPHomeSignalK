// Host unit test for the unit table: values to and from SignalK's SI base units. tools/test_cpp.sh
#include <cmath>
#include <cstdio>

#include "../../components/signalk/unit_conversions.cpp"

using namespace esphome::signalk;

static int failures = 0;
#define NEAR(actual, expected) \
  do { \
    const double a = (actual), e = (expected); \
    if (std::fabs(a - e) > std::fabs(e) * 1e-5 + 1e-9) { \
      std::printf("FAIL %s:%d: %s = %.9g, expected %.9g\n", __FILE__, __LINE__, #actual, a, e); \
      failures++; \
    } \
  } while (0)

int main() {
  // Volume: SignalK's base is m3 (tanks.*.capacity, currentVolume).
  NEAR(convert_to_base(160.0f, UNIT_LITERS), 0.16);
  NEAR(convert_from_base(0.16f, UNIT_LITERS), 160.0);
  NEAR(convert_to_base(0.16f, UNIT_CUBIC_METERS), 0.16);
  NEAR(convert_from_base(0.16f, UNIT_CUBIC_METERS), 0.16);
  NEAR(convert_to_base(50.0f, UNIT_GALLONS), 0.189270589);  // US gallons
  NEAR(convert_from_base(0.189270589f, UNIT_GALLONS), 50.0);

  // Flow: m3/s.
  NEAR(convert_to_base(60.0f, UNIT_LITERS_PER_MINUTE), 0.001);
  NEAR(convert_from_base(0.001f, UNIT_LITERS_PER_HOUR), 3600.0);

  // A few others, round trips through the base.
  NEAR(convert_to_base(20.0f, UNIT_CELSIUS), 293.15);
  NEAR(convert_from_base(293.15f, UNIT_CELSIUS), 20.0);
  NEAR(convert_to_base(10.0f, UNIT_KNOTS), 5.144444);
  NEAR(convert_to_base(180.0f, UNIT_DEGREES), M_PI);
  NEAR(convert_to_base(50.0f, UNIT_PERCENTAGE), 0.5);
  NEAR(convert_to_base(1.0f, UNIT_HOURS), 3600.0);

  if (failures == 0) std::printf("unit_conversions: all passed\n");
  return failures == 0 ? 0 : 1;
}

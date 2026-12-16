// SPDX-License-Identifier: GPL-3.0-or-later
// Run the adapter against the guest's real CMAttitude initializer and getters.
#import "../../guest/panel/Motion.m"
#include <stdio.h>

static bool near(double actual, double expected) {
  return isfinite(actual) && fabs(actual - expected) < 0.001;
}

int main(void) {
  @autoreleasepool {
    PanelSubscription *reader = [PanelSubscription new];
    reader.kind = DeviceMotion;
    for (int north = 0; north < 2; ++north) {
      reader.frame = north ? CMAttitudeReferenceFrameXMagneticNorthZVertical : CMAttitudeReferenceFrameXArbitraryZVertical;
      for (int axis = 0; axis < 2; ++axis) {
        for (int angle = -30; angle <= 30; angle += 10) {
          reader.origin = NAN;
          for (int yaw = 0; yaw < 360; yaw += 45) {
            double t = angle * M_PI / 360, h = yaw * M_PI / 360;
            MotionSample s = {.valid = (1 << Rotation) | (north << NorthReference),
                              .x = sin(t) * (axis ? -sin(h) : cos(h)),
                              .y = sin(t) * (axis ? cos(h) : sin(h)),
                              .z = sin(h) * cos(t), .w = cos(h) * cos(t)};
            PanelMotion *m = [reader convert:s uptime:10];
            CMAttitude *a = m.attitude;
            CMRotationMatrix r = a.rotationMatrix;
            double tilt = atan2(hypot(r.m13, r.m23), r.m33) * 180 / M_PI;
            if (!a || !near(a.pitch * 180 / M_PI, axis ? 0 : angle) ||
                !near(a.roll * 180 / M_PI, axis ? angle : 0) || !near(tilt, abs(angle)) ||
                !near(m.gravity.z, -cos(2*t)) || (!north && m.heading != -1)) {
              printf("failed north=%d axis=%d angle=%d yaw=%d\n", north, axis, angle, yaw);
              return 1;
            }
          }
        }
      }
    }
    // A guest started long after Android, then resumed with new sensor timestamps.
    MotionSample s = {.valid = 1 << Rotation, .w = 1};
    if ([reader convert:s uptime:10]) return 1;  // No magnetic north from game rotation.
    reader.frame = CMAttitudeReferenceFrameXArbitraryZVertical;
    for (int resume = 0; resume < 2; ++resume) {
      s.readTime = (86400ull + resume * 3600ull) * 1000000000ull;
      double now = 10 + 30 * resume;
      for (int kind = Accelerometer; kind <= DeviceMotion; ++kind) {
        if (kind > Magnetometer && kind != DeviceMotion) continue;
        reader.kind = kind;
        s.time[kind == DeviceMotion ? Rotation : kind] = s.readTime - 20000000;
        CMLogItem *item = [reader convert:s uptime:now];
        if (!item || !near(item.timestamp, now - 0.020)) return 1;
      }
    }
    puts("done");
  }
  return 0;
}

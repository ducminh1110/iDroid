// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <string_view>

#include "trap.h"

namespace idroid::panel {
// The container UUID changes when fwprep stages a system app. A user-installed
// app can share its executable name, so also check the firmware app identifier.
inline bool motion_client(const char* path) {
  const std::string_view exe(path);
  const char* expected;
  if (exe.ends_with("/Compass.app/Compass")) expected = "com.apple.compass";
  else if (exe.ends_with("/Measure.app/Measure")) expected = "com.apple.measure";
  else return false;
  char identifier[64];
  return trap::entitlement(path, "application-identifier", identifier, sizeof identifier) &&
         std::string_view(identifier) == expected;
}
}  // namespace idroid::panel

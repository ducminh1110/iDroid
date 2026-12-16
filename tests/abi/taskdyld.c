// SPDX-License-Identifier: GPL-3.0-or-later

// TASK_DYLD_INFO has a legacy reply without the format word. Record the
// returned lengths and format, keeping addresses and image sizes out of the log.
#include "abi.h"
#include <mach/mach.h>

int main(void) {
  mach_port_t self = mach_task_self();
  for (mach_msg_type_number_t cap = 3; cap <= 6; ++cap) {
    integer_t words[6] = {0};
    mach_msg_type_number_t count = cap;
    kern_return_t kr = task_info(self, TASK_DYLD_INFO, words, &count);
    char key[32];
    snprintf(key, sizeof key, "capacity %u", cap);
    if (kr != KERN_SUCCESS) REC(key, "kr=%d", kr);
    else if (count < TASK_DYLD_INFO_COUNT) REC(key, "kr=%d count=%u", kr, count);
    else REC(key, "kr=%d count=%u format=%d", kr, count, words[4]);
  }

  mach_port_t name = MACH_PORT_NULL;
  kern_return_t kr = task_name_for_pid(self, getpid(), &name);
  REC("task_name_for_pid", "kr=%d", kr);
  if (kr == KERN_SUCCESS) {
    task_dyld_info_data_t info = {0};
    mach_msg_type_number_t count = TASK_DYLD_INFO_COUNT;
    kr = task_info(name, TASK_DYLD_INFO, (task_info_t)&info, &count);
    REC("name port", "kr=%d", kr);
    mach_port_deallocate(self, name);
  }
  ABI_END();
  return 0;
}

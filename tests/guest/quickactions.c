// SPDX-License-Identifier: GPL-3.0-or-later
// Only the installer daemon can open the host-side quick action and orientation-lock endpoints.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

int main(void) {
  const char *paths[] = {"/dev/idroid-quick-actions", "/dev/idroid-orientation-lock"};
  const int modes[] = {O_RDONLY, O_WRONLY, O_RDWR};
  for (unsigned p = 0; p < sizeof paths / sizeof *paths; ++p) {
    for (unsigned i = 0; i < sizeof modes / sizeof *modes; ++i) {
      int fd = open(paths[p], modes[i] | O_NONBLOCK);
      if (fd >= 0) { close(fd); return 1; }
      if (errno != EACCES) { perror(paths[p]); return 1; }
    }
  }
  puts("done");
  return 0;
}

// SPDX-License-Identifier: GPL-3.0-or-later

// F_GETPATH on a still-open temporary file, including a literal Linux deletion suffix.
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "abi.h"

int main(void) {
  char dir[] = "/tmp/getpath.XXXXXX";
  if (!mkdtemp(dir)) return 1;
  const char* names[] = {"data", "data (deleted)"};
  for (int i = 0; i < 2; ++i) {
    char name[PATH_MAX], before[PATH_MAX], after[PATH_MAX];
    snprintf(name, sizeof name, "%s/%s", dir, names[i]);
    int fd = open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0 || fcntl(fd, F_GETPATH, before) || unlink(name)) return 1;
    int r = fcntl(fd, F_GETPATH, after);
    const char* base = strrchr(before, '/');
    REC(names[i], "literal=%d same after unlink=%d", base && !strcmp(base + 1, names[i]),
        !r && !strcmp(before, after));
    close(fd);
  }
  rmdir(dir);
  ABI_END();
  return 0;
}

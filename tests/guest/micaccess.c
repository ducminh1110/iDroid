// SPDX-License-Identifier: GPL-3.0-or-later

// An ordinary guest process must neither request capture nor receive microphone data.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

int main(void) {
  const char* paths[] = {"/dev/idroid-mic-pcm", "/dev/idroid-mic-demand"};
  const int modes[] = {O_RDONLY, O_WRONLY, O_RDWR};
  for (unsigned i = 0; i < sizeof paths / sizeof *paths; ++i) {
    for (unsigned j = 0; j < sizeof modes / sizeof *modes; ++j) {
      int fd = open(paths[i], modes[j] | O_NONBLOCK | O_CLOEXEC);
      if (fd >= 0) {
        fprintf(stderr, "unexpected access to %s (mode %d)\n", paths[i], modes[j]);
        close(fd);
        return 1;
      }
      if (errno != EACCES) { perror(paths[i]); return 1; }
    }
  }
  puts("done");
  return 0;
}

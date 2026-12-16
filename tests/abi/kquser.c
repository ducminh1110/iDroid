// SPDX-License-Identifier: GPL-3.0-or-later

#include <sys/event.h>

#include "abi.h"

static void trigger(const char* key, int initial, int update) {
  int q = kqueue();
  struct timespec now = {0};
  struct kevent ev;
  EV_SET(&ev, 1, EVFILT_USER, EV_ADD | initial, 0, 0, NULL);
  int add = kevent(q, &ev, 1, NULL, 0, &now);
  EV_SET(&ev, 1, EVFILT_USER, EV_ADD | update, NOTE_TRIGGER, 0, NULL);
  int change = kevent(q, &ev, 1, NULL, 0, &now);
  int first = kevent(q, NULL, 0, &ev, 1, &now);
  int second = kevent(q, NULL, 0, &ev, 1, &now);
  REC(key, "add %d update %d reads %d %d", add, change, first, second);
  close(q);
}

int main(void) {
  trigger("clear on registration", EV_CLEAR, 0);
  trigger("clear on update", 0, EV_CLEAR);
  trigger("both", EV_CLEAR, EV_CLEAR);
  trigger("neither", 0, 0);
  ABI_END();
  return 0;
}

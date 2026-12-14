// SPDX-License-Identifier: GPL-3.0-or-later

// net.idroid.location (kernel/sensors.h): the host's raw location fix is for the program
// entitled to it (guest/location) and no other. Run unentitled, as `location`: a read by
// name and by OID is refused (EPERM), and so is a write; then it starts `location-reader`
// (this program, signed with dev.idroid.location.read by scripts/build-guest.sh), whose
// reads get through: ENOENT before the host's first fix, else the 52-byte value.
#include <errno.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

static const char kName[] = "net.idroid.location";

static int fail(const char* what) {
  printf("location: %s (errno %d)\n", what, errno);
  return 1;
}

// Reads by name and by OID; both must end alike: 0 (with the whole value) or `err`.
static int read_both(int* err) {
  uint8_t value[64];
  size_t len = sizeof value;
  errno = 0;
  int r = sysctlbyname(kName, value, &len, NULL, 0);
  int by_name = r == 0 ? 0 : errno;
  if (r == 0 && len != 52) return fail("sysctlbyname: not 52 bytes");
  int mib[CTL_MAXNAME];
  size_t n = CTL_MAXNAME;
  if (sysctlnametomib(kName, mib, &n) != 0) return fail("sysctlnametomib");
  len = sizeof value;
  errno = 0;
  r = sysctl(mib, (u_int)n, value, &len, NULL, 0);
  int by_oid = r == 0 ? 0 : errno;
  if (r == 0 && len != 52) return fail("sysctl: not 52 bytes");
  if (by_name != by_oid) {
    printf("location: by name %d, by OID %d\n", by_name, by_oid);
    return 1;
  }
  *err = by_name;
  return 0;
}

int main(int argc, char** argv) {
  (void)argc;
  const char* base = strrchr(argv[0], '/');
  base = base ? base + 1 : argv[0];
  int err;
  if (!strcmp(base, "location-reader")) {
    if (read_both(&err)) return 1;
    if (err != 0 && err != ENOENT) return fail("the entitled reader is refused");
    return 0;
  }
  if (read_both(&err)) return 1;
  if (err != EPERM) return fail("an unentitled read is not refused");
  uint8_t value[52] = {0};
  errno = 0;
  if (sysctlbyname(kName, NULL, NULL, value, sizeof value) == 0 || errno != EPERM)
    return fail("a write is not refused");

  char reader[1024];
  snprintf(reader, sizeof reader, "%.*slocation-reader", (int)(base - argv[0]), argv[0]);
  char* args[] = {reader, NULL};
  pid_t pid;
  int e = posix_spawn(&pid, reader, NULL, NULL, args, environ);
  if (e) {
    errno = e;
    return fail("posix_spawn location-reader");
  }
  int status;
  if (waitpid(pid, &status, 0) != pid) return fail("waitpid");
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return fail("location-reader failed");
  printf("done\n");
  return 0;
}

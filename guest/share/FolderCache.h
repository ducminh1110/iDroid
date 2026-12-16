// SPDX-License-Identifier: GPL-3.0-or-later
#import <Foundation/Foundation.h>
#include <sys/stat.h>

static BOOL cachedMatches(NSURL *url, NSDictionary *row, BOOL *present) {
  struct stat st;
  BOOL exists = url && stat(url.fileSystemRepresentation, &st) == 0 && S_ISREG(st.st_mode);
  if (present) *present = exists;
  long long ms = [row[@"modified"] longLongValue];
  return exists && ms > 0 && st.st_mtimespec.tv_sec == ms / 1000 &&
         st.st_mtimespec.tv_nsec == (ms % 1000) * 1000000 &&
         (!row[@"size"] || st.st_size == [row[@"size"] longLongValue]);
}

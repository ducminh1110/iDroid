// SPDX-License-Identifier: GPL-3.0-or-later
// On macOS: clang -framework Foundation tests/host/FolderCacheTest.m -o /tmp/folder-cache && /tmp/folder-cache
#import "../../guest/share/FolderCache.h"
#include <assert.h>
#include <sys/time.h>

int main(void) {
  @autoreleasepool {
    NSURL *url = [NSFileManager.defaultManager.temporaryDirectory URLByAppendingPathComponent:NSUUID.UUID.UUIDString];
    NSDictionary *row = @{@"size": @3, @"modified": @1700000000123LL};
    BOOL present;
    assert(!cachedMatches(url, row, &present) && !present);
    assert([@"abc" writeToURL:url atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    struct timeval times[2] = {{1700000000, 123000}, {1700000000, 123000}};
    assert(utimes(url.fileSystemRepresentation, times) == 0);
    assert(cachedMatches(url, row, &present) && present);
    assert(!cachedMatches(url, (@{@"size": @3, @"modified": @1700000000124LL}), &present) && present);
    assert(!cachedMatches(url, @{@"size": @3}, NULL));
    assert(!cachedMatches(url, @{}, NULL));
    assert([NSFileManager.defaultManager removeItemAtURL:url error:nil]);
  }
}

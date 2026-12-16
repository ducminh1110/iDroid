// SPDX-License-Identifier: GPL-3.0-or-later
#import <Foundation/Foundation.h>
#include <sys/file.h>
#include <unistd.h>

// Publish only after locking. A killed provider loses the lock even without invalidate.
static inline NSFileHandle *registerFolder(NSURL *file, NSString *key, NSError **error) {
  NSURL *tmp = [NSFileManager.defaultManager.temporaryDirectory URLByAppendingPathComponent:file.lastPathComponent];
  if (![key writeToURL:tmp atomically:YES encoding:NSUTF8StringEncoding error:error]) return nil;
  NSFileHandle *lease = [NSFileHandle fileHandleForReadingFromURL:tmp error:error];
  if (lease && flock(lease.fileDescriptor, LOCK_EX) == 0 &&
      rename(tmp.fileSystemRepresentation, file.fileSystemRepresentation) == 0) return lease;
  if (lease && error) *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:errno userInfo:nil];
  [NSFileManager.defaultManager removeItemAtURL:tmp error:nil];
  return nil;
}

static inline NSString *activeFolder(NSURL *file) {
  NSFileHandle *probe = [NSFileHandle fileHandleForReadingFromURL:file error:nil];
  if (!probe) return nil;
  if (flock(probe.fileDescriptor, LOCK_EX | LOCK_NB) == 0) {
    [NSFileManager.defaultManager removeItemAtURL:file error:nil];
    return nil;
  }
  if (errno != EWOULDBLOCK) return nil;
  return [NSString stringWithContentsOfURL:file encoding:NSUTF8StringEncoding error:nil];
}

// SPDX-License-Identifier: GPL-3.0-or-later
#import <Foundation/Foundation.h>
#import <FileProvider/FileProvider.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>

static BOOL transfer(int fd, void *buffer, size_t size, BOOL sending) {
  uint8_t *p = buffer;
  while (size) {
    ssize_t n = sending ? write(fd, p, size) : read(fd, p, size);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return NO;
    p += n;
    size -= n;
  }
  return YES;
}

// One connection per request. Network-order length + JSON, then length-prefixed
// blocks for downloads. Only the final zero block commits a complete file.
NSDictionary *folderRequest(NSString *op, NSArray *path, NSURL *target, NSProgress *progress, NSError **error) {
  NSError *__autoreleasing ignored = nil;
  if (!error) error = &ignored;
  int fd = open("/dev/idroid-folder", O_RDWR | O_CLOEXEC);
  NSDictionary *reply = nil;
  int output = -1;
  @try {
    if (fd < 0) return nil;
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof yes);
    struct timeval timeout = {30, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    NSMutableData *json = [[NSJSONSerialization dataWithJSONObject:@{@"op":op, @"path":path}
                                                       options:0 error:error] mutableCopy];
    uint32_t size = htonl((uint32_t)json.length);
    if (!json || !transfer(fd, &size, 4, YES) || !transfer(fd, json.mutableBytes, json.length, YES) ||
        !transfer(fd, &size, 4, NO)) return nil;
    size = ntohl(size);
    if (!size || size > (16 << 20)) return nil;
    json.length = size;
    if (!transfer(fd, json.mutableBytes, size, NO)) return nil;
    NSDictionary *response = [NSJSONSerialization JSONObjectWithData:json options:0 error:error];
    if (![response isKindOfClass:NSDictionary.class]) return nil;
    if (response[@"error"]) {
      *error = [NSError errorWithDomain:NSFileProviderErrorDomain
          code:[response[@"error"] isEqual:@"missing"] ? NSFileProviderErrorNoSuchItem : NSFileProviderErrorNotAuthenticated
          userInfo:nil];
      return nil;
    }
    if (target) {
      output = open(target.fileSystemRepresentation, O_CREAT | O_EXCL | O_WRONLY, 0600);
      if (output < 0) { *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:errno userInfo:nil]; return nil; }
      progress.totalUnitCount = [response[@"item"][@"size"] longLongValue];
      NSMutableData *buffer = [NSMutableData dataWithLength:65536];
      for (;;) {
        if (progress.cancelled) {
          *error = [NSError errorWithDomain:NSCocoaErrorDomain code:NSUserCancelledError userInfo:nil];
          return nil;
        }
        if (!transfer(fd, &size, 4, NO)) return nil;
        size = ntohl(size);
        if (!size) break;
        if (size > buffer.length || !transfer(fd, buffer.mutableBytes, size, NO)) return nil;
        if (!transfer(output, buffer.mutableBytes, size, YES)) {
          *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:errno userInfo:nil];
          return nil;
        }
        progress.completedUnitCount += size;
      }
    }
    reply = response;
    return reply;
  } @finally {
    if (fd >= 0) close(fd);
    if (output >= 0) {
      close(output);
      if (!reply) unlink(target.fileSystemRepresentation);
    }
    if (!reply && !*error)
      *error = [NSError errorWithDomain:NSFileProviderErrorDomain code:NSFileProviderErrorServerUnreachable userInfo:nil];
  }
}

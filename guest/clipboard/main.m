// SPDX-License-Identifier: GPL-3.0-or-later
// Two unidirectional pipes. Each request and response fits in one atomic PIPE_BUF
// write on Android. No pasteboard data is persisted or logged.
#import <UIKit/UIKit.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
// A scene can reconnect while the process still owns the clipboard pipes.
static __weak UILabel *label;
static void serveClipboard(void) {
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
    char in[PATH_MAX], out[PATH_MAX];
    __attribute__((objc_precise_lifetime)) NSString *directory = NSHomeDirectory();
    const char *home = directory.fileSystemRepresentation;
    snprintf(in, sizeof in, "%s/Library/Caches/idroid-clip-in", home);
    snprintf(out, sizeof out, "%s/Library/Caches/idroid-clip-out", home);
    signal(SIGPIPE, SIG_IGN);

    for (int i = 0; i < 2; i++) {
      const char *path = i ? out : in;
      struct stat st;
      if ((mkfifo(path, 0600) && errno != EEXIST) || lstat(path, &st) ||
          !S_ISFIFO(st.st_mode) || (st.st_mode & 0077) || st.st_uid != geteuid()) return;
    }
    int fd = open(in, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return;
    uint8_t storage[4096];
    uint8_t *buf = storage;
    for (;;) @autoreleasepool {
      ssize_t n = read(fd, buf, sizeof storage);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      if (n < 9 || (buf[0] != 'R' && buf[0] != 'W')) continue;
      int reply = open(out, O_WRONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
      if (reply < 0) continue;
      __block uint8_t status = 0;
      __block size_t size = 9;
      dispatch_sync(dispatch_get_main_queue(), ^{
        @try {
          if (UIApplication.sharedApplication.applicationState != UIApplicationStateActive) {
            status = 3;  // The launcher is still bringing the app forward.
            return;
          }
          UIPasteboard *board = UIPasteboard.generalPasteboard;
          if (board && buf[0] == 'W' && n > 9) {
            NSString *text = [[NSString alloc] initWithBytes:buf+9 length:n-9 encoding:NSUTF8StringEncoding];
            if (text) {
              board.string = text;
              if ([text isEqualToString:board.string]) status = 1;
            }
          } else if (board && buf[0] == 'R' && n == 9) {
            NSData *data = [board.string dataUsingEncoding:NSUTF8StringEncoding];
            if (data.length > 4096-9) status = 2;
            else if (data.length) {
              memcpy(buf+9, data.bytes, data.length);
              size += data.length;
              status = 1;
            }
          }
        } @catch (NSException *exception) {
          NSLog(@"Clipboard request failed: %@", exception.name);
        }
      });
      BOOL send = buf[0] == 'W';
      dispatch_async(dispatch_get_main_queue(), ^{
        if (status == 3) return;
        label.text = status == 1 ? (send ? @"Android → iOS  ✓" : @"iOS → Android  ✓") : @"No text";
      });
      buf[0] = status;
      write(reply, buf, size);
      memset(storage, 0, sizeof storage);
      close(reply);
    }
    close(fd);
  });
}

void startClipboard(UILabel *statusLabel) {
  label = statusLabel;
  static dispatch_once_t once;
  dispatch_once(&once, ^{ serveClipboard(); });
}

// SPDX-License-Identifier: GPL-3.0-or-later

#import <Foundation/Foundation.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>

// A fixed destination. Even a server redirect must not trigger a second request.
@interface IDroidNetworkCheck : NSObject <NSURLSessionTaskDelegate>
@end
@implementation IDroidNetworkCheck
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task
    willPerformHTTPRedirection:(NSHTTPURLResponse *)response newRequest:(NSURLRequest *)request
    completionHandler:(void (^)(NSURLRequest *))completionHandler {
  completionHandler(nil);
}
@end

// Same interfaces as tests/guest/network.c and dnslookup.c, without reporting any addresses.
static BOOL guestInterfaceUp(void) {
  struct ifaddrs *list = NULL;
  if (getifaddrs(&list)) return NO;
  BOOL up = NO;
  for (struct ifaddrs *i = list; i; i = i->ifa_next) {
    if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET && (i->ifa_flags & IFF_UP) &&
        !strcmp(i->ifa_name, "en0") && ((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr) up = YES;
  }
  freeifaddrs(list);
  return up;
}

static char httpsResult(NSURLResponse *response, NSError *error) {
  if ([error.domain isEqual:NSURLErrorDomain]) {
    if (error.code == NSURLErrorTimedOut) return 'T';
    if (error.code <= NSURLErrorSecureConnectionFailed && error.code >= NSURLErrorClientCertificateRequired)
      return 'S';
  }
  if (error || ![response isKindOfClass:NSHTTPURLResponse.class]) return '-';
  NSInteger status = ((NSHTTPURLResponse *)response).statusCode;
  return status >= 200 && status < 300 ? '+' : 'H';
}

// 每次检查只打开一次结果文件。即使 Android 超时后重试，迟到的写入也只会落到旧文件。
static void checkNetwork(void) {
  int fd = open("/dev/idroid-network-report", O_WRONLY | O_CLOEXEC);
  if (fd < 0) return;
  static dispatch_semaphore_t idle;
  static dispatch_once_t once;
  dispatch_once(&once, ^{ idle = dispatch_semaphore_create(1); });
  if (dispatch_semaphore_wait(idle, DISPATCH_TIME_NOW)) {
    write(fd, "B", 1);
    close(fd);
    return;
  }
  void (^finish)(char) = ^(char code) {
    write(fd, &code, 1);
    close(fd);
    dispatch_semaphore_signal(idle);
  };
  // Do not block the control FIFO or the IPA installer on the guest resolver.
  NSTimeInterval start = NSProcessInfo.processInfo.systemUptime;
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
    @autoreleasepool {
      write(fd, guestInterfaceUp() ? "+" : "-", 1);
      struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM}, *answer = NULL;
      int err = getaddrinfo("example.com.", NULL, &hints, &answer);
      BOOL found = !err && answer && answer->ai_addr && answer->ai_family == AF_INET &&
                   ((struct sockaddr_in *)answer->ai_addr)->sin_addr.s_addr;
      if (answer) freeaddrinfo(answer);
      if (NSProcessInfo.processInfo.systemUptime - start >= 10) { finish('T'); return; }
      // URLSession can resolve through Network.framework even when libc fails.
      // 'D' keeps HTTPS pending. Older helpers ended the report with '-' instead.
      write(fd, found ? "+" : "D", 1);
      NSURLSessionConfiguration *config = NSURLSessionConfiguration.ephemeralSessionConfiguration;
      config.HTTPCookieStorage = nil;
      config.HTTPShouldSetCookies = NO;
      config.URLCredentialStorage = nil;
      config.URLCache = nil;
      config.timeoutIntervalForRequest = 8;
      config.timeoutIntervalForResource = 10;
      NSURLSession *session = [NSURLSession sessionWithConfiguration:config delegate:[IDroidNetworkCheck new]
                                                       delegateQueue:nil];
      NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:@"https://example.com/"]];
      req.HTTPMethod = @"HEAD";
      [req setValue:@"iDroid" forHTTPHeaderField:@"User-Agent"];
      [req setValue:@"*" forHTTPHeaderField:@"Accept-Language"];
      [[session dataTaskWithRequest:req completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
        finish(httpsResult(response, error));
      }] resume];
      [session finishTasksAndInvalidate];
    }
  });
}

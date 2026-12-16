// SPDX-License-Identifier: GPL-3.0-or-later
// macOS: clang -fobjc-arc -framework Foundation tests/host/FolderRegistrationTest.m -o /tmp/folder-registration
#import "../../guest/share/FolderRegistration.h"
#include <assert.h>

int main(int argc, char **argv) {
  @autoreleasepool {
    if (argc == 2) {
      NSURL *file = [NSURL fileURLWithPath:@(argv[1])];
      NSFileHandle *lease = registerFolder(file, @"nested", nil);
      assert(lease);
      assert(write(STDOUT_FILENO, "1", 1) == 1);
      pause();
      [lease closeFile];
      return 1;
    }
    NSFileManager *fm = NSFileManager.defaultManager;
    NSURL *dir = [fm.temporaryDirectory URLByAppendingPathComponent:NSUUID.UUID.UUIDString];
    assert([fm createDirectoryAtURL:dir withIntermediateDirectories:NO attributes:nil error:nil]);
    NSURL *file = [dir URLByAppendingPathComponent:NSUUID.UUID.UUIDString];
    NSTask *provider = [NSTask new];
    provider.executableURL = [NSURL fileURLWithPath:@(argv[0])];
    provider.arguments = @[file.path];
    NSPipe *ready = [NSPipe pipe];
    provider.standardOutput = ready;
    assert([provider launchAndReturnError:nil]);
    assert([ready.fileHandleForReading readDataOfLength:1].length == 1);
    assert([activeFolder(file) isEqual:@"nested"]);
    assert(kill(provider.processIdentifier, SIGKILL) == 0);
    [provider waitUntilExit];
    assert(!activeFolder(file) && ![fm fileExistsAtPath:file.path]);
    assert([fm removeItemAtURL:dir error:nil]);
  }
}

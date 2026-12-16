// SPDX-License-Identifier: GPL-3.0-or-later
#import <Foundation/Foundation.h>

// Public libarchive ABI (archive.h and archive_entry.h). The iOS SDK ships the
// library but not its headers. Use its ZIP directory reader, not a full extraction.
struct archive;
struct archive_entry;
extern struct archive *archive_read_new(void);
extern int archive_read_support_format_zip_seekable(struct archive *);
extern int archive_read_open_filename(struct archive *, const char *, size_t);
extern int archive_read_next_header(struct archive *, struct archive_entry **);
extern const char *archive_entry_pathname(struct archive_entry *);
extern int64_t archive_entry_size(struct archive_entry *);
extern ssize_t archive_read_data(struct archive *, void *, size_t);
extern int archive_read_free(struct archive *);

static NSData *readMember(struct archive *a, struct archive_entry *entry, NSUInteger limit) {
  int64_t length = archive_entry_size(entry);
  if (length <= 0 || length > (int64_t)limit) return nil;
  NSMutableData *data = [NSMutableData dataWithLength:length];
  return archive_read_data(a, data.mutableBytes, length) == length ? data : nil;
}

static NSString *string(id value) {
  return [value isKindOfClass:NSString.class] && [value length] ? value : nil;
}

static NSArray *iconNames(NSDictionary *info) {
  NSDictionary *icons = info[@"CFBundleIcons"];
  id primary = [icons isKindOfClass:NSDictionary.class] ? icons[@"CFBundlePrimaryIcon"] : nil;
  id names = [primary isKindOfClass:NSDictionary.class] ? primary[@"CFBundleIconFiles"] : nil;
  if (![names isKindOfClass:NSArray.class]) names = info[@"CFBundleIconFiles"];
  NSMutableArray *result = [NSMutableArray array];
  if ([names isKindOfClass:NSArray.class])
    for (id name in [names reverseObjectEnumerator]) if (string(name)) [result addObject:name];
  if (string(info[@"CFBundleIconFile"])) [result addObject:info[@"CFBundleIconFile"]];
  [result addObjectsFromArray:@[@"AppIcon60x60", @"Icon-60", @"Icon"]];
  NSMutableArray *paths = [NSMutableArray array];
  for (NSString *name in result) {
    NSString *base = name.stringByDeletingPathExtension;
    for (NSString *suffix in @[@"@3x.png", @"@2x.png", @".png", @"@2x~ipad.png"])
      [paths addObject:[base stringByAppendingString:suffix]];
  }
  return paths;
}

NSDictionary *packagePreview(NSString *path, BOOL *ambiguous) {
  *ambiguous = NO;
  BOOL found = NO;
  NSDictionary *info = nil;
  NSString *folder = nil;
  NSData *icon = nil;
  // The icon may precede Info.plist. Both passes skip compressed file bodies.
  for (int pass = 0; pass < 2; pass++) {
    struct archive *a = archive_read_new();
    archive_read_support_format_zip_seekable(a);
    if (archive_read_open_filename(a, path.fileSystemRepresentation, 65536) != 0) {
      archive_read_free(a);
      break;
    }
    NSArray *names = pass ? iconNames(info) : nil;
    NSUInteger best = NSNotFound;
    struct archive_entry *entry;
    while (archive_read_next_header(a, &entry) == 0) @autoreleasepool {
      const char *raw = archive_entry_pathname(entry);
      if (!raw) continue;
      // Match the Android extractor on both passes, including the icon.
      while (raw[0] == '.' && raw[1] == '/') raw += 2;
      NSString *name = [NSString stringWithUTF8String:raw];
      if (!pass) {
        if (![name hasPrefix:@"Payload/"]) continue;
        name = [[@"/" stringByAppendingString:name] stringByStandardizingPath];
        if (![name hasPrefix:@"/Payload/"] || ![name hasSuffix:@".app/Info.plist"] ||
            name.pathComponents.count != 4) continue;
        name = [name substringFromIndex:1];
        // Finish scanning even if the first member is unreadable. Extraction
        // also rejects a second top-level application's metadata.
        if (found) {
          *ambiguous = YES;
          archive_read_free(a);
          return nil;
        }
        found = YES;
        NSData *data = readMember(a, entry, 2 << 20);
        id plist = data ? [NSPropertyListSerialization propertyListWithData:data options:0 format:nil error:nil] : nil;
        if ([plist isKindOfClass:NSDictionary.class] && string(plist[@"CFBundleIdentifier"])) {
          info = plist;
          folder = name.stringByDeletingLastPathComponent;
        }
        continue;
      }
      if (![name hasSuffix:@".png"] || ![name.stringByDeletingLastPathComponent isEqual:folder]) continue;
      NSUInteger index = [names indexOfObject:name.lastPathComponent];
      if (index >= best) continue;
      NSData *data = readMember(a, entry, 4 << 20);
      if (data) { icon = data; best = index; }
      if (best == 0) break;
    }
    archive_read_free(a);
    if (!info) break;
  }
  if (!info) return nil;
  NSMutableDictionary *preview = [NSMutableDictionary dictionary];
  for (NSString *key in @[@"CFBundleIdentifier", @"CFBundleDisplayName", @"CFBundleName",
                           @"CFBundleShortVersionString", @"CFBundleVersion", @"MinimumOSVersion"])
    preview[key] = string(info[key]);
  preview[@"icon"] = icon;
  return preview;
}

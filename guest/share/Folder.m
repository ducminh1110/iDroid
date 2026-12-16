// SPDX-License-Identifier: GPL-3.0-or-later
#import <FileProvider/FileProvider.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <CommonCrypto/CommonDigest.h>
#include <sys/time.h>
#import "FolderCache.h"
#import "FolderRegistration.h"

extern NSDictionary *folderRequest(NSString *, NSArray *, NSURL *, NSProgress *, NSError **);

static NSError *noSuchItemError(void) {
  return [NSError errorWithDomain:NSFileProviderErrorDomain code:NSFileProviderErrorNoSuchItem userInfo:nil];
}

static NSString *identifier(NSArray *path) {
  if (!path.count) return NSFileProviderRootContainerItemIdentifier;
  NSData *data = [NSJSONSerialization dataWithJSONObject:path options:0 error:nil];
  return [[data base64EncodedStringWithOptions:0] stringByReplacingOccurrencesOfString:@"/" withString:@"_"];
}

static NSArray *components(NSString *key) {
  if ([key isEqual:NSFileProviderRootContainerItemIdentifier]) return @[];
  NSData *data = [[NSData alloc] initWithBase64EncodedString:
      [key stringByReplacingOccurrencesOfString:@"_" withString:@"/"] options:0];
  id parsed = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
  return [parsed isKindOfClass:NSArray.class] ? parsed : nil;
}

static NSString *canonicalPath(NSURL *url) {
  NSString *path = url.URLByStandardizingPath.path;
  if ([path hasPrefix:@"/var/"]) return [@"/private" stringByAppendingString:path];
  if ([path isEqual:@"/var"]) return @"/private/var";
  return path;
}

static NSString *safeFilename(NSString *name) {
  NSString *clean = [name stringByReplacingOccurrencesOfString:@"/" withString:@"_"];
  if (!clean.length || [clean isEqual:@"."] || [clean isEqual:@".."]) return @"file";
  return clean;
}

static NSURL *storageURL(NSURL *root, NSString *itemID, NSString *filename) {
  if (!root || !itemID.length) return nil;
  if ([itemID isEqual:NSFileProviderRootContainerItemIdentifier]) return root;
  NSURL *dir = root;
  for (NSUInteger i = 0; i < itemID.length; i += 200) {
    NSUInteger len = MIN((NSUInteger)200, itemID.length - i);
    dir = [dir URLByAppendingPathComponent:[itemID substringWithRange:NSMakeRange(i, len)] isDirectory:YES];
  }
  return [dir URLByAppendingPathComponent:safeFilename(filename) isDirectory:NO];
}

static NSString *persistentID(NSURL *root, NSURL *url) {
  if (!root || !url) return nil;
  NSString *base = canonicalPath(root);
  NSString *path = canonicalPath(url);
  if ([path isEqual:base]) return NSFileProviderRootContainerItemIdentifier;
  NSString *prefix = [base stringByAppendingString:@"/"];
  if (![path hasPrefix:prefix]) return nil;
  NSArray<NSString *> *parts = [[path substringFromIndex:prefix.length] pathComponents];
  if (parts.count < 2) return nil;
  return [[parts subarrayWithRange:NSMakeRange(0, parts.count - 1)] componentsJoinedByString:@""];
}

static NSString *refreshVersion(void) {
  NSURL *root = NSFileProviderManager.defaultManager.documentStorageURL;
  return [NSString stringWithContentsOfURL:[root URLByAppendingPathComponent:@".refresh"]
                                  encoding:NSUTF8StringEncoding error:nil] ?: @"";
}

@interface AndroidItem : NSObject <NSFileProviderItem>
@property(nonatomic,copy) NSString *itemIdentifier, *parentItemIdentifier, *filename;
@property(nonatomic,copy) UTType *contentType;
@property(nonatomic,copy) NSNumber *documentSize;
@property(nonatomic,copy) NSDate *contentModificationDate;
@property(nonatomic,strong) NSFileProviderItemVersion *itemVersion;
@property(nonatomic) BOOL folder;
@property(nonatomic, getter=isDownloaded) BOOL downloaded;
@property(nonatomic, getter=isMostRecentVersionDownloaded) BOOL current;
@end

@implementation AndroidItem
- (BOOL)isUploaded { return YES; }
- (BOOL)isUploading { return NO; }
- (BOOL)isDownloading { return NO; }
- (NSFileProviderItemCapabilities)capabilities {
  return _folder ? (NSFileProviderItemCapabilitiesAllowsReading | NSFileProviderItemCapabilitiesAllowsContentEnumerating)
                 : NSFileProviderItemCapabilitiesAllowsReading;
}
+ (instancetype)item:(NSDictionary *)row path:(NSArray *)path {
  AndroidItem *item = [AndroidItem new];
  item.itemIdentifier = identifier(path);
  item.parentItemIdentifier = path.count ? identifier([path subarrayWithRange:NSMakeRange(0, path.count - 1)])
                                         : NSFileProviderRootContainerItemIdentifier;
  item.filename = row[@"name"] ?: @"Android";
  item.folder = [row[@"folder"] boolValue];
  item.contentType = item.folder ? UTTypeFolder
                                 : ([UTType typeWithFilenameExtension:item.filename.pathExtension] ?: UTTypeData);
  if (!item.folder) item.documentSize = row[@"size"];
  if (row[@"modified"])
    item.contentModificationDate = [NSDate dateWithTimeIntervalSince1970:[row[@"modified"] doubleValue] / 1000.0];
  item.downloaded = item.current = item.folder;
  NSString *refresh = @"";
  if (!item.folder) {
    NSURL *url = storageURL(NSFileProviderManager.defaultManager.documentStorageURL, item.itemIdentifier, item.filename);
    BOOL present;
    item.current = cachedMatches(url, row, &present);
    item.downloaded = present;
    if ([row[@"modified"] longLongValue] <= 0) refresh = refreshVersion();
  }
  NSData *version = [[NSString stringWithFormat:@"%@:%@:%@", row[@"modified"], row[@"size"], refresh]
      dataUsingEncoding:NSUTF8StringEncoding];
  item.itemVersion = [[NSFileProviderItemVersion alloc] initWithContentVersion:version metadataVersion:version];
  return item;
}
@end

static NSData *emptyAnchor(void) {
  return [@"empty" dataUsingEncoding:NSUTF8StringEncoding];
}

static NSData *snapshotAnchor(NSArray *children, NSArray *path) {
  NSArray *sorted = [children sortedArrayUsingComparator:^NSComparisonResult(NSDictionary *a, NSDictionary *b) {
    NSString *ka = [a[@"id"] isKindOfClass:NSString.class] ? a[@"id"] : @"";
    NSString *kb = [b[@"id"] isKindOfClass:NSString.class] ? b[@"id"] : @"";
    return [ka compare:kb];
  }];
  NSMutableString *sig = [refreshVersion() mutableCopy];
  NSURL *root = NSFileProviderManager.defaultManager.documentStorageURL;
  for (NSDictionary *row in sorted) {
    if (![row[@"folder"] boolValue]) {
      NSString *key = identifier([path arrayByAddingObject:row[@"id"]]);
      BOOL present;
      BOOL current = cachedMatches(storageURL(root, key, row[@"name"]), row, &present);
      [sig appendFormat:@"%d%d", present, current];
    }
    [sig appendFormat:@"%@|%@|%d|%@|%@\n",
        row[@"id"] ?: @"", row[@"name"] ?: @"", [row[@"folder"] boolValue],
        row[@"size"] ?: @"", row[@"modified"] ?: @""];
  }
  NSData *utf8 = [sig dataUsingEncoding:NSUTF8StringEncoding];
  uint8_t digest[CC_SHA256_DIGEST_LENGTH];
  CC_SHA256(utf8.bytes, (CC_LONG)utf8.length, digest);
  return [NSData dataWithBytes:digest length:sizeof digest];
}

@interface AndroidEnumerator : NSObject <NSFileProviderEnumerator>
@property(nonatomic,copy) NSArray *path;
@property(atomic,copy) NSData *lastAnchor;
@property(nonatomic,copy) NSURL *registration;
@property(nonatomic,strong) NSFileHandle *lease;
@end

@implementation AndroidEnumerator
- (void)invalidate {
  if (_registration) [NSFileManager.defaultManager removeItemAtURL:_registration error:nil];
  self.lease = nil;
}
- (void)currentSyncAnchorWithCompletionHandler:(void (^)(NSFileProviderSyncAnchor))done {
  if (!_path) { done(emptyAnchor()); return; }
  NSData *cached = self.lastAnchor;
  if (cached) { done(cached); return; }
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    NSError *error = nil;
    NSDictionary *reply = folderRequest(@"list", self.path, nil, nil, &error);
    NSData *anchor = reply ? snapshotAnchor(reply[@"children"], self.path) : emptyAnchor();
    if (reply) self.lastAnchor = anchor;
    done(anchor);
  });
}
- (void)enumerateChangesForObserver:(id<NSFileProviderChangeObserver>)observer
                     fromSyncAnchor:(NSFileProviderSyncAnchor)anchor {
  if (!_path) {
    [observer finishEnumeratingChangesUpToSyncAnchor:emptyAnchor() moreComing:NO];
    return;
  }
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    NSError *error = nil;
    NSDictionary *reply = folderRequest(@"list", self.path, nil, nil, &error);
    if (!reply) { [observer finishEnumeratingWithError:error]; return; }
    NSData *current = snapshotAnchor(reply[@"children"], self.path);
    self.lastAnchor = current;
    if ([anchor isEqualToData:current]) {
      [observer finishEnumeratingChangesUpToSyncAnchor:current moreComing:NO];
      return;
    }
    [observer finishEnumeratingWithError:[NSError errorWithDomain:NSFileProviderErrorDomain
                                                             code:NSFileProviderErrorSyncAnchorExpired
                                                         userInfo:nil]];
  });
}
- (void)enumerateItemsForObserver:(id<NSFileProviderEnumerationObserver>)observer startingAtPage:(NSFileProviderPage)page {
  if (!_path) { [observer finishEnumeratingUpToPage:nil]; return; }
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    NSError *error = nil;
    NSDictionary *reply = folderRequest(@"list", self.path, nil, nil, &error);
    if (!reply) { [observer finishEnumeratingWithError:error]; return; }
    NSArray *children = reply[@"children"];
    self.lastAnchor = snapshotAnchor(children, self.path);
    NSMutableArray *items = [NSMutableArray array];
    for (NSDictionary *row in children)
      [items addObject:[AndroidItem item:row path:[self.path arrayByAddingObject:row[@"id"]]]];
    [observer didEnumerateItems:items];
    [observer finishEnumeratingUpToPage:nil];
  });
}
@end

@interface AndroidProvider : NSFileProviderExtension
@end

@implementation AndroidProvider

- (NSURL *)storageRoot {
  return NSFileProviderManager.defaultManager.documentStorageURL;
}

- (nullable NSFileProviderItem)itemForIdentifier:(NSFileProviderItemIdentifier)key error:(NSError **)error {
  NSArray *path = components(key);
  if (!path) {
    if (error) *error = noSuchItemError();
    return nil;
  }
  NSDictionary *reply = folderRequest(@"item", path, nil, nil, error);
  return reply ? [AndroidItem item:reply[@"item"] path:path] : nil;
}

- (nullable NSURL *)URLForItemWithPersistentIdentifier:(NSFileProviderItemIdentifier)key {
  NSURL *root = self.storageRoot;
  if (!root) return nil;
  if ([key isEqual:NSFileProviderRootContainerItemIdentifier]) return root;
  id<NSFileProviderItem> item = [self itemForIdentifier:key error:nil];
  return item ? storageURL(root, key, item.filename) : nil;
}

- (nullable NSFileProviderItemIdentifier)persistentIdentifierForItemAtURL:(NSURL *)url {
  return persistentID(self.storageRoot, url);
}

- (void)providePlaceholderAtURL:(NSURL *)url completionHandler:(void (^)(NSError * _Nullable))done {
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    if ([NSFileManager.defaultManager fileExistsAtPath:url.path]) { done(nil); return; }
    NSError *error = nil;
    NSString *key = [self persistentIdentifierForItemAtURL:url];
    id<NSFileProviderItem> item = key ? [self itemForIdentifier:key error:&error] : nil;
    if (!item) { done(error ?: noSuchItemError()); return; }
    if (![NSFileManager.defaultManager createDirectoryAtURL:url.URLByDeletingLastPathComponent
                                withIntermediateDirectories:YES attributes:nil error:&error]) {
      done(error);
      return;
    }
    NSURL *placeholder = [NSFileProviderManager placeholderURLForURL:url];
    [NSFileProviderManager writePlaceholderAtURL:placeholder withMetadata:item error:&error];
    done(error);
  });
}

- (void)startProvidingItemAtURL:(NSURL *)url completionHandler:(void (^)(NSError * _Nullable))done {
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    NSError *error = nil;
    NSString *key = [self persistentIdentifierForItemAtURL:url];
    NSArray *path = key ? components(key) : nil;
    if (!path) { done(noSuchItemError()); return; }
    NSDictionary *meta = folderRequest(@"item", path, nil, nil, &error);
    if (!meta) { done(error ?: noSuchItemError()); return; }
    NSDictionary *row = meta[@"item"];
    NSFileManager *fm = NSFileManager.defaultManager;
    if (cachedMatches(url, row, NULL)) {
      [fm removeItemAtURL:[NSFileProviderManager placeholderURLForURL:url] error:nil];
      done(nil);
      return;
    }
    NSURL *dir = url.URLByDeletingLastPathComponent;
    if (![fm createDirectoryAtURL:dir withIntermediateDirectories:YES attributes:nil error:&error]) {
      done(error);
      return;
    }
    NSURL *tmp = [dir URLByAppendingPathComponent:[NSString stringWithFormat:@".tmp-%@", NSUUID.UUID.UUIDString]];
    NSDictionary *reply = folderRequest(@"get", path, tmp, nil, &error);
    if (!reply) { done(error ?: noSuchItemError()); return; }
    NSDictionary *downloaded = reply[@"item"] ?: row;
    if (downloaded[@"modified"]) {
      long long ms = [downloaded[@"modified"] longLongValue];
      struct timeval tv[2] = {};
      tv[0].tv_sec = tv[1].tv_sec = (time_t)(ms / 1000);
      tv[0].tv_usec = tv[1].tv_usec = (suseconds_t)((ms % 1000) * 1000);
      utimes(tmp.fileSystemRepresentation, tv);
    }
    if (rename(tmp.fileSystemRepresentation, url.fileSystemRepresentation) != 0) {
      error = [NSError errorWithDomain:NSPOSIXErrorDomain code:errno userInfo:nil];
      [fm removeItemAtURL:tmp error:nil];
      done(error);
      return;
    }
    [fm removeItemAtURL:[NSFileProviderManager placeholderURLForURL:url] error:nil];
    [NSFileProviderManager.defaultManager signalEnumeratorForContainerItemIdentifier:
        identifier([path subarrayWithRange:NSMakeRange(0, path.count - 1)]) completionHandler:^(NSError *failure) {}];
    done(nil);
  });
}

- (void)itemChangedAtURL:(NSURL *)url {}

- (void)stopProvidingItemAtURL:(NSURL *)url {}

- (nullable id<NSFileProviderEnumerator>)enumeratorForContainerItemIdentifier:(NSFileProviderItemIdentifier)key
                                                                        error:(NSError **)error {
  AndroidEnumerator *enumerator = [AndroidEnumerator new];
  if ([key isEqual:NSFileProviderWorkingSetContainerItemIdentifier]) return enumerator;
  NSArray *path = components(key);
  if (!path) {
    if (error) *error = noSuchItemError();
    return nil;
  }
  enumerator.path = path;
  if (path.count) {
    NSURL *dir = [self.storageRoot URLByAppendingPathComponent:@".enumerators" isDirectory:YES];
    if (![NSFileManager.defaultManager createDirectoryAtURL:dir withIntermediateDirectories:YES
                                                attributes:nil error:error]) return nil;
    enumerator.registration = [dir URLByAppendingPathComponent:NSUUID.UUID.UUIDString];
    enumerator.lease = registerFolder(enumerator.registration, key, error);
    if (!enumerator.lease) return nil;
  }
  return enumerator;
}

@end

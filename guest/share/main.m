// SPDX-License-Identifier: GPL-3.0-or-later
#import <UIKit/UIKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <ImageIO/ImageIO.h>
#include <unistd.h>
#ifndef SHARE_EXTENSION
#import <FileProvider/FileProvider.h>
#import "FolderRegistration.h"
#endif

extern void startClipboard(UILabel *label);
extern NSDictionary *packagePreview(NSString *path, BOOL *ambiguous);

@interface LSApplicationProxy : NSObject
+ (instancetype)applicationProxyForIdentifier:(NSString *)identifier;
- (NSURL *)bundleURL;
@end

@interface LSApplicationWorkspace : NSObject
+ (instancetype)defaultWorkspace;
- (BOOL)openApplicationWithBundleID:(NSString *)identifier;
@end

static NSString *const shareDir = @"/private/var/mobile/Media/iDroidShare";
static NSString *const jobs = @"/private/var/idroid/install-jobs";
static NSString *const results = @"/private/var/mobile/Media/iDroidInbox/.results";

static NSString *text(NSString *zh, NSString *en) {
  return [NSLocale.preferredLanguages.firstObject hasPrefix:@"zh"] ? zh : en;
}

@interface ShareController : UIViewController <UIDocumentPickerDelegate>
@end

@implementation ShareController {
  UILabel *title, *detail;
  UIImageView *icon;
  UIButton *primary, *closeButton;
#ifdef SHARE_EXTENSION
  BOOL dismissed;
#else
  UIButton *connectFolder;
#endif
  NSString *request, *part, *filename, *job, *bundle;
  NSTimer *timer;
  NSTimeInterval started;
}

- (void)viewDidLoad {
  [super viewDidLoad];
  self.view.backgroundColor = UIColor.systemBackgroundColor;
  self.preferredContentSize = CGSizeMake(360, 420);
  title = [UILabel new];
  title.font = [UIFont preferredFontForTextStyle:UIFontTextStyleTitle2];
  detail = [UILabel new];
  detail.font = [UIFont preferredFontForTextStyle:UIFontTextStyleBody];
  detail.textColor = UIColor.secondaryLabelColor;
  for (UILabel *label in @[title, detail]) {
    label.textAlignment = NSTextAlignmentCenter;
    label.numberOfLines = 0;
    label.adjustsFontForContentSizeCategory = YES;
  }
  primary = [UIButton buttonWithConfiguration:UIButtonConfiguration.filledButtonConfiguration primaryAction:nil];
  closeButton = [UIButton buttonWithType:UIButtonTypeSystem];
  [closeButton addTarget:self action:@selector(finish) forControlEvents:UIControlEventTouchUpInside];
  UIView *iconRow = [UIView new];
  icon = [[UIImageView alloc] initWithFrame:CGRectMake(0, 0, 72, 72)];
  icon.translatesAutoresizingMaskIntoConstraints = NO;
  icon.layer.cornerRadius = 16;
  icon.layer.cornerCurve = kCACornerCurveContinuous;
  icon.clipsToBounds = YES;
  [iconRow addSubview:icon];
  [icon.centerXAnchor constraintEqualToAnchor:iconRow.centerXAnchor].active = YES;
  [icon.centerYAnchor constraintEqualToAnchor:iconRow.centerYAnchor].active = YES;
  [icon.widthAnchor constraintEqualToConstant:72].active = YES;
  [icon.heightAnchor constraintEqualToConstant:72].active = YES;
  NSLayoutConstraint *rowHeight = [iconRow.heightAnchor constraintEqualToConstant:72];
  rowHeight.priority = UILayoutPriorityDefaultHigh;
  rowHeight.active = YES;
  iconRow.hidden = YES;
  UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:@[iconRow, title, detail, primary, closeButton]];
  stack.axis = UILayoutConstraintAxisVertical;
#ifndef SHARE_EXTENSION
  connectFolder = [UIButton buttonWithType:UIButtonTypeSystem];
  [connectFolder setTitle:text(@"连接或刷新安卓目录", @"Connect or refresh Android folder") forState:UIControlStateNormal];
  [connectFolder addTarget:self action:@selector(connect) forControlEvents:UIControlEventTouchUpInside];
  [stack addArrangedSubview:connectFolder];
  if (UIDevice.currentDevice.userInterfaceIdiom == UIUserInterfaceIdiomPhone) {
    UILabel *clipboard = [UILabel new];
    clipboard.font = [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote];
    clipboard.textColor = UIColor.secondaryLabelColor;
    clipboard.textAlignment = NSTextAlignmentCenter;
    clipboard.numberOfLines = 0;
    clipboard.text = text(@"从安卓端的剪贴板菜单传递文字", @"Transfer text from the Android clipboard menu");
    [stack addArrangedSubview:clipboard];
    startClipboard(clipboard);
  }
#endif
  stack.spacing = 14;
  stack.translatesAutoresizingMaskIntoConstraints = NO;
  [self.view addSubview:stack];
  UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
  [NSLayoutConstraint activateConstraints:@[
    [stack.centerYAnchor constraintEqualToAnchor:safe.centerYAnchor],
    [stack.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:28],
    [stack.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-28],
    [stack.heightAnchor constraintLessThanOrEqualToAnchor:safe.heightAnchor],
    [primary.heightAnchor constraintEqualToConstant:46]
  ]];
#ifdef SHARE_EXTENSION
  [self preparing];
  NSItemProvider *fileProvider = nil, *dataProvider = nil;
  for (NSExtensionItem *item in self.extensionContext.inputItems) {
    for (NSItemProvider *provider in item.attachments) {
      // A preview may also offer text or a URL. Prefer the archive to its other representations.
      for (NSString *type in @[@"com.apple.itunes.ipa", @"com.opa334.trollstore.tipa"]) {
        if (![provider hasItemConformingToTypeIdentifier:type]) continue;
        [self loadFile:provider type:type];
        return;
      }
      if ([provider hasItemConformingToTypeIdentifier:UTTypeFileURL.identifier]) fileProvider = provider;
      else if ([provider hasItemConformingToTypeIdentifier:UTTypeData.identifier]) dataProvider = provider;
    }
  }
  if (fileProvider) {
    [fileProvider loadItemForTypeIdentifier:UTTypeFileURL.identifier options:nil
        completionHandler:^(id<NSSecureCoding> value, NSError *error) {
      NSURL *url = [(id)value isKindOfClass:NSURL.class] ? (NSURL *)value : nil;
      if (url.isFileURL) [self readFile:url];
      else [self loadFile:fileProvider type:UTTypeData.identifier];
    }];
  } else if (dataProvider) [self loadFile:dataProvider type:UTTypeData.identifier];
  else [self stage:nil error:nil];
#else
  [self finish];
#endif
}

- (void)action:(NSString *)name selector:(SEL)selector {
  [primary removeTarget:self action:NULL forControlEvents:UIControlEventTouchUpInside];
  primary.hidden = !name;
  if (name) {
    [primary setTitle:name forState:UIControlStateNormal];
    [primary addTarget:self action:selector forControlEvents:UIControlEventTouchUpInside];
  }
}

- (void)discardPreview {
  if (part) [NSFileManager.defaultManager removeItemAtPath:part error:nil];
  part = nil;
}

- (void)dealloc {
  if (part) [NSFileManager.defaultManager removeItemAtPath:part error:nil];
}

- (void)finish {
  [timer invalidate];
  [self discardPreview];
  job = bundle = request = nil;
#ifdef SHARE_EXTENSION
  [self completeShareOpening:nil];
#else
  icon.superview.hidden = YES;
  icon.image = nil;
  connectFolder.hidden = NO;
  title.text = @"iDroid";
  detail.text = @"IPA / TIPA";
  closeButton.hidden = YES;
  [self action:text(@"选择安装包", @"Choose a file") selector:@selector(pick)];
#endif
}

#ifdef SHARE_EXTENSION
- (void)viewDidDisappear:(BOOL)animated {
  [super viewDidDisappear:animated];
  dismissed = YES;
  [timer invalidate];
  [self discardPreview];
}

- (void)completeShareOpening:(NSString *)identifier {
  primary.enabled = closeButton.enabled = NO;
  [self.extensionContext completeRequestReturningItems:@[] completionHandler:^(BOOL expired) {
    if (expired) return;
    if (identifier) {
      LSApplicationWorkspace *workspace = [NSClassFromString(@"LSApplicationWorkspace") defaultWorkspace];
      [workspace openApplicationWithBundleID:identifier];
    }
    // Files can dismiss a second request before presentation when it reuses this
    // extension after a LaunchServices rebuild. Retire only after the host completes.
    _exit(0);
  }];
}

- (void)loadFile:(NSItemProvider *)provider type:(NSString *)type {
  [provider loadFileRepresentationForTypeIdentifier:type completionHandler:^(NSURL *url, NSError *error) {
    [self stage:url error:error];
  }];
}
#else
- (void)connect {
  connectFolder.enabled = primary.enabled = NO;
  detail.text = text(@"正在连接…", @"Connecting…");
  void (^finish)(NSString *, NSError *) = ^(NSString *step, NSError *error) {
    dispatch_async(dispatch_get_main_queue(), ^{
      self->connectFolder.enabled = self->primary.enabled = YES;
      if (error) {
        NSString *reason = error.localizedFailureReason ?: error.userInfo[NSDebugDescriptionErrorKey] ?: error.localizedDescription;
        self->detail.text = [NSString stringWithFormat:@"%@ · %@ %ld\n%@", step, error.domain, (long)error.code, reason];
      } else self->detail.text = text(@"在安卓端选择目录后，请在“文件” → “浏览” → “编辑”中启用 iDroid。", @"Choose a folder on Android, then enable iDroid in Files → Browse → Edit.");
    });
  };
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    NSError *error = nil;
    NSFileProviderManager *manager = NSFileProviderManager.defaultManager;
    if (!manager.documentStorageURL) {
      finish(text(@"共享容器", @"Shared container"),
             [NSError errorWithDomain:NSFileProviderErrorDomain code:NSFileProviderErrorProviderNotFound userInfo:nil]);
      return;
    }
    NSURL *root = manager.documentStorageURL;
    NSString *step = text(@"刷新位置", @"Refresh location");
    if (![NSFileManager.defaultManager createDirectoryAtURL:root withIntermediateDirectories:YES attributes:nil error:&error] ||
        ![NSUUID.UUID.UUIDString writeToURL:[root URLByAppendingPathComponent:@".refresh"]
                               atomically:YES encoding:NSUTF8StringEncoding error:&error]) {
      finish(step, error);
      return;
    }
    NSMutableSet *keys = [NSMutableSet setWithObject:NSFileProviderRootContainerItemIdentifier];
    NSURL *dir = [root URLByAppendingPathComponent:@".enumerators" isDirectory:YES];
    for (NSURL *file in [NSFileManager.defaultManager contentsOfDirectoryAtURL:dir
                          includingPropertiesForKeys:nil options:0 error:nil]) {
      NSString *key = activeFolder(file);
      if (key) [keys addObject:key];
    }
    __block NSUInteger pending = keys.count;
    __block NSError *firstError = nil;
    for (NSString *key in keys) {
      [manager signalEnumeratorForContainerItemIdentifier:key completionHandler:^(NSError *failure) {
        dispatch_async(dispatch_get_main_queue(), ^{
          if (!firstError) firstError = failure;
          if (--pending == 0) finish(step, firstError);
        });
      }];
    }
  });
}

- (void)pick {
  UIDocumentPickerViewController *picker = [[UIDocumentPickerViewController alloc]
      initForOpeningContentTypes:@[UTTypeData] asCopy:NO];
  picker.delegate = self;
  [self presentViewController:picker animated:YES completion:nil];
}
- (void)documentPicker:(UIDocumentPickerViewController *)picker didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
  [self preparing];
  [self readFile:urls.firstObject];
}
#endif

- (void)readFile:(NSURL *)url {
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    BOOL scoped = [url startAccessingSecurityScopedResource];
    [self stage:url error:nil];
    if (scoped) [url stopAccessingSecurityScopedResource];
  });
}
- (void)preparing {
#ifndef SHARE_EXTENSION
  connectFolder.hidden = YES;
#endif
  icon.superview.hidden = YES;
  title.text = text(@"正在读取安装包", @"Preparing file");
  detail.text = nil;
  closeButton.hidden = YES;
  [self action:nil selector:NULL];
}

// The provider releases its temporary file when the callback returns.
- (void)stage:(NSURL *)url error:(NSError *)error {
  NSString *uuid = NSUUID.UUID.UUIDString.lowercaseString;
  NSString *tmp = [shareDir stringByAppendingPathComponent:[uuid stringByAppendingString:@".part"]];
  NSString *ext = url.pathExtension.lowercaseString;
  NSString *failure = error.localizedDescription;
  if (!failure && (!url.isFileURL || !([ext isEqual:@"ipa"] || [ext isEqual:@"tipa"])))
    failure = text(@"请选择 IPA 或 TIPA 文件", @"Choose an IPA or TIPA file.");
  NSString *archive = failure ? nil : [tmp stringByAppendingPathComponent:url.lastPathComponent];
  NSFileManager *fm = NSFileManager.defaultManager;
  if (!failure && (![fm createDirectoryAtPath:tmp withIntermediateDirectories:NO attributes:nil error:&error] ||
                   ![fm copyItemAtPath:url.path toPath:archive error:&error]))
    failure = error.localizedDescription;
  BOOL ambiguous = NO;
  NSDictionary *preview = failure ? nil : packagePreview(archive, &ambiguous);
  if (ambiguous) failure = text(@"安装包包含多个应用信息文件", @"Multiple application Info.plist entries.");
  dispatch_async(dispatch_get_main_queue(), ^{
    self->part = tmp;
#ifdef SHARE_EXTENSION
    if (self->dismissed) { [self discardPreview]; return; }
#endif
    self->request = uuid;
    self->filename = url.lastPathComponent;
    self->closeButton.hidden = NO;
    if (failure) { [self failed:failure]; return; }
    self->title.text = text(@"安装此应用？", @"Install this app?");
    [self showPreview:preview];
    [self->closeButton setTitle:text(@"取消", @"Cancel") forState:UIControlStateNormal];
    [self action:text(@"安装", @"Install") selector:@selector(install)];
  });
}

- (void)showPreview:(NSDictionary *)info {
  if (!info) { detail.text = filename; return; }
  NSString *identifier = info[@"CFBundleIdentifier"];
  NSString *name = info[@"CFBundleDisplayName"] ?: info[@"CFBundleName"] ?: filename;
  NSString *version = info[@"CFBundleShortVersionString"] ?: info[@"CFBundleVersion"];
  NSMutableArray *lines = [NSMutableArray arrayWithObjects:
      version ? [NSString stringWithFormat:@"%@  %@", name, version] : name, identifier, nil];
  NSString *minimum = info[@"MinimumOSVersion"];
  if (minimum) {
    BOOL tooOld = [UIDevice.currentDevice.systemVersion compare:minimum options:NSNumericSearch] == NSOrderedAscending;
    [lines addObject:[NSString stringWithFormat:@"%@iOS %@+", tooOld ? text(@"系统版本过低，需要 ", @"Requires ") : @"", minimum]];
  }
  NSURL *installed = [[NSClassFromString(@"LSApplicationProxy") applicationProxyForIdentifier:identifier] bundleURL];
  NSData *data = installed ? [NSData dataWithContentsOfURL:[installed URLByAppendingPathComponent:@"Info.plist"]] : nil;
  NSDictionary *current = data ? [NSPropertyListSerialization propertyListWithData:data options:0 format:nil error:nil] : nil;
  if ([current isKindOfClass:NSDictionary.class]) {
    NSString *old = current[@"CFBundleShortVersionString"] ?: current[@"CFBundleVersion"];
    if ([old isKindOfClass:NSString.class] && version) {
      NSComparisonResult order = [version compare:old options:NSNumericSearch];
      NSString *action = order == NSOrderedAscending ? text(@"降级", @"Downgrade") :
          order == NSOrderedDescending ? text(@"更新", @"Update") : text(@"覆盖安装", @"Reinstall");
      [lines addObject:[NSString stringWithFormat:@"%@  %@ → %@", action, old, version]];
    }
  }
  detail.text = [lines componentsJoinedByString:@"\n"];
  NSData *png = info[@"icon"];
  CGImageSourceRef source = png ? CGImageSourceCreateWithData((__bridge CFDataRef)png, NULL) : NULL;
  if (source) {
    NSDictionary *options = @{(__bridge NSString *)kCGImageSourceCreateThumbnailFromImageAlways:@YES,
                              (__bridge NSString *)kCGImageSourceThumbnailMaxPixelSize:@216};
    CGImageRef image = CGImageSourceCreateThumbnailAtIndex(source, 0, (__bridge CFDictionaryRef)options);
    if (image) { icon.image = [UIImage imageWithCGImage:image]; CGImageRelease(image); }
    CFRelease(source);
  }
  if (!icon.image) icon.image = [UIImage systemImageNamed:@"app.dashed"];
  icon.superview.hidden = NO;
}

- (void)failed:(NSString *)reason {
  [self discardPreview];
  [timer invalidate];
  title.text = text(@"安装未完成", @"Installation incomplete");
  detail.text = reason;
  [self action:nil selector:NULL];
  [closeButton setTitle:text(@"关闭", @"Close") forState:UIControlStateNormal];
}

- (void)install {
  NSString *key = [@"install-" stringByAppendingString:request];
  NSError *error = nil;
  if (![NSFileManager.defaultManager moveItemAtPath:part toPath:[shareDir stringByAppendingPathComponent:key] error:&error]) {
    [self failed:error.localizedDescription];
    return;
  }
  part = nil;
  title.text = text(@"正在安装", @"Installing");
  [self action:nil selector:NULL];
  [closeButton setTitle:text(@"在后台继续", @"Continue in background") forState:UIControlStateNormal];
  started = NSProcessInfo.processInfo.systemUptime;
  __weak ShareController *weakSelf = self;
  timer = [NSTimer scheduledTimerWithTimeInterval:0.5 repeats:YES block:^(NSTimer *t) {
    ShareController *controller = weakSelf;
    if (controller) [controller checkResult];
    else [t invalidate];
  }];
}

- (void)checkResult {
  if (NSProcessInfo.processInfo.systemUptime - started > 300) {
    [timer invalidate];
    title.text = text(@"仍在等待安装结果", @"Still waiting for installation");
    detail.text = text(@"请在 iDroid 安装记录中查看进度", @"Check installation history in iDroid.");
    return;
  }
  if (!job) {
    for (NSString *name in [NSFileManager.defaultManager contentsOfDirectoryAtPath:jobs error:nil])
      if ([name hasSuffix:request]) { job = name; break; }
    if (!job) return;
  }
  NSString *record = [NSString stringWithContentsOfFile:[jobs stringByAppendingPathComponent:job]
                                              encoding:NSUTF8StringEncoding error:nil];
  NSArray *row = [record componentsSeparatedByString:@"\n"];
  if (row.count < 4) return;
  NSString *state = row[2], *message = row[3];
  if ([state isEqual:@"waiting"]) {
    NSString *receipt = [NSString stringWithContentsOfFile:[results stringByAppendingPathComponent:job]
                                                 encoding:NSUTF8StringEncoding error:nil];
    if (!receipt) return;
    NSRange separator = [receipt rangeOfString:@"\n"];
    if (separator.location == NSNotFound) return;
    state = [receipt substringToIndex:separator.location];
    message = [receipt substringFromIndex:NSMaxRange(separator)];
  }
  if ([state isEqual:@"installed"]) {
    [timer invalidate];
    title.text = text(@"安装完成", @"Installed");
    bundle = message;
    [closeButton setTitle:text(@"完成", @"Done") forState:UIControlStateNormal];
    if (bundle.length) [self action:text(@"打开", @"Open") selector:@selector(openInstalled)];
  } else if ([state isEqual:@"unpacking"]) {
    title.text = text(@"正在解包", @"Unpacking");
  } else if ([state isEqual:@"registering"]) {
    title.text = text(@"正在注册应用", @"Registering app");
  } else if ([@[@"queued", @"checking", @"moving", @"waiting", @"restoring"] containsObject:state]) {
    title.text = text(@"正在安装", @"Installing");
  } else {
    [self failed:message.length ? message : text(@"请查看 iDroid 安装记录", @"Check iDroid installation history.")];
  }
}

- (void)openInstalled {
#ifdef SHARE_EXTENSION
  [self completeShareOpening:bundle];
#else
  LSApplicationWorkspace *workspace = [NSClassFromString(@"LSApplicationWorkspace") defaultWorkspace];
  if ([workspace openApplicationWithBundleID:bundle]) [self finish];
  else detail.text = text(@"无法直接打开，请从主屏幕打开应用。", @"Open the app from the Home Screen.");
#endif
}
@end

#ifndef SHARE_EXTENSION
@interface InstallDelegate : UIResponder <UIApplicationDelegate>
@end
@implementation InstallDelegate
@end
@interface InstallScene : UIResponder <UIWindowSceneDelegate>
@property(nonatomic,strong) UIWindow *window;
@end
@implementation InstallScene
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
  self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
  self.window.rootViewController = [ShareController new];
  [self.window makeKeyAndVisible];
}
- (void)sceneDidDisconnect:(UIScene *)scene { self.window = nil; }
@end
int main(int argc, char **argv) {
  @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(InstallDelegate.class)); }
}
#endif

// SPDX-License-Identifier: GPL-3.0-or-later
#import <CoreLocation/CoreLocation.h>
#import <CoreMotion/CoreMotion.h>
#import <UIKit/UIKit.h>
#import <objc/runtime.h>
#import "Motion.h"

// Initializers and vector ABI checked using method_getTypeEncoding on the guest.
// Unlike the public CMQuaternion getter, this initializer takes the scalar
// first. Verified by round-tripping single-axis rotations on the guest.
typedef struct { double w, x, y, z; } AttitudeQuaternion;
@interface CMAttitude (Panel)
- (instancetype)initWithQuaternion:(AttitudeQuaternion)q;
@end
@interface CMAccelerometerData (Panel)
- (instancetype)initWithAcceleration:(Vector3)v andTimestamp:(double)t;
@end
@interface CMGyroData (Panel)
- (instancetype)initWithRotationRate:(Vector3)v andTimestamp:(double)t;
@end
@interface CMMagnetometerData (Panel)
- (instancetype)initWithMagneticField:(Vector3)v andTimestamp:(double)t;
@end

// Both systems use portrait device axes. Android reports proper acceleration in
// m/s²; Core Motion reports gravity toward Earth in g. Angular rates are rad/s.
static Vector3 inG(Vector3 v) { return (Vector3){-v.x / 9.80665, -v.y / 9.80665, -v.z / 9.80665}; }
static CMAcceleration acceleration(Vector3 v) {
  Vector3 a = inG(v);
  return (CMAcceleration){a.x, a.y, a.z};
}
@interface PanelMotion : CMDeviceMotion {
@public MotionSample sample;
  CMAttitude *orientation;
  double timestamp;
}
@end
@implementation PanelMotion
- (NSTimeInterval)timestamp { return timestamp; }
- (CMAttitude *)attitude { return orientation; }
- (double)heading { return sample.heading; }
// Compass asks Core Motion for the calibration level separately. The inherited
// accessor expects a hardware-specific backing object which this adapter lacks.
- (int)magneticFieldCalibrationLevel { return self.magneticField.accuracy; }
- (double)headingAccuracy { return sample.headingError; }
- (BOOL)isInitialized { return YES; }
- (BOOL)hasInternalState { return NO; }
- (CMDeviceMotionSensorLocation)sensorLocation { return CMDeviceMotionSensorLocationDefault; }
- (CMAcceleration)gravity { return acceleration(sample.gravity); }
- (CMAcceleration)userAcceleration { return acceleration(sample.linear); }
- (CMRotationRate)rotationRate { return (CMRotationRate){sample.rate.x, sample.rate.y, sample.rate.z}; }
- (CMCalibratedMagneticField)magneticField {
  return (CMCalibratedMagneticField){{sample.field.x, sample.field.y, sample.field.z},
      hasSensor(&sample, Magnetometer) ? sample.accuracy - 1 : CMMagneticFieldCalibrationAccuracyUncalibrated};
}
- (id)copyWithZone:(NSZone *)zone { return self; }
@end

@interface PanelHeading : CLHeading {
@public MotionSample sample;
  NSDate *date;
  double degrees;
}
@end
@implementation PanelHeading
- (CLLocationDirection)magneticHeading { return degrees; }
- (CLLocationDirection)trueHeading { return -1; }  // No declination without a location.
- (CLLocationDirection)headingAccuracy { return sample.headingError; }
- (NSDate *)timestamp { return date; }
- (double)x { return sample.field.x; }
- (double)y { return sample.field.y; }
- (double)z { return sample.field.z; }
- (id)copyWithZone:(NSZone *)zone { return self; }
@end

enum { DeviceMotion = 7, Heading };
static char keys[Heading + 1];
static dispatch_queue_t sensors;
static BOOL paused;
typedef void (^Handler)(id, NSError *);
@interface PanelSubscription : NSObject
@property(nonatomic, weak) id owner;
@property(nonatomic, strong) NSOperationQueue *queue;
@property(nonatomic, copy) Handler callback;
@property(atomic, strong) id latest;
@property(nonatomic) int kind;
@property(nonatomic) uint64_t interval, previous;
@property(nonatomic) double origin;
@property(nonatomic) CMAttitudeReferenceFrame frame;
@end

static PanelSubscription *subscription(id owner, int kind) {
  return objc_getAssociatedObject(owner, &keys[kind]);
}

@implementation PanelSubscription
- (id)convert:(MotionSample)s uptime:(double)uptime {
  switch (_kind) {
    case Accelerometer:
      return [[CMAccelerometerData alloc] initWithAcceleration:inG(s.acceleration) andTimestamp:motionTime(&s, Accelerometer, uptime)];
    case Gyro:
      return [[CMGyroData alloc] initWithRotationRate:s.rate andTimestamp:motionTime(&s, Gyro, uptime)];
    case Magnetometer:
      return [[CMMagnetometerData alloc] initWithMagneticField:s.field andTimestamp:motionTime(&s, Magnetometer, uptime)];
    case Heading: {
      if (!hasSensor(&s, NorthReference)) return nil;
      if (!hasSensor(&s, Magnetometer)) s.field = (Vector3){0};
      PanelHeading *h = [PanelHeading new];
      h->sample = s;
      h->date = NSDate.date;
      CLLocationManager *manager = self.owner;
      double offset = 0;
      switch (manager.headingOrientation) {
        case CLDeviceOrientationPortraitUpsideDown: offset = 180; break;
        case CLDeviceOrientationLandscapeLeft: offset = 90; break;
        case CLDeviceOrientationLandscapeRight: offset = -90; break;
        default: break;
      }
      h->degrees = fmod(s.heading + offset + 360, 360);
      CLHeading *last = self.latest;
      if (last && fabs(remainder(last.magneticHeading - h->degrees, 360)) < manager.headingFilter) return last;
      return h;
    }
    default: {
      // Game rotation still supplies tilt without a north reference. The third
      // row of the device-to-world rotation gives world up in device axes.
      if (!hasSensor(&s, NorthReference)) {
        if (_frame == CMAttitudeReferenceFrameXMagneticNorthZVertical ||
            _frame == CMAttitudeReferenceFrameXTrueNorthZVertical) return nil;
        s.heading = s.headingError = -1;
      }
      if (!hasSensor(&s, Gravity)) {
        s.gravity = (Vector3){9.80665f * 2 * (s.x*s.z - s.w*s.y),
                             9.80665f * 2 * (s.y*s.z + s.w*s.x),
                             9.80665f * (1 - 2 * (s.x*s.x + s.y*s.y))};
      }
      if (!hasSensor(&s, Linear)) s.linear = (Vector3){0};
      if (!hasSensor(&s, Gyro)) s.rate = (Vector3){0};
      if (!hasSensor(&s, Magnetometer)) s.field = (Vector3){0};
      // Android's world basis is east/north/up. Rotate into north/west/up,
      // or use the initial horizontal device X axis for arbitrary Z-vertical.
      if (isnan(_origin)) _origin = (_frame == CMAttitudeReferenceFrameXMagneticNorthZVertical) ? M_PI_2 :
          atan2(2*(s.w*s.z + s.x*s.y), 1 - 2*(s.y*s.y + s.z*s.z));
      double c = cos(_origin / 2), k = sin(_origin / 2);
      AttitudeQuaternion q = {
          .w = c*s.w + k*s.z, .x = c*s.x + k*s.y,
          .y = c*s.y - k*s.x, .z = c*s.z - k*s.w};
      PanelMotion *m = [PanelMotion new];
      m->sample = s;
      m->timestamp = motionTime(&s, Rotation, uptime);
      m->orientation = [[CMAttitude alloc] initWithQuaternion:q];
      return m;
    }
  }
}
- (void)poll {
  if (!self.owner || subscription(self.owner, _kind) != self) return;
  // All managers in this process share one serial read for each sampling tick.
  static MotionSample sample;
  static double lastRead;
  double now = NSProcessInfo.processInfo.systemUptime;
  if (!paused && now - lastRead >= 0.012) {
    lastRead = now;
    if (!readMotion(&sample)) sample.valid = 0;
  }
  int type = _kind >= DeviceMotion ? Rotation : _kind;
  if (paused || !hasSensor(&sample, type)) self.latest = nil;
  else if (sample.time[type] > _previous) {
    _previous = sample.time[type];
    id item = [self convert:sample uptime:lastRead];
    if (item != self.latest) {
      self.latest = item;
      if (_callback && item) [_queue addOperationWithBlock:^{
        if (self.owner && subscription(self.owner, self.kind) == self && self.latest == item) self.callback(item, nil);
      }];
    }
  }
  uint64_t delay = paused || !sample.valid ? NSEC_PER_SEC / 4 : _interval;
  __weak PanelSubscription *weak = self;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay), sensors, ^{ [weak poll]; });
}
@end

static void begin(id owner, int kind, double interval, CMAttitudeReferenceFrame frame, NSOperationQueue *queue, Handler handler) {
  PanelSubscription *stream = [PanelSubscription new];
  stream.owner = owner;
  stream.kind = kind;
  stream.frame = frame;
  stream.origin = NAN;
  stream.interval = fmax(0.02, fmin(interval, 1)) * NSEC_PER_SEC;
  stream.queue = queue;
  stream.callback = handler;
  objc_setAssociatedObject(owner, &keys[kind], stream, OBJC_ASSOCIATION_RETAIN);
  dispatch_async(sensors, ^{ [stream poll]; });
}
static void end(id owner, int kind) { objc_setAssociatedObject(owner, &keys[kind], nil, OBJC_ASSOCIATION_RETAIN); }
static void startHeading(CLLocationManager *manager, SEL cmd) {
  __weak CLLocationManager *weak = manager;
  begin(manager, Heading, 0.05, 0, NSOperationQueue.mainQueue, ^(id h, NSError *error) {
    CLLocationManager *m = weak;
    id<CLLocationManagerDelegate> delegate = m.delegate;
    if ([delegate respondsToSelector:@selector(locationManager:didUpdateHeading:)])
      [delegate locationManager:m didUpdateHeading:h];
  });
}
static void stopHeading(id m, SEL cmd) { end(m, Heading); }
static id heading(id m, SEL cmd) { return subscription(m, Heading).latest; }
static BOOL available(id m, SEL cmd) { return YES; }
static BOOL headingAvailable(id m, SEL cmd) {
  MotionSample s;
  return readMotion(&s) && hasSensor(&s, NorthReference);
}

// Replace only the public entry points used by Compass and Measure. No global
// motion daemon, background feed or changes to unrelated apps.
static void replace(Class cls, SEL op, IMP implementation) {
  Method method = class_getInstanceMethod(cls, op);
  if (method) class_replaceMethod(cls, op, implementation, method_getTypeEncoding(method));
}
__attribute__((constructor)) static void installMotion(void) {
  const char *name = getprogname();
  if (!name || (strcmp(name,"Compass") && strcmp(name,"Measure"))) return;
  @autoreleasepool {
    sensors = dispatch_queue_create("idroid.motion", DISPATCH_QUEUE_SERIAL);
    NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
    [center addObserverForName:UIApplicationDidEnterBackgroundNotification object:nil queue:nil usingBlock:^(NSNotification *n) {
      dispatch_async(sensors, ^{ paused = YES; });
    }];
    [center addObserverForName:UIApplicationWillEnterForegroundNotification object:nil queue:nil usingBlock:^(NSNotification *n) {
      dispatch_async(sensors, ^{ paused = NO; });
    }];
    Class location = CLLocationManager.class;
    replace(object_getClass(location), @selector(headingAvailable), (IMP)headingAvailable);
    replace(location, @selector(startUpdatingHeading), (IMP)startHeading);
    replace(location, @selector(stopUpdatingHeading), (IMP)stopHeading);
    replace(location, @selector(heading), (IMP)heading);
    Class cls = CMMotionManager.class;
#define SET(op, block) replace(cls, @selector(op), imp_implementationWithBlock(block))
#define STREAM(kind, getter, interval) \
    replace(cls, @selector(is##kind##Available), (IMP)available); \
    SET(is##kind##Active, ^BOOL(id m) { return subscription(m,kind) != nil; }); \
    SET(getter, ^id(id m) { return subscription(m,kind).latest; }); \
    SET(stop##kind##Updates, ^(id m) { end(m,kind); }); \
    SET(start##kind##Updates, ^(CMMotionManager *m) { begin(m,kind,m.interval,1,nil,nil); }); \
    SET(start##kind##UpdatesToQueue:withHandler:, ^(CMMotionManager *m, NSOperationQueue *q, Handler h) { begin(m,kind,m.interval,1,q,h); })
    STREAM(Accelerometer, accelerometerData, accelerometerUpdateInterval);
    STREAM(Gyro, gyroData, gyroUpdateInterval);
    STREAM(Magnetometer, magnetometerData, magnetometerUpdateInterval);
    STREAM(DeviceMotion, deviceMotion, deviceMotionUpdateInterval);
    SET(attitudeReferenceFrame, ^CMAttitudeReferenceFrame(id m) { return subscription(m,DeviceMotion).frame; });
    SET(startDeviceMotionUpdatesUsingReferenceFrame:, ^(CMMotionManager *m, CMAttitudeReferenceFrame f) {
      begin(m,DeviceMotion,m.deviceMotionUpdateInterval,f,nil,nil);
    });
    SET(startDeviceMotionUpdatesUsingReferenceFrame:toQueue:withHandler:, ^(CMMotionManager *m, CMAttitudeReferenceFrame f, NSOperationQueue *q, Handler h) {
      begin(m,DeviceMotion,m.deviceMotionUpdateInterval,f,q,h);
    });
#undef STREAM
#undef SET
  }
}

#import <Foundation/Foundation.h>
#include "lte_watchdog_fsm.h"

NS_ASSUME_NONNULL_BEGIN

FOUNDATION_EXPORT NSString *const LTWVersionString;
FOUNDATION_EXPORT NSString *const LTWLockMarkerPath;
FOUNDATION_EXPORT NSString *const LTWLogFilePath;
FOUNDATION_EXPORT NSString *const LTWLogRotatedPath;
FOUNDATION_EXPORT NSString *const LTWPrefsFilePath;

@interface LTWRadioStatus : NSObject
@property (nonatomic, assign) BOOL airplaneMode;
@property (nonatomic, assign) BOOL activeVoiceCall;
@property (nonatomic, assign) BOOL simReady;
@property (nonatomic, assign) BOOL registered;
@property (nonatomic, assign) ltw_rat_class_t ratClass;
@property (nonatomic, copy) NSString *sanitizedRATLabel;
@property (nonatomic, copy) NSString *sanitizedRegistrationLabel;
@property (nonatomic, assign) BOOL imsVoiceKnown;
@property (nonatomic, assign) BOOL imsVoiceRegistered;
@property (nonatomic, assign) BOOL lockMarkerPresent;
- (ltw_snapshot_t)snapshot;
@end

@interface CTRadioBridge : NSObject

@property (nonatomic, copy, nullable) void (^onEvent)(NSString *eventName);

- (instancetype)init;
- (void)startObserving;
- (void)stopObserving;

- (LTWRadioStatus *)readStatus;

- (BOOL)setRATSelectionLTEWithErrorDomain:(int32_t *)domainOut errorCode:(int32_t *)codeOut;
- (BOOL)setRATSelectionAutomaticWithErrorDomain:(int32_t *)domainOut errorCode:(int32_t *)codeOut;

- (BOOL)lockMarkerExists;
- (BOOL)writeLockMarker;
- (BOOL)removeLockMarker;

- (ltw_config_t)loadConfig;
- (NSDictionary<NSString *, id> *)probeReadOnly;

@end

FOUNDATION_EXPORT void LTWAppendLog(NSString *message);

NS_ASSUME_NONNULL_END

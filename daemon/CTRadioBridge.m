#import "CTRadioBridge.h"

#import <CoreFoundation/CoreFoundation.h>
#import <CoreTelephony/CTTelephonyNetworkInfo.h>
#import <dlfcn.h>
#import <string.h>
#import <sys/stat.h>
#import <unistd.h>

NSString *const LTWVersionString = @"0.1.0";
NSString *const LTWLockMarkerPath = @"/var/jb/var/db/lte-watchdog/lock-active";
NSString *const LTWLogFilePath = @"/var/jb/var/log/lte-watchdog.log";
NSString *const LTWLogRotatedPath = @"/var/jb/var/log/lte-watchdog.log.1";
NSString *const LTWPrefsFilePath = @"/var/jb/var/mobile/Library/Preferences/com.hoan.ltewatchdog.plist";

static NSString *const LTWSystemRadiosPlistPath = @"/var/preferences/SystemConfiguration/com.apple.radios.plist";
static const unsigned long long LTWMaxLogBytes = 256ULL * 1024ULL;

typedef void *LTWCTServerConnectionRef;
typedef LTWCTServerConnectionRef (*LTWCTCreateFn)(CFAllocatorRef allocator, void *callback, void *context);
typedef void *(*LTWCTSetRATFn)(LTWCTServerConnectionRef connection, CFStringRef selection, void *unused);
typedef void *(*LTWCTGetRATFn)(LTWCTServerConnectionRef connection, CFStringRef *selectionOut, void *unused);

@protocol LTWCTClient <NSObject>
- (instancetype)initWithQueue:(dispatch_queue_t)queue;
@optional
- (id)getSubscriptionInfoWithError:(NSError **)error;
- (id)getCurrentDataSubscriptionContextSync:(NSError **)error;
- (id)getRegistrationStatus:(id)context error:(NSError **)error;
- (id)getIMSRegistrationStatus:(id)context error:(NSError **)error;
@end

@protocol LTWCTSubscriptionInfo <NSObject>
- (NSArray *)subscriptions;
@end

@protocol LTWCTContext <NSObject>
- (long long)slotID;
- (BOOL)isSimPresent;
- (BOOL)isSimGood;
@end

@protocol LTWCTIMSStatus <NSObject>
@optional
- (BOOL)isRegisteredForVoice;
- (BOOL)isRegisteredForSMS;
@end

@protocol LTWRadiosPreferences <NSObject>
- (BOOL)airplaneMode;
@optional
- (void)refresh;
- (void)setDelegate:(id)delegate;
@end

@protocol LTWCXCall <NSObject>
- (BOOL)hasEnded;
@end

@protocol LTWCXCallObserver <NSObject>
- (NSArray *)calls;
- (void)setDelegate:(id)delegate queue:(dispatch_queue_t)queue;
@end

static void LTWCTNoopCallback(LTWCTServerConnectionRef conn, CFStringRef notif, CFDictionaryRef info, void *ctx) {
    (void)conn;
    (void)notif;
    (void)info;
    (void)ctx;
}

static const char *LTWSkipObjCTypeQualifiers(const char *type) {
    while (type && *type && strchr("rnNoORV", *type)) {
        type++;
    }
    return type;
}

static BOOL LTWHasObjectErrorABI(id obj, SEL selector, NSUInteger objectArgs) {
    if (!obj || ![obj respondsToSelector:selector]) {
        return NO;
    }
    NSMethodSignature *sig = [obj methodSignatureForSelector:selector];
    NSUInteger errorIndex = 2 + objectArgs;
    if (!sig || sig.numberOfArguments != errorIndex + 1) {
        return NO;
    }
    const char *retType = LTWSkipObjCTypeQualifiers(sig.methodReturnType);
    const char *errType = LTWSkipObjCTypeQualifiers([sig getArgumentTypeAtIndex:errorIndex]);
    if (!retType || retType[0] != '@' || !errType || errType[0] != '^' || errType[1] != '@') {
        return NO;
    }
    for (NSUInteger i = 0; i < objectArgs; i++) {
        const char *argType = LTWSkipObjCTypeQualifiers([sig getArgumentTypeAtIndex:2 + i]);
        if (!argType || argType[0] != '@') {
            return NO;
        }
    }
    return YES;
}

static NSString *LTWFormatTimestampUTC(void) {
    static NSDateFormatter *formatter = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        formatter = [[NSDateFormatter alloc] init];
        formatter.locale = [NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"];
        formatter.timeZone = [NSTimeZone timeZoneForSecondsFromGMT:0];
        formatter.dateFormat = @"yyyy-MM-dd'T'HH:mm:ss'Z'";
    });
    return [formatter stringFromDate:[NSDate date]];
}

void LTWAppendLog(NSString *message) {
    if (message.length == 0) {
        return;
    }
    static dispatch_queue_t logQueue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        logQueue = dispatch_queue_create("com.hoan.ltewatchdog.log", DISPATCH_QUEUE_SERIAL);
    });
    NSString *line = [NSString stringWithFormat:@"%@ %@\n", LTWFormatTimestampUTC(), message];
    dispatch_sync(logQueue, ^{
        NSString *dir = [LTWLogFilePath stringByDeletingLastPathComponent];
        [[NSFileManager defaultManager] createDirectoryAtPath:dir
                                  withIntermediateDirectories:YES
                                                   attributes:@{ NSFilePosixPermissions: @(0755) }
                                                        error:nil];
        struct stat st;
        if (stat(LTWLogFilePath.fileSystemRepresentation, &st) == 0 &&
            (unsigned long long)st.st_size >= LTWMaxLogBytes) {
            unlink(LTWLogRotatedPath.fileSystemRepresentation);
            rename(LTWLogFilePath.fileSystemRepresentation, LTWLogRotatedPath.fileSystemRepresentation);
        }
        NSData *data = [line dataUsingEncoding:NSUTF8StringEncoding];
        if (!data) {
            return;
        }
        const char *path = LTWLogFilePath.fileSystemRepresentation;
        FILE *fp = fopen(path, "ab");
        if (fp) {
            (void)fwrite(data.bytes, 1, data.length, fp);
            fclose(fp);
        }
    });
}

static void LTWClassifyRATString(NSString *raw, ltw_rat_class_t *classOut, NSString **labelOut) {
    if (![raw isKindOfClass:NSString.class] || raw.length == 0) {
        *classOut = LTW_RAT_NONE;
        *labelOut = @"NONE";
        return;
    }
    if ([raw containsString:@"NRNSA"]) {
        *classOut = LTW_RAT_NR;
        *labelOut = @"NRNSA";
    } else if ([raw rangeOfString:@"NR" options:0].location != NSNotFound &&
               ![raw containsString:@"Unknown"]) {
        *classOut = LTW_RAT_NR;
        *labelOut = @"NR";
    } else if ([raw containsString:@"LTE"]) {
        *classOut = LTW_RAT_LTE;
        *labelOut = @"LTE";
    } else if ([raw containsString:@"HSDPA"]) {
        *classOut = LTW_RAT_3G;
        *labelOut = @"HSDPA";
    } else if ([raw containsString:@"HSUPA"]) {
        *classOut = LTW_RAT_3G;
        *labelOut = @"HSUPA";
    } else if ([raw containsString:@"WCDMA"]) {
        *classOut = LTW_RAT_3G;
        *labelOut = @"WCDMA";
    } else if ([raw containsString:@"UTRAN"]) {
        *classOut = LTW_RAT_3G;
        *labelOut = @"UTRAN";
    } else if ([raw containsString:@"eHRPD"]) {
        *classOut = LTW_RAT_3G;
        *labelOut = @"eHRPD";
    } else if ([raw containsString:@"EVDO"]) {
        *classOut = LTW_RAT_3G;
        *labelOut = @"CDMAEVDO";
    } else if ([raw containsString:@"CDMAHybrid"]) {
        *classOut = LTW_RAT_3G;
        *labelOut = @"CDMAHybrid";
    } else if ([raw containsString:@"CDMA1x"]) {
        *classOut = LTW_RAT_2G;
        *labelOut = @"CDMA1x";
    } else if ([raw containsString:@"GPRS"]) {
        *classOut = LTW_RAT_2G;
        *labelOut = @"GPRS";
    } else if ([raw containsString:@"Edge"] || [raw containsString:@"EDGE"]) {
        *classOut = LTW_RAT_2G;
        *labelOut = @"Edge";
    } else if ([raw containsString:@"GSM"]) {
        *classOut = LTW_RAT_2G;
        *labelOut = @"GSM";
    } else {
        *classOut = LTW_RAT_NONE;
        *labelOut = @"UNKNOWN";
    }
}

@implementation LTWRadioStatus

- (instancetype)init {
    self = [super init];
    if (self) {
        _sanitizedRATLabel = @"NONE";
        _sanitizedRegistrationLabel = @"unknown";
    }
    return self;
}

- (ltw_snapshot_t)snapshot {
    ltw_snapshot_t snap;
    snap.airplane_mode = _airplaneMode;
    snap.active_voice_call = _activeVoiceCall;
    snap.sim_ready = _simReady;
    snap.registered = _registered;
    snap.rat_class = _ratClass;
    return snap;
}

@end

@interface CTRadioBridge () {
    void *_ctHandle;
    void *_appSupportHandle;
    void *_callKitHandle;
    LTWCTCreateFn _ctCreateFn;
    LTWCTSetRATFn _ctSetRATFn;
    LTWCTGetRATFn _ctGetRATFn;
    CFStringRef _ratSelectionLTE;
    CFStringRef _ratSelectionAuto;
    LTWCTServerConnectionRef _ctConn;
    dispatch_queue_t _ctClientQueue;
    id _ctClient;
    CTTelephonyNetworkInfo *_networkInfo;
    id _radiosPrefs;
    id _callObserver;
    BOOL _observing;
    NSString *_radiosNotifName;
    id _ratObserverToken;
    id _radiosObserverToken;
}
@end

@implementation CTRadioBridge

- (instancetype)init {
    self = [super init];
    if (self) {
        _ctClientQueue = dispatch_queue_create("com.hoan.ltewatchdog.ct", DISPATCH_QUEUE_SERIAL);
        [self resolveSymbols];
        [self initObjects];
    }
    return self;
}

- (void)dealloc {
    [self stopObserving];
    if (_ctConn != NULL) {
        CFRelease((CFTypeRef)_ctConn);
        _ctConn = NULL;
    }
}

- (void)resolveSymbols {
    _ctHandle = dlopen("/System/Library/Frameworks/CoreTelephony.framework/CoreTelephony",
                       RTLD_LAZY | RTLD_LOCAL);
    if (_ctHandle) {
        _ctCreateFn = (LTWCTCreateFn)dlsym(_ctHandle, "_CTServerConnectionCreate");
        _ctSetRATFn = (LTWCTSetRATFn)dlsym(_ctHandle, "_CTServerConnectionSetRATSelection");
        _ctGetRATFn = (LTWCTGetRATFn)dlsym(_ctHandle, "_CTServerConnectionGetRATSelection");
        CFStringRef *ltePtr = (CFStringRef *)dlsym(_ctHandle, "kCTRegistrationRATSelection6");
        CFStringRef *autoPtr = (CFStringRef *)dlsym(_ctHandle, "kCTRegistrationRATSelection7");
        if (ltePtr && *ltePtr) {
            _ratSelectionLTE = *ltePtr;
        }
        if (autoPtr && *autoPtr) {
            _ratSelectionAuto = *autoPtr;
        }
    }
    _appSupportHandle = dlopen("/System/Library/PrivateFrameworks/AppSupport.framework/AppSupport",
                               RTLD_LAZY | RTLD_LOCAL);
    if (_appSupportHandle) {
        CFStringRef *notifPtr = (CFStringRef *)dlsym(_appSupportHandle,
                                                     "RadiosPreferencesAirplaneModeDidChangeNotification");
        if (notifPtr && *notifPtr) {
            _radiosNotifName = [(__bridge NSString *)(*notifPtr) copy];
        }
    }
    _callKitHandle = dlopen("/System/Library/Frameworks/CallKit.framework/CallKit",
                            RTLD_LAZY | RTLD_LOCAL);
}

- (void)initObjects {
    @try {
        _networkInfo = [[CTTelephonyNetworkInfo alloc] init];
    } @catch (__unused NSException *ex) {
        _networkInfo = nil;
    }

    Class ctClientClass = NSClassFromString(@"CoreTelephonyClient");
    if (ctClientClass && [ctClientClass instancesRespondToSelector:@selector(initWithQueue:)]) {
        @try {
            _ctClient = [(id<LTWCTClient>)[ctClientClass alloc] initWithQueue:_ctClientQueue];
        } @catch (__unused NSException *ex) {
            _ctClient = nil;
        }
    }

    Class radiosClass = NSClassFromString(@"RadiosPreferences");
    if (radiosClass) {
        @try {
            _radiosPrefs = [[radiosClass alloc] init];
        } @catch (__unused NSException *ex) {
            _radiosPrefs = nil;
        }
    }

    Class callObsClass = NSClassFromString(@"CXCallObserver");
    if (callObsClass) {
        @try {
            _callObserver = [[callObsClass alloc] init];
        } @catch (__unused NSException *ex) {
            _callObserver = nil;
        }
    }
}

- (LTWCTServerConnectionRef)ensureServerConnection {
    if (_ctConn != NULL) {
        return _ctConn;
    }
    if (!_ctCreateFn) {
        return NULL;
    }
    _ctConn = _ctCreateFn(kCFAllocatorDefault, (void *)LTWCTNoopCallback, NULL);
    return _ctConn;
}

- (void)emitEvent:(NSString *)name {
    if (!self.onEvent) {
        return;
    }
    void (^handler)(NSString *) = self.onEvent;
    dispatch_async(dispatch_get_main_queue(), ^{
        handler(name);
    });
}

/* RadiosPreferences delegate callback. */
- (void)airplaneModeChanged {
    [self emitEvent:@"airplane_mode"];
}

/* CXCallObserver delegate callback. */
- (void)callObserver:(id)callObserver callChanged:(id)call {
    (void)callObserver;
    (void)call;
    [self emitEvent:@"voice_call"];
}

- (void)startObserving {
    if (_observing) {
        return;
    }
    _observing = YES;

    __weak typeof(self) weakSelf = self;
    _ratObserverToken = [[NSNotificationCenter defaultCenter]
        addObserverForName:CTServiceRadioAccessTechnologyDidChangeNotification
                    object:nil
                     queue:NSOperationQueue.mainQueue
                usingBlock:^(__unused NSNotification *note) {
                    [weakSelf emitEvent:@"rat_change"];
                }];

    if (_radiosPrefs && [_radiosPrefs respondsToSelector:@selector(setDelegate:)]) {
        @try {
            [(id<LTWRadiosPreferences>)_radiosPrefs setDelegate:self];
        } @catch (__unused NSException *ex) {
        }
    }

    if (_radiosNotifName.length > 0) {
        _radiosObserverToken = [[NSNotificationCenter defaultCenter]
            addObserverForName:_radiosNotifName
                        object:nil
                         queue:NSOperationQueue.mainQueue
                    usingBlock:^(__unused NSNotification *note) {
                        [weakSelf emitEvent:@"airplane_notif"];
                    }];
    }

    if (_callObserver && [_callObserver respondsToSelector:@selector(setDelegate:queue:)]) {
        @try {
            [(id<LTWCXCallObserver>)_callObserver setDelegate:self queue:dispatch_get_main_queue()];
        } @catch (__unused NSException *ex) {
        }
    }
}

- (void)stopObserving {
    if (!_observing) {
        return;
    }
    _observing = NO;
    if (_ratObserverToken) {
        [[NSNotificationCenter defaultCenter] removeObserver:_ratObserverToken];
        _ratObserverToken = nil;
    }
    if (_radiosObserverToken) {
        [[NSNotificationCenter defaultCenter] removeObserver:_radiosObserverToken];
        _radiosObserverToken = nil;
    }
    if (_radiosPrefs && [_radiosPrefs respondsToSelector:@selector(setDelegate:)]) {
        @try {
            [(id<LTWRadiosPreferences>)_radiosPrefs setDelegate:nil];
        } @catch (__unused NSException *ex) {
        }
    }
    if (_callObserver && [_callObserver respondsToSelector:@selector(setDelegate:queue:)]) {
        @try {
            [(id<LTWCXCallObserver>)_callObserver setDelegate:nil queue:nil];
        } @catch (__unused NSException *ex) {
        }
    }
}

- (BOOL)readAirplaneMode {
    if (_radiosPrefs && [_radiosPrefs respondsToSelector:@selector(airplaneMode)]) {
        @try {
            if ([_radiosPrefs respondsToSelector:@selector(refresh)]) {
                [(id<LTWRadiosPreferences>)_radiosPrefs refresh];
            }
            return [(id<LTWRadiosPreferences>)_radiosPrefs airplaneMode];
        } @catch (__unused NSException *ex) {
        }
    }
    NSDictionary *dict = [NSDictionary dictionaryWithContentsOfFile:LTWSystemRadiosPlistPath];
    if ([dict isKindOfClass:NSDictionary.class]) {
        id val = dict[@"AirplaneMode"];
        if ([val respondsToSelector:@selector(boolValue)]) {
            return [val boolValue];
        }
    }
    return NO;
}

- (BOOL)readActiveVoiceCall {
    if (!_callObserver || ![_callObserver respondsToSelector:@selector(calls)]) {
        return NO;
    }
    @try {
        NSArray *calls = [(id<LTWCXCallObserver>)_callObserver calls];
        if (![calls isKindOfClass:NSArray.class]) {
            return NO;
        }
        for (id call in calls) {
            if ([call respondsToSelector:@selector(hasEnded)] && ![(id<LTWCXCall>)call hasEnded]) {
                return YES;
            }
        }
    } @catch (__unused NSException *ex) {
        return NO;
    }
    return NO;
}

- (id)primarySubscriptionContextWithSIMReady:(BOOL *)simReadyOut slot:(NSInteger *)slotOut {
    if (simReadyOut) {
        *simReadyOut = NO;
    }
    if (slotOut) {
        *slotOut = 0;
    }
    if (!_ctClient || !LTWHasObjectErrorABI(_ctClient, @selector(getSubscriptionInfoWithError:), 0)) {
        return nil;
    }
    NSError *err = nil;
    id info = nil;
    @try {
        info = [(id<LTWCTClient>)_ctClient getSubscriptionInfoWithError:&err];
    } @catch (__unused NSException *ex) {
        return nil;
    }
    if (err || !info || ![info respondsToSelector:@selector(subscriptions)]) {
        return nil;
    }
    NSArray *subs = [(id<LTWCTSubscriptionInfo>)info subscriptions];
    if (![subs isKindOfClass:NSArray.class] || subs.count == 0) {
        return nil;
    }

    id chosen = nil;
    if (LTWHasObjectErrorABI(_ctClient, @selector(getCurrentDataSubscriptionContextSync:), 0)) {
        NSError *dataErr = nil;
        id dataCtx = nil;
        @try {
            dataCtx = [(id<LTWCTClient>)_ctClient getCurrentDataSubscriptionContextSync:&dataErr];
        } @catch (__unused NSException *ex) {
            dataCtx = nil;
        }
        if (!dataErr && dataCtx) {
            chosen = dataCtx;
        }
    }
    if (!chosen) {
        chosen = subs.firstObject;
    }

    BOOL present = NO;
    BOOL good = NO;
    NSInteger slot = 0;
    if ([chosen respondsToSelector:@selector(isSimPresent)]) {
        present = [(id<LTWCTContext>)chosen isSimPresent];
    }
    if ([chosen respondsToSelector:@selector(isSimGood)]) {
        good = [(id<LTWCTContext>)chosen isSimGood];
    }
    if ([chosen respondsToSelector:@selector(slotID)]) {
        slot = (NSInteger)[(id<LTWCTContext>)chosen slotID];
    }
    if (simReadyOut) {
        *simReadyOut = (present && good);
    }
    if (slotOut) {
        *slotOut = slot;
    }
    return chosen;
}

- (NSString *)readRawRATForSlot:(NSInteger)slot {
    if (!_networkInfo) {
        return nil;
    }
    @try {
        NSDictionary<NSString *, NSString *> *byService = _networkInfo.serviceCurrentRadioAccessTechnology;
        if ([byService isKindOfClass:NSDictionary.class] && byService.count > 0) {
            if (slot > 0) {
                NSString *key = [NSString stringWithFormat:@"00000001%08ld", (long)slot];
                NSString *val = byService[key];
                if ([val isKindOfClass:NSString.class] && val.length > 0) {
                    return val;
                }
            }
            for (NSString *val in byService.allValues) {
                if ([val isKindOfClass:NSString.class] && val.length > 0) {
                    return val;
                }
            }
        }
    } @catch (__unused NSException *ex) {
    }
    return nil;
}

- (LTWRadioStatus *)readStatus {
    LTWRadioStatus *status = [[LTWRadioStatus alloc] init];
    status.airplaneMode = [self readAirplaneMode];
    status.activeVoiceCall = [self readActiveVoiceCall];
    status.lockMarkerPresent = [self lockMarkerExists];

    BOOL simReady = NO;
    NSInteger slot = 0;
    id ctx = [self primarySubscriptionContextWithSIMReady:&simReady slot:&slot];
    status.simReady = simReady;

    NSString *rawRAT = [self readRawRATForSlot:slot];
    ltw_rat_class_t ratClass = LTW_RAT_NONE;
    NSString *sanitizedRAT = @"NONE";
    LTWClassifyRATString(rawRAT, &ratClass, &sanitizedRAT);
    status.ratClass = ratClass;
    status.sanitizedRATLabel = sanitizedRAT;

    /* If CoreTelephonyClient subscription query wasn't available, fall back conservatively. */
    if (!ctx && !_ctClient && ratClass != LTW_RAT_NONE && !status.airplaneMode) {
        status.simReady = YES;
    }

    BOOL regKnown = NO;
    if (ctx && LTWHasObjectErrorABI(_ctClient, @selector(getRegistrationStatus:error:), 1)) {
        NSError *regErr = nil;
        id regObj = nil;
        @try {
            regObj = [(id<LTWCTClient>)_ctClient getRegistrationStatus:ctx error:&regErr];
        } @catch (__unused NSException *ex) {
            regObj = nil;
        }
        NSString *regText = nil;
        if ([regObj isKindOfClass:NSString.class]) {
            regText = regObj;
        } else if (regObj && [regObj respondsToSelector:@selector(description)]) {
            regText = [regObj description];
        }
        if (!regErr && regText.length > 0) {
            regKnown = YES;
            if ([regText containsString:@"RegisteredHome"]) {
                status.registered = YES;
                status.sanitizedRegistrationLabel = @"home";
            } else if ([regText containsString:@"RegisteredRoaming"]) {
                status.registered = YES;
                status.sanitizedRegistrationLabel = @"roaming";
            } else if ([regText containsString:@"Searching"]) {
                status.registered = NO;
                status.sanitizedRegistrationLabel = @"searching";
            } else if ([regText containsString:@"EmergencyOnly"]) {
                status.registered = NO;
                status.sanitizedRegistrationLabel = @"emergency_only";
            } else if ([regText containsString:@"Denied"]) {
                status.registered = NO;
                status.sanitizedRegistrationLabel = @"denied";
            } else if ([regText containsString:@"NotRegistered"]) {
                status.registered = NO;
                status.sanitizedRegistrationLabel = @"not_registered";
            } else {
                status.registered = NO;
                status.sanitizedRegistrationLabel = @"unknown";
            }
        }
    }
    if (!regKnown && !status.airplaneMode && ratClass != LTW_RAT_NONE) {
        status.registered = YES;
        status.sanitizedRegistrationLabel = @"inferred_from_rat";
    }

    if (ctx && LTWHasObjectErrorABI(_ctClient, @selector(getIMSRegistrationStatus:error:), 1)) {
        NSError *imsErr = nil;
        id imsObj = nil;
        @try {
            imsObj = [(id<LTWCTClient>)_ctClient getIMSRegistrationStatus:ctx error:&imsErr];
        } @catch (__unused NSException *ex) {
            imsObj = nil;
        }
        if (!imsErr && imsObj && [imsObj respondsToSelector:@selector(isRegisteredForVoice)]) {
            status.imsVoiceKnown = YES;
            status.imsVoiceRegistered = [(id<LTWCTIMSStatus>)imsObj isRegisteredForVoice];
        }
    }

    return status;
}

- (BOOL)applyRATSelection:(CFStringRef)selection errorDomain:(int32_t *)domainOut errorCode:(int32_t *)codeOut {
    if (domainOut) {
        *domainOut = 0;
    }
    if (codeOut) {
        *codeOut = 0;
    }
    if (!_ctSetRATFn || selection == NULL) {
        if (domainOut) *domainOut = -1;
        if (codeOut) *codeOut = -1;
        return NO;
    }
    LTWCTServerConnectionRef conn = [self ensureServerConnection];
    if (conn == NULL) {
        if (domainOut) *domainOut = -1;
        if (codeOut) *codeOut = -2;
        return NO;
    }
    /* On arm64/arm64e AAPCS64, CTError { int domain; int error; } (8 bytes) is returned in x0. */
    uintptr_t raw = (uintptr_t)_ctSetRATFn(conn, selection, NULL);
    int32_t domain = (int32_t)(raw & 0xFFFFFFFFULL);
    int32_t code = (int32_t)((raw >> 32) & 0xFFFFFFFFULL);
    if (domainOut) *domainOut = domain;
    if (codeOut) *codeOut = code;
    return (domain == 0 && code == 0);
}

- (BOOL)setRATSelectionLTEWithErrorDomain:(int32_t *)domainOut errorCode:(int32_t *)codeOut {
    return [self applyRATSelection:_ratSelectionLTE errorDomain:domainOut errorCode:codeOut];
}

- (BOOL)setRATSelectionAutomaticWithErrorDomain:(int32_t *)domainOut errorCode:(int32_t *)codeOut {
    return [self applyRATSelection:_ratSelectionAuto errorDomain:domainOut errorCode:codeOut];
}

- (BOOL)lockMarkerExists {
    return [[NSFileManager defaultManager] fileExistsAtPath:LTWLockMarkerPath];
}

- (BOOL)writeLockMarker {
    NSString *dir = [LTWLockMarkerPath stringByDeletingLastPathComponent];
    NSError *err = nil;
    [[NSFileManager defaultManager] createDirectoryAtPath:dir
                              withIntermediateDirectories:YES
                                               attributes:@{ NSFilePosixPermissions: @(0755) }
                                                    error:&err];
    NSString *payload = [NSString stringWithFormat:@"%@\n", LTWFormatTimestampUTC()];
    return [payload writeToFile:LTWLockMarkerPath
                     atomically:YES
                       encoding:NSUTF8StringEncoding
                          error:nil];
}

- (BOOL)removeLockMarker {
    int rc = unlink(LTWLockMarkerPath.fileSystemRepresentation);
    return (rc == 0 || errno == ENOENT);
}

static uint32_t LTWReadUInt32(NSDictionary *dict, NSString *key, uint32_t fallback) {
    id val = dict[key];
    if ([val isKindOfClass:NSNumber.class] &&
        CFGetTypeID((__bridge CFTypeRef)val) != CFBooleanGetTypeID()) {
        long long num = [val longLongValue];
        if (num >= 0 && num <= (long long)UINT32_MAX) {
            return (uint32_t)num;
        }
    }
    return fallback;
}

- (ltw_config_t)loadConfig {
    ltw_config_t cfg = ltw_config_defaults();
    NSDictionary *dict = [NSDictionary dictionaryWithContentsOfFile:LTWPrefsFilePath];
    if ([dict isKindOfClass:NSDictionary.class]) {
        id enabledVal = dict[@"enabled"];
        if ([enabledVal respondsToSelector:@selector(boolValue)]) {
            cfg.enabled = [enabledVal boolValue];
        }
        id modeVal = dict[@"mode"];
        if ([modeVal isKindOfClass:NSString.class]) {
            NSString *upper = [(NSString *)modeVal uppercaseString];
            if ([upper isEqualToString:@"RELEASE"]) {
                cfg.mode = LTW_MODE_RELEASE;
            } else if ([upper isEqualToString:@"HOLD"]) {
                cfg.mode = LTW_MODE_HOLD;
            }
        }
        cfg.grace_sec = LTWReadUInt32(dict, @"grace_sec", cfg.grace_sec);
        cfg.stuck_3g_sec = LTWReadUInt32(dict, @"stuck_3g_sec", cfg.stuck_3g_sec);
        cfg.lte_acquire_timeout_sec = LTWReadUInt32(dict, @"lte_acquire_timeout_sec", cfg.lte_acquire_timeout_sec);
        cfg.hold_no_service_rollback_sec = LTWReadUInt32(dict, @"hold_no_service_rollback_sec", cfg.hold_no_service_rollback_sec);
        cfg.release_stable_sec = LTWReadUInt32(dict, @"release_stable_sec", cfg.release_stable_sec);
        cfg.backoff_initial_sec = LTWReadUInt32(dict, @"backoff_initial_sec", cfg.backoff_initial_sec);
        cfg.backoff_max_sec = LTWReadUInt32(dict, @"backoff_max_sec", cfg.backoff_max_sec);
        cfg.blip_debounce_sec = LTWReadUInt32(dict, @"blip_debounce_sec", cfg.blip_debounce_sec);
    }
    ltw_config_sanitize(&cfg);
    return cfg;
}

- (NSDictionary<NSString *, id> *)probeReadOnly {
    BOOL hasSubInfo = _ctClient ? LTWHasObjectErrorABI(_ctClient, @selector(getSubscriptionInfoWithError:), 0) : NO;
    BOOL hasDataCtx = _ctClient ? LTWHasObjectErrorABI(_ctClient, @selector(getCurrentDataSubscriptionContextSync:), 0) : NO;
    BOOL hasRegStatus = _ctClient ? LTWHasObjectErrorABI(_ctClient, @selector(getRegistrationStatus:error:), 1) : NO;
    BOOL hasIMSStatus = _ctClient ? LTWHasObjectErrorABI(_ctClient, @selector(getIMSRegistrationStatus:error:), 1) : NO;

    LTWRadioStatus *status = [self readStatus];

    BOOL radiosPlistReadable = [[NSFileManager defaultManager] isReadableFileAtPath:LTWSystemRadiosPlistPath];
    BOOL serverConnOK = ([self ensureServerConnection] != NULL);

    return @{
        @"version": LTWVersionString,
        @"frameworks": @{
            @"CoreTelephony": @(_ctHandle != NULL),
            @"AppSupport": @(_appSupportHandle != NULL),
            @"CallKit": @(_callKitHandle != NULL)
        },
        @"symbols": @{
            @"_CTServerConnectionCreate": @(_ctCreateFn != NULL),
            @"_CTServerConnectionSetRATSelection": @(_ctSetRATFn != NULL),
            @"_CTServerConnectionGetRATSelection": @(_ctGetRATFn != NULL),
            @"kCTRegistrationRATSelection6_LTE": @(_ratSelectionLTE != NULL),
            @"kCTRegistrationRATSelection7_Auto": @(_ratSelectionAuto != NULL),
            @"RadiosPreferencesAirplaneModeDidChangeNotification": @(_radiosNotifName.length > 0)
        },
        @"objects": @{
            @"CTServerConnection_instance": @(serverConnOK),
            @"CTTelephonyNetworkInfo": @(_networkInfo != nil),
            @"CoreTelephonyClient": @(_ctClient != nil),
            @"RadiosPreferences": @(_radiosPrefs != nil),
            @"RadiosPreferences_airplaneMode_sel": @(_radiosPrefs && [_radiosPrefs respondsToSelector:@selector(airplaneMode)]),
            @"RadiosPreferences_refresh_sel": @(_radiosPrefs && [_radiosPrefs respondsToSelector:@selector(refresh)]),
            @"CXCallObserver": @(_callObserver != nil),
            @"CXCallObserver_calls_sel": @(_callObserver && [_callObserver respondsToSelector:@selector(calls)]),
            @"radios_plist_readable": @(radiosPlistReadable)
        },
        @"ct_client_abi": @{
            @"getSubscriptionInfoWithError": @(hasSubInfo),
            @"getCurrentDataSubscriptionContextSync": @(hasDataCtx),
            @"getRegistrationStatus": @(hasRegStatus),
            @"getIMSRegistrationStatus": @(hasIMSStatus)
        },
        @"live_snapshot_readonly": @{
            @"airplane_mode": @(status.airplaneMode),
            @"active_voice_call": @(status.activeVoiceCall),
            @"sim_ready": @(status.simReady),
            @"registered": @(status.registered),
            @"rat_class": @(ltw_rat_name(status.ratClass)),
            @"raw_rat_label_sanitized": status.sanitizedRATLabel ?: @"NONE",
            @"registration_label": status.sanitizedRegistrationLabel ?: @"unknown",
            @"ims_voice_known": @(status.imsVoiceKnown),
            @"ims_voice_registered": @(status.imsVoiceRegistered),
            @"lock_marker_present": @(status.lockMarkerPresent)
        },
        @"writes_performed": @(0)
    };
}

@end

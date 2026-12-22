#import <Foundation/Foundation.h>
#import <mach/mach_time.h>
#import <signal.h>
#import <unistd.h>

#import "CTRadioBridge.h"
#include "lte_watchdog_fsm.h"

static uint64_t LTWMonotonicSeconds(void) {
    static mach_timebase_info_data_t tb;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        mach_timebase_info(&tb);
    });
    if (tb.denom == 0) {
        return 0;
    }
    uint64_t ticks = mach_continuous_time();
    return (ticks / tb.denom) * tb.numer / 1000000000ULL;
}

static int LTWPrintJSON(NSDictionary<NSString *, id> *dict) {
    NSError *err = nil;
    NSData *data = [NSJSONSerialization dataWithJSONObject:dict
                                                   options:(NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys)
                                                     error:&err];
    if (!data || err) {
        fprintf(stderr, "{\"error\":\"json_encode_failed\"}\n");
        return 1;
    }
    fwrite(data.bytes, 1, data.length, stdout);
    fputc('\n', stdout);
    return 0;
}

static NSDictionary<NSString *, id> *LTWConfigDict(const ltw_config_t *cfg) {
    return @{
        @"enabled": @(cfg->enabled),
        @"mode": @(ltw_mode_name(cfg->mode)),
        @"grace_sec": @(cfg->grace_sec),
        @"stuck_3g_sec": @(cfg->stuck_3g_sec),
        @"lte_acquire_timeout_sec": @(cfg->lte_acquire_timeout_sec),
        @"hold_no_service_rollback_sec": @(cfg->hold_no_service_rollback_sec),
        @"release_stable_sec": @(cfg->release_stable_sec),
        @"backoff_initial_sec": @(cfg->backoff_initial_sec),
        @"backoff_max_sec": @(cfg->backoff_max_sec),
        @"blip_debounce_sec": @(cfg->blip_debounce_sec)
    };
}

static void LTWPrintUsage(const char *argv0) {
    fprintf(stderr,
            "Usage: %s <command>\n"
            "  --daemon           Run LaunchDaemon loop\n"
            "  status             Print current radio status as JSON (read-only)\n"
            "  probe              Verify frameworks/symbols/selectors as JSON (read-only)\n"
            "  kick               One-shot LTE nudge with automatic rollback timeout\n"
            "  lock-lte           Manually select LTE Only and write lock marker\n"
            "  auto [--quiet]     Manually restore Automatic and clear lock marker\n"
            "  version|--version  Print version (%s)\n",
            argv0, LTWVersionString.UTF8String);
}

static int LTWCmdStatus(CTRadioBridge *bridge) {
    LTWRadioStatus *st = [bridge readStatus];
    ltw_config_t cfg = [bridge loadConfig];
    NSDictionary *payload = @{
        @"version": LTWVersionString,
        @"airplane_mode": @(st.airplaneMode),
        @"rat_class": @(ltw_rat_name(st.ratClass)),
        @"raw_rat_label_sanitized": st.sanitizedRATLabel ?: @"NONE",
        @"registered": @(st.registered),
        @"registration_label": st.sanitizedRegistrationLabel ?: @"unknown",
        @"sim_ready": @(st.simReady),
        @"active_call": @(st.activeVoiceCall),
        @"ims_voice_known": @(st.imsVoiceKnown),
        @"ims_voice_registered": @(st.imsVoiceRegistered),
        @"lock_marker_present": @(st.lockMarkerPresent),
        @"config": LTWConfigDict(&cfg)
    };
    return LTWPrintJSON(payload);
}

static int LTWCmdAuto(CTRadioBridge *bridge, BOOL quiet) {
    int32_t domain = 0;
    int32_t code = 0;
    BOOL ok = [bridge setRATSelectionAutomaticWithErrorDomain:&domain errorCode:&code];
    BOOL markerRemoved = ok ? [bridge removeLockMarker] : NO;
    LTWAppendLog([NSString stringWithFormat:@"cli auto ok=%d domain=%d code=%d marker_removed=%d",
                  ok ? 1 : 0, domain, code, markerRemoved ? 1 : 0]);
    if (!quiet) {
        LTWPrintJSON(@{
            @"action": @"SET_AUTO",
            @"ok": @(ok),
            @"error_domain": @(domain),
            @"error_code": @(code),
            @"lock_marker_removed": @(markerRemoved)
        });
    }
    return ok ? 0 : 1;
}

static int LTWCmdLockLTE(CTRadioBridge *bridge) {
    int32_t domain = 0;
    int32_t code = 0;
    BOOL ok = [bridge setRATSelectionLTEWithErrorDomain:&domain errorCode:&code];
    BOOL markerWritten = ok ? [bridge writeLockMarker] : NO;
    LTWAppendLog([NSString stringWithFormat:@"cli lock-lte ok=%d domain=%d code=%d marker_written=%d",
                  ok ? 1 : 0, domain, code, markerWritten ? 1 : 0]);
    LTWPrintJSON(@{
        @"action": @"SET_LTE",
        @"ok": @(ok),
        @"error_domain": @(domain),
        @"error_code": @(code),
        @"lock_marker_written": @(markerWritten)
    });
    return ok ? 0 : 1;
}

static int LTWCmdKick(CTRadioBridge *bridge) {
    ltw_config_t cfg = [bridge loadConfig];
    LTWRadioStatus *before = [bridge readStatus];
    if (before.airplaneMode) {
        return LTWPrintJSON(@{ @"ok": @NO, @"reason": @"airplane_mode" });
    }
    if (before.activeVoiceCall) {
        return LTWPrintJSON(@{ @"ok": @NO, @"reason": @"active_voice_call" });
    }
    if (!before.simReady) {
        return LTWPrintJSON(@{ @"ok": @NO, @"reason": @"sim_not_ready" });
    }
    if (before.registered && ltw_is_lte_or_nr(before.ratClass)) {
        return LTWPrintJSON(@{
            @"ok": @YES,
            @"reason": @"already_lte",
            @"rat_class": @(ltw_rat_name(before.ratClass))
        });
    }

    int32_t dom = 0;
    int32_t code = 0;
    if (![bridge setRATSelectionLTEWithErrorDomain:&dom errorCode:&code]) {
        LTWAppendLog([NSString stringWithFormat:@"cli kick set_lte_failed domain=%d code=%d", dom, code]);
        return LTWPrintJSON(@{
            @"ok": @NO,
            @"reason": @"set_lte_failed",
            @"error_domain": @(dom),
            @"error_code": @(code)
        });
    }
    [bridge writeLockMarker];
    LTWAppendLog([NSString stringWithFormat:@"cli kick set_lte timeout=%us", cfg.lte_acquire_timeout_sec]);

    uint64_t start = LTWMonotonicSeconds();
    BOOL acquired = NO;
    LTWRadioStatus *latest = before;
    while ((LTWMonotonicSeconds() - start) < (uint64_t)cfg.lte_acquire_timeout_sec) {
        sleep(1);
        latest = [bridge readStatus];
        if (latest.airplaneMode || latest.activeVoiceCall) {
            break;
        }
        if (latest.registered && ltw_is_lte_or_nr(latest.ratClass)) {
            acquired = YES;
            break;
        }
    }

    int32_t autoDom = 0;
    int32_t autoCode = 0;
    BOOL restored = [bridge setRATSelectionAutomaticWithErrorDomain:&autoDom errorCode:&autoCode];
    if (restored) {
        [bridge removeLockMarker];
    }
    LTWAppendLog([NSString stringWithFormat:@"cli kick done acquired=%d rat=%s restored_auto=%d auto_domain=%d auto_code=%d",
                  acquired ? 1 : 0, ltw_rat_name(latest.ratClass), restored ? 1 : 0, autoDom, autoCode]);
    return LTWPrintJSON(@{
        @"ok": @(acquired),
        @"reason": acquired ? @"lte_acquired_and_released" : @"timeout_rolled_back",
        @"rat_class": @(ltw_rat_name(latest.ratClass)),
        @"restored_auto": @(restored),
        @"auto_error_domain": @(autoDom),
        @"auto_error_code": @(autoCode)
    }) == 0 && acquired ? 0 : 1;
}

@interface LTWDaemon : NSObject {
    CTRadioBridge *_bridge;
    ltw_fsm_t _fsm;
    dispatch_source_t _timer;
    dispatch_source_t _termSource;
    dispatch_source_t _intSource;
    BOOL _airplaneTimerInterval;
    uint64_t _lastConfigReloadSec;
}
- (instancetype)initWithBridge:(CTRadioBridge *)bridge;
- (void)start;
@end

@implementation LTWDaemon

- (instancetype)initWithBridge:(CTRadioBridge *)bridge {
    self = [super init];
    if (self) {
        _bridge = bridge;
        ltw_config_t cfg = [_bridge loadConfig];
        BOOL priorMarker = [_bridge lockMarkerExists];
        ltw_fsm_init(&_fsm, &cfg, priorMarker);
    }
    return self;
}

- (void)scheduleTimerForAirplane:(BOOL)inAirplane {
    uint64_t intervalSec = inAirplane ? 30ULL : 5ULL;
    if (_timer && _airplaneTimerInterval == inAirplane) {
        return;
    }
    if (_timer) {
        dispatch_source_cancel(_timer);
        _timer = nil;
    }
    _airplaneTimerInterval = inAirplane;
    _timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    dispatch_source_set_timer(_timer,
                              dispatch_time(DISPATCH_TIME_NOW, (int64_t)(intervalSec * NSEC_PER_SEC)),
                              intervalSec * NSEC_PER_SEC,
                              1ULL * NSEC_PER_SEC);
    __weak typeof(self) weakSelf = self;
    dispatch_source_set_event_handler(_timer, ^{
        [weakSelf tickWithReason:@"timer"];
    });
    dispatch_resume(_timer);
}

- (void)tickWithReason:(NSString *)reason {
    uint64_t nowSec = LTWMonotonicSeconds();
    if (_lastConfigReloadSec == 0 || (nowSec - _lastConfigReloadSec) >= 30ULL) {
        ltw_config_t cfg = [_bridge loadConfig];
        ltw_fsm_update_config(&_fsm, &cfg);
        _lastConfigReloadSec = nowSec;
    }

    LTWRadioStatus *st = [_bridge readStatus];
    ltw_snapshot_t snap = [st snapshot];
    ltw_result_t res = ltw_fsm_step(&_fsm, nowSec, &snap);

    if (res.prev_state != res.state || res.action != LTW_ACTION_NONE) {
        LTWAppendLog([NSString stringWithFormat:@"evt=%@ %s->%s action=%s reason=%s rat=%s reg=%d ap=%d call=%d sim=%d",
                      reason,
                      ltw_state_name(res.prev_state),
                      ltw_state_name(res.state),
                      ltw_action_name(res.action),
                      res.reason ? res.reason : "none",
                      ltw_rat_name(snap.rat_class),
                      snap.registered ? 1 : 0,
                      snap.airplane_mode ? 1 : 0,
                      snap.active_voice_call ? 1 : 0,
                      snap.sim_ready ? 1 : 0]);
    }

    if (res.action == LTW_ACTION_SET_LTE) {
        int32_t dom = 0;
        int32_t code = 0;
        BOOL ok = [_bridge setRATSelectionLTEWithErrorDomain:&dom errorCode:&code];
        if (ok) {
            [_bridge writeLockMarker];
        }
        ltw_fsm_apply_action_result(&_fsm, nowSec, LTW_ACTION_SET_LTE, ok);
        LTWAppendLog([NSString stringWithFormat:@"cmd=SET_LTE ok=%d domain=%d code=%d", ok ? 1 : 0, dom, code]);
    } else if (res.action == LTW_ACTION_SET_AUTO) {
        int32_t dom = 0;
        int32_t code = 0;
        BOOL ok = [_bridge setRATSelectionAutomaticWithErrorDomain:&dom errorCode:&code];
        if (ok) {
            [_bridge removeLockMarker];
        }
        ltw_fsm_apply_action_result(&_fsm, nowSec, LTW_ACTION_SET_AUTO, ok);
        LTWAppendLog([NSString stringWithFormat:@"cmd=SET_AUTO ok=%d domain=%d code=%d", ok ? 1 : 0, dom, code]);
    }

    [self scheduleTimerForAirplane:snap.airplane_mode];
}

- (void)handleShutdownWithSignal:(const char *)sigName {
    if (_timer) {
        dispatch_source_cancel(_timer);
        _timer = nil;
    }
    [_bridge stopObserving];
    int32_t dom = 0;
    int32_t code = 0;
    BOOL ok = [_bridge setRATSelectionAutomaticWithErrorDomain:&dom errorCode:&code];
    if (ok) {
        [_bridge removeLockMarker];
    }
    LTWAppendLog([NSString stringWithFormat:@"shutdown sig=%s restore_auto_ok=%d domain=%d code=%d",
                  sigName, ok ? 1 : 0, dom, code]);
    exit(0);
}

- (void)installSignalHandlers {
    signal(SIGTERM, SIG_IGN);
    signal(SIGINT, SIG_IGN);

    __weak typeof(self) weakSelf = self;
    _termSource = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_main_queue());
    dispatch_source_set_event_handler(_termSource, ^{
        [weakSelf handleShutdownWithSignal:"SIGTERM"];
    });
    dispatch_resume(_termSource);

    _intSource = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGINT, 0, dispatch_get_main_queue());
    dispatch_source_set_event_handler(_intSource, ^{
        [weakSelf handleShutdownWithSignal:"SIGINT"];
    });
    dispatch_resume(_intSource);
}

- (void)start {
    LTWAppendLog([NSString stringWithFormat:@"daemon start version=%@ prior_marker=%d mode=%s",
                  LTWVersionString, [_bridge lockMarkerExists] ? 1 : 0, ltw_mode_name(_fsm.cfg.mode)]);
    [self installSignalHandlers];
    __weak typeof(self) weakSelf = self;
    _bridge.onEvent = ^(NSString *eventName) {
        [weakSelf tickWithReason:eventName];
    };
    [_bridge startObserving];
    [self tickWithReason:@"startup"];
    [self scheduleTimerForAirplane:(_fsm.state == LTW_STATE_AIRPLANE)];
}

@end

int main(int argc, char *argv[]) {
    @autoreleasepool {
        if (argc < 2) {
            LTWPrintUsage(argv[0]);
            return 64;
        }
        NSString *cmd = [NSString stringWithUTF8String:argv[1]];
        if ([cmd isEqualToString:@"version"] || [cmd isEqualToString:@"--version"] || [cmd isEqualToString:@"-v"]) {
            printf("%s\n", LTWVersionString.UTF8String);
            return 0;
        }

        CTRadioBridge *bridge = [[CTRadioBridge alloc] init];

        if ([cmd isEqualToString:@"status"]) {
            return LTWCmdStatus(bridge);
        }
        if ([cmd isEqualToString:@"probe"]) {
            return LTWPrintJSON([bridge probeReadOnly]);
        }
        if ([cmd isEqualToString:@"auto"]) {
            BOOL quiet = (argc >= 3 && strcmp(argv[2], "--quiet") == 0);
            return LTWCmdAuto(bridge, quiet);
        }
        if ([cmd isEqualToString:@"lock-lte"]) {
            return LTWCmdLockLTE(bridge);
        }
        if ([cmd isEqualToString:@"kick"]) {
            return LTWCmdKick(bridge);
        }
        if ([cmd isEqualToString:@"--daemon"]) {
            static LTWDaemon *gDaemon = nil;
            gDaemon = [[LTWDaemon alloc] initWithBridge:bridge];
            [gDaemon start];
            dispatch_main();
        }

        LTWPrintUsage(argv[0]);
        return 64;
    }
}

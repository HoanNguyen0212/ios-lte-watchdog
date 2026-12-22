#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lte_watchdog_fsm.h"

static int g_tests_run = 0;
static int g_tests_failed = 0;

#define ASSERT_TRUE(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
        g_tests_failed++; \
        return; \
    } \
} while (0)

#define ASSERT_EQ_INT(a, b, msg) do { \
    long long _a = (long long)(a); \
    long long _b = (long long)(b); \
    if (_a != _b) { \
        fprintf(stderr, "FAIL [%s:%d]: %s (got %lld, expected %lld)\n", __FILE__, __LINE__, (msg), _a, _b); \
        g_tests_failed++; \
        return; \
    } \
} while (0)

#define RUN_TEST(fn) do { \
    int _before = g_tests_failed; \
    g_tests_run++; \
    fn(); \
    if (g_tests_failed == _before) { \
        printf("  PASS: %s\n", #fn); \
    } \
} while (0)

static ltw_snapshot_t make_snap(bool airplane, bool call, bool sim, bool reg, ltw_rat_class_t rat) {
    ltw_snapshot_t s;
    s.airplane_mode = airplane;
    s.active_voice_call = call;
    s.sim_ready = sim;
    s.registered = reg;
    s.rat_class = rat;
    return s;
}

static void test_defaults_and_sanitize(void) {
    ltw_config_t cfg = ltw_config_defaults();
    ASSERT_TRUE(cfg.enabled, "enabled default true");
    ASSERT_EQ_INT(cfg.mode, LTW_MODE_HOLD, "mode default HOLD");
    ASSERT_EQ_INT(cfg.grace_sec, 15, "grace_sec default 15");
    ASSERT_EQ_INT(cfg.stuck_3g_sec, 20, "stuck_3g_sec default 20");
    ASSERT_EQ_INT(cfg.lte_acquire_timeout_sec, 25, "lte_acquire_timeout_sec default 25");
    ASSERT_EQ_INT(cfg.hold_no_service_rollback_sec, 25, "hold_no_service_rollback_sec default 25");
    ASSERT_EQ_INT(cfg.release_stable_sec, 15, "release_stable_sec default 15");
    ASSERT_EQ_INT(cfg.backoff_initial_sec, 60, "backoff_initial_sec default 60");
    ASSERT_EQ_INT(cfg.backoff_max_sec, 300, "backoff_max_sec default 300");
    ASSERT_EQ_INT(cfg.blip_debounce_sec, 3, "blip_debounce_sec default 3");

    cfg.mode = (ltw_mode_t)99;
    cfg.stuck_3g_sec = 0;
    cfg.lte_acquire_timeout_sec = 1;
    cfg.hold_no_service_rollback_sec = 10;
    cfg.blip_debounce_sec = 20;
    cfg.backoff_initial_sec = 100;
    cfg.backoff_max_sec = 50;
    ltw_config_sanitize(&cfg);
    ASSERT_EQ_INT(cfg.mode, LTW_MODE_HOLD, "invalid mode sanitized to HOLD");
    ASSERT_EQ_INT(cfg.stuck_3g_sec, 1, "stuck_3g_sec min 1");
    ASSERT_EQ_INT(cfg.lte_acquire_timeout_sec, 5, "lte_acquire_timeout_sec min 5");
    ASSERT_EQ_INT(cfg.blip_debounce_sec, 9, "blip_debounce < rollback");
    ASSERT_EQ_INT(cfg.backoff_max_sec, 100, "backoff_max >= backoff_initial");
}

static void test_garage_3g_to_lte_hold_healthy(void) {
    ltw_config_t cfg = ltw_config_defaults();
    ltw_fsm_t fsm;
    ltw_result_t r;
    ltw_snapshot_t s3g = make_snap(false, false, true, true, LTW_RAT_3G);
    ltw_snapshot_t slte = make_snap(false, false, true, true, LTW_RAT_LTE);

    ltw_fsm_init(&fsm, &cfg, false);

    /* t=0: enter GRACE */
    r = ltw_fsm_step(&fsm, 0, &s3g);
    ASSERT_EQ_INT(r.state, LTW_STATE_GRACE, "starts in GRACE");
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "no action on start");

    /* t=14: still GRACE */
    r = ltw_fsm_step(&fsm, 14, &s3g);
    ASSERT_EQ_INT(r.state, LTW_STATE_GRACE, "still GRACE at 14s");
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "no action in GRACE");

    /* t=15: grace expires -> MONITOR_AUTO */
    r = ltw_fsm_step(&fsm, 15, &s3g);
    ASSERT_EQ_INT(r.state, LTW_STATE_MONITOR_AUTO, "enters MONITOR_AUTO at 15s");
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "no immediate kick");

    /* t=20: starts 3G timer */
    r = ltw_fsm_step(&fsm, 20, &s3g);
    ASSERT_EQ_INT(r.state, LTW_STATE_MONITOR_AUTO, "stays MONITOR_AUTO at t=20");
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "timer started, no action");

    /* t=39: 19s stuck on 3G -> still waiting */
    r = ltw_fsm_step(&fsm, 39, &s3g);
    ASSERT_EQ_INT(r.state, LTW_STATE_MONITOR_AUTO, "still MONITOR_AUTO at 19s 3G");
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "no action at 19s 3G");

    /* t=40: 20s stuck on 3G -> FORCE LTE */
    r = ltw_fsm_step(&fsm, 40, &s3g);
    ASSERT_EQ_INT(r.state, LTW_STATE_FORCING_LTE, "enters FORCING_LTE at 20s 3G");
    ASSERT_EQ_INT(r.action, LTW_ACTION_SET_LTE, "emits SET_LTE");
    ASSERT_TRUE(fsm.lock_active, "lock_active set");

    /* t=42: still waiting for LTE -> zero duplicate writes */
    r = ltw_fsm_step(&fsm, 42, &s3g);
    ASSERT_EQ_INT(r.state, LTW_STATE_FORCING_LTE, "stays FORCING_LTE");
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "no duplicate SET_LTE");

    /* t=45: LTE acquired -> HOLDING_LTE */
    r = ltw_fsm_step(&fsm, 45, &slte);
    ASSERT_EQ_INT(r.state, LTW_STATE_HOLDING_LTE, "enters HOLDING_LTE");
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "no action on healthy LTE");
    ASSERT_EQ_INT(fsm.backoff_sec, 0, "backoff reset on LTE");

    /* t=600: stays in HOLDING_LTE quietly */
    r = ltw_fsm_step(&fsm, 600, &slte);
    ASSERT_EQ_INT(r.state, LTW_STATE_HOLDING_LTE, "stays HOLDING_LTE");
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "no spam in HOLDING_LTE");
}

static void test_hold_2g_also_kicks_and_nr_is_healthy(void) {
    ltw_config_t cfg = ltw_config_defaults();
    ltw_fsm_t fsm;
    ltw_result_t r;
    ltw_snapshot_t s2g = make_snap(false, false, true, true, LTW_RAT_2G);
    ltw_snapshot_t snr = make_snap(false, false, true, true, LTW_RAT_NR);

    ltw_fsm_init(&fsm, &cfg, false);
    ltw_fsm_step(&fsm, 0, &s2g);
    ltw_fsm_step(&fsm, 15, &s2g);
    ltw_fsm_step(&fsm, 16, &s2g);
    r = ltw_fsm_step(&fsm, 36, &s2g);
    ASSERT_EQ_INT(r.action, LTW_ACTION_SET_LTE, "2G stuck kicks to LTE");
    ASSERT_EQ_INT(r.state, LTW_STATE_FORCING_LTE, "state is FORCING_LTE");

    r = ltw_fsm_step(&fsm, 40, &snr);
    ASSERT_EQ_INT(r.state, LTW_STATE_HOLDING_LTE, "NR counts as acquired");
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "no extra write on NR");
}

static void test_hold_no_service_rollback_after_25s(void) {
    ltw_config_t cfg = ltw_config_defaults();
    ltw_fsm_t fsm;
    ltw_result_t r;
    ltw_snapshot_t s3g = make_snap(false, false, true, true, LTW_RAT_3G);
    ltw_snapshot_t slte = make_snap(false, false, true, true, LTW_RAT_LTE);
    ltw_snapshot_t snone = make_snap(false, false, true, false, LTW_RAT_NONE);

    ltw_fsm_init(&fsm, &cfg, false);
    ltw_fsm_step(&fsm, 0, &s3g);
    ltw_fsm_step(&fsm, 15, &s3g);
    ltw_fsm_step(&fsm, 16, &s3g);
    ltw_fsm_step(&fsm, 36, &s3g); /* SET_LTE */
    ltw_fsm_step(&fsm, 40, &slte); /* HOLDING_LTE */

    /* Enter tunnel / basement: no service starts at t=100 */
    r = ltw_fsm_step(&fsm, 100, &snone);
    ASSERT_EQ_INT(r.state, LTW_STATE_HOLDING_LTE, "debounce start");
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "no rollback at 0s");

    /* t=124: 24s no service -> still waiting */
    r = ltw_fsm_step(&fsm, 124, &snone);
    ASSERT_EQ_INT(r.state, LTW_STATE_HOLDING_LTE, "still holding at 24s no service");
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "no rollback at 24s");

    /* t=125: 25s no service -> rollback to Automatic + backoff 60s */
    r = ltw_fsm_step(&fsm, 125, &snone);
    ASSERT_EQ_INT(r.state, LTW_STATE_COOLDOWN, "enters COOLDOWN");
    ASSERT_EQ_INT(r.action, LTW_ACTION_SET_AUTO, "emits SET_AUTO rollback");
    ASSERT_TRUE(!fsm.lock_active, "lock_active cleared");
    ASSERT_EQ_INT(fsm.backoff_sec, 60, "initial backoff is 60s");
}

static void test_handover_blip_immunity(void) {
    ltw_config_t cfg = ltw_config_defaults();
    ltw_fsm_t fsm;
    ltw_result_t r;
    ltw_snapshot_t s3g = make_snap(false, false, true, true, LTW_RAT_3G);
    ltw_snapshot_t slte = make_snap(false, false, true, true, LTW_RAT_LTE);
    ltw_snapshot_t snone = make_snap(false, false, true, false, LTW_RAT_NONE);

    /* Part A: 2s handover blip during MONITOR_AUTO does not reset stuck 3G timer */
    ltw_fsm_init(&fsm, &cfg, false);
    ltw_fsm_step(&fsm, 0, &s3g);
    ltw_fsm_step(&fsm, 15, &s3g);
    ltw_fsm_step(&fsm, 20, &s3g); /* stuck_since = 20 */
    r = ltw_fsm_step(&fsm, 30, &snone); /* blip start = 30 */
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "blip ignored");
    r = ltw_fsm_step(&fsm, 32, &snone); /* 2s <= 3s debounce */
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "2s blip still ignored");
    r = ltw_fsm_step(&fsm, 33, &s3g); /* 3G returns */
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "back to 3G before 20s");
    r = ltw_fsm_step(&fsm, 40, &s3g); /* 40 - 20 == 20s -> triggers! */
    ASSERT_EQ_INT(r.action, LTW_ACTION_SET_LTE, "stuck timer survived 2s blip");

    /* Part B: 2s handover blip during HOLDING_LTE does not trigger rollback */
    ltw_fsm_step(&fsm, 42, &slte);
    ASSERT_EQ_INT(fsm.state, LTW_STATE_HOLDING_LTE, "in HOLDING_LTE");
    r = ltw_fsm_step(&fsm, 50, &snone);
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "holding blip start");
    r = ltw_fsm_step(&fsm, 52, &snone);
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "2s holding blip ignored");
    r = ltw_fsm_step(&fsm, 53, &slte);
    ASSERT_EQ_INT(r.state, LTW_STATE_HOLDING_LTE, "stays HOLDING_LTE");
    ASSERT_TRUE(!fsm.has_blip_since, "blip timer cleared on LTE return");

    /* Part C: long no-service (>3s) in MONITOR_AUTO resets stuck timer */
    ltw_fsm_init(&fsm, &cfg, false);
    ltw_fsm_step(&fsm, 0, &s3g);
    ltw_fsm_step(&fsm, 15, &s3g);
    ltw_fsm_step(&fsm, 20, &s3g); /* stuck_since = 20 */
    ltw_fsm_step(&fsm, 30, &snone);
    ltw_fsm_step(&fsm, 35, &snone); /* 5s > 3s -> resets stuck timer */
    r = ltw_fsm_step(&fsm, 40, &s3g);
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "stuck timer was reset by 5s outage");
    r = ltw_fsm_step(&fsm, 60, &s3g);
    ASSERT_EQ_INT(r.action, LTW_ACTION_SET_LTE, "triggers 20s after outage ended");
}

static void test_exponential_backoff_and_resets(void) {
    ltw_config_t cfg = ltw_config_defaults();
    ltw_fsm_t fsm;
    ltw_result_t r;
    ltw_snapshot_t s3g = make_snap(false, false, true, true, LTW_RAT_3G);
    ltw_snapshot_t slte = make_snap(false, false, true, true, LTW_RAT_LTE);
    ltw_snapshot_t sap = make_snap(true, false, true, false, LTW_RAT_NONE);
    uint64_t t = 0;
    uint32_t expected[] = { 60, 120, 240, 300, 300 };
    size_t i;

    ltw_fsm_init(&fsm, &cfg, false);
    ltw_fsm_step(&fsm, t, &s3g); t += 15;
    ltw_fsm_step(&fsm, t, &s3g);

    for (i = 0; i < sizeof(expected) / sizeof(expected[0]); i++) {
        t += 1;
        ltw_fsm_step(&fsm, t, &s3g); /* start stuck timer */
        t += 20;
        r = ltw_fsm_step(&fsm, t, &s3g); /* SET_LTE */
        ASSERT_EQ_INT(r.action, LTW_ACTION_SET_LTE, "force LTE attempt");
        t += 24;
        r = ltw_fsm_step(&fsm, t, &s3g); /* still forcing */
        ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "waiting before timeout");
        t += 1;
        r = ltw_fsm_step(&fsm, t, &s3g); /* timeout at 25s */
        ASSERT_EQ_INT(r.action, LTW_ACTION_SET_AUTO, "rollback on timeout");
        ASSERT_EQ_INT(r.state, LTW_STATE_COOLDOWN, "enters COOLDOWN");
        ASSERT_EQ_INT(fsm.backoff_sec, expected[i], "exponential backoff matches sequence");

        /* Still in cooldown 1s before expiry */
        r = ltw_fsm_step(&fsm, t + expected[i] - 1, &s3g);
        ASSERT_EQ_INT(r.state, LTW_STATE_COOLDOWN, "stays in cooldown");
        ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "no action during cooldown");

        t += expected[i];
        r = ltw_fsm_step(&fsm, t, &s3g);
        ASSERT_EQ_INT(r.state, LTW_STATE_MONITOR_AUTO, "cooldown expires");
    }

    /* Reset backoff on healthy LTE */
    r = ltw_fsm_step(&fsm, t + 1, &slte);
    ASSERT_EQ_INT(fsm.backoff_sec, 0, "backoff reset on LTE");
    ASSERT_EQ_INT(fsm.consecutive_failures, 0, "failures reset on LTE");

    /* Fail once -> 60s again */
    t += 5;
    ltw_fsm_step(&fsm, t, &s3g);
    t += 20;
    r = ltw_fsm_step(&fsm, t, &s3g);
    ASSERT_EQ_INT(r.action, LTW_ACTION_SET_LTE, "retry LTE");
    t += 25;
    r = ltw_fsm_step(&fsm, t, &s3g);
    ASSERT_EQ_INT(r.action, LTW_ACTION_SET_AUTO, "timeout after LTE reset");
    ASSERT_EQ_INT(fsm.backoff_sec, 60, "backoff restarted at 60s");

    /* Reset backoff on Airplane cycle */
    r = ltw_fsm_step(&fsm, t + 1, &sap);
    ASSERT_EQ_INT(r.state, LTW_STATE_AIRPLANE, "entered airplane");
    ASSERT_EQ_INT(fsm.backoff_sec, 0, "backoff reset on airplane cycle");
}

static void test_release_mode_stable_lte_releases_auto(void) {
    ltw_config_t cfg = ltw_config_defaults();
    ltw_fsm_t fsm;
    ltw_result_t r;
    ltw_snapshot_t s3g = make_snap(false, false, true, true, LTW_RAT_3G);
    ltw_snapshot_t slte = make_snap(false, false, true, true, LTW_RAT_LTE);

    cfg.mode = LTW_MODE_RELEASE;
    ltw_fsm_init(&fsm, &cfg, false);
    ltw_fsm_step(&fsm, 0, &s3g);
    ltw_fsm_step(&fsm, 15, &s3g);
    ltw_fsm_step(&fsm, 16, &s3g);
    r = ltw_fsm_step(&fsm, 36, &s3g);
    ASSERT_EQ_INT(r.action, LTW_ACTION_SET_LTE, "RELEASE mode forces LTE");

    /* Acquire LTE at t=40 */
    r = ltw_fsm_step(&fsm, 40, &slte);
    ASSERT_EQ_INT(r.state, LTW_STATE_HOLDING_LTE, "RELEASE enters HOLDING_LTE");
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "starts 15s stable timer");

    /* t=54: 14s stable -> still holding */
    r = ltw_fsm_step(&fsm, 54, &slte);
    ASSERT_EQ_INT(r.state, LTW_STATE_HOLDING_LTE, "still holding at 14s");
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "no release yet");

    /* t=55: 15s stable -> release back to Automatic */
    r = ltw_fsm_step(&fsm, 55, &slte);
    ASSERT_EQ_INT(r.state, LTW_STATE_MONITOR_AUTO, "returns to MONITOR_AUTO");
    ASSERT_EQ_INT(r.action, LTW_ACTION_SET_AUTO, "emits SET_AUTO after 15s stable");
    ASSERT_TRUE(!fsm.lock_active, "lock cleared after release");

    /* Subsequent healthy LTE ticks emit nothing */
    r = ltw_fsm_step(&fsm, 100, &slte);
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "quiet on healthy LTE after release");
}

static void test_airplane_on_restores_auto_and_off_enters_grace(void) {
    ltw_config_t cfg = ltw_config_defaults();
    ltw_fsm_t fsm;
    ltw_result_t r;
    ltw_snapshot_t s3g = make_snap(false, false, true, true, LTW_RAT_3G);
    ltw_snapshot_t sap = make_snap(true, false, true, false, LTW_RAT_NONE);

    ltw_fsm_init(&fsm, &cfg, false);
    ltw_fsm_step(&fsm, 0, &s3g);
    ltw_fsm_step(&fsm, 15, &s3g);
    ltw_fsm_step(&fsm, 16, &s3g);
    ltw_fsm_step(&fsm, 36, &s3g); /* SET_LTE, lock_active=true */

    /* Airplane ON while locked -> emits SET_AUTO once */
    r = ltw_fsm_step(&fsm, 38, &sap);
    ASSERT_EQ_INT(r.state, LTW_STATE_AIRPLANE, "enters AIRPLANE");
    ASSERT_EQ_INT(r.action, LTW_ACTION_SET_AUTO, "restores Auto on Airplane ON");
    ASSERT_TRUE(!fsm.lock_active, "lock cleared on Airplane ON");

    /* Stays quiet while parked in Airplane Mode */
    r = ltw_fsm_step(&fsm, 60, &sap);
    ASSERT_EQ_INT(r.state, LTW_STATE_AIRPLANE, "stays AIRPLANE");
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "no duplicate SET_AUTO in Airplane");

    /* Airplane OFF -> enters 15s GRACE */
    r = ltw_fsm_step(&fsm, 100, &s3g);
    ASSERT_EQ_INT(r.state, LTW_STATE_GRACE, "enters GRACE on Airplane OFF");
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "no immediate kick");
    r = ltw_fsm_step(&fsm, 114, &s3g);
    ASSERT_EQ_INT(r.state, LTW_STATE_GRACE, "still GRACE at +14s");
    r = ltw_fsm_step(&fsm, 115, &s3g);
    ASSERT_EQ_INT(r.state, LTW_STATE_MONITOR_AUTO, "exits GRACE at +15s");
}

static void test_active_voice_call_inhibits_and_aborts(void) {
    ltw_config_t cfg = ltw_config_defaults();
    ltw_fsm_t fsm;
    ltw_result_t r;
    ltw_snapshot_t s3g = make_snap(false, false, true, true, LTW_RAT_3G);
    ltw_snapshot_t slte = make_snap(false, false, true, true, LTW_RAT_LTE);
    ltw_snapshot_t s3g_call = make_snap(false, true, true, true, LTW_RAT_3G);
    ltw_snapshot_t slte_call = make_snap(false, true, true, true, LTW_RAT_LTE);

    /* Part A: call during MONITOR_AUTO inhibits kick */
    ltw_fsm_init(&fsm, &cfg, false);
    ltw_fsm_step(&fsm, 0, &s3g);
    ltw_fsm_step(&fsm, 15, &s3g);
    ltw_fsm_step(&fsm, 20, &s3g_call);
    r = ltw_fsm_step(&fsm, 100, &s3g_call);
    ASSERT_EQ_INT(r.state, LTW_STATE_MONITOR_AUTO, "stays MONITOR_AUTO during call");
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "never forces LTE during call");

    /* Part B: call arriving while FORCING_LTE immediately aborts with SET_AUTO */
    ltw_fsm_step(&fsm, 105, &s3g);
    r = ltw_fsm_step(&fsm, 125, &s3g);
    ASSERT_EQ_INT(r.action, LTW_ACTION_SET_LTE, "forcing LTE before call");
    r = ltw_fsm_step(&fsm, 127, &s3g_call);
    ASSERT_EQ_INT(r.state, LTW_STATE_MONITOR_AUTO, "aborts FORCING_LTE to MONITOR_AUTO");
    ASSERT_EQ_INT(r.action, LTW_ACTION_SET_AUTO, "emits SET_AUTO to protect call");
    ASSERT_TRUE(!fsm.lock_active, "lock cleared on call abort");

    /* Part C: healthy VoLTE call in HOLDING_LTE is not disrupted */
    ltw_fsm_step(&fsm, 130, &s3g);
    ltw_fsm_step(&fsm, 150, &s3g); /* SET_LTE */
    ltw_fsm_step(&fsm, 152, &slte);
    r = ltw_fsm_step(&fsm, 160, &slte_call);
    ASSERT_EQ_INT(r.state, LTW_STATE_HOLDING_LTE, "keeps healthy VoLTE call undisturbed");
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "no write during VoLTE call");
}

static void test_sim_not_ready_inhibits_kick(void) {
    ltw_config_t cfg = ltw_config_defaults();
    ltw_fsm_t fsm;
    ltw_result_t r;
    ltw_snapshot_t snosim = make_snap(false, false, false, true, LTW_RAT_3G);

    ltw_fsm_init(&fsm, &cfg, false);
    ltw_fsm_step(&fsm, 0, &snosim);
    ltw_fsm_step(&fsm, 15, &snosim);
    r = ltw_fsm_step(&fsm, 100, &snosim);
    ASSERT_EQ_INT(r.state, LTW_STATE_MONITOR_AUTO, "stays MONITOR_AUTO without SIM");
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "no kick when SIM not ready");
}

static void test_crash_recovery_marker_restores_auto(void) {
    ltw_config_t cfg = ltw_config_defaults();
    ltw_fsm_t fsm;
    ltw_result_t r;
    ltw_snapshot_t s3g = make_snap(false, false, true, true, LTW_RAT_3G);

    ltw_fsm_init(&fsm, &cfg, true /* prior lock marker present */);
    r = ltw_fsm_step(&fsm, 10, &s3g);
    ASSERT_EQ_INT(r.action, LTW_ACTION_SET_AUTO, "emits SET_AUTO on crash recovery");
    ASSERT_EQ_INT(r.state, LTW_STATE_GRACE, "enters GRACE after recovery");
    ASSERT_TRUE(!fsm.lock_active, "lock cleared after recovery");

    /* Second step emits no duplicate */
    r = ltw_fsm_step(&fsm, 15, &s3g);
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "no duplicate SET_AUTO");
}

static void test_disabled_mode_ensures_auto_and_quiet(void) {
    ltw_config_t cfg = ltw_config_defaults();
    ltw_fsm_t fsm;
    ltw_result_t r;
    ltw_snapshot_t s3g = make_snap(false, false, true, true, LTW_RAT_3G);

    ltw_fsm_init(&fsm, &cfg, false);
    ltw_fsm_step(&fsm, 0, &s3g);
    ltw_fsm_step(&fsm, 15, &s3g);
    ltw_fsm_step(&fsm, 16, &s3g);
    ltw_fsm_step(&fsm, 36, &s3g); /* SET_LTE */
    ASSERT_TRUE(fsm.lock_active, "lock active before disable");

    cfg.enabled = false;
    ltw_fsm_update_config(&fsm, &cfg);
    r = ltw_fsm_step(&fsm, 37, &s3g);
    ASSERT_EQ_INT(r.state, LTW_STATE_DISABLED, "enters DISABLED");
    ASSERT_EQ_INT(r.action, LTW_ACTION_SET_AUTO, "restores Auto on disable");

    r = ltw_fsm_step(&fsm, 100, &s3g);
    ASSERT_EQ_INT(r.state, LTW_STATE_DISABLED, "stays DISABLED");
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "quiet while disabled");
}

static void test_action_result_failure_safety(void) {
    ltw_config_t cfg = ltw_config_defaults();
    ltw_fsm_t fsm;
    ltw_result_t r;
    ltw_snapshot_t s3g = make_snap(false, false, true, true, LTW_RAT_3G);
    ltw_snapshot_t sap = make_snap(true, false, true, false, LTW_RAT_NONE);

    ltw_fsm_init(&fsm, &cfg, false);
    ltw_fsm_step(&fsm, 0, &s3g);
    ltw_fsm_step(&fsm, 15, &s3g);
    ltw_fsm_step(&fsm, 16, &s3g);
    r = ltw_fsm_step(&fsm, 36, &s3g);
    ASSERT_EQ_INT(r.action, LTW_ACTION_SET_LTE, "SET_LTE attempted");

    /* Simulate CommCenter write error on SET_LTE */
    ltw_fsm_apply_action_result(&fsm, 36, LTW_ACTION_SET_LTE, false);
    ASSERT_EQ_INT(fsm.state, LTW_STATE_COOLDOWN, "failed SET_LTE enters COOLDOWN");
    ASSERT_EQ_INT(fsm.backoff_sec, 60, "failed SET_LTE sets backoff 60");
    ASSERT_TRUE(!fsm.lock_active, "lock_active cleared after failed SET_LTE");

    /* Simulate SET_AUTO failure retains lock_active so next tick retries */
    ltw_fsm_init(&fsm, &cfg, true);
    r = ltw_fsm_step(&fsm, 0, &sap);
    ASSERT_EQ_INT(r.action, LTW_ACTION_SET_AUTO, "first SET_AUTO on recovery");
    ltw_fsm_apply_action_result(&fsm, 0, LTW_ACTION_SET_AUTO, false);
    ASSERT_TRUE(fsm.lock_active, "lock_active retained if SET_AUTO failed");
    r = ltw_fsm_step(&fsm, 5, &sap);
    ASSERT_EQ_INT(r.action, LTW_ACTION_SET_AUTO, "retries SET_AUTO on next Airplane tick");
}

static void test_monotonic_clock_guard(void) {
    ltw_config_t cfg = ltw_config_defaults();
    ltw_fsm_t fsm;
    ltw_result_t r;
    ltw_snapshot_t s3g = make_snap(false, false, true, true, LTW_RAT_3G);

    ltw_fsm_init(&fsm, &cfg, false);
    ltw_fsm_step(&fsm, 100, &s3g);
    ltw_fsm_step(&fsm, 115, &s3g);
    ltw_fsm_step(&fsm, 120, &s3g);
    /* Jump backwards should not underflow or prematurely trigger */
    r = ltw_fsm_step(&fsm, 50, &s3g);
    ASSERT_EQ_INT(r.state, LTW_STATE_MONITOR_AUTO, "stays MONITOR_AUTO on backward clock");
    ASSERT_EQ_INT(r.action, LTW_ACTION_NONE, "no action on backward clock");
    r = ltw_fsm_step(&fsm, 140, &s3g);
    ASSERT_EQ_INT(r.action, LTW_ACTION_SET_LTE, "triggers at correct monotonic time");
}

int main(void) {
    printf("Running lte-watchdog FSM unit tests...\n");
    RUN_TEST(test_defaults_and_sanitize);
    RUN_TEST(test_garage_3g_to_lte_hold_healthy);
    RUN_TEST(test_hold_2g_also_kicks_and_nr_is_healthy);
    RUN_TEST(test_hold_no_service_rollback_after_25s);
    RUN_TEST(test_handover_blip_immunity);
    RUN_TEST(test_exponential_backoff_and_resets);
    RUN_TEST(test_release_mode_stable_lte_releases_auto);
    RUN_TEST(test_airplane_on_restores_auto_and_off_enters_grace);
    RUN_TEST(test_active_voice_call_inhibits_and_aborts);
    RUN_TEST(test_sim_not_ready_inhibits_kick);
    RUN_TEST(test_crash_recovery_marker_restores_auto);
    RUN_TEST(test_disabled_mode_ensures_auto_and_quiet);
    RUN_TEST(test_action_result_failure_safety);
    RUN_TEST(test_monotonic_clock_guard);

    printf("Summary: %d/%d tests passed\n", g_tests_run - g_tests_failed, g_tests_run);
    return (g_tests_failed == 0) ? 0 : 1;
}

#ifndef LTE_WATCHDOG_FSM_H
#define LTE_WATCHDOG_FSM_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    LTW_RAT_NONE = 0,
    LTW_RAT_2G = 1,
    LTW_RAT_3G = 2,
    LTW_RAT_LTE = 3,
    LTW_RAT_NR = 4
} ltw_rat_class_t;

typedef enum {
    LTW_MODE_HOLD = 0,
    LTW_MODE_RELEASE = 1
} ltw_mode_t;

typedef enum {
    LTW_STATE_DISABLED = 0,
    LTW_STATE_AIRPLANE = 1,
    LTW_STATE_GRACE = 2,
    LTW_STATE_MONITOR_AUTO = 3,
    LTW_STATE_FORCING_LTE = 4,
    LTW_STATE_HOLDING_LTE = 5,
    LTW_STATE_COOLDOWN = 6
} ltw_state_t;

typedef enum {
    LTW_ACTION_NONE = 0,
    LTW_ACTION_SET_LTE = 1,
    LTW_ACTION_SET_AUTO = 2
} ltw_action_t;

typedef struct {
    bool enabled;
    ltw_mode_t mode;
    uint32_t grace_sec;
    uint32_t stuck_3g_sec;
    uint32_t lte_acquire_timeout_sec;
    uint32_t hold_no_service_rollback_sec;
    uint32_t release_stable_sec;
    uint32_t backoff_initial_sec;
    uint32_t backoff_max_sec;
    uint32_t blip_debounce_sec;
} ltw_config_t;

typedef struct {
    bool airplane_mode;
    bool active_voice_call;
    bool sim_ready;
    bool registered;
    ltw_rat_class_t rat_class;
} ltw_snapshot_t;

typedef struct {
    ltw_action_t action;
    ltw_state_t prev_state;
    ltw_state_t state;
    const char *reason;
} ltw_result_t;

typedef struct {
    ltw_config_t cfg;
    ltw_state_t state;
    bool initialized;
    bool lock_active;
    bool recovery_pending;
    bool has_state_since;
    uint64_t state_since_sec;
    bool has_stuck_since;
    uint64_t stuck_since_sec;
    bool has_blip_since;
    uint64_t blip_since_sec;
    bool has_lte_since;
    uint64_t lte_since_sec;
    bool has_cooldown_until;
    uint64_t cooldown_until_sec;
    uint32_t backoff_sec;
    uint32_t consecutive_failures;
    uint64_t last_now_sec;
} ltw_fsm_t;

ltw_config_t ltw_config_defaults(void);
void ltw_config_sanitize(ltw_config_t *cfg);

void ltw_fsm_init(ltw_fsm_t *fsm, const ltw_config_t *cfg, bool prior_lock_marker);
void ltw_fsm_update_config(ltw_fsm_t *fsm, const ltw_config_t *cfg);
ltw_result_t ltw_fsm_step(ltw_fsm_t *fsm, uint64_t now_sec, const ltw_snapshot_t *snap);
void ltw_fsm_apply_action_result(ltw_fsm_t *fsm, uint64_t now_sec, ltw_action_t action, bool succeeded);

bool ltw_is_lte_or_nr(ltw_rat_class_t rat);
bool ltw_is_legacy_rat(ltw_rat_class_t rat);

const char *ltw_rat_name(ltw_rat_class_t rat);
const char *ltw_mode_name(ltw_mode_t mode);
const char *ltw_state_name(ltw_state_t state);
const char *ltw_action_name(ltw_action_t action);

#ifdef __cplusplus
}
#endif

#endif /* LTE_WATCHDOG_FSM_H */

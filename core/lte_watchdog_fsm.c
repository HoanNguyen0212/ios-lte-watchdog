#include "lte_watchdog_fsm.h"

#include <stddef.h>
#include <string.h>

ltw_config_t ltw_config_defaults(void) {
    ltw_config_t cfg;
    cfg.enabled = true;
    cfg.mode = LTW_MODE_HOLD;
    cfg.grace_sec = 15U;
    cfg.stuck_3g_sec = 20U;
    cfg.lte_acquire_timeout_sec = 25U;
    cfg.hold_no_service_rollback_sec = 25U;
    cfg.release_stable_sec = 15U;
    cfg.backoff_initial_sec = 60U;
    cfg.backoff_max_sec = 300U;
    cfg.blip_debounce_sec = 3U;
    return cfg;
}

void ltw_config_sanitize(ltw_config_t *cfg) {
    if (cfg == NULL) {
        return;
    }
    if (cfg->mode != LTW_MODE_HOLD && cfg->mode != LTW_MODE_RELEASE) {
        cfg->mode = LTW_MODE_HOLD;
    }
    if (cfg->grace_sec > 600U) {
        cfg->grace_sec = 600U;
    }
    if (cfg->stuck_3g_sec < 1U) {
        cfg->stuck_3g_sec = 1U;
    } else if (cfg->stuck_3g_sec > 3600U) {
        cfg->stuck_3g_sec = 3600U;
    }
    if (cfg->lte_acquire_timeout_sec < 5U) {
        cfg->lte_acquire_timeout_sec = 5U;
    } else if (cfg->lte_acquire_timeout_sec > 300U) {
        cfg->lte_acquire_timeout_sec = 300U;
    }
    if (cfg->hold_no_service_rollback_sec < 5U) {
        cfg->hold_no_service_rollback_sec = 5U;
    } else if (cfg->hold_no_service_rollback_sec > 600U) {
        cfg->hold_no_service_rollback_sec = 600U;
    }
    if (cfg->release_stable_sec < 1U) {
        cfg->release_stable_sec = 1U;
    } else if (cfg->release_stable_sec > 600U) {
        cfg->release_stable_sec = 600U;
    }
    if (cfg->backoff_initial_sec < 1U) {
        cfg->backoff_initial_sec = 1U;
    } else if (cfg->backoff_initial_sec > 3600U) {
        cfg->backoff_initial_sec = 3600U;
    }
    if (cfg->backoff_max_sec < cfg->backoff_initial_sec) {
        cfg->backoff_max_sec = cfg->backoff_initial_sec;
    } else if (cfg->backoff_max_sec > 86400U) {
        cfg->backoff_max_sec = 86400U;
    }
    if (cfg->blip_debounce_sec >= cfg->hold_no_service_rollback_sec) {
        cfg->blip_debounce_sec = cfg->hold_no_service_rollback_sec - 1U;
    }
}

bool ltw_is_lte_or_nr(ltw_rat_class_t rat) {
    return rat == LTW_RAT_LTE || rat == LTW_RAT_NR;
}

bool ltw_is_legacy_rat(ltw_rat_class_t rat) {
    return rat == LTW_RAT_2G || rat == LTW_RAT_3G;
}

static void ltw_clear_timers(ltw_fsm_t *fsm) {
    fsm->has_stuck_since = false;
    fsm->stuck_since_sec = 0U;
    fsm->has_blip_since = false;
    fsm->blip_since_sec = 0U;
    fsm->has_lte_since = false;
    fsm->lte_since_sec = 0U;
    fsm->has_cooldown_until = false;
    fsm->cooldown_until_sec = 0U;
}

static void ltw_reset_backoff(ltw_fsm_t *fsm) {
    fsm->backoff_sec = 0U;
    fsm->consecutive_failures = 0U;
}

static uint32_t ltw_escalate_backoff(ltw_fsm_t *fsm) {
    uint32_t next;
    if (fsm->backoff_sec == 0U) {
        next = fsm->cfg.backoff_initial_sec;
    } else if (fsm->backoff_sec > fsm->cfg.backoff_max_sec / 2U) {
        next = fsm->cfg.backoff_max_sec;
    } else {
        next = fsm->backoff_sec * 2U;
    }
    if (next > fsm->cfg.backoff_max_sec) {
        next = fsm->cfg.backoff_max_sec;
    }
    fsm->backoff_sec = next;
    if (fsm->consecutive_failures < UINT32_MAX) {
        fsm->consecutive_failures += 1U;
    }
    return next;
}

static void ltw_enter_state(ltw_fsm_t *fsm, ltw_state_t next, uint64_t now_sec) {
    fsm->state = next;
    fsm->has_state_since = true;
    fsm->state_since_sec = now_sec;
}

static ltw_result_t ltw_make_result(ltw_state_t prev, ltw_state_t curr,
                                    ltw_action_t action, const char *reason) {
    ltw_result_t res;
    res.prev_state = prev;
    res.state = curr;
    res.action = action;
    res.reason = reason;
    return res;
}

void ltw_fsm_init(ltw_fsm_t *fsm, const ltw_config_t *cfg, bool prior_lock_marker) {
    if (fsm == NULL) {
        return;
    }
    memset(fsm, 0, sizeof(*fsm));
    fsm->cfg = (cfg != NULL) ? *cfg : ltw_config_defaults();
    ltw_config_sanitize(&fsm->cfg);
    fsm->state = LTW_STATE_GRACE;
    fsm->lock_active = prior_lock_marker;
    fsm->recovery_pending = prior_lock_marker;
}

void ltw_fsm_update_config(ltw_fsm_t *fsm, const ltw_config_t *cfg) {
    if (fsm == NULL || cfg == NULL) {
        return;
    }
    fsm->cfg = *cfg;
    ltw_config_sanitize(&fsm->cfg);
}

static uint64_t ltw_effective_now(ltw_fsm_t *fsm, uint64_t now_sec) {
    if (!fsm->initialized) {
        fsm->initialized = true;
        fsm->last_now_sec = now_sec;
        return now_sec;
    }
    if (now_sec < fsm->last_now_sec) {
        return fsm->last_now_sec;
    }
    fsm->last_now_sec = now_sec;
    return now_sec;
}

static bool ltw_elapsed_ge(uint64_t now_sec, uint64_t since_sec, uint32_t threshold_sec) {
    return (now_sec >= since_sec) && ((now_sec - since_sec) >= (uint64_t)threshold_sec);
}

static bool ltw_elapsed_gt(uint64_t now_sec, uint64_t since_sec, uint32_t threshold_sec) {
    return (now_sec >= since_sec) && ((now_sec - since_sec) > (uint64_t)threshold_sec);
}

ltw_result_t ltw_fsm_step(ltw_fsm_t *fsm, uint64_t raw_now_sec, const ltw_snapshot_t *snap) {
    ltw_state_t prev;
    uint64_t now_sec;
    bool is_lte;
    bool is_legacy;

    if (fsm == NULL || snap == NULL) {
        return ltw_make_result(LTW_STATE_DISABLED, LTW_STATE_DISABLED, LTW_ACTION_NONE, "invalid_arg");
    }

    prev = fsm->state;
    now_sec = ltw_effective_now(fsm, raw_now_sec);
    is_lte = snap->registered && ltw_is_lte_or_nr(snap->rat_class);
    is_legacy = snap->registered && ltw_is_legacy_rat(snap->rat_class);

    /* 1. Crash/reboot recovery runs immediately on the first step before entering GRACE. */
    if (fsm->recovery_pending) {
        fsm->recovery_pending = false;
        fsm->lock_active = false;
        ltw_clear_timers(fsm);
        if (!fsm->cfg.enabled) {
            ltw_enter_state(fsm, LTW_STATE_DISABLED, now_sec);
        } else if (snap->airplane_mode) {
            ltw_reset_backoff(fsm);
            ltw_enter_state(fsm, LTW_STATE_AIRPLANE, now_sec);
        } else {
            ltw_enter_state(fsm, LTW_STATE_GRACE, now_sec);
        }
        return ltw_make_result(prev, fsm->state, LTW_ACTION_SET_AUTO, "crash_recovery_restore_auto");
    }

    /* 2. Disabled mode ensures Automatic and stays quiet. */
    if (!fsm->cfg.enabled) {
        ltw_action_t action = LTW_ACTION_NONE;
        const char *reason = "disabled";
        ltw_clear_timers(fsm);
        ltw_reset_backoff(fsm);
        if (fsm->lock_active) {
            fsm->lock_active = false;
            action = LTW_ACTION_SET_AUTO;
            reason = "disabled_restore_auto";
        }
        if (fsm->state != LTW_STATE_DISABLED) {
            ltw_enter_state(fsm, LTW_STATE_DISABLED, now_sec);
        }
        return ltw_make_result(prev, fsm->state, action, reason);
    }

    /* 3. Airplane mode restores Automatic once, resets backoff, and stays quiet. */
    if (snap->airplane_mode) {
        ltw_action_t action = LTW_ACTION_NONE;
        const char *reason = "airplane_idle";
        ltw_clear_timers(fsm);
        ltw_reset_backoff(fsm);
        if (fsm->lock_active) {
            fsm->lock_active = false;
            action = LTW_ACTION_SET_AUTO;
            reason = "airplane_restore_auto";
        }
        if (fsm->state != LTW_STATE_AIRPLANE) {
            ltw_enter_state(fsm, LTW_STATE_AIRPLANE, now_sec);
        }
        return ltw_make_result(prev, fsm->state, action, reason);
    }

    /* First non-airplane timestamp after init / disabled / airplane enters GRACE. */
    if (!fsm->has_state_since || fsm->state == LTW_STATE_AIRPLANE || fsm->state == LTW_STATE_DISABLED) {
        ltw_clear_timers(fsm);
        ltw_enter_state(fsm, LTW_STATE_GRACE, now_sec);
        if (fsm->cfg.grace_sec == 0U) {
            ltw_enter_state(fsm, LTW_STATE_MONITOR_AUTO, now_sec);
            return ltw_make_result(prev, fsm->state, LTW_ACTION_NONE, "enter_monitor_auto");
        }
        return ltw_make_result(prev, fsm->state, LTW_ACTION_NONE, "enter_grace");
    }

    /* 4. Active voice call safety invariant. */
    if (snap->active_voice_call) {
        if (fsm->state == LTW_STATE_FORCING_LTE) {
            fsm->lock_active = false;
            ltw_clear_timers(fsm);
            ltw_enter_state(fsm, LTW_STATE_MONITOR_AUTO, now_sec);
            return ltw_make_result(prev, fsm->state, LTW_ACTION_SET_AUTO, "voice_call_abort_force_lte");
        }
        if (fsm->state == LTW_STATE_HOLDING_LTE && !is_lte) {
            if (!fsm->has_blip_since) {
                fsm->has_blip_since = true;
                fsm->blip_since_sec = now_sec;
                return ltw_make_result(prev, fsm->state, LTW_ACTION_NONE, "voice_call_holding_blip");
            }
            if (ltw_elapsed_gt(now_sec, fsm->blip_since_sec, fsm->cfg.blip_debounce_sec)) {
                fsm->lock_active = false;
                ltw_clear_timers(fsm);
                ltw_enter_state(fsm, LTW_STATE_MONITOR_AUTO, now_sec);
                return ltw_make_result(prev, fsm->state, LTW_ACTION_SET_AUTO, "voice_call_lost_lte_restore_auto");
            }
            return ltw_make_result(prev, fsm->state, LTW_ACTION_NONE, "voice_call_holding_blip");
        }
        if (fsm->state == LTW_STATE_MONITOR_AUTO) {
            fsm->has_stuck_since = false;
            fsm->has_blip_since = false;
        }
        return ltw_make_result(prev, fsm->state, LTW_ACTION_NONE, "voice_call_inhibit");
    }

    switch (fsm->state) {
        case LTW_STATE_GRACE:
            if (ltw_elapsed_ge(now_sec, fsm->state_since_sec, fsm->cfg.grace_sec)) {
                ltw_clear_timers(fsm);
                ltw_enter_state(fsm, LTW_STATE_MONITOR_AUTO, now_sec);
                return ltw_make_result(prev, fsm->state, LTW_ACTION_NONE, "grace_expired");
            }
            return ltw_make_result(prev, fsm->state, LTW_ACTION_NONE, "grace_wait");

        case LTW_STATE_MONITOR_AUTO:
            if (!snap->sim_ready) {
                fsm->has_stuck_since = false;
                fsm->has_blip_since = false;
                return ltw_make_result(prev, fsm->state, LTW_ACTION_NONE, "sim_not_ready");
            }
            if (is_lte) {
                ltw_reset_backoff(fsm);
                fsm->has_stuck_since = false;
                fsm->has_blip_since = false;
                return ltw_make_result(prev, fsm->state, LTW_ACTION_NONE, "auto_healthy_lte");
            }
            if (is_legacy) {
                fsm->has_blip_since = false;
                if (!fsm->has_stuck_since) {
                    fsm->has_stuck_since = true;
                    fsm->stuck_since_sec = now_sec;
                    return ltw_make_result(prev, fsm->state, LTW_ACTION_NONE, "legacy_timer_start");
                }
                if (ltw_elapsed_ge(now_sec, fsm->stuck_since_sec, fsm->cfg.stuck_3g_sec)) {
                    ltw_clear_timers(fsm);
                    fsm->lock_active = true;
                    ltw_enter_state(fsm, LTW_STATE_FORCING_LTE, now_sec);
                    return ltw_make_result(prev, fsm->state, LTW_ACTION_SET_LTE, "stuck_legacy_force_lte");
                }
                return ltw_make_result(prev, fsm->state, LTW_ACTION_NONE, "legacy_timer_wait");
            }
            /* Unregistered or RAT_NONE: ignore short handover blips before resetting stuck timer. */
            if (!fsm->has_blip_since) {
                fsm->has_blip_since = true;
                fsm->blip_since_sec = now_sec;
            } else if (ltw_elapsed_gt(now_sec, fsm->blip_since_sec, fsm->cfg.blip_debounce_sec)) {
                fsm->has_stuck_since = false;
            }
            return ltw_make_result(prev, fsm->state, LTW_ACTION_NONE, "no_service_wait");

        case LTW_STATE_FORCING_LTE:
            if (is_lte) {
                ltw_reset_backoff(fsm);
                ltw_clear_timers(fsm);
                ltw_enter_state(fsm, LTW_STATE_HOLDING_LTE, now_sec);
                if (fsm->cfg.mode == LTW_MODE_RELEASE) {
                    fsm->has_lte_since = true;
                    fsm->lte_since_sec = now_sec;
                    return ltw_make_result(prev, fsm->state, LTW_ACTION_NONE, "lte_acquired_release_start");
                }
                return ltw_make_result(prev, fsm->state, LTW_ACTION_NONE, "lte_acquired_hold");
            }
            if (ltw_elapsed_ge(now_sec, fsm->state_since_sec, fsm->cfg.lte_acquire_timeout_sec)) {
                uint32_t wait_sec = ltw_escalate_backoff(fsm);
                fsm->lock_active = false;
                ltw_clear_timers(fsm);
                fsm->has_cooldown_until = true;
                fsm->cooldown_until_sec = now_sec + (uint64_t)wait_sec;
                ltw_enter_state(fsm, LTW_STATE_COOLDOWN, now_sec);
                return ltw_make_result(prev, fsm->state, LTW_ACTION_SET_AUTO, "lte_acquire_timeout_rollback");
            }
            return ltw_make_result(prev, fsm->state, LTW_ACTION_NONE, "forcing_lte_wait");

        case LTW_STATE_HOLDING_LTE:
            if (is_lte) {
                ltw_reset_backoff(fsm);
                fsm->has_blip_since = false;
                if (fsm->cfg.mode == LTW_MODE_RELEASE) {
                    if (!fsm->has_lte_since) {
                        fsm->has_lte_since = true;
                        fsm->lte_since_sec = now_sec;
                        return ltw_make_result(prev, fsm->state, LTW_ACTION_NONE, "release_stable_start");
                    }
                    if (ltw_elapsed_ge(now_sec, fsm->lte_since_sec, fsm->cfg.release_stable_sec)) {
                        fsm->lock_active = false;
                        ltw_clear_timers(fsm);
                        ltw_enter_state(fsm, LTW_STATE_MONITOR_AUTO, now_sec);
                        return ltw_make_result(prev, fsm->state, LTW_ACTION_SET_AUTO, "release_stable_restore_auto");
                    }
                    return ltw_make_result(prev, fsm->state, LTW_ACTION_NONE, "release_stable_wait");
                }
                return ltw_make_result(prev, fsm->state, LTW_ACTION_NONE, "holding_lte_healthy");
            }
            /* Not LTE or unregistered while holding LTE. */
            if (!fsm->has_blip_since) {
                fsm->has_blip_since = true;
                fsm->blip_since_sec = now_sec;
                return ltw_make_result(prev, fsm->state, LTW_ACTION_NONE, "holding_lte_blip_debounce");
            }
            if (ltw_elapsed_ge(now_sec, fsm->blip_since_sec, fsm->cfg.hold_no_service_rollback_sec)) {
                uint32_t wait_sec = ltw_escalate_backoff(fsm);
                fsm->lock_active = false;
                ltw_clear_timers(fsm);
                fsm->has_cooldown_until = true;
                fsm->cooldown_until_sec = now_sec + (uint64_t)wait_sec;
                ltw_enter_state(fsm, LTW_STATE_COOLDOWN, now_sec);
                return ltw_make_result(prev, fsm->state, LTW_ACTION_SET_AUTO, "hold_no_service_rollback");
            }
            if (ltw_elapsed_gt(now_sec, fsm->blip_since_sec, fsm->cfg.blip_debounce_sec)) {
                fsm->has_lte_since = false;
                return ltw_make_result(prev, fsm->state, LTW_ACTION_NONE, "holding_lte_lost_wait");
            }
            return ltw_make_result(prev, fsm->state, LTW_ACTION_NONE, "holding_lte_blip_debounce");

        case LTW_STATE_COOLDOWN:
            if (is_lte) {
                ltw_reset_backoff(fsm);
                ltw_clear_timers(fsm);
                ltw_enter_state(fsm, LTW_STATE_MONITOR_AUTO, now_sec);
                return ltw_make_result(prev, fsm->state, LTW_ACTION_NONE, "cooldown_healthy_lte");
            }
            if (ltw_elapsed_ge(now_sec, fsm->cooldown_until_sec, 0U)) {
                ltw_clear_timers(fsm);
                ltw_enter_state(fsm, LTW_STATE_MONITOR_AUTO, now_sec);
                return ltw_make_result(prev, fsm->state, LTW_ACTION_NONE, "cooldown_expired");
            }
            return ltw_make_result(prev, fsm->state, LTW_ACTION_NONE, "cooldown_wait");

        case LTW_STATE_DISABLED:
        case LTW_STATE_AIRPLANE:
        default:
            ltw_clear_timers(fsm);
            ltw_enter_state(fsm, LTW_STATE_MONITOR_AUTO, now_sec);
            return ltw_make_result(prev, fsm->state, LTW_ACTION_NONE, "recover_monitor_auto");
    }
}

void ltw_fsm_apply_action_result(ltw_fsm_t *fsm, uint64_t now_sec, ltw_action_t action, bool succeeded) {
    uint64_t eff;
    if (fsm == NULL) {
        return;
    }
    eff = ltw_effective_now(fsm, now_sec);
    if (action == LTW_ACTION_SET_LTE && !succeeded) {
        uint32_t wait_sec = ltw_escalate_backoff(fsm);
        fsm->lock_active = false;
        ltw_clear_timers(fsm);
        fsm->has_cooldown_until = true;
        fsm->cooldown_until_sec = eff + (uint64_t)wait_sec;
        ltw_enter_state(fsm, LTW_STATE_COOLDOWN, eff);
    } else if (action == LTW_ACTION_SET_AUTO && !succeeded) {
        /* Keep lock_active true so a future safety check retries restoring Automatic. */
        fsm->lock_active = true;
    }
}

const char *ltw_rat_name(ltw_rat_class_t rat) {
    switch (rat) {
        case LTW_RAT_2G: return "2G";
        case LTW_RAT_3G: return "3G";
        case LTW_RAT_LTE: return "LTE";
        case LTW_RAT_NR: return "NR";
        case LTW_RAT_NONE:
        default: return "NONE";
    }
}

const char *ltw_mode_name(ltw_mode_t mode) {
    switch (mode) {
        case LTW_MODE_RELEASE: return "RELEASE";
        case LTW_MODE_HOLD:
        default: return "HOLD";
    }
}

const char *ltw_state_name(ltw_state_t state) {
    switch (state) {
        case LTW_STATE_DISABLED: return "DISABLED";
        case LTW_STATE_AIRPLANE: return "AIRPLANE";
        case LTW_STATE_GRACE: return "GRACE";
        case LTW_STATE_MONITOR_AUTO: return "MONITOR_AUTO";
        case LTW_STATE_FORCING_LTE: return "FORCING_LTE";
        case LTW_STATE_HOLDING_LTE: return "HOLDING_LTE";
        case LTW_STATE_COOLDOWN: return "COOLDOWN";
        default: return "UNKNOWN";
    }
}

const char *ltw_action_name(ltw_action_t action) {
    switch (action) {
        case LTW_ACTION_NONE: return "NONE";
        case LTW_ACTION_SET_LTE: return "SET_LTE";
        case LTW_ACTION_SET_AUTO: return "SET_AUTO";
        default: return "UNKNOWN";
    }
}

/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "ove_config.h"

#ifdef CONFIG_OVE_PM

#include "ove/pm.h"
#include "ove/hal/hal_pm.h"
#include "ove/sync.h"
#include "ove/thread.h"
#include "ove/time.h"
#include "ove/log.h"
#include "ove_backend_common.h"
#include <string.h>

/* Helper: ove_time_get_us takes a pointer; this returns the value. */
static inline uint64_t pm_now_us(void)
{
	uint64_t t = 0;
	ove_time_get_us(&t);
	return t;
}

#ifndef CONFIG_OVE_PM_MAX_WAKE_SOURCES
#define CONFIG_OVE_PM_MAX_WAKE_SOURCES 8
#endif

#ifndef CONFIG_OVE_PM_MAX_NOTIFIERS
#define CONFIG_OVE_PM_MAX_NOTIFIERS 4
#endif

/* ── Internal state ─────────────────────────────────────────────────── */

struct pm_wake_entry {
	struct ove_pm_wake_src src;
	int registered;
};

struct pm_notifier_entry {
	ove_pm_notify_fn fn;
	void *user_data;
};

static struct {
	/* State machine */
	uint64_t last_activity_us;
	uint64_t state_entry_us;

	/* Configuration */
	struct ove_pm_cfg cfg;

	/* Wake sources */
	struct pm_wake_entry wake_table[CONFIG_OVE_PM_MAX_WAKE_SOURCES];

	/* Power domains */
	int domain_refcount[OVE_PM_DOMAIN_COUNT];

	/* Policy */
	ove_pm_policy_fn policy_fn;
	void *policy_user_data;

	/* Notifications */
	struct pm_notifier_entry notifiers[CONFIG_OVE_PM_MAX_NOTIFIERS];
	int notifier_count;

	/* Statistics */
	uint64_t time_in_state_us[OVE_PM_STATE_COUNT];
	uint32_t transition_count[OVE_PM_STATE_COUNT];

	/* Budget */
	uint32_t budget_target_x100;

	/* Thread safety */
	ove_mutex_storage_t mtx_storage;
	ove_mutex_t mtx;
} pm_ctx;

/* ISR access remains atomic even while setup clears pm_ctx. */
static ove_pm_state_t current_state;
static int activity_flag;

/* The low two bits control admission. Count users before they can wait
 * for the mutex, including idle processing while its policy runs unlocked. */
enum { PM_OFF, PM_STARTING, PM_RUNNING, PM_STOPPING, PM_USER = 4, PM_PHASE_MASK = PM_USER - 1 };
static uint32_t lifecycle;

static bool pm_admit(void)
{
	uint32_t state = __atomic_load_n(&lifecycle, __ATOMIC_ACQUIRE);
	while ((state & PM_PHASE_MASK) == PM_RUNNING && state <= UINT32_MAX - PM_USER) {
		if (__atomic_compare_exchange_n(&lifecycle, &state, state + PM_USER, false,
						__ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE))
			return true;
	}
	return false;
}

static void pm_leave(void)
{
	__atomic_fetch_sub(&lifecycle, PM_USER, __ATOMIC_RELEASE);
}

static bool pm_lock(void)
{
	if (!pm_admit())
		return false;
	OVE_LOCK_INFINITE(pm_ctx.mtx);
	return true;
}

static void pm_unlock(void)
{
	ove_mutex_unlock(pm_ctx.mtx);
	pm_leave();
}

static inline ove_pm_state_t current_state_load(void)
{
	return __atomic_load_n(&current_state, __ATOMIC_ACQUIRE);
}

static inline void current_state_store(ove_pm_state_t state)
{
	__atomic_store_n(&current_state, state, __ATOMIC_RELEASE);
}

/* ── Default policy ─────────────────────────────────────────────────── */

static ove_pm_state_t default_policy(ove_pm_state_t current, uint32_t idle_ms,
				     uint32_t next_timeout_ms, void *user_data)
{
	(void)current;
	(void)user_data;

	if (idle_ms < pm_ctx.cfg.idle_threshold_ms)
		return OVE_PM_STATE_ACTIVE;
	if (next_timeout_ms < pm_ctx.cfg.standby_threshold_ms)
		return OVE_PM_STATE_IDLE;
	if (idle_ms < pm_ctx.cfg.deep_sleep_threshold_ms)
		return OVE_PM_STATE_STANDBY;
	return OVE_PM_STATE_DEEP_SLEEP;
}

/* ── Wake source helpers ────────────────────────────────────────────── */

static int wake_src_match(const struct ove_pm_wake_src *a, const struct ove_pm_wake_src *b)
{
	if (a->type != b->type)
		return 0;
	switch (a->type) {
	case OVE_PM_WAKE_GPIO:
		return a->gpio.port == b->gpio.port && a->gpio.pin == b->gpio.pin;
	case OVE_PM_WAKE_TIMER:
		return a->timer.timeout_ms == b->timer.timeout_ms;
	case OVE_PM_WAKE_UART:
		return a->uart.instance == b->uart.instance;
	case OVE_PM_WAKE_RTC:
		return a->rtc.alarm_ms == b->rtc.alarm_ms;
	default:
		break;
	}
	return 0;
}

/* ── Notification helpers ───────────────────────────────────────────── */

static void fire_notifications(ove_pm_event_t event, ove_pm_state_t from, ove_pm_state_t to)
{
	int i;

	for (i = 0; i < pm_ctx.notifier_count; i++) {
		if (pm_ctx.notifiers[i].fn) {
			pm_ctx.notifiers[i].fn(event, from, to, pm_ctx.notifiers[i].user_data);
		}
	}
}

/* ── Statistics helpers ─────────────────────────────────────────────── */

static void update_stats(ove_pm_state_t old_state, uint64_t now_us)
{
	uint64_t elapsed = now_us - pm_ctx.state_entry_us;

	pm_ctx.time_in_state_us[old_state] += elapsed;
	pm_ctx.state_entry_us = now_us;
}

/* ── Lifecycle ──────────────────────────────────────────────────────── */

int ove_pm_init(const struct ove_pm_cfg *cfg)
{
	int rc;

	if (!cfg)
		return OVE_ERR_INVALID_PARAM;

	uint32_t expected = PM_OFF;
	if (!__atomic_compare_exchange_n(&lifecycle, &expected, PM_STARTING, false,
					 __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
		return OVE_ERR_INVALID_PARAM;

	memset(&pm_ctx, 0, sizeof(pm_ctx));
	pm_ctx.cfg = *cfg;
	__atomic_store_n(&activity_flag, 0, __ATOMIC_RELEASE);
	current_state_store(OVE_PM_STATE_ACTIVE);
	pm_ctx.policy_fn = default_policy;
	pm_ctx.last_activity_us = pm_now_us();
	pm_ctx.state_entry_us = pm_ctx.last_activity_us;

	rc = ove_mutex_init(&pm_ctx.mtx, &pm_ctx.mtx_storage);
	if (rc != OVE_OK) {
		__atomic_store_n(&lifecycle, PM_OFF, __ATOMIC_RELEASE);
		return rc;
	}

	pm_ctx.transition_count[OVE_PM_STATE_ACTIVE] = 1;

	rc = ove_hal_pm_setup();
	if (rc != OVE_OK) {
		ove_mutex_deinit(pm_ctx.mtx);
		__atomic_store_n(&lifecycle, PM_OFF, __ATOMIC_RELEASE);
		return rc;
	}

	__atomic_store_n(&lifecycle, PM_RUNNING, __ATOMIC_RELEASE);
	OVE_LOG_INF("pm: initialized (idle=%u ms, standby=%u ms, deep=%u ms)",
		    (unsigned int)cfg->idle_threshold_ms, (unsigned int)cfg->standby_threshold_ms,
		    (unsigned int)cfg->deep_sleep_threshold_ms);
	return OVE_OK;
}

void ove_pm_deinit(void)
{
	uint32_t state = __atomic_load_n(&lifecycle, __ATOMIC_ACQUIRE);
	for (;;) {
		if ((state & PM_PHASE_MASK) != PM_RUNNING) {
			while ((state & PM_PHASE_MASK) == PM_STOPPING) {
				ove_thread_sleep_ms(1);
				state = __atomic_load_n(&lifecycle, __ATOMIC_ACQUIRE);
			}
			return;
		}
		uint32_t closing = state - PM_RUNNING + PM_STOPPING;
		if (__atomic_compare_exchange_n(&lifecycle, &state, closing, false,
						__ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
			break;
	}

	ove_hal_pm_teardown();
	while (__atomic_load_n(&lifecycle, __ATOMIC_ACQUIRE) != PM_STOPPING)
		ove_thread_sleep_ms(1);
	ove_mutex_deinit(pm_ctx.mtx);
	__atomic_store_n(&lifecycle, PM_OFF, __ATOMIC_RELEASE);

	OVE_LOG_INF("pm: deinitialized");
}

/* ── State machine ──────────────────────────────────────────────────── */

int ove_pm_set_state(ove_pm_state_t state)
{
	uint64_t now;
	ove_pm_state_t old;

	if (state >= OVE_PM_STATE_COUNT || !pm_lock())
		return OVE_ERR_INVALID_PARAM;

	old = current_state_load();
	if (old == state) {
		pm_unlock();
		return OVE_OK;
	}

	now = pm_now_us();
	update_stats(old, now);

	current_state_store(state);
	pm_ctx.transition_count[state]++;

	/* Manual sleep entry anchors the idle baseline to now.  This
	 * preserves the user's explicit choice against the idle policy:
	 * ove_pm_idle_process() compares (now - last_activity_us) against
	 * the policy's escalation thresholds.  If we didn't reset here, a
	 * pre-existing long idle stretch would cause the next idle tick to
	 * immediately escalate past the user's selected state (e.g. user
	 * picks STANDBY, idle loop jumps to DEEP_SLEEP one tick later). */
	if (state > OVE_PM_STATE_ACTIVE) {
		pm_ctx.last_activity_us = now;
	}

	pm_unlock();
	return OVE_OK;
}

ove_pm_state_t ove_pm_get_state(void)
{
	return current_state_load();
}

void ove_pm_activity(void)
{
	__atomic_store_n(&activity_flag, 1, __ATOMIC_RELEASE);
}

/* ── Wake sources ───────────────────────────────────────────────────── */

int ove_pm_wake_register(const struct ove_pm_wake_src *src)
{
	int i;

	if (!src || !pm_lock())
		return OVE_ERR_INVALID_PARAM;

	for (i = 0; i < CONFIG_OVE_PM_MAX_WAKE_SOURCES; i++) {
		if (!pm_ctx.wake_table[i].registered) {
			pm_ctx.wake_table[i].src = *src;
			pm_ctx.wake_table[i].registered = 1;
			pm_unlock();
			return OVE_OK;
		}
	}

	pm_unlock();
	return OVE_ERR_NO_MEMORY;
}

int ove_pm_wake_unregister(const struct ove_pm_wake_src *src)
{
	int i;

	if (!src || !pm_lock())
		return OVE_ERR_INVALID_PARAM;

	for (i = 0; i < CONFIG_OVE_PM_MAX_WAKE_SOURCES; i++) {
		if (pm_ctx.wake_table[i].registered &&
		    wake_src_match(&pm_ctx.wake_table[i].src, src)) {
			pm_ctx.wake_table[i].registered = 0;
			pm_unlock();
			return OVE_OK;
		}
	}

	pm_unlock();
	return OVE_ERR_NOT_REGISTERED;
}

/* ── Peripheral power domains ───────────────────────────────────────── */

int ove_pm_domain_request(ove_pm_domain_t domain)
{
	int rc = OVE_OK;

	if (domain >= OVE_PM_DOMAIN_COUNT || !pm_lock())
		return OVE_ERR_INVALID_PARAM;

	if (pm_ctx.domain_refcount[domain] == 0)
		rc = ove_hal_pm_domain_enable(domain);

	if (rc == OVE_OK)
		pm_ctx.domain_refcount[domain]++;

	pm_unlock();
	return rc;
}

int ove_pm_domain_release(ove_pm_domain_t domain)
{
	int rc = OVE_OK;

	if (domain >= OVE_PM_DOMAIN_COUNT || !pm_lock())
		return OVE_ERR_INVALID_PARAM;

	if (pm_ctx.domain_refcount[domain] <= 0) {
		pm_unlock();
		return OVE_ERR_INVALID_PARAM;
	}

	pm_ctx.domain_refcount[domain]--;

	if (pm_ctx.domain_refcount[domain] == 0)
		rc = ove_hal_pm_domain_disable(domain);

	pm_unlock();
	return rc;
}

int ove_pm_domain_get_refcount(ove_pm_domain_t domain)
{
	if (domain >= OVE_PM_DOMAIN_COUNT || !pm_lock())
		return OVE_ERR_INVALID_PARAM;

	int count = pm_ctx.domain_refcount[domain];
	pm_unlock();
	return count;
}

/* ── Policy ─────────────────────────────────────────────────────────── */

int ove_pm_set_policy(ove_pm_policy_fn policy, void *user_data)
{
	if (!pm_lock())
		return OVE_ERR_INVALID_PARAM;

	pm_ctx.policy_fn = policy ? policy : default_policy;
	pm_ctx.policy_user_data = policy ? user_data : NULL;
	pm_unlock();
	return OVE_OK;
}

/* ── Notifications ──────────────────────────────────────────────────── */

int ove_pm_notify_register(ove_pm_notify_fn cb, void *user_data)
{
	if (!cb || !pm_lock())
		return OVE_ERR_INVALID_PARAM;

	if (pm_ctx.notifier_count >= CONFIG_OVE_PM_MAX_NOTIFIERS) {
		pm_unlock();
		return OVE_ERR_NO_MEMORY;
	}

	pm_ctx.notifiers[pm_ctx.notifier_count].fn = cb;
	pm_ctx.notifiers[pm_ctx.notifier_count].user_data = user_data;
	pm_ctx.notifier_count++;

	pm_unlock();
	return OVE_OK;
}

int ove_pm_notify_unregister(ove_pm_notify_fn cb, void *user_data)
{
	int i;

	if (!cb || !pm_lock())
		return OVE_ERR_INVALID_PARAM;

	for (i = 0; i < pm_ctx.notifier_count; i++) {
		if (pm_ctx.notifiers[i].fn == cb && pm_ctx.notifiers[i].user_data == user_data) {
			/* Shift remaining entries down */
			int j;
			for (j = i; j < pm_ctx.notifier_count - 1; j++)
				pm_ctx.notifiers[j] = pm_ctx.notifiers[j + 1];
			pm_ctx.notifier_count--;
			pm_ctx.notifiers[pm_ctx.notifier_count].fn = NULL;
			pm_ctx.notifiers[pm_ctx.notifier_count].user_data = NULL;
			pm_unlock();
			return OVE_OK;
		}
	}

	pm_unlock();
	return OVE_ERR_NOT_REGISTERED;
}

/* ── Statistics ─────────────────────────────────────────────────────── */

int ove_pm_get_stats(struct ove_pm_stats *stats)
{
	uint64_t now;
	uint64_t total;
	int i;

	if (!stats || !pm_lock())
		return OVE_ERR_INVALID_PARAM;

	now = pm_now_us();

	/* Copy accumulated stats and add current state's ongoing time */
	memcpy(stats->time_in_state_us, pm_ctx.time_in_state_us, sizeof(stats->time_in_state_us));
	stats->time_in_state_us[current_state_load()] += now - pm_ctx.state_entry_us;

	memcpy(stats->transition_count, pm_ctx.transition_count, sizeof(stats->transition_count));

	total = 0;
	for (i = 0; i < OVE_PM_STATE_COUNT; i++)
		total += stats->time_in_state_us[i];

	stats->total_runtime_us = total;
	stats->active_pct_x100 =
		total > 0 ? (uint32_t)((stats->time_in_state_us[OVE_PM_STATE_ACTIVE] * 10000ULL) /
				       total)
			  : 10000;

	pm_unlock();
	return OVE_OK;
}

void ove_pm_reset_stats(void)
{
	uint64_t now;

	if (!pm_lock())
		return;

	now = pm_now_us();
	memset(pm_ctx.time_in_state_us, 0, sizeof(pm_ctx.time_in_state_us));
	memset(pm_ctx.transition_count, 0, sizeof(pm_ctx.transition_count));
	pm_ctx.state_entry_us = now;
	pm_ctx.transition_count[current_state_load()] = 1;

	pm_unlock();
}

/* ── Power budget ───────────────────────────────────────────────────── */

int ove_pm_set_budget(uint32_t target_low_power_pct_x100)
{
	if (!pm_lock())
		return OVE_ERR_INVALID_PARAM;

	pm_ctx.budget_target_x100 = target_low_power_pct_x100;
	pm_unlock();
	return OVE_OK;
}

int ove_pm_get_budget_status(uint32_t *actual_pct_x100)
{
	struct ove_pm_stats stats;
	int rc;

	if (!actual_pct_x100)
		return OVE_ERR_INVALID_PARAM;

	rc = ove_pm_get_stats(&stats);
	if (rc != OVE_OK)
		return rc;

	/* Low-power % = 100% - active% */
	*actual_pct_x100 = 10000 - stats.active_pct_x100;
	return OVE_OK;
}

/* ── Idle processing (called by the PM worker)  ────────────────────── */

static void idle_step(void)
{
	uint64_t now;
	uint64_t last_activity_us;
	uint32_t idle_ms;
	uint32_t next_timeout_ms;
	ove_pm_policy_fn policy_fn;
	void *policy_user_data;
	ove_pm_state_t recommended;
	ove_pm_state_t old_state;
	int i;

	/* Exchange avoids losing activity posted between a separate load and clear. */
	if (__atomic_exchange_n(&activity_flag, 0, __ATOMIC_ACQ_REL)) {
		OVE_LOCK_INFINITE(pm_ctx.mtx);
		now = pm_now_us();
		pm_ctx.last_activity_us = now;
		if (current_state_load() != OVE_PM_STATE_ACTIVE) {
			update_stats(current_state_load(), now);
			current_state_store(OVE_PM_STATE_ACTIVE);
			pm_ctx.transition_count[OVE_PM_STATE_ACTIVE]++;
		}
		ove_mutex_unlock(pm_ctx.mtx);
		return;
	}

	/* Take the policy and its user_data as one pair (ove_pm_set_policy()
	 * may run concurrently), and last_activity_us whole (a 64-bit value
	 * is two loads on 32-bit cores). The policy itself runs unlocked so
	 * it may call PM APIs. */
	OVE_LOCK_INFINITE(pm_ctx.mtx);
	policy_fn = pm_ctx.policy_fn;
	policy_user_data = pm_ctx.policy_user_data;
	last_activity_us = pm_ctx.last_activity_us;
	ove_mutex_unlock(pm_ctx.mtx);

	now = pm_now_us();
	idle_ms = (uint32_t)((now - last_activity_us) / 1000ULL);
	next_timeout_ms = ove_hal_pm_get_next_timeout_ms();

	/* Consult policy */
	recommended = policy_fn(current_state_load(), idle_ms, next_timeout_ms, policy_user_data);

	if (recommended >= OVE_PM_STATE_COUNT)
		recommended = OVE_PM_STATE_ACTIVE;

	if (recommended <= current_state_load())
		return;

	/* Transition to deeper sleep */
	OVE_LOCK_INFINITE(pm_ctx.mtx);

	/* The policy decided on the snapshot: drop its choice if, while it ran,
	 * ove_pm_set_state() went as deep or re-anchored the idle time, or
	 * activity was posted (the next call handles that). */
	old_state = current_state_load();
	if (recommended <= old_state || pm_ctx.last_activity_us != last_activity_us ||
	    __atomic_load_n(&activity_flag, __ATOMIC_ACQUIRE)) {
		ove_mutex_unlock(pm_ctx.mtx);
		return;
	}
	now = pm_now_us();
	update_stats(old_state, now);

	/* Fire pre-sleep notifications */
	fire_notifications(OVE_PM_EVENT_PRE_SLEEP, old_state, recommended);

	/* Arm wake sources */
	for (i = 0; i < CONFIG_OVE_PM_MAX_WAKE_SOURCES; i++) {
		if (pm_ctx.wake_table[i].registered)
			ove_hal_pm_wake_arm(&pm_ctx.wake_table[i].src);
	}

	current_state_store(recommended);
	pm_ctx.transition_count[recommended]++;

	/* Enter sleep — blocks until wake.
	 *
	 * On Cortex-M with plain WFI, this returns on the very next interrupt
	 * (typically the 1 kHz SysTick).  Keep update_stats authoritative for
	 * state_entry_us — DON'T touch last_activity_us here.  Treating wake
	 * as activity would reset the idle counter every tick and trap the
	 * system in a tight ACTIVE↔IDLE bounce, never escalating to STANDBY
	 * or DEEP_SLEEP.  Real activity comes from ove_pm_activity() (set by
	 * ISRs, application threads, registered wake sources). */
	ove_hal_pm_enter_state(recommended, next_timeout_ms);

	/* Woke up */
	now = pm_now_us();
	update_stats(recommended, now);
	current_state_store(OVE_PM_STATE_ACTIVE);
	pm_ctx.transition_count[OVE_PM_STATE_ACTIVE]++;

	/* Disarm wake sources */
	for (i = 0; i < CONFIG_OVE_PM_MAX_WAKE_SOURCES; i++) {
		if (pm_ctx.wake_table[i].registered)
			ove_hal_pm_wake_disarm(&pm_ctx.wake_table[i].src);
	}

	/* Fire post-wake notifications */
	fire_notifications(OVE_PM_EVENT_POST_WAKE, recommended, OVE_PM_STATE_ACTIVE);

	ove_mutex_unlock(pm_ctx.mtx);
}

void ove_pm_idle_process(void)
{
	if (!pm_admit()) {
		/* A poller can outrank the task starting or stopping it. */
		if (__atomic_load_n(&lifecycle, __ATOMIC_RELAXED) != PM_OFF)
			ove_thread_sleep_ms(1);
		return;
	}
	idle_step();
	pm_leave();
}

#endif /* CONFIG_OVE_PM */

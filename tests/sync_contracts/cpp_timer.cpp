// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later
#include <ove/timer.hpp>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace
{
struct Slot {
	ove_timer_t handle = nullptr;
	uint64_t period_ns = 0;
	bool live = false;
};
Slot slots[2];
#ifndef CONFIG_OVE_ZERO_HEAP
ove_timer_storage_t heap_tokens[2] = {};
#endif
bool refuse_checked = false;
unsigned created, legacy_cleanups, checked_cleanups, op_calls, failures;

void check(bool cond, const char *msg)
{
	if (!cond) {
		++failures;
		std::fprintf(stderr, "failed: %s\n", msg);
	}
}
[[noreturn]] void reject(const char *msg)
{
	std::fprintf(stderr, "rejected: %s\n", msg);
	std::exit(2);
}
void reset_state()
{
	for (auto &s : slots)
		s = {};
	refuse_checked = false;
	created = legacy_cleanups = checked_cleanups = op_calls = 0;
}
Slot *find_live(ove_timer_t h)
{
	if (!h)
		reject("null handle");
	for (auto &s : slots)
		if (s.live && s.handle == h)
			return &s;
	reject("stale handle");
}
unsigned live_count()
{
	return unsigned(slots[0].live) + unsigned(slots[1].live);
}
void dummy_cb(ove_timer_t, void *)
{
}

void check_closed_ops(ove::Timer &t)
{
	unsigned before = op_calls;
	auto bad = [](ove::Result<void> r) { return !r && r.error() == ove::Error::BadHandle; };
	check(bad(t.start()) && bad(t.stop()) && bad(t.reset()), "closed ops return BadHandle");
	check(t.period() == std::chrono::nanoseconds{0}, "closed period is zero");
	check(op_calls == before, "closed ops make zero C calls");
}

void case_close_refusal_retry()
{
	reset_state();
	{
		ove::Timer t(dummy_cb, nullptr, 50, false);
		ove_timer_t saved = t.handle();
		check(t.valid() && saved && created == 1 && live_count() == 1, "live after ctor");
		check(t.start().has_value() && t.period() == std::chrono::milliseconds{50}, "live");

		refuse_checked = true;
		auto r = t.close();
		check(!r && r.error() == ove::Error::Busy, "refused close returns Busy");
		check(checked_cleanups == 1 && legacy_cleanups == 0, "checked path only");
		check(t.valid() && t.handle() == saved && live_count() == 1, "handle preserved");
		check(t.start() && t.stop() && t.reset() &&
			      t.period() == std::chrono::milliseconds{50},
		      "usable after refusal");

		refuse_checked = false;
		check(t.close().has_value() && checked_cleanups == 2 && legacy_cleanups == 0,
		      "retry close succeeds");
		check(!t.valid() && !t.handle() && live_count() == 0, "handle cleared");
		check(t.close().has_value() && checked_cleanups == 2, "repeated close inert");
		check_closed_ops(t);
	}
	check(legacy_cleanups == 0 && checked_cleanups == 2 && live_count() == 0, "dtor inert");
}

void case_legacy_dtor_and_move()
{
	reset_state();
	{
		ove::Timer t(dummy_cb, nullptr, 25, true);
		check(live_count() == 1, "live before dtor");
	}
	check(legacy_cleanups == 1 && checked_cleanups == 0 && live_count() == 0, "legacy dtor");
#ifndef CONFIG_OVE_ZERO_HEAP
	reset_state();
	{
		ove::Timer a(dummy_cb, nullptr, 30, false);
		ove::Timer b(std::move(a));
		check(!a.valid() && b.valid(), "move construct");
		check_closed_ops(a);
		check(a.close().has_value() && checked_cleanups == 0, "moved-from close inert");
		check(b.close().has_value() && checked_cleanups == 1, "moved-to close");
	}
	check(legacy_cleanups == 0 && live_count() == 0, "no legacy cleanup after close");

	reset_state();
	{
		ove::Timer dst(dummy_cb, nullptr, 40, false);
		check(dst.close().has_value() && checked_cleanups == 1, "close dst");
		ove::Timer src(dummy_cb, nullptr, 60, false);
		dst = std::move(src);
		check(legacy_cleanups == 0 && !src.valid() && dst.valid() &&
			      dst.period() == std::chrono::milliseconds{60} && dst.start(),
		      "move assign over closed owner skips destroy");
	}
	check(legacy_cleanups == 1 && checked_cleanups == 1 && live_count() == 0, "adopted dtor");

	reset_state();
	{
		ove::Timer dst(dummy_cb, nullptr, 10, false);
		ove::Timer src(dummy_cb, nullptr, 20, false);
		dst = std::move(src);
		check(legacy_cleanups == 1 && live_count() == 1, "move assign over live destroys");
		check(dst.close().has_value() && checked_cleanups == 1, "close replaced owner");
	}
	check(legacy_cleanups == 1 && live_count() == 0, "dtor inert after close");
#endif
}
} // namespace

#ifdef CONFIG_OVE_ZERO_HEAP
extern "C" int ove_timer_init(ove_timer_t *out, ove_timer_storage_t *st, ove_timer_fn cb, void *,
			      uint32_t ms, int)
{
	if (!out || !st || !cb)
		reject("init args");
	++created;
	for (auto &s : slots)
		if (!s.live) {
			s = {reinterpret_cast<ove_timer_t>(st), uint64_t(ms) * 1000000ULL, true};
			*out = s.handle;
			return OVE_OK;
		}
	reject("no slot");
}
extern "C" void ove_timer_deinit(ove_timer_t t)
{
	Slot *s = find_live(t);
	++legacy_cleanups;
	*s = {};
}
extern "C" int ove_timer_deinit_checked(ove_timer_t t)
{
	Slot *s = find_live(t);
	++checked_cleanups;
	if (refuse_checked)
		return OVE_ERR_BUSY;
	*s = {};
	return OVE_OK;
}
#else
extern "C" int ove_timer_create(ove_timer_t *out, ove_timer_fn cb, void *, uint32_t ms, int)
{
	if (!out || !cb)
		reject("create args");
	++created;
	for (unsigned i = 0; i < 2; ++i)
		if (!slots[i].live) {
			slots[i] = {reinterpret_cast<ove_timer_t>(&heap_tokens[i]),
				    uint64_t(ms) * 1000000ULL, true};
			*out = slots[i].handle;
			return OVE_OK;
		}
	reject("no slot");
}
extern "C" void ove_timer_destroy(ove_timer_t t)
{
	Slot *s = find_live(t);
	++legacy_cleanups;
	*s = {};
}
extern "C" int ove_timer_destroy_checked(ove_timer_t t)
{
	Slot *s = find_live(t);
	++checked_cleanups;
	if (refuse_checked)
		return OVE_ERR_BUSY;
	*s = {};
	return OVE_OK;
}
#endif

extern "C" int ove_timer_start(ove_timer_t t)
{
	(void)find_live(t);
	++op_calls;
	return OVE_OK;
}
extern "C" int ove_timer_stop(ove_timer_t t)
{
	(void)find_live(t);
	++op_calls;
	return OVE_OK;
}
extern "C" int ove_timer_reset(ove_timer_t t)
{
	(void)find_live(t);
	++op_calls;
	return OVE_OK;
}
extern "C" uint64_t ove_timer_get_period_ns(ove_timer_t t)
{
	Slot *s = find_live(t);
	++op_calls;
	return s->period_ns;
}

int main(int argc, char **argv)
{
	if (argc != 2)
		return 2;
	if (std::strcmp(argv[1], "close_refusal_retry") == 0)
		case_close_refusal_retry();
	else if (std::strcmp(argv[1], "legacy_dtor_and_move") == 0)
		case_legacy_dtor_and_move();
	else
		return 2;
	std::printf("%s: failures=%u\n", argv[1], failures);
	return failures ? 1 : 0;
}

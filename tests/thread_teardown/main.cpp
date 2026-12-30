// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later
#include <ove/error.hpp>
#include <ove/thread.hpp>
#include <cstdlib>
#include <cstring>
#include <utility>

static void worker(void *)
{
}

#ifndef CONFIG_OVE_ZERO_HEAP
struct alignas(128) Capture {
	int *drops;
	explicit Capture(int &count) : drops(&count)
	{
	}
	Capture(Capture &&other) : drops(std::exchange(other.drops, nullptr))
	{
	}
	~Capture()
	{
		if (drops)
			++*drops;
	}
	void operator()(ove::stop_token)
	{
		std::abort();
	}
};

static int capture()
{
	int drops = 0;
	{
		ove::Thread<1024> t{ove::defer_init};
		auto rc = t.start(Capture{drops}, OVE_PRIO_NORMAL, "capture");
		if (std::getenv("REFUSE"))
			return rc || rc.error() != ove::Error::WouldBlock || t.valid() ||
			       drops != 1;
		if (!rc)
			return 1;
		auto moved = std::move(t);
		if (t.valid() || !moved.valid() || drops)
			return 1;
	}
	return drops != 1;
}
#endif

int main(int argc, char **argv)
{
#ifndef CONFIG_OVE_ZERO_HEAP
	if (!std::strcmp(argv[1], "capture"))
		return capture();
#endif
	ove::Thread<1024> t(worker, nullptr, OVE_PRIO_NORMAL, "one");
	if (!std::strcmp(argv[1], "join")) {
		t.join();
		return t.valid();
	}
#ifndef CONFIG_OVE_ZERO_HEAP
	if (!std::strcmp(argv[1], "move")) {
		ove::Thread<1024> other(worker, nullptr, OVE_PRIO_NORMAL, "two");
		auto replacement = other.handle();
		t = std::move(other);
		return other.valid() || t.handle() != replacement;
	}
#endif
	return 0;
}

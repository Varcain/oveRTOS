// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later
#include <ove/error.hpp>
#include <ove/thread.hpp>
#include <cstring>

static void worker(void *)
{
}

int main(int argc, char **argv)
{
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

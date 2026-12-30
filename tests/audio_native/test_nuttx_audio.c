/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <nuttx/audio/audio.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "ove/audio.h"

static int failures;
#define CHECK(cond)                                                                              \
	do {                                                                                     \
		if (!(cond)) {                                                                   \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
			failures++;                                                              \
		}                                                                                \
	} while (0)

static int inject_add_fail;

static int test_add_node_n(struct ove_audio_graph *g, const struct ove_audio_node_ops *ops,
			   void *ctx, const char *name, size_t len, enum ove_audio_node_type type)
{
	if (inject_add_fail) {
		inject_add_fail = 0;
		return OVE_ERR_IO;
	}
	return ove_audio_graph_add_node_n(g, ops, ctx, name, len, type);
}

/* Only the included backend uses these doubles. The admission race still
 * uses real pthreads and its graph starts always fail at the first open. */
enum startup_step {
	OPEN_REC = 1,
	OPEN_PLAY,
	RESERVE_REC,
	RESERVE_PLAY,
	CONFIGURE_REC,
	CONFIGURE_PLAY,
	OPEN_QUEUE,
	REGISTER_REC,
	REGISTER_PLAY,
	INIT_ATTR,
	SET_STACK,
	SET_PRIORITY,
	SET_POLICY,
	SET_INHERIT,
	CREATE_THREAD,
	SUCCESS
};

enum { REC_FD = 10, PLAY_FD, QUEUE_FD };
static int fail_at, calls;
static unsigned int held;
static int named, quit_sent, unlinked;

static int attempt(enum startup_step step)
{
	++calls;
	CHECK(calls == (int)step);
	if (calls == fail_at)
		return EINVAL;
	held |= 1u << step;
	return 0;
}

static int drop(enum startup_step step)
{
	CHECK(held & (1u << step));
	held &= ~(1u << step);
	return 0;
}

static int test_nuttx_open(const char *path, int flags)
{
	if (!fail_at)
		return -1;
	bool rec = flags == O_RDONLY;
	CHECK(strcmp(path, rec ? "/dev/audio/pcm1" : "/dev/audio/pcm0") == 0);
	if (attempt(rec ? OPEN_REC : OPEN_PLAY))
		return -1;
	return rec ? REC_FD : PLAY_FD;
}

static int test_ioctl(int fd, unsigned long request, unsigned long arg)
{
	bool rec = fd == REC_FD;
	CHECK(rec || fd == PLAY_FD);
	switch (request) {
	case AUDIOIOC_RESERVE:
		return -attempt(rec ? RESERVE_REC : RESERVE_PLAY);
	case AUDIOIOC_CONFIGURE:
		return -attempt(rec ? CONFIGURE_REC : CONFIGURE_PLAY);
	case AUDIOIOC_REGISTERMQ:
		CHECK(arg == QUEUE_FD);
		return -attempt(rec ? REGISTER_REC : REGISTER_PLAY);
	case AUDIOIOC_UNREGISTERMQ:
		CHECK(held & (1u << OPEN_QUEUE));
		return drop(rec ? REGISTER_REC : REGISTER_PLAY);
	case AUDIOIOC_RELEASE:
		CHECK(held & (1u << (rec ? OPEN_REC : OPEN_PLAY)));
		return drop(rec ? RESERVE_REC : RESERVE_PLAY);
	default:
		CHECK(0);
		return -1;
	}
}

static mqd_t test_mq_open(int flags, const struct mq_attr *attr)
{
	CHECK(flags & O_CREAT);
	CHECK(attr->mq_msgsize == sizeof(struct audio_msg_s));
	if (attempt(OPEN_QUEUE)) {
		CHECK(flags & O_EXCL);
		errno = EEXIST;
		return (mqd_t)-1;
	}
	return QUEUE_FD;
}

static int test_mq_close(mqd_t mq)
{
	CHECK(mq == QUEUE_FD);
	return drop(OPEN_QUEUE);
}

static int test_setting(enum startup_step step, int valid)
{
	CHECK(valid);
	return attempt(step);
}

static int test_create(pthread_t *tid, pthread_attr_t *attr)
{
	CHECK(attr && (held & (1u << INIT_ATTR)));
	*tid = 1;
	return attempt(CREATE_THREAD);
}

#define ove_audio_graph_add_node_n test_add_node_n
#define open test_nuttx_open
#define close(fd) drop((fd) == REC_FD ? OPEN_REC : OPEN_PLAY)
#define ioctl test_ioctl
#define mq_open(name, flags, mode, attr) test_mq_open(flags, attr)
#define mq_close test_mq_close
#define mq_unlink(name) unlinked++
#define mq_send(mq, msg, len, prio) quit_sent++
#define pthread_attr_init(attr) attempt(INIT_ATTR)
#define pthread_attr_setstacksize(attr, bytes) test_setting(SET_STACK, (bytes) == 4104)
#define pthread_attr_setschedparam(attr, param) \
	test_setting(SET_PRIORITY, (param)->sched_priority == 52)
#define pthread_attr_setschedpolicy(attr, policy) test_setting(SET_POLICY, (policy) == SCHED_FIFO)
#define pthread_attr_setinheritsched(attr, mode) \
	test_setting(SET_INHERIT, (mode) == PTHREAD_EXPLICIT_SCHED)
#define pthread_attr_destroy(attr) drop(INIT_ATTR)
#define pthread_create(tid, attr, fn, ctx) ((void)(fn), test_create(tid, attr))
#define pthread_setname_np(tid, name) named++
#define pthread_join(tid, result) drop(CREATE_THREAD)
#include "nuttx_audio.c"
#undef pthread_join
#undef pthread_setname_np
#undef pthread_create
#undef pthread_attr_destroy
#undef pthread_attr_setinheritsched
#undef pthread_attr_setschedpolicy
#undef pthread_attr_setschedparam
#undef pthread_attr_setstacksize
#undef pthread_attr_init
#undef mq_send
#undef mq_unlink
#undef mq_close
#undef mq_open
#undef ioctl
#undef close
#undef open
#undef ove_audio_graph_add_node_n

static unsigned int driver_src_rate(void)
{
	return g_source_ctx.fmt.sample_rate;
}

static unsigned int driver_sink_rate(void)
{
	return g_sink_ctx.fmt.sample_rate;
}

static struct ove_audio_graph *driver_sink_graph(void)
{
	return g_sink_ctx.graph;
}

#include "admission_common.h"

static void test_nuttx_defaults(void)
{
	struct ove_audio_graph a;
	struct ove_audio_device_cfg cfg = base_cfg;
	cfg.num_buffers = MAX_NUM_BUFFERS + 8u;

	CHECK(ove_audio_graph_init(&a, 128) == OVE_OK);
	CHECK(ove_audio_device_sink(&a, &cfg, "sink") == 0);
	CHECK(g_sink_ctx.num_buffers == MAX_NUM_BUFFERS);
	CHECK(g_sink_ctx.thread_priority == 200 && g_sink_ctx.thread_stack_size == 4096);
	CHECK(g_sink_ctx.record_fd == -1 && g_sink_ctx.play_fd == -1);
	CHECK(g_sink_ctx.audio_mq == (mqd_t)-1);
	ove_audio_graph_deinit(&a);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);
}

static void check_worker(unsigned int priority, unsigned int native)
{
	struct ove_audio_graph g;
	struct ove_audio_device_cfg cfg = base_cfg;
	cfg.thread_priority = priority;
	cfg.thread_stack_size = 4097;
	CHECK(ove_audio_graph_init(&g, 128) == OVE_OK);
	CHECK(ove_audio_device_sink(&g, &cfg, "sink") == 0);
	CHECK(g_sink_ctx.thread_priority == native);
	CHECK(g_sink_ctx.thread_stack_size == 4104);
	ove_audio_graph_deinit(&g);
}

static void check_released(struct ove_audio_graph *g)
{
	const unsigned int resources = (1u << OPEN_REC) | (1u << OPEN_PLAY) | (1u << RESERVE_REC) |
				       (1u << RESERVE_PLAY) | (1u << OPEN_QUEUE) |
				       (1u << REGISTER_REC) | (1u << REGISTER_PLAY) |
				       (1u << INIT_ATTR) | (1u << CREATE_THREAD);
	CHECK(!(held & resources));
	CHECK(unlinked == (fail_at > OPEN_QUEUE));
	CHECK(named == (fail_at == SUCCESS));
	CHECK(quit_sent == (fail_at == SUCCESS));
	CHECK(!g_sink_ctx.running && !g_sink_ctx.thread_started);
	CHECK(!g_sink_ctx.rec_mq_registered && !g_sink_ctx.play_mq_registered);
	CHECK(g_sink_ctx.record_fd == -1 && g_sink_ctx.play_fd == -1);
	CHECK(g_sink_ctx.audio_mq == (mqd_t)-1);
	CHECK(g->state == OVE_AUDIO_GRAPH_READY && ove_audio_owner == g);
}

static void test_start_failure(int step)
{
	struct ove_audio_graph g;
	struct ove_audio_device_cfg cfg = base_cfg;
	static int16_t samples[128];
	cfg.thread_priority = 1;
	cfg.thread_stack_size = 4097;
	CHECK(ove_audio_graph_init(&g, 128) == OVE_OK);
	CHECK(ove_audio_device_source(&g, &base_cfg, "src") == 0);
	CHECK(ove_audio_device_sink(&g, &cfg, "sink") == 1);
	CHECK(ove_audio_graph_connect(&g, 0, 1) == OVE_OK);
	CHECK(ove_audio_graph_set_buf_storage(&g, samples, sizeof(samples)) == OVE_OK);
	CHECK(ove_audio_graph_build(&g) == OVE_OK);

	fail_at = step;
	calls = held = named = unlinked = quit_sent = 0;
	int rc = ove_audio_graph_start(&g);
	CHECK(rc != OVE_OK);
	if (step == CREATE_THREAD)
		CHECK(rc == OVE_ERR_NO_MEMORY);
	CHECK(calls == step);
	check_released(&g);
	if (rc == OVE_OK)
		CHECK(ove_audio_graph_stop(&g) == OVE_OK);

	fail_at = SUCCESS;
	calls = held = named = unlinked = quit_sent = 0;
	CHECK(ove_audio_graph_start(&g) == OVE_OK);
	CHECK(calls == CREATE_THREAD && named == 1);
	CHECK(g_sink_ctx.running && g_sink_ctx.thread_started);
	CHECK(ove_audio_graph_stop(&g) == OVE_OK);
	check_released(&g);
	ove_audio_graph_deinit(&g);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);
	CHECK(unlinked == 1 && quit_sent == 1);
	fail_at = 0;
}

int main(void)
{
	test_invalid_worker();
	check_worker(1, 52);
	check_worker(31, 240);
	test_nuttx_defaults();
	run_common_admission_tests();
	for (int step = OPEN_REC; step < SUCCESS; ++step) {
		int before = failures;
		test_start_failure(step);
		if (before != failures)
			fprintf(stderr, "startup failure at step %d was mishandled\n", step);
	}
	return failures != 0;
}

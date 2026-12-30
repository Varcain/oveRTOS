/* SPDX-License-Identifier: GPL-3.0-or-later */

#include <ove/ove.h>
#include <zephyr/kernel.h>
#include <stdlib.h>

static const ove_sockaddr_t addr = {.family = OVE_AF_INET, .port = 37429, .addr = {127, 0, 0, 1}};
static ove_socket_storage_t a, b, c;
static ove_socket_t server, peer, client;
static int failures;

#define OK(expr)                                            \
	do {                                                \
		if ((expr) != 0) {                          \
			printk("FAIL line %d\n", __LINE__); \
			exit(2);                            \
		}                                           \
	} while (0)

static struct k_thread sender;
K_THREAD_STACK_DEFINE(stack, 4096);
static struct k_thread readers[2];
K_THREAD_STACK_ARRAY_DEFINE(reader_stacks, 2, 4096);
static K_SEM_DEFINE(started, 0, 2);

static void read_eof(void *result, void *unused, void *unused2)
{
	char byte;
	k_sem_give(&started);
	*(int *)result = ove_socket_recv(client, &byte, 1, NULL, OVE_WAIT_FOREVER);
}

static void wake(void *tcp, void *unused, void *unused2)
{
	if (tcp)
		OK(ove_socket_connect(peer, &addr, OVE_WAIT_FOREVER));
	else
		OK(ove_socket_sendto(peer, "x", 1, NULL, &addr));
}

static int64_t later(int tcp)
{
	k_thread_create(&sender, stack, K_THREAD_STACK_SIZEOF(stack), wake, (void *)(intptr_t)tcp,
			NULL, NULL, 5, 0, K_MSEC(80));
	return k_uptime_get();
}

static void check(const char *test, int rc, int expected, int64_t start, int low, int high)
{
	int dt = (int)(k_uptime_get() - start);
	int fail = rc != expected || dt < low || dt > high;
	printk("%s %s rc=%d dt=%d\n", test, fail ? "FAIL" : "PASS", rc, dt);
	failures += fail;
}

int main(void)
{
	char buf[16];
	ove_sockaddr_t src;
	OK(ove_socket_open(&server, &a, OVE_AF_INET, OVE_SOCK_DGRAM));
	OK(ove_socket_bind(server, &addr));
	OK(ove_socket_open(&peer, &b, OVE_AF_INET, OVE_SOCK_DGRAM));
	const uint64_t waits[] = {0, 1, 999, 25000000, OVE_WAIT_FOREVER};
	for (size_t i = 0; i < ARRAY_SIZE(waits); i++) {
		int64_t start = later(0);
		int rc = ove_socket_recvfrom(server, buf, sizeof(buf), NULL, &src, waits[i]);
		if (waits[i] == OVE_WAIT_FOREVER)
			check("udp forever", rc, OVE_OK, start, 79, 100);
		else
			check("udp", rc, OVE_ERR_TIMEOUT, start, waits[i] / 1000000,
			      waits[i] ? 36 : 0);
		OK(k_thread_join(&sender, K_MSEC(200)));
		if (rc != OVE_OK)
			OK(ove_socket_recvfrom(server, buf, sizeof(buf), NULL, NULL,
					       OVE_WAIT_FOREVER));
	}
	OK(ove_socket_set_nonblock(server, 1));
	int64_t start = k_uptime_get();
	int rc = ove_socket_recvfrom(server, buf, sizeof(buf), NULL, NULL, OVE_WAIT_FOREVER);
	check("udp nonblock", rc, OVE_ERR_TIMEOUT, start, 0, 0);
	ove_socket_close(server);
	ove_socket_close(peer);

	OK(ove_socket_open(&server, &a, OVE_AF_INET, OVE_SOCK_STREAM));
	start = k_uptime_get();
	rc = ove_socket_recv(server, buf, sizeof(buf), NULL, 0);
	check("unconnected", rc, OVE_ERR_NET_CLOSED, start, 0, 0);
	OK(ove_socket_bind(server, &addr));
	OK(ove_socket_listen(server, 4));
	OK(ove_socket_open(&peer, &b, OVE_AF_INET, OVE_SOCK_STREAM));
	start = later(1);
	rc = ove_socket_accept(server, &client, &c, 25000000);
	check("accept", rc, OVE_ERR_TIMEOUT, start, 25, 36);
	OK(k_thread_join(&sender, K_MSEC(200)));
	if (rc != OVE_OK)
		OK(ove_socket_accept(server, &client, &c, OVE_WAIT_FOREVER));
	start = k_uptime_get();
	rc = ove_socket_recv(client, buf, sizeof(buf), NULL, 25000000);
	check("recv", rc, OVE_ERR_TIMEOUT, start, 25, 36);
	OK(ove_socket_send(peer, "x", 1, NULL));
	OK(ove_socket_recv(client, buf, sizeof(buf), NULL, OVE_WAIT_FOREVER));

	int results[2] = {0};
	for (size_t i = 0; i < ARRAY_SIZE(readers); i++) {
		k_thread_create(&readers[i], reader_stacks[i],
				K_THREAD_STACK_SIZEOF(reader_stacks[i]), read_eof, &results[i],
				NULL, NULL, 5, 0, K_NO_WAIT);
		OK(k_sem_take(&started, K_MSEC(100)));
	}
	k_msleep(10); /* Let both readers park on the empty receive queue. */
	start = k_uptime_get();
	ove_socket_close(peer);
	for (size_t i = 0; i < ARRAY_SIZE(readers); i++) {
		OK(k_thread_join(&readers[i], K_TIMEOUT_ABS_MS(start + 350)));
		check("reader EOF", results[i], OVE_ERR_NET_CLOSED, start, 0, 350);
	}
	ove_socket_close(client);
	ove_socket_close(server);
	printk("total %d failures\n", failures);
	exit(failures != 0);
}

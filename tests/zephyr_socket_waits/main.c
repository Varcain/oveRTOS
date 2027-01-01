/* SPDX-License-Identifier: GPL-3.0-or-later */

#include <ove/ove.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/dns_resolve.h>
#include <zephyr/net/net_if.h>
#include <zephyr/sys/fdtable.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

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

static ove_netif_t other;
static const ove_netif_config_t first = {.use_dhcp = 1, .dns.addr = {127, 0, 0, 1}};
static const ove_netif_config_t second = {.use_dhcp = 1, .dns.addr = {127, 0, 0, 2}};
static bool reenter;
static K_SEM_DEFINE(resume_lookup, 0, 1);

struct net_if *test_get_default(void)
{
	if (reenter) {
		reenter = false;
		int64_t start = k_uptime_get();
		check("recursive setup", ove_netif_up(other, &second), OVE_ERR_BUSY, start, 0, 0);
		check("recursive set", ove_netif_set_addr(other, NULL, NULL, &second.dns),
		      OVE_ERR_BUSY, start, 0, 0);
	}
	return net_if_get_default();
}

int test_resolve_name(struct dns_resolve_context *ctx, const char *query, enum dns_query_type type,
		      uint16_t *id, dns_resolve_cb_t cb, void *data, int32_t timeout)
{
	k_sem_give(&started);
	OK(k_sem_take(&resume_lookup, K_MSEC(100)));
	return -EIO;
}

static void lookup(void *unused, void *unused2, void *unused3)
{
	ove_sockaddr_t result;
	OK(ove_dns_resolve("test.invalid", &result, OVE_MS(50)) != OVE_ERR_NET_DNS_FAIL);
}

static void check_server(const char *test, const ove_netif_config_t *cfg)
{
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	int count = 0;
	bool matches = false;
	ARRAY_FOR_EACH(ctx->servers, i)
	{
		struct dns_server *s = &ctx->servers[i];
		if (s->dns_server.sa_family == NET_AF_INET && s->sock >= 0) {
			count++;
			matches = !memcmp(&net_sin(&s->dns_server)->sin_addr, cfg->dns.addr, 4);
		}
	}
	check(test, ctx->state == DNS_RESOLVE_CONTEXT_ACTIVE && matches ? count : -1, 1,
	      k_uptime_get(), 0, 0);
}

static void test_setup(void)
{
	ove_netif_storage_t storage[2];
	ove_netif_t iface;
	OK(ove_netif_init(&iface, &storage[0]));
	OK(ove_netif_init(&other, &storage[1]));
	reenter = true;
	OK(ove_netif_up(iface, &first));
	check_server("first server", &first);

	k_thread_create(&sender, stack, K_THREAD_STACK_SIZEOF(stack), lookup, NULL, NULL, NULL, 5,
			0, K_NO_WAIT);
	OK(k_sem_take(&started, K_MSEC(100)));
	int64_t start = k_uptime_get();
	check("setup during lookup", ove_netif_up(other, &second), OVE_ERR_BUSY, start, 0, 0);
	check_server("busy preserves server", &first);
	k_sem_give(&resume_lookup);
	OK(k_thread_join(&sender, K_MSEC(100)));
	OK(ove_netif_up(other, &second));
	check_server("replace server", &second);

	/* Leave no descriptor for the resolver's UDP socket. */
	OK(dns_resolve_close(dns_resolve_get_default()));
	int fds[128], n = 0;
	while (n < ARRAY_SIZE(fds) && (fds[n] = zvfs_reserve_fd()) >= 0)
		n++;
	OK(n == ARRAY_SIZE(fds));
	start = k_uptime_get();
	check("DNS allocation failure", ove_netif_up(iface, &first), OVE_ERR_NET_DNS_FAIL, start, 0,
	      10);
	while (n)
		zvfs_free_fd(fds[--n]);
	OK(ove_netif_up(iface, &first));
	check_server("identical retry", &first);
	ove_netif_deinit(other);
	ove_netif_deinit(iface);
}

static void check_ipv4(const char *test, ove_netif_t iface, const ove_netif_config_t *cfg)
{
	ove_sockaddr_t ip, gw, mask;
	OK(ove_netif_get_addr(iface, &ip, NULL, NULL));
	OK(ove_netif_get_addr(iface, NULL, &gw, NULL));
	OK(ove_netif_get_addr(iface, NULL, NULL, &mask));
	bool matches = ip.family == OVE_AF_INET && gw.family == OVE_AF_INET &&
		       mask.family == OVE_AF_INET && !memcmp(ip.addr, cfg->static_ip.addr, 4) &&
		       !memcmp(gw.addr, cfg->gateway.addr, 4) &&
		       !memcmp(mask.addr, cfg->netmask.addr, 4);

	struct net_if *native = net_if_get_default();
	net_if_lock(native);
	struct net_if_ipv4 *v4 = native->config.ip.ipv4;
	int count = 0;
	ARRAY_FOR_EACH(v4->unicast, i)
	{
		struct net_if_addr_ipv4 *slot = &v4->unicast[i];
		if (!slot->ipv4.is_used)
			continue;
		count++;
		matches = matches && slot->ipv4.is_added &&
			  !memcmp(&slot->ipv4.address.in_addr, ip.addr, 4) &&
			  !memcmp(&slot->netmask, mask.addr, 4);
	}
	matches = matches && !memcmp(&v4->gw, gw.addr, 4);
	net_if_unlock(native);
	check(test, matches ? count : -1, 1, k_uptime_get(), 0, 0);
}

static void test_ipv4(void)
{
	ove_netif_storage_t storage;
	ove_netif_t iface;
	OK(ove_netif_init(&iface, &storage));
	struct net_if *native = net_if_get_default();
	struct net_in_addr loopback = NET_INADDR_LOOPBACK_INIT;
	struct net_if_addr *lo = net_if_ipv4_addr_lookup(&loopback, NULL);
	OK(!lo);
	/* TCP may still hold the loopback address in TIME_WAIT. */
	if (atomic_get(&lo->atomic_ref) > 1)
		k_msleep(CONFIG_NET_TCP_TIME_WAIT_DELAY + 100);
	OK(!net_if_ipv4_addr_rm(native, &loopback));

	ove_netif_config_t cfg = {.static_ip.addr = {192, 0, 2, 2},
				  .gateway.addr = {192, 0, 2, 1},
				  .netmask.addr = {255, 255, 255, 248}};
	check("mask without address", ove_netif_set_addr(iface, NULL, &cfg.netmask, NULL),
	      OVE_ERR_NET_ADDR_NOT_AVAILABLE, k_uptime_get(), 0, 0);
	OK(ove_netif_up(iface, &cfg));
	check_ipv4("setup /29", iface, &cfg);
	cfg.netmask.addr[3] = 252;
	OK(ove_netif_set_addr(iface, NULL, &cfg.netmask, NULL));
	check_ipv4("mask /30", iface, &cfg);
	cfg.netmask.addr[3] = 248;
	OK(ove_netif_set_addr(iface, NULL, &cfg.netmask, NULL));
	check_ipv4("restore /29", iface, &cfg);
	cfg.static_ip.addr[3] = 3;
	OK(ove_netif_set_addr(iface, &cfg.static_ip, NULL, NULL));
	check_ipv4("IP only", iface, &cfg);
	OK(ove_netif_set_addr(iface, &cfg.static_ip, NULL, NULL));
	check_ipv4("same IP", iface, &cfg);
	cfg.gateway.addr[3] = 6;
	OK(ove_netif_set_addr(iface, NULL, NULL, &cfg.gateway));
	check_ipv4("gateway only", iface, &cfg);
	OK(ove_netif_set_addr(iface, NULL, NULL, NULL));
	check_ipv4("all omitted", iface, &cfg);

	struct net_in_addr alias = {{{192, 0, 2, 5}}};
	OK(!net_if_ipv4_addr_add(native, &alias, NET_ADDR_MANUAL, 0));
	ove_sockaddr_t mask = {.addr = {255, 255, 255, 252}};
	check("ambiguous mask", ove_netif_set_addr(iface, NULL, &mask, NULL), OVE_ERR_BUSY,
	      k_uptime_get(), 0, 0);
	OK(!net_if_ipv4_addr_rm(native, &alias));
	check_ipv4("alias preserved primary", iface, &cfg);

	struct net_in_addr old;
	memcpy(&old, cfg.static_ip.addr, 4);
	cfg.static_ip.addr[3] = 2;
	OK(ove_netif_up(iface, &cfg));
	check_ipv4("repeated setup", iface, &cfg);
	if (net_if_ipv4_addr_lookup(&old, NULL))
		OK(!net_if_ipv4_addr_rm(native, &old));

	memcpy(&old, cfg.static_ip.addr, 4);
	struct net_if_addr *held = net_if_addr_ref(native, NET_AF_INET, &old);
	OK(!held);
	ove_sockaddr_t next = {.addr = {192, 0, 2, 4}};
	for (int i = 0; i < 2; i++) {
		int rc = ove_netif_set_addr(iface, &next, NULL, &first.dns);
		check("held IP", rc, OVE_ERR_BUSY, k_uptime_get(), 0, 0);
		check_ipv4("held unchanged", iface, &cfg);
		if (!held->is_added || atomic_get(&held->atomic_ref) != 2) {
			check("lost reference", 0, 1, k_uptime_get(), 0, 0);
			ove_netif_deinit(iface);
			return;
		}
	}
	OK(net_if_addr_unref(native, NET_AF_INET, &old, NULL) != 1);
	cfg.static_ip = next;
	OK(ove_netif_set_addr(iface, &cfg.static_ip, NULL, NULL));
	check_ipv4("released retry", iface, &cfg);
	ove_netif_deinit(iface);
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
	test_setup();
	test_ipv4();
	printk("total %d failures\n", failures);
	exit(failures != 0);
}

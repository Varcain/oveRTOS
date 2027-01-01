/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/*
 * Zephyr networking backend.
 *
 * Wraps the Zephyr BSD socket API (zsock_socket, zsock_connect, etc.)
 * to implement the oveRTOS socket interface.
 */

#include "ove/ove.h"
#include "ove_backend_common.h"
#include "ove_net_dgram.h"
#include "ove_netif_internal.h"

#include <zephyr/net/socket.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/dns_resolve.h>
#include <zephyr/sys/fdtable.h>
#include <errno.h>
#include <string.h>

/* ---------- helpers ---------- */

static int zephyr_errno_to_ove(int err)
{
	switch (err) {
	case ENOTCONN:
	case EPIPE:
		return OVE_ERR_NET_CLOSED;
	case ECONNREFUSED:
		return OVE_ERR_NET_REFUSED;
	case ENETUNREACH: /* fall through */
	case EHOSTUNREACH:
		return OVE_ERR_NET_UNREACHABLE;
	case ETIMEDOUT:
		return OVE_ERR_TIMEOUT;
	case EADDRINUSE:
		return OVE_ERR_NET_ADDR_IN_USE;
	case EADDRNOTAVAIL:
		return OVE_ERR_NET_ADDR_NOT_AVAILABLE;
	/*
	 * Zephyr's native IPv4 bind path returns ENOENT when the requested
	 * unicast address is absent from every interface.
	 */
	case ENOENT:
		return OVE_ERR_NET_ADDR_NOT_AVAILABLE;
	case ECONNRESET:
		return OVE_ERR_NET_RESET;
	case ECONNABORTED:
		return OVE_ERR_NET_RESET;
	case EAGAIN: /* would-block on a non-blocking socket */
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
	case EWOULDBLOCK:
#endif
		return OVE_ERR_TIMEOUT;
	default:
		return OVE_ERR_NOT_SUPPORTED;
	}
}

static void sockaddr_to_zephyr(const ove_sockaddr_t *ove, struct sockaddr_in *sin)
{
	memset(sin, 0, sizeof(*sin));
	sin->sin_family = AF_INET;
	sin->sin_port = htons(ove->port);
	memcpy(&sin->sin_addr, ove->addr, 4);
}

static void zephyr_to_sockaddr(const struct sockaddr_in *sin, ove_sockaddr_t *ove)
{
	memset(ove, 0, sizeof(*ove));
	ove->family = OVE_AF_INET;
	ove->port = ntohs(sin->sin_port);
	memcpy(ove->addr, &sin->sin_addr, 4);
}

/* ---------- Network interface ---------- */

int ove_netif_init(ove_netif_t *netif, ove_netif_storage_t *storage)
{
	int ret = ove_check_param(netif);
	if (ret)
		return ret;
	if (!storage)
		return OVE_ERR_INVALID_PARAM;
	struct ove_netif *n = (struct ove_netif *)storage;
	n->initialized = 1;
	*netif = n;
	return OVE_OK;
}

void ove_netif_deinit(ove_netif_t netif)
{
	if (netif)
		netif->initialized = 0;
}

/* Serialize address changes, resolver setup and lookup. Zephyr mutexes are
 * recursive, so also reject reentry from synchronous notifications. */
static K_MUTEX_DEFINE(s_dns_mutex);
static bool s_dns_active;

static bool dns_enter(k_timeout_t wait)
{
	if (k_mutex_lock(&s_dns_mutex, wait))
		return false;
	if (s_dns_active) {
		k_mutex_unlock(&s_dns_mutex);
		return false;
	}
	s_dns_active = true;
	return true;
}

static void dns_leave(void)
{
	s_dns_active = false;
	k_mutex_unlock(&s_dns_mutex);
}

/* Zephyr 4.4 can leave an address in an inactive slot after socket
 * allocation or dispatcher registration fails. Reconfigure treats a
 * matching address as success even when the resolver is inactive. */
static int dns_clear_inactive(struct dns_resolve_context *ctx)
{
	int rc = 0;
	k_mutex_lock(&ctx->lock, K_FOREVER);
	ARRAY_FOR_EACH(ctx->servers, i)
	{
		if (ctx->state != DNS_RESOLVE_CONTEXT_INACTIVE) {
			rc = -EBUSY;
			break;
		}
		struct dns_server *server = &ctx->servers[i];
		if (!server->dns_server.sa_family)
			continue;
		if (server->sock < 0) {
			/* Native removal skips slots without a socket. */
			server->dns_server.sa_family = 0;
			continue;
		}
		struct net_sockaddr addr = server->dns_server;
		const struct net_sockaddr *servers[] = {&addr, NULL};
		/* Zephyr 4.4 skips index zero, a negative index matches any. */
		int interfaces[] = {-1};
		k_mutex_unlock(&ctx->lock);
		rc = dns_resolve_remove_server_addresses(ctx, servers, interfaces);
		k_mutex_lock(&ctx->lock, K_FOREVER);
		if (rc)
			break;
	}
	k_mutex_unlock(&ctx->lock);
	return rc;
}

static int configure_dns(const ove_sockaddr_t *dns)
{
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	if (!ctx)
		return OVE_ERR_NET_DNS_FAIL;

	struct net_sockaddr addr = {.sa_family = NET_AF_INET};
	memcpy(&net_sin(&addr)->sin_addr, dns->addr, 4);
	const struct net_sockaddr *servers[] = {&addr, NULL};
	int rc;
	if (!IS_ENABLED(CONFIG_DNS_RESOLVER_AUTO_INIT) &&
	    ctx->state == DNS_RESOLVE_CONTEXT_UNINITIALIZED) {
		rc = dns_resolve_init(ctx, NULL, servers);
	} else {
		/* Close to replace the server list. Reconfigure preserves the
		 * context lock and pending query timers across replacements. */
		rc = dns_resolve_close(ctx);
		if ((rc && rc != -ENOENT) || dns_clear_inactive(ctx))
			return OVE_ERR_NET_DNS_FAIL;
		rc = dns_resolve_reconfigure(ctx, NULL, servers, DNS_SOURCE_MANUAL);
	}
	if (rc) {
		(void)dns_clear_inactive(ctx);
		return OVE_ERR_NET_DNS_FAIL;
	}
	return OVE_OK;
}

/* Zephyr's mask helpers match by subnet. Only change a single, unambiguous
 * address, including when a native notification runs during replacement. */
static int single_ipv4(struct net_if_ipv4 *v4, struct net_if_addr_ipv4 **current)
{
	*current = NULL;
	ARRAY_FOR_EACH(v4->unicast, i)
	{
		struct net_if_addr *entry = &v4->unicast[i].ipv4;
		if (!entry->is_used)
			continue;
		if (*current || !entry->is_added || entry->address.family != NET_AF_INET ||
		    net_ipv4_is_ll_addr(&entry->address.in_addr))
			return OVE_ERR_BUSY;
		*current = &v4->unicast[i];
	}
	return OVE_OK;
}

/* Called with the interface locked. Conflict detection starts after Zephyr
 * drops its own lock, and the ACD timer can take these locks in reverse. */
static int add_ipv4(struct net_if *iface, const struct net_in_addr *addr,
		    struct net_if_addr_ipv4 **current)
{
	if (IS_ENABLED(CONFIG_NET_IPV4_ACD))
		net_if_unlock(iface);
	struct net_if_addr *added = net_if_ipv4_addr_add(iface, addr, NET_ADDR_MANUAL, 0);
	if (IS_ENABLED(CONFIG_NET_IPV4_ACD))
		net_if_lock(iface);

	struct net_if_ipv4 *v4;
	if (!added || net_if_config_ipv4_get(iface, &v4) < 0)
		return OVE_ERR_NET_ADDR_NOT_AVAILABLE;
	if (single_ipv4(v4, current) || !*current || &(*current)->ipv4 != added ||
	    !net_ipv4_addr_cmp(&added->address.in_addr, addr))
		return OVE_ERR_BUSY;
	return OVE_OK;
}

static int update_ipv4(struct net_if *iface, struct net_if_ipv4 *v4, const ove_sockaddr_t *ip,
		       const ove_sockaddr_t *netmask)
{
	struct net_if_addr_ipv4 *current;
	int rc = single_ipv4(v4, &current);
	if (rc)
		return rc;

	struct net_in_addr addr;
	if (ip) {
		memcpy(&addr, ip->addr, 4);
		if (net_ipv4_is_ll_addr(&addr))
			return OVE_ERR_NOT_SUPPORTED;
	}
	if (!current) {
		if (!ip)
			return OVE_ERR_NET_ADDR_NOT_AVAILABLE;
		rc = add_ipv4(iface, &addr, &current);
		if (rc)
			return rc;
	} else if (ip && !net_ipv4_addr_cmp(&current->ipv4.address.in_addr, &addr)) {
		if (atomic_get(&current->ipv4.atomic_ref) != 1 ||
		    current->ipv4.addr_state != NET_ADDR_PREFERRED)
			return OVE_ERR_BUSY;
		/* Removal also cancels ACD under the interface lock. */
		if (IS_ENABLED(CONFIG_NET_IPV4_ACD))
			return OVE_ERR_NOT_SUPPORTED;

		struct net_in_addr old = current->ipv4.address.in_addr;
		struct net_in_addr mask = current->netmask;
		if (!net_if_ipv4_addr_rm(iface, &old)) {
			/* A racing reference can leave the entry without its
			 * interface reference. Reclaim it before permitting retry. */
			if (!current->ipv4.is_added && add_ipv4(iface, &old, &current))
				return OVE_ERR_NET_ADDR_NOT_AVAILABLE;
			return OVE_ERR_BUSY;
		}
		/* A synchronous removal callback may have installed an address. */
		if (single_ipv4(v4, &current) || current)
			return OVE_ERR_BUSY;
		rc = add_ipv4(iface, &addr, &current);
		if (rc) {
			if (!single_ipv4(v4, &current) && !current &&
			    !add_ipv4(iface, &old, &current))
				current->netmask = mask;
			return rc;
		}
		current->netmask = mask;
	}
	if (netmask)
		memcpy(&current->netmask, netmask->addr, 4);
	return OVE_OK;
}

static int configure_ipv4(struct net_if *iface, const ove_sockaddr_t *ip,
			  const ove_sockaddr_t *netmask, const ove_sockaddr_t *gateway)
{
	struct net_if_ipv4 *v4;
	net_if_lock(iface);
	int rc = net_if_config_ipv4_get(iface, &v4) < 0 ? OVE_ERR_NOT_SUPPORTED : OVE_OK;
	if (!rc && (ip || netmask))
		rc = update_ipv4(iface, v4, ip, netmask);
	if (!rc && gateway) {
		struct net_in_addr gw;
		memcpy(&gw, gateway->addr, 4);
		net_if_ipv4_set_gw(iface, &gw);
	}
	net_if_unlock(iface);
	return rc;
}

static int configure_interface(const ove_netif_config_t *cfg)
{
	struct net_if *iface = net_if_get_default();
	if (!iface)
		return OVE_ERR_NOT_SUPPORTED;

	if (!cfg->use_dhcp) {
		int rc = configure_ipv4(iface, &cfg->static_ip, &cfg->netmask, &cfg->gateway);
		if (rc)
			return rc;
	}

	if (cfg->dns.addr[0] | cfg->dns.addr[1] | cfg->dns.addr[2] | cfg->dns.addr[3])
		return configure_dns(&cfg->dns);
	return OVE_OK;
}

int ove_netif_up(ove_netif_t netif, const ove_netif_config_t *cfg)
{
	if (!netif)
		return OVE_ERR_INVALID_PARAM;
	if (!cfg)
		return OVE_OK;

	if (!dns_enter(K_NO_WAIT))
		return OVE_ERR_BUSY;
	int rc = configure_interface(cfg);
	dns_leave();
	return rc;
}

void ove_netif_down(ove_netif_t netif)
{
	(void)netif;
}

int ove_netif_get_addr(ove_netif_t netif, ove_sockaddr_t *ip, ove_sockaddr_t *gateway,
		       ove_sockaddr_t *netmask)
{
	if (!netif)
		return OVE_ERR_INVALID_PARAM;
	return ove_netif_get_default_addr(ip, gateway, netmask);
}

int ove_netif_get_default_addr(ove_sockaddr_t *ip, ove_sockaddr_t *gateway, ove_sockaddr_t *netmask)
{
	struct net_if *iface = net_if_get_default();
	if (!iface)
		return OVE_ERR_NOT_SUPPORTED;

	/* Keep the borrowed unicast address stable across the recursive getters. */
	net_if_lock(iface);
	struct net_in_addr *unicast = NULL;
	if (ip || netmask)
		unicast = net_if_ipv4_get_global_addr(iface, NET_ADDR_PREFERRED);
	if (ip) {
		memset(ip, 0, sizeof(*ip));
		ip->family = OVE_AF_INET;
		if (unicast)
			memcpy(ip->addr, unicast, 4);
	}
	if (gateway) {
		memset(gateway, 0, sizeof(*gateway));
		gateway->family = OVE_AF_INET;
		/* Read the interface gateway set by net_if_ipv4_set_gw (in ove_netif_up /
		 * ove_netif_set_addr). net_if_ipv4_router_find_default() reads the ND/route
		 * router table, which set_gw does NOT populate — it read back 0.0.0.0 even
		 * though off-link routing (DNS/wget to the internet via the gw) worked. */
		struct net_in_addr gw = net_if_ipv4_get_gw(iface);
		memcpy(gateway->addr, &gw, 4);
	}
	if (netmask) {
		memset(netmask, 0, sizeof(*netmask));
		netmask->family = OVE_AF_INET;
		if (unicast) {
			struct net_in_addr nm = net_if_ipv4_get_netmask_by_addr(iface, unicast);
			memcpy(netmask->addr, &nm, 4);
		}
	}
	net_if_unlock(iface);

	return OVE_OK;
}

int ove_netif_set_addr(ove_netif_t netif, const ove_sockaddr_t *ip, const ove_sockaddr_t *netmask,
		       const ove_sockaddr_t *gateway)
{
	if (!netif)
		return OVE_ERR_INVALID_PARAM;
	if (!ip && !netmask && !gateway)
		return OVE_OK;
	if (!dns_enter(K_NO_WAIT))
		return OVE_ERR_BUSY;
	struct net_if *iface = net_if_get_default();
	int rc = iface ? configure_ipv4(iface, ip, netmask, gateway) : OVE_ERR_NOT_SUPPORTED;
	dns_leave();
	return rc;
}

int ove_netif_set_up(ove_netif_t netif, int up)
{
	if (!netif)
		return OVE_ERR_INVALID_PARAM;
	struct net_if *iface = net_if_get_default();
	if (!iface)
		return OVE_ERR_NOT_SUPPORTED;
	/* net_if_up/down return -EALREADY when the interface is already in the requested
	 * state; `ifconfig <ip>` issues SIOCSIFFLAGS(IFF_UP) on an already-up interface, so
	 * treat "already there" as success rather than failing the ioctl with EINVAL. */
	int rc = up ? net_if_up(iface) : net_if_down(iface);
	return (rc == 0 || rc == -EALREADY) ? OVE_OK : OVE_ERR_NOT_SUPPORTED;
}
int ove_netif_get_hwaddr(ove_netif_t netif, uint8_t mac[6])
{
	if (!netif)
		return OVE_ERR_INVALID_PARAM;
	struct net_if *iface = net_if_get_default();
	if (!iface)
		return OVE_ERR_NOT_SUPPORTED;
	struct net_linkaddr *ll = net_if_get_link_addr(iface);
	if (!ll || ll->len < 6)
		return OVE_ERR_NOT_SUPPORTED;
	memcpy(mac, ll->addr, 6);
	return OVE_OK;
}
int ove_netif_get_flags(ove_netif_t netif, unsigned *flags)
{
	if (!netif || !flags)
		return OVE_ERR_INVALID_PARAM;
	struct net_if *iface = net_if_get_default();
	if (!iface)
		return OVE_ERR_NOT_SUPPORTED;
	unsigned f = 0;
	if (net_if_flag_is_set(iface, NET_IF_UP))
		f |= OVE_NETIF_FLAG_UP;
	if (net_if_flag_is_set(iface, NET_IF_RUNNING))
		f |= OVE_NETIF_FLAG_RUNNING;
	/* Ethernet L2 is always broadcast + multicast capable; Zephyr has no per-net_if
	 * flag for it (unlike UP/RUNNING), so report them for the ETHERNET interface. */
	if (net_if_l2(iface) == &NET_L2_GET_NAME(ETHERNET))
		f |= OVE_NETIF_FLAG_BROADCAST | OVE_NETIF_FLAG_MULTICAST;
	*flags = f;
	return OVE_OK;
}

#ifndef CONFIG_OVE_ZERO_HEAP
int ove_netif_create(ove_netif_t *netif)
{
	int ret = ove_check_param(netif);
	if (ret)
		return ret;
	struct ove_netif *n = OVE_BACKEND_MALLOC(sizeof(*n));
	if (!n)
		return OVE_ERR_NO_MEMORY;
	n->initialized = 1;
	*netif = n;
	return OVE_OK;
}
#endif

#ifndef CONFIG_OVE_ZERO_HEAP
void ove_netif_destroy(ove_netif_t netif)
{
	if (netif) {
		netif->initialized = 0;
		OVE_BACKEND_FREE(netif);
	}
}
#endif

/* ---------- Socket ---------- */

int ove_socket_open(ove_socket_t *sock, ove_socket_storage_t *storage, ove_af_t af,
		    ove_sock_type_t type)
{
	return ove_socket_open_ex(sock, storage, af, type, 0);
}

int ove_socket_open_ex(ove_socket_t *sock, ove_socket_storage_t *storage, ove_af_t af,
		       ove_sock_type_t type, int proto)
{
	int ret = ove_check_param(sock);
	if (ret)
		return ret;
	if (!storage)
		return OVE_ERR_INVALID_PARAM;
	(void)af; /* Zephyr: AF_INET */
	struct ove_socket *s = (struct ove_socket *)storage;
	/* SOCK_RAW (CONFIG_NET_SOCKETS_INET_RAW) carries raw-ICMP for ping: the guest supplies
	 * the ICMP message incl. its checksum. The STM32 ETH HW checksum offload is disabled
	 * (# CONFIG_ETH_STM32_HW_CHECKSUM), so Zephyr does not overwrite it — no FreeRTOS-style
	 * "zero the csum for the MAC" quirk is needed here. */
	int stype = (type == OVE_SOCK_RAW)     ? SOCK_RAW
		    : (type == OVE_SOCK_DGRAM) ? SOCK_DGRAM
					       : SOCK_STREAM;
	int fd = zsock_socket(AF_INET, stype, proto);
	if (fd < 0)
		return zephyr_errno_to_ove(errno);
	s->fd = fd;
	*sock = s;
	return OVE_OK;
}

void ove_socket_close(ove_socket_t sock)
{
	if (sock && sock->fd >= 0) {
		zsock_close(sock->fd);
		sock->fd = -1;
	}
}

#ifndef CONFIG_OVE_ZERO_HEAP
int ove_socket_create(ove_socket_t *sock, ove_af_t af, ove_sock_type_t type)
{
	int ret = ove_check_param(sock);
	if (ret)
		return ret;
	struct ove_socket *s = OVE_BACKEND_MALLOC(sizeof(*s));
	if (!s)
		return OVE_ERR_NO_MEMORY;
	(void)af;
	int stype = (type == OVE_SOCK_DGRAM) ? SOCK_DGRAM : SOCK_STREAM;
	int fd = zsock_socket(AF_INET, stype, 0);
	if (fd < 0) {
		OVE_BACKEND_FREE(s);
		return zephyr_errno_to_ove(errno);
	}
	s->fd = fd;
	*sock = s;
	return OVE_OK;
}
#endif

#ifndef CONFIG_OVE_ZERO_HEAP
void ove_socket_destroy(ove_socket_t sock)
{
	if (sock) {
		if (sock->fd >= 0)
			zsock_close(sock->fd);
		OVE_BACKEND_FREE(sock);
	}
}
#endif

int ove_socket_connect(ove_socket_t sock, const ove_sockaddr_t *addr, uint64_t timeout_ns)
{
	if (!sock || !addr)
		return OVE_ERR_INVALID_PARAM;
	struct sockaddr_in sin;
	sockaddr_to_zephyr(addr, &sin);

	if (ove_timeout_is_forever(timeout_ns)) {
		int rc = zsock_connect(sock->fd, (struct sockaddr *)&sin, sizeof(sin));
		if (rc < 0)
			return zephyr_errno_to_ove(errno);
		return OVE_OK;
	}

	/* Bounded connect: go non-blocking, then poll() for writability (or the
	 * timeout) and read SO_ERROR for the result. */
	int flags = zsock_fcntl(sock->fd, ZVFS_F_GETFL, 0);
	zsock_fcntl(sock->fd, ZVFS_F_SETFL, flags | ZVFS_O_NONBLOCK);

	int result;
	int rc = zsock_connect(sock->fd, (struct sockaddr *)&sin, sizeof(sin));
	if (rc == 0) {
		result = OVE_OK; /* completed immediately (e.g. loopback) */
	} else if (errno != EINPROGRESS) {
		result = zephyr_errno_to_ove(errno);
	} else {
		struct zsock_pollfd pfd = {.fd = sock->fd, .events = ZSOCK_POLLOUT};
		int timeout_ms = (timeout_ns / 1000000ULL > (uint64_t)INT32_MAX)
					 ? INT32_MAX
					 : (int)(timeout_ns / 1000000ULL);
		int pr = zsock_poll(&pfd, 1, timeout_ms);
		if (pr == 0) {
			result = OVE_ERR_TIMEOUT;
		} else if (pr < 0) {
			result = zephyr_errno_to_ove(errno);
		} else {
			int soerr = 0;
			socklen_t sl = sizeof(soerr);
			zsock_getsockopt(sock->fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
			result = (soerr == 0) ? OVE_OK : zephyr_errno_to_ove(soerr);
		}
	}

	zsock_fcntl(sock->fd, ZVFS_F_SETFL, flags); /* restore blocking mode */
	return result;
}

int ove_socket_bind(ove_socket_t sock, const ove_sockaddr_t *addr)
{
	if (!sock || !addr)
		return OVE_ERR_INVALID_PARAM;
	struct sockaddr_in sin;
	sockaddr_to_zephyr(addr, &sin);
	int rc = zsock_bind(sock->fd, (struct sockaddr *)&sin, sizeof(sin));
	if (rc < 0)
		return zephyr_errno_to_ove(errno);
	return OVE_OK;
}

int ove_socket_listen(ove_socket_t sock, int backlog)
{
	if (!sock)
		return OVE_ERR_INVALID_PARAM;
	int rc = zsock_listen(sock->fd, backlog);
	if (rc < 0)
		return zephyr_errno_to_ove(errno);
	return OVE_OK;
}

/* Empty-queue EOF can wake just one poller or race with poll registration.
 * Recheck periodically even for infinite waits, sharing one finite budget
 * across timeouts and readiness consumed by another thread. */
static int wait_slice_ms(int64_t start, uint64_t timeout_ns)
{
	const int slice = 100;
	if (ove_timeout_is_forever(timeout_ns))
		return slice;
	uint64_t budget = timeout_ns ? (timeout_ns - 1) / 1000000 + 1 : 0;
	uint64_t elapsed = k_uptime_get() - start;
	return elapsed >= budget ? 0 : (int)MIN(budget - elapsed, (uint64_t)slice);
}

static int poll_readable(int fd, int ms, bool *ready, bool *hung_up)
{
	struct zsock_pollfd pfd = {.fd = fd, .events = ZSOCK_POLLIN};
	if (zsock_poll(&pfd, 1, ms) < 0)
		return zephyr_errno_to_ove(errno);
	if (pfd.revents & ZSOCK_POLLNVAL)
		return OVE_ERR_NOT_SUPPORTED;
	if (pfd.revents & ZSOCK_POLLERR) {
		int err = 0;
		socklen_t len = sizeof(err);
		if (zsock_getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0)
			return zephyr_errno_to_ove(errno);
		return err ? zephyr_errno_to_ove(err) : OVE_ERR_IO;
	}
	if (ready)
		*ready = (pfd.revents & ZSOCK_POLLIN) != 0;
	if (pfd.revents & ZSOCK_POLLHUP) {
		/* Only receive may drain queued data after hangup. */
		if (!hung_up || !(pfd.revents & ZSOCK_POLLIN))
			return OVE_ERR_NET_CLOSED;
		*hung_up = true;
	}
	return OVE_OK;
}

static int wait_readable(int fd, int64_t start, uint64_t timeout_ns, bool *hung_up)
{
	int ms = wait_slice_ms(start, timeout_ns);
	return ms ? poll_readable(fd, ms, NULL, hung_up) : OVE_ERR_TIMEOUT;
}

static bool would_block(int err)
{
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
	if (err == EWOULDBLOCK)
		return true;
#endif
	return err == EAGAIN;
}

/* Native accept ignores SO_RCVTIMEO. Only accept drains the listener FIFO,
 * so recheck it under the recursive descriptor lock before entering accept.
 * Changing O_NONBLOCK here could overwrite a concurrent socket error. */
static int accept_probe(int listener, int *fd)
{
	bool ready;
	int rc = poll_readable(listener, 0, &ready, NULL);
	if (rc != OVE_OK)
		return rc;
	if (ready) {
		*fd = zsock_accept(listener, NULL, NULL);
		if (*fd >= 0)
			return OVE_OK;
		if (!would_block(errno))
			return zephyr_errno_to_ove(errno);
	}
	int flags = zsock_fcntl(listener, ZVFS_F_GETFL, 0);
	if (flags < 0)
		return zephyr_errno_to_ove(errno);
	return (flags & ZVFS_O_NONBLOCK) ? OVE_ERR_TIMEOUT : OVE_OK;
}

int ove_socket_accept(ove_socket_t sock, ove_socket_t *client, ove_socket_storage_t *client_storage,
		      uint64_t timeout_ns)
{
	if (!sock || !client || !client_storage)
		return OVE_ERR_INVALID_PARAM;

	int64_t start = k_uptime_get();
	const struct fd_op_vtable *vtable;
	struct k_mutex *lock;
	if (!zvfs_get_fd_obj_and_vtable(sock->fd, &vtable, &lock))
		return zephyr_errno_to_ove(errno);
	int fd = -1;
	for (;;) {
		int ms = wait_slice_ms(start, timeout_ns);
		if (k_mutex_lock(lock, ms ? K_MSEC(ms) : K_NO_WAIT) != 0) {
			if (!ms)
				return OVE_ERR_TIMEOUT;
			continue;
		}
		int rc = accept_probe(sock->fd, &fd);
		k_mutex_unlock(lock);
		if (rc != OVE_OK)
			return rc;
		if (fd >= 0)
			break;
		rc = wait_readable(sock->fd, start, timeout_ns, NULL);
		if (rc != OVE_OK)
			return rc;
	}
	struct ove_socket *cs = (struct ove_socket *)client_storage;
	cs->fd = fd;
	*client = cs;
	return OVE_OK;
}

int ove_socket_send(ove_socket_t sock, const void *data, size_t len, size_t *sent)
{
	if (!sock || !data)
		return OVE_ERR_INVALID_PARAM;
	ssize_t n = zsock_send(sock->fd, data, len, 0);
	if (n < 0) {
		int err = errno;
#if defined(CONFIG_NET_NATIVE_TCP) && !defined(CONFIG_NET_OFFLOADING_SUPPORT)
		/* Native TCP can exhaust TX fragments before queuing any bytes.
		 * Let nonblocking callers retry as they do for a full window. */
		if (err == ENOBUFS) {
			int type = 0;
			socklen_t size = sizeof(type);
			int rc =
				zsock_getsockopt(sock->fd, SOL_SOCKET, ZSOCK_SO_TYPE, &type, &size);
			if (rc == 0 && type == SOCK_STREAM) {
				int flags = zsock_fcntl(sock->fd, ZVFS_F_GETFL, 0);
				if (flags >= 0 && (flags & ZVFS_O_NONBLOCK))
					return OVE_ERR_TIMEOUT;
			}
		}
#endif
		return zephyr_errno_to_ove(err);
	}
	if (sent)
		*sent = (size_t)n;
	return OVE_OK;
}

static int socket_type(ove_socket_t sock)
{
	int type;
	socklen_t len = sizeof(type);
	if (zsock_getsockopt(sock->fd, SOL_SOCKET, ZSOCK_SO_TYPE, &type, &len) < 0)
		return zephyr_errno_to_ove(errno);
	return type;
}

static int receive(ove_socket_t sock, void *buf, size_t len, size_t *received, ove_sockaddr_t *src,
		   uint64_t timeout_ns)
{
	if (!sock || !buf)
		return OVE_ERR_INVALID_PARAM;
	if (len == 0) {
		int type = socket_type(sock);
		if (type < 0)
			return type;
		if (type == SOCK_DGRAM)
			return OVE_ERR_INVALID_PARAM;
	}
	int64_t start = k_uptime_get();
	struct sockaddr_in sin = {0};
	socklen_t slen;
	ssize_t n;
	bool hung_up = false;
	for (;;) {
		slen = sizeof(sin);
		n = src ? zsock_recvfrom(sock->fd, buf, len, ZSOCK_MSG_DONTWAIT,
					 (struct sockaddr *)&sin, &slen)
			: zsock_recv(sock->fd, buf, len, ZSOCK_MSG_DONTWAIT);
		if (n >= 0)
			break;
		if (!timeout_ns || !would_block(errno))
			return zephyr_errno_to_ove(errno);
		if (hung_up)
			return OVE_ERR_NET_CLOSED;
		int flags = zsock_fcntl(sock->fd, ZVFS_F_GETFL, 0);
		if (flags < 0)
			return zephyr_errno_to_ove(errno);
		if (flags & ZVFS_O_NONBLOCK)
			return OVE_ERR_TIMEOUT;
		int rc = wait_readable(sock->fd, start, timeout_ns, &hung_up);
		if (rc != OVE_OK)
			return rc;
	}
	if (n == 0) {
		int type = socket_type(sock);
		if (type < 0)
			return type;
		if (type != SOCK_DGRAM)
			return OVE_ERR_NET_CLOSED;
		if (src && (sin.sin_family != AF_INET || slen < sizeof(sin)))
			return OVE_ERR_IO;
	}
	if (received)
		*received = (size_t)n;
	if (src)
		zephyr_to_sockaddr(&sin, src);
	return OVE_OK;
}

int ove_socket_recv(ove_socket_t sock, void *buf, size_t len, size_t *received, uint64_t timeout_ns)
{
	return receive(sock, buf, len, received, NULL, timeout_ns);
}

int ove_socket_sendto(ove_socket_t sock, const void *data, size_t len, size_t *sent,
		      const ove_sockaddr_t *dest)
{
	if (!sock || !data || !dest)
		return OVE_ERR_INVALID_PARAM;
	struct sockaddr_in sin;
	sockaddr_to_zephyr(dest, &sin);

	/* Zephyr AF_INET SOCK_RAW is IP_HDRINCL-style: its TX path (context_setup_raw_ip_packet)
	 * reads the IPv4 header straight from the caller's buffer. Linux raw ICMP (busybox ping)
	 * hands the kernel the ICMP message only and lets it prepend the IP header. Bridge the
	 * models: for a raw socket, build a minimal IPv4 header in front of the guest's payload
	 * (leaving the header checksum 0 — Zephyr recomputes it since the STM32 HW checksum
	 * offload is off) so `ping` produces well-formed datagrams. The RX side already returns
	 * the full IP datagram (CONFIG_NET_SOCKETS_INET_RAW), which is what ping expects. */
	int stype = 0;
	socklen_t olen = sizeof(stype);
	int rc = zsock_getsockopt(sock->fd, SOL_SOCKET, ZSOCK_SO_TYPE, &stype, &olen);
	if (rc == 0 && stype == SOCK_RAW) {
		if (len > 512)
			return OVE_ERR_INVALID_PARAM;
		int proto = IPPROTO_ICMP;
		socklen_t plen = sizeof(proto);
		(void)zsock_getsockopt(sock->fd, SOL_SOCKET, ZSOCK_SO_PROTOCOL, &proto, &plen);
		struct net_if *iface = net_if_get_default();
		struct net_in_addr *src =
			iface ? net_if_ipv4_get_global_addr(iface, NET_ADDR_PREFERRED) : NULL;
		/* Static (not on the stack): raw sends are serviced one-at-a-time on the single
		 * coordinator thread, and the coordinator's stack budget is tight. */
		static uint8_t buf[20 + 512];
		uint16_t tot = (uint16_t)(20u + len);
		buf[0] = 0x45;		      /* IPv4, IHL 5 */
		buf[1] = 0;		      /* DSCP/ECN */
		buf[2] = (uint8_t)(tot >> 8); /* total length */
		buf[3] = (uint8_t)(tot & 0xff);
		buf[4] = 0; /* identification */
		buf[5] = 0;
		buf[6] = 0; /* flags / fragment offset */
		buf[7] = 0;
		buf[8] = 64;		 /* TTL */
		buf[9] = (uint8_t)proto; /* protocol (ICMP for ping) */
		buf[10] = 0;		 /* header checksum — filled by Zephyr */
		buf[11] = 0;
		if (src)
			memcpy(&buf[12], src, 4);
		else
			memset(&buf[12], 0, 4);
		memcpy(&buf[16], dest->addr, 4); /* destination */
		memcpy(&buf[20], data, len);
		ssize_t rn = zsock_sendto(sock->fd, buf, 20u + len, 0, (struct sockaddr *)&sin,
					  sizeof(sin));
		if (rn < 0)
			return zephyr_errno_to_ove(errno);
		if (sent)
			*sent = (rn >= 20) ? (size_t)(rn - 20) : 0; /* report ICMP bytes sent */
		return OVE_OK;
	}

	ssize_t n = zsock_sendto(sock->fd, data, len, 0, (struct sockaddr *)&sin, sizeof(sin));
	if (n < 0)
		return zephyr_errno_to_ove(errno);
	if (sent)
		*sent = (size_t)n;
	return OVE_OK;
}

#if defined(CONFIG_OVE_LINUX_NET)
int ove_net_set_reuseaddr(ove_socket_t sock, int enabled)
{
	int r = zsock_setsockopt(sock->fd, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));
	return r == 0 ? OVE_OK : zephyr_errno_to_ove(errno);
}

int ove_net_tcp_info(ove_socket_t sock, lxp_tcp_info_t *info)
{
#if defined(CONFIG_NET_NATIVE_TCP) && defined(ZSOCK_TCP_MAXSEG)
	int mss = 0;
	socklen_t len = sizeof(mss);
	int rc = zsock_getsockopt(sock->fd, NET_IPPROTO_TCP, ZSOCK_TCP_MAXSEG, &mss, &len);
	if (rc == 0) {
		if (len != sizeof(mss) || mss <= 0)
			return OVE_ERR_NOT_SUPPORTED;
		info->snd_mss = (uint32_t)mss;
		return OVE_OK;
	}
	if (errno == ENOTCONN || errno == ENOPROTOOPT || errno == EOPNOTSUPP ||
	    errno == EPROTONOSUPPORT)
		return OVE_ERR_NOT_SUPPORTED;
	int err = zephyr_errno_to_ove(errno);
	return err == OVE_ERR_NOT_SUPPORTED ? OVE_ERR_IO : err;
#else
	(void)sock;
	(void)info;
	return OVE_ERR_NOT_SUPPORTED;
#endif
}

int ove_net_buffer(ove_socket_t sock, ove_sock_type_t type, int tx, int *bytes)
{
	(void)sock;
#ifdef CONFIG_NET_BUF_FIXED_DATA_SIZE
	int64_t pool = (int64_t)(tx ? CONFIG_NET_BUF_TX_COUNT : CONFIG_NET_BUF_RX_COUNT) *
		       CONFIG_NET_BUF_DATA_SIZE;
#else
	int64_t pool = tx ? CONFIG_NET_PKT_BUF_TX_DATA_POOL_SIZE
			  : CONFIG_NET_PKT_BUF_RX_DATA_POOL_SIZE;
#endif
	if (type == OVE_SOCK_DGRAM) {
		/* UDP receives queue references into the shared data pool. Direct
		 * sends budget one unfragmented IPv4 payload on the default interface. */
		if (!tx)
			return ove_net_fixed_buffer(bytes, pool);
		struct net_if *iface = net_if_get_default();
		if (!iface || !net_if_get_mtu(iface))
			return OVE_ERR_NOT_SUPPORTED;
		int mtu = MAX(net_if_get_mtu(iface), NET_IPV4_MTU);
		return ove_net_fixed_buffer(bytes, MIN(pool, mtu) - 20 - 8);
	}
#if defined(CONFIG_NET_TCP)
	/* Match tcp.c's initial windows and minimum send window. */
	if (tx ? IS_ENABLED(CONFIG_NET_CONTEXT_SNDBUF) : IS_ENABLED(CONFIG_NET_CONTEXT_RCVBUF))
		return OVE_ERR_NOT_SUPPORTED;
	int64_t window = tx ? CONFIG_NET_TCP_MAX_SEND_WINDOW_SIZE
			    : CONFIG_NET_TCP_MAX_RECV_WINDOW_SIZE;
	if (!window)
		window = pool / 3;
	if (tx)
		window = MAX(window, NET_IPV6_MTU);
	/* Zephyr stores both maximum windows in uint16_t fields. */
	if (window > UINT16_MAX)
		return OVE_ERR_NOT_SUPPORTED;
	return ove_net_fixed_buffer(bytes, window);
#else
	return OVE_ERR_NOT_SUPPORTED;
#endif
}

int ove_net_recv_dgram(ove_socket_t sock, void *buf, size_t len, size_t *full, ove_sockaddr_t *src,
		       int peek)
{
	struct sockaddr_in sin;
	socklen_t slen = sizeof(sin);
	int flags = ZSOCK_MSG_DONTWAIT | ZSOCK_MSG_TRUNC | (peek ? ZSOCK_MSG_PEEK : 0);
	ssize_t n = zsock_recvfrom(sock->fd, buf, len, flags, (struct sockaddr *)&sin, &slen);
	if (n < 0)
		return zephyr_errno_to_ove(errno);
	*full = (size_t)n;
	if (src)
		zephyr_to_sockaddr(&sin, src);
	return OVE_OK;
}
#endif

int ove_socket_recvfrom(ove_socket_t sock, void *buf, size_t len, size_t *received,
			ove_sockaddr_t *src, uint64_t timeout_ns)
{
	return receive(sock, buf, len, received, src, timeout_ns);
}

/* ---------- Non-blocking readiness (drives the Linux-personality park/retry) ---------- */

int ove_socket_set_nonblock(ove_socket_t sock, int nonblock)
{
	if (!sock)
		return OVE_ERR_INVALID_PARAM;
	int flags = zsock_fcntl(sock->fd, ZVFS_F_GETFL, 0);
	if (flags < 0)
		return zephyr_errno_to_ove(errno);
	flags = nonblock ? (flags | ZVFS_O_NONBLOCK) : (flags & ~ZVFS_O_NONBLOCK);
	if (zsock_fcntl(sock->fd, ZVFS_F_SETFL, flags) < 0)
		return zephyr_errno_to_ove(errno);
	return OVE_OK;
}

int ove_socket_poll(ove_socket_t sock, unsigned events, unsigned *revents, uint64_t timeout_ns)
{
	if (!sock)
		return OVE_ERR_INVALID_PARAM;
	struct zsock_pollfd pfd = {.fd = sock->fd, .events = 0};
	if (events & OVE_SOCK_POLLIN)
		pfd.events |= ZSOCK_POLLIN;
	if (events & OVE_SOCK_POLLOUT)
		pfd.events |= ZSOCK_POLLOUT;
	int timeout_ms = ove_timeout_is_forever(timeout_ns) ? -1
			 : (timeout_ns / 1000000ULL > (uint64_t)INT32_MAX)
				 ? INT32_MAX
				 : (int)(timeout_ns / 1000000ULL);
	int pr = zsock_poll(&pfd, 1, timeout_ms);
	if (pr < 0)
		return zephyr_errno_to_ove(errno);
	unsigned re = 0;
	if (pfd.revents & ZSOCK_POLLIN)
		re |= OVE_SOCK_POLLIN;
	if (pfd.revents & ZSOCK_POLLOUT)
		re |= OVE_SOCK_POLLOUT;
	if (pfd.revents & ZSOCK_POLLERR)
		re |= OVE_SOCK_POLLERR;
	if (pfd.revents & ZSOCK_POLLHUP)
		re |= OVE_SOCK_POLLHUP;
	if (revents)
		*revents = re;
	return OVE_OK;
}

int ove_socket_shutdown(ove_socket_t sock, int how)
{
	if (!sock)
		return OVE_ERR_INVALID_PARAM;
	int lh = (how == OVE_SHUT_RD)	? ZSOCK_SHUT_RD
		 : (how == OVE_SHUT_WR) ? ZSOCK_SHUT_WR
					: ZSOCK_SHUT_RDWR;
	int rc = zsock_shutdown(sock->fd, lh);
	if (rc < 0)
		return zephyr_errno_to_ove(errno);
	return OVE_OK;
}

int ove_socket_getsockname(ove_socket_t sock, ove_sockaddr_t *addr)
{
	if (!sock || !addr)
		return OVE_ERR_INVALID_PARAM;
	struct sockaddr_in sin;
	socklen_t sl = sizeof(sin);
	int rc = zsock_getsockname(sock->fd, (struct sockaddr *)&sin, &sl);
	if (rc < 0)
		return zephyr_errno_to_ove(errno);
	zephyr_to_sockaddr(&sin, addr);
	return OVE_OK;
}

int ove_socket_getpeername(ove_socket_t sock, ove_sockaddr_t *addr)
{
	if (!sock || !addr)
		return OVE_ERR_INVALID_PARAM;
	struct sockaddr_in sin;
	socklen_t sl = sizeof(sin);
	int rc = zsock_getpeername(sock->fd, (struct sockaddr *)&sin, &sl);
	if (rc < 0)
		return zephyr_errno_to_ove(errno);
	zephyr_to_sockaddr(&sin, addr);
	return OVE_OK;
}

int ove_socket_get_error(ove_socket_t sock)
{
	if (!sock)
		return OVE_ERR_INVALID_PARAM;
	int soerr = 0;
	socklen_t sl = sizeof(soerr);
	int rc = zsock_getsockopt(sock->fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
	if (rc < 0)
		return zephyr_errno_to_ove(errno);
	return soerr ? zephyr_errno_to_ove(soerr) : OVE_OK;
}

/* ---------- DNS ---------- */

/* DNS with timeout via Zephyr dns_resolve API + semaphore */

/* DNS shared state is guarded by s_dns_mutex (one resolve in flight) plus a
 * per-call generation token passed through the resolver's user_data.  On
 * timeout we cancel the pending query (dns_cancel_addr_info) and bump the
 * generation, so a late callback whose token no longer matches is dropped —
 * it cannot corrupt the next resolve or leave a phantom sem token. */
static K_SEM_DEFINE(s_dns_sem, 0, 1);
static struct sockaddr_in s_dns_result_addr;
static volatile int s_dns_done;
static volatile uintptr_t s_dns_gen;

static void dns_result_cb(enum dns_resolve_status status, struct dns_addrinfo *info,
			  void *user_data)
{
	/* Ignore a late completion whose call already timed out / was
	 * superseded — its generation no longer matches the active one. */
	if ((uintptr_t)user_data != s_dns_gen)
		return;
	if (status == DNS_EAI_INPROGRESS && info) {
		if (info->ai_family == AF_INET) {
			memcpy(&s_dns_result_addr, &info->ai_addr, sizeof(s_dns_result_addr));
			s_dns_done = 1;
		}
	} else if (status == DNS_EAI_ALLDONE) {
		k_sem_give(&s_dns_sem);
	} else {
		s_dns_done = -1;
		k_sem_give(&s_dns_sem);
	}
}

int ove_dns_resolve(const char *hostname, ove_sockaddr_t *addr, uint64_t timeout_ns)
{
	if (!hostname || !addr)
		return OVE_ERR_INVALID_PARAM;
	if (timeout_ns == 0)
		timeout_ns = OVE_SEC(10);

	/* Serialize: the result/done/sem globals have a single owner per call. */
	if (!dns_enter(K_FOREVER))
		return OVE_ERR_BUSY;

	/* Unique non-zero generation for this call; the callback echoes it back. */
	uintptr_t gen = ++s_dns_gen;
	if (gen == 0)
		gen = ++s_dns_gen;
	s_dns_done = 0;
	k_sem_reset(&s_dns_sem);

	uint16_t dns_id = 0;
	/* Zephyr DNS API takes int32_t ms; clamp to that range. */
	int32_t timeout_ms_clamped = (timeout_ns / 1000000ULL > (uint64_t)INT32_MAX)
					     ? INT32_MAX
					     : (int32_t)(timeout_ns / 1000000ULL);
	int rc;
	int rc_dns = dns_resolve_name(dns_resolve_get_default(), hostname, DNS_QUERY_TYPE_A,
				      &dns_id, dns_result_cb, (void *)gen, timeout_ms_clamped);
	if (rc_dns < 0) {
		rc = OVE_ERR_NET_DNS_FAIL;
	} else if (k_sem_take(&s_dns_sem, K_NSEC(timeout_ns)) != 0) {
		/* Cancel the pending query and invalidate this call so any late
		 * callback is recognized as stale and dropped. */
		dns_cancel_addr_info(dns_id);
		s_dns_gen++;
		rc = OVE_ERR_TIMEOUT;
	} else if (s_dns_done != 1) {
		rc = OVE_ERR_NET_DNS_FAIL;
	} else {
		memset(addr, 0, sizeof(*addr));
		addr->family = OVE_AF_INET;
		memcpy(addr->addr, &s_dns_result_addr.sin_addr, 4);
		rc = OVE_OK;
	}

	dns_leave();
	return rc;
}

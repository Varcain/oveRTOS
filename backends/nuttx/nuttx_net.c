/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/*
 * NuttX networking backend.
 */

#include "ove/ove.h"
#include "ove_backend_common.h"
#include "ove_net_dgram.h"
#include "ove_netif_internal.h"

#include <sys/socket.h>
#include <netinet/in.h>
#ifdef CONFIG_OVE_LINUX_NET
#include <netinet/tcp.h>
#endif
#include <arpa/inet.h>
#include <netdb.h>
#include <nuttx/net/dns.h>
#include <unistd.h>
#include <poll.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>

#ifdef CONFIG_OVE_NET
#include <net/if.h>
#include <nuttx/net/dns.h>
#include <nuttx/net/netdev.h>
#include <nuttx/net/net.h>   /* psock_* API + struct socket: fd-table-independent sockets */
#include <nuttx/semaphore.h> /* nxsem for the one-shot poll probe */
#include <nuttx/fs/ioctl.h>  /* FIONBIO */
#include "netutils/netlib.h"
#endif

/* ---------- helpers ---------- */

/* poll() expects timeout in int milliseconds. Convert ns to ms with
 * round-up and saturate to INT_MAX (effectively wait-forever). */
#include <limits.h>
static inline int ns_to_poll_ms(uint64_t timeout_ns)
{
	uint64_t ms = (timeout_ns + 999999ULL) / 1000000ULL;
	return ms > (uint64_t)INT_MAX ? INT_MAX : (int)ms;
}

static int errno_to_ove(int err)
{
	switch (err) {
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
	case ECONNRESET:
		return OVE_ERR_NET_RESET;
	case ECONNABORTED:
		return OVE_ERR_NET_RESET;
	case ENOTCONN:
		return OVE_ERR_NET_CLOSED;
	case EPIPE:
		return OVE_ERR_NET_CLOSED;
	case ENOMEM:
	case ENFILE:
	case EMFILE:
		return OVE_ERR_NO_MEMORY;
	case EAGAIN: /* would-block on a non-blocking socket */
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
	case EWOULDBLOCK:
#endif
		return OVE_ERR_TIMEOUT;
	default:
		return OVE_ERR_NOT_SUPPORTED;
	}
}

static void sockaddr_to_nuttx(const ove_sockaddr_t *ove, struct sockaddr_in *sin)
{
	memset(sin, 0, sizeof(*sin));
	sin->sin_family = AF_INET;
	sin->sin_port = htons(ove->port);
	memcpy(&sin->sin_addr.s_addr, ove->addr, 4);
}

static void nuttx_to_sockaddr(const struct sockaddr_in *sin, ove_sockaddr_t *ove)
{
	memset(ove, 0, sizeof(*ove));
	ove->family = OVE_AF_INET;
	ove->port = ntohs(sin->sin_port);
	memcpy(ove->addr, &sin->sin_addr.s_addr, 4);
}

static inline int in_handler(void)
{
	uint32_t r;
	__asm__ volatile("mrs %0, ipsr" : "=r"(r));
	return (r & 0x1ffu) != 0;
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

int ove_netif_up(ove_netif_t netif, const ove_netif_config_t *cfg)
{
	if (!netif)
		return OVE_ERR_INVALID_PARAM;
	if (!cfg)
		return OVE_OK;

	const char *ifname = "eth0";

	if (!cfg->use_dhcp) {
		/* Static IP configuration. The netlib_* helpers each open a
		 * SOCK_DGRAM AF_INET socket internally to issue an ioctl —
		 * surface non-zero returns to the caller so a failed bring-up
		 * doesn't masquerade as success with a 0.0.0.0 readback. */
		struct in_addr addr;

		memcpy(&addr.s_addr, cfg->static_ip.addr, 4);
		if (netlib_set_ipv4addr(ifname, &addr) < 0)
			return errno_to_ove(errno);

		memcpy(&addr.s_addr, cfg->netmask.addr, 4);
		if (netlib_set_ipv4netmask(ifname, &addr) < 0)
			return errno_to_ove(errno);

		memcpy(&addr.s_addr, cfg->gateway.addr, 4);
		if (netlib_set_dripv4addr(ifname, &addr) < 0)
			return errno_to_ove(errno);

		if (netlib_ifup(ifname) < 0)
			return errno_to_ove(errno);
	}

	/* Configure DNS server */
	if (cfg->dns.addr[0] | cfg->dns.addr[1] | cfg->dns.addr[2] | cfg->dns.addr[3]) {
		struct sockaddr_in dns_addr;
		memset(&dns_addr, 0, sizeof(dns_addr));
		dns_addr.sin_family = AF_INET;
		memcpy(&dns_addr.sin_addr.s_addr, cfg->dns.addr, 4);
		dns_add_nameserver((struct sockaddr *)&dns_addr, sizeof(dns_addr));
	}

	return OVE_OK;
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

/* Private declaration from the pinned NuttX net/netdev/netdev.h. */
FAR struct net_driver_s *netdev_findbyname(FAR const char *ifname);

/* Hold the recursive network lock across lookup and all device access.
 * An exception can inherit the interrupted thread's lock ownership and
 * reenter a partial update even with trylock. The caller unlocks on success. */
static int lock_eth0(struct net_driver_s **dev)
{
	if (in_handler())
		return OVE_ERR_NOT_SUPPORTED;
	if (net_lock() < 0)
		return OVE_ERR_BUSY;
	*dev = netdev_findbyname("eth0");
	if (!*dev) {
		net_unlock();
		return OVE_ERR_NOT_FOUND;
	}
	if ((*dev)->d_lltype != NET_LL_ETHERNET) {
		net_unlock();
		return OVE_ERR_NOT_SUPPORTED;
	}
	return OVE_OK;
}

#ifdef CONFIG_NET_IPv4
static void copy_ipv4(ove_sockaddr_t *out, in_addr_t addr)
{
	if (out) {
		memset(out, 0, sizeof(*out));
		out->family = OVE_AF_INET;
		memcpy(out->addr, &addr, sizeof(addr));
	}
}
#endif

int ove_netif_get_default_addr(ove_sockaddr_t *ip, ove_sockaddr_t *gateway, ove_sockaddr_t *netmask)
{
#ifdef CONFIG_NET_IPv4
	struct net_driver_s *dev;
	int rc = lock_eth0(&dev);
	if (rc)
		return rc;
	copy_ipv4(ip, dev->d_ipaddr);
	copy_ipv4(gateway, dev->d_draddr);
	copy_ipv4(netmask, dev->d_netmask);
	net_unlock();
	return OVE_OK;
#else
	(void)ip;
	(void)gateway;
	(void)netmask;
	return OVE_ERR_NOT_SUPPORTED;
#endif
}

int ove_netif_set_addr(ove_netif_t netif, const ove_sockaddr_t *ip, const ove_sockaddr_t *netmask,
		       const ove_sockaddr_t *gateway)
{
	if (!netif)
		return OVE_ERR_INVALID_PARAM;
	if (!ip && !netmask && !gateway)
		return OVE_OK;
#ifdef CONFIG_NET_IPv4
	if ((ip && ip->family != OVE_AF_INET) || (netmask && netmask->family != OVE_AF_INET) ||
	    (gateway && gateway->family != OVE_AF_INET))
		return OVE_ERR_INVALID_PARAM;

	struct net_driver_s *dev;
	int rc = lock_eth0(&dev);
	if (rc)
		return rc;

	/* Match the native IPv4 ioctls' network-order stores. Reject an IP
	 * change before any writes if it would also require native callbacks. */
	if (ip && memcmp(&dev->d_ipaddr, ip->addr, sizeof(dev->d_ipaddr))) {
#if defined(CONFIG_NETLINK_ROUTE) || defined(CONFIG_NET_ARP_ACD)
		net_unlock();
		return OVE_ERR_NOT_SUPPORTED;
#else
		memcpy(&dev->d_ipaddr, ip->addr, sizeof(dev->d_ipaddr));
#endif
	}
	if (netmask)
		memcpy(&dev->d_netmask, netmask->addr, sizeof(dev->d_netmask));
	if (gateway)
		memcpy(&dev->d_draddr, gateway->addr, sizeof(dev->d_draddr));
	net_unlock();
	return OVE_OK;
#else
	return OVE_ERR_NOT_SUPPORTED;
#endif
}

int ove_netif_set_up(ove_netif_t netif, int up)
{
	if (!netif)
		return OVE_ERR_INVALID_PARAM;
	struct net_driver_s *dev;
	int rc = lock_eth0(&dev);
	if (rc)
		return rc;

	if ((up != 0) != ((dev->d_flags & IFF_UP) != 0)) {
#ifdef CONFIG_NET_ARP_ACD
		/* SIOCSIFFLAGS also starts conflict detection on bring-up. */
		if (up) {
			net_unlock();
			return OVE_ERR_NOT_SUPPORTED;
		}
#endif
		int ret = up ? netdev_ifup(dev) : netdev_ifdown(dev);
		if (ret < 0)
			rc = errno_to_ove(-ret);
	}
	net_unlock();
	return rc;
}

int ove_netif_get_hwaddr(ove_netif_t netif, uint8_t mac[6])
{
	if (!netif || !mac)
		return OVE_ERR_INVALID_PARAM;
#ifdef CONFIG_NET_ETHERNET
	struct net_driver_s *dev;
	int rc = lock_eth0(&dev);
	if (rc)
		return rc;
	memcpy(mac, dev->d_mac.ether.ether_addr_octet, 6);
	net_unlock();
	return OVE_OK;
#else
	return OVE_ERR_NOT_SUPPORTED;
#endif
}

int ove_netif_get_flags(ove_netif_t netif, unsigned *flags)
{
	if (!netif || !flags)
		return OVE_ERR_INVALID_PARAM;
	struct net_driver_s *dev;
	int rc = lock_eth0(&dev);
	if (rc)
		return rc;
	uint32_t f = dev->d_flags;
	net_unlock();

	*flags = 0;
	if (f & IFF_UP)
		*flags |= OVE_NETIF_FLAG_UP;
	if (f & IFF_BROADCAST)
		*flags |= OVE_NETIF_FLAG_BROADCAST;
	if (f & IFF_LOOPBACK)
		*flags |= OVE_NETIF_FLAG_LOOPBACK;
	if (f & IFF_RUNNING)
		*flags |= OVE_NETIF_FLAG_RUNNING;
	if (f & IFF_MULTICAST)
		*flags |= OVE_NETIF_FLAG_MULTICAST;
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

/* We store a raw NuttX 'struct socket' in ove_socket and drive it with the psock_* API
 * rather than a POSIX fd. Reason: the Linux personality's guest programs open sockets
 * during a syscall dispatched in the SVCall handler (the guest task's context) — a POSIX
 * fd would land in that guest's PER-TASK fd table, invisible to the coordinator task that
 * must drive the socket's park/retry (and to any other task). A raw 'struct socket' is
 * fd-table-independent, so any task can operate on it; the guest keeps its own Linux-fd
 * namespace at the module (lxp) layer. psock_* return 0/positive on success, a NEGATED
 * errno on failure, and self-serialize on net_lock (no external locking needed). */
#define PSOCK(s) ((FAR struct socket *)(s)->_psock)
_Static_assert(sizeof(struct socket) <= sizeof(((struct ove_socket *)0)->_psock),
	       "struct socket does not fit ove_socket._psock");
_Static_assert(_Alignof(struct socket) <= _Alignof(uint32_t),
	       "struct socket needs more alignment than ove_socket._psock");

static int psockerr(int r)
{
	return errno_to_ove(-r);
}

/* A socket whose s_conn is NULL has been closed (psock_close NULLs it) or was never
 * initialized. Operating on it would be a PRIVILEGED null-pointer dereference that
 * HardFaults the whole system (not just the guest — the MPU only sandboxes unprivileged
 * accesses). Guard every op that would touch the connection so a stale reference returns
 * "closed" instead. */
static inline int psock_ok(FAR struct socket *p)
{
	return (p && p->s_conn) ? 1 : 0;
}

static inline bool sock_nonblocking(ove_socket_t sock)
{
	FAR struct socket_conn_s *conn = PSOCK(sock)->s_conn;
	return conn != NULL && _SS_ISNONBLOCK(conn->s_flags);
}

static unsigned poll_once(ove_socket_t sock, unsigned events);

/*
 * How long a call on a BLOCKING socket may wait for it to become ready for @p events: true when
 * the caller should go ahead (ready, or allowed to block in NuttX), false on timeout.
 *
 * A finite timeout waits by polling, so the call that follows does not block. OVE_WAIT_FOREVER
 * blocks in NuttX. In the SVCall handler nothing may wait. Non-blocking sockets, which is every
 * socket of the Linux personality (it parks and retries), never get here.
 */
static bool wait_ready(ove_socket_t sock, unsigned events, uint64_t timeout_ns)
{
	unsigned ready = events | OVE_SOCK_POLLERR | OVE_SOCK_POLLHUP;
	if (timeout_ns == OVE_WAIT_FOREVER && !in_handler())
		return true;
	if (timeout_ns == 0 || in_handler())
		return (poll_once(sock, events) & ready) != 0;
	uint64_t deadline = ove_time_now_steady_ns() + timeout_ns;
	for (;;) {
		if (poll_once(sock, events) & ready)
			return true;
		if (ove_time_now_steady_ns() >= deadline)
			return false;
		usleep(10000);
	}
}

/* A psock_* op takes net_lock. In the SVCall handler, blocking on a CONTENDED net_lock
 * would trigger an illegal context switch INSIDE the exception (NuttX hands the note
 * driver a garbage tcb → BusFault at tcb->pid). So in the handler: try-lock; on contention
 * DEFER (return 0 → the caller returns OVE_ERR_TIMEOUT and the coordinator retries the op
 * in THREAD mode, where net_lock blocks safely). On success we HOLD net_lock across the op
 * (the op's own net_lock is recursive → no further block) and release via net_op_end().
 * In thread mode we take nothing here and let the op self-lock. */
static inline int net_op_begin(int *held)
{
	*held = 0;
	if (in_handler()) {
		if (net_trylock() < 0)
			return 0; /* contended in an exception → must defer */
		*held = 1;
	}
	return 1;
}
static inline void net_op_end(int held)
{
	if (held)
		net_unlock();
}

int ove_socket_open(ove_socket_t *sock, ove_socket_storage_t *storage, ove_af_t af,
		    ove_sock_type_t type)
{
	return ove_socket_open_ex(sock, storage, af, type, 0);
}

/* struct ove_socket.connect_state */
enum {
	CONNECT_IDLE,
	CONNECT_DEFERRED, /* target stashed in the handler; the coordinator fires it */
	CONNECT_INFLIGHT, /* psock_connect returned EINPROGRESS; not settled yet */
};

/* No connect pending, in flight or failed: a fresh socket, opened or accepted. */
static void connect_state_reset(struct ove_socket *s)
{
	s->connect_state = CONNECT_IDLE;
	s->connect_errno = 0;
}

/* Hold @p err (a positive errno) for ove_socket_get_error. */
static void connect_failed(struct ove_socket *s, int err)
{
	s->connect_errno = (uint8_t)(err > 0 && err <= UINT8_MAX ? err : EIO);
}

int ove_socket_open_ex(ove_socket_t *sock, ove_socket_storage_t *storage, ove_af_t af,
		       ove_sock_type_t type, int proto)
{
	int ret = ove_check_param(sock);
	if (ret)
		return ret;
	if (!storage)
		return OVE_ERR_INVALID_PARAM;
	(void)af;
	struct ove_socket *s = (struct ove_socket *)storage;
	int stype = (type == OVE_SOCK_DGRAM) ? SOCK_DGRAM
		    : (type == OVE_SOCK_RAW) ? SOCK_RAW /* needs CONFIG_NET_ICMP_SOCKET */
					     : SOCK_STREAM;
	connect_state_reset(s);
	int r = psock_socket(AF_INET, stype, proto, PSOCK(s));
	if (r < 0)
		return psockerr(r);
	*sock = s;
	return OVE_OK;
}

void ove_socket_close(ove_socket_t sock)
{
	if (sock)
		psock_close(PSOCK(sock));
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
	int r = psock_socket(AF_INET, stype, 0, PSOCK(s));
	if (r < 0) {
		OVE_BACKEND_FREE(s);
		return psockerr(r);
	}
	*sock = s;
	return OVE_OK;
}
#endif

#ifndef CONFIG_OVE_ZERO_HEAP
void ove_socket_destroy(ove_socket_t sock)
{
	if (sock) {
		psock_close(PSOCK(sock));
		OVE_BACKEND_FREE(sock);
	}
}
#endif

/* A blocking psock_connect waits out NuttX's whole SYN retry schedule, tens of seconds, when
 * nothing answers. Honour the caller's timeout instead: connect non-blocking, then let
 * ove_socket_poll settle the attempt until the deadline. */
static int connect_bounded(ove_socket_t sock, const struct sockaddr_in *sin, uint64_t timeout_ns)
{
	int on = 1;
	int off = 0;
	int r = psock_ioctl(PSOCK(sock), FIONBIO, &on);
	if (r < 0)
		return psockerr(r);
	r = psock_connect(PSOCK(sock), (const struct sockaddr *)sin, sizeof(*sin));
	int ret;
	if (r == 0) {
		ret = OVE_OK;
	} else if (r != -EINPROGRESS) {
		ret = psockerr(r);
	} else {
		sock->connect_state = CONNECT_INFLIGHT;
		uint64_t deadline = ove_time_now_steady_ns() + timeout_ns;
		ret = OVE_ERR_TIMEOUT;
		for (;;) {
			unsigned re = 0;
			/* Polled only to drive the connect; its outcome is read below. */
			int prc = ove_socket_poll(sock, OVE_SOCK_POLLOUT, &re, 0);
			(void)prc;
			if (sock->connect_state != CONNECT_INFLIGHT) {
				ret = ove_socket_get_error(sock);
				break;
			}
			if (ove_time_now_steady_ns() >= deadline)
				break; /* still pending: the caller closes the socket */
			usleep(10000);
		}
	}
	(void)psock_ioctl(PSOCK(sock), FIONBIO, &off);
	return ret;
}

int ove_socket_connect(ove_socket_t sock, const ove_sockaddr_t *addr, uint64_t timeout_ns)
{
	if (!sock || !addr)
		return OVE_ERR_INVALID_PARAM;
	if (!psock_ok(PSOCK(sock)))
		return OVE_ERR_NET_CLOSED;
	if (in_handler()) {
		/* A TCP connect drives ARP + the SYN and, for a socket that is not yet writable,
		 * WAITS (net_lockedwait) for completion — a blocking wait that, taken in the SVCall
		 * exception, does an illegal context switch and corrupts the scheduler. Defer: stash
		 * the target and park (return TIMEOUT → the module sets connecting=1). ove_socket_poll,
		 * called from the coordinator THREAD to drive the connecting socket, fires the real
		 * psock_connect() there, where the wait is legal. */
		memcpy(sock->caddr, addr->addr, 4);
		sock->cport = addr->port;
		sock->connect_state = CONNECT_DEFERRED;
		return OVE_ERR_TIMEOUT;
	}
	/* Thread context: the guest's connect, deferred to the coordinator, and the coordinator's
	 * own connects (netfs / boot smoke). */
	struct sockaddr_in sin;
	sockaddr_to_nuttx(addr, &sin);
	FAR struct socket_conn_s *conn = PSOCK(sock)->s_conn;
	bool caller_nonblock = conn != NULL && _SS_ISNONBLOCK(conn->s_flags);
	if (timeout_ns == OVE_WAIT_FOREVER || caller_nonblock) {
		int r = psock_connect(PSOCK(sock), (struct sockaddr *)&sin, sizeof(sin));
		if (r == 0)
			return OVE_OK;
		if (r == -EINPROGRESS)
			sock->connect_state = CONNECT_INFLIGHT; /* settled by ove_socket_poll */
		if (r == -EINPROGRESS || r == -EALREADY)
			return OVE_ERR_TIMEOUT;
		return psockerr(r);
	}
	return connect_bounded(sock, &sin, timeout_ns);
}

int ove_socket_bind(ove_socket_t sock, const ove_sockaddr_t *addr)
{
	if (!sock || !addr)
		return OVE_ERR_INVALID_PARAM;
	struct sockaddr_in sin;
	sockaddr_to_nuttx(addr, &sin);
	int r = psock_bind(PSOCK(sock), (struct sockaddr *)&sin, sizeof(sin));
	return r < 0 ? psockerr(r) : OVE_OK;
}

int ove_socket_listen(ove_socket_t sock, int backlog)
{
	if (!sock)
		return OVE_ERR_INVALID_PARAM;
	int r = psock_listen(PSOCK(sock), backlog);
	return r < 0 ? psockerr(r) : OVE_OK;
}

int ove_socket_accept(ove_socket_t sock, ove_socket_t *client, ove_socket_storage_t *client_storage,
		      uint64_t timeout_ns)
{
	if (!sock || !client || !client_storage)
		return OVE_ERR_INVALID_PARAM;
	struct ove_socket *cs = (struct ove_socket *)client_storage;
	if (!psock_ok(PSOCK(sock)))
		return OVE_ERR_NET_CLOSED;
	/* A non-blocking listener returns -EAGAIN when no connection is pending (the Linux
	 * personality parks and retries, and makes the accepted socket non-blocking itself). A
	 * blocking one honours the timeout. The accepted socket is blocking, as in POSIX. */
	if (!sock_nonblocking(sock) && !wait_ready(sock, OVE_SOCK_POLLIN, timeout_ns))
		return OVE_ERR_TIMEOUT;
	int _held;
	if (!net_op_begin(&_held))
		return OVE_ERR_TIMEOUT;
	int r = psock_accept(PSOCK(sock), NULL, NULL, PSOCK(cs), 0);
	net_op_end(_held);
	if (r < 0)
		return r == -EAGAIN ? OVE_ERR_TIMEOUT : psockerr(r);
	connect_state_reset(cs); /* the storage may hold a closed socket's leftovers */
	*client = cs;
	return OVE_OK;
}

int ove_socket_send(ove_socket_t sock, const void *data, size_t len, size_t *sent)
{
	if (!sock || !data)
		return OVE_ERR_INVALID_PARAM;
	if (!psock_ok(PSOCK(sock)))
		return OVE_ERR_NET_CLOSED;
	int _held;
	if (!net_op_begin(&_held))
		return OVE_ERR_TIMEOUT;
	ssize_t n = psock_send(PSOCK(sock), data, len, 0);
	net_op_end(_held);
	if (n < 0)
		return psockerr((int)n);
	if (sent)
		*sent = (size_t)n;
	return OVE_OK;
}

int ove_socket_recv(ove_socket_t sock, void *buf, size_t len, size_t *received, uint64_t timeout_ns)
{
	if (!sock || !buf)
		return OVE_ERR_INVALID_PARAM;
	if (!psock_ok(PSOCK(sock)))
		return OVE_ERR_NET_CLOSED;
	if (len == 0 && PSOCK(sock)->s_type == SOCK_DGRAM)
		return OVE_ERR_INVALID_PARAM;
	int flags = 0;
	if (!sock_nonblocking(sock) && timeout_ns != OVE_WAIT_FOREVER) {
		if (!wait_ready(sock, OVE_SOCK_POLLIN, timeout_ns))
			return OVE_ERR_TIMEOUT;
		flags = MSG_DONTWAIT;
	}
	int _held;
	if (!net_op_begin(&_held))
		return OVE_ERR_TIMEOUT;
	ssize_t n = psock_recvfrom(PSOCK(sock), buf, len, flags, NULL, NULL);
	net_op_end(_held);
	if (n < 0)
		return psockerr((int)n);
	if (n == 0 && PSOCK(sock)->s_type != SOCK_DGRAM)
		return OVE_ERR_NET_CLOSED;
	if (received)
		*received = (size_t)n;
	return OVE_OK;
}

int ove_socket_sendto(ove_socket_t sock, const void *data, size_t len, size_t *sent,
		      const ove_sockaddr_t *dest)
{
	if (!sock || !data || !dest)
		return OVE_ERR_INVALID_PARAM;
	struct sockaddr_in sin;
	sockaddr_to_nuttx(dest, &sin);
	if (!psock_ok(PSOCK(sock)))
		return OVE_ERR_NET_CLOSED;
	int _held;
	if (!net_op_begin(&_held))
		return OVE_ERR_TIMEOUT;
	ssize_t n = psock_sendto(PSOCK(sock), data, len, 0, (struct sockaddr *)&sin, sizeof(sin));
	net_op_end(_held);
	if (n < 0)
		return psockerr((int)n);
	if (sent)
		*sent = (size_t)n;
	return OVE_OK;
}

#if defined(CONFIG_OVE_LINUX_NET)
int ove_net_set_reuseaddr(ove_socket_t sock, int enabled)
{
#ifdef CONFIG_NET_SOCKOPTS
	if (!psock_ok(PSOCK(sock)))
		return OVE_ERR_NET_CLOSED;
	int r = psock_setsockopt(PSOCK(sock), SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));
	return r < 0 ? psockerr(r) : OVE_OK;
#else
	(void)sock;
	(void)enabled;
	return OVE_ERR_NOT_SUPPORTED;
#endif
}

int ove_net_tcp_info(ove_socket_t sock, lxp_tcp_info_t *info)
{
#if defined(CONFIG_NET_SOCKOPTS) && defined(CONFIG_NET_TCPPROTO_OPTIONS)
	if (!psock_ok(PSOCK(sock)))
		return OVE_ERR_NET_CLOSED;

	/* TCP_MAXSEG also returns a default before a peer has connected. */
	struct sockaddr_in peer;
	socklen_t len = sizeof(peer);
	int r = psock_getpeername(PSOCK(sock), (struct sockaddr *)&peer, &len);
	if (r == -ENOTCONN)
		return OVE_ERR_NOT_SUPPORTED;
	if (r == 0) {
		int mss = 0;
		len = sizeof(mss);
		r = psock_getsockopt(PSOCK(sock), IPPROTO_TCP, TCP_MAXSEG, &mss, &len);
		if (r == 0) {
			if (len != sizeof(mss) || mss <= 0)
				return OVE_ERR_NOT_SUPPORTED;
			info->snd_mss = (uint32_t)mss;
			return OVE_OK;
		}
	}
	if (r == -ENOPROTOOPT || r == -EOPNOTSUPP)
		return OVE_ERR_NOT_SUPPORTED;
	int err = psockerr(r);
	return err == OVE_ERR_NOT_SUPPORTED ? OVE_ERR_IO : err;
#else
	(void)sock;
	(void)info;
	return OVE_ERR_NOT_SUPPORTED;
#endif
}

int ove_net_buffer(ove_socket_t sock, ove_sock_type_t type, int tx, int *bytes)
{
	if (!psock_ok(PSOCK(sock)))
		return OVE_ERR_NET_CLOSED;
#ifndef CONFIG_NET_UDP_WRITE_BUFFERS
	if (type == OVE_SOCK_DGRAM && tx) {
		/* Unbuffered UDP FIONSPACE reports the fixed minimum UDP MSS. */
		int size = 0;
		int r = psock_ioctl(PSOCK(sock), FIONSPACE, (unsigned long)&size);
		return r < 0 ? psockerr(r) : ove_net_fixed_buffer(bytes, size);
	}
#endif
#ifndef CONFIG_NET_TCP_WRITE_BUFFERS
	if (type == OVE_SOCK_STREAM && tx)
		return OVE_ERR_NOT_SUPPORTED;
#endif
	/* Buffered sockets share the throttled IOB pool even with a per-socket limit. */
	int64_t pool = (int64_t)(CONFIG_IOB_NBUFFERS - CONFIG_IOB_THROTTLE) * CONFIG_IOB_BUFSIZE;
	int limit = tx ? CONFIG_NET_SEND_BUFSIZE : CONFIG_NET_RECV_BUFSIZE;
	return ove_net_fixed_buffer(bytes, limit && limit < pool ? limit : pool);
}

int ove_net_recv_dgram(ove_socket_t sock, void *buf, size_t len, size_t *full, ove_sockaddr_t *src,
		       int peek)
{
	if (!psock_ok(PSOCK(sock)))
		return OVE_ERR_NET_CLOSED;
	/* FIONREAD sees only the first packet. Keep the queue stable until
	 * recvfrom distinguishes an empty packet from an empty queue. */
	if ((in_handler() ? net_trylock() : net_lock()) < 0)
		return OVE_ERR_TIMEOUT;
	int size = 0;
	ssize_t n = psock_ioctl(PSOCK(sock), FIONREAD, (unsigned long)&size);
	struct sockaddr_in sin;
	socklen_t slen = sizeof(sin);
	if (n >= 0) {
		int flags = MSG_DONTWAIT | (peek ? MSG_PEEK : 0);
		n = psock_recvfrom(PSOCK(sock), buf, len, flags, (struct sockaddr *)&sin, &slen);
	}
	net_unlock();
	if (n < 0)
		return psockerr((int)n);
	*full = (size_t)size;
	if (src)
		nuttx_to_sockaddr(&sin, src);
	return OVE_OK;
}
#endif

int ove_socket_recvfrom(ove_socket_t sock, void *buf, size_t len, size_t *received,
			ove_sockaddr_t *src, uint64_t timeout_ns)
{
	if (!sock || !buf)
		return OVE_ERR_INVALID_PARAM;
	struct sockaddr_in sin = {0};
	socklen_t slen = sizeof(sin);
	if (!psock_ok(PSOCK(sock)))
		return OVE_ERR_NET_CLOSED;
	if (len == 0 && PSOCK(sock)->s_type == SOCK_DGRAM)
		return OVE_ERR_INVALID_PARAM;
	int flags = 0;
	if (!sock_nonblocking(sock) && timeout_ns != OVE_WAIT_FOREVER) {
		if (!wait_ready(sock, OVE_SOCK_POLLIN, timeout_ns))
			return OVE_ERR_TIMEOUT;
		flags = MSG_DONTWAIT;
	}
	int _held;
	if (!net_op_begin(&_held))
		return OVE_ERR_TIMEOUT;
	ssize_t n = psock_recvfrom(PSOCK(sock), buf, len, flags, (struct sockaddr *)&sin, &slen);
	net_op_end(_held);
	if (n < 0)
		return psockerr((int)n);
	if (n == 0 && PSOCK(sock)->s_type != SOCK_DGRAM)
		return OVE_ERR_NET_CLOSED;
	if (n == 0 && src && (sin.sin_family != AF_INET || slen < sizeof(sin)))
		return OVE_ERR_IO;
	if (received)
		*received = (size_t)n;
	if (src)
		nuttx_to_sockaddr(&sin, src);
	return OVE_OK;
}

/* ---------- Non-blocking readiness (drives the Linux-personality park/retry) ---------- */

int ove_socket_set_nonblock(ove_socket_t sock, int nonblock)
{
	if (!sock)
		return OVE_ERR_INVALID_PARAM;
	int on = nonblock ? 1 : 0;
	if (!psock_ok(PSOCK(sock)))
		return OVE_ERR_NET_CLOSED;
	int r = psock_ioctl(PSOCK(sock), FIONBIO, &on);
	return r < 0 ? psockerr(r) : OVE_OK;
}

/* One readiness probe, without waiting: the OVE_SOCK_POLL* bits that are ready. */
static unsigned poll_once(ove_socket_t sock, unsigned events)
{
	if (!psock_ok(PSOCK(sock)))
		return OVE_SOCK_POLLHUP;
	/* Fire a deferred connect (stashed by ove_socket_connect in the handler) now that we run in
	 * the coordinator thread, where the connect's completion-wait is legal. Only in thread mode:
	 * the guest may also poll() the connecting fd from the handler, which must NOT initiate. */
	if (sock->connect_state == CONNECT_DEFERRED && !in_handler()) {
		sock->connect_state = CONNECT_IDLE;
		struct sockaddr_in csin;
		memset(&csin, 0, sizeof(csin));
		csin.sin_family = AF_INET;
		memcpy(&csin.sin_addr.s_addr, sock->caddr, 4);
		csin.sin_port = htons(sock->cport);
		int cr = psock_connect(PSOCK(sock), (struct sockaddr *)&csin, sizeof(csin));
		/* -EINPROGRESS is expected: readiness is reported by the probe below (and
		 * subsequent polls), and the module reads SO_ERROR via ove_socket_get_error to
		 * finalize. A connect that fails outright leaves nothing in SO_ERROR, so keep its
		 * errno for ove_socket_get_error, or the module would take it for connected. */
		if (cr == -EINPROGRESS)
			sock->connect_state = CONNECT_INFLIGHT;
		else if (cr < 0)
			connect_failed(sock, -cr);
	}
	/* One-shot readiness probe on the raw socket (no fd). CRITICAL: cb == NULL so that if
	 * the socket becomes ready between setup and teardown, poll_notify() sees a NULL cb and
	 * does NOT call back into this (soon-to-be-gone) stack frame — it only writes revents.
	 * psock_poll(setup=true) evaluates current readiness into fds.revents; tear it straight
	 * back down (only if setup succeeded — a failed setup leaves fds.priv NULL). No sem
	 * needed since we never wait. */
	struct pollfd fds;
	memset(&fds, 0, sizeof(fds));
	fds.fd = -1;
	if (events & OVE_SOCK_POLLIN)
		fds.events |= POLLIN;
	if (events & OVE_SOCK_POLLOUT)
		fds.events |= POLLOUT;
	int _held;
	if (!net_op_begin(&_held))
		return 0; /* contended in handler: report not-ready, coordinator re-polls */
	int r = psock_poll(PSOCK(sock), &fds, true);
	unsigned re = (r < 0) ? (unsigned)POLLERR : (unsigned)fds.revents;
	if (r >= 0)
		psock_poll(PSOCK(sock), &fds, false);
	/* Settle an in-flight connect once it stops pending. A refused one leaves SO_ERROR clear
	 * (NuttX's TCP monitor only drops the connected flag on the peer's reset), so a socket
	 * that is ready yet has no peer did not connect: report it as refused. */
	if (sock->connect_state == CONNECT_INFLIGHT && (re & (POLLOUT | POLLERR | POLLHUP))) {
		struct sockaddr_in peer;
		socklen_t peer_len = sizeof(peer);
		sock->connect_state = CONNECT_IDLE;
		if (psock_getpeername(PSOCK(sock), (struct sockaddr *)&peer, &peer_len) ==
		    -ENOTCONN)
			connect_failed(sock, ECONNREFUSED);
	}
	net_op_end(_held);

	unsigned out = 0;
	if (re & POLLIN)
		out |= OVE_SOCK_POLLIN;
	if (re & POLLOUT)
		out |= OVE_SOCK_POLLOUT;
	if (re & POLLERR)
		out |= OVE_SOCK_POLLERR;
	if (re & POLLHUP)
		out |= OVE_SOCK_POLLHUP;
	if (sock->connect_errno)
		out |= OVE_SOCK_POLLERR;
	return out;
}

int ove_socket_poll(ove_socket_t sock, unsigned events, unsigned *revents, uint64_t timeout_ns)
{
	if (!sock)
		return OVE_ERR_INVALID_PARAM;
	unsigned ready = events | OVE_SOCK_POLLERR | OVE_SOCK_POLLHUP;
	unsigned out = poll_once(sock, events);
	/* A finite timeout from a thread waits for readiness; 0 (the Linux personality's polls)
	 * and OVE_WAIT_FOREVER probe once, as before. */
	if (!(out & ready) && timeout_ns != 0 && timeout_ns != OVE_WAIT_FOREVER && !in_handler()) {
		uint64_t deadline = ove_time_now_steady_ns() + timeout_ns;
		while (!(out & ready) && ove_time_now_steady_ns() < deadline) {
			usleep(10000);
			out = poll_once(sock, events);
		}
	}
	if (revents)
		*revents = out;
	return OVE_OK;
}

int ove_socket_shutdown(ove_socket_t sock, int how)
{
	if (!sock)
		return OVE_ERR_INVALID_PARAM;
	int lh = (how == OVE_SHUT_RD) ? SHUT_RD : (how == OVE_SHUT_WR) ? SHUT_WR : SHUT_RDWR;
	if (!psock_ok(PSOCK(sock)))
		return OVE_ERR_NET_CLOSED;
	/* NuttX TCP drops replies in FIN_WAIT after a write shutdown. */
	if (how == OVE_SHUT_WR && PSOCK(sock)->s_type == SOCK_STREAM)
		return OVE_ERR_NOT_SUPPORTED;
	int r = psock_shutdown(PSOCK(sock), lh);
	return r < 0 ? psockerr(r) : OVE_OK;
}

int ove_socket_getsockname(ove_socket_t sock, ove_sockaddr_t *addr)
{
	if (!sock || !addr)
		return OVE_ERR_INVALID_PARAM;
	struct sockaddr_in sin;
	socklen_t sl = sizeof(sin);
	if (!psock_ok(PSOCK(sock)))
		return OVE_ERR_NET_CLOSED;
	int r = psock_getsockname(PSOCK(sock), (struct sockaddr *)&sin, &sl);
	if (r < 0)
		return psockerr(r);
	nuttx_to_sockaddr(&sin, addr);
	return OVE_OK;
}

int ove_socket_getpeername(ove_socket_t sock, ove_sockaddr_t *addr)
{
	if (!sock || !addr)
		return OVE_ERR_INVALID_PARAM;
	struct sockaddr_in sin;
	socklen_t sl = sizeof(sin);
	if (!psock_ok(PSOCK(sock)))
		return OVE_ERR_NET_CLOSED;
	int r = psock_getpeername(PSOCK(sock), (struct sockaddr *)&sin, &sl);
	if (r < 0)
		return psockerr(r);
	nuttx_to_sockaddr(&sin, addr);
	return OVE_OK;
}

int ove_socket_get_error(ove_socket_t sock)
{
	if (!sock)
		return OVE_ERR_INVALID_PARAM;
	int soerr = 0;
	socklen_t sl = sizeof(soerr);
	if (sock->connect_errno) {
		int deferred = sock->connect_errno;
		sock->connect_errno = 0;
		return errno_to_ove(deferred);
	}
	if (!psock_ok(PSOCK(sock)))
		return OVE_ERR_NET_CLOSED;
	int r = psock_getsockopt(PSOCK(sock), SOL_SOCKET, SO_ERROR, &soerr, &sl);
	if (r < 0)
		return psockerr(r);
	return soerr ? errno_to_ove(soerr) : OVE_OK;
}

/* ---------- DNS ---------- */

int ove_dns_resolve(const char *hostname, ove_sockaddr_t *addr, uint64_t timeout_ns)
{
	(void)timeout_ns;
	if (!hostname || !addr)
		return OVE_ERR_INVALID_PARAM;

	struct addrinfo hints, *res;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;

	int rc = getaddrinfo(hostname, NULL, &hints, &res);
	if (rc != 0)
		return OVE_ERR_NET_DNS_FAIL;

	memset(addr, 0, sizeof(*addr));
	addr->family = OVE_AF_INET;
	struct sockaddr_in *sin = (struct sockaddr_in *)res->ai_addr;
	memcpy(addr->addr, &sin->sin_addr, 4);
	freeaddrinfo(res);
	return OVE_OK;
}

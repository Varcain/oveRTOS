/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/**
 * @file net.hpp
 * @brief RAII networking: sockets, network interface, DNS
 *
 * On FreeRTOS, resolve names from an application task outside the lwIP
 * core lock. Before TCP/IP startup completes, only IPv4 literals and
 * localhost (with loopback enabled) resolve. Other names fail with a
 * DNS error. Calls serialize after startup. The timeout covers only
 * the completion wait and excludes mutex waits. Finite waits round up
 * to ticks and saturate at portMAX_DELAY - 1. Zero selects ten seconds.
 * Encoded FOREVER requires native INCLUDE_vTaskSuspend=1 for indefinite
 * waiting. Other engines use their own DNS timeout policies.
 */

#pragma once

#include <ove/net.h>
#include <ove/types.hpp>
#include <ove/error.hpp>
#include <cstdlib>

#ifndef CONFIG_OVE_ZERO_HEAP
#include <cstddef>
#include <memory>
#include <new>
#endif

#ifdef CONFIG_OVE_NET

namespace ove
{

/* ── Address (value type, copyable) ─────────────────────────────── */

/**
 * @class Address
 * @brief Lightweight wrapper around `ove_sockaddr_t`.
 *
 * A copyable value type that holds an IP address and port.  Use the
 * `ipv4()` factory to construct from individual octets, or access the
 * `raw` member directly for advanced use.
 */
class Address
{
      public:
	/**
	 * @brief Default-constructs a zeroed address.
	 */
	Address() : raw{}
	{
	}

	/**
	 * @brief Creates an IPv4 address from individual octets and a port.
	 * @param[in] a    First octet.
	 * @param[in] b    Second octet.
	 * @param[in] c    Third octet.
	 * @param[in] d    Fourth octet.
	 * @param[in] port Port number in host byte order.
	 * @return A fully initialised `Address`.
	 */
	static Address ipv4(uint8_t a, uint8_t b, uint8_t c, uint8_t d, uint16_t port)
	{
		Address addr;
		ove_sockaddr_ipv4(&addr.raw, a, b, c, d, port);
		return addr;
	}

	/**
	 * @brief Returns the port in host byte order.
	 * @return Port number.
	 */
	uint16_t port() const
	{
		return raw.port;
	}

	/**
	 * @brief Sets the port, returning a reference for chaining.
	 *
	 * Fluent-builder style, matching @ref NetIfConfig.  Useful when an
	 * @ref Address was constructed without a port (e.g. from a DNS
	 * resolution result) and you want to attach one inline.
	 * @code
	 * auto a = ove::Address::ipv4(192, 168, 0, 1, 0).set_port(8080);
	 * @endcode
	 *
	 * @param[in] p Port number in host byte order.
	 */
	Address &set_port(uint16_t p)
	{
		raw.port = p;
		return *this;
	}

	/** @brief The underlying C sockaddr. */
	ove_sockaddr_t raw;
};

/* ── NetIfConfig (builder, copyable) ────────────────────────────── */

/**
 * @class NetIfConfig
 * @brief Builder for `ove_netif_config_t`.
 *
 * Wraps the C configuration struct and provides a fluent builder API.
 * The `raw` member can be passed directly to the C API if needed.
 */
class NetIfConfig
{
      public:
	/**
	 * @brief Default-constructs a zeroed configuration.
	 */
	NetIfConfig() : raw{}
	{
	}

	/**
	 * @brief Configures a static IP address.
	 * @param[in] ip   Static IP address.
	 * @param[in] mask Subnet mask.
	 * @param[in] gw   Default gateway.
	 * @return Reference to this object for chaining.
	 */
	NetIfConfig &static_ip(const Address &ip, const Address &mask, const Address &gw)
	{
		raw.use_dhcp = 0;
		raw.static_ip = ip.raw;
		raw.netmask = mask.raw;
		raw.gateway = gw.raw;
		return *this;
	}

	/**
	 * @brief Enables DHCP.
	 * @return Reference to this object for chaining.
	 */
	NetIfConfig &dhcp()
	{
		raw.use_dhcp = 1;
		return *this;
	}

	/**
	 * @brief Sets the DNS server address.
	 * @param[in] d DNS server address.
	 * @return Reference to this object for chaining.
	 */
	NetIfConfig &dns(const Address &d)
	{
		raw.dns = d.raw;
		return *this;
	}

	/** @brief The underlying C configuration struct. */
	ove_netif_config_t raw;
};

namespace detail
{
#ifdef CONFIG_OVE_ZERO_HEAP
/** Embedded backing for a pinned network owner. */
template <class T> using NetStorage = T;
#else
/** Release placement-constructed backing after native teardown. */
struct NetStorageDeleter {
	/** Destroy the backing object and free its storage. */
	template <class T> void operator()(T *ptr) const noexcept
	{
		std::destroy_at(ptr);
		std::free(ptr);
	}
};

/** Keep native addresses stable across owner moves. */
template <class T> using NetStorage = std::unique_ptr<T, NetStorageDeleter>;
#endif

/** Allocate backing on demand and publish only a successful native handle. */
template <class Handle, class Storage, class Start>
[[nodiscard]] Result<void> net_start(Handle &handle, NetStorage<Storage> &storage,
				     Start start) noexcept
{
	if (handle)
		return std::unexpected(Error::Busy);
#ifdef CONFIG_OVE_ZERO_HEAP
	auto *ptr = &storage;
#else
	if (!storage) {
		/* Some exception-free runtimes abort even on nothrow new failure. */
		static_assert(alignof(Storage) <= alignof(std::max_align_t));
		void *memory = std::malloc(sizeof(Storage));
		if (!memory)
			return std::unexpected(Error::NoMemory);
		storage.reset(::new (memory) Storage{});
	}
	auto *ptr = storage.get();
#endif
	Handle candidate{};
	const int rc = start(&candidate, ptr);
	if (rc != OVE_OK)
		return from_rc(rc);
	if (!candidate)
		return std::unexpected(Error::BadHandle);
	handle = candidate;
	return {};
}
} // namespace detail

/* ── NetIf (RAII network interface) ─────────────────────────────── */

/**
 * @class NetIf
 * @brief RAII wrapper around an oveRTOS network interface.
 *
 * Use up() to activate the link and down() to tear it down. Destruction
 * calls ove_netif_deinit() for an initialised interface. Serialize lifecycle
 * changes with all users of the interface. Until init() succeeds, up() and
 * get_addr() return Error::BadHandle.
 *
 * On FreeRTOS, competing or repeated up() calls return Error::Busy until
 * down() or destruction releases ownership. Destruction preserves connectivity.
 * On Zephyr, up returns Error::Busy during another setup, an address
 * change or an oveRTOS DNS lookup. Error::NetDnsFail can leave IP changes
 * in place and the previous DNS server unavailable.
 *
 * @note Non-copyable. Move-only when heap allocation is enabled.
 */
class NetIf
{
      public:
	/** @brief Initialise now. On failure call OVE_STATIC_INIT_ASSERT and abort if it returns. */
	NetIf()
	{
		if (auto status = init(); !status) {
			OVE_STATIC_INIT_ASSERT(status.has_value());
			std::abort();
		}
	}

	/** @brief Leave the interface empty until init() succeeds. */
	explicit NetIf(defer_init_t) noexcept
	{
	}

	/** @brief Initialise in place. Retry on failure. A live interface returns Error::Busy. */
	[[nodiscard]] Result<void> init() noexcept
	{
		return detail::net_start(handle_, storage_, ove_netif_init);
	}

	/**
	 * @brief De-initialises the network interface.
	 */
	~NetIf() noexcept
	{
		if (!handle_)
			return;
		ove_netif_deinit(handle_);
	}

	NetIf(const NetIf &) = delete;
	NetIf &operator=(const NetIf &) = delete;

#ifdef CONFIG_OVE_ZERO_HEAP
	NetIf(NetIf &&) = delete;
	NetIf &operator=(NetIf &&) = delete;
#else
	/**
	 * @brief Move constructor — transfers ownership of the handle and its
	 *        heap-allocated storage, so the C handle (which points into
	 *        that storage) stays valid across the move.
	 * @param other The source; its handle is set to null after the move.
	 */
	NetIf(NetIf &&other) noexcept : handle_(other.handle_), storage_(std::move(other.storage_))
	{
		other.handle_ = nullptr;
	}

	/**
	 * @brief Move-assignment operator — transfers ownership of the handle
	 *        and its heap-allocated storage.
	 * @param other The source; its handle is set to null after the move.
	 * @return Reference to this object.
	 */
	NetIf &operator=(NetIf &&other) noexcept
	{
		if (this != &other) {
			if (handle_)
				ove_netif_deinit(handle_);
			handle_ = other.handle_;
			storage_ = std::move(other.storage_);
			other.handle_ = nullptr;
		}
		return *this;
	}
#endif

	/**
	 * @brief Brings the network interface up.
	 * If FreeRTOS cannot reserve two lwIP mutexes and a mailbox or create
	 * the TCP/IP task, up releases the claim and returns Error::NoMemory.
	 * Retry up when resources are available.
	 * Zephyr static IPv4 setup needs an unambiguous non-link-local address.
	 * Before replacing it, stop all users of the old address, including
	 * incoming and outgoing connection attempts, and close sockets bound
	 * to it. Replacement returns `Error::Busy` for a tentative address or
	 * extra native address references. This check can miss users.
	 * With address conflict detection enabled, otherwise eligible
	 * replacements return `Error::NotSupported`.
	 * Native replacement failure can leave the interface without an address.
	 * @param[in] cfg Interface configuration (DHCP or static).
	 * @return Empty `Result<void>` on success; `unexpected` with the
	 *         appropriate @ref Error on failure.
	 */
	[[nodiscard]] Result<void> up(const NetIfConfig &cfg) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::BadHandle);
		return from_rc(ove_netif_up(handle_, &cfg.raw));
	}

	/**
	 * @brief Bring the link down without releasing the interface handle.
	 *
	 * Does nothing on an empty owner. Finish socket I/O before teardown.
	 * There is no guarantee that down() wakes a blocked socket operation.
	 */
	void down()
	{
		if (handle_)
			ove_netif_down(handle_);
	}

	/**
	 * @brief Query the current addresses of the network interface.
	 *
	 * Three out-params are kept (rather than folded into the Result
	 * value side) because callers commonly want to query a subset —
	 * each `Address*` may be @c nullptr to skip it.
	 *
	 * @param[out] ip      Current IP address (may be nullptr).
	 * @param[out] gateway Current gateway (may be nullptr).
	 * @param[out] netmask Current subnet mask (may be nullptr).
	 * @return Empty `Result<void>` on success; `unexpected` with the
	 *         appropriate @ref Error on failure.
	 */
	[[nodiscard]] Result<void> get_addr(Address *ip = nullptr, Address *gateway = nullptr,
					    Address *netmask = nullptr) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::BadHandle);
		return from_rc(ove_netif_get_addr(handle_, ip ? &ip->raw : nullptr,
						  gateway ? &gateway->raw : nullptr,
						  netmask ? &netmask->raw : nullptr));
	}

	/**
	 * @brief Returns `true` if the underlying handle is non-null.
	 * @return `true` when the interface was successfully initialised.
	 */
	bool valid() const
	{
		return handle_ != nullptr;
	}

	/**
	 * @brief Returns the raw oveRTOS network interface handle.
	 * @return The opaque `ove_netif_t` handle.
	 */
	ove_netif_t handle() const
	{
		return handle_;
	}

      private:
	ove_netif_t handle_{};
	/** Backing for the native handle. */
	detail::NetStorage<ove_netif_storage_t> storage_{};
};

/* ── Forward declaration for friend access ──────────────────────── */

class TcpListener;

/* ── TcpSocket (RAII TCP socket) ────────────────────────────────── */

/**
 * @class TcpSocket
 * @brief RAII wrapper around an oveRTOS TCP (stream) socket.
 *
 * While closed, connect() and I/O return Error::NetClosed. Serialize
 * lifecycle changes with all users. During TLS connect and, on success,
 * through session cleanup, keep the socket open, stationary and exclusive
 * to TLS.
 *
 * @note Non-copyable.  Move-only when heap allocation is enabled.
 */
class TcpSocket
{
      public:
	/** @brief Open now. On failure call OVE_STATIC_INIT_ASSERT and abort if it returns. */
	TcpSocket()
	{
		if (auto status = open(); !status) {
			OVE_STATIC_INIT_ASSERT(status.has_value());
			std::abort();
		}
	}

	/** @brief Leave the socket closed until open() succeeds. */
	explicit TcpSocket(defer_init_t) noexcept
	{
	}

	/** @brief Open or reopen in place. An open socket returns Error::Busy. */
	[[nodiscard]] Result<void> open() noexcept
	{
		return detail::net_start(handle_, storage_, [](auto *out, auto *storage) {
			return ove_socket_open(out, storage, OVE_AF_INET, OVE_SOCK_STREAM);
		});
	}

	/** @brief Close the socket if it is still open. */
	~TcpSocket() noexcept
	{
		close();
	}

	TcpSocket(const TcpSocket &) = delete;
	TcpSocket &operator=(const TcpSocket &) = delete;

#ifdef CONFIG_OVE_ZERO_HEAP
	TcpSocket(TcpSocket &&) = delete;
	TcpSocket &operator=(TcpSocket &&) = delete;
#else
	/**
	 * @brief Move constructor — transfers ownership of the socket and its
	 *        heap-allocated storage, so the C handle (which points into
	 *        that storage) stays valid across the move.
	 * @param other The source; left in a closed, null state after the move.
	 */
	TcpSocket(TcpSocket &&other) noexcept
		: handle_(other.handle_), storage_(std::move(other.storage_))
	{
		other.handle_ = nullptr;
	}

	/**
	 * @brief Move-assignment operator — transfers ownership of the socket
	 *        and its heap-allocated storage.
	 * @param other The source; left in a closed, null state after the move.
	 * @return Reference to this object.
	 */
	TcpSocket &operator=(TcpSocket &&other) noexcept
	{
		if (this != &other) {
			close();
			handle_ = other.handle_;
			storage_ = std::move(other.storage_);
			other.handle_ = nullptr;
		}
		return *this;
	}
#endif

	/**
	 * @brief Connects to a remote address.
	 * @param[in] addr    Remote address.
	 * @param[in] timeout Connect timeout (any `std::chrono::duration`
	 *                    unit; defaults to @c wait_forever).
	 * @return Empty `Result<void>` on success; `unexpected` with the
	 *         appropriate @ref Error on failure (`Error::Timeout`,
	 *         `Error::NetRefused`, `Error::NetUnreachable`, …).
	 */
	[[nodiscard]] Result<void> connect(const Address &addr,
					   std::chrono::nanoseconds timeout = wait_forever) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::NetClosed);
		return from_rc(ove_socket_connect(handle_, &addr.raw, to_timeout_ns(timeout)));
	}

	/**
	 * @brief Sends data on the connected socket.
	 *
	 * @param[in] data Pointer to data to send.
	 * @param[in] len  Number of bytes to attempt to send.
	 * @return On success, the number of bytes actually written
	 *         (may be less than @p len if the substrate decides to
	 *         commit a partial buffer).  On failure, an `unexpected`
	 *         @ref Error.
	 */
	[[nodiscard]] Result<size_t> send(const void *data, size_t len) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::NetClosed);
		size_t sent = 0;
		const int rc = ove_socket_send(handle_, data, len, &sent);
		return from_rc(rc, sent);
	}

	/**
	 * @brief Sends the entire buffer, looping over @ref send until every
	 *        byte is written.
	 *
	 * A single @ref send may commit only part of the buffer; this wrapper
	 * drives the partial-write loop so callers don't have to track the
	 * unsent tail themselves.
	 *
	 * @param[in] data Pointer to data to send.
	 * @param[in] len  Number of bytes to send.
	 * @return Empty `Result<void>` once all @p len bytes are written;
	 *         `unexpected` @ref Error on the first failing @ref send.
	 */
	[[nodiscard]] Result<void> send_all(const void *data, size_t len) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::NetClosed);
		const auto *p = static_cast<const uint8_t *>(data);
		size_t total = 0;
		while (total < len) {
			const auto r = send(p + total, len - total);
			if (!r)
				return std::unexpected(r.error());
			total += *r;
		}
		return {};
	}

	/**
	 * @brief Receives data from the connected socket.
	 *
	 * @param[out] buf     Buffer to receive into.
	 * @param[in]  len     Buffer size in bytes.
	 * @param[in]  timeout Receive timeout (any `std::chrono::duration`
	 *                     unit; defaults to @c wait_forever).
	 * @return On success, the number of bytes actually read (may be
	 *         less than @p len; never 0 — a clean peer close is
	 *         reported as `unexpected(Error::NetClosed)`).
	 */
	[[nodiscard]] Result<size_t> recv(void *buf, size_t len,
					  std::chrono::nanoseconds timeout = wait_forever) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::NetClosed);
		size_t received = 0;
		const int rc =
			ove_socket_recv(handle_, buf, len, &received, to_timeout_ns(timeout));
		return from_rc(rc, received);
	}

	/**
	 * @brief Close the socket if open. Finish I/O before closing.
	 *
	 * Closing is not a portable way to wake a blocked sender or receiver.
	 */
	void close()
	{
		if (handle_) {
			ove_socket_close(handle_);
			handle_ = nullptr;
		}
	}

	/**
	 * @brief Returns `true` if the socket is open.
	 * @return Socket open state.
	 */
	bool is_open() const
	{
		return handle_ != nullptr;
	}

	/**
	 * @brief Returns the raw oveRTOS socket handle.
	 * @return The opaque `ove_socket_t` handle.
	 */
	ove_socket_t handle() const
	{
		return handle_;
	}

      private:
	friend class TcpListener;

	ove_socket_t handle_{};
	/** Backing for the native handle. */
	detail::NetStorage<ove_socket_storage_t> storage_{};
};

/* ── UdpSocket (RAII UDP socket) ────────────────────────────────── */

/**
 * @class UdpSocket
 * @brief RAII wrapper around an oveRTOS UDP (datagram) socket.
 *
 * Serialize lifecycle changes with all users of the socket. While closed,
 * bind(), send_to() and recv_from() return Error::NetClosed.
 *
 * @note Non-copyable. Move-only when heap allocation is enabled.
 */
class UdpSocket
{
      public:
	/** @brief Open now. On failure call OVE_STATIC_INIT_ASSERT and abort if it returns. */
	UdpSocket()
	{
		if (auto status = open(); !status) {
			OVE_STATIC_INIT_ASSERT(status.has_value());
			std::abort();
		}
	}

	/** @brief Leave the socket closed until open() succeeds. */
	explicit UdpSocket(defer_init_t) noexcept
	{
	}

	/** @brief Open or reopen in place. An open socket returns Error::Busy. */
	[[nodiscard]] Result<void> open() noexcept
	{
		return detail::net_start(handle_, storage_, [](auto *out, auto *storage) {
			return ove_socket_open(out, storage, OVE_AF_INET, OVE_SOCK_DGRAM);
		});
	}

	/** @brief Close the socket if it is still open. */
	~UdpSocket() noexcept
	{
		close();
	}

	UdpSocket(const UdpSocket &) = delete;
	UdpSocket &operator=(const UdpSocket &) = delete;

#ifdef CONFIG_OVE_ZERO_HEAP
	UdpSocket(UdpSocket &&) = delete;
	UdpSocket &operator=(UdpSocket &&) = delete;
#else
	/**
	 * @brief Move constructor — transfers ownership of the socket and its
	 *        heap-allocated storage, so the C handle (which points into
	 *        that storage) stays valid across the move.
	 * @param other The source; left in a closed, null state after the move.
	 */
	UdpSocket(UdpSocket &&other) noexcept
		: handle_(other.handle_), storage_(std::move(other.storage_))
	{
		other.handle_ = nullptr;
	}

	/**
	 * @brief Move-assignment operator — transfers ownership of the socket
	 *        and its heap-allocated storage.
	 * @param other The source; left in a closed, null state after the move.
	 * @return Reference to this object.
	 */
	UdpSocket &operator=(UdpSocket &&other) noexcept
	{
		if (this != &other) {
			close();
			handle_ = other.handle_;
			storage_ = std::move(other.storage_);
			other.handle_ = nullptr;
		}
		return *this;
	}
#endif

	/**
	 * @brief Binds the socket to a local address.
	 * @param[in] addr Local address to bind.
	 * @return Empty `Result<void>` on success; `unexpected` with the
	 *         appropriate @ref Error on failure
	 *         (`Error::NetAddrInUse`, …).
	 */
	[[nodiscard]] Result<void> bind(const Address &addr) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::NetClosed);
		return from_rc(ove_socket_bind(handle_, &addr.raw));
	}

	/**
	 * @brief Sends a datagram to a specific destination.
	 *
	 * @param[in] data Pointer to data to send.
	 * @param[in] len  Number of bytes to send.
	 * @param[in] dest Destination address.
	 * @return On success, the number of bytes actually sent.  On
	 *         failure, an `unexpected` @ref Error.
	 */
	[[nodiscard]] Result<size_t> send_to(const void *data, size_t len,
					     const Address &dest) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::NetClosed);
		size_t sent = 0;
		const int rc = ove_socket_sendto(handle_, data, len, &sent, &dest.raw);
		return from_rc(rc, sent);
	}

	/**
	 * @brief Receives a datagram and the sender's address.
	 *
	 * An empty datagram succeeds with a count of zero. A zero-length
	 * buffer returns `Error::InvalidParam` without consuming a datagram.
	 *
	 * @param[out] buf     Buffer to receive into.
	 * @param[in]  len     Buffer size in bytes.
	 * @param[out] src     Filled with the sender's address on success
	 *                     (may be @c nullptr to ignore).  Kept as an
	 *                     out-param rather than folded into the
	 *                     `Result` value side so the byte-count is
	 *                     the natural success payload.
	 * @param[in]  timeout Receive timeout (any `std::chrono::duration`
	 *                     unit; defaults to @c wait_forever).
	 * @return On success, the number of bytes received.  On failure,
	 *         an `unexpected` @ref Error.
	 */
	[[nodiscard]] Result<size_t>
	recv_from(void *buf, size_t len, Address *src = nullptr,
		  std::chrono::nanoseconds timeout = wait_forever) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::NetClosed);
		size_t received = 0;
		const int rc = ove_socket_recvfrom(handle_, buf, len, &received,
						   src ? &src->raw : nullptr,
						   to_timeout_ns(timeout));
		return from_rc(rc, received);
	}

	/**
	 * @brief Close the socket if open. Finish I/O before closing.
	 *
	 * Closing is not a portable way to wake a blocked receiver.
	 */
	void close()
	{
		if (handle_) {
			ove_socket_close(handle_);
			handle_ = nullptr;
		}
	}

	/**
	 * @brief Returns `true` if the socket is open.
	 * @return Socket open state.
	 */
	bool is_open() const
	{
		return handle_ != nullptr;
	}

	/**
	 * @brief Returns the raw oveRTOS socket handle.
	 * @return The opaque `ove_socket_t` handle.
	 */
	ove_socket_t handle() const
	{
		return handle_;
	}

      private:
	ove_socket_t handle_{};
	/** Backing for the native handle. */
	detail::NetStorage<ove_socket_storage_t> storage_{};
};

/* ── TcpListener (RAII listening socket) ────────────────────────── */

/**
 * @class TcpListener
 * @brief RAII wrapper around an oveRTOS TCP listening socket.
 *
 * After opening, call bind() and listen() before accept(). While closed,
 * these operations return Error::NetClosed. Serialize lifecycle changes
 * with all users of the listener and the destination socket.
 *
 * @note Non-copyable.  Move-only when heap allocation is enabled.
 */
class TcpListener
{
      public:
	/** @brief Open now. On failure call OVE_STATIC_INIT_ASSERT and abort if it returns. */
	TcpListener()
	{
		if (auto status = open(); !status) {
			OVE_STATIC_INIT_ASSERT(status.has_value());
			std::abort();
		}
	}

	/** @brief Leave the socket closed until open() succeeds. */
	explicit TcpListener(defer_init_t) noexcept
	{
	}

	/** @brief Open or reopen in place. An open socket returns Error::Busy. */
	[[nodiscard]] Result<void> open() noexcept
	{
		return detail::net_start(handle_, storage_, [](auto *out, auto *storage) {
			return ove_socket_open(out, storage, OVE_AF_INET, OVE_SOCK_STREAM);
		});
	}

	/** @brief Close the socket if it is still open. */
	~TcpListener() noexcept
	{
		close();
	}

	TcpListener(const TcpListener &) = delete;
	TcpListener &operator=(const TcpListener &) = delete;

#ifdef CONFIG_OVE_ZERO_HEAP
	TcpListener(TcpListener &&) = delete;
	TcpListener &operator=(TcpListener &&) = delete;
#else
	/**
	 * @brief Move constructor — transfers ownership of the socket and its
	 *        heap-allocated storage, so the C handle (which points into
	 *        that storage) stays valid across the move.
	 * @param other The source; left in a closed, null state after the move.
	 */
	TcpListener(TcpListener &&other) noexcept
		: handle_(other.handle_), storage_(std::move(other.storage_))
	{
		other.handle_ = nullptr;
	}

	/**
	 * @brief Move-assignment operator — transfers ownership of the socket
	 *        and its heap-allocated storage.
	 * @param other The source; left in a closed, null state after the move.
	 * @return Reference to this object.
	 */
	TcpListener &operator=(TcpListener &&other) noexcept
	{
		if (this != &other) {
			close();
			handle_ = other.handle_;
			storage_ = std::move(other.storage_);
			other.handle_ = nullptr;
		}
		return *this;
	}
#endif

	/**
	 * @brief Binds the socket to a local address.
	 * @param[in] addr Local address to bind.
	 * @return Empty `Result<void>` on success; `unexpected` with the
	 *         appropriate @ref Error on failure
	 *         (`Error::NetAddrInUse`, …).
	 */
	[[nodiscard]] Result<void> bind(const Address &addr) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::NetClosed);
		return from_rc(ove_socket_bind(handle_, &addr.raw));
	}

	/**
	 * @brief Marks the socket as listening for incoming connections.
	 * @param[in] backlog Maximum pending connection queue length.
	 * @return Empty `Result<void>` on success; `unexpected` with the
	 *         appropriate @ref Error on failure.
	 */
	[[nodiscard]] Result<void> listen(int backlog = 4) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::NetClosed);
		return from_rc(ove_socket_listen(handle_, backlog));
	}

	/**
	 * @brief Accepts an incoming connection.
	 *
	 * Pass a closed client, e.g. `TcpSocket client{defer_init};`.
	 * A closed listener returns Error::NetClosed first. Otherwise an open
	 * client returns Error::Busy without replacing its connection. A closed
	 * client remains closed on failure and owns the connection on success.
	 *
	 * @param[in,out] client Receives the accepted connection.
	 * @param[in]  timeout Accept timeout (any `std::chrono::duration`
	 *                     unit; defaults to @c wait_forever).
	 * @return Empty `Result<void>` on success; `unexpected`
	 *         @ref Error on failure (typically `Error::Timeout` or
	 *         `Error::NetClosed`).
	 */
	[[nodiscard]] Result<void> accept(TcpSocket &client,
					  std::chrono::nanoseconds timeout = wait_forever) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::NetClosed);
		return detail::net_start(client.handle_, client.storage_,
					 [this, timeout](auto *out, auto *storage) {
						 return ove_socket_accept(handle_, out, storage,
									  to_timeout_ns(timeout));
					 });
	}

	/**
	 * @brief Close the listener if open. Finish accept() before closing.
	 *
	 * Closing leaves accepted sockets intact and does not guarantee that
	 * a blocked accept() on another thread will wake.
	 */
	void close()
	{
		if (handle_) {
			ove_socket_close(handle_);
			handle_ = nullptr;
		}
	}

	/**
	 * @brief Returns `true` if the listening socket is open.
	 * @return Socket open state.
	 */
	bool is_open() const
	{
		return handle_ != nullptr;
	}

	/**
	 * @brief Returns the raw oveRTOS socket handle.
	 * @return The opaque `ove_socket_t` handle.
	 */
	ove_socket_t handle() const
	{
		return handle_;
	}

      private:
	ove_socket_t handle_{};
	/** Backing for the native handle. */
	detail::NetStorage<ove_socket_storage_t> storage_{};
};

/* ── DNS ────────────────────────────────────────────────────────── */

/**
 * @namespace ove::dns
 * @brief DNS resolution helpers.
 *
 * Available when `CONFIG_OVE_NET` is enabled.
 */
namespace dns
{

/**
 * @brief Resolves a hostname to an address.
 *
 * @param[in] hostname Null-terminated hostname string.
 * @param[in] timeout  Resolve timeout (any `std::chrono::duration`
 *                     unit; defaults to 5 seconds).
 * @return On success, the resolved @ref Address.  On failure, an
 *         `unexpected` @ref Error (`Error::NetDnsFail`,
 *         `Error::Timeout`, …).
 */
[[nodiscard]] inline Result<Address>
resolve(const char *hostname, std::chrono::nanoseconds timeout = std::chrono::seconds{5}) noexcept
{
	Address addr;
	const int rc = ove_dns_resolve(hostname, &addr.raw, to_timeout_ns(timeout));
	return from_rc(rc, addr);
}

} /* namespace dns */

} /* namespace ove */

#endif /* CONFIG_OVE_NET */

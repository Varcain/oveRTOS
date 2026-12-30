/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/**
 * @file net_tls.hpp
 * @brief RAII wrapper for TLS/SSL sessions (mbedTLS)
 */

#pragma once

#include <ove/net_tls.h>
#include <ove/net.hpp>
#include <ove/types.hpp>
#include <ove/error.hpp>

#ifdef CONFIG_OVE_NET_TLS

namespace ove::tls
{

/**
 * @namespace ove::tls
 * @brief TLS session wrapper over mbedTLS. Provides handshake, send, recv, and
 *        close on top of a connected `ove::TcpSocket`.
 *
 * Available when `CONFIG_OVE_NET_TLS` is enabled.
 */

/**
 * @brief TLS session configuration. Supply a CA certificate and hostname
 * for peer verification. For mutual TLS, also supply a client certificate
 * and its matching private key.
 */
struct Config {
	const unsigned char *ca_cert{}; /**< PEM/DER CA certificate. */
	size_t ca_cert_len{};		/**< Certificate length (incl NUL for PEM). */
	const char *hostname{};		/**< Server name for SNI and certificate verification. */
	const unsigned char *client_cert{}; /**< PEM chain (leaf first) or one DER certificate. */
	size_t client_cert_len{};	    /**< Client certificate length (incl NUL for PEM). */
	const unsigned char
		*client_key{};	 /**< PEM/DER unencrypted client private key (nullptr to skip). */
	size_t client_key_len{}; /**< Client key length (incl NUL for PEM). */
};

/**
 * @class Session
 * @brief RAII wrapper around an oveRTOS TLS session.
 *
 * Use connect() to initialise TLS and perform the handshake. Serialize all
 * operations on this session. Destruction frees TLS resources silently.
 * Call close() first to attempt a TLS shutdown notification. After a fatal
 * TLS error or peer shutdown, I/O returns Error::NetClosed and close()
 * releases resources silently.
 */
class Session
{
      public:
	Session() noexcept = default;

	~Session() noexcept
	{
		if (handle_)
			release(handle_);
	}

	Session(const Session &) = delete;
	Session &operator=(const Session &) = delete;
	Session(Session &&) = delete;
	Session &operator=(Session &&) = delete;

	/**
	 * @brief Establish TLS over a connected TCP socket.
	 *
	 * The caller must keep @p sock alive, open, unmoved and exclusively
	 * available to this session during connect() and, on success, until
	 * close() or destruction completes. Declare the socket first so it
	 * outlives the session.
	 *
	 * @return Error::Busy if already connected, Error::NetClosed for a
	 * closed socket, or the setup or handshake error on failure.
	 */
	[[nodiscard]] Result<void> connect(TcpSocket &sock, const Config &cfg) noexcept
	{
		if (handle_)
			return std::unexpected(Error::Busy);
		if (!sock.is_open() || !sock.handle())
			return std::unexpected(Error::NetClosed);

		ove_tls_t session{};
#ifdef CONFIG_OVE_ZERO_HEAP
		int rc = ove_tls_init(&session, &storage_);
#else
		int rc = ove_tls_create(&session);
#endif
		if (rc != OVE_OK)
			return from_rc(rc);
		if (!session)
			return std::unexpected(Error::BadHandle);

		const ove_tls_config_t c{cfg.ca_cert,	      cfg.ca_cert_len,
					 cfg.hostname,	      cfg.client_cert,
					 cfg.client_cert_len, cfg.client_key,
					 cfg.client_key_len,  0};
		rc = ove_tls_handshake(session, sock.handle(), &c);
		if (rc != OVE_OK) {
			release(session);
			return from_rc(rc);
		}
		handle_ = session;
		return {};
	}

	/**
	 * @brief Send encrypted bytes over the TLS session.
	 *
	 * Sends at most one TLS record. The payload can be smaller than
	 * CONFIG_OVE_NET_TLS_OUT_CONTENT_LEN (4096 bytes by default).
	 * Use the returned count to send any remaining bytes.
	 *
	 * @param[in] data Buffer to send.
	 * @param[in] len  Buffer length in bytes.
	 * @return On success, the number of bytes actually sent.  On
	 *         failure, an `unexpected` @ref Error (`Error::NoMemory`
	 *         for an explicit mbedTLS allocation failure).
	 */
	[[nodiscard]] Result<size_t> send(const void *data, size_t len) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::NetClosed);
		size_t sent = 0;
		const int rc = ove_tls_send(handle_, data, len, &sent);
		return from_rc(rc, sent);
	}

	/**
	 * @brief Receive decrypted bytes from the TLS session.
	 *
	 * @param[out] buf Destination buffer.
	 * @param[in]  len Buffer capacity in bytes.
	 * @return On success, the number of bytes received.  On failure,
	 *         an `unexpected` @ref Error (`Error::NetClosed` for a
	 *         clean TLS shutdown, `Error::NoMemory` for an explicit
	 *         mbedTLS allocation failure).
	 */
	[[nodiscard]] Result<size_t> recv(void *buf, size_t len) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::NetClosed);
		size_t received = 0;
		const int rc = ove_tls_recv(handle_, buf, len, &received);
		return from_rc(rc, received);
	}

	/** @brief Attempt close_notify and release TLS resources. Leave the TCP socket open. */
	void close() noexcept
	{
		if (!handle_)
			return;
		ove_tls_close(handle_);
		release(handle_);
		handle_ = nullptr;
	}

      private:
	static void release(ove_tls_t session) noexcept
	{
#ifdef CONFIG_OVE_ZERO_HEAP
		ove_tls_deinit(session);
#else
		ove_tls_destroy(session);
#endif
	}

	ove_tls_t handle_{};
#ifdef CONFIG_OVE_ZERO_HEAP
	ove_tls_storage_t storage_{};
#endif
};

} // namespace ove::tls

#endif /* CONFIG_OVE_NET_TLS */

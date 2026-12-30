// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Blocking TLS/SSL session wrapper (mbedTLS).
//!
//! Connect over an established TCP stream with
//! `let mut session = ove::tls_session!(&mut socket, &cfg)?;`.
//! The session exclusively borrows the stream until close or drop.
//!
//! ## Async alternative
//!
//! For async TLS on top of [`crate::async_net`] use the
//! [`embedded-tls`](https://crates.io/crates/embedded-tls) crate from
//! crates.io. Smaller binary (no mbedTLS in the image) and the same
//! cipher suites we ship here (AES-128/256-GCM, ChaCha20-Poly1305).
//! See [`crate::async_net`]'s module docs for the full pairing recipe.

use crate::cstring::Buffer;
#[cfg(zero_heap)]
use core::cell::UnsafeCell;
use core::ffi::CStr;
use core::marker::PhantomData;
#[cfg(zero_heap)]
use core::sync::atomic::{AtomicBool, Ordering};

use crate::bindings;
use crate::error::{Error, Result};
use crate::net::TcpStream;

// Each Session owns one initialized handle through Drop. Native TLS
// retains the socket pointer, but copies the handshake inputs.

// ---------------------------------------------------------------------------
// TlsConfig
// ---------------------------------------------------------------------------

/// Verified TLS requires a nonempty CA certificate and a hostname.
/// Missing verification inputs return [`Error::InvalidParam`].
pub struct TlsConfig<'a> {
    /// PEM (including its NUL terminator) or DER CA certificate.
    pub ca_cert: Option<&'a [u8]>,
    /// Server name for SNI and verification. Interior NUL returns
    /// [`Error::InvalidParam`] and over 255 bytes returns [`Error::NameTooLong`].
    pub hostname: Option<&'a str>,
}

/// Native C-string configuration with the same verification requirements as [`TlsConfig`].
pub struct TlsConfigCStr<'a> {
    /// Binary certificate, including the terminator for PEM.
    pub ca_cert: Option<&'a [u8]>,
    /// Native terminated hostname, borrowed for the handshake only.
    pub hostname: Option<&'a CStr>,
}

/// Storage for one active session. Use a separate slot per connection.
#[cfg(zero_heap)]
pub struct SessionStorage {
    raw: UnsafeCell<bindings::ove_tls_storage_t>,
    claimed: AtomicBool,
}

// SAFETY: only the successful claimant accesses the native storage.
// Drop releases it after cleanup. Forget leaves it claimed.
#[cfg(zero_heap)]
unsafe impl Sync for SessionStorage {}

#[cfg(zero_heap)]
impl Default for SessionStorage {
    fn default() -> Self {
        Self::new()
    }
}

#[cfg(zero_heap)]
impl SessionStorage {
    /// Fresh storage, suitable for static arrays.
    pub const fn new() -> Self {
        Self {
            // SAFETY: native storage consists of opaque bytes.
            raw: UnsafeCell::new(unsafe { core::mem::zeroed() }),
            claimed: AtomicBool::new(false),
        }
    }

    fn claim(&self) -> Result<Session<'_>> {
        self.claimed
            .compare_exchange(false, true, Ordering::Acquire, Ordering::Relaxed)
            .map_err(|_| Error::Busy)?;
        let mut handle = core::ptr::null_mut();
        // SAFETY: the claim excludes all other users for the full borrow.
        let rc = unsafe { bindings::ove_tls_init(&mut handle, self.raw.get()) };
        if let Err(error) = Error::from_code(rc) {
            self.claimed.store(false, Ordering::Release);
            return Err(error);
        }
        Ok(Session {
            handle,
            claim: &self.claimed,
            _socket: PhantomData,
        })
    }

    /// Handshake over an established stream. Returns [`Error::Busy`] if
    /// this storage is in use, including after forgetting a session.
    pub fn connect<'a>(
        &'a self,
        socket: &'a mut TcpStream,
        cfg: &TlsConfig<'_>,
    ) -> Result<Session<'a>> {
        self.claim()?.handshake(socket, cfg)
    }

    /// Like [`Self::connect`] with a native C-string hostname.
    pub fn connect_cstr<'a>(
        &'a self,
        socket: &'a mut TcpStream,
        cfg: &TlsConfigCStr<'_>,
    ) -> Result<Session<'a>> {
        self.claim()?.handshake_cstr(socket, cfg)
    }
}

/// A connected TLS session. Drop frees resources without notifying the
/// peer. Use [`Self::close`] to attempt a shutdown alert first. After a fatal
/// TLS error or peer shutdown, I/O returns [`Error::NetClosed`] and close
/// releases resources silently.
///
/// ```compile_fail,E0505
/// fn premature_drop(mut socket: ove::net::TcpStream, cfg: &ove::net_tls::TlsConfig<'_>) {
///     let session = ove::tls_session!(&mut socket, cfg).unwrap();
///     drop(socket);
///     session.close();
/// }
/// ```
pub struct Session<'a> {
    handle: bindings::ove_tls_t,
    #[cfg(zero_heap)]
    claim: &'a AtomicBool,
    _socket: PhantomData<&'a mut TcpStream>,
}

#[cfg(not(zero_heap))]
impl<'a> Session<'a> {
    fn create() -> Result<Self> {
        let mut handle = core::ptr::null_mut();
        let rc = unsafe { bindings::ove_tls_create(&mut handle) };
        Error::from_code(rc)?;
        Ok(Self {
            handle,
            _socket: PhantomData,
        })
    }

    /// Allocate a session and handshake over an established stream.
    pub fn connect(socket: &'a mut TcpStream, cfg: &TlsConfig<'_>) -> Result<Self> {
        Self::create()?.handshake(socket, cfg)
    }

    /// Like [`Self::connect`] with a native C-string hostname.
    pub fn connect_cstr(socket: &'a mut TcpStream, cfg: &TlsConfigCStr<'_>) -> Result<Self> {
        Self::create()?.handshake_cstr(socket, cfg)
    }
}

impl<'a> Session<'a> {
    fn handshake(self, sock: &'a mut TcpStream, cfg: &TlsConfig<'_>) -> Result<Self> {
        let hostname = cfg
            .hostname
            .map(|host| Buffer::<256>::from_bytes(host.as_bytes()))
            .transpose()?;
        // SAFETY: the optional terminated buffer outlives this synchronous
        // handshake; mbedTLS copies the hostname into its own storage.
        let hostname = hostname
            .as_ref()
            .map(|host| unsafe { CStr::from_ptr(host.as_ptr()) });
        self.handshake_cstr(
            sock,
            &TlsConfigCStr {
                ca_cert: cfg.ca_cert,
                hostname,
            },
        )
    }

    fn handshake_cstr(self, sock: &'a mut TcpStream, cfg: &TlsConfigCStr<'_>) -> Result<Self> {
        let mut c: bindings::ove_tls_config_t = unsafe { core::mem::zeroed() };
        if let Some(cert) = cfg.ca_cert {
            c.ca_cert = cert.as_ptr();
            c.ca_cert_len = cert.len();
        }
        if let Some(host) = cfg.hostname {
            c.hostname = host.as_ptr();
        }
        // SAFETY: the exclusive borrow keeps the inline socket stable
        // through Drop, including cleanup after a failed handshake.
        let rc = unsafe { bindings::ove_tls_handshake(self.handle, sock.handle(), &c) };
        Error::from_code(rc)?;
        Ok(self)
    }

    /// Send data over the encrypted session.
    ///
    /// Sends at most one TLS record. The payload can be smaller than
    /// `CONFIG_OVE_NET_TLS_OUT_CONTENT_LEN` (4096 bytes by default).
    /// Use the returned count to send any remaining bytes.
    ///
    /// # Errors
    /// Returns `Error::NoMemory` if mbedTLS reports an allocation failure.
    /// A fatal send error ends session I/O.
    pub fn send(&mut self, data: &[u8]) -> Result<usize> {
        let mut sent: usize = 0;
        let rc = unsafe {
            bindings::ove_tls_send(
                self.handle,
                data.as_ptr() as *const _,
                data.len(),
                &mut sent,
            )
        };
        Error::from_code(rc)?;
        Ok(sent)
    }

    /// Receive data from the encrypted session.
    ///
    /// Returns the number of bytes received into `buf`.
    ///
    /// # Errors
    /// Returns `Error::NetClosed` on peer shutdown and `Error::NoMemory`
    /// if mbedTLS reports an allocation failure.
    pub fn recv(&mut self, buf: &mut [u8]) -> Result<usize> {
        let mut received: usize = 0;
        let rc = unsafe {
            bindings::ove_tls_recv(
                self.handle,
                buf.as_mut_ptr() as *mut _,
                buf.len(),
                &mut received,
            )
        };
        Error::from_code(rc)?;
        Ok(received)
    }

    /// Attempt `close_notify` and release the stream without closing it.
    pub fn close(self) {
        unsafe { bindings::ove_tls_close(self.handle) }
    }
}

impl Drop for Session<'_> {
    fn drop(&mut self) {
        #[cfg(not(zero_heap))]
        unsafe {
            bindings::ove_tls_destroy(self.handle)
        }
        #[cfg(zero_heap)]
        {
            unsafe { bindings::ove_tls_deinit(self.handle) }
            self.claim.store(false, Ordering::Release);
        }
    }
}

impl core::fmt::Debug for Session<'_> {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("Session")
            .field("handle", &self.handle)
            .finish_non_exhaustive()
    }
}

// SAFETY: TcpStream is Send and native TLS permits exclusive transfer
// between threads. The raw handle keeps Session non-Sync.
unsafe impl Send for Session<'_> {}

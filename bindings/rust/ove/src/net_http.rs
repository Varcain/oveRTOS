// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Blocking HTTP/1.1 client with automatic cleanup.
//!
//! Every request requires exclusive access. In zero-heap mode a response
//! borrows its client until the last use of the response or its slices.
//! Heap responses own their buffers and can outlive the client.
//!
//! ## Async alternative
//!
//! For async HTTP on top of [`crate::async_net`] use the
//! [`reqwless`](https://crates.io/crates/reqwless) crate from crates.io.
//! Supports HTTPS via `embedded-tls`, chunked encoding, redirects, and
//! produces an `embedded_io_async::Read` body. See [`crate::async_net`]'s
//! module docs for the full pairing recipe.

#[cfg(zero_heap)]
use core::cell::UnsafeCell;
use core::ffi::CStr;
use core::fmt;
#[cfg(zero_heap)]
use core::sync::atomic::{AtomicBool, Ordering};

use crate::bindings;
use crate::error::{Error, Result};

// SAFETY: successful initialization gives the client a live handle until
// cleanup. Zero-heap clients reserve native storage through deinit and
// lend their inline buffer to responses. Requests use input pointers only
// during the call. Global TLS setters retain static slices and must run
// serially at startup before any requests.

// ---------------------------------------------------------------------------
// Method
// ---------------------------------------------------------------------------

/// HTTP request method.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Method {
    /// HTTP GET.
    Get,
    /// HTTP POST.
    Post,
    /// HTTP PUT.
    Put,
    /// HTTP DELETE.
    Delete,
    /// HTTP PATCH.
    Patch,
}

impl Method {
    fn to_c(self) -> bindings::ove_http_method_t {
        match self {
            Method::Get => bindings::OVE_HTTP_GET,
            Method::Post => bindings::OVE_HTTP_POST,
            Method::Put => bindings::OVE_HTTP_PUT,
            Method::Delete => bindings::OVE_HTTP_DELETE,
            Method::Patch => bindings::OVE_HTTP_PATCH,
        }
    }
}

// ---------------------------------------------------------------------------
// Header
// ---------------------------------------------------------------------------

/// HTTP request header.
///
/// Both `name` and `value` are passed as `&CStr`
/// (e.g. `c"Authorization"`, `c"Bearer token"`).
pub struct Header<'a> {
    pub name: &'a CStr,
    pub value: &'a CStr,
}

// ---------------------------------------------------------------------------
// ClientStorage
// ---------------------------------------------------------------------------

/// Storage for one client at a time. Empty in heap mode.
///
/// Zero-heap storage includes the response buffer and, with
/// `CONFIG_OVE_NET_TLS`, the TLS session. On small stacks prefer the
/// static slot in [`crate::http_client!`] to local storage with [`Client::create`].
pub struct ClientStorage {
    #[cfg(zero_heap)]
    raw: UnsafeCell<bindings::ove_http_client_storage_t>,
    #[cfg(zero_heap)]
    claimed: AtomicBool,
}

// SAFETY: only the successful claimant accesses the native storage.
// Drop releases it after cleanup. Forget leaves it claimed.
#[cfg(zero_heap)]
unsafe impl Sync for ClientStorage {}

impl Default for ClientStorage {
    fn default() -> Self {
        Self::new()
    }
}

impl ClientStorage {
    /// Fresh storage, suitable for static arrays.
    pub const fn new() -> Self {
        Self {
            #[cfg(zero_heap)]
            // SAFETY: native storage consists of opaque bytes.
            raw: UnsafeCell::new(unsafe { core::mem::zeroed() }),
            #[cfg(zero_heap)]
            claimed: AtomicBool::new(false),
        }
    }

    /// Claim a static slot. Returns [`Error::Busy`] until the client drops.
    #[cfg(zero_heap)]
    pub fn create_static(&'static self) -> Result<Client<'static>> {
        Client::claim(self)
    }

    #[cfg(not(zero_heap))]
    #[doc(hidden)]
    pub fn create_static(&'static self) -> Result<Client> {
        Client::new()
    }
}

// ---------------------------------------------------------------------------
// Response
// ---------------------------------------------------------------------------

/// Heap response whose buffers are freed on drop.
#[cfg(not(zero_heap))]
pub struct Response {
    raw: bindings::ove_http_response_t,
}

/// Borrows the client's inline buffer until the last use of this
/// response or its slices. Copy data needed across requests.
///
/// ```compile_fail,E0499
/// fn reuse(client: &mut ove::net_http::Client<'_>) {
///     let first = client.get(c"http://localhost").unwrap();
///     let body = first.body();
///     let _ = client.get(c"http://localhost");
///     let _ = body.len();
/// }
/// ```
#[cfg(zero_heap)]
pub struct Response<'a> {
    raw: bindings::ove_http_response_t,
    _borrow: core::marker::PhantomData<&'a mut [u8]>,
}

// Heap clients and responses carry no borrow. Share their operations.
#[cfg(not(zero_heap))]
type ResponseImpl<'a> = Response;
#[cfg(zero_heap)]
use Response as ResponseImpl;

impl ResponseImpl<'_> {
    /// HTTP status code (e.g. 200, 404).
    pub fn status(&self) -> i32 {
        self.raw.status
    }

    /// Response body as a byte slice (empty if no body).
    pub fn body(&self) -> &[u8] {
        if self.raw.body.is_null() || self.raw.body_len == 0 {
            return &[];
        }
        // SAFETY: the response owns or exclusively borrows these bytes
        // for its lifetime. Null and empty bodies were handled above.
        unsafe { core::slice::from_raw_parts(self.raw.body as *const u8, self.raw.body_len) }
    }

    /// Raw response headers as a byte slice (empty if none).
    pub fn headers(&self) -> &[u8] {
        if self.raw.headers.is_null() || self.raw.headers_len == 0 {
            return &[];
        }
        // SAFETY: as for body(), the bytes remain live for this borrow.
        unsafe { core::slice::from_raw_parts(self.raw.headers as *const u8, self.raw.headers_len) }
    }
}

impl fmt::Debug for ResponseImpl<'_> {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("Response")
            .field("status", &self.raw.status)
            .field("body_len", &self.raw.body_len)
            .field("headers_len", &self.raw.headers_len)
            .finish()
    }
}

#[cfg(not(zero_heap))]
impl Drop for Response {
    fn drop(&mut self) {
        unsafe { bindings::ove_http_response_free(&mut self.raw) }
    }
}

// ---------------------------------------------------------------------------
// Client
// ---------------------------------------------------------------------------

/// Heap HTTP/1.1 client with automatic cleanup on drop.
#[cfg(not(zero_heap))]
pub struct Client {
    handle: bindings::ove_http_client_t,
}

#[cfg(not(zero_heap))]
impl Client {
    /// Create a new HTTP client via heap allocation (only in heap mode).
    pub fn new() -> Result<Self> {
        let mut handle: bindings::ove_http_client_t = core::ptr::null_mut();
        let rc = unsafe { bindings::ove_http_client_create(&mut handle) };
        Error::from_code(rc)?;
        Ok(Self { handle })
    }

    /// Heap mode ignores the storage.
    pub fn create(_: &mut ClientStorage) -> Result<Self> {
        Self::new()
    }
}

/// HTTP/1.1 client backed by borrowed storage.
///
/// ```compile_fail,E0499
/// use ove::net_http::{Client, ClientStorage};
/// let mut storage = ClientStorage::new();
/// let first = Client::create(&mut storage).unwrap();
/// let second = Client::create(&mut storage).unwrap();
/// drop((first, second));
/// ```
#[cfg(zero_heap)]
#[derive(Debug)]
pub struct Client<'a> {
    handle: bindings::ove_http_client_t,
    claim: Option<&'a AtomicBool>,
}

#[cfg(zero_heap)]
impl<'a> Client<'a> {
    /// Create from caller-provided raw storage.
    ///
    /// # Safety
    /// The storage must be fresh or deinitialized, stable and exclusively
    /// reserved until deinit, including if this client is forgotten.
    pub unsafe fn from_static(storage: *mut bindings::ove_http_client_storage_t) -> Result<Self> {
        let mut handle = core::ptr::null_mut();
        let rc = unsafe { bindings::ove_http_client_init(&mut handle, storage) };
        Error::from_code(rc)?;
        Ok(Self {
            handle,
            claim: None,
        })
    }

    /// Exclusively borrow storage until drop. Returns [`Error::Busy`] after forget.
    pub fn create(storage: &'a mut ClientStorage) -> Result<Self> {
        Self::claim(storage)
    }

    fn claim(storage: &'a ClientStorage) -> Result<Self> {
        storage
            .claimed
            .compare_exchange(false, true, Ordering::Acquire, Ordering::Relaxed)
            .map_err(|_| Error::Busy)?;
        // SAFETY: the claim excludes all other users for the full borrow.
        match unsafe { Self::from_static(storage.raw.get()) } {
            Ok(mut client) => {
                client.claim = Some(&storage.claimed);
                Ok(client)
            }
            Err(error) => {
                storage.claimed.store(false, Ordering::Release);
                Err(error)
            }
        }
    }
}

#[cfg(not(zero_heap))]
type ClientImpl<'a> = Client;
#[cfg(zero_heap)]
use Client as ClientImpl;

impl ClientImpl<'_> {
    fn response(&mut self, raw: bindings::ove_http_response_t) -> ResponseImpl<'_> {
        Response {
            raw,
            #[cfg(zero_heap)]
            _borrow: core::marker::PhantomData,
        }
    }

    /// Perform an HTTP GET request.
    ///
    /// `url` is passed as a `&CStr` (e.g. `c"http://example.com/path"`).
    ///
    /// # Errors
    /// Returns an error if the request fails at the transport or protocol level.
    pub fn get(&mut self, url: &CStr) -> Result<ResponseImpl<'_>> {
        let mut raw: bindings::ove_http_response_t = unsafe { core::mem::zeroed() };
        let rc = unsafe { bindings::ove_http_get(self.handle, url.as_ptr() as *const _, &mut raw) };
        Error::from_code(rc)?;
        Ok(self.response(raw))
    }

    /// Perform an HTTP POST request.
    ///
    /// `url` and `content_type` are passed as `&CStr`; `body` is raw bytes.
    ///
    /// # Errors
    /// Returns an error if the request fails at the transport or protocol level.
    pub fn post(
        &mut self,
        url: &CStr,
        content_type: &CStr,
        body: &[u8],
    ) -> Result<ResponseImpl<'_>> {
        let mut raw: bindings::ove_http_response_t = unsafe { core::mem::zeroed() };
        let rc = unsafe {
            bindings::ove_http_post(
                self.handle,
                url.as_ptr() as *const _,
                content_type.as_ptr() as *const _,
                body.as_ptr() as *const _,
                body.len(),
                &mut raw,
            )
        };
        Error::from_code(rc)?;
        Ok(self.response(raw))
    }

    /// Perform an HTTP request with explicit method, optional body, and
    /// optional extra headers.
    ///
    /// `url` and `content_type` are passed as `&CStr`; `body` is raw bytes.
    /// Each [`Header`] name/value is also a `&CStr`.
    ///
    /// # Errors
    /// Returns an error if the request fails at the transport or protocol level.
    pub fn request_ex(
        &mut self,
        method: Method,
        url: &CStr,
        content_type: &CStr,
        body: &[u8],
        headers: &[Header<'_>],
    ) -> Result<ResponseImpl<'_>> {
        // Convert Header slices into the C struct array on the stack.
        const MAX_HEADERS: usize = 16;
        let count = headers.len().min(MAX_HEADERS);
        let mut c_headers: [bindings::ove_http_header_t; MAX_HEADERS] =
            unsafe { core::mem::zeroed() };
        for i in 0..count {
            c_headers[i].name = headers[i].name.as_ptr() as *const _;
            c_headers[i].value = headers[i].value.as_ptr() as *const _;
        }

        let mut raw: bindings::ove_http_response_t = unsafe { core::mem::zeroed() };
        let rc = unsafe {
            bindings::ove_http_request_ex(
                self.handle,
                method.to_c(),
                url.as_ptr() as *const _,
                content_type.as_ptr() as *const _,
                body.as_ptr() as *const _,
                body.len(),
                c_headers.as_ptr(),
                count,
                &mut raw,
            )
        };
        Error::from_code(rc)?;
        Ok(self.response(raw))
    }
}

#[cfg(not(zero_heap))]
crate::ove_handle_impl!(Client, ove_http_client_destroy, ove_http_client_deinit);

// SAFETY: transferring the owner preserves the claim. Shared references
// cannot issue requests or access the native buffer.
#[cfg(zero_heap)]
unsafe impl Send for Client<'_> {}
#[cfg(zero_heap)]
unsafe impl Sync for Client<'_> {}

#[cfg(zero_heap)]
impl Drop for Client<'_> {
    fn drop(&mut self) {
        unsafe { bindings::ove_http_client_deinit(self.handle) };
        if let Some(claim) = self.claim {
            claim.store(false, Ordering::Release);
        }
    }
}

/// Configure the process-wide HTTPS TLS policy (see `ove_http_set_tls`).
///
/// HTTPS requests fail closed without a CA unless `allow_insecure` is true.
/// Call from thread context only. Each request snapshots the policy once
/// before the handshake and can see the state between separate calls to
/// [`set_tls`] and [`set_client_cert`]. The immutable `'static` CA slice
/// remains valid for outstanding requests after replacement or clearing.
pub fn set_tls(ca_cert: Option<&'static [u8]>, allow_insecure: bool) {
    let (ptr, len) = match ca_cert {
        Some(c) => (c.as_ptr(), c.len()),
        None => (core::ptr::null(), 0),
    };
    // SAFETY: a `'static` CA slice outlives all requests; the C side stores
    // the pointer for use during later TLS handshakes (it does not copy).
    unsafe { bindings::ove_http_set_tls(ptr, len, allow_insecure as i32) };
}

/// Set the process-wide HTTPS client certificate for mutual TLS (see
/// `ove_http_set_client_cert`); `None` stops presenting one.
///
/// `Some((cert, key))` is a certificate (PEM may hold a chain, leaf first;
/// DER holds one) and its unencrypted RSA or EC key.  A PEM slice must
/// include its terminating NUL, as mbedTLS requires — `include_bytes!` does
/// not add one.  The certificate or chain goes out in one TLS record, so it
/// must fit `CONFIG_OVE_NET_TLS_OUT_CONTENT_LEN` (4 KB by default). A key
/// mismatch fails the request with [`Error::InvalidParam`].
///
/// Call from thread context only. The pair updates together, independently
/// of [`set_tls`]. The immutable `'static` slices remain valid for outstanding
/// requests after replacement or clearing.
///
/// # Errors
/// [`Error::InvalidParam`] when either slice is empty (use `None` to clear);
/// [`Error::NotSupported`] without TLS support (`CONFIG_OVE_NET_TLS`).
pub fn set_client_cert(pair: Option<(&'static [u8], &'static [u8])>) -> Result<()> {
    let (cert, cert_len, key, key_len) = match pair {
        Some((c, k)) => (c.as_ptr(), c.len(), k.as_ptr(), k.len()),
        None => (core::ptr::null(), 0, core::ptr::null(), 0),
    };
    // SAFETY: `'static` slices outlive every request; the C side keeps the
    // pointers for later handshakes (it does not copy).
    let rc = unsafe { bindings::ove_http_set_client_cert(cert, cert_len, key, key_len) };
    Error::from_code(rc)
}

// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Blocking MQTT 3.1.1 client with safe callback.
//!
//! [`Client`] wraps the oveRTOS MQTT handle with automatic cleanup and a
//! safe Rust `fn(&str, &[u8])` message callback.  The trampoline pattern
//! (same as [`crate::timer::Timer`]) converts the C callback into a safe
//! Rust function call.
//!
//! Cleanup closes a live transport and releases any retained heap buffers.
//!
//! ## Packet operations in both modes
//!
//! `publish`, `subscribe`, `unsubscribe` and `poll` now require `&mut Client`.
//! Bind the client with `let mut` and pass it to helpers by mutable reference.
//! Each call can receive a message, including while waiting for an ACK. The
//! exclusive borrow prevents a nested call from overwriting the topic and
//! payload while the callback borrows them. Defer any further operations on
//! that client, including disconnect, until the outer call returns.
//!
//! ## Zero-heap migration
//!
//! Use `Client<'_>` in type annotations and keep the mutable borrow of
//! [`ClientStorage`] until the client drops. A client from [`crate::mqtt_client!`]
//! has type `Client<'static>`. Forgetting either client leaves its storage
//! reserved. Heap clients keep the original `Client` type and ignore storage.
//!
//! ## Async alternative
//!
//! For async MQTT on top of [`crate::async_net`] use the
//! [`rust-mqtt`](https://crates.io/crates/rust-mqtt) crate from crates.io.
//! Supports MQTT 3.1.1 and 5.0, QoS 0/1/2, no_std mode. See
//! [`crate::async_net`]'s module docs for the full pairing recipe.

#[cfg(zero_heap)]
use core::{
    cell::UnsafeCell,
    sync::atomic::{AtomicBool, Ordering},
};

use crate::bindings;
use crate::error::{Error, Result};
use crate::net_mqtt_common::{callback_bytes, topic_str_from_bytes};

// SAFETY (module-wide contract for the `unsafe { bindings::ove_*(...) }` FFI
// calls below): any handle passed to the C API is non-null and refers to a
// live RTOS object — wrapper constructors establish validity via
// `Error::from_code`, and `Drop` (or an explicit `deinit`) is the only place
// a handle is released. Pointer and slice arguments reference caller-owned
// memory valid for the duration of the call; the C side copies whatever it
// retains and does not alias them past return (verified against the
// signatures in `include/ove/*.h`). Blocks that deviate — `transmute`, raw
// pointer casts from user data, slice reconstruction via `from_raw_parts`,
// or storing a callback across the FFI boundary — carry their own
// `// SAFETY:` comment.

// ---------------------------------------------------------------------------
// QoS
// ---------------------------------------------------------------------------

/// MQTT Quality of Service level.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Qos {
    /// At most once delivery (fire-and-forget).
    AtMostOnce = 0,
    /// At least once delivery (acknowledged).
    AtLeastOnce = 1,
}

// ---------------------------------------------------------------------------
// Config
// ---------------------------------------------------------------------------

/// MQTT connection configuration.
///
/// String fields (`host`, `client_id`, `username`, `password`) are passed
/// as `&CStr` (e.g. `c"..."` literals).
pub struct Config<'a> {
    /// Broker hostname or IP.
    pub host: &'a core::ffi::CStr,
    /// Broker port (typically 1883 or 8883 for TLS).
    pub port: u16,
    /// Client identifier.
    pub client_id: &'a core::ffi::CStr,
    /// Username for authentication (or `None`).
    pub username: Option<&'a core::ffi::CStr>,
    /// Password for authentication (or `None`).
    pub password: Option<&'a core::ffi::CStr>,
    /// Keep-alive in seconds. Zero selects 60.
    pub keep_alive_s: u16,
    /// Whether to use TLS for the connection.
    pub use_tls: bool,
}

// ---------------------------------------------------------------------------
// Callback trampoline
// ---------------------------------------------------------------------------

/// Message callback -- topic as `&str` (UTF-8 per MQTT spec), payload as `&[u8]`.
pub type MessageFn = fn(&str, &[u8]);

// Round-tripping `MessageFn` through `*mut c_void` requires function
// pointers and data pointers to have the same size. If a future port lands
// on a target where that is false, fail at compile time instead of silently
// corrupting callback pointers.
const _: () = assert!(
    core::mem::size_of::<MessageFn>() == core::mem::size_of::<*mut core::ffi::c_void>(),
    "ove::net_mqtt: MessageFn and *mut c_void must be the same size for FFI round-trip"
);

/// Internal trampoline that converts the C callback into a safe Rust call.
///
/// The user's `fn(&str, &[u8])` is stored as the `user_data` pointer
/// (same pattern as [`crate::timer::Timer`]).
unsafe extern "C" fn mqtt_trampoline(
    topic: *const core::ffi::c_char,
    topic_len: usize,
    payload: *const core::ffi::c_void,
    payload_len: usize,
    user_data: *mut core::ffi::c_void,
) {
    if user_data.is_null() {
        return;
    }

    // SAFETY: `user_data` was stored by `Client::connect` from a
    // `MessageFn` pointer (a `fn(&str, &[u8])`). Supported targets have
    // pointer-sized function pointers with a C-compatible ABI, so
    // round-tripping through `*mut c_void` is sound.
    let cb: MessageFn = unsafe { core::mem::transmute(user_data) };

    // SAFETY: `topic` and `payload` are valid for `topic_len` and
    // `payload_len` bytes as guaranteed by the MQTT client for the duration
    // of this callback. Invalid null/non-empty pairs are rejected defensively.
    let Some(t) = (unsafe { callback_bytes(topic as *const u8, topic_len) }) else {
        return;
    };
    let Some(p) = (unsafe { callback_bytes(payload as *const u8, payload_len) }) else {
        return;
    };

    let Some(topic_str) = topic_str_from_bytes(t) else {
        return;
    };

    cb(topic_str, p);
}

// ---------------------------------------------------------------------------
// Client
// ---------------------------------------------------------------------------

/// Backing storage for an MQTT client in zero-heap mode.
///
/// ```no_run
/// use ove::net_mqtt::{Client, ClientStorage};
/// let mut storage = ClientStorage::new();
/// let client = Client::create(&mut storage).unwrap();
/// drop(client);
/// ```
pub struct ClientStorage {
    #[cfg(not(zero_heap))]
    _unused: bindings::ove_mqtt_client_storage_t,
    #[cfg(zero_heap)]
    raw: UnsafeCell<bindings::ove_mqtt_client_storage_t>,
    #[cfg(zero_heap)]
    claimed: AtomicBool,
}

// SAFETY: only the successful claimant can access the native storage.
// Drop releases the claim after deinitialization. Forget keeps it reserved.
#[cfg(zero_heap)]
unsafe impl Sync for ClientStorage {}

impl Default for ClientStorage {
    fn default() -> Self {
        Self::new()
    }
}

impl ClientStorage {
    /// Fresh storage for one client at a time.
    pub const fn new() -> Self {
        Self {
            #[cfg(not(zero_heap))]
            _unused: unsafe { core::mem::zeroed() },
            #[cfg(zero_heap)]
            raw: UnsafeCell::new(unsafe { core::mem::zeroed() }),
            #[cfg(zero_heap)]
            claimed: AtomicBool::new(false),
        }
    }

    #[cfg(zero_heap)]
    #[doc(hidden)]
    pub fn create_static(&'static self) -> Result<Client<'static>> {
        Client::claim(self)
    }
}

/// Heap-allocated MQTT 3.1.1 client with automatic cleanup on drop.
#[cfg(not(zero_heap))]
pub struct Client {
    handle: bindings::ove_mqtt_client_t,
}

#[cfg(not(zero_heap))]
impl Client {
    /// Create a new MQTT client via heap allocation.
    pub fn new() -> Result<Self> {
        let mut handle = core::ptr::null_mut();
        let rc = unsafe { bindings::ove_mqtt_client_create(&mut handle) };
        Error::from_code(rc)?;
        Ok(Self { handle })
    }

    /// Heap mode ignores the storage.
    pub fn create(_: &mut ClientStorage) -> Result<Self> {
        Self::new()
    }
}

/// MQTT 3.1.1 client.
///
/// Wraps `ove_mqtt_client_t` with automatic cleanup on drop.
///
/// ```compile_fail,E0597
/// use ove::net_mqtt::{Client, ClientStorage};
/// fn escape() {
///     let client = {
///         let mut storage = ClientStorage::new();
///         Client::create(&mut storage).unwrap()
///     };
///     drop(client);
/// }
/// ```
///
/// ```compile_fail,E0499
/// use ove::net_mqtt::{Client, ClientStorage};
/// fn overlap() {
///     let mut storage = ClientStorage::new();
///     let first = Client::create(&mut storage).unwrap();
///     let second = Client::create(&mut storage).unwrap();
///     drop((first, second));
/// }
/// ```
#[cfg(zero_heap)]
#[derive(Debug)]
pub struct Client<'a> {
    handle: bindings::ove_mqtt_client_t,
    claim: Option<&'a AtomicBool>,
}

#[cfg(zero_heap)]
impl<'a> Client<'a> {
    /// Create from caller-provided storage.
    ///
    /// # Safety
    /// The storage must be fresh or deinitialized, stable and exclusively
    /// reserved until deinit, including if this client is forgotten.
    pub unsafe fn from_static(storage: *mut bindings::ove_mqtt_client_storage_t) -> Result<Self> {
        let mut handle = core::ptr::null_mut();
        let rc = unsafe { bindings::ove_mqtt_client_init(&mut handle, storage) };
        Error::from_code(rc)?;
        Ok(Self {
            handle,
            claim: None,
        })
    }

    /// Exclusively borrow storage until drop. Returns `Busy` after forget.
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
                // Native init validates its arguments before touching storage.
                storage.claimed.store(false, Ordering::Release);
                Err(error)
            }
        }
    }
}

// Heap clients have no storage lifetime. Share the packet operations.
#[cfg(not(zero_heap))]
type ClientImpl<'a> = Client;
#[cfg(zero_heap)]
use Client as ClientImpl;

impl ClientImpl<'_> {
    /// Connect to an MQTT broker.
    ///
    /// `on_message` receives the topic and payload synchronously.
    /// Each matching PUBLISH triggers at most one callback. With no stored
    /// filters, all topics match.
    ///
    /// # Errors
    /// Returns `Busy` for an established client, preserving its session and
    /// callback. Length/capacity preflight errors precede allocation/network
    /// effects; later errors release transport and retain one reusable pair.
    /// Each credential and the whole encoded CONNECT must fit configured
    /// bounds; RX must hold at least four bytes. Successful reconnect starts
    /// a clean session with no previous local subscriptions.
    /// A refused or malformed CONNACK returns `NotSupported`.
    pub fn connect(&mut self, cfg: &Config, on_message: MessageFn) -> Result<()> {
        let user_data = on_message as *mut core::ffi::c_void;

        let mut c: bindings::ove_mqtt_config_t = unsafe { core::mem::zeroed() };
        c.host = cfg.host.as_ptr() as *const _;
        c.port = cfg.port;
        c.client_id = cfg.client_id.as_ptr() as *const _;
        c.keep_alive_s = cfg.keep_alive_s;
        c.use_tls = cfg.use_tls as i32;
        c.on_message = Some(mqtt_trampoline);
        c.user_data = user_data;

        if let Some(u) = cfg.username {
            c.username = u.as_ptr() as *const _;
        }
        if let Some(p) = cfg.password {
            c.password = p.as_ptr() as *const _;
        }

        let rc = unsafe { bindings::ove_mqtt_connect(self.handle, &c) };
        Error::from_code(rc)
    }

    /// Disconnect from the MQTT broker.
    ///
    /// Releases transport even if the farewell fails, retaining buffers until
    /// client cleanup. Callback packet views remain valid until callback return.
    /// Repeated disconnect on a live client is harmless.
    pub fn disconnect(&mut self) {
        unsafe { bindings::ove_mqtt_disconnect(self.handle) }
    }

    /// Publish a message on a topic.
    ///
    /// `topic` is passed as a `&CStr`; `payload` is raw bytes.
    ///
    /// ```compile_fail,E0596
    /// fn shared(client: &ove::net_mqtt::Client) {
    ///     let _ = client.publish(c"topic", b"data", ove::net_mqtt::Qos::AtLeastOnce);
    /// }
    /// ```
    ///
    /// # Errors
    /// Returns an error if the publish fails.
    /// Empty topics return `InvalidParam`. QoS 1 requires a matching PUBACK.
    /// A malformed complete PUBACK returns `NotSupported`.
    pub fn publish(&mut self, topic: &core::ffi::CStr, payload: &[u8], qos: Qos) -> Result<()> {
        let rc = unsafe {
            bindings::ove_mqtt_publish(
                self.handle,
                topic.as_ptr() as *const _,
                payload.as_ptr() as *const _,
                payload.len(),
                qos as bindings::ove_mqtt_qos_t,
            )
        };
        Error::from_code(rc)
    }

    /// Subscribe to a topic filter.
    ///
    /// `topic` is passed as a `&CStr`.
    ///
    /// ```compile_fail,E0596
    /// fn shared(client: &ove::net_mqtt::Client) {
    ///     let _ = client.subscribe(c"topic", ove::net_mqtt::Qos::AtMostOnce);
    /// }
    /// ```
    ///
    /// # Errors
    /// Returns an error if the subscribe fails.
    /// Filters outside 1 to 63 bytes or RX below five bytes return `InvalidParam`.
    /// A new filter at capacity returns `NoSpace`. Resubscribing reuses the slot.
    /// Only a matching grant at or below the requested QoS succeeds.
    /// Invalid grants and refusals return `NotSupported`.
    /// Packets begun after SUBSCRIBE may match the pending filter before
    /// SUBACK. A later refusal cannot undo callbacks already delivered.
    pub fn subscribe(&mut self, topic: &core::ffi::CStr, qos: Qos) -> Result<()> {
        let rc = unsafe {
            bindings::ove_mqtt_subscribe(
                self.handle,
                topic.as_ptr() as *const _,
                qos as bindings::ove_mqtt_qos_t,
            )
        };
        Error::from_code(rc)
    }

    /// Unsubscribe from a topic filter.
    ///
    /// `topic` is passed as a `&CStr`.
    ///
    /// ```compile_fail,E0596
    /// fn shared(client: &ove::net_mqtt::Client) {
    ///     let _ = client.unsubscribe(c"topic");
    /// }
    /// ```
    ///
    /// # Errors
    /// Returns an error if the unsubscribe fails.
    /// Filters outside 1 to 63 bytes return `InvalidParam`. Only a matching
    /// UNSUBACK removes the exact filter. A malformed complete reply returns
    /// `NotSupported`.
    pub fn unsubscribe(&mut self, topic: &core::ffi::CStr) -> Result<()> {
        let rc = unsafe { bindings::ove_mqtt_unsubscribe(self.handle, topic.as_ptr() as *const _) };
        Error::from_code(rc)
    }

    /// Process incoming packets and send keep-alive pings.
    ///
    /// Call regularly. Each completed send restarts the keep-alive interval.
    /// The client sends PINGREQ when due, even during ACK waits. A failed
    /// ping closes the transport and returns the send error. The client
    /// does not check for missing PINGRESP. Idle polls succeed. Receive
    /// waits end by the next ping, subject to socket timing resolution.
    /// Pings do not extend ACK budgets. Sends and callbacks can take longer.
    ///
    /// Drain complete buffered packets or read once and drain
    /// the resulting batch. Partial packets survive timeouts. ACK waits retain
    /// bytes after the reply. During either operation a malformed Remaining
    /// Length or a packet exceeding `CONFIG_OVE_NET_MQTT_RX_BUF` closes the
    /// transport and returns `Error::NotSupported`.
    /// A truncated or empty topic, missing or zero QoS 1 packet ID or QoS
    /// above 1 has the same effect. The client sends PUBACK for inbound QoS 1
    /// before delivery, even without a callback or matching filter. A failed
    /// PUBACK closes the transport and returns the send error without delivery.
    ///
    /// ```compile_fail,E0596
    /// fn shared(client: &ove::net_mqtt::Client) {
    ///     let _ = client.poll(core::time::Duration::ZERO);
    /// }
    /// ```
    ///
    /// # Errors
    /// Returns an error if the poll encounters a protocol or transport error.
    pub fn poll(&mut self, timeout: core::time::Duration) -> Result<()> {
        let rc = unsafe { bindings::ove_mqtt_loop(self.handle, crate::time::dur_to_ns(timeout)) };
        Error::from_code(rc)
    }
}

// SAFETY: transferring the sole owner preserves exclusive client access.
#[cfg(zero_heap)]
unsafe impl Send for Client<'_> {}

#[cfg(zero_heap)]
impl Drop for Client<'_> {
    fn drop(&mut self) {
        unsafe { bindings::ove_mqtt_client_deinit(self.handle) };
        if let Some(claim) = self.claim {
            claim.store(false, Ordering::Release);
        }
    }
}

#[cfg(not(zero_heap))]
crate::ove_handle_impl!(
    Client,
    ove_mqtt_client_destroy,
    ove_mqtt_client_deinit,
    send_only
);

#[cfg(all(test, feature = "std"))]
mod ownership {
    use super::*;

    // Inert handles. The spies never read or write native storage.
    #[cfg(zero_heap)]
    static SLOT: ClientStorage = ClientStorage::new();
    #[cfg(zero_heap)]
    static BUSY_DURING_CLEANUP: AtomicBool = AtomicBool::new(false);

    #[cfg(zero_heap)]
    #[unsafe(no_mangle)]
    extern "C" fn ove_mqtt_client_init(
        out: &mut bindings::ove_mqtt_client_t,
        storage: *mut bindings::ove_mqtt_client_storage_t,
    ) -> i32 {
        *out = storage.cast();
        0
    }

    #[cfg(not(zero_heap))]
    #[unsafe(no_mangle)]
    extern "C" fn ove_mqtt_client_create(out: &mut bindings::ove_mqtt_client_t) -> i32 {
        *out = core::ptr::dangling_mut();
        0
    }

    #[cfg_attr(zero_heap, unsafe(export_name = "ove_mqtt_client_deinit"))]
    #[cfg_attr(not(zero_heap), unsafe(export_name = "ove_mqtt_client_destroy"))]
    extern "C" fn cleanup(_handle: bindings::ove_mqtt_client_t) {
        #[cfg(zero_heap)]
        if _handle == SLOT.raw.get().cast() {
            let result = SLOT.create_static();
            BUSY_DURING_CLEANUP.store(matches!(result, Err(Error::Busy)), Ordering::Relaxed);
            core::mem::forget(result);
        }
    }

    #[cfg(zero_heap)]
    #[test]
    fn release_after_deinit() {
        drop(SLOT.create_static().unwrap());
        assert!(BUSY_DURING_CLEANUP.load(Ordering::Relaxed));
        drop(SLOT.create_static().unwrap());
    }

    #[cfg(zero_heap)]
    #[test]
    fn local_storage() {
        let mut storage = ClientStorage::new();
        drop(Client::create(&mut storage).unwrap());
        core::mem::forget(Client::create(&mut storage).unwrap());
        assert!(matches!(Client::create(&mut storage), Err(Error::Busy)));
    }

    #[cfg(zero_heap)]
    #[test]
    fn macro_storage() {
        let open = || crate::mqtt_client!();
        let first = open();
        assert!(std::panic::catch_unwind(open).is_err());
        drop(first);
        core::mem::forget(open());
        assert!(std::panic::catch_unwind(open).is_err());
    }

    #[cfg(not(zero_heap))]
    #[test]
    fn heap_clients_are_independent() {
        let mut storage = ClientStorage::new();
        let first: Client = Client::create(&mut storage).unwrap();
        let second = Client::create(&mut storage).unwrap();
        drop((storage, first, second, crate::mqtt_client!()));
    }
}

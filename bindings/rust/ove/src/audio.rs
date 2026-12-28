// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Audio graph engine for oveRTOS.
//!
//! Provides safe wrappers around the C graph API: build a DAG of audio nodes
//! (sources, processors, sinks), validate formats, and execute in topological
//! order.
//!
//! Node names use ordinary `&'static str`, retained as native counted spans
//! until graph deinit. No terminator, name allocation or length cap is needed;
//! NUL returns `InvalidParam` before registration. Descriptor readers use
//! `name_span.data/len`; the bytes are not necessarily C-terminated. Processor
//! context and graph address lifetime requirements remain independent.
//!
use crate::bindings;
use crate::error::{Error, Result};
use core::cell::{Cell, UnsafeCell};
use core::ffi::c_void;
use core::marker::PhantomPinned;
use core::pin::Pin;
#[cfg(zero_heap)]
use core::sync::atomic::{AtomicBool, Ordering};

// SAFETY (module-wide contract for the `unsafe { bindings::ove_*(...) }` FFI
// calls below): any handle passed to the C API is non-null and refers to a
// live RTOS object — wrapper constructors establish validity via
// `Error::from_code`, and `Drop` (or an explicit `deinit`) is the only place
// a handle is released. Pointer and slice arguments reference caller-owned
// memory valid for the duration of the call; the C side copies whatever it
// retains, except for the pinned graph, its backing storage, node contexts,
// operations and counted `&'static str` names. Blocks that deviate — `transmute`, raw
// pointer casts from user data, slice reconstruction via `from_raw_parts`,
// or storing a callback across the FFI boundary — carry their own
// `// SAFETY:` comment.

/// Audio sample format.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SampleFmt {
    S16,
    S32,
    F32,
}

impl SampleFmt {
    /// Convert to the raw C enum value (`ove_audio_sample_fmt`).
    pub fn to_raw(self) -> u32 {
        match self {
            SampleFmt::S16 => 0,
            SampleFmt::S32 => 1,
            SampleFmt::F32 => 2,
        }
    }
}

/// Audio format descriptor.
pub struct AudioFmt {
    pub sample_rate: u32,
    pub channels: u32,
    pub sample_fmt: SampleFmt,
}

/// Initialize the audio graph.
///
/// # Errors
/// Returns an error if `frames_per_period` is zero.
pub fn graph_init(graph: &mut bindings::ove_audio_graph, frames_per_period: u32) -> Result<()> {
    let rc = unsafe { bindings::ove_audio_graph_init(graph, frames_per_period) };
    Error::from_code(rc)
}

/// Tear down the graph and release all resources.
pub fn graph_deinit(graph: &mut bindings::ove_audio_graph) {
    unsafe { bindings::ove_audio_graph_deinit(graph) };
}

/// Add a node to the graph. Returns the node index.
///
/// The graph keeps `name` as a counted span (no copy), hence `'static`.
///
/// # Errors
/// Returns an error if the graph is full or not in IDLE state.
pub fn graph_add_node(
    graph: &mut bindings::ove_audio_graph,
    ops: &bindings::ove_audio_node_ops,
    ctx: *mut c_void,
    name: &'static str,
    node_type: bindings::ove_audio_node_type,
) -> core::result::Result<i32, Error> {
    crate::cstring::validate(name.as_bytes())?;
    let rc = unsafe {
        bindings::ove_audio_graph_add_node_n(
            graph,
            ops,
            ctx,
            name.as_ptr().cast(),
            name.len(),
            node_type,
        )
    };
    if rc < 0 {
        Err(Error::from_code(rc).unwrap_err())
    } else {
        Ok(rc)
    }
}

/// Native C-string name compatibility for low-level graph registration.
/// The native adapter measures the static bytes once and retains their span
/// until graph deinit, with no copy or allocation.
pub fn graph_add_node_cstr(
    graph: &mut bindings::ove_audio_graph,
    ops: &bindings::ove_audio_node_ops,
    ctx: *mut c_void,
    name: &'static core::ffi::CStr,
    node_type: bindings::ove_audio_node_type,
) -> Result<i32> {
    let rc =
        unsafe { bindings::ove_audio_graph_add_node(graph, ops, ctx, name.as_ptr(), node_type) };
    if rc < 0 {
        Err(Error::from_code(rc).unwrap_err())
    } else {
        Ok(rc)
    }
}

/// Connect two nodes. `from` feeds into `to`.
///
/// # Errors
/// Returns an error on invalid indices or type violations.
pub fn graph_connect(graph: &mut bindings::ove_audio_graph, from: u32, to: u32) -> Result<()> {
    let rc = unsafe { bindings::ove_audio_graph_connect(graph, from, to) };
    Error::from_code(rc)
}

/// Validate formats, resolve execution order, allocate buffers.
///
/// # Errors
/// Reaching a processor or sink without an input connection returns
/// [`Error::InvalidParam`] before configuring that node. Also reports
/// callback errors, format mismatches, cycles, or OOM.
pub fn graph_build(graph: &mut bindings::ove_audio_graph) -> Result<()> {
    let rc = unsafe { bindings::ove_audio_graph_build(graph) };
    Error::from_code(rc)
}

/// Start the graph (sink-driven mode).
///
/// # Errors
/// Returns an error if graph is not in READY state.
pub fn graph_start(graph: &mut bindings::ove_audio_graph) -> Result<()> {
    let rc = unsafe { bindings::ove_audio_graph_start(graph) };
    Error::from_code(rc)
}

/// Stop the graph.
///
/// # Errors
/// Returns an error if graph is not in RUNNING state.
pub fn graph_stop(graph: &mut bindings::ove_audio_graph) -> Result<()> {
    let rc = unsafe { bindings::ove_audio_graph_stop(graph) };
    Error::from_code(rc)
}

/// Process one cycle (app-driven mode).
///
/// # Errors
/// Returns an error if graph is not built.
pub fn graph_process(graph: &mut bindings::ove_audio_graph) -> Result<()> {
    let rc = unsafe { bindings::ove_audio_graph_process(graph) };
    Error::from_code(rc)
}

// ---------------------------------------------------------------------------
// Audio device configuration builder
// ---------------------------------------------------------------------------

/// Build an `ove_audio_device_cfg` for I2S transport.
///
/// Constructs the C struct safely, including the transport-specific union
/// fields, without requiring `unsafe` in application code.
pub fn device_cfg_i2s(
    sample_rate: u32,
    channels: u32,
    input_device: u32,
) -> bindings::ove_audio_device_cfg {
    let mut cfg: bindings::ove_audio_device_cfg = unsafe { core::mem::zeroed() };
    cfg.transport = bindings::OVE_AUDIO_TRANSPORT_I2S;
    cfg.fmt.sample_rate = sample_rate;
    cfg.fmt.channels = channels;
    cfg.fmt.sample_fmt = bindings::OVE_AUDIO_FMT_S16;
    // Write i2s.input_device into the union via raw pointer
    unsafe {
        let union_ptr = &mut cfg as *mut _ as *mut u8;
        let i2s_offset = core::mem::offset_of!(bindings::ove_audio_device_cfg, __bindgen_anon_1);
        let i2s_ptr = union_ptr.add(i2s_offset) as *mut u32;
        *i2s_ptr = input_device;
    }
    cfg
}

// ---------------------------------------------------------------------------
// Safe Graph wrapper
// ---------------------------------------------------------------------------

/// Static backing for one expansion of `audio_graph!`.
#[cfg(zero_heap)]
#[doc(hidden)]
#[repr(C, align(4))]
pub struct GraphStorage<const N: usize> {
    // Keep the bytes at offset zero for four-byte alignment.
    bytes: UnsafeCell<[u8; N]>,
    claimed: AtomicBool,
}

// SAFETY: Only the graph holding the atomic claim can access the bytes.
#[cfg(zero_heap)]
unsafe impl<const N: usize> Sync for GraphStorage<N> {}

#[cfg(zero_heap)]
impl<const N: usize> GraphStorage<N> {
    pub const fn unclaimed() -> Self {
        Self {
            bytes: UnsafeCell::new([0; N]),
            claimed: AtomicBool::new(false),
        }
    }

    pub fn create(&'static self, frames_per_period: u32) -> Result<Graph> {
        if self.claimed.swap(true, Ordering::Acquire) {
            return Err(Error::Busy);
        }
        let claim = StorageClaim(&self.claimed);
        let mut graph = Graph::new(frames_per_period)?;
        graph.claim = Some(claim);
        // SAFETY: The claim protects all N aligned static bytes through deinit.
        unsafe { graph.attach_storage(self.bytes.get().cast(), N) }?;
        Ok(graph)
    }
}

#[cfg(zero_heap)]
struct StorageClaim(&'static AtomicBool);

#[cfg(zero_heap)]
impl Drop for StorageClaim {
    fn drop(&mut self) {
        self.0.store(false, Ordering::Release);
    }
}

/// Owned audio graph session.
///
/// Pin the graph before registration. Device nodes may retain its address
/// immediately, and building it creates internal pointers. Reborrow with
/// `as_mut()` for each operation. Keep the storage alive until drop.
///
/// [`Graph::stop`] and dropping the graph wait for a processing cycle that is
/// running and, with a device sink, stop the thread that drives the graph;
/// never call them from a node or tap callback (see `ove_audio_graph_stop`).
///
/// A temporary borrow cannot guarantee a stable address until drop.
/// ```compile_fail
/// fn pin_graph(graph: &mut ove::audio::Graph) {
///     let _ = core::pin::Pin::new(graph);
/// }
/// ```
///
/// # Example
///
/// ```no_run
/// # fn example() -> ove::Result<()> {
/// use ove::audio::{Graph, device_cfg_i2s};
/// let mut g = core::pin::pin!(Graph::new(512)?);
/// let dev = device_cfg_i2s(16000, 1, 1);
/// let src = g.as_mut().device_source(&dev, "mic")?;
/// let sink = g.as_mut().device_sink(&dev, "spk")?;
/// g.as_mut().connect(src, sink)?;
/// g.as_mut().build()?;
/// g.as_mut().start()?;
/// # Ok(())
/// # }
/// ```
pub struct Graph {
    // The device thread may access this storage through a retained pointer.
    // Never form a Rust reference to the native graph after registration.
    inner: UnsafeCell<bindings::ove_audio_graph>,
    has_sink: Cell<bool>,
    // Fields drop after Graph::drop returns from native deinit.
    #[cfg(zero_heap)]
    claim: Option<StorageClaim>,
    _pin: PhantomPinned,
}

impl Graph {
    /// Create a movable graph. Pin it before calling any graph methods.
    pub fn new(frames_per_period: u32) -> Result<Self> {
        let mut inner: bindings::ove_audio_graph = unsafe { core::mem::zeroed() };
        let rc = unsafe { bindings::ove_audio_graph_init(&mut inner, frames_per_period) };
        Error::from_code(rc)?;
        Ok(Self {
            inner: UnsafeCell::new(inner),
            has_sink: Cell::new(false),
            #[cfg(zero_heap)]
            claim: None,
            _pin: PhantomPinned,
        })
    }

    /// Create and initialize a graph, attaching caller-owned buffer storage.
    /// Required for `CONFIG_OVE_ZERO_HEAP` builds where `build()` cannot
    /// `calloc` inter-node buffers.  In heap-mode builds `build()` uses the
    /// storage too instead of allocating.  Prefer the [`crate::audio_graph!`]
    /// macro, which emits the backing array in zero-heap builds only.
    ///
    /// The slice must be nonempty and start at a four-byte aligned address
    /// or construction returns [`Error::InvalidParam`]. Same move policy as
    /// [`Graph::new`].
    pub fn new_with_storage(frames_per_period: u32, storage: &'static mut [u8]) -> Result<Self> {
        if !storage.as_ptr().addr().is_multiple_of(4) {
            return Err(Error::InvalidParam);
        }
        let mut graph = Self::new(frames_per_period)?;
        let size = storage.len();
        // SAFETY: The exclusive static borrow covers the graph's lifetime.
        unsafe { graph.attach_storage(storage.as_mut_ptr().cast(), size) }?;
        Ok(graph)
    }

    // Requires exclusive access to size writable, four-byte aligned bytes
    // through native deinit, permanently if the graph is forgotten.
    unsafe fn attach_storage(&mut self, storage: *mut c_void, size: usize) -> Result<()> {
        let rc =
            unsafe { bindings::ove_audio_graph_set_buf_storage(self.inner.get(), storage, size) };
        Error::from_code(rc)
    }

    fn state(&self) -> bindings::ove_audio_graph_state {
        // SAFETY: Only exclusive control calls change state. The device
        // thread can read state concurrently but never writes it.
        unsafe { (*self.inner.get()).state }
    }

    /// Add a hardware audio source node.  Returns the node index.
    ///
    /// The graph keeps `name`, hence `'static`.  Fails with `Error::Busy`
    /// while another graph holds the native I2S sink (see
    /// [`Graph::device_sink`]).
    ///
    /// Simulators allow one source and one sink on one graph. Duplicate
    /// directions or requests from other graphs fail with `Error::Busy`.
    /// Stopping retains ownership until the graph is dropped.
    ///
    /// Registration requires a pinned graph.
    /// ```compile_fail
    /// fn register(graph: &mut ove::audio::Graph) {
    ///     let cfg = ove::audio::device_cfg_i2s(16000, 1, 0);
    ///     graph.device_source(&cfg, "mic").unwrap();
    /// }
    /// ```
    ///
    /// Temporary names cannot be retained by the graph:
    /// ```compile_fail
    /// fn register(graph: core::pin::Pin<&mut ove::audio::Graph>) {
    ///     let cfg = ove::audio::device_cfg_i2s(16000, 1, 0);
    ///     let name = String::from("mic");
    ///     graph.device_source(&cfg, &name).unwrap();
    /// }
    /// ```
    pub fn device_source(
        self: Pin<&mut Self>,
        cfg: &bindings::ove_audio_device_cfg,
        name: &'static str,
    ) -> core::result::Result<u32, Error> {
        crate::cstring::validate(name.as_bytes())?;
        if self.state() != bindings::OVE_AUDIO_GRAPH_IDLE {
            return Err(Error::NotSupported);
        }
        let rc = unsafe {
            bindings::ove_audio_device_source_n(
                self.inner.get(),
                cfg,
                name.as_ptr().cast(),
                name.len(),
            )
        };
        if rc < 0 {
            Err(Error::from_code(rc).unwrap_err())
        } else {
            Ok(rc as u32)
        }
    }

    /// Add a hardware audio sink node.  Returns the node index.
    ///
    /// The graph keeps `name`, hence `'static`.  The native I2S drivers
    /// drive one sink: until the graph holding it is dropped, another fails
    /// with `Error::Busy`.
    ///
    /// Simulators allow one source and one sink on one graph. Duplicate
    /// directions or requests from other graphs fail with `Error::Busy`.
    /// Stopping retains ownership until the graph is dropped.
    ///
    /// Registration requires a pinned graph.
    /// ```compile_fail
    /// fn register(graph: &mut ove::audio::Graph) {
    ///     let cfg = ove::audio::device_cfg_i2s(16000, 1, 0);
    ///     graph.device_sink(&cfg, "spk").unwrap();
    /// }
    /// ```
    pub fn device_sink(
        self: Pin<&mut Self>,
        cfg: &bindings::ove_audio_device_cfg,
        name: &'static str,
    ) -> core::result::Result<u32, Error> {
        crate::cstring::validate(name.as_bytes())?;
        if self.state() != bindings::OVE_AUDIO_GRAPH_IDLE {
            return Err(Error::NotSupported);
        }
        let rc = unsafe {
            bindings::ove_audio_device_sink_n(
                self.inner.get(),
                cfg,
                name.as_ptr().cast(),
                name.len(),
            )
        };
        if rc < 0 {
            Err(Error::from_code(rc).unwrap_err())
        } else {
            self.has_sink.set(true);
            Ok(rc as u32)
        }
    }

    /// Register a custom processor node.  Returns the node index.
    /// The processor must be `Send` because another thread may drive the graph.
    ///
    /// Thin sugar over [`graph_add_processor`] — see that function's
    /// rustdoc for the full lifetime / aliasing / drop-semantics
    /// contract.  The `&'static mut T` bound is load-bearing and must
    /// not be satisfied by lifetime-laundering through `unsafe`.
    ///
    /// ```compile_fail,E0277
    /// use ove::audio::{AudioBuf, AudioProcessor, Graph};
    /// struct Local(std::rc::Rc<()>);
    /// impl AudioProcessor for Local {
    ///     fn process(&mut self, _: &AudioBuf, _: &AudioBuf) {}
    /// }
    /// fn register(graph: core::pin::Pin<&mut Graph>, processor: &'static mut Local) {
    ///     let _ = graph.add_processor(processor, "local");
    /// }
    /// ```
    pub fn add_processor<T: AudioProcessor + Send>(
        self: Pin<&mut Self>,
        processor: &'static mut T,
        name: &'static str,
    ) -> core::result::Result<u32, Error> {
        // SAFETY: The graph stays pinned and C only adds nodes while idle.
        unsafe { add_processor(self.inner.get(), processor, name) }.map(|i| i as u32)
    }

    /// Connect two nodes.  `from` feeds into `to`.
    pub fn connect(self: Pin<&mut Self>, from: u32, to: u32) -> Result<()> {
        Error::from_code(unsafe { bindings::ove_audio_graph_connect(self.inner.get(), from, to) })
    }

    /// Validate formats, resolve execution order, allocate buffers.
    /// See [`graph_build`] for input requirements and errors.
    ///
    /// ```compile_fail
    /// fn build(graph: &mut ove::audio::Graph) {
    ///     graph.build().unwrap();
    /// }
    /// ```
    pub fn build(self: Pin<&mut Self>) -> Result<()> {
        Error::from_code(unsafe { bindings::ove_audio_graph_build(self.inner.get()) })
    }

    /// Start the graph (sink-driven mode).
    pub fn start(self: Pin<&mut Self>) -> Result<()> {
        Error::from_code(unsafe { bindings::ove_audio_graph_start(self.inner.get()) })
    }

    /// Stop the graph.
    ///
    /// Waits for a processing cycle that is running (see [`Graph`]).
    pub fn stop(self: Pin<&mut Self>) -> Result<()> {
        Error::from_code(unsafe { bindings::ove_audio_graph_stop(self.inner.get()) })
    }

    /// Process one cycle (app-driven mode).
    ///
    /// Returns `NotSupported` before build or while a device sink drives the graph.
    pub fn process(self: Pin<&mut Self>) -> Result<()> {
        if self.has_sink.get() && self.state() == bindings::OVE_AUDIO_GRAPH_RUNNING {
            return Err(Error::NotSupported);
        }
        Error::from_code(unsafe { bindings::ove_audio_graph_process(self.inner.get()) })
    }
}

impl Drop for Graph {
    fn drop(&mut self) {
        // SAFETY: Deinit waits until the driver stops accessing graph storage.
        unsafe { bindings::ove_audio_graph_deinit(self.inner.get()) };
    }
}

// SAFETY: A movable graph is empty apart from optional exclusive static
// byte storage. Registration and build require pinning, so transferring
// the handle preserves all retained graph pointers. Registered processors
// are Send, and stop and drop wait for the device thread.
#[allow(clippy::non_send_fields_in_send_ty)]
unsafe impl Send for Graph {}

// SAFETY: A shared reference exposes neither the native graph nor has_sink.
// All public control operations require a pinned exclusive borrow.
unsafe impl Sync for Graph {}

// ---------------------------------------------------------------------------
// Safe audio processor trait
// ---------------------------------------------------------------------------

/// Audio buffer descriptor (borrowed from the C layer).
pub struct AudioBuf {
    raw: *const bindings::ove_audio_buf,
}

impl AudioBuf {
    /// Get a slice of interleaved S16 samples.
    pub fn data_s16(&self) -> &[i16] {
        // SAFETY: `self.raw` points to a live `ove_audio_buf` supplied by the
        // graph for the duration of the processing callback; `data` is a
        // `frames * channels`-element S16 buffer the C side keeps valid while
        // the callback runs.
        unsafe {
            let buf = &*self.raw;
            let count = buf.frames as usize * (*buf.fmt).channels as usize;
            core::slice::from_raw_parts(buf.data as *const i16, count)
        }
    }

    /// Get a mutable slice of interleaved S16 samples.
    ///
    /// `&self` is intentional: the underlying buffer is C-owned and the
    /// AudioProcessor trait passes the output buf as `&AudioBuf` (so a
    /// processor can read in / write out through one reference each).
    /// Aliasing safety is the C side's responsibility.
    #[allow(clippy::mut_from_ref)]
    pub fn data_s16_mut(&self) -> &mut [i16] {
        // SAFETY: as `data_s16`, but mutable — the graph hands the output
        // buffer to the processor as `&AudioBuf` and the C side owns aliasing
        // (read-in / write-out through separate references each cycle).
        unsafe {
            let buf = &*self.raw;
            let count = buf.frames as usize * (*buf.fmt).channels as usize;
            core::slice::from_raw_parts_mut(buf.data as *mut i16, count)
        }
    }

    /// Number of frames in this buffer.
    pub fn frames(&self) -> u32 {
        unsafe { (*self.raw).frames }
    }

    /// Number of interleaved channels in this buffer.
    pub fn channels(&self) -> u32 {
        unsafe { (*(*self.raw).fmt).channels }
    }
}

/// Trait for implementing custom audio processing nodes.
///
/// All FFI bridging is handled by the binding layer — implement this
/// trait on a plain Rust struct with no `unsafe` or `extern "C"`.
/// Registration requires `Send` because the device thread or the caller
/// of [`Graph::process`] can run the callback on another thread.
///
/// # Example
/// ```ignore
/// struct MyProcessor { ... }
/// impl ove::audio::AudioProcessor for MyProcessor {
///     fn process(&mut self, input: &AudioBuf, output: &AudioBuf) {
///         let src = input.data_s16();
///         let dst = output.data_s16_mut();
///         dst.copy_from_slice(src); // passthrough
///     }
/// }
/// ```
pub trait AudioProcessor {
    /// Process one audio period on the thread driving the graph.
    fn process(&mut self, input: &AudioBuf, output: &AudioBuf);
}

/// Register a custom processor node on the graph.
///
/// All FFI trampolines are generated internally — no `unsafe` or
/// `extern "C"` needed in application code. The processor must be `Send`
/// because the device thread or a manual processing caller may invoke it.
///
/// ```compile_fail,E0277
/// use ove::audio::{AudioBuf, AudioProcessor, graph_add_processor};
/// struct Local(std::rc::Rc<()>);
/// impl AudioProcessor for Local {
///     fn process(&mut self, _: &AudioBuf, _: &AudioBuf) {}
/// }
/// fn register(graph: &mut ove::ffi::ove_audio_graph, processor: &'static mut Local) {
///     let _ = graph_add_processor(graph, processor, "local");
/// }
/// ```
///
/// # Lifetime contract — `&'static mut T`
///
/// The bound on `processor` is `&'static mut T`, *not* `&mut T` with an
/// inferred shorter lifetime.  This is load-bearing:
///
/// - The graph holds a raw pointer to `T` (the registered
///   context) and dereferences it as `&mut T` on every period.  That
///   pointer must remain valid until the [`Graph`] is dropped.
/// - [`Graph::drop`] does **not** call into `T::drop` or release the
///   processor's storage.  The destroy slot in the C ops vtable is
///   left `None` for processor nodes; `ove_audio_graph_deinit` simply
///   walks past it.  Lifetime management of `T` is entirely the
///   caller's responsibility.
///
/// ## Recommended patterns
///
/// ```ignore
/// // Preferred — works in both heap and zero-heap modes:
/// static MY_PROC: InitMut<MyProc> = InitMut::new();
/// MY_PROC.init(MyProc::new());
/// // SAFETY: single owner — `MY_PROC` is only ever handed to the audio
/// // graph; no other code touches it.
/// let p: &'static mut MyProc = unsafe { MY_PROC.get_mut() };
/// graph.as_mut().add_processor(p, "my")?;
///
/// // Heap-only:
/// let p: &'static mut MyProc = Box::leak(Box::new(MyProc::new()));
/// graph.as_mut().add_processor(p, "my")?;
///
/// // Older style, no allocator dependency:
/// static mut PROC: MyProc = MyProc::new();
/// graph.as_mut().add_processor(unsafe { &mut PROC }, "my")?;
/// ```
///
/// ## Anti-patterns (compile but break the contract)
///
/// - **Lifetime laundering.** Do *not* `transmute` a shorter lifetime
///   into `'static` to satisfy the bound:
///
///   ```ignore
///   fn install(g: Pin<&mut Graph>, p: &mut MyProc) -> Result<u32, Error> {
///       // WRONG — `p` likely dies before the audio thread next runs:
///       g.add_processor(unsafe { core::mem::transmute(p) }, "p")
///   }
///   let mut local = MyProc::new();
///   install(g.as_mut(), &mut local)?; // `local` drops at scope end
///   g.as_mut().build()?;
///   g.start()?; // audio thread → dangling pointer
///   ```
///
/// - **Re-initialising an `InitMut` while registered.** The cell's
///   storage outlives the program, but `InitMut::init()` constructs
///   a fresh `T` on top of the old bytes.  The audio thread's
///   `&mut T` still points at the same address, now aliasing a
///   freshly-initialised value — instant UB under Rust's `&mut`
///   exclusivity rule.  Unregister (drop the [`Graph`]) before
///   re-initialising the cell.
///
/// ## Aliasing rule
///
/// While the processor is registered, the thread driving the graph
/// holds an exclusive `&mut T` borrow for every period.  The caller
/// MUST NOT construct a second `&mut T` to the same processor (via
/// `unsafe { &mut *STATIC.as_ptr() }`, transmute, or any other route)
/// until the [`Graph`] has been dropped.  Multiple `&` shared borrows
/// across threads are also UB — `process` takes `&mut self`.
///
/// # Errors
///
/// Returns an error if the graph is full or not in `IDLE` state
/// (i.e. [`Graph::build`] has already been called).
pub fn graph_add_processor<T: AudioProcessor + Send>(
    graph: &mut bindings::ove_audio_graph,
    processor: &'static mut T,
    name: &'static str,
) -> core::result::Result<i32, Error> {
    // SAFETY: The caller supplies exclusive access to the graph.
    unsafe { add_processor(graph, processor, name) }
}

// SAFETY: graph must point to a live graph with serialized control operations.
unsafe fn add_processor<T: AudioProcessor + Send>(
    graph: *mut bindings::ove_audio_graph,
    processor: &'static mut T,
    name: &'static str,
) -> Result<i32> {
    unsafe extern "C" fn configure_trampoline(
        _ctx: *mut c_void,
        in_fmt: *const bindings::ove_audio_fmt,
        out_fmt: *mut bindings::ove_audio_fmt,
    ) -> core::ffi::c_int {
        if !in_fmt.is_null() && !out_fmt.is_null() {
            unsafe { *out_fmt = *in_fmt };
        }
        0
    }

    unsafe extern "C" fn process_trampoline<T: AudioProcessor>(
        ctx: *mut c_void,
        in_buf: *const bindings::ove_audio_buf,
        out_buf: *mut bindings::ove_audio_buf,
    ) -> core::ffi::c_int {
        let proc_: &mut T = unsafe { &mut *(ctx as *mut T) };
        let input = AudioBuf { raw: in_buf };
        let output = AudioBuf { raw: out_buf };
        proc_.process(&input, &output);
        0
    }

    // Build the ops vtable as a helper struct with static lifetime.
    // Function pointers are compile-time constants so this is safe.
    struct OpsHolder<U: AudioProcessor>(core::marker::PhantomData<U>);
    impl<U: AudioProcessor> OpsHolder<U> {
        // SAFETY: All fields are Option<fn ptr> or None — this is a valid
        // zero-initialization that we then patch with the real pointers.
        // The struct is never mutated after creation.
        #[allow(invalid_value)]
        const OPS: bindings::ove_audio_node_ops = {
            let mut ops: bindings::ove_audio_node_ops = unsafe { core::mem::zeroed() };
            ops.configure = Some(configure_trampoline);
            ops.process = Some(process_trampoline::<U>);
            ops
        };
    }

    crate::cstring::validate(name.as_bytes())?;
    let ctx = processor as *mut T as *mut c_void;
    let rc = unsafe {
        bindings::ove_audio_graph_add_node_n(
            graph,
            &OpsHolder::<T>::OPS,
            ctx,
            name.as_ptr().cast(),
            name.len(),
            bindings::OVE_AUDIO_NODE_PROCESSOR,
        )
    };
    if rc < 0 {
        Err(Error::from_code(rc).unwrap_err())
    } else {
        Ok(rc)
    }
}

/// A static wrapper for an [`AudioProcessor`] that provides safe
/// `&'static mut` access for [`graph_add_processor`].
///
/// # Example
///
/// ```ignore
/// static PROC: StaticProcessor<MyProc> = StaticProcessor::new(MyProc);
/// let idx = graph_add_processor(&mut graph, PROC.get_mut(), "my-proc")?;
/// ```
pub struct StaticProcessor<T> {
    inner: core::cell::UnsafeCell<T>,
}

// SAFETY: `StaticProcessor<T>` is `UnsafeCell<T>` accessed only from the
// audio thread (single-writer/single-reader by construction — the C side
// owns the call site).  The `T: Send` bound ensures `T` can cross from
// the construction thread to the audio thread.
unsafe impl<T: Send> Send for StaticProcessor<T> {}
unsafe impl<T: Send> Sync for StaticProcessor<T> {}

impl<T> StaticProcessor<T> {
    /// Create a new static processor wrapper.
    pub const fn new(val: T) -> Self {
        Self {
            inner: core::cell::UnsafeCell::new(val),
        }
    }

    /// Obtain a `&'static mut` reference to the inner processor.
    ///
    /// Call once during graph setup before the audio thread starts.
    #[allow(clippy::mut_from_ref)]
    pub fn get_mut(&self) -> &mut T {
        unsafe { &mut *self.inner.get() }
    }
}

#[cfg(all(test, feature = "std"))]
mod storage_tests {
    use super::*;

    std::thread_local! {
        static INITS: Cell<usize> = const { Cell::new(0) };
        static SETS: Cell<usize> = const { Cell::new(0) };
        static LAST: Cell<(usize, usize)> = const { Cell::new((0, 0)) };
        static FAIL_INIT: Cell<bool> = const { Cell::new(false) };
        static FAIL_SET: Cell<bool> = const { Cell::new(false) };
        static PROBE: Cell<bool> = const { Cell::new(false) };
        static BUSY_IN_DROP: Cell<bool> = const { Cell::new(false) };
    }

    #[unsafe(no_mangle)]
    extern "C" fn ove_audio_graph_init(_: *mut bindings::ove_audio_graph, _: u32) -> i32 {
        INITS.set(INITS.get() + 1);
        if FAIL_INIT.replace(false) {
            return Error::InvalidParam.to_code();
        }
        0
    }

    // Only observe the address. No graph retains or accesses the bytes.
    #[unsafe(no_mangle)]
    extern "C" fn ove_audio_graph_set_buf_storage(
        _: *mut bindings::ove_audio_graph,
        storage: *mut c_void,
        size: usize,
    ) -> i32 {
        SETS.set(SETS.get() + 1);
        LAST.set((storage as usize, size));
        if FAIL_SET.replace(false) || size == 0 {
            return Error::InvalidParam.to_code();
        }
        0
    }

    #[unsafe(no_mangle)]
    extern "C" fn ove_audio_graph_deinit(_: *mut bindings::ove_audio_graph) {
        if PROBE.replace(false) {
            BUSY_IN_DROP.set(matches!(make(), Err(Error::Busy)));
        }
    }

    fn make() -> Result<Graph> {
        crate::audio_graph!(8, 2, 1, 2)
    }

    #[cfg(zero_heap)]
    #[test]
    fn exclusive_until_deinit_returns() {
        INITS.set(0);
        SETS.set(0);
        FAIL_INIT.set(true);
        assert!(matches!(make(), Err(Error::InvalidParam)));
        assert_eq!(SETS.get(), 0);
        FAIL_SET.set(true);
        assert!(matches!(make(), Err(Error::InvalidParam)));
        let owner = make().unwrap();
        let (addr, size) = LAST.get();
        assert_ne!(addr, 0);
        assert_eq!(addr % 4, 0);
        assert_eq!(size, 32);

        let other = make();
        assert_eq!((INITS.get(), SETS.get(), LAST.get()), (3, 2, (addr, size)));
        assert!(matches!(other, Err(Error::Busy)));
        let _independent = crate::audio_graph!(8, 2, 1, 2).unwrap();
        assert_ne!(LAST.get().0, addr);

        PROBE.set(true);
        drop(owner);
        assert!(BUSY_IN_DROP.get());
        core::mem::forget(make().unwrap());
        assert_eq!(LAST.get(), (addr, size));
        assert!(matches!(make(), Err(Error::Busy)));
    }

    #[cfg(not(zero_heap))]
    #[test]
    fn heap_graphs_are_independent() {
        SETS.set(0);
        let _first = make().unwrap();
        let _second = make().unwrap();
        assert_eq!(SETS.get(), 0);
    }

    #[test]
    fn direct_storage_requires_four_byte_alignment() {
        #[repr(C, align(4))]
        struct Aligned([u8; 10]);

        SETS.set(0);
        let aligned = &mut Box::leak(Box::new(Aligned([0; 10]))).0[..8];
        let addr = aligned.as_ptr() as usize;
        let _owner = Graph::new_with_storage(8, aligned).unwrap();
        assert_eq!(LAST.get(), (addr, 8));

        for offset in [1, 2] {
            let bytes = &mut Box::leak(Box::new(Aligned([0; 10]))).0[offset..offset + 8];
            assert!(matches!(
                Graph::new_with_storage(8, bytes),
                Err(Error::InvalidParam)
            ));
        }
        assert_eq!(SETS.get(), 1);
    }
}

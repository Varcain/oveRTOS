# Audio Engine

The oveRTOS audio engine is a graph-based processing framework. Audio flows through a directed acyclic graph (DAG) of typed nodes, validated at build time and executed in topological order.

## String contracts

Node descriptors store borrowed `name_span.data` / `name_span.len`, replacing
the old C-string field. This is a public source/ABI change: rebuild all
consumers and use the byte count when reading names. Counted
`ove_audio_graph_add_node_n`, `ove_audio_device_source_n` and
`ove_audio_device_sink_n` retain the supplied span until graph deinit, reject
NUL, and require no terminator, name allocation or new length cap. Legacy C
factories measure their C strings and delegate. Rust accepts ordinary static
literals such as `graph.as_mut().device_source(&cfg, "mic")?`.

## C++ graph ownership

Construct `ove::audio::Graph` at its final address and pass it by reference.
Copy and move operations are deleted. Call `init()` or `create()` before
registering nodes or operating the graph to avoid `Error::BadHandle`.
You can retry after failure. After success, either initializer returns
`Error::Busy` on further calls.

Keep processors, node contexts and operation tables at stable addresses
through graph teardown. Declare local processors before the graph so they
outlive it. Use `raw()` only to borrow an initialized graph under the C
synchronization rules. Leave initialization and teardown to the wrapper.
Zero-heap graphs with identical `create` template arguments share storage.
For overlapping lifetimes use `init()` and attach separate buffers with
`ove_audio_graph_set_buf_storage()`. Align each pool to four bytes to support all formats.

## Zig graph ownership

Initialize `ove.audio.Graph` at its final address in both heap modes. Pass
it by pointer and call `deinit()` exactly once after successful `init()`.
Never copy, move or reinitialize a live graph. Debug checks the graph
address on subsequent operations. All release modes, including ReleaseSafe,
rely on the caller to keep it fixed.

Keep processors passed to `addProcessor` at stable addresses through
`deinit()`, even while stopped. For `addNode`, keep the operation table and
context valid through their final use, including any destroy callback.
Reserve a separate buffer pool for each graph using `setBufStorage` and
keep it in place through teardown. Zero-heap graphs that need intermediate
buffers require this storage before `build()`. Heap builds can allocate
the buffers during `build()` if you omit it. Declare the pool with `align(4)` to support all formats.

## Rust graph migration

Graph methods now require `Pin<&mut Graph>`. Device registration can retain
the graph address even before build. For a local session, use
`let mut graph = core::pin::pin!(Graph::new(512)?);` and reborrow with
`graph.as_mut()` on each call. If the scheduler reuses the main stack,
use `Pin::static_mut` on exclusive static storage as in `example_keyword_live`.
Manual `process()` returns `Error::NotSupported` while a device sink drives
the graph.

Only `graph_init` remains safe among the raw `graph_*` functions. For
synchronous operation, initialize the graph and pass one pointer from
`let g = &raw mut graph;` through `graph_deinit(g)`. Build stores pointers
into the graph, so keep its address and backing storage fixed and avoid
fresh mutable references. Never copy or edit the live graph. Serialize all
access and avoid callback reentry. Keep operation tables and contexts valid
through teardown and provide both `configure` and `process`. Use pinned
`Graph` for asynchronous devices.

In zero-heap builds each `ove::audio_graph!` expansion supplies one static
buffer. Calling the same expansion again returns `Error::Busy` until the
previous graph finishes dropping. Stopping the graph keeps its buffer.
Forgetting the graph reserves it permanently. Use separate expansions
for simultaneous graphs. Heap builds allow repeated independent calls.
In both modes `Graph::new_with_storage` rejects an empty slice or a base
address that lacks four-byte alignment with `Error::InvalidParam`, even for S16-only graphs.

Both `Graph::add_processor` and `graph_add_processor` now require
`T: AudioProcessor + Send` and still take `&'static mut T`. The callback runs
on the device thread or the thread calling `process()`, which may differ
from the registration thread. Add `Send` to generic registration helpers
and replace `Rc` fields with processor-owned state
where possible. Registration does not require `Sync`.

Update `AudioProcessor::process` to take `input: &AudioBuf<'_>` and
`output: &mut AudioBuf<'_>`. Read input with `data_s16()` and borrow
output with `data_s16_mut()`. Finish using the mutable slice before
borrowing the output again. Both buffers are valid only for this callback.
Rust processors preserve the input format and require interleaved S16.
Graph build returns `Error::NotSupported` for other formats at these nodes.

Replace `StaticProcessor::get_mut()` with `take()` and handle an already
claimed processor, for example with `let p = PROC.take().ok_or(Error::Busy)?;`.
Only the first call returns `Some(&mut T)`. The reference can outlive the
graph, so a failed registration or graph teardown never resets the claim.
Use a separate static processor for each registration. Stopping and
restarting the same graph keeps its registered processor.

## Architecture

```mermaid
graph LR
    subgraph Graph
        direction LR
        SRC["Source Node<br/><small>I2S / PDM</small>"]
        PROC["Processor Node<br/><small>DSP / Converter / Gain</small>"]
        SINK["Sink Node<br/><small>I2S</small>"]
        SRC --> PROC --> SINK
    end

    HW_IN["Hardware Input<br/><small>DMA / Capture</small>"] --> SRC
    SINK --> HW_OUT["Hardware Output<br/><small>DMA / Playback</small>"]

    style SRC fill:#4a9,stroke:#333,color:#fff
    style PROC fill:#48b,stroke:#333,color:#fff
    style SINK fill:#a54,stroke:#333,color:#fff
```

**Node types:**

| Type | Role | `process()` contract |
|------|------|---------------------|
| **Source** | Produces audio from hardware or memory | `in` = NULL, fills `out` |
| **Processor** | Transforms audio (DSP, format conversion, gain) | Reads `in`, writes `out` |
| **Sink** | Consumes audio to hardware or memory | Reads `in`, `out` = NULL |

## Graph Lifecycle

```mermaid
stateDiagram-v2
    [*] --> IDLE: ove_audio_graph_init()
    IDLE --> IDLE: add_node() / connect() / set_buf_storage()
    IDLE --> READY: ove_audio_graph_build()
    READY --> RUNNING: ove_audio_graph_start()
    RUNNING --> READY: ove_audio_graph_stop()
    READY --> IDLE: (stop, then) ove_audio_graph_deinit()
    RUNNING --> RUNNING: ove_audio_graph_process()
```

1. **IDLE** -- Add nodes and connect them. The graph is mutable.
2. **build()** -- Validates edges, propagates formats via `configure()`, resolves topological execution order, allocates inter-node buffers. Transitions to **READY**.
3. **READY** -- Graph is immutable. Start begins hardware streaming.
4. **RUNNING** -- Hardware callbacks drive `process()` each buffer period.

`ove_audio_graph_deinit()` stops the graph first if it is running. It frees the heap-allocated buffer storage; storage attached with `ove_audio_graph_set_buf_storage()` is left untouched.

## Execution Modes

### Sink-driven (real-time)

The sink device node's driver thread blocks on DMA half/full completion, then drives `ove_audio_graph_process()` on every period boundary. The engine walks all nodes in topological order on that driver thread (not on the DMA ISR — the ISR only signals the driver thread).

```mermaid
sequenceDiagram
    participant DMA as Hardware DMA
    participant Drv as Sink Driver Thread
    participant Src as Source Node
    participant Proc as Processor
    participant Sink as Sink Node

    DMA->>Drv: half/full complete IRQ (signals semaphore)
    Drv->>Src: process(NULL, &out_buf)
    Src-->>Drv: fills output buffer from DMA RX
    Drv->>Proc: process(&in_buf, &out_buf)
    Proc-->>Drv: transforms audio
    Drv->>Sink: process(&in_buf, NULL)
    Sink-->>Drv: copies to DMA TX buffer
```

`ove_audio_graph_stop()` and `ove_audio_graph_deinit()` refuse new cycles
while waiting for a running one. The device sink joins or parks its worker.
Call both from thread context, never from a node or tap callback.

Stop runs every stop callback in reverse topological order, restores READY
and returns the first error. Call stop explicitly before deinit to check
the result. Start returns `OVE_ERR_BUSY` inside a READY cycle so rollback
cannot wait on its own cycle. Rollback waits for running cycles before
stopping earlier nodes and reopening READY processing. It returns
the original start error.

### App-driven (testing / offline)

The application calls `ove_audio_graph_process()` directly to pump one
cycle. Use mock source and sink nodes for tests without hardware.

## Format Negotiation

During `build()`, sources and processors declare their output formats and sinks validate their inputs via `configure()`.

```mermaid
graph LR
    A["Source<br/>configure(NULL, &out_fmt)<br/><small>declares 48kHz/mono/S16</small>"]
    B["Converter<br/>configure(in_fmt, &out_fmt)<br/><small>S16 in, declares F32 out</small>"]
    C["Sink<br/>configure(in_fmt, NULL)<br/><small>validates F32 input</small>"]
    A -->|"48kHz/1ch/S16"| B -->|"48kHz/1ch/F32"| C
```

Formats propagate in topological order. If `build()` reaches a processor or sink without an input connection, it returns `OVE_ERR_INVALID_PARAM` before configuring that node. The graph stays idle. Connect the missing input and retry, keeping in mind that earlier callbacks may run again.

`build()` returns any `configure()` error unchanged. Connected nodes must agree on sample rate (no built-in resampler).

## Built-in Nodes

| Node | Factory | Purpose |
|------|---------|---------|
| **Converter** | `ove_audio_node_converter()` | Sample format conversion (S16/S32/F32, all combinations) |
| **Channel Map** | `ove_audio_node_channel_map()` | Remap, extract, or silence channels |
| **Gain** | `ove_audio_node_gain()` | Volume control in dB (applies linear gain with clamping) |
| **Tap** | `ove_audio_node_tap()` | Pass-through processor with an observer callback (VU meters, ring buffers), run on the thread that drives the graph |

## Device Nodes (Transports)

Device nodes are hardware-backed sources and sinks created via factory functions:

```c
int ove_audio_device_source(struct ove_audio_graph *g,
                            const struct ove_audio_device_cfg *cfg,
                            const char *name);

int ove_audio_device_sink(struct ove_audio_graph *g,
                          const struct ove_audio_device_cfg *cfg,
                          const char *name);
```

| Transport | Source | Sink | Backend |
|-----------|--------|------|---------|
| `OVE_AUDIO_TRANSPORT_I2S` | Yes | Yes | FreeRTOS (STM32 SAI/DMA), Zephyr (device tree), NuttX (`/dev/audio`) |
| `OVE_AUDIO_TRANSPORT_PDM` | Yes | No | FreeRTOS (STM32 DFSDM), Zephyr |

The native I2S and simulator audio drivers share one device per build
between capture and playback. Register up to one device source and one
device sink on the same graph, in either order. For an otherwise valid idle
graph with room, duplicate directions and requests from other graphs return
`OVE_ERR_BUSY`. Null arguments, invalid names, unsupported transports where
checked, applicable period limits, non-idle state, and graph capacity take
precedence; hardware-specific configuration errors may be reported after
admission. Keep the graph at a fixed address and serialize its control calls
from registration through deinit. Stopping retains ownership for restart.
Deinitializing the graph releases the device (on Zephyr, reuse keeps the
initial hardware sample rate).

On FreeRTOS STM32F746G-Discovery, both I2S device nodes require
`OVE_AUDIO_FMT_S16`, mono or stereo, at 8000, 11025, 16000, 22050,
32000, 44100, 48000 or 96000 Hz. Unsupported formats return
`OVE_ERR_INVALID_PARAM` before device registration. The WM8994 driver
falls back to 48000 Hz for 192000 Hz, so only the [raw bus](i2s.md)
accepts that request.

On FreeRTOS STM32F7, a failed I2S DMA stop returns `OVE_ERR_IO`. If
cleanup fails during stop or startup rollback, the graph returns to READY.
App-driven cycles count a `node_errors` entry for each I2S device node
and leave DMA buffers untouched until cleanup succeeds. Start retries
cleanup before creating the worker. Destruction retries cleanup and traps
if DMA remains enabled.

A failed Zephyr I2S DROP during stop or startup cleanup returns
`OVE_ERR_IO`. The graph is READY, but the driver may still own DMA buffers.
App-driven cycles still run. Device nodes skip I/O and record process
errors until cleanup succeeds. Destroying the sink retries cleanup. Any
remaining failure carries over to the next sink start, even on a new graph.
Start retries DROP before codec setup or prefill and returns `OVE_ERR_IO`
if the retry fails.

Only the native I2S sink configures the worker. The source ignores both
worker settings in either order. Set `thread_priority` to an oveRTOS priority
from 1 to 31 (highest) and `thread_stack_size` to the minimum allocation in
bytes. Zero selects the backend default for each. Invalid priorities and
stack requests beyond fixed capacity or native limits return
`OVE_ERR_INVALID_PARAM` before the ownership check.

- FreeRTOS defaults to priority 25 and 32 times `configMINIMAL_STACK_SIZE`
  in stack words. Zero-heap uses that fixed capacity. Heap builds round up
  to whole words and enforce the port minimum.
- NuttX defaults to priority 24 and rounds up to eight bytes with a minimum
  of 4096 bytes or the pthread minimum, whichever is larger.
- Zephyr defaults to priority 20 and uses a fixed 4096-byte stack.

The allocated size includes space the runtime uses for thread state.

On FreeRTOS, I2S sink registration returns any error reported by the board's
codec setup. You can retry on the same graph without registering an existing
source again. On STM32F746G-Discovery, setup shares I2C3 with FT5336 touch
and releases its reference before returning. An independent owner of I2C
instance 2 causes `OVE_ERR_BUSY`. I2C errors propagate directly. An unexpected
WM8994 ID returns `OVE_ERR_NOT_FOUND`. Other codec failures return `OVE_ERR_IO`.

## Custom Nodes

Implement the `ove_audio_node_ops` vtable to create custom processing nodes:

```c
static int my_dsp_configure(void *ctx, const struct ove_audio_fmt *in,
                            struct ove_audio_fmt *out)
{
    *out = *in;  /* same format as input */
    return OVE_OK;
}

static int my_dsp_process(void *ctx, const struct ove_audio_buf *in,
                          struct ove_audio_buf *out)
{
    const int16_t *src = (const int16_t *)in->data;
    int16_t *dst = (int16_t *)out->data;
    /* ... transform audio ... */
    return OVE_OK;
}

static const struct ove_audio_node_ops my_dsp_ops = {
    .configure = my_dsp_configure,
    .process   = my_dsp_process,
};
```

Register it with:

```c
extern struct ove_audio_graph graph;                /* your graph */
extern const struct ove_audio_node_ops my_dsp_ops;  /* your node's callbacks */

int add_my_node(void *my_ctx)
{
    return ove_audio_graph_add_node(&graph, &my_dsp_ops, my_ctx,
                                    "my-dsp", OVE_AUDIO_NODE_PROCESSOR);
}
```

## Buffer Storage and Zero-Heap Mode

The graph holds one intermediate buffer per non-sink node. Build packs
S32 and F32 outputs before S16 outputs without padding. Sum the output
byte counts to size the pool exactly. Execution order stays unchanged.

Align the pool to four bytes for any S32 or F32 output. Two bytes suffice
for S16 alone at the C API. Build returns `OVE_ERR_INVALID_PARAM` for an
unknown output format or insufficient alignment and `OVE_ERR_NO_MEMORY`
for size overflow or too little storage. The graph stays idle on these
errors and build leaves the pool untouched. Attach corrected storage and
retry if needed.

Heap builds allocate the pool if omitted. In zero-heap mode supply storage
before calling `build()`.

```c
/* Compile-time storage upper bound. */
static uint8_t graph_buf[OVE_AUDIO_GRAPH_STORAGE_BYTES(
    /*nodes=*/3, /*frames=*/512, /*channels=*/1, /*sample_bytes=*/2)]
    __attribute__((aligned(4)));

static struct ove_audio_graph graph;

int graph_setup(void)
{
    int rc = ove_audio_graph_init(&graph, 512);
    if (rc == OVE_OK)
        rc = ove_audio_graph_set_buf_storage(&graph, graph_buf, sizeof(graph_buf));
    return rc;
}
```

The `OVE_AUDIO_GRAPH_DEFINE(name, nodes, frames, channels, sample_bytes)` macro combines the storage array and the `struct ove_audio_graph` declaration into one file-scope statement. The companion `ove_audio_graph_create(pg, frames, nodes, channels, sample_bytes)` macro initialises a graph and (in heap mode) calls `_init`. In heap mode the `nodes`/`channels`/`sample_bytes` arguments are unused — the macro signature is shared with the zero-heap path for source compatibility.

## Example: Guitar IR Convolution

The hIRoic app uses the graph engine for real-time cabinet impulse response convolution:

```mermaid
graph LR
    I2S_IN["I2S Source<br/><small>Line-in, 44.1kHz mono</small>"]
    DSP["hIRoic DSP Node<br/><small>FFT convolution +<br/>bypass + peak tracking</small>"]
    I2S_OUT["I2S Sink<br/><small>Headphone output</small>"]
    I2S_IN --> DSP --> I2S_OUT

    style I2S_IN fill:#4a9,stroke:#333,color:#fff
    style DSP fill:#48b,stroke:#333,color:#fff
    style I2S_OUT fill:#a54,stroke:#333,color:#fff
```

```c
extern const struct ove_audio_node_ops hiroic_dsp_ops;   /* your DSP node */

static struct ove_audio_graph graph;

int app_init(void)
{
    struct ove_audio_device_cfg dev_cfg = {
        .transport = OVE_AUDIO_TRANSPORT_I2S,
        .fmt = { .sample_rate = 44100, .channels = 1,
                 .sample_fmt = OVE_AUDIO_FMT_S16 },
    };

    int rc = ove_audio_graph_init(&graph, 512);
    if (rc != OVE_OK)
        return rc;
    /* In zero-heap mode call ove_audio_graph_set_buf_storage(&graph, …)
     * here with caller-provided storage; see "Buffer Storage" above. */

    /* Node indices are non-negative; a negative value is the error code. */
    int src  = ove_audio_device_source(&graph, &dev_cfg, "i2s-in");
    int dsp  = ove_audio_graph_add_node(&graph, &hiroic_dsp_ops,
                                        NULL, "dsp", OVE_AUDIO_NODE_PROCESSOR);
    int sink = ove_audio_device_sink(&graph, &dev_cfg, "i2s-out");
    rc = src < 0 ? src : dsp < 0 ? dsp : sink < 0 ? sink : OVE_OK;
    if (rc == OVE_OK)
        rc = ove_audio_graph_connect(&graph, src, dsp);
    if (rc == OVE_OK)
        rc = ove_audio_graph_connect(&graph, dsp, sink);
    if (rc == OVE_OK)
        rc = ove_audio_graph_build(&graph);
    if (rc == OVE_OK)
        rc = ove_audio_graph_start(&graph);
    if (rc != OVE_OK)
        ove_audio_graph_deinit(&graph);
    return rc;
}

void app_shutdown(void)
{
    ove_audio_graph_stop(&graph);
    ove_audio_graph_deinit(&graph);
}
```

## Example: Keyword Detection with DMIC

In [example_keyword_live](../examples/example_keyword_live/index.md), the
processor receives signed 16-bit mono PCM from the source and passes it to
the sink. It publishes each complete 16,000-sample window by exchanging
one of three static buffers with the inference thread.

```mermaid
graph LR
    DMIC["I2S Source<br/><small>DMIC, 16 kHz mono</small>"]
    PROC["DMIC Processor<br/><small>Collect PCM windows<br/>Pass audio through</small>"]
    HP["I2S Sink<br/><small>Headphone output</small>"]
    DMIC --> PROC --> HP
    PROC -.->|"latest complete window"| INFER["Inference Thread<br/><small>Audio features + classifier</small>"]

    style DMIC fill:#4a9,stroke:#333,color:#fff
    style PROC fill:#48b,stroke:#333,color:#fff
    style HP fill:#a54,stroke:#333,color:#fff
    style INFER fill:#666,stroke:#333,color:#fff
```

## Diagnostics

Query runtime statistics with `ove_audio_graph_get_stats()`:

| Field | Description |
|-------|-------------|
| `cycles` | Total completed process cycles |
| `underruns` | Sink starvation events (e.g., DMA phase skip) |
| `overruns` | Source overflow events (e.g., short capture read) |
| `node_errors` | Count of `process()` failures (output zeroed on error) |
| `max_process_us` | Worst-case cycle time in microseconds |
| `avg_process_us` | Rolling average cycle time in microseconds |

Timing fields are populated when `CONFIG_OVE_TIME` is enabled.

## Kconfig and Heap Gating

| Option | Default | Description |
|--------|---------|-------------|
| `CONFIG_OVE_AUDIO` | `n` | Enable the audio graph engine. When unset, the public functions become inline stubs returning `OVE_ERR_NOT_SUPPORTED`. |
| `CONFIG_OVE_TIME` | `n` | When set, populates `max_process_us` / `avg_process_us` in `struct ove_audio_graph_stats`. |

The built-in node factories (`ove_audio_node_converter`, `ove_audio_node_channel_map`, `ove_audio_node_gain`, `ove_audio_node_tap`) and the `ove_audio_graph_create`/`destroy` heap helpers are declared only when `OVE_HEAP_AUDIO` is defined — i.e. when `CONFIG_OVE_ZERO_HEAP` is **not** set. In zero-heap mode, use the static-storage path: `OVE_AUDIO_GRAPH_DEFINE` + `ove_audio_graph_init` + `ove_audio_graph_set_buf_storage`, with custom processor nodes (the bundled factories are heap-only).

## Headers

| Header | Contents |
|--------|----------|
| `ove/audio.h` | `struct ove_audio_graph`, graph state enum, init/deinit/build/start/stop/process/get_stats, `set_buf_storage`, `OVE_AUDIO_GRAPH_STORAGE_BYTES`, `OVE_AUDIO_GRAPH_DEFINE`, `ove_audio_graph_create`/`destroy` (heap mode). |
| `ove/audio_node.h` | Format types, buffer type, node vtable, built-in node factories (heap mode). |
| `ove/audio_device.h` | Transport enum, device config, device source/sink factories. |

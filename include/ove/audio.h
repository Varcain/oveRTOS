/* SPDX-License-Identifier: GPL-3.0-or-later */

/**
 * @file audio.h
 * @defgroup ove_audio Audio graph engine
 * @brief Build and execute a DAG of audio processing nodes.
 *
 * The audio graph engine models audio processing as a directed acyclic
 * graph (DAG) of typed nodes connected by edges:
 *
 * - **Source nodes** produce audio (hardware input, file, generator).
 * - **Processor nodes** transform audio (DSP, format conversion, gain).
 * - **Sink nodes** consume audio (hardware output, file, observer).
 *
 * The graph is static: configured at init, validated at build time via
 * topological sort and format propagation, then started.  Changes require
 * stop, reconfigure, restart.
 *
 * **Execution modes:**
 * - Sink-driven: hardware DMA/callback triggers graph processing.
 * - App-driven: caller pumps one cycle via ove_audio_graph_process().
 *
 * Requires @c CONFIG_OVE_AUDIO.
 * @{
 */

#ifndef OVE_AUDIO_H
#define OVE_AUDIO_H

#include "ove/audio_node.h"
#include "ove/storage.h"
#include "ove/types.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifdef CONFIG_OVE_AUDIO

/* ── Graph limits ───────────────────────────────────────────────── */

/** @brief Maximum number of nodes in a single audio graph. */
#define OVE_AUDIO_GRAPH_MAX_NODES 16
/** @brief Maximum number of edges in a single audio graph. */
#define OVE_AUDIO_GRAPH_MAX_EDGES 16

/* ── Edge ───────────────────────────────────────────────────────── */

/**
 * @brief Directed connection between two nodes in the audio graph.
 *
 * Both fields are zero-based indices into @c ove_audio_graph::nodes[].
 */
struct ove_audio_edge {
	unsigned int from; /**< @brief Index of the upstream (producer) node. */
	unsigned int to;   /**< @brief Index of the downstream (consumer) node. */
};

/* ── Diagnostics ────────────────────────────────────────────────── */

/**
 * @brief Runtime diagnostic counters for an audio graph.
 *
 * Retrieved with ove_audio_graph_get_stats().  All counters accumulate
 * from graph start and are reset on each ove_audio_graph_start() call.
 */
struct ove_audio_graph_stats {
	unsigned int cycles;	     /**< @brief Number of completed processing cycles. */
	unsigned int underruns;	     /**< @brief Sink starvation events (sink received no data). */
	unsigned int overruns;	     /**< @brief Source overflow events (source dropped frames). */
	unsigned int node_errors;    /**< @brief Cumulative node process() failures. */
	unsigned int max_process_us; /**< @brief Worst-case cycle wall-clock time in microseconds. */
	unsigned int
		avg_process_us; /**< @brief Rolling average cycle wall-clock time in microseconds. */
};

/* ── Graph ──────────────────────────────────────────────────────── */

/**
 * @brief Lifecycle state of an audio graph.
 *
 * @see ove_audio_graph_build, ove_audio_graph_start, ove_audio_graph_stop
 */
enum ove_audio_graph_state {
	OVE_AUDIO_GRAPH_IDLE,	 /**< @brief Initial state; nodes may be added and connected. */
	OVE_AUDIO_GRAPH_READY,	 /**< @brief Build succeeded; graph may be started. */
	OVE_AUDIO_GRAPH_RUNNING, /**< @brief Graph is actively processing audio. */
	/** Not a value; forces a 4-byte enum. */
	OVE_AUDIO_GRAPH_STATE_MAX_ENUM = 0x7fffffff,
};

/**
 * @brief Audio processing graph instance.
 *
 * Holds all nodes, edges, execution order, audio buffers, and runtime
 * statistics for one complete audio pipeline.  Must be initialised with
 * ove_audio_graph_init() before use.
 */
struct ove_audio_graph {
	struct ove_audio_node
		nodes[OVE_AUDIO_GRAPH_MAX_NODES]; /**< @brief Registered node descriptors. */
	unsigned int node_count; /**< @brief Number of valid entries in @c nodes[]. */

	struct ove_audio_edge
		edges[OVE_AUDIO_GRAPH_MAX_EDGES]; /**< @brief Registered directed edges. */
	unsigned int edge_count; /**< @brief Number of valid entries in @c edges[]. */

	unsigned int exec_order
		[OVE_AUDIO_GRAPH_MAX_NODES]; /**< @brief Node indices in topological execution order. */
	unsigned int exec_count; /**< @brief Number of valid entries in @c exec_order[]. */

	struct ove_audio_buf
		buffers[OVE_AUDIO_GRAPH_MAX_NODES]; /**< @brief Per-node intermediate audio buffers. */
	void *buf_storage;	 /**< @brief Heap block backing all buffer data arrays. */
	size_t buf_storage_size; /**< @brief Size of caller-provided storage (0 = heap-allocated). */

	unsigned int frames_per_period;	  /**< @brief Frame count processed per graph cycle. */
	enum ove_audio_graph_state state; /**< @brief Current lifecycle state. */

	struct ove_audio_graph_stats stats; /**< @brief Accumulated runtime diagnostics. */

	int busy;     /**< @brief Cycles running in ove_audio_graph_process() (internal). */
	int stopping; /**< @brief Set while stop or deinit waits for them (internal). */
};

/* ── Graph API ──────────────────────────────────────────────────── */

/**
 * @brief Initialise an audio graph.
 *
 * Sets up internal state and records the processing period size.  Must
 * be called before any other graph function.
 *
 * @param[in] g                  Graph instance to initialise.
 * @param[in] frames_per_period  Number of audio frames processed per cycle.
 * @return 0 on success, negative error code on failure.
 *
 * @note Requires @c CONFIG_OVE_AUDIO.
 * @see ove_audio_graph_deinit
 */
OVE_NODISCARD int ove_audio_graph_init(struct ove_audio_graph *g, unsigned int frames_per_period);

/**
 * @brief Release all resources held by an audio graph.
 *
 * Stops the graph (if running) and waits for a cycle the application is
 * running in ove_audio_graph_process(), as ove_audio_graph_stop() does, then
 * tears down each node and frees the heap-allocated inter-node buffer block.
 * Caller-supplied buffer storage registered via
 * @ref ove_audio_graph_set_buf_storage is left intact.  Call it from thread
 * context, never from a node or tap callback, and start no cycle once it has
 * begun: the graph is cleared when it returns.
 *
 * @param[in] g  Initialised graph instance.
 *
 * @note Requires @c CONFIG_OVE_AUDIO.
 * @see ove_audio_graph_init
 */
void ove_audio_graph_deinit(struct ove_audio_graph *g);

/**
 * @brief Register a new node in the graph.
 *
 * Appends a node entry to the graph's node table.  Nodes may only be
 * added while the graph is in the @c OVE_AUDIO_GRAPH_IDLE state.
 *
 * @param[in] g     Graph instance.
 * @param[in] ops   Vtable providing the node implementation.
 * @param[in] ctx   Opaque context pointer forwarded to every vtable call.
 * @param[in] name  Human-readable node name for diagnostics.  The graph keeps
 *                  the pointer, not a copy: it must stay valid until the
 *                  graph is deinitialised (a string literal, typically).
 * @param[in] type  Role of the node: source, processor, or sink.
 * @return Non-negative node index on success, negative error code on failure.
 *
 * @note Requires @c CONFIG_OVE_AUDIO.
 * @see ove_audio_graph_connect, ove_audio_graph_build
 */
OVE_NODISCARD int ove_audio_graph_add_node(struct ove_audio_graph *g,
					   const struct ove_audio_node_ops *ops, void *ctx,
					   const char *name, enum ove_audio_node_type type);

/** Register a borrowed counted diagnostic name, retained until deinit.
 * Name must be non-NULL, contain no NUL within name_len bytes, and remain
 * alive while registered. Empty names are allowed. No byte copy/allocation. */
OVE_NODISCARD int ove_audio_graph_add_node_n(struct ove_audio_graph *g,
					     const struct ove_audio_node_ops *ops, void *ctx,
					     const char *name, size_t name_len,
					     enum ove_audio_node_type type);

/**
 * @brief Connect two nodes with a directed edge.
 *
 * Adds an edge from the node at index @p from to the node at index
 * @p to.  Both nodes must already be registered.  Edges may only be
 * added while the graph is in the @c OVE_AUDIO_GRAPH_IDLE state.
 *
 * @param[in] g     Graph instance.
 * @param[in] from  Index of the upstream (producer) node.
 * @param[in] to    Index of the downstream (consumer) node.
 * @return 0 on success, negative error code on failure.
 *
 * @note Requires @c CONFIG_OVE_AUDIO.
 * @see ove_audio_graph_add_node, ove_audio_graph_build
 */
OVE_NODISCARD int ove_audio_graph_connect(struct ove_audio_graph *g, unsigned int from,
					  unsigned int to);

/**
 * @brief Provide caller-owned storage for inter-node audio buffers.
 *
 * Must be called after @ref ove_audio_graph_init and before
 * @ref ove_audio_graph_build.  When set, @ref ove_audio_graph_build uses
 * this buffer instead of calling @c calloc, and @ref ove_audio_graph_deinit
 * will not free it.  This is the only way to build a graph under
 * @c CONFIG_OVE_ZERO_HEAP.  Use @ref OVE_AUDIO_GRAPH_STORAGE_BYTES to size
 * the backing array. Build checks the base address for two-byte alignment
 * with S16 outputs only and four-byte alignment with any S32 or F32 output.
 *
 * @param[in] g        Graph instance in the @c OVE_AUDIO_GRAPH_IDLE state.
 * @param[in] storage  Pointer to caller-owned memory (≥ @p size bytes).
 * @param[in] size     Size of @p storage in bytes; must be large enough to
 *                     cover every non-sink node's output buffer.
 * @return 0 on success, negative error code on failure.
 *
 * @note Requires @c CONFIG_OVE_AUDIO.
 * @see OVE_AUDIO_GRAPH_STORAGE_BYTES
 */
OVE_NODISCARD int ove_audio_graph_set_buf_storage(struct ove_audio_graph *g, void *storage,
						  size_t size);

/**
 * @brief Conservative upper-bound byte count for graph buffer storage.
 *
 * Computes the worst-case storage required for inter-node audio buffers:
 * every non-sink node produces one buffer of @p frames × @p channels ×
 * @p sample_bytes.  Used by @ref OVE_AUDIO_GRAPH_DEFINE, and the C++ and
 * Rust graph helpers, to size a static backing array.
 */
#define OVE_AUDIO_GRAPH_STORAGE_BYTES(nodes, frames, channels, sample_bytes) \
	((size_t)(nodes) * (size_t)(frames) * (size_t)(channels) * (size_t)(sample_bytes))

/* ── _create / _destroy — heap-mode only (gated by OVE_HEAP_AUDIO) ───── */
#ifdef OVE_HEAP_AUDIO

/**
 * @brief Internal heap-backed graph creation function.
 *
 * Use the @ref ove_audio_graph_create macro, which is defined in heap mode
 * only.  Inter-node buffers are allocated from the heap when
 * @ref ove_audio_graph_build runs, unless storage was attached with
 * @ref ove_audio_graph_set_buf_storage.
 *
 * @param[out] g      Graph instance to initialise.
 * @param[in]  frames Per-period frame count.
 * @return 0 on success, negative error code on failure.
 *
 * @see ove_audio_graph_create
 */
OVE_NODISCARD int ove_audio_graph_create_(struct ove_audio_graph *g, unsigned int frames);

/**
 * @brief Stop and tear down a graph created with @ref ove_audio_graph_create.
 *
 * @param[in] g  Graph instance returned from @ref ove_audio_graph_create.
 * @return 0 on success, negative error code on failure.
 */
int ove_audio_graph_destroy(struct ove_audio_graph *g);

/**
 * @brief Create a heap-allocated audio graph.
 *
 * Delegates to @ref ove_audio_graph_create_ — the per-node intermediate
 * buffers are calloc'd during @ref ove_audio_graph_build and the @p nodes /
 * @p channels / @p sample_bytes arguments are unused (kept for source
 * compatibility with @ref OVE_AUDIO_GRAPH_DEFINE, whose buffer-sizing
 * formula needs them).
 *
 * @note Requires @c OVE_HEAP_AUDIO.  In zero-heap mode this macro is not
 *       defined; use @ref OVE_AUDIO_GRAPH_DEFINE followed by
 *       @ref ove_audio_graph_init and @ref ove_audio_graph_set_buf_storage
 *       (the latter pair works in both heap and zero-heap modes).
 *
 * @param pg            Pointer to the @c ove_audio_graph instance to initialise.
 * @param frames        Per-period frame count.
 * @param nodes         Unused in heap mode (compile-time constant).
 * @param channels      Unused in heap mode (compile-time constant).
 * @param sample_bytes  Unused in heap mode (compile-time constant).
 */
#define ove_audio_graph_create(pg, frames, nodes, channels, sample_bytes) \
	((void)(nodes), (void)(channels), (void)(sample_bytes),           \
	 ove_audio_graph_create_((pg), (frames)))

#endif /* OVE_HEAP_AUDIO */

/**
 * @brief Declare named static storage for an audio graph and its buffers.
 *
 * Mirrors @c OVE_THREAD_DEFINE / @c OVE_QUEUE_DEFINE: emits two file-scope
 * @c static objects: the @c ove_audio_graph instance named @p name, and a
 * byte array named @c name##_buf sized via @ref OVE_AUDIO_GRAPH_STORAGE_BYTES.
 * Pair with @ref ove_audio_graph_init and @ref ove_audio_graph_set_buf_storage
 * when the application wants explicit control:
 *
 * @code
 * OVE_AUDIO_GRAPH_DEFINE(g, 2, 512, 1, 2);
 *
 * if (ove_audio_graph_init(&g, 512) != OVE_OK ||
 *     ove_audio_graph_set_buf_storage(&g, g_buf, sizeof(g_buf)) != OVE_OK)
 *     return;
 * @endcode
 *
 * A zero-heap build needs this storage, or another caller buffer of that
 * size: @ref ove_audio_graph_create is not defined there, and
 * @ref ove_audio_graph_build fails with @c OVE_ERR_NO_MEMORY on a graph
 * without storage.
 */
#define OVE_AUDIO_GRAPH_DEFINE(name, nodes, frames, channels, sample_bytes)                  \
	static uint8_t name##_buf[OVE_AUDIO_GRAPH_STORAGE_BYTES(                             \
		(nodes), (frames), (channels), (sample_bytes))] __attribute__((aligned(4))); \
	static struct ove_audio_graph name

/**
 * @brief Validate and compile the graph.
 *
 * Performs a topological sort, propagates audio formats from sources
 * to sinks by calling each node's @c configure callback, allocates the
 * inter-node audio buffers, and transitions the graph to
 * @c OVE_AUDIO_GRAPH_READY.
 *
 * If build reaches a processor or sink with no input connection, it
 * returns @c OVE_ERR_INVALID_PARAM before configuring that node.
 * Earlier callbacks may run again when you connect the input and retry.
 * Callback errors propagate unchanged.
 *
 * Build packs S32 and F32 outputs before S16 outputs without padding.
 * Unknown output formats or insufficient storage alignment return
 * @c OVE_ERR_INVALID_PARAM. Size overflow returns @c OVE_ERR_NO_MEMORY.
 * These failures leave the graph idle and do not clear caller storage.
 *
 * @param[in] g  Graph instance in the @c OVE_AUDIO_GRAPH_IDLE state.
 * @return 0 on success, negative error code on failure (e.g. cycle
 *         detected, format mismatch, or buffer allocation failure).
 *
 * @note Requires @c CONFIG_OVE_AUDIO.
 * @see ove_audio_graph_start
 */
OVE_NODISCARD int ove_audio_graph_build(struct ove_audio_graph *g);

/**
 * @brief Start the audio graph.
 *
 * Calls each node's @c start callback in topological order and
 * transitions the graph to @c OVE_AUDIO_GRAPH_RUNNING.  The graph must
 * be in the @c OVE_AUDIO_GRAPH_READY state. If a node fails to start,
 * rollback waits for running cycles before stopping earlier nodes,
 * reopens READY processing and preserves the original start error.
 * A Zephyr I2S sink retries any pending DROP before setup or prefill,
 * even on a replacement graph. A failed DROP during retry or startup
 * cleanup returns @c OVE_ERR_IO.
 * FreeRTOS STM32F7 retries DMA cleanup before creating its worker.
 * Serialize start with app-driven processing. Start returns @c OVE_ERR_BUSY
 * if READY is processing or stopping, so rollback cannot wait on itself.
 *
 * @param[in] g  Built graph instance.
 * @return 0 on success, negative error code on failure.
 *
 * @note Requires @c CONFIG_OVE_AUDIO.
 * @see ove_audio_graph_build, ove_audio_graph_stop
 */
OVE_NODISCARD int ove_audio_graph_start(struct ove_audio_graph *g);

/**
 * @brief Stop the audio graph.
 *
 * Refuses new cycles and waits for one already running in
 * ove_audio_graph_process(), on any thread, then calls each node's @c stop
 * callback in reverse topological order and transitions the graph back to
 * @c OVE_AUDIO_GRAPH_READY even if a callback fails. A device sink joins
 * or parks its worker. Applications can still drive cycles in READY.
 * FreeRTOS STM32F7 teardown retries cleanup and traps if DMA stays enabled.
 * While a Zephyr I2S DROP or FreeRTOS STM32F7 I2S DMA cleanup is pending,
 * device nodes report process errors
 * without accessing the streams. Call stop from thread context, never
 * from a node or tap callback, since it would wait for its own cycle.
 *
 * @param[in] g  Running graph instance.
 * @return 0 on success, the first stop error in reverse topological order
 *         (including @c OVE_ERR_IO for a failed Zephyr I2S DROP or
 *         FreeRTOS STM32F7 I2S DMA stop), or
 *         @c OVE_ERR_NOT_SUPPORTED for a null or non-running graph.
 *
 * @note Requires @c CONFIG_OVE_AUDIO.
 * @see ove_audio_graph_start
 */
int ove_audio_graph_stop(struct ove_audio_graph *g);

/**
 * @brief Execute one processing cycle (app-driven mode).
 *
 * Calls each node's @c process callback in topological order, passing
 * inter-node buffers along the edges.  Intended for test or offline use;
 * in sink-driven mode the hardware callback drives processing instead.
 *
 * @param[in] g  Graph instance in @c OVE_AUDIO_GRAPH_READY or
 *               @c OVE_AUDIO_GRAPH_RUNNING state.
 * @return 0 on success, or @c OVE_ERR_NOT_SUPPORTED, with no node called,
 *         before build, during start rollback or while ove_audio_graph_stop() or
 *         ove_audio_graph_deinit() waits for a running cycle.  A node whose
 *         @c process callback fails does not fail
 *         the cycle: its output is zero-filled and the failure is counted in
 *         @c ove_audio_graph_stats.node_errors.
 *
 * @note Requires @c CONFIG_OVE_AUDIO.
 * @see ove_audio_graph_start
 */
OVE_NODISCARD int ove_audio_graph_process(struct ove_audio_graph *g);

/**
 * @brief Retrieve a snapshot of graph runtime statistics.
 *
 * Copies the current diagnostic counters from the graph into the
 * caller-supplied @p stats structure.  Valid in any state once
 * @ref ove_audio_graph_init has succeeded.
 *
 * @param[in]  g      Graph instance.
 * @param[out] stats  Pointer to a caller-allocated structure that will
 *                    receive the statistics snapshot.
 * @return 0 on success, @c OVE_ERR_INVALID_PARAM if @p g or @p stats is NULL.
 *
 * @note Requires @c CONFIG_OVE_AUDIO.
 * @see ove_audio_graph_stats
 */
OVE_NODISCARD int ove_audio_graph_get_stats(const struct ove_audio_graph *g,
					    struct ove_audio_graph_stats *stats);

#else /* !CONFIG_OVE_AUDIO */

struct ove_audio_graph {
	int _unused;
};

OVE_NODISCARD static inline int ove_audio_graph_init(struct ove_audio_graph *g, unsigned int f)
{
	(void)g;
	(void)f;
	return -5; /* OVE_ERR_NOT_SUPPORTED */
}
static inline void ove_audio_graph_deinit(struct ove_audio_graph *g)
{
	(void)g;
}

#endif /* CONFIG_OVE_AUDIO */

#ifdef __cplusplus
}
#endif

/** @} */ /* end of ove_audio group */

#endif /* OVE_AUDIO_H */

# Networking

On FreeRTOS, resolve names from an application task outside the lwIP
core lock. Before TCP/IP startup completes, only IPv4 literals and
localhost (with loopback enabled) resolve. Other names fail with a
DNS error. Calls serialize after startup. The timeout covers only
the completion wait and excludes mutex waits. Finite waits round up
to ticks and saturate at portMAX_DELAY - 1. Zero selects ten seconds.
Encoded FOREVER requires native INCLUDE_vTaskSuspend=1 for indefinite
waiting. Other engines use their own DNS timeout policies.

The oveRTOS networking subsystem provides a portable BSD-like socket API, DNS resolution, TLS encryption, and higher-level protocol clients (HTTP, MQTT) and servers (HTTPD with WebSocket support). The blocking stack supports heap and zero-heap builds on FreeRTOS, NuttX, and Zephyr.

All networking modules require `CONFIG_OVE_NET`. When it is not set, every function is replaced by a static inline stub that returns `OVE_ERR_NOT_SUPPORTED`.

## String contracts

Rust TLS hostnames use `Option<&str>` (255 bytes, NUL rejected), with
private termination and native copying during handshake. Certificate bytes
retain explicit lengths including NUL for PEM. `TlsConfigCStr` supports native
interop. Both Rust configurations require a CA certificate and hostname.

HTTP route registration rejects methods over 7 bytes or paths over 63 bytes
before reserving a slot. WS routes have the same 63-byte path limit. Rust
text inputs use ordinary strings. Counted `ove_httpd_resp_send_n` and
`send_gz_n` borrow metadata. Binary bodies keep explicit lengths. Complete
headers must fit in 256 bytes including NUL. Overflow returns `NoMemory` in
Rust and `OutOfMemory` in Zig. `ove_httpd_resp_error_n` accepts up to 191
bytes after JSON escaping and returns `NoSpace` for longer messages without
clipping. NUL is `InvalidParam`. Preparation errors allow retry or fallback.
After the first socket attempt the response stays sent even on partial failure.
Rust `Response::json` preserves every body byte, including NUL.

`ove_httpd_log_append_n` rejects NUL before publication, keeps127 ring bytes
and broadcasts the full original span. Success means validation/dispatch,
not guaranteed delivery. `ove_httpd_ws_broadcast_n` returns a nonnegative
sent count or negative validation error, preserves binary payloads, and
validates the63-byte path before sends. NULL+0 selects all; a non-NULL empty
path selects empty. Rust exposes `broadcast(path, bytes)` and
`broadcast_all(bytes)`, returning `Result<usize>`. Raw WS send remains unsafe
because the connection handle expires at its close callback.


## Two stacks: blocking vs async

oveRTOS exposes **two** TCP/IP stacks via separate Kconfig options. Pick one per build — they are mutually exclusive at the transport layer because both want to own the MAC + ARP cache + descriptor ring.

| | `CONFIG_OVE_NET` (blocking) | `CONFIG_OVE_ASYNC_NET` (async, Rust-only) |
|---|---|---|
| TCP/IP stack | lwIP (FreeRTOS) / Zephyr net / NuttX net | smoltcp via embassy-net |
| Language | C, C++, Rust, Zig | Rust only |
| API style | Blocking BSD sockets | `embassy_net::TcpSocket`, async/await |
| TLS | mbedTLS in-tree (`net_tls`) | `embedded-tls` (crates.io) |
| HTTP client | In-tree C (`net_http`) | `reqwless` (crates.io) |
| MQTT client | In-tree C (`net_mqtt`) | `rust-mqtt` (crates.io) |
| HTTPD | In-tree C, REST + WS (`net_httpd`) | `picoserve` (crates.io) |
| SNTP | In-tree C (`net_sntp`) | `sntpc` (crates.io) |
| Boards | FreeRTOS, NuttX, and Zephyr on boards with a supported network interface | qemu-mps2-an500 (FreeRTOS+Zephyr+NuttX), stm32f746g-discovery (FreeRTOS) — hardware-verified |
| RAM | ~30-50 KB lwIP heap | ~25 KB total (3 KB StackResources + smoltcp bufs + DMA descriptors) |

The `example_net` and `example_async_net` manifests exclude `qemu-mps2-an521` (Zephyr)
and the `web` and `web-an521` browser variants.

**Use blocking when:** you're writing synchronous code, need all five protocol layers production-ready, are using C / C++ / Zig, or need cross-RTOS portability on hardware where embassy-net isn't ported yet.

**Use async when:** you want many concurrent network tasks on one thread, need `embedded-hal-async` / `embedded-io-async` interop with sensor drivers, or are already using async elsewhere (`embassy_time::Timer::after`, `AsyncUart`, etc.).

The rest of this page documents the blocking stack. For the async stack see the [`ove::async_net` Rust API docs](../rust/ove/async_net/) and the [async-networking cookbook](../cookbook/async-tcp-echo.md).

## Architecture

```mermaid
graph TD
    APP["Application"]
    HTTP["HTTP Client<br/><small>ove/net_http.h</small>"]
    MQTT["MQTT Client<br/><small>ove/net_mqtt.h</small>"]
    HTTPD["HTTP Server<br/><small>ove/net_httpd.h</small>"]
    SNTP["SNTP Client<br/><small>ove/net_sntp.h</small>"]
    TLS["TLS (mbedTLS)<br/><small>ove/net_tls.h</small>"]
    SOCK["Sockets + DNS<br/><small>ove/net.h</small>"]
    BACK["Backend<br/><small>lwIP · Zephyr zsock · NuttX</small>"]

    APP --> HTTP
    APP --> MQTT
    APP --> HTTPD
    APP --> SNTP
    APP --> SOCK
    HTTP --> TLS
    MQTT --> TLS
    HTTP --> SOCK
    MQTT --> SOCK
    HTTPD --> SOCK
    SNTP --> SOCK
    TLS --> SOCK
    SOCK --> BACK
```

Each layer only depends on the layer directly below it. The socket layer is the only backend-specific code; everything above it is portable C shared across all RTOSes.

## Kconfig Options

| Option | Default | Description |
|--------|---------|-------------|
| `CONFIG_OVE_NET` | n | Core socket API, DNS, network interface |
| `CONFIG_OVE_NET_TLS` | n | TLS sessions via mbedTLS |
| `CONFIG_OVE_NET_HTTP` | n | HTTP/1.1 client |
| `CONFIG_OVE_NET_MQTT` | n | MQTT 3.1.1 client |
| `CONFIG_OVE_NET_HTTPD` | n | Embedded HTTP server |
| `CONFIG_OVE_NET_HTTPD_WS` | n | WebSocket support for HTTPD |
| `CONFIG_OVE_NET_SNTP` | n | Simple NTP time sync |
| `CONFIG_OVE_NET_TLS_HEAP_SIZE` | 49152 | Static TLS heap size (zero-heap mode) |
| `CONFIG_OVE_NET_TLS_OUT_CONTENT_LEN` | 4096 | Largest outgoing TLS record (bytes) |
| `CONFIG_OVE_NET_HTTP_MAX_RESPONSE` | 8192 | Max HTTP response buffer |
| `CONFIG_OVE_NET_HTTPD_MAX_BODY` | 1024 | Max POST body for HTTPD |
| `CONFIG_OVE_NET_MQTT_RX_BUF` | 1024 | MQTT receive buffer |
| `CONFIG_OVE_NET_MQTT_TX_BUF` | 512 | MQTT transmit buffer |
| `CONFIG_OVE_ASYNC_NET` | n | Async stack (embassy-net) — **mutually exclusive with `CONFIG_OVE_NET`** |

### Backend pool sizing

Backend-specific compile-time pool knobs (lwIP `MEM_SIZE`, Zephyr `NET_MAX_CONN`, NuttX `TCP_PREALLOC_TCBS`, …) are documented under [Internals → Backend tuning → Networking pools](../backends/net-tuning.md). App code does not need to set them unless you are sizing for a specific traffic profile.

### Static-storage convenience macros

`OVE_NETIF_DEFINE_STATIC`, `OVE_TLS_DEFINE_STATIC`,
`OVE_HTTP_CLIENT_DEFINE_STATIC`, and `OVE_MQTT_CLIENT_DEFINE_STATIC`
declare a handle plus its storage in BSS, with a constructor that calls
the matching `_init()` before `main()`. `OVE_SOCKET_DEFINE` declares
just the storage (the socket family/type are decided at
`ove_socket_open()` time).

## Networking Error Codes

In addition to the common error codes, networking functions may return:

| Constant | Value | Meaning |
|----------|-------|---------|
| `OVE_ERR_NET_REFUSED` | -8 | Connection refused by remote host |
| `OVE_ERR_NET_UNREACHABLE` | -9 | Network or host unreachable |
| `OVE_ERR_NET_ADDR_IN_USE` | -10 | Local address already bound |
| `OVE_ERR_NET_RESET` | -11 | Connection reset by peer |
| `OVE_ERR_NET_DNS_FAIL` | -12 | DNS name resolution failed |
| `OVE_ERR_NET_CLOSED` | -13 | Connection closed by peer |
| `OVE_ERR_NET_ADDR_NOT_AVAILABLE` | -22 | Requested local address is not configured |

## Address and Network Interface

### Address Type

`ove_sockaddr_t` holds an IPv4 or IPv6 address with port. Use the helper to construct IPv4 addresses:

<!-- ove:body -->
```c
ove_sockaddr_t addr;
ove_sockaddr_ipv4(&addr, 192, 168, 1, 100, 8080);
```

### Network Interface

Before any networking, bring up the interface with static IP or DHCP:

<!-- ove:body -->
```c
ove_netif_t netif;
ove_netif_storage_t storage;
if (ove_netif_init(&netif, &storage) != OVE_OK)
    return;

ove_netif_config_t cfg = {0};
cfg.use_dhcp = 0;
ove_sockaddr_ipv4(&cfg.static_ip, 172, 1, 1, 2, 0);
ove_sockaddr_ipv4(&cfg.netmask,   255, 255, 255, 0, 0);
ove_sockaddr_ipv4(&cfg.gateway,   172, 1, 1, 1, 0);
ove_sockaddr_ipv4(&cfg.dns,       8, 8, 8, 8, 0);

int status = ove_netif_up(netif, &cfg);
ove_netif_deinit(netif);
if (status != OVE_OK)
    return;
```

For DHCP, set `cfg.use_dhcp = 1` and leave the address fields zeroed.

### Network Interface API

| Function | Description |
|----------|-------------|
| `ove_netif_init` | Initialise from caller-supplied storage |
| `ove_netif_deinit` | Release resources |
| `ove_netif_create` | Heap-allocate and initialise (heap mode) |
| `ove_netif_destroy` | Destroy heap-allocated interface |
| `ove_netif_up` | Bring interface up with config |
| `ove_netif_down` | Tear down interface |
| `ove_netif_get_addr` | Query current IP, gateway, netmask |
| `ove_netif_set_addr` | Change IP, netmask or gateway independently |
| `ove_netif_set_up` | Change administrative state |
| `ove_netif_get_hwaddr` | Read the six-byte MAC address |
| `ove_netif_get_flags` | Read interface status and capabilities |

Serialize operations on each handle. FreeRTOS registers one interface and
creates its RX task once. Competing or repeated `ove_netif_up` calls return
`OVE_ERR_BUSY` while startup is in progress or an owner holds the interface.
`ove_netif_down` stops DHCP, brings the interface down and releases ownership.
`ove_netif_set_up` changes administrative state while retaining ownership.
Deinit or destroy releases ownership and leaves connectivity in place.
The next successful `ove_netif_up` applies its own address configuration.

FreeRTOS reserves two mutexes and a mailbox before initializing lwIP.
If a reservation fails, it frees any partial reservations and skips
initialization. If TCP/IP task creation fails, it retains lwIP's initialized
state and retries only task creation on the next call. In either case,
`ove_netif_up` releases the claim and returns `OVE_ERR_NO_MEMORY`.
Any initialized handle can retry when resources are available.

On NuttX, all handles share `eth0`. Releasing a handle or calling
`ove_netif_down` leaves the interface configured. Use `ove_netif_set_up`
from a thread to change its administrative state. The driver reports carrier
(`RUNNING`) separately from administrative state (`UP`). LXP handles guest
ioctls on the coordinator thread, which can wait for the network lock and
bring the interface up or down.

NuttX requires thread context for device access. In exception context,
interface getters and runtime setters return `OVE_ERR_NOT_SUPPORTED`.
Calling `ove_netif_set_addr` with all three address arguments set to `NULL`
still succeeds because it skips device access. In thread context,
`ove_netif_set_up` succeeds if the requested state already matches.

For NuttX `ove_netif_set_addr`, supply `OVE_AF_INET` for each changed field.
With `CONFIG_NETLINK_ROUTE` or `CONFIG_NET_ARP_ACD`, changing the IP returns
`OVE_ERR_NOT_SUPPORTED` before any field changes. Mask and gateway updates
remain available. With `CONFIG_NET_ARP_ACD`, `ove_netif_set_up` also refuses
to bring a down interface up.

On Zephyr, configured `ove_netif_up` and address changes return `OVE_ERR_BUSY`
if another setup, address change or `ove_dns_resolve` is in progress. Any
handle can retry when the operation finishes. DNS lookups wait for these
operations. Reentry on the same thread returns `OVE_ERR_BUSY`. A nonzero DNS
address replaces the default servers. If setup returns `OVE_ERR_NET_DNS_FAIL`,
IP changes may already be in effect and the previous servers may be gone.

Zephyr static setup and `ove_netif_set_addr` support one non-link-local IPv4
address. A null field leaves that value unchanged. An IP-only change keeps
the existing mask. A mask without a current or supplied IP returns
`OVE_ERR_NET_ADDR_NOT_AVAILABLE`. Ambiguous addresses return `OVE_ERR_BUSY`.
Gateway-only changes are independent.

Before replacing a Zephyr IP, stop all users of the old address. Prevent
incoming and outgoing connection attempts and close sockets bound to the
old address. Replacement returns `OVE_ERR_BUSY` for a tentative address
or extra native address references. This check can miss users, including
bound UDP sockets and listening TCP sockets.

With IPv4 address conflict detection enabled, a new address may remain
tentative until detection finishes. Otherwise eligible replacements return
`OVE_ERR_NOT_SUPPORTED` when conflict detection is enabled. If native
replacement fails, restoration of the previous IP and mask is best effort.
Check the address before retrying.

## Sockets (TCP and UDP)

### Socket Lifecycle

```mermaid
sequenceDiagram
    participant App
    participant Socket

    App->>Socket: ove_socket_open (TCP or UDP)
    App->>Socket: ove_socket_connect (TCP) or ove_socket_bind (UDP)
    loop Data exchange
        App->>Socket: ove_socket_send / ove_socket_recv
    end
    App->>Socket: ove_socket_close
```

### TCP Example

<!-- ove:body -->
```c
ove_socket_t sock;
ove_socket_storage_t storage;
if (ove_socket_open(&sock, &storage, OVE_AF_INET, OVE_SOCK_STREAM) != OVE_OK)
    return;

ove_sockaddr_t dest;
const char *req = "GET / HTTP/1.0\r\nHost: example.com\r\n\r\n";
size_t sent;
char buf[512];
size_t received;
if (ove_dns_resolve("example.com", &dest, OVE_SEC(5)) == OVE_OK) {
    dest.port = 80;
    if (ove_socket_connect(sock, &dest, OVE_SEC(5)) == OVE_OK &&
        ove_socket_send(sock, req, strlen(req), &sent) == OVE_OK &&
        ove_socket_recv(sock, buf, sizeof(buf), &received, OVE_SEC(5)) == OVE_OK) {
        /* buf holds the first `received` bytes of the response */
    }
}

ove_socket_close(sock);
```

### UDP Example

An empty UDP datagram succeeds with a byte count of zero. `ove_socket_recvfrom`
also reports the sender when requested. Both `ove_socket_recvfrom` and
`ove_socket_recv` on connected UDP sockets reject a zero-capacity buffer with
`OVE_ERR_INVALID_PARAM` and leave the datagram queued. TCP end of stream
still returns `OVE_ERR_NET_CLOSED`.

<!-- ove:body -->
```c
ove_socket_t sock;
ove_socket_storage_t storage;
if (ove_socket_open(&sock, &storage, OVE_AF_INET, OVE_SOCK_DGRAM) != OVE_OK)
    return;

ove_sockaddr_t local = {0};
ove_sockaddr_ipv4(&local, 0, 0, 0, 0, 9999);

ove_sockaddr_t dest;
ove_sockaddr_ipv4(&dest, 127, 0, 0, 1, 9999);
size_t sent;
char buf[64];
size_t received;
ove_sockaddr_t src;
if (ove_socket_bind(sock, &local) == OVE_OK &&
    ove_socket_sendto(sock, "hello", 5, &sent, &dest) == OVE_OK &&
    ove_socket_recvfrom(sock, buf, sizeof(buf), &received, &src, OVE_MS(2000)) == OVE_OK) {
    /* buf holds a `received`-byte datagram from src */
}

ove_socket_close(sock);
```

### Socket API

On FreeRTOS, lwIP socket waits round positive finite durations up to whole
milliseconds and cap them at `INT32_MAX` milliseconds. The port limits each
finite wait to `portMAX_DELAY - 1` ticks. On blocking sockets, zero and
`OVE_WAIT_FOREVER` both clear the timeout for accept, recv and recvfrom.
Use `ove_socket_poll` with zero to check readiness immediately.

On NuttX, calling `ove_socket_shutdown(sock, OVE_SHUT_WR)` on a TCP socket
returns `OVE_ERR_NOT_SUPPORTED` and leaves the socket unchanged. You can
continue sending and receiving on the connection.

| Function | Description |
|----------|-------------|
| `ove_socket_open` | Open a socket with caller-supplied storage |
| `ove_socket_shutdown` | Shut down reads, writes or both on a connection |
| `ove_socket_close` | Close a socket |
| `ove_socket_connect` | Connect to a remote address (TCP) |
| `ove_socket_bind` | Bind to a local address |
| `ove_socket_listen` | Mark socket as listening (TCP server) |
| `ove_socket_accept` | Accept an incoming connection |
| `ove_socket_send` | Send data on a connected socket |
| `ove_socket_recv` | Receive data with timeout |
| `ove_socket_sendto` | Send a datagram to a destination (UDP) |
| `ove_socket_recvfrom` | Receive a datagram with source address |
| `ove_socket_create` | Heap-allocate a socket (heap mode) |
| `ove_socket_destroy` | Destroy a heap-allocated socket |

## DNS

<!-- ove:body -->
```c
ove_sockaddr_t addr;
int rc = ove_dns_resolve("example.com", &addr, OVE_SEC(10));
if (rc == OVE_OK) {
    /* addr.addr[0..3] contains the IPv4 address */
    addr.port = 80;  /* set port for subsequent connect */
}
```

The hostname must be a null-terminated C string. The timeout is in nanoseconds; use `OVE_MS(...)` or `OVE_SEC(...)` for ergonomic values.

## TLS

TLS wraps an existing TCP socket with mbedTLS encryption. Requires `CONFIG_OVE_NET_TLS`. The random generator is seeded from the board's entropy source (the STM32 hardware RNG; QEMU builds use a test-only source and say so), and certificate dates are checked against the clock `ove_sntp_sync()` sets, so verification fails until SNTP has synced once.

Keep the connected TCP socket open, at a stable address and exclusive to TLS
from handshake through session cleanup, even if the handshake fails. Pass a
trusted CA certificate in PEM (include the terminating NUL in `ca_len`) or DER
and the hostname to verify. A CA without a hostname causes
`OVE_ERR_INVALID_PARAM`. Only the C API exposes `allow_insecure` for tests
without a CA.

```c
void tls_get(ove_socket_t sock, const unsigned char *ca, size_t ca_len)
{
    ove_tls_t tls;
    ove_tls_storage_t tls_storage;
    if (ove_tls_init(&tls, &tls_storage) != OVE_OK)
        return;

    ove_tls_config_t cfg = {0};
    cfg.ca_cert = ca;
    cfg.ca_cert_len = ca_len;
    cfg.hostname = "example.com";

    static const char request[] = "GET / HTTP/1.1\r\nHost: example.com\r\n\r\n";
    if (ove_tls_handshake(tls, sock, &cfg) == OVE_OK) {
        size_t offset = 0;
        const size_t len = sizeof(request) - 1;
        while (offset < len) {
            size_t sent;
            if (ove_tls_send(tls, request + offset, len - offset, &sent) != OVE_OK ||
                sent == 0)
                break;
            offset += sent;
        }

        char buf[512];
        size_t received;
        if (offset == len && ove_tls_recv(tls, buf, sizeof(buf), &received) == OVE_OK) {
            /* Process the first received bytes of the response. */
            ove_tls_close(tls);
        }
    }
    ove_tls_deinit(tls);
}
```

`ove_tls_close` attempts to send `close_notify` and ends TLS I/O. A fatal
TLS error, peer shutdown or a nonempty send that makes no progress also
ends I/O. Once I/O ends, further valid sends and receives return
`OVE_ERR_NET_CLOSED` and `ove_tls_close` sends no alert. The session still
holds the socket. Always pair successful
`ove_tls_init` with `ove_tls_deinit` or `ove_tls_create` with `ove_tls_destroy`.
The caller closes TCP separately after cleanup. See
[TLS sessions in C++, Rust and Zig](../internals/binding-semantics.md#tls-sessions).

Sessions on different threads may run at the same time: mbedTLS's shared state (the PSA key store and random generator, and the zero-heap pool) is guarded by one oveRTOS mutex, held only inside mbedTLS and never while a session waits for the network. It is held for a whole RSA operation, though (verifying an RSA certificate chain, signing with an RSA client key), which makes every other session wait; on NuttX, which is built without `CONFIG_PRIORITY_INHERITANCE`, a high-priority session can then also wait for the threads that preempt a low-priority one. A single session must not be used from two threads at once.

With a byte count, `ove_tls_send` sends at most one record per call.
The usable payload can be smaller than `CONFIG_OVE_NET_TLS_OUT_CONTENT_LEN`
(4096 bytes by default). Use `sent` to advance the buffer and send any
remaining bytes, as the HTTP and MQTT clients do. Passing `NULL` for
`sent` sends the entire buffer across as many records as needed. If the
call fails, the peer may already have received a prefix.

Both `ove_tls_send` and `ove_tls_recv` return `OVE_ERR_NO_MEMORY` when
mbedTLS explicitly reports an allocation failure. This ends session I/O.

A client certificate chain (`cfg.client_cert`) must fit one handshake
record. Incoming records can be up to 16 KB.

## HTTP Client

Requires `CONFIG_OVE_NET_HTTP`. Handles DNS, TCP connection, optional TLS, request formatting, and response parsing internally.

Run one request at a time per client. Keep caller-supplied storage at a
fixed address until deinitialisation. In zero-heap builds, the body and
headers point into that storage. Read or copy them before starting another
request on the same client or deinitialising it. Even a failed request can
overwrite the previous bytes. In heap builds, each response owns its
buffers and can outlive the client.

In zero-heap builds each client reserves `CONFIG_OVE_NET_HTTP_MAX_RESPONSE`
bytes plus TLS session storage when `CONFIG_OVE_NET_TLS` is enabled, even
for plain HTTP. Use static storage on small stacks. Budget stack space
for the handshake itself and measure peak usage with your target configuration.

Call `ove_http_response_free` after each successful request, before reusing
the response variable.

<!-- ove:body -->
```c
ove_http_client_t client;
static ove_http_client_storage_t storage;
if (ove_http_client_init(&client, &storage) != OVE_OK)
    return;

ove_http_response_t resp;
if (ove_http_get(client, "http://example.com/", &resp) == OVE_OK) {
    /* resp.status = 200, resp.body = "...", resp.body_len = 540 */
    ove_http_response_free(&resp);
}

if (ove_http_post(client, "http://httpbin.org/post",
                  "application/json", "{\"key\":\"value\"}", 15, &resp) == OVE_OK)
    ove_http_response_free(&resp);

ove_http_client_deinit(client);
```

### HTTP Methods

| Method | Enum Value |
|--------|------------|
| GET | `OVE_HTTP_GET` |
| POST | `OVE_HTTP_POST` |
| PUT | `OVE_HTTP_PUT` |
| DELETE | `OVE_HTTP_DELETE` |
| PATCH | `OVE_HTTP_PATCH` |

### HTTP Client API

| Function | Description |
|----------|-------------|
| `ove_http_client_init` | Initialise from caller-supplied storage |
| `ove_http_client_deinit` | Release resources |
| `ove_http_get` | Perform a GET request |
| `ove_http_post` | Perform a POST request |
| `ove_http_request` | Generic request with method, body, content type |
| `ove_http_request_ex` | Extended request with custom headers |
| `ove_http_response_free` | Clear the response fields and free any heap-owned buffers |
| `ove_http_set_tls` | Set the process-wide CA and insecure opt-in for `https://` (fails closed without either) |
| `ove_http_set_client_cert` | Set the process-wide client certificate and key presented for mutual TLS |

Call both HTTPS setters from thread context only. Each request snapshots the
process-wide settings once before the handshake. The two setters update the
trust policy and client identity separately. A request can see the state
between calls. Serialize use of each HTTP client.

The client borrows the CA, certificate and key bytes. Keep each buffer alive
and unchanged until you replace or clear it and all requests using it have
finished. Rust requires immutable `'static` slices.

## MQTT Client

Requires `CONFIG_OVE_NET_MQTT`. Implements MQTT 3.1.1 with QoS 0 and 1.

```c
static void on_message(const char *topic, size_t topic_len,
                       const void *payload, size_t payload_len,
                       void *user_data)
{
    OVE_LOG_INF("MQTT: [%.*s] %.*s", (int)topic_len, topic,
                (int)payload_len, (const char *)payload);
}

void mqtt_demo(void)
{
    ove_mqtt_client_t mqtt;
    static ove_mqtt_client_storage_t storage;
    if (ove_mqtt_client_init(&mqtt, &storage) != OVE_OK)
        return;

    ove_mqtt_config_t cfg = {
        .host = "test.mosquitto.org",
        .port = 1883,
        .client_id = "my-device",
        .keep_alive_s = 30,
        .on_message = on_message,
        /* Optional authentication */
        .username = NULL,
        .password = NULL,
        /* Optional TLS — set use_tls = 1 and supply tls_ca_cert (+ tls_ca_cert_len),
         * or set tls_allow_insecure = 1 for test/dev. */
        .use_tls = 0,
        .user_data = NULL,
    };
    if (ove_mqtt_connect(mqtt, &cfg) != OVE_OK) {
        ove_mqtt_client_deinit(mqtt);
        return;
    }

    if (ove_mqtt_subscribe(mqtt, "my/topic", OVE_MQTT_QOS0) != OVE_OK ||
        ove_mqtt_publish(mqtt, "my/topic", "hello", 5, OVE_MQTT_QOS1) != OVE_OK)
        OVE_LOG_WRN("MQTT subscribe/publish failed");

    /* Call periodically to process incoming messages and send keep-alive */
    if (ove_mqtt_loop(mqtt, OVE_MS(500)) != OVE_OK)
        OVE_LOG_WRN("MQTT connection lost");

    ove_mqtt_disconnect(mqtt);
    ove_mqtt_client_deinit(mqtt);
}
```

### MQTT Client API

| Function | Description |
|----------|-------------|
| `ove_mqtt_connect` | Connect to broker with config |
| `ove_mqtt_disconnect` | Disconnect from broker |
| `ove_mqtt_publish` | Publish a message (QoS 0 or 1) |
| `ove_mqtt_subscribe` | Subscribe to a topic filter |
| `ove_mqtt_unsubscribe` | Unsubscribe from a topic |
| `ove_mqtt_loop` | Process packets and send keep-alive |

Publish requires a nonempty topic and a payload pointer for nonzero lengths.
Publish and subscribe accept QoS 0 or 1. Subscribe and unsubscribe take
filters of 1 to 63 bytes. Subscribe requires at least five RX bytes.
Invalid arguments return `OVE_ERR_INVALID_PARAM` before I/O. A new filter at
`CONFIG_OVE_NET_MQTT_MAX_SUBS` returns `OVE_ERR_NO_SPACE` before I/O.
Resubscribing sends a fresh request and reuses the existing slot.

Connect requires a successful clean-session CONNACK. QoS 1 publish,
subscribe and unsubscribe wait for a matching packet identifier. The client
ignores stale acknowledgements. A malformed complete expected reply, refusal
or grant above the requested QoS returns `OVE_ERR_NOT_SUPPORTED`. A lower
grant succeeds. Local filters change only after a successful matching reply.
A timeout leaves the broker's state uncertain.

With no stored filters, the client accepts all topics. Otherwise, each
PUBLISH matching one or more filters triggers at most one callback. A packet
that starts after SUBSCRIBE can also match the pending filter before SUBACK.
A later refusal cannot undo callbacks already delivered.

Set `keep_alive_s` in seconds. Zero selects 60 seconds. Each completed
send restarts the interval. The client sends PINGREQ when due, even during
ACK waits. If the ping fails, the client closes the transport and returns
the send error. It does not check for missing PINGRESP.

Idle polls succeed. Even an indefinite receive wait ends by the next ping,
subject to socket timing resolution. Pings do not extend ACK budgets.
The timeout covers receiving only. Sends and callbacks can take longer.

Call `ove_mqtt_loop` periodically. It drains complete buffered packets or
reads once and drains the resulting batch. One call can invoke several
callbacks. Partial packets survive timeouts. ACK waits keep bytes after
the reply for later processing. During either operation a malformed
Remaining Length or a packet exceeding `CONFIG_OVE_NET_MQTT_RX_BUF`
(including headers) closes the transport and returns `OVE_ERR_NOT_SUPPORTED`.
The same applies to a truncated or empty topic, a missing or zero QoS 1
packet identifier, or an inbound QoS above 1.

The client sends PUBACK for inbound QoS 1 before delivery, even without
a matching filter or callback. If that send fails, the receiving operation
closes the transport, skips delivery and returns the send error. Reconnect
before resuming packet operations. A clean session cannot guarantee redelivery.

## HTTP Server

Requires `CONFIG_OVE_NET_HTTPD`. Single-threaded HTTP/1.1 server with path-based routing and a built-in Tasmota-style web dashboard. Handlers, WebSocket ones included, run one at a time on the server's single `httpd` thread (8 KiB stack), so a slow handler delays every client. Routes may be registered before or after `ove_httpd_start()`, from any thread.

<!-- ove:body -->
```c
ove_httpd_register_builtin_routes();  /* /api/info, /api/leds, /api/gpio, etc. */
ove_httpd_config_t cfg = { .port = 80, .max_body_size = 1024 };
if (ove_httpd_start(&cfg) != OVE_OK)
    return;
```

### Dashboard network addresses

`/api/info` and `/api/network` read the current IPv4 address on each request.
The latter also reports the gateway and netmask. Unavailable fields show
`0.0.0.0`. FreeRTOS uses the active lwIP default, Zephyr uses its default
interface, NuttX uses `eth0` and POSIX uses the first non-loopback IPv4 address.

For the default, omit the setter. Rust callers can remove
`net_httpd::set_netif` and register the built-in routes as usual. The dashboard
needs no reference to the setup owner.

An explicit handle takes precedence for address queries only. It leaves the
listening socket unchanged. Use `ove_httpd_set_netif` in C,
`ove::httpd::set_netif` in C++, `setNetif` in Zig or unsafe
`ove::ffi::ove_httpd_set_netif` in Rust. Serialize selection with start and
stop and change it only while stopped. Stop retains the handle. Keep it valid
at a stable address and reserve it for the server until you pass a null
pointer to restore the default.

### Custom Routes

```c
static int my_handler(ove_httpd_req_t *req, ove_httpd_resp_t *resp)
{
    const char *path = ove_httpd_req_path(req);
    const char *seg  = ove_httpd_req_segment(req, 1); /* e.g. "0" from /api/items/0 */
    return ove_httpd_resp_json(resp, 200, "{\"status\":\"ok\"}");
}

int register_routes(void)
{
    return ove_httpd_route("GET", "/api/items/*", my_handler);
}
```

### Built-in Dashboard Routes

| Route | Method | Description |
|-------|--------|-------------|
| `/` | GET | Web dashboard (HTML/CSS/JS) |
| `/api/info` | GET | Device info (board, RTOS, uptime, IP, oveRTOS version) |
| `/api/leds` | GET/POST | LED state query and control |
| `/api/gpio` | GET/POST | GPIO pin read/write |
| `/api/network` | GET | Network interface status |
| `/api/log` | GET | Recent log messages |
| `/api/system/memory` | GET | System heap totals (free / used / peak). |
| `/api/system/threads` | GET | Thread list with state, priority (`priority` on the ove scale, `native_priority` as the RTOS reports it), stack usage, CPU%. |
| `/api/audio/stats` | GET | Audio graph runtime statistics (requires `CONFIG_OVE_AUDIO`). |
| `/api/infer/stats` | GET | Last inference latency and stats (requires `CONFIG_OVE_INFER`). |

### HTTPD API

| Function | Description |
|----------|-------------|
| `ove_httpd_start` | Start the HTTP server. |
| `ove_httpd_stop` | Stop the server and wait for its thread, so never call it from a handler. Open WebSocket connections get a close frame (1001) and their `on_close`. |
| `ove_httpd_set_netif` | Override the dashboard address lookup while stopped. Pass `NULL` to restore the default. |
| `ove_httpd_set_audio_graph` | Register an `ove_audio_graph` for the `/api/audio/stats` route (requires `CONFIG_OVE_AUDIO`). |
| `ove_httpd_set_model` | Register an `ove_model_t` for the `/api/infer/stats` route (requires `CONFIG_OVE_INFER`). |
| `ove_httpd_route` | Register a route handler. |
| `ove_httpd_register_builtin_routes` | Register the built-in dashboard. |
| `ove_httpd_req_method` | Get request method string. |
| `ove_httpd_req_path` | Get request path. |
| `ove_httpd_req_query` | Get query string. |
| `ove_httpd_req_body` | Get POST body. |
| `ove_httpd_req_body_len` | Get POST body length. |
| `ove_httpd_req_segment` | Get path segment by index. |
| `ove_httpd_resp_json` | Send JSON response. |
| `ove_httpd_resp_html` | Send HTML response (requires explicit `len`, not NUL-terminated). |
| `ove_httpd_resp_send` | Send response with caller-chosen content type. |
| `ove_httpd_resp_send_gz` | Send a pre-compressed gzip response (used for the bundled dashboard). |
| `ove_httpd_resp_error` | Send error response. |
| `ove_httpd_log_append` | Append a line to the in-memory log ring buffer surfaced at `/api/log`. |

### WebSocket Support

When `CONFIG_OVE_NET_HTTPD_WS` is enabled, the server supports RFC 6455 WebSocket connections. Both handlers return `void` and run on the `httpd` thread; the third argument to `ove_httpd_ws_route` is an `ove_httpd_ws_close_handler_t` (pass `NULL` if not needed), called once for every connection: when the client closes it, after a send to it fails, and at `ove_httpd_stop()`. A connection handle stays valid until its `on_close` returns, so drop every copy of it there. `ove_httpd_ws_send()` and `ove_httpd_ws_broadcast()` may be called from any thread.

```c
static void ws_on_message(ove_httpd_ws_conn_t *conn,
                          const void *data, size_t len)
{
    /* Echo back */
    if (ove_httpd_ws_send(conn, data, len) != OVE_OK)
        OVE_LOG_WRN("ws echo failed");
}

void register_ws(void)
{
    if (ove_httpd_ws_route("/ws", ws_on_message, NULL) != OVE_OK)
        return;
    ove_httpd_ws_broadcast("/ws", "hello", 5);
}
```

## SNTP

Requires `CONFIG_OVE_NET_SNTP`. Performs a single NTP query to get UTC time.

<!-- ove:body -->
```c
ove_sntp_config_t cfg = { .server = "pool.ntp.org", .timeout_ns = OVE_SEC(5) };
if (ove_sntp_sync(&cfg) != OVE_OK)
    return;
/* Passing NULL uses the built-in defaults (pool.ntp.org, 5 s timeout). */

uint32_t utc_s;     /* seconds since 1970-01-01 */
int64_t offset_us;  /* microseconds between the local clock and the last successful sync */
if (ove_sntp_get_utc(&utc_s) == OVE_OK && ove_sntp_get_offset_us(&offset_us) == OVE_OK) {
    /* use utc_s and offset_us */
}
```

## Zero-Heap Networking

When `CONFIG_OVE_ZERO_HEAP` is enabled, the entire networking stack operates without any dynamic memory allocation:

- **lwIP** (FreeRTOS): Uses static memory pools for PCBs, packet buffers, and ARP entries
- **mbedTLS**: Uses `MBEDTLS_MEMORY_BUFFER_ALLOC_C` with a static buffer (`CONFIG_OVE_NET_TLS_HEAP_SIZE`)
- **HTTP client**: Embedded response buffer and, with `CONFIG_OVE_NET_TLS`, TLS session storage
- **MQTT client**: Socket storage, and with `CONFIG_OVE_NET_TLS` the TLS session's mbedTLS contexts (~2.1 KB on a Cortex-M7), embedded in the client struct
- **All sockets**: Use `_init()`/`_deinit()` with caller-supplied `ove_*_storage_t`

For a zero-heap HTTP client, use `ove_http_client_init` with your own storage
or `OVE_HTTP_CLIENT_DEFINE_STATIC`. The C functions `ove_http_client_create`
and `ove_http_client_destroy` are available only in heap builds.

## Language Bindings

The language bindings provide networking wrappers with these type mappings:

| Concept | C | C++ | Rust | Zig |
|---------|---|-----|------|-----|
| Address | `ove_sockaddr_t` | `ove::Address` | `ove::net::Address` | `ove.Address` |
| Net interface | `ove_netif_t` | `ove::NetIf` | `ove::net::NetIf` | `ove.NetIf` |
| TCP socket | `ove_socket_t` | `ove::TcpSocket` | `ove::net::TcpStream` | `ove.TcpStream` |
| UDP socket | `ove_socket_t` | `ove::UdpSocket` | `ove::net::UdpSocket` | `ove.UdpSocket` |
| DNS resolve | `ove_dns_resolve()` | `ove::dns::resolve()` | `ove::net::dns_resolve()` | `ove.net.dns.resolve()` |
| HTTP client | `ove_http_client_t` | `ove::http::Client` | `ove::net_http::Client` | `ove.HttpClient` |
| MQTT client | `ove_mqtt_client_t` | `ove::mqtt::Client` | `ove::net_mqtt::Client` | `ove.MqttClient` |
| TLS session | `ove_tls_t` | `ove::tls::Session` | `ove::net_tls::Session` | `ove.TlsSession` |
| HTTPD start | `ove_httpd_start()` | `ove::httpd::start()` | `ove::net_httpd::start()` | `ove.net_httpd.start()` |
| HTTP client cleanup | `ove_http_client_deinit` / `ove_http_client_destroy` | Destructor | `Drop` | `defer client.deinit()` |
| HTTP response cleanup | `ove_http_response_free` | Destructor | Heap buffers freed on drop | `defer resp.destroy()` |

### Rust blocking sockets and interfaces

Use mutable bindings in both heap modes. For example, with an `Address`
named `peer` and a `Duration` named `timeout`:

```rust
let mut stream = ove::net::TcpStream::new()?;
stream.connect(&peer, timeout)?;
stream.send_all(b"hello")?;
```

`send_all` retries partial sends and returns `Error::NetClosed` if a send
writes zero bytes while data remains. An empty buffer succeeds immediately.

`NetIf`, `TcpStream` and `UdpSocket` are `Send` but not `Sync`. Move the owner
to another thread or use a mutex to serialize calls. A TLS session borrows
its stream exclusively until close or drop.

### Zig TCP streams

Both heap modes support an explicit allocator or a caller-owned slot.
After binding and listening, accept directly into fresh storage.

```zig
var listener = try ove.TcpStream.init(allocator);
defer listener.deinit();
try listener.bind(addr);
try listener.listen(1);

var slot: ove.TcpStream.Storage = .{};
var client = try listener.acceptIn(&slot, timeout_ns);
defer client.deinit();
```

Use `TcpStream.initIn(&slot)` for a caller-backed listener or outbound
stream and `listener.accept(allocator, timeout_ns)` for an allocated client.
Each accepted client remains open after listener cleanup. See
[Zig TCP ownership](../internals/binding-semantics.md#zig-tcp-ownership).

### HTTP Response Lifetime

In zero-heap builds, moving a C++ response or copying a Zig slice leaves
the bytes in the original client. Rust enforces the borrow through the last
use of the response or its slices. See the [Rust migration example](../internals/binding-semantics.md#http-clients).

### MQTT Client Lifetime

An initialized client owns at most one RX/TX buffer pair, acquired lazily in
heap mode and reused through failed connections and disconnects. Deinit/owning
cleanup closes any live transport and releases that pair. An established
connect returns `OVE_ERR_BUSY` with the original connection and callback intact.
Disconnect before reconnecting; an accepted reconnect starts a clean session
with no old local subscription filters.

Each credential must fit its16-bit wire length, and the complete encoded CONNECT
must fit `CONFIG_OVE_NET_MQTT_TX_BUF`; RX must hold at least four bytes.
Preflight errors precede allocation/network effects. Later connection errors
release transport while keeping the reusable buffer pair reachable.

Serialize operations on one client. Callbacks run synchronously inside the
receiving operation, and their views last until callback return. In C, C++
and Zig, a callback may disconnect its client. It must return before reconnect,
deinit/destroy or another packet operation on that client. Disconnect releases
the transport even if its best-effort farewell fails and retains the packet
buffers until cleanup.

In **safe Rust**, `publish`, `subscribe`, `unsubscribe` and `poll` now require a
mutable client in both heap and zero-heap modes. Use `let mut` and change
helpers to take `&mut Client`. The outer call holds the mutable borrow through
the callback. Wait for that call to return before using the same client again,
even to call `disconnect`.

### MQTT Callback Patterns

| Language | Pattern |
|----------|---------|
| C | Function pointer: `void (*)(topic, topic_len, payload, payload_len, user_data)` |
| C++ | `void (*)(std::string_view topic, std::string_view payload)` per instance |
| Rust | `fn(&str, &[u8])` via trampoline (zero `unsafe` in app code) |
| Zig | `comptime fn([]const u8, []const u8) void` via trampoline, or `connectWithContext()` for typed state |

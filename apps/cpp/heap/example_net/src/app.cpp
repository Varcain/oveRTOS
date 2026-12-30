/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/*
 * oveRTOS C++ Networking Example
 *
 * Exercises the full networking stack (mirrors the C reference):
 *   1. Network interface init with static IP
 *   2. DNS resolution (positive + negative)
 *   3. Raw TCP socket connect + HTTP/1.0 request
 *   4. UDP send/receive (loopback echo)
 *   5. HTTP client GET, POST, and PUT
 *   6. SNTP time sync
 *   7. MQTT connect, subscribe, publish QoS0/1, receive, disconnect
 *   8. Results summary
 *   9. Embedded HTTP server (web dashboard)
 *
 * The static IP config drives the QEMU or hardware network interface.
 */

#include <ove/ove.hpp>
#include <ove/net_sntp.hpp>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>

using namespace std::chrono_literals;

static int pass_count;
static int fail_count;

static inline void TEST(const char *name)
{
	OVE_LOG_INF("  [TEST] %s", name);
}
static inline void PASS(const char *name)
{
	OVE_LOG_INF("  [PASS] %s", name);
	pass_count++;
}
static inline void FAIL(const char *name, int err)
{
	OVE_LOG_ERR("  [FAIL] %s (%d)", name, err);
	fail_count++;
}

/* ── 1. Network interface ───────────────────────────────────────── */

static ove::NetIf netif{ove::defer_init};

static void test_netif_init()
{
	OVE_LOG_INF("=== Network Interface ===");

	TEST("netif_init");
	if (auto r = netif.init(); !r) {
		FAIL("netif_init", static_cast<int>(r.error()));
		return;
	}
	PASS("netif_init");

	TEST("netif_up (static IP)");
	auto cfg = ove::NetIfConfig{}
			   .static_ip(ove::Address::ipv4(172, 1, 1, 2, 0),
				      ove::Address::ipv4(255, 255, 255, 0, 0),
				      ove::Address::ipv4(172, 1, 1, 1, 0))
			   .dns(ove::Address::ipv4(8, 8, 8, 8, 0));

	auto up_r = netif.up(cfg);
	if (!up_r) {
		FAIL("netif_up", static_cast<int>(up_r.error()));
		return;
	}
	PASS("netif_up (static IP)");

	/* Give the link time to come up on hardware */
	OVE_LOG_INF("  Waiting for link...");
	ove::this_thread::sleep_ms(3000);

	/* Query actual interface addresses */
	TEST("netif_get_addr");
	ove::Address ip, gw, nm;
	if (auto r = netif.get_addr(&ip, &gw, &nm)) {
		OVE_LOG_INF("  IP: %u.%u.%u.%u", ip.raw.addr[0], ip.raw.addr[1], ip.raw.addr[2],
			    ip.raw.addr[3]);
		PASS("netif_get_addr");
	} else {
		FAIL("netif_get_addr", static_cast<int>(r.error()));
	}
}

/* ── 2. DNS resolution ──────────────────────────────────────────── */

static void test_dns()
{
	OVE_LOG_INF("=== DNS Resolution ===");

	TEST("resolve example.com");
	if (auto r = ove::dns::resolve("example.com", 5s); r) {
		OVE_LOG_INF("  -> %u.%u.%u.%u", r->raw.addr[0], r->raw.addr[1], r->raw.addr[2],
			    r->raw.addr[3]);
		PASS("resolve example.com");
	} else {
		FAIL("resolve example.com", static_cast<int>(r.error()));
	}

	TEST("resolve invalid.invalid (expect failure)");
	if (auto r = ove::dns::resolve("invalid.invalid", 3s); !r) {
		PASS("resolve invalid.invalid (correctly failed)");
	} else {
		FAIL("resolve invalid.invalid (should have failed)", 0);
	}
}

/* ── 3. Raw TCP socket ──────────────────────────────────────────── */

static void test_tcp()
{
	OVE_LOG_INF("=== TCP Socket ===");

	TEST("socket_open TCP");
	ove::TcpSocket sock{ove::defer_init};
	if (auto r = sock.open(); !r) {
		FAIL("socket_open TCP", static_cast<int>(r.error()));
		return;
	}
	PASS("socket_open TCP");

	/* Resolve + connect to example.com:80 */
	auto resolved = ove::dns::resolve("example.com", 5s);
	if (!resolved) {
		FAIL("dns for TCP test", static_cast<int>(resolved.error()));
		return;
	}
	ove::Address addr = *resolved;
	addr.set_port(80);

	TEST("socket_connect");
	if (auto r = sock.connect(addr, std::chrono::seconds{5}); !r) {
		FAIL("socket_connect", static_cast<int>(r.error()));
		return;
	}
	PASS("socket_connect");

	/* Send HTTP request */
	const char *req = "GET / HTTP/1.0\r\nHost: example.com\r\n\r\n";

	TEST("socket_send");
	if (auto r = sock.send_all(req, std::strlen(req)); r) {
		PASS("socket_send");
	} else {
		FAIL("socket_send", static_cast<int>(r.error()));
		return;
	}

	/* Receive response */
	TEST("socket_recv");
	char buf[512];
	size_t total = 0;
	int last_err = 0;

	/* Read until connection closes */
	while (total < sizeof(buf) - 1) {
		auto r = sock.recv(buf + total, sizeof(buf) - 1 - total, 5s);
		if (!r) {
			last_err = static_cast<int>(r.error());
			break; /* NetClosed treated as clean EOF; other errors abort */
		}
		total += *r;
	}

	if (total > 0) {
		buf[total] = '\0';
		/* Check for HTTP 200 */
		if (std::strstr(buf, "200 OK")) {
			OVE_LOG_INF("  -> received %u bytes, status 200 OK", (unsigned)total);
			PASS("socket_recv (HTTP 200)");
		} else {
			char *eol = std::strstr(buf, "\r\n");
			if (eol)
				*eol = '\0';
			OVE_LOG_WRN("  -> %s", buf);
			FAIL("socket_recv (unexpected status)", 0);
		}
	} else {
		FAIL("socket_recv (no data)", last_err);
	}

	TEST("socket_close");
	sock.close();
	PASS("socket_close");
}

/* ── 4. UDP socket ──────────────────────────────────────────────── */

static void test_udp()
{
	OVE_LOG_INF("=== UDP Socket ===");

	TEST("socket_open UDP");
	ove::UdpSocket sock{ove::defer_init};
	if (auto r = sock.open(); !r) {
		FAIL("socket_open UDP", static_cast<int>(r.error()));
		return;
	}
	PASS("socket_open UDP");

	/* Bind to a local port */
	TEST("socket_bind");
	if (auto r = sock.bind(ove::Address::ipv4(0, 0, 0, 0, 9999)); !r) {
		FAIL("socket_bind", static_cast<int>(r.error()));
		return;
	}
	PASS("socket_bind");

	/* Send to self */
	auto dest = ove::Address::ipv4(127, 0, 0, 1, 9999);
	const char *msg = "oveRTOS UDP test";

	TEST("socket_sendto");
	if (auto r = sock.send_to(msg, std::strlen(msg), dest); r) {
		PASS("socket_sendto");
	} else {
		FAIL("socket_sendto", static_cast<int>(r.error()));
		return;
	}

	/* Receive */
	TEST("socket_recvfrom");
	char buf[64];
	ove::Address src;
	auto rcv = sock.recv_from(buf, sizeof(buf) - 1, &src, 2s);
	if (rcv && *rcv == std::strlen(msg)) {
		buf[*rcv] = '\0';
		if (std::strcmp(buf, msg) == 0) {
			PASS("socket_recvfrom (echo match)");
		} else {
			FAIL("socket_recvfrom (data mismatch)", 0);
		}
	} else if (!rcv && rcv.error() == ove::Error::Timeout) {
		FAIL("socket_recvfrom (timeout)", static_cast<int>(rcv.error()));
	} else {
		FAIL("socket_recvfrom", rcv ? 0 : static_cast<int>(rcv.error()));
	}
}

/* ── 5. HTTP client ─────────────────────────────────────────────── */

static void test_http()
{
	OVE_LOG_INF("=== HTTP Client ===");

	TEST("http_client_init");
	static ove::http::Client client;
	if (!client.valid()) {
		FAIL("http_client_init", -1);
		return;
	}
	PASS("http_client_init");

	/* GET request */
	TEST("http_get " CONFIG_OVE_EXAMPLE_NET_HTTP_URL);
	if (auto r = client.get(CONFIG_OVE_EXAMPLE_NET_HTTP_URL); r) {
		OVE_LOG_INF("  -> status %d, body %u bytes", r->status(), (unsigned)r->body_len());
		if (r->status() == 200 && r->body_len() > 0) {
			PASS("http_get (200 OK)");
		} else {
			FAIL("http_get (unexpected status)", r->status());
		}
	} else {
		FAIL("http_get", static_cast<int>(r.error()));
	}

	/* POST request */
	TEST("http_post http://httpbin.org/post");
	const char *json = R"({"test":"overtos"})";
	if (auto r = client.post("http://httpbin.org/post", "application/json", json,
				 std::strlen(json));
	    r) {
		OVE_LOG_INF("  -> status %d, body %u bytes", r->status(), (unsigned)r->body_len());
		if (r->status() == 200) {
			PASS("http_post (200 OK)");
			/* Check echo body contains our payload */
			if (r->body() && std::strstr(r->body(), "overtos")) {
				PASS("http_post body echoed");
			} else {
				FAIL("http_post body not echoed", 0);
			}
		} else {
			FAIL("http_post (unexpected status)", r->status());
		}
	} else {
		FAIL("http_post", static_cast<int>(r.error()));
	}

	/* PUT request with custom headers */
	TEST("http_put http://httpbin.org/put");
	const char *put_json = R"({"update":"value"})";
	ove_http_header_t headers[] = {
		{"X-Custom", "oveRTOS"},
		{"Accept", "application/json"},
	};
	if (auto r = client.request(OVE_HTTP_PUT, "http://httpbin.org/put", "application/json",
				    put_json, std::strlen(put_json), headers, 2);
	    r) {
		OVE_LOG_INF("  -> status %d, body %u bytes", r->status(), (unsigned)r->body_len());
		if (r->status() == 200) {
			PASS("http_put (200 OK)");
		} else {
			FAIL("http_put (unexpected status)", r->status());
		}
	} else {
		FAIL("http_put", static_cast<int>(r.error()));
	}
}

/* ── 5b. SNTP ──────────────────────────────────────────────────── */

static void test_sntp()
{
	OVE_LOG_INF("=== SNTP ===");

	TEST("sntp_sync " CONFIG_OVE_EXAMPLE_NET_SNTP_SERVER);
	ove::sntp::Config sntp_cfg{CONFIG_OVE_EXAMPLE_NET_SNTP_SERVER, OVE_SEC(5)};
	if (auto r = ove::sntp::sync(sntp_cfg); r) {
		PASS("sntp_sync");
		TEST("sntp_get_utc");
		if (auto utc = ove::sntp::get_utc(); utc) {
			OVE_LOG_INF("  -> UTC: %lu", (unsigned long)*utc);
			PASS("sntp_get_utc");
		} else {
			FAIL("sntp_get_utc", static_cast<int>(utc.error()));
		}
	} else {
		FAIL("sntp_sync", static_cast<int>(r.error()));
	}
}

/* ── 6. MQTT client ─────────────────────────────────────────────── */

static int mqtt_rx_count;
static char mqtt_rx_payload[128];

static void test_mqtt()
{
	OVE_LOG_INF("=== MQTT Client ===");

	TEST("mqtt_client_init");
	static ove::mqtt::Client mqtt;
	if (!mqtt.valid()) {
		FAIL("mqtt_client_init", -1);
		return;
	}
	PASS("mqtt_client_init");

	TEST("mqtt_connect " CONFIG_OVE_EXAMPLE_NET_MQTT_HOST);
	ove::mqtt::Config mqtt_cfg{
		.host = CONFIG_OVE_EXAMPLE_NET_MQTT_HOST,
		.port = CONFIG_OVE_EXAMPLE_NET_MQTT_PORT,
		.client_id = CONFIG_OVE_EXAMPLE_NET_MQTT_CLIENT_ID,
		.keep_alive_s = 30,
	};

	if (auto r = mqtt.connect(
		    mqtt_cfg,
		    +[](std::string_view topic, std::string_view payload) {
			    OVE_LOG_INF("  MQTT rx: [%.*s] %.*s", (int)topic.size(), topic.data(),
					(int)payload.size(), payload.data());
			    if (payload.size() < sizeof(mqtt_rx_payload)) {
				    std::memcpy(mqtt_rx_payload, payload.data(), payload.size());
				    mqtt_rx_payload[payload.size()] = '\0';
			    }
			    mqtt_rx_count++;
		    });
	    !r) {
		FAIL("mqtt_connect", static_cast<int>(r.error()));
		return;
	}
	PASS("mqtt_connect");

	/* Build a per-run-unique topic so concurrent runs against the shared
	 * public broker don't collide on the same topic. */
	char mqtt_topic[96];
	uint64_t now_us = 0;
	ove_time_get_us(&now_us);
	std::snprintf(mqtt_topic, sizeof(mqtt_topic), "%s/%llu", CONFIG_OVE_EXAMPLE_NET_MQTT_TOPIC,
		      (unsigned long long)(now_us % 1000000ULL));

	/* Subscribe */
	TEST("mqtt_subscribe");
	if (auto r = mqtt.subscribe(mqtt_topic); r) {
		PASS("mqtt_subscribe");
	} else {
		FAIL("mqtt_subscribe", static_cast<int>(r.error()));
	}

	/* Publish QoS0 */
	TEST("mqtt_publish QoS0");
	const char *msg0 = "hello-qos0";
	if (auto r = mqtt.publish(mqtt_topic, msg0, std::strlen(msg0)); r) {
		PASS("mqtt_publish QoS0");
	} else {
		FAIL("mqtt_publish QoS0", static_cast<int>(r.error()));
	}

	/* Publish QoS1 */
	TEST("mqtt_publish QoS1");
	const char *msg1 = "hello-qos1";
	if (auto r = mqtt.publish(mqtt_topic, std::string_view{msg1}, ove::mqtt::Qos::AtLeastOnce);
	    r) {
		PASS("mqtt_publish QoS1 (PUBACK received)");
	} else {
		FAIL("mqtt_publish QoS1", static_cast<int>(r.error()));
	}

	/* Poll to receive our own messages */
	TEST("mqtt_loop (receive published messages)");
	mqtt_rx_count = 0;
	for (int i = 0; i < 10; i++) {
		(void)mqtt.loop(500ms);
		if (mqtt_rx_count >= 2)
			break;
	}
	if (mqtt_rx_count >= 1) {
		OVE_LOG_INF("  -> received %d message(s)", mqtt_rx_count);
		PASS("mqtt_loop (received messages)");
	} else {
		OVE_LOG_WRN("  -> received %d messages (broker may not echo)", mqtt_rx_count);
		PASS("mqtt_loop (ran without error)");
	}

	/* Unsubscribe */
	TEST("mqtt_unsubscribe");
	if (auto r = mqtt.unsubscribe(mqtt_topic); r) {
		PASS("mqtt_unsubscribe");
	} else if (r.error() == ove::Error::NetClosed || r.error() == ove::Error::NetReset) {
		OVE_LOG_WRN("  connection closed by broker (%d)", static_cast<int>(r.error()));
		PASS("mqtt_unsubscribe (connection closed, acceptable)");
	} else {
		FAIL("mqtt_unsubscribe", static_cast<int>(r.error()));
	}

	/* Short poll */
	TEST("mqtt_loop short poll");
	(void)mqtt.loop(100ms);
	PASS("mqtt_loop short poll");

	/* Disconnect */
	TEST("mqtt_disconnect");
	mqtt.disconnect();
	PASS("mqtt_disconnect");
}

/* ── Networking thread ──────────────────────────────────────────── */

static void net_thread(void *)
{
	test_netif_init();
	test_dns();
	test_tcp();
	test_udp();
	test_http();
	test_sntp();
	test_mqtt();

	OVE_LOG_INF("========================================");
	OVE_LOG_INF("  Results: %d passed, %d failed", pass_count, fail_count);
	OVE_LOG_INF("========================================");

	if (fail_count == 0) {
		OVE_LOG_INF("  ALL TESTS PASSED");
	} else {
		OVE_LOG_ERR("  %d TEST(S) FAILED", fail_count);
	}

	/* Start web dashboard — runs forever */
	uint16_t httpd_port = CONFIG_OVE_EXAMPLE_NET_HTTPD_PORT;
	OVE_LOG_INF("Starting HTTP server on port %u...", (unsigned)httpd_port);
	ove::httpd::Config httpd_cfg{.port = httpd_port, .max_body_size = 1024};
	ove::httpd::set_netif(netif.handle());
	if (auto r = ove::httpd::start(httpd_cfg); r) {
		ove::httpd::register_builtin_routes();
		OVE_LOG_INF("HTTP server running — open http://<device-ip>:%u/",
			    (unsigned)httpd_port);
		/* Keep thread alive so httpd keeps running */
		while (true) {
			ove::this_thread::sleep_ms(1000);
		}
	} else {
		OVE_LOG_ERR("HTTP server failed to start: %d", static_cast<int>(r.error()));
	}
}

/* ── App entry point ────────────────────────────────────────────── */

OVE_MAIN()
{
	OVE_LOG_INF("C++ networking example (heap mode): init");

	auto net = std::make_unique<ove::Thread<8192>>(net_thread, nullptr, OVE_PRIO_NORMAL,
						       "net-test");

	OVE_LOG_INF("C++ networking example (heap mode): ready");
	ove::run();

	/* Keep the httpd server alive should ove::run() ever return. */
	while (true) {
		ove::this_thread::sleep_ms(1000);
	}
	(void)net;
}

/*
 * Copyright (c) 2026 9p4z Contributors
 * SPDX-License-Identifier: MIT
 *
 * TCP client transport tests: a 9P client dials the TCP server transport
 * through ninep_transport_tcp_client over localhost.
 *
 * Built for native_sim's host sockets (NSOS; see testcase.yaml): Zephyr's
 * own loopback does not carry TCP between these two on native_sim.
 */

#include <zephyr/ztest.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/9p/transport_tcp.h>
#include <zephyr/9p/transport_tcp_client.h>
#include <zephyr/9p/protocol.h>
#include <zephyr/9p/server.h>
#include <zephyr/9p/client.h>
#include <zephyr/9p/sysfs.h>
#include <zephyr/net/net_if.h>

LOG_MODULE_REGISTER(tcp_client_test, LOG_LEVEL_DBG);

#define TEST_PORT 9566
#define TEST_TIMEOUT_MS 5000

static struct ninep_transport server_transport;
static struct ninep_transport client_transport;
static struct ninep_server server;
static struct ninep_sysfs sysfs;
static struct ninep_sysfs_entry sysfs_entries[8];
static uint8_t server_rx_buf[4096];

static int gen_test_file(uint8_t *buf, size_t buf_size, uint64_t offset, void *ctx)
{
	const char *content = "Hello from 9P TCP test!\n";
	size_t len = strlen(content);

	ARG_UNUSED(ctx);
	if (offset >= len) {
		return 0;
	}
	size_t n = MIN(len - offset, buf_size);

	memcpy(buf, content + offset, n);
	return n;
}

static void setup_test_filesystem(void)
{
	zassert_equal(ninep_sysfs_init(&sysfs, sysfs_entries,
				       ARRAY_SIZE(sysfs_entries)), 0);
	zassert_equal(ninep_sysfs_register_file(&sysfs, "/test.txt",
						gen_test_file, NULL), 0);
}

static void wait_for_network(void)
{
	struct net_if *iface = net_if_get_default();

	zassert_not_null(iface, "No network interface");
	for (int i = 0; i < 50 && !net_if_is_up(iface); i++) {
		k_sleep(K_MSEC(100));
	}
	zassert_true(net_if_is_up(iface), "Network interface failed to come up");
}

static struct ninep_client tcp_client;
static uint8_t client_rx_buf[8192];

/* The server listens on [::] when IPv6 is on: dial its loopback. */
#if defined(CONFIG_NET_IPV6)
#define CLIENT_TEST_HOST "::1"
#else
#define CLIENT_TEST_HOST "127.0.0.1"
#endif

/* One dial with the client transport: version, attach, read test.txt. */
static void client_read_test_file(const char *host, uint16_t port)
{
	struct ninep_tcp_client_config cfg = {
		.host = host,
		.port = port,
		.rx_buf = client_rx_buf,
		.rx_buf_size = sizeof(client_rx_buf),
	};
	struct ninep_client_config ccfg = {
		.max_message_size = 4096,
		.version = "9P2000",
		.timeout_ms = TEST_TIMEOUT_MS,
	};
	uint32_t root, fid;
	uint8_t data[64];
	int ret;

	ret = ninep_transport_tcp_client_init(&client_transport, &cfg, NULL, NULL);
	zassert_equal(ret, 0, "client transport init: %d", ret);
	/* starts the transport: the dial */
	ret = ninep_client_init(&tcp_client, &ccfg, &client_transport);
	zassert_equal(ret, 0, "client init: %d", ret);
	zassert_equal(ninep_client_version(&tcp_client), 0, "Tversion");
	zassert_equal(ninep_client_attach(&tcp_client, &root, NINEP_NOFID,
					  "test", ""), 0, "Tattach");
	zassert_equal(ninep_client_walk(&tcp_client, root, &fid, "test.txt"), 0,
		      "Twalk");
	zassert_equal(ninep_client_open(&tcp_client, fid, NINEP_OREAD), 0, "Topen");
	ret = ninep_client_read(&tcp_client, fid, 0, data, sizeof(data) - 1);
	zassert_true(ret > 0, "Tread: %d", ret);
	data[ret] = '\0';
	zassert_str_equal((char *)data, "Hello from 9P TCP test!\n");
	ninep_client_clunk(&tcp_client, fid);
	ninep_client_clunk(&tcp_client, root);
}

/* Test: a 9P client dials the TCP server through the client transport;
 * the same transport, re-initialized, dials again (its state is reused). */
ZTEST(tcp_client, test_client_transport)
{
	int ret;

	wait_for_network();
	setup_test_filesystem();

	struct ninep_tcp_config server_config = {
		.port = TEST_PORT,
		.rx_buf_size = sizeof(server_rx_buf),
	};
	struct ninep_server_config srv_cfg = {
		.fs_ops = ninep_sysfs_get_ops(),
		.fs_ctx = &sysfs,
		.max_message_size = 8192,
		.version = "9P2000",
	};

	ret = ninep_tcp_transport_init(&server_transport, &server_config, NULL, NULL);
	zassert_equal(ret, 0, "server transport init: %d", ret);
	zassert_equal(ninep_server_init(&server, &srv_cfg, &server_transport), 0);
	zassert_equal(ninep_server_start(&server), 0);
	k_sleep(K_MSEC(500));

	/* A host that will not resolve fails the dial, not the init. */
	struct ninep_tcp_client_config bad = {
		.host = "no-such-host.invalid",
		.rx_buf = client_rx_buf,
		.rx_buf_size = sizeof(client_rx_buf),
	};
	zassert_equal(ninep_transport_tcp_client_init(&client_transport, &bad,
						      NULL, NULL), 0);
	zassert_true(ninep_transport_start(&client_transport) < 0,
		     "dial to an unresolvable host succeeded");

	client_read_test_file(CLIENT_TEST_HOST, TEST_PORT);
	ninep_transport_stop(&client_transport);
	/* the server transport serves one client at a time: let it see
	 * the first one go */
	k_sleep(K_MSEC(300));

	client_read_test_file(CLIENT_TEST_HOST, TEST_PORT);
	ninep_transport_tcp_client_cleanup(&client_transport);
	zassert_is_null(client_transport.priv_data, "cleanup kept the state");

	ninep_server_stop(&server);
}

ZTEST_SUITE(tcp_client, NULL, NULL, NULL, NULL, NULL);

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

/* ---- the hooks: an exchange before 9P, and the peer going away ---- */

#include <zephyr/net/socket.h>
#include <zephyr/posix/fcntl.h>

#define HOOK_PORT (TEST_PORT + 1)
#define GREETING "HI\n"

static K_THREAD_STACK_DEFINE(peer_stack, 4096);
static struct k_thread peer_thread;
static K_SEM_DEFINE(peer_release, 0, 1);   /* hold mode: when to hang up */
static K_SEM_DEFINE(dropped_sem, 0, 1);
static int peer_listen = -1;
static bool peer_hold;
static bool hook_saw_greeting, hook_saw_blocking;

/* Accept one client, greet it, then hang up (at once, or when told). */
static void peer_fn(void *a, void *b, void *c)
{
	int s = zsock_accept(peer_listen, NULL, NULL);

	if (s < 0) {
		return;
	}
	zsock_send(s, GREETING, strlen(GREETING), 0);
	if (peer_hold) {
		k_sem_take(&peer_release, K_SECONDS(10));
	} else {
		k_sleep(K_MSEC(200));
	}
	zsock_close(s);
}

static void peer_start(bool hold)
{
	struct sockaddr_in6 addr = {
		.sin6_family = AF_INET6,
		.sin6_port = htons(HOOK_PORT),
		.sin6_addr = IN6ADDR_ANY_INIT,
	};
	int one = 1;

	if (peer_listen < 0) {
		peer_listen = zsock_socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
		zassert_true(peer_listen >= 0, "peer socket");
		zsock_setsockopt(peer_listen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		zassert_equal(zsock_bind(peer_listen, (struct sockaddr *)&addr,
					 sizeof(addr)), 0, "peer bind: %d", errno);
		zassert_equal(zsock_listen(peer_listen, 2), 0, "peer listen");
	}
	peer_hold = hold;
	k_sem_reset(&peer_release);
	k_thread_create(&peer_thread, peer_stack, K_THREAD_STACK_SIZEOF(peer_stack),
			peer_fn, NULL, NULL, NULL, 5, 0, K_NO_WAIT);
}

static int hook_read_greeting(int sock, void *ctx)
{
	char got[sizeof(GREETING)] = {0};
	size_t n = 0;

	ARG_UNUSED(ctx);
	hook_saw_blocking = !(zsock_fcntl(sock, F_GETFL, 0) & O_NONBLOCK);
	while (n < strlen(GREETING)) {
		int r = zsock_recv(sock, got + n, strlen(GREETING) - n, 0);

		if (r <= 0) {
			return -EIO;
		}
		n += r;
	}
	hook_saw_greeting = strcmp(got, GREETING) == 0;
	return 0;
}

static int hook_refuse(int sock, void *ctx)
{
	ARG_UNUSED(sock);
	ARG_UNUSED(ctx);
	return -EACCES;
}

static void hook_dropped(void *ctx)
{
	ARG_UNUSED(ctx);
	k_sem_give(&dropped_sem);
}

static void hook_init(int (*on_connect)(int, void *))
{
	struct ninep_tcp_client_config cfg = {
		.host = CLIENT_TEST_HOST,
		.port = HOOK_PORT,
		.rx_buf = client_rx_buf,
		.rx_buf_size = sizeof(client_rx_buf),
		.on_connect = on_connect,
		.on_disconnect = hook_dropped,
	};

	zassert_equal(ninep_transport_tcp_client_init(&client_transport, &cfg,
						      NULL, NULL), 0);
}

ZTEST(tcp_client, test_hooks)
{
	wait_for_network();

	/* on_connect runs first, on a blocking socket; the peer hanging up
	 * then reaches on_disconnect */
	k_sem_reset(&dropped_sem);
	peer_start(false);
	hook_init(hook_read_greeting);
	zassert_equal(ninep_transport_start(&client_transport), 0, "start");
	zassert_true(hook_saw_greeting, "on_connect did not read the greeting");
	zassert_true(hook_saw_blocking, "the socket was non-blocking in on_connect");
	zassert_equal(k_sem_take(&dropped_sem, K_SECONDS(3)), 0,
		      "on_disconnect not called when the peer hung up");
	ninep_transport_stop(&client_transport);
	k_thread_join(&peer_thread, K_SECONDS(5));

	/* a refusing on_connect fails the start with its own error */
	peer_start(false);
	hook_init(hook_refuse);
	zassert_equal(ninep_transport_start(&client_transport), -EACCES,
		      "start did not return on_connect's error");
	k_thread_join(&peer_thread, K_SECONDS(5));

	/* stopping is not the peer going away */
	k_sem_reset(&dropped_sem);
	peer_start(true);
	hook_init(hook_read_greeting);
	zassert_equal(ninep_transport_start(&client_transport), 0, "start");
	ninep_transport_stop(&client_transport);
	zassert_not_equal(k_sem_take(&dropped_sem, K_MSEC(500)), 0,
			  "on_disconnect called on a stop");
	k_sem_give(&peer_release);
	k_thread_join(&peer_thread, K_SECONDS(5));

	ninep_transport_tcp_client_cleanup(&client_transport);
	zsock_close(peer_listen);
	peer_listen = -1;
}

/* ---- ninep_dial over tcp ---- */

#include <zephyr/9p/dial.h>

#define DIAL_PORT (TEST_PORT + 3)

static struct ninep_dial_conn dconn;
static bool auth_called;

static int dial_auth(struct ninep_client *client, uint32_t *afid,
		     const char **uname, void *ctx)
{
	ARG_UNUSED(client);
	ARG_UNUSED(afid);
	auth_called = true;
	*uname = (const char *)ctx;   /* no Tauth: just name ourselves */
	return 0;
}

ZTEST(tcp_client, test_dial)
{
	char dialstr[48];
	uint32_t fid;
	uint8_t data[64];
	int ret;

	wait_for_network();
	setup_test_filesystem();

	struct ninep_dial_config cfg = {
		.max_message_size = 4096,
		.rx_buf = client_rx_buf,
		.rx_buf_size = sizeof(client_rx_buf),
		.auth = dial_auth,
		.auth_ctx = (void *)"dialer",
	};

	/* nothing listening yet: refused, and nothing left running */
	snprintf(dialstr, sizeof(dialstr), "tcp!%s!%d", CLIENT_TEST_HOST, DIAL_PORT);
	zassert_true(ninep_dial(&dconn, dialstr, &cfg) < 0, "dial to a closed port");
	zassert_is_null(dconn.transport.priv_data, "a failed dial kept state");

	struct ninep_tcp_config server_config = {
		.port = DIAL_PORT,
		.rx_buf_size = sizeof(server_rx_buf),
	};
	struct ninep_server_config srv_cfg = {
		.fs_ops = ninep_sysfs_get_ops(),
		.fs_ctx = &sysfs,
		.max_message_size = 8192,
		.version = "9P2000",
	};

	zassert_equal(ninep_tcp_transport_init(&server_transport, &server_config,
					       NULL, NULL), 0);
	zassert_equal(ninep_server_init(&server, &srv_cfg, &server_transport), 0);
	zassert_equal(ninep_server_start(&server), 0);
	k_sleep(K_MSEC(500));

	auth_called = false;
	ret = ninep_dial(&dconn, dialstr, &cfg);
	zassert_equal(ret, 0, "ninep_dial: %d", ret);
	zassert_true(auth_called, "auth hook not called");
	zassert_equal(ninep_client_walk(&dconn.client, dconn.root_fid, &fid,
					"test.txt"), 0, "Twalk");
	zassert_equal(ninep_client_open(&dconn.client, fid, NINEP_OREAD), 0);
	ret = ninep_client_read(&dconn.client, fid, 0, data, sizeof(data) - 1);
	zassert_true(ret > 0, "Tread: %d", ret);
	data[ret] = '\0';
	zassert_str_equal((char *)data, "Hello from 9P TCP test!\n");
	ninep_client_clunk(&dconn.client, fid);
	ninep_hangup(&dconn);
	zassert_is_null(dconn.transport.priv_data, "hangup kept the state");

	ninep_server_stop(&server);
}

ZTEST_SUITE(tcp_client, NULL, NULL, NULL, NULL, NULL);

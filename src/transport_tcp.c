/*
 * Copyright (c) 2025 9p4z Contributors
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/9p/transport_tcp.h>
#include <zephyr/9p/protocol.h>
#include <zephyr/net/socket.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <string.h>
#include <errno.h>

LOG_MODULE_REGISTER(ninep_tcp_transport, CONFIG_NINEP_LOG_LEVEL);

#define TCP_RECV_THREAD_STACK_SIZE 4096
#define TCP_RECV_THREAD_PRIORITY 5

struct tcp_transport_data {
	int listen_sock;
	int client_sock;
	uint16_t port;
	uint8_t *rx_buf;
	size_t rx_buf_size;
	k_tid_t recv_tid;
	bool active;
	struct k_thread recv_thread;
	k_thread_stack_t recv_stack[K_KERNEL_STACK_LEN(TCP_RECV_THREAD_STACK_SIZE)];
};

static void tcp_recv_thread_fn(void *arg1, void *arg2, void *arg3)
{
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	struct ninep_transport *transport = arg1;
	struct tcp_transport_data *data = transport->priv_data;
	size_t rx_offset = 0;
	uint32_t expected_size = 0;
	bool header_received = false;

	LOG_INF("TCP receive thread started");

	while (data->active) {
		/* Wait for client connection if not connected */
		if (data->client_sock < 0) {
			struct sockaddr_storage client_addr;
			socklen_t client_addr_len = sizeof(client_addr);

			LOG_INF("Waiting for client connection on port %d", data->port);
			data->client_sock = zsock_accept(data->listen_sock,
			                            (struct sockaddr *)&client_addr,
			                            &client_addr_len);
			if (data->client_sock < 0) {
				if (errno == EAGAIN || errno == EWOULDBLOCK) {
					k_sleep(K_MSEC(100));
					continue;
				}
				LOG_ERR("Accept failed: %d", errno);
				k_sleep(K_SECONDS(1));
				continue;
			}

			/* Log client connection with address */
			char addr_str[INET6_ADDRSTRLEN];
			if (client_addr.ss_family == AF_INET6) {
				struct sockaddr_in6 *addr6 = (struct sockaddr_in6 *)&client_addr;
				zsock_inet_ntop(AF_INET6, &addr6->sin6_addr,
				               addr_str, sizeof(addr_str));
				LOG_INF("Client connected from [%s]:%d",
				        addr_str, ntohs(addr6->sin6_port));
			} else {
				struct sockaddr_in *addr4 = (struct sockaddr_in *)&client_addr;
				zsock_inet_ntop(AF_INET, &addr4->sin_addr,
				               addr_str, sizeof(addr_str));
				LOG_INF("Client connected from %s:%d",
				        addr_str, ntohs(addr4->sin_port));
			}

			/* Reset receive state for new connection */
			rx_offset = 0;
			expected_size = 0;
			header_received = false;
		}

		/* Read what the message in hand still needs: the 7-byte header
		 * first, then the rest of it in one go.  A byte per recv() cost
		 * a system call per byte -- ~17 KB/s on an ESP32, less than a
		 * mono audio stream. */
		size_t want = header_received ? expected_size : 7;
		int ret = zsock_recv(data->client_sock, data->rx_buf + rx_offset,
				     want - rx_offset, 0);

		if (ret < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				/* Wait for the next segment -- poll wakes the moment it
				 * lands.  A fixed sleep here stalled every segment of a
				 * message, and with the node's small receive window the
				 * sender stalled with it: ~30 KB/s over Wi-Fi.  The
				 * timeout only bounds how long `active` goes unchecked. */
				struct zsock_pollfd pfd = {
					.fd = data->client_sock,
					.events = ZSOCK_POLLIN,
				};
				zsock_poll(&pfd, 1, 100);
				continue;
			}
			LOG_ERR("Receive error: %d", errno);
			zsock_close(data->client_sock);
			data->client_sock = -1;
			continue;
		} else if (ret == 0) {
			LOG_INF("Client disconnected");
			zsock_close(data->client_sock);
			data->client_sock = -1;
			continue;
		}
		rx_offset += (size_t)ret;

		/* Parse header if we have enough bytes */
		if (!header_received && rx_offset >= 7) {
			struct ninep_msg_header hdr;

			if (ninep_parse_header(data->rx_buf, rx_offset, &hdr) == 0 &&
			    hdr.size >= 7 && hdr.size <= data->rx_buf_size) {
				expected_size = hdr.size;
				header_received = true;
				LOG_DBG("Header received: size=%u type=%u tag=%u",
				        hdr.size, hdr.type, hdr.tag);
			} else {
				/* A stream has no way back into step: drop the client */
				LOG_WRN("Bad message header (size %u), dropping the client",
				        hdr.size);
				zsock_close(data->client_sock);
				data->client_sock = -1;
				rx_offset = 0;
				continue;
			}
		}

		/* Check if we have a complete message */
		if (header_received && rx_offset >= expected_size) {
			LOG_DBG("Complete message received: %u bytes", expected_size);

			/* Deliver complete message */
			if (transport->recv_cb) {
				transport->recv_cb(transport, data->rx_buf,
				                   expected_size, transport->user_data);
			}

			/* Reset for next message */
			rx_offset = 0;
			header_received = false;
			expected_size = 0;
		}
	}

	LOG_INF("TCP receive thread exiting");
}

static int tcp_send(struct ninep_transport *transport, const uint8_t *buf,
                    size_t len)
{
	struct tcp_transport_data *data = transport->priv_data;

	if (data->client_sock < 0) {
		return -ENOTCONN;
	}

	/* The whole message or nothing: Zephyr's TCP takes what its window
	 * and buffers hold and returns short, and the rest of a 9P message
	 * left behind desyncs the stream for good. */
	size_t off = 0;

	while (off < len) {
		int ret = zsock_send(data->client_sock, buf + off, len - off, 0);

		if (ret < 0) {
			if (errno == EAGAIN || errno == ENOBUFS) {
				k_sleep(K_MSEC(10));
				continue;
			}
			LOG_ERR("Send failed: %d", errno);
			return -errno;
		}
		off += ret;
	}

	LOG_DBG("Sent %zu bytes", len);
	return (int)len;
}

static int tcp_start(struct ninep_transport *transport)
{
	struct tcp_transport_data *data = transport->priv_data;
	int ret;

#if defined(CONFIG_NET_IPV6)
	/* Use IPv6 socket in dual-stack mode when IPv6 is available */
	struct sockaddr_in6 addr;

	data->listen_sock = zsock_socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
	if (data->listen_sock < 0) {
		LOG_ERR("Failed to create IPv6 socket: %d", errno);
		return -errno;
	}

	/* Allow reuse of address */
	int opt = 1;
	ret = zsock_setsockopt(data->listen_sock, SOL_SOCKET, SO_REUSEADDR,
	                 &opt, sizeof(opt));
	if (ret < 0) {
		LOG_WRN("Failed to set SO_REUSEADDR: %d", errno);
	}

	/* Disable IPv6-only mode to allow IPv4-mapped IPv6 addresses */
	opt = 0;
	ret = zsock_setsockopt(data->listen_sock, IPPROTO_IPV6, IPV6_V6ONLY,
	                 &opt, sizeof(opt));
	if (ret < 0) {
		LOG_WRN("Failed to set IPV6_V6ONLY: %d", errno);
	}

	/* Bind to port on all interfaces (IPv6 and IPv4-mapped) */
	memset(&addr, 0, sizeof(addr));
	addr.sin6_family = AF_INET6;
	addr.sin6_addr = in6addr_any;
	addr.sin6_port = htons(data->port);

	ret = zsock_bind(data->listen_sock, (struct sockaddr *)&addr, sizeof(addr));
	if (ret < 0) {
		LOG_ERR("Failed to bind to port %d: %d", data->port, errno);
		zsock_close(data->listen_sock);
		return -errno;
	}

	LOG_INF("Listening on port %d (IPv6 dual-stack)", data->port);
#else
	/* IPv4-only mode when IPv6 is not available */
	struct sockaddr_in addr;

	data->listen_sock = zsock_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (data->listen_sock < 0) {
		LOG_ERR("Failed to create socket: %d", errno);
		return -errno;
	}

	/* Allow reuse of address */
	int opt = 1;
	ret = zsock_setsockopt(data->listen_sock, SOL_SOCKET, SO_REUSEADDR,
	                 &opt, sizeof(opt));
	if (ret < 0) {
		LOG_WRN("Failed to set SO_REUSEADDR: %d", errno);
	}

	/* Bind to port on all IPv4 interfaces */
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = INADDR_ANY;
	addr.sin_port = htons(data->port);

	ret = zsock_bind(data->listen_sock, (struct sockaddr *)&addr, sizeof(addr));
	if (ret < 0) {
		LOG_ERR("Failed to bind to port %d: %d", data->port, errno);
		zsock_close(data->listen_sock);
		return -errno;
	}

	LOG_INF("Listening on port %d (IPv4)", data->port);
#endif

	/* Listen for connections */
	ret = zsock_listen(data->listen_sock, 1);
	if (ret < 0) {
		LOG_ERR("Failed to listen: %d", errno);
		zsock_close(data->listen_sock);
		return -errno;
	}

	/* Start receive thread */
	data->active = true;
	data->client_sock = -1;
	data->recv_tid = k_thread_create(&data->recv_thread, data->recv_stack,
	                                  K_KERNEL_STACK_SIZEOF(data->recv_stack),
	                                  tcp_recv_thread_fn, transport, NULL, NULL,
	                                  TCP_RECV_THREAD_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(data->recv_tid, "9p_tcp_recv");

	return 0;
}

static int tcp_stop(struct ninep_transport *transport)
{
	struct tcp_transport_data *data = transport->priv_data;

	data->active = false;

	if (data->recv_tid) {
		k_thread_join(data->recv_tid, K_FOREVER);
	}

	if (data->client_sock >= 0) {
		zsock_close(data->client_sock);
		data->client_sock = -1;
	}

	if (data->listen_sock >= 0) {
		zsock_close(data->listen_sock);
		data->listen_sock = -1;
	}

	LOG_INF("TCP transport stopped");
	return 0;
}

static const struct ninep_transport_ops tcp_transport_ops = {
	.send = tcp_send,
	.start = tcp_start,
	.stop = tcp_stop,
};

int ninep_tcp_transport_init(struct ninep_transport *transport,
                              const struct ninep_tcp_config *config,
                              ninep_transport_recv_cb_t recv_cb,
                              void *user_data)
{
	if (!transport || !config) {
		return -EINVAL;
	}

	/* Allocate private data */
	struct tcp_transport_data *data = k_malloc(sizeof(*data));

	if (!data) {
		return -ENOMEM;
	}

	memset(data, 0, sizeof(*data));

	/* Allocate receive buffer */
	data->rx_buf = k_malloc(config->rx_buf_size);
	if (!data->rx_buf) {
		k_free(data);
		return -ENOMEM;
	}

	data->rx_buf_size = config->rx_buf_size;
	data->port = config->port ? config->port : 564;  /* Default 9P port */
	data->listen_sock = -1;
	data->client_sock = -1;

	/* Initialize transport */
	transport->ops = &tcp_transport_ops;
	transport->recv_cb = recv_cb;
	transport->user_data = user_data;
	transport->priv_data = data;

	LOG_INF("TCP transport initialized (port=%d, buf_size=%zu)",
	        data->port, data->rx_buf_size);

	return 0;
}

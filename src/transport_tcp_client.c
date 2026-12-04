/*
 * Copyright (c) 2024-2026 9p4z Contributors
 * SPDX-License-Identifier: MIT
 *
 * 9P TCP client transport: dial out to a 9P server (see the header).
 *
 * zsock_* throughout, so the one file serves Zephyr's own TCP stack, the
 * host sockets native_sim offloads to, and Emscripten's TCP-over-WebSocket.
 * The receive thread reads what the socket has, frames 9P messages by
 * their size header and hands each to recv_cb.
 */

#include <zephyr/9p/transport_tcp_client.h>
#include <zephyr/9p/protocol.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/socket.h>
#include <zephyr/posix/fcntl.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>

LOG_MODULE_REGISTER(ninep_tcp_client, CONFIG_NINEP_LOG_LEVEL);

#define TCP_CLIENT_RECV_STACK_SIZE CONFIG_NINEP_TCP_CLIENT_RECV_STACK_SIZE
#define TCP_CLIENT_RECV_PRIORITY   5
#define TCP_CLIENT_DEFAULT_PORT    564
#define TCP_CLIENT_HOST_MAX        64

struct tcp_client_data {
	int sock;
	char host[TCP_CLIENT_HOST_MAX];
	uint16_t port;

	uint8_t *rx_buf;
	size_t rx_buf_size;

	void *(*stack_alloc)(size_t size);
	void (*stack_free)(void *stack);
	int (*on_connect)(int sock, void *ctx);
	void (*on_disconnect)(void *ctx);
	void *ctx;

	bool active;
	struct ninep_transport *transport;

	/* The thread object is in the state, which comes from the system
	 * heap: internal RAM, as a k_thread must be (never PSRAM). */
	struct k_thread recv_thread;
	k_tid_t recv_tid;
	void *recv_stack;   /* taken on start, given back on stop */
};

static const struct ninep_transport_ops tcp_client_ops;

static void *default_stack_alloc(size_t size)
{
	return k_aligned_alloc(Z_KERNEL_STACK_OBJ_ALIGN, K_KERNEL_STACK_LEN(size));
}

static void default_stack_free(void *stack)
{
	k_free(stack);
}

/*
 * Waiting for the next bytes.  Native builds block in poll(), which wakes
 * the moment they arrive: a 9P client waits on every reply, so any delay
 * here is taken straight off throughput (a stream to a speaker node lost a
 * quarter of its rate to a sleep-and-retry loop).
 *
 * Emscripten polls instead, backing off toward TCP_RX_IDLE_MAX_MS while the
 * connection stays quiet: a spin there starves the browser event loop that
 * delivers WebSocket frames and renders the page, and a connection with
 * bytes in flight resets to 1 ms on every read.
 */
#define TCP_RX_IDLE_MAX_MS 16

static void tcp_client_recv_thread(void *arg1, void *arg2, void *arg3)
{
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	struct ninep_transport *transport = arg1;
	struct tcp_client_data *data = transport->priv_data;
	size_t rx_offset = 0;
	uint32_t expected_size = 0;
	bool header_received = false;
#ifdef __EMSCRIPTEN__
	int idle_polls = 0;   /* consecutive empty reads; resets on data */
#endif

	LOG_INF("TCP client recv thread started (fd=%d)", data->sock);

	/* Read in chunks, as much as the socket has in one call, then frame
	 * every complete message the bytes hold; a tail stays in rx_buf for
	 * the next read.  (Byte-at-a-time reads capped throughput near 1 kB/s
	 * and overflowed the network buffer pool under streamed replies.) */
	while (data->active) {
		size_t avail = data->rx_buf_size - rx_offset;
		if (avail == 0) {
			LOG_WRN("TCP RX buffer overflow, resetting");
			rx_offset = 0;
			header_received = false;
			expected_size = 0;
			continue;
		}

		int ret = zsock_recv(data->sock, data->rx_buf + rx_offset,
				     avail, 0);
		if (ret < 0) {
			if (errno == ENOTCONN || errno == EINPROGRESS) {
				/* WebSocket still opening on Emscripten. */
				k_msleep(1);
				continue;
			}
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
#ifdef __EMSCRIPTEN__
				int ms = idle_polls < 4 ? 1
				       : idle_polls < 16 ? 4 : TCP_RX_IDLE_MAX_MS;
				if (idle_polls < 64) {
					idle_polls++;
				}
				k_msleep(ms);
#else
				/* the timeout only bounds how long `active`
				 * goes unchecked */
				struct zsock_pollfd pfd = {
					.fd = data->sock,
					.events = ZSOCK_POLLIN,
				};
				zsock_poll(&pfd, 1, 100);
#endif
				continue;
			}
			LOG_ERR("TCP recv error: %d", errno);
			break;
		}
		if (ret == 0) {
			LOG_INF("TCP server disconnected");
			break;
		}

#ifdef __EMSCRIPTEN__
		idle_polls = 0;   /* got data — back to fast polling */
#endif
		rx_offset += (size_t)ret;

		/* Drain whatever complete frames we now have in rx_buf. */
		while (data->active) {
			if (!header_received) {
				if (rx_offset < 7) break;  /* need more bytes */
				struct ninep_msg_header hdr;
				if (ninep_parse_header(data->rx_buf, rx_offset,
						       &hdr) != 0) {
					/* Stream desync -- most often upstream
					 * drops (a WiFi RX buffer exhausted,
					 * leaving holes). Slide forward a byte
					 * and retry rather than dropping the
					 * whole buffer, which throws away
					 * mid-message bytes and tends to stay
					 * out of sync. */
					LOG_WRN("TCP RX invalid header, sliding");
					memmove(data->rx_buf, data->rx_buf + 1,
						rx_offset - 1);
					rx_offset--;
					continue;
				}
				expected_size = hdr.size;
				header_received = true;
			}

			if (rx_offset < expected_size) break;  /* incomplete */

			if (transport->recv_cb) {
				transport->recv_cb(transport, data->rx_buf,
						   expected_size,
						   transport->user_data);
			}

			/* Slide the next message's prefix to the front. */
			size_t leftover = rx_offset - expected_size;
			if (leftover > 0) {
				memmove(data->rx_buf,
					data->rx_buf + expected_size,
					leftover);
			}
			rx_offset = leftover;
			header_received = false;
			expected_size = 0;
		}
	}

	/* Still active: the peer went away, not a stop. Tell the owner. */
	bool dropped = data->active;

	data->active = false;
	LOG_INF("TCP client recv thread exiting");
	if (dropped && data->on_disconnect) {
		data->on_disconnect(data->ctx);
	}
}

static int tcp_client_send(struct ninep_transport *transport,
			   const uint8_t *buf, size_t len)
{
	struct tcp_client_data *data = transport->priv_data;

	if (!data || data->sock < 0) {
		return -ENOTCONN;
	}

#ifdef __EMSCRIPTEN__
	/* CRITICAL (Emscripten only): send the whole 9P message in EXACTLY ONE
	 * zsock_send() and NEVER re-send.
	 *
	 * Emscripten's TCP-over-WebSocket maps a send() to one atomic WebSocket
	 * frame and *queues* the bytes on every call (ws.send when OPEN, an
	 * internal pending queue while CONNECTING) -- but it can still report a
	 * short count or EAGAIN AFTER queuing.  A partial-resend loop then puts a
	 * duplicate (and a third, byte-shifted) copy of the same 9P message on the
	 * wire, which desyncs the server's byte-framed 9P stream -- a duplicate
	 * Twrite (same tag, twice).  A client whose reader floods requests
	 * pressures the send buffer and triggers it; a sequential one never
	 * does.  Since the frame is always queued, sending once and trusting the
	 * queue is both correct and impossible to duplicate.  (A genuine hard
	 * error still surfaces.) */
	int ret = zsock_send(data->sock, buf, len, 0);
	if (ret < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
	    errno != ENOTCONN && errno != EINPROGRESS) {
		LOG_ERR("TCP send error: %d", errno);
		return -errno;
	}
	if (ret >= 0 && (size_t)ret != len) {
		LOG_DBG("WS send queued (reported %d of %zu, not resending)",
			ret, len);
	}
	return (int)len;
#else
	size_t sent = 0;

	/* The whole message: a short send returns an honest count, so sending
	 * the rest cannot duplicate, and leaving it unsent would desync the
	 * stream.  The retry spin is bounded. */
	int spin_iters = 0;
	const int SPIN_MAX = 5000;

	while (sent < len) {
		int ret = zsock_send(data->sock, buf + sent, len - sent,
				     ZSOCK_MSG_DONTWAIT);

		if (ret < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK ||
			    errno == ENOTCONN || errno == EINPROGRESS) {
				/* Transient: TCP buffer briefly full.  Yield. */
				if (++spin_iters > SPIN_MAX) {
					LOG_ERR("TCP send stuck %d ms "
						"(errno=%d) -- giving up",
						spin_iters, errno);
					return -errno;
				}
				k_msleep(1);
				continue;
			}
			LOG_ERR("TCP send error: %d", errno);
			return -errno;
		}
		if (ret == 0) {
			LOG_WRN("TCP send returned 0 (zero progress) -- yielding");
			k_msleep(1);
			continue;
		}
		sent += ret;
	}

	LOG_DBG("TCP sent %zu bytes", sent);
	return (int)len;
#endif
}

/* Resolve the host, connect to the first address that answers, start the
 * receive thread. */
static int tcp_client_start(struct ninep_transport *transport)
{
	struct tcp_client_data *data = transport->priv_data;
	int ret;

	if (!data) {
		return -EINVAL;
	}

	struct zsock_addrinfo hints = {
		.ai_family = AF_UNSPEC,
		.ai_socktype = SOCK_STREAM,
	};
	struct zsock_addrinfo *result = NULL;
	char port_str[8];

	snprintf(port_str, sizeof(port_str), "%u", data->port);

	ret = zsock_getaddrinfo(data->host, port_str, &hints, &result);
	if (ret != 0) {
		LOG_ERR("TCP getaddrinfo(%s:%s) failed: %d",
			data->host, port_str, ret);
		return -ENOENT;
	}

	struct zsock_addrinfo *rp;
	int last_errno = 0;
	int last_family = AF_UNSPEC;

	for (rp = result; rp != NULL; rp = rp->ai_next) {
		data->sock = zsock_socket(rp->ai_family, rp->ai_socktype,
					  rp->ai_protocol);
		if (data->sock < 0) {
			continue;
		}

		if (zsock_connect(data->sock, rp->ai_addr,
				  rp->ai_addrlen) == 0) {
			break;  /* Success */
		}

		/* Each attempt's cause, at WARN: whether the SYN was refused
		 * (ECONNREFUSED, 111), routing dropped it (EHOSTUNREACH 113,
		 * ENETUNREACH 101), or it never went out (smaller errno). */
		last_errno = errno;
		last_family = rp->ai_family;
		LOG_WRN("TCP connect %s:%u (af=%d) failed: errno=%d",
			data->host, data->port, rp->ai_family, last_errno);

		zsock_close(data->sock);
		data->sock = -1;
	}

	zsock_freeaddrinfo(result);

	if (data->sock < 0) {
		LOG_ERR("TCP connect to %s:%u failed (af=%d errno=%d)",
			data->host, data->port, last_family, last_errno);
		return -ECONNREFUSED;
	}

	LOG_INF("TCP connected to %s:%u (fd=%d)", data->host, data->port,
		data->sock);

	/* The owner's own exchange first, while the socket still blocks
	 * and nothing else reads it. */
	if (data->on_connect) {
		ret = data->on_connect(data->sock, data->ctx);
		if (ret < 0) {
			LOG_WRN("TCP %s:%u: on_connect refused the link: %d",
				data->host, data->port, ret);
			zsock_close(data->sock);
			data->sock = -1;
			return ret;
		}
	}

	/* Non-blocking at the socket level.  Per-call ZSOCK_MSG_DONTWAIT is not
	 * honored on every backend (native_sim's host sockets on some
	 * toolchains): without this, a send can block until the server's idle
	 * timeout, holding the 9P client thread for ~30 s before any error.
	 * The send and receive loops are built around EAGAIN. */
	if (zsock_fcntl(data->sock, F_SETFL, O_NONBLOCK) < 0) {
		LOG_WRN("fcntl(O_NONBLOCK) failed: errno=%d (continuing)",
			errno);
	}

	/* The stack only while connected, so an idle transport holds none. */
	data->recv_stack = data->stack_alloc(TCP_CLIENT_RECV_STACK_SIZE);
	if (!data->recv_stack) {
		LOG_ERR("TCP client: recv-stack alloc (%d B) failed",
			TCP_CLIENT_RECV_STACK_SIZE);
		zsock_close(data->sock);
		data->sock = -1;
		return -ENOMEM;
	}

	data->active = true;
	data->recv_tid = k_thread_create(&data->recv_thread,
					 (k_thread_stack_t *)data->recv_stack,
					 TCP_CLIENT_RECV_STACK_SIZE,
					 tcp_client_recv_thread,
					 transport, NULL, NULL,
					 TCP_CLIENT_RECV_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(data->recv_tid, "9p_tcp_rx");

	return 0;
}

/* Returns -EAGAIN when the receive thread would not end: it still uses
 * the state, which must then be kept. */
static int tcp_client_stop(struct ninep_transport *transport)
{
	struct tcp_client_data *data = transport->priv_data;

	if (!data) {
		return -EINVAL;
	}

	data->active = false;

	/* The receive thread first, then the socket.  The thread checks
	 * `active` at least every 100 ms (its poll's timeout), so it is gone
	 * within that.  Closing the socket under it instead -- to wake it --
	 * closes a socket another thread is polling, which native_sim's host
	 * sockets (NSOS) answer by freeing it with the poll still on the
	 * driver's list: the next connection's socket reuses the memory and
	 * the simulator crashes.  The stack goes only once the thread has. */
	if (data->recv_tid) {
		if (k_thread_join(data->recv_tid, K_SECONDS(5)) == 0) {
			data->recv_tid = NULL;
			if (data->recv_stack) {
				data->stack_free(data->recv_stack);
				data->recv_stack = NULL;
			}
		} else {
			LOG_ERR("TCP recv thread join timed out; leaking stack");
			return -EAGAIN;
		}
	}
	if (data->sock >= 0) {
		zsock_close(data->sock);
		data->sock = -1;
	}

	LOG_INF("TCP client transport stopped");
	return 0;
}

/* TCP has no message size of its own: the receive buffer is the limit. */
static int tcp_client_get_mtu(struct ninep_transport *transport)
{
	struct tcp_client_data *data = transport->priv_data;

	if (!data) {
		return -EINVAL;
	}
	return (int)data->rx_buf_size;
}

static const struct ninep_transport_ops tcp_client_ops = {
	.send = tcp_client_send,
	.start = tcp_client_start,
	.stop = tcp_client_stop,
	.get_mtu = tcp_client_get_mtu,
};

int ninep_transport_tcp_client_init(struct ninep_transport *transport,
				    const struct ninep_tcp_client_config *config,
				    ninep_transport_recv_cb_t recv_cb,
				    void *user_data)
{
	if (!transport || !config || !config->host || !config->rx_buf) {
		return -EINVAL;
	}
	if (strlen(config->host) >= TCP_CLIENT_HOST_MAX) {
		return -ENAMETOOLONG;
	}

	/* One state per transport, kept across re-inits: it holds the
	 * receive thread, and re-creating a thread that is still live
	 * corrupts the kernel's timeout list. */
	struct tcp_client_data *data = NULL;

	if (transport->ops == &tcp_client_ops) {
		data = transport->priv_data;
	}
	if (data) {
		if (data->active) {
			return -EBUSY;     /* its receive thread is still running */
		}
	} else {
		data = k_malloc(sizeof(*data));
		if (!data) {
			return -ENOMEM;
		}
	}
	memset(data, 0, sizeof(*data));
	data->sock = -1;
	data->port = config->port ? config->port : TCP_CLIENT_DEFAULT_PORT;
	data->rx_buf = config->rx_buf;
	data->rx_buf_size = config->rx_buf_size;
	data->stack_alloc = config->stack_alloc ? config->stack_alloc
						: default_stack_alloc;
	data->stack_free = config->stack_free ? config->stack_free
					      : default_stack_free;
	data->on_connect = config->on_connect;
	data->on_disconnect = config->on_disconnect;
	data->ctx = config->ctx;
	data->transport = transport;
	strcpy(data->host, config->host);

	transport->ops = &tcp_client_ops;
	transport->recv_cb = recv_cb;
	transport->user_data = user_data;
	transport->priv_data = data;

	LOG_INF("TCP client transport initialized (host=%s port=%u buf=%zu)",
		data->host, data->port, data->rx_buf_size);

	return 0;
}

void ninep_transport_tcp_client_cleanup(struct ninep_transport *transport)
{
	if (!transport || transport->ops != &tcp_client_ops ||
	    !transport->priv_data) {
		return;
	}

	/* A receive thread that would not end still holds the state:
	 * keep it rather than free memory a thread is using. */
	if (tcp_client_stop(transport) == -EAGAIN) {
		return;
	}
	k_free(transport->priv_data);
	transport->priv_data = NULL;
	transport->ops = NULL;
}

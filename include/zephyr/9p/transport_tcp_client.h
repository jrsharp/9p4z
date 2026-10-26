/*
 * Copyright (c) 2024-2026 9p4z Contributors
 * SPDX-License-Identifier: MIT
 */

#ifndef ZEPHYR_INCLUDE_9P_TRANSPORT_TCP_CLIENT_H_
#define ZEPHYR_INCLUDE_9P_TRANSPORT_TCP_CLIENT_H_

#include <zephyr/9p/transport.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 9P TCP client transport: dial out to a 9P server
 * @defgroup ninep_transport_tcp_client 9P TCP Client Transport
 * @ingroup ninep
 * @{
 *
 * The TCP counterpart of the L2CAP client transport: ninep_transport_start()
 * resolves the host, tries each address it resolves to until one connects,
 * and starts a receive thread that frames 9P messages for recv_cb. The
 * transport does not care what rides on it -- a ninep_client usually, but
 * a ninep_server works too. It connects once; redialing is the caller's.
 *
 * Works over Zephyr's TCP stack, native_sim's host sockets, and
 * Emscripten's TCP-over-WebSocket (each message goes out as one send()).
 */

/** Configuration for the TCP client transport */
struct ninep_tcp_client_config {
	/** Server host name or address (copied, at most 63 characters) */
	const char *host;
	/** Server port (default 564) */
	uint16_t port;
	/** Receive buffer, the caller's, at least the negotiated msize */
	uint8_t *rx_buf;
	/** Receive buffer size */
	size_t rx_buf_size;
	/**
	 * Optional: where the receive thread's stack comes from, taken on
	 * connect and given back on stop, so an idle transport holds none.
	 * Returns a Z_KERNEL_STACK_OBJ_ALIGN-aligned block of
	 * K_KERNEL_STACK_LEN(size) bytes. NULL uses the system heap.
	 */
	void *(*stack_alloc)(size_t size);
	/** Optional: frees what stack_alloc returned (NULL: k_free) */
	void (*stack_free)(void *stack);
	/**
	 * Optional: run on each new connection before 9P framing starts,
	 * with the socket still blocking and no receive thread yet -- an
	 * exchange of the caller's own on it, e.g. logging in to the peer
	 * before serving it 9P. Return 0 to go on; a negative value closes
	 * the socket and is what ninep_transport_start() returns.
	 */
	int (*on_connect)(int sock, void *ctx);
	/**
	 * Optional: the peer went away (end of stream or a receive error),
	 * from the receive thread, which then exits. Not called when the
	 * caller stops the transport. To redial, stop and start it again
	 * from another thread (stop joins the receive thread).
	 */
	void (*on_disconnect)(void *ctx);
	/** Passed to on_connect and on_disconnect */
	void *ctx;
};

/**
 * @brief Initialize a TCP client transport
 *
 * Does not connect: ninep_transport_start() does (ninep_client_init()
 * starts its transport). A transport initialized before keeps its state,
 * so re-initializing one between connections allocates nothing.
 *
 * @param transport Transport instance
 * @param config Configuration
 * @param recv_cb Callback for received messages (ninep_client_init sets its own)
 * @param user_data User data for the callback
 * @return 0 on success, -EBUSY while its receive thread still runs,
 *         negative error code otherwise
 */
int ninep_transport_tcp_client_init(struct ninep_transport *transport,
				    const struct ninep_tcp_client_config *config,
				    ninep_transport_recv_cb_t recv_cb,
				    void *user_data);

/**
 * @brief Stop the transport and free its state
 *
 * @param transport Transport instance
 */
void ninep_transport_tcp_client_cleanup(struct ninep_transport *transport);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_9P_TRANSPORT_TCP_CLIENT_H_ */

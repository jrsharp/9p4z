/*
 * Copyright (c) 2026 9p4z Contributors
 * SPDX-License-Identifier: MIT
 */

#ifndef ZEPHYR_INCLUDE_9P_DIAL_H_
#define ZEPHYR_INCLUDE_9P_DIAL_H_

#include <zephyr/9p/client.h>
#include <zephyr/9p/transport.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Plan 9 dial strings: "net!addr!service"
 * @defgroup ninep_dial 9P Dial
 * @ingroup ninep
 * @{
 *
 * ninep_dial_parse() splits any dial string; what each net means is the
 * caller's, except for the nets ninep_dial() knows:
 *
 *   tcp!host!port    port a number or "9fs" (564); omitted, 564
 *
 * ninep_dial() brings the whole connection up for those: the transport, a
 * 9P client on it, Tversion, the caller's auth (optional), Tattach. Nets it
 * does not know -- an app's own, such as a mesh radio or a gateway UART --
 * are for the caller to set up from the parsed fields.
 */

#define NINEP_DIAL_NET_MAX     16
#define NINEP_DIAL_ADDR_MAX    64
#define NINEP_DIAL_SERVICE_MAX 32

/** A dial string, split */
struct ninep_dialstr {
	char net[NINEP_DIAL_NET_MAX];         /**< "tcp", "l2cap", ... */
	char addr[NINEP_DIAL_ADDR_MAX];       /**< host, device address, "?" */
	char service[NINEP_DIAL_SERVICE_MAX]; /**< port, PSM, name; "" if none */
};

/**
 * @brief Split "net!addr[!service]"
 *
 * Fields are copied verbatim (no lookups). A net and an address are
 * required; the service is optional.
 *
 * @return 0, or -EINVAL for a malformed string or a field too long
 */
int ninep_dial_parse(const char *dialstr, struct ninep_dialstr *out);

/**
 * @brief A tcp service as a port: a number, "9fs" (564), or "" (564)
 *
 * @return 0, or -EINVAL
 */
int ninep_dial_tcp_port(const struct ninep_dialstr *d, uint16_t *port);

/**
 * @brief Authenticate before the attach (optional)
 *
 * Called after Tversion. Run Tauth and its exchange on @p client and set
 * *afid to the authenticated fid and *uname to the identity it proved; or
 * leave them (NINEP_NOFID, the configured uname) to attach without. A
 * negative return fails the dial.
 */
typedef int (*ninep_dial_auth_fn)(struct ninep_client *client, uint32_t *afid,
				  const char **uname, void *ctx);

/** How ninep_dial() sets the connection up */
struct ninep_dial_config {
	/** Tattach: user name (NULL: "guest") and tree (NULL: "") */
	const char *uname;
	const char *aname;
	/** Client: msize to offer, per-request timeout, and pools (NULL:
	 * the client's embedded ones; see struct ninep_client_config) */
	uint32_t max_message_size;
	uint32_t timeout_ms;
	const struct ninep_client_pools *pools;
	/** Request retries on a timeout. 0 (a zeroed config): none -- TCP
	 * already recovers lost segments, so a 9P timeout means a slow
	 * server, and a resent read or write on a stream is a duplicate.
	 * < 0 keeps the client's own default. */
	int retries;
	/** Transport receive buffer, at least max_message_size */
	uint8_t *rx_buf;
	size_t rx_buf_size;
	/** tcp: the receive thread's stack (see ninep_tcp_client_config) */
	void *(*stack_alloc)(size_t size);
	void (*stack_free)(void *stack);
	/** Optional auth before the attach */
	ninep_dial_auth_fn auth;
	void *auth_ctx;
};

/** A dialed connection: the transport, the client on it, the root fid */
struct ninep_dial_conn {
	struct ninep_transport transport;
	struct ninep_client client;
	/* the client keeps a pointer to its config: it lives here */
	struct ninep_client_config client_config;
	uint32_t root_fid;
};

/**
 * @brief Dial a 9P server and attach
 *
 * Blocks through the connect, Tversion, the auth and Tattach. On success
 * @p conn->client is ready and @p conn->root_fid is the attached root.
 *
 * @return 0; -EPROTONOSUPPORT for a net ninep_dial() does not know (parse
 *         it and set it up yourself); -EINVAL for a malformed string or
 *         config; otherwise the failing step's error, with nothing left
 *         running
 */
int ninep_dial(struct ninep_dial_conn *conn, const char *dialstr,
	       const struct ninep_dial_config *config);

/**
 * @brief Tversion, the auth hook, Tattach -- on a client already started
 *
 * The steps ninep_dial() takes once its client is up, for a client on a
 * transport the caller set up itself (any net). Uses @p config's uname,
 * aname, retries and auth; the rest is ignored.
 *
 * @return 0 with *root_fid attached, or the failing step's error
 */
int ninep_dial_attach(struct ninep_client *client,
		      const struct ninep_dial_config *config, uint32_t *root_fid);

/**
 * @brief Hang up: stop the transport and free its state
 */
void ninep_hangup(struct ninep_dial_conn *conn);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_9P_DIAL_H_ */

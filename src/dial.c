/*
 * Copyright (c) 2026 9p4z Contributors
 * SPDX-License-Identifier: MIT
 *
 * Plan 9 dial strings (see the header): split them, and dial the nets the
 * library has a client transport for.
 */

#include <zephyr/9p/dial.h>
#include <zephyr/9p/protocol.h>
#include <zephyr/logging/log.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#if defined(CONFIG_NINEP_TRANSPORT_TCP_CLIENT)
#include <zephyr/9p/transport_tcp_client.h>
#endif

LOG_MODULE_REGISTER(ninep_dial, CONFIG_NINEP_LOG_LEVEL);

#define NINEP_PORT        564
#define DIAL_TIMEOUT_MS   10000

/* Copy [s, e) into dst (n bytes). -EINVAL if it does not fit. */
static int field(char *dst, size_t n, const char *s, const char *e)
{
	size_t len = (size_t)(e - s);

	if (len >= n) {
		return -EINVAL;
	}
	memcpy(dst, s, len);
	dst[len] = '\0';
	return 0;
}

int ninep_dial_parse(const char *dialstr, struct ninep_dialstr *out)
{
	if (!dialstr || !out) {
		return -EINVAL;
	}
	memset(out, 0, sizeof(*out));

	const char *bang1 = strchr(dialstr, '!');

	if (!bang1 || bang1 == dialstr) {
		return -EINVAL;          /* no net */
	}

	const char *addr = bang1 + 1;
	const char *bang2 = strchr(addr, '!');
	const char *addr_end = bang2 ? bang2 : addr + strlen(addr);

	if (addr_end == addr) {
		return -EINVAL;          /* no address */
	}
	if (field(out->net, sizeof(out->net), dialstr, bang1) < 0 ||
	    field(out->addr, sizeof(out->addr), addr, addr_end) < 0) {
		return -EINVAL;
	}
	if (bang2 && field(out->service, sizeof(out->service), bang2 + 1,
			   bang2 + 1 + strlen(bang2 + 1)) < 0) {
		return -EINVAL;
	}
	return 0;
}

int ninep_dial_tcp_port(const struct ninep_dialstr *d, uint16_t *port)
{
	if (!d || !port) {
		return -EINVAL;
	}
	if (d->service[0] == '\0' || strcmp(d->service, "9fs") == 0) {
		*port = NINEP_PORT;
		return 0;
	}

	char *end;
	long n = strtol(d->service, &end, 0);

	if (*end != '\0' || n <= 0 || n > 0xFFFF) {
		return -EINVAL;
	}
	*port = (uint16_t)n;
	return 0;
}

void ninep_hangup(struct ninep_dial_conn *conn)
{
	if (!conn) {
		return;
	}
	ninep_transport_stop(&conn->transport);
#if defined(CONFIG_NINEP_TRANSPORT_TCP_CLIENT)
	ninep_transport_tcp_client_cleanup(&conn->transport);
#endif
}

#if defined(CONFIG_NINEP_TRANSPORT_TCP_CLIENT)
/* Tversion, the caller's auth, Tattach -- on a client already started. */
static int dial_attach(struct ninep_dial_conn *conn,
		       const struct ninep_dial_config *cfg)
{
	uint32_t afid = NINEP_NOFID;
	const char *uname = cfg->uname ? cfg->uname : "guest";
	int ret;

	if (cfg->retries >= 0) {
		ninep_client_set_retries(&conn->client, (uint8_t)cfg->retries);
	}
	ret = ninep_client_version(&conn->client);
	if (ret < 0) {
		LOG_ERR("dial: Tversion failed: %d", ret);
		return ret;
	}
	if (cfg->auth) {
		ret = cfg->auth(&conn->client, &afid, &uname, cfg->auth_ctx);
		if (ret < 0) {
			LOG_ERR("dial: auth failed: %d", ret);
			return ret;
		}
	}
	ret = ninep_client_attach(&conn->client, &conn->root_fid, afid, uname,
				  cfg->aname ? cfg->aname : "");
	/* the root fid carries the identity now; the afid is done with */
	if (afid != NINEP_NOFID) {
		ninep_client_clunk(&conn->client, afid);
	}
	if (ret < 0) {
		LOG_ERR("dial: Tattach as '%s' failed: %d", uname, ret);
	}
	return ret;
}
#endif /* CONFIG_NINEP_TRANSPORT_TCP_CLIENT */

int ninep_dial(struct ninep_dial_conn *conn, const char *dialstr,
	       const struct ninep_dial_config *cfg)
{
	struct ninep_dialstr d;
	int ret;

	if (!conn || !cfg || !cfg->rx_buf || !cfg->rx_buf_size) {
		return -EINVAL;
	}
	ret = ninep_dial_parse(dialstr, &d);
	if (ret < 0) {
		LOG_ERR("dial: malformed dial string '%s'", dialstr ? dialstr : "");
		return ret;
	}

	if (strcmp(d.net, "tcp") != 0) {
		return -EPROTONOSUPPORT;
	}
#if !defined(CONFIG_NINEP_TRANSPORT_TCP_CLIENT)
	return -EPROTONOSUPPORT;
#else
	struct ninep_tcp_client_config tcp = {
		.host = d.addr,
		.rx_buf = cfg->rx_buf,
		.rx_buf_size = cfg->rx_buf_size,
		.stack_alloc = cfg->stack_alloc,
		.stack_free = cfg->stack_free,
	};

	ret = ninep_dial_tcp_port(&d, &tcp.port);
	if (ret < 0) {
		LOG_ERR("dial: bad tcp port '%s'", d.service);
		return ret;
	}
	ret = ninep_transport_tcp_client_init(&conn->transport, &tcp, NULL, NULL);
	if (ret < 0) {
		return ret;
	}

	struct ninep_client_config *ccfg = &conn->client_config;

	memset(ccfg, 0, sizeof(*ccfg));
	ccfg->max_message_size = cfg->max_message_size ? cfg->max_message_size
						       : CONFIG_NINEP_MAX_MESSAGE_SIZE;
	ccfg->version = "9P2000";
	ccfg->timeout_ms = cfg->timeout_ms ? cfg->timeout_ms : DIAL_TIMEOUT_MS;
	ccfg->pools = cfg->pools;

	/* starts the transport: the connect */
	ret = ninep_client_init(&conn->client, ccfg, &conn->transport);
	if (ret == 0) {
		ret = dial_attach(conn, cfg);
	}
	if (ret < 0) {
		ninep_hangup(conn);
		return ret;
	}
	LOG_INF("dialed %s, root fid %u", dialstr, conn->root_fid);
	return 0;
#endif
}

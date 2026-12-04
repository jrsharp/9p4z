/*
 * 9P Client Implementation
 *
 * Memory-efficient design using single shared response buffer and condvar.
 * Supports 64+ concurrent tags with minimal memory overhead.
 *
 * Copyright (c) 2025 9p4z Contributors
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/9p/client.h>
#include <zephyr/9p/message.h>
#include <zephyr/logging/log.h>
#include <string.h>
#include <errno.h>

LOG_MODULE_REGISTER(ninep_client, CONFIG_NINEP_LOG_LEVEL);

/*
 * How long the receive callback will wait for client->lock before giving
 * up.  Generous relative to any legitimate hold (all of which are now
 * short and non-blocking), tight relative to a link stall.
 */
#define NINEP_RECV_LOCK_TIMEOUT_MS 250


/*
 * Tag management - lightweight, no per-tag buffers
 */

static struct ninep_tag_entry *find_tag_locked(struct ninep_client *client, uint16_t tag);

/*
 * A tag out this long has lost its request: a thread killed while it
 * waited (nothing else frees it), or one that will never be answered.
 * Every live request gives its tag back well before: its waits are
 * timeout_ms each, and the Tflush's 2 s.
 */
#define NINEP_TAG_LOST_MS(c) \
	((int64_t)(c)->config->timeout_ms * ((c)->max_retries + 2) + 60000)

/* Allocate a tag (caller must hold client->lock).  The number wraps; it
 * skips NOTAG and any still in use, which a long-waiting request may be.
 * With none free, one lost (NINEP_TAG_LOST_MS) is taken back. */
static struct ninep_tag_entry *alloc_tag_locked(struct ninep_client *client, uint16_t *tag)
{
	for (size_t i = 0; i < client->max_tags; i++) {
		if (client->tags[i].in_use &&
		    k_uptime_get() - client->tags[i].since > NINEP_TAG_LOST_MS(client)) {
			bool lastfree = true;

			for (size_t j = 0; j < client->max_tags; j++) {
				if (!client->tags[j].in_use) {
					lastfree = false;
					break;
				}
			}
			if (lastfree) {
				LOG_WRN("tag %u: out for %lld s; taking it back",
					client->tags[i].tag,
					(k_uptime_get() - client->tags[i].since) / 1000);
				client->tags[i].in_use = false;
			}
		}
		if (!client->tags[i].in_use) {
			client->tags[i].since = k_uptime_get();
			uint16_t t;

			do {
				t = client->next_tag++;
			} while (t == NINEP_NOTAG || find_tag_locked(client, t) != NULL);
			client->tags[i].in_use = true;
			client->tags[i].complete = false;
			client->tags[i].error = 0;
			client->tags[i].user_ctx = NULL;
			*tag = t;
			client->tags[i].tag = t;
			return &client->tags[i];
		}
	}
	return NULL;
}

/* Find tag entry by tag number (caller must hold lock) */
static struct ninep_tag_entry *find_tag_locked(struct ninep_client *client, uint16_t tag)
{
	for (size_t i = 0; i < client->max_tags; i++) {
		if (client->tags[i].in_use && client->tags[i].tag == tag) {
			return &client->tags[i];
		}
	}
	return NULL;
}

/* Free a tag (caller must hold lock) */
static void free_tag_locked(struct ninep_client *client, uint16_t tag)
{
	struct ninep_tag_entry *entry = find_tag_locked(client, tag);
	if (entry) {
		entry->in_use = false;
	}
}

/*
 * FID management
 */

int ninep_client_alloc_fid(struct ninep_client *client, uint32_t *fid)
{
	k_mutex_lock(&client->lock, K_FOREVER);

	for (size_t i = 0; i < client->max_fids; i++) {
		if (!client->fids[i].in_use) {
			client->fids[i].in_use = true;
			client->fids[i].fid = client->next_fid++;
			*fid = client->fids[i].fid;
			k_mutex_unlock(&client->lock);
			return 0;
		}
	}

	k_mutex_unlock(&client->lock);
	return -ENOMEM;
}

void ninep_client_free_fid(struct ninep_client *client, uint32_t fid)
{
	k_mutex_lock(&client->lock, K_FOREVER);

	for (size_t i = 0; i < client->max_fids; i++) {
		if (client->fids[i].in_use && client->fids[i].fid == fid) {
			client->fids[i].in_use = false;
			break;
		}
	}

	k_mutex_unlock(&client->lock);
}

void ninep_client_dump_fids(struct ninep_client *client)
{
	k_mutex_lock(&client->lock, K_FOREVER);
	int used = 0;
	for (size_t i = 0; i < client->max_fids; i++) {
		if (client->fids[i].in_use) {
			used++;
			LOG_INF("  fid[%zu]: fid=%u in_use", i, client->fids[i].fid);
		}
	}
	LOG_INF("9P fids: %d/%zu used, next_fid=%u", used, client->max_fids,
	        client->next_fid);
	int tags_used = 0;
	for (size_t i = 0; i < client->max_tags; i++) {
		if (client->tags[i].in_use) tags_used++;
	}
	LOG_INF("9P tags: %d/%zu used, next_tag=%u", tags_used, client->max_tags,
	        client->next_tag);
	k_mutex_unlock(&client->lock);
}

void ninep_client_get_stats(struct ninep_client *client,
			    struct ninep_client_stats *out)
{
	if (!out) return;
	memset(out, 0, sizeof(*out));
	if (!client) return;
	out->requests = client->rt_requests;
	out->total_us = client->rt_total_us;
	out->last_us  = client->rt_last_us;
	out->max_us   = client->rt_max_us;
	out->timeouts = client->rt_timeouts;

	k_mutex_lock(&client->lock, K_FOREVER);
	for (size_t i = 0; i < client->max_fids; i++) {
		if (client->fids[i].in_use) out->fids_used++;
	}
	out->fids_max = (uint32_t)client->max_fids;
	for (size_t i = 0; i < client->max_tags; i++) {
		if (client->tags[i].in_use) out->tags_used++;
	}
	out->tags_max = (uint32_t)client->max_tags;
	k_mutex_unlock(&client->lock);
}

size_t ninep_client_last_ename(struct ninep_client *client, char *buf, size_t size)
{
	if (!buf || size == 0) return 0;
	buf[0] = '\0';
	if (!client) return 0;

	k_mutex_lock(&client->lock, K_FOREVER);
	size_t n = strlen(client->last_ename);
	if (n >= size) n = size - 1;
	memcpy(buf, client->last_ename, n);
	buf[n] = '\0';
	k_mutex_unlock(&client->lock);
	return n;
}

static struct ninep_client_fid *find_fid_locked(struct ninep_client *client, uint32_t fid)
{
	for (size_t i = 0; i < client->max_fids; i++) {
		if (client->fids[i].in_use && client->fids[i].fid == fid) {
			return &client->fids[i];
		}
	}
	return NULL;
}

/*
 * Response handling - single shared buffer, broadcast to all waiters
 */

static void client_recv_callback(struct ninep_transport *transport,
                                 const uint8_t *buf, size_t len, void *user_data)
{
	struct ninep_client *client = user_data;
	struct ninep_msg_header hdr;

	if (len < 7 || ninep_parse_header(buf, len, &hdr) < 0) {
		LOG_ERR("Invalid response message");
		return;
	}

	LOG_DBG("Received response: type=%u, tag=%u, size=%u", hdr.type, hdr.tag, hdr.size);

	/*
	 * Bounded wait, NOT K_FOREVER.
	 *
	 * This callback runs in the transport's receive context — for
	 * L2CAP that is the thread which grants flow-control credits, and
	 * Zephyr only grants them once we return (l2cap_chan_le_recv_sdu()
	 * calls l2cap_chan_send_credits(1) after the callback).  Blocking
	 * here indefinitely therefore does not merely delay one response:
	 * it stops the peer being credited, so it stops sending, and on a
	 * shared radio it starves everything else on the link too.
	 *
	 * Every holder of this lock is now short and non-blocking (the
	 * transport send and the response wait both release it), so this
	 * should never actually time out.  The bound is here because the
	 * cost of being wrong about that is a wedged radio rather than a
	 * slow one — and a dropped response is recoverable, since the
	 * sender times out and retries.
	 */
	if (k_mutex_lock(&client->lock, K_MSEC(NINEP_RECV_LOCK_TIMEOUT_MS)) != 0) {
		LOG_ERR("recv: lock busy for %d ms, dropping response for tag %u"
			" (sender will retry)",
			NINEP_RECV_LOCK_TIMEOUT_MS, hdr.tag);
		return;
	}

	struct ninep_tag_entry *entry = find_tag_locked(client, hdr.tag);
	if (!entry) {
		LOG_WRN("No pending request for tag %u", hdr.tag);
		k_mutex_unlock(&client->lock);
		return;
	}

	/* Copy response into this tag's own RX buffer (per-tag when the caller
	 * provided per-tag regions; otherwise the shared fallback). */
	if (len <= client->buf_size) {
		memcpy(entry->rx, buf, len);
		entry->rx_len = len;
	} else {
		LOG_ERR("Response too large: %zu > %zu", len, client->buf_size);
		entry->error = -ENOMEM;
		entry->complete = true;
		k_condvar_broadcast(&client->resp_cv);
		k_mutex_unlock(&client->lock);
		return;
	}

	/* Handle error response */
	if (hdr.type == NINEP_RERROR) {
		size_t offset = 7;
		const char *ename;
		uint16_t ename_len;

		/* Default if we can't parse / unknown ename */
		entry->error = -EIO;
		client->last_ename[0] = '\0';

		if (ninep_parse_string(buf, len, &offset, &ename, &ename_len) == 0) {
			LOG_ERR("9P error: %.*s", ename_len, ename);

			/* Surface the raw ename to callers via the client-level
			 * last_ename slot. Callers should read it immediately
			 * after a failed op; subsequent ops will overwrite. */
			size_t cap = sizeof(client->last_ename) - 1;
			size_t n = ename_len < cap ? ename_len : cap;
			memcpy(client->last_ename, ename, n);
			client->last_ename[n] = '\0';

			/* Map well-known enames to specific errnos so callers
			 * (gopher/netdial/etc.) can branch without parsing
			 * strings. Match Plan 9 convention where possible. */
			if (ename_len >= 17 &&
			    memcmp(ename, "permission denied", 17) == 0) {
				entry->error = -EACCES;
			} else if (ename_len >= 14 &&
			           memcmp(ename, "not authorized", 14) == 0) {
				entry->error = -EPERM;
			} else if (ename_len >= 9 &&
			           memcmp(ename, "not found", 9) == 0) {
				entry->error = -ENOENT;
			} else if (ename_len >= 14 &&
			           memcmp(ename, "file not found", 14) == 0) {
				entry->error = -ENOENT;
			}
		}
	} else {
		entry->error = 0;
		client->last_ename[0] = '\0';
	}

	entry->complete = true;

	/* Wake ALL waiters - they check if their tag completed */
	k_condvar_broadcast(&client->resp_cv);

	k_mutex_unlock(&client->lock);
}

/*
 * Wait for a specific tag's response with timeout
 * Caller must hold lock on entry, lock is held on return
 */
static int wait_for_tag(struct ninep_client *client, struct ninep_tag_entry *entry,
                        uint32_t timeout_ms)
{
	int64_t deadline = k_uptime_get() + timeout_ms;

	while (!entry->complete) {
		int64_t remaining = deadline - k_uptime_get();
		if (remaining <= 0) {
			return -ETIMEDOUT;
		}

		int ret = k_condvar_wait(&client->resp_cv, &client->lock,
		                         K_MSEC(remaining));
		if (ret == -EAGAIN) {
			/* Timeout */
			return -ETIMEDOUT;
		}
		/* Spurious wakeup or another tag completed - loop and check */
	}

	return entry->error;
}

/*
 * Cancel a timed-out request with Tflush so the server abandons it and won't
 * emit an orphaned late reply for the (soon-reused) tag — the cause of the
 * "No pending request for tag" warnings on a slow/lossy link.  Best-effort:
 * caller holds client->lock; reuses tx_buf (the original message is done with).
 */
static void flush_tag_locked(struct ninep_client *client, uint16_t oldtag)
{
	uint16_t ftag;
	struct ninep_tag_entry *fentry = alloc_tag_locked(client, &ftag);

	if (!fentry) {
		return;
	}

	int len = ninep_build_tflush(fentry->tx, client->buf_size, ftag,
				     oldtag);

	if (len > 0) {
		/* Same reasoning as send_and_wait(): the send can block on
		 * TX credits, and RX needs this lock to grant them. */
		k_mutex_unlock(&client->lock);
		int sret = ninep_transport_send(client->transport, fentry->tx,
						len);
		k_mutex_lock(&client->lock, K_FOREVER);

		if (sret >= 0) {	/* the bytes sent */
			/* Wait briefly for Rflush; best-effort regardless. */
			(void)wait_for_tag(client, fentry, 2000);
		}
	}

	free_tag_locked(client, ftag);
}

/*
 * Send a T-message (already in tx_buf) and wait for its response,
 * optionally retrying on timeout.
 *
 * Only idempotent operations (read, stat, version, write) should pass
 * retries > 0.  Stateful operations (walk, open, attach, auth, create,
 * clunk, remove) must NOT retry because the server may have already
 * processed the request and changed state — a retry would hit a
 * "fid already in use" / "already open" error.
 *
 * Caller must hold client->lock.  Lock is held on return.
 * tx_buf must contain the built message of msg_len bytes.
 */
static int send_and_wait(struct ninep_client *client,
                         struct ninep_tag_entry *entry,
                         size_t msg_len,
                         uint8_t retries)
{
	uint8_t retries_left = retries;
	int ret;

	for (;;) {
		/*
		 * Release client->lock across the send.
		 *
		 * This is not an optimisation, it is a deadlock fix.  The
		 * transport send can BLOCK: the L2CAP transport sleeps
		 * waiting for TX credits, and again waiting for a net_buf.
		 * Those credits arrive from the peer over L2CAP RX -- and
		 * the RX path (client_recv_callback) needs this very mutex
		 * to deliver a response.  Holding it here meant:
		 *
		 *   sender  holds lock, waits for credits
		 *   BT RX   blocked on lock, cannot process the grant
		 *
		 * a circular wait, in BT RX context, while an ACL buffer is
		 * still checked out.  Buffers exhaust, the controller starts
		 * dropping frames ("No available ACL buffers!"), L2CAP
		 * reassembly desyncs, and on a bad day the controller dies.
		 * Its mild form is a BLE keyboard that goes silent while the
		 * link stays up and never recovers.
		 *
		 * Dropping the lock is safe here: entry->tx is this tag's own
		 * buffer, we still own the tag (only the caller frees it),
		 * and if the reply lands while we are unlocked the recv
		 * callback just marks entry->complete -- which wait_for_tag
		 * tests before sleeping.
		 */
		uint32_t t0 = k_cycle_get_32();

		k_mutex_unlock(&client->lock);
		ret = ninep_transport_send(client->transport,
					   entry->tx, msg_len);
		k_mutex_lock(&client->lock, K_FOREVER);

		if (ret < 0) {
			return ret;
		}

		ret = wait_for_tag(client, entry, client->config->timeout_ms);
		if (ret == -ETIMEDOUT) {
			client->rt_timeouts++;
		} else {
			uint32_t us = (uint32_t)k_cyc_to_us_floor64(k_cycle_get_32() - t0);

			client->rt_requests++;
			client->rt_total_us += us;
			client->rt_last_us = us;
			if (us > client->rt_max_us) {
				client->rt_max_us = us;
			}
		}
		if (ret != -ETIMEDOUT || retries_left == 0) {
			if (ret == -ETIMEDOUT) {
				/* Giving up on this tag — Tflush it so the server
				 * cancels the in-flight op and no orphaned reply
				 * lands later. */
				flush_tag_locked(client, entry->tag);
			}
			return ret;
		}

		retries_left--;

		/* Release lock during exponential backoff so a late response
		 * can still be delivered by the recv callback. */
		uint32_t backoff = 250u << (retries - retries_left - 1);

		if (backoff > 4000u) {
			backoff = 4000u;
		}
		k_mutex_unlock(&client->lock);
		k_msleep(backoff);
		k_mutex_lock(&client->lock, K_FOREVER);

		/* Late response arrived during sleep? */
		if (entry->complete) {
			return entry->error;
		}

		/* Reset tag for retry */
		entry->complete = false;
		entry->error = 0;
	}
}

/*
 * A fid the server may hold though the request that made it (or was to
 * end it) timed out: clunk it, so a slow link does not leak the server's
 * fids.  "unknown fid" is as good an answer as Rclunk.  Fid numbers are
 * never reused, so a late clunk cannot hit another fid.  Caller holds
 * client->lock and has already let go of the fid's slot here.
 */
static void clunk_lost_locked(struct ninep_client *client, uint32_t fid)
{
	uint16_t tag;
	struct ninep_tag_entry *entry = alloc_tag_locked(client, &tag);

	if (!entry) {
		LOG_WRN("fid %u: no tag to clunk it; the server keeps it", fid);
		return;
	}
	int len = ninep_build_tclunk(entry->tx, client->buf_size, tag, fid);

	if (len > 0 && send_and_wait(client, entry, len, 0) == -ETIMEDOUT) {
		LOG_WRN("fid %u: clunk timed out too; the server may keep it", fid);
	}
	free_tag_locked(client, tag);
}

/*
 * Client initialization
 */

int ninep_client_init(struct ninep_client *client,
                      const struct ninep_client_config *config,
                      struct ninep_transport *transport)
{
	if (!client || !config || !transport) {
		return -EINVAL;
	}

	memset(client, 0, sizeof(*client));
	client->config = config;
	client->transport = transport;
	client->msize = config->max_message_size;
	client->next_fid = 0;
	client->next_tag = 0;

	/* Set up pool pointers - use external pools if provided, else embedded.
	 * pool_tx/pool_rx are the bases of the per-tag TX/RX regions (each
	 * max_tags * buf_size); NULL means use the embedded per-tag arrays. */
	uint8_t *pool_tx = NULL, *pool_rx = NULL;
	if (config->pools != NULL) {
		/* Caller-provided pools (can be in PSRAM, etc.).  tx_buf/rx_buf must
		 * each be sized max_tags * buf_size -- one buffer per tag. */
		client->fids = config->pools->fids;
		client->max_fids = config->pools->max_fids;
		client->tags = config->pools->tags;
		client->max_tags = config->pools->max_tags;
		/* The tables are the client's from here: a caller's pool comes
		 * from a heap that does not zero, and an entry left marked in
		 * use reads as a tag or fid that is taken (attach: -ENOMEM). */
		memset(client->fids, 0, client->max_fids * sizeof(client->fids[0]));
		memset(client->tags, 0, client->max_tags * sizeof(client->tags[0]));
		client->buf_size = config->pools->buf_size;
		pool_tx = config->pools->tx_buf;
		pool_rx = config->pools->rx_buf;
		LOG_INF("Using caller-provided pools (%zu fids, %zu tags, %zu buf)",
		        client->max_fids, client->max_tags, client->buf_size);
	} else {
#ifdef CONFIG_NINEP_CLIENT_EMBEDDED_POOLS
		/* Embedded per-tag arrays. */
		client->fids = client->_embedded_fids;
		client->max_fids = CONFIG_NINEP_MAX_FIDS;
		client->tags = client->_embedded_tags;
		client->max_tags = CONFIG_NINEP_MAX_TAGS;
		client->buf_size = CONFIG_NINEP_MAX_MESSAGE_SIZE;
#else
		LOG_ERR("No pools given, and NINEP_CLIENT_EMBEDDED_POOLS is off");
		return -EINVAL;
#endif
	}

	/* Initialize synchronization primitives */
	k_mutex_init(&client->lock);
	k_condvar_init(&client->resp_cv);

	/* Initialize tag entries (all start free) and wire each tag's own TX/RX
	 * buffer so concurrent in-flight requests don't clobber each other
	 * (true 9P tag multiplexing). */
	for (size_t i = 0; i < client->max_tags; i++) {
		client->tags[i].in_use = false;
		if (pool_tx != NULL) {
			client->tags[i].tx = pool_tx + i * client->buf_size;
			client->tags[i].rx = pool_rx + i * client->buf_size;
		}
#ifdef CONFIG_NINEP_CLIENT_EMBEDDED_POOLS
		else {
			client->tags[i].tx = client->_embedded_tx_buf[i];
			client->tags[i].rx = client->_embedded_rx_buf[i];
		}
#endif
		client->tags[i].rx_len = 0;
	}

	/* Set transport callback */
	transport->recv_cb = client_recv_callback;
	transport->user_data = client;

	/* Start transport */
	int ret = ninep_transport_start(transport);
	if (ret < 0) {
		if (ret == -EAGAIN) {
			LOG_WRN("Transport not ready (will retry): %d", ret);
		} else {
			LOG_ERR("Failed to start transport: %d", ret);
		}
		return ret;
	}

	LOG_INF("9P client initialized (max %zu tags, %zu fids)",
	        client->max_tags, client->max_fids);
	return 0;
}

/*
 * 9P Protocol Operations
 */

int ninep_client_version(struct ninep_client *client)
{
	uint16_t tag;
	struct ninep_tag_entry *entry;

	k_mutex_lock(&client->lock, K_FOREVER);

	entry = alloc_tag_locked(client, &tag);
	if (!entry) {
		k_mutex_unlock(&client->lock);
		return -ENOMEM;
	}

	/* Build Tversion */
	int len = ninep_build_tversion(entry->tx, client->buf_size,
	                                NINEP_NOTAG, client->config->max_message_size,
	                                client->config->version,
	                                strlen(client->config->version));
	if (len < 0) {
		free_tag_locked(client, tag);
		k_mutex_unlock(&client->lock);
		return len;
	}

	/* Override tag to NOTAG for version, and free it by that: by the
	 * number it was given it would be found by nothing, and a later
	 * Rversion would go to it, not to its own request */
	entry->tag = NINEP_NOTAG;
	tag = NINEP_NOTAG;

	/* Send and wait — version is idempotent, safe to retry */
	int ret = send_and_wait(client, entry, len, client->max_retries);
	if (ret < 0) {
		LOG_ERR("Version request failed: %d", ret);
		free_tag_locked(client, tag);
		k_mutex_unlock(&client->lock);
		return ret;
	}

	/* Parse and validate Rversion. version(5): the server's msize must be
	 * <= what we offered; we also cap it to our per-tag buffer. And the
	 * server must actually speak our version — a "unknown" reply (or any
	 * non-9P2000 string) means we cannot proceed. */
	if (entry->rx_len < 13) {
		free_tag_locked(client, tag);
		k_mutex_unlock(&client->lock);
		return -EIO;
	}

	uint32_t smsize = entry->rx[7] | (entry->rx[8] << 8) |
	                  (entry->rx[9] << 16) | (entry->rx[10] << 24);
	uint16_t sver_len = entry->rx[11] | (entry->rx[12] << 8);
	const char *sver = (const char *)&entry->rx[13];

	if (entry->rx_len < (size_t)(13 + sver_len) ||
	    sver_len < 6 || memcmp(sver, "9P2000", 6) != 0) {
		LOG_ERR("Server did not accept 9P2000 (version=%.*s)",
		        (int)sver_len, sver);
		free_tag_locked(client, tag);
		k_mutex_unlock(&client->lock);
		return -ENOTSUP;
	}

	client->msize = smsize;
	if (client->msize > client->config->max_message_size) {
		client->msize = client->config->max_message_size;
	}
	if (client->msize > client->buf_size) {
		client->msize = client->buf_size;
	}
	LOG_INF("Negotiated msize: %u", client->msize);

	/* version(5): a Tversion ends every fid of the session before it.
	 * Their numbers are not handed out again (next_fid only grows), so a
	 * stale one used later is only an "unknown fid". */
	for (size_t i = 0; i < client->max_fids; i++) {
		client->fids[i].in_use = false;
	}

	free_tag_locked(client, tag);
	k_mutex_unlock(&client->lock);
	return 0;
}

int ninep_client_auth(struct ninep_client *client, uint32_t *afid,
                      struct ninep_qid *aqid, const char *uname, const char *aname)
{
	uint16_t tag;
	struct ninep_tag_entry *entry;
	uint32_t allocated_afid;

	k_mutex_lock(&client->lock, K_FOREVER);

	entry = alloc_tag_locked(client, &tag);
	if (!entry) {
		k_mutex_unlock(&client->lock);
		return -ENOMEM;
	}

	/* Allocate afid inline */
	for (size_t i = 0; i < client->max_fids; i++) {
		if (!client->fids[i].in_use) {
			client->fids[i].in_use = true;
			client->fids[i].fid = client->next_fid++;
			allocated_afid = client->fids[i].fid;
			*afid = allocated_afid;
			goto afid_allocated;
		}
	}
	free_tag_locked(client, tag);
	k_mutex_unlock(&client->lock);
	return -ENOMEM;

afid_allocated:;

	/* Build Tauth */
	int len = ninep_build_tauth(entry->tx, client->buf_size,
	                            tag, allocated_afid,
	                            uname, strlen(uname),
	                            aname, strlen(aname));
	if (len < 0) {
		struct ninep_client_fid *cfid = find_fid_locked(client, allocated_afid);
		if (cfid) cfid->in_use = false;
		free_tag_locked(client, tag);
		k_mutex_unlock(&client->lock);
		return len;
	}

	/* Send and wait — auth is stateful (allocates afid), no retry */
	int ret = send_and_wait(client, entry, len, 0);
	if (ret < 0) {
		LOG_ERR("Auth request failed: %d", ret);
		struct ninep_client_fid *cfid = find_fid_locked(client, allocated_afid);
		if (cfid) cfid->in_use = false;
		free_tag_locked(client, tag);
		if (ret == -ETIMEDOUT) {
			clunk_lost_locked(client, allocated_afid);
		}
		k_mutex_unlock(&client->lock);
		return ret;
	}

	/* Parse Rauth to get auth qid */
	struct ninep_client_fid *cfid = find_fid_locked(client, allocated_afid);
	if (cfid && entry->rx_len >= 20) {
		size_t offset = 7;
		ninep_parse_qid(entry->rx, entry->rx_len, &offset, &cfid->qid);
		if (aqid) {
			*aqid = cfid->qid;
		}
	}

	free_tag_locked(client, tag);
	k_mutex_unlock(&client->lock);
	return 0;
}

int ninep_client_attach(struct ninep_client *client, uint32_t *fid,
                        uint32_t afid, const char *uname, const char *aname)
{
	uint16_t tag;
	struct ninep_tag_entry *entry;
	uint32_t allocated_fid;

	k_mutex_lock(&client->lock, K_FOREVER);

	entry = alloc_tag_locked(client, &tag);
	if (!entry) {
		k_mutex_unlock(&client->lock);
		return -ENOMEM;
	}

	/* Allocate FID inline */
	for (size_t i = 0; i < client->max_fids; i++) {
		if (!client->fids[i].in_use) {
			client->fids[i].in_use = true;
			client->fids[i].fid = client->next_fid++;
			allocated_fid = client->fids[i].fid;
			*fid = allocated_fid;
			goto fid_allocated;
		}
	}
	free_tag_locked(client, tag);
	k_mutex_unlock(&client->lock);
	return -ENOMEM;

fid_allocated:;

	/* Build Tattach */
	int len = ninep_build_tattach(entry->tx, client->buf_size,
	                               tag, allocated_fid, afid,
	                               uname, strlen(uname),
	                               aname, strlen(aname));
	if (len < 0) {
		struct ninep_client_fid *cfid = find_fid_locked(client, allocated_fid);
		if (cfid) cfid->in_use = false;
		free_tag_locked(client, tag);
		k_mutex_unlock(&client->lock);
		return len;
	}

	/* Send and wait — attach is stateful (allocates fid), no retry */
	int ret = send_and_wait(client, entry, len, 0);
	if (ret < 0) {
		LOG_ERR("Attach request failed: %d", ret);
		struct ninep_client_fid *cfid = find_fid_locked(client, allocated_fid);
		if (cfid) cfid->in_use = false;
		free_tag_locked(client, tag);
		if (ret == -ETIMEDOUT) {
			clunk_lost_locked(client, allocated_fid);
		}
		k_mutex_unlock(&client->lock);
		return ret;
	}

	/* Parse Rattach to get root qid */
	struct ninep_client_fid *cfid = find_fid_locked(client, allocated_fid);
	if (cfid && entry->rx_len >= 20) {
		size_t offset = 7;
		ninep_parse_qid(entry->rx, entry->rx_len, &offset, &cfid->qid);
	}

	free_tag_locked(client, tag);
	k_mutex_unlock(&client->lock);
	return 0;
}

int ninep_client_walk(struct ninep_client *client, uint32_t fid,
                      uint32_t *newfid, const char *path)
{
	uint16_t tag;
	struct ninep_tag_entry *entry;
	uint32_t allocated_fid;

	k_mutex_lock(&client->lock, K_FOREVER);

	entry = alloc_tag_locked(client, &tag);
	if (!entry) {
		k_mutex_unlock(&client->lock);
		return -ENOMEM;
	}

	/* Allocate new FID */
	for (size_t i = 0; i < client->max_fids; i++) {
		if (!client->fids[i].in_use) {
			client->fids[i].in_use = true;
			client->fids[i].fid = client->next_fid++;
			allocated_fid = client->fids[i].fid;
			*newfid = allocated_fid;
			goto fid_allocated;
		}
	}
	free_tag_locked(client, tag);
	k_mutex_unlock(&client->lock);
	return -ENOMEM;

fid_allocated:;

	/* Parse path into elements */
	const char *wnames[NINEP_MAX_WELEM];
	uint16_t wname_lens[NINEP_MAX_WELEM];
	uint16_t nwname = 0;

	const char *p = path;
	while (*p && nwname < NINEP_MAX_WELEM) {
		while (*p == '/') p++;
		if (!*p) break;

		const char *start = p;
		while (*p && *p != '/') p++;

		wnames[nwname] = start;
		wname_lens[nwname] = p - start;
		nwname++;
	}

	/* Build Twalk */
	int len = ninep_build_twalk(entry->tx, client->buf_size,
	                             tag, fid, allocated_fid, nwname, wnames, wname_lens);
	if (len < 0) {
		struct ninep_client_fid *cfid = find_fid_locked(client, allocated_fid);
		if (cfid) cfid->in_use = false;
		free_tag_locked(client, tag);
		k_mutex_unlock(&client->lock);
		return len;
	}

	/* Send and wait — walk is stateful (allocates newfid), no retry */
	int ret = send_and_wait(client, entry, len, 0);
	if (ret == -ETIMEDOUT) {
		LOG_ERR("Walk TIMEOUT: tag=%u fid=%u->%u nwname=%u first='%.*s'",
		        entry->tag, fid, allocated_fid, nwname,
		        nwname > 0 ? (int)wname_lens[0] : 0,
		        nwname > 0 ? wnames[0] : "");
		/* Free fid locally, and clunk it in case the server
		 * made it before the answer was lost */
		struct ninep_client_fid *cfid = find_fid_locked(client, allocated_fid);
		if (cfid) cfid->in_use = false;
		free_tag_locked(client, tag);
		clunk_lost_locked(client, allocated_fid);
		k_mutex_unlock(&client->lock);
		return ret;
	} else if (ret < 0) {
		LOG_ERR("Walk request failed: %d", ret);
		struct ninep_client_fid *cfid = find_fid_locked(client, allocated_fid);
		if (cfid) cfid->in_use = false;
		free_tag_locked(client, tag);
		k_mutex_unlock(&client->lock);
		return ret;
	}

	/* Parse Rwalk. nwqid is how many elements the server actually walked.
	 * If it falls short of nwname the walk stopped at a missing element:
	 * per walk(5) the server did NOT establish newfid, so we must drop the
	 * client-side fid and report failure rather than believe we hold a fid
	 * for a path that doesn't fully exist. (A clone, nwname==0, yields
	 * nwqid==0 and is a success.) */
	struct ninep_client_fid *cfid = find_fid_locked(client, allocated_fid);
	if (entry->rx_len < 9) {
		if (cfid) cfid->in_use = false;
		free_tag_locked(client, tag);
		k_mutex_unlock(&client->lock);
		return -EIO;
	}

	uint16_t nwqid = entry->rx[7] | (entry->rx[8] << 8);
	if (nwqid < nwname) {
		if (cfid) cfid->in_use = false;
		free_tag_locked(client, tag);
		k_mutex_unlock(&client->lock);
		return -ENOENT;
	}

	if (cfid && nwqid > 0) {
		size_t offset = 9 + (nwqid - 1) * 13;
		ninep_parse_qid(entry->rx, entry->rx_len, &offset, &cfid->qid);
	}

	free_tag_locked(client, tag);
	k_mutex_unlock(&client->lock);
	return 0;
}

int ninep_client_open(struct ninep_client *client, uint32_t fid, uint8_t mode)
{
	uint16_t tag;
	struct ninep_tag_entry *entry;

	k_mutex_lock(&client->lock, K_FOREVER);

	entry = alloc_tag_locked(client, &tag);
	if (!entry) {
		k_mutex_unlock(&client->lock);
		return -ENOMEM;
	}

	/* Build Topen */
	int len = ninep_build_topen(entry->tx, client->buf_size,
	                             tag, fid, mode);
	if (len < 0) {
		free_tag_locked(client, tag);
		k_mutex_unlock(&client->lock);
		return len;
	}

	/* Send and wait — open is stateful (changes fid mode), no retry */
	int ret = send_and_wait(client, entry, len, 0);
	if (ret < 0) {
		LOG_ERR("Open request failed: %d", ret);
		free_tag_locked(client, tag);
		k_mutex_unlock(&client->lock);
		return ret;
	}

	/* Parse Ropen to get iounit */
	struct ninep_client_fid *cfid = find_fid_locked(client, fid);
	if (cfid && entry->rx_len >= 24) {
		cfid->iounit = entry->rx[20] | (entry->rx[21] << 8) |
		               (entry->rx[22] << 16) | (entry->rx[23] << 24);
	}

	free_tag_locked(client, tag);
	k_mutex_unlock(&client->lock);
	return 0;
}

int ninep_client_read(struct ninep_client *client, uint32_t fid,
                      uint64_t offset, uint8_t *buf, uint32_t count)
{
	uint16_t tag;
	struct ninep_tag_entry *entry;
	int result;

	k_mutex_lock(&client->lock, K_FOREVER);

	entry = alloc_tag_locked(client, &tag);
	if (!entry) {
		k_mutex_unlock(&client->lock);
		return -ENOMEM;
	}

	/* Cap the request so the Rread reply (11-byte header + data) fits the
	 * negotiated msize; a short read is legal and the caller loops. */
	uint32_t rmax = client->buf_size > 11 ? client->buf_size - 11 : 0;
	if (client->msize > 11 && (client->msize - 11) < rmax) {
		rmax = client->msize - 11;
	}
	if (count > rmax) {
		count = rmax;
	}

	/* Build Tread */
	int len = ninep_build_tread(entry->tx, client->buf_size,
	                             tag, fid, offset, count);
	if (len < 0) {
		free_tag_locked(client, tag);
		k_mutex_unlock(&client->lock);
		return len;
	}

	/* Send and wait — read is idempotent, safe to retry */
	int ret = send_and_wait(client, entry, len, client->max_retries);
	if (ret < 0) {
		LOG_ERR("Read request failed: %d", ret);
		free_tag_locked(client, tag);
		k_mutex_unlock(&client->lock);
		return ret;
	}

	/* Parse Rread and copy data to caller's buffer */
	if (entry->rx_len >= 11) {
		uint32_t data_count = entry->rx[7] | (entry->rx[8] << 8) |
		                      (entry->rx[9] << 16) | (entry->rx[10] << 24);

		if (data_count > count) {
			data_count = count;
		}

		memcpy(buf, &entry->rx[11], data_count);
		result = data_count;
	} else {
		result = -EIO;
	}

	free_tag_locked(client, tag);
	k_mutex_unlock(&client->lock);
	return result;
}

int ninep_client_write(struct ninep_client *client, uint32_t fid,
                       uint64_t offset, const uint8_t *buf, uint32_t count)
{
	uint16_t tag;
	struct ninep_tag_entry *entry;
	int result;

	k_mutex_lock(&client->lock, K_FOREVER);

	entry = alloc_tag_locked(client, &tag);
	if (!entry) {
		k_mutex_unlock(&client->lock);
		return -ENOMEM;
	}

	/* Cap the payload so the Twrite (23-byte header + data) fits the
	 * negotiated msize; a strict peer drops an over-msize message, so do a
	 * short write and let the caller loop. */
	uint32_t wmax = client->buf_size > 23 ? client->buf_size - 23 : 0;
	if (client->msize > 23 && (client->msize - 23) < wmax) {
		wmax = client->msize - 23;
	}
	if (count > wmax) {
		count = wmax;
	}

	/* Build Twrite */
	int len = ninep_build_twrite(entry->tx, client->buf_size,
	                              tag, fid, offset, count, buf);
	if (len < 0) {
		free_tag_locked(client, tag);
		k_mutex_unlock(&client->lock);
		return len;
	}

	/* Send and wait with NO retry: Twrite is not idempotent in general. A
	 * write to an append-only (DMAPPEND) file or a synthetic ctl/command
	 * file ignores the offset, so a retransmit after a lost Rwrite would
	 * duplicate the append or re-run the command. */
	int ret = send_and_wait(client, entry, len, 0);
	if (ret < 0) {
		LOG_ERR("Write request failed: %d", ret);
		free_tag_locked(client, tag);
		k_mutex_unlock(&client->lock);
		return ret;
	}

	/* Parse Rwrite */
	if (entry->rx_len >= 11) {
		result = entry->rx[7] | (entry->rx[8] << 8) |
		         (entry->rx[9] << 16) | (entry->rx[10] << 24);
	} else {
		result = -EIO;
	}

	free_tag_locked(client, tag);
	k_mutex_unlock(&client->lock);
	return result;
}

int ninep_client_stat(struct ninep_client *client, uint32_t fid,
                      struct ninep_stat *stat)
{
	uint16_t tag;
	struct ninep_tag_entry *entry;

	k_mutex_lock(&client->lock, K_FOREVER);

	entry = alloc_tag_locked(client, &tag);
	if (!entry) {
		k_mutex_unlock(&client->lock);
		return -ENOMEM;
	}

	/* Build Tstat */
	int len = ninep_build_tstat(entry->tx, client->buf_size,
	                             tag, fid);
	if (len < 0) {
		free_tag_locked(client, tag);
		k_mutex_unlock(&client->lock);
		return len;
	}

	/* Send and wait — stat is idempotent, safe to retry */
	int ret = send_and_wait(client, entry, len, client->max_retries);
	if (ret < 0) {
		LOG_ERR("Stat request failed: %d", ret);
		free_tag_locked(client, tag);
		k_mutex_unlock(&client->lock);
		return ret;
	}

	/* Parse Rstat response.
	 * Wire format: header[7] nstat[2] stat[nstat]
	 * stat: size[2] type[2] dev[4] qid[13] mode[4] atime[4] mtime[4]
	 *       length[8] name[s] uid[s] gid[s] muid[s]
	 * Minimum stat size: 2+2+4+13+4+4+4+8 + 4×2(empty strings) = 49
	 */
	int result = -EIO;

	if (stat && entry->rx_len >= 9 + 2 + 41) {
		const uint8_t *b = entry->rx;
		size_t off = 7;  /* skip header */

		/* uint16_t nstat = b[off] | (b[off+1] << 8); */
		off += 2;  /* skip nstat */

		/* uint16_t stat_size = b[off] | (b[off+1] << 8); */
		off += 2;  /* skip stat size */

		stat->type = b[off] | (b[off+1] << 8);
		off += 2;

		stat->dev = b[off] | (b[off+1] << 8) |
		            (b[off+2] << 16) | (b[off+3] << 24);
		off += 4;

		/* Parse qid (13 bytes) */
		ninep_parse_qid(b, entry->rx_len, &off, &stat->qid);

		stat->mode = b[off] | (b[off+1] << 8) |
		             (b[off+2] << 16) | (b[off+3] << 24);
		off += 4;

		stat->atime = b[off] | (b[off+1] << 8) |
		              (b[off+2] << 16) | (b[off+3] << 24);
		off += 4;

		stat->mtime = b[off] | (b[off+1] << 8) |
		              (b[off+2] << 16) | (b[off+3] << 24);
		off += 4;

		stat->length = (uint64_t)(b[off] | (b[off+1] << 8) |
		               (b[off+2] << 16) | (b[off+3] << 24)) |
		               ((uint64_t)(b[off+4] | (b[off+5] << 8) |
		               (b[off+6] << 16) | (b[off+7] << 24)) << 32);
		off += 8;

		/* Name/uid/gid/muid are variable-length strings — skip for now,
		 * set pointers to NULL.  The stat struct fields that matter for
		 * test -d / test -f are mode and length. */
		stat->name = NULL;
		stat->uid = NULL;
		stat->gid = NULL;
		stat->muid = NULL;

		result = 0;
	}

	free_tag_locked(client, tag);
	k_mutex_unlock(&client->lock);
	return result;
}

int ninep_client_create(struct ninep_client *client, uint32_t fid,
                        const char *name, uint32_t perm, uint8_t mode)
{
	uint16_t tag;
	struct ninep_tag_entry *entry;

	k_mutex_lock(&client->lock, K_FOREVER);

	entry = alloc_tag_locked(client, &tag);
	if (!entry) {
		k_mutex_unlock(&client->lock);
		return -ENOMEM;
	}

	/* Build Tcreate */
	int len = ninep_build_tcreate(entry->tx, client->buf_size,
	                               tag, fid, name, strlen(name), perm, mode);
	if (len < 0) {
		free_tag_locked(client, tag);
		k_mutex_unlock(&client->lock);
		return len;
	}

	/* Send and wait — create is stateful, no retry */
	int ret = send_and_wait(client, entry, len, 0);

	free_tag_locked(client, tag);
	k_mutex_unlock(&client->lock);
	return ret;
}

int ninep_client_wstat(struct ninep_client *client, uint32_t fid,
                       const struct ninep_stat *stat)
{
	uint16_t tag;
	struct ninep_tag_entry *entry;

	if (!stat) {
		return -EINVAL;
	}

	k_mutex_lock(&client->lock, K_FOREVER);

	entry = alloc_tag_locked(client, &tag);
	if (!entry) {
		k_mutex_unlock(&client->lock);
		return -ENOMEM;
	}

	int len = ninep_build_twstat(entry->tx, client->buf_size, tag, fid, stat);
	if (len < 0) {
		free_tag_locked(client, tag);
		k_mutex_unlock(&client->lock);
		return len;
	}

	/* Send and wait — a rename is not idempotent, no retry */
	int ret = send_and_wait(client, entry, len, 0);

	free_tag_locked(client, tag);
	k_mutex_unlock(&client->lock);
	return ret;
}

int ninep_client_remove(struct ninep_client *client, uint32_t fid)
{
	uint16_t tag;
	struct ninep_tag_entry *entry;

	k_mutex_lock(&client->lock, K_FOREVER);

	entry = alloc_tag_locked(client, &tag);
	if (!entry) {
		k_mutex_unlock(&client->lock);
		return -ENOMEM;
	}

	/* Build Tremove */
	int len = ninep_build_tremove(entry->tx, client->buf_size,
	                               tag, fid);
	if (len < 0) {
		free_tag_locked(client, tag);
		k_mutex_unlock(&client->lock);
		return len;
	}

	/* Send and wait — remove is stateful, no retry */
	int ret = send_and_wait(client, entry, len, 0);
	/* Free FID regardless — remove consumes the fid even on error */
	{
		struct ninep_client_fid *cfid = find_fid_locked(client, fid);
		if (cfid) cfid->in_use = false;
	}

	free_tag_locked(client, tag);
	if (ret == -ETIMEDOUT) {
		/* not a second remove: the first may have been done */
		clunk_lost_locked(client, fid);
	}
	k_mutex_unlock(&client->lock);
	return ret;
}

int ninep_client_clunk(struct ninep_client *client, uint32_t fid)
{
	uint16_t tag;
	struct ninep_tag_entry *entry;

	k_mutex_lock(&client->lock, K_FOREVER);

	entry = alloc_tag_locked(client, &tag);
	if (!entry) {
		k_mutex_unlock(&client->lock);
		return -ENOMEM;
	}

	/* Build Tclunk */
	int len = ninep_build_tclunk(entry->tx, client->buf_size,
	                              tag, fid);
	if (len < 0) {
		free_tag_locked(client, tag);
		k_mutex_unlock(&client->lock);
		return len;
	}

	/* Send and wait — clunk is stateful, no retry */
	int ret = send_and_wait(client, entry, len, 0);
	/* Free FID regardless of outcome — on timeout the server state is
	 * unknown, but leaking client fids guarantees eventual exhaustion */
	{
		struct ninep_client_fid *cfid = find_fid_locked(client, fid);
		if (cfid) cfid->in_use = false;
	}

	free_tag_locked(client, tag);
	if (ret == -ETIMEDOUT) {
		/* once more: a second clunk of a fid never reused is safe */
		clunk_lost_locked(client, fid);
	}
	k_mutex_unlock(&client->lock);
	return ret;
}

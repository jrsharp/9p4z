/*
 * Copyright (c) 2025 9p4z Contributors
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/9p/session_pool_l2cap.h>
#include <zephyr/9p/protocol.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <string.h>
#include <errno.h>

/* Platform detection: NCS vs mainline Zephyr */
#if defined(CONFIG_NRF_MODEM_LIB) || defined(CONFIG_NCS_BOOT_BANNER)
#define NINEP_NCS_BUILD 1
#include <zephyr/bluetooth/buf.h>
#include <zephyr/net_buf.h>
#else
#define NINEP_NCS_BUILD 0
#if __has_include(<zephyr/net_buf.h>)
#include <zephyr/net_buf.h>   /* mainline Zephyr >= 4.x relocated net_buf */
#else
#include <zephyr/net/buf.h>
#endif
#endif

LOG_MODULE_REGISTER(ninep_session_pool_l2cap, CONFIG_NINEP_LOG_LEVEL);

/* TX buffer pool for L2CAP SDUs — generous to survive transient TX stalls */
#define TX_BUF_COUNT CONFIG_NINEP_L2CAP_TX_BUF_COUNT
#define TX_BUF_SIZE BT_L2CAP_SDU_BUF_SIZE(CONFIG_NINEP_MAX_MESSAGE_SIZE)

/* Receive pool for whole SDUs.  Without an alloc_buf callback the host
 * clamps a channel's receive MTU to one PDU (MPS less the SDU header:
 * 245 bytes with 251-byte ACL buffers), whatever msize the ends agree,
 * and every 9P message crosses the link as a round trip of that size.
 * With one, the host reassembles SDUs up to rx.mtu into these buffers:
 * one being processed, one arriving. */
#define RX_BUF_COUNT 2
#define RX_SDU_MTU MIN(CONFIG_NINEP_L2CAP_MTU, CONFIG_NINEP_MAX_MESSAGE_SIZE)
#define RX_BUF_SIZE BT_L2CAP_SDU_BUF_SIZE(RX_SDU_MTU)
NET_BUF_POOL_FIXED_DEFINE(l2cap_session_rx_pool, RX_BUF_COUNT, RX_BUF_SIZE,
                          CONFIG_BT_CONN_TX_USER_DATA_SIZE, NULL);

static struct net_buf *l2cap_session_alloc_buf(struct bt_l2cap_chan *chan)
{
	ARG_UNUSED(chan);
	return net_buf_alloc(&l2cap_session_rx_pool, K_NO_WAIT);
}

NET_BUF_POOL_DEFINE(l2cap_session_tx_pool, TX_BUF_COUNT, TX_BUF_SIZE,
                    CONFIG_BT_CONN_TX_USER_DATA_SIZE, NULL);

/* How long a send sleeps between re-checks while the TX pool is empty.
 * Short enough that a wedge is caught promptly, long enough that a busy
 * link isn't spinning. */
#define NINEP_TX_ALLOC_SLICE_MS 250

/*
 * Dedicated work queue for 9P message processing.
 * This decouples 9P processing from the BT RX thread, preventing:
 * - BT RX thread starvation during long filesystem operations
 * - Deadlock when bt_l2cap_chan_send() blocks on TX credits
 * - Stack overflow from deep 9P → union_fs → aetherd → LittleFS chains
 */
#ifndef CONFIG_NINEP_SESSION_PROC_STACK_SIZE
#define CONFIG_NINEP_SESSION_PROC_STACK_SIZE 8192
#endif
static K_THREAD_STACK_DEFINE(ninep_proc_stack, CONFIG_NINEP_SESSION_PROC_STACK_SIZE);
static struct k_work_q ninep_proc_wq;
static bool ninep_proc_wq_started;

static void session_process_work_handler(struct k_work *work);

/* Forward declarations */
static int l2cap_session_accept(struct bt_conn *conn, struct bt_l2cap_server *server,
                                 struct bt_l2cap_chan **chan);
static void l2cap_session_connected(struct bt_l2cap_chan *chan);
static void l2cap_session_disconnected(struct bt_l2cap_chan *chan);
static int l2cap_session_recv(struct bt_l2cap_chan *chan, struct net_buf *buf);

static void l2cap_session_sent(struct bt_l2cap_chan *chan);

static struct bt_l2cap_chan_ops l2cap_session_chan_ops = {
	.connected = l2cap_session_connected,
	.disconnected = l2cap_session_disconnected,
	.recv = l2cap_session_recv,
	.sent = l2cap_session_sent,
	.alloc_buf = l2cap_session_alloc_buf,
};

/* Transport operations for session-based L2CAP */
static int l2cap_session_send(struct ninep_transport *transport, const uint8_t *buf,
                               size_t len);
static int l2cap_session_get_mtu(struct ninep_transport *transport);

static const struct ninep_transport_ops l2cap_session_transport_ops = {
	.send = l2cap_session_send,
	.get_mtu = l2cap_session_get_mtu,
	/* start/stop not needed - managed by session pool */
};

static void l2cap_session_connected(struct bt_l2cap_chan *chan)
{
#if NINEP_NCS_BUILD
	struct bt_l2cap_le_chan *le_chan = BT_L2CAP_LE_CHAN(chan);
	struct l2cap_session_chan *ch = CONTAINER_OF(le_chan, struct l2cap_session_chan, le);
#else
	struct l2cap_session_chan *ch = CONTAINER_OF(chan, struct l2cap_session_chan, le.chan);
#endif

	LOG_INF("L2CAP session channel connected (MTU: RX=%u, TX=%u) for session %d",
	        ch->le.rx.mtu, ch->le.tx.mtu, ch->session->session_id);

	/* Reset RX state machine, and drop what the last connection on this
	 * channel left stashed: its first bytes would frame as ours. */
	ch->rx_len = 0;
	ch->rx_expected = 0;
	ch->rx_state = RX_WAIT_SIZE;
	ch->rx_pending_len = 0;

	/* Fresh TX accounting. Seed the completion clock with now, so the
	 * first send is measured from the channel opening rather than from
	 * boot — otherwise a board that has been up for a while declares a
	 * wedge on its very first response. */
	atomic_set(&ch->tx_in_flight, 0);
	ch->tx_last_done_ms = k_uptime_get_32();
	ch->tx_sends = 0;
	ch->tx_completions = 0;
	ch->tx_wedged = false;

	/* Mark session as connected */
	ninep_session_connected(ch->session);
}

static void l2cap_session_disconnected(struct bt_l2cap_chan *chan)
{
#if NINEP_NCS_BUILD
	struct bt_l2cap_le_chan *le_chan = BT_L2CAP_LE_CHAN(chan);
	struct l2cap_session_chan *ch = CONTAINER_OF(le_chan, struct l2cap_session_chan, le);
#else
	struct l2cap_session_chan *ch = CONTAINER_OF(chan, struct l2cap_session_chan, le.chan);
#endif

	LOG_INF("L2CAP session channel disconnected for session %d", ch->session->session_id);

	/* Mark RX as not accepting new data */
	ch->rx_state = RX_PROCESSING;

	/* Try to cancel pending work. If the work handler is currently
	 * running (e.g., blocked on a TCP recv), we can't wait for it
	 * synchronously — that would deadlock the BT thread.
	 * Use k_work_cancel (non-blocking): if work is queued but not
	 * running, it's removed. If it's running, we proceed anyway —
	 * the session_free will clean up server state, and the work
	 * handler will find a zeroed transport and exit gracefully. */
	(void)k_work_cancel(&ch->process_work);

	/* Free the session back to the pool.
	 * This clunks all open fids (closing TCP connections, which
	 * unblocks any recv() in the work handler) and frees server
	 * RX/TX buffers. */
	ninep_session_free(ch->session);

	LOG_INF("Session %d cleanup complete", ch->session->session_id);
}

/*
 * Feed bytes into the RX state machine.
 *
 * Returns the number of bytes consumed. Stops early — before the buffer
 * is exhausted — once a complete message is sitting in rx_buf, because
 * that buffer then belongs to whoever processes it. The caller decides
 * what processing means: the BT RX thread hands it to the work queue,
 * the work queue handles it inline. Caller holds ch->rx_lock.
 */
static size_t rx_consume(struct l2cap_session_chan *ch,
                         const uint8_t *data, size_t len)
{
	size_t used = 0;

	while (used < len && ch->rx_state != RX_PROCESSING) {
		if (ch->rx_state == RX_WAIT_SIZE) {
			size_t need = 4 - ch->rx_len;
			size_t copy = MIN(need, len - used);

			memcpy(&ch->rx_buf[ch->rx_len], data + used, copy);
			used += copy;
			ch->rx_len += copy;

			if (ch->rx_len == 4) {
				ch->rx_expected = ch->rx_buf[0] |
				                  (ch->rx_buf[1] << 8) |
				                  (ch->rx_buf[2] << 16) |
				                  (ch->rx_buf[3] << 24);

				LOG_DBG("Message size: %u bytes", ch->rx_expected);

				if (ch->rx_expected < 7 ||
				    ch->rx_expected > ch->rx_buf_size) {
					LOG_ERR("Invalid message size: %u (max: %zu)",
					        ch->rx_expected, ch->rx_buf_size);
					/* Framing is lost and there is no way to
					 * find the next boundary — drop the rest
					 * and resynchronise on the next SDU. */
					ch->rx_len = 0;
					ch->rx_expected = 0;
					ch->rx_state = RX_WAIT_SIZE;
					return len;
				}

				ch->rx_state = RX_WAIT_DATA;
			}
		} else {
			size_t need = ch->rx_expected - ch->rx_len;
			size_t copy = MIN(need, len - used);

			memcpy(&ch->rx_buf[ch->rx_len], data + used, copy);
			used += copy;
			ch->rx_len += copy;

			if (ch->rx_len == ch->rx_expected) {
				LOG_DBG("Complete message received: %u bytes", ch->rx_len);
				ch->process_len = ch->rx_len;
				ch->rx_state = RX_PROCESSING;
			}
		}
	}

	return used;
}

/*
 * Work handler: processes complete 9P messages on the dedicated work queue
 * thread, keeping the BT RX thread free for other BLE operations.
 *
 * Loops rather than handling one message per submission: rx_pending may
 * already hold the next request, and re-arming the work item for each
 * would let a pipelining client outrun us.
 */
static void session_process_work_handler(struct k_work *work)
{
	struct l2cap_session_chan *ch = CONTAINER_OF(work, struct l2cap_session_chan, process_work);
	struct ninep_session *session = ch->session;

	/* Check if session was freed while this work was queued */
	if (!session || session->state != NINEP_SESSION_CONNECTED) {
		LOG_WRN("9P work handler: session no longer connected, skipping");
		return;
	}

	struct ninep_transport *transport = &session->transport;

	for (;;) {
		LOG_DBG("Processing 9P message: %u bytes on session %d",
		        ch->process_len, session->session_id);

		/* Deliver to 9P server (may do filesystem I/O, send a response,
		 * etc.). Called without rx_lock held: it is slow, and the BT RX
		 * thread must stay free to stash whatever arrives meanwhile. */
		if (transport->recv_cb) {
			transport->recv_cb(transport, ch->rx_buf,
			                   ch->process_len, transport->user_data);
		}

		k_mutex_lock(&ch->rx_lock, K_FOREVER);

		/* A disconnect during processing already reset the state. */
		if (ch->rx_state != RX_PROCESSING) {
			k_mutex_unlock(&ch->rx_lock);
			return;
		}

		ch->rx_len = 0;
		ch->rx_expected = 0;
		ch->rx_state = RX_WAIT_SIZE;

		/* Whatever the client sent while we were busy is parsed now. */
		if (ch->rx_pending_len > 0) {
			size_t used = rx_consume(ch, ch->rx_pending,
			                         ch->rx_pending_len);

			ch->rx_pending_len -= used;
			if (ch->rx_pending_len > 0) {
				memmove(ch->rx_pending, ch->rx_pending + used,
				        ch->rx_pending_len);
			}
		}

		bool another = (ch->rx_state == RX_PROCESSING);

		k_mutex_unlock(&ch->rx_lock);

		if (!another) {
			return;
		}
	}
}

static int l2cap_session_recv(struct bt_l2cap_chan *chan, struct net_buf *buf)
{
#if NINEP_NCS_BUILD
	struct bt_l2cap_le_chan *le_chan = BT_L2CAP_LE_CHAN(chan);
	struct l2cap_session_chan *ch = CONTAINER_OF(le_chan, struct l2cap_session_chan, le);
#else
	struct l2cap_session_chan *ch = CONTAINER_OF(chan, struct l2cap_session_chan, le.chan);
#endif

	LOG_DBG("L2CAP session recv: %u bytes for session %d", buf->len, ch->session->session_id);

	k_mutex_lock(&ch->rx_lock, K_FOREVER);

	size_t used = 0;

	/* Parse straight into rx_buf only when it is free and nothing is
	 * already queued ahead of this SDU — otherwise requests reorder. */
	if (ch->rx_state != RX_PROCESSING && ch->rx_pending_len == 0) {
		used = rx_consume(ch, buf->data, buf->len);
	}

	bool submit = (ch->rx_state == RX_PROCESSING && used > 0);
	size_t left = buf->len - used;

	if (left > 0) {
		if (ch->rx_pending_len + left <= sizeof(ch->rx_pending)) {
			memcpy(ch->rx_pending + ch->rx_pending_len,
			       buf->data + used, left);
			ch->rx_pending_len += left;
		} else {
			/* Never silent: losing bytes desynchronises the stream
			 * and the client waits out its timeout for a reply that
			 * is never coming. */
			LOG_ERR("Session %d: RX pending full (%zu + %zu > %zu), "
			        "dropping %zu bytes - raise "
			        "CONFIG_NINEP_L2CAP_RX_PENDING_SIZE",
			        ch->session->session_id, ch->rx_pending_len,
			        left, sizeof(ch->rx_pending), left);
		}
	}

	k_mutex_unlock(&ch->rx_lock);

	if (submit) {
		k_work_submit_to_queue(&ninep_proc_wq, &ch->process_work);
	}

	return 0;
}
static void l2cap_session_sent(struct bt_l2cap_chan *chan)
{
#if NINEP_NCS_BUILD
	struct bt_l2cap_le_chan *le_chan = BT_L2CAP_LE_CHAN(chan);
	struct l2cap_session_chan *ch = CONTAINER_OF(le_chan, struct l2cap_session_chan, le);
#else
	struct l2cap_session_chan *ch = CONTAINER_OF(chan, struct l2cap_session_chan, le.chan);
#endif

	/* Proof that TX is still moving — this is the only thing that
	 * distinguishes a slow link from a dead one. */
	ch->tx_completions++;
	ch->tx_last_done_ms = k_uptime_get_32();
	atomic_dec(&ch->tx_in_flight);

	LOG_DBG("TX complete on session %d (%u in flight)",
	        ch->session ? ch->session->session_id : -1,
	        (unsigned)atomic_get(&ch->tx_in_flight));
}

/*
 * Has TX stopped, as opposed to merely fallen behind?
 *
 * Only meaningful when we are owed completions: with nothing in flight
 * there is no evidence either way, and a quiet idle link would look
 * identical to a wedged one.
 */
static bool l2cap_session_tx_wedged(struct l2cap_session_chan *ch)
{
	if (CONFIG_NINEP_L2CAP_TX_WEDGE_MS <= 0) {
		return false;
	}

	if (atomic_get(&ch->tx_in_flight) <= 0) {
		return false;
	}

	return (k_uptime_get_32() - ch->tx_last_done_ms) >
	       (uint32_t)CONFIG_NINEP_L2CAP_TX_WEDGE_MS;
}

/*
 * Tear the channel down so the client notices and reconnects.
 *
 * Doing nothing is the worse option: the link stays up, every response
 * is dropped, and the device looks alive while answering nothing. A
 * disconnect costs one reconnect and returns the in-flight buffers.
 *
 * The disconnect runs from a work item, not from whoever noticed. The
 * disconnected callback frees the session, and the caller here is
 * typically deep inside that same session's request handling — running
 * it inline risks pulling the server out from under the stack that is
 * still unwinding through it.
 */
static void l2cap_session_tx_recover_handler(struct k_work *work)
{
	struct l2cap_session_chan *ch =
		CONTAINER_OF(work, struct l2cap_session_chan, tx_recover_work);
	int ret;

	ret = bt_l2cap_chan_disconnect(&ch->le.chan);
	if (ret < 0) {
		LOG_ERR("Session %d: L2CAP disconnect failed: %d",
		        ch->session ? ch->session->session_id : -1, ret);
	}
}

static void l2cap_session_tx_recover(struct l2cap_session_chan *ch);

/*
 * Look for a wedge across every session, not just the one that noticed.
 *
 * The TX net_buf pool is shared, so the session that fails to allocate is
 * usually not the one holding the buffers hostage — a wedged peer stops
 * sending, and therefore stops being the one to run this check. Sweeping
 * everyone is what lets a healthy session's stall trigger the teardown of
 * whichever session actually broke.
 */
static void l2cap_session_tx_sweep(struct ninep_session_pool_l2cap *pool)
{
	if (!pool) {
		return;
	}

	for (int i = 0; i < pool->config.max_sessions; i++) {
		struct l2cap_session_chan *ch = &pool->channels[i];

		if (!ch->session || ch->session->state != NINEP_SESSION_CONNECTED) {
			continue;
		}
		if (l2cap_session_tx_wedged(ch)) {
			l2cap_session_tx_recover(ch);
		}
	}
}

static void l2cap_session_tx_recover(struct l2cap_session_chan *ch)
{
	if (ch->tx_wedged) {
		return;  /* Teardown already requested */
	}
	ch->tx_wedged = true;

	LOG_ERR("Session %d: TX wedged — %u sends, %u completions, "
	        "%u in flight, none completed for %ums. Disconnecting.",
	        ch->session ? ch->session->session_id : -1,
	        ch->tx_sends, ch->tx_completions,
	        (unsigned)atomic_get(&ch->tx_in_flight),
	        (unsigned)(k_uptime_get_32() - ch->tx_last_done_ms));

	k_work_submit_to_queue(&ninep_proc_wq, &ch->tx_recover_work);
}

/* Public entry so the application can drive wedge detection on a timer instead
 * of only when a send is attempted. Without a periodic caller, a peer that goes
 * silent leaves its stalled session undetected until it sends again (which can
 * be minutes), so the node stays "connected but mute" far longer than the
 * NINEP_L2CAP_TX_WEDGE_MS threshold. Call this every few seconds. */
void ninep_session_pool_l2cap_tx_sweep(struct ninep_session_pool_l2cap *pool)
{
	l2cap_session_tx_sweep(pool);
}

int ninep_session_pool_l2cap_tx_stats(struct ninep_session_pool_l2cap *pool,
                                       int session_id,
                                       struct ninep_l2cap_tx_stats *stats)
{
	if (!pool || !stats || session_id < 0 ||
	    session_id >= pool->config.max_sessions) {
		return -EINVAL;
	}

	struct l2cap_session_chan *ch = &pool->channels[session_id];
	atomic_val_t in_flight = atomic_get(&ch->tx_in_flight);

	stats->sends = ch->tx_sends;
	stats->completions = ch->tx_completions;
	stats->in_flight = in_flight > 0 ? (uint32_t)in_flight : 0;
	stats->idle_ms = in_flight > 0 ?
	                 (k_uptime_get_32() - ch->tx_last_done_ms) : 0;
	stats->wedged = ch->tx_wedged;

	return 0;
}

static int l2cap_session_accept(struct bt_conn *conn, struct bt_l2cap_server *server,
                                 struct bt_l2cap_chan **chan)
{
	struct ninep_session_pool_l2cap *l2cap_pool =
		CONTAINER_OF(server, struct ninep_session_pool_l2cap, server);

	LOG_INF("L2CAP connection accepted, allocating session...");

	/* Allocate a session from the generic pool */
	struct ninep_session *session = ninep_session_alloc(l2cap_pool->pool);
	if (!session) {
		LOG_ERR("No available sessions");
		return -ENOMEM;
	}

	/* Get the L2CAP channel structure for this session */
	struct l2cap_session_chan *l2cap_chan = &l2cap_pool->channels[session->session_id];

	/* Initialize channel */
	memset(l2cap_chan, 0, sizeof(*l2cap_chan));
	l2cap_chan->le.chan.ops = &l2cap_session_chan_ops;
	/* The SDU size offered to the peer: what the receive pool holds. */
	l2cap_chan->le.rx.mtu = RX_SDU_MTU;
	l2cap_chan->session = session;
	l2cap_chan->pool = l2cap_pool;
	l2cap_chan->rx_buf = l2cap_pool->rx_buf_pool +
	                     (session->session_id * l2cap_pool->config.rx_buf_size_per_session);
	l2cap_chan->rx_buf_size = l2cap_pool->config.rx_buf_size_per_session;
	l2cap_chan->rx_len = 0;
	l2cap_chan->rx_expected = 0;
	l2cap_chan->rx_state = RX_WAIT_SIZE;
	k_work_init(&l2cap_chan->process_work, session_process_work_handler);
	k_work_init(&l2cap_chan->tx_recover_work, l2cap_session_tx_recover_handler);

	/* Initialize transport for this session */
	session->transport.ops = &l2cap_session_transport_ops;
	session->transport.priv_data = l2cap_chan;  /* Store channel in transport */

	/* Initialize 9P server for this session */
	struct ninep_server_config server_config = {
		.fs_ops = l2cap_pool->pool->fs_ops,
		.fs_ctx = l2cap_pool->pool->fs_context,
		.auth_config = l2cap_pool->pool->auth_config,
	};

	int ret = ninep_server_init(&session->server, &server_config, &session->transport);
	if (ret < 0) {
		LOG_ERR("Failed to initialize 9P server for session %d: %d",
		        session->session_id, ret);
		ninep_session_free(session);
		return ret;
	}

	LOG_INF("Assigned session %d to incoming L2CAP connection", session->session_id);

	*chan = &l2cap_chan->le.chan;
	return 0;
}

static int l2cap_session_send(struct ninep_transport *transport, const uint8_t *buf,
                               size_t len)
{
	struct l2cap_session_chan *chan = transport->priv_data;
	struct net_buf *msg_buf;
	int ret;

	if (!chan || !chan->session || chan->session->state != NINEP_SESSION_CONNECTED) {
		return -ENOTCONN;
	}

	LOG_DBG("TX send: %zu bytes, session %d", len, chan->session->session_id);

	if (chan->tx_wedged) {
		return -ENOTCONN;  /* Teardown pending; don't queue more */
	}

	/*
	 * Wait for a free TX buffer in slices rather than one long sleep.
	 * The pool is the back-pressure — it drains as sent callbacks land —
	 * but if those callbacks have stopped, waiting the full timeout only
	 * delays the inevitable while holding up every other session on the
	 * shared processing work queue. So re-check for a wedge each slice
	 * and bail out as soon as one is provable.
	 */
	for (int waited = 0; ; waited += NINEP_TX_ALLOC_SLICE_MS) {
		msg_buf = net_buf_alloc(&l2cap_session_tx_pool,
		                        K_MSEC(NINEP_TX_ALLOC_SLICE_MS));
		if (msg_buf) {
			break;
		}

		/* The buffers may be held by a different session entirely, so
		 * check them all; if that frees some, the next slice gets one. */
		l2cap_session_tx_sweep(chan->pool);
		if (chan->tx_wedged) {
			return -ENOTCONN;
		}

		if (waited + NINEP_TX_ALLOC_SLICE_MS >= CONFIG_NINEP_L2CAP_TX_ALLOC_MS) {
			LOG_ERR("Session %d: no TX buffer after %dms (all %d in flight)",
			        chan->session->session_id,
			        CONFIG_NINEP_L2CAP_TX_ALLOC_MS, TX_BUF_COUNT);
			return -EAGAIN;
		}
	}

	/* Reserve L2CAP SDU headroom */
	net_buf_reserve(msg_buf, BT_L2CAP_SDU_CHAN_SEND_RESERVE);

	/* Copy message data to net_buf */
	net_buf_add_mem(msg_buf, buf, len);

	/* Count before sending: the sent callback can fire from another
	 * thread the moment bt_l2cap_chan_send() takes the buffer, and a
	 * decrement that beats its increment underflows the counter. */
	if (atomic_inc(&chan->tx_in_flight) == 0) {
		/* Nothing was outstanding, so the last completion time says
		 * nothing about the link — it could be minutes of idle. Start
		 * the clock here or an idle session's first send looks wedged. */
		chan->tx_last_done_ms = k_uptime_get_32();
	}
	chan->tx_sends++;

	/* Send via L2CAP channel */
	ret = bt_l2cap_chan_send(&chan->le.chan, msg_buf);
	if (ret < 0) {
		LOG_ERR("bt_l2cap_chan_send failed: %d", ret);
		atomic_dec(&chan->tx_in_flight);
		net_buf_unref(msg_buf);
		return ret;
	}

	LOG_DBG("Sent %zu bytes via L2CAP on session %d", len, chan->session->session_id);
	return len;
}

static int l2cap_session_get_mtu(struct ninep_transport *transport)
{
	struct l2cap_session_chan *chan = transport->priv_data;

	if (!chan) {
		return -EINVAL;
	}

	/* Return L2CAP TX MTU — this is the max SDU size the peer can receive.
	 * bt_l2cap_chan_send() enforces this limit; SDUs larger than tx.mtu
	 * are rejected with -EMSGSIZE. The 9P msize must respect this. */
	return chan->le.tx.mtu;
}

/* Common initialization for both static and dynamic pools */
static int ninep_session_pool_l2cap_init_common(
	struct ninep_session_pool_l2cap *l2cap_pool,
	const struct ninep_session_pool_l2cap_config *config)
{
	int ret;

	/* Initialize generic session pool */
	struct ninep_session_pool_config pool_config = {
		.max_sessions = config->max_sessions,
		.fs_ops = config->fs_ops,
		.fs_context = config->fs_context,
		.auth_config = config->auth_config,
	};

	ret = ninep_session_pool_init(l2cap_pool->pool, &pool_config);
	if (ret < 0) {
		LOG_ERR("Failed to initialize session pool: %d", ret);
		return ret;
	}

	/* Initialize L2CAP server */
	l2cap_pool->server.psm = config->psm;
	l2cap_pool->server.accept = l2cap_session_accept;
	l2cap_pool->server.sec_level = BT_SECURITY_L1; /* No encryption required */

	LOG_INF("L2CAP session pool initialized: PSM 0x%04x, %d sessions, %zu bytes RX per session",
	        config->psm, config->max_sessions, config->rx_buf_size_per_session);

	return 0;
}

int ninep_session_pool_l2cap_init(struct ninep_session_pool_l2cap *l2cap_pool,
                                   const struct ninep_session_pool_l2cap_config *config)
{
	struct ninep_session_pool *pool;
	int ret;

	if (!l2cap_pool || !config || !config->fs_ops || config->max_sessions <= 0 ||
	    config->rx_buf_size_per_session == 0) {
		LOG_ERR("Invalid arguments");
		return -EINVAL;
	}

	/* Verify pre-allocated storage is set */
	if (!l2cap_pool->pool || !l2cap_pool->rx_buf_pool || !l2cap_pool->channels) {
		LOG_ERR("Session pool storage not allocated (use NINEP_SESSION_POOL_L2CAP_DEFINE)");
		return -EINVAL;
	}

	/* Store configuration */
	memcpy(&l2cap_pool->config, config, sizeof(*config));

	pool = l2cap_pool->pool;

	/* Manually initialize pool fields (skip memset to avoid size mismatch) */
	pool->max_sessions = config->max_sessions;
	pool->fs_ops = config->fs_ops;
	pool->fs_context = config->fs_context;
	pool->auth_config = config->auth_config;

	ret = k_mutex_init(&pool->lock);
	if (ret < 0) {
		LOG_ERR("Failed to initialize pool mutex: %d", ret);
		return ret;
	}

	/* Initialize all sessions as free and zero them out */
	for (int i = 0; i < pool->max_sessions; i++) {
		memset(&pool->sessions[i], 0, sizeof(struct ninep_session));
		pool->sessions[i].state = NINEP_SESSION_FREE;
		pool->sessions[i].session_id = i;
	}

	LOG_INF("Session pool initialized: %d sessions", pool->max_sessions);

	/* Initialize L2CAP server */
	l2cap_pool->server.psm = config->psm;
	l2cap_pool->server.accept = l2cap_session_accept;
	l2cap_pool->server.sec_level = BT_SECURITY_L1;

	LOG_INF("L2CAP session pool initialized: PSM 0x%04x, %d sessions, %zu bytes RX per session",
	        config->psm, config->max_sessions, config->rx_buf_size_per_session);

	return 0;
}

struct ninep_session_pool_l2cap *ninep_session_pool_l2cap_create(
	const struct ninep_session_pool_l2cap_config *config)
{
	struct ninep_session_pool_l2cap *l2cap_pool;
	struct ninep_session_pool *pool;
	int ret;

	if (!config || !config->fs_ops || config->max_sessions <= 0 ||
	    config->rx_buf_size_per_session == 0) {
		LOG_ERR("Invalid configuration");
		return NULL;
	}

	/* Allocate L2CAP pool structure */
	l2cap_pool = k_malloc(sizeof(*l2cap_pool));
	if (!l2cap_pool) {
		LOG_ERR("Failed to allocate L2CAP pool");
		return NULL;
	}

	memset(l2cap_pool, 0, sizeof(*l2cap_pool));

	/* Allocate generic session pool */
	size_t pool_size = ninep_session_pool_size(config->max_sessions);
	pool = k_malloc(pool_size);
	if (!pool) {
		LOG_ERR("Failed to allocate session pool");
		k_free(l2cap_pool);
		return NULL;
	}

	l2cap_pool->pool = pool;

	/* Allocate RX buffer pool (divided among sessions) */
	size_t total_rx_buf = config->max_sessions * config->rx_buf_size_per_session;
	l2cap_pool->rx_buf_pool = k_malloc(total_rx_buf);
	if (!l2cap_pool->rx_buf_pool) {
		LOG_ERR("Failed to allocate RX buffer pool");
		k_free(pool);
		k_free(l2cap_pool);
		return NULL;
	}

	/* Allocate L2CAP channel structures (one per session) */
	l2cap_pool->channels = k_malloc(config->max_sessions * sizeof(struct l2cap_session_chan));
	if (!l2cap_pool->channels) {
		LOG_ERR("Failed to allocate channel structures");
		k_free(l2cap_pool->rx_buf_pool);
		k_free(pool);
		k_free(l2cap_pool);
		return NULL;
	}

	/* Store configuration and initialize common parts */
	memcpy(&l2cap_pool->config, config, sizeof(*config));
	ret = ninep_session_pool_l2cap_init_common(l2cap_pool, config);
	if (ret < 0) {
		k_free(l2cap_pool->channels);
		k_free(l2cap_pool->rx_buf_pool);
		k_free(pool);
		k_free(l2cap_pool);
		return NULL;
	}

	return l2cap_pool;
}

int ninep_session_pool_l2cap_start(struct ninep_session_pool_l2cap *pool)
{
	int ret;

	if (!pool) {
		return -EINVAL;
	}

	/* Start the 9P processing work queue (once, shared across all pools) */
	if (!ninep_proc_wq_started) {
		struct k_work_queue_config wq_cfg = {
			.name = "9p_proc",
		};
		k_work_queue_start(&ninep_proc_wq, ninep_proc_stack,
		                   K_THREAD_STACK_SIZEOF(ninep_proc_stack),
		                   K_PRIO_PREEMPT(8), &wq_cfg);
		ninep_proc_wq_started = true;
		LOG_INF("9P processing work queue started (stack=%d, prio=%d)",
		        CONFIG_NINEP_SESSION_PROC_STACK_SIZE, 8);
	}

	/* Register L2CAP server */
	ret = bt_l2cap_server_register(&pool->server);
	if (ret < 0) {
		LOG_ERR("Failed to register L2CAP server: %d", ret);
		return ret;
	}

	LOG_INF("L2CAP session pool started on PSM 0x%04x", pool->config.psm);
	return 0;
}

void ninep_session_pool_l2cap_stop(struct ninep_session_pool_l2cap *pool)
{
	if (!pool) {
		return;
	}

	LOG_INF("Stopping L2CAP session pool");

	/* Disconnect all sessions */
	ninep_session_pool_disconnect_all(pool->pool);

	/* Note: Zephyr doesn't provide bt_l2cap_server_unregister(),
	 * so the server remains registered */
}

void ninep_session_pool_l2cap_destroy(struct ninep_session_pool_l2cap *pool)
{
	if (!pool) {
		return;
	}

	LOG_INF("Destroying L2CAP session pool");

	ninep_session_pool_l2cap_stop(pool);

	/* Free allocated memory */
	k_free(pool->channels);
	k_free(pool->rx_buf_pool);
	k_free(pool->pool);
	k_free(pool);
}

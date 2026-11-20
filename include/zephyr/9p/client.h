/*
 * Copyright (c) 2025 9p4z Contributors
 * SPDX-License-Identifier: MIT
 */

#ifndef ZEPHYR_INCLUDE_9P_CLIENT_H_
#define ZEPHYR_INCLUDE_9P_CLIENT_H_

#include <zephyr/9p/protocol.h>
#include <zephyr/9p/transport.h>
#include <zephyr/kernel.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup ninep_client 9P Client
 * @ingroup ninep
 * @{
 */

/* Forward declarations */
struct ninep_client;

/**
 * @brief Client FID entry (tracks opened files)
 */
struct ninep_client_fid {
	uint32_t fid;
	struct ninep_qid qid;
	bool in_use;
	uint32_t iounit;
};

/**
 * @brief Lightweight tag tracking structure
 *
 * Tags are cheap - just tracking state, no buffers. The 9P protocol
 * uses tags to multiplex requests on a single connection. Responses
 * arrive serially on the transport, so we only need ONE shared response
 * buffer, not one per tag.
 *
 * This design allows many concurrent tags (64+) with minimal memory:
 * - 64 tags × ~16 bytes = 1KB (vs old: 64 × 300 bytes = 19KB)
 */
struct ninep_tag_entry {
	uint16_t tag;           /* Tag number */
	bool in_use;            /* Tag is allocated */
	bool complete;          /* Response received */
	int error;              /* Error code (0 = success) */
	void *user_ctx;         /* Caller-provided context for result */
	uint8_t *tx;            /* This tag's TX buffer (buf_size bytes) */
	uint8_t *rx;            /* This tag's RX buffer (buf_size bytes) */
	uint32_t rx_len;        /* Length of the response in rx */
	int64_t since;          /* k_uptime_get() when allocated */
};

/**
 * @brief Memory pool configuration for 9P client
 *
 * All memory pools are provided by the caller. The library never allocates.
 * This allows platforms to place pools in appropriate memory regions
 * (PSRAM, SRAM, heap, etc.) without library changes.
 *
 * If pools is NULL in ninep_client_config, the client falls back to
 * embedded arrays (backward compatibility with existing code).
 */
struct ninep_client_pools {
	/** FID tracking pool - one entry per open file/directory */
	struct ninep_client_fid *fids;
	size_t max_fids;

	/** Tag tracking pool - one entry per concurrent request */
	struct ninep_tag_entry *tags;
	size_t max_tags;

	/** Per-tag transmit region - sized max_tags * buf_size (one TX buffer
	 *  per tag, indexed tx_buf + tag_slot * buf_size). */
	uint8_t *tx_buf;

	/** Per-tag receive region - sized max_tags * buf_size (one RX buffer
	 *  per tag).  Per-tag buffers are what make concurrent requests on one
	 *  session multiplex correctly instead of cross-delivering. */
	uint8_t *rx_buf;

	/** Size of ONE buffer (max message); tx_buf/rx_buf are max_tags of these. */
	size_t buf_size;
};

/**
 * @brief 9P client configuration
 */
struct ninep_client_config {
	uint32_t max_message_size;
	const char *version;
	uint32_t timeout_ms;  /* Request timeout in milliseconds */

	/**
	 * Optional: caller-provided memory pools.
	 * If NULL, the client uses embedded arrays (placed in this struct).
	 * If non-NULL, the client uses the provided pools instead, allowing
	 * placement in PSRAM or other memory regions.
	 *
	 * NOTE (per-tag buffers): tx_buf and rx_buf must each be sized
	 * max_tags * buf_size -- one TX and one RX buffer PER TAG, so multiple
	 * requests can be outstanding on one session at once (true 9P
	 * multiplexing).  See struct ninep_client_pools.
	 */
	const struct ninep_client_pools *pools;
};

/**
 * @brief 9P client instance
 *
 * Thread-safe 9P client supporting concurrent operations. Multiple threads
 * can issue 9P requests simultaneously, each on its own tag, and the responses
 * are delivered without clobbering each other.
 *
 * Design:
 * - PER-TAG TX/RX buffers: every tag has its own buffer, so a Twrite and a
 *   Tread (etc.) can be in flight concurrently on one session.  This is what
 *   makes 9P tag multiplexing actually correct (a single shared buffer would
 *   cross-deliver concurrent responses).
 * - Lightweight tag tracking; single condvar for all waiters (broadcast on
 *   response arrival -- each waiter checks its own tag's completion).
 *
 * Memory cost is max_tags * buf_size * 2 (one TX + one RX buffer per tag).
 * For small msize / few tags this is modest; place the buffers in PSRAM via
 * config->pools when tight or when scaling max_tags up.
 *
 * Pool support: If config->pools is provided, the client uses caller-provided
 * memory pools (can be in PSRAM, etc.). Otherwise it uses the embedded arrays
 * below (sized by CONFIG_NINEP_MAX_TAGS / CONFIG_NINEP_MAX_MESSAGE_SIZE).
 */
struct ninep_client {
	const struct ninep_client_config *config;
	struct ninep_transport *transport;

	/* Pool pointers - point to either embedded arrays or external pools */
	struct ninep_client_fid *fids;
	size_t max_fids;
	struct ninep_tag_entry *tags;
	size_t max_tags;
	size_t buf_size;   /* Per-tag TX/RX buffer size (one message) */

#ifdef CONFIG_NINEP_CLIENT_EMBEDDED_POOLS
	/* Embedded arrays - used when config->pools is NULL.  Per-tag TX/RX
	 * buffers so embedded clients get correct multiplexing for free. */
	struct ninep_client_fid _embedded_fids[CONFIG_NINEP_MAX_FIDS];
	struct ninep_tag_entry _embedded_tags[CONFIG_NINEP_MAX_TAGS];
	uint8_t _embedded_tx_buf[CONFIG_NINEP_MAX_TAGS][CONFIG_NINEP_MAX_MESSAGE_SIZE];
	uint8_t _embedded_rx_buf[CONFIG_NINEP_MAX_TAGS][CONFIG_NINEP_MAX_MESSAGE_SIZE];
#endif

	/* Runtime state */
	uint32_t msize;  /* Negotiated max message size */
	uint32_t next_fid;
	uint16_t next_tag;
	uint8_t max_retries;  /* Retry count on timeout (0=no retry) */

	/* Last server-reported error string (ename from the most recent
	 * Rerror). Updated under client->lock by the receive callback. Valid
	 * immediately after a failed op; subsequent ops will overwrite. Set
	 * to "" on successful responses. Use ninep_client_last_ename() rather
	 * than reading this directly. */
	char last_ename[64];

	/* Synchronization */
	struct k_mutex lock;       /* Protects TX and tag table */
	struct k_condvar resp_cv;  /* Signaled when any response arrives */

	/* Round-trip statistics (see ninep_client_stats). */
	uint32_t rt_requests;
	uint32_t rt_total_us;
	uint32_t rt_last_us;
	uint32_t rt_max_us;
	uint32_t rt_timeouts;
};

/**
 * @brief Initialize 9P client
 *
 * @param client Client instance
 * @param config Client configuration
 * @param transport Transport layer
 * @return 0 on success, negative error code on failure
 */
int ninep_client_init(struct ninep_client *client,
                      const struct ninep_client_config *config,
                      struct ninep_transport *transport);

/**
 * @brief Negotiate version with server (Tversion/Rversion)
 *
 * @param client Client instance
 * @return 0 on success, negative error code on failure
 */
int ninep_client_version(struct ninep_client *client);

/**
 * @brief Authenticate with server (Tauth/Rauth)
 *
 * Initiates the authentication protocol by sending Tauth and receiving
 * an auth file QID. After this, the caller should read a challenge from
 * the afid, sign it, and write the response before calling attach.
 *
 * @param client Client instance
 * @param afid Output: allocated auth FID
 * @param aqid Output: auth file QID (optional, can be NULL)
 * @param uname User name (typically CGA hex string like "0ebb4aae7486")
 * @param aname Attach name (filesystem to attach)
 * @return 0 on success, negative error code on failure
 */
int ninep_client_auth(struct ninep_client *client, uint32_t *afid,
                      struct ninep_qid *aqid, const char *uname, const char *aname);

/**
 * @brief Attach to server root (Tattach/Rattach)
 *
 * @param client Client instance
 * @param fid Output: allocated FID for root
 * @param afid Authentication FID (NINEP_NOFID for no auth)
 * @param uname User name
 * @param aname Attach name (filesystem to attach)
 * @return 0 on success, negative error code on failure
 */
int ninep_client_attach(struct ninep_client *client, uint32_t *fid,
                        uint32_t afid, const char *uname, const char *aname);

/**
 * @brief Walk to path (Twalk/Rwalk)
 *
 * @param client Client instance
 * @param fid Starting FID
 * @param newfid Output: new FID (or same as fid for clone)
 * @param path Path to walk (e.g., "dir/subdir/file")
 * @return 0 on success, negative error code on failure
 */
int ninep_client_walk(struct ninep_client *client, uint32_t fid,
                      uint32_t *newfid, const char *path);

/**
 * @brief Open file (Topen/Ropen)
 *
 * @param client Client instance
 * @param fid FID to open
 * @param mode Open mode (NINEP_OREAD, NINEP_OWRITE, etc.)
 * @return 0 on success, negative error code on failure
 */
int ninep_client_open(struct ninep_client *client, uint32_t fid, uint8_t mode);

/**
 * @brief Read from file (Tread/Rread)
 *
 * @param client Client instance
 * @param fid FID to read from
 * @param offset Byte offset
 * @param buf Output buffer
 * @param count Bytes to read
 * @return Number of bytes read, or negative error code
 */
int ninep_client_read(struct ninep_client *client, uint32_t fid,
                      uint64_t offset, uint8_t *buf, uint32_t count);

/**
 * @brief Write to file (Twrite/Rwrite)
 *
 * @param client Client instance
 * @param fid FID to write to
 * @param offset Byte offset
 * @param buf Data to write
 * @param count Bytes to write
 * @return Number of bytes written, or negative error code
 */
int ninep_client_write(struct ninep_client *client, uint32_t fid,
                       uint64_t offset, const uint8_t *buf, uint32_t count);

/**
 * @brief Get file stat (Tstat/Rstat)
 *
 * @param client Client instance
 * @param fid FID to stat
 * @param stat Output stat structure
 * @return 0 on success, negative error code on failure
 */
int ninep_client_stat(struct ninep_client *client, uint32_t fid,
                      struct ninep_stat *stat);

/**
 * @brief Create file (Tcreate/Rcreate)
 *
 * @param client Client instance
 * @param fid FID of parent directory
 * @param name File name
 * @param perm Permissions (use NINEP_DMDIR for directories)
 * @param mode Open mode
 * @return 0 on success, negative error code on failure
 */
int ninep_client_create(struct ninep_client *client, uint32_t fid,
                        const char *name, uint32_t perm, uint8_t mode);

/**
 * @brief Change a file's stat (Twstat/Rwstat)
 *
 * Start from ninep_stat_dontchange() and set what is to change: a name
 * renames the file within its directory, a length truncates it.  A
 * server takes all the changes or none.
 *
 * @param client Client instance
 * @param fid FID of the file
 * @param stat The changes
 * @return 0 on success, negative error code on failure (the server's
 *         reason in ninep_client_last_ename())
 */
int ninep_client_wstat(struct ninep_client *client, uint32_t fid,
                       const struct ninep_stat *stat);

/**
 * @brief Remove file (Tremove/Rremove)
 *
 * @param client Client instance
 * @param fid FID to remove
 * @return 0 on success, negative error code on failure
 */
int ninep_client_remove(struct ninep_client *client, uint32_t fid);

/**
 * @brief Clunk FID (Tclunk/Rclunk)
 *
 * @param client Client instance
 * @param fid FID to clunk (close)
 * @return 0 on success, negative error code on failure
 */
int ninep_client_clunk(struct ninep_client *client, uint32_t fid);

/**
 * @brief Set max retries on timeout
 *
 * When a request times out, the client re-sends the same T-message
 * up to max_retries additional times.  Useful for unreliable transports
 * like LoRa.  Default is 0 (no retry).
 *
 * @param client Client instance
 * @param retries Max retry count (0 = no retry)
 */
static inline void ninep_client_set_retries(struct ninep_client *client,
					    uint8_t retries)
{
	client->max_retries = retries;
}

/**
 * @brief Allocate a new FID
 *
 * @param client Client instance
 * @param fid Output: allocated FID
 * @return 0 on success, negative error code on failure
 */
int ninep_client_alloc_fid(struct ninep_client *client, uint32_t *fid);

/**
 * @brief Free a FID
 *
 * @param client Client instance
 * @param fid FID to free
 */
void ninep_client_free_fid(struct ninep_client *client, uint32_t fid);

/**
 * @brief Dump fid and tag usage to log (diagnostic)
 */
void ninep_client_dump_fids(struct ninep_client *client);

/**
 * @brief Get the ename string from the most recent server Rerror
 *
 * The 9P client maps well-known enames (e.g. "permission denied" → -EACCES,
 * "not found" → -ENOENT) to specific errnos so callers can branch on the
 * error type. For UX where the user needs to see the server's actual
 * message ("guest connect budget exhausted" etc.), this accessor returns
 * the raw ename captured from the last Rerror.
 *
 * Valid immediately after a failed op. Subsequent ops will overwrite. The
 * string is empty after a successful op or if the client has never seen an
 * Rerror.
 *
 * Not thread-safe across concurrent callers on the same client: if two
 * threads issue requests in parallel and both fail, only the second
 * thread's ename is visible. Most clients are single-threaded; for the
 * multi-threaded case, pair the ename read with the same lock you use to
 * serialize requests.
 *
 * @param client Client instance
 * @param buf    Output buffer (NUL-terminated on return)
 * @param size   Size of output buffer
 * @return Number of characters written (excluding NUL), or 0 if empty
 */
size_t ninep_client_last_ename(struct ninep_client *client, char *buf,
                                size_t size);

/**
 * @brief Fid / tag pool statistics
 *
 * Snapshot the per-client fid and tag counts so callers (e.g.,
 * /dev/stats/9p) can surface them.  Any out-parameter may be NULL.
 */
struct ninep_client_stats {
	uint32_t fids_used;
	uint32_t fids_max;
	uint32_t tags_used;
	uint32_t tags_max;
	/* Round trips: requests sent, microseconds from send to reply
	 * (sum, last, worst), and replies that never came. */
	uint32_t requests;
	uint32_t total_us;
	uint32_t last_us;
	uint32_t max_us;
	uint32_t timeouts;
};
void ninep_client_get_stats(struct ninep_client *client,
			    struct ninep_client_stats *out);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_9P_CLIENT_H_ */

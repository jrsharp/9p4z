/*
 * Copyright (c) 2025 9p4z Contributors
 * SPDX-License-Identifier: MIT
 */

#ifndef ZEPHYR_INCLUDE_9P_MESSAGE_H_
#define ZEPHYR_INCLUDE_9P_MESSAGE_H_

#include <zephyr/9p/protocol.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup ninep_message 9P Message Builders
 * @ingroup ninep
 * @{
 */

/**
 * @brief Build a Tversion message
 *
 * @param buf Output buffer
 * @param buf_len Buffer length
 * @param tag Message tag (should be NINEP_NOTAG for Tversion)
 * @param msize Maximum message size
 * @param version Protocol version string (e.g., "9P2000")
 * @param version_len Version string length
 * @return Number of bytes written, or negative error code
 */
int ninep_build_tversion(uint8_t *buf, size_t buf_len, uint16_t tag,
                         uint32_t msize, const char *version, uint16_t version_len);

/**
 * @brief Build an Rversion message
 *
 * @param buf Output buffer
 * @param buf_len Buffer length
 * @param tag Message tag (should be NINEP_NOTAG for Rversion)
 * @param msize Maximum message size
 * @param version Protocol version string
 * @param version_len Version string length
 * @return Number of bytes written, or negative error code
 */
int ninep_build_rversion(uint8_t *buf, size_t buf_len, uint16_t tag,
                         uint32_t msize, const char *version, uint16_t version_len);

/**
 * @brief Build a Tauth message
 *
 * @param buf Output buffer
 * @param buf_len Buffer length
 * @param tag Message tag
 * @param afid Auth file identifier to establish
 * @param uname User name (typically CGA hex string)
 * @param uname_len User name length
 * @param aname Attach name (filesystem/tree to attach to)
 * @param aname_len Attach name length
 * @return Number of bytes written, or negative error code
 */
int ninep_build_tauth(uint8_t *buf, size_t buf_len, uint16_t tag,
                      uint32_t afid,
                      const char *uname, uint16_t uname_len,
                      const char *aname, uint16_t aname_len);

/**
 * @brief Build a Tattach message
 *
 * @param buf Output buffer
 * @param buf_len Buffer length
 * @param tag Message tag
 * @param fid File identifier to establish
 * @param afid Authentication fid (NINEP_NOFID if no auth)
 * @param uname User name
 * @param uname_len User name length
 * @param aname Attach name (filesystem/tree to attach to)
 * @param aname_len Attach name length
 * @return Number of bytes written, or negative error code
 */
int ninep_build_tattach(uint8_t *buf, size_t buf_len, uint16_t tag,
                        uint32_t fid, uint32_t afid,
                        const char *uname, uint16_t uname_len,
                        const char *aname, uint16_t aname_len);

/**
 * @brief Build an Rattach message
 *
 * @param buf Output buffer
 * @param buf_len Buffer length
 * @param tag Message tag
 * @param qid Qid of the root
 * @return Number of bytes written, or negative error code
 */
int ninep_build_rattach(uint8_t *buf, size_t buf_len, uint16_t tag,
                        const struct ninep_qid *qid);

/**
 * @brief Build an Rauth message
 *
 * @param buf Output buffer
 * @param buf_len Buffer length
 * @param tag Message tag
 * @param qid Qid of the auth file
 * @return Number of bytes written, or negative error code
 */
int ninep_build_rauth(uint8_t *buf, size_t buf_len, uint16_t tag,
                      const struct ninep_qid *qid);

/**
 * @brief Build a Twalk message
 *
 * @param buf Output buffer
 * @param buf_len Buffer length
 * @param tag Message tag
 * @param fid Current fid
 * @param newfid New fid to create
 * @param nwname Number of path elements
 * @param wnames Array of path element strings
 * @param wname_lens Array of path element lengths
 * @return Number of bytes written, or negative error code
 */
int ninep_build_twalk(uint8_t *buf, size_t buf_len, uint16_t tag,
                      uint32_t fid, uint32_t newfid,
                      uint16_t nwname, const char **wnames, const uint16_t *wname_lens);

/**
 * @brief Build an Rwalk message
 *
 * @param buf Output buffer
 * @param buf_len Buffer length
 * @param tag Message tag
 * @param nwqid Number of qids
 * @param wqids Array of qids
 * @return Number of bytes written, or negative error code
 */
int ninep_build_rwalk(uint8_t *buf, size_t buf_len, uint16_t tag,
                      uint16_t nwqid, const struct ninep_qid *wqids);

/**
 * @brief Build a Topen message
 *
 * @param buf Output buffer
 * @param buf_len Buffer length
 * @param tag Message tag
 * @param fid File identifier
 * @param mode Open mode (NINEP_OREAD, NINEP_OWRITE, etc.)
 * @return Number of bytes written, or negative error code
 */
int ninep_build_topen(uint8_t *buf, size_t buf_len, uint16_t tag,
                      uint32_t fid, uint8_t mode);

/**
 * @brief Build an Ropen message
 *
 * @param buf Output buffer
 * @param buf_len Buffer length
 * @param tag Message tag
 * @param qid File qid
 * @param iounit I/O unit (0 for default)
 * @return Number of bytes written, or negative error code
 */
int ninep_build_ropen(uint8_t *buf, size_t buf_len, uint16_t tag,
                      const struct ninep_qid *qid, uint32_t iounit);

/**
 * @brief Build a Tclunk message
 *
 * @param buf Output buffer
 * @param buf_len Buffer length
 * @param tag Message tag
 * @param fid File identifier to clunk
 * @return Number of bytes written, or negative error code
 */
int ninep_build_tclunk(uint8_t *buf, size_t buf_len, uint16_t tag, uint32_t fid);

/**
 * @brief Build a Tflush message (cancel a pending request)
 *
 * @param oldtag  Tag of the in-flight request to cancel
 * @return Number of bytes written, or negative error code
 */
int ninep_build_tflush(uint8_t *buf, size_t buf_len, uint16_t tag,
		       uint16_t oldtag);

/**
 * @brief Build an Rclunk message
 *
 * @param buf Output buffer
 * @param buf_len Buffer length
 * @param tag Message tag
 * @return Number of bytes written, or negative error code
 */
int ninep_build_rclunk(uint8_t *buf, size_t buf_len, uint16_t tag);

/**
 * @brief Build a Tread message
 *
 * @param buf Output buffer
 * @param buf_len Buffer length
 * @param tag Message tag
 * @param fid File identifier
 * @param offset Byte offset to read from
 * @param count Number of bytes to read
 * @return Number of bytes written, or negative error code
 */
int ninep_build_tread(uint8_t *buf, size_t buf_len, uint16_t tag,
                      uint32_t fid, uint64_t offset, uint32_t count);

/**
 * @brief Build a Tstat message
 *
 * @param buf Output buffer
 * @param buf_len Buffer length
 * @param tag Message tag
 * @param fid File identifier
 * @return Number of bytes written, or negative error code
 */
int ninep_build_tstat(uint8_t *buf, size_t buf_len, uint16_t tag, uint32_t fid);

/**
 * @brief Build an Rstat message
 *
 * @param buf Output buffer
 * @param buf_len Buffer length
 * @param tag Message tag
 * @param stat Stat data
 * @param stat_len Stat data length
 * @return Number of bytes written, or negative error code
 */
int ninep_build_rstat(uint8_t *buf, size_t buf_len, uint16_t tag,
                      const uint8_t *stat, uint16_t stat_len);

/**
 * @brief Build a Twrite message
 *
 * @param buf Output buffer
 * @param buf_len Buffer length
 * @param tag Message tag
 * @param fid File identifier
 * @param offset Offset in file to write at
 * @param count Number of bytes to write
 * @param data Data to write
 * @return Number of bytes written, or negative error code
 */
int ninep_build_twrite(uint8_t *buf, size_t buf_len, uint16_t tag,
                       uint32_t fid, uint64_t offset, uint32_t count,
                       const uint8_t *data);

/**
 * @brief Build a Tcreate message
 *
 * @param buf Output buffer
 * @param buf_len Buffer length
 * @param tag Message tag
 * @param fid File identifier of directory
 * @param name Name of file to create
 * @param name_len Length of name
 * @param perm Permissions (use DMDIR for directories)
 * @param mode Open mode
 * @return Number of bytes written, or negative error code
 */
int ninep_build_tcreate(uint8_t *buf, size_t buf_len, uint16_t tag,
                        uint32_t fid, const char *name, uint16_t name_len,
                        uint32_t perm, uint8_t mode);

/**
 * @brief Build a Tremove message
 *
 * @param buf Output buffer
 * @param buf_len Buffer length
 * @param tag Message tag
 * @param fid File identifier to remove
 * @return Number of bytes written, or negative error code
 */
int ninep_build_tremove(uint8_t *buf, size_t buf_len, uint16_t tag, uint32_t fid);

/**
 * @brief Set every field of a stat to "don't change" for a Twstat
 *
 * In a Twstat a field of all ones (and an empty string) leaves that part
 * of the file as it is.  Set this, then the fields to change: the name
 * alone renames, the length alone truncates.
 *
 * @param stat The stat to fill in
 */
void ninep_stat_dontchange(struct ninep_stat *stat);

/**
 * @brief Build a Twstat message
 *
 * @param buf Output buffer
 * @param buf_len Buffer length
 * @param tag Message tag
 * @param fid File identifier whose file changes
 * @param stat What to change (see ninep_stat_dontchange); NULL strings
 *             are sent empty
 * @return Number of bytes written, or negative error code
 */
int ninep_build_twstat(uint8_t *buf, size_t buf_len, uint16_t tag, uint32_t fid,
                       const struct ninep_stat *stat);

/**
 * @brief Build an Rflush message
 *
 * @param buf Output buffer
 * @param buf_len Buffer length
 * @param tag Message tag
 * @return Number of bytes written, or negative error code
 */
int ninep_build_rflush(uint8_t *buf, size_t buf_len, uint16_t tag);

/**
 * @brief Build an Rcreate message
 *
 * @param buf Output buffer
 * @param buf_len Buffer length
 * @param tag Message tag
 * @param qid QID of created file
 * @param iounit I/O unit size
 * @return Number of bytes written, or negative error code
 */
int ninep_build_rcreate(uint8_t *buf, size_t buf_len, uint16_t tag,
                        const struct ninep_qid *qid, uint32_t iounit);

/**
 * @brief Build an Rwrite message
 *
 * @param buf Output buffer
 * @param buf_len Buffer length
 * @param tag Message tag
 * @param count Number of bytes written
 * @return Number of bytes written, or negative error code
 */
int ninep_build_rwrite(uint8_t *buf, size_t buf_len, uint16_t tag, uint32_t count);

/**
 * @brief Build an Rread message header
 *
 * Builds the Rread header around data already present in the buffer at offset 11.
 * The data must be written to buf+11 before calling this function.
 *
 * @param buf Output buffer (data should already be at offset 11)
 * @param buf_len Buffer length
 * @param tag Message tag
 * @param count Number of data bytes (already in buffer at offset 11)
 * @return Total message size, or negative error code
 */
int ninep_build_rread(uint8_t *buf, size_t buf_len, uint16_t tag, uint32_t count);

/**
 * @brief Build an Rremove message
 *
 * @param buf Output buffer
 * @param buf_len Buffer length
 * @param tag Message tag
 * @return Number of bytes written, or negative error code
 */
int ninep_build_rremove(uint8_t *buf, size_t buf_len, uint16_t tag);

/**
 * @brief Build an Rwstat message
 *
 * @param buf Output buffer
 * @param buf_len Buffer length
 * @param tag Message tag
 * @return Number of bytes written, or negative error code
 */
int ninep_build_rwstat(uint8_t *buf, size_t buf_len, uint16_t tag);

/**
 * @brief Build an Rerror message
 *
 * @param buf Output buffer
 * @param buf_len Buffer length
 * @param tag Message tag
 * @param ename Error message string
 * @param ename_len Error message length
 * @return Number of bytes written, or negative error code
 */
int ninep_build_rerror(uint8_t *buf, size_t buf_len, uint16_t tag,
                       const char *ename, uint16_t ename_len);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_9P_MESSAGE_H_ */

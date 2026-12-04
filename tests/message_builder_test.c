/*
 * Copyright (c) 2025 9p4z Contributors
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/ztest.h>
#include <zephyr/9p/message.h>
#include <zephyr/9p/protocol.h>
#include <string.h>

static uint8_t test_buffer[CONFIG_NINEP_MAX_MESSAGE_SIZE];

static void *builder_setup(void)
{
	memset(test_buffer, 0, sizeof(test_buffer));
	return test_buffer;
}

ZTEST_SUITE(ninep_message_builder, NULL, builder_setup, NULL, NULL, NULL);

ZTEST(ninep_message_builder, test_build_tversion)
{
	int ret = ninep_build_tversion(test_buffer, sizeof(test_buffer),
	                                NINEP_NOTAG, 8192, "9P2000", 6);
	zassert_true(ret > 0, "Build failed");
	zassert_equal(ret, 19, "Wrong message size");

	/* Verify we can parse it */
	struct ninep_msg_header hdr;
	zassert_equal(ninep_parse_header(test_buffer, ret, &hdr), 0, "Parse failed");
	zassert_equal(hdr.type, NINEP_TVERSION, "Wrong type");
	zassert_equal(hdr.tag, NINEP_NOTAG, "Wrong tag");
	zassert_equal(hdr.size, 19, "Wrong size");
}

ZTEST(ninep_message_builder, test_build_rversion)
{
	int ret = ninep_build_rversion(test_buffer, sizeof(test_buffer),
	                                NINEP_NOTAG, 4096, "9P2000", 6);
	zassert_true(ret > 0, "Build failed");
	zassert_equal(ret, 19, "Wrong message size");

	struct ninep_msg_header hdr;
	ninep_parse_header(test_buffer, ret, &hdr);
	zassert_equal(hdr.type, NINEP_RVERSION, "Wrong type");
}

ZTEST(ninep_message_builder, test_build_tauth)
{
	/* Test Tauth message: afid=5, uname="0ebb4aae7486" (CGA), aname="" */
	int ret = ninep_build_tauth(test_buffer, sizeof(test_buffer),
	                            1, 5,
	                            "0ebb4aae7486", 12, "", 0);
	zassert_true(ret > 0, "Build failed");

	/* Tauth: size[4] + type[1] + tag[2] + afid[4] + uname[2+12] + aname[2+0] = 27 */
	zassert_equal(ret, 27, "Wrong message size: expected 27, got %d", ret);

	struct ninep_msg_header hdr;
	ninep_parse_header(test_buffer, ret, &hdr);
	zassert_equal(hdr.type, NINEP_TAUTH, "Wrong type");
	zassert_equal(hdr.tag, 1, "Wrong tag");

	/* Verify afid field at offset 7 */
	uint32_t afid = test_buffer[7] | (test_buffer[8] << 8) |
	                (test_buffer[9] << 16) | (test_buffer[10] << 24);
	zassert_equal(afid, 5, "Wrong afid");

	/* Verify uname length at offset 11 */
	uint16_t uname_len = test_buffer[11] | (test_buffer[12] << 8);
	zassert_equal(uname_len, 12, "Wrong uname length");
}

ZTEST(ninep_message_builder, test_build_tattach)
{
	int ret = ninep_build_tattach(test_buffer, sizeof(test_buffer),
	                               1, 0, NINEP_NOFID,
	                               "glenda", 6, "", 0);
	zassert_true(ret > 0, "Build failed");

	struct ninep_msg_header hdr;
	ninep_parse_header(test_buffer, ret, &hdr);
	zassert_equal(hdr.type, NINEP_TATTACH, "Wrong type");
	zassert_equal(hdr.tag, 1, "Wrong tag");
}

ZTEST(ninep_message_builder, test_build_rattach)
{
	struct ninep_qid qid = {
		.type = NINEP_QTDIR,
		.version = 0,
		.path = 1,
	};

	int ret = ninep_build_rattach(test_buffer, sizeof(test_buffer), 1, &qid);
	zassert_true(ret > 0, "Build failed");
	zassert_equal(ret, 20, "Wrong message size");

	struct ninep_msg_header hdr;
	ninep_parse_header(test_buffer, ret, &hdr);
	zassert_equal(hdr.type, NINEP_RATTACH, "Wrong type");
}

ZTEST(ninep_message_builder, test_build_twalk)
{
	const char *wnames[] = {"usr", "glenda"};
	const uint16_t wname_lens[] = {3, 6};

	int ret = ninep_build_twalk(test_buffer, sizeof(test_buffer),
	                             2, 1, 2, 2, wnames, wname_lens);
	zassert_true(ret > 0, "Build failed");

	struct ninep_msg_header hdr;
	ninep_parse_header(test_buffer, ret, &hdr);
	zassert_equal(hdr.type, NINEP_TWALK, "Wrong type");
	zassert_equal(hdr.tag, 2, "Wrong tag");
}

ZTEST(ninep_message_builder, test_build_rwalk)
{
	struct ninep_qid qids[] = {
		{.type = NINEP_QTDIR, .version = 0, .path = 10},
		{.type = NINEP_QTDIR, .version = 0, .path = 20},
	};

	int ret = ninep_build_rwalk(test_buffer, sizeof(test_buffer), 2, 2, qids);
	zassert_true(ret > 0, "Build failed");

	struct ninep_msg_header hdr;
	ninep_parse_header(test_buffer, ret, &hdr);
	zassert_equal(hdr.type, NINEP_RWALK, "Wrong type");
}

ZTEST(ninep_message_builder, test_build_topen)
{
	int ret = ninep_build_topen(test_buffer, sizeof(test_buffer),
	                             3, 1, NINEP_OREAD);
	zassert_true(ret > 0, "Build failed");
	zassert_equal(ret, 12, "Wrong message size");

	struct ninep_msg_header hdr;
	ninep_parse_header(test_buffer, ret, &hdr);
	zassert_equal(hdr.type, NINEP_TOPEN, "Wrong type");
}

ZTEST(ninep_message_builder, test_build_ropen)
{
	struct ninep_qid qid = {
		.type = NINEP_QTFILE,
		.version = 0,
		.path = 42,
	};

	int ret = ninep_build_ropen(test_buffer, sizeof(test_buffer), 3, &qid, 8192);
	zassert_true(ret > 0, "Build failed");
	zassert_equal(ret, 24, "Wrong message size");

	struct ninep_msg_header hdr;
	ninep_parse_header(test_buffer, ret, &hdr);
	zassert_equal(hdr.type, NINEP_ROPEN, "Wrong type");
}

ZTEST(ninep_message_builder, test_build_tclunk)
{
	int ret = ninep_build_tclunk(test_buffer, sizeof(test_buffer), 4, 1);
	zassert_true(ret > 0, "Build failed");
	zassert_equal(ret, 11, "Wrong message size");

	struct ninep_msg_header hdr;
	ninep_parse_header(test_buffer, ret, &hdr);
	zassert_equal(hdr.type, NINEP_TCLUNK, "Wrong type");
}

ZTEST(ninep_message_builder, test_build_rclunk)
{
	int ret = ninep_build_rclunk(test_buffer, sizeof(test_buffer), 4);
	zassert_true(ret > 0, "Build failed");
	zassert_equal(ret, 7, "Wrong message size");

	struct ninep_msg_header hdr;
	ninep_parse_header(test_buffer, ret, &hdr);
	zassert_equal(hdr.type, NINEP_RCLUNK, "Wrong type");
}

ZTEST(ninep_message_builder, test_build_rerror)
{
	int ret = ninep_build_rerror(test_buffer, sizeof(test_buffer),
	                              5, "file not found", 14);
	zassert_true(ret > 0, "Build failed");

	struct ninep_msg_header hdr;
	ninep_parse_header(test_buffer, ret, &hdr);
	zassert_equal(hdr.type, NINEP_RERROR, "Wrong type");
	zassert_equal(hdr.tag, 5, "Wrong tag");
}

ZTEST(ninep_message_builder, test_builder_null_checks)
{
	zassert_true(ninep_build_tversion(NULL, 100, 0, 8192, "9P2000", 6) < 0,
	             "Should fail with NULL buffer");
	zassert_true(ninep_build_rattach(test_buffer, 100, 1, NULL) < 0,
	             "Should fail with NULL qid");
	zassert_true(ninep_build_ropen(test_buffer, 100, 1, NULL, 8192) < 0,
	             "Should fail with NULL qid");
}

ZTEST(ninep_message_builder, test_builder_buffer_too_small)
{
	uint8_t small_buf[5];

	zassert_true(ninep_build_tversion(small_buf, sizeof(small_buf),
	                                   0, 8192, "9P2000", 6) < 0,
	             "Should fail with small buffer");
}

ZTEST(ninep_message_builder, test_build_twalk_max_elements)
{
	const char *wnames[NINEP_MAX_WELEM];
	uint16_t wname_lens[NINEP_MAX_WELEM];

	/* Fill with max elements */
	for (int i = 0; i < NINEP_MAX_WELEM; i++) {
		wnames[i] = "x";
		wname_lens[i] = 1;
	}

	int ret = ninep_build_twalk(test_buffer, sizeof(test_buffer),
	                             1, 1, 2, NINEP_MAX_WELEM, wnames, wname_lens);
	zassert_true(ret > 0, "Should succeed with max elements");

	/* Try with one more than max */
	ret = ninep_build_twalk(test_buffer, sizeof(test_buffer),
	                        1, 1, 2, NINEP_MAX_WELEM + 1, wnames, wname_lens);
	zassert_true(ret < 0, "Should fail with too many elements");
}

ZTEST(ninep_message_builder, test_build_tread)
{
	/* Build a Tread message */
	int ret = ninep_build_tread(test_buffer, sizeof(test_buffer),
	                             5, 10, 1024, 4096);
	zassert_true(ret > 0, "Tread build failed");
	zassert_equal(ret, 7 + 4 + 8 + 4, "Wrong message size");

	/* Parse and verify header */
	struct ninep_msg_header hdr;
	ret = ninep_parse_header(test_buffer, ret, &hdr);
	zassert_equal(ret, 0, "Header parse failed");
	zassert_equal(hdr.type, NINEP_TREAD, "Wrong message type");
	zassert_equal(hdr.tag, 5, "Wrong tag");
	zassert_equal(hdr.size, 7 + 4 + 8 + 4, "Wrong header size");

	/* Verify payload: fid[4] offset[8] count[4] */
	size_t offset = 7;
	uint32_t fid = test_buffer[offset] | (test_buffer[offset + 1] << 8) |
	               (test_buffer[offset + 2] << 16) | (test_buffer[offset + 3] << 24);
	zassert_equal(fid, 10, "Wrong fid");
	offset += 4;

	uint64_t file_offset = 0;
	for (int i = 0; i < 8; i++) {
		file_offset |= ((uint64_t)test_buffer[offset + i] << (i * 8));
	}
	zassert_equal(file_offset, 1024, "Wrong offset");
	offset += 8;

	uint32_t count = test_buffer[offset] | (test_buffer[offset + 1] << 8) |
	                 (test_buffer[offset + 2] << 16) | (test_buffer[offset + 3] << 24);
	zassert_equal(count, 4096, "Wrong count");
}

ZTEST(ninep_message_builder, test_build_tread_large_offset)
{
	/* Test with a large 64-bit offset */
	uint64_t large_offset = 0x123456789ABCDEFULL;

	int ret = ninep_build_tread(test_buffer, sizeof(test_buffer),
	                             1, 5, large_offset, 8192);
	zassert_true(ret > 0, "Tread build failed");

	/* Verify the 64-bit offset was written correctly */
	size_t offset = 7 + 4;  /* Skip header and fid */
	uint64_t parsed_offset = 0;
	for (int i = 0; i < 8; i++) {
		parsed_offset |= ((uint64_t)test_buffer[offset + i] << (i * 8));
	}
	zassert_equal(parsed_offset, large_offset, "Wrong 64-bit offset");
}

ZTEST(ninep_message_builder, test_build_tstat)
{
	/* Build a Tstat message */
	int ret = ninep_build_tstat(test_buffer, sizeof(test_buffer), 7, 15);
	zassert_true(ret > 0, "Tstat build failed");
	zassert_equal(ret, 7 + 4, "Wrong message size");

	/* Parse and verify header */
	struct ninep_msg_header hdr;
	ret = ninep_parse_header(test_buffer, ret, &hdr);
	zassert_equal(ret, 0, "Header parse failed");
	zassert_equal(hdr.type, NINEP_TSTAT, "Wrong message type");
	zassert_equal(hdr.tag, 7, "Wrong tag");
	zassert_equal(hdr.size, 7 + 4, "Wrong header size");

	/* Verify payload: fid[4] */
	size_t offset = 7;
	uint32_t fid = test_buffer[offset] | (test_buffer[offset + 1] << 8) |
	               (test_buffer[offset + 2] << 16) | (test_buffer[offset + 3] << 24);
	zassert_equal(fid, 15, "Wrong fid");
}

ZTEST(ninep_message_builder, test_build_twstat_rename)
{
	struct ninep_stat st;

	ninep_stat_dontchange(&st);
	st.name = "new.txt";

	int ret = ninep_build_twstat(test_buffer, sizeof(test_buffer), 9, 21, &st);
	/* header 7, fid 4, n 2, stat 2+41+7+3*2 */
	size_t stat_size = 2 + 4 + 13 + 4 + 4 + 4 + 8 + (2 + 7) + 3 * 2;
	zassert_equal(ret, 7 + 4 + 2 + 2 + stat_size, "Wrong message size %d", ret);

	struct ninep_msg_header hdr;
	zassert_equal(ninep_parse_header(test_buffer, ret, &hdr), 0);
	zassert_equal(hdr.type, NINEP_TWSTAT, "Wrong message type");
	zassert_equal(hdr.tag, 9, "Wrong tag");
	zassert_equal(hdr.size, ret, "Wrong header size");

	const uint8_t *b = test_buffer;
	zassert_equal(b[7] | b[8] << 8 | b[9] << 16 | b[10] << 24, 21, "Wrong fid");
	zassert_equal(b[11] | b[12] << 8, 2 + stat_size, "Wrong n");
	zassert_equal(b[13] | b[14] << 8, stat_size, "Wrong stat size");
	/* type, dev, qid, mode, atime, mtime, length: all ones */
	for (size_t i = 15; i < 15 + 2 + 4 + 13 + 4 + 4 + 4 + 8; i++) {
		zassert_equal(b[i], 0xff, "byte %zu not \"don't change\"", i);
	}
	size_t off = 15 + 39;
	zassert_equal(b[off] | b[off + 1] << 8, 7, "Wrong name length");
	zassert_mem_equal(b + off + 2, "new.txt", 7, "Wrong name");
	off += 2 + 7;
	for (int i = 0; i < 3; i++, off += 2) {
		zassert_equal(b[off] | b[off + 1] << 8, 0, "uid/gid/muid not empty");
	}
	zassert_equal(off, ret, "Trailing bytes");
}

ZTEST(ninep_message_builder, test_build_twstat_truncate)
{
	struct ninep_stat st;

	ninep_stat_dontchange(&st);
	st.length = 0;

	int ret = ninep_build_twstat(test_buffer, sizeof(test_buffer), 1, 2, &st);
	zassert_equal(ret, 7 + 4 + 2 + 2 + 39 + 4 * 2, "Wrong message size %d", ret);
	for (int i = 0; i < 8; i++) {
		zassert_equal(test_buffer[15 + 31 + i], 0, "length not 0");
	}
	zassert_equal(ninep_build_twstat(test_buffer, 20, 1, 2, &st), -EINVAL,
		      "too small a buffer accepted");
	zassert_equal(ninep_build_twstat(test_buffer, sizeof(test_buffer), 1, 2, NULL),
		      -EINVAL, "NULL stat accepted");
}

ZTEST(ninep_message_builder, test_tread_buffer_size_validation)
{
	/* Test buffer too small */
	uint8_t small_buf[10];
	int ret = ninep_build_tread(small_buf, sizeof(small_buf), 1, 1, 0, 100);
	zassert_true(ret < 0, "Should fail with small buffer");

	/* Test null buffer */
	ret = ninep_build_tread(NULL, 100, 1, 1, 0, 100);
	zassert_true(ret < 0, "Should fail with null buffer");
}

ZTEST(ninep_message_builder, test_tstat_buffer_size_validation)
{
	/* Test buffer too small */
	uint8_t small_buf[6];
	int ret = ninep_build_tstat(small_buf, sizeof(small_buf), 1, 1);
	zassert_true(ret < 0, "Should fail with small buffer");

	/* Test null buffer */
	ret = ninep_build_tstat(NULL, 100, 1, 1);
	zassert_true(ret < 0, "Should fail with null buffer");
}

ZTEST(ninep_message_builder, test_version_negotiation_roundtrip)
{
	/* Client builds Tversion */
	int ret = ninep_build_tversion(test_buffer, sizeof(test_buffer),
	                                NINEP_NOTAG, 8192, "9P2000", 6);
	zassert_true(ret > 0, "Tversion build failed");

	uint8_t *response_buf = test_buffer + 100;  /* Use different part of buffer */

	/* Server builds Rversion */
	ret = ninep_build_rversion(response_buf, sizeof(test_buffer) - 100,
	                            NINEP_NOTAG, 4096, "9P2000", 6);
	zassert_true(ret > 0, "Rversion build failed");

	/* Verify both messages */
	struct ninep_msg_header thdr, rhdr;
	ninep_parse_header(test_buffer, 19, &thdr);
	ninep_parse_header(response_buf, 19, &rhdr);

	zassert_equal(thdr.type, NINEP_TVERSION, "Wrong Tversion type");
	zassert_equal(rhdr.type, NINEP_RVERSION, "Wrong Rversion type");
	zassert_equal(thdr.tag, NINEP_NOTAG, "Tversion should use NOTAG");
	zassert_equal(rhdr.tag, NINEP_NOTAG, "Rversion should use NOTAG");
}

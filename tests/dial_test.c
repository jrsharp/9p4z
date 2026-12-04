/*
 * Copyright (c) 2026 9p4z Contributors
 * SPDX-License-Identifier: MIT
 *
 * Dial strings: ninep_dial_parse() and ninep_dial_tcp_port().
 */

#include <zephyr/ztest.h>
#include <zephyr/9p/dial.h>
#include <errno.h>
#include <string.h>

static struct ninep_dialstr d;

ZTEST(ninep_dial, test_parse_three_fields)
{
	zassert_equal(ninep_dial_parse("tcp!bbs.example.net!9777", &d), 0);
	zassert_str_equal(d.net, "tcp");
	zassert_str_equal(d.addr, "bbs.example.net");
	zassert_str_equal(d.service, "9777");
}

ZTEST(ninep_dial, test_parse_no_service)
{
	zassert_equal(ninep_dial_parse("tcp!10.0.0.1", &d), 0);
	zassert_str_equal(d.addr, "10.0.0.1");
	zassert_str_equal(d.service, "");
}

ZTEST(ninep_dial, test_parse_l2cap_forms)
{
	zassert_equal(ninep_dial_parse("l2cap!?!0", &d), 0);
	zassert_str_equal(d.addr, "?");
	zassert_str_equal(d.service, "0");
	zassert_equal(ninep_dial_parse("l2cap!?display!0x0081", &d), 0);
	zassert_str_equal(d.addr, "?display");
	zassert_equal(ninep_dial_parse("l2cap!C0:FF:EE:00:11:22!0x0081", &d), 0);
	zassert_str_equal(d.addr, "C0:FF:EE:00:11:22");
	zassert_str_equal(d.service, "0x0081");
}

ZTEST(ninep_dial, test_parse_ipv6_and_extra_bang)
{
	/* colons are the address's own; a service may hold a '!' */
	zassert_equal(ninep_dial_parse("tcp!::1!564", &d), 0);
	zassert_str_equal(d.addr, "::1");
	zassert_equal(ninep_dial_parse("aether!a1:b2!9fs!x", &d), 0);
	zassert_str_equal(d.service, "9fs!x");
}

ZTEST(ninep_dial, test_parse_rejects)
{
	char longaddr[NINEP_DIAL_ADDR_MAX + 8];

	zassert_equal(ninep_dial_parse(NULL, &d), -EINVAL);
	zassert_equal(ninep_dial_parse("", &d), -EINVAL);
	zassert_equal(ninep_dial_parse("tcp", &d), -EINVAL, "no address");
	zassert_equal(ninep_dial_parse("!host!1", &d), -EINVAL, "no net");
	zassert_equal(ninep_dial_parse("tcp!!564", &d), -EINVAL, "empty address");
	zassert_equal(ninep_dial_parse("averyveryverylongnetname!h", &d), -EINVAL);
	memset(longaddr, 'a', sizeof(longaddr) - 1);
	longaddr[sizeof(longaddr) - 1] = '\0';
	memcpy(longaddr, "tcp!", 4);
	zassert_equal(ninep_dial_parse(longaddr, &d), -EINVAL, "address too long");
}

ZTEST(ninep_dial, test_tcp_port)
{
	uint16_t port;

	ninep_dial_parse("tcp!h!9777", &d);
	zassert_equal(ninep_dial_tcp_port(&d, &port), 0);
	zassert_equal(port, 9777);
	ninep_dial_parse("tcp!h!9fs", &d);
	zassert_equal(ninep_dial_tcp_port(&d, &port), 0);
	zassert_equal(port, 564);
	ninep_dial_parse("tcp!h", &d);
	zassert_equal(ninep_dial_tcp_port(&d, &port), 0);
	zassert_equal(port, 564);
	ninep_dial_parse("tcp!h!0x1f90", &d);
	zassert_equal(ninep_dial_tcp_port(&d, &port), 0);
	zassert_equal(port, 8080);
	ninep_dial_parse("tcp!h!http", &d);
	zassert_equal(ninep_dial_tcp_port(&d, &port), -EINVAL, "names besides 9fs");
	ninep_dial_parse("tcp!h!70000", &d);
	zassert_equal(ninep_dial_tcp_port(&d, &port), -EINVAL);
	ninep_dial_parse("tcp!h!0", &d);
	zassert_equal(ninep_dial_tcp_port(&d, &port), -EINVAL);
}

ZTEST(ninep_dial, test_dial_refuses_unknown_net)
{
	struct ninep_dial_conn conn;
	uint8_t buf[64];
	struct ninep_dial_config cfg = { .rx_buf = buf, .rx_buf_size = sizeof(buf) };

	zassert_equal(ninep_dial(&conn, "aether!a1:b2", &cfg), -EPROTONOSUPPORT);
	zassert_equal(ninep_dial(&conn, "tcp!", &cfg), -EINVAL);
}

ZTEST_SUITE(ninep_dial, NULL, NULL, NULL, NULL, NULL);

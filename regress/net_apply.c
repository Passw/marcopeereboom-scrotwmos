/*
 * Copyright (c) 2026 Marco Peereboom <marco@peereboom.us>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * Apply the client NAT/isolation ruleset in the current netns, for the
 * dataplane test (test_net_isolation.sh), for the ports whose names begin
 * with PORTS and, when named, masquerading out OIF alone; with "uplink",
 * close the uplink as a router does before it takes an address
 * (net_nat_uplink_close); with "dns", send the ports' DNS to ADDR out OIF,
 * or to none with 0 (net_nat_dns).
 *
 * usage: net_apply PORTS [OIF] | net_apply uplink PORTS |
 *     net_apply dns PORTS OIF ADDR
 */

#include "lib/libsession/net_nat.h"

#include <arpa/inet.h>

#include <string.h>

int
main(int argc, char *argv[])
{
	struct in_addr	in;

	if (argc == 5 && strcmp(argv[1], "dns") == 0) {
		if (strcmp(argv[4], "0") == 0)
			in.s_addr = 0;
		else if (inet_pton(AF_INET, argv[4], &in) != 1)
			return (2);
		return (net_nat_dns(argv[2], argv[3], ntohl(in.s_addr)) == 0 ?
		    0 : 1);
	}
	if (argc == 3 && strcmp(argv[1], "uplink") == 0)
		return (net_nat_uplink_close(argv[2]) == 0 ? 0 : 1);
	/* The lease's rules as a router sets them: out OIF, or any device. */
	if (argc == 2 || argc == 3)
		return (net_nat_ensure(argv[1], argc == 3 ? argv[2] : NULL) ==
		    0 && net_nat_lease(argv[1], argc == 3 ? argv[2] : NULL, 0,
		    0, 0, 0) == 0 ? 0 : 1);
	return (2);
}

/*
 * seatd wire protocol constants.
 *
 * Vendored from seatd 0.9.1 (include/protocol.h), which ships as no
 * installed header.  wlroots reaches its session only through
 * libseat, and libseat reaches a seat provider only over this
 * protocol, so a monitor that wants to BE the seat has to speak it.
 * Pinned to a version deliberately: if libseat changes the wire, the
 * change is visible here as a diff rather than as a runtime mystery.
 *
 * Copyright 2020 Kenny Levinsen
 *
 * Permission is hereby granted, free of charge, to any person
 * obtaining a copy of this software and associated documentation
 * files (the "Software"), to deal in the Software without
 * restriction, including without limitation the rights to use, copy,
 * modify, merge, publish, distribute, sublicense, and/or sell copies
 * of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT
 * HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

#ifndef LIBSESSION_SEAT_PROTO_H
#define LIBSESSION_SEAT_PROTO_H

#include <stdint.h>

#define SEAT_MAX_PATH_LEN	256
#define SEAT_MAX_SEAT_LEN	64
#define SEAT_MAX_SEAT_DEVICES	128
#define SEAT_MAX_SESSION_LEN	64

#define SEAT_CLIENT_EVENT(op)	(op)
#define SEAT_SERVER_EVENT(op)	((op) + (1 << 15))

#define SEAT_CLIENT_OPEN_SEAT		SEAT_CLIENT_EVENT(1)
#define SEAT_CLIENT_CLOSE_SEAT		SEAT_CLIENT_EVENT(2)
#define SEAT_CLIENT_OPEN_DEVICE		SEAT_CLIENT_EVENT(3)
#define SEAT_CLIENT_CLOSE_DEVICE	SEAT_CLIENT_EVENT(4)
#define SEAT_CLIENT_DISABLE_SEAT	SEAT_CLIENT_EVENT(5)
#define SEAT_CLIENT_SWITCH_SESSION	SEAT_CLIENT_EVENT(6)
#define SEAT_CLIENT_PING		SEAT_CLIENT_EVENT(7)

#define SEAT_SERVER_SEAT_OPENED		SEAT_SERVER_EVENT(1)
#define SEAT_SERVER_SEAT_CLOSED		SEAT_SERVER_EVENT(2)
#define SEAT_SERVER_DEVICE_OPENED	SEAT_SERVER_EVENT(3)
#define SEAT_SERVER_DEVICE_CLOSED	SEAT_SERVER_EVENT(4)
#define SEAT_SERVER_DISABLE_SEAT	SEAT_SERVER_EVENT(5)
#define SEAT_SERVER_ENABLE_SEAT		SEAT_SERVER_EVENT(6)
#define SEAT_SERVER_PONG		SEAT_SERVER_EVENT(7)
#define SEAT_SERVER_SESSION_SWITCHED	SEAT_SERVER_EVENT(8)
#define SEAT_SERVER_SEAT_DISABLED	SEAT_SERVER_EVENT(9)
#define SEAT_SERVER_ERROR		SEAT_SERVER_EVENT(0x7FFF)

struct seat_proto_header {
	uint16_t	opcode;
	uint16_t	size;
};

/* Followed by a NUL-terminated path, path_len bytes. */
struct seat_proto_open_device {
	uint16_t	path_len;
};

struct seat_proto_close_device {
	int		device_id;
};

struct seat_proto_switch_session {
	int		session;
};

/* Followed by a NUL-terminated seat name, seat_name_len bytes. */
struct seat_proto_seat_opened {
	uint16_t	seat_name_len;
};

/* One fd arrives in the ancillary data. */
struct seat_proto_device_opened {
	int		device_id;
};

struct seat_proto_error {
	int		error_code;
};

#endif /* LIBSESSION_SEAT_PROTO_H */

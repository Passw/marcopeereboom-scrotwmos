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
 * test_bus_msg — unit tests for bus message validation and helpers.
 *
 * Exit 0 on success, non-zero on failure.  Prints one line per test.
 */

#include "lib/libbus/bus_msg.h"
#include "lib/libsession/vfio_place.h"	/* VFIO_SLOT, VFIO_FN_MAX */
#include "tally.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "lib/libcompat/strl.h"

/* Whether only the net VM, or only dev.vm, sends t (bus_msg_vm_only). */
#define net_only(t)	(bus_msg_vm_only(t) == BUS_VM_NET)
#define dev_only(t)	(bus_msg_vm_only(t) == BUS_VM_DEV)


/* --- payload_len tests --------------------------------------------------- */

static void
test_payload_len_known(void)
{
	int	valid;

	tally_check(bus_msg_payload_len(BUS_MSG_HELLO, NULL) ==
	    sizeof(struct bus_hello),
	    "payload_len HELLO");
	tally_check(bus_msg_payload_len(BUS_MSG_HELLO_ACK, NULL) ==
	    sizeof(struct bus_hello_ack),
	    "payload_len HELLO_ACK");

	valid = -1;
	tally_check(bus_msg_payload_len(BUS_MSG_PING, &valid) == 0 &&
	    valid == 1,
	    "payload_len PING (valid)");
	tally_check(bus_msg_payload_len(BUS_MSG_PONG, NULL) == 0,
	    "payload_len PONG");
	tally_check(bus_msg_payload_len(BUS_MSG_SHUTDOWN, NULL) == 0,
	    "payload_len SHUTDOWN");
	tally_check(bus_msg_payload_len(BUS_MSG_SURFACE_CREATE, NULL) ==
	    sizeof(struct bus_surface_create),
	    "payload_len SURFACE_CREATE");
	tally_check(bus_msg_payload_len(BUS_MSG_SURFACE_DAMAGE, NULL) ==
	    sizeof(struct bus_surface_damage),
	    "payload_len SURFACE_DAMAGE");
	tally_check(bus_msg_payload_len(BUS_MSG_SURFACE_RESIZE, NULL) ==
	    sizeof(struct bus_surface_resize),
	    "payload_len SURFACE_RESIZE");
	tally_check(bus_msg_payload_len(BUS_MSG_SURFACE_DESTROY, NULL) ==
	    sizeof(struct bus_surface_destroy),
	    "payload_len SURFACE_DESTROY");
	tally_check(bus_msg_payload_len(BUS_MSG_SURFACE_CLOSE, NULL) ==
	    sizeof(struct bus_surface_close),
	    "payload_len SURFACE_CLOSE");
	tally_check(bus_msg_payload_len(BUS_MSG_KEY, NULL) ==
	    sizeof(struct bus_key),
	    "payload_len KEY");
	tally_check(bus_msg_payload_len(BUS_MSG_POINTER, NULL) ==
	    sizeof(struct bus_pointer),
	    "payload_len POINTER");
	tally_check(bus_msg_payload_len(BUS_MSG_ENTER, NULL) ==
	    sizeof(struct bus_enter_leave),
	    "payload_len ENTER");
	tally_check(bus_msg_payload_len(BUS_MSG_LEAVE, NULL) ==
	    sizeof(struct bus_enter_leave),
	    "payload_len LEAVE");
	tally_check(bus_msg_payload_len(BUS_MSG_SCROLL, NULL) ==
	    sizeof(struct bus_scroll),
	    "payload_len SCROLL");
	tally_check(bus_msg_payload_len(BUS_MSG_SURFACE_CONFIGURE, NULL) ==
	    sizeof(struct bus_surface_configure),
	    "payload_len SURFACE_CONFIGURE");
	tally_check(bus_msg_payload_len(BUS_MSG_SPAWN, NULL) ==
	    sizeof(struct bus_spawn),
	    "payload_len SPAWN");
}

static void
test_payload_len_clipboard(void)
{
	tally_check(bus_msg_payload_len(BUS_MSG_CLIP_SYNC, NULL) ==
	    sizeof(struct bus_clip_sync),
	    "payload_len CLIP_SYNC");
	tally_check(bus_msg_payload_len(BUS_MSG_SHM_CREATE, NULL) ==
	    sizeof(struct bus_shm_create),
	    "payload_len SHM_CREATE");
	tally_check(bus_msg_payload_len(BUS_MSG_SHM_DESTROY, NULL) ==
	    sizeof(struct bus_shm_destroy),
	    "payload_len SHM_DESTROY");
}

static void
test_payload_len_unknown(void)
{
	int	valid;

	valid = -1;
	tally_check(bus_msg_payload_len(0, &valid) == 0 && valid == 0,
	    "payload_len unknown type 0");
	valid = -1;
	tally_check(bus_msg_payload_len(0xDEAD, &valid) == 0 && valid == 0,
	    "payload_len unknown type 0xDEAD");
	valid = -1;
	tally_check(bus_msg_payload_len(UINT64_MAX, &valid) == 0 && valid == 0,
	    "payload_len unknown type UINT64_MAX");
	tally_check(bus_msg_payload_len(0xDEAD, NULL) == 0,
	    "payload_len unknown type, no valid out");
}

/* --- type_name tests ----------------------------------------------------- */

static void
test_type_name(void)
{
	tally_check(strcmp(bus_msg_type_name(BUS_MSG_HELLO), "HELLO") == 0,
	    "type_name HELLO");
	tally_check(strcmp(bus_msg_type_name(BUS_MSG_SURFACE_DAMAGE),
	    "SURFACE_DAMAGE") == 0,
	    "type_name SURFACE_DAMAGE");
	tally_check(strcmp(bus_msg_type_name(BUS_MSG_CLIP_SYNC),
	    "CLIP_SYNC") == 0,
	    "type_name CLIP_SYNC");
	tally_check(strcmp(bus_msg_type_name(BUS_MSG_SHM_CREATE),
	    "SHM_CREATE") == 0,
	    "type_name SHM_CREATE");
	tally_check(strcmp(bus_msg_type_name(BUS_MSG_SHM_DESTROY),
	    "SHM_DESTROY") == 0,
	    "type_name SHM_DESTROY");
	tally_check(strcmp(bus_msg_type_name(BUS_MSG_SURFACE_CLOSE),
	    "SURFACE_CLOSE") == 0,
	    "type_name SURFACE_CLOSE");
	tally_check(strcmp(bus_msg_type_name(BUS_MSG_SURFACE_CONFIGURE),
	    "SURFACE_CONFIGURE") == 0,
	    "type_name SURFACE_CONFIGURE");
	tally_check(strcmp(bus_msg_type_name(BUS_MSG_SPAWN), "SPAWN") == 0,
	    "type_name SPAWN");
	tally_check(strcmp(bus_msg_type_name(0xDEAD), "UNKNOWN") == 0,
	    "type_name unknown");
}

/* --- validate tests ------------------------------------------------------ */

static void
test_validate_good(void)
{
	struct bus_hdr	hdr;

	/* Valid HELLO. */
	memset(&hdr, 0, sizeof(hdr));
	hdr.type = BUS_MSG_HELLO;
	hdr.len = sizeof(struct bus_hello);
	hdr.seq = 1;
	tally_check(bus_msg_validate(&hdr, 64 * 1024) == 0,
	    "validate valid HELLO");

	/* Valid PING (zero-length payload). */
	memset(&hdr, 0, sizeof(hdr));
	hdr.type = BUS_MSG_PING;
	hdr.len = 0;
	hdr.seq = 2;
	tally_check(bus_msg_validate(&hdr, 64 * 1024) == 0,
	    "validate valid PING");

	/* Valid SURFACE_DAMAGE. */
	memset(&hdr, 0, sizeof(hdr));
	hdr.type = BUS_MSG_SURFACE_DAMAGE;
	hdr.len = sizeof(struct bus_surface_damage);
	hdr.seq = 7;
	tally_check(bus_msg_validate(&hdr, 64 * 1024) == 0,
	    "validate valid SURFACE_DAMAGE");

	/* Valid SURFACE_CLOSE */
	memset(&hdr, 0, sizeof(hdr));
	hdr.type = BUS_MSG_SURFACE_CLOSE;
	hdr.len = sizeof(struct bus_surface_close);
	hdr.seq = 8;
	tally_check(bus_msg_validate(&hdr, 64 * 1024) == 0,
	    "validate valid SURFACE_CLOSE");

	/* Valid SURFACE_CONFIGURE. */
	memset(&hdr, 0, sizeof(hdr));
	hdr.type = BUS_MSG_SURFACE_CONFIGURE;
	hdr.len = sizeof(struct bus_surface_configure);
	hdr.seq = 9;
	tally_check(bus_msg_validate(&hdr, 64 * 1024) == 0,
	    "validate valid SURFACE_CONFIGURE");

	/* Valid SPAWN. */
	memset(&hdr, 0, sizeof(hdr));
	hdr.type = BUS_MSG_SPAWN;
	hdr.len = sizeof(struct bus_spawn);
	hdr.seq = 10;
	tally_check(bus_msg_validate(&hdr, 64 * 1024) == 0,
	    "validate valid SPAWN");
}

static void
test_validate_bad(void)
{
	struct bus_hdr	hdr;

	/* Wrong payload length. */
	memset(&hdr, 0, sizeof(hdr));
	hdr.type = BUS_MSG_HELLO;
	hdr.len = 1;	/* wrong */
	hdr.seq = 3;
	tally_check(bus_msg_validate(&hdr, 64 * 1024) == -1,
	    "validate wrong len HELLO");

	/* Zero len for a message that needs payload. */
	memset(&hdr, 0, sizeof(hdr));
	hdr.type = BUS_MSG_KEY;
	hdr.len = 0;
	hdr.seq = 4;
	tally_check(bus_msg_validate(&hdr, 64 * 1024) == -1,
	    "validate zero len KEY");

	/* Unknown type. */
	memset(&hdr, 0, sizeof(hdr));
	hdr.type = 0xDEAD;
	hdr.len = 0;
	hdr.seq = 5;
	tally_check(bus_msg_validate(&hdr, 64 * 1024) == -1,
	    "validate unknown type");

	/* Payload exceeds max_len. */
	memset(&hdr, 0, sizeof(hdr));
	hdr.type = BUS_MSG_SURFACE_DAMAGE;
	hdr.len = sizeof(struct bus_surface_damage);
	hdr.seq = 6;
	tally_check(bus_msg_validate(&hdr, 1) == -1,
	    "validate exceeds max_len");

	/* NULL header. */
	tally_check(bus_msg_validate(NULL, 64 * 1024) == -1,
	    "validate NULL hdr");

	/* Non-zero len for PING (should fail — PING has 0-len payload). */
	memset(&hdr, 0, sizeof(hdr));
	hdr.type = BUS_MSG_PING;
	hdr.len = 8;
	hdr.seq = 8;
	tally_check(bus_msg_validate(&hdr, 64 * 1024) == -1,
	    "validate PING with payload");
}

/* --- struct size / alignment sanity -------------------------------------- */

static void
test_struct_sanity(void)
{
	/* All payload fields are uint64_t, so sizes must be multiples of 8. */
	tally_check(sizeof(struct bus_hello) % 8 == 0,
	    "sizeof bus_hello aligned");
	tally_check(sizeof(struct bus_hello_ack) % 8 == 0,
	    "sizeof bus_hello_ack aligned");
	tally_check(sizeof(struct bus_surface_create) % 8 == 0,
	    "sizeof bus_surface_create aligned");
	tally_check(sizeof(struct bus_surface_damage) % 8 == 0,
	    "sizeof bus_surface_damage aligned");
	tally_check(sizeof(struct bus_surface_resize) % 8 == 0,
	    "sizeof bus_surface_resize aligned");
	tally_check(sizeof(struct bus_surface_destroy) % 8 == 0,
	    "sizeof bus_surface_destroy aligned");
	tally_check(sizeof(struct bus_key) % 8 == 0,
	    "sizeof bus_key aligned");
	tally_check(sizeof(struct bus_pointer) % 8 == 0,
	    "sizeof bus_pointer aligned");
	tally_check(sizeof(struct bus_enter_leave) % 8 == 0,
	    "sizeof bus_enter_leave aligned");
	tally_check(sizeof(struct bus_clip_sync) % 8 == 0,
	    "sizeof bus_clip_sync aligned");
	tally_check(sizeof(struct bus_shm_create) % 8 == 0,
	    "sizeof bus_shm_create aligned");
	tally_check(sizeof(struct bus_shm_destroy) % 8 == 0,
	    "sizeof bus_shm_destroy aligned");
	tally_check(sizeof(struct bus_surface_close) % 8 == 0,
	    "sizeof bus_surface_close aligned");
	tally_check(sizeof(struct bus_spawn) % 8 == 0,
	    "sizeof bus_spawn aligned");
	/* ws field + command buffer. */
	tally_check(sizeof(struct bus_spawn) ==
	    sizeof(uint64_t) + BUS_SPAWN_CMD_MAX,
	    "sizeof bus_spawn == ws + BUS_SPAWN_CMD_MAX");
	tally_check(sizeof(struct bus_surface_configure) % 8 == 0,
	    "sizeof bus_surface_configure aligned");

	/* Header is exactly 3 uint64_t. */
	tally_check(sizeof(struct bus_hdr) == 24,
	    "sizeof bus_hdr == 24");

	/* Endian magic is self-describing. */
	tally_check(BUS_ENDIAN_MAGIC == 0x0102030405060708ULL,
	    "endian magic value");
}

/* --- bus_msg union coverage ---------------------------------------------- */

static void
test_msg_union(void)
{
	struct bus_msg	msg;

	/* Verify the union + header is a flat, memset-able blob. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CREATE;
	msg.hdr.len = sizeof(msg.u.surface_create);
	msg.hdr.seq = 42;
	msg.u.surface_create.surface_id = 1;
	msg.u.surface_create.width = 1920;
	msg.u.surface_create.height = 1080;
	msg.u.surface_create.format = BUS_FMT_ARGB8888;

	tally_check(msg.hdr.type == BUS_MSG_SURFACE_CREATE,
	    "msg union type preserved");
	tally_check(msg.u.surface_create.width == 1920,
	    "msg union field preserved");
	tally_check(bus_msg_validate(&msg.hdr, 64 * 1024) == 0,
	    "msg union validates");

	/* SURFACE_CREATE with a layer surface's flags. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CREATE;
	msg.hdr.len = sizeof(msg.u.surface_create);
	msg.hdr.seq = 100;
	msg.u.surface_create.surface_id = 2;
	msg.u.surface_create.width = 1920;
	msg.u.surface_create.height = 28;
	msg.u.surface_create.format = BUS_FMT_ARGB8888;
	msg.u.surface_create.flags = BUS_CREATE_LAYER_SET(2);

	tally_check(BUS_CREATE_LAYER_OF(msg.u.surface_create.flags) == 2,
	    "msg union layer preserved");
	tally_check(bus_msg_validate(&msg.hdr, 64 * 1024) == 0,
	    "msg union layer surface validates");

	/* SURFACE_CLOSE round-trip. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CLOSE;
	msg.hdr.len = sizeof(msg.u.surface_close);
	msg.hdr.seq = 43;
	msg.u.surface_close.surface_id = 7;
	tally_check(msg.u.surface_close.surface_id == 7,
	    "msg union SURFACE_CLOSE id preserved");
	tally_check(bus_msg_validate(&msg.hdr, 64 * 1024) == 0,
	    "msg union SURFACE_CLOSE validates");

	/* SURFACE_CONFIGURE round-trip. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CONFIGURE;
	msg.hdr.len = sizeof(msg.u.surface_configure);
	msg.hdr.seq = 44;
	msg.u.surface_configure.surface_id = 3;
	msg.u.surface_configure.width = 800;
	msg.u.surface_configure.height = 600;
	msg.u.surface_configure.states = BUS_STATE_FULLSCREEN | BUS_STATE_ACTIVATED;
	tally_check(msg.u.surface_configure.surface_id == 3,
	    "msg union SURFACE_CONFIGURE id preserved");
	tally_check(msg.u.surface_configure.width == 800,
	    "msg union SURFACE_CONFIGURE width preserved");
	tally_check(msg.u.surface_configure.height == 600,
	    "msg union SURFACE_CONFIGURE height preserved");
	tally_check(msg.u.surface_configure.states ==
	    (BUS_STATE_FULLSCREEN | BUS_STATE_ACTIVATED),
	    "msg union SURFACE_CONFIGURE states preserved");
	tally_check(bus_msg_validate(&msg.hdr, 64 * 1024) == 0,
	    "msg union SURFACE_CONFIGURE validates");

	/* SPAWN round-trip. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SPAWN;
	msg.hdr.len = sizeof(msg.u.spawn);
	msg.hdr.seq = 45;
	strlcpy((char *)msg.u.spawn.cmd, "/bin/sh -c 'echo hello'",
	    sizeof(msg.u.spawn.cmd));
	tally_check(strcmp((const char *)msg.u.spawn.cmd,
	    "/bin/sh -c 'echo hello'") == 0,
	    "msg union SPAWN cmd preserved");
	tally_check(bus_msg_validate(&msg.hdr, 64 * 1024) == 0,
	    "msg union SPAWN validates");

	/* SPAWN strlcpy truncation — verify NUL at boundary. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SPAWN;
	msg.hdr.len = sizeof(msg.u.spawn);
	msg.hdr.seq = 46;
	memset(msg.u.spawn.cmd, 'A', sizeof(msg.u.spawn.cmd));
	strlcpy((char *)msg.u.spawn.cmd, "short", sizeof(msg.u.spawn.cmd));
	tally_check(((char *)msg.u.spawn.cmd)[5] == '\0',
	    "msg union SPAWN strlcpy NUL terminated");
	tally_check(((char *)msg.u.spawn.cmd)[4] == 't',
	    "msg union SPAWN strlcpy last char preserved");

	/* SPAWN strlcpy with overlong input — verify truncation. */
	{
		char	longcmd[BUS_SPAWN_CMD_MAX + 64];

		memset(longcmd, 'B', sizeof(longcmd));
		longcmd[sizeof(longcmd) - 1] = '\0';
		memset(&msg, 0, sizeof(msg));
		msg.hdr.type = BUS_MSG_SPAWN;
		msg.hdr.len = sizeof(msg.u.spawn);
		msg.hdr.seq = 47;
		strlcpy((char *)msg.u.spawn.cmd, longcmd,
		    sizeof(msg.u.spawn.cmd));
		tally_check(((char *)msg.u.spawn.cmd)[BUS_SPAWN_CMD_MAX - 1] == '\0',
		    "msg union SPAWN truncation NUL at boundary");
		tally_check(((char *)msg.u.spawn.cmd)[BUS_SPAWN_CMD_MAX - 2] == 'B',
		    "msg union SPAWN truncation preserves data");
	}
}

/* --- direction ---------------------------------------------------------- */

static void
test_direction(void)
{
	/* Every row in msg_table must be tested — it's a security table. */

	/* Control — BIDIR */
	tally_check(bus_msg_direction(BUS_MSG_HELLO) == BUS_DIR_BIDIR,
	    "direction HELLO is BIDIR");
	tally_check(bus_msg_direction(BUS_MSG_HELLO_ACK) == BUS_DIR_BIDIR,
	    "direction HELLO_ACK is BIDIR");
	tally_check(bus_msg_direction(BUS_MSG_PING) == BUS_DIR_BIDIR,
	    "direction PING is BIDIR");
	tally_check(bus_msg_direction(BUS_MSG_PONG) == BUS_DIR_BIDIR,
	    "direction PONG is BIDIR");

	/* Control — TO_SESSION */
	tally_check(bus_msg_direction(BUS_MSG_SHUTDOWN) == BUS_DIR_TO_SESSION,
	    "direction SHUTDOWN is TO_SESSION");

	/* Surface — TO_COMPOSITOR */
	tally_check(bus_msg_direction(BUS_MSG_SURFACE_CREATE) == BUS_DIR_TO_COMPOSITOR,
	    "direction SURFACE_CREATE is TO_COMPOSITOR");
	tally_check(bus_msg_direction(BUS_MSG_SURFACE_DAMAGE) == BUS_DIR_TO_COMPOSITOR,
	    "direction SURFACE_DAMAGE is TO_COMPOSITOR");
	tally_check(bus_msg_direction(BUS_MSG_SURFACE_RESIZE) == BUS_DIR_TO_COMPOSITOR,
	    "direction SURFACE_RESIZE is TO_COMPOSITOR");
	tally_check(bus_msg_direction(BUS_MSG_SURFACE_DESTROY) == BUS_DIR_TO_COMPOSITOR,
	    "direction SURFACE_DESTROY is TO_COMPOSITOR");
	tally_check(bus_msg_direction(BUS_MSG_SURFACE_CLOSE) == BUS_DIR_TO_SESSION,
	    "direction SURFACE_CLOSE is TO_SESSION");
	tally_check(bus_msg_direction(BUS_MSG_MENU) == BUS_DIR_TO_COMPOSITOR,
	    "direction MENU is TO_COMPOSITOR");

	/* Input — TO_SESSION */
	tally_check(bus_msg_direction(BUS_MSG_KEY) == BUS_DIR_TO_SESSION,
	    "direction KEY is TO_SESSION");
	tally_check(bus_msg_direction(BUS_MSG_POINTER) == BUS_DIR_TO_SESSION,
	    "direction POINTER is TO_SESSION");
	tally_check(bus_msg_direction(BUS_MSG_ENTER) == BUS_DIR_TO_SESSION,
	    "direction ENTER is TO_SESSION");
	tally_check(bus_msg_direction(BUS_MSG_LEAVE) == BUS_DIR_TO_SESSION,
	    "direction LEAVE is TO_SESSION");
	tally_check(bus_msg_direction(BUS_MSG_SCROLL) == BUS_DIR_TO_SESSION,
	    "direction SCROLL is TO_SESSION");

	/* Clipboard — TO_SESSION */
	tally_check(bus_msg_direction(BUS_MSG_CLIP_SYNC) == BUS_DIR_TO_SESSION,
	    "direction CLIP_SYNC is TO_SESSION");

	/* Surface — TO_SESSION */
	tally_check(bus_msg_direction(BUS_MSG_SURFACE_CONFIGURE) == BUS_DIR_TO_SESSION,
	    "direction SURFACE_CONFIGURE is TO_SESSION");

	/* Shared memory — TO_COMPOSITOR */
	tally_check(bus_msg_direction(BUS_MSG_SHM_CREATE) == BUS_DIR_TO_COMPOSITOR,
	    "direction SHM_CREATE is TO_COMPOSITOR");
	tally_check(bus_msg_direction(BUS_MSG_SHM_DESTROY) == BUS_DIR_TO_COMPOSITOR,
	    "direction SHM_DESTROY is TO_COMPOSITOR");

	/* Process control — TO_SESSION */
	tally_check(bus_msg_direction(BUS_MSG_SPAWN) == BUS_DIR_TO_SESSION,
	    "direction SPAWN is TO_SESSION");

	/* Unknown */
	tally_check(bus_msg_direction(0xDEAD) == 0,
	    "direction unknown type is 0");
}

/* --- semantic validators ------------------------------------------------ */

static void
test_validate_surface_create(void)
{
	struct bus_surface_create	sc;

	memset(&sc, 0, sizeof(sc));

	/* Valid. */
	sc.surface_id = 1;
	sc.width = 1920;
	sc.height = 1080;
	sc.format = BUS_FMT_ARGB8888;
	tally_check(bus_msg_validate_surface_create(&sc) == 0,
	    "validate_surface_create good");

	/* Zero width. */
	sc.width = 0;
	tally_check(bus_msg_validate_surface_create(&sc) == -1,
	    "validate_surface_create zero width");
	sc.width = 1920;

	/* Huge width. */
	sc.width = 100000;
	tally_check(bus_msg_validate_surface_create(&sc) == -1,
	    "validate_surface_create huge width");
	sc.width = 1920;

	/* Zero height. */
	sc.height = 0;
	tally_check(bus_msg_validate_surface_create(&sc) == -1,
	    "validate_surface_create zero height");
	sc.height = 1080;

	/* Bad format. */
	sc.format = 99;
	tally_check(bus_msg_validate_surface_create(&sc) == -1,
	    "validate_surface_create bad format");
	sc.format = BUS_FMT_ARGB8888;

	/* Zero surface_id. */
	sc.surface_id = 0;
	tally_check(bus_msg_validate_surface_create(&sc) == -1,
	    "validate_surface_create zero id");
	sc.surface_id = 1;

	/* Min valid dimensions (width=1, height=1). */
	sc.width = 1;
	sc.height = 1;
	tally_check(bus_msg_validate_surface_create(&sc) == 0,
	    "validate_surface_create min dims");

	/* Max valid dimensions. */
	sc.width = BUS_SURFACE_MAX_DIM;
	sc.height = BUS_SURFACE_MAX_DIM;
	tally_check(bus_msg_validate_surface_create(&sc) == 0,
	    "validate_surface_create max dims");

	/* One past max (boundary + 1). */
	sc.width = BUS_SURFACE_MAX_DIM + 1;
	sc.height = 1080;
	tally_check(bus_msg_validate_surface_create(&sc) == -1,
	    "validate_surface_create width max+1");
	sc.width = 1920;
	sc.height = BUS_SURFACE_MAX_DIM + 1;
	tally_check(bus_msg_validate_surface_create(&sc) == -1,
	    "validate_surface_create height max+1");
	sc.height = 1080;

	/* Format zero (uninitialized). */
	sc.format = 0;
	tally_check(bus_msg_validate_surface_create(&sc) == -1,
	    "validate_surface_create format zero");

	/* Second valid format. */
	sc.format = BUS_FMT_XRGB8888;
	tally_check(bus_msg_validate_surface_create(&sc) == 0,
	    "validate_surface_create XRGB8888");
	sc.format = BUS_FMT_ARGB8888;

	/* NULL pointer. */
	tally_check(bus_msg_validate_surface_create(NULL) == -1,
	    "validate_surface_create NULL");

	/* Every layer a layer surface may name is accepted, and kept. */
	sc.surface_id = 1;
	sc.width = 1920;
	sc.height = 28;
	sc.format = BUS_FMT_ARGB8888;
	for (unsigned int l = 0; l < 4; l++) {
		sc.flags = BUS_CREATE_LAYER_SET(l);
		tally_check(bus_msg_validate_surface_create(&sc) == 0,
		    "validate_surface_create layer accepted");
		tally_check(BUS_CREATE_LAYER_OF(sc.flags) == l,
		    "validate_surface_create layer round-trips");
	}

	/* No flags (regular surface). */
	sc.flags = 0;
	tally_check(bus_msg_validate_surface_create(&sc) == 0,
	    "validate_surface_create no flags");

	/*
	 * Layer bits with no layer surface name a layer nothing asked
	 * for; the compositor would index a scene tree off them.
	 */
	sc.flags = BUS_CREATE_LAYER_MASK;
	tally_check(bus_msg_validate_surface_create(&sc) == -1,
	    "validate_surface_create layer bits without the flag");
	sc.flags = 1ULL << BUS_CREATE_LAYER_SHIFT;
	tally_check(bus_msg_validate_surface_create(&sc) == -1,
	    "validate_surface_create one layer bit without the flag");

	/*
	 * Whether the surface takes the keyboard is the client's own
	 * answer, and it is legal with or without a layer: an xdg
	 * toplevel always says yes, a wallpaper says no.
	 */
	sc.flags = BUS_CREATE_KBD_SET(BUS_CREATE_KBD_EXCLUSIVE);
	tally_check(bus_msg_validate_surface_create(&sc) == 0,
	    "validate_surface_create keyboard on a toplevel");
	sc.flags = BUS_CREATE_LAYER_SET(3) |
	    BUS_CREATE_KBD_SET(BUS_CREATE_KBD_EXCLUSIVE);
	tally_check(bus_msg_validate_surface_create(&sc) == 0,
	    "validate_surface_create keyboard on a layer surface");
	tally_check(BUS_CREATE_LAYER_OF(sc.flags) == 3,
	    "the keyboard field does not disturb the layer");
	tally_check(BUS_CREATE_KBD_OF(sc.flags) == BUS_CREATE_KBD_EXCLUSIVE,
	    "the layer does not disturb the keyboard field");

	/*
	 * The wallpaper: a layer surface that takes no keyboard at all.
	 * This is the whole subject and it must validate clean, or the
	 * one surface the rule exists for never reaches the host.
	 */
	sc.flags = BUS_CREATE_LAYER_SET(0) |
	    BUS_CREATE_KBD_SET(BUS_CREATE_KBD_NONE);
	tally_check(bus_msg_validate_surface_create(&sc) == 0,
	    "validate_surface_create a layer surface that takes no keyboard");
	tally_check(BUS_CREATE_KBD_OF(sc.flags) == BUS_CREATE_KBD_NONE,
	    "a surface that takes no keyboard says so");

	sc.flags = BUS_CREATE_LAYER_SET(2) |
	    BUS_CREATE_KBD_SET(BUS_CREATE_KBD_ONDEMAND);
	tally_check(bus_msg_validate_surface_create(&sc) == 0,
	    "validate_surface_create on-demand keyboard");

	/* Three interactivity values are defined; the fourth is not. */
	sc.flags = BUS_CREATE_LAYER | BUS_CREATE_KBD_MASK;
	tally_check(bus_msg_validate_surface_create(&sc) == -1,
	    "validate_surface_create undefined interactivity");

	/* Nothing above the keyboard field is defined. */
	sc.flags = BUS_CREATE_LAYER | (1ULL << 5);
	tally_check(bus_msg_validate_surface_create(&sc) == -1,
	    "validate_surface_create undefined flag bit");
	sc.flags = 1ULL << 63;
	tally_check(bus_msg_validate_surface_create(&sc) == -1,
	    "validate_surface_create high flag bit");
}

/* --- the net VM's port records ------------------------------------------- */

#define IP(a, b, c, d)	((uint64_t)(a) << 24 | (b) << 16 | (c) << 8 | (d))

/*
 * A NET_PORT_ADD of tag and addr, bound by the wire's own maximum; the
 * validator's answer.  The switch's smaller bound has rows of its own.
 */
static int
port_add(uint64_t tag, uint64_t addr)
{
	struct bus_net_port_add	pa;

	pa.tag = tag;
	pa.addr = addr;
	pa.reach = BUS_NET_REACH_GUEST;
	return (bus_msg_validate_net_port_add(&pa, BUS_NET_TAG_MAX));
}

static int
port_del(uint64_t tag, uint64_t maxtag)
{
	struct bus_net_port_del	pd;

	pd.tag = tag;
	return (bus_msg_validate_net_port_del(&pd, maxtag));
}

static int
port_dropped(uint64_t tag, uint64_t maxtag)
{
	struct bus_net_port_dropped	pd;

	pd.tag = tag;
	return (bus_msg_validate_net_port_dropped(&pd, maxtag));
}

static int
net_time(uint64_t op, uint64_t ns)
{
	struct bus_net_time	nt;

	nt.op = op;
	nt.ns = ns;
	return (bus_msg_validate_net_time(&nt));
}

/* NET_TIME: the net VM's d, one op of two; its bounds the monitor's. */
static void
test_net_time_record(void)
{
	struct bus_hdr	hdr;
	int		valid = -1;

	tally_check(bus_msg_payload_len(BUS_MSG_NET_TIME, &valid) ==
	    2 * sizeof(uint64_t) && valid == 1,
	    "net time: two fields, op and ns");
	tally_check(strcmp(bus_msg_type_name(BUS_MSG_NET_TIME),
	    "NET_TIME") == 0,
	    "net time: the name");
	tally_check(bus_msg_direction(BUS_MSG_NET_TIME) == BUS_DIR_TO_COMPOSITOR,
	    "net time: session to compositor");
	tally_check(BUS_VERSION_MINOR >= BUS_MINOR_NET_TIME &&
	    BUS_MINOR_NET_TIME == 3,
	    "net time: minor 3, and the minor says so");
	memset(&hdr, 0, sizeof(hdr));
	hdr.type = BUS_MSG_NET_TIME;
	hdr.len = 2 * sizeof(uint64_t);
	tally_check(bus_msg_validate(&hdr, 4096) == 0, "net time: header");
	hdr.len -= 8;
	tally_check(bus_msg_validate(&hdr, 4096) == -1, "net time: short");
	hdr.len += 16;
	tally_check(bus_msg_validate(&hdr, 4096) == -1, "net time: long");
	tally_check(net_time(BUS_NET_TIME_OFFSET, 0) == 0 &&
	    net_time(BUS_NET_TIME_STEP, 0) == 0, "net time: both ops");
	tally_check(net_time(BUS_NET_TIME_OFFSET, (uint64_t)INT64_MIN) == 0 &&
	    net_time(BUS_NET_TIME_STEP, (uint64_t)INT64_MAX) == 0,
	    "net time: any ns, the int64 bounds among them");
	tally_check(net_time(0, 0) == -1 && net_time(3, 0) == -1 &&
	    net_time(UINT64_MAX, 0) == -1, "net time: no other op");
	tally_check(bus_msg_validate_net_time(NULL) == -1, "net time: NULL");
	tally_check(net_only(BUS_MSG_NET_TIME) &&
	    net_only(BUS_MSG_NET_PORT_DROPPED),
	    "net vm only: TIME and DROPPED -- a session sending one loses "
	    "its bus");
	tally_check(!net_only(BUS_MSG_NET_PORT_ADD) &&
	    !net_only(BUS_MSG_NET_PORT_DEL) &&
	    !net_only(BUS_MSG_SURFACE_CREATE) &&
	    !net_only(0), "net vm only: nothing else");
}

/*
 * dev.vm's devices: each string ended and 0 after it, USB's attributes
 * 1 to 4 lower-case hex digits, AUTH's id inside 32 bits and not 0, the
 * flags 0 or 1; USB and GONE dev.vm's alone, AUTH the compositor's.
 */
static void
test_dev_records(void)
{
	struct bus_dev_usb	u, v;
	struct bus_dev_gone	g;
	struct bus_dev_auth	a;

	memset(&u, 0, sizeof(u));
	(void)strlcpy(u.port, "1-2.3", sizeof(u.port));
	(void)strlcpy(u.attr[0], "0627", sizeof(u.attr[0]));
	(void)strlcpy(u.attr[1], "1", sizeof(u.attr[1]));
	(void)strlcpy(u.attr[2], "0111", sizeof(u.attr[2]));
	(void)strlcpy(u.attr[3], "e0", sizeof(u.attr[3]));
	(void)strlcpy(u.attr[4], "01", sizeof(u.attr[4]));
	(void)strlcpy(u.attr[5], "01", sizeof(u.attr[5]));
	(void)strlcpy(u.str[2], "QEMU USB Keyboard", sizeof(u.str[2]));
	tally_check(bus_msg_validate_dev_usb(&u) == 0, "dev usb: valid");
	v = u;
	v.authorized = 2;
	tally_check(bus_msg_validate_dev_usb(&v) == -1, "dev usb: authorized 2");
	v = u;
	(void)strlcpy(v.attr[0], "06A7", sizeof(v.attr[0]));
	tally_check(bus_msg_validate_dev_usb(&v) == -1,
	    "dev usb: upper-case hex, which sysfs never prints");
	v = u;
	(void)strlcpy(v.attr[1], "06271", sizeof(v.attr[1]));
	tally_check(bus_msg_validate_dev_usb(&v) == -1, "dev usb: 5 digits");
	v = u;
	v.attr[3][0] = '\0';
	tally_check(bus_msg_validate_dev_usb(&v) == -1,
	    "dev usb: a byte past an attribute's end");
	v = u;
	memset(v.attr[3], 0, sizeof(v.attr[3]));
	tally_check(bus_msg_validate_dev_usb(&v) == -1, "dev usb: no class");
	v = u;
	memset(v.port, 'a', sizeof(v.port));
	tally_check(bus_msg_validate_dev_usb(&v) == -1,
	    "dev usb: a port not ended");
	v = u;
	v.str[2][BUS_DEV_STR - 1] = 'x';
	tally_check(bus_msg_validate_dev_usb(&v) == -1,
	    "dev usb: a byte past a string's end");
	v = u;
	memset(v.attr[0], 0, sizeof(v.attr[0]));
	v.attr[0][0] = '0';
	(void)strlcpy(v.attr[1], "0000", sizeof(v.attr[1]));
	tally_check(bus_msg_validate_dev_usb(&v) == -1,
	    "dev usb: id 0000:0000, which no AUTH can name");
	(void)strlcpy(v.attr[1], "0001", sizeof(v.attr[1]));
	tally_check(bus_msg_validate_dev_usb(&v) == 0,
	    "dev usb: vendor 0, product 1: an id");
	tally_check(bus_msg_validate_dev_usb(NULL) == -1, "dev usb: NULL");

	memset(&g, 0, sizeof(g));
	(void)strlcpy(g.port, "1-2", sizeof(g.port));
	tally_check(bus_msg_validate_dev_gone(&g) == 0, "dev gone: valid");
	g.port[BUS_DEV_PORT - 1] = '1';
	tally_check(bus_msg_validate_dev_gone(&g) == -1,
	    "dev gone: a byte past its port");
	tally_check(bus_msg_validate_dev_gone(NULL) == -1, "dev gone: NULL");

	memset(&a, 0, sizeof(a));
	(void)strlcpy(a.port, "1-2", sizeof(a.port));
	a.id = 0x06270001;
	a.on = 1;
	tally_check(bus_msg_validate_dev_auth(&a) == 0, "dev auth: valid");
	a.on = 2;
	tally_check(bus_msg_validate_dev_auth(&a) == -1, "dev auth: on 2");
	a.on = 0;
	a.id = 0;
	tally_check(bus_msg_validate_dev_auth(&a) == -1, "dev auth: id 0");
	a.id = 1ULL << 32;
	tally_check(bus_msg_validate_dev_auth(&a) == -1,
	    "dev auth: an id above 32 bits");
	a.id = 1;
	memset(a.port, '1', sizeof(a.port));
	tally_check(bus_msg_validate_dev_auth(&a) == -1,
	    "dev auth: a port not ended");
	tally_check(bus_msg_validate_dev_auth(NULL) == -1, "dev auth: NULL");

	tally_check(dev_only(BUS_MSG_DEV_USB) &&
	    dev_only(BUS_MSG_DEV_GONE) &&
	    !dev_only(BUS_MSG_DEV_AUTH) &&
	    !dev_only(BUS_MSG_NET_TIME) &&
	    !net_only(BUS_MSG_DEV_USB),
	    "dev vm only: USB and GONE, nothing else");
	tally_check(bus_msg_direction(BUS_MSG_DEV_USB) ==
	    BUS_DIR_TO_COMPOSITOR && bus_msg_direction(BUS_MSG_DEV_GONE) ==
	    BUS_DIR_TO_COMPOSITOR && bus_msg_direction(BUS_MSG_DEV_AUTH) ==
	    BUS_DIR_TO_SESSION, "dev: USB and GONE up, AUTH down");
}

/* dev.vm's adapter: its record checked; zeros alone with no MAC. */
static void
test_dev_link(void)
{
	struct bus_dev_link	l, v;

	memset(&l, 0, sizeof(l));
	tally_check(bus_msg_validate_dev_link(&l) == 0 &&
	    bus_msg_vm_only(BUS_MSG_DEV_LINK) == BUS_VM_DEV &&
	    bus_msg_vm_only(BUS_MSG_NET_DEVVM_LINK) == 0,
	    "dev link: none, all zeros; dev.vm's alone to send");
	memcpy(l.mac, "\x02\x11\x22\x33\x44\x55", 6);
	l.carrier = 1;
	l.mbps = 2500;
	tally_check(bus_msg_validate_dev_link(&l) == 0,
	    "dev link: a MAC, carrier up, 2.5 Gbit/s");
	v = l;
	v.carrier = 2;
	tally_check(bus_msg_validate_dev_link(&v) == -1,
	    "dev link: a carrier not 0 or 1");
	v = l;
	v.mbps = BUS_DEV_LINK_MBPS + 1;
	tally_check(bus_msg_validate_dev_link(&v) == -1,
	    "dev link: a speed past its bound");
	v = l;
	v.pad[1] = 1;
	l.pad[0] = 1;
	tally_check(bus_msg_validate_dev_link(&v) == -1 &&
	    bus_msg_validate_dev_link(&l) == -1,
	    "dev link: its padding not 0");
	memset(&v, 0, sizeof(v));
	v.carrier = 1;
	l = v;
	l.carrier = 0;
	l.mbps = 100;
	tally_check(bus_msg_validate_dev_link(&v) == -1 &&
	    bus_msg_validate_dev_link(&l) == -1 &&
	    bus_msg_validate_dev_link(NULL) == -1,
	    "dev link: no MAC and a carrier or a speed; NULL");
}

/*
 * dev.vm's input: n 1 to 32, each event of n a key or button pressed or
 * released, a motion or wheel, a frame's end; past n zeros.
 */
static void
test_dev_input(void)
{
	static const struct bus_dev_event	 bad[] = {
		{ BUS_EV_SYN, 1, 0 }, { BUS_EV_SYN, 0, 1 },
		{ BUS_EV_KEY, BUS_DEV_KEY_MAX + 1, 1 }, { BUS_EV_KEY, 30, 2 },
		{ BUS_EV_KEY, 30, -1 }, { BUS_EV_REL, 3, 1 }, { 3, 0, 0 },
		{ BUS_EV_REL, BUS_REL_X, BUS_DEV_REL_MAX + 1 },
		{ BUS_EV_REL, BUS_REL_WHEEL, -BUS_DEV_REL_MAX - 1 },
	};
	static const struct bus_dev_event	 past[] = {
		{ 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 },
	};
	struct bus_dev_input	in, v;
	size_t			i;
	int			ok = 1;

	memset(&in, 0, sizeof(in));
	in.n = 7;
	in.ev[0] = (struct bus_dev_event){ BUS_EV_KEY, 30, 1 };
	in.ev[1] = (struct bus_dev_event){ BUS_EV_KEY, BUS_DEV_KEY_MAX, 0 };
	in.ev[2] = (struct bus_dev_event){ BUS_EV_REL, BUS_REL_X, -5 };
	in.ev[3] = (struct bus_dev_event){ BUS_EV_REL, BUS_REL_Y, 7 };
	in.ev[4] = (struct bus_dev_event){ BUS_EV_REL, BUS_REL_WHEEL, 1 };
	in.ev[5] = (struct bus_dev_event){ BUS_EV_REL, BUS_REL_HWHEEL, -1 };
	in.ev[6] = (struct bus_dev_event){ BUS_EV_SYN, 0, 0 };
	tally_check(bus_msg_validate_dev_input(&in) == 0,
	    "dev input: keys, motion, wheels, a frame's end");
	v = in;
	v.n = 0;
	tally_check(bus_msg_validate_dev_input(&v) == -1 &&
	    bus_msg_validate_dev_input(NULL) == -1, "dev input: none, NULL");
	v = in;
	v.n = BUS_DEV_EVENTS + 1;
	tally_check(bus_msg_validate_dev_input(&v) == -1,
	    "dev input: past its events");
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		v = in;
		v.ev[0] = bad[i];
		ok = bus_msg_validate_dev_input(&v) == -1 && ok;
	}
	tally_check(ok, "dev input: a SYN not a report, a key past the codes "
	    "or repeated, a REL not motion or a wheel or past its bound, another "
	    "type");
	for (i = 0; i < sizeof(past) / sizeof(past[0]); i++) {
		v = in;
		v.ev[BUS_DEV_EVENTS - 1] = past[i];
		ok = bus_msg_validate_dev_input(&v) == -1 && ok;
	}
	tally_check(ok, "dev input: a byte past n");
	tally_check(dev_only(BUS_MSG_DEV_INPUT) &&
	    bus_msg_direction(BUS_MSG_DEV_INPUT) == BUS_DIR_TO_COMPOSITOR,
	    "dev input: dev.vm's alone, up");
}

/*
 * NET_STATS (F5's network top): the net VM's alone; a count held has its
 * ifindex, one not held is zeros, held within the ports.
 */
static void
test_net_stats(void)
{
	static struct bus_net_stats	s;
	int				i;

	tally_check(BUS_VERSION_MINOR >= BUS_MINOR_NET_STATS &&
	    bus_msg_direction(BUS_MSG_NET_STATS) == BUS_DIR_TO_COMPOSITOR &&
	    net_only(BUS_MSG_NET_STATS) &&
	    bus_msg_payload_len(BUS_MSG_NET_STATS, NULL) == sizeof(s) &&
	    strcmp(bus_msg_type_name(BUS_MSG_NET_STATS), "NET_STATS") == 0,
	    "stats: the net VM's alone, to the compositor, its size and name");
	memset(&s, 0, sizeof(s));
	tally_check(bus_msg_validate_net_stats(NULL) == -1 &&
	    bus_msg_validate_net_stats(&s) == 0, "stats: NULL refused; none "
	    "held taken");
	s.uplink = 1;
	tally_check(bus_msg_validate_net_stats(&s) == -1,
	    "stats: the uplink with no ifindex, refused");
	s.up.ifindex = 2;
	s.up.rx_bytes = 9;
	setbit(s.held, 0);
	setbit(s.held, BUS_NET_STATS_PORTS - 1);
	s.port[0].ifindex = 3;
	s.port[BUS_NET_STATS_PORTS - 1].ifindex = 4;
	s.port[0].drops = 1;
	tally_check(bus_msg_validate_net_stats(&s) == 0,
	    "stats: the uplink, the first port and the last");
	s.uplink = 2;
	tally_check(bus_msg_validate_net_stats(&s) == -1,
	    "stats: uplink 2, refused");
	s.uplink = 0;
	tally_check(bus_msg_validate_net_stats(&s) == -1,
	    "stats: no uplink with its counts, refused");
	s.uplink = 1;
	setbit(s.held, BUS_NET_STATS_PORTS);
	tally_check(bus_msg_validate_net_stats(&s) == -1,
	    "stats: a port past the switch's, refused");
	clrbit(s.held, BUS_NET_STATS_PORTS);
	setbit(s.held, BUS_NET_STATS_HELD * NBBY - 1);
	tally_check(bus_msg_validate_net_stats(&s) == -1,
	    "stats: the last bit of held's padding, refused");
	clrbit(s.held, BUS_NET_STATS_HELD * NBBY - 1);
	s.port[1].tx_pkts = 1;
	tally_check(bus_msg_validate_net_stats(&s) == -1,
	    "stats: a port not held with a count, refused");
	s.port[1].tx_pkts = 0;
	s.port[0].ifindex = 0;
	tally_check(bus_msg_validate_net_stats(&s) == -1,
	    "stats: a port held with no ifindex, refused");
	s.port[0].ifindex = 3;

	/* Each NIC the net VM has, by its function; one not read zeros. */
	s.nnic = 2;
	s.nic[0].at = 2 << 3;
	s.nic[0].c.ifindex = 5;
	s.nic[0].c.rx_bytes = 9;
	s.nic[1].at = 2 << 3 | 1;
	tally_check(bus_msg_validate_net_stats(&s) == 0,
	    "stats: two NICs, one read, one not");
	s.nic[1].c.tx_pkts = 1;
	tally_check(bus_msg_validate_net_stats(&s) == -1,
	    "stats: a NIC with a count and no ifindex, refused");
	s.nic[1].c.tx_pkts = 0;
	s.nic[1].at = 0;
	tally_check(bus_msg_validate_net_stats(&s) == -1,
	    "stats: a NIC at 0, refused");
	s.nic[1].at = 0x100;
	tally_check(bus_msg_validate_net_stats(&s) == -1,
	    "stats: a NIC past bus 0's functions, refused");
	s.nic[1].at = s.nic[0].at;
	tally_check(bus_msg_validate_net_stats(&s) == -1,
	    "stats: one function twice, refused");
	s.nic[1].at = 0xff;
	s.nic[2].at = 3 << 3;
	tally_check(bus_msg_validate_net_stats(&s) == -1,
	    "stats: a function past nnic, refused");
	s.nic[2].at = 0;
	s.nic[2].c.ifindex = 6;
	tally_check(bus_msg_validate_net_stats(&s) == -1,
	    "stats: a count past nnic, refused");
	s.nic[2].c.ifindex = 0;
	s.nnic = BUS_NET_STATS_NICS + 1;
	tally_check(bus_msg_validate_net_stats(&s) == -1,
	    "stats: nnic past the NICs, refused");
	s.nnic = BUS_NET_STATS_NICS;
	for (i = 0; i < BUS_NET_STATS_NICS; i++)
		s.nic[i].at = (uint64_t)(VFIO_SLOT + i) << 3;
	tally_check(BUS_NET_STATS_NICS == VFIO_FN_MAX &&
	    bus_msg_validate_net_stats(&s) == 0,
	    "stats: every function the VMM takes listed, the most");
}

/* NET_UPLINK: the net VM's alone, its state one. */
static void
test_net_uplink(void)
{
	struct bus_net_uplink	u;

	tally_check(BUS_VERSION_MINOR >= BUS_MINOR_NET_UPLINK &&
	    bus_msg_direction(BUS_MSG_NET_UPLINK) == BUS_DIR_TO_COMPOSITOR &&
	    net_only(BUS_MSG_NET_UPLINK) &&
	    bus_msg_payload_len(BUS_MSG_NET_UPLINK, NULL) == sizeof(u) &&
	    strcmp(bus_msg_type_name(BUS_MSG_NET_UPLINK), "NET_UPLINK") == 0,
	    "uplink: the net VM's alone, to the compositor, its size and name");
	memset(&u, 0, sizeof(u));
	u.state = BUS_NET_UPLINK_NONE;
	tally_check(bus_msg_validate_net_uplink(&u) == 0, "uplink: no lease");
	u.addr = 1;
	tally_check(bus_msg_validate_net_uplink(&u) == -1,
	    "uplink: no lease with an address, refused");
	u.state = BUS_NET_UPLINK_LEASE;
	u.mask = 2;
	u.router = 3;
	u.ndns = 2;
	u.dns[0] = 4;
	u.dns[1] = 5;
	u.kind = BUS_NET_UPLINK_WIRED;
	tally_check(bus_msg_validate_net_uplink(&u) == 0,
	    "uplink: a lease, its address, route and two name servers");
	u.dns[2] = 6;
	tally_check(bus_msg_validate_net_uplink(&u) == -1,
	    "uplink: a name server past ndns, refused");
	u.dns[2] = 0;
	u.ndns = BUS_NET_UPLINK_DNS + 1;
	tally_check(bus_msg_validate_net_uplink(&u) == -1,
	    "uplink: more name servers than it holds, refused");
	u.ndns = 2;
	u.kind = 0;
	tally_check(bus_msg_validate_net_uplink(&u) == -1,
	    "uplink: a lease neither wired nor Wi-Fi, refused");
	u.kind = BUS_NET_UPLINK_WIFI;
	tally_check(bus_msg_validate_net_uplink(&u) == 0,
	    "uplink: a lease on Wi-Fi");
	u.serve = 4;
	tally_check(bus_msg_validate_net_uplink(&u) == 0,
	    "uplink: the clients' resolver in force said");
	u.sb_kind = BUS_NET_UPLINK_WIRED;
	u.sb_addr = 7;
	u.sb_mask = 2;
	u.sb_router = 8;
	u.at = 2 << 3;
	u.sb_at = 3 << 3;
	tally_check(bus_msg_validate_net_uplink(&u) == 0,
	    "uplink: multihome's standby lease, the other link's");
	u.sb_at = 2 << 3;
	tally_check(bus_msg_validate_net_uplink(&u) == -1,
	    "uplink: a standby on the carrying NIC, refused");
	u.sb_at = 0;
	tally_check(bus_msg_validate_net_uplink(&u) == 0,
	    "uplink: a standby on a NIC not known");
	u.sb_at = 3 << 3;
	u.sb_kind = BUS_NET_UPLINK_WIFI;
	tally_check(bus_msg_validate_net_uplink(&u) == -1,
	    "uplink: a standby on the same link, refused");
	u.sb_kind = BUS_NET_UPLINK_WIFI + 1;
	tally_check(bus_msg_validate_net_uplink(&u) == -1,
	    "uplink: a standby neither wired nor Wi-Fi, refused");
	u.sb_kind = BUS_NET_UPLINK_WIRED;
	u.sb_addr = 0;
	tally_check(bus_msg_validate_net_uplink(&u) == -1,
	    "uplink: a standby with no address, refused");
	u.sb_kind = 0;
	tally_check(bus_msg_validate_net_uplink(&u) == -1,
	    "uplink: no standby with its mask or router, refused");
	u.sb_mask = 0;
	tally_check(bus_msg_validate_net_uplink(&u) == -1,
	    "uplink: no standby with its router, refused");
	u.sb_router = 0;
	u.sb_addr = 7;
	tally_check(bus_msg_validate_net_uplink(&u) == -1,
	    "uplink: no standby with its address, refused");
	u.sb_addr = 0;
	tally_check(bus_msg_validate_net_uplink(&u) == -1,
	    "uplink: no standby with its NIC, refused");
	u.sb_at = 0;
	tally_check(bus_msg_validate_net_uplink(&u) == 0 && u.at == 2 << 3,
	    "uplink: the NIC the lease is on, its place");
	u.pad = 1;
	tally_check(bus_msg_validate_net_uplink(&u) == -1,
	    "uplink: its pad set, refused");
	u.pad = 0;
	u.addr = 0;
	tally_check(bus_msg_validate_net_uplink(&u) == -1,
	    "uplink: a lease with no address, refused");
	u.state = 0;
	tally_check(bus_msg_validate_net_uplink(&u) == -1,
	    "uplink: state 0, refused");
	u.state = BUS_NET_UPLINK_LEASE + 1;
	tally_check(bus_msg_validate_net_uplink(&u) == -1,
	    "uplink: a state past, refused");
	tally_check(bus_msg_validate_net_uplink(NULL) == -1,
	    "uplink: NULL, refused");
}

/* NET_UPLINK_MODE: the compositor's alone, to the net VM; its modes. */
static void
test_net_uplink_mode(void)
{
	struct bus_net_uplink_mode	m;

	tally_check(BUS_VERSION_MINOR >= BUS_MINOR_NET_MODE &&
	    bus_msg_direction(BUS_MSG_NET_UPLINK_MODE) == BUS_DIR_TO_SESSION &&
	    !net_only(BUS_MSG_NET_UPLINK_MODE) &&
	    bus_msg_payload_len(BUS_MSG_NET_UPLINK_MODE, NULL) == sizeof(m) &&
	    strcmp(bus_msg_type_name(BUS_MSG_NET_UPLINK_MODE),
	    "NET_UPLINK_MODE") == 0,
	    "uplink mode: to the net VM, its size and name");
	m.devvm = 1;
	for (m.mode = 0; m.mode <= BUS_NET_MODE_MAX; m.mode++)
		if (bus_msg_validate_net_uplink_mode(&m) != 0)
			break;
	tally_check(m.mode == BUS_NET_MODE_MAX + 1,
	    "uplink mode: each mode taken, dev.vm's link first");
	m.devvm = 2;
	m.mode = BUS_NET_MODE_WIRED;
	tally_check(bus_msg_validate_net_uplink_mode(&m) == -1,
	    "uplink mode: dev.vm's place not 0 or 1, refused");
	m.devvm = 0;
	m.mode = BUS_NET_MODE_MAX + 1;
	tally_check(bus_msg_validate_net_uplink_mode(&m) == -1 &&
	    bus_msg_validate_net_uplink_mode(NULL) == -1,
	    "uplink mode: past the last, NULL, refused");
	tally_check(strcmp(bus_net_mode_name(BUS_NET_MODE_WIRED),
	    "wired first") == 0 && strcmp(bus_net_mode_name(
	    BUS_NET_MODE_WIFI_ONLY), "Wi-Fi only") == 0 &&
	    strcmp(bus_net_mode_name(BUS_NET_MODE_MAX + 1), "?") == 0,
	    "uplink mode: its names; past the last, ?");
}

/*
 * The Wi-Fi records: SCAN and LINK the net VM's alone, JOIN to it; each
 * field's bounds; a byte past a length, refused.
 */
static void
test_net_wifi_records(void)
{
	struct bus_net_wifi_scan	ws;
	struct bus_net_wifi_link	wl;
	struct bus_net_wifi_join	wj;

	tally_check(BUS_VERSION_MINOR >= BUS_MINOR_NET_WIFI &&
	    bus_msg_direction(BUS_MSG_NET_WIFI_SCAN) == BUS_DIR_TO_COMPOSITOR &&
	    bus_msg_direction(BUS_MSG_NET_WIFI_LINK) == BUS_DIR_TO_COMPOSITOR &&
	    bus_msg_direction(BUS_MSG_NET_WIFI_JOIN) == BUS_DIR_TO_SESSION &&
	    net_only(BUS_MSG_NET_WIFI_SCAN) &&
	    net_only(BUS_MSG_NET_WIFI_LINK) &&
	    !net_only(BUS_MSG_NET_WIFI_JOIN),
	    "wifi: SCAN and LINK the net VM's alone, JOIN to it");

	memset(&ws, 0, sizeof(ws));
	tally_check(bus_msg_validate_net_wifi_scan(&ws) == 0,
	    "wifi scan: none found");
	ws.n = 2;
	memcpy(ws.net[0].ssid, "home", 4);
	ws.net[0].ssid_len = 4;
	ws.net[0].sec = BUS_WIFI_SEC_PSK | BUS_WIFI_SEC_SAE;
	ws.net[0].signal = -40;
	ws.net[1].sec = BUS_WIFI_SEC_OPEN;
	ws.net[1].signal = -90;
	tally_check(bus_msg_validate_net_wifi_scan(&ws) == 0,
	    "wifi scan: a named network and a hidden one");
	ws.net[0].ssid[4] = 'x';
	tally_check(bus_msg_validate_net_wifi_scan(&ws) == -1,
	    "wifi scan: a byte past the SSID, refused");
	ws.net[0].ssid[4] = 0;
	ws.net[2].sec = BUS_WIFI_SEC_OPEN;
	tally_check(bus_msg_validate_net_wifi_scan(&ws) == -1,
	    "wifi scan: a network past n, refused");
	ws.net[2].sec = 0;
	ws.net[0].signal = 1;
	tally_check(bus_msg_validate_net_wifi_scan(&ws) == -1,
	    "wifi scan: a signal above 0 dBm, refused");
	ws.net[0].signal = -40;
	ws.net[0].sec = 0x10;
	tally_check(bus_msg_validate_net_wifi_scan(&ws) == -1,
	    "wifi scan: a security not one, refused");
	ws.n = BUS_WIFI_SCAN_MAX + 1;
	tally_check(bus_msg_validate_net_wifi_scan(&ws) == -1,
	    "wifi scan: past the most, refused");

	memset(&wl, 0, sizeof(wl));
	wl.state = BUS_WIFI_LINK_OFF;
	tally_check(bus_msg_validate_net_wifi_link(&wl) == 0,
	    "wifi link: off, no network");
	wl.state = BUS_WIFI_LINK_UP;
	tally_check(bus_msg_validate_net_wifi_link(&wl) == -1,
	    "wifi link: up with no network, refused");
	memcpy(wl.net.ssid, "home", 4);
	wl.net.ssid_len = 4;
	wl.net.sec = BUS_WIFI_SEC_SAE;
	wl.net.signal = -50;
	tally_check(bus_msg_validate_net_wifi_link(&wl) == 0,
	    "wifi link: up on its network");
	wl.state = BUS_WIFI_LINK_DOWN;
	tally_check(bus_msg_validate_net_wifi_link(&wl) == -1,
	    "wifi link: the radio off with a network, refused");
	wl.state = BUS_WIFI_LINK_DOWN + 1;
	tally_check(bus_msg_validate_net_wifi_link(&wl) == -1,
	    "wifi link: a state not one, refused");
	memset(&wl, 0, sizeof(wl));
	wl.state = BUS_WIFI_LINK_DOWN;
	tally_check(bus_msg_validate_net_wifi_link(&wl) == 0,
	    "wifi link: the radio off, no network");
	memcpy(wl.net.ssid, "home", 4);
	wl.net.ssid_len = 4;
	wl.net.sec = BUS_WIFI_SEC_SAE;
	wl.net.signal = -50;

	tally_check(bus_wifi_ssid_cmp((const uint8_t *)"home\0", 5,
	    (const uint8_t *)"home\0", 5) == 0 &&
	    bus_wifi_ssid_cmp((const uint8_t *)"home", 4,
	    (const uint8_t *)"home\0", 5) < 0 &&
	    bus_wifi_ssid_cmp((const uint8_t *)"homf", 4,
	    (const uint8_t *)"home\0", 5) > 0,
	    "wifi ssid: one the same, NUL and all; a shorter its prefix first; "
	    "else byte by byte");
	memset(&wj, 0, sizeof(wj));
	tally_check(bus_msg_validate_net_wifi_join(&wj) == 0,
	    "wifi join: none, all zeros");
	wj.flags = BUS_WIFI_HIDDEN;
	tally_check(bus_msg_validate_net_wifi_join(&wj) == -1,
	    "wifi join: none with a field set, refused");
	wj.flags = BUS_WIFI_RADIO_OFF;
	tally_check(bus_msg_validate_net_wifi_join(&wj) == 0,
	    "wifi join: none, the radio off");
	wj.ssid_len = 1;
	tally_check(bus_msg_validate_net_wifi_join(&wj) == -1,
	    "wifi join: the radio off with an SSID length, refused");
	wj.flags = BUS_WIFI_HIDDEN;
	wj.kind = BUS_WIFI_JOIN_PSK;
	wj.ssid_len = 4;
	memcpy(wj.ssid, "home", 4);
	wj.key_len = BUS_WIFI_PMK_LEN;
	memset(wj.key, 0xa5, BUS_WIFI_PMK_LEN);
	tally_check(bus_msg_validate_net_wifi_join(&wj) == 0,
	    "wifi join: WPA2, its PMK, hidden");
	wj.key_len = 31;
	tally_check(bus_msg_validate_net_wifi_join(&wj) == -1,
	    "wifi join: a PMK not 32 bytes, refused");
	memset(wj.key, 0, sizeof(wj.key));
	wj.kind = BUS_WIFI_JOIN_SAE;
	wj.key_len = 8;
	memcpy(wj.key, "password", 8);
	tally_check(bus_msg_validate_net_wifi_join(&wj) == 0,
	    "wifi join: WPA3, its password");
	wj.key[3] = '\t';
	tally_check(bus_msg_validate_net_wifi_join(&wj) == -1,
	    "wifi join: a password not printable, refused");
	wj.key[3] = 's';
	wj.key[8] = 'x';
	tally_check(bus_msg_validate_net_wifi_join(&wj) == -1,
	    "wifi join: a byte past the key, refused");
	wj.key[8] = 0;
	wj.ssid_len = 0;
	tally_check(bus_msg_validate_net_wifi_join(&wj) == -1,
	    "wifi join: no SSID, refused");
	wj.ssid_len = 4;
	wj.ssid[5] = 'x';
	tally_check(bus_msg_validate_net_wifi_join(&wj) == -1,
	    "wifi join: a byte past the SSID, refused");
	wj.ssid[5] = 0;
	wj.kind = 3;
	tally_check(bus_msg_validate_net_wifi_join(&wj) == -1,
	    "wifi join: a kind not one, refused");
	wj.kind = BUS_WIFI_JOIN_SAE;
	wj.flags = BUS_WIFI_RADIO_OFF;
	tally_check(bus_msg_validate_net_wifi_join(&wj) == -1,
	    "wifi join: the radio off beside a network, refused");
	wj.flags = 0x4;
	tally_check(bus_msg_validate_net_wifi_join(&wj) == -1,
	    "wifi join: a flag not one, refused");
	ws.n = 1;
	memset(&ws.net[1], 0, sizeof(ws.net[1]));
	ws.net[0].sec = BUS_WIFI_SEC_PSK;
	tally_check(bus_msg_validate_net_wifi_scan(&ws) == 0,
	    "wifi scan: one network again");
	ws.net[0].pad[2] = 1;
	tally_check(bus_msg_validate_net_wifi_scan(&ws) == -1,
	    "wifi scan: a pad byte set, refused");
	ws.net[0].pad[2] = 0;
	ws.net[0].ssid_len = BUS_WIFI_SSID_MAX + 1;
	tally_check(bus_msg_validate_net_wifi_scan(&ws) == -1,
	    "wifi scan: an SSID past 32, refused");
	ws.net[0].ssid_len = 0;
	ws.net[0].sec = 0;
	memset(ws.net[0].ssid, 0, sizeof(ws.net[0].ssid));
	ws.net[0].signal = 0;
	tally_check(bus_msg_validate_net_wifi_scan(&ws) == -1,
	    "wifi scan: an empty network inside n, refused");
	ws.net[0].ssid_len = 1;
	ws.net[0].ssid[0] = 'a';
	tally_check(bus_msg_validate_net_wifi_scan(&ws) == -1,
	    "wifi scan: a named network with no security, refused");
	ws.net[0].sec = BUS_WIFI_SEC_OPEN;
	ws.net[0].signal = -128;
	tally_check(bus_msg_validate_net_wifi_scan(&ws) == -1,
	    "wifi scan: a signal under -127 dBm, refused");
	wl.state = 0;
	tally_check(bus_msg_validate_net_wifi_link(&wl) == -1,
	    "wifi link: state 0, refused");
	wl.state = BUS_WIFI_LINK_UP;
	wl.net.sec = 0;
	tally_check(bus_msg_validate_net_wifi_link(&wl) == -1,
	    "wifi link: its network not one, refused");
	wj.flags = 0;
	wj.ssid_len = BUS_WIFI_SSID_MAX + 1;
	tally_check(bus_msg_validate_net_wifi_join(&wj) == -1,
	    "wifi join: an SSID past 32, refused");
	wj.ssid_len = 4;
	wj.key_len = BUS_WIFI_KEY_MIN - 1;
	tally_check(bus_msg_validate_net_wifi_join(&wj) == -1,
	    "wifi join: a password under 8, refused");
	wj.key_len = BUS_WIFI_KEY_MAX + 1;
	tally_check(bus_msg_validate_net_wifi_join(&wj) == -1,
	    "wifi join: a password past 96, refused");
	wj.key_len = 8;
	wj.key[0] = 0x7f;
	tally_check(bus_msg_validate_net_wifi_join(&wj) == -1,
	    "wifi join: a password byte past ASCII, refused");
	tally_check(bus_msg_validate_net_wifi_scan(NULL) == -1 &&
	    bus_msg_validate_net_wifi_link(NULL) == -1 &&
	    bus_msg_validate_net_wifi_join(NULL) == -1, "wifi: NULL");
	explicit_bzero(&wj, sizeof(wj));
}

static void
test_net_port_records(void)
{
	struct bus_hdr	hdr;
	int		valid = -1;

	tally_check(bus_msg_payload_len(BUS_MSG_NET_PORT_ADD, &valid) ==
	    3 * sizeof(uint64_t) && valid == 1,
	    "net port: ADD is three fields, tag, addr and reach");
	tally_check(BUS_VERSION_MINOR >= BUS_MINOR_NET_REACH &&
	    BUS_MINOR_NET_REACH == 8,
	    "net port: the ADD's reach is minor 8, and the minor says so");
	tally_check(bus_msg_payload_len(BUS_MSG_NET_PORT_DEL, NULL) ==
	    sizeof(uint64_t) && bus_msg_payload_len(BUS_MSG_NET_PORT_DROPPED,
	    NULL) == sizeof(uint64_t), "net port: DEL and DROPPED, one field");
	tally_check(strcmp(bus_msg_type_name(BUS_MSG_NET_PORT_ADD),
	    "NET_PORT_ADD") == 0 && strcmp(bus_msg_type_name(
	    BUS_MSG_NET_PORT_DEL), "NET_PORT_DEL") == 0 &&
	    strcmp(bus_msg_type_name(BUS_MSG_NET_PORT_DROPPED),
	    "NET_PORT_DROPPED") == 0, "net port: the names");
	tally_check(bus_msg_direction(BUS_MSG_NET_PORT_ADD) == BUS_DIR_TO_SESSION &&
	    bus_msg_direction(BUS_MSG_NET_PORT_DEL) == BUS_DIR_TO_SESSION,
	    "net port: ADD and DEL, compositor to session");
	tally_check(bus_msg_direction(BUS_MSG_NET_PORT_DROPPED) ==
	    BUS_DIR_TO_COMPOSITOR, "net port: DROPPED, session to compositor");
	tally_check(BUS_VERSION_MINOR >= 2,
	    "net port: DROPPED is minor 2, and the minor says so");
	memset(&hdr, 0, sizeof(hdr));
	hdr.type = BUS_MSG_NET_PORT_ADD;
	hdr.len = 3 * sizeof(uint64_t);
	tally_check(bus_msg_validate(&hdr, 4096) == 0, "net port: ADD header");
	hdr.len -= 8;
	tally_check(bus_msg_validate(&hdr, 4096) == -1, "net port: ADD short");
	hdr.len += 16;
	tally_check(bus_msg_validate(&hdr, 4096) == -1, "net port: ADD long");

	/* The plan's /30s: the client is each one's .2. */
	tally_check(port_add(1, IP(100, 64, 0, 2)) == 0,
	    "net port: 100.64.0.2, the block's first client");
	tally_check(port_add(1, IP(100, 127, 255, 254)) == 0,
	    "net port: 100.127.255.254, its last");
	tally_check(bus_msg_validate_net_port_add(NULL, BUS_NET_TAG_MAX) == -1,
	    "net port: NULL");
	{
		struct bus_net_port_add	pa;
		uint64_t		r, ok = 0, bad = 0;

		pa.tag = 1;
		pa.addr = IP(100, 64, 0, 2);
		for (r = 0; r <= BUS_NET_REACH_FULL + 1; r++) {
			pa.reach = r;
			if (bus_msg_validate_net_port_add(&pa,
			    BUS_NET_TAG_MAX) == 0)
				ok |= 1ULL << r;
			else
				bad |= 1ULL << r;
		}
		pa.reach = UINT64_MAX;
		tally_check(ok == (1ULL << BUS_NET_REACH_GUEST |
		    1ULL << BUS_NET_REACH_LAN | 1ULL << BUS_NET_REACH_FULL) &&
		    bad == (1ULL << 0 | 1ULL << 1 | 1ULL << 5) &&
		    bus_msg_validate_net_port_add(&pa, BUS_NET_TAG_MAX) == -1,
		    "net port: ADD's reach guest, lan or full; 0, none (1), "
		    "past full refused");
	}

	tally_check(port_add(0, IP(100, 64, 0, 2)) == -1, "net port: tag 0");
	tally_check(port_add(BUS_NET_TAG_MIN, IP(100, 64, 0, 2)) == 0 &&
	    port_add(BUS_NET_TAG_MAX, IP(100, 64, 0, 2)) == 0,
	    "net port: tags 1 and 4094");
	tally_check(port_add(BUS_NET_TAG_MAX + 1, IP(100, 64, 0, 2)) == -1,
	    "net port: tag 4095");
	tally_check(port_add(UINT64_MAX, IP(100, 64, 0, 2)) == -1,
	    "net port: tag UINT64_MAX");

	/* Not the client's host of its /30. */
	tally_check(port_add(7, IP(100, 64, 0, 0)) == -1,
	    "net port: the /30's network");
	tally_check(port_add(7, IP(100, 64, 0, 1)) == -1,
	    "net port: the /30's .1, the net VM's own");
	tally_check(port_add(7, IP(100, 64, 0, 3)) == -1,
	    "net port: the /30's broadcast");

	/* Only the client block: its edges, beyond, and past 32 bits. */
	tally_check(port_add(7, IP(100, 63, 255, 254)) == -1,
	    "net port: 100.63.255.254, just below the block");
	tally_check(port_add(7, IP(100, 128, 0, 2)) == -1,
	    "net port: 100.128.0.2, just above it");
	tally_check(port_add(7, IP(8, 8, 8, 2)) == -1 &&
	    port_add(7, IP(10, 0, 0, 2)) == -1 &&
	    port_add(7, IP(127, 0, 0, 2)) == -1 &&
	    port_add(7, IP(0, 0, 0, 2)) == -1,
	    "net port: 8.8.8.2, 10.0.0.2, 127.0.0.2, 0.0.0.2");
	tally_check(port_add(7, IP(100, 64, 0, 2) | 1ULL << 32) == -1,
	    "net port: the block's .2 with bit 32 set");
	tally_check(port_add(7, IP(100, 64, 0, 2) | 1ULL << 63) == -1,
	    "net port: and with bit 63 set");

	tally_check(port_del(BUS_NET_TAG_MIN, BUS_NET_TAG_MAX) == 0 &&
	    port_del(BUS_NET_TAG_MAX, BUS_NET_TAG_MAX) == 0,
	    "net port: DEL tags 1 and 4094");
	tally_check(port_del(0, BUS_NET_TAG_MAX) == -1, "net port: DEL tag 0");
	tally_check(port_del(BUS_NET_TAG_MAX + 1, BUS_NET_TAG_MAX) == -1,
	    "net port: DEL tag 4095");
	tally_check(bus_msg_validate_net_port_del(NULL, BUS_NET_TAG_MAX) == -1,
	    "net port: DEL NULL");

	/*
	 * The switch's bound, the caller's: 32 ports take tags 1..32, and
	 * the wire's 4094 is past them.  A bound past the wire's own passes
	 * nothing.
	 */
	{
		struct bus_net_port_add	pa;

		pa.tag = 33;
		pa.addr = IP(100, 64, 0, 134);
		pa.reach = BUS_NET_REACH_FULL;
		tally_check(bus_msg_validate_net_port_add(&pa, 32) == -1 &&
		    (pa.tag = 32, bus_msg_validate_net_port_add(&pa, 32)) == 0,
		    "net port: ADD, bound 32: tag 33 refused, 32 taken");
	}
	tally_check(port_del(32, 32) == 0 && port_del(33, 32) == -1 &&
	    port_del(1, 32) == 0 && port_del(0, 32) == -1,
	    "net port: DEL, bound 32: 1 and 32 taken, 0 and 33 refused");
	tally_check(port_del(1, BUS_NET_TAG_MAX + 1) == -1 &&
	    port_add(1, IP(100, 64, 0, 2)) == 0,
	    "net port: a bound past the wire's own passes nothing");
	tally_check(port_dropped(1, 32) == 0 && port_dropped(32, 32) == 0,
	    "net port: DROPPED tags 1 and 32");
	tally_check(port_dropped(0, 32) == -1 && port_dropped(33, 32) == -1 &&
	    port_dropped(1ULL << 32 | 1, 32) == -1 &&
	    port_dropped(UINT64_MAX, 32) == -1,
	    "net port: DROPPED tags 0, 33, a high bit, UINT64_MAX refused");
	tally_check(bus_msg_validate_net_port_dropped(NULL, 32) == -1,
	    "net port: DROPPED NULL");
}

static void
test_validate_buf_range(void)
{
	/* Valid range. */
	tally_check(bus_msg_validate_buf_range(0, 100, 1000) == 0,
	    "validate_buf_range good");

	/* Exactly at boundary. */
	tally_check(bus_msg_validate_buf_range(900, 100, 1000) == 0,
	    "validate_buf_range exact boundary");

	/* Exceeds region. */
	tally_check(bus_msg_validate_buf_range(500, 600, 1000) == -1,
	    "validate_buf_range exceeds");

	/* Zero length. */
	tally_check(bus_msg_validate_buf_range(0, 0, 1000) == -1,
	    "validate_buf_range zero len");

	/* Overflow. */
	tally_check(bus_msg_validate_buf_range(UINT64_MAX, 1, UINT64_MAX) == -1,
	    "validate_buf_range overflow");

	/* Offset at end. */
	tally_check(bus_msg_validate_buf_range(1000, 1, 1000) == -1,
	    "validate_buf_range offset at end");

	/* Region size zero. */
	tally_check(bus_msg_validate_buf_range(0, 1, 0) == -1,
	    "validate_buf_range region zero");

	/* Both at UINT64_MAX. */
	tally_check(bus_msg_validate_buf_range(UINT64_MAX, UINT64_MAX,
	    UINT64_MAX) == -1,
	    "validate_buf_range both max");
}

/*
 * FRAME_DAMAGE against its region: a frame at 0, or one frame on
 * when two fit; every field a session sends is checked before dom0
 * reads a byte.
 */
static void
test_validate_frame_damage(void)
{
	const uint64_t		frame = 3840ULL * 4 * 2160;
	struct bus_frame_damage	fd = { 0, 3840, 2160, 3840 * 4 };

	tally_check(bus_msg_validate_frame_damage(&fd, frame) == 0,
	    "frame_damage: a 4K frame at 0 in a region of one");
	fd.buf_offset = frame;
	tally_check(bus_msg_validate_frame_damage(&fd, 2 * frame) == 0,
	    "frame_damage: the second of two, one frame on");
	tally_check(bus_msg_validate_frame_damage(&fd, 2 * frame - 1) == -1,
	    "frame_damage: one byte past the region: refused");
	fd.buf_offset = 2;
	tally_check(bus_msg_validate_frame_damage(&fd, 2 * frame) == -1,
	    "frame_damage: an offset not a pixel's multiple: refused");
	fd.buf_offset = UINT64_MAX - 3;
	tally_check(bus_msg_validate_frame_damage(&fd, UINT64_MAX) == -1,
	    "frame_damage: an offset that wraps: refused");
	fd.buf_offset = 0;
	fd.stride = 3840 * 4 - 4;
	tally_check(bus_msg_validate_frame_damage(&fd, 2 * frame) == -1,
	    "frame_damage: a stride short of a row: refused");
	fd.stride = (uint64_t)BUS_SURFACE_MAX_DIM * 4 + 4;
	tally_check(bus_msg_validate_frame_damage(&fd, UINT64_MAX) == -1,
	    "frame_damage: a stride past the largest row: refused");
	fd.stride = 3840 * 4;
	fd.width = 0;
	tally_check(bus_msg_validate_frame_damage(&fd, 2 * frame) == -1 &&
	    bus_msg_validate_frame_damage(NULL, 2 * frame) == -1,
	    "frame_damage: no width, or none at all: refused");
}

static void
test_validate_surface_meta(void)
{
	struct bus_surface_meta	sm;

	memset(&sm, 0, sizeof(sm));

	/* Valid: empty strings are NUL-terminated. */
	sm.surface_id = 1;
	tally_check(bus_msg_validate_surface_meta(&sm) == 0,
	    "validate_surface_meta good empty");

	/* Valid: normal strings. */
	snprintf(sm.title, sizeof(sm.title), "gvim: file.c");
	snprintf(sm.app_id, sizeof(sm.app_id), "gvim");
	tally_check(bus_msg_validate_surface_meta(&sm) == 0,
	    "validate_surface_meta good strings");

	/* Zero surface id. */
	sm.surface_id = 0;
	tally_check(bus_msg_validate_surface_meta(&sm) == -1,
	    "validate_surface_meta zero id");
	sm.surface_id = 1;

	/* Unterminated title. */
	memset(sm.title, 'A', sizeof(sm.title));
	tally_check(bus_msg_validate_surface_meta(&sm) == -1,
	    "validate_surface_meta unterminated title");
	memset(sm.title, 0, sizeof(sm.title));

	/* Unterminated app_id. */
	memset(sm.app_id, 'B', sizeof(sm.app_id));
	tally_check(bus_msg_validate_surface_meta(&sm) == -1,
	    "validate_surface_meta unterminated app_id");
	memset(sm.app_id, 0, sizeof(sm.app_id));

	/* NULL. */
	tally_check(bus_msg_validate_surface_meta(NULL) == -1,
	    "validate_surface_meta NULL");
}

static void
test_validate_surface_request(void)
{
	struct bus_surface_request	sr;

	memset(&sr, 0, sizeof(sr));

	sr.surface_id = 1;
	sr.request = BUS_REQ_FULLSCREEN;
	sr.value = 1;
	tally_check(bus_msg_validate_surface_request(&sr) == 0,
	    "validate_surface_request good");

	sr.surface_id = 0;
	tally_check(bus_msg_validate_surface_request(&sr) == -1,
	    "validate_surface_request zero id");
	sr.surface_id = 1;

	sr.request = BUS_REQ_MINIMIZE + 1;
	tally_check(bus_msg_validate_surface_request(&sr) == -1,
	    "validate_surface_request bad request");
	sr.request = BUS_REQ_MAXIMIZE;

	sr.value = 2;
	tally_check(bus_msg_validate_surface_request(&sr) == -1,
	    "validate_surface_request bad value");
	sr.value = 0;
	tally_check(bus_msg_validate_surface_request(&sr) == 0,
	    "validate_surface_request unset value");

	tally_check(bus_msg_validate_surface_request(NULL) == -1,
	    "validate_surface_request NULL");
}

/* MENU: open 0 or 1, nothing else (minor 14). */
static void
test_validate_menu(void)
{
	struct bus_menu	m;

	m.open = 0;
	tally_check(bus_msg_validate_menu(&m) == 0, "validate_menu closed");
	m.open = 1;
	tally_check(bus_msg_validate_menu(&m) == 0, "validate_menu open");
	m.open = 2;
	tally_check(bus_msg_validate_menu(&m) == -1, "validate_menu 2");
	tally_check(bus_msg_validate_menu(NULL) == -1, "validate_menu NULL");
	tally_check(BUS_VERSION_MINOR >= BUS_MINOR_MENU,
	    "this bus speaks MENU");
}

static void
test_validate_output_size(void)
{
	struct bus_output_size	os;

	os.width = 2560;
	os.height = 1600;
	tally_check(bus_msg_validate_output_size(&os) == 0,
	    "validate_output_size good");

	os.width = 0;
	tally_check(bus_msg_validate_output_size(&os) == -1,
	    "validate_output_size zero width");
	os.width = BUS_SURFACE_MAX_DIM + 1;
	tally_check(bus_msg_validate_output_size(&os) == -1,
	    "validate_output_size oversized width");
	os.width = 2560;

	os.height = 0;
	tally_check(bus_msg_validate_output_size(&os) == -1,
	    "validate_output_size zero height");
	os.height = BUS_SURFACE_MAX_DIM + 1;
	tally_check(bus_msg_validate_output_size(&os) == -1,
	    "validate_output_size oversized height");

	tally_check(bus_msg_validate_output_size(NULL) == -1,
	    "validate_output_size NULL");
}

static void
test_validate_clip_sync(void)
{
	struct bus_clip_sync	cs;

	cs.on = 0;
	tally_check(bus_msg_validate_clip_sync(&cs) == 0,
	    "validate_clip_sync 0");
	cs.on = 1;
	tally_check(bus_msg_validate_clip_sync(&cs) == 0,
	    "validate_clip_sync 1");
	cs.on = 2;
	tally_check(bus_msg_validate_clip_sync(&cs) == -1,
	    "validate_clip_sync 2 refused");
	tally_check(bus_msg_validate_clip_sync(NULL) == -1,
	    "validate_clip_sync NULL");
}

static void
test_validate_keymap(void)
{
	struct bus_keymap	km;

	km.size = 1434;
	tally_check(bus_msg_validate_keymap(&km) == 0, "validate_keymap good");

	km.size = 0;
	tally_check(bus_msg_validate_keymap(&km) == -1, "validate_keymap zero");

	km.size = BUS_KEYMAP_MAX;
	tally_check(bus_msg_validate_keymap(&km) == 0,
	    "validate_keymap at max");

	km.size = BUS_KEYMAP_MAX + 1;
	tally_check(bus_msg_validate_keymap(&km) == -1,
	    "validate_keymap oversized");

	tally_check(bus_msg_validate_keymap(NULL) == -1,
	    "validate_keymap NULL");
}

static void
test_validate_shm_create(void)
{
	struct bus_shm_create	sc;
	struct bus_hdr		hdr;

	/* Valid. */
	sc.shm_id = 1;
	sc.size = 4096;
	tally_check(bus_msg_validate_shm_create(&sc) == 0,
	    "validate_shm_create good");

	/* Zero id. */
	sc.shm_id = 0;
	tally_check(bus_msg_validate_shm_create(&sc) == -1,
	    "validate_shm_create zero id");
	sc.shm_id = 1;

	/* Zero size. */
	sc.size = 0;
	tally_check(bus_msg_validate_shm_create(&sc) == -1,
	    "validate_shm_create zero size");

	/* Size exceeds cap. */
	sc.size = BUS_SHM_MAX_SIZE + 1;
	tally_check(bus_msg_validate_shm_create(&sc) == -1,
	    "validate_shm_create exceeds max");

	/* Exactly at cap. */
	sc.size = BUS_SHM_MAX_SIZE;
	tally_check(bus_msg_validate_shm_create(&sc) == 0,
	    "validate_shm_create at max");

	/* NULL. */
	tally_check(bus_msg_validate_shm_create(NULL) == -1,
	    "validate_shm_create NULL");

	/* Wrong payload len for SHM_CREATE. */
	memset(&hdr, 0, sizeof(hdr));
	hdr.type = BUS_MSG_SHM_CREATE;
	hdr.len = 0;
	tally_check(bus_msg_validate(&hdr, 64 * 1024) == -1,
	    "validate zero len SHM_CREATE");
}

/* --- The GPU buffer messages (minor 5) ---------------------------------- */

static void
test_buf_records(void)
{
	struct bus_buf_formats	bf;
	struct bus_buf_add	ba;
	struct bus_buf_frame	fr;
	struct bus_buf_remove	br;
	struct bus_buf_release	rl;

	tally_check(BUS_VERSION_MINOR >= BUS_MINOR_GPU_BUF &&
	    BUS_MINOR_GPU_BUF == 5,
	    "buf: minor 5");
	tally_check(bus_msg_payload_len(BUS_MSG_BUF_FORMATS,
	    NULL) == sizeof(bf) &&
	    bus_msg_payload_len(BUS_MSG_BUF_ADD, NULL) == sizeof(ba) &&
	    bus_msg_payload_len(BUS_MSG_BUF_FRAME, NULL) == sizeof(fr) &&
	    bus_msg_payload_len(BUS_MSG_BUF_REMOVE, NULL) == sizeof(br) &&
	    bus_msg_payload_len(BUS_MSG_BUF_RELEASE, NULL) == sizeof(rl),
	    "buf: each payload's length");
	tally_check(bus_msg_direction(BUS_MSG_BUF_FORMATS) == BUS_DIR_TO_SESSION &&
	    bus_msg_direction(BUS_MSG_BUF_RELEASE) == BUS_DIR_TO_SESSION &&
	    bus_msg_direction(BUS_MSG_BUF_ADD) == BUS_DIR_TO_COMPOSITOR &&
	    bus_msg_direction(BUS_MSG_BUF_FRAME) == BUS_DIR_TO_COMPOSITOR &&
	    bus_msg_direction(BUS_MSG_BUF_REMOVE) == BUS_DIR_TO_COMPOSITOR,
	    "buf: each direction");
	tally_check(bus_msg_carries_fd(BUS_MSG_BUF_ADD) &&
	    bus_msg_carries_fd(BUS_MSG_SHM_CREATE) &&
	    !bus_msg_carries_fd(BUS_MSG_BUF_FRAME) &&
	    !bus_msg_carries_fd(BUS_MSG_PING), "buf: only BUF_ADD and "
	    "SHM_CREATE carry an fd");
	tally_check(strcmp(bus_msg_type_name(BUS_MSG_BUF_ADD), "BUF_ADD") == 0,
	    "buf: names");

	memset(&bf, 0, sizeof(bf));
	bf.epoch = 1;
	bf.width = 3840;
	bf.height = 2160;
	bf.format = BUS_BUF_XRGB8888;
	bf.n = 2;
	bf.modifier[0] = 0x0100000000000006ULL;
	tally_check(bus_msg_validate_buf_formats(&bf) == 0, "formats: good");
	bf.n = 0;
	tally_check(bus_msg_validate_buf_formats(&bf) == -1,
	    "formats: a modifier past n refused");
	bf.modifier[0] = 0;
	tally_check(bus_msg_validate_buf_formats(&bf) == 0,
	    "formats: n 0, copy");
	bf.n = BUS_BUF_MODIFIERS + 1;
	tally_check(bus_msg_validate_buf_formats(&bf) == -1, "formats: n 17");
	bf.n = 0;
	bf.width = BUS_SURFACE_MAX_DIM + 1;
	tally_check(bus_msg_validate_buf_formats(&bf) == -1,
	    "formats: width past 16384");
	bf.width = 3840;
	bf.epoch = 0;
	tally_check(bus_msg_validate_buf_formats(&bf) == -1,
	    "formats: epoch 0");
	bf.epoch = 1;
	bf.format = 0x34325241;
	tally_check(bus_msg_validate_buf_formats(&bf) == -1,
	    "formats: not XRGB8888");

	memset(&ba, 0, sizeof(ba));
	ba.epoch = 1;
	ba.serial = 7;
	ba.width = 3840;
	ba.height = 2160;
	ba.format = BUS_BUF_XRGB8888;
	ba.planes = 3;
	ba.stride[0] = 15360;
	ba.stride[1] = 1920;
	ba.stride[2] = 64;
	ba.offset[1] = 33177600;
	tally_check(bus_msg_validate_buf_add(&ba) == 0, "add: three planes");
	ba.planes = 0;
	tally_check(bus_msg_validate_buf_add(&ba) == -1, "add: planes 0");
	ba.planes = 5;
	tally_check(bus_msg_validate_buf_add(&ba) == -1, "add: planes 5");
	ba.planes = 1;
	tally_check(bus_msg_validate_buf_add(&ba) == -1,
	    "add: a stride past planes refused");
	ba.planes = 4;
	tally_check(bus_msg_validate_buf_add(&ba) == -1,
	    "add: a plane with no stride refused");
	ba.planes = 3;
	ba.res = 1;
	tally_check(bus_msg_validate_buf_add(&ba) == 0,
	    "add: res 1, a VM's, taken");
	ba.res = UINT32_MAX;
	tally_check(bus_msg_validate_buf_add(&ba) == 0,
	    "add: res 2^32-1, virtio-gpu's last, taken");
	ba.res = (uint64_t)UINT32_MAX + 1;
	tally_check(bus_msg_validate_buf_add(&ba) == -1,
	    "add: res 2^32 refused");
	ba.res = UINT64_MAX;
	tally_check(bus_msg_validate_buf_add(&ba) == -1,
	    "add: res 2^64-1 refused");
	ba.res = 0;
	ba.serial = 0;
	tally_check(bus_msg_validate_buf_add(&ba) == -1, "add: serial 0");

	memset(&fr, 0, sizeof(fr));
	fr.serial = 7;
	tally_check(bus_msg_validate_buf_frame(&fr, 3840, 2160) == 0,
	    "frame: n 0, the whole frame");
	fr.n = 1;
	fr.damage[0].x = 3839;
	fr.damage[0].y = 2159;
	fr.damage[0].w = 1;
	fr.damage[0].h = 1;
	tally_check(bus_msg_validate_buf_frame(&fr, 3840, 2160) == 0,
	    "frame: the last pixel");
	fr.damage[0].w = 2;
	tally_check(bus_msg_validate_buf_frame(&fr, 3840, 2160) == -1,
	    "frame: a rect past the right edge");
	fr.damage[0].x = UINT64_MAX;
	fr.damage[0].w = 2;
	tally_check(bus_msg_validate_buf_frame(&fr, 3840, 2160) == -1,
	    "frame: x + w wrapping");
	fr.damage[0].x = 1;
	fr.damage[0].w = UINT64_MAX;
	tally_check(bus_msg_validate_buf_frame(&fr, 3840, 2160) == -1,
	    "frame: w wrapping past x");
	fr.damage[0].x = 0;
	fr.damage[0].w = 0;
	tally_check(bus_msg_validate_buf_frame(&fr, 3840, 2160) == -1,
	    "frame: an empty rect");
	fr.damage[0].w = 1;
	fr.damage[1].w = 1;
	tally_check(bus_msg_validate_buf_frame(&fr, 3840, 2160) == -1,
	    "frame: a rect past n refused");
	fr.damage[1].w = 0;
	fr.n = BUS_BUF_DAMAGE + 1;
	tally_check(bus_msg_validate_buf_frame(&fr, 3840, 2160) == -1,
	    "frame: n 17");

	br.serial = 0;
	tally_check(bus_msg_validate_buf_remove(&br) == -1, "remove: serial 0");
	br.serial = 1;
	tally_check(bus_msg_validate_buf_remove(&br) == 0, "remove: good");

	memset(&rl, 0, sizeof(rl));
	tally_check(bus_msg_validate_buf_release(&rl) == -1, "release: n 0");
	rl.n = 2;
	rl.serial[0] = 5;
	rl.serial[1] = 6;
	tally_check(bus_msg_validate_buf_release(&rl) == 0, "release: two");
	rl.serial[1] = 0;
	tally_check(bus_msg_validate_buf_release(&rl) == -1,
	    "release: a serial 0 inside n");
	rl.serial[1] = 6;
	rl.serial[2] = 9;
	tally_check(bus_msg_validate_buf_release(&rl) == -1,
	    "release: a serial past n");
	rl.n = BUS_BUF_LIVE + 1;
	tally_check(bus_msg_validate_buf_release(&rl) == -1, "release: n 5");
}

/* Minor 7: BUF_PICK to dom0, BUF_GIVE to the session with its fd. */
static void
test_buf_give_records(void)
{
	struct bus_buf_pick	bp;

	tally_check(BUS_VERSION_MINOR >= BUS_MINOR_GPU_GIVE &&
	    BUS_MINOR_GPU_GIVE == 7, "give: minor 7");
	tally_check(bus_msg_payload_len(BUS_MSG_BUF_PICK, NULL) == sizeof(bp) &&
	    bus_msg_payload_len(BUS_MSG_BUF_GIVE, NULL) ==
	    sizeof(struct bus_buf_add), "give: each payload's length");
	tally_check(bus_msg_direction(BUS_MSG_BUF_PICK) == BUS_DIR_TO_COMPOSITOR &&
	    bus_msg_direction(BUS_MSG_BUF_GIVE) == BUS_DIR_TO_SESSION,
	    "give: each direction");
	tally_check(bus_msg_carries_fd(BUS_MSG_BUF_GIVE) &&
	    !bus_msg_carries_fd(BUS_MSG_BUF_PICK), "give: BUF_GIVE carries "
	    "an fd, BUF_PICK none");
	tally_check(strcmp(bus_msg_type_name(BUS_MSG_BUF_PICK),
	    "BUF_PICK") == 0 &&
	    strcmp(bus_msg_type_name(BUS_MSG_BUF_GIVE), "BUF_GIVE") == 0,
	    "give: names");

	tally_check(bus_msg_validate_buf_pick(NULL) == -1,
	    "pick: NULL refused");
	memset(&bp, 0, sizeof(bp));
	bp.epoch = 1;
	bp.n = 1;
	tally_check(bus_msg_validate_buf_pick(&bp) == 0,
	    "pick: LINEAR, 0, taken");
	bp.modifier = 0x0100000000000006ULL;
	tally_check(bus_msg_validate_buf_pick(&bp) == 0, "pick: a tiled one");
	bp.n = 0;
	tally_check(bus_msg_validate_buf_pick(&bp) == -1,
	    "pick: a modifier with n 0 refused");
	bp.modifier = 0;
	tally_check(bus_msg_validate_buf_pick(&bp) == 0, "pick: none, n 0");
	bp.n = 2;
	tally_check(bus_msg_validate_buf_pick(&bp) == -1, "pick: n 2 refused");
	bp.n = UINT64_MAX;
	tally_check(bus_msg_validate_buf_pick(&bp) == -1,
	    "pick: n 2^64-1 refused");
	bp.n = 1;
	bp.epoch = 0;
	tally_check(bus_msg_validate_buf_pick(&bp) == -1,
	    "pick: epoch 0 refused");
}

/* A source item of id at x, y, w by h, its whole source of w by h. */
static struct bus_scene_item
scene_src(uint64_t id, uint64_t x, uint64_t y, uint64_t w, uint64_t h)
{
	struct bus_scene_item	it;

	memset(&it, 0, sizeof(it));
	it.kind = BUS_ITEM_SRC;
	it.id = id;
	it.sw = w;
	it.sh = h;
	it.x = x;
	it.y = y;
	it.w = w;
	it.h = h;
	it.alpha = 0xffff;
	it.opaque = 1;
	return (it);
}

/* Minor 8, the scene: each message's length, direction and bounds. */
static void
test_scene(void)
{
	struct bus_screen_output	so;
	struct bus_src_add		sa;
	struct bus_src_drop		sd = { 1 };
	struct bus_scene_items		si;
	struct bus_scene		sc;
	int				ok;

	tally_check(BUS_VERSION_MINOR >= BUS_MINOR_SCENE &&
	    BUS_MINOR_SCENE == 9,
	    "scene: minor 9");
	tally_check(bus_msg_payload_len(BUS_MSG_SCREEN_OUTPUT,
	    NULL) == sizeof(so) &&
	    bus_msg_payload_len(BUS_MSG_SRC_ADD, NULL) == sizeof(sa) &&
	    bus_msg_payload_len(BUS_MSG_SRC_DROP, NULL) == sizeof(sd) &&
	    bus_msg_payload_len(BUS_MSG_SCENE_ITEMS, NULL) == sizeof(si) &&
	    bus_msg_payload_len(BUS_MSG_SCENE, NULL) == sizeof(sc),
	    "scene: each payload's length");
	tally_check(bus_msg_direction(BUS_MSG_SCREEN_OUTPUT) == BUS_DIR_TO_SESSION &&
	    bus_msg_direction(BUS_MSG_SRC_ADD) == BUS_DIR_TO_SESSION &&
	    bus_msg_direction(BUS_MSG_SRC_DROP) == BUS_DIR_TO_SESSION &&
	    bus_msg_direction(BUS_MSG_SCENE_ITEMS) == BUS_DIR_TO_SESSION &&
	    bus_msg_direction(BUS_MSG_SCENE) == BUS_DIR_TO_SESSION,
	    "scene: every one dom0's to send");
	tally_check(bus_msg_carries_fd(BUS_MSG_SRC_ADD) &&
	    !bus_msg_carries_fd(BUS_MSG_SCENE), "scene: SRC_ADD alone of them "
	    "carries an fd");
	tally_check(strcmp(bus_msg_type_name(BUS_MSG_SCENE_ITEMS),
	    "SCENE_ITEMS") ==
	    0 && strcmp(bus_msg_type_name(BUS_MSG_SCENE), "SCENE") == 0,
	    "scene: names");
	tally_check(bus_msg_validate_screen_output(NULL) == -1 &&
	    bus_msg_validate_src_add(NULL) == -1 &&
	    bus_msg_validate_src_drop(NULL) == -1 &&
	    bus_msg_validate_scene_items(NULL, 1, 1) == -1 &&
	    bus_msg_validate_scene(NULL, 1, 1) == -1, "scene: NULL refused");

	memset(&so, 0, sizeof(so));
	so.output = 1;
	so.epoch = 1;
	so.width = 3840;
	so.height = 2160;
	so.scale = 1000;
	so.format = BUS_BUF_XRGB8888;
	so.n = 1;
	ok = bus_msg_validate_screen_output(&so) == 0;
	so.output = 0;
	ok &= bus_msg_validate_screen_output(&so) == -1;
	so.output = BUS_SCENE_OUTPUTS + 1;
	ok &= bus_msg_validate_screen_output(&so) == -1;
	so.output = 1;
	so.transform = 8;
	ok &= bus_msg_validate_screen_output(&so) == -1;
	so.transform = 7;
	so.scale = 0;
	ok &= bus_msg_validate_screen_output(&so) == -1;
	so.scale = BUS_SCENE_SCALE_MAX + 1;
	ok &= bus_msg_validate_screen_output(&so) == -1;
	so.scale = 2000;
	so.modifier[1] = 6;
	ok &= bus_msg_validate_screen_output(&so) == -1;
	so.modifier[1] = 0;
	so.epoch = 0;
	ok &= bus_msg_validate_screen_output(&so) == -1;
	tally_check(ok,
	    "screen output: good; output 0 and 17, transform 8, scale 0 "
	    "and past 8000, a modifier past n, epoch 0 refused");

	memset(&sa, 0, sizeof(sa));
	sa.id = 1;
	sa.kind = BUS_SRC_SHM;
	sa.width = 100;
	sa.height = 20;
	sa.format = BUS_BUF_ARGB8888;
	sa.planes = 1;
	sa.stride[0] = 400;
	ok = bus_msg_validate_src_add(&sa) == 0;
	sa.stride[0] = 399;
	ok &= bus_msg_validate_src_add(&sa) == -1;
	sa.stride[0] = 400;
	sa.modifier = 1;
	ok &= bus_msg_validate_src_add(&sa) == -1;
	sa.kind = BUS_SRC_DMABUF;
	sa.planes = 2;
	sa.stride[1] = 64;
	ok &= bus_msg_validate_src_add(&sa) == 0;
	sa.stride[1] = 0;
	ok &= bus_msg_validate_src_add(&sa) == -1;
	sa.planes = 1;
	sa.offset[3] = 8;
	ok &= bus_msg_validate_src_add(&sa) == -1;
	sa.offset[3] = 0;
	sa.kind = 4;
	ok &= bus_msg_validate_src_add(&sa) == -1;
	sa.kind = BUS_SRC_DMABUF;
	sa.size = 4096;
	ok &= bus_msg_validate_src_add(&sa) == -1;
	sa.size = 0;
	sa.kind = BUS_SRC_DMABUF;
	sa.id = BUS_SCENE_SRC_MAX;
	ok &= bus_msg_validate_src_add(&sa) == -1;
	sa.id = BUS_SCENE_SRC_MAX - 1;
	sa.format = 0x36314752;		/* RG16 */
	ok &= bus_msg_validate_src_add(&sa) == -1;
	tally_check(ok, "src add: shared memory and dma-buf; a short stride, a "
	    "modifier of shared memory, a plane's stride 0, an offset past "
	    "planes, kind 4, a size beside a descriptor, id 2^32, another "
	    "format refused");
	/* An import: its id below 2^31, its size its rows'. */
	memset(&sa, 0, sizeof(sa));
	sa.id = BUS_SRC_IMPORT_MAX - 1;
	sa.kind = BUS_SRC_IMPORT;
	sa.width = 100;
	sa.height = 20;
	sa.format = BUS_BUF_XRGB8888;
	sa.planes = 1;
	sa.stride[0] = 512;
	sa.size = 3 * 4096;
	ok = bus_msg_validate_src_add(&sa) == 0;
	sa.id = BUS_SRC_IMPORT_MAX;
	ok &= bus_msg_validate_src_add(&sa) == -1;
	sa.id = 7;
	sa.size = 0;
	ok &= bus_msg_validate_src_add(&sa) == -1;
	sa.size = 3 * 4096 - 1;
	ok &= bus_msg_validate_src_add(&sa) == -1;
	sa.size = 2 * 4096;		/* 512 x 20 rows is 10240 */
	ok &= bus_msg_validate_src_add(&sa) == -1;
	sa.size = 3 * 4096;
	sa.offset[0] = UINT64_MAX - 100;
	ok &= bus_msg_validate_src_add(&sa) == -1;
	tally_check(ok,
	    "src add: an import, id 2^31 - 1, its rows in its size; id "
	    "2^31, no size, a size off the page, short of its rows, an offset "
	    "that overflows refused");
	sd.id = 0;
	ok = bus_msg_validate_src_drop(&sd) == -1;
	sd.id = BUS_SCENE_SRC_MAX;
	ok &= bus_msg_validate_src_drop(&sd) == -1;
	sd.id = 7;
	tally_check(ok && bus_msg_validate_src_drop(&sd) == 0,
	    "src drop: 0 and "
	    "2^32 refused");

	memset(&si, 0, sizeof(si));
	si.output = 1;
	si.seq = 1;
	si.n = 2;
	si.item[0] = scene_src(1, 0, 0, 1920, 1080);
	si.item[1].kind = BUS_ITEM_RECT;
	si.item[1].x = 10;
	si.item[1].y = 10;
	si.item[1].w = 4;
	si.item[1].h = 1070;
	si.item[1].alpha = 0xffff;
	si.item[1].color = 0x3366ffffULL;
	ok = bus_msg_validate_scene_items(&si, 1920, 1080) == 0;
	ok &= bus_msg_validate_scene_items(&si, 1919, 1080) == -1;
	si.item[1].x = UINT64_MAX - 1;
	ok &= bus_msg_validate_scene_items(&si, 1920, 1080) == -1;
	si.item[1].x = 10;
	si.item[1].transform = 1;
	ok &= bus_msg_validate_scene_items(&si, 1920, 1080) == -1;
	si.item[1].transform = 0;
	si.item[0].sx = UINT32_MAX;
	ok &= bus_msg_validate_scene_items(&si, 1920, 1080) == -1;
	si.item[0].sx = 0;
	si.item[0].color = 1;
	ok &= bus_msg_validate_scene_items(&si, 1920, 1080) == -1;
	si.item[0].color = 0;
	si.item[0].kind = 3;
	ok &= bus_msg_validate_scene_items(&si, 1920, 1080) == -1;
	si.item[0].kind = BUS_ITEM_SRC;
	si.item[2].alpha = 1;
	ok &= bus_msg_validate_scene_items(&si, 1920, 1080) == -1;
	si.item[2].alpha = 0;
	si.first = BUS_SCENE_ITEMS_MAX - 2;
	ok &= bus_msg_validate_scene_items(&si, 1920, 1080) == 0;
	si.first = BUS_SCENE_ITEMS_MAX - 1;
	ok &= bus_msg_validate_scene_items(&si, 1920, 1080) == -1;
	si.first = 0;
	si.n = BUS_SCENE_CHUNK + 1;
	ok &= bus_msg_validate_scene_items(&si, 1920, 1080) == -1;
	tally_check(ok, "scene items: a source and a rectangle; a box past the "
	    "frame, an x that wraps, a rectangle's transform, a source box "
	    "past 32 bits, a source's color, kind 3, an item past n, past "
	    "256 items, past 16 a chunk refused");

	memset(&sc, 0, sizeof(sc));
	sc.output = 1;
	sc.seq = 1;
	sc.items = BUS_SCENE_ITEMS_MAX;
	sc.n = 1;
	sc.damage[0].w = 1920;
	sc.damage[0].h = 1080;
	ok = bus_msg_validate_scene(&sc, 1920, 1080) == 0;
	sc.items = BUS_SCENE_ITEMS_MAX + 1;
	ok &= bus_msg_validate_scene(&sc, 1920, 1080) == -1;
	sc.items = 2;
	sc.damage[0].x = 1;
	ok &= bus_msg_validate_scene(&sc, 1920, 1080) == -1;
	sc.damage[0].x = 0;
	sc.n = BUS_SCENE_DAMAGE + 1;
	ok &= bus_msg_validate_scene(&sc, 1920, 1080) == -1;
	sc.n = 0;
	ok &= bus_msg_validate_scene(&sc, 1920, 1080) == -1;
	sc.damage[0].w = sc.damage[0].h = 0;
	ok &= bus_msg_validate_scene(&sc, 1920, 1080) == 0;
	sc.seq = 0;
	ok &= bus_msg_validate_scene(&sc, 1920, 1080) == -1;
	tally_check(ok, "scene: 256 items; 257, damage past the frame, past 32 "
	    "boxes, a box past n, seq 0 refused");
}

/*
 * Each bound of the scene's messages alone: a good message, then each
 * field broken by itself and refused.  BAD(validator call, change) runs
 * the change on a fresh copy of the good one.
 */
static void
test_scene_bounds(void)
{
	struct bus_screen_output	so0, so;
	struct bus_src_add		sa0, sa;
	struct bus_scene_items		si0, si;
	struct bus_scene		sc0, sc;
	int				ok = 1, n = 0;

#define BAD(cp, call, change) do {					\
	cp;								\
	change;								\
	n++;								\
	if ((call) != -1) {						\
		printf("    not refused: %s\n", #change);		\
		ok = 0;							\
	}								\
} while (0)

	memset(&so0, 0, sizeof(so0));
	so0.output = 1;
	so0.epoch = 1;
	so0.width = 640;
	so0.height = 480;
	so0.scale = 1000;
	so0.format = BUS_BUF_XRGB8888;
	so0.n = 1;
#define SO(change) BAD(so = so0, bus_msg_validate_screen_output(&so), change)
	SO(so.width = 0);
	SO(so.format = BUS_BUF_ARGB8888);
	SO(so.n = BUS_BUF_MODIFIERS + 1);
	SO(so.output = BUS_SCENE_OUTPUTS + 1);

	memset(&sa0, 0, sizeof(sa0));
	sa0.id = 2;
	sa0.kind = BUS_SRC_DMABUF;
	sa0.width = 64;
	sa0.height = 64;
	sa0.format = BUS_BUF_XRGB8888;
	sa0.planes = 1;
	sa0.stride[0] = 256;
#define SA(change) BAD(sa = sa0, bus_msg_validate_src_add(&sa), change)
	SA(sa.height = 0);
	SA(sa.planes = 0);
	SA(sa.planes = BUS_BUF_PLANES + 1);
	SA(sa.stride[3] = 4);
	SA((sa.kind = BUS_SRC_SHM, sa.planes = 2, sa.stride[1] = 4));
	SA(sa.id = 0);

	memset(&si0, 0, sizeof(si0));
	si0.output = 1;
	si0.seq = 9;
	si0.n = 1;
	si0.item[0] = scene_src(4, 10, 10, 100, 100);
#define SI(change) BAD(si = si0, bus_msg_validate_scene_items(&si, 640, \
	480), change)
	SI(si.output = 0);
	SI(si.output = BUS_SCENE_OUTPUTS + 1);
	SI(si.seq = 0);
	SI(si.n = 0);
	SI(si.item[0].w = 0);
	SI(si.item[0].h = 0);
	SI(si.item[0].x = 640);
	SI(si.item[0].y = 480);
	SI(si.item[0].w = 631);
	SI(si.item[0].h = 471);
	SI(si.item[0].alpha = 0x10000);
	SI(si.item[0].filter = 2);
	SI(si.item[0].opaque = 2);
	SI(si.item[0].id = 0);
	SI(si.item[0].sw = 0);
	SI(si.item[0].sh = 0);
	SI(si.item[0].sx = (uint64_t)UINT32_MAX + 1);
	SI(si.item[0].sy = (uint64_t)UINT32_MAX + 1);
	SI((si.item[0].sx = 1, si.item[0].sw = UINT32_MAX));
	SI((si.item[0].sy = 1, si.item[0].sh = UINT32_MAX));
	SI(si.item[0].transform = 8);
	SI((si.item[0].kind = BUS_ITEM_RECT, si.item[0].sx = 0,
	    si.item[0].sw = 0, si.item[0].sh = 0));
	SI((si.item[0].kind = BUS_ITEM_RECT, si.item[0].id = 0,
	    si.item[0].sw = 0, si.item[0].sh = 1));
	BAD(si = si0, bus_msg_validate_scene_items(&si, 0, 480), (void)0);

	memset(&sc0, 0, sizeof(sc0));
	sc0.output = 1;
	sc0.seq = 9;
	sc0.items = 1;
	sc0.n = 1;
	sc0.damage[0].x = 1;
	sc0.damage[0].y = 1;
	sc0.damage[0].w = 2;
	sc0.damage[0].h = 2;
#define SC(change) BAD(sc = sc0, bus_msg_validate_scene(&sc, 640, 480), \
	change)
	SC(sc.output = 0);
	SC(sc.output = BUS_SCENE_OUTPUTS + 1);
	SC(sc.damage[0].h = 0);
	SC(sc.damage[0].y = 480);
	SC(sc.damage[0].h = 480);
	SC(sc.damage[1].y = 1);
	SC(sc.damage[1].w = 1);
	SC(sc.damage[1].h = 1);
	BAD(sc = sc0, bus_msg_validate_scene(&sc, 640, 0), (void)0);

	tally_check(ok && bus_msg_validate_screen_output(&so0) == 0 &&
	    bus_msg_validate_src_add(&sa0) == 0 &&
	    bus_msg_validate_scene_items(&si0, 640, 480) == 0 &&
	    bus_msg_validate_scene(&sc0, 640, 480) == 0,
	    "scene bounds: each good one taken, each field broken alone "
	    "refused");
	printf("    %d fields broken\n", n);
#undef BAD
#undef SO
#undef SA
#undef SI
#undef SC
}

/* Each bound of the GPU buffer messages alone, NULL included. */
static void
test_buf_bounds(void)
{
	struct bus_buf_formats	bf;
	struct bus_buf_add	ba;
	struct bus_buf_frame	fr;
	struct bus_buf_remove	br = { 1 };
	struct bus_buf_release	rl;
	int			ok = 1;

	tally_check(bus_msg_validate_buf_formats(NULL) == -1 &&
	    bus_msg_validate_buf_add(NULL) == -1 &&
	    bus_msg_validate_buf_frame(NULL, 1, 1) == -1 &&
	    bus_msg_validate_buf_remove(NULL) == -1 &&
	    bus_msg_validate_buf_release(NULL) == -1, "buf: NULL refused");

	memset(&bf, 0, sizeof(bf));
	bf.epoch = 1;
	bf.format = BUS_BUF_XRGB8888;
	bf.width = 0;
	bf.height = 1;
	ok &= bus_msg_validate_buf_formats(&bf) == -1;
	bf.width = 1;
	bf.height = 0;
	ok &= bus_msg_validate_buf_formats(&bf) == -1;
	bf.height = BUS_SURFACE_MAX_DIM + 1;
	ok &= bus_msg_validate_buf_formats(&bf) == -1;
	bf.height = BUS_SURFACE_MAX_DIM;
	ok &= bus_msg_validate_buf_formats(&bf) == 0;
	tally_check(ok, "formats: each size bound");

	memset(&ba, 0, sizeof(ba));
	ba.serial = 1;
	ba.width = ba.height = 1;
	ba.format = BUS_BUF_XRGB8888;
	ba.planes = 1;
	ba.stride[0] = 4;
	ok = bus_msg_validate_buf_add(&ba) == -1;	/* epoch 0 */
	ba.epoch = 1;
	ba.width = 0;
	ok &= bus_msg_validate_buf_add(&ba) == -1;
	ba.width = 1;
	ba.format = 0;
	ok &= bus_msg_validate_buf_add(&ba) == -1;
	ba.format = BUS_BUF_XRGB8888;
	ba.offset[2] = 8;
	ok &= bus_msg_validate_buf_add(&ba) == -1;
	ba.offset[2] = 0;
	ba.stride[3] = 4;
	ok &= bus_msg_validate_buf_add(&ba) == -1;
	ba.stride[3] = 0;
	ok &= bus_msg_validate_buf_add(&ba) == 0;
	tally_check(ok, "add: epoch 0, a size 0, a format, an offset or a "
	    "stride past planes");

	memset(&fr, 0, sizeof(fr));
	ok = bus_msg_validate_buf_frame(&fr, 1, 1) == -1;	/* serial 0 */
	fr.serial = 1;
	ok &= bus_msg_validate_buf_frame(&fr, 0, 1) == -1;
	fr.damage[3].x = 1;
	ok &= bus_msg_validate_buf_frame(&fr, 8, 8) == -1;
	fr.damage[3].x = 0;
	fr.damage[3].y = 1;
	ok &= bus_msg_validate_buf_frame(&fr, 8, 8) == -1;
	fr.damage[3].y = 0;
	fr.damage[3].h = 1;
	ok &= bus_msg_validate_buf_frame(&fr, 8, 8) == -1;
	fr.damage[3].h = 0;
	fr.n = 1;
	fr.damage[0].w = 1;
	ok &= bus_msg_validate_buf_frame(&fr, 8, 8) == -1;	/* h 0 */
	fr.damage[0].h = 1;
	fr.damage[0].y = 8;
	ok &= bus_msg_validate_buf_frame(&fr, 8, 8) == -1;	/* y past */
	fr.damage[0].y = 0;
	fr.damage[0].x = 8;
	ok &= bus_msg_validate_buf_frame(&fr, 8, 8) == -1;	/* x past */
	fr.damage[0].x = 0;
	fr.damage[0].h = 9;
	ok &= bus_msg_validate_buf_frame(&fr, 8, 8) == -1;	/* h past */
	fr.damage[0].h = 8;
	ok &= bus_msg_validate_buf_frame(&fr, 8, 8) == 0;
	tally_check(ok,
	    "frame: serial 0, no size, each field past n, each edge");

	tally_check(bus_msg_validate_buf_remove(&br) == 0, "remove: serial 1");
	memset(&rl, 0, sizeof(rl));
	rl.n = 1;
	tally_check(bus_msg_validate_buf_release(&rl) == -1,
	    "release: n 1, its serial 0");
}

/*
 * A spawn's job (minor 16): SPAWN, the keyboard's, at its one length; a
 * job's SPAWN_JOB, its words, stdin, output, what each side took, stop
 * and exit; each bound refused.
 */
static void
test_spawn_job(void)
{
	struct bus_hdr		hdr;
	struct bus_spawn	sp;
	struct bus_spawn_job	sj;
	struct bus_spawn_data	d;
	struct bus_spawn_taken	t;
	struct bus_spawn_id	si;
	struct bus_spawn_exit	e;

	memset(&hdr, 0, sizeof(hdr));
	hdr.type = BUS_MSG_SPAWN;
	hdr.len = sizeof(struct bus_spawn);
	tally_check(sizeof(struct bus_spawn) == 8 + BUS_SPAWN_CMD_MAX &&
	    bus_msg_validate(&hdr, 65536) == 0,
	    "spawn: its one length, no id");
	hdr.len = sizeof(struct bus_spawn) + 8;
	tally_check(bus_msg_validate(&hdr, 65536) == -1,
	    "spawn: any other length refused");
	tally_check(BUS_MINOR_SPAWN_JOB <= BUS_VERSION_MINOR,
	    "spawn: the job's minor is this release's");

	tally_check(bus_msg_validate_spawn(NULL) == -1, "spawn: NULL");
	memset(&sp, 0, sizeof(sp));
	tally_check(bus_msg_validate_spawn(&sp) == -1,
	    "spawn: an empty command refused");
	memset(sp.cmd, 'a', sizeof(sp.cmd));
	tally_check(bus_msg_validate_spawn(&sp) == -1,
	    "spawn: a command with no NUL refused");
	((char *)sp.cmd)[BUS_SPAWN_CMD_MAX - 1] = '\0';
	tally_check(bus_msg_validate_spawn(&sp) == 0,
	    "spawn: a command of 255 bytes");

	tally_check(bus_msg_validate_spawn_job(NULL) == -1, "spawn job: NULL");
	memset(&sj, 0, sizeof(sj));
	sj.id = 3;
	sj.argc = 2;
	sj.len = 9;
	tally_check(bus_msg_validate_spawn_job(&sj) == 0,
	    "spawn job: 2 words, 9 bytes");
	sj.len = BUS_SPAWN_ARGV_MAX;
	tally_check(bus_msg_validate_spawn_job(&sj) == 0,
	    "spawn job: BUS_SPAWN_ARGV_MAX bytes");
	sj.len = BUS_SPAWN_ARGV_MAX + 1;
	tally_check(bus_msg_validate_spawn_job(&sj) == -1,
	    "spawn job: past BUS_SPAWN_ARGV_MAX refused");
	sj.len = 1;
	tally_check(bus_msg_validate_spawn_job(&sj) == -1,
	    "spawn job: more words than bytes refused");
	sj.argc = 0;
	tally_check(bus_msg_validate_spawn_job(&sj) == -1,
	    "spawn job: no words refused");
	sj.argc = 1;
	sj.len = 0;
	tally_check(bus_msg_validate_spawn_job(&sj) == -1,
	    "spawn job: no bytes refused");
	sj.len = 1;
	sj.id = 0;
	tally_check(bus_msg_validate_spawn_job(&sj) == -1,
	    "spawn job: id 0 refused");

	memset(&d, 0, sizeof(d));
	d.id = 7;
	tally_check(bus_msg_validate_spawn_in(&d) == 0,
	    "spawn in: n 0, the end of stdin");
	tally_check(bus_msg_validate_spawn_out(&d) == -1 &&
	    bus_msg_validate_spawn_arg(&d) == -1,
	    "spawn out, arg: n 0 refused");
	d.n = BUS_SPAWN_CHUNK;
	memset(d.data, 'x', sizeof(d.data));
	tally_check(bus_msg_validate_spawn_in(&d) == 0 &&
	    bus_msg_validate_spawn_arg(&d) == 0,
	    "spawn in, arg: a whole chunk, fd 0");
	tally_check(bus_msg_validate_spawn_out(&d) == -1,
	    "spawn out: fd 0 refused");
	d.fd = STDOUT_FILENO;
	tally_check(bus_msg_validate_spawn_out(&d) == 0 &&
	    bus_msg_validate_spawn_in(&d) == -1 &&
	    bus_msg_validate_spawn_arg(&d) == -1,
	    "spawn out: stdout; in and arg refuse an fd");
	d.fd = STDERR_FILENO;
	tally_check(bus_msg_validate_spawn_out(&d) == 0,
	    "spawn out: stderr");
	d.fd = 3;
	tally_check(bus_msg_validate_spawn_out(&d) == -1,
	    "spawn out: fd 3 refused");
	d.fd = STDOUT_FILENO;
	d.n = BUS_SPAWN_CHUNK + 1;
	tally_check(bus_msg_validate_spawn_out(&d) == -1,
	    "spawn out: past the chunk refused");
	d.n = 3;
	tally_check(bus_msg_validate_spawn_out(&d) == -1,
	    "spawn out: bytes past n refused");
	memset(d.data + 3, 0, sizeof(d.data) - 3);
	tally_check(bus_msg_validate_spawn_out(&d) == 0,
	    "spawn out: n 3, zeros past it");
	d.fd = 0;
	tally_check(bus_msg_validate_ctl_arg(&d) == -1,
	    "ctl arg: an id refused");
	d.id = 0;
	tally_check(bus_msg_validate_spawn_in(&d) == -1 &&
	    bus_msg_validate_spawn_arg(&d) == -1,
	    "spawn in, arg: id 0 refused");
	tally_check(bus_msg_validate_ctl_arg(&d) == 0,
	    "ctl arg: id 0, its job not given yet");
	tally_check(bus_msg_validate_spawn_in(NULL) == -1 &&
	    bus_msg_validate_spawn_out(NULL) == -1 &&
	    bus_msg_validate_spawn_arg(NULL) == -1 &&
	    bus_msg_validate_ctl_arg(NULL) == -1, "spawn in, out, arg: NULL");

	tally_check(bus_msg_validate_spawn_taken(NULL) == -1,
	    "spawn taken: NULL");
	t.id = 5;
	t.n = BUS_SPAWN_WINDOW;
	tally_check(bus_msg_validate_spawn_taken(&t) == 0,
	    "spawn taken: a whole window");
	t.n = BUS_SPAWN_WINDOW + 1;
	tally_check(bus_msg_validate_spawn_taken(&t) == -1,
	    "spawn taken: past the window refused");
	t.n = 0;
	tally_check(bus_msg_validate_spawn_taken(&t) == -1,
	    "spawn taken: n 0 refused");
	t.n = 1;
	t.id = 0;
	tally_check(bus_msg_validate_spawn_taken(&t) == -1,
	    "spawn taken: id 0 refused");

	tally_check(bus_msg_validate_spawn_id(NULL) == -1, "spawn stop: NULL");
	si.id = 0;
	tally_check(bus_msg_validate_spawn_id(&si) == -1,
	    "spawn stop: id 0 refused");
	si.id = 1;
	tally_check(bus_msg_validate_spawn_id(&si) == 0,
	    "spawn stop: id 1");

	memset(&e, 0, sizeof(e));
	e.id = 9;
	e.status = 0x8b;	/* SIGSEGV, core */
	tally_check(bus_msg_validate_spawn_exit(&e, BUS_SPAWN_REFUSED) == 0,
	    "spawn exit: a wait status");
	e.status = 0x10000;
	tally_check(bus_msg_validate_spawn_exit(&e, BUS_SPAWN_REFUSED) == -1,
	    "spawn exit: a status past 16 bits refused");
	e.status = 0;
	e.flags = BUS_SPAWN_REFUSED;
	tally_check(bus_msg_validate_spawn_exit(&e, BUS_SPAWN_REFUSED) == 0,
	    "spawn exit: refused, no status");
	e.status = 1;
	tally_check(bus_msg_validate_spawn_exit(&e, BUS_SPAWN_REFUSED) == -1,
	    "spawn exit: refused with a status refused");
	e.status = 0;
	e.flags = BUS_SPAWN_LOST;
	tally_check(bus_msg_validate_spawn_exit(&e, BUS_SPAWN_REFUSED) == -1,
	    "spawn exit: a session that says LOST refused");
	tally_check(bus_msg_validate_spawn_exit(&e, BUS_SPAWN_FLAGS) == 0,
	    "spawn exit: the compositor's LOST to its client");
	e.flags = BUS_SPAWN_TIMEOUT;
	e.status = 0x9;		/* SIGKILL */
	tally_check(bus_msg_validate_spawn_exit(&e, BUS_SPAWN_FLAGS) == 0 &&
	    bus_msg_validate_spawn_exit(&e, BUS_SPAWN_REFUSED) == -1,
	    "spawn exit: TIMEOUT with a status, the compositor's alone");
	e.status = 0;
	e.flags = 0x8;
	tally_check(bus_msg_validate_spawn_exit(&e, BUS_SPAWN_FLAGS) == -1,
	    "spawn exit: an unknown flag refused");
	e.flags = 0;
	e.id = 0;
	tally_check(bus_msg_validate_spawn_exit(&e, BUS_SPAWN_FLAGS) == -1,
	    "spawn exit: id 0 refused");
	tally_check(bus_msg_validate_spawn_exit(NULL, BUS_SPAWN_FLAGS) == -1,
	    "spawn exit: NULL");
	{
		struct bus_spawn_done	sd = { 0x100 };

		tally_check(bus_msg_validate_spawn_done(&sd) == 0 &&
		    bus_msg_direction(BUS_MSG_SPAWN_DONE) ==
		    BUS_DIR_TO_COMPOSITOR,
		    "spawn done: a wait status, to the compositor");
		sd.status = 0x10000;
		tally_check(bus_msg_validate_spawn_done(&sd) == -1 &&
		    bus_msg_validate_spawn_done(NULL) == -1,
		    "spawn done: a status past 16 bits, NULL refused");
	}

	tally_check(bus_msg_direction(BUS_MSG_SPAWN_IN) == BUS_DIR_TO_SESSION &&
	    bus_msg_direction(BUS_MSG_SPAWN_JOB) == BUS_DIR_TO_SESSION &&
	    bus_msg_direction(BUS_MSG_SPAWN_ARG) == BUS_DIR_TO_SESSION &&
	    bus_msg_direction(BUS_MSG_SPAWN_OUT_TAKEN) == BUS_DIR_TO_SESSION &&
	    bus_msg_direction(BUS_MSG_SPAWN_STOP) == BUS_DIR_TO_SESSION &&
	    bus_msg_direction(BUS_MSG_SPAWN_OUT) == BUS_DIR_TO_COMPOSITOR &&
	    bus_msg_direction(BUS_MSG_SPAWN_IN_TAKEN) ==
	    BUS_DIR_TO_COMPOSITOR &&
	    bus_msg_direction(BUS_MSG_SPAWN_EXIT) == BUS_DIR_TO_COMPOSITOR,
	    "spawn: each job message's direction");
	tally_check(strcmp(bus_msg_type_name(BUS_MSG_SPAWN_EXIT),
	    "SPAWN_EXIT") == 0, "spawn: SPAWN_EXIT by name");
}

/*
 * A file opened in a disposable: OPEN's id, length and type bounded, the
 * type printable with no space; OPEN_DONE a refusal or nothing; each
 * message's direction.
 */
static void
test_open(void)
{
	struct bus_open		o;
	struct bus_spawn_exit	e;

	memset(&o, 0, sizeof(o));
	o.id = 1;
	o.len = BUS_OPEN_MAX;
	(void)strlcpy(o.type, "application/pdf", sizeof(o.type));
	tally_check(bus_msg_validate_open(&o) == 0,
	    "open: a type and BUS_OPEN_MAX bytes");
	o.len = 0;
	tally_check(bus_msg_validate_open(&o) == 0, "open: an empty file");
	o.len = BUS_OPEN_MAX + 1;
	tally_check(bus_msg_validate_open(&o) == -1,
	    "open: past BUS_OPEN_MAX refused");
	o.len = 1;
	o.id = 0;
	tally_check(bus_msg_validate_open(&o) == -1, "open: id 0 refused");
	o.id = 1;
	o.type[4] = ' ';
	tally_check(bus_msg_validate_open(&o) == -1,
	    "open: a space in the type refused");
	o.type[4] = '\n';
	tally_check(bus_msg_validate_open(&o) == -1,
	    "open: a control byte in the type refused");
	o.type[4] = 0x7f;
	tally_check(bus_msg_validate_open(&o) == -1,
	    "open: a byte past '~' in the type refused");
	memset(o.type, 0, sizeof(o.type));
	tally_check(bus_msg_validate_open(&o) == -1,
	    "open: an empty type refused");
	memset(o.type, 'a', sizeof(o.type));
	tally_check(bus_msg_validate_open(&o) == -1,
	    "open: a type with no NUL refused");
	memset(o.type, 0, sizeof(o.type));
	o.type[0] = 'a';
	o.type[2] = 'b';
	tally_check(bus_msg_validate_open(&o) == -1,
	    "open: bytes past the type's NUL refused");
	tally_check(bus_msg_validate_open(NULL) == -1, "open: NULL");
	memset(&o, 0, sizeof(o));
	(void)strlcpy(o.type, "text/plain", sizeof(o.type));
	tally_check(bus_msg_validate_open_own(&o) == 0,
	    "open own: a type, id and len 0");
	o.id = 1;
	tally_check(bus_msg_validate_open_own(&o) == -1,
	    "open own: an id refused");
	o.id = 0;
	o.len = 1;
	tally_check(bus_msg_validate_open_own(&o) == -1,
	    "open own: a length refused");
	o.len = 0;
	o.type[4] = ' ';
	tally_check(bus_msg_validate_open_own(&o) == -1,
	    "open own: a bad type refused");
	tally_check(bus_msg_validate_open_own(NULL) == -1, "open own: NULL");

	memset(&e, 0, sizeof(e));
	e.id = 1;
	tally_check(bus_msg_validate_open_done(&e) == 0,
	    "open done: opened");
	e.flags = BUS_SPAWN_REFUSED;
	tally_check(bus_msg_validate_open_done(&e) == 0,
	    "open done: refused");
	e.flags = BUS_SPAWN_LOST;
	tally_check(bus_msg_validate_open_done(&e) == -1,
	    "open done: LOST refused, the compositor's word is REFUSED");
	e.flags = 0;
	e.status = 1;
	tally_check(bus_msg_validate_open_done(&e) == -1,
	    "open done: a status refused");
	e.status = 0;
	e.flags = BUS_SPAWN_REFUSED | BUS_OPEN_NO_VIEWER;
	tally_check(bus_msg_validate_open_done(&e) == 0,
	    "open done: refused, no viewer");
	e.flags = BUS_OPEN_NO_VIEWER;
	tally_check(bus_msg_validate_open_done(&e) == -1,
	    "open done: no viewer and not refused refused");
	e.flags = 0;
	e.id = 0;
	tally_check(bus_msg_validate_open_done(&e) == -1,
	    "open done: id 0 refused");
	tally_check(bus_msg_validate_open_done(NULL) == -1, "open done: NULL");

	tally_check(bus_msg_direction(BUS_MSG_OPEN) ==
	    BUS_DIR_TO_COMPOSITOR &&
	    bus_msg_direction(BUS_MSG_OPEN_DATA) == BUS_DIR_TO_COMPOSITOR &&
	    bus_msg_direction(BUS_MSG_FILE_TAKEN) == BUS_DIR_TO_COMPOSITOR &&
	    bus_msg_direction(BUS_MSG_OPEN_TAKEN) == BUS_DIR_TO_SESSION &&
	    bus_msg_direction(BUS_MSG_OPEN_DONE) == BUS_DIR_TO_SESSION &&
	    bus_msg_direction(BUS_MSG_FILE_IN) == BUS_DIR_TO_SESSION &&
	    bus_msg_direction(BUS_MSG_OPEN_HERE) == BUS_DIR_TO_SESSION &&
	    bus_msg_direction(BUS_MSG_FILE_FAILED) == BUS_DIR_TO_COMPOSITOR &&
	    bus_msg_direction(BUS_MSG_OPEN_OWN) == BUS_DIR_TO_COMPOSITOR,
	    "open: each message's direction");
	tally_check(strcmp(bus_msg_type_name(BUS_MSG_FILE_IN), "FILE_IN") ==
	    0 && bus_msg_payload_len(BUS_MSG_OPEN, NULL) == sizeof(o),
	    "open: FILE_IN by name, OPEN's size");
}

/*
 * SPAWN_OWN: what one of the four; a name for FILE_IN alone, of the
 * safe bytes, no dot first, NUL-terminated, zeros after.
 */
static void
test_spawn_own(void)
{
	struct bus_spawn_own	o;
	uint64_t		w;
	int			ok;

	memset(&o, 0, sizeof(o));
	o.id = 1;
	for (w = BUS_OWN_FILE_OUT, ok = 1; w <= BUS_OWN_CLIP_IN; w++) {
		o.what = w;
		memset(o.name, 0, sizeof(o.name));
		if (w == BUS_OWN_FILE_IN)
			(void)strlcpy(o.name, "Vm1_dsp.1-20261206-101010",
			    sizeof(o.name));
		ok &= bus_msg_validate_spawn_own(&o) == 0;
	}
	tally_check(ok, "spawn own: each of the four, FILE_IN with a name");
	o.what = 0;
	tally_check(bus_msg_validate_spawn_own(&o) == -1,
	    "spawn own: what 0 refused");
	o.what = BUS_OWN_CLIP_IN + 1;
	tally_check(bus_msg_validate_spawn_own(&o) == -1,
	    "spawn own: what past CLIP_IN refused");
	o.what = BUS_OWN_FILE_IN;
	o.id = 0;
	tally_check(bus_msg_validate_spawn_own(&o) == -1,
	    "spawn own: id 0 refused");
	o.id = 1;
	memset(o.name, 0, sizeof(o.name));
	tally_check(bus_msg_validate_spawn_own(&o) == -1,
	    "spawn own: FILE_IN with no name refused");
	(void)strlcpy(o.name, "a", sizeof(o.name));
	o.what = BUS_OWN_FILE_OUT;
	tally_check(bus_msg_validate_spawn_own(&o) == -1,
	    "spawn own: a name with FILE_OUT refused");
	o.what = BUS_OWN_FILE_IN;
	(void)strlcpy(o.name, "a~/x", sizeof(o.name));
	tally_check(bus_msg_validate_spawn_own(&o) == -1,
	    "spawn own: a name with a tilde or a slash refused");
	(void)strlcpy(o.name, ".x", sizeof(o.name));
	tally_check(bus_msg_validate_spawn_own(&o) == -1,
	    "spawn own: a name with a dot first refused");
	memset(o.name, 'a', sizeof(o.name));
	tally_check(bus_msg_validate_spawn_own(&o) == -1,
	    "spawn own: a name with no NUL refused");
	memset(o.name, 0, sizeof(o.name));
	o.name[0] = 'a';
	o.name[2] = 'b';
	tally_check(bus_msg_validate_spawn_own(&o) == -1,
	    "spawn own: bytes past the name's NUL refused");
	tally_check(bus_msg_validate_spawn_own(NULL) == -1,
	    "spawn own: NULL");
	tally_check(bus_msg_direction(BUS_MSG_SPAWN_OWN) ==
	    BUS_DIR_TO_SESSION && strcmp(bus_msg_type_name(
	    BUS_MSG_SPAWN_OWN), "SPAWN_OWN") == 0 &&
	    bus_msg_payload_len(BUS_MSG_SPAWN_OWN, NULL) == sizeof(o),
	    "spawn own: to the session, by name, its size");
}

/*
 * The control socket's messages: a session's row, a spawn and its
 * words, the quoting into a session's command, a request's end;
 * each bound refused, and none of them a bus message.
 */
static void
test_ctl_records(void)
{
	struct bus_ctl_session	cs;
	struct bus_ctl_spawn	sp;
	struct bus_ctl_read	cr;
	struct bus_ctl_done	cd;
	struct bus_ctl_wait	cw;
	char			 cmd[BUS_SPAWN_CMD_MAX], big[300];
	char			*av[2];

	tally_check(bus_msg_validate_ctl_session(NULL) == -1,
	    "ctl session: NULL");
	memset(&cs, 0, sizeof(cs));
	tally_check(bus_msg_validate_ctl_session(&cs) == -1,
	    "ctl session: no name refused");
	memset(cs.name, 'n', sizeof(cs.name));
	tally_check(bus_msg_validate_ctl_session(&cs) == -1,
	    "ctl session: a name with no NUL refused");
	memset(&cs, 0, sizeof(cs));
	strlcpy(cs.name, "host", sizeof(cs.name));
	cs.kind = BUS_CTL_KIND_NONE;
	tally_check(bus_msg_validate_ctl_session(&cs) == 0,
	    "ctl session: host, no kind, down");
	strlcpy(cs.name, "dev-a", sizeof(cs.name));
	cs.kind = BUS_CTL_KIND_VM;
	cs.up = 1;
	tally_check(bus_msg_validate_ctl_session(&cs) == 0,
	    "ctl session: dev-a, a VM, up");
	cs.kind = BUS_CTL_KIND_SHAPE;
	tally_check(bus_msg_validate_ctl_session(&cs) == 0,
	    "ctl session: a shape");
	cs.kind = BUS_CTL_KIND_SHAPE + 1;
	tally_check(bus_msg_validate_ctl_session(&cs) == -1,
	    "ctl session: an unknown kind refused");
	cs.kind = BUS_CTL_KIND_CONTAINER;
	cs.up = 2;
	tally_check(bus_msg_validate_ctl_session(&cs) == -1,
	    "ctl session: up past 1 refused");
	cs.up = 0;
	cs.name[10] = 'x';
	tally_check(bus_msg_validate_ctl_session(&cs) == -1,
	    "ctl session: bytes past the name refused");

	memset(&sp, 0, sizeof(sp));
	strlcpy(sp.session, "dev-a", sizeof(sp.session));
	sp.argc = 3;
	sp.len = 15;
	sp.in = 1;
	tally_check(bus_msg_validate_ctl_spawn(&sp) == 0,
	    "ctl spawn: three words, 15 bytes, stdin");
	sp.in = 2;
	tally_check(bus_msg_validate_ctl_spawn(&sp) == -1,
	    "ctl spawn: in past 1 refused");
	sp.in = 0;
	sp.argc = 0;
	tally_check(bus_msg_validate_ctl_spawn(&sp) == -1,
	    "ctl spawn: argc 0 refused");
	sp.argc = 16;
	tally_check(bus_msg_validate_ctl_spawn(&sp) == -1,
	    "ctl spawn: more words than bytes refused");
	sp.argc = 1;
	sp.len = BUS_SPAWN_ARGV_MAX + 1;
	tally_check(bus_msg_validate_ctl_spawn(&sp) == -1,
	    "ctl spawn: past BUS_SPAWN_ARGV_MAX refused");
	sp.len = 0;
	tally_check(bus_msg_validate_ctl_spawn(&sp) == -1,
	    "ctl spawn: no bytes refused");
	sp.len = 1;
	memset(sp.session, 0, sizeof(sp.session));
	tally_check(bus_msg_validate_ctl_spawn(&sp) == -1,
	    "ctl spawn: no session refused");
	tally_check(bus_msg_validate_ctl_spawn(NULL) == -1,
	    "ctl spawn: NULL");
	sp.job = 4;
	tally_check(bus_msg_validate_ctl_spawn(&sp) == 0,
	    "ctl spawn: in job 4's session, no session named");
	strlcpy(sp.session, "dev-a", sizeof(sp.session));
	tally_check(bus_msg_validate_ctl_spawn(&sp) == -1,
	    "ctl spawn: a job and a session refused");
	sp.job = 0;

	memset(&cr, 0, sizeof(cr));
	tally_check(bus_msg_validate_ctl_read(NULL) == -1, "ctl read: NULL");
	cr.job = 3;
	tally_check(bus_msg_validate_ctl_read(&cr) == -1,
	    "ctl read: no kind refused");
	strlcpy(cr.kind, "files", sizeof(cr.kind));
	tally_check(bus_msg_validate_ctl_read(&cr) == 0,
	    "ctl read: job 3's files");
	cr.job = 0;
	tally_check(bus_msg_validate_ctl_read(&cr) == -1,
	    "ctl read: job 0 refused");

	tally_check(bus_spawn_words("agent\0-p\0it's\0", 14, 3) == 0,
	    "spawn words: three");
	tally_check(bus_spawn_words("a\0\0b\0", 5, 3) == 0,
	    "spawn words: an empty word among them");
	tally_check(bus_spawn_words("agent\0-p\0it's\0", 14, 2) == -1 &&
	    bus_spawn_words("agent\0-p\0it's\0", 14, 4) == -1,
	    "spawn words: an argc not theirs refused");
	tally_check(bus_spawn_words("agent\0-p", 8, 2) == -1,
	    "spawn words: a last word with no NUL refused");
	tally_check(bus_spawn_words(NULL, 1, 1) == -1 &&
	    bus_spawn_words("", 0, 0) == -1, "spawn words: none refused");
	memset(big, 'b', sizeof(big) - 1);
	big[sizeof(big) - 1] = '\0';

	av[0] = (char *)"echo";
	av[1] = (char *)"it's $HOME";
	tally_check(bus_spawn_cmd(cmd, 2, av) == 0 &&
	    strcmp(cmd, "'echo' 'it'\\''s $HOME'") == 0,
	    "spawn cmd: each word quoted, a quote inside escaped");
	av[1] = big;
	tally_check(bus_spawn_cmd(cmd, 2, av) == -1 && cmd[0] == '\0',
	    "spawn cmd: past BUS_SPAWN_CMD_MAX refused, no command");
	memset(big, 'c', BUS_SPAWN_CMD_MAX - 3);
	big[BUS_SPAWN_CMD_MAX - 3] = '\0';
	av[0] = big;
	tally_check(bus_spawn_cmd(cmd, 1, av) == 0 &&
	    strlen(cmd) == BUS_SPAWN_CMD_MAX - 1,
	    "spawn cmd: 255 bytes quoted fit");
	big[BUS_SPAWN_CMD_MAX - 3] = 'c';
	big[BUS_SPAWN_CMD_MAX - 2] = '\0';
	tally_check(bus_spawn_cmd(cmd, 1, av) == -1,
	    "spawn cmd: 256 bytes quoted do not");
	tally_check(bus_spawn_cmd(cmd, 0, av) == -1,
	    "spawn cmd: no words refused");

	tally_check(bus_msg_validate_ctl_done(NULL) == -1, "ctl done: NULL");
	memset(&cd, 0, sizeof(cd));
	tally_check(bus_msg_validate_ctl_done(&cd) == 0, "ctl done: ok");
	cd.code = BUS_CTL_CODE_MAX + 1;
	tally_check(bus_msg_validate_ctl_done(&cd) == -1,
	    "ctl done: an unknown code refused");
	cd.code = BUS_CTL_ENOJOB;
	memset(cd.why, 'w', sizeof(cd.why));
	tally_check(bus_msg_validate_ctl_done(&cd) == -1,
	    "ctl done: a line with no NUL refused");

	tally_check(bus_msg_validate_ctl_wait(NULL) == -1, "ctl wait: NULL");
	memset(&cw, 0, sizeof(cw));
	cw.id = 1;
	cw.pid = 42;
	(void)strlcpy(cw.exe, "/usr/bin/scrotwmctl", sizeof(cw.exe));
	tally_check(bus_msg_validate_ctl_wait(&cw) == 0, "ctl wait: ok");
	cw.id = 0;
	tally_check(bus_msg_validate_ctl_wait(&cw) == -1,
	    "ctl wait: client 0 refused");
	cw.id = 1;
	cw.pid = 0;
	tally_check(bus_msg_validate_ctl_wait(&cw) == -1,
	    "ctl wait: pid 0 refused");
	cw.pid = (uint64_t)INT_MAX + 1;
	tally_check(bus_msg_validate_ctl_wait(&cw) == -1,
	    "ctl wait: a pid past INT_MAX refused");
	cw.pid = 42;
	cw.exe[sizeof(cw.exe) - 1] = 'x';
	tally_check(bus_msg_validate_ctl_wait(&cw) == -1,
	    "ctl wait: a byte after the program's NUL refused");
	memset(cw.exe, 0, sizeof(cw.exe));
	tally_check(bus_msg_validate_ctl_wait(&cw) == -1,
	    "ctl wait: no program refused");
	tally_check(bus_msg_direction(BUS_MSG_CTL_APPROVE) ==
	    BUS_DIR_CTL_TO_SERVER && bus_msg_direction(BUS_MSG_CTL_REFUSE) ==
	    BUS_DIR_CTL_TO_SERVER && bus_msg_direction(BUS_MSG_CTL_WAITS) ==
	    BUS_DIR_CTL_TO_SERVER && bus_msg_direction(BUS_MSG_CTL_WAIT) ==
	    BUS_DIR_CTL_TO_CLIENT, "ctl: the approval's messages, each way");

	tally_check(bus_msg_direction(BUS_MSG_CTL_SPAWN) ==
	    BUS_DIR_CTL_TO_SERVER &&
	    bus_msg_direction(BUS_MSG_CTL_EXIT) == BUS_DIR_CTL_TO_CLIENT &&
	    !(bus_msg_direction(BUS_MSG_CTL_SPAWN) & (BUS_DIR_TO_SESSION |
	    BUS_DIR_TO_COMPOSITOR)) &&
	    !(bus_msg_direction(BUS_MSG_SPAWN) & (BUS_DIR_CTL_TO_SERVER |
	    BUS_DIR_CTL_TO_CLIENT)),
	    "ctl: no control message is a bus message, nor the other way");
	tally_check((bus_msg_direction(BUS_MSG_HELLO) &
	    BUS_DIR_CTL_TO_SERVER) && (bus_msg_direction(BUS_MSG_HELLO_ACK) &
	    BUS_DIR_CTL_TO_CLIENT),
	    "ctl: the handshake goes on the control socket");
}

int
main(void)
{
	tally_plan(571);
	fprintf(stderr, "--- test_bus_msg ---\n");

	test_payload_len_known();
	test_payload_len_clipboard();
	test_payload_len_unknown();
	test_type_name();
	test_validate_good();
	test_validate_bad();
	test_struct_sanity();
	test_msg_union();
	test_direction();
	test_validate_surface_create();
	test_validate_surface_meta();
	test_validate_surface_request();
	test_validate_menu();
	test_validate_output_size();
	test_validate_clip_sync();
	test_validate_keymap();
	test_validate_shm_create();
	test_validate_buf_range();
	test_validate_frame_damage();
	test_net_port_records();
	test_net_time_record();
	test_net_wifi_records();
	test_net_uplink();
	test_net_stats();
	test_net_uplink_mode();
	test_dev_records();
	test_dev_input();
	test_dev_link();
	test_buf_records();
	test_buf_give_records();
	test_scene();
	test_scene_bounds();
	test_buf_bounds();
	test_spawn_job();
	test_open();
	test_spawn_own();
	test_ctl_records();

	return (tally_done());
}

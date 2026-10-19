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
 * fuzz_vkr_cs -- libFuzzer harness for vkr's decoder, Venus's in
 * virglrenderer (doc/design-vmm-gfx.md, "The fuzzers"): the guest's
 * command streams decoded while a second thread writes the blob that
 * holds them, as a guest writes its mapped host blob.  vkr_cs.c and
 * vkr_transport.c as virglrenderer.patch leaves them, built from the
 * pinned source with this harness (regress/Makefile), so the stream copy
 * (decision 14) is the code under test; every other command's dispatch
 * is a stub that counts it and does nothing (fuzz_vkr_cs_stubs.h, made
 * from the protocol's own list), and no Vulkan driver is in reach.
 *
 * The context is vkr's own struct, as vkr_context_create would leave it
 * for the decoder: its objects are any id whose bits 8 and up name a
 * VkObjectType (the table's search is this file's), and it holds two
 * blobs, 1 the stream's and 2 one a reply stream may name.  Each input:
 *
 *	u8	flags	bit 0: the stream 4 bytes past its blob's end;
 *			bit 1: blob 1 a large one, VKR_CS_COPY_BASE and
 *			BLOB_SIZE bytes, and the stream the whole of it,
 *			past the copy's base; bit 2: the stream the whole
 *			of its blob
 *	u8	nw	the writer's script, nw writes, each:
 *			u16 offset, u8 len, len bytes
 *	u16	slen	the stream's length, little-endian, then its bytes,
 *			at offset 0 of blob 1; with bit 1 or 2 and slen 0,
 *			blob 1 is whole commands instead, FILL_LEN bytes
 *			each, vkCmdUpdateBuffer of one buffer's bytes
 *	the rest	the context's own commands
 *
 * The context is given vkExecuteCommandStreamsMESA of blob 1's stream,
 * then the rest, as vkr_context_submit_cmd gives a SUBMIT; the writer
 * runs its script over blob 1's first BLOB_SIZE bytes again and again
 * until the submit is done.  Whatever comes: no ASan or UBSan report;
 * no command dispatched while the decoder's cursor is inside blob 1, a
 * stream decoded in place, not from its copy (stub, below); a stream
 * past its blob ends the context (its fatal flag), with no command of
 * it dispatched, while this process, as vmm-gfx would, goes on; a
 * stream the whole of its blob, not past it, is not refused; one of
 * whole commands, with no writer and no rest, has every command
 * dispatched from the copy, to its last, and the context not ended, so
 * the copy holds the whole stream when it is past the base; and once
 * the submit is done, no copy larger than the base is kept.  Anything
 * else is a bug, and BUG says what before abort(), on a copy of stderr
 * that -close_fd_mask=2, which quiets vkr's lines, leaves open.
 */

#include "vkr_context.h"
#include "vkr_ring.h"
#include "vkr_transport.h"
#include "venus-protocol/vn_protocol_renderer_dispatches.h"

#include <err.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define F_PAST		0x01
#define F_GROW		0x02
#define F_WHOLE		0x04
#define BLOB_SIZE	(64 * 1024)
#define BIG_SIZE	(VKR_CS_COPY_BASE + BLOB_SIZE)
#define REPLY_SIZE	4096
#define RES_STREAM	1
#define RES_REPLY	2
#define OBJS		256
#define EXEC_LEN	64		/* the stream's command, encoded */
#define FILL_LEN	4096		/* a fill command, encoded */
#define FILL_HDR	48		/* its fields before its data */
#define FILL_CMDBUF	0x601		/* type 6, a command buffer */
#define FILL_BUFFER	0x901		/* type 9, a buffer */
#define SUBMIT_MAX	(EXEC_LEN + 65536)

/* A bug: what broke, said, then abort. */
#define BUG(s) do {							\
	(void)dprintf(errfd, "fuzz_vkr_cs: %s\n", (s));			\
	abort();							\
} while (0)

int	LLVMFuzzerTestOneInput(const uint8_t *, size_t);
int	LLVMFuzzerInitialize(int *, char ***);

static struct vkr_context	 ctx;
static struct vkr_resource	 res_stream, res_big, res_reply;
static struct vkr_resource	*stream_res;	/* blob 1: either */
static struct vkr_object	 objs[OBJS];
static struct hash_entry	 found;
static char			 obj_tag, res_tag;
static uint64_t			 stub_calls;
static int			 refused;	/* vkr refused a stream */
static int			 errfd = STDERR_FILENO;	/* stderr, kept */
static const char		*forcebug;	/* SWM_FUZZ_BUG: BUG on each */

/* The writer's script and its state. */
static const uint8_t	*script;
static size_t		 script_len;
static atomic_int	 writing;

/*
 * A command of the stream is decoded from the copy: the decoder's cursor
 * inside blob 1 is the stream decoded in place, as the writer writes it.
 * Venus's decoders bound every read, so no sanitizer sees that.
 */
static void
stub(struct vn_dispatch_context *d)
{
	struct vkr_cs_decoder	*dec = (struct vkr_cs_decoder *)d->decoder;
	uintptr_t		 cur;

	cur = (uintptr_t)dec->cur;
	if (cur - (uintptr_t)stream_res->u.data < stream_res->size)
		BUG("a command decoded in place, not from the copy");
	stub_calls++;
}

#include "fuzz_vkr_cs_stubs.h"

/*
 * The context's two tables, vkr's hash tables in its own build: an
 * object of every id whose type, bits 8 and up, is not UNKNOWN; the two
 * blobs by their ids.
 */
struct hash_entry *
_mesa_hash_table_search(struct hash_table *ht, const void *key)
{
	struct vkr_object	*o;
	uint64_t		 id;
	uint32_t		 res;

	if (ht == (struct hash_table *)&obj_tag) {
		memcpy(&id, key, sizeof(id));
		if ((id >> 8) == 0 || (id >> 8) > INT32_MAX)
			return (NULL);
		o = &objs[id & (OBJS - 1)];
		memset(o, 0, sizeof(*o));
		o->type = (VkObjectType)(id >> 8);
		o->id = id;
		found.data = o;
	} else if (ht == (struct hash_table *)&res_tag) {
		memcpy(&res, key, sizeof(res));
		if (res == RES_STREAM)
			found.data = stream_res;
		else if (res == RES_REPLY)
			found.data = &res_reply;
		else
			return (NULL);
	} else
		BUG("a search of a table the context does not have");
	found.key = key;
	return (&found);
}

/*
 * vkr's own, in files this harness does not build.  Its log says when
 * it refuses a stream (vkr_transport.c): the one place it does.
 */
void
vkr_log(const char *fmt, ...)
{
	static const char	bad[] =
	    "failed to execute command streams: invalid stream";

	if (strncmp(fmt, bad, sizeof(bad) - 1) == 0)
		refused = 1;
}

bool
vkr_context_ring_monitor_init(struct vkr_context *c, uint32_t period)
{
	(void)c;
	(void)period;
	return (false);
}

bool
vkr_context_wait_ring_seqno(struct vkr_context *c, struct vkr_ring *ring,
    uint64_t seqno)
{
	(void)c;
	(void)ring;
	(void)seqno;
	return (false);
}

/* No ring is ever made: vkCreateRingMESA fails, and the context with it. */
struct vkr_ring *
vkr_ring_create(const struct vkr_ring_layout *layout, struct vkr_context *c,
    uint64_t idle_timeout)
{
	(void)layout;
	(void)c;
	(void)idle_timeout;
	return (NULL);
}

void
vkr_ring_destroy(struct vkr_ring *ring)
{
	(void)ring;
	BUG("a ring destroyed that was never made");
}

void
vkr_ring_start(struct vkr_ring *ring)
{
	(void)ring;
	BUG("a ring started that was never made");
}

bool
vkr_ring_stop(struct vkr_ring *ring)
{
	(void)ring;
	BUG("a ring stopped that was never made");
}

void
vkr_ring_notify(struct vkr_ring *ring)
{
	(void)ring;
	BUG("a ring notified that was never made");
}

bool
vkr_ring_write_extra(struct vkr_ring *ring, size_t offset, uint32_t val)
{
	(void)ring;
	(void)offset;
	(void)val;
	BUG("a ring's extra written that was never made");
}

void
vkr_ring_submit_virtqueue_seqno(struct vkr_ring *ring, uint64_t seqno)
{
	(void)ring;
	(void)seqno;
	BUG("a ring's seqno submitted that was never made");
}

bool
vkr_ring_wait_virtqueue_seqno(struct vkr_ring *ring, uint64_t seqno)
{
	(void)ring;
	(void)seqno;
	BUG("a ring waited on that was never made");
}

/* The guest, writing blob 1 while vkr reads it. */
static void *
writer(void *arg)
{
	size_t	 off, at, len;

	(void)arg;
	while (atomic_load(&writing)) {
		for (at = 0; at + 3 <= script_len; at += 3 + len) {
			off = (size_t)script[at] |
			    (size_t)script[at + 1] << 8;
			off %= BLOB_SIZE;
			len = script[at + 2];
			if (len > script_len - at - 3)
				len = script_len - at - 3;
			if (len > BLOB_SIZE - off)
				len = BLOB_SIZE - off;
			memcpy(stream_res->u.data + off, script + at + 3, len);
		}
	}
	return (NULL);
}

static uint8_t *
put32(uint8_t *p, uint32_t v)
{
	memcpy(p, &v, sizeof(v));
	return (p + sizeof(v));
}

static uint8_t *
put64(uint8_t *p, uint64_t v)
{
	memcpy(p, &v, sizeof(v));
	return (p + sizeof(v));
}

/* vkExecuteCommandStreamsMESA of one stream: blob 1, offset 0, size. */
static void
exec_stream(uint8_t *p, uint64_t size)
{
	p = put32(p, VK_COMMAND_TYPE_vkExecuteCommandStreamsMESA_EXT);
	p = put32(p, 0);		/* flags */
	p = put32(p, 1);		/* streamCount */
	p = put64(p, 1);		/* pStreams */
	p = put32(p, RES_STREAM);
	p = put64(p, 0);		/* offset */
	p = put64(p, size);
	p = put64(p, 0);		/* pReplyPositions */
	p = put32(p, 0);		/* dependencyCount */
	p = put64(p, 0);		/* pDependencies */
	(void)put32(p, 0);		/* flags */
}

/*
 * Blob 1 whole commands: vkCmdUpdateBuffer, its data in the stream,
 * so each is FILL_LEN bytes and its decode reads them in place.
 */
static void
fill(uint8_t *p, size_t size)
{
	uint8_t	*q;
	size_t	 at;

	for (at = 0; at + FILL_LEN <= size; at += FILL_LEN) {
		q = put32(p + at, VK_COMMAND_TYPE_vkCmdUpdateBuffer_EXT);
		q = put32(q, 0);		/* flags */
		q = put64(q, FILL_CMDBUF);
		q = put64(q, FILL_BUFFER);
		q = put64(q, 0);		/* dstOffset */
		q = put64(q, FILL_LEN - FILL_HDR);	/* dataSize */
		(void)put64(q, FILL_LEN - FILL_HDR);	/* its array */
	}
}

/*
 * libFuzzer's -close_fd_mask=2 puts /dev/null over stderr once this
 * returns, to quiet vkr's lines; BUG's go to a copy made first.
 */
int
LLVMFuzzerInitialize(int *argc, char ***argv)
{
	(void)argc;
	(void)argv;
	if ((errfd = dup(STDERR_FILENO)) == -1)
		err(1, "dup");
	forcebug = getenv("SWM_FUZZ_BUG");
	ctx.object_table = (struct hash_table *)&obj_tag;
	ctx.resource_table = (struct hash_table *)&res_tag;
	list_inithead(&ctx.rings);
	if (mtx_init(&ctx.ring_mutex, mtx_plain) != thrd_success ||
	    mtx_init(&ctx.object_mutex, mtx_plain) != thrd_success ||
	    mtx_init(&ctx.resource_mutex, mtx_plain) != thrd_success ||
	    mtx_init(&ctx.wait_ring.mutex, mtx_plain) != thrd_success ||
	    cnd_init(&ctx.wait_ring.cond) != thrd_success ||
	    vkr_cs_decoder_init(&ctx.decoder, &ctx) != 0 ||
	    vkr_cs_encoder_init(&ctx.encoder, &ctx.cs_fatal_error) != 0)
		BUG("the context would not start");
	ctx.dispatch.data = &ctx;
	ctx.dispatch.encoder = (struct vn_cs_encoder *)&ctx.encoder;
	ctx.dispatch.decoder = (struct vn_cs_decoder *)&ctx.decoder;
	stubs_set(&ctx.dispatch);
	vkr_context_init_transport_dispatch(&ctx);

	res_stream.res_id = RES_STREAM;
	res_stream.fd_type = VIRGL_RESOURCE_FD_SHM;
	res_stream.size = BLOB_SIZE;
	res_reply.res_id = RES_REPLY;
	res_reply.fd_type = VIRGL_RESOURCE_FD_SHM;
	res_reply.size = REPLY_SIZE;
	res_big.res_id = RES_STREAM;
	res_big.fd_type = VIRGL_RESOURCE_FD_SHM;
	res_big.size = BIG_SIZE;
	if ((res_stream.u.data = calloc(1, BLOB_SIZE)) == NULL ||
	    (res_big.u.data = calloc(1, BIG_SIZE)) == NULL ||
	    (res_reply.u.data = calloc(1, REPLY_SIZE)) == NULL)
		BUG("no blobs");
	stream_res = &res_stream;
	return (0);
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	static uint8_t	 submit[SUBMIT_MAX];
	pthread_t	 t;
	uint64_t	 slen;
	size_t		 off, at, rest, len;
	uint8_t		 flags, nw;
	int		 filled, w = 0;

	if (forcebug != NULL)
		BUG(forcebug);

	if (size < 4)
		return (0);
	flags = data[0];
	nw = data[1];
	/* The script: whole writes only, nw of them at most. */
	for (off = 2, at = 0; at < nw && off + 3 <= size; at++) {
		len = 3 + (size_t)data[off + 2];
		off += len < size - off ? len : size - off;
	}
	script = data + 2;
	script_len = off - 2;
	if (off + 2 > size)
		return (0);
	slen = (uint64_t)data[off] | (uint64_t)data[off + 1] << 8;
	off += 2;
	/*
	 * Blob 1: the small one, or the large one past the copy's base; the
	 * stream's bytes first, so a decode of it would dispatch; or, for
	 * a stream the whole of it given no bytes, whole commands.
	 */
	stream_res = (flags & F_GROW) ? &res_big : &res_stream;
	len = slen < size - off ? slen : size - off;
	memset(stream_res->u.data, 0, stream_res->size);
	memcpy(stream_res->u.data, data + off, len);
	filled = slen == 0 && (flags & (F_GROW | F_WHOLE)) != 0;
	if (filled)
		fill(stream_res->u.data, stream_res->size);
	off += len;
	rest = size - off < sizeof(submit) - EXEC_LEN ? size - off :
	    sizeof(submit) - EXEC_LEN;
	if (flags & (F_GROW | F_WHOLE))
		slen = stream_res->size;
	if (flags & F_PAST)
		slen = stream_res->size + 4;
	exec_stream(submit, slen);
	memcpy(submit + EXEC_LEN, data + off, rest);

	ctx.cs_fatal_error = false;
	stub_calls = 0;
	refused = 0;
	vkr_cs_encoder_set_stream(&ctx.encoder, NULL, 0, 0);
	if (script_len > 0) {
		atomic_store(&writing, 1);
		if (pthread_create(&t, NULL, writer, NULL) != 0)
			BUG("no writer");
		w = 1;
	}
	/* As vkr_context_submit_cmd decodes a SUBMIT. */
	vkr_cs_decoder_set_buffer_stream(&ctx.decoder, submit, EXEC_LEN + rest);
	while (vkr_cs_decoder_has_command(&ctx.decoder)) {
		vn_dispatch_command(&ctx.dispatch);
		if (vkr_context_get_fatal(&ctx))
			break;
	}
	vkr_cs_decoder_reset(&ctx.decoder);
	if (w) {
		atomic_store(&writing, 0);
		(void)pthread_join(t, NULL);
	}
	if ((flags & F_PAST) && (!refused || !vkr_context_get_fatal(&ctx) ||
	    stub_calls != 0))
		BUG("a stream past its blob did not end the context, or was "
		    "decoded");
	if (!(flags & F_PAST) && (flags & (F_GROW | F_WHOLE)) && refused)
		BUG("a stream the whole of its blob was refused");
	if (filled && !(flags & F_PAST) && script_len == 0 && rest == 0 &&
	    (vkr_context_get_fatal(&ctx) ||
	    stub_calls != stream_res->size / FILL_LEN))
		BUG("a stream of whole commands, the whole of its blob, "
		    "not decoded whole");
	if (ctx.decoder.stream_copy_size > VKR_CS_COPY_BASE)
		BUG("a copy grown past the base outlived its streams");
	return (0);
}

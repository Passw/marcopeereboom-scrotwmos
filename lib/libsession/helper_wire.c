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
 * helper_wire — serialize/deserialize session_config for the privsep
 * helper wire format.  Used by both the compositor (serialize) and
 * the helper binary (deserialize).
 */

#include "lib/libsession/helper.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Append a NUL-terminated string to the string table buffer.
 * Returns 0 on success, -1 if the buffer would overflow.
 */
static int
strtab_append(uint8_t *buf, size_t bufsz, size_t *off, const char *s)
{
	size_t	len;

	if (s == NULL)
		s = "";
	len = strlen(s) + 1;	/* include NUL */
	if (*off + len > bufsz)
		return (-1);
	memcpy(buf + *off, s, len);
	*off += len;
	return (0);
}

/*
 * Read the next NUL-terminated string from the string table.
 * Returns a pointer into the buffer, or NULL on overrun.
 */
static const char *
strtab_next(const uint8_t *buf, size_t bufsz, size_t *off)
{
	const char	*s;
	size_t		 start;

	start = *off;
	if (start >= bufsz)
		return (NULL);

	s = (const char *)(buf + start);

	/* Scan for NUL within bounds. */
	while (*off < bufsz && buf[*off] != '\0')
		(*off)++;

	if (*off >= bufsz)
		return (NULL);	/* no NUL found */

	(*off)++;	/* skip past NUL */
	return (s);
}

int
helper_req_serialize(const struct session_config *cfg,
    struct helper_req *hdr, uint8_t **strtab, size_t *strtab_len)
{
	uint8_t	*buf;
	size_t	 bufsz, off;
	int	 i, nargv;

	if (cfg == NULL || hdr == NULL || strtab == NULL || strtab_len == NULL)
		return (-1);

	/* Count argv entries if custom mode. */
	nargv = 0;
	if (cfg->argv != NULL) {
		while (cfg->argv[nargv] != NULL)
			nargv++;
	}

	/*
	 * Estimate string table size.  Overestimate is fine — we
	 * allocate once and report exact size.
	 */
	bufsz = 0;
	bufsz += (cfg->name ? strlen(cfg->name) : 0) + 1;
	bufsz += (cfg->rootfs ? strlen(cfg->rootfs) : 0) + 1;
	bufsz += (cfg->image ? strlen(cfg->image) : 0) + 1;
	bufsz += (cfg->home ? strlen(cfg->home) : 0) + 1;
	bufsz += (cfg->daemon_path ? strlen(cfg->daemon_path) : 0) + 1;
	bufsz += (cfg->kernel_path ? strlen(cfg->kernel_path) : 0) + 1;
	bufsz += (cfg->initrd_path ? strlen(cfg->initrd_path) : 0) + 1;
	bufsz += (cfg->disk_path ? strlen(cfg->disk_path) : 0) + 1;
	bufsz += (cfg->share_dir ? strlen(cfg->share_dir) : 0) + 1;
	for (i = 0; i < cfg->nmounts; i++) {
		bufsz += (cfg->mounts[i].src ? strlen(cfg->mounts[i].src) : 0)
		    + 1;
		bufsz += (cfg->mounts[i].dst ? strlen(cfg->mounts[i].dst) : 0)
		    + 1;
	}
	for (i = 0; i < cfg->nenvp; i++)
		bufsz += (cfg->envp[i] ? strlen(cfg->envp[i]) : 0) + 1;
	for (i = 0; i < nargv; i++)
		bufsz += strlen(cfg->argv[i]) + 1;

	if (bufsz > HELPER_STR_MAX) {
		errno = ENOMEM;
		return (-1);
	}

	buf = malloc(bufsz);
	if (buf == NULL)
		return (-1);

	/* Pack strings in fixed order. */
	off = 0;
	if (strtab_append(buf, bufsz, &off, cfg->name) != 0 ||
	    strtab_append(buf, bufsz, &off, cfg->rootfs) != 0 ||
	    strtab_append(buf, bufsz, &off, cfg->image) != 0 ||
	    strtab_append(buf, bufsz, &off, cfg->home) != 0 ||
	    strtab_append(buf, bufsz, &off, cfg->daemon_path) != 0 ||
	    strtab_append(buf, bufsz, &off, cfg->kernel_path) != 0 ||
	    strtab_append(buf, bufsz, &off, cfg->initrd_path) != 0 ||
	    strtab_append(buf, bufsz, &off, cfg->disk_path) != 0 ||
	    strtab_append(buf, bufsz, &off, cfg->share_dir) != 0)
		goto fail;

	for (i = 0; i < cfg->nmounts; i++) {
		if (strtab_append(buf, bufsz, &off, cfg->mounts[i].src) != 0 ||
		    strtab_append(buf, bufsz, &off, cfg->mounts[i].dst) != 0)
			goto fail;
	}

	for (i = 0; i < cfg->nenvp; i++) {
		if (strtab_append(buf, bufsz, &off, cfg->envp[i]) != 0)
			goto fail;
	}

	for (i = 0; i < nargv; i++) {
		if (strtab_append(buf, bufsz, &off, cfg->argv[i]) != 0)
			goto fail;
	}

	/* Fill header. */
	memset(hdr, 0, sizeof(*hdr));
	hdr->magic = HELPER_MAGIC_REQ;
	hdr->version = HELPER_VERSION;
	hdr->gpu = (uint32_t)cfg->gpu;
	hdr->reach = (uint32_t)cfg->reach;
	hdr->seccomp = (uint32_t)cfg->seccomp;
	hdr->nmounts = (uint32_t)cfg->nmounts;
	hdr->nenvp = (uint32_t)cfg->nenvp;
	hdr->nargv = (uint32_t)nargv;
	hdr->run_uid = (uint32_t)cfg->run_uid;
	hdr->run_gid = (uint32_t)cfg->run_gid;
	hdr->session_uid = (uint32_t)cfg->session_uid;
	hdr->share = (uint32_t)cfg->share;
	hdr->share_gid = (uint32_t)cfg->share_gid;
	hdr->cg_mem_max = cfg->cg_mem_max;
	hdr->cg_mem_high = cfg->cg_mem_high;
	hdr->cg_swap_max = cfg->cg_swap_max;
	hdr->cg_pids_max = cfg->cg_pids_max;
	hdr->cg_cpu_weight = cfg->cg_cpu_weight;
	hdr->cg_cpu_max = cfg->cg_cpu_max;
	hdr->kind = (uint32_t)cfg->kind;
	hdr->sclass = (uint32_t)cfg->sclass;
	hdr->resume = (uint32_t)cfg->resume;
	hdr->gpu_use = (uint32_t)cfg->gpu_use;
	hdr->vm_ram = cfg->vm_ram;
	hdr->vm_vcpus = (uint32_t)cfg->vm_vcpus;

	for (i = 0; i < cfg->nmounts; i++)
		hdr->mount_flags[i] = (uint32_t)cfg->mounts[i].flags;

	/* The fixed strings (HELPER_FIXED_STRINGS), then 2 per mount, 1 per
	 * env, and argv. */
	hdr->nstrings = HELPER_FIXED_STRINGS + (2 * (uint32_t)cfg->nmounts) +
	    (uint32_t)cfg->nenvp + (uint32_t)nargv;
	hdr->str_total = (uint32_t)off;

	*strtab = buf;
	*strtab_len = off;
	return (0);

fail:
	free(buf);
	return (-1);
}

int
helper_req_deserialize(const struct helper_req *hdr,
    const uint8_t *strtab, size_t strtab_len,
    struct session_config *cfg, char *errbuf, size_t errlen)
{
	size_t		 off;
	uint64_t	 expected;
	int		 i;
	const char	*s;

	if (hdr == NULL || cfg == NULL) {
		if (errbuf != NULL)
			(void)snprintf(errbuf, errlen, "NULL argument");
		return (-1);
	}

	memset(cfg, 0, sizeof(*cfg));

	if (hdr->magic != HELPER_MAGIC_REQ) {
		if (errbuf != NULL)
			(void)snprintf(errbuf, errlen,
			    "bad magic: 0x%08x", hdr->magic);
		return (-1);
	}

	if (hdr->version != HELPER_VERSION) {
		if (errbuf != NULL)
			(void)snprintf(errbuf, errlen,
			    "unsupported version: %u", hdr->version);
		return (-1);
	}

	if (hdr->nmounts > SESSION_MOUNTS_MAX) {
		if (errbuf != NULL)
			(void)snprintf(errbuf, errlen,
			    "nmounts %u exceeds max %d",
			    hdr->nmounts, SESSION_MOUNTS_MAX);
		return (-1);
	}

	if (hdr->nenvp > SESSION_ENV_MAX) {
		if (errbuf != NULL)
			(void)snprintf(errbuf, errlen,
			    "nenvp %u exceeds max %d",
			    hdr->nenvp, SESSION_ENV_MAX);
		return (-1);
	}

	if (hdr->str_total > HELPER_STR_MAX) {
		if (errbuf != NULL)
			(void)snprintf(errbuf, errlen,
			    "string table too large: %u", hdr->str_total);
		return (-1);
	}

	/*
	 * Verify string count matches expected.  Use uint64_t to
	 * prevent overflow — prior bounds checks on nmounts/nenvp
	 * make this impossible today, but the cast makes the
	 * arithmetic safe regardless of check ordering.
	 */
	expected = HELPER_FIXED_STRINGS + (2 * (uint64_t)hdr->nmounts) +
	    (uint64_t)hdr->nenvp + (uint64_t)hdr->nargv;
	if (expected > UINT32_MAX || hdr->nstrings != (uint32_t)expected) {
		if (errbuf != NULL)
			(void)snprintf(errbuf, errlen,
			    "nstrings %u != expected %lu",
			    hdr->nstrings,
			    (unsigned long)expected);
		return (-1);
	}

	/* Verify string table size matches. */
	if (strtab == NULL || strtab_len != hdr->str_total) {
		if (errbuf != NULL)
			(void)snprintf(errbuf, errlen,
			    "strtab_len %zu != str_total %u",
			    strtab_len, hdr->str_total);
		return (-1);
	}

	/* Unpack scalar fields. */
	cfg->gpu = (int)hdr->gpu;
	cfg->reach = (int)hdr->reach;
	cfg->net = session_reach_net(cfg->reach);
	cfg->seccomp = (int)hdr->seccomp;
	cfg->nmounts = (int)hdr->nmounts;
	cfg->nenvp = (int)hdr->nenvp;
	cfg->run_uid = (uid_t)hdr->run_uid;
	cfg->run_gid = (gid_t)hdr->run_gid;
	cfg->session_uid = (uid_t)hdr->session_uid;
	cfg->share = (int)hdr->share;
	cfg->share_gid = (gid_t)hdr->share_gid;
	cfg->cg_mem_max = hdr->cg_mem_max;
	cfg->cg_mem_high = hdr->cg_mem_high;
	cfg->cg_swap_max = hdr->cg_swap_max;
	cfg->cg_pids_max = hdr->cg_pids_max;
	cfg->cg_cpu_weight = hdr->cg_cpu_weight;
	cfg->cg_cpu_max = hdr->cg_cpu_max;
	cfg->kind = (int)hdr->kind;
	cfg->sclass = (int)hdr->sclass;
	cfg->resume = (int)hdr->resume;
	cfg->gpu_use = (int)hdr->gpu_use;
	cfg->vm_ram = hdr->vm_ram;
	cfg->vm_vcpus = (int)hdr->vm_vcpus;

	/* Unpack strings in fixed order. */
	off = 0;

	s = strtab_next(strtab, strtab_len, &off);
	if (s == NULL)
		goto trunc;
	cfg->name = s;

	s = strtab_next(strtab, strtab_len, &off);
	if (s == NULL)
		goto trunc;
	cfg->rootfs = s;

	/* Optional encrypted image: empty on the wire => none. */
	s = strtab_next(strtab, strtab_len, &off);
	if (s == NULL)
		goto trunc;
	cfg->image = s[0] != '\0' ? s : NULL;

	/* Optional home image: empty on the wire => none. */
	s = strtab_next(strtab, strtab_len, &off);
	if (s == NULL)
		goto trunc;
	cfg->home = s[0] != '\0' ? s : NULL;

	s = strtab_next(strtab, strtab_len, &off);
	if (s == NULL)
		goto trunc;
	cfg->daemon_path = s;

	/*
	 * A VM's files: named or not, and not is NULL, so every reader
	 * has one test to make.  The launcher opens them; nothing on
	 * the wire is a descriptor or a digest.
	 */
	s = strtab_next(strtab, strtab_len, &off);
	if (s == NULL)
		goto trunc;
	cfg->kernel_path = s[0] != '\0' ? s : NULL;

	s = strtab_next(strtab, strtab_len, &off);
	if (s == NULL)
		goto trunc;
	cfg->initrd_path = s[0] != '\0' ? s : NULL;

	s = strtab_next(strtab, strtab_len, &off);
	if (s == NULL)
		goto trunc;
	cfg->disk_path = s[0] != '\0' ? s : NULL;

	s = strtab_next(strtab, strtab_len, &off);
	if (s == NULL)
		goto trunc;
	cfg->share_dir = s[0] != '\0' ? s : NULL;

	for (i = 0; i < cfg->nmounts; i++) {
		s = strtab_next(strtab, strtab_len, &off);
		if (s == NULL)
			goto trunc;
		cfg->mounts[i].src = s;

		s = strtab_next(strtab, strtab_len, &off);
		if (s == NULL)
			goto trunc;
		cfg->mounts[i].dst = s;

		cfg->mounts[i].flags = (int)hdr->mount_flags[i];
	}

	for (i = 0; i < cfg->nenvp; i++) {
		s = strtab_next(strtab, strtab_len, &off);
		if (s == NULL)
			goto trunc;
		cfg->envp[i] = s;
	}

	/*
	 * argv: if nargv > 0, build a pointer array.  The pointers
	 * reference into strtab, so the caller must keep strtab alive.
	 * The argv array is malloc'd — caller must free it (or treat
	 * it as owned by the strtab lifetime).
	 */
	if (hdr->nargv > 0) {
		const char	**argv_ptrs;

		if (hdr->nargv > SESSION_ENV_MAX) {
			if (errbuf != NULL)
				(void)snprintf(errbuf, errlen,
				    "nargv %u exceeds max %d",
				    hdr->nargv, SESSION_ENV_MAX);
			return (-1);
		}
		argv_ptrs = calloc(hdr->nargv + 1, sizeof(const char *));
		if (argv_ptrs == NULL) {
			if (errbuf != NULL)
				(void)snprintf(errbuf, errlen,
				    "argv alloc failed");
			return (-1);
		}
		for (i = 0; i < (int)hdr->nargv; i++) {
			s = strtab_next(strtab, strtab_len, &off);
			if (s == NULL) {
				free(argv_ptrs);
				goto trunc;
			}
			argv_ptrs[i] = s;
		}
		argv_ptrs[hdr->nargv] = NULL;
		cfg->argv = argv_ptrs;
	}

	return (0);

trunc:
	if (errbuf != NULL)
		(void)snprintf(errbuf, errlen, "string table truncated");
	return (-1);
}

int
helper_sensor_status_ok(struct helper_sensor_status *s)
{
	uint32_t	i;

	if (s->n > HELPER_SENSORS || s->p.full < -1 || s->p.full > 100 ||
	    s->p.pct < -1 || s->p.pct > 100)
		return (-1);
	for (i = 0; i < s->n; i++) {
		if (s->s[i].kind >= HELPER_SENSOR_KINDS)
			return (-1);
		s->s[i].name[HELPER_SENSOR_NAME - 1] = '\0';
	}
	s->p.status[HELPER_POWER_STATUS - 1] = '\0';
	return (0);
}

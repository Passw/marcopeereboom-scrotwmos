# session — namespace-based process isolation

Linux-only library that launches processes inside isolated namespaces.
The compositor asks for one session per configured session; each gets its
own filesystem, process tree, IPC domain, and (optionally) network stack.

## Architecture

```
root monitor (root, CAP_SYS_ADMIN)
├── session "work"      uid=500001  [mount/PID/UTS/IPC/cgroup/net ns]
│   ├── firefox
│   └── foot → loksh
├── session "banking"   uid=500002  [mount/PID/UTS/IPC/cgroup/net ns]
│   └── chromium
└── session "personal"  uid=500003  [mount/PID/UTS/IPC/cgroup/net ns]
    └── foot → loksh
```

Each session is a namespace jail.  The root monitor, the compositor's
privsep parent, owns the session lifecycle — launch, signal relay,
teardown; the compositor talks to each session over a bus socketpair.

## Exec modes

**Bus mode** (default): execs the daemon with `-f <bus_fd>`.
The daemon speaks the bus protocol for surface management.
Used for scrotwmd (the per-session compositor relay).

**Custom mode** (`argv != NULL`): execs with the caller's argv/envp.
Used for Wayland clients (foot, firefox, etc.).  The bus socketpair
is still created for lifetime management but the fd is not leaked
to the child.

## Namespace boundaries

Every container session gets:

| Namespace | Flag | Effect |
|-----------|------|--------|
| Mount | `CLONE_NEWNS` | Own filesystem view; pivot_root to rootfs |
| PID | `CLONE_NEWPID` | Own process tree; can't see/signal other sessions |
| UTS | `CLONE_NEWUTS` | Own hostname (set to session name) |
| IPC | `CLONE_NEWIPC` | Own SysV IPC domain |
| Cgroup | `CLONE_NEWCGROUP` | Own cgroup view |

Optional:

| Namespace | When | Effect |
|-----------|------|--------|
| Network | any but `SESSION_NET_HOST` | New net ns; `SESSION_NET_NONE`: loopback only |
| (none) | `SESSION_NET_HOST` | Share host network (the rescue session alone) |

## Isolation matrix

For a **container** session with its own session_uid (the intended
deployment).  A **vm** session is a different shape: its host-side
`swm-vmm` runs as its session_uid in an empty root, with mount, IPC,
UTS, cgroup and network namespaces but no PID namespace — the guest
boundary, not host uid/namespace checks, is a vm's isolation.

| Resource | Isolated? | Mechanism |
|----------|-----------|-----------|
| Filesystem | **Yes** | Mount namespace + pivot_root + recursive RO remount |
| Processes | **Yes** | PID namespace + different UID blocks signal/ptrace |
| IPC (SysV) | **Yes** | IPC namespace |
| IPC (Unix sockets) | **Yes** | Mount namespace hides host socket paths |
| Abstract Unix sockets | **Partial** | Isolated with any net but `SESSION_NET_HOST` |
| Capabilities | **Yes** | All sets zeroed via two-phase cap drop |
| Supplementary groups | **Yes** | Set at the identity change: a share session keeps `share_gid`, a gpu session its render node's group, nothing else (a VM is handed `/dev/kvm` open) |
| File descriptors | **Yes** | `close_all_but()` before exec |
| Environment | **Yes** | Explicit envp, no inheritance |
| Hostname | **Yes** | UTS namespace |

### Residual attack surface

| Gap | Shared resource | Mitigation path |
|-----|----------------|-----------------|
| Kernel | Same kernel, filtered syscall surface | seccomp-bpf (role-based allowlists) |
| GPU | `/dev/dri/renderD*`, one node for every gpu session | GPU virtualization (not practical) |
| Localhost ports | Host network stack | Any net but `SESSION_NET_HOST` |
| Abstract sockets | Host network namespace | Any net but `SESSION_NET_HOST` |

These gaps are inherent to container-level isolation.  The GPU gap
is wider than typical containers because every gpu session opens the
same render node, bind-mounted into the namespace.  Full elimination requires
either a hypervisor (Qubes-style VMs) or hardware-assisted GPU
isolation.

## Device floor

Every session gets a minimal `/dev` via tmpfs:

| Device | Type | Purpose |
|--------|------|---------|
| `/dev/null` | 1:3 char | Discard sink |
| `/dev/zero` | 1:5 char | Zero source |
| `/dev/full` | 1:7 char | Always-full device |
| `/dev/random` | 1:8 char | Kernel CSPRNG |
| `/dev/urandom` | 1:9 char | Kernel CSPRNG (identical since Linux 5.6) |
| `/dev/tty` | 5:0 char | Controlling terminal |
| `/dev/ptmx` | symlink → `pts/ptmx` | PTY allocation |
| `/dev/pts/` | devpts mount | PTY slave devices |
| `/dev/shm/` | tmpfs mount | POSIX shared memory |
| `/dev/fd` | symlink → `/proc/self/fd` | File descriptor access |
| `/dev/stdin` | symlink → `/proc/self/fd/0` | Standard input |
| `/dev/stdout` | symlink → `/proc/self/fd/1` | Standard output |
| `/dev/stderr` | symlink → `/proc/self/fd/2` | Standard error |

This is the POSIX floor — the set every container runtime provides
unconditionally.  It covers everything from `/bin/sh` through tmux
through Firefox/Chromium.

When `cfg->gpu` is set, render nodes (`/dev/dri/renderD*`) are
bind-mounted from the host.  This is the only per-session device
decision.

## Trusted computing base

The following components are trusted (bugs here compromise the host):

| Component | Runs as | Lifetime |
|-----------|---------|----------|
| Root monitor | root, CAP_SYS_ADMIN | Permanent |
| Session library (pre-fork) | root | Until fork |
| Relay process (briefly) | root → target UID | Until cap drop |
| Kernel | ring 0 | Permanent |
| GPU driver | ring 0 | Permanent |

After the relay drops privileges, it runs as the target UID with
zero capabilities.  A compromised relay can signal its own
grandchild but cannot affect other sessions or the compositor.

## Capability drop

Two-phase drop prevents the window where a process has both
`CAP_SYS_ADMIN` and the target UID:

```
Phase 1 (while still root):
  prctl(PR_SET_NO_NEW_PRIVS, 1)
  prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL)
  for each cap:
    prctl(PR_CAPBSET_DROP, cap)     /* needs CAP_SETPCAP */

Identity change:
  setgroups(ngroups, groups)       /* share, render node, or none */
  setgid(run_gid)
  setuid(run_uid)
  /* kernel auto-clears effective + permitted */
  /* kernel does NOT auto-clear inheritable */

Phase 2:
  capset(zero all three sets)       /* clears inheritable explicitly */
```

Both the grandchild (the actual application) and the relay process
(signal forwarder) follow this sequence.

## Filesystem setup

1. Make all mounts private (`MS_REC | MS_PRIVATE`) — stops mount
   propagation so namespace changes never leak to the host
2. The rootfs is root's store's, `/srv/<label>` (or `"/"` for the tests):
   `session_launch` pins it by fd and checks its tree (`session_rootfs_pin`,
   `session_rootfs_ok`); the child clones the pinned tree (`open_tree`),
   read-only, and moves it onto itself
3. `pivot_root(".", ".old_root")` into it, by relative names
4. Mount `/proc`, `/sys`, `/tmp`, `/var/tmp` and `/run` (tmpfs), `/dev` (tmpfs)
5. Set up device nodes, devpts, shm
6. Bind-mount GPU render nodes (if `cfg->gpu`)
7. Clone each user mount's src (`cfg->mounts[]`) and the share (if
   `cfg->share`) from the old root: `open_tree`, then `nosuid,nodev` (and
   read-only when the mount says so) on the clone; the share refused unless the clone is
   the inode the monitor pinned
8. Detach old root (`MNT_DETACH | UMOUNT_NOFOLLOW`): nothing of the host
   is reachable from here
9. The session uid's passwd record -- before any mount of the
   compositor's is placed, so root copies the root's own passwd and group
10. Each clone moved onto its dst's fd: a dst under `/tmp`, `/var/tmp` or `/run` made
   in the tmpfs, any other the root's own; the share at `/share`, kept rw
11. Recursive RO remount via `/proc/self/mountinfo` walk
    - Leaf-first ordering
    - Skips: `/proc`, `/tmp`, `/var/tmp`, `/run`, `/dev`, `/dev/pts`, `/dev/shm`,
      `/dev/dri/*`, `/share`, user RW mounts

## Signal handling

Signals are blocked before the double-fork (for PID namespace entry).
The relay process installs handlers, then restores the original mask.
The grandchild restores the original mask before exec.

The relay forwards SIGTERM/SIGINT/SIGHUP/SIGQUIT/SIGUSR1/SIGUSR2
to the grandchild.  When the relay runs under a different UID, it
drops to the same UID as the grandchild so `kill()` works without
`CAP_KILL`.

## Configuration reference

See `session.h` for the complete struct.  Key fields:

```c
struct session_config {
    const char  *name;        /* workspace name ("work", "banking") */
    const char  *rootfs;      /* "/srv/<label>", or "/" for the host */
    const char  *socket_path; /* bus socket (unused in custom mode) */
    const char  *daemon_path; /* binary to exec inside rootfs */
    int          gpu;         /* bind-mount render nodes? */
    int          net;         /* SESSION_NET_*, the monitor's */
    int          seccomp;     /* SESSION_SECCOMP_{NONE,BASIC} */

    struct session_mount mounts[SESSION_MOUNTS_MAX];
    int          nmounts;
    int          bus_fd;      /* set by session_launch */

    /* Custom exec mode. */
    const char *const *argv;  /* NULL = bus mode */
    const char  *envp[SESSION_ENV_MAX];
    int          nenvp;

    /* Identity.  Per-session UID (session_uid) for isolation. */
    uid_t        run_uid;     /* 0 = run as root */
    gid_t        run_gid;     /* required when run_uid != 0 */

    /* The share: one opt-in dir bound at /share (container only). */
    int          share;       /* opt-in */
    const char  *share_dir;   /* host path; monitor opens + validates */
    gid_t        share_gid;   /* the sharers' group (setgid dir) */
    int          share_fd;    /* monitor-opened dirfd; 0 = none */

    /* Cgroup resource limits (cgroup v2). */
    uint64_t     cg_mem_max;  /* memory.max bytes, 0=no limit */
    uint64_t     cg_mem_high; /* memory.high bytes, 0=no limit */
    uint64_t     cg_swap_max; /* memory.swap.max, 0=no limit */
    uint32_t     cg_pids_max; /* pids.max, 0=no limit */
    uint32_t     cg_cpu_weight; /* cpu.weight 1-10000, 0=default */
};
```

## Network policy guide

The config says what a session reaches, `session_net`
(`SESSION_REACH_*`); the monitor picks where its network comes from
(`SESSION_NET_*`, `net_trunk_nat_path`).

| Reach | Use case | Trade-off |
|-------|----------|-----------|
| `guest` | Browsers, apps needing internet | No LAN host reached |
| `lan` | Copying from a file server, printing | No internet |
| `full` | Both | The LAN reaches nothing in, but the session reaches all of it |
| `none` | Maximum isolation | Loopback only; abstract sockets isolated |

A switch port (the net VM routes it), a dom0 tap, or a veth on a byol
host (swm-wl off PID 1) with no net VM gets its own net namespace, so
localhost ports and abstract sockets are its own.  The veth is routed
and NATed as a tap is.  Elsewhere a container gets none.

## Session model

Each session has a `session_uid`, said in the config (floor 500000),
unique among sessions.  All applications in a session share that UID
and trust domain.  A container is isolated by both namespace boundaries
and kernel UID checks: it runs as its session_uid.  A vm's host-side
VMM runs as its session_uid in an empty root; the guest is the vm's
isolation boundary.  A workspace names a session; several workspaces may name one.

```
session "work"     → uid 500001, SESSION_NET_NAT, gpu=1
session "banking"  → uid 500002, SESSION_NET_NAT, gpu=1
session "untrusted"→ uid 500003, SESSION_NET_NONE, gpu=0
```

The UIDs need no `/etc/passwd` entries in the rootfs: the launcher
writes the session uid's record into the session's own copy of passwd
and group (`session_user_ensure`), so `getpwuid()` resolves it.

## Rootfs

Sessions can use the host filesystem (`rootfs="/"`) or a dedicated
rootfs directory.  A dedicated rootfs hides host filesystem layout
and allows per-session package sets.

### Creating a rootfs

Use `make rootfs` (mk/rootfs.mk) to bootstrap a rootfs.  The flavor is
the distro: `ROOTFS_FLAVOR=void` (the default), `ubuntu`, or `fedora`.  Void
uses xbps, ubuntu debootstrap, fedora the container base pulled from
the registry with curl.

```
# A Void rootfs, the session's packages and apps:
make rootfs ROOTFS=/srv/base

# With more packages:
make rootfs ROOTFS=/srv/browser ROOTFS_EXTRA='font-liberation-ttf'

# An ubuntu or a fedora rootfs with a terminal:
make rootfs ROOTFS=/srv/ubuntu ROOTFS_FLAVOR=ubuntu ROOTFS_EXTRA='foot loksh'
make rootfs ROOTFS=/srv/fedora ROOTFS_FLAVOR=fedora ROOTFS_EXTRA=foot

# Its packages upgraded:
make rootfs ROOTFS=/srv/base ROOTFS_UPGRADE=1
```

make rootfs writes the base passwd/group (root, nobody) -- a session's
own uid (>= 500000) has no entry, on purpose -- copies
`/etc/resolv.conf` for DNS resolution, and sets up `/etc/nsswitch.conf`
to prevent NIS/LDAP hangs.

`make rootfs` again on an existing rootfs remakes only the steps whose
inputs changed; `ROOTFS_UPGRADE=1` upgrades its packages.

### Using a rootfs

Set `cfg->rootfs` to the rootfs path:

```c
cfg.rootfs = "/srv/browser";
```

The session library clones the rootfs, does `pivot_root` into
it, then sets up `/proc`, `/tmp`, `/dev`, GPU render nodes, and
user bind mounts.  All host mounts are detached and the rootfs is
remounted read-only (except explicitly writable mounts).

### Validation

`session_rootfs_ok()` checks that non-"/" rootfs directories
contain `/bin` or `/usr/bin`.  This catches wrong paths and empty
directories before the fork rather than at exec time.

### Overlay support (future)

Read-only shared base + per-session writable overlay via overlayfs.
Multiple sessions share one rootfs image with independent writable
layers.  Not yet implemented.

## Process tree

```
root monitor
└── child_setup()
    ├── relay (intermediate, signal forwarder)
    │   └── seccomp: relay filter (KILL_PROCESS)
    └── reaper (PID 1 in ns, zombie reaper)
        ├── seccomp: reaper filter (KILL_PROCESS)
        └── app (PID 2, execve'd target)
            └── seccomp: app filter (EPERM)
```

The relay forwards signals and exit status.  The reaper
(`waitpid(-1)` loop) prevents zombie accumulation from
double-forking apps (browsers, daemons).

The app, after its drop and its filter and before its exec, starts the
session's system bus (`session_dbus_system_start`): the root's
`dbus-daemon` with its `session.conf` at `/run/dbus/system_bus_socket`,
as the app's uid and under its filter, reaped by the reaper.  No
`system.d` policy and no system-service activation.  A session that
keeps uid 0 (rescue, a root daemon) has no bus: no bus runs as root.
A VM's guest starts the same bus from its compositor, after its drop
(`guest_compositor`) and before the compositor's filter.

## Seccomp-BPF

Three role-based BPF filters restrict the syscall surface:

| Role | Syscalls | Deny action | Purpose |
|------|----------|-------------|---------|
| Relay | ~13 | `KILL_PROCESS` | wait, signal, exit only |
| Reaper | ~20 | `KILL_PROCESS` | The relay's, plus /proc reads and pidfd signals for its stop |
| App | ~230 | `EPERM` | Full Wayland/GPU/browser set |

The app filter uses `EPERM` (not `KILL`) because browsers probe
for syscalls (clone3, io_uring_setup) and expect graceful failure.

Every filter opens with an architecture check (compile-time
`AUDIT_ARCH_*`) and an x32 ABI rejection on x86_64.

Enabled by `cfg->seccomp = SESSION_SECCOMP_BASIC`.

## Cgroup resource limits

Per-session cgroup v2 limits prevent fork bombs and OOM:

```c
cfg.cg_mem_max  = 2ULL * 1024 * 1024 * 1024;  /* 2 GB */
cfg.cg_pids_max = 256;
cfg.cg_cpu_weight = 100;                        /* default weight */
```

Applied from the parent before the child enters namespaces.
`session_cleanup()` removes the cgroup directory after exit.

## Future work

- **CLONE_NEWUSER** — user namespace for rootless operation
  (currently incompatible with GPU render node passthrough)
- **Overlayfs** — read-only shared base + per-session writable layer
- **Seccomp argument filtering** — ioctl command allowlist,
  CLONE_NEWUSER restriction on clone/clone3

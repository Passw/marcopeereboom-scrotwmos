# scrotwmos

scrotwm is back baby!

scrotwmos is a tiling window manager with increasing levels of paranoia
for application separation.

It is spectrwm, née scrotwm, with a Wayland backend and a web backend
bolted on.  Yes, web.  Bear with it.  On X11 nothing changes from the
spectrwm you know, and Wayland users can finally trash their "desktops"
and use something sane.  Then it keeps going, one level at a time,
until the window manager is the whole operating system.

| Level | What | It is |
|---|---|---|
| 0 | window manager | Good old scrotwm/spectrwm, on X11, Wayland, or a web browser. |
| 1 | containers | Workspaces split by namespaces, seccomp, cgroups and a capability drop.  MAC dropped on purpose. |
| 2 | virtual machines | A hypervisor of its own, `swm-vmm`, and a separate signed kernel per session.  No QEMU. |
| 3 | tinfoil | Kernel plus window manager: a tiny OS with nothing else in it. |

Pick your level.  Every level is the same window manager, with the same
keys and the same config file.

## Why

scrotwm was a pearl created by grinding irritation: nothing is a bigger
waste of time than moving windows around until they are the right
size-ish.  The traditional desktop is a failed paradigm, built for
people used to stacks of paper and filing cabinets, and it barely
helped them.  Most people use one, two, maybe three windows on a
screen.  A tiler arranges them, has no decorations to distract you, and
stays out of the way.

scrotwmos comes from a second irritation.  Security and usability have
always been mutually exclusive, mostly for the right reasons.  QubesOS
gets the separation right and the desktop wrong, and it drags Xen along.
Xen beats no Xen, but that is a different discussion.  So, in classic
OpenBSD fashion (put up, or hack up): Qubes-style separation with
spectrwm-style usability.

## The workspace is the boundary

You already give workspaces to tasks.  1 to 3 are work, 4 is banking, 5
to 10 are for doomscrolling.  scrotwmos turns that habit into a wall.

Each workspace belongs to a session, and a session is a container or a
VM with its own uid, files, and processes.  A program starts in the
session of the workspace in front of you.  Open a browser on workspace 4
and it is the banking browser.  There is no "run this sandboxed" step to
forget.

You cannot move a window from banking to doomscrolling.  The compositor
refuses.  Keys go to the focused window's session, the pointer to the
window under it, and nowhere else.  Give a session a border color
(`session_color`) and you know where you are without reading.

Flipping workspaces is the policy.

## Build it

The build host is Void Linux, x86_64.  Install the packages, then build:

    make -f Makefile.void deps          # as root: the build's packages
    make                                # everything, into build/
    make test                           # the unit tests

The tree is C and make, `-Werror`, no exceptions.

## Run it

Clear `LD_PRELOAD` first.  If you run spectrwm today, it preloads
libswmhack, and that breaks scrotwmos.  `MOD` is Alt unless your config says
otherwise.  `MOD+Shift+Return` opens a terminal and `MOD+Shift+q` quits.
Know the way out before you go in.

### On X11

Nested in your X session, with Xephyr:

    Xephyr :1 -screen 1280x800 &
    LD_PRELOAD= DISPLAY=:1 ./build/bin/swm-x11/swm-x11

That is spectrwm as you know it.  Put the same binary at the end of
`~/.xinitrc` and it is your window manager.

### On Wayland

`swm-wl` wants a config with a `session_default`.  Start from the
example, which runs everything on the host:

    cp examples/swm-console.conf ~/.scrotwmos.conf
    LD_PRELOAD= ./build/bin/swm-wl/swm-wl

Inside an X11 or Wayland session it opens in a window.  On a bare
console it takes the screen; `scripts/start-swm.sh` sets up the runtime
directory and the log for you.

### With sessions

This is where it gets fun.  `examples/swm-session.conf` puts workspace 1
on the host, workspace 2 in a container, and workspace 3 in a VM:

    session_default         = host
    session_isolation[work] = container
    session_rootfs[work]    = /srv/void
    workspace_session[2]    = work
    session_isolation[vm]   = vm
    workspace_session[3]    = vm

The container needs a root and the VM needs a kernel and a volume:

    make rootfs ROOTFS=/srv/void
    make vmm
    make RELEASE_KEY=test kernel

Sessions need Linux 6.16 or newer.  The comments in the example walk
through every path and uid.  Hit `MOD+2`, open a terminal, and look at
`id`.  You are not you anymore.

### In a web browser

The web backend started as a joke.  Then it became clear that a web
browser is nothing but a crappy compositor.

    ./build/bin/swm-web/swm-web -p 8081 -w 1280 -h 800

Open `http://localhost:8081/` and you get tiled terminals in a tab.  It
listens on loopback and asks for no password, so run it only where you
trust every local user.

## The appliance

Level 3.  The appliance takes a machine of its own.  Its host, dom0, is
the compositor and nothing else: `swm-wl` (as PID 1, its own root
monitor and seat server), `swm-vmm`, and `vmm-gfx`, which runs a VM's
GPU commands on the display GPU.  The build refuses an image with a
fourth program.  No shell, no init system, no udev, no seat daemon.
The compositor runs under a seccomp filter that refuses every `execve`.

Power on and the loader asks for a username and a password.  The
username picks the world, an encrypted desktop with its own key.  Worlds
never talk to one another.  Your everyday world has two usernames, say
`alice` and `aliceb`, one per boot image.  A new release lands in one
and the old one stays in the other, so a bad release costs you a
reboot.  Add a rescue world and a decoy world.  Nothing at the prompt
tells the decoy from the rest.

Turn on time travel and the box takes a point of your home every hour
that it changes, and copies it to a USB disk, NFS, or SMB.  The backup
only ever sees ciphertext.  When the box dies, your world comes back on
a new one with your password or the 12-word phrase you wrote on paper.

Build the install stick:

    make RELEASE_KEY=test media         # build/install-media.img

`RELEASE_KEY=test` signs with the public test keys and says TEST on the
screen.  Fine for your own box, never for anyone else's.  Write the
image to a USB stick and boot it.  The tour is
[scrotwmos-dom0(7)](share/man/man7/scrotwmos-dom0.7).

Want to keep your own Linux?  The same stick installs byol: Void Linux
with scrotwmos as its desktop, an encrypted root, and sessions in
containers and VMs.  It runs your servers too, as VMs (`swmtool vm`).
Hardening the rest is on you.  See
[scrotwmos-byol(7)](share/man/man7/scrotwmos-byol.7).

## Read more

The manual starts at [scrotwmos(7)](share/man/man7/scrotwmos.7):

    man -l share/man/man7/scrotwmos.7

Every program's page sits next to its source.  Every key and config
option is in [scrotwmos.conf(5)](lib/libswm/scrotwmos.conf.5).
Screenshots and more live at <https://scrotwmos.org>.

To send a change, read [CONTRIBUTING.md](CONTRIBUTING.md).  To report a
hole, read [SECURITY.md](SECURITY.md).

## Standing on Void

None of this exists without Void Linux.  The build host is Void.  The
dom0 is built in a Void musl root and ships as an xbps package.  The
install stick is a Void live system, a container's root is Void, and
byol is plain Void, runit and all, with this desktop on top.

A package manager that does what it says, musl treated as a first-class
citizen, an init you can read in an afternoon, and a repository that
just works.  That is what lets a small project build an operating system
instead of a distribution.  Thank you to everyone who builds and
maintains it: <https://voidlinux.org>.

## License

ISC.  Vendored code keeps its own terms and credits.  See
[LICENSE](LICENSE) and the header of each file.

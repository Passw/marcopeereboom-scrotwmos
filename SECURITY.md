# Security

## Reporting a vulnerability

Report to: Marco Peereboom <marco@peereboom.us>

Send what you found, the steps to reproduce it, and the commit or
release that you tested.  Please give us time to fix the problem before
you publish it.

## In scope

- Escape from a session: a container or VM that reaches dom0, another
  session, another world, or a network that it was not given.
- The root monitor, the compositor, `swm-vmm`, and `vmm-gfx` in dom0.
- The boot chain: the loaders, the signed and sealed boot images, and
  the keys that open a world.
- Disk encryption, the lock screen, and backup places.
- The installer and updates.

Out of scope: test keys (`RELEASE_KEY=test`) and builds that you changed.

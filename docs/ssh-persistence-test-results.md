# SSH Host Key & authorized_keys Persistence — Test Results

**Branch:** `feature/ssh-key-persistence`
**Switch:** Arista 7050SX2-72Q (td2p), 10.10.32.2
**Date:** 2026-12-03

## Problem

Two recurring pains surfaced repeatedly while testing other branches on real
hardware this session:

1. A worktree without a board's gitignored `config/authorized_keys` builds an
   image with no way in over SSH at all — only the serial console, forever,
   since each A/B slot's `~/.ssh` lives in that slot's own overlay.
2. dropbear's `-R` generates a new host key every time a slot's overlay is
   cleared — on an A/B board that is every `nosaic upgrade install`, not just
   a RAM boot (which already had its own fix, in the initramfs, writing to
   the flash partition directly). Every reinstall or rollback trained
   whoever was watching to click through a man-in-the-middle warning.

## Fix

Two new oneshot services in the shared `recipes/dropbear` recipe, used by
every board:

- `ssh-hostkey-restore` / the extended `ssh-hostkey-save` — save a freshly
  generated host key to `/mnt/data/secrets/ssh` and restore it before
  dropbear starts on every later boot. `/mnt/data` is mounted by the
  initramfs before any service starts, on every board and boot mode, and is
  the one thing `nosaic upgrade install` never clears. The existing
  RAM-boot-specific mechanism (initramfs → flash partition) is untouched;
  this only adds the A/B-slot/persistent-disk case.
- `ssh-authkeys` — restores an operator-provisioned
  `/mnt/data/secrets/authorized_keys` into the login account's
  `~/.ssh/authorized_keys`, but only if the account has none of its own
  already (a board's baked-in `config/authorized_keys` always wins).

## Test results

All tests on the SX2, A/B slot `a`, built with the real `nosd-td2p` datapath
(not just the minimal profile without it).

| Test | Result |
|---|---|
| `authorized_keys` restored on a slot with **no baked-in key at all** (this worktree has none for this board) | **PASS** — SSH worked on the very first boot, no console needed |
| Host key saved to `/mnt/data/secrets/ssh` on first boot of a fresh slot overlay | **PASS** |
| Host key restored (identical md5sum) across a plain reboot | **PASS** — no key-changed warning |
| Host key restored across a full slot reinstall (`nosaic upgrade install` into the same slot again, clearing its overlay) | **PASS** — same key as before the reinstall |
| `nosd`/datapath comes up normally alongside the new services | **PASS** — trial auto-committed (`active a, trial none`), chip attach ~20s after a warm reboot |

```
$ sudo md5sum /etc/dropbear/dropbear_ed25519_host_key /mnt/data/secrets/ssh/dropbear_ed25519_host_key
109d74bc77990c93c0e38cdee3ac847b  /etc/dropbear/dropbear_ed25519_host_key
109d74bc77990c93c0e38cdee3ac847b  /mnt/data/secrets/ssh/dropbear_ed25519_host_key
```

Same key, matched before and after every reboot and reinstall performed
during this test.

## Note on a debugging detour

An early round of testing built the image with `PROFILE=full` (switching the
init system to systemd) while also still missing the `nosd-td2p` package,
and appeared to hang on boot with zero console output. That was chased for a
while as a possible interaction between `nosd-td2p` and the new services.
It was neither: the console path (a Cisco 2811 telnet relay) was
intermittently failing in a way that looked identical to the switch
producing no output at all. Switching to a direct serial connection (a
Raspberry Pi with a USB-serial adapter wired to the SX2's console UART)
showed the switch had booted to a normal login prompt the whole time, with
`dropbear` and `nosd` both running — the only remaining question was a
stale `known_hosts` entry from the new host key, not a hang. The default
(`minimal`, s6-based) profile, which every other proven build on this board
uses, was kept for the final test above.

# launchd assert 0x4e (launchd+276888) — diagnosis

Date: 2026-12-11. Boot: pf3.8.1 (`v0.3-pf3.8.1`, HEAD `a1e2d3f`) on the POCO F3,
2026-12-11 13:07. Saved log: `logs-2026-12-11-1307/ikernel.log` (ends at the
SpringBoard crash). The assert itself was only seen in a live tail; the
1307 `launchd.log` was **not** saved.

```
libsystem_c.dylib's message: assertion failed: 24B156: launchd + 276888
  [B6C82430-974D-3E03-AE51-F9AFD8EEC778]: 0x4e
ikernel: pid 1 (/sbin/launchd) exits, status 0x6
```

Status: **not fixed in-kernel.** The mechanism is proven (below), two of the
three possible triggers are exonerated, and the remaining trigger cannot be
identified from the saved logs. A naive `reboot(2)` implementation would make
things worse (see §5). What is missing is listed in §6.

## 1. The mechanism (proven)

`0x4e` = 78 = `ENOSYS` on Darwin. The assert site is in launchd's reboot
helper: it calls `reboot(howto)`, reads `errno`, and asserts+crashes
(`__os_assert_log` then `__os_crash`, i.e. SIGABRT, status `0x6`) unless
`errno == 16` (`EBUSY`, in which case it parks in a `pause()` loop forever).
The same `___error` → `__os_assert_log` → `__os_crash` sequence is at
`+279224`, the assert fixed by `6e03c06` (there the errno was `0x2` ENOENT
from a `chmod` on the syslog socket).

`reboot(2)` is syscall 55 (`B_reboot` in `kernel/gen/trap_names.inc`), but
there is **no `case B_reboot` anywhere in `kernel/*.cpp`**, so it falls
through to the default case in `bsd_call` (`kernel/bsd.cpp`) which returns
`ENOSYS`. That is the whole mechanism: launchd asked for a reboot, ikernel
answered "not implemented", launchd aborted.

The crashing thread was a libdispatch worker (frame 23,
`0x18053b910`, is in `libsystem_pthread` at offset `0x910`, a pthread start
trampoline), not the main thread — consistent with a job-exit or
boot-task-reaper callback.

## 2. The three callers of launchd's reboot helper

Only three call sites reach it (verified by scanning `__text`):

1. **Userspace-reboot entry** — quiesces queues, logs "Quiescing queues" /
   "bye" / "launchd quiesce complete", sets `kern.userspacerebootpurpose` /
   `kern.userspacereboottime`, then reboots. Triggered by an explicit
   userspace-reboot request (XPC / `launchctl reboot userspace` / OTA).
   Nothing in a normal boot requests this.
2. **Obliterator job-exit handler** — logs "Obliterator task exited: %s",
   "The system may be in an inconsistent half-obliterated state.",
   "Rebooting now, so the finish-obliteration boot task can clean things
   up.", then reboots. Fires whenever the `com.apple.mobile.obliteration`
   XPC daemon exits. The daemon is a Mach service (started on demand, not
   `RunAtLoad`); the 1307 log shows no "mobile_obliterator - XPC version
   started", so it did not run.
3. **Boot-task handler** — reboots when a boot task's reap says:
   (a) `RebootOnSuccess` is set and the task exited 0;
   (b) the exit code equals `RebootOnExitCode`;
   (c) the reap failed ("failed to reap boot-task").

Only two boot tasks in launchd's embedded config can reboot via (a)/(b):

- `finish-obliteration`: `RebootOnExitCode` 89, runs
  `/usr/libexec/mobile_obliterator --init`.
- `sysstatuscheck`: `RebootOnSuccess`, but only in `rem` boot mode and
  after a userspace reboot.

## 3. sysstatuscheck is exonerated

Disassembled `/usr/libexec/sysstatuscheck` (127,824 bytes). It is the
kernel-high-water-mark check: it runs only if
`/private/var/mobile/Library/MemoryMaintenance/sysstatuscheck_should_check`
exists (it deletes the file), reads `hw.memsize`, `vm.pagesize`,
`host_statistics64` (flavor 4), `kern.kasan.available`, `kern.bootargs`
(skips on debug boot-args), the jetsam properties, and
`kern.memorystatus_level` + `mach_memory_info`, and if memory is over the
limit it reboots **itself** via `_reboot_np` (after writing
`/var/mobile/Library/Logs/khwm.log` and running `/usr/bin/zprint`).

Its `main` returns 1 on **every** path (single `ret`, `w0 = 1`); it never
exits 0, so launchd's `RebootOnSuccess` can never fire from it. And its own
`_reboot_np` fails with `ENOSYS` in our kernel, which it logs ("Failed to
panic or reboot device." / "Failed to reboot device.") and exits 1. It
cannot be the trigger.

## 4. finish-obliteration exited 0

The 1307 log shows pid 6 (the `finish-obliteration` task,
`mobile_obliterator --init`):

```
[pid 6 fd 2] Obliterator: In INIT check
[pid 6 fd 2] Obliterator: No obliteration needed, continue booting, returning 0
```

Disassembly of `mobile_obliterator` confirms the INIT check returning 0
(and also 89) leads to the "continue booting" path and the process exits
0; only other return codes take the error path (exit with that code).
So `RebootOnExitCode` 89 did **not** fire from the Obliterator's own exit
code. (Note: the INIT check can return 89, but `main` treats 89 the same
as 0 — it does not exit 89.)

## 5. Why there is no safe kernel-only fix

The reap function only takes the "failed to reap" → reboot path when
`wait4` fails (it sets the reap struct byte 0 to 2; every other failure —
`proc_get_dirty`, `proc_pidinfo` flavors 24/25 `PROC_PIDEXITREASON`,
`proc_pid_rusage` — is logged with `__os_assumes_log` and tolerated).
Our `wait4` (`kernel/proc.cpp`) is correct for a normally-exiting child
(`wait_status_to_darwin` passes an exit status through unchanged), no
host-side code reaps children out from under the guest (no `waitpid(-1)`,
no SIGCHLD reaper; `poll_children` uses `WNOWAIT`), and the 0537 boot
reaped its boot tasks fine — so a `wait4` failure is not proven either.

A naive `B_reboot` implementation does not fix the boot:

- Returning 0 leaves a stale errno: launchd asserts with the stale code,
  or parks in `pause()` forever if the stale errno happens to be 16.
- Returning `-1`/`EBUSY` makes launchd park in `pause()` forever: the
  boot hangs instead of crashing.
- Exiting ikernel (a "clean shutdown") is not a reboot: the app does not
  relaunch ikernel, so the boot just ends — and it is actively harmful,
  because it would turn `sysstatuscheck`'s own `_reboot_np` (§3) into a
  boot-killer whenever its memory check decides to reboot.

The only faithful `reboot(2)` is a real guest restart: kill all guest
processes, reset the shared arena, and re-run launchd. That needs
app-side coordination (the panel link, the display, the boot session)
and device testing; it cannot be built or validated from this worktree
(no APK build, no phone, host unit tests only).

## 6. What is missing

1. **The 1307 `launchd.log`.** The decisive lines are the ones immediately
   before the assert: "failed to reap boot-task (...)", "rebooting on exit
   code: %d", "rebooting after success", "Obliterator task exited", or the
   userspace-reboot "Quiescing queues" / "bye". Without them, the trigger
   (failed reap vs. userspace reboot vs. Obliterator job exit) cannot be
   distinguished. Next boot must capture launchd's log (e.g. with
   `--guest-env OS_ACTIVITY_DT_MODE=1` and the panel's launchd log saved
   alongside `ikernel.log`).
2. **A guest-restart design** (kernel + app) for `reboot(2)`, so that a
   legitimate reboot request restarts the guest instead of killing pid 1.
   Until that exists, any reboot request — legitimate or spurious — ends
   the boot the same way.

## 7. Baseline tests (unchanged tree)

- `scripts/test-isa-patch.sh`: 147 passed, 0 failed.
- `scripts/test-isa-rewrite.sh`: 47 passed, 0 failed.
- `scripts/test-hostlink-local.sh`: 9 checks, 0 failures.
- `scripts/test-ring-local.sh`: does not compile here (missing
  `reims_graphics_wire.h`) — pre-existing, unrelated to this work.

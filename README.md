# vwagent: remote test agent for the PS Vita

vwagent lets a PC drive a PS Vita over Wi-Fi with nobody at the console. It is loaded at every boot by
taiHEN and gives the PC:

- an **FTP server** on TCP port **1338** (passive mode only), using the same `/ux0:/path` style and
  `LIST` format as VitaShell's FTP server, so tools written for VitaShell's FTP work with it;
- a **command server** on TCP port **1339**: a line-based text protocol for console state, screenshots,
  launching and closing apps, button presses, touch and swipe injection, waking the screen, keep-awake,
  rebooting, writing to the agent log, and a touch recorder for debugging.

On the PC side, `host/vwa.py` is a Python client library (class `Agent`) and a command-line tool, and
`host/install.py` installs or updates the agent over FTP.

It was written to run performance tests on a Vita unattended: a test script reboots the console, unlocks
the lock screen, launches an app, presses buttons, waits for files to appear, takes screenshots and pulls
results, all from the PC. It drove the VitaShell VPK install benchmarks of the VitaWorks project.

Current version: **0.4.1** (kernel API 11), see `common/vwagent.h`. 0.4.1 fixes data races in the touch
recorder ([issue #1](https://github.com/Buyukcaglar/vwagent/issues/1)). 0.4.0 added an A/B boot loader for
crash-safe updates, request ids with deduplication and outcome lookup, exclusive control ownership,
pairing with scoped access for both ports, capability negotiation, region captures, and stricter input
validation. What of it is validated on hardware and what is not yet is listed in
[Validation status](#validation-status).

## Contents

- [Requirements](#requirements)
- [Safety](#safety)
- [Architecture](#architecture)
- [Build](#build)
- [Install, update, uninstall](#install-update-uninstall)
- [Command server reference (port 1339)](#command-server-reference-port-1339)
- [Requests, outcomes and retries](#requests-outcomes-and-retries)
- [Access control](#access-control)
- [Capabilities and firmware](#capabilities-and-firmware)
- [Host tools: vwa.py](#host-tools-vwapy)
- [FTP server (port 1338)](#ftp-server-port-1338)
- [Files on the Vita](#files-on-the-vita)
- [Power policy](#power-policy)
- [Notes and pitfalls](#notes-and-pitfalls)
- [Validation status](#validation-status)
- [License](#license)

## Requirements

**Console**

- A PS Vita / PS TV with HENkaku Ensō (or HENkaku) and taiHEN, so that kernel plugins (`*KERNEL`) and
  SceShell plugins (`*main`) in `ur0:tai/config.txt` are loaded at boot.
- Firmware: developed and tested on one console running **3.65** (HENkaku Ensō) with HENkaku's version
  spoofing set to 3.74, so it reports 3.74 (until 2026-12-06 this README called it a 3.74 console). The
  touch driver details the kernel module relies on (the order of `ksceTouchSetCtrlpCallback` calls, the
  layout of touch samples) were checked against that console's `SceTouch` module, i.e. 3.65's. Other
  firmware versions may work but have not been tried.
- Wi-Fi on the same LAN as the PC.
- For the first install through `install.py install`: VitaShell with its FTP server running (port 1337).
  Otherwise any way of copying files to `ur0:tai/` works.

**PC**

- To build: Linux or WSL with [VitaSDK](https://vitasdk.org/) (expected at `~/vitasdk` unless `VITASDK`
  is set), `cmake` and `make`. VitaSDK provides the taiHEN stubs that the kernel module links against.
- To drive the console: Python 3.8 or later. `vwa.py` and `install.py` use only the standard library.

## Safety

**vwagent is a remote-control agent, open by default.** Until you enable access control (see
[Access control](#access-control)), anyone who can reach the console on ports 1338 and 1339 can read,
write and delete any file on any mounted device (including `ur0:` and `os0:` if it is mounted writable),
launch and close apps, inject input and reboot the console, exactly as with 0.3.0. With access control
on, clients need a paired key, but traffic is still **not encrypted**: use it only on a trusted LAN, never
on a public or shared network, and remove it when you no longer need it.

A SceShell plugin that crashes at start-up can make the console unusable, so the plugin is defensive:

- `module_start` only creates a thread. That thread waits 3 seconds before doing anything.
- The plugin stays **dormant** (no servers, nothing else started) if any of these is true when it starts:
  - **L and R** are both held while the LiveArea comes up;
  - the file `ux0:data/vwagent/disabled` exists (the `disable` command creates it, `enable` removes it,
    or create or delete it by hand);
  - 3 starts in a row did not stay up for 60 seconds. The counter is in `ux0:data/vwagent/starts`; it is
    reset to 0 after 60 healthy seconds. Delete it or write `0` into it to try again.
- "Healthy" means: networking initialised, both listeners bound and listening, all threads started, and
  60 s without a crash. Only then is the start counter reset (0.3.0 reset it after 60 s whether or not the
  servers had started).
- The kernel module and the loader are imported **weakly**: if either is missing or of another API, the
  servers still start and report the feature as off (`hello`, `caps`).
- Neither part can be unloaded: both `module_stop` functions refuse (the server and session threads run
  for the life of SceShell and block in `accept`/`recv`, so they cannot be stopped and joined safely).
- The kernel module's `module_start` only initialises two mutexes. It installs no hooks until the plugin
  first asks for button or touch injection.
- **Access-control recovery** needs someone at the console: hold **L + R + Triangle** while the LiveArea
  comes up, or create the file `ux0:data/vwagent/auth_reset` (for example with VitaShell). The credential
  store is moved aside to `ux0:data/vwagent/auth.reset<N>` and the agent starts open (legacy mode).

If the console does not boot properly with vwagent installed, use the usual taiHEN recovery: holding
**L** while the console boots makes HENkaku Ensō skip loading taiHEN plugins. Then remove the two
vwagent lines from `ur0:tai/config.txt` (see [Uninstall](#uninstall)).

## Architecture

vwagent has three binaries built from one source tree:

| part | loaded from | runs in | does |
|---|---|---|---|
| `vwagent_ldr.skprx` (`loader/`), installed as `ur0:tai/vwagent.skprx` | `*KERNEL` section of the taiHEN config | kernel | A/B boot loader: picks a slot from the update record, copies that slot's plugin to `ur0:tai/vwagent.suprx` and loads that slot's kernel module. Never changes during updates. Exports `vwaLdrInfo/Commit/Rollback/Stage` (library `vwagent_ldr_user`). See [Update design](#update-design). |
| `vwagent.skprx` (`kernel/`), in `ur0:tai/vwagent/<slot>/` | the loader (0.3.0 installs: `*KERNEL` directly) | kernel | Reads the framebuffer currently on screen (whichever process owns it); injects buttons by hooking SceCtrl; injects touch through the touch driver; touch diagnostics and recorder. Exports these as syscalls (library `vwagent_user`). |
| `vwagent.suprx` (`plugin/`), copied to `ur0:tai/vwagent.suprx` | `*main` section (SceShell) | the SceShell process (user mode) | FTP server, command server, app control through SceAppMgr, keep-awake, display on/off, reboot, log. Calls the kernel module's syscalls for screenshots and input. |

`common/vwagent.h` is the interface between the two: the syscall prototypes, `VWA_VERSION_STR` and
`VWA_KERNEL_API`.

### Plugin (SceShell) threads

| thread | started | does |
|---|---|---|
| `vwa_main` | `module_start` | Waits 3 s, opens the log, runs the dormancy and access-reset checks, increments the start counter, checks the kernel API version and firmware, reads the loader state, makes the boot id, loads the credential store, starts the other threads and networking, then once healthy (after at least 60 s) resets the start counter and exits. |
| `vwa_awake` | first, before networking | Every 2 s: `sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND)` (base mode 1, or while a screen lease runs) and `...DISABLE_OLED_OFF` (while a screen lease runs); `vwaKTouchSweep()` (expires finished gestures and button holds on the 64-bit clock). |
| `vwa_ftp` | after `net_start()` | FTP listener on port 1338; one `vwa_ftp_s` thread per session, at most 4 sessions. |
| `vwa_cmd` | after `net_start()` | Command listener on port 1339; one `vwa_cmd_s` thread per session, at most 6 sessions. |

Both listeners bind to all interfaces. If `accept` fails (for example when Wi-Fi drops) the listener is
closed and re-created after 1 s; if binding fails it is retried every 2 s.

### How commands reach the kernel module

The kernel module exports these functions as syscalls in the library `vwagent_user`
(`kernel/exports.yml`). The build creates `libvwagent_stub.a` from the kernel module, and the plugin
links against it, so the plugin calls them like ordinary functions:

| syscall | used by | does |
|---|---|---|
| `vwaKApiVersion()` | start-up, `state` | Returns `VWA_KERNEL_API` (11). The plugin only uses the kernel module if this matches its own value. |
| `vwaKInfo(info)` | start-up, `hello` | API, version, build id, firmware (`ksceKernelGetSystemSwVersion`), SceTouch NID and whether it is the validated one (see below), touch callback and expiry counters. |
| `vwaKFbReadEx(req, dst, cap, used)` | `capture`, `screenshot` | Reads a region (x0, y0, cols, rows) of the on-screen framebuffer. With `VWA_FB_EXPECT` set, refuses (`VWA_KERR_CHANGED`) if the owner pid, size, pitch or format differ from the expected ones, so a capture never mixes two owners or geometries. Reports the base and vblank of the buffer it read. `layer` (API 10/11) picks the display layer: `AUTO` (the app's if there is one, else SceShell's), `APP`, `SHELL`, or `TOP` (API 11): the app's layer with SceShell's blended over it by its alpha, in the kernel's own buffers; the used info then names the overlay (`ovl_pid`, `ovl_vblank`, `ovl_pixels`). |
| `vwaKTouchSweep()` | `vwa_awake` | Expires finished gestures/holds using the 64-bit clock (see AG01 below). |
| `vwaKFbInfo(info)` | `state`, `screenshot` | Describes the on-screen framebuffer of the primary display head: owner pid, width, height, pitch, pixel format, vblank count. |
| `vwaKFbRead(y0_rows, width, dst, size)` | `screenshot` | Copies rows of the on-screen framebuffer (tightly packed, `width*4` bytes per row) to the caller, in strips of up to 64 KiB. Copies from the owner process with `ksceKernelCopyFromUserProc`, falling back to mapping the strip with `ksceKernelProcUserMap`. |
| `vwaKSetButtons(mask, ms)` | `press`, `hold`, `release` | Holds the buttons for up to 60 s. Installs the SceCtrl hooks on first use. Returns the mask of hooks installed. Since API 10 a press also reports user activity (`ksceKernelPowerTick(DEFAULT)`), like `vwaKTouch`, so an app driven only by injected input is not auto-suspended. |
| `vwaKFbDiag(d)` | `fbdiag`, `state`, `close` | (API 8) Every view of the display state: SceDisplay's layers (pid -1 and per process, index 0/1) and whether given processes exist; (API 9) their process status. |
| `vwaKKillProcess(pid)` | `close` | (API 9) Ends an app process AppMgr no longer lists (an auto-suspended app). Refuses the kernel, SceShell and missing processes. |
| `vwaKCtrlStatus(out7)` | `diag`, screenshot errors | Button-hook status and the last framebuffer capture errors. |
| `vwaKTouch(port_hold, xy0, xy1, move_pre)` | `touch`, `swipe` | Starts a synthetic one-finger gesture. Installs the touch hooks and the driver callback on first use. Returns the mask of user-level touch hooks installed. |
| `vwaKTouchStatus(out15)` | `touchdiag` | Touch hook and driver-callback counters. |
| `vwaKTouchRec(arm)` / `vwaKTouchRecGet(dst, size)` | `touchrec` | Touch recorder (see `touchrec`). |

Syscalls receive only four register arguments, so some values are packed (for example
`VWA_Y0_ROWS(y0, rows)` and the touch arguments). See the comments in `common/vwagent.h`.

**Button injection.** On first use the kernel module hooks ten SceCtrl exports for all processes:
`sceCtrlPeekBufferPositive`, `...Positive2`, `...PositiveExt`, `...PositiveExt2`, the matching four
`sceCtrlReadBuffer*` functions, and `sceCtrlPeekBufferNegative` / `sceCtrlReadBufferNegative`. While an
injection is active, every buffer returned on port 0 or 1 gets the injected buttons ORed in (cleared for
the Negative variants). The hooks stay installed until reboot.

**Touch injection.** On first use the kernel module looks up `ksceTouchSetCtrlpCallback` in SceTouch
(library `SceTouchForDriver`) and registers a callback. SceTouch's sampling loop calls this Remote Play
("ctrlp") callback for each panel with the freshly built kernel sample, before it is stored and
processed. While a gesture is active, the callback writes one finger into that sample, so the whole
system sees a real touch. The callback cannot be unregistered; it stays until reboot. The module also
hooks eight user-facing SceTouch read functions (`sceTouchPeek`, `sceTouchRead`, the `2`, `Region` and
`RegionExt` variants). If the driver callback could not be registered, these hooks rewrite the samples
returned to the reader instead (each sample placed by its own timestamp). They also feed the touch
recorder and the `touchdiag` counters. Starting a gesture also calls
`ksceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT)`, as a real touch reports user activity.

Gesture limits enforced in the kernel: move up to 10 s, rest before moving up to 5 s, hold up to 60 s.
The touch id increments per gesture (1 to 127).

**Gesture expiry (0.4.0).** A gesture (and a button hold) is published by the writer with a sequence lock
and a generation number (`common/gesture.h`, host-tested under TSAN). The driver callback never blocks: it
takes a consistent snapshot, reads the 32-bit microsecond clock *after* the snapshot, computes the elapsed
time with wrap-safe unsigned arithmetic, and when the gesture is over (plus 1 s grace) it clears it with a
compare-and-swap on the generation it read, so an expiring old gesture can never cancel a newer one that
replaced it in between. The keep-awake thread also sweeps every 2 s on the 64-bit clock, so a gesture
cannot come back when the 32-bit clock wraps (every 71 min 35 s) even if no touch sample was taken.
Touch injection is refused when SceTouch is not the validated build (NID `0xCAC035DE`) unless `ux0:data/vwagent/allow_unvalidated` exists.

**Kernel module lifetime.** `module_stop` refuses to stop: the plugin imports its syscalls, so the
module stays loaded until reboot.

## Build

`build.sh` builds both parts in Linux or WSL:

```sh
./build.sh
```

It:

1. uses `VITASDK` (default `~/vitasdk`) and puts `$VITASDK/bin` on `PATH`;
2. builds in `BUILD_DIR` (default `~/vw/build/vwagent`, outside the source tree; the directory is
   deleted and re-created on every run);
3. sets the build id (`VWA_BUILD_ID`, default: the short commit, `-dirty` if tracked files are modified),
   compiled into the kernel module and the plugin and reported by `hello`;
4. builds the kernel module (`kernel/`) and the loader (`loader/`), which also produce the weak stub
   libraries `libvwagent_stub_weak.a` and `libvwagent_ldr_stub_weak.a`;
5. builds the plugin (`plugin/`) against both;
6. publishes `vwagent.skprx`, `vwagent.suprx`, `vwagent_ldr.skprx` and `vwagent_ldr_dryrun.skprx` as one set
   (`publish_build.py`): the set is checked, kept unchanged in `out/bundles/<id>/` and copied to `out/`, with
   `out/build-manifest.json` written last. If the newest build fails, `out/` has no manifest and `install.py`
   refuses it; earlier builds stay installable with `--out out/bundles/<id>`. The manifest holds version, kernel API, build id, source commit, dirty flag, UTC build time,
   toolchain versions, and size, SHA-256 and CRC-32 of each file. `install.py` refuses files that do not
   match their manifest, and builds from dirty sources unless `--allow-dirty`.

All parts build with `-Wall -Werror`; on an error the script prints the compiler's error lines and stops.

**Host tests** (no console needed):

```sh
tests/run_c_tests.sh                               # WSL/Linux: the plugin's pure logic, ASAN+UBSAN and TSAN
python -m unittest discover -s tests/py -v         # vwa.py and install.py against a simulated console
```

The C tests build `plugin/{proto,lease,reqtab,owner,sha256,auth,dispatch}.c`, `common/gesture.h` and
`common/ldrrec.h` for the host (`plugin/pure.h` maps the SDK calls) and write loader vectors that
`tests/py/test_vwaldr.py` checks the Python port against.

To build by hand:

```sh
export VITASDK=~/vitasdk PATH=$VITASDK/bin:$PATH
mkdir -p build/kernel build/loader build/plugin
(cd build/kernel && cmake ../../kernel && make)
(cd build/loader && cmake ../../loader && make)
(cd build/plugin && cmake ../../plugin -DKERNEL_STUBS="$(pwd)/../kernel" -DLOADER_STUBS="$(pwd)/../loader" && make)
```

The plugin is built without newlib: `plugin/util.c` maps the few libc functions it needs onto
`sceClib*`.

## Install, update, uninstall

taiHEN loads two lines from its config (`ux0:tai/config.txt` if that file exists, else
`ur0:tai/config.txt`; `install.py` finds out which one is in effect and warns if the other one also
mentions vwagent):

```
*KERNEL
ur0:tai/vwagent.skprx

*main
ur0:tai/vwagent.suprx
```

With 0.4.0, `ur0:tai/vwagent.skprx` is the **loader**, and the agent itself lives in two slots. The config
lines never change during an update.

Kernel plugins are only loaded at boot, so every change takes effect after a **reboot**.

### Update design

Layout on the console (all on `ur0:`, which is mounted when `*KERNEL` plugins load):

| path | what |
|---|---|
| `ur0:tai/vwagent.skprx` | the loader (`vwagent_ldr.skprx`) |
| `ur0:tai/vwagent.suprx` | the plugin taiHEN loads; the loader copies it from the slot it boots, before SceShell starts |
| `ur0:tai/vwagent/a/`, `ur0:tai/vwagent/b/` | the two slots, each `vwagent.skprx` + `vwagent.suprx` |
| `ur0:tai/vwagent/rec0.txt`, `rec1.txt` | the update record, written alternately (`vwaldr1 seq=.. active=.. pending=.. tries=.. failed=.. a=size:crc,size:crc b=.. crc=..`) |
| `ur0:tai/vwagent/boot.txt` | one line per boot: slot, reason, load/sync/write results |

At boot the loader reads both records and uses the newest one whose CRC is valid (a torn write damages
only the record being written). It checks each slot's files against the sizes and CRC-32s in the record.
Then:

- nothing pending: boot the active slot (or, if its files are damaged, the other slot if that one is
  intact and not marked failed);
- a slot pending with `tries=0`: record `tries=1` first, then boot it **once**;
- a slot still pending at the next boot (nobody committed it), or whose files are damaged, or whose kernel
  module fails to load: mark it failed and boot the active slot. A failed kernel load falls back in the
  same boot.

`install.py` puts a new pair into the inactive slot, verifies it, stages it (`update stage`, which makes the
loader re-check the CRCs on the card), reboots, and then waits for the new agent and checks its version,
build id, kernel API and build, the slot it booted from, and its start-up health. Only then does it send
`update commit`. If any check fails it sends `update rollback` and reboots (when the new agent answers),
or tells you to reboot (when nothing answers): the loader then rolls back by itself because the slot was
tried once and never committed. **The new plugin never has to repair anything:** recovery is done by the
loader, which is old code, and by the host.

The installer uploads to a sibling file. On servers advertising `SITE STAGE` and `SITE COMMIT`,
the server reserves the target, checks the closed file against its expected SHA-256, and renames it
into place. Earlier servers use `<name>.part` and `SITE PUBLISH` or two renames. The installer reads
back data for verification on servers without HASH: staged and final bytes are compared with the
intended SHA-256 (the build manifest), never by size alone, and the rollback copy is kept until that check
passes. Deletions accept 200, 226 (VitaShell) and 250; a lost rename or delete reply is reconciled by
looking, never by sending it again. If interrupted between renames, run `install.py recover` to check the
installer's known destinations for rollback files. It removes a rollback copy only when the destination
matches an intended digest (build manifest, staged manifest, migration journal, or a valid record CRC);
otherwise it keeps both and names them. If both a legacy and a new rollback exist for one destination,
recovery stops for manual inspection.
Before writing anything, `install`, `migrate`, `update` and `restore-legacy` read and classify the console
(empty, 0.3.0 pair, A/B, interrupted, indeterminate: a denied or unanswered read is never taken for a
missing file) and copy both records, both slots, the fixed pair and both configs to
`host/backups/<UTC stamp>-<label>/` (`state.json` with presence, size and SHA-256, each copy checked
against a second read on the console; `backup.json` for the fixed pair).

### Migrating an installed 0.3.0

```sh
./build.sh
python host/install.py migrate --host <vita-ip>
```

1. Checks the effective config loads both lines; refuses if the console is not positively a 0.3.0 install
   (any valid record with a non-slot kernel module at the fixed path counts as an installed loader, whatever
   its version). Records are never deleted to "start over".
2. Backs up and verifies the console state (`host/backups/<stamp>-pre-migrate/`, see above): the fixed pair
   is the known-good pair. A journal (`host/backups/journal-<host>.json`) records it.
3. Uploads the old pair to slot `a` and the new build to slot `b`, each verified.
4. Writes the record `active=a pending=b`.
5. Replaces `ur0:tai/vwagent.skprx` with the loader (the only change at a fixed path).
6. Reboots through the 0.3.0 agent, waits 75 s, confirms the new agent (identity, API, slot `b`, health)
   and commits. On failure: rollback as described above; the console comes back with 0.3.0 from slot `a`.

A crash or power loss at any step leaves a bootable console: before step 5 nothing at the fixed paths
changed; after it the loader boots slot `b` once and then falls back to `a`. The one window where nothing
answers is a power loss between the two renames of step 5 (no kernel module at the fixed path, so the
0.3.0 plugin cannot load): run `install.py recover --port 1337` through VitaShell's FTP, reboot, and run
`migrate` again. It resumes (keeping the record) only when this host's journal matches the fixed pair on the
console; otherwise it refuses as indeterminate.

**Going back to the installed 0.3.0 pair**, at any time:

- loader in place, new agent not committed: reboot (twice at most): the loader returns to slot `a`;
- new agent committed: `python host/install.py rollback` does not apply (nothing pending); use
  `python host/install.py restore-legacy host/backups/<stamp>-pre-migrate` (through the agent's FTP, or
  `--port 1337` with VitaShell's FTP if no agent answers), then reboot. This puts the backed-up pair back
  at the fixed paths, removing the loader from the boot path.

### Updating (loader installed)

```sh
./build.sh
python host/install.py update --host <vita-ip>
```

Refuses while a slot is pending or the booted slot is not the active one. Use `--no-reboot` to stage only;
then `commit` after the reboot, or `rollback` before it. The staged build's identity is kept in
`host/backups/staged-<host>.json`, so `commit` in a later invocation checks the pending slot booted, the
version, build id and kernel API, health, and reads the committed record back; without that manifest it
refuses. A rollback is reported only with proof: a new boot ID (or, for 0.3.0, an uptime shorter than the
time since the reboot), the known-good slot booted and active, nothing pending, and health.

### First install

With VitaShell's FTP server running on the Vita (port 1337):

```sh
python host/install.py install --host <vita-ip>
```

This creates the slot directories, puts the build in slot `a`, writes the record `active=a`, copies the
plugin to `ur0:tai/vwagent.suprx` and the loader to `ur0:tai/vwagent.skprx`, saves the effective config to
`host/backups/config_<stamp>.txt`, and adds the two lines to it. The edit keeps every other line and the
file's line endings byte for byte (inserted lines use the file's own line ending); vwagent lines are put
after the plugin lines directly under `*KERNEL` / `*main`, and a missing section is appended. Then reboot
the console by hand (VitaShell cannot) and check with `python host/install.py status`.

### Uninstall

```sh
python host/install.py uninstall --host <vita-ip>             # through VitaShell's FTP (1337)
python host/install.py uninstall --host <vita-ip> --port 1338 # or through the agent's FTP
```

`uninstall` backs up the effective config to `host/backups/` and removes the two vwagent lines. It leaves
the files in `ur0:tai/` and `ux0:data/vwagent/` in place. Reboot to unload the agent, then delete
`ur0:tai/vwagent.skprx`, `ur0:tai/vwagent.suprx`, `ur0:tai/vwagent/` and `ux0:data/vwagent/` if you want
them gone. To switch the agent off without uninstalling it, send `disable` (or create
`ux0:data/vwagent/disabled`) and reboot.

### install.py commands and options

| command | does |
|---|---|
| `status` | effective config and its vwagent lines, the loader record, the agent's `hello` |
| `install` | first install (default `--port 1337`) |
| `migrate` | 0.3.0 fixed pair to A/B loader |
| `update` | new build into the inactive slot, reboot, confirm, commit |
| `commit` / `rollback` | finish or undo a pending slot by hand (`rollback` writes the record itself when no 0.4.0 agent answers) |
| `recover` | finish or undo interrupted installer replacements with `*.vwaold` or `.vwa-<id>.old` left |
| `restore-legacy BACKUP_DIR` | put a backed-up fixed pair back (no loader) |
| `uninstall` | remove the config lines (default `--port 1337`) |

| option | default |
|---|---|
| `--host H` | `VWA_HOST` environment variable, else the first line of `host/.vwa_host`, else the placeholder `192.168.1.100` |
| `--port P` | 1337 for `install` and `uninstall`, 1338 otherwise |
| `--out DIR` | `out/` (needs `build-manifest.json`) |
| `--no-reboot` | stop before rebooting |
| `--allow-dirty` | accept a build of uncommitted sources |
| `--health-timeout S` | 150: how long to wait for the new agent to be confirmed |

`install.py` uses the pairing key from `VWA_KEY` / `host/.vwa_key` on port 1338 if there is one.

## Command server reference (port 1339)

Connect with TCP to port 1339 and send one command per line (`\n` or `\r\n`). Each command gets exactly
one reply line:

- success: `OK <text or JSON>`
- failure: `ERR <message>`; errors added in 0.4.0 start with a code: `ERR E_<CODE> <text>`
- binary data: `OK <nbytes> <JSON>` followed by exactly `nbytes` bytes of payload (`capture` then sends
  one more line, see [capture](#capture)).

A line may start with a request id, `@<nonce>.<seq> <command>` (see
[Requests, outcomes and retries](#requests-outcomes-and-retries)).

Command names are case-sensitive (lower case). Arguments are separated by spaces. A line is at most 1023
bytes; a longer line is discarded **through its newline** and answered with `ERR E_LINE_TOO_LONG` (0.3.0
executed its tail as a command). A line with a NUL byte gets `ERR E_BAD_LINE`; a partial line at
disconnect is never executed. Every argument is parsed strictly: trailing junk, numbers out of range
(overflow included), empty or unknown button names and a zero button mask are errors, never clamped or
ignored. A session can stay idle for up to 900 s (socket timeout; `vwa.py` reconnects on its own before a
mutation when its connection was idle for 600 s or was closed). At most 6 sessions run at once; a 7th
connection gets `ERR too many sessions`.
Commands in one session run one after the other; `press`, `touch` and `swipe` reply only when the input
is finished.

You can try it with any line-based TCP client, for example `nc <vita-ip> 1339`.

### Commands

| command | arguments | reply | notes |
|---|---|---|---|
| `hello` | | `OK <JSON>` | Protocol 2 handshake (0.4.0): `agent`, `version`, `proto` (2), `build`, `boot_id` (random per agent start), `uptime_ms`, `nonce` (challenge for `auth`), `auth` (`anon` scopes, this session's scopes, store state), `kernel` (api, ok, build, fw, fw_validated, scetouch_nid), `loader` (slot booted, active, pending, failed, reason; `null` without the loader), `health`, `caps`. 0.3.0 answers `ERR unknown command 'hello'`: that is how clients tell the two apart. |
| `auth` | `ID CNONCE HMAC` | `OK {"id","scopes","proof"}` | Authenticate with a paired key, after `hello`. See [Access control](#access-control). |
| `caps` | | `OK <JSON>` | Capabilities only (also part of `hello`). See [Capabilities and firmware](#capabilities-and-firmware). |
| `stats` | | `OK <JSON>` | Counters for overhead measurements: sessions, lines, bytes in/out per server, CPU time (`runClocks`) of the agent's threads and of finished sessions, keep-awake ticks, gesture sweeps, log lines written/deferred/dropped and file writes, request-id table and ownership counters. |
| `req` | `NONCE.SEQ` | `OK {"id","state","boot_id"[,"reply"]}` | Outcome of an earlier request: `done` (with the stored reply line), `running`, `never-seen`, `evicted`, `unknown-client`. Read-only. |
| `own` | `[status]` \| `acquire HOLDER [TTL]` \| `use TOKEN` \| `renew TOKEN [TTL]` \| `release TOKEN` \| `break` | see [Ownership](#ownership) | Exclusive run/control ownership. |
| `capture` | `[X Y W H] [step N] [layer top\|app\|shell\|auto]` | `OK <nbytes> <JSON>` + pixels + `END ...` | Region capture with consistency checks. See [capture](#capture). |
| `measure` | `[on \| off \| status]` | `OK ...` | Measurement mode: log lines go to an 8 KiB RAM buffer instead of the memory card (written when the mode ends; overflow is counted as dropped). `on`/`off` need control scope and ownership. |
| `update` | `[status]` \| `stage a\|b KSIZE:KCRC USIZE:UCRC` \| `commit` \| `rollback` | `OK <JSON>` | Talks to the A/B loader. `stage` makes the loader re-check the slot's files on the card. Maintenance scope + ownership. See [Update design](#update-design). |
| `pair` | `ID SCOPES [LABEL]` | `OK {"id","scopes","secret"}` | Creates a key (maintenance scope). The secret is shown once and never stored for replay. |
| `keys` | | `OK {"anon","keys":[...]}` | Lists key ids, scopes and labels (never secrets). Maintenance scope. |
| `revoke` | `ID` | `OK revoked ID` | Removes a key. Refused for the last maintenance key while unauthenticated sessions lack maint. |
| `authmode` | `[legacy \| observe \| enforce]` | `OK ...` | Scopes of unauthenticated sessions: all (legacy, default), observe, none. Changing it needs an authenticated maintenance session. |
| `ping` | | `OK pong <version> kernel=<0\|1>` | `kernel=1` if the kernel module answered with the expected API version. |
| `help` | | `OK <list of command names>` | |
| `state` | | `OK <JSON>` | See [state](#state). |
| `screenshot` | | `OK <nbytes> <JSON>` + pixels | See [screenshot](#screenshot). |
| `launch` | `TITLEID [keep]` | `OK launched <TITLEID>` | Title ID must be 9 characters A-Z/0-9 (made upper case). Without `keep`, all other running apps are closed first (`sceAppMgrDestroyOtherApp`, then 0.8 s wait). Launches with `sceAppMgrLaunchAppByUri` on `psgm:play?titleid=<TITLEID>`, first with flags `0xFFFFF`, then `0x20000`. Error: `ERR launch 0x<code>`. Replies once the launch was requested, not when the app is up (`Agent.launch` waits until it is running). |
| `close` | `[TITLEID]` | `OK closed` | With a title ID: `sceAppMgrDestroyAppByName`. Without: closes all apps (`sceAppMgrDestroyOtherApp`). Error: `ERR close 0x<code>`. With kernel API 8 it waits up to 10 s for the process to exit (`OK closed (pid .. still exiting after 10 s)` otherwise); with API 9 it also ends auto-suspended apps (`OK closed (ended suspended TITLE)`). |
| `uri` | `<uri>` | `OK 0x<ret>` | `sceAppMgrLaunchAppByUri(<uri>)`, flags `0xFFFFF`, then `0x20000`. Error: `ERR 0x<code>`. |
| `press` | `BUTTONS [ms]` | `OK 0x<mask> <ms>ms hooks=0x<hooks>` | Holds the buttons for `ms` (default 120, 1..60000, raised to at least 20) and replies 50 ms after release. A value above 60000 is an error. |
| `hold` | `BUTTONS [ms]` | same as `press` | Same as `press` but replies at once. A later `press`/`hold` replaces the current one. |
| `release` | | `OK released` | Ends a `hold` early. |
| `touch` | `X Y [ms] [back]` | `OK front (X,Y)->(X,Y) 0+0+<ms>ms hooks=0x<hooks>` | Tap at screen pixel X (0..959), Y (0..543); finger down for `ms` (default 100, max 60000). `back` uses the rear panel. Replies after the finger lifts. When SceTouch is not the validated build: `ERR E_UNVALIDATED` (see [Capabilities and firmware](#capabilities-and-firmware)). |
| `swipe` | `X0 Y0 X1 Y1 [ms] [hold] [pre] [back]` | `OK front (X0,Y0)->(X1,Y1) <pre>+<ms>+<hold>ms hooks=0x<hooks>` | Finger rests `pre` ms (default 150, max 5000) on the start point, moves to the end point over `ms` (default 300, max 10000), stays `hold` ms (default 50, max 60000), lifts. See the timing note below. |
| `screen` | `on` \| `off` | `OK 0x<ret>` | `off`: `scePowerRequestDisplayOff`. Anything else (or nothing): `scePowerRequestDisplayOn`. Error: `ERR 0x<code>`. |
| `screen hold` | `[SECONDS]` | `OK <seconds left>` | Screen-on lease: turns the screen on and keeps it on for at least SECONDS (max 3600). Leases only extend: the screen stays on until the latest one expires, and no client can end another's. While a lease runs, every command extends it to at least 120 s from then. Without SECONDS, returns the seconds left. See [Power policy](#power-policy). |
| `keepawake` | `[1 \| 0 force \| 2]` | `OK <mode>` | Base power mode. 1 = no auto-suspend, the screen still turns off (default, at every boot). `0 force` = normal power management until the next boot: the console then suspends and leaves the network. `0` without `force`: `ERR`. `2` (0.2.x clients) takes a 600 s screen lease and leaves the mode at 1. Without an argument, returns the mode. Nothing is saved. |
| `reboot` | | `OK rebooting` | Cold reset (`scePowerRequestColdReset`) 0.5 s after the reply. |
| `disable` | | `OK disabled from the next boot (servers keep running until then)` | Creates `ux0:data/vwagent/disabled`. |
| `enable` | | `OK enabled` | Removes `ux0:data/vwagent/disabled`. |
| `log` | `<text>` | `OK` | Appends `client: <text>` to the agent log. Use it to mark test steps. |
| `diag` | | `OK {"ret","ctrl_hooks","ctrl_total","injected","fb_err":[4]}` | Button-hook mask, number of hooks attempted (10), the currently injected mask, last framebuffer capture errors (direct copy probe, user map, row copy, copy to caller). `ret` is -1 without the kernel module. |
| `touchdiag` | | `OK {"ret","touch_hooks","calls":[8],"with_data","written","last_ret","driver_cb","driver_calls","driver_written"}` | User-level touch hook mask and per-hook call counts, calls that returned data, samples rewritten at user level, last return value, whether the driver callback is registered, how often it was called and how many samples it wrote. |
| `touchrec` | `start` \| `stop` \| `get` | `start`/`stop`: `OK <entries>`; `get`: `OK <nbytes> {"n":<n>,"entry":368}` + entries | See [touchrec](#touchrec). |
| `quit` | | `OK bye` | Closes the session. |

Unknown commands get `ERR unknown command '<name>'`. Scope and ownership refusals: `ERR E_SCOPE needs <scope>`,
`ERR E_OWNED {holder...}`; both are answered before anything runs. Commands that need the kernel module (`press`,
`hold`, `touch`, `swipe`, `touchrec`, `screenshot`) fail with an `ERR` if it is missing or its API
version does not match.

**Buttons** are names joined with `+`, or a hex mask starting with `0x` (`SCE_CTRL_*` bits):
`select start up right down left l r l2 r2 l1 r1 l3 r3 triangle circle cross square ps volup voldown power`.
Names are lower case. An unknown name gives `ERR unknown button '<name>'`. Examples: `cross`,
`up+cross`, `l+r`, `0x4000`. Injection applies to controller ports 0 and 1 and to every process that reads
the pad through the hooked functions.

**Touch coordinates** are screen pixels (960x544). The agent doubles them to panel units (front panel
1920x1088). The finger is written as a single report (one finger); while it is down it replaces what the
real panel reports on that side.

**Timing of `touch` and `swipe`.** The reply comes `pre + ms + hold + 60` ms after the command, that
is after the finger has lifted. (Before 0.2.9, `swipe` parsed at most six numbers, so `pre` and a `back`
after it were ignored, and the reply came about 90 ms before the finger lifted.)

### state

Example (formatted):

```json
{
  "version": "0.4.0",
  "build": "1a2b3c4d5e6f",
  "boot_id": "9f8e7d6c5b4a3210",
  "kernel": 7,
  "uptime_ms": 183402,
  "battery": 87,
  "charging": 1,
  "battery_temp": 2950,
  "keepawake": 1,
  "screen_hold_s": 0,
  "foreground": "main",
  "fb": {"pid": 65581, "w": 960, "h": 544, "pitch": 960, "format": 0, "vblank": 10802},
  "apps": [{"titleid": "VITASHELL", "pid": 65803, "appid": 1}],
  "foreground_state": "app",
  "suspended": [],
  "ux0": {"free": 21474836480, "total": 31914983424},
  "ftp_sessions": 0,
  "cmd_sessions": 1,
  "measure": false,
  "health": {"healthy": true, "threads": true, "net": "0x00000000", "ftp": true, "cmd": true},
  "owner": {"held": false, "gen": 0}
}
```

`foreground_state`: `home` (SceShell on screen), `app` (an app AppMgr lists), `crashed` (the app layer is held
by an app AppMgr already dropped: it crashed and its crash dialog is up; `vwa.py close` touches the dialog's
OK, injected buttons do not reach it), `suspended` (kernel API 9: SceShell on screen, but an app AppMgr no
longer lists still has its process: the system suspended it after a few minutes without user activity; it is
listed in `suspended` and `close` ends it), `unknown` (no framebuffer). Only apps the agent saw in an earlier
`state` or `fbdiag` (the 4 most recent) can be reported as suspended.

| field | meaning |
|---|---|
| `version` | agent version (`VWA_VERSION_STR`) |
| `kernel` | kernel API version, 0 if the kernel module is missing or does not match |
| `uptime_ms` | milliseconds since boot |
| `battery`, `charging`, `battery_temp` | `scePowerGetBatteryLifePercent`, `scePowerIsBatteryCharging` (0/1), `scePowerGetBatteryTemp` (raw value) |
| `keepawake` | base power mode (1 or 0) |
| `screen_hold_s` | seconds left on the screen-on lease, 0 if none |
| `foreground` | owner of the framebuffer on screen: `main` for SceShell (LiveArea, lock screen), a title ID, or `pid:0x<pid>` if no name is known. `null` without the kernel module. |
| `fb` | framebuffer on screen: owner pid, width, height, pitch, pixel format, vblank count. `null` without the kernel module. |
| `apps` | running apps (`sceAppMgrGetRunningAppIdListForShell`, at most 16): title ID, pid, app id |
| `ux0` | free and total bytes on `ux0:`; missing if the query failed |
| `ftp_sessions`, `cmd_sessions` | open sessions |
| `build`, `boot_id` | build id of the plugin; random id of this agent start (changes at every boot) |
| `health` | start-up health (listeners actually up) |
| `owner` | run/control ownership: held, holder, seconds left |

The JSON is built with a bounded writer: if it would not fit (3 KiB), the reply is `ERR E_INTERNAL reply too large`, never a truncated JSON.

The values in the example are illustrative.

### screenshot

Reply header: `OK <nbytes> {"w":960,"h":544,"format":0,"foreground":"main","vblank":12345}`, then
`nbytes` = `w * h * 4` bytes: rows top to bottom, `w * 4` bytes each with no padding. With pixel format 0
(`SCE_DISPLAY_PIXELFORMAT_A8B8G8R8`) the bytes of each pixel are R, G, B, A; the alpha byte is often 0.

The screenshot is what the display shows: with kernel API 11 the app's layer with SceShell's layer (its
dialogs, notifications and menus) blended over it, or SceShell's alone on the home screen; the header then
has `"overlay_pid"` (SceShell's pid, 0 without an overlay). Older kernels give the app's layer only. The first
64 KiB strip is read before the header is sent, so a failure gives an `ERR` line instead of a header:
`ERR no framebuffer (kernel module ok|missing)`, `ERR bad framebuffer size`, `ERR out of memory`, or
`ERR framebuffer read 0x<ret> E_... (probe .. map .. row .. out ..)`. Every strip is read with the owner
and geometry of the first one; if a later strip fails, or the framebuffer changed owner or size, the
agent **closes the connection** (the client sees a short payload and an error). 0.3.0 sent zero-filled
strips instead. `capture` reports such failures in-band.

### capture

`capture [X Y W H] [step N] [layer L]`: the region (default: the whole screen) of the display, every
`N`th pixel and row (`N` 1..16). The region must lie inside the framebuffer (`ERR E_REGION` otherwise).

Layers (kernel API 11; older kernels only `auto`): the display shows two layers, the app's framebuffer and
SceShell's on top of it. While an app runs, SceShell's layer is fully transparent unless SceShell draws
something over the app: the crash dialog, notifications, the quick menu (seen on the console 2026-12-07: alpha
255 for the dialog, 77 for the dimming wash around it). `top` (the default) is what the display shows:
SceShell's layer blended over the app's by its alpha (straight alpha), or SceShell's layer alone on the home
screen. `app` and `shell` read one layer as it is; `auto` is the pre-API-10 view (the app's layer if there is
one, else SceShell's), which misses SceShell's dialogs over an app. `top` reads both layers, so a full-screen
capture with an app in front takes about 1.5 s instead of 1 s.

```
OK <nbytes> {"w","h","x","y","rw","rh","step","ow","oh","format","pid","pitch","foreground","vblank","base",
             "layer","overlay_pid"}
<nbytes = ow*oh*4 bytes>
END {"ok":true,"strips","vblank_first","vblank_last","flips","mixed","overlay_pixels","overlay_vblank":[first,last]}
```

`pid`, `foreground` and the consistency checks refer to the base layer (the app's, for `top` with an app in
front); `overlay_pid` is SceShell's when its layer was blended in, `overlay_pixels` the number of pixels
where it was not fully transparent.

or, when a strip after the first fails (owner or geometry changed, `E_FB_CHANGED`; buffer gone,
`E_NO_FB`; read error, `E_FB_READ`): the remaining bytes are sent as zeros to keep the framing, followed by
`END ERR <code> 0x<ret> {"strips_ok",...}`, and the client must discard the data. `mixed` is true if the
same owner flipped buffers between strips (the image can combine two frames). `Agent.capture()` checks
the header, the payload length and the trailer and raises `CaptureError` on any mismatch.

### touchrec

A recorder for the touch data that user-mode readers receive (front panel only), to compare a real
gesture with an injected one.

- `touchrec start` clears the recorder and arms it; `touchrec stop` disarms it. Both reply with the number
  of entries recorded so far.
- While armed, every call to a hooked SceTouch read function on the front panel is recorded if the newest
  sample has a finger down or an injected gesture is running, up to 64 entries.
- `touchrec get` returns the entries: `OK <n*368> {"n":<n>,"entry":368}` followed by `n` entries of 368
  bytes, little-endian: `u32 now, u32 samples, u32 injecting, u32 0, u32 timestamps[16]`, then the first
  and the newest sample of the call, 144 bytes each, in `SceTouchData` layout.

Since 0.4.1 the recorder state follows the rules in `common/touchrec.h` (host-tested under TSAN): `start`
waits for reads that are still being recorded before it clears, so a recording holds only its own entries,
and `get` returns only complete entries, also while recording. If such a read does not finish within 100 ms,
the command fails with `ERR 0x80f70006`.

`Agent.touchrec("get")` decodes the entries into dictionaries.

## Requests, outcomes and retries

A reply can be lost (Wi-Fi drop, timeout) after the agent already ran the command. Repeating a mutation
blindly can then run it twice (0.3.0's `vwa.py` did that). 0.4.0 fixes this with request ids:

- A client prefixes a mutating command with `@<nonce>.<seq> `: `nonce` is 1-23 characters `[A-Za-z0-9_-]`,
  fresh for each client instance; `seq` counts 1, 2, 3, ... (gaps allowed). The agent binds the id to the
  exact command text.
- The agent remembers the last **64** mutating requests and **16** nonces of this agent run, in RAM.
  Retention is bounded and **nothing survives a reboot**; `hello`'s `boot_id` changes at every start.
- The same id again: the stored reply is returned and the command is **not** run again (`E_IN_PROGRESS`
  while it still runs). The same id with a different command: `E_ID_REUSE`. An id older than what is
  remembered: `E_EVICTED` (outcome unknown, nothing run). A nonce the agent does not know with `seq` > 1:
  `E_UNKNOWN_CLIENT` (the agent restarted; nothing run). Read-only commands and binary replies are never
  stored; `pair` replies (they carry a secret) are never stored.
- A stored request belongs to its principal: the authenticated key id (or anonymous) together with the
  scopes held. Another principal using the same id gets `E_ID_OTHER` (nothing run, nothing shown): a stored
  reply can carry the requester's data (the token of `own acquire`), and the sub-command scope checks
  (`update commit`, `own break`, ...) ran for the requester's scopes.
- `req <nonce>.<seq>` reports `done` (with the reply), `running`, `never-seen`, `evicted`,
  `unknown-client` or, for another principal's request, `other-principal` (no reply), without running
  anything.

What this does **not** give: exactly-once beyond the retention window or across a reboot. A request whose
entry and nonce were both evicted (64 newer mutations and 16 newer clients) and that is retried with
`seq` 1 would run again.

`vwa.py` (`Agent.call` / `Agent.raw`):

| situation | behaviour |
|---|---|
| read-only command, connection fails | retried once on a new connection |
| mutation, reply arrives | `OK` returned / `ERR` raised as `AgentError` (confirmed failure) |
| mutation, reply lost, 0.4.0 | **not re-sent**; reconnects and asks `req`: `done` gives the confirmed reply (success or failure), `running` is polled; `never-seen` is checked again 1 s later; anything else raises `OutcomeUnknown` (`.req_id`, `.state`) |
| mutation, reply lost, agent restarted meanwhile | `OutcomeUnknown(state="restarted")` |
| mutation, reply lost, 0.3.0 | `OutcomeUnknown` at once (no ids) |
| `E_UNKNOWN_CLIENT` | nothing ran: the client takes a new nonce and sends the command as a new request |
| connection idle >= 600 s or closed by the agent | reconnects **before** sending a mutation |

`Agent.retry(exc)` re-sends an `OutcomeUnknown` request with its **original** id, on explicit request
only: the agent runs it only if it never ran. It refuses when the agent restarted or forgot the id.
CLI: exit status 3 for an unknown outcome.

**Completion.** `launch` waits until the title is in the running list, `close` until it is gone from the
list and the screen, `reboot` until an agent answers from a **new** boot (`boot_id`, or uptime on 0.3.0);
otherwise `CompletionTimeout` (an `AgentError` and a `TimeoutError`). All deadlines use a monotonic clock.

### Ownership

One controller at a time can hold the console: `own acquire <holder> [ttl]` (ttl 5..600 s, default 60)
returns a token. While it is held, global mutations from sessions that did not present the token are
refused with `ERR E_OWNED {"held":true,"holder":..,"left_s":..}`: `launch close uri press hold release
touch swipe reboot disable enable`, `screen off`, `keepawake 0 force`, `touchrec start|stop`, `measure
on|off`, `update stage|commit|rollback`, `pair revoke authmode`, and FTP writes that need maintenance scope.
Read-only commands and screen leases stay open to everyone. Nobody holding it means 0.3.0 behaviour.

- renew: `own renew TOKEN [ttl]`; a lapsed ownership is simply free again (checked lazily);
- cancel: `own release TOKEN`;
- other connections of the holder: `own use TOKEN` (commands), `SITE OWN TOKEN` (FTP);
- operator recovery: `own break` (maintenance scope), or a reboot (RAM only).

`Agent.control(holder, ttl)` is a context manager: it acquires, renews from a background thread on its own
connection, re-presents the token after reconnects, and releases at the end.

### Jobs

`vwa.py job run SPEC.json [--journal J] [--retry-unknown]` runs a bounded test job: at most 64 steps from
a fixed list (`upload`, `launch`, `wait_file`, `wait_exit`, `wait_foreground`, `collect`, `close`,
`press`, `screenshot`, `sleep`), remote paths only under `/ux0:/` (not `ux0:tai` or the agent's own
data), waits at most 4 h. There is no shell or arbitrary command. The journal records each step's
status and structured errors; a re-run skips finished steps, resumes transfers, and for an interrupted
`launch`/`close`/`press` checks the console's state instead of repeating it (`--retry-unknown` to send it
again on purpose). A `launch` or `close` the agent acknowledged is recorded as `accepted` at once; when its
completion is not seen (timeout, lost observation) it stays `accepted` and is never sent again, not even
with `--retry-unknown`: only a successful app enumeration showing the effect completes it. `failed` means a
confirmed refusal. The journal keeps error classes and agent error codes, not reply or message text.

## Access control

Off by default ("legacy": every client has every scope, as 0.3.0). It covers both ports.

**Scopes:** `observe` (state, captures, FTP reads), `control` (input, launch/close, reboot, FTP writes
outside system paths), `maint` (update, access changes, FTP writes to `ur0:`, `ux0:tai`,
`ux0:data/vwagent`, `os0:`, `vs0:` and other system devices). The credential store
`ux0:data/vwagent/auth/` and the stores a reset moved aside (`ux0:data/vwagent/auth.reset<N>/`) can never
be read or written over FTP, whatever the scope. Renaming or removing (`RNFR`/`RNTO` source and
destination, `DELE`, `RMD`, `SITE PUBLISH`) needs the strongest scope of anything protected below the path,
and is refused for every ancestor of the credential store (`ux0:data`, `ux0:data/vwagent`, `ux0:`), so a
protected tree cannot be moved out of the policy's reach.

**Enrolment and migration** (deliberate, never automatic):

```sh
python host/vwa.py pair ci all "build box" --save host/.vwa_key      # 32-byte key, shown once
python host/vwa.py authmode observe      # now: unauthenticated clients may only observe
python host/vwa.py authmode enforce      # or: nothing without a key
```

`authmode` must be sent by a session authenticated with a maintenance key (so the key is proven to work
before others are locked out). `revoke ID` removes a key, but not the last maintenance key while
unauthenticated sessions lack maint. `authmode legacy` goes back.

**Credential storage:** console: `ux0:data/vwagent/auth/keys.txt` (written as `.new`, read back, renamed),
holding the secrets in hex. Host: `VWA_KEY=ID:HEX`, or the file `VWA_KEY_FILE` / `host/.vwa_key` (git
ignores it). A store that exists but cannot be parsed makes the agent **fail closed** (no scopes) until
recovered. "No store" means legacy only when `ux0:data/vwagent` exists and can be read; if it cannot (memory
card missing, `ux0:` not mounted), a store may exist unseen, so the agent fails closed to **observe-only**
(`authmode` reports `store: no-card-observe`) until the card is back and the console restarted.

**Login:** command port: `hello` gives a fresh nonce; `auth ID CNONCE HMAC` with
`HMAC = HMAC-SHA256(secret, "vwa1|cmd|<nonce>|<cnonce>|<ID>")`; the reply's `proof` is
`HMAC-SHA256(secret, "vwa1-proof|cmd|...")`, which `vwa.py` checks (the console proves it has the key).
One try per challenge, 300 ms delay after a failure. FTP: `USER <ID>` answers `331 vwa1 <nonce>`; `PASS
vwa1:<cnonce>:<hmac>` with context `ftp`; `230 ... proof <hex>`. Any other USER/PASS gets the
unauthenticated scopes (`530` when those are none). `USER` and a failed `PASS` drop the session back to
the unauthenticated scopes: an earlier login is never kept. An unknown key id costs the same HMAC as a
known one.

**Recovery** needs physical access: L + R + Triangle at start, or the file `ux0:data/vwagent/auth_reset`
(see [Safety](#safety)).

**Threat model, honestly.** This keeps other devices on the LAN without the key from controlling or
reading the console, and a recorded login cannot be replayed (fresh nonces). It does **not** encrypt
anything: commands, replies, screenshots and files travel in plaintext, so anyone who can see the traffic
sees them, and an active attacker on the path can take over an authenticated TCP session after login. The
secret itself crosses the network once, in the `pair` reply. HMAC-SHA256 is implemented in the plugin
(`plugin/sha256.c`, tested against NIST and RFC 4231 vectors); SceShell offers no TLS to build on.

## Capabilities and firmware

`hello` (and `caps`) report what this agent can do, so clients do not guess from version numbers:

```json
{"capture":{"v":2,"enabled":true,"roi":true,"step":true,"consistency":"owner+geometry","validated":true},
 "input":{"buttons":true,"validated":true},
 "touch":{"enabled":true,"validated":true,"override":false,"driver_cb":1,"remote_play":"unsupported"},
 "tracing":{"touchrec":true,"io_trace":false},
 "maintenance":{"ftp_hash":"sha256","ftp_publish":true,"ftp_resume":true,"loader":true,"update":"ab-loader"},
 "ids":{"entries":64,"clients":16},"ownership":true,"measure":true,"auth":"hmac-sha256"}
```

**Only the tested SceTouch is validated.** Touch injection depends on SceTouch internals, so the kernel
module reads the module NID of the loaded SceTouch (`taiGetModuleInfoForKernel`) and refuses touch
(`E_UNVALIDATED`, in the plugin and again in the kernel module) unless it is `0xCAC035DE`, the SceTouch of
the tested console (fw 3.65; read from the module info in its code segment, 2026-12-06). The firmware
version is not used for this: HENkaku's version spoofing changes what `ksceKernelGetSystemSwVersion`
reports (the tested console reports 3.74), so `fw` in `hello`/`kinfo` is informational only.
`kernel.fw_validated` keeps its name (kernel API 7) and now means "this SceTouch is the validated one".
Creating `ux0:data/vwagent/allow_unvalidated` on the console lifts this at your own risk. Captures and buttons use documented exports and stay on, reported with
`validated:false`.

**Remote Play.** The touch injection uses SceTouch's Remote Play ("ctrlp") callback slot. Coexistence
with an active PS4 Remote Play session has **not** been tested; it is reported as `unsupported` until
hardware gate 8 (`host/hwgates/g8_remote_play.py`) passes.

## Host tools: vwa.py

`host/vwa.py` is a single-file client: a library (`from vwa import Agent`) and a CLI. Python 3.8+, no
dependencies.

### Choosing the console

Set the console's IP address with `--host <ip>` (must be the first argument), the `VWA_HOST`
environment variable, or a one-line file `host/.vwa_host` holding the address (git ignores it). Without
any of them the scripts use the placeholder `192.168.1.100`.

```sh
export VWA_HOST=<vita-ip>
python host/vwa.py state
```

In Git Bash on Windows, also set `MSYS_NO_PATHCONV=1`, see [Notes and pitfalls](#notes-and-pitfalls).

### CLI commands

| command | does |
|---|---|
| `ping` | prints `pong <version> kernel=<0\|1>` |
| `hello` / `caps` / `stats` | prints the handshake, capabilities or counters (0.4.0) |
| `state` | prints the `state` JSON, indented |
| `dialog [dismiss]` | whether SceShell's message box (crash dialog, "did not power off correctly", ...) is on screen; `dismiss` turns the screen on and presses its OK |
| `capture X Y W H [step] [out.png] [--layer L]` | region capture (layer `top` by default, see [capture](#capture)); prints header, trailer and byte count |
| `running` | running title ids |
| `own ...`, `req ID` | ownership and request lookup, as the server commands |
| `pair ID SCOPES [LABEL] [--save FILE]`, `keys`, `revoke ID`, `authmode [...]` | access control |
| `measure on\|off\|status` | measurement mode |
| `hash REMOTE` | SHA-256 of a remote file, computed on the console |
| `job run SPEC.json [--journal J] [--retry-unknown]`, `job status J` | bounded test jobs |
| `screenshot [out.png]` | saves a PNG (default name `vita_<YYYYMMDD_HHMMSS>.png`) and prints the name and info |
| `launch TITLEID [keep]` | launches an app; without `keep` other apps are closed first |
| `close [TITLEID]` | closes one app or all apps, then waits up to 10 s until it is gone from the running list and the screen |
| `press BUTTONS [ms]` | presses buttons (default 120 ms) |
| `hold BUTTONS ms` | holds buttons, returns at once |
| `release` | ends a hold |
| `touch X Y [ms]` | taps (front panel; the CLI has no `back` option, use `raw`) |
| `swipe X0 Y0 X1 Y1 [ms] [hold]` | swipes (front panel) |
| `locked` | prints `True` if the lock screen is showing (see `lock_screen_showing`) |
| `unlock` | wakes the display and peels the lock screen if it is showing; prints `True` if it unlocked, `False` if it was not locked |
| `keepawake [1 \| 0 force]` | sets or prints the base power mode |
| `screen on\|off` | wakes or blanks the display |
| `screen-hold SECONDS` | takes or extends a screen-on lease; prints the seconds left |
| `reboot [--no-wait]` | reboots and checks the boot identity unless `--no-wait` is supplied |
| `wait-up [seconds]` | waits until the agent answers `ping` (default 180 s) |
| `disable` / `enable` | as the server commands |
| `log-tail [n]` | prints the last `n` lines (default 30) of `ux0:data/vwagent/log.txt` |
| `ls PATH` | lists a directory (`d` marks directories); default `/` lists the devices |
| `get REMOTE [LOCAL]` | downloads a file, streamed and resumable (default local name: the remote base name); prints the transfer stats |
| `put LOCAL REMOTE` | uploads a file, streamed, resumable, verified and published by rename; prints the stats |
| `rm PATH` | deletes a file |
| `mkdir PATH` | creates a directory (no error if it exists) |
| `raw "COMMAND LINE"` | sends any command-server line and prints the reply after `OK` |

Global options before the command: `--host IP`, `--key ID:HEX` or `--key-file F`. Errors print
`error: <message>` and exit with status 1; an unknown outcome prints `outcome unknown: ...` and exits 3. Remote paths use the FTP path style
`/ux0:/data/file`.

Examples:

```sh
python host/vwa.py ping
python host/vwa.py screenshot shot.png
python host/vwa.py launch VITASHELL
python host/vwa.py press up+cross 200
python host/vwa.py touch 480 272
python host/vwa.py swipe 100 272 860 272 400 50
python host/vwa.py unlock
python host/vwa.py put local.bin /ux0:/data/x.bin
python host/vwa.py get /ux0:/data/vwagent/log.txt
python host/vwa.py raw "screen on"
python host/vwa.py raw "touch 480 272 100 back"
python host/vwa.py reboot
```

### Python API

```python
from vwa import Agent, AgentError

a = Agent("<vita-ip>")          # or Agent() to use VWA_HOST
a.wait_up()
a.raw("screen on")
a.unlock()
a.launch("VITASHELL")
a.wait_foreground("VITASHELL", timeout=30)
a.press("cross")
a.put("bench.vpk", "/ux0:/data/bench.vpk")
a.wait_file("/ux0:/data/bench_done.txt", timeout=600)
print(a.get("/ux0:/data/bench_result.txt").decode())
a.screenshot_png("after.png")
```

The `Agent` keeps one command connection open. File transfers use independent FTP connections by default.
For a series of small files, use [batched transfers](#batched-transfers).
On connect it sends `hello`; an agent that does not know it is treated as 0.3.0 (protocol 1: no ids, no
captures, no ownership, FTP without HASH), so the same client drives both.

| method | returns | does |
|---|---|---|
| `Agent(host=VWA_HOST, timeout=15, key=None)` | | Client for one console. `timeout` is the default socket timeout in seconds. `key`: `(id, secret)`, `None` to load one from `VWA_KEY` / `host/.vwa_key`, `False` for none. |
| `connect()` / `close_conn()` / `probe()` | | Open / close the command connection (normally automatic); `probe()` returns the protocol (2 or 1). |
| `raw(line, timeout=None)` | reply text after `OK ` | Sends one command line. Raises `AgentError(reply)` on `ERR` and `OutcomeUnknown` if a mutation's reply was lost and could not be resolved (see [Requests, outcomes and retries](#requests-outcomes-and-retries)). Never re-sends a mutation. |
| `call(line, timeout=None)` | `(ok, text)` | As `raw` without raising on `ERR`. |
| `retry(exc)` | `(ok, text)` | Explicit re-send of an `OutcomeUnknown` under its original id. |
| `hello()` / `caps()` / `stats()` / `req(id)` | dict | 0.4.0 handshake, capabilities, counters, request status. |
| `control(holder=None, ttl=60)` | context manager | Exclusive ownership while the block runs (see [Ownership](#ownership)). `own_acquire()`, `own_release()`, `own_status()` for manual use. |
| `system_dialog()` / `dismiss_dialog()` | bool | SceShell's standard message box (a dark panel with OK), which `state` cannot see: detected from 10 sampled pixels; dismissed with a touch on OK after turning the screen on. `unlock()` warns when one is up. |
| `capture(x, y, w, h, step=1, layer=None)` | `(header, bytes, end)` | Region capture, validated (header vs payload length, trailer). `CaptureError` otherwise. `layer`: `top` (the agent's default), `app`, `shell`, `auto`. |
| `measure(on=None)` | | Measurement mode on/off/status. |
| `upload(src, remote)` / `download(remote, local)` | stats dict | Streamed transfers: resume after a break (prefix checked with `SITE HASH`), SHA-256 verification (size on 0.3.0), publish by rename with rollback on replacement failure. `StorageFull` on a full card. |
| `ftp_batch(max_files=64)` | context manager | Reuse one FTP connection per calling thread for up to `max_files` transfer attempts. |
| `file_hash(remote)` | hex | SHA-256 computed on the console. |
| `ping()` | str | `pong <version> kernel=<n>` |
| `state()` | dict | The `state` JSON. |
| `running()` | list of str | Title IDs of running apps. |
| `launch(titleid, keep_others=False, wait=20)` | str | `launch`, then waits until the title runs (`CompletionTimeout` otherwise; `wait=0` to skip). |
| `close(titleid="", wait=10)` | str | Closes one or all apps and waits up to `wait` s until they left the running list and the screen (`CompletionTimeout` otherwise). Returns `"nothing to close"` if nothing matched. |
| `press(buttons, ms=120)` | str | `press`. |
| `hold(buttons, ms)` | str | `hold`. |
| `release()` | str | `release`. |
| `touch(x, y, ms=100, back=False)` | str | `touch`. |
| `swipe(x0, y0, x1, y1, ms=300, hold=50, back=False, pre=150)` | str | Sends `swipe x0 y0 x1 y1 ms hold pre [back]`: rest `pre` ms on the start point, move over `ms`, hold `hold` ms at the end. Returns after the finger lifts. |
| `screenshot()` | `(info dict, bytes)` | Raw screenshot: header JSON and `w*h*4` pixel bytes. |
| `screenshot_png(path)` | info dict | Saves a PNG (alpha forced to 255). Warns if the pixel format is not 0. |
| `lock_screen_showing(stats=None)` | bool | True if the framebuffer owner is `main`, the screen is 960 wide, and the pixels listed in `host/lockscreen_sig.json` (the lock screen's peel corner, independent of the wallpaper) match within an average difference of 20. On 0.4.0 only the signature's bounding box is captured (`capture` of 36x85 pixels: 12 KB instead of 2 MB); 0.3.0 needs a full screenshot. `stats` receives the method and the bytes moved. |
| `unlock()` | bool | First calls `settle()`. Sends `screen on`, waits 1.5 s; if the lock screen is showing, swipes from (915,130) to (700,475) over 300 ms (the path of a recorded real peel) and polls for up to 5 s. True if unlocked, False if it was not locked; raises `AgentError` if it is still locked. When this client's own `reboot()` led to the current boot, the "did not power off correctly" box that reboot always leaves is saved as a screenshot in the temp folder and dismissed; any other box is only reported. |
| `settle()` | boot ID | Waits, without commands, until the console has been up `BOOT_SETTLE_S` (150 s). `reboot(wait=True)` and `unlock()` call it. |
| `keepawake(mode=None)` | int | Reads or sets the base power mode (`1`, or `"0 force"`). Do not save and restore it around a test. |
| `screen_hold(seconds)` | int | `screen hold`: turns the screen on and keeps it on for at least `seconds`. Returns the seconds left. |
| `screen_on_lease(seconds=90, renew=30)` | context manager | Keeps the screen on while the block runs: takes a lease, and a background thread renews it every `renew` s on a short-lived connection of its own. The screen turns off again within `seconds` after the block ends or the process dies. Also renews across a `reboot()`. |
| `log(text)` | str | `log`. |
| `touchrec(action)` | int or list | `"start"` / `"stop"` return the entry count; `"get"` returns decoded entries (`now`, `n`, `injecting`, `ts`, `first`, `newest`, each sample with `ts`, `status`, `num`, `reports` and `raw` hex). |
| `reboot(wait=True, timeout=180)` | seconds or None | Sends `reboot` (a lost reply is expected and not chased). With `wait`, sleeps 75 s (`BOOT_QUIET_S`) without contacting the console, then `wait_up(timeout)`, then compares boot IDs or legacy uptimes. An unchanged boot raises `CompletionTimeout`. Missing or incomparable evidence raises `OutcomeUnknown`. Without an initial mark the client stops before sending. |
| `wait_up(timeout=180)` | seconds | Polls `ping` every 3 s until it answers. Raises `CompletionTimeout` (a `TimeoutError`). |
| `wait_foreground(titleid, timeout=30, present=True)` | seconds | Polls `state` every 0.5 s until `foreground` is (or with `present=False`, is not) `titleid`. |
| `app_status(titleid, st=None)` | str | Returns `running`, `foreground`, `suspended`, `crashed` or `exited`. An invalid app list cannot establish exit. |
| `wait_app_exit(titleid, timeout=600, poll=1.0)` | seconds | Waits for confirmed exit. Suspended, foreground and crashed titles still count as present. |
| `ftp(attempts=6)` | `ftplib.FTP` | Logged-in FTP session on port 1338, retried with growing delays. |
| `get(remote, local=None)` | bytes | Downloads a file; with `local`, saves to disk and reads the file back into memory. Use `download()` for large files. |
| `put(local_or_bytes, remote)` | int | Uploads a file or a `bytes` object via `upload()`; returns the size. |
| `exists(remote)` | bool | `SIZE` succeeds. |
| `rm(remote)` | | Deletes a file. |
| `mkdir(remote)` | | Creates a directory; ignores "already exists" (`0x80010011`). |
| `ls(remote)` | list of dict | `{name, dir, size}` per entry. |
| `wait_file(remote, timeout=600, poll=2.0)` | seconds | Waits until a file exists. |

Module level: `AgentError`, `OutcomeUnknown`, `CompletionTimeout`, `StorageFull`, `CaptureError`,
`JobError`, `Job`, `is_read_only(line)`, `write_png(path, w, h, rgba)`, `DEFAULT_HOST`, `CMD_PORT`
(1339), `FTP_PORT` (1338), `BOOT_QUIET_S` (75), `BOOT_SETTLE_S` (150).

**Command log.** Every client appends each command, reply, connection and FTP command to `out/vwa-cmdlog/<UTC date>.log` in the VitaWorks checkout (or `vwa-cmdlog` in the temp folder), one line with UTC time in ms, process ID, host, direction and metadata only: operation class (a command or FTP verb from a fixed list, else `other`), request id, byte count, reply time and result class (`OK`, `ERR` or the `E_` code). Arguments, paths, reply text and exception messages are never written. After a console crash, the last lines across all client processes show what reached it last. Loopback hosts are skipped, and `VWA_CMDLOG_DIR` picks another folder or `off` disables the log. `Agent.io` counts the bytes moved on both ports
(host-side record).

### Batched transfers

```python
with a.ftp_batch(max_files=64):
    for local, remote in files:
        a.upload(local, remote)
        a.download(remote, local + ".verified")
```

The context applies to `upload`, `put`, `download` and `get`. Each worker opens its own context.
The client caches FEAT for that connection and drops the connection after an error, a change in
connection settings or the configured limit. Raw `ftp()` calls remain independent. Keep at least
one of the four FTP slots free if other clients share the console.

For streaming calls, `bytes` is the final size and `moved` counts payload transferred across attempts.
`repeated_bytes` counts overlapping payload ranges within this call. A prefix from a previous call
does not count as repeated traffic. Progress callbacks receive the current logical offset and total
size. Verification and commit get an extra second per MiB on top of the FTP timeout. After a lost
publish reply the client checks the destination size and SHA-256 before deciding whether to resend.
A successful confirmation sets `reconciled` to true.

Each upload and download includes `timings_s` in seconds. The client accumulates `payload`,
`verify`, `publish` and `confirm` across all attempts. The `other` field includes setup and retry
delays. Their sum is `total` apart from rounding. Server work performed while the client waits
for a reply also contributes to that client phase. Do not add server counters to this elapsed time.

Downloads stage in a source-specific `.vwa-<id>.part` beside the local destination, then publish with
`os.replace`. Local workers coordinate through a per-destination lock. For uploads to older servers,
that lock only coordinates cooperating clients on the same host. Use the negotiated protocol for
multiple machines. Existing legacy partials are left alone.

## FTP server (port 1338)

A small FTP server for scripted transfers. Paths follow VitaShell's FTP server: `/` is a virtual root
that lists the devices, and `/ux0:/data/x` means `ux0:/data/x` on the Vita.

| command | behaviour |
|---|---|
| `USER`, `PASS` | Without access control any user name and password are accepted (`331`, `230`). Key login: `USER <id>` -> `331 vwa1 <nonce>`, `PASS vwa1:<cnonce>:<hmac>` (see [Access control](#access-control)). Every path is checked against the session's scopes (`530`, `550 Access denied`). |
| `SYST` | `215 UNIX Type: L8` |
| `FEAT` | Lists `SIZE`, `MDTM`, `REST STREAM`, `UTF8`, `HASH SHA-256*`, `SITE PUBLISH`, `SITE STAGE`, `SITE COMMIT`, `SITE UNSTAGE`, `SITE HASH`, `SITE OWN`. |
| `OPTS`, `TYPE`, `MODE`, `STRU`, `NOOP`, `ALLO` | `200 OK`, ignored. Transfers are always binary. |
| `PWD`, `XPWD` | Current directory. |
| `CWD`, `XCWD`, `CDUP` | Changes directory if it can be opened. |
| `PASV` | Passive mode. Reports the IP address of the control connection and a port chosen by the system. The data socket waits 20 s for the client. Only the control connection's peer address may connect; any other is dropped (`425 No data connection`). |
| `EPSV` | `500 Use PASV` |
| `PORT`, `EPRT` | `502`: active mode is not supported. |
| `LIST [-options] [path]` | `perms 1 vita vita size Mon dd hh:mm name` lines (no year). Options starting with `-` are skipped. At `/`, lists the devices that can be opened (`ux0:`, `ur0:`, `uma0:`, `imc0:`, `xmc0:`, `grw0:`, `gro0:`, `os0:`, `pd0:`, `sa0:`, `tm0:`, `ud0:`, `vd0:`, `vs0:`, `uw0:`, `host0:`, `sd0:`). |
| `NLST [path]` | Names only. |
| `RETR` | Download. Honours `REST` (`554` if beyond the end). |
| `STOR` | Opens the data channel first. A direct replacement uses a sibling scratch file and rollback copy. A first upload or explicit resume may retain a partial file. With `REST`, the offset must match the file size (`554` otherwise). Short writes continue while making progress. Full media returns `452`, other local I/O failures `451`, and broken data connections `426`. |
| `APPE` | Upload, appending. |
| `REST n` | Offset for the next `RETR` or `STOR`; decimal only (`501` otherwise). |
| `HASH path` | `213 SHA-256 0-<size> <hex> <path>`, computed on the console. |
| `SITE HASH off len path` | SHA-256 of a range (`len` 0 = to the end), for resume checks. |
| `SITE STAGE prefix dest` | Reserve the destination, partial and rollback names. The prefix is the first 24 hexadecimal characters of the payload SHA-256. Returns `250 <absolute partial path>` or `450` on contention. The remaining argument can contain spaces. |
| `SITE COMMIT sha256` | Checks the full digest on the closed partial, publishes it, releases the reservation and returns `250 <sha256>`. A mismatch returns `554` and keeps the stage reserved. |
| `SITE UNSTAGE` | Release a reservation without erasing the resumable partial. Disconnect also releases it. |
| `SITE PUBLISH tmp dest [sha256]` | Legacy space-delimited replacement with optional digest check and `dest.vwaold` rollback. The host rejects spaces and commands over 575 encoded bytes before sending data. |
| `SITE OWN token` | Present the ownership token for maintenance writes. |
| `SIZE`, `MDTM` | File size; modification time as `YYYYMMDDhhmmss`. |
| `DELE`, `MKD`/`XMKD`, `RMD`/`XRMD` | Delete file, create / remove directory. Errors include the Vita error code, for example `550 Cannot create directory (0x80010011)` if it exists. |
| `RNFR`, `RNTO` | Rename (`sceIoRename`). Both paths need the rename scope (see [Access control](#access-control)). |
| `QUIT` | Closes the session. |
| anything else | `502 Command not implemented` (no `ABOR`, `STAT`, `HELP`, `MLSD`, ...). |

Quirks:

- Passive mode only, and only one transfer at a time per session.
- Commands are case-insensitive. Paths are resolved against the current directory with `.` and `..`
  folded. An absolute path over 511 UTF-8 bytes is refused with `501 Path too long` (0.3.0 cut it, which could
  turn a long path into a different, shorter one). An over-long command line is discarded through its
  delimiter (`500 Line too long`).
- File permissions, owner (`vita`) and link count in `LIST` are fixed values.
- At most 4 sessions; a 5th gets `421 Too many sessions`. The control connection times out after 600 s
  idle, a data connection after 60 s.
- Each session uses a 64 KiB transfer buffer. SceShell can be briefly short of memory (seen while an
  app starts); the server then retries for about 2 s, falls back to 16 KiB, and if that also fails answers
  `421 Out of memory, try again` and closes the connection. `Agent.ftp()` retries in that case.
- Uploads fill the whole buffer before each write to the memory card, for fewer, larger writes.

### Publication and recovery

The negotiated staging name `.vwa-<id>.part` depends on the normalized destination and content
prefix. The parent path including both slashes may use up to 477 UTF-8 bytes. Reconnect with the
same destination and prefix to resume. Check the existing prefix with `SITE HASH` before `REST`.
The server reserves overlapping paths across FTP workers until commit, release or disconnect.
Direct commands reserve their paths for the duration of that command only.

A direct replacement uses a separate `.raw` scratch file. Both replacement modes move the previous
file to a stable `.vwa-<id>.old` sibling before the final rename. Allow enough free space for both
versions. The two renames can briefly leave the final path absent. If rollback fails, keep the named
backup and verify both versions before recovery. A surviving backup blocks another replacement.
Plain FTP cannot distinguish intentional EOF from an early clean close. Use verified upload for
files that require an exact byte count and digest.

### Reading transfer counters

Take two `stats()["ftp"]` snapshots and compare deltas over one workload. Wait for workers to close
before sampling `cpu_us.ftp_sessions_done`. The aggregate `bytes_in` and `bytes_out` remain available.

| Counter | What it measures |
|---|---|
| `control_in`, `control_out` | FTP control traffic |
| `payload_in`, `payload_out` | File bytes accepted by storage or sent to the data socket, including partial attempts |
| `listing_out` | Directory listing bytes sent |
| `hashed_bytes` | Bytes read for console-side verification, including prefix checks |
| `resumed_bytes` | Existing prefix lengths reused by successful resumed uploads |
| `published_bytes`, `publishes` | Final file sizes and successful publication count for COMMIT and PUBLISH |
| `stor_us` | Receive, write and close time after upload setup |
| `hash_us` | Time spent hashing on the console |
| `publish_us` | Time in publication renames and rollback, excluding hashing and later cleanup |

The time counters are cumulative microseconds summed across workers. They can exceed elapsed wall
time during parallel transfers. During a replacement, reads in the brief rename gap may receive
a temporary 450 reply. Retry the read after publication completes.

Normal successful publication no longer writes a log line per file. Record the measurement mode
and dropped-log count alongside timing results. Use the host's `repeated_bytes` to distinguish
application retries from first-time payload within a transfer.

## Files on the Vita

| path | what |
|---|---|
| `ur0:tai/vwagent.skprx` | the A/B loader (0.3.0 installs: the kernel module) |
| `ur0:tai/vwagent.suprx` | SceShell plugin (copied from the booted slot by the loader) |
| `ur0:tai/vwagent/{a,b}/`, `rec0.txt`, `rec1.txt`, `boot.txt` | slots, update record, loader boot log (see [Update design](#update-design)) |
| `ur0:tai/config_pre_vwagent.txt` | `config.txt` before a 0.3.0-era `install.py install` |
| `ux0:data/vwagent/auth/keys.txt` | credential store (never reachable over FTP) |
| `ux0:data/vwagent/auth_reset` | create it to reset access control at the next start |
| `ux0:data/vwagent/auth.reset<N>/` | credential stores moved aside by a reset |
| `ux0:data/vwagent/allow_unvalidated` | allow touch injection with a SceTouch other than the validated one |
| `ux0:data/vwagent/log.txt` | agent log; each line is stamped with seconds since boot (`[  183.402] ...`). Rotated to `log.old.txt` at 512 KiB. |
| `ux0:data/vwagent/disabled` | if present, the plugin stays dormant |
| `ux0:data/vwagent/starts` | count of starts that did not reach 60 s |
| `ux0:data/vwagent/keepawake` | 0.2.x only: the saved keep-awake mode. 0.3.0 deletes it at boot. |

## Power policy

The console is shared by several clients at once, so the agent has no global "screen on" switch.

- **Base mode 1** (every boot): the agent cancels the auto-suspend timer every 2 s. The screen dims and
  turns off as usual, but the console stays awake and on the network.
- **Boot hold** (since de40c5e): for the first 90 s of uptime the agent also keeps the screen on, then
  turns it off itself (unless a lease runs). Without this, a console rebooted and left alone went dark a few
  seconds into boot with Wi-Fi off: SceShell began its standby, the auto-suspend tick kept the system
  running, and nothing answered until someone pressed PS. After that early window the console stays on
  the network with the screen off.
- **Wi-Fi watch**: every 2 s the agent reads the Wi-Fi state (`net:` lines in the log; `net_state`,
  `net_drops`, `net_wakes` in `stats`). If Wi-Fi stays down for 4 s it turns the screen on (at most every
  30 s), which brings Wi-Fi back, and turns the screen off again 30 s after Wi-Fi returns. A keep-awake
  tick more than 10 s late is logged as a possible suspend (`tick_gaps`).
- **Screen-on leases** (`screen hold SECONDS`, `Agent.screen_on_lease()`): the screen stays on while any
  lease runs. Use one around anything that launches apps or takes screenshots, because SceShell does not
  launch apps and the framebuffer does not update while the screen is off.
- **Do not save and restore the mode around a test.** 0.2.x clients read the mode, set 2 and later put
  the read value back. With sessions interleaving, the console was left at 2 (screen never off) or at 0
  (the console suspended and dropped off the network until someone woke it by hand). In 0.3.0, reading
  the mode returns 1 and `keepawake 2` is a 600 s lease, so such old clients are harmless.

## Notes and pitfalls

These were learned the hard way while building and using vwagent.

- **SceShell plugins must link SceNet weakly.** The plugin links `SceNet_stub_weak`, not `SceNet_stub`.
  SceNet is not loaded yet when taiHEN loads the `*main` plugins, so strong imports would fail. The
  plugin loads the network module itself (`sceSysmoduleLoadModule(SCE_SYSMODULE_NET)`) and calls
  `sceNetInit` if SceShell has not initialised networking in its process yet (`plugin/util.c`,
  `net_start`).
- **Do not import SceNetCtl either.** Build 787972f linked `SceNetCtl_stub`; taiHEN then did not load the
  plugin at all (no start line in the log, ports refused, the loader rolled back). The weak stub did not
  fit the module layout. `sceNetCtlInetGetState` is looked up at run time with `taiGetModuleExportFunc`.
- **"Cannot allocate N bytes for SCE data at end of segment 0; segment 1 overlaps"** from vita-elf-create:
  the code ends too close to the data segment's page (see `plugin/CMakeLists.txt`); check with
  `readelf -l`.
- **Start keep-awake first.** The Vita goes to sleep quickly while it sits on the lock screen after boot.
  The keep-awake thread is started before anything else that can wait (networking, servers), and the
  default mode is 1 (no auto-suspend). If the console sleeps, Wi-Fi goes down and the agent is unreachable
  until the console is woken by hand.
- **Wake the display before unlocking.** The lock screen switches the display off within seconds, but the
  framebuffer keeps the last picture, so a screenshot still "shows" the lock screen while the screen is
  dark. Send `screen on` (`scePowerRequestDisplayOn`) before checking or swiping. `Agent.unlock()`
  does this and waits 1.5 s. The shell does not start apps and the framebuffer does not update while
  the display is off.
- **The lock screen ignores user-level touch injection.** Rewriting the samples returned by the
  `sceTouchRead*` / `sceTouchPeek*` functions was not enough: the lock screen only reacts to touches it
  was woken by. Injecting in the touch driver through `ksceTouchSetCtrlpCallback`, plus a power tick,
  works, and is the method used now. Writing the current position into every sample of the history at
  once (versions 0.2.1 to 0.2.3) made the whole history jump and the peel was ignored; samples must
  follow the gesture in time.
- **Only swipe when the lock screen is really showing.** A blind swipe on the home screen can open an
  app. `unlock()` checks the peel-corner pixels in `host/lockscreen_sig.json` first.
- **Leave the console alone right after boot.** An early build (0.2.1) that woke the display and sent a
  power tick on every client command crashed the console twice when commands arrived 20 to 30 s after
  boot, while SceShell was still starting. `Agent.reboot()` therefore waits 75 s before polling, and
  waking the display is now only done by the explicit `screen on` command. On 11 December 2026,
  unlocking and starting work at about 75 s uptime still hung the console about 1 time in 4 (agent
  0.4.x); at 150 s it survived 8 of 8 reboots. `reboot()` and `unlock()` now wait for 150 s of
  uptime (`BOOT_SETTLE_S`).
- **SceShell's memory runs out right after the first peel.** A plaintext SceShell crash dump
  (11 December 2026, captured by VitaWorks' vwcoredump) shows ScePhyMemPartShell (50 MiB) with 4 KiB free
  and SceShellMain failing a memory block allocation (0x80024302) 3 s after the first lock-screen peel of a
  boot, while the home screen was being built and the client was opening FTP sessions (64 KiB buffer and a
  16 KiB stack each). `unlock()` therefore sends nothing for `POST_PEEL_QUIET_S` (20 s) after a peel.
- **The agent's reboot looks like a crash to the shell.** `reboot` calls `scePowerRequestColdReset()`
  from inside SceShell. Every boot that follows shows "A problem occurred the last time this system
  was used, and it did not power off correctly." behind the lock screen (8 of 8 on 11 December 2026);
  a power-off from the power menu does not. Press OK, never "Report This Problem". `unlock()`
  dismisses it after a reboot made by the same client.
- **Poll in short steps.** Commands like `launch` and `close` reply when the request was made, not when
  the app is up or gone. Poll `state` in short intervals (the helpers use 0.3 to 3 s) with an overall
  timeout instead of sleeping for a long fixed time, and keep each command's own timeout short.
- **A lost reply is not a failure.** Up to 0.3.0, `Agent.raw` re-sent a command after a connection error,
  so a command could run twice. Since 0.4.0 it never re-sends a mutation (see
  [Requests, outcomes and retries](#requests-outcomes-and-retries)); handle `OutcomeUnknown` where it
  matters.
- **Git Bash path conversion.** In Git Bash (MSYS) on Windows, arguments like `/ux0:/data/x` are rewritten
  into Windows paths before Python sees them. Set `MSYS_NO_PATHCONV=1`:
  `MSYS_NO_PATHCONV=1 python host/vwa.py get /ux0:/data/vwagent/log.txt`.
- **Tell the scripts where the Vita is.** `vwa.py` and `install.py` take the address from `--host`,
  then `VWA_HOST`, then the first line of `host/.vwa_host` (ignored by git, so your address stays
  out of the repository), and fall back to the placeholder `192.168.1.100`.
- **Line endings.** `build.sh` must have LF line endings to run in bash; a Windows checkout with
  automatic CRLF conversion breaks it.
- **Kernel API version.** The plugin only uses the kernel module if `vwaKApiVersion()` returns the same
  `VWA_KERNEL_API` it was built with (logged as `MISMATCH or missing: screenshot/input off` otherwise).
  The A/B slots always hold a matching pair; `install.py update` checks the running kernel module's API and
  build id before it commits.

## Validation status

0.4.0 was built and tested on the host only; the console was not used while it was written.

| area | host-validated | hardware gate (script in `host/hwgates/`) |
|---|---|---|
| line framing, parsers, bounded JSON | C tests (ASAN/UBSAN) | - |
| gesture publication, wrap-safe expiry, replacement during callback | C tests incl. a 200k-iteration threaded stress (TSAN) | `g2_touch_idle.py` (idle > 75 min after one tap) |
| touch recorder restart and read races (0.4.1) | C tests incl. a threaded stress (TSAN) | - |
| screen lease races | C tests (TSAN) | - |
| request ids, dedup, ownership, auth, FTP path policy | C tests of the real dispatch table; Python mock end-to-end | `g3_wifi_soak.py` (Wi-Fi interruptions), `g9_auth.py` |
| A/B record and boot decision | C tests + Python port checked against C vectors; mock console with power loss at every install step | `g5_update_rollback.py` (auto and explicit rollback) |
| identity after update | mock | `g1_identity.py` |
| captures across transitions | mock | `g4_transitions.py` |
| ROI lock-screen check, unlock latency | mock | `g6_roi_unlock.py` |
| overhead, measurement mode | - | `g7_overhead.py` |
| Remote Play coexistence | - | `g8_remote_play.py` (unsupported until it passes) |

## License

vwagent is free software: you can redistribute it and/or modify it under the terms of the GNU General
Public License as published by the Free Software Foundation, version 3 (GPL-3.0). See
[LICENSE](LICENSE) for the full text.

This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even
the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

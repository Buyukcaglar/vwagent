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

Current version: **0.3.0** (kernel API 6), see `common/vwagent.h`.

## Contents

- [Requirements](#requirements)
- [Safety](#safety)
- [Architecture](#architecture)
- [Build](#build)
- [Install, update, uninstall](#install-update-uninstall)
- [Command server reference (port 1339)](#command-server-reference-port-1339)
- [Host tools: vwa.py](#host-tools-vwapy)
- [FTP server (port 1338)](#ftp-server-port-1338)
- [Files on the Vita](#files-on-the-vita)
- [Power policy](#power-policy)
- [Notes and pitfalls](#notes-and-pitfalls)
- [License](#license)

## Requirements

**Console**

- A PS Vita / PS TV with HENkaku Ensō (or HENkaku) and taiHEN, so that kernel plugins (`*KERNEL`) and
  SceShell plugins (`*main`) in `ur0:tai/config.txt` are loaded at boot.
- Firmware: developed and tested on **3.74** only. The touch driver details the kernel module relies on
  (the order of `ksceTouchSetCtrlpCallback` calls, the layout of touch samples) were checked against the
  3.74 `SceTouch` module. Other HENkaku firmware versions may work but have not been tried.
- Wi-Fi on the same LAN as the PC.
- For the first install through `install.py install`: VitaShell with its FTP server running (port 1337).
  Otherwise any way of copying files to `ur0:tai/` works.

**PC**

- To build: Linux or WSL with [VitaSDK](https://vitasdk.org/) (expected at `~/vitasdk` unless `VITASDK`
  is set), `cmake` and `make`. VitaSDK provides the taiHEN stubs that the kernel module links against.
- To drive the console: Python 3.8 or later. `vwa.py` and `install.py` use only the standard library.

## Safety

**vwagent is an unauthenticated remote-control agent.** Anyone who can reach the console on ports 1338
and 1339 can read, write and delete any file on any mounted device (including `ur0:` and `os0:` if it is
mounted writable), launch and close apps, inject input and reboot the console. The FTP server accepts any
user name and password. Use it only on a trusted LAN, never on a public or shared network, and remove it
when you no longer need it.

A SceShell plugin that crashes at start-up can make the console unusable, so the plugin is defensive:

- `module_start` only creates a thread. That thread waits 3 seconds before doing anything.
- The plugin stays **dormant** (no servers, nothing else started) if any of these is true when it starts:
  - **L and R** are both held while the LiveArea comes up;
  - the file `ux0:data/vwagent/disabled` exists (the `disable` command creates it, `enable` removes it,
    or create or delete it by hand);
  - 3 starts in a row did not stay up for 60 seconds. The counter is in `ux0:data/vwagent/starts`; it is
    reset to 0 after 60 healthy seconds. Delete it or write `0` into it to try again.
- The kernel module's `module_start` only initialises two mutexes. It installs no hooks until the plugin
  first asks for button or touch injection.

If the console does not boot properly with vwagent installed, use the usual taiHEN recovery: holding
**L** while the console boots makes HENkaku Ensō skip loading taiHEN plugins. Then remove the two
vwagent lines from `ur0:tai/config.txt` (see [Uninstall](#uninstall)).

## Architecture

vwagent has two binaries built from one source tree:

| part | loaded from `ur0:tai/config.txt` | runs in | does |
|---|---|---|---|
| `vwagent.skprx` (`kernel/`) | `*KERNEL` section | kernel | Reads the framebuffer currently on screen (whichever process owns it); injects buttons by hooking SceCtrl; injects touch through the touch driver; touch diagnostics and recorder. Exports these as syscalls (library `vwagent_user`). |
| `vwagent.suprx` (`plugin/`) | `*main` section (SceShell) | the SceShell process (user mode) | FTP server, command server, app control through SceAppMgr, keep-awake, display on/off, reboot, log. Calls the kernel module's syscalls for screenshots and input. |

`common/vwagent.h` is the interface between the two: the syscall prototypes, `VWA_VERSION_STR` and
`VWA_KERNEL_API`.

### Plugin (SceShell) threads

| thread | started | does |
|---|---|---|
| `vwa_main` | `module_start` | Waits 3 s, opens the log, runs the dormancy checks, increments the start counter, checks the kernel API version, starts the other threads, initialises networking, then after 60 s resets the start counter and exits. |
| `vwa_awake` | first, before networking | Keep-awake loop: every 4 s calls `sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND)` (mode 1 and 2) and `sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_OLED_OFF)` (mode 2). |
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
| `vwaKApiVersion()` | start-up, `state` | Returns `VWA_KERNEL_API` (6). The plugin only uses the kernel module if this matches its own value. |
| `vwaKFbInfo(info)` | `state`, `screenshot` | Describes the on-screen framebuffer of the primary display head: owner pid, width, height, pitch, pixel format, vblank count. |
| `vwaKFbRead(y0_rows, width, dst, size)` | `screenshot` | Copies rows of the on-screen framebuffer (tightly packed, `width*4` bytes per row) to the caller, in strips of up to 64 KiB. Copies from the owner process with `ksceKernelCopyFromUserProc`, falling back to mapping the strip with `ksceKernelProcUserMap`. |
| `vwaKSetButtons(mask, ms)` | `press`, `hold`, `release` | Holds the buttons for up to 60 s. Installs the SceCtrl hooks on first use. Returns the mask of hooks installed. |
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
3. builds the kernel module first (`kernel/`), which also produces the stub library
   `libvwagent_stub.a`;
4. builds the plugin (`plugin/`) with `-DKERNEL_STUBS=<dir of libvwagent_stub.a>`;
5. copies `vwagent.skprx` and `vwagent.suprx` to `out/` in the source tree.

Only lines with `error`, `warning` or `undefined` from `make` are printed. Both parts build with
`-Wall -Werror`. The script stops (`set -e` and `test -f`) if either binary was not produced.

To build by hand:

```sh
export VITASDK=~/vitasdk PATH=$VITASDK/bin:$PATH
mkdir -p build/kernel build/plugin
(cd build/kernel && cmake ../../kernel && make)
(cd build/plugin && cmake ../../plugin -DKERNEL_STUBS="$(dirname "$(find ../kernel -name libvwagent_stub.a | head -1)")" && make)
```

The plugin is built without newlib: `plugin/util.c` maps the few libc functions it needs onto
`sceClib*`.

## Install, update, uninstall

The two files go to `ur0:tai/`, and `ur0:tai/config.txt` gets one line in each of two sections:

```
*KERNEL
ur0:tai/vwagent.skprx

*main
ur0:tai/vwagent.suprx
```

Note that taiHEN uses `ux0:tai/config.txt` instead if that file exists. `install.py` only edits
`ur0:tai/config.txt`; if you use `ux0:tai/config.txt`, edit that file by hand.

Kernel plugins are only loaded at boot, so **reboot** after installing or updating.

### First install by hand

1. Copy `out/vwagent.skprx` and `out/vwagent.suprx` to `ur0:tai/` (with VitaShell over FTP or USB).
2. Add `ur0:tai/vwagent.skprx` under `*KERNEL` and `ur0:tai/vwagent.suprx` under `*main` in
   `ur0:tai/config.txt`. Keep a copy of the original file.
3. Reboot the console. After about 10 to 20 seconds the agent answers:
   `python host/vwa.py --host <vita-ip> ping`.

### First install with install.py

With VitaShell's FTP server running on the Vita (port 1337):

```sh
python host/install.py install --host <vita-ip>
```

This:

- uploads `out/vwagent.skprx` and `out/vwagent.suprx` to `ur0:tai/` and reads each one back to verify it;
- saves the current `config.txt` next to the script as `host/config_backup_<YYYYMMDD_HHMMSS>.txt`;
- saves it on the Vita as `ur0:tai/config_pre_vwagent.txt`, only if that file does not exist yet;
- removes any existing vwagent lines, then inserts `ur0:tai/vwagent.skprx` under `*KERNEL` and
  `ur0:tai/vwagent.suprx` under `*main`, after the plugin lines that directly follow the header (before
  the next blank line, comment or section). Section names are matched case-insensitively; a missing
  section is appended at the end as `*KERNEL` or `*main`. Line endings (CRLF or LF) are kept;
- prints the section headers and vwagent lines of the result.

### Update

Once the agent runs, update it through its own FTP server (port 1338), then reboot:

```sh
./build.sh
python host/install.py update --host <vita-ip>
python host/vwa.py --host <vita-ip> reboot
```

`update` only replaces the two files (verified by reading them back); it does not touch `config.txt`.
Replacing the files while they are loaded works because they are only read at boot.

### Uninstall

```sh
python host/install.py uninstall --host <vita-ip>             # through VitaShell's FTP (1337)
python host/install.py uninstall --host <vita-ip> --port 1338 # or through the agent's FTP
```

`uninstall` backs up `config.txt` next to the script and removes the two vwagent lines. It leaves the
files in `ur0:tai/` and `ux0:data/vwagent/` in place. Reboot to unload the agent, then delete
`ur0:tai/vwagent.skprx`, `ur0:tai/vwagent.suprx` and `ux0:data/vwagent/` if you want them gone.

By hand: remove the two lines from `ur0:tai/config.txt` (or restore `ur0:tai/config_pre_vwagent.txt`)
and reboot. To switch the agent off without uninstalling it, send `disable` (or create
`ux0:data/vwagent/disabled`) and reboot.

### install.py options

| option | default |
|---|---|
| `--host H` | `VWA_HOST` environment variable, else the first line of `host/.vwa_host`, else the placeholder `192.168.1.100` |
| `--port P` | 1338 for `update`, 1337 for `install` and `uninstall` |

## Command server reference (port 1339)

Connect with TCP to port 1339 and send one command per line (`\n` or `\r\n`). Each command gets exactly
one reply line:

- success: `OK <text or JSON>`
- failure: `ERR <message>`
- binary data: `OK <nbytes> <JSON>` followed by exactly `nbytes` bytes of payload.

Command names are case-sensitive (lower case). Arguments are separated by spaces. Lines longer than
1023 bytes are dropped; a command line is cut at 511 bytes. A session can stay idle for up to one hour
(socket timeout 900 s; `vwa.py` reconnects on its own). At most 6 sessions run at once; a 7th connection gets `ERR too many sessions`.
Commands in one session run one after the other; `press`, `touch` and `swipe` reply only when the input
is finished.

You can try it with any line-based TCP client, for example `nc <vita-ip> 1339`.

### Commands

| command | arguments | reply | notes |
|---|---|---|---|
| `ping` | | `OK pong <version> kernel=<0\|1>` | `kernel=1` if the kernel module answered with the expected API version. |
| `help` | | `OK <list of command names>` | |
| `state` | | `OK <JSON>` | See [state](#state). |
| `screenshot` | | `OK <nbytes> <JSON>` + pixels | See [screenshot](#screenshot). |
| `launch` | `TITLEID [keep]` | `OK launched <TITLEID>` | Title ID must be 9 characters (made upper case). Without `keep`, all other running apps are closed first (`sceAppMgrDestroyOtherApp`, then 0.8 s wait). Launches with `sceAppMgrLaunchAppByUri` on `psgm:play?titleid=<TITLEID>`, first with flags `0xFFFFF`, then `0x20000`. Error: `ERR launch 0x<code>`. Replies once the launch was requested, not when the app is up. |
| `close` | `[TITLEID]` | `OK closed` | With a title ID: `sceAppMgrDestroyAppByName`. Without: closes all apps (`sceAppMgrDestroyOtherApp`). Error: `ERR close 0x<code>`. Replies before the app is gone. |
| `uri` | `<uri>` | `OK 0x<ret>` | `sceAppMgrLaunchAppByUri(<uri>)`, flags `0xFFFFF`, then `0x20000`. Error: `ERR 0x<code>`. |
| `press` | `BUTTONS [ms]` | `OK 0x<mask> <ms>ms hooks=0x<hooks>` | Holds the buttons for `ms` (default 120, clamped to 20..60000) and replies 50 ms after release. |
| `hold` | `BUTTONS [ms]` | same as `press` | Same as `press` but replies at once. A later `press`/`hold` replaces the current one. |
| `release` | | `OK released` | Ends a `hold` early. |
| `touch` | `X Y [ms] [back]` | `OK front (X,Y)->(X,Y) 0+0+<ms>ms hooks=0x<hooks>` | Tap at screen pixel X (0..959), Y (0..543); finger down for `ms` (default 100, max 60000). `back` uses the rear panel. Replies after the finger lifts. |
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

Unknown commands get `ERR unknown command '<name>'`. Commands that need the kernel module (`press`,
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
  "version": "0.2.9",
  "kernel": 6,
  "uptime_ms": 183402,
  "battery": 87,
  "charging": 1,
  "battery_temp": 2950,
  "keepawake": 1,
  "screen_hold_s": 0,
  "foreground": "main",
  "fb": {"pid": 65581, "w": 960, "h": 544, "pitch": 960, "format": 0, "vblank": 10802},
  "apps": [{"titleid": "VITASHELL", "pid": 65803, "appid": 1}],
  "ux0": {"free": 21474836480, "total": 31914983424},
  "ftp_sessions": 0
}
```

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
| `ftp_sessions` | open FTP sessions |

The values in the example are illustrative.

### screenshot

Reply header: `OK <nbytes> {"w":960,"h":544,"format":0,"foreground":"main","vblank":12345}`, then
`nbytes` = `w * h * 4` bytes: rows top to bottom, `w * 4` bytes each with no padding. With pixel format 0
(`SCE_DISPLAY_PIXELFORMAT_A8B8G8R8`) the bytes of each pixel are R, G, B, A; the alpha byte is often 0.

The screenshot is whatever framebuffer the display is currently showing, from any process. The first
64 KiB strip is read before the header is sent, so a failure gives an `ERR` line instead of a header:
`ERR no framebuffer (kernel module ok|missing)`, `ERR bad framebuffer size`, `ERR out of memory`, or
`ERR framebuffer read 0x<ret> (probe .. map .. row .. out ..)`. If a later strip fails, its bytes are
sent as zeros so the length stays correct.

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

`Agent.touchrec("get")` decodes the entries into dictionaries.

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
| `state` | prints the `state` JSON, indented |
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
| `reboot [--no-wait]` | reboots; without `--no-wait` waits until the agent answers again and prints how long it took |
| `wait-up [seconds]` | waits until the agent answers `ping` (default 180 s) |
| `disable` / `enable` | as the server commands |
| `log-tail [n]` | prints the last `n` lines (default 30) of `ux0:data/vwagent/log.txt` |
| `ls PATH` | lists a directory (`d` marks directories); default `/` lists the devices |
| `get REMOTE [LOCAL]` | downloads a file (default local name: the remote base name) |
| `put LOCAL REMOTE` | uploads a file |
| `rm PATH` | deletes a file |
| `mkdir PATH` | creates a directory (no error if it exists) |
| `raw "COMMAND LINE"` | sends any command-server line and prints the reply after `OK` |

Errors print `error: <message>` and exit with status 1. Remote paths use the FTP path style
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

The `Agent` keeps one command connection open and opens a new FTP connection for each file operation.

| method | returns | does |
|---|---|---|
| `Agent(host=VWA_HOST, timeout=15)` | | Client for one console. `timeout` is the default socket timeout in seconds. |
| `connect()` / `close_conn()` | | Open / close the command connection (normally automatic). |
| `raw(line, timeout=None)` | reply text after `OK ` | Sends one command line. Raises `AgentError(reply)` on `ERR`. On a connection error it reconnects and sends the line once more. |
| `ping()` | str | `pong <version> kernel=<n>` |
| `state()` | dict | The `state` JSON. |
| `running()` | list of str | Title IDs of running apps. |
| `launch(titleid, keep_others=False)` | str | `launch`. |
| `close(titleid="", wait=10)` | str | Closes one or all apps and waits up to `wait` s until they left the running list and the screen. Returns `"nothing to close"` if nothing matched. |
| `press(buttons, ms=120)` | str | `press`. |
| `hold(buttons, ms)` | str | `hold`. |
| `release()` | str | `release`. |
| `touch(x, y, ms=100, back=False)` | str | `touch`. |
| `swipe(x0, y0, x1, y1, ms=300, hold=50, back=False, pre=150)` | str | Sends `swipe x0 y0 x1 y1 ms hold pre [back]`: rest `pre` ms on the start point, move over `ms`, hold `hold` ms at the end. Returns after the finger lifts. |
| `screenshot()` | `(info dict, bytes)` | Raw screenshot: header JSON and `w*h*4` pixel bytes. |
| `screenshot_png(path)` | info dict | Saves a PNG (alpha forced to 255). Warns if the pixel format is not 0. |
| `lock_screen_showing()` | bool | True if `foreground` is `main`, the screen is 960 wide, and the pixels listed in `host/lockscreen_sig.json` (the lock screen's peel corner, independent of the wallpaper) match within an average difference of 20. |
| `unlock()` | bool | Sends `screen on`, waits 1.5 s; if the lock screen is showing, swipes from (915,130) to (700,475) over 300 ms (the path of a recorded real peel) and polls for up to 5 s. True if unlocked, False if it was not locked; raises `AgentError` if it is still locked. |
| `keepawake(mode=None)` | int | Reads or sets the base power mode (`1`, or `"0 force"`). Do not save and restore it around a test. |
| `screen_hold(seconds)` | int | `screen hold`: turns the screen on and keeps it on for at least `seconds`. Returns the seconds left. |
| `screen_on_lease(seconds=90, renew=30)` | context manager | Keeps the screen on while the block runs: takes a lease, and a background thread renews it every `renew` s on a short-lived connection of its own. The screen turns off again within `seconds` after the block ends or the process dies. Also renews across a `reboot()`. |
| `log(text)` | str | `log`. |
| `touchrec(action)` | int or list | `"start"` / `"stop"` return the entry count; `"get"` returns decoded entries (`now`, `n`, `injecting`, `ts`, `first`, `newest`, each sample with `ts`, `status`, `num`, `reports` and `raw` hex). |
| `reboot(wait=True, timeout=180)` | seconds or None | Sends `reboot`. With `wait`, sleeps 75 s (`BOOT_QUIET_S`) without contacting the console, then `wait_up(timeout)`. |
| `wait_up(timeout=180)` | seconds | Polls `ping` every 3 s until it answers. Raises `TimeoutError`. |
| `wait_foreground(titleid, timeout=30, present=True)` | seconds | Polls `state` every 0.5 s until `foreground` is (or with `present=False`, is not) `titleid`. |
| `wait_app_exit(titleid, timeout=600, poll=1.0)` | seconds | Waits until `titleid` is no longer running. |
| `ftp(attempts=6)` | `ftplib.FTP` | Logged-in FTP session on port 1338, retried with growing delays. |
| `get(remote, local=None)` | bytes | Downloads a file; also writes it to `local` if given. |
| `put(local_or_bytes, remote)` | int | Uploads a file or a `bytes` object; returns the size. |
| `exists(remote)` | bool | `SIZE` succeeds. |
| `rm(remote)` | | Deletes a file. |
| `mkdir(remote)` | | Creates a directory; ignores "already exists" (`0x80010011`). |
| `ls(remote)` | list of dict | `{name, dir, size}` per entry. |
| `wait_file(remote, timeout=600, poll=2.0)` | seconds | Waits until a file exists. |

Module level: `AgentError`, `write_png(path, w, h, rgba)`, `DEFAULT_HOST`, `CMD_PORT` (1339),
`FTP_PORT` (1338), `BOOT_QUIET_S` (75).

## FTP server (port 1338)

A small FTP server for scripted transfers. Paths follow VitaShell's FTP server: `/` is a virtual root
that lists the devices, and `/ux0:/data/x` means `ux0:/data/x` on the Vita.

| command | behaviour |
|---|---|
| `USER`, `PASS` | Any user name and password are accepted (`331`, `230`). |
| `SYST` | `215 UNIX Type: L8` |
| `FEAT` | Lists `SIZE`, `MDTM`, `REST STREAM`, `UTF8`. |
| `OPTS`, `TYPE`, `MODE`, `STRU`, `NOOP`, `ALLO` | `200 OK`, ignored. Transfers are always binary. |
| `PWD`, `XPWD` | Current directory. |
| `CWD`, `XCWD`, `CDUP` | Changes directory if it can be opened. |
| `PASV` | Passive mode. Reports the IP address of the control connection and a port chosen by the system. The data socket waits 20 s for the client. |
| `EPSV` | `500 Use PASV` |
| `PORT`, `EPRT` | `502`: active mode is not supported. |
| `LIST [-options] [path]` | `perms 1 vita vita size Mon dd hh:mm name` lines (no year). Options starting with `-` are skipped. At `/`, lists the devices that can be opened (`ux0:`, `ur0:`, `uma0:`, `imc0:`, `xmc0:`, `grw0:`, `gro0:`, `os0:`, `pd0:`, `sa0:`, `tm0:`, `ud0:`, `vd0:`, `vs0:`, `uw0:`, `host0:`, `sd0:`). |
| `NLST [path]` | Names only. |
| `RETR` | Download. Honours `REST`. |
| `STOR` | Upload; truncates, unless `REST` was given (then writes from that offset without truncating). |
| `APPE` | Upload, appending. |
| `REST n` | Offset for the next `RETR` or `STOR`. |
| `SIZE`, `MDTM` | File size; modification time as `YYYYMMDDhhmmss`. |
| `DELE`, `MKD`/`XMKD`, `RMD`/`XRMD` | Delete file, create / remove directory. Errors include the Vita error code, for example `550 Cannot create directory (0x80010011)` if it exists. |
| `RNFR`, `RNTO` | Rename (`sceIoRename`). |
| `QUIT` | Closes the session. |
| anything else | `502 Command not implemented` (no `ABOR`, `STAT`, `HELP`, `SITE`, `MLSD`, ...). |

Quirks:

- Passive mode only, and only one transfer at a time per session.
- Commands are case-insensitive. Paths are resolved against the current directory with `.` and `..`
  folded; a path can be at most 511 characters.
- File permissions, owner (`vita`) and link count in `LIST` are fixed values.
- At most 4 sessions; a 5th gets `421 Too many sessions`. The control connection times out after 600 s
  idle, a data connection after 60 s.
- Each session uses a 64 KiB transfer buffer. SceShell can be briefly short of memory (seen while an
  app starts); the server then retries for about 2 s, falls back to 16 KiB, and if that also fails answers
  `421 Out of memory, try again` and closes the connection. `Agent.ftp()` retries in that case.
- Uploads fill the whole buffer before each write to the memory card, for fewer, larger writes.

## Files on the Vita

| path | what |
|---|---|
| `ur0:tai/vwagent.skprx` | kernel module |
| `ur0:tai/vwagent.suprx` | SceShell plugin |
| `ur0:tai/config_pre_vwagent.txt` | `config.txt` before the first `install.py install` |
| `ux0:data/vwagent/log.txt` | agent log; each line is stamped with seconds since boot (`[  183.402] ...`). Rotated to `log.old.txt` at 512 KiB. |
| `ux0:data/vwagent/disabled` | if present, the plugin stays dormant |
| `ux0:data/vwagent/starts` | count of starts that did not reach 60 s |
| `ux0:data/vwagent/keepawake` | 0.2.x only: the saved keep-awake mode. 0.3.0 deletes it at boot. |

## Power policy

The console is shared by several clients at once, so the agent has no global "screen on" switch.

- **Base mode 1** (every boot): the agent cancels the auto-suspend timer every 2 s. The screen dims and
  turns off as usual, but the console stays awake and on the network.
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
  waking the display is now only done by the explicit `screen on` command.
- **Poll in short steps.** Commands like `launch` and `close` reply when the request was made, not when
  the app is up or gone. Poll `state` in short intervals (the helpers use 0.3 to 3 s) with an overall
  timeout instead of sleeping for a long fixed time, and keep each command's own timeout short.
- **`raw()` resends once on a connection error.** If the connection drops mid-command, `Agent.raw`
  reconnects and sends the same line again, so a command can in rare cases run twice.
- **Git Bash path conversion.** In Git Bash (MSYS) on Windows, arguments like `/ux0:/data/x` are rewritten
  into Windows paths before Python sees them. Set `MSYS_NO_PATHCONV=1`:
  `MSYS_NO_PATHCONV=1 python host/vwa.py get /ux0:/data/vwagent/log.txt`.
- **Tell the scripts where the Vita is.** `vwa.py` and `install.py` take the address from `--host`,
  then `VWA_HOST`, then the first line of `host/.vwa_host` (ignored by git, so your address stays
  out of the repository), and fall back to the placeholder `192.168.1.100`.
- **Line endings.** `build.sh` must have LF line endings to run in bash; a Windows checkout with
  automatic CRLF conversion breaks it.
- **Kernel API version.** The plugin only uses the kernel module if `vwaKApiVersion()` returns the same
  `VWA_KERNEL_API` it was built with (logged as `MISMATCH: screenshot/input off` otherwise). Always
  install the `.skprx` and `.suprx` from the same build, and reboot after an update so the new kernel
  module is loaded.

## License

vwagent is free software: you can redistribute it and/or modify it under the terms of the GNU General
Public License as published by the Free Software Foundation, version 3 (GPL-3.0). See
[LICENSE](LICENSE) for the full text.

This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even
the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

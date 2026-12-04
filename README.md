# mldb-linux

An unofficial Linux build of `mldb`, the Magic Leap Device Bridge for the Magic Leap One.

Magic Leap only shipped `mldb` for Windows and macOS. Their `mldb` is a fork of
Android's `adb` 1.0.39 (Android 8.0/8.1). This repository starts from AOSP
`system/core` at `android-8.1.0_r81` and adds the changes needed to talk to a
Magic Leap One. Those changes were worked out by examining the Windows client
(`mldb` 0.98.30) and reimplementing its behavior.

> **Status:** experimental. Verified over USB on a Magic Leap One Creator
> Edition (Lumin OS build A4C.210706.01, daemon compat 2061): `devices`,
> `battery`, `getprop`, `ps`, `packages`, `get-name`, `df`, `date`,
> `access-status`, `ifconfig`, `log`, `launch`, `terminate`, `push`/`pull`/`ls -D`
> and the Guardian commands work. `install` uploads and runs the installer
> (packages still need a valid signature), and `capture` needs the headset
> awake. Reports welcome.

## What's different from stock adb

| | stock adb | mldb |
|---|---|---|
| USB interface | class ff / subclass **0x42** / protocol 1 | class ff / subclass **0x44** / protocol 1 (vendor `0x2C55`) |
| Server port | 5037 | **5038** |
| Key file | `~/.android/adbkey` | **`~/.magicleap/mldbkey`** |
| Env vars | `ADB_SERVER_PORT`, `ADB_TRACE`, ... | `MLDB_SERVER_PORT`, `MLDB_SERVER_HOST`, `MLDB_TRACE` |
| Host features | — | adds `readlink`, `daemon_compat_verstion_2061` (spelling as in the original) |

The headset also exposes a second USB interface (subclass `0x45`, "Guardian",
served by `guardiand`). It speaks the same adb protocol but only accepts the
Guardian services. mldb lists it as `SERIAL-guardian` and doesn't pick it for
ordinary commands; the `guardian-*` and `provision` commands use it. If a headset shows up only
as `SERIAL-guardian`, MLDB access is turned off on the device.

Device-side Magic Leap commands are sent as the service string `"<name>v2:"`
followed by the escaped arguments, and the device answers with shell-protocol
framing. The client reads the device's compatibility level from its
`daemon_compat_verstion_N` feature and uses the same minimum levels as the
Windows client.

### File transfer

Magic Leap scopes each file-transfer (`sync:`) session to an area: `sync:<package>`
for an app's files (debuggable apps only) or `sync:<uuid>` for a fixed area.
The client confirms the area with a `QUER` request, after which the standard
adb `STAT`/`LIST`/`SEND`/`RECV` messages are used. `-D` is the documents area
(`35f405ce-…`, holding `C1/photos`, `C1/videos`, …). `install` uploads to the
package area (`af8816ed-…`, which refuses `STAT`) and then runs
`installv2:-c [-u ]/data/downloads/<name>`. `capture video -w` records until
stdin input arrives: the client sends the pressed key as shell-protocol stdin,
then close-stdin. `capture` adds `-s` so the device
streams the file back: after a line of 33 `#` characters come status lines,
then `\x01<size>\x01` and exactly `<size>` bytes of JPEG/MP4.

## Build

Requires g++ (C++17), make and the OpenSSL 3 development headers:

```sh
sudo apt install build-essential libssl-dev
make            # -> out/mldb
```

## Install

```sh
ln -sf "$PWD/out/mldb" ~/.local/bin/mldb
sudo cp 51-magicleap.rules /etc/udev/rules.d/
sudo udevadm control --reload-rules && sudo udevadm trigger
```

Your user must be logged in at the machine or belong to the `plugdev` group.
If this computer was already authorized on the headset from Windows, you can
reuse that authorization: copy `%USERPROFILE%\.magicleap\mldbkey` and
`mldbkey.pub` to `~/.magicleap/`.

On the headset, enable Creator Mode and *MLDB access*, then run:

```sh
mldb devices
mldb get-daemon-compat
mldb ps
```

## Commands

All the standard adb host commands work: `devices`, `connect`, `shell`,
`forward`, `reverse`, `reboot`, `tcpip` and so on.

Magic Leap commands that are ported:

```
ps [-j]  packages [-j]  uninstall PKG  getprop [NAME]  shutdown
get-name  get-standby  battery  df  date  top  ifconfig  ping  ping-response
access-status  lock  unlock  changepin
controller  mlma  perf  notify  fsnotify  eula  audiocapture  audioplayer
rtsp-token  reset-headpose  tls-cert-list  tls-cert-add FILE  tls-cert-remove
provision show current|pending  provision install FILE  provision set-key KEY
crashdump list [-j]  crashdump get [all|EXE|PID] [OUTFILE]
wifi on|off|status|list|scan|configure|configure-ent|forget|renew|join ...   # see: mldb wifi --help
getcompat  compatver  get-daemon-compat  get-client-compat
guardian-version ID  guardian-running ID  guardian-compatver
install [-u] FILE.mpk
launch [-f] [-i VALUE] [-w] [-x] [-v NAME=VALUE]... [--auto-net-privs] PKG [COMP]
terminate [-f] PKG [COMP]
log [-c] [-d] [-v FORMAT] [-t N] [-T N] [TAG[:PRIORITY]...]
capture image|video [options] DEST
push <-p PKG | -D> LOCAL... REMOTE
pull <-p PKG | -D> [-a] REMOTE [LOCAL]
ls <-p PKG | -D> PATH
raw-service SERVICE [--shell-protocol]   # send any service string as-is
```

**Not ported yet:** `launch -d/-p` (gdbserver), `attach`,
`bugreport`, `guardian-install/uninstall/start/stop`, `rm`/`cp`/`mv`/`mkdir`. These commands use argument or data formats that haven't been worked
out yet. Until they are, the client prints a message instead of guessing.

## Source layout

- `adb/`, `base/`, `libcutils/`, `liblog/`, `libcrypto_utils/`, `include/`: AOSP sources (Apache 2.0)
- `adb/mldb_commands.{h,cpp}`: the Magic Leap command layer
- `stubs/`: small shims that let the code build outside the Android tree
  (libusb is not used; the native Linux usbfs backend is)
- `Makefile`: standalone build

The first commit is the unmodified AOSP code, so `git diff <first-commit>`
shows every change.

## License

Apache License 2.0, as with the AOSP sources; see `NOTICE`. Not affiliated
with or endorsed by Magic Leap, Inc. "Magic Leap" is a trademark of its owner.
No Magic Leap binaries or SDK files are included.

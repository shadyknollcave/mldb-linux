# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What this is

An unofficial Linux port of `mldb`, the Magic Leap Device Bridge for the Magic Leap One (ML1). Magic Leap's `mldb` 0.98.30 is a fork of AOSP `adb` 1.0.39, and it was only shipped for Windows and macOS. This repo starts from AOSP `system/core` at `android-8.1.0_r81` and reimplements the Magic Leap behavior. That behavior was worked out by disassembling the Windows `mldb.exe` (no source is available). The first commit is pristine AOSP, so `git diff <first-commit>` shows every change.

## Build and run

```sh
make            # -> out/mldb  (g++ C++17, OpenSSL 3: libssl-dev)
make clean      # needed after editing a header: the Makefile has no header dependency tracking
./out/mldb help
```

There is no test suite. Changes are verified on a real headset or against a fake device (see below). The device-side code in the tree (`adb/daemon/`, `file_sync_service.cpp`, etc.) is not built; only the sources listed in the `Makefile` are.

## Architecture

- **Stock adb host, retargeted.** `adb.h` sets `ADB_SUBCLASS 0x44` (stock adb uses 0x42) and `DEFAULT_ADB_PORT 5038`. `adb_utils.cpp` and `adb_auth_host.cpp` use `~/.magicleap/mldbkey`. The env vars are `MLDB_SERVER_PORT`, `MLDB_SERVER_HOST` and `MLDB_TRACE`. USB uses only the native usbfs backend: `stubs/usb_libusb_stub.cpp` stubs out libusb.
- **Compat negotiation** (`transport.h/.cpp`). The host advertises `readlink` and `daemon_compat_verstion_2061`; the misspelling is Magic Leap's and must be kept. The device reports its own `daemon_compat_verstion_N`; if it doesn't, assume 1000. Each Magic Leap command checks a minimum compat level copied from the Windows client.
- **Magic Leap commands live in `adb/mldb_commands.cpp`.** `commandline.cpp` calls `mldb_dispatch()` before stock dispatch. Most commands open the service `"<name>v2:"` followed by the `escape_arg`-joined arguments, and read the reply with shell-protocol framing via `read_and_dump`. Some exceptions:
  - `log`, `terminate` and old-compat `launch` join their args raw, without escaping.
  - `tls-cert-add`, `provision install` and `wifi configure-ent` send files as shell-protocol stdin, then `kIdCloseStdin` (`run_service_with_stdin`). For `wifi configure-ent`, each `--cert`/`--ca_cert`/`--privkey` file is replaced by `-` in the arguments and sent as its own `size=0x%08x` packet followed by a packet with the file contents.
  - `capture` appends `-s`. With `-w`, a thread sends one key press as stdin, then close-stdin, to stop recording. Its reply is: discard everything up to a line of 33 `#`, then status text lines, then `\x01<size>\x01`, then exactly `<size>` bytes of JPEG or MP4.
  - `crashdump` uses `bugreportzv2:-l` / `-g ID`.
  - Unported commands are listed in `kUnported` and print a message instead of guessing.
- **Two USB interfaces per headset** (`client/usb_linux.cpp`, `usb.h`):
  - 0x44 "MLDB" (adbd) is present only when Creator Mode and MLDB access are enabled.
  - 0x45 "Guardian" (guardiand) is always present and speaks the same protocol. It is registered as transport serial `<serial>-guardian` and excluded from default device selection (`acquire_one_transport`).
  - The `guardian-*` and all `provision *` commands must go to the Guardian transport (`select_guardian_transport()`). Elsewhere they fail with "closed".
- **File transfer** (`file_sync_client.cpp`). Each sync session is scoped by `mldb_set_sync_area()` to `sync:<package>` (works only for debuggable apps) or to `sync:<area-uuid>`. After connecting, the client confirms the area with a `QUER` request, then uses the stock `STAT`/`LIST`/`SEND`/`RECV` messages. Areas:
  - `-D` documents: `35f405ce-8e56-473a-ad51-be0ba75cfc68`.
  - Install upload: `af8816ed-7b4d-4aeb-b87c-79d85f91214e`. It refuses `STAT`, so `install` uses `mldb_sync_upload()` and then runs `installv2:-c [-u ]/data/downloads/<name>`.
  - The device's `DELE` request (not wired up yet) expects `path,flags`.

## Working on it

- **Reverse engineering:** use radare2 on the Windows `mldb.exe` from the Magic Leap SDK (`mlsdk/v0.26.0/tools/mldb/mldb.exe`). The service runner `fcn.0040f880(service, shell_proto, ..., guardian)` takes the Guardian flag as its last argument. To test a service string on a live device before writing code, use `mldb raw-service '<service>' [--shell-protocol]`.
- **Testing without hardware:** write a small Python adbd that speaks the adb wire protocol over TCP (CNXN/OPEN/OKAY/WRTE/CLSE and shell-protocol packets). Run a separate server with `MLDB_SERVER_PORT=5039`. A device listening on an odd port in 5555–5585 is auto-detected as `emulator-<port-1>`.
- **Test on hardware only with reversible actions.** The headset is a user's personal device: undo anything you change (for example, remove a test certificate or delete a pushed file). `provision install`/`set-key` take effect on reboot and should not be test-run. `install` currently fails on-device with "Developer certificate invalid", because package signing certificates have expired.
- The udev rule `51-magicleap.rules` (USB vendor `2c55`) grants non-root USB access.

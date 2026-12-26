<p align="center">
  <img src="docs/banner.svg" width="100%" alt="AnyController: Switch Pro and Xbox controllers on PS5, recognized as a real DualSense">
</p>

<p align="center">
  <a href="https://github.com/BallerIsLeet/AnyController/releases/latest"><img src="https://img.shields.io/github/v/release/BallerIsLeet/AnyController" alt="Latest release"></a>
  <a href="https://github.com/BallerIsLeet/AnyController/actions/workflows/build.yml"><img src="https://github.com/BallerIsLeet/AnyController/actions/workflows/build.yml/badge.svg" alt="Build"></a>
  <a href="LICENSE"><img src="https://img.shields.io/github/license/BallerIsLeet/AnyController" alt="License: GPL-3.0"></a>
</p>

> **This is a fork of [BallerIsLeet/AnyController](https://github.com/BallerIsLeet/AnyController).** It adds [Bluetooth](#bluetooth) and fixes the Switch Pro Controller's +, stick click, Home and Capture buttons, which were each mapped one button off. The upstream releases don't include these changes: [build this fork](#building) to get them.

Use non-PlayStation controllers on a jailbroken PS5. AnyController is an ELF payload that reads a USB controller and registers it with the PS5 as a **virtual DualSense**, so the whole system sees a normal DualSense. That includes the home screen, the user picker, the PS button menu and every game, with no game patching.

## Supported controllers

| Controller | Connection | Status |
|---|---|---|
| Nintendo Switch Pro Controller (`057e:2009`) | USB cable | Working |
| Nintendo Switch Pro Controller | Bluetooth | Working, [see below](#bluetooth) |
| Xbox 360 / XInput controllers (`045e:028e`) | USB cable or 2.4GHz dongle | Working |
| GameSir T4 Pro | 2.4GHz dongle (X-input mode) | Working |

Many third-party pads and dongles have an X-input mode that reports as an Xbox 360 controller, so they should work too.

Up to 4 controllers can be connected at once. Each one becomes its own DualSense, so local co-op works alongside a real DualSense.

Tested on PS5 firmware **13.60** (upstream) and **14.22** (this fork).

## Requirements

- A jailbroken PS5 running an ELF loader that accepts payloads on port 9021, such as [elfldr](https://github.com/ps5-payload-dev/elfldr).
- The controller plugged into one of the PS5's USB ports (or its dongle, for wireless pads).

## Download

For the original USB-only version, get `anycontroller.elf` from the **[latest upstream release](https://github.com/BallerIsLeet/AnyController/releases/latest)**. No toolchain is needed. Each release also has a `SHA256SUMS` file to verify the download, and an `anycontroller.elf.json` for Payload Manager.

## Usage

1. Send the payload to the console with any payload sender, or with the script in this repo:
   ```bash
   python3 send_payload.py <PS5_IP> anycontroller.elf
   ```
   With Payload Manager, copy `anycontroller.elf` and `anycontroller.elf.json` into `/data/pldmgr/payloads/anycontroller/` and launch it from there.
2. A notification says AnyController is running. Plug in the controller. You'll get a "connected as DualSense" notification and the user picker, the same as with a real DualSense.

Sending the payload again replaces the copy that's already running.

## Bluetooth

Bluetooth is in a separate payload, `anycontroller-bt.elf`. It does everything `anycontroller.elf` does and also pairs controllers through the PS5's own Bluetooth chip, with no dongle. The Bluetooth code comes from [AnyPad PS5](https://codeberg.org/elmonomalva0/Any-Pad-ps5) through its fork [WhateverPad](https://github.com/andrescera/WhateverPad). It has been tried on one console so far, on firmware 14.22.

> **Don't let the DualSense switch off while this payload is using Bluetooth.** The chip is shared with the system, and a DualSense that switches off can end up blinking blue and unable to reconnect until the PS5 is restarted. Set **Settings → System → Power Saving → Set Time Until Controllers Turn Off → Don't Turn Off** first.

1. Stop any other Bluetooth controller or headphone payload.
2. Send `anycontroller-bt.elf`. It replaces a running `anycontroller.elf`.
3. When the notification says so, put the controller in pairing mode within 60 seconds. On a Switch Pro Controller, press the small sync button next to the USB-C port.
4. Pick a user when the PS5 asks.

- **More controllers:** pair them in the same 60 seconds, or create an empty file `/data/anycontroller/pair` over FTP to open another window.
- **Pairings last until the payload stops.** Until then a controller that was switched off reconnects by itself.
- **Switching a controller off:** it is switched off when the payload stops, when the PS5 goes to rest mode, and when it is disconnected from the PS5 menu (not confirmed on a console yet). On a Switch Pro Controller you can also press the sync button once.
- **If nobody pairs**, the chip is released about 30 seconds after the window closes.
- **Rest mode:** Bluetooth is closed before rest and opened again after waking.
- **Problems:** the log is `/data/anycontroller/bluetooth.log`. It contains your controllers' Bluetooth addresses.

Other pads the Bluetooth host knows (DualShock 4, Xbox, 8BitDo and more) are listed in [WhateverPad's compatibility list](https://github.com/andrescera/WhateverPad/blob/main/COMPATIBILITY.md).

## Button mapping

Buttons are mapped **by position**, so the bottom face button is always Cross:

<p align="center">
  <img src="docs/button-mapping.svg" width="100%" alt="Switch Pro B, A, Y, X and Xbox A, B, X, Y map by position to Cross, Circle, Square and Triangle">
</p>

| PS5 | Switch Pro | Xbox / XInput |
|---|---|---|
| Cross ✕ | B | A |
| Circle ○ | A | B |
| Square □ | Y | X |
| Triangle △ | X | Y |
| L1 / R1 | L / R | LB / RB |
| L2 / R2 | ZL / ZR (digital) | LT / RT (analog) |
| L3 / R3 | Stick clicks | Stick clicks |
| Options | + | Start |
| Create | − | Back |
| Touchpad click | Capture | — |
| PS button | Home | Guide |

## Building

Requires the PS5 payload SDK from **[ps5-payload-dev/sdk](https://github.com/ps5-payload-dev/sdk)**, v0.45 or newer (v0.50 or newer for firmware 14.20 and 14.22). Its README covers installation (clang-18 and lld-18 on Linux or WSL).

> The older `john-tornblom/ps5-payload-sdk` repository stopped being updated in 2024. Payloads built with it crash in their startup code under current ELF loaders.

```bash
export PS5_PAYLOAD_SDK=/path/to/installed/sdk
make
make send PS5_HOST=<PS5_IP>      # USB only
make send-bt PS5_HOST=<PS5_IP>   # USB and Bluetooth
```

On Windows, `build_ps5.sh` runs the same build from WSL.

### Releasing

Every push to `main` is built by the [Build workflow](.github/workflows/build.yml), and the ELF is attached to the run as an artifact. To publish a release, bump the version in [`include/anycontroller.h`](include/anycontroller.h), commit, then push a matching tag:

```bash
git tag v0.1.0
git push origin v0.1.0
```

The [Release workflow](.github/workflows/release.yml) builds the payload and publishes a GitHub release with the ELF, checksums and Payload Manager metadata. It refuses to publish if the tag doesn't match the version in the header.

## How it works

<p align="center">
  <img src="docs/how-it-works.svg" width="100%" alt="Controller, then USB access through ugen, then a driver, then the /dev/hid virtual pad, then the PS5 sees a DualSense">
</p>

- **Virtual DualSense:** `/dev/hid` accepts three ioctls (add device, insert input, delete device) that libScePad uses for virtual pads, and it doesn't check who is calling. A payload can register a pad the kernel treats as a real DualSense. Interface discovered by [FGG-XSense](https://github.com/FGGstore/FGG-XSense). See [`src/vpad.c`](src/vpad.c).
- **USB access:** the PS5 has no `uhid` device. Controllers appear only as FreeBSD `ugen` nodes (`/dev/usb/B.A.E`). AnyController identifies devices by their USB descriptor, detaches Sony's HID driver, claims the interface and reads reports from the interrupt endpoints. See [`src/transport/usb.c`](src/transport/usb.c).
- **Switch Pro Controller:** over USB it drops off the bus every second or so until the host sends the USB handshake and the "no timeout" command. The driver sends the same sequence as Linux's `hid-nintendo`, then enables full 0x30 reports and the motion sensor. See [`src/controllers/switch_pro.c`](src/controllers/switch_pro.c).
- **Xbox 360 / XInput:** standard 20-byte input reports. The driver sends the player-LED command on connect, which also makes multi-mode dongles stay in X-input mode instead of cycling. See [`src/controllers/xbox360.c`](src/controllers/xbox360.c).
- **Bluetooth:** the HCI endpoints of the internal chip (`/dev/ugen0.2`) are read alongside Sony's driver, without detaching it. Each packet goes to whichever reader is first, so the host keeps many reads pending and retries what it misses. See [`src/transport/bluetooth.c`](src/transport/bluetooth.c) and [`src/bluetooth/`](src/bluetooth/NOTICE.md).
- **Brief drops:** if a controller drops off USB, its virtual DualSense is kept for 3 seconds. A quick reconnect then resumes on the same pad, without a disconnect or user re-pick.

### Adding a controller

Each controller type is a `ControllerDriver` (see [`include/controller.h`](include/controller.h)): a VID/PID, an optional `setup` step for handshakes, and a `parse_input` that turns raw reports into a `NormalizedInput`. Register it in [`src/controller.c`](src/controller.c).

## Debugging

AnyController logs to the kernel log. With a klog server running on the console (port 3232), you'll see attach and detach events, per-5-second report counts and any errors:

```
[AnyController] usb 2.2: opened Switch Pro Controller (057e:2009)
[AnyController] slot 0: Switch Pro Controller -> vpad handle=14877453
[AnyController] slot 0: 751 reports/5s, 0 submit failures
```

## Not yet supported

- Rumble from games, and the light bar
- Motion controls (gyro)
- Other controller families (Xbox One/Series, DualShock 4, generic HID gamepads)
- The Create button bit is unverified

## Credits

- [FGG-XSense](https://github.com/FGGstore/FGG-XSense): discovery of the `/dev/hid` virtual pad interface
- [AnyPad PS5](https://codeberg.org/elmonomalva0/Any-Pad-ps5) by elmonomalvad0 and its fork [WhateverPad](https://github.com/andrescera/WhateverPad): the Bluetooth host
- [ps5-wireless-pads](https://github.com/AngelLopezTorres/ps5-wireless-pads) and PadBridge PS5: rest-mode handling
- [ps5-payload-dev](https://github.com/ps5-payload-dev): the payload SDK, ELF loader and klog server
- [dekuNukem/Nintendo_Switch_Reverse_Engineering](https://github.com/dekuNukem/Nintendo_Switch_Reverse_Engineering): Switch controller protocol
- Linux `hid-nintendo` and `xpad` drivers: reference handshake sequences
- [MissionControl](https://github.com/ndeadly/MissionControl) and [PoorDS4](https://github.com/ItsBlurf/PoorDS4): inspiration

## License

GPL-3.0. See [LICENSE](LICENSE).

Not affiliated with Sony, Nintendo or Microsoft.

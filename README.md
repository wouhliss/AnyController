<p align="center">
  <img src="docs/banner.svg" width="100%" alt="AnyController: Switch Pro and Xbox controllers on PS5, recognized as a real DualSense">
</p>

<p align="center">
  <a href="https://github.com/wouhliss/AnyController/releases/latest"><img src="https://img.shields.io/github/v/release/wouhliss/AnyController" alt="Latest release"></a>
  <a href="https://github.com/wouhliss/AnyController/actions/workflows/build.yml"><img src="https://github.com/wouhliss/AnyController/actions/workflows/build.yml/badge.svg" alt="Build"></a>
  <a href="LICENSE"><img src="https://img.shields.io/github/license/BallerIsLeet/AnyController" alt="License: GPL-3.0"></a>
</p>

> **This is a fork of [BallerIsLeet/AnyController](https://github.com/BallerIsLeet/AnyController).** It adds [Bluetooth](#bluetooth) and more USB controllers in the same payload, and fixes the Switch Pro Controller's +, stick click, Home and Capture buttons, which were each mapped one button off. The upstream releases don't include these changes: use [this fork's releases](https://github.com/wouhliss/AnyController/releases/latest).

Use non-PlayStation controllers on a jailbroken PS5. AnyController is an ELF payload that reads a USB or Bluetooth controller and registers it with the PS5 as a **virtual DualSense**, so the whole system sees a normal DualSense. That includes the home screen, the user picker, the PS button menu and every game, with no game patching.

## Supported controllers

| Controller | Connection | Status |
|---|---|---|
| Nintendo Switch Pro Controller | USB or Bluetooth | Working |
| Joy-Con (L) and (R), as a pair or one each, held sideways | Bluetooth | Not tested yet |
| Joy-Con 2 (L) and (R), as a pair or one each, held sideways | Bluetooth | Working |
| Nintendo Switch 2 Pro Controller | Bluetooth | Not tested yet |
| Nintendo Switch Online SNES, N64 and Mega Drive / Genesis controllers | USB or Bluetooth | Not tested yet |
| Nintendo Switch Online NES controllers, Wii U Pro Controller, Wii Remote | Bluetooth | Not tested yet |
| Xbox 360 / XInput controllers | USB cable or 2.4GHz dongle | Working |
| GameSir T4 Pro | 2.4GHz dongle (X-input mode) | Working |
| Other XInput controllers and dongles, any brand | USB | Not tested yet |
| Xbox One and Xbox Series controllers | USB cable | Not tested yet |
| DualShock 4 | USB or Bluetooth | Not tested yet |
| [DualSense, through AnyController](#dualsense-controllers-next-to-it) | Bluetooth | Not tested yet |
| Other HID gamepads | USB or Bluetooth | Not tested yet |
| Xbox, 8BitDo and [others](https://github.com/andrescera/WhateverPad/blob/main/COMPATIBILITY.md) | Bluetooth | Not tested yet |

On USB, the PS5's own controllers are never touched: DualSense, pads licensed for PlayStation, wheels and flight sticks. Over Bluetooth, a DualSense is only used if you put it [in pairing mode](#dualsense-controllers-next-to-it).

Up to 4 controllers can be connected at once. Each one becomes its own DualSense, so local co-op works alongside a real DualSense.

"Working" was seen on PS5 firmware **13.60** (upstream) or **14.22** (this fork).

## Requirements

- A jailbroken PS5 running an ELF loader that accepts payloads on port 9021, such as [elfldr](https://github.com/ps5-payload-dev/elfldr).
- For USB, the controller or its dongle plugged into one of the PS5's ports. Bluetooth needs no dongle.

## Download

Get `anycontroller.elf` from the **[latest release](https://github.com/wouhliss/AnyController/releases/latest)**. No toolchain is needed. Each release also has a `SHA256SUMS` file to verify the download, and an `anycontroller.elf.json` for Payload Manager.

## Usage

1. Send the payload to the console with any payload sender, or with the script in this repo:
   ```bash
   python3 send_payload.py <PS5_IP> anycontroller.elf
   ```
   With Payload Manager, copy `anycontroller.elf` and `anycontroller.elf.json` into `/data/pldmgr/payloads/anycontroller/` and launch it from there.
2. **Plug in a controller, or put it in pairing mode.** The PS5 picks it up and shows the user picker, the same as with a real DualSense. On a Switch Pro Controller, pairing mode is the small sync button next to the USB-C port.

Sending the payload again replaces the copy that's already running.

### Picking a user

The PS5 asks who is playing, as with a new DualSense. Buttons go **by position**: the bottom one is Cross and confirms, the right one is Circle and goes back. On Nintendo controllers that is **B to confirm and A to go back**.

With a Bluetooth controller:

- **Circle in the user picker switches it off**, like a DualSense, and so do signing its user out and turning it off from the PS5 menu. Press a button on it to connect it again.
- **To pick another user later,** hold − and + (Create and Options) for 2 seconds.

If a game doesn't react to the new controller, give it another user than the DualSense's.

## Bluetooth

There is no pairing menu. While the PS5 is awake, AnyController looks for controllers in pairing mode every 13 seconds or so, and after three minutes without any every 30, and connects the ones it finds. It ignores them in rest mode.

- **Several controllers:** pair them one after another, each within a minute of the last, and leave the ones already connected alone meanwhile. Later on, put those down for 10 seconds first. Searching slows them down, so it isn't done while someone is playing.
- **Any controller in pairing mode nearby is picked up**, including one you meant to pair with something else.
- **Pairings are kept**, also when the payload stops or is sent again. Press a button on a paired controller to connect it. It is noticed within about 4 seconds. After 10 minutes off it can take a few presses. If it still does not connect, or was paired with another console since, pair it again.
- **Switching a controller off:** it is switched off when the payload stops and when the PS5 goes to rest mode. "Turn off" in the PS5 menu does the same. On a Switch Pro Controller you can also press the sync button once.
- **Stopping the payload** (from Payload Manager, for example) switches the controllers off and shows "AnyController stopped". Sending it again replaces the running copy and only shows the start message.
- **Turning Bluetooth off:** create an empty file `/data/anycontroller/no_bluetooth` and send the payload again. USB controllers keep working.
- **Problems:** the log is `/data/anycontroller/bluetooth.log` (`bluetooth.log.1` is the part before). Attach both when you report one. They contain your controllers' Bluetooth addresses.

### Joy-Cons

Hold the small button on the rail until the lights run, on one Joy-Con and then on the other. A left and a right one become **one controller**.

- **Use one alone:** hold SL + SR on it for a moment. It is then a small controller held sideways, with SL and SR as L1 and R1.
- **Split a pair** for two players: hold SL + SR on either one for a second.
- **Join them again:** hold L + ZL on the left one and R + ZR on the right one for two seconds.
- **Player lights:** both halves of a pair show the same light: the number of the PS5 player who uses it. All four lights mean that no player has picked it yet: press the PS button. Used apart, each shows its own player.
- **PS button:** Home on the right one. A left Joy-Con alone has no Home button, so press − and Capture together. SNES and NES controllers don't have one either: press Select and Start together.

The Joy-Con charging grip only charges them: they connect over Bluetooth. The GameCube adapter is not supported.

### Switch 2 controllers

Joy-Con 2 and the Switch 2 Pro Controller connect over Bluetooth only; a cable just charges them. Hold the sync button until the lights run. They pair, split and join like the first Joy-Cons, and a Joy-Con of each generation can be paired together. C is the touchpad click, or Create on a right Joy-Con 2 used alone. GL and GR do nothing.

**Pairing one with the PS5 takes it off your Switch 2.** The controller remembers whose it is. To use it with the Switch 2 again, attach it to the console, or for the Pro Controller connect its cable. **Paired once, a button press reconnects it**, for 10 minutes after it was switched off, the payload was sent or the PS5 woke up. After that it is only noticed now and then, so it can take a few presses. It stays paired when the payload is sent again.

### DualSense controllers next to it

A DualSense is paired and connected as usual, by cable or from the PS5's settings, also while AnyController runs. Both use the same Bluetooth chip, so:

- **Usually it connects by itself**, within 7 seconds or so.
- **If Bluetooth controllers are connected through AnyController**, or a Switch Pro Controller was just switched off, AnyController hears the DualSense first and hands its call to the PS5. One press of the PS button is enough. The other controllers pause meanwhile, for a few seconds.
- **The PS5 takes four controllers at most**, the ones connected through AnyController included (a pair of Joy-Cons is one). A message says so if another one calls. Turn one off first.
- **They all share one Bluetooth chip.** What a controller sends is read either by the PS5 or by AnyController, never by both. The first DualSense may have a way of its own, but a second one shares it with the Bluetooth controllers here. AnyController lets both sides have enough: some 95 inputs a second for that DualSense, and about three quarters of what the others send. A controller connected by cable takes no part in this.
- With two or more DualSense or Pro Controllers around, AnyController asks Joy-Con 2 for their input every 15 ms instead of 7.5, to leave more air for the others.
- **A DualSense that is lit but does nothing**, or never gets past its lights, was most likely left so by an earlier test version. Turn the console off completely (not rest mode) and on again.
- Up to version 0.5.1-beta.3, AnyController could leave the PS5 unable to hear any DualSense that connected later, even by cable and even after it was stopped. If that happened, turn the console off completely (not rest mode) and on again.

Handing over was seen working with version 0.5.1-beta.8: 2.3 seconds with one press, next to a pair of Joy-Cons, a Switch Pro Controller and another DualSense.

If you'd rather have AnyController handle a DualSense, hold Create + PS until it blinks fast. It then works like any other controller here, without rumble, adaptive triggers, motion and touch gestures. Pair it by cable to give it back to the PS5.

### Test versions

Versions with a suffix, such as `0.5.1-beta.1`, show numbered `[debug …]` messages on the screen. They also keep a copy of everything the PS5 logs in `/data/anycontroller/ps5.log` (`ps5.log.1` is the run before). It can include user names and what you were running, so look through it before you post it anywhere public. Final versions do neither, and delete that copy. When they start, they also look for a way to listen to the Bluetooth chip without taking anything from the PS5 (FreeBSD's `usbpf`), and log what they find in lines that begin with `usbpf:`.

### The DualSense blinking blue

The DualSense shares the Bluetooth chip with these controllers. In AnyPad PS5 and projects based on it, a DualSense that switches off can stay blinking blue until the console restarts: the payload reads the "disconnected" event meant for the PS5, which then believes the DualSense is still there.

This fork leaves those events to the PS5 most of the time: while it searches or waits for a controller, it listens for up to a third of it, and it stops when the PS5 announces a disconnection. **This has not been confirmed on a console yet.** Until it is, the safe setting is **Settings → System → Power Saving → Set Time Until Controllers Turn Off → Don't Turn Off**.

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
make send PS5_HOST=<PS5_IP>
```

On Windows, `build_ps5.sh` runs the same build from WSL.

### Releasing

Every push to `main` is built, with the latest release of the PS5 payload SDK, by the [Build workflow](.github/workflows/build.yml), and the ELF is attached to the run as an artifact. To publish a release, bump the version in [`include/anycontroller.h`](include/anycontroller.h), commit, then push a matching tag:

```bash
git tag v0.5.0
git push origin v0.5.0
```

The [Release workflow](.github/workflows/release.yml) builds the payload and publishes a GitHub release with the ELF, checksums and Payload Manager metadata. It refuses to publish if the tag doesn't match the version in the header. A version with a suffix, such as `v0.5.1-beta.1`, is published as a pre-release.

## How it works

<p align="center">
  <img src="docs/how-it-works.svg" width="100%" alt="Controller, then USB access through ugen, then a driver, then the /dev/hid virtual pad, then the PS5 sees a DualSense">
</p>

- **Virtual DualSense:** `/dev/hid` accepts three ioctls (add device, insert input, delete device) that libScePad uses for virtual pads, and it doesn't check who is calling. A payload can register a pad the kernel treats as a real DualSense. Interface discovered by [FGG-XSense](https://github.com/FGGstore/FGG-XSense). See [`src/vpad.c`](src/vpad.c).
- **USB access:** the PS5 has no `uhid` device. Controllers appear only as FreeBSD `ugen` nodes (`/dev/usb/B.A.E`). AnyController identifies devices by their USB descriptor (known controllers by ID, others by the kind of interface they have), detaches Sony's HID driver, claims the interface and reads reports from the interrupt endpoints. See [`src/transport/usb.c`](src/transport/usb.c).
- **Switch Pro Controller:** over USB it drops off the bus every second or so until the host sends the USB handshake and the "no timeout" command. The driver sends the same sequence as Linux's `hid-nintendo`, then enables full 0x30 reports and the motion sensor. See [`src/controllers/switch_pro.c`](src/controllers/switch_pro.c).
- **Xbox 360 / XInput:** standard 20-byte input reports. The driver sends the player-LED command on connect, which also makes multi-mode dongles stay in X-input mode instead of cycling. See [`src/controllers/xbox360.c`](src/controllers/xbox360.c).
- **Bluetooth:** the HCI endpoints of the internal chip (`/dev/ugen0.2`) are read alongside Sony's driver, without detaching it. Each packet goes to whichever reader is first, so the host keeps many reads pending while it needs them, none otherwise, and retries what it misses. See [`src/transport/bluetooth.c`](src/transport/bluetooth.c) and [`src/bluetooth/`](src/bluetooth/NOTICE.md).
- **Xbox One / Series:** the PS5 enumerates these but never configures them. The driver does, then sends the start-up messages worked out by FGG-XSense. See [`src/controllers/xbox_one.c`](src/controllers/xbox_one.c).
- **Brief drops:** if a controller drops off USB, its virtual DualSense is kept for 3 seconds. A quick reconnect then resumes on the same pad, without a disconnect or user re-pick.

### Adding a controller

Each controller type is a `ControllerDriver` (see [`include/controller.h`](include/controller.h)): a VID/PID, an optional `setup` step for handshakes, and a `parse_input` that turns raw reports into a `NormalizedInput`. Register it in [`src/controller.c`](src/controller.c).

## Debugging

AnyController logs to the kernel log, and what Bluetooth does to `/data/anycontroller/bluetooth.log`. With a klog server running on the console (port 3232), you'll see attach and detach events, every on-screen message and any errors:

```
[AnyController] usb 2.2: opened Switch Pro Controller (057e:2009)
[AnyController] slot 0: Switch Pro Controller -> vpad handle=14877453
[AnyController] Switch Pro Controller connected as DualSense
```

## Not yet supported

- Rumble from games, and the light bar
- Motion controls (gyro)
- The Create button bit is unverified

## Credits

- [FGG-XSense](https://github.com/FGGstore/FGG-XSense): discovery of the `/dev/hid` virtual pad interface, and the Xbox One / Series protocol on PS5
- [AnyPad PS5](https://codeberg.org/elmonomalva0/Any-Pad-ps5) by elmonomalvad0 and its fork [WhateverPad](https://github.com/andrescera/WhateverPad): the Bluetooth host
- [switch2_controller_research](https://github.com/ndeadly/switch2_controller_research) by ndeadly: the Switch 2 controller protocol
- [joy2con](https://github.com/jacc/joy2con) and [joycon2-dongle](https://github.com/MukiEX/joycon2-dongle): how to start Switch 2 controllers
- [sbihaiko/any-pad](https://github.com/sbihaiko/any-pad) and PS5_DevLoop: how the PS5's log tells who uses which controller
- [BlueV](https://github.com/0xZ3n0x/BlueV) by 0xZ3n0x: measurements of how reading the chip affects the DualSense, which led to the fix for it
- [ps5-wireless-pads](https://github.com/AngelLopezTorres/ps5-wireless-pads) and PadBridge PS5: rest-mode handling
- [ps5-payload-dev](https://github.com/ps5-payload-dev): the payload SDK, ELF loader and klog server
- [dekuNukem/Nintendo_Switch_Reverse_Engineering](https://github.com/dekuNukem/Nintendo_Switch_Reverse_Engineering): Switch controller protocol
- Linux `hid-nintendo` and `xpad` drivers: reference handshake sequences
- [MissionControl](https://github.com/ndeadly/MissionControl) and [PoorDS4](https://github.com/ItsBlurf/PoorDS4): inspiration

## License

GPL-3.0. See [LICENSE](LICENSE).

Not affiliated with Sony, Nintendo or Microsoft.

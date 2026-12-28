# Bluetooth host

These files are not original to AnyController. They are copied under
GPL-3.0-or-later. Changes made in December 2026 are marked `AnyController`:

- controllers are switched off, not just let go, when they are disconnected;
- a left and a right Joy-Con can be read as halves of one controller, and the
  Nintendo Switch Online pads each have their own button layout;
- Switch 2 controllers are supported (`ns2.c` is AnyController's own, and the
  parsers for them in `profiles.c`);
- searches repeat in short bursts instead of one pairing window;
- event and ACL reads are kept only while they are needed, and events are read
  whole, so that the system gets the events of its own controllers;
- a read that was started is never cancelled, which would also end the system
  driver's own (see `hci_usb.c`), but finished;
- a controller that calls reaches either the system or this host, never both; a
  DualSense that was heard here is handed over to the system;
- everything stands aside until the system has a new controller and has checked
  it;
- next to a DualSense of the system's, input is read in shares.

| Files | From | Commit |
|---|---|---|
| everything except `suspend.*` and `ns2.c` | [WhateverPad](https://github.com/andrescera/WhateverPad), a fork of [AnyPad PS5](https://codeberg.org/elmonomalva0/Any-Pad-ps5) by elmonomalvad0 (0.9.5-beta) | `dd0d12229a6bd4fef73a57bd47e8f569aab79e1c` |
| `suspend.*` | [ps5-wireless-pads](https://github.com/AngelLopezTorres/ps5-wireless-pads), a fork of PadBridge PS5 by X-F1REBALL-X | `33fa2fe4225f67748f688ee1016b5fab7cbb5605` |

AnyController's own code around them is `src/transport/bluetooth.c`. Keep fixes
there where possible, so these files can be updated from upstream.

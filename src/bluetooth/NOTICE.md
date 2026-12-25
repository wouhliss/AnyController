# Bluetooth host

These files are not original to AnyController. They are copied unmodified, under
GPL-3.0-or-later.

| Files | From | Commit |
|---|---|---|
| everything except `suspend.*` | [WhateverPad](https://github.com/andrescera/WhateverPad), a fork of [AnyPad PS5](https://codeberg.org/elmonomalva0/Any-Pad-ps5) by elmonomalvad0 (0.9.5-beta) | `dd0d12229a6bd4fef73a57bd47e8f569aab79e1c` |
| `suspend.*` | [ps5-wireless-pads](https://github.com/AngelLopezTorres/ps5-wireless-pads), a fork of PadBridge PS5 by X-F1REBALL-X | `33fa2fe4225f67748f688ee1016b5fab7cbb5605` |

AnyController's own code around them is `src/transport/bluetooth.c`. Keep fixes
there where possible, so these files can be updated from upstream.

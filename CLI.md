# Rrptr serial CLI

The CLI runs on the board's USB serial port at 115200 baud. Boards with a spare UART also have it on the UART pins, at the same speed. Type `help` for a short list of the commands.

Settings are saved as soon as they are set. Most take effect straight away; those that need a reboot say so in their reply. Radio changes are applied once nothing is being sent.

The same settings can also be changed over RNS, from the web console that comes with [microReticulum_Firmware](https://github.com/attermann/microReticulum_Firmware), by an identity added with `prov`.

## Information

| Command | What it shows |
|---|---|
| `ver` (or `version`) | Rrptr version, git hash and build date, and the microReticulum commit |
| `hw` (or `board`) | Board, MCU, radio chip and its highest TX power, storage, and the bootloader version on nRF52 boards |
| `stats` | Uptime and reset reason, last crash, battery and MCU temperature, free memory, radio state and signal, RX and TX counters with airtime, and the number of paths, known destinations, queued announces and links |
| `bat` | Battery voltage |
| `mem` | Free memory and microReticulum's table sizes: now, at the lowest point since boot, and at the last crash |
| `crash` | The last recorded crash or watchdog reset |
| `crash clear` | Forget the recorded crash |
| `neighbours` | Nodes heard directly since boot, newest first: a letter ([below](#neighbour-letters)), hash, RSSI, SNR, how long ago, and the name from the announce. A relay that announces nothing itself has no name. |
| `history` | The hourly samples held for collection, newest first: battery, MCU temperature, noise floor lowest and average, packets received and sent, airtime, lowest free memory, and whether the node started or had its radio off. 72 hours are kept; `tools/rrptrhistory.py` fetches them over remote management. |
| `get id` | The transport identity hash, and the hashes of the destinations the node announces (management, probe, discovery, NomadNet) |

### Neighbour letters

| Letter | Meaning |
|---|---|
| `D` | Direct only: heard only announcing for itself, so probably a client |
| `U` | Unknown: a relay, but nothing shows yet that it hears this node |
| `S` | Symmetric: it repeated one of this node's announces, or answered a check, in the last 24 hours |
| `O` | One-way: this node hears it, but it does not seem to hear this node |

They start again after a reboot. A relay can stay quiet because others repeated the announce first, so silence alone proves nothing. With `set symmetry watch`, a relay that has not repeated this node's last 6 announces is also checked, by asking it for a path. After 3 unanswered checks, at least 10 minutes apart, it becomes `O`, and is checked again every 6 hours. With `symmetry off`, no checks are sent and nothing becomes `O`.

`set symmetry filter` does the same, and also drops the announces that `O` relays pass on, since the paths they offer would not work. This node then neither uses nor repeats them. Everything else from such a relay still gets through, and no other relays are filtered. A relay that later proves it hears this node is let back in. Paths learned before a relay became `O` stay until they expire or a better one replaces them; `purge via <relay>` removes them at once. `neighbours` shows how many announces were dropped. **Experimental.**

## Announces

`announce [mgmt|probe|nomad|discovery]`, or `an` for short, sends an announce now instead of waiting for the next one. With no argument, it sends all of them.

They are normally sent on these schedules:
- **Management and probe:** every 2 hours.
- **NomadNet:** about 30 s after boot, then every 2 hours.
- **Discovery:** when turned on, about 30 s after boot, then every 6 hours.

## Radio link test

`ping [<id>]` measures the radio path both ways to nodes in direct range. With an id (a node's transport id, from its `get id`), only that node answers; with none, any node in range with its responder on answers. Answers are printed as they arrive, for 10 s:

```
<id> <name>  out: <RSSI> <SNR>  back: <RSSI> <SNR>  <ms>
```

`out` is how the other node heard the ping, `back` is how this node heard its answer. Pings are never relayed, so only direct neighbours answer. `tools/radiolinktest.py` does the same from a computer running rnsd, and can answer pings there too. **Experimental:** this is a proof of concept. It may be removed, or changed to use a SINGLE destination (encrypted, addressed to one node) in place of the open PLAIN one, which would not work with this version.

## Remote management

| Command | What it does |
|---|---|
| `prov` | List the identities allowed to manage the node remotely |
| `prov <hash>` | Allow an identity, given as its 32-character hash |
| `prov del <hash>` | Remove an identity |

Up to 32 identities can be allowed. Changes take effect after a reboot.

An allowed identity can then use `rnstatus -R <transport id> -i <identity file>` and the web console. Get the transport id with `get id`.

### Remote update

**Experimental.** nRF52 boards only, as they have the external flash for it. Any of them can receive, store and check an image. Installing it needs a build with the boot part, so far only `promicro_sx1262_remote`, which has to be put on once over USB or Bluetooth.

| Command | What it does |
|---|---|
| `set remoteupdate on` | Let the identities on the `prov` list send images |
| `update` | The image held: how much of it is saved, and whether it is verified |
| `update cancel` | Delete the image |
| `update install` | Save the running firmware, restart and install the image. About 20 seconds to save, then about a minute off the air |
| `update confirm` | Keep the new firmware |
| `update revert` | Go back to the old firmware |

`tools/rrptrupdate.py` sends the image from a computer running rnsd, which must be in direct radio range of the node. By default it sends one packet every 10 seconds, so an image takes about 6 to 8 hours. It can be stopped and started again, and the node keeps what it has saved across a restart. The image is not encrypted on the air, but only a sender on the `prov` list can start one or add to it.

New firmware runs on trial. If it is not confirmed, the old firmware comes back at the fourth start or after 2 hours. `update install` refuses an image that is for another board or already running, and a battery below the `updatebattery` limit unless the node is on USB power. With `--install` the tool also installs the image, waits for the node to come back and confirms it; `--confirm` and `--revert` do those on their own. After an install, the first `ota yes` takes 2 minutes to enter the update mode.

Remote update, under Controls on the NomadNet page, shows the same details and can install, confirm, go back or delete the image.

## Settings

Each setting has a `set` command, and `get` with the same name shows the current value.

| Setting | Values | Default | What it does |
|---|---|---|---|
| `radio` | `<MHz>,<kHz>,<SF>,<CR>[,<dBm>]` | not set | Frequency, bandwidth, spreading factor, coding rate (5 to 8, for 4/5 to 4/8) and optionally TX power. The radio stays off until this is set. A setting the radio can't use is refused and nothing changes. |
| `tx` | `<dBm>` | 10 | TX power: the radio chip's drive power. Above the board's limit, it is saved as the limit. Boards with a front-end module put out more at the antenna. |
| `name` | `<name>`, up to 32 characters | `Rrptr-` and the last 4 hex digits of the identity | The node's name, shown in announces and on NomadNet pages. It may contain spaces. |
| `cad` | `on`, `off` | `off` | Channel access before sending. `on` scans for LoRa activity (CAD); `off` only listens for a packet being received. |
| `rxgain` | `on`, `off` | `on` on most boards | RX boosted gain: about 3 dB better sensitivity for about 0.5 mA more current |
| `lna` | `on`, `off` | `on` | Boards with a bypassable front-end LNA only, such as the Heltec V4: `off` bypasses it |
| `agcreset` | `<minutes>`, `0` or `off` | `off` | Reset the radio's automatic gain control at this interval |
| `agcfix` | `on`, `off` | `off` | SX1262 boards only, experimental: stops a strong signal near the channel from leaving the receiver stuck and deaf, by changing register 0x8A3 ([details](https://github.com/meshcore-dev/MeshCore/issues/4172)). Takes effect after a reboot. `get agcfix` also shows the register: `0x20` is the chip's default, `0x00` is with the fix. |
| `led` | `tx`, `off` | `tx` | Light the LED while sending |
| `nomadnet` | `on`, `off` | `on` | NomadNet pages: status, heard neighbours and controls. Takes effect after a reboot. |
| `discovery` | `on`, `off` | `off` | Interface discovery announces, as Python RNS sends them |
| `remoteupdate` | `on`, `off` | `off` | Receive firmware images over the radio ([below](#remote-update)). nRF52 boards only. Experimental. |
| `updatebattery` | `<mV>` from 3000 to 4200, `off` | 3700 | Don't install an image with the battery below this, unless the node is on USB power. `off` skips the check. |
| `symmetry` | `off`, `watch`, `filter` | `off` | Check whether relays that stay quiet can hear this node; `filter` also drops the announces of those that cannot ([neighbour letters](#neighbour-letters)). Experimental. |
| `linktest` | `on`, `off` | `off` | Answer radio link test pings, at most one every 15 s |
| `location` | `<lat>,<lon>,<height m>` or `off` | `off` | Location included in discovery announces |

`get radio` shows the radio settings in the same form as `set radio`, ready to copy to another node.

## Maintenance

| Command | What it does |
|---|---|
| `reboot` | Restart. Links are closed first and the clock is saved. |
| `ota` | Firmware update: Bluetooth on nRF52 boards, Wi-Fi on ESP32 boards. It explains what happens and asks you to confirm with `ota yes`. The node is off the air until the update finishes or it is reset. |
| `purge paths` | Forget all learned paths, then reboot. Asks you to confirm with `purge paths yes`. Settings, identity, admin list and history are kept. Paths come back as nodes announce or are asked for, so some may be out of reach for a while. |
| `purge via <relay>` | Forget the paths that go through one relay, by its 32 character id from `neighbours`. No reboot; they are removed in the background, about two a second. Announces it passes on can bring them back, unless it is `O` and `symmetry` is `filter`. |
| `erase` | Factory reset: wipes all settings, the transport identity and all tables, then reboots. Asks you to confirm with `erase yes`. The node comes back with a new identity. |
| `log [on\|both\|off]` | Log output on the console: `on` for Rrptr's messages, `both` for microReticulum's as well. With no argument, it shows the current mode. Logging is off after every boot. |

## Development builds

A build with `-DRRPTR_DEBUG_LOG` (see platformio.ini) starts with `log both` and adds `test` commands for power measurement and fault checks: `test radio rx|standby|sleep`, `test idle <ms>`, `test uart off`, `test paths <n>`, `test crash`, `test hang`, `test oom` and `test hour` (close the history hour now). nRF52 boards also have `test boot` (what the bootloader has stored) and `test bootloader` (restart in its USB drive). `help` lists them. They aren't in release builds.

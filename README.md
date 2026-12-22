# tSIP-plugin-PhoneGiantTelecom

**EXPERIMENTAL.** Tested with one GE 28300 / SKYLINK 2-in-1 handset (status, dialing from handset, incoming and outgoing calls, call timer, volume); not everything is implemented. tSIP phone plugin for Giant Telecom USB DECT "Skype" phones:

| Device | USB VID:PID |
|---|---|
| GE 28300 / GE 1878 "SKYLINK 2-in-1 Phone", Thomson RU21878GE5-A, CE21878 ("2-in-1 Phone", Thomson Inc.) | 0FD1:0004 |

See tSIP issue [#58](https://github.com/tomek-o/tSIP/issues/58).

The handset audio uses the device's USB audio interface, so select it as the audio device in tSIP. This plugin handles
signaling only: dialing from the handset, answer, hangup, DTMF, incoming-call ringing with caller name, the clock and the
"PC/Skype available" status.

## Source of the protocol

The protocol was reconstructed by static analysis (disassembly) of the vendor application
`SKYLINK 2-in-1 Phone Utility.exe` v2.0.0.11 ("Copyright Giant Telecom Ltd. 2006"). It comes from GE's installer
`SKYLINKSetup.exe`, archived by the Wayback Machine at
`http://web.archive.org/web/20100612043840id_/http://home-electronics.net/ge/pc/skype_exe/SKYLINKSetup.exe`.
The installer's `config.cfg` contains `2-in-1 Phone / 0fd1 / 0004`.

### Why "Giant Telecom" and not RTX

- **Protocol differs from the RTX DualPhone (high confidence).** The vendor application builds `0xF8xx` opcode + length
  messages in about 70 places, and it decodes incoming messages with a switch on opcodes `0xF8C3`-`0xF8ED`. There is no
  RTX-style packet type nibble, no `x2 LEN 00 SUBTYPE` header and none of the 0x50-0x79 call messages documented by
  [rtxdriver](https://github.com/EdMcBane/rtxdriver). rtxdriver's notes also show the RTX phone reporting vendor ID
  0x0D9A (RTX), while this phone uses 0x0FD1.
- **Software author is Giant Telecom (fairly high confidence).** The installer's `setup.ini` names
  "Giant Telecom Ltd" (giant.com.hk) as the company, and the application contains "Copyright Giant Telecom Ltd. 2006"
  and what looks like a developer account name, `crane.he.giant`.
- **Hardware manufacturer: unknown.** The application also contains the registry key `Software\Dual Phone`, and the
  installer has leftover "DUALphone Suite" file names. That suggests reused code, a shared heritage with RTX's DualPhone,
  or Giant making software for several brands. RTX might have made the DECT part while Giant did the USB firmware and
  PC software. This does not affect the protocol, because the vendor application has to speak whatever the phone's
  firmware speaks.
- The plugin name refers to the software and protocol origin. The product is sold as GE / Thomson.
- Opcode *names* in the tables below are inferred from context, such as the nearby Skype call status strings. The
  *byte layouts* were read directly from the code.

## Transport

- HID, 16-byte input and output reports, plus report ID 0.
- A message is a byte stream cut into `ceil(len/16)` consecutive reports, padded with zeros.

```
[0..1] opcode, little endian, 0xF8xx (on the wire: xx F8)
[2..3] total message length including this 4-byte header, little endian, max 200
[4..]  payload
```

- Call-related messages carry a call ID in `payload[0]`. The PC allocates IDs 1..0x40 (wrapping) for incoming calls,
  and the handset allocates them for calls it dials. `0xF0` in a hangup means "all calls".

## Messages: device -> PC

| Opcode | Payload | Meaning (vendor app action) |
|---|---|---|
| F8C3 | `id, kind, n, digits[n]` | Number dialed on handset → Skype `CALL <digits>`. `kind` 0x17 = voicemail, `n` = 0 = redial |
| F8C4 | `id` | Incoming call answered on handset → `SET CALL x STATUS INPROGRESS` |
| F8C5 | `id` | Sent by handset right after F8C3 (acknowledges the call it dialed) |
| F8C6 | `id` / `F0` | Hangup / reject on handset → `SET CALL x STATUS FINISHED` |
| F8C7 | | Stored only |
| F8C8 | `id, n, digits[n]` | DTMF during call → `SET CALL x DTMF d` |
| F8E3 | `type, n, m, number[n], name[m]` | Number selected / entered on handset (type 0 or 2). Vendor app stores it and dials it when the following F8C3 has `n` = 0 |
| F8E4 | `id, ...` | Hold / resume (`STATUS ONHOLD` / `INPROGRESS`) |
| F8E5 | `sub` | Handset event, e.g. 0x24 sent before dialing; ignored here |
| F8E6 | | Phonebook related |
| F8E8 | | Stored only |
| F8E1 | `id` | Sent by handset ~1 s after F8D1 / F8EC; ignored by vendor app |
| F8E9 | 22 bytes | Sent by handset right after connecting; ignored by vendor app |
| F8EB | 1 byte | Notifies UI |
| F8ED | | "open confirm" |

## Messages: PC -> device

| Opcode | Payload | Meaning |
|---|---|---|
| F8D1 | `id, 0x16 / 0x10, n, name[n]` | Caller / callee name, max 17 characters. 0x16 = incoming call (ring), 0x10 = outgoing |
| F8D2 | `id` | Sent after F8E1 for a call dialed on the handset |
| F8D3 | `id` | Call connected; vendor app sends it when an incoming call was answered on handset (after F8C4) |
| F8D4 | `id` | Call ended by PC / remote side (FINISHED, MISSED, REFUSED, BUSY, CANCELLED, FAILED). Vendor app sends it alone, without F8D5 |
| F8D5 | `id` | Release call ID. Sent alone as the reply to F8C6 |
| F8D6 | | User status related |
| F8D7 | `status<<4 \| 0x01 (Skype NOT available / logged out) \| 0x02 (PC application exiting)` | PC / Skype status, sent by the vendor app every 2 s. Status: 0 offline, 1 online, 2 SkypeMe, 3 away, 4 N/A, 5 DND, 6 invisible. Normal "online" value is **0x10**; with bit 0x02 or 0x01 set the handset shows "PC unavailable" |
| F8D9 | | Contact (buddy) status / name |
| F8E1 | `id` | Call dialed on handset accepted / routed |
| F8E5 | `sub` | Length 5, one byte: 0x22, 0x23, 0x30-0x34, 0x3A (settings / call related, exact meaning unknown). 0x22 did not make the tested handset ring |
| F8E7 | | User status / voicemail list |
| F8E8 | none | Sent with Skype version; plugin sends it once after connecting |
| F8EA | `year-1900, month(1-12), day, hour, min, sec` | Set handset clock |
| F8EC | `id` | Outgoing call is connected: vendor app sends it when a call dialed on the handset is answered (Skype INPROGRESS). For a call that was not dialed on the handset it makes the handset ring |

## Implemented call flows

- **Startup:** F8D7 (status, by default 0x10 = online), F8E8 and F8EA (time). F8D7 is repeated
  every `statusInterval` ms (default 2000), and the time every 5 minutes.
- **Outgoing call from handset:** F8E3 (selected number) + F8C3 (empty number = use the number from F8E3) → digit keys and
  `KEY_CALL_MAKE_ANSWER` to tSIP; PC replies F8E1, F8D2 and F8D1 (0x10, number), handset sends F8C5. When tSIP has a call:
  F8EC (`outgoingConnectEC`; F8D3 if disabled, which left the handset on "connecting"). If tSIP doesn't start the call
  within 5 s: F8D4 and F8D5. tSIP plugin interface v1 cannot report remote answer, so "connected" is sent as soon as the call exists
  (`outgoingConnectDelay` can postpone it).
- **Incoming call:** tSIP `Ring(1)` → see `incomingRingMode` below. Handset answer F8C4 → `KEY_CALL_MAKE_ANSWER`
  and F8D3. Answered in tSIP window → F8D3 (`answeredInTsipConnected`; otherwise the handset shows an ended call with 0 duration).
  Ringing stopped and no call left → F8D4 (see `remoteEndMode`).
- **Remote side ends a call / caller gives up (missed call):** F8D4 only (`remoteEndMode`); F8D5 is the reply to F8C6. The handset
  answers F8D4 with F8C7, which is ignored.
- **Call started in tSIP:** F8D1 (0x10, number) + F8EC; the handset rings so the user can take the call over
  (`notifyOutgoing`).
- **Hangup on handset:** F8C6 → `KEY_CALL_HANGUP` and F8D5. **Hangup in tSIP:** F8D4 and F8D5.
- **DTMF:** F8C8 → digit keys.
- Not implemented: voicemail, hold, contact list and phonebook (the handset's contact list is fed by Skype in the vendor app).

## Configuration

The plugin reads `PhoneGiantTelecom.cfg`, which is JSON and sits next to the DLL. The `customConf` section has these fields:

```json
"customConf": {
    "vid": 4049,
    "pid": 4,
    "userStatus": 1,
    "logPackets": true,
    "statusInterval": 2000,
    "statusBit0": false,
    "statusBit1": false,
    "sendVersion": true,
    "statusOverride": -1,
    "notifyOutgoing": true,
    "outgoingConnectEC": true,
    "outgoingConnectDelay": 0,
    "incomingRingMode": 2,
    "answeredInTsipConnected": true,
    "remoteEndMode": 0,
    "unixHidraw": 0,
    "unixHidrawDevice": ""
}
```

`vid` 4049 is 0x0FD1. With `logPackets` on, every message is logged; please attach that log when reporting problems.

| Field | Meaning |
|---|---|
| `statusInterval` | F8D7 period [ms]; vendor app uses 2000 |
| `statusBit0` / `statusBit1` | Set 0x01 / 0x02 in the F8D7 byte (both make the handset show "PC unavailable"; leave off) |
| `statusOverride` | 0..255: send this raw F8D7 byte instead of the computed one; -1 = off |
| `sendVersion` | Send F8E8 once after connecting |
| `notifyOutgoing` | Tell the handset about calls started in tSIP (F8D1 0x10 + F8EC), which makes it ring |
| `outgoingConnectEC` | Use F8EC (vendor app) instead of F8D3 as "connected" for a call dialed on the handset |
| `outgoingConnectDelay` | Delay [ms] before that "connected" message |
| `incomingRingMode` | 0 = F8D1 0x16 only (vendor app behavior; tested handset shows number but does not ring), 1 = + F8E5 0x22 (no ring), **2 = F8D1 0x10 + F8EC (default, rings)**, 3 = F8D1 0x16 + F8EC (untested) |
| `answeredInTsipConnected` | Incoming call answered in tSIP: send F8D3 instead of ending the call on the handset |
| `unixHidraw` | Wine only: 0 = off (default), 1 = use Unix `/dev/hidrawN` directly when the Windows HID API cannot open the device, 2 = use only this method. See "Running under Wine" |
| `unixHidrawDevice` | Wine only: Unix node such as `/dev/hidraw0`; empty = find it by VID/PID in `/sys/class/hidraw` |
| `remoteEndMode` | Call ended by the remote side or caller gave up (missed call): **0 = F8D4 only (vendor app)**, 1 = F8D4 + F8D5 (handset stayed in "Net In Use" until reconnected), 2 = F8D5 only |

## Building

`make` (Linux, mingw-w64 i686 cross-compiler) or `mingw32-make CROSS=` from MSYS2 mingw32. The tSIP source tree is
expected in `../tSIP`.

## Running under Wine

The handset appears in Wine as HID device `\\?\hid#vid_0fd1&pid_0004&mi_03#...`, so with a recent Wine and access to `/dev/hidraw*` the
plugin should work without any change. Problem seen with this handset: its USB serial number string is garbage
(`HID_UNIQ` contains control characters), and winebus.sys puts it into the device instance ID. `CreateFile` on such a path fails
with error 123 (ERROR_INVALID_NAME), and the log shows e.g.

```
Giant: HID enumeration:
\\?\hid#vid_0fd1&pid_0004&mi_03#256&\u0003\u00013\u00E6&0&0&0#{...}: CreateFile failed, error 123
```

For this case the plugin can open the Unix device node directly through Wine's `\\?\unix\` path prefix. Set in `customConf`:

```json
"unixHidraw": 1
```

The plugin then looks for `/sys/class/hidraw/hidrawN/device/uevent` with `HID_ID=0003:00000FD1:00000004` and opens `/dev/hidrawN`
(`unixHidrawDevice` sets the node explicitly). The user running Wine needs read/write access to the node. Reports read from hidraw
have no report ID byte; the plugin handles that. This mode is experimental; with `logPackets` on, the `Giant: HID enumeration:` block
in the tSIP log shows what was found.

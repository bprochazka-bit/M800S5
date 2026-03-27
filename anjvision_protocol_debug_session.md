# AnjVision PTZ Protocol Debugging Session Summary

Source: https://claude.ai/chat/07b9e477-c5f5-453c-82b5-78fe11be89a9

## Overview

Iterative debugging of `anjvision_ptz.py` against live camera pcap captures.
Multiple protocol bugs were found and fixed in sequence.

---

## Bugs Found and Fixed (in order)

### Bug 1 — Missing code structure
- Missing `def` lines for `disconnect` and `set_preset` methods
- Missing `--latency-test` argparse argument

### Bug 2 — Login sent raw (unframed)
- **Wrong:** login XML sent without MAGIC+LENGTH header
- **Fixed:** login uses `frame()` wrapper like all other messages
- Both login and post-login use identical framing: `[MAGIC(4)][LENGTH(4)][XML][NULL]`

### Bug 3 — MAGIC ACK / response receive pattern wrong
- **Wrong:** client was not reading the 4-byte MAGIC ACK packet before reading the response
- **Fixed:** `recv_response()` reads two separate TCP packets:
  - Packet A: 4 bytes = MAGIC ACK (standalone)
  - Packet B: `[LENGTH(4)][XML][NULL]` (no MAGIC prefix on response body)

### Bug 4 — 300ms unconditional drain wait
- **Wrong:** drain_initial() had an unconditional 300ms sleep causing connection delay
- **Fixed:** drain uses short 0.1s socket timeout, returns immediately if camera sends nothing

### Bug 5 — Double recv_framed call on post-login queries
- **Wrong:** post-login setup called recv_response() twice per query, second call
  timing out at 2 seconds each — causing ~12 second connection delay
- **Fixed:** each post-login query does exactly one send + one recv_response()

---

## Verified Protocol (confirmed from pcaps)

### Client → Camera frame format
```
[MAGIC(4): 0x58 0x91 0x58 0x51] [LENGTH(4) LE, includes null] [XML] [NULL]
```
This applies to ALL messages including login.

### Camera → Client response pattern (every exchange)
```
Packet A: [MAGIC(4)]                      — standalone 4-byte ACK
Packet B: [LENGTH(4)][XML][NULL]          — response body, NO magic prefix
```

### Login
- Uses `<XML_TOPSEE>` root (not `<XML_ANJVISION>`)
- IS framed with standard [MAGIC][LENGTH][XML][NULL]
- Response contains `Sessionid="..."` attribute

### Post-login sequence (pcap-verified order)
1. 1020 — CAPS query
2. 1005 — TIMESYNC
3. 1012 — VERSION
4. 1020 — CAPS query #2
5. 1019 — SERIAL number
6. 1095 — FIRMWARE info

### Post-login messages
- Use `<XML_ANJVISION>` root
- Same framing as login

---

## Key Notes

- The distinction between login and post-login is ONLY the XML root tag
  (`XML_TOPSEE` vs `XML_ANJVISION`), not the framing
- Focus commands use `<XML_TOPSEE>` root with `Msg_channel="0"`
- Heartbeat required every ~8 seconds or camera drops connection (~30s timeout)
- Observed roundtrip latency: ~4ms

---

## Current Status

The project file `anjvision_ptz.py` contains all fixes from this session.
The protocol implementation is confirmed working against the live camera.

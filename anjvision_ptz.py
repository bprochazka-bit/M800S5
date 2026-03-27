#!/usr/bin/env python3
"""
AnjVision NetSDK PTZ Client for MC800S5 / JM800S5 cameras
Port 8091 — XML over TCP with 8-byte length-prefixed framing

Protocol (definitively verified from multiple pcaps):

  CLIENT → CAMERA frame format:
    [MAGIC(4): 0x58915851] [LENGTH(4) LE incl. null] [XML] [NULL]

  CAMERA → CLIENT pattern (every exchange, no exceptions):
    Packet A: [MAGIC(4)] — 4-byte magic-only ACK, standalone TCP packet
    Packet B: [LENGTH(4) LE incl. null] [XML] [NULL] — response, no MAGIC prefix

  So recv_response() reads:
    1. recv 4 bytes → verify == MAGIC (ACK)
    2. recv 4 bytes → LE length
    3. recv length bytes → XML + NULL (strip null on return)

  drain_initial: camera sends 0-N alarm frames on connect, each in the standard
    two-packet format above. Drain with short timeout before sending login.

  Post-login SDK sequence (pcap-verified): 1020, 1005, 1012, 1020, 1019, 1095

Usage:
  python3 anjvision_ptz.py --ip 192.168.1.144 --user admin --password 123456 --cmd up
  python3 anjvision_ptz.py --ip 192.168.1.144 --interactive
  python3 anjvision_ptz.py --ip 192.168.1.144 --set-preset 1
  python3 anjvision_ptz.py --ip 192.168.1.144 --call-preset 1
  python3 anjvision_ptz.py --ip 192.168.1.144 --list-presets
"""

import socket
import struct
import time
import argparse
import threading
import sys
from datetime import datetime, timezone, timedelta

# ── Protocol constants ────────────────────────────────────────────────────────

MAGIC         = b'\x58\x91\x58\x51'   # 0x58915851 — every framed message starts with this
PORT          = 8091
RECV_TIMEOUT  = 2.0   # seconds to wait for a response
HEARTBEAT_SEC = 8     # send heartbeat every N seconds (camera times out ~30s)

# ── PTZ command strings ───────────────────────────────────────────────────────

PTZ_COMMANDS = {
    'up':        'up',
    'down':      'down',
    'left':      'left',
    'right':     'right',
    'zoomin':    'zoomtele',
    'zoomout':   'zoomwide',
    'stop':      'stop',
    # Diagonal combinations (send two commands simultaneously — test if camera supports)
    'upleft':    'upleft',
    'upright':   'upright',
    'downleft':  'downleft',
    'downright': 'downright',
}

# Focus commands use XML_TOPSEE root (same as login) with Msg_channel="0"
# FocusFarAutoOff  = manual focus out (far)
# FocusNearAutoOff = manual focus in  (near)
# Auto-focus is triggered implicitly by zoomtele (zoom-in) — no dedicated autofocus cmd observed
# stop for focus uses panspeed=0/tiltspeed=0 (unlike PTZ stop which uses speed 5)
FOCUS_COMMANDS = {
    'focusfar':  'FocusFarAutoOff',    # manual focus out
    'focusnear': 'FocusNearAutoOff',   # manual focus in
    'autofocus': 'zoomtele',           # zoom-in triggers autofocus (observed behaviour)
}

# ── XML templates ─────────────────────────────────────────────────────────────

XML_HEADER = '<?xml version="1.0" encoding="GB2312" ?>'

# Login uses XML_TOPSEE root and is sent RAW (no 8-byte framing header)
LOGIN_XML = (
    XML_HEADER
    + '<XML_TOPSEE>\n'
    + '<MESSAGE_HEADER Msg_type="USER_AUTH_MESSAGE" Msg_code="CMD_USER_AUTH" '
    + 'Msg_flag="0" Sessionid=""  />\n'
    + '<MESSAGE_BODY>\n'
    + '<USER_AUTH_PARAM Username="{user}" Password="{password}" '
    + 'AuthMethod="1"  myversion="1" />\n'
    + '</MESSAGE_BODY>\n'
    + '</XML_TOPSEE>'
)

# All post-login messages use XML_ANJVISION root and ARE framed
HEARTBEAT_XML = (
    XML_HEADER
    + '<XML_ANJVISION>\n'
    + '<MESSAGE_HEADER Msg_type="AUXPTZ_HEARTBEAT_MESSAGE" '
    + 'Msg_code="CMD_HEARTBEAT" Msg_flag="0" Sessionid="{sid}"  />\n'
    + '<MESSAGE_BODY/>\n'
    + '</XML_ANJVISION>'
)

PTZ_XML = (
    XML_HEADER
    + '<XML_ANJVISION>\n'
    + '<MESSAGE_HEADER Msg_type="PTZ_CONTROL_MESSAGE" Msg_code="PTZ_CMD" '
    + 'Msg_flag="0" Sessionid="{sid}"  />\n'
    + '<MESSAGE_BODY>\n'
    + '<xml>\n'
    + '<cmd>{cmd}</cmd><panspeed>{panspeed}</panspeed><tiltspeed>{tiltspeed}</tiltspeed>'
    + '</xml>\n'
    + '</MESSAGE_BODY>\n'
    + '</XML_ANJVISION>'
)

# Focus commands use XML_TOPSEE root with Msg_channel="0"
# Note: these are framed with the 8-byte header like all post-login commands
FOCUS_XML = (
    XML_HEADER + '\n'
    + '<XML_TOPSEE>\n'
    + '<MESSAGE_HEADER Msg_type="PTZ_CONTROL_MESSAGE" Msg_code="PTZ_CMD" '
    + 'Msg_channel="0" Msg_flag="0" Sessionid="{sid}"  />\n'
    + '<MESSAGE_BODY>\n'
    + '<xml>\n'
    + '<cmd>{cmd}</cmd><panspeed>{panspeed}</panspeed><tiltspeed>{tiltspeed}</tiltspeed>'
    + '</xml>\n'
    + '</MESSAGE_BODY>\n'
    + '</XML_TOPSEE>\n'
)

# Focus stop uses speed 0 (distinct from PTZ stop which uses speed 5)
FOCUS_STOP_XML = (
    XML_HEADER + '\n'
    + '<XML_TOPSEE>\n'
    + '<MESSAGE_HEADER Msg_type="PTZ_CONTROL_MESSAGE" Msg_code="PTZ_CMD" '
    + 'Msg_channel="0" Msg_flag="0" Sessionid="{sid}"  />\n'
    + '<MESSAGE_BODY>\n'
    + '<xml>\n'
    + '<cmd>stop</cmd><panspeed>0</panspeed><tiltspeed>0</tiltspeed>'
    + '</xml>\n'
    + '</MESSAGE_BODY>\n'
    + '</XML_TOPSEE>\n'
)

SET_PRESET_XML = (
    XML_HEADER
    + '<XML_ANJVISION>\n'
    + '<MESSAGE_HEADER Msg_type="PTZ_CONTROL_MESSAGE" Msg_code="PTZ_CMD" '
    + 'Msg_flag="0" Sessionid="{sid}"  />\n'
    + '<MESSAGE_BODY>\n'
    + '<xml>\n'
    + '<cmd>setpreset</cmd><preset>{preset}</preset><flag>1</flag></xml>\n\n'
    + '</MESSAGE_BODY>\n'
    + '</XML_ANJVISION>'
)

CALL_PRESET_XML = (
    XML_HEADER
    + '<XML_ANJVISION>\n'
    + '<MESSAGE_HEADER Msg_type="PTZ_CONTROL_MESSAGE" Msg_code="PTZ_CMD" '
    + 'Msg_flag="0" Sessionid="{sid}"  />\n'
    + '<MESSAGE_BODY>\n'
    + '<xml>\n'
    + '<cmd>callpreset</cmd><preset>{preset}</preset><flag>1</flag></xml>\n\n'
    + '</MESSAGE_BODY>\n'
    + '</XML_ANJVISION>'
)


TIMESYNC_XML = (
    XML_HEADER
    + '<XML_ANJVISION>\n'
    + '<MESSAGE_HEADER Msg_type="SYSTEM_CONTROL_MESSAGE" Msg_code="1005" '
    + 'Msg_flag="0" Sessionid="{sid}"  />\n'
    + '<MESSAGE_BODY>\n'
    + '<REQUEST_PARAM \r\nTime="{time}"\r\nTimeZone="{tz}"\r\n/>\r\n\n'
    + '</MESSAGE_BODY>\n'
    + '</XML_ANJVISION>'
)

CAPS_XML = (
    XML_HEADER
    + '<XML_ANJVISION>\n'
    + '<MESSAGE_HEADER Msg_type="SYSTEM_CONTROL_MESSAGE" Msg_code="1020" '
    + 'Msg_flag="0" Sessionid="{sid}"  />\n'
    + '<MESSAGE_BODY/>\n'
    + '</XML_ANJVISION>'
)

# ── Framing ───────────────────────────────────────────────────────────────────

def frame(xml: str) -> bytes:
    """Outbound frame: [MAGIC(4)] [LENGTH(4) incl. null] [XML] [NULL]."""
    body = xml.encode('latin-1') + b'\x00'
    return MAGIC + struct.pack('<I', len(body)) + body


def recv_all(sock: socket.socket, n: int, timeout: float = RECV_TIMEOUT) -> bytes:
    """Read exactly n bytes from socket."""
    sock.settimeout(timeout)
    data = b''
    while len(data) < n:
        chunk = sock.recv(n - len(data))
        if not chunk:
            raise ConnectionError("Connection closed by camera")
        data += chunk
    return data


def recv_response(sock: socket.socket, timeout: float = RECV_TIMEOUT) -> bytes:
    """Receive one camera response — handles both the MAGIC ACK and payload.

    Camera always sends two separate TCP packets per response:
      Packet A: MAGIC(4) — standalone ACK
      Packet B: LENGTH(4) + XML + NULL — response body, no MAGIC prefix

    Returns the XML bytes with NULL stripped.
    Raises socket.timeout if nothing arrives within timeout.
    """
    # Packet A: 4-byte MAGIC ACK
    ack = recv_all(sock, 4, timeout)
    if ack != MAGIC:
        raise ValueError(f"Expected MAGIC ACK, got: {ack.hex()}")

    # Packet B: [LENGTH(4)][XML+NULL]
    length_bytes = recv_all(sock, 4, timeout)
    length = struct.unpack('<I', length_bytes)[0]
    if length == 0:
        return b''
    payload = recv_all(sock, length, timeout)
    return payload.rstrip(b'\x00')


def drain_initial(sock: socket.socket, verbose: bool = False) -> list:
    """Drain alarm frames the camera may push immediately on connect.
    Each alarm uses the same two-packet format as normal responses.
    Uses a short timeout — returns immediately if camera sends nothing.
    """
    messages = []
    # Set a short overall timeout; camera sends nothing on most connects
    sock.settimeout(0.1)
    while True:
        try:
            ack = sock.recv(4)
            if not ack:
                break
            if ack != MAGIC:
                break  # unexpected — stop draining
            # Read the response body
            length_bytes = recv_all(sock, 4, 0.1)
            length = struct.unpack('<I', length_bytes)[0]
            if length == 0:
                continue
            payload = recv_all(sock, length, 0.5).rstrip(b'\x00')
            text = payload.decode('utf-8', errors='replace')
            messages.append(text)
            if verbose:
                print(f"[DRAIN] {text[:120]}")
        except socket.timeout:
            break
        except Exception:
            break
    return messages

# ── Preset helpers ────────────────────────────────────────────────────────────

def _parse_preset_response(response: str, expected_preset: int) -> dict:
    """
    Parse the camera's setpreset response body.

    Observed formats:
      "1^1^"    → preset=1, flag=1, slot=None  (slot was empty — newly created)
      "2^1^2^"  → preset=2, flag=1, slot=2     (slot existed — overwritten)

    The caret-delimited fields in MESSAGE_BODY appear to be:
      field[0] = preset number
      field[1] = flag (1=success)
      field[2] = slot/index (only present when overwriting an existing entry)
    """
    import re
    # Extract the body content between MESSAGE_BODY tags
    m = re.search(r'<MESSAGE_BODY[^>]*>(.*?)</MESSAGE_BODY>', response, re.DOTALL)
    body = m.group(1).strip() if m else ''

    if not body:
        return {'success': True, 'preset': expected_preset, 'flag': None, 'slot': None, 'raw': body}

    # Parse "N^flag^[slot^]" format
    parts = [p for p in body.split('^') if p.strip()]
    try:
        preset_echo = int(parts[0]) if len(parts) > 0 else None
        flag        = int(parts[1]) if len(parts) > 1 else None
        slot        = int(parts[2]) if len(parts) > 2 else None
        success     = (flag == 1)
    except (ValueError, IndexError):
        return {'success': False, 'preset': expected_preset, 'flag': None, 'slot': None, 'raw': body}

    return {
        'success':      success,
        'preset':       preset_echo,
        'flag':         flag,
        'slot':         slot,        # None = new preset created; N = overwrote existing slot N
        'raw':          body,
    }


# ── Session ───────────────────────────────────────────────────────────────────

class AnjVisionSession:
    def __init__(self, ip: str, port: int = PORT, user: str = 'admin',
                 password: str = '123456', verbose: bool = False):
        self.ip       = ip
        self.port     = port
        self.user     = user
        self.password = password
        self.verbose  = verbose
        self.sock     = None
        self.sessionid = ''
        self._hb_thread = None
        self._hb_stop   = threading.Event()

    def connect(self) -> str:
        """Connect, drain initial camera frames, login, return sessionid."""
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.sock.connect((self.ip, self.port))
        print(f"[+] Connected to {self.ip}:{self.port}")

        # Step 1: Drain any alarm frames the camera pushes before login
        drained = drain_initial(self.sock, verbose=self.verbose)
        print(f"[+] Drained {len(drained)} initial camera frame(s)")

        # Step 2: Send login frame, receive response
        login_xml = LOGIN_XML.format(user=self.user, password=self.password)
        self.sock.sendall(frame(login_xml))
        if self.verbose:
            print(f"[TX] LOGIN\n{login_xml}")

        t0 = time.monotonic()
        raw = recv_response(self.sock, timeout=RECV_TIMEOUT)
        latency_ms = (time.monotonic() - t0) * 1000
        response = raw.decode('utf-8', errors='replace')

        if self.verbose:
            print(f"[RX] LOGIN RESPONSE ({latency_ms:.1f}ms)\n{response}")

        import re as _re
        m = _re.search(r'Sessionid="([^"]+)"', response)
        if not m:
            raise RuntimeError(f"Login failed — no Sessionid in response:\n{response}")

        self.sessionid = m.group(1)
        group_m = _re.search(r'Group="([^"]+)"', response)
        group = group_m.group(1) if group_m else 'unknown'
        print(f"[+] Logged in as '{group}' — Sessionid: {self.sessionid} ({latency_ms:.1f}ms)")

        # Step 3: Post-login setup
        self._post_login_setup()

        # Step 4: Start heartbeat thread
        self._start_heartbeat()

        return self.sessionid

    def _post_login_setup(self):
        """Post-login query sequence (pcap-verified): 1020, 1005, 1012, 1020, 1019, 1095."""
        sid = self.sessionid
        now = datetime.now()
        time_str = now.strftime("%Y%m%d %H:%M:%S")

        VERSION_XML = (XML_HEADER + '<XML_ANJVISION>\n'
            + '<MESSAGE_HEADER Msg_type="SYSTEM_CONTROL_MESSAGE" Msg_code="1012" '
            + 'Msg_flag="0" Sessionid="{sid}"  />\n'
            + '<MESSAGE_BODY>\nRESPONSE_PARAM\n</MESSAGE_BODY>\n</XML_ANJVISION>')
        SERIAL_XML = (XML_HEADER + '<XML_ANJVISION>\n'
            + '<MESSAGE_HEADER Msg_type="SYSTEM_CONTROL_MESSAGE" Msg_code="1019" '
            + 'Msg_flag="0" Sessionid="{sid}"  />\n'
            + '<MESSAGE_BODY>\nRESPONSE_PARAM\n</MESSAGE_BODY>\n</XML_ANJVISION>')
        FW_XML = (XML_HEADER + '<XML_ANJVISION>\n'
            + '<MESSAGE_HEADER Msg_type="SYSTEM_CONTROL_MESSAGE" Msg_code="1095" '
            + 'Msg_flag="0" Sessionid="{sid}"  />\n'
            + '<MESSAGE_BODY>\nRESPONSE_PARAM\n</MESSAGE_BODY>\n</XML_ANJVISION>')

        self._send_recv(CAPS_XML.format(sid=sid),                          label="CAPS(1020)")
        self._send_recv(TIMESYNC_XML.format(sid=sid, time=time_str, tz=0), label="TIMESYNC(1005)")
        self._send_recv(VERSION_XML.format(sid=sid),                       label="VERSION(1012)")
        self._send_recv(CAPS_XML.format(sid=sid),                          label="CAPS(1020) #2")
        self._send_recv(SERIAL_XML.format(sid=sid),                        label="SERIAL(1019)")
        self._send_recv(FW_XML.format(sid=sid),                            label="FW(1095)")

    def _send_recv(self, xml: str, label: str = '') -> str:
        """Send a framed message and receive the response. Returns response XML string."""
        self.sock.sendall(frame(xml))
        if self.verbose:
            print(f"[TX] {label}\n{xml}")

        t0 = time.monotonic()
        try:
            resp = recv_response(self.sock, timeout=RECV_TIMEOUT)
        except socket.timeout:
            return ''
        latency_ms = (time.monotonic() - t0) * 1000

        text = resp.decode('utf-8', errors='replace') if resp else ''
        if self.verbose and text:
            print(f"[RX] {label} ({latency_ms:.1f}ms)\n{text}")
        elif label:
            print(f"[+] {label} OK ({latency_ms:.1f}ms)")
        return text

    def ptz(self, cmd: str, panspeed: int = 5, tiltspeed: int = 5) -> float:
        """Send a PTZ command. Returns roundtrip latency in ms."""
        if not self.sessionid:
            raise RuntimeError("Not connected — call connect() first")

        xml = PTZ_XML.format(sid=self.sessionid, cmd=cmd,
                             panspeed=panspeed, tiltspeed=tiltspeed)
        self.sock.sendall(frame(xml))
        if self.verbose:
            print(f"[TX] PTZ {cmd} speed={panspeed}")

        t0 = time.monotonic()
        try:
            resp_raw = recv_response(self.sock, timeout=1.0)
        except socket.timeout:
            resp_raw = b''

        latency_ms = (time.monotonic() - t0) * 1000
        if self.verbose and resp_raw:
            print(f"[RX] PTZ {cmd} ({latency_ms:.1f}ms)\n"
                  f"{resp_raw.decode('utf-8', errors='replace')}")
        return latency_ms

    def ptz_move(self, direction: str, duration_sec: float = 0.5,
                 panspeed: int = 5, tiltspeed: int = 5):
        """Move in direction for duration_sec then stop."""
        cmd = PTZ_COMMANDS.get(direction)
        if not cmd:
            raise ValueError(f"Unknown direction '{direction}'. Valid: {list(PTZ_COMMANDS)}")

        print(f"[PTZ] {direction} for {duration_sec}s at speed {panspeed}")
        lat = self.ptz(cmd, panspeed, tiltspeed)
        print(f"      Move latency: {lat:.1f}ms")

        time.sleep(duration_sec)

        lat = self.ptz('stop', panspeed, tiltspeed)
        print(f"      Stop latency: {lat:.1f}ms")

    def _heartbeat(self):
        """Background thread — sends heartbeat every HEARTBEAT_SEC seconds."""
        while not self._hb_stop.wait(HEARTBEAT_SEC):
            try:
                xml = HEARTBEAT_XML.format(sid=self.sessionid)
                self.sock.sendall(frame(xml))
                recv_response(self.sock, timeout=2.0)
                if self.verbose:
                    print("[HB] Heartbeat OK")
            except Exception as e:
                if self.verbose:
                    print(f"[HB] Heartbeat error: {e}")
                break

    def _start_heartbeat(self):
        self._hb_stop.clear()
        self._hb_thread = threading.Thread(target=self._heartbeat, daemon=True)
        self._hb_thread.start()

    def focus(self, direction: str, speed: int = 5) -> float:
        """
        Send a manual focus command. Returns roundtrip latency in ms.

        direction: 'focusfar'  — focus out (FocusFarAutoOff)
                   'focusnear' — focus in  (FocusNearAutoOff)
                   'autofocus' — trigger one-shot autofocus via zoomtele
                   'stop'      — stop focus movement (speed=0)

        Focus commands use XML_TOPSEE root with Msg_channel="0", unlike PTZ
        commands which use XML_ANJVISION. The stop command also uses speed 0.
        """
        if not self.sessionid:
            raise RuntimeError("Not connected — call connect() first")

        if direction == 'stop':
            xml = FOCUS_STOP_XML.format(sid=self.sessionid)
        else:
            cmd = FOCUS_COMMANDS.get(direction)
            if not cmd:
                raise ValueError(
                    f"Unknown focus direction '{direction}'. "
                    f"Valid: {list(FOCUS_COMMANDS)} + 'stop'"
                )
            xml = FOCUS_XML.format(sid=self.sessionid, cmd=cmd,
                                   panspeed=speed, tiltspeed=speed)

        self.sock.sendall(frame(xml))
        t0 = time.monotonic()
        if self.verbose:
            print(f"[TX] FOCUS {direction}\n{xml}")

        try:
            resp_raw = recv_response(self.sock, timeout=1.0)
        except socket.timeout:
            resp_raw = b''

        latency_ms = (time.monotonic() - t0) * 1000

        if self.verbose and resp_raw:
            print(f"[RX] FOCUS {direction} ({latency_ms:.1f}ms)\n"
                  f"{resp_raw.decode('utf-8', errors='replace')}")

        return latency_ms

    def focus_move(self, direction: str, duration_sec: float = 0.5, speed: int = 5):
        """Move focus in direction for duration_sec then send focus stop."""
        if direction not in FOCUS_COMMANDS and direction != 'autofocus':
            raise ValueError(f"Unknown focus direction '{direction}'")

        if direction == 'autofocus':
            # Auto-focus is a one-shot — just fire it, no stop needed
            lat = self.focus('autofocus', speed)
            print(f"[FOCUS] autofocus triggered ({lat:.1f}ms)")
            return

        print(f"[FOCUS] {direction} for {duration_sec}s at speed {speed}")
        lat = self.focus(direction, speed)
        print(f"        Move latency: {lat:.1f}ms")
        time.sleep(duration_sec)
        lat = self.focus('stop')
        print(f"        Stop latency: {lat:.1f}ms")

    def set_preset(self, preset: int) -> dict:
        """
        Save the camera's current PTZ position as preset N.
        Returns a dict with 'preset', 'flag', 'slot' parsed from the camera response.

        Response body format: "N^flag^" (new) or "N^flag^slot^" (overwrite)
          N    = preset number echoed back
          flag = 1 (success)
          slot = preset slot index (present when overwriting an existing preset)
        """
        if not self.sessionid:
            raise RuntimeError("Not connected — call connect() first")

        xml = SET_PRESET_XML.format(sid=self.sessionid, preset=preset)
        self.sock.sendall(frame(xml))
        t0 = time.monotonic()
        resp_raw = recv_response(self.sock, timeout=2.0)
        latency_ms = (time.monotonic() - t0) * 1000

        resp = resp_raw.decode('utf-8', errors='replace') if resp_raw else ''
        result = _parse_preset_response(resp, preset)
        result['latency_ms'] = latency_ms

        if result['success']:
            status = 'overwritten' if result.get('slot') else 'created'
            print(f"[PRESET] Set preset {preset} — {status} ({latency_ms:.1f}ms)")
        else:
            print(f"[PRESET] Set preset {preset} — unexpected response: {resp!r}")

        return result

    def call_preset(self, preset: int) -> float:
        """
        Recall/go-to preset N. Camera moves to the saved position.
        Returns roundtrip latency in ms.
        """
        if not self.sessionid:
            raise RuntimeError("Not connected — call connect() first")

        xml = CALL_PRESET_XML.format(sid=self.sessionid, preset=preset)
        self.sock.sendall(frame(xml))
        t0 = time.monotonic()

        resp_raw = recv_response(self.sock, timeout=2.0)
        latency_ms = (time.monotonic() - t0) * 1000

        if self.verbose:
            resp = resp_raw.decode('utf-8', errors='replace') if resp_raw else ''
            print(f"[RX] CALL PRESET {preset} ({latency_ms:.1f}ms)\n{resp}")

        print(f"[PRESET] Called preset {preset} ({latency_ms:.1f}ms)")
        return latency_ms

    def list_presets(self, max_preset: int = 32) -> list:
        """
        Probe which preset slots are populated by calling setpreset on each index
        and reading the response.

        The camera response distinguishes:
          "N^1^"    → slot was EMPTY (we just created it — immediately delete it)
          "N^1^N^"  → slot already had a preset (we just overwrote it — this is a populated slot)

        NOTE: This is a destructive probe for empty slots — it briefly sets then the
        set operation on an empty slot creates an unwanted preset. Use with care, or
        only call on slots you intend to populate anyway.

        A safer (non-destructive) alternative would be to try callpreset and check
        whether the camera moves — but we have no position feedback on this protocol.

        Returns a list of preset indices (1-based) that are populated.
        """
        print(f"[PRESET] Scanning presets 1–{max_preset}...")
        populated = []

        for n in range(1, max_preset + 1):
            xml = SET_PRESET_XML.format(sid=self.sessionid, preset=n)
            self.sock.sendall(frame(xml))
            try:
                resp_raw = recv_response(self.sock, timeout=1.5)
            except socket.timeout:
                continue

            resp = resp_raw.decode('utf-8', errors='replace') if resp_raw else ''
            result = _parse_preset_response(resp, n)

            if result.get('slot') is not None:
                # "N^1^N^" — slot existed before our probe
                populated.append(n)
                print(f"  [{n:3d}] ✓ preset exists (overwritten in place)")
            else:
                # "N^1^" — slot was empty, we just created a junk preset
                # Best we can do: note it and warn the user
                print(f"  [{n:3d}]   (empty — probe created unwanted preset, "
                      f"consider calling setpreset again to re-save)")

        print(f"[PRESET] Found {len(populated)} populated preset(s): {populated}")
        return populated

    def disconnect(self):
        """Stop heartbeat and close socket."""
        self._hb_stop.set()
        if self.sock:
            try:
                self.sock.close()
            except Exception:
                pass
        print("[+] Disconnected")

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.disconnect()


# ── Interactive shell ─────────────────────────────────────────────────────────

INTERACTIVE_HELP = """
Commands:
  up / down / left / right        Pan/tilt (default 0.5s, speed 5)
  zoomin / zoomout                Zoom
  stop                            Stop PTZ movement immediately
  move <dir> <secs> [speed]       Move for duration  e.g. 'move up 2 8'
  speed <1-10>                    Set default speed

  focusfar [secs] [speed]         Manual focus out (far)  e.g. 'focusfar 1 5'
  focusnear [secs] [speed]        Manual focus in  (near)
  autofocus                       Trigger one-shot autofocus (via zoomtele)
  focusstop                       Stop focus movement

  setpreset <N>                   Save current position as preset N (1-based)
  callpreset <N>                  Go to preset N
  listpresets [max]               Scan and list populated presets (default max=32)
                                  WARNING: destructive probe — see docstring

  quit / exit / q                 Disconnect and exit

Directions: up, down, left, right, zoomin, zoomout
            upleft, upright, downleft, downright
"""

def interactive_shell(session: AnjVisionSession):
    print(INTERACTIVE_HELP)
    default_speed = 5

    while True:
        try:
            line = input("PTZ> ").strip().lower()
        except (EOFError, KeyboardInterrupt):
            print()
            break

        if not line:
            continue

        parts = line.split()
        cmd   = parts[0]

        if cmd in ('quit', 'exit', 'q'):
            break

        elif cmd in ('focusfar', 'focusnear'):
            secs  = float(parts[1]) if len(parts) > 1 else 0.5
            speed = int(parts[2])   if len(parts) > 2 else default_speed
            session.focus_move(cmd, duration_sec=secs, speed=speed)

        elif cmd == 'autofocus':
            session.focus_move('autofocus', speed=default_speed)

        elif cmd == 'focusstop':
            lat = session.focus('stop')
            print(f"Focus stop sent ({lat:.1f}ms)")

        elif cmd == 'setpreset':
            if len(parts) < 2:
                print("Usage: setpreset <N>")
                continue
            try:
                session.set_preset(int(parts[1]))
            except ValueError as e:
                print(f"Error: {e}")

        elif cmd == 'callpreset':
            if len(parts) < 2:
                print("Usage: callpreset <N>")
                continue
            try:
                session.call_preset(int(parts[1]))
            except ValueError as e:
                print(f"Error: {e}")

        elif cmd == 'listpresets':
            max_n = int(parts[1]) if len(parts) > 1 else 32
            session.list_presets(max_preset=max_n)

        elif cmd == 'stop':
            lat = session.ptz('stop', default_speed, default_speed)
            print(f"Stop sent ({lat:.1f}ms)")

        elif cmd in PTZ_COMMANDS:
            session.ptz_move(cmd, duration_sec=0.5, panspeed=default_speed, tiltspeed=default_speed)

        elif cmd == 'move':
            if len(parts) < 3:
                print("Usage: move <direction> <seconds> [speed]")
                continue
            direction = parts[1]
            try:
                secs  = float(parts[2])
                speed = int(parts[3]) if len(parts) > 3 else default_speed
                session.ptz_move(direction, duration_sec=secs, panspeed=speed, tiltspeed=speed)
            except ValueError as e:
                print(f"Error: {e}")

        elif cmd == 'speed':
            if len(parts) < 2:
                print(f"Current speed: {default_speed}")
            else:
                default_speed = max(1, min(10, int(parts[1])))
                print(f"Speed set to {default_speed}")

        elif cmd == 'help':
            print(INTERACTIVE_HELP)

        else:
            print(f"Unknown command: '{cmd}'. Type 'help' for commands.")


# ── CLI ───────────────────────────────────────────────────────────────────────

def main():
    parser = argparse.ArgumentParser(
        description='AnjVision NetSDK PTZ client for MC800S5 cameras (port 8091)'
    )
    parser.add_argument('--ip',       default='192.168.1.144', help='Camera IP')
    parser.add_argument('--port',     default=PORT, type=int,  help='Port (default 8091)')
    parser.add_argument('--user',     default='admin',         help='Username')
    parser.add_argument('--password', default='123456',        help='Password')
    parser.add_argument('--verbose',  action='store_true',     help='Print all XML traffic')
    parser.add_argument('--interactive', action='store_true',  help='Interactive PTZ shell')
    parser.add_argument('--cmd',      choices=list(PTZ_COMMANDS), help='Single PTZ command')
    parser.add_argument('--duration', default=0.5, type=float, help='Duration in seconds for --cmd')
    parser.add_argument('--speed',    default=5,   type=int,   help='PTZ speed 1-10')
    parser.add_argument('--focus',      choices=['focusfar','focusnear','autofocus','stop'],
                                        help='Focus command')
    parser.add_argument('--set-preset',   type=int, metavar='N', help='Save current position as preset N')
    parser.add_argument('--call-preset',  type=int, metavar='N', help='Go to preset N')
    parser.add_argument('--list-presets', action='store_true',   help='Scan and list populated presets (WARNING: destructive probe)')
    parser.add_argument('--max-preset',   type=int, default=32,  help='Max preset index to scan (default 32)')
    parser.add_argument('--latency-test', action='store_true',   help='Run 10-shot PTZ stop latency benchmark')

    args = parser.parse_args()

    with AnjVisionSession(args.ip, args.port, args.user, args.password, args.verbose) as session:
        session.connect()

        if args.latency_test:
            print("\n[*] Latency test: 10 x stop commands")
            latencies = []
            for i in range(10):
                lat = session.ptz('stop')
                latencies.append(lat)
                print(f"  [{i+1:2d}] {lat:.1f}ms")
                time.sleep(0.1)
            avg = sum(latencies) / len(latencies)
            mn  = min(latencies)
            mx  = max(latencies)
            print(f"\n  Min: {mn:.1f}ms  Avg: {avg:.1f}ms  Max: {mx:.1f}ms")

        elif args.focus:
            if args.focus == 'autofocus':
                session.focus_move('autofocus', speed=args.speed)
            elif args.focus == 'stop':
                session.focus('stop')
            else:
                session.focus_move(args.focus, duration_sec=args.duration, speed=args.speed)

        elif args.set_preset is not None:
            session.set_preset(args.set_preset)

        elif args.call_preset is not None:
            session.call_preset(args.call_preset)

        elif args.list_presets:
            populated = session.list_presets(max_preset=args.max_preset)
            if populated:
                print(f"\nPopulated presets: {populated}")
            else:
                print("\nNo populated presets found.")

        elif args.cmd:
            session.ptz_move(args.cmd, duration_sec=args.duration,
                             panspeed=args.speed, tiltspeed=args.speed)

        elif args.interactive:
            interactive_shell(session)

        else:
            print("\nNo command given. Try --interactive, --cmd <dir>, or --latency-test")
            print("Example: python3 anjvision_ptz.py --ip 192.168.1.144 --cmd up --duration 1")


if __name__ == '__main__':
    main()

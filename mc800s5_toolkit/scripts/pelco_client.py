#!/usr/bin/env python3
"""
MC800S5 PTZ Client
==================
Interactive UDP controller for pelcosrv running on the camera.
Probes liveness first, then provides keyboard PTZ control.

Usage:
  python3 pelco_client.py [--ip 192.168.1.144] [--port 30000] [--speed 25]
  python3 pelco_client.py --ip 192.168.1.144 --cmd probe
  python3 pelco_client.py --ip 192.168.1.144 --cmd up --duration 1.5
"""

import socket
import time
import argparse
import sys
import os

# ── PELCO-D frame builder ─────────────────────────────────────────────────────

CAMERA_ADDR = 0x01

def pelco(cmd1=0, cmd2=0, pan=0, tilt=0):
    ck = (CAMERA_ADDR + cmd1 + cmd2 + pan + tilt) & 0xFF
    return bytes([0xFF, CAMERA_ADDR, cmd1, cmd2, pan, tilt, ck])

def make_frames(speed):
    s = max(1, min(63, speed))
    return {
        # Pan / tilt  (CMD1=0, CMD2 carries direction)
        'up':           pelco(cmd2=0x08, tilt=s),
        'down':         pelco(cmd2=0x10, tilt=s),
        'left':         pelco(cmd2=0x04, pan=s),
        'right':        pelco(cmd2=0x02, pan=s),
        'upleft':       pelco(cmd2=0x06, pan=s, tilt=s),
        'upright':      pelco(cmd2=0x0A, pan=s, tilt=s),
        'downleft':     pelco(cmd2=0x14, pan=s, tilt=s),
        'downright':    pelco(cmd2=0x12, pan=s, tilt=s),
        # Zoom  (speed in both pan+tilt fields — confirmed from live capture)
        'zoomin':       pelco(cmd2=0x20, pan=s, tilt=s),
        'zoomout':      pelco(cmd2=0x40, pan=s, tilt=s),
        # Stop everything
        'stop':         pelco(),
        # Autofocus workaround: one tiny zoom-in step triggers ISP AF
        'autofocus':    pelco(cmd2=0x20, pan=3, tilt=3),
    }

def preset_goto(n):  return pelco(cmd2=0x07, tilt=n)
def preset_set(n):   return pelco(cmd2=0x03, tilt=n)
def preset_clear(n): return pelco(cmd2=0x05, tilt=n)

# ── UDP client ────────────────────────────────────────────────────────────────

class PelcoClient:
    def __init__(self, ip, port):
        self.ip   = ip
        self.port = port
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.settimeout(1.0)

    def probe(self):
        for _ in range(3):
            try:
                self.sock.sendto(b'HELLO', (self.ip, self.port))
                data, _ = self.sock.recvfrom(32)
                if data == b'PELCOSRV':
                    return True
            except socket.timeout:
                pass
        return False

    def send(self, frame):
        self.sock.sendto(frame, (self.ip, self.port))

    def close(self):
        self.sock.close()

# ── terminal ──────────────────────────────────────────────────────────────────

try:
    import tty, termios
    HAS_TERMIOS = True
except ImportError:
    HAS_TERMIOS = False

def getch():
    fd = sys.stdin.fileno()
    old = termios.tcgetattr(fd)
    try:
        tty.setraw(fd)
        ch = sys.stdin.read(1)
        if ch == '\x1b':
            try:
                b = sys.stdin.read(2)
                return '\x1b' + b
            except Exception:
                return ch
        return ch
    finally:
        termios.tcsetattr(fd, termios.TCSADRAIN, old)

ARROWS = {
    '\x1b[A': 'up',
    '\x1b[B': 'down',
    '\x1b[C': 'right',
    '\x1b[D': 'left',
}

# ── interactive ───────────────────────────────────────────────────────────────

HELP = """
  ┌──────────────────────────────────────────────────────┐
  │  PAN / TILT                        ZOOM              │
  │  Arrow keys  or  W A S D           I  zoom in        │
  │  E  up-right     R  up-left        O  zoom out       │
  │  C  down-right   V  down-left      T  autofocus      │
  │                                                      │
  │  Space  stop          PRESETS                        │
  │  +/-    speed         1-9  goto   P+digit  save      │
  │  ESC    quit          X+digit  clear                 │
  └──────────────────────────────────────────────────────┘
"""

def interactive(client, speed):
    frames   = make_frames(speed)
    last_cmd = 'ready'

    def status():
        bar = '█' * (speed * 20 // 63) + '░' * (20 - speed * 20 // 63)
        print(f"\r  {client.ip}:{client.port}  speed {speed:2d}/63 [{bar}]  {last_cmd:<22}",
              end='', flush=True)

    os.system('clear')
    print(f"\n  MC800S5 PTZ  —  {client.ip}:{client.port}")
    print(HELP)
    status()

    while True:
        try:
            ch = getch()
        except KeyboardInterrupt:
            break

        frames = make_frames(speed)
        direction = None

        # ── quit ──────────────────────────────────────────────────────────────
        if ch in ('\x1b', '\x03'):
            break

        # ── stop ──────────────────────────────────────────────────────────────
        if ch == ' ':
            client.send(frames['stop'])
            last_cmd = 'STOP'
            status(); continue

        # ── speed ─────────────────────────────────────────────────────────────
        if ch in ('+', '='):
            speed = min(63, speed + 5)
            last_cmd = f'speed → {speed}'
            status(); continue
        if ch == '-':
            speed = max(1, speed - 5)
            last_cmd = f'speed → {speed}'
            status(); continue

        # ── presets ───────────────────────────────────────────────────────────
        if ch in '123456789':
            client.send(preset_goto(int(ch)))
            last_cmd = f'→ preset {ch}'
            status(); continue

        if ch == 'p':
            status()
            print(f"\r  save preset [1-9]: ", end='', flush=True)
            n = getch()
            if n in '123456789':
                client.send(preset_set(int(n)))
                last_cmd = f'saved preset {n}'
            else:
                last_cmd = 'cancelled'
            status(); continue

        if ch == 'x':
            status()
            print(f"\r  clear preset [1-9]: ", end='', flush=True)
            n = getch()
            if n in '123456789':
                client.send(preset_clear(int(n)))
                last_cmd = f'cleared preset {n}'
            else:
                last_cmd = 'cancelled'
            status(); continue

        # ── movement ──────────────────────────────────────────────────────────
        if ch in ARROWS:               direction = ARROWS[ch]
        elif ch == 'w':                direction = 'up'
        elif ch == 's':                direction = 'down'
        elif ch == 'a':                direction = 'left'
        elif ch == 'd':                direction = 'right'
        elif ch == 'e':                direction = 'upright'
        elif ch == 'r':                direction = 'upleft'
        elif ch == 'c':                direction = 'downright'
        elif ch == 'v':                direction = 'downleft'
        # ── zoom ──────────────────────────────────────────────────────────────
        elif ch == 'i':                direction = 'zoomin'
        elif ch == 'o':                direction = 'zoomout'
        # ── autofocus workaround (tiny zoom step triggers ISP AF) ─────────────
        elif ch == 't':
            frames2 = make_frames(speed)
            client.send(frames2['autofocus'])
            time.sleep(0.08)
            client.send(frames2['stop'])
            last_cmd = '▶ autofocus (zoom-trigger)'
            status()
            continue
        # ── focus ─────────────────────────────────────────────────────────────
        elif ch == 'f':                direction = 'focusfar'
        elif ch == 'n':                direction = 'focusnear'
        # ── iris ──────────────────────────────────────────────────────────────


        if direction:
            client.send(frames[direction])
            last_cmd = f'▶ {direction}'
            status()

    print()
    client.send(frames['stop'])
    print("  Stopped. Bye.")

# ── one-shot ──────────────────────────────────────────────────────────────────

def one_shot(client, cmd, speed, duration):
    frames = make_frames(speed)
    cmd = cmd.lower()

    if cmd == 'probe':
        ok = client.probe()
        print('RUNNING' if ok else 'NOT RUNNING')
        return 0 if ok else 1

    if cmd.startswith('preset-goto-'):
        client.send(preset_goto(int(cmd.split('-')[-1])))
        return 0
    if cmd.startswith('preset-set-'):
        client.send(preset_set(int(cmd.split('-')[-1])))
        return 0

    if cmd not in frames:
        print(f"Unknown command '{cmd}'.")
        print(f"Valid: {', '.join(sorted(frames))} probe preset-goto-N preset-set-N")
        return 1

    client.send(frames[cmd])
    print(f'Sent: {cmd} (speed={speed})')
    if duration > 0 and cmd != 'stop':
        time.sleep(duration)
        client.send(frames['stop'])
        print('Sent: stop')
    return 0

# ── main ──────────────────────────────────────────────────────────────────────

def main():
    ap = argparse.ArgumentParser(
        description='MC800S5 PTZ client',
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""
examples:
  python3 pelco_client.py --ip 192.168.1.144          # interactive
  python3 pelco_client.py --ip 192.168.1.144 --cmd probe
  python3 pelco_client.py --ip 192.168.1.144 --cmd up --duration 2 --speed 30
  python3 pelco_client.py --ip 192.168.1.144 --cmd focusfar --duration 1
  python3 pelco_client.py --ip 192.168.1.144 --cmd preset-goto-2
        """)
    ap.add_argument('--ip',       default='192.168.1.144')
    ap.add_argument('--port',     default=30000, type=int)
    ap.add_argument('--speed',    default=25,    type=int, help='1-63, default 25')
    ap.add_argument('--cmd',      default=None)
    ap.add_argument('--duration', default=0.0,   type=float)
    ap.add_argument('--no-probe', action='store_true')
    args = ap.parse_args()

    client = PelcoClient(args.ip, args.port)

    if not args.no_probe and args.cmd != 'probe':
        sys.stdout.write(f'  Probing {args.ip}:{args.port} ... ')
        sys.stdout.flush()
        if client.probe():
            print('OK')
        else:
            print('NO RESPONSE')
            print(f'  Start pelcosrv on the camera:  /tmp/pelcosrv &')
            client.close()
            return 1

    if args.cmd:
        rc = one_shot(client, args.cmd, args.speed, args.duration)
        client.close()
        return rc

    if not HAS_TERMIOS or not sys.stdin.isatty():
        print("Interactive mode needs a Unix terminal. Use --cmd for scripted control.")
        client.close()
        return 1

    try:
        interactive(client, args.speed)
    finally:
        client.send(make_frames(args.speed)['stop'])
        client.close()

    return 0

if __name__ == '__main__':
    sys.exit(main())

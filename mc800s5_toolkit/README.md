# MC800S5 / JM800S5 Camera — Reverse Engineering & Control Toolkit

## Overview

This toolkit is the result of a full reverse engineering effort on the
AnjVision MC800S5 / JM800S5 PTZ IP camera. It provides low-latency PTZ
control, persistent boot hooks, audio silencing, and a squashfs
modification pipeline for permanent changes.

**Hardware:** Sigmastar ARM Cortex-A7 (armv7l hard-float), Linux 5.10.61,
uClibc, SPI NOR flash.

**Default credentials:** `admin` / `123456`  
**Default IP:** `192.168.1.144`  
**Telnet:** enabled by `touch /mnt/nand/console.flag` then reboot

---

## Repository Contents

```
README.md                  This file
RESEARCH.md                Full reverse engineering findings
tools/
  pelcosrv.c               UDP→serial PELCO-D bridge (runs on camera)
  inject.c                 Generic LD_PRELOAD injector
  silent.c                 Audio silencing LD_PRELOAD shim
  wtrace3.c                Single-thread syscall tracer
  wtrace4.c                Single-thread syscall + ioctl tracer
  wtrace5.c                Multi-thread syscall tracer
  writelog2.c              LD_PRELOAD write() interceptor
binaries/
  pelcosrv                 ARM hard-float static binary
  inject                   ARM hard-float static binary
  silent.so                ARM hard-float shared library
  wtrace3                  ARM hard-float static binary
  wtrace4                  ARM hard-float static binary
  wtrace5                  ARM hard-float static binary
  writelog2.so             ARM hard-float shared library
scripts/
  pelco_client.py          Interactive PTZ client (runs on PC)
  squashfs_modify.sh       Extract → modify → repack squashfs pipeline
  apply_changes.sh         Apply standard camera modifications to workdir
camera/
  startup.sh               Example /mnt/nand/startup.sh for the camera
```

---

## Quick Start

### 1. Enable telnet (one time)

```bash
# Via the NFS exploit or web CGI injection:
touch /mnt/nand/console.flag
reboot
# telnet 192.168.1.144  (no password)
```

### 2. Transfer tools to camera

```bash
# Mount NFS on camera (already configured via config.xml exploit)
# Tools appear at /tmp/network/
cp pelcosrv inject silent.so /tmp/network/
```

### 3. Set up persistent startup

```bash
# On camera:
cp /tmp/network/pelcosrv /opt/ch/pelcosrv   # OR /mnt/nand/pelcosrv
cat > /mnt/nand/startup.sh << 'END'
#!/bin/sh
# Silence audio prompts
mkdir -p /tmp/silence
mount --bind /tmp/silence /opt/ch/audioprompt

# PTZ UDP bridge
/opt/ch/pelcosrv -p 30000 -d /dev/ttyS2 &
END
chmod +x /mnt/nand/startup.sh
```

### 4. Control the camera

```bash
# From PC:
python3 pelco_client.py --ip 192.168.1.144

# Or probe + one-shot:
python3 pelco_client.py --ip 192.168.1.144 --cmd probe
python3 pelco_client.py --ip 192.168.1.144 --cmd up --duration 1.5
```

---

## Architecture

```
┌─────────────────────────────────────────────────────┐
│                      PC                             │
│                                                     │
│  pelco_client.py ──UDP:30000──────────────────────► │
│  anjvision_ptz.py ──TCP:8091──────────────────────► │
└─────────────────────────────────────────────────────┘
                            │
                     Network (Ethernet)
                            │
┌─────────────────────────────────────────────────────┐
│                   Camera (192.168.1.144)             │
│                                                     │
│  pelcosrv (UDP:30000)                               │
│    └─► write() → /dev/ttyS2 (9600 baud, PELCO-D)   │
│              └─► Motor board MCU                    │
│                    └─► Pan / Tilt / Zoom motors     │
│                                                     │
│  comm_server (TCP:8091, AnjVision XML)              │
│    └─► ttyS2 fd 6 → same motor board               │
│    └─► IPC → media_server → MI ISP → Focus/AF lens  │
│                                                     │
│  /mnt/nand/startup.sh  (runs on every boot)         │
│    └─► bind-mount silence over /opt/ch/audioprompt  │
│    └─► launch pelcosrv                              │
└─────────────────────────────────────────────────────┘
```

---

## PTZ Control — Two Paths

### Path A: UDP PELCO-D via pelcosrv (recommended)

Low-latency, standard protocol, works with any PELCO-D controller.

- **Pan/tilt/zoom/presets** — fully supported
- **Focus near/far/autofocus** — NOT available (handled by MI ISP, not serial)
- **Latency** — ~1ms (UDP, no session overhead)

### Path B: AnjVision XML via port 8091

The camera's native protocol. Required for focus and autofocus.

- **All PTZ + focus near/far + autofocus** — supported
- **Latency** — ~4ms (TCP, persistent session with heartbeat)
- Use `anjvision_ptz.py` — see `scripts/` directory

---

## Boot Persistence

The camera uses `procman` as a watchdog. There is no user script hook
in `/mnt/nand` by default. Two persistence strategies:

### Strategy A: /mnt/nand/startup.sh hook (no reflash)

The NFS exploit or config.xml mount trick allows executing a startup
script. Add your commands to `/mnt/nand/startup.sh` — this persists
across reboots on the writable jffs2 partition.

The `startup.sh` hook in `rcS.default` (added via squashfs modification)
sources this file on every boot.

### Strategy B: squashfs modification (permanent)

Modify `rcS.default` in the squashfs to add the startup hook. This
is a one-time operation that makes the hook permanent regardless of
config changes.

See `squashfs_modify.sh` for the full pipeline.

---

## Audio Silencing

The camera plays MP3 prompts (startup, network connected, etc.) from
`/opt/ch/audioprompt/`. The simplest silence method:

```bash
mkdir -p /tmp/silence
mount --bind /tmp/silence /opt/ch/audioprompt
```

This bind-mounts an empty directory over the audio files. The audio
player finds no files and plays nothing. The microphone (MI_AI path)
is completely unaffected.

Add to `/mnt/nand/startup.sh` for persistence. The `mkdir` is needed
on every boot because `/tmp` is tmpfs.

---

## Flash Safety

- **Flash type:** SPI NOR (erasesize=0x1000 = 4KB)
- **Write tool:** `flashcp -v` (NOT nandwrite — that's for NAND)
- **Reboot:** use `echo b > /proc/sysrq-trigger` (not `reboot` — busybox
  reboot fails after squashfs erase due to EIO on shutdown scripts)
- **No rootfs verification:** uboot reads only the kernel (mtd1) into RAM;
  rootfs (mtd2) is mounted by the kernel directly — no hash/signature check

```bash
# Enable sysrq first (while squashfs is intact)
echo 1 > /proc/sys/kernel/sysrq

# Flash and reboot in one safe chain
flash_eraseall /dev/mtd2 \
  && flashcp -v /tmp/network/new.sqsh /dev/mtd2 \
  && echo b > /proc/sysrq-trigger
```

**MTD layout:**

| Partition | Offset | Size | Type | Contents |
|-----------|--------|------|------|----------|
| mtd0 | 0x000000 | 192KB | NOR | U-Boot + IPL |
| mtd1 | 0x030000 | 2MB | NOR | Kernel |
| mtd2 | 0x230000 | 13MB | NOR | Squashfs rootfs |
| mtd3 | 0xcf0000 | 1MB | NAND | /mnt/nand (jffs2) |

**U-Boot TFTP recovery (SPI NOR):**
```
tftpboot $loadaddr mtdblock2.sqsh
sf probe
sf erase  0x230000 0xcd0000
sf write  $loadaddr 0x230000 $filesize
```

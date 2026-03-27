# MC800S5 / JM800S5 — Reverse Engineering Research

## Hardware Profile

| Field | Value |
|-------|-------|
| Model | MC800S5 / JM800S5 |
| SoC | Sigmastar (ARM Cortex-A7, armv7l) |
| Kernel | Linux 5.10.61 #174 PREEMPT Fri Jul 26 14:58:26 CST 2024 |
| Toolchain | arm-sigmastar-linux-uclibcgnueabihf-9.1.0-gcc |
| Firmware | MC800S5_YSSD2_AF_V100-A V3.4.0.3 build 2024-10-23 |
| MAC | f0:00:06:29:cd:e2 |
| Default IP | 192.168.1.144 |
| Web credentials | admin / 123456 |
| Root shell | telnet (enabled by /mnt/nand/console.flag) |

---

## Flash Layout

SPI NOR flash (erasesize=0x1000 = 4KB for mtd0-2).

| Partition | Dev | Offset | Size | Contents |
|-----------|-----|--------|------|----------|
| BOOT | mtd0 | 0x000000 | 192KB | IPL + U-Boot |
| kernel | mtd1 | 0x030000 | 2MB | Linux kernel (zImage) |
| rootfs | mtd2 | 0x230000 | 13MB | Squashfs 4.0 (LZ4, 256KB blocks) |
| DATA | mtd3 | 0xcf0000 | 1MB | /mnt/nand (jffs2, NAND-style 64KB erase) |

### Squashfs Parameters (mtd2)

| Field | Value |
|-------|-------|
| Magic | hsqs (little-endian) |
| Compression | LZ4 (id=4) |
| Block size | 262144 bytes (256KB), block_log=18 |
| Inodes | 1200 |
| Fragments | 37 |
| bytes_used | 9,439,826 bytes (9.00 MB) |
| Partition size | 13,434,880 bytes → 3.9 MB slack |
| Repack command | `mksquashfs dir/ new.sqsh -comp lz4 -b 262144 -noappend` |

**Note:** Some Ubuntu builds of `mksquashfs` have lz4/xz swapped — `-comp lz4`
produces xz output and vice versa. The `squashfs_modify.sh` script detects and
corrects this automatically via a calibration probe.

---

## Filesystem Layout

| Mount | Device | Type | Access |
|-------|--------|------|--------|
| / | squashfs | squashfs | read-only |
| /tmp | tmpfs | tmpfs | rw, no noexec |
| /mnt/nand | /dev/mtdblock3 | jffs2 | rw, persistent |
| /dev | tmpfs | tmpfs | rw |

**Key paths:**
- `/opt/ch/` — all camera application binaries (read-only squashfs)
- `/mnt/nand/` — persistent user config, logs, flag files
- `/mnt/nand/config.xml` — main camera configuration
- `/mnt/nand/userdata.bin` — binary config store
- `/tmp/network/` — NFS mount point

---

## Process Architecture

| PID (typical) | Binary | Role |
|---------------|--------|------|
| ~559 | procman | Process manager/watchdog |
| ~746 | media_server | Video/audio/AF/lens control |
| ~770 | comm_server | Network protocol (ports 8091, 8000) |
| ~777 | record_server | Recording |
| ~807 | hik_server | Hikvision protocol (port 8000) |
| ~860 | web_server | HTTP web UI (port 80) |
| ~739 | h5live_server | WebRTC/H5 streaming (port 12351) |

---

## Network Ports

| Port | Protocol | Binary | Notes |
|------|----------|--------|-------|
| 80 | HTTP | web_server | Web UI |
| 554 | RTSP | media_server | Video streaming |
| 8000 | Hikvision NetSDK | hik_server | Binary protocol |
| 8091 | AnjVision XML | comm_server | PTZ control — fully reversed |
| 12351 | H5/WebRTC | h5live_server | Streaming |
| 23 | Telnet | (busybox) | Enabled by console.flag |

---

## AnjVision NetSDK Protocol (Port 8091)

Fully reverse engineered from binary analysis and live packet capture.

### Wire Format

```
Client → Camera:
  [MAGIC(4): 0x58 0x91 0x58 0x51] [LENGTH(4) LE incl. null] [XML] [NULL]

Camera → Client (always two separate TCP packets):
  Packet A: [MAGIC(4)]                    — standalone ACK
  Packet B: [LENGTH(4) LE] [XML] [NULL]   — response body, no MAGIC prefix
```

### Session Flow

1. Connect TCP to port 8091
2. Drain any alarm frames the camera pushes on connect
3. Send LOGIN using `<XML_TOPSEE>` root
4. Camera ACKs with 4-byte magic, then sends LOGIN response with `Sessionid`
5. Post-login setup sequence: codes 1020, 1005, 1012, 1020, 1019, 1095
6. All subsequent messages use `<XML_ANJVISION>` root
7. Heartbeat every ~8 seconds (camera times out at ~30s)

### PTZ Commands

```xml
<XML_ANJVISION>
<MESSAGE_HEADER Msg_type="PTZ_CONTROL_MESSAGE" Msg_code="PTZ_CMD"
 Msg_flag="0" Sessionid="XXXX" />
<MESSAGE_BODY>
<xml><cmd>up</cmd><panspeed>5</panspeed><tiltspeed>5</tiltspeed></xml>
</MESSAGE_BODY>
</XML_ANJVISION>
```

Valid cmd values: `up`, `down`, `left`, `right`, `zoomtele`, `zoomwide`,
`stop`, `upleft`, `upright`, `downleft`, `downright`

### Focus Commands

Use `<XML_TOPSEE>` root with `Msg_channel="0"`:

```xml
<XML_TOPSEE>
<MESSAGE_HEADER Msg_type="PTZ_CONTROL_MESSAGE" Msg_code="PTZ_CMD"
 Msg_channel="0" Msg_flag="0" Sessionid="XXXX" />
<MESSAGE_BODY>
<xml><cmd>FocusFarAutoOff</cmd><panspeed>5</panspeed><tiltspeed>5</tiltspeed></xml>
</MESSAGE_BODY>
</XML_TOPSEE>
```

Valid cmd values: `FocusFarAutoOff`, `FocusNearAutoOff`, `zoomtele` (triggers AF)

**Observed latency:** ~4ms roundtrip

---

## PELCO-D Protocol (ttyS2)

### Architecture

```
Port 8091 XML → comm_server → ttyS2 (fd 6) → PELCO-D → motor board MCU
                                                       → pan/tilt/zoom

pelcosrv UDP → ttyS2 (O_WRONLY|O_NOCTTY) → same motor board

Focus/Iris/AF → comm_server → IPC → media_server → Sigmastar MI ISP mmap
                                                  → lens controller MCU
                                                  → NOT on ttyS2
```

**ttyS2 configuration:** 9600 baud, owned by comm_server. Opening with
`O_WRONLY|O_NOCTTY` (no tcsetattr) allows parallel writes without
corrupting comm_server's port settings.

### Verified Frames (speed=0x19=25)

All frames verified by live wtrace3 capture of comm_server fd 6.

| Command | Frame (hex) | Notes |
|---------|-------------|-------|
| Up | `ff 01 00 08 00 19 22` | tilt field = speed |
| Down | `ff 01 00 10 00 19 2a` | tilt field = speed |
| Left | `ff 01 00 04 19 00 1e` | pan field = speed |
| Right | `ff 01 00 02 19 00 1c` | pan field = speed |
| Up-Right | `ff 01 00 0a 19 19 3d` | both = speed |
| Up-Left | `ff 01 00 06 19 19 39` | both = speed |
| Down-Right | `ff 01 00 12 19 19 45` | both = speed |
| Down-Left | `ff 01 00 14 19 19 47` | both = speed |
| Zoom In | `ff 01 00 20 19 19 53` | BOTH pan+tilt = speed |
| Zoom Out | `ff 01 00 40 19 19 73` | BOTH pan+tilt = speed |
| Stop | `ff 01 00 00 00 00 01` | stops everything |
| Set Preset N | `ff 01 00 03 00 NN CK` | |
| Goto Preset N | `ff 01 00 07 00 NN CK` | |

**Frame format:** `FF [addr=01] [cmd1=00] [cmd2] [pan_spd] [tilt_spd] [cksum]`  
**Checksum:** `(addr + cmd1 + cmd2 + pan + tilt) % 256`  
**Speed range:** 0x01–0x3F (1–63)  
**Camera address:** 0x01  
**Baud rate:** 9600

### What Does NOT Work via PELCO-D

Focus, iris, and autofocus produce **zero write() syscalls** across all
15 threads of media_server and all 3 threads of comm_server. Confirmed
by wtrace5 (multi-thread ptrace). These functions go through
Sigmastar MI ISP mmap'd registers — invisible to ptrace.

**Autofocus workaround:** send a tiny zoom-in step then stop immediately.
The ISP interprets the zoom motor movement as a one-push AF trigger:

```
ff 01 00 20 03 03 27   # zoom in, speed=3 (minimal step)
ff 01 00 00 00 00 01   # stop
```

---

## Motor Control Architecture

### ttyS2 Listeners

| Process | fd | Role |
|---------|----|------|
| comm_server | 6 | writes PELCO-D frames (pan/tilt/zoom) |
| media_server | 23 | reads AF MCU responses (0x51='Q' handshake) |

media_server never writes to ttyS2 during focus events — the AF MCU
protocol is entirely read-based from ttyS2's perspective; the actual
AF commands go through Sigmastar MI ISP hardware registers.

### Sysfs Motor Interface

`/sys/devices/virtual/mstar/motor/` — Sigmastar custom motor driver.

- Group 0: PWM channels 0-3 → horizontal/pan motor
- Group 1: PWM channels 4-7 → vertical/tilt motor
- Group 2: PWM channels 8-10 → zoom/focus lens

This interface is **not used** for live continuous PTZ. It only changes
during boot initialisation, absolute preset positioning, and calibration.

---

## Audio System

### Audio Prompt Files

Location: `/opt/ch/audioprompt/{ch,en}/`

Files: `startup.mp3`, `network_connected.mp3`, `network_disconnected.mp3`,
`sd_inserted.mp3`, `sd_removed.mp3`, `sd_abnormal.mp3`, `sd_format_needed.mp3`,
`updating started.mp3`, `updating_finished.mp3`

**Format** (verified from `updating_finished.mp3`):
- MPEG2 Layer3, 32kbps, 16000Hz, Mono
- Header bytes: `FF F3 48 C4`
- Frame size: 72 bytes

### Silencing Strategy

Bind-mount an empty directory over the audio prompt path:

```bash
mkdir -p /tmp/silence
mount --bind /tmp/silence /opt/ch/audioprompt
```

The audio player gets ENOENT on all files, plays nothing. The speaker
amp GPIO is only toggled when audio data is actually sent — no files
means no pop, no playback.

**Why other approaches failed:**
- `AudioPromptConfig` XML fields (startup=0, network=0) — config read
  but silencing not honoured for all events
- `/opt/ch/flag.no.config.tips` — file path checked but not in /mnt/nand
- Zero-byte mp3 files in /mnt/nand/audioprompt — override path not checked
- GPIO hold-low — amp enable is dynamically set per-playback, overrides sysfs

### Microphone

Audio capture uses `MI_AI` (Sigmastar audio input) — completely separate
subsystem from `MI_AO` (audio output). Silencing the output path has
zero effect on microphone capture.

---

## Access Methods

### Confirmed Working

- **Telnet** port 23 — enabled by `/mnt/nand/console.flag`, no password
- **Web UI** port 80 — admin/123456
- **Port 8091** — AnjVision XML PTZ control (fully reversed)
- **Port 8000** — Hikvision NetSDK

### Initial Exploit Used

Web API endpoint `/setRecordConfig` accepts XML with `MountParam` field
passed unsanitised to the NFS mount command:

```
MountParam="-t nfs -o nolock 192.168.1.3:/srv/camera;COMMAND &"
```

Allows arbitrary command execution as root. Used to enable telnet and
establish NFS mount for file transfer.

---

## U-Boot Environment

Key variables (from mtdblock0 analysis):

```
bootcmd=dcache on; run bootargs_run; sf probe 0;
        sf read 0x23000000 0x30000 0x200000; bootm 0x23000000
bootargs=root=/dev/mtdblock2 rootfstype=squashfs ro init=/linuxrc ...
sdupgrade=1
```

**Critical finding:** bootcmd reads only the kernel (mtd1) into RAM.
It does NOT read or verify the rootfs (mtd2). The kernel mounts mtd2
directly as a squashfs block device. **There is no rootfs hash check,
no CRC, no signature** — any valid squashfs 4.0 image will boot.

The `Authenticate` strings in the binary are in the IPL (offset ~0x5000),
which authenticates U-Boot itself — not the rootfs.

`sdupgrade=1` suggests the camera supports SD card firmware recovery.

---

## Flag Files

| File | Effect |
|------|--------|
| `/mnt/nand/console.flag` | Enables telnetd on boot |
| `/opt/ch/mch12s.flag` | Selects ttyS4 instead of ttyS2 for PTZ |
| `/opt/ch/diy_baudrate` | Overrides default serial baud rate |
| `/opt/ch/uart_to_gpio.flag` | Switches motor control from serial to GPIO |
| `/mnt/nand/manual_ptz_speed` | Manual PTZ speed override |

---

## Tuya/Alibaba Cloud

The camera connects to Alibaba Cloud IoT. On fd 25 of media_server,
periodic registration packets are visible:

```
01 00 00 00 61 31 7a 54 72 44 52 4f 48 47 46 40  ....a1zTrDROHGF@
41 49 32 35 31 30 33 31 30 30 30 32 39 34 36 38  AI2510310002946851
```

- `a1zT` prefix = Alibaba Cloud IoT device identifier
- `2510310002946851` = device serial/UID
- This is a keepalive to the Alibaba IoT platform (unrelated to local control)

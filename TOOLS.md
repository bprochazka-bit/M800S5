# Tool Reference

All binaries are compiled for ARM hard-float (armv7-a, vfpv3-d16) and
statically linked unless noted. They run on the camera's uClibc environment
without any dependencies.

---

## pelcosrv

**Purpose:** UDP-to-serial PELCO-D bridge. Runs on the camera, receives
7-byte PELCO-D frames over UDP port 30000 and writes them directly to
`/dev/ttyS2`.

**Source:** `tools/pelcosrv.c`  
**Binary:** `binaries/pelcosrv` (ARM static, 350KB)

### Usage

```
pelcosrv [-p port] [-d device] [-v]

  -p  UDP listen port   (default: 30000)
  -d  Serial device     (default: /dev/ttyS2)
  -v  Verbose logging
```

### Liveness Probe

Send the 5-byte ASCII string `HELLO` as a UDP packet. The server replies
with `PELCOSRV` (8 bytes). Use this to check if the server is running
before deciding to SSH in and start it.

```bash
# Probe from Linux PC:
printf 'HELLO' | nc -u -w1 192.168.1.144 30000
# Expected reply: PELCOSRV
```

### Critical Implementation Detail

`pelcosrv` opens `/dev/ttyS2` with `O_WRONLY | O_NOCTTY` and makes **no
tcsetattr calls**. `comm_server` already owns the port and has configured
it at 9600 baud. Calling `tcsetattr` would corrupt those settings and
break all PTZ movement. The `printf ... > /dev/ttyS2` shell approach works
for the same reason — the shell's file redirection also skips termios.

### Startup

Add to `/mnt/nand/startup.sh`:

```bash
/opt/ch/pelcosrv -p 30000 -d /dev/ttyS2 &
```

---

## pelco_client.py

**Purpose:** Interactive PTZ client. Runs on the PC, sends UDP PELCO-D
frames to `pelcosrv` on the camera. Probes liveness before use.

**Source:** `scripts/pelco_client.py`

### Usage

```bash
# Interactive keyboard control
python3 pelco_client.py --ip 192.168.1.144

# Check if pelcosrv is running
python3 pelco_client.py --ip 192.168.1.144 --cmd probe

# One-shot move
python3 pelco_client.py --ip 192.168.1.144 --cmd up --duration 1.5 --speed 30

# Go to preset 2
python3 pelco_client.py --ip 192.168.1.144 --cmd preset-goto-2
```

### Options

```
--ip       Camera IP address (default: 192.168.1.144)
--port     pelcosrv UDP port (default: 30000)
--speed    PTZ speed 1-63   (default: 25)
--cmd      One-shot command: up down left right upleft upright downleft
           downright zoomin zoomout stop autofocus probe
           preset-goto-N preset-set-N
--duration Seconds to move before stopping (one-shot mode)
--no-probe Skip liveness probe
```

### Interactive Key Bindings

| Key | Action |
|-----|--------|
| Arrow keys / WASD | Pan / Tilt |
| E / R / C / V | Up-right / Up-left / Down-right / Down-left |
| I / O | Zoom in / Zoom out |
| T | Autofocus (zoom-trigger workaround) |
| 1-9 | Go to preset N |
| P then 1-9 | Save current position as preset N |
| Space | Stop |
| + / - | Speed up / down |
| ESC | Quit |

### Autofocus Note

The `T` key sends a tiny zoom-in frame (speed=3) followed immediately
by a stop. This triggers the ISP's one-push autofocus. It is a workaround
— the camera's AF is handled by the Sigmastar MI ISP, not via PELCO-D.

---

## squashfs_modify.sh

**Purpose:** Full pipeline to extract a squashfs partition image, pause
for manual modification, repack with matching parameters, and validate.
Handles all squashfs parameters automatically from the superblock and
corrects mksquashfs compression ID bugs found in some Linux distros.

**Source:** `scripts/squashfs_modify.sh`

### Prerequisites

```bash
apt install squashfs-tools xxd python3
# Run as root (unsquashfs needs root to preserve device nodes and permissions)
```

### Usage

```bash
# On camera — save MTD info and raw partition:
cat /proc/mtd > /tmp/network/proc_mtd.txt
dd if=/dev/mtdblock2 of=/tmp/network/mtdblock2.full bs=65536

# On PC:
sudo ./squashfs_modify.sh \
    --image mtdblock2.full \
    --mtd   proc_mtd.txt \
    [--output new.sqsh] \
    [--workdir squashfs-root]
```

### Pipeline Steps

1. **Parse MTD layout** — identifies target partition by size match,
   determines flash type (NOR vs NAND) from erasesize, generates correct
   write commands
2. **Calibrate mksquashfs** — probes every available compressor and builds
   a correction map (detects lz4/xz swap bug in Ubuntu packages)
3. **Parse squashfs superblock** — reads compression, block size, and exact
   byte count from the image itself
4. **Trim** — extracts exact squashfs bytes from the full partition dd
5. **Extract** — runs `unsquashfs`
6. **Pause** — waits for user to make modifications in another terminal
7. **Repack** — runs `mksquashfs` with calibrated flags and original block size
8. **Validate** — checks magic, compression id, block size, partition fit,
   size delta, extracts new image and diffs against work directory, confirms
   key files present
9. **Print write commands** — exact `flash_eraseall` + `flashcp` commands
   with correct device path and recovery instructions

---

## apply_changes.sh

**Purpose:** Applies the standard set of camera modifications to the
extracted squashfs work directory. Run this in the modification pause
window of `squashfs_modify.sh`.

**Source:** `scripts/apply_changes.sh`

### Usage

```bash
# In another terminal while squashfs_modify.sh is paused:
bash apply_changes.sh [workdir]
# workdir defaults to squashfs-root

# Then copy pelcosrv:
cp binaries/pelcosrv squashfs-root/opt/ch/pelcosrv
chmod +x squashfs-root/opt/ch/pelcosrv
```

### What It Does

1. **Replaces all audio prompt MP3s** with minimal valid silent files.
   Format matches the originals exactly: MPEG2 Layer3, `FF F3 48 C4`
   header, 32kbps, 16000Hz, mono, 72-byte frames. The decoder finds valid
   files and plays silence — no errors, no log spam.

2. **Adds `/mnt/nand/startup.sh` hook** to `opt/ch/rcS.default`:
   ```sh
   [ -f /mnt/nand/startup.sh ] && sh /mnt/nand/startup.sh
   ```
   This allows adding startup commands persistently without reflashing —
   just edit `/mnt/nand/startup.sh` on the camera.

---

## inject

**Purpose:** Generic LD_PRELOAD injector. Finds a process by name,
reads its cmdline and environment from `/proc`, kills it, and relaunches
it with `LD_PRELOAD` set to the given `.so`. Procman sees the process
still running and does not restart the original.

**Source:** `tools/inject.c`  
**Binary:** `binaries/inject` (ARM static, 354KB)

### Usage

```
inject <process_name> <path_to.so>

Examples:
  inject comm_server  /mnt/nand/silent.so
  inject media_server /mnt/nand/silent.so
```

### Caveats

- If procman restarts the process faster than inject can exec (typically
  <100ms), the race is lost and the clean version wins. Kill procman first
  if this happens: `kill $(pidof procman)` — it restarts itself via inittab.
- The injected process becomes an orphan adopted by init. Procman may or
  may not restart a competing clean copy depending on timing.
- Check success with: `cat /proc/$(pidof comm_server)/environ | tr '\0' '\n' | grep LD_PRELOAD`

---

## silent.so

**Purpose:** LD_PRELOAD shim that silences audio prompts by intercepting
`MsgPlayAudioFileStart`, `SetPlayAudioFileStart`, and
`SetPlayAudioMultiFileStart` from `libtools.so`. All three become no-ops
returning 0. The microphone (MI_AI path) is completely unaffected.

**Source:** `tools/silent.c`  
**Binary:** `binaries/silent.so` (ARM shared library, 4.7KB)

### Build

```bash
arm-linux-gnueabihf-gcc -O2 -shared -fPIC -nostdlib \
    -march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=hard \
    -o silent.so silent.c
```

### Usage

```bash
# Deploy
cp silent.so /mnt/nand/silent.so

# Inject into running processes
inject comm_server  /mnt/nand/silent.so
inject media_server /mnt/nand/silent.so
```

**Note:** The bind-mount approach (`mount --bind /tmp/silence /opt/ch/audioprompt`)
is simpler and more reliable than LD_PRELOAD injection for audio silencing.
Use `silent.so` only if bind-mount is not available.

---

## wtrace3 / wtrace4 / wtrace5

**Purpose:** ptrace-based syscall tracers for reverse engineering.
Built specifically for the camera's uClibc ARM environment.

**Source:** `tools/wtrace3.c`, `tools/wtrace4.c`, `tools/wtrace5.c`  
**Binaries:** `binaries/wtrace3`, `binaries/wtrace4`, `binaries/wtrace5`

### wtrace3 — Single thread, read/write

```
wtrace3 <pid> [fd...]

Traces read() and write() syscalls on the specified pid.
No fd filter = trace all fds.

Example: /tmp/wtrace3 $(pidof comm_server) 6
```

### wtrace4 — Single thread, read/write/ioctl

```
wtrace4 <pid> [fd...]

Adds ioctl() tracing to wtrace3.
Used to investigate MI ISP and MI_AO device interactions.

Example: /tmp/wtrace4 $(pidof media_server) 7 8 24
```

### wtrace5 — Multi-thread, read/write/ioctl

```
wtrace5 <pid> [fd...]

Attaches to ALL threads of the process simultaneously using PTRACE_SEIZE.
Follows new threads via PTRACE_O_TRACECLONE.
Required for multi-threaded processes like media_server (15 threads).

Example: /tmp/wtrace5 $(pidof media_server) 23
```

### Key Findings from Tracing

- `comm_server` fd 6 → `/dev/ttyS2`: writes PELCO-D frames for pan/tilt/zoom
- `media_server` fd 23 → `/dev/ttyS2`: reads only (AF MCU responses)
- **Focus/iris/AF**: zero write() syscalls across all 15 media_server threads
  and all 3 comm_server threads — confirmed going through mmap'd MI ISP
  registers invisible to ptrace
- `media_server` fd 25: Alibaba Cloud IoT keepalive socket (`a1zT` prefix)

---

## writelog2.so

**Purpose:** LD_PRELOAD `write()` interceptor for capturing serial port
traffic. Logs all writes to specified file descriptors to a file.
Built with raw ARM syscalls (no libc) for uClibc compatibility.

**Source:** `tools/writelog2.c`  
**Binary:** `binaries/writelog2.so` (ARM shared library)

### Usage

```bash
# Set environment variables before injecting:
export LD_PRELOAD=/tmp/writelog2.so
export WRITELOG_FDS=6        # fd to watch (comm_server's ttyS2 fd)
export WRITELOG_OUT=/tmp/serial_log.txt
export WRITELOG_READ=1       # also capture reads

# Or use with inject:
inject comm_server /tmp/writelog2.so
```

---

## validate_squashfs.sh

**Purpose:** Standalone squashfs round-trip validation. Extract, repack,
diff — verifies the toolchain produces correct output before any camera
modification.

**Source:** `scripts/validate_squashfs.sh`

### Usage

```bash
sudo ./validate_squashfs.sh mtdblock2.full
```

This is a subset of `squashfs_modify.sh` without the modification pause.
Useful for verifying the pipeline on a new machine before making changes.

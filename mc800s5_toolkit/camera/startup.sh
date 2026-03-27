#!/bin/sh
# /mnt/nand/startup.sh
#
# Persistent startup script for MC800S5/JM800S5 camera.
# Executed on every boot from /opt/ch/rcS.default via:
#   [ -f /mnt/nand/startup.sh ] && sh /mnt/nand/startup.sh
#
# /mnt/nand is the persistent jffs2 partition — edits here survive
# reboots and squashfs reflashes.
#
# Edit this file on the camera to add/change startup behavior without
# reflashing the squashfs.

# ── Wait for services to initialize ───────────────────────────────────────────
# procman starts comm_server, media_server etc. after rcS.default runs.
# We need them up before doing anything with audio or PTZ.
sleep 5

# ── Silence audio prompts ─────────────────────────────────────────────────────
# Bind-mount an empty tmpfs directory over the audio prompt files.
# The audio player finds no files → plays nothing → no pop, no announcement.
# The microphone (MI_AI) is unaffected — it's a separate subsystem.
mkdir -p /tmp/silence
mount --bind /tmp/silence /opt/ch/audioprompt

# ── PTZ UDP bridge ────────────────────────────────────────────────────────────
# pelcosrv listens on UDP:30000 and forwards PELCO-D frames to /dev/ttyS2.
# It opens ttyS2 with O_WRONLY|O_NOCTTY (no tcsetattr) so comm_server's
# port settings are not disturbed.
#
# Liveness probe: send "HELLO" UDP → expect "PELCOSRV" reply.
# Use pelco_client.py --cmd probe to check before sending commands.
/opt/ch/pelcosrv -p 30000 -d /dev/ttyS2 &

# ── Add your own startup commands below ───────────────────────────────────────

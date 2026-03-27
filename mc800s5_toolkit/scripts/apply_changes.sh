#!/bin/bash
# apply_changes.sh
# Makes the two modifications to squashfs-root/ before repacking:
#   1. Replace all audio prompt mp3s with minimal valid silent files
#      matching the exact format of the originals (MPEG2 Layer3, FF F3 48 C4)
#   2. Add /mnt/nand/startup.sh hook to rcS.default
#
# Usage: bash apply_changes.sh [workdir]
#        workdir defaults to squashfs-root

set -e

WORKDIR="${1:-squashfs-root}"
[ -d "$WORKDIR" ] || { echo "ERROR: workdir not found: $WORKDIR"; exit 1; }

RED='\033[0;31m'; GREEN='\033[0;32m'; CYAN='\033[0;36m'; BOLD='\033[1m'; NC='\033[0m'
ok()   { echo -e "${GREEN}[✓]${NC} $*"; }
info() { echo -e "${CYAN}[*]${NC} $*"; }
die()  { echo -e "${RED}[✗]${NC} $*" >&2; exit 1; }

echo -e "${BOLD}── Applying camera modifications to $WORKDIR ──${NC}"
echo

# ── 1. Silent MP3 replacement ─────────────────────────────────────────────────

info "Replacing audio prompt mp3s with silent equivalents..."

python3 - "$WORKDIR" << 'PYEOF'
import sys, os, struct

workdir = sys.argv[1]

# Format verified from camera's own audio files (updating_finished.mp3):
#   MPEG2 Layer3, 32kbps, 16000Hz, Mono, no CRC
#   Header: FF F3 48 C4
#   Frame size: 72 bytes (4 header + 68 zero audio data)
#   ID3v1 tag appended (128 bytes) — keeps metadata intact
#
# The audio data bytes are all zero = digital silence.
# The decoder opens a valid file, decodes silence, plays nothing.

HEADER     = bytes([0xFF, 0xF3, 0x48, 0xC4])
FRAME_SIZE = 72
N_FRAMES   = 8    # ~0.3s of silence — enough for any prompt duration

# Build ID3v1 tag (128 bytes) with neutral content
def id3v1(title='', artist='', album='', year='', comment='', genre=255):
    def pad(s, n):
        return s.encode('latin-1', errors='replace')[:n].ljust(n, b'\x00')
    tag = b'TAG'
    tag += pad(title,   30)
    tag += pad(artist,  30)
    tag += pad(album,   30)
    tag += pad(year,     4)
    tag += pad(comment, 30)
    tag += bytes([genre])
    return tag

frame      = HEADER + bytes(FRAME_SIZE - 4)
silent_mp3 = frame * N_FRAMES + id3v1()

audioprompt_dir = os.path.join(workdir, 'opt', 'ch', 'audioprompt')
if not os.path.isdir(audioprompt_dir):
    print(f'WARNING: {audioprompt_dir} not found — skipping')
    sys.exit(0)

replaced = 0
for root, dirs, files in os.walk(audioprompt_dir):
    for fname in files:
        if fname.lower().endswith('.mp3'):
            path = os.path.join(root, fname)
            orig_size = os.path.getsize(path)
            with open(path, 'wb') as f:
                f.write(silent_mp3)
            rel = path[len(workdir):]
            print(f'  {rel:<50} {orig_size} → {len(silent_mp3)} bytes')
            replaced += 1

print(f'Replaced {replaced} mp3 file(s)')
print(f'Silent format: MPEG2 Layer3, FF F3 48 C4, {FRAME_SIZE}B frames × {N_FRAMES} = {N_FRAMES*FRAME_SIZE}B + 128B ID3v1')
PYEOF

echo

# ── 2. rcS.default startup hook ───────────────────────────────────────────────

RCS="$WORKDIR/opt/ch/rcS.default"
[ -f "$RCS" ] || die "rcS.default not found at $RCS"

if grep -q 'startup.sh' "$RCS"; then
    ok "startup.sh hook already present in rcS.default"
else
    info "Adding /mnt/nand/startup.sh hook to rcS.default..."
    cat >> "$RCS" << 'HOOK'

# ── User startup hook ──────────────────────────────────────────────────────
# Runs /mnt/nand/startup.sh on every boot if it exists.
# Edit that file on camera to add services without reflashing squashfs.
[ -f /mnt/nand/startup.sh ] && sh /mnt/nand/startup.sh
HOOK
    ok "Hook added to rcS.default"
fi

echo
info "Tail of rcS.default:"
tail -8 "$RCS" | sed 's/^/    /'

echo
ok "All modifications applied."
echo
echo "  Next: copy pelcosrv to $WORKDIR/opt/ch/ then repack."
echo
echo "  After flashing, create /mnt/nand/startup.sh on camera:"
echo "    cat > /mnt/nand/startup.sh << 'END'"
echo "    #!/bin/sh"
echo "    /opt/ch/pelcosrv -p 30000 -d /dev/ttyS2 &"
echo "    END"
echo "    chmod +x /mnt/nand/startup.sh"

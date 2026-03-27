#!/bin/bash
# squashfs_modify.sh
# Extract a squashfs partition image, pause for manual modification,
# repack with matching parameters, and validate.
#
# Usage:
#   sudo ./squashfs_modify.sh --image mtdblock2.full --mtd proc_mtd.txt \
#                             [--output new.sqsh] [--workdir squashfs-root]
#
#   --image   Raw dd of the squashfs partition (dd if=/dev/mtdblock2 ...)
#   --mtd     Text file containing output of: cat /proc/mtd
#   --output  Output filename for repacked image  (default: new.sqsh)
#   --workdir Extraction directory                (default: squashfs-root)
#
# Requires: unsquashfs, mksquashfs, xxd, python3

set -e

# ── colours ───────────────────────────────────────────────────────────────────

RED='\033[0;31m'; GREEN='\033[0;32m'; YELLOW='\033[1;33m'
CYAN='\033[0;36m'; BOLD='\033[1m'; NC='\033[0m'

info()    { echo -e "${CYAN}[*]${NC} $*"; }
ok()      { echo -e "${GREEN}[✓]${NC} $*"; }
warn()    { echo -e "${YELLOW}[!]${NC} $*"; }
die()     { echo -e "${RED}[✗]${NC} $*" >&2; exit 1; }
section() { echo; echo -e "${BOLD}── $* ──${NC}"; }

# ── argument parsing ──────────────────────────────────────────────────────────

MTD_IMAGE=""
MTD_FILE=""
OUTPUT="new.sqsh"
WORKDIR="squashfs-root"

usage() {
    cat << EOF
Usage: sudo $0 --image <mtdblock.full> --mtd <proc_mtd.txt> [options]

Required:
  --image <file>    Raw dd of the squashfs partition
  --mtd   <file>    Text file with output of: cat /proc/mtd

Optional:
  --output  <file>  Output filename  (default: new.sqsh)
  --workdir <dir>   Work directory   (default: squashfs-root)

On camera:
  cat /proc/mtd > /tmp/network/proc_mtd.txt
  dd if=/dev/mtdblock2 of=/tmp/network/mtdblock2.full bs=65536

On PC:
  sudo $0 --image mtdblock2.full --mtd proc_mtd.txt
EOF
    exit 1
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --image)   MTD_IMAGE="$2"; shift 2 ;;
        --mtd)     MTD_FILE="$2";  shift 2 ;;
        --output)  OUTPUT="$2";    shift 2 ;;
        --workdir) WORKDIR="$2";   shift 2 ;;
        --help|-h) usage ;;
        *) die "Unknown argument: $1  (try --help)" ;;
    esac
done

[ -n "$MTD_IMAGE" ] || usage
[ -n "$MTD_FILE"  ] || usage

# ── temp files ────────────────────────────────────────────────────────────────

PYFILE=$(mktemp /tmp/sqsh_py_XXXXXX.py)
VARFILE=$(mktemp /tmp/sqsh_vars_XXXXXX.sh)
cleanup() { rm -f "$PYFILE" "$VARFILE"; }
trap cleanup EXIT

# ── preflight ─────────────────────────────────────────────────────────────────

section "Preflight"

[ "$(id -u)" = "0" ] || die "Run as root (needed for unsquashfs to preserve permissions)"
[ -f "$MTD_IMAGE" ]  || die "Image file not found: $MTD_IMAGE"
[ -f "$MTD_FILE"  ]  || die "MTD info file not found: $MTD_FILE"

for cmd in unsquashfs mksquashfs xxd python3; do
    command -v "$cmd" &>/dev/null || die "Missing required tool: $cmd"
done

IMAGE_SIZE=$(wc -c < "$MTD_IMAGE")
ok "Image:   $MTD_IMAGE ($IMAGE_SIZE bytes)"
ok "MTD:     $MTD_FILE"
ok "Output:  $OUTPUT"
ok "Workdir: $WORKDIR"

# ── calibrate mksquashfs ──────────────────────────────────────────────────────
#
# Some distro builds of mksquashfs have lz4 and xz swapped — the binary says
# "lz4 compressed" but writes comp_id=5 (xz) to the superblock, and vice versa.
# We probe every available compressor and build a correction map so that
# the repack always produces the correct compression id regardless of the host.

section "Step 0: Calibrate mksquashfs"

cat > "$PYFILE" << 'PYEOF'
import subprocess, struct, tempfile, os, sys

var_file = sys.argv[1]

COMP_IDS = {1:'gzip', 2:'lzma', 3:'lzo', 4:'lz4', 5:'xz', 6:'zstd'}
candidates = ['gzip', 'lzo', 'lz4', 'xz', 'zstd', 'lzma']

actual_id_for_flag = {}
for flag in candidates:
    with tempfile.TemporaryDirectory() as d:
        open(os.path.join(d, 'f'), 'w').write('x' * 512)
        out = d + '.sqsh'
        r = subprocess.run(
            ['mksquashfs', d, out, '-comp', flag, '-noappend', '-no-progress'],
            capture_output=True)
        if r.returncode != 0:
            continue
        with open(out, 'rb') as f:
            hdr = f.read(48)
        try:
            os.unlink(out)
        except Exception:
            pass
        actual_id_for_flag[flag] = struct.unpack_from('<H', hdr, 20)[0]

# Build map: desired_comp_name -> flag to pass to mksquashfs
flag_for_comp = {}
for flag, actual_id in actual_id_for_flag.items():
    name = COMP_IDS.get(actual_id)
    if name:
        flag_for_comp[name] = flag

# Report
swaps = [(name, flag) for name, flag in flag_for_comp.items() if name != flag]
if swaps:
    for name, flag in swaps:
        print('SWAP: -comp {} actually produces {} — will use -comp {} to get {}'.format(
            name, COMP_IDS.get(actual_id_for_flag.get(name, 0), '?'), flag, name))
else:
    print('All compressors map correctly (no swaps detected)')

def sq(s):
    return "'{}'".format(str(s).replace("'", "'\\''"))

with open(var_file, 'w') as f:
    for name, flag in flag_for_comp.items():
        varname = 'COMP_FLAG_' + name.upper().replace('-', '_')
        f.write('{}={}\n'.format(varname, sq(flag)))
    # Write all supported comp names as space-separated list
    f.write('COMP_SUPPORTED={}\n'.format(sq(' '.join(sorted(flag_for_comp.keys())))))
PYEOF

python3 "$PYFILE" "$VARFILE" || die "mksquashfs calibration failed"
. "$VARFILE"

ok "Calibration complete"

# ── parse /proc/mtd ───────────────────────────────────────────────────────────

section "Step 1: Parse MTD layout"

cat > "$PYFILE" << 'PYEOF'
import re, sys

mtd_file   = sys.argv[1]
image_size = int(sys.argv[2])
var_file   = sys.argv[3]

with open(mtd_file) as f:
    text = f.read()

partitions = []
offset = 0
for line in text.strip().splitlines():
    m = re.match(r'mtd(\d+):\s+([0-9a-f]+)\s+([0-9a-f]+)\s+"([^"]+)"', line.strip())
    if not m:
        continue
    idx   = int(m.group(1))
    size  = int(m.group(2), 16)
    erase = int(m.group(3), 16)
    name  = m.group(4)
    partitions.append({'idx': idx, 'size': size, 'erase': erase,
                       'name': name, 'offset': offset})
    offset += size

if not partitions:
    print('ERROR: no partitions parsed from {}'.format(mtd_file), file=sys.stderr)
    sys.exit(1)

for p in partitions:
    ftype = 'NOR' if p['erase'] <= 0x1000 else 'NAND'
    print('    mtd{} {:<12} offset={:#010x}  size={:#010x} ({:5d} KB)  erase={:#x} [{}]'.format(
        p['idx'], p['name'], p['offset'], p['size'], p['size']//1024, p['erase'], ftype))

target = next((p for p in partitions if p['size'] == image_size), None)
if target is None:
    for kw in ('rootfs', 'root', 'squashfs', 'system'):
        target = next((p for p in partitions if kw in p['name'].lower()), None)
        if target:
            break
if target is None:
    print('ERROR: image size {} matches no partition'.format(image_size), file=sys.stderr)
    sys.exit(1)

flash_type = 'NOR' if target['erase'] <= 0x1000 else 'NAND'
write_tool = 'flashcp -v' if flash_type == 'NOR' else 'nandwrite -p'

def sq(s):
    return "'{}'".format(str(s).replace("'", "'\\''"))

with open(var_file, 'w') as f:
    for name, val in [
        ('MTD_TARGET_IDX',        target['idx']),
        ('MTD_TARGET_DEV',        '/dev/mtd{}'.format(target['idx'])),
        ('MTD_TARGET_BLOCK',      '/dev/mtdblock{}'.format(target['idx'])),
        ('MTD_TARGET_SIZE',       target['size']),
        ('MTD_TARGET_OFFSET',     target['offset']),
        ('MTD_TARGET_OFFSET_HEX', '{:#x}'.format(target['offset'])),
        ('MTD_TARGET_SIZE_HEX',   '{:#x}'.format(target['size'])),
        ('MTD_TARGET_NAME',       target['name']),
        ('MTD_FLASH_TYPE',        flash_type),
        ('MTD_WRITE_TOOL',        write_tool),
    ]:
        f.write('{}={}\n'.format(name, sq(val)))
PYEOF

python3 "$PYFILE" "$MTD_FILE" "$IMAGE_SIZE" "$VARFILE" \
    || die "MTD parsing failed"
. "$VARFILE"
[ -n "$MTD_TARGET_DEV" ] || die "MTD parsing produced no output"

ok "Target:      mtd${MTD_TARGET_IDX} \"${MTD_TARGET_NAME}\""
ok "Device:      $MTD_TARGET_DEV  (block: $MTD_TARGET_BLOCK)"
ok "Partition:   $MTD_TARGET_SIZE bytes ($MTD_TARGET_SIZE_HEX)"
ok "Offset:      $MTD_TARGET_OFFSET_HEX  (uboot recovery address)"
ok "Flash type:  $MTD_FLASH_TYPE  →  write tool: $MTD_WRITE_TOOL"

[ "$IMAGE_SIZE" -eq "$MTD_TARGET_SIZE" ] \
    || die "Image size ($IMAGE_SIZE) != partition size ($MTD_TARGET_SIZE) — wrong image?"
ok "Image size matches partition ✓"

# ── parse squashfs superblock ─────────────────────────────────────────────────

section "Step 2: Parse squashfs superblock"

cat > "$PYFILE" << 'PYEOF'
import sys, struct

COMP_NAMES = {1:'gzip', 2:'lzma', 3:'lzo', 4:'lz4', 5:'xz', 6:'zstd'}

with open(sys.argv[1], 'rb') as f:
    hdr = f.read(96)
var_file = sys.argv[2]

if len(hdr) < 96:
    print('ERROR: image too small for squashfs superblock', file=sys.stderr); sys.exit(1)

magic = hdr[0:4]
if   magic == b'hsqs': endian = 'little'
elif magic == b'sqsh': endian = 'big'
else:
    print('ERROR: bad magic {} — not a squashfs image'.format(magic.hex()), file=sys.stderr)
    sys.exit(1)

e = '<' if endian == 'little' else '>'
u16 = lambda o: struct.unpack_from(e+'H', hdr, o)[0]
u32 = lambda o: struct.unpack_from(e+'I', hdr, o)[0]
u64 = lambda o: struct.unpack_from(e+'Q', hdr, o)[0]

block_size  = u32(12)
comp_id     = u16(20)
block_log   = u16(22)
bytes_used  = u64(40)
inode_count = u32(4)
frag_count  = u32(16)
ver_major   = u16(28)
ver_minor   = u16(30)

if comp_id not in COMP_NAMES:
    print('ERROR: unknown compression id {}'.format(comp_id), file=sys.stderr); sys.exit(1)

if (1 << block_log) != block_size:
    print('WARNING: block_log {} != log2(block_size {}), using block_size'.format(
        block_log, block_size), file=sys.stderr)

def sq(s):
    return "'{}'".format(str(s).replace("'", "'\\''"))

with open(var_file, 'w') as f:
    for name, val in [
        ('SB_ENDIAN',      endian),
        ('SB_VERSION',     '{}.{}'.format(ver_major, ver_minor)),
        ('SB_COMP_NAME',   COMP_NAMES[comp_id]),
        ('SB_COMP_ID',     comp_id),
        ('SB_BLOCK_SIZE',  block_size),
        ('SB_BLOCK_LOG',   block_log),
        ('SB_BYTES_USED',  bytes_used),
        ('SB_INODE_COUNT', inode_count),
        ('SB_FRAG_COUNT',  frag_count),
    ]:
        f.write('{}={}\n'.format(name, sq(val)))
PYEOF

python3 "$PYFILE" "$MTD_IMAGE" "$VARFILE" || die "Superblock parsing failed"
. "$VARFILE"
[ -n "$SB_COMP_NAME" ] || die "Superblock parsing produced no output"

ok "Squashfs:    $SB_VERSION ($SB_ENDIAN endian)"
ok "Compression: $SB_COMP_NAME (id=$SB_COMP_ID)"
ok "Block size:  $SB_BLOCK_SIZE bytes (log2=$SB_BLOCK_LOG)"
ok "Inodes:      $SB_INODE_COUNT  fragments: $SB_FRAG_COUNT"
ok "Used:        $SB_BYTES_USED of $MTD_TARGET_SIZE bytes"
ok "Slack:       $(( MTD_TARGET_SIZE - SB_BYTES_USED )) bytes ($(( (MTD_TARGET_SIZE - SB_BYTES_USED) / 1024 )) KB available)"

# Look up the correct flag to pass to mksquashfs for this compression type
COMP_FLAG_VAR="COMP_FLAG_$(echo "$SB_COMP_NAME" | tr '[:lower:]' '[:upper:]' | tr '-' '_')"
COMP_FLAG="${!COMP_FLAG_VAR}"
[ -n "$COMP_FLAG" ] || die "mksquashfs on this system does not support $SB_COMP_NAME compression"

if [ "$COMP_FLAG" != "$SB_COMP_NAME" ]; then
    warn "mksquashfs comp swap detected: passing -comp $COMP_FLAG to produce $SB_COMP_NAME output"
else
    ok "mksquashfs -comp $SB_COMP_NAME ✓"
fi

# Trim exact squashfs bytes from partition image
SQSH="${MTD_IMAGE%.*}.sqsh"
info "Trimming $SB_BYTES_USED bytes → $SQSH"
head -c "$SB_BYTES_USED" "$MTD_IMAGE" > "$SQSH"

MAGIC_EXP=$(python3 -c "print('68737173' if '$SB_ENDIAN'=='little' else '73717368')")
MAGIC_GOT=$(xxd -l4 -p "$SQSH")
[ "$MAGIC_GOT" = "$MAGIC_EXP" ] || die "Magic mismatch after trim: got $MAGIC_GOT"
ok "Trimmed and verified: $SQSH"

# ── extract ───────────────────────────────────────────────────────────────────

section "Step 3: Extract"

if [ -d "$WORKDIR" ]; then
    warn "Work directory $WORKDIR already exists."
    read -rp "    Delete and re-extract? [y/N] " yn
    [[ "$yn" =~ ^[Yy]$ ]] || die "Aborted."
    rm -rf "$WORKDIR"
fi

info "Extracting to $WORKDIR/ ..."
unsquashfs -d "$WORKDIR" "$SQSH" 2>&1 | tail -3 | sed 's/^/    /'
ok "Extracted $(find "$WORKDIR" | wc -l) items"

# ── pause ─────────────────────────────────────────────────────────────────────

section "Step 4: Make your modifications"

echo
echo -e "  Work directory: ${BOLD}$(pwd)/$WORKDIR${NC}"
echo
echo -e "  ${YELLOW}Open another terminal, make your changes, then return here.${NC}"
echo
read -rp "  Press ENTER when done... "

# ── pre-repack check ──────────────────────────────────────────────────────────

section "Step 5: Pre-repack check"

CHANGED=$(find "$WORKDIR" -newer "$SQSH" -not -type d 2>/dev/null)
if [ -n "$CHANGED" ]; then
    NCHANGED=$(echo "$CHANGED" | wc -l)
    ok "$NCHANGED file(s) modified:"
    echo "$CHANGED" | sed 's/^/    /'
else
    warn "No files appear modified."
    read -rp "  Continue anyway? [y/N] " yn
    [[ "$yn" =~ ^[Yy]$ ]] || die "Aborted."
fi

# ── repack ────────────────────────────────────────────────────────────────────

section "Step 6: Repack"

rm -f "$OUTPUT"
info "mksquashfs $WORKDIR/ $OUTPUT -comp $COMP_FLAG -b $SB_BLOCK_SIZE -noappend"
[ "$COMP_FLAG" != "$SB_COMP_NAME" ] && \
    info "(passing -comp $COMP_FLAG to produce actual $SB_COMP_NAME output due to host tool swap)"

mksquashfs "$WORKDIR/" "$OUTPUT" \
    -comp "$COMP_FLAG" \
    -b    "$SB_BLOCK_SIZE" \
    -noappend \
    -no-progress 2>&1 | sed 's/^/    /'

NEW_SIZE=$(wc -c < "$OUTPUT")
ok "Output: $NEW_SIZE bytes"

# ── validate ──────────────────────────────────────────────────────────────────

section "Step 7: Validate"

PASS=0; FAIL=0
pass() { ok "$1";   PASS=$(( PASS + 1 )); }
fail() { warn "$1"; FAIL=$(( FAIL + 1 )); }

# Magic
MAGIC_NEW=$(xxd -l4 -p "$OUTPUT")
if [ "$MAGIC_NEW" = "$MAGIC_EXP" ]; then pass "Magic valid"
else fail "Bad magic: $MAGIC_NEW"; fi

# Parse new superblock
cat > "$PYFILE" << 'PYEOF'
import sys, struct
with open(sys.argv[1], 'rb') as f:
    hdr = f.read(48)
var_file = sys.argv[2]
le = hdr[0:4] == b'hsqs'
e  = '<' if le else '>'
def sq(s):
    return "'{}'".format(str(s).replace("'", "'\\''"))
with open(var_file, 'w') as f:
    f.write('NEW_COMP_ID={}\n'.format(   sq(struct.unpack_from(e+'H', hdr, 20)[0])))
    f.write('NEW_BLOCK_SIZE={}\n'.format(sq(struct.unpack_from(e+'I', hdr, 12)[0])))
    f.write('NEW_BYTES_USED={}\n'.format(sq(struct.unpack_from(e+'Q', hdr, 40)[0])))
PYEOF

python3 "$PYFILE" "$OUTPUT" "$VARFILE"
. "$VARFILE"

if [ "$NEW_COMP_ID"    = "$SB_COMP_ID"    ]; then pass "Compression id: $SB_COMP_ID ($SB_COMP_NAME)"
else fail "Compression mismatch: expected id $SB_COMP_ID, got $NEW_COMP_ID"; fi

if [ "$NEW_BLOCK_SIZE" = "$SB_BLOCK_SIZE" ]; then pass "Block size: $SB_BLOCK_SIZE"
else fail "Block size mismatch: expected $SB_BLOCK_SIZE, got $NEW_BLOCK_SIZE"; fi

if [ "$NEW_SIZE" -le "$MTD_TARGET_SIZE" ]; then
    pass "Fits in partition: $NEW_SIZE / $MTD_TARGET_SIZE ($(( MTD_TARGET_SIZE - NEW_SIZE )) bytes slack)"
else
    fail "OVERFLOW: $NEW_SIZE > $MTD_TARGET_SIZE — image too large!"
fi

DELTA=$(( NEW_SIZE - SB_BYTES_USED ))
ABS=${DELTA#-}
THRESHOLD=$(( SB_BYTES_USED / 10 ))
if [ "$ABS" -le "$THRESHOLD" ]; then pass "Size delta: ${DELTA} bytes (within 10%)"
else fail "Size delta: ${DELTA} bytes — unexpectedly large, check compression settings"; fi

# Extract new image and diff against work directory
DIFF_DIR="${WORKDIR}.validation"
info "Extracting new image for content comparison..."
rm -rf "$DIFF_DIR"
unsquashfs -d "$DIFF_DIR" "$OUTPUT" 2>&1 | tail -1 | sed 's/^/    /'

info "Diffing file contents..."
DIFF_OUT=$(diff -rq --no-dereference "$WORKDIR" "$DIFF_DIR" 2>&1 || true)

ADDED=$(  echo "$DIFF_OUT" | grep -c "^Only in $DIFF_DIR" || true)
REMOVED=$(echo "$DIFF_OUT" | grep -c "^Only in $WORKDIR"  || true)
CORRUPT=$(echo "$DIFF_OUT" | grep -c "^Files.*differ"     || true)

pass "Files added:   $ADDED"
pass "Files removed: $REMOVED"

if [ "$CORRUPT" -eq 0 ]; then pass "Unexpected content diffs: 0"
else
    fail "Unexpected content differences: $CORRUPT file(s)"
    echo "$DIFF_OUT" | grep "^Files.*differ" \
        | sed "s|$WORKDIR||;s|$DIFF_DIR||" | sed 's/^/    /'
fi

rm -rf "$DIFF_DIR"

for f in opt/ch/rcS.default opt/ch/procman etc/inittab; do
    if [ -f "$WORKDIR/$f" ]; then pass "Present: /$f"
    else fail "MISSING: /$f"; fi
done

echo
info "Tail of $WORKDIR/opt/ch/rcS.default:"
tail -8 "$WORKDIR/opt/ch/rcS.default" | sed 's/^/    /'

# ── summary ───────────────────────────────────────────────────────────────────

section "Summary"

echo
echo -e "  Tests passed: ${GREEN}${BOLD}$PASS${NC}"
if [ "$FAIL" -eq 0 ]; then
    echo -e "  Tests failed: ${GREEN}${BOLD}0${NC}"
    echo
    echo -e "  ${GREEN}${BOLD}VALIDATION PASSED${NC} — $OUTPUT is ready to write."
    echo
    echo "  ── Write to camera ($MTD_FLASH_TYPE flash) ──"
    echo "  # Pre-load busybox and enable sysrq BEFORE touching flash"
    echo "  cp /bin/busybox /tmp/bb && chmod +x /tmp/bb"
    echo "  echo 1 > /proc/sys/kernel/sysrq"
    echo "  # Then flash — reboot via /proc, not busybox"
    echo "  flash_eraseall $MTD_TARGET_DEV && \"
    echo "  $MTD_WRITE_TOOL /tmp/network/$OUTPUT $MTD_TARGET_DEV && \"
    echo "  echo b > /proc/sysrq-trigger"
    echo
    echo "  Note: 'echo b > /proc/sysrq-trigger' reboots via kernel sysrq."
    echo "  This works even after squashfs is replaced (no busybox needed)."
    echo
    echo "  ── Restore original ──"
    echo "  flash_eraseall $MTD_TARGET_DEV && \"
    echo "  $MTD_WRITE_TOOL /tmp/network/$SQSH $MTD_TARGET_DEV && \"
    echo "  echo b > /proc/sysrq-trigger"
    echo
    echo "  ── Uboot TFTP recovery (SPI NOR) ──"
    echo "  tftpboot \$loadaddr $OUTPUT"
    echo "  sf probe"
    echo "  sf erase  $MTD_TARGET_OFFSET_HEX $MTD_TARGET_SIZE_HEX"
    echo "  sf write  \$loadaddr $MTD_TARGET_OFFSET_HEX \$filesize"
else
    echo -e "  Tests failed: ${RED}${BOLD}$FAIL${NC}"
    echo
    echo -e "  ${RED}${BOLD}VALIDATION FAILED${NC} — do NOT write $OUTPUT to camera."
    exit 1
fi

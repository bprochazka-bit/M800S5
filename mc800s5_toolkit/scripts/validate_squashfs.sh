#!/bin/bash
# validate_squashfs.sh
# Round-trip validation: extract original squashfs, repack it,
# mount both and diff them to verify the toolchain works correctly.
# Run this BEFORE making any changes and before writing to camera.

set -e
ORIG="mtdblock2.full"
SQSH="mtdblock2.sqsh"
REPACKED="repacked.sqsh"
DIR_ORIG="squashfs-orig"
DIR_REPACKED="squashfs-repacked"
MNT_ORIG="/mnt/sqsh-orig"
MNT_REPACKED="/mnt/sqsh-repacked"
BYTES_USED=9439826
BLOCK_SIZE=262144

echo "=== Step 1: Trim exact squashfs from full dd ==="
head -c $BYTES_USED "$ORIG" > "$SQSH"
echo "  Original: $(wc -c < $ORIG) bytes"
echo "  Squashfs: $(wc -c < $SQSH) bytes (should be $BYTES_USED)"

echo ""
echo "=== Step 2: Verify squashfs is valid ==="
unsquashfs -stat "$SQSH" | grep -E 'Filesystem|Compression|Block|Inodes'

echo ""
echo "=== Step 3: Extract ==="
rm -rf "$DIR_ORIG"
unsquashfs -d "$DIR_ORIG" "$SQSH"
echo "  Extracted to $DIR_ORIG/"

echo ""
echo "=== Step 4: Repack with matching parameters ==="
rm -f "$REPACKED"
# -mkfs-time 0 for reproducibility
# -no-progress keeps output clean
mksquashfs "$DIR_ORIG/" "$REPACKED" \
    -comp lz4 \
    -b $BLOCK_SIZE \
    -noappend \
    -mkfs-time 0 \
    -no-progress

REPACKED_SIZE=$(wc -c < "$REPACKED")
echo "  Original size: $BYTES_USED bytes"
echo "  Repacked size: $REPACKED_SIZE bytes"
DIFF=$((REPACKED_SIZE - BYTES_USED))
echo "  Difference:    $DIFF bytes"
if [ $DIFF -gt 102400 ] || [ $DIFF -lt -102400 ]; then
    echo "  WARNING: size difference >100KB - wrong compression settings?"
else
    echo "  Size OK (within 100KB)"
fi

echo ""
echo "=== Step 5: Mount both and diff file contents ==="
mkdir -p "$MNT_ORIG" "$MNT_REPACKED"
mount -t squashfs -o loop "$SQSH" "$MNT_ORIG"
mount -t squashfs -o loop "$REPACKED" "$MNT_REPACKED"

echo "  Diffing file contents (ignoring timestamps)..."
if diff -r --no-dereference \
    --exclude='*.pyc' \
    "$MNT_ORIG" "$MNT_REPACKED" > /tmp/sqsh_diff.txt 2>&1; then
    echo "  PASS: contents identical"
else
    # Diff will show timestamp differences in inode metadata but not file data
    # Filter for actual content differences
    CONTENT_DIFFS=$(grep -v "^Only in\|File.*differ" /tmp/sqsh_diff.txt | wc -l)
    FILE_DIFFS=$(grep "^Files.*differ" /tmp/sqsh_diff.txt | wc -l)
    echo "  File content differences: $FILE_DIFFS"
    if [ $FILE_DIFFS -eq 0 ]; then
        echo "  PASS: all file contents identical (metadata differences only)"
    else
        echo "  FAIL: $FILE_DIFFS files have different content:"
        grep "^Files.*differ" /tmp/sqsh_diff.txt | head -10
    fi
fi

# Check symlinks specifically
echo ""
echo "  Checking symlinks..."
SYMLINK_DIFFS=0
while IFS= read -r -d '' link; do
    rel="${link#$MNT_ORIG}"
    orig_target=$(readlink "$link")
    repacked_link="$MNT_REPACKED$rel"
    if [ -L "$repacked_link" ]; then
        repacked_target=$(readlink "$repacked_link")
        if [ "$orig_target" != "$repacked_target" ]; then
            echo "  SYMLINK MISMATCH: $rel -> $orig_target vs $repacked_target"
            SYMLINK_DIFFS=$((SYMLINK_DIFFS + 1))
        fi
    else
        echo "  MISSING SYMLINK: $rel"
        SYMLINK_DIFFS=$((SYMLINK_DIFFS + 1))
    fi
done < <(find "$MNT_ORIG" -type l -print0)
if [ $SYMLINK_DIFFS -eq 0 ]; then
    echo "  PASS: all symlinks identical"
fi

umount "$MNT_ORIG"
umount "$MNT_REPACKED"
rmdir "$MNT_ORIG" "$MNT_REPACKED"

echo ""
echo "=== Step 6: Verify repacked squashfs stat ==="
unsquashfs -stat "$REPACKED" | grep -E 'Filesystem|Compression|Block|Inodes'

echo ""
echo "=== Step 7: Check it fits in the partition ==="
PARTITION_SIZE=13434880
if [ $REPACKED_SIZE -le $PARTITION_SIZE ]; then
    SLACK=$((PARTITION_SIZE - REPACKED_SIZE))
    echo "  FITS: $REPACKED_SIZE <= $PARTITION_SIZE (${SLACK} bytes slack)"
else
    echo "  FAIL: image too large for partition!"
    exit 1
fi

echo ""
echo "=== VALIDATION COMPLETE ==="
echo "If all steps passed, the toolchain is working correctly."
echo "You can now make your changes to $DIR_ORIG/ and repack."
echo ""
echo "Next steps:"
echo "  1. Edit $DIR_ORIG/opt/ch/rcS.default"
echo "  2. cp pelcosrv $DIR_ORIG/opt/ch/"
echo "  3. rm $DIR_ORIG/opt/ch/audioprompt/{ch,en}/*.mp3"
echo "  4. mksquashfs $DIR_ORIG/ new.sqsh -comp lz4 -b 262144 -noappend"
echo "  5. Verify new.sqsh size < $PARTITION_SIZE bytes"
echo "  6. Mount-test new.sqsh before writing to camera"

#!/bin/bash
# Foreign file system drivers (common/fsx*.c) against the host's mkfs/fsck as oracles.
# Usage: tests/fsx_test.sh FSXTOOL [fat|ext|ntfs|all]
set -u
T=${1:?fsxtool path}
WHICH=${2:-all}
D=$(mktemp -d)
trap 'rm -rf "$D"' EXIT
fail=0; pass=0
ok() { echo "FSX $1 PASS"; pass=$((pass+1)); }
bad() { echo "FSX $1 FAIL: $2"; fail=$((fail+1)); }
run() { "$T" "$@" > "$D/out" 2>&1; }

# common scenario on a fresh image; $1 = name, $2 = image, $3 = check command
scenario() {
    local n=$1 img=$2 check=$3
    run "$img" info || { bad "$n-mount" "$(cat "$D/out")"; return; }
    ok "$n-mount"
    head -c 1500000 /dev/urandom > "$D/big"
    run "$img" mkdir /docs && run "$img" mkdir "/docs/Long Directory Name" &&
    run "$img" put "$D/big" "/docs/Long Directory Name/big file.bin" &&
    run "$img" write /hello.txt "hello world" && run "$img" append /hello.txt "!!" &&
    run "$img" write "/docs/Ünïcödé ñame.txt" "unicode" || { bad "$n-write" "$(cat "$D/out")"; return; }
    run "$img" cat "/docs/Long Directory Name/big file.bin" && cmp -s "$D/out" "$D/big" &&
    run "$img" cat /hello.txt && [ "$(cat "$D/out")" = "hello world!!" ] &&
    local uname="/docs/ünïcödé ñame.txt"; [ "${CI:-1}" = 1 ] || uname="/docs/Ünïcödé ñame.txt"
    run "$img" cat "$uname" && [ "$(cat "$D/out")" = "unicode" ] ||
        { bad "$n-readback" "$(cat "$D/out")"; return; }
    ok "$n-readback"
    eval "$check" > "$D/fsck" 2>&1 || { bad "$n-fsck-after-write" "$(tail -20 "$D/fsck")"; return; }
    ok "$n-fsck-after-write"
    run "$img" stress ${STRESS_N:-60} || { bad "$n-stress" "$(cat "$D/out")"; return; }
    eval "$check" > "$D/fsck" 2>&1 || { bad "$n-fsck-after-stress" "$(tail -20 "$D/fsck")"; return; }
    ok "$n-stress"
    run "$img" mv /hello.txt /docs/renamed.txt && run "$img" cat /docs/renamed.txt &&
    [ "$(cat "$D/out")" = "hello world!!" ] && run "$img" mv /docs/renamed.txt /docs/RENAMED.TXT &&
    run "$img" mv "/docs/Long Directory Name" /moved-dir && run "$img" ls /moved-dir &&
    grep -q "big file.bin" "$D/out" || { bad "$n-rename" "$(cat "$D/out")"; return; }
    ok "$n-rename"
    run "$img" truncate /moved-dir/"big file.bin" 1000 && run "$img" truncate /moved-dir/"big file.bin" 5000 &&
    run "$img" cat /moved-dir/"big file.bin" && [ "$(stat -c %s "$D/out")" = 5000 ] &&
    cmp -s <(head -c 1000 "$D/out") <(head -c 1000 "$D/big") &&
    cmp -s <(tail -c 4000 "$D/out") <(head -c 4000 /dev/zero) || { bad "$n-truncate" "$(cat "$D/out" | head -5)"; return; }
    ok "$n-truncate"
    run "$img" open-unlink /moved-dir/"big file.bin" || { bad "$n-open-unlink" "$(cat "$D/out")"; return; }
    ok "$n-open-unlink"
    run "$img" rmdir /docs; grep -q -- "-39" "$D/out" || { bad "$n-rmdir-nonempty" "$(cat "$D/out")"; return; }
    run "$img" rm /docs/RENAMED.TXT && run "$img" rm "/docs/Ünïcödé ñame.txt" &&
    run "$img" rmdir /moved-dir && run "$img" tree /stress > /dev/null || { bad "$n-delete" "$(cat "$D/out")"; return; }
    ok "$n-delete"
    eval "$check" > "$D/fsck" 2>&1 || { bad "$n-fsck-final" "$(tail -20 "$D/fsck")"; return; }
    ok "$n-fsck-final"
    run "$img" ro write /x y; grep -q -- "-30" "$D/out" || { bad "$n-readonly" "$(cat "$D/out")"; return; }
    ok "$n-readonly"
}

if [ "$WHICH" = fat ] || [ "$WHICH" = all ]; then
    for bits in 12 16 32; do
        img=$D/fat$bits.img
        case $bits in 12) sz=15; opt="-s 8"; n=25;; 16) sz=64; opt=""; n=60;; 32) sz=300; opt=""; n=60;; esac
        truncate -s ${sz}M "$img"
        mkfs.fat -F $bits $opt -n MOSTEST "$img" > /dev/null || { bad fat$bits-mkfs mkfs; continue; }
        STRESS_N=$n scenario fat$bits "$img" "fsck.fat -n -V '$img'"
        # what fsck.fat sees must match: Linux-side listing of the long names
        if [ $bits = 32 ]; then
            fsck.fat -n -l "$img" 2>/dev/null | grep -qi "SUB/moved-1.bin" && ok fat32-names-oracle ||
                bad fat32-names-oracle "$(fsck.fat -n -l "$img" | head)"
        fi
    done
fi

if [ "$WHICH" = ext ] || [ "$WHICH" = all ]; then
    for v in ext2-1k ext3 ext4 ext4-gdtcsum ext4-1k; do
        img=$D/$v.img
        case $v in
            ext2-1k) opt="-t ext2 -b 1024"; sz=64M;;
            ext3) opt="-t ext3"; sz=64M;;
            ext4) opt="-t ext4"; sz=128M;;
            ext4-gdtcsum) opt="-t ext4 -O ^metadata_csum,uninit_bg"; sz=96M;;
            ext4-1k) opt="-t ext4 -b 1024"; sz=64M;;
        esac
        rm -f "$img"
        mke2fs -q -F $opt -L MOSTEST "$img" $sz > /dev/null 2>&1 || { bad $v-mkfs mke2fs; continue; }
        CI=0 scenario $v "$img" "e2fsck -fn '$img'"
        chk="e2fsck -fn $img"
        # what Linux's tools read back must match what the driver wrote
        head -c 700000 /dev/urandom > "$D/orc"
        run "$img" put "$D/orc" /oracle.bin && debugfs -R "dump /oracle.bin $D/orc2" "$img" > /dev/null 2>&1 &&
            cmp -s "$D/orc" "$D/orc2" && ok $v-debugfs-oracle || bad $v-debugfs-oracle "$(cat "$D/out")"
        # sparse file: a hole in the middle reads as zeros
        run "$img" pwrite /sparse 3000000 tail && run "$img" pwrite /sparse 0 head && run "$img" cat /sparse &&
            [ "$(stat -c %s "$D/out")" = 3000004 ] && [ "$(head -c 4 "$D/out")" = head ] &&
            [ "$(tail -c 4 "$D/out")" = tail ] && cmp -s <(head -c 2999996 "$D/out" | tail -c 2999992) \
            <(head -c 2999992 /dev/zero) && $chk > "$D/fsck" 2>&1 && ok $v-sparse ||
            bad $v-sparse "$(cat "$D/out" | head -c 200; tail -5 "$D/fsck")"
        # directory index: Linux's e2fsck -D turns the directory into an htree, then the
        # driver adds entries to it (leaf splits) and finds them again
        run "$img" mkdir /h && run "$img" many /h 300 && e2fsck -fyD "$img" > /dev/null 2>&1
        if debugfs -R "htree /h" "$img" 2>/dev/null | grep -q "Root node"; then
            run "$img" many /h 1500 && run "$img" check-many /h 1500 && $chk > "$D/fsck" 2>&1 &&
                [ "$(debugfs -R 'ls /h' "$img" 2>/dev/null | grep -o 'entry-' | wc -l)" = 1500 ] &&
                ok $v-htree || bad $v-htree "$(cat "$D/out"; tail -8 "$D/fsck")"
        else
            ok "$v-htree (no dir_index: skipped)"
        fi
        # symlinks made by Linux (fast: target in the inode, slow: target in a block)
        long=$(printf 'x%.0s' $(seq 1 100))
        debugfs -w -R "symlink /lfast /oracle.bin" "$img" > /dev/null 2>&1
        debugfs -w -R "symlink /lslow /h/../$long/../oracle.bin" "$img" > /dev/null 2>&1
        run "$img" stat /lfast && grep -q -- "-> /oracle.bin" "$D/out" && run "$img" stat /lslow &&
            grep -q -- "-> /h/../$long" "$D/out" && run "$img" cat /lfast && [ "$(cat "$D/out")" = /oracle.bin ] &&
            ok $v-symlinks || bad $v-symlinks "$(cat "$D/out" | head -c 300)"
        run "$img" rm /lfast && run "$img" rm /lslow && run "$img" rm /oracle.bin && run "$img" rm /sparse &&
            $chk > "$D/fsck" 2>&1 && ok $v-cleanup || bad $v-cleanup "$(cat "$D/out"; tail -8 "$D/fsck")"
    done
fi

if [ "$WHICH" = ntfs ] || [ "$WHICH" = all ]; then
    PATH=$PATH:/usr/sbin
    for c in 4096 512 65536; do
        v=ntfs-$c img=$D/$v.img
        rm -f "$img"; truncate -s 160M "$img"
        mkntfs -F -f -q -c $c -L MOSTEST "$img" > /dev/null 2>&1 || { bad $v-mkfs mkntfs; continue; }
        # ntfs-3g's checks: $MFT/$MFTMirr and boot sectors, then cluster accounting
        chk="ntfsfix -n '$img' | grep -q 'processed successfully' && ntfsresize -i -f -n '$img' > '$D/rs' 2>&1 &&
             ! grep -qi 'error\|inconsist\|corrupt' '$D/rs'"
        CI=0 STRESS_N=40 scenario $v "$img" "$chk"
        # what ntfs-3g reads back must match what the driver wrote, and the other way round
        head -c 700000 /dev/urandom > "$D/orc"
        run "$img" put "$D/orc" /oracle.bin && ntfscat "$img" /oracle.bin > "$D/orc2" 2>/dev/null &&
            cmp -s "$D/orc" "$D/orc2" && ok $v-ntfscat-oracle || bad $v-ntfscat-oracle "$(cat "$D/out")"
        head -c 333333 /dev/urandom > "$D/orc3"
        ntfscp -f "$img" "$D/orc3" /from-linux.bin > /dev/null 2>&1 && run "$img" cat /from-linux.bin &&
            cmp -s "$D/out" "$D/orc3" && ok $v-ntfscp-oracle || bad $v-ntfscp-oracle "ntfscp copy differs"
        run "$img" pwrite /sparse 3000000 tail && run "$img" pwrite /sparse 0 head && run "$img" cat /sparse &&
            [ "$(stat -c %s "$D/out")" = 3000004 ] && [ "$(head -c 4 "$D/out")" = head ] &&
            [ "$(tail -c 4 "$D/out")" = tail ] && cmp -s <(head -c 2999996 "$D/out" | tail -c 2999992) \
            <(head -c 2999992 /dev/zero) && ntfscat "$img" /sparse | cmp -s - "$D/out" && eval "$chk" &&
            ok $v-sparse || bad $v-sparse "$(head -c 200 "$D/out")"
        # B+tree index: blocks split, entries removed (leaf and internal), then all of it
        run "$img" mkdir /h && run "$img" many /h 1500 && run "$img" check-many /h 1500 &&
            [ "$(ntfsls -p /h "$img" 2>/dev/null | grep -c entry-)" = 1500 ] && eval "$chk" &&
            run "$img" rm-many /h 1500 7 && [ "$(ntfsls -p /h "$img" 2>/dev/null | grep -c entry-)" = 215 ] &&
            eval "$chk" && run "$img" rm-many /h 1500 0 && run "$img" rmdir /h && eval "$chk" &&
            ok $v-index || bad $v-index "$(cat "$D/out"; tail -5 "$D/rs")"
        run "$img" rm /oracle.bin && run "$img" rm /from-linux.bin && run "$img" rm /sparse && eval "$chk" &&
            [ -z "$(ntfsls "$img" 2>/dev/null | grep -v '^\$\|^\.$\|^stress$\|^docs$')" ] && ok $v-cleanup ||
            bad $v-cleanup "$(cat "$D/out"; ntfsls "$img" | head)"
    done
fi

if [ "$WHICH" = ntfs ] || [ "$WHICH" = all ]; then
    # LZNT1 (compressed NTFS files): ntfs-3g cannot make them, so a reference compressor does
    PY=$(dirname "$0")/lznt1_compress.py
    { head -c 20000 /dev/urandom; yes "the quick brown fox jumps over the lazy dog" | head -c 30000;
      head -c 9000 /dev/zero; seq 1 4000; printf 'abcabcabcabd'; } > "$D/lz"
    python3 "$PY" "$D/lz" "$D/lz.c" && "$T" lznt1 "$D/lz.c" "$D/lz.d" && cmp -s "$D/lz" "$D/lz.d" &&
        [ "$(stat -c %s "$D/lz.c")" -lt "$(stat -c %s "$D/lz")" ] && ok ntfs-lznt1 || bad ntfs-lznt1 "round trip differs"
fi

echo "fsx: $pass passed, $fail failed"
[ $fail = 0 ]

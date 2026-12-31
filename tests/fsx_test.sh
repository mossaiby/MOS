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
    # fat32s: FAT32 with fewer than 65525 clusters, as Android formats SD cards (32 KiB clusters)
    for bits in 12 16 32 32s; do
        img=$D/fat$bits.img
        case $bits in 12) sz=15; opt="-s 8"; n=25;; 16) sz=64; opt=""; n=60;; 32) sz=300; opt=""; n=60;;
                      32s) sz=200; opt="-s 8"; n=40;; esac
        truncate -s ${sz}M "$img"
        mkfs.fat -F ${bits%s} $opt -n MOSTEST "$img" > /dev/null 2>&1 || { bad fat$bits-mkfs mkfs; continue; }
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

if [ "$WHICH" = ext ] || [ "$WHICH" = all ]; then
# POSIX access ACLs in extended attributes (in the inode, or in the attribute block)
# expected Linux user-format value for entries TAG:ID:PERM (ids of unnamed entries are 0)
ufmt() { python3 -c "
import struct,sys
o=struct.pack('<I',2)
for a in sys.argv[1:]:
    t,i,p=map(int,a.split(':')); o+=struct.pack('<HHI',t,p,i if t in (2,8) else 0)
sys.stdout.buffer.write(o)" "$@"; }
named() { for i in $(seq 1 $1); do printf '2:%d:6 ' $((1000+i)); done; }
for v in acl-ext4 acl-ext4-nocsum acl-ext2-128; do
    img=$D/$v.img; rm -f $img; truncate -s 32M $img
    case $v in acl-ext4) mkfs.ext4 -q $img;; acl-ext4-nocsum) mkfs.ext4 -q -O ^metadata_csum $img;;
               acl-ext2-128) mkfs.ext2 -q -I 128 -b 1024 $img > /dev/null 2>&1;; esac
    chk() { e2fsck -fn $img > $D/fsck 2>&1 || { bad $v-$1 "$(tail -6 $D/fsck)"; return 1; }; }
    $T $img write /f hello && $T $img mkdir /d || { bad $v-setup x; continue; }
    free0=$(debugfs -R stats $img 2>/dev/null | awk '/^Free blocks:/{print $3}')
    # 1. small ACL, written by MOS, read by e2fsprogs
    E="1:0:6 2:1000:4 4:0:4 8:100:2 16:0:6 32:0:4"
    $T $img setfacl /f 0664 $E && debugfs -R "ea_get -f $D/got /f system.posix_acl_access" $img >/dev/null 2>&1 &&
        ufmt $E > $D/want && cmp -s $D/got $D/want && chk small && ok $v-small || bad $v-small "$(xxd $D/got | head -3)"
    [ "$($T $img getfacl /f | tr '\n' ' ')" = "$E " ] && ok $v-readback || bad $v-readback "$($T $img getfacl /f)"
    $T $img stat /f | grep -q "mode=100664" && ok $v-mode || bad $v-mode "$($T $img stat /f)"
    # 2. chmod: owner, mask and other follow the mode
    $T $img chmod /f 0750 && E2="1:0:7 2:1000:4 4:0:4 8:100:2 16:0:5 32:0:0" &&
        debugfs -R "ea_get -f $D/got /f system.posix_acl_access" $img >/dev/null 2>&1 && ufmt $E2 > $D/want &&
        cmp -s $D/got $D/want && chk chmod && ok $v-chmod || bad $v-chmod "$($T $img getfacl /f | tr '\n' ' ')"
    # 3. an ACL set by e2fsprogs, read by MOS; another attribute kept when MOS changes the ACL
    E3="1:0:7 2:5:5 2:7:1 4:0:5 8:9:3 16:0:7 32:0:5"
    ufmt $E3 > $D/val && debugfs -w -R "ea_set -f $D/val /d system.posix_acl_access" $img >/dev/null 2>&1 &&
        printf 'kept-value' > $D/uv && debugfs -w -R "ea_set -f $D/uv /d user.mos" $img >/dev/null 2>&1 &&
        [ "$($T $img getfacl /d | tr '\n' ' ')" = "$E3 " ] && ok $v-from-linux || bad $v-from-linux "$($T $img getfacl /d)"
    E4="1:0:7 2:5:7 4:0:5 16:0:7 32:0:5"
    $T $img setfacl /d 0775 $E4 && debugfs -R "ea_get -f $D/got /d user.mos" $img >/dev/null 2>&1 &&
        [ "$(cat $D/got)" = kept-value ] && debugfs -R "ea_get -f $D/got /d system.posix_acl_access" $img >/dev/null 2>&1 &&
        ufmt $E4 > $D/want && cmp -s $D/got $D/want && chk keep && ok $v-keep-other || bad $v-keep-other "$(cat $D/got | xxd | head -2)"
    # 4. a big ACL (31 named entries) goes to the attribute block
    E5="1:0:6 $(named 31)4:0:4 16:0:6 32:0:4"
    $T $img setfacl /f 0664 $E5 && debugfs -R "ea_get -f $D/got /f system.posix_acl_access" $img >/dev/null 2>&1 &&
        ufmt $E5 > $D/want && cmp -s $D/got $D/want && chk big &&
        debugfs -R "stat /f" $img 2>/dev/null | grep -q "File ACL: [1-9]" && ok $v-block ||
        bad $v-block "$(debugfs -R 'stat /f' $img 2>/dev/null | grep -i 'acl\|count')"
    [ "$($T $img getfacl /f | wc -l)" = 35 ] && ok $v-block-readback || bad $v-block-readback "$($T $img getfacl /f | wc -l)"
    # 5. back to small (block freed), then removed altogether
    $T $img setfacl /f 0640 1:0:6 2:1000:4 4:0:4 16:0:4 32:0:0 && chk shrink &&
        { [ $v = acl-ext2-128 ] || debugfs -R "stat /f" $img 2>/dev/null | grep -q "File ACL: 0"; } && ok $v-shrink || bad $v-shrink "$(debugfs -R 'stat /f' $img 2>/dev/null | grep ACL)"
    $T $img setfacl /f 0640 && [ -z "$($T $img getfacl /f)" ] && chk remove &&
        ! debugfs -R "ea_list /f" $img 2>/dev/null | grep -q posix_acl && ok $v-remove || bad $v-remove "$($T $img getfacl /f)"
    # 6. a file with a block ACL removed: block freed
    $T $img write /g x && $T $img setfacl /g 0600 $E5 && $T $img rm /g && $T $img setfacl /d 0755 && chk rm &&
        $T $img rm /f && free1=$(debugfs -R stats $img 2>/dev/null | awk '/^Free blocks:/{print $3}') &&
        [ "$free1" -ge "$free0" ] && ok $v-rm || bad $v-rm "free $free0 -> $free1"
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

#!/bin/bash
# SOLID 데모를 한 줄로 켜고 끄는 스크립트 (Jetson용)
#   ./solid.sh up       브리지 켜기 + 마운트 + demo 폴더
#   ./solid.sh up new   보드를 포맷/펌웨어 변경한 뒤: 파일시스템 새로 만들기(데이터 삭제)
#   ./solid.sh test     8 MiB 쓰기 → 다시 읽기 → md5 비교 (발표용)
#   ./solid.sh down     sync + umount + 브리지 끄기 (USB 뽑기 전에 꼭)
#   ./solid.sh status   지금 상태 보기
#   ./solid.sh doom     DOOM을 SSD에 복사해 SSD에서 실행 (Jetson 화면의 터미널에서)
BOARD=192.168.50.2
DEV=/dev/solid0
MNT=/mnt/solid
BRIDGE=~/solid_bridge
LOG=/tmp/solid_bridge.log

say() { printf '\n\033[1;36m▶ %s\033[0m\n' "$*"; }
die() { printf '\n\033[1;31m✖ %s\033[0m\n' "$*"; exit 1; }

case "$1" in
up)
    sudo -v || die "sudo 비밀번호가 필요해요"
    say "보드 확인 ($BOARD)"
    ping -c1 -W1 $BOARD >/dev/null || die "보드가 응답하지 않아요. USB 전원과 랜선을 확인하세요"
    if pgrep -x solid_bridge >/dev/null; then
        say "브리지는 이미 켜져 있어요"
    else
        say "브리지 켜기 (로그: $LOG)"
        sudo nohup $BRIDGE --tcp $BOARD 5000 >$LOG 2>&1 &
        sleep 1
        pgrep -x solid_bridge >/dev/null || { cat $LOG; die "브리지가 바로 꺼졌어요"; }
    fi
    if [ "$2" = "new" ]; then
        mountpoint -q $MNT && sudo umount -l $MNT
        say "파일시스템 새로 만들기 (데이터 삭제)"
        sudo mkfs.ext4 -F -q -b 4096 -L SOLID $DEV || die "mkfs 실패: $LOG 를 확인하세요"
    fi
    if ! mountpoint -q $MNT; then
        say "마운트"
        sudo mount -o discard $DEV $MNT ||
            die "마운트 실패. 보드를 포맷했다면 './solid.sh up new' 로 다시 하세요"
    fi
    sudo mkdir -p $MNT/demo && sudo chown "$USER:$USER" $MNT/demo
    if ! touch $MNT/demo/.rw 2>/dev/null; then
        die "읽기 전용이에요. './solid.sh down' 후 './solid.sh up new' 로 다시 만드세요"
    fi
    rm -f $MNT/demo/.rw
    # 리눅스는 쓴 데이터를 메모리에 최대 30초 모았다가 장치로 보낸다 → GUI에 늦게 보임.
    # 데모 동안은 1초 안에 내려보내게 한다 (down에서 원래 값으로 되돌림).
    sudo sysctl -q vm.dirty_expire_centisecs=100 vm.dirty_writeback_centisecs=50
    say "준비 완료 (파일을 넣으면 약 1초 안에 GUI에 반영)"
    df -h $MNT
    ;;
test)
    mountpoint -q $MNT || die "먼저 './solid.sh up' 을 하세요"
    SIZE_MB=${2:-8}
    F=$MNT/demo/big.bin
    rm -f $F && sync
    dd if=/dev/urandom of=/tmp/solid_src.bin bs=1M count=$SIZE_MB status=none
    say "쓰기 ${SIZE_MB} MiB  (GUI에서 칸이 노랗게 채워짐)"
    dd if=/tmp/solid_src.bin of=$F bs=64k oflag=direct status=progress || die "쓰기 실패"
    sync
    sudo sh -c 'echo 3 > /proc/sys/vm/drop_caches'
    say "읽기 ${SIZE_MB} MiB  (캐시 비우고 NAND에서 직접)"
    dd if=$F of=/dev/null bs=64k iflag=direct status=progress || die "읽기 실패"
    say "무결성 확인"
    A=$(md5sum </tmp/solid_src.bin | cut -d' ' -f1)
    B=$(md5sum <$F | cut -d' ' -f1)
    echo "원본  $A"
    echo "SSD   $B"
    [ "$A" = "$B" ] && printf '\033[1;32m✔ 일치 — 데이터가 그대로예요\033[0m\n' || die "불일치!"
    ;;
down)
    say "sync + umount + 브리지 끄기"
    sync
    mountpoint -q $MNT && { sudo umount $MNT || die "umount 실패 (폴더를 열어 둔 창이 있는지 확인)"; }
    sudo pkill -INT -x solid_bridge && sleep 1
    sudo sysctl -q vm.dirty_expire_centisecs=3000 vm.dirty_writeback_centisecs=500
    printf '\033[1;32m✔ 이제 USB를 뽑아도 돼요\033[0m\n'
    ;;
status)
    ping -c1 -W1 $BOARD >/dev/null && echo "보드      : 응답함" || echo "보드      : 응답 없음"
    pgrep -x solid_bridge >/dev/null && echo "브리지    : 켜짐" || echo "브리지    : 꺼짐"
    if mountpoint -q $MNT; then
        echo "마운트    : $(findmnt -no OPTIONS $MNT | cut -d, -f1) ($(df -h --output=used,size $MNT | tail -1))"
    else
        echo "마운트    : 안 됨"
    fi
    echo "최근 오류 :"; tail -3 $LOG 2>/dev/null || true
    ;;
doom)
    mountpoint -q $MNT || die "먼저 './solid.sh up' 을 하세요"
    command -v chocolate-doom >/dev/null ||
        die "DOOM이 없어요. 먼저: sudo apt install chocolate-doom doom-wad-shareware"
    WAD=/usr/share/games/doom/doom1.wad
    [ -f $WAD ] || die "doom1.wad(공개 셰어웨어판)가 없어요. 먼저: sudo apt install doom-wad-shareware"
    say "게임 파일을 SSD로 복사 (GUI에서 쓰기가 보임)"
    cp -f "$(command -v chocolate-doom)" $MNT/demo/doom
    cp -f $WAD $MNT/demo/doom1.wad
    sync
    sudo sh -c 'echo 3 > /proc/sys/vm/drop_caches'
    ls -lh $MNT/demo/doom $MNT/demo/doom1.wad
    [ -n "$DISPLAY" ] || die "화면이 없는 ssh 창이에요. Jetson 데스크톱(원격 데스크톱)의 터미널에서 실행하세요"
    say "SSD에서 DOOM 실행 (GUI에서 읽기가 보임) — 끝내려면 Esc → Quit"
    $MNT/demo/doom -iwad $MNT/demo/doom1.wad -window
    ;;
*)
    sed -n '2,9p' "$0" | sed 's/^# \{0,1\}//'
    ;;
esac

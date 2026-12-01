#!/bin/bash
# Jetson에서 실행: linux/driver + linux/bridge(--tcp) ↔ F429ZI 시험 펌웨어 (tests/tcp_f429)
# 주의: /dev/solid0 의 앞 64 Page 를 덮어쓴다
#   bash jetson_run.sh        빌드 → 연결 확인 → /dev/solid0 쓰기·읽기 비교
#   bash jetson_run.sh stop   브리지·드라이버·임시 IP 정리
#   IF=eth0 bash jetson_run.sh   유선 LAN 이름을 직접 지정
# 커널 설정은 재부팅하면 사라지는 것만 쓴다 (ip addr add, insmod).
cd "$(dirname "$(readlink -f "$0")")/../.." || exit 1     # 저장소 루트
BOARD=192.168.50.2; ME=192.168.50.3; CAP=512
die() { echo "FAIL: $*"; exit 1; }

if [ "$1" = stop ]; then
    sudo pkill -x solid_bridge; sleep 1; sudo rmmod solid 2>/dev/null
    for i in $(ip -o addr show | awk -v a="$ME/24" '$4==a{print $2}'); do sudo ip addr del $ME/24 dev "$i"; done
    echo "정리 완료"; exit 0
fi

echo "== Jetson: $(tr -d '\0' < /proc/device-tree/model) / $(uname -r)"
[ -n "$IF" ] || IF=$(ip -br link | awk '$1 ~ /^e/ && $2 == "UP" {print $1; exit}')
[ -n "$IF" ] || die "유선 LAN을 찾지 못함"
ip -o addr show dev "$IF" | grep -q "$ME/" || sudo ip addr add $ME/24 dev "$IF" || die "IP 추가"
echo "== LAN $IF 에 $ME 추가"
ping -c 2 -W 1 -I $ME $BOARD > /dev/null || die "보드 ping 응답 없음"
echo "PASS ping $BOARD"

mkdir -p build/tcp_f429 || exit 1
OUT=build/tcp_f429
gcc -O2 -Wall -Iinclude -Ilinux/include linux/bridge/bridge.c -o $OUT/solid_bridge || die "브리지 빌드"
echo "PASS 브리지 빌드"
KDIR=/lib/modules/$(uname -r)/build
[ -e "$KDIR/Makefile" ] || die "커널 헤더 없음 ($KDIR). 커널 모듈을 빌드할 수 없음"
make -s -C "$KDIR" M="$PWD/linux/driver" modules > $OUT/build.log 2>&1 || { tail -15 $OUT/build.log; die "드라이버 빌드"; }
echo "PASS 드라이버 빌드"

sudo pkill -x solid_bridge && sleep 1
lsmod | grep -q '^solid ' && { sudo rmmod solid || die "기존 드라이버를 내리지 못함"; }
sudo modprobe -q blk_mq 2>/dev/null
sudo insmod linux/driver/solid.ko capacity_blocks=$CAP allow_writes=1 || { sudo dmesg | tail -5; die "insmod"; }
sudo sh -c "nohup ./build/tcp_f429/solid_bridge --tcp $BOARD 5000 > build/tcp_f429/bridge.log 2>&1 &"
sleep 2
pgrep -x solid_bridge > /dev/null || { cat $OUT/bridge.log; die "브리지 실행"; }
echo "PASS 드라이버 + 브리지 (--tcp $BOARD 5000)"

N=64
head -c $((N * 2048)) /dev/urandom > $OUT/w.bin
sudo timeout 120 dd if=$OUT/w.bin of=/dev/solid0 bs=2048 oflag=direct conv=notrunc 2> $OUT/dd_w.log || { cat $OUT/dd_w.log $OUT/bridge.log; die "dd 쓰기"; }
sudo timeout 120 dd if=/dev/solid0 of=$OUT/r.bin bs=2048 count=$N iflag=direct 2> $OUT/dd_r.log || { cat $OUT/dd_r.log $OUT/bridge.log; die "dd 읽기"; }
echo "쓰기: $(tail -1 $OUT/dd_w.log)"
echo "읽기: $(tail -1 $OUT/dd_r.log)"
cmp $OUT/w.bin $OUT/r.bin && echo "ALL PASS: /dev/solid0 에 쓴 $N Page 를 읽어 모두 일치" || die "데이터 불일치"

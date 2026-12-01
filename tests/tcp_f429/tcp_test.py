"""F429ZI TCP 시험 (linux/bridge/bridge.c 와 같은 방식: 명령마다 새 연결, 2 KiB)

  python tcp_test.py [--ip 192.168.50.2] [--port 5000] [--pages 16] [--rounds 3] [--source 192.168.50.1] [--keep]
  --keep : 연결 하나를 계속 쓴다 (브리지와 다른 방식, 속도 비교용)
"""
import argparse
import os
import socket
import struct
import time

SIZE = 2048
WRITE, READ = 1, 2


def recv_all(s, n):
    data = b""
    while len(data) < n:
        part = s.recv(n - len(data))
        if not part:
            raise ConnectionError("연결이 끊김")
        data += part
    return data


class Client:
    def __init__(self, ip, port, keep, source):
        self.addr, self.keep, self.sock, self.cid = (ip, port), keep, None, 0
        self.source = (source, 0) if source else None

    def command(self, op, lba, data=b"", nlb=0):
        self.cid = (self.cid + 1) & 0xFFFF
        s = self.sock or socket.create_connection(self.addr, timeout=20, source_address=self.source)
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        try:
            s.sendall(struct.pack("<BHQH", op, self.cid, lba, nlb) + data)
            cid, status = struct.unpack("<HH", recv_all(s, 4))
            if cid != self.cid:
                raise ValueError(f"CID {cid} != {self.cid}")
            out = recv_all(s, SIZE) if op == READ and status == 0 else b""
        finally:
            if self.keep:
                self.sock = s
            else:
                s.close()
        return status, out


def main():
    a = argparse.ArgumentParser()
    a.add_argument("--ip", default="192.168.50.2")
    a.add_argument("--port", type=int, default=5000)
    a.add_argument("--pages", type=int, default=16)
    a.add_argument("--rounds", type=int, default=3)
    a.add_argument("--source", default="", help="PC 쪽 출발 IP (SkipAsSource로 추가했으면 필요)")
    a.add_argument("--keep", action="store_true")
    a = a.parse_args()
    c = Client(a.ip, a.port, a.keep, a.source)
    fails = 0

    def check(name, ok, detail=""):
        nonlocal fails
        fails += not ok
        print(("PASS " if ok else "FAIL ") + name, detail)

    expect = {}
    wt = rt = 0.0
    bad = 0
    for r in range(a.rounds):                       # 덮어쓰기 포함
        for lba in range(a.pages):
            expect[lba] = os.urandom(SIZE)
            t = time.perf_counter()
            status, _ = c.command(WRITE, lba, expect[lba])
            wt += time.perf_counter() - t
            bad += status != 0
        for lba in range(a.pages):
            t = time.perf_counter()
            status, data = c.command(READ, lba)
            rt += time.perf_counter() - t
            bad += status != 0 or data != expect[lba]
    n = a.rounds * a.pages
    check("쓰기·읽기 비교", bad == 0, f"({n} Page x 2KiB, 불일치 {bad})")
    print(f"     쓰기 {wt / n * 1e3:.2f} ms/Page = {n * 2 / wt:.0f} KiB/s, "
          f"읽기 {rt / n * 1e3:.2f} ms/Page = {n * 2 / rt:.0f} KiB/s")

    status, _ = c.command(READ, 8192)
    check("범위 밖 주소는 오류", status != 0, f"(0x{status:02X})")
    status, _ = c.command(0x77, 0)
    check("모르는 명령은 오류", status != 0, f"(0x{status:02X})")
    status, data = c.command(READ, 0)
    check("오류 뒤에도 정상 읽기", status == 0 and data == expect[0])
    print("ALL PASS" if fails == 0 else f"{fails} FAILED")
    return fails != 0


raise SystemExit(main())

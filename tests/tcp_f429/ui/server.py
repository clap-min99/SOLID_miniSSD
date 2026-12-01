"""SOLID Mini SSD 화면 (PC에서 실행, 표준 라이브러리만 사용)

  python ui/server.py [--ip 192.168.50.2] [--source 192.168.50.1] [--port 8123]
  브라우저: http://localhost:8123

보드 5000번 포트(브리지와 같은 프로토콜)로 읽고 쓰고, 5001번 포트에서 상태를 읽는다.
"""
import argparse
import json
import os
import random
import socket
import struct
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

SIZE, WRITE, READ = 2048, 1, 2
LPN_COUNT = 8192
HERE = os.path.dirname(os.path.abspath(__file__))
NAMES = {0x00: "성공", 0x10: "잘못된 인자", 0x11: "주소 범위 밖", 0x12: "FTL 준비 안 됨 (포맷 필요)",
         0x13: "쓴 적 없는 주소", 0x14: "공간 부족", 0x40: "모르는 명령"}


class Board:
    def __init__(self, ip, source):
        self.ip, self.source = ip, (source, 0) if source else None
        self.cid, self.lock = 0, threading.Lock()

    def connect(self, port, timeout):
        s = socket.socket()
        s.settimeout(timeout)
        if self.source:
            s.bind(self.source)
        try:
            s.connect((self.ip, port))
        except OSError:
            s.close()
            raise
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        return s

    @staticmethod
    def recv(s, n):
        data = b""
        while len(data) < n:
            part = s.recv(n - len(data))
            if not part:
                raise ConnectionError("연결이 끊김")
            data += part
        return data

    def command(self, op, lba, data=b""):
        with self.lock:
            self.cid = (self.cid + 1) & 0xFFFF
            t = time.perf_counter()
            with self.connect(5000, 20) as s:
                s.sendall(struct.pack("<BHQH", op, self.cid, lba, 0) + data)
                cid, status = struct.unpack("<HH", self.recv(s, 4))
                if cid != self.cid:
                    raise ValueError("CID 불일치")
                out = self.recv(s, SIZE) if op == READ and status == 0 else b""
            return status, out, (time.perf_counter() - t) * 1e3

    def status(self, request=b"S"):
        data = b""
        with self.connect(5001, 25 if request == b"F" else 5) as s:
            s.sendall(request)
            while not data.endswith(b"\n"):
                part = s.recv(8192)
                if not part:
                    break
                data += part
        return json.loads(data)


class Stress(threading.Thread):
    """무작위 덮어쓰기 → 읽어서 비교"""

    def __init__(self, board, base, pages, writes):
        super().__init__(daemon=True)
        self.board, self.base, self.pages, self.writes = board, base, pages, writes
        self.stop = False
        self.info = {"running": True, "writes": 0, "total": writes, "errors": 0, "verified": 0, "mismatch": 0,
                     "max_ms": 0.0, "kib_s": 0.0, "message": ""}

    def run(self):
        i, start, expect = self.info, time.perf_counter(), {}
        try:
            for n in range(self.writes):
                if self.stop:
                    break
                lba = self.base + (n if n < self.pages else random.randrange(self.pages))
                data = os.urandom(SIZE)
                status, _, ms = self.board.command(WRITE, lba, data)
                i["writes"] += 1
                i["max_ms"] = max(i["max_ms"], ms)
                i["kib_s"] = i["writes"] * 2 / (time.perf_counter() - start)
                if status == 0:
                    expect[lba] = data
                else:
                    i["errors"] += 1
                    i["message"] = NAMES.get(status, f"0x{status:02X}")
            for lba, data in expect.items():
                status, out, _ = self.board.command(READ, lba)
                i["verified"] += 1
                i["mismatch"] += status != 0 or out != data
            i["message"] = i["message"] or "완료"
        except Exception as e:                                # 화면에 그대로 보여 준다
            i["message"] = f"중단: {e}"
            i["errors"] += 1
        i["running"] = False


class Handler(BaseHTTPRequestHandler):
    board = None
    stress = None

    def log_message(self, *args):
        pass

    def reply(self, value, code=200):
        body = json.dumps(value, ensure_ascii=False).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path == "/":
            with open(os.path.join(HERE, "index.html"), "rb") as f:
                body = f.read()
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif self.path == "/api/state":
            try:
                state = self.board.status()
                state["online"] = True
            except (OSError, ValueError) as e:
                state = {"online": False, "error": str(e)}
            state["stress"] = Handler.stress.info if Handler.stress else None
            state["ui_ip"] = self.board.source[0] if self.board.source else ""
            self.reply(state)
        else:
            self.reply({"error": "not found"}, 404)

    def do_POST(self):
        try:
            # 다른 사이트의 페이지가 보드에 쓰지 못하게 JSON 요청만 받는다
            if self.headers.get("Content-Type") != "application/json":
                return self.reply({"error": "JSON만 받음"}, 415)
            q = json.loads(self.rfile.read(int(self.headers.get("Content-Length") or 0)) or b"{}")
            if self.path == "/api/write":
                data = q["text"].encode()
                if len(data) > SIZE:
                    return self.reply({"error": "2,048바이트까지"}, 400)
                status, _, ms = self.board.command(WRITE, self.lba(q), data.ljust(SIZE, b"\0"))
                self.reply({"status": status, "name": NAMES.get(status, f"0x{status:02X}"), "ms": ms})
            elif self.path == "/api/read":
                status, data, ms = self.board.command(READ, self.lba(q))
                self.reply({"status": status, "name": NAMES.get(status, f"0x{status:02X}"), "ms": ms,
                            "text": data.rstrip(b"\0").decode("utf-8", "replace")[:300], "hex": data[:32].hex(" ")})
            elif self.path == "/api/flush":
                self.reply({"flush": self.board.status(b"F").get("flush")})
            elif self.path == "/api/stress":
                if Handler.stress and Handler.stress.info["running"]:
                    Handler.stress.stop = True
                    return self.reply({"stopping": True})
                base, pages, writes = int(q["base"]), int(q["pages"]), int(q["writes"])
                if not (0 <= base and 1 <= pages and base + pages <= LPN_COUNT and 1 <= writes <= 100000):
                    return self.reply({"error": "범위 오류"}, 400)
                Handler.stress = Stress(self.board, base, pages, writes)
                Handler.stress.start()
                self.reply({"started": True})
            else:
                self.reply({"error": "not found"}, 404)
        except (OSError, ValueError, KeyError) as e:
            self.reply({"error": f"{type(e).__name__}: {e}"}, 500)

    @staticmethod
    def lba(q):
        lba = int(q["lba"])
        if not 0 <= lba < LPN_COUNT:
            raise ValueError("LBA는 0~8191")
        return lba


a = argparse.ArgumentParser()
a.add_argument("--ip", default="192.168.50.2")
a.add_argument("--source", default="192.168.50.1", help="PC 쪽 출발 IP ('' 이면 자동)")
a.add_argument("--port", type=int, default=int(os.environ.get("PORT", 8123)))
a = a.parse_args()
Handler.board = Board(a.ip, a.source)
print(f"http://localhost:{a.port}", flush=True)
ThreadingHTTPServer(("127.0.0.1", a.port), Handler).serve_forever()

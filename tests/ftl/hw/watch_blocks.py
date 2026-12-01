"""실행 중인 보드의 FTL 상태를 SWD로 읽어 창에 보여 줌.
   py watch_blocks.py COM13   (COM 번호는 장치 관리자의 STLink Virtual COM Port. 창 닫으면 종료)
   주소는 build/ftl_hw.elf에서 nm으로 찾음 → 다시 빌드해도 그대로 동작.
   레이아웃 가정: block_t 16B (ftl_alloc.c), gc G.st 오프셋 12 / G.busy 오프셋 1 (gc.c), l2p uint16 × 8192."""
import os, re, subprocess, sys, threading, time, tkinter as tk

HERE = os.path.dirname(os.path.abspath(__file__))
ELF = os.path.join(HERE, "build", "ftl_hw.elf")
COM = sys.argv[1] if len(sys.argv) > 1 else "COM13"
NBLK, NPAGE, NLPN = 24, 64, 8192
CELL, GAP = 12, 2
STEP = CELL + GAP
LEFT, TOP = 130, 110
GRID_W = NPAGE * STEP
STATE = {0: ("FREE", "#888"), 1: ("OPEN", "#e6b800"), 2: ("CLOSED", "#2bb3c0"),
         3: ("BAD", "#e03c3c"), 4: ("GC중", "#a05ad8")}
VALID, INVALID, EMPTY = "#3cb371", "#e57373", "#2a2a2a"
FONT, BOLD = ("Consolas", 9), ("Consolas", 9, "bold")
FLASH_SEC = 1.0
NOWIN = getattr(subprocess, "CREATE_NO_WINDOW", 0)


def symbols():
    out = subprocess.run(["arm-none-eabi-nm", ELF], capture_output=True, text=True,
                         check=True, creationflags=NOWIN).stdout
    return {m[2]: int(m[0], 16) for m in (l.split() for l in out.splitlines()) if len(m) == 3}


def read(addr, size):
    out = subprocess.run(["STM32_Programmer_CLI", "-q", "-c", "port=SWD", "mode=HOTPLUG",
                          "-r32", hex(addr), hex(size)], capture_output=True, text=True,
                         creationflags=NOWIN).stdout
    words = [int(w, 16) for line in out.splitlines() if re.match(r"0x[0-9A-F]{8} :", line)
             for w in line.split(":", 1)[1].split()]
    return b"".join(w.to_bytes(4, "little") for w in words)


def u(b, off, n):
    return int.from_bytes(b[off:off + n], "little")


class App:
    def __init__(self, root, sym):
        self.root = root
        need = {"blocks": NBLK * 16, "free_count": 2, "G": 36, "l2p": NLPN * 2}
        self.base = min(sym[k] for k in need) & ~3
        self.size = (max(sym[k] + n for k, n in need.items()) - self.base + 3) & ~3
        self.off = {k: sym[k] - self.base for k in need}
        self.latest, self.prev, self.changed = None, None, {}
        self.history, self.gc_marks, self.last_gc = [], [], None
        self.t0 = time.time()
        self.l2p = None

        w = LEFT + GRID_W + 150
        self.gy = TOP + NBLK * STEP + 50          # 그래프 위치
        h = self.gy + 150
        frame = tk.Frame(root, bg="#111")
        frame.pack(fill="both", expand=True)
        self.cv = tk.Canvas(frame, width=w, height=h, bg="#111", highlightthickness=0)
        self.cv.pack(side="left")
        self.log = tk.Text(frame, width=48, bg="#0b0b0b", fg="#ccc", font=FONT, bd=0)
        self.log.pack(side="right", fill="y")
        self.log.tag_config("pass", foreground="#3cb371")
        self.log.tag_config("fail", foreground="#ff6060")
        self.log.insert("end", f"UART {COM} 로그\n")

        c = self.cv
        self.title = c.create_text(10, 14, anchor="w", fill="white", font=("Consolas", 12, "bold"))
        self.sum1 = c.create_text(10, 38, anchor="w", fill="#ddd", font=FONT)
        self.sum2 = c.create_text(10, 56, anchor="w", fill="#ddd", font=FONT)
        self.info = c.create_text(10, 76, anchor="w", fill="#ffd54f", font=FONT,
                                  text="Page 칸을 클릭하면 어떤 LPN 데이터인지 보여 줘요")
        c.create_text(LEFT, TOP - 10, anchor="w", fill="#aaa", font=FONT, text="page 0 → 63")
        c.create_text(LEFT + GRID_W + 10, TOP - 10, anchor="w", fill="#aaa", font=FONT, text="valid  erase")

        self.marks, self.names, self.cells, self.vnums, self.heat, self.enums = [], [], [], [], [], []
        for b in range(NBLK):
            y = TOP + b * STEP
            self.marks.append(c.create_text(4, y + CELL / 2, anchor="w", fill="#ffd54f", font=BOLD))
            c.create_text(18, y + CELL / 2, anchor="w", fill="#ccc", font=FONT, text=f"blk {b:2}")
            self.names.append(c.create_text(68, y + CELL / 2, anchor="w", font=BOLD))
            row = []
            for p in range(NPAGE):
                x = LEFT + p * STEP
                r = c.create_rectangle(x, y, x + CELL, y + CELL, fill=EMPTY, width=0, outline="white")
                c.tag_bind(r, "<Button-1>", lambda e, b=b, p=p: self.click(b, p))
                row.append(r)
            self.cells.append(row)
            x = LEFT + GRID_W + 10
            self.vnums.append(c.create_text(x + 26, y + CELL / 2, anchor="e", fill="#ccc", font=FONT))
            self.heat.append(c.create_rectangle(x + 40, y, x + 80, y + CELL, width=0, fill="#111"))
            self.enums.append(c.create_text(x + 76, y + CELL / 2, anchor="e", fill="white", font=FONT))

        ly = TOP + NBLK * STEP + 10
        for i, (label, col) in enumerate([("valid", VALID), ("invalid(덮어씀)", INVALID), ("빈 Page", EMPTY)]):
            x = LEFT + i * 150
            c.create_rectangle(x, ly, x + CELL, ly + CELL, fill=col, outline="#555")
            c.create_text(x + CELL + 6, ly + CELL / 2, anchor="w", fill="#ccc", font=FONT, text=label)
        c.create_text(LEFT + 470, ly + CELL / 2, anchor="w", fill="#ccc", font=FONT,
                      text="▶ 다음 GC 대상   흰 테두리 = 방금 바뀐 칸   erase 진할수록 많이 지움")

        # 빈 Block 추이 그래프
        self.gx0, self.gx1, self.gh = LEFT, LEFT + GRID_W, 110
        c.create_text(10, self.gy, anchor="nw", fill="#aaa", font=FONT, text="빈 Block\n추이")
        c.create_rectangle(self.gx0, self.gy, self.gx1, self.gy + self.gh, outline="#444")
        for v in (0, 12, 24):
            yy = self.gy + self.gh - v / NBLK * self.gh
            c.create_text(self.gx0 - 4, yy, anchor="e", fill="#777", font=FONT, text=str(v))
        self.gline = c.create_line(0, 0, 0, 0, fill="#4fc3f7", width=2)
        self.gtext = c.create_text(self.gx1, self.gy + self.gh + 12, anchor="e", fill="#777", font=FONT)

        threading.Thread(target=self.poll, daemon=True).start()
        threading.Thread(target=self.uart, daemon=True).start()
        root.after(200, self.redraw)

    # ---------------------------------------------------------------- 데이터
    def poll(self):
        while True:
            raw = read(self.base, self.size)
            self.latest = raw if len(raw) >= self.size else None
            time.sleep(0.1)

    def uart(self):
        try:
            import serial
        except ImportError:
            self.log_line("pyserial 없음 → 'py watch_blocks.py'로 실행하세요\n")
            return
        while True:
            try:
                with serial.Serial(COM, 115200, timeout=0.2) as s:
                    self.log_line(f"{COM} 연결됨\n")
                    while True:
                        data = s.read(256)
                        if data:
                            self.log_line(data.decode("utf-8", "replace").replace("\r", ""))
            except Exception as e:
                self.log_line(f"{COM} 열기 실패 ({e.__class__.__name__}), 3초 뒤 재시도\n")
                time.sleep(3)

    def log_line(self, text):
        def put():
            for line in text.splitlines(True):
                tag = "pass" if "[PASS]" in line else "fail" if "[FAIL]" in line or "FAIL 0" not in line and "FAIL" in line else ""
                self.log.insert("end", line, tag)
            self.log.see("end")
        self.root.after(0, put)

    # ---------------------------------------------------------------- 화면
    def redraw(self):
        raw = self.latest
        if raw is None:
            self.cv.itemconfig(self.title, text="보드 읽는 중... (안 바뀌면 ST-LINK 연결 확인)")
        else:
            self.draw(raw)
        self.root.after(200, self.redraw)

    def draw(self, raw):
        now = time.time()
        c, ob = self.cv, self.off["blocks"]
        free = u(raw, self.off["free_count"], 2)
        g = self.off["G"]
        busy = raw[g + 1]
        calls, reclaimed, moved, mfail, efail = (u(raw, g + 12 + 4 * i, 4) for i in range(5))
        self.l2p = raw[self.off["l2p"]:self.off["l2p"] + NLPN * 2]

        blocks = [raw[ob + i * 16: ob + (i + 1) * 16] for i in range(NBLK)]
        tv = ti = te = programmed = 0
        victim, vbest, emax = None, -1, max(1, max(u(b, 8, 4) for b in blocks))
        for i, b in enumerate(blocks):
            st, wp, valid, erase = b[12], b[13], b[14], u(b, 8, 4)
            if st != 3:
                tv += valid; ti += wp - valid; te += NPAGE - wp
            programmed += wp + NPAGE * max(0, erase - 1)   # 회수되는 Block은 항상 꽉 찬 상태
            if st == 2 and wp - valid > vbest:              # Greedy: invalid 최다 CLOSED
                victim, vbest = i, wp - valid
        host = programmed - moved
        waf = programmed / host if host > 0 else 0

        state = "  ■ GC 실행 중" if busy else ""
        c.itemconfig(self.title, text=f"SOLID FTL (chip 0)   빈 Block {free}/{NBLK}   {time.strftime('%H:%M:%S')}{state}")
        c.itemconfig(self.sum1, text=f"Page   valid {tv:5}   invalid {ti:5}   빈 {te:5}        "
                                     f"Host 쓰기 {host:6}   NAND 쓰기 {programmed:6}   WAF {waf:4.2f}")
        c.itemconfig(self.sum2, text=f"GC     실행 {calls:4}회   회수 Block {reclaimed:4}   옮긴 Page {moved:5}   "
                                     f"이동 실패 {mfail}   Erase 실패 {efail}")

        for i, b in enumerate(blocks):
            vmap, erase = u(b, 0, 8), u(b, 8, 4)
            st, wp, valid = b[12], b[13], b[14]
            name, col = STATE.get(st, ("?", "white"))
            c.itemconfig(self.names[i], text=name, fill=col)
            c.itemconfig(self.marks[i], text="▶" if i == victim else "")
            c.itemconfig(self.vnums[i], text=str(valid))
            k = erase / emax
            c.itemconfig(self.heat[i], fill="#%02x%02x%02x" % (int(40 + 180 * k), int(30 + 60 * k), int(60 + 20 * k)))
            c.itemconfig(self.enums[i], text=str(erase))
            for p in range(NPAGE):
                col = VALID if vmap >> p & 1 else INVALID if p < wp else EMPTY
                key = (i, p)
                if self.prev is not None and self.prev.get(key) != col:
                    self.changed[key] = now
                c.itemconfig(self.cells[i][p], fill=col,
                             width=2 if now - self.changed.get(key, 0) < FLASH_SEC else 0)
                self.prev_set(key, col)

        # 그래프
        if self.last_gc is not None and calls > self.last_gc:
            self.gc_marks.append(now)
        self.last_gc = calls
        self.history.append((now, free))
        span = max(60.0, now - self.history[0][0])
        x = lambda t: self.gx0 + (t - self.history[0][0]) / span * (self.gx1 - self.gx0)
        y = lambda v: self.gy + self.gh - v / NBLK * self.gh
        pts = [coord for t, v in self.history for coord in (x(t), y(v))]
        if len(pts) >= 4:
            c.coords(self.gline, *pts)
        c.delete("gcmark")
        for t in self.gc_marks:
            c.create_line(x(t), self.gy, x(t), self.gy + self.gh, fill="#a05ad8", tags="gcmark")
        c.itemconfig(self.gtext, text=f"보라 세로줄 = GC 실행   {int(span)}초 구간")

    def prev_set(self, key, col):
        if self.prev is None:
            self.prev = {}
        self.prev[key] = col

    def click(self, b, p):
        if self.l2p is None:
            return
        ppn = b * NPAGE + p               # chip 0: ftl_alloc.c의 PPN 계산과 같음
        lpns = [i for i in range(NLPN) if u(self.l2p, i * 2, 2) == ppn]
        col = self.prev.get((b, p)) if self.prev else None
        if lpns:
            msg = f"blk {b} page {p} (PPN {ppn}) → LPN {lpns[0]} 의 최신 데이터"
        elif col == INVALID:
            msg = f"blk {b} page {p} (PPN {ppn}) → 덮어써진 옛 데이터 (매핑표에서 가리키는 LPN 없음)"
        else:
            msg = f"blk {b} page {p} (PPN {ppn}) → 빈 Page"
        self.cv.itemconfig(self.info, text=msg)


if __name__ == "__main__":
    root = tk.Tk()
    root.title("SOLID FTL Block Viewer")
    root.configure(bg="#111")
    App(root, symbols())
    root.mainloop()

"""SOLID Mini SSD 발표용 실시간 모니터.

SWD로 보드 RAM과 클럭 레지스터를 읽기만 한다 (보드에 쓰지 않음).
팀 GUI(watch_live.py)의 SWD/ELF 함수를 그대로 쓴다.
'성능 비교' 탭의 "지금 직접 측정"만 TCP로 보드와 통신한다 (읽은 내용을 같은 자리에 다시 써서 데이터는 그대로).

  py firmware\\nand\\watch_demo.py --elf firmware\\nand\\build\\tcp-2-chip\\solid_stm32_tcp.elf
"""
import argparse
import collections
import pathlib
import queue
import re
import socket
import struct
import threading
import time
import tkinter as tk
from tkinter import ttk

import watch_live as wl

HERE = pathlib.Path(__file__).resolve().parent
BLOCKS, PAGES, PPN_STRIDE, LPN_COUNT = wl.BLOCKS, wl.PAGES, wl.PPN_STRIDE, wl.LPN_COUNT
LBA_KIB = 2
CAPACITY_MIB = LPN_COUNT * LBA_KIB / 1024
BOARD = ('192.168.50.2', 5000)

# 단계별 성능 (KiB/s). PC→보드 TCP 직접 측정, 빈 장치, 같은 방법(12-08). UART는 이론 최대치.
#   (이름, 설명, 읽기, 쓰기, 근거)
PERF_STEPS = [
    ('UART', 'ST-LINK 가상 COM 115200 bps · 2 KiB/명령', 11, 11, '이론 최대'),
    ('TCP 이더넷', '100 Mbps · SPI 4 MHz · 2~8 KiB/명령', 138, 84, '실측'),
    ('명령 확대', '한 번에 32 KiB', 187, 191, '실측'),
    ('클럭·SPI 상향', 'CPU 64→168 MHz · SPI 4→21 MHz', 535, 560, '실측'),
    ('Block 확대', '칩당 24→80 Block · NAND 6→20 MiB', 610, 580, '실측'),
]
BASE_TCP = PERF_STEPS[1]

FONT = 'Malgun Gothic'
C = {
    'bg': '#0b1220', 'panel': '#121b2f', 'line': '#22304d', 'text': '#e5e7eb', 'muted': '#8b9bb8',
    'read': '#38bdf8', 'write': '#fb923c', 'ok': '#22c55e', 'warn': '#f59e0b', 'err': '#ef4444',
    'valid': '#22c55e', 'invalid': '#ef4444', 'empty': '#273349', 'bad': '#7e22ce', 'fresh': '#fde047',
}
STATE_KO = {0: '빈 Block', 1: '쓰는 중', 2: '가득 참', 3: '불량', 4: 'GC 정리 중'}
OP_KO = {1: '쓰기', 2: '읽기', 3: '저장(FLUSH)', 4: '지우기(TRIM)'}
FRESH_SEC = 1.5
RATE_WINDOW_MS = 1500
HISTORY_SEC = 60
NAND_ERASE_LIMIT = 100_000      # W25N01GV 데이터시트 Erase 보증 횟수


def max_blocks_per_command():
    """include/protocol.h의 TCP 명령당 최대 Block 수 (읽기, 쓰기)."""
    try:
        text = (HERE.parent.parent / 'include' / 'protocol.h').read_text(encoding='utf-8')
        r = int(re.search(r'SSD_TCP_READ_MAX_BLOCKS\s+(\d+)', text)[1])
        w = int(re.search(r'SSD_TCP_WRITE_MAX_BLOCKS\s+(\d+)', text)[1])
        return r, w
    except (OSError, TypeError):
        return None, None


def page_state(sig, p):
    bitmap, state, wp, _v = sig
    return 'bad' if state == 3 else 'valid' if bitmap >> p & 1 else 'invalid' if p < wp else 'empty'


def decode_clocks(pll, cfgr, cr1):
    """RCC/SPI1 레지스터로 실제 동작 중인 CPU, SPI 클럭(MHz)을 계산한다."""
    src = 8.0 if pll & (1 << 22) else 16.0          # Nucleo HSE 8 MHz / HSI 16 MHz
    m, n, p = pll & 0x3F, (pll >> 6) & 0x1FF, ((pll >> 16) & 3) * 2 + 2
    sws = (cfgr >> 2) & 3
    sysclk = src / m * n / p if sws == 2 and m else (8.0 if sws == 1 else 16.0)
    hpre = (cfgr >> 4) & 0xF
    hclk = sysclk / ({8: 2, 9: 4, 10: 8, 11: 16, 12: 64, 13: 128, 14: 256, 15: 512}.get(hpre, 1))
    ppre2 = (cfgr >> 13) & 7
    pclk2 = hclk / (1 << (ppre2 - 3) if ppre2 >= 4 else 1)
    spi = pclk2 / (2 ** (((cr1 >> 3) & 7) + 1))
    return sysclk, spi


# ------------------------------------------------------------------ TCP bench
def _recv_exact(s, n):
    buf = bytearray()
    while len(buf) < n:
        part = s.recv(n - len(buf))
        if not part:
            raise IOError('보드가 연결을 끊었습니다')
        buf += part
    return bytes(buf)


def board_command(op, lba, blocks, data=b'', cid=[0]):
    """Jetson 브리지와 같은 방식: 명령 하나마다 TCP 연결 하나."""
    cid[0] = (cid[0] + 1) & 0xFFFF
    with socket.create_connection(BOARD, timeout=10) as s:
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        s.sendall(struct.pack('<BHQH', op, cid[0], lba, blocks - 1) + data)
        rcid, status = struct.unpack('<HH', _recv_exact(s, 4))
        if rcid != cid[0] or status:
            raise IOError(f'보드 오류 0x{status:04X} (명령 {op}, LBA {lba})')
        return _recv_exact(s, blocks * LBA_KIB * 1024) if op == 2 else b''


def run_bench(sizes, first, count, report):
    """명령 크기별로 읽기 → 같은 내용 다시 쓰기. report(크기, 읽기, 쓰기) 로 결과를 넘긴다."""
    for n in sizes:
        chunks = []
        t = time.perf_counter()
        for lba in range(first, first + count, n):
            chunks.append((lba, board_command(2, lba, n)))
        rd = count * LBA_KIB / (time.perf_counter() - t)
        t = time.perf_counter()
        for lba, data in chunks:
            board_command(1, lba, n, data)
        wr = count * LBA_KIB / (time.perf_counter() - t)
        report(n, rd, wr)
    board_command(3, 0, 1)                      # FLUSH: 다시 쓴 내용을 체크포인트까지 저장


class Demo:
    def __init__(self, root, elf):
        self.root = root
        sym = wl.symbols(elf)
        need = {'blocks': 2 * BLOCKS * 16, 'block_count': 2, 'free_count': 2,
                'l2p': LPN_COUNT * 2, 'G': 32, 'ready': 1, 'active_chips': 1,
                'solid_live_log': 4 + wl.RING * wl.RECORD}
        for name, size in need.items():
            if name not in sym or sym[name][1] < size:
                raise ValueError(f'ELF에 {name} 심볼이 없거나 크기가 다릅니다. TCP 펌웨어를 다시 빌드하세요.')
        self.base = min(sym[k][0] for k in need) & ~3
        self.size = (max(sym[k][0] + n for k, n in need.items()) - self.base + 3) & ~3
        self.offset = {k: (sym[k][0] - self.base, n) for k, n in need.items()}

        self.pending = queue.Queue(maxsize=1)
        self.stop = threading.Event()
        self.clocks = None
        self.last_seq = 0
        self.lost = 0
        self.mapping = {}
        self.block_sig = {}                     # (chip, block) → (bitmap, state, wp, valid)
        self.fresh = {}
        self.ios = collections.deque()          # (board_ms, op, bytes)
        self.board_clock = None                 # (board_ms, host_time)
        self.history = collections.deque()      # (host_time, read KiB/s, write KiB/s)
        self.peak = [0.0, 0.0]
        self.rmax, self.wmax = max_blocks_per_command()
        self.host_pages = 0                     # 이 화면을 연 뒤 Jetson이 쓴 Page 수
        self.gc_moved0 = None
        self.erase = []
        self.bench = {}                         # 명령 Block 수 → (읽기, 쓰기)
        self.bench_state = ''
        self.layout_jobs = {}
        self.grid_geom = None

        self.build_ui()
        root.protocol('WM_DELETE_WINDOW', self.close)
        self.worker = threading.Thread(target=self.poll, daemon=True)
        self.worker.start()
        root.after(150, self.refresh)

    # ------------------------------------------------------------------ UI
    def label(self, parent, text='', size=11, color='text', bold=False, **kw):
        return tk.Label(parent, text=text, bg=kw.pop('bg', C['panel']), fg=C[color],
                        font=(FONT, size, 'bold' if bold else 'normal'), **kw)

    def panel(self, parent, **pack):
        f = tk.Frame(parent, bg=C['panel'], highlightbackground=C['line'], highlightthickness=1)
        f.pack(**pack)
        return f

    def build_ui(self):
        r = self.root
        r.title('SOLID Mini SSD — 실시간 모니터')
        r.configure(bg=C['bg'])
        r.geometry('1560x1000')
        r.minsize(900, 600)
        try:
            r.state('zoomed')                   # 발표 화면: 최대화로 시작
        except tk.TclError:
            pass

        style = ttk.Style(); style.theme_use('clam')
        style.configure('TNotebook', background=C['bg'], borderwidth=0, tabmargins=(16, 4, 0, 0))
        style.configure('TNotebook.Tab', background=C['line'], foreground=C['muted'], padding=(18, 6),
                        font=(FONT, 11, 'bold'), borderwidth=0)
        style.map('TNotebook.Tab', background=[('selected', C['panel'])], foreground=[('selected', C['text'])])
        style.configure('D.Treeview', background=C['panel'], fieldbackground=C['panel'], foreground=C['text'],
                        rowheight=22, font=(FONT, 10), borderwidth=0)
        style.configure('D.Treeview.Heading', background=C['line'], foreground=C['text'], font=(FONT, 10, 'bold'))

        top = tk.Frame(r, bg=C['bg']); top.pack(fill='x', padx=16, pady=(12, 6))
        self.title = self.label(top, 'SOLID Mini SSD', 22, bold=True, bg=C['bg']); self.title.pack(side='left')
        self.label(top, '  Jetson ⇄ Ethernet ⇄ STM32 FTL ⇄ NAND 2개', 12, 'muted', bg=C['bg']).pack(side='left', pady=(8, 0))
        self.badge = self.label(top, '● 연결 중…', 13, 'warn', True, bg=C['bg'])
        self.badge.pack(side='right')

        chips = tk.Frame(r, bg=C['bg']); chips.pack(fill='x', padx=16)
        self.cfg = {}
        for key in ('cpu', 'spi', 'cmd', 'nand'):
            lab = tk.Label(chips, text='', bg=C['line'], fg=C['text'], font=(FONT, 11, 'bold'), padx=10, pady=3)
            lab.pack(side='left', padx=(0, 8))
            self.cfg[key] = lab
        self.cfg['nand'].config(text=f'NAND W25N01GV × 2  ·  칩당 {BLOCKS} Block  ·  논리 {CAPACITY_MIB:.0f} MiB')

        book = ttk.Notebook(r); book.pack(fill='both', expand=True, pady=(8, 0))
        live = tk.Frame(book, bg=C['bg']); book.add(live, text='  실시간 모니터  ')
        perf = tk.Frame(book, bg=C['bg']); book.add(perf, text='  성능 비교  ')
        self.build_live(live)
        self.build_perf(perf)
        r.bind('<Configure>', self.on_root_resize)

    def build_live(self, r):
        # KPI 타일
        kpi = tk.Frame(r, bg=C['bg']); kpi.pack(fill='x', padx=16, pady=(10, 8))
        self.tiles = {}
        for key, title, color in (('read', '읽기 속도', 'read'), ('write', '쓰기 속도', 'write'),
                                  ('used', '저장 사용량', 'ok'), ('gc', 'GC (빈 공간 정리)', 'warn')):
            f = self.panel(kpi, side='left', fill='both', expand=True, padx=(0, 10))
            self.label(f, title, 12, 'muted').pack(anchor='w', padx=14, pady=(8, 0))
            big = self.label(f, '—', 28, color, True); big.pack(anchor='w', padx=14)
            sub = self.label(f, '', 11, 'muted'); sub.pack(anchor='w', padx=14, pady=(0, 8))
            self.tiles[key] = (big, sub)

        # 명령 로그 (아래에 고정 높이) → 범례 → 나머지 공간은 NAND 지도
        lp = self.panel(r, side='bottom', fill='x', padx=16, pady=(6, 12))
        self.label(lp, 'Jetson이 보낸 명령 (보드가 처리를 끝낸 순서)', 12, bold=True).pack(anchor='w', padx=14, pady=(6, 2))
        cols = (('t', '보드 시각', 110), ('op', '작업', 130), ('pos', '위치', 230), ('size', '크기', 110),
                ('res', '결과', 150))
        self.log = ttk.Treeview(lp, columns=[k for k, _, _ in cols], show='headings', height=5, style='D.Treeview')
        for k, t, w in cols:
            self.log.heading(k, text=t); self.log.column(k, width=w, anchor='center')
        self.log.pack(fill='x', padx=10, pady=(0, 8))
        for op, color in ((1, 'write'), (2, 'read'), (3, 'muted'), (4, 'muted')):
            self.log.tag_configure(f'op{op}', foreground=C[color])
        self.log.tag_configure('error', foreground=C['err'])

        legend = tk.Frame(r, bg=C['bg']); legend.pack(side='bottom', fill='x', padx=16)
        for color, text in (('fresh', '방금 기록'), ('valid', '유효 데이터'), ('invalid', '지워질 옛 데이터'),
                            ('empty', '빈 칸'), ('bad', '불량 Block')):
            tk.Label(legend, text='■', fg=C[color], bg=C['bg'], font=(FONT, 14)).pack(side='left')
            self.label(legend, text + '    ', 11, 'muted', bg=C['bg']).pack(side='left')
        self.info = self.label(legend, '칸을 클릭하면 위치 정보가 나옵니다', 11, 'warn', bg=C['bg'])
        self.info.pack(side='right')

        # 속도 그래프 + 수명/쓰기 증폭
        mid = tk.Frame(r, bg=C['bg']); mid.pack(fill='x', padx=16)
        gp = self.panel(mid, side='left', fill='both', expand=True, padx=(0, 10))
        head = tk.Frame(gp, bg=C['panel']); head.pack(fill='x', padx=14, pady=(6, 0))
        self.label(head, '실시간 속도 (최근 60초)', 12, bold=True).pack(side='left')
        self.label(head, '  ━ 읽기', 11, 'read').pack(side='left')
        self.label(head, '  ━ 쓰기', 11, 'write').pack(side='left')
        self.graph = tk.Canvas(gp, width=600, height=150, bg=C['panel'], highlightthickness=0)
        self.graph.pack(fill='x', padx=10, pady=(0, 6))

        wp = self.panel(mid, side='left', fill='both', expand=True)
        self.label(wp, 'NAND 수명 · 쓰기 증폭', 12, bold=True).pack(anchor='w', padx=14, pady=(6, 0))
        self.wear = tk.Canvas(wp, width=520, height=150, bg=C['panel'], highlightthickness=0)
        self.wear.pack(fill='both', expand=True, padx=10, pady=(0, 6))

        # NAND 지도: 창 크기에 맞춰 다시 배치된다
        nand = tk.Frame(r, bg=C['bg']); nand.pack(fill='both', expand=True, padx=16, pady=8)
        self.cells, self.blabels, self.chip_titles, self.canvases, self.images = [[], []], [[], []], [], [], [None, None]
        for chip in range(2):
            f = self.panel(nand, side='left', fill='both', expand=True, padx=(0, 10 if chip == 0 else 0))
            t = self.label(f, f'NAND {chip}', 12, bold=True); t.pack(anchor='w', padx=12, pady=(4, 0))
            self.chip_titles.append(t)
            c = tk.Canvas(f, bg=C['panel'], highlightthickness=0, width=200, height=200)
            c.pack(fill='both', expand=True, padx=8, pady=(0, 6))
            c.bind('<Button-1>', lambda e, k=chip: self.click(k, e.x, e.y))
            c.bind('<Configure>', lambda e, k=chip: self.schedule_layout(k))
            self.canvases.append(c)

    # ------------------------------------------------------------ perf tab
    def build_perf(self, r):
        top = tk.Frame(r, bg=C['bg']); top.pack(fill='x', padx=16, pady=(12, 6))
        self.label(top, '단계별 성능 비교 (KiB/s)', 16, bold=True, bg=C['bg']).pack(side='left')
        self.label(top, '   같은 PC → 보드 TCP 측정 · 빈 장치 · UART만 이론 최대치', 11, 'muted', bg=C['bg']).pack(side='left', pady=(6, 0))

        self.perf = tk.Canvas(r, bg=C['bg'], highlightthickness=0)
        self.perf.pack(fill='both', expand=True, padx=16)
        self.perf.bind('<Configure>', lambda e: self.draw_perf())

        bp = self.panel(r, fill='x', padx=16, pady=(6, 14))
        row = tk.Frame(bp, bg=C['panel']); row.pack(fill='x', padx=14, pady=10)
        self.label(row, '지금 직접 측정', 13, bold=True).pack(side='left')
        self.label(row, '   명령 크기만 2 KiB → 8 KiB → 32 KiB로 바꿔 같은 512 KiB를 읽고, 같은 내용을 다시 씁니다 (데이터 그대로).',
                   11, 'muted').pack(side='left')
        self.bench_btn = tk.Button(row, text='▶ 측정 시작', font=(FONT, 12, 'bold'), bg=C['ok'], fg='#06240f',
                                   activebackground=C['ok'], relief='flat', padx=16, pady=4, command=self.start_bench)
        self.bench_btn.pack(side='right')
        self.bench_msg = self.label(bp, '⚠ 측정 전에 Jetson에서  ./solid.sh down  (보드는 한 번에 한 연결만 받아서, '
                                        'Jetson이 동시에 쓰면 I/O 오류가 납니다)', 11, 'warn')
        self.bench_msg.pack(anchor='w', padx=14, pady=(0, 10))

    def draw_perf(self):
        c = self.perf
        c.delete('all')
        W, H = max(c.winfo_width(), 600), max(c.winfo_height(), 300)
        rows = list(PERF_STEPS)
        if self.peak[0] > 0 or self.peak[1] > 0:
            rows.append(('지금 이 화면', 'Jetson 사용 중 측정한 최고값', round(self.peak[0]), round(self.peak[1]), '실시간'))
        for n in sorted(self.bench):
            rd, wr = self.bench[n]
            rows.append((f'직접 측정 · {n * LBA_KIB} KiB/명령', '방금 ▶ 측정 시작으로 잰 값', round(rd), round(wr), '방금'))
        top_val = max(max(rd, wr) for _, _, rd, wr, _ in rows) * 1.12
        name_w, x0 = int(W * 0.24), int(W * 0.25)
        bar_w = W - x0 - 230
        rh = min(84, max(30, (H - 40) // max(len(rows), 1)))
        bh = max(8, rh // 4)
        fs = 13 if rh >= 64 else 11 if rh >= 40 else 9
        base_rd, base_wr = PERF_STEPS[0][2], PERF_STEPS[0][3]
        for i, (name, detail, rd, wr, why) in enumerate(rows):
            y = 6 + i * rh
            c.create_rectangle(0, y, W, y + rh - 6, fill=C['panel'], outline=C['line'])
            c.create_text(14, y + rh * .32, anchor='w', fill=C['text'], font=(FONT, fs, 'bold'), text=name)
            c.create_text(14, y + rh * .62, anchor='w', fill=C['muted'], font=(FONT, 9), text=detail, width=name_w)
            for j, (val, color, base) in enumerate(((rd, 'read', base_rd), (wr, 'write', base_wr))):
                yy = y + 8 + j * (bh + 6)
                c.create_rectangle(x0, yy, x0 + max(2, bar_w * val / top_val), yy + bh, fill=C[color], width=0)
                c.create_text(x0 + max(2, bar_w * val / top_val) + 8, yy + bh / 2, anchor='w', fill=C['text'],
                              font=(FONT, 10, 'bold'), text=f'{"읽기" if j == 0 else "쓰기"} {val:,}')
            gain = f'UART 대비 ×{rd / base_rd:.0f} / ×{wr / base_wr:.0f}' if i else ''
            c.create_text(W - 12, y + rh * .32, anchor='e', fill=C['ok'], font=(FONT, fs, 'bold'), text=gain)
            c.create_text(W - 12, y + rh * .62, anchor='e',
                          fill=C['warn'] if why == '이론 최대' else C['muted'], font=(FONT, 9), text=why)
        y = 6 + len(rows) * rh + 4
        c.create_text(4, y, anchor='nw', fill=C['muted'], font=(FONT, 10),
                      text='UART 값은 115200 bps 8N1에서 헤더·응답 대기를 뺀 이론 최대치라 실제는 더 느립니다.  '
                           'Jetson에서 파일로 쓰면 리눅스 처리 비용 때문에 위 값보다 낮게 나옵니다.')

    def start_bench(self):
        if self.bench_state == 'running':
            return
        self.bench_state = 'running'
        self.bench_btn.config(state='disabled', text='측정 중…')
        self.bench_msg.config(text='측정 중… 실시간 모니터 탭의 그래프와 NAND 지도도 같이 움직입니다.', fg=C['warn'])
        self.bench.clear()
        self.draw_perf()

        def report(n, rd, wr):
            self.root.after(0, lambda: (self.bench.__setitem__(n, (rd, wr)), self.draw_perf()))

        def work():
            try:
                run_bench((1, 4, 16), 6144, 256, report)
                msg, color = '✔ 측정 완료 (다시 쓴 내용은 FLUSH로 저장함). 명령이 클수록 빨라지는 것이 보입니다.', C['ok']
            except Exception as exc:  # noqa: BLE001
                msg, color = f'✖ 측정 실패: {exc}  — Jetson을 ./solid.sh down 했는지 확인하세요', C['err']
            self.root.after(0, lambda: self.finish_bench(msg, color))

        threading.Thread(target=work, daemon=True).start()

    def finish_bench(self, msg, color):
        self.bench_state = ''
        self.bench_btn.config(state='normal', text='▶ 다시 측정')
        self.bench_msg.config(text=msg, fg=color)
        self.draw_perf()

    # ------------------------------------------------------- resizable map
    def on_root_resize(self, event):
        if event.widget is not self.root:
            return
        size = (event.width, event.height)
        if size == getattr(self, '_root_size', None):
            return
        self._root_size = size
        W, H = size
        big = max(16, min(28, W // 90))
        sub = 11 if W >= 1400 else 9
        for b, s in self.tiles.values():
            b.config(font=(FONT, big, 'bold')); s.config(font=(FONT, sub))
        self.title.config(font=(FONT, max(16, min(22, W // 110)), 'bold'))
        # 창 높이가 작으면 그래프와 로그를 줄여 NAND 지도 자리를 남긴다
        gh = max(70, min(150, int(H * 0.14)))
        self.graph.config(height=gh); self.wear.config(height=gh)
        self.log.config(height=5 if H >= 1100 else 3 if H >= 850 else 2)

    def schedule_layout(self, chip):
        job = self.layout_jobs.pop(chip, None)
        if job:
            self.root.after_cancel(job)
        self.layout_jobs[chip] = self.root.after(150, lambda: self.layout_grid(chip))

    def layout_grid(self, chip):
        """캔버스 크기에 맞춰 칸 크기를 정하고 지도를 새로 그린다 (다음 갱신 때 색이 다시 칠해진다)."""
        self.layout_jobs.pop(chip, None)
        c = self.canvases[chip]
        W, H = c.winfo_width(), c.winfo_height()
        if W < 60 or H < 40:
            return
        ncol = 1 if BLOCKS <= 32 else 2
        rows_per = -(-BLOCKS // ncol)
        ch = max(1, min(16, (H - 18) // rows_per - 1))
        gap = 1 if ch < 6 else 2
        show = ch >= 7
        lw, rw = ((110, 50) if ncol == 1 else (44, 30)) if show else (6, 6)
        cw = max(1, min(15, (W // ncol - lw - rw) // PAGES))
        gw = lw + PAGES * cw + rw
        head = 18 if show else 4
        fs = 9 if ch >= 11 else 7
        c.delete('all')
        img = tk.PhotoImage(width=gw * ncol, height=head + rows_per * (ch + gap))
        img.put(C['panel'], to=(0, 0, gw * ncol, head + rows_per * (ch + gap)))
        c.create_image(0, 0, anchor='nw', image=img)
        if show:
            for col in range(ncol):
                c.create_text(col * gw + lw, 8, anchor='w', fill=C['muted'], font=(FONT, 9), text='Page 0 → 63')
                c.create_text(col * gw + lw + PAGES * cw + rw / 2, 8, fill=C['muted'], font=(FONT, 9), text='유효')
        rows, labels = [], []
        for b in range(BLOCKS):
            col, row_i = divmod(b, rows_per)
            ox, y = col * gw, head + row_i * (ch + gap)
            if show:
                labels.append((c.create_text(ox + 4, y + ch / 2, anchor='w', fill=C['muted'], font=(FONT, fs), text=f'B{b:02}'),
                               c.create_text(ox + 34, y + ch / 2, anchor='w', fill=C['muted'], font=(FONT, fs)) if ncol == 1 else None,
                               c.create_text(ox + lw + PAGES * cw + rw / 2, y + ch / 2, fill=C['text'], font=(FONT, fs))))
            else:
                labels.append((None, None, None))
            row = []
            for p in range(PAGES):
                x = ox + lw + p * cw
                row.append((x, y, x + max(1, cw - (1 if cw > 2 else 0)), y + ch))
            rows.append(row)
        self.images[chip], self.cells[chip], self.blabels[chip] = img, rows, labels
        self.grid_geom = (gw, lw, cw, ch + gap, rows_per, ncol, head)
        for b in range(BLOCKS):                     # 새 칸에 현재 상태를 처음부터 칠하게 한다
            self.block_sig.pop((chip, b), None)
            self.fresh.pop((chip, b), None)
        self.draw_last()

    def draw_last(self):
        if getattr(self, 'last_raw', None):
            self.draw(self.last_raw, log=False)

    # ------------------------------------------------------------- polling
    def poll(self):
        link, next_clock, next_l2p, cached = None, 0.0, 0.0, None
        # L2P(16 KiB)는 클릭 정보와 사용량에만 쓰이므로 2초에 한 번만 읽는다. 나머지(약 7 KiB)는 매번.
        fast = {k: v for k, v in self.offset.items() if k != 'l2p'}
        l2p_off, l2p_len = self.offset['l2p']
        while not self.stop.is_set():
            clocks = None
            try:
                if link is None:
                    link = wl.PersistentSWD()
                if not link.connected:
                    link.connect()
                if time.monotonic() >= next_clock:
                    regs = [int.from_bytes(link.read(a, 4), 'little') for a in (0x40023804, 0x40023808, 0x40013000)]
                    clocks = decode_clocks(*regs)
                    next_clock = time.monotonic() + 3.0
                if cached is None or time.monotonic() >= next_l2p:
                    raw = wl.read_ranges(self.offset, self.base, self.size, link.read)
                    cached = raw[l2p_off:l2p_off + l2p_len]
                    next_l2p = time.monotonic() + 2.0
                else:
                    buf = bytearray(wl.read_ranges(fast, self.base, self.size, link.read))
                    buf[l2p_off:l2p_off + l2p_len] = cached
                    raw = bytes(buf)
                result = (raw, clocks)
            except Exception as exc:  # noqa: BLE001 - shown in the badge
                result = str(exc)
                if link is not None:
                    link.close()
            while not self.stop.is_set():
                try:
                    self.pending.put(result, timeout=.2); break
                except queue.Full:
                    pass
            self.stop.wait(1.0 if isinstance(result, str) else .05)
        if link is not None:
            link.close()

    def close(self):
        self.stop.set()
        self.root.withdraw()
        self.finish_close()

    def finish_close(self):
        if self.worker.is_alive():
            self.root.after(100, self.finish_close)
        else:
            self.root.destroy()

    def refresh(self):
        try:
            item = self.pending.get_nowait()
        except queue.Empty:
            item = None
        if isinstance(item, str):
            self.badge.config(text='● ST-LINK 연결 끊김 — 다른 프로그램이 쓰는 중인지 확인', fg=C['err'])
        elif item is not None:
            raw, clocks = item
            if clocks:
                self.clocks = clocks
            self.last_raw = raw
            self.draw(raw)
        self.update_rates()
        self.root.after(150, self.refresh)

    # ---------------------------------------------------------------- draw
    def draw(self, raw, log=True):
        def section(k):
            off, n = self.offset[k]; return raw[off:off + n]

        def scalar(k): return int.from_bytes(section(k), 'little')

        if self.clocks:
            cpu, spi = self.clocks
            self.cfg['cpu'].config(text=f'CPU {cpu:.0f} MHz')
            self.cfg['spi'].config(text=f'SPI {spi:.1f} MHz'.replace('.0 ', ' '))
        if self.rmax:
            self.cfg['cmd'].config(text=f'명령당 최대 {self.rmax * LBA_KIB} KiB')

        if scalar('ready') != 1 or scalar('active_chips') != 2 or scalar('block_count') != 2 * BLOCKS:
            self.badge.config(text='● 보드 준비 안 됨 (FTL READY 대기 / ELF 확인)', fg=C['warn'])
            return
        self.badge.config(text='● LIVE  ' + time.strftime('%H:%M:%S'), fg=C['ok'])

        l2p = section('l2p')
        if l2p != getattr(self, '_l2p', None):          # 바뀔 때만 다시 만든다
            self._l2p = l2p
            self.mapping = {ppn: lpn for lpn, (ppn,) in enumerate(struct.iter_unpack('<H', l2p)) if ppn != 0xFFFF}
        used_mib = len(self.mapping) * LBA_KIB / 1024
        self.tiles['used'][0].config(text=f'{used_mib:.1f} MiB')
        self.tiles['used'][1].config(text=f'전체 {CAPACITY_MIB:.0f} MiB 중 {used_mib / CAPACITY_MIB * 100:.0f}%  ·  '
                                          f'빈 Block {scalar("free_count")}/{2 * BLOCKS}')

        now = time.monotonic()
        data = section('blocks')
        erase = []
        for chip in range(2):
            cv, img = self.canvases[chip], self.images[chip]
            free = valid = invalid = bad = 0
            for b in range(BLOCKS):
                bitmap, ecount, state, wp, v, _ecc = struct.unpack_from('<QIBBBB', data, (chip * BLOCKS + b) * 16)
                if state >= len(wl.STATES) or v > wp or wp > PAGES:
                    continue
                free += state == 0; bad += state == 3
                if state != 3:
                    valid += v; invalid += wp - v
                    erase.append(ecount)
                if img is None:
                    continue
                # 바뀐 Block만 다시 그린다 (80 Block × 64 Page × 2칩 = 10,240칸을 매번 보면 느리다)
                sig = (bitmap, state, wp, v)
                prev = self.block_sig.get((chip, b))
                fresh_b = self.fresh.setdefault((chip, b), {})
                if prev == sig and not fresh_b:
                    continue
                name, st, nums = self.blabels[chip][b]
                if prev is None or prev[1:] != sig[1:]:
                    tint = C['warn'] if state == 4 else C['write'] if state == 1 else C['muted']
                    if st is not None:
                        cv.itemconfig(st, text=STATE_KO.get(state, '?'), fill=tint)
                    elif name is not None:
                        cv.itemconfig(name, fill=tint)   # 두 줄 배치: 이름 색으로 상태 표시
                    if nums is not None:
                        cv.itemconfig(nums, text=f'{v}')
                row = self.cells[chip][b]
                for p in range(PAGES):
                    s = page_state(sig, p)
                    old = page_state(prev, p) if prev else None
                    if old is not None and old != s and s == 'valid':
                        fresh_b[p] = now                          # 방금 기록: 노랑으로 한 번만 칠한다
                        img.put(C['fresh'], to=row[p])
                    elif p in fresh_b:
                        if old != s or now - fresh_b[p] >= FRESH_SEC:
                            del fresh_b[p]                        # 반짝임 끝: 원래 색으로 한 번만
                            img.put(C[s], to=row[p])
                    elif old != s:
                        img.put(C[s], to=row[p])
                self.block_sig[(chip, b)] = sig
            self.chip_titles[chip].config(
                text=f'NAND {chip}   ·   빈 Block {free}   유효 Page {valid}   옛 Page {invalid}   불량 {bad}')

        calls, reclaimed, moved, mf, ef = struct.unpack_from('<5I', section('G'), 12)
        self.tiles['gc'][0].config(text=f'{calls}회')
        self.tiles['gc'][1].config(text=f'회수 Block {reclaimed}  ·  옮긴 Page {moved}  ·  오류 {mf + ef}')
        if self.gc_moved0 is None:
            self.gc_moved0 = moved
        if not log:
            return

        count, rows, missed, reset = wl.events(section('solid_live_log'), self.last_seq)
        if reset:
            self.log.delete(*self.log.get_children()); self.lost = 0; self.ios.clear()
        self.last_seq = count; self.lost += missed
        for seq, ms, op, cid, lo, hi, blocks, status in rows:
            lba = (hi << 32) | lo
            if self.board_clock is None or ms >= self.board_clock[0]:
                self.board_clock = (ms, now)
            if status == 0 and op in (1, 2):
                self.ios.append((ms, op, blocks * LBA_KIB * 1024))
                if op == 1:
                    self.host_pages += blocks
            pos = f'LBA {lba}  ({lba * LBA_KIB / 1024:.2f} MiB 지점)' if op in (1, 2, 4) else '—'
            size = f'{blocks * LBA_KIB} KiB' if op in (1, 2, 4) else '—'
            res = '✔ 성공' if status == 0 else f'✖ 오류 0x{status:04X}'
            self.log.insert('', 'end', values=(f'{ms / 1000:.3f} s', OP_KO.get(op, f'0x{op:02X}'), pos, size, res),
                            tags=('error',) if status else (f'op{op}',))
        children = self.log.get_children()
        if len(children) > 300:
            self.log.delete(*children[:-300])
        if rows:
            self.log.yview_moveto(1)
        self.erase = erase
        self.draw_wear(moved - self.gc_moved0)

    def draw_wear(self, gc_moved):
        """Erase 횟수 분포(마모 균등)와 쓰기 증폭(WAF = NAND에 실제 쓴 양 / Jetson이 쓴 양)."""
        c = self.wear
        c.delete('all')
        W, H = max(c.winfo_width(), 300), max(c.winfo_height(), 120)
        e = self.erase or [0]
        avg, hi, lo = sum(e) / len(e), max(e), min(e)
        waf = (self.host_pages + gc_moved) / self.host_pages if self.host_pages else None
        big = max(14, min(24, W // 22))
        c.create_text(8, 4, anchor='nw', fill=C['muted'], font=(FONT, 10), text='쓰기 증폭 (WAF)')
        c.create_text(8, 22, anchor='nw', fill=C['ok'] if waf is None or waf < 2 else C['warn'],
                      font=(FONT, big, 'bold'), text='—' if waf is None else f'{waf:.2f}')
        c.create_text(8, 26 + big * 1.5, anchor='nw', fill=C['muted'], font=(FONT, 9),
                      text='1.00이 이상적 · GC가 옮긴 만큼 커짐')
        x1 = W * 0.42
        c.create_text(x1, 4, anchor='nw', fill=C['muted'], font=(FONT, 10), text='Block별 Erase 횟수 (마모 균등)')
        c.create_text(x1, 22, anchor='nw', fill=C['text'], font=(FONT, 11, 'bold'),
                      text=f'평균 {avg:.1f} · 최대 {hi} · 최소 {lo}')
        c.create_text(x1, 42, anchor='nw', fill=C['muted'], font=(FONT, 9),
                      text=f'수명 한계 {NAND_ERASE_LIMIT:,}회 중 {hi / NAND_ERASE_LIMIT * 100:.3f}% 사용')
        y0, y1 = 62, H - 6
        n = len(e)
        bw = (W - x1 - 8) / max(n, 1)
        top = max(hi, 1)
        for i, v in enumerate(e):
            x = x1 + i * bw
            h = (y1 - y0) * v / top
            c.create_rectangle(x, y1 - h, x + max(bw - 0.5, 0.5), y1, fill=C['read'] if v <= avg * 1.5 + 1 else C['warn'],
                               width=0)
        c.create_line(x1, y1, W - 8, y1, fill=C['line'])

    def update_rates(self):
        now = time.monotonic()
        rate = [0.0, 0.0]
        if self.board_clock:
            board_now = self.board_clock[0] + (now - self.board_clock[1]) * 1000
            while self.ios and self.ios[0][0] < board_now - RATE_WINDOW_MS:
                self.ios.popleft()
            for ms, op, nbytes in self.ios:
                rate[op - 1] += nbytes
            rate = [x / 1024 / (RATE_WINDOW_MS / 1000) for x in rate]   # [write, read] KiB/s
        wr, rd = rate
        self.peak = [max(self.peak[0], rd), max(self.peak[1], wr)]
        self.tiles['read'][0].config(text=f'{rd:,.0f} KiB/s')
        self.tiles['read'][1].config(text=f'최고 {self.peak[0]:,.0f} KiB/s  ·  초기 TCP 대비 ×{self.peak[0] / BASE_TCP[2]:.1f}')
        self.tiles['write'][0].config(text=f'{wr:,.0f} KiB/s')
        self.tiles['write'][1].config(text=f'최고 {self.peak[1]:,.0f} KiB/s  ·  초기 TCP 대비 ×{self.peak[1] / BASE_TCP[3]:.1f}')
        self.history.append((now, rd, wr))
        while self.history and self.history[0][0] < now - HISTORY_SEC:
            self.history.popleft()
        self.draw_graph(now)

    def draw_graph(self, now):
        g = self.graph
        g.delete('all')
        w, left = int(g.winfo_width() or 600), 54
        bottom = max(int(g.winfo_height() or 150) - 20, 60)
        top = max(600.0, max((max(r, wr) for _, r, wr in self.history), default=0) * 1.15)
        for frac in (0, .25, .5, .75, 1):
            y = bottom - (bottom - 12) * frac
            g.create_line(left, y, w - 10, y, fill=C['line'])
            g.create_text(left - 6, y, anchor='e', fill=C['muted'], font=(FONT, 8), text=f'{top * frac:.0f}')
        g.create_text(left + 4, 4, anchor='nw', fill=C['muted'], font=(FONT, 8), text='KiB/s')
        for idx, color in ((1, 'read'), (2, 'write')):
            pts = []
            for item in self.history:
                x = left + (w - 10 - left) * (1 - (now - item[0]) / HISTORY_SEC)
                pts += [x, bottom - (bottom - 12) * item[idx] / top]
            if len(pts) >= 4:
                g.create_line(*pts, fill=C[color], width=2)
        g.create_text(w - 10, bottom + 12, anchor='e', fill=C['muted'], font=(FONT, 8), text='지금')
        g.create_text(left, bottom + 12, anchor='w', fill=C['muted'], font=(FONT, 8), text='60초 전')

    def click(self, chip, x, y):
        if not self.grid_geom:
            return
        gw, lw, cw, rh, rows_per, ncol, head = self.grid_geom
        col, row = x // gw, (y - head) // rh
        page = (x - col * gw - lw) // cw
        block = col * rows_per + row
        if 0 <= col < ncol and 0 <= row < rows_per and 0 <= page < PAGES and block < BLOCKS:
            self.select(chip, block, page)

    def select(self, chip, block, page):
        ppn = chip * PPN_STRIDE + block * PAGES + page
        lpn = self.mapping.get(ppn)
        where = f'LBA {lpn} ({lpn * LBA_KIB / 1024:.2f} MiB 지점)의 데이터' if lpn is not None else '연결된 LBA 없음'
        self.info.config(text=f'NAND {chip} · Block {block} · Page {page}  →  {where}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--elf', type=pathlib.Path, default=HERE / 'build' / 'tcp-2-chip' / 'solid_stm32_tcp.elf')
    args = parser.parse_args()
    root = tk.Tk()
    try:
        Demo(root, args.elf)
    except Exception as exc:  # noqa: BLE001
        root.withdraw()
        from tkinter import messagebox
        messagebox.showerror('SOLID 모니터', str(exc))
        return
    root.mainloop()


if __name__ == '__main__':
    main()

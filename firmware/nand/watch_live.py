"""Live SSD monitor for the TCP firmware. SWD hotplug reads only; never flashes."""
import argparse
import ctypes as ct
import os
import pathlib
import queue
import re
import struct
import shutil
import subprocess
import threading
import time
import tkinter as tk
from tkinter import ttk

HERE = pathlib.Path(__file__).resolve().parent
def _ftl_geometry():
    """보드 빌드의 칩당 Block 수: Makefile.tcp의 SOLID_BLOCKS_PER_CHIP, 없으면 address_mapper.h 기본값."""
    try:
        mk = (pathlib.Path(__file__).resolve().parent / 'board' / 'Makefile.tcp').read_text(encoding='utf-8')
        n = int(re.search(r'^SOLID_BLOCKS_PER_CHIP\s*\?=\s*(\d+)', mk, re.M)[1])
        return n, n * 64
    except (OSError, TypeError, ValueError):
        pass
    try:
        text = (pathlib.Path(__file__).resolve().parents[1] / 'ftl' / 'address_mapper.h').read_text(encoding='utf-8')
        active = int(re.search(r'FTL_ACTIVE_BLOCKS_PER_CHIP\s+(\d+)', text)[1])
        reserved = int(re.search(r'FTL_RESERVED_BLOCKS_PER_CHIP\s+(\d+)', text)[1])
        return active, reserved * 64
    except (OSError, TypeError, ValueError):
        return 24, 4096


PAGES, LPN_COUNT = 64, 8192
BLOCKS, PPN_STRIDE = _ftl_geometry()
RING, RECORD = 128, 32
NOWIN = getattr(subprocess, 'CREATE_NO_WINDOW', 0)
COLORS = {'empty': '#303948', 'valid': '#39b879', 'invalid': '#df7373', 'bad': '#764954'}
STATES = ('FREE', 'OPEN', 'CLOSED', 'BAD', 'GC')


def symbols(elf):
    out = subprocess.check_output(['arm-none-eabi-nm', '-S', str(elf)], text=True, creationflags=NOWIN)
    result = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 4:
            result[parts[3]] = (int(parts[0], 16), int(parts[1], 16))
    return result


def read_memory(addr, size):
    p = subprocess.run(['STM32_Programmer_CLI', '-q', '-c', 'port=SWD', 'mode=HOTPLUG',
                        '-r32', hex(addr), hex(size)], capture_output=True, text=True,
                       timeout=15, creationflags=NOWIN)
    output = p.stdout + '\n' + p.stderr
    errors = [line.strip() for line in output.splitlines()
              if re.search(r'error|no st.?link|failed|cannot connect', line, re.I)]
    if p.returncode or errors:
        raise RuntimeError('SWD: ' + ('; '.join(errors[-2:]) or f'CLI exit {p.returncode}'))
    chunks = {}
    for line in p.stdout.splitlines():
        m = re.match(r'\s*(0x[0-9a-fA-F]{8})\s*:\s*(.*)', line)
        if m:
            words = m[2].split()
            if all(re.fullmatch(r'(?:0x)?[0-9a-fA-F]{8}', w) for w in words):
                chunks[int(m[1], 16)] = b''.join(int(w, 16).to_bytes(4, 'little') for w in words)
    data = bytearray()
    while addr + len(data) in chunks and len(data) < size:
        data.extend(chunks[addr + len(data)])
    if len(data) < size:
        raise RuntimeError(f'SWD read incomplete at {addr:#010x}: {len(data)}/{size} bytes')
    return bytes(data[:size])


class Frequencies(ct.Structure):
    _fields_ = [('jtag', ct.c_uint * 12), ('jtag_count', ct.c_uint),
                ('swd', ct.c_uint * 12), ('swd_count', ct.c_uint)]


class DebugParams(ct.Structure):
    # Matches installed CubeProgrammer 2.21 CubeProgrammer_API.h.
    _fields_ = [('port', ct.c_int), ('index', ct.c_int), ('serial', ct.c_char * 33),
                ('firmware', ct.c_char * 20), ('voltage', ct.c_char * 5),
                ('ap_count', ct.c_int), ('ap', ct.c_int), ('mode', ct.c_int),
                ('reset_mode', ct.c_int), ('old_fw', ct.c_int), ('freq', Frequencies),
                ('frequency', ct.c_int), ('bridge', ct.c_int), ('shared', ct.c_int),
                ('board', ct.c_char * 100), ('dbg_sleep', ct.c_int), ('speed', ct.c_int)]


InitCallback = ct.CFUNCTYPE(None)
LogCallback = ct.CFUNCTYPE(None, ct.c_int, ct.c_wchar_p)
ProgressCallback = ct.CFUNCTYPE(None, ct.c_int, ct.c_int)


class DisplayCallbacks(ct.Structure):
    _fields_ = [('init', InitCallback), ('log', LogCallback), ('progress', ProgressCallback)]


class PersistentSWD:
    def __init__(self):
        cli = shutil.which('STM32_Programmer_CLI')
        if not cli:
            raise RuntimeError('STM32CubeProgrammer CLI not found in PATH')
        folder = pathlib.Path(cli).resolve().parent
        self.directory = os.add_dll_directory(str(folder))
        self.api = ct.CDLL(str(folder / 'CubeProgrammer_API.dll'))
        self.connected = False
        self.message = ''
        self.callbacks = DisplayCallbacks(InitCallback(lambda: None),
            LogCallback(self.log), ProgressCallback(lambda x, n: None))
        signatures = {
            'setDisplayCallbacks': ([DisplayCallbacks], None),
            'setVerbosityLevel': ([ct.c_int], None),
            'setLoadersPath': ([ct.c_char_p], None),
            'getStLinkEnumerationList': ([ct.POINTER(ct.POINTER(DebugParams)), ct.c_int], ct.c_int),
            'connectStLink': ([DebugParams], ct.c_int),
            'deleteInterfaceList': ([], None), 'disconnect': ([], None),
            'readMemory': ([ct.c_uint, ct.POINTER(ct.c_void_p), ct.c_uint], ct.c_int),
            'freeLibraryMemory': ([ct.c_void_p], None),
        }
        for name, (args, result) in signatures.items():
            fn = getattr(self.api, name); fn.argtypes = args; fn.restype = result
        self.api.setDisplayCallbacks(self.callbacks)
        self.api.setVerbosityLevel(1)
        self.loader_path = os.fsencode(str(folder))
        self.api.setLoadersPath(self.loader_path)

    def log(self, kind, message):
        if kind in (4, 5, 10, 11) and message:
            self.message = message.strip()

    def connect(self):
        self.message = ''
        probes = ct.POINTER(DebugParams)()
        try:
            count = self.api.getStLinkEnumerationList(ct.byref(probes), 0)
            if count != 1 or not probes:
                raise RuntimeError(f'SWD: expected one ST-LINK, found {count}')
            params = DebugParams.from_buffer_copy(probes[0])
            params.port = 1  # SWD
            params.mode = 1  # HOTPLUG: no reset or halt
            result = self.api.connectStLink(params)
            if result:
                self.api.disconnect()
                raise RuntimeError(f'SWD connect {result}: {self.message}')
            self.connected = True
        finally:
            self.api.deleteInterfaceList()

    def read(self, address, size):
        data = ct.c_void_p()
        self.message = ''
        try:
            result = self.api.readMemory(address, ct.byref(data), size)
            if result or not data.value:
                raise RuntimeError(f'SWD read {result} at {address:#010x}: {self.message}')
            return ct.string_at(data, size)
        finally:
            if data.value:
                self.api.freeLibraryMemory(data)

    def close(self):
        if self.connected:
            self.api.disconnect()
            self.connected = False


def read_ranges(offsets, base, size, reader=None):
    """Skip unrelated SRAM gaps; preserve the viewer's original offsets."""
    spans = sorted((off & ~3, (off + n + 3) & ~3) for off, n in offsets.values())
    merged = []
    for start, end in spans:
        if merged and start <= merged[-1][1] + 256:
            merged[-1][1] = max(end, merged[-1][1])
        else:
            merged.append([start, end])
    data = bytearray(size)
    for start, end in merged:
        chunk = (reader or read_memory)(base + start, end - start)
        if len(chunk) != end - start:
            raise RuntimeError('SWD short read')
        data[start:end] = chunk
    return bytes(data)


def events(raw, previous):
    count, = struct.unpack_from('<I', raw)
    reset = count < previous
    if reset:
        previous = 0
    first = max(previous + 1, count - RING + 1)
    missed = max(0, first - previous - 1)
    rows = []
    for seq in range(first, count + 1):
        row = struct.unpack_from('<8I', raw, 4 + ((seq - 1) % RING) * RECORD)
        if row[0] == seq:
            rows.append(row)
        else:
            missed += 1
    return count, rows, missed, reset


class Viewer:
    def __init__(self, root, elf, cli=False):
        self.root = root
        self.cli = cli
        sym = symbols(elf)
        need = {'blocks': 2 * BLOCKS * 16, 'block_count': 2, 'free_count': 2,
                'l2p': LPN_COUNT * 2, 'G': 32, 'ready': 1, 'active_chips': 1,
                'solid_live_log': 4 + RING * RECORD}
        for name, size in need.items():
            if name not in sym or sym[name][1] < size:
                raise ValueError(f'ELF missing or incompatible symbol: {name}; rebuild TCP firmware')
        self.base = min(sym[k][0] for k in need) & ~3
        self.size = (max(sym[k][0] + n for k, n in need.items()) - self.base + 3) & ~3
        self.offset = {k: (sym[k][0] - self.base, n) for k, n in need.items()}
        self.pending = queue.Queue(maxsize=1)
        self.stop = threading.Event()
        self.last = 0
        self.mapping = {}
        self.states = {}
        root.title('SOLID — Live TCP / Dual NAND')
        root.configure(bg='#111827')
        self.status = tk.Label(root, text='Waiting for SWD...', bg='#111827', fg='white', anchor='w', font=('Segoe UI', 12, 'bold'))
        self.status.pack(fill='x', padx=12, pady=8)
        self.summary = tk.Label(root, bg='#111827', fg='#cbd5e1', anchor='w')
        self.summary.pack(fill='x', padx=12)
        body = tk.Frame(root, bg='#111827'); body.pack(fill='x', padx=8, pady=8)
        self.canvases, self.cells, self.labels, self.titles = [], [], [], []
        for chip in range(2):
            pane = tk.Frame(body, bg='#1e293b'); pane.pack(side='left', fill='both', expand=True, padx=4)
            title = tk.Label(pane, text=f'NAND {chip} | PE{7+chip}', bg='#1e293b', fg='white', font=('Segoe UI', 12, 'bold'))
            title.pack(anchor='w', padx=8, pady=4); self.titles.append(title)
            c = tk.Canvas(pane, width=570, height=342, bg='#1e293b', highlightthickness=0); c.pack()
            self.canvases.append(c)
            c.create_text(88, 10, anchor='w', fill='#94a3b8', text='Page 0 → 63')
            c.create_text(542, 10, fill='#94a3b8', text='V / E')
            cells, labels = [], []
            for block in range(BLOCKS):
                y = 22 + block * 13
                labels.append((c.create_text(5, y+5, anchor='w', fill='white', text=f'{block:02}'), c.create_text(25, y+5, anchor='w', fill='#94a3b8'), c.create_text(542, y+5, fill='white')))
                row = []
                for page in range(PAGES):
                    x = 85 + page * 7
                    cell = c.create_rectangle(x, y, x+6, y+10, fill=COLORS['empty'], width=0)
                    c.tag_bind(cell, '<Button-1>', lambda e, ch=chip, b=block, p=page: self.select(ch,b,p))
                    row.append(cell)
                cells.append(row)
            self.cells.append(cells); self.labels.append(labels)
        self.info = tk.Label(root, text='Click a page | Green: valid / Red: invalid / Gray: empty / Purple: bad', fg='#fbbf24', bg='#111827', anchor='w')
        self.info.pack(fill='x', padx=12)
        tk.Label(root, text='Actual Jetson TCP commands (FTL completion, not network ACK)', bg='#111827', fg='white', anchor='w').pack(fill='x', padx=12, pady=5)
        self.log = ttk.Treeview(root, columns=('seq','time','op','cid','lba','blocks','status'), show='headings', height=10)
        for k, w in zip(('seq','time','op','cid','lba','blocks','status'), (75,100,90,75,130,80,110)):
            self.log.heading(k, text=k.upper()); self.log.column(k, width=w, anchor='center')
        self.log.pack(fill='both', expand=True, padx=12, pady=(0,12))
        self.log.tag_configure('error', foreground='#b91c1c')
        self.lost = 0
        root.protocol('WM_DELETE_WINDOW', self.close)
        self.worker = threading.Thread(target=self.poll, daemon=True)
        self.worker.start()
        root.after(150, self.refresh)

    def close(self):
        self.stop.set()
        self.root.withdraw()
        self.finish_close()

    def finish_close(self):
        if self.worker.is_alive():
            self.root.after(100, self.finish_close)
        else:
            self.root.destroy()

    def poll(self):
        link = None
        while not self.stop.is_set():
            try:
                if not self.cli:
                    if link is None:
                        link = PersistentSWD()
                    if not link.connected:
                        link.connect()
                result = read_ranges(self.offset, self.base, self.size,
                                     None if self.cli else link.read)
            except Exception as exc:
                result = str(exc)
                if link is not None:
                    link.close()
            # Backpressure: preserve snapshots containing command history.
            while not self.stop.is_set():
                try:
                    self.pending.put(result, timeout=.2); break
                except queue.Full:
                    pass
            self.stop.wait(1.0 if isinstance(result, str) else .15)
        if link is not None:
            link.close()

    def refresh(self):
        try:
            raw = self.pending.get_nowait()
        except queue.Empty:
            raw = None
        if isinstance(raw, str):
            self.status.config(text=raw + ' | stale snapshot')
        elif raw is not None:
            self.draw(raw)
        self.root.after(150, self.refresh)

    def draw(self, raw):
        def section(k):
            off, n = self.offset[k]; return raw[off:off+n]
        def scalar(k): return int.from_bytes(section(k), 'little')
        if scalar('ready') != 1 or scalar('active_chips') != 2 or scalar('block_count') != 2 * BLOCKS:
            self.status.config(text='Waiting for FTL READY / 2-chip firmware (check matching ELF)')
            return
        self.status.config(text='LIVE | 2 NAND chips | SWD snapshot ' + time.strftime('%H:%M:%S'))
        self.mapping = {ppn: lpn for lpn, (ppn,) in enumerate(struct.iter_unpack('<H', section('l2p'))) if ppn != 65535}
        data = section('blocks')
        for chip in range(2):
            cv = self.canvases[chip]; free = valid = invalid = bad = 0
            for b in range(BLOCKS):
                bitmap, erase, state, wp, v, ecc = struct.unpack_from('<QIBBBB', data, (chip*BLOCKS+b)*16)
                if state >= len(STATES) or v > wp or wp > PAGES:
                    continue
                free += state == 0; bad += state == 3
                if state != 3: valid += v; invalid += wp-v
                _, label, nums = self.labels[chip][b]
                cv.itemconfig(label, text=STATES[state], fill='#fbbf24' if state==4 else '#94a3b8')
                cv.itemconfig(nums, text=f'{v}/{erase}')
                for p in range(PAGES):
                    s = 'bad' if state == 3 else 'valid' if bitmap & (1<<p) else 'invalid' if p < wp else 'empty'
                    key = (chip,b,p)
                    if self.states.get(key) != s:
                        cv.itemconfig(self.cells[chip][b][p], fill=COLORS[s]); self.states[key]=s
            self.titles[chip].config(text=f'NAND {chip} / PE{7+chip} | Free {free} | Valid {valid} | Invalid {invalid} | Bad {bad}')
        calls, reclaimed, moved, mf, ef = struct.unpack_from('<5I', section('G'), 12)
        count, rows, missed, reset = events(section('solid_live_log'), self.last)
        if reset:
            self.log.delete(*self.log.get_children()); self.lost=0
        self.last=count; self.lost+=missed
        for seq, ms, op, cid, lo, hi, blocks, status in rows:
            self.log.insert('', 'end', values=(seq, f'{ms/1000:.3f}', {1:'WRITE',2:'READ',3:'FLUSH',4:'DISCARD'}.get(op, f'0x{op:02X}'), cid, (hi<<32)|lo, blocks, f'0x{status:04X}'), tags=('error',) if status else ())
        children = self.log.get_children()
        if len(children)>500: self.log.delete(*children[:-500])
        if rows: self.log.yview_moveto(1)
        self.summary.config(text=f'Free blocks {scalar("free_count")}/{2 * BLOCKS} | GC {calls} / reclaimed {reclaimed} / moved {moved} | errors {mf+ef} | TCP commands {count} | missed log entries {self.lost}')

    def select(self, chip, block, page):
        ppn = chip*PPN_STRIDE + block*PAGES + page
        self.info.config(text=f'Chip {chip} / Block {block} / Page {page} / PPN {ppn} / LPN {self.mapping.get(ppn, "unmapped")} / {self.states.get((chip,block,page),"unknown")}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--elf', type=pathlib.Path, default=HERE/'build'/'tcp-2-chip'/'solid_stm32_tcp.elf')
    parser.add_argument('--cli', action='store_true', help='Use legacy CLI polling instead of persistent SWD')
    args = parser.parse_args()
    root = tk.Tk()
    try:
        Viewer(root, args.elf, args.cli)
    except Exception:
        root.destroy(); raise
    root.mainloop()


if __name__ == '__main__':
    main()

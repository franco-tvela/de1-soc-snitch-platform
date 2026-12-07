#!/usr/bin/env python3
"""Draw a digit with the mouse; the ARM and the Snitch cluster both classify it.

Runs on the DE1-SoC board, on the LXDE desktop, with nothing the stock Terasic
Ubuntu 16.04 image lacks: Python 3.5 and the X server. There is no Tk, no
python-xlib and no compiler on the board, so this speaks the X11 core protocol
directly over the display's Unix socket, and draws its text as rectangles
pre-rendered by make_font.py.

The classification itself is build/mlp-digit (linux/client/mlp_digit_nolibc.c),
kept running as a child process: 784 bytes in, one result line out. It runs
the MNIST MLP of the hardware results twice, once as plain C on the Cortex-A9
and once as 200 offload jobs on the cluster, and reports both times.

usage: digit_demo.py [--mhz 18]      Esc or Q quits, C or right click clears
"""
import os
import socket
import struct
import subprocess
import sys

from digit_font import FONTS

HERE = os.path.dirname(os.path.abspath(__file__))
HELPER = os.path.join(HERE, 'mlp-digit')

GRID = 112          # drawing resolution, cells per side
CELL = 4            # screen pixels per cell
BRUSH = 5.2         # brush radius, cells

BG = (0x15, 0x19, 0x1f)
CARD = (0x1f, 0x24, 0x2c)
LINE = (0x3a, 0x3f, 0x47)
PAPER = (0xf3, 0xef, 0xe6)
MUTED = (0x9b, 0x96, 0x8b)
DIM = (0x4a, 0x4f, 0x57)
BLUE = (0x7d, 0xa4, 0xf0)
ORANGE = (0xf0, 0x8a, 0x44)
PEACH = (0xe8, 0xa2, 0x74)
GRAY = (0x6d, 0x6a, 0x63)
INK_BG = (0x05, 0x06, 0x08)

KEY_ESC, KEY_Q, KEY_C, KEY_BACKSPACE = 9, 24, 54, 22


def pad4(b):
    return b + b'\0' * (-len(b) % 4)


def xauth_cookie():
    paths = [os.environ.get('XAUTHORITY'), '/var/run/lightdm/root/:0',
             os.path.expanduser('~/.Xauthority'), '/root/.Xauthority']
    for path in paths:
        try:
            data = open(path, 'rb').read()
        except (TypeError, OSError):
            continue
        off = 0
        while off + 2 <= len(data):
            off += 2                                   # family
            fields = []
            for _ in range(4):                         # address, display, name, data
                n, = struct.unpack_from('>H', data, off)
                fields.append(data[off + 2:off + 2 + n])
                off += 2 + n
            if fields[2] == b'MIT-MAGIC-COOKIE-1' and fields[1] in (b'0', b''):
                return fields[2], fields[3]
    return b'', b''


class X11:
    """Just enough of the X11 core protocol for one window, rectangles and input."""

    def __init__(self, display=0):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.connect('/tmp/.X11-unix/X%d' % display)
        name, data = xauth_cookie()
        self.sock.sendall(struct.pack('<BxHHHH2x', 0x6c, 11, 0, len(name), len(data))
                          + pad4(name) + pad4(data))
        head = self.recv(8)
        body = self.recv(struct.unpack_from('<H', head, 6)[0] * 4)
        if head[0] != 1:
            raise SystemExit('X11 connection refused: %r' % body[:head[1]])
        self.base, self.mask = struct.unpack_from('<II', body, 4)
        vendor_len, self.max_req = struct.unpack_from('<HH', body, 16)
        nformats = body[21]
        off = 32 + vendor_len + (-vendor_len % 4) + 8 * nformats
        (self.root, self.cmap, _, _, _, self.width, self.height,
         _, _, _, _, _, _, _, self.depth, _) = struct.unpack_from('<IIIIIHHHHHHIBBBB', body, off)
        self.next_id = 1
        self.events = []
        self.colors = {}

    def recv(self, n):
        buf = b''
        while len(buf) < n:
            chunk = self.sock.recv(n - len(buf))
            if not chunk:
                raise SystemExit('X server closed the connection')
            buf += chunk
        return buf

    def new_id(self):
        rid = self.base | (self.next_id & self.mask)
        self.next_id += 1
        return rid

    def request(self, opcode, data1, body=b''):
        body = pad4(body)
        self.sock.sendall(struct.pack('<BBH', opcode, data1, 1 + len(body) // 4) + body)

    def packet(self):
        p = self.recv(32)
        if p[0] == 1:
            p += self.recv(struct.unpack_from('<I', p, 4)[0] * 4)
        elif p[0] == 0:
            sys.stderr.write('X11 error %d on request %d\n' % (p[1], p[10]))
        return p

    def reply(self):
        while True:
            p = self.packet()
            if p[0] == 1:
                return p
            if p[0] != 0:
                self.events.append(p)

    def next_event(self):
        while True:
            p = self.events.pop(0) if self.events else self.packet()
            if p[0] > 1:
                return p

    def intern(self, name):
        name = name.encode()
        self.request(16, 0, struct.pack('<H2x', len(name)) + name)
        return struct.unpack_from('<I', self.reply(), 8)[0]

    def color(self, rgb):
        if rgb not in self.colors:
            r, g, b = (c * 257 for c in rgb)
            self.request(84, 0, struct.pack('<IHHH2x', self.cmap, r, g, b))
            self.colors[rgb] = struct.unpack_from('<I', self.reply(), 16)[0]
        return self.colors[rgb]

    def create_window(self, title):
        self.win = self.new_id()
        events = 0x1 | 0x4 | 0x8 | 0x2000 | 0x8000     # key, buttons, drag, expose
        self.request(1, 0, struct.pack('<IIhhHHHHIIII', self.win, self.root, 0, 0,
                                       self.width, self.height, 0, 1, 0,
                                       0x2 | 0x800, self.color(BG), events))
        title = title.encode('latin-1')
        self.request(18, 0, struct.pack('<IIIB3xI', self.win, 39, 31, 8, len(title)) + title)
        state, full = self.intern('_NET_WM_STATE'), self.intern('_NET_WM_STATE_FULLSCREEN')
        self.request(18, 0, struct.pack('<IIIB3xII', self.win, state, 4, 32, 1, full))
        self.gc = self.new_id()
        self.request(55, 0, struct.pack('<IIIII', self.gc, self.win, 0x4 | 0x10000,
                                        self.color(PAPER), 0))
        self.request(8, 0, struct.pack('<I', self.win))

    def fill(self, rgb, rects):
        """rects: flat list x, y, w, h, ..."""
        if not rects:
            return
        self.request(56, 0, struct.pack('<III', self.gc, 0x4, self.color(rgb)))
        step = 4 * 8000
        for i in range(0, len(rects), step):
            part = rects[i:i + step]
            self.request(70, 0, struct.pack('<II', self.win, self.gc)
                         + struct.pack('<%dh' % len(part), *part))


def blend(a, b, t=0.5):
    return tuple(int(x * t + y * (1 - t)) for x, y in zip(a, b))


def text_width(s, size):
    glyphs = FONTS[size][2]
    return sum((glyphs.get(ch) or glyphs['?'])[0] for ch in s)


def draw_text(x11, x, y, s, size, fg, bg):
    glyphs = FONTS[size][2]
    edge, full = [], []
    cx = x
    for ch in s:
        adv, flat = glyphs.get(ch) or glyphs['?']
        for i in range(0, len(flat), 5):
            gx, gy, gw, gh, lv = flat[i:i + 5]
            (full if lv == 2 else edge).extend((cx + gx, y + gy, gw, gh))
        cx += adv
    x11.fill(blend(fg, bg), edge)
    x11.fill(fg, full)
    return cx - x


def ms(ns):
    v = ns / 1e6
    s = '%.0f' % v if v >= 100 else ('%.1f' % v if v >= 10 else '%.2f' % v)
    return s + ' ms'


def to_mnist(grid):
    """Crop to the ink, fit it in 20x20, centre its mass in 28x28: MNIST's recipe."""
    ink = [i for i, v in enumerate(grid) if v]
    if not ink:
        return None
    xs = [i % GRID for i in ink]
    ys = [i // GRID for i in ink]
    x0, x1, y0, y1 = min(xs), max(xs), min(ys), max(ys)
    w, h = x1 - x0 + 1, y1 - y0 + 1
    inv = max(w, h) / 20.0
    ox, oy = (28 - w / inv) / 2, (28 - h / inv) / 2
    sub = (0.125, 0.375, 0.625, 0.875)
    img = [0.0] * 784
    for py in range(28):
        rows = []
        for a in sub:
            fy = y0 + (py + a - oy) * inv
            if y0 <= fy < y1 + 1:
                rows.append(int(fy) * GRID)
        if not rows:
            continue
        for px in range(28):
            acc = 0
            for b in sub:
                fx = x0 + (px + b - ox) * inv
                if x0 <= fx < x1 + 1:
                    col = int(fx)
                    for r in rows:
                        acc += grid[r + col]
            img[py * 28 + px] = acc / 16.0
    total = sum(img)
    cx = sum(v * (i % 28) for i, v in enumerate(img)) / total
    cy = sum(v * (i // 28) for i, v in enumerate(img)) / total
    dx, dy = int(round(13.5 - cx)), int(round(13.5 - cy))
    out = [0.0] * 784
    for i, v in enumerate(img):
        if v:
            nx, ny = i % 28 + dx, i // 28 + dy
            if 0 <= nx < 28 and 0 <= ny < 28:
                out[ny * 28 + nx] = v
    return out


class Demo:
    def __init__(self, mhz):
        self.mhz = mhz
        self.x = X11()
        if self.x.width < 1024 or self.x.height < 768:
            raise SystemExit('needs at least 1024x768, screen is %dx%d'
                             % (self.x.width, self.x.height))
        self.W, self.H = self.x.width, self.x.height
        # everything is laid out for 1024x768 and centred on a larger screen
        self.ox, self.oy = (self.W - 1024) // 2, (self.H - 768) // 2
        self.canvas = (self.ox + 32, self.oy + 84)
        self.clear_btn = (self.ox + 1024 - 32 - 132, self.oy + 22, 132, 44)
        self.grid = bytearray(GRID * GRID)
        self.last = None
        self.mnist = None
        self.result = None
        self.status = 'Draw a digit in the box on the left'
        self.helper = None
        self.start_helper()
        self.x.create_window('Snitch: digit classifier')

    def start_helper(self):
        try:
            self.helper = subprocess.Popen([HELPER], stdin=subprocess.PIPE,
                                           stdout=subprocess.PIPE)
            ready = self.helper.stdout.readline().decode().strip()
        except OSError as e:
            ready = 'ERR %s' % e
        if ready != 'READY':
            self.status = 'No accelerator: %s' % ready
            self.helper = None

    # ------------------------------------------------------------ drawing

    def rect(self, rgb, x, y, w, h):
        self.x.fill(rgb, [self.ox + x, self.oy + y, w, h])

    def text(self, x, y, s, size, fg, bg=BG):
        return draw_text(self.x, self.ox + x, self.oy + y, s, size, fg, bg)

    def redraw(self):
        self.x.fill(BG, [0, 0, self.W, self.H])
        self.text(32, 18, 'Draw a digit from 0 to 9', 'head', PAPER)
        bx, by, bw, bh = self.clear_btn
        self.x.fill(CARD, [bx, by, bw, bh])
        self.x.fill(LINE, [bx, by + bh - 2, bw, 2])
        draw_text(self.x, bx + (bw - text_width('Clear', 'body')) // 2, by + 5,
                  'Clear', 'body', PAPER, CARD)
        self.text(32, 732, 'mouse: draw  ·  C: clear  ·  Esc: quit', 'small', MUTED)
        self.draw_canvas()
        self.draw_panel()

    def draw_canvas(self):
        cx, cy = self.canvas
        size = GRID * CELL
        self.x.fill(LINE, [cx - 2, cy - 2, size + 4, size + 4])
        self.x.fill(INK_BG, [cx, cy, size, size])
        rects = []
        for gy in range(GRID):
            row = gy * GRID
            gx = 0
            while gx < GRID:
                if self.grid[row + gx]:
                    start = gx
                    while gx < GRID and self.grid[row + gx]:
                        gx += 1
                    rects.extend((cx + start * CELL, cy + gy * CELL, (gx - start) * CELL, CELL))
                gx += 1
        self.x.fill(PAPER, rects)

    def draw_preview(self):
        x0, y0 = 32, 578
        self.rect(LINE, x0 - 2, y0 - 2, 116, 116)
        self.rect(INK_BG, x0, y0, 112, 112)
        if not self.mnist:
            return
        levels = {}
        for i, v in enumerate(self.mnist):
            q = int(v * 7 + 0.5)
            if q:
                levels.setdefault(q, []).extend(
                    (self.ox + x0 + (i % 28) * 4, self.oy + y0 + (i // 28) * 4, 4, 4))
        for q, rects in levels.items():
            self.x.fill(blend(PAPER, INK_BG, q / 7.0), rects)

    def draw_scores(self):
        x0, y0, hmax = 190, 578, 84
        self.rect(BG, x0, y0, 300, 118)
        if not self.result:
            return
        logits = self.result['L']
        top = max(logits)
        exps = [2.718281828 ** ((v - top) / 1000.0) for v in logits]
        total = sum(exps)
        best = logits.index(top)
        for d in range(10):
            p = exps[d] / total
            h = max(2, int(p * hmax))
            bx = x0 + d * 29
            self.rect(DIM, bx, y0, 22, hmax - h)
            self.rect(ORANGE if d == best else GRAY, bx, y0 + hmax - h, 22, h)
            self.text(bx + (22 - text_width(str(d), 'small')) // 2, y0 + hmax + 4,
                      str(d), 'small', PAPER if d == best else MUTED)

    def card(self, y, label, color, digit, time_ns, note):
        self.rect(CARD, 512, y, 480, 196)
        self.rect(color, 512, y, 6, 196)
        self.text(536, y + 14, label, 'body', color, CARD)
        glyph = FONTS['huge'][2].get(digit) or FONTS['huge'][2]['–']
        dx = 540 + (110 - glyph[0]) // 2
        draw_text(self.x, self.ox + dx, self.oy + y - 6, digit, 'huge',
                  PAPER if time_ns else DIM, CARD)
        if time_ns:
            self.text(670, y + 72, ms(time_ns), 'head', PAPER, CARD)
        self.text(670, y + 124, note, 'small', MUTED, CARD)

    def draw_panel(self):
        r = self.result
        self.card(84, 'ARM Cortex-A9  ·  925 MHz', BLUE,
                  str(r['arm']) if r else '–', r['arm_ns'] if r else 0,
                  'plain C, the same network')
        self.card(296, 'Snitch cluster  ·  2× RISC-V  ·  %g MHz' % self.mhz, ORANGE,
                  str(r['snitch']) if r else '–', r['snitch_ns'] if r else 0,
                  '%d jobs over the bridge' % r['jobs'] if r else 'SSR + FREP, via /dev/snitch_job')
        self.rect(BG, 512, 500, 480, 40)
        if r:
            ratio = r['snitch_ns'] / max(r['arm_ns'], 1)
            msg = 'The ARM was %.1f× faster' % ratio
            self.text(512, 504, msg, 'body', PAPER)
        else:
            self.text(512, 504, self.status, 'small', MUTED)
        self.draw_breakdown()
        self.draw_preview()
        self.draw_scores()
        self.rect(BG, 32, 544, 460, 30)
        self.text(32, 546, 'the network sees 28×28', 'small', MUTED)
        if r:
            self.text(190, 546, 'Snitch confidence', 'small', MUTED)

    def draw_breakdown(self):
        x0, y0, w = 512, 546, 480
        self.rect(BG, x0, y0, w, 200)
        r = self.result
        if not r:
            return
        compute = r['cycles'] * 1000.0 / self.mhz
        parts = [
            ('copy into the scratchpad', ORANGE, max(r['device_ns'] - compute, 0)),
            ('bridge between ARM and window', PEACH, max(r['driver_ns'] - r['device_ns'], 0)),
            ('compute on the cluster', BLUE, compute),
            ('software on the ARM', GRAY, max(r['snitch_ns'] - r['driver_ns'], 0)),
        ]
        total = sum(p[2] for p in parts) or 1
        self.text(x0, y0, 'where the Snitch time went', 'small', MUTED)
        bx = x0
        for i, (_, color, ns) in enumerate(parts):
            seg = w - (bx - x0) if i == len(parts) - 1 else int(w * ns / total)
            self.rect(color, bx, y0 + 32, seg, 36)
            bx += seg
        for i, (name, color, ns) in enumerate(parts):
            y = y0 + 80 + i * 27
            self.rect(color, x0, y + 6, 16, 16)
            self.text(x0 + 28, y, name, 'small', PAPER)
            label = '%s  %d%%' % (ms(ns), int(100 * ns / total + 0.5))
            self.text(x0 + w - text_width(label, 'small'), y, label, 'small', PAPER)

    # ------------------------------------------------------------ input

    def paint(self, sx, sy):
        cx, cy = self.canvas
        gx, gy = (sx - cx) / CELL, (sy - cy) / CELL
        pts = [(gx, gy)]
        if self.last:
            lx, ly = self.last
            dist = max(abs(gx - lx), abs(gy - ly))
            steps = int(dist / (BRUSH * 0.4)) + 1
            pts = [(lx + (gx - lx) * t / steps, ly + (gy - ly) * t / steps)
                   for t in range(1, steps + 1)]
        self.last = (gx, gy)
        rects = []
        r = int(BRUSH) + 1
        for px, py in pts:
            for yy in range(int(py) - r, int(py) + r + 1):
                if not 0 <= yy < GRID:
                    continue
                for xx in range(int(px) - r, int(px) + r + 1):
                    if 0 <= xx < GRID and not self.grid[yy * GRID + xx] and \
                            (xx + 0.5 - px) ** 2 + (yy + 0.5 - py) ** 2 <= BRUSH * BRUSH:
                        self.grid[yy * GRID + xx] = 1
                        rects.extend((cx + xx * CELL, cy + yy * CELL, CELL, CELL))
        self.x.fill(PAPER, rects)

    def in_canvas(self, sx, sy):
        cx, cy = self.canvas
        return cx <= sx < cx + GRID * CELL and cy <= sy < cy + GRID * CELL

    def clear(self):
        self.grid = bytearray(GRID * GRID)
        self.mnist = self.result = None
        self.status = 'Draw a digit in the box on the left'
        self.draw_canvas()
        self.draw_panel()

    def classify(self):
        self.mnist = to_mnist(self.grid)
        if not self.mnist:
            return
        self.draw_preview()
        if not self.helper:
            self.draw_panel()
            return
        self.rect(CARD, 670, 84 + 72, 300, 46)
        self.rect(CARD, 670, 296 + 72, 300, 46)
        self.text(670, 296 + 80, 'computing...', 'body', MUTED, CARD)
        self.helper.stdin.write(bytes(int(v * 255 + 0.5) for v in self.mnist))
        self.helper.stdin.flush()
        line = self.helper.stdout.readline().decode().split()
        if not line or line[0] != 'OK':
            self.status = 'Accelerator error: %s' % ' '.join(line)
            self.result = None
        else:
            kv = dict(t.split('=', 1) for t in line[1:])
            self.result = {k: int(v) for k, v in kv.items() if k != 'L'}
            self.result['L'] = [int(v) for v in kv['L'].split(',')]
            if self.result['fails']:
                self.status = '%d jobs failed' % self.result['fails']
        self.draw_panel()

    def run(self):
        while True:
            ev = self.x.next_event()
            code = ev[0] & 0x7f
            if code == 12 and struct.unpack_from('<H', ev, 16)[0] == 0:      # Expose
                self.redraw()
            elif code == 2 and ev[1] in (KEY_ESC, KEY_Q):
                return
            elif code == 2 and ev[1] in (KEY_C, KEY_BACKSPACE):
                self.clear()
            elif code in (4, 5, 6):
                sx, sy = struct.unpack_from('<hh', ev, 24)
                if code == 4 and ev[1] == 1:
                    bx, by, bw, bh = self.clear_btn
                    if bx <= sx < bx + bw and by <= sy < by + bh:
                        self.clear()
                    elif self.in_canvas(sx, sy):
                        self.last = None
                        self.paint(sx, sy)
                elif code == 4 and ev[1] in (2, 3):
                    self.clear()
                elif code == 6 and struct.unpack_from('<H', ev, 28)[0] & 0x100:
                    if self.in_canvas(sx, sy) or self.last:
                        self.paint(sx, sy)
                elif code == 5 and ev[1] == 1 and self.last is not None:
                    self.last = None
                    self.classify()


def main():
    mhz = 18.0
    if '--mhz' in sys.argv:
        mhz = float(sys.argv[sys.argv.index('--mhz') + 1])
    Demo(mhz).run()


if __name__ == '__main__':
    main()

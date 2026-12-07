#!/usr/bin/env python3
"""Copy files to the DE1-SoC over the serial console, about 11 KB/s.

Instead of typing base64 through tmux in small chunks (about 1.3 KB/s), it
starts `base64 -d` on the board with echo off and writes the whole file
straight to the serial port, then checks the board's sha256sum against the
local one and retries up to three times.

Needs a tmux session running picocom on the console. picocom must stay open
during the transfer: it holds the port at 115200 (without it the port falls
back to 9600 baud and the data arrives garbled).

    tmux new-session -d -s de1-uart 'picocom -b 115200 /dev/ttyUSB0'
    tools/uart_send_fast.py LOCAL_FILE /absolute/path/on/board [...]

Several files: pass pairs, LOCAL1 REMOTE1 LOCAL2 REMOTE2 ... A tarball is
usually simpler: send one .tgz, then untar it on the board.

Environment: UART_TMUX_SESSION (default de1-uart), UART_PORT (default
/dev/ttyUSB0).
"""
import base64
import hashlib
import os
import subprocess
import sys
import termios
import time

SESSION = os.environ.get('UART_TMUX_SESSION', 'de1-uart')
PORT = os.environ.get('UART_PORT', '/dev/ttyUSB0')


def keys(line):
    subprocess.check_call(['tmux', 'send-keys', '-t', SESSION, line,
                           'Enter'])


def pane():
    return subprocess.check_output(['tmux', 'capture-pane', '-p', '-J', '-t',
                                    SESSION, '-S', '-50']).decode()


def send(local, remote):
    with open(local, 'rb') as f:
        raw = f.read()
    want = hashlib.sha256(raw).hexdigest()
    data = base64.encodebytes(raw)
    for _ in range(3):
        keys('clear; stty -echo; base64 -d > %s; stty echo; sha256sum %s | '
             'cut -c1-64 | sed s/^/SUM=/' % (remote, remote))
        time.sleep(1.5)
        t = time.time()
        fd = os.open(PORT, os.O_WRONLY | os.O_NOCTTY)
        try:
            for i in range(0, len(data), 4096):
                os.write(fd, data[i:i + 4096])
            os.write(fd, b'\x04')           # Ctrl-D ends base64 -d's input
            termios.tcdrain(fd)
        finally:
            os.close(fd)
        got = None
        for _ in range(60):
            time.sleep(1)
            for line in pane().splitlines():
                if line.startswith('SUM='):
                    got = line[4:].strip()
            if got:
                break
        ok = got == want
        print('%s %s -> %s, %d bytes, %.0f s%s' % (
            'ok ' if ok else 'BAD', local, remote, len(raw), time.time() - t,
            '' if ok else ' (board sha256 %s)' % got), flush=True)
        if ok:
            return
    sys.exit('uart_send_fast: giving up on %s' % local)


def main(argv):
    if len(argv) < 2 or len(argv) % 2:
        sys.exit(__doc__)
    if subprocess.call(['tmux', 'has-session', '-t', SESSION],
                       stderr=subprocess.DEVNULL) != 0:
        sys.exit("uart_send_fast: no tmux session '%s' holding the console"
                 % SESSION)
    if subprocess.call(['pgrep', '-x', 'picocom'],
                       stdout=subprocess.DEVNULL) != 0:
        sys.exit('uart_send_fast: picocom is not running; the port would '
                 'fall back to 9600 baud')
    for local, remote in zip(argv[0::2], argv[1::2]):
        if not remote.startswith('/'):
            sys.exit('uart_send_fast: the board path must be absolute: %s'
                     % remote)
        send(local, remote)


if __name__ == '__main__':
    main(sys.argv[1:])

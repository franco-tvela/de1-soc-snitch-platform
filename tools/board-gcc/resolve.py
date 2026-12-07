#!/usr/bin/env python3
"""Work out and download the .debs that put gcc on the DE1-SoC board.

The board runs Ubuntu 16.04 (armhf) with no network. Its installed set is in
board_pkgs.txt (name:arch version). Packages built from the same source as
something already on the board are pinned to the board's exact version
(gcc-5 parts to cpp-5's, glibc parts to libc6's), fetched from Launchpad,
which keeps every published version.
"""
import os
import re
import subprocess
import sys
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
WANT = ['gcc', 'libc6-dev']
LP = 'https://launchpad.net/ubuntu/+archive/primary/+files/'


def parse_packages(path):
    out = {}
    cur = {}
    with open(path, encoding='utf-8', errors='replace') as f:
        for line in f:
            if line == '\n':
                if 'Package' in cur:
                    out[cur['Package']] = cur
                cur = {}
            elif line[0] not in ' \t' and ':' in line:
                k, v = line.split(':', 1)
                cur[k] = v.strip()
    return out


def main():
    board = {}
    with open(os.path.join(HERE, 'board_pkgs.txt')) as f:
        for line in f:
            name, ver = line.split()
            board[name.split(':')[0]] = ver
    idx = parse_packages(os.path.join(HERE, 'Packages.xenial'))
    idx.update(parse_packages(os.path.join(HERE, 'Packages.xenial-updates')))
    provides = {}
    for p in idx.values():
        for prov in p.get('Provides', '').split(','):
            prov = prov.strip().split(' ')[0]
            if prov:
                provides.setdefault(prov, p['Package'])

    pin = {'gcc-5': board['cpp-5'], 'glibc': board['libc6'],
           'gcc-defaults': board['cpp']}

    def version_for(name):
        p = idx[name]
        src = p.get('Source', name).split(' ')[0]
        return pin.get(src, p['Version'])

    todo = list(WANT)
    chosen = {}
    while todo:
        name = todo.pop()
        if name in chosen or name in board:
            continue
        if name not in idx:
            if name in provides:
                todo.append(provides[name])
                continue
            sys.exit('unknown package: %s' % name)
        ver = version_for(name)
        nover = re.sub(r'^\d+:', '', ver)
        fname = '%s_%s_%s.deb' % (name, nover, idx[name]['Architecture'])
        dest = os.path.join(HERE, 'debs', fname)
        if not os.path.exists(dest):
            print('fetch', fname)
            urllib.request.urlretrieve(LP + fname, dest)
        chosen[name] = ver
        ctl = subprocess.check_output(['dpkg-deb', '-f', dest, 'Depends',
                                       'Pre-Depends']).decode()
        for line in ctl.splitlines():
            line = line.split(':', 1)[-1]
            for dep in line.split(','):
                alts = [a.strip().split(' ')[0].split(':')[0]
                        for a in dep.split('|') if a.strip()]
                if not alts or any(a in board or a in chosen for a in alts):
                    continue
                todo.append(alts[0])
    for n in sorted(chosen):
        print('%-20s %s' % (n, chosen[n]))


if __name__ == '__main__':
    main()

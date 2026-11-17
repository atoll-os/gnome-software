#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Copy a gnome-pwa-list catalog, replacing the remote icon URLs listed in an
# overrides file (see data/webapps/icon-overrides.txt).
#
# Usage: patch-webapp-icons.py OVERRIDES INPUT OUTPUT

import re
import sys


def read_overrides(path):
    overrides = {}
    with open(path, encoding='utf-8') as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith('#'):
                continue
            old, new, size = line.split()
            overrides[old] = (new, size)
    return overrides


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    overrides = read_overrides(sys.argv[1])

    with open(sys.argv[2], encoding='utf-8') as f:
        text = f.read()

    for old, (new, size) in overrides.items():
        pattern = re.compile(
            r'<icon type="remote" width="\d+" height="\d+">%s</icon>'
            % re.escape(old))
        text = pattern.sub(
            '<icon type="remote" width="%s" height="%s">%s</icon>'
            % (size, size, new), text)

    with open(sys.argv[3], 'w', encoding='utf-8') as f:
        f.write(text)


if __name__ == '__main__':
    main()

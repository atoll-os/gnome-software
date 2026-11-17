#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Check that every remote icon in the given web app catalogs can be fetched
# and is served as an image. Needs network access, so it is not run by the
# test suite; run it by hand, ideally on the patched catalogs from the build
# directory, e.g.
#
#   build-aux/check-webapp-icons.py build/gnome-pwa-list-foss.xml \
#                                   build/gnome-pwa-list-proprietary.xml
#
# With no arguments the unpatched catalogs from the gnome-pwa-list submodule
# are checked. Exits with 1 if any icon is broken.

import os
import sys
import urllib.request
import xml.etree.ElementTree as ET


def icon_urls(path):
    for icon in ET.parse(path).getroot().iter('icon'):
        if icon.get('type') == 'remote' and icon.text:
            yield icon.text.strip()


def check(url):
    request = urllib.request.Request(url, headers={'User-Agent': 'Mozilla/5.0'})
    try:
        with urllib.request.urlopen(request, timeout=30) as response:
            content_type = response.headers.get_content_type()
    except Exception as e:
        return str(e)
    if not content_type.startswith('image/'):
        return 'content type %s' % content_type
    return None


def main():
    files = sys.argv[1:]
    if not files:
        base = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                            '..', 'subprojects', 'gnome-pwa-list')
        files = [os.path.join(base, 'gnome-pwa-list-foss.xml'),
                 os.path.join(base, 'gnome-pwa-list-proprietary.xml')]

    urls = sorted({url for f in files for url in icon_urls(f)})
    broken = 0
    for url in urls:
        error = check(url)
        if error:
            broken += 1
            print('BROKEN %s (%s)' % (url, error))
    print('%d icons checked, %d broken' % (len(urls), broken))
    sys.exit(1 if broken else 0)


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""T11 (screenshot review 2026-12-10): the Car tab of the web page (TL in components/cn_web/src/cn_web_html.c) and the app's Car tab
(VehicleScreen.kt + strings_vehicle.xml) must agree in order, label and decimals.

Usage: python3 scripts/check_app_web_tiles.py [app-vehicle-dir]
The app source lives outside this repository (default C:\\dev\\my\\sync-chain-fixes\\CarNavigationHelper-clean, or $CN_APP_SRC, or /mnt/c/dev/my/... under WSL).
When the app source is not found the check is SKIPPED with a message (exit 0): it is a cross-repository comparison, not a firmware gate.
Exit 1 on any difference.
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# 10q: the web page's tile heights add up (2 * pad + label + value + 18 = tile height) for every grid; this part needs no app source
_src = open(os.path.join(ROOT, 'components/cn_web/src/cn_web_html.c'), encoding='utf-8').read()
_src = re.sub(r'"\s*\n\s*(?:/\*.*?\*/\s*)?"', '', _src, flags=re.S)
_grids = [('phone', r':root\{--th:(\d+)px;--pv:(\d+)px;--lh:(\d+)px;--vh:(\d+)px', None),
          ('small', r'\.g\.s\{[^}]*?--th:(\d+)px;--pv:(\d+)px;--lh:(\d+)px;--vh:(\d+)px', None),
          ('car wide', r'#tiles\{[^}]*?--th:(\d+)px;--pv:(\d+)px;--vh:(\d+)px', 22),
          ('charge / hero wide', r'#ctl,#bh\{--th:(\d+)px;--pv:(\d+)px;--vh:(\d+)px', 22)]
WEB_TILES = {}
for _n, _re, _lh in _grids:
    _m = re.search(_re, _src)
    if not _m:
        print('CHECK FAIL: tile height rule "%s" not found in cn_web_html.c' % _n)
        sys.exit(1)
    _v = [int(x) for x in _m.groups()]
    th, pv = _v[0], _v[1]
    lh, vh = (_v[2], _v[3]) if _lh is None else (_lh, _v[2])
    if th != 2 * pv + lh + vh + 18:
        print('CHECK FAIL: web tile "%s": %d != 2 * %d + %d + %d + 18' % (_n, th, pv, lh, vh))
        sys.exit(1)
    WEB_TILES[_n] = (th, pv, lh, vh)
print('web tile heights add up: ' + ', '.join('%s %d px' % (k, v[0]) for k, v in WEB_TILES.items()))

cands = [sys.argv[1] if len(sys.argv) > 1 else None, os.environ.get('CN_APP_SRC'),
         '/mnt/c/dev/my/sync-chain-fixes/CarNavigationHelper-clean', 'C:/dev/my/sync-chain-fixes/CarNavigationHelper-clean']
app = next((c for c in cands if c and os.path.isdir(c)), None)
if app is None:
    print('check_app_web_tiles: app source not found: SKIPPED (set CN_APP_SRC)')
    sys.exit(0)

html = open(os.path.join(ROOT, 'components/cn_web/src/cn_web_html.c'), encoding='utf-8').read()
m = re.search(r'var TL=\[(.*?)\],MV=', html, re.S)
if not m:
    print('CHECK FAIL: TL not found in cn_web_html.c')
    sys.exit(1)
body = re.sub(r'"\s*\n\s*"', '', m.group(1))
web = []
for t in re.finditer(r"\['([^']+)',\[([^\]]*)\],(\d),(\d+)(?:,(\d))?\]", body):
    web.append((t.group(1), re.findall(r"'([A-Z0-9_]+)'", t.group(2)), int(t.group(4)), t.group(5) == '1'))

base = os.path.join(app, 'app/src/main')
screen = open(os.path.join(base, 'java/com/smsoft/carnavigationhelper/vehicle/ui/VehicleScreen.kt'), encoding='utf-8').read()
strings = open(os.path.join(base, 'res/values/strings_vehicle.xml'), encoding='utf-8').read()
res = dict(re.findall(r'<string name="([a-z0-9_]+)"[^>]*>(.*?)</string>', strings))
rows = re.findall(r'tile\(R\.string\.(\w+),\s*((?:SignalIds\.\w+,?\s*)+)(?:decimals = (\d+))?(?:,\s*floor = (true))?\)', screen)
if not rows:
    print('CHECK FAIL: no tile(...) rows found in VehicleScreen.kt')
    sys.exit(1)
fail = 0
if len(rows) != len(web):
    print('CHECK FAIL: %d tiles in the app, %d in the web page' % (len(rows), len(web)))
    fail = 1
for i, (r, w) in enumerate(zip(rows, web)):
    label = res.get(r[0], '?').replace("\\'", "'")
    ids = re.findall(r'SignalIds\.(\w+)', r[1])
    dec = int(r[2]) if r[2] != '' else None
    if label != w[0]:
        print('CHECK FAIL: tile %d label: app "%s" web "%s"' % (i + 1, label, w[0])); fail = 1
    if ids != w[1]:
        print('CHECK FAIL: tile %d signals: app %s web %s' % (i + 1, ids, w[1])); fail = 1
    if (r[3] == 'true') != w[3]:
        print('CHECK FAIL: tile %d floor flag: app %s web %s' % (i + 1, r[3] == 'true', w[3])); fail = 1
    if dec is not None and dec != w[2]:
        print('CHECK FAIL: tile %d (%s) decimals: app %d web %d' % (i + 1, label, dec, w[2])); fail = 1
if fail == 0:
    print('app / web Car tab in step (%d tiles: order, labels, signals, decimals)' % len(web))
sys.exit(fail)

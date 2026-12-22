#!/usr/bin/env python3
"""Baut main/web/deye/ zu einer einzigen deye.html zusammen (und zurueck).

Die Weboberflaeche liegt als Geruest (index.html) plus je einer Datei pro
<style>-/<script>-Block in main/web/deye/. Im Geruest steht an der Stelle
jedes Blocks nur die Marke  @@include:<datei>@@ . Der Bau ersetzt jede Marke
durch den Dateiinhalt -- Byte fuer Byte, ohne etwas zu veraendern.

  web_build.py build <quelle-verzeichnis> <ziel.html>   (ruft CMake auf)
  web_build.py split <deye.html> <ziel-verzeichnis>     (einmalig / Rueckweg)
"""
import os
import re
import sys

MARK = "@@include:%s@@"
MARK_RE = re.compile(r"@@include:([A-Za-z0-9_.\-]+)@@")

# Namen der Bloecke in der Reihenfolge, in der sie in der Seite stehen.
NAMES = ["00-farbschema-frueh.js", "style.css", "10-system.js", "20-zaehler-deye.js",
         "30-wirkungsgrad.js", "40-register.js", "50-energie.js", "60-farbschema.js",
         "70-karten.js", "80-einstellungen.js"]


def build(src, dst):
    with open(os.path.join(src, "index.html"), encoding="utf-8", newline="") as f:
        page = f.read()

    def put(m):
        with open(os.path.join(src, m.group(1)), encoding="utf-8", newline="") as f:
            return f.read()

    out = MARK_RE.sub(put, page)
    if MARK_RE.search(out):
        sys.exit("web_build: eine eingefuegte Datei enthaelt selbst eine Marke")
    os.makedirs(os.path.dirname(os.path.abspath(dst)), exist_ok=True)
    old = None
    if os.path.exists(dst):
        with open(dst, encoding="utf-8", newline="") as f:
            old = f.read()
    if old != out:                       # unveraendert: Zeitstempel bleibt
        with open(dst, "w", encoding="utf-8", newline="") as f:
            f.write(out)


def split(page_path, dst):
    with open(page_path, encoding="utf-8", newline="") as f:
        page = f.read()
    if MARK_RE.search(page):
        sys.exit("web_build: die Seite enthaelt bereits eine Marke")
    blocks = list(re.finditer(r"<(style|script)(?![^>]*\bsrc=)[^>]*>", page))
    if len(blocks) != len(NAMES):
        sys.exit("web_build: %d Bloecke gefunden, %d Namen bekannt" % (len(blocks), len(NAMES)))
    os.makedirs(dst, exist_ok=True)
    out, pos = [], 0
    for m, name in zip(blocks, NAMES):
        end = page.index("</%s>" % m.group(1), m.end())
        if name.endswith(".css") != (m.group(1) == "style"):
            sys.exit("web_build: Block %s passt nicht zu seinem Namen" % name)
        with open(os.path.join(dst, name), "w", encoding="utf-8", newline="") as f:
            f.write(page[m.end():end])
        out.append(page[pos:m.end()])
        out.append(MARK % name)
        pos = end
    out.append(page[pos:])
    with open(os.path.join(dst, "index.html"), "w", encoding="utf-8", newline="") as f:
        f.write("".join(out))


if __name__ == "__main__":
    if len(sys.argv) == 4 and sys.argv[1] == "build":
        build(sys.argv[2], sys.argv[3])
    elif len(sys.argv) == 4 and sys.argv[1] == "split":
        split(sys.argv[2], sys.argv[3])
    else:
        sys.exit(__doc__)

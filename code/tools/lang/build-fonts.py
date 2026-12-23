#!/usr/bin/env python3
"""Builds the launcher's fonts (assets/fonts/*.ttf) from the Google Fonts originals - 0.9.0 (agent Y).

    python3 tools/lang/build-fonts.py

The launcher draws plain ASCII with its baked fonts (status_font*.h); any other text goes through
ps4_text.cpp (HarfBuzz shaping + stb_truetype) with these files. Each is a static instance of a
variable font (regular 400, bold 800 / 700) cut down to the characters the launcher can need:
  latin  Nunito (the baked fonts' family): Latin, Latin-1, Latin Extended A/B/Additional, Cyrillic,
         Greek, punctuation, arrows - every European language plus Turkish, Vietnamese, Indonesian
  sc/jp/kr  Noto Sans SC / JP / KR: every character of the zh/ja/ko language files, plus the common
         sets (GB2312, JIS X 0208, KS X 1001: game titles and PS4 user names), kana and CJK punctuation
  arabic Noto Sans Arabic (Arabic and Urdu), deva Noto Sans Devanagari (Hindi), beng Noto Sans Bengali
All fonts: SIL Open Font License 1.1 (assets/fonts/OFL-*.txt). The originals are downloaded once into
tools/lang/.font-src/ (not kept in git). Needs fontTools (pip install fonttools).
"""
import os
import sys
import urllib.request

from fontTools.ttLib import TTFont
from fontTools.varLib import instancer
from fontTools import subset

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
SRC = os.path.join(HERE, ".font-src")
OUT = os.path.join(ROOT, "assets", "fonts")
LANG = os.path.join(ROOT, "assets", "lang")
GF = "https://raw.githubusercontent.com/google/fonts/main/ofl/"

FONTS = {  # name: (google fonts path, bold weight)
    "latin": ("nunito/Nunito%5Bwght%5D.ttf", 800),
    "sc": ("notosanssc/NotoSansSC%5Bwght%5D.ttf", 700),
    "jp": ("notosansjp/NotoSansJP%5Bwght%5D.ttf", 700),
    "kr": ("notosanskr/NotoSansKR%5Bwght%5D.ttf", 700),
    "arabic": ("notosansarabic/NotoSansArabic%5Bwdth,wght%5D.ttf", 700),
    "deva": ("notosansdevanagari/NotoSansDevanagari%5Bwdth,wght%5D.ttf", 700),
    "beng": ("notosansbengali/NotoSansBengali%5Bwdth,wght%5D.ttf", 700),
}
LICENSES = {"latin": "nunito/OFL.txt", "noto": "notosanssc/OFL.txt"}


def fetch(path):
    os.makedirs(SRC, exist_ok=True)
    local = os.path.join(SRC, path.replace("/", "_").replace("%5B", "[").replace("%5D", "]"))
    if not os.path.exists(local):
        print("downloading", GF + path)
        urllib.request.urlretrieve(GF + path, local)
    return local


def lang_chars(codes):
    chars = set()
    for code in codes:
        p = os.path.join(LANG, code + ".txt")
        if os.path.exists(p):
            with open(p, encoding="utf-8") as f:
                chars |= set(f.read())
    return chars


def legacy_set(codec, rows):
    """The characters of a two-byte EUC charset's rows (GB2312, JIS X 0208, KS X 1001)."""
    out = set()
    for r in rows:
        for c in range(0xA1, 0xFF):
            try:
                out |= set(bytes([0xA0 + r, c]).decode(codec))
            except UnicodeDecodeError:
                pass
    return out


def ranges(*pairs):
    s = set()
    for a, b in pairs:
        s |= {chr(c) for c in range(a, b + 1)}
    return s


COMMON = ranges((0x20, 0x7E), (0xA0, 0xFF), (0x2000, 0x206F), (0x20A0, 0x20BF), (0x2190, 0x21FF))
CJK_COMMON = COMMON | ranges((0x3000, 0x30FF), (0xFF00, 0xFFEF))
CHARS = {
    "latin": COMMON | ranges((0x100, 0x24F), (0x300, 0x36F), (0x370, 0x3FF), (0x400, 0x52F), (0x1E00, 0x1EFF),
                             (0x2100, 0x215F), (0x2460, 0x24FF), (0x25A0, 0x25FF)),
    "sc": CJK_COMMON | lang_chars(["zh"]) | legacy_set("gb2312", range(1, 88)),
    "jp": CJK_COMMON | lang_chars(["ja"]) | legacy_set("euc_jp", range(1, 85)),
    "kr": CJK_COMMON | lang_chars(["ko"]) | legacy_set("euc_kr", range(1, 94)) | ranges((0x3130, 0x318F)),
    "arabic": COMMON | ranges((0x600, 0x6FF), (0x750, 0x77F), (0xFB50, 0xFDFF), (0xFE70, 0xFEFF)),
    "deva": COMMON | ranges((0x900, 0x97F), (0xA8E0, 0xA8FF), (0x1CD0, 0x1CFF), (0x200C, 0x200D)),
    "beng": COMMON | ranges((0x980, 0x9FF), (0x964, 0x965), (0x200C, 0x200D)),
}


def build(name, weight):
    path, bold_weight = FONTS[name]
    font = TTFont(fetch(path))
    axes = {"wght": weight}
    if "fvar" in font and any(a.axisTag == "wdth" for a in font["fvar"].axes):
        axes["wdth"] = 100
    font = instancer.instantiateVariableFont(font, axes)
    opts = subset.Options()
    opts.layout_features = ["*"]  # keep all shaping (Arabic joining, Indic conjuncts, kerning)
    opts.name_IDs = ["*"]
    opts.notdef_outline = True
    opts.hinting = False  # stb_truetype doesn't hint
    opts.drop_tables += ["DSIG"]
    sub = subset.Subsetter(opts)
    sub.populate(unicodes=[ord(c) for c in CHARS[name]])
    sub.subset(font)
    out = os.path.join(OUT, f"{name}-{'bold' if weight != 400 else 'regular'}.ttf")
    font.save(out)
    print(f"{out}: {os.path.getsize(out) // 1024} KiB, {len(font.getGlyphOrder())} glyphs")


def main():
    os.makedirs(OUT, exist_ok=True)
    only = sys.argv[1:]
    for name, (_, bold) in FONTS.items():
        if only and name not in only:
            continue
        build(name, 400)
        build(name, bold)
    for tag, path in LICENSES.items():
        with open(fetch(path), "rb") as f, open(os.path.join(OUT, f"OFL-{tag}.txt"), "wb") as o:
            o.write(f.read())


if __name__ == "__main__":
    main()

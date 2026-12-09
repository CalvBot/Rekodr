# Builds marks.ttf, the brand marks the top bar's link buttons show (ui.cpp top_links) and Rekodr's own, from the
# SVGs in assets\marks: Simple Icons 16.37.0 (simple-icons on npm, CC0), Rekodr's mono logo
# (assets\icons\rekodr-logo.svg as one path), and Rekodr's own question mark for Help, drawn with the Ko-fi cup's
# stroke so it weighs the same as the marks beside it. Discord, GitHub and Ko-fi are their owners' trademarks, used
# as links to them under each brand's guidelines (github.com/logos, discord.com/branding, more.ko-fi.com/brand-assets).
#
# Each mark is one glyph filling the em square, at the code points ui.cpp's ICON_MARK_* name. The atlas merges the
# font into the icon font, so the marks are rasterized like every other icon, at the window's size.
#
#   python app\fonts\marks.py     (needs fontTools)
import os
import re

from fontTools.fontBuilder import FontBuilder
from fontTools.pens.cu2quPen import Cu2QuPen
from fontTools.pens.transformPen import TransformPen
from fontTools.pens.ttGlyphPen import TTGlyphPen
from fontTools.svgLib.path import parse_path

HERE = os.path.dirname(os.path.abspath(__file__))
MARKS = os.path.join(HERE, "..", "..", "assets", "marks")
UPM = 2400  # each SVG's square view box fills the em
GLYPHS = [("discord", 0xE000), ("github", 0xE001), ("kofi", 0xE002), ("rekodr", 0xE003), ("help", 0xE004)]

fb = FontBuilder(UPM, isTTF=True)
names = [".notdef"] + [n for n, _ in GLYPHS]
fb.setupGlyphOrder(names)
fb.setupCharacterMap({cp: n for n, cp in GLYPHS})
glyphs = {".notdef": TTGlyphPen(None).glyph()}
for name, _ in GLYPHS:
    svg = open(os.path.join(MARKS, name + ".svg"), encoding="ascii").read()
    pen = TTGlyphPen(None)
    k = UPM / float(re.search(r'viewBox="0 0 ([0-9.]+)', svg).group(1))
    # SVG's y runs down, a font's up
    parse_path(re.search(r' d="([^"]+)"', svg).group(1),
               TransformPen(Cu2QuPen(pen, max_err=1, reverse_direction=True), (k, 0, 0, -k, 0, UPM)))
    glyphs[name] = pen.glyph()
fb.setupGlyf(glyphs)
fb.setupHorizontalMetrics({n: (UPM, glyphs[n].xMin if hasattr(glyphs[n], "xMin") else 0) for n in names})
fb.setupHorizontalHeader(ascent=UPM, descent=0)
fb.setupNameTable({"familyName": "Rekodr Marks", "styleName": "Regular"})
fb.setupOS2(sTypoAscender=UPM, sTypoDescender=0, usWinAscent=UPM, usWinDescent=0)
fb.setupPost()
fb.save(os.path.join(HERE, "marks.ttf"))

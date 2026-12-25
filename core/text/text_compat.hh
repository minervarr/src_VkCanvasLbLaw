#pragma once
// Migration header for code written before text left Canvas (refactor phase 4).
//
// Canvas no longer has text(), textWidth(), button(), useTextAtlas() and the
// rest: draw cannot name a font. Those calls now live on TextCanvas
// (text_canvas.hh). This header restores the OLD CALL SHAPE with one token:
//
//     canvas.text("hi", x, y, 18, col::text);      // before
//     textOf(canvas).text("hi", x, y, 18, col::text);   // after
//
// textOf(canvas) is exactly TextCanvas::of(canvas): one TextCanvas per Canvas,
// created on first use, alive as long as the Canvas. Same argument lists, same
// output (the deprecated MTSDF-named aliases were removed 2026-12-23).
//
// Mechanical rewrite for a consumer (GNU sed; review the diff):
//
//   sed -E -i 's/\b(c|canvas|cv)\.(text|textWidth|textWidthStyled|textStyled|textRight|textCentered|textTransformed|button|mathGlyph|useTextAtlas|useExactText|quadAtlasRect|occlude|prefixFitStyled|textAtlas|textAtlas)\(/textOf(\1).\2(/g' src/*.cc
//
// New code should write TextCanvas::of(canvas) (or keep a TextCanvas& around)
// and include text_canvas.hh; this header is the bridge, not the destination.

#include "text_canvas.hh"

inline TextCanvas& textOf(Canvas& canvas) { return TextCanvas::of(canvas); }
inline const TextCanvas& textOf(const Canvas& canvas) { return TextCanvas::of(canvas); }

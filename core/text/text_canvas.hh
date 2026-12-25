#pragma once
// TextCanvas: text on a Canvas. This is the whole text surface of vk_canvas,
// split out of Canvas in refactor phase 4 (see docs/REFACTOR_ROADMAP.tex).
//
// A TextCanvas holds a `Canvas&` plus the font state, and emits into the SAME
// streams the Canvas uses (curve records for Exact text, the quad buffer you
// give it for Sharp), under the same setClip() and setRotation(). Canvas
// itself has no text, no font include and no font link.
//
//   Canvas canvas(curves, w, h, 0, 0, 0, 0);
//   TextCanvas& text = TextCanvas::of(canvas);        // one per Canvas
//   text.useTextAtlas(&font, &quads);
//   canvas.rect(...);                                 // shapes: Canvas
//   text.text("hello", x, y, 18, col::text);          // text:   TextCanvas
//
// of() creates the TextCanvas on first use and keeps it alive exactly as long
// as the Canvas (it lives in Canvas::attachment(), a slot draw never reads), so
// there is one font state per Canvas no matter who asks: the app, a widget, or
// text_util. A reference from of() is valid until the Canvas is destroyed.
//
// ── Choosing a text path ────────────────────────────────────────────────────
// Text has exactly two paths. A TextCanvas draws through the one you give it;
// with none, text draws nothing and a Debug build asserts.
//
//   Sharp  (default for live apps)  useTextAtlas(&rasterFont, &quads)
//          RasterFont: each glyph baked once per size, then ONE textured quad
//          per glyph per frame. For static text (UI labels, lists).
//   Exact  (offline export ONLY)    useExactText(&outlineCache, face)
//          vfe::OutlineCache outlines transformed on the CPU and emitted as
//          winding-fill curve records, per frame, per glyph. Heavy BY DESIGN:
//          it is never a live mode and never the implicit default (nothing
//          selects it for you). Use it to render a frame to a file at any
//          size or rotation; never to animate text in a running UI.
// Never re-render continuously just to animate static text: draw it once with
// Sharp. Text that rotates or scales continuously goes through Exact until the
// exact-curves GPU path lands (font-engine phase F3). The distance-field path
// that used to serve moving text was removed on 2026-12-23 (git tag
// `mtsdf-final` in both repositories).

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

#include "canvas.hh"
#include "text_font.hh"   // TextFont, FontStyle, GlyphQuad

namespace vfe { class OutlineCache; using FaceId = uint32_t; }   // outline_cache.hh

class TextCanvas {
public:
  // The TextCanvas of `canvas`, created on first use. Never null, never moves.
  static TextCanvas& of(Canvas& canvas);
  // For measuring through a const Canvas: only the const members are meant to
  // be called on the result. The first call still creates the (empty) state,
  // which is a cache slot, not observable canvas state.
  static const TextCanvas& of(const Canvas& canvas) { return of(const_cast<Canvas&>(canvas)); }

  TextCanvas(const TextCanvas&) = delete;
  TextCanvas& operator=(const TextCanvas&) = delete;

  Canvas& canvas() const { return c_; }

  // Route text through a glyph ATLAS (Sharp = RasterFont).
  // Glyph quads are appended to quadOut (TextFont::FLOATS_PER_VERT floats per
  // vertex) for the text pipeline to draw; text()/button labels and textWidth()
  // use this font's metrics. Pass nullptr to clear. Any TextFont works; today
  // that is RasterFont.
  void useTextAtlas(const TextFont* font, std::vector<float>* quadOut) {
    atlas_ = font; quads_ = quadOut;
  }

  // Route text through the EXACT path: outlines from `cache` (face `face`),
  // transformed on the CPU and emitted as the canvas's own winding-fill curve
  // records (types 4/5/6, one non-zero draw group per text call, the same
  // machinery as fillPolygons). No atlas, no per-size bake, any size and any
  // rotation are exact, and nothing is quantised to a pixel.
  //
  // OFFLINE EXPORT ONLY. Every glyph costs its outline's segments in curve
  // records PER FRAME (roughly 20-80 records for a Latin glyph) which the
  // compute rasteriser then tiles and fills; that is heavy by design and why
  // this is never a live mode and never the default. When set it takes
  // precedence over useTextAtlas(). Pass nullptr to clear.
  //
  // Scope: one face, Roman only (textStyled falls back to text()), GPOS pair
  // kerning included (OutlineCache::kernEm, the same pairs the atlas fonts use),
  // so textWidth()/textCentered()/button() work. The clip is honoured per glyph
  // (a glyph straddling the clip edge is kept whole: the winding fill needs the
  // edges beyond it), and occlude() does not touch these records. `cache` must
  // outlive the Canvas; the cache is a thread-safe memo, so one cache may serve
  // many Canvases.
  void useExactText(const vfe::OutlineCache* cache, vfe::FaceId face) {
    exact_ = cache; exactFace_ = face;
  }

  // The active atlas font (for 2D math layout that needs OpenType MATH metrics,
  // constants and stretchy constructions). nullptr if text isn't atlas-routed.
  const TextFont* textAtlas() const { return atlas_; }

  // Measure text width in pixels at the given cap-height size.
  float textWidth(std::string_view str, float size) const;

  // Draw text. x,y is the top-left corner of the text box.
  void text(std::string_view str, float x, float y, float size, Color c);

  // Draw text rotated by `radians` (clockwise on screen, y down) about (x, y),
  // the same top-left anchor text() uses; the whole string turns rigidly, and an
  // active Canvas::setRotation() still applies on top. Radians 0 is exactly
  // text().
  //
  // One self-contained call rather than a text-transform setter (state that
  // leaks into every later text() call unless reset); the pivot is the anchor
  // you already name. Works on every path: Exact turns the outlines exactly; an
  // atlas path rotates the glyph quads, and Sharp's per-size coverage blurs
  // when rotated: use Exact for rotating text. Rotation
  // only; a general affine (shear, non-uniform scale) is not offered.
  void textTransformed(std::string_view str, float x, float y, float size,
                       float radians, Color c);

  // Draw text in a named style (Roman/Bold/Italic/Math) via the font's style map.
  // x,y is the top-left corner. Codepoints the style lacks fall back to the
  // default face. Roman delegates to text(). Requires an atlas font.
  void textStyled(std::string_view str, float x, float y, float size, Color c, FontStyle style);
  // Width of `str` in `style` at `size` (matches textStyled's advance).
  float textWidthStyled(std::string_view str, float size, FontStyle style) const;

  // The longest prefix of `str` that fits `maxW`, as a byte offset, in ONE
  // pass with no allocation. The answer is IDENTICAL to measuring every prefix
  // with textWidthStyled() (that function accumulates `kern(prev, cp) +
  // advance(cp)` left to right from prevCp = 0, so the running total at a
  // codepoint boundary IS that prefix's width), at O(n) instead of O(n^2).
  //
  // Returns the byte offset (always a codepoint boundary; 0 if nothing fits,
  // str.size() if all of it does). `outWidth` receives that prefix's width.
  // `outLastSpace` receives the byte offset of the last ' ' at or before the
  // cut, or npos, which is what a word-wrap needs.
  size_t prefixFitStyled(std::string_view str, float maxW, float size, FontStyle style,
                         float* outWidth = nullptr, size_t* outLastSpace = nullptr) const;

  // Draw text right-aligned: right edge of the text lands at rightX.
  void textRight(std::string_view str, float rightX, float y, float size, Color c);

  // Draw text horizontally centered at cx.
  void textCentered(std::string_view str, float cx, float y, float size, Color c);

  // Filled rounded button with a centered label.
  void button(float x, float y, float w, float h,
              std::string_view label, Color bg, Color fg, float radius = 0.0f);

  // Draw a fast solid rectangular quad through the text-atlas pipeline
  // (bypassing curve generation). Falls back to Canvas::rect() with no atlas.
  void quadAtlasRect(float x, float y, float w, float h, Color c);

  // Draw one math glyph addressed by key = (fontId<<24)|gid at pen (penX,
  // baselineY), honoring the active clip + rotation. For math-italic atoms and
  // stretched radical/delimiter assembly parts emitted by mathlayout.
  void mathGlyph(uint32_t key, float penX, float baselineY, float size, Color c);

  // Cull every text glyph already emitted whose center lies inside `rect`, an
  // opaque occluder. All atlas text composites in a single pass *after* all SDF
  // geometry, so draw order alone can't make a later panel hide earlier text:
  // call occlude(panelRect) right before drawing a modal/overlay and the text
  // beneath it can never bleed through. Atlas quads only (not Exact records).
  void occlude(float x, float y, float w, float h);

private:
  explicit TextCanvas(Canvas& c) : c_(c) {}

  Canvas& c_;
  const TextFont* atlas_ = nullptr;            // the atlas font (Sharp)
  const vfe::OutlineCache* exact_ = nullptr;   // Exact path; wins over atlas_
  vfe::FaceId exactFace_ = 0;
  std::vector<float>* quads_ = nullptr;

  // textTransformed(): rotation applied to the glyphs before Canvas::rotate().
  bool  textRotActive_ = false;
  float textCos_ = 1.0f, textSin_ = 0.0f, textPx_ = 0.0f, textPy_ = 0.0f;
  // Rotate (x,y) in place: first the textTransformed() rotation (when inside
  // that call), then the canvas's setRotation() one (when active).
  void xform_(float& x, float& y) const;

  // Internal: emit str at (x, baseline_y)
  void emitText_(std::string_view str, float x, float baselineY, float size, Color c);
  void emitTextAtlas_(std::string_view str, float x, float baselineY, float size, Color c);
  void emitTextExact_(std::string_view str, float x, float baselineY, float size, Color c);

  // Two triangles into quads_, in the text vertex format. THE one place that
  // format is written out.
  void emitTextQuad_(float x0, float y0, float x1, float y1,
                     float u0, float v0, float u1, float v1,
                     float page, Color c);
};

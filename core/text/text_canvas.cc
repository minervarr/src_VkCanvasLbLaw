#include "text_canvas.hh"
#include "record_layout.hh"
#include "outline_cache.hh"
#include "utf8.hh"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>

namespace {
// No-font policy. The hand-drawn stroke glyphs that used to stand in when
// Canvas had no text path were erased (text cut, 2026-12-19): drawing text with
// no font is a caller bug, not a degraded mode.
//   Debug   : log the message every time, then assert.
//   Release : draw nothing, log once.
// `fatal` is false for measuring (textWidth), which only logs once and returns 0.
#define kNoFontMsg "E/TextCanvas: no font set: call TextCanvas::useTextAtlas (Sharp) or TextCanvas::useExactText (offline)"
void noFontFault(bool fatal) {
    static std::atomic<bool> logged{false};
#ifndef NDEBUG
    std::fprintf(stderr, kNoFontMsg "\n");
    if (fatal) assert(!"TextCanvas: text drawn with no font set: call TextCanvas::useTextAtlas (Sharp) or TextCanvas::useExactText (offline)");
#else
    (void)fatal;
    if (!logged.exchange(true)) std::fprintf(stderr, kNoFontMsg "\n");
#endif
    (void)logged;
}

// Layout of a curve record; the constants live in record_layout.hh, which also
// pins them with static_asserts.
constexpr size_t kCurveFloats = vce::rec::kCurveFloats;
constexpr size_t kGroup = vce::rec::kCurveGroup;  // draw-group id, 0 = legacy
constexpr size_t kBBoxMinX = vce::rec::kCurveBBoxMinX, kBBoxMinY = vce::rec::kCurveBBoxMinY,
                 kBBoxMaxX = vce::rec::kCurveBBoxMaxX, kBBoxMaxY = vce::rec::kCurveBBoxMaxY;
}  // namespace

TextCanvas& TextCanvas::of(Canvas& canvas) {
    std::shared_ptr<void>& slot = canvas.attachment();
    if (!slot) slot = std::shared_ptr<TextCanvas>(new TextCanvas(canvas));
    return *static_cast<TextCanvas*>(slot.get());
}

void TextCanvas::xform_(float& x, float& y) const {
    if (textRotActive_) {
        const float dx = x - textPx_, dy = y - textPy_;
        x = textPx_ + dx * textCos_ - dy * textSin_;
        y = textPy_ + dx * textSin_ + dy * textCos_;
    }
    c_.rotate(x, y);
}

float TextCanvas::textWidth(std::string_view str, float size) const {
    if (exact_) {
        // Same sum the atlas fonts do: kern(prev, cp) + advance(cp), em * size.
        float w = 0.0f;
        uint32_t prev = 0;
        for (size_t i = 0; i < str.size(); ) {
            const uint32_t cp = utf8::nextCodepoint(str, i);
            w += (exact_->kernEm(exactFace_, prev, cp) +
                  exact_->advance(exactFace_, exact_->glyphIndex(exactFace_, cp))) * size;
            prev = cp;
        }
        return w;
    }
    if (atlas_) return atlas_->textWidth(str, size);
    noFontFault(false);
    return 0.0f;
}

void TextCanvas::emitTextQuad_(float x0, float y0, float x1, float y1,
                           float u0, float v0, float u1, float v1,
                           float page, Color c) {
    static_assert(TextFont::FLOATS_PER_VERT == 9,
                  "vertex layout changed: update this emitter AND both "
                  "renderers' attribute tables AND text_vert.slang");
    // Six vertices in one growth. This is the per-glyph hot path: the old
    // emitter did 54 push_back calls (six capacity checks per vertex).
    constexpr size_t kFloatsPerVert = TextFont::FLOATS_PER_VERT;
    const size_t at = quads_->size();
    quads_->resize(at + 6 * kFloatsPerVert);
    float* v = quads_->data() + at;
    auto vert = [&](float vx, float vy, float vu, float vv) {
        xform_(vx, vy);
        v[0] = vx;  v[1] = vy;  v[2] = vu; v[3] = vv;
        v[4] = c.r; v[5] = c.g; v[6] = c.b; v[7] = c.a;
        v[8] = page;
        v += kFloatsPerVert;
    };
    vert(x0, y0, u0, v0); vert(x1, y0, u1, v0); vert(x1, y1, u1, v1);
    vert(x0, y0, u0, v0); vert(x1, y1, u1, v1); vert(x0, y1, u0, v1);
}

void TextCanvas::quadAtlasRect(float x, float y, float w, float h, Color c) {
    const Canvas::ClipState clip = c_.saveClip();
    if (!atlas_ || !quads_) { c_.rect(x, y, w, h, c, 0.0f); return; }

    // Fallback solid texel: prefer the font's reserved texel; otherwise use
    // the middle of an actual laid-out 'I'. Lay it out at the requested draw
    // size (a fixed 100 px asks a per-size raster cache for a cell it will
    // never draw) and bail out if the glyph is absent. See
    // docs/decisions/0009-text-fit-and-type-scale.md.
    float uc = 0.0f, vc = 0.0f;
    if (!atlas_->solidTexel(uc, vc)) {
        GlyphQuad q;
        atlas_->layout('I', 0.0f, 0.0f, 100.0f, q);
        if (!q.draw) { c_.rect(x, y, w, h, c, 0.0f); return; }
        uc = (q.u0 + q.u1) * 0.5f;
        vc = (q.v0 + q.v1) * 0.5f;
    }

    float x0 = x, y0 = y, x1 = x + w, y1 = y + h;
    if (clip.active) {
        if (x1 <= clip.x0 || x0 >= clip.x1 || y1 <= clip.y0 || y0 >= clip.y1) return;
        x0 = std::max(x0, clip.x0); x1 = std::min(x1, clip.x1);
        y0 = std::max(y0, clip.y0); y1 = std::min(y1, clip.y1);
    }
    // A solid rect: one texel for all four corners, and page 0 — the solid
    // texel is reserved before any glyph, so it is always on the first page.
    emitTextQuad_(x0, y0, x1, y1, uc, vc, uc, vc, 0.0f, c);
}

void TextCanvas::occlude(float x, float y, float w, float h) {
    if (!quads_ || quads_->empty()) return;
    const float x0 = x, y0 = y, x1 = x + w, y1 = y + h;
    std::vector<float>& q = *quads_;
    // Derived from the emitter's own layout constant, not restated: this read
    // 48 (6 verts × 8 floats) after the vertex grew a page index to 9, so it
    // walked the buffer at the wrong stride — dropping and re-packing glyphs
    // at arbitrary offsets, which shreds the text rather than occluding it.
    constexpr int kVerts = 6;
    constexpr int kStride = TextFont::FLOATS_PER_VERT;
    constexpr int kFloatsPerGlyph = kVerts * kStride;
    size_t write = 0;
    for (size_t g = 0; g + kFloatsPerGlyph <= q.size(); g += kFloatsPerGlyph) {
        float cx = 0.0f, cy = 0.0f;       // glyph centre = mean of its 6 verts
        for (int v = 0; v < kVerts; v++) {
            cx += q[g + (size_t)v * kStride];
            cy += q[g + (size_t)v * kStride + 1];
        }
        cx /= 6.0f; cy /= 6.0f;
        if (cx >= x0 && cx < x1 && cy >= y0 && cy < y1) continue;  // occluded → drop
        if (write != g)
            std::memmove(q.data() + write, q.data() + g,
                         kFloatsPerGlyph * sizeof(float));
        write += kFloatsPerGlyph;
    }
    q.resize(write);
}

void TextCanvas::emitText_(std::string_view str, float x, float baselineY, float size, Color c) {
    if (exact_) { emitTextExact_(str, x, baselineY, size, c); return; }
    if (atlas_ && quads_) { emitTextAtlas_(str, x, baselineY, size, c); return; }
    noFontFault(true);
}

// Exact text: every glyph's cached outline, transformed on the CPU into screen
// space and emitted as winding-fill records (cubic 4, quadratic 5, line 6) --
// what fillPolygons does with flattened rings, minus the flattening. All records
// of one call share one non-zero group id, so overlapping translucent glyphs and
// self-overlapping contours composite once, exactly like a single fill.
//
// The outline is unrotated here (textMatrix(size, 0)); the textTransformed()
// and setRotation() rotations are applied point by point through xform_, the
// same function the atlas quads use, so all paths turn text identically.
void TextCanvas::emitTextExact_(std::string_view str, float x, float baselineY, float size, Color c) {
    const Canvas::ClipState clip = c_.saveClip();
    const float group = static_cast<float>(c_.curves().size() / kCurveFloats + 1);
    const vfe::Affine2 m = vfe::Affine2::textMatrix(size, 0.0f);
    const float screenH = static_cast<float>(c_.screenHeight());
    std::vector<vfe::CurveSeg> segs;     // per glyph; capacity reused
    float pen = x;
    uint32_t prev = 0;
    for (size_t i = 0; i < str.size(); ) {
        const uint32_t cp = utf8::nextCodepoint(str, i);
        pen += exact_->kernEm(exactFace_, prev, cp) * size;
        prev = cp;
        const uint32_t gid = exact_->glyphIndex(exactFace_, cp);
        segs.clear();
        if (!exact_->transform(exactFace_, gid, m, pen, baselineY, segs)) continue;
        pen += exact_->advance(exactFace_, gid) * size;
        if (segs.empty()) continue;                     // a space: advance only

        // Screen-space points of this glyph, then a glyph-level clip test.
        struct P { float x, y; };
        auto toScreen = [&](const vfe::OutlinePoint& p) {
            P q{p.x, p.y};
            xform_(q.x, q.y);
            return q;
        };
        float gx0 = 1e30f, gy0 = 1e30f, gx1 = -1e30f, gy1 = -1e30f;
        bool finite = true;
        for (const auto& s : segs) {
            const int n = s.kind == vfe::OutlineSegKind::Line ? 1
                        : s.kind == vfe::OutlineSegKind::Quad ? 2 : 3;
            const P a = toScreen(s.p0);
            gx0 = std::min(gx0, a.x); gx1 = std::max(gx1, a.x);
            gy0 = std::min(gy0, a.y); gy1 = std::max(gy1, a.y);
            for (int k = 0; k < n; ++k) {
                const P b = toScreen(s.p[k]);
                gx0 = std::min(gx0, b.x); gx1 = std::max(gx1, b.x);
                gy0 = std::min(gy0, b.y); gy1 = std::max(gy1, b.y);
            }
        }
        finite = std::isfinite(gx0) && std::isfinite(gx1) && std::isfinite(gy0) && std::isfinite(gy1);
        if (!finite) continue;
        if (clip.active && (gx1 <= clip.x0 || gx0 >= clip.x1 || gy1 <= clip.y0 || gy0 >= clip.y1))
            continue;                                   // wholly outside the clip
        if (gy1 < 0.0f || gy0 > screenH || gx1 <= 0.0f) continue;   // see fillPolygons

        for (const auto& s : segs) {
            const int n = s.kind == vfe::OutlineSegKind::Line ? 1
                        : s.kind == vfe::OutlineSegKind::Quad ? 2 : 3;
            P pts[4];
            pts[0] = toScreen(s.p0);
            for (int k = 0; k < n; ++k) pts[k + 1] = toScreen(s.p[k]);
            // A zero-length line record divides by zero in the coverage shader.
            if (n == 1 && pts[0].x == pts[1].x && pts[0].y == pts[1].y) continue;
            float* rec = c_.appendCurve();
            rec[0] = n == 1 ? 6.0f : n == 2 ? 5.0f : 4.0f;
            float bx0 = pts[0].x, by0 = pts[0].y, bx1 = pts[0].x, by1 = pts[0].y;
            for (int k = 0; k <= n; ++k) {
                rec[1 + 2 * k] = pts[k].x; rec[2 + 2 * k] = pts[k].y;
                bx0 = std::min(bx0, pts[k].x); bx1 = std::max(bx1, pts[k].x);
                by0 = std::min(by0, pts[k].y); by1 = std::max(by1, pts[k].y);
            }
            rec[9] = c.r; rec[10] = c.g; rec[11] = c.b; rec[12] = c.a;
            rec[kGroup] = group;
            // Control-point hull: conservative for curves, exact for lines.
            rec[kBBoxMinX] = bx0; rec[kBBoxMinY] = by0;
            rec[kBBoxMaxX] = bx1; rec[kBBoxMaxY] = by1;
        }
    }
}

void TextCanvas::textTransformed(std::string_view str, float x, float y, float size,
                             float radians, Color c) {
    if (radians == 0.0f) { text(str, x, y, size, c); return; }
    const bool  wasActive = textRotActive_;
    const float oc = textCos_, os = textSin_, opx = textPx_, opy = textPy_;
    textRotActive_ = true;
    textCos_ = std::cos(radians); textSin_ = std::sin(radians);
    textPx_ = x; textPy_ = y;
    emitText_(str, x, y + size, size, c);
    textRotActive_ = wasActive;
    textCos_ = oc; textSin_ = os; textPx_ = opx; textPy_ = opy;
}

// Atlas text (Sharp): lay out each glyph, clip its quad to the active clip rect (adjusting
// UVs proportionally so partly-visible glyphs at a scroll boundary don't bleed),
// and append two triangles to the quad buffer.
void TextCanvas::emitTextAtlas_(std::string_view str, float x, float baselineY, float size, Color c) {
    const Canvas::ClipState clip = c_.saveClip();
    float pen = x;
    uint32_t prevCp = 0;   // kern partner; must advance even for undrawn glyphs
    for (size_t i = 0; i < str.size(); ) {
        uint32_t cp = utf8::nextCodepoint(str, i);
        GlyphQuad q;
        pen = atlas_->layout(cp, pen, baselineY, size, q, prevCp);
        prevCp = cp;
        if (!q.draw) continue;

        float x0 = q.x0, y0 = q.y0, x1 = q.x1, y1 = q.y1;
        float u0 = q.u0, v0 = q.v0, u1 = q.u1, v1 = q.v1;
        if (clip.active) {
            if (x1 <= clip.x0 || x0 >= clip.x1 || y1 <= clip.y0 || y0 >= clip.y1)
                continue;  // fully outside
            float nx0 = std::max(x0, clip.x0), nx1 = std::min(x1, clip.x1);
            float ny0 = std::max(y0, clip.y0), ny1 = std::min(y1, clip.y1);
            // Re-map UVs to the clipped rectangle (linear across the quad).
            float fu0 = (nx0 - x0) / (x1 - x0), fu1 = (nx1 - x0) / (x1 - x0);
            float fv0 = (ny0 - y0) / (y1 - y0), fv1 = (ny1 - y0) / (y1 - y0);
            float ru0 = u0 + fu0 * (u1 - u0), ru1 = u0 + fu1 * (u1 - u0);
            float rv0 = v0 + fv0 * (v1 - v0), rv1 = v0 + fv1 * (v1 - v0);
            x0 = nx0; x1 = nx1; y0 = ny0; y1 = ny1;
            u0 = ru0; u1 = ru1; v0 = rv0; v1 = rv1;
        }
        emitTextQuad_(x0, y0, x1, y1, u0, v0, u1, v1, (float)q.page, c);
    }
}

void TextCanvas::mathGlyph(uint32_t key, float penX, float baselineY, float size, Color c) {
    const Canvas::ClipState clip = c_.saveClip();
    if (!atlas_ || !quads_) return;
    GlyphQuad q;
    atlas_->layoutByKey(key, penX, baselineY, size, q);
    if (!q.draw) return;

    float x0 = q.x0, y0 = q.y0, x1 = q.x1, y1 = q.y1;
    float u0 = q.u0, v0 = q.v0, u1 = q.u1, v1 = q.v1;
    if (clip.active) {
        if (x1 <= clip.x0 || x0 >= clip.x1 || y1 <= clip.y0 || y0 >= clip.y1) return;
        float nx0 = std::max(x0, clip.x0), nx1 = std::min(x1, clip.x1);
        float ny0 = std::max(y0, clip.y0), ny1 = std::min(y1, clip.y1);
        float fu0 = (nx0 - x0) / (x1 - x0), fu1 = (nx1 - x0) / (x1 - x0);
        float fv0 = (ny0 - y0) / (y1 - y0), fv1 = (ny1 - y0) / (y1 - y0);
        float ru0 = u0 + fu0 * (u1 - u0), ru1 = u0 + fu1 * (u1 - u0);
        float rv0 = v0 + fv0 * (v1 - v0), rv1 = v0 + fv1 * (v1 - v0);
        x0 = nx0; x1 = nx1; y0 = ny0; y1 = ny1;
        u0 = ru0; u1 = ru1; v0 = rv0; v1 = rv1;
    }
    emitTextQuad_(x0, y0, x1, y1, u0, v0, u1, v1, (float)q.page, c);
}

float TextCanvas::textWidthStyled(std::string_view str, float size, FontStyle style) const {
    if (style == FontStyle::Roman || !atlas_ || exact_) return textWidth(str, size);
    float w = 0.0f;
    uint32_t prevCp = 0;
    for (size_t i = 0; i < str.size(); ) {
        uint32_t cp = utf8::nextCodepoint(str, i);
        uint32_t key = atlas_->keyForStyle(style, cp);
        // Mirrors textStyled()'s "kern first, then advance" exactly.
        w += atlas_->kernEmStyled(style, prevCp, cp) * size;
        w += key ? atlas_->advanceKey(key, size) : atlas_->advance(cp, size);
        prevCp = cp;
    }
    return w;
}

size_t TextCanvas::prefixFitStyled(std::string_view str, float maxW, float size, FontStyle style,
                               float* outWidth, size_t* outLastSpace) const {
    // Deliberately mirrors textWidthStyled()'s loop rather than calling it:
    // the running total after k codepoints is exactly what that function
    // returns for the first k codepoints, which is the whole guarantee this
    // offers. If that accumulation ever changes, both must change together.
    float w = 0.0f, fitW = 0.0f;
    size_t fit = 0, lastSpace = std::string_view::npos;
    uint32_t prevCp = 0;
    for (size_t i = 0; i < str.size(); ) {
        const size_t start = i;
        uint32_t cp = utf8::nextCodepoint(str, i);
        if (!atlas_ || exact_) {
            // Exact (or no font): textWidth() is not the per-codepoint atlas
            // accumulation this can mirror. Measure the prefix outright rather
            // than guess — correctness first, and this is not the hot path.
            w = textWidth(str.substr(0, i), size);
        } else if (style == FontStyle::Roman) {
            // Mirrors RasterFont::textWidth() exactly, which is where
            // textWidthStyled() sends Roman via textWidth().
            w += atlas_->kernEmStyled(FontStyle::Roman, prevCp, cp) * size;
            w += atlas_->advance(cp, size);
        } else {
            uint32_t key = atlas_->keyForStyle(style, cp);
            w += atlas_->kernEmStyled(style, prevCp, cp) * size;
            w += key ? atlas_->advanceKey(key, size) : atlas_->advance(cp, size);
        }
        if (w > maxW) break;
        fit = i; fitW = w;
        if (cp == ' ') lastSpace = start;
        prevCp = cp;
    }
    if (outWidth)     *outWidth = fitW;
    if (outLastSpace) *outLastSpace = lastSpace;
    return fit;
}

void TextCanvas::textStyled(std::string_view str, float x, float y, float size, Color c, FontStyle style) {
    const Canvas::ClipState clip = c_.saveClip();
    if (style == FontStyle::Roman || !atlas_ || !quads_ || exact_) { text(str, x, y, size, c); return; }
    float baselineY = y + size, pen = x;
    uint32_t prevCp = 0;
    for (size_t i = 0; i < str.size(); ) {
        uint32_t cp = utf8::nextCodepoint(str, i);
        uint32_t key = atlas_->keyForStyle(style, cp);
        GlyphQuad q;
        // Kerning is applied HERE for both branches, using this style's own
        // table — layoutByKey() is key-addressed and has no codepoint to pair
        // on, so layout() is passed prevCp=0 to keep it from applying the
        // Roman table on top. textWidthStyled() sums the same kernEmStyled().
        pen += atlas_->kernEmStyled(style, prevCp, cp) * size;
        pen = key ? atlas_->layoutByKey(key, pen, baselineY, size, q)
                  : atlas_->layout(cp, pen, baselineY, size, q, 0);  // fall back to default face
        prevCp = cp;
        if (!q.draw) continue;
        float x0 = q.x0, y0 = q.y0, x1 = q.x1, y1 = q.y1;
        float u0 = q.u0, v0 = q.v0, u1 = q.u1, v1 = q.v1;
        if (clip.active) {
            if (x1 <= clip.x0 || x0 >= clip.x1 || y1 <= clip.y0 || y0 >= clip.y1) continue;
            float nx0 = std::max(x0, clip.x0), nx1 = std::min(x1, clip.x1);
            float ny0 = std::max(y0, clip.y0), ny1 = std::min(y1, clip.y1);
            float fu0 = (nx0 - x0) / (x1 - x0), fu1 = (nx1 - x0) / (x1 - x0);
            float fv0 = (ny0 - y0) / (y1 - y0), fv1 = (ny1 - y0) / (y1 - y0);
            float ru0 = u0 + fu0 * (u1 - u0), ru1 = u0 + fu1 * (u1 - u0);
            float rv0 = v0 + fv0 * (v1 - v0), rv1 = v0 + fv1 * (v1 - v0);
            x0 = nx0; x1 = nx1; y0 = ny0; y1 = ny1; u0 = ru0; u1 = ru1; v0 = rv0; v1 = rv1;
        }
        emitTextQuad_(x0, y0, x1, y1, u0, v0, u1, v1, (float)q.page, c);
    }
}

void TextCanvas::text(std::string_view str, float x, float y, float size, Color c) {
    // y is top of text; baseline ≈ top + cap-height
    emitText_(str, x, y + size, size, c);
}

void TextCanvas::textRight(std::string_view str, float rightX, float y, float size, Color c) {
    float w = textWidth(str, size);
    emitText_(str, rightX - w, y + size, size, c);
}

void TextCanvas::textCentered(std::string_view str, float cx, float y, float size, Color c) {
    float w = textWidth(str, size);
    emitText_(str, cx - w * 0.5f, y + size, size, c);
}

void TextCanvas::button(float x, float y, float w, float h,
                    std::string_view label, Color bg, Color fg, float radius) {
    c_.rect(x, y, w, h, bg, radius);
    float size = h * 0.32f;
    float tw   = textWidth(label, size);
    // Center label: horizontal center + vertical center (baseline offset = size)
    emitText_(label,
              x + (w - tw) * 0.5f,
              y + (h - size) * 0.5f + size,
              size, fg);
}


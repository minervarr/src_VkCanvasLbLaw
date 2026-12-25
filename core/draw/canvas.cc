#include "canvas.hh"
#include "record_layout.hh"

#include <algorithm>
#include <cassert>
#include <vector>
#include <cmath>
#include <cstring>

namespace {
// Layout of a curve record; the constants live in record_layout.hh, which also
// pins them with static_asserts.
constexpr size_t kCurveFloats = vce::rec::kCurveFloats;
constexpr size_t kGroup = vce::rec::kCurveGroup;  // draw-group id, 0 = legacy (see canvas.hh)
constexpr size_t kBBoxMinX = vce::rec::kCurveBBoxMinX, kBBoxMinY = vce::rec::kCurveBBoxMinY,
                 kBBoxMaxX = vce::rec::kCurveBBoxMaxX, kBBoxMaxY = vce::rec::kCurveBBoxMaxY;

// Type-2 rounded-box SDF record (a filled, optionally rounded rectangle).
// Draw owns it: this used to be borrowed from the font engine's curve_prims.hh,
// which made the shape layer include a font header. The float values written
// are exactly what that function wrote.
void emitFilledRect(std::vector<float>& out,
                    float cx, float cy, float halfW, float halfH,
                    float r, float g, float b, float a, float radius = 0.0f) {
    const size_t n = out.size();
    out.resize(n + kCurveFloats, 0.0f);
    out[n + 0] = 2.0f; out[n + 1] = cx; out[n + 2] = cy;
    out[n + 3] = halfW; out[n + 4] = halfH; out[n + 5] = radius;
    out[n + 9] = r; out[n + 10] = g; out[n + 11] = b; out[n + 12] = a;
    out[n + 13] = 0.0f;
    out[n + kBBoxMinX] = cx - halfW - 1.0f; out[n + kBBoxMinY] = cy - halfH - 1.0f;
    out[n + kBBoxMaxX] = cx + halfW + 1.0f; out[n + kBBoxMaxY] = cy + halfH + 1.0f;
}
}  // namespace

Canvas::Canvas(std::vector<float>& out, uint32_t screenW, uint32_t screenH,
               const Font* font,
               float insetTop, float insetBottom, float insetLeft, float insetRight)
    : Canvas(out, screenW, screenH, insetTop, insetBottom, insetLeft, insetRight) {
    // The curve text path this pointer used to drive is erased; a non-null Font
    // would be silently ignored, which is worse than failing loudly in Debug.
    assert(!font && "Canvas: the Font* argument is gone; text lives in vk_canvas_text now");
    (void)font;
}

Canvas::Canvas(std::vector<float>& out, uint32_t screenW, uint32_t screenH,
               float insetTop, float insetBottom, float insetLeft, float insetRight)
    : out_(out), screenW_(screenW), screenH_(screenH),
      insetTop_(insetTop), insetBottom_(insetBottom),
      insetLeft_(insetLeft), insetRight_(insetRight),
      contentW_(float(screenW) - insetLeft - insetRight),
      contentH_(float(screenH) - insetTop - insetBottom) {}

void Canvas::clear(Color c) {
    // frontShapes_ sits above the winding pass, so a background must never be
    // routed there; it belongs in out_ behind the fills.
    if (shapes_ && !frontShapes_) { rect(0.0f, 0.0f, float(screenW_), float(screenH_), c, 0.0f); return; }
    float hw = float(screenW_) * 0.5f;
    float hh = float(screenH_) * 0.5f;
    emitFilledRect(out_, hw, hh, hw, hh, c.r, c.g, c.b, c.a);
}

float* Canvas::appendCurve() {
    const size_t at = out_.size();
    out_.resize(at + kCurveFloats);   // value-initialises the new floats to 0
    return out_.data() + at;
}

void Canvas::emitShapeQuad_(float x0, float y0, float x1, float y1,
                            float kind, const float d[6], Color c) {
    // 1px AA margin so the smoothed edge is never cut by the quad itself.
    x0 -= 1.0f; y0 -= 1.0f; x1 += 1.0f; y1 += 1.0f;
    if (clipActive_) {
        // Clamp the quad; the SDF is evaluated in absolute pixel coords, so
        // this clips the shape pixel-exactly (better than the curve path's
        // tile-granular clip).
        x0 = std::max(x0, clipX0_); x1 = std::min(x1, clipX1_);
        y0 = std::max(y0, clipY0_); y1 = std::min(y1, clipY1_);
        if (x0 >= x1 || y0 >= y1) return;
    }
    // One growth for all six vertices. The previous loop inserted 14 floats
    // per vertex (six capacity checks) from a stack record.
    const size_t at = shapeTarget_()->size();
    shapeTarget_()->resize(at + vce::rec::kShapeVertsPerQuad * vce::rec::kShapeFloatsPerVert);
    float* v = shapeTarget_()->data() + at;
    auto vert = [&](float vx, float vy) {
        v[0] = vx;   v[1] = vy;   v[2] = c.r; v[3] = c.g;
        v[4] = c.b;  v[5] = c.a;  v[6] = kind;
        v[7] = d[0]; v[8] = d[1]; v[9] = d[2];
        v[10] = d[3]; v[11] = d[4]; v[12] = d[5]; v[13] = 0.0f;
        v += vce::rec::kShapeFloatsPerVert;
    };
    vert(x0, y0); vert(x1, y0); vert(x1, y1);
    vert(x0, y0); vert(x1, y1); vert(x0, y1);
}

void Canvas::emitShapeQuadGrad_(float x0, float y0, float x1, float y1,
                                float kind, const float d[6],
                                Color topLeft, Color topRight,
                                Color bottomLeft, Color bottomRight) {
    x0 -= 1.0f; y0 -= 1.0f; x1 += 1.0f; y1 += 1.0f;
    if (clipActive_) {
        x0 = std::max(x0, clipX0_); x1 = std::min(x1, clipX1_);
        y0 = std::max(y0, clipY0_); y1 = std::min(y1, clipY1_);
        if (x0 >= x1 || y0 >= y1) return;
    }
    const size_t at = shapeTarget_()->size();
    shapeTarget_()->resize(at + vce::rec::kShapeVertsPerQuad * vce::rec::kShapeFloatsPerVert);
    float* v = shapeTarget_()->data() + at;
    auto vert = [&](float vx, float vy, Color vc) {
        v[0] = vx;   v[1] = vy;   v[2] = vc.r; v[3] = vc.g;
        v[4] = vc.b; v[5] = vc.a; v[6] = kind;
        v[7] = d[0]; v[8] = d[1]; v[9] = d[2];
        v[10] = d[3]; v[11] = d[4]; v[12] = d[5]; v[13] = 0.0f;
        v += vce::rec::kShapeFloatsPerVert;
    };
    vert(x0, y0, topLeft);    vert(x1, y0, topRight);    vert(x1, y1, bottomRight);
    vert(x0, y0, topLeft);    vert(x1, y1, bottomRight); vert(x0, y1, bottomLeft);
}

void Canvas::rectGradient(float x, float y, float w, float h,
                          Color topLeft, Color topRight,
                          Color bottomLeft, Color bottomRight, float radius) {
    if (shapeTarget_() && !rotActive_) {
        float d[6] = { x + w * 0.5f, y + h * 0.5f, w * 0.5f, h * 0.5f, radius, 0.0f };
        emitShapeQuadGrad_(x, y, x + w, y + h, 0.0f, d,
                           topLeft, topRight, bottomLeft, bottomRight);
        return;
    }
    // No per-vertex color on the curve/winding path — fall back to flat.
    rect(x, y, w, h, topLeft, radius);
}

void Canvas::rectGradient(float x, float y, float w, float h,
                          Color from, Color to, GradientDir dir, float radius) {
    if (dir == GradientDir::Horizontal)
        rectGradient(x, y, w, h, from, to, from, to, radius);
    else
        rectGradient(x, y, w, h, from, from, to, to, radius);
}

void Canvas::rect(float x, float y, float w, float h, Color c, float radius) {
    if (shapeTarget_() && !rotActive_) {
        float d[6] = { x + w * 0.5f, y + h * 0.5f, w * 0.5f, h * 0.5f, radius, 0.0f };
        emitShapeQuad_(x, y, x + w, y + h, 0.0f, d, c);
        return;
    }
    size_t start = out_.size();
    if (rotActive_) {
        // Rounded-box SDF can't be rotated; emit a rotatable capsule instead.
        emitRotatableRect_(x, y, w, h, c);
    } else {
        emitFilledRect(out_,
                       x + w * 0.5f, y + h * 0.5f,
                       w * 0.5f,     h * 0.5f,
                       c.r, c.g, c.b, c.a, radius);
    }
    clipCurvesFrom(start);
}

void Canvas::rectOutline(float x, float y, float w, float h, Color c,
                         float radius, float thickness) {
    if (w <= 0.0f || h <= 0.0f || thickness <= 0.0f) return;

    // An inner stroke of `thickness`, so the outer edge stays on the caller's
    // bounds and a fill drawn with the same radius remains exactly covered.
    const float t = std::min(thickness, std::min(w, h));
    const float half = t * 0.5f;
    const float outer_radius =
        std::max(0.0f, std::min(radius, std::min(w, h) * 0.5f));
    const float path_radius = std::max(0.0f, outer_radius - half);

    if (rotActive_) {
        // A rounded-box SDF is screen-axis-aligned. Keep the border visible
        // and rotatable by drawing the four edge strips; the corner arcs are
        // lost, matching the engine's existing rotated-box limitation.
        rect(x, y, w, t, c);
        rect(x, y + h - t, w, t, c);
        rect(x, y, t, h, c);
        rect(x + w - t, y, t, h, c);
        return;
    }

    const float cx = x + w * 0.5f;
    const float cy = y + h * 0.5f;
    const float hw = std::max(0.0f, w * 0.5f - half);
    const float hh = std::max(0.0f, h * 0.5f - half);

    if (shapeTarget_()) {
        // kind 3 = rounded-box outline; d1.z carries the half thickness.
        float d[6] = { cx, cy, hw, hh, path_radius, half };
        emitShapeQuad_(x, y, x + w, y + h, 3.0f, d, c);
        return;
    }

    // Curve fallback: the existing type-2 rounded-box SDF already draws a
    // stroke when its lineWidth slot is non-zero. The path is inset by half
    // the stroke width, so the visible band remains inside the caller's rect.
    size_t start = out_.size();
    float* rec = appendCurve();
    rec[0] = 2.0f;
    rec[1] = cx;
    rec[2] = cy;
    rec[3] = hw;
    rec[4] = hh;
    rec[5] = path_radius;
    rec[9] = c.r;
    rec[10] = c.g;
    rec[11] = c.b;
    rec[12] = c.a;
    rec[13] = half;
    rec[kBBoxMinX] = x - 1.0f;
    rec[kBBoxMinY] = y - 1.0f;
    rec[kBBoxMaxX] = x + w + 1.0f;
    rec[kBBoxMaxY] = y + h + 1.0f;
    clipCurvesFrom(start);
}

void Canvas::image(TextureHandle tex, float x, float y, float w, float h,
                    float u0, float v0, float u1, float v1) {
  if (!images_ || tex == kInvalidTexture) return;
  ImageDraw d;
  d.tex = tex;
  d.x = x; d.y = y; d.w = w; d.h = h;
  d.u0 = u0; d.v0 = v0; d.u1 = u1; d.v1 = v1;
  d.exposure = tone_.exposure; d.toneMode = tone_.mode;
  d.white    = tone_.white;    d.clipWarn = tone_.clipWarn;
  d.whiteNits = tone_.whiteNits; d.headroom = tone_.headroom;
  if (clipActive_) {
    d.hasClip = true;
    d.clipX = clipX0_; d.clipY = clipY0_;
    d.clipW = clipX1_ - clipX0_; d.clipH = clipY1_ - clipY0_;
  }
  images_->push_back(d);
}

void Canvas::imageFg(TextureHandle tex, float x, float y, float w, float h,
                      float u0, float v0, float u1, float v1) {
  if (!imagesFg_ || tex == kInvalidTexture) return;
  ImageDraw d;
  d.tex = tex;
  d.x = x; d.y = y; d.w = w; d.h = h;
  d.u0 = u0; d.v0 = v0; d.u1 = u1; d.v1 = v1;
  d.exposure = tone_.exposure; d.toneMode = tone_.mode;
  d.white    = tone_.white;    d.clipWarn = tone_.clipWarn;
  d.whiteNits = tone_.whiteNits; d.headroom = tone_.headroom;
  if (clipActive_) {
    d.hasClip = true;
    d.clipX = clipX0_; d.clipY = clipY0_;
    d.clipW = clipX1_ - clipX0_; d.clipH = clipY1_ - clipY0_;
  }
  imagesFg_->push_back(d);
}

void Canvas::triangle(float x0, float y0, float x1, float y1,
                      float x2, float y2, Color c) {
    if (shapeTarget_() && !rotActive_) {
        float d[6] = { x0, y0, x1, y1, x2, y2 };
        emitShapeQuad_(std::min({x0, x1, x2}), std::min({y0, y1, y2}),
                       std::max({x0, x1, x2}), std::max({y0, y1, y2}),
                       2.0f, d, c);
        return;
    }
    size_t start = out_.size();
    auto edge = [&](float ax, float ay, float bx, float by) {
        rotate(ax, ay);
        rotate(bx, by);
        float* rec = appendCurve();
        rec[0] = 6.0f;  // line segment, winding-fill pass (same as glyph edges)
        rec[1] = ax; rec[2] = ay;
        rec[3] = bx; rec[4] = by;
        rec[9] = c.r; rec[10] = c.g; rec[11] = c.b; rec[12] = c.a;
        rec[kBBoxMinX] = std::min(ax, bx); rec[kBBoxMinY] = std::min(ay, by);
        rec[kBBoxMaxX] = std::max(ax, bx); rec[kBBoxMaxY] = std::max(ay, by);
    };
    edge(x0, y0, x1, y1);
    edge(x1, y1, x2, y2);
    edge(x2, y2, x0, y0);
    clipCurvesFrom(start);
}

namespace {
// Clips one closed contour to the half-plane `keep(p) >= 0` (Sutherland-Hodgman).
// Used per clip edge by fillPolygons(); clipping every contour on its own keeps
// the winding number of each point inside the rectangle, because the only edges
// it adds lie on the rectangle's border.
struct Pt { float x, y; };
template <class F>
void clipHalfPlane(std::vector<Pt>& poly, F keep) {
    std::vector<Pt> out;
    const size_t n = poly.size();
    for (size_t i = 0; i < n; ++i) {
        const Pt a = poly[i], b = poly[(i + 1) % n];
        const float da = keep(a), db = keep(b);
        if (da >= 0.0f) out.push_back(a);
        if ((da >= 0.0f) != (db >= 0.0f)) {
            const float t = da / (da - db);
            out.push_back({a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t});
        }
    }
    poly.swap(out);
}
}  // namespace

void Canvas::fillPolygons(const float* xy, const int* contourLens,
                          int contourCount, Color c) {
    if (!xy || !contourLens || contourCount <= 0) return;
    // A single non-finite point poisons the whole call: skipping only its
    // contour could fill in a hole or leave a hole's edges to invert a fill.
    {
        size_t total = 0;
        for (int k = 0; k < contourCount; ++k) total += static_cast<size_t>(contourLens[k] > 0 ? contourLens[k] : 0);
        for (size_t i = 0; i < 2 * total; ++i) if (!std::isfinite(xy[i])) return;
    }
    const float group = static_cast<float>(out_.size() / kCurveFloats + 1);
    const float screenH = static_cast<float>(screenH_);
    size_t base = 0;
    std::vector<Pt> poly;
    for (int k = 0; k < contourCount; ++k) {
        const int n = contourLens[k];
        const size_t first = base;
        base += static_cast<size_t>(n > 0 ? n : 0);
        if (n < 3) continue;
        poly.clear();
        for (int i = 0; i < n; ++i) {
            float x = xy[2 * (first + i)], y = xy[2 * (first + i) + 1];
            rotate(x, y);
            poly.push_back({x, y});
        }
        if (clipActive_) {
            // Culling edge records would drop edges to the right of the clip that
            // the winding ray still needs, so clip the geometry instead.
            clipHalfPlane(poly, [&](Pt p) { return p.x - clipX0_; });
            clipHalfPlane(poly, [&](Pt p) { return clipX1_ - p.x; });
            clipHalfPlane(poly, [&](Pt p) { return p.y - clipY0_; });
            clipHalfPlane(poly, [&](Pt p) { return clipY1_ - p.y; });
            if (poly.size() < 3) continue;
        }
        const size_t m = poly.size();
        for (size_t i = 0; i < m; ++i) {
            const Pt a = poly[i], b = poly[(i + 1) % m];
            // A zero-length line record divides by zero in the coverage shader.
            if (a.x == b.x && a.y == b.y) continue;
            const float minY = std::min(a.y, b.y), maxY = std::max(a.y, b.y);
            // A rightward ray only meets edges on its own row and to its right,
            // so edges wholly above, below or left of the screen can never
            // matter; emitting them would only fill winding cells (256 each).
            if (maxY < 0.0f || minY > screenH || std::max(a.x, b.x) <= 0.0f) continue;
            float* rec = appendCurve();
            rec[0] = 6.0f;  // line segment, winding-fill pass
            rec[1] = a.x; rec[2] = a.y;
            rec[3] = b.x; rec[4] = b.y;
            rec[9] = c.r; rec[10] = c.g; rec[11] = c.b; rec[12] = c.a;
            rec[kGroup] = group;
            rec[kBBoxMinX] = std::min(a.x, b.x); rec[kBBoxMinY] = minY;
            rec[kBBoxMaxX] = std::max(a.x, b.x); rec[kBBoxMaxY] = maxY;
        }
    }
}

void Canvas::emitCapsule_(float ax, float ay, float bx, float by, float r, Color c, float group) {
    rotate(ax, ay);
    rotate(bx, by);
    float minX = std::min(ax, bx) - r, maxX = std::max(ax, bx) + r;
    float minY = std::min(ay, by) - r, maxY = std::max(ay, by) + r;

    float* rec = appendCurve();
    rec[0] = 3.0f;                       // SDF segment
    rec[1] = ax; rec[2] = ay;
    rec[3] = bx; rec[4] = by;
    rec[9] = c.r; rec[10] = c.g; rec[11] = c.b; rec[12] = c.a;
    rec[13] = r;                         // capsule radius (half thickness)
    rec[kGroup] = group;
    rec[kBBoxMinX] = minX; rec[kBBoxMinY] = minY;
    rec[kBBoxMaxX] = maxX; rec[kBBoxMaxY] = maxY;
}

void Canvas::segment(float x0, float y0, float x1, float y1, float thickness, Color c) {
    if (shapeTarget_() && !rotActive_) {
        float r = thickness * 0.5f;
        float d[6] = { x0, y0, x1, y1, r, 0.0f };
        emitShapeQuad_(std::min(x0, x1) - r, std::min(y0, y1) - r,
                       std::max(x0, x1) + r, std::max(y0, y1) + r,
                       1.0f, d, c);
        return;
    }
    size_t start = out_.size();
    emitCapsule_(x0, y0, x1, y1, thickness * 0.5f, c);
    clipCurvesFrom(start);
}

void Canvas::polyline(const float* xy, int count, float thickness, Color c) {
    if (count < 2) return;
    size_t start = out_.size();
    const float group = static_cast<float>(start / kCurveFloats + 1);
    float r = thickness * 0.5f;
    for (int i = 1; i < count; ++i) {
        float ax = xy[2 * (i - 1)], ay = xy[2 * (i - 1) + 1];
        float bx = xy[2 * i],       by = xy[2 * i + 1];
        // Skip degenerate/non-finite segments: a zero-length capsule divides by
        // zero in the coverage shader's SDF, and NaN sneaks past the equality
        // check (NaN == NaN is false) then corrupts tile bboxes.
        if (ax == bx && ay == by) continue;
        if (!std::isfinite(ax) || !std::isfinite(ay) ||
            !std::isfinite(bx) || !std::isfinite(by)) continue;
        if (shapeTarget_() && !rotActive_) {
            float d[6] = { ax, ay, bx, by, r, 0.0f };
            emitShapeQuad_(std::min(ax, bx) - r, std::min(ay, by) - r,
                           std::max(ax, bx) + r, std::max(ay, by) + r,
                           1.0f, d, c);
            continue;
        }
        emitCapsule_(ax, ay, bx, by, r, c, group);
    }
    clipCurvesFrom(start);
}

void Canvas::setRotation(float radians, float pivotX, float pivotY) {
    rotActive_ = true;
    rotCos_ = std::cos(radians);
    rotSin_ = std::sin(radians);
    rotPx_  = pivotX;
    rotPy_  = pivotY;
}

void Canvas::clearRotation() { rotActive_ = false; }

void Canvas::rotate(float& x, float& y) const {
    if (!rotActive_) return;
    float dx = x - rotPx_, dy = y - rotPy_;
    x = rotPx_ + dx * rotCos_ - dy * rotSin_;
    y = rotPy_ + dx * rotSin_ + dy * rotCos_;
}

void Canvas::emitRotatableRect_(float x, float y, float w, float h, Color c) {
    // A horizontal capsule of half-thickness h/2 spanning [x, x+w] at mid-height:
    // segment endpoints inset by the radius so the rounded ends land at x and x+w.
    float hh = h * 0.5f;
    float ax = x + hh, ay = y + hh;
    float bx = x + w - hh, by = y + hh;
    if (bx < ax) { ax = bx = x + w * 0.5f; }  // degenerate (very short) button
    rotate(ax, ay); rotate(bx, by);

    // Tiling bbox: the rotated rectangle's 4 corners (the capsule fits inside).
    float cxs[4] = {x, x + w, x + w, x};
    float cys[4] = {y, y, y + h, y + h};
    float minX = 1e30f, minY = 1e30f, maxX = -1e30f, maxY = -1e30f;
    for (int i = 0; i < 4; ++i) {
        float px = cxs[i], py = cys[i];
        rotate(px, py);
        minX = std::min(minX, px); minY = std::min(minY, py);
        maxX = std::max(maxX, px); maxY = std::max(maxY, py);
    }

    float* rec = appendCurve();
    rec[0] = 3.0f;                 // SDF segment
    rec[1] = ax; rec[2] = ay;
    rec[3] = bx; rec[4] = by;
    rec[9] = c.r; rec[10] = c.g; rec[11] = c.b; rec[12] = c.a;
    rec[13] = hh;                  // lineWidth = capsule radius → filled pill
    rec[kBBoxMinX] = minX; rec[kBBoxMinY] = minY;
    rec[kBBoxMaxX] = maxX; rec[kBBoxMaxY] = maxY;
}

void Canvas::setClip(float x, float y, float w, float h) {
    // Intersects with whatever is already clipped rather than replacing it.
    // Nested is the only reading that is ever right: a text field inside a
    // scrolling panel wants "my row AND what my caller allows", and under the
    // replacing behaviour its contents drew straight through the panel's
    // boundary — the field's box stopped at the edge while the text in it
    // carried on over the toolbar above.
    float nx0 = x, ny0 = y, nx1 = x + w, ny1 = y + h;
    if (clipActive_) {
        nx0 = std::max(nx0, clipX0_); ny0 = std::max(ny0, clipY0_);
        nx1 = std::min(nx1, clipX1_); ny1 = std::min(ny1, clipY1_);
    }
    clipActive_ = true;
    clipX0_ = nx0; clipY0_ = ny0;
    // An empty intersection must stay empty, not invert into a rect that
    // passes everything.
    clipX1_ = std::max(nx1, nx0); clipY1_ = std::max(ny1, ny0);
}

void Canvas::clearClip() { clipActive_ = false; }

void Canvas::clipCurvesFrom(size_t startIdx) {
    if (!clipActive_) return;
    size_t write = startIdx;
    for (size_t r = startIdx; r + kCurveFloats <= out_.size(); r += kCurveFloats) {
        float minX = out_[r + kBBoxMinX], minY = out_[r + kBBoxMinY];
        float maxX = out_[r + kBBoxMaxX], maxY = out_[r + kBBoxMaxY];
        // Fully outside the clip rect — drop the record.
        if (maxX <= clipX0_ || minX >= clipX1_ ||
            maxY <= clipY0_ || minY >= clipY1_)
            continue;
        if (write != r)
            std::memmove(out_.data() + write, out_.data() + r,
                         kCurveFloats * sizeof(float));
        // Clamp the tiling bounding box to the clip rect.
        out_[write + kBBoxMinX] = std::max(minX, clipX0_);
        out_[write + kBBoxMinY] = std::max(minY, clipY0_);
        out_[write + kBBoxMaxX] = std::min(maxX, clipX1_);
        out_[write + kBBoxMaxY] = std::min(maxY, clipY1_);
        write += kCurveFloats;
    }
    out_.resize(write);
}

// ── Paint / Stroke overloads (adapters onto the Color emitters above) ───────

void Canvas::rect(float x, float y, float w, float h, const Paint& paint, float radius) {
    if (paint.isSolid()) { rect(x, y, w, h, paint.color, radius); return; }
    rectGradient(x, y, w, h,
                 paint.colorAt(x, y),     paint.colorAt(x + w, y),
                 paint.colorAt(x, y + h), paint.colorAt(x + w, y + h), radius);
}

void Canvas::rectOutline(float x, float y, float w, float h, const Paint& paint,
                         const Stroke& stroke, float radius) {
    rectOutline(x, y, w, h, paint.colorAt(x + w * 0.5f, y + h * 0.5f), radius, stroke.width);
}

void Canvas::triangle(float x0, float y0, float x1, float y1, float x2, float y2,
                      const Paint& paint) {
    triangle(x0, y0, x1, y1, x2, y2,
             paint.colorAt((x0 + x1 + x2) / 3.0f, (y0 + y1 + y2) / 3.0f));
}

void Canvas::fillPolygons(const float* xy, const int* contourLens, int contourCount,
                          const Paint& paint) {
    if (!xy || !contourLens || contourCount <= 0) return;
    if (paint.isSolid()) { fillPolygons(xy, contourLens, contourCount, paint.color); return; }
    float minX = 0, minY = 0, maxX = 0, maxY = 0;
    bool any = false;
    size_t base = 0;
    for (int k = 0; k < contourCount; ++k) {
        const int n = contourLens[k] > 0 ? contourLens[k] : 0;
        for (int i = 0; i < n; ++i) {
            const float px = xy[2 * (base + i)], py = xy[2 * (base + i) + 1];
            if (!std::isfinite(px) || !std::isfinite(py)) continue;  // the Color path rejects the call
            if (!any) { minX = maxX = px; minY = maxY = py; any = true; }
            minX = std::min(minX, px); maxX = std::max(maxX, px);
            minY = std::min(minY, py); maxY = std::max(maxY, py);
        }
        base += n;
    }
    fillPolygons(xy, contourLens, contourCount,
                 paint.colorAt((minX + maxX) * 0.5f, (minY + maxY) * 0.5f));
}

void Canvas::segment(float x0, float y0, float x1, float y1, const Paint& paint,
                     const Stroke& stroke) {
    segment(x0, y0, x1, y1, stroke.width,
            paint.colorAt((x0 + x1) * 0.5f, (y0 + y1) * 0.5f));
}

void Canvas::polyline(const float* xy, int count, const Paint& paint, const Stroke& stroke) {
    if (!xy || count < 2) return;
    if (paint.isSolid()) { polyline(xy, count, stroke.width, paint.color); return; }
    float minX = xy[0], minY = xy[1], maxX = xy[0], maxY = xy[1];
    for (int i = 1; i < count; ++i) {
        const float px = xy[2 * i], py = xy[2 * i + 1];
        if (!std::isfinite(px) || !std::isfinite(py)) continue;
        minX = std::min(minX, px); maxX = std::max(maxX, px);
        minY = std::min(minY, py); maxY = std::max(maxY, py);
    }
    polyline(xy, count, stroke.width,
             paint.colorAt((minX + maxX) * 0.5f, (minY + maxY) * 0.5f));
}

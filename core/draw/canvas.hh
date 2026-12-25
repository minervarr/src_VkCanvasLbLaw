#pragma once
#include <cstdint>
#include <vector>
#include <memory>
#include <string_view>
#include "texture.hh"
#include "types.hh"
#include "vce_paint.hh"

struct Font;                      // only for the deprecated constructor below

// The stock palette lives in vce_color (palette::). `col::` stays as an alias so
// every existing col::accent / col::text call site compiles unchanged.
namespace col = palette;

// Tone and HDR state applied to every subsequent image()/imageFg() draw. Plain
// values (the ImageDraw fields they fill), extracted from Canvas so a host can
// keep, compare or restore the whole state. Defaults are what the engine did
// before tone mapping existed.
struct ImageTone {
  float exposure  = 1.0f;     // LINEAR gain, already exp2(EV)
  float mode      = 0.0f;     // ToneMode as float (ImageDraw::toneMode)
  float white     = 1.0f;     // kRolloff knee white point, linear, >= 1
  float clipWarn  = 0.0f;     // 1 = stripe pixels beyond the display range
  float whiteNits = 203.0f;   // what linear 1.0 means on the PQ target
  float headroom  = 1.0f;     // how far above display white the target reaches
};

// Canvas draws shapes, images, clip and rotation. It knows nothing about fonts:
// text lives in vk_canvas_text (TextCanvas, core/text/text_canvas.hh), which
// emits into the same record and quad streams through the emitter seam below.
// See CLAUDE.md "Choosing a text path".
class Canvas {
public:
  // out    : float curve buffer to append draw calls into
  // insets : system-bar insets in pixels (top/bottom/left/right)
  // Text is a separate layer: for text call TextCanvas::of(canvas) (see
  // text_canvas.hh) and set the font there.
  Canvas(std::vector<float>& out, uint32_t screenW, uint32_t screenH,
         float insetTop, float insetBottom, float insetLeft, float insetRight);

  // The old constructor, from when a `Font*` drove a per-frame curve text path.
  // That path is erased; the argument is ignored (Debug asserts it is null).
  // Drop it from the call.
  [[deprecated("the Font* argument is gone (curve text path erased); drop it")]]
  Canvas(std::vector<float>& out, uint32_t screenW, uint32_t screenH,
         const Font* font,
         float insetTop, float insetBottom, float insetLeft, float insetRight);

  // Content-area geometry (screen minus insets)
  float w()      const { return contentW_; }
  float h()      const { return contentH_; }
  float left()   const { return insetLeft_; }
  float right()  const { return insetLeft_ + contentW_; }
  float top()    const { return insetTop_; }
  float bottom() const { return insetTop_ + contentH_; }
  float pad()    const { return contentW_ * 0.025f; }

  // Route Canvas::image() draws into `out` (appended to, not cleared — caller
  // clears once per frame alongside the curve buffer). Pass nullptr (the
  // default) to make image() a no-op, e.g. for hosts that never draw art.
  void useImages(std::vector<ImageDraw>* out) { images_ = out; }

  // Route primitives (rect/rectOutline/segment/polyline/triangle) into `out` as SDF
  // shape quads for Renderer's shape pipeline (14 floats/vert, 6 verts per
  // shape: pos.xy rgba data0.xyzw data1.xyzw — see shape_frag.slang for the
  // kind/parameter packing) instead of compute-rasterized curve records.
  // Analytically identical output (same SDFs, same 1px-edge antialiasing)
  // but each shape touches only its own pixels and the tiling/coverage
  // compute passes never run. Rotation still falls back to the curve path
  // (shape params are screen-axis-aligned). Pass nullptr to restore the
  // curve path. Pass the collected quads to Renderer::draw()'s shapeVerts.
  void useShapes(std::vector<float>* out) { shapes_ = out; }

  // Route subsequent SDF primitives into `out` instead of shapes_. Pass the
  // buffer as Renderer::draw()'s frontShapeVerts, which composites AFTER the
  // winding overlay -- the only layer above the curve fills. Borders, panels
  // and UI chrome that must not be covered by a fill go here. Takes
  // precedence over useShapes(); nullptr restores the shapes_ target. clear()
  // never routes a background here.
  void useFrontShapes(std::vector<float>* out) { frontShapes_ = out; }

  // Same, for imageFg() — foreground images (icons, buttons) that must
  // render ON TOP of vector/text UI, the opposite of image()'s background
  // layer (album art, sitting BEHIND UI chrome). Renderer::draw() composites
  // in the order: background images -> vector overlay -> foreground images.
  void useImagesFg(std::vector<ImageDraw>* out) { imagesFg_ = out; }

  // Tone controls applied to every subsequent image()/imageFg() draw.
  //
  // A state-setter rather than four more parameters on image(), which already
  // carries four defaulted floats -- eight trailing defaults would make every
  // call site a row of unlabelled numbers. This mirrors setClip()/clearClip(),
  // the idiom this class already uses for "applies until changed".
  //
  // The default state is kPassthrough with unit exposure, which is exactly what
  // this engine did before tone mapping existed, so a caller that never touches
  // this sees no difference at all.
  //
  //   exposure : LINEAR gain, already exp2(EV). The shader does no pow().
  //   mode     : see ToneMode. kClip and kRolloff treat the texture as linear
  //              light and encode sRGB on output; kPassthrough does neither.
  //   white    : kRolloff's knee white point, in linear units, >= 1. At 1.0 the
  //              curve is an exact identity, which is what an SDR image wants.
  //   clipWarn : stripe pixels that exceed the display range at this exposure.
  void setImageTone(float exposure, ToneMode mode, float white, bool clipWarn) {
    tone_.exposure = exposure;
    tone_.mode     = static_cast<float>(mode);
    tone_.white    = white;
    tone_.clipWarn = clipWarn ? 1.0f : 0.0f;
  }
  // Resets the tone controls AND the HDR controls (whiteNits/headroom) to
  // their defaults — the name says "tone", but this is the full reset for
  // everything setImageTone()/setImageHdr() touch, so a later image() call
  // cannot inherit either from an earlier one.
  void clearImageTone() { tone_ = ImageTone{}; }

  // HDR output controls for subsequent image() calls. Both are ignored on an
  // SDR swapchain (the default), where these defaults are also the old
  // behaviour exactly — an SDR consumer never needs to call this.
  //
  // whiteNits: what linear 1.0 means in absolute luminance; used only by the
  //   PQ target. 203 is BT.2408 graphics white.
  // headroom: how far above display white this target can actually reach, in
  //   the same linear units the tone controls use. Only affects where clipWarn
  //   starts striping, so an HDR consumer stops getting false clip warnings on
  //   highlights the panel can genuinely show.
  //
  // Ask the Renderer what it actually got (hdrActive()/activeTarget()) before
  // deciding these — an HDR request can silently fall back to SDR.
  void setImageHdr(float whiteNits, float headroom) {
    tone_.whiteNits = whiteNits;
    tone_.headroom  = headroom;
  }
  // The whole tone/HDR state, for a host that wants to save and restore it.
  const ImageTone& imageTone() const { return tone_; }

  // Fill the entire screen with color c.
  void clear(Color c);

  // Filled axis-aligned rectangle with optional rounded corners.
  void rect(float x, float y, float w, float h, Color c, float radius = 0.0f);

  // Stroke a rounded rectangle just inside its bounds: the outer edge sits on
  // [x, y, w, h] and the inner edge follows radius - thickness. The border
  // therefore follows the corners instead of overpainting them with four
  // straight rects. Uses the analytic SDF shape path when available; otherwise
  // emits a stroked rounded-box curve record. Under an active rotation the
  // rounded box cannot rotate, so this falls back to four edge strips.
  void rectOutline(float x, float y, float w, float h, Color c,
                   float radius = 0.0f, float thickness = 1.0f);

  // Same, with an independent color per corner — the rasterizer linearly
  // interpolates COLOR0 across the quad (shape_vert.slang forwards it
  // unmodified; shape_frag.slang's SDF coverage math is entirely separate
  // from color), so this is exact bilinear-ish shading with no shader
  // change. Requires useShapes() (the SDF fast path); on the curve/winding
  // path (useShapes(nullptr), or an active rotation) each curve record
  // still carries only one flat color, so this falls back to `topLeft`.
  void rectGradient(float x, float y, float w, float h,
                    Color topLeft, Color topRight,
                    Color bottomLeft, Color bottomRight,
                    float radius = 0.0f);

  // ── Paint / Stroke overloads ────────────────────────────────────────────
  // The Color signatures above are the adapters: a Color is exactly
  // Paint::solid(color) with Stroke{width}. Record layouts are unchanged, so
  // a Paint maps onto what the renderer can already draw:
  //   * rect(Paint): solid -> the Color path. Gradients are sampled at the four
  //     corners and drawn as rectGradient() (needs useShapes(); flat on the
  //     curve path, as rectGradient always was). Exact for an axis-aligned
  //     two-stop linear gradient, a corner approximation otherwise.
  //   * everything else (outlines, triangles, polygons, segments, polylines)
  //     takes one colour: the paint sampled at the shape's centre.
  //   * Stroke: only `width` is honoured. Caps and joins render Round, which is
  //     what Stroke{} defaults to, so Stroke{} output is byte-identical to the
  //     Color overloads. FillRule is not offered yet: fills are non-zero.
  void rect(float x, float y, float w, float h, const Paint& paint, float radius = 0.0f);
  void rectOutline(float x, float y, float w, float h, const Paint& paint,
                   const Stroke& stroke, float radius = 0.0f);
  void triangle(float x0, float y0, float x1, float y1, float x2, float y2,
                const Paint& paint);
  void fillPolygons(const float* xy, const int* contourLens, int contourCount,
                    const Paint& paint);
  void segment(float x0, float y0, float x1, float y1, const Paint& paint,
               const Stroke& stroke);
  void polyline(const float* xy, int count, const Paint& paint, const Stroke& stroke);

  // Convenience: a simple two-color gradient along one axis.
  enum class GradientDir { Horizontal, Vertical };
  void rectGradient(float x, float y, float w, float h,
                    Color from, Color to, GradientDir dir,
                    float radius = 0.0f);

  // Filled triangle, emitted as a closed contour of line records in the
  // winding-fill pass (exactly how glyph outlines fill) — a first-class
  // vector primitive so hosts can draw play/skip-style icons natively
  // instead of rasterizing SVGs to textures. Vertex order doesn't matter.
  // Honors the active clip and rotation.
  void triangle(float x0, float y0, float x1, float y1,
                float x2, float y2, Color c);

  // Filled polygon set (concave shapes and holes), non-zero winding, emitted
  // as closed contours of line records in the winding-fill pass -- the same
  // path glyphs and triangle() use. `xy` holds all points of all contours
  // back to back (x0,y0,x1,y1,...); contour i has `contourLens[i]` points and
  // is closed implicitly. Contours with fewer than 3 points are skipped.
  // Curves are the caller's job: flatten them first. Honors the active clip
  // (each contour is clipped geometrically, so edges beyond the clip that the
  // winding ray needs are kept) and rotation. Contours with a non-finite point
  // are skipped, as in polyline(). Always uses the winding pass (never the SDF shape quads).
  // All records of one call carry the same non-zero group id (record slot 18):
  // the compute shader sums winding per group and composites groups in draw
  // order, interleaved with SDF curves by record index, so overlapping
  // translucent fills stack like painter's-algorithm layers. polyline() stamps
  // its capsules the same way, so one stroke never double-blends at a joint.
  // Legacy records (glyphs, rect, triangle) keep group 0 and composite on top.
  void fillPolygons(const float* xy, const int* contourLens, int contourCount,
                    Color c);

  // Single closed ring: fillPolygons() with one contour. Kept for consumers
  // that predate fillPolygons(); each call is its own draw group.
  void polygon(const float* xy, int count, Color c) { fillPolygons(xy, &count, 1, c); }

  // Draw a textured quad (album art, icons) at screen rect (x,y,w,h) sampling
  // the UV sub-rect [u0,v0]-[u1,v1] (default: whole texture). Requires
  // useImages() to have been called with a non-null output vector, and `tex`
  // to have come from Renderer::create_texture(); a no-op otherwise. Honors
  // the active clip rect (setClip); does not honor setRotation (art/icons in
  // this engine are never drawn rotated) — screen-space only.
  void image(TextureHandle tex, float x, float y, float w, float h,
             float u0 = 0.0f, float v0 = 0.0f, float u1 = 1.0f, float v1 = 1.0f);

  // Same as image(), but drawn in the foreground layer (see useImagesFg()).
  void imageFg(TextureHandle tex, float x, float y, float w, float h,
               float u0 = 0.0f, float v0 = 0.0f, float u1 = 1.0f, float v1 = 1.0f);

  // Antialiased line segment of the given pixel thickness, drawn as an SDF
  // capsule (curve record type 3). Reusable for plot curves, grids, axes, trace
  // cursors and underlines. Respects the active clip and rotation.
  void segment(float x0, float y0, float x1, float y1, float thickness, Color c);

  // Antialiased polyline through `count` screen points (xy = x0,y0,x1,y1,...).
  // Zero-length segments are skipped; callers break a curve by issuing separate
  // polyline() calls around invalid samples (asymptotes / NaN).
  void polyline(const float* xy, int count, float thickness, Color c);

  // Constrain subsequent draws to a rectangle: records fully outside are
  // dropped, and the bounding box the rasteriser tiles by is clamped to the
  // clip. Granularity is tile-level (~16px), so this is a bleed safety net,
  // not a pixel-perfect mask. clearClip() restores unclipped drawing.
  void setClip(float x, float y, float w, float h);
  void clearClip();

  // The clip is one rectangle, not a stack, so a widget that clips its own
  // interior and then calls clearClip() silently throws away whatever clip
  // its caller had established — and every later draw escapes it. Save before
  // and restore after instead: a scrolling panel built out of clipping
  // widgets stays clipped.
  struct ClipState { bool active; float x0, y0, x1, y1; };
  ClipState saveClip() const {
    return {clipActive_, clipX0_, clipY0_, clipX1_, clipY1_};
  }
  void restoreClip(const ClipState& s) {
    clipActive_ = s.active;
    clipX0_ = s.x0; clipY0_ = s.y0; clipX1_ = s.x1; clipY1_ = s.y1;
  }

  // Rotate all subsequently-emitted overlay geometry by `radians` (clockwise in
  // screen space, y-down) about the pivot (pivotX, pivotY), until clearRotation().
  // Intended for rotating a whole UI overlay group (e.g. to follow device
  // orientation) while the underlying preview stays fixed. Applies to shapes, curve records
  // and, through rotate(), every text quad and Exact outline that
  // vk_canvas_text emits.
  void setRotation(float radians, float pivotX, float pivotY);
  void clearRotation();

  // ── Emitter seam (for layers built on top of draw) ─────────────────────────
  // vk_canvas_text emits glyph quads and Exact outlines into the same streams
  // and under the same clip and rotation as the shapes above, so it needs these.
  // They know nothing about fonts; draw does not include or name any text type.
  //
  // The curve stream this canvas appends 20-float records to.
  std::vector<float>& curves() { return out_; }
  // Append one zero-initialised curve record and return it for the caller to
  // fill. One resize instead of a stack record followed by insert().
  float* appendCurve();
  // Clip the curve records appended at/after floatIdx against the active clip.
  void clipCurvesFrom(size_t floatIdx);
  // Rotate (x, y) in place by the active setRotation(); identity when none.
  void rotate(float& x, float& y) const;
  // Full surface height in pixels (insets included).
  uint32_t screenHeight() const { return screenH_; }
  // Opaque slot a higher layer may use to keep per-Canvas state alive exactly
  // as long as this Canvas. draw never reads it. A copied Canvas starts empty.
  std::shared_ptr<void>& attachment() { return attach_.ptr; }

private:
  struct Attachment {
    std::shared_ptr<void> ptr;
    Attachment() = default;
    Attachment(const Attachment&) {}
    Attachment& operator=(const Attachment&) { ptr.reset(); return *this; }
  };
  Attachment attach_;
  std::vector<float>& out_;
  uint32_t screenW_, screenH_;
  std::vector<float>* shapes_ = nullptr;
  std::vector<float>* frontShapes_ = nullptr;
  // Where SDF primitives go: the front layer when requested, else shapes_.
  std::vector<float>* shapeTarget_() const { return frontShapes_ ? frontShapes_ : shapes_; }
  std::vector<ImageDraw>* images_ = nullptr;
  std::vector<ImageDraw>* imagesFg_ = nullptr;

  // Defaults chosen so an untouched Canvas emits exactly the ImageDraw it
  // always did. See setImageTone().
  ImageTone tone_;
  float insetTop_, insetBottom_, insetLeft_, insetRight_;
  float contentW_, contentH_;

  bool  clipActive_ = false;
  float clipX0_ = 0.0f, clipY0_ = 0.0f, clipX1_ = 0.0f, clipY1_ = 0.0f;

  bool  rotActive_ = false;
  float rotCos_ = 1.0f, rotSin_ = 0.0f, rotPx_ = 0.0f, rotPy_ = 0.0f;
  // Emit a filled rectangle as a type-3 capsule (SDF segment + radius): a
  // rotatable, isotropic substitute for the axis-aligned rounded-box SDF box.
  // Lives in the SDF pass (not the winding pass), so winding text composites
  // cleanly on top without colour interference.
  void  emitRotatableRect_(float x, float y, float w, float h, Color c);

  // Emit one SDF capsule (type-3) between two points with the given radius,
  // applying the active rotation and computing its bounding box. Shared by
  // segment()/polyline().
  void  emitCapsule_(float ax, float ay, float bx, float by, float radius, Color c,
                     float group = 0.0f);

  // Emit one shape quad (6 verts) into shapes_: bounding quad [x0,y0]-[x1,y1]
  // (inflated by 1px AA margin and clamped to the active clip by the caller),
  // shape kind + up to 6 geometry params in d (see useShapes()).
  void  emitShapeQuad_(float x0, float y0, float x1, float y1,
                       float kind, const float d[6], Color c);

  // Same, with one color per corner (see rectGradient()).
  void  emitShapeQuadGrad_(float x0, float y0, float x1, float y1,
                           float kind, const float d[6],
                           Color topLeft, Color topRight,
                           Color bottomLeft, Color bottomRight);
};

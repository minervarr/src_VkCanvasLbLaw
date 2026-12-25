// Second compute pass: rasterize curves into the output image.
// - Type 4 (winding / filled glyph): read from row buffer (all curves in tile-row).
//   The row buffer holds curves for the ENTIRE tile-row width, so the rightward
//   winding ray can see curves in any tile column to the right.
// - Types 0-3 (SDF): read from tile buffer (curves in this 16x16 tile only).
[[vk::binding(0, 0)]] RWStructuredBuffer<float>   curves;
[[vk::binding(1, 0)]] RWStructuredBuffer<uint>    tiles;
[[vk::binding(2, 0)]] RWTexture2D<float4>         outputImage;
[[vk::binding(3, 0)]] RWStructuredBuffer<uint>    winds;

struct PushConstants {
  uint screenWidth;
  uint screenHeight;
  uint curveCount;
  uint tileCountX;
  uint tileCountY;
  uint hasWinding;     // 0 when the scene has no type-4/5/6 curves → skip Pass 2
  uint edgeGrid;       // antialiasing grid for touched pixels: N x N samples, 1 = centre only
};

[[vk::push_constant]] ConstantBuffer<PushConstants> push;

static const uint TILE_STRIDE       = 257;   // 1 count + 256 curve indices per SDF tile
static const uint WIND_STRIDE       = 1025;  // 1 count + 1024 winding indices per winding-tile
static const uint MAX_PER_TILE      = 256u;  // must match tiling.slang + host
// Raised from 64: a busy tile-row cell (many curve edges whose bounding
// boxes' rightmost tile all fall in the same 16px column) can silently drop
// registrations past capacity — the InterlockedAdd counter in tiling.slang
// isn't capped, only which indices get WRITTEN are, so overflow drops
// individual curves rather than whole shapes. Dropping one half of two
// curves that should cancel (e.g. adjoining edges of a glyph) flips winding
// parity for everything to their left on that scanline — see
// tools/coverage_test's Test D, which reproduces this concretely. 256 makes
// real-world triggering far less likely; it is a mitigation, not a proof of
// impossibility — the underlying capacity is still finite.
static const uint MAX_PER_WIND_TILE = 1024u;  // raised from 256: dense polygon maps put ~700 edges in one tile-row cell

// ── Winding curve scan (per tile, per pixel row) ─────────────────────────────
//
// Every pixel of a 16x16 tile walks the winding cells of its tile-row from the
// tile's column to the right edge: hundreds of records, of which only a few cross
// a given scanline. The workgroup therefore prepares, once per tile and per pixel
// row, a short list in groupshared memory: the records (in the exact order the
// walk used to meet them) whose Y-extent overlaps [py, py+1] and that end at or
// right of the tile. Order, and so every result, is unchanged; rejected records
// were skipped by every later test anyway.
// For each entry the preparing thread also resolves the centre sample's work
// once instead of once per pixel: a line record crosses the scanline py+0.5 at
// one x, shared by all 16 pixels of the row (kind 1: x and winding sign); a
// record that is not a plain line is evaluated per pixel as before (kind 2); a
// record that does not reach the centre scanline is kind 0 (listed only because
// it can touch the pixel row, which the antialiasing grid needs). A 16-bit mask
// per row says which pixels some record's bounding box touches ("edge" pixels),
// replacing a box test against every record at every pixel.
// A row with more than ROW_CAP entries keeps the original per-pixel walk over
// the global cells (gShared == false).
static const uint ROW_CAP = 120u;
groupshared uint2 shRow[16 * ROW_CAP];  // x: record | kind << 30 | negative << 29, y: crossing x bits
groupshared uint  shRowN[16];           // entries per pixel row, or 0xFFFFFFFF = overflow
groupshared uint  shEdge[16];           // bit i: a record box touches pixel i of the row
static bool gShared = false;            // this thread's row uses its list
static uint gRow    = 0u;               // row (0..15) inside the tile
static uint gN      = 0u;               // entries in it

struct WinIter { uint k; uint tx; uint i; uint cellOffset; uint cellCount; };
static const uint CELL_UNLOADED = 0xFFFFFFFFu;

WinIter winBegin(uint px)
{
  WinIter it;
  it.k = 0u; it.tx = px / 16u; it.i = 0u; it.cellOffset = 0u; it.cellCount = CELL_UNLOADED;
  return it;
}

// Next winding record of the walk: its index and bounding box. In shared mode it
// is a superset of what the walk used to deliver (callers keep their own tests).
bool winNext(inout WinIter it, uint py, out uint ci, out float4 box)
{
  ci = 0u; box = float4(0.0, 0.0, 0.0, 0.0);
  if (gShared) {
    if (it.k >= gN) return false;
    ci = shRow[gRow * ROW_CAP + it.k].x & 0x1FFFFFFFu;
    it.k++;
    uint base = ci * 20u;
    box = float4(curves[base+14], curves[base+15], curves[base+16], curves[base+17]);
    return true;
  }
  while (it.tx < push.tileCountX) {
    if (it.cellCount == CELL_UNLOADED) {
      it.cellOffset = ((py / 16u) * push.tileCountX + it.tx) * WIND_STRIDE;
      it.cellCount  = min(winds[it.cellOffset], MAX_PER_WIND_TILE);
      it.i = 0u;
    }
    if (it.i < it.cellCount) {
      ci = winds[it.cellOffset + 1u + it.i];
      it.i++;
      uint base = ci * 20u;
      box = float4(curves[base+14], curves[base+15], curves[base+16], curves[base+17]);
      return true;
    }
    it.tx++;
    it.cellCount = CELL_UNLOADED;
  }
  return false;
}

// ── Robust winding-crossing helpers ─────────────────────────────────────────
//
// Each curve contributes the signed number of times the rightward ray from the
// pixel centre (fpx, fpy) crosses it.  Naively counting parametric roots of
// y(t) == fpy and signing them by dy/dt is NOT robust: when the ray passes
// exactly through a Y-extremum or through a vertex shared by two adjoining
// curve records, the crossing is double-counted or dropped, flipping the
// winding parity of every pixel to its left on that scanline.  Because font
// glyphs share horizontal features at identical Y across a text row (cap
// height, x-height, baseline, the mid-bars of E/F/T, round-glyph overshoot),
// the error lands on a whole row at once — a stray full-width line, or a solid
// block where several adjacent scanlines err.
//
// Fix: split each Bézier into Y-monotonic spans (at its dy/dt roots) and apply
// the half-open straddle rule  (yA > fpy) != (yB > fpy)  per span, exactly as
// for a line segment.  Extrema then touch without crossing (net 0) and a shared
// joint vertex is owned by exactly one span, so parity stays correct.

float quadEvalY(float p0, float p1, float p2, float t) {
  float u = 1.0 - t;
  return u*u*p0 + 2.0*u*t*p1 + t*t*p2;
}

float cubicEval(float p0, float p1, float p2, float p3, float t) {
  float u = 1.0 - t;
  return u*u*u*p0 + 3.0*u*u*t*p1 + 3.0*u*t*t*p2 + t*t*t*p3;
}

// Horizontal segment from (xa,ya) to (xb,yb), monotonic in y, crosses the ray
// at fpy iff its endpoints straddle fpy under the half-open rule.  Returns the
// signed crossing if the intersection lies to the right of fpx.
// Each winding helper also reports, via nearestX, the X of its closest crossing
// strictly to the right of fpx (or leaves nearestX untouched if none). The fill
// colour is taken from the curve owning that nearest crossing — i.e. the right
// edge of the glyph the pixel actually sits in — so colour can't bleed in from
// glyphs further along the same text row.
int segCrossLine(float xa, float ya, float xb, float yb,
                 float fpx, float fpy, inout float nearestX) {
  bool a = ya > fpy;
  bool b = yb > fpy;
  if (a == b) return 0;
  float t  = (fpy - ya) / (yb - ya);
  float xi = xa + t * (xb - xa);
  if (xi > fpx) { nearestX = min(nearestX, xi); return (yb > ya) ? 1 : -1; }
  return 0;
}

int windingContribLine(uint base, float fpx, float fpy, inout float nearestX) {
  return segCrossLine(curves[base+1], curves[base+2],
                      curves[base+3], curves[base+4], fpx, fpy, nearestX);
}

// ── Quadratic Bézier ─────────────────────────────────────────────────────────

int windingContribQuadratic(uint base, float fpx, float fpy, inout float nearestX) {
  float x0 = curves[base+1], y0 = curves[base+2];
  float x1 = curves[base+3], y1 = curves[base+4];
  float x2 = curves[base+5], y2 = curves[base+6];

  // Y-monotonic breakpoints: 0, the dy/dt root (if interior), 1.
  float bp[3];
  int nb = 0;
  bp[nb++] = 0.0;
  float denom = y0 - 2.0*y1 + y2;
  if (abs(denom) > 1e-6) {
    float te = (y0 - y1) / denom;
    if (te > 0.0 && te < 1.0) bp[nb++] = te;
  }
  bp[nb++] = 1.0;

  int w = 0;
  for (int s = 0; s < nb - 1; s++) {
    float ta = bp[s], tb = bp[s+1];
    float ya = quadEvalY(y0, y1, y2, ta);
    float yb = quadEvalY(y0, y1, y2, tb);
    bool A = ya > fpy;
    if (A == (yb > fpy)) continue;              // span does not straddle fpy
    // Monotonic in y on [ta,tb] → bisect for the unique crossing parameter.
    float lo = ta, hi = tb;
    for (int it = 0; it < 12; it++) {
      float tm = 0.5*(lo+hi);
      if ((quadEvalY(y0, y1, y2, tm) > fpy) == A) lo = tm; else hi = tm;
    }
    float tc = 0.5*(lo+hi);
    float xi = quadEvalY(x0, x1, x2, tc);       // same basis works for x
    if (xi > fpx) { nearestX = min(nearestX, xi); w += (yb > ya) ? 1 : -1; }
  }
  return w;
}

// ── Cubic Bézier ─────────────────────────────────────────────────────────────

int windingContribCubic(uint base, float fpx, float fpy, inout float nearestX) {
  float x0 = curves[base+1], y0 = curves[base+2];
  float x1 = curves[base+3], y1 = curves[base+4];
  float x2 = curves[base+5], y2 = curves[base+6];
  float x3 = curves[base+7], y3 = curves[base+8];

  // dy/dt = 3(A t^2 + B t + C); collect its interior roots as breakpoints.
  float A = (y3 - 3.0*y2 + 3.0*y1 - y0);
  float B = 2.0*(y0 - 2.0*y1 + y2);
  float C = (y1 - y0);

  float e0 = -1.0, e1 = -1.0;
  if (abs(A) < 1e-6) {
    if (abs(B) > 1e-6) e0 = -C / B;
  } else {
    float disc = B*B - 4.0*A*C;
    if (disc >= 0.0) {
      float sq = sqrt(disc);
      e0 = (-B + sq) / (2.0*A);
      e1 = (-B - sq) / (2.0*A);
    }
  }

  // Build sorted breakpoints in [0,1]: 0, e0, e1, 1.
  float bp[4];
  int nb = 0;
  bp[nb++] = 0.0;
  float lo2 = min(e0, e1), hi2 = max(e0, e1);
  if (lo2 > 0.0 && lo2 < 1.0) bp[nb++] = lo2;
  if (hi2 > 0.0 && hi2 < 1.0 && hi2 != lo2) bp[nb++] = hi2;
  bp[nb++] = 1.0;

  int w = 0;
  for (int s = 0; s < nb - 1; s++) {
    float ta = bp[s], tb = bp[s+1];
    float ya = cubicEval(y0, y1, y2, y3, ta);
    float yb = cubicEval(y0, y1, y2, y3, tb);
    bool a = ya > fpy;
    if (a == (yb > fpy)) continue;
    float lo = ta, hi = tb;
    for (int it = 0; it < 12; it++) {
      float tm = 0.5*(lo+hi);
      if ((cubicEval(y0, y1, y2, y3, tm) > fpy) == a) lo = tm; else hi = tm;
    }
    float tc = 0.5*(lo+hi);
    float xi = cubicEval(x0, x1, x2, x3, tc);
    if (xi > fpx) { nearestX = min(nearestX, xi); w += (yb > ya) ? 1 : -1; }
  }
  return w;
}

// ── SDF curve evaluation (types 0-3) ───────────────────────────────────────

float evaluateCurve(uint curveIndex, float fpx, float fpy)
{
  uint base = curveIndex * 20;
  uint type = uint(curves[base + 0]);
  float a   = curves[base + 1];
  float b   = curves[base + 2];
  float c   = curves[base + 3];
  float d   = curves[base + 4];
  float result = 1.0;

  if (type == 0u) {
    result = (a * fpx + b * fpy + c) / sqrt(a * a + b * b);
  };
  if (type == 1u) {
    result = fpy - (a * fpx * fpx + b * fpx + c);
  };
  if (type == 2u) {
    float radius = curves[base + 5];
    float2 d = float2(abs(fpx - a) - c + radius, abs(fpy - b) - d + radius);
    result = length(max(d, 0.0)) + min(max(d.x, d.y), 0.0) - radius;
  };
  if (type == 3u) {
    float2 pp = float2(fpx, fpy);
    float2 v0 = float2(a, b);
    float2 v1 = float2(c, d);
    float2 e  = v1 - v0;
    // Zero-length segment guard: dot(e,e)==0 would make t = 0/0 = NaN, which
    // poisons the whole tile (visible garbage squares). Degenerate → a dot.
    float  ee = dot(e, e);
    float  t  = (ee > 0.0) ? saturate(dot(pp - v0, e) / ee) : 0.0;
    float2 q  = v0 + e * t;
    result    = length(pp - q);
  };

  return result;
}

// ── Main ────────────────────────────────────────────────────────────────────
//
// Compositing model. Every record carries a draw-group id in slot 18.
//  * Winding records (types 4/5/6) of one group are summed into one winding
//    number per sample; the group's coverage is the share of sub-samples with
//    a non-zero winding. Groups are composited in draw order, so overlapping
//    translucent fills stack. Group 0 is the legacy glyph/triangle path: all
//    its curves share one slot (the nearest crossing picks the colour) and it
//    composites on top, as before.
//  * SDF records (types 0-3) are evaluated once at the pixel centre (their
//    smoothstep is already an analytic one-pixel filter). Consecutive records of
//    the same non-zero group form a "run": the run's alpha is the maximum over
//    its capsules, so one stroke never blends twice where its segments overlap.
//  * Winding groups and SDF runs are merged by record index, so a rect drawn
//    after a fill lands on top of it and vice versa.
//
// Edges of winding fills are antialiased adaptively. A pixel can only be partly
// covered when some winding curve's bounding box touches it; every other pixel
// is wholly inside or outside each group, so one centre sample is exact. Only
// the touched pixels pay for a 4x4 grid.

static const uint MAXG = 8u;               // winding groups tracked per pixel
static const uint LEGACY_KEY = 0xFFFFFFFFu;
static const uint FREE_ID = 0xFFFFFFFEu;   // marks a released transient slot
static const uint INF_ID = 0xFFFFFFFFu;

// Transient slots hold the groups the ray is "inside" right now. Winding is
// additive, so a group whose running winding returns to 0 has contributed
// nothing so far and its slot is released; a later crossing of the same group
// simply starts it afresh. The cover list is what survives a sample: the groups
// whose final winding was non-zero, with how many samples they covered.
struct WindAcc {
  uint   gid[MAXG];     // transient slot -> group id (0 = legacy slot 0, FREE_ID = free)
  uint   key[MAXG];     // lowest record index that crossed a ray (draw order)
  float4 col[MAXG];     // group colour
  uint   n;             // transient slots in use (high-water mark)
  bool   frozen;        // slots are preset: never allocate or release (multi-round path)
  bool   overflow;      // no free slot or cover entry was left for a group
  uint   cgid[MAXG];    // cover list
  uint   ckey[MAXG];
  float4 ccol[MAXG];
  uint   ccnt[MAXG];
  uint   cn;
};

float4 curveColour(uint base)
{
  return float4(curves[base+9], curves[base+10], curves[base+11], curves[base+12]);
}

// The colour is read from the record only when a slot is opened (base = record offset).
uint findSlot(inout WindAcc a, uint gid, uint base)
{
  if (gid == 0u) return 0u;
  uint freeSlot = MAXG;
  for (uint s = 1u; s < a.n; s++) {
    if (a.gid[s] == gid) return s;
    if (a.gid[s] == FREE_ID && freeSlot == MAXG) freeSlot = s;
  }
  if (a.frozen) return MAXG;               // not in this round's set
  uint s = freeSlot;
  if (s == MAXG) {
    if (a.n >= MAXG) { a.overflow = true; return MAXG; }
    s = a.n++;
  }
  a.gid[s] = gid; a.key[s] = LEGACY_KEY; a.col[s] = curveColour(base);
  return s;
}

// Folds one curve's crossings (contrib, nearest at curveNearX) into the sample.
void windApply(uint ci, int contrib, float curveNearX, inout WindAcc acc, inout int w[MAXG],
               inout float4 legacy, inout float nearestX)
{
  uint  base   = ci * 20u;
  if (contrib == 0) return;
  uint s = findSlot(acc, uint(curves[base + 18]), base);
  if (s >= MAXG) return;
  if (acc.col[s].a < 0.0) acc.col[s] = curveColour(base);   // preset slot: first sight of its colour
  w[s] += contrib;
  if (s != 0u) {
    acc.key[s] = min(acc.key[s], ci);
    if (w[s] == 0 && !acc.frozen) acc.gid[s] = FREE_ID;   // contributed nothing: release
  } else if (curveNearX < nearestX) {
    // Legacy slot: adopt the colour of the closest crossing to the right, so
    // adjacent glyphs of other colours do not bleed in.
    nearestX = curveNearX;
    legacy = curveColour(base);
  }
}

// One winding curve's contribution at a sample position.
void windCurve(uint ci, float fpx, float fpy, inout WindAcc acc, inout int w[MAXG],
               inout float4 legacy, inout float nearestX)
{
  uint  base   = ci * 20u;
  uint  ciType = uint(curves[base]);
  float curveNearX = 1e30;
  int   contrib = 0;
  if (ciType == 4u) contrib = windingContribCubic(base, fpx, fpy, curveNearX);
  if (ciType == 5u) contrib = windingContribQuadratic(base, fpx, fpy, curveNearX);
  if (ciType == 6u) contrib = windingContribLine(base, fpx, fpy, curveNearX);
  windApply(ci, contrib, curveNearX, acc, w, legacy, nearestX);
}

// Winding numbers of every group at one sample position, scanning every
// winding cell to the right of the pixel. `edge` reports whether any curve's
// box touches the pixel (only evaluated when detectEdge is set).
void windSample(uint px, uint py, float fpx, float fpy, inout WindAcc acc,
                out int w[MAXG], out float4 legacy, bool detectEdge, inout bool edge)
{
  for (uint k = 0u; k < MAXG; k++) w[k] = 0;
  legacy = float4(0.0, 0.0, 0.0, 0.0);
  float nearestX = 1e30;
  if (gShared && detectEdge) {
    // Centre sample of a prepared row: edge pixels from the mask, line crossings
    // already resolved (see the block comment above).
    if (((shEdge[gRow] >> (px & 15u)) & 1u) != 0u) edge = true;
    for (uint e = 0u; e < gN; e++) {
      uint2 en = shRow[gRow * ROW_CAP + e];
      uint kind = en.x >> 30u;
      if (kind == 0u) continue;
      uint ci = en.x & 0x1FFFFFFFu;
      if (kind == 1u) {
        float xi = asfloat(en.y);
        if (xi > fpx) windApply(ci, ((en.x >> 29u) & 1u) != 0u ? -1 : 1, xi, acc, w, legacy, nearestX);
        continue;
      }
      uint base = ci * 20u;
      if (fpy < curves[base+15] || fpy > curves[base+17] || curves[base+16] <= fpx) continue;
      windCurve(ci, fpx, fpy, acc, w, legacy, nearestX);
    }
    return;
  }
  WinIter it = winBegin(px);
  uint ci; float4 bx;
  while (winNext(it, py, ci, bx)) {
    // A curve whose box touches this pixel may cut it: partial coverage.
    if (detectEdge && !edge && bx.x <= float(px) + 1.0 &&
        bx.z >= float(px) && bx.y <= float(py) + 1.0 &&
        bx.w >= float(py)) edge = true;
    // Bbox reject: the rightward ray at fpy can only cross curves whose
    // Y-range contains the scanline and whose right edge lies right of it.
    if (fpy < bx.y || fpy > bx.w || bx.z <= fpx) continue;
    windCurve(ci, fpx, fpy, acc, w, legacy, nearestX);
  }
}

static const uint MAX_CAND = 48u;

// The curves that can matter to any sample inside this pixel: Y-range overlaps
// the pixel row and the box ends right of the pixel's left edge. Returns false
// when there are more than MAX_CAND (the caller then rescans per sample).
bool collectCandidates(uint px, uint py, out uint cand[MAX_CAND], out uint n)
{
  n = 0u;
  for (uint k = 0u; k < MAX_CAND; k++) cand[k] = 0u;
  WinIter it = winBegin(px);
  uint ci; float4 bx;
  while (winNext(it, py, ci, bx)) {
    if (float(py) + 1.0 < bx.y || float(py) > bx.w || bx.z <= float(px)) continue;
    if (n >= MAX_CAND) return false;
    cand[n++] = ci;
  }
  return true;
}

// Same as windSample, over a candidate list.
void windSampleList(float fpx, float fpy, uint cand[MAX_CAND], uint n, inout WindAcc acc,
                    out int w[MAXG], out float4 legacy)
{
  for (uint k = 0u; k < MAXG; k++) w[k] = 0;
  legacy = float4(0.0, 0.0, 0.0, 0.0);
  float nearestX = 1e30;
  for (uint i = 0u; i < n; i++) {
    uint base = cand[i] * 20u;
    if (fpy < curves[base+15] || fpy > curves[base+17] || curves[base+16] <= fpx) continue;
    windCurve(cand[i], fpx, fpy, acc, w, legacy, nearestX);
  }
}

float4 over(float4 src, float4 dst) { return src + dst * (1.0 - src.a); }

// Starts a sample: transient slots are emptied (preset slots of the multi-round
// path are kept).
void beginSample(inout WindAcc acc)
{
  if (!acc.frozen) acc.n = 1u;
}

// Ends a sample: every group left with a non-zero winding is counted in the
// cover list.
void endSample(inout WindAcc acc, int w[MAXG], float4 legacy, inout float4 legacySum)
{
  if (w[0] != 0) { legacySum += float4(legacy.rgb * legacy.a, legacy.a); acc.ccnt[0]++; }
  for (uint s = 1u; s < acc.n; s++) {
    if (acc.gid[s] == FREE_ID || w[s] == 0) continue;
    uint c = 1u;
    while (c < acc.cn && acc.cgid[c] != acc.gid[s]) c++;
    if (c == acc.cn) {
      if (acc.cn >= MAXG) { acc.overflow = true; continue; }
      acc.cn++;
      acc.cgid[c] = acc.gid[s]; acc.ckey[c] = acc.key[s]; acc.ccol[c] = acc.col[s]; acc.ccnt[c] = 0u;
    }
    acc.ckey[c] = min(acc.ckey[c], acc.key[s]);
    acc.ccnt[c]++;
  }
}

void resetCover(inout WindAcc acc)
{
  acc.cn = 1u;
  acc.cgid[0] = 0u; acc.ckey[0] = LEGACY_KEY; acc.ccol[0] = float4(0.0, 0.0, 0.0, 0.0);
  for (uint k = 0u; k < MAXG; k++) acc.ccnt[k] = 0u;
}

// The (up to MAXG-1) smallest distinct winding group ids >= lo among the curves
// that can touch this pixel's rays, preset into `acc` as frozen slots. Returns
// the smallest id left out (INF_ID when every group fits).
uint discoverGroups(uint px, uint py, uint lo, inout WindAcc acc)
{
  uint ids[MAXG];
  for (uint k = 0u; k < MAXG; k++) ids[k] = INF_ID;
  uint cnt = 0u;
  uint next = INF_ID;
  WinIter it = winBegin(px);
  uint ci; float4 bx;
  while (winNext(it, py, ci, bx)) {
    if (float(py) + 1.0 < bx.y || float(py) > bx.w || bx.z <= float(px)) continue;
    uint g = uint(curves[ci * 20u + 18u]);
    if (g == 0u || g < lo) continue;
    bool known = false;
    for (uint k = 0u; k < cnt; k++) if (ids[k] == g) known = true;
    if (known) continue;
    if (cnt < MAXG - 1u) {
      uint j = cnt++;
      while (j > 0u && ids[j - 1u] > g) { ids[j] = ids[j - 1u]; j--; }
      ids[j] = g;
    } else if (g < ids[cnt - 1u]) {
      next = min(next, ids[cnt - 1u]);           // the largest one is pushed out
      uint j = cnt - 1u;
      while (j > 0u && ids[j - 1u] > g) { ids[j] = ids[j - 1u]; j--; }
      ids[j] = g;
    } else {
      next = min(next, g);
    }
  }
  acc.n = 1u;
  for (uint k = 0u; k < cnt; k++) {
    uint s = acc.n++;
    acc.gid[s] = ids[k]; acc.key[s] = LEGACY_KEY; acc.col[s] = float4(0.0, 0.0, 0.0, -1.0);
  }
  acc.frozen = true;
  return next;
}

// One shading round. `discover` presets the slots to the smallest groups >= lo
// (multi-round path); otherwise slots are taken as groups open and released as
// they close. The round paints the winding groups of its window [lo, hi) and the
// SDF runs that fall in it, on top of `colorIn`. The legacy slot is painted only
// by the last round (hi == INF_ID).
float4 shadeRound(float4 colorIn, uint px, uint py, uint lo, bool discover,
                  out bool overflow, out uint hiId)
{
  float4 color = colorIn;

  WindAcc acc;
  acc.n = 1u; acc.frozen = false; acc.overflow = false;
  acc.gid[0] = 0u; acc.key[0] = LEGACY_KEY; acc.col[0] = float4(0.0, 0.0, 0.0, 0.0);
  resetCover(acc);
  hiId = INF_ID;
  if (discover && push.hasWinding != 0u) hiId = discoverGroups(px, py, lo, acc);
  float4 legacySum = float4(0.0, 0.0, 0.0, 0.0);
  uint   samples = 0u;

  if (push.hasWinding != 0u) {
    // Centre sample; it also reports whether any curve touches the pixel.
    bool edge = false;
    {
      int w[MAXG]; float4 lg;
      beginSample(acc);
      windSample(px, py, float(px) + 0.5, float(py) + 0.5, acc, w, lg, true, edge);
      endSample(acc, w, lg, legacySum);
      samples = 1u;
    }
    const uint G = clamp(push.edgeGrid, 1u, 8u);
    if (edge && G > 1u) {
      // G x G grid on the pixels a curve runs through.
      resetCover(acc);
      legacySum = float4(0.0, 0.0, 0.0, 0.0);
      uint cand[MAX_CAND]; uint nc;
      const bool fits = collectCandidates(px, py, cand, nc);
      bool unused = false;
      for (uint sy = 0u; sy < G; sy++) {
        for (uint sx = 0u; sx < G; sx++) {
          int w[MAXG]; float4 lg;
          const float sxp = float(px) + (float(sx) + 0.5) / float(G);
          const float syp = float(py) + (float(sy) + 0.5) / float(G);
          beginSample(acc);
          if (fits) windSampleList(sxp, syp, cand, nc, acc, w, lg);
          else      windSample(px, py, sxp, syp, acc, w, lg, false, unused);
          endSample(acc, w, lg, legacySum);
        }
      }
      samples = G * G;
    }
  }
  overflow = acc.overflow;
  const bool lastRound = (hiId == INF_ID);

  // Cover entries, in draw order (legacy only in the last round).
  uint  order[MAXG];
  for (uint k = 0u; k < MAXG; k++) order[k] = 0u;
  uint  nOrder = 0u;
  for (uint s = 0u; s < acc.cn; s++) {
    if (acc.ccnt[s] == 0u || (s == 0u && !lastRound)) continue;
    uint j = nOrder++;
    while (j > 0u && acc.ckey[order[j - 1u]] > acc.ckey[s]) { order[j] = order[j - 1u]; j--; }
    order[j] = s;
  }
  uint wi = 0u;

  // ── SDF curves (types 0-3), merged with the winding groups by index ───────
  float fpx = float(px) + 0.5;
  float fpy = float(py) + 0.5;
  {
    uint tileIndex  = (py / 16u) * push.tileCountX + (px / 16u);
    uint tileOffset = tileIndex * TILE_STRIDE;
    uint n = min(tiles[tileOffset], MAX_PER_TILE);

    uint sortedCurves[257];   // one spare: the flush iteration below reads index n
    for (uint si = 0u; si < n; si++) sortedCurves[si] = tiles[tileOffset + 1u + si];
    for (uint si = 1u; si < n; si++) {
      uint key = sortedCurves[si];
      int  sj  = int(si) - 1;
      while (sj >= 0 && sortedCurves[sj] > key) { sortedCurves[sj + 1] = sortedCurves[sj]; sj--; }
      sortedCurves[sj + 1] = key;
    }

    bool   runOpen = false;
    uint   runGroup = 0u, runKey = 0u;
    float4 runColor = float4(0.0, 0.0, 0.0, 0.0);
    float  runAlpha = 0.0;

    for (uint i = 0u; i <= n; i++) {
      bool   last = (i == n);
      uint   curveIndex = last ? 0u : sortedCurves[i];
      uint   base = curveIndex * 20u;
      if (!last && uint(curves[base + 0]) == 4u) continue;  // glyph cubics live in the winding buffer

      uint   grp = 0u;
      float4 cc = float4(0.0, 0.0, 0.0, 0.0);
      float  effA = 0.0;
      if (!last) {
        grp = uint(curves[base + 18]);
        cc  = float4(curves[base+9], curves[base+10], curves[base+11], curves[base+12]);
        float lineWidth = curves[base + 13];
        float dist = evaluateCurve(curveIndex, fpx, fpy);
        float alpha = (lineWidth > 0.0)
          ? (1.0 - smoothstep(lineWidth - 1.0, lineWidth + 1.0, abs(dist)))
          : (1.0 - smoothstep(-0.5, 0.5, dist));
        effA = cc.a * alpha;
        if (runOpen && grp != 0u && grp == runGroup) {
          runAlpha = max(runAlpha, effA);   // same stroke: never blend twice
          continue;
        }
      }
      if (runOpen && runKey + 1u >= lo && runKey + 1u < hiId) {
        // Winding groups drawn before this run go underneath it.
        while (wi < nOrder && acc.ckey[order[wi]] < runKey) {
          uint s = order[wi++];
          float4 src = (s == 0u) ? legacySum / float(samples)
                                 : float4(acc.ccol[s].rgb * acc.ccol[s].a, acc.ccol[s].a) *
                                   (float(acc.ccnt[s]) / float(samples));
          color = over(src, color);
        }
        color = over(float4(runColor.rgb * runAlpha, runAlpha), color);
      }
      runOpen = !last;
      runGroup = grp; runKey = curveIndex; runColor = cc; runAlpha = effA;
    }
  }

  // Remaining winding groups of this round (including the legacy slot in the
  // last one) go on top.
  while (wi < nOrder) {
    uint s = order[wi++];
    float4 src = (s == 0u) ? legacySum / float(samples)
                           : float4(acc.ccol[s].rgb * acc.ccol[s].a, acc.ccol[s].a) *
                             (float(acc.ccnt[s]) / float(samples));
    color = over(src, color);
  }
  return color;
}

float4 shadePixel(uint px, uint py)
{
  bool overflow = false;
  uint hi = INF_ID;
  float4 c = shadeRound(float4(0.0, 0.0, 0.0, 0.0), px, py, 0u, false, overflow, hi);
  if (!overflow) return c;
  // More winding groups cross this pixel's rays than there are slots. Shade in
  // rounds of the next MAXG-1 groups in draw order, each on top of the last.
  c = float4(0.0, 0.0, 0.0, 0.0);
  uint lo = 0u;
  for (uint round = 0u; round < 64u; round++) {
    bool unused = false;
    c = shadeRound(c, px, py, lo, true, unused, hi);
    if (hi == INF_ID) break;
    lo = hi;
  }
  return c;
}

[numthreads(16, 16, 1)]
void main(uint3 groupId : SV_GroupID, uint3 localId : SV_GroupThreadID, uint localIndex : SV_GroupIndex)
{
  uint px = groupId.x * 16 + localId.x;
  uint py = groupId.y * 16 + localId.y;
  const bool inside = px < push.screenWidth && py < push.screenHeight;
  const uint tx0 = groupId.x;
  const uint ty  = groupId.y;

  // Everything below up to the barrier depends only on the tile, so every
  // thread of the group takes the same branches (the barrier needs that).
  uint rowReach = 0u;   // 1 + rightmost tile column holding a winding curve of this tile-row
  if (push.hasWinding != 0u)
    rowReach = winds[push.tileCountX * push.tileCountY * WIND_STRIDE + ty];
  const bool windReach = rowReach > tx0;
  const uint tileN = tiles[(ty * push.tileCountX + tx0) * TILE_STRIDE];

  // Empty tile: no SDF curve and no winding curve can reach it. Every pixel
  // would come out (0,0,0,0) (the rounds below start from it and add nothing).
  if (tileN == 0u && !windReach) {
    if (inside) outputImage[uint2(px, py)] = float4(0.0, 0.0, 0.0, 0.0);
    return;
  }

  gShared = true; gN = 0u; gRow = localId.y;
  if (windReach) {
    // One thread per pixel row prepares that row's list (see the block comment).
    if (localId.x == 0u) {
      const uint  pyr = ty * 16u + localId.y;
      const float fpy = float(pyr) + 0.5;
      const float x0f = float(tx0 * 16u);
      const int   x0i = int(tx0 * 16u);
      uint n = 0u, edgeMask = 0u;
      bool fits = true;
      for (uint tx = tx0; tx < rowReach && fits; tx++) {
        uint cellOffset = (ty * push.tileCountX + tx) * WIND_STRIDE;
        uint cnt = min(winds[cellOffset], MAX_PER_WIND_TILE);
        for (uint i = 0u; i < cnt; i++) {
          uint ci   = winds[cellOffset + 1u + i];
          uint base = ci * 20u;
          float4 bx = float4(curves[base+14], curves[base+15], curves[base+16], curves[base+17]);
          // Out of reach of every pixel of the row (same tests as the walk had).
          if (float(pyr) + 1.0 < bx.y || float(pyr) > bx.w || bx.z < x0f) continue;
          // Pixels of this tile whose box test (minX <= px+1, maxX >= px) passes.
          int lo = max(int(ceil(clamp(bx.x, -1.0e5, 1.0e5))) - 1, x0i) - x0i;
          int hi = min(int(floor(clamp(bx.z, -1.0e5, 1.0e5))), x0i + 15) - x0i;
          if (lo <= hi) edgeMask |= ((2u << uint(hi)) - 1u) & ~((1u << uint(lo)) - 1u);
          // Centre-sample work, done once for the row.
          uint kind = 0u, neg = 0u; float xi = 0.0;
          if (!(fpy < bx.y || fpy > bx.w)) {
            uint type = uint(curves[base]);
            if (type == 6u) {
              float xa = curves[base+1], ya = curves[base+2], xb = curves[base+3], yb = curves[base+4];
              if ((ya > fpy) != (yb > fpy)) {
                float t = (fpy - ya) / (yb - ya);
                xi = xa + t * (xb - xa);
                kind = 1u;
                neg = (yb > ya) ? 0u : 1u;
                if (xi > bx.z) kind = 2u;   // would escape the box test: leave it to the exact path
              }
            } else if (type == 4u || type == 5u) {
              kind = 2u;
            }
          }
          if (n >= ROW_CAP) { fits = false; break; }
          shRow[localId.y * ROW_CAP + n] = uint2(ci | (kind << 30u) | (neg << 29u), asuint(xi));
          n++;
        }
      }
      shRowN[localId.y] = fits ? n : 0xFFFFFFFFu;
      shEdge[localId.y] = edgeMask;
    }
    GroupMemoryBarrierWithGroupSync();
    uint rn = shRowN[localId.y];
    gShared = rn != 0xFFFFFFFFu;
    gN = gShared ? rn : 0u;
  }

  if (!inside) return;
  if (tileN == 0u && gShared && gN == 0u) {   // no SDF curve, no winding record near this row
    outputImage[uint2(px, py)] = float4(0.0, 0.0, 0.0, 0.0);
    return;
  }
  outputImage[uint2(px, py)] = shadePixel(px, py);
}

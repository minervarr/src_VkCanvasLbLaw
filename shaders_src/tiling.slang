// First compute pass: assign curves to 16x16 pixel tiles.
// - SDF (types 0-3) go to `tiles` (full bbox overlap).
// - Winding (types 4/5/6) go to `winds`, registered in the RIGHTMOST tile of
//   their X-bbox per tile-row they span. The coverage shader walks tile columns
//   from the pixel's own column rightward to gather winding crossings.
// - Per tile-row, `winds` also carries one trailing counter: 1 + the rightmost
//   tile column any winding curve of that row was registered in (0 = none).
//   Past the end of the cell array, at index tileCountX*tileCountY*WIND_STRIDE+ty.
//   coverage.slang uses it to skip rows (and the empty right part of a row) that
//   no winding curve reaches, instead of walking every cell to the screen edge.
// Two modes (push.mode), both dispatched from the host each frame:
//   0  clear: zero the per-cell counters (and the row counters). Replaces two
//      whole-buffer vkCmdFillBuffer calls (41 MB at 1080p) that only ever needed
//      to reset one uint per cell: entries past a cell's count are never read.
//   1  assign: the tiling described above.
[[vk::binding(0, 0)]] RWStructuredBuffer<float> curves;
[[vk::binding(1, 0)]] RWStructuredBuffer<uint>  tiles;
[[vk::binding(3, 0)]] RWStructuredBuffer<uint>  winds;

struct PushConstants {
  uint screenWidth;
  uint screenHeight;
  uint curveCount;
  uint tileCountX;
  uint tileCountY;
  uint hasWinding;     // same push block as coverage.slang (its two extra fields are used here)
  uint edgeGrid;       // unused here; keeps `mode` at its fixed offset
  uint mode;           // 0 = clear counters, 1 = assign curves
};

[[vk::push_constant]] ConstantBuffer<PushConstants> push;

static const uint TILE_STRIDE       = 257;   // 1 count + 256 curve indices
static const uint WIND_STRIDE       = 1025;  // 1 count + 1024 winding indices
static const uint MAX_PER_TILE      = 256;   // must match OverlayRasterizer::MAX_CURVES_PER_TILE
static const uint MAX_PER_WIND_TILE = 1024;  // must match coverage.slang + host (see its comment)

[numthreads(64, 1, 1)]
void main(uint3 dispatchId : SV_DispatchThreadID)
{
  if (push.mode == 0u) {
    uint cell = dispatchId.x;
    uint cells = push.tileCountX * push.tileCountY;
    if (cell < cells) {
      tiles[cell * TILE_STRIDE] = 0u;
      if (push.hasWinding != 0u) winds[cell * WIND_STRIDE] = 0u;
    }
    if (cell < push.tileCountY && push.hasWinding != 0u) winds[cells * WIND_STRIDE + cell] = 0u;
    return;
  }

  uint curveIndex = dispatchId.x;
  if (curveIndex >= push.curveCount) return;

  uint base   = curveIndex * 20;
  uint type   = uint(curves[base + 0]);
  float minX  = curves[base + 14];
  float minY  = curves[base + 15];
  float maxX  = curves[base + 16];
  float maxY  = curves[base + 17];

  uint tileMinY = uint(max(0.0, minY)) / 16;
  uint tileMaxY = uint(min(float(push.screenHeight - 1), maxY)) / 16;

  if (type == 4u || type == 5u || type == 6u) {
    // Winding curves: register in the RIGHTMOST overlapping tile of each
    // tile-row the Y-bbox spans.  The coverage consumer walks
    // tx = px/16 .. tileCountX-1, so any curve whose rightmost-tile is left
    // of the pixel's column is provably out of reach of the rightward ray
    // (its maxX < pixel.fpx) and can be skipped for free.
    uint tileMaxX = uint(min(float(push.screenWidth - 1), maxX)) / 16;
    uint rowCounters = push.tileCountX * push.tileCountY * WIND_STRIDE;
    for (uint ty = tileMinY; ty <= tileMaxY; ty++) {
      uint cellOffset = (ty * push.tileCountX + tileMaxX) * WIND_STRIDE;
      uint rowMaxOld;
      InterlockedMax(winds[rowCounters + ty], tileMaxX + 1u, rowMaxOld);
      uint slot;
      InterlockedAdd(winds[cellOffset], 1, slot);
      if (slot < MAX_PER_WIND_TILE) {
        winds[cellOffset + 1 + slot] = curveIndex;
      }
    }
  } else {
    // SDF curves (types 0-3): assign to tiles overlapping the full bounding box.
    uint tileMinX = uint(max(0.0, minX)) / 16;
    uint tileMaxX = uint(min(float(push.screenWidth - 1), maxX)) / 16;

    for (uint ty = tileMinY; ty <= tileMaxY; ty++) {
      for (uint tx = tileMinX; tx <= tileMaxX; tx++) {
        uint tileIndex  = ty * push.tileCountX + tx;
        uint tileOffset = tileIndex * TILE_STRIDE;
        uint slot;
        InterlockedAdd(tiles[tileOffset], 1, slot);
        if (slot < MAX_PER_TILE) {
          tiles[tileOffset + 1 + slot] = curveIndex;
        }
      }
    }
  }
}

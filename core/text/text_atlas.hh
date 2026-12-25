#pragma once
// Text on the GPU: upload a font's atlas to a Renderer. Replaces the former
// Renderer::uploadTextAtlas members (the atlas pipeline now lives in
// vk_canvas_text and plugs into the Renderer's render-pass seam).
//
// Vulkan-free; raw atlas handles are in text_atlas_vk.hh.

class Renderer;
class TextFont;

namespace vce {

// Create (or refresh) the text pipeline, atlas texture and vertex buffers from a
// TextFont: the Sharp path's RasterFont. Call once
// after construction, before any draw() that passes non-empty text quads, and
// again after the font's atlas changed behind your back (ensureGlyphs(),
// addStyle()).
//
// Two overloads, on purpose:
//  * `const TextFont&` uploads and nothing else.
//  * `TextFont&` (what you get passing an ordinary lvalue) ALSO hands the
//    renderer the job of baking: every draw() starts by asking the font
//    whether it has pending bakes (TextFont::hasPendingBakes) and, if so,
//    bakes them and re-uploads the changed pages before recording. A new
//    text size then needs no host code; its glyphs appear on the next frame.
//    The non-const overload keeps a pointer: `font` must outlive every later
//    draw() (or call uploadTextAtlas() with another font / a const one first).
void uploadTextAtlas(Renderer& renderer, const TextFont& font);
void uploadTextAtlas(Renderer& renderer, TextFont& font);

// True once an atlas is uploaded and the pipeline built.
bool textAtlasReady(const Renderer& renderer);

} // namespace vce

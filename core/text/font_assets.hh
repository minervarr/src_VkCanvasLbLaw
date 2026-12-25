#pragma once
// Thin adapter between the two asset seams. vk_canvas owns a global
// AssetReader (base/asset_io.hh); the font engine owns vfe::AssetReader. They
// are distinct types so neither library depends on the other's seam. A host
// that hands the font engine its canvas reader (RasterFont::open
// and friends) wraps it in place:
//
//     VfeAssets fontAssets(assets);
//     font.open(fontAssets, "fonts/face.otf");
//
// The wrapper only forwards read(); it owns nothing and must not outlive the
// reader it wraps.

#include "asset_io.hh"
#include "asset_reader.hh"  // the font engine's vfe::AssetReader

struct VfeAssets final : vfe::AssetReader {
    explicit VfeAssets(::AssetReader& inner) : inner_(inner) {}
    bool read(const char* path, std::vector<uint8_t>& out) override {
        return inner_.read(path, out);
    }

private:
    ::AssetReader& inner_;
};

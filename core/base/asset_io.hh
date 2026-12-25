#pragma once
// AssetReader — the platform seam for bundled assets, owned by vk_canvas.
// Reads one asset (APK assets on Android, exe-relative dir or plain filesystem
// on desktop) by relative path, e.g. "shaders/tiling.spv". Core code must
// depend only on this interface, never on platform SDK headers.
//
// The font engine declares its OWN reader (vfe::AssetReader in its
// asset_reader.hh). The two are different types on purpose, so neither library
// owns the other's seam. Where a vk_canvas AssetReader has to be handed to a
// font-engine call, wrap it with VfeAssets from text/font_assets.hh.

#include <cstdint>
#include <vector>

struct AssetReader {
    virtual bool read(const char* path, std::vector<uint8_t>& out) = 0;
    virtual ~AssetReader() = default;
};

#include "capture.hh"

#include "headless.hh"
#include "renderer.hh"
#include "asset_io.hh"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>

namespace vkc {

namespace {

struct Args {
    std::string out;
    uint32_t    frame_w = 0, frame_h = 0;   // 0 => cfg default
    int         scale = 1;
    std::string only;
    bool        list = false;
};

bool parse_wxh(const char* s, uint32_t& w, uint32_t& h) {
    return std::sscanf(s, "%ux%u", &w, &h) == 2 && w > 0 && h > 0;
}

Args parse_args(int argc, char** argv, const CaptureConfig& cfg) {
    Args a;
    a.out = cfg.default_out;
    for (int i = 1; i < argc; ++i) {
        std::string k = argv[i];
        auto next = [&]() -> const char* { return (i + 1 < argc) ? argv[++i] : ""; };
        if      (k == "--out")   a.out = next();
        else if (k == "--frame") parse_wxh(next(), a.frame_w, a.frame_h);
        else if (k == "--scale") a.scale = std::atoi(next());
        else if (k == "--only")  a.only = next();
        else if (k == "--list")  a.list = true;
    }
    if (a.scale < 1) a.scale = 1;
    if (a.scale > 8) a.scale = 8;
    return a;
}

// Resolve the 1x logical frame: --frame wins, else the configured default. No
// window system is consulted: capture has to run on a CI box with no display.
void resolve_frame(Args& a, const CaptureConfig& cfg) {
    if (a.frame_w && a.frame_h) return;
    a.frame_w = cfg.default_frame_w;
    a.frame_h = cfg.default_frame_h;
}

// Directory of the running executable: /proc/self/exe where it exists, else
// argv[0]'s parent. Shaders are read from <that>/assets/.
std::filesystem::path exe_dir(const char* argv0) {
    std::error_code ec;
    auto self = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec && self.has_parent_path()) return self.parent_path();
    if (argv0 && *argv0) {
        auto p = std::filesystem::absolute(argv0, ec);
        if (!ec && p.has_parent_path()) return p.parent_path();
    }
    return std::filesystem::current_path();
}

// Filesystem AssetReader rooted at one directory. Capture's own, so the runner
// links no platform backend (the Wayland or Win32 FileAssetReader).
class DirAssetReader final : public AssetReader {
public:
    explicit DirAssetReader(std::filesystem::path root) : root_(std::move(root)) {}
    bool read(const char* path, std::vector<uint8_t>& out) override {
        std::FILE* f = std::fopen((root_ / path).string().c_str(), "rb");
        if (!f) return false;
        std::fseek(f, 0, SEEK_END);
        const long size = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        if (size < 0) { std::fclose(f); return false; }
        out.resize(static_cast<size_t>(size));
        const size_t got = std::fread(out.data(), 1, out.size(), f);
        std::fclose(f);
        return got == out.size();
    }
private:
    std::filesystem::path root_;
};

} // namespace

int capture_main(int argc, char** argv,
                 const std::vector<Scenario>& scenarios,
                 const CaptureConfig& cfg) {
    Args a = parse_args(argc, argv, cfg);

    if (a.list) {
        for (const auto& s : scenarios) std::printf("%s\n", s.path.c_str());
        return 0;
    }

    resolve_frame(a, cfg);

    if (!headless_surface_supported()) {
        std::fprintf(stderr,
            "error: VK_EXT_headless_surface not available on this Vulkan ICD.\n"
            "       Install a driver that supports it (Mesa lavapipe works).\n");
        return 3;
    }

    const uint32_t out_w = a.frame_w * (uint32_t)a.scale;
    const uint32_t out_h = a.frame_h * (uint32_t)a.scale;
    std::printf("capture: frame %ux%u x%d = %ux%u -> %s\n",
                a.frame_w, a.frame_h, a.scale, out_w, out_h, a.out.c_str());

    DirAssetReader assets(cfg.assets_dir.empty() ? exe_dir(argc > 0 ? argv[0] : nullptr) / "assets"
                                                 : std::filesystem::path(cfg.assets_dir));
    HeadlessSurfaceProvider surface(out_w, out_h);
    Renderer renderer(surface, assets, 3);
    if (cfg.init) cfg.init(renderer);

    int failures = 0, written = 0;
    std::vector<uint8_t> rgba;
    for (const auto& sc : scenarios) {
        if (!a.only.empty() && sc.path.find(a.only) == std::string::npos) continue;

        sc.render(renderer);

        // Capture is pinned to the SDR output target, and the Renderer this
        // runner builds never requests otherwise. readbackLastFrame() refuses
        // under an HDR swapchain on purpose: its contract is tightly packed
        // RGBA8, which an FP16/10-bit source is not, and 8-bit PNG could not
        // represent the luminance even after a conversion. Capturing HDR UI
        // needs a different container and a documented tone-map, not a wider
        // readback. See USAGE_hdr_output.md.
        uint32_t w = 0, h = 0;
        if (!renderer.readbackLastFrame(rgba, w, h)) {
            std::fprintf(stderr, "  FAIL (readback) %s\n", sc.path.c_str());
            ++failures;
            continue;
        }

        std::filesystem::path png = std::filesystem::path(a.out) / (sc.path + ".png");
        std::error_code ec;
        std::filesystem::create_directories(png.parent_path(), ec);

        if (!stbi_write_png(png.string().c_str(), (int)w, (int)h, 4,
                            rgba.data(), (int)(w * 4))) {
            std::fprintf(stderr, "  FAIL (write) %s\n", png.string().c_str());
            ++failures;
            continue;
        }
        std::printf("  %s (%ux%u)\n", png.string().c_str(), w, h);
        ++written;
    }

    std::printf("capture: %d written, %d failed\n", written, failures);
    return failures == 0 ? 0 : 1;
}

} // namespace vkc

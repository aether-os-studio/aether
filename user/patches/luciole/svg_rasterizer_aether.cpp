#include "imaging/svg_rasterizer.h"

namespace luciole {
std::expected<LoadedImageFile, std::string>
rasterizeSvg(const std::string &, int, bool, std::string_view) {
    return std::unexpected("SVG rasterization is unavailable on Aether");
}
std::expected<LoadedImageFile, std::string>
rasterizeSvg(std::span<const std::uint8_t>, int, bool, std::uint64_t,
             std::string_view) {
    return std::unexpected("SVG rasterization is unavailable on Aether");
}
} // namespace luciole

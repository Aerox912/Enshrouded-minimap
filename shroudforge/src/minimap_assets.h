#pragma once

#include <cstdint>
#include <vector>

namespace MinimapAssets
{
    using ReadAsset = bool (*)(void* context, const char* packageRelativePath,
        std::vector<std::uint8_t>& output);

    struct Reader
    {
        // Called only by Catalog::Load, outside RenderFrame. Paths are
        // package-relative; the reader owns path validation and byte access.
        void* context = nullptr;
        ReadAsset read = nullptr;
    };

    struct Image
    {
        // Immutable row-major straight-alpha RGBA8 pixels after Load returns.
        std::uint64_t resourceId = 0;
        std::uint64_t revision = 0;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::vector<std::uint8_t> rgba;
    };

    struct Icon
    {
        std::uint32_t key = 0;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::vector<std::uint8_t> rgba;
        std::vector<std::uint8_t> glyph;
    };

    struct StaticPoint
    {
        float x = 0.0f;
        float y = 0.0f;
        float z = 0.0f;
        std::uint32_t kind = 0;
    };

    struct FogMask
    {
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::vector<std::uint8_t> values;
    };

    struct FrameRun
    {
        std::uint16_t x = 0;
        std::uint16_t y = 0;
        std::uint16_t width = 0;
    };

    struct FrameColorGroup
    {
        std::uint8_t red = 0;
        std::uint8_t green = 0;
        std::uint8_t blue = 0;
        std::vector<FrameRun> runs;
    };

    class Catalog
    {
    public:
        bool Load(const Reader& reader);
        const Image* WorldMap(bool styled) const noexcept;
        const Image* StyledMap() const noexcept;
        const Image* PlayerArrow() const noexcept;
        const Image* ArrowMask() const noexcept;
        const Image* Frame() const noexcept;
        const Image* SquareFrame() const noexcept;
        const Icon* FindIcon(std::uint32_t key) const noexcept;
        const std::vector<Icon>& Icons() const noexcept;
        const std::vector<StaticPoint>& StaticPoints() const noexcept;
        const FogMask* StaticFog() const noexcept;
        const std::vector<FrameColorGroup>& FrameColorGroups() const noexcept;
        bool HasFrame() const noexcept;
        float FrameVisibleRadius() const noexcept;

    private:
        bool loaded_ = false;
        Image worldMap_{};
        Image styledMap_{};
        Image playerArrow_{};
        Image arrowMask_{};
        Image frame_{};
        Image squareFrame_{};
        std::vector<Icon> icons_;
        std::vector<StaticPoint> staticPoints_;
        FogMask staticFog_{};
        bool hasStaticFog_ = false;
        float frameVisibleRadius_ = 1.0f;
        std::vector<FrameColorGroup> frameColorGroups_;
    };
}

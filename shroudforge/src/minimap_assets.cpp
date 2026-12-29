#include "minimap_assets.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <utility>

namespace
{
    constexpr std::uint32_t kMapMin = 512, kMapMax = 2048;
    constexpr std::uint32_t kFrameMin = 128, kFrameMax = 1024;
    constexpr std::uint32_t kIconMin = 8, kIconMax = 64, kIconLimit = 256;
    constexpr std::uint32_t kPoiLimit = 4096, kPoiStride = 16;

    template <typename Decode>
    bool TryCandidates(const MinimapAssets::Reader& reader,
        const char* const* candidates, std::size_t count, Decode decode)
    {
        if (reader.read == nullptr)
            return false;
        for (std::size_t i = 0; i < count; ++i)
        {
            std::vector<std::uint8_t> bytes;
            if (reader.read(reader.context, candidates[i], bytes) && decode(bytes))
                return true;
        }
        return false;
    }

    bool ResolveSquareRgba(std::size_t byteCount, std::uint32_t minSize,
        std::uint32_t maxSize, std::uint32_t& size)
    {
        if (byteCount == 0 || byteCount % 4 != 0)
            return false;
        const std::uint64_t pixels = byteCount / 4;
        const auto estimate = static_cast<std::uint64_t>(
            std::sqrt(static_cast<double>(pixels)) + 0.5);
        if (estimate < minSize || estimate > maxSize || estimate * estimate != pixels)
            return false;
        size = static_cast<std::uint32_t>(estimate);
        return true;
    }

    bool DecodeRgba(const std::vector<std::uint8_t>& bytes, std::uint32_t minSize,
        std::uint32_t maxSize, std::uint64_t id, MinimapAssets::Image& image)
    {
        std::uint32_t size = 0;
        if (!ResolveSquareRgba(bytes.size(), minSize, maxSize, size))
            return false;
        image.resourceId = id;
        image.revision = 1;
        image.width = size;
        image.height = size;
        image.rgba = bytes;
        return true;
    }

    void LoadRgba(const MinimapAssets::Reader& reader, const char* const* candidates,
        std::size_t count, std::uint32_t minSize, std::uint32_t maxSize,
        std::uint64_t id, MinimapAssets::Image& image)
    {
        TryCandidates(reader, candidates, count, [&](const std::vector<std::uint8_t>& bytes)
        {
            return DecodeRgba(bytes, minSize, maxSize, id, image);
        });
    }

    void PrepareGlyph(MinimapAssets::Icon& icon)
    {
        const std::size_t count = icon.rgba.size() / 4;
        std::size_t opaque = 0, light = 0, border = 0, lightBorder = 0;
        for (std::size_t i = 0; i < count; ++i)
        {
            if (icon.rgba[i * 4 + 3] <= 24)
                continue;
            ++opaque;
            const bool isLight = icon.rgba[i * 4] * 0.30f + icon.rgba[i * 4 + 1] * 0.59f +
                icon.rgba[i * 4 + 2] * 0.11f > 127.5f;
            if (isLight) ++light;
            const auto x = i % icon.width, y = i / icon.width;
            if (x == 0 || y == 0 || x + 1 == icon.width || y + 1 == icon.height ||
                icon.rgba[(i - 1) * 4 + 3] <= 24 || icon.rgba[(i + 1) * 4 + 3] <= 24 ||
                icon.rgba[(i - icon.width) * 4 + 3] <= 24 ||
                icon.rgba[(i + icon.width) * 4 + 3] <= 24)
            {
                ++border;
                if (isLight) ++lightBorder;
            }
        }
        const bool useLuminance = light > 0 && light < opaque;
        const bool darkGlyph = border > 0 ? lightBorder * 2 > border : light * 2 > opaque;
        icon.glyph.resize(count);
        for (std::size_t i = 0; i < count; ++i)
        {
            const float luminance = (icon.rgba[i * 4] * 0.30f + icon.rgba[i * 4 + 1] * 0.59f +
                icon.rgba[i * 4 + 2] * 0.11f) / 255.0f;
            icon.glyph[i] = icon.rgba[i * 4 + 3] > 24 &&
                (!useLuminance || (darkGlyph ? luminance < 0.45f : luminance > 0.55f));
        }
    }

    bool DecodeIcons(const std::vector<std::uint8_t>& bytes,
        std::vector<MinimapAssets::Icon>& output)
    {
        static constexpr char magic[8] = { 'E','M','I','C','O','0','0','1' };
        if (bytes.size() < 12 || std::memcmp(bytes.data(), magic, sizeof(magic)) != 0)
            return false;
        std::uint32_t count = 0;
        std::memcpy(&count, bytes.data() + 8, sizeof(count));
        if (count == 0 || count > kIconLimit)
            return false;
        std::size_t cursor = 12;
        std::vector<MinimapAssets::Icon> icons;
        icons.reserve(count);
        for (std::uint32_t i = 0; i < count; ++i)
        {
            if (bytes.size() - cursor < 12)
                return false;
            MinimapAssets::Icon icon{};
            std::memcpy(&icon.key, bytes.data() + cursor, sizeof(icon.key));
            std::memcpy(&icon.width, bytes.data() + cursor + 4, sizeof(icon.width));
            std::memcpy(&icon.height, bytes.data() + cursor + 8, sizeof(icon.height));
            cursor += 12;
            if (icon.width < kIconMin || icon.width > kIconMax ||
                icon.height < kIconMin || icon.height > kIconMax)
                return false;
            const std::size_t pixelBytes = static_cast<std::size_t>(icon.width) * icon.height * 4;
            if (pixelBytes == 0 || pixelBytes > bytes.size() - cursor)
                return false;
            icon.rgba.assign(bytes.begin() + static_cast<std::ptrdiff_t>(cursor),
                bytes.begin() + static_cast<std::ptrdiff_t>(cursor + pixelBytes));
            PrepareGlyph(icon);
            cursor += pixelBytes;
            icons.push_back(std::move(icon));
        }
        if (cursor != bytes.size())
            return false;
        output = std::move(icons);
        return true;
    }

    bool DecodePois(const std::vector<std::uint8_t>& bytes,
        std::vector<MinimapAssets::StaticPoint>& output)
    {
        static constexpr char magicV1[8] = { 'E','M','P','O','I','0','0','1' };
        static constexpr char magicV2[8] = { 'E','M','P','O','I','0','0','2' };
        if (bytes.size() < 12 ||
            (std::memcmp(bytes.data(), magicV1, sizeof(magicV1)) != 0 &&
             std::memcmp(bytes.data(), magicV2, sizeof(magicV2)) != 0))
            return false;
        std::uint32_t count = 0;
        std::memcpy(&count, bytes.data() + 8, sizeof(count));
        if (count == 0 || count > kPoiLimit ||
            bytes.size() != 12 + static_cast<std::size_t>(count) * kPoiStride)
            return false;
        std::vector<MinimapAssets::StaticPoint> points;
        points.reserve(count);
        for (std::uint32_t i = 0; i < count; ++i)
        {
            const std::uint8_t* entry = bytes.data() + 12 + static_cast<std::size_t>(i) * kPoiStride;
            MinimapAssets::StaticPoint point{};
            std::memcpy(&point.x, entry, sizeof(point.x));
            std::memcpy(&point.y, entry + 4, sizeof(point.y));
            std::memcpy(&point.z, entry + 8, sizeof(point.z));
            std::memcpy(&point.kind, entry + 12, sizeof(point.kind));
            if (!std::isfinite(point.x) || !std::isfinite(point.y) || !std::isfinite(point.z) ||
                point.x < -512.0f || point.z < -512.0f ||
                point.x > 10240.0f + 768.0f || point.z > 10240.0f + 768.0f)
                continue;
            points.push_back(point);
        }
        if (points.empty())
            return false;
        output = std::move(points);
        return true;
    }

    bool DecodeFog(const std::vector<std::uint8_t>& bytes, MinimapAssets::FogMask& output)
    {
        static constexpr char magic[8] = { 'E','M','F','O','W','0','0','1' };
        if (bytes.size() < 16 || std::memcmp(bytes.data(), magic, sizeof(magic)) != 0)
            return false;
        std::uint32_t width = 0, height = 0;
        std::memcpy(&width, bytes.data() + 8, sizeof(width));
        std::memcpy(&height, bytes.data() + 12, sizeof(height));
        if (width < 16 || height < 16 || width > 2048 || height > 2048)
            return false;
        const std::size_t pixels = static_cast<std::size_t>(width) * height;
        if (bytes.size() != 16 + pixels)
            return false;
        output.width = width;
        output.height = height;
        output.values.assign(bytes.begin() + 16, bytes.end());
        return true;
    }

    void BuildFrameMetadata(const MinimapAssets::Image& frame,
        std::vector<MinimapAssets::FrameColorGroup>& groups, float& visibleRadius)
    {
        constexpr int levels = 64;
        constexpr int keyCount = levels * levels * levels;
        std::vector<int> colorToGroup(keyCount, -1);
        groups.clear();
        groups.reserve(96);
        float maxDistanceSquared = 0.0f;
        const auto makeKey = [](std::uint8_t red, std::uint8_t green, std::uint8_t blue)
        {
            return (static_cast<int>(red >> 2) << 12) |
                (static_cast<int>(green >> 2) << 6) | static_cast<int>(blue >> 2);
        };
        const auto appendRun = [&](int y, int startX, int endX, int key)
        {
            if (endX <= startX || key < 0 || key >= keyCount) return;
            int groupIndex = colorToGroup[static_cast<std::size_t>(key)];
            if (groupIndex < 0)
            {
                const auto expand = [](int value)
                {
                    return static_cast<std::uint8_t>((value * 255 + 31) / 63);
                };
                groups.push_back({ expand((key >> 12) & 0x3f),
                    expand((key >> 6) & 0x3f), expand(key & 0x3f), {} });
                groupIndex = static_cast<int>(groups.size() - 1);
                colorToGroup[static_cast<std::size_t>(key)] = groupIndex;
            }
            groups[static_cast<std::size_t>(groupIndex)].runs.push_back({
                static_cast<std::uint16_t>(startX), static_cast<std::uint16_t>(y),
                static_cast<std::uint16_t>(endX - startX) });
        };
        for (std::uint32_t y = 0; y < frame.height; ++y)
        {
            int runStart = -1, runKey = -1;
            for (std::uint32_t x = 0; x < frame.width; ++x)
            {
                const std::size_t offset = (static_cast<std::size_t>(y) * frame.width + x) * 4;
                const std::uint8_t alpha = frame.rgba[offset + 3];
                if (alpha != 0)
                {
                    const float dx = static_cast<float>(x) + 0.5f - frame.width * 0.5f;
                    const float dy = static_cast<float>(y) + 0.5f - frame.height * 0.5f;
                    maxDistanceSquared = (std::max)(maxDistanceSquared, dx * dx + dy * dy);
                }
                if (alpha <= 40)
                {
                    appendRun(static_cast<int>(y), runStart, static_cast<int>(x), runKey);
                    runStart = -1;
                    runKey = -1;
                    continue;
                }
                const int key = makeKey(frame.rgba[offset], frame.rgba[offset + 1], frame.rgba[offset + 2]);
                if (runStart >= 0 && runKey == key) continue;
                appendRun(static_cast<int>(y), runStart, static_cast<int>(x), runKey);
                runStart = static_cast<int>(x);
                runKey = key;
            }
            appendRun(static_cast<int>(y), runStart, static_cast<int>(frame.width), runKey);
        }
        visibleRadius = (std::sqrt(maxDistanceSquared) + 0.707107f) / (frame.width * 0.5f);
    }
}

bool MinimapAssets::Catalog::Load(const Reader& reader)
{
    if (loaded_)
        return true;
    if (reader.read == nullptr)
        return false;

    static constexpr const char* mapCandidates[] = {
        "embervale_realmap_2048.rgba", "embervale_realmap_1280.rgba",
        "embervale_realmap_1024.rgba", "embervale_realmap_768.rgba",
        "embervale_realmap_512.rgba", "assets/embervale_realmap_2048.rgba",
        "assets/embervale_realmap_1280.rgba", "assets/embervale_realmap_1024.rgba",
        "assets/embervale_realmap_768.rgba", "assets/embervale_realmap_512.rgba"
    };
    LoadRgba(reader, mapCandidates, std::size(mapCandidates), kMapMin, kMapMax, 1, worldMap_);
    static constexpr const char* styledCandidates[] = {
        "embervale_realmap_default_2048.rgba", "assets/embervale_realmap_default_2048.rgba"
    };
    LoadRgba(reader, styledCandidates, std::size(styledCandidates), kMapMin, kMapMax, 2, styledMap_);
    static constexpr const char* arrowCandidates[] = {
        "embervale_player_arrow.rgba", "assets/embervale_player_arrow.rgba"
    };
    LoadRgba(reader, arrowCandidates, std::size(arrowCandidates), kMapMin, kMapMax, 3, playerArrow_);
    static constexpr const char* frameCandidates[] = {
        "embervale_minimap_frame.rgba", "embervale_minimap_frame_512.rgba",
        "embervale_minimap_frame_384.rgba", "embervale_minimap_frame_320.rgba",
        "assets/embervale_minimap_frame.rgba", "assets/embervale_minimap_frame_512.rgba",
        "assets/embervale_minimap_frame_384.rgba", "assets/embervale_minimap_frame_320.rgba"
    };
    LoadRgba(reader, frameCandidates, std::size(frameCandidates), kFrameMin, kFrameMax, 4, frame_);
    static constexpr const char* squareCandidates[] = {
        "embervale_minimap_square_frame.rgba", "assets/embervale_minimap_square_frame.rgba"
    };
    LoadRgba(reader, squareCandidates, std::size(squareCandidates), 1254, 1254, 5, squareFrame_);

    static constexpr const char* iconCandidates[] = {
        "embervale_minimap_icons.bin", "assets/embervale_minimap_icons.bin"
    };
    TryCandidates(reader, iconCandidates, std::size(iconCandidates),
        [&](const std::vector<std::uint8_t>& bytes) { return DecodeIcons(bytes, icons_); });
    static constexpr const char* poiCandidates[] = {
        "embervale_pois.bin", "assets/embervale_pois.bin"
    };
    TryCandidates(reader, poiCandidates, std::size(poiCandidates),
        [&](const std::vector<std::uint8_t>& bytes) { return DecodePois(bytes, staticPoints_); });
    static constexpr const char* fogCandidates[] = {
        "embervale_fowr.bin", "assets/embervale_fowr.bin"
    };
    hasStaticFog_ = TryCandidates(reader, fogCandidates, std::size(fogCandidates),
        [&](const std::vector<std::uint8_t>& bytes) { return DecodeFog(bytes, staticFog_); });

    if (!playerArrow_.rgba.empty())
    {
        arrowMask_ = playerArrow_;
        arrowMask_.resourceId = 6;
        for (std::size_t i = 0; i < arrowMask_.rgba.size(); i += 4) {
            arrowMask_.rgba[i] = arrowMask_.rgba[i+1] = arrowMask_.rgba[i+2] = 255;
            arrowMask_.rgba[i+3] = arrowMask_.rgba[i+3] > 48 ? 255 : 0;
        }
    }
    if (!frame_.rgba.empty())
        BuildFrameMetadata(frame_, frameColorGroups_, frameVisibleRadius_);
    loaded_ = true;
    return true;
}

const MinimapAssets::Image* MinimapAssets::Catalog::WorldMap(bool styled) const noexcept
{
    if (styled && !styledMap_.rgba.empty()) return &styledMap_;
    return worldMap_.rgba.empty() ? nullptr : &worldMap_;
}

const MinimapAssets::Image* MinimapAssets::Catalog::StyledMap() const noexcept
{
    return styledMap_.rgba.empty() ? nullptr : &styledMap_;
}

const MinimapAssets::Image* MinimapAssets::Catalog::PlayerArrow() const noexcept
{
    return playerArrow_.rgba.empty() ? nullptr : &playerArrow_;
}

const MinimapAssets::Image* MinimapAssets::Catalog::ArrowMask() const noexcept
{
    return arrowMask_.rgba.empty() ? nullptr : &arrowMask_;
}

const MinimapAssets::Image* MinimapAssets::Catalog::Frame() const noexcept
{
    return frame_.rgba.empty() ? nullptr : &frame_;
}

const MinimapAssets::Image* MinimapAssets::Catalog::SquareFrame() const noexcept
{
    return squareFrame_.rgba.empty() ? nullptr : &squareFrame_;
}

const MinimapAssets::Icon* MinimapAssets::Catalog::FindIcon(std::uint32_t key) const noexcept
{
    const auto found = std::find_if(icons_.begin(), icons_.end(),
        [key](const Icon& icon) { return icon.key == key; });
    return found == icons_.end() ? nullptr : &*found;
}

const std::vector<MinimapAssets::Icon>& MinimapAssets::Catalog::Icons() const noexcept
{
    return icons_;
}

const std::vector<MinimapAssets::StaticPoint>& MinimapAssets::Catalog::StaticPoints() const noexcept
{
    return staticPoints_;
}

const MinimapAssets::FogMask* MinimapAssets::Catalog::StaticFog() const noexcept
{
    return hasStaticFog_ ? &staticFog_ : nullptr;
}

const std::vector<MinimapAssets::FrameColorGroup>& MinimapAssets::Catalog::FrameColorGroups() const noexcept
{
    return frameColorGroups_;
}

bool MinimapAssets::Catalog::HasFrame() const noexcept
{
    return !frame_.rgba.empty();
}

float MinimapAssets::Catalog::FrameVisibleRadius() const noexcept
{
    return frameVisibleRadius_;
}

#include "minimap_core.h"
#include "marker_glow_policy.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <utility>

namespace
{
    constexpr float kPiTimesTwo = 6.28318530718f;
    constexpr std::int32_t kMinZoom = -3;
    constexpr std::int32_t kMaxZoom = 7;
    constexpr std::uint32_t kFogTileWidth = 32;
    constexpr std::size_t kFogTileBytes = 1024;
    constexpr std::uint32_t kQuestImportantKind = 0xA7CADC08u;
    constexpr std::uint32_t kQuestKind = 0xC52E92E5u;

    template <typename T>
    T ClampValue(T value, T low, T high)
    {
        return (std::max)(low, (std::min)(value, high));
    }
}

const MinimapCore::Settings& MinimapCore::CurrentSettings() const noexcept
{
    return settings_;
}

std::int32_t MinimapCore::PositionValue(Position position) noexcept
{
    return static_cast<std::int32_t>(position);
}

float MinimapCore::FixedToWorld(std::int64_t value) noexcept
{
    return static_cast<float>(static_cast<double>(value) * (1.0 / 4294967296.0));
}

MinimapCore::OrientationAngles MinimapCore::ResolveOrientation(Orientation orientation,
    float playerHeading, bool headingValid) noexcept
{
    const float heading = headingValid && std::isfinite(playerHeading) ? playerHeading : 0.0f;
    return orientation == Orientation::NorthUp ?
        OrientationAngles{ 0.0f, heading } : OrientationAngles{ heading, 0.0f };
}

bool MinimapCore::ValidPosition(Position value) noexcept
{
    return value >= Position::TopRight && value <= Position::BottomLeft;
}

bool MinimapCore::ValidOrientation(Orientation value) noexcept
{
    return value == Orientation::Rotating || value == Orientation::NorthUp;
}

void MinimapCore::UpdateSettings(const Settings& settings) noexcept
{
    settings_ = settings;
    if (!ValidPosition(settings_.position)) settings_.position = Position::BottomRight;
    if (!ValidOrientation(settings_.orientation)) settings_.orientation = Orientation::NorthUp;
    settings_.offset = ClampValue(settings_.offset, -1080, 1080);
    settings_.sampleStep = ClampValue(settings_.sampleStep, 1, 4);
    settings_.maxDrawnPoints = ClampValue(settings_.maxDrawnPoints, 8, 128);
    settings_.scalePercent = ClampValue(settings_.scalePercent, 50, 200);
    settings_.zoomStep = ClampValue(settings_.zoomStep, kMinZoom, kMaxZoom);
    settings_.mapLight = ClampValue(settings_.mapLight, 0, 100);
    settings_.headingSmoothingMs = ClampValue(settings_.headingSmoothingMs, 0, 250);
}

bool MinimapCore::LoadProductAssets(const MinimapAssets::Reader& reader)
{
    return assets_.Load(reader);
}

const MinimapAssets::Catalog& MinimapCore::ProductAssets() const noexcept
{
    return assets_;
}

void MinimapCore::ResetHeading() noexcept
{
    previousSessionGeneration_ = 0;
    previousHeadingAtMs_ = 0;
    previousHeadingClockDomain_ = 0;
    smoothedHeading_ = 0.0f;
    smoothedHeadingValid_ = false;
}

bool MinimapCore::IsFresh(const SnapshotMeta& meta, const SessionView& session) noexcept
{
    return meta.available && session.active && meta.sessionGeneration == session.generation &&
        meta.clockDomain != 0 && meta.clockDomain == session.clockDomain &&
        meta.publishedAtMonotonicMs <= session.nowMonotonicMs &&
        session.nowMonotonicMs - meta.publishedAtMonotonicMs <= meta.freshnessLimitMs;
}

bool MinimapCore::HasProductIconKey(std::uint32_t key) const noexcept
{
    return key > 0xFFFFu && assets_.FindIcon(key) != nullptr;
}

bool MinimapCore::IsSpecialMapMarkerKind(std::uint32_t kind) noexcept
{
    return kind == QuestImportantMarkerKind || kind == QuestMarkerKind;
}

bool MinimapCore::IsRuntimeMapMarkerKind(std::uint32_t kind) noexcept
{
    return kind == 1 || kind == 2 || kind == 3 || kind == 11 || kind == 12 || kind == 13;
}

bool MinimapCore::IsPersonalMapMarkerKind(std::uint32_t kind) noexcept
{
    return kind == 1 || kind == 2 || kind == 10 || kind == 11 || kind == 12;
}

void MinimapCore::ApplyMapMarkerPresentationFlags(WorldPoint& point) noexcept
{
    point.fogExempt = point.fogExempt || IsSpecialMapMarkerKind(point.kind);
    point.allowEdgeClip = point.allowEdgeClip || point.customPin || point.kind == 11 ||
        point.kind == 12 || point.kind == 13;
}

void MinimapCore::AppendUniqueMapMarkerPoint(std::vector<WorldPoint>& points,
    const WorldPoint& inputPoint)
{
    WorldPoint point = inputPoint;
    ApplyMapMarkerPresentationFlags(point);
    for (WorldPoint& existing : points)
    {
        const float dx = existing.x - point.x;
        const float dz = existing.z - point.z;
        if (dx * dx + dz * dz < 16.0f)
        {
            // Preserve baseline precedence: quest identity wins; an ordinary
            // marker replaces a pin while retaining its outline.
            const bool pinned = existing.customPin || point.customPin ||
                existing.kind == 11 || point.kind == 11;
            const bool navigation = existing.navigation || point.navigation;
            if ((existing.kind == 11 && point.kind != 11) ||
                IsSpecialMapMarkerKind(point.kind))
                existing = point;
            existing.navigation = navigation;
            existing.customPin = pinned && existing.kind != 11;
            ApplyMapMarkerPresentationFlags(existing);
            return;
        }
    }
    points.push_back(point);
}

std::uint32_t MinimapCore::ResolveProductMarkerIcon(const MapMarkerCandidate& marker) const noexcept
{
    const auto isKnownProductOrSpecial = [this](std::uint32_t key)
    {
        return IsSpecialMapMarkerKind(key) || HasProductIconKey(key);
    };

    // Waypoint IDs were authoritative in the original Shroudtopia feed when
    // the icon atlas contained that ID; other marker sources prioritize the
    // decoded marker type first.
    if (marker.sourceKind == 10 && isKnownProductOrSpecial(marker.preferredIconKey))
        return marker.preferredIconKey;
    if (isKnownProductOrSpecial(marker.markerType))
        return marker.markerType;
    if (isKnownProductOrSpecial(marker.preferredIconKey))
        return marker.preferredIconKey;
    if (isKnownProductOrSpecial(marker.fallbackIconKey))
        return marker.fallbackIconKey;

    const std::size_t candidateCount = (std::min)(
        static_cast<std::size_t>(marker.iconCandidateCount), MaxMarkerIconCandidates);
    for (std::size_t index = 0; index < candidateCount; ++index)
    {
        if (HasProductIconKey(marker.iconCandidates[index]))
            return marker.iconCandidates[index];
    }

    if (marker.fallbackIconKey != 0)
        return marker.fallbackIconKey;
    if (marker.markerType != 0)
        return marker.markerType;
    return marker.sourceKind;
}

bool MinimapCore::IsDrawableVisibleMapMarker(const MapMarkerCandidate& marker) const noexcept
{
    if (marker.visibility < 2 || !marker.hasWorldPosition)
        return false;
    const std::uint32_t kind = ResolveProductMarkerIcon(marker);
    return kind <= 0xFFFFu || IsSpecialMapMarkerKind(kind) || HasProductIconKey(kind);
}

bool MinimapCore::NormalizeMapMarkers(const MapMarkerInput& input,
    const SessionView& session, std::vector<WorldPoint>& output) const
{
    output.clear();
    const auto isUsable = [&session](const MapMarkerSnapshotView& view)
    {
        return IsFresh(view.meta, session) && (view.markers.size == 0 || view.markers.data != nullptr);
    };
    const auto appendUnique = [&output](const WorldPoint& point)
    {
        AppendUniqueMapMarkerPoint(output, point);
    };
    const auto asWorldPoint = [this](const MapMarkerCandidate& marker, std::uint32_t kind)
    {
        WorldPoint point{};
        point.x = marker.worldX;
        point.z = marker.worldZ;
        point.kind = kind;
        point.customPin = marker.customPin;
        point.identity = marker.identity;
        return point;
    };

    if (input.worldMapLayoutSupported && input.showWorldMarkers)
    {
        if (!isUsable(input.worldMap))
            return false;
        for (std::size_t index = 0; index < input.worldMap.markers.size; ++index)
        {
            const MapMarkerCandidate& marker = input.worldMap.markers.data[index];
            if (!marker.hasWorldPosition || !std::isfinite(marker.worldX) ||
                !std::isfinite(marker.worldZ))
                continue;
            const std::uint32_t key = marker.sourceKind;
            if (key == WorldMapPingKey && (input.liveMarkerLayoutSupported || !input.showPings))
                continue;
            const std::uint32_t kind = marker.customPin ? 11 :
                key == WorldMapFlameAltarKey ? 31 : key == WorldMapPingKey ? 13 :
                key == 0 ? 12 : IsSpecialMapMarkerKind(key) ? key :
                HasProductIconKey(key) ? key : 55;
            WorldPoint point = asWorldPoint(marker, kind);
            point.navigation = key == WorldMapFlameAltarKey;
            appendUnique(point);
        }
        return true; // An empty authoritative snapshot must not revive fallback POIs.
    }

    const bool waypointsUsable = !input.liveMarkerLayoutSupported && isUsable(input.waypoints);
    const bool nearbyUsable = isUsable(input.nearby);
    const bool visibleUsable = isUsable(input.visibleMap);
    if (!waypointsUsable && !nearbyUsable && !visibleUsable)
        return false;

    std::vector<WorldPoint> visiblePoints;
    if (visibleUsable)
    {
        visiblePoints.reserve(input.visibleMap.markers.size);
        for (std::size_t index = 0; index < input.visibleMap.markers.size; ++index)
        {
            const MapMarkerCandidate& marker = input.visibleMap.markers.data[index];
            if (!IsDrawableVisibleMapMarker(marker) || !std::isfinite(marker.worldX) ||
                !std::isfinite(marker.worldZ))
                continue;
            const std::uint32_t kind = ResolveProductMarkerIcon(marker);
            visiblePoints.push_back(asWorldPoint(marker, kind));
        }
    }

    if (waypointsUsable)
    {
        for (std::size_t index = 0; index < input.waypoints.markers.size; ++index)
        {
            const MapMarkerCandidate& marker = input.waypoints.markers.data[index];
            if (!marker.hasWorldPosition || !std::isfinite(marker.worldX) ||
                !std::isfinite(marker.worldZ))
                continue;
            WorldPoint point = asWorldPoint(marker, ResolveProductMarkerIcon(marker));
            point.navigation = true;
            appendUnique(point);
        }
    }

    if (nearbyUsable)
    {
        for (std::size_t index = 0; index < input.nearby.markers.size; ++index)
        {
            const MapMarkerCandidate& marker = input.nearby.markers.data[index];
            if (!marker.hasWorldPosition || !std::isfinite(marker.worldX) ||
                !std::isfinite(marker.worldZ))
                continue;
            const std::uint32_t kind = ResolveProductMarkerIcon(marker);
            if (!IsRuntimeMapMarkerKind(marker.sourceKind) && kind <= 0xFFFFu)
                continue;
            if (!visiblePoints.empty() && !IsPersonalMapMarkerKind(marker.sourceKind))
            {
                bool hasMatchingVisibleMarker = false;
                for (const WorldPoint& visible : visiblePoints)
                {
                    const float dx = visible.x - marker.worldX;
                    const float dz = visible.z - marker.worldZ;
                    if (dx * dx + dz * dz > 56.0f * 56.0f)
                        continue;
                    if (kind <= 0xFFFFu || visible.kind == kind)
                    {
                        hasMatchingVisibleMarker = true;
                        break;
                    }
                }
                if (!hasMatchingVisibleMarker)
                    continue;
            }
            appendUnique(asWorldPoint(marker, kind));
        }
    }

    for (const WorldPoint& point : visiblePoints)
        appendUnique(point);
    return true;
}

float MinimapCore::SampleFog(const FogView& fog, float worldX, float worldZ) noexcept
{
    if (!fog.enabled || fog.columns == 0 || fog.rows == 0 || fog.worldWidth <= 0.0f ||
        fog.worldHeight <= 0.0f || fog.tiles.data == nullptr || !std::isfinite(worldX) ||
        !std::isfinite(worldZ) || worldX < 0.0f || worldZ < 0.0f ||
        worldX > fog.worldWidth || worldZ > fog.worldHeight)
        return 0.0f;

    const std::uint32_t pixelWidth = fog.columns * kFogTileWidth;
    const std::uint32_t pixelHeight = fog.rows * kFogTileWidth;
    if (pixelWidth == 0 || pixelHeight == 0)
        return 0.0f;
    const std::size_t requiredBytes = static_cast<std::size_t>(fog.columns) * fog.rows * kFogTileBytes;
    if (fog.tiles.size < requiredBytes)
        return 0.0f;

    const float fx = ClampValue(worldX * 0.125f - 0.5f, 0.0f, static_cast<float>(pixelWidth - 1));
    const float fy = ClampValue((fog.worldHeight - worldZ) * 0.125f - 0.5f,
        0.0f, static_cast<float>(pixelHeight - 1));
    const auto x0 = static_cast<std::uint32_t>(fx);
    const auto y0 = static_cast<std::uint32_t>(fy);
    const auto x1 = (std::min)(x0 + 1, pixelWidth - 1);
    const auto y1 = (std::min)(y0 + 1, pixelHeight - 1);
    const float tx = fx - static_cast<float>(x0);
    const float ty = fy - static_cast<float>(y0);
    const auto sample = [&](std::uint32_t x, std::uint32_t y)
    {
        const std::size_t index = (static_cast<std::size_t>(y / kFogTileWidth) * fog.columns +
            x / kFogTileWidth) * kFogTileBytes + (y % kFogTileWidth) * kFogTileWidth +
            x % kFogTileWidth;
        return index < fog.tiles.size ? fog.tiles.data[index] / 255.0f : 0.0f;
    };
    return (sample(x0, y0) * (1.0f - tx) + sample(x1, y0) * tx) * (1.0f - ty) +
        (sample(x0, y1) * (1.0f - tx) + sample(x1, y1) * tx) * ty;
}

void MinimapCore::ApplyExplorationFog(float& red, float& green, float& blue,
    float revealed) noexcept
{
    red = 0.30f + (red - 0.30f) * revealed;
    green = 0.31f + (green - 0.31f) * revealed;
    blue = 0.28f + (blue - 0.28f) * revealed;
}

bool MinimapCore::ShouldHideWorldPoint(const WorldPoint& point, const FogView& fog) noexcept
{
    if (!fog.enabled || point.navigation || point.customPin || point.fogExempt ||
        point.kind == 10 || point.kind == 11 || point.kind == 13 ||
        point.kind == kQuestImportantKind || point.kind == kQuestKind)
        return false;
    return SampleFog(fog, point.x, point.z) < 0.5f;
}

void MinimapCore::LimitWorldPoints(WorldPoint* points, std::size_t count,
    float centerWorldX, float centerWorldZ, std::int32_t maxPoints)
{
    if (points == nullptr || count == 0)
        return;
    const std::size_t limit = static_cast<std::size_t>(ClampValue(maxPoints, 8, 128));
    if (count <= limit)
        return;
    std::stable_sort(points, points + count, [centerWorldX, centerWorldZ](const WorldPoint& left,
        const WorldPoint& right)
    {
        const float leftDx = left.x - centerWorldX;
        const float leftDz = left.z - centerWorldZ;
        const float rightDx = right.x - centerWorldX;
        const float rightDz = right.z - centerWorldZ;
        return leftDx * leftDx + leftDz * leftDz < rightDx * rightDx + rightDz * rightDz;
    });
}

bool MinimapCore::ProjectWorld(float worldX, float worldZ, float centerWorldX,
    float centerWorldZ, float unitsPerPixel, float headingRadians,
    std::int32_t centerPixelX, std::int32_t centerPixelY, std::int32_t radius,
    ProjectedPoint& output, bool square) noexcept
{
    if (!std::isfinite(worldX) || !std::isfinite(worldZ) ||
        !std::isfinite(centerWorldX) || !std::isfinite(centerWorldZ) ||
        !std::isfinite(unitsPerPixel) || unitsPerPixel <= 0.0f ||
        !std::isfinite(headingRadians) || radius <= 18)
        return false;

    const float dx = (worldX - centerWorldX) / unitsPerPixel;
    const float dz = (worldZ - centerWorldZ) / unitsPerPixel;
    const float cosHeading = std::cos(headingRadians);
    const float sinHeading = std::sin(headingRadians);
    const float northUpX = dx;
    const float northUpY = -dz;
    float screenX = cosHeading * northUpX + sinHeading * northUpY;
    float screenY = -sinHeading * northUpX + cosHeading * northUpY;
    const float distance = square ? (std::max)(std::abs(screenX), std::abs(screenY)) : std::sqrt(dx * dx + dz * dz);
    output.clipped = distance > static_cast<float>(radius - 18);
    if (output.clipped && distance > 0.01f)
    {
        const float scale = static_cast<float>(radius - 18) / distance;
        screenX *= scale;
        screenY *= scale;
    }

    output.x = centerPixelX + static_cast<std::int32_t>(screenX);
    output.y = centerPixelY + static_cast<std::int32_t>(screenY);
    return true;
}

void MinimapCore::ApplyMapLighting(float& red, float& green, float& blue,
    float distance, std::int32_t light) noexcept
{
    const float strength = static_cast<float>(ClampValue(light, 0, 100)) / 100.0f;
    const float lift = strength * 0.62f;
    const float style = (std::min)(1.0f, strength / 0.55f);
    red += (1.0f - red) * lift;
    green = (green + (1.0f - green) * lift) * (1.0f - 0.035f * style);
    blue = (blue + (1.0f - blue) * lift) * (1.0f - 0.115f * style);
    const float vignette = (1.02f - 0.01f * style) - (0.34f - 0.24f * style) * distance * distance;
    red = ClampValue(red * vignette + 0.004f, 0.0f, 1.0f);
    green = ClampValue(green * vignette + 0.004f, 0.0f, 1.0f);
    blue = ClampValue(blue * vignette + 0.004f, 0.0f, 1.0f);
}

std::int32_t MinimapCore::ScaleOffset(std::int32_t value, std::uint32_t height) noexcept
{
    const double scaled = static_cast<double>(value) * height / 1080.0;
    const auto rounded = static_cast<std::int64_t>(std::llround(scaled));
    return static_cast<std::int32_t>(ClampValue<std::int64_t>(rounded,
        (std::numeric_limits<std::int32_t>::min)(), (std::numeric_limits<std::int32_t>::max)()));
}

std::int32_t MinimapCore::ComputeCenterX(const Viewport& viewport, std::int32_t radius,
    std::int32_t margin, std::int32_t frameHalf, Position position) noexcept
{
    const std::int32_t inset = (std::max)(margin, frameHalf - radius + 8) + radius;
    const bool left = position == Position::TopLeft || position == Position::MiddleLeft ||
        position == Position::BottomLeft;
    return left ? inset : static_cast<std::int32_t>(viewport.width) - inset;
}

std::int32_t MinimapCore::ComputeCenterY(const Viewport& viewport, std::int32_t radius,
    std::int32_t margin, std::int32_t footer, std::int32_t frameTop,
    std::int32_t offset, Position position) noexcept
{
    const std::int32_t screenHeight = static_cast<std::int32_t>(viewport.height);
    const std::int32_t top = (std::max)(margin, screenHeight / 9 + 20) + radius + frameTop;
    const std::int32_t bottom = screenHeight - margin - radius;
    const std::int32_t safeTop = radius + frameTop + 8;
    const std::int32_t safeBottom = (std::max)(safeTop,
        screenHeight - radius - 8 - (std::max)(footer, frameTop));
    std::int32_t center = bottom;
    const auto vertical = static_cast<std::int32_t>(position) % 3;
    if (vertical == 0) center = top;
    else if (vertical == 1) center = screenHeight / 2;
    center -= ScaleOffset(offset, viewport.height);
    return ClampValue(center, safeTop, safeBottom);
}

float MinimapCore::SmoothHeading(float heading, bool valid, const SessionView& session)
{
    const bool reset = !valid || !smoothedHeadingValid_ ||
        previousSessionGeneration_ != session.generation ||
        previousHeadingClockDomain_ != session.clockDomain ||
        session.nowMonotonicMs < previousHeadingAtMs_ ||
        session.nowMonotonicMs - previousHeadingAtMs_ > 1000 ||
        settings_.headingSmoothingMs == 0;
    if (reset)
        smoothedHeading_ = valid ? heading : 0.0f;
    else
    {
        const float delta = std::remainder(heading - smoothedHeading_, kPiTimesTwo);
        const auto elapsed = session.nowMonotonicMs - previousHeadingAtMs_;
        const float alpha = 1.0f - std::exp(-static_cast<float>(elapsed) /
            static_cast<float>(settings_.headingSmoothingMs));
        smoothedHeading_ = std::remainder(smoothedHeading_ + delta * alpha, kPiTimesTwo);
    }
    smoothedHeadingValid_ = valid;
    previousSessionGeneration_ = session.generation;
    previousHeadingAtMs_ = session.nowMonotonicMs;
    previousHeadingClockDomain_ = session.clockDomain;
    return smoothedHeading_;
}

float MinimapCore::SmoothHeadingForFrame(float heading, bool valid, const SessionView& session)
{
    if (!std::isfinite(heading))
        valid = false;
    return SmoothHeading(heading, valid, session);
}

void MinimapCore::AppendRectangle(std::int32_t x, std::int32_t y,
    std::int32_t width, std::int32_t height, std::uint32_t rgba)
{
    if (width <= 0 || height <= 0 || presentationViewport_.width == 0 ||
        presentationViewport_.height == 0)
        return;
    // Clip only after the shared widget transform; clipping logical geometry
    // here cuts off the unscaled frame at small, edge-anchored sizes.
    rectangles_.push_back({x,y,width,height,rgba});
}

void MinimapCore::EmitIcon(DrawSink& sink, const IconCommand& command)
{
    icons_.clear();
    icons_.push_back(command);
    LowerIcons(sink);
}

void MinimapCore::LowerIcons(DrawSink& sink)
{
    const auto color = [](float red, float green, float blue, float alpha = 1.0f)
    {
        const auto byte = [](float value)
        {
            return static_cast<std::uint32_t>(ClampValue(
                static_cast<int>(std::lround(value * 255.0f)), 0, 255));
        };
        return (byte(red) << 24) | (byte(green) << 16) | (byte(blue) << 8) | byte(alpha);
    };
    const auto textureView = [](const MinimapAssets::Image& image)
    {
        return MinimapRenderApi::TextureView{ image.resourceId, image.revision,
            image.width, image.height, image.rgba.data(), image.rgba.size(), nullptr, 0 };
    };
    const auto emitTexture = [&](const MinimapRenderApi::TextureView& texture,
        std::int32_t x, std::int32_t y, std::int32_t width, std::int32_t height,
        float rotation, std::uint32_t tint, std::int32_t clipX = 0,
        std::int32_t clipY = 0, std::int32_t clipRadius = 0,
        const std::uint8_t* mask = nullptr, std::size_t maskBytes = 0)
    {
        if (texture.width == 0 || texture.height == 0 || texture.rgba == nullptr ||
            width <= 0 || height <= 0)
            return;
        TextureCommand command{};
        command.texture = texture;
        command.texture.coverageMask = mask;
        command.texture.coverageMaskBytes = maskBytes;
        command.sourceWidth = texture.width;
        command.sourceHeight = texture.height;
        command.x = x;
        command.y = y;
        command.width = width;
        command.height = height;
        command.clipCenterX = clipX;
        command.clipCenterY = clipY;
        command.clipRadius = clipRadius;
        command.rotationRadians = rotation;
        command.tintRgba = tint;
        command.squareClip = settings_.square;
        textures_.push_back(command);
    };
    const auto emitTextureAt = [&](const MinimapAssets::Image* image,
        std::int32_t centerX, std::int32_t centerY, std::int32_t width,
        std::int32_t height, float rotation, std::uint32_t tint,
        std::int32_t clipRadius = 0)
    {
        if (image == nullptr) return;
        emitTexture(textureView(*image), centerX - width / 2, centerY - height / 2,
            width, height, rotation, tint, centerX, centerY, clipRadius);
    };
    const auto fillDiamond = [&](int x, int y, int extent, std::uint32_t rgba)
    {
        for (int dy = -extent; dy <= extent; ++dy)
        {
            const int half = extent - std::abs(dy);
            AppendRectangle(x - half, y + dy, half * 2 + 1, 1, rgba);
        }
    };
    const auto diamondOutline = [&](int x, int y, int extent, std::uint32_t rgba)
    {
        for (int dy = -extent; dy <= extent; ++dy)
        {
            const int outer = extent - std::abs(dy);
            const int inner = extent - 3 - std::abs(dy);
            if (inner < 0)
                AppendRectangle(x - outer, y + dy, outer * 2 + 1, 1, rgba);
            else
            {
                AppendRectangle(x - outer, y + dy, outer - inner, 1, rgba);
                AppendRectangle(x + inner + 1, y + dy, outer - inner, 1, rgba);
            }
        }
    };
    const auto ringBand = [&](int cx, int cy, int outerRadius, int innerRadius,
        int stripHeight, std::uint32_t rgba)
    {
        outerRadius = (std::max)(0, outerRadius);
        innerRadius = (std::max)(0, innerRadius);
        stripHeight = (std::max)(1, stripHeight);
        if (outerRadius <= innerRadius) outerRadius = innerRadius + 1;
        const int outerSq = outerRadius * outerRadius;
        const int innerSq = innerRadius * innerRadius;
        for (int dy = -outerRadius; dy <= outerRadius; dy += stripHeight)
        {
            const int sampleY = (std::min)(outerRadius, dy + stripHeight / 2);
            const int outerHalf = static_cast<int>(std::sqrt(static_cast<float>(
                (std::max)(0, outerSq - sampleY * sampleY))));
            const int innerHalf = std::abs(sampleY) < innerRadius ?
                static_cast<int>(std::sqrt(static_cast<float>(
                    (std::max)(0, innerSq - sampleY * sampleY)))) : -1;
            if (innerHalf <= 0)
                AppendRectangle(cx - outerHalf, cy + dy, outerHalf * 2 + 1, stripHeight, rgba);
            else
            {
                AppendRectangle(cx - outerHalf, cy + dy, (std::max)(1, outerHalf - innerHalf), stripHeight, rgba);
                AppendRectangle(cx + innerHalf, cy + dy, (std::max)(1, outerHalf - innerHalf), stripHeight, rgba);
            }
        }
    };
    const auto fillCircle = [&](int cx, int cy, int radius, int stripHeight,
        std::uint32_t rgba)
    {
        if (radius <= 0) return;
        stripHeight = (std::max)(1, stripHeight);
        const int radiusSquared = radius * radius;
        for (int dy = -radius; dy <= radius; dy += stripHeight)
        {
            const int sampleY = (std::min)(radius, dy + stripHeight / 2);
            const int halfWidth = static_cast<int>(std::sqrt(static_cast<float>(
                (std::max)(0, radiusSquared - sampleY * sampleY))));
            AppendRectangle(cx - halfWidth, cy + dy, halfWidth * 2 + 1, stripHeight, rgba);
        }
    };
    const auto drawFreeLine = [&](int x0, int y0, int x1, int y1, int size,
        std::uint32_t rgba)
    {
        const int steps = (std::max)(1, (std::max)(std::abs(x1 - x0), std::abs(y1 - y0)));
        const int half = (std::max)(1, size / 2);
        for (int step = 0; step <= steps; step += (std::max)(1, half))
        {
            const float t = static_cast<float>(step) / static_cast<float>(steps);
            const int x = static_cast<int>(static_cast<float>(x0) + static_cast<float>(x1 - x0) * t);
            const int y = static_cast<int>(static_cast<float>(y0) + static_cast<float>(y1 - y0) * t);
            AppendRectangle(x - half, y - half, half * 2 + 1, half * 2 + 1, rgba);
        }
    };
    const auto compassLetter = [&](char letter, int x, int y, int size, std::uint32_t rgba)
    {
        const int width = (std::max)(10, size);
        const int height = (std::max)(14, size + 4);
        const int thickness = (std::max)(2, size / 6);
        const int left = x - width / 2;
        const int top = y - height / 2;
        const int right = left + width;
        const int bottom = top + height;
        const int middleY = y;
        switch (letter)
        {
        case 'N':
            AppendRectangle(left, top, thickness, height, rgba);
            AppendRectangle(right - thickness, top, thickness, height, rgba);
            drawFreeLine(left + thickness, bottom - 1, right - thickness, top,
                thickness, rgba);
            break;
        case 'E':
            AppendRectangle(left, top, thickness, height, rgba);
            AppendRectangle(left, top, width, thickness, rgba);
            AppendRectangle(left, middleY - thickness / 2, width - 2, thickness, rgba);
            AppendRectangle(left, bottom - thickness, width, thickness, rgba);
            break;
        case 'S':
            AppendRectangle(left + 1, top, width - 1, thickness, rgba);
            AppendRectangle(left, top, thickness, height / 2, rgba);
            AppendRectangle(left + 1, middleY - thickness / 2, width - 1, thickness, rgba);
            AppendRectangle(right - thickness, middleY, thickness, height / 2, rgba);
            AppendRectangle(left, bottom - thickness, width - 1, thickness, rgba);
            break;
        case 'W':
            drawFreeLine(left, top, left + width / 4, bottom, thickness, rgba);
            drawFreeLine(left + width / 4, bottom, x, top + height / 3, thickness, rgba);
            drawFreeLine(x, top + height / 3, left + width * 3 / 4, bottom, thickness, rgba);
            drawFreeLine(left + width * 3 / 4, bottom, right, top, thickness, rgba);
            break;
        }
    };
    const auto compassBadge = [&](int x, int y, char letter)
    {
        fillDiamond(x + 2, y + 3, 17, color(0.0f, 0.0f, 0.0f, 0.58f));
        fillDiamond(x, y, 16, color(0.76f, 0.57f, 0.30f));
        fillDiamond(x, y, 13, color(0.080f, 0.062f, 0.044f));
        fillCircle(x, y, 9, 2, color(0.82f, 0.63f, 0.34f));
        fillCircle(x, y, 7, 2, color(0.026f, 0.024f, 0.022f));
        compassLetter(letter, x, y + 1, letter == 'W' ? 13 : 12,
            color(0.96f, 0.86f, 0.63f));
    };
    const auto rimJewel = [&](int x, int y)
    {
        fillCircle(x + 1, y + 1, 7, 2, color(0.0f, 0.0f, 0.0f, 0.50f));
        fillDiamond(x, y, 6, color(0.76f, 0.56f, 0.27f));
        fillDiamond(x, y, 4, color(0.045f, 0.115f, 0.125f));
        fillDiamond(x, y, 3, color(0.32f, 0.90f, 0.96f));
        fillDiamond(x, y, 1, color(0.86f, 1.0f, 1.0f));
    };
    const auto frameBase = [&](int cx, int cy, int radius)
    {
        ringBand(cx + 2, cy + 3, radius + 15, radius + 2, 4, color(0.0f, 0.0f, 0.0f, 0.50f));
        ringBand(cx, cy, radius + 13, radius + 1, 3, color(0.016f, 0.015f, 0.014f));
        ringBand(cx, cy, radius + 13, radius + 12, 2, color(0.45f, 0.32f, 0.17f));
        ringBand(cx, cy, radius + 11, radius + 6, 2, color(0.086f, 0.072f, 0.054f));
        ringBand(cx, cy, radius + 6, radius + 5, 2, color(0.28f, 0.20f, 0.11f));
        ringBand(cx, cy, radius + 3, radius + 1, 2, color(0.026f, 0.025f, 0.023f));
    };
    const auto frameOverlay = [&](int cx, int cy, int radius)
    {
        ringBand(cx, cy, radius + 14, radius + 13, 2, color(0.90f, 0.71f, 0.38f));
        ringBand(cx, cy, radius + 11, radius + 10, 2, color(0.25f, 0.17f, 0.085f));
        ringBand(cx, cy, radius + 5, radius + 4, 2, color(0.76f, 0.56f, 0.28f));
        ringBand(cx, cy, radius + 1, radius, 2, color(0.96f, 0.78f, 0.45f));
        ringBand(cx, cy, radius - 6, radius - 8, 2, color(0.040f, 0.045f, 0.043f));
        ringBand(cx, cy, radius - 40, radius - 41, 2, color(0.45f, 0.41f, 0.32f));
        constexpr float pi = 3.14159265358979323846f;
        for (int index = 0; index < 32; ++index)
        {
            const bool cardinal = index % 8 == 0;
            const bool major = index % 4 == 0;
            const float angle = static_cast<float>(index) / 32.0f * 2.0f * pi;
            const int inner = cardinal ? radius + 2 : (major ? radius + 5 : radius + 8);
            const int outer = radius + 11;
            const int x0 = cx + static_cast<int>(std::sin(angle) * inner);
            const int y0 = cy - static_cast<int>(std::cos(angle) * inner);
            const int x1 = cx + static_cast<int>(std::sin(angle) * outer);
            const int y1 = cy - static_cast<int>(std::cos(angle) * outer);
            const int steps = (std::max)(1, (std::max)(std::abs(x1 - x0), std::abs(y1 - y0)));
            const auto rgba = color(major ? 0.70f : 0.46f, major ? 0.52f : 0.34f,
                major ? 0.28f : 0.17f);
            for (int step = 0; step <= steps; step += (cardinal ? 1 : 2))
            {
                const float t = static_cast<float>(step) / steps;
                AppendRectangle(static_cast<int>(x0 + (x1 - x0) * t),
                    static_cast<int>(y0 + (y1 - y0) * t), cardinal ? 2 : 1, 1, rgba);
            }
        }
        const int badge = radius + 13;
        compassBadge(cx, cy - badge, 'N');
        compassBadge(cx + badge, cy, 'E');
        compassBadge(cx, cy + badge, 'S');
        compassBadge(cx - badge, cy, 'W');
        const int jewel = radius + 9;
        for (const float angle : { pi * 0.25f, pi * 0.75f, pi * 1.25f, pi * 1.75f })
        {
            const int x = cx + static_cast<int>(std::sin(angle) * jewel);
            const int y = cy - static_cast<int>(std::cos(angle) * jewel);
            rimJewel(x, y);
        }
    };
    const auto fallbackPoint = [&](const IconCommand& icon)
    {
        const int extent = icon.clipped ? 5 : 7;
        if (icon.iconKey == 11)
        {
            fillDiamond(icon.x, icon.y, extent, color(0.92f, 0.18f, 0.14f));
            AppendRectangle(icon.x - 1, icon.y - extent, 2, extent * 2, color(0.97f, 0.94f, 0.86f));
            AppendRectangle(icon.x + 1, icon.y - extent, extent, extent, color(0.96f, 0.16f, 0.12f));
        }
        else if (icon.iconKey == 12)
        {
            fillDiamond(icon.x, icon.y, 5, color(0.99f, 0.97f, 0.90f));
            fillDiamond(icon.x, icon.y, 3, color(0.30f, 0.66f, 0.96f));
        }
        else if (icon.iconKey == 13)
            fillDiamond(icon.x, icon.y, extent, color(0.20f, 0.82f, 0.32f));
        else
            fillDiamond(icon.x, icon.y, extent,
                icon.iconKey == kQuestImportantKind ? color(1.0f, 0.74f, 0.10f) :
                icon.iconKey == kQuestKind ? color(1.0f, 0.86f, 0.18f) : color(0.30f, 0.88f, 1.0f));
    };
    const auto drawSkull = [&](int x, int y)
    {
        static constexpr const char* skull[] = {
            "   #######   ", " ########### ", "#############", "#############",
            "###  ###  ###", "##   ###   ##", "##   ###   ##", "#############",
            " #### # #### ", "  #########  ", "   # # # #   ", "   #######   "
        };
        const auto dark = color(0.05f, 0.04f, 0.035f);
        const auto bone = color(1.0f, 0.18f, 0.16f);
        for (int row = 0; row < 12; ++row)
            for (int col = 0; col < 13; ++col)
                if (skull[row][col] == '#')
                {
                    AppendRectangle(x + col - 7, y + row - 7, 3, 3, dark);
                    AppendRectangle(x + col - 6, y + row - 6, 1, 1, bone);
                }
    };
    const auto drawWeather = [&](int cx, int cy, std::uint8_t kind, bool daytime, bool daylightKnown)
    {
        const auto sunColor = color(daytime ? 1.0f : 0.74f, daytime ? 0.78f : 0.88f,
            daytime ? 0.30f : 0.98f);
        const auto cloudColor = color(0.75f, 0.82f, 0.87f);
        const auto detailColor = color(0.60f, 0.85f, 1.0f);
        for (int y = -12; y <= 12; ++y)
            for (int x = -14; x <= 14; ++x)
            {
                const bool clear = kind == 0;
                const int sx = clear ? x : x + 5, sy = clear ? y : y + 4;
                const int d = sx * sx + sy * sy;
                const bool sun = d <= 16 || (d >= 36 && d <= 72 &&
                    (std::abs(sx) <= 1 || std::abs(sy) <= 1 ||
                     std::abs(std::abs(sx) - std::abs(sy)) <= 1));
                const bool moon = d <= 49 && (sx - 3) * (sx - 3) + (sy + 2) * (sy + 2) > 36;
                if (daylightKnown && (daytime ? sun : moon))
                    AppendRectangle(cx + x, cy + y, 1, 1, sunColor);
                if (clear) continue;
                const bool cloud = (y >= -1 && y <= 3 && x >= -7 && x <= 12) ||
                    (x + 2) * (x + 2) + (y + 2) * (y + 2) <= 16 ||
                    (x - 5) * (x - 5) + (y + 2) * (y + 2) <= 25;
                if (cloud) AppendRectangle(cx + x, cy + y, 1, 1, cloudColor);
                bool detail = false;
                if (kind == 1)
                    detail = y >= 6 && y <= 11 && x >= -6 && x <= 11 &&
                        ((x + y / 2) % 6 == 0 || (x + y / 2) % 6 == 1);
                else if (kind == 2)
                    for (int flakeX : { -4, 7 })
                    {
                        const int dx = x - flakeX, dy = y - 8;
                        detail |= std::abs(dx) <= 3 && std::abs(dy) <= 3 &&
                            (dx == 0 || dy == 0 || std::abs(dx) == std::abs(dy));
                    }
                else if (kind == 3)
                {
                    const int dx = x - 8, dy = y - 8;
                    detail = (x >= -10 && x <= 1 && (y == 7 || y == 10)) ||
                        (std::abs(dx) <= 3 && std::abs(dy) <= 3 &&
                         (dx == 0 || dy == 0 || std::abs(dx) == std::abs(dy)));
                }
                if (detail) AppendRectangle(cx + x, cy + y, 1, 1, detailColor);
            }
    };
    const auto drawWeatherLabel = [&](int x, int cy, std::uint8_t kind)
    {
        static constexpr char letters[] = "ABCDEILNORSWZ";
        static constexpr std::uint8_t glyphs[][7] = {
            {14,17,17,31,17,17,17}, {30,17,17,30,17,17,30}, {14,17,16,16,16,17,14},
            {30,17,17,17,17,17,30}, {31,16,16,30,16,16,31}, {14,4,4,4,4,4,14},
            {16,16,16,16,16,16,31}, {17,25,25,21,19,19,17}, {14,17,17,17,17,17,14},
            {30,17,17,30,20,18,17}, {15,16,16,14,1,1,30}, {17,17,17,21,21,21,10},
            {31,1,2,4,8,16,31}
        };
        static constexpr const char* names[] = { "CLEAR", "RAIN", "SNOW", "BLIZZARD" };
        if (kind > 3) return;
        const char* name = names[kind];
        const auto ink = color(0.96f, 0.89f, 0.69f);
        for (int i = 0; name[i]; ++i)
        {
            const char* letter = std::strchr(letters, name[i]);
            if (letter == nullptr) continue;
            for (int y = 0; y < 7; ++y)
                for (int bit = 0; bit < 5; ++bit)
                    if (glyphs[letter - letters][y] & (1 << (4 - bit)))
                        AppendRectangle(x + i * 12 + bit * 2, cy - 7 + y * 2, 2, 2, ink);
        }
    };
    const auto clockPanel = [&](const IconCommand& icon)
    {
        const bool hasTime = icon.showClock && icon.clockMinuteOfDay >= 0 && icon.clockMinuteOfDay < 1440;
        const bool hasWeather = icon.showWeather && icon.weatherKind <= 3;
        if (!hasTime && !hasWeather) return;
        const int cx = icon.x, cy = icon.y;
        const int extraWidth = settings_.square ? 50 : hasTime && hasWeather ? 50 : hasWeather ? 12 : 0;
        const int timeX = hasWeather ? cx - 72 : cx + 7;
        const auto plate = [&](int halfWidth, int halfHeight, float red, float green, float blue)
        {
            halfWidth += extraWidth;
            const auto rgba = color(red, green, blue);
            for (int y = -halfHeight; y <= halfHeight; ++y)
            {
                const int cut = (std::max)(0, std::abs(y) - halfHeight + 7);
                AppendRectangle(cx - halfWidth + cut, cy + y,
                    2 * (halfWidth - cut) + 1, 1, rgba);
            }
        };
        plate(74, 18, 0.025f, 0.022f, 0.018f);
        plate(72, 16, 0.65f, 0.48f, 0.25f);
        plate(71, 15, 0.23f, 0.17f, 0.09f);
        plate(69, 13, 0.76f, 0.59f, 0.32f);
        plate(68, 12, 0.032f, 0.042f, 0.043f);
        rimJewel(cx - 72 - extraWidth, cy);
        rimJewel(cx + 72 + extraWidth, cy);
        if (hasTime)
        {
            static constexpr std::uint8_t digits[10][7] = {
                {14,17,19,21,25,17,14}, {4,12,4,4,4,4,14}, {14,17,1,2,4,8,31},
                {30,1,1,14,1,1,30}, {2,6,10,18,31,2,2}, {31,16,16,30,1,1,30},
                {14,16,16,30,17,17,14}, {31,1,2,4,8,8,8}, {14,17,17,14,17,17,14},
                {14,17,17,15,1,1,14}
            };
            const int hours = icon.clockMinuteOfDay / 60, minutes = icon.clockMinuteOfDay % 60;
            const int values[5] = { hours / 10, hours % 10, -1, minutes / 10, minutes % 10 };
            const auto ink = color(0.96f, 0.89f, 0.69f);
            for (int i = 0; i < 5; ++i)
                for (int y = 0; y < 7; ++y)
                    for (int x = 0; x < 5; ++x)
                    {
                        const bool lit = values[i] < 0 ? (x == 2 && (y == 2 || y == 5)) :
                            (digits[values[i]][y] & (1 << (4 - x))) != 0;
                        if (lit) AppendRectangle(timeX - 29 + i * 12 + x * 2,
                            cy - 7 + y * 2, 2, 2, ink);
                    }
            if (!hasWeather) drawWeather(cx - 44, cy, 0, icon.daytime, icon.showClock);
        }
        if (hasWeather)
        {
            if (hasTime) AppendRectangle(cx - 32, cy - 7, 1, 14, color(0.38f, 0.30f, 0.17f));
            const int weatherX = hasTime ? cx - 10 : cx - 58;
            drawWeather(weatherX, cy, icon.weatherKind, icon.daytime, icon.showClock);
            drawWeatherLabel(weatherX + 26, cy, icon.weatherKind);
        }
    };

    const auto glow = [&](const IconCommand& icon, TextureCommand::Effect effect,
        float extent, MinimapArrowGlow::Color ink, float opacity, bool arrow)
    {
        static constexpr std::uint8_t white[] = {255,255,255,255};
        TextureCommand c{};
        const auto* mask = assets_.ArrowMask();
        if (arrow && mask == nullptr) return;
        c.texture = arrow ? textureView(*mask) : MinimapRenderApi::TextureView{7,1,1,1,white,4,nullptr,0};
        const int half = static_cast<int>(std::ceil((arrow ? extent * .5f : extent) + 3.0f));
        c.x=icon.x-half; c.y=icon.y-half; c.width=c.height=half*2;
        c.clipCenterX=icon.centerX; c.clipCenterY=icon.centerY;
        c.clipRadius=icon.kind==IconKind::PlayerArrow ? (std::max)(1,icon.radius-18) : icon.radius;
        c.rotationRadians=arrow ? icon.headingRadians : 0.0f;
        c.tintRgba=color(ink.red,ink.green,ink.blue,opacity);
        c.effect=effect; c.bodyExtent=extent; c.haloRadius=3.0f; c.squareClip=settings_.square;
        sink.DrawTextures(&c,1);
    };
    for (const IconCommand& icon : icons_)
    {
        rectangles_.clear();
        textures_.clear();
        if ((icon.kind==IconKind::PlayerArrow || icon.kind==IconKind::RemotePlayer) && settings_.playerArrowGlow)
            glow(icon,TextureCommand::Effect::ArrowHalo,icon.kind==IconKind::RemotePlayer ? 24.0f : float(ClampValue(icon.radius/4,26,34)),
                MinimapArrowGlow::SelectColor(settings_.playerArrowGlowStyle,icon.kind==IconKind::RemotePlayer),.95f,true);
        if (icon.kind==IconKind::Ping && settings_.pingGlow)
            glow(icon,TextureCommand::Effect::DiamondHalo,13,MinimapMarkerGlow::SelectColor(settings_.pingGlowStyle,true),.70f,false);
        if (icon.kind==IconKind::Waypoint && settings_.waypointGlow)
            glow(icon,TextureCommand::Effect::DiamondHalo,15,MinimapMarkerGlow::SelectColor(settings_.waypointGlowStyle,false),.70f,false);
        if (icon.kind==IconKind::DeathMarker && settings_.deathMarkerGlow)
            glow(icon,TextureCommand::Effect::DeathPlate,16.5f,{1,.18f,.16f},.46f,false);
        const std::array<std::int64_t,12> panelKey{icon.x,icon.y,icon.clockMinuteOfDay,icon.weatherKind,
            icon.daytime,icon.showClock,icon.showWeather,settings_.square,settings_.scalePercent,
            presentationViewport_.width,presentationViewport_.height,0};
        if (icon.kind==IconKind::WorldClockPanel && panelCacheValid_ && panelKey==panelCacheKey_) {
            sink.DrawRectangles(panelCache_.data(),panelCache_.size()); continue;
        }
        switch (icon.kind)
        {
        case IconKind::SquareFrame:
        {
            const auto* frame=assets_.SquareFrame();
            if (frame) {
                const float width=259.0f*1254/1101, height=259.0f*1254/1098;
                const float left=icon.x+1.5f-width*.5f-(77+1101*.5f-627)*width/1254;
                const float top=icon.y+1.5f-height*.5f+(627-66-1098*.5f)*height/1254;
                emitTexture(textureView(*frame),int(std::lround(left)),int(std::lround(top)),
                    int(std::lround(width)),int(std::lround(height)),0,0xffffffffu);
            } else {
                const auto band=[&](int inset,int thickness,std::uint32_t rgba) {
                    const int left=icon.x-128+inset, top=icon.y-128+inset, side=259-2*inset;
                    AppendRectangle(left,top,side,thickness,rgba); AppendRectangle(left,top+side-thickness,side,thickness,rgba);
                    AppendRectangle(left,top+thickness,thickness,side-2*thickness,rgba);
                    AppendRectangle(left+side-thickness,top+thickness,thickness,side-2*thickness,rgba);
                };
                band(0,8,color(.018f,.015f,.011f)); band(2,4,color(.45f,.32f,.17f));
                band(1,1,color(.90f,.71f,.38f)); band(7,1,color(.025f,.024f,.021f)); band(13,1,color(.45f,.41f,.32f));
            }
            break;
        }
        case IconKind::FrameBase:
            frameBase(icon.x, icon.y, icon.radius);
            break;
        case IconKind::FrameTexture:
        {
            const auto* frame = assets_.Frame();
            if (frame != nullptr)
            {
                const int targetSize = (icon.radius + icon.clipRadius) * 2;
                const int yOffset = -(std::max)(1, (targetSize + 128) / 256);
                emitTexture(textureView(*frame), icon.x - targetSize / 2,
                    icon.y - targetSize / 2 + yOffset, targetSize, targetSize,
                    icon.headingRadians, 0xffffffffu, icon.x, icon.y);
            }
            else frameOverlay(icon.x, icon.y, icon.radius);
            break;
        }
        case IconKind::FrameRaster:
            frameOverlay(icon.x, icon.y, icon.radius);
            break;
        case IconKind::WorldPoint:
        {
            const auto* asset = assets_.FindIcon(icon.iconKey);
            if (asset != nullptr)
            {
                const int width = icon.clipped ? (std::max)(18, static_cast<int>(asset->width * 3u / 4u)) :
                    static_cast<int>(asset->width);
                const int height = icon.clipped ? (std::max)(18, static_cast<int>(asset->height * 3u / 4u)) :
                    static_cast<int>(asset->height);
                MinimapRenderApi::TextureView view{ 0x100000000ull + asset->key, 1,
                    asset->width, asset->height, asset->rgba.data(), asset->rgba.size(),
                    nullptr, 0 };
                emitTexture(view, icon.x - width / 2, icon.y - height / 2, width, height,
                    0.0f, settings_.worldMapIconStyle ? color(0.33f, 0.20f, 0.05f) : 0xffffffffu,
                    icon.centerX, icon.centerY, icon.clipRadius,
                    settings_.worldMapIconStyle ? asset->glyph.data() : nullptr,
                    settings_.worldMapIconStyle ? asset->glyph.size() : 0);
            }
            else fallbackPoint(icon);
            break;
        }
        case IconKind::CustomPinOutline:
            diamondOutline(icon.x, icon.y, 18, color(1.0f, 0.20f, 0.16f));
            break;
        case IconKind::RemotePlayer:
            emitTextureAt(assets_.PlayerArrow(), icon.x, icon.y, 24, 24,
                icon.headingRadians, color(0.18f, 1.0f, 0.12f));
            if (textures_.empty())
            {
                fillDiamond(icon.x, icon.y, 7, color(0.18f, 1.0f, 0.12f));
                AppendRectangle(icon.x - 1, icon.y - 16, 3, 16, color(0.18f, 1.0f, 0.12f));
            }
            break;
        case IconKind::DeathMarker:
        {
            const auto* asset = assets_.FindIcon(icon.iconKey);
            if (asset != nullptr)
            {
                MinimapRenderApi::TextureView view{ 0x100000000ull + asset->key, 1,
                    asset->width, asset->height, asset->rgba.data(), asset->rgba.size(), nullptr, 0 };
                emitTexture(view, icon.x - static_cast<int>(asset->width) / 2,
                    icon.y - static_cast<int>(asset->height) / 2,
                    static_cast<int>(asset->width), static_cast<int>(asset->height),
                    0.0f, 0xffffffffu, icon.centerX, icon.centerY, icon.radius);
            }
            else drawSkull(icon.x, icon.y);
            break;
        }
        case IconKind::Waypoint:
            diamondOutline(icon.x, icon.y, 15, color(1.0f, 0.86f, 0.28f));
            break;
        case IconKind::Ping:
            fillDiamond(icon.x, icon.y, 13, color(0.02f, 0.10f, 0.03f));
            fillDiamond(icon.x, icon.y, 11, color(0.64f, 1.0f, 0.48f));
            fillDiamond(icon.x, icon.y, 8, color(0.12f, 0.66f, 0.18f));
            AppendRectangle(icon.x - 1, icon.y - 5, 3, 7, color(0.02f, 0.15f, 0.03f));
            for (int row = 0; row < 5; ++row)
                AppendRectangle(icon.x - 4 + row, icon.y + row, 9 - 2 * row, 1,
                    color(0.02f, 0.15f, 0.03f));
            break;
        case IconKind::PlayerArrow:
        {
            const auto* arrow = assets_.PlayerArrow();
            if (arrow != nullptr)
            {
                const int size = ClampValue(icon.radius / 4, 26, 34);
                emitTextureAt(arrow, icon.x, icon.y, size, size, icon.headingRadians,
                    0xffffffffu, (std::max)(1, icon.radius - 18));
            }
            else
            {
                fillDiamond(icon.x, icon.y, 7, color(0.0f, 0.25f, 0.30f, 0.4f));
                AppendRectangle(icon.x - 3, icon.y - 16, 7, 22, color(0.98f, 0.88f, 0.62f));
                AppendRectangle(icon.x - 1, icon.y - 10, 3, 14, color(1.0f, 0.98f, 0.84f));
            }
            break;
        }
        case IconKind::WorldClockPanel:
            clockPanel(icon);
            panelCache_=rectangles_; panelCacheKey_=panelKey; panelCacheValid_=true;
            break;
        }
        if (settings_.square && icon.kind!=IconKind::SquareFrame && icon.kind!=IconKind::WorldClockPanel) {
            for (auto& r : rectangles_) {
                const int right=(std::min)(r.x+r.width,icon.centerX+icon.radius+1);
                const int bottom=(std::min)(r.y+r.height,icon.centerY+icon.radius+1);
                r.x=(std::max)(r.x,icon.centerX-icon.radius);r.y=(std::max)(r.y,icon.centerY-icon.radius);
                r.width=(std::max)(0,right-r.x);r.height=(std::max)(0,bottom-r.y);
            }
            for (auto& t : textures_) {t.squareClip=true;t.clipCenterX=icon.centerX;t.clipCenterY=icon.centerY;t.clipRadius=icon.radius;}
        }
        if (!rectangles_.empty())
            sink.DrawRectangles(rectangles_.data(), rectangles_.size());
        if (!textures_.empty())
            sink.DrawTextures(textures_.data(), textures_.size());
    }
}

bool MinimapCore::RenderFrame(const FrameInput& input, DrawSink& backendSink)
{
    if (!input.visible || !input.session.active || !input.session.gameplay ||
        input.viewport.width == 0 || input.viewport.height == 0 ||
        !input.player.valid || !IsFresh(input.player.meta, input.session) ||
        !std::isfinite(input.player.worldX) || !std::isfinite(input.player.worldZ))
        return false;

    presentationViewport_ = input.viewport;

    const std::int32_t shortEdge = static_cast<std::int32_t>((std::min)(input.viewport.width, input.viewport.height));
    const bool square=settings_.square;
    const std::int32_t radius = square ? 115 : ClampValue(shortEdge / 11, 104, 142);
    const float scale = static_cast<float>(settings_.scalePercent) / 100.0f;
    const auto scaled = [scale](std::int32_t value)
    {
        return static_cast<std::int32_t>(std::lround(static_cast<float>(value) * scale));
    };
    const std::int32_t marginX = (std::max)(58, static_cast<std::int32_t>(input.viewport.width) / 58);
    const std::int32_t marginY = (std::max)(52, static_cast<std::int32_t>(input.viewport.height) / 42);
    const bool hasRasterFrame = !square && (input.appearance.hasRasterFrame || assets_.HasFrame());
    const std::int32_t frameExtra = square ? 0 : input.appearance.frameExtra != 0 ? input.appearance.frameExtra :
        hasRasterFrame ? ClampValue((radius * 45) / 100, 46, 64) : 0;
    const std::int32_t frameHalf = square ? 130 : hasRasterFrame ?
        (input.appearance.frameVisibleHalfHeight > 0 ? input.appearance.frameVisibleHalfHeight :
            (std::min)(radius + frameExtra,
                static_cast<std::int32_t>(std::ceil((radius + frameExtra) * assets_.FrameVisibleRadius())) + 1)) :
        radius + 26;
    const std::int32_t frameYOffset = hasRasterFrame ? input.appearance.frameYOffset : 0;

    const bool clockFresh = settings_.showClock && input.clock.valid && IsFresh(input.clock.meta, input.session);
    const bool weatherFresh = settings_.showWeather && input.weather.valid && IsFresh(input.weather.meta, input.session);
    const bool showPanel = clockFresh || weatherFresh;
    const std::int32_t frameBottomExtra = square ? 131-radius : frameHalf + frameYOffset - radius;
    const std::int32_t clockFooter = frameBottomExtra - 6 + 36;
    const std::int32_t centerX = ComputeCenterX(input.viewport, scaled(radius), marginX,
        scaled(frameHalf), settings_.position);
    const std::int32_t frameTopExtra = square ? 128-radius : frameHalf - frameYOffset - radius;
    const std::int32_t centerY = ComputeCenterY(input.viewport, scaled(radius), marginY,
        scaled(square || showPanel ? clockFooter : frameBottomExtra), scaled(frameTopExtra),
        settings_.offset, settings_.position);

    MinimapRenderApi::ScaledDrawSink sink(backendSink, scale, centerX, centerY, input.viewport.width, input.viewport.height);

    const std::int32_t zoomStep = ClampValue(input.zoomStep, kMinZoom, kMaxZoom);
    const float zoom = std::pow(1.32f, static_cast<float>(zoomStep));
    const float unitsPerPixel = BaseUnitsPerPixel / zoom;
    const float heading = SmoothHeading(input.player.headingRadians, input.player.hasHeading,
        input.session);
    const float mapHeading = square || settings_.orientation == Orientation::NorthUp ? 0.0f : heading;
    const float arrowHeading = settings_.orientation == Orientation::NorthUp ? heading : 0.0f;
    const std::int32_t frameMapRadius = square ? radius : hasRasterFrame ?
        (std::max)(radius, (((radius + frameExtra) * 188) + 255) / 256 + 3) : radius - 6;

    FogView freshFog = input.fog;
    freshFog.enabled = settings_.showFog && input.fog.enabled;
    if (!settings_.showFog || !IsFresh(freshFog.meta, input.session))
    {
        freshFog.tiles = {};
        freshFog.columns = 0;
        freshFog.rows = 0;
    }

    if (settings_.showMap)
    {
        if (!hasRasterFrame && !square)
        {
            IconCommand frame{};
            frame.kind = IconKind::FrameBase;
            frame.x = centerX;
            frame.y = centerY;
            frame.centerX = centerX;
            frame.centerY = centerY;
            frame.radius = radius;
            EmitIcon(sink, frame);
        }

        TerrainCommand terrain{};
        terrain.square=square;
        if (const auto* map = assets_.WorldMap(settings_.defaultMapStyle))
            terrain.worldMap = { map->resourceId, map->revision, map->width, map->height,
                map->rgba.data(), map->rgba.size(), nullptr, 0 };
        terrain.centerPixelX = centerX;
        terrain.centerPixelY = centerY;
        terrain.radius = frameMapRadius;
        terrain.centerWorldX = input.player.worldX;
        terrain.centerWorldZ = input.player.worldZ;
        terrain.unitsPerPixel = unitsPerPixel;
        terrain.headingRadians = mapHeading;
        terrain.sampleStep = settings_.sampleStep;
        terrain.mapLight = settings_.mapLight;
        terrain.fog.enabled = freshFog.enabled;
        terrain.fog.worldWidth = freshFog.worldWidth;
        terrain.fog.worldHeight = freshFog.worldHeight;
        terrain.fog.columns = freshFog.columns;
        terrain.fog.rows = freshFog.rows;
        terrain.fog.sessionGeneration = freshFog.meta.sessionGeneration;
        terrain.fog.revision = freshFog.meta.revision;
        terrain.fog.tiles = freshFog.tiles.data;
        terrain.fog.tileBytes = freshFog.tiles.size;
        sink.DrawTerrain(terrain);

        icons_.clear();
        IconCommand frame{};
        frame.kind = square ? IconKind::SquareFrame : hasRasterFrame ? IconKind::FrameTexture : IconKind::FrameRaster;
        frame.x = centerX;
        frame.y = centerY;
        frame.centerX = centerX;
        frame.centerY = centerY;
        frame.radius = radius;
        frame.clipRadius = frameExtra;
        frame.headingRadians = mapHeading;
        icons_.push_back(frame);
        if (!icons_.empty()) LowerIcons(sink);

        candidates_.clear();
        const bool mapFresh = (settings_.showWorldMarkers || input.map.backendAppliedMarkerToggle) &&
            IsFresh(input.map.meta, input.session);
        if (mapFresh && input.map.points.data != nullptr)
        {
            const std::size_t pointCount = input.map.points.size;
            const std::size_t candidateLimit = static_cast<std::size_t>(settings_.maxDrawnPoints);
            for (std::size_t i = 0; i < pointCount; ++i)
            {
                const WorldPoint& point = input.map.points.data[i];
                if (!point.visible || !std::isfinite(point.x) || !std::isfinite(point.z))
                    continue;
                if (settings_.showFog && ShouldHideWorldPoint(point, freshFog))
                    continue;
                const float dx = point.x - input.player.worldX;
                const float dz = point.z - input.player.worldZ;
                const Candidate candidate{ i, dx * dx + dz * dz };
                const auto insertion = std::upper_bound(candidates_.begin(), candidates_.end(),
                    candidate.distanceSquared, [](float distance, const Candidate& existing)
                    {
                        return distance < existing.distanceSquared;
                    });
                if (candidates_.size() < candidateLimit)
                    candidates_.insert(insertion, candidate);
                else if (insertion != candidates_.end())
                {
                    candidates_.insert(insertion, candidate);
                    candidates_.pop_back();
                }
            }
        }

        icons_.clear();
        const std::int32_t pointProjectionRadius = hasRasterFrame ? frameMapRadius : radius;
        const std::int32_t pointClipRadius = square || hasRasterFrame ? frameMapRadius : radius - 14;
        for (const Candidate& candidate : candidates_)
        {
            const WorldPoint& point = input.map.points.data[candidate.index];
            ProjectedPoint projected{};
            if (!ProjectWorld(point.x, point.z, input.player.worldX, input.player.worldZ,
                unitsPerPixel, mapHeading, centerX, centerY, pointProjectionRadius, projected,square))
                continue;
            if (projected.clipped && !point.allowEdgeClip && !point.customPin &&
                point.kind != 11 && point.kind != 12 && point.kind != 13)
                continue;
            IconCommand icon{};
            icon.kind = IconKind::WorldPoint;
            icon.iconKey = point.kind;
            icon.x = projected.x;
            icon.y = projected.y;
            icon.centerX = centerX;
            icon.centerY = centerY;
            icon.radius = pointProjectionRadius;
            icon.clipRadius = pointClipRadius;
            icon.clipped = projected.clipped;
            icon.customPin = point.customPin;
            icons_.push_back(icon);
            if (point.customPin)
            {
                IconCommand pin{};
                pin.kind = IconKind::CustomPinOutline;
                pin.x = projected.x;
                pin.y = projected.y;
                pin.centerX = centerX;
                pin.centerY = centerY;
                pin.radius = pointProjectionRadius;
                icons_.push_back(pin);
            }
        }

        const auto appendMarkers = [&](const MarkerView& view, IconKind kind,
            bool enabled, std::int32_t markerRadius, bool rotateHeading)
        {
            if (!enabled || !IsFresh(view.meta, input.session) || view.markers.data == nullptr)
                return;
            for (std::size_t i = 0; i < view.markers.size; ++i)
            {
                const Marker& marker = view.markers.data[i];
                if (!marker.visible || !std::isfinite(marker.worldX) || !std::isfinite(marker.worldZ))
                    continue;
                ProjectedPoint projected{};
                if (!ProjectWorld(marker.worldX, marker.worldZ, input.player.worldX,
                    input.player.worldZ, unitsPerPixel, mapHeading, centerX, centerY,
                    markerRadius, projected,square))
                    continue;
                IconCommand icon{};
                icon.kind = kind;
                icon.iconKey = marker.iconKey;
                icon.x = projected.x;
                icon.y = projected.y;
                icon.centerX = centerX;
                icon.centerY = centerY;
                icon.radius = markerRadius;
                icon.clipped = projected.clipped;
                icon.headingRadians = rotateHeading && marker.hasHeading ?
                    marker.headingRadians - mapHeading : 0.0f;
                icons_.push_back(icon);
            }
        };

        if (!icons_.empty()) LowerIcons(sink);
        icons_.clear();
        appendMarkers(input.remotePlayers, IconKind::RemotePlayer, settings_.showOtherPlayers, radius, true);
        appendMarkers(input.deaths, IconKind::DeathMarker, settings_.showDeathMarkers, radius, false);
        appendMarkers(input.waypoints, IconKind::Waypoint, settings_.showWaypoints, radius, false);
        appendMarkers(input.pings, IconKind::Ping, settings_.showPings, radius, false);
        if (!icons_.empty()) LowerIcons(sink);

        IconCommand playerArrow{};
        playerArrow.kind = IconKind::PlayerArrow;
        playerArrow.x = centerX;
        playerArrow.y = centerY;
        playerArrow.centerX = centerX;
        playerArrow.centerY = centerY;
        playerArrow.radius = radius;
        playerArrow.headingRadians = arrowHeading;
        EmitIcon(sink, playerArrow);
    }

    if (showPanel)
    {
        IconCommand panel{};
        panel.kind = IconKind::WorldClockPanel;
        panel.x = centerX;
        panel.y = centerY + radius + frameBottomExtra - 6 + 18;
        panel.clockMinuteOfDay = clockFresh ? input.clock.minuteOfDay : 0;
        panel.daytime = clockFresh && input.clock.daytime;
        panel.weatherKind = weatherFresh ? input.weather.kind : 0;
        panel.showClock = clockFresh;
        panel.showWeather = weatherFresh;
        EmitIcon(sink, panel);
    }

    return true;
}

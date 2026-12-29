#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>
#include <array>
#include "arrow_glow_policy.h"

#include "minimap_assets.h"
#include "minimap_render_api.h"

// Loader-neutral Minimap behavior. All pointers in FrameInput and emitted
// commands are borrowed for the synchronous RenderFrame call only. One core
// instance is not concurrently callable: the host serializes settings, asset
// load/reload, heading reset, and frame rendering. Load assets at initialization
// or only after all frame callbacks have drained.
class MinimapCore
{
public:
    static constexpr float RealMapWorldSize = 10240.0f;
    static constexpr float BaseUnitsPerPixel = 3.25f;
    static constexpr std::size_t MaxMarkerIconCandidates = 16;
    static constexpr std::uint32_t QuestImportantMarkerKind = 0xA7CADC08u;
    static constexpr std::uint32_t QuestMarkerKind = 0xC52E92E5u;
    static constexpr std::uint32_t WorldMapFlameAltarKey = 0xA447CBA3u;
    static constexpr std::uint32_t WorldMapPingKey = 0x813080BCu;

    enum class Position : std::uint8_t
    {
        TopRight,
        MiddleRight,
        BottomRight,
        TopLeft,
        MiddleLeft,
        BottomLeft
    };

    enum class Orientation : std::uint8_t
    {
        Rotating,
        NorthUp
    };

    using TerrainCommand = MinimapRenderApi::TerrainCommand;
    using RectangleCommand = MinimapRenderApi::RectangleCommand;
    using TextureCommand = MinimapRenderApi::TextureCommand;
    using DrawSink = MinimapRenderApi::DrawSink;

    template <typename T>
    struct BorrowedView
    {
        const T* data = nullptr;
        std::size_t size = 0;
    };

    // All timestamps and freshnessLimitMs are monotonic milliseconds from the
    // same clockDomain. A publisher must use one clock domain per frame and
    // sample now after acquiring all borrowed views. `available` means a
    // snapshot exists; an available empty collection differs from unavailable.
    struct SnapshotMeta
    {
        bool available = false;
        std::uint64_t sessionGeneration = 0;
        std::uint64_t revision = 0;
        std::uint64_t publishedAtMonotonicMs = 0;
        std::uint32_t freshnessLimitMs = 0;
        std::uint64_t clockDomain = 0;
    };

    struct SessionView
    {
        bool active = false;
        bool gameplay = false;
        bool menu = false;
        bool focused = false;
        std::uint64_t generation = 0;
        std::uint64_t clockDomain = 0;
        std::uint64_t nowMonotonicMs = 0;
    };

    struct Settings
    {
        Position position = Position::TopRight;
        Orientation orientation = Orientation::NorthUp;
        bool square = false;
        bool playerArrowGlow = true;
        bool pingGlow = true;
        bool waypointGlow = true;
        bool deathMarkerGlow = true;
        MinimapArrowGlow::Style playerArrowGlowStyle = MinimapArrowGlow::Style::SameColour;
        MinimapArrowGlow::Style pingGlowStyle = MinimapArrowGlow::Style::SameColour;
        MinimapArrowGlow::Style waypointGlowStyle = MinimapArrowGlow::Style::SameColour;
        std::int32_t offset = 0;
        std::int32_t sampleStep = 2;
        std::int32_t maxDrawnPoints = 64;
        std::int32_t scalePercent = 100;
        std::int32_t zoomStep = 0;
        std::int32_t mapLight = 55;
        std::int32_t headingSmoothingMs = 55;
        bool defaultMapStyle = true;
        bool worldMapIconStyle = false;
        bool showFog = true;
        bool showWorldMarkers = true;
        bool showOtherPlayers = true;
        bool showPings = true;
        bool showWaypoints = true;
        bool showDeathMarkers = true;
        bool showMap = true;
        bool showClock = true;
        bool showWeather = true;
    };

    struct Viewport
    {
        std::uint32_t width = 0;
        std::uint32_t height = 0;
    };

    struct PlayerView
    {
        SnapshotMeta meta{};
        bool valid = false;
        float worldX = 0.0f;
        float worldZ = 0.0f;
        float headingRadians = 0.0f;
        bool hasHeading = false;
    };

    // Coordinates retain the baseline Minimap convention: Q32.32 game values
    // are converted by the host to the same world X/Z values used by the map.
    // X maps to increasing U, Z maps to decreasing V; Y is not used here.
    // These values are not assigned a physical unit such as metres.
    struct WorldPoint
    {
        float x = 0.0f;
        float z = 0.0f;
        std::uint32_t kind = 0;
        bool navigation = false;
        bool customPin = false;
        bool fogExempt = false;
        bool visible = true;
        bool allowEdgeClip = false;
        // Full opaque source identity where the backend supplies one.
        std::uint64_t identity = 0;
    };

    struct MapView
    {
        SnapshotMeta meta{};
        BorrowedView<WorldPoint> points{};
        // Set only when the backend has already applied the canonical map
        // marker toggle while translating its source records.
        bool backendAppliedMarkerToggle = false;
    };

    // Backend-decoded marker record. Coordinates use the same world X/Z
    // convention as WorldPoint and are not assigned a physical unit. identity
    // remains the complete opaque source ID (do not truncate it). sourceKind
    // is the backend's source category; markerType is the decoded raw product
    // marker kind. The backend preserves iconCandidates in order: low 32 bits
    // then high 32 bits for each source identity word.
    // Shroudtopia can provide 16 IDs from its eight captured words; the
    // ShroudForge host contract currently provides the first ten from five.
    // Candidate IDs are product-icon candidates, not rendered icon commands.
    struct MapMarkerCandidate
    {
        std::uint64_t identity = 0;
        float worldX = 0.0f;
        float worldZ = 0.0f;
        std::uint32_t sourceKind = 0;
        std::uint32_t markerType = 0;
        std::uint32_t preferredIconKey = 0;
        std::uint32_t fallbackIconKey = 0;
        std::uint32_t iconCandidateCount = 0;
        std::uint32_t iconCandidates[MaxMarkerIconCandidates]{};
        std::uint8_t visibility = 0;
        bool hasWorldPosition = false;
        bool customPin = false;
    };

    struct MapMarkerSnapshotView
    {
        SnapshotMeta meta{};
        BorrowedView<MapMarkerCandidate> markers{};
    };

    struct MapMarkerInput
    {
        MapMarkerSnapshotView worldMap{};
        MapMarkerSnapshotView visibleMap{};
        MapMarkerSnapshotView nearby{};
        MapMarkerSnapshotView waypoints{};
        bool worldMapLayoutSupported = false;
        bool showWorldMarkers = true;
        bool liveMarkerLayoutSupported = false;
        bool showPings = true;
    };

    struct FogView
    {
        SnapshotMeta meta{};
        bool enabled = false;
        float worldWidth = 0.0f;
        float worldHeight = 0.0f;
        std::uint32_t columns = 0;
        std::uint32_t rows = 0;
        // Tile-major 8-bit values, 32x32 row-major bytes per tile, tiles in a
        // row-major grid. Borrowed for RenderFrame only.
        BorrowedView<std::uint8_t> tiles{};
    };

    struct Marker
    {
        std::uint64_t id = 0;
        float worldX = 0.0f;
        float worldZ = 0.0f;
        float headingRadians = 0.0f;
        std::uint32_t iconKey = 0;
        bool visible = true;
        bool hasHeading = false;
    };

    struct MarkerView
    {
        SnapshotMeta meta{};
        BorrowedView<Marker> markers{};
    };

    struct ClockView
    {
        SnapshotMeta meta{};
        std::int32_t minuteOfDay = 0;
        bool daytime = false;
        bool valid = false;
    };

    struct WeatherView
    {
        SnapshotMeta meta{};
        std::uint8_t kind = 0;
        bool valid = false;
    };

    struct AppearanceView
    {
        bool hasRasterFrame = false;
        std::int32_t frameExtra = 0;
        std::int32_t frameVisibleHalfHeight = 0;
        std::int32_t frameYOffset = 0;
    };

    struct FrameInput
    {
        SessionView session{};
        Viewport viewport{};
        bool visible = true;
        std::int32_t zoomStep = 0;
        PlayerView player{};
        MapView map{};
        FogView fog{};
        MarkerView remotePlayers{};
        MarkerView deaths{};
        MarkerView waypoints{};
        MarkerView pings{};
        ClockView clock{};
        WeatherView weather{};
        AppearanceView appearance{};
    };

    struct ProjectedPoint
    {
        std::int32_t x = 0;
        std::int32_t y = 0;
        bool clipped = false;
    };

    struct OrientationAngles
    {
        float mapHeading = 0.0f;
        float playerArrowHeading = 0.0f;
    };

    MinimapCore() = default;

    const Settings& CurrentSettings() const noexcept;
    void UpdateSettings(const Settings& settings) noexcept;
    // Init/control-plane only. Reload only after every active frame has drained.
    bool LoadProductAssets(const MinimapAssets::Reader& reader);
    const MinimapAssets::Catalog& ProductAssets() const noexcept;
    void ResetHeading() noexcept;
    float SmoothHeadingForFrame(float heading, bool valid, const SessionView& session);
    bool RenderFrame(const FrameInput& input, DrawSink& sink);
    // Resolves product icon IDs and baseline marker categories, visibility,
    // duplicate precedence and world-map fallbacks in shared code. Views are
    // borrowed only until this synchronous call returns. Each source must carry
    // same-domain monotonic-millisecond session freshness metadata; sample the
    // session clock after acquiring all views. Returns false when the selected
    // source snapshot is unavailable or stale, and true for an available empty
    // snapshot. Frame normalization remains per-present.
    bool NormalizeMapMarkers(const MapMarkerInput& input, const SessionView& session,
        std::vector<WorldPoint>& output) const;
    std::uint32_t ResolveProductMarkerIcon(const MapMarkerCandidate& marker) const noexcept;
    bool HasProductIconKey(std::uint32_t key) const noexcept;
    bool IsDrawableVisibleMapMarker(const MapMarkerCandidate& marker) const noexcept;
    static bool IsSpecialMapMarkerKind(std::uint32_t kind) noexcept;
    static bool IsRuntimeMapMarkerKind(std::uint32_t kind) noexcept;
    static bool IsPersonalMapMarkerKind(std::uint32_t kind) noexcept;
    static void ApplyMapMarkerPresentationFlags(WorldPoint& point) noexcept;
    static void AppendUniqueMapMarkerPoint(std::vector<WorldPoint>& points,
        const WorldPoint& point);

    static bool IsFresh(const SnapshotMeta& meta, const SessionView& session) noexcept;
    static float SampleFog(const FogView& fog, float worldX, float worldZ) noexcept;
    static bool ProjectWorld(float worldX, float worldZ, float centerWorldX, float centerWorldZ,
        float unitsPerPixel, float headingRadians, std::int32_t centerPixelX,
        std::int32_t centerPixelY, std::int32_t radius, ProjectedPoint& output, bool square = false) noexcept;
    static void ApplyMapLighting(float& red, float& green, float& blue,
        float distance, std::int32_t light) noexcept;
    static std::int32_t ScaleOffset(std::int32_t value, std::uint32_t height) noexcept;
    static std::int32_t ComputeCenterX(const Viewport& viewport, std::int32_t radius,
        std::int32_t margin, std::int32_t frameHalf, Position position) noexcept;
    static std::int32_t ComputeCenterY(const Viewport& viewport, std::int32_t radius,
        std::int32_t margin, std::int32_t footer, std::int32_t frameTop,
        std::int32_t offset, Position position) noexcept;
    static std::int32_t PositionValue(Position position) noexcept;
    static float FixedToWorld(std::int64_t value) noexcept;
    static OrientationAngles ResolveOrientation(Orientation orientation,
        float playerHeading, bool headingValid) noexcept;
    static void ApplyExplorationFog(float& red, float& green, float& blue,
        float revealed) noexcept;
    static bool ShouldHideWorldPoint(const WorldPoint& point, const FogView& fog) noexcept;
    static void LimitWorldPoints(WorldPoint* points, std::size_t count,
        float centerWorldX, float centerWorldZ, std::int32_t maxPoints);

private:
    enum class IconKind : std::uint8_t
    {
        FrameBase,
        FrameTexture,
        FrameRaster,
        SquareFrame,
        WorldPoint,
        CustomPinOutline,
        RemotePlayer,
        DeathMarker,
        Waypoint,
        Ping,
        PlayerArrow,
        WorldClockPanel
    };

    struct IconCommand
    {
        IconKind kind = IconKind::WorldPoint;
        std::uint32_t iconKey = 0;
        std::int32_t x = 0;
        std::int32_t y = 0;
        std::int32_t centerX = 0;
        std::int32_t centerY = 0;
        std::int32_t radius = 0;
        std::int32_t clipRadius = 0;
        float headingRadians = 0.0f;
        std::int32_t clockMinuteOfDay = 0;
        std::uint8_t weatherKind = 0;
        bool clipped = false;
        bool customPin = false;
        bool daytime = false;
        bool showClock = false;
        bool showWeather = false;
    };

    struct Candidate
    {
        std::size_t index = 0;
        float distanceSquared = 0.0f;
    };

    static bool ValidPosition(Position value) noexcept;
    static bool ValidOrientation(Orientation value) noexcept;
    float SmoothHeading(float heading, bool valid, const SessionView& session);
    void EmitIcon(DrawSink& sink, const IconCommand& command);
    void LowerIcons(DrawSink& sink);
    void AppendRectangle(std::int32_t x, std::int32_t y, std::int32_t width,
        std::int32_t height, std::uint32_t rgba);

    Settings settings_{};
    std::uint64_t previousSessionGeneration_ = 0;
    std::uint64_t previousHeadingAtMs_ = 0;
    std::uint64_t previousHeadingClockDomain_ = 0;
    float smoothedHeading_ = 0.0f;
    bool smoothedHeadingValid_ = false;
    std::vector<Candidate> candidates_;
    std::vector<IconCommand> icons_;
    std::vector<TextureCommand> textures_;
    std::vector<RectangleCommand> rectangles_;
    MinimapAssets::Catalog assets_;
    Viewport presentationViewport_{};
    std::array<std::int64_t, 12> panelCacheKey_{};
    bool panelCacheValid_ = false;
    std::vector<RectangleCommand> panelCache_;
};

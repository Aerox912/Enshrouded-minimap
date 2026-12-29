#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <Windows.h>

#include "minimap_activation_guard.h"
#include "minimap_core.h"
#include "minimap_overlay_programs.h"
#include "lifecycle.h"
#include "map_overlay_api.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
    constexpr std::uint32_t kSettingCount = 8;
    constexpr std::uint32_t kMaximumMarkerRecordsPerView = 65536;
    constexpr std::uint32_t kMaximumMarkerRecordsPerFrame = 65536;
    constexpr std::uint64_t kMaximumFogBytes = SF_OVERLAY_MAX_TEXTURE_BYTES;
    constexpr std::uint64_t kMaximumMonotonicDeltaMs = 60000;

    constexpr std::array<std::string_view, kSettingCount> kKeybindSettings{
        "toggle_key", "toggle_key_secondary", "zoom_in_key", "zoom_in_key_secondary",
        "zoom_out_key", "zoom_out_key_secondary", "size_decrease_key", "size_increase_key"
    };

    struct RuntimeSettings
    {
        MinimapCore::Settings core{};
        bool renderCameraFallback = true;
    };

    struct CacheKey
    {
        std::uint64_t sessionGeneration = 0;
        std::uint64_t revision = 0;
        std::uint32_t count = 0;
        std::uint32_t status = SF_MAP_NOT_CAPTURED;
        bool initialized = false;
    };

    bool SameCacheKey(const CacheKey& left, const SFMapMarkerViewV1& right,
        std::uint64_t sessionGeneration) noexcept
    {
        return left.initialized && left.sessionGeneration == sessionGeneration &&
            left.revision == right.meta.revision && left.count == right.count &&
            left.status == right.meta.status;
    }

    struct MarkerNormalizationSourceKey
    {
        std::uint64_t sessionGeneration = 0;
        std::uint64_t revision = 0;
        std::uint64_t clockDomain = 0;
        std::uint32_t status = SF_MAP_NOT_CAPTURED;
        std::uint32_t sourceCount = 0;
        std::uint32_t candidateCount = 0;
        bool available = false;
        bool fresh = false;
    };

    struct MarkerNormalizationKey
    {
        std::uint64_t sessionGeneration = 0;
        std::uint64_t clockDomain = 0;
        std::array<MarkerNormalizationSourceKey, 3> sources{};
        bool worldMapLayoutSupported = false;
        bool showWorldMarkers = false;
        bool liveMarkerLayoutSupported = false;
        bool showPings = false;
        bool showWaypoints = false;
        bool initialized = false;
    };

    MarkerNormalizationSourceKey MakeMarkerNormalizationSourceKey(
        const SFMapMarkerViewV1& source, const MinimapCore::SnapshotMeta& meta,
        const MinimapCore::SessionView& session, std::size_t candidateCount) noexcept
    {
        return { source.meta.session_generation, source.meta.revision,
            source.meta.clock_domain, source.meta.status, source.count,
            static_cast<std::uint32_t>(candidateCount), meta.available,
            meta.available && MinimapCore::IsFresh(meta, session) };
    }

    bool SameMarkerNormalizationSourceKey(const MarkerNormalizationSourceKey& left,
        const MarkerNormalizationSourceKey& right) noexcept
    {
        return left.sessionGeneration == right.sessionGeneration &&
            left.revision == right.revision && left.clockDomain == right.clockDomain &&
            left.status == right.status && left.sourceCount == right.sourceCount &&
            left.candidateCount == right.candidateCount && left.available == right.available &&
            left.fresh == right.fresh;
    }

    bool SameMarkerNormalizationKey(const MarkerNormalizationKey& left,
        const MarkerNormalizationKey& right) noexcept
    {
        if (!left.initialized || left.sessionGeneration != right.sessionGeneration ||
            left.clockDomain != right.clockDomain ||
            left.worldMapLayoutSupported != right.worldMapLayoutSupported ||
            left.showWorldMarkers != right.showWorldMarkers ||
            left.liveMarkerLayoutSupported != right.liveMarkerLayoutSupported ||
            left.showPings != right.showPings ||
            left.showWaypoints != right.showWaypoints)
            return false;
        for (std::size_t index = 0; index < left.sources.size(); ++index)
            if (!SameMarkerNormalizationSourceKey(left.sources[index], right.sources[index]))
                return false;
        return true;
    }

    MarkerNormalizationKey MakeMarkerNormalizationKey(const SFMapFrameV1& frame,
        const MinimapCore::MapMarkerInput& input,
        const MinimapCore::SessionView& session, bool showWaypoints) noexcept
    {
        MarkerNormalizationKey key{};
        key.sessionGeneration = session.generation;
        key.clockDomain = session.clockDomain;
        key.sources[0] = MakeMarkerNormalizationSourceKey(frame.world_markers,
            input.worldMap.meta, session, input.worldMap.markers.size);
        key.sources[1] = MakeMarkerNormalizationSourceKey(frame.discovery,
            input.visibleMap.meta, session, input.visibleMap.markers.size);
        key.sources[2] = MakeMarkerNormalizationSourceKey(frame.waypoints,
            input.waypoints.meta, session, input.waypoints.markers.size);
        key.worldMapLayoutSupported = input.worldMapLayoutSupported;
        key.showWorldMarkers = input.showWorldMarkers;
        key.liveMarkerLayoutSupported = input.liveMarkerLayoutSupported;
        key.showPings = input.showPings;
        key.showWaypoints = showWaypoints;
        key.initialized = true;
        return key;
    }

    enum class MarkerCacheMode
    {
        Overlay,
        WorldMap,
        VisibleMap,
        Waypoint
    };

    class MarkerCache
    {
    public:
        bool Refresh(const SFMapMarkerViewV1& source, std::uint64_t sessionGeneration,
            std::uint64_t nowMs, MarkerCacheMode mode)
        {
            if (source.meta.status != SF_MAP_READY ||
                source.meta.session_generation != sessionGeneration)
            {
                ClearFor(source, sessionGeneration);
                return true;
            }
            if (source.count > kMaximumMarkerRecordsPerView ||
                (source.count != 0 && source.data == nullptr) || source.reserved != 0)
                return false;

            if (!SameCacheKey(key_, source, sessionGeneration))
            {
                mapCandidates_.clear();
                markers_.clear();
                expirations_.clear();
                nextExpiryMs_ = 0;
                if (mode != MarkerCacheMode::Overlay)
                    mapCandidates_.reserve(source.count);
                if (mode == MarkerCacheMode::Overlay || mode == MarkerCacheMode::Waypoint)
                    markers_.reserve(source.count);
                expirations_.reserve(source.count);
                for (std::uint32_t i = 0; i < source.count; ++i)
                {
                    const SFMapMarkerV1& input = source.data[i];
                    if (input.icon_candidate_count > 10 || input.reserved != 0)
                        return false;
                    if (input.expires_at_ms != 0 && input.expires_at_ms <= nowMs)
                        continue;

                    const bool finitePosition = std::isfinite(input.position[0]) &&
                        std::isfinite(input.position[1]) && std::isfinite(input.position[2]);
                    const bool visible = (input.flags & SF_MAP_MARKER_VISIBLE) != 0;
                    if (mode != MarkerCacheMode::Overlay)
                    {
                        MinimapCore::MapMarkerCandidate candidate{};
                        candidate.identity = input.id;
                        candidate.worldX = input.position[0];
                        candidate.worldZ = input.position[2];
                        candidate.hasWorldPosition = finitePosition && visible;
                        candidate.customPin = (input.flags & SF_MAP_MARKER_CUSTOM) != 0;
                        switch (mode)
                        {
                        case MarkerCacheMode::WorldMap:
                            // World-map keys encode landmarks such as flame altars and pings.
                            candidate.sourceKind = input.kind;
                            candidate.visibility = visible ? 2 : 0;
                            candidate.iconCandidateCount = input.icon_candidate_count;
                            std::copy_n(input.icon_candidates, input.icon_candidate_count,
                                candidate.iconCandidates);
                            break;
                        case MarkerCacheMode::VisibleMap:
                            // Discovery `kind` is the decoded marker type, not a world-map key.
                            candidate.markerType = input.kind;
                            candidate.fallbackIconKey = input.kind;
                            candidate.visibility = visible ? 2 : 0;
                            candidate.iconCandidateCount = input.icon_candidate_count;
                            std::copy_n(input.icon_candidates, input.icon_candidate_count,
                                candidate.iconCandidates);
                            break;
                        case MarkerCacheMode::Waypoint:
                            // The current host waypoint producer derives these words from XYZ.
                            // Keep the live waypoint on its baseline generic key until it
                            // publishes semantically valid icon candidates.
                            candidate.sourceKind = 10;
                            candidate.markerType = input.kind;
                            candidate.fallbackIconKey = 10;
                            break;
                        case MarkerCacheMode::Overlay:
                            break;
                        }
                        mapCandidates_.push_back(candidate);
                    }

                    if (mode == MarkerCacheMode::Overlay || mode == MarkerCacheMode::Waypoint)
                    {
                        MinimapCore::Marker marker{};
                        marker.id = input.id;
                        marker.worldX = input.position[0];
                        marker.worldZ = input.position[2];
                        marker.hasHeading = (input.flags & SF_MAP_MARKER_HEADING) != 0 &&
                            std::isfinite(input.heading_radians);
                        marker.headingRadians = marker.hasHeading ? input.heading_radians : 0.0f;
                        marker.iconKey = input.kind;
                        marker.visible = visible && finitePosition;
                        markers_.push_back(marker);
                    }
                    expirations_.push_back(input.expires_at_ms);
                    if (input.expires_at_ms != 0 &&
                        (nextExpiryMs_ == 0 || input.expires_at_ms < nextExpiryMs_))
                        nextExpiryMs_ = input.expires_at_ms;
                }
                key_ = { sessionGeneration, source.meta.revision, source.count,
                    source.meta.status, true };
            }
            Expire(nowMs);
            return true;
        }

        const std::vector<MinimapCore::MapMarkerCandidate>& MapCandidates() const noexcept
        {
            return mapCandidates_;
        }

        const std::vector<MinimapCore::Marker>& Markers() const noexcept
        {
            return markers_;
        }

    private:
        void ClearFor(const SFMapMarkerViewV1& source, std::uint64_t sessionGeneration)
        {
            mapCandidates_.clear();
            markers_.clear();
            expirations_.clear();
            nextExpiryMs_ = 0;
            key_ = { sessionGeneration, source.meta.revision, source.count,
                source.meta.status, true };
        }

        void Expire(std::uint64_t nowMs)
        {
            if (nextExpiryMs_ == 0 || nowMs < nextExpiryMs_)
                return;
            std::size_t write = 0;
            nextExpiryMs_ = 0;
            for (std::size_t read = 0; read < expirations_.size(); ++read)
            {
                const std::uint64_t expiresAtMs = expirations_[read];
                if (expiresAtMs != 0 && expiresAtMs <= nowMs)
                    continue;
                if (write != read)
                {
                    expirations_[write] = expiresAtMs;
                    if (!mapCandidates_.empty()) mapCandidates_[write] = mapCandidates_[read];
                    if (!markers_.empty()) markers_[write] = markers_[read];
                }
                if (expiresAtMs != 0 &&
                    (nextExpiryMs_ == 0 || expiresAtMs < nextExpiryMs_))
                    nextExpiryMs_ = expiresAtMs;
                ++write;
            }
            expirations_.resize(write);
            if (!mapCandidates_.empty()) mapCandidates_.resize(write);
            if (!markers_.empty()) markers_.resize(write);
        }

        CacheKey key_{};
        std::vector<MinimapCore::MapMarkerCandidate> mapCandidates_;
        std::vector<MinimapCore::Marker> markers_;
        std::vector<std::uint64_t> expirations_;
        std::uint64_t nextExpiryMs_ = 0;
    };

    class JsonReader
    {
    public:
        explicit JsonReader(std::string_view input) noexcept : input_(input) {}

        template <typename Apply>
        bool Parse(Apply&& apply, bool& invalidSetting)
        {
            SkipWhitespace();
            if (!Consume('{')) return false;
            SkipWhitespace();
            if (Consume('}')) return AtEnd();
            for (;;)
            {
                std::string key;
                if (!ParseString(key)) return false;
                SkipWhitespace();
                if (!Consume(':')) return false;
                SkipWhitespace();
                if (IsKnownSetting(key))
                {
                    std::string value;
                    bool wasString = false;
                    if (!ParseScalar(value, wasString)) return false;
                    if (!apply(key, value, wasString)) invalidSetting = true;
                }
                else if (!SkipValue(0))
                    return false;
                SkipWhitespace();
                if (Consume('}')) return AtEnd();
                if (!Consume(',')) return false;
                SkipWhitespace();
            }
        }

    private:
        static bool IsKnownSetting(std::string_view key) noexcept
        {
            static constexpr std::array<std::string_view, 38> keys{
                "position", "offset", "map_orientation", "toggle_key",
                "toggle_key_secondary", "zoom_in_key", "zoom_in_key_secondary",
                "zoom_out_key", "zoom_out_key_secondary", "size_decrease_key",
                "size_increase_key", "render_camera_fallback", "map_sample_step",
                "max_icons", "map_light", "heading_smoothing_ms", "icon_style",
                "map_style", "show_fog_of_war", "show_world_markers",
                "show_other_players", "show_pings", "show_waypoints",
                "show_death_markers", "show_map", "show_clock", "show_weather", "scale_percent",
                "debug_logging", "active", "map_shape", "player_arrow_glow", "player_arrow_glow_style",
                "ping_glow", "ping_glow_style", "waypoint_glow", "waypoint_glow_style", "death_marker_glow"
            };
            return std::find(keys.begin(), keys.end(), key) != keys.end();
        }

        bool ParseScalar(std::string& value, bool& wasString)
        {
            SkipWhitespace();
            if (Peek() == '"')
            {
                wasString = true;
                return ParseString(value);
            }
            wasString = false;
            const std::size_t start = cursor_;
            while (cursor_ < input_.size() && input_[cursor_] != ',' &&
                input_[cursor_] != '}' && !IsWhitespace(input_[cursor_]))
                ++cursor_;
            if (cursor_ == start) return false;
            value.assign(input_.substr(start, cursor_ - start));
            return value != "{" && value != "[";
        }

        bool ParseString(std::string& output)
        {
            if (!Consume('"')) return false;
            output.clear();
            while (cursor_ < input_.size())
            {
                const unsigned char ch = static_cast<unsigned char>(input_[cursor_++]);
                if (ch == '"') return true;
                if (ch < 0x20) return false;
                if (ch != '\\')
                {
                    output.push_back(static_cast<char>(ch));
                    continue;
                }
                if (cursor_ >= input_.size()) return false;
                const char escaped = input_[cursor_++];
                switch (escaped)
                {
                case '"': output.push_back('"'); break;
                case '\\': output.push_back('\\'); break;
                case '/': output.push_back('/'); break;
                case 'b': output.push_back('\b'); break;
                case 'f': output.push_back('\f'); break;
                case 'n': output.push_back('\n'); break;
                case 'r': output.push_back('\r'); break;
                case 't': output.push_back('\t'); break;
                case 'u':
                {
                    std::uint32_t codePoint = 0;
                    if (!ReadHexCodeUnit(codePoint) || codePoint >= 0xd800 && codePoint <= 0xdfff)
                        return false;
                    AppendUtf8(output, codePoint);
                    break;
                }
                default: return false;
                }
            }
            return false;
        }

        bool SkipValue(unsigned depth)
        {
            if (depth > 16) return false;
            SkipWhitespace();
            if (Peek() == '"')
            {
                std::string ignored;
                return ParseString(ignored);
            }
            if (Consume('{'))
            {
                SkipWhitespace();
                if (Consume('}')) return true;
                for (;;)
                {
                    std::string key;
                    if (!ParseString(key)) return false;
                    SkipWhitespace();
                    if (!Consume(':') || !SkipValue(depth + 1)) return false;
                    SkipWhitespace();
                    if (Consume('}')) return true;
                    if (!Consume(',')) return false;
                    SkipWhitespace();
                }
            }
            if (Consume('['))
            {
                SkipWhitespace();
                if (Consume(']')) return true;
                for (;;)
                {
                    if (!SkipValue(depth + 1)) return false;
                    SkipWhitespace();
                    if (Consume(']')) return true;
                    if (!Consume(',')) return false;
                    SkipWhitespace();
                }
            }
            std::string ignored;
            bool wasString = false;
            return ParseScalar(ignored, wasString);
        }

        bool ReadHexCodeUnit(std::uint32_t& output)
        {
            if (input_.size() - cursor_ < 4) return false;
            std::uint32_t value = 0;
            for (unsigned i = 0; i < 4; ++i)
            {
                const char ch = input_[cursor_++];
                value <<= 4;
                if (ch >= '0' && ch <= '9') value |= static_cast<std::uint32_t>(ch - '0');
                else if (ch >= 'a' && ch <= 'f') value |= static_cast<std::uint32_t>(ch - 'a' + 10);
                else if (ch >= 'A' && ch <= 'F') value |= static_cast<std::uint32_t>(ch - 'A' + 10);
                else return false;
            }
            output = value;
            return true;
        }

        static void AppendUtf8(std::string& output, std::uint32_t codePoint)
        {
            if (codePoint <= 0x7f) output.push_back(static_cast<char>(codePoint));
            else if (codePoint <= 0x7ff)
            {
                output.push_back(static_cast<char>(0xc0 | (codePoint >> 6)));
                output.push_back(static_cast<char>(0x80 | (codePoint & 0x3f)));
            }
            else
            {
                output.push_back(static_cast<char>(0xe0 | (codePoint >> 12)));
                output.push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3f)));
                output.push_back(static_cast<char>(0x80 | (codePoint & 0x3f)));
            }
        }

        static bool IsWhitespace(char ch) noexcept
        {
            return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
        }

        void SkipWhitespace() noexcept
        {
            while (cursor_ < input_.size() && IsWhitespace(input_[cursor_])) ++cursor_;
        }

        bool Consume(char ch) noexcept
        {
            if (cursor_ >= input_.size() || input_[cursor_] != ch) return false;
            ++cursor_;
            return true;
        }

        char Peek() const noexcept
        {
            return cursor_ < input_.size() ? input_[cursor_] : '\0';
        }

        bool AtEnd()
        {
            SkipWhitespace();
            return cursor_ == input_.size();
        }

        std::string_view input_;
        std::size_t cursor_ = 0;
    };

    std::string Normalize(std::string_view value)
    {
        std::string result;
        result.reserve(value.size());
        for (unsigned char ch : value)
            result.push_back(static_cast<char>(std::tolower(ch)));
        return result;
    }

    bool ParseInteger(std::string_view value, std::int32_t& output) noexcept
    {
        if (value.empty()) return false;
        std::int64_t parsed = 0;
        std::size_t cursor = 0;
        bool negative = false;
        if (value[cursor] == '-' || value[cursor] == '+')
        {
            negative = value[cursor] == '-';
            if (++cursor == value.size()) return false;
        }
        for (; cursor < value.size(); ++cursor)
        {
            const char ch = value[cursor];
            if (ch < '0' || ch > '9') return false;
            const int digit = ch - '0';
            if (parsed > ((std::numeric_limits<std::int64_t>::max)() - digit) / 10)
                return false;
            parsed = parsed * 10 + digit;
        }
        if (negative) parsed = -parsed;
        if (parsed < (std::numeric_limits<std::int32_t>::min)() ||
            parsed > (std::numeric_limits<std::int32_t>::max)())
            return false;
        output = static_cast<std::int32_t>(parsed);
        return true;
    }

    bool ParseBoolean(std::string_view value, bool wasString, bool& output)
    {
        const std::string normalized = Normalize(value);
        if (normalized == "true" || normalized == "1" || normalized == "yes" || normalized == "on")
        {
            output = true;
            return true;
        }
        if (normalized == "false" || normalized == "0" || normalized == "no" || normalized == "off")
        {
            output = false;
            return true;
        }
        (void)wasString;
        return false;
    }

    bool ApplySetting(RuntimeSettings& settings, std::string_view key,
        std::string_view value, bool wasString)
    {
        const std::string normalized = Normalize(value);
        const auto setBool = [&](bool& target)
        {
            bool parsed = target;
            if (!ParseBoolean(value, wasString, parsed)) return false;
            target = parsed;
            return true;
        };
        const auto setInteger = [&](std::int32_t& target, std::int32_t low, std::int32_t high)
        {
            std::int32_t parsed = 0;
            if (!ParseInteger(value, parsed)) return false;
            target = (std::max)(low, (std::min)(parsed, high));
            return true;
        };
        if (key == "position")
        {
            static constexpr std::array<std::pair<std::string_view, MinimapCore::Position>, 6> positions{
                std::pair<std::string_view, MinimapCore::Position>{"top-right", MinimapCore::Position::TopRight},
                {"middle-right", MinimapCore::Position::MiddleRight},
                {"bottom-right", MinimapCore::Position::BottomRight},
                {"top-left", MinimapCore::Position::TopLeft},
                {"middle-left", MinimapCore::Position::MiddleLeft},
                {"bottom-left", MinimapCore::Position::BottomLeft}
            };
            if (!wasString) return false;
            for (const auto& item : positions)
                if (normalized == item.first) { settings.core.position = item.second; return true; }
            return false;
        }
        if (key == "map_shape")
        {
            if (!wasString || (normalized != "round" && normalized != "square")) return false;
            settings.core.square = normalized == "square";
            return true;
        }
        if (key == "player_arrow_glow") return setBool(settings.core.playerArrowGlow);
        if (key == "ping_glow") return setBool(settings.core.pingGlow);
        if (key == "waypoint_glow") return setBool(settings.core.waypointGlow);
        if (key == "death_marker_glow") return setBool(settings.core.deathMarkerGlow);
        if (key == "player_arrow_glow_style" || key == "ping_glow_style" || key == "waypoint_glow_style")
        {
            if (!wasString || (normalized != "same-colour" && normalized != "contrasting")) return false;
            const auto style=MinimapArrowGlow::ResolveStyle(normalized);
            if (key == "player_arrow_glow_style") settings.core.playerArrowGlowStyle=style;
            else if (key == "ping_glow_style") settings.core.pingGlowStyle=style;
            else settings.core.waypointGlowStyle=style;
            return true;
        }
        if (key == "offset") return setInteger(settings.core.offset, -1080, 1080);
        if (key == "map_orientation")
        {
            if (!wasString) return false;
            if (normalized == "north-up") settings.core.orientation = MinimapCore::Orientation::NorthUp;
            else if (normalized == "rotating") settings.core.orientation = MinimapCore::Orientation::Rotating;
            else return false;
            return true;
        }
        // The host resolves and validates SDL bindings from declared settings.
        if (std::find(kKeybindSettings.begin(), kKeybindSettings.end(), key) != kKeybindSettings.end())
            return wasString;
        if (key == "render_camera_fallback") return setBool(settings.renderCameraFallback);
        if (key == "map_sample_step") return setInteger(settings.core.sampleStep, 1, 4);
        if (key == "max_icons") return setInteger(settings.core.maxDrawnPoints, 8, 128);
        if (key == "map_light") return setInteger(settings.core.mapLight, 0, 100);
        if (key == "heading_smoothing_ms") return setInteger(settings.core.headingSmoothingMs, 0, 250);
        if (key == "scale_percent")
        {
            std::int32_t parsed = 0;
            if (!ParseInteger(value, parsed)) return false;
            parsed = (std::max)(50, (std::min)(parsed, 200));
            settings.core.scalePercent = ((parsed + 12) / 25) * 25;
            return true;
        }
        if (key == "icon_style")
        {
            if (!wasString || (normalized != "original" && normalized != "world-map")) return false;
            settings.core.worldMapIconStyle = normalized != "original";
            return true;
        }
        if (key == "map_style")
        {
            if (!wasString || (normalized != "default" && normalized != "original")) return false;
            settings.core.defaultMapStyle = normalized == "default";
            return true;
        }
        if (key == "show_fog_of_war") return setBool(settings.core.showFog);
        if (key == "show_world_markers") return setBool(settings.core.showWorldMarkers);
        if (key == "show_other_players") return setBool(settings.core.showOtherPlayers);
        if (key == "show_pings") return setBool(settings.core.showPings);
        if (key == "show_waypoints") return setBool(settings.core.showWaypoints);
        if (key == "show_death_markers") return setBool(settings.core.showDeathMarkers);
        if (key == "show_map") return setBool(settings.core.showMap);
        if (key == "show_clock") return setBool(settings.core.showClock);
        if (key == "show_weather") return setBool(settings.core.showWeather);
        return true;
    }

    void SF_NATIVE_CALL Log(const SFNativeHostV1& host, SFNativeLogLevelV1 level,
        const char* message) noexcept
    {
        if (host.log == nullptr || message == nullptr) return;
        std::size_t length = 0;
        while (length < SF_NATIVE_MAX_LOG_BYTES && message[length] != '\0') ++length;
        host.log(host.package_context, level,
            reinterpret_cast<const std::uint8_t*>(message), static_cast<std::uint32_t>(length));
    }

    bool IsSafeAssetPath(const char* path, std::size_t& length) noexcept
    {
        if (path == nullptr) return false;
        length = 0;
        while (length <= SF_NATIVE_MAX_ASSET_PATH_BYTES && path[length] != '\0') ++length;
        if (length == 0 || length > SF_NATIVE_MAX_ASSET_PATH_BYTES ||
            path[0] == '/' || path[0] == '\\' || (length > 1 && path[1] == ':'))
            return false;
        std::size_t componentStart = 0;
        for (std::size_t i = 0; i <= length; ++i)
        {
            if (i != length && path[i] != '/' && path[i] != '\\')
            {
                if (path[i] == ':') return false;
                continue;
            }
            const std::size_t componentLength = i - componentStart;
            if (componentLength == 0 ||
                (componentLength == 1 && path[componentStart] == '.') ||
                (componentLength == 2 && path[componentStart] == '.' && path[componentStart + 1] == '.'))
                return false;
            componentStart = i + 1;
        }
        return true;
    }

    bool ReadPackageAsset(void* context, const char* path,
        std::vector<std::uint8_t>& output)
    {
        if (context == nullptr) return false;
        const auto& host = *static_cast<const SFNativeHostV1*>(context);
        std::size_t pathLength = 0;
        if (!IsSafeAssetPath(path, pathLength) || host.read_asset == nullptr) return false;
        const auto* pathBytes = reinterpret_cast<const std::uint8_t*>(path);
        std::uint32_t required = 0;
        const SFNativeStatusV1 probe = host.read_asset(host.package_context, pathBytes,
            static_cast<std::uint32_t>(pathLength), nullptr, 0, &required);
        if (probe != SF_NATIVE_STATUS_BUFFER_TOO_SMALL &&
            !(probe == SF_NATIVE_STATUS_OK && required == 0))
            return false;
        if (required > SF_NATIVE_MAX_ASSET_BYTES) return false;
        output.resize(required);
        if (required == 0) return true;
        std::uint32_t actual = 0;
        const SFNativeStatusV1 read = host.read_asset(host.package_context, pathBytes,
            static_cast<std::uint32_t>(pathLength), output.data(), required, &actual);
        if (read != SF_NATIVE_STATUS_OK || actual != required)
        {
            output.clear();
            return false;
        }
        return true;
    }

    SFNativeStatusV1 ReadSettings(const SFNativeHostV1& host, RuntimeSettings& output)
    {
        if (host.read_settings_json == nullptr) return SF_NATIVE_STATUS_UNAVAILABLE;
        std::uint32_t required = 0;
        SFNativeStatusV1 status = host.read_settings_json(host.package_context,
            nullptr, 0, &required);
        if (status != SF_NATIVE_STATUS_BUFFER_TOO_SMALL &&
            !(status == SF_NATIVE_STATUS_OK && required == 0))
            return status;
        if (required > SF_NATIVE_MAX_SETTINGS_JSON_BYTES) return SF_NATIVE_STATUS_TOO_LARGE;
        std::string json(required, '\0');
        if (required != 0)
        {
            std::uint32_t actual = 0;
            status = host.read_settings_json(host.package_context,
                reinterpret_cast<std::uint8_t*>(json.data()), required, &actual);
            if (status != SF_NATIVE_STATUS_OK) return status;
            if (actual != required) return SF_NATIVE_STATUS_FAILED;
        }
        bool invalidSetting = false;
        JsonReader reader(json);
        if (!reader.Parse([&](std::string_view key, std::string_view value, bool wasString)
            { return ApplySetting(output, key, value, wasString); }, invalidSetting))
            return SF_NATIVE_STATUS_INVALID_ARGUMENT;
        return invalidSetting ? SF_NATIVE_STATUS_INVALID_ARGUMENT : SF_NATIVE_STATUS_OK;
    }

    struct PluginState;

    SFNativeStatusV1 SF_NATIVE_CALL OnOverlayFrame(void* context,
        const SFOverlayFrameV1* overlayFrame, const SFOverlayEncoderV1* encoder) noexcept;

    class EncoderSink final : public MinimapCore::DrawSink
    {
    public:
        EncoderSink(PluginState& state, const SFOverlayFrameV3& overlayFrame,
            const SFOverlayEncoderV3& encoder,
            std::vector<SFOverlayRectangleV1>& rectangleBuffer,
            std::vector<SFOverlayTextureCommandV2>& textureBuffer) noexcept;

        void DrawTerrain(const MinimapRenderApi::TerrainCommand& command) override;
        void DrawRectangles(const MinimapRenderApi::RectangleCommand* commands,
            std::size_t count) override;
        void DrawTextures(const MinimapRenderApi::TextureCommand* commands,
            std::size_t count) override;
        SFNativeStatusV1 Result() const noexcept { return result_; }

    private:
        bool ConvertTexture(const MinimapRenderApi::TextureView& source,
            SFOverlayTextureV1& output) noexcept;
        bool ConvertFog(const MinimapRenderApi::FogTextureView& source,
            SFOverlayTextureV1& output);
        void DrawEffect(const MinimapRenderApi::TextureCommand& command);
        bool ConsumePrimitives(std::size_t count) noexcept;
        void Fail(SFNativeStatusV1 status) noexcept;

        PluginState& state_;
        const SFOverlayFrameV3& overlayFrame_;
        const SFOverlayEncoderV3& encoder_;
        SFNativeStatusV1 result_ = SF_NATIVE_STATUS_OK;
        std::vector<SFOverlayRectangleV1>& rectangles_;
        std::vector<SFOverlayTextureCommandV2>& textures_;
        bool terrainSubmitted_ = false;
        std::uint32_t submittedPrimitives_ = 0;
    };

    // ShroudForge keeps the registration host alive until process exit.
    // Activation-scoped samples and all service tables stay in PluginState.
    std::atomic<const ShroudforgeModHost*> cameraHost{nullptr};

    struct PluginState
    {
        explicit PluginState(const SFNativeHostV1& sourceHost)
            : host(sourceHost)
        {
            publishedSettings = std::make_shared<const RuntimeSettings>(RuntimeSettings{});
        }

        SFNativeHostV1 host{};
        SFMapServiceV1 map{};
        std::uint64_t cameraEpoch = 0; // Control thread, scoped to consecutive valid samples.
        SFOverlayServiceV1 overlay{};
        SFKeybindServiceV1 keybinds{};
        SFOverlayRegistrationV1 registration = 0;
        bool registered = false;
        bool stopRequested = false;
        SFNotificationServiceV1 notifications{};
        bool servicesRevoked = false;
        bool servicesDrained = false;
        MinimapActivationGuard activationGuard;
        MinimapCore core;
        std::vector<MinimapCore::WorldPoint> normalizedMapPoints;
        MarkerNormalizationKey normalizedMapKey{};
        bool normalizedMapMarkersAvailable = false;
        MarkerCache worldMarkers;
        MarkerCache remotePlayers;
        MarkerCache deaths;
        MarkerCache waypoints;
        MarkerCache pings;
        MarkerCache discovery;
        std::vector<SFOverlayRectangleV1> encodedRectangles;
        std::vector<SFOverlayTextureCommandV2> encodedTextures;
        std::vector<std::uint32_t> terrainShaderWords;
        std::vector<std::uint32_t> effectShaderWords;
        SFOverlayShaderV1 terrainShader{};
        SFOverlayShaderV1 effectShader{};
        std::vector<std::uint8_t> cachedFogRgba;
        std::uint64_t cachedFogSessionGeneration = 0;
        std::uint64_t cachedFogRevision = 0;
        std::uint32_t cachedFogColumns = 0;
        std::uint32_t cachedFogRows = 0;
        float cachedFogWorldWidth = 0.0f;
        float cachedFogWorldHeight = 0.0f;
        std::uint64_t cachedFogResourceRevision = 0;
        bool cachedFogValid = false;
        std::shared_ptr<const RuntimeSettings> publishedSettings;
        std::shared_ptr<const RuntimeSettings> pendingSettings;
        std::atomic<std::uint32_t> callbackCount{ 0 };
        std::atomic_flag callbackBusy = ATOMIC_FLAG_INIT;
        std::atomic<bool> stopping{ false };
        std::atomic<bool> visible{ true };
        std::atomic<std::int32_t> zoomStep{ 0 };
        std::atomic<std::int32_t> liveScalePercent{ 100 };
        std::int32_t configuredScalePercent = 100;
        std::atomic<std::uint32_t> overlayStatus{ SF_NATIVE_STATUS_UNAVAILABLE };
        std::atomic<std::uint32_t> overlayReason{ SF_OVERLAY_REASON_NONE };
        std::uint64_t settingsPollAccumulatorUs = 0;
        std::uint64_t inputSessionGeneration = 0;
        std::atomic<std::shared_ptr<const MinimapCore::PlayerView>> localCamera;
        std::atomic<unsigned> frameResult{0};
        unsigned lastReport = ~0u;
    };

    struct PluginControl
    {
        std::mutex lifecycleMutex;
        PluginState* state = nullptr;
    };

    PluginControl& Control()
    {
        static PluginControl control;
        return control;
    }

    bool ValidateHost(const SFNativeHostV1* host) noexcept
    {
        if (host == nullptr || host->struct_size < sizeof(SFNativeHostV1) ||
            host->abi_version != SF_NATIVE_HOST_ABI_V1 || host->package_id_utf8 == nullptr ||
            host->package_id_length != sizeof("minimap_mod") - 1 ||
            std::memcmp(host->package_id_utf8, "minimap_mod", sizeof("minimap_mod") - 1) != 0 ||
            host->package_generation == 0 || host->process_target != SF_NATIVE_TARGET_CLIENT ||
            host->package_context == nullptr || host->log == nullptr ||
            host->read_settings_json == nullptr || host->read_asset == nullptr ||
            host->query_service == nullptr || host->revoke_services == nullptr ||
            host->drain_services == nullptr)
            return false;
        return true;
    }

    bool QueryServices(const SFNativeHostV1& host, SFMapServiceV1& map,
        SFOverlayServiceV1& overlay, SFKeybindServiceV1& keybinds)
    {
        const auto* mapName = reinterpret_cast<const std::uint8_t*>(SF_NATIVE_SERVICE_MAP_V1);
        SFNativeStatusV1 status = host.query_service(host.package_context, mapName,
            static_cast<std::uint32_t>(std::strlen(SF_NATIVE_SERVICE_MAP_V1)),
            SF_MAP_SERVICE_VERSION, sizeof(map), &map);
        // The supported local-camera reader does not depend on map capture.
        // Never call a partial table or soften a contract/permission error.
        if (status != SF_NATIVE_STATUS_OK)
        {
            const auto* bridge = cameraHost.load(std::memory_order_acquire);
            const bool optional = (status == SF_NATIVE_STATUS_UNAVAILABLE ||
                status == SF_NATIVE_STATUS_BUSY || status == SF_NATIVE_STATUS_FAILED) &&
                bridge && bridge->read_local_camera;
            char line[128]{};
            std::snprintf(line, sizeof(line), "Minimap shroudforge.map v1 query status=%d, mode=%s",
                static_cast<int>(status), optional ? "local-camera" : "unavailable");
            Log(host, optional ? SF_NATIVE_LOG_WARN : SF_NATIVE_LOG_ERROR, line);
            if (!optional) return false;
            map = {};
        }
        else if (map.size < sizeof(map) || map.version != SF_MAP_SERVICE_VERSION ||
            !map.acquire || !map.release)
        {
            Log(host, SF_NATIVE_LOG_ERROR, "Minimap received an incomplete shroudforge.map v1 table.");
            return false;
        }
        const auto* overlayName = reinterpret_cast<const std::uint8_t*>(SF_NATIVE_SERVICE_OVERLAY_V1);
        status = host.query_service(host.package_context, overlayName,
            static_cast<std::uint32_t>(std::strlen(SF_NATIVE_SERVICE_OVERLAY_V1)),
            SF_OVERLAY_PROGRAMMABLE_SERVICE_VERSION, sizeof(overlay), &overlay);
        if (status != SF_NATIVE_STATUS_OK || overlay.size < sizeof(overlay) ||
            overlay.version != SF_OVERLAY_PROGRAMMABLE_SERVICE_VERSION || overlay.register_frame == nullptr ||
            overlay.unregister_frame == nullptr || overlay.read_status == nullptr)
        {
            Log(host, SF_NATIVE_LOG_ERROR, "Enshrouded Minimap (ShroudForge) needs programmable shroudforge.overlay v3.");
            return false;
        }
        const auto* keybindName = reinterpret_cast<const std::uint8_t*>(SF_NATIVE_SERVICE_KEYBINDS_V1);
        status = host.query_service(host.package_context, keybindName,
            static_cast<std::uint32_t>(std::strlen(SF_NATIVE_SERVICE_KEYBINDS_V1)),
            1, sizeof(keybinds), &keybinds);
        if (status != SF_NATIVE_STATUS_OK || keybinds.size < sizeof(keybinds) ||
            keybinds.version != 1 || keybinds.read_keybind == nullptr)
        {
            Log(host, SF_NATIVE_LOG_ERROR, "Enshrouded Minimap (ShroudForge) needs shroudforge.keybinds v1 (SDL Hotkey Manager).");
            return false;
        }
        return true;
    }

    std::uint64_t ShaderRevision(const std::uint8_t* bytes, std::size_t size) noexcept
    {
        std::uint64_t hash = UINT64_C(14695981039346656037);
        for (std::size_t index = 0; index < size; ++index)
        {
            hash ^= bytes[index];
            hash *= UINT64_C(1099511628211);
        }
        return hash == 0 ? 1 : hash;
    }

    SFNativeStatusV1 LoadShader(PluginState& state, const char* assetPath,
        std::uint64_t programId, std::vector<std::uint32_t>& words,
        SFOverlayShaderV1& shader)
    {
        std::vector<std::uint8_t> bytes;
        if (!ReadPackageAsset(&state.host, assetPath, bytes))
            return SF_NATIVE_STATUS_NOT_FOUND;
        if (bytes.size() < 20 || bytes.size() > SF_OVERLAY_MAX_SHADER_BYTES ||
            bytes.size() % sizeof(std::uint32_t) != 0)
            return SF_NATIVE_STATUS_INVALID_ARGUMENT;
        std::uint32_t header[2]{};
        std::memcpy(header, bytes.data(), sizeof(header));
        if (header[0] != UINT32_C(0x07230203) || header[1] != UINT32_C(0x00010000))
            return SF_NATIVE_STATUS_INVALID_ARGUMENT;

        words.resize(bytes.size() / sizeof(std::uint32_t));
        std::memcpy(words.data(), bytes.data(), bytes.size());
        shader = {};
        shader.size = sizeof(SFOverlayShaderV1);
        shader.version = SF_OVERLAY_SHADER_VERSION;
        shader.program_id = programId;
        shader.revision = ShaderRevision(bytes.data(), bytes.size());
        shader.spirv = words.data();
        shader.spirv_bytes = static_cast<std::uint32_t>(bytes.size());
        return SF_NATIVE_STATUS_OK;
    }

    bool ValidTargetMetadata(const SFOverlayFrameV3& frame) noexcept
    {
        if (frame.base.size < sizeof(SFOverlayFrameV3) ||
            frame.base.version != SF_OVERLAY_PROGRAMMABLE_SERVICE_VERSION ||
            frame.target_encoding > SF_OVERLAY_TARGET_HDR10_PQ ||
            frame.reserved[0] != 0 || frame.reserved[1] != 0 || frame.reserved[2] != 0 ||
            frame.reserved_float != 0.0f ||
            !std::isfinite(frame.diffuse_white_nits) || frame.diffuse_white_nits <= 0.0f ||
            frame.diffuse_white_nits > 10000.0f ||
            !std::isfinite(frame.linear_unit_nits) || frame.linear_unit_nits < 0.0f ||
            frame.linear_unit_nits > 10000.0f ||
            !std::isfinite(frame.pq_peak_nits) || frame.pq_peak_nits < 0.0f)
            return false;
        if (frame.target_encoding == SF_OVERLAY_TARGET_SRGB_VALUES)
            return frame.linear_unit_nits == 0.0f && frame.pq_peak_nits == 0.0f;
        if (frame.target_encoding == SF_OVERLAY_TARGET_SCRGB_LINEAR)
            return frame.linear_unit_nits > 0.0f && frame.pq_peak_nits == 0.0f;
        return frame.linear_unit_nits == 0.0f && frame.pq_peak_nits >= frame.diffuse_white_nits &&
            frame.pq_peak_nits <= 10000.0f;
    }

    void QueryOptionalNotifications(PluginState& state)
    {
        SFNotificationServiceV1 service{};
        const auto* name = reinterpret_cast<const std::uint8_t*>(SF_NATIVE_SERVICE_NOTIFICATIONS_V1);
        const auto status = state.host.query_service(state.host.package_context, name,
            static_cast<std::uint32_t>(std::strlen(SF_NATIVE_SERVICE_NOTIFICATIONS_V1)),
            SF_NOTIFICATION_SERVICE_VERSION, sizeof(service), &service);
        if (status == SF_NATIVE_STATUS_OK && service.size >= sizeof(service) &&
            service.version == SF_NOTIFICATION_SERVICE_VERSION && service.context && service.publish)
            state.notifications = service;
    }

    void PublishVisibilityNotice(PluginState& state, bool visible)
    {
        // Control thread only. The feed is optional and cannot govern input or rendering.
        const auto& service = state.notifications;
        if (!service.publish) return;
        constexpr std::string_view id = "visibility";
        constexpr std::string_view title = "Minimap";
        const std::string_view message = visible ? "Minimap overlay shown." : "Minimap overlay hidden.";
        (void)service.publish(service.context,
            reinterpret_cast<const std::uint8_t*>(id.data()), static_cast<std::uint32_t>(id.size()),
            reinterpret_cast<const std::uint8_t*>(title.data()), static_cast<std::uint32_t>(title.size()),
            reinterpret_cast<const std::uint8_t*>(message.data()), static_cast<std::uint32_t>(message.size()), 0);
    }

    SFNativeStatusV1 Initialize(void* context, const SFNativeHostV1* host)
    {
        if (!ValidateHost(host)) return SF_NATIVE_STATUS_INVALID_ARGUMENT;
        try
        {
            auto& control = Control();
            if (context != &control) return SF_NATIVE_STATUS_INVALID_ARGUMENT;
            std::lock_guard<std::mutex> lock(control.lifecycleMutex);
            if (control.state != nullptr) return SF_NATIVE_STATUS_BUSY;
            auto state = std::unique_ptr<PluginState>(new (std::nothrow) PluginState(*host));
            if (!state) return SF_NATIVE_STATUS_FAILED;
            if (!QueryServices(*host, state->map, state->overlay, state->keybinds)) return SF_NATIVE_STATUS_UNAVAILABLE;
            if (!state->activationGuard.TryAcquire())
            {
                Log(*host, SF_NATIVE_LOG_WARN, "Another Minimap backend already owns this process.");
                return SF_NATIVE_STATUS_BUSY;
            }
            RuntimeSettings initialSettings{};
            SFNativeStatusV1 settingsStatus = ReadSettings(*host, initialSettings);
            if (settingsStatus != SF_NATIVE_STATUS_OK)
            {
                Log(*host, SF_NATIVE_LOG_WARN, "Minimap settings could not be parsed; using defaults.");
                initialSettings = RuntimeSettings{};
            }
            state->configuredScalePercent = initialSettings.core.scalePercent;
            state->liveScalePercent.store(initialSettings.core.scalePercent);
            state->core.UpdateSettings(initialSettings.core);
            std::atomic_store_explicit(&state->publishedSettings,
                std::make_shared<const RuntimeSettings>(initialSettings), std::memory_order_release);
            const MinimapAssets::Reader assetReader{ const_cast<SFNativeHostV1*>(&state->host),
                &ReadPackageAsset };
            if (!state->core.LoadProductAssets(assetReader) ||
                state->core.ProductAssets().WorldMap(false) == nullptr)
            {
                Log(*host, SF_NATIVE_LOG_ERROR,
                    "Minimap initialization failed: package atlas assets are unavailable.");
                return SF_NATIVE_STATUS_NOT_FOUND;
            }
            const SFNativeStatusV1 terrainShaderStatus = LoadShader(*state,
                MinimapOverlayPrograms::TerrainShaderPath, MinimapOverlayPrograms::TerrainProgramId,
                state->terrainShaderWords, state->terrainShader);
            const SFNativeStatusV1 effectShaderStatus = LoadShader(*state,
                MinimapOverlayPrograms::EffectShaderPath, MinimapOverlayPrograms::EffectProgramId,
                state->effectShaderWords, state->effectShader);
            if (terrainShaderStatus != SF_NATIVE_STATUS_OK || effectShaderStatus != SF_NATIVE_STATUS_OK)
            {
                Log(*host, SF_NATIVE_LOG_ERROR,
                    "Minimap initialization failed: packaged programmable fragment assets are missing or malformed.");
                return terrainShaderStatus != SF_NATIVE_STATUS_OK ? terrainShaderStatus : effectShaderStatus;
            }
            SFOverlayStatusV1 initialOverlayStatus{};
            const SFNativeStatusV1 overlayStatusResult = state->overlay.read_status(
                state->overlay.context, sizeof(initialOverlayStatus), &initialOverlayStatus);
            if (overlayStatusResult != SF_NATIVE_STATUS_OK ||
                initialOverlayStatus.size < sizeof(initialOverlayStatus) ||
                initialOverlayStatus.version != SF_OVERLAY_PROGRAMMABLE_SERVICE_VERSION)
            {
                Log(*host, SF_NATIVE_LOG_ERROR, "Minimap could not read overlay availability status.");
                return overlayStatusResult == SF_NATIVE_STATUS_OK ?
                    SF_NATIVE_STATUS_ABI_MISMATCH : overlayStatusResult;
            }
            state->overlayStatus.store(initialOverlayStatus.status, std::memory_order_release);
            state->overlayReason.store(initialOverlayStatus.reason, std::memory_order_release);
            if (initialOverlayStatus.reason == SF_OVERLAY_REASON_AWAIT_OBSERVED_CREATE ||
                (initialOverlayStatus.status == SF_NATIVE_STATUS_OK &&
                    initialOverlayStatus.device_generation == 0))
                Log(*host, SF_NATIVE_LOG_WARN,
                    "Minimap overlay is waiting for an observed swapchain; drawing is not available yet.");
            else if (initialOverlayStatus.reason == SF_OVERLAY_REASON_DEVICE_LOST)
                Log(*host, SF_NATIVE_LOG_WARN,
                    "Minimap overlay reports a lost device; drawing remains unavailable until recovery.");
            else if (initialOverlayStatus.status != SF_NATIVE_STATUS_OK ||
                initialOverlayStatus.reason != SF_OVERLAY_REASON_NONE)
                Log(*host, SF_NATIVE_LOG_WARN,
                    "Minimap overlay reports an unavailable host status; drawing is paused.");
            const SFNativeStatusV1 registrationStatus = state->overlay.register_frame(
                state->overlay.context, &OnOverlayFrame, state.get(), &state->registration);
            if (registrationStatus != SF_NATIVE_STATUS_OK)
            {
                Log(*host, SF_NATIVE_LOG_ERROR, "Minimap could not register the overlay frame callback.");
                return registrationStatus == SF_NATIVE_STATUS_OK ? SF_NATIVE_STATUS_FAILED : registrationStatus;
            }
            state->registered = true;
            QueryOptionalNotifications(*state);
            control.state = state.release();
            return SF_NATIVE_STATUS_OK;
        }
        catch (...)
        {
            Log(*host, SF_NATIVE_LOG_ERROR, "Minimap initialization failed with an internal error.");
            return SF_NATIVE_STATUS_FAILED;
        }
    }

    MinimapCore::SnapshotMeta ConvertMeta(const SFMapSnapshotMetaV1& source,
        const MinimapCore::SessionView& session, bool featureAvailable) noexcept
    {
        const bool sameSessionClock = source.session_generation == session.generation &&
            source.clock_domain != 0 && source.clock_domain == session.clockDomain;
        return { featureAvailable && source.status == SF_MAP_READY && sameSessionClock,
            source.session_generation, source.revision, source.published_at_ms,
            source.freshness_limit_ms, source.clock_domain };
    }

    bool ValidateFog(const SFMapFogViewV1& fog) noexcept
    {
        if (fog.meta.status != SF_MAP_READY) return true;
        if (fog.columns == 0 || fog.rows == 0 || fog.tiles == nullptr ||
            fog.world_width <= 0.0f || fog.world_height <= 0.0f ||
            !std::isfinite(fog.world_width) || !std::isfinite(fog.world_height))
            return false;
        const std::uint64_t tiles = static_cast<std::uint64_t>(fog.columns) * fog.rows;
        if (tiles > (kMaximumFogBytes / 1024)) return false;
        const std::uint64_t required = tiles * 1024;
        return fog.byte_count == required && required <= kMaximumFogBytes;
    }

    // Camera sampling may contend for the ECS lock. Only the control thread
    // calls into the host. A render callback only borrows a bounded snapshot.
    unsigned RefreshCamera(PluginState& state, const SFMapFrameV1& frame, bool allow)
    {
        const auto* host = cameraHost.load(std::memory_order_acquire);
        const auto status = frame.player.meta.status;
        const bool missing = status == SF_MAP_NOT_CAPTURED || status == SF_MAP_STALE ||
            (status == SF_MAP_READY && !(frame.player.pose.flags & SF_MAP_POSE_VALID) &&
             !(frame.player.camera.flags & SF_MAP_POSE_VALID));
        const bool standalone = !state.map.acquire;
        if (!allow || !host || !host->read_local_camera || (!standalone &&
            (!missing || !frame.session_generation || !(frame.supported_features & SF_MAP_FEATURE_PLAYER) ||
             frame.clock_domain != SF_MAP_CLOCK_DOMAIN_WINDOWS_TICK64)))
        {
            state.localCamera.store(nullptr);
            return 0;
        }
        double v[SHROUDFORGE_MOD_NATIVE_CAMERA_VALUES]{};
        const unsigned result = host->read_local_camera(host, v, std::size(v));
        if (result != 1)
        {
            // A busy reader can reuse the same session's last sample only
            // until its short expiry. Ambiguity and access loss clear it now.
            if (standalone || result != 5) state.localCamera.store(nullptr);
            return result;
        }
        const double x=v[3], y=v[4], z=v[5], w=v[6];
        const double n=x*x+y*y+z*z+w*w;
        if (!(v[0]>1 && v[0]<10304 && v[2]>1 && v[2]<10304 &&
            v[1]>-2000 && v[1]<5000 && n>=0.9 && n<=1.1))
        {
            state.localCamera.store(nullptr);
            return 9;
        }
        auto p = std::make_shared<MinimapCore::PlayerView>();
        if (standalone)
        {
            // Successful read_local_camera requires a world and a single local
            // input. Without a host session token no failed read can be reused.
            if (!state.localCamera.load()) ++state.cameraEpoch;
            const auto now = GetTickCount64();
            p->meta = {true,state.cameraEpoch,now,now,200,SF_MAP_CLOCK_DOMAIN_WINDOWS_TICK64};
        }
        else p->meta = {true,frame.session_generation,frame.now_ms,frame.now_ms,250,frame.clock_domain};
        p->valid = p->hasHeading = true;
        p->worldX = static_cast<float>(v[0]);
        p->worldZ = static_cast<float>(v[2]);
        p->headingRadians = static_cast<float>(std::atan2(2*(w*y+x*z)/n,1-2*(y*y+z*z)/n));
        state.localCamera.store(std::move(p));
        return 1;
    }

    bool ConvertFrame(PluginState& state, const SFOverlayFrameV1& overlayFrame,
        const RuntimeSettings& settings, MinimapCore::FrameInput& input)
    {
        if (overlayFrame.size < sizeof(SFOverlayFrameV1) ||
            overlayFrame.version != SF_OVERLAY_PROGRAMMABLE_SERVICE_VERSION ||
            overlayFrame.map_frame == nullptr || overlayFrame.width == 0 || overlayFrame.height == 0 ||
            overlayFrame.width > 32768 || overlayFrame.height > 32768 ||
            overlayFrame.device_generation == 0)
            return false;
        const SFMapFrameV1& frame = *overlayFrame.map_frame;
        if (frame.size < sizeof(SFMapFrameV1) || frame.version != SF_MAP_SERVICE_VERSION)
            return false;
        input = {};
        input.viewport = { overlayFrame.width, overlayFrame.height };
        input.visible = state.visible.load(std::memory_order_acquire);
        input.zoomStep = state.zoomStep.load(std::memory_order_acquire);
        if (!state.map.acquire)
        {
            // The overlay supplies a disabled snapshot without a map owner.
            // Never fabricate map data or override an explicit menu/no-session.
            if (settings.renderCameraFallback && frame.status == SF_MAP_DISABLED &&
                !(frame.state_flags & SF_MAP_STATE_MENU) && !frame.supported_features &&
                frame.clock_domain == SF_MAP_CLOCK_DOMAIN_WINDOWS_TICK64)
            {
                if (auto p = state.localCamera.load())
                {
                    input.session.active = input.session.gameplay = true;
                    input.session.generation = p->meta.sessionGeneration;
                    input.session.clockDomain = frame.clock_domain;
                    input.session.nowMonotonicMs = frame.now_ms;
                    input.player = *p;
                }
            }
            return true;
        }
        if (frame.status != SF_MAP_READY) return true;
        input.session.active = (frame.state_flags & SF_MAP_STATE_ACTIVE) != 0;
        input.session.gameplay = (frame.state_flags & SF_MAP_STATE_GAMEPLAY) != 0;
        input.session.menu = (frame.state_flags & SF_MAP_STATE_MENU) != 0;
        input.session.focused = (frame.state_flags & SF_MAP_STATE_FOCUSED) != 0;
        input.session.generation = frame.session_generation;
        input.session.clockDomain = frame.clock_domain;
        input.session.nowMonotonicMs = frame.now_ms;

        const bool hasPlayerFeature = (frame.supported_features & SF_MAP_FEATURE_PLAYER) != 0;
        input.player.meta = ConvertMeta(frame.player.meta, input.session, hasPlayerFeature);
        const SFMapPoseV1* pose = nullptr;
        if ((frame.player.pose.flags & SF_MAP_POSE_VALID) != 0)
            pose = &frame.player.pose;
        else if (settings.renderCameraFallback && (frame.player.camera.flags & SF_MAP_POSE_VALID) != 0)
            pose = &frame.player.camera;
        if (pose != nullptr && std::isfinite(pose->position[0]) &&
            std::isfinite(pose->position[2]))
        {
            input.player.valid = true;
            input.player.worldX = pose->position[0];
            input.player.worldZ = pose->position[2];
            input.player.hasHeading = (pose->flags & SF_MAP_POSE_HEADING) != 0 &&
                std::isfinite(pose->heading_radians);
            input.player.headingRadians = input.player.hasHeading ? pose->heading_radians : 0.0f;
        }

        const std::uint32_t worldCount = frame.world_markers.meta.status == SF_MAP_READY ? frame.world_markers.count : 0;
        const std::uint32_t remoteCount = frame.remote_players.meta.status == SF_MAP_READY ? frame.remote_players.count : 0;
        const std::uint32_t deathsCount = frame.deaths.meta.status == SF_MAP_READY ? frame.deaths.count : 0;
        const std::uint32_t waypointsCount = frame.waypoints.meta.status == SF_MAP_READY ? frame.waypoints.count : 0;
        const std::uint32_t pingsCount = frame.pings.meta.status == SF_MAP_READY ? frame.pings.count : 0;
        const std::uint32_t discoveryCount = frame.discovery.meta.status == SF_MAP_READY ? frame.discovery.count : 0;
        const std::uint64_t totalCount = static_cast<std::uint64_t>(worldCount) + remoteCount +
            deathsCount + waypointsCount + pingsCount + discoveryCount;
        if (totalCount > kMaximumMarkerRecordsPerFrame) return false;

        const std::uint64_t generation = frame.session_generation;
        if (!state.worldMarkers.Refresh(frame.world_markers, generation, frame.now_ms,
                MarkerCacheMode::WorldMap) ||
            !state.remotePlayers.Refresh(frame.remote_players, generation, frame.now_ms,
                MarkerCacheMode::Overlay) ||
            !state.deaths.Refresh(frame.deaths, generation, frame.now_ms,
                MarkerCacheMode::Overlay) ||
            !state.waypoints.Refresh(frame.waypoints, generation, frame.now_ms,
                MarkerCacheMode::Waypoint) ||
            !state.pings.Refresh(frame.pings, generation, frame.now_ms,
                MarkerCacheMode::Overlay) ||
            !state.discovery.Refresh(frame.discovery, generation, frame.now_ms,
                MarkerCacheMode::VisibleMap))
            return false;

        const auto setView = [&](MinimapCore::SnapshotMeta& target,
            const SFMapMarkerViewV1& source, std::uint32_t feature)
        {
            target = ConvertMeta(source.meta, input.session,
                (frame.supported_features & feature) != 0);
        };
        setView(input.remotePlayers.meta, frame.remote_players, SF_MAP_FEATURE_MARKERS);
        input.remotePlayers.markers = { state.remotePlayers.Markers().data(), state.remotePlayers.Markers().size() };
        setView(input.deaths.meta, frame.deaths, SF_MAP_FEATURE_DEATHS);
        input.deaths.markers = { state.deaths.Markers().data(), state.deaths.Markers().size() };
        setView(input.waypoints.meta, frame.waypoints, SF_MAP_FEATURE_MARKERS);
        input.waypoints.markers = { state.waypoints.Markers().data(), state.waypoints.Markers().size() };
        setView(input.pings.meta, frame.pings, SF_MAP_FEATURE_MARKERS);
        input.pings.markers = { state.pings.Markers().data(), state.pings.Markers().size() };

        const bool hasWorldFeature = (frame.supported_features & SF_MAP_FEATURE_WORLD) != 0;
        const bool hasDiscoveryFeature = (frame.supported_features & SF_MAP_FEATURE_DISCOVERY) != 0;
        MinimapCore::MapMarkerInput mapMarkers{};
        mapMarkers.worldMap.meta = ConvertMeta(frame.world_markers.meta, input.session,
            hasWorldFeature);
        mapMarkers.worldMap.markers = { state.worldMarkers.MapCandidates().data(),
            state.worldMarkers.MapCandidates().size() };
        mapMarkers.visibleMap.meta = ConvertMeta(frame.discovery.meta, input.session,
            hasDiscoveryFeature);
        mapMarkers.visibleMap.markers = { state.discovery.MapCandidates().data(),
            state.discovery.MapCandidates().size() };
        mapMarkers.waypoints.meta = ConvertMeta(frame.waypoints.meta, input.session,
            (frame.supported_features & SF_MAP_FEATURE_MARKERS) != 0);
        mapMarkers.waypoints.markers = { state.waypoints.MapCandidates().data(),
            state.waypoints.MapCandidates().size() };
        if (!settings.core.showWaypoints)
            mapMarkers.waypoints.markers.size = 0;
        mapMarkers.worldMapLayoutSupported = hasWorldFeature;
        mapMarkers.showWorldMarkers = settings.core.showWorldMarkers;
        mapMarkers.liveMarkerLayoutSupported = hasDiscoveryFeature;
        mapMarkers.showPings = settings.core.showPings;
        const MarkerNormalizationKey normalizationKey = MakeMarkerNormalizationKey(frame,
            mapMarkers, input.session, settings.core.showWaypoints);
        if (!SameMarkerNormalizationKey(state.normalizedMapKey, normalizationKey))
        {
            state.normalizedMapMarkersAvailable = state.core.NormalizeMapMarkers(mapMarkers,
                input.session, state.normalizedMapPoints);
            state.normalizedMapKey = normalizationKey;
            if (!state.normalizedMapMarkersAvailable)
                state.normalizedMapPoints.clear();
        }

        if (mapMarkers.worldMapLayoutSupported && mapMarkers.showWorldMarkers)
            input.map.meta = mapMarkers.worldMap.meta;
        else if (!mapMarkers.liveMarkerLayoutSupported &&
            MinimapCore::IsFresh(mapMarkers.waypoints.meta, input.session))
            input.map.meta = mapMarkers.waypoints.meta;
        else if (MinimapCore::IsFresh(mapMarkers.nearby.meta, input.session))
            input.map.meta = mapMarkers.nearby.meta;
        else
            input.map.meta = mapMarkers.visibleMap.meta;
        if (!state.normalizedMapMarkersAvailable)
            input.map.meta.available = false;
        input.map.backendAppliedMarkerToggle = true;
        input.map.points = { state.normalizedMapPoints.data(), state.normalizedMapPoints.size() };

        const bool hasFogFeature = (frame.supported_features & SF_MAP_FEATURE_FOG) != 0;
        if (!ValidateFog(frame.fog)) return false;
        input.fog.meta = ConvertMeta(frame.fog.meta, input.session, hasFogFeature);
        input.fog.enabled = input.fog.meta.available;
        input.fog.worldWidth = frame.fog.world_width;
        input.fog.worldHeight = frame.fog.world_height;
        input.fog.columns = frame.fog.columns;
        input.fog.rows = frame.fog.rows;
        input.fog.tiles = { frame.fog.tiles, static_cast<std::size_t>(frame.fog.byte_count) };

        input.clock.meta = ConvertMeta(frame.environment.clock_meta, input.session,
            (frame.supported_features & SF_MAP_FEATURE_CLOCK) != 0);
        input.clock.minuteOfDay = frame.environment.minute_of_day;
        input.clock.daytime = frame.environment.daytime != 0;
        input.clock.valid = input.clock.meta.available && input.clock.minuteOfDay >= 0 &&
            input.clock.minuteOfDay < 24 * 60;
        input.weather.meta = ConvertMeta(frame.environment.weather_meta, input.session,
            (frame.supported_features & SF_MAP_FEATURE_WEATHER) != 0);
        input.weather.kind = static_cast<std::uint8_t>(frame.environment.weather_kind & 0xffu);
        input.weather.valid = input.weather.meta.available && frame.environment.weather_kind <= 255;
        return true;
    }

    class CallbackCountGuard
    {
    public:
        explicit CallbackCountGuard(PluginState& state) noexcept : state_(state)
        {
            state_.callbackCount.fetch_add(1, std::memory_order_acq_rel);
        }
        ~CallbackCountGuard()
        {
            state_.callbackCount.fetch_sub(1, std::memory_order_acq_rel);
        }
        CallbackCountGuard(const CallbackCountGuard&) = delete;
        CallbackCountGuard& operator=(const CallbackCountGuard&) = delete;
    private:
        PluginState& state_;
    };

    class FrameLockGuard
    {
    public:
        explicit FrameLockGuard(PluginState& state) noexcept
            : state_(state), acquired_(!state_.callbackBusy.test_and_set(std::memory_order_acquire)) {}
        ~FrameLockGuard()
        {
            if (acquired_) state_.callbackBusy.clear(std::memory_order_release);
        }
        bool Acquired() const noexcept { return acquired_; }
        FrameLockGuard(const FrameLockGuard&) = delete;
        FrameLockGuard& operator=(const FrameLockGuard&) = delete;
    private:
        PluginState& state_;
        bool acquired_;
    };

    void ApplyPendingCoreSettings(PluginState& state) noexcept
    {
        if (!state.pendingSettings) return;
        FrameLockGuard frameGuard(state);
        if (!frameGuard.Acquired()) return;
        state.core.UpdateSettings(state.pendingSettings->core);
        std::atomic_store_explicit(&state.publishedSettings, state.pendingSettings,
            std::memory_order_release);
        state.pendingSettings.reset();
    }

    class TextureBufferGuard
    {
    public:
        explicit TextureBufferGuard(std::vector<SFOverlayTextureCommandV2>& buffer) noexcept
            : buffer_(buffer) {}
        ~TextureBufferGuard() { buffer_.clear(); }
        TextureBufferGuard(const TextureBufferGuard&) = delete;
        TextureBufferGuard& operator=(const TextureBufferGuard&) = delete;
    private:
        std::vector<SFOverlayTextureCommandV2>& buffer_;
    };

    std::uint32_t CopyTexture(const MinimapRenderApi::TextureView& source,
        SFOverlayTextureV1& output) noexcept
    {
        if (source.width == 0 || source.height == 0 || source.rgba == nullptr)
            return SF_NATIVE_STATUS_INVALID_ARGUMENT;
        const std::uint64_t texels = static_cast<std::uint64_t>(source.width) * source.height;
        if (texels > (std::numeric_limits<std::uint64_t>::max)() / 4)
            return SF_NATIVE_STATUS_TOO_LARGE;
        const std::uint64_t requiredBytes = texels * 4;
        if (requiredBytes > SF_OVERLAY_MAX_TEXTURE_BYTES || source.rgbaBytes != requiredBytes ||
            (source.coverageMask != nullptr && source.coverageMaskBytes < texels) ||
            (source.coverageMask == nullptr && source.coverageMaskBytes != 0))
            return SF_NATIVE_STATUS_TOO_LARGE;
        output = {};
        output.resource_id = source.resourceId;
        output.revision = source.revision;
        output.width = source.width;
        output.height = source.height;
        output.rgba = source.rgba;
        output.rgba_bytes = source.rgbaBytes;
        output.coverage_mask = source.coverageMask;
        output.coverage_mask_bytes = source.coverageMaskBytes;
        return SF_NATIVE_STATUS_OK;
    }

    struct ProgramRectangle
    {
        std::int32_t x = 0, y = 0, width = 0, height = 0;
    };

    bool ClipProgramRectangle(std::int32_t x, std::int32_t y, std::int32_t width,
        std::int32_t height, std::uint32_t frameWidth, std::uint32_t frameHeight,
        ProgramRectangle& output) noexcept
    {
        if (width <= 0 || height <= 0 || frameWidth == 0 || frameHeight == 0)
            return false;
        const std::int64_t right = static_cast<std::int64_t>(x) + width;
        const std::int64_t bottom = static_cast<std::int64_t>(y) + height;
        const std::int64_t leftClipped = (std::max)(std::int64_t(0), static_cast<std::int64_t>(x));
        const std::int64_t topClipped = (std::max)(std::int64_t(0), static_cast<std::int64_t>(y));
        const std::int64_t rightClipped = (std::min)(static_cast<std::int64_t>(frameWidth), right);
        const std::int64_t bottomClipped = (std::min)(static_cast<std::int64_t>(frameHeight), bottom);
        if (rightClipped <= leftClipped || bottomClipped <= topClipped)
        {
            output = {};
            return true;
        }
        const std::int64_t clippedWidth = rightClipped - leftClipped;
        const std::int64_t clippedHeight = bottomClipped - topClipped;
        if (clippedWidth > 16384 || clippedHeight > 16384)
            return false;
        output.x = static_cast<std::int32_t>(leftClipped);
        output.y = static_cast<std::int32_t>(topClipped);
        output.width = static_cast<std::int32_t>(clippedWidth);
        output.height = static_cast<std::int32_t>(clippedHeight);
        return true;
    }

    void SetTargetConstants(const SFOverlayFrameV3& frame,
        MinimapOverlayPrograms::Float4& output) noexcept
    {
        output = { static_cast<float>(frame.target_encoding), frame.diffuse_white_nits,
            frame.linear_unit_nits, frame.pq_peak_nits };
    }

    void HashFogKey(std::uint64_t& hash, const void* bytes, std::size_t size) noexcept
    {
        const auto* source = static_cast<const std::uint8_t*>(bytes);
        for (std::size_t index = 0; index < size; ++index)
        {
            hash ^= source[index];
            hash *= UINT64_C(1099511628211);
        }
    }

    EncoderSink::EncoderSink(PluginState& state, const SFOverlayFrameV3& overlayFrame,
        const SFOverlayEncoderV3& encoder,
        std::vector<SFOverlayRectangleV1>& rectangleBuffer,
        std::vector<SFOverlayTextureCommandV2>& textureBuffer) noexcept
        : state_(state), overlayFrame_(overlayFrame), encoder_(encoder),
          rectangles_(rectangleBuffer), textures_(textureBuffer)
    {
    }

    void EncoderSink::Fail(SFNativeStatusV1 status) noexcept
    {
        if (result_ == SF_NATIVE_STATUS_OK) result_ = status;
    }

    bool EncoderSink::ConvertTexture(const MinimapRenderApi::TextureView& source,
        SFOverlayTextureV1& output) noexcept
    {
        const auto status = CopyTexture(source, output);
        if (status != SF_NATIVE_STATUS_OK) Fail(status);
        return status == SF_NATIVE_STATUS_OK;
    }

    bool EncoderSink::ConvertFog(const MinimapRenderApi::FogTextureView& source,
        SFOverlayTextureV1& output)
    {
        if (!source.enabled)
        {
            output = {};
            return true;
        }
        if (source.tiles == nullptr || source.columns == 0 || source.rows == 0 ||
            !std::isfinite(source.worldWidth) || !std::isfinite(source.worldHeight) ||
            source.worldWidth <= 0.0f || source.worldHeight <= 0.0f ||
            source.columns > (std::numeric_limits<std::uint32_t>::max)() / 32 ||
            source.rows > (std::numeric_limits<std::uint32_t>::max)() / 32)
        {
            Fail(SF_NATIVE_STATUS_INVALID_ARGUMENT);
            return false;
        }

        const std::uint64_t tileCount = static_cast<std::uint64_t>(source.columns) * source.rows;
        if (tileCount > kMaximumFogBytes / 1024)
        {
            Fail(SF_NATIVE_STATUS_TOO_LARGE);
            return false;
        }
        const std::uint64_t inputBytes = tileCount * 1024;
        const std::uint64_t outputBytes = tileCount * 4096;
        const std::uint32_t width = source.columns * 32;
        const std::uint32_t height = source.rows * 32;
        if (source.tileBytes != inputBytes || outputBytes > SF_OVERLAY_MAX_TEXTURE_BYTES ||
            width > 16384 || height > 16384)
        {
            Fail(outputBytes > SF_OVERLAY_MAX_TEXTURE_BYTES || width > 16384 || height > 16384 ?
                SF_NATIVE_STATUS_TOO_LARGE : SF_NATIVE_STATUS_INVALID_ARGUMENT);
            return false;
        }

        const bool cacheMatches = state_.cachedFogValid &&
            state_.cachedFogSessionGeneration == source.sessionGeneration &&
            state_.cachedFogRevision == source.revision &&
            state_.cachedFogColumns == source.columns && state_.cachedFogRows == source.rows &&
            state_.cachedFogWorldWidth == source.worldWidth &&
            state_.cachedFogWorldHeight == source.worldHeight &&
            state_.cachedFogRgba.size() == outputBytes;
        if (!cacheMatches)
        {
            std::vector<std::uint8_t> rgba(static_cast<std::size_t>(outputBytes));
            for (std::uint32_t y = 0; y < height; ++y)
            {
                for (std::uint32_t x = 0; x < width; ++x)
                {
                    const std::uint64_t tileIndex = static_cast<std::uint64_t>(y / 32) * source.columns + x / 32;
                    const std::uint64_t sourceIndex = tileIndex * 1024 + (y % 32) * 32 + x % 32;
                    const std::uint8_t reveal = source.tiles[sourceIndex];
                    const std::size_t destination = (static_cast<std::size_t>(y) * width + x) * 4;
                    rgba[destination] = reveal;
                    rgba[destination + 1] = reveal;
                    rgba[destination + 2] = reveal;
                    rgba[destination + 3] = 255;
                }
            }

            std::uint64_t revision = UINT64_C(14695981039346656037);
            HashFogKey(revision, &source.sessionGeneration, sizeof(source.sessionGeneration));
            HashFogKey(revision, &source.revision, sizeof(source.revision));
            HashFogKey(revision, &source.columns, sizeof(source.columns));
            HashFogKey(revision, &source.rows, sizeof(source.rows));
            HashFogKey(revision, &source.worldWidth, sizeof(source.worldWidth));
            HashFogKey(revision, &source.worldHeight, sizeof(source.worldHeight));
            state_.cachedFogRgba.swap(rgba);
            state_.cachedFogSessionGeneration = source.sessionGeneration;
            state_.cachedFogRevision = source.revision;
            state_.cachedFogColumns = source.columns;
            state_.cachedFogRows = source.rows;
            state_.cachedFogWorldWidth = source.worldWidth;
            state_.cachedFogWorldHeight = source.worldHeight;
            state_.cachedFogResourceRevision = revision == 0 ? 1 : revision;
            state_.cachedFogValid = true;
        }

        output = {};
        output.resource_id = UINT64_C(0x4d4d464f47000001);
        output.revision = state_.cachedFogResourceRevision;
        output.width = width;
        output.height = height;
        output.rgba = state_.cachedFogRgba.data();
        output.rgba_bytes = state_.cachedFogRgba.size();
        return true;
    }

    bool EncoderSink::ConsumePrimitives(std::size_t count) noexcept
    {
        if (count > SF_OVERLAY_MAX_PROGRAM_DRAWS - submittedPrimitives_)
        {
            Fail(SF_NATIVE_STATUS_TOO_LARGE);
            return false;
        }
        submittedPrimitives_ += static_cast<std::uint32_t>(count);
        return true;
    }

    void EncoderSink::DrawTerrain(const MinimapRenderApi::TerrainCommand& command)
    {
        if (result_ != SF_NATIVE_STATUS_OK) return;
        if (terrainSubmitted_)
        {
            Fail(SF_NATIVE_STATUS_FAILED);
            return;
        }
        terrainSubmitted_ = true;
        if (command.radius <= 0 || command.radius > 8191 || command.sampleStep < 1 ||
            command.sampleStep > 4 || command.mapLight < 0 || command.mapLight > 100 ||
            !std::isfinite(command.centerWorldX) || !std::isfinite(command.centerWorldZ) ||
            !std::isfinite(command.unitsPerPixel) || command.unitsPerPixel <= 0.0f ||
            !std::isfinite(command.headingRadians))
        {
            Fail(SF_NATIVE_STATUS_INVALID_ARGUMENT);
            return;
        }

        ProgramRectangle rectangle{};
        const std::int64_t left = static_cast<std::int64_t>(command.centerPixelX) - command.radius;
        const std::int64_t top = static_cast<std::int64_t>(command.centerPixelY) - command.radius;
        if (left < (std::numeric_limits<std::int32_t>::min)() ||
            left > (std::numeric_limits<std::int32_t>::max)() ||
            top < (std::numeric_limits<std::int32_t>::min)() ||
            top > (std::numeric_limits<std::int32_t>::max)() ||
            !ClipProgramRectangle(static_cast<std::int32_t>(left), static_cast<std::int32_t>(top),
                command.radius * 2 + 1, command.radius * 2 + 1,
                overlayFrame_.base.width, overlayFrame_.base.height, rectangle))
        {
            Fail(SF_NATIVE_STATUS_INVALID_ARGUMENT);
            return;
        }
        if (rectangle.width == 0 || rectangle.height == 0) return;

        SFOverlayTextureV1 mapTexture{};
        if (!ConvertTexture(command.worldMap, mapTexture)) return;
        SFOverlayTextureV1 fogTexture{};
        if (!ConvertFog(command.fog, fogTexture)) return;
        if (!ConsumePrimitives(1)) return;

        MinimapOverlayPrograms::TerrainConstants constants{};
        constants.drawRect = { static_cast<float>(rectangle.x), static_cast<float>(rectangle.y),
            static_cast<float>(rectangle.width), static_cast<float>(rectangle.height) };
        constants.centerRadiusStep = { static_cast<float>(command.centerPixelX),
            static_cast<float>(command.centerPixelY), static_cast<float>(command.radius),
            static_cast<float>(command.sampleStep) };
        constants.worldHeading = { command.centerWorldX, command.centerWorldZ,
            command.unitsPerPixel, command.headingRadians };
        constants.style = { static_cast<float>(command.mapLight), command.square ? 1.0f : 0.0f,
            command.fog.enabled ? 1.0f : 0.0f, MinimapCore::RealMapWorldSize };
        constants.fogWorldGrid = { command.fog.worldWidth, command.fog.worldHeight,
            static_cast<float>(command.fog.columns), static_cast<float>(command.fog.rows) };
        SetTargetConstants(overlayFrame_, constants.targetEncoding);
        std::array<SFOverlayTextureV1, 2> textures{ mapTexture, fogTexture };
        SFOverlayProgramCommandV1 program{};
        program.shader = state_.terrainShader;
        program.x = rectangle.x;
        program.y = rectangle.y;
        program.width = rectangle.width;
        program.height = rectangle.height;
        program.texture_count = command.fog.enabled ? 2u : 1u;
        program.constant_bytes = sizeof(constants);
        program.textures = textures.data();
        program.constants = &constants;
        Fail(encoder_.draw_programs(encoder_.base.base.context, encoder_.base.base.owner_id,
            &program, 1));
    }

    void EncoderSink::DrawRectangles(const MinimapRenderApi::RectangleCommand* commands,
        std::size_t count)
    {
        if (result_ != SF_NATIVE_STATUS_OK) return;
        if (count == 0) return;
        if (encoder_.base.base.draw_rectangles == nullptr || count > SF_OVERLAY_MAX_RECTANGLES ||
            count > (std::numeric_limits<std::uint32_t>::max)() ||
            (count != 0 && commands == nullptr))
        {
            Fail(count > SF_OVERLAY_MAX_RECTANGLES ? SF_NATIVE_STATUS_TOO_LARGE : SF_NATIVE_STATUS_INVALID_ARGUMENT);
            return;
        }
        if (!ConsumePrimitives(count)) return;
        rectangles_.resize(count);
        for (std::size_t i = 0; i < count; ++i)
        {
            rectangles_[i].x = commands[i].x;
            rectangles_[i].y = commands[i].y;
            rectangles_[i].width = commands[i].width;
            rectangles_[i].height = commands[i].height;
            rectangles_[i].rgba = commands[i].rgba;
        }
        Fail(encoder_.base.base.draw_rectangles(encoder_.base.base.context, encoder_.base.base.owner_id,
            rectangles_.empty() ? nullptr : rectangles_.data(), static_cast<std::uint32_t>(count)));
    }

    void EncoderSink::DrawEffect(const MinimapRenderApi::TextureCommand& command)
    {
        const auto effect = static_cast<std::uint32_t>(command.effect);
        if (effect < static_cast<std::uint32_t>(MinimapRenderApi::TextureCommand::Effect::ArrowHalo) ||
            effect > static_cast<std::uint32_t>(MinimapRenderApi::TextureCommand::Effect::DeathPlate) ||
            !std::isfinite(command.rotationRadians) || !std::isfinite(command.bodyExtent) ||
            !std::isfinite(command.haloRadius) || command.bodyExtent <= 0.0f || command.haloRadius <= 0.0f)
        {
            Fail(SF_NATIVE_STATUS_INVALID_ARGUMENT);
            return;
        }
        ProgramRectangle rectangle{};
        if (!ClipProgramRectangle(command.x, command.y, command.width, command.height,
            overlayFrame_.base.width, overlayFrame_.base.height, rectangle))
        {
            Fail(SF_NATIVE_STATUS_INVALID_ARGUMENT);
            return;
        }
        if (rectangle.width == 0 || rectangle.height == 0) return;

        SFOverlayTextureV1 mask{};
        if (!ConvertTexture(command.texture, mask)) return;
        if (!ConsumePrimitives(1)) return;

        MinimapOverlayPrograms::EffectConstants constants{};
        constants.drawRect = { static_cast<float>(rectangle.x), static_cast<float>(rectangle.y),
            static_cast<float>(rectangle.width), static_cast<float>(rectangle.height) };
        constants.sourceRect = { static_cast<float>(command.x), static_cast<float>(command.y),
            static_cast<float>(command.width), static_cast<float>(command.height) };
        constants.clip = { static_cast<float>(command.clipCenterX),
            static_cast<float>(command.clipCenterY), static_cast<float>(command.clipRadius),
            command.squareClip ? 1.0f : 0.0f };
        constants.shape = { static_cast<float>(effect), command.bodyExtent,
            command.haloRadius, command.rotationRadians };
        constants.color = {
            static_cast<float>((command.tintRgba >> 24) & 0xffu) / 255.0f,
            static_cast<float>((command.tintRgba >> 16) & 0xffu) / 255.0f,
            static_cast<float>((command.tintRgba >> 8) & 0xffu) / 255.0f,
            static_cast<float>(command.tintRgba & 0xffu) / 255.0f };
        SetTargetConstants(overlayFrame_, constants.targetEncoding);
        SFOverlayProgramCommandV1 program{};
        program.shader = state_.effectShader;
        program.x = rectangle.x;
        program.y = rectangle.y;
        program.width = rectangle.width;
        program.height = rectangle.height;
        program.texture_count = 1;
        program.constant_bytes = sizeof(constants);
        program.textures = &mask;
        program.constants = &constants;
        Fail(encoder_.draw_programs(encoder_.base.base.context, encoder_.base.base.owner_id,
            &program, 1));
    }

    void EncoderSink::DrawTextures(const MinimapRenderApi::TextureCommand* commands,
        std::size_t count)
    {
        if (result_ != SF_NATIVE_STATUS_OK) return;
        if (count == 0) return;
        if (encoder_.base.draw_textures_v2 == nullptr || count > SF_OVERLAY_MAX_TEXTURE_COMMANDS ||
            count > (std::numeric_limits<std::uint32_t>::max)() ||
            (count != 0 && commands == nullptr))
        {
            Fail(count > SF_OVERLAY_MAX_TEXTURE_COMMANDS ? SF_NATIVE_STATUS_TOO_LARGE : SF_NATIVE_STATUS_INVALID_ARGUMENT);
            return;
        }

        textures_.clear();
        const auto submitImages = [&]()
        {
            if (textures_.empty() || result_ != SF_NATIVE_STATUS_OK) return;
            if (!ConsumePrimitives(textures_.size())) return;
            Fail(encoder_.base.draw_textures_v2(encoder_.base.base.context,
                encoder_.base.base.owner_id, textures_.data(),
                static_cast<std::uint32_t>(textures_.size())));
            textures_.clear();
        };

        for (std::size_t i = 0; i < count; ++i)
        {
            const auto& source = commands[i];
            if (source.effect != MinimapRenderApi::TextureCommand::Effect::Image)
            {
                submitImages();
                if (result_ != SF_NATIVE_STATUS_OK) return;
                DrawEffect(source);
                if (result_ != SF_NATIVE_STATUS_OK) return;
                continue;
            }

            textures_.emplace_back();
            auto& textureCommand = textures_.back();
            textureCommand = {};
            textureCommand.square_clip = source.squareClip ? 1u : 0u;
            auto& destination = textureCommand.base;
            if (!ConvertTexture(source.texture, destination.texture)) return;
            destination.source_x = source.sourceX;
            destination.source_y = source.sourceY;
            destination.source_width = source.sourceWidth;
            destination.source_height = source.sourceHeight;
            destination.x = source.x;
            destination.y = source.y;
            destination.width = source.width;
            destination.height = source.height;
            destination.clip_center_x = source.clipCenterX;
            destination.clip_center_y = source.clipCenterY;
            destination.clip_radius = source.clipRadius;
            destination.rotation_radians = source.rotationRadians;
            destination.tint_rgba = source.tintRgba;
        }
        submitImages();
    }

    SFNativeStatusV1 SF_NATIVE_CALL OnOverlayFrame(void* context,
        const SFOverlayFrameV1* overlayFrame, const SFOverlayEncoderV1* encoder) noexcept
    {
        auto* state = static_cast<PluginState*>(context);
        if (state == nullptr || overlayFrame == nullptr || encoder == nullptr)
            return SF_NATIVE_STATUS_INVALID_ARGUMENT;
        if (overlayFrame->size < sizeof(SFOverlayFrameV1))
            return SF_NATIVE_STATUS_INVALID_ARGUMENT;
        if (overlayFrame->version != SF_OVERLAY_PROGRAMMABLE_SERVICE_VERSION)
            return SF_NATIVE_STATUS_ABI_MISMATCH;
        if (overlayFrame->size < sizeof(SFOverlayFrameV3))
            return SF_NATIVE_STATUS_INVALID_ARGUMENT;
        const auto& extendedFrame = *reinterpret_cast<const SFOverlayFrameV3*>(overlayFrame);
        if (!ValidTargetMetadata(extendedFrame))
            return SF_NATIVE_STATUS_INVALID_ARGUMENT;
        if (encoder->size < sizeof(SFOverlayEncoderV1))
            return SF_NATIVE_STATUS_INVALID_ARGUMENT;
        if (encoder->version != SF_OVERLAY_PROGRAMMABLE_SERVICE_VERSION)
            return SF_NATIVE_STATUS_ABI_MISMATCH;
        if (encoder->size < sizeof(SFOverlayEncoderV3))
            return SF_NATIVE_STATUS_INVALID_ARGUMENT;
        const auto& extended = *reinterpret_cast<const SFOverlayEncoderV3*>(encoder);
        if (!extended.base.draw_textures_v2 || !extended.draw_programs ||
            !extended.base.base.draw_rectangles)
            return SF_NATIVE_STATUS_UNAVAILABLE;
        CallbackCountGuard countGuard(*state);
        if (state->stopping.load(std::memory_order_acquire)) return SF_NATIVE_STATUS_UNAVAILABLE;
        FrameLockGuard frameGuard(*state);
        // A skipped frame is successful; nonzero permanently revokes the overlay owner.
        if (!frameGuard.Acquired()) return SF_NATIVE_STATUS_OK;
        TextureBufferGuard textureBufferGuard(state->encodedTextures);
        if (encoder->owner_id == 0 ||
            encoder->device_generation == 0 ||
            overlayFrame->device_generation != encoder->device_generation)
            return SF_NATIVE_STATUS_UNAVAILABLE;
        // The host registry revokes this owner when a callback returns non-OK.
        // Report the actual draw result; do not suppress it using the asynchronously
        // sampled control-thread status cache.
        try
        {
            const auto settings = std::atomic_load_explicit(&state->publishedSettings,
                std::memory_order_acquire);
            if (!settings) return SF_NATIVE_STATUS_UNAVAILABLE;
            MinimapCore::FrameInput input{};
            if (!ConvertFrame(*state, extendedFrame.base, *settings, input))
                return SF_NATIVE_STATUS_INVALID_ARGUMENT;
            if (!input.session.active || !input.session.gameplay || input.session.menu || !input.visible)
            {
                state->frameResult.store(1);
                return SF_NATIVE_STATUS_OK;
            }
            bool local = !state->map.acquire;
            if (settings->renderCameraFallback && input.session.focused &&
                (!input.player.valid || !MinimapCore::IsFresh(input.player.meta, input.session)))
            {
                auto p = state->localCamera.load();
                if (p && MinimapCore::IsFresh(p->meta, input.session))
                {
                    input.player = *p;
                    local = true;
                }
            }
            EncoderSink sink(*state, extendedFrame, extended,
                state->encodedRectangles, state->encodedTextures);
            const bool drew = state->core.RenderFrame(input, sink);
            state->frameResult.store(sink.Result() ? 5 : !drew ? 2 : local ? 4 : 3);
            return sink.Result();
        }
        catch (...)
        {
            return SF_NATIVE_STATUS_FAILED;
        }
    }

    void ProcessInput(PluginState& state, const std::array<bool, kSettingCount>& pressed)
    {
        const auto actionPressed = [&](std::size_t first, std::size_t second = kSettingCount)
        {
            return pressed[first] || (second < kSettingCount && pressed[second]);
        };
        if (actionPressed(0, 1)) state.visible.store(!state.visible.load(std::memory_order_relaxed), std::memory_order_release);
        const bool zoomIn = actionPressed(2, 3);
        const bool zoomOut = actionPressed(4, 5);
        if (zoomIn != zoomOut)
        {
            const std::int32_t delta = zoomIn ? 1 : -1;
            std::int32_t value = state.zoomStep.load(std::memory_order_relaxed);
            while (!state.zoomStep.compare_exchange_weak(value,
                (std::max)(-3, (std::min)(value + delta, 7)), std::memory_order_release,
                std::memory_order_relaxed)) {}
        }
        const bool sizeDown = actionPressed(6);
        const bool sizeUp = actionPressed(7);
        if (sizeDown != sizeUp)
        {
            const std::int32_t delta = sizeUp ? 25 : -25;
            std::int32_t value = state.liveScalePercent.load(std::memory_order_relaxed);
            while (!state.liveScalePercent.compare_exchange_weak(value,
                (std::max)(50, (std::min)(value + delta, 200)), std::memory_order_release,
                std::memory_order_relaxed)) {}
        }
    }

    SFNativeStatusV1 Update(void* context, const SFNativeHostV1* host,
        std::uint64_t elapsedMicroseconds)
    {
        if (!ValidateHost(host)) return SF_NATIVE_STATUS_INVALID_ARGUMENT;
        try
        {
            auto& control = Control();
            if (context != &control) return SF_NATIVE_STATUS_INVALID_ARGUMENT;
            std::lock_guard<std::mutex> lock(control.lifecycleMutex);
            PluginState* state = control.state;
            if (state == nullptr || state->stopping.load(std::memory_order_acquire))
                return SF_NATIVE_STATUS_UNAVAILABLE;
            if (host->package_context != state->host.package_context ||
                host->package_generation != state->host.package_generation)
                return SF_NATIVE_STATUS_INVALID_ARGUMENT;
            const std::uint64_t add = (std::min)(elapsedMicroseconds, kMaximumMonotonicDeltaMs * 1000);
            state->settingsPollAccumulatorUs = (std::min)(
                state->settingsPollAccumulatorUs + add, UINT64_C(1000000));
            const bool pollStatus = state->settingsPollAccumulatorUs >= UINT64_C(1000000);
            if (pollStatus)
            {
                state->settingsPollAccumulatorUs = 0;
                RuntimeSettings newSettings{};
                const SFNativeStatusV1 settingsStatus = ReadSettings(*host, newSettings);
                if (settingsStatus == SF_NATIVE_STATUS_OK)
                {
                    if (state->configuredScalePercent != newSettings.core.scalePercent)
                    {
                        state->configuredScalePercent = newSettings.core.scalePercent;
                        state->liveScalePercent.store(newSettings.core.scalePercent, std::memory_order_release);
                    }
                    newSettings.core.scalePercent =
                        state->liveScalePercent.load(std::memory_order_acquire);
                    state->pendingSettings =
                        std::make_shared<const RuntimeSettings>(newSettings);
                }
                else
                    Log(*host, SF_NATIVE_LOG_WARN, "Minimap settings refresh failed; the previous values remain active.");
                SFOverlayStatusV1 overlayStatus{};
                overlayStatus.size = sizeof(overlayStatus);
                const SFNativeStatusV1 statusRead = state->overlay.read_status(
                    state->overlay.context, sizeof(overlayStatus), &overlayStatus);
                if (statusRead == SF_NATIVE_STATUS_OK &&
                    overlayStatus.size >= sizeof(overlayStatus) &&
                    overlayStatus.version == SF_OVERLAY_PROGRAMMABLE_SERVICE_VERSION)
                {
                    const std::uint32_t previousStatus = state->overlayStatus.exchange(
                        overlayStatus.status, std::memory_order_acq_rel);
                    const std::uint32_t previousReason = state->overlayReason.exchange(
                        overlayStatus.reason, std::memory_order_acq_rel);
                    if (previousStatus != overlayStatus.status || previousReason != overlayStatus.reason)
                    {
                        if (overlayStatus.reason == SF_OVERLAY_REASON_AWAIT_OBSERVED_CREATE)
                            Log(*host, SF_NATIVE_LOG_INFO,
                                "Minimap overlay is waiting for an observed swapchain; no frame has been drawn.");
                        else if (overlayStatus.reason == SF_OVERLAY_REASON_DEVICE_LOST)
                            Log(*host, SF_NATIVE_LOG_WARN,
                                "Minimap overlay reports a lost device; drawing remains unavailable.");
                        else if (overlayStatus.reason == SF_OVERLAY_REASON_BOOT_NOT_ARMED || overlayStatus.reason == SF_OVERLAY_REASON_BOOT_MISSED)
                            Log(*host, SF_NATIVE_LOG_WARN,
                                "Minimap overlay missed startup negotiation. Enable the native overlay service declaration and restart with the matching host.");
                        else if (overlayStatus.reason == SF_OVERLAY_REASON_MAINTENANCE_UNSUPPORTED || overlayStatus.reason == SF_OVERLAY_REASON_FEATURE_CONFLICT)
                            Log(*host, SF_NATIVE_LOG_WARN,
                                "Minimap overlay requires supported, enabled Vulkan presentation fences. The host reports unsupported features or a creation conflict.");
                        else if (overlayStatus.reason == SF_OVERLAY_REASON_PRESENT_CONFLICT)
                            Log(*host, SF_NATIVE_LOG_WARN,
                                "Minimap overlay skipped a game-owned fence or multi-swapchain presentation that cannot be combined safely.");
                        else if (overlayStatus.reason == SF_OVERLAY_REASON_PRESENT_FATAL)
                            Log(*host, SF_NATIVE_LOG_ERROR,
                                "Minimap overlay presentation failed after submission; the host reports a fatal logical device failure. Restart is required.");
                        else if (overlayStatus.reason == SF_OVERLAY_REASON_PRESENT_UNCERTAIN)
                            Log(*host, SF_NATIVE_LOG_ERROR,
                                "Minimap overlay encountered an unsupported driver/validation result. Presentation ownership and final teardown are unresolved.");
                        else if (overlayStatus.status != SF_NATIVE_STATUS_OK)
                            Log(*host, SF_NATIVE_LOG_WARN,
                                "Minimap overlay is temporarily unavailable according to host status.");
                        else if (overlayStatus.device_generation != 0)
                            Log(*host, SF_NATIVE_LOG_INFO,
                                "Minimap overlay host reports an observed swapchain generation.");
                    }
                }
                else
                {
                    const std::uint32_t previousStatus = state->overlayStatus.exchange(
                        SF_NATIVE_STATUS_UNAVAILABLE, std::memory_order_acq_rel);
                    const std::uint32_t previousReason = state->overlayReason.exchange(
                        SF_OVERLAY_REASON_NONE, std::memory_order_acq_rel);
                    if (previousStatus != SF_NATIVE_STATUS_UNAVAILABLE ||
                        previousReason != SF_OVERLAY_REASON_NONE)
                        Log(*host, SF_NATIVE_LOG_WARN,
                            "Minimap cannot read overlay host status; drawing is paused until status recovers.");
                }
            }

            const auto settings = state->pendingSettings ? state->pendingSettings :
                std::atomic_load_explicit(&state->publishedSettings, std::memory_order_acquire);
            if (!settings) return SF_NATIVE_STATUS_UNAVAILABLE;
            SFMapFrameV1 controlFrame{};
            controlFrame.size = sizeof(controlFrame);
            SFMapFrameLeaseV1 lease = 0;
            controlFrame.status = SF_MAP_DISABLED;
            const SFNativeStatusV1 acquireStatus = state->map.acquire ?
                state->map.acquire(state->map.context, 0, sizeof(controlFrame), &controlFrame, &lease) :
                SF_NATIVE_STATUS_UNAVAILABLE;
            bool releaseFailed = false;
            bool sessionCanConsume = false;
            bool canSampleCamera = false;
            std::uint64_t generation = 0;
            if (acquireStatus == SF_NATIVE_STATUS_OK)
            {
                const bool frameValid = controlFrame.size >= sizeof(controlFrame) &&
                    controlFrame.version == SF_MAP_SERVICE_VERSION && controlFrame.status == SF_MAP_READY;
                if (frameValid)
                {
                    const auto flags = controlFrame.state_flags;
                    // An owned display frame can arrive before an actionable HUD.
                    // Keep the short camera sample separate from key eligibility.
                    canSampleCamera = (flags & SF_MAP_STATE_ACTIVE) != 0 &&
                        (flags & SF_MAP_STATE_MENU) == 0 && (flags & SF_MAP_STATE_FOCUSED) != 0;
                    sessionCanConsume = canSampleCamera && (flags & SF_MAP_STATE_GAMEPLAY) != 0;
                    generation = controlFrame.session_generation;
                }
                if (state->map.release(state->map.context, lease) != SF_NATIVE_STATUS_OK)
                    releaseFailed = true;
            }
            const unsigned camera = RefreshCamera(*state, controlFrame,
                !releaseFailed && (!state->map.acquire || canSampleCamera) && settings->renderCameraFallback);
            if (!state->map.acquire && camera == 1)
            {
                DWORD foreground{};
                GetWindowThreadProcessId(GetForegroundWindow(), &foreground);
                sessionCanConsume = foreground == GetCurrentProcessId();
                generation = state->cameraEpoch;
            }
            if (pollStatus)
            {
                const auto result = state->frameResult.load();
                const unsigned report = (result<<24) | (camera<<16) | (controlFrame.state_flags<<8) |
                    controlFrame.player.meta.status;
                if (report != state->lastReport)
                {
                    state->lastReport = report;
                    static constexpr const char* names[] = {"waiting","hidden","no-pose","map","camera","encoder-error"};
                    char line[160]{};
                    std::snprintf(line, sizeof(line), "Minimap frame=%s session=%u flags=%u player=%u camera=%u",
                        names[result], controlFrame.status, controlFrame.state_flags, controlFrame.player.meta.status, camera);
                    Log(*host, SF_NATIVE_LOG_INFO, line);
                }
            }
            std::array<bool, kSettingCount> pressed{};
            for (std::size_t i = 0; i < kKeybindSettings.size(); ++i)
            {
                SFKeybindStateV1 keyState{};
                const auto key = kKeybindSettings[i];
                const auto status = state->keybinds.read_keybind(state->keybinds.context,
                    reinterpret_cast<const std::uint8_t*>(key.data()),
                    static_cast<std::uint32_t>(key.size()), sizeof(keyState), &keyState);
                if (status != SF_NATIVE_STATUS_OK) return status;
                if (keyState.size < sizeof(keyState)) return SF_NATIVE_STATUS_ABI_MISMATCH;
                pressed[i] = sessionCanConsume && (keyState.flags & SF_KEYBIND_PRESSED) != 0;
            }
            if (generation != 0 && state->inputSessionGeneration != 0 &&
                state->inputSessionGeneration != generation)
            {
                state->zoomStep.store(0, std::memory_order_release);
                state->visible.store(true, std::memory_order_release);
            }
            if (generation != 0) state->inputSessionGeneration = generation;
            const bool visibilityBeforeInput = state->visible.load(std::memory_order_acquire);
            ProcessInput(*state, pressed);
            const std::int32_t liveScale = state->liveScalePercent.load(std::memory_order_acquire);
            if (settings->core.scalePercent != liveScale)
            {
                RuntimeSettings updatedSettings = *settings;
                updatedSettings.core.scalePercent = liveScale;
                state->pendingSettings =
                    std::make_shared<const RuntimeSettings>(std::move(updatedSettings));
            }
            ApplyPendingCoreSettings(*state);
            if (releaseFailed) return SF_NATIVE_STATUS_FAILED;
            if (acquireStatus != SF_NATIVE_STATUS_OK && acquireStatus != SF_NATIVE_STATUS_UNAVAILABLE)
                return acquireStatus;
            const bool visibilityAfterInput = state->visible.load(std::memory_order_acquire);
            if (visibilityBeforeInput != visibilityAfterInput)
                PublishVisibilityNotice(*state, visibilityAfterInput);
            return SF_NATIVE_STATUS_OK;
        }
        catch (...)
        {
            return SF_NATIVE_STATUS_FAILED;
        }
    }

    SFNativeStatusV1 StopState(PluginState& state)
    {
        state.stopRequested = true;
        state.stopping.store(true, std::memory_order_release);
        SFNativeStatusV1 firstFailure = SF_NATIVE_STATUS_OK;
        if (state.registered)
        {
            const SFNativeStatusV1 status = state.overlay.unregister_frame(
                state.overlay.context, state.registration);
            if (status == SF_NATIVE_STATUS_OK)
                state.registered = false;
            else if (status != SF_NATIVE_STATUS_BUSY)
                firstFailure = status;
        }
        const SFNativeStatusV1 revokeStatus = state.host.revoke_services(
            state.host.package_context, state.host.package_generation);
        if (revokeStatus == SF_NATIVE_STATUS_OK) state.servicesRevoked = true;
        else if (revokeStatus != SF_NATIVE_STATUS_BUSY && firstFailure == SF_NATIVE_STATUS_OK)
            firstFailure = revokeStatus;
        const SFNativeStatusV1 drainStatus = state.host.drain_services(
            state.host.package_context, state.host.package_generation,
            SF_NATIVE_DRAIN_TIMEOUT_MS);
        if (drainStatus == SF_NATIVE_STATUS_OK) state.servicesDrained = true;
        else if (drainStatus != SF_NATIVE_STATUS_BUSY && firstFailure == SF_NATIVE_STATUS_OK)
            firstFailure = drainStatus;
        if (state.callbackCount.load(std::memory_order_acquire) != 0 ||
            state.registered || revokeStatus == SF_NATIVE_STATUS_BUSY ||
            drainStatus == SF_NATIVE_STATUS_BUSY)
            return SF_NATIVE_STATUS_BUSY;
        if (firstFailure != SF_NATIVE_STATUS_OK) return firstFailure;
        return SF_NATIVE_STATUS_OK;
    }

    SFNativeStatusV1 Stop(void* context, const SFNativeHostV1* host)
    {
        if (!ValidateHost(host)) return SF_NATIVE_STATUS_INVALID_ARGUMENT;
        try
        {
            auto& control = Control();
            if (context != &control) return SF_NATIVE_STATUS_INVALID_ARGUMENT;
            std::lock_guard<std::mutex> lock(control.lifecycleMutex);
            if (control.state == nullptr) return SF_NATIVE_STATUS_OK;
            if (host->package_context != control.state->host.package_context ||
                host->package_generation != control.state->host.package_generation)
                return SF_NATIVE_STATUS_INVALID_ARGUMENT;
            return StopState(*control.state);
        }
        catch (...)
        {
            return SF_NATIVE_STATUS_FAILED;
        }
    }

    SFNativeStatusV1 Shutdown(void* context, const SFNativeHostV1* host)
    {
        if (!ValidateHost(host)) return SF_NATIVE_STATUS_INVALID_ARGUMENT;
        try
        {
            auto& control = Control();
            if (context != &control) return SF_NATIVE_STATUS_INVALID_ARGUMENT;
            std::lock_guard<std::mutex> lock(control.lifecycleMutex);
            if (control.state == nullptr) return SF_NATIVE_STATUS_OK;
            PluginState* state = control.state;
            if (host->package_context != state->host.package_context ||
                host->package_generation != state->host.package_generation)
                return SF_NATIVE_STATUS_INVALID_ARGUMENT;
            const SFNativeStatusV1 status = StopState(*state);
            if (status != SF_NATIVE_STATUS_OK) return status;
            if (!state->activationGuard.Release())
            {
                state->activationGuard.RetainUntilProcessExit();
                Log(state->host, SF_NATIVE_LOG_ERROR,
                    "Minimap drained, but its process activation guard will remain held until exit.");
            }
            control.state = nullptr;
            delete state;
            return SF_NATIVE_STATUS_OK;
        }
        catch (...)
        {
            return SF_NATIVE_STATUS_FAILED;
        }
    }
}

static SFNativeStatusV1 SF_NATIVE_CALL create_minimap(
    std::uint32_t requestedAbi, std::uint32_t outSize, SFNativePluginV1* outPlugin)
{
    if (outPlugin == nullptr || outSize < sizeof(SFNativePluginV1))
        return SF_NATIVE_STATUS_INVALID_ARGUMENT;
    if (requestedAbi != SF_NATIVE_PLUGIN_ABI_V1)
        return SF_NATIVE_STATUS_ABI_MISMATCH;
    try
    {
        SFNativePluginV1 plugin{};
        plugin.struct_size = sizeof(SFNativePluginV1);
        plugin.abi_version = SF_NATIVE_PLUGIN_ABI_V1;
        plugin.plugin_context = &Control();
        plugin.initialize = &Initialize;
        plugin.update = &Update;
        plugin.stop = &Stop;
        plugin.shutdown = &Shutdown;
        *outPlugin = plugin;
        return SF_NATIVE_STATUS_OK;
    }
    catch (...)
    {
        return SF_NATIVE_STATUS_FAILED;
    }
}

extern "C" SHROUDFORGE_MOD_NATIVE_EXPORT int32_t SHROUDFORGE_MOD_NATIVE_CALL
ShroudforgeModNativeInit(const ShroudforgeModHost* host) {
    if (!supports_lifecycle(host, "minimap_mod") || host->register_lifecycle(host, create_minimap) != 1)
        return 0;
    cameraHost.store(host, std::memory_order_release);
    return 1;
}

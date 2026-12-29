#pragma once

#include <cstddef>
#include <cstdint>
#include <array>
#include <algorithm>
#include <cmath>

// Backend-neutral synchronous rendering contract. Every command and pointer
// is borrowed for the duration of RenderFrame; hosts must not retain it.
namespace MinimapRenderApi
{
    struct TextureView
    {
        // `rgba` is row-major RGBA8 (four bytes per texel) with straight,
        // unpremultiplied alpha. Alpha is 0..255 and may be fractional.
        // Storage is immutable for the synchronous RenderFrame call.
        // `resourceId` stays stable for one asset identity; `revision` changes
        // whenever its pixels or dimensions change and can key host caches.
        std::uint64_t resourceId = 0;
        std::uint64_t revision = 0;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        const std::uint8_t* rgba = nullptr;
        std::size_t rgbaBytes = 0;
        // Optional one-byte-per-texel binary coverage: 0 is uncovered, 1 is
        // covered. `coverageMaskBytes` is at least width*height when present.
        // A nonzero mask permits the texel but never replaces its RGBA alpha;
        // core-produced masks already include the source-alpha cutoff.
        const std::uint8_t* coverageMask = nullptr;
        std::size_t coverageMaskBytes = 0;
    };

    struct FogTextureView
    {
        bool enabled = false;
        float worldWidth = 0.0f;
        float worldHeight = 0.0f;
        std::uint32_t columns = 0;
        std::uint32_t rows = 0;
        std::uint64_t sessionGeneration = 0;
        std::uint64_t revision = 0;
        // Borrowed tile-major 8-bit reveal values. Tiles are a row-major
        // `rows` by `columns` grid; each tile contains 32x32 row-major bytes.
        const std::uint8_t* tiles = nullptr;
        std::size_t tileBytes = 0;
    };

    struct TerrainCommand
    {
        TextureView worldMap{};
        std::int32_t centerPixelX = 0;
        std::int32_t centerPixelY = 0;
        std::int32_t radius = 0;
        float centerWorldX = 0.0f;
        float centerWorldZ = 0.0f;
        float unitsPerPixel = 0.0f;
        float headingRadians = 0.0f;
        std::int32_t sampleStep = 2;
        std::int32_t mapLight = 55;
        FogTextureView fog{};
        bool square = false;
    };

    struct RectangleCommand
    {
        std::int32_t x = 0;
        std::int32_t y = 0;
        std::int32_t width = 0;
        std::int32_t height = 0;
        // Packed RRGGBBAA; alpha is straight and is not premultiplied.
        std::uint32_t rgba = 0;
    };

    // Generic textured primitive. `texture` identifies a core-selected asset;
    // source/destination geometry, tint, rotation and circular clipping are
    // already resolved by the shared Minimap presentation layer. The source
    // rectangle is in texels; a zero source width/height means the full extent.
    // Destination x/y is top-left; rotation is clockwise in screen coordinates
    // around the destination center. A positive clipRadius applies a circle
    // centered at clipCenter; zero disables clipping. `tintRgba` is packed
    // RRGGBBAA; multiply straight source RGB and alpha by the matching tint byte.
    struct TextureCommand
    {
        TextureView texture{};
        std::uint32_t sourceX = 0;
        std::uint32_t sourceY = 0;
        std::uint32_t sourceWidth = 0;
        std::uint32_t sourceHeight = 0;
        std::int32_t x = 0;
        std::int32_t y = 0;
        std::int32_t width = 0;
        std::int32_t height = 0;
        std::int32_t clipCenterX = 0;
        std::int32_t clipCenterY = 0;
        std::int32_t clipRadius = 0;
        float rotationRadians = 0.0f;
        std::uint32_t tintRgba = 0xffffffffu;
        // Body extent is arrow width, diamond half-width, or death-plate radius.
        enum class Effect : std::uint32_t { Image, ArrowHalo, DiamondHalo, DeathPlate };
        Effect effect = Effect::Image;
        float bodyExtent = 0.0f;
        float haloRadius = 0.0f;
        bool squareClip = false;
    };

    class DrawSink
    {
    public:
        virtual ~DrawSink() = default;
        virtual void DrawTerrain(const TerrainCommand& command) = 0;
        virtual void DrawRectangles(const RectangleCommand* commands, std::size_t count) = 0;
        virtual void DrawTextures(const TextureCommand* commands, std::size_t count) = 0;
    };
    // Core lowering applies this once. Backend sinks receive final pixel geometry;
    // they must not apply a second widget transform. Source texels are unchanged.
    class ScaledDrawSink final : public DrawSink
    {
        DrawSink& sink_; float scale_; int cx_, cy_, width_, height_;
        int Position(int value, int pivot) const { return static_cast<int>(std::lround(pivot+(value-pivot)*scale_)); }
        int Length(int value) const { return static_cast<int>(std::lround(value*scale_)); }
    public:
        ScaledDrawSink(DrawSink& sink, float scale, int cx, int cy, int width, int height) : sink_(sink),scale_(scale),cx_(cx),cy_(cy),width_(width),height_(height) {}
        void DrawTerrain(const TerrainCommand& input) override {
            auto c=input;c.centerPixelX=Position(c.centerPixelX,cx_);c.centerPixelY=Position(c.centerPixelY,cy_);
            c.radius=Length(c.radius);c.unitsPerPixel/=scale_;sink_.DrawTerrain(c);
        }
        void DrawRectangles(const RectangleCommand* input, std::size_t count) override {
            std::array<RectangleCommand,64> batch;
            for(std::size_t start=0;start<count;) {
                const auto n=(std::min)(batch.size(),count-start);
                std::size_t used=0;
                for(std::size_t i=0;i<n;++i) {auto c=input[start+i];
                    const int right=(std::min)(width_,Position(c.x+c.width,cx_)),bottom=(std::min)(height_,Position(c.y+c.height,cy_));
                    c.x=(std::max)(0,Position(c.x,cx_));c.y=(std::max)(0,Position(c.y,cy_));c.width=right-c.x;c.height=bottom-c.y;
                    if(c.width>0 && c.height>0)batch[used++]=c;}
                if(used)sink_.DrawRectangles(batch.data(),used);start+=n;
            }
        }
        void DrawTextures(const TextureCommand* input, std::size_t count) override {
            std::array<TextureCommand,64> batch;
            for(std::size_t start=0;start<count;) {
                const auto n=(std::min)(batch.size(),count-start);
                for(std::size_t i=0;i<n;++i) {auto c=input[start+i];
                    const int right=Position(c.x+c.width,cx_),bottom=Position(c.y+c.height,cy_);
                    c.x=Position(c.x,cx_);c.y=Position(c.y,cy_);c.width=right-c.x;c.height=bottom-c.y;
                    c.clipCenterX=Position(c.clipCenterX,cx_);c.clipCenterY=Position(c.clipCenterY,cy_);c.clipRadius=Length(c.clipRadius);
                    c.bodyExtent*=scale_;c.haloRadius*=scale_;batch[i]=c;}
                sink_.DrawTextures(batch.data(),n);start+=n;
            }
        }
    };

}

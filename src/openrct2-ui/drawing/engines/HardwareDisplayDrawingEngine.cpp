/*****************************************************************************
 * Copyright (c) 2014-2026 OpenRCT2 developers
 *
 * For a complete list of all authors, please refer to contributors.md
 * Interested in contributing? Visit https://github.com/OpenRCT2/OpenRCT2
 *
 * OpenRCT2 is licensed under the GNU General Public License version 3.
 *****************************************************************************/

#include "DrawingEngineFactory.hpp"

#include <SDL_hints.h>
#include <SDL_render.h>
#include <SDL_surface.h>
#include <SDL_video.h>
#include <SDL_version.h>
#ifndef DISABLE_OPENGL
    // Avoid colliding with OpenRCT2's dynamically loaded OpenGL symbols when LTO
    // sees the core GL declarations from SDL_opengl.h.
    #define glGetError __hardwareDisplay_glGetError
    #define glGetIntegerv __hardwareDisplay_glGetIntegerv
    #define glPixelStorei __hardwareDisplay_glPixelStorei
    #define glTexSubImage2D __hardwareDisplay_glTexSubImage2D
    #include <SDL_opengl.h>
    #undef glGetError
    #undef glGetIntegerv
    #undef glPixelStorei
    #undef glTexSubImage2D
    #undef CreateWindow
    #undef CreateDirectory
    #undef GetMessage
#endif
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <openrct2/Diagnostic.h>
#include <openrct2/Game.h>
#include <openrct2/GameState.h>
#include <openrct2/config/Config.h>
#include <openrct2/core/Guard.hpp>
#include <openrct2/drawing/Drawing.h>
#include <openrct2/drawing/IDrawingEngine.h>
#include <openrct2/drawing/LightFX.h>
#include <openrct2/drawing/X8DrawingEngine.h>
#include <openrct2/interface/Window.h>
#include <openrct2/paint/Paint.h>
#include <openrct2/scenes/intro/IntroScene.h>
#include <openrct2/ui/UiContext.h>
#include <openrct2/world/Weather.h>
#include <vector>

using namespace OpenRCT2;
using namespace OpenRCT2::Drawing;
using namespace OpenRCT2::Ui;

class HardwareDisplayDrawingEngine final : public X8DrawingEngine
{
private:
    constexpr static uint32_t kDirtyVisualTime = 40;
    constexpr static uint32_t kDirtyRegionAlpha = 100;

    IUiContext& _uiContext;
    SDL_Window* _window = nullptr;
    SDL_Renderer* _sdlRenderer = nullptr;
    SDL_Texture* _screenTexture = nullptr;
    SDL_Texture* _scaledScreenTexture = nullptr;
    SDL_PixelFormat* _screenTextureFormat = nullptr;
    SDL_Surface* _windowSurface = nullptr;
    SDL_Surface* _dirtyOverlayPixel = nullptr;
    InvalidationGrid _presentationDirtyGrid;
    uint32_t _paletteHWMapped[256] = { 0 };
    uint16_t _paletteHWMapped16[256] = { 0 };
    uint32_t _lightPaletteHWMapped[256] = { 0 };

#ifndef DISABLE_OPENGL
    struct PixelBufferFunctions
    {
        using GenBuffersProc = void(APIENTRYP)(GLsizei, GLuint*);
        using BindBufferProc = void(APIENTRYP)(GLenum, GLuint);
        using BufferDataProc = void(APIENTRYP)(GLenum, GLsizeiptr, const void*, GLenum);
        using MapBufferProc = void*(APIENTRYP)(GLenum, GLenum);
        using UnmapBufferProc = GLboolean(APIENTRYP)(GLenum);
        using GetErrorProc = GLenum(APIENTRYP)();
        using GetIntegervProc = void(APIENTRYP)(GLenum, GLint*);
        using PixelStoreiProc = void(APIENTRYP)(GLenum, GLint);
        using TexSubImage2DProc = void(APIENTRYP)(
            GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void*);

        GenBuffersProc GenBuffers{};
        BindBufferProc BindBuffer{};
        BufferDataProc BufferData{};
        MapBufferProc MapBuffer{};
        UnmapBufferProc UnmapBuffer{};
        GetErrorProc GetError{};
        GetIntegervProc GetIntegerv{};
        PixelStoreiProc PixelStorei{};
        TexSubImage2DProc TexSubImage2D{};
    };

    PixelBufferFunctions _pixelBufferFunctions;
    std::array<GLuint, 3> _pixelUnpackBuffers{};
    size_t _pixelUnpackBufferSize{};
    size_t _nextPixelUnpackBuffer{};
    bool _pixelBufferUploadAvailable{};
    bool _pixelBufferUploadLogged{};
#endif

    bool _useVsync = true;

    std::vector<uint32_t> _dirtyVisualsTime;

    bool smoothNN = false;
    bool _directSurfaceMode = false;

public:
    explicit HardwareDisplayDrawingEngine(IUiContext& uiContext)
        : X8DrawingEngine(uiContext)
        , _uiContext(uiContext)
    {
        _window = static_cast<SDL_Window*>(_uiContext.GetWindow());
    }

    ~HardwareDisplayDrawingEngine() override
    {
        if (_screenTexture != nullptr)
        {
            SDL_DestroyTexture(_screenTexture);
        }
        if (_scaledScreenTexture != nullptr)
        {
            SDL_DestroyTexture(_scaledScreenTexture);
        }
        SDL_FreeFormat(_screenTextureFormat);
        SDL_DestroyRenderer(_sdlRenderer);
        SDL_FreeSurface(_dirtyOverlayPixel);
    }

    void Initialise() override
    {
#ifndef DISABLE_OPENGL
        _pixelBufferFunctions = {};
        _pixelUnpackBuffers = {};
        _pixelUnpackBufferSize = 0;
        _nextPixelUnpackBuffer = 0;
        _pixelBufferUploadAvailable = false;
        _pixelBufferUploadLogged = false;
#endif
        _sdlRenderer = SDL_CreateRenderer(_window, -1, SDL_RENDERER_ACCELERATED | (_useVsync ? SDL_RENDERER_PRESENTVSYNC : 0));
        if (_sdlRenderer == nullptr)
        {
            LOG_WARNING("Unable to create accelerated SDL renderer: %s; trying direct software surface rendering", SDL_GetError());
        }
#ifndef DISABLE_OPENGL
        else
        {
            InitialisePixelBufferUploads();
        }
#endif
    }

    void SetVSync(bool vsync) override
    {
        if (_useVsync != vsync)
        {
            _useVsync = vsync;
#if SDL_VERSION_ATLEAST(2, 0, 18)
            if (_sdlRenderer != nullptr)
                SDL_RenderSetVSync(_sdlRenderer, vsync ? 1 : 0);
#else
            if (_directSurfaceMode)
                return;
            if (_sdlRenderer != nullptr)
                SDL_DestroyRenderer(_sdlRenderer);
            _sdlRenderer = nullptr;
            _screenTexture = nullptr;
            _scaledScreenTexture = nullptr;
            Initialise();
            Resize(_uiContext->GetWidth(), _uiContext->GetHeight());
#endif
        }
    }

    void Resize(uint32_t width, uint32_t height) override
    {
        if (width == 0 || height == 0)
        {
            return;
        }

        if (_screenTexture != nullptr)
        {
            SDL_DestroyTexture(_screenTexture);
            _screenTexture = nullptr;
        }
        SDL_FreeFormat(_screenTextureFormat);
        _screenTextureFormat = nullptr;

        if (_directSurfaceMode)
        {
            _directSurfaceMode = false;
            _windowSurface = nullptr; // SDL invalidates this surface when the window is resized.
            SDL_FreeSurface(_dirtyOverlayPixel);
            _dirtyOverlayPixel = nullptr;
        }

        if (_sdlRenderer == nullptr && TryEnableDirectSurface(width, height))
        {
            X8DrawingEngine::Resize(width, height);
            ResetPresentationDirtyGrid(width, height);
            return;
        }

        if (_sdlRenderer == nullptr)
        {
            _sdlRenderer = SDL_CreateRenderer(_window, -1, SDL_RENDERER_SOFTWARE);
            if (_sdlRenderer == nullptr)
            {
                LOG_WARNING("Unable to create software SDL renderer: %s", SDL_GetError());
                X8DrawingEngine::Resize(width, height);
                ResetPresentationDirtyGrid(width, height);
                return;
            }
        }

        SDL_RendererInfo rendererInfo = {};
        int32_t result = SDL_GetRendererInfo(_sdlRenderer, &rendererInfo);
        if (result < 0)
        {
            LOG_WARNING("HWDisplayDrawingEngine::Resize error: %s", SDL_GetError());
            X8DrawingEngine::Resize(width, height);
            ResetPresentationDirtyGrid(width, height);
            return;
        }
        uint32_t pixelFormat = SDL_PIXELFORMAT_UNKNOWN;

        /* If we're relegated to software rendering, it's likely less efficient to pick
         * any pixel format that is other than the one used by the running display, as
         * the conversion is going to run in software */
        if (rendererInfo.flags & SDL_RENDERER_SOFTWARE) {
            SDL_DisplayMode mode{};
            SDL_GetCurrentDisplayMode(0, &mode);
            pixelFormat = mode.format;
        } else {
            for (uint32_t i = 0; i < rendererInfo.num_texture_formats; i++)
            {
                uint32_t format = rendererInfo.texture_formats[i];
                const auto bytesPerPixel = SDL_BYTESPERPIXEL(format);
                if (!SDL_ISPIXELFORMAT_FOURCC(format) && !SDL_ISPIXELFORMAT_INDEXED(format)
                    && (bytesPerPixel == 2 || bytesPerPixel == 4)
                    && (pixelFormat == SDL_PIXELFORMAT_UNKNOWN || bytesPerPixel < SDL_BYTESPERPIXEL(pixelFormat)))
                {
                    pixelFormat = format;
                }
            }
        }

#ifndef DISABLE_OPENGL
        // Prefer a 32-bit format that has a direct GL upload representation so
        // a 16-bit display format does not disable PBO uploads.
        if (_pixelBufferUploadAvailable)
        {
#if SDL_BYTEORDER == SDL_BIG_ENDIAN
            constexpr uint32_t preferredPboFormat = SDL_PIXELFORMAT_ARGB8888;
#else
            constexpr uint32_t preferredPboFormat = SDL_PIXELFORMAT_RGBA32;
#endif
            bool compatibleFormatSupported = false;
            for (uint32_t i = 0; i < rendererInfo.num_texture_formats; i++)
            {
                if (rendererInfo.texture_formats[i] == preferredPboFormat)
                {
                    compatibleFormatSupported = true;
                    pixelFormat = preferredPboFormat;
                    break;
                }
            }
            if (!compatibleFormatSupported)
            {
                const auto fallbackPboFormat = preferredPboFormat == SDL_PIXELFORMAT_RGBA32
                    ? SDL_PIXELFORMAT_ARGB8888
                    : SDL_PIXELFORMAT_RGBA32;
                for (uint32_t i = 0; i < rendererInfo.num_texture_formats; i++)
                {
                    if (rendererInfo.texture_formats[i] == fallbackPboFormat)
                    {
                        compatibleFormatSupported = true;
                        pixelFormat = fallbackPboFormat;
                        break;
                    }
                }
            }
            if (!compatibleFormatSupported)
                LOG_VERBOSE("OpenGL PBO uploads unavailable: renderer advertises no compatible 32-bit pixel format");
        }
#endif

        ScaleQuality scaleQuality = GetContext()->GetUiContext().GetScaleQuality();
        if (scaleQuality == ScaleQuality::smoothNearestNeighbour)
        {
            scaleQuality = ScaleQuality::linear;
            smoothNN = true;
        }
        else
        {
            smoothNN = false;
        }

        if (smoothNN)
        {
            if (_scaledScreenTexture != nullptr)
            {
                SDL_DestroyTexture(_scaledScreenTexture);
            }

            char scaleQualityBuffer[4];
            snprintf(scaleQualityBuffer, sizeof(scaleQualityBuffer), "%d", static_cast<int32_t>(scaleQuality));
            SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0");

            _screenTexture = SDL_CreateTexture(_sdlRenderer, pixelFormat, SDL_TEXTUREACCESS_STREAMING, width, height);
            Guard::Assert(
                _screenTexture != nullptr, "Failed to create unscaled screen texture (%ux%u, pixelFormat = %u): %s", width,
                height, pixelFormat, SDL_GetError());

            SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, scaleQualityBuffer);

            uint32_t scale = std::ceil(Config::Get().general.windowScale);
            _scaledScreenTexture = SDL_CreateTexture(
                _sdlRenderer, pixelFormat, SDL_TEXTUREACCESS_TARGET, width * scale, height * scale);

            Guard::Assert(
                _scaledScreenTexture != nullptr,
                "Failed to create scaled screen texture (%ux%u, scale = %u, pixelFormat = %u): %s", width, height, scale,
                pixelFormat, SDL_GetError());
        }
        else
        {
            _screenTexture = SDL_CreateTexture(_sdlRenderer, pixelFormat, SDL_TEXTUREACCESS_STREAMING, width, height);
            Guard::Assert(
                _screenTexture != nullptr, "Failed to create screen texture (%ux%u, pixelFormat = %u): %s", width, height,
                pixelFormat, SDL_GetError());
        }

        uint32_t format;
        SDL_QueryTexture(_screenTexture, &format, nullptr, nullptr, nullptr);
        _screenTextureFormat = SDL_AllocFormat(format);
#ifndef DISABLE_OPENGL
        _pixelBufferUploadAvailable &= format == SDL_PIXELFORMAT_RGBA32 || format == SDL_PIXELFORMAT_ARGB8888;
        if (_pixelBufferUploadAvailable)
            LOG_VERBOSE("Using OpenGL pixel buffer objects for screen texture uploads");
        else if (format != SDL_PIXELFORMAT_RGBA32 && format != SDL_PIXELFORMAT_ARGB8888)
            LOG_VERBOSE("OpenGL PBO uploads unavailable: screen texture format is %s",
                SDL_GetPixelFormatName(format));
#endif

        X8DrawingEngine::Resize(width, height);
        ResetPresentationDirtyGrid(width, height);
    }

    void Invalidate(int32_t left, int32_t top, int32_t right, int32_t bottom) override
    {
        X8DrawingEngine::Invalidate(left, top, right, bottom);
        _presentationDirtyGrid.invalidate(left, top, right, bottom);
    }

    void CopyRect(int32_t x, int32_t y, int32_t width, int32_t height, int32_t dx, int32_t dy) override
    {
        X8DrawingEngine::CopyRect(x, y, width, height, dx, dy);
        _presentationDirtyGrid.invalidate(x, y, x + width, y + height);
    }

    void SetPalette(const GamePalette& palette) override
    {
        X8DrawingEngine::SetPalette(palette);
        if (_screenTextureFormat != nullptr)
        {
            for (int32_t i = 0; i < 256; i++)
            {
                _paletteHWMapped[i] = SDL_MapRGB(_screenTextureFormat, palette[i].red, palette[i].green, palette[i].blue);
                _paletteHWMapped16[i] = static_cast<uint16_t>(_paletteHWMapped[i]);
            }

            if (Config::Get().general.enableLightFx)
            {
                auto& lightPalette = LightFx::GetPalette();
                for (int32_t i = 0; i < 256; i++)
                {
                    const auto& src = lightPalette[i];
                    _lightPaletteHWMapped[i] = SDL_MapRGBA(_screenTextureFormat, src.red, src.green, src.blue, src.alpha);
                }
            }
        }
        InvalidatePresentationScreen();
    }

    void PaintWindows() override
    {
        if (gPaintForceRedraw)
            InvalidatePresentationScreen();
        X8DrawingEngine::PaintWindows();
    }

    void PaintWeather() override
    {
        if (Config::Get().general.renderWeatherEffects
            && getGameState().weatherCurrent.level != Weather::Level::none)
            InvalidatePresentationScreen();
        X8DrawingEngine::PaintWeather();
    }

    bool TryEnableDirectSurface(uint32_t width, uint32_t height)
    {
        const auto scaleQuality = GetContext()->GetUiContext().GetScaleQuality();
        if (scaleQuality == ScaleQuality::smoothNearestNeighbour)
            return false;

        SDL_Surface* surface = SDL_GetWindowSurface(_window);
        if (surface == nullptr)
            return false;

        const int bytesPerPixel = surface->format->BytesPerPixel;
        if (surface->w != static_cast<int>(width) || surface->h != static_cast<int>(height)
            || (bytesPerPixel != 2 && bytesPerPixel != 4)
            || (Config::Get().general.enableLightFx && bytesPerPixel != 4))
        {
            SDL_DestroyWindowSurface(_window);
            return false;
        }

        _screenTextureFormat = SDL_AllocFormat(surface->format->format);
        if (_screenTextureFormat == nullptr)
        {
            SDL_DestroyWindowSurface(_window);
            return false;
        }

        _windowSurface = surface;
        _directSurfaceMode = true;
        _dirtyOverlayPixel = SDL_CreateRGBSurfaceWithFormat(0, 1, 1, 0, surface->format->format);
        if (_dirtyOverlayPixel != nullptr)
        {
            SDL_FillRect(_dirtyOverlayPixel, nullptr,
                SDL_MapRGBA(_dirtyOverlayPixel->format, 255, 255, 255, 255));
            SDL_SetSurfaceBlendMode(_dirtyOverlayPixel, SDL_BLENDMODE_BLEND);
        }
        return true;
    }

    void BeginDraw() override
    {
        if (IntroIsPlaying())
            InvalidatePresentationScreen();
        X8DrawingEngine::BeginDraw();
    }

    void EndDraw() override
    {
        X8DrawingEngine::EndDraw();

        Display();
    }

protected:
    void OnDrawDirtyBlock(int32_t left, int32_t top, int32_t right, int32_t bottom) override
    {
        _presentationDirtyGrid.invalidate(left, top, right, bottom);
        if (gShowDirtyVisuals)
        {
            const auto columns = ((right - left) + (_invalidationGrid.getBlockWidth() - 1)) / _invalidationGrid.getBlockWidth();
            const auto rows = ((bottom - top) + (_invalidationGrid.getBlockHeight() - 1)) / _invalidationGrid.getBlockHeight();
            const auto firstRow = top / _invalidationGrid.getBlockHeight();
            const auto firstColumn = left / _invalidationGrid.getBlockWidth();

            for (uint32_t y = 0; y < rows; y++)
            {
                for (uint32_t x = 0; x < columns; x++)
                {
                    SetDirtyVisualTime(firstColumn + x, firstRow + y, gCurrentRealTimeTicks + kDirtyVisualTime);
                }
            }
        }
    }

private:
    void ResetPresentationDirtyGrid(uint32_t width, uint32_t height)
    {
        _presentationDirtyGrid.reset(width, height, 1u << 7, 1u << 7);
        InvalidatePresentationScreen();
    }

    void InvalidatePresentationScreen()
    {
        _presentationDirtyGrid.invalidate(0, 0, static_cast<int32_t>(_width), static_cast<int32_t>(_height));
    }

    void RestorePresentationDirtyRects(const std::vector<SDL_Rect>& rects)
    {
        for (const auto& rect : rects)
            _presentationDirtyGrid.invalidate(rect.x, rect.y, rect.x + rect.w, rect.y + rect.h);
    }

    std::vector<SDL_Rect> CollectPresentationDirtyRects(bool forceFull)
    {
        if (forceFull)
            InvalidatePresentationScreen();

        std::vector<SDL_Rect> rects;
        uint64_t dirtyArea = 0;
        _presentationDirtyGrid.traverseDirtyCells([&](int32_t left, int32_t top, int32_t right, int32_t bottom) {
            rects.push_back({ left, top, right - left, bottom - top });
            dirtyArea += static_cast<uint64_t>(right - left) * (bottom - top);
        });

        if (rects.empty())
            return rects;

        const auto screenArea = static_cast<uint64_t>(_width) * _height;
        if (rects.size() > 32 || dirtyArea * 2 >= screenArea)
            return { SDL_Rect{ 0, 0, static_cast<int32_t>(_width), static_cast<int32_t>(_height) } };
        return rects;
    }

    void Display()
    {
        if (_directSurfaceMode && _windowSurface != nullptr)
        {
            auto* viewport = Config::Get().general.enableLightFx ? WindowGetViewport(WindowGetMain()) : nullptr;
            auto dirtyRects = CollectPresentationDirtyRects(viewport != nullptr || gShowDirtyVisuals);
            if (dirtyRects.empty())
                return;

            if (SDL_MUSTLOCK(_windowSurface) && SDL_LockSurface(_windowSurface) < 0)
            {
                RestorePresentationDirtyRects(dirtyRects);
                return;
            }

            if (viewport != nullptr)
            {
                LightFx::RenderToTexture(*viewport, _windowSurface->pixels, _windowSurface->pitch, _bits,
                    _width, _height, _paletteHWMapped, _lightPaletteHWMapped);
            }
            else
            {
                for (const auto& rect : dirtyRects)
                {
                    auto* dst = static_cast<uint8_t*>(_windowSurface->pixels) + rect.y * _windowSurface->pitch
                        + rect.x * _windowSurface->format->BytesPerPixel;
                    const auto* src = _bits + rect.y * _pitch + rect.x;
                    if (_windowSurface->format->BytesPerPixel == 2)
                    {
                        CopyBitsToPixels(dst, _windowSurface->pitch, src, _pitch, rect.w, rect.h, _paletteHWMapped16);
                    }
                    else
                    {
                        CopyBitsToPixels(dst, _windowSurface->pitch, src, _pitch, rect.w, rect.h, _paletteHWMapped);
                    }
                }
            }

            if (SDL_MUSTLOCK(_windowSurface))
                SDL_UnlockSurface(_windowSurface);

            if (gShowDirtyVisuals)
            {
                RenderDirtyVisualsToSurface();
                if (SDL_UpdateWindowSurface(_window) < 0)
                    RestorePresentationDirtyRects(dirtyRects);
            }
            else if (dirtyRects.size() == 1 && dirtyRects[0].x == 0 && dirtyRects[0].y == 0
                     && dirtyRects[0].w == static_cast<int32_t>(_width)
                     && dirtyRects[0].h == static_cast<int32_t>(_height))
            {
                if (SDL_UpdateWindowSurface(_window) < 0)
                    RestorePresentationDirtyRects(dirtyRects);
            }
            else
            {
                if (SDL_UpdateWindowSurfaceRects(_window, dirtyRects.data(), static_cast<int32_t>(dirtyRects.size())) < 0)
                    RestorePresentationDirtyRects(dirtyRects);
            }
            return;
        }

        if (_sdlRenderer == nullptr || _screenTexture == nullptr)
        {
            return;
        }

        auto* viewport = WindowGetViewport(WindowGetMain());

        if (Config::Get().general.enableLightFx && viewport != nullptr)
        {
            CollectPresentationDirtyRects(true);
            void* pixels;
            int32_t pitch;
            if (SDL_LockTexture(_screenTexture, nullptr, &pixels, &pitch) == 0)
            {
                LightFx::RenderToTexture(
                    *viewport, pixels, pitch, _bits, _width, _height, _paletteHWMapped, _lightPaletteHWMapped);
                SDL_UnlockTexture(_screenTexture);
            }
            else
            {
                InvalidatePresentationScreen();
            }
        }
        else
        {
            auto dirtyRects = CollectPresentationDirtyRects(gShowDirtyVisuals);
            bool convertedAllRects = true;
#ifndef DISABLE_OPENGL
            if (_pixelBufferUploadAvailable && !dirtyRects.empty())
            {
                const char* failureReason = nullptr;
                convertedAllRects = CopyBitsToTextureRectsPbo(_screenTexture, _bits, _pitch, dirtyRects,
                    _paletteHWMapped, failureReason);
                if (!convertedAllRects)
                {
                    LOG_VERBOSE("OpenGL PBO upload failed (%s); disabling PBO uploads",
                        failureReason != nullptr ? failureReason : "unknown reason");
                    _pixelBufferUploadAvailable = false;
                }
                else if (!_pixelBufferUploadLogged)
                {
                    LOG_VERBOSE("Submitted screen texture upload through the OpenGL PBO path");
                    _pixelBufferUploadLogged = true;
                }
            }
            else
#endif
            {
                for (const auto& rect : dirtyRects)
                {
                    if (_screenTextureFormat->BytesPerPixel == 2)
                    {
                        convertedAllRects &=
                            CopyBitsToTextureRect(_screenTexture, _bits, _pitch, rect, _paletteHWMapped16);
                    }
                    else
                    {
                        convertedAllRects &= CopyBitsToTextureRect(_screenTexture, _bits, _pitch, rect, _paletteHWMapped);
                    }
                }
            }
            if (!convertedAllRects && !dirtyRects.empty())
            {
                const SDL_Rect fullRect{ 0, 0, static_cast<int32_t>(_width), static_cast<int32_t>(_height) };
                if (_screenTextureFormat->BytesPerPixel == 2)
                    convertedAllRects =
                        CopyBitsToTextureRect(_screenTexture, _bits, _pitch, fullRect, _paletteHWMapped16);
                else
                    convertedAllRects = CopyBitsToTextureRect(_screenTexture, _bits, _pitch, fullRect, _paletteHWMapped);
            }
            if (!convertedAllRects && !dirtyRects.empty())
                RestorePresentationDirtyRects(dirtyRects);
        }
        if (smoothNN)
        {
            SDL_SetRenderTarget(_sdlRenderer, _scaledScreenTexture);
            SDL_RenderCopy(_sdlRenderer, _screenTexture, nullptr, nullptr);

            SDL_SetRenderTarget(_sdlRenderer, nullptr);
            SDL_RenderCopy(_sdlRenderer, _scaledScreenTexture, nullptr, nullptr);
        }
        else
        {
            SDL_RenderCopy(_sdlRenderer, _screenTexture, nullptr, nullptr);
        }

        if (gShowDirtyVisuals)
        {
            RenderDirtyVisuals();
        }

        SDL_RenderPresent(_sdlRenderer);
    }

    void RenderDirtyVisualsToSurface()
    {
        if (_dirtyOverlayPixel == nullptr)
            return;

        int windowW = 0;
        int windowH = 0;
        SDL_GetWindowSize(_window, &windowW, &windowH);
        if (windowW <= 0 || windowH <= 0)
            return;

        const float scaleX = Config::Get().general.windowScale * _windowSurface->w / static_cast<float>(windowW);
        const float scaleY = Config::Get().general.windowScale * _windowSurface->h / static_cast<float>(windowH);
        for (uint32_t y = 0; y < _invalidationGrid.getRowCount(); y++)
        {
            for (uint32_t x = 0; x < _invalidationGrid.getColumnCount(); x++)
            {
                const auto timeEnd = GetDirtyVisualTime(x, y);
                const auto timeLeft = gCurrentRealTimeTicks < timeEnd ? timeEnd - gCurrentRealTimeTicks : 0;
                if (timeLeft == 0)
                    continue;

                const auto alpha = static_cast<uint8_t>(timeLeft * kDirtyRegionAlpha / kDirtyVisualTime);
                SDL_SetSurfaceAlphaMod(_dirtyOverlayPixel, alpha);
                SDL_Rect dstRect{
                    static_cast<int32_t>(x * _invalidationGrid.getBlockWidth() * scaleX),
                    static_cast<int32_t>(y * _invalidationGrid.getBlockHeight() * scaleY),
                    static_cast<int32_t>(_invalidationGrid.getBlockWidth() * scaleX),
                    static_cast<int32_t>(_invalidationGrid.getBlockHeight() * scaleY),
                };
                SDL_BlitScaled(_dirtyOverlayPixel, nullptr, _windowSurface, &dstRect);
            }
        }
    }

    static uint32_t PackTwoPixels(uint16_t first, uint16_t second)
    {
        if constexpr (std::endian::native == std::endian::little)
        {
            return static_cast<uint32_t>(first) | (static_cast<uint32_t>(second) << 16);
        }
        else
        {
            return (static_cast<uint32_t>(first) << 16) | static_cast<uint32_t>(second);
        }
    }

    template<typename Word>
    static inline Word LoadAlignedPaletteIndexWord(const PaletteIndex* src)
    {
        Word result;
        std::memcpy(&result, std::assume_aligned<alignof(Word)>(src), sizeof(result));
        return result;
    }

    template<size_t Index, typename Word>
    static constexpr uint32_t ExtractPaletteIndex(Word packedIndices)
    {
        constexpr size_t byteIndex = Index % sizeof(Word);
        constexpr size_t shift = std::endian::native == std::endian::big
            ? (sizeof(Word) - byteIndex - 1) * 8
            : byteIndex * 8;
        return (packedIndices >> shift) & 0xFF;
    }

    static inline void LoadFourPaletteIndices(
        const PaletteIndex* src, uint32_t& index0, uint32_t& index1, uint32_t& index2, uint32_t& index3)
    {
        const auto packedIndices = LoadAlignedPaletteIndexWord<uint32_t>(src);
        index0 = ExtractPaletteIndex<0>(packedIndices);
        index1 = ExtractPaletteIndex<1>(packedIndices);
        index2 = ExtractPaletteIndex<2>(packedIndices);
        index3 = ExtractPaletteIndex<3>(packedIndices);
    }

    static inline void LoadEightPaletteIndices(
        const PaletteIndex* src, uint32_t& index0, uint32_t& index1, uint32_t& index2, uint32_t& index3,
        uint32_t& index4, uint32_t& index5, uint32_t& index6, uint32_t& index7)
    {
        if constexpr (sizeof(uintptr_t) == 8)
        {
            const auto packedIndices = LoadAlignedPaletteIndexWord<uint64_t>(src);
            index0 = ExtractPaletteIndex<0>(packedIndices);
            index1 = ExtractPaletteIndex<1>(packedIndices);
            index2 = ExtractPaletteIndex<2>(packedIndices);
            index3 = ExtractPaletteIndex<3>(packedIndices);
            index4 = ExtractPaletteIndex<4>(packedIndices);
            index5 = ExtractPaletteIndex<5>(packedIndices);
            index6 = ExtractPaletteIndex<6>(packedIndices);
            index7 = ExtractPaletteIndex<7>(packedIndices);
        }
        else
        {
            LoadFourPaletteIndices(src, index0, index1, index2, index3);
            LoadFourPaletteIndices(src + 4, index4, index5, index6, index7);
        }
    }

    static uint64_t PackFourPixels(uint16_t pixel0, uint16_t pixel1, uint16_t pixel2, uint16_t pixel3)
    {
        const auto pair01 = PackTwoPixels(pixel0, pixel1);
        const auto pair23 = PackTwoPixels(pixel2, pixel3);
        if constexpr (std::endian::native == std::endian::little)
        {
            return static_cast<uint64_t>(pair01) | (static_cast<uint64_t>(pair23) << 32);
        }
        else
        {
            return (static_cast<uint64_t>(pair01) << 32) | pair23;
        }
    }

    static uint64_t PackTwoPixels(uint32_t pixel0, uint32_t pixel1)
    {
        if constexpr (std::endian::native == std::endian::little)
        {
            return static_cast<uint64_t>(pixel0) | (static_cast<uint64_t>(pixel1) << 32);
        }
        else
        {
            return (static_cast<uint64_t>(pixel0) << 32) | pixel1;
        }
    }

    static inline void StoreEightPixels(
        uint32_t* dst, uint32_t pixel0, uint32_t pixel1, uint32_t pixel2, uint32_t pixel3, uint32_t pixel4,
        uint32_t pixel5, uint32_t pixel6, uint32_t pixel7)
    {
        if constexpr (sizeof(uintptr_t) == 8)
        {
            const auto pair01 = PackTwoPixels(pixel0, pixel1);
            const auto pair23 = PackTwoPixels(pixel2, pixel3);
            const auto pair45 = PackTwoPixels(pixel4, pixel5);
            const auto pair67 = PackTwoPixels(pixel6, pixel7);
            std::memcpy(dst, &pair01, sizeof(pair01));
            std::memcpy(dst + 2, &pair23, sizeof(pair23));
            std::memcpy(dst + 4, &pair45, sizeof(pair45));
            std::memcpy(dst + 6, &pair67, sizeof(pair67));
        }
        else
        {
            dst[0] = pixel0;
            dst[1] = pixel1;
            dst[2] = pixel2;
            dst[3] = pixel3;
            dst[4] = pixel4;
            dst[5] = pixel5;
            dst[6] = pixel6;
            dst[7] = pixel7;
        }
    }

    static inline void StoreEightPixels(
        uint8_t* dst, uint16_t pixel0, uint16_t pixel1, uint16_t pixel2, uint16_t pixel3, uint16_t pixel4,
        uint16_t pixel5, uint16_t pixel6, uint16_t pixel7)
    {
        if constexpr (sizeof(uintptr_t) == 8)
        {
            const auto pixels0123 = PackFourPixels(pixel0, pixel1, pixel2, pixel3);
            const auto pixels4567 = PackFourPixels(pixel4, pixel5, pixel6, pixel7);
            std::memcpy(dst, &pixels0123, sizeof(pixels0123));
            std::memcpy(dst + 8, &pixels4567, sizeof(pixels4567));
        }
        else
        {
            const auto pair01 = PackTwoPixels(pixel0, pixel1);
            const auto pair23 = PackTwoPixels(pixel2, pixel3);
            const auto pair45 = PackTwoPixels(pixel4, pixel5);
            const auto pair67 = PackTwoPixels(pixel6, pixel7);
            std::memcpy(dst, &pair01, sizeof(pair01));
            std::memcpy(dst + 4, &pair23, sizeof(pair23));
            std::memcpy(dst + 8, &pair45, sizeof(pair45));
            std::memcpy(dst + 12, &pair67, sizeof(pair67));
        }
    }

    template<typename Pixel>
    static void CopyBitsToPixels(
        void* pixels, int32_t pitch, const PaletteIndex* src, int32_t srcPitch, int32_t width, int32_t height,
        const Pixel* palette)
    {
        for (int32_t y = 0; y < height; y++)
        {
            auto* row = static_cast<uint8_t*>(pixels) + y * pitch;
            if constexpr (sizeof(Pixel) == sizeof(uint32_t))
            {
                auto* dst = reinterpret_cast<uint32_t*>(row);
                int32_t x = 0;
                if constexpr (sizeof(uintptr_t) == 8)
                {
                    while (width - x >= 8 && (reinterpret_cast<uintptr_t>(src) & 7) != 0)
                    {
                        *dst++ = palette[EnumValue(*src++)];
                        x++;
                    }
                }
                while (x < width && (reinterpret_cast<uintptr_t>(src) & 3) != 0)
                {
                    *dst++ = palette[EnumValue(*src++)];
                    x++;
                }
                for (; width - x >= 8; x += 8)
                {
                    uint32_t index0, index1, index2, index3;
                    uint32_t index4, index5, index6, index7;
                    LoadEightPaletteIndices(src, index0, index1, index2, index3, index4, index5, index6, index7);

                    const auto c0 = palette[index0];
                    const auto c1 = palette[index1];
                    const auto c2 = palette[index2];
                    const auto c3 = palette[index3];
                    const auto c4 = palette[index4];
                    const auto c5 = palette[index5];
                    const auto c6 = palette[index6];
                    const auto c7 = palette[index7];
                    StoreEightPixels(dst, c0, c1, c2, c3, c4, c5, c6, c7);
                    src += 8;
                    dst += 8;
                }
                for (; width - x >= 4; x += 4)
                {
                    uint32_t index0, index1, index2, index3;
                    LoadFourPaletteIndices(src, index0, index1, index2, index3);
                    src += 4;
                    const auto c0 = palette[index0];
                    const auto c1 = palette[index1];
                    const auto c2 = palette[index2];
                    const auto c3 = palette[index3];
                    dst[0] = c0; dst[1] = c1; dst[2] = c2; dst[3] = c3;
                    dst += 4;
                }
                for (; x < width; x++)
                    *dst++ = palette[EnumValue(*src++)];
            }
            else
            {
                auto* dst = row;
                int32_t x = 0;
                if constexpr (sizeof(uintptr_t) == 8)
                {
                    while (width - x >= 8 && (reinterpret_cast<uintptr_t>(src) & 7) != 0)
                    {
                        const auto colour = palette[EnumValue(*src++)];
                        std::memcpy(dst, &colour, sizeof(colour));
                        dst += sizeof(colour);
                        x++;
                    }
                }
                while (x < width && (reinterpret_cast<uintptr_t>(src) & 3) != 0)
                {
                    const auto colour = palette[EnumValue(*src++)];
                    std::memcpy(dst, &colour, sizeof(colour));
                    dst += sizeof(colour);
                    x++;
                }
                for (; width - x >= 8; x += 8)
                {
                    uint32_t index0, index1, index2, index3;
                    uint32_t index4, index5, index6, index7;
                    LoadEightPaletteIndices(src, index0, index1, index2, index3, index4, index5, index6, index7);

                    StoreEightPixels(
                        dst, palette[index0], palette[index1], palette[index2], palette[index3], palette[index4],
                        palette[index5], palette[index6], palette[index7]);
                    src += 8;
                    dst += 16;
                }
                for (; width - x >= 4; x += 4)
                {
                    uint32_t index0, index1, index2, index3;
                    LoadFourPaletteIndices(src, index0, index1, index2, index3);
                    src += 4;
                    const auto packed01 = PackTwoPixels(palette[index0], palette[index1]);
                    const auto packed23 = PackTwoPixels(palette[index2], palette[index3]);
                    std::memcpy(dst, &packed01, sizeof(packed01));
                    std::memcpy(dst + sizeof(packed01), &packed23, sizeof(packed23));
                    dst += sizeof(packed01) + sizeof(packed23);
                }
                for (; x < width; x++)
                {
                    const auto colour = palette[EnumValue(*src++)];
                    std::memcpy(dst, &colour, sizeof(colour));
                    dst += sizeof(colour);
                }
            }
            src += srcPitch - width;
        }
    }

    template<typename Pixel>
    bool CopyBitsToTextureRect(SDL_Texture* texture, const PaletteIndex* src, int32_t srcPitch, const SDL_Rect& rect,
        const Pixel* palette)
    {
        void* pixels;
        int32_t pitch;
        if (SDL_LockTexture(texture, &rect, &pixels, &pitch) == 0)
        {
            CopyBitsToPixels(pixels, pitch, src + rect.y * srcPitch + rect.x, srcPitch, rect.w, rect.h, palette);
            SDL_UnlockTexture(texture);
            return true;
        }
        return false;
    }

#ifndef DISABLE_OPENGL
    void InitialisePixelBufferUploads()
    {
        SDL_RendererInfo rendererInfo{};
        if (SDL_GetRendererInfo(_sdlRenderer, &rendererInfo) < 0)
        {
            LOG_VERBOSE("OpenGL PBO uploads unavailable: SDL_GetRendererInfo failed: %s", SDL_GetError());
            return;
        }
        if (rendererInfo.name == nullptr || std::strcmp(rendererInfo.name, "opengl") != 0)
        {
            LOG_VERBOSE("OpenGL PBO uploads unavailable: SDL renderer is %s",
                rendererInfo.name != nullptr ? rendererInfo.name : "(unknown)");
            return;
        }

        _pixelBufferFunctions.GenBuffers =
            reinterpret_cast<PixelBufferFunctions::GenBuffersProc>(SDL_GL_GetProcAddress("glGenBuffers"));
        _pixelBufferFunctions.BindBuffer =
            reinterpret_cast<PixelBufferFunctions::BindBufferProc>(SDL_GL_GetProcAddress("glBindBuffer"));
        _pixelBufferFunctions.BufferData =
            reinterpret_cast<PixelBufferFunctions::BufferDataProc>(SDL_GL_GetProcAddress("glBufferData"));
        _pixelBufferFunctions.MapBuffer =
            reinterpret_cast<PixelBufferFunctions::MapBufferProc>(SDL_GL_GetProcAddress("glMapBuffer"));
        _pixelBufferFunctions.UnmapBuffer =
            reinterpret_cast<PixelBufferFunctions::UnmapBufferProc>(SDL_GL_GetProcAddress("glUnmapBuffer"));
        _pixelBufferFunctions.GetError =
            reinterpret_cast<PixelBufferFunctions::GetErrorProc>(SDL_GL_GetProcAddress("glGetError"));
        _pixelBufferFunctions.GetIntegerv =
            reinterpret_cast<PixelBufferFunctions::GetIntegervProc>(SDL_GL_GetProcAddress("glGetIntegerv"));
        _pixelBufferFunctions.PixelStorei =
            reinterpret_cast<PixelBufferFunctions::PixelStoreiProc>(SDL_GL_GetProcAddress("glPixelStorei"));
        _pixelBufferFunctions.TexSubImage2D =
            reinterpret_cast<PixelBufferFunctions::TexSubImage2DProc>(SDL_GL_GetProcAddress("glTexSubImage2D"));
        _pixelBufferUploadAvailable = _pixelBufferFunctions.GenBuffers != nullptr
            && _pixelBufferFunctions.BindBuffer != nullptr && _pixelBufferFunctions.BufferData != nullptr
            && _pixelBufferFunctions.MapBuffer != nullptr && _pixelBufferFunctions.UnmapBuffer != nullptr
            && _pixelBufferFunctions.GetError != nullptr && _pixelBufferFunctions.GetIntegerv != nullptr
            && _pixelBufferFunctions.PixelStorei != nullptr && _pixelBufferFunctions.TexSubImage2D != nullptr;
        if (!_pixelBufferUploadAvailable)
        {
            LOG_VERBOSE("OpenGL PBO uploads unavailable: one or more required GL entry points are missing");
            return;
        }
        if (_pixelBufferUploadAvailable)
        {
            while (_pixelBufferFunctions.GetError() != GL_NO_ERROR)
            {
            }
            GLint binding = 0;
            _pixelBufferFunctions.GetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &binding);
            _pixelBufferUploadAvailable = _pixelBufferFunctions.GetError() == GL_NO_ERROR;
            if (!_pixelBufferUploadAvailable)
                LOG_VERBOSE("OpenGL PBO uploads unavailable: pixel unpack buffers are unsupported");
        }
    }

    bool CopyBitsToTextureRectsPbo(SDL_Texture* texture, const PaletteIndex* src, int32_t srcPitch,
        const std::vector<SDL_Rect>& rects, const uint32_t* palette, const char*& failureReason)
    {
        const auto bufferSize = static_cast<uint64_t>(_width) * _height * sizeof(uint32_t);
        if (bufferSize > static_cast<uint64_t>(std::numeric_limits<GLsizeiptr>::max()))
        {
            failureReason = "buffer size exceeds GLsizeiptr";
            return false;
        }

#if SDL_VERSION_ATLEAST(2, 0, 10)
        if (SDL_RenderFlush(_sdlRenderer) < 0)
        {
            failureReason = "SDL_RenderFlush failed";
            return false;
        }
#endif

        float textureWidth = 1.0f;
        float textureHeight = 1.0f;
        if (SDL_GL_BindTexture(texture, &textureWidth, &textureHeight) < 0)
        {
            failureReason = "SDL_GL_BindTexture failed";
            return false;
        }

        const auto& gl = _pixelBufferFunctions;
        if (_pixelUnpackBuffers[0] == 0 || _pixelUnpackBuffers[1] == 0 || _pixelUnpackBuffers[2] == 0)
        {
            gl.GenBuffers(static_cast<GLsizei>(_pixelUnpackBuffers.size()), _pixelUnpackBuffers.data());
            if (_pixelUnpackBuffers[0] == 0 || _pixelUnpackBuffers[1] == 0 || _pixelUnpackBuffers[2] == 0)
            {
                SDL_GL_UnbindTexture(texture);
                failureReason = "glGenBuffers failed";
                return false;
            }
        }

        GLint previousBuffer = 0;
        GLint previousAlignment = 4;
        GLint previousRowLength = 0;
        GLint previousSkipRows = 0;
        GLint previousSkipPixels = 0;
        gl.GetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &previousBuffer);
        gl.GetIntegerv(GL_UNPACK_ALIGNMENT, &previousAlignment);
        gl.GetIntegerv(GL_UNPACK_ROW_LENGTH, &previousRowLength);
        gl.GetIntegerv(GL_UNPACK_SKIP_ROWS, &previousSkipRows);
        gl.GetIntegerv(GL_UNPACK_SKIP_PIXELS, &previousSkipPixels);

        const auto buffer = _pixelUnpackBuffers[_nextPixelUnpackBuffer];
        _nextPixelUnpackBuffer = (_nextPixelUnpackBuffer + 1) % _pixelUnpackBuffers.size();
        gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, buffer);
        if (_pixelUnpackBufferSize != static_cast<size_t>(bufferSize))
        {
            for (const auto pbo : _pixelUnpackBuffers)
            {
                gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
                gl.BufferData(GL_PIXEL_UNPACK_BUFFER, static_cast<GLsizeiptr>(bufferSize), nullptr, GL_STREAM_DRAW);
            }
            _pixelUnpackBufferSize = static_cast<size_t>(bufferSize);
            gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, buffer);
        }

        auto* pixels = static_cast<uint8_t*>(gl.MapBuffer(GL_PIXEL_UNPACK_BUFFER, GL_WRITE_ONLY));
        if (pixels == nullptr)
        {
            gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, static_cast<GLuint>(previousBuffer));
            SDL_GL_UnbindTexture(texture);
            failureReason = "glMapBuffer returned null";
            return false;
        }

        const auto pixelPitch = static_cast<int32_t>(_width * sizeof(uint32_t));
        for (const auto& rect : rects)
        {
            auto* dst = pixels + static_cast<size_t>(rect.y) * pixelPitch + rect.x * sizeof(uint32_t);
            const auto* source = src + rect.y * srcPitch + rect.x;
            CopyBitsToPixels(dst, pixelPitch, source, srcPitch, rect.w, rect.h, palette);
        }

        if (gl.UnmapBuffer(GL_PIXEL_UNPACK_BUFFER) == GL_FALSE)
        {
            gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, static_cast<GLuint>(previousBuffer));
            SDL_GL_UnbindTexture(texture);
            failureReason = "glUnmapBuffer reported corrupted storage";
            return false;
        }

        const auto textureTarget = textureWidth > 1.0f || textureHeight > 1.0f ? GL_TEXTURE_RECTANGLE_ARB : GL_TEXTURE_2D;
        gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
        gl.PixelStorei(GL_UNPACK_ROW_LENGTH, static_cast<GLint>(_width));
        gl.PixelStorei(GL_UNPACK_SKIP_ROWS, 0);
        gl.PixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
        const auto uploadFormat = _screenTextureFormat->format == SDL_PIXELFORMAT_ARGB8888 ? GL_BGRA : GL_RGBA;
        const auto uploadType = _screenTextureFormat->format == SDL_PIXELFORMAT_ARGB8888
            ? GL_UNSIGNED_INT_8_8_8_8_REV
            : GL_UNSIGNED_BYTE;
        for (const auto& rect : rects)
        {
            const auto offset = (static_cast<size_t>(rect.y) * _width + rect.x) * sizeof(uint32_t);
            gl.TexSubImage2D(textureTarget, 0, rect.x, rect.y, rect.w, rect.h, uploadFormat, uploadType,
                reinterpret_cast<const void*>(static_cast<uintptr_t>(offset)));
        }
        gl.PixelStorei(GL_UNPACK_ROW_LENGTH, previousRowLength);
        gl.PixelStorei(GL_UNPACK_SKIP_ROWS, previousSkipRows);
        gl.PixelStorei(GL_UNPACK_SKIP_PIXELS, previousSkipPixels);
        gl.PixelStorei(GL_UNPACK_ALIGNMENT, previousAlignment);
        gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, static_cast<GLuint>(previousBuffer));
        SDL_GL_UnbindTexture(texture);
        return true;
    }
#endif

    uint32_t GetDirtyVisualTime(uint32_t x, uint32_t y)
    {
        uint32_t result = 0;
        uint32_t i = y * _invalidationGrid.getColumnCount() + x;
        if (_dirtyVisualsTime.size() > i)
        {
            result = _dirtyVisualsTime[i];
        }
        return result;
    }

    void SetDirtyVisualTime(uint32_t x, uint32_t y, uint32_t value)
    {
        const auto rows = _invalidationGrid.getRowCount();
        const auto columns = _invalidationGrid.getColumnCount();

        _dirtyVisualsTime.resize(rows * columns);

        uint32_t i = y * _invalidationGrid.getColumnCount() + x;
        if (_dirtyVisualsTime.size() > i)
        {
            _dirtyVisualsTime[i] = value;
        }
    }

    void RenderDirtyVisuals()
    {
        int windowX, windowY, renderX, renderY;
        SDL_GetWindowSize(_window, &windowX, &windowY);
        SDL_GetRendererOutputSize(_sdlRenderer, &renderX, &renderY);

        float scaleX = Config::Get().general.windowScale * renderX / static_cast<float>(windowX);
        float scaleY = Config::Get().general.windowScale * renderY / static_cast<float>(windowY);

        SDL_SetRenderDrawBlendMode(_sdlRenderer, SDL_BLENDMODE_BLEND);
        for (uint32_t y = 0; y < _invalidationGrid.getRowCount(); y++)
        {
            for (uint32_t x = 0; x < _invalidationGrid.getColumnCount(); x++)
            {
                const auto timeEnd = GetDirtyVisualTime(x, y);
                const auto timeLeft = gCurrentRealTimeTicks < timeEnd ? timeEnd - gCurrentRealTimeTicks : 0;
                if (timeLeft > 0)
                {
                    uint8_t alpha = timeLeft * kDirtyRegionAlpha / kDirtyVisualTime;
                    SDL_Rect ddRect;
                    ddRect.x = static_cast<int32_t>(x * _invalidationGrid.getBlockWidth() * scaleX);
                    ddRect.y = static_cast<int32_t>(y * _invalidationGrid.getBlockHeight() * scaleY);
                    ddRect.w = static_cast<int32_t>(_invalidationGrid.getBlockWidth() * scaleX);
                    ddRect.h = static_cast<int32_t>(_invalidationGrid.getBlockHeight() * scaleY);

                    SDL_SetRenderDrawColor(_sdlRenderer, 255, 255, 255, alpha);
                    SDL_RenderFillRect(_sdlRenderer, &ddRect);
                }
            }
        }
    }
};

std::unique_ptr<IDrawingEngine> Ui::CreateHardwareDisplayDrawingEngine(IUiContext& uiContext)
{
    return std::make_unique<HardwareDisplayDrawingEngine>(uiContext);
}

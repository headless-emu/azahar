// Copyright 2023-2025 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <algorithm>
#include "common/color.h"
#include "core/core.h"
#include "core/frontend/emu_window.h"
#include "video_core/gpu.h"
#include "video_core/pica/pica_core.h"
#include "video_core/renderer_software/renderer_software.h"

namespace SwRenderer {

RendererSoftware::RendererSoftware(Core::System& system, Pica::PicaCore& pica_,
                                   Frontend::EmuWindow& window)
    : VideoCore::RendererBase{system, window, nullptr}, memory{system.Memory()}, pica{pica_},
      rasterizer{memory, pica} {}

RendererSoftware::~RendererSoftware() = default;

void RendererSoftware::SwapBuffers() {
    system.perf_stats->StartSwap();
    // Headless runs still execute the GPU, but only need display pixels for captures.
    if (render_window.GetWindowInfo().type != Frontend::WindowSystemType::Headless) {
        PrepareRenderTarget();
    } else if (IsScreenshotPending()) {
        CaptureHeadlessScreenshot();
    }
    system.perf_stats->EndSwap();
    EndFrame();
}

void RendererSoftware::CaptureHeadlessScreenshot() {
    PrepareRenderTarget();
    CaptureScreenshot();
}

void RendererSoftware::CaptureScreenshot() {
    const auto& layout = settings.screenshot_framebuffer_layout;
    auto* output = static_cast<u8*>(settings.screenshot_bits);
    std::fill_n(output, static_cast<std::size_t>(layout.width) * layout.height * 4, u8{0});

    // ScreenInfo contains landscape RGBA rows. RPC expects a top-down BGRA framebuffer.
    const auto draw = [&](VideoCore::ScreenId id, const Common::Rectangle<u32>& rect) {
        const auto& screen = Screen(id);
        if (screen.pixels.empty()) {
            return;
        }
        for (u32 y = rect.top; y < std::min(rect.bottom, layout.height); ++y) {
            const u32 sy = (y - rect.top) * screen.width / rect.GetHeight();
            for (u32 x = rect.left; x < std::min(rect.right, layout.width); ++x) {
                const u32 sx = (x - rect.left) * screen.height / rect.GetWidth();
                const auto* src = screen.pixels.data() + (sy * screen.height + sx) * 4;
                auto* dst = output + (y * layout.width + x) * 4;
                dst[0] = src[2];
                dst[1] = src[1];
                dst[2] = src[0];
                dst[3] = 255;
            }
        }
    };
    if (layout.top_screen_enabled) {
        draw(VideoCore::ScreenId::TopLeft, layout.top_screen);
    }
    if (layout.bottom_screen_enabled) {
        draw(VideoCore::ScreenId::Bottom, layout.bottom_screen);
    }

    auto callback = std::move(settings.screenshot_complete_callback);
    settings.screenshot_bits = nullptr;
    settings.screenshot_requested = false;
    callback(false);
}

void RendererSoftware::PrepareRenderTarget() {
    const auto& regs_lcd = pica.regs_lcd;
    for (u32 i = 0; i < 3; i++) {
        const u32 fb_id = i == 2 ? 1 : 0;

        const auto color_fill = fb_id == 0 ? regs_lcd.color_fill_top : regs_lcd.color_fill_bottom;
        LoadFBToScreenInfo(i, color_fill);
    }
}

void RendererSoftware::LoadFBToScreenInfo(int i, const Pica::ColorFill& color_fill) {
    const u32 fb_id = i == 2 ? 1 : 0;
    const auto& framebuffer = pica.regs.framebuffer_config[fb_id];
    auto& info = screen_infos[i];

    const PAddr framebuffer_addr =
        framebuffer.active_fb == 0 ? framebuffer.address_left1 : framebuffer.address_left2;
    const s32 bpp = Pica::BytesPerPixel(framebuffer.color_format);
    const u8* framebuffer_data = memory.GetPhysicalPointer(framebuffer_addr);

    const s32 pixel_stride = framebuffer.stride / bpp;
    info.height = framebuffer.height;
    info.width = pixel_stride;
    info.pixels.resize(info.width * info.height * 4);

    for (u32 y = 0; y < info.height; y++) {
        for (u32 x = 0; x < info.width; x++) {
            const u8* pixel = framebuffer_data + (y * pixel_stride + pixel_stride - 1 - x) * bpp;
            Common::Vec4 color = [&] {
                if (color_fill.is_enabled) {
                    return Common::Vec4<u8>(color_fill.color_r, color_fill.color_g,
                                            color_fill.color_b, 255);
                }

                switch (framebuffer.color_format) {
                case Pica::PixelFormat::RGBA8:
                    return Common::Color::DecodeRGBA8(pixel);
                case Pica::PixelFormat::RGB8:
                    return Common::Color::DecodeRGB8(pixel);
                case Pica::PixelFormat::RGB565:
                    return Common::Color::DecodeRGB565(pixel);
                case Pica::PixelFormat::RGB5A1:
                    return Common::Color::DecodeRGB5A1(pixel);
                case Pica::PixelFormat::RGBA4:
                    return Common::Color::DecodeRGBA4(pixel);
                }
                UNREACHABLE();
            }();
            const u32 output_offset = (x * info.height + y) * 4;
            u8* dest = info.pixels.data() + output_offset;
            std::memcpy(dest, color.AsArray(), sizeof(color));
        }
    }
}

} // namespace SwRenderer

// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <atomic>
#include <charconv>
#include <csignal>
#include <exception>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

#include "citra_meta/headless.h"
#include "common/file_util.h"
#include "common/logging/backend.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/string_util.h"
#include "core/3ds.h"
#include "core/core.h"
#include "core/frontend/applets/default_applets.h"
#include "core/frontend/emu_window.h"
#include "core/hle/service/service.h"
#include "core/loader/loader.h"
#include "network/network.h"
#include "video_core/gpu.h"
#include "video_core/renderer_base.h"

namespace {

constexpr std::string_view usage =
    "Usage: azahar --headless [options] <file path>\n"
    "Run without a display or audio devices.\n"
#if defined(ENABLE_VULKAN) && defined(ENABLE_SOFTWARE_RENDERER)
    "  --renderer NAME  vulkan (default) or software\n"
#elif defined(ENABLE_VULKAN)
    "  --renderer NAME  vulkan (default)\n"
#else
    "  --renderer NAME  software (default)\n"
#endif
    "  --frames N       Stop after N emulated display frames (default: unlimited)\n"
    "  --unthrottled    Disable the speed limit\n"
    "  --user-dir PATH  Use a separate data directory for saves, NAND and logs\n"
#ifdef ENABLE_SCRIPTING
    "  --rpc            Enable Azahar's scripting server (UDP 127.0.0.1:45987)\n"
#ifdef ENABLE_SCRIPTING_SYNC
    "  --start-paused   Wait at frame zero for RPC steps (requires --rpc, no --frames)\n"
#endif
#endif
    "  -h, --help       Display this help and exit\n"
    "Press Ctrl+C to stop.\n";

std::atomic_flag interrupted{};

void Interrupt(int) {
    interrupted.test_and_set();
}

class HeadlessWindow final : public Frontend::EmuWindow {
public:
    explicit HeadlessWindow(u64& frames_) : frames{frames_} {
        UpdateCurrentFramebufferLayout(Core::kScreenTopWidth,
                                       Core::kScreenTopHeight + Core::kScreenBottomHeight);
    }

    // RendererBase polls the primary window once at the end of each display frame.
    void PollEvents() override {
        ++frames;
    }

    u64& frames;
};

int Run(const std::string& path, u64 frame_limit) {
    Common::Log::Initialize("azahar_headless_log.txt");
    Common::Log::Start();
    SCOPE_EXIT({ Common::Log::Stop(); });

    const bool network_initialized = Network::Init();
    SCOPE_EXIT({
        if (network_initialized) {
            Network::Shutdown();
        }
    });

    // A slow host read should not consume the entire emulated frame budget.
    Settings::values.deterministic_async_operations.SetValue(true);
    Settings::values.output_type.SetValue(AudioCore::SinkType::Null);
    Settings::values.input_type.SetValue(AudioCore::InputType::Null);
    for (const auto& module : Service::service_module_map) {
        Settings::values.lle_modules.emplace(module.name, false);
    }

    auto& system = Core::System::GetInstance();
    u64 frames = 0;
#ifdef ENABLE_SCRIPTING_SYNC
    HeadlessWindow window{system.rpc_frames ? system.rpc_frames->completed : frames};
#else
    HeadlessWindow window{frames};
#endif
    Frontend::RegisterDefaultApplets(system);
    system.RegisterCoreLoopThreadId();
    system.ApplySettings();
    SCOPE_EXIT({
        // Renderer initialization can throw after the kernel starts but before power-on.
        if (system.KernelRunning()) {
            system.Shutdown();
        }
    });

    using Status = Core::System::ResultStatus;
    const auto result = system.Load(window, path);
    if (result != Status::Success) {
        std::cerr << "Failed to load " << path << " (core status " << static_cast<u32>(result)
                  << "). See azahar_headless_log.txt for details.\n";
        return 1;
    }

    u64 program_id{};
    system.GetAppLoader().ReadProgramId(program_id);
    system.GPU().ApplyPerProgramSettings(program_id);
    auto& renderer = system.GPU().Renderer();
    const bool vulkan = renderer.GetRendererID() == VideoCore::RendererID::Vulkan;
    if (vulkan) {
        renderer.Rasterizer()->LoadDefaultDiskResources(false, nullptr);
    }
    std::cout << "Headless emulation started (" << (vulkan ? "Vulkan" : "software") << ")"
              << std::endl;
    while (!interrupted.test() && (frame_limit == 0 || window.frames < frame_limit)) {
        const auto status = system.RunLoop();
        if (status == Status::ShutdownRequested) {
            break;
        }
        if (status != Status::Success) {
            std::cerr << "Emulation failed (core status " << static_cast<u32>(status) << ") "
                      << system.GetStatusDetails() << '\n';
            return 1;
        }
    }
    std::cout << "Stopped after " << window.frames
              << (window.frames == 1 ? " frame\n" : " frames\n");
    return 0;
}

} // namespace

int LaunchHeadless(int argc, char* argv[]) {
#ifdef _WIN32
    // main's narrow argv loses paths outside the active Windows code page.
    auto* wide_args = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!wide_args) {
        std::cerr << "Unable to read the command line\n";
        return 2;
    }
    SCOPE_EXIT({ LocalFree(wide_args); });
    std::vector<std::string> args;
    for (int i = 0; i < argc; ++i) {
        args.push_back(Common::UTF16ToUTF8(wide_args[i]));
    }
#else
    const std::vector<std::string> args(argv, argv + argc);
#endif

#ifdef ENABLE_VULKAN
    auto graphics_api = Settings::GraphicsAPI::Vulkan;
#else
    auto graphics_api = Settings::GraphicsAPI::Software;
#endif
    u64 frame_limit = 0;
#ifdef ENABLE_SCRIPTING_SYNC
    bool start_paused = false;
#endif
    std::string path;
    std::string user_dir;
    bool positional = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = args[i];
        if (positional || !arg.starts_with('-')) {
            if (!path.empty() || arg.empty()) {
                std::cerr << "Expected one game path\n" << usage;
                return 2;
            }
            path = arg;
        } else if (arg == "--") {
            positional = true;
        } else if (arg == "--headless") {
            continue;
        } else if (arg == "-h" || arg == "--help") {
            std::cout << usage;
            return 0;
        } else if (arg == "--renderer") {
            if (++i == argc) {
                std::cerr << "Missing renderer name\n";
                return 2;
            }
#ifdef ENABLE_VULKAN
            if (args[i] == "vulkan") {
                graphics_api = Settings::GraphicsAPI::Vulkan;
                continue;
            }
#endif
#ifdef ENABLE_SOFTWARE_RENDERER
            if (args[i] == "software") {
                graphics_api = Settings::GraphicsAPI::Software;
                continue;
            }
#endif
            std::cerr << "Unsupported headless renderer " << args[i] << '\n' << usage;
            return 2;
        } else if (arg == "--frames") {
            if (++i == argc) {
                std::cerr << "Missing frame count\n";
                return 2;
            }
            const auto& value = args[i];
            const auto end = value.data() + value.size();
            const auto [ptr, ec] = std::from_chars(value.data(), end, frame_limit);
            if (ec != std::errc{} || ptr != end || frame_limit == 0) {
                std::cerr << "Expected a positive integer after --frames\n";
                return 2;
            }
        } else if (arg == "--user-dir") {
            if (++i == argc || args[i].empty() || args[i].starts_with('-')) {
                std::cerr << "Missing user directory\n";
                return 2;
            }
            user_dir = FileUtil::SanitizePath(args[i]) + "/";
        } else if (arg == "--unthrottled") {
            Settings::values.frame_limit.SetValue(0);
#ifdef ENABLE_SCRIPTING
        } else if (arg == "--rpc") {
            Settings::values.enable_rpc_server.SetValue(true);
#ifdef ENABLE_SCRIPTING_SYNC
        } else if (arg == "--start-paused") {
            start_paused = true;
#endif
#endif
        } else {
            std::cerr << "Unsupported headless option " << arg << '\n' << usage;
            return 2;
        }
    }

    if (path.empty()) {
        std::cerr << usage;
        return 2;
    }
#ifdef ENABLE_SCRIPTING_SYNC
    if (start_paused) {
        if (!Settings::values.enable_rpc_server.GetValue() || frame_limit != 0) {
            std::cerr << "--start-paused requires --rpc and cannot be used with --frames\n";
            return 2;
        }
        Settings::values.frame_limit.SetValue(0);
        Core::System::GetInstance().rpc_frames.emplace();
    }
#endif
    if (!user_dir.empty()) {
        if (!FileUtil::CreateFullPath(user_dir) || !FileUtil::IsDirectory(user_dir)) {
            std::cerr << "Cannot use data directory " << user_dir << '\n';
            return 1;
        }
        FileUtil::SetUserPath(user_dir);
    }

    std::signal(SIGINT, Interrupt);
    std::signal(SIGTERM, Interrupt);
#ifdef SIGBREAK
    std::signal(SIGBREAK, Interrupt);
#endif
    Settings::values.graphics_api.SetValue(graphics_api);
    try {
        return Run(path, frame_limit);
    } catch (const std::exception& error) {
        std::cerr << "Headless emulation failed: " << error.what() << '\n';
        return 1;
    }
}

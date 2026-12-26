// Copyright 2024-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <iostream>
#include <string_view>

#include "citra_cli/citra_cli.h"
#include "common/detached_tasks.h"
#include "common/scope_exit.h"

#ifdef ENABLE_HEADLESS
#include "citra_meta/headless.h"
#endif

#ifdef ENABLE_QT
#include "citra_qt/citra_qt.h"
#endif
#ifdef ENABLE_ROOM
#include "citra_room/citra_room.h"
#endif

#ifdef _WIN32
extern "C" {
// tells Nvidia and AMD drivers to use the dedicated GPU by default on laptops with switchable
// graphics
__declspec(dllexport) unsigned long NvOptimusEnablement = 0x00000001;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
}
#endif

#if CITRA_HAS_SSE42
#include "common/x64/cpu_detect.h"
#ifdef _WIN32
#include <windows.h>
#endif

static bool CheckAndReportSSE42([[maybe_unused]] bool headless) {
    const auto& caps = Common::GetCPUCaps();
    if (!caps.sse4_2) {
        const std::string error_msg =
            "This application requires a CPU with SSE4.2 support or higher.\nTo run on unsupported "
            "systems, recompile the application with the ENABLE_SSE42 option disabled.";
#if defined(_WIN32) && defined(ENABLE_QT)
        if (!headless) {
            MessageBoxA(nullptr, error_msg.c_str(), "Incompatible CPU", MB_OK | MB_ICONERROR);
        }
#endif
        std::cerr << "Error: " << error_msg << std::endl;
        return false;
    }
    return true;
}
#endif

int main(int argc, char* argv[]) {
    Common::DetachedTasks detached_tasks;
    SCOPE_EXIT({ detached_tasks.WaitForAllTasks(); });

    [[maybe_unused]] bool headless = false;
#ifdef ENABLE_HEADLESS
    for (int i = 1; i < argc && std::string_view{argv[i]} != "--"; ++i) {
        if (std::string_view{argv[i]} == "--headless") {
            headless = true;
            break;
        }
    }
#endif

#if CITRA_HAS_SSE42
    if (!CheckAndReportSSE42(headless)) {
        return 1;
    }
#endif

#ifdef ENABLE_HEADLESS
    if (headless) {
        return LaunchHeadless(argc, argv);
    }
#endif

    if (CitraCLI::CheckForOptions(CitraCLI::cli_capture_optstring, argc, argv)) {
        return CitraCLI::ParseCommand(argc, argv);
    }

#if ENABLE_ROOM
    bool launch_room = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--room") == 0) {
            launch_room = true;
        }
    }

    if (launch_room) {
        return LaunchRoom(argc, argv, true);
    }
#endif

#if ENABLE_QT
    return LaunchQtFrontend(argc, argv);
#elif defined(ENABLE_HEADLESS)
    return LaunchHeadless(argc, argv);
#endif
}

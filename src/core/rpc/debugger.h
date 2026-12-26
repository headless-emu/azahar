// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version

#pragma once

#include <vector>
#include "common/common_types.h"

namespace Core {
class System;
class ARM_Interface;
}

namespace Core::RPC {
class Packet;

// Only accessed on the emulation thread, in stepped headless sessions.
class Debugger {
public:
    enum class Op : u32 {
        Registers, SetRegister, Break, Watch, Points, Delete, Clear, Step, Finish, Status, Read,
        WatchInfo
    };
    enum class Reason : u32 { Frame, Break, Watch, Step, Limit, Unmapped };

    explicit Debugger(System& system_) : system{system_} {}

    // Returns true if the reply must wait for guest execution.
    bool Request(Packet& packet);
    void Begin();
    void Complete();
    bool Execute(ARM_Interface& cpu);
    // Set by the scheduler only when the stopped CPU still owns its slice.
    bool resume_slice = false;
    bool HasBreakpoint(u32 core, u32 pc) const;
    bool HasWatchpoints() const;
    void SetWatchPages(bool enable);
    enum Access : u32 { Read = 1, Write = 2, Both = Read | Write };
    void OnAccess(Access access, u32 address, u32 size, u64 value,
                  u64 exclusive_old = 0, bool exclusive = false);
    bool Active() const {
        return !finishing && (steps || !points.empty());
    }
    bool Partial() const {
        return partial;
    }

private:
    struct Point {
        u32 id;
        u32 address;
        u32 core; // For a watch, the guest process ID instead.
        u32 size; // Zero denotes an execution breakpoint.
        u32 access;
    };

    void InvalidateWatchCode();
    void SetFinishing(bool value);
    struct WatchHitInfo {
        u32 id{};
        u32 pid{};
        u32 tid{};
        u32 pc{};
        bool thumb{};
        u32 opcode{};
        u32 access{};
        u32 address{};
        u32 size{};
        u64 value{};
        u32 next_pc{};
    } hit;
    void Stop(Reason reason, ARM_Interface& cpu, u32 id = 0, u32 before = 0, u32 after = 0);

    System& system;
    std::vector<Point> points;
    u32 next_id = 1;
    u32 skip_id = 0;
    bool partial = false;
    bool finishing = false;
    u32 step_core = 0;
    u32 steps = 0;
    u32 executed = 0;
    Reason reason = Reason::Frame;
    u32 stop_core = 0;
    u32 stop_pc = 0;
    u32 stop_id = 0;
    u32 old_value = 0;
    u32 new_value = 0;
};
} // namespace Core::RPC

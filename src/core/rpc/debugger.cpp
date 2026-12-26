// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version

#include <algorithm>
#include <array>
#include <cstring>
#include "common/arch.h"
#include "common/settings.h"
#if CITRA_ARCH(x86_64) || CITRA_ARCH(arm64)
#include "core/arm/dynarmic/arm_dynarmic.h"
#endif
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/process.h"
#include "core/hle/kernel/thread.h"
#include "core/memory.h"
#include "core/rpc/debugger.h"
#include "core/rpc/packet.h"

namespace Core::RPC {

bool Debugger::HasBreakpoint(u32 core, u32 pc) const {
    if (finishing) {
        return false;
    }
    return std::ranges::any_of(points, [=](const Point& point) {
        return !point.size && point.core == core && point.address == pc;
    });
}

// A tight loop can hit a breakpoint millions of times per frame. Drop the
// translated traps while finishing and restore them when execution pauses.
void Debugger::SetFinishing(bool value) {
    if (finishing == value) {
        return;
    }
    finishing = value;
    for (u32 i = 0; i < system.GetNumCores(); ++i) {
        if (std::ranges::any_of(points, [i](const Point& p) { return !p.size && p.core == i; })) {
            system.GetCore(i).ClearInstructionCache();
        }
    }
}

bool Debugger::HasWatchpoints() const {
    return std::ranges::any_of(points, [](const Point& point) { return point.size != 0; });
}

void Debugger::InvalidateWatchCode() {
    // Watch-aware translations are shared by all addresses and access masks.
    // Only entering or leaving watch mode changes the generated code.
    for (u32 i = 0; i < system.GetNumCores(); ++i) {
        system.GetCore(i).ClearInstructionCache();
    }
}

void Debugger::SetWatchPages(bool enable) {
    // Register only around CPU execution. Saves, remaps and kernel services must
    // see the original guest page table, including its normal direct pointers.
    auto process = system.Kernel().GetCurrentProcess();
    for (const auto& point : points) {
        if (point.size && point.core == process->process_id) {
            if (enable) {
                system.Memory().RegisterWatchpoint(*process, point.address, point.size);
            } else {
                system.Memory().UnregisterWatchpoint(*process, point.address, point.size);
            }
        }
    }
}

void Debugger::OnAccess(Access access, u32 address, u32 size, u64 value,
                        u64 exclusive_old, bool exclusive) {
    // A single LDM/STM can generate many callbacks. Report the first matching transfer.
    if (hit.id) {
        return;
    }
    for (const auto& point : points) {
        if (!(point.access & access) || u64{address} >= u64{point.address} + point.size ||
            u64{point.address} >= u64{address} + size) {
            continue;
        }
        auto process = system.Kernel().GetCurrentProcess();
        if (!process || process->process_id != point.core) {
            continue;
        }
        auto& cpu = system.GetRunningCore();
        const u32 pc = cpu.GetPC();
        const bool thumb = (cpu.GetCPSR() & 0x20) != 0;
        // Request a JIT exit at the end of this instruction, after all its transfers.
        cpu.PrepareReschedule();
        hit.id = point.id;
        hit.pid = process->process_id;
        hit.tid = system.Kernel().GetCurrentThreadManager().GetCurrentThread()->GetThreadId();
        hit.pc = pc;
        hit.thumb = thumb;
        hit.access = access;
        hit.address = address;
        hit.size = size;
        hit.value = value;

        // Snapshot the instruction before an ordinary store can modify the code.
        auto& memory = system.Memory();
        memory.ReadBlock(*process, pc, &hit.opcode, thumb ? 2 : 4);
        if (thumb && (hit.opcode & 0xF800) >= 0xE800) {
            memory.ReadBlock(*process, pc, &hit.opcode, 4);
        }
        memory.ReadBlock(*process, point.address, &old_value, point.size);
        new_value = old_value;
        if (access == Write) {
            // Keep the legacy old/new fields relative to the watched byte range.
            // Exclusive writes are reported only after the compare-and-swap succeeds.
            for (u32 i = 0; i < point.size; ++i) {
                const u32 offset = point.address + i - address;
                if (offset < size) {
                    const auto merge = [i, offset](u32 word, u64 data) {
                        const u32 byte = (data >> (8 * offset)) & 0xFF;
                        return (word & ~(0xFFu << (8 * i))) | (byte << (8 * i));
                    };
                    new_value = merge(new_value, value);
                    if (exclusive) {
                        old_value = merge(old_value, exclusive_old);
                    }
                }
            }
        }
        return;
    }
}

void Debugger::Begin() {
    reason = Reason::Frame;
    stop_core = stop_pc = stop_id = old_value = new_value = 0;
    executed = steps = 0;
    hit = {};
}

void Debugger::Complete() {
    SetFinishing(false);
    if (reason == Reason::Frame) {
        partial = false;
        skip_id = 0;
        if (steps) {
            reason = Reason::Limit;
            stop_core = step_core;
            stop_pc = system.GetCore(step_core).GetPC();
        }
    }
}

void Debugger::Stop(Reason why, ARM_Interface& cpu, u32 id, u32 before, u32 after) {
    reason = why;
    stop_core = cpu.GetID();
    stop_pc = cpu.GetPC();
    stop_id = id;
    old_value = before;
    new_value = after;
    partial = true;
    system.rpc_frames->target = system.rpc_frames->completed;
}

bool Debugger::Execute(ARM_Interface& cpu) {
    const u32 core = cpu.GetID();
    const bool stepping = steps && core == step_core;
    bool single = stepping;
    const auto process = system.Kernel().GetCurrentProcess();
    bool watching = false;
    for (const auto& point : points) {
        if (point.size) {
            if (process && process->process_id == point.core) {
                if (!system.Memory().IsValidVirtualAddress(*process, point.address)) {
                    Stop(Reason::Unmapped, cpu, point.id);
                    return true;
                }
                watching = true;
            }
        } else if (point.core == core) {
            // Interpreter backends lack Dynarmic's pre-translation hook.
#if CITRA_ARCH(x86_64) || CITRA_ARCH(arm64)
            single |= !Settings::values.use_cpu_jit.GetValue();
#else
            single = true;
#endif
            if (point.address == cpu.GetPC()) {
                if (skip_id != point.id) {
                    skip_id = point.id;
                    Stop(Reason::Break, cpu, point.id);
                    return true;
                }
                // Execute the instruction at the last breakpoint exactly once on resume.
                skip_id = 0;
                single = true;
            }
        }
    }

#if CITRA_ARCH(x86_64) || CITRA_ARCH(arm64)
    if (watching) {
        static_cast<ARM_Dynarmic&>(cpu).RunWatched(*this, single);
    } else
#endif
    if (single) {
        cpu.Step();
    } else {
        cpu.Run();
    }
    if (stepping) {
        ++executed;
    }
    if (hit.id) {
        Stop(Reason::Watch, cpu, hit.id, old_value, new_value);
        hit.next_pc = cpu.GetPC();
        stop_pc = hit.pc;
        return true;
    }
    if (stepping && executed == steps) {
        Stop(Reason::Step, cpu);
        return true;
    }
    return false;
}

bool Debugger::Request(Packet& packet) {
    std::array<u32, 5> args;
    auto data = packet.GetPacketData();
    std::memcpy(args.data(), data.data(), sizeof(args));
    const auto [operation, a, b, c, flags] = args;
    const auto op = static_cast<Op>(operation);
    const auto reply = [&](std::initializer_list<u32> words) {
        const auto size = static_cast<u32>(words.size() * sizeof(u32));
        std::memcpy(data.data(), words.begin(), size);
        packet.SetPacketDataSize(size);
        packet.SendReply();
        return false;
    };
    const auto error = [&] {
        packet.SetPacketDataSize(0);
        packet.SendReply();
        return false;
    };

    if (flags != 0 && op != Op::Watch) {
        return error();
    }
    auto& frames = *system.rpc_frames;
    switch (op) {
    case Op::WatchInfo:
        if (!hit.id) {
            return error();
        }
        return reply({hit.pid, hit.tid, hit.access, hit.address, hit.size,
                      static_cast<u32>(hit.value), static_cast<u32>(hit.value >> 32),
                      hit.thumb, hit.opcode, hit.next_pc});
    case Op::Status:
        return reply({static_cast<u32>(reason), stop_core, stop_pc, stop_id, old_value,
                      new_value, executed, partial, system.GetNumCores()});
    case Op::Step:
        if (a >= system.GetNumCores() || !b || b > 100000) {
            return error();
        }
        Begin();
        step_core = a;
        steps = b;
        frames.target = frames.completed + 60;
        return true;
    case Op::Finish:
        if (partial) {
            Begin();
            SetFinishing(true);
            frames.target = frames.completed + 1;
            return true;
        }
        return reply({static_cast<u32>(frames.completed), static_cast<u32>(frames.completed >> 32)});
    case Op::Registers:
    case Op::SetRegister: {
        if (a >= system.GetNumCores()) {
            return error();
        }
        auto& cpu = system.GetCore(a);
        auto& manager = system.Kernel().GetThreadManager(a);
        auto* thread = manager.GetCurrentThread();
        // At cold boot the main thread is ready but has not been dispatched yet.
        if (!thread && !frames.completed && !partial) {
            for (const auto& candidate : manager.GetThreadList()) {
                if (candidate->status == Kernel::ThreadStatus::Ready) {
                    thread = candidate.get();
                    break;
                }
            }
        }
        const bool ready = thread && thread != manager.GetCurrentThread();
        if (op == Op::SetRegister) {
            if (!thread || b >= 15) {
                return error();
            }
            if (ready) {
                thread->context.cpu_registers[b] = c;
            } else {
                cpu.SetReg(b, c);
            }
            return reply({1});
        }
        const auto process = thread ? thread->owner_process.lock() : nullptr;
        std::array<u32, 20> regs{};
        regs[0] = process ? process->process_id : 0;
        regs[1] = thread ? thread->GetThreadId() : 0;
        regs[2] = ready ? 2 : thread ? 1 : 0;
        for (int i = 0; i < 16; ++i) {
            regs[3 + i] = ready ? thread->context.cpu_registers[i] : cpu.GetReg(i);
        }
        regs[19] = ready ? thread->context.cpsr : cpu.GetCPSR();
        std::memcpy(data.data(), regs.data(), sizeof(regs));
        packet.SetPacketDataSize(sizeof(regs));
        packet.SendReply();
        return false;
    }
    case Op::Break:
    case Op::Watch: {
        const u32 access = op == Op::Watch ? (flags ? flags : Both) : 0;
        Point point{next_id, b, a, op == Op::Watch ? c : 0, access};
        if (points.size() >= 64 || std::ranges::any_of(points, [&](const Point& p) {
                return p.core == a && p.address == b && p.size == point.size &&
                       p.access == point.access;
            })) {
            return error();
        }
        if (op == Op::Break) {
            if (a >= system.GetNumCores() || (b & 1)) {
                return error();
            }
            system.GetCore(a).ClearInstructionCache();
        } else {
#if CITRA_ARCH(x86_64) || CITRA_ARCH(arm64)
            auto process = system.Kernel().GetProcessById(a);
            if (!Settings::values.use_cpu_jit.GetValue() || !process || access > Both ||
                (c != 1 && c != 2 && c != 4) || b % c || b >= 0xFFFFF000 ||
                !system.Memory().IsValidVirtualAddress(*process, b)) {
                return error();
            }
#else
            return error();
#endif
        }
        if (point.size && !HasWatchpoints()) {
            InvalidateWatchCode();
        }
        points.push_back(point);
        return reply({next_id++});
    }
    case Op::Delete:
    case Op::Clear: {
        const bool watched = HasWatchpoints();
        const auto count = std::erase_if(points, [&](const Point& point) {
            if (op == Op::Delete && point.id != a) {
                return false;
            }
            if (!point.size && point.core < system.GetNumCores()) {
                system.GetCore(point.core).ClearInstructionCache();
            }
            if (skip_id == point.id) {
                skip_id = 0;
            }
            return true;
        });
        if (watched && !HasWatchpoints()) {
            InvalidateWatchCode();
        }
        return reply({static_cast<u32>(count)});
    }
    case Op::Points: {
        static_assert(sizeof(Point) == 5 * sizeof(u32));
        const auto count = static_cast<u32>(points.size());
        std::memcpy(data.data(), &count, sizeof(count));
        if (count) {
            std::memcpy(data.data() + sizeof(count), points.data(), count * sizeof(Point));
        }
        packet.SetPacketDataSize(static_cast<u32>(sizeof(count) + count * sizeof(Point)));
        packet.SendReply();
        return false;
    }
    case Op::Read: {
        // Fetch only mapped bytes, including when disassembly ends at a page boundary.
        auto process = system.Kernel().GetProcessById(a);
        if (!process || !c || c > 256 || b > UINT32_MAX - (c - 1)) {
            return error();
        }
        u32 count = 0;
        while (count < c && system.Memory().IsValidVirtualAddress(*process, b + count)) {
            ++count;
        }
        if (count) {
            system.Memory().ReadBlock(*process, b, data.data(), count);
        }
        packet.SetPacketDataSize(count);
        packet.SendReply();
        return false;
    }
    default:
        return error();
    }
}

} // namespace Core::RPC

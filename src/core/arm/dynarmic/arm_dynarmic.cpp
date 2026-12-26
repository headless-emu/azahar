// Copyright 2016-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <csignal>
#include <cstring>
#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/optimization_flags.h>
#include "common/assert.h"
#include "common/microprofile.h"
#include "common/scope_exit.h"
#include "core/arm/dynarmic/arm_dynarmic.h"
#include "core/arm/dynarmic/arm_dynarmic_cp15.h"
#include "core/arm/dynarmic/arm_exclusive_monitor.h"
#include "core/arm/dynarmic/arm_tick_counts.h"
#include "core/arm/exception_handler.h"
#include "core/core.h"
#include "core/core_timing.h"
#ifdef ENABLE_SCRIPTING_SYNC
#include <dynarmic/frontend/A32/a32_ir_emitter.h>
#include <dynarmic/frontend/A32/translate/a32_translate.h>
#include "core/rpc/debugger.h"
#endif
#ifdef ENABLE_GDBSTUB
#include "core/gdbstub/gdbstub.h"
#endif
#include "core/hle/kernel/svc.h"
#include "core/memory.h"

#ifndef SIGILL
constexpr u32 SIGILL = 4;
#endif

#ifndef SIGTRAP
constexpr u32 SIGTRAP = 5;
#endif

namespace Core {

class DynarmicUserCallbacks final : public Dynarmic::A32::UserCallbacks {
public:
    explicit DynarmicUserCallbacks(ARM_Dynarmic& parent)
        : parent(parent), svc_context(parent.system), memory(parent.memory) {}
    ~DynarmicUserCallbacks() = default;

#ifdef ENABLE_SCRIPTING_SYNC
    // Instruction fetches use MemoryReadCode. Debugger and HLE reads bypass this object.
    RPC::Debugger* watcher = nullptr;
    // Only scan IR emitted since the previous instruction boundary. The
    // translator appends to the block until it encounters a data transfer.
    struct WatchTranslation {
        const Dynarmic::IR::Inst* last_checked = nullptr;

        bool HasTransfer(const Dynarmic::IR::Block& block) {
            for (auto it = block.rbegin(); it != block.rend() && &*it != last_checked; ++it) {
                if (it->IsMemoryReadOrWrite()) {
                    return true;
                }
            }
            last_checked = block.empty() ? nullptr : &block.back();
            return false;
        }
    };
    WatchTranslation* translating_watch = nullptr;
    Dynarmic::A32::TranslationOptions watch_options{};

    void TranslateWatchedBlock(Dynarmic::A32::IREmitter& ir) {
        namespace A32 = Dynarmic::A32;
        namespace IR = Dynarmic::IR;
        // Translate once with the normal decoder. The nested pre-read hook below
        // ends the block after the first instruction containing a data transfer.
        // This also lets us handle instructions that supply their own terminal.
        WatchTranslation translation;
        translating_watch = &translation;
        SCOPE_EXIT({ translating_watch = nullptr; });
        ir.block = A32::Translate(ir.current_location, this, watch_options);
        ir.current_location = A32::LocationDescriptor{ir.block.EndLocation()};
        const auto transfer = std::find_if(ir.block.begin(), ir.block.end(), [](const auto& inst) {
            return inst.IsMemoryReadOrWrite();
        });
        if (transfer == ir.block.end()) {
            return;
        }

        // Dynarmic embeds the source location in each memory IR operation. Materialize
        // that PC before the first transfer so even a load into PC reports its origin.
        const A32::LocationDescriptor source{IR::LocationDescriptor{transfer->GetArg(0).GetU64()}};
        ir.SetInsertionPointBefore(transfer);
        ir.BranchWritePC(ir.Imm32(source.PC()));
        ir.SetInsertionPointBefore(ir.block.end());

        auto terminal = ir.block.GetTerminal();
        if (boost::get<IR::Term::LinkBlock>(&terminal) ||
            boost::get<IR::Term::LinkBlockFast>(&terminal)) {
            // A halt bypasses the usual block link. Commit its fall-through PC and
            // Thumb IT state explicitly. Dynamic branches already wrote their target.
            ir.UpdateUpperLocationDescriptor();
            ir.BranchWritePC(ir.Imm32(ir.current_location.PC()));
        }
        ir.block.ReplaceTerminal(IR::Term::CheckHalt{std::move(terminal)});
    }

    void StopWatching() {
        if (watcher) {
            watcher->SetWatchPages(false);
            watcher = nullptr;
        }
    }

    bool PreCodeReadHook(bool thumb, VAddr pc, Dynarmic::A32::IREmitter& ir) override {
        const auto& frames = parent.system.rpc_frames;
        if (!frames || !frames->debugger || ir.current_location.SingleStepping()) {
            return true;
        }
        if (translating_watch) {
            if (translating_watch->HasTransfer(ir.block)) {
                ir.SetTerm(Dynarmic::IR::Term::LinkBlock{ir.current_location});
                return false;
            }
        } else if (frames->debugger->HasWatchpoints()) {
            TranslateWatchedBlock(ir);
            return false;
        }
        if (!frames->debugger->HasBreakpoint(parent.GetID(), pc)) {
            return true;
        }
        // End the translated block before the instruction, without patching guest memory.
        // Single-step translations still contain the real instruction for resume.
        ir.UpdateUpperLocationDescriptor();
        ir.BranchWritePC(ir.Imm32(pc));
        ir.ExceptionRaised(Dynarmic::A32::Exception::Breakpoint);
        ir.SetTerm(Dynarmic::IR::Term::CheckHalt{Dynarmic::IR::Term::ReturnToDispatch{}});
        ir.current_location = ir.current_location.AdvancePC(thumb ? 2 : 4);
        return false;
    }
#endif

    std::optional<std::uint32_t> MemoryReadCode(VAddr vaddr) override {
        return memory.Read32OrNullopt(vaddr);
    }

    template <typename T>
    T ReadData(VAddr addr, T value) {
#ifdef ENABLE_SCRIPTING_SYNC
        if (watcher) {
            watcher->OnAccess(RPC::Debugger::Read, addr, sizeof(T), value);
        }
#endif
        return value;
    }

    template <typename T>
    void BeforeWrite(VAddr addr, T value) {
#ifdef ENABLE_SCRIPTING_SYNC
        if (watcher) {
            watcher->OnAccess(RPC::Debugger::Write, addr, sizeof(T), value);
        }
#endif
    }

    template <typename T>
    bool ExclusiveResult(VAddr addr, T value, T expected, bool success) {
#ifdef ENABLE_SCRIPTING_SYNC
        if (success && watcher) {
            watcher->OnAccess(RPC::Debugger::Write, addr, sizeof(T), value,
                              expected, true);
        }
#endif
        return success;
    }

    std::uint8_t MemoryRead8(VAddr vaddr) override {
        return ReadData(vaddr, memory.Read8(vaddr));
    }
    std::uint16_t MemoryRead16(VAddr vaddr) override {
        return ReadData(vaddr, memory.Read16(vaddr));
    }
    std::uint32_t MemoryRead32(VAddr vaddr) override {
        return ReadData(vaddr, memory.Read32(vaddr));
    }
    std::uint64_t MemoryRead64(VAddr vaddr) override {
        return ReadData(vaddr, memory.Read64(vaddr));
    }

    void MemoryWrite8(VAddr vaddr, std::uint8_t value) override {
        BeforeWrite(vaddr, value);
        memory.Write8(vaddr, value);
    }
    void MemoryWrite16(VAddr vaddr, std::uint16_t value) override {
        BeforeWrite(vaddr, value);
        memory.Write16(vaddr, value);
    }
    void MemoryWrite32(VAddr vaddr, std::uint32_t value) override {
        BeforeWrite(vaddr, value);
        memory.Write32(vaddr, value);
    }
    void MemoryWrite64(VAddr vaddr, std::uint64_t value) override {
        BeforeWrite(vaddr, value);
        memory.Write64(vaddr, value);
    }

    bool MemoryWriteExclusive8(u32 vaddr, u8 value, u8 expected) override {
        return ExclusiveResult(vaddr, value, expected,
                               memory.WriteExclusive8(vaddr, value, expected));
    }
    bool MemoryWriteExclusive16(u32 vaddr, u16 value, u16 expected) override {
        return ExclusiveResult(vaddr, value, expected,
                               memory.WriteExclusive16(vaddr, value, expected));
    }
    bool MemoryWriteExclusive32(u32 vaddr, u32 value, u32 expected) override {
        return ExclusiveResult(vaddr, value, expected,
                               memory.WriteExclusive32(vaddr, value, expected));
    }
    bool MemoryWriteExclusive64(u32 vaddr, u64 value, u64 expected) override {
        return ExclusiveResult(vaddr, value, expected,
                               memory.WriteExclusive64(vaddr, value, expected));
    }

    void InterpreterFallback(VAddr pc, std::size_t num_instructions) override {
        // Should never happen.
        UNREACHABLE_MSG("InterpeterFallback reached with pc = 0x{:08x}, code = 0x{:08x}, num = {}",
                        pc, MemoryReadCode(pc).value(), num_instructions);
    }

    void CallSVC(std::uint32_t swi) override {
#ifdef ENABLE_SCRIPTING_SYNC
        // A service can remap memory or switch processes. Return to the scheduler
        // before executing more guest code so the right watch pages are rearmed.
        if (watcher) {
            StopWatching();
            parent.PrepareReschedule();
        }
#endif
        svc_context.CallSVC(swi);
    }

    void ExceptionRaised(VAddr pc, Dynarmic::A32::Exception exception) override {
        switch (exception) {
        case Dynarmic::A32::Exception::UndefinedInstruction:
        case Dynarmic::A32::Exception::UnpredictableInstruction:
        case Dynarmic::A32::Exception::DecodeError:
        case Dynarmic::A32::Exception::NoExecuteFault:
            break;
        case Dynarmic::A32::Exception::Breakpoint:
#ifdef ENABLE_SCRIPTING_SYNC
            if (const auto& frames = parent.system.rpc_frames;
                frames && frames->debugger && frames->debugger->HasBreakpoint(parent.GetID(), pc)) {
                parent.SetPC(pc);
                parent.PrepareReschedule();
                return;
            }
#endif
#ifdef ENABLE_GDBSTUB
            if (GDBStub::IsConnected()) {
                parent.SetPC(pc);
                parent.ServeBreak(SIGTRAP);
                return;
            }
#endif
            break;
        case Dynarmic::A32::Exception::SendEvent:
        case Dynarmic::A32::Exception::SendEventLocal:
        case Dynarmic::A32::Exception::WaitForInterrupt:
        case Dynarmic::A32::Exception::WaitForEvent:
        case Dynarmic::A32::Exception::Yield:
        case Dynarmic::A32::Exception::PreloadData:
        case Dynarmic::A32::Exception::PreloadDataWithIntentToWrite:
        case Dynarmic::A32::Exception::PreloadInstruction:
            return;
        }

        static constexpr auto ExceptionToString = [](Dynarmic::A32::Exception e) -> std::string {
            switch (e) {
            case Dynarmic::A32::Exception::UndefinedInstruction:
                return "UndefinedInstruction";
            case Dynarmic::A32::Exception::UnpredictableInstruction:
                return "UnpredictableInstruction";
            case Dynarmic::A32::Exception::DecodeError:
                return "DecodeError";
            case Dynarmic::A32::Exception::NoExecuteFault:
                return "NoExecuteFault";
            case Dynarmic::A32::Exception::Breakpoint:
                return "Breakpoint";
            default:
                return fmt::format("Unknown({})", e);
            }
        };

        parent.SetPC(pc);
#ifdef ENABLE_GDBSTUB
        if (GDBStub::IsConnected()) {
            parent.ServeBreak(SIGILL);
        } else
#endif
        {
            Core::ExceptionType exc_type;
            switch (exception) {
            case Dynarmic::A32::Exception::UndefinedInstruction:
            case Dynarmic::A32::Exception::UnpredictableInstruction:
            case Dynarmic::A32::Exception::DecodeError:
            case Dynarmic::A32::Exception::NoExecuteFault:
                exc_type = Core::ExceptionType::UndefinedInstruction;
                break;
            case Dynarmic::A32::Exception::Breakpoint:
                exc_type = Core::ExceptionType::Break;
                break;
            default:
                exc_type = Core::ExceptionType::UndefinedInstruction;
                break;
            }
            Core::LogException(parent.system, exc_type);
        }
    }

    void AddTicks(std::uint64_t ticks) override {
        parent.GetTimer().AddTicks(ticks);
    }
    std::uint64_t GetTicksRemaining() override {
        s64 ticks = parent.GetTimer().GetDowncount();
        return static_cast<u64>(ticks <= 0 ? 0 : ticks);
    }
    std::uint64_t GetTicksForCode(bool is_thumb, VAddr, std::uint32_t instruction) override {
        return Core::TicksForInstruction(is_thumb, instruction);
    }

    ARM_Dynarmic& parent;
    Kernel::SVCContext svc_context;
    Memory::MemorySystem& memory;
};

ARM_Dynarmic::ARM_Dynarmic(Core::System& system_, Memory::MemorySystem& memory_, u32 core_id_,
                           std::shared_ptr<Core::Timing::Timer> timer_,
                           Core::ExclusiveMonitor& exclusive_monitor_)
    : ARM_Interface(core_id_, timer_), system(system_), memory(memory_),
      cb(std::make_unique<DynarmicUserCallbacks>(*this)),
      exclusive_monitor{dynamic_cast<Core::DynarmicExclusiveMonitor&>(exclusive_monitor_)} {
    SetPageTable(memory.GetCurrentPageTable());
}

ARM_Dynarmic::~ARM_Dynarmic() = default;

MICROPROFILE_DEFINE(ARM_Jit, "ARM JIT", "ARM JIT", MP_RGB(255, 64, 64));

void ARM_Dynarmic::Run() {
    ASSERT(memory.GetCurrentPageTable() == current_page_table);
    MICROPROFILE_SCOPE(ARM_Jit);
    if (break_flag) [[unlikely]] {
        return;
    }

    jit->Run();
}

#ifdef ENABLE_SCRIPTING_SYNC
void ARM_Dynarmic::RunWatched(RPC::Debugger& debugger, bool single) {
    debugger.SetWatchPages(true);
    cb->watcher = &debugger;
    SCOPE_EXIT({ cb->StopWatching(); });
    if (single) {
        Step();
    } else {
        Run();
    }
}
#endif

void ARM_Dynarmic::Step() {
    if (break_flag) [[unlikely]] {
        return;
    }

    jit->Step();
}

void ARM_Dynarmic::SetPC(u32 pc) {
    jit->Regs()[15] = pc;
}

u32 ARM_Dynarmic::GetPC() const {
    return jit->Regs()[15];
}

u32 ARM_Dynarmic::GetReg(int index) const {
    return jit->Regs()[index];
}

void ARM_Dynarmic::SetReg(int index, u32 value) {
    jit->Regs()[index] = value;
}

u32 ARM_Dynarmic::GetVFPReg(int index) const {
    return jit->ExtRegs()[index];
}

void ARM_Dynarmic::SetVFPReg(int index, u32 value) {
    jit->ExtRegs()[index] = value;
}

u32 ARM_Dynarmic::GetVFPSystemReg(VFPSystemRegister reg) const {
    switch (reg) {
    case VFP_FPSCR:
        return jit->Fpscr();
    case VFP_FPEXC:
        return fpexc;
    default:
        UNREACHABLE_MSG("Unknown VFP system register: {}", reg);
    }

    return UINT_MAX;
}

void ARM_Dynarmic::SetVFPSystemReg(VFPSystemRegister reg, u32 value) {
    switch (reg) {
    case VFP_FPSCR:
        jit->SetFpscr(value);
        return;
    case VFP_FPEXC:
        fpexc = value;
        return;
    default:
        UNREACHABLE_MSG("Unknown VFP system register: {}", reg);
    }
}

u32 ARM_Dynarmic::GetCPSR() const {
    return jit->Cpsr();
}

void ARM_Dynarmic::SetCPSR(u32 cpsr) {
    jit->SetCpsr(cpsr);
}

u32 ARM_Dynarmic::GetCP15Register(CP15Register reg) const {
    switch (reg) {
    case CP15_THREAD_UPRW:
        return cp15_state.cp15_thread_uprw;
    case CP15_THREAD_URO:
        return cp15_state.cp15_thread_uro;
    default:
        UNREACHABLE_MSG("Unknown CP15 register: {}", reg);
    }

    return 0;
}

void ARM_Dynarmic::SetCP15Register(CP15Register reg, u32 value) {
    switch (reg) {
    case CP15_THREAD_UPRW:
        cp15_state.cp15_thread_uprw = value;
        return;
    case CP15_THREAD_URO:
        cp15_state.cp15_thread_uro = value;
        return;
    default:
        UNREACHABLE_MSG("Unknown CP15 register: {}", reg);
    }
}

void ARM_Dynarmic::SaveContext(ThreadContext& ctx) {
    ctx.cpu_registers = jit->Regs();
    ctx.cpsr = jit->Cpsr();
    ctx.fpu_registers = jit->ExtRegs();
    ctx.fpscr = jit->Fpscr();
    ctx.fpexc = fpexc;
}

void ARM_Dynarmic::LoadContext(const ThreadContext& ctx) {
    jit->Regs() = ctx.cpu_registers;
    jit->SetCpsr(ctx.cpsr);
    jit->ExtRegs() = ctx.fpu_registers;
    jit->SetFpscr(ctx.fpscr);
    fpexc = ctx.fpexc;
}

void ARM_Dynarmic::PrepareReschedule() {
    if (jit->IsExecuting()) {
        jit->HaltExecution();
    }
}

void ARM_Dynarmic::ClearInstructionCache() {
    for (const auto& j : jits) {
        j.second->ClearCache();
    }
}

void ARM_Dynarmic::InvalidateCacheRange(u32 start_address, std::size_t length) {
    jit->InvalidateCacheRange(start_address, length);
}

void ARM_Dynarmic::ClearExclusiveState() {
    jit->ClearExclusiveState();
}

std::shared_ptr<Memory::PageTable> ARM_Dynarmic::GetPageTable() const {
    return current_page_table;
}

void ARM_Dynarmic::SetPageTable(const std::shared_ptr<Memory::PageTable>& page_table) {
    if (jit && page_table == current_page_table) {
        return;
    }
    current_page_table = page_table;
    ThreadContext ctx{};
    if (jit) {
        SaveContext(ctx);
    }

    auto iter = jits.find(current_page_table);
    if (iter != jits.end()) {
        jit = iter->second.get();
        LoadContext(ctx);
        return;
    }

    auto new_jit = MakeJit();
    jit = new_jit.get();
    LoadContext(ctx);
    jits.emplace(current_page_table, std::move(new_jit));
}

void ARM_Dynarmic::ServeBreak([[maybe_unused]] int signal) {
#ifdef ENABLE_GDBSTUB
    GDBStub::Break(signal);
#endif
}

std::unique_ptr<Dynarmic::A32::Jit> ARM_Dynarmic::MakeJit() {
    Dynarmic::A32::UserConfig config;
    config.callbacks = cb.get();
    if (current_page_table) {
        config.page_table = &current_page_table->GetPointerArray();
    }
#ifdef ENABLE_SCRIPTING_SYNC
    if (system.rpc_frames) {
        // A load starting on the preceding page can overlap a watched page.
        config.detect_misaligned_access_via_page_table = 16 | 32 | 64;
        config.only_detect_misalignment_via_page_table_on_page_boundary = true;
    }
#endif
    config.coprocessors[15] = std::make_shared<DynarmicCP15>(cp15_state);
    config.define_unpredictable_behaviour = true;
#ifdef ENABLE_SCRIPTING_SYNC
    cb->watch_options = {config.arch_version, config.define_unpredictable_behaviour,
                         config.hook_hint_instructions};
#endif

    // Multi-process state
    config.processor_id = GetID();
    config.global_monitor = &exclusive_monitor.monitor;

    return std::make_unique<Dynarmic::A32::Jit>(config);
}

} // namespace Core

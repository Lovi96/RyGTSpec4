// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <atomic>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif
#if defined(__linux__)
#include <sys/ucontext.h>
#endif
#include <boost/container/flat_map.hpp>
#include <queue>
#include <xbyak/xbyak.h>
#include <xbyak/xbyak_util.h>
#include "common/arch.h"
#include "common/decoder.h"
#include "common/io_file.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/signal_context.h"
#include "core/emulator_settings.h"
#include "core/signals.h"
#include "shader_recompiler/info.h"
#ifndef NDEBUG
#include "shader_recompiler/srt_arena_trace.h"
#endif
#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/ir/opcodes.h"
#include "shader_recompiler/ir/passes/descriptor_guards.h"
#include "shader_recompiler/ir/passes/srt.h"
#include "shader_recompiler/ir/passes/srt_walker_storage.h"
#include "shader_recompiler/ir/program.h"
#include "shader_recompiler/ir/reg.h"
#include "shader_recompiler/ir/srt_gvn_table.h"
#include "shader_recompiler/ir/value.h"

#ifdef ARCH_X86_64

using namespace Xbyak::util;

// FIX-SGT-094: the walker storage's limit. It was a fixed 256 MiB, which GT7's walkers filled
// once its 510 cars were loaded in one session (every stored permutation of a program publishes
// its walker when the program is first looked up; a full store holds ~430 MiB of them). How much
// a session needs comes from the game, not this PC: the 510-car tour and a race peaked at 256 to
// 288 MiB, and a session at the limit skips the draws of every new shader it meets (094b, 11-21:
// most of a race's draws). So the limit is 1/32 of the RAM, never under 512 MiB nor
// over 1 GiB (32 GB and more). Segments are only made as walkers need them, so the floor costs a
// smaller PC nothing until a session needs it. SHADGT_SRT_STORAGE_MB=<MiB> sets it (256: the
// old size).
static std::size_t SrtStorageLimit() {
    constexpr std::size_t MiB = std::size_t{1} << 20;
    if (const char* env = std::getenv("SHADGT_SRT_STORAGE_MB"); env && *env) {
        if (const auto mib = std::strtoull(env, nullptr, 10); mib != 0) {
            return static_cast<std::size_t>(std::min<unsigned long long>(mib, 4095)) * MiB;
        }
    }
    unsigned long long ram = 0;
#ifdef _WIN32
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    if (GlobalMemoryStatusEx(&memory)) ram = memory.ullTotalPhys;
#else
    if (const long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGESIZE); pages > 0 && page > 0)
        ram = static_cast<unsigned long long>(pages) * static_cast<unsigned long long>(page);
#endif
    return static_cast<std::size_t>(std::clamp<unsigned long long>(ram / 32, 512 * MiB, 1024 * MiB));
}

// Intentionally process-lifetime: the signal handler may inspect the segment table at any time.
static auto* const g_srt_storage = new Shader::SrtWalkerStorage<>{SrtStorageLimit()};
static std::once_flag g_srt_handler_once;

// FIX-SGT-094 (every build): how full the walker storage is, each time its made segments pass
// another 32 MiB (the session's peak to within 32 MiB, at most 32 lines up to 1 GiB), and at its
// 1st, 2nd, 4th, 8th... refused walker.
static void ReportSrtStorage(const char* what) noexcept {
    try {
        const auto s = g_srt_storage->Stats();
        LOG_WARNING(Render_Recompiler,
                    "FIX-SGT-094: SRT walker storage {}: {} MiB made of {} MiB (limit), {} MiB live "
                    "(peak {} MiB), {} walkers published, {} released, {} refused",
                    what, s.reserved >> 20, s.limit >> 20, s.live >> 20, s.high_water >> 20,
                    s.allocations, s.releases, s.failures);
    } catch (...) {
        // A report must never replace a translation's own result.
    }
}
static std::shared_ptr<Shader::SrtWalkerStorage<>::WalkerLease> PublishWalker(const u8* code,
                                                                               size_t size) {
    constexpr size_t ReportStep = 32_MB;
    static std::atomic<size_t> next_report{ReportStep};
    try {
        auto lease = g_srt_storage->Publish(code, size);
        if (auto next = next_report.load(std::memory_order_relaxed);
            g_srt_storage->Reserved() >= next &&
            next_report.compare_exchange_strong(
                next, (g_srt_storage->Reserved() / ReportStep + 1) * ReportStep,
                std::memory_order_relaxed)) {
            ReportSrtStorage("grows");
        }
        return lease;
    } catch (const Shader::SrtStorageFull& full) {
        static std::atomic<u64> refused{};
        if (const auto n = ++refused; std::has_single_bit(n)) {
            LOG_WARNING(Render_Recompiler, "FIX-SGT-094: a walker of {} bytes does not fit ({} refused)",
                        full.bytes, n);
            ReportSrtStorage("is full");
        }
        throw;
    }
}

namespace Shader {
bool SrtWalkerMayFit(size_t bytes) {
    return g_srt_storage->MayFit(bytes);
}
bool SrtWalkerStorageAtWall() {
    return g_srt_storage->AtWall();
}
static std::atomic<u32> g_srt_patches{};
u32 SrtWalkerPatches() {
    return g_srt_patches.load(std::memory_order_relaxed);
}
} // namespace Shader
#ifndef NDEBUG
namespace Shader::SrtArenaTrace {
void Report(std::uint64_t used, const char* reason) noexcept {
    try {
    if (!Enabled()) return;
    const auto& c = counters;
    const auto produced = c.generated.load() + c.partial.load();
    std::uint64_t attributed = 0;
    for (unsigned i = 0; i < unsigned(Origin::Count); ++i)
        attributed += c.success_bytes[i].load() + c.failure_bytes[i].load();
    const auto inflight = produced > attributed ? produced - attributed : 0;
    const auto storage = g_srt_storage->Stats();
    LOG_WARNING(Render_Recompiler,
        "SRT-TRACE {} snapshot=approx-active-unfinished emitted={} arena_reserved_bytes={} arena_live_bytes={} arena_free_bytes={} arena_peak_live_bytes={} arena_reclaimed_bytes={} arena_allocations={} arena_releases={} gen={}/{} partial={}/{} "
        "cache_requests={}/{} hits={}/{} misses/cache_emitted={}/{} cache_partial={} "
        "zero_key={} mismatches={} frontend_inflight_bytes={} "
        "frontend_success(count/bytes) other={}/{} speculative={}/{} required={}/{} sync={}/{} flags={}/{} rebuild={}/{} "
        "frontend_failure(count/bytes) other={}/{} speculative={}/{} required={}/{} sync={}/{} flags={}/{} rebuild={}/{}",
        reason, used, storage.reserved, storage.live, storage.reserved - storage.live, storage.high_water, storage.reclaimed, storage.allocations, storage.releases, c.generated.load(), c.generated_count.load(), c.partial.load(), c.partial_count.load(),
        c.cache_requests.load(), c.cache_bytes.load(), c.cache_hits.load(), c.cache_avoided.load(),
        c.cache_misses.load(), c.cache_allocated.load(), c.cache_partial.load(), c.zero_key.load(), c.mismatch.load(), inflight,
        c.success[0].load(), c.success_bytes[0].load(), c.success[1].load(), c.success_bytes[1].load(),
        c.success[2].load(), c.success_bytes[2].load(), c.success[3].load(), c.success_bytes[3].load(), c.success[4].load(), c.success_bytes[4].load(), c.success[5].load(), c.success_bytes[5].load(),
        c.failure[0].load(), c.failure_bytes[0].load(), c.failure[1].load(), c.failure_bytes[1].load(),
        c.failure[2].load(), c.failure_bytes[2].load(), c.failure[3].load(), c.failure_bytes[3].load(), c.failure[4].load(), c.failure_bytes[4].load(), c.failure[5].load(), c.failure_bytes[5].load());
    } catch (...) {
        // Diagnostics must never replace a rendering or code-generation failure.
    }
}
void Progress(bool exception = false) noexcept {
    if (!Enabled()) return;
    static std::atomic<bool> started{};
    const auto used = counters.generated.load() + counters.partial.load() + counters.cache_allocated.load();
    if (!started.exchange(true)) Report(used, "start");
    static std::atomic<size_t> next_checkpoint{1_MB};
    if (exception) Report(used, "emission-exception");
    auto next = next_checkpoint.load();
    if (used >= next && next_checkpoint.compare_exchange_strong(next, (used / 1_MB + 1) * 1_MB))
        Report(used, "checkpoint");
}
class AllocationScope {
public:
    explicit AllocationScope(Xbyak::CodeGenerator& code) : active(Enabled()), code(code) { if (active) Progress(); }
    AllocationScope(const AllocationScope&) = delete;
    AllocationScope& operator=(const AllocationScope&) = delete;
    ~AllocationScope() noexcept { if (active && !finished) Finish(false); }
    void Finish(bool success) noexcept {
        if (!active || finished) return;
        finished = true;
        const auto bytes = code.getSize();
        generated_bytes += bytes;
        if (success) { ++counters.generated_count; counters.generated += bytes; }
        else { ++counters.partial_count; counters.partial += bytes; }
        Progress(!success);
    }
private:
    bool active, finished{};
    Xbyak::CodeGenerator& code;
};
}
#endif
namespace {
static bool SrtWalkerSignalHandler(void* context, void* fault_address);
}

static void EnsureSrtWalkerSignalHandler() {
    std::call_once(g_srt_handler_once, [] {
        Core::Signals::Instance()->RegisterAccessViolationHandler(SrtWalkerSignalHandler, 1);
    });
}

namespace Shader {

WalkerCode RegisterWalkerCode(const u8* ptr, size_t size, u64 key) {
#ifndef NDEBUG
    const bool trace = SrtArenaTrace::Enabled();
    if (trace) { ++SrtArenaTrace::counters.cache_requests; SrtArenaTrace::counters.cache_bytes += size; if (!key) ++SrtArenaTrace::counters.zero_key; SrtArenaTrace::Progress(); }
#else
    (void)key;
#endif
    EnsureSrtWalkerSignalHandler();
    auto owner = PublishWalker(ptr, size);
#ifndef NDEBUG
    if (trace) { ++SrtArenaTrace::counters.cache_misses; SrtArenaTrace::counters.cache_allocated += size; SrtArenaTrace::Progress(); }
#endif
    return {reinterpret_cast<PFN_SrtWalker>(const_cast<u8*>(owner->Code())), std::move(owner)};
}

} // namespace Shader

namespace {

static void DumpSrtProgram(const Shader::Info& info, const u8* code, size_t codesize) {
    using namespace Common::FS;

    const auto dump_dir = GetUserPath(PathType::ShaderDir) / "dumps";
    if (!std::filesystem::exists(dump_dir)) {
        std::filesystem::create_directories(dump_dir);
    }
    const auto filename = fmt::format("{}_{:#018x}.srtprogram.txt", info.hw_stage, info.pgm_hash);
    const auto file = IOFile{dump_dir / filename, FileAccessMode::Create, FileType::TextFile};

    u64 address = reinterpret_cast<u64>(code);
    u64 code_end = address + codesize;
    ZydisDecodedInstruction instruction;
    ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
    ZyanStatus status = ZYAN_STATUS_SUCCESS;
    while (address < code_end && ZYAN_SUCCESS(Common::Decoder::Instance()->decodeInstruction(
                                     instruction, operands, reinterpret_cast<void*>(address)))) {
        std::string s =
            Common::Decoder::Instance()->disassembleInst(instruction, operands, address);
        s += "\n";
        file.WriteString(s);
        address += instruction.length;
    }
}

// FIX-GT7-323: the load reads zero this time only: the register is cleared and the thread goes on after it.
// False where the context cannot be changed here.
static bool SkipFaultedLoad(void* context, bool pointer, size_t length) {
#if defined(_WIN32)
    auto* const record = static_cast<EXCEPTION_POINTERS*>(context)->ContextRecord;
    (pointer ? record->Rdi : record->R10) = 0;
    record->Rip += length;
    return true;
#elif defined(__linux__) && defined(ARCH_X86_64)
    auto* const registers = static_cast<ucontext_t*>(context)->uc_mcontext.gregs;
    registers[pointer ? REG_RDI : REG_R10] = 0;
    registers[REG_RIP] += static_cast<greg_t>(length);
    return true;
#else
    return false;
#endif
}

static bool SrtWalkerSignalHandler(void* context, void* fault_address) {
    // Only handle if the fault address is within the SRT code range
    const void* code = Common::GetRip(context);
    const auto available = g_srt_storage->Available(code);
    if (!available) {
        return false; // Not in SRT code range
    }

    // FEAT-SGT-096: several recorders run a walker at once. One patches at a time, and a thread that faulted
    // on an instruction another has patched meanwhile runs it again as it is now.
    static std::atomic_flag patching = ATOMIC_FLAG_INIT;
    while (patching.test_and_set(std::memory_order_acquire)) std::this_thread::yield();
    struct Done {
        ~Done() {
            patching.clear(std::memory_order_release);
        }
    } done;

    // Patch instruction to zero register
    ZydisDecodedInstruction instruction;
    ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
    ZyanStatus status = Common::Decoder::Instance()->decodeInstruction(instruction, operands,
                                                                       const_cast<void*>(code), std::min<size_t>(15, available));

    if (!ZYAN_SUCCESS(status) || instruction.length < 3 || instruction.length > available)
        return false;

    if (instruction.mnemonic == ZYDIS_MNEMONIC_XOR) {
        return true; // patched below by another thread
    }

    ASSERT(ZYAN_SUCCESS(status) && instruction.mnemonic == ZYDIS_MNEMONIC_MOV &&
           operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
           operands[1].type == ZYDIS_OPERAND_TYPE_MEMORY);

    // FIX-GT7-323: a draw that leaves a texture unused may hold any pointer for it, and one that led to unmapped
    // memory turned the load into a zero for good: every later draw with the shader lost that texture, and
    // since the walker's code is stored with the translation, later sessions could lose it too. Only this
    // load reads zero now. SHADGT_SRT_FAULT_PATCH=1: patched for good, as before.
    static const bool patch_for_good = [] {
        const char* env = std::getenv("SHADGT_SRT_FAULT_PATCH");
        return env && env[0] == '1';
    }();
    const auto target = operands[0].reg.value;
    if (!patch_for_good && (target == ZYDIS_REGISTER_RDI || target == ZYDIS_REGISTER_R10D) &&
        SkipFaultedLoad(context, target == ZYDIS_REGISTER_RDI, instruction.length)) {
        static std::atomic<u64> skipped{};
        if (const u64 n = ++skipped; n <= 32 || std::has_single_bit(n)) {
            LOG_WARNING(Render_Recompiler,
                        "FIX-GT7-323: a load of the SRT walker at {} reads zero this once, fault address {} "
                        "({} so far)",
                        code, fault_address, n);
        }
        return true;
    }

    const size_t len = instruction.length;
    const size_t patch_size = 3;
    std::array<u8, 16> code_patch{};

    // We can only encounter rdi or r10d as the first operand in a
    // fault memory access for SRT walker.
    switch (operands[0].reg.value) {
    case ZYDIS_REGISTER_RDI:
        // mov rdi, [rdi + (off_dw << 2)] -> xor rdi, rdi
        code_patch[0] = 0x48;
        code_patch[1] = 0x31;
        code_patch[2] = 0xFF;
        break;
    case ZYDIS_REGISTER_R10D:
        // mov r10d, [rdi + (off_dw << 2)] -> xor r10d, r10d
        code_patch[0] = 0x45;
        code_patch[1] = 0x31;
        code_patch[2] = 0xD2;
        break;
    default:
        UNREACHABLE_MSG("Unsupported register for SRT walker patch");
        return false;
    }

    // Fill nops
    std::memset(code_patch.data() + patch_size, 0x90, len - patch_size);
    // In one store where it fits (these are 7 bytes long): another thread may be running it.
    void* const at = const_cast<void*>(code);
    if (len <= sizeof(u64) && available >= sizeof(u64)) {
        u64 whole;
        std::memcpy(&whole, at, sizeof(whole));
        std::memcpy(&whole, code_patch.data(), len);
        *static_cast<volatile u64*>(at) = whole;
    } else {
        std::memcpy(at, code_patch.data(), len);
    }
    Shader::g_srt_patches.fetch_add(1, std::memory_order_relaxed); // PERF-SGT-484

    LOG_WARNING(Render_Recompiler, "Patched SRT walker at {}, fault address {}", code,
                fault_address);

    return true;
}

using namespace Shader;

struct PassInfo {
    struct PointerListCompare {
        bool operator()(const IR::Value& a, const IR::Value& b) const {
            // Keep order with the following criteria:
            // 1. If immediate, sort by immediate value
            // 2. If not immediate, sort by instruction order
            // 3. Immediates come first, then instructions
            if (a.IsImmediate() && b.IsImmediate()) {
                return a.U32() < b.U32();
            } else if (!a.IsImmediate() && !b.IsImmediate()) {
                auto a_inst = a.Inst();
                auto b_inst = b.Inst();
                if (a_inst == b_inst) {
                    return false;
                }
                auto a_block = a_inst->GetParent();
                auto b_block = b_inst->GetParent();
                if (a_block != b_block) {
                    return a_block < b_block; // Sort by block address
                }

                auto it = a_block->Instructions().iterator_to(*a_inst);
                auto end = a_block->Instructions().end();
                for (; it != end; ++it) {
                    if (&*it == b_inst) {
                        return true;
                    }
                }
                return false;
            } else {
                return a.IsImmediate(); // Immediates come first
            }
        }
    };

    // map offset to inst
    using PtrUserList =
        boost::container::flat_map<IR::Value, Shader::IR::Inst*, PointerListCompare>;

    Optimization::SrtGvnTable gvn_table;
    // keys are GetUserData, ReadConst or ReadConstBuffer instructions that are used as pointers
    std::unordered_map<IR::Inst*, PtrUserList> pointer_uses;
    // GetUserData instructions corresponding to sgpr_base of SRT roots
    boost::container::small_flat_map<IR::ScalarReg, IR::Inst*, 1> srt_roots;

    // pick a single inst for a given value number
    std::unordered_map<u32, IR::Inst*> vn_to_inst;

    // Bumped during codegen to assign offsets to readconsts
    u16 dst_off_dw;

    PtrUserList* GetUsesAsPointer(IR::Inst* inst) {
        auto it = pointer_uses.find(inst);
        if (it != pointer_uses.end()) {
            return &it->second;
        }
        return nullptr;
    }

    // Return a single instruction that this instruction is identical to, according
    // to value number
    // The "original" is arbitrary. Here it's the first instruction found for a given value number
    IR::Inst* DeduplicateInstruction(IR::Inst* inst) {
        auto it = vn_to_inst.try_emplace(gvn_table.GetValueNumber(inst), inst);
        return it.first->second;
    }
};
} // namespace

namespace Shader::Optimization {

namespace {

static inline u16 GetFlatbufOffset(const IR::Inst* inst) {
    if (inst->GetOpcode() == IR::Opcode::ReadConstBuffer) {
        auto inst_info = inst->Flags<IR::BufferInstInfo>();
        return inst_info.flatbuf_off_dw;
    }
    if (inst->GetOpcode() == IR::Opcode::ReadConst) {
        return inst->Flags<u16>();
    }
    UNREACHABLE_MSG("Instruction not supported");
}

static inline void SetFlatbufOffset(IR::Inst* inst, u16 offset) {
    if (inst->GetOpcode() == IR::Opcode::ReadConstBuffer) {
        auto inst_info = inst->Flags<IR::BufferInstInfo>();
        inst_info.flatbuf_off_dw.Assign(offset);
        inst->SetFlags(inst_info);
        return;
    }
    if (inst->GetOpcode() == IR::Opcode::ReadConst) {
        inst->SetFlags(offset);
        return;
    }
    UNREACHABLE_MSG("Instruction not supported");
}

static bool ComputeOffset(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg, PassInfo& pass_info,
                          const IR::Value& off_dw);

#define ABORT_ON_FAILURE(expr)                                                                     \
    if (!(expr)) {                                                                                 \
        return false;                                                                              \
    }

#define POP_ABORT_ON_FAILURE(expr)                                                                 \
    if (!(expr)) {                                                                                 \
        c.add(rsp, 8);                                                                             \
        return false;                                                                              \
    }

static bool EmitComputeOffsetIAdd32(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg, PassInfo& pass_info,
                                    IR::Inst* inst) {
    ASSERT(!inst->AreAllArgsImmediates());
    if (inst->Arg(0).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.add(reg, inst->Arg(0).U32());
    } else if (inst->Arg(1).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.add(reg, inst->Arg(1).U32());
    } else {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.push(reg.cvt64());
        POP_ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.add(reg, dword[rsp]);
        c.add(rsp, 8);
    }
    return true;
}

static bool EmitComputeOffsetISub32(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg, PassInfo& pass_info,
                                    IR::Inst* inst) {
    ASSERT(!inst->AreAllArgsImmediates());
    if (inst->Arg(0).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.neg(reg);
        c.add(reg, inst->Arg(0).U32());
    } else if (inst->Arg(1).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.sub(reg, inst->Arg(1).U32());
    } else {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.push(reg.cvt64());
        POP_ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.neg(reg);
        c.add(reg, dword[rsp]);
        c.add(rsp, 8);
    }
    return true;
}

static bool EmitComputeOffsetIMul32(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg, PassInfo& pass_info,
                                    IR::Inst* inst) {
    ASSERT(!inst->AreAllArgsImmediates());
    if (inst->Arg(0).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.imul(reg, reg, inst->Arg(0).U32());
    } else if (inst->Arg(1).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.imul(reg, reg, inst->Arg(1).U32());
    } else {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.push(reg.cvt64());
        POP_ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.imul(reg, dword[rsp]);
        c.add(rsp, 8);
    }
    return true;
}

static bool EmitComputeOffsetShiftLeftLogical32(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg,
                                                PassInfo& pass_info, IR::Inst* inst) {
    ASSERT(!inst->AreAllArgsImmediates());
    if (inst->Arg(0).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.shl(reg, inst->Arg(0).U32());
        c.mov(ecx, reg);
        c.mov(reg, inst->Arg(0).U32());
        c.shl(reg, cl);
    } else if (inst->Arg(1).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.shl(reg, inst->Arg(1).U32());
    } else {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.push(reg.cvt64());
        POP_ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.pop(rcx);
        c.shl(reg, cl);
    }
    return true;
}

static bool EmitComputeOffsetShiftRightLogical32(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg,
                                                 PassInfo& pass_info, IR::Inst* inst) {
    ASSERT(!inst->AreAllArgsImmediates());
    if (inst->Arg(0).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.mov(ecx, reg);
        c.mov(reg, inst->Arg(0).U32());
        c.shr(reg, cl);
    } else if (inst->Arg(1).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.shr(reg, inst->Arg(1).U32());
    } else {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.push(reg.cvt64());
        POP_ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.pop(rcx);
        c.shr(reg, cl);
    }
    return true;
}

static bool EmitComputeOffsetBitwiseAnd32(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg,
                                          PassInfo& pass_info, IR::Inst* inst) {
    ASSERT(!inst->AreAllArgsImmediates());
    if (inst->Arg(0).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.and_(reg, inst->Arg(0).U32());
    } else if (inst->Arg(1).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.and_(reg, inst->Arg(1).U32());
    } else {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.push(reg.cvt64());
        POP_ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.and_(reg, dword[rsp]);
        c.add(rsp, 8);
    }
    return true;
}

static bool EmitComputeOffsetBitwiseOr32(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg,
                                         PassInfo& pass_info, IR::Inst* inst) {
    ASSERT(!inst->AreAllArgsImmediates());
    if (inst->Arg(0).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.or_(reg, inst->Arg(0).U32());
    } else if (inst->Arg(1).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.or_(reg, inst->Arg(1).U32());
    } else {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.push(reg.cvt64());
        POP_ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.or_(reg, dword[rsp]);
        c.add(rsp, 8);
    }
    return true;
}

static bool EmitComputeOffsetBitwiseXor32(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg,
                                          PassInfo& pass_info, IR::Inst* inst) {
    ASSERT(!inst->AreAllArgsImmediates());
    if (inst->Arg(0).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.xor_(reg, inst->Arg(0).U32());
    } else if (inst->Arg(1).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.xor_(reg, inst->Arg(1).U32());
    } else {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.push(reg.cvt64());
        POP_ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.xor_(reg, dword[rsp]);
        c.add(rsp, 8);
    }
    return true;
}

static bool EmitComputeOffsetBitwiseNot32(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg,
                                          PassInfo& pass_info, IR::Inst* inst) {
    ASSERT(!inst->AreAllArgsImmediates());
    ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
    c.not_(reg);
    return true;
}

static bool EmitComputeOffsetUMin32(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg, PassInfo& pass_info,
                                    IR::Inst* inst) {
    ASSERT(!inst->AreAllArgsImmediates());
    if (inst->Arg(0).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.mov(ecx, inst->Arg(0).U32());
        c.cmp(reg, ecx);
        c.cmova(reg, ecx);
    } else if (inst->Arg(1).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.mov(ecx, inst->Arg(1).U32());
        c.cmp(reg, ecx);
        c.cmova(reg, ecx);
    } else {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.push(reg.cvt64());
        POP_ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.cmp(reg, dword[rsp]);
        c.cmova(reg, dword[rsp]);
        c.add(rsp, 8);
    }
    return true;
}

static bool EmitComputeOffsetUMax32(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg, PassInfo& pass_info,
                                    IR::Inst* inst) {
    ASSERT(!inst->AreAllArgsImmediates());
    if (inst->Arg(0).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.mov(ecx, inst->Arg(0).U32());
        c.cmp(reg, ecx);
        c.cmovb(reg, ecx);
    } else if (inst->Arg(1).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.mov(ecx, inst->Arg(1).U32());
        c.cmp(reg, ecx);
        c.cmovb(reg, ecx);
    } else {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.push(reg.cvt64());
        POP_ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.cmp(reg, dword[rsp]);
        c.cmovb(reg, dword[rsp]);
        c.add(rsp, 8);
    }
    return true;
}

static bool EmitComputeOffsetBitFieldUExtract(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg,
                                              PassInfo& pass_info, IR::Inst* inst) {
    // We asume that the count is always less than 32, Is this correct?
    ASSERT(!inst->AreAllArgsImmediates());
    if (inst->Arg(0).IsImmediate()) {
        c.mov(reg, inst->Arg(0).U32());
    } else {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
    }
    bool in_stack = false;
    if (inst->Arg(1).IsImmediate()) {
        c.shr(reg, inst->Arg(1).U32());
    } else {
        c.push(reg.cvt64());
        in_stack = true;
        POP_ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.mov(ecx, reg);
        c.shr(dword[rsp], cl);
    }
    if (inst->Arg(2).IsImmediate()) {
        if (in_stack) {
            c.pop(reg.cvt64());
        }
        c.and_(reg, (1U << inst->Arg(2).U32()) - 1);
    } else {
        if (!in_stack) {
            c.push(reg.cvt64());
        }
        POP_ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(2)));
        c.mov(ecx, reg);
        c.mov(edx, 1);
        c.shl(edx, cl);
        c.dec(edx);
        c.and_(dword[rsp], edx);
        c.pop(reg.cvt64());
    }
    return true;
}

static bool IsAllowedOffsetInstruction(const IR::Inst* inst) {
    switch (inst->GetOpcode()) {
    case IR::Opcode::GetUserData:
    case IR::Opcode::ReadConst:
    case IR::Opcode::ReadConstBuffer:
    case IR::Opcode::IAdd32:
    case IR::Opcode::ISub32:
    case IR::Opcode::IMul32:
    case IR::Opcode::ShiftLeftLogical32:
    case IR::Opcode::ShiftRightLogical32:
    case IR::Opcode::BitwiseAnd32:
    case IR::Opcode::BitwiseOr32:
    case IR::Opcode::BitwiseXor32:
    case IR::Opcode::BitwiseNot32:
    case IR::Opcode::UMin32:
    case IR::Opcode::UMax32:
    case IR::Opcode::BitFieldUExtract:
        return true;
    default:
        return false;
    }
}

static bool ComputeOffset(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg, PassInfo& pass_info,
                          const IR::Value& off_dw) {
    ASSERT(reg != ecx && reg != edx);
    auto inst = off_dw.Inst();
    switch (inst->GetOpcode()) {
    case IR::Opcode::GetUserData:
        c.mov(reg, ptr[rsi + (static_cast<u32>(inst->Arg(0).ScalarReg()) << 2)]);
        return true;
    case IR::Opcode::ReadConst:
    case IR::Opcode::ReadConstBuffer:
        if (u16 offset = GetFlatbufOffset(pass_info.DeduplicateInstruction(inst)); offset != 0) {
            c.mov(reg, ptr[rsi + (offset << 2)]);
            return true;
        }
        return false;
    case IR::Opcode::IAdd32:
        ABORT_ON_FAILURE(EmitComputeOffsetIAdd32(c, reg, pass_info, inst));
        return true;
    case IR::Opcode::ISub32:
        ABORT_ON_FAILURE(EmitComputeOffsetISub32(c, reg, pass_info, inst));
        return true;
    case IR::Opcode::IMul32:
        ABORT_ON_FAILURE(EmitComputeOffsetIMul32(c, reg, pass_info, inst));
        return true;
    case IR::Opcode::ShiftLeftLogical32:
        ABORT_ON_FAILURE(EmitComputeOffsetShiftLeftLogical32(c, reg, pass_info, inst));
        return true;
    case IR::Opcode::ShiftRightLogical32:
        ABORT_ON_FAILURE(EmitComputeOffsetShiftRightLogical32(c, reg, pass_info, inst));
        return true;
    case IR::Opcode::BitwiseAnd32:
        ABORT_ON_FAILURE(EmitComputeOffsetBitwiseAnd32(c, reg, pass_info, inst));
        return true;
    case IR::Opcode::BitwiseOr32:
        ABORT_ON_FAILURE(EmitComputeOffsetBitwiseOr32(c, reg, pass_info, inst));
        return true;
    case IR::Opcode::BitwiseXor32:
        ABORT_ON_FAILURE(EmitComputeOffsetBitwiseXor32(c, reg, pass_info, inst));
        return true;
    case IR::Opcode::BitwiseNot32:
        ABORT_ON_FAILURE(EmitComputeOffsetBitwiseNot32(c, reg, pass_info, inst));
        return true;
    case IR::Opcode::UMin32:
        ABORT_ON_FAILURE(EmitComputeOffsetUMin32(c, reg, pass_info, inst));
        return true;
    case IR::Opcode::UMax32:
        ABORT_ON_FAILURE(EmitComputeOffsetUMax32(c, reg, pass_info, inst));
        return true;
    case IR::Opcode::BitFieldUExtract:
        ABORT_ON_FAILURE(EmitComputeOffsetBitFieldUExtract(c, reg, pass_info, inst));
        return true;
    default:
        LOG_ERROR(Render_Recompiler, "Unexpected instruction for offset computation, {}",
                  magic_enum::enum_name(inst->GetOpcode()));
        return false;
    }
}

static inline bool PushPtr(Xbyak::CodeGenerator& c, PassInfo& pass_info, const IR::Value& off_dw) {
    c.push(rdi);
    if (off_dw.IsImmediate()) {
        c.mov(rdi, ptr[rdi + (off_dw.U32() << 2)]);
    } else {
        ABORT_ON_FAILURE(ComputeOffset(c, r10d, pass_info, off_dw));
        c.shl(r10d, 2);
        c.mov(r10d, r10d);
        c.mov(rdi, ptr[rdi + r10]);
    }
    c.mov(r10, 0xFFFFFFFFFFFFULL);
    c.and_(rdi, r10);
    return true;
}

static inline void PopPtr(Xbyak::CodeGenerator& c) {
    c.pop(rdi);
}

static bool CanComputeOffset(PassInfo& pass_info, const IR::Value& value) {
    if (value.IsImmediate()) {
        return true;
    }
    auto* inst = value.Inst();
    if (inst->GetOpcode() == IR::Opcode::GetUserData) {
        return true;
    }
    if (inst->GetOpcode() == IR::Opcode::ReadConst ||
        inst->GetOpcode() == IR::Opcode::ReadConstBuffer) {
        return GetFlatbufOffset(pass_info.DeduplicateInstruction(inst)) != 0;
    }
    if (!IsAllowedOffsetInstruction(inst)) {
        return false;
    }
    for (size_t i = 0; i < inst->NumArgs(); ++i) {
        if (!CanComputeOffset(pass_info, inst->Arg(i))) {
            return false;
        }
    }
    return true;
}

static void VisitPointer(const IR::Value& off_dw, IR::Inst* subtree, PassInfo& pass_info,
                         Xbyak::CodeGenerator& c) {
    if (subtree->GetOpcode() == IR::Opcode::ReadConst && subtree->Flags<u16>() == 0 ||
        subtree->GetOpcode() == IR::Opcode::ReadConstBuffer &&
            subtree->Flags<IR::BufferInstInfo>().flatbuf_off_dw == 0) {
        return;
    }

    // A sibling table may produce this pointer offset later in the traversal. Defer it before
    // emitting any code, so an incomplete offset expression cannot leave a partial stack push.
    if (!CanComputeOffset(pass_info, off_dw)) {
        return;
    }
    ASSERT(PushPtr(c, pass_info, off_dw));
    PassInfo::PtrUserList* use_list = pass_info.GetUsesAsPointer(subtree);
    ASSERT(use_list);

    // First copy all the src data from this tree level
    // That way, all data that was contiguous in the guest SRT is also contiguous in the
    // flattened buffer.
    // TODO src and dst are contiguous. Optimize with wider loads/stores
    // TODO if this subtree is dynamically indexed, don't compact it (keep it sparse)
    for (auto [src_off_dw, use] : *use_list) {
        if (GetFlatbufOffset(use) != 0 || !CanComputeOffset(pass_info, src_off_dw)) {
            continue;
        }
        // rcx receives the guest source address. lea cannot fault, so the access-violation
        // handler still only sees the r10d load below.
        if (src_off_dw.IsImmediate()) {
            c.lea(rcx, ptr[rdi + (src_off_dw.U32() << 2)]);
            c.mov(r10d, ptr[rdi + (src_off_dw.U32() << 2)]);
        } else {
            ASSERT(ComputeOffset(c, r10d, pass_info, src_off_dw));
            c.shl(r10d, 2);
            c.mov(r10d, r10d);
            c.lea(rcx, ptr[rdi + r10]);
            c.mov(r10d, dword[rdi + r10]);
        }
        c.mov(ptr[rsi + (pass_info.dst_off_dw << 2)], r10d);
        c.mov(ptr[r11 + (u32(pass_info.dst_off_dw) << 3)], rcx);

        SetFlatbufOffset(use, pass_info.dst_off_dw);
        pass_info.dst_off_dw++;
    }

    // Then visit any children used as pointers
    for (const auto [src_off_dw, use] : *use_list) {
        if (pass_info.GetUsesAsPointer(use)) {
            VisitPointer(src_off_dw, use, pass_info, c);
        }
    }

    PopPtr(c);
}

// FIX-SGT-115: after every load, the descriptors of a branch that is off are emptied. Only the flattened copy
// is read here, never guest memory (the walker's fault handler knows nothing but the loads). Unless
// the caller asks for none (flat_src[SrtWalkerNoGuards]), and a guard that empties says so
// (flat_src[SrtWalkerGuardEmptied]): Info::RefreshFlatBuf then decides whether the word it compared
// is the one the shader will read.
static void EmitDescriptorGuards(Xbyak::CodeGenerator& c,
                                 std::span<const DescriptorGuard> guards) {
    if (guards.empty()) {
        return;
    }
    Xbyak::Label none;
    c.cmp(qword[r11 + (SrtWalkerNoGuards << 3)], 0);
    c.jne(none, Xbyak::CodeGenerator::T_NEAR);
    for (const auto& guard : guards) {
        Xbyak::Label taken;
        c.cmp(dword[rsi + (u32(guard.word) << 2)], guard.value);
        if (guard.taken_if_equal) {
            c.je(taken, Xbyak::CodeGenerator::T_NEAR);
        } else {
            c.jne(taken, Xbyak::CodeGenerator::T_NEAR);
        }
        for (const u16 at : guard.descriptor_words) {
            c.mov(dword[rsi + (u32(at) << 2)], 0);
            c.mov(qword[r11 + (u32(at) << 3)], 0); // not read: no source, as an unread slot
        }
        c.mov(qword[r11 + (SrtWalkerGuardEmptied << 3)], 1);
        c.L(taken);
    }
    c.L(none);
}

// `find_guards` runs once every read has its flattened word.
template <typename FindGuards>
static void GenerateSrtProgram(Info& info, PassInfo& pass_info, FindGuards&& find_guards) {
    if (pass_info.srt_roots.empty()) {
        return;
    }
    Xbyak::CodeGenerator c(4096, Xbyak::AutoGrow);
#ifndef NDEBUG
    SrtArenaTrace::AllocationScope arena_allocation{c};
#endif
    // Offset computations clobber rcx and rdx, so keep the source-address array in r11.
    c.mov(r11, rdx);
    pass_info.dst_off_dw = NUM_USER_DATA_REGS;
    ASSERT(pass_info.dst_off_dw == info.srt_info.flattened_bufsize_dw);

    const auto has_unresolved_loads = [&] {
        for (const auto& [pointer, uses] : pass_info.pointer_uses) {
            for (const auto& [offset, use] : uses) {
                if (GetFlatbufOffset(use) == 0) {
                    return true;
                }
            }
        }
        return false;
    };
    u16 previous_size;
    do {
        previous_size = pass_info.dst_off_dw;
        for (const auto& [sgpr_base, root] : pass_info.srt_roots) {
            // Root pointers are fetched from the host-owned user-data array; nested pointers
            // reference guest SRT memory and are followed by the generated walker.
            VisitPointer(IR::Value(static_cast<u32>(sgpr_base)), root, pass_info, c);
        }
        // Only pending reads are emitted on a subsequent traversal. Their index producers have
        // now been copied into the flat buffer, even when they came from a later sibling/root.
    } while (pass_info.dst_off_dw != previous_size && has_unresolved_loads());

    // What keeps an offset from being computed here: the first value of it that is not a constant.
    const auto blocker = [&](auto&& self, const IR::Value& value, u32 depth) -> std::string {
        if (value.IsImmediate() || CanComputeOffset(pass_info, value)) {
            return {};
        }
        const auto* inst = value.Inst();
        if (depth == 0 || !IsAllowedOffsetInstruction(inst) ||
            inst->GetOpcode() == IR::Opcode::ReadConst ||
            inst->GetOpcode() == IR::Opcode::ReadConstBuffer) {
            return std::string{magic_enum::enum_name(inst->GetOpcode())};
        }
        for (size_t i = 0; i < inst->NumArgs(); ++i) {
            if (auto found = self(self, inst->Arg(i), depth - 1); !found.empty()) {
                return found;
            }
        }
        return {};
    };
    for (const auto& [pointer, uses] : pass_info.pointer_uses) {
        size_t unresolved{};
        IR::Value first_offset;
        for (const auto& [offset, use] : uses) {
            if (GetFlatbufOffset(use) == 0) {
                if (unresolved++ == 0) {
                    first_offset = offset;
                }
            }
        }
        if (unresolved != 0) {
            const auto* offset_source = first_offset.TryInst();
            LOG_ERROR(Render_Recompiler,
                      "Failed to compute offset for SRT walker: shader {:#x}, {} unresolved loads "
                      "from {} pointer {}, first offset source {} {}; stage {}, kept back by {}",
                      info.pgm_hash, unresolved, magic_enum::enum_name(pointer->GetOpcode()),
                      fmt::ptr(pointer),
                      offset_source ? magic_enum::enum_name(offset_source->GetOpcode())
                                    : "Immediate",
                      offset_source ? fmt::format("{}", fmt::ptr(offset_source))
                                    : fmt::format("{:#x}", first_offset.U32()),
                      info.hw_stage, offset_source ? blocker(blocker, first_offset, 8) : "its pointer");
        }
    }

    EmitDescriptorGuards(c, find_guards());
    c.ret();
    c.ready();
#ifndef NDEBUG
    arena_allocation.Finish(true);
#endif

    EnsureSrtWalkerSignalHandler();
    auto owner = PublishWalker(c.getCode(), c.getSize());
    info.srt_info.walker_func = reinterpret_cast<PFN_SrtWalker>(const_cast<u8*>(owner->Code()));
    info.srt_info.walker_func_size = c.getSize();
    info.srt_walker_owner = std::move(owner);

#ifndef NDEBUG
    if (EmulatorSettings.IsDumpShaders()) {
        DumpSrtProgram(info, reinterpret_cast<const u8*>(info.srt_info.walker_func),
                       info.srt_info.walker_func_size);
    }
#endif

    info.srt_info.flattened_bufsize_dw = pass_info.dst_off_dw;
}

static bool IsReadConstSource(const IR::Value base) {
    auto* inst = base.TryInst();
    if (!inst) {
        return false;
    }
    return inst->GetOpcode() == IR::Opcode::GetUserData ||
           inst->GetOpcode() == IR::Opcode::ReadConst ||
           inst->GetOpcode() == IR::Opcode::ReadConstBuffer;
}

void SimplifyReadConstAddressAdd(IR::Inst& inst) {
    // This handles the following pattern by combining the addition with the offset
    // s_add_u32    s12, s2, <offset>
    // s_addc_u32   s13, s3, 0
    // s_load_dword s16, s[12:13], 0x0

    if (inst.GetOpcode() != IR::Opcode::ReadConst) {
        return;
    }
    IR::Inst* addr = inst.Arg(0).Inst();
    IR::Inst* hi = addr->Arg(1).TryInst();
    IR::Inst* lo = addr->Arg(0).TryInst();
    if (!hi || !lo) {
        return;
    }

    if (lo->GetOpcode() != IR::Opcode::IAdd32 || hi->GetOpcode() != IR::Opcode::IAdd32) {
        return;
    }

    IR::Value add_offset;
    IR::Value base;
    if (base = lo->Arg(0); IsReadConstSource(base)) {
        add_offset = lo->Arg(1);
    } else if (base = lo->Arg(1); IsReadConstSource(base)) {
        add_offset = lo->Arg(0);
    } else {
        return;
    }

    IR::Inst* sel = hi->Arg(1).TryInst();
    if (!sel || sel->GetOpcode() != IR::Opcode::SelectU32) {
        return;
    }

    IR::Value sel_true = sel->Arg(1);
    IR::Value sel_false = sel->Arg(2);
    if (!sel_true.IsImmediate() || !sel_false.IsImmediate() || sel_true.U32() != 1 ||
        sel_false.U32() != 0) {
        return;
    }

    addr->SetArg(0, base);
    addr->SetArg(1, hi->Arg(0));
    for (auto [user, operand] : addr->Uses()) {
        ASSERT(user->GetOpcode() == IR::Opcode::ReadConst && operand == 0);
        IR::IREmitter ir{*user->GetParent(), IR::Block::InstructionList::s_iterator_to(*user)};
        IR::U32 offset = IR::U32{user->Arg(1)};
        IR::U32 dw_add_offset =
            add_offset.IsImmediate()
                ? ir.Imm32(add_offset.U32() >> 2u)
                : IR::U32{ir.ShiftRightLogical(IR::U32{add_offset}, ir.Imm32(2u))};
        if (offset.IsImmediate() && dw_add_offset.IsImmediate()) {
            user->SetArg(1, ir.Imm32(offset.U32() + dw_add_offset.U32()));
        } else {
            user->SetArg(1, ir.IAdd(offset, dw_add_offset));
        }
    }
}

} // Anonymous namespace

void FlattenExtendedUserdataPass(IR::Program& program, const ResourceDiscoveryList& resources) {
    auto& post_order = program.post_order_blocks;
    PassInfo pass_info;

    // traverse at end and assign offsets to duplicate readconsts, using
    // vn_to_inst as the source
    boost::container::small_vector<IR::Inst*, 32> all_readconsts, visited;
    std::queue<IR::Inst*> queue;

    for (auto it = post_order.rbegin(); it != post_order.rend(); it++) {
        IR::Block* block{*it};
        for (IR::Inst& inst : *block) {
            if (inst.GetOpcode() != IR::Opcode::ReadConst &&
                inst.GetOpcode() != IR::Opcode::ReadConstBuffer) {
                continue;
            }

            if (inst.GetOpcode() == IR::Opcode::ReadConstBuffer) {
                // Only flatten ReadConstBuffer if it was marked as a sharp source in the
                // resource discovery pass
                auto inst_info = inst.Flags<IR::BufferInstInfo>();
                if (!inst_info.sharp_source) {
                    continue;
                }
            }

            SimplifyReadConstAddressAdd(inst);

            all_readconsts.push_back(&inst);

            auto offset = inst.Arg(1);
            if (offset.IsImmediate()) {
                continue;
            }

            queue.push(offset.Inst());
            while (!queue.empty()) {
                IR::Inst* inst{queue.front()};
                queue.pop();

                if (inst->GetOpcode() == IR::Opcode::ReadConstBuffer) {
                    auto buffer_inst_info = inst->Flags<IR::BufferInstInfo>();
                    if (!buffer_inst_info.sharp_source.Value()) {
                        all_readconsts.push_back(inst);
                        auto offset = inst->Arg(1);
                        if (!offset.IsImmediate()) {
                            auto arg_inst = offset.Inst();
                            if (std::ranges::find(visited, arg_inst) == visited.end()) {
                                visited.push_back(arg_inst);
                                queue.push(arg_inst);
                            }
                        }
                    }
                    continue;
                }
                if (inst->GetOpcode() == IR::Opcode::GetUserData ||
                    inst->GetOpcode() == IR::Opcode::ReadConst ||
                    !IsAllowedOffsetInstruction(inst)) {
                    continue;
                }
                for (size_t arg = inst->NumArgs(); arg--;) {
                    const IR::Value arg_value = inst->Arg(arg);
                    if (arg_value.IsImmediate()) {
                        continue;
                    }
                    IR::Inst* arg_inst = arg_value.Inst();
                    if (std::ranges::find(visited, arg_inst) == visited.end()) {
                        visited.push_back(arg_inst);
                        queue.push(arg_inst);
                    }
                }
            }
        }
    }

    for (auto inst : all_readconsts) {
        if (pass_info.DeduplicateInstruction(inst) != inst) {
            // This is a duplicate of a readconst we've already visited
            continue;
        }

        IR::Inst* base = inst->Arg(0).Inst();
        if (auto* inst = base->Arg(0).TryInst();
            inst && inst->GetOpcode() == IR::Opcode::ReadFirstLane) {
            continue;
        }
        ASSERT_MSG(IsReadConstSource(base->Arg(0)), "ReadConst base low not from constant memory");
        ASSERT_MSG(IsReadConstSource(base->Arg(1)), "ReadConst base high not from constant memory");

        IR::Inst* ptr_lo = base->Arg(0).Inst();
        ptr_lo = pass_info.DeduplicateInstruction(ptr_lo);

        auto ptr_uses_kv = pass_info.pointer_uses.try_emplace(ptr_lo, PassInfo::PtrUserList{});
        PassInfo::PtrUserList& user_list = ptr_uses_kv.first->second;

        user_list[inst->Arg(1)] = inst;

        if (ptr_lo->GetOpcode() == IR::Opcode::GetUserData) {
            IR::ScalarReg ud_reg = ptr_lo->Arg(0).ScalarReg();
            pass_info.srt_roots[ud_reg] = ptr_lo;
        }
    }

    std::vector<DescriptorGuard> guards; // FIX-SGT-115
    const auto find_guards = [&]() -> std::span<const DescriptorGuard> {
        if (!BranchOffDescriptorsEnabled() || resources.empty()) {
            return {};
        }
        // A duplicate takes its original's word below; the search needs it now.
        for (IR::Inst* readconst : all_readconsts) {
            SetFlatbufOffset(readconst,
                             GetFlatbufOffset(pass_info.DeduplicateInstruction(readconst)));
        }
        guards = FindDescriptorGuards(program, resources,
                                      {all_readconsts.data(), all_readconsts.size()});
        return guards;
    };
    try {
        GenerateSrtProgram(program.info, pass_info, find_guards);
    } catch (const Xbyak::Error&) {
        throw Common::RecoverableFailure{"SRT walker code generation failed"};
    }

    // Assign offsets to duplicate readconsts
    for (IR::Inst* readconst : all_readconsts) {
        ASSERT(pass_info.vn_to_inst.contains(pass_info.gvn_table.GetValueNumber(readconst)));
        IR::Inst* original = pass_info.DeduplicateInstruction(readconst);
        SetFlatbufOffset(readconst, GetFlatbufOffset(original));
    }

    // FIX-SGT-115: a replay fills the buffer without the walker, maybe from a record older than the
    // guards. A read log's (the manifest pre-translation, PERF-GT7-117) becomes a new permutation
    // with this walker: its words are emptied as the walker would empty them. A shader record's
    // (PB-1, t_replay) is not: its SPIR-V goes under that record, whose walker and specialization
    // were made from its words as they are.
    program.info.RefreshFlatBuf();
    if (const auto* log = Common::t_guest_read_log; log && log->replay && !t_replay) {
        for (const auto& guard : guards) {
            guard.Apply(program.info.flattened_ud_buf, program.info.flattened_ud_src);
        }
    }
#ifdef SHADGT_DIAGNOSTICS
    for (const auto& guard : guards) {
        static std::atomic<u32> logged{};
        if (const u32 n = ++logged; n <= 40 || n % 500 == 0) {
            LOG_INFO(Render_Recompiler,
                     "FIX-SGT-115: program {:#x}: {} descriptor words are empty while word {} {} "
                     "{:#x}, the branch that reads them being off ({} so far)",
                     program.info.pgm_hash, guard.descriptor_words.size(), guard.word,
                     guard.taken_if_equal ? "is not" : "is", guard.value, n);
        }
    }
#endif
}

} // namespace Shader::Optimization

#else

namespace Shader {

WalkerCode RegisterWalkerCode(const u8* ptr, size_t size, u64 key) {
    UNREACHABLE_MSG("RegisterWalkerCode unimplemented for target architecture.");
}
bool SrtWalkerMayFit(size_t) {
    return true;
}
bool SrtWalkerStorageAtWall() {
    return false;
}
u32 SrtWalkerPatches() {
    return 0;
}

namespace Optimization {

void FlattenExtendedUserdataPass(IR::Program& program, const ResourceDiscoveryList& resources) {
    UNREACHABLE_MSG("FlattenExtendedUserdataPass unimplemented for target architecture.");
}

} // namespace Optimization

} // namespace Shader

#endif

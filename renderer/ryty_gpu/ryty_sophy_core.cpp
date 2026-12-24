// SPDX-License-Identifier: GPL-2.0-or-later
// FEAT-GT7-464: Gran Turismo Sophy for the PS4 game: the part that runs the PS5 program's own code.
//
// Sophy is three things in the PS5 game: code that turns the cars' states and the track into the network's
// inputs, the network, and code that turns the network's outputs into throttle, brake and steering. The PS4
// game 1.71 has none of the three, but keeps the same car records and takes the same commands. Nothing of
// the PS5 game is in this repository: its program (eboot.bin), the description of the agent and the network
// are read from the player's own PS5 copy when a race starts.
//
// The PS5 program is placed in memory as its loader would place it and only the functions named below are
// called, with the System V convention it was built for. What it imports is answered here: memory, a few C
// and math functions; anything else ends the call with an error. The network (NNabla's file format) is run
// by the plain loops at the end of this file.
//
// The addresses are those of the PS5 game 1.71's eboot.bin; Load refuses any other.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <malloc.h>
#include <string_view>
#include <nlohmann/json.hpp>
#include "ryty_gpu/ryty_sophy.h"

namespace RytySophy {
namespace {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s32 = std::int32_t;
using s64 = std::int64_t;
#define SOPHY_SYSV __attribute__((sysv_abi))

constexpr u64 kImageSize = 0x8e00000;
constexpr size_t kSpecSize5 = 0x2d4;

// The PS5 program's functions (eboot.bin of 1.71).
constexpr u64 kStaticInit[] = {0x28ef0b0, 0x28fedd0};
constexpr u64 kObsKeyId = 0x2908450;    // u32 (const std::string&)
constexpr u64 kContextPart = 0x2909900; // (part* out, const std::string&)
constexpr u64 kCourseMake = 0x28dbde0;  // (course*, track helper*, int code)
constexpr u64 kAgentMake = 0x28ef8f0;   // (agent*, config*, course*, 0, 0)
constexpr u64 kAgentFeed = 0x28fbde0;   // (agent*, int cars, states, specs, commands)
constexpr u64 kStateFill = 0x28ffa50;   // (agent + 0xf8, state*, const std::vector<int>&)
constexpr u64 kStateDerive = 0x291c770; // (state + 0x79c0, agent + 0xc0, int cars)
constexpr u64 kObserve = 0x2903d30;     // (agent + 0x138, state*, std::map<std::string, tensor*>*, ids)
constexpr u64 kAct = 0x28fc1c0;         // (agent*, int* begin, int* end, actions*, states, specs, commands)
constexpr u64 kSpeedUnits[] = {0x670bf38, 0x670bf54}; // km/h to m/s, set by code this does not run
constexpr u64 kMphUnit = 0x670bf50;
constexpr u64 kCheckFrom = 0x28d0000, kCheckTo = 0x2930000;
constexpr u64 kCheckValue = 0xe8da51eca6fca443ull; // FNV-1a of that part of the program

u64 Fnv(const u8* p, size_t n) {
    u64 h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

template <typename T>
T Get(u64 address) {
    T v;
    std::memcpy(&v, reinterpret_cast<const void*>(address), sizeof(T));
    return v;
}
template <typename T>
void Put(u64 address, T v) {
    std::memcpy(reinterpret_cast<void*>(address), &v, sizeof(T));
}

// ---- what the PS5 code imports -------------------------------------------------------------------------

u64 g_trap_import = 0;
int g_errno = 0;
u64 g_stack_guard = 0x5f3759df2b992ddfull;
u64 g_save[2];                       // ryty_sophy_enter's stack pointer, and "the call came back by itself"
constexpr u64 kFault = ~0ull;        // not an import: the PS5 code read or ran what it must not
std::atomic<DWORD> g_call_thread{0}; // the thread that is inside the PS5 code now

} // namespace
} // namespace RytySophy

extern "C" {
/// Calls `function` with the System V convention: six integer arguments, a seventh on the stack and one
/// float, all from `arguments`. Everything the Microsoft convention wants kept is saved first, and where it
/// is saved is noted in `save`, so that ryty_sophy_leave can end the call from anywhere inside it.
std::uint64_t ryty_sophy_enter(std::uint64_t function, const std::uint64_t* arguments, std::uint64_t* save);
/// Ends the call ryty_sophy_enter is in: it returns 0 with save[1] = 0.
void ryty_sophy_leave(std::uint64_t* save);
}
// Written out because the compiler's own way back (__builtin_setjmp) returns to a wrong frame on Windows.
__asm__(".att_syntax prefix\n"
        ".text\n"
        ".globl ryty_sophy_enter\n"
        "ryty_sophy_enter:\n"
        "    pushq %rbx\n"
        "    pushq %rbp\n"
        "    pushq %rsi\n"
        "    pushq %rdi\n"
        "    pushq %r12\n"
        "    pushq %r13\n"
        "    pushq %r14\n"
        "    pushq %r15\n"
        "    subq $168, %rsp\n"
        "    movups %xmm6, (%rsp)\n"
        "    movups %xmm7, 16(%rsp)\n"
        "    movups %xmm8, 32(%rsp)\n"
        "    movups %xmm9, 48(%rsp)\n"
        "    movups %xmm10, 64(%rsp)\n"
        "    movups %xmm11, 80(%rsp)\n"
        "    movups %xmm12, 96(%rsp)\n"
        "    movups %xmm13, 112(%rsp)\n"
        "    movups %xmm14, 128(%rsp)\n"
        "    movups %xmm15, 144(%rsp)\n"
        "    movq %rsp, (%r8)\n"
        "    movq %r8, %rbx\n"
        "    movq %rcx, %r10\n"
        "    movq %rdx, %r11\n"
        "    subq $16, %rsp\n"
        "    movq 48(%r11), %rax\n"
        "    movq %rax, (%rsp)\n"
        "    movss 56(%r11), %xmm0\n"
        "    xorps %xmm1, %xmm1\n"
        "    xorps %xmm2, %xmm2\n"
        "    xorps %xmm3, %xmm3\n"
        "    movq (%r11), %rdi\n"
        "    movq 8(%r11), %rsi\n"
        "    movq 16(%r11), %rdx\n"
        "    movq 24(%r11), %rcx\n"
        "    movq 32(%r11), %r8\n"
        "    movq 40(%r11), %r9\n"
        "    callq *%r10\n"
        "    addq $16, %rsp\n"
        "    movq $1, 8(%rbx)\n"
        "ryty_sophy_out:\n"
        "    movups (%rsp), %xmm6\n"
        "    movups 16(%rsp), %xmm7\n"
        "    movups 32(%rsp), %xmm8\n"
        "    movups 48(%rsp), %xmm9\n"
        "    movups 64(%rsp), %xmm10\n"
        "    movups 80(%rsp), %xmm11\n"
        "    movups 96(%rsp), %xmm12\n"
        "    movups 112(%rsp), %xmm13\n"
        "    movups 128(%rsp), %xmm14\n"
        "    movups 144(%rsp), %xmm15\n"
        "    addq $168, %rsp\n"
        "    popq %r15\n"
        "    popq %r14\n"
        "    popq %r13\n"
        "    popq %r12\n"
        "    popq %rdi\n"
        "    popq %rsi\n"
        "    popq %rbp\n"
        "    popq %rbx\n"
        "    vzeroupper\n"
        "    retq\n"
        ".globl ryty_sophy_leave\n"
        "ryty_sophy_leave:\n"
        "    movq (%rcx), %rsp\n"
        "    movq $0, 8(%rcx)\n"
        "    xorl %eax, %eax\n"
        "    jmp ryty_sophy_out\n");

namespace RytySophy {
namespace {

// An import that is not answered ends the call.
SOPHY_SYSV void Trap(u64 import) {
    g_trap_import = import;
    ryty_sophy_leave(g_save);
}

// A fault inside the PS5 code must not take the game down: the thread leaves the call instead, as for an
// import that is not answered. The PS5 code has no unwind tables, so a handler around the call would never
// be found; this one is asked first.
LONG CALLBACK FaultHandler(EXCEPTION_POINTERS* info) {
    if (GetCurrentThreadId() != g_call_thread.load(std::memory_order_relaxed)) return EXCEPTION_CONTINUE_SEARCH;
    switch (info->ExceptionRecord->ExceptionCode) {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_PRIV_INSTRUCTION:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_IN_PAGE_ERROR:
        break;
    default:
        return EXCEPTION_CONTINUE_SEARCH;
    }
    g_call_thread = 0;
    g_trap_import = kFault;
    info->ContextRecord->Rip = reinterpret_cast<DWORD64>(&ryty_sophy_leave);
    info->ContextRecord->Rcx = reinterpret_cast<DWORD64>(g_save);
    return EXCEPTION_CONTINUE_EXECUTION;
}

// The PS5 code's memory comes from here and goes back here, so it may free what this file handed it.
SOPHY_SYSV void* New(u64 size) {
    void* p = _aligned_malloc(size ? size : 1, 32);
    if (p) std::memset(p, 0, size);
    return p;
}
SOPHY_SYSV void Delete(void* p) {
    _aligned_free(p);
}
SOPHY_SYSV void* MemCpy(void* d, const void* s, u64 n) { return std::memcpy(d, s, n); }
SOPHY_SYSV void* MemMove(void* d, const void* s, u64 n) { return std::memmove(d, s, n); }
SOPHY_SYSV void* MemSet(void* d, int c, u64 n) { return std::memset(d, c, n); }
SOPHY_SYSV int MemCmp(const void* a, const void* b, u64 n) { return std::memcmp(a, b, n); }
SOPHY_SYSV u64 StrLen(const char* s) { return std::strlen(s); }
SOPHY_SYSV int StrCmp(const char* a, const char* b) { return std::strcmp(a, b); }
SOPHY_SYSV void* MemChr(const void* s, int c, u64 n) { return const_cast<void*>(std::memchr(s, c, n)); }
SOPHY_SYSV s64 StrToLong(const char* s, char** end, int base) { return std::strtoll(s, end, base); }
SOPHY_SYSV int* Errno() { return &g_errno; }
SOPHY_SYSV int GuardAcquire(u8* guard) { return *guard == 0; }
SOPHY_SYSV void GuardRelease(u8* guard) { *guard = 1; }
SOPHY_SYSV int Zero() { return 0; }
SOPHY_SYSV float VectorLength(const float* begin, const float* end) {
    float sum = 0.0f;
    for (; begin < end; ++begin) sum += *begin * *begin;
    return std::sqrt(sum);
}
SOPHY_SYSV void SinCosF(float x, float* s, float* c) {
    *s = std::sin(x);
    *c = std::cos(x);
}
#define SOPHY_MATH1(name)                                                                                    \
    SOPHY_SYSV float name##F(float x) { return static_cast<float>(std::name(static_cast<double>(x))); }      \
    SOPHY_SYSV double name##D(double x) { return std::name(x); }
#define SOPHY_MATH2(name)                                                                                    \
    SOPHY_SYSV float name##F(float x, float y) {                                                             \
        return static_cast<float>(std::name(static_cast<double>(x), static_cast<double>(y)));                \
    }                                                                                                        \
    SOPHY_SYSV double name##D(double x, double y) { return std::name(x, y); }
SOPHY_MATH1(sin) SOPHY_MATH1(cos) SOPHY_MATH1(tan) SOPHY_MATH1(asin) SOPHY_MATH1(acos) SOPHY_MATH1(atan)
SOPHY_MATH1(exp) SOPHY_MATH1(log) SOPHY_MATH1(sqrt) SOPHY_MATH1(log10) SOPHY_MATH1(tanh) SOPHY_MATH1(floor)
SOPHY_MATH1(ceil) SOPHY_MATH1(sinh) SOPHY_MATH1(cosh)
SOPHY_SYSV float log1pF(float x) { return std::log1p(x); }
SOPHY_SYSV float roundF(float x) { return std::round(x); }
SOPHY_SYSV float fabsF(float x) { return std::fabs(x); }
SOPHY_MATH2(atan2) SOPHY_MATH2(pow) SOPHY_MATH2(fmod)

struct Import {
    const char* id; // the name as the PS5 program has it
    const char* name;
    void* address;
};
#define SOPHY_FN(f) reinterpret_cast<void*>(&f)
#define SOPHY_M(idf, idd, name) {idf, #name "f", SOPHY_FN(name##F)}, {idd, #name, SOPHY_FN(name##D)}
const Import kImports[] = {
    {"fJnpuVVBbKk", "_Znwm", SOPHY_FN(New)},
    {"hdm0YfMa7TQ", "_Znam", SOPHY_FN(New)},
    {"gQX+4GDQjpM", "malloc", SOPHY_FN(New)},
    {"z+P+xCnWLBk", "_ZdlPv", SOPHY_FN(Delete)},
    {"MLWl90SFWNE", "_ZdaPv", SOPHY_FN(Delete)},
    {"tIhsqj0qsFE", "free", SOPHY_FN(Delete)},
    {"lYDzBVE5mZs", "_ZdlPvm", SOPHY_FN(Delete)},
    {"FOt55ZNaVJk", "_ZdaPvm", SOPHY_FN(Delete)},
    {"Q3VBxCXhUHs", "memcpy", SOPHY_FN(MemCpy)},
    {"+P6FRGH4LfA", "memmove", SOPHY_FN(MemMove)},
    {"8zTFvBIAIN8", "memset", SOPHY_FN(MemSet)},
    {"DfivPArhucg", "memcmp", SOPHY_FN(MemCmp)},
    {"5TjaJwkLWxE", "memcmp", SOPHY_FN(MemCmp)},
    {"j4ViWNHEgww", "strlen", SOPHY_FN(StrLen)},
    {"8u8lPzUEq+U", "memchr", SOPHY_FN(MemChr)},
    {"mXlxhmLNMPg", "strtol", SOPHY_FN(StrToLong)},
    {"VOBg+iNwB-4", "strtoll", SOPHY_FN(StrToLong)},
    {"9BcDykPmo1I", "__error", SOPHY_FN(Errno)},
    {"Ovb2dSJOAuE", "strcmp", SOPHY_FN(StrCmp)},
    {"3GPpjQdAMTw", "__cxa_guard_acquire", SOPHY_FN(GuardAcquire)},
    {"9rAeANT2tyE", "__cxa_guard_release", SOPHY_FN(GuardRelease)},
    {"tsvEmnenz48", "__cxa_atexit", SOPHY_FN(Zero)},
    {"9UK1vLZQft4", "scePthreadMutexLock", SOPHY_FN(Zero)},
    {"tn3VlD0hG60", "scePthreadMutexUnlock", SOPHY_FN(Zero)},
    {"f7uOxY9mM1U", "__stack_chk_guard", &g_stack_guard},
    {"qxTZXxipaZY", "vector length", SOPHY_FN(VectorLength)},
    {"pztV4AF18iI", "sincosf", SOPHY_FN(SinCosF)},
    {"MFe91s8apQk", "log1pf", SOPHY_FN(log1pF)},
    {"DDHG1a6+3q0", "roundf", SOPHY_FN(roundF)},
    {"fmT2cjPoWBs", "fabsf", SOPHY_FN(fabsF)},
    SOPHY_M("Q4rRL34CEeE", "H8ya2H00jbI", sin),
    SOPHY_M("-P6FNMzk2Kc", "2WE3BTYVwKM", cos),
    SOPHY_M("ZE6RNL+eLbk", "T7uyNqP7vQA", tan),
    SOPHY_M("GZWjF-YIFFk", "7Ly52zaL44Q", asin),
    SOPHY_M("QI-x0SL8jhw", "JBcgYuW8lPU", acos),
    SOPHY_M("weDug8QD-lE", "OXmauLdQ8kY", atan),
    SOPHY_M("8zsu04XNsZ4", "NVadfnzQhHQ", exp),
    SOPHY_M("RQXLbdT2lc4", "rtV7-jWC6Yg", log),
    SOPHY_M("Q+xU11-h0xQ", "MXRNWnosNlM", sqrt),
    SOPHY_M("lhpd6Wk6ccs", "WuMbPBKN1TU", log10),
    SOPHY_M("SAd0Z3wKwLA", "JM4EBvWT9rc", tanh),
    SOPHY_M("mKhVDmYciWA", "mpcTgMzhUY8", floor),
    SOPHY_M("GAUuLKGhsCw", "gacfOmO8hNs", ceil),
    SOPHY_M("1t1-JoZ0sZQ", "ZjtRqSMJwdw", sinh),
    SOPHY_M("RCQAffkEh9A", "m7iLTaO9RMs", cosh),
    SOPHY_M("EH-x713A99c", "HUbZmOnT-Dg", atan2),
    SOPHY_M("1D0H2KNjshE", "9LCjpWyQ5Zc", pow),
    SOPHY_M("88Vv-AzHVj8", "pKwslsMUmSk", fmod),
};

// ---- the track as the PS5 code asks for it --------------------------------------------------------------

struct Point {
    float x, y, z, distance;
};
struct LineObject {
    void** vtable;
    s32 count;
    s32 pad;
    Point* points;
};
struct TrackObject {
    void** vtable;
    float length;
    float pad;
    LineObject* lines[3]; // the right edge, the left edge, the centre: the order the PS5 game hands them out
};
SOPHY_SYSV float TrackLength(TrackObject* track) { return track->length; }
SOPHY_SYSV LineObject* TrackLineOf(TrackObject* track, u32 index) { return track->lines[index]; }
SOPHY_SYSV s32 LineCount(LineObject* line) { return line->count; }
SOPHY_SYSV Point LinePoint(LineObject* line, u32 index) { return line->points[index]; }
void* g_track_vtable[4] = {nullptr, nullptr, SOPHY_FN(TrackLength), SOPHY_FN(TrackLineOf)};
void* g_line_vtable[4] = {nullptr, nullptr, SOPHY_FN(LineCount), SOPHY_FN(LinePoint)};

// ---- the network -----------------------------------------------------------------------------------------

struct Tensor {
    std::vector<int> shape;
    std::vector<float> v;
    size_t Size() const { return v.size(); }
};

// NNabla's parameter file is a protocol buffer: field 200 is one parameter with its name (1), shape (20)
// and values (100).
struct Proto {
    const u8* p;
    const u8* end;
    bool ok = true;
    u64 Varint() {
        u64 r = 0;
        for (int shift = 0; p < end && shift < 64; shift += 7) {
            const u8 c = *p++;
            r |= static_cast<u64>(c & 127) << shift;
            if (c < 128) return r;
        }
        ok = false;
        return 0;
    }
    // The next field: its number, and its bytes if it has any (`value` for the others).
    bool Next(u32& field, Proto& bytes, u64& value) {
        if (!ok || p >= end) return false;
        const u64 key = Varint();
        field = static_cast<u32>(key >> 3);
        bytes = {nullptr, nullptr};
        value = 0;
        switch (key & 7) {
        case 0: value = Varint(); break;
        case 1: p += 8; break;
        case 5: p += 4; break;
        case 2: {
            const u64 n = Varint();
            if (!ok || n > static_cast<u64>(end - p)) return ok = false;
            bytes = {p, p + n};
            p += n;
            break;
        }
        default: return ok = false;
        }
        return ok && p <= end;
    }
};

class Net {
public:
    bool Load(const std::filesystem::path& file, std::string& error) {
        std::ifstream in(file, std::ios::binary | std::ios::ate);
        if (!in) return error = "cannot open the network " + file.string(), false;
        std::vector<u8> data(static_cast<size_t>(in.tellg()));
        in.seekg(0);
        in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()));
        Proto top{data.data(), data.data() + data.size()};
        u32 field;
        Proto bytes;
        u64 value;
        while (top.Next(field, bytes, value)) {
            if (field != 200 || !bytes.p) continue;
            std::string name;
            Tensor t;
            u32 f;
            Proto b;
            u64 x;
            while (bytes.Next(f, b, x)) {
                if (f == 1 && b.p) {
                    name.assign(reinterpret_cast<const char*>(b.p), b.end - b.p);
                } else if (f == 20 && b.p) {
                    u32 g;
                    Proto dims;
                    while (b.Next(g, dims, x)) {
                        if (!dims.p) continue;
                        t.shape.clear();
                        while (dims.p < dims.end && dims.ok) t.shape.push_back(static_cast<int>(dims.Varint()));
                    }
                } else if (f == 100 && b.p) {
                    t.v.resize((b.end - b.p) / 4);
                    std::memcpy(t.v.data(), b.p, t.v.size() * 4);
                }
            }
            size_t count = 1;
            for (int d : t.shape) count *= static_cast<size_t>(d);
            if (!bytes.ok || count != t.v.size()) return error = "the network's parameter " + name + " is damaged", false;
            static constexpr std::string_view prefix = "StatefulPartitionedCall/model/";
            if (const size_t at = name.find(prefix); at != std::string::npos) name.erase(at, prefix.size());
            if (const size_t at = name.find("/ReadVar"); at != std::string::npos) name.resize(at);
            weights.emplace_back(std::move(name), std::move(t));
        }
        if (!top.ok || weights.empty()) return error = "no parameters in the network " + file.string(), false;
        // Every parameter Run uses, looked up once, so a different network fails here and not in a race.
        static constexpr const char* names[] = {
            "transpose_2", "dense_36/Tensordot", "dense_36/BiasAdd", "dense_37/Tensordot", "dense_37/BiasAdd",
            "sequential_48/NNPFriendlyLayerNorm/Mul", "sequential_48/NNPFriendlyLayerNorm/Add_1",
            "sequential_49/NNPFriendlyLayerNorm/Mul", "sequential_49/NNPFriendlyLayerNorm/Add_1",
            "dense_38/MatMul", "dense_38/BiasAdd", "dense_39/MatMul", "dense_39/BiasAdd", "dense_40/MatMul",
            "dense_40/BiasAdd", "conv2d_12/Conv2D", "conv2d_12/BiasAdd", "conv2d_13/Conv2D", "conv2d_13/BiasAdd",
            "conv2d_14/Conv2D", "conv2d_14/BiasAdd", "dense_41/MatMul", "dense_41/BiasAdd", "dense_42/MatMul",
            "dense_42/BiasAdd", "dense_43/MatMul", "dense_43/BiasAdd", "dense_44/MatMul", "dense_44/BiasAdd"};
        for (const char* n : names) {
            if (!Find(n)) return error = std::string("the network has no parameter ") + n, false;
        }
        for (const auto& [name, t] : weights) {
            if (name.ends_with("CrossAttentionOpponentEncoder")) mask = &t;
        }
        if (!mask) return error = "the network has no opponent mask", false;
        const bool shapes = G("transpose_2").Size() == 4 * 32 && G("dense_36/Tensordot").shape == std::vector{6, 128} &&
                            G("dense_37/Tensordot").shape == std::vector{6, 128} &&
                            G("dense_38/MatMul").shape == std::vector{128, 128} && mask->Size() == kSlots &&
                            G("conv2d_12/Conv2D").shape.size() == 4 && G("dense_41/MatMul").shape[0] == 64 &&
                            G("dense_44/MatMul").shape.size() == 2 && G("dense_44/MatMul").shape[1] >= 2;
        if (!shapes) return error = "the network is not built as the one this was written for", false;
        return true;
    }

    /// `opponents` [cars][14][7], `obs` [cars][obs_size], `course` [cars][h][w][c], `context` [cars][context_size].
    /// `out` gets two values a car: steering change and pedal.
    bool Run(int cars, const float* opponents, const float* obs, int obs_size, const float* course, int h, int w,
             int c, const float* context, int context_size, std::vector<float>& out, std::string& error) {
        const Tensor& w39 = G("dense_39/MatMul");
        const Tensor& w42 = G("dense_42/MatMul");
        const Tensor& k12 = G("conv2d_12/Conv2D");
        if (obs_size != w39.shape[0] || c != k12.shape[1] || w < k12.shape[3] ||
            128 + w39.shape[1] + 128 + context_size != w42.shape[0]) {
            return error = "the inputs do not fit the network", false;
        }
        const int hidden = w42.shape[1];
        joined.assign(static_cast<size_t>(cars) * w42.shape[0], 0.0f);
        // The other cars: one attention layer over 14 places, 4 heads of 32.
        keys.resize(static_cast<size_t>(cars) * kSlots * 128);
        values.resize(keys.size());
        feats.resize(static_cast<size_t>(cars) * kSlots * 6);
        for (int i = 0; i < cars * kSlots; ++i) std::memcpy(&feats[i * 6], opponents + i * 7 + 1, 6 * sizeof(float));
        Affine(feats.data(), cars * kSlots, 6, G("dense_36/Tensordot"), G("dense_36/BiasAdd"), keys.data(), false);
        Affine(feats.data(), cars * kSlots, 6, G("dense_37/Tensordot"), G("dense_37/BiasAdd"), values.data(), false);
        Normalize(keys.data(), cars * kSlots, "sequential_48");
        Normalize(values.data(), cars * kSlots, "sequential_49");
        const float* query = G("transpose_2").v.data();
        const float scale = static_cast<float>(1.0 / std::sqrt(32.0));
        attended.assign(static_cast<size_t>(cars) * 128, 0.0f);
        for (int b = 0; b < cars; ++b) {
            float present = 0.0f;
            for (int j = 0; j < kSlots; ++j) present += opponents[(b * kSlots + j) * 7];
            if (!(present > 1e-4f)) continue;
            for (int head = 0; head < 4; ++head) {
                float a[kSlots];
                float top = -INFINITY;
                for (int j = 0; j < kSlots; ++j) {
                    const float* key = &keys[(static_cast<size_t>(b) * kSlots + j) * 128 + head * 32];
                    float dot = 0.0f;
                    for (int d = 0; d < 32; ++d) dot += query[head * 32 + d] * key[d];
                    a[j] = dot * scale + (1.0f - opponents[(b * kSlots + j) * 7] * mask->v[j]) * -30000.0f;
                    top = std::max(top, a[j]);
                }
                float sum = 0.0f;
                for (int j = 0; j < kSlots; ++j) sum += a[j] = std::exp(a[j] - top);
                float* to = &attended[static_cast<size_t>(b) * 128 + head * 32];
                for (int j = 0; j < kSlots; ++j) {
                    const float* value = &values[(static_cast<size_t>(b) * kSlots + j) * 128 + head * 32];
                    const float weight = a[j] / sum;
                    for (int d = 0; d < 32; ++d) to[d] += weight * value[d];
                }
            }
        }
        part.resize(static_cast<size_t>(cars) * 128);
        Affine(attended.data(), cars, 128, G("dense_38/MatMul"), G("dense_38/BiasAdd"), part.data(), false);
        Join(cars, part.data(), 128, 0);
        // The car's own state.
        wide.resize(static_cast<size_t>(cars) * w39.shape[1]);
        wide2.resize(wide.size());
        Affine(obs, cars, obs_size, w39, G("dense_39/BiasAdd"), wide.data(), true);
        Affine(wide.data(), cars, w39.shape[1], G("dense_40/MatMul"), G("dense_40/BiasAdd"), wide2.data(), true);
        Join(cars, wide2.data(), w39.shape[1], 128);
        // The track ahead: three steps of 5 points taken 3 apart, across the three lines at once in the first.
        int rows = h;
        int channels = c;
        first.resize(static_cast<size_t>(cars) * channels * rows * k12.shape[3]);
        for (int b = 0; b < cars; ++b) {
            for (int ch = 0; ch < channels; ++ch) {
                for (int r = 0; r < rows; ++r) {
                    // [channel][row][column], with only the columns the first step looks at
                    for (int col = 0; col < k12.shape[3]; ++col) {
                        first[((static_cast<size_t>(b) * channels + ch) * rows + r) * k12.shape[3] + col] =
                            course[((static_cast<size_t>(b) * h + r) * w + col) * c + ch];
                    }
                }
            }
        }
        const float* from = first.data();
        int columns = k12.shape[3];
        for (const char* name : {"conv2d_12", "conv2d_13", "conv2d_14"}) {
            const Tensor& k = G(std::string(name) + "/Conv2D");
            const Tensor& bias = G(std::string(name) + "/BiasAdd");
            if (k.shape[1] != channels || k.shape[3] != columns || rows < k.shape[2]) {
                return error = "the track input does not fit the network", false;
            }
            const int outs = k.shape[0], taps = k.shape[2];
            const int next = (rows - taps) / 3 + 1;
            std::vector<float>& to = (from == line.data()) ? line2 : line;
            to.assign(static_cast<size_t>(cars) * outs * next, 0.0f);
            for (int b = 0; b < cars; ++b) {
                for (int o = 0; o < outs; ++o) {
                    for (int r = 0; r < next; ++r) {
                        float sum = bias.v[o];
                        for (int ch = 0; ch < channels; ++ch) {
                            const float* x = from + ((static_cast<size_t>(b) * channels + ch) * rows + r * 3) * columns;
                            const float* kk = &k.v[((static_cast<size_t>(o) * channels + ch) * taps) * columns];
                            for (int t = 0; t < taps * columns; ++t) sum += x[t] * kk[t];
                        }
                        to[(static_cast<size_t>(b) * outs + o) * next + r] = std::max(sum, 0.0f);
                    }
                }
            }
            from = to.data();
            rows = next;
            channels = outs;
            columns = 1;
        }
        if (rows != 1 || channels != G("dense_41/MatMul").shape[0]) {
            return error = "the track input does not fit the network", false;
        }
        Affine(from, cars, channels, G("dense_41/MatMul"), G("dense_41/BiasAdd"), part.data(), true);
        Join(cars, part.data(), 128, 128 + w39.shape[1]);
        Join(cars, context, context_size, 128 + w39.shape[1] + 128);
        // Together.
        wide.resize(static_cast<size_t>(cars) * hidden);
        wide2.resize(wide.size());
        Affine(joined.data(), cars, w42.shape[0], w42, G("dense_42/BiasAdd"), wide.data(), true);
        Affine(wide.data(), cars, hidden, G("dense_43/MatMul"), G("dense_43/BiasAdd"), wide2.data(), true);
        const Tensor& last = G("dense_44/MatMul");
        part.resize(static_cast<size_t>(cars) * last.shape[1]);
        Affine(wide2.data(), cars, hidden, last, G("dense_44/BiasAdd"), part.data(), false);
        out.resize(static_cast<size_t>(cars) * 2);
        for (int b = 0; b < cars; ++b) {
            out[b * 2] = std::tanh(part[static_cast<size_t>(b) * last.shape[1]]);
            out[b * 2 + 1] = std::tanh(part[static_cast<size_t>(b) * last.shape[1] + 1]);
        }
        return true;
    }

private:
    static constexpr int kSlots = 14;

    const Tensor* Find(std::string_view part_of_name) const {
        for (const auto& [name, t] : weights) {
            if (name.find(part_of_name) != std::string::npos) return &t;
        }
        return nullptr;
    }
    const Tensor& G(std::string_view part_of_name) const { return *Find(part_of_name); }

    // y[rows][out] = x[rows][in] * w[in][out] + bias. One row of w at a time for all cars, so the 16 MB of a
    // large layer are read once; inputs that are zero (about half after a ReLU) cost nothing.
    static void Affine(const float* x, int rows, int in, const Tensor& w, const Tensor& bias, float* y, bool relu) {
        const int out = w.shape[1];
        for (int r = 0; r < rows; ++r) std::memcpy(y + static_cast<size_t>(r) * out, bias.v.data(), out * sizeof(float));
        for (int m = 0; m < in; ++m) {
            const float* row = &w.v[static_cast<size_t>(m) * out];
            for (int r = 0; r < rows; ++r) {
                const float a = x[static_cast<size_t>(r) * in + m];
                if (a == 0.0f) continue;
                float* to = y + static_cast<size_t>(r) * out;
                for (int n = 0; n < out; ++n) to[n] += a * row[n];
            }
        }
        if (relu) {
            for (size_t i = 0, n = static_cast<size_t>(rows) * out; i < n; ++i) y[i] = std::max(y[i], 0.0f);
        }
    }
    void Normalize(float* x, int rows, const char* layer) const {
        const Tensor& mul = G(std::string(layer) + "/NNPFriendlyLayerNorm/Mul");
        const Tensor& add = G(std::string(layer) + "/NNPFriendlyLayerNorm/Add_1");
        for (int r = 0; r < rows; ++r, x += 128) {
            double mean = 0.0, var = 0.0;
            for (int i = 0; i < 128; ++i) mean += x[i];
            mean /= 128.0;
            for (int i = 0; i < 128; ++i) var += (x[i] - mean) * (x[i] - mean);
            const float deviation = static_cast<float>(std::sqrt(var / 128.0 + 1e-3));
            for (int i = 0; i < 128; ++i) x[i] = (x[i] - static_cast<float>(mean)) / deviation * mul.v[i] + add.v[i];
        }
    }
    void Join(int cars, const float* x, int size, int at) {
        const size_t stride = joined.size() / cars;
        for (int b = 0; b < cars; ++b) std::memcpy(&joined[b * stride + at], x + static_cast<size_t>(b) * size, size * sizeof(float));
    }

    std::vector<std::pair<std::string, Tensor>> weights;
    const Tensor* mask = nullptr;
    std::vector<float> joined, keys, values, feats, attended, part, wide, wide2, first, line, line2;
};

} // namespace

// ---- the PS5 program and Sophy's agent in it -----------------------------------------------------------

struct Core::Impl {
    u8* image = nullptr;
    u8* stubs = nullptr;
    nlohmann::json description;
    Net net;
    u64 agent = 0;
    u8* states = nullptr;
    u8* specs = nullptr;
    u8* commands = nullptr;
    std::vector<float> output;
    std::vector<std::string> import_names;
    bool failed = false;

    ~Impl() {
        if (image) VirtualFree(image, 0, MEM_RELEASE);
        if (stubs) VirtualFree(stubs, 0, MEM_RELEASE);
        _aligned_free(states);
        _aligned_free(specs);
        _aligned_free(commands);
    }

    u64 At(u64 va) const { return reinterpret_cast<u64>(image) + va; }
    static u64 Al(u64 size) { return reinterpret_cast<u64>(New(size)); }

    // A call into the PS5 code. An import this file does not answer brings it back here with `failed` set;
    // the agent is of no use after that.
    u64 Call(u64 va, u64 a = 0, u64 b = 0, u64 c = 0, u64 d = 0, u64 e = 0, u64 f = 0, float x = 0.0f, u64 on_stack = 0) {
        if (failed) return 0;
        u64 arguments[8] = {a, b, c, d, e, f, on_stack, 0};
        std::memcpy(&arguments[7], &x, sizeof(x));
        g_call_thread = GetCurrentThreadId();
        const u64 result = ryty_sophy_enter(At(va), arguments, g_save);
        g_call_thread = 0;
        if (g_save[1]) return result;
        failed = true;
        return 0;
    }
    std::string TrapText() const {
        if (g_trap_import == kFault) return "a fault in the PS5 code";
        const size_t index = static_cast<size_t>(g_trap_import);
        return "the PS5 code asked for " + (index < import_names.size() ? import_names[index] : std::string("?")) +
               ", which is not answered here";
    }

    // The PS5 program's std::string: the characters (or a pointer to them from 16 on), the size at +16 and
    // the room at +24.
    static u64 String(std::string_view text) {
        const u64 s = Al(32);
        if (text.size() < 16) {
            std::memcpy(reinterpret_cast<void*>(s), text.data(), text.size());
            Put<u64>(s + 24, 15);
        } else {
            const u64 chars = Al(text.size() + 1);
            std::memcpy(reinterpret_cast<void*>(chars), text.data(), text.size());
            Put<u64>(s, chars);
            Put<u64>(s + 24, text.size());
        }
        Put<u64>(s + 16, text.size());
        return s;
    }
    static std::string ReadString(u64 s) {
        const u64 size = Get<u64>(s + 16);
        const u64 chars = Get<u64>(s + 24) < 16 ? s : Get<u64>(s);
        return {reinterpret_cast<const char*>(chars), static_cast<size_t>(size)};
    }
    static void FreeString(u64 s) {
        if (Get<u64>(s + 24) >= 16) Delete(reinterpret_cast<void*>(Get<u64>(s)));
    }
    // A std::vector<int> of the PS5 program.
    static u64 IntVector(const std::vector<int>& ids) {
        const u64 v = Al(24), p = Al(ids.size() * 4 + 4);
        std::memcpy(reinterpret_cast<void*>(p), ids.data(), ids.size() * 4);
        Put<u64>(v, p);
        Put<u64>(v + 8, p + ids.size() * 4);
        Put<u64>(v + 16, p + ids.size() * 4);
        return v;
    }
    static void FreeIntVector(u64 v) {
        Delete(reinterpret_cast<void*>(Get<u64>(v)));
        Delete(reinterpret_cast<void*>(v));
    }

    bool LoadImage(const std::filesystem::path& file, std::string& error);
    u64 Config(std::string& error);
};

bool Core::Impl::LoadImage(const std::filesystem::path& file, std::string& error) {
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    if (!in) return error = "cannot open " + file.string(), false;
    std::vector<u8> data(static_cast<size_t>(in.tellg()));
    in.seekg(0);
    in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()));
    const auto at = [&](size_t offset, size_t size) { return offset <= data.size() && size <= data.size() - offset; };
    const auto rd = [&]<typename T>(size_t offset) {
        T v{};
        if (at(offset, sizeof(T))) std::memcpy(&v, &data[offset], sizeof(T));
        return v;
    };
    // A decrypted PS5 program: a table of its pieces in the file, then the ELF header.
    size_t elf = 0;
    std::vector<std::pair<u64, u64>> piece(0x1000, {~0ull, 0});
    if (data.size() < 0x40) return error = file.string() + " is too short", false;
    if (std::memcmp(data.data(), "\x7f" "ELF", 4) != 0) {
        const u16 count = rd.operator()<u16>(0x18);
        for (u16 i = 0; i < count; ++i) {
            const u64 flags = rd.operator()<u64>(0x20 + i * 32), offset = rd.operator()<u64>(0x28 + i * 32),
                      size = rd.operator()<u64>(0x30 + i * 32);
            if (flags & 0x800) piece[(flags >> 20) & 0xfff] = {offset, size};
        }
        elf = 0x20 + count * 32;
    }
    if (!at(elf, 0x40) || std::memcmp(&data[elf], "\x7f" "ELF", 4) != 0) return error = file.string() + " is not a decrypted PS5 program", false;
    const u64 ph = elf + rd.operator()<u64>(elf + 0x20);
    const u16 ph_count = rd.operator()<u16>(elf + 0x38);
    struct Segment {
        u64 va, size, offset;
        u32 flags, type;
        bool operator<(const Segment& o) const {
            return std::tie(va, size, offset, flags, type) < std::tie(o.va, o.size, o.offset, o.flags, o.type);
        }
    };
    std::vector<Segment> segments;
    u64 dynamic = 0, dynamic_size = 0;
    for (u16 i = 0; i < ph_count; ++i) {
        const size_t p = ph + i * 56;
        if (!at(p, 56)) return error = file.string() + " is damaged", false;
        const u32 type = rd.operator()<u32>(p), flags = rd.operator()<u32>(p + 4);
        const u64 offset = rd.operator()<u64>(p + 8), va = rd.operator()<u64>(p + 16), size = rd.operator()<u64>(p + 32);
        if (type == 2) dynamic = va, dynamic_size = size;
        if ((type == 1 || type == 0x61000010 || type == 0x61000000) && size) {
            segments.push_back({va, size, i < piece.size() && piece[i].first != ~0ull ? piece[i].first : elf + offset, flags, type});
        }
    }
    std::sort(segments.begin(), segments.end());
    image = static_cast<u8*>(VirtualAlloc(nullptr, kImageSize, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!image) return error = "no memory for the PS5 program", false;
    for (const Segment& s : segments) {
        if (s.va > kImageSize || s.size > kImageSize - s.va || !at(s.offset, s.size)) return error = file.string() + " is damaged", false;
        std::memcpy(image + s.va, &data[s.offset], s.size);
    }
    data = {};
    if (kCheckValue != Fnv(image + kCheckFrom, kCheckTo - kCheckFrom)) {
        char text[40];
        std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(Fnv(image + kCheckFrom, kCheckTo - kCheckFrom)));
        return error = file.string() + " is not the PS5 game 1.71 this was written for (" + text + ")", false;
    }
    // The dynamic table: where the relocations, the symbols and their names are.
    const auto in_image = [&](u64 va, u64 size) { return va <= kImageSize && size <= kImageSize - va; };
    if (!dynamic || !in_image(dynamic, dynamic_size)) return error = "the PS5 program has no dynamic table", false;
    u64 tag[0x20] = {};
    bool seen[0x20] = {};
    for (u64 o = 0; o + 16 <= dynamic_size; o += 16) {
        const s64 t = Get<s64>(At(dynamic + o));
        if (t >= 0 && t < 0x20 && !seen[t]) seen[t] = true, tag[t] = Get<u64>(At(dynamic + o + 8));
    }
    const u64 strings = tag[5], symbols = tag[6];
    // One small piece of code for every import that is not answered: it ends the call (Trap).
    std::vector<std::pair<std::string, u64>> known;
    const auto resolve = [&](std::string_view name) -> u64 {
        for (const auto& [n, address] : known) {
            if (n == name) return address;
        }
        u64 address = 0;
        for (const Import& import : kImports) {
            if (name == import.id || name == import.name) address = reinterpret_cast<u64>(import.address);
        }
        if (!address) {
            const size_t index = import_names.size();
            if (index >= 0x4000) return 0;
            import_names.emplace_back(name);
            u8* code = stubs + index * 32;
            const u8 start[] = {0x48, 0xbf}; // mov rdi, index
            const u8 next[] = {0x48, 0xb8};  // mov rax, Trap
            const u8 jump[] = {0xff, 0xe0};  // jmp rax
            const u64 trap = reinterpret_cast<u64>(&Trap);
            std::memcpy(code, start, 2);
            std::memcpy(code + 2, &index, 8);
            std::memcpy(code + 10, next, 2);
            std::memcpy(code + 12, &trap, 8);
            std::memcpy(code + 20, jump, 2);
            address = reinterpret_cast<u64>(code);
        }
        known.emplace_back(name, address);
        return address;
    };
    static const void* handler = AddVectoredExceptionHandler(1, &FaultHandler);
    (void)handler;
    stubs = static_cast<u8*>(VirtualAlloc(nullptr, 0x4000 * 32, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!stubs) return error = "no memory for the PS5 program", false;
    const std::pair<int, int> tables[] = {{7, 8}, {0x17, 2}};
    for (const auto& [where, size] : tables) {
        if (!seen[where]) continue;
        if (!in_image(tag[where], tag[size])) return error = "the PS5 program's relocations are damaged", false;
        for (u64 o = 0; o + 24 <= tag[size]; o += 24) {
            const u64 offset = Get<u64>(At(tag[where] + o)), info = Get<u64>(At(tag[where] + o + 8));
            const s64 addend = Get<s64>(At(tag[where] + o + 16));
            if (offset >= kImageSize - 8) continue;
            if ((info & 0xffffffff) == 8) {
                Put<u64>(At(offset), At(0) + addend);
                continue;
            }
            const u64 symbol = symbols + 24 * (info >> 32);
            if (!in_image(symbol, 24)) return error = "the PS5 program's symbols are damaged", false;
            const u64 value = Get<u64>(At(symbol + 8));
            if (value) {
                Put<u64>(At(offset), At(value) + addend);
                continue;
            }
            const u64 name_at = strings + Get<u32>(At(symbol));
            if (!in_image(name_at, 48)) return error = "the PS5 program's symbols are damaged", false;
            std::string_view name(reinterpret_cast<const char*>(At(name_at)));
            name = name.substr(0, name.find('#'));
            const u64 address = resolve(name);
            if (!address) return error = "the PS5 program imports more than expected", false;
            Put<u64>(At(offset), address);
        }
    }
    for (u64 init : kStaticInit) {
        Call(init);
        failed = false; // as in the PS5 game these two may stop early; what Sophy needs is set by then
    }
    for (u64 unit : kSpeedUnits) Put<float>(At(unit), 0.27777779f);
    Put<float>(At(kMphUnit), 0.44704f);
    return true;
}

// The agent's settings object, filled from the description as the PS5 game fills it.
u64 Core::Impl::Config(std::string& error) {
    const nlohmann::json& j = description;
    const nlohmann::json empty = nlohmann::json::object();
    const nlohmann::json& l = j.contains("legacy_obs_pp_config") ? j["legacy_obs_pp_config"] : empty;
    const auto num = [](const nlohmann::json& o, const char* key, double otherwise = 0.0) {
        const auto it = o.find(key);
        if (it == o.end()) return otherwise;
        if (it->is_boolean()) return it->get<bool>() ? 1.0 : 0.0;
        if (it->is_number()) return it->get<double>();
        return otherwise;
    };
    const auto keys = [&](const char* key) {
        std::vector<std::string> r;
        if (const auto it = l.find(key); it != l.end() && it->is_array()) {
            for (const auto& k : *it) {
                if (k.is_string()) r.push_back(k.get<std::string>());
            }
        }
        return r;
    };
    const u64 c = Al(0x300);
    const auto f32 = [&](u64 o, double v) { Put<float>(c + o, static_cast<float>(v)); };
    const auto i32 = [&](u64 o, double v) { Put<s32>(c + o, static_cast<s32>(v)); };
    const auto b8 = [&](u64 o, double v) { Put<u8>(c + o, v != 0.0); };
    f32(0, num(j, "max_steering"));
    b8(4, num(j, "use_delta_steering_action"));
    b8(5, num(j, "clip_action_to_human"));
    f32(8, num(j, "steering_action_threshold_degrees"));
    b8(0xc, num(j, "use_reverse_gear"));
    f32(0x10, num(j, "reverse_threshold"));
    i32(0x14, num(j, "steer_lpf"));
    f32(0x1c, 0.05);
    f32(0x24, 0.5);
    f32(0x28, num(j, "throttle_brake_scaler"));
    b8(0x2c, 1);
    i32(0x30, num(l, "cars_per_cell"));
    i32(0x34, num(l, "cars_per_cell_back"));
    f32(0x38, num(l, "grid_forward_lookahead"));
    static constexpr std::pair<u64, const char*> flags[] = {
        {0x3c, "include_car_body_distance"}, {0x3d, "scale_pos_by_car_body_distance"}, {0x3e, "include_rot"},
        {0x40, "grid_occupied_mode"}, {0x41, "unnormalize_occupied_flag"}, {0x54, "course_points_as_separate_obs_key"},
        {0x55, "course_points_use_xyz_as_channels"}, {0x5c, "include_delta_shift_position_history"},
        {0x64, "include_delta_hit_wall_time"}, {0x65, "include_delta_dirt_course_off_time"},
        {0x66, "include_delta_course_off_penalty_time"}, {0x67, "include_delta_tire_course_off_time"},
        {0x68, "include_delta_racing_area_off_time"}, {0x69, "use_quaternion"}, {0x6a, "use_racing_area"},
        {0x71, "opponent_grid_as_separate_obs_key"}, {0x72, "include_boost_ratio_as_separate_key"},
        {0x73, "include_parameterized_as_separate_key"}, {0x74, "include_local_slope"},
        {0x75, "include_local_slope_3d"}, {0x76, "include_vehicle_attitude"}, {0x77, "include_vehicle_attitude_3d"},
        {0x79, "include_steer_clamped_by_tire"}, {0x7a, "include_is_race_starting"},
        {0x7b, "include_power_to_weight_ratio"}, {0x7c, "include_car_normalized_shift_position"},
        {0x7d, "include_car_normalized_engine_rpm"}};
    for (const auto& [o, key] : flags) b8(o, num(l, key));
    b8(0x3f, num(l, "include_gforce", 1));
    b8(0x56, num(l, "include_course_points_scaling", 1));
    b8(0x78, num(l, "include_course_v", 1));
    f32(0x44, num(l, "lookahead_interval"));
    i32(0x48, num(l, "lookahead_end"));
    i32(0x4c, num(l, "lookahead_start"));
    f32(0x50, num(l, "course_points_scaling_offset", 90.0));
    i32(0x58, num(l, "acted_steering_history_length"));
    i32(0x60, num(l, "delta_shift_position_history_length"));
    const auto ids = [&](u64 o, const std::vector<std::string>& names) {
        const u64 p = Al(names.size() * 4 + 4);
        for (size_t n = 0; n < names.size(); ++n) Put<u32>(p + n * 4, static_cast<u32>(Call(kObsKeyId, String(names[n]))));
        Put<u64>(c + o, p);
        Put<u64>(c + o + 8, p + names.size() * 4);
        Put<u64>(c + o + 16, p + names.size() * 4);
    };
    const auto parts = [&](u64 o, const std::vector<std::string>& names) {
        const u64 p = Al(names.size() * 0x20 + 0x20);
        for (size_t n = 0; n < names.size(); ++n) Call(kContextPart, p + n * 0x20, String(names[n]));
        Put<u64>(c + o, p);
        Put<u64>(c + o + 8, p + names.size() * 0x20);
        Put<u64>(c + o + 16, p + names.size() * 0x20);
    };
    ids(0x80, keys("identity_keys"));
    ids(0x98, keys("symlog_identity_keys"));
    parts(0xb0, keys("car_context_part_keys"));
    std::vector<std::string> others = keys("opp_car_context_part_keys");
    if (others.empty()) others = keys("opponent_context_part_keys");
    parts(0xc8, others);
    // "..._v9": the set of value ranges the inputs are scaled with.
    const std::string range = j.value("obs_space_range", std::string());
    const std::string version = range.substr(range.rfind('_') == std::string::npos ? 0 : range.rfind('_') + 1);
    int range_id = 0;
    if (version.size() >= 2 && version[0] == 'v') range_id = std::atoi(version.c_str() + 1) - 1;
    if (range_id < 2 || range_id > 9) return error = "the agent's value ranges (" + range + ") are not known", 0;
    i32(0xf8, range_id);
    b8(0xfd, 1);
    i32(0x128, 3);
    i32(0x12c, num(j, "min_frames_per_action", 6));
    i32(0x130, num(j, "sync_action_delay"));
    b8(0x134, num(j, "use_collision_info"));
    i32(0x14c, num(j, "slipstream_type", 1));
    i32(0x154, num(j, "virtual_boundary_version"));
    b8(0x1f8, num(j, "mask_out_all_opponents"));
    if (failed) return error = TrapText(), 0;
    return c;
}

Core::Core() : impl(std::make_unique<Impl>()) {}
Core::~Core() = default;

bool Core::Load(const std::filesystem::path& ps5, std::string& error) {
    // The agent that drives in all weather, and its network.
    const std::filesystem::path description = ps5 / "contents" / "0" / "8" / "PMRUT";
    const std::filesystem::path network = ps5 / "contents" / "9" / "M" / "6JKA3";
    std::ifstream in(description);
    if (!in) return error = "cannot open the agent's description " + description.string(), false;
    impl->description = nlohmann::json::parse(in, nullptr, false);
    if (!impl->description.is_object()) return error = description.string() + " is not a description", false;
    if (!impl->net.Load(network, error)) return false;
    if (!impl->LoadImage(ps5 / "eboot.bin", error)) return false;
    impl->states = static_cast<u8*>(New(kStateSize * kMaxCars));
    impl->specs = static_cast<u8*>(New(kSpecSize5 * kMaxCars));
    impl->commands = static_cast<u8*>(New(kCommandSize * kMaxCars));
    return impl->states && impl->specs && impl->commands;
}

bool Core::Knows(int course) const {
    // The description names a file of the drivable area for every track of the training, under the track's number.
    const auto it = impl->description.find("racingarea_data");
    return course >= 0 && it != impl->description.end() && it->is_object() && it->contains(std::to_string(course));
}

bool Core::StartRace(const Track& track, std::string& error) {
    Impl& s = *impl;
    s.agent = 0;
    s.failed = false; // a new race is a new agent, whatever stopped the last one
    if (track.right.size() < 8 || track.left.size() < 8 || track.centre.size() < 8 || !(track.length > 1.0f)) {
        return error = "the track has no lines", false;
    }
    // What is made here stays for the rest of the session: the PS5 code keeps pointers into it, and its own
    // clean-up is not known. A few hundred KB a race.
    auto* object = static_cast<TrackObject*>(New(sizeof(TrackObject)));
    object->vtable = g_track_vtable;
    object->length = track.length;
    const TrackLine* lines[3] = {&track.right, &track.left, &track.centre};
    for (int i = 0; i < 3; ++i) {
        auto* line = static_cast<LineObject*>(New(sizeof(LineObject)));
        line->vtable = g_line_vtable;
        line->count = static_cast<s32>(lines[i]->size());
        line->points = static_cast<Point*>(New(lines[i]->size() * sizeof(Point)));
        std::memcpy(line->points, lines[i]->data(), lines[i]->size() * sizeof(Point));
        object->lines[i] = line;
    }
    const u64 course = Impl::Al(0x80);
    s.Call(kCourseMake, course, reinterpret_cast<u64>(object), 1);
    const u64 config = s.Config(error);
    if (!config) return false;
    const u64 agent = Impl::Al(0x600);
    s.Call(kAgentMake, agent, config, course, 0, 0);
    if (s.failed) return error = s.TrapText(), false;
    std::memset(s.states, 0, kStateSize * kMaxCars);
    std::memset(s.specs, 0, kSpecSize5 * kMaxCars);
    std::memset(s.commands, 0, kCommandSize * kMaxCars);
    s.agent = agent;
    return true;
}

bool Core::Step(const u8* states, size_t state_stride, const u8* specs, int cars, const std::vector<int>& drive,
                u8* commands, std::string& error) {
    Impl& s = *impl;
    if (!s.agent || s.failed) return error = "no agent", false;
    if (cars < 1 || cars > kMaxCars || drive.empty()) return error = "no cars", false;
    for (int id : drive) {
        if (id < 0 || id >= cars) return error = "a car that is not in the race", false;
    }
    for (int c = 0; c < cars; ++c) {
        std::memcpy(s.states + kStateSize * c, states + state_stride * c, kStateSize);
        std::memcpy(s.specs + kSpecSize5 * c, specs + kSpecSize * c, kSpecSize);
        // What the car does now is the "command before" the PS5 code builds on: throttle, brake, steering.
        float now[3];
        std::memcpy(now, s.states + kStateSize * c + 0x164, sizeof(now));
        const float before[3] = {now[1], now[2], now[0]};
        std::memcpy(s.commands + kCommandSize * c, before, sizeof(before));
    }
    const u64 agent = s.agent;
    const u64 raws = reinterpret_cast<u64>(s.states), specs5 = reinterpret_cast<u64>(s.specs),
              cmds = reinterpret_cast<u64>(s.commands);
    s.Call(kAgentFeed, agent, cars, raws, specs5, cmds);
    if (s.failed) return error = s.TrapText(), false;
    const u64 state = Get<u64>(agent + 0xa8 + 8 * Get<u64>(agent + 0xb8));
    const u64 ids = Impl::IntVector(drive);
    s.Call(kStateFill, agent + 0xf8, state, ids);
    for (int id : drive) Put<float>(state + 0x42b0 + 4 * id, 0.0f); // "the race is starting": no
    s.Call(kStateDerive, state + 0x79c0, agent + 0xc0, cars);
    // An empty std::map<std::string, tensor*> for the inputs: its end node, then the map itself.
    const u64 head = Impl::Al(0x50), map = Impl::Al(16);
    Put<u64>(head, head);
    Put<u64>(head + 8, head);
    Put<u64>(head + 16, head);
    Put<u8>(head + 0x18, 1);
    Put<u8>(head + 0x19, 1);
    Put<u64>(map, head);
    s.Call(kObserve, agent + 0x138, state, map, ids);
    struct Input {
        const float* data = nullptr;
        std::vector<int> shape;
    } opponents, obs, course, context;
    std::vector<u64> nodes;
    if (!s.failed) {
        // Walk the tree: left +0, parent +8, right +16, "is the end node" +0x19, name +0x20, tensor +0x40.
        std::vector<u64> stack{Get<u64>(head + 8)};
        while (!stack.empty() && nodes.size() < 64) {
            const u64 node = stack.back();
            stack.pop_back();
            if (Get<u8>(node + 0x19)) continue;
            nodes.push_back(node);
            stack.push_back(Get<u64>(node));
            stack.push_back(Get<u64>(node + 16));
        }
        for (u64 node : nodes) {
            const std::string name = Impl::ReadString(node + 0x20);
            const u64 tensor = Get<u64>(node + 0x40);
            Input* to = name == "opponent_grids:0" ? &opponents : name == "obs:0" ? &obs : name == "course_points:0" ? &course : name == "car_context:0" ? &context : nullptr;
            if (!to || !tensor) continue;
            to->data = reinterpret_cast<const float*>(Get<u64>(tensor + 8));
            const u64 begin = Get<u64>(tensor + 16), end = Get<u64>(tensor + 24);
            for (u64 d = begin; d < end && to->shape.size() < 8; d += 4) to->shape.push_back(Get<s32>(d));
        }
    }
    const int n = static_cast<int>(drive.size());
    bool ok = !s.failed;
    if (!ok) {
        error = s.TrapText();
    } else if (!opponents.data || !obs.data || !course.data || !context.data || opponents.shape != std::vector{n, 14, 7} ||
               obs.shape.size() != 2 || obs.shape[0] != n || course.shape.size() != 4 || course.shape[0] != n ||
               context.shape.size() != 2 || context.shape[0] != n) {
        error = "the agent's inputs are not as expected";
        ok = false;
    } else {
        ok = s.net.Run(n, opponents.data, obs.data, obs.shape[1], course.data, course.shape[1], course.shape[2],
                       course.shape[3], context.data, context.shape[1], s.output, error);
    }
    // The map's nodes are this side's to free; the tensors belong to the agent.
    for (u64 node : nodes) {
        Impl::FreeString(node + 0x20);
        Delete(reinterpret_cast<void*>(node));
    }
    Delete(reinterpret_cast<void*>(head));
    Delete(reinterpret_cast<void*>(map));
    if (ok) {
        // The actions: all steering changes, then all pedals, then a third value that is not used.
        const u64 values = Impl::Al(static_cast<u64>(n) * 12 + 16), actions = Impl::Al(16);
        for (int i = 0; i < n; ++i) {
            Put<float>(values + 4 * i, s.output[i * 2]);
            Put<float>(values + 4 * (n + i), s.output[i * 2 + 1]);
        }
        Put<u64>(actions, values);
        Put<u64>(actions + 8, static_cast<u64>(n));
        s.Call(kAct, agent, Get<u64>(ids), Get<u64>(ids + 8), actions, raws, specs5, 0.0f, cmds);
        Delete(reinterpret_cast<void*>(values));
        Delete(reinterpret_cast<void*>(actions));
        if (s.failed) {
            error = s.TrapText();
            ok = false;
        }
    }
    Impl::FreeIntVector(ids);
    if (!ok) return false;
    for (int i = 0; i < n; ++i) std::memcpy(commands + kCommandSize * i, s.commands + kCommandSize * drive[i], kCommandSize);
    return true;
}

std::array<float, 2> Core::LastOutput(size_t i) const {
    if (i * 2 + 1 >= impl->output.size()) return {0.0f, 0.0f};
    return {impl->output[i * 2], impl->output[i * 2 + 1]};
}

} // namespace RytySophy

// Dev builds only: which code touches an address. The file named by SHADGT_VR_WATCH holds
// "<w|rw> <seconds> <hex address> [<hex address> ...]" (4-byte fields, up to four): debug registers are
// set on every thread for that long, then the file is replaced by the results.
#ifdef RYGT_VR_DEV
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>
#include <tlhelp32.h>

#include "common/types.h"

namespace Vulkan::RytyVr {
namespace {
struct Hit {
    std::atomic<u64> key{}; // code address | which address was touched << 60
    std::atomic<u32> count{};
    u64 callers[10]{};
    u64 registers[8]{};
};
Hit g_hits[256];
std::atomic<bool> g_on{};
u64 g_base{};

LONG CALLBACK OnStep(EXCEPTION_POINTERS* info) {
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    CONTEXT& c = *info->ContextRecord;
    const u64 which = c.Dr6 & 15;
    if (!which) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    c.Dr6 = 0;
    if (!g_on.load(std::memory_order_relaxed)) {
        c.Dr7 = 0;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    const u64 key = c.Rip | (which << 56);
    for (u32 i = 0, at = u32(key * 0x9e3779b97f4a7c15ull >> 56); i < 256; ++i, at = (at + 1) & 255) {
        Hit& hit = g_hits[at];
        u64 was = 0;
        if (hit.key.compare_exchange_strong(was, key)) {
            u64 frame = c.Rbp;
            for (u64& caller : hit.callers) {
                if (frame < 0x10000 || (frame & 7) || IsBadReadPtr(reinterpret_cast<void*>(frame), 16)) {
                    break;
                }
                caller = reinterpret_cast<const u64*>(frame)[1];
                frame = reinterpret_cast<const u64*>(frame)[0];
            }
            const u64 regs[8]{c.Rax, c.Rcx, c.Rdx, c.Rbx, c.Rsi, c.Rdi, c.R14, c.R15};
            std::copy(std::begin(regs), std::end(regs), hit.registers);
            was = key;
        }
        if (was == key) {
            hit.count.fetch_add(1, std::memory_order_relaxed);
            break;
        }
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}

void Arm(const std::vector<u64>& addresses, u64 control) {
    const HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 entry{sizeof(entry)};
    for (BOOL more = Thread32First(all, &entry); more; more = Thread32Next(all, &entry)) {
        if (entry.th32OwnerProcessID != GetCurrentProcessId() || entry.th32ThreadID == GetCurrentThreadId()) {
            continue;
        }
        const HANDLE thread = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE,
                                         entry.th32ThreadID);
        if (!thread) {
            continue;
        }
        alignas(16) CONTEXT c{};
        c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
        if (SuspendThread(thread) != DWORD(-1)) {
            if (GetThreadContext(thread, &c)) {
                DWORD64* const slots[4]{&c.Dr0, &c.Dr1, &c.Dr2, &c.Dr3};
                for (u32 i = 0; i < 4; ++i) {
                    *slots[i] = control && i < addresses.size() ? addresses[i] : 0;
                }
                c.Dr6 = 0;
                c.Dr7 = control;
                SetThreadContext(thread, &c);
            }
            ResumeThread(thread);
        }
        CloseHandle(thread);
    }
    CloseHandle(all);
}

void Watch(const char* path) {
    for (;; Sleep(250)) {
        std::string line;
        {
            std::ifstream in{path};
            std::getline(in, line);
        }
        std::istringstream words{line};
        std::string kind, word;
        double seconds = 0;
        if (!(words >> kind >> seconds) || (kind != "w" && kind != "rw")) {
            continue;
        }
        std::vector<u64> addresses;
        u64 control = 0;
        while (addresses.size() < 4 && words >> word) {
            const u32 i = u32(addresses.size());
            addresses.push_back(std::strtoull(word.c_str(), nullptr, 16));
            control |= (1ull << (2 * i)) | (((kind == "w" ? 1ull : 3ull) | (3ull << 2)) << (16 + 4 * i));
        }
        for (Hit& hit : g_hits) {
            hit.key = 0, hit.count = 0;
            std::fill(std::begin(hit.callers), std::end(hit.callers), 0);
        }
        g_on = true;
        Arm(addresses, control);
        Sleep(DWORD(seconds * 1000));
        Arm(addresses, 0);
        g_on = false;
        Sleep(100);
        std::ofstream out{path, std::ios::trunc};
        out << "done " << line << "\n";
        for (const Hit& hit : g_hits) {
            if (!hit.count) {
                continue;
            }
            char text[96];
            std::snprintf(text, sizeof(text), "%u x which %llu at %llx from", hit.count.load(),
                          static_cast<unsigned long long>(hit.key >> 56),
                          static_cast<unsigned long long>((hit.key & 0x00ffffffffffffffull) - g_base));
            out << text;
            for (const u64 caller : hit.callers) {
                if (caller) {
                    std::snprintf(text, sizeof(text), " %llx", static_cast<unsigned long long>(caller - g_base));
                    out << text;
                }
            }
            out << " regs";
            for (const u64 value : hit.registers) {
                std::snprintf(text, sizeof(text), " %llx", static_cast<unsigned long long>(value));
                out << text;
            }
            out << "\n";
        }
    }
}
} // namespace

void StartWatch(u8* game) {
    const char* const path = std::getenv("SHADGT_VR_WATCH");
    if (!path || !*path) {
        return;
    }
    g_base = reinterpret_cast<u64>(game);
    AddVectoredExceptionHandler(1, &OnStep);
    std::thread{Watch, path}.detach();
}
} // namespace Vulkan::RytyVr
#endif

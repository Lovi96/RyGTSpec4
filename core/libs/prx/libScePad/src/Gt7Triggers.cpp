// FEAT-GT7-256: GT7's own adaptive trigger effects, ported from the PS5 version.
//
// GT7 (CUSA24769 1.71) works out the trigger effects itself, as on PS5, and puts them in the pad
// output message it hands to its pad object (Gt7TriggerRequest.hpp). Only the PS4 pad object drops
// them. This wraps that pad object's message handler (vtable slot ELF 0x54e2b90, handler ELF
// 0x3350030): after the game's own handling, the request goes to the player's controller as the
// scePadSetTriggerEffect command PS5 GT7 would have sent, so the input bridge plays it as the game's
// own trigger command (it then takes priority over the renderer's telemetry triggers and follows the
// launcher's trigger strength).
//
// Off unless the player turns it on: Input.gt7_ps5_triggers = 1 in user\input_config\controller.json
// (the launcher's Controls page), or RYGT_GT7_PS5_TRIGGERS=1; RYGT_GT7_PS5_TRIGGERS=0 turns it off
// whatever the setting. The setting is read again once a second, so it can be changed while
// driving; turning it off hands the triggers back to the telemetry effects.
//
// The log ([gt7-triggers] lines on stderr) says whether the game fills the request at all: the
// first distinct requests, and a count of messages and active requests every 3000 messages.
// RYGT_GT7_PS5_TRIGGERS_LOG=1 logs every change of request.
//
// The converted executable keeps the title's layout at ELF address + 0x10000. The bytes are
// checked first: any other game or version is left alone.
// SPDX-License-Identifier: GPL-2.0-only
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "prx/libc/include/general/VabiMacros.hpp"
#include "prx/libScePad/include/Gt7TriggerRequest.hpp"
#include "prx/libScePad/include/PadState.hpp"

namespace {

constexpr std::uint64_t ImageOffset = 0x10000;     // converted exe RVA = ELF address + this
constexpr std::uint64_t HandlerSlot = 0x54e2b90;   // the pad class's vtable (0x54e2b78) + 0x18
constexpr std::uint64_t Handler = 0x3350030;       // the pad object's message handler
constexpr std::uint64_t Converter = 0x3371f90;     // builds the version 0x11 message
// The handler's start: cmp word [rsi], 6 / jb / lea r15, [rdi+0x20] / mov rbx, rdi / mov r14, rsi.
constexpr std::uint8_t HandlerCode[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x50,
                                        0x66, 0x83, 0x3e, 0x06, 0x72, 0x7e, 0x4c, 0x8d, 0x7f, 0x20};
// In the converter: mov word [rax], 0x11, the message version with the trigger fields.
constexpr std::uint64_t ConverterVersionStore = Converter + 0x24;
constexpr std::uint8_t ConverterVersionCode[] = {0x66, 0xc7, 0x00, 0x11, 0x00};
constexpr int PadHandleOffset = 0x54;              // the pad object's scePadOpen handle

using HandlerFn = void(APS5_VABI*)(void*, const std::uint8_t*);
HandlerFn g_original = nullptr;
int (*g_slot_of_handle)(int) = nullptr;

std::atomic<std::uint64_t> g_messages{0}, g_requests{0}, g_active{0};

bool Readable(const void* address, std::size_t size) {
    MEMORY_BASIC_INFORMATION info{};
    constexpr DWORD ReadAccess = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                                 PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return VirtualQuery(address, &info, sizeof(info)) != 0 && info.State == MEM_COMMIT &&
           (info.Protect & ReadAccess) != 0 && (info.Protect & PAGE_GUARD) == 0 &&
           static_cast<const std::uint8_t*>(address) + size <=
               static_cast<const std::uint8_t*>(info.BaseAddress) + info.RegionSize;
}

int EnvFlag(const char* name) {  // -1 unset, else 0 or 1
    const char* value = std::getenv(name);
    if (value == nullptr || value[0] == 0) return -1;
    return value[0] == '1' ? 1 : 0;
}

// Input.gt7_ps5_triggers in user\input_config\controller.json next to the exe (the launcher's
// Controls page), as written: 1 on, anything else off.
bool SettingOn() {
    wchar_t exe[MAX_PATH];
    const DWORD length = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return false;
    std::wstring path(exe, length);
    path = path.substr(0, path.find_last_of(L"\\/") + 1) + L"user\\input_config\\controller.json";
    std::string text;
    if (std::FILE* file = _wfopen(path.c_str(), L"rb")) {
        char chunk[4096];
        while (const std::size_t n = std::fread(chunk, 1, sizeof(chunk), file)) text.append(chunk, n);
        std::fclose(file);
    }
    const std::size_t key = text.find("\"gt7_ps5_triggers\"");
    if (key == std::string::npos) return false;
    const std::size_t value = text.find_first_not_of(" \t\r\n:", key + 18);
    return value != std::string::npos && (text[value] == '1' || text.compare(value, 4, "true") == 0);
}

// Whether the feature is on now: the switch, else the setting (read at most once a second).
bool Enabled() {
    static const int forced = EnvFlag("RYGT_GT7_PS5_TRIGGERS");
    if (forced >= 0) return forced == 1;
    static std::atomic<bool> on{false};
    static std::atomic<std::int64_t> next{0};
    const std::int64_t now = static_cast<std::int64_t>(GetTickCount64());
    std::int64_t due = next.load(std::memory_order_relaxed);
    if (now >= due && next.compare_exchange_strong(due, now + 1000)) on = SettingOn();
    return on.load(std::memory_order_relaxed);
}

struct SlotState {
    bool sent = false;                 // a command of ours is on the controller
    Gt7TriggerRequest::Request last;   // what was sent last
};
std::mutex g_mutex;
SlotState g_slots[PAD_MAX_PLAYERS];

void LogRequest(int slot, const Gt7TriggerRequest::Request& r, const char* why) {
    std::fprintf(stderr,
                 "[gt7-triggers] player %d %s: L2 mode %u pos %u end %u str %u freq %u | "
                 "R2 mode %u pos %u end %u str %u freq %u\n",
                 slot + 1, why, r.bytes[0], r.bytes[1], r.bytes[2], r.bytes[3], r.bytes[4], r.bytes[5],
                 r.bytes[6], r.bytes[7], r.bytes[8], r.bytes[9]);
    std::fflush(stderr);
}

// Up to 40 distinct requests are logged whatever the switches, so a log shows what the game sends.
void LogDistinct(int slot, const Gt7TriggerRequest::Request& request) {
    static Gt7TriggerRequest::Request seen[40];
    static int count = 0;
    for (int i = 0; i < count; ++i)
        if (seen[i] == request) return;
    if (count >= 40) return;
    seen[count++] = request;
    LogRequest(slot, request, "new request");
}

void Handle(void* self, const std::uint8_t* message) {
    const std::uint64_t messages = ++g_messages;
    Gt7TriggerRequest::Request request;
    const bool has = Gt7TriggerRequest::Read(message, request);
    if (has) {
        ++g_requests;
        if (request.Active()) ++g_active;
    }
    if (messages % 3000 == 0) {
        std::fprintf(stderr, "[gt7-triggers] %llu pad messages, %llu with trigger fields, %llu with an "
                             "effect; PS5 triggers %s\n",
                     static_cast<unsigned long long>(messages), static_cast<unsigned long long>(g_requests.load()),
                     static_cast<unsigned long long>(g_active.load()), Enabled() ? "on" : "off");
        std::fflush(stderr);
    }
    int handle = 0;
    std::memcpy(&handle, static_cast<const std::uint8_t*>(self) + PadHandleOffset, sizeof(handle));
    const int slot = g_slot_of_handle ? g_slot_of_handle(handle) : -1;
    if (slot < 0 || slot >= PAD_MAX_PLAYERS) return;

    std::lock_guard lock(g_mutex);
    SlotState& state = g_slots[slot];
    if (!Enabled()) {
        if (state.sent) {
            Pad::ClearTriggerCommands(slot);
            state = SlotState{};
            std::fprintf(stderr, "[gt7-triggers] player %d: off, triggers back to the telemetry effects\n", slot + 1);
            std::fflush(stderr);
        }
        return;
    }
    if (!has) return;
    LogDistinct(slot, request);
    // Until the game asks for an effect, the telemetry triggers keep the controller: a game that
    // never fills the request (all off) is not left with dead triggers.
    if (!state.sent && !request.Active()) return;
    if (state.sent && request == state.last) return;
    static const bool log = EnvFlag("RYGT_GT7_PS5_TRIGGERS_LOG") == 1;
    if (log) LogRequest(slot, request, "sends");
    std::uint8_t left[Gt7TriggerRequest::CommandSize], right[Gt7TriggerRequest::CommandSize];
    Gt7TriggerRequest::Commands(request, left, right);
    Pad::SetTriggerCommand(slot, 0, left);
    Pad::SetTriggerCommand(slot, 1, right);
    state.sent = true;
    state.last = request;
}

void APS5_VABI HandlerHook(void* self, const std::uint8_t* message) {
    g_original(self, message);
    if (self != nullptr && message != nullptr) Handle(self, message);
}

}  // namespace

void Pad::InstallGt7Triggers(int (*slotOfHandle)(int)) {
    static std::once_flag once;
    std::call_once(once, [slotOfHandle] {
        auto* base = reinterpret_cast<std::uint8_t*>(GetModuleHandleA(nullptr));
        auto* slot = reinterpret_cast<HandlerFn*>(base + ImageOffset + HandlerSlot);
        auto* handler = base + ImageOffset + Handler;
        auto* version = base + ImageOffset + ConverterVersionStore;
        if (!Readable(handler, sizeof(HandlerCode)) ||
            std::memcmp(handler, HandlerCode, sizeof(HandlerCode)) != 0 ||
            !Readable(version, sizeof(ConverterVersionCode)) ||
            std::memcmp(version, ConverterVersionCode, sizeof(ConverterVersionCode)) != 0 ||
            !Readable(slot, sizeof(*slot)) || reinterpret_cast<std::uint8_t*>(*slot) != handler) {
            return;  // not GT7 1.71
        }
        DWORD protection = 0;
        if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protection)) return;
        g_slot_of_handle = slotOfHandle;
        g_original = *slot;
        *slot = &HandlerHook;
        DWORD ignored = 0;
        VirtualProtect(slot, sizeof(*slot), protection, &ignored);
        std::fprintf(stderr, "[gt7-triggers] FEAT-GT7-256: pad message hook installed; PS5 trigger "
                             "effects %s (Controls page or RYGT_GT7_PS5_TRIGGERS)\n",
                     Enabled() ? "on" : "off");
        std::fflush(stderr);
    });
}

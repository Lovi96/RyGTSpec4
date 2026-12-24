// SPDX-License-Identifier: GPL-2.0-or-later
// FEAT-GT7-793: ryty_rig.h.
#include <winsock2.h>
#include <ws2tcpip.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <random>
#include <string>
#include <thread>

#include "common/types.h"
#include "ryty_rig.h"
#include "ryty_rig_core.h"
#include "ryty_gpu/ryty_vr_places.h"

namespace RytyRig {
namespace {

using Clock = std::chrono::steady_clock;
double Now() { return std::chrono::duration<double>(Clock::now().time_since_epoch()).count(); }

std::string Setting(const char* name) {
    const char* value = std::getenv(name);
    return value && std::strcmp(value, "0") != 0 ? value : "";
}

// FEAT-GT7-821: 1.73 has the code this file changes elsewhere. Any other version: 1.71's places, whose
// check fails there.
bool Is173() { return Vulkan::RytyVr::Places::Running() == Vulkan::RytyVr::Places::Update::V173; }

// ---- The latest packet, from the game's thread ----

struct Latest {
    Packet packet{};
    Aids aids;
    double time{};
    u64 count{};
};
std::mutex g_mutex;
Latest g_latest;
// One thread for each program: Tuner may keep its own waiting, the wind must not wait with it.
struct Worker {
    HANDLE fresh{}, done{};
};
std::array<Worker, 2> g_workers; // SimHub, Tuner
std::atomic<bool> g_on{}, g_stop{};
std::FILE* g_trace{};

// ---- SimHub ----

class SimHubSender {
public:
    void Start(const std::string& setting) {
        const int port = std::atoi(setting.c_str());
        to.sin_family = AF_INET;
        to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        to.sin_port = htons(port > 1 && port < 65536 ? static_cast<u16>(port) : SimHub::DefaultPort);
        std::random_device random;
        make.seed((u64{random()} << 32) ^ random());
        session.emitter = make() | 1;
        session.id = make() | 1;
        socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (socket == INVALID_SOCKET) return;
        std::fprintf(stderr, "[rig] SimHub gets the car's data on UDP %u\n", ntohs(to.sin_port));
    }
    void Send(const Car& car, const Motion& motion, double now) {
        if (socket == INVALID_SOCKET) return;
        if (motion.sessions != seen) {
            seen = motion.sessions;
            session.id = make() | 1;
            session.seconds = 0;
        }
        if (car.Driving() && now > last) session.seconds += std::min(now - last, 0.25);
        last = now;
        session.jumps = motion.jumps;
        ++session.packets;
        const auto data = SimHub::Datagram(car, session);
        ::sendto(socket, reinterpret_cast<const char*>(data.data()), static_cast<int>(data.size()), 0,
                 reinterpret_cast<const sockaddr*>(&to), sizeof(to));
    }

private:
    SOCKET socket = INVALID_SOCKET;
    sockaddr_in to{};
    SimHub::Session session;
    std::mt19937_64 make;
    u32 seen{};
    double last{};
};

// ---- Simucube Tuner ----

class View {
public:
    ~View() { Close(); }
    bool Open(const char* name, std::size_t bytes) {
        Close();
        handle = OpenFileMappingA(FILE_MAP_READ, FALSE, name);
        if (!handle) return false;
        data = static_cast<const u8*>(MapViewOfFile(handle, FILE_MAP_READ, 0, 0, bytes));
        size = data ? bytes : 0;
        if (!data) Close();
        return data != nullptr;
    }
    void Close() {
        if (data) UnmapViewOfFile(data);
        if (handle) CloseHandle(handle);
        data = nullptr;
        handle = nullptr;
        size = 0;
    }
    const u8* data{};
    std::size_t size{};

private:
    HANDLE handle{};
};

class TunerSender {
public:
    void Start(const std::string& setting) {
        name = setting == "1" ? ScApi::CoreName : setting;
        no_revs = !Setting("RYGT_RIG_PEDAL_NO_REVS").empty();
        if (no_revs) std::fprintf(stderr, "[rig] Simucube Tuner gets no engine revs\n");
    }
    void Send(Car car, double now) {
        if (no_revs) car.rpm = 0; // FEAT-GT7-850: as at rest: no engine rumble, whatever the pedal's profile says
        if (tcp != INVALID_SOCKET && now >= next_look) {
            next_look = now + 0.5;
            if (!Alive()) {
                std::fprintf(stderr, "[rig] Simucube Tuner went away\n");
                Close();
                next_try = now + 2;
            } else if (ScApi::Definitions(values.data, values.size).size() != known) {
                Group();
            }
        }
        if (tcp == INVALID_SOCKET) {
            if (now < next_try) return;
            next_try = now + 4;
            if (!Connect()) {
                Close();
                return;
            }
        }
        if (group.Count()) Act(group.Update(controller, car));
    }
    void End() {
        if (tcp == INVALID_SOCKET) return;
        if (group.Count()) {
            for (int i = 0; i < 3; ++i) Act(group.Update(controller, Car{}));
            Act(ScApi::Group::Remove(controller));
        }
        Close();
    }

private:
    std::string name;
    View core, session, values;
    SOCKET tcp = INVALID_SOCKET, udp = INVALID_SOCKET;
    sockaddr_in udp_to{};
    u16 controller{};
    u32 session_id{};
    ScApi::Group group;
    std::size_t known{};
    double next_try{}, next_look{};
    bool refused{}, no_revs{};

    void Close() {
        if (tcp != INVALID_SOCKET) closesocket(tcp);
        if (udp != INVALID_SOCKET) closesocket(udp);
        tcp = udp = INVALID_SOCKET;
        values.Close();
        session.Close();
        core.Close();
        group = {};
        known = 0;
    }
    void Act(const std::vector<u8>& data) {
        ::sendto(udp, reinterpret_cast<const char*>(data.data()), static_cast<int>(data.size()), 0,
                 reinterpret_cast<const sockaddr*>(&udp_to), sizeof(udp_to));
    }
    void Group() {
        const auto definitions = ScApi::Definitions(values.data, values.size);
        known = definitions.size();
        group.Set(definitions);
        if (group.Count()) Act(group.Register(controller));
    }
    bool Alive() {
        if (Read<u32>(core.data, 8) != session_id || Read<u32>(session.data, 8) != ScApi::SessionActive)
            return false;
        // Nothing is asked after the registration: what comes is thrown away, an end is an end.
        char waste[512];
        for (;;) {
            fd_set set;
            FD_ZERO(&set);
            FD_SET(tcp, &set);
            timeval none{};
            if (select(0, &set, nullptr, nullptr, &none) <= 0) return true;
            if (recv(tcp, waste, sizeof(waste), 0) <= 0) return false;
        }
    }
    static bool Path(const u8* text, std::string& out) {
        const auto* c = reinterpret_cast<const char*>(text);
        if (!std::memchr(c, 0, 64)) return false;
        out = c;
        return !out.empty();
    }
    bool Connect() {
        // The core block names the session's block; an odd or moved revision: it is being written.
        if (!core.Open(name.c_str(), ScApi::CoreSize)) return false;
        const u32 revision = Read<u32>(core.data, 4);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (revision & 1 || Read<u32>(core.data, 0) >> 16 || Read<u32>(core.data, 20) != ScApi::Active)
            return false;
        session_id = Read<u32>(core.data, 8);
        const u32 size = Read<u32>(core.data, 16);
        std::string path;
        if (!Path(core.data + 24, path) || size < 152 || size > (1u << 24)) return false;
        std::atomic_thread_fence(std::memory_order_acquire);
        if (Read<u32>(core.data, 4) != revision || !session.Open(path.c_str(), size)) return false;
        const u8* s = session.data;
        if (Read<u32>(s, 0) >> 16 || Read<u32>(s, 4) != session_id || Read<u32>(s, 8) != ScApi::SessionActive ||
            Read<u32>(s, 68) >> 16)
            return false;
        const u32 count = Read<u16>(s, 116), stride = Read<u16>(s, 118);
        const s32 offset = Read<s32>(s, 120);
        if (stride < 76 || offset < 0 || u64(offset) + u64{count} * stride > size) return false;
        bool found = false;
        for (u32 i = 0; i < count && !found; ++i) {
            const u8* r = s + offset + i * stride;
            if (Read<u32>(r, 0) != ScApi::TelemetryBlock || Read<u32>(r, 4) >> 16) continue;
            const u32 bytes = Read<u32>(r, 8);
            found = Path(r + 12, path) && bytes >= 32 && bytes <= (1u << 26) && values.Open(path.c_str(), bytes);
        }
        if (!found) return false;

        // Only this PC: both addresses are Tuner's own.
        if (s[40] != 127 || s[88] != 127) return false;
        sockaddr_in to{};
        to.sin_family = AF_INET;
        std::memcpy(&to.sin_addr, s + 40, 4);
        to.sin_port = htons(Read<u16>(s, 44));
        udp_to = to;
        std::memcpy(&udp_to.sin_addr, s + 88, 4);
        udp_to.sin_port = htons(Read<u16>(s, 92));
        tcp = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        udp = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (tcp == INVALID_SOCKET || udp == INVALID_SOCKET) return false;
        const DWORD wait = 1000;
        setsockopt(tcp, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&wait), sizeof(wait));
        setsockopt(tcp, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&wait), sizeof(wait));
        if (connect(tcp, reinterpret_cast<const sockaddr*>(&to), sizeof(to)) != 0) return false;
        const auto command = ScApi::RegisterCommand();
        if (send(tcp, reinterpret_cast<const char*>(command.data()), static_cast<int>(command.size()), 0) !=
            static_cast<int>(command.size()))
            return false;
        std::vector<u8> answer(65536);
        std::size_t have = 0, want = 4;
        while (have < want) {
            const int n = recv(tcp, reinterpret_cast<char*>(answer.data() + have), static_cast<int>(want - have), 0);
            if (n <= 0) return false;
            have += static_cast<std::size_t>(n);
            if (have == 4) {
                const s32 total = Read<s32>(answer.data(), 0);
                if (total < 5 || static_cast<std::size_t>(total) > answer.size()) return false;
                want = static_cast<std::size_t>(total);
            }
        }
        ScApi::Registered got;
        if (!ScApi::Walk(answer.data(), want, got) || got.result != 0 || got.controller <= 0 ||
            got.controller > 0xffff || !got.telemetry) {
            if (!refused) std::fprintf(stderr, "[rig] Simucube Tuner refused the car's data (%d)\n", got.result);
            refused = true;
            return false;
        }
        refused = false;
        controller = static_cast<u16>(got.controller);
        Group();
        std::fprintf(stderr, "[rig] Simucube Tuner gets %zu of the car's values\n", group.Count());
        return true;
    }
};

// ---- The threads that send ----

template <class Send, class End>
void Loop(const Worker& worker, Send send, End end) {
    Latest latest;
    Motion motion;
    Car car;
    double sent = 0;
    while (!g_stop) {
        WaitForSingleObject(worker.fresh, 50);
        const u64 before = latest.count;
        {
            std::lock_guard lock(g_mutex);
            latest = g_latest;
        }
        const double now = Now();
        const bool fresh = latest.count != before;
        if (fresh) {
            Car next;
            if (Decode(latest.packet.data(), next, latest.aids)) {
                motion.Update(next, latest.time);
                car = next;
            } else {
                car.loading = true; // a packet that makes no sense: rest until the next good one
            }
        } else if (now - latest.time > 0.25) {
            // The game loads or hangs: the rig rests; after a while it is no race any more.
            car.loading = true;
            if (now - latest.time > 5 && car.on_track) {
                car.on_track = false;
                motion.Update(car, now);
            }
        }
        if (!fresh && now - sent < 0.1) continue;
        sent = now;
        send(car, motion, now);
    }
    end(motion);
}

void Run(std::size_t which, std::string setting) {
    const Worker& worker = g_workers[which];
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data) == 0) {
        if (which == 0) {
            SimHubSender sender;
            sender.Start(setting);
            Loop(worker, [&](const Car& car, const Motion& motion, double now) { sender.Send(car, motion, now); },
                 [&](const Motion& motion) { for (int i = 0; i < 5; ++i) sender.Send(Car{}, motion, Now()); });
        } else {
            TunerSender sender;
            sender.Start(setting);
            Loop(worker, [&](const Car& car, const Motion&, double now) { sender.Send(car, now); },
                 [&](const Motion&) { sender.End(); });
        }
    }
    SetEvent(worker.done);
}

// ---- The game's own word on ABS ----
// Its traction control reading goes into the packet (flag 0x800, state 2: at work); the ABS one stands
// beside it in the car's class but is left out. The update picks the player's car and asks it for the
// first at one place (InstallAbs): the second is asked there too.
int g_tcs_slot = 0x270; // the ABS one is the next, then two for the trace; 1.73: 0x280 (FEAT-GT7-821)
using CarReading = int(PS4_SYSV_ABI*)(void*);
u8* g_base{};
Aids g_aids;
u8 g_raw_aids[4]{};

int PS4_SYSV_ABI AskCar(void* car) {
    const u8* const table = Read<u8*>(static_cast<const u8*>(car), 0);
    const auto ask = [&](int slot) { return Read<CarReading>(table, slot)(car); };
    const int state = ask(g_tcs_slot);
    g_aids.abs = ask(g_tcs_slot + 8);
    if (g_trace) {
        g_raw_aids[0] = static_cast<u8>(state);
        g_raw_aids[1] = static_cast<u8>(g_aids.abs);
        g_raw_aids[2] = static_cast<u8>(ask(g_tcs_slot + 0x10));
        g_raw_aids[3] = static_cast<u8>(ask(g_tcs_slot + 0x18));
        static const u8* known{};
        if (table != known) {
            known = table;
            std::fprintf(stderr, "[rig] the car's class: %llx, ABS from %llx\n",
                         static_cast<unsigned long long>(table - g_base),
                         static_cast<unsigned long long>(Read<u8*>(table, g_tcs_slot + 8) - g_base));
        }
    }
    return state;
}

bool Is(const u8* at, std::initializer_list<u8> bytes) {
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(at, &info, sizeof(info)) || info.State != MEM_COMMIT ||
        info.Protect & (PAGE_NOACCESS | PAGE_GUARD) ||
        at + bytes.size() > static_cast<const u8*>(info.BaseAddress) + info.RegionSize)
        return false;
    return std::memcmp(at, bytes.begin(), bytes.size()) == 0;
}

template <class T>
bool Write(u8* at, T value) {
    DWORD old;
    if (!VirtualProtect(at, sizeof(value), PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(at, &value, sizeof(value));
    VirtualProtect(at, sizeof(value), old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, sizeof(value));
    return true;
}

void InstallAbs(u8* base) {
    g_base = base;
    if (Is173()) g_tcs_slot = 0x280;
    u8* const call = base + (Is173() ? 0x1b2c663 : 0x1d11883); // call [rax+g_tcs_slot], six bytes
    if (!Is(call, {0xff, 0x90, static_cast<u8>(g_tcs_slot & 255), 0x02, 0, 0, 0x31, 0xc9, 0x83, 0xf8, 0x02})) {
        std::fputs("[rig] the ABS state was not found: it is judged by the wheels\n", stderr);
        return;
    }
    // A jump to AskCar within the call's reach.
    u8* stub{};
    for (u64 at = reinterpret_cast<u64>(base) - 0x10000, tries = 0; !stub && tries < 0x4000; ++tries, at -= 0x10000)
        stub = static_cast<u8*>(VirtualAlloc(reinterpret_cast<void*>(at), 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!stub) return;
    constexpr u8 Jump[] = {0xff, 0x25, 0, 0, 0, 0}; // jmp [rip]
    const auto target = reinterpret_cast<u64>(&AskCar);
    std::memcpy(stub, Jump, sizeof(Jump));
    std::memcpy(stub + sizeof(Jump), &target, sizeof(target));
    FlushInstructionCache(GetCurrentProcess(), stub, 16);
    std::array<u8, 6> code{0xe8, 0, 0, 0, 0, 0x90}; // call stub; nop
    const s32 rel = static_cast<s32>(stub - (call + 5));
    std::memcpy(code.data() + 1, &rel, sizeof(rel));
    Write(call, code);
}

// Tests: the game's own ports for these programs moved by so many, so that no real belt, seat or fan
// hears a race nobody drives. The two it listens on, then the two it answers to.
bool MovePorts(u8* base, int by) {
    constexpr struct {
        u32 at[2]; // 1.71, 1.73
        u8 code;
        u16 port;
    } Places[] = {{{0x1d13eb2, 0x1b2ec92}, 0xbe, 33739},
                  {{0x1d13ee1, 0x1b2ecc1}, 0xbe, 33741},
                  {{0x1d13f66, 0x1b2ed46}, 0xba, 33740},
                  {{0x1d13f86, 0x1b2ed66}, 0xba, 33742}};
    const int version = Is173() ? 1 : 0;
    for (const auto& p : Places)
        if (!Is(base + p.at[version], {p.code, static_cast<u8>(p.port & 255), static_cast<u8>(p.port >> 8), 0, 0}))
            return false;
    for (const auto& p : Places)
        if (!Write(base + p.at[version] + 1, static_cast<u32>(p.port + by))) return false;
    return true;
}

} // namespace

void Install(u8* base) {
    const std::string ports = Setting("RYGT_RIG_PORTS");
    std::string simhub = Setting("RYGT_RIG_SIMHUB"), pedal = Setting("RYGT_RIG_PEDAL");
    const std::string trace = Setting("RYGT_RIG_TRACE");
    if (!ports.empty()) {
        const int by = std::atoi(ports.c_str());
        const bool moved = by >= 100 && by <= 30000 && MovePorts(base, by); // less would meet a real pair
        std::fprintf(stderr, moved ? "[rig] test: the game's data ports are moved by %d\n"
                                   : "[rig] test: the game's data ports could NOT be moved by %d\n", by);
        if (!moved) {
            std::fflush(stderr);
            TerminateProcess(GetCurrentProcess(), 3); // rather no test than one that moves the rig
        }
        // A test never reaches the real programs: only a port or a name of its own.
        const int port = std::atoi(simhub.c_str());
        if (port < 1024 || port > 65535 || port == SimHub::DefaultPort) simhub.clear();
        if (!pedal.starts_with("$rygt-test")) pedal.clear();
    }
    if (simhub.empty() && pedal.empty() && trace.empty()) return;
    if (!trace.empty()) g_trace = std::fopen(trace.c_str(), "wb");
    InstallAbs(base);
    g_on = true;
    const std::array settings{simhub, pedal};
    for (std::size_t i = 0; i < settings.size(); ++i) {
        if (settings[i].empty()) continue;
        Worker& worker = g_workers[i];
        worker.fresh = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        worker.done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (worker.fresh && worker.done) std::thread(Run, i, settings[i]).detach();
    }
}

void BeforeUpdate() {
    if (!g_on.load(std::memory_order_relaxed)) return;
    g_aids = {};
}

void Publish(const u8* packet) {
    if (!g_on.load(std::memory_order_relaxed)) return;
    const double now = Now();
    {
        std::lock_guard lock(g_mutex);
        std::memcpy(g_latest.packet.data(), packet, PacketSize);
        g_latest.aids = g_aids;
        g_latest.time = now;
        ++g_latest.count;
    }
    for (const Worker& worker : g_workers)
        if (worker.fresh) SetEvent(worker.fresh);
    if (g_trace) {
        std::fwrite(&now, sizeof(now), 1, g_trace);
        std::fwrite(g_raw_aids, sizeof(g_raw_aids), 1, g_trace);
        std::fwrite(packet, PacketSize, 1, g_trace);
    }
}

void Stop() {
    if (!g_on.exchange(false)) return;
    g_stop = true;
    for (const Worker& worker : g_workers)
        if (worker.fresh) SetEvent(worker.fresh);
    for (const Worker& worker : g_workers)
        if (worker.fresh && worker.done) WaitForSingleObject(worker.done, 400);
}

} // namespace RytyRig

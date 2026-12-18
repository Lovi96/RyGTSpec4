#ifndef CORE_LIBS_PRX_LIBC_INCLUDE_WINDOWSMAPPINGS_HPP
#define CORE_LIBS_PRX_LIBC_INCLUDE_WINDOWSMAPPINGS_HPP

#ifdef _WIN32
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <map>
#include <set>
#include <memory>
#include <limits>
#include <utility>
#include <vector>
#include <stdexcept>
#include <string>
#include <system_error>
#include "MappingDiagnostics.hpp"

namespace GuestArena {

class WindowsMappings {
public:
    static WindowsMappings& Get() {
        static WindowsMappings mappings;
        return mappings;
    }

    bool Reserve(void* address, std::size_t bytes) {
        Lock lock(*this);
        return reserve(reinterpret_cast<std::uintptr_t>(address), bytes);
    }

    // Protect the free parts of a guest window before host drivers initialize.
    // Existing foreign mappings remain foreign and cannot be reset or replaced.
    bool ReserveAvailable(std::uintptr_t first, std::uintptr_t end) {
        Lock lock(*this);
        for (auto cursor = first; cursor < end;) {
            const auto memory = query(cursor);
            const auto stop = std::min(end, reinterpret_cast<std::uintptr_t>(memory.BaseAddress) + memory.RegionSize);
            if (memory.State == MEM_FREE && !reserve(cursor, stop - cursor)) return false;
            cursor = stop;
        }
        return true;
    }
    // NVIDIA's Vulkan/CUDA interop needs low virtual addresses of its own.
    // Search both guest-owned placeholders and currently free host ranges.
    void* FindAndReserve(std::uintptr_t first, std::uintptr_t end, std::size_t bytes, std::size_t alignment) {
        Lock lock(*this);
        if (bytes == 0 || alignment == 0 || (alignment & (alignment - 1)) != 0) return nullptr;
        unsigned retries = 0;
        auto candidate = alignUp(first, alignment);
        while (candidate < end && bytes <= end - candidate) {
            const auto stop = candidate + bytes;
            auto cursor = candidate;
            while (cursor < stop) {
                const auto ownedEnd = reservationEnd(cursor);
                if (ownedEnd > cursor) {
                    cursor = std::min(stop, ownedEnd);
                    continue;
                }
                const auto memory = query(cursor);
                const auto regionEnd = reinterpret_cast<std::uintptr_t>(memory.BaseAddress) + memory.RegionSize;
                if (memory.State != MEM_FREE) {
                    candidate = alignUp(regionEnd, alignment);
                    break;
                }
                cursor = std::min(stop, regionEnd);
            }
            if (cursor < stop) continue;
            if (reserve(candidate, bytes)) return reinterpret_cast<void*>(candidate);
            if (++retries == 8) return nullptr;
            candidate = alignUp(candidate + allocationGranularity, alignment);
        }
        return nullptr;
    }

    void Commit(void* address, std::size_t bytes, DWORD protection, std::size_t granule, bool watched) {
        Lock lock(*this);
        carve_next = carve_end = 0; // PERF-GT7-093: placeholders may change
        requireOwned(reinterpret_cast<std::uintptr_t>(address), bytes);
        const auto end = reinterpret_cast<std::uintptr_t>(address) + bytes;
        for (auto cursor = reinterpret_cast<std::uintptr_t>(address); cursor < end;) {
            const auto memory = query(cursor);
            const auto stop = std::min(end, reinterpret_cast<std::uintptr_t>(memory.BaseAddress) + memory.RegionSize);
            if (memory.State == MEM_RESERVE) {
                const auto limit = std::min(end, cursor + granule);
                auto placeholderEnd = stop;
                while (placeholderEnd < limit) {
                    const auto next = query(placeholderEnd);
                    if (next.State != MEM_RESERVE) break;
                    placeholderEnd = reinterpret_cast<std::uintptr_t>(next.BaseAddress) + next.RegionSize;
                }
                const auto size = std::min(limit, placeholderEnd) - cursor;
                reset(cursor, size);
                const DWORD flags = MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER | (watched ? MEM_WRITE_WATCH : 0);
                if (!allocate(GetCurrentProcess(), reinterpret_cast<void*>(cursor), size, flags, protection, nullptr, 0)) fail("replace guest placeholder with private memory");
                cursor += size;
            } else {
                if (memory.State != MEM_COMMIT) throw std::runtime_error("guest memory is not committed");
                const auto mapped = views.find(cursor & ~(pageBytes - 1));
                if (mapped != views.end()) {
                    mapped->second.protection = protection;
                    mapped->second.armed = false;
                    invalidate(*mapped->second.page);
                }
                DWORD previous;
                if (!MappingDiagnostics::Measure(MappingDiagnostics::Protect, [&] { return VirtualProtect(reinterpret_cast<void*>(cursor), stop - cursor, protection, &previous); })) fail("protect guest memory");
                cursor = stop;
            }
        }
    }

    void Reset(void* address, std::size_t bytes) {
        MappingDiagnostics::Scope diagnostic(mapping_diagnostic, 2, reinterpret_cast<std::uintptr_t>(address), bytes);
        Lock lock(*this);
        carve_next = carve_end = 0; // PERF-GT7-093: placeholders may change
        diagnostic.Locked();
        reset(reinterpret_cast<std::uintptr_t>(address), bytes);
    }

    // PERF-RT-160 (RYGT_MAPPING_SECTION_CACHE=0 off): a section its owner keeps open until it calls
    // ForgetSection is duplicated once, here, and each map of it shares that copy. Without it each
    // map duplicated the section (a wineserver call, 13-23 µs under Wine) and the view's release
    // closed it: GT7 maps 240-840 pages of 64 KB in one track-streaming stutter.
    void RememberSection(HANDLE source) {
        if (!remember_sections || !source) return;
        Lock lock(*this);
        if (remembered_sections.count(source)) return;
        HANDLE duplicate = nullptr;
        if (!DuplicateHandle(GetCurrentProcess(), source, GetCurrentProcess(), &duplicate, 0, FALSE, DUPLICATE_SAME_ACCESS)) return; // maps duplicate it as before
        try {
            remembered_sections.emplace(source, std::make_shared<Section>(duplicate));
        } catch (...) {
            CloseHandle(duplicate);
        }
    }

    // Before the owner closes the section (its handle value may then name another object). Views
    // of it keep the copy until they go.
    void ForgetSection(HANDLE source) {
        Lock lock(*this);
        remembered_sections.erase(source);
    }

    void Map(void* address, std::size_t bytes, HANDLE section, std::uint64_t offset, DWORD protection) {
        MappingDiagnostics::Scope diagnostic(mapping_diagnostic, 1, reinterpret_cast<std::uintptr_t>(address), bytes);
        Lock lock(*this);
        diagnostic.Locked();
        auto cursor = reinterpret_cast<std::uintptr_t>(address);
        // RyGT7: GT7 maps thousands of 64 KB pages of direct memory at the start of a race, each into
        // free placeholder space. Then one query, at most two placeholder splits, the map and the
        // protection suffice; reset() and split() would query the same placeholder about ten times.
        const bool placeholder = carvePlaceholder(cursor, bytes);
        if (!placeholder) reset(cursor, bytes);
        const auto owned = KeepSection(section);
        // RyGT: the whole range as one view (one placeholder replaced, one protection call). Mapping
        // 16 KB at a time took five or six Windows calls per page, and GT Sport maps hundreds of MB
        // while it streams a track: up to seconds of stalls on Nurburgring 24h. reset() splits a
        // view again when only part of it is released or remapped later.
        // FIX-GT7-105: as views of at most viewChunk bytes (see mapViews).
        bool whole = false;
        if (bytes > pageBytes) {
            if (!placeholder && !reuse_region_queries) split(cursor, bytes);
            whole = mapViews(section, cursor, offset, bytes, protection);
        }
        for (std::size_t done = 0; done < bytes; done += pageBytes) {
            void* page = reinterpret_cast<void*>(cursor + done);
            if (!whole) {
                if (!reuse_region_queries || bytes != pageBytes) split(cursor + done, pageBytes);
                if (!MappingDiagnostics::Measure(MappingDiagnostics::MapView, [&] { return map(section, GetCurrentProcess(), page, offset + done, pageBytes, MEM_REPLACE_PLACEHOLDER, PAGE_EXECUTE_READWRITE, nullptr, 0); })) fail("map shared guest page");
                DWORD previous;
                if (!MappingDiagnostics::Measure(MappingDiagnostics::Protect, [&] { return VirtualProtect(page, pageBytes, protection, &previous); })) fail("protect shared guest page");
            }
            MappingDiagnostics::Interval metadata_time(MappingDiagnostics::Metadata);
            const auto key = std::make_pair(reinterpret_cast<std::uintptr_t>(section), offset + done);
            auto shared = physical[key].lock();
            if (!shared) {
                shared = std::make_shared<SharedPage>();
                physical[key] = shared;
            }
            const auto base = cursor + done;
            shared->aliases.push_back(base);
            const auto native = whole ? viewBounds(cursor, bytes, base)
                                      : std::make_pair(base, base + pageBytes);
            views.emplace(base, View{shared, protection, 0, false, owned, offset + done,
                                     native.first, native.second});
            invalidate(*shared);
        }
    }

    void SetProtection(std::uintptr_t address, std::size_t bytes, DWORD protection) {
        Lock lock(*this);
        for (auto it = views.lower_bound(address); it != views.end() && it->first < address + bytes; ++it) {
            it->second.protection = protection;
            it->second.armed = false;
            invalidate(*it->second.page);
        }
    }

    bool HandleWrite(std::uintptr_t address) {
        Lock lock(*this);
        const auto base = address & ~(pageBytes - 1);
        const auto found = views.find(base);
        if (found == views.end() || !writable(found->second.protection)) return false;
        auto& view = found->second;
        invalidate(*view.page);
        DWORD previous;
        if (!MappingDiagnostics::Measure(MappingDiagnostics::Protect, [&] { return VirtualProtect(reinterpret_cast<void*>(base), pageBytes, view.protection, &previous); })) fail("resume shared memory write");
        view.armed = false;
        return true;
    }

    /// RyGT: a fault in guest memory while another thread remaps it. reset() and splitView() unmap
    /// a view and map the parts that stay, so for a moment those pages are not there, and a thread
    /// that reads one then (the renderer's shader translation reading shader code, for instance)
    /// faults. Under Wine these moments last far longer than on Windows. This waits for the remap
    /// to finish; true when the page is back and allows the access, so the access can be retried.
    bool AwaitRemap(std::uintptr_t address, bool write) {
        if (owner.load(std::memory_order_acquire) == GetCurrentThreadId()) return false;
        const auto deadline = GetTickCount64() + 5000;
        while (!mutex.try_lock()) {
            if (GetTickCount64() > deadline) return false;
            SwitchToThread();
        }
        std::lock_guard lock(mutex, std::adopt_lock);
        if (reservationEnd(address) <= address) return false;
        MEMORY_BASIC_INFORMATION memory{};
        if (MappingDiagnostics::Measure(MappingDiagnostics::Query, [&] { return VirtualQuery(reinterpret_cast<void*>(address), &memory, sizeof(memory)); }) != sizeof(memory)) return false;
        if (memory.State != MEM_COMMIT || (memory.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
        const DWORD protection = memory.Protect & 0xff;
        if (!write) return true;
        return protection == PAGE_READWRITE || protection == PAGE_EXECUTE_READWRITE ||
               protection == PAGE_WRITECOPY || protection == PAGE_EXECUTE_WRITECOPY;
    }

    void* MapAlias(std::uintptr_t address, std::size_t bytes) {
        Lock lock(*this);
        const auto refuse = [&](const char* reason) {
            char text[192];
            std::snprintf(text, sizeof(text), "read-write alias of shared guest memory 0x%llx+0x%llx: %s", static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes), reason);
            return std::runtime_error(text);
        };
        if (address % pageBytes != 0 || bytes % pageBytes != 0 || bytes == 0) throw refuse("the range is not made of whole shared pages");
        auto view = views.find(address);
        if (view == views.end()) throw refuse("the range does not start at a shared view");
        const auto section = view->second.section;
        const auto offset = view->second.offset;
        SYSTEM_INFO system{};
        GetSystemInfo(&system);
        // FIX-RT-001: the runs of consecutive offsets of one section that the range is made of.
        std::vector<AliasRun> runs;
        for (std::size_t done = 0; done < bytes; done += pageBytes, ++view) {
            if (view == views.end() || view->first != address + done) throw refuse("the range is not all shared views");
            const HANDLE handle = view->second.section->handle;
            if (!runs.empty() && view->second.offset == runs.back().offset + runs.back().bytes &&
                (handle == runs.back().section || sameSection(handle, runs.back().section))) {
                runs.back().bytes += pageBytes;
            } else {
                runs.push_back(AliasRun{address + done, handle, view->second.offset, pageBytes});
            }
        }
        if (runs.size() > 1) return mapStitchedAlias(address, bytes, runs, system.dwAllocationGranularity);
        const auto lead = offset % system.dwAllocationGranularity;
        void* alias = MappingDiagnostics::Measure(MappingDiagnostics::MapView, [&] { return map(section->handle, GetCurrentProcess(), nullptr, offset - lead, lead + bytes, 0, PAGE_READWRITE, nullptr, 0); });
        if (alias == nullptr) {
            char text[160];
            std::snprintf(text, sizeof(text), "MapViewOfFile3 of a read-write alias of shared guest memory 0x%llx+0x%llx", static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes));
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), text);
        }
        return static_cast<char*>(alias) + lead;
    }

    void UnmapAlias(void* alias) {
        if (alias == nullptr) return;
        {   // FIX-RT-001: a stitched alias is one view per run.
            Lock lock(*this);
            if (const auto stitched = stitched_aliases.find(reinterpret_cast<std::uintptr_t>(alias)); stitched != stitched_aliases.end()) {
                for (const auto piece : stitched->second) {
                    if (!MappingDiagnostics::Measure(MappingDiagnostics::UnmapView, [&] { return unmap(GetCurrentProcess(), reinterpret_cast<void*>(piece), 0); })) fail("unmap a piece of a stitched alias");
                }
                stitched_aliases.erase(stitched);
                return;
            }
        }
        SYSTEM_INFO system{};
        GetSystemInfo(&system);
        const auto base = reinterpret_cast<std::uintptr_t>(alias) & ~(static_cast<std::uintptr_t>(system.dwAllocationGranularity) - 1);
        if (!MappingDiagnostics::Measure(MappingDiagnostics::UnmapView, [&] { return unmap(GetCurrentProcess(), reinterpret_cast<void*>(base), 0); })) fail("unmap shared guest alias");
    }

    /// PERF-GT7-093: the maps carved from the placeholder the previous map left, without a query.
    unsigned long long CarveHits() {
        Lock lock(*this);
        return carve_hits;
    }

    bool Protection(std::uintptr_t address, std::uint32_t* protection) {
        Lock lock(*this);
        const auto found = views.find(address & ~(pageBytes - 1));
        if (found == views.end()) return false;
        *protection = found->second.protection;
        return true;
    }

    bool Collect(std::uintptr_t address, std::size_t bytes, void** pages, std::size_t* count, bool clear) {
        Lock lock(*this);
        const auto capacity = *count;
        *count = 0;
        const auto end = address + bytes;
        for (auto cursor = address; cursor < end;) {
            const auto nextClean = cleanRanges.upper_bound(cursor);
            if (nextClean != cleanRanges.begin()) {
                const auto clean = std::prev(nextClean);
                if (cursor < clean->second) {
                    cursor = std::min(end, clean->second);
                    continue;
                }
            }
            const auto base = cursor & ~(pageBytes - 1);
            const auto found = views.find(base);
            if (found != views.end()) {
                auto& view = found->second;
                const auto stop = std::min(end, base + pageBytes);
                if (view.protection == PAGE_NOACCESS) return false;
                if (view.seen != view.page->generation) {
                    const auto needed = (stop - cursor + 4095) / 4096;
                    if (needed > capacity - *count) {
                        for (auto at = cursor; *count < capacity; at += 4096) pages[(*count)++] = reinterpret_cast<void*>(at);
                        return true;
                    }
                    for (auto at = cursor; at < stop; at += 4096) pages[(*count)++] = reinterpret_cast<void*>(at);
                }
                if (clear) {
                    for (const auto alias : view.page->aliases) {
                        auto& other = views.at(alias);
                        if (!writable(other.protection) || other.armed) continue;
                        DWORD previous;
                        const DWORD protection = other.protection == PAGE_EXECUTE_READWRITE ? PAGE_EXECUTE_READ : PAGE_READONLY;
                        if (!MappingDiagnostics::Measure(MappingDiagnostics::Protect, [&] { return VirtualProtect(reinterpret_cast<void*>(alias), pageBytes, protection, &previous); })) fail("arm shared memory write tracking");
                        other.armed = true;
                    }
                    view.seen = view.page->generation;
                    rememberClean(base, base + pageBytes);
                }
                cursor = stop;
            } else {
                const auto memory = query(cursor);
                if (memory.State != MEM_COMMIT || memory.Type != MEM_PRIVATE) return false;
                const auto stop = std::min(end, reinterpret_cast<std::uintptr_t>(memory.BaseAddress) + memory.RegionSize);
                ULONG_PTR available = capacity - *count;
                if (available == 0) return true;
                DWORD granularity = 0;
                if (GetWriteWatch(clear ? WRITE_WATCH_FLAG_RESET : 0, reinterpret_cast<void*>(cursor), stop - cursor, pages + *count, &available, &granularity) != 0) fail("collect private guest writes");
                *count += available;
                if (*count == capacity) return true;
                cursor = stop;
            }
        }
        return true;
    }

private:
    static constexpr std::size_t pageBytes = 0x4000;
    struct SharedPage {
        std::uint64_t generation = 1;
        std::vector<std::uintptr_t> aliases;
    };
    struct Section {
        HANDLE handle;
        explicit Section(HANDLE handle) : handle(handle) {}
        Section(const Section&) = delete;
        Section& operator=(const Section&) = delete;
        ~Section() { CloseHandle(handle); }
    };
    // FIX-RT-001: guest memory that is one run of consecutive offsets of one section.
    struct AliasRun {
        std::uintptr_t guest;
        HANDLE section;
        std::uint64_t offset;
        std::size_t bytes;
    };

    // FIX-RT-001: an alias of guest memory made of several runs of sections: one placeholder,
    // filled run by run. GT7 maps its culling memory 2 MB at a time from different places of
    // direct memory (0x1020200000 and 0x1020400000), so one MapViewOfFile3 cannot mirror a buffer
    // across 0x1020400000. The renderer then imported each piece apart, and that buffer's writes
    // went to a video-memory copy the rest of GT7's culling did not read: scenery, the ground or
    // shadows missing for single frames until a restart. Caller holds the lock. Each run must
    // start and end on the allocation granularity (64 KB).
    void* mapStitchedAlias(std::uintptr_t address, std::size_t bytes, const std::vector<AliasRun>& runs, DWORD granularity) {
        const auto refuse = [&](const char* reason) {
            char text[192];
            std::snprintf(text, sizeof(text), "stitched alias of shared guest memory 0x%llx+0x%llx (%zu runs): %s",
                          static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes), runs.size(), reason);
            return std::runtime_error(text);
        };
        for (const auto& run : runs) {
            if (run.offset % granularity != 0 || run.bytes % granularity != 0) throw refuse("a run is not on the allocation granularity");
        }
        auto* base = static_cast<std::uint8_t*>(MappingDiagnostics::Measure(MappingDiagnostics::Placeholder, [&] {
            return allocate(GetCurrentProcess(), nullptr, bytes, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0); }));
        if (base == nullptr) throw refuse("no placeholder");
        std::vector<std::uintptr_t> pieces;
        std::size_t at = 0;
        for (const auto& run : runs) {
            void* slot = base + at;
            const bool last = at + run.bytes == bytes;
            bool ok = last || VirtualFree(slot, run.bytes, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
            ok = ok && MappingDiagnostics::Measure(MappingDiagnostics::MapView, [&] {
                return map(run.section, GetCurrentProcess(), slot, run.offset, run.bytes, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0); }) != nullptr;
            if (!ok) {
                for (const auto piece : pieces) unmap(GetCurrentProcess(), reinterpret_cast<void*>(piece), 0);
                VirtualFree(base + at, 0, MEM_RELEASE); // the placeholder left from this run on
                throw refuse("a run could not be mapped into the placeholder");
            }
            pieces.push_back(reinterpret_cast<std::uintptr_t>(slot));
            at += run.bytes;
        }
        stitched_aliases.emplace(reinterpret_cast<std::uintptr_t>(base), std::move(pieces));
        return base;
    }

    struct View {
        std::shared_ptr<SharedPage> page;
        DWORD protection;
        std::uint64_t seen;
        bool armed;
        std::shared_ptr<Section> section;
        std::uint64_t offset;
        // Native allocation boundaries, independent of protection regions. Only this
        // class maps/unmaps these views, under Lock; partial remaps replace both bounds.
        std::uintptr_t native_base;
        std::uintptr_t native_end;
    };
    void forgetClean(std::uintptr_t start, std::uintptr_t end) {
        auto it = cleanRanges.lower_bound(start);
        if (it != cleanRanges.begin() && std::prev(it)->second > start) --it;
        while (it != cleanRanges.end() && it->first < end) {
            const auto first = it->first;
            const auto last = it->second;
            it = cleanRanges.erase(it);
            if (first < start) cleanRanges.emplace(first, start);
            if (last > end) it = cleanRanges.emplace(end, last).first;
        }
    }

    void rememberClean(std::uintptr_t start, std::uintptr_t end) {
        auto it = cleanRanges.lower_bound(start);
        if (it != cleanRanges.begin() && std::prev(it)->second >= start) --it;
        while (it != cleanRanges.end() && it->first <= end) {
            start = std::min(start, it->first);
            end = std::max(end, it->second);
            it = cleanRanges.erase(it);
        }
        cleanRanges.emplace(start, end);
    }

    void invalidate(SharedPage& page) {
        ++page.generation;
        for (const auto alias : page.aliases) forgetClean(alias, alias + pageBytes);
    }

    bool sameSection(HANDLE first, HANDLE second) const {
        return compare != nullptr && MappingDiagnostics::Measure(MappingDiagnostics::Compare, [&] { return compare(first, second); });
    }

    static bool writable(DWORD protection) {
        return protection == PAGE_READWRITE || protection == PAGE_EXECUTE_READWRITE;
    }
    using AllocateFunction = PVOID (WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
    using MapFunction = PVOID (WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
    using UnmapFunction = BOOL (WINAPI*)(HANDLE, PVOID, ULONG);
    using CompareFunction = BOOL (WINAPI*)(HANDLE, HANDLE);

    WindowsMappings() {
        const char* value = std::getenv("RYGT_FAST_NATIVE_MAPPINGS");
        const bool combined = value && value[0] == '1';
        const char* queries = std::getenv("RYGT_MAPPING_QUERY_REUSE");
        const char* handles = std::getenv("RYGT_MAPPING_HANDLE_REUSE");
        reuse_region_queries = queries ? queries[0] == '1' : combined;
        reuse_section_handles = handles ? handles[0] == '1' : combined;
        const char* bounds = std::getenv("RYGT_MAPPING_VIEW_BOUNDS");
        reuse_view_bounds = bounds && bounds[0] == '1';
        const char* carve = std::getenv("RYGT_PLACEHOLDER_CACHE");
        placeholder_cache = !(carve && carve[0] == '0'); // PERF-GT7-095: on unless set to 0
        const char* sections = std::getenv("RYGT_MAPPING_SECTION_CACHE");
        remember_sections = !(sections && sections[0] == '0'); // PERF-RT-160: on unless set to 0
        const auto module = GetModuleHandleW(L"KernelBase.dll");
        if (!module) fail("load Windows memory API");
        allocate = reinterpret_cast<AllocateFunction>(GetProcAddress(module, "VirtualAlloc2"));
        map = reinterpret_cast<MapFunction>(GetProcAddress(module, "MapViewOfFile3"));
        unmap = reinterpret_cast<UnmapFunction>(GetProcAddress(module, "UnmapViewOfFile2"));
        if (!allocate || !map || !unmap) throw std::runtime_error("Windows placeholder memory APIs are required");
        compare = reinterpret_cast<CompareFunction>(GetProcAddress(module, "CompareObjectHandles"));
        SYSTEM_INFO system{};
        GetSystemInfo(&system);
        allocationGranularity = system.dwAllocationGranularity;
    }

    // FIX-GT7-105: Windows unmaps only whole views. GT7 maps 1.9 GB of direct memory as one range
    // when a race loads and then releases it 2 MB at a time: each release unmapped the rest of that
    // view and mapped it again (VirtualQuery over the hundreds of MB left, ~9 ms a release, 2.7 s
    // in all with the game stopped, once per race load). A range larger than viewChunk is mapped as
    // views cut at guest addresses that are multiples of viewChunk (2 MB): a release unmaps its own
    // views, and a partial one remaps at most one chunk. RYGT_MAPPING_VIEW_CHUNK=<bytes> sets the
    // size (a power of two of 64 KB or more), 0 maps one view as before.
    static std::size_t ViewChunkFromEnvironment() {
        const char* value = std::getenv("RYGT_MAPPING_VIEW_CHUNK");
        if (!value || !*value) return 0x200000;
        const auto bytes = static_cast<std::size_t>(std::strtoull(value, nullptr, 0));
        if (bytes == 0) return 0;
        if (bytes < 0x10000 || (bytes & (bytes - 1)) != 0) return 0x200000;
        return bytes;
    }

    /// The native view of a page of a range that mapViews mapped.
    std::pair<std::uintptr_t, std::uintptr_t> viewBounds(std::uintptr_t address, std::size_t bytes,
                                                         std::uintptr_t page) const {
        const auto end = address + bytes;
        if (viewChunk == 0) return {address, end};
        const auto chunk = page & ~(static_cast<std::uintptr_t>(viewChunk) - 1);
        return {std::max(address, chunk), std::min(end, chunk + viewChunk)};
    }

    /// Maps [address, address + bytes), one placeholder, as views of at most viewChunk bytes, each
    /// with the protection. False (the range placeholders again) when a view can't be mapped.
    bool mapViews(HANDLE section, std::uintptr_t address, std::uint64_t offset, std::size_t bytes,
                  DWORD protection) {
        const auto end = address + bytes;
        for (auto cursor = address; cursor < end;) {
            const auto stop = viewBounds(address, bytes, cursor).second;
            if (stop != end && !MappingDiagnostics::Measure(MappingDiagnostics::Placeholder, [&] { return VirtualFree(reinterpret_cast<void*>(cursor), stop - cursor, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER); })) fail("split guest placeholder into views");
            if (!MappingDiagnostics::Measure(MappingDiagnostics::MapView, [&] { return map(section, GetCurrentProcess(), reinterpret_cast<void*>(cursor), offset + (cursor - address), stop - cursor, MEM_REPLACE_PLACEHOLDER, PAGE_EXECUTE_READWRITE, nullptr, 0); })) {
                for (auto done = address; done < cursor; done = viewBounds(address, bytes, done).second) {
                    if (!MappingDiagnostics::Measure(MappingDiagnostics::UnmapView, [&] { return unmap(GetCurrentProcess(), reinterpret_cast<void*>(done), MEM_PRESERVE_PLACEHOLDER); })) fail("unmap shared guest view");
                }
                return false;
            }
            DWORD previous;
            if (!MappingDiagnostics::Measure(MappingDiagnostics::Protect, [&] { return VirtualProtect(reinterpret_cast<void*>(cursor), stop - cursor, protection, &previous); })) fail("protect shared guest pages");
            cursor = stop;
        }
        return true;
    }

    static std::uintptr_t alignUp(std::uintptr_t value, std::size_t alignment) {
        if (value > std::numeric_limits<std::uintptr_t>::max() - (alignment - 1)) return std::numeric_limits<std::uintptr_t>::max();
        return (value + alignment - 1) & ~(static_cast<std::uintptr_t>(alignment) - 1);
    }

    std::uintptr_t reservationEnd(std::uintptr_t address) const {
        auto it = reservations.upper_bound(address);
        if (it == reservations.begin()) return address;
        --it;
        return it->second > address ? it->second : address;
    }

    static bool UnderWine() {
        static const bool wine = [] {
            const HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
            return kernel && GetProcAddress(kernel, "wine_get_unix_file_name");
        }();
        return wine;
    }

    // FIX-RT-086: Wine's free_ranges_remove_view misorders its free list when a placeholder starts where a free range ends and is then split; Windows is unaffected.
    void guardBelow(std::uintptr_t address) {
        if (!UnderWine() || address < 2 * static_cast<std::uintptr_t>(allocationGranularity)) return;
        const auto below = address - allocationGranularity;
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<void*>(below), &info, sizeof(info)) || info.State != MEM_FREE) return;
        if (VirtualAlloc(reinterpret_cast<void*>(below), allocationGranularity, MEM_RESERVE, PAGE_NOACCESS)) guards.insert(below);
    }

    void releaseGuards(std::uintptr_t begin, std::uintptr_t end) {
        for (auto it = guards.lower_bound(begin); it != guards.end() && *it < end;) {
            VirtualFree(reinterpret_cast<void*>(*it), 0, MEM_RELEASE);
            it = guards.erase(it);
        }
    }

    bool reserve(std::uintptr_t address, std::size_t bytes) {
        if (bytes == 0 || bytes > std::numeric_limits<std::uintptr_t>::max() - address) return false;
        const auto first = address & ~(static_cast<std::uintptr_t>(allocationGranularity) - 1);
        const auto end = alignUp(address + bytes, allocationGranularity);
        if (end == std::numeric_limits<std::uintptr_t>::max()) return false;
        // A driver's MEM_RESERVE allocation is not a replaceable guest placeholder.
        std::vector<std::pair<std::uintptr_t, std::uintptr_t>> added;
        for (auto cursor = first; cursor < end;) {
            const auto ownedEnd = reservationEnd(cursor);
            if (ownedEnd > cursor) {
                cursor = std::min(end, ownedEnd);
                continue;
            }
            const auto next = reservations.lower_bound(cursor);
            const auto stop = next == reservations.end() ? end : std::min(end, next->first);
            releaseGuards(cursor, stop);
            guardBelow(cursor);
            if (!allocate(GetCurrentProcess(), reinterpret_cast<void*>(cursor), stop - cursor,
                          MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0)) {
                for (const auto& [base, limit] : added) MappingDiagnostics::Measure(MappingDiagnostics::Placeholder, [&] { return VirtualFree(reinterpret_cast<void*>(base), 0, MEM_RELEASE); });
                return false;
            }
            added.emplace_back(cursor, stop);
            cursor = stop;
        }
        for (const auto& range : added) reservations.emplace(range);
        return true;
    }

    void requireOwned(std::uintptr_t address, std::size_t bytes) const {
        if (bytes == 0 || bytes > std::numeric_limits<std::uintptr_t>::max() - address) throw std::invalid_argument("invalid guest mapping range");
        const auto end = address + bytes;
        while (address < end) {
            const auto next = reservationEnd(address);
            if (next == address) throw std::runtime_error("guest mapping overlaps host address space");
            address = std::min(end, next);
        }
    }

    // The mutex, remembering which thread holds it (AwaitRemap must not wait for itself).
    struct Lock {
        explicit Lock(WindowsMappings& mappings) : mappings(mappings) {
            mappings.mutex.lock();
            mappings.owner.store(GetCurrentThreadId(), std::memory_order_release);
        }
        ~Lock() {
            mappings.owner.store(0, std::memory_order_release);
            mappings.mutex.unlock();
        }
        Lock(const Lock&) = delete;
        Lock& operator=(const Lock&) = delete;
        WindowsMappings& mappings;
    };

    [[noreturn]] static void fail(const char* operation) {
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), operation);
    }

    static MEMORY_BASIC_INFORMATION query(std::uintptr_t address) {
        MEMORY_BASIC_INFORMATION memory{};
        if (MappingDiagnostics::Measure(MappingDiagnostics::Query, [&] { return VirtualQuery(reinterpret_cast<void*>(address), &memory, sizeof(memory)); }) != sizeof(memory)) fail("query guest memory");
        return memory;
    }

    // When [address, address + bytes) lies inside one placeholder, splits that placeholder so the
    // range is exactly one and returns true. Otherwise (mapped or private memory there, or several
    // placeholders) changes nothing and returns false.
    bool carvePlaceholder(std::uintptr_t address, std::size_t bytes) {
        requireOwned(address, bytes);
        const auto end = address + bytes;
        // PERF-GT7-093 (RYGT_PLACEHOLDER_CACHE=0 off): what is left of the placeholder the previous map
        // was carved from starts where that map ended, and stays a placeholder until a call that
        // changes guest placeholders (Commit, Reset or another map) forgets it. GT7 maps its
        // streaming runs page after page there: the next page needs no query, only its suffix split.
        // PERF-RT-094: the other calls keep it. They add placeholders (and FIX-RT-086's guards) in
        // free host space only (Reserve, ReserveAvailable, FindAndReserve), protect or read mapped
        // pages, or map aliases into placeholders of their own. Each fixed map makes its range used in the arena first (a
        // Reserve of space the arena already holds), which forgot the cache before every map: GT
        // Sport's track loads queried for each of their 2,000 consecutive 64 KB pages, about 10 ms
        // a query under Wine (it scans the hundreds of GB left of the guest window's placeholder).
        if (placeholder_cache && carve_end != 0 && address == carve_next && end <= carve_end) {
            if (end != carve_end && !MappingDiagnostics::Measure(MappingDiagnostics::Placeholder, [&] { return VirtualFree(reinterpret_cast<void*>(address), bytes, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER); })) fail("split guest placeholder suffix");
            forgetClean(address, end);
            if (end < carve_end) carve_next = end;
            else carve_next = carve_end = 0;
            const auto hits = ++carve_hits;
            if (hits == 1 || hits % 20000 == 0) std::fprintf(stderr, "[libc] PERF-GT7-093: %llu maps carved without a placeholder query\n", static_cast<unsigned long long>(hits));
            return true;
        }
        carve_next = carve_end = 0;
        const auto memory = query(address);
        const auto placeholderEnd = reinterpret_cast<std::uintptr_t>(memory.BaseAddress) + memory.RegionSize;
        if (memory.State != MEM_RESERVE || placeholderEnd < end) return false;
        const auto placeholderBase = reinterpret_cast<std::uintptr_t>(memory.AllocationBase);
        if (placeholderBase != address && !MappingDiagnostics::Measure(MappingDiagnostics::Placeholder, [&] { return VirtualFree(reinterpret_cast<void*>(placeholderBase), address - placeholderBase, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER); })) fail("split guest placeholder prefix");
        if (placeholderEnd != end && !MappingDiagnostics::Measure(MappingDiagnostics::Placeholder, [&] { return VirtualFree(reinterpret_cast<void*>(address), bytes, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER); })) fail("split guest placeholder suffix");
        forgetClean(address, end);
        if (placeholder_cache && placeholderEnd > end) {
            carve_next = end;
            carve_end = placeholderEnd;
        }
        return true;
    }

    static void split(std::uintptr_t address, std::size_t bytes) {
        auto memory = query(address);
        memory = query(reinterpret_cast<std::uintptr_t>(memory.AllocationBase));
        if (memory.State != MEM_RESERVE) throw std::runtime_error("guest mapping requires a placeholder");
        const auto base = reinterpret_cast<std::uintptr_t>(memory.BaseAddress);
        if (address != base) {
            if (!MappingDiagnostics::Measure(MappingDiagnostics::Placeholder, [&] { return VirtualFree(reinterpret_cast<void*>(base), address - base, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER); })) fail("split guest placeholder prefix");
            memory = query(address);
        }
        if (memory.RegionSize < bytes) throw std::runtime_error("guest placeholder is too small");
        if (memory.RegionSize != bytes && !MappingDiagnostics::Measure(MappingDiagnostics::Placeholder, [&] { return VirtualFree(reinterpret_cast<void*>(address), bytes, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER); })) fail("split guest placeholder suffix");
    }

    void reset(std::uintptr_t address, std::size_t bytes) {
        if (reuse_region_queries) {
            ResetFast(address, bytes);
            return;
        }
        requireOwned(address, bytes);
        const auto end = address + bytes;
        forgetClean(address, end);
        for (auto cursor = address; cursor < end;) {
            const auto memory = query(cursor);
            if (memory.State == MEM_RESERVE) {
                cursor = std::min(end, reinterpret_cast<std::uintptr_t>(memory.BaseAddress) + memory.RegionSize);
                continue;
            }
            if (memory.Type == MEM_MAPPED && splitView(cursor, end)) continue;
            if (reinterpret_cast<std::uintptr_t>(memory.AllocationBase) != cursor) throw std::runtime_error("cannot release part of a host allocation");
            auto allocationEnd = cursor;
            do {
                const auto part = query(allocationEnd);
                if (part.AllocationBase != memory.AllocationBase) break;
                allocationEnd = reinterpret_cast<std::uintptr_t>(part.BaseAddress) + part.RegionSize;
            } while (allocationEnd < end);
            if (allocationEnd > end || query(allocationEnd).AllocationBase == memory.AllocationBase) throw std::runtime_error("guest release truncates a host allocation");
            if (memory.Type == MEM_MAPPED) {
                if (!MappingDiagnostics::Measure(MappingDiagnostics::UnmapView, [&] { return unmap(GetCurrentProcess(), reinterpret_cast<void*>(cursor), MEM_PRESERVE_PLACEHOLDER); })) fail("unmap shared guest page");
                for (auto page = cursor; page < allocationEnd; page += pageBytes) {
                    const auto found = views.find(page);
                    if (found != views.end()) {
                        std::erase(found->second.page->aliases, page);
                        views.erase(found);
                    }
                }
            } else if (memory.Type == MEM_PRIVATE) {
                if (!MappingDiagnostics::Measure(MappingDiagnostics::Placeholder, [&] { return VirtualFree(reinterpret_cast<void*>(cursor), allocationEnd - cursor, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER); })) fail("release private guest memory");
            } else {
                throw std::runtime_error("unsupported guest mapping type");
            }
            cursor = allocationEnd;
        }
        const auto last = query(reinterpret_cast<std::uintptr_t>(query(end - 1).AllocationBase));
        const auto lastBase = reinterpret_cast<std::uintptr_t>(last.BaseAddress);
        if (lastBase + last.RegionSize > end) split(lastBase, end - lastBase);
        const auto first = query(address);
        split(address, std::min(bytes, reinterpret_cast<std::uintptr_t>(first.BaseAddress) + first.RegionSize - address));
        if (query(address).RegionSize != bytes && !MappingDiagnostics::Measure(MappingDiagnostics::Placeholder, [&] { return VirtualFree(reinterpret_cast<void*>(address), bytes, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS); })) fail("coalesce guest placeholders");
    }

    /// RyGT: a view that `[start, end)` releases only part of (it starts before `start` or ends after
    /// `end`) is unmapped whole and the parts of it outside the range are mapped again, page
    /// bookkeeping and protections included. False when the view lies inside the range.
    bool splitView(std::uintptr_t start, std::uintptr_t end) {
        return SplitViewKnown(start, end, nullptr, nullptr);
    }

    bool SplitViewKnown(std::uintptr_t start, std::uintptr_t end,
                   const MEMORY_BASIC_INFORMATION* known = nullptr, std::uintptr_t* limit = nullptr) {
        const auto memory = known ? *known : query(start);
        const auto viewBase = reinterpret_cast<std::uintptr_t>(memory.AllocationBase);
        auto viewEnd = known ? reinterpret_cast<std::uintptr_t>(memory.BaseAddress) + memory.RegionSize : viewBase;
        for (;;) {
            const auto part = query(viewEnd);
            if (part.AllocationBase != memory.AllocationBase || part.State == MEM_FREE) break;
            viewEnd = reinterpret_cast<std::uintptr_t>(part.BaseAddress) + part.RegionSize;
        }
        if (limit) *limit = viewEnd;
        if (viewBase >= start && viewEnd <= end) return false;
        std::vector<std::pair<std::uintptr_t, View>> keep;
        for (auto page = viewBase; page < viewEnd; page += pageBytes) {
            const auto found = views.find(page);
            if (found == views.end()) continue;
            if (page < start || page >= end) keep.emplace_back(page, found->second);
            std::erase(found->second.page->aliases, page);
            views.erase(found);
        }
        if (!MappingDiagnostics::Measure(MappingDiagnostics::UnmapView, [&] { return unmap(GetCurrentProcess(), reinterpret_cast<void*>(viewBase), MEM_PRESERVE_PLACEHOLDER); })) fail("unmap shared guest view");
        for (std::size_t i = 0; i < keep.size();) {
            // One view per run of consecutive pages of one section at consecutive offsets.
            std::size_t j = i + 1;
            while (j < keep.size() && keep[j].first == keep[j - 1].first + pageBytes &&
                   keep[j].second.section == keep[i].second.section &&
                   keep[j].second.offset == keep[j - 1].second.offset + pageBytes) {
                ++j;
            }
            const auto runBase = keep[i].first;
            const auto runBytes = (j - i) * pageBytes;
            if (reuse_region_queries) SplitKnown(runBase, runBytes, query(runBase));
            else split(runBase, runBytes);
            if (!MappingDiagnostics::Measure(MappingDiagnostics::MapView, [&] { return map(keep[i].second.section->handle, GetCurrentProcess(), reinterpret_cast<void*>(runBase), keep[i].second.offset, runBytes, MEM_REPLACE_PLACEHOLDER, PAGE_EXECUTE_READWRITE, nullptr, 0); })) fail("map shared guest view again");
            // One protection call per run of pages that end up alike: per page, a remap of a large
            // view took thousands of calls, and the kept pages are missing until it is done.
            const auto effective = [](const View& view) {
                if (view.armed && writable(view.protection)) return view.protection == PAGE_EXECUTE_READWRITE ? DWORD{PAGE_EXECUTE_READ} : DWORD{PAGE_READONLY};
                return view.protection;
            };
            for (std::size_t k = i; k < j;) {
                const DWORD protection = effective(keep[k].second);
                std::size_t l = k + 1;
                while (l < j && effective(keep[l].second) == protection) ++l;
                DWORD previous;
                if (!MappingDiagnostics::Measure(MappingDiagnostics::Protect, [&] { return VirtualProtect(reinterpret_cast<void*>(keep[k].first), (l - k) * pageBytes, protection, &previous); })) fail("protect shared guest page again");
                k = l;
            }
            for (std::size_t k = i; k < j; ++k) {
                auto& [page, view] = keep[k];
                view.native_base = runBase;
                view.native_end = runBase + runBytes;
                view.page->aliases.push_back(page);
                views.emplace(page, view);
            }
            i = j;
        }
        return true;
    }

    std::shared_ptr<Section> KeepSection(HANDLE source) {
        if (const auto remembered = remembered_sections.find(source); remembered != remembered_sections.end()) return remembered->second; // PERF-RT-160
        if (reuse_section_handles && source == recent_source) {
            auto owned = recent_section.lock();
            if (owned && sameSection(source, owned->handle)) return owned;
        }
        HANDLE duplicate = nullptr;
        if (!MappingDiagnostics::Measure(MappingDiagnostics::Duplicate, [&] { return DuplicateHandle(GetCurrentProcess(), source, GetCurrentProcess(), &duplicate, 0, FALSE, DUPLICATE_SAME_ACCESS); })) fail("keep shared guest section");
        std::shared_ptr<Section> owned;
        try {
            owned = std::make_shared<Section>(duplicate);
        } catch (...) {
            CloseHandle(duplicate);
            throw;
        }
        if (reuse_section_handles) {
            recent_source = source;
            recent_section = owned;
        }
        return owned;
    }

    static void SplitKnown(std::uintptr_t address, std::size_t bytes, const MEMORY_BASIC_INFORMATION& memory) {
        const auto base = reinterpret_cast<std::uintptr_t>(memory.AllocationBase);
        const auto limit = reinterpret_cast<std::uintptr_t>(memory.BaseAddress) + memory.RegionSize;
        if (memory.State != MEM_RESERVE || base > address || address >= limit || bytes > limit - address) {
            throw std::runtime_error("guest placeholder is too small");
        }
        if (base != address && !MappingDiagnostics::Measure(MappingDiagnostics::Placeholder, [&] { return VirtualFree(reinterpret_cast<void*>(base), address - base, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER); })) fail("split guest placeholder prefix");
        if (address + bytes != limit && !MappingDiagnostics::Measure(MappingDiagnostics::Placeholder, [&] { return VirtualFree(reinterpret_cast<void*>(address), bytes, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER); })) fail("split guest placeholder suffix");
    }

    void ResetFast(std::uintptr_t address, std::size_t bytes) {
        requireOwned(address, bytes);
        const auto end = address + bytes;
        forgetClean(address, end);
        for (auto cursor = address; cursor < end;) {
            const auto tracked = reuse_view_bounds ? views.find(cursor) : views.end();
            if (tracked != views.end() && tracked->second.native_base == cursor &&
                tracked->second.native_end <= end) {
                const auto stop = tracked->second.native_end;
                if (!MappingDiagnostics::Measure(MappingDiagnostics::UnmapView, [&] { return unmap(GetCurrentProcess(), reinterpret_cast<void*>(cursor), MEM_PRESERVE_PLACEHOLDER); })) fail("unmap tracked shared guest view");
                for (auto it = tracked; it != views.end() && it->first < stop;) {
                    std::erase(it->second.page->aliases, it->first);
                    it = views.erase(it);
                }
                cursor = stop;
                continue;
            }
            const auto memory = query(cursor);
            auto allocation_end = reinterpret_cast<std::uintptr_t>(memory.BaseAddress) + memory.RegionSize;
            if (memory.State == MEM_RESERVE) {
                cursor = std::min(end, allocation_end);
                continue;
            }
            if (memory.Type == MEM_MAPPED) {
                if (SplitViewKnown(cursor, end, &memory, &allocation_end)) continue;
            } else {
                for (;;) {
                    const auto next = query(allocation_end);
                    if (next.AllocationBase != memory.AllocationBase) break;
                    if (allocation_end >= end) throw std::runtime_error("guest release truncates a host allocation");
                    allocation_end = reinterpret_cast<std::uintptr_t>(next.BaseAddress) + next.RegionSize;
                }
            }
            if (reinterpret_cast<std::uintptr_t>(memory.AllocationBase) != cursor) throw std::runtime_error("cannot release part of a host allocation");
            if (allocation_end > end) throw std::runtime_error("guest release truncates a host allocation");
            if (memory.Type == MEM_MAPPED) {
                if (!MappingDiagnostics::Measure(MappingDiagnostics::UnmapView, [&] { return unmap(GetCurrentProcess(), reinterpret_cast<void*>(cursor), MEM_PRESERVE_PLACEHOLDER); })) fail("unmap shared guest page");
                for (auto it = views.lower_bound(cursor); it != views.end() && it->first < allocation_end;) {
                    std::erase(it->second.page->aliases, it->first);
                    it = views.erase(it);
                }
            } else if (memory.Type == MEM_PRIVATE) {
                if (!MappingDiagnostics::Measure(MappingDiagnostics::Placeholder, [&] { return VirtualFree(reinterpret_cast<void*>(cursor), allocation_end - cursor, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER); })) fail("release private guest memory");
            } else {
                throw std::runtime_error("unsupported guest mapping type");
            }
            cursor = allocation_end;
        }
        const auto first = query(address);
        const auto first_end = reinterpret_cast<std::uintptr_t>(first.BaseAddress) + first.RegionSize;
        if (first_end >= end) {
            SplitKnown(address, bytes, first);
            return;
        }
        const auto last = query(end - 1);
        if (reinterpret_cast<std::uintptr_t>(last.BaseAddress) + last.RegionSize > end) {
            const auto last_base = reinterpret_cast<std::uintptr_t>(last.AllocationBase);
            SplitKnown(last_base, end - last_base, last);
        }
        SplitKnown(address, first_end - address, first);
        if (!MappingDiagnostics::Measure(MappingDiagnostics::Placeholder, [&] { return VirtualFree(reinterpret_cast<void*>(address), bytes, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS); })) fail("coalesce guest placeholders");
    }

    MappingDiagnostics::Store mapping_diagnostic;
    bool reuse_region_queries = false;
    bool placeholder_cache = false; // PERF-GT7-093
    std::uintptr_t carve_next = 0;
    std::uintptr_t carve_end = 0;
    unsigned long long carve_hits = 0;
    bool reuse_section_handles = false;
    bool reuse_view_bounds = false;
    HANDLE recent_source = nullptr;
    std::weak_ptr<Section> recent_section;
    bool remember_sections = true;
    std::map<HANDLE, std::shared_ptr<Section>> remembered_sections; // PERF-RT-160: by the owner's handle
    std::map<std::uintptr_t, std::uintptr_t> reservations;
    std::set<std::uintptr_t> guards;
    std::size_t viewChunk = ViewChunkFromEnvironment(); // FIX-GT7-105
    std::size_t allocationGranularity = 0;
    std::map<std::uintptr_t, std::uintptr_t> cleanRanges;
    std::map<std::uintptr_t, View> views;
    std::map<std::uintptr_t, std::vector<std::uintptr_t>> stitched_aliases; // FIX-RT-001
    std::map<std::pair<std::uintptr_t, std::uint64_t>, std::weak_ptr<SharedPage>> physical;
    std::mutex mutex;
    std::atomic<DWORD> owner{0};
    AllocateFunction allocate = nullptr;
    MapFunction map = nullptr;
    UnmapFunction unmap = nullptr;
    CompareFunction compare = nullptr;
};

}
#endif

#endif

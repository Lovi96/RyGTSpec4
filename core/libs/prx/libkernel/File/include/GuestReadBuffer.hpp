#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <vector>

namespace {

enum class GuestReadPhase : std::uint32_t {
    Prepare = 64,
    Direct = 65,
    Staged = 66,
    Allocate = 67,
    Retry = 68,
    Copy = 69,
    DirectAgain = 78,
};

class GuestReadBuffer {
public:
    static constexpr std::size_t MinimumSize = 32 * 1024;
    static constexpr std::size_t MaximumSize = 1024 * 1024;

    char* Acquire(std::size_t bytes) {
        if (inUse || bytes < MinimumSize || bytes > MaximumSize) return nullptr;
        if (bytes > capacity) {
            const std::size_t next = (bytes + 65535) & ~std::size_t{65535};
            std::unique_ptr<char[]> allocated{new (std::nothrow) char[next]};
            if (!allocated) return nullptr;
            data = std::move(allocated);
            capacity = next;
        }
        inUse = true;
        return data.get();
    }

    void Release() { inUse = false; }

private:
    std::unique_ptr<char[]> data;
    std::size_t capacity{};
    bool inUse{};
};

template <typename TRead, typename TPrepare, typename TObserve>
std::optional<std::int64_t> ReadGuestStaged(GuestReadBuffer& storage, void* target,
                                         std::size_t bytes, TRead&& read,
                                         TPrepare&& prepare, TObserve&& observe) {
    if (!target) return std::nullopt;
    char* scratch = observe(GuestReadPhase::Allocate, bytes, [&] { return storage.Acquire(bytes); });
    if (!scratch) return std::nullopt;
    struct Lease {
        GuestReadBuffer& storage;
        ~Lease() { storage.Release(); }
    } lease{storage};
    const std::int64_t received = observe(GuestReadPhase::Staged, bytes,
                                        [&] { return read(scratch); });
    if (received <= 0) return received;
    if (static_cast<std::uint64_t>(received) > bytes)
        throw std::runtime_error("File read returned more bytes than requested");
    const auto copied = static_cast<std::size_t>(received);
    observe(GuestReadPhase::Prepare, copied, [&] { prepare(target, copied); });
    observe(GuestReadPhase::Copy, copied, [&] { std::memcpy(target, scratch, copied); });
    return received;
}

// FIX-RT-149: a disk file gives fewer bytes than asked only at its end. Wine also does when a page
// of the buffer is protected again while the host copies into it (the renderer's page tracking;
// Windows fails the whole read instead): the count stops at that page. GT7 reads its course shapes
// with one sceKernelPread each, throws "Too Short File" on such a count and never starts the race
// it was loading. So what follows the `done` bytes of a short read is read through host memory,
// which nothing protects; nothing more to read means the file ended there.
// read(target, done, count) reads the `count` bytes that follow the first `done` ones. Returns the
// bytes in `target` afterwards.
template <typename TRead, typename TPrepare>
std::size_t CompleteGuestRead(void* target, std::size_t bytes, std::size_t done, TRead&& read,
                              TPrepare&& prepare) {
    const auto more = [&](char* scratch, std::size_t room) {
        const std::size_t count = std::min(bytes - done, room);
        const std::int64_t received = read(scratch, done, count);
        if (received <= 0) return false;
        if (static_cast<std::uint64_t>(received) > count)
            throw std::runtime_error("File read returned more bytes than requested");
        const auto copied = static_cast<std::size_t>(received);
        prepare(static_cast<char*>(target) + done, copied);
        std::memcpy(static_cast<char*>(target) + done, scratch, copied);
        done += copied;
        return done < bytes;
    };
    // The end of the file is the usual case: a few bytes on the stack answer it (guest threads
    // have small stacks) without touching the heap.
    char probe[256];
    if (done >= bytes || !more(probe, sizeof(probe))) return done;
    std::vector<char> rest(bytes - done);
    while (more(rest.data(), rest.size())) {}
    return done;
}

}

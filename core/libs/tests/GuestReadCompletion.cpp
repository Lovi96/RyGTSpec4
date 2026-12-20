// FIX-RT-149: a file read into guest memory that the host cut short is completed; a read that
// ended with the file is left as it is.
#include "prx/libkernel/File/include/GuestReadBuffer.hpp"
#include <cstdio>
#include <string>

static int failures = 0;
#define CHECK(c, msg) do { if (!(c)) { std::printf("FAIL: %s\n", msg); ++failures; } else std::printf("ok: %s\n", msg); } while (0)

namespace {
// A file read at an offset; `limit` is the most one read gives (a host that cuts reads short).
struct File {
    std::string data;
    std::size_t limit = static_cast<std::size_t>(-1);
    struct Read { std::size_t done, count; };
    std::vector<Read> reads{};
    std::int64_t operator()(void* target, std::size_t done, std::size_t count) {
        reads.push_back({done, count});
        const std::size_t got = done >= data.size() ? 0 : std::min({count, limit, data.size() - done});
        std::memcpy(target, data.data() + done, got);
        return static_cast<std::int64_t>(got);
    }
};
std::string Pattern(std::size_t size) {
    std::string text(size, '\0');
    for (std::size_t i = 0; i < size; ++i) text[i] = static_cast<char>('a' + i % 23);
    return text;
}
// The guest buffer after a first read that gave `first` bytes of `asked`, then the completion.
struct Result { std::size_t bytes; std::string guest; std::size_t prepared; };
template <typename TRead>
Result Complete(const std::string& file, std::size_t asked, std::size_t first, TRead& read) {
    std::string guest(asked + 16, '#');
    std::memcpy(guest.data(), file.data(), first);
    std::size_t prepared = 0;
    const auto prepare = [&](void* at, std::size_t count) {
        if (at == guest.data() + first + prepared) prepared += count;
    };
    const std::size_t bytes = CompleteGuestRead(guest.data(), asked, first, read, prepare);
    return {bytes, guest, prepared};
}
}

int main() {
    const std::string text = Pattern(300000);
    { // the case of the bug: 262104 bytes asked, the host stopped at a page boundary
        File file{text};
        const auto result = Complete(text, 262104, 155648, file);
        CHECK(result.bytes == 262104, "a read cut short is completed");
        CHECK(result.guest.compare(0, 262104, text, 0, 262104) == 0, "the completed bytes are the file's");
        CHECK(result.guest.compare(262104, 16, std::string(16, '#')) == 0, "nothing is written past the buffer");
        CHECK(result.prepared == 262104 - 155648, "each completed range is opened for writing before its copy");
        const bool where = file.reads.size() == 2 && file.reads[0].done == 155648 && file.reads[0].count == 256 &&
                           file.reads[1].done == 155904 && file.reads[1].count == 262104 - 155904;
        CHECK(where, "the rest is read where the first read stopped, a few bytes first");
    }
    { // the usual short count: the file ended
        File file{text.substr(0, 1000)};
        const auto result = Complete(text, 65536, 1000, file);
        CHECK(result.bytes == 1000 && file.reads.size() == 1 && file.reads[0].count == 256,
              "a read that ended with the file costs one small read");
        CHECK(result.guest.compare(1000, 64552, std::string(64552, '#')) == 0 && result.prepared == 0,
              "the buffer after the end of the file is left alone");
    }
    { // cut again and again while it is completed
        File file{text, 4096};
        const auto result = Complete(text, 100000, 8192, file);
        CHECK(result.bytes == 100000 && result.guest.compare(0, 100000, text, 0, 100000) == 0,
              "a read cut several times is completed");
    }
    { // the file ends inside the part that was cut off
        File file{text.substr(0, 70000)};
        const auto result = Complete(text, 100000, 30000, file);
        CHECK(result.bytes == 70000 && result.guest.compare(0, 70000, text, 0, 70000) == 0,
              "a cut read is completed up to the end of the file");
    }
    { // less than the small first read is missing
        File file{text};
        const auto result = Complete(text, 1000, 900, file);
        CHECK(result.bytes == 1000 && file.reads.size() == 1 && result.guest.compare(0, 1000, text, 0, 1000) == 0,
              "a few missing bytes need one read");
    }
    { // an error while completing keeps what was read
        auto failing = [&](void*, std::size_t, std::size_t) -> std::int64_t { return -1; };
        const auto result = Complete(text, 5000, 3000, failing);
        CHECK(result.bytes == 3000 && result.prepared == 0, "a failed completion keeps the first count");
    }
    { // a source whose short counts are final (a pipe) says so by giving nothing after the start
        auto final_count = [&](void*, std::size_t done, std::size_t) -> std::int64_t { return done != 0 ? 0 : 1; };
        const auto result = Complete(text, 5000, 3000, final_count);
        CHECK(result.bytes == 3000, "a final short count stays");
    }
    { // nothing to complete
        File file{text};
        const auto result = Complete(text, 4096, 4096, file);
        CHECK(result.bytes == 4096 && file.reads.empty(), "a full read is not read again");
    }
    { // a read that claims more than it was asked must not overrun the buffer
        auto lying = [&](void*, std::size_t, std::size_t count) -> std::int64_t { return static_cast<std::int64_t>(count) + 1; };
        bool thrown = false;
        try { Complete(text, 5000, 3000, lying); } catch (const std::runtime_error&) { thrown = true; }
        CHECK(thrown, "a count above the request is refused");
    }
    std::printf("%s\n", failures ? "guest read completion: FAILED" : "guest read completion: passed");
    return failures ? 1 : 0;
}

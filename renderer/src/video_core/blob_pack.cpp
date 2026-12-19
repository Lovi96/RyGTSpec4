// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <thread>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <optional>
#include <fmt/format.h>
#include <xxhash.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "video_core/blob_pack.h"

namespace Storage {

namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t RecordMagic = 0x314B5052; // "RPK1"
constexpr std::uint32_t EntryMagic = 0x31495052;  // "RPI1"
constexpr std::size_t RecordHeader = 20;          // magic, name length, reserved, size, check
constexpr std::size_t EntryHeader = 48;
constexpr std::uint64_t DataFileLimit = std::uint64_t{1} << 30;
constexpr std::size_t MaxName = 1024;
constexpr std::uint32_t MaxBlob = 256u << 20;

enum Op : std::uint8_t { OpPut = 0, OpTouch = 1, OpRemove = 2 };

std::uint64_t NameHash(std::string_view name) {
    return XXH3_64bits(name.data(), name.size());
}

std::uint64_t DataCheck(std::string_view name, std::span<const std::uint8_t> data) {
    return XXH3_64bits_withSeed(data.data(), data.size(), NameHash(name));
}

template <typename T>
void PutAt(std::uint8_t* at, T value) {
    std::memcpy(at, &value, sizeof(T));
}
template <typename T>
T GetAt(const std::uint8_t* at) {
    T value;
    std::memcpy(&value, at, sizeof(T));
    return value;
}

fs::path DataPath(const fs::path& folder, std::uint32_t file) {
    return folder / fmt::format("pack-{:03}.dat", file);
}

} // namespace

std::string PackName(std::string_view name) {
    std::string out{name};
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
        if (c == '\\') c = '/';
    }
    return out;
}

// Reads and writes at an offset, safe from several threads at once; what is written is with the OS
// when the call returns.
class BlobPack::RawFile {
public:
    enum class Kind { Read, Write, Lock };
    static std::unique_ptr<RawFile> Open(const fs::path& path, Kind kind) {
        auto file = std::unique_ptr<RawFile>(new RawFile);
#ifdef _WIN32
        const DWORD access = kind == Kind::Read ? GENERIC_READ : GENERIC_READ | GENERIC_WRITE;
        const DWORD share = kind == Kind::Lock ? 0 : FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
        file->handle = CreateFileW(path.c_str(), access, share, nullptr,
                                   kind == Kind::Read ? OPEN_EXISTING : OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                                   nullptr);
        if (file->handle == INVALID_HANDLE_VALUE) return nullptr;
#else
        file->fd = ::open(path.c_str(), kind == Kind::Read ? O_RDONLY : O_RDWR | O_CREAT, 0644);
        if (file->fd < 0) return nullptr;
        if (kind == Kind::Lock && ::flock(file->fd, LOCK_EX | LOCK_NB) != 0) return nullptr;
#endif
        return file;
    }
    ~RawFile() {
#ifdef _WIN32
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
#else
        if (fd >= 0) ::close(fd);
#endif
    }
    bool ReadAt(std::uint64_t offset, void* data, std::size_t size) const {
        auto* bytes = static_cast<std::uint8_t*>(data);
        while (size != 0) {
#ifdef _WIN32
            OVERLAPPED at{};
            at.Offset = DWORD(offset);
            at.OffsetHigh = DWORD(offset >> 32);
            DWORD got = 0;
            const DWORD want = DWORD(std::min<std::size_t>(size, 1u << 30));
            if (!ReadFile(handle, bytes, want, &got, &at) || got == 0) return false;
#else
            const auto got = ::pread(fd, bytes, size, off_t(offset));
            if (got <= 0) return false;
#endif
            bytes += got;
            offset += got;
            size -= std::size_t(got);
        }
        return true;
    }
    bool WriteAt(std::uint64_t offset, const void* data, std::size_t size) {
        const auto* bytes = static_cast<const std::uint8_t*>(data);
        while (size != 0) {
#ifdef _WIN32
            OVERLAPPED at{};
            at.Offset = DWORD(offset);
            at.OffsetHigh = DWORD(offset >> 32);
            DWORD put = 0;
            const DWORD want = DWORD(std::min<std::size_t>(size, 1u << 30));
            if (!WriteFile(handle, bytes, want, &put, &at) || put == 0) return false;
#else
            const auto put = ::pwrite(fd, bytes, size, off_t(offset));
            if (put <= 0) return false;
#endif
            bytes += put;
            offset += put;
            size -= std::size_t(put);
        }
        return true;
    }
    std::uint64_t Size() const {
#ifdef _WIN32
        LARGE_INTEGER size{};
        return GetFileSizeEx(handle, &size) ? std::uint64_t(size.QuadPart) : 0;
#else
        struct stat st{};
        return ::fstat(fd, &st) == 0 ? std::uint64_t(st.st_size) : 0;
#endif
    }
    bool Truncate(std::uint64_t size) {
#ifdef _WIN32
        FILE_END_OF_FILE_INFO end{};
        end.EndOfFile.QuadPart = LONGLONG(size);
        return SetFileInformationByHandle(handle, FileEndOfFileInfo, &end, sizeof(end));
#else
        return ::ftruncate(fd, off_t(size)) == 0;
#endif
    }
    bool Sync() {
#ifdef _WIN32
        return FlushFileBuffers(handle);
#else
        return ::fsync(fd) == 0;
#endif
    }

private:
#ifdef _WIN32
    HANDLE handle = INVALID_HANDLE_VALUE;
#else
    int fd = -1;
#endif
};

bool BlobPack::Exists(const fs::path& folder) {
    std::error_code ec;
    return fs::exists(folder / "pack.idx", ec) || fs::exists(DataPath(folder, 0), ec);
}

std::unique_ptr<BlobPack> BlobPack::Open(const fs::path& folder, Mode mode) {
    std::error_code ec;
    if (mode == Mode::Read && !Exists(folder)) return nullptr;
    if (mode == Mode::Write) fs::create_directories(folder, ec);
    auto pack = std::unique_ptr<BlobPack>(new BlobPack);
    pack->folder = folder;
    if (mode == Mode::Write) {
        pack->lock = RawFile::Open(folder / "pack.lock", RawFile::Kind::Lock);
        pack->writable = pack->lock != nullptr;
    }
    if (!pack->Load()) return nullptr;
    return pack;
}

bool BlobPack::Peek(const fs::path& folder, std::string_view name_in, std::vector<std::uint8_t>& out) {
    out.clear();
    const auto name = PackName(name_in);
    auto index = RawFile::Open(folder / "pack.idx", RawFile::Kind::Read);
    if (!index) return false;
    // The last entry of the name says where it is (a remove: nowhere).
    std::optional<Entry> found;
    const std::uint64_t size = index->Size();
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    if (size != 0 && !index->ReadAt(0, bytes.data(), bytes.size())) return false;
    std::uint64_t at = 0;
    while (at + EntryHeader <= size) {
        const std::uint8_t* e = bytes.data() + at;
        const std::uint16_t name_len = GetAt<std::uint16_t>(e + 6);
        if (GetAt<std::uint32_t>(e) != EntryMagic || name_len == 0 || name_len > MaxName ||
            at + EntryHeader + name_len > size) {
            break;
        }
        if (name_len == name.size() && std::memcmp(e + EntryHeader, name.data(), name_len) == 0 &&
            GetAt<std::uint64_t>(e + EntryHeader - 8) ==
                (XXH3_64bits(e, EntryHeader - 8) ^ XXH3_64bits(e + EntryHeader, name_len))) {
            if (e[4] == OpPut) {
                found = Entry{GetAt<std::uint64_t>(e + 16), GetAt<std::int64_t>(e + 24),
                              GetAt<std::uint32_t>(e + 8),  GetAt<std::uint32_t>(e + 12),
                              0,                            name_len,
                              GetAt<std::uint64_t>(e + 32)};
            } else if (e[4] == OpRemove) {
                found.reset();
            }
        }
        at += EntryHeader + name_len;
    }
    if (!found || found->size > MaxBlob) return false;
    const auto file = RawFile::Open(DataPath(folder, found->file), RawFile::Kind::Read);
    if (!file) return false;
    std::vector<std::uint8_t> record(RecordHeader + name.size() + found->size);
    if (!file->ReadAt(found->offset, record.data(), record.size()) ||
        GetAt<std::uint32_t>(record.data()) != RecordMagic ||
        GetAt<std::uint16_t>(record.data() + 4) != name.size() ||
        std::memcmp(record.data() + RecordHeader, name.data(), name.size()) != 0) {
        return false;
    }
    const std::span<const std::uint8_t> data{record.data() + RecordHeader + name.size(), found->size};
    if (GetAt<std::uint64_t>(record.data() + 12) != DataCheck(name, data)) return false;
    out.assign(data.begin(), data.end());
    return true;
}

BlobPack::~BlobPack() = default;

std::shared_ptr<BlobPack::RawFile> BlobPack::DataFile(std::uint32_t file) const {
    return file < data_files.size() ? data_files[file] : nullptr;
}

std::string_view BlobPack::NameOf(const Entry& entry) const {
    return std::string_view{names}.substr(entry.name_off, entry.name_len);
}

bool BlobPack::ApplyEntry(std::uint8_t op, std::string_view name, const Entry& entry) {
    const std::uint64_t key = NameHash(name);
    auto it = entries.find(key);
    if (op == OpRemove) {
        if (it != entries.end()) {
            live_bytes -= it->second.size;
            entries.erase(it);
        }
        return true;
    }
    if (op == OpTouch) {
        if (it != entries.end()) it->second.time = entry.time;
        return true;
    }
    Entry stored = entry;
    if (it != entries.end() && NameOf(it->second) == name) {
        stored.name_off = it->second.name_off;
        live_bytes -= it->second.size;
    } else {
        stored.name_off = std::uint32_t(names.size());
        names.append(name);
    }
    stored.name_len = std::uint16_t(name.size());
    live_bytes += stored.size;
    entries[key] = stored;
    return true;
}

bool BlobPack::Load() {
    const auto kind = writable ? RawFile::Kind::Write : RawFile::Kind::Read;
    // pack-NNN.dat, with gaps where a file was dropped (DropFile).
    std::uint32_t count = 0;
    {
        std::error_code ec;
        for (fs::directory_iterator it{folder, ec}, end; !ec && it != end; it.increment(ec)) {
            const auto name = it->path().filename().string();
            unsigned number = 0;
            char tail = 0;
            if (name.size() >= 12 && name.starts_with("pack-") && name.ends_with(".dat") &&
                std::sscanf(name.c_str(), "pack-%u.da%c", &number, &tail) == 2 && number < 100000) {
                count = std::max(count, std::uint32_t(number + 1));
            }
        }
    }
    data_files.resize(count);
    data_ends.assign(count, 0);
    for (std::uint32_t file = 0; file < count; ++file) {
        std::error_code ec;
        const auto path = DataPath(folder, file);
        if (!fs::exists(path, ec)) continue;
        auto raw = RawFile::Open(path, kind);
        if (!raw) return false;
        data_ends[file] = raw->Size();
        data_files[file] = std::move(raw);
    }
    std::error_code ec;
    const bool had_index = fs::exists(folder / "pack.idx", ec);
    if (writable || had_index) {
        index = RawFile::Open(folder / "pack.idx", kind);
        if (!index) return false;
    }
    if (!had_index) return data_files.empty() || Rebuild();
    const std::uint64_t size = index->Size();
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    if (size != 0 && !index->ReadAt(0, bytes.data(), bytes.size())) return false;
    std::uint64_t at = 0;
    while (at + EntryHeader <= size) {
        const std::uint8_t* e = bytes.data() + at;
        const std::uint16_t name_len = GetAt<std::uint16_t>(e + 6);
        if (GetAt<std::uint32_t>(e) != EntryMagic || name_len == 0 || name_len > MaxName ||
            at + EntryHeader + name_len > size) {
            break;
        }
        const std::uint64_t check = XXH3_64bits(e, EntryHeader - 8) ^
                                    XXH3_64bits(e + EntryHeader, name_len);
        if (GetAt<std::uint64_t>(e + EntryHeader - 8) != check) break;
        const std::uint8_t op = e[4];
        Entry entry{GetAt<std::uint64_t>(e + 16), GetAt<std::int64_t>(e + 24), GetAt<std::uint32_t>(e + 8),
                    GetAt<std::uint32_t>(e + 12), 0, name_len, GetAt<std::uint64_t>(e + 32)};
        const std::string_view name{reinterpret_cast<const char*>(e + EntryHeader), name_len};
        // A stored blob must lie inside its data file (data written before the index entry).
        if (op == OpPut && (entry.file >= data_files.size() ||
                            (data_files[entry.file] &&
                             entry.offset + RecordHeader + name_len + entry.size > data_ends[entry.file]))) {
            break;
        }
        // In a dropped file: put again elsewhere later in the index (DropFile drops empty files).
        if (op == OpPut && !data_files[entry.file]) {
            ++index_entries;
            at += EntryHeader + name_len;
            continue;
        }
        ApplyEntry(op, name, entry);
        ++index_entries;
        at += EntryHeader + name_len;
    }
    index_end = at;
    if (at != size && writable) index->Truncate(at); // a torn or foreign tail
    // A blob put again later than one in a dropped file, then the process killed before... a put
    // whose data file is gone and was never put again is lost: dropped from the map.
    for (auto it = entries.begin(); it != entries.end();) {
        if (!DataFile(it->second.file)) {
            live_bytes -= it->second.size;
            it = entries.erase(it);
        } else {
            ++it;
        }
    }
    // A file a write again emptied, the process stopped before it was deleted.
    if (writable && data_files.size() > 1) {
        std::vector<std::uint32_t> live(data_files.size(), 0);
        for (const auto& [key, entry] : entries) ++live[entry.file];
        for (std::uint32_t file = 0; file + 1 < data_files.size(); ++file) {
            if (data_files[file] && live[file] == 0) {
                data_files[file].reset();
                data_ends[file] = 0;
                std::error_code ec;
                fs::remove(DataPath(folder, file), ec);
            }
        }
    }
    // The index only grows (a touch per blob stored again): written again when mostly stale.
    if (writable && index_entries > 2 * entries.size() + 4096) CompactIndex();
    return true;
}

bool BlobPack::Rebuild() {
    // Every record of every data file, in order: a later one of a name replaces an earlier one.
    const auto now = Time::clock::now().time_since_epoch().count();
    std::vector<std::uint8_t> header(RecordHeader + MaxName);
    for (std::uint32_t file = 0; file < data_files.size(); ++file) {
        if (!data_files[file]) continue;
        std::uint64_t at = 0;
        while (at + RecordHeader <= data_ends[file]) {
            if (!data_files[file]->ReadAt(at, header.data(), RecordHeader)) break;
            const std::uint16_t name_len = GetAt<std::uint16_t>(header.data() + 4);
            const std::uint32_t size = GetAt<std::uint32_t>(header.data() + 8);
            if (GetAt<std::uint32_t>(header.data()) != RecordMagic || name_len == 0 || name_len > MaxName ||
                size > MaxBlob || at + RecordHeader + name_len + size > data_ends[file] ||
                !data_files[file]->ReadAt(at + RecordHeader, header.data() + RecordHeader, name_len)) {
                break;
            }
            const std::string_view name{reinterpret_cast<const char*>(header.data() + RecordHeader), name_len};
            ApplyEntry(OpPut, name,
                       Entry{at, now, file, size, 0, name_len, GetAt<std::uint64_t>(header.data() + 12)});
            at += RecordHeader + name_len + size;
        }
        if (at != data_ends[file] && writable) {
            data_files[file]->Truncate(at);
            data_ends[file] = at;
        }
    }
    return !writable || CompactIndex();
}

bool BlobPack::AppendIndex(std::uint8_t op, std::string_view name, const Entry& entry) {
    std::vector<std::uint8_t> e(EntryHeader + name.size());
    PutAt(e.data(), EntryMagic);
    e[4] = op;
    PutAt<std::uint16_t>(e.data() + 6, std::uint16_t(name.size()));
    PutAt(e.data() + 8, entry.file);
    PutAt(e.data() + 12, entry.size);
    PutAt(e.data() + 16, entry.offset);
    PutAt(e.data() + 24, entry.time);
    PutAt(e.data() + 32, entry.check);
    std::memcpy(e.data() + EntryHeader, name.data(), name.size());
    PutAt(e.data() + EntryHeader - 8,
          XXH3_64bits(e.data(), EntryHeader - 8) ^ XXH3_64bits(name.data(), name.size()));
    if (!index->WriteAt(index_end, e.data(), e.size())) return false;
    index_end += e.size();
    ++index_entries;
    return true;
}

bool BlobPack::CompactIndex() {
    // Written beside it, then put in its place.
    const auto temp_path = folder / "pack.idx.new";
    {
        std::error_code ec;
        fs::remove(temp_path, ec);
        auto temp = RawFile::Open(temp_path, RawFile::Kind::Write);
        if (!temp) return false;
        auto old = std::move(index);
        index = std::move(temp);
        const std::uint64_t old_end = index_end, old_entries = index_entries;
        index_end = 0;
        index_entries = 0;
        bool ok = true;
        for (const auto& [key, entry] : entries) {
            ok = ok && AppendIndex(OpPut, NameOf(entry), entry);
        }
        ok = ok && index->Sync();
        index.reset();
        if (!ok) {
            fs::remove(temp_path, ec);
            index = std::move(old);
            index_end = old_end;
            index_entries = old_entries;
            return false;
        }
        old.reset();
    }
    std::error_code ec;
    fs::rename(temp_path, folder / "pack.idx", ec);
    index = RawFile::Open(folder / "pack.idx", RawFile::Kind::Write);
    return !ec && index != nullptr;
}

bool BlobPack::Has(std::string_view name_in) const {
    const auto name = PackName(name_in);
    std::shared_lock lock{map_mutex};
    const auto it = entries.find(NameHash(name));
    return it != entries.end() && NameOf(it->second) == name;
}

bool BlobPack::Get(std::string_view name_in, std::vector<std::uint8_t>& out) const {
    out.clear();
    const auto name = PackName(name_in);
    Entry entry;
    std::shared_ptr<RawFile> file;
    {
        std::shared_lock lock{map_mutex};
        const auto it = entries.find(NameHash(name));
        if (it == entries.end() || NameOf(it->second) != name) return false;
        entry = it->second;
        file = DataFile(entry.file);
    }
    if (!file) return false;
    std::vector<std::uint8_t> record(RecordHeader + name.size() + entry.size);
    if (!file->ReadAt(entry.offset, record.data(), record.size()) ||
        GetAt<std::uint32_t>(record.data()) != RecordMagic ||
        GetAt<std::uint16_t>(record.data() + 4) != name.size() ||
        GetAt<std::uint32_t>(record.data() + 8) != entry.size ||
        std::memcmp(record.data() + RecordHeader, name.data(), name.size()) != 0) {
        return false;
    }
    const std::span<const std::uint8_t> data{record.data() + RecordHeader + name.size(), entry.size};
    if (GetAt<std::uint64_t>(record.data() + 12) != DataCheck(name, data)) return false;
    out.assign(data.begin(), data.end());
    return true;
}

bool BlobPack::PutLocked(const std::string& name, std::span<const std::uint8_t> data, Time time) {
    if (!writable || name.empty() || name.size() > MaxName || data.size() > MaxBlob) return false;
    const std::size_t record_size = RecordHeader + name.size() + data.size();
    if (data_files.empty() || !data_files.back() || data_ends.back() + record_size > DataFileLimit) {
        const auto file = std::uint32_t(data_files.size());
        auto raw = RawFile::Open(DataPath(folder, file), RawFile::Kind::Write);
        if (!raw) return false;
        std::unique_lock lock{map_mutex};
        data_ends.push_back(raw->Size());
        data_files.push_back(std::move(raw));
    }
    const auto file = std::uint32_t(data_files.size() - 1);
    std::vector<std::uint8_t> record(record_size);
    const std::uint64_t check = DataCheck(name, data);
    PutAt(record.data(), RecordMagic);
    PutAt<std::uint16_t>(record.data() + 4, std::uint16_t(name.size()));
    PutAt<std::uint32_t>(record.data() + 8, std::uint32_t(data.size()));
    PutAt(record.data() + 12, check);
    std::memcpy(record.data() + RecordHeader, name.data(), name.size());
    if (!data.empty()) std::memcpy(record.data() + RecordHeader + name.size(), data.data(), data.size());
    const Entry entry{data_ends[file], time.time_since_epoch().count(), file, std::uint32_t(data.size()), 0,
                      std::uint16_t(name.size()), check};
    // The data first, then the entry naming it: an entry never points at missing data.
    if (!data_files[file]->WriteAt(entry.offset, record.data(), record.size())) return false;
    {
        std::unique_lock lock{map_mutex};
        data_ends[file] += record.size();
    }
    if (!AppendIndex(OpPut, name, entry)) return false;
    std::unique_lock lock{map_mutex};
    return ApplyEntry(OpPut, name, entry);
}

bool BlobPack::Put(std::string_view name, std::span<const std::uint8_t> data, Time time) {
    std::scoped_lock lock{append_mutex};
    return PutLocked(PackName(name), data, time);
}

bool BlobPack::PutIfAbsent(std::string_view name_in, std::span<const std::uint8_t> data) {
    const auto name = PackName(name_in);
    std::scoped_lock lock{append_mutex};
    {
        std::shared_lock map_lock{map_mutex};
        const auto it = entries.find(NameHash(name));
        if (it != entries.end() && NameOf(it->second) == name) return true;
    }
    return PutLocked(name, data, Time::clock::now());
}

bool BlobPack::Touch(std::string_view name_in, Time time) {
    const auto name = PackName(name_in);
    std::scoped_lock lock{append_mutex};
    Entry entry;
    {
        std::shared_lock map_lock{map_mutex};
        const auto it = entries.find(NameHash(name));
        if (!writable || it == entries.end() || NameOf(it->second) != name) return false;
        entry = it->second;
    }
    entry.time = time.time_since_epoch().count();
    if (!AppendIndex(OpTouch, name, entry)) return false;
    std::unique_lock map_lock{map_mutex};
    return ApplyEntry(OpTouch, name, entry);
}

bool BlobPack::Remove(std::string_view name_in) {
    const auto name = PackName(name_in);
    std::scoped_lock lock{append_mutex};
    if (!writable) return false;
    {
        std::shared_lock map_lock{map_mutex};
        const auto it = entries.find(NameHash(name));
        if (it == entries.end() || NameOf(it->second) != name) return true;
    }
    if (!AppendIndex(OpRemove, name, Entry{})) return false;
    std::unique_lock map_lock{map_mutex};
    return ApplyEntry(OpRemove, name, Entry{});
}

std::vector<BlobPack::Listed> BlobPack::List(const Filter& filter) const {
    std::vector<Listed> listed;
    std::shared_lock lock{map_mutex};
    for (const auto& [key, entry] : entries) {
        const auto name = NameOf(entry);
        if (filter && !filter(name)) continue;
        listed.push_back({std::string{name}, Time{Time::duration{entry.time}}, entry.size});
    }
    return listed;
}

std::size_t BlobPack::Count(const Filter& filter) const {
    std::shared_lock lock{map_mutex};
    if (!filter) return entries.size();
    std::size_t count = 0;
    for (const auto& [key, entry] : entries) count += filter(NameOf(entry));
    return count;
}

std::uint64_t BlobPack::LiveBytes() const {
    std::shared_lock lock{map_mutex};
    return live_bytes;
}

std::uint64_t BlobPack::FileBytes() const {
    std::shared_lock lock{map_mutex};
    std::uint64_t bytes = 0;
    for (const auto end : data_ends) bytes += end;
    return bytes;
}

bool BlobPack::Sync() {
    std::scoped_lock lock{append_mutex};
    bool ok = !index || index->Sync();
    for (auto& file : data_files) ok = (!file || file->Sync()) && ok;
    return ok;
}

std::uint64_t BlobPack::CheckOf(std::string_view name, std::span<const std::uint8_t> data) {
    return DataCheck(PackName(name), data);
}

bool BlobPack::PutIfUnchanged(std::string_view name_in, std::span<const std::uint8_t> data, Time time,
                              std::uint64_t check) {
    const auto name = PackName(name_in);
    std::scoped_lock lock{append_mutex};
    {
        std::shared_lock map_lock{map_mutex};
        const auto it = entries.find(NameHash(name));
        if (it == entries.end() || NameOf(it->second) != name || it->second.check != check) return false;
    }
    return PutLocked(name, data, time);
}

std::uint32_t BlobPack::DataFileCount() const {
    std::shared_lock lock{map_mutex};
    return std::uint32_t(data_files.size());
}

std::vector<BlobPack::Listed> BlobPack::ListFile(std::uint32_t file) const {
    std::vector<Listed> listed;
    std::shared_lock lock{map_mutex};
    for (const auto& [key, entry] : entries) {
        if (entry.file == file) {
            listed.push_back({std::string{NameOf(entry)}, Time{Time::duration{entry.time}}, entry.size});
        }
    }
    return listed;
}

std::uint32_t BlobPack::Roll() {
    std::scoped_lock lock{append_mutex};
    if (!writable) return std::uint32_t(data_files.size());
    if (!data_files.empty() && data_files.back() && data_ends.back() == 0) {
        return std::uint32_t(data_files.size() - 1); // the newest is empty already
    }
    const auto file = std::uint32_t(data_files.size());
    auto raw = RawFile::Open(DataPath(folder, file), RawFile::Kind::Write);
    if (!raw) return file;
    std::unique_lock map_lock{map_mutex};
    data_ends.push_back(raw->Size());
    data_files.push_back(std::move(raw));
    return file;
}

bool BlobPack::DropFile(std::uint32_t file) {
    std::scoped_lock lock{append_mutex};
    if (!writable || file + 1 >= data_files.size() || !data_files[file]) return false;
    {
        std::shared_lock map_lock{map_mutex};
        for (const auto& [key, entry] : entries) {
            if (entry.file == file) return false;
        }
    }
    // The index's entries for it are put again elsewhere; written without them first, so a
    // restart reads no entry into a missing file (Load skips any anyway).
    if (!CompactIndex()) return false;
    std::shared_ptr<RawFile> raw;
    {
        std::unique_lock map_lock{map_mutex};
        raw = std::move(data_files[file]); // a read in flight keeps its handle
        data_ends[file] = 0;
    }
    raw.reset();
    std::error_code ec;
    fs::remove(DataPath(folder, file), ec); // shared for delete: gone once the last reader closes
    return true;
}

PackedFiles PackLooseFiles(BlobPack& pack, const std::filesystem::path& folder, bool with_chunks,
                           const BlobPack::Filter& wanted, const PackEncode& encode,
                           std::stop_token stop) {
    namespace fs = std::filesystem;
    PackedFiles result;
    if (!pack.Writable()) return result;
    struct Loose {
        fs::path path;
        std::string name;
    };
    std::vector<Loose> files;
    const auto add_from = [&](const fs::path& dir, std::string_view prefix) {
        std::error_code ec;
        for (fs::directory_iterator it{dir, ec}, end; !ec && it != end; it.increment(ec)) {
            std::error_code type_ec;
            if (!it->is_regular_file(type_ec)) continue;
            const auto file_name = it->path().filename().string();
            if (file_name.find(".tmp") != std::string::npos) continue; // a writer's leftover
            auto name = PackName(std::string{prefix} + file_name);
            if (wanted(name)) files.push_back({it->path(), std::move(name)});
        }
    };
    add_from(folder, "");
    if (with_chunks) add_from(folder / "chunks", "chunks/");
    // Several threads: a file is mostly waiting for the disk and the file system (open, read,
    // delete), not the CPU. Puts take the pack's append lock in turn.
    const unsigned workers = std::clamp(std::thread::hardware_concurrency() / 2, 2u, 8u);
    const auto in_parallel = [&](std::size_t count, const auto& work) {
        std::atomic<std::size_t> next{0};
        std::vector<std::jthread> pool;
        for (unsigned t = 0; t < workers; ++t) {
            pool.emplace_back([&] {
                for (std::size_t i; !stop.stop_requested() && (i = next.fetch_add(1)) < count;) work(i);
            });
        }
    };
    std::atomic<std::size_t> packed{0}, stale{0}, failed{0};
    constexpr std::size_t Batch = 16384; // flushed to the disk once per batch, then its files deleted
    std::vector<std::uint8_t> done;
    for (std::size_t at = 0; at < files.size() && !stop.stop_requested();) {
        const std::size_t count = std::min(files.size() - at, Batch);
        done.assign(count, 0);
        in_parallel(count, [&](std::size_t n) {
            const auto& file = files[at + n];
            if (pack.Has(file.name)) {
                ++stale;
                done[n] = 1;
                return;
            }
            std::error_code ec;
            const auto time = fs::last_write_time(file.path, ec);
            std::ifstream in{file.path, std::ios::binary | std::ios::ate};
            if (ec || !in) {
                ++failed;
                return;
            }
            const auto size = static_cast<std::streamoff>(in.tellg());
            std::vector<std::uint8_t> raw(size > 0 ? static_cast<std::size_t>(size) : 0);
            in.seekg(0);
            if (size < 0 || (size > 0 && !in.read(reinterpret_cast<char*>(raw.data()), size))) {
                ++failed;
                return;
            }
            in.close();
            if (raw.empty()) { // a torn write of an earlier build: nothing to keep
                ++stale;
                done[n] = 1;
                return;
            }
            const auto data = encode ? encode(file.name, std::move(raw)) : std::move(raw);
            std::vector<std::uint8_t> back;
            if (data.empty() || !pack.Put(file.name, data, time) || !pack.Get(file.name, back) ||
                back != data) {
                ++failed;
                return;
            }
            ++packed;
            done[n] = 1;
        });
        if (!pack.Sync()) break; // the files stay: next start
        // Deleted even when stopped: what this batch put is on the disk.
        std::atomic<std::size_t> next{0};
        {
            std::vector<std::jthread> pool;
            for (unsigned t = 0; t < workers; ++t) {
                pool.emplace_back([&] {
                    for (std::size_t n; (n = next.fetch_add(1)) < count;) {
                        std::error_code ec;
                        if (done[n]) fs::remove(files[at + n].path, ec);
                    }
                });
            }
        }
        at += count;
    }
    result.packed = packed;
    result.stale = stale;
    result.failed = failed;
    if (with_chunks) {
        std::error_code ec;
        fs::remove(folder / "chunks", ec); // only when empty
    }
    return result;
}

} // namespace Storage

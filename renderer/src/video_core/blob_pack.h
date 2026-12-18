// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// PERF-SGT-443: a folder's blobs kept in a few pack files instead of a file each. GT7's shader store
// held 529,640 files and its driver cache 687,451 (a file per translation, per pipeline and per
// shared chunk); Windows and anti-virus pay for every one, and deleting a store took the user
// minutes. A pack is:
//   pack-NNN.dat  records appended one after another: "RPK1", name length, size, a checksum of
//                 name and data, the name, the data. A record names itself, so the index can be
//                 made again from the data alone.
//   pack.idx      entries appended for each change (stored, touched, removed): where the record
//                 is, its size and write time. Read whole at open; a torn last entry (the process
//                 killed while writing it) is cut off. Made again from the data if it's missing.
//   pack.lock     held while a process writes: a second one (another game, the converter) opens
//                 the pack read-only.
// Put hands the record and then its index entry to the operating system before it returns, so a
// blob that was stored survives the process being killed, as a file written whole did. Names are
// kept in lower case (Windows file names were compared without case).
namespace Storage {

class BlobPack {
public:
    using Time = std::filesystem::file_time_type;
    enum class Mode { Write, Read };
    struct Listed {
        std::string name;
        Time time;
        std::uint32_t size;
    };
    using Filter = std::function<bool(std::string_view)>;

    /// Opens the pack in `folder`. Write creates it and takes the folder's lock; when another
    /// process holds the lock the pack is opened read-only (Writable() is false). Null when the
    /// folder can't be read (Read: or holds no pack).
    static std::unique_ptr<BlobPack> Open(const std::filesystem::path& folder, Mode mode);
    /// Whether a folder holds a pack.
    static bool Exists(const std::filesystem::path& folder);
    /// One blob of a folder's pack, without opening it (no lock, no map of every blob): its index
    /// is read once for that name. A store's version, before the store is chosen.
    static bool Peek(const std::filesystem::path& folder, std::string_view name,
                     std::vector<std::uint8_t>& out);
    ~BlobPack();
    BlobPack(const BlobPack&) = delete;
    BlobPack& operator=(const BlobPack&) = delete;

    [[nodiscard]] bool Writable() const { return writable; }
    [[nodiscard]] const std::filesystem::path& Folder() const { return folder; }

    [[nodiscard]] bool Has(std::string_view name) const;
    /// The blob's data, checked against its record. False (out cleared) when missing or damaged.
    bool Get(std::string_view name, std::vector<std::uint8_t>& out) const;
    /// Stores a blob (in place of any earlier one of that name), handed to the OS on return.
    bool Put(std::string_view name, std::span<const std::uint8_t> data, Time time = Time::clock::now());
    /// Stores it only if no blob has that name (shared chunks written by several threads at once).
    /// True when the name is stored after the call.
    bool PutIfAbsent(std::string_view name, std::span<const std::uint8_t> data);
    /// A new write time for a stored blob, without writing it again.
    bool Touch(std::string_view name, Time time = Time::clock::now());
    bool Remove(std::string_view name);

    [[nodiscard]] std::vector<Listed> List(const Filter& filter = {}) const;
    [[nodiscard]] std::size_t Count(const Filter& filter = {}) const;
    [[nodiscard]] std::uint64_t LiveBytes() const;
    [[nodiscard]] std::uint64_t FileBytes() const;
    /// Flushed to the disk (the converter, before it deletes the loose files).
    bool Sync();

    // PERF-SGT-443: a data file written again (the driver cache's chunks with a dictionary): its
    // live blobs are put anew, which appends them to the newest file, and the emptied file is
    // dropped. Data file numbers then have gaps.
    /// One past the highest data file number.
    [[nodiscard]] std::uint32_t DataFileCount() const;
    /// The live blobs whose data is in `file`.
    [[nodiscard]] std::vector<Listed> ListFile(std::uint32_t file) const;
    /// The next blob goes to a new data file; returns its number (every earlier file is closed).
    std::uint32_t Roll();
    /// Deletes a data file that holds no live blob (not the newest). False if it holds one.
    bool DropFile(std::uint32_t file);
    /// The check a blob's record keeps of its data (as stored).
    static std::uint64_t CheckOf(std::string_view name, std::span<const std::uint8_t> data);
    /// Stores it only while the blob of that name still holds what `check` was taken of (not
    /// stored again or removed meanwhile).
    bool PutIfUnchanged(std::string_view name, std::span<const std::uint8_t> data, Time time,
                        std::uint64_t check);

    class RawFile;

private:
    struct Entry {
        std::uint64_t offset;
        std::int64_t time;
        std::uint32_t file;
        std::uint32_t size;
        std::uint32_t name_off;
        std::uint16_t name_len;
        std::uint64_t check;
    };
    BlobPack() = default;
    bool Load();
    bool Rebuild();
    bool CompactIndex();
    bool AppendIndex(std::uint8_t op, std::string_view name, const Entry& entry);
    bool PutLocked(const std::string& name, std::span<const std::uint8_t> data, Time time);
    std::shared_ptr<RawFile> DataFile(std::uint32_t file) const;
    bool ApplyEntry(std::uint8_t op, std::string_view name, const Entry& entry);
    std::string_view NameOf(const Entry& entry) const;

    std::filesystem::path folder;
    bool writable{};
    std::unique_ptr<RawFile> lock;
    std::unique_ptr<RawFile> index;
    std::uint64_t index_end{};
    std::uint64_t index_entries{};
    std::vector<std::shared_ptr<RawFile>> data_files;
    std::vector<std::uint64_t> data_ends;

    mutable std::shared_mutex map_mutex;
    std::mutex append_mutex;
    std::unordered_map<std::uint64_t, Entry> entries; // by XXH3 of the name
    std::string names;                                // every name once, Entry::name_off
    std::uint64_t live_bytes{};
};

/// Lower case, '/' between folders: a blob's name in a pack.
std::string PackName(std::string_view name);

/// PERF-SGT-443: moves the loose files of a folder (those earlier builds wrote, a file per blob) into
/// its pack: the files `wanted` names (file names; "chunks/<file>" too with `with_chunks`), stored
/// as `encode` makes them, with their write times. In batches: put, read back and compared, flushed
/// to the disk, and only then the files deleted. A blob the pack has already wins (the file is
/// older). `stop` ends it between files; the rest moves at the next start.
struct PackedFiles {
    std::size_t packed{};
    std::size_t stale{};
    std::size_t failed{};
};
using PackEncode = std::function<std::vector<std::uint8_t>(std::string_view name,
                                                           std::vector<std::uint8_t>&& raw)>;
PackedFiles PackLooseFiles(BlobPack& pack, const std::filesystem::path& folder, bool with_chunks,
                           const BlobPack::Filter& wanted, const PackEncode& encode,
                           std::stop_token stop);

} // namespace Storage

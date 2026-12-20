// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib>
#include <cstring>
#include <vector>

#include <boost/container/static_vector.hpp>
#include <gtest/gtest.h>

#include "common/serdes.h"

void Common::Log::VLog(Class, Level, const char* file, int line, const char*, fmt::string_view,
                       fmt::format_args) {
    ADD_FAILURE() << "Unexpected serialization assertion at " << file << ':' << line;
}
void assert_fail_impl() {
    std::abort();
}
void unreachable_impl() {
    std::abort();
}

namespace {

struct Entry {
    u32 location;
    u32 offset;
};
using List = boost::container::static_vector<Entry, 8>;

// The unused slots hold what the memory held before, as for a list built on the stack.
void Scribble(List& list, u8 fill) {
    auto* slots = reinterpret_cast<u8*>(list.data() + list.size());
    std::memset(slots, fill, (list.capacity() - list.size()) * sizeof(Entry));
}

std::vector<u8> Stored(const List& list) {
    Serialization::Archive ar;
    Serialization::Writer writer{ar};
    writer.WriteInlineList(list);
    return ar.TakeOff();
}

std::vector<u8> RawBytes(const List& list) {
    std::vector<u8> bytes(sizeof(List));
    std::memcpy(bytes.data(), &list, sizeof(List));
    return bytes;
}

} // namespace

TEST(SerdesInlineList, UnusedSlotsAreStoredAsZeros) {
    List a{{1, 16}, {2, 32}};
    List b{{1, 16}, {2, 32}};
    Scribble(a, 0xAB);
    Scribble(b, 0x5C);
    const auto stored = Stored(a);
    EXPECT_EQ(stored, Stored(b));

    // The layout is unchanged: the bytes of the list, with zeros in the unused slots only.
    auto expected = RawBytes(a);
    const auto used =
        reinterpret_cast<const u8*>(a.data() + a.size()) - reinterpret_cast<const u8*>(&a);
    std::memset(expected.data() + used, 0, (a.capacity() - a.size()) * sizeof(Entry));
    EXPECT_EQ(stored, expected);
}

TEST(SerdesInlineList, EmptyAndFullListsReadBack) {
    for (const std::size_t count : {std::size_t{0}, std::size_t{8}}) {
        List list;
        for (std::size_t i = 0; i < count; ++i)
            list.push_back({u32(i), u32(i * 4)});
        Scribble(list, 0xEE);
        auto stored = Stored(list);
        ASSERT_EQ(stored.size(), sizeof(List));

        Serialization::Archive ar{std::move(stored)};
        Serialization::Reader reader{ar};
        List read;
        reader.Read(&read, sizeof(read));
        ASSERT_EQ(read.size(), count);
        for (std::size_t i = 0; i < count; ++i) {
            EXPECT_EQ(read[i].location, i);
            EXPECT_EQ(read[i].offset, i * 4);
        }
    }
}

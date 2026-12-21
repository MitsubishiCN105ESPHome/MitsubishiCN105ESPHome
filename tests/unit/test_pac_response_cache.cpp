/// test_pac_response_cache.cpp — Tests for cn105_protocol::PacResponseCache (the replies served to the
/// upstream controller in normal mode).
/// Deps: pac_response_cache.h, cn105_protocol.h (production code, no mocks needed)
///
/// The ordering around a functions write is the risky part: the controller must never be answered with
/// function settings from before a write. These tests replay that sequence step by step.
#include <gtest/gtest.h>
#include <vector>
#include "pac_response_cache.h"

using cn105_protocol::PacResponseCache;
using Lookup = PacResponseCache::Lookup;

namespace {
constexpr uint32_t kFloorMs = 30000;
constexpr uint32_t kInterval = 2000;

// A reply payload: code, then `fill` repeated (the real replies are 16 bytes).
std::vector<uint8_t> reply(uint8_t code, uint8_t fill, size_t length = 16) {
    std::vector<uint8_t> payload(length, fill);
    payload[0] = code;
    return payload;
}

bool store(PacResponseCache& cache, const std::vector<uint8_t>& payload, uint32_t now_ms) {
    return cache.store(payload.data(), static_cast<int>(payload.size()), now_ms);
}

Lookup look(const PacResponseCache& cache, uint8_t code, uint32_t now_ms,
            const PacResponseCache::Entry** entry = nullptr) {
    const PacResponseCache::Entry* found = nullptr;
    const Lookup result = cache.lookup(code, now_ms, kInterval, kFloorMs, &found);
    if (entry) *entry = found;
    return result;
}
}  // namespace

// ════════════════════════════════════════════════════════════════
// Store and lookup
// ════════════════════════════════════════════════════════════════

TEST(PacResponseCache, EmptyCacheHasNothingToServe) {
    PacResponseCache cache;
    EXPECT_EQ(look(cache, 0x02, 1000), Lookup::EMPTY);
}

TEST(PacResponseCache, StoredReplyIsServedUnchanged) {
    PacResponseCache cache;
    const auto payload = reply(0x03, 0x55);
    ASSERT_TRUE(store(cache, payload, 1000));
    const PacResponseCache::Entry* entry = nullptr;
    ASSERT_EQ(look(cache, 0x03, 1500, &entry), Lookup::HIT);
    ASSERT_NE(entry, nullptr);
    ASSERT_EQ(entry->len, payload.size());
    EXPECT_EQ(std::vector<uint8_t>(entry->data, entry->data + entry->len), payload);
}

TEST(PacResponseCache, EachCodeHasItsOwnSlot) {
    PacResponseCache cache;
    ASSERT_TRUE(store(cache, reply(0x02, 0x11), 1000));
    ASSERT_TRUE(store(cache, reply(0x03, 0x22), 1000));
    const PacResponseCache::Entry* settings = nullptr;
    const PacResponseCache::Entry* room = nullptr;
    ASSERT_EQ(look(cache, 0x02, 1000, &settings), Lookup::HIT);
    ASSERT_EQ(look(cache, 0x03, 1000, &room), Lookup::HIT);
    EXPECT_EQ(settings->data[1], 0x11);
    EXPECT_EQ(room->data[1], 0x22);
}

TEST(PacResponseCache, NewReplyReplacesTheOldOne) {
    PacResponseCache cache;
    ASSERT_TRUE(store(cache, reply(0x02, 0x11), 1000));
    ASSERT_TRUE(store(cache, reply(0x02, 0x99), 2000));
    const PacResponseCache::Entry* entry = nullptr;
    ASSERT_EQ(look(cache, 0x02, 2000, &entry), Lookup::HIT);
    EXPECT_EQ(entry->data[1], 0x99);
}

TEST(PacResponseCache, UnpolledCodeIsNotStoredAndEvictsNothing) {
    PacResponseCache cache;
    ASSERT_TRUE(store(cache, reply(0x02, 0x11), 1000));
    for (int code = 0; code <= 0xFF; ++code) {
        if (cn105_protocol::pac_cache_index_for_code(static_cast<uint8_t>(code)) >= 0) continue;
        EXPECT_FALSE(store(cache, reply(static_cast<uint8_t>(code), 0xEE), 1000)) << "code " << code;
        EXPECT_EQ(look(cache, static_cast<uint8_t>(code), 1000), Lookup::NOT_CACHEABLE);
    }
    const PacResponseCache::Entry* entry = nullptr;
    ASSERT_EQ(look(cache, 0x02, 1000, &entry), Lookup::HIT);
    EXPECT_EQ(entry->data[1], 0x11);
}

TEST(PacResponseCache, BadLengthsAreRejectedAndKeepTheOldEntry) {
    PacResponseCache cache;
    ASSERT_TRUE(store(cache, reply(0x06, 0x11), 1000));
    const auto empty = std::vector<uint8_t>{};
    EXPECT_FALSE(cache.store(empty.data(), 0, 1100));
    EXPECT_FALSE(cache.store(empty.data(), -1, 1100));
    EXPECT_FALSE(store(cache, reply(0x06, 0x22, PacResponseCache::kMaxPayloadBytes + 1), 1100));
    const PacResponseCache::Entry* entry = nullptr;
    ASSERT_EQ(look(cache, 0x06, 1100, &entry), Lookup::HIT);
    EXPECT_EQ(entry->data[1], 0x11);
}

TEST(PacResponseCache, LargestPayloadIsAccepted) {
    PacResponseCache cache;
    EXPECT_TRUE(store(cache, reply(0x06, 0x77, PacResponseCache::kMaxPayloadBytes), 1000));
    EXPECT_TRUE(store(cache, reply(0x06, 0x77, 1), 1000));
}

// ════════════════════════════════════════════════════════════════
// Age limit and stale latch
// ════════════════════════════════════════════════════════════════

TEST(PacResponseCache, ReadingExpiresAfterTheFloor) {
    PacResponseCache cache;
    ASSERT_TRUE(store(cache, reply(0x03, 0x11), 1000));
    EXPECT_EQ(look(cache, 0x03, 1000 + kFloorMs), Lookup::HIT);
    EXPECT_EQ(look(cache, 0x03, 1000 + kFloorMs + 1), Lookup::STALE);
}

TEST(PacResponseCache, LongPollIntervalStretchesTheLimitToTwoIntervals) {
    PacResponseCache cache;
    ASSERT_TRUE(store(cache, reply(0x03, 0x11), 1000));
    const PacResponseCache::Entry* entry = nullptr;
    EXPECT_EQ(cache.lookup(0x03, 1000 + 120000, 60000, kFloorMs, &entry), Lookup::HIT);
    EXPECT_EQ(cache.lookup(0x03, 1000 + 120001, 60000, kFloorMs, &entry), Lookup::STALE);
}

TEST(PacResponseCache, StaleReplyStaysStaleAfterTheAgeWraps) {
    PacResponseCache cache;
    ASSERT_TRUE(store(cache, reply(0x03, 0x11), 1000));
    cache.sweep(1000 + kFloorMs + 1, kInterval, kFloorMs);   // loop pass just after the limit
    // 2^32 ms later the unsigned age is 0 again: without the latch the entry would look fresh
    ASSERT_EQ(cn105_protocol::pac_cache_expired(1000, 1000, kInterval, kFloorMs), false);
    EXPECT_EQ(look(cache, 0x03, 1000), Lookup::STALE);
}

TEST(PacResponseCache, NewReplyClearsTheLatch) {
    PacResponseCache cache;
    ASSERT_TRUE(store(cache, reply(0x03, 0x11), 1000));
    cache.sweep(1000 + kFloorMs + 1, kInterval, kFloorMs);
    ASSERT_EQ(look(cache, 0x03, 1000 + kFloorMs + 1), Lookup::STALE);
    ASSERT_TRUE(store(cache, reply(0x03, 0x22), 50000));
    EXPECT_EQ(look(cache, 0x03, 50000), Lookup::HIT);
    cache.sweep(50001, kInterval, kFloorMs);
    EXPECT_EQ(look(cache, 0x03, 50001), Lookup::HIT);
}

TEST(PacResponseCache, SweepKeepsFreshEntriesFresh) {
    PacResponseCache cache;
    ASSERT_TRUE(store(cache, reply(0x03, 0x11), 1000));
    cache.sweep(1000 + kFloorMs, kInterval, kFloorMs);
    EXPECT_EQ(look(cache, 0x03, 1000 + kFloorMs), Lookup::HIT);
}

TEST(PacResponseCache, SweepIgnoresEmptyAndInvalidatedSlots) {
    PacResponseCache cache;
    cache.sweep(999999, kInterval, kFloorMs);   // must not touch empty slots
    ASSERT_TRUE(store(cache, reply(0x03, 0x11), 1000));
    cache.invalidate(0x03);
    cache.sweep(999999, kInterval, kFloorMs);
    EXPECT_EQ(look(cache, 0x03, 999999), Lookup::EMPTY);
}

// ════════════════════════════════════════════════════════════════
// Function settings: no age limit
// ════════════════════════════════════════════════════════════════

TEST(PacResponseCache, FunctionSettingsNeverExpire) {
    PacResponseCache cache;
    ASSERT_TRUE(store(cache, reply(0x20, 0x11), 1000));
    ASSERT_TRUE(store(cache, reply(0x22, 0x22), 1000));
    cache.sweep(1000 + 10 * kFloorMs, kInterval, kFloorMs);
    EXPECT_EQ(look(cache, 0x20, 1000 + 10 * kFloorMs), Lookup::HIT);
    EXPECT_EQ(look(cache, 0x22, 1000 + 10 * kFloorMs), Lookup::HIT);
}

TEST(PacResponseCache, ReadingsExpireWhileFunctionSettingsAreStillServed) {
    PacResponseCache cache;
    ASSERT_TRUE(store(cache, reply(0x02, 0x11), 1000));
    ASSERT_TRUE(store(cache, reply(0x20, 0x22), 1000));
    const uint32_t later = 1000 + 5 * kFloorMs;
    cache.sweep(later, kInterval, kFloorMs);
    EXPECT_EQ(look(cache, 0x02, later), Lookup::STALE);
    EXPECT_EQ(look(cache, 0x20, later), Lookup::HIT);
}

// ════════════════════════════════════════════════════════════════
// Invalidation
// ════════════════════════════════════════════════════════════════

TEST(PacResponseCache, InvalidateDropsOnlyThatCode) {
    PacResponseCache cache;
    ASSERT_TRUE(store(cache, reply(0x20, 0x11), 1000));
    ASSERT_TRUE(store(cache, reply(0x22, 0x22), 1000));
    cache.invalidate(0x20);
    EXPECT_EQ(look(cache, 0x20, 1000), Lookup::EMPTY);
    EXPECT_EQ(look(cache, 0x22, 1000), Lookup::HIT);
}

TEST(PacResponseCache, InvalidateOfUnknownCodeChangesNothing) {
    PacResponseCache cache;
    ASSERT_TRUE(store(cache, reply(0x02, 0x11), 1000));
    cache.invalidate(0x10);
    cache.invalidate(0xFF);
    EXPECT_EQ(look(cache, 0x02, 1000), Lookup::HIT);
}

TEST(PacResponseCache, StoreAfterInvalidateServesTheNewReply) {
    PacResponseCache cache;
    ASSERT_TRUE(store(cache, reply(0x20, 0x11), 1000));
    cache.invalidate(0x20);
    ASSERT_TRUE(store(cache, reply(0x20, 0x22), 2000));
    const PacResponseCache::Entry* entry = nullptr;
    ASSERT_EQ(look(cache, 0x20, 2000, &entry), Lookup::HIT);
    EXPECT_EQ(entry->data[1], 0x22);
}

// ════════════════════════════════════════════════════════════════
// The functions write sequence (setFunctions / writeFunctionsTable)
// The controller must never be answered with the values from before the write.
// ════════════════════════════════════════════════════════════════

namespace {
void invalidate_function_settings(PacResponseCache& cache) {
    cache.invalidate(0x20);
    cache.invalidate(0x22);
}
}  // namespace

TEST(PacResponseCacheFunctionsWrite, ControllerNeverSeesTheValuesFromBeforeTheWrite) {
    PacResponseCache cache;
    // before: the unit holds "old"
    ASSERT_TRUE(store(cache, reply(0x20, 0x01), 1000));
    ASSERT_TRUE(store(cache, reply(0x22, 0x01), 1000));

    // setFunctions(): the cache is dropped as soon as the write starts
    invalidate_function_settings(cache);
    EXPECT_EQ(look(cache, 0x20, 1100), Lookup::EMPTY);

    // step 2 reads the table back and refills the cache with the values from BEFORE the write
    ASSERT_TRUE(store(cache, reply(0x20, 0x01), 1200));
    ASSERT_TRUE(store(cache, reply(0x22, 0x01), 1300));
    EXPECT_EQ(look(cache, 0x20, 1300), Lookup::HIT);   // this is the window writeFunctionsTable() closes

    // writeFunctionsTable(): dropped again right before step 3 sends
    invalidate_function_settings(cache);
    EXPECT_EQ(look(cache, 0x20, 1400), Lookup::EMPTY);
    EXPECT_EQ(look(cache, 0x22, 1400), Lookup::EMPTY);

    // step 4 reads the table after the write: the cache holds what the unit holds now
    ASSERT_TRUE(store(cache, reply(0x20, 0x02), 1500));
    ASSERT_TRUE(store(cache, reply(0x22, 0x02), 1600));
    const PacResponseCache::Entry* part1 = nullptr;
    const PacResponseCache::Entry* part2 = nullptr;
    ASSERT_EQ(look(cache, 0x20, 1600, &part1), Lookup::HIT);
    ASSERT_EQ(look(cache, 0x22, 1600, &part2), Lookup::HIT);
    EXPECT_EQ(part1->data[1], 0x02);
    EXPECT_EQ(part2->data[1], 0x02);
}

TEST(PacResponseCacheFunctionsWrite, FailedStep4LeavesThemUnansweredRatherThanStale) {
    PacResponseCache cache;
    ASSERT_TRUE(store(cache, reply(0x20, 0x01), 1000));
    ASSERT_TRUE(store(cache, reply(0x22, 0x01), 1000));
    invalidate_function_settings(cache);                 // setFunctions()
    ASSERT_TRUE(store(cache, reply(0x20, 0x01), 1200));  // step 2
    ASSERT_TRUE(store(cache, reply(0x22, 0x01), 1300));
    invalidate_function_settings(cache);                 // writeFunctionsTable()
    // step 4 gets no reply: nothing is stored
    cache.sweep(60000, kInterval, kFloorMs);
    EXPECT_EQ(look(cache, 0x20, 60000), Lookup::EMPTY);
    EXPECT_EQ(look(cache, 0x22, 60000), Lookup::EMPTY);
    // the next successful read (poll, button or relayed controller read) fills them again
    ASSERT_TRUE(store(cache, reply(0x20, 0x03), 90000));
    EXPECT_EQ(look(cache, 0x20, 90000), Lookup::HIT);
}

TEST(PacResponseCacheFunctionsWrite, ReadingsAreUntouchedByAFunctionsWrite) {
    PacResponseCache cache;
    ASSERT_TRUE(store(cache, reply(0x02, 0x11), 1000));
    ASSERT_TRUE(store(cache, reply(0x03, 0x22), 1000));
    invalidate_function_settings(cache);
    EXPECT_EQ(look(cache, 0x02, 1000), Lookup::HIT);
    EXPECT_EQ(look(cache, 0x03, 1000), Lookup::HIT);
}

// ════════════════════════════════════════════════════════════════
// A function SET forwarded from the controller in passthrough
// ════════════════════════════════════════════════════════════════

TEST(PacResponseCacheForwardedSet, OnlyThePartThatWasSetIsDropped) {
    PacResponseCache cache;
    ASSERT_TRUE(store(cache, reply(0x20, 0x11), 1000));
    ASSERT_TRUE(store(cache, reply(0x22, 0x22), 1000));
    cache.invalidate(cn105_protocol::functions_get_code_for_set(0x1F));   // SET part 1 forwarded
    EXPECT_EQ(look(cache, 0x20, 1000), Lookup::EMPTY);
    EXPECT_EQ(look(cache, 0x22, 1000), Lookup::HIT);
}

TEST(PacResponseCacheForwardedSet, Part2SetDropsPart2) {
    PacResponseCache cache;
    ASSERT_TRUE(store(cache, reply(0x20, 0x11), 1000));
    ASSERT_TRUE(store(cache, reply(0x22, 0x22), 1000));
    cache.invalidate(cn105_protocol::functions_get_code_for_set(0x21));
    EXPECT_EQ(look(cache, 0x20, 1000), Lookup::HIT);
    EXPECT_EQ(look(cache, 0x22, 1000), Lookup::EMPTY);
}

TEST(PacResponseCacheForwardedSet, ANonFunctionSetCodeInvalidatesNothing) {
    PacResponseCache cache;
    ASSERT_TRUE(store(cache, reply(0x20, 0x11), 1000));
    ASSERT_EQ(cn105_protocol::functions_get_code_for_set(0x01), 0);   // no GET code
    cache.invalidate(cn105_protocol::functions_get_code_for_set(0x01));
    EXPECT_EQ(look(cache, 0x20, 1000), Lookup::HIT);
}

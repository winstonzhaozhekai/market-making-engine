// End-to-end binary log round-trip: deterministic simulator → SpscMdLogger
// file A → MdLogReader → SpscMdLogger file B → cmp -s A B byte-equal.
//
// Also verifies field-equality after reader pass (so even if the writer
// were ever changed in a way that re-serialized identically by accident,
// the field-equality check would still catch semantic drift).

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "MarketDataEvent.h"
#include "MarketSimulator.h"
#include "Order.h"
#include "include/MdLogReader.h"
#include "include/SimulationConfig.h"
#include "include/SpscLogger.h"
#include "include/SpscMdLogger.h"

namespace {

std::vector<char> read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::vector<char>(std::istreambuf_iterator<char>(in),
                             std::istreambuf_iterator<char>());
}

int64_t to_ns(std::chrono::system_clock::time_point ts) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        ts.time_since_epoch()).count();
}

void expect_event_equal(const MarketDataEvent& a, const MarketDataEvent& b) {
    EXPECT_EQ(a.instrument, b.instrument);
    EXPECT_EQ(a.sequence_number, b.sequence_number);
    EXPECT_EQ(a.best_bid_price, b.best_bid_price);
    EXPECT_EQ(a.best_ask_price, b.best_ask_price);
    EXPECT_EQ(a.best_bid_size, b.best_bid_size);
    EXPECT_EQ(a.best_ask_size, b.best_ask_size);
    EXPECT_EQ(to_ns(a.timestamp), to_ns(b.timestamp));
    ASSERT_EQ(a.bid_levels.size(), b.bid_levels.size());
    for (std::size_t i = 0; i < a.bid_levels.size(); ++i) {
        EXPECT_EQ(a.bid_levels[i].price, b.bid_levels[i].price);
        EXPECT_EQ(a.bid_levels[i].size, b.bid_levels[i].size);
        EXPECT_EQ(a.bid_levels[i].order_id, b.bid_levels[i].order_id);
        EXPECT_EQ(to_ns(a.bid_levels[i].timestamp), to_ns(b.bid_levels[i].timestamp));
    }
    ASSERT_EQ(a.ask_levels.size(), b.ask_levels.size());
    for (std::size_t i = 0; i < a.ask_levels.size(); ++i) {
        EXPECT_EQ(a.ask_levels[i].price, b.ask_levels[i].price);
        EXPECT_EQ(a.ask_levels[i].size, b.ask_levels[i].size);
    }
    ASSERT_EQ(a.trades.size(), b.trades.size());
    for (std::size_t i = 0; i < a.trades.size(); ++i) {
        EXPECT_EQ(a.trades[i].aggressor_side, b.trades[i].aggressor_side);
        EXPECT_EQ(a.trades[i].price, b.trades[i].price);
        EXPECT_EQ(a.trades[i].size, b.trades[i].size);
        EXPECT_EQ(a.trades[i].trade_id, b.trades[i].trade_id);
    }
    ASSERT_EQ(a.partial_fills.size(), b.partial_fills.size());
    for (std::size_t i = 0; i < a.partial_fills.size(); ++i) {
        EXPECT_EQ(a.partial_fills[i].order_id, b.partial_fills[i].order_id);
        EXPECT_EQ(a.partial_fills[i].price, b.partial_fills[i].price);
    }
    EXPECT_EQ(a.inactive_order_ids, b.inactive_order_ids);
    ASSERT_EQ(a.mm_fills.size(), b.mm_fills.size());
}

}  // namespace

TEST(BinaryLogRoundTrip, WriteReadRewriteByteEqual) {
    const auto tmpdir = std::filesystem::temp_directory_path();
    const std::string path_a = (tmpdir / "mme_md_log_a.bin").string();
    const std::string path_b = (tmpdir / "mme_md_log_b.bin").string();
    std::remove(path_a.c_str());
    std::remove(path_b.c_str());

    SimulationConfig cfg;
    cfg.seed = 4242;
    cfg.iterations = 500;
    cfg.quiet = true;
    // M6 byte-equality contract is asserted against the Legacy decoration
    // path; pin lob_model so M9's default flip to QueueReactive does not
    // silently re-baseline the fixture.
    cfg.lob_model = LobModel::Legacy;

    // Pass 1: simulate + log to A.
    std::vector<MarketDataEvent> events_generated;
    {
        MarketSimulator sim(cfg);
        SpscMdLogger logger(path_a);
        for (int i = 0; i < cfg.iterations; ++i) {
            MarketDataEvent ev = sim.generate_event();
            if (i == 2) ev.inactive_order_ids = {17, 29};
            logger.log_event(ev);
            events_generated.push_back(std::move(ev));
        }
    }

    // Read A back.
    std::vector<MarketDataEvent> events_read;
    {
        MdLogReader reader(path_a);
        while (auto ev = reader.next()) {
            events_read.push_back(std::move(*ev));
        }
    }
    ASSERT_EQ(events_read.size(), events_generated.size());
    for (std::size_t i = 0; i < events_read.size(); ++i) {
        expect_event_equal(events_generated[i], events_read[i]);
    }

    // Pass 2: re-serialize the read-back events to B.
    {
        SpscMdLogger logger(path_b);
        for (const auto& ev : events_read) {
            logger.log_event(ev);
        }
    }

    const auto bytes_a = read_file(path_a);
    const auto bytes_b = read_file(path_b);
    ASSERT_EQ(bytes_a.size(), bytes_b.size())
        << "File A: " << bytes_a.size() << " bytes; File B: " << bytes_b.size();
    EXPECT_EQ(std::memcmp(bytes_a.data(), bytes_b.data(), bytes_a.size()), 0);

    std::remove(path_a.c_str());
    std::remove(path_b.c_str());
}

TEST(BinaryLogRoundTrip, DepthOutsideWireRangeIsReportedInsteadOfTruncated) {
    const auto path = (std::filesystem::temp_directory_path() / "mme_md_wide_depth.bin").string();
    MarketDataEvent ev{};
    ev.best_bid_size = INT32_MAX;
    ev.bid_levels.emplace_back(100, INT32_MAX, 1, ev.timestamp);
    {
        SpscMdLogger logger(path);
        logger.log_event(ev);
        EXPECT_EQ(logger.drops(), 0u);
        ++ev.best_bid_size;
        logger.log_event(ev);
        --ev.best_bid_size;
        ev.bid_levels.emplace_back(99, std::int64_t{INT32_MAX} + 1, 2, ev.timestamp);
        logger.log_event(ev);
        EXPECT_EQ(logger.drops(), 2u);
    }
    MdLogReader reader(path);
    const auto saved = reader.next();
    ASSERT_TRUE(saved);
    EXPECT_EQ(saved->best_bid_size, INT32_MAX);
    EXPECT_THROW(reader.next(), std::runtime_error);
    std::remove(path.c_str());
}

TEST(BinaryLogRoundTrip, FullRingWaitsForTheDrainInsteadOfDropping) {
    const auto path = (std::filesystem::temp_directory_path() / "mme_md_backpressure.bin").string();
    MarketDataEvent ev{};
    for (int i = 0; i < 10; ++i) ev.bid_levels.emplace_back(100 - i, 1, 1, ev.timestamp);
    constexpr int kEvents = 5000;
    {
        SpscMdLogger logger(path, 1024);  // holds two of these events
        for (int i = 0; i < kEvents; ++i) {
            ev.sequence_number = i + 1;
            logger.log_event(ev);
        }
        EXPECT_EQ(logger.drops(), 0u);
    }
    MdLogReader reader(path);
    for (int i = 0; i < kEvents; ++i) {
        const auto saved = reader.next();
        ASSERT_TRUE(saved);
        ASSERT_EQ(saved->sequence_number, i + 1);
    }
    EXPECT_FALSE(reader.next());
    std::remove(path.c_str());
}

TEST(BinaryLogRoundTrip, OversizedRejectionListDropsOneRecordAndReplayRefusesTheCapture) {
    const auto path = (std::filesystem::temp_directory_path() / "mme_md_inactive_ids.bin").string();
    MarketDataEvent ev{};
    {
        SpscMdLogger logger(path);
        ev.inactive_order_ids.resize(SpscMdLogger::kRecordBufBytes / sizeof(uint64_t));
        logger.log_event(ev);
        EXPECT_EQ(logger.drops(), 1u);
        ev.inactive_order_ids = {123};
        logger.log_event(ev);
    }
    MdLogReader reader(path);
    const auto saved = reader.next();
    ASSERT_TRUE(saved);
    EXPECT_EQ(saved->inactive_order_ids, ev.inactive_order_ids);
    // The end record carries the drop: a replay of this capture would diverge.
    EXPECT_THROW(reader.next(), std::runtime_error);
    std::remove(path.c_str());
}

TEST(BinaryLogRoundTrip, TruncatedOrCorruptCaptureIsRejected) {
    const auto path = (std::filesystem::temp_directory_path() / "mme_md_truncated.bin").string();
    MarketDataEvent ev{};
    ev.instrument = "TEST";
    { SpscMdLogger logger(path); logger.log_event(ev); }
    const auto bytes = read_file(path);
    const auto write = [&](std::size_t n, auto patch) {
        std::vector<char> b(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(n));
        patch(b);
        std::ofstream(path, std::ios::binary | std::ios::trunc)
            .write(b.data(), static_cast<std::streamsize>(b.size()));
    };
    const auto read_all = [&] { MdLogReader r(path); while (r.next()) {} };
    const std::size_t end_record = 4 + 1 + 8;

    EXPECT_NO_THROW(read_all());
    write(bytes.size() - end_record, [](auto&) {});      // recorder never finished
    EXPECT_THROW(read_all(), std::runtime_error);
    write(bytes.size() - end_record + 2, [](auto&) {});  // half a length word
    EXPECT_THROW(read_all(), std::runtime_error);
    // The instrument length claims more bytes than the record holds.
    write(bytes.size(), [](auto& b) { b[16 + 5 + 40] = static_cast<char>(0xFF); });
    EXPECT_THROW(read_all(), std::runtime_error);
    std::remove(path.c_str());
}

TEST(BinaryLogRoundTrip, EngineLogIsRejectedByName) {
    // Same header, different records. Skipping them one by one used to recurse
    // until the stack ran out on a long file.
    const auto path = (std::filesystem::temp_directory_path() / "mme_engine_log.bin").string();
    {
        SpscLogger logger(path);
        logger.on_empty_book();
    }
    MdLogReader reader(path);
    try {
        reader.next();
        FAIL() << "engine log accepted";
    } catch (const std::runtime_error& e) {
        EXPECT_NE(std::string(e.what()).find("not a market-data log"), std::string::npos) << e.what();
    }
    std::remove(path.c_str());
}

TEST(BinaryLogRoundTrip, RejectsBadMagic) {
    const auto path = (std::filesystem::temp_directory_path()
                       / "mme_bad_magic.bin").string();
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        const char garbage[16] = {'N','O','P','E', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        out.write(garbage, sizeof(garbage));
    }
    EXPECT_THROW(MdLogReader r(path), std::runtime_error);
    std::remove(path.c_str());
}

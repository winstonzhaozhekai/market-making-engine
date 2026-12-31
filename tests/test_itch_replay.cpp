// Wiring tests for SimulationMode::ItchReplay.
//
// Each test builds a tiny synthetic ITCH tape in-memory, writes it to a
// temp file, points MarketSimulator at it, drives `generate_event()` and
// asserts that the matching engine reflects the expected book state.

#include "MarketSimulator.h"
#include "include/BacktestMetrics.h"
#include "include/HeuristicStrategy.h"
#include "include/ItchParser.h"
#include "include/Logger.h"
#include "include/MarketMakerT.h"
#include "include/SimulationConfig.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

namespace itch = mme::itch;

namespace {

// Tiny synthetic-tape builder. Methods append length-prefixed messages.
class TapeBuilder {
public:
    void stock_directory(std::uint16_t locate, const char* sym8,
                         std::uint64_t ts_ns) {
        itch::StockDirectory m{};
        m.hdr = { locate, 0, ts_ns };
        std::memcpy(m.stock, sym8, 8);
        write_framed(itch::message_length('R'), [&](std::uint8_t* p) {
            return itch::encode_stock_directory(p, m);
        });
    }
    void add_order(std::uint16_t locate, std::uint64_t ts_ns,
                   std::uint64_t ref, char side, std::uint32_t shares,
                   const char* sym8, std::uint32_t px_x10000) {
        itch::AddOrder m{};
        m.hdr = { locate, 0, ts_ns };
        m.order_ref = ref;
        m.side = side;
        m.shares = shares;
        std::memcpy(m.stock, sym8, 8);
        m.price_x10000 = px_x10000;
        write_framed(itch::message_length('A'), [&](std::uint8_t* p) {
            return itch::encode_add_order(p, m);
        });
    }
    void executed(std::uint16_t locate, std::uint64_t ts_ns,
                  std::uint64_t ref, std::uint32_t shares,
                  std::uint64_t match_no) {
        itch::OrderExecuted m{};
        m.hdr = { locate, 0, ts_ns };
        m.order_ref = ref;
        m.executed_shares = shares;
        m.match_number = match_no;
        write_framed(itch::message_length('E'), [&](std::uint8_t* p) {
            return itch::encode_order_executed(p, m);
        });
    }
    void cancel(std::uint16_t locate, std::uint64_t ts_ns,
                std::uint64_t ref, std::uint32_t canceled) {
        itch::OrderCancel m{};
        m.hdr = { locate, 0, ts_ns };
        m.order_ref = ref;
        m.canceled_shares = canceled;
        write_framed(itch::message_length('X'), [&](std::uint8_t* p) {
            return itch::encode_order_cancel(p, m);
        });
    }
    void del(std::uint16_t locate, std::uint64_t ts_ns,
             std::uint64_t ref) {
        itch::OrderDelete m{};
        m.hdr = { locate, 0, ts_ns };
        m.order_ref = ref;
        write_framed(itch::message_length('D'), [&](std::uint8_t* p) {
            return itch::encode_order_delete(p, m);
        });
    }
    void replace(std::uint16_t locate, std::uint64_t ts_ns,
                 std::uint64_t orig_ref, std::uint64_t new_ref,
                 std::uint32_t new_shares, std::uint32_t new_px_x10000) {
        itch::OrderReplace m{};
        m.hdr = { locate, 0, ts_ns };
        m.orig_order_ref = orig_ref;
        m.new_order_ref  = new_ref;
        m.new_shares     = new_shares;
        m.new_price_x10000 = new_px_x10000;
        write_framed(itch::message_length('U'), [&](std::uint8_t* p) {
            return itch::encode_order_replace(p, m);
        });
    }

    // Stock Trading Action ('H'): state 'T' trading, 'H' halted, 'P' paused.
    void trading_action(std::uint16_t locate, std::uint64_t ts_ns, char state) {
        write_framed(itch::message_length('H'), [&](std::uint8_t* p) {
            std::memset(p, ' ', itch::message_length('H'));
            p[0] = 'H';
            itch::encode_header(p + 1, { locate, 0, ts_ns });
            std::memcpy(p + 11, kSymbol, 8);
            p[19] = static_cast<std::uint8_t>(state);
            return itch::message_length('H');
        });
    }

    // Hidden ('P') trade. The side field is always 'B' on real tapes.
    void hidden_trade(std::uint16_t locate, std::uint64_t ts_ns,
                      std::uint32_t shares, std::uint32_t px_x10000) {
        itch::TradeNonCross m{};
        m.hdr = { locate, 0, ts_ns };
        m.side = 'B';
        m.shares = shares;
        std::memcpy(m.stock, kSymbol, 8);
        m.price_x10000 = px_x10000;
        m.match_number = ts_ns;
        write_framed(itch::message_length('P'), [&](std::uint8_t* p) {
            return itch::encode_trade_non_cross(p, m);
        });
    }

    std::string write_to_tempfile(const char* suffix) const {
        const auto dir = std::filesystem::temp_directory_path();
        const std::string path =
            (dir / (std::string("mme_itch_") + suffix + ".bin")).string();
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(tape_.data()),
                  static_cast<std::streamsize>(tape_.size()));
        out.close();
        return path;
    }

    const std::vector<std::uint8_t>& bytes() const { return tape_; }

private:
    template <typename EncodeFn>
    void write_framed(std::size_t body_len, EncodeFn encode) {
        const std::size_t off = tape_.size();
        tape_.resize(off + 2 + body_len);
        itch::write_be16(tape_.data() + off,
                         static_cast<std::uint16_t>(body_len));
        encode(tape_.data() + off + 2);
    }

    static constexpr char kSymbol[] = "TEST    ";
    std::vector<std::uint8_t> tape_;
};

constexpr const char* kSym = "TEST    ";
constexpr std::uint16_t kLocate = 42;

SimulationConfig make_cfg(const std::string& tape_path) {
    SimulationConfig cfg{};
    cfg.instrument     = "TEST";
    cfg.tick_size      = 0.01;
    cfg.initial_price  = 100.0;
    cfg.mode           = SimulationMode::ItchReplay;
    cfg.itch_log_path  = tape_path;
    cfg.itch_symbol    = "TEST";
    cfg.quiet          = true;
    return cfg;
}

}  // namespace

// ---------------------------------------------------------------------

TEST(ItchReplay, AddRestsOrderInEngine) {
    TapeBuilder t;
    t.stock_directory(kLocate, kSym, 100ULL);
    // 100 shares BID at $99.99 = 99.9900 = 999900 x10000.
    t.add_order(kLocate, 200ULL, /*ref=*/1, 'B', 100, kSym, 999900);
    const auto path = t.write_to_tempfile("AddRests");

    MarketSimulator sim(make_cfg(path));
    auto ev = sim.generate_event();

    const auto& eng = sim.get_matching_engine();
    ASSERT_FALSE(eng.empty(Side::BUY));
    EXPECT_EQ(eng.best_price(Side::BUY), 9999);  // ticks at $99.99 / 0.01
    EXPECT_EQ(eng.qty_at_depth(Side::BUY, 0), 100);
    EXPECT_EQ(ev.bid_levels.size(), 1u);
    EXPECT_EQ(ev.bid_levels[0].price, 9999);
    EXPECT_EQ(ev.bid_levels[0].size, 100);
}

TEST(ItchReplay, DepthAboveIntMaxReachesMarketData) {
    constexpr int max_qty = std::numeric_limits<int>::max();
    TapeBuilder tape;
    tape.stock_directory(kLocate, kSym, 0);
    tape.add_order(kLocate, 1, 1, 'B', max_qty, kSym, 999900);
    tape.add_order(kLocate, 2, 2, 'B', 1, kSym, 999900);
    MarketSimulator sim(make_cfg(tape.write_to_tempfile("WideDepth")));
    EXPECT_EQ(sim.generate_event().best_bid_size, max_qty);
    const auto event = sim.generate_event();
    ASSERT_EQ(event.bid_levels.size(), 1u);
    EXPECT_EQ(event.best_bid_size, std::int64_t{max_qty} + 1);
    EXPECT_EQ(event.bid_levels.front().size, event.best_bid_size);
}

TEST(ItchReplay, SubTickDisplayAndExecutionUseTheNearestPositiveTick) {
    TapeBuilder tape;
    tape.stock_directory(kLocate, kSym, 0);
    tape.add_order(kLocate, 1, 1, 'B', 1, kSym, 1);    // $0.0001
    tape.executed(kLocate, 2, 1, 1, 42);
    tape.add_order(kLocate, 3, 2, 'B', 1, kSym, 5950); // $0.5950
    MarketSimulator sim(make_cfg(tape.write_to_tempfile("SubTick")));

    EXPECT_EQ(sim.generate_event().best_bid_price, 1);
    const auto execution = sim.generate_event();
    ASSERT_EQ(execution.trades.size(), 1u);
    EXPECT_EQ(execution.trades.front().price, 1);
    EXPECT_EQ(sim.generate_event().best_bid_price, 60);
}

// Hidden prints carry no usable side, so the replay classifies them by
// Lee-Ready: quote rule against the mid, tick rule for prints at the mid.
Side hidden_print_side(MarketSimulator& sim) {
    const auto md = sim.generate_event();
    EXPECT_EQ(md.trades.size(), 1u);
    return md.trades.empty() ? Side::BUY : md.trades.front().aggressor_side;
}

TEST(ItchReplay, HiddenTradeSideFollowsLeeReady) {
    TapeBuilder t;
    t.stock_directory(kLocate, kSym, 0);
    t.add_order(kLocate, 1, 1, 'B', 100, kSym, 999000);   // 99.90
    t.add_order(kLocate, 2, 2, 'S', 100, kSym, 1001000);  // 100.10, mid 100.00
    const std::uint32_t prints[] = {1000500, 999500, 1000000, 1000000, 1000500, 1000000, 1000000};
    for (std::uint64_t i = 0; i < std::size(prints); ++i) t.hidden_trade(kLocate, 3 + i, 10, prints[i]);
    MarketSimulator sim(make_cfg(t.write_to_tempfile("LeeReady")));
    sim.generate_event();
    sim.generate_event();

    EXPECT_EQ(hidden_print_side(sim), Side::BUY);   // 100.05: above mid
    EXPECT_EQ(hidden_print_side(sim), Side::SELL);  // 99.95: below mid
    EXPECT_EQ(hidden_print_side(sim), Side::BUY);   // 100.00 at mid, up from 99.95
    EXPECT_EQ(hidden_print_side(sim), Side::BUY);   // 100.00 again: last move was up
    EXPECT_EQ(hidden_print_side(sim), Side::BUY);   // 100.05: above mid
    EXPECT_EQ(hidden_print_side(sim), Side::SELL);  // 100.00 at mid, down from 100.05
    EXPECT_EQ(hidden_print_side(sim), Side::SELL);  // 100.00 again: last move was down
}

TEST(ItchReplay, HiddenHalfCentMidpointPrintUsesTickRule) {
    TapeBuilder t;
    t.stock_directory(kLocate, kSym, 0);
    t.add_order(kLocate, 1, 1, 'B', 100, kSym, 999900);   // 99.99
    t.add_order(kLocate, 2, 2, 'S', 100, kSym, 1000000);  // 100.00, mid 99.995
    t.hidden_trade(kLocate, 3, 10, 1000000);              // at the ask
    t.hidden_trade(kLocate, 4, 10, 999950);               // at the half-cent mid, a down move
    MarketSimulator sim(make_cfg(t.write_to_tempfile("HalfCent")));
    sim.generate_event();
    sim.generate_event();

    EXPECT_EQ(hidden_print_side(sim), Side::BUY);
    EXPECT_EQ(hidden_print_side(sim), Side::SELL);
}

TEST(ItchReplay, MessagesSharingAnExchangeTimestampFormOneEvent) {
    // One matching event (here an add and its execution; on real tapes every
    // leg of a sweep) is one update: the strategy cannot react in between.
    constexpr std::int64_t ts_ns = 34'200'123'456'789;
    const auto ts = std::chrono::system_clock::time_point{
        std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::nanoseconds{ts_ns})};
    TapeBuilder t;
    t.stock_directory(kLocate, kSym, 100);
    t.add_order(kLocate, ts_ns, 1, 'B', 10, kSym, 999900);
    t.executed(kLocate, ts_ns, 1, 1, 1);
    t.add_order(kLocate, ts_ns + 1, 2, 'S', 10, kSym, 1000100);

    MarketSimulator sim(make_cfg(t.write_to_tempfile("ExchangeTime")));
    const auto event = sim.generate_event();
    ASSERT_EQ(event.trades.size(), 1u);
    EXPECT_EQ(event.best_bid_size, 9);
    EXPECT_EQ(event.exchange_timestamp_ns, ts_ns);
    EXPECT_EQ(event.timestamp, ts);
    EXPECT_EQ(event.trades.front().timestamp, ts);
    const auto next = sim.generate_event();
    EXPECT_EQ(next.exchange_timestamp_ns, ts_ns + 1);
    EXPECT_EQ(next.best_ask_size, 10);
    EXPECT_THROW(sim.generate_event(), std::out_of_range);
}

TEST(ItchReplay, ExecuteAmendsDownAndRemovesAtZero) {
    TapeBuilder t;
    t.stock_directory(kLocate, kSym, 100ULL);
    t.add_order(kLocate, 200ULL, 1, 'B', 100, kSym, 999900);
    t.executed(kLocate, 300ULL, 1, 30, /*match=*/1);
    t.executed(kLocate, 400ULL, 1, 70, /*match=*/2);
    const auto path = t.write_to_tempfile("ExecAmendsZero");

    MarketSimulator sim(make_cfg(path));
    auto ev_add = sim.generate_event();   // A
    auto ev_e1  = sim.generate_event();   // E 30 → 70 left
    const auto& eng = sim.get_matching_engine();
    EXPECT_EQ(eng.qty_at_depth(Side::BUY, 0), 70);
    EXPECT_EQ(ev_e1.trades.size(), 1u);
    EXPECT_EQ(ev_e1.trades[0].size, 30);

    auto ev_e2  = sim.generate_event();   // E 70 → empty
    EXPECT_TRUE(eng.empty(Side::BUY));
    EXPECT_EQ(ev_e2.trades.size(), 1u);
    EXPECT_EQ(ev_e2.trades[0].size, 70);
}

TEST(ItchReplay, CancelXAmendsDownAndPreservesQueuePosition) {
    TapeBuilder t;
    t.stock_directory(kLocate, kSym, 100ULL);
    t.add_order(kLocate, 200ULL, 1, 'B', 200, kSym, 999900);
    t.cancel(kLocate, 300ULL, 1, 50);
    const auto path = t.write_to_tempfile("CancelX");

    MarketSimulator sim(make_cfg(path));
    sim.generate_event();  // A
    sim.generate_event();  // X -50

    const auto& eng = sim.get_matching_engine();
    EXPECT_EQ(eng.qty_at_depth(Side::BUY, 0), 150);
    // Same price-level, single order — order_id at queue pos 0 should
    // still be the tagged ITCH ref 1.
    constexpr std::uint64_t kItchOrderTag = 4ULL << 48;
    EXPECT_EQ(eng.order_id_at_queue_pos(Side::BUY, 0, 0),
              kItchOrderTag | 1ULL);
}

TEST(ItchReplay, DeleteRemovesOrder) {
    TapeBuilder t;
    t.stock_directory(kLocate, kSym, 100ULL);
    t.add_order(kLocate, 200ULL, 1, 'S', 75, kSym, 1000100);  // $100.01
    t.del(kLocate, 300ULL, 1);
    const auto path = t.write_to_tempfile("Delete");

    MarketSimulator sim(make_cfg(path));
    sim.generate_event();
    sim.generate_event();
    EXPECT_TRUE(sim.get_matching_engine().empty(Side::SELL));
}

TEST(ItchReplay, DeleteUnknownOrderSkipsPhantomEvent) {
    TapeBuilder t;
    t.stock_directory(kLocate, kSym, 100ULL);
    t.del(kLocate, 200ULL, 999);
    const auto path = t.write_to_tempfile("DeleteUnknown");

    MarketSimulator sim(make_cfg(path));
    EXPECT_THROW(sim.generate_event(), std::out_of_range);
    std::filesystem::remove(path);
}

TEST(ItchReplay, ReplaceCancelsOrigAddsNewAtNewPriceAndSize) {
    TapeBuilder t;
    t.stock_directory(kLocate, kSym, 100ULL);
    t.add_order(kLocate, 200ULL, 1, 'B', 100, kSym, 999900);
    // Replace ref 1 → ref 2 @ $99.98 with 50 shares.
    t.replace(kLocate, 300ULL, 1, 2, 50, 999800);
    const auto path = t.write_to_tempfile("Replace");

    MarketSimulator sim(make_cfg(path));
    sim.generate_event();   // A
    sim.generate_event();   // U
    const auto& eng = sim.get_matching_engine();
    ASSERT_FALSE(eng.empty(Side::BUY));
    EXPECT_EQ(eng.best_price(Side::BUY), 9998);
    EXPECT_EQ(eng.qty_at_depth(Side::BUY, 0), 50);

    // Old ref must be gone.
    constexpr std::uint64_t kItchOrderTag = 4ULL << 48;
    EXPECT_FALSE(eng.contains(kItchOrderTag | 1ULL));
    EXPECT_TRUE (eng.contains(kItchOrderTag | 2ULL));
}

TEST(ItchReplay, IgnoresMessagesForOtherStockLocate) {
    TapeBuilder t;
    t.stock_directory(kLocate, kSym, 100ULL);
    t.stock_directory(99, "OTHER   ", 110ULL);
    // Message for OTHER (locate=99) — must be skipped.
    t.add_order(99, 200ULL, 7, 'B', 999, "OTHER   ", 100000);
    // Then a message for our symbol — must be applied.
    t.add_order(kLocate, 300ULL, 1, 'B', 25, kSym, 999900);
    const auto path = t.write_to_tempfile("OtherLocate");

    MarketSimulator sim(make_cfg(path));
    sim.generate_event();
    const auto& eng = sim.get_matching_engine();
    EXPECT_EQ(eng.num_levels(Side::BUY), 1u);
    EXPECT_EQ(eng.qty_at_depth(Side::BUY, 0), 25);
}

TEST(ItchReplay, ThrowsOnTapeExhausted) {
    TapeBuilder t;
    t.stock_directory(kLocate, kSym, 100ULL);
    t.add_order(kLocate, 200ULL, 1, 'B', 10, kSym, 999900);
    const auto path = t.write_to_tempfile("Exhausted");

    MarketSimulator sim(make_cfg(path));
    sim.generate_event();                             // OK
    EXPECT_THROW(sim.generate_event(), std::out_of_range);
}

TEST(ItchReplay, ThrowsOnUnknownSymbol) {
    TapeBuilder t;
    t.stock_directory(kLocate, kSym, 100ULL);
    const auto path = t.write_to_tempfile("UnknownSym");

    SimulationConfig cfg = make_cfg(path);
    cfg.itch_symbol = "ZZZZ";  // not present on tape
    EXPECT_THROW({ MarketSimulator s(cfg); }, std::runtime_error);
}

TEST(ItchReplay, ThrowsOnNonZeroLatency) {
    TapeBuilder t;
    t.stock_directory(kLocate, kSym, 100ULL);
    const auto path = t.write_to_tempfile("LatencyForbidden");

    SimulationConfig cfg = make_cfg(path);
    cfg.feed_latency.kind    = mme::LatencyDistribution::Constant;
    cfg.feed_latency.mean_ns = 1000;
    EXPECT_THROW({ MarketSimulator s(cfg); }, std::runtime_error);
}

// ---- MM queue-position-vs-ITCH interaction tests --------------------
//
// The tape names the historical order to debit. Price/time priority
// determines whether a simulated quote also receives a fill.

namespace {
constexpr std::uint64_t kMmOrderTag   = 1ULL << 48;
constexpr std::uint64_t kItchOrderTag = 4ULL << 48;

Order make_mm_order(std::uint64_t local_id, Side s, Ticks px, int qty,
                    std::chrono::system_clock::time_point ts) {
    return Order(kMmOrderTag | local_id, s, px, qty, ts);
}
}  // namespace

TEST(ItchReplayMm, CrossingAddFillsMakerAndPreservesRecordedExecution) {
    TapeBuilder tape;
    tape.stock_directory(kLocate, kSym, 0);
    tape.add_order(kLocate, 1, 1, 'B', 10, kSym, 999800);
    tape.add_order(kLocate, 2, 2, 'S', 10, kSym, 1000400);
    tape.add_order(kLocate, 3, 3, 'S', 10, kSym, 999900);
    tape.executed(kLocate, 4, 3, 5, 77);
    const auto path = tape.write_to_tempfile("PassiveCross");
    for (bool with_maker : {false, true}) {
        SCOPED_TRACE(with_maker);
        MarketSimulator sim(make_cfg(path));
        sim.generate_event();
        const auto md = sim.generate_event();
        if (with_maker) {
            ASSERT_EQ(sim.submit_order(make_mm_order(1, Side::BUY, 10000, 5, md.timestamp),
                                       OrderType::POST_ONLY), OrderStatus::ACKNOWLEDGED);
        }
        // The sell at 99.99 would have traded with our 100.00 bid, at our price.
        const auto add = sim.generate_event();
        EXPECT_TRUE(add.inactive_order_ids.empty());
        EXPECT_EQ(add.best_ask_price, 9999);
        if (with_maker) {
            ASSERT_EQ(add.mm_fills.size(), 1u);
            const auto& f = add.mm_fills.front();
            EXPECT_EQ(f.order_id, kMmOrderTag | 1);
            EXPECT_EQ(f.trade_id, kItchOrderTag | 3);
            EXPECT_EQ(f.side, Side::BUY);
            EXPECT_EQ(f.price, 10000);
            EXPECT_EQ(f.fill_qty, 5);
            EXPECT_EQ(f.leaves_qty, 0);
        } else {
            EXPECT_TRUE(add.mm_fills.empty());
        }
        EXPECT_FALSE(sim.get_matching_engine().contains(kMmOrderTag | 1));
        const auto execution = sim.generate_event();
        ASSERT_EQ(execution.trades.size(), 1u);
        EXPECT_EQ(execution.trades.front().price, 9999);
        EXPECT_EQ(execution.trades.front().size, 5);
        EXPECT_EQ(execution.exchange_timestamp_ns, 4);
        EXPECT_TRUE(execution.mm_fills.empty());
        EXPECT_EQ(sim.get_matching_engine().leaves_qty_of(kItchOrderTag | 3), 5);
    }
}

TEST(ItchReplayMm, HiddenTradeSideIgnoresOwnQuotes) {
    TapeBuilder t;
    t.stock_directory(kLocate, kSym, 0);
    t.add_order(kLocate, 1, 1, 'B', 100, kSym, 999000);   // 99.90
    t.add_order(kLocate, 2, 2, 'S', 100, kSym, 1001000);  // 100.10, tape mid 100.00
    t.hidden_trade(kLocate, 3, 10, 999700);               // 99.97: below the tape mid
    MarketSimulator sim(make_cfg(t.write_to_tempfile("HiddenOwnQuote")));
    sim.generate_event();
    const auto md = sim.generate_event();
    // Our ask at 99.95 would drag a mixed-book mid to 99.925, above the print.
    ASSERT_EQ(sim.submit_order(make_mm_order(1, Side::SELL, 9995, 5, md.timestamp),
                               OrderType::POST_ONLY), OrderStatus::ACKNOWLEDGED);

    EXPECT_EQ(hidden_print_side(sim), Side::SELL);
}

TEST(ItchReplayMm, ExecutionDecrementsOnlyTheNamedHistoricalOrder) {
    TapeBuilder tape;
    tape.stock_directory(kLocate, kSym, 0);
    tape.add_order(kLocate, 1, 1, 'B', 10, kSym, 999900);
    tape.add_order(kLocate, 2, 2, 'B', 10, kSym, 999900);
    tape.executed(kLocate, 3, 2, 7, 77);
    MarketSimulator sim(make_cfg(tape.write_to_tempfile("NamedExecution")));
    sim.generate_event();
    sim.generate_event();
    auto execution = sim.generate_event();
    ASSERT_EQ(execution.trades.size(), 1u);
    EXPECT_EQ(sim.get_matching_engine().leaves_qty_of(kItchOrderTag | 1), 10);
    EXPECT_EQ(sim.get_matching_engine().leaves_qty_of(kItchOrderTag | 2), 3);
}

TEST(ItchReplayMm, ReplaceCrossingMakerAsksFillsThemInPriceOrder) {
    TapeBuilder tape;
    tape.stock_directory(kLocate, kSym, 0);
    tape.add_order(kLocate, 1, 1, 'B', 10, kSym, 999800);
    tape.replace(kLocate, 2, 1, 3, 8, 1000000);
    tape.executed(kLocate, 3, 3, 7, 42);
    MarketSimulator sim(make_cfg(tape.write_to_tempfile("ReplaceAtAsk")));
    const auto md = sim.generate_event();
    for (int i = 0; i < 3; ++i) {
        ASSERT_EQ(sim.submit_order(make_mm_order(i + 1, Side::SELL, 9999 + i, 5, md.timestamp),
                                   OrderType::POST_ONLY), OrderStatus::ACKNOWLEDGED);
    }
    // The 8-share bid at 100.00 takes 5 at 99.99, then 3 of the 5 at 100.00;
    // the rest of that quote is withdrawn and the 100.01 ask is untouched.
    const auto replace = sim.generate_event();
    ASSERT_EQ(replace.mm_fills.size(), 2u);
    EXPECT_EQ(replace.mm_fills[0].order_id, kMmOrderTag | 1);
    EXPECT_EQ(replace.mm_fills[0].price, 9999);
    EXPECT_EQ(replace.mm_fills[0].fill_qty, 5);
    EXPECT_EQ(replace.mm_fills[0].leaves_qty, 0);
    EXPECT_EQ(replace.mm_fills[1].order_id, kMmOrderTag | 2);
    EXPECT_EQ(replace.mm_fills[1].price, 10000);
    EXPECT_EQ(replace.mm_fills[1].fill_qty, 3);
    EXPECT_EQ(replace.mm_fills[1].leaves_qty, 2);
    EXPECT_EQ(replace.inactive_order_ids, std::vector<uint64_t>{kMmOrderTag | 2});
    EXPECT_EQ(replace.best_bid_price, 10000);
    EXPECT_EQ(replace.best_ask_price, 10001);
    const auto execution = sim.generate_event();
    ASSERT_EQ(execution.trades.size(), 1u);
    EXPECT_EQ(execution.trades.front().size, 7);
    EXPECT_TRUE(execution.mm_fills.empty());
    EXPECT_EQ(sim.get_matching_engine().leaves_qty_of(kItchOrderTag | 3), 1);
}

TEST(ItchReplayMm, HaltPullsQuotesAndRejectsNewOnesUntilTradingResumes) {
    TapeBuilder tape;
    tape.stock_directory(kLocate, kSym, 0);
    tape.add_order(kLocate, 1, 1, 'B', 10, kSym, 999800);
    tape.trading_action(kLocate, 2, 'H');
    tape.add_order(kLocate, 3, 2, 'S', 10, kSym, 999900);  // crosses our bid: no fill while halted
    tape.trading_action(kLocate, 4, 'T');
    tape.add_order(kLocate, 5, 3, 'S', 10, kSym, 1000500);
    MarketSimulator sim(make_cfg(tape.write_to_tempfile("Halt")));
    const auto md = sim.generate_event();
    ASSERT_EQ(sim.submit_order(make_mm_order(1, Side::BUY, 9999, 5, md.timestamp),
                               OrderType::POST_ONLY), OrderStatus::ACKNOWLEDGED);

    const auto halted = sim.generate_event();
    EXPECT_EQ(halted.exchange_timestamp_ns, 2);
    EXPECT_EQ(halted.inactive_order_ids, std::vector<uint64_t>{kMmOrderTag | 1});
    EXPECT_TRUE(halted.mm_fills.empty());
    EXPECT_EQ(sim.submit_order(make_mm_order(2, Side::BUY, 9990, 5, halted.timestamp),
                               OrderType::POST_ONLY), OrderStatus::REJECTED);

    const auto during = sim.generate_event();
    EXPECT_EQ(during.exchange_timestamp_ns, 3);
    EXPECT_TRUE(during.mm_fills.empty());
    EXPECT_TRUE(during.inactive_order_ids.empty());
    const auto resumed = sim.generate_event();
    EXPECT_EQ(resumed.exchange_timestamp_ns, 4);
    EXPECT_EQ(sim.submit_order(make_mm_order(3, Side::BUY, 9990, 5, resumed.timestamp),
                               OrderType::POST_ONLY), OrderStatus::ACKNOWLEDGED);
    EXPECT_EQ(sim.generate_event().exchange_timestamp_ns, 5);
}

TEST(ItchReplayMm, MmJoiningAfterItchSitsBehindInFifo) {
    TapeBuilder t;
    t.stock_directory(kLocate, kSym, 100ULL);
    t.add_order(kLocate, 200ULL, /*ref=*/1, 'B', 100, kSym, 999900);  // 100@$99.99
    t.executed(kLocate, 400ULL, /*ref=*/1, /*shares=*/30, /*match=*/1);
    const auto path = t.write_to_tempfile("MmAfter");

    MarketSimulator sim(make_cfg(path));
    sim.generate_event();  // ITCH A
    // MM joins same level AFTER ITCH ref 1 is already resting.
    const auto ts = std::chrono::system_clock::now();
    sim.submit_order(make_mm_order(1, Side::BUY, 9999, 50, ts),
                     OrderType::POST_ONLY);
    auto ev = sim.generate_event();  // ITCH E: 30 against ref 1

    const auto& eng = sim.get_matching_engine();
    // ITCH ref 1 absorbs the 30 by FIFO priority; MM untouched.
    EXPECT_EQ(eng.leaves_qty_of(kItchOrderTag | 1ULL), 70);
    EXPECT_EQ(eng.leaves_qty_of(kMmOrderTag   | 1ULL), 50);
    EXPECT_TRUE(ev.mm_fills.empty());
}

TEST(ItchReplayMm, MmJoiningBeforeItchGetsFillPriority) {
    TapeBuilder t;
    t.stock_directory(kLocate, kSym, 100ULL);
    t.add_order(kLocate, 200ULL, /*ref=*/1, 'B', 100, kSym, 999900);  // ITCH 100@$99.99
    t.executed(kLocate, 400ULL, /*ref=*/1, /*shares=*/30, /*match=*/1);
    const auto path = t.write_to_tempfile("MmBefore");

    MarketSimulator sim(make_cfg(path));
    // MM submits 50@$99.99 BEFORE we apply the ITCH Add.
    const auto ts = std::chrono::system_clock::now();
    sim.submit_order(make_mm_order(1, Side::BUY, 9999, 50, ts),
                     OrderType::POST_ONLY);
    sim.generate_event();           // ITCH A (lands behind MM at this level)
    auto ev = sim.generate_event(); // ITCH E: 30

    const auto& eng = sim.get_matching_engine();
    // MM is FIFO-ahead → absorbs the 30 first.
    EXPECT_EQ(eng.leaves_qty_of(kMmOrderTag   | 1ULL), 20);
    // The tape also debits 30 from ref 1.
    EXPECT_EQ(eng.leaves_qty_of(kItchOrderTag | 1ULL), 70);
    ASSERT_EQ(ev.mm_fills.size(), 1u);
    EXPECT_EQ(ev.mm_fills[0].fill_qty, 30);
    EXPECT_EQ(ev.mm_fills[0].price, 9999);
}

TEST(ItchReplayMm, MmAtBetterPriceAbsorbsItchExecuteFlow) {
    TapeBuilder t;
    t.stock_directory(kLocate, kSym, 100ULL);
    // ITCH ref 1 rests 50@$99.98.
    t.add_order(kLocate, 200ULL, /*ref=*/1, 'B', 50, kSym, 999800);
    // ITCH says ref 1 was executed 30 shares.
    t.executed(kLocate, 400ULL, /*ref=*/1, /*shares=*/30, /*match=*/1);
    const auto path = t.write_to_tempfile("MmBetter");

    MarketSimulator sim(make_cfg(path));
    sim.generate_event();  // ITCH A 50@$99.98

    // MM is more aggressive on the BID at $99.99 (one tick above ITCH).
    const auto ts = std::chrono::system_clock::now();
    sim.submit_order(make_mm_order(1, Side::BUY, 9999, 100, ts),
                     OrderType::POST_ONLY);
    auto ev = sim.generate_event();  // ITCH E

    const auto& eng = sim.get_matching_engine();
    // The better-priced simulated bid fills at $99.99.
    EXPECT_EQ(eng.leaves_qty_of(kMmOrderTag   | 1ULL), 70);
    EXPECT_EQ(eng.leaves_qty_of(kItchOrderTag | 1ULL), 20);
    ASSERT_EQ(ev.mm_fills.size(), 1u);
    EXPECT_EQ(ev.mm_fills[0].fill_qty, 30);
    EXPECT_EQ(ev.mm_fills[0].price, 9999);
}

TEST(ItchReplayMm, FullItchExecuteWithMmPartialAbsorption) {
    // The tape executes all 100 shares. The earlier simulated bid can fill 30.
    TapeBuilder t;
    t.stock_directory(kLocate, kSym, 100ULL);
    t.add_order(kLocate, 200ULL, /*ref=*/1, 'B', 100, kSym, 999900);
    t.executed(kLocate, 400ULL, /*ref=*/1, /*shares=*/100, /*match=*/1);
    const auto path = t.write_to_tempfile("FullExecMmAbsorb");

    MarketSimulator sim(make_cfg(path));
    const auto ts = std::chrono::system_clock::now();
    sim.submit_order(make_mm_order(1, Side::BUY, 9999, 30, ts),
                     OrderType::POST_ONLY);
    sim.generate_event();           // ITCH A behind MM
    auto ev = sim.generate_event(); // ITCH E 100 total

    const auto& eng = sim.get_matching_engine();
    // MM fully absorbed.
    EXPECT_FALSE(eng.contains(kMmOrderTag | 1ULL));
    EXPECT_FALSE(eng.contains(kItchOrderTag | 1ULL));
    ASSERT_EQ(ev.mm_fills.size(), 1u);
    EXPECT_EQ(ev.mm_fills[0].fill_qty, 30);
}


// ---- End-to-end smoke: tape → MarketSimulator → MarketMakerT → metrics

TEST(ItchReplayEndToEnd, SyntheticTapeRunsToCompletionWithFiniteMetrics) {
    TapeBuilder t;
    t.stock_directory(kLocate, kSym, 100ULL);
    // Seed both sides of the book so MM has a market to quote against.
    std::uint64_t ref = 1;
    std::uint64_t ts  = 200ULL;
    for (int i = 0; i < 10; ++i) {
        // Bids stacked at $99.99, $99.98, ...
        t.add_order(kLocate, ts++, ref++, 'B', 100,
                    kSym, 999900 - static_cast<std::uint32_t>(i) * 100);
        // Asks stacked at $100.01, $100.02, ...
        t.add_order(kLocate, ts++, ref++, 'S', 100,
                    kSym, 1000100 + static_cast<std::uint32_t>(i) * 100);
    }
    // A few executions on the inside-most orders to generate trades.
    t.executed(kLocate, ts++, /*ref=*/1, 50, /*match=*/1);   // hit best bid
    t.executed(kLocate, ts++, /*ref=*/2, 25, /*match=*/2);   // hit best ask
    t.executed(kLocate, ts++, /*ref=*/3, 40, /*match=*/3);
    const auto path = t.write_to_tempfile("EndToEndSmoke");

    SimulationConfig cfg     = make_cfg(path);
    cfg.initial_price        = 100.0;

    MarketSimulator simulator(cfg);
    HeuristicStrategy strategy;
    NullLogger        logger;
    RiskConfig        risk_cfg;
    mme::MarketMakerT<HeuristicStrategy, NullLogger> mm(
        simulator.instrument_meta(), risk_cfg, &strategy, &logger);

    mme::BacktestMetrics metrics;
    std::int64_t clock_ns = 0;
    int processed = 0;
    bool exhausted = false;
    try {
        for (int i = 0; i < 1000; ++i) {
            auto md = simulator.generate_event();
            clock_ns = md.exchange_timestamp_ns.value();
            if (md.best_bid_price > 0 && md.best_ask_price > 0) {
                const double mid =
                    0.5 * (simulator.instrument_meta().to_price(md.best_bid_price) +
                           simulator.instrument_meta().to_price(md.best_ask_price));
                metrics.record_mid(clock_ns, mid);
            }
            mm.on_market_data(md, simulator);
            for (const auto& f : md.mm_fills) {
                metrics.record_fill(
                    clock_ns, f.side,
                    simulator.instrument_meta().to_price(f.price),
                    f.fill_qty);
            }
            metrics.record_pnl(clock_ns, mm.get_total_pnl());
            ++processed;
        }
    } catch (const std::out_of_range&) {
        exhausted = true;
    }

    // We processed at least one event and the metrics traces are
    // non-empty; PnL is finite; drawdown is finite + non-negative.
    EXPECT_GT(processed, 0);
    EXPECT_TRUE(exhausted) << "Tape should be exhausted before iter cap.";
    EXPECT_FALSE(metrics.pnl_trace().empty());
    EXPECT_FALSE(metrics.mid_trace().empty());
    EXPECT_TRUE(std::isfinite(mm.get_total_pnl()));
    EXPECT_TRUE(std::isfinite(metrics.max_drawdown()));
    EXPECT_GE(metrics.max_drawdown(), 0.0);
    EXPECT_TRUE(std::isfinite(metrics.sharpe_annualized()));
}

// The MM's quotes rest in the same engine as the tape, so raw market data
// shows them. Inside a wide spread they became the top of book and pinned
// the mark to the MM's own stale quote (AAPL 2019-10-30: 72.6% of events).
TEST(ItchReplayEndToEnd, MarkIgnoresOwnQuotesInsideWideSpread) {
    TapeBuilder t;
    std::uint64_t ts = 1'000;
    t.stock_directory(kLocate, kSym, ts++);
    t.add_order(kLocate, ts++, 1, 'B', 100, kSym, 999000);   // 99.90
    t.add_order(kLocate, ts++, 2, 'S', 100, kSym, 1001000);  // 100.10
    t.add_order(kLocate, ts++, 3, 'B', 100, kSym, 999500);   // bid -> 99.95
    t.add_order(kLocate, ts++, 4, 'S', 100, kSym, 1000500);  // ask -> 100.05
    t.del(kLocate, ts++, 3);                                  // bid -> 99.90
    t.add_order(kLocate, ts++, 5, 'B', 100, kSym, 998000);
    t.cancel(kLocate, ts++, 1, 50);
    const auto path = t.write_to_tempfile("MarkIgnoresOwnQuotes");

    MarketSimulator with_mm(make_cfg(path));
    MarketSimulator tape_only(make_cfg(path));
    HeuristicStrategy strategy;
    NullLogger        logger;
    mme::MarketMakerT<HeuristicStrategy, NullLogger> mm(
        with_mm.instrument_meta(), RiskConfig{}, &strategy, &logger);

    int compared = 0;
    for (int i = 0; i < 7; ++i) {
        const auto md  = with_mm.generate_event();
        const auto ref = tape_only.generate_event();
        mm.on_market_data(md, with_mm);
        if (ref.bid_levels.empty() || ref.ask_levels.empty()) {
            EXPECT_TRUE(std::isnan(mm.ex_self_mid())) << "event " << i;
            continue;
        }
        const double tape_mid = 0.5 * (with_mm.instrument_meta().to_price(ref.best_bid_price) +
                                       with_mm.instrument_meta().to_price(ref.best_ask_price));
        EXPECT_NEAR(mm.ex_self_mid(), tape_mid, 1e-9) << "event " << i;
        EXPECT_NEAR(mm.get_mark_price(), tape_mid, 1e-9) << "event " << i;
        ++compared;
    }
    EXPECT_EQ(compared, 6);
    EXPECT_FALSE(with_mm.get_matching_engine().empty(Side::BUY)) << "MM should be resting";
    std::filesystem::remove(path);
}

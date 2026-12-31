#include <gtest/gtest.h>
#include <chrono>
#include <limits>
#include "include/RiskManager.h"
#include "include/Instrument.h"

namespace {

constexpr double EPS = 1e-6;
const Instrument kIns{0.01};
Ticks T(double dollars) { return kIns.to_ticks(dollars); }

using time_point = std::chrono::system_clock::time_point;

time_point base_time() {
    return std::chrono::system_clock::from_time_t(1000000);
}

time_point offset_ms(int ms) {
    return base_time() + std::chrono::milliseconds(ms);
}

MarketDataEvent make_md(double bid, double ask, time_point ts, int64_t seq = 1) {
    MarketDataEvent md;
    md.instrument = "TEST";
    md.best_bid_price = T(bid);
    md.best_ask_price = T(ask);
    md.best_bid_size = 100;
    md.best_ask_size = 100;
    md.bid_levels.emplace_back(T(bid), 100, 1ULL, ts);
    md.ask_levels.emplace_back(T(ask), 100, 2ULL, ts);
    md.timestamp = ts;
    md.sequence_number = seq;
    return md;
}

// ============================================================
// Individual rule tests (11)
// ============================================================

TEST(RiskManager, test_max_net_position_normal) {
    RiskConfig cfg;
    cfg.max_net_position = 100;
    RiskManager rm(cfg);
    Accounting acct(100000.0);
    auto md = make_md(100.0, 100.10, base_time());
    EXPECT_EQ(rm.evaluate(acct, md, 100.05), RiskState::Normal);
    EXPECT_TRUE(rm.is_quoting_allowed());
}

TEST(RiskManager, test_max_net_position_warning) {
    RiskConfig cfg;
    cfg.max_net_position = 100;
    cfg.warning_threshold_pct = 0.80;
    RiskManager rm(cfg);
    Accounting acct(100000.0);
    for (int i = 0; i < 80; ++i)
        acct.on_fill(Side::BUY, T(100.0), 1, true);
    auto md = make_md(100.0, 100.10, base_time());
    EXPECT_EQ(rm.evaluate(acct, md, 100.05), RiskState::Warning);
    EXPECT_TRUE(rm.is_quoting_allowed());
}

TEST(RiskManager, test_max_net_position_breached) {
    RiskConfig cfg;
    cfg.max_net_position = 100;
    RiskManager rm(cfg);
    Accounting acct(100000.0);
    acct.on_fill(Side::BUY, T(100.0), 100, true);
    auto md = make_md(100.0, 100.10, base_time());
    EXPECT_EQ(rm.evaluate(acct, md, 100.05), RiskState::Breached);
    EXPECT_FALSE(rm.is_quoting_allowed());
}

TEST(RiskManager, test_max_notional_exposure_breached) {
    RiskConfig cfg;
    cfg.max_notional_exposure = 5000.0;
    cfg.max_net_position = 10000;
    RiskManager rm(cfg);
    Accounting acct(1000000.0);
    acct.on_fill(Side::BUY, T(100.0), 100, true);
    auto md = make_md(100.0, 100.10, base_time());
    EXPECT_EQ(rm.evaluate(acct, md, 100.05), RiskState::Breached);
}

TEST(RiskManager, test_max_drawdown_breached) {
    RiskConfig cfg;
    cfg.max_drawdown = 100.0;
    cfg.max_net_position = 100000;
    cfg.max_notional_exposure = 1e9;
    RiskManager rm(cfg);
    Accounting acct(100000.0);
    auto md1 = make_md(100.0, 100.10, base_time());
    rm.evaluate(acct, md1, 100.05);
    acct.on_fill(Side::BUY, T(100.0), 10, true);
    acct.mark_to_market(89.0);
    auto md2 = make_md(88.95, 89.05, offset_ms(100), 2);
    EXPECT_EQ(rm.evaluate(acct, md2, 89.0), RiskState::Breached);
    EXPECT_GT(rm.current_drawdown(), 100.0);
}

TEST(RiskManager, test_max_drawdown_hwm_tracks) {
    RiskConfig cfg;
    cfg.max_drawdown = 10000.0;
    cfg.max_net_position = 100000;
    cfg.max_notional_exposure = 1e9;
    RiskManager rm(cfg);
    Accounting acct(100000.0);
    auto md1 = make_md(100.0, 100.10, base_time());
    rm.evaluate(acct, md1, 100.05);
    EXPECT_NEAR(rm.high_water_mark(), 0.0, EPS);
    acct.on_fill(Side::BUY, T(100.0), 10, true);
    acct.mark_to_market(110.0);
    auto md2 = make_md(109.95, 110.05, offset_ms(100), 2);
    rm.evaluate(acct, md2, 110.0);
    EXPECT_GT(rm.high_water_mark(), 0.0);
    double hwm = rm.high_water_mark();
    acct.mark_to_market(105.0);
    auto md3 = make_md(104.95, 105.05, offset_ms(200), 3);
    rm.evaluate(acct, md3, 105.0);
    EXPECT_EQ(rm.high_water_mark(), hwm);
}

TEST(RiskManager, test_max_quote_rate_breached) {
    RiskConfig cfg;
    cfg.max_quotes_per_second = 5.0;
    cfg.rate_window_seconds = 1.0;
    RiskManager rm(cfg);
    Accounting acct(100000.0);
    auto ts = base_time();
    auto md = make_md(100.0, 100.10, ts);
    for (int i = 0; i < 5; ++i) {
        EXPECT_TRUE(rm.has_quote_budget(ts));
        rm.record_quote(ts);
    }
    // Spending the whole budget is allowed; only exceeding it is a breach.
    EXPECT_FALSE(rm.has_quote_budget(ts));
    EXPECT_EQ(rm.evaluate(acct, md, 100.05), RiskState::Warning);
    rm.record_quote(ts);
    EXPECT_EQ(rm.evaluate(acct, md, 100.05), RiskState::Breached);
}

TEST(RiskManager, test_max_cancel_rate_breached) {
    RiskConfig cfg;
    cfg.max_cancels_per_second = 5.0;
    cfg.rate_window_seconds = 1.0;
    RiskManager rm(cfg);
    Accounting acct(100000.0);
    auto ts = base_time();
    for (int i = 0; i < 5; ++i)
        rm.record_cancel(ts);
    auto md = make_md(100.0, 100.10, ts);
    EXPECT_EQ(rm.evaluate(acct, md, 100.05), RiskState::Breached);
}

TEST(RiskManager, test_stale_market_data_breached) {
    RiskConfig cfg;
    cfg.max_stale_data_ms = 1000.0;
    RiskManager rm(cfg);
    Accounting acct(100000.0);
    auto md1 = make_md(100.0, 100.10, base_time());
    rm.evaluate(acct, md1, 100.05);
    auto md2 = make_md(100.0, 100.10, offset_ms(2000), 2);
    EXPECT_EQ(rm.evaluate(acct, md2, 100.05), RiskState::Breached);
}

TEST(RiskManager, test_stale_market_data_first_tick) {
    RiskConfig cfg;
    cfg.max_stale_data_ms = 100.0;
    RiskManager rm(cfg);
    Accounting acct(100000.0);
    auto md = make_md(100.0, 100.10, base_time());
    EXPECT_EQ(rm.evaluate(acct, md, 100.05), RiskState::Normal);
}

TEST(RiskManager, settlement_keeps_the_last_market_gap) {
    RiskConfig cfg;
    cfg.max_drawdown = 1.0;
    RiskManager rm(cfg);
    Accounting acct(100000.0);
    rm.evaluate(acct, make_md(99.99, 100.01, base_time()), 100.0);
    auto stale = make_md(99.99, 100.01, offset_ms(6000), 2);
    ASSERT_EQ(rm.evaluate(acct, stale, 100.0), RiskState::Breached);

    acct.on_fill(Side::BUY, T(101.0), 2, true);
    acct.mark_to_market(100.0);
    rm.revalue_after_fills(acct, 100.0, stale.best_bid_price, stale.best_ask_price);
    EXPECT_DOUBLE_EQ(rm.current_drawdown(), 2.0);
    EXPECT_FALSE(rm.max_loss_hit());
    EXPECT_FALSE(rm.reduce_only());
    rm.evaluate(acct, make_md(99.99, 100.01, offset_ms(6001), 3), 100.0);
    EXPECT_TRUE(rm.max_loss_hit());
}

TEST(RiskManager, test_max_quote_spread_breached) {
    RiskConfig cfg;
    cfg.max_quote_spread = 0.10;
    RiskManager rm(cfg);
    Accounting acct(100000.0);
    auto md = make_md(100.0, 100.20, base_time());
    EXPECT_EQ(rm.evaluate(acct, md, 100.10), RiskState::Breached);
}

TEST(RiskManager, test_locked_and_crossed_books_breach_spread_rule) {
    RiskConfig cfg;
    RiskManager rm(cfg);
    Accounting acct(100000.0);
    EXPECT_EQ(rm.evaluate(acct, make_md(100.0, 100.0, base_time()), 100.0), RiskState::Breached);
    RiskManager rm2(cfg);
    EXPECT_EQ(rm2.evaluate(acct, make_md(100.05, 100.0, base_time()), 100.0), RiskState::Breached);
}

// ============================================================
// State machine tests (5)
// ============================================================

TEST(RiskManager, test_state_normal_to_warning) {
    RiskConfig cfg;
    cfg.max_net_position = 100;
    cfg.warning_threshold_pct = 0.80;
    RiskManager rm(cfg);
    Accounting acct(100000.0);
    auto md1 = make_md(100.0, 100.10, base_time());
    EXPECT_EQ(rm.evaluate(acct, md1, 100.05), RiskState::Normal);
    acct.on_fill(Side::BUY, T(100.0), 85, true);
    auto md2 = make_md(100.0, 100.10, offset_ms(100), 2);
    EXPECT_EQ(rm.evaluate(acct, md2, 100.05), RiskState::Warning);
}

TEST(RiskManager, test_state_normal_to_breached) {
    RiskConfig cfg;
    cfg.max_net_position = 100;
    RiskManager rm(cfg);
    Accounting acct(100000.0);
    auto md1 = make_md(100.0, 100.10, base_time());
    EXPECT_EQ(rm.evaluate(acct, md1, 100.05), RiskState::Normal);
    acct.on_fill(Side::BUY, T(100.0), 100, true);
    auto md2 = make_md(100.0, 100.10, offset_ms(100), 2);
    EXPECT_EQ(rm.evaluate(acct, md2, 100.05), RiskState::Breached);
}

TEST(RiskManager, test_breached_requires_cooldown) {
    RiskConfig cfg;
    cfg.max_net_position = 100;
    cfg.cooldown_seconds = 5.0;
    cfg.max_stale_data_ms = 100000.0;
    RiskManager rm(cfg);
    Accounting acct(100000.0);
    acct.on_fill(Side::BUY, T(100.0), 100, true);
    auto md1 = make_md(100.0, 100.10, base_time());
    EXPECT_EQ(rm.evaluate(acct, md1, 100.05), RiskState::Breached);
    acct.on_fill(Side::SELL, T(100.0), 100, true);
    auto md2 = make_md(100.0, 100.10, offset_ms(1000), 2);
    EXPECT_EQ(rm.evaluate(acct, md2, 100.05), RiskState::Breached);
}

TEST(RiskManager, test_breached_recovery) {
    RiskConfig cfg;
    cfg.max_net_position = 100;
    cfg.cooldown_seconds = 5.0;
    cfg.max_stale_data_ms = 100000.0;
    RiskManager rm(cfg);
    Accounting acct(100000.0);
    acct.on_fill(Side::BUY, T(100.0), 100, true);
    auto md1 = make_md(100.0, 100.10, base_time());
    EXPECT_EQ(rm.evaluate(acct, md1, 100.05), RiskState::Breached);
    acct.on_fill(Side::SELL, T(100.0), 100, true);
    auto md2 = make_md(100.0, 100.10, offset_ms(6000), 2);
    EXPECT_EQ(rm.evaluate(acct, md2, 100.05), RiskState::Normal);
}

TEST(RiskManager, test_breached_recovers_into_warning) {
    RiskConfig cfg;
    cfg.max_net_position = 100;
    cfg.warning_threshold_pct = 0.80;
    cfg.cooldown_seconds = 5.0;
    cfg.max_stale_data_ms = 100000.0;
    RiskManager rm(cfg);
    Accounting acct(100000.0);
    acct.on_fill(Side::BUY, T(100.0), 100, true);
    auto md1 = make_md(100.0, 100.10, base_time());
    EXPECT_EQ(rm.evaluate(acct, md1, 100.05), RiskState::Breached);
    acct.on_fill(Side::SELL, T(100.0), 15, true);
    auto md2 = make_md(100.0, 100.10, offset_ms(6000), 2);
    EXPECT_EQ(rm.evaluate(acct, md2, 100.05), RiskState::Warning);
    EXPECT_TRUE(rm.is_quoting_allowed());
}

// AAPL 2019-10-30 16:30: a spread breach while inventory sat in Warning
// halted quoting, and inventory can only leave Warning by trading.
TEST(RiskManager, test_spread_breach_with_position_warning_does_not_deadlock) {
    RiskConfig cfg;
    cfg.max_net_position = 1000;
    cfg.max_quote_spread = 0.50;
    cfg.cooldown_seconds = 5.0;
    cfg.max_stale_data_ms = 100000.0;
    RiskManager rm(cfg);
    Accounting acct(100000.0);
    acct.on_fill(Side::SELL, T(245.0), 878, true);
    EXPECT_EQ(rm.evaluate(acct, make_md(245.00, 245.50, base_time()), 245.25),
              RiskState::Breached);
    EXPECT_EQ(rm.evaluate(acct, make_md(245.00, 245.02, offset_ms(1000), 2), 245.01),
              RiskState::Breached);  // cooldown still running
    EXPECT_EQ(rm.evaluate(acct, make_md(245.00, 245.02, offset_ms(6000), 3), 245.01),
              RiskState::Warning);
    EXPECT_TRUE(rm.is_quoting_allowed());
}

// A max loss is final: the price coming back does not restart quoting.
TEST(RiskManager, drawdown_breach_does_not_recover) {
    RiskConfig cfg;
    cfg.max_drawdown = 100.0;
    cfg.max_net_position = 100000;
    cfg.max_notional_exposure = 1e9;
    cfg.cooldown_seconds = 5.0;
    cfg.max_stale_data_ms = 100000.0;
    RiskManager rm(cfg);
    Accounting acct(100000.0);
    rm.evaluate(acct, make_md(100.0, 100.10, base_time()), 100.05);
    acct.on_fill(Side::BUY, T(100.0), 10, true);
    acct.mark_to_market(89.0);  // drawdown 110
    EXPECT_EQ(rm.evaluate(acct, make_md(88.95, 89.05, offset_ms(100), 2), 89.0),
              RiskState::Breached);
    acct.mark_to_market(91.0);  // drawdown 90: Warning
    EXPECT_EQ(rm.evaluate(acct, make_md(90.95, 91.05, offset_ms(6000), 3), 91.0),
              RiskState::Breached);
    acct.mark_to_market(96.0);  // drawdown 40: Normal
    EXPECT_EQ(rm.evaluate(acct, make_md(95.95, 96.05, offset_ms(60000), 4), 96.0),
              RiskState::Breached);
    EXPECT_TRUE(rm.reduce_only());

    // A reset accepts the loss and measures drawdown from there.
    acct.on_fill(Side::SELL, T(89.0), 10, true);  // flat, drawdown 110
    rm.evaluate(acct, make_md(88.95, 89.05, offset_ms(60001), 5), 89.0);
    rm.engage_kill_switch();
    rm.reset_kill_switch();
    EXPECT_EQ(rm.evaluate(acct, make_md(88.95, 89.05, offset_ms(70000), 6), 89.0),
              RiskState::Normal);
    EXPECT_NEAR(rm.current_drawdown(), 0.0, EPS);
}

TEST(RiskManager, only_our_own_breaches_allow_reducing) {
    RiskConfig cfg;
    cfg.max_net_position = 100;
    cfg.max_stale_data_ms = 100000.0;
    RiskManager rm(cfg);
    Accounting acct(100000.0);
    acct.on_fill(Side::BUY, T(100.0), 100, true);
    EXPECT_EQ(rm.evaluate(acct, make_md(100.0, 100.10, base_time()), 100.05), RiskState::Breached);
    EXPECT_TRUE(rm.reduce_only());
    // A wide spread on top pulls both quotes, but only while it lasts.
    rm.evaluate(acct, make_md(100.0, 101.0, offset_ms(1), 2), 100.5);
    EXPECT_FALSE(rm.reduce_only());
    rm.evaluate(acct, make_md(100.0, 100.10, offset_ms(2), 3), 100.05);
    EXPECT_TRUE(rm.reduce_only());
    // Reduced in time, so it recovers; the next spread breach pulls both quotes.
    acct.on_fill(Side::SELL, T(100.0), 90, true);
    EXPECT_EQ(rm.evaluate(acct, make_md(100.0, 100.10, offset_ms(6000), 4), 100.05), RiskState::Normal);
    rm.evaluate(acct, make_md(100.0, 101.0, offset_ms(6001), 5), 100.5);
    EXPECT_EQ(rm.evaluate(acct, make_md(100.0, 100.10, offset_ms(6002), 6), 100.05), RiskState::Breached);
    EXPECT_FALSE(rm.reduce_only());
}

// ============================================================
// Kill-switch tests (4)
// ============================================================

TEST(RiskManager, test_kill_switch_engage) {
    RiskConfig cfg;
    RiskManager rm(cfg);
    rm.engage_kill_switch();
    EXPECT_EQ(rm.current_state(), RiskState::KillSwitch);
    EXPECT_FALSE(rm.is_quoting_allowed());
}

TEST(RiskManager, test_kill_switch_evaluate_cannot_exit) {
    RiskConfig cfg;
    RiskManager rm(cfg);
    Accounting acct(100000.0);
    rm.engage_kill_switch();
    auto md = make_md(100.0, 100.10, base_time());
    rm.evaluate(acct, md, 100.05);
    EXPECT_EQ(rm.current_state(), RiskState::KillSwitch);
}

TEST(RiskManager, test_kill_switch_reset_safe) {
    RiskConfig cfg;
    RiskManager rm(cfg);
    Accounting acct(100000.0);
    auto md = make_md(100.0, 100.10, base_time());
    rm.evaluate(acct, md, 100.05);
    rm.engage_kill_switch();
    rm.reset_kill_switch();
    EXPECT_EQ(rm.current_state(), RiskState::Normal);
    EXPECT_TRUE(rm.is_quoting_allowed());
}

TEST(RiskManager, test_kill_switch_reset_unsafe) {
    RiskConfig cfg;
    cfg.max_net_position = 100;
    RiskManager rm(cfg);
    Accounting acct(100000.0);
    acct.on_fill(Side::BUY, T(100.0), 100, true);
    auto md = make_md(100.0, 100.10, base_time());
    rm.evaluate(acct, md, 100.05);
    rm.engage_kill_switch();
    EXPECT_EQ(rm.current_state(), RiskState::KillSwitch);
    rm.reset_kill_switch();
    EXPECT_EQ(rm.current_state(), RiskState::Breached);
    EXPECT_FALSE(rm.is_quoting_allowed());
}

TEST(RiskManager, test_kill_switch_reset_from_warning_recovers_after_cooldown) {
    RiskConfig cfg;
    cfg.max_quote_spread = 0.50;
    cfg.warning_threshold_pct = 0.80;
    cfg.cooldown_seconds = 5.0;
    cfg.max_stale_data_ms = 100000.0;
    RiskManager rm(cfg);
    Accounting acct(100000.0);

    EXPECT_EQ(rm.evaluate(acct, make_md(100.0, 100.45, base_time()), 100.225), RiskState::Warning);
    rm.engage_kill_switch();
    rm.reset_kill_switch();
    EXPECT_EQ(rm.current_state(), RiskState::Breached);

    EXPECT_EQ(rm.evaluate(acct, make_md(100.0, 100.05, offset_ms(1000), 2), 100.025),
              RiskState::Breached);
    EXPECT_EQ(rm.evaluate(acct, make_md(100.0, 100.05, offset_ms(60000), 3), 100.025),
              RiskState::Normal);
}

TEST(RiskManager, test_ongoing_breach_refreshes_cooldown) {
    RiskConfig cfg;
    cfg.max_quote_spread = 0.50;
    cfg.cooldown_seconds = 5.0;
    cfg.max_stale_data_ms = 100000.0;
    RiskManager rm(cfg);
    Accounting acct(100000.0);

    EXPECT_EQ(rm.evaluate(acct, make_md(100.0, 101.0, base_time(), 1), 100.5), RiskState::Breached);
    EXPECT_EQ(rm.evaluate(acct, make_md(100.0, 101.0, offset_ms(10000), 2), 100.5), RiskState::Breached);
    EXPECT_EQ(rm.evaluate(acct, make_md(100.0, 100.05, offset_ms(10001), 3), 100.025), RiskState::Breached);
    EXPECT_EQ(rm.evaluate(acct, make_md(100.0, 100.05, offset_ms(15000), 4), 100.025), RiskState::Normal);
}

// ============================================================
// Integration (1)
// ============================================================

TEST(RiskManager, test_is_quoting_allowed_integration) {
    RiskConfig cfg;
    cfg.max_net_position = 100;
    cfg.warning_threshold_pct = 0.80;
    RiskManager rm(cfg);
    Accounting acct(100000.0);

    auto md1 = make_md(100.0, 100.10, base_time());
    rm.evaluate(acct, md1, 100.05);
    EXPECT_EQ(rm.current_state(), RiskState::Normal);
    EXPECT_TRUE(rm.is_quoting_allowed());

    acct.on_fill(Side::BUY, T(100.0), 85, true);
    auto md2 = make_md(100.0, 100.10, offset_ms(100), 2);
    rm.evaluate(acct, md2, 100.05);
    EXPECT_EQ(rm.current_state(), RiskState::Warning);
    EXPECT_TRUE(rm.is_quoting_allowed());

    acct.on_fill(Side::BUY, T(100.0), 20, true);
    auto md3 = make_md(100.0, 100.10, offset_ms(200), 3);
    rm.evaluate(acct, md3, 100.05);
    EXPECT_EQ(rm.current_state(), RiskState::Breached);
    EXPECT_FALSE(rm.is_quoting_allowed());

    rm.engage_kill_switch();
    EXPECT_EQ(rm.current_state(), RiskState::KillSwitch);
    EXPECT_FALSE(rm.is_quoting_allowed());
}

}  // namespace

TEST(RiskManager, kill_switch_reset_judges_rules_evaluated_while_killed) {
    RiskConfig cfg;
    cfg.max_net_position = 1000;
    RiskManager rm(cfg);
    Accounting acct(1'000'000.0);
    rm.evaluate(acct, make_md(100.0, 100.10, base_time()), 100.05);
    rm.engage_kill_switch();
    acct.on_fill(Side::BUY, T(100.0), 1001, true);  // in-flight fill lands while killed
    EXPECT_EQ(rm.evaluate(acct, make_md(100.0, 100.10, offset_ms(1), 2), 100.05),
              RiskState::KillSwitch);
    rm.reset_kill_switch();
    EXPECT_EQ(rm.current_state(), RiskState::Breached);
    EXPECT_FALSE(rm.is_quoting_allowed());
}

TEST(RiskManager, nan_input_fails_closed) {
    RiskManager rm;
    Accounting acct(100000.0);
    acct.on_fill(Side::BUY, T(100.0), 10, true);
    EXPECT_EQ(rm.evaluate(acct, make_md(100.0, 100.10, base_time()),
                          std::numeric_limits<double>::quiet_NaN()),
              RiskState::Breached);
    EXPECT_FALSE(rm.reduce_only());
}

namespace {

// Holds 500 shares from $100 and feeds one quote a second, marked at the mid as
// MarketMakerT does. A short position sees the prices mirrored around $100.
struct HeldPosition {
    explicit HeldPosition(Side s) : side(s) { acct.on_fill(s, T(100.0), 500, true); }

    RiskState quote(double bid, double ask) {
        if (side == Side::SELL) {
            const double mirrored_bid = 200.0 - ask;
            ask = 200.0 - bid;
            bid = mirrored_bid;
        }
        mid = (bid + ask) / 2;
        acct.mark_to_market(mid);
        return evaluate(T(bid), T(ask));
    }
    // Zero prices are how MarketMakerT reports a one-sided book: the mark stays put.
    RiskState evaluate(Ticks bid, Ticks ask) {
        ++seq;
        return rm.evaluate(acct, make_md(100.0, 100.0, offset_ms(1000 * seq), seq), mid, bid, ask, bid < ask);
    }
    // Ten seconds of the real market, longer than the cooldown.
    RiskState calm() {
        RiskState state{};
        for (int i = 0; i < 10; ++i) state = quote(99.95, 100.05);
        return state;
    }

    Side side;
    RiskManager rm;  // $10,000 drawdown, $0.50 spread, 5 s cooldown
    Accounting acct{100000.0};
    double mid = 100.0;
    int seq = 0;
};

}  // namespace

// The peak never falls, so an absurd price that sets it blocks quoting for good.
TEST(RiskManager, stub_quote_does_not_set_the_profit_peak) {
    for (const Side side : {Side::BUY, Side::SELL}) {
        HeldPosition h(side);
        EXPECT_EQ(h.quote(99.95, 160.0), RiskState::Breached);  // as the very first event
        EXPECT_EQ(h.calm(), RiskState::Normal);
        h.quote(99.95, 160.0);
        h.evaluate(0, 0);  // one-sided, still marked at the stub quote's mid
        EXPECT_EQ(h.calm(), RiskState::Normal);
        EXPECT_EQ(h.quote(40.0, 100.05), RiskState::Breached);  // a false loss passes too
        EXPECT_EQ(h.evaluate(0, 0), RiskState::Breached);       // even marked there one-sided
        EXPECT_FALSE(h.rm.max_loss_hit());
        EXPECT_EQ(h.calm(), RiskState::Normal);
    }
}

TEST(RiskManager, crossed_book_does_not_set_the_profit_peak) {
    for (const Side side : {Side::BUY, Side::SELL}) {
        HeldPosition h(side);
        h.quote(150.0, 100.05);
        EXPECT_EQ(h.calm(), RiskState::Normal);
        h.quote(150.0, 100.05);
        EXPECT_EQ(h.calm(), RiskState::Normal);
    }
}

// Expensive stocks trade wider than the spread limit all day; a profit made and
// lost there is a real drawdown, measured from the price we could have exited at.
TEST(RiskManager, rally_in_a_wide_market_counts_toward_drawdown) {
    for (const Side side : {Side::BUY, Side::SELL}) {
        HeldPosition h(side);
        for (int i = 0; i <= 30; ++i) h.quote(99.70 + i, 100.30 + i);
        for (int i = 30; i >= 0; --i) h.quote(99.70 + i, 100.30 + i);
        EXPECT_EQ(h.calm(), RiskState::Breached);
        EXPECT_NEAR(h.rm.current_drawdown(), 500 * 29.70, 0.01);
    }
}

TEST(RiskManager, nan_pnl_is_a_breach_and_does_not_stick) {
    HeldPosition h(Side::BUY);
    h.acct.mark_to_market(std::numeric_limits<double>::quiet_NaN());
    EXPECT_EQ(h.evaluate(0, 0), RiskState::Breached);
    EXPECT_EQ(h.evaluate(T(99.95), T(100.05)), RiskState::Breached);
    EXPECT_EQ(h.calm(), RiskState::Normal);
}

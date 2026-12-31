#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <filesystem>

#include "MarketDataEvent.h"
#include "MarketMaker.h"
#include "MarketSimulator.h"
#include "Order.h"
#include "include/Instrument.h"
#include "include/MdLogReader.h"
#include "include/Logger.h"
#include "include/RiskManager.h"
#include "include/SimulationConfig.h"
#include "include/Strategy.h"

namespace {

// Strategy whose decisions are dictated by the test. compute_quotes
// returns whatever the test last set in `next`. No internal state.
class StubStrategy : public Strategy {
public:
    QuoteDecision next{};
    QuoteDecision compute_quotes(const StrategySnapshot&) override { return next; }
    const char* name() const override { return "stub"; }
};

struct Fixture {
    SimulationConfig            cfg;
    std::unique_ptr<MarketSimulator> sim;
    StubStrategy*               stub = nullptr;   // non-owning
    std::unique_ptr<MarketMaker> mm;
    Instrument                  ins;

    Fixture() {
        cfg.seed = 1;
        cfg.iterations = 0;
        cfg.quiet = true;
        // MM quote/amend regression tests assume an empty matching
        // engine at construction. Under QueueReactive default the
        // engine is pre-seeded with HLR initial_queue orders, which
        // changes interaction outcomes. Pin to Legacy.
        cfg.lob_model = LobModel::Legacy;
        sim = std::make_unique<MarketSimulator>(cfg);
        ins = sim->instrument_meta();
        auto owned = std::make_unique<StubStrategy>();
        stub = owned.get();
        mm = std::make_unique<MarketMaker>(ins, RiskConfig{}, std::move(owned),
                                           std::make_unique<NullLogger>());
    }

    const MatchingEngine& engine() const { return sim->get_matching_engine(); }
};

std::chrono::system_clock::time_point at(int64_t ns) {
    using sc = std::chrono::system_clock;
    return sc::time_point{
        std::chrono::duration_cast<sc::duration>(std::chrono::nanoseconds{ns})};
}

MarketDataEvent make_md(Ticks bid_px, Ticks ask_px, int64_t seq, int64_t ts_ns) {
    MarketDataEvent md;
    md.instrument = "TEST";
    md.best_bid_price = bid_px;
    md.best_ask_price = ask_px;
    md.best_bid_size = 100;
    md.best_ask_size = 100;
    md.bid_levels.emplace_back(bid_px, 100, 0ULL, at(ts_ns));
    md.ask_levels.emplace_back(ask_px, 100, 0ULL, at(ts_ns));
    md.timestamp = at(ts_ns);
    md.sequence_number = seq;
    return md;
}

QuoteDecision quote(Ticks bid_px, Ticks ask_px, int bid_sz, int ask_sz) {
    QuoteDecision d;
    d.bid_price = bid_px;
    d.ask_price = ask_px;
    d.bid_size  = bid_sz;
    d.ask_size  = ask_sz;
    d.should_quote = true;
    return d;
}

// ============================================================
// Amend matrix
// ============================================================

TEST(MMQuoteAmend, unchanged_quote_emits_no_engine_message) {
    Fixture f;
    Ticks bp = f.ins.to_ticks(99.95), ap = f.ins.to_ticks(100.05);

    f.stub->next = quote(bp, ap, 5, 5);
    f.mm->on_market_data(make_md(bp, ap, 1, 1'000'000), *f.sim);

    ASSERT_EQ(f.engine().num_orders(Side::BUY),  1u);
    ASSERT_EQ(f.engine().num_orders(Side::SELL), 1u);
    uint64_t bid_id_1 = f.engine().order_id_at_queue_pos(Side::BUY,  0, 0);
    uint64_t ask_id_1 = f.engine().order_id_at_queue_pos(Side::SELL, 0, 0);

    // Tick 2 — same quote. Engine state must be byte-identical.
    f.mm->on_market_data(make_md(bp, ap, 2, 2'000'000), *f.sim);

    EXPECT_EQ(f.engine().num_orders(Side::BUY),  1u);
    EXPECT_EQ(f.engine().num_orders(Side::SELL), 1u);
    EXPECT_EQ(f.engine().order_id_at_queue_pos(Side::BUY,  0, 0), bid_id_1);
    EXPECT_EQ(f.engine().order_id_at_queue_pos(Side::SELL, 0, 0), ask_id_1);
    EXPECT_EQ(f.engine().leaves_qty_of(bid_id_1), 5);
    EXPECT_EQ(f.engine().leaves_qty_of(ask_id_1), 5);
}

TEST(MMQuoteAmend, retries_unchanged_quote_after_delayed_exchange_rejection) {
    Fixture f;
    f.cfg.ack_latency.kind = mme::LatencyDistribution::Constant;
    f.cfg.ack_latency.mean_ns = 1000;
    f.cfg.event_log_path = (std::filesystem::temp_directory_path() / "mme_gateway_reject.bin").string();
    f.sim = std::make_unique<MarketSimulator>(f.cfg);
    // Place the exchange ask first. The maker quotes a stale bid that crosses it.
    constexpr uint64_t seller = 17;
    const auto ask = f.ins.to_ticks(90);
    const auto market = f.sim->generate_event();
    ASSERT_EQ(f.sim->submit_order(Order(seller, Side::SELL, ask, 100, at(0)),
                                  OrderType::POST_ONLY), OrderStatus::ACKNOWLEDGED);
    f.stub->next = quote(ask, f.ins.to_ticks(110), 5, 5);
    f.mm->on_market_data(market, *f.sim);
    auto rejection_tick = f.sim->generate_event();
    ASSERT_TRUE(f.engine().empty(Side::BUY));
    ASSERT_EQ(rejection_tick.inactive_order_ids.size(), 1u);
    ASSERT_FALSE(f.sim->cancel_order(seller));  // in flight; lands before the requote
    f.mm->on_market_data(rejection_tick, *f.sim);
    f.sim->generate_event();
    ASSERT_FALSE(f.engine().empty(Side::BUY));
    EXPECT_EQ(f.engine().best_price(Side::BUY), ask);
    EXPECT_EQ(f.mm->get_total_fills(), 0);
    f.sim.reset(); // Flush the event log.
    MdLogReader log(f.cfg.event_log_path);
    ASSERT_TRUE(log.next());
    const auto saved = log.next();
    ASSERT_TRUE(saved);
    EXPECT_EQ(saved->inactive_order_ids, rejection_tick.inactive_order_ids);
    std::filesystem::remove(f.cfg.event_log_path);
}

TEST(MMQuoteAmend, books_fill_that_removes_last_bid) {
    Fixture f;
    const Ticks bid = f.ins.to_ticks(99.95), ask = f.ins.to_ticks(100.05);
    f.stub->next = quote(bid, ask, 5, 5);
    f.mm->on_market_data(make_md(bid, ask, 1, 1'000'000), *f.sim);
    const auto bid_id = f.engine().order_id_at_queue_pos(Side::BUY, 0, 0);
    const double cash_before = f.mm->get_cash();
    const double last_mark = f.mm->get_mark_price();

    auto md = make_md(0, ask, 2, 2'000'000);
    Order sell(123, Side::SELL, bid, 5, md.timestamp);
    ASSERT_EQ(f.sim->submit_order(sell, OrderType::IOC), OrderStatus::FILLED);
    md.bid_levels.clear();
    md.best_bid_size = 0;
    md.mm_fills.push_back({bid_id, 1, Side::BUY, bid, 5, 0, md.timestamp});
    f.mm->on_market_data(md, *f.sim);

    EXPECT_EQ(f.mm->get_total_fills(), 1);
    EXPECT_EQ(f.mm->get_inventory(), 5);
    EXPECT_DOUBLE_EQ(f.mm->get_cash(), cash_before - 5 * f.ins.to_price(bid));
    EXPECT_NEAR(f.mm->get_unrealized_pnl(), 5 * (last_mark - f.ins.to_price(bid)), 1e-10);
    EXPECT_EQ(f.engine().num_orders(Side::BUY), 0u);

    f.mm->on_market_data(make_md(bid, ask, 3, 3'000'000), *f.sim);
    EXPECT_EQ(f.engine().num_orders(Side::BUY), 1u);
    EXPECT_NE(f.engine().order_id_at_queue_pos(Side::BUY, 0, 0), bid_id);
}

TEST(MMQuoteAmend, smaller_size_at_same_price_preserves_queue_position) {
    Fixture f;
    Ticks bp = f.ins.to_ticks(99.95), ap = f.ins.to_ticks(100.05);

    f.stub->next = quote(bp, ap, 10, 10);
    f.mm->on_market_data(make_md(bp, ap, 1, 1'000'000), *f.sim);

    uint64_t mm_bid = f.engine().order_id_at_queue_pos(Side::BUY, 0, 0);

    // Plant a competing external order behind the MM at the same bid price.
    constexpr uint64_t kExtId = 99999ULL;
    Order external(kExtId, Side::BUY, bp, 4, at(1'500'000));
    ASSERT_EQ(f.sim->submit_order(external, OrderType::POST_ONLY),
              OrderStatus::ACKNOWLEDGED);
    ASSERT_EQ(f.engine().order_id_at_queue_pos(Side::BUY, 0, 0), mm_bid);
    ASSERT_EQ(f.engine().order_id_at_queue_pos(Side::BUY, 0, 1), kExtId);

    // Tick 2 — MM downsizes its bid (same price, smaller size).
    f.stub->next = quote(bp, ap, 6, 10);
    f.mm->on_market_data(make_md(bp, ap, 2, 2'000'000), *f.sim);

    // Queue order preserved: MM still ahead, external still behind.
    EXPECT_EQ(f.engine().order_id_at_queue_pos(Side::BUY, 0, 0), mm_bid);
    EXPECT_EQ(f.engine().order_id_at_queue_pos(Side::BUY, 0, 1), kExtId);
    EXPECT_EQ(f.engine().leaves_qty_of(mm_bid), 6);
    EXPECT_EQ(f.engine().leaves_qty_of(kExtId), 4);
    EXPECT_EQ(f.engine().qty_at_depth(Side::BUY, 0), 10);
}

TEST(MMQuoteAmend, larger_size_at_same_price_is_skipped_to_keep_queue_position) {
    Fixture f;
    Ticks bp = f.ins.to_ticks(99.95), ap = f.ins.to_ticks(100.05);

    f.stub->next = quote(bp, ap, 10, 10);
    f.mm->on_market_data(make_md(bp, ap, 1, 1'000'000), *f.sim);
    uint64_t mm_bid = f.engine().order_id_at_queue_pos(Side::BUY, 0, 0);

    constexpr uint64_t kExtId = 99999ULL;
    ASSERT_EQ(f.sim->submit_order(Order(kExtId, Side::BUY, bp, 4, at(1'500'000)),
                                  OrderType::POST_ONLY),
              OrderStatus::ACKNOWLEDGED);

    // Tick 2 — strategy wants a bigger bid at the same price: no amend is sent.
    f.stub->next = quote(bp, ap, 20, 10);
    f.mm->on_market_data(make_md(bp, ap, 2, 2'000'000), *f.sim);

    EXPECT_EQ(f.engine().order_id_at_queue_pos(Side::BUY, 0, 0), mm_bid);
    EXPECT_EQ(f.engine().order_id_at_queue_pos(Side::BUY, 0, 1), kExtId);
    EXPECT_EQ(f.engine().leaves_qty_of(mm_bid), 10);
}

TEST(MMQuoteAmend, price_change_loses_position_at_new_level) {
    Fixture f;
    Ticks bp = f.ins.to_ticks(99.95), ap = f.ins.to_ticks(100.05);

    f.stub->next = quote(bp, ap, 5, 5);
    f.mm->on_market_data(make_md(bp, ap, 1, 1'000'000), *f.sim);
    uint64_t mm_bid = f.engine().order_id_at_queue_pos(Side::BUY, 0, 0);

    // Tick 2 — MM moves bid down one tick.
    Ticks new_bp = bp - 1;
    f.stub->next = quote(new_bp, ap, 5, 5);
    f.mm->on_market_data(make_md(new_bp, ap, 2, 2'000'000), *f.sim);

    // Single price level at the new bid; MM order is the sole occupant
    // (queue was effectively reset by the amend-with-price-change).
    EXPECT_EQ(f.engine().num_levels(Side::BUY), 1u);
    EXPECT_EQ(f.engine().best_price(Side::BUY), new_bp);
    EXPECT_EQ(f.engine().order_id_at_queue_pos(Side::BUY, 0, 0), mm_bid);
    EXPECT_EQ(f.engine().leaves_qty_of(mm_bid), 5);
}

TEST(MMQuoteAmend, should_quote_false_cancels_existing) {
    Fixture f;
    Ticks bp = f.ins.to_ticks(99.95), ap = f.ins.to_ticks(100.05);

    f.stub->next = quote(bp, ap, 5, 5);
    f.mm->on_market_data(make_md(bp, ap, 1, 1'000'000), *f.sim);
    ASSERT_EQ(f.engine().num_orders(Side::BUY),  1u);
    ASSERT_EQ(f.engine().num_orders(Side::SELL), 1u);

    // Tick 2 — strategy pulls (should_quote=false).
    QuoteDecision pull{};
    pull.should_quote = false;
    f.stub->next = pull;
    f.mm->on_market_data(make_md(bp, ap, 2, 2'000'000), *f.sim);

    EXPECT_EQ(f.engine().num_orders(Side::BUY),  0u);
    EXPECT_EQ(f.engine().num_orders(Side::SELL), 0u);
}

// ============================================================
// Execution hygiene
// ============================================================

// AAPL 2019-10-30: an inventory skew pushed the bid onto the best ask; the
// post-only amend was rejected 195,790 times and the stale bid stayed put.
TEST(MMQuoteAmend, crossing_bid_is_repriced_below_best_ask) {
    Fixture f;
    const Ticks bp = f.ins.to_ticks(99.95), ap = f.ins.to_ticks(100.05);
    ASSERT_EQ(f.sim->submit_order(Order(77, Side::SELL, ap, 100, at(0)), OrderType::POST_ONLY),
              OrderStatus::ACKNOWLEDGED);
    f.stub->next = quote(bp, ap + 1, 5, 5);
    f.mm->on_market_data(make_md(bp, ap, 1, 1'000'000), *f.sim);

    f.stub->next = quote(ap, ap + 1, 5, 5);
    f.mm->on_market_data(make_md(bp, ap, 2, 2'000'000), *f.sim);

    EXPECT_EQ(f.engine().best_price(Side::BUY), ap - 1);
}

TEST(MMQuoteAmend, quotes_moving_up_past_own_ask_are_not_rejected) {
    Fixture f;
    const Ticks b = f.ins.to_ticks(100.00);
    f.stub->next = quote(b, b + 1, 5, 5);
    f.mm->on_market_data(make_md(b - 5, b + 10, 1, 1'000'000), *f.sim);

    f.stub->next = quote(b + 2, b + 3, 5, 5);  // new bid is above our resting ask
    f.mm->on_market_data(make_md(b - 5, b + 10, 2, 2'000'000), *f.sim);

    EXPECT_EQ(f.engine().best_price(Side::BUY),  b + 2);
    EXPECT_EQ(f.engine().best_price(Side::SELL), b + 3);
}

TEST(MMQuoteAmend, zero_size_pulls_only_that_side) {
    Fixture f;
    const Ticks bp = f.ins.to_ticks(99.95), ap = f.ins.to_ticks(100.05);
    f.stub->next = quote(bp, ap, 5, 5);
    f.mm->on_market_data(make_md(bp, ap, 1, 1'000'000), *f.sim);

    f.stub->next = quote(bp, ap, 0, 5);
    f.mm->on_market_data(make_md(bp, ap, 2, 2'000'000), *f.sim);

    EXPECT_EQ(f.engine().num_orders(Side::BUY),  0u);
    EXPECT_EQ(f.engine().num_orders(Side::SELL), 1u);
}

// AAPL 2019-10-30 16:30: 100-share quotes took inventory from -32 to -878
// in one minute. A full fill must never take position to the limit.
TEST(MMQuoteAmend, quote_size_respects_position_room) {
    Fixture f;
    RiskConfig risk;
    risk.max_net_position = 10;
    auto owned = std::make_unique<StubStrategy>();
    StubStrategy* stub = owned.get();
    MarketMaker mm(f.ins, risk, std::move(owned), std::make_unique<NullLogger>());
    const Ticks bp = f.ins.to_ticks(99.95), ap = f.ins.to_ticks(100.05);

    stub->next = quote(bp, ap, 20, 20);
    mm.on_market_data(make_md(bp, ap, 1, 1'000'000), *f.sim);
    const auto bid_id = f.engine().order_id_at_queue_pos(Side::BUY,  0, 0);
    const auto ask_id = f.engine().order_id_at_queue_pos(Side::SELL, 0, 0);
    EXPECT_EQ(f.engine().leaves_qty_of(bid_id), 9);
    EXPECT_EQ(f.engine().leaves_qty_of(ask_id), 9);

    auto md = make_md(bp, ap, 2, 2'000'000);
    ASSERT_EQ(f.sim->submit_order(Order(123, Side::SELL, bp, 9, md.timestamp), OrderType::IOC),
              OrderStatus::FILLED);
    md.mm_fills.push_back({bid_id, 1, Side::BUY, bp, 9, 0, md.timestamp});
    mm.on_market_data(md, *f.sim);

    EXPECT_EQ(mm.get_inventory(), 9);
    EXPECT_EQ(f.engine().num_orders(Side::BUY), 0u);    // no room left to buy
    // Room to sell grew to 18, but a same-price size-up is skipped to keep
    // queue priority; the resting 9 already covers the whole position.
    EXPECT_EQ(f.engine().leaves_qty_of(ask_id), 9);
}

TEST(MMQuoteAmend, rejected_amend_cancels_stale_quote) {
    Fixture f;
    const Ticks bp = f.ins.to_ticks(99.95), ap = f.ins.to_ticks(100.05);
    f.stub->next = quote(bp, ap, 5, 5);
    f.mm->on_market_data(make_md(bp, ap, 1, 1'000'000), *f.sim);

    // An ask the market data has not shown yet makes the bid amend cross.
    const Ticks hidden_ask = f.ins.to_ticks(99.98);
    ASSERT_EQ(f.sim->submit_order(Order(88, Side::SELL, hidden_ask, 100, at(0)),
                                  OrderType::POST_ONLY), OrderStatus::ACKNOWLEDGED);
    f.stub->next = quote(hidden_ask, ap, 5, 5);
    f.mm->on_market_data(make_md(bp, ap, 2, 2'000'000), *f.sim);

    EXPECT_EQ(f.engine().num_orders(Side::BUY), 0u);
}

TEST(MMQuoteAmend, one_sided_book_withdraws_quotes_and_evaluates_fill_risk) {
    Fixture f;
    RiskConfig risk;
    risk.max_drawdown = 0.20;
    auto owned = std::make_unique<StubStrategy>();
    StubStrategy* stub = owned.get();
    MarketMaker mm(f.ins, risk, std::move(owned), std::make_unique<NullLogger>());

    // Tick 1: mark is $100.00 ($99.95 / $100.05); rest a 10-share bid inside at $100.04.
    const Ticks bp = f.ins.to_ticks(99.95), ap = f.ins.to_ticks(100.05);
    const Ticks inside_bid = ap - 1;
    stub->next = quote(inside_bid, ap, 10, 10);
    mm.on_market_data(make_md(bp, ap, 1, 1'000'000), *f.sim);
    const auto bid_id = f.engine().order_id_at_queue_pos(Side::BUY, 0, 0);

    // Tick 2: 6-share partial fill at $100.04 (4 shares left) arrives with empty
    // external bids -> -$0.24 vs $100.00 last mark breaches max_drawdown ($0.20),
    // and both the 4-share residual bid and 10-share ask are cancelled.
    auto md = make_md(0, ap, 2, 2'000'000);
    ASSERT_EQ(f.sim->submit_order(Order(500, Side::SELL, inside_bid, 6, md.timestamp), OrderType::IOC),
              OrderStatus::FILLED);
    ASSERT_EQ(f.engine().leaves_qty_of(bid_id), 4);
    md.bid_levels.clear();
    md.best_bid_size = 0;
    md.mm_fills.push_back({bid_id, 1, Side::BUY, inside_bid, 6, 4, md.timestamp});
    mm.on_market_data(md, *f.sim);

    EXPECT_EQ(f.engine().num_orders(Side::BUY), 0u);
    EXPECT_EQ(f.engine().num_orders(Side::SELL), 0u);
    EXPECT_EQ(mm.get_risk_state(), RiskState::Breached);
}

void check_max_loss_stop(MarketDataEvent final_update) {
    Fixture f;
    RiskConfig risk;
    risk.max_drawdown = 1.0;
    risk.min_quote_size = 5;  // must not strand the last shares
    auto owned = std::make_unique<StubStrategy>();
    StubStrategy* stub = owned.get();
    MarketMaker mm(f.ins, risk, std::move(owned), std::make_unique<NullLogger>());
    const Ticks bp = f.ins.to_ticks(99.95), ap = f.ins.to_ticks(100.05);
    stub->next = quote(bp, ap, 10, 10);
    mm.on_market_data(make_md(bp, ap, 1, 1'000'000), *f.sim);
    const auto bid_id = f.engine().order_id_at_queue_pos(Side::BUY, 0, 0);

    // Buys 3, then the market falls $0.50: a $1.35 loss against a $1 limit.
    ASSERT_EQ(f.sim->submit_order(Order(500, Side::SELL, bp, 3, at(2'000'000)), OrderType::IOC),
              OrderStatus::FILLED);
    auto md = make_md(bp - 50, ap - 50, 2, 2'000'000);
    md.mm_fills.push_back({bid_id, 1, Side::BUY, bp, 3, 7, md.timestamp});
    stub->next = quote(bp - 50, ap - 50, 10, 10);
    mm.on_market_data(md, *f.sim);
    EXPECT_EQ(mm.get_risk_state(), RiskState::Breached);
    EXPECT_EQ(f.engine().num_orders(Side::BUY), 0u);
    ASSERT_EQ(f.engine().num_orders(Side::SELL), 1u);
    const auto ask_id = f.engine().order_id_at_queue_pos(Side::SELL, 0, 0);
    EXPECT_EQ(f.engine().leaves_qty_of(ask_id), 3);  // never more than we hold

    ASSERT_EQ(f.sim->submit_order(Order(501, Side::BUY, ap - 50, 3, at(3'000'000)), OrderType::IOC),
              OrderStatus::FILLED);
    final_update.mm_fills.push_back({ask_id, 2, Side::SELL, ap - 50, 3, 0, final_update.timestamp});
    mm.on_market_data(final_update, *f.sim);
    EXPECT_EQ(mm.get_inventory(), 0);
    EXPECT_EQ(mm.get_risk_state(), RiskState::KillSwitch);

    // A recovered market an hour later changes nothing.
    stub->next = quote(bp, ap, 10, 10);
    mm.on_market_data(make_md(bp, ap, 4, 3'600'000'000'000), *f.sim);
    EXPECT_EQ(mm.get_risk_state(), RiskState::KillSwitch);
    EXPECT_EQ(f.engine().num_orders(Side::BUY) + f.engine().num_orders(Side::SELL), 0u);
}

TEST(MMQuoteAmend, max_loss_reduces_to_flat_then_stops_for_good) {
    check_max_loss_stop(make_md(9945, 9955, 3, 3'000'000));
}

TEST(MMQuoteAmend, max_loss_stops_when_last_fill_leaves_an_unusable_book) {
    auto empty_ask = make_md(9945, 0, 3, 3'000'000);
    empty_ask.ask_levels.clear();
    empty_ask.best_ask_size = 0;
    check_max_loss_stop(empty_ask);
    check_max_loss_stop(make_md(9945, 9945, 3, 3'000'000));
    check_max_loss_stop(make_md(9945, 9944, 3, 3'000'000));
}

TEST(MMQuoteAmend, settlement_refreshes_risk_without_posting_new_quotes) {
    SimulationConfig cfg;
    cfg.hlr.initial_queue[0] = 0;
    cfg.matching_latency = {mme::LatencyDistribution::Constant, 1'000'000, 0};
    MarketSimulator sim(cfg);
    RiskConfig risk;
    risk.max_drawdown = 0.04;
    auto strategy = std::make_unique<StubStrategy>();
    strategy->next = quote(10001, 10002, 100, 0);
    MarketMaker mm(sim.instrument_meta(), risk, std::move(strategy));
    mm.on_market_data(make_md(9998, 10002, 1, 1'000), sim);

    // The first crossing add buys us five shares a cent above the mark.
    constexpr uint64_t bid = (1ULL << 48) | 1;
    const auto& engine = sim.get_matching_engine();
    for (int i = 0; i < 1000 && engine.leaves_qty_of(bid) != 95; ++i) {
        ASSERT_TRUE(sim.generate_event().mm_fills.empty());
    }
    ASSERT_EQ(engine.leaves_qty_of(bid), 95);
    ASSERT_EQ(mm.get_risk_state(), RiskState::Normal);
    mm.settle(sim);
    EXPECT_EQ(mm.get_inventory(), 5);
    EXPECT_EQ(mm.get_fill_volume(), 5);
    EXPECT_EQ(mm.get_partial_fill_volume(), 5);
    EXPECT_NEAR(mm.get_drawdown(), 0.05, 1e-9);
    EXPECT_EQ(mm.get_risk_state(), RiskState::Breached);
    EXPECT_EQ(engine.leaves_qty_of(bid), 95);
    mm.settle(sim);
    EXPECT_EQ(mm.get_total_fills(), 1);
    EXPECT_EQ(mm.get_fill_volume(), 5);
}

TEST(MMQuoteAmend, settlement_observes_a_cancel_that_has_landed_without_its_report) {
    SimulationConfig cfg;
    cfg.matching_latency = {mme::LatencyDistribution::Constant, 1'000'000, 0};
    MarketSimulator sim(cfg);
    RiskConfig risk;
    risk.max_drawdown = 1;
    auto strategy = std::make_unique<StubStrategy>();
    strategy->next = quote(9995, 10005, 5, 5);
    MarketMaker mm(sim.instrument_meta(), risk, std::move(strategy));
    mm.on_market_data(make_md(9995, 10005, 1, 1'000), sim);
    sim.generate_event();
    constexpr uint64_t bid = (1ULL << 48) | 1;
    ASSERT_TRUE(sim.get_matching_engine().contains(bid));
    auto loss = make_md(9995, 10005, 2, 2'000);
    loss.mm_fills = {{100, 1, Side::BUY, 10100, 5, 0, loss.timestamp},
                     {101, 2, Side::SELL, 10000, 5, 0, loss.timestamp}};
    mm.on_market_data(loss, sim);
    ASSERT_EQ(mm.get_risk_state(), RiskState::Breached);
    ASSERT_TRUE(sim.generate_event().inactive_order_ids.empty());
    ASSERT_FALSE(sim.get_matching_engine().contains(bid));
    mm.settle(sim);
    EXPECT_EQ(mm.get_risk_state(), RiskState::KillSwitch);
}

// Under latency a cancelled quote can still fill, so the stop waits for its final report.
TEST(MMQuoteAmend, max_loss_stop_waits_for_cancels_in_flight) {
    Fixture f;
    f.cfg.ack_latency = {mme::LatencyDistribution::Constant, 1000, 0};
    f.sim = std::make_unique<MarketSimulator>(f.cfg);
    RiskConfig risk;
    risk.max_drawdown = 1.0;
    auto owned = std::make_unique<StubStrategy>();
    StubStrategy* stub = owned.get();
    MarketMaker mm(f.ins, risk, std::move(owned), std::make_unique<NullLogger>());
    const Ticks bp = f.ins.to_ticks(50.0), ap = f.ins.to_ticks(50.10);
    stub->next = quote(bp, ap, 10, 10);
    mm.on_market_data(make_md(bp, ap, 1, 1'000'000), *f.sim);
    for (int i = 0; i < 10 && f.engine().empty(Side::BUY); ++i) f.sim->generate_event();
    ASSERT_FALSE(f.engine().empty(Side::BUY));  // landed, so a cancel now takes time
    constexpr std::uint64_t bid_id = (1ULL << 48) | 1, ask_id = (1ULL << 48) | 2;

    auto md = make_md(bp - 50, ap - 50, 2, 2'000'000);
    md.mm_fills.push_back({bid_id, 1, Side::BUY, bp, 3, 7, md.timestamp});
    mm.on_market_data(md, *f.sim);  // max loss: cancels the bid, keeps selling 3
    md = make_md(bp - 50, ap - 50, 3, 3'000'000);
    md.mm_fills.push_back({ask_id, 2, Side::SELL, ap, 3, 0, md.timestamp});
    mm.on_market_data(md, *f.sim);
    EXPECT_EQ(mm.get_inventory(), 0);
    EXPECT_EQ(mm.get_risk_state(), RiskState::Breached);

    // The bid filled before its cancel landed: sell that too, then stop.
    md = make_md(bp - 50, ap - 50, 4, 4'000'000);
    md.mm_fills.push_back({bid_id, 3, Side::BUY, bp, 7, 0, md.timestamp});
    mm.on_market_data(md, *f.sim);
    EXPECT_EQ(mm.get_risk_state(), RiskState::Breached);
    md = make_md(bp - 50, ap - 50, 5, 5'000'000);
    md.mm_fills.push_back({(1ULL << 48) | 3, 4, Side::SELL, ap - 50, 7, 0, md.timestamp});
    mm.on_market_data(md, *f.sim);
    EXPECT_EQ(mm.get_inventory(), 0);
    EXPECT_EQ(mm.get_risk_state(), RiskState::KillSwitch);
}

TEST(MMQuoteAmend, quote_size_respects_exact_notional_headroom) {
    Fixture f;
    RiskConfig risk;
    risk.max_notional_exposure = 500000.0;
    risk.max_net_position = 1000;
    risk.max_quote_size = 1000;
    auto owned = std::make_unique<StubStrategy>();
    StubStrategy* stub = owned.get();
    MarketMaker mm(f.ins, risk, std::move(owned), std::make_unique<NullLogger>());

    const Ticks bp = f.ins.to_ticks(599.95), ap = f.ins.to_ticks(600.05);  // mid = $600.00
    stub->next = quote(bp, ap, 900, 900);
    mm.on_market_data(make_md(bp, ap, 1, 1'000'000), *f.sim);
    const auto bid_id = f.engine().order_id_at_queue_pos(Side::BUY, 0, 0);
    EXPECT_EQ(f.engine().leaves_qty_of(bid_id), 833);  // 833 * $600 = $499,800 < $500k
}

TEST(MMQuoteAmend, colliding_quotes_split_and_transient_lock_pulls_without_cooldown) {
    Fixture f;
    const Ticks bp = 39, ap = 41;  // $0.39 / $0.41, mid $0.40
    f.stub->next = quote(40, 40, 5, 5);
    f.mm->on_market_data(make_md(bp, ap, 1, 1'000'000), *f.sim);
    ASSERT_EQ(f.engine().num_orders(Side::BUY), 1u);
    ASSERT_EQ(f.engine().num_orders(Side::SELL), 1u);
    EXPECT_LT(f.engine().best_price(Side::BUY), f.engine().best_price(Side::SELL));

    // Transient 1-tick external lock at 40/40 pulls quotes without a 5 s breach.
    f.mm->on_market_data(make_md(40, 40, 2, 2'000'000), *f.sim);
    EXPECT_EQ(f.engine().num_orders(Side::BUY), 0u);
    EXPECT_EQ(f.engine().num_orders(Side::SELL), 0u);
    EXPECT_EQ(f.mm->get_risk_state(), RiskState::Normal);

    // Next normal tick resumes quoting immediately (0.001 s later, < 5 s cooldown).
    f.mm->on_market_data(make_md(bp, ap, 3, 3'000'000), *f.sim);
    EXPECT_EQ(f.engine().num_orders(Side::BUY), 1u);
    EXPECT_EQ(f.engine().num_orders(Side::SELL), 1u);
}

} // namespace

TEST(MMQuoteAmend, redelivered_update_does_not_book_its_fill_twice) {
    Fixture f;
    const Ticks bp = f.ins.to_ticks(99.95), ap = f.ins.to_ticks(100.05);
    f.stub->next = quote(bp, ap, 5, 5);
    f.mm->on_market_data(make_md(bp, ap, 1, 1'000'000), *f.sim);
    const auto ask_id = f.engine().order_id_at_queue_pos(Side::SELL, 0, 0);

    auto md = make_md(bp, ap, 2, 2'000'000);
    md.mm_fills.push_back({ask_id, 1, Side::SELL, ap, 5, 0, md.timestamp});
    f.mm->on_market_data(md, *f.sim);
    ASSERT_EQ(f.mm->get_inventory(), -5);

    f.mm->on_market_data(md, *f.sim);                                   // duplicate
    f.mm->on_market_data(make_md(bp, ap, 1, 3'000'000), *f.sim);        // backward
    EXPECT_EQ(f.mm->get_inventory(), -5);
    EXPECT_EQ(f.mm->get_total_fills(), 1);
}

TEST(MMQuoteAmend, quote_rate_limit_holds_within_one_update) {
    // Risk runs once per update, before both quotes go out: with a budget of
    // one quote per second, only one of the two may be sent.
    Fixture f;
    RiskConfig risk;
    risk.max_quotes_per_second = 1;
    auto owned = std::make_unique<StubStrategy>();
    owned->next = quote(f.ins.to_ticks(99.95), f.ins.to_ticks(100.05), 5, 5);
    MarketMaker mm(f.ins, risk, std::move(owned), std::make_unique<NullLogger>());
    mm.on_market_data(make_md(f.ins.to_ticks(99.95), f.ins.to_ticks(100.05), 1, 1'000'000), *f.sim);
    EXPECT_EQ(f.engine().num_orders(Side::BUY) + f.engine().num_orders(Side::SELL), 1u);
}

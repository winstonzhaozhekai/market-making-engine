// M8 done-when: feed_latency sweep produces a monotonely-declining fill
// rate in the regime where lag-induced drift is comparable to (or larger
// than) the synthetic LOB spread.
//
// At very small lag, the simulator's queue-position model still admits an
// adverse-selection bump where stale-but-still-near-mid MM quotes get
// picked off MORE often than zero-lag quotes (real HFT physics — the
// "picked off slowly" regime). The bump is real and would not survive
// M9's queue-reactive LOB. The test brackets the *post-peak* monotone
// region [100µs..2ms] at vol=0.005 so the assertion measures the gate's
// dominant effect: increasingly stale MM quotes more often miss the
// market entirely, so fill count strictly decreases.
//
// Determinism: seed=42 fixes the sim path; latency_seed=0xC0FFEE fixes
// the per-stage samplers; iteration count is large enough that signal
// (fill-rate gradient) clears RNG noise.

#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "MarketSimulator.h"
#include "include/HeuristicStrategy.h"
#include "include/Logger.h"
#include "include/MarketMakerT.h"
#include "include/SimulationConfig.h"

namespace {

std::int64_t run_to_completion(const SimulationConfig& cfg) {
    MarketSimulator simulator(cfg);
    RiskConfig risk_cfg;
    HeuristicStrategy strategy;
    NullLogger logger;
    mme::MarketMakerT<HeuristicStrategy, NullLogger> mm(
        simulator.instrument_meta(), risk_cfg, &strategy, &logger);

    for (int i = 0; i < cfg.iterations; ++i) {
        MarketDataEvent md;
        try {
            md = simulator.generate_event();
        } catch (const std::out_of_range&) {
            break;
        }
        mm.on_market_data(md, simulator);
    }
    return static_cast<std::int64_t>(mm.get_total_fills());
}

SimulationConfig make_sweep_config(std::int64_t feed_mean_ns) {
    SimulationConfig cfg;
    cfg.seed         = 42;
    cfg.iterations   = 100'000;
    cfg.volatility   = 0.005;
    cfg.quiet        = true;
    cfg.latency_seed = 0xC0FFEEu;
    cfg.feed_latency.kind    = mme::LatencyDistribution::Constant;
    cfg.feed_latency.mean_ns = feed_mean_ns;
    // M8 monotone decline is a property of the brownian-driven Legacy
    // generator + 20%-IOC counterparty + M8 queue-position gate. Under
    // QueueReactive the decline becomes flat (see M9/4 LobRealism); pin
    // here so the M8 regression test stays on the path it was written for.
    cfg.lob_model = LobModel::Legacy;
    return cfg;
}

} // namespace

TEST(LatencyMonotonicity, FeedLatencyReducesFillCountInPostPeakRegime) {
    const std::vector<std::int64_t> sweep_ns = {
        100'000,     // 100 µs
        500'000,     // 500 µs
        2'000'000,   //   2 ms
    };

    std::vector<std::int64_t> fills;
    fills.reserve(sweep_ns.size());
    for (std::int64_t ns : sweep_ns) {
        fills.push_back(run_to_completion(make_sweep_config(ns)));
    }

    ASSERT_EQ(fills.size(), sweep_ns.size());
    for (std::size_t i = 0; i + 1 < fills.size(); ++i) {
        EXPECT_GT(fills[i], fills[i + 1])
            << "fills(feed=" << sweep_ns[i] << "ns)=" << fills[i]
            << " must exceed fills(feed=" << sweep_ns[i + 1] << "ns)="
            << fills[i + 1] << " for monotone decline";
    }
}

TEST(LatencyMonotonicity, ZeroLatencyEnginesNoScheduler) {
    // Confirms the byte-equality fast path: at all-zero latency the
    // simulator's `latency_` optional is unengaged and the scheduler
    // contributes nothing to the run. The byte-equality test in
    // test_binary_log_roundtrip is the authoritative check; this test
    // adds an explicit assertion at the simulator-output level that the
    // fill count is deterministic across re-runs of the zero-latency
    // path.
    SimulationConfig cfg;
    cfg.seed       = 1337;
    cfg.iterations = 10'000;
    cfg.quiet      = true;
    // All three stages default to Zero in SimulationConfig.

    std::int64_t fills_a = run_to_completion(cfg);
    std::int64_t fills_b = run_to_completion(cfg);
    EXPECT_EQ(fills_a, fills_b) << "zero-latency run must be deterministic";
}

TEST(LatencyMonotonicity, PendingOrderAmendsDoNotStarveArrivalAndRandomAcksDoNotHeadOfLineBlock) {
    // Part 1: 5 µs constant ack delay amended every 1 µs must still land on step 5.
    SimulationConfig cfg;
    cfg.lob_model = LobModel::Legacy;
    cfg.quiet = true;
    cfg.ack_latency = {mme::LatencyDistribution::Constant, 5000, 0};
    MarketSimulator sim(cfg);
    const auto ts = sim.generate_event().timestamp;  // step 1 (1 µs)
    ASSERT_EQ(sim.submit_order(Order(101, Side::BUY, 9900, 5, ts), OrderType::POST_ONLY),
              OrderStatus::ACKNOWLEDGED);
    for (int step = 0; step < 4; ++step) {
        ASSERT_TRUE(sim.amend_order(101, 9901 + step, 5, ts));
        (void)sim.generate_event();
        EXPECT_FALSE(sim.get_matching_engine().contains(101));
    }
    // 5th µs after submission: order lands with its latest amended price.
    (void)sim.generate_event();
    ASSERT_TRUE(sim.get_matching_engine().contains(101));
    EXPECT_EQ(sim.get_matching_engine().best_price(Side::BUY), 9904);

    // Part 2: under random ack latency, a fast second order can land ahead of a slower first order.
    SimulationConfig rand_cfg;
    rand_cfg.lob_model = LobModel::Legacy;
    rand_cfg.quiet = true;
    rand_cfg.latency_seed = 7;
    rand_cfg.ack_latency = {mme::LatencyDistribution::Exponential, 20'000, 0};
    bool saw_out_of_order_land = false;
    for (uint32_t lseed = 1; lseed <= 50 && !saw_out_of_order_land; ++lseed) {
        rand_cfg.latency_seed = lseed;
        MarketSimulator rsim(rand_cfg);
        const auto rts = rsim.generate_event().timestamp;
        rsim.submit_order(Order(1, Side::BUY, 9800, 5, rts), OrderType::POST_ONLY);
        rsim.submit_order(Order(2, Side::SELL, 10200, 5, rts), OrderType::POST_ONLY);
        for (int step = 0; step < 100; ++step) {
            (void)rsim.generate_event();
            const bool has1 = rsim.get_matching_engine().contains(1);
            const bool has2 = rsim.get_matching_engine().contains(2);
            if (!has1 && has2) {
                saw_out_of_order_land = true;
                break;
            }
            if (has1 && has2) break;
        }
    }
    EXPECT_TRUE(saw_out_of_order_land);
}

TEST(LatencyMonotonicity, FeedLagDoesNotRatchetAfterDelaySpikes) {
    // With zero matching latency a fill rides the next delivered event, so
    // fill time minus that event's creation time is the feed lag right now.
    // In-order delivery of 10 µs exponential draws gives a ~30 µs lag; the
    // ratchet bug held it at the run's worst spike (137 µs on this seed).
    SimulationConfig cfg;
    cfg.quiet = true;
    cfg.latency_seed = 0xC0FFEEu;
    cfg.feed_latency = {mme::LatencyDistribution::Exponential, 10'000, 0};
    MarketSimulator sim(cfg);
    HeuristicStrategy strategy;
    NullLogger logger;
    mme::MarketMakerT<HeuristicStrategy, NullLogger> mm(
        sim.instrument_meta(), RiskConfig{}, &strategy, &logger);
    double lag_sum_ns = 0.0;
    int fills = 0;
    for (int i = 0; i < 50'000; ++i) {
        const auto md = sim.generate_event();
        for (const auto& f : md.mm_fills) {
            if (i < 25'000) continue;  // late half: after spikes have had time to pile up
            lag_sum_ns += static_cast<double>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(f.timestamp - md.timestamp).count());
            ++fills;
        }
        mm.on_market_data(md, sim);
    }
    ASSERT_GT(fills, 0);
    EXPECT_LT(lag_sum_ns / fills, 60'000.0) << "mean feed lag at fill time, ns";
}

TEST(LatencyMonotonicity, RandomMatchingLatencyKeepsFillReportsInOrder) {
    // Execution reports share one ordered session: under random matching
    // latency a later fill must never be reported before an earlier one.
    int fills = 0;
    for (std::uint32_t lseed = 1; lseed <= 3; ++lseed) {
        SimulationConfig cfg;
        cfg.quiet = true;
        cfg.iterations = 50'000;
        cfg.latency_seed = lseed;
        cfg.matching_latency = {mme::LatencyDistribution::Exponential, 1'000'000, 0};
        MarketSimulator sim(cfg);
        HeuristicStrategy strategy;
        NullLogger logger;
        mme::MarketMakerT<HeuristicStrategy, NullLogger> mm(
            sim.instrument_meta(), RiskConfig{}, &strategy, &logger);
        std::chrono::system_clock::time_point prev{};
        for (int i = 0; i < cfg.iterations; ++i) {
            const auto md = sim.generate_event();
            for (const auto& f : md.mm_fills) {
                ASSERT_GE(f.timestamp, prev) << "latency_seed " << lseed << " step " << i;
                prev = f.timestamp;
                ++fills;
            }
            mm.on_market_data(md, sim);
        }
    }
    EXPECT_GT(fills, 0);
}

TEST(LatencyMonotonicity, SettleBooksFillsStillInFlightAtRunEnd) {
    // Our bid at ref+1 with ask level 0 empty is filled by crossing adds.
    // Stop at the first execution: its 1 ms report is still in flight, so
    // only settle() can put it in the final position.
    SimulationConfig cfg;
    cfg.quiet = true;
    cfg.hlr.initial_queue = {{0, 30, 40, 40, 40}};
    cfg.matching_latency = {mme::LatencyDistribution::Constant, 1'000'000, 0};
    MarketSimulator sim(cfg);
    HeuristicStrategy strategy;
    NullLogger logger;
    mme::MarketMakerT<HeuristicStrategy, NullLogger> mm(
        sim.instrument_meta(), RiskConfig{}, &strategy, &logger);
    const Ticks ref = Instrument(cfg.tick_size).to_ticks(cfg.initial_price);
    constexpr uint64_t kId = (1ULL << 48) | 1;
    constexpr int kQty = 100;
    ASSERT_EQ(sim.submit_order(Order(kId, Side::BUY, ref + 1, kQty, {}), OrderType::POST_ONLY),
              OrderStatus::ACKNOWLEDGED);

    const auto& eng = sim.get_matching_engine();
    bool landed = false;
    int executed = 0;
    for (int i = 0; i < 50'000 && executed == 0; ++i) {
        ASSERT_TRUE(sim.generate_event().mm_fills.empty());
        landed = landed || eng.contains(kId);
        if (landed) executed = kQty - std::max(0, eng.leaves_qty_of(kId));
    }
    ASSERT_GT(executed, 0);

    mm.settle(sim);
    EXPECT_EQ(mm.get_inventory(), executed);
    EXPECT_TRUE(sim.settle_fills().empty());
}

TEST(LatencyMonotonicity, DelayedFillReportsCannotBreachThePositionLimit) {
    // Seed 42, 100 µs fill reports, 10-share limit. Sizing from reported
    // inventory alone reached -18 shares (Legacy) and -11 (QueueReactive):
    // a quote filled in flight was replaced at full size.
    for (const auto lob : {LobModel::Legacy, LobModel::QueueReactive}) {
        SimulationConfig cfg;
        cfg.quiet = true;
        cfg.lob_model = lob;
        cfg.matching_latency = {mme::LatencyDistribution::Constant, 100'000, 0};
        RiskConfig risk;
        risk.max_net_position = 10;
        MarketSimulator sim(cfg);
        HeuristicStrategy strategy;
        NullLogger logger;
        mme::MarketMakerT<HeuristicStrategy, NullLogger> mm(
            sim.instrument_meta(), risk, &strategy, &logger);
        const int events = lob == LobModel::Legacy ? 20'000 : 120'000;
        for (int i = 0; i < events; ++i) {
            mm.on_market_data(sim.generate_event(), sim);
            ASSERT_LE(std::abs(mm.get_inventory()), risk.max_net_position)
                << (lob == LobModel::Legacy ? "Legacy" : "QueueReactive") << " event " << i;
        }
        mm.settle(sim);
        EXPECT_LE(std::abs(mm.get_inventory()), risk.max_net_position);
        EXPECT_GT(mm.get_total_fills(), 0);
    }
}

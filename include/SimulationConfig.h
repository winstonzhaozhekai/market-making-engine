#ifndef SIMULATION_CONFIG_H
#define SIMULATION_CONFIG_H

#include <cmath>
#include <cstdint>
#include <string>

#include "Instrument.h"
#include "LatencyConfig.h"
#include "QueueReactiveLob.h"

enum class SimulationMode {
    Simulate,
    Replay,
    // M10: drive the matching engine off a Nasdaq TotalView-ITCH 5.0 binary
    // tape. The tape is the source of synthetic resting orders; MM injects
    // via the same `MarketSimulator::submit_order` path the other modes use,
    // and the matching engine's price-time-priority FIFO arbitrates queue
    // position between MM and ITCH-resting orders. Requires
    // `itch_log_path` + `itch_symbol`; latency is required to be zero for
    // v1 (the M8 fixed 1 µs production-step does not align with ITCH's
    // non-uniform timestamp deltas; latency overlay is deferred).
    ItchReplay
};

// M9: which order-book simulation model is active.
//   Legacy        — the pre-M9 "5 levels glued to mid" decoration generator
//                   with random walks on per-level qty + a 20%-per-step IOC
//                   aggressor. Source-of-truth: MarketSimulator::bid_levels_
//                   / ask_levels_. M5/M6/M7/M8 binary-log byte-equality
//                   contracts assume Legacy.
//   QueueReactive — Huang/Lehalle/Rosenbaum queue-reactive LOB
//                   (`include/QueueReactiveLob.h`). All synthetic orders
//                   rest in the matching engine; aggressor flow comes from
//                   HLR market-order events; MD events derive their level
//                   arrays from engine state (M9/3).
enum class LobModel : std::uint8_t {
    Legacy,
    QueueReactive,
};

struct SimulationConfig {
    std::string instrument = "XYZ";
    double tick_size = 0.01;
    double initial_price = 100.0;
    double spread = 0.1;
    double volatility = 0.5;

    // Per-stage latency (M8). All three default to Zero — the byte-equality
    // fast path that reproduces the pre-M8 deterministic-replay behavior.
    // `latency_seed` is independent from `seed` so a backtest can sweep
    // latency while holding the underlying market path fixed (and vice
    // versa) — essential for the fill-rate-vs-latency monotonicity check.
    mme::StageLatencyConfig feed_latency{};
    mme::StageLatencyConfig ack_latency{};
    mme::StageLatencyConfig matching_latency{};
    std::uint32_t latency_seed = 0xC0FFEEu;

    // M9: synthetic-LOB model selection. `QueueReactive` is the
    // canonical post-M9 mode — HLR-driven synthetic orders rest in the
    // matching engine, aggressor flow comes from theta-driven market-
    // order events, and MD level arrays are derived from engine state
    // (`include/QueueReactiveLob.h`). `Legacy` keeps the pre-M9
    // "5 levels glued to mid" decoration generator + 20%-per-step IOC
    // aggressor for tests written against that path (M5/M6/M7/M8
    // regression tests pin to it explicitly so their byte-equality and
    // monotone-decline contracts hold). `lob_seed` is an independent
    // determinism axis from `seed` (Legacy brownian) and `latency_seed`,
    // so backtest sweeps can hold the LOB path fixed while varying the
    // latency model and vice versa.
    LobModel       lob_model = LobModel::QueueReactive;
    mme::HLRConfig hlr{};
    std::uint32_t  lob_seed = 42;

    int iterations = 50'000;
    std::uint32_t seed = 42;
    std::string event_log_path;
    std::string replay_log_path;

    // M10 ITCH replay: path to a Nasdaq TotalView-ITCH 5.0 binary tape
    // (length-prefixed message stream) plus the 8-char ASCII symbol to
    // filter on (e.g. "AAPL    "). Ignored unless `mode ==
    // SimulationMode::ItchReplay`.
    std::string    itch_log_path;
    std::string    itch_symbol;

    SimulationMode mode = SimulationMode::Simulate;
    bool quiet = false;

    bool all_latencies_zero() const noexcept {
        return feed_latency.is_zero()
            && ack_latency.is_zero()
            && matching_latency.is_zero();
    }
};

// Returns empty string when valid, or a short human-readable error message.
inline std::string validate_simulation_config(const SimulationConfig& cfg) {
    auto check_stage = [](const char* name, const mme::StageLatencyConfig& s) -> std::string {
        if (s.mean_ns < 0) return std::string(name) + " latency mean_ns must be >= 0";
        if (s.stddev_ns < 0) return std::string(name) + " latency stddev_ns must be >= 0";
        if (s.mean_ns > mme::kMaxStageLatencyNs || s.stddev_ns > mme::kMaxStageLatencyNs) {
            return std::string(name) + " latency mean_ns and stddev_ns must be <= " +
                   std::to_string(mme::kMaxStageLatencyNs) + " (100 ms)";
        }
        if ((s.kind == mme::LatencyDistribution::Exponential ||
             s.kind == mme::LatencyDistribution::LogNormal) && s.mean_ns <= 0) {
            return std::string(name) + " latency distribution requires mean_ns > 0";
        }
        return {};
    };
    if (auto e = check_stage("feed", cfg.feed_latency); !e.empty()) return e;
    if (auto e = check_stage("ack", cfg.ack_latency); !e.empty()) return e;
    if (auto e = check_stage("matching", cfg.matching_latency); !e.empty()) return e;
    // Replay never runs the latency scheduler, so delayed orders would never land.
    if (cfg.mode == SimulationMode::Replay && !cfg.all_latencies_zero()) {
        return "latency settings are not supported in replay mode";
    }

    if (!std::isfinite(cfg.tick_size) || !(cfg.tick_size > 0.0)) {
        return "tick_size must be finite and > 0";
    }
    if (cfg.mode == SimulationMode::Simulate) {
        if (!std::isfinite(cfg.initial_price) || !(cfg.initial_price > 0.0)) {
            return "initial_price must be finite and > 0";
        }
        if (cfg.lob_model == LobModel::QueueReactive) {
            // Initialization indexes fixed arrays by level and divides by the sizes.
            const auto& h = cfg.hlr;
            if (h.num_levels < 1 || h.num_levels > mme::HLRConfig::kMaxLevels) {
                return "QueueReactive num_levels must be in 1.." +
                       std::to_string(mme::HLRConfig::kMaxLevels);
            }
            if (h.mean_limit_size <= 0 || h.mean_market_size <= 0) {
                return "QueueReactive order sizes must be > 0";
            }
            const auto rate_ok = [](double r) { return std::isfinite(r) && r >= 0.0; };
            if (!rate_ok(h.mu_per_unit_per_ns) || !rate_ok(h.theta_per_ns)) {
                return "QueueReactive rates must be finite and >= 0";
            }
            for (int i = 0; i < h.num_levels; ++i) {
                if (!rate_ok(h.lambda_per_ns[i])) return "QueueReactive rates must be finite and >= 0";
                if (h.initial_queue[i] < 0) return "QueueReactive initial_queue must be >= 0";
            }
            const Instrument ins(cfg.tick_size);
            if (ins.to_ticks(cfg.initial_price) <= cfg.hlr.num_levels) {
                return "initial_price in ticks must exceed QueueReactive num_levels";
            }
        } else {
            if (!std::isfinite(cfg.spread) || !(cfg.spread > 0.0)) {
                return "spread must be finite and > 0";
            }
            if (!std::isfinite(cfg.volatility) || cfg.volatility < 0.0) {
                return "volatility must be finite and >= 0";
            }
        }
    }
    return {};
}

#endif // SIMULATION_CONFIG_H

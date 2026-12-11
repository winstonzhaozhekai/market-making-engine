#include "AvellanedaStoikovStrategy.h"
#include "../include/Instrument.h"
#include <cmath>
#include <algorithm>

AvellanedaStoikovStrategy::AvellanedaStoikovStrategy(const AvellanedaStoikovConfig& cfg)
    : config_(cfg),
      gk_log_term_((2.0 / cfg.gamma) * std::log(1.0 + cfg.gamma / cfg.kappa)),
      vol_estimator_(cfg.vol_window),
      ofi_estimator_(cfg.ofi_window) {}

QuoteDecision AvellanedaStoikovStrategy::compute_quotes(const StrategySnapshot& snap) {
    // Sample the close of every elapsed second of market time, so returns are
    // per second whatever the event rate. Seconds with no events repeat the
    // close (a zero move); past window+1 repeats the window is all zeros anyway.
    const std::int64_t sec = std::chrono::duration_cast<std::chrono::seconds>(
        snap.timestamp.time_since_epoch()).count();
    if (last_mid_ > 0.0 && sec > vol_second_) {
        const std::int64_t closes = std::min<std::int64_t>(
            sec - vol_second_, static_cast<std::int64_t>(config_.vol_window) + 1);
        for (std::int64_t i = 0; i < closes; ++i) vol_estimator_.on_mid(last_mid_);
    }
    vol_second_ = std::max(vol_second_, sec);
    last_mid_ = snap.mid_price;
    ofi_estimator_.on_trades(snap.trades);

    double sigma = vol_estimator_.sigma() * snap.mid_price;  // relative -> $/sqrt(s)
    double ofi = ofi_estimator_.normalized_ofi();
    double q = static_cast<double>(snap.position);
    double q_max = static_cast<double>(snap.max_position);
    double gamma = config_.gamma;
    double T = config_.T;

    double sigma2 = sigma * sigma;
    double reservation = snap.mid_price - q * gamma * sigma2 * T;

    double optimal_spread = gamma * sigma2 * T + gk_log_term_;

    optimal_spread *= (1.0 + config_.ofi_spread_factor * std::abs(ofi));

    double min_spread = config_.min_spread_bps * snap.mid_price / 10000.0;
    double max_spread = config_.max_spread_bps * snap.mid_price / 10000.0;
    optimal_spread = std::max(min_spread, std::min(optimal_spread, max_spread));

    double bid_dollars = reservation - optimal_spread / 2.0;
    double ask_dollars = reservation + optimal_spread / 2.0;

    if (std::abs(ofi) > config_.toxic_ofi_threshold && config_.pull_on_toxic) {
        QuoteDecision decision;
        decision.should_quote = false;
        return decision;
    }

    double inv_ratio = (q_max > 0.0) ? q / q_max : 0.0;
    inv_ratio = std::max(-1.0, std::min(1.0, inv_ratio));

    double bid_size_d = config_.base_size * (1.0 - inv_ratio * config_.size_inventory_scale);
    double ask_size_d = config_.base_size * (1.0 + inv_ratio * config_.size_inventory_scale);

    int bid_size = std::max(1, static_cast<int>(bid_size_d));
    int ask_size = std::max(1, static_cast<int>(ask_size_d));

    Instrument ins(snap.tick_size);
    QuoteDecision decision;
    decision.bid_price = ins.to_bid_ticks(bid_dollars);
    decision.ask_price = ins.to_ask_ticks(ask_dollars);
    decision.bid_size = bid_size;
    decision.ask_size = ask_size;
    decision.should_quote = true;
    return decision;
}

const char* AvellanedaStoikovStrategy::name() const {
    return "avellaneda-stoikov";
}

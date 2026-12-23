#ifndef HEURISTIC_STRATEGY_H
#define HEURISTIC_STRATEGY_H

#include "Strategy.h"
#include <algorithm>
#include <cmath>
#include <limits>

class HeuristicStrategy final : public Strategy {
public:
    QuoteDecision compute_quotes(const StrategySnapshot& snap) override {
        const double base_spread = 0.02;
        const double skew_factor = 0.001;
        const double max_skew = 0.01;
        const int base_size = 5;
        const double size_factor = 0.1;

        double inv_skew = -snap.position * skew_factor;
        inv_skew = std::max(-max_skew, std::min(max_skew, inv_skew));

        double bid_dollars = snap.mid_price - base_spread / 2.0 + inv_skew;
        double ask_dollars = snap.mid_price + base_spread / 2.0 + inv_skew;

        Instrument ins(snap.tick_size);
        Ticks bid_price = ins.to_bid_ticks(bid_dollars);
        Ticks ask_price = ins.to_ask_ticks(ask_dollars);

        // Aggregate depth can exceed the range of an individual order.
        const auto quote_size = [&](const auto& levels, double inv_factor) {
            const auto depth = levels.empty() ? 0 : levels.front().size;
            const double size = base_size * (1.0 + depth * size_factor) * inv_factor;
            return static_cast<int>(std::clamp(size, 1.0, static_cast<double>(std::numeric_limits<int>::max())));
        };
        // Shrink only the side that adds exposure: bids when long, asks when short.
        const double max_pos = static_cast<double>(snap.max_position);
        double bid_inv_factor = 1.0 - std::max(0, snap.position) / max_pos;
        bid_inv_factor = std::max(0.1, bid_inv_factor);
        double ask_inv_factor = 1.0 - std::max(0, -snap.position) / max_pos;
        ask_inv_factor = std::max(0.1, ask_inv_factor);

        QuoteDecision decision;
        decision.bid_price = bid_price;
        decision.ask_price = ask_price;
        decision.bid_size = quote_size(snap.bid_levels, bid_inv_factor);
        decision.ask_size = quote_size(snap.ask_levels, ask_inv_factor);
        decision.should_quote = true;
        return decision;
    }

    const char* name() const override { return "heuristic"; }
};

#endif // HEURISTIC_STRATEGY_H

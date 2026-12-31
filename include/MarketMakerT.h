#ifndef MARKET_MAKER_T_H
#define MARKET_MAKER_T_H

// Templated market-maker engine. StrategyT and LoggerT are non-owning
// pointers passed in by the caller; instantiating on concrete final types
// (e.g. MarketMakerT<HeuristicStrategy, NullLogger>) lets the compiler
// devirtualize compute_quotes / on_fill / on_sequence_gap / on_empty_book /
// on_amend_rejected — no callq * on the on_market_data hot path.
//
// The non-template MarketMaker wrapper instantiates this as
// MarketMakerT<Strategy, Logger> over the abstract bases, preserving the
// virtual escape hatch used by WsSession runtime strategy selection.
//
// All hot-path logic (apply_quote, update_quotes, on_fill, etc.) lives
// here; MarketMaker.cpp now contains only forwarding wrappers.

#include "../MarketDataEvent.h"
#include "../MarketSimulator.h"
#include "../Order.h"
#include "Accounting.h"
#include "Instrument.h"
#include "Logger.h"
#include "RiskManager.h"
#include "Strategy.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <limits>
#include <optional>
#include <vector>

namespace mme {

inline const char* risk_state_str(RiskState s) {
    switch (s) {
        case RiskState::Normal:     return "Normal";
        case RiskState::Warning:    return "Warning";
        case RiskState::Breached:   return "Breached";
        case RiskState::KillSwitch: return "KillSwitch";
    }
    return "Unknown";
}

template <class StrategyT, class LoggerT>
class MarketMakerT {
public:
    // Non-owning. Caller must keep *strategy and *logger alive for the
    // lifetime of this MarketMakerT.
    MarketMakerT(Instrument instrument, const RiskConfig& cfg,
                 StrategyT* strategy, LoggerT* logger, double maker_rebate_per_share = 0.0)
        : instrument_(instrument),
          maker_rebate_per_share_(maker_rebate_per_share),
          accounting_(instrument, kInitialCapital, FeeSchedule{maker_rebate_per_share, 0.0, 0.0}),
          risk_manager_(instrument, cfg),
          strategy_(strategy),
          logger_(logger) {
        ex_bids_.reserve(8);
        ex_asks_.reserve(8);
    }

    void on_market_data(const MarketDataEvent& md, MarketSimulator& simulator) {
        if (last_processed_sequence_ == 0) {
            simulator.bind_strategy(strategy_->name(), maker_rebate_per_share_);
        } else if (md.sequence_number <= last_processed_sequence_) {
            // A redelivered or out-of-order update: its fills are already booked.
            logger_->on_sequence_gap(md.sequence_number - last_processed_sequence_ - 1);
            return;
        } else if (md.sequence_number != last_processed_sequence_ + 1) {
            logger_->on_sequence_gap(md.sequence_number - last_processed_sequence_ - 1);
        }
        last_processed_sequence_ = md.sequence_number;

        // A fill can exhaust the last level or arrive after the quote was cancelled.
        for (const auto& fill : md.mm_fills) {
            on_fill(fill);
        }

        for (const uint64_t id : md.inactive_order_ids) {
            for (auto& slot : active_orders_) {
                if (slot && slot->order_id == id) slot.reset();
            }
        }

        strip_own(md.bid_levels, Side::BUY, ex_bids_);
        strip_own(md.ask_levels, Side::SELL, ex_asks_);
        two_sided_ = !ex_bids_.empty() && !ex_asks_.empty();

        if (!two_sided_) {
            cancel_all_orders(simulator, md.timestamp);
            if (has_last_event_) {
                const double mark = get_mark_price();
                if (!md.mm_fills.empty()) {
                    accounting_.mark_to_market(mark);
                }
                risk_manager_.evaluate(accounting_, md, mark, 0, 0, /*include_spread=*/false);
            }
            logger_->on_empty_book();
            return;
        }

        last_bid_price_ = ex_bids_.front().price;
        last_ask_price_ = ex_asks_.front().price;
        has_last_event_ = true;
        double mid_dollars = get_mark_price();
        accounting_.mark_to_market(mid_dollars);

        if (last_bid_price_ >= last_ask_price_) {
            // Pull quotes during a transient locked/crossed external book
            // without triggering a 5 s spread-breach cooldown.
            cancel_all_orders(simulator, md.timestamp);
            risk_manager_.evaluate(accounting_, md, mid_dollars,
                                   last_bid_price_, last_ask_price_, /*include_spread=*/false);
            return;
        }

        risk_manager_.evaluate(accounting_, md, mid_dollars, last_bid_price_, last_ask_price_);
        if (!risk_manager_.is_quoting_allowed()) {
            if (risk_manager_.reduce_only() && accounting_.position() != 0) {
                update_quotes(md, simulator, /*reduce_only=*/true);
                return;
            }
            cancel_all_orders(simulator, md.timestamp);
            return;
        }

        update_quotes(md, simulator, /*reduce_only=*/false);
    }

    // End of run: book executions whose reports are still in flight, so the
    // final position and PnL include everything that traded before the stop.
    void settle(MarketSimulator& simulator) {
        const auto fills = simulator.settle_fills();
        for (const auto& fill : fills) on_fill(fill);
        // A final cancel or reject may still be in transit. Only landed orders can remain live.
        for (auto& slot : active_orders_) {
            if (slot && !simulator.get_matching_engine().contains(slot->order_id)) slot.reset();
        }
        if (!fills.empty() && has_last_event_) {
            const double mark = get_mark_price();
            accounting_.mark_to_market(mark);
            risk_manager_.revalue_after_fills(accounting_, mark,
                                             two_sided_ ? last_bid_price_ : 0,
                                             two_sided_ ? last_ask_price_ : 0);
        }
        stop_if_flat();
    }

    void report() {
        if (!has_last_event_) {
            std::cout << "No market data events logged. Report cannot be generated." << std::endl;
            return;
        }

        double mark = instrument_.to_price(last_bid_price_ + last_ask_price_) / 2.0;
        accounting_.mark_to_market(mark);

        const double skew_factor = 0.001;
        const double max_skew = 0.01;
        double skew = -accounting_.position() * skew_factor;
        skew = std::max(-max_skew, std::min(max_skew, skew));

        std::cout << std::fixed << std::setprecision(2);
        std::cout << "=== MARKET MAKER REPORT ===" << std::endl;
        std::cout << "Position: " << accounting_.position() << " shares" << std::endl;
        std::cout << "Cash: $" << accounting_.cash() << std::endl;
        std::cout << "Mark Price: $" << mark << std::endl;
        std::cout << "Avg Entry Price: $" << accounting_.avg_entry_price() << std::endl;
        std::cout << "Realized PnL: $" << accounting_.realized_pnl() << std::endl;
        std::cout << "Unrealized PnL: $" << accounting_.unrealized_pnl() << std::endl;
        std::cout << "Gross PnL: $" << accounting_.total_pnl() << std::endl;
        std::cout << "Fees: $" << accounting_.total_fees() << std::endl;
        std::cout << "Rebates: $" << accounting_.total_rebates() << std::endl;
        std::cout << "Net PnL: $" << accounting_.net_pnl() << std::endl;
        std::cout << "Gross Exposure: $" << accounting_.gross_exposure(mark) << std::endl;
        std::cout << "Net Exposure: $" << accounting_.net_exposure(mark) << std::endl;
        std::cout << "Risk State: " << risk_state_str(risk_manager_.current_state()) << std::endl;
        std::cout << "Drawdown: $" << risk_manager_.current_drawdown() << std::endl;
        std::cout << "High Water Mark: $" << risk_manager_.high_water_mark() << std::endl;
        std::cout << "Total Fills: " << total_fills_ << std::endl;
        int active_count = (active_orders_[0] ? 1 : 0) + (active_orders_[1] ? 1 : 0);
        std::cout << "Active Orders: " << active_count << std::endl;
        std::cout << "Strategy: " << strategy_->name() << std::endl;
        std::cout << "Inventory Skew: " << skew << std::endl;
        std::cout << "============================" << std::endl;
    }

    double get_cash() const { return accounting_.cash(); }
    int    get_inventory() const { return accounting_.position(); }
    double get_mark_price() const {
        if (!has_last_event_) return 0.0;
        return instrument_.to_price(last_bid_price_ + last_ask_price_) / 2.0;
    }
    // Mid of the last event's book without our own quotes; NaN if one-sided.
    double ex_self_mid() const {
        return two_sided_ ? get_mark_price() : std::numeric_limits<double>::quiet_NaN();
    }
    double get_unrealized_pnl() const { return accounting_.unrealized_pnl(); }
    double get_realized_pnl()   const { return accounting_.realized_pnl(); }
    double get_total_pnl()      const { return accounting_.net_pnl(); }
    int    get_total_fills()    const { return total_fills_; }
    int64_t get_fill_volume() const { return fill_volume_; }
    int64_t get_partial_fill_volume() const { return partial_fill_volume_; }
    std::size_t quotes_posted() const { return risk_manager_.quotes_posted(); }
    double get_inventory_skew() const {
        const double skew_factor = 0.001;
        const double max_skew = 0.01;
        double skew = -accounting_.position() * skew_factor;
        return std::max(-max_skew, std::min(max_skew, skew));
    }
    double get_fees()             const { return accounting_.total_fees(); }
    double get_rebates()          const { return accounting_.total_rebates(); }
    double get_avg_entry_price()  const { return accounting_.avg_entry_price(); }
    double get_gross_exposure()   const { return accounting_.gross_exposure(get_mark_price()); }
    double get_net_exposure()     const { return accounting_.net_exposure(get_mark_price()); }
    double get_drawdown()         const { return risk_manager_.current_drawdown(); }
    double get_high_water_mark()  const { return risk_manager_.high_water_mark(); }
    const char* get_strategy_name() const { return strategy_ ? strategy_->name() : "unknown"; }
    RiskState get_risk_state()    const { return risk_manager_.current_state(); }
    const std::vector<RiskRuleResult>& get_risk_details() const {
        return risk_manager_.last_results();
    }

private:
    static constexpr std::size_t side_index(Side s) {
        return s == Side::BUY ? 0u : 1u;
    }

    void on_fill(const FillEvent& fill) {
        ++total_fills_;
        fill_volume_ += fill.fill_qty;
        if (fill.leaves_qty > 0) partial_fill_volume_ += fill.fill_qty;

        accounting_.on_fill(fill.side, fill.price, fill.fill_qty, /*is_maker=*/true);

        auto& slot = active_orders_[side_index(fill.side)];
        if (slot && slot->order_id == fill.order_id) {
            // Our leaves are the last total we sent minus fills reported so far;
            // the fill's own leaves can predate a replace still in flight.
            if (fill.leaves_qty == 0) slot.reset();
            else                      slot->leaves_qty -= fill.fill_qty;
        }

        logger_->on_fill(fill, instrument_, accounting_.position(), accounting_.cash(),
                         accounting_.realized_pnl(), accounting_.unrealized_pnl());
    }

    void cancel_side(Side side, MarketSimulator& simulator, std::chrono::system_clock::time_point now) {
        auto& slot = active_orders_[side_index(side)];
        if (!slot || slot->status == OrderStatus::PENDING_CANCEL) return;
        risk_manager_.record_cancel(now);
        // A cancel in flight keeps the order as exposure until its final report.
        if (simulator.cancel_order(slot->order_id)) slot.reset();
        else slot->status = OrderStatus::PENDING_CANCEL;
    }

    void cancel_all_orders(MarketSimulator& simulator, std::chrono::system_clock::time_point now) {
        cancel_side(Side::BUY, simulator, now);
        cancel_side(Side::SELL, simulator, now);
        stop_if_flat();
    }

    void stop_if_flat() {
        if (risk_manager_.max_loss_hit() && accounting_.position() == 0 &&
            !active_orders_[0] && !active_orders_[1]) {
            risk_manager_.engage_kill_switch();
        }
    }

    // Raw market data shows our own resting quotes (QueueReactive, ITCH).
    // Pricing, risk and marking must see external liquidity only. Levels
    // carry their front order id: a level we lead loses our size, and
    // vanishes if we were alone there. Exact for prices at zero latency.
    // shortcut: our size queued behind others still counts toward that
    // level's size, and under feed latency the stale feed can disagree with
    // our live order state; per-order market data would fix both.
    void strip_own(const std::vector<OrderLevel>& levels, Side side,
                   std::vector<OrderLevel>& out) const {
        const auto& own = active_orders_[side_index(side)];
        out.clear();
        for (const auto& level : levels) {
            const auto size = (own && level.order_id == own->order_id)
                ? level.size - std::max(0, own->leaves_qty)
                : level.size;
            if (size <= 0) continue;
            out.push_back(level);
            out.back().size = size;
        }
    }

    void update_quotes(const MarketDataEvent& md, MarketSimulator& simulator, bool reduce_only) {
        Ticks best_bid = ex_bids_.front().price;
        Ticks best_ask = ex_asks_.front().price;
        double mid_dollars = instrument_.to_price(best_bid + best_ask) / 2.0;

        StrategySnapshot snap;
        snap.best_bid = best_bid;
        snap.best_ask = best_ask;
        snap.mid_price = mid_dollars;
        snap.bid_levels = ex_bids_;
        snap.ask_levels = ex_asks_;
        snap.trades = md.trades;
        snap.position = accounting_.position();
        snap.max_position = risk_manager_.config().max_net_position;
        snap.tick_size = instrument_.tick_size;
        snap.timestamp = md.timestamp;
        snap.sequence_number = md.sequence_number;

        QuoteDecision decision = strategy_->compute_quotes(snap);

        if (!decision.should_quote) {
            cancel_all_orders(simulator, md.timestamp);
            return;
        }

        const auto& cfg = risk_manager_.config();
        const int pos = accounting_.position();
        // A full fill must keep |position| and notional exposure strictly under
        // their limits: at the limit the risk manager breaches and cancels both
        // sides, blocking the trades that would reduce inventory.
        int max_abs_pos = cfg.max_net_position - 1;
        if (mid_dollars > 0.0 && cfg.max_notional_exposure > 0.0) {
            const double notional_cap = std::ceil(cfg.max_notional_exposure / mid_dollars) - 1.0;
            if (notional_cap < static_cast<double>(max_abs_pos)) {
                max_abs_pos = std::max(0, static_cast<int>(notional_cap));
            }
            while (max_abs_pos > 0 &&
                   static_cast<double>(max_abs_pos) * mid_dollars >= cfg.max_notional_exposure) {
                --max_abs_pos;
            }
        }
        const int bid_size = std::min({decision.bid_size, cfg.max_quote_size,
                                       reduce_only ? -pos : max_abs_pos - pos});
        const int ask_size = std::min({decision.ask_size, cfg.max_quote_size,
                                       reduce_only ? pos : max_abs_pos + pos});
        // Post-only quotes never cross the external touch; reprice one tick
        // back, as exchange post-only repricing does, and keep bid < ask.
        Ticks bid_price = std::min(decision.bid_price, best_ask - 1);
        Ticks ask_price = std::max(decision.ask_price, best_bid + 1);
        if (bid_price >= ask_price) {
            bid_price = std::max<Ticks>(1, std::min((bid_price + ask_price) / 2, best_ask - 1));
            ask_price = std::max(bid_price + 1, best_bid + 1);
        }

        // A size below the minimum pulls that side only. The last shares of a
        // position being reduced may be fewer than that.
        const int min_size = reduce_only ? 1 : cfg.min_quote_size;
        auto quote_side = [&](Side side, Ticks price, int qty) {
            if (qty < min_size) cancel_side(side, simulator, md.timestamp);
            else apply_quote(side, price, qty, simulator, md.timestamp);
        };
        // Move the side that is moving away first, so the other side cannot
        // cross our own resting quote.
        const auto& own_ask = active_orders_[side_index(Side::SELL)];
        if (own_ask && bid_price >= own_ask->price) {
            quote_side(Side::SELL, ask_price, ask_size);
            quote_side(Side::BUY,  bid_price, bid_size);
        } else {
            quote_side(Side::BUY,  bid_price, bid_size);
            quote_side(Side::SELL, ask_price, ask_size);
        }
    }

    void apply_quote(Side side, Ticks price, int qty,
                     MarketSimulator& simulator,
                     std::chrono::system_clock::time_point ts) {
        auto& slot = active_orders_[side_index(side)];
        // One order per side: requote only after the old one's final report.
        if (slot && slot->status == OrderStatus::PENDING_CANCEL) return;

        if (!slot) {
            if (!risk_manager_.has_quote_budget(ts)) return;
            uint64_t id = generate_order_id();
            Order order(id, side, price, qty, ts);
            if (simulator.submit_order(order, OrderType::POST_ONLY) == OrderStatus::ACKNOWLEDGED) {
                order.status = OrderStatus::ACKNOWLEDGED;
                slot = order;
                risk_manager_.record_quote(ts);
            }
            return;
        }

        // Skip same-price size-ups: they cost queue priority and, sent on
        // every depth change, breach the quote-rate limit. Size cuts still go.
        if (slot->price == price && qty >= slot->leaves_qty) {
            return;
        }

        if (!risk_manager_.has_quote_budget(ts)) {
            cancel_side(side, simulator, ts);  // never leave the stale quote resting
            return;
        }
        // The replace carries a new total: shares reported filled count toward it.
        const int total = slot->original_qty - slot->leaves_qty + qty;
        if (simulator.amend_order(slot->order_id, price, total, ts)) {
            slot->price        = price;
            slot->original_qty = total;
            slot->leaves_qty   = qty;
            slot->updated_at = ts;
            risk_manager_.record_quote(ts);
        } else {
            logger_->on_amend_rejected(slot->order_id);
            cancel_side(side, simulator, ts);  // never leave the stale quote resting
        }
    }

    uint64_t generate_order_id() {
        constexpr uint64_t kMmOrderTag = 1ULL << 48;
        return kMmOrderTag | static_cast<uint64_t>(++order_counter_);
    }

    Instrument instrument_;
    std::array<std::optional<Order>, 2> active_orders_{};
    std::vector<OrderLevel> ex_bids_;  // last event's book without our quotes
    std::vector<OrderLevel> ex_asks_;
    Ticks last_bid_price_ = 0;
    Ticks last_ask_price_ = 0;
    bool has_last_event_ = false;
    bool two_sided_ = false;
    double maker_rebate_per_share_;
    Accounting accounting_;
    RiskManager risk_manager_;
    StrategyT* strategy_;
    LoggerT*   logger_;
    int64_t last_processed_sequence_ = 0;
    uint64_t order_counter_ = 0;
    int total_fills_ = 0;
    int64_t fill_volume_ = 0;
    int64_t partial_fill_volume_ = 0;
};

} // namespace mme

#endif // MARKET_MAKER_T_H

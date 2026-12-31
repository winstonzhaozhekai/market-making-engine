#ifndef RISKMANAGER_H
#define RISKMANAGER_H

#include "Accounting.h"
#include "Instrument.h"
#include "RingBuffer.h"
#include "../MarketDataEvent.h"
#include <vector>
#include <chrono>

enum class RiskState { Normal, Warning, Breached, KillSwitch };

enum class RiskRuleId {
    MaxNetPosition,
    MaxNotionalExposure,
    MaxDrawdown,
    MaxQuoteRate,
    MaxCancelRate,
    StaleMarketData,
    MaxQuoteSpread
};

struct RiskRuleResult {
    RiskRuleId rule_id;
    RiskState level;
    double current_value;
    double limit_value;
    const char* tag;  // static label instead of dynamic string
};

struct RiskConfig {
    int max_net_position = 1000;
    double max_notional_exposure = 500000.0;
    double max_drawdown = 10000.0;
    double max_quotes_per_second = 10000.0;
    double max_cancels_per_second = 10000.0;
    double rate_window_seconds = 1.0;
    // Judged when the next update arrives, so quotes stay live during the gap itself.
    double max_stale_data_ms = 5000.0;
    double warning_threshold_pct = 0.80;
    double cooldown_seconds = 5.0;
    double max_quote_spread = 0.5;
    int min_quote_size = 1;
    int max_quote_size = 100;
};

class RiskManager {
public:
    explicit RiskManager(const RiskConfig& cfg = RiskConfig{});
    RiskManager(Instrument instrument, const RiskConfig& cfg);

    RiskState evaluate(const Accounting& acct, const MarketDataEvent& md, double mark_price);
    // Judges the quote-spread rule on the given top of book instead of md's
    // (MarketMakerT passes the book without its own quotes). Set
    // `include_spread = false` when the external book is one-sided or
    // transiently locked so position/drawdown/rate rules still run.
    RiskState evaluate(const Accounting& acct, const MarketDataEvent& md, double mark_price,
                       Ticks best_bid, Ticks best_ask, bool include_spread = true);
    void revalue_after_fills(const Accounting& acct, double mark_price, Ticks best_bid, Ticks best_ask);

    void engage_kill_switch();
    void reset_kill_switch();

    void record_quote(std::chrono::system_clock::time_point ts);
    // Pre-trade throttle: whether one more quote message stays within the rate limit.
    bool has_quote_budget(std::chrono::system_clock::time_point now);
    std::size_t quotes_posted() const { return quotes_posted_; }
    void record_cancel(std::chrono::system_clock::time_point ts);

    bool is_quoting_allowed() const;
    // Breached only by our own position, notional or loss: quote just the side
    // that shrinks the position. Any other breach pulls both quotes.
    bool reduce_only() const {
        return state_ == RiskState::Breached && inventory_breach_ && !market_breach_;
    }
    // A drawdown breach does not recover: reduce to flat, then engage the kill switch.
    bool max_loss_hit() const { return max_loss_hit_; }
    RiskState current_state() const;
    const std::vector<RiskRuleResult>& last_results() const;
    double current_drawdown() const;
    double high_water_mark() const;
    const RiskConfig& config() const;

private:
    Instrument instrument_;
    RiskConfig config_;
    RiskState state_ = RiskState::Normal;
    std::vector<RiskRuleResult> last_results_;

    double high_water_mark_ = 0.0;
    double drawdown_ = 0.0;

    RingBuffer<std::chrono::system_clock::time_point> quote_timestamps_;
    std::size_t quotes_posted_ = 0;
    RingBuffer<std::chrono::system_clock::time_point> cancel_timestamps_;

    std::chrono::system_clock::time_point breach_timestamp_;
    bool breach_timestamp_set_ = false;
    bool inventory_breach_ = false;  // since the last recovery or reset
    bool market_breach_ = false;     // latest update: another rule, a NaN, or no usable spread
    bool max_loss_hit_ = false;

    std::chrono::system_clock::time_point last_md_timestamp_;
    bool last_md_timestamp_set_ = false;

    RiskState classify(double ratio) const;
    RiskState update_state(bool include_spread);

    RiskRuleResult eval_max_net_position(const Accounting& acct);
    RiskRuleResult eval_max_notional_exposure(const Accounting& acct, double mark_price);
    RiskRuleResult eval_max_drawdown(const Accounting& acct, Ticks best_bid, Ticks best_ask);
    RiskRuleResult eval_max_quote_rate(std::chrono::system_clock::time_point now);
    void expire_quotes(std::chrono::system_clock::time_point now);
    RiskRuleResult eval_max_cancel_rate(std::chrono::system_clock::time_point now);
    RiskRuleResult eval_stale_market_data(std::chrono::system_clock::time_point md_ts);
    RiskRuleResult eval_max_quote_spread(Ticks best_bid, Ticks best_ask);
};

#endif // RISKMANAGER_H

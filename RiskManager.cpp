#include "include/RiskManager.h"
#include <cmath>
#include <algorithm>

RiskManager::RiskManager(const RiskConfig& cfg)
    : RiskManager(Instrument{}, cfg) {}

namespace {
// Size the rate-window rings to hold a full window's worth of events at
// the configured peak rate, with 2x headroom for bursts. The risk
// manager fires Breached well before the buffer fills, so the headroom
// is for safety only — under nominal operation we never approach it.
std::size_t window_capacity(double rate_per_sec, double window_sec) {
    double events = rate_per_sec * window_sec * 2.0;
    return events < 1.0 ? std::size_t{2} : static_cast<std::size_t>(events) + 1;
}
}

RiskManager::RiskManager(Instrument instrument, const RiskConfig& cfg)
    : instrument_(instrument),
      config_(cfg),
      quote_timestamps_(window_capacity(cfg.max_quotes_per_second, cfg.rate_window_seconds)),
      cancel_timestamps_(window_capacity(cfg.max_cancels_per_second, cfg.rate_window_seconds)) {
    last_results_.reserve(7);
}

RiskState RiskManager::classify(double ratio) const {
    if (!(ratio < 1.0)) return RiskState::Breached;  // NaN fails closed
    if (ratio >= config_.warning_threshold_pct) return RiskState::Warning;
    return RiskState::Normal;
}

RiskRuleResult RiskManager::eval_max_net_position(const Accounting& acct) {
    double current = std::abs(static_cast<double>(acct.position()));
    double limit = static_cast<double>(config_.max_net_position);
    double ratio = current / limit;
    RiskState level = classify(ratio);
    return {RiskRuleId::MaxNetPosition, level, current, limit, "net_position"};
}

RiskRuleResult RiskManager::eval_max_notional_exposure(const Accounting& acct, double mark_price) {
    double current = acct.gross_exposure(mark_price);
    double limit = config_.max_notional_exposure;
    double ratio = current / limit;
    RiskState level = classify(ratio);
    return {RiskRuleId::MaxNotionalExposure, level, current, limit, "gross_exposure"};
}

RiskRuleResult RiskManager::eval_max_drawdown(const Accounting& acct, Ticks best_bid, Ticks best_ask) {
    double pnl = acct.net_pnl();

    // The peak never falls, so one absurd quote must not set it. When the spread rule
    // rejects the market, count only the PnL of exiting at its near side (the bid if
    // long, the ask if short). A one-sided, locked or crossed book sets no peak.
    if (best_bid > 0 && best_ask > best_bid) {
        const RiskRuleResult spread = eval_max_quote_spread(best_bid, best_ask);
        const double exit_cost = spread.level == RiskState::Breached
            ? std::abs(acct.position()) * spread.current_value / 2.0 : 0.0;
        high_water_mark_ = std::max(high_water_mark_, pnl - exit_cost);  // a NaN never wins
    }

    drawdown_ = high_water_mark_ - pnl;
    double limit = config_.max_drawdown;
    double ratio = drawdown_ / limit;
    RiskState level = classify(ratio);
    return {RiskRuleId::MaxDrawdown, level, drawdown_, limit, "drawdown"};
}

void RiskManager::expire_quotes(std::chrono::system_clock::time_point now) {
    auto window = std::chrono::duration<double>(config_.rate_window_seconds);
    auto cutoff = now - std::chrono::duration_cast<std::chrono::system_clock::duration>(window);

    while (!quote_timestamps_.empty() && quote_timestamps_.front() < cutoff) {
        quote_timestamps_.pop_front();
    }
}

bool RiskManager::has_quote_budget(std::chrono::system_clock::time_point now) {
    expire_quotes(now);
    return static_cast<double>(quote_timestamps_.size() + 1) <=
           config_.max_quotes_per_second * config_.rate_window_seconds;
}

RiskRuleResult RiskManager::eval_max_quote_rate(std::chrono::system_clock::time_point now) {
    expire_quotes(now);

    double current = static_cast<double>(quote_timestamps_.size()) / config_.rate_window_seconds;
    double limit = config_.max_quotes_per_second;
    double ratio = current / limit;
    RiskState level = classify(ratio);
    // Spending the whole budget is what has_quote_budget allows, so it is not a breach.
    if (level == RiskState::Breached &&
        static_cast<double>(quote_timestamps_.size()) <= limit * config_.rate_window_seconds) {
        level = RiskState::Warning;
    }
    return {RiskRuleId::MaxQuoteRate, level, current, limit, "quote_rate"};
}

RiskRuleResult RiskManager::eval_max_cancel_rate(std::chrono::system_clock::time_point now) {
    auto window = std::chrono::duration<double>(config_.rate_window_seconds);
    auto cutoff = now - std::chrono::duration_cast<std::chrono::system_clock::duration>(window);

    while (!cancel_timestamps_.empty() && cancel_timestamps_.front() < cutoff) {
        cancel_timestamps_.pop_front();
    }

    double current = static_cast<double>(cancel_timestamps_.size()) / config_.rate_window_seconds;
    double limit = config_.max_cancels_per_second;
    double ratio = current / limit;
    RiskState level = classify(ratio);
    return {RiskRuleId::MaxCancelRate, level, current, limit, "cancel_rate"};
}

RiskRuleResult RiskManager::eval_stale_market_data(std::chrono::system_clock::time_point md_ts) {
    if (!last_md_timestamp_set_) {
        last_md_timestamp_ = md_ts;
        last_md_timestamp_set_ = true;
        return {RiskRuleId::StaleMarketData, RiskState::Normal, 0.0, config_.max_stale_data_ms, "first_tick"};
    }

    auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(md_ts - last_md_timestamp_);
    double current_ms = static_cast<double>(gap.count());
    last_md_timestamp_ = md_ts;

    double limit = config_.max_stale_data_ms;
    double ratio = current_ms / limit;
    RiskState level = classify(ratio);
    return {RiskRuleId::StaleMarketData, level, current_ms, limit, "stale_ms"};
}

RiskRuleResult RiskManager::eval_max_quote_spread(Ticks best_bid, Ticks best_ask) {
    Ticks spread_ticks = best_ask - best_bid;
    double spread = static_cast<double>(spread_ticks) * instrument_.tick_size;
    double limit = config_.max_quote_spread;
    if (best_bid <= 0 || best_ask <= 0 || spread_ticks <= 0) {
        return {RiskRuleId::MaxQuoteSpread, RiskState::Breached, spread, limit, "spread"};
    }
    double ratio = spread / limit;
    RiskState level = classify(ratio);
    return {RiskRuleId::MaxQuoteSpread, level, spread, limit, "spread"};
}

RiskState RiskManager::evaluate(const Accounting& acct, const MarketDataEvent& md, double mark_price) {
    return evaluate(acct, md, mark_price, md.best_bid_price, md.best_ask_price, true);
}

RiskState RiskManager::evaluate(const Accounting& acct, const MarketDataEvent& md, double mark_price,
                                Ticks best_bid, Ticks best_ask, bool include_spread) {
    // Rules run even while killed, so a reset judges current results.
    last_results_.clear();
    last_results_.push_back(eval_max_net_position(acct));
    last_results_.push_back(eval_max_notional_exposure(acct, mark_price));
    last_results_.push_back(eval_max_drawdown(acct, best_bid, best_ask));
    last_results_.push_back(eval_max_quote_rate(md.timestamp));
    last_results_.push_back(eval_max_cancel_rate(md.timestamp));
    last_results_.push_back(eval_stale_market_data(md.timestamp));
    if (include_spread) {
        last_results_.push_back(eval_max_quote_spread(best_bid, best_ask));
    }
    return update_state(include_spread);
}

void RiskManager::revalue_after_fills(const Accounting& acct, double mark_price,
                                      Ticks best_bid, Ticks best_ask) {
    // Settlement changes exposure and equity, but the last market gap and spread still apply.
    bool include_spread = false;
    for (auto& rule : last_results_) {
        switch (rule.rule_id) {
            case RiskRuleId::MaxNetPosition:      rule = eval_max_net_position(acct); break;
            case RiskRuleId::MaxNotionalExposure: rule = eval_max_notional_exposure(acct, mark_price); break;
            case RiskRuleId::MaxDrawdown:         rule = eval_max_drawdown(acct, best_bid, best_ask); break;
            case RiskRuleId::MaxQuoteSpread:      include_spread = true; break;
            default: break;
        }
    }
    update_state(include_spread);
}

RiskState RiskManager::update_state(bool include_spread) {
    if (state_ == RiskState::KillSwitch) {
        return state_;
    }

    // Aggregate: worst state across all rules
    RiskState worst = RiskState::Normal;
    bool inventory = false;
    bool drawdown = false;
    market_breach_ = !include_spread;
    for (const auto& r : last_results_) {
        if (static_cast<int>(r.level) > static_cast<int>(worst)) {
            worst = r.level;
        }
        if (r.level != RiskState::Breached) continue;
        const bool ours = r.rule_id == RiskRuleId::MaxNetPosition ||
                          r.rule_id == RiskRuleId::MaxNotionalExposure ||
                          r.rule_id == RiskRuleId::MaxDrawdown;
        if (!ours || std::isnan(r.current_value)) market_breach_ = true;
        else inventory = true;
        drawdown |= r.rule_id == RiskRuleId::MaxDrawdown;
    }
    // One absurd quote can fake a loss, so a loss counts only in a normal market.
    if (inventory && !market_breach_) {
        inventory_breach_ = true;
        max_loss_hit_ |= drawdown;
    }

    // State machine transitions
    switch (state_) {
        case RiskState::Normal:
        case RiskState::Warning:
            if (worst == RiskState::Breached) {
                state_ = RiskState::Breached;
                breach_timestamp_ = last_md_timestamp_;
                breach_timestamp_set_ = true;
            } else {
                state_ = worst; // Normal or Warning
            }
            break;
        case RiskState::Breached: {
            if (worst == RiskState::Breached || !breach_timestamp_set_) {
                breach_timestamp_ = last_md_timestamp_;
                breach_timestamp_set_ = true;
            }
            // Recover once cooldown elapsed AND every rule is Normal, except
            // that position rules may sit in Warning: they only shrink by
            // trading, which a market breach forbids (deadlock otherwise).
            const bool recoverable = std::all_of(
                last_results_.begin(), last_results_.end(), [](const RiskRuleResult& r) {
                    return r.level == RiskState::Normal ||
                           (r.level == RiskState::Warning &&
                            (r.rule_id == RiskRuleId::MaxNetPosition ||
                             r.rule_id == RiskRuleId::MaxNotionalExposure));
                });
            if (recoverable && breach_timestamp_set_ && !max_loss_hit_) {
                auto elapsed = std::chrono::duration<double>(last_md_timestamp_ - breach_timestamp_);
                if (elapsed.count() >= config_.cooldown_seconds) {
                    state_ = worst;
                    inventory_breach_ = false;
                }
                // else stays Breached (cooldown not elapsed)
            }
            break;
        }
        case RiskState::KillSwitch:
            // Only reset_kill_switch() can change this
            break;
    }

    return state_;
}

void RiskManager::engage_kill_switch() {
    state_ = RiskState::KillSwitch;
}

void RiskManager::reset_kill_switch() {
    if (state_ != RiskState::KillSwitch) return;

    // Resetting accepts the loss: drawdown is measured from here, or the
    // same breach would stop us again on the next update.
    if (max_loss_hit_ && !std::isnan(drawdown_)) high_water_mark_ -= drawdown_;
    max_loss_hit_ = false;
    inventory_breach_ = false;

    // Check last results to determine if safe
    RiskState worst = RiskState::Normal;
    for (const auto& r : last_results_) {
        if (static_cast<int>(r.level) > static_cast<int>(worst)) {
            worst = r.level;
        }
    }

    if (worst == RiskState::Normal) {
        state_ = RiskState::Normal;
    } else {
        state_ = RiskState::Breached;
        breach_timestamp_ = last_md_timestamp_;
        breach_timestamp_set_ = last_md_timestamp_set_;
    }
}

void RiskManager::record_quote(std::chrono::system_clock::time_point ts) {
    ++quotes_posted_;
    quote_timestamps_.push_back(ts);
}

void RiskManager::record_cancel(std::chrono::system_clock::time_point ts) {
    cancel_timestamps_.push_back(ts);
}

bool RiskManager::is_quoting_allowed() const {
    return state_ == RiskState::Normal || state_ == RiskState::Warning;
}

RiskState RiskManager::current_state() const {
    return state_;
}

const std::vector<RiskRuleResult>& RiskManager::last_results() const {
    return last_results_;
}

double RiskManager::current_drawdown() const {
    return drawdown_;
}

double RiskManager::high_water_mark() const {
    return high_water_mark_;
}

const RiskConfig& RiskManager::config() const {
    return config_;
}

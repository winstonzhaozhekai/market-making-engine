#include "MarketSimulator.h"
#include "include/ItchParser.h"
#include "include/MdLogReader.h"
#include "include/SpscMdLogger.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <utility>

namespace {
constexpr int64_t kBaseTimestampMs = 1700000000000LL;

constexpr uint64_t kSimOrderTag  = 2ULL << 48;
constexpr uint64_t kTradeIdTag   = 3ULL << 48;
constexpr uint64_t kItchOrderTag = 4ULL << 48;

std::chrono::system_clock::time_point from_millis(int64_t ms) {
    return std::chrono::system_clock::time_point(std::chrono::milliseconds(ms));
}
} // namespace

MarketSimulator::MarketSimulator(const SimulationConfig& cfg)
    : config(cfg),
      instrument_(cfg.tick_size),
      instrument(cfg.instrument),
      mid_price_dollars(cfg.initial_price),
      spread_dollars(cfg.spread),
      volatility(cfg.volatility),
      rng(cfg.seed),
      sequence_number(0),
      simulation_clock(from_millis(kBaseTimestampMs + static_cast<int64_t>(cfg.seed) * 1000)),
      replay_index(0) {

    trades_buf_.reserve(4);
    mm_fills_buf_.reserve(8);

    if (const std::string err = validate_simulation_config(config); !err.empty()) {
        throw std::invalid_argument("Invalid SimulationConfig: " + err);
    }

    if (config.mode == SimulationMode::Replay) {
        if (config.replay_log_path.empty()) {
            throw std::runtime_error("Replay mode requires a replay log path");
        }
        load_binary_event_log(config.replay_log_path);
        if (replay_events.empty()) {
            throw std::runtime_error("Replay log is empty: " + config.replay_log_path);
        }
        return;
    }

    if (config.mode == SimulationMode::ItchReplay) {
        if (!config.all_latencies_zero()) {
            throw std::runtime_error(
                "ItchReplay mode requires all-zero latencies in v1");
        }
        if (config.itch_log_path.empty()) {
            throw std::runtime_error("ItchReplay requires an itch_log_path");
        }
        if (config.itch_symbol.empty()) {
            throw std::runtime_error("ItchReplay requires an itch_symbol");
        }
        init_itch_replay();
        return;
    }

    if (!config.event_log_path.empty()) {
        event_logger_ = std::make_unique<SpscMdLogger>(config.event_log_path);
    }

    // Engage the discrete-event scheduler only when at least one stage has
    // non-zero latency. The all-zero case stays on the direct fast path, so
    // the scheduler cannot perturb the binary-log byte-equality and
    // deterministic-replay invariants.
    if (!config.all_latencies_zero()) {
        latency_.emplace(LatencyState{
            mme::StageSampler(config.feed_latency),
            mme::StageSampler(config.ack_latency),
            mme::StageSampler(config.matching_latency),
            std::mt19937_64(config.latency_seed),
        });
    }

    if (config.lob_model == LobModel::QueueReactive) {
        init_queue_reactive();
    } else {
        initialize_order_book();
    }
}

MarketSimulator::~MarketSimulator() = default;

bool MarketSimulator::close_event_log() {
    auto log = std::move(event_logger_);
    return !log || log->close();
}

void MarketSimulator::initialize_order_book() {
    std::uniform_int_distribution<int> size_dist(1, 10);
    bid_levels_.reserve(5);
    ask_levels_.reserve(5);
    for (int i = 1; i <= 5; ++i) {
        double price_offset = i * spread_dollars / 2.0;
        Ticks bid_t = instrument_.to_ticks(mid_price_dollars - price_offset);
        Ticks ask_t = instrument_.to_ticks(mid_price_dollars + price_offset);
        bid_levels_.emplace_back(bid_t, size_dist(rng), generate_order_id(), current_time());
        ask_levels_.emplace_back(ask_t, size_dist(rng), generate_order_id(), current_time());
    }
}

MarketDataEvent MarketSimulator::generate_event() {
    if (!replay_events.empty()) {
        if (replay_index >= replay_events.size()) {
            throw std::out_of_range("Replay log exhausted");
        }
        const MarketDataEvent& ev = replay_events[replay_index++];
        if (maker_bound_) {
            for (const auto& f : ev.mm_fills) {
                const auto resting = matching_engine.resting_price(f.order_id);
                const int leaves = matching_engine.leaves_qty_of(f.order_id);
                if (!resting || resting->side != f.side || resting->price != f.price ||
                    leaves - f.fill_qty != f.leaves_qty) {
                    throw std::runtime_error(
                        "Replay divergence: recorded fill does not match active maker quote");
                }
                matching_engine.reduce_resting_quantity(f.order_id, f.fill_qty);
            }
            for (const uint64_t id : ev.inactive_order_ids) {
                matching_engine.cancel_order(id);
            }
        }
        return ev;
    }

    auto md = latency_ ? generate_event_with_latency() : produce_raw_md_event();
    if (event_logger_) event_logger_->log_event(md);
    return md;
}

MarketDataEvent MarketSimulator::produce_raw_md_event() {
    trades_buf_.clear();
    mm_fills_buf_.clear();

    std::vector<uint64_t> withdrawn;
    if (itch_) {
        // ITCH replay: drive the matching engine off the next book-
        // affecting message on the tape. Resting flow is ITCH; MM-resting
        // flow (kMmOrderTag) intermingles in the same engine FIFO and
        // can fill when an ITCH execution reaches its queue position.
        step_itch_replay(trades_buf_, mm_fills_buf_, withdrawn);
    } else if (qr_) {
        // QueueReactive path: brownian mid is skipped (price discovery
        // is implicit in HLR market-order-driven inside depletion +
        // refill). All synthetic orders rest in the matching engine, and
        // MD level arrays are derived from engine depth below.
        step_queue_reactive(trades_buf_, mm_fills_buf_);
    } else {
        if (volatility > 0.0) {
            std::normal_distribution<> noise(0.0, volatility);
            mid_price_dollars += noise(rng);
        }
        mid_price_dollars = std::max(mid_price_dollars, 0.01);

        update_order_book();
        simulate_trade_activity(trades_buf_, mm_fills_buf_);
    }

    const auto event_creation_time = (itch_ || qr_) ? simulation_clock : current_time();

    if (qr_ || itch_) {
        // Derive MD level arrays from the matching engine's authoritative
        // book state. Depth 0 is the actual top-of-book, so MM resting
        // inside the {HLR, ITCH} levels surfaces naturally; per-level
        // `size` is the aggregate qty across all orders at that price
        // (synthetic / ITCH makers + MM if it happens to sit at the
        // level); `order_id` reports the time-priority-front maker so
        // consumers that want a representative id can pick it up. We cap
        // depth at the configured HLR level count under QueueReactive to
        // keep MD shape close to the Legacy 5-level convention; under
        // ItchReplay we use the same cap so strategy contracts on
        // num_levels stay stable across modes.
        const std::size_t cap = static_cast<std::size_t>(config.hlr.num_levels);
        bid_levels_.clear();
        ask_levels_.clear();
        const std::size_t n_bid =
            std::min<std::size_t>(matching_engine.num_levels(Side::BUY),  cap);
        const std::size_t n_ask =
            std::min<std::size_t>(matching_engine.num_levels(Side::SELL), cap);
        bid_levels_.reserve(n_bid);
        ask_levels_.reserve(n_ask);
        for (std::size_t d = 0; d < n_bid; ++d) {
            bid_levels_.emplace_back(
                matching_engine.price_at_depth(Side::BUY, d),
                matching_engine.qty_at_depth(Side::BUY, d),
                matching_engine.order_id_at_queue_pos(Side::BUY, d, 0),
                event_creation_time);
        }
        for (std::size_t d = 0; d < n_ask; ++d) {
            ask_levels_.emplace_back(
                matching_engine.price_at_depth(Side::SELL, d),
                matching_engine.qty_at_depth(Side::SELL, d),
                matching_engine.order_id_at_queue_pos(Side::SELL, d, 0),
                event_creation_time);
        }
    }

    std::vector<PartialFillEvent> partial_fills;
    for (const auto& fill : mm_fills_buf_) {
        if (fill.leaves_qty > 0) {
            partial_fills.push_back(PartialFillEvent{
                fill.order_id,
                fill.price,
                fill.fill_qty,
                fill.leaves_qty,
                fill.timestamp
            });
        }
    }

    // MD header: bid_levels_.front() is authoritative for both paths.
    // Legacy populates bid_levels_/ask_levels_ via update_order_book();
    // QueueReactive populates them above from engine depth at depth 0.
    MarketDataEvent event{
        instrument,
        bid_levels_.empty() ? Ticks{0} : bid_levels_.front().price,
        ask_levels_.empty() ? Ticks{0} : ask_levels_.front().price,
        bid_levels_.empty() ? 0 : bid_levels_.front().size,
        ask_levels_.empty() ? 0 : ask_levels_.front().size,
        bid_levels_,
        ask_levels_,
        std::move(trades_buf_),
        std::move(partial_fills),
        std::move(mm_fills_buf_),
        event_creation_time,
        ++sequence_number
    };
    if (itch_) {
        event.exchange_timestamp_ns = itch_->last_timestamp_ns;
        event.inactive_order_ids = std::move(withdrawn);
    }

    trades_buf_.reserve(4);
    mm_fills_buf_.reserve(8);

    return event;
}

// Discrete-event production loop driving the three per-stage delays.
//
// Each pass of the inner loop advances sim_clock_ns by one production step
// (1 µs), lands any pending orders whose ack window has matured, produces a
// fresh raw MD event (which may already have generated fills against now-
// resting MM orders via simulate_trade_activity), then strips and defers
// those fills through the scheduler. The raw MD is parked in feed_queue with a
// per-event feed-latency sample as its deliver_at. The function returns the
// head of feed_queue as soon as its deliver_at has matured, with any
// matched-and-visible fills attached. MM therefore observes:
//   - book state stale by ~feed_latency relative to current sim_clock
//   - orders posted ack_latency-deferred before they can be hit
//   - fills reported ~matching_latency after match time; they skip the feed
//     delay, so a fill can arrive with a book older than the trade itself
MarketDataEvent MarketSimulator::generate_event_with_latency() {
    constexpr std::int64_t kProductionStepNs = 1000;  // 1 µs / event
    auto& L = *latency_;

    while (true) {
        // Deliver a matured head before producing more: otherwise each call
        // produces >= 1 and delivers <= 1, so a backlog from one delay spike
        // never drains and feed lag ratchets to its running maximum.
        if (!L.feed_queue.empty() && L.feed_queue.front().deliver_time_ns <= L.sim_clock_ns) {
            auto pending = std::move(L.feed_queue.front());
            L.feed_queue.pop_front();

            for (auto& fill : L.ready_fills) {
                if (fill.leaves_qty > 0) {
                    pending.md.partial_fills.push_back(PartialFillEvent{
                        fill.order_id,
                        fill.price,
                        fill.fill_qty,
                        fill.leaves_qty,
                        fill.timestamp,
                    });
                }
                pending.md.mm_fills.push_back(std::move(fill));
            }
            L.ready_fills.clear();

            pending.md.inactive_order_ids = std::move(L.ready_rejects);
            L.ready_rejects.clear();
            return std::move(pending.md);
        }

        L.sim_clock_ns += kProductionStepNs;

        drain_latency_scheduler();

        MarketDataEvent raw = produce_raw_md_event();

        // Defer mm_fills via matching latency. Execution reports share one
        // ordered session, so visibility is monotone: a fill never overtakes
        // an earlier one (heap ties pop in submission order).
        if (!raw.mm_fills.empty()) {
            for (auto& f : raw.mm_fills) {
                const std::int64_t visible_at = std::max(
                    L.last_fill_visible_ns, L.sim_clock_ns + L.matching.sample(L.rng));
                L.last_fill_visible_ns = visible_at;
                if (visible_at <= L.sim_clock_ns) {
                    L.ready_fills.push_back(std::move(f));
                } else {
                    std::uint64_t idx;
                    if (!L.free_fill_slots.empty()) {
                        idx = L.free_fill_slots.back();
                        L.free_fill_slots.pop_back();
                        L.fill_slots[idx] = std::move(f);
                    } else {
                        idx = L.fill_slots.size();
                        L.fill_slots.push_back(std::move(f));
                    }
                    L.scheduler.schedule(visible_at, mme::LatencyEventKind::FillReport, idx);
                }
            }
            raw.mm_fills.clear();
            raw.partial_fills.clear();
        }

        // Schedule the raw event for ordered feed delivery (monotone arrival
        // preserves sequence numbers over a FIFO transport).
        const std::int64_t deliver_at =
            std::max(L.last_feed_deliver_ns, L.sim_clock_ns + L.feed.sample(L.rng));
        L.last_feed_deliver_ns = deliver_at;
        L.feed_queue.push_back(PendingFeedEvent{std::move(raw), deliver_at});
    }
}

void MarketSimulator::drain_latency_scheduler() {
    auto& L = *latency_;
    while (!L.scheduler.empty() &&
           L.scheduler.peek_next_time() <= L.sim_clock_ns) {
        const auto ev = L.scheduler.pop_next();
        if (ev.kind == mme::LatencyEventKind::OrderLand) {
            auto& po = L.order_slots[ev.handle];
            if (po.active) {
                const auto id = po.order.order_id;
                po.active = false;
                if (matching_engine.add_order(std::move(po.order), po.type).status ==
                    OrderStatus::REJECTED) {
                    report_order_done(id);
                }
            }
            L.free_order_slots.push_back(ev.handle);
        } else if (ev.kind == mme::LatencyEventKind::FillReport) {
            L.ready_fills.push_back(std::move(L.fill_slots[ev.handle]));
            L.free_fill_slots.push_back(ev.handle);
        } else if (ev.kind == mme::LatencyEventKind::CancelLand) {
            matching_engine.cancel_order(ev.handle);
            report_order_done(ev.handle);  // a too-late cancel is answered too
        } else if (ev.kind == mme::LatencyEventKind::AmendLand) {
            const auto a = L.amend_slots[ev.handle];
            L.free_amend_slots.push_back(ev.handle);
            // A replace that would cross or has no shares left ends the order,
            // as on venues that cancel a post-only order whose replace fails.
            if (!matching_engine.amend_order(a.order_id, a.price, a.total_qty, a.ts)) {
                matching_engine.cancel_order(a.order_id);
                report_order_done(a.order_id);
            }
        } else if (ev.kind == mme::LatencyEventKind::OrderDone) {
            L.ready_rejects.push_back(ev.handle);
        }
    }
}

// Exchange responses share one ordered session with fill reports, so an
// order's final report never overtakes its fills.
void MarketSimulator::report_order_done(uint64_t order_id) {
    auto& L = *latency_;
    const std::int64_t visible_at =
        std::max(L.last_fill_visible_ns, L.sim_clock_ns + L.matching.sample(L.rng));
    L.last_fill_visible_ns = visible_at;
    L.scheduler.schedule(visible_at, mme::LatencyEventKind::OrderDone, order_id);
}

std::vector<FillEvent> MarketSimulator::settle_fills() {
    if (!latency_) return {};
    auto& L = *latency_;
    std::vector<FillEvent> fills = std::move(L.ready_fills);
    L.ready_fills.clear();
    while (!L.scheduler.empty()) {
        const auto ev = L.scheduler.pop_next();
        if (ev.kind == mme::LatencyEventKind::FillReport) {
            fills.push_back(std::move(L.fill_slots[ev.handle]));
            L.free_fill_slots.push_back(ev.handle);
        }
    }
    return fills;
}

void MarketSimulator::simulate_trade_activity(std::vector<Trade>& trades, std::vector<FillEvent>& mm_fills) {
    std::uniform_real_distribution<> prob_dist(0.0, 1.0);
    std::uniform_int_distribution<> size_dist(1, 20);

    if (prob_dist(rng) < 0.2) {
        bool is_buy = prob_dist(rng) < 0.5;
        Side aggressor_side = is_buy ? Side::BUY : Side::SELL;
        auto& levels = is_buy ? ask_levels_ : bid_levels_;

        if (!levels.empty()) {
            int trade_size = size_dist(rng);
            Ticks sim_top_price = levels[0].price;
            Ticks trade_price = sim_top_price;
            bool  route_to_engine = true;

            // Queue-position model (Legacy-only path; QueueReactive
            // never reaches this function — see produce_raw_md_event).
            // When latency is engaged, treat the synthetic LOB at
            // sim_top_price as having unlimited queued size with full
            // time priority over MM at that price. MM is only hit when
            // MM's resting quote is strictly better than the synthetic
            // top. Without this the IOC pass-through sweeps MM at MM's
            // stale price even when MM is behind the displayed market —
            // produces an adverse-selection bump (more fills, worse
            // prices) at small latency that masks the monotone
            // fill-rate-vs-feed-latency signal. The queue-reactive LOB
            // subsumes this with explicit queue modeling, which is why
            // the gate is unreachable under QueueReactive.
            //
            // Zero-latency Legacy routes every aggressor to the engine so the
            // binary-log byte-equality + deterministic-replay invariants
            // survive — the rule applies only when `latency_` is engaged.
            if (latency_) {
                Side mm_side = is_buy ? Side::SELL : Side::BUY;
                if (matching_engine.empty(mm_side)) {
                    route_to_engine = false;
                } else {
                    Ticks mm_best = matching_engine.best_price(mm_side);
                    bool mm_at_inside = is_buy
                        ? (mm_best < sim_top_price)
                        : (mm_best > sim_top_price);
                    if (mm_at_inside) {
                        trade_price = mm_best;
                    } else {
                        route_to_engine = false;
                    }
                }
            }

            uint64_t trade_id = kTradeIdTag | ++trade_counter_;
            auto ts = current_time();

            trades.emplace_back(Trade{
                aggressor_side,
                trade_price,
                trade_size,
                trade_id,
                ts
            });

            if (route_to_engine) {
                // Aggressor flows through the same add_order entry-point
                // as any other order — with IOC semantics, residual is
                // discarded rather than rested (matches the "random
                // market sweep" intent and unifies the engine API around
                // one path).
                Order aggressor(kTradeIdTag | trade_id, aggressor_side,
                                trade_price, trade_size, ts);
                auto fills = matching_engine.add_order(
                    std::move(aggressor), OrderType::IOC, trade_id).fills;
                mm_fills.insert(mm_fills.end(), fills.begin(), fills.end());
            }
        }
    }
}

OrderStatus MarketSimulator::submit_order(const Order& order, OrderType type) {
    // shortcut: a halted symbol rejects quotes instead of queueing them for the reopening cross, upgrade when replay models crosses.
    if (itch_ && itch_->halted()) return OrderStatus::REJECTED;
    if (!latency_) {
        return matching_engine.add_order(order, type).status;
    }
    // Gateway-ack model: tell MM the order was acknowledged immediately,
    // but defer landing in the matching engine by an ack-latency sample
    // scheduled on the min-heap (no FIFO head-of-line blocking across
    // independent orders).
    auto& L = *latency_;
    std::uint64_t idx;
    if (!L.free_order_slots.empty()) {
        idx = L.free_order_slots.back();
        L.free_order_slots.pop_back();
        L.order_slots[idx] = PendingOrder{order, type, true};
    } else {
        idx = L.order_slots.size();
        L.order_slots.push_back(PendingOrder{order, type, true});
    }
    const std::int64_t land_at = L.sim_clock_ns + L.ack.sample(L.rng);
    L.scheduler.schedule(land_at, mme::LatencyEventKind::OrderLand, idx);
    return OrderStatus::ACKNOWLEDGED;
}

bool MarketSimulator::cancel_order(uint64_t order_id) {
    if (!latency_) {
        matching_engine.cancel_order(order_id);
        return true;
    }
    auto& L = *latency_;
    for (auto& po : L.order_slots) {
        if (po.active && po.order.order_id == order_id) {
            po.active = false;  // never left the gateway
            return true;
        }
    }
    L.last_modify_land_ns =
        std::max(L.last_modify_land_ns, L.sim_clock_ns + L.ack.sample(L.rng));
    L.scheduler.schedule(L.last_modify_land_ns, mme::LatencyEventKind::CancelLand, order_id);
    return false;
}

bool MarketSimulator::amend_order(uint64_t order_id, Ticks new_price,
                                  int new_total_qty,
                                  std::chrono::system_clock::time_point ts) {
    if (!latency_) {
        return matching_engine.amend_order(order_id, new_price, new_total_qty, ts);
    }
    auto& L = *latency_;
    // Update the pending order at the gateway without pushing its original
    // scheduled land_time_ns forward, so frequent repricing cannot starve arrival.
    for (auto& po : L.order_slots) {
        if (po.active && po.order.order_id == order_id) {
            po.order.price        = new_price;
            po.order.original_qty = new_total_qty;
            po.order.leaves_qty   = new_total_qty;
            po.order.updated_at   = ts;
            return true;
        }
    }
    std::uint64_t idx;
    if (!L.free_amend_slots.empty()) {
        idx = L.free_amend_slots.back();
        L.free_amend_slots.pop_back();
        L.amend_slots[idx] = PendingAmend{order_id, new_price, new_total_qty, ts};
    } else {
        idx = L.amend_slots.size();
        L.amend_slots.push_back(PendingAmend{order_id, new_price, new_total_qty, ts});
    }
    L.last_modify_land_ns =
        std::max(L.last_modify_land_ns, L.sim_clock_ns + L.ack.sample(L.rng));
    L.scheduler.schedule(L.last_modify_land_ns, mme::LatencyEventKind::AmendLand, idx);
    return true;
}

void MarketSimulator::update_order_book() {
    std::uniform_real_distribution<> noise_dist(-0.001, 0.001);
    std::uniform_int_distribution<> size_change_dist(-2, 2);

    // Re-anchor each level around the (sub-tick) mid in dollars, then snap.
    // Without this, bid/ask levels drift far from mid_price, giving the
    // strategy stale market data and a permanently zero sigma estimate.
    for (std::size_t i = 0; i < bid_levels_.size(); ++i) {
        double base_offset = static_cast<double>(i + 1) * spread_dollars / 2.0;
        bid_levels_[i].price = instrument_.to_ticks(
            mid_price_dollars - base_offset + noise_dist(rng));
        bid_levels_[i].size = std::max<std::int64_t>(1, bid_levels_[i].size + size_change_dist(rng));
    }
    std::sort(bid_levels_.begin(), bid_levels_.end(),
              [](const OrderLevel& a, const OrderLevel& b) { return a.price > b.price; });

    for (std::size_t i = 0; i < ask_levels_.size(); ++i) {
        double base_offset = static_cast<double>(i + 1) * spread_dollars / 2.0;
        ask_levels_[i].price = instrument_.to_ticks(
            mid_price_dollars + base_offset + noise_dist(rng));
        ask_levels_[i].size = std::max<std::int64_t>(1, ask_levels_[i].size + size_change_dist(rng));
    }
    std::sort(ask_levels_.begin(), ask_levels_.end(),
              [](const OrderLevel& a, const OrderLevel& b) { return a.price < b.price; });
}

uint64_t MarketSimulator::generate_order_id() {
    return kSimOrderTag | ++sim_order_counter_;
}

// `simulation_clock` is a deterministic, monotonic synthetic clock — NOT real
// wall-clock time. It starts at an offset derived from `cfg.seed`. How it
// advances depends on the mode:
//   - Legacy: 1 ms per current_time() call, several calls per event, so
//     rate windows and stale-data checks follow call frequency.
//   - Queue-Reactive: 1 us per production step.
//   - Replay and ITCH replay: set from the recorded timestamps.
// Implications:
//   - Same-seed runs produce byte-identical timestamps (replay determinism).
//   - Different seeds produce different absolute timestamps; absolute values
//     are not comparable across seeds.
//   - This type uses `system_clock::time_point` only as a typed monotonic
//     counter. NTP slewing cannot affect it because `system_clock::now()` is
//     never called for these values.
std::chrono::system_clock::time_point MarketSimulator::current_time() {
    simulation_clock += std::chrono::milliseconds(1);
    return simulation_clock;
}

// ---- Queue-reactive LOB wiring ------------------------------------------
//
// Synthetic-order bookkeeping invariant:
//   qr_->bid_side.queue_at(i)  ==  sum of leaves_qty of resting synthetic
//                                  orders at bid_level_ticks(i) in the
//                                  matching engine.
// LimitAdd is a LIMIT order: it trades with any of our quotes it crosses
// and rests the rest at the back of fifo[level]; Cancel pop_back;
// MarketOrder consumes inside qty via an IOC. MM-side fills (kSimOrderTag
// bit clear) propagate to mm_fills. Each step corrects HLR.q by what the
// engine actually rested, cancelled and filled.

Ticks MarketSimulator::bid_level_ticks(int level) const {
    return qr_->ref_ticks - Ticks{static_cast<Ticks>(level + 1)};
}
Ticks MarketSimulator::ask_level_ticks(int level) const {
    return qr_->ref_ticks + Ticks{static_cast<Ticks>(level + 1)};
}
int MarketSimulator::bid_level_of_price(Ticks px) const {
    const Ticks off = qr_->ref_ticks - px;
    const int   lvl = static_cast<int>(off) - 1;
    if (lvl < 0 || lvl >= config.hlr.num_levels) return -1;
    return lvl;
}
int MarketSimulator::ask_level_of_price(Ticks px) const {
    const Ticks off = px - qr_->ref_ticks;
    const int   lvl = static_cast<int>(off) - 1;
    if (lvl < 0 || lvl >= config.hlr.num_levels) return -1;
    return lvl;
}

void MarketSimulator::init_queue_reactive() {
    // Floor-round initial_queue to whole orders of mean_limit_size so the
    // HLR.q ≡ engine-depth invariant holds exactly after seeding. The
    // primitive's `step()` keeps the invariant from drifting because
    // adds/cancels move in unit_size increments and MarketOrder
    // consumption is reconciled in step_queue_reactive() below.
    mme::HLRConfig hlr_cfg = config.hlr;
    const int unit_size = hlr_cfg.mean_limit_size;
    for (int i = 0; i < hlr_cfg.num_levels; ++i) {
        hlr_cfg.initial_queue[i] =
            (hlr_cfg.initial_queue[i] / unit_size) * unit_size;
    }

    qr_.emplace(QueueReactiveState{
        mme::HLRSide(Side::BUY,  hlr_cfg),
        mme::HLRSide(Side::SELL, hlr_cfg),
        std::mt19937_64(config.lob_seed),
        {},
        {},
        {},
        instrument_.to_ticks(mid_price_dollars),
    });

    auto& qr = *qr_;
    qr.event_buf.reserve(16);
    for (int i = 0; i < hlr_cfg.num_levels; ++i) {
        qr.bid_orders[i].clear();
        qr.ask_orders[i].clear();
    }

    for (int level = 0; level < hlr_cfg.num_levels; ++level) {
        const int n_orders = hlr_cfg.initial_queue[level] / unit_size;
        for (int k = 0; k < n_orders; ++k) {
            const auto ts = simulation_clock;
            {
                const uint64_t id = generate_order_id();
                Order o(id, Side::BUY, bid_level_ticks(level), unit_size, ts);
                matching_engine.add_order(std::move(o), OrderType::POST_ONLY);
                qr.bid_orders[level].push_back(id);
            }
            {
                const uint64_t id = generate_order_id();
                Order o(id, Side::SELL, ask_level_ticks(level), unit_size, ts);
                matching_engine.add_order(std::move(o), OrderType::POST_ONLY);
                qr.ask_orders[level].push_back(id);
            }
        }
    }
}

void MarketSimulator::step_queue_reactive(std::vector<Trade>&     trades,
                                          std::vector<FillEvent>& mm_fills) {
    constexpr std::int64_t kStepNs = 1000;  // 1 µs, matches the latency path's production step
    simulation_clock += std::chrono::duration_cast<std::chrono::system_clock::duration>(
        std::chrono::nanoseconds(kStepNs));
    const auto step_ts = simulation_clock;
    auto& qr = *qr_;

    qr.event_buf.clear();
    qr.bid_side.step(kStepNs, qr.rng, qr.event_buf);
    qr.ask_side.step(kStepNs, qr.rng, qr.event_buf);

    // The primitive moved q by what it expected each event to do; the engine
    // decides what rests (our quotes absorb flow, a cancel can find nothing).
    // Collect the difference and apply it once, after all events: applied
    // per event, q's clamp at zero could swallow part of a correction.
    std::array<std::array<int, mme::HLRConfig::kMaxLevels>, 2> fix{};
    for (const auto& ev : qr.event_buf) {
        auto& q_fix = fix[ev.side == Side::BUY ? 0 : 1];
        auto& fifo = (ev.side == Side::BUY) ? qr.bid_orders[ev.level] : qr.ask_orders[ev.level];
        switch (ev.kind) {
        case mme::HLREventKind::LimitAdd: {
            const Ticks px = (ev.side == Side::BUY)
                ? bid_level_ticks(ev.level)
                : ask_level_ticks(ev.level);
            const uint64_t id = generate_order_id();
            Order o(id, ev.side, px, ev.qty, step_ts);
            // A limit order that crosses our quote trades with it, as on an
            // exchange; only our quotes can sit across the reference price.
            const uint64_t trade_id =
                kTradeIdTag | ++trade_counter_;
            const auto result =
                matching_engine.add_order(std::move(o), OrderType::LIMIT, trade_id);
            int filled = 0;
            for (const auto& fill : result.fills) {
                assert((fill.order_id & kSimOrderTag) == 0);
                filled += fill.fill_qty;
                mm_fills.push_back(fill);
            }
            q_fix[ev.level] -= filled;
            if (filled > 0) {
                trades.emplace_back(Trade{
                    ev.side, result.fills.front().price, filled, trade_id, step_ts
                });
            }
            if (filled < ev.qty) fifo.push_back(id);
            break;
        }
        case mme::HLREventKind::Cancel: {
            int cancelled = 0;
            if (!fifo.empty()) {
                cancelled = matching_engine.leaves_qty_of(fifo.back());
                matching_engine.cancel_order(fifo.back());
                fifo.pop_back();
            }
            q_fix[ev.level] += ev.qty - cancelled;
            break;
        }
        case mme::HLREventKind::MarketOrder: {
            // Aggressor is the OPPOSITE side of `ev.side` (a bid-side
            // MarketOrder event depletes resting BUY queue → aggressor
            // SELLs). Submit a marketable IOC; the engine matches by
            // price-time priority and routes any MM-resting fills to
            // `mm_fills` while we settle synthetic-resting fills against
            // the per-level FIFO.
            const Side aggressor = (ev.side == Side::BUY) ? Side::SELL : Side::BUY;
            const Ticks ioc_px = (aggressor == Side::BUY)
                ? ask_level_ticks(config.hlr.num_levels - 1)  // sweep up to deepest ask
                : bid_level_ticks(config.hlr.num_levels - 1); // sweep down to deepest bid

            const uint64_t trade_id =
                kTradeIdTag | ++trade_counter_;
            Order ioc(kTradeIdTag | trade_id, aggressor, ioc_px, ev.qty, step_ts);

            auto result = matching_engine.add_order(
                std::move(ioc), OrderType::IOC, trade_id);

            // The trade event emits at the inside price the IOC hit first.
            // We summarize aggressor-side activity as a single Trade with
            // the cumulative filled qty; the per-maker fills below carry
            // per-leg pricing.
            int total_filled = 0;
            Ticks trade_px = ioc_px;
            bool  first    = true;
            for (const auto& fill : result.fills) {
                total_filled += fill.fill_qty;
                if (first) { trade_px = fill.price; first = false; }
            }
            if (total_filled > 0) {
                trades.emplace_back(Trade{
                    aggressor, trade_px, total_filled, trade_id, step_ts
                });
            }

            // Settle synthetic fills by level (the primitive took ev.qty
            // from level 0); drop fully filled orders; MM fills go out.
            q_fix[0] += ev.qty;
            for (const auto& fill : result.fills) {
                if ((fill.order_id & kSimOrderTag) == 0) {
                    mm_fills.push_back(fill);
                    continue;
                }
                const int level = (fill.side == Side::BUY)
                    ? bid_level_of_price(fill.price)
                    : ask_level_of_price(fill.price);
                if (level >= 0) q_fix[level] -= fill.fill_qty;
                if (level >= 0 && fill.leaves_qty == 0) {
                    auto& filled_fifo = (fill.side == Side::BUY)
                        ? qr.bid_orders[level]
                        : qr.ask_orders[level];
                    const auto it = std::find(filled_fifo.begin(), filled_fifo.end(), fill.order_id);
                    if (it != filled_fifo.end()) filled_fifo.erase(it);
                }
            }
            break;
        }
        }
    }

    for (int side = 0; side < 2; ++side) {
        auto& hlr = side == 0 ? qr.bid_side : qr.ask_side;
        for (int level = 0; level < hlr.num_levels(); ++level) {
            const int d = fix[side][level];
            if (d > 0) hlr.on_external_increment(level, d);
            if (d < 0) hlr.on_external_decrement(level, -d);
        }
    }
}

void MarketSimulator::bind_strategy(const char* strategy_name, double maker_rebate_per_share) {
    const std::string name = strategy_name ? strategy_name : "";
    maker_bound_ = true;
    if (config.mode == SimulationMode::Replay) {
        if (!recorded_strategy_.empty() && recorded_strategy_ != name) {
            throw std::runtime_error(
                "Replay strategy mismatch: log recorded with '" + recorded_strategy_ +
                "', replaying with '" + name + "'");
        }
        // Rebates move the drawdown, which decides when the maker may quote.
        if (!recorded_strategy_.empty() && recorded_maker_rebate_ != maker_rebate_per_share) {
            throw std::runtime_error(
                "Replay rebate mismatch: log recorded with a maker rebate of " +
                std::to_string(recorded_maker_rebate_) + ", replaying with " +
                std::to_string(maker_rebate_per_share));
        }
        return;
    }
    if (event_logger_ && !name.empty()) {
        event_logger_->log_run_meta(name, latency_.has_value(), maker_rebate_per_share);
    }
}

void MarketSimulator::load_binary_event_log(const std::string& path) {
    MdLogReader reader(path);
    while (auto ev = reader.next()) {
        replay_events.push_back(std::move(*ev));
    }
    if (reader.recorded_with_latency()) {
        // shortcut: playback assumes zero latency; replaying delayed order state needs engine-time fills.
        throw std::runtime_error(
            "Replay of a log recorded with latency is not supported: its fills reflect "
            "delayed order state that replay cannot reproduce. Record without latency to replay.");
    }
    recorded_strategy_ = reader.recorded_strategy();
    recorded_maker_rebate_ = reader.recorded_maker_rebate();
    if (!replay_events.empty()) {
        sequence_number = replay_events.back().sequence_number;
        simulation_clock = replay_events.back().timestamp;
    }
}

// ---- ITCH replay wiring -------------------------------------------------
//
// Engine-id discriminator:
//   kMmOrderTag   (1 << 48)  — MM orders submitted via submit_order
//   kSimOrderTag  (2 << 48)  — Legacy / QueueReactive synthetic orders
//   kItchOrderTag (4 << 48)  — ITCH tape replay orders
//
// MM queue position vs ITCH-resting orders falls out of the matching
// engine's FIFO insertion order automatically: whoever called
// add_order() first for a given price level sits earlier in the queue.
//
// Historical executions debit their named tape order. Simulated fills are
// attributed separately according to price/time priority in the shared book.

Ticks MarketSimulator::itch_price_to_ticks(std::uint32_t price_x10000) const {
    if (price_x10000 == 0) return 0;
    // The book reserves zero for an absent price. Positive sub-tick orders
    // on the feed must still be present for later cancels and executions.
    const double units_per_tick = instrument_.tick_size * 10'000.0;
    return std::max<Ticks>(1, std::llround(price_x10000 / units_per_tick));
}

void MarketSimulator::init_itch_replay() {
    // Load the whole tape into memory. Test tapes are tiny; a full Nasdaq
    // trading day is multi-GB and warrants an mmap swap in a follow-on
    // (perf-only) commit. The walker is content-addressed by `cursor` so
    // swapping the backing store is opaque to step_itch_replay.
    std::ifstream in(config.itch_log_path, std::ios::binary);
    if (!in) {
        throw std::runtime_error(
            "ItchReplay: failed to open " + config.itch_log_path);
    }
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    in.seekg(0, std::ios::beg);

    ItchReplayState st{};
    st.tape.resize(static_cast<std::size_t>(size));
    if (size > 0) {
        in.read(reinterpret_cast<char*>(st.tape.data()), size);
        if (!in) {
            throw std::runtime_error(
                "ItchReplay: short read on " + config.itch_log_path);
        }
    }

    // Symbol field on tape is 8-byte ASCII, space-padded.
    {
        const std::string& s = config.itch_symbol;
        if (s.size() > 8) {
            throw std::runtime_error("ItchReplay: symbol >8 chars");
        }
        st.symbol.fill(' ');
        std::memcpy(st.symbol.data(), s.data(), s.size());
    }

    // Pre-scan: walk R (Stock Directory) messages to resolve stock_locate.
    // We do NOT advance the playback cursor — step_itch_replay re-walks
    // R/S/H during normal playback and ignores them.
    std::size_t scan = 0;
    while (scan < st.tape.size() && !st.filter_resolved) {
        mme::itch::TapeFrame frame{};
        std::size_t consumed = 0;
        if (!mme::itch::next_frame(st.tape.data() + scan,
                                   st.tape.size() - scan,
                                   &frame, &consumed)) {
            throw std::runtime_error("ItchReplay: malformed frame at byte " + std::to_string(scan));
        }
        if (frame.type == 'R') {
            const auto m = mme::itch::decode_stock_directory(frame.payload);
            if (std::memcmp(m.stock, st.symbol.data(), 8) == 0) {
                st.stock_locate_filter = m.hdr.stock_locate;
                st.filter_resolved     = true;
            }
        }
        scan += consumed;
    }
    if (!st.filter_resolved) {
        throw std::runtime_error(
            "ItchReplay: symbol not found on tape: " + config.itch_symbol);
    }

    itch_.emplace(std::move(st));
}

void MarketSimulator::step_itch_replay(std::vector<Trade>& trades, std::vector<FillEvent>& mm_fills,
                                       std::vector<uint64_t>& withdrawn) {
    auto& st = *itch_;

    // Walk forward consuming non-matching / metadata messages until we have
    // applied every book message of one exchange timestamp: the strategy must
    // not react between the legs of one sweep.
    bool applied = false;
    while (true) {
        if (st.cursor >= st.tape.size()) {
            if (applied) return;
            throw std::out_of_range("ItchReplay: tape exhausted");
        }
        const std::size_t frame_start = st.cursor;

        mme::itch::TapeFrame frame{};
        std::size_t consumed = 0;
        if (!mme::itch::next_frame(st.tape.data() + st.cursor,
                                   st.tape.size() - st.cursor,
                                   &frame, &consumed)) {
            throw std::runtime_error("ItchReplay: malformed frame at byte " + std::to_string(st.cursor));
        }
        st.cursor += consumed;

        const char type = frame.type;
        if (mme::itch::message_length(type) == 0) continue;

        // Header is at a stable offset for every typed message. Cheap
        // pre-check so we can filter on stock_locate before doing the
        // (still-cheap) full decode.
        const auto hdr = mme::itch::decode_header(frame.payload);

        // S/R don't affect the book; consume and continue silently.
        // (R was processed during init_itch_replay's pre-scan.)
        if (type == 'S' || type == 'R') {
            continue;
        }

        // Filter: only messages for our symbol.
        if (hdr.stock_locate != st.stock_locate_filter) {
            continue;
        }

        const auto exchange_ns = static_cast<std::int64_t>(hdr.timestamp_ns);
        if (applied && exchange_ns != st.last_timestamp_ns) {
            st.cursor = frame_start;  // first message of the next event
            return;
        }
        if (exchange_ns < st.last_timestamp_ns) {
            throw std::runtime_error("ItchReplay: exchange timestamp moved backwards");
        }
        st.last_timestamp_ns = exchange_ns;
        const auto ts = std::chrono::system_clock::time_point{
            std::chrono::duration_cast<std::chrono::system_clock::duration>(
                std::chrono::nanoseconds{exchange_ns})};
        simulation_clock = ts;

        if (type == 'H' || type == 'h') {
            const bool was_halted = st.halted();
            if (type == 'H') {
                st.trading_halted = mme::itch::decode_stock_trading_action(frame.payload).trading_state != 'T';
            } else if (frame.payload[18] == 'Q') {  // market code: Nasdaq
                st.operational_halted = frame.payload[19] == 'H';
            }
            if (!was_halted && st.halted()) {
                // shortcut: quotes are pulled at a halt instead of resting for the reopening cross, upgrade when replay models crosses.
                const auto first = withdrawn.size();
                for (const Side s : {Side::BUY, Side::SELL}) {
                    for (std::size_t d = 0; d < matching_engine.num_levels(s); ++d) {
                        for (std::size_t i = 0; i < matching_engine.orders_at_depth(s, d); ++i) {
                            const auto id = matching_engine.order_id_at_queue_pos(s, d, i);
                            if (!(id & kItchOrderTag)) withdrawn.push_back(id);
                        }
                    }
                }
                for (auto i = first; i < withdrawn.size(); ++i) matching_engine.cancel_order(withdrawn[i]);
            }
            if (was_halted != st.halted()) applied = true;
            continue;
        }

        const auto display = [&](std::uint64_t ref, Side side, std::uint32_t price, std::uint32_t shares) {
            const Ticks px = itch_price_to_ticks(price);
            matching_engine.rest_displayed_order(Order(kItchOrderTag | ref, side, px,
                                                       static_cast<int>(shares), ts),
                                                 mm_fills, withdrawn);
        };
        const double units_per_tick = instrument_.tick_size * 10'000.0;
        // Remembers the direction of the last price change between tape prints.
        const auto note_print = [&](double px_ticks) {
            if (st.last_print_ticks > 0.0 && px_ticks != st.last_print_ticks) {
                st.last_print_move = px_ticks > st.last_print_ticks ? Side::BUY : Side::SELL;
            }
            st.last_print_ticks = px_ticks;
        };
        switch (type) {
        case 'A':
        case 'F': {
            // The attributed add has the same order fields followed by the MPID.
            const auto m = mme::itch::decode_add_order(frame.payload);
            display(m.order_ref, m.side == 'B' ? Side::BUY : Side::SELL, m.price_x10000, m.shares);
            break;
        }
        case 'E': {
            const auto m = mme::itch::decode_order_executed(frame.payload);
            const auto id = kItchOrderTag | m.order_ref;
            const auto resting = matching_engine.resting_price(id);
            if (!resting) continue; // An excerpt can start after the add.
            const auto trade_id = kTradeIdTag | m.match_number;
            const auto aggressor = resting->side == Side::BUY ? Side::SELL : Side::BUY;
            const int qty = static_cast<int>(m.executed_shares);
            matching_engine.replay_execution(id, qty, trade_id, ts, mm_fills);
            trades.push_back({aggressor, resting->price, qty, trade_id, ts});
            note_print(static_cast<double>(resting->price));
            break;
        }
        case 'C': {
            const auto m = mme::itch::decode_order_executed_with_price(frame.payload);
            const auto id = kItchOrderTag | m.order_ref;
            const auto resting = matching_engine.resting_price(id);
            if (!resting) continue;
            const int qty = static_cast<int>(m.executed_shares);
            matching_engine.reduce_resting_quantity(id, qty);
            if (m.printable == 'Y') {
                const auto aggressor = resting->side == Side::BUY ? Side::SELL : Side::BUY;
                trades.push_back({aggressor, itch_price_to_ticks(m.execution_price_x10000),
                                  qty, kTradeIdTag | m.match_number, ts});
                note_print(m.execution_price_x10000 / units_per_tick);
            }
            break;
        }
        case 'X': {
            const auto m = mme::itch::decode_order_cancel(frame.payload);
            const auto id = kItchOrderTag | m.order_ref;
            if (!matching_engine.contains(id)) continue;
            matching_engine.reduce_resting_quantity(id, static_cast<int>(m.canceled_shares));
            break;
        }
        case 'D': {
            const auto m = mme::itch::decode_order_delete(frame.payload);
            if (!matching_engine.cancel_order(kItchOrderTag | m.order_ref)) continue;
            break;
        }
        case 'U': {
            const auto m = mme::itch::decode_order_replace(frame.payload);
            const auto id = kItchOrderTag | m.orig_order_ref;
            const auto resting = matching_engine.resting_price(id);
            if (!resting) continue;
            matching_engine.cancel_order(id);
            display(m.new_order_ref, resting->side, m.new_price_x10000, m.new_shares);
            break;
        }
        case 'P': {
            // Hidden trade: no book change. Emit a Trade event so PnL /
            // adverse-selection tracking has the print in the tape.
            // The side field names the resting order and Nasdaq has sent 'B'
            // for every print since 2014, so classify by Lee-Ready: quote rule
            // against the tape mid (our quotes never traded on the exchange),
            // tick rule for prints at the mid.
            const auto m = mme::itch::decode_trade_non_cross(frame.payload);
            const auto tape_best = [&](Side s) -> std::optional<Ticks> {
                for (std::size_t d = 0; d < matching_engine.num_levels(s); ++d) {
                    for (std::size_t i = 0; i < matching_engine.orders_at_depth(s, d); ++i) {
                        if (matching_engine.order_id_at_queue_pos(s, d, i) & kItchOrderTag) {
                            return matching_engine.price_at_depth(s, d);
                        }
                    }
                }
                return std::nullopt;
            };
            const double px = m.price_x10000 / units_per_tick;  // midpoint prints can be half a tick
            note_print(px);
            Side aggressor = st.last_print_move;
            const auto bid = tape_best(Side::BUY);
            const auto ask = tape_best(Side::SELL);
            if (bid && ask) {
                const double mid = static_cast<double>(*bid + *ask) / 2.0;
                if (px > mid) aggressor = Side::BUY;
                if (px < mid) aggressor = Side::SELL;
            }
            const std::uint64_t trade_id =
                kTradeIdTag | static_cast<std::uint64_t>(m.match_number);
            trades.emplace_back(Trade{
                aggressor, itch_price_to_ticks(m.price_x10000),
                static_cast<int>(m.shares), trade_id, ts
            });
            break;
        }
        default:
            // Unknown / fast-skipped types: keep scanning.
            continue;
        }
        applied = true;
    }
}

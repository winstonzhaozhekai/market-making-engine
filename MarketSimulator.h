#ifndef MARKET_SIMULATOR_H
#define MARKET_SIMULATOR_H

#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <vector>
#include "MarketDataEvent.h"
#include "MatchingEngine.h"
#include "include/Instrument.h"
#include "include/LatencyScheduler.h"
#include "include/QueueReactiveLob.h"
#include "include/SimulationConfig.h"

class SpscMdLogger;

class MarketSimulator {
public:
    explicit MarketSimulator(const SimulationConfig& config);
    ~MarketSimulator();
    MarketDataEvent generate_event();
    bool close_event_log();

    // `type` is the realistic exchange order-type flag. The market maker
    // passes POST_ONLY; simulated counterparties call the engine directly.
    OrderStatus submit_order(const Order& order, OrderType type);
    // Under latency, a cancel or replace of an order already at the exchange
    // lands after an ack delay, behind the session's earlier requests.
    // cancel_order returns true when the order is gone now, false when the
    // cancel is in flight: a final report follows (its id in
    // inactive_order_ids, or a fill leaving 0).
    bool cancel_order(uint64_t order_id);
    // `new_total_qty` includes shares already executed (FIX/OUCH replace).
    // Under latency a replace that fails when it lands ends the order.
    bool amend_order(uint64_t order_id, Ticks new_price, int new_total_qty,
                     std::chrono::system_clock::time_point ts);
    void bind_strategy(const char* strategy_name, double maker_rebate_per_share);
    // Ends a latency run: every fill that executed but is not yet reported,
    // in report order. Orders still in flight never land.
    std::vector<FillEvent> settle_fills();
    const MatchingEngine& get_matching_engine() const { return matching_engine; }
    const Instrument& instrument_meta() const { return instrument_; }

private:
    SimulationConfig config;
    Instrument instrument_;
    std::string instrument;
    // Sub-tick random walk lives in dollars; emitted prices snap to ticks.
    double mid_price_dollars;
    double spread_dollars;
    double volatility;
    std::vector<OrderLevel> bid_levels_;
    std::vector<OrderLevel> ask_levels_;
    MatchingEngine matching_engine;
    std::mt19937 rng;
    int64_t sequence_number;
    uint64_t sim_order_counter_ = 0;
    uint64_t trade_counter_ = 0;  // one trade id per aggressor
    std::chrono::system_clock::time_point simulation_clock;
    std::unique_ptr<SpscMdLogger> event_logger_;
    std::vector<MarketDataEvent> replay_events;
    std::size_t replay_index;
    std::string recorded_strategy_;
    double recorded_maker_rebate_ = 0.0;
    bool maker_bound_ = false;

    std::vector<Trade> trades_buf_;
    std::vector<FillEvent> mm_fills_buf_;

    // ---- Per-stage latency state ---------------------------------------
    // Engaged only when !config.all_latencies_zero(); nullopt otherwise so
    // the zero-latency byte-equality fast path is preserved exactly.
    struct PendingOrder {
        Order     order;
        OrderType type;
        bool      active = false;
    };
    struct PendingAmend {
        uint64_t                              order_id;
        Ticks                                 price;
        int                                   total_qty;
        std::chrono::system_clock::time_point ts;
    };
    struct PendingFeedEvent {
        MarketDataEvent md;
        std::int64_t    deliver_time_ns;
    };
    struct LatencyState {
        mme::StageSampler            feed;
        mme::StageSampler            ack;
        mme::StageSampler            matching;
        std::mt19937_64              rng;
        std::int64_t                 sim_clock_ns = 0;
        std::int64_t                 last_feed_deliver_ns = 0;
        std::int64_t                 last_fill_visible_ns = 0;
        mme::LatencyScheduler        scheduler{};
        std::vector<PendingOrder>    order_slots{};
        std::vector<std::uint64_t>   free_order_slots{};
        std::vector<FillEvent>       fill_slots{};
        std::vector<std::uint64_t>   free_fill_slots{};
        std::deque<PendingFeedEvent> feed_queue{};
        std::vector<FillEvent>       ready_fills{};
        std::vector<uint64_t>        ready_rejects{};
        std::int64_t                 last_modify_land_ns = 0;
        std::vector<PendingAmend>    amend_slots{};
        std::vector<std::uint64_t>   free_amend_slots{};
    };
    std::optional<LatencyState> latency_;

    // ---- Queue-reactive LOB state --------------------------------------
    // Engaged only when config.lob_model == LobModel::QueueReactive. The
    // HLR primitive (`include/QueueReactiveLob.h`) is the stochastic
    // generator; this struct owns the wiring state that maps emitted
    // HLREvents onto add_order / cancel_order / IOC calls against the
    // matching engine, plus the per-side per-level FIFO of synthetic
    // order ids that lets Cancel events pick a concrete order to pull.
    //
    // Invariant: hlr_side.queue_at(level) equals the total resting
    // synthetic qty at the corresponding price in the engine. Orders are
    // added in units of `cfg.hlr.mean_limit_size`; a partial fill can leave
    // less. LimitAdd push_back, Cancel pop_back, MarketOrder consumes the
    // head-of-queue via the engine's price-time-priority IOC match.
    struct QueueReactiveState {
        mme::HLRSide                bid_side;
        mme::HLRSide                ask_side;
        std::mt19937_64             rng;
        std::vector<mme::HLREvent>  event_buf;
        using LevelFifo = std::deque<std::uint64_t>;
        std::array<LevelFifo, mme::HLRConfig::kMaxLevels> bid_orders;
        std::array<LevelFifo, mme::HLRConfig::kMaxLevels> ask_orders;
        // Reference tick price. Bid level i sits at ref_ticks - (i+1);
        // ask level i sits at ref_ticks + (i+1). Fixed for v1 — mid drift
        // emerges from MarketOrder-driven inside depletion + refill.
        Ticks                        ref_ticks{0};
    };
    std::optional<QueueReactiveState> qr_;

    // ---- ITCH replay state ---------------------------------------------
    // Engaged only when `config.mode == SimulationMode::ItchReplay`. The
    // tape is loaded fully into memory on construction (small test tapes
    // are ~kB; a full Nasdaq trading day is multi-GB and would warrant an
    // mmap swap in a follow-on commit). `cursor` walks the buffer
    // length-prefix at a time via mme::itch::next_frame.
    //
    // `stock_locate_filter` is learned from the first R (Stock Directory)
    // message whose `stock` field matches `config.itch_symbol`. All
    // messages with a different stock_locate are fast-skipped.
    //
    // Engine ids for ITCH-resting orders use `kItchOrderTag | itch_ref`.
    struct ItchReplayState {
        std::vector<std::uint8_t>                      tape;
        std::size_t                                    cursor = 0;
        std::uint16_t                                  stock_locate_filter = 0;
        bool                                           filter_resolved = false;
        std::array<char, 8>                            symbol{};
        std::int64_t                                   last_timestamp_ns = 0;
        double                                         last_print_ticks = 0.0;   // Lee-Ready tick test
        Side                                           last_print_move = Side::BUY;
        bool                                           trading_halted = false;      // 'H' state != 'T'
        bool                                           operational_halted = false;  // 'h' on Nasdaq
        bool halted() const { return trading_halted || operational_halted; }
    };
    std::optional<ItchReplayState> itch_;

    // Produces a fresh raw MD event at current simulation time. Used by
    // both the zero-latency fast path (returned directly) and the latency path
    // (enqueued in feed_queue; mm_fills stripped + deferred via the scheduler).
    MarketDataEvent produce_raw_md_event();
    MarketDataEvent generate_event_with_latency();
    void drain_latency_scheduler();
    void report_order_done(uint64_t order_id);

    void initialize_order_book();
    void update_order_book();
    void simulate_trade_activity(std::vector<Trade>& trades, std::vector<FillEvent>& mm_fills);

    // ---- Queue-reactive LOB helpers ------------------------------------
    void init_queue_reactive();
    void step_queue_reactive(std::vector<Trade>&     trades,
                             std::vector<FillEvent>& mm_fills);

    // ---- ITCH replay helpers -------------------------------------------
    void init_itch_replay();
    // Applies the symbol's next book-affecting messages that share one exchange
    // timestamp (one matching event, e.g. every leg of a sweep) to the matching
    // engine, and populates `trades` / `mm_fills` with the consequences. Throws
    // std::out_of_range when the tape is exhausted (mirrors the
    // SimulationMode::Replay contract).
    void step_itch_replay(std::vector<Trade>& trades, std::vector<FillEvent>& mm_fills,
                          std::vector<uint64_t>& withdrawn);
    Ticks itch_price_to_ticks(std::uint32_t price_x10000) const;
    Ticks bid_level_ticks(int level) const;
    Ticks ask_level_ticks(int level) const;
    int   bid_level_of_price(Ticks px) const;
    int   ask_level_of_price(Ticks px) const;

    uint64_t generate_order_id();
    std::chrono::system_clock::time_point current_time();
    void load_binary_event_log(const std::string& path);
};

#endif // MARKET_SIMULATOR_H

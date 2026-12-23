#ifndef MARKETDATAEVENT_H
#define MARKETDATAEVENT_H

#include <vector>
#include <cstdint>
#include <chrono>
#include <optional>
#include "Order.h"
#include "include/Instrument.h"

struct OrderLevel {
    Ticks price;
    std::int64_t size;
    uint64_t order_id;
    std::chrono::system_clock::time_point timestamp;

    OrderLevel(Ticks p, std::int64_t s, uint64_t id, std::chrono::system_clock::time_point ts)
        : price(p), size(s), order_id(id), timestamp(ts) {}
};

// Scalars default to zero, so an event that was never filled in (a run
// stopped before its first update) serializes as empty, not as garbage.
struct Trade {
    Side aggressor_side{};
    Ticks price{};
    int size{};
    uint64_t trade_id{};
    std::chrono::system_clock::time_point timestamp{};
};

struct PartialFillEvent {
    uint64_t order_id{};
    Ticks price{};
    int filled_size{};
    int remaining_size{};
    std::chrono::system_clock::time_point timestamp{};
};

struct MarketDataEvent {
    std::string instrument;
    Ticks best_bid_price{};
    Ticks best_ask_price{};
    std::int64_t best_bid_size{};
    std::int64_t best_ask_size{};
    std::vector<OrderLevel> bid_levels;
    std::vector<OrderLevel> ask_levels;
    std::vector<Trade> trades;
    std::vector<PartialFillEvent> partial_fills;
    std::vector<FillEvent> mm_fills;
    std::chrono::system_clock::time_point timestamp{};
    int64_t sequence_number{};
    // ITCH nanoseconds since midnight, including precision beyond system_clock.
    std::optional<std::int64_t> exchange_timestamp_ns{};
    // Delayed exchange rejects and passive quotes withdrawn during tape replay.
    std::vector<uint64_t> inactive_order_ids{};
};

#endif

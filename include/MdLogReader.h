#ifndef MD_LOG_READER_H
#define MD_LOG_READER_H

// Reader for SpscMdLogger files. Streams MD_EVENT records back into
// MarketDataEvent values. Validates the BinaryFraming header (magic /
// version / endianness) on open; throws on mismatch or truncation.

#include <chrono>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "../MarketDataEvent.h"
#include "../Order.h"
#include "BinaryFraming.h"

class MdLogReader {
public:
    explicit MdLogReader(const std::string& path)
        : in_(path, std::ios::binary) {
        if (!in_) {
            throw std::runtime_error("MdLogReader: failed to open " + path);
        }
        mme_log::FileHeader hdr{};
        if (!in_.read(reinterpret_cast<char*>(&hdr), sizeof(hdr))) {
            throw std::runtime_error("MdLogReader: truncated header in " + path);
        }
        if (hdr.magic != mme_log::kMagic) {
            throw std::runtime_error("MdLogReader: bad magic in " + path);
        }
        if (hdr.endian_sig != mme_log::kEndianSig) {
            throw std::runtime_error("MdLogReader: endianness mismatch in " + path);
        }
        if (hdr.version != mme_log::kVersion) {
            throw std::runtime_error("MdLogReader: unsupported version in " + path);
        }
    }

    // Returns nullopt after the end record; throws on a malformed or
    // truncated record, and on a capture that is incomplete or lost records.
    std::optional<MarketDataEvent> next() {
        uint32_t payload_len = 0;
        uint8_t type_byte = 0;
        if (!in_.read(reinterpret_cast<char*>(&payload_len), sizeof(payload_len))) {
            if (in_.gcount() != 0) throw std::runtime_error("MdLogReader: truncated record length");
            if (!ended_) throw std::runtime_error("MdLogReader: capture has no end record (recording incomplete)");
            return std::nullopt;
        }
        if (!in_.read(reinterpret_cast<char*>(&type_byte), sizeof(type_byte))) {
            throw std::runtime_error("MdLogReader: truncated record type");
        }
        if (ended_) throw std::runtime_error("MdLogReader: records after the end record");
        if (payload_len > mme_log::kMaxRecordBytes) {
            throw std::runtime_error("MdLogReader: record longer than the format allows");
        }
        // A capture holds one RUN_META, the MD_EVENTs and one RUN_END. An
        // engine log shares the header, so it is only caught by its records.
        const auto rec_type = static_cast<mme_log::RecordType>(type_byte);
        if (rec_type == mme_log::RecordType::RUN_META) {
            scratch_.resize(payload_len);
            if (payload_len > 0 && !in_.read(scratch_.data(), payload_len)) {
                throw std::runtime_error("MdLogReader: truncated RUN_META payload");
            }
            const char* p = scratch_.data();
            if (payload_len < sizeof(uint16_t)) {
                throw std::runtime_error("MdLogReader: malformed RUN_META payload");
            }
            const uint16_t n = mme_log::take<uint16_t>(p);
            if (sizeof(uint16_t) + n + 1u + sizeof(double) != payload_len) {
                throw std::runtime_error("MdLogReader: malformed RUN_META payload");
            }
            recorded_strategy_.assign(p, p + n);
            p += n;
            recorded_with_latency_ = mme_log::take<uint8_t>(p) != 0;
            recorded_maker_rebate_ = mme_log::take<double>(p);
            return next();
        }
        if (rec_type == mme_log::RecordType::RUN_END) {
            uint64_t dropped = 0;
            if (payload_len != sizeof(dropped) ||
                !in_.read(reinterpret_cast<char*>(&dropped), sizeof(dropped))) {
                throw std::runtime_error("MdLogReader: malformed end record");
            }
            if (dropped != 0) {
                throw std::runtime_error("MdLogReader: capture dropped " + std::to_string(dropped) +
                                         " records; replay would diverge");
            }
            ended_ = true;
            return next();
        }
        if (rec_type != mme_log::RecordType::MD_EVENT) {
            throw std::runtime_error("MdLogReader: not a market-data log (is this an --engine-log file?)");
        }
        scratch_.resize(payload_len);
        if (payload_len > 0 &&
            !in_.read(scratch_.data(), payload_len)) {
            throw std::runtime_error("MdLogReader: truncated record payload");
        }
        return decode(scratch_.data(), payload_len);
    }

    const std::string& recorded_strategy() const { return recorded_strategy_; }
    bool recorded_with_latency() const { return recorded_with_latency_; }
    double recorded_maker_rebate() const { return recorded_maker_rebate_; }

private:
    static std::chrono::system_clock::time_point ts_from_ns(int64_t ns) {
        using sc = std::chrono::system_clock;
        return sc::time_point{
            std::chrono::duration_cast<sc::duration>(std::chrono::nanoseconds{ns})};
    }

    // Every field read is bounds-checked against the record before it happens.
    template <typename T>
    static T take(const char*& p, const char* end) {
        if (end - p < static_cast<std::ptrdiff_t>(sizeof(T))) {
            throw std::runtime_error("MdLogReader: record shorter than its fields");
        }
        return mme_log::take<T>(p);
    }

    static MarketDataEvent decode(const char* base, std::size_t len) {
        const char* p = base;
        const char* end = base + len;
        MarketDataEvent ev;
        ev.sequence_number = take<int64_t>(p, end);
        ev.timestamp = ts_from_ns(take<int64_t>(p, end));
        ev.best_bid_price = static_cast<Ticks>(take<int64_t>(p, end));
        ev.best_ask_price = static_cast<Ticks>(take<int64_t>(p, end));
        ev.best_bid_size = take<int32_t>(p, end);
        ev.best_ask_size = take<int32_t>(p, end);
        ev.instrument = read_string(p, end);
        read_levels(p, end, ev.bid_levels);
        read_levels(p, end, ev.ask_levels);
        read_trades(p, end, ev.trades);
        read_partial_fills(p, end, ev.partial_fills);
        read_mm_fills(p, end, ev.mm_fills);
        if ((end - p) % sizeof(uint64_t) != 0) {
            throw std::runtime_error("MdLogReader: payload trailing bytes");
        }
        while (p < end) ev.inactive_order_ids.push_back(take<uint64_t>(p, end));
        return ev;
    }

    static std::string read_string(const char*& p, const char* end) {
        const uint16_t n = take<uint16_t>(p, end);
        if (end - p < n) throw std::runtime_error("MdLogReader: record shorter than its fields");
        std::string s(p, p + n);
        p += n;
        return s;
    }

    static void read_levels(const char*& p, const char* end, std::vector<OrderLevel>& out) {
        const uint16_t n = take<uint16_t>(p, end);
        out.reserve(n);
        for (uint16_t i = 0; i < n; ++i) {
            const int64_t price = take<int64_t>(p, end);
            const int32_t size = take<int32_t>(p, end);
            const uint64_t oid  = take<uint64_t>(p, end);
            const int64_t ts   = take<int64_t>(p, end);
            out.emplace_back(static_cast<Ticks>(price), size, oid, ts_from_ns(ts));
        }
    }

    static void read_trades(const char*& p, const char* end, std::vector<Trade>& out) {
        const uint16_t n = take<uint16_t>(p, end);
        out.reserve(n);
        for (uint16_t i = 0; i < n; ++i) {
            Trade t;
            t.aggressor_side = take<uint8_t>(p, end) == 0 ? Side::BUY : Side::SELL;
            t.price = static_cast<Ticks>(take<int64_t>(p, end));
            t.size = take<int32_t>(p, end);
            t.trade_id = take<uint64_t>(p, end);
            t.timestamp = ts_from_ns(take<int64_t>(p, end));
            out.push_back(t);
        }
    }

    static void read_partial_fills(const char*& p, const char* end, std::vector<PartialFillEvent>& out) {
        const uint16_t n = take<uint16_t>(p, end);
        out.reserve(n);
        for (uint16_t i = 0; i < n; ++i) {
            PartialFillEvent f;
            f.order_id = take<uint64_t>(p, end);
            f.price = static_cast<Ticks>(take<int64_t>(p, end));
            f.filled_size = take<int32_t>(p, end);
            f.remaining_size = take<int32_t>(p, end);
            f.timestamp = ts_from_ns(take<int64_t>(p, end));
            out.push_back(f);
        }
    }

    static void read_mm_fills(const char*& p, const char* end, std::vector<FillEvent>& out) {
        const uint16_t n = take<uint16_t>(p, end);
        out.reserve(n);
        for (uint16_t i = 0; i < n; ++i) {
            FillEvent f;
            f.order_id = take<uint64_t>(p, end);
            f.trade_id = take<uint64_t>(p, end);
            f.side = take<uint8_t>(p, end) == 0 ? Side::BUY : Side::SELL;
            f.price = static_cast<Ticks>(take<int64_t>(p, end));
            f.fill_qty = take<int32_t>(p, end);
            f.leaves_qty = take<int32_t>(p, end);
            f.timestamp = ts_from_ns(take<int64_t>(p, end));
            out.push_back(f);
        }
    }

    std::ifstream in_;
    std::vector<char> scratch_;
    std::string recorded_strategy_;
    bool recorded_with_latency_ = false;
    double recorded_maker_rebate_ = 0.0;
    bool ended_ = false;
};

#endif  // MD_LOG_READER_H

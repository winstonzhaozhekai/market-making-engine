#ifndef LOGGER_H
#define LOGGER_H

#include "../Order.h"
#include "Instrument.h"

#include <cstdint>
#include <iomanip>
#include <iostream>

// Hot-path logger. Methods take scalar args so SpscLogger can serialize them
// without allocating or formatting on the producer thread. NullLogger does
// nothing; StdoutLogger prints for the CLI. MarketMakerT is templated on the
// logger, so a concrete final type here costs no virtual dispatch; the
// MarketMaker wrapper picks one at run time and pays for it.
class Logger {
public:
    virtual ~Logger() = default;
    virtual bool close() { return true; }
    virtual void on_fill(const FillEvent& fill, const Instrument& ins,
                         int position, double cash,
                         double realized_pnl, double unrealized_pnl) = 0;
    // missed < 0: a duplicate or out-of-order update was dropped.
    virtual void on_sequence_gap(int64_t missed) = 0;
    virtual void on_empty_book() = 0;
    virtual void on_amend_rejected(uint64_t order_id) = 0;
};

class NullLogger final : public Logger {
public:
    void on_fill(const FillEvent&, const Instrument&,
                 int, double, double, double) override {}
    void on_sequence_gap(int64_t) override {}
    void on_empty_book() override {}
    void on_amend_rejected(uint64_t) override {}
};

class StdoutLogger final : public Logger {
public:
    void on_fill(const FillEvent& fill, const Instrument& ins,
                 int position, double cash,
                 double realized_pnl, double unrealized_pnl) override {
        std::cout << "FILL: " << (fill.side == Side::BUY ? "BUY" : "SELL")
                  << " " << fill.fill_qty << " @ "
                  << std::fixed << std::setprecision(4)
                  << ins.to_price(fill.price)
                  << " (leaves=" << fill.leaves_qty
                  << ") pos=" << position
                  << " cash=" << std::setprecision(2) << cash
                  << " realized=" << realized_pnl
                  << " unrealized=" << unrealized_pnl << "\n";
    }
    void on_sequence_gap(int64_t missed) override {
        if (missed < 0) {
            std::cout << "WARNING: Dropped a duplicate or out-of-order event\n";
            return;
        }
        std::cout << "WARNING: Sequence gap detected. Missed "
                  << missed << " events\n";
    }
    void on_empty_book() override {
        std::cout << "WARNING: Empty order book detected, skipping quote update\n";
    }
    void on_amend_rejected(uint64_t order_id) override {
        std::cout << "WARNING: Amend rejected (cross-self) for order "
                  << order_id << "\n";
    }
};

#endif // LOGGER_H

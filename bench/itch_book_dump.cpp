// Replays an ITCH tape with no market maker and prints the book after every
// event, for scripts/check_itch_book.py to compare against its own rebuild.
//
//   ./itch_book_dump --tape <path> --symbol AAPL [--full-every N]
//
// Per event:          E <exchange_ns> | <bid p:q> x5 | <ask p:q> x5
// Every N events and after the last one, the whole book, best level first:
//                     B <p:q:orders> ...
//                     S <p:q:orders> ...
// Prices are ticks. The depth accessors walk the price map, so a full dump
// costs O(levels^2); N keeps that off the per-event path.

#include "MarketSimulator.h"
#include "include/SimulationConfig.h"

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void print_side(const MatchingEngine& me, Side side, char tag) {
    std::printf("%c", tag);
    const std::size_t n = me.num_levels(side);
    for (std::size_t d = 0; d < n; ++d) {
        std::printf(" %lld:%lld:%zu", static_cast<long long>(me.price_at_depth(side, d)),
                    static_cast<long long>(me.qty_at_depth(side, d)), me.orders_at_depth(side, d));
    }
    std::printf("\n");
}

void print_top(const std::vector<OrderLevel>& levels) {
    std::printf(" |");
    for (const auto& l : levels) {
        std::printf(" %lld:%lld", static_cast<long long>(l.price), static_cast<long long>(l.size));
    }
}

}  // namespace

int main(int argc, char* argv[]) try {
    std::string tape, symbol;
    long full_every = 1000;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string arg = argv[i];
        if      (arg == "--tape")       tape = argv[i + 1];
        else if (arg == "--symbol")     symbol = argv[i + 1];
        else if (arg == "--full-every") full_every = std::atol(argv[i + 1]);
        else throw std::invalid_argument("unknown argument " + arg);
    }
    if (tape.empty() || symbol.empty() || full_every <= 0) {
        std::fprintf(stderr, "usage: %s --tape <path> --symbol <sym> [--full-every N]\n", argv[0]);
        return 2;
    }

    SimulationConfig cfg;
    cfg.instrument    = symbol;
    cfg.tick_size     = 0.01;
    cfg.mode          = SimulationMode::ItchReplay;
    cfg.itch_log_path = tape;
    cfg.itch_symbol   = symbol;
    cfg.quiet         = true;
    MarketSimulator sim(cfg);
    const MatchingEngine& me = sim.get_matching_engine();

    static char buf[1 << 20];
    std::setvbuf(stdout, buf, _IOFBF, sizeof buf);

    long events = 0;
    while (true) {
        MarketDataEvent md;
        try {
            md = sim.generate_event();
        } catch (const std::out_of_range&) {
            break;
        }
        ++events;
        std::printf("E %lld", static_cast<long long>(md.exchange_timestamp_ns.value()));
        print_top(md.bid_levels);
        print_top(md.ask_levels);
        std::printf("\n");
        if (events % full_every == 0) {
            print_side(me, Side::BUY, 'B');
            print_side(me, Side::SELL, 'S');
        }
    }
    print_side(me, Side::BUY, 'B');
    print_side(me, Side::SELL, 'S');
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "itch_book_dump: %s\n", e.what());
    return 1;
}

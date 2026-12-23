// Asserts that the steady-state MarketMaker hot path (on_market_data
// → strategy → engine amend → accounting → risk) makes zero heap
// allocations, and that a new order costs at most one. We override global operator new/delete to bump
// a counter, gated by an RAII guard so that gtest's own allocations and
// the warmup phase don't pollute the measurement.
//
// What this catches: any std::vector::push_back that hits capacity, any
// std::unordered_map bucket grow, any unintended new T(...), any
// std::function bound to a local lambda, etc. Doesn't catch alloca/mmap
// or vendor allocators that bypass operator new — fine for our use,
// where every container is libc++/libstdc++ stock.

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <new>
#include <string>
#include <vector>

#include "MarketDataEvent.h"
#include "MarketMaker.h"
#include "MarketSimulator.h"
#include "Order.h"
#include "include/Instrument.h"
#include "include/Logger.h"
#include "include/MarketMakerT.h"
#include "include/RiskManager.h"
#include "include/SimulationConfig.h"
#include "include/SpscLogger.h"
#include "include/Strategy.h"

namespace {

// Single-threaded counter. active_ gates counting so gtest framework
// allocations and warmup-phase allocations don't pollute the measurement.
struct AllocStats {
    std::size_t count  = 0;
    bool        active = false;
};

AllocStats& stats() {
    static AllocStats s;
    return s;
}

struct ScopedAllocationCounter {
    ScopedAllocationCounter()  { stats().count = 0; stats().active = true; }
    ~ScopedAllocationCounter() { stats().active = false; }
    std::size_t count() const  { return stats().count; }
};

class JoinBestQuote final : public Strategy {
public:
    QuoteDecision compute_quotes(const StrategySnapshot& snap) override {
        return {snap.best_bid, snap.best_ask, 5, 5, true};
    }
    const char* name() const override { return "join_best"; }
};

std::chrono::system_clock::time_point at(int64_t ns) {
    using sc = std::chrono::system_clock;
    return sc::time_point{
        std::chrono::duration_cast<sc::duration>(std::chrono::nanoseconds{ns})};
}

MarketDataEvent make_md(Ticks bid_px, Ticks ask_px, int64_t seq, int64_t ts_ns) {
    MarketDataEvent md;
    md.instrument = "TEST";
    md.best_bid_price = bid_px;
    md.best_ask_price = ask_px;
    md.best_bid_size = 100;
    md.best_ask_size = 100;
    md.bid_levels.emplace_back(bid_px, 100, 0ULL, at(ts_ns));
    md.ask_levels.emplace_back(ask_px, 100, 0ULL, at(ts_ns));
    md.timestamp = at(ts_ns);
    md.sequence_number = seq;
    return md;
}

template <typename LoggerT>
void run_zero_alloc_loop(LoggerT& logger, bool moving_quotes = false) {
    SimulationConfig cfg;
    cfg.seed = 1;
    cfg.iterations = 0;
    cfg.quiet = true;
    // Hot-path alloc guard measures MM's tick_once steady-state allocs
    // against pre-built MD events; sim is used only as a host for the
    // matching engine that MM submits orders to. Pin to Legacy so we
    // don't seed synthetic orders into the pool during sim construction —
    // those allocations are before the guard window (and so wouldn't
    // count) but pinning keeps the test's regime byte-equal to M5/M6/M7.
    cfg.lob_model = LobModel::Legacy;
    MarketSimulator sim(cfg);
    Instrument ins = sim.instrument_meta();
    Ticks bp = ins.to_ticks(99.95);
    Ticks ap = ins.to_ticks(100.05);

    JoinBestQuote strat;
    mme::MarketMakerT<JoinBestQuote, LoggerT> mm(
        ins, RiskConfig{}, &strat, &logger);

    // Build the input outside the measured market-maker path.
    constexpr int kWarmup    = 100;
    constexpr int kMeasured  = 1000;
    std::vector<MarketDataEvent> events;
    events.reserve(kWarmup + kMeasured);
    for (int i = 0; i < kWarmup + kMeasured; ++i) {
        const Ticks shift = moving_quotes ? i % 2 : 0;
        events.push_back(make_md(bp + shift, ap + shift, i + 1,
                                 static_cast<int64_t>(i + 1) * 1'000'000));
    }

    for (int i = 0; i < kWarmup; ++i) {
        mm.on_market_data(events[i], sim);
    }

    std::size_t allocations;
    bool quotes_match = true;
    const auto& book = sim.get_matching_engine();
    {
        ScopedAllocationCounter g;
        for (int i = kWarmup; i < kWarmup + kMeasured; ++i) {
            mm.on_market_data(events[i], sim);
            quotes_match &= !book.empty(Side::BUY) && !book.empty(Side::SELL)
                && book.best_price(Side::BUY) == events[i].best_bid_price
                && book.best_price(Side::SELL) == events[i].best_ask_price;
        }
        allocations = g.count();
    }
    EXPECT_TRUE(quotes_match);
    EXPECT_EQ(allocations, 0u) << "Across " << kMeasured << " market updates";
}

TEST(HotPathAllocations, steady_state_emits_zero_allocations) {
    NullLogger logger;
    run_zero_alloc_loop(logger);
}

TEST(HotPathAllocations, moving_both_quotes_into_empty_levels_emits_zero_allocations) {
    NullLogger logger;
    run_zero_alloc_loop(logger, true);
}

// The order record reuses a pooled slot; the id's lookup entry is the one
// allocation left. (A price with no other order would add a level too.)
TEST(HotPathAllocations, resubmitting_an_order_allocates_only_its_lookup_entry) {
    MatchingEngine engine;
    engine.add_order(Order(1, Side::BUY, 100, 5, at(0)), OrderType::POST_ONLY);
    constexpr std::size_t kOrders = 1000;
    bool ok = true;
    const auto resubmit = [&](uint64_t first_id) {
        for (uint64_t id = first_id; id < first_id + kOrders; ++id) {
            ok &= engine.add_order(Order(id, Side::BUY, 100, 5, at(0)), OrderType::POST_ONLY)
                      .status == OrderStatus::ACKNOWLEDGED;
            ok &= engine.cancel_order(id);
        }
    };
    resubmit(2);
    std::size_t allocations;
    {
        ScopedAllocationCounter g;
        resubmit(2 + kOrders);
        allocations = g.count();
    }
    EXPECT_TRUE(ok);
    EXPECT_LE(allocations, kOrders);
}

// C3-proper invariant: routing the same hot path through the SPSC binary
// logger must not allocate either. Construction (ring buffer, drain
// thread, file open + header write) happens outside the guard. Producer-
// side encoding uses a stack buffer + try_push only.
TEST(HotPathAllocations, spsc_logger_steady_state_zero_allocations) {
    const std::string path = (std::filesystem::temp_directory_path()
                              / "spsc_logger_zero_alloc.bin").string();
    std::remove(path.c_str());
    SpscLogger logger(path);
    run_zero_alloc_loop(logger);
    std::remove(path.c_str());
}

} // namespace

// ---- Global operator new/delete interposition ------------------------------
// These replace the stock global allocators across the whole test binary so
// every heap allocation is counted (gated by stats().active) and routed
// through malloc/free.
//
// We must replace EVERY variant, not just the throwing size_t ones. libstdc++'s
// std::stable_sort — which gtest's TestSuite::Run() uses to order tests —
// allocates a temporary buffer via the *nothrow* operator new and frees it via
// the sized operator delete. Overriding the sized delete (-> free) but leaving
// the nothrow new as the real operator new makes ASan report
// alloc-dealloc-mismatch (operator new vs free) and abort the test. Replacing
// all variants keeps ASan seeing a single malloc/free family. (libc++ on macOS
// doesn't route stable_sort through nothrow-new, so this only bit the Linux
// asan CI job.) The aligned variants are covered defensively — the engine's
// cache-line-aligned types (e.g. SpscRing) take the over-aligned new path.

static void* counted_malloc(std::size_t n) {
    if (stats().active) ++stats().count;
    return std::malloc(n == 0 ? 1 : n);
}
static void* counted_aligned(std::size_t n, std::size_t al) {
    if (stats().active) ++stats().count;
    if (al < sizeof(void*)) al = sizeof(void*);
    std::size_t sz = (n + al - 1) & ~(al - 1);  // aligned_alloc needs size % al == 0
    if (sz == 0) sz = al;
    return std::aligned_alloc(al, sz);
}

void* operator new(std::size_t n)   { if (void* p = counted_malloc(n)) return p; throw std::bad_alloc{}; }
void* operator new[](std::size_t n) { if (void* p = counted_malloc(n)) return p; throw std::bad_alloc{}; }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept   { return counted_malloc(n); }
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept { return counted_malloc(n); }
void* operator new(std::size_t n, std::align_val_t a)   { if (void* p = counted_aligned(n, static_cast<std::size_t>(a))) return p; throw std::bad_alloc{}; }
void* operator new[](std::size_t n, std::align_val_t a) { if (void* p = counted_aligned(n, static_cast<std::size_t>(a))) return p; throw std::bad_alloc{}; }
void* operator new(std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept   { return counted_aligned(n, static_cast<std::size_t>(a)); }
void* operator new[](std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept { return counted_aligned(n, static_cast<std::size_t>(a)); }

void operator delete(void* p) noexcept                                   { std::free(p); }
void operator delete[](void* p) noexcept                                 { std::free(p); }
void operator delete(void* p, std::size_t) noexcept                      { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept                    { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept            { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept          { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept                 { std::free(p); }
void operator delete[](void* p, std::align_val_t) noexcept               { std::free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept    { std::free(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept  { std::free(p); }
void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept   { std::free(p); }
void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept { std::free(p); }

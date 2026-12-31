// End-to-end ITCH replay backtest runner.
//
// Loads a Nasdaq TotalView-ITCH 5.0 binary tape, drives the matching
// engine off the tape with one symbol filtered in, runs the MM strategy
// against the resulting market data, and emits a CSV backtest report
// (PnL trace, fill log, inventory trace, summary). Stderr carries a
// short progress summary.
//
// Usage:
//   ./itch_replay --tape <path> --symbol AAPL \
//                 [--max-events N] [--report-path out.csv] [--seed 42]
//
// CSV sections (mirrors the bench_lob_realism convention):
//   # section: pnl_trace
//     ts_ns,total_pnl,mid
//   # section: fill_log
//     ts_ns,side,price,qty
//   # section: inventory_trace
//     ts_ns,inventory
//   # section: summary
//     metric,value
//
// The report file path defaults to stdout if --report-path is omitted.

#include "MarketSimulator.h"
#include "include/BacktestMetrics.h"
#include "include/FilePaths.h"
#include "include/HeuristicStrategy.h"
#include "include/Logger.h"
#include "include/MarketMakerT.h"
#include "include/SimulationConfig.h"
#include "strategies/AvellanedaStoikovStrategy.h"

#include <cmath>
#include <limits>
#include <iomanip>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <ostream>
#include <stdexcept>
#include <string>

namespace {

struct Args {
    std::string   tape_path;
    std::string   symbol;
    std::string   strategy    = "heuristic";
    std::string   report_path;          // empty → stdout
    int           max_events  = 0;      // 0 = run until tape exhausted
    std::uint32_t seed        = 42;
    double        maker_rebate = 0.0;   // dollars per share
};

[[noreturn]] void usage(const char* prog) {
    std::cerr
        << "Usage: " << prog
        << " --tape <path> --symbol <8-char> "
        << "[--strategy heuristic|avellaneda-stoikov] "
        << "[--max-events N] [--report-path out.csv] [--seed 42] [--maker-rebate 0.0]\n";
    std::exit(2);
}

Args parse_args(int argc, char* argv[]) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto take = [&]() -> std::string {
            if (i + 1 >= argc) usage(argv[0]);
            return argv[++i];
        };
        if      (arg == "--tape")        a.tape_path   = take();
        else if (arg == "--symbol")      a.symbol      = take();
        else if (arg == "--strategy") {
            a.strategy = take();
            if (a.strategy != "heuristic" && a.strategy != "avellaneda-stoikov") {
                usage(argv[0]);
            }
        }
        else if (arg == "--report-path") a.report_path = take();
        else if (arg == "--max-events")  a.max_events  = std::stoi(take());
        else if (arg == "--seed")        a.seed        =
            static_cast<std::uint32_t>(std::stoul(take()));
        else if (arg == "--maker-rebate") {
            const std::string raw = take();
            std::size_t used = 0;
            a.maker_rebate = std::stod(raw, &used);
            if (used != raw.size() || !std::isfinite(a.maker_rebate) || a.maker_rebate < 0.0) usage(argv[0]);
        }
        else                              usage(argv[0]);
    }
    if (a.tape_path.empty() || a.symbol.empty()) usage(argv[0]);
    return a;
}

// ITCH timestamps are nanoseconds since midnight ET.
constexpr std::int64_t kRthOpenNs  = 34'200'000'000'000;  // 09:30
constexpr std::int64_t kRthCloseNs = 57'600'000'000'000;  // 16:00

void emit_report(std::ostream& out, const mme::BacktestMetrics& bm,
                 const char* strategy_name,
                 double final_pnl, int final_inventory,
                 double tick_size, std::int64_t events_processed,
                 double edge_pretrade, double pnl_at_open, double pnl_at_close,
                 double rebates, const char* risk_state) {
    out << "# section: pnl_trace\n";
    out << "ts_ns,total_pnl,mid\n";
    out << std::setprecision(15);
    for (const auto& sample : bm.pnl_trace()) {
        out << sample.ts_ns << ',' << sample.pnl << ',';
        if (const auto mid = bm.mid_at(sample.ts_ns)) out << *mid;
        out << '\n';
    }

    out << "# section: fill_log\n";
    out << "ts_ns,side,price,qty\n";
    for (const auto& f : bm.fills()) {
        out << f.ts_ns << ','
            << (f.side == Side::BUY ? "BUY" : "SELL") << ','
            << f.price << ',' << f.qty << '\n';
    }

    out << "# section: inventory_trace\n";
    out << "ts_ns,inventory\n";
    for (const auto& s : bm.inventory_trace()) {
        out << s.ts_ns << ',' << s.pnl << '\n';
    }

    out << "# section: summary\n";
    out << "metric,value\n";
    out << "strategy,"              << strategy_name                   << '\n';
    out << "events_processed,"      << events_processed                << '\n';
    out << "final_total_pnl,"       << final_pnl                       << '\n';
    out << "rebates,"               << rebates                         << '\n';
    out << "final_inventory,"       << final_inventory                 << '\n';
    out << "fills_count,"           << bm.fills_count()                << '\n';
    out << "quotes_posted,"         << bm.quotes_posted()              << '\n';
    out << "fill_rate,"             << bm.fill_rate()                  << '\n';
    out << "max_drawdown,"          << bm.max_drawdown()               << '\n';
    out << "sharpe_annualized,"     << bm.sharpe_annualized()          << '\n';
    out << "adv_sel_100ms_dollars," << bm.avg_adverse_selection(100'000'000) << '\n';
    out << "adv_sel_1s_dollars,"    << bm.avg_adverse_selection(1'000'000'000) << '\n';
    out << "edge_pretrade_dollars," << edge_pretrade                   << '\n';
    out << "pnl_premarket,"         << pnl_at_open                     << '\n';
    out << "pnl_rth,"               << pnl_at_close - pnl_at_open      << '\n';
    out << "pnl_postmarket,"        << final_pnl - pnl_at_close        << '\n';
    out << "tick_size,"             << tick_size                       << '\n';
    out << "risk_state,"            << risk_state                      << '\n';
}

template <class StrategyT>
int run_replay(const Args& args, StrategyT& strategy) {
    SimulationConfig cfg;
    cfg.instrument    = args.symbol;
    cfg.tick_size     = 0.01;
    cfg.mode          = SimulationMode::ItchReplay;
    cfg.itch_log_path = args.tape_path;
    cfg.itch_symbol   = args.symbol;
    cfg.seed          = args.seed;
    cfg.quiet         = true;

    MarketSimulator simulator(cfg);

    NullLogger logger;
    RiskConfig risk_cfg;
    // A recorded tape cannot go stale: a long gap is a quiet market.
    risk_cfg.max_stale_data_ms = std::numeric_limits<double>::infinity();
    mme::MarketMakerT<StrategyT, NullLogger> mm(
        simulator.instrument_meta(), risk_cfg, &strategy, &logger, args.maker_rebate);

    mme::BacktestMetrics metrics;

    // 1-second cadence for pnl sampling (matches BacktestMetrics default).
    constexpr std::int64_t kPnlSampleIntervalNs   = 1'000'000'000;
    constexpr std::int64_t kInventoryCadenceNs    = 100'000'000;
    std::int64_t next_pnl_sample_ns       = 0;
    std::int64_t next_inventory_sample_ns = 0;
    std::int64_t event_clock_ns           = 0;
    double pnl_at_open   = std::numeric_limits<double>::quiet_NaN();
    double pnl_at_close  = std::numeric_limits<double>::quiet_NaN();
    double edge_pretrade = 0.0;  // sum of side * (pre-trade mid - fill px) * qty

    int loop_count = 0;
    while (true) {
        if (args.max_events > 0 && loop_count >= args.max_events) break;

        MarketDataEvent md;
        try {
            md = simulator.generate_event();
        } catch (const std::out_of_range&) {
            break;
        }
        event_clock_ns = md.exchange_timestamp_ns.value();
        if (loop_count == 0) {
            next_pnl_sample_ns = event_clock_ns;
            next_inventory_sample_ns = event_clock_ns;
        }
        ++loop_count;

        // Carry forward the previous state across gaps. Events exactly at a
        // boundary all take effect before that boundary's sample is recorded.
        while (next_pnl_sample_ns < event_clock_ns) {
            metrics.record_pnl(next_pnl_sample_ns, mm.get_total_pnl());
            next_pnl_sample_ns += kPnlSampleIntervalNs;
        }
        while (next_inventory_sample_ns < event_clock_ns) {
            metrics.record_inventory(next_inventory_sample_ns, mm.get_inventory());
            next_inventory_sample_ns += kInventoryCadenceNs;
        }
        // P&L of everything before each session boundary.
        if (std::isnan(pnl_at_open)  && event_clock_ns >= kRthOpenNs)  pnl_at_open  = mm.get_total_pnl();
        if (std::isnan(pnl_at_close) && event_clock_ns >= kRthCloseNs) pnl_at_close = mm.get_total_pnl();

        // Score against the tape's own book: raw md also shows our quotes.
        const double pre_trade_mid = mm.ex_self_mid();
        mm.on_market_data(md, simulator);
        metrics.record_equity(mm.get_total_pnl());
        metrics.record_mid(event_clock_ns, mm.ex_self_mid());
        for (const auto& f : md.mm_fills) {
            const double px_dollars = simulator.instrument_meta().to_price(f.price);
            metrics.record_fill(event_clock_ns, f.side, px_dollars, f.fill_qty);
            if (std::isfinite(pre_trade_mid)) {
                const double sign = f.side == Side::BUY ? 1.0 : -1.0;
                edge_pretrade += sign * (pre_trade_mid - px_dollars) * f.fill_qty;
            }
        }
    }

    if (loop_count > 0) {
        metrics.record_pnl(event_clock_ns, mm.get_total_pnl());
        metrics.record_inventory(event_clock_ns, mm.get_inventory());
    }
    if (std::isnan(pnl_at_open))  pnl_at_open  = mm.get_total_pnl();
    if (std::isnan(pnl_at_close)) pnl_at_close = mm.get_total_pnl();
    metrics.record_quote_posted(mm.quotes_posted());

    std::cerr << "ITCH replay complete:\n"
              << "  strategy:            " << strategy.name()          << "\n"
              << "  events_processed:    " << loop_count               << "\n"
              << "  fills_count:         " << metrics.fills_count()    << "\n"
              << "  quotes_posted:       " << metrics.quotes_posted()  << "\n"
              << "  fill_rate:           " << metrics.fill_rate()      << "\n"
              << "  final_total_pnl:     $" << mm.get_total_pnl()      << "\n"
              << "  rebates:             $" << mm.get_rebates()        << "\n"
              << "  risk_state:          " << mme::risk_state_str(mm.get_risk_state()) << "\n"
              << "  final_inventory:     " << mm.get_inventory()       << " shares\n"
              << "  max_drawdown:        $" << metrics.max_drawdown()  << "\n"
              << "  sharpe_annualized:   " << metrics.sharpe_annualized() << "\n"
              << "  adv_sel_100ms:       $" << metrics.avg_adverse_selection(100'000'000) << "\n"
              << "  adv_sel_1s:          $" << metrics.avg_adverse_selection(1'000'000'000) << "\n"
              << "  edge_pretrade:       $" << edge_pretrade               << "\n"
              << "  pnl pre/rth/post:    $" << pnl_at_open << " / $" << pnl_at_close - pnl_at_open
              << " / $" << mm.get_total_pnl() - pnl_at_close << "\n";

    if (args.report_path.empty()) {
        emit_report(std::cout, metrics, strategy.name(), mm.get_total_pnl(),
                    mm.get_inventory(), cfg.tick_size, loop_count,
                    edge_pretrade, pnl_at_open, pnl_at_close,
                    mm.get_rebates(), mme::risk_state_str(mm.get_risk_state()));
    } else {
        std::ofstream out(args.report_path);
        if (!out) {
            std::cerr << "ERROR: failed to open report path: "
                      << args.report_path << "\n";
            return 1;
        }
        emit_report(out, metrics, strategy.name(), mm.get_total_pnl(),
                    mm.get_inventory(), cfg.tick_size, loop_count,
                    edge_pretrade, pnl_at_open, pnl_at_close,
                    mm.get_rebates(), mme::risk_state_str(mm.get_risk_state()));
        out.close();
        if (!out) throw std::runtime_error("Failed to write " + args.report_path);
    }
    return 0;
}

}  // namespace

int main(int argc, char* argv[]) try {
    const Args args = parse_args(argc, argv);
    if (mme::same_file(args.tape_path, args.report_path)) {
        throw std::invalid_argument("--report-path must not name the same file as --tape");
    }
    if (args.strategy == "avellaneda-stoikov") {
        AvellanedaStoikovStrategy strategy;
        return run_replay(args, strategy);
    }
    HeuristicStrategy strategy;
    return run_replay(args, strategy);
}
catch (const std::exception& e) {
    std::cerr << "ERROR: " << e.what() << "\n";
    return 1;
}

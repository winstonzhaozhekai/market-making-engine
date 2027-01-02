# Market Making Engine

HFT-style market making simulator built in C++ with deterministic replay, matching/accounting/risk modules, a WebSocket runtime, and a React analytics UI.

## Performance

Order-handling hot path (`MarketMaker::on_market_data`), measured per-event with `std::chrono::steady_clock`, 1,000,000 events on the default Queue-Reactive market, seed 42, `-O3 -march=native -flto`, median of 9 runs:

| Strategy            | p90    | p99    | p99.9   | Throughput     | Wall   |
|---------------------|--------|--------|---------|----------------|--------|
| heuristic           | 42 ns  | 84 ns  | 84 ns   | 3.48 M ev/sec  | 287 ms |
| avellaneda-stoikov  | 83 ns  | 84 ns  | 84 ns   | 3.45 M ev/sec  | 289 ms |

The host clock ticks every ~42 ns (Apple Silicon `mach_absolute_time`), so each latency is a whole number of ticks: 42 ns is one, 83–84 ns two, 125 ns three. p50 is omitted because it is a single tick for both strategies. Throughput includes generating the events.

Hardware: Apple M4 Pro (12-core), 24 GB, macOS 15.6, Apple clang 17. Reproduce:

```bash
cmake --preset release && cmake --build --preset release
./build/release/bench_engine --events 1000000 --seed 42 --strategy heuristic
./build/release/bench_engine --events 1000000 --seed 42 --strategy avellaneda-stoikov
```

## What Is Implemented

- Deterministic simulation config and seeded runs (`--seed`, `--iterations`, per-stage `--feed-latency-*` / `--ack-latency-*` / `--matching-latency-*`, `--latency-seed`)
- Replay mode from event log (`--mode replay --replay <path>`)
- Matching engine with price-time priority, partial/full fills, cancel flow
- Order lifecycle states (`NEW`, `ACKNOWLEDGED`, `PARTIALLY_FILLED`, `FILLED`, `CANCELED`, `REJECTED`, `PENDING_CANCEL`)
- Accounting with realized/unrealized PnL, cost basis, avg entry, maker rebates (`--maker-rebate`, 0 by default), gross/net exposure
- Risk engine with:
  - max net position
  - max notional exposure
  - max drawdown + high-water mark
  - max quote and cancel rates (each quote message is checked against the remaining budget before it is sent)
  - stale market data guard (judged when the next update arrives; off in ITCH replay, where a gap is just a quiet market)
  - max spread guard
  - cooldown-based recovery (a NaN input counts as a breach)
  - reduce-only mode: after a position, notional or drawdown breach, the maker quotes only the side that shrinks its position; any other breach pulls both quotes
  - max loss: a drawdown breach does not recover. The maker reduces to flat, then the kill switch stops it for the rest of the run. A loss counts only while the book is two-sided and within the spread limit, so one bad quote cannot trigger the stop
  - `engage_kill_switch()` / `reset_kill_switch()` for a manual stop, with no CLI or dashboard control yet. Rules keep evaluating while killed, so a reset judges current results, and it measures drawdown from the current PnL
- Strategy interface with:
  - `heuristic` strategy
  - `avellaneda-stoikov` strategy with rolling volatility + OFI estimators, inventory-aware reservation price, dynamic spread, optional toxic-flow pullback
  - Note: on the synthetic Queue-Reactive market, `avellaneda-stoikov` does not trade with its default 5 bp spread floor. The reference price is fixed, so its quotes 1–2 ticks behind the touch are never reached and its once-per-second volatility estimate stays at zero. Evaluate it on a real tape (`bench/itch_replay --strategy avellaneda-stoikov`).
- Performance tooling:
  - benchmark binary (`bench/bench_engine`)
  - latency percentiles (`p50`, `p90`, `p99`, `p99.9`)
  - optional binary logs of market data (`--event-log`) and engine events (`--engine-log`)
- WebSocket runtime robustness:
  - per-session outbound queue + serialized writes
  - session lifecycle cleanup
  - overlap guard for concurrent simulations (opt-in)
  - heartbeat ping + inactivity timeout
  - versioned outbound schema (`schema_version`)
- Frontend analysis UI:
  - run controls (seed, strategy, run length, latency, maker rebate, key risk limits)
  - single-run and queued A/B comparison mode
  - charts for inventory, spread, PnL, drawdown
  - capped/virtualized log view for long runs

## Architecture

![System overview: a driver loop passes each market event from MarketSimulator to MarketMakerT; with the default source, its quotes rest in the same matching engine as the market flow](docs/diagrams/system-overview.png)

- `MarketSimulator`: Generates LOB snapshots/trades, routes simulated aggressive flow into `MatchingEngine`, supports log write/replay.
- `MatchingEngine`: Stores MM resting orders and matches incoming flow with price-time priority.
- `MarketMaker`: Consumes market data, processes fills, marks to market, evaluates risk, and quotes via pluggable strategy.
- `Accounting`: Source of truth for position, cash, cost basis, PnL, rebates, exposures.
- `RiskManager`: Rule engine + state machine (`Normal`, `Warning`, `Breached`, `KillSwitch`).
- `WsSession`/`WebSocketServer`: Per-client simulation sessions and streaming updates.
- `frontend/`: React dashboard for run control and post-trade analytics.

**One market update through the maker**

![Flowchart: book fills, remove own quotes from the book, check the market and the risk rules, then quote, reduce the position or cancel](docs/diagrams/market-update.png)

**Inside the matching engine**

![Price levels in a sorted map, first-in first-out queues of slab-allocated orders, and a hash map that finds an order by id](docs/diagrams/matching-engine.png)

More diagrams: [market sources](docs/diagrams/market-sources.png), [latency model](docs/diagrams/latency-model.png), [risk states](docs/diagrams/risk-states.png), [WebSocket threads](docs/diagrams/websocket-threads.png), [logging and replay](docs/diagrams/logging-replay.png). Each has an HTML source next to it in `docs/diagrams/`.

## Build Requirements

### Backend
- C++20 compiler (Apple clang 16+, GCC 11+, or Clang 15+)
- CMake 3.21+ and Ninja
- vcpkg (manifest mode); `VCPKG_ROOT` exported in your shell. One-time setup:
  ```bash
  git clone https://github.com/microsoft/vcpkg.git "$HOME/vcpkg"
  "$HOME/vcpkg/bootstrap-vcpkg.sh"
  export VCPKG_ROOT="$HOME/vcpkg"   # add to your shell rc
  ```
  Boost (`asio`, `beast`, `system`, `thread`) and GoogleTest are declared in `vcpkg.json` and installed automatically on first configure.

### Frontend
- Node.js + npm

## Build And Run

```bash
cmake --preset release
cmake --build --preset release
```

Other configure presets: `default` (Debug), `asan` (Debug + ASan/UBSan), `ubsan`, `tsan`. Build outputs land in `build/<preset>/`.

### CLI simulator

```bash
./build/release/market_maker_simulator --help
```

Key options:
- `--mode simulate|replay`
- `--strategy heuristic|avellaneda-stoikov`
- `--seed <n>`
- `--iterations <n>`
- `--maker-rebate <dollars per share>`: paid on every fill, since the maker only posts passive quotes. Default 0. PnL includes it, so it also moves the drawdown and can change when the maker is allowed to quote.
- Per-stage latency: `--feed-latency-dist {zero|constant|exponential|lognormal}`, `--feed-latency-mean-ns <int>`, `--feed-latency-stddev-ns <int>`, and the same triplet for `--ack-latency-*` and `--matching-latency-*`. All default to `zero` (byte-equal deterministic-replay path). Mean and stddev may not exceed 100 ms, and a single draw is capped at 1 s, because every update in flight is held in memory.
- `--latency-seed <uint>` — RNG seed for latency draws, independent from `--seed`
- `--event-log <path>`
- `--replay <path>`
- `--engine-log <path>`
- `--quiet`

Example deterministic run (all latencies zero — byte-equal replay path):

```bash
./build/release/market_maker_simulator --strategy heuristic --seed 42 --iterations 1000 --quiet
```

The same seed repeats a run exactly on one machine. Across C++ standard libraries (Clang/libc++ on macOS, GCC/libstdc++ on Linux), compare only the default Queue-Reactive mode without lognormal latency: `--lob-model legacy` and lognormal latency give different numbers, because the standard does not fix how its distributions turn random bits into values.

Event log + replay:

```bash
./build/release/market_maker_simulator --seed 7 --iterations 1000 --event-log /tmp/mm.log --quiet
./build/release/market_maker_simulator --mode replay --replay /tmp/mm.log --iterations 1000 --quiet
```

Replay plays back the recorded run and must use the strategy and maker rebate that recorded it. It assumes zero latency: logs recorded with any non-zero latency, and latency flags passed in replay mode, are refused. A log ends with a record of how many events the recorder dropped; replay refuses a log that dropped any or lacks that record (an interrupted recording), and logs from older format versions. `--engine-log` may not name the replay input or the event log.

The CLI closes both binary logs before printing the summary and exits with an error if either writer failed or dropped records. At the end of a latency run, fill totals, inventory and risk include executions whose reports were still in flight. The last observed external book supplies the mark. Orders still on their way to the exchange never land.

Add feed latency (lognormal, 50 µs mean, 25 µs stddev) on the legacy random-walk book to see the fill rate degrade (400 fills without latency, 285 with it on macOS). On the default Queue-Reactive market, fills do not fall steadily with latency:

```bash
./build/release/market_maker_simulator --strategy heuristic --seed 42 --iterations 100000 --lob-model legacy \
    --feed-latency-dist lognormal --feed-latency-mean-ns 50000 --feed-latency-stddev-ns 25000 \
    --latency-seed 0xC0FFEE --quiet
```

### WebSocket server + frontend

1. Start server (port `8080`, this machine only; from another machine use `ssh -L 8080:localhost:8080 <host>`):

```bash
./build/release/WebSocketServer
```

2. Start frontend:

```bash
cd frontend
npm install
npm start
```

3. Open `http://localhost:3000`

## WebSocket Protocol (Current)

Inbound commands:
- `run_simulation`
- `stop_simulation`
- `enable_overlap` / `disable_overlap`
- `set_seed:<uint32>`
- `set_iterations:<int>`
- `set_strategy:heuristic|avellaneda-stoikov`
- Per-stage latency — for each of `feed`, `ack`, `matching`:
  - `set_{stage}_latency_dist:zero|constant|exponential|lognormal`
  - `set_{stage}_latency_mean_ns:<int64>`
  - `set_{stage}_latency_stddev_ns:<int64>`
- `set_latency_seed:<uint32>`
- `set_max_net_position:<int>`
- `set_max_notional_exposure:<double>`
- `set_max_drawdown:<double>`
- `set_maker_rebate:<double>`

Outbound message types (all include `schema_version`):
- `status`
- `error`
- `simulation_update` with top-of-book/trades plus metrics (PnL, rebates, drawdown, exposure, fills, throughput, risk state, strategy)

## Tests

Run the C++ tests and the replay CSV integration test (Python 3) via CTest:

```bash
ctest --preset release
```

Or under sanitizers:

```bash
ctest --preset asan
ctest --preset ubsan
```

Test binaries (`build/<preset>/tests/`):
- `test_determinism`
- `test_matching_engine`
- `test_accounting`
- `test_risk_manager`
- `test_strategy_behavior`
- `test_ws_protocol`

## Benchmarking

```bash
cmake --build --preset release --target bench_engine
./build/release/bench_engine --events 1000000 --seed 42 --strategy heuristic
./build/release/bench_engine --events 1000000 --seed 42 --strategy avellaneda-stoikov
```

Flags:
- `--events <n>`: number of market-data events to drive (default 10000)
- `--seed <n>`: simulator seed (default 42)
- `--strategy heuristic|avellaneda-stoikov`: strategy under test (default `heuristic`)

The harness measures `MarketMaker::on_market_data` per-event with `std::chrono::steady_clock`, suppresses MarketMaker stdout inside the timed region, and reports min/p50/p90/p99/p99.9/max plus wall-time throughput. See the **Performance** section above for representative numbers.

To measure moving a resting quote between price levels, run `bench_matching` and read the `matching_reprice_order` section. On Linux, the suite also records hardware counters and a flamegraph.

```bash
./scripts/run_bench_suite.sh --tape data/itch/10302019.NASDAQ_ITCH50 --symbol AAPL
```

In ITCH replay, the maker sees one update per exchange timestamp: all of the symbol's messages that share it (for example every leg of a sweep) apply before the strategy runs. Each recorded execution debits its named historical order. Trade prints use the recorded size and time, with prices rounded to the nearest positive tick on the configured grid. A simulated quote ahead in price/time priority can fill on a standard order execution (`E`). A historical add or replace that locks or crosses simulated quotes fills them first, in price/time order at the quotes' own prices, up to its displayed size; what is left of a crossed quote is withdrawn, and the historical order still rests in full (no market impact). These fills print no tape trade. A trading halt (`H`, or a Nasdaq operational halt `h`) pulls simulated quotes and rejects new ones until trading resumes; the reopening cross is not modelled. In latency simulations, a cancel or replace of an order already at the exchange lands after the ack delay. Replaces carry the order's new total quantity, so shares that executed meanwhile count against it (FIX/OUCH semantics). Fills, rejects and cancel confirmations return in order after the execution-report delay; the maker keeps a cancelled order as exposure and requotes that side only after its final report.

Halt and resume transitions produce an update at their exchange timestamp even when no orders arrive. Messages at the same timestamp still share one update. `itch_replay` rejects a `--report-path` that points to the input tape, including through a link.

The replay CSV uses exchange nanoseconds since midnight. PnL is sampled every second, inventory every 100 ms, and both traces include the final event. The midpoint, PnL marks and markouts use the book without the maker's own quotes; an empty midpoint means that book was one-sided. Fill rate counts executions per accepted new quote or amendment, including partial executions. The 100 ms and 1 s markouts use the midpoint in effect at each horizon and exclude horizons with missing prices or beyond the tape. `final_total_pnl` includes `rebates` (set with `--maker-rebate`), and `risk_state` is the state at the end of the tape. `edge_pretrade_dollars` sums each fill against the midpoint just before the update that filled it. `pnl_premarket`, `pnl_rth` and `pnl_postmarket` split PnL at 09:30 and 16:00 ET.

## Repository Map

- `market_maker_simulator.cpp`: CLI entrypoint
- `MarketSimulator.*`: event generation + replay
- `MatchingEngine.*`: order matching
- `MarketMaker.*`: quoting/fill handling/risk+accounting integration
- `include/Accounting.h`: accounting model
- `include/RiskManager.h` + `RiskManager.cpp`: risk engine
- `include/Strategy.h`, `include/HeuristicStrategy.h`, `strategies/AvellanedaStoikovStrategy.*`
- `WsSession.cpp`, `include/WsSession.h`, `WebSocketServer.cpp`: WS runtime
- `bench/bench_engine.cpp`: benchmark harness
- `tests/`: unit/integration tests
- `frontend/`: React analysis dashboard

## License

MIT (`LICENSE`)

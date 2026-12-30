#include "include/WsSession.h"

#include <algorithm>
#include <cmath>
#include <exception>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string_view>

#include "MarketDataEvent.h"
#include "MarketMaker.h"
#include "MarketSimulator.h"
#include "include/HeuristicStrategy.h"
#include "include/SimulationConfig.h"
#include "strategies/AvellanedaStoikovStrategy.h"

namespace {

std::string trim_copy(const std::string& input) {
    const std::string whitespace = " \t\r\n";
    const auto begin = input.find_first_not_of(whitespace);
    if (begin == std::string::npos) {
        return "";
    }
    const auto end = input.find_last_not_of(whitespace);
    return input.substr(begin, end - begin + 1);
}

std::string json_escape(std::string_view input) {
    std::string out;
    out.reserve(input.size() + 8);
    for (char c : input) {
        switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                out += c;
                break;
        }
    }
    return out;
}

const char* side_to_string(Side side) {
    return side == Side::BUY ? "BUY" : "SELL";
}

} // namespace

namespace wsproto {

ClientCommand parse_command(const std::string& message) {
    const std::string command = trim_copy(message);
    if (command == "run_simulation") {
        return ClientCommand::RunSimulation;
    }
    if (command == "stop_simulation") {
        return ClientCommand::StopSimulation;
    }
    if (command == "enable_overlap" || command == "set_allow_overlap:true") {
        return ClientCommand::EnableOverlap;
    }
    if (command == "disable_overlap" || command == "set_allow_overlap:false") {
        return ClientCommand::DisableOverlap;
    }
    return ClientCommand::Unknown;
}

CommandAction apply_command(SessionProtocolState& state, ClientCommand command) {
    switch (command) {
        case ClientCommand::RunSimulation:
            if (state.simulation_active && !state.allow_overlap) {
                return CommandAction::RejectOverlap;
            }
            state.simulation_active = true;
            return CommandAction::StartSimulation;
        case ClientCommand::StopSimulation:
            if (!state.simulation_active) {
                return CommandAction::Noop;
            }
            state.simulation_active = false;
            return CommandAction::StopSimulation;
        case ClientCommand::EnableOverlap:
            state.allow_overlap = true;
            return CommandAction::Noop;
        case ClientCommand::DisableOverlap:
            state.allow_overlap = false;
            return CommandAction::Noop;
        case ClientCommand::Unknown:
            return CommandAction::Noop;
    }
    return CommandAction::Noop;
}

bool enqueue_outbound(OutboundQueueState& state, std::string message, bool must_deliver) {
    if (state.queue.size() >= state.max_queue_size) {
        if (!must_deliver) {
            ++state.dropped_count;
            return false;
        }
        const std::size_t min_keep = state.write_in_progress ? 1u : 0u;
        if (state.queue.size() > min_keep &&
            state.queue.back().find("\"is_final\":false") != std::string::npos) {
            state.queue.pop_back();
            ++state.dropped_count;
        }
    }
    state.queue.push_back(std::move(message));
    if (state.write_in_progress) {
        return false;
    }
    state.write_in_progress = true;
    return true;
}

bool complete_outbound_write(OutboundQueueState& state) {
    if (!state.queue.empty()) {
        state.queue.pop_front();
    }
    if (state.queue.empty()) {
        state.write_in_progress = false;
        return false;
    }
    return true;
}

} // namespace wsproto

WsSession::WsSession(tcp::socket&& socket, WsSessionConfig config, CloseCallback on_close)
    : ws_(std::move(socket)),
      executor_(ws_.get_executor()),
      config_(config),
      on_close_(std::move(on_close)),
      allow_overlapping_(config.allow_overlapping_simulations),
      last_activity_(std::chrono::steady_clock::now()),
      heartbeat_timer_(executor_),
      inactivity_timer_(executor_),
      next_strategy_name_(config.strategy_name.empty() ? "heuristic" : config.strategy_name) {
    next_simulation_config_.iterations = config_.simulation_iterations;
    next_simulation_config_.seed = config_.simulation_seed;
    next_simulation_config_.lob_seed = config_.simulation_seed;
    next_simulation_config_.quiet = true;
}

WsSession::~WsSession() {
    request_stop_all_simulations();
}

void WsSession::start() {
    net::dispatch(executor_, [self = shared_from_this()] {
        self->ws_.set_option(websocket::stream_base::timeout::suggested(boost::beast::role_type::server));
        self->ws_.set_option(websocket::stream_base::decorator(
            [](websocket::response_type& res) {
                res.set(boost::beast::http::field::server, "market-making-engine");
            }));

        self->ws_.async_accept([self](boost::beast::error_code ec) {
            self->on_accept(ec);
        });
    });
}

void WsSession::stop() {
    net::post(executor_, [self = shared_from_this()] {
        self->stop_with_reason("session_stop");
    });
}

void WsSession::on_accept(boost::beast::error_code ec) {
    if (ec) {
        stop_with_reason("accept_error:" + ec.message());
        return;
    }

    ws_.control_callback([weak_self = weak_from_this()](websocket::frame_type kind, boost::beast::string_view) {
        if (kind == websocket::frame_type::ping ||
            kind == websocket::frame_type::pong ||
            kind == websocket::frame_type::close) {
            if (auto self = weak_self.lock()) {
                self->last_activity_ = std::chrono::steady_clock::now();
            }
        }
    });

    last_activity_ = std::chrono::steady_clock::now();
    enqueue_outbound_message(make_status_json("connected", "session_ready"), true);
    start_heartbeat();
    start_inactivity_check();
    do_read();
}

void WsSession::do_read() {
    ws_.async_read(read_buffer_, [self = shared_from_this()](boost::beast::error_code ec, std::size_t bytes_transferred) {
        self->on_read(ec, bytes_transferred);
    });
}

void WsSession::on_read(boost::beast::error_code ec, std::size_t bytes_transferred) {
    if (ec) {
        stop_with_reason("read_error:" + ec.message());
        return;
    }

    const std::string message = boost::beast::buffers_to_string(read_buffer_.data());
    read_buffer_.consume(bytes_transferred);
    last_activity_ = std::chrono::steady_clock::now();

    handle_command(message);
    if (!stopping_) {
        do_read();
    }
}

void WsSession::handle_command(const std::string& message) {
    cleanup_finished_simulations();

    const std::string command_text = trim_copy(message);
    if (handle_set_command(command_text)) {
        return;
    }

    const wsproto::ClientCommand command = wsproto::parse_command(command_text);
    if (command == wsproto::ClientCommand::Unknown) {
        enqueue_outbound_message(make_error_json("unknown_command"), true);
        return;
    }

    if (command == wsproto::ClientCommand::RunSimulation) {
        if (const std::string err = validate_simulation_config(next_simulation_config_);
            !err.empty()) {
            enqueue_outbound_message(make_error_json("invalid_simulation_config:" + err), true);
            return;
        }
    }

    wsproto::SessionProtocolState state;
    state.simulation_active = has_active_simulation();
    state.allow_overlap = allow_overlapping_;

    const wsproto::CommandAction action = wsproto::apply_command(state, command);
    allow_overlapping_ = state.allow_overlap;

    if (command == wsproto::ClientCommand::EnableOverlap) {
        enqueue_outbound_message(make_status_json("ok", "overlap_enabled"), true);
        return;
    }
    if (command == wsproto::ClientCommand::DisableOverlap) {
        enqueue_outbound_message(make_status_json("ok", "overlap_disabled"), true);
        return;
    }

    if (action == wsproto::CommandAction::RejectOverlap) {
        enqueue_outbound_message(make_error_json("simulation_already_running"), true);
        return;
    }

    if (action == wsproto::CommandAction::StopSimulation) {
        request_stop_all_simulations();
        enqueue_outbound_message(make_status_json("stopped", "simulation_stopped"), true);
        return;
    }

    if (action == wsproto::CommandAction::StartSimulation) {
        const int run_id = start_simulation_task();
        enqueue_outbound_message(make_status_json("started", "simulation_started", run_id), true);
    }
}

bool WsSession::handle_set_command(const std::string& message) {
    if (message == "set_allow_overlap:true" || message == "set_allow_overlap:false") {
        return false;
    }

    auto extract_value = [&message](const char* prefix, std::string& value) {
        const std::string key(prefix);
        if (message.rfind(key, 0) != 0) {
            return false;
        }
        value = message.substr(key.size());
        return true;
    };

    auto parse_int = [](const std::string& raw, int& out) {
        std::size_t idx = 0;
        try {
            const long long value = std::stoll(raw, &idx);
            if (idx != raw.size()) {
                return false;
            }
            if (value < std::numeric_limits<int>::min() || value > std::numeric_limits<int>::max()) {
                return false;
            }
            out = static_cast<int>(value);
            return true;
        } catch (const std::exception&) {
            return false;
        }
    };

    auto parse_uint32 = [](const std::string& raw, uint32_t& out) {
        std::size_t idx = 0;
        try {
            const unsigned long long value = std::stoull(raw, &idx);
            if (idx != raw.size() || value > std::numeric_limits<uint32_t>::max()) {
                return false;
            }
            out = static_cast<uint32_t>(value);
            return true;
        } catch (const std::exception&) {
            return false;
        }
    };

    auto parse_double = [](const std::string& raw, double& out) {
        std::size_t idx = 0;
        try {
            out = std::stod(raw, &idx);
            return idx == raw.size() && std::isfinite(out);
        } catch (const std::exception&) {
            return false;
        }
    };

    auto parse_int64 = [](const std::string& raw, std::int64_t& out) {
        std::size_t idx = 0;
        try {
            const long long value = std::stoll(raw, &idx);
            if (idx != raw.size()) {
                return false;
            }
            out = static_cast<std::int64_t>(value);
            return true;
        } catch (const std::exception&) {
            return false;
        }
    };

    auto parse_latency_dist = [](const std::string& raw,
                                 mme::LatencyDistribution& out) {
        if (raw == "zero")        { out = mme::LatencyDistribution::Zero;        return true; }
        if (raw == "constant")    { out = mme::LatencyDistribution::Constant;    return true; }
        if (raw == "exponential") { out = mme::LatencyDistribution::Exponential; return true; }
        if (raw == "lognormal")   { out = mme::LatencyDistribution::LogNormal;   return true; }
        return false;
    };

    auto send_config_ack = [this](const std::string& key, const std::string& value) {
        enqueue_outbound_message(make_status_json("ok", "config_updated:" + key + "=" + value), true);
    };

    std::string value;
    if (extract_value("set_seed:", value)) {
        uint32_t seed = 0;
        if (!parse_uint32(value, seed)) {
            enqueue_outbound_message(make_error_json("invalid_seed"), true);
            return true;
        }
        next_simulation_config_.seed = seed;
        if (!lob_seed_overridden_) {
            next_simulation_config_.lob_seed = seed;
        }
        send_config_ack("seed", value);
        return true;
    }

    if (extract_value("set_lob_seed:", value)) {
        uint32_t lob_seed = 0;
        if (!parse_uint32(value, lob_seed)) {
            enqueue_outbound_message(make_error_json("invalid_lob_seed"), true);
            return true;
        }
        next_simulation_config_.lob_seed = lob_seed;
        lob_seed_overridden_ = true;
        send_config_ack("lob_seed", value);
        return true;
    }

    if (extract_value("set_iterations:", value)) {
        int iterations = 0;
        if (!parse_int(value, iterations) || iterations <= 0) {
            enqueue_outbound_message(make_error_json("invalid_iterations"), true);
            return true;
        }
        next_simulation_config_.iterations = iterations;
        send_config_ack("iterations", value);
        return true;
    }

    // Per-stage latency. Each stage takes a distribution kind, a mean,
    // and a stddev (only consulted by LogNormal). The frontend's single
    // legacy "latency" slider now drives `set_feed_latency_mean_ns`.
    auto handle_stage_mean = [&](const char* prefix,
                                 mme::StageLatencyConfig& cfg,
                                 const char* err) {
        std::int64_t v = 0;
        if (!parse_int64(value, v) || v < 0) {
            enqueue_outbound_message(make_error_json(err), true);
            return;
        }
        cfg.mean_ns = v;
        send_config_ack(prefix, value);
    };
    auto handle_stage_stddev = [&](const char* prefix,
                                   mme::StageLatencyConfig& cfg,
                                   const char* err) {
        std::int64_t v = 0;
        if (!parse_int64(value, v) || v < 0) {
            enqueue_outbound_message(make_error_json(err), true);
            return;
        }
        cfg.stddev_ns = v;
        send_config_ack(prefix, value);
    };
    auto handle_stage_dist = [&](const char* prefix,
                                 mme::StageLatencyConfig& cfg,
                                 const char* err) {
        mme::LatencyDistribution d;
        if (!parse_latency_dist(value, d)) {
            enqueue_outbound_message(make_error_json(err), true);
            return;
        }
        cfg.kind = d;
        send_config_ack(prefix, value);
    };

    if (extract_value("set_feed_latency_mean_ns:", value)) {
        handle_stage_mean("feed_latency_mean_ns",
                          next_simulation_config_.feed_latency,
                          "invalid_feed_latency_mean_ns");
        return true;
    }
    if (extract_value("set_feed_latency_stddev_ns:", value)) {
        handle_stage_stddev("feed_latency_stddev_ns",
                            next_simulation_config_.feed_latency,
                            "invalid_feed_latency_stddev_ns");
        return true;
    }
    if (extract_value("set_feed_latency_dist:", value)) {
        handle_stage_dist("feed_latency_dist",
                          next_simulation_config_.feed_latency,
                          "invalid_feed_latency_dist");
        return true;
    }
    if (extract_value("set_ack_latency_mean_ns:", value)) {
        handle_stage_mean("ack_latency_mean_ns",
                          next_simulation_config_.ack_latency,
                          "invalid_ack_latency_mean_ns");
        return true;
    }
    if (extract_value("set_ack_latency_stddev_ns:", value)) {
        handle_stage_stddev("ack_latency_stddev_ns",
                            next_simulation_config_.ack_latency,
                            "invalid_ack_latency_stddev_ns");
        return true;
    }
    if (extract_value("set_ack_latency_dist:", value)) {
        handle_stage_dist("ack_latency_dist",
                          next_simulation_config_.ack_latency,
                          "invalid_ack_latency_dist");
        return true;
    }
    if (extract_value("set_matching_latency_mean_ns:", value)) {
        handle_stage_mean("matching_latency_mean_ns",
                          next_simulation_config_.matching_latency,
                          "invalid_matching_latency_mean_ns");
        return true;
    }
    if (extract_value("set_matching_latency_stddev_ns:", value)) {
        handle_stage_stddev("matching_latency_stddev_ns",
                            next_simulation_config_.matching_latency,
                            "invalid_matching_latency_stddev_ns");
        return true;
    }
    if (extract_value("set_matching_latency_dist:", value)) {
        handle_stage_dist("matching_latency_dist",
                          next_simulation_config_.matching_latency,
                          "invalid_matching_latency_dist");
        return true;
    }
    if (extract_value("set_latency_seed:", value)) {
        std::uint32_t seed_v = 0;
        if (!parse_uint32(value, seed_v)) {
            enqueue_outbound_message(make_error_json("invalid_latency_seed"), true);
            return true;
        }
        next_simulation_config_.latency_seed = seed_v;
        send_config_ack("latency_seed", value);
        return true;
    }

    if (extract_value("set_strategy:", value)) {
        if (value != "heuristic" && value != "avellaneda-stoikov") {
            enqueue_outbound_message(make_error_json("invalid_strategy"), true);
            return true;
        }
        next_strategy_name_ = value;
        send_config_ack("strategy", value);
        return true;
    }

    if (extract_value("set_max_net_position:", value)) {
        int max_net_position = 0;
        if (!parse_int(value, max_net_position) || max_net_position <= 0) {
            enqueue_outbound_message(make_error_json("invalid_max_net_position"), true);
            return true;
        }
        next_risk_config_.max_net_position = max_net_position;
        send_config_ack("max_net_position", value);
        return true;
    }

    if (extract_value("set_max_notional_exposure:", value)) {
        double max_notional = 0.0;
        if (!parse_double(value, max_notional) || max_notional <= 0.0) {
            enqueue_outbound_message(make_error_json("invalid_max_notional_exposure"), true);
            return true;
        }
        next_risk_config_.max_notional_exposure = max_notional;
        send_config_ack("max_notional_exposure", value);
        return true;
    }

    if (extract_value("set_max_drawdown:", value)) {
        double max_drawdown = 0.0;
        if (!parse_double(value, max_drawdown) || max_drawdown <= 0.0) {
            enqueue_outbound_message(make_error_json("invalid_max_drawdown"), true);
            return true;
        }
        next_risk_config_.max_drawdown = max_drawdown;
        send_config_ack("max_drawdown", value);
        return true;
    }

    if (extract_value("set_maker_rebate:", value)) {
        double maker_rebate = 0.0;
        if (!parse_double(value, maker_rebate) || maker_rebate < 0.0) {
            enqueue_outbound_message(make_error_json("invalid_maker_rebate"), true);
            return true;
        }
        next_maker_rebate_ = maker_rebate;
        send_config_ack("maker_rebate", value);
        return true;
    }

    if (message.rfind("set_", 0) == 0) {
        enqueue_outbound_message(make_error_json("unknown_set_command"), true);
        return true;
    }

    return false;
}

void WsSession::enqueue_outbound_message(std::string message, bool must_deliver) {
    net::post(
        executor_,
        [self = shared_from_this(), message = std::move(message), must_deliver]() mutable {
            if (self->stopping_) {
                return;
            }
            const uint64_t before = self->outbound_.dropped_count;
            if (wsproto::enqueue_outbound(self->outbound_, std::move(message), must_deliver)) {
                self->do_write();
            }
            // Operator-visible drop notification: log to stderr exactly once
            // per overflow burst. Cleared in `complete_outbound_write` when
            // queue drains below half (low-watermark), so a re-overflow logs
            // again. Client-side notification is intentionally NOT emitted
            // here — injecting an error message into a saturated queue would
            // either be dropped itself or extend the overflow window.
            if (self->outbound_.dropped_count > before &&
                !self->outbound_overflow_logged_) {
                self->outbound_overflow_logged_ = true;
                std::cerr << "[WsSession] outbound queue saturated (cap="
                          << self->outbound_.max_queue_size
                          << "); dropping new updates. total_dropped="
                          << self->outbound_.dropped_count << "\n";
            }
        });
}

void WsSession::do_write() {
    if (outbound_.queue.empty()) {
        outbound_.write_in_progress = false;
        return;
    }

    ws_.text(true);
    const std::string& message = outbound_.queue.front();
    ws_.async_write(
        net::buffer(message),
        [self = shared_from_this()](boost::beast::error_code ec, std::size_t) {
            self->on_write(ec);
        });
}

void WsSession::on_write(boost::beast::error_code ec) {
    if (ec) {
        stop_with_reason("write_error:" + ec.message());
        return;
    }

    // Low-watermark reset: once the queue drains to below half capacity,
    // re-arm the operator-side overflow log so a subsequent overflow burst
    // produces a fresh stderr line instead of being silently coalesced with
    // the previous one.
    if (outbound_overflow_logged_ &&
        outbound_.queue.size() <= outbound_.max_queue_size / 2) {
        outbound_overflow_logged_ = false;
    }

    if (wsproto::complete_outbound_write(outbound_)) {
        do_write();
    }
}

void WsSession::start_heartbeat() {
    heartbeat_timer_.expires_after(config_.heartbeat_interval);
    heartbeat_timer_.async_wait([self = shared_from_this()](boost::beast::error_code ec) {
        self->on_heartbeat(ec);
    });
}

void WsSession::on_heartbeat(boost::beast::error_code ec) {
    if (ec || stopping_) {
        return;
    }

    ws_.async_ping({}, [self = shared_from_this()](boost::beast::error_code ping_ec) {
        if (ping_ec) {
            if (ping_ec != net::error::operation_aborted &&
                ping_ec != websocket::error::closed) {
                self->stop_with_reason("ping_error:" + ping_ec.message());
            }
            return;
        }
        self->start_heartbeat();
    });
}

void WsSession::start_inactivity_check() {
    inactivity_timer_.expires_after(config_.heartbeat_interval);
    inactivity_timer_.async_wait([self = shared_from_this()](boost::beast::error_code ec) {
        self->on_inactivity_check(ec);
    });
}

void WsSession::on_inactivity_check(boost::beast::error_code ec) {
    if (ec || stopping_) {
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    if (now - last_activity_ > config_.inactivity_timeout) {
        stop_with_reason("inactivity_timeout");
        return;
    }

    start_inactivity_check();
}

int WsSession::start_simulation_task() {
    ++run_counter_;
    const int run_id = run_counter_;
    SimulationConfig sim_cfg = next_simulation_config_;
    sim_cfg.mode = SimulationMode::Simulate;
    sim_cfg.event_log_path.clear();
    sim_cfg.replay_log_path.clear();
    sim_cfg.quiet = true;
    const RiskConfig risk_cfg = next_risk_config_;
    const std::string strategy_name = next_strategy_name_;
    const double maker_rebate = next_maker_rebate_;

    auto task = std::make_shared<SimulationTask>();
    {
        std::lock_guard<std::mutex> lock(simulation_mutex_);
        simulation_tasks_.push_back(task);
    }

    task->worker = std::thread([weak_self = weak_from_this(), task, run_id, sim_cfg, risk_cfg, strategy_name, maker_rebate] {
        if (auto self = weak_self.lock()) {
            self->run_simulation(task, run_id, sim_cfg, risk_cfg, strategy_name, maker_rebate);
        } else {
            task->done.store(true, std::memory_order_release);
        }
    });

    return run_id;
}

void WsSession::run_simulation(
    const std::shared_ptr<SimulationTask>& task,
    int run_id,
    SimulationConfig sim_cfg,
    RiskConfig risk_cfg,
    std::string strategy_name,
    double maker_rebate) {
    try {
        std::unique_ptr<Strategy> strategy;
        if (strategy_name == "avellaneda-stoikov") {
            strategy = std::make_unique<AvellanedaStoikovStrategy>();
        } else {
            strategy = std::make_unique<HeuristicStrategy>();
        }
        MarketSimulator simulator(sim_cfg);
        MarketMaker mm(simulator.instrument_meta(), risk_cfg, std::move(strategy), nullptr, maker_rebate);

        // Coalesce chart snapshots to <= 1,000 intermediate frames per run so
        // multi-thousand-step runs do not flood the Asio executor, while
        // accumulating recent trades across skipped steps so UI trade logs
        // stay complete (matching App.js's 5,000-trade cap).
        constexpr std::size_t kMaxPendingTrades = 5000;
        const int emit_stride = 1 + (sim_cfg.iterations - 1) / 1000;  // ceil, so <= 1,000 frames
        std::vector<Trade> pending_trades;

        const auto wall_start = std::chrono::steady_clock::now();
        int processed = 0;
        MarketDataEvent last_md;
        bool has_last_md = false;

        for (int iteration = 0; iteration < sim_cfg.iterations; ++iteration) {
            if (stop_requested_.load(std::memory_order_acquire) ||
                task->stop_requested.load(std::memory_order_acquire)) {
                break;
            }

            MarketDataEvent md;
            try {
                md = simulator.generate_event();
            } catch (const std::out_of_range&) {
                break;
            }

            mm.on_market_data(md, simulator);

            ++processed;
            for (const auto& t : md.trades) {
                pending_trades.push_back(t);
            }
            if (pending_trades.size() > kMaxPendingTrades) {
                pending_trades.erase(
                    pending_trades.begin(),
                    pending_trades.begin() + static_cast<std::ptrdiff_t>(
                        pending_trades.size() - kMaxPendingTrades));
            }
            last_md = md;
            has_last_md = true;

            if ((iteration + 1) % emit_stride == 0) {
                const auto iter_end = std::chrono::steady_clock::now();
                const double elapsed_ms =
                    std::chrono::duration_cast<std::chrono::duration<double, std::milli>>(
                        iter_end - wall_start).count();
                const double avg_iteration_ms =
                    processed == 0 ? 0.0 : elapsed_ms / static_cast<double>(processed);
                const double throughput_eps =
                    elapsed_ms <= 0.0 ? 0.0 : (1000.0 * static_cast<double>(processed) / elapsed_ms);
                md.trades = std::move(pending_trades);
                pending_trades.clear();
                enqueue_outbound_message(
                    make_update_json(
                        md,
                        simulator.instrument_meta(),
                        iteration,
                        run_id,
                        false,
                        mm,
                        elapsed_ms,
                        avg_iteration_ms,
                        processed,
                        throughput_eps));
            }
        }

        mm.settle(simulator);
        const auto wall_end = std::chrono::steady_clock::now();
        const double total_runtime_ms =
            std::chrono::duration_cast<std::chrono::duration<double, std::milli>>(wall_end - wall_start).count();
        const double avg_iteration_ms = processed == 0 ? 0.0 : total_runtime_ms / static_cast<double>(processed);
        const double final_throughput_eps =
            total_runtime_ms <= 0.0 ? 0.0 : (1000.0 * static_cast<double>(processed) / total_runtime_ms);

        MarketDataEvent final_md;
        if (has_last_md) {
            final_md = last_md;
            final_md.trades = std::move(pending_trades);
        }
        enqueue_outbound_message(make_update_json(
            final_md,
            simulator.instrument_meta(),
            processed == 0 ? 0 : processed - 1,
            run_id,
            true,
            mm,
            total_runtime_ms,
            avg_iteration_ms,
            processed,
            final_throughput_eps), true);
    } catch (const std::exception& ex) {
        enqueue_outbound_message(make_error_json(std::string("simulation_error:") + ex.what()), true);
    }

    task->done.store(true, std::memory_order_release);

    net::post(
        executor_,
        [self = shared_from_this()] {
            self->cleanup_finished_simulations();
        });
}

void WsSession::request_stop_all_simulations() {
    std::vector<std::shared_ptr<SimulationTask>> tasks;
    {
        std::lock_guard<std::mutex> lock(simulation_mutex_);
        tasks = simulation_tasks_;
    }

    for (const auto& task : tasks) {
        task->stop_requested.store(true, std::memory_order_release);
    }
    for (const auto& task : tasks) {
        if (task->worker.joinable()) {
            task->worker.join();
        }
        task->done.store(true, std::memory_order_release);
    }

    {
        std::lock_guard<std::mutex> lock(simulation_mutex_);
        simulation_tasks_.clear();
    }
}

bool WsSession::has_active_simulation() const {
    std::lock_guard<std::mutex> lock(simulation_mutex_);
    return std::any_of(simulation_tasks_.begin(), simulation_tasks_.end(), [](const auto& task) {
        return !task->done.load(std::memory_order_acquire);
    });
}

void WsSession::cleanup_finished_simulations() {
    std::vector<std::shared_ptr<SimulationTask>> finished;
    {
        std::lock_guard<std::mutex> lock(simulation_mutex_);
        auto it = simulation_tasks_.begin();
        while (it != simulation_tasks_.end()) {
            if ((*it)->done.load(std::memory_order_acquire)) {
                finished.push_back(*it);
                it = simulation_tasks_.erase(it);
            } else {
                ++it;
            }
        }
    }

    for (const auto& task : finished) {
        if (task->worker.joinable()) {
            task->worker.join();
        }
    }
}

void WsSession::stop_with_reason(const std::string& reason) {
    if (stopping_) {
        return;
    }
    stopping_ = true;
    stop_requested_.store(true, std::memory_order_release);
    heartbeat_timer_.cancel();
    inactivity_timer_.cancel();

    (void)reason;
    request_stop_all_simulations();

    if (!ws_.is_open()) {
        notify_closed();
        return;
    }

    ws_.async_close(
        websocket::close_code::normal,
        [self = shared_from_this()](boost::beast::error_code) {
            self->notify_closed();
        });
}

void WsSession::notify_closed() {
    if (close_notified_) {
        return;
    }
    close_notified_ = true;
    if (on_close_) {
        on_close_(shared_from_this());
    }
}

std::string WsSession::make_status_json(const std::string& status, const std::string& message, int run_id) const {
    std::ostringstream out;
    out << "{\"schema_version\":" << config_.schema_version
        << ",\"type\":\"status\""
        << ",\"status\":\"" << json_escape(status) << "\""
        << ",\"message\":\"" << json_escape(message) << "\"";
    if (run_id >= 0) {
        out << ",\"run_id\":" << run_id;
    }
    out << "}";
    return out.str();
}

std::string WsSession::make_error_json(const std::string& message) const {
    std::ostringstream out;
    out << "{\"schema_version\":" << config_.schema_version
        << ",\"type\":\"error\""
        << ",\"message\":\"" << json_escape(message) << "\"}";
    return out.str();
}

std::string WsSession::make_update_json(
    const MarketDataEvent& md,
    const Instrument& instrument,
    int iteration,
    int run_id,
    bool is_final,
    const MarketMaker& mm,
    double total_runtime_ms,
    double average_iteration_ms,
    int processed_iterations,
    double throughput_eps) const {
    // JSON boundary: convert tick-denominated prices to dollars on the way out.
    std::ostringstream out;
    out << std::setprecision(std::numeric_limits<double>::max_digits10);
    out << "{\"schema_version\":" << config_.schema_version
        << ",\"type\":\"simulation_update\""
        << ",\"run_id\":" << run_id
        << ",\"iteration\":" << iteration
        << ",\"is_final\":" << (is_final ? "true" : "false")
        << ",\"best_bid_price\":" << instrument.to_price(md.best_bid_price)
        << ",\"best_ask_price\":" << instrument.to_price(md.best_ask_price)
        << ",\"spread\":" << instrument.to_price(md.best_ask_price - md.best_bid_price)
        << ",\"trades\":[";

    for (std::size_t i = 0; i < md.trades.size(); ++i) {
        const auto& trade = md.trades[i];
        out << "{\"price\":" << instrument.to_price(trade.price)
            << ",\"size\":" << trade.size
            << ",\"side\":\"" << side_to_string(trade.aggressor_side) << "\"}";
        if (i + 1 < md.trades.size()) {
            out << ",";
        }
    }
    out << "]";

    out << ",\"metrics\":{"
        << "\"total_iterations\":" << processed_iterations
        << ",\"total_runtime\":" << total_runtime_ms
        << ",\"average_iteration_time\":" << average_iteration_ms
        << ",\"throughput_eps\":" << throughput_eps
        << ",\"inventory\":" << mm.get_inventory()
        << ",\"cash\":" << mm.get_cash()
        << ",\"mark_price\":" << mm.get_mark_price()
        << ",\"realized_pnl\":" << mm.get_realized_pnl()
        << ",\"unrealized_pnl\":" << mm.get_unrealized_pnl()
        << ",\"total_pnl\":" << mm.get_total_pnl()
        << ",\"fees\":" << mm.get_fees()
        << ",\"rebates\":" << mm.get_rebates()
        << ",\"avg_entry_price\":" << mm.get_avg_entry_price()
        << ",\"gross_exposure\":" << mm.get_gross_exposure()
        << ",\"net_exposure\":" << mm.get_net_exposure()
        << ",\"inventory_skew\":" << mm.get_inventory_skew()
        << ",\"drawdown\":" << mm.get_drawdown()
        << ",\"high_water_mark\":" << mm.get_high_water_mark()
        << ",\"total_fills\":" << mm.get_total_fills()
        << ",\"risk_state\":\"" << mme::risk_state_str(mm.get_risk_state()) << "\""
        << ",\"strategy\":\"" << json_escape(mm.get_strategy_name()) << "\""
        << "}";

    out << "}";
    return out.str();
}

#include "MatchingEngine.h"

#include <algorithm>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <utility>

namespace {
bool valid_quantities(int original, int leaves) {
    return leaves > 0 && leaves <= original;
}
} // namespace

void MatchingEngine::Level::push_back(OrderNode* n) {
    n->prev = tail;
    n->next = nullptr;
    if (tail) tail->next = n;
    else      head       = n;
    tail = n;
    total_qty += n->leaves_qty;
}

void MatchingEngine::Level::unlink(OrderNode* n) {
    if (n->prev) n->prev->next = n->next;
    else         head          = n->next;
    if (n->next) n->next->prev = n->prev;
    else         tail          = n->prev;
    total_qty -= n->leaves_qty;
    n->prev = n->next = nullptr;
}

MatchingEngine::MatchingEngine() = default;

MatchingEngine::~MatchingEngine() = default;
// In-flight OrderNodes live in chunks_ which the unique_ptr vector frees
// in bulk. OrderNode is trivially destructible, so no per-node teardown
// is needed.

MatchingEngine::OrderNode* MatchingEngine::pool_alloc() {
    if (free_head_) {
        OrderNode* n = free_head_;
        free_head_ = n->next;
        return n;
    }
    if (chunks_.empty() || bump_pos_ == kChunkNodes) {
        chunks_.push_back(std::make_unique<Chunk>());
        bump_pos_ = 0;
    }
    return &chunks_.back()->nodes[bump_pos_++];
}

void MatchingEngine::pool_dealloc(OrderNode* n) {
    n->next = free_head_;
    free_head_ = n;
}

bool MatchingEngine::would_cross(Side incoming_side, Ticks price) const {
    if (incoming_side == Side::BUY) {
        return !asks_.empty() && price >= asks_.begin()->first;
    }
    return !bids_.empty() && price <= bids_.begin()->first;
}

bool MatchingEngine::can_increase_depth(Side side, Ticks price, int increase) const {
    constexpr auto max_depth = std::numeric_limits<std::int64_t>::max();
    // Even a book of maximum-sized orders fits below this count. Avoid a
    // second price lookup on the normal path.
    if (increase <= 0 || lookup_.size() < max_depth / std::numeric_limits<int>::max()) {
        return true;
    }
    const auto fits = [&](const auto& book) {
        const auto it = book.find(price);
        return it == book.end() || it->second.total_qty <= max_depth - increase;
    };
    return side == Side::BUY ? fits(bids_) : fits(asks_);
}

void MatchingEngine::rest_order(const Order& order, int remaining, OrderStatus status, bool historical) {
    OrderNode* n = pool_alloc();
    *n = OrderNode{
        order.order_id, order.side, historical, order.price,
        order.original_qty, remaining, status, order.created_at, order.created_at,
        nullptr, nullptr
    };
    if (n->side == Side::BUY) bids_[n->price].push_back(n);
    else                      asks_[n->price].push_back(n);
    lookup_[n->order_id] = n;
}

void MatchingEngine::unlink_node_from_book(OrderNode* n) {
    if (n->side == Side::BUY) {
        auto it = bids_.find(n->price);
        it->second.unlink(n);
        if (it->second.empty()) bids_.erase(it);
    } else {
        auto it = asks_.find(n->price);
        it->second.unlink(n);
        if (it->second.empty()) asks_.erase(it);
    }
}

int MatchingEngine::match_against_book(Side aggressor_side, Ticks limit_price,
                                       int qty, uint64_t aggressor_trade_id,
                                       std::chrono::system_clock::time_point ts,
                                       std::vector<FillEvent>& fills) {
    int remaining = qty;

    // Per-side dispatch: BidBook and AskBook differ in comparator type, so
    // we duplicate the loop body. The semantics are identical — walk
    // best-priced levels first, fill FIFO at each level, unlink filled
    // makers, erase empty levels.
    if (aggressor_side == Side::BUY) {
        auto it = asks_.begin();
        while (remaining > 0 && it != asks_.end() && it->first <= limit_price) {
            Level& lvl = it->second;
            while (remaining > 0 && lvl.head) {
                OrderNode* head = lvl.head;
                int fill_qty    = std::min(remaining, head->leaves_qty);
                head->leaves_qty -= fill_qty;
                head->updated_at  = ts;
                lvl.total_qty    -= fill_qty;
                remaining        -= fill_qty;

                head->status = (head->leaves_qty == 0)
                    ? OrderStatus::FILLED
                    : OrderStatus::PARTIALLY_FILLED;

                fills.push_back(FillEvent{
                    head->order_id,
                    aggressor_trade_id,
                    head->side,
                    head->price,
                    fill_qty,
                    head->leaves_qty,
                    ts,
                });

                if (head->leaves_qty == 0) {
                    // Already decremented lvl.total_qty above; unlink will
                    // see leaves_qty==0 and decrement by 0.
                    lvl.unlink(head);
                    lookup_.erase(head->order_id);
                    pool_dealloc(head);
                }
            }
            if (lvl.empty()) it = asks_.erase(it);
            else             ++it;
        }
    } else {
        auto it = bids_.begin();
        while (remaining > 0 && it != bids_.end() && it->first >= limit_price) {
            Level& lvl = it->second;
            while (remaining > 0 && lvl.head) {
                OrderNode* head = lvl.head;
                int fill_qty    = std::min(remaining, head->leaves_qty);
                head->leaves_qty -= fill_qty;
                head->updated_at  = ts;
                lvl.total_qty    -= fill_qty;
                remaining        -= fill_qty;

                head->status = (head->leaves_qty == 0)
                    ? OrderStatus::FILLED
                    : OrderStatus::PARTIALLY_FILLED;

                fills.push_back(FillEvent{
                    head->order_id,
                    aggressor_trade_id,
                    head->side,
                    head->price,
                    fill_qty,
                    head->leaves_qty,
                    ts,
                });

                if (head->leaves_qty == 0) {
                    lvl.unlink(head);
                    lookup_.erase(head->order_id);
                    pool_dealloc(head);
                }
            }
            if (lvl.empty()) it = bids_.erase(it);
            else             ++it;
        }
    }

    return remaining;
}

SubmitResult MatchingEngine::add_order(Order order, OrderType type,
                                       uint64_t aggressor_trade_id) {
    SubmitResult result{OrderStatus::REJECTED, {}};

    // A live id is rejected before matching, so a reused id cannot trade.
    if (!valid_quantities(order.original_qty, order.leaves_qty) ||
        order.price <= 0 || contains(order.order_id) ||
        (type != OrderType::IOC && !can_increase_depth(order.side, order.price, order.leaves_qty))) {
        return result;
    }

    const bool marketable = would_cross(order.side, order.price);

    if (type == OrderType::POST_ONLY) {
        if (marketable)                      return result;  // REJECTED

        result.status = OrderStatus::ACKNOWLEDGED;
        rest_order(order, order.leaves_qty, result.status, false);
        return result;
    }

    // LIMIT or IOC: match what's marketable, then deal with residual.
    int remaining = match_against_book(order.side, order.price,
                                       order.leaves_qty, aggressor_trade_id,
                                       order.created_at, result.fills);

    if (remaining == 0) {
        result.status = OrderStatus::FILLED;
        return result;
    }

    if (type == OrderType::IOC) {
        result.status = result.fills.empty()
            ? OrderStatus::CANCELED
            : OrderStatus::PARTIALLY_FILLED;
        return result;
    }

    // LIMIT residual rests.
    if (lookup_.count(order.order_id)) {
        // Duplicate id — fills are real, residual dropped.
        result.status = result.fills.empty()
            ? OrderStatus::REJECTED
            : OrderStatus::PARTIALLY_FILLED;
        return result;
    }

    result.status = result.fills.empty() ? OrderStatus::ACKNOWLEDGED : OrderStatus::PARTIALLY_FILLED;
    rest_order(order, remaining, result.status, false);
    return result;
}

void MatchingEngine::rest_displayed_order(const Order& order, std::vector<FillEvent>& maker_fills,
                                          std::vector<uint64_t>& withdrawn) {
    if (!valid_quantities(order.original_qty, order.leaves_qty) ||
        order.price <= 0 || contains(order.order_id) ||
        !can_increase_depth(order.side, order.price, order.leaves_qty)) {
        throw std::runtime_error("Invalid or duplicate displayed order");
    }
    // Had our quotes been on the exchange, this order would have traded with
    // them first: fill them in price-time order up to its size, at their own
    // prices. The tape's order still rests in full (no market impact), and
    // historical orders it locks are a rounding artifact, so they take nothing.
    // shortcut: what is left of a crossed quote is withdrawn, since the full add
    // still rests against it; upgrade if replay ever models the add's impact.
    int budget = order.leaves_qty;
    const auto collect_crossed = [&](const auto& opposite) {
        const auto end = opposite.upper_bound(order.price);
        for (auto level = opposite.begin(); level != end; ++level) {
            for (auto* n = level->second.head; n; n = n->next) {
                if (n->historical) continue;
                const int filled = std::min(budget, n->leaves_qty);
                budget -= filled;
                if (filled > 0) {
                    maker_fills.push_back({n->order_id, order.order_id, n->side, n->price, filled,
                                           n->leaves_qty - filled, order.created_at});
                }
                if (filled < n->leaves_qty) withdrawn.push_back(n->order_id);
            }
        }
    };
    if (would_cross(order.side, order.price)) {
        const auto first_fill = maker_fills.size();
        const auto first = withdrawn.size();
        if (order.side == Side::BUY) collect_crossed(asks_);
        else collect_crossed(bids_);
        for (auto i = first_fill; i < maker_fills.size(); ++i) cancel_order(maker_fills[i].order_id);
        for (auto i = first; i < withdrawn.size(); ++i) cancel_order(withdrawn[i]);
    }
    rest_order(order, order.leaves_qty, OrderStatus::ACKNOWLEDGED, true);
}

void MatchingEngine::reduce_resting_quantity(uint64_t id, int qty) {
    const auto found = lookup_.find(id);
    if (found == lookup_.end()) throw std::runtime_error("Missing resting order for tape reduction");
    auto* node = found->second;
    if (qty <= 0 || qty > node->leaves_qty) throw std::runtime_error("Invalid tape quantity reduction");
    if (qty == node->leaves_qty) {
        cancel_order(id);
        return;
    }
    node->leaves_qty -= qty;
    auto& level = node->side == Side::BUY ? bids_.at(node->price) : asks_.at(node->price);
    level.total_qty -= qty;
}

void MatchingEngine::replay_execution(uint64_t id, int qty, uint64_t trade_id,
                                      std::chrono::system_clock::time_point ts,
                                      std::vector<FillEvent>& maker_fills) {
    const auto found = lookup_.find(id);
    if (found == lookup_.end()) throw std::runtime_error("Missing resting order for tape execution");
    auto* target = found->second;
    if (qty <= 0 || qty > target->leaves_qty) throw std::runtime_error("Invalid tape execution size");

    // Count queue ahead against the execution budget, but only the named
    // historical order loses shares on the tape.
    const auto collect_fills = [&](const auto& book) {
        int budget = qty;
        for (const auto& [price, level] : book) {
            for (auto* n = level.head; n; n = n->next) {
                if (n == target) return;
                const int filled = std::min(budget, n->leaves_qty);
                if (!n->historical) {
                    maker_fills.push_back({n->order_id, trade_id, n->side, price, filled,
                                           n->leaves_qty - filled, ts});
                }
                budget -= filled;
                if (budget == 0) return;
            }
        }
    };
    const auto first = maker_fills.size();
    if (target->side == Side::BUY) collect_fills(bids_);
    else collect_fills(asks_);
    for (auto i = first; i < maker_fills.size(); ++i) {
        const auto& fill = maker_fills[i];
        reduce_resting_quantity(fill.order_id, fill.fill_qty);
        if (fill.leaves_qty > 0) {
            auto* node = lookup_.at(fill.order_id);
            node->status = OrderStatus::PARTIALLY_FILLED;
            node->updated_at = ts;
        }
    }
    if (qty < target->leaves_qty) {
        target->status = OrderStatus::PARTIALLY_FILLED;
        target->updated_at = ts;
    }
    reduce_resting_quantity(id, qty);
}

bool MatchingEngine::cancel_order(uint64_t id) {
    auto it = lookup_.find(id);
    if (it == lookup_.end()) return false;

    OrderNode* n = it->second;
    unlink_node_from_book(n);
    lookup_.erase(it);
    pool_dealloc(n);
    return true;
}

bool MatchingEngine::amend_order(uint64_t id, Ticks new_price, int new_total_qty,
                                  std::chrono::system_clock::time_point ts) {
    if (new_price <= 0)                         return false;

    auto it = lookup_.find(id);
    if (it == lookup_.end())                    return false;

    OrderNode* n = it->second;
    // Prove both subtractions fit before evaluating them, even for INT_MIN.
    if (!valid_quantities(n->original_qty, n->leaves_qty)) return false;
    const int executed = n->original_qty - n->leaves_qty;
    if (new_total_qty <= executed)               return false;
    const int new_qty = new_total_qty - executed;

    // Cross check against opposite book. Since this order rests on its own
    // side, it doesn't influence the opposite-side best — `would_cross` is
    // a faithful test here. A crossing amend is always rejected, as it would
    // be for a POST_ONLY order; only the maker's POST_ONLY quotes are amended.
    // (On an exchange a plain LIMIT order would trade instead.)
    if (would_cross(n->side, new_price))        return false;

    const bool price_changed = (new_price != n->price);
    const int delta = new_qty - n->leaves_qty;
    if (!can_increase_depth(n->side, new_price, price_changed ? new_qty : delta)) return false;
    n->original_qty = new_total_qty;

    if (!price_changed && delta <= 0) {
        // In-place size reduction (or no-op). Queue position preserved.
        n->leaves_qty = new_qty;
        n->updated_at = ts;
        if (n->side == Side::BUY) bids_.find(n->price)->second.total_qty += delta;
        else                      asks_.find(n->price)->second.total_qty += delta;
        return true;
    }

    auto requeue = [&](auto& book) {
        auto source = book.find(n->price);
        auto destination = source;
        if (price_changed && !n->prev && !n->next) {
            // Reuse the vacated price level; insert returns the existing FIFO if occupied.
            source->second.unlink(n);
            auto level = book.extract(source);
            level.key() = new_price;
            destination = book.insert(std::move(level)).position;
        } else {
            if (price_changed) destination = book.try_emplace(new_price).first;
            source->second.unlink(n);
        }
        n->price      = new_price;
        n->leaves_qty = new_qty;
        n->updated_at = ts;
        destination->second.push_back(n);
    };
    if (n->side == Side::BUY) requeue(bids_);
    else                      requeue(asks_);
    return true;
}

// ---- Inspection ----------------------------------------------------------

bool MatchingEngine::empty(Side s) const {
    return (s == Side::BUY) ? bids_.empty() : asks_.empty();
}

std::size_t MatchingEngine::num_levels(Side s) const {
    return (s == Side::BUY) ? bids_.size() : asks_.size();
}

std::size_t MatchingEngine::num_orders(Side s) const {
    std::size_t total = 0;
    auto count = [&](const auto& book) {
        for (auto& [_, lvl] : book) {
            for (auto* p = lvl.head; p; p = p->next) ++total;
        }
    };
    if (s == Side::BUY) count(bids_); else count(asks_);
    return total;
}

Ticks MatchingEngine::best_price(Side s) const {
    return (s == Side::BUY) ? bids_.begin()->first : asks_.begin()->first;
}

namespace {
template <class Book>
auto level_iter_at(const Book& b, std::size_t depth) {
    auto it = b.begin();
    std::advance(it, static_cast<typename Book::difference_type>(depth));
    return it;
}
} // namespace

std::size_t MatchingEngine::orders_at_depth(Side s, std::size_t depth) const {
    auto walk = [&](const auto& book) -> std::size_t {
        if (depth >= book.size()) return 0;
        auto it = level_iter_at(book, depth);
        std::size_t n = 0;
        for (auto* p = it->second.head; p; p = p->next) ++n;
        return n;
    };
    return (s == Side::BUY) ? walk(bids_) : walk(asks_);
}

std::int64_t MatchingEngine::qty_at_depth(Side s, std::size_t depth) const {
    auto walk = [&](const auto& book) -> std::int64_t {
        if (depth >= book.size()) return 0;
        return level_iter_at(book, depth)->second.total_qty;
    };
    return (s == Side::BUY) ? walk(bids_) : walk(asks_);
}

Ticks MatchingEngine::price_at_depth(Side s, std::size_t depth) const {
    auto walk = [&](const auto& book) -> Ticks {
        return level_iter_at(book, depth)->first;
    };
    return (s == Side::BUY) ? walk(bids_) : walk(asks_);
}

uint64_t MatchingEngine::order_id_at_queue_pos(Side s, std::size_t depth,
                                                std::size_t pos) const {
    auto walk = [&](const auto& book) -> uint64_t {
        if (depth >= book.size()) return 0;
        auto it = level_iter_at(book, depth);
        auto* p = it->second.head;
        for (std::size_t i = 0; i < pos && p; ++i) p = p->next;
        return p ? p->order_id : 0;
    };
    return (s == Side::BUY) ? walk(bids_) : walk(asks_);
}

std::optional<MatchingEngine::RestingPrice> MatchingEngine::resting_price(uint64_t id) const {
    const auto it = lookup_.find(id);
    if (it == lookup_.end()) return std::nullopt;
    return RestingPrice{it->second->side, it->second->price};
}

bool MatchingEngine::contains(uint64_t id) const {
    return lookup_.find(id) != lookup_.end();
}

int MatchingEngine::leaves_qty_of(uint64_t id) const {
    auto it = lookup_.find(id);
    return it == lookup_.end() ? -1 : it->second->leaves_qty;
}

OrderStatus MatchingEngine::status_of(uint64_t id) const {
    auto it = lookup_.find(id);
    return it == lookup_.end() ? OrderStatus::CANCELED : it->second->status;
}

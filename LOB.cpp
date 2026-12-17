#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <list>
#include <limits>
#include <map>
#include <numeric>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lob {

// Integer ticks keep price comparisons exact without floating-point rounding.
constexpr std::int64_t kPriceScale = 10000;

enum class Side { Buy, Sell };
enum class OrderType { Limit, Market, Cancel, Modify };

struct Command {
    std::int64_t timestamp_ns = 0;
    OrderType type = OrderType::Limit;
    std::string order_id;
    Side side = Side::Buy;
    std::int64_t price = 0;
    std::int64_t quantity = 0;
    std::string owner_id;
    std::string symbol = "DEFAULT";

    Command() = default;
    Command(std::int64_t timestamp, OrderType order_type, std::string id,
            Side order_side, std::int64_t order_price,
            std::int64_t order_quantity, std::string owner = "",
            std::string instrument = "DEFAULT")
        : timestamp_ns(timestamp),
          type(order_type),
          order_id(std::move(id)),
          side(order_side),
          price(order_price),
          quantity(order_quantity),
          owner_id(std::move(owner)),
          symbol(std::move(instrument)) {}
};

struct Fill {
    std::string maker_order_id;
    std::int64_t price = 0;
    std::int64_t quantity = 0;
};

struct Result {
    std::string event;
    std::int64_t filled_quantity = 0;
    std::vector<Fill> fills;
    std::string message;
};

struct Order {
    std::string id;
    Side side;
    std::int64_t price;
    std::int64_t quantity;
    std::string owner_id;
};

using OrderList = std::list<Order>;

struct Level {
    OrderList orders;
    std::int64_t total_quantity = 0;
};

// Map order gives price priority; each level's list preserves arrival order.
using BidLevels = std::map<std::int64_t, Level, std::greater<std::int64_t>>;
using AskLevels = std::map<std::int64_t, Level, std::less<std::int64_t>>;

struct Location {
    Side side;
    Level* level;
    BidLevels::iterator bid_level;
    AskLevels::iterator ask_level;
    OrderList::iterator order;
};

struct Snapshot {
    bool has_bid = false;
    bool has_ask = false;
    std::int64_t best_bid = 0;
    std::int64_t best_ask = 0;
    std::int64_t bid_quantity = 0;
    std::int64_t ask_quantity = 0;
    long double total_bid_quantity = 0.0L;
    long double total_ask_quantity = 0.0L;

    std::int64_t spread() const {
        return has_bid && has_ask ? best_ask - best_bid : 0;
    }

    double imbalance() const {
        const long double total = total_bid_quantity + total_ask_quantity;
        return total == 0.0L
                   ? 0.0
                   : static_cast<double>((total_bid_quantity - total_ask_quantity) /
                                         total);
    }

    double top_imbalance() const {
        const double bid = static_cast<double>(bid_quantity);
        const double ask = static_cast<double>(ask_quantity);
        const double total = bid + ask;
        return total == 0.0 ? 0.0 : (bid - ask) / total;
    }

    double mid() const {
        return has_bid && has_ask
                   ? (static_cast<double>(best_bid) / kPriceScale +
                      static_cast<double>(best_ask) / kPriceScale) /
                         2.0
                   : 0.0;
    }
};

class Engine {
public:
    explicit Engine(std::int64_t tick_size_ticks = 1,
                    std::int64_t max_order_quantity = 0,
                    std::int64_t max_order_notional_ticks = 0)
        : tick_size_ticks_(tick_size_ticks),
          max_order_quantity_(max_order_quantity),
          max_order_notional_ticks_(max_order_notional_ticks) {
        if (tick_size_ticks_ <= 0) {
            throw std::runtime_error("tick size must be positive");
        }
    }

    Result process(const Command& command) {
        if (command.timestamp_ns < 0) {
            return reject("timestamp_ns must be non-negative");
        }
        if (command.order_id.empty()) {
            return reject("order_id must not be empty");
        }

        if (command.type == OrderType::Cancel) {
            const auto found = orders_.find(command.order_id);
            if (found == orders_.end()) {
                return reject("cannot cancel an unknown or inactive order");
            }
            if (command.owner_id != found->second.order->owner_id) {
                return reject("owner_id does not match the order being canceled");
            }
            erase_order(found);
            return {"CANCELED", 0, {}, "order canceled"};
        }

        if (command.type == OrderType::Modify) {
            if (command.price <= 0 || command.quantity <= 0) {
                return reject("modify price and quantity must be positive");
            }
            const auto found = orders_.find(command.order_id);
            if (found == orders_.end()) {
                return reject("cannot modify an unknown or inactive order");
            }
            const Order old_order = *found->second.order;
            if (old_order.side != command.side) {
                return reject("modify cannot change an order's side");
            }
            if (command.owner_id != old_order.owner_id) {
                return reject("modify cannot change an order's owner");
            }
            Command effective = command;
            effective.owner_id = old_order.owner_id;

            if (old_order.price == effective.price &&
                effective.quantity <= old_order.quantity) {
                found->second.level->total_quantity -=
                    old_order.quantity - effective.quantity;
                found->second.order->quantity = effective.quantity;
                return {"MODIFIED", 0, {}, "size reduced; time priority retained"};
            }

            if (effective.price % tick_size_ticks_ != 0) {
                return reject("price is not a valid multiple of this symbol's tick size");
            }
            if (!risk_allows(effective)) {
                return reject("modify exceeds configured order risk limits");
            }
            if (would_self_trade(effective)) {
                return reject("modify would trade against the same owner");
            }
            if (!can_accept_limit(effective, &command.order_id)) {
                return reject("resulting price-level quantity exceeds int64 range");
            }
            erase_order(found);
            Result result = submit_limit(effective);
            if (result.event == "ACCEPTED") {
                result.event = "MODIFIED";
                result.message = "order reprioritized at the back of its new queue";
            }
            return result;
        }

        if (command.quantity <= 0 ||
            (command.type == OrderType::Limit && command.price <= 0)) {
            return reject(command.type == OrderType::Market
                              ? "market quantity must be positive"
                              : "price and quantity must be positive");
        }
        if (orders_.find(command.order_id) != orders_.end()) {
            return reject("order_id is already active");
        }

        if (command.type == OrderType::Limit) {
            if (command.price % tick_size_ticks_ != 0) {
                return reject("price is not a valid multiple of this symbol's tick size");
            }
            if (!risk_allows(command)) {
                return reject("limit order exceeds configured risk limits");
            }
            if (!can_accept_limit(command)) {
                return reject("resulting price-level quantity exceeds int64 range");
            }
            return submit_limit(command);
        }
        if (command.type == OrderType::Market) {
            if (!risk_allows(command)) {
                return reject("market order exceeds configured risk limits");
            }
            Result result = execute(command, command.quantity);
            if (result.event == "REJECTED") {
                return result;
            }
            result.event = "ACCEPTED";
            if (result.filled_quantity < command.quantity) {
                result.message = "unfilled market quantity discarded";
            } else {
                result.message = "market order fully executed";
            }
            return result;
        }
        return reject("unsupported order type");
    }

    Snapshot snapshot() const {
        Snapshot result;
        if (!bids_.empty()) {
            result.has_bid = true;
            result.best_bid = bids_.begin()->first;
            result.bid_quantity = bids_.begin()->second.total_quantity;
        }
        if (!asks_.empty()) {
            result.has_ask = true;
            result.best_ask = asks_.begin()->first;
            result.ask_quantity = asks_.begin()->second.total_quantity;
        }
        for (const auto& level : bids_) {
            result.total_bid_quantity += level.second.total_quantity;
        }
        for (const auto& level : asks_) {
            result.total_ask_quantity += level.second.total_quantity;
        }
        return result;
    }

    std::size_t active_order_count() const {
        return orders_.size();
    }

    std::vector<Command> resting_orders(const std::string& symbol) const {
        std::vector<Command> result;
        result.reserve(orders_.size());
        const auto append_levels = [&result, &symbol](const auto& levels, Side side) {
            for (const auto& level : levels) {
                for (const Order& order : level.second.orders) {
                    result.push_back({0, OrderType::Limit, order.id, side,
                                      order.price, order.quantity, order.owner_id,
                                      symbol});
                }
            }
        };
        append_levels(bids_, Side::Buy);
        append_levels(asks_, Side::Sell);
        return result;
    }

private:
    BidLevels bids_;
    AskLevels asks_;
    std::unordered_map<std::string, Location> orders_;
    std::int64_t tick_size_ticks_;
    std::int64_t max_order_quantity_;
    std::int64_t max_order_notional_ticks_;

    static Result reject(const std::string& message) {
        return {"REJECTED", 0, {}, message};
    }

    bool risk_allows(const Command& command) const {
        if (max_order_quantity_ > 0 &&
            command.quantity > max_order_quantity_) {
            return false;
        }
        if (max_order_notional_ticks_ <= 0) {
            return true;
        }

        std::int64_t remaining_notional_ticks = max_order_notional_ticks_;
        const auto consume_notional = [&remaining_notional_ticks](
                                          std::int64_t price_ticks,
                                          std::int64_t quantity) {
            if (quantity == 0) {
                return true;
            }
            if (price_ticks > remaining_notional_ticks / quantity) {
                return false;
            }
            remaining_notional_ticks -= price_ticks * quantity;
            return true;
        };
        if (command.type == OrderType::Market) {
            std::int64_t remaining = command.quantity;
            if (command.side == Side::Buy) {
                for (const auto& level : asks_) {
                    for (const Order& maker : level.second.orders) {
                        const std::int64_t traded =
                            std::min(remaining, maker.quantity);
                        if (!consume_notional(level.first, traded)) {
                            return false;
                        }
                        remaining -= traded;
                        if (remaining == 0) break;
                    }
                    if (remaining == 0) break;
                }
            } else {
                for (const auto& level : bids_) {
                    for (const Order& maker : level.second.orders) {
                        const std::int64_t traded =
                            std::min(remaining, maker.quantity);
                        if (!consume_notional(level.first, traded)) {
                            return false;
                        }
                        remaining -= traded;
                        if (remaining == 0) break;
                    }
                    if (remaining == 0) break;
                }
            }
        } else {
            return consume_notional(command.price, command.quantity);
        }
        return true;
    }

    bool would_self_trade(const Command& command) const {
        if (command.owner_id.empty()) {
            return false;
        }
        if (command.side == Side::Buy) {
            for (const auto& level : asks_) {
                if (level.first > command.price) {
                    break;
                }
                for (const Order& maker : level.second.orders) {
                    if (maker.owner_id == command.owner_id) {
                        return true;
                    }
                }
            }
        } else {
            for (const auto& level : bids_) {
                if (level.first < command.price) {
                    break;
                }
                for (const Order& maker : level.second.orders) {
                    if (maker.owner_id == command.owner_id) {
                        return true;
                    }
                }
            }
        }
        return false;
    }

    bool can_accept_limit(const Command& command,
                          const std::string* excluded_order_id = nullptr) const {
        std::int64_t existing_quantity = 0;
        if (command.side == Side::Buy) {
            const auto level = bids_.find(command.price);
            if (level != bids_.end()) {
                existing_quantity = level->second.total_quantity;
            }
        } else {
            const auto level = asks_.find(command.price);
            if (level != asks_.end()) {
                existing_quantity = level->second.total_quantity;
            }
        }

        if (excluded_order_id != nullptr) {
            const auto excluded = orders_.find(*excluded_order_id);
            if (excluded != orders_.end() &&
                excluded->second.side == command.side &&
                excluded->second.order->price == command.price) {
                existing_quantity -= excluded->second.order->quantity;
            }
        }

        const std::int64_t capacity =
            std::numeric_limits<std::int64_t>::max() - existing_quantity;
        if (command.quantity <= capacity) {
            return true;
        }

        std::int64_t remainder = command.quantity;
        if (command.side == Side::Buy) {
            for (auto level = asks_.begin();
                 level != asks_.end() && level->first <= command.price &&
                 remainder > 0;
                 ++level) {
                for (const Order& maker : level->second.orders) {
                    remainder -= std::min(remainder, maker.quantity);
                    if (remainder == 0) {
                        return true;
                    }
                }
            }
        } else {
            for (auto level = bids_.begin();
                 level != bids_.end() && level->first >= command.price &&
                 remainder > 0;
                 ++level) {
                for (const Order& maker : level->second.orders) {
                    remainder -= std::min(remainder, maker.quantity);
                    if (remainder == 0) {
                        return true;
                    }
                }
            }
        }
        return remainder <= capacity;
    }

    void erase_order(std::unordered_map<std::string, Location>::iterator found) {
        const Side side = found->second.side;
        Level* level = found->second.level;
        level->total_quantity -= found->second.order->quantity;
        level->orders.erase(found->second.order);
        const BidLevels::iterator bid_level = found->second.bid_level;
        const AskLevels::iterator ask_level = found->second.ask_level;
        orders_.erase(found);
        if (!level->orders.empty()) {
            return;
        }
        if (side == Side::Buy) {
            bids_.erase(bid_level);
        } else {
            asks_.erase(ask_level);
        }
    }

    Result execute(const Command& command, std::int64_t quantity) {
        Result result{"ACCEPTED", 0, {}, ""};
        while (quantity > 0) {
            std::int64_t resting_price = 0;
            Level* level = nullptr;
            OrderList::iterator maker;
            BidLevels::iterator bid_level_it = bids_.end();
            AskLevels::iterator ask_level_it = asks_.end();

            if (command.side == Side::Buy) {
                if (asks_.empty() ||
                    (command.type != OrderType::Market &&
                     asks_.begin()->first > command.price)) {
                    break;
                }
                ask_level_it = asks_.begin();
                resting_price = ask_level_it->first;
                level = &ask_level_it->second;
                maker = level->orders.begin();
            } else {
                if (bids_.empty() ||
                    (command.type != OrderType::Market &&
                     bids_.begin()->first < command.price)) {
                    break;
                }
                bid_level_it = bids_.begin();
                resting_price = bid_level_it->first;
                level = &bid_level_it->second;
                maker = level->orders.begin();
            }

            // External fills already made stay executed if we later reach our own maker.
            if (!command.owner_id.empty() &&
                maker->owner_id == command.owner_id) {
                result.event = "REJECTED";
                result.message = "self-trade prevented; incoming remainder rejected";
                break;
            }

            const std::int64_t traded = std::min(quantity, maker->quantity);
            result.fills.push_back({maker->id, resting_price, traded});
            result.filled_quantity += traded;
            quantity -= traded;
            maker->quantity -= traded;
            level->total_quantity -= traded;

            if (maker->quantity == 0) {
                orders_.erase(maker->id);
                level->orders.erase(maker);
                if (level->orders.empty()) {
                    if (command.side == Side::Buy) {
                        asks_.erase(ask_level_it);
                    } else {
                        bids_.erase(bid_level_it);
                    }
                }
            }
        }
        return result;
    }

    Result submit_limit(const Command& command) {
        Result result = execute(command, command.quantity);
        if (result.event == "REJECTED") {
            return result;
        }
        const std::int64_t remainder = command.quantity - result.filled_quantity;
        if (remainder > 0) {
            Order order{command.order_id, command.side, command.price, remainder,
                        command.owner_id};
            if (command.side == Side::Buy) {
                auto inserted = bids_.try_emplace(command.price);
                inserted.first->second.orders.push_back(order);
                auto order_it = std::prev(inserted.first->second.orders.end());
                inserted.first->second.total_quantity += remainder;
                orders_.emplace(command.order_id,
                                Location{command.side, &inserted.first->second,
                                         inserted.first,
                                         AskLevels::iterator{}, order_it});
            } else {
                auto inserted = asks_.try_emplace(command.price);
                inserted.first->second.orders.push_back(order);
                auto order_it = std::prev(inserted.first->second.orders.end());
                inserted.first->second.total_quantity += remainder;
                orders_.emplace(command.order_id,
                                Location{command.side, &inserted.first->second,
                                         BidLevels::iterator{},
                                         inserted.first, order_it});
            }
        }
        result.event = "ACCEPTED";
        result.message = remainder > 0 ? "order accepted; remainder resting"
                                       : "limit order fully executed";
        return result;
    }
};

std::string upper(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
    return value;
}

std::string trim(const std::string& value) {
    const std::size_t first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return "";
    }
    const std::size_t last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

std::vector<std::string> parse_csv_row(const std::string& line) {
    std::vector<std::string> fields;
    std::string field;
    bool quoted = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char ch = line[i];
        if (ch == '"') {
            if (quoted && i + 1 < line.size() && line[i + 1] == '"') {
                field.push_back('"');
                ++i;
            } else {
                quoted = !quoted;
            }
        } else if (ch == ',' && !quoted) {
            fields.push_back(trim(field));
            field.clear();
        } else {
            field.push_back(ch);
        }
    }
    if (quoted) {
        throw std::runtime_error("unterminated quoted CSV field");
    }
    fields.push_back(trim(field));
    return fields;
}

std::string csv_escape(const std::string& value) {
    if (value.find_first_of(",\"\r\n") == std::string::npos) {
        return value;
    }
    std::string escaped = "\"";
    for (char ch : value) {
        if (ch == '"') {
            escaped += "\"\"";
        } else {
            escaped += ch;
        }
    }
    escaped += '"';
    return escaped;
}

std::int64_t parse_integer(const std::string& value, const std::string& name) {
    std::size_t consumed = 0;
    try {
        const long long parsed = std::stoll(value, &consumed);
        if (consumed != value.size()) {
            throw std::runtime_error("invalid " + name + ": " + value);
        }
        return static_cast<std::int64_t>(parsed);
    } catch (const std::invalid_argument&) {
        throw std::runtime_error("invalid " + name + ": " + value);
    } catch (const std::out_of_range&) {
        throw std::runtime_error(name + " is outside the supported integer range");
    }
}

std::int64_t parse_price(const std::string& value) {
    if (value.empty() || value.front() == '-' || value.front() == '+') {
        throw std::runtime_error("price must be a positive decimal with at most 4 places");
    }

    const std::size_t decimal = value.find('.');
    const std::string whole_text =
        decimal == std::string::npos ? value : value.substr(0, decimal);
    const std::string fraction_text =
        decimal == std::string::npos ? "" : value.substr(decimal + 1);
    if (whole_text.empty() ||
        (decimal != std::string::npos &&
         (fraction_text.empty() || fraction_text.size() > 4))) {
        throw std::runtime_error("price must have at most 4 decimal places");
    }
    const auto is_digits = [](const std::string& text) {
        return std::all_of(text.begin(), text.end(), [](unsigned char ch) {
            return std::isdigit(ch) != 0;
        });
    };
    if (!is_digits(whole_text) ||
        (!fraction_text.empty() && !is_digits(fraction_text))) {
        throw std::runtime_error("price must contain decimal digits only");
    }

    const std::int64_t whole = parse_integer(whole_text, "price");
    if (whole > std::numeric_limits<std::int64_t>::max() / kPriceScale) {
        throw std::runtime_error("price exceeds the supported range");
    }
    std::string padded_fraction = fraction_text;
    padded_fraction.append(4 - padded_fraction.size(), '0');
    const std::int64_t fraction =
        padded_fraction.empty() ? 0 : parse_integer(padded_fraction, "price");
    const std::int64_t whole_ticks = whole * kPriceScale;
    if (fraction > std::numeric_limits<std::int64_t>::max() - whole_ticks) {
        throw std::runtime_error("price exceeds the supported range");
    }
    return whole_ticks + fraction;
}

std::string format_price(std::int64_t price) {
    const bool negative = price < 0;
    const std::uint64_t magnitude =
        negative ? static_cast<std::uint64_t>(-(price + 1)) + 1
                 : static_cast<std::uint64_t>(price);
    const std::uint64_t scale = static_cast<std::uint64_t>(kPriceScale);
    const std::uint64_t whole = magnitude / scale;
    const std::uint64_t fraction = magnitude % scale;
    std::string formatted = (negative ? "-" : "") + std::to_string(whole);
    if (fraction == 0) {
        return formatted;
    }
    std::string fraction_text = std::to_string(fraction);
    fraction_text.insert(0, 4 - fraction_text.size(), '0');
    while (!fraction_text.empty() && fraction_text.back() == '0') {
        fraction_text.pop_back();
    }
    return formatted + "." + fraction_text;
}

Side parse_side(const std::string& value) {
    const std::string normalized = upper(value);
    if (normalized == "BUY" || normalized == "BID") {
        return Side::Buy;
    }
    if (normalized == "SELL" || normalized == "ASK") {
        return Side::Sell;
    }
    throw std::runtime_error("side must be BUY/BID or SELL/ASK");
}

OrderType parse_type(const std::string& value) {
    const std::string normalized = upper(value);
    if (normalized == "LIMIT") return OrderType::Limit;
    if (normalized == "MARKET") return OrderType::Market;
    if (normalized == "CANCEL") return OrderType::Cancel;
    if (normalized == "MODIFY") return OrderType::Modify;
    throw std::runtime_error("type must be LIMIT, MARKET, CANCEL, or MODIFY");
}

Command parse_command(const std::vector<std::string>& fields, std::size_t line_number) {
    if (fields.size() < 6) {
        throw std::runtime_error("line " + std::to_string(line_number) +
                                 ": expected 6 columns and optional owner_id/symbol");
    }
    if (fields.size() > 8) {
        throw std::runtime_error("line " + std::to_string(line_number) +
                                 ": expected at most 8 CSV columns");
    }
    try {
        Command command;
        command.timestamp_ns = parse_integer(fields[0], "timestamp_ns");
        command.type = parse_type(fields[1]);
        command.order_id = fields[2];
        command.side = command.type == OrderType::Cancel && fields[3].empty()
                           ? Side::Buy
                           : parse_side(fields[3]);
        command.price = fields[4].empty() ? 0 : parse_price(fields[4]);
        command.quantity =
            fields[5].empty() ? 0 : parse_integer(fields[5], "quantity");
        command.owner_id = fields.size() == 7 ? fields[6] : "";
        if (fields.size() >= 8) {
            command.owner_id = fields[6];
            command.symbol = fields[7].empty() ? "DEFAULT" : fields[7];
        }
        return command;
    } catch (const std::exception& error) {
        throw std::runtime_error("line " + std::to_string(line_number) + ": " +
                                 error.what());
    }
}

void write_header(std::ostream& output) {
    output << std::setprecision(std::numeric_limits<long double>::max_digits10)
           << "event,timestamp_ns,order_id,owner_id,symbol,side,price,quantity,"
              "filled_quantity,trade_price,trade_quantity,best_bid,best_ask,"
              "bid_quantity,ask_quantity,total_bid_quantity,total_ask_quantity,"
              "spread,imbalance,top_imbalance,reference_mid,latency_ns,message\n";
}

void write_row(std::ostream& output, const std::string& event,
               const Command& command, std::int64_t quantity,
               std::int64_t filled_quantity, std::int64_t trade_price,
               std::int64_t trade_quantity, const Snapshot& book,
               double reference_mid, std::int64_t latency_ns,
               const std::string& message) {
    output << event << ',' << command.timestamp_ns << ','
           << csv_escape(command.order_id) << ','
           << csv_escape(command.owner_id) << ','
           << csv_escape(command.symbol) << ','
           << (command.side == Side::Buy ? "BUY" : "SELL") << ','
           << format_price(command.price) << ',' << quantity << ','
           << filled_quantity << ',';
    if (trade_quantity > 0) output << format_price(trade_price);
    output << ',' << trade_quantity << ',';
    if (book.has_bid) output << format_price(book.best_bid);
    output << ',';
    if (book.has_ask) output << format_price(book.best_ask);
    output << ',' << book.bid_quantity << ',' << book.ask_quantity << ','
           << book.total_bid_quantity << ',' << book.total_ask_quantity << ',';
    if (book.has_bid && book.has_ask) output << format_price(book.spread());
    output << ',' << book.imbalance() << ',' << book.top_imbalance() << ',';
    if (reference_mid > 0.0) output << reference_mid;
    output << ',';
    if (latency_ns >= 0) output << latency_ns;
    output << ',' << csv_escape(message) << '\n';
}

struct RuntimeConfig {
    std::unordered_map<std::string, std::int64_t> tick_sizes;
    std::int64_t max_order_quantity = 0;
    std::int64_t max_order_notional_ticks = 0;
};

std::int64_t tick_size_for(const RuntimeConfig& config,
                           const std::string& symbol) {
    const auto found = config.tick_sizes.find(symbol);
    return found == config.tick_sizes.end() ? 1 : found->second;
}

template <typename Handler>
void read_command_stream(std::istream& input, Handler handler) {
    std::string line;
    std::size_t line_number = 0;
    bool first_record = true;
    while (std::getline(input, line)) {
        ++line_number;
        if (trim(line).empty()) continue;
        std::vector<std::string> fields = parse_csv_row(line);
        if (first_record) {
            first_record = false;
            if (!fields.empty() && upper(fields[0]) == "TIMESTAMP_NS") continue;
        }
        handler(parse_command(fields, line_number));
    }
    if (input.bad()) {
        throw std::runtime_error("failed while reading order stream");
    }
}

int run(std::istream& input, std::ostream& output,
        const RuntimeConfig& config, std::istream* snapshot_input,
        const std::string& snapshot_output_path) {
    std::map<std::string, Engine> engines;
    const auto engine_for = [&engines, &config](const std::string& symbol)
        -> Engine& {
        auto found = engines.find(symbol);
        if (found != engines.end()) {
            return found->second;
        }
        return engines
            .try_emplace(symbol, tick_size_for(config, symbol),
                         config.max_order_quantity,
                         config.max_order_notional_ticks)
            .first->second;
    };

    if (snapshot_input != nullptr) {
        read_command_stream(*snapshot_input, [&engine_for](const Command& command) {
            if (command.type != OrderType::Limit) {
                throw std::runtime_error(
                    "snapshot input may contain only resting LIMIT orders");
            }
            const Result result = engine_for(command.symbol).process(command);
            if (result.event != "ACCEPTED" || result.filled_quantity != 0) {
                throw std::runtime_error(
                    "snapshot contains an invalid, duplicate, or crossing order: " +
                    command.order_id);
            }
        });
    }

    write_header(output);
    read_command_stream(input, [&engine_for, &output](const Command& command) {
        Engine& engine = engine_for(command.symbol);
        const Snapshot before = engine.snapshot();
        const double reference_mid = before.mid();
        const auto started = std::chrono::steady_clock::now();
        const Result result = engine.process(command);
        const auto finished = std::chrono::steady_clock::now();
        const auto latency =
            std::chrono::duration_cast<std::chrono::nanoseconds>(finished - started)
                .count();

        for (const Fill& fill : result.fills) {
            write_row(output, "FILL", command, command.quantity, fill.quantity,
                      fill.price, fill.quantity, engine.snapshot(), reference_mid, -1,
                      "maker=" + fill.maker_order_id);
        }
        write_row(output, result.event, command, command.quantity,
                  result.filled_quantity, 0, 0, engine.snapshot(), reference_mid,
                  latency, result.message);
    });

    if (!snapshot_output_path.empty()) {
        std::ofstream snapshot_output(snapshot_output_path);
        if (!snapshot_output) {
            throw std::runtime_error("could not open snapshot output: " +
                                     snapshot_output_path);
        }
        snapshot_output
            << "timestamp_ns,type,order_id,side,price,quantity,owner_id,symbol\n";
        for (const auto& symbol_engine : engines) {
            for (const Command& command :
                 symbol_engine.second.resting_orders(symbol_engine.first)) {
                snapshot_output << command.timestamp_ns << ",LIMIT,"
                                << csv_escape(command.order_id) << ','
                                << (command.side == Side::Buy ? "BUY" : "SELL")
                                << ',' << format_price(command.price) << ','
                                << command.quantity << ','
                                << csv_escape(command.owner_id) << ','
                                << csv_escape(command.symbol) << '\n';
            }
        }
        if (!snapshot_output) {
            throw std::runtime_error("failed while writing snapshot output: " +
                                     snapshot_output_path);
        }
    }
    return 0;
}

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error("self-test failed: " + message);
}

Command cmd(OrderType type, const std::string& id, Side side,
            std::int64_t price, std::int64_t quantity) {
    return {0, type, id, side, price, quantity, ""};
}

int run_benchmark(std::size_t order_count) {
    if (order_count == 0 || order_count > 25000) {
        throw std::runtime_error("--benchmark order count must be between 1 and 25000");
    }

    struct NaiveOrder {
        std::string id;
        std::int64_t quantity;
    };
    using NaiveBids =
        std::map<std::int64_t, std::vector<NaiveOrder>, std::greater<std::int64_t>>;
    using NaiveAsks =
        std::map<std::int64_t, std::vector<NaiveOrder>, std::less<std::int64_t>>;

    std::vector<Command> submissions;
    submissions.reserve(order_count);
    for (std::size_t i = 0; i < order_count; ++i) {
        const Side side = i % 2 == 0 ? Side::Buy : Side::Sell;
        const std::int64_t price =
            side == Side::Buy ? 100 * kPriceScale : 101 * kPriceScale;
        submissions.push_back(
            {static_cast<std::int64_t>(i), OrderType::Limit,
             "benchmark-" + std::to_string(i), side, price, 1, ""});
    }

    std::vector<std::size_t> cancel_order(order_count);
    std::iota(cancel_order.begin(), cancel_order.end(), 0);
    std::mt19937 generator(0x10B00U);
    std::shuffle(cancel_order.begin(), cancel_order.end(), generator);
    std::vector<Command> cancellations;
    cancellations.reserve(order_count);
    for (std::size_t index : cancel_order) {
        const Command& submitted = submissions[index];
        cancellations.push_back(
            {0, OrderType::Cancel, submitted.order_id, submitted.side, 0, 0, ""});
    }

    Engine optimized;
    const auto optimized_start = std::chrono::steady_clock::now();
    for (const Command& command : submissions) {
        if (optimized.process(command).event != "ACCEPTED") {
            throw std::runtime_error("optimized benchmark rejected a generated limit");
        }
    }
    for (const Command& cancel : cancellations) {
        if (optimized.process(cancel).event != "CANCELED") {
            throw std::runtime_error("optimized benchmark failed a generated cancel");
        }
    }
    if (optimized.active_order_count() != 0) {
        throw std::runtime_error("optimized benchmark left active orders");
    }
    const auto optimized_end = std::chrono::steady_clock::now();

    NaiveBids naive_bids;
    NaiveAsks naive_asks;
    const auto naive_start = std::chrono::steady_clock::now();
    for (const Command& command : submissions) {
        NaiveOrder order{command.order_id, command.quantity};
        if (command.side == Side::Buy) {
            naive_bids[command.price].push_back(std::move(order));
        } else {
            naive_asks[command.price].push_back(std::move(order));
        }
    }
    const auto cancel_from_levels = [](auto& levels, const std::string& id) {
        for (auto level = levels.begin(); level != levels.end(); ++level) {
            auto& queue = level->second;
            const auto found = std::find_if(
                queue.begin(), queue.end(),
                [&id](const NaiveOrder& order) { return order.id == id; });
            if (found != queue.end()) {
                queue.erase(found);
                if (queue.empty()) {
                    levels.erase(level);
                }
                return true;
            }
        }
        return false;
    };
    for (const Command& command : cancellations) {
        const bool canceled =
            command.side == Side::Buy
                ? cancel_from_levels(naive_bids, command.order_id)
                : cancel_from_levels(naive_asks, command.order_id);
        if (!canceled) {
            throw std::runtime_error("naive benchmark failed a generated cancel");
        }
    }
    if (!naive_bids.empty() || !naive_asks.empty()) {
        throw std::runtime_error("naive benchmark left active orders");
    }
    const auto naive_end = std::chrono::steady_clock::now();

    const double optimized_ns = static_cast<double>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(optimized_end -
                                                             optimized_start)
            .count());
    const double naive_ns = static_cast<double>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(naive_end - naive_start)
            .count());
    const double operations = static_cast<double>(order_count) * 2.0;
    const double optimized_rate =
        optimized_ns > 0.0 ? operations * 1'000'000'000.0 / optimized_ns : 0.0;
    const double naive_rate =
        naive_ns > 0.0 ? operations * 1'000'000'000.0 / naive_ns : 0.0;

    std::cout << std::setprecision(10)
              << "{\n"
              << "  \"mode\": \"benchmark\",\n"
              << "  \"orders_submitted_and_canceled\": " << order_count << ",\n"
              << "  \"operations\": " << static_cast<std::uint64_t>(operations)
              << ",\n"
              << "  \"optimized_elapsed_ns\": " << optimized_ns << ",\n"
              << "  \"optimized_operations_per_second\": " << optimized_rate
              << ",\n"
              << "  \"naive_elapsed_ns\": " << naive_ns << ",\n"
              << "  \"naive_operations_per_second\": " << naive_rate << ",\n"
              << "  \"speedup\": "
              << (optimized_ns > 0.0 ? naive_ns / optimized_ns : 0.0) << ",\n"
              << "  \"workload\": \"alternating-side LIMIT inserts then deterministic "
                 "shuffled CANCELs; one price level per side\"\n"
              << "}\n";
    return 0;
}

void run_self_tests() {
    {
        Engine engine;
        engine.process(cmd(OrderType::Limit, "ask", Side::Sell, 101, 2));
        Result result = engine.process(cmd(OrderType::Limit, "buy", Side::Buy, 101, 2));
        require(result.filled_quantity == 2 && result.fills[0].price == 101,
                "crossing limit executes at maker price");
        require(engine.active_order_count() == 0, "fully filled orders leave the book");
    }
    {
        Engine engine;
        engine.process(cmd(OrderType::Limit, "first", Side::Sell, 100, 2));
        engine.process(cmd(OrderType::Limit, "second", Side::Sell, 100, 2));
        Result result = engine.process(cmd(OrderType::Market, "buyer", Side::Buy, 0, 1));
        require(result.fills[0].maker_order_id == "first",
                "same-price orders match FIFO");
    }
    {
        Engine engine;
        engine.process(cmd(OrderType::Limit, "a", Side::Sell, 101, 1));
        engine.process(cmd(OrderType::Limit, "b", Side::Sell, 102, 1));
        engine.process(cmd(OrderType::Limit, "c", Side::Sell, 103, 1));
        Result result = engine.process(cmd(OrderType::Market, "sweeper", Side::Buy, 0, 3));
        require(result.fills.size() == 3 && result.filled_quantity == 3 &&
                    result.fills[0].price == 101 && result.fills[2].price == 103,
                "market order sweeps multiple price levels");
    }
    {
        Engine engine;
        engine.process(cmd(OrderType::Limit, "ask", Side::Sell, 100, 2));
        Result result = engine.process(cmd(OrderType::Limit, "bid", Side::Buy, 100, 5));
        require(result.filled_quantity == 2 && engine.active_order_count() == 1 &&
                    engine.snapshot().best_bid == 100 &&
                    engine.snapshot().bid_quantity == 3,
                "partially filled limit remainder rests");
    }
    {
        Engine engine;
        engine.process(cmd(OrderType::Limit, "cancel-me", Side::Buy, 99, 4));
        require(engine.process(cmd(OrderType::Cancel, "cancel-me", Side::Buy, 0, 0))
                    .event == "CANCELED",
                "active order can be canceled");
        require(engine.process(cmd(OrderType::Cancel, "cancel-me", Side::Buy, 0, 0))
                    .event == "REJECTED" &&
                    engine.active_order_count() == 0,
                "double cancel is safely rejected");
    }
    {
        Engine engine;
        require(engine.process(cmd(OrderType::Cancel, "missing", Side::Buy, 0, 0))
                    .event == "REJECTED" &&
                    engine.active_order_count() == 0,
                "unknown cancel is safely rejected");
    }
    {
        Engine engine;
        engine.process(cmd(OrderType::Limit, "maker", Side::Sell, 100, 1));
        engine.process(cmd(OrderType::Market, "taker", Side::Buy, 0, 1));
        require(engine.process(cmd(OrderType::Cancel, "maker", Side::Sell, 0, 0))
                    .event == "REJECTED",
                "filled order cannot be canceled");
    }
    {
        Engine engine;
        engine.process(cmd(OrderType::Limit, "older", Side::Buy, 100, 1));
        engine.process(cmd(OrderType::Limit, "repriced", Side::Buy, 99, 1));
        Result modified =
            engine.process(cmd(OrderType::Modify, "repriced", Side::Buy, 100, 1));
        Result sold = engine.process(cmd(OrderType::Market, "seller", Side::Sell, 0, 1));
        require(modified.event == "MODIFIED" && sold.fills[0].maker_order_id == "older",
                "price modification joins the back of the new queue");
    }
    {
        Engine engine;
        engine.process(cmd(OrderType::Limit, "reduced", Side::Buy, 100, 3));
        engine.process(cmd(OrderType::Limit, "next", Side::Buy, 100, 1));
        engine.process(cmd(OrderType::Modify, "reduced", Side::Buy, 100, 1));
        Result sold = engine.process(cmd(OrderType::Market, "seller", Side::Sell, 0, 1));
        require(sold.fills[0].maker_order_id == "reduced",
                "size reduction preserves time priority");
    }
    {
        Engine engine;
        Result result = engine.process(cmd(OrderType::Market, "empty", Side::Buy, 0, 5));
        require(result.event == "ACCEPTED" && result.filled_quantity == 0 &&
                    engine.active_order_count() == 0,
                "market order on empty book does not rest or crash");
    }
    {
        Engine engine;
        engine.process(cmd(OrderType::Limit, "first", Side::Buy, 100, 1));
        engine.process(cmd(OrderType::Limit, "second", Side::Buy, 100, 1));
        engine.process(cmd(OrderType::Modify, "first", Side::Buy, 100, 2));
        Result sold = engine.process(cmd(OrderType::Market, "seller", Side::Sell, 0, 1));
        require(sold.fills[0].maker_order_id == "second",
                "size increase loses time priority");
    }
    {
        Engine engine;
        const std::int64_t maximum = std::numeric_limits<std::int64_t>::max();
        engine.process(cmd(OrderType::Limit, "full-level", Side::Buy, 100, maximum));
        Result overflow =
            engine.process(cmd(OrderType::Limit, "overflow", Side::Buy, 100, 1));
        require(overflow.event == "REJECTED" &&
                    engine.active_order_count() == 1 &&
                    engine.snapshot().bid_quantity == maximum,
                "price-level quantity overflow is rejected safely");
    }
    {
        Engine engine;
        const std::int64_t maximum = std::numeric_limits<std::int64_t>::max();
        engine.process(cmd(OrderType::Limit, "full-level", Side::Buy, 100, maximum));
        engine.process(cmd(OrderType::Limit, "modify-me", Side::Buy, 99, 1));
        Result modified =
            engine.process(cmd(OrderType::Modify, "modify-me", Side::Buy, 100, 2));
        require(modified.event == "REJECTED" &&
                    engine.active_order_count() == 2 &&
                    engine.snapshot().best_bid == 100 &&
                    engine.snapshot().bid_quantity == maximum,
                "overflow-rejected modify preserves the original order");
    }
    {
        Engine engine;
        const int order_count = 20000;
        std::vector<std::string> expected_fifo;
        for (int i = 0; i < order_count; ++i) {
            const std::string id = "queue-" + std::to_string(i);
            engine.process(cmd(OrderType::Limit, id, Side::Sell, 110, 1));
            if (i % 3 != 0) {
                expected_fifo.push_back(id);
            }
        }
        for (int i = 0; i < order_count; i += 3) {
            engine.process(cmd(OrderType::Cancel, "queue-" + std::to_string(i),
                               Side::Buy, 0, 0));
        }
        require(engine.active_order_count() == expected_fifo.size(),
                "large same-price queue keeps order counts after cancellation");
        Result swept = engine.process(
            cmd(OrderType::Market, "large-sweep", Side::Buy, 0,
                static_cast<std::int64_t>(expected_fifo.size())));
        require(swept.fills.size() == expected_fifo.size() &&
                    swept.filled_quantity ==
                        static_cast<std::int64_t>(expected_fifo.size()) &&
                    engine.active_order_count() == 0,
                "large market sweep fully drains the surviving queue");
        for (std::size_t i = 0; i < expected_fifo.size(); ++i) {
            require(swept.fills[i].maker_order_id == expected_fifo[i] &&
                        swept.fills[i].quantity == 1,
                    "large queue sweep retains FIFO after many cancellations");
        }
    }
    {
        Engine engine;
        engine.process(
            Command{0, OrderType::Limit, "same-owner-ask", Side::Sell, 100, 2,
                    "owner-a"});
        Result self_trade = engine.process(
            Command{0, OrderType::Market, "same-owner-buy", Side::Buy, 0, 1,
                    "owner-a"});
        require(self_trade.event == "REJECTED" &&
                    self_trade.filled_quantity == 0 &&
                    engine.active_order_count() == 1 &&
                    engine.snapshot().ask_quantity == 2,
                "same-owner market order is rejected without consuming maker");
        Result external_trade = engine.process(
            Command{0, OrderType::Market, "external-buy", Side::Buy, 0, 1,
                    "owner-b"});
        require(external_trade.event == "ACCEPTED" &&
                    external_trade.filled_quantity == 1,
                "different owners can still trade");
    }
    {
        Engine engine;
        engine.process(Command{0, OrderType::Limit, "external", Side::Sell, 100,
                               1, "owner-b"});
        engine.process(Command{0, OrderType::Limit, "self", Side::Sell, 101, 1,
                               "owner-a"});
        Result partial = engine.process(
            Command{0, OrderType::Market, "buyer", Side::Buy, 0, 2, "owner-a"});
        require(partial.event == "REJECTED" && partial.filled_quantity == 1 &&
                    partial.fills.size() == 1 &&
                    partial.fills[0].maker_order_id == "external" &&
                    engine.active_order_count() == 1 &&
                    engine.snapshot().best_ask == 101,
                "self-trade rejection preserves earlier external fills and stops at own maker");
    }
    {
        Engine engine;
        engine.process(Command{0, OrderType::Limit, "own-ask", Side::Sell, 100, 1,
                               "owner-a"});
        engine.process(Command{0, OrderType::Limit, "old-bid", Side::Buy, 99, 1,
                               "owner-a"});
        Result modified = engine.process(
            Command{0, OrderType::Modify, "old-bid", Side::Buy, 100, 1, "owner-a"});
        require(modified.event == "REJECTED" &&
                    engine.active_order_count() == 2 &&
                    engine.snapshot().best_bid == 99 &&
                    engine.snapshot().best_ask == 100,
                "self-trading modify is rejected without changing the existing order");
    }
    {
        Engine engine;
        engine.process(cmd(OrderType::Limit, "bid-top", Side::Buy, 990000, 3));
        engine.process(cmd(OrderType::Limit, "bid-deep", Side::Buy, 980000, 7));
        engine.process(cmd(OrderType::Limit, "ask-top", Side::Sell, 1010000, 1));
        engine.process(cmd(OrderType::Limit, "ask-deep", Side::Sell, 1020000, 9));
        const Snapshot book = engine.snapshot();
        require(book.bid_quantity == 3 && book.ask_quantity == 1 &&
                    book.total_bid_quantity == 10.0L &&
                    book.total_ask_quantity == 10.0L &&
                    book.imbalance() == 0.0 && book.top_imbalance() == 0.5,
                "full-depth and top-of-book imbalances are distinct and correct");
    }
    {
        require(parse_price("12") == 12 * kPriceScale &&
                    parse_price("12.34") == 123400 &&
                    parse_price("0.0001") == 1 &&
                    format_price(parse_price("12.3400")) == "12.34",
                "four-decimal price conversion preserves exact tick values");
        bool rejected_excess_precision = false;
        try {
            parse_price("12.12345");
        } catch (const std::runtime_error&) {
            rejected_excess_precision = true;
        }
        require(rejected_excess_precision,
                "price precision beyond four decimal places is rejected");
    }
    {
        Engine tick_engine(100);
        Result valid = tick_engine.process(
            cmd(OrderType::Limit, "valid-tick", Side::Buy, 10000, 1));
        Result invalid = tick_engine.process(
            cmd(OrderType::Limit, "invalid-tick", Side::Buy, 10001, 1));
        require(valid.event == "ACCEPTED" && invalid.event == "REJECTED" &&
                    tick_engine.active_order_count() == 1,
                "configured symbol tick size rejects off-tick prices");
    }
    {
        Engine risk_engine(1, 5, parse_price("120"));
        risk_engine.process(
            cmd(OrderType::Limit, "ask-10", Side::Sell, parse_price("10"), 5));
        risk_engine.process(
            cmd(OrderType::Limit, "ask-20", Side::Sell, parse_price("20"), 5));
        Result quantity_limit = risk_engine.process(
            cmd(OrderType::Limit, "too-large", Side::Buy, parse_price("1"), 11));
        Result notional_limit = risk_engine.process(
            cmd(OrderType::Market, "too-expensive", Side::Buy, 0, 10));
        require(quantity_limit.event == "REJECTED" &&
                    notional_limit.event == "REJECTED" &&
                    notional_limit.filled_quantity == 0 &&
                    risk_engine.active_order_count() == 2,
                "quantity and market-notional risk caps reject before execution");
        Result allowed = risk_engine.process(
            cmd(OrderType::Market, "within-cap", Side::Buy, 0, 5));
        require(allowed.event == "ACCEPTED" && allowed.filled_quantity == 5,
                "market notional risk check allows an order within its cap");
    }
    {
        Engine engine;
        engine.process(Command{0, OrderType::Limit, "owned", Side::Buy, 100, 1,
                               "owner-a"});
        Result wrong_owner = engine.process(
            Command{0, OrderType::Cancel, "owned", Side::Buy, 0, 0, "owner-b"});
        const std::size_t count_after_wrong_owner =
            engine.active_order_count();
        Result correct_owner = engine.process(
            Command{0, OrderType::Cancel, "owned", Side::Buy, 0, 0, "owner-a"});
        require(wrong_owner.event == "REJECTED" &&
                    count_after_wrong_owner == 1 &&
                    engine.active_order_count() == 0 &&
                    correct_owner.event == "CANCELED",
                "owner ID must match to cancel an owned order");
    }
    std::cout << "All 22 deterministic and stress self-tests passed.\n";
}

}  // namespace lob

int main(int argc, char* argv[]) {
    try {
        if (argc == 2 && std::string(argv[1]) == "--self-test") {
            lob::run_self_tests();
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--help") {
            std::cout << "Usage: lob [--self-test] [--help]\n"
                         "       lob --benchmark ORDER_COUNT\n"
                         "       lob [--tick-size SYMBOL=PRICE] "
                         "[--max-order-quantity N] [--max-order-notional PRICE]\n"
                         "           [--snapshot-in FILE] [--snapshot-out FILE]\n"
                         "Reads CSV from stdin and writes fill/book CSV to stdout.\n"
                         "Input columns: timestamp_ns,type,order_id,side,price,quantity"
                         "[,owner_id[,symbol]]\n"
                         "Prices accept up to 4 decimal places. Append owner_id and "
                         "symbol to use self-trade prevention and isolated books.\n"
                         "Tick sizes default to 0.0001. Risk caps are disabled unless set.\n";
            return 0;
        }
        if (argc == 3 && std::string(argv[1]) == "--benchmark") {
            std::size_t consumed = 0;
            const unsigned long long parsed = std::stoull(argv[2], &consumed);
            if (consumed != std::string(argv[2]).size()) {
                throw std::runtime_error("benchmark order count must be an integer");
            }
            return lob::run_benchmark(static_cast<std::size_t>(parsed));
        }

        lob::RuntimeConfig config;
        std::string snapshot_input_path;
        std::string snapshot_output_path;
        for (int i = 1; i < argc; ++i) {
            const std::string option = argv[i];
            if (option == "--tick-size" || option == "--max-order-quantity" ||
                option == "--max-order-notional" || option == "--snapshot-in" ||
                option == "--snapshot-out") {
                if (i + 1 >= argc) {
                    throw std::runtime_error(option + " requires a value");
                }
                const std::string value = argv[++i];
                if (option == "--tick-size") {
                    const std::size_t equals = value.find('=');
                    if (equals == std::string::npos || equals == 0 ||
                        equals + 1 == value.size()) {
                        throw std::runtime_error(
                            "--tick-size expects SYMBOL=DECIMAL");
                    }
                    const std::string symbol = value.substr(0, equals);
                    const std::int64_t tick_size =
                        lob::parse_price(value.substr(equals + 1));
                    if (tick_size <= 0 ||
                        !config.tick_sizes.emplace(symbol, tick_size).second) {
                        throw std::runtime_error(
                            "tick size must be positive and configured once per symbol");
                    }
                } else if (option == "--max-order-quantity") {
                    config.max_order_quantity =
                        lob::parse_integer(value, "max-order-quantity");
                    if (config.max_order_quantity <= 0) {
                        throw std::runtime_error(
                            "--max-order-quantity must be positive");
                    }
                } else if (option == "--max-order-notional") {
                    config.max_order_notional_ticks = lob::parse_price(value);
                    if (config.max_order_notional_ticks <= 0) {
                        throw std::runtime_error(
                            "--max-order-notional must be positive");
                    }
                } else if (option == "--snapshot-in") {
                    if (!snapshot_input_path.empty()) {
                        throw std::runtime_error("--snapshot-in may be specified once");
                    }
                    snapshot_input_path = value;
                } else {
                    if (!snapshot_output_path.empty()) {
                        throw std::runtime_error("--snapshot-out may be specified once");
                    }
                    snapshot_output_path = value;
                }
            } else {
                throw std::runtime_error("unknown command-line option: " + option);
            }
        }

        std::ifstream snapshot_input;
        if (!snapshot_input_path.empty()) {
            snapshot_input.open(snapshot_input_path);
            if (!snapshot_input) {
                throw std::runtime_error("could not open snapshot input: " +
                                         snapshot_input_path);
            }
        }
        return lob::run(std::cin, std::cout, config,
                        snapshot_input_path.empty() ? nullptr : &snapshot_input,
                        snapshot_output_path);
    } catch (const std::exception& error) {
        std::cerr << "LOB error: " << error.what() << '\n';
        return 1;
    }
}
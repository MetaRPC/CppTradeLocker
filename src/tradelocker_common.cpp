#include "metarpc/tradelocker_common.hpp"

#include "cancel_hook.hpp"

#include <algorithm>
#include <utility>

namespace metarpc {
namespace tradelocker {

std::string statusName(StatusCode status) {
    static const char* const names[] = {"OK", "CANCELLED", "UNKNOWN", "INVALID_ARGUMENT", "DEADLINE_EXCEEDED", "NOT_FOUND", "ALREADY_EXISTS", "PERMISSION_DENIED",
                                        "RESOURCE_EXHAUSTED", "FAILED_PRECONDITION", "ABORTED", "OUT_OF_RANGE", "UNIMPLEMENTED", "INTERNAL", "UNAVAILABLE",
                                        "DATA_LOSS", "UNAUTHENTICATED"};
    const int number = static_cast<int>(status);
    return number >= 0 && number <= 16 ? names[number] : "STATUS_" + std::to_string(number);
}

// ---------------------------------------------------------------- decimals

namespace {

bool isDigit(char c) { return c >= '0' && c <= '9'; }

bool isDecimal(const std::string& text) {
    std::size_t i = !text.empty() && text[0] == '-' ? 1 : 0;
    const std::size_t whole = i;
    while (i < text.size() && isDigit(text[i])) ++i;
    if (i == whole) return false;
    if (i == text.size()) return true;
    if (text[i] != '.') return false;
    const std::size_t fraction = ++i;
    while (i < text.size() && isDigit(text[i])) ++i;
    return i > fraction && i == text.size();
}

}  // namespace

Decimal::Decimal(const std::string& text) : text_(text) {
    if (!isDecimal(text_)) throw std::invalid_argument("not a decimal number: \"" + text_ + "\" (write it like 1000 or 1.10001)");
}

Decimal::Decimal(const char* text) : Decimal(text ? std::string(text) : std::string()) {}

int Decimal::sign() const {
    if (text_.find_first_of("123456789") == std::string::npos) return 0;
    return text_[0] == '-' ? -1 : 1;
}

std::string Decimal::canonical() const {
    const bool negative = sign() < 0;
    std::string digits = text_[0] == '-' ? text_.substr(1) : text_;
    if (digits.find('.') != std::string::npos) {
        digits.erase(digits.find_last_not_of('0') + 1);
        if (digits.back() == '.') digits.pop_back();
    }
    std::size_t zeros = 0;
    while (zeros + 1 < digits.size() && digits[zeros] == '0' && digits[zeros + 1] != '.') ++zeros;
    return (negative ? "-" : "") + digits.substr(zeros);
}

std::optional<Decimal> Decimal::difference(const Decimal& a, const Decimal& b) {
    if (a.sign() < 0 || b.sign() < 0) return std::nullopt;
    const std::string x = a.canonical(), y = b.canonical();
    const auto whole = [](const std::string& s) { return s.substr(0, s.find('.')); };
    const auto fraction = [](const std::string& s) { return s.find('.') == std::string::npos ? std::string() : s.substr(s.find('.') + 1); };
    const std::size_t left = std::max(whole(x).size(), whole(y).size()), right = std::max(fraction(x).size(), fraction(y).size());
    const auto digits = [&](const std::string& s) {
        const std::string w = whole(s), f = fraction(s);
        return std::string(left - w.size(), '0') + w + f + std::string(right - f.size(), '0');
    };
    std::string top = digits(x);
    const std::string bottom = digits(y);
    if (top < bottom) return std::nullopt;
    int borrow = 0;
    for (std::size_t i = top.size(); i-- > 0;) {
        int digit = top[i] - bottom[i] - borrow;
        borrow = digit < 0 ? 1 : 0;
        top[i] = static_cast<char>('0' + digit + 10 * borrow);
    }
    return Decimal(Decimal(top.substr(0, left) + (right ? "." + top.substr(left) : "")).canonical());
}

// ---------------------------------------------------------------- errors

ApiException::ApiException(std::string code, std::string message, StatusCode statusCode, std::string clientRequestId, std::string connectionId)
    : std::runtime_error(message.empty() ? code : message), code_(std::move(code)), message_(std::move(message)), statusCode_(statusCode),
      clientRequestId_(std::move(clientRequestId)), connectionId_(std::move(connectionId)) {}

TradeOutcomeUnknown::TradeOutcomeUnknown(std::string operation, std::string clientRequestId, StatusCode statusCode, std::string cause, std::string connectionId)
    : ApiException(OUTCOME_UNKNOWN,
                   std::string(OUTCOME_UNKNOWN) + ": " + operation + " " + clientRequestId + " lost its answer (" + statusName(statusCode) +
                       "); it may or may not have been executed and was not sent again. Check your positions.",
                   statusCode, clientRequestId, std::move(connectionId)),
      operation_(std::move(operation)), cause_(std::move(cause)) {}

bool TradeOutcomeUnknown::isUnknown(StatusCode status) {
    switch (status) {
        case StatusCode::UNAVAILABLE:
        case StatusCode::DEADLINE_EXCEEDED:
        case StatusCode::UNKNOWN:
        case StatusCode::INTERNAL:
        case StatusCode::CANCELLED:
            return true;
        default:
            return false;
    }
}

// ---------------------------------------------------------------- cancellation

CancellationToken::CancellationToken() : state_(std::make_shared<State>()) {}

void CancellationToken::cancel() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->cancelled) return;
    state_->cancelled = true;
    for (auto& hook : state_->hooks) hook.second();
    state_->changed.notify_all();
}

bool CancellationToken::cancelled() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->cancelled;
}

bool CancellationToken::waitFor(std::chrono::milliseconds time) const {
    time = std::min<std::chrono::milliseconds>(time, std::chrono::hours(24 * 365));  // a larger one overflows the clock
    std::unique_lock<std::mutex> lock(state_->mutex);
    return state_->changed.wait_for(lock, time, [this] { return state_->cancelled; });
}

}  // namespace tradelocker
}  // namespace metarpc

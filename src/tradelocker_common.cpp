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
    std::unique_lock<std::mutex> lock(state_->mutex);
    return state_->changed.wait_for(lock, time, [this] { return state_->cancelled; });
}

}  // namespace tradelocker
}  // namespace metarpc

# Trading safely

The five trading calls are `orderSend`, `orderCancel`, `orderModify`, `positionClose` and `positionModify`.
**The SDK sends each of them exactly once.** Sending an order twice could open two positions.

The code on this page needs:

```cpp
#include <metarpc/tradelocker.hpp>
#include <iostream>
using namespace metarpc::tradelocker;
```

## From the order to the close

```cpp
TradeLockerService service(account);
TradeLockerSugar sugar(service);

MarketResult bought = sugar.buyMarketAndWait("EURUSD", 1000);   // send, wait for the result, read its position
if (!bought.position || bought.existedBefore || !bought.filled) {
    std::cout << "WARNING: " << bought.note << std::endl;         // check your positions before you do anything else
    return;
}
const std::string id = bought.position->id();
service.waitForResult(sugar.protect(id, "1.05"));                 // stop loss
service.waitForResult(sugar.close(id, *bought.filled));           // only the units this order bought
```

`examples/trading.cpp` is the full flow: it does not start when the symbol already has a position, it still tries once to close when the stop loss is refused,
it handles Ctrl+C, it touches only the position that the order itself names, and on every way out it prints a warning unless the position is known to be closed.

An answer can be `SUBMITTED`, without a position id. Never use `command.position_id()` before you waited for the result.
On TradeLocker every accepted order answers `SUBMITTED` first. The position id comes later.

## Command states

| State | Meaning |
| :-- | :-- |
| `ACCEPTED`, `DISPATCHING` | the service has it and is sending it to the broker |
| `SUBMITTED` | sent, result not known yet. A limit or stop order stays here while it waits at the broker |
| `COMPLETED` | **processing finished.** It does not mean "fully filled": the order may be filled in part, or cancelled by the broker. Read the real size from the position |
| `REJECTED` | refused, see `error_code()`. This is not an exception |
| `EXPIRED_BEFORE_DISPATCH` | never sent to the broker |
| `EXECUTION_UNKNOWN` | nobody knows; neither success nor failure |

`COMPLETED`, `REJECTED` and `EXPIRED_BEFORE_DISPATCH` are final. `waitForResult` waits up to 45 seconds for one of them. After that it returns the last state, whatever it is.

## When the answer is lost

The network can fail after the order was sent. Then nobody knows yet whether it was executed. The SDK throws `TradeOutcomeUnknown`:

```cpp
try {
    sugar.buyMarket("EURUSD", 1000);
} catch (const TradeOutcomeUnknown& lost) {
    auto command = service.resolveOutcome(lost);  // only reads, never sends the order again
    if (!command) {
        // the service has no record. That alone proves nothing: check the open positions before you decide anything
    }
}
```

`lost.operation()`, `lost.clientRequestId()` and `lost.connectionId()` name the trade. `resolveOutcome` asks on that connection, also after you connected again.
When the service cannot be reached it throws the same `TradeOutcomeUnknown` again. When the service refuses the question you also get `TradeOutcomeUnknown`, with the reason in `cause()`:
the question was refused, not the order.

You get this error:

* after the statuses `UNAVAILABLE`, `DEADLINE_EXCEEDED`, `UNKNOWN`, `INTERNAL` and `CANCELLED`
* after a status that the network made up, for example for a stream reset or a proxy's error page
* when the service says OK but sends no command
* when you cancel the token, or close the account, while the order is on its way

A refusal has a reason from the service, and it is an `ApiException` with `clientRequestId()`.
A token that was already cancelled before the order was sent gives an `ApiException` with the code `CANCELLED`. Then nothing was sent.

## Request ids

Every trade carries a `client_request_id` of 8 to 100 characters (`A-Z a-z 0-9 _ -`). The SDK makes one when you give none.
The same id on the same connection is never executed twice. On another connection it is a new order.
When you used one id on several connections, say which one you mean (`WaitOptions::connectionId`). Else you get `AMBIGUOUS_REQUEST_ID`; the SDK never guesses.

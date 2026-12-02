# TradeLockerSugar

The top layer: one line per trade. Quantities are units, not lots.

The code on this page needs:

```cpp
#include <metarpc/tradelocker.hpp>
#include <iostream>
using namespace metarpc::tradelocker;
```

```cpp
TradeLockerSugar sugar(account);
MarketResult bought = sugar.buyMarketAndWait("EURUSD", 1000);
if (bought.position) {
    std::cout << "open: " << bought.position->quantity().value() << std::endl;   // the real size
} else {
    std::cout << bought.note << std::endl;                                        // a position may be open: check
    for (const auto& p : bought.candidates) std::cout << "new or changed: " << p.id() << std::endl;   // may be somebody else's: do not close it blindly
}
```

## Which position is yours

Only the position that the service names in the command is the position of your order. Another program, or you by hand, can open one of the same size at the same moment.

* `position` is empty when the service names none, or when it is not there. Then `filled` is empty too, `candidates` lists the positions of the symbol that are new or different now, and `note` says so in words. Look, but do not close them blindly
* `filled` is never more than you ordered. When the numbers do not fit, it is empty
* `olderChanged` lists positions that were there before and are gone, smaller or on the other side now. Your order may have closed them. Do not send it again as if nothing had happened

| Method | What it does |
| :-- | :-- |
| `buyMarketAndWait`, `sellMarketAndWait` | `(symbol, units)`: sends, waits for the result, reads the position the service names |
| `buyMarket`, `sellMarket` | `(symbol, units)`: sends and returns the first answer, which can be `SUBMITTED` without a position id |
| `buyLimit`, `sellLimit`, `buyStop`, `sellStop` | `(symbol, units, price, stopLoss, takeProfit)` |
| `protect(positionId, stopLoss, takeProfit)` | a value left out is not changed |
| `clearProtection(positionId, stopLoss, takeProfit)` | removes the stop loss and/or take profit |
| `close(positionId, units)` | closes this many units of a position |
| `close(positionId)` | reads the size of the position and closes all of it, also units that were there before your order |
| `closeAll(symbol)` | closes positions one after another and returns one result for each |

## A position that was there before

Some accounts keep one position per symbol and add every order to it. Then `MarketResult` has `existedBefore == true`, and:

* `filled` are the units of your order. It is empty when that is not clear, for example when the order went against the position
* `protect` would change the stop of the whole position, also of the units that were there before
* `close(id)` would close all of it. To close only your units: `if (result.filled) sugar.close(id, *result.filled);` When `filled` is empty, stop and check the account

## Stopping

Give a `CancellationToken` in the options to stop from another thread. Before the order is sent you get an `ApiException` with the code `CANCELLED`.
After it was sent you always get an exception, never a normal return: `MarketStopped` with `result()`, `CloseAllStopped` with `results()`, `WaitStopped` with `last()`.
All three are `TradeOutcomeUnknown`, so the request id is never lost.
`CloseAllStopped` names a close whose end is not known, when there is one. A stop before `closeAll` sent anything gives a plain `ApiException`: `CANCELLED`, or `CLIENT_CLOSED` when you closed the account.

## closeAll

It returns a `CloseResult` for every position: the position id, the request id, and the command or the error. No result is lost, also when you stop it (`CloseAllStopped`).
It goes on after a refusal. It stops after a close whose outcome is unknown (`outcomeUnknown`); the positions after that have `attempted == false`.
A command in the result can still be `SUBMITTED`: call `waitForResult`, or read the positions again.

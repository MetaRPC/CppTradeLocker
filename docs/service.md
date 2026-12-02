# TradeLockerService

The middle layer: decimals, symbol names, and waiting for the result of a trade.

The code on this page needs:

```cpp
#include <metarpc/tradelocker.hpp>
#include <iostream>
using namespace metarpc::tradelocker;
```

```cpp
TradeLockerService service(account);
auto balance = service.balance();
auto quote = service.quote("EURUSD");
if (quote.bid) std::cout << quote.bid->str() << std::endl;
auto positions = service.positions("EURUSD");
```

| Method | What it does |
| :-- | :-- |
| `balance()`, `equity()` | a `Decimal`, or empty when not available |
| `symbol(nameOrId)` | finds an instrument by name or id |
| `symbolById(id)` | finds an instrument by its id only |
| `quote(symbol)` | bid and ask |
| `positions(symbol)` | open positions, all or of one symbol |
| `order(symbol, side, type, quantity, price, stopLoss, takeProfit, options)` | places an order, sent exactly once |
| `waitForResult(command, options)` | waits until a command has its final state |
| `waitForResult(operation, clientRequestId, options)` | the same for an id you kept |
| `resolveOutcome(lost or command, options)` | asks what became of a trade whose answer was lost |

`side` is `buy` or `sell`. `type` is `market`, `limit` or `stop`. `quantity` is in units.
`options` can hold your own `clientRequestId`, a `connectionId` and a `cancel` token.

## One operation, one connection

Every operation remembers the connection it started on and uses it for every step. When another thread connects another account meanwhile, the operation does not move.
The same id can be used for another account after a disconnect. What was started before then ends with `CONNECTION_CHANGED`, and nothing more is sent.

## Symbols

Symbol ids belong to one account, so the list is kept per connection, until the next `connect` or `disconnect` of it. A symbol that is not in the list is looked up once more.
A name must be exact, or differ only in upper and lower case (A to Z). When several names fit, you get `SYMBOL_AMBIGUOUS` and nothing is sent. A name wins over an id.


# TradeLockerAccount

The code on this page needs:

```cpp
#include <metarpc/tradelocker.hpp>
#include <iostream>
using namespace metarpc::tradelocker;
```

The low layer. One method per API call. Messages are in the namespace `metarpc::tradelocker::api`.
Every method waits for its answer. Several threads may use one account at the same time.

| Method | What it does |
| :-- | :-- |
| `authenticateWithPassword(email, password, server)` | signs in |
| `authenticate(request)` | the raw sign-in call |
| `connect(accountId, grantId)` | opens one account |
| `connectByToken()` | checks the connection |
| `reconnect(force)` | repairs the broker link |
| `disconnect(connectionId)` | closes the current connection, or the one you name |
| `connectionIds()` | the connections this object opened, or tried to open, and did not close |
| `disconnectAll()` | closes all of them and returns the ids that failed |
| `isTrial()` | true with the key `TRIAL` |
| `close()` | closes the network channel and stops the streams; it does not disconnect |
| `getCapabilities()` | what the service supports; needs no connection |
| `accountSummary()` | balance, equity, margin, profit |
| `openedOrders()` | open positions and pending orders |
| `history(request)` | deals, at most 31 days, `limit` 1 to 1000; usually only the current broker session, see below |
| `journal()` | recent events and commands |
| `symbols()` | all instruments |
| `symbolInfo(symbolId)` | one instrument |
| `quote(symbolId)` | bid and ask |
| `requiredMargin(request)` | the service answers `REQUIRED_MARGIN_UNSUPPORTED` on TradeLocker |
| `bars(request)` | price bars: M1 M5 M15 M30 H1 H4 D1 W1 MN1, at most 31 days, `limit` 1 to 1000 |
| `getCommand(operation, clientRequestId, options)` | stored state of a trading command, on the connection it was sent on |
| `connectionOf(operation, clientRequestId)` | the connection a trade was sent on |
| `orderSend(request, options)` | places an order |
| `orderCancel(request, options)` | cancels a pending order |
| `orderModify(request, options)` | changes a pending order |
| `positionClose(request, options)` | closes a position or part of it; the quantity is required |
| `positionModify(request, options)` | changes stop loss or take profit |
| `onQuotes(symbolIds, handlers)` | stream of prices, 1 to 20 symbols |
| `onTrade(handlers)` | stream of positions and orders |
| `onAccount(handlers)` | stream of account figures |

Reads are tried up to three times when the service is briefly unavailable (status `UNAVAILABLE`). Nothing else is repeated.
gRPC's own retries are off.

Every call takes `CallOptions` at the end: a connection id, a cancellation token, a time limit. Without a connection id a call uses the current connection
at the moment it starts, and its retries stay on that connection. Time limits are more than zero and at most 24 hours.

The trading calls return a `TradeCommand`: the answer, and the connection it was sent on. `message()` is the raw message.

## Rows

`history` and `bars` return at most 1000 rows (that is also the default `limit`). Read `has_more`, and ask again for the rest of the range.
A range of 31 days holds about 4 weekly bars or 1 monthly bar.

TradeLocker usually returns only the current session of the broker. Read `coverage`: `CURRENT_PROVIDER_SESSION` or `REQUESTED_INTERVAL`.
The profit, commission and swap of a deal are often absent.

## Numbers

Money, prices and quantities are decimal text on the wire. `Decimal` holds that text and checks it.

```cpp
*request.mutable_price() = dec("1.10001");             // a double does not compile
auto balance = toDecimal(summary.balance());           // empty means "not available", never zero
```

Quantities are units, not lots.

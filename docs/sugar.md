# TradeLockerSugar

The top layer: one line per trade. Quantities are units, not lots.

```cpp
TradeLockerSugar sugar(account);
MarketResult bought = sugar.buyMarketAndWait("EURUSD", 1000);
if (bought.position) {
    std::cout << "open: " << bought.position->quantity().value() << std::endl;   // the real size
} else {
    std::cout << bought.note << std::endl;                                        // a position may be open: check
}
```

| Method | What it does |
| :-- | :-- |
| `buyMarketAndWait`, `sellMarketAndWait` | `(symbol, units)`: sends, waits for the result, finds the position |
| `buyMarket`, `sellMarket` | `(symbol, units)`: sends and returns the first answer, which can be `SUBMITTED` without a position id |
| `buyLimit`, `sellLimit`, `buyStop`, `sellStop` | `(symbol, units, price, stopLoss, takeProfit)` |
| `protect(positionId, stopLoss, takeProfit)` | a value left out is not changed |
| `clearProtection(positionId, stopLoss, takeProfit)` | removes the stop loss and/or take profit |
| `close(positionId, units)` | closes a part of a position. Without `units` it reads the size of the position and closes all of it |
| `closeAll(symbol)` | closes positions one after another and returns one result for each |

## closeAll

It returns a `CloseResult` for every position: the position id, the request id, and the command or the error. Once it has begun it does not throw, so no result is lost.
It goes on after a refusal. It stops after a close whose outcome is unknown (`outcomeUnknown`); the positions after that have `attempted == false`.
A command in the result can still be `SUBMITTED`: call `waitForResult`, or read the positions again.

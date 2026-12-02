# Streaming

The code on this page needs:

```cpp
#include <metarpc/tradelocker.hpp>
#include <iostream>
using namespace metarpc::tradelocker;
```

```cpp
StreamHandlers handlers;
handlers.onEvent = [](const api::StreamEvent& event) { std::cout << event.quote().bid().value() << std::endl; };
handlers.onReconnect = [](const StreamReconnect& again) { std::cout << again.stream << ": " << again.reason.code() << std::endl; };

Stream stream = account.onQuotes({symbolId}, handlers);
stream.waitFor(std::chrono::seconds(30));
stream.cancel();
```

* `onQuotes(symbolIds, handlers)`: prices of 1 to 20 symbols
* `onTrade(handlers)`: positions and orders. Every event is the full list. The list also comes again and again while nothing changed
  (about 10 times a second), so compare it with the one before
* `onAccount(handlers)`: account figures, at least once a second

Both handlers of a stream run on one thread of the stream, never on yours and never at the same time. Keep the `Stream` object as long as you want events: when it is destroyed the stream ends.
A stream belongs to the connection and the account it was started on, also after you connected another account.

## Slow handlers

A slow handler does not get old news. While it runs, the SDK keeps only the newest: `onQuotes` the newest price of each symbol, `onTrade` and `onAccount` the newest list.
So events can be left out. `event.timestamp_ms()` says how old an event is.

| Method | What it does |
| :-- | :-- |
| `cancel()` | stops the stream, from any thread or from inside a handler |
| `wait()` | waits for the end and throws the error that ended the stream |
| `waitFor(time)` | the same, but returns `false` when the stream is still running |
| `reconnects()` | how often the stream had to subscribe again |

## When a stream subscribes again

It waits 0.5 seconds at first and 10 seconds at most; the time starts again after an event arrived. It subscribes again:

* when the service is briefly unavailable or busy (`RATE_LIMITED`, `AUTHORITY_BUSY`), or asks for it
* when the network link breaks
* when no event came for 45 seconds (`STREAM_SILENT`); ping messages notice a dead link earlier
* when the service ends the stream normally (`STREAM_ENDED`), which happens on every update of the service

Event sequence numbers then start again. `onReconnect`, when you give it, is called first with the stream name, the reason and the wait. An exception in it is ignored.

`cancel()` ends a stream quietly. Any other error ends it, and `wait()` throws that error.

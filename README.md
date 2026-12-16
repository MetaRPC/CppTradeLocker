# CppTradeLocker SDK (preview): C++ SDK for the MetaRPC TradeLocker API

[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)

Read accounts, stream prices and trade on TradeLocker from C++17. You talk to the MetaRPC cloud over gRPC, so you run no trading terminal.

> **Demo accounts only for now.** The production service currently accepts TradeLocker demo accounts, not live ones.

> **Preview.** The method names of this SDK may still change. Test with a demo account before you rely on it.

**Before you connect.** [Estimate the cost](https://mrpc.pro/tools/terminal-cost?lang=en&utm_source=github&utm_medium=referral&utm_campaign=provider_sdk_setup&utm_content=cpptradelocker_en). Select **cTrader / TradeLocker**, set the number of connected accounts and enter zero copiers for an API-only estimate. [Preview the C++ REST request](https://livecodes.io/?mode=result&config=https://raw.githubusercontent.com/MetaRPC/MetaRPC/0243b5b48ba2d9336d17efe451fc492f5b6d1d2a/request-lab/livecodes.json&htmlAttrs=data-lab%3D%22tl--cpp%22) without credentials. [Check the public TradeLocker REST contract](https://mrpc.pro/openapi/tl.json) or [run the Postman and Bruno checks](https://github.com/MetaRPC/MetaRPC/tree/main/api-clients). The SDK below uses gRPC.

<details>
<summary>Cost calculator in 16 languages</summary>

[English](https://mrpc.pro/tools/terminal-cost?lang=en&utm_source=github&utm_medium=referral&utm_campaign=provider_sdk_setup&utm_content=cpptradelocker_en) · [Español](https://mrpc.pro/tools/terminal-cost?lang=es&utm_source=github&utm_medium=referral&utm_campaign=provider_sdk_setup&utm_content=cpptradelocker_es) · [Português](https://mrpc.pro/tools/terminal-cost?lang=pt&utm_source=github&utm_medium=referral&utm_campaign=provider_sdk_setup&utm_content=cpptradelocker_pt) · [Français](https://mrpc.pro/tools/terminal-cost?lang=fr&utm_source=github&utm_medium=referral&utm_campaign=provider_sdk_setup&utm_content=cpptradelocker_fr) · [Русский](https://mrpc.pro/tools/terminal-cost?lang=ru&utm_source=github&utm_medium=referral&utm_campaign=provider_sdk_setup&utm_content=cpptradelocker_ru) · [中文](https://mrpc.pro/tools/terminal-cost?lang=zh&utm_source=github&utm_medium=referral&utm_campaign=provider_sdk_setup&utm_content=cpptradelocker_zh) · [日本語](https://mrpc.pro/tools/terminal-cost?lang=ja&utm_source=github&utm_medium=referral&utm_campaign=provider_sdk_setup&utm_content=cpptradelocker_ja) · [한국어](https://mrpc.pro/tools/terminal-cost?lang=ko&utm_source=github&utm_medium=referral&utm_campaign=provider_sdk_setup&utm_content=cpptradelocker_ko) · [العربية](https://mrpc.pro/tools/terminal-cost?lang=ar&utm_source=github&utm_medium=referral&utm_campaign=provider_sdk_setup&utm_content=cpptradelocker_ar) · [हिन्दी](https://mrpc.pro/tools/terminal-cost?lang=hi&utm_source=github&utm_medium=referral&utm_campaign=provider_sdk_setup&utm_content=cpptradelocker_hi) · [Bahasa Indonesia](https://mrpc.pro/tools/terminal-cost?lang=id&utm_source=github&utm_medium=referral&utm_campaign=provider_sdk_setup&utm_content=cpptradelocker_id) · [Türkçe](https://mrpc.pro/tools/terminal-cost?lang=tr&utm_source=github&utm_medium=referral&utm_campaign=provider_sdk_setup&utm_content=cpptradelocker_tr) · [Tiếng Việt](https://mrpc.pro/tools/terminal-cost?lang=vi&utm_source=github&utm_medium=referral&utm_campaign=provider_sdk_setup&utm_content=cpptradelocker_vi) · [ไทย](https://mrpc.pro/tools/terminal-cost?lang=th&utm_source=github&utm_medium=referral&utm_campaign=provider_sdk_setup&utm_content=cpptradelocker_th) · [বাংলা](https://mrpc.pro/tools/terminal-cost?lang=bn&utm_source=github&utm_medium=referral&utm_campaign=provider_sdk_setup&utm_content=cpptradelocker_bn) · [اردو](https://mrpc.pro/tools/terminal-cost?lang=ur&utm_source=github&utm_medium=referral&utm_campaign=provider_sdk_setup&utm_content=cpptradelocker_ur)

</details>

## Build

You need a C++17 compiler, CMake 3.24 or newer, protobuf and gRPC.

```bash
# Debian / Ubuntu
sudo apt install build-essential cmake ninja-build pkg-config libgrpc++-dev libprotobuf-dev protobuf-compiler protobuf-compiler-grpc

# MSYS2 (Windows, UCRT64)
pacman -S mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,pkgconf,protobuf,grpc}

# macOS (Homebrew)
brew install cmake ninja pkg-config protobuf grpc
```

```bash
git clone https://github.com/MetaRPC/CppTradeLocker.git
cd CppTradeLocker
cmake -G Ninja -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

To use it in your own project, start in an empty folder:

```bash
git clone https://github.com/MetaRPC/CppTradeLocker.git
```

Put this into `CMakeLists.txt`, and the program of the quick start into `main.cpp`:

```cmake
cmake_minimum_required(VERSION 3.24)
project(my_app CXX)
add_subdirectory(CppTradeLocker)
add_executable(my_app main.cpp)
target_link_libraries(my_app PRIVATE metarpc::cpptradelocker)
```

Then build it:

```bash
cmake -G Ninja -B build
cmake --build build
```

**Why there are no generated files here.** Generated C++ code works with exactly one protobuf version. So this repository holds only
[proto/tradelocker.proto](proto/tradelocker.proto). CMake runs your own `protoc` on it while it builds, and the result always fits your protobuf.

CMake looks for the CMake packages of gRPC and protobuf first. When they are missing it uses `pkg-config`.
Set `-DMETARPC_USE_PKG_CONFIG=ON` to use `pkg-config` only.

## It costs money while connected

> **An open connection is billed until you call `disconnect`.** The first hour is the minimum. Closing your program does not stop it.
> `DisconnectAtEnd` disconnects everything at the end of a block, also after an error. Make it before `connect`. All examples use it.
> **Catch exceptions in `main()` and in every thread.** An exception that nobody catches ends the program without disconnecting.
>
> Connecting again does **not** close the earlier connection. `account.connectionIds()` lists the ones that may be open, `account.disconnect(id)` closes one, and `account.disconnectAll()` closes all and returns the ids that failed.

> **Ctrl+C:** C++ ends the program at once and runs no destructor, so the connection stays open and billed, and a position may stay open.
> [stop_on_signal.hpp](examples/stop_on_signal.hpp) turns Ctrl+C into a cancelled token. The examples use it: before the buy they stop, after the buy they try once to close,
> they disconnect, and they print a warning when a position or a connection may still be open.
>
> **Closing the window on Windows:** Windows ends the program after about 5 seconds. The examples print their warnings first, then close the position, and disconnect when the close is answered, or 2 seconds after it was sent.
> What takes longer than about 4 seconds may stay open. Nothing helps against the Task Manager or a power cut: check your account, and disconnect with the connection id.

## Quick start

```cpp
#include <metarpc/tradelocker.hpp>
#include <iostream>
using namespace metarpc::tradelocker;

int main() {
    try {
        Options options;
        options.apiKey = "your_mrpc_api_key";             // get yours at https://mrpc.pro/my
        TradeLockerAccount account(options);

        account.authenticateWithPassword("you@example.com", "your_password", "YOUR-SERVER");

        for (const auto& a : account.accounts())          // show the accounts and let the user choose one
            std::cout << a.account_number() << " " << a.name() << (a.live() ? " LIVE" : " demo") << "\n";
        std::cout << "Number of the demo account to use: " << std::flush;
        std::string number, chosen;
        std::getline(std::cin, number);
        for (const auto& a : account.accounts())
            if (a.account_number() == number && !a.live()) chosen = a.account_id();
        if (chosen.empty()) {
            std::cerr << "That is not one of the demo accounts.\n";
            return 1;
        }

        DisconnectAtEnd disconnect(account, [](const std::vector<std::string>& ids) {
            for (const auto& id : ids) std::cerr << "still connected: " << id << "\n";
        });
        account.connect(chosen);
        TradeLockerService service(account);
        if (const auto balance = service.balance()) std::cout << balance->str() << "\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
        return 1;
    }
}
```

Keep passwords and keys out of your source files. The examples read them from environment variables.

**Windows:** gRPC may not find the list of trusted certificates. Then every call fails with `UNAVAILABLE`.
Set the environment variable `GRPC_DEFAULT_SSL_ROOTS_FILE_PATH` to a PEM file, or put the PEM text in `options.rootCertificates`.

## Examples

| File | What it does |
| :-- | :-- |
| [quickstart.cpp](examples/quickstart.cpp) | reads the account and one price |
| [streaming.cpp](examples/streaming.cpp) | prints live prices for 30 seconds |
| [low_level.cpp](examples/low_level.cpp) | raw requests and replies |
| [trading.cpp](examples/trading.cpp) | opens, protects and closes a small position, demo accounts only. It does nothing when you already have a EURUSD position |

The build makes one program of each, for example `./build/quickstart`. They read `MRPC_API_KEY` and
`TRADELOCKER_EMAIL`, `TRADELOCKER_PASSWORD`, `TRADELOCKER_SERVER`.
They show your accounts, let you choose a demo account, refuse live ones, and disconnect at the end.

## Three layers

| Class | Use it for |
| :-- | :-- |
| `TradeLockerAccount` | every API call, one method each |
| `TradeLockerService` | decimals, symbol names, waiting for the result of a trade |
| `TradeLockerSugar` | one-line trading: `buyMarketAndWait`, `protect`, `close` |

## Good to know

- **Quantities are units, not lots.** One standard lot of EURUSD is 100000 units.
- **A missing value means "not available", never zero.** You get an empty `std::optional`.
- **Money, prices and quantities are `Decimal`.** Write `"1.10001"` or `1000`. A `double` does not compile.
- **A trading call is sent exactly once.** If its answer is lost you get `TradeOutcomeUnknown`. Call `resolveOutcome` and check your positions. Do not send the order again blindly.
- **An answer is not the end.** `SUBMITTED` means "sent, result not known yet", and it has no position id. `waitForResult` and `buyMarketAndWait` wait for the result.
- **`COMPLETED` means "processing finished", not "fully filled".** Read the real size from the position.
- `EXECUTION_UNKNOWN` is neither success nor failure. Ask with `resolveOutcome`, then check your positions.
- **An order the broker refuses is not an error.** The command has the state `REJECTED` and an `error_code`. Always read the state.
- **One operation stays on one connection and one account**, also when another thread connects another account meanwhile, or uses the same id for another account.
- **Only the position that the service names belongs to your order.** `MarketResult::position` is empty when the service names none. `candidates` then shows what changed, but any of them may be somebody else's. Size and time prove nothing.
- **On some accounts an order changes a position that was there before.** `MarketResult` then says `existedBefore`, and `filled` are the units of your order. `close(id)` closes all of the position.
- **Cancelling is never swallowed.** After the order was sent it ends in `TradeOutcomeUnknown` (`MarketStopped`, `CloseAllStopped`, `WaitStopped`), which holds what is known.
- Without a key the SDK uses `TRIAL`: about 15 minutes, 3 connections per sign-in, connection ids chosen by the service. Never trade unattended with it. `account.isTrial()` tells you.
- Reads are retried up to twice when the service is briefly unavailable. Streams subscribe again by themselves, also when the network link is dead but still looks open.
- Errors are `ApiException`. Its `code()` holds a stable reason such as `TERMINAL_INSTANCE_NOT_FOUND`.

More in [docs](docs/index.md).

## Tests

`ctest` runs them. They use a fake service inside the test process. They send nothing to the network.

## Links

- REST console: https://tl.mrpc.pro/apiui
- Portal and API keys: https://mrpc.pro/my

## License

[MIT](LICENSE)

#pragma once
// A very small test runner, so that the tests need no library.

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <functional>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace mini {

struct Failure : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct Case {
    const char* name;
    void (*run)();
};

inline std::vector<Case>& cases() {
    static std::vector<Case> all;
    return all;
}

struct Register {
    Register(const char* name, void (*run)()) { cases().push_back({name, run}); }
};

template <class T>
std::string show(const T& value) {
    std::ostringstream out;
    if constexpr (std::is_enum_v<T>) {
        out << static_cast<long long>(value);
    } else {
        out << value;
    }
    return out.str();
}

[[noreturn]] inline void fail(const char* file, int line, const std::string& what) {
    throw Failure(std::string(file) + ":" + std::to_string(line) + ": " + what);
}

/// Runs `action`, which must throw an E. Returns the exception.
template <class E, class F>
E thrown(const char* file, int line, F action) {
    try {
        action();
    } catch (const E& error) {
        return error;
    } catch (const std::exception& error) {
        fail(file, line, std::string("another exception was thrown: ") + error.what());
    }
    fail(file, line, "nothing was thrown");
}

/// Waits until `ready`, for five seconds at most.
template <class F>
bool until(F ready) {
    for (int i = 0; i < 500; ++i) {
        if (ready()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return ready();
}

inline int runAll(int argc, char** argv) {
    const std::string filter = argc > 1 ? argv[1] : "";
    std::atomic<long long> started{0};
    std::atomic<const char*> current{""};
    const auto now = [] { return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
    started = now();
    std::thread([&started, &current, now] {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            if (now() - started > 60) {
                std::cout << "HANGS " << current.load() << std::endl;
                std::_Exit(3);
            }
        }
    }).detach();

    int passed = 0, failed = 0;
    for (const Case& one : cases()) {
        if (std::string(one.name).find(filter) == std::string::npos) continue;
        current = one.name;
        started = now();
        std::string problem;
        try {
            one.run();
        } catch (const std::exception& error) {
            problem = error.what();
            if (problem.empty()) problem = "failed";
        } catch (...) {
            problem = "an unknown exception";
        }
        if (problem.empty()) {
            ++passed;
            std::cout << "ok    " << one.name << std::endl;
        } else {
            ++failed;
            std::cout << "FAIL  " << one.name << "\n      " << problem << std::endl;
        }
    }
    std::cout << passed << " passed, " << failed << " failed" << std::endl;
    std::_Exit(failed == 0 && passed > 0 ? 0 : 1);  // the watchdog thread still runs
}

}  // namespace mini

#define TEST(name)                                     \
    static void name();                                \
    static const mini::Register register_##name(#name, name); \
    static void name()

#define EXPECT(condition)                                                        \
    do {                                                                         \
        if (!(condition)) mini::fail(__FILE__, __LINE__, "not true: " #condition); \
    } while (0)

#define EXPECT_EQ(expected, actual)                                                                                              \
    do {                                                                                                                         \
        const auto wanted_ = (expected);                                                                                         \
        const auto got_ = (actual);                                                                                              \
        if (!(wanted_ == got_)) mini::fail(__FILE__, __LINE__, #actual " is " + mini::show(got_) + ", expected " + mini::show(wanted_)); \
    } while (0)

/// The exception the expression throws.
#define THROWN(type, expression) mini::thrown<type>(__FILE__, __LINE__, [&] { static_cast<void>(expression); })

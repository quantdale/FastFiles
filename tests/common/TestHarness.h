#pragma once

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace fftests {

struct TestCase {
    const char* suite;
    const char* name;
    void (*fn)();
};

struct TestFailure {
    const char* file;
    int line;
    std::string message;
};

class Registry {
public:
    static Registry& Instance() {
        static Registry instance;
        return instance;
    }

    void Add(TestCase testCase) {
        cases_.push_back(testCase);
    }

    const std::vector<TestCase>& Cases() const noexcept {
        return cases_;
    }

private:
    std::vector<TestCase> cases_;
};

class CurrentTestState {
public:
    static CurrentTestState& Instance() {
        static CurrentTestState state;
        return state;
    }

    void Reset() {
        failures_.clear();
    }

    void RecordFailure(const char* file, int line, std::string message) {
        failures_.push_back(TestFailure{file, line, std::move(message)});
    }

    bool HasFailures() const noexcept {
        return !failures_.empty();
    }

    const std::vector<TestFailure>& Failures() const noexcept {
        return failures_;
    }

private:
    std::vector<TestFailure> failures_;
};

struct AbortTestException : std::exception {
    const char* what() const noexcept override { return "Test assertion aborted"; }
};

inline std::string FormatValue(const std::string& value) {
    return "\"" + value + "\"";
}

inline std::string FormatValue(std::string_view value) {
    return "\"" + std::string(value) + "\"";
}

inline std::string FormatValue(const char* value) {
    return value == nullptr ? std::string("nullptr") : ("\"" + std::string(value) + "\"");
}

inline std::string FormatValue(const std::wstring& value) {
    std::string out = "L\"";
    for (wchar_t ch : value) {
        if (ch >= 0x20 && ch <= 0x7E) {
            out.push_back(static_cast<char>(ch));
        } else {
            char buf[16]{};
            std::snprintf(buf, sizeof(buf), "\\x%04X", static_cast<unsigned int>(ch));
            out += buf;
        }
    }
    out.push_back('"');
    return out;
}

inline std::string FormatValue(std::wstring_view value) {
    return FormatValue(std::wstring(value));
}

inline std::string FormatValue(const wchar_t* value) {
    return value == nullptr ? std::string("nullptr") : FormatValue(std::wstring(value));
}

inline std::string FormatValue(const std::u16string& value) {
    std::string out = "u\"";
    for (char16_t ch : value) {
        if (ch >= 0x20 && ch <= 0x7E) {
            out.push_back(static_cast<char>(ch));
        } else {
            char buf[16]{};
            std::snprintf(buf, sizeof(buf), "\\x%04X", static_cast<unsigned int>(ch));
            out += buf;
        }
    }
    out.push_back('"');
    return out;
}

inline std::string FormatValue(std::u16string_view value) {
    return FormatValue(std::u16string(value));
}

inline std::string FormatValue(bool value) {
    return value ? "true" : "false";
}

template <typename T>
std::string FormatValue(const T& value) {
    if constexpr (std::is_enum_v<T>) {
        using Underlying = std::underlying_type_t<T>;
        return std::to_string(static_cast<Underlying>(value));
    } else if constexpr (std::is_pointer_v<T>) {
        if (value == nullptr) {
            return "nullptr";
        }
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "%p", static_cast<const void*>(value));
        return buf;
    } else if constexpr (std::is_arithmetic_v<T>) {
        std::ostringstream oss;
        oss << value;
        return oss.str();
    } else {
        return "<value>";
    }
}

inline bool CheckCondition(bool condition, const char* expr, const char* file, int line, bool fatal) {
    if (!condition) {
        CurrentTestState::Instance().RecordFailure(file, line, std::string("Expected true: ") + expr);
        if (fatal) {
            throw AbortTestException{};
        }
    }
    return condition;
}

template <typename Lhs, typename Rhs>
bool CheckEqual(const Lhs& lhs, const Rhs& rhs, const char* lhsExpr, const char* rhsExpr,
                const char* file, int line, bool fatal) {
    const bool ok = (lhs == rhs);
    if (!ok) {
        std::string msg = std::string("Expected ") + lhsExpr + " == " + rhsExpr +
                          " (actual: " + FormatValue(lhs) + " vs " + FormatValue(rhs) + ")";
        CurrentTestState::Instance().RecordFailure(file, line, std::move(msg));
        if (fatal) {
            throw AbortTestException{};
        }
    }
    return ok;
}

template <typename Lhs, typename Rhs>
bool CheckNotEqual(const Lhs& lhs, const Rhs& rhs, const char* lhsExpr, const char* rhsExpr,
                   const char* file, int line, bool fatal) {
    const bool ok = (lhs != rhs);
    if (!ok) {
        std::string msg = std::string("Expected ") + lhsExpr + " != " + rhsExpr +
                          " (both: " + FormatValue(lhs) + ")";
        CurrentTestState::Instance().RecordFailure(file, line, std::move(msg));
        if (fatal) {
            throw AbortTestException{};
        }
    }
    return ok;
}

struct AutoRegister {
    AutoRegister(const char* suite, const char* name, void (*fn)()) {
        Registry::Instance().Add(TestCase{suite, name, fn});
    }
};

inline int RunAllTests(const char* binaryLabel, int argc, char** argv) {
    std::string exactSuite;
    std::string filterSubstr;
    bool verbose = false;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg.starts_with("--suite=")) {
            exactSuite = std::string(arg.substr(8));
        } else if (arg.starts_with("--filter=")) {
            filterSubstr = std::string(arg.substr(9));
        } else if (arg == "--verbose") {
            verbose = true;
        }
    }

    const auto startAll = std::chrono::steady_clock::now();
    size_t executed = 0;
    size_t failed = 0;

    for (const auto& tc : Registry::Instance().Cases()) {
        if (!exactSuite.empty() && exactSuite != tc.suite) {
            continue;
        }
        const std::string fullName = std::string(tc.suite) + "." + tc.name;
        if (!filterSubstr.empty() && fullName.find(filterSubstr) == std::string::npos) {
            continue;
        }

        ++executed;
        CurrentTestState::Instance().Reset();
        const auto startCase = std::chrono::steady_clock::now();
        try {
            tc.fn();
        } catch (const AbortTestException&) {
            // Failure already recorded.
        } catch (const std::exception& ex) {
            CurrentTestState::Instance().RecordFailure(
                __FILE__, __LINE__, std::string("Unhandled std::exception: ") + ex.what());
        } catch (...) {
            CurrentTestState::Instance().RecordFailure(
                __FILE__, __LINE__, "Unhandled unknown exception");
        }
        const double caseMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - startCase).count();

        if (CurrentTestState::Instance().HasFailures()) {
            ++failed;
            std::fprintf(stderr, "[FAIL] %s (%.2f ms)\n", fullName.c_str(), caseMs);
            for (const auto& failure : CurrentTestState::Instance().Failures()) {
                std::fprintf(stderr, "  %s:%d: %s\n",
                             failure.file, failure.line, failure.message.c_str());
            }
        } else if (verbose) {
            std::fprintf(stdout, "[PASS] %s (%.2f ms)\n", fullName.c_str(), caseMs);
        }
    }

    const double totalMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - startAll).count();

    if (executed == 0) {
        std::fprintf(stderr, "[FAIL] %s: matched 0 tests\n", binaryLabel);
        return 1;
    }

    if (failed == 0) {
        std::fprintf(stdout, "[PASS] %s: %zu/%zu passed (%.1f ms)\n",
                     binaryLabel, executed, executed, totalMs);
        return 0;
    }

    std::fprintf(stderr, "[FAIL] %s: %zu/%zu failed (%.1f ms)\n",
                 binaryLabel, failed, executed, totalMs);
    return 1;
}

} // namespace fftests

#define FF_TEST(Suite, Name)                                                                  \
    static void ff_test_fn_##Suite##_##Name();                                                \
    static const ::fftests::AutoRegister ff_test_reg_##Suite##_##Name(                        \
        #Suite, #Name, &ff_test_fn_##Suite##_##Name);                                         \
    static void ff_test_fn_##Suite##_##Name()

#define FF_EXPECT_TRUE(expr)                                                                  \
    (void)::fftests::CheckCondition(static_cast<bool>(expr), #expr, __FILE__, __LINE__, false)
#define FF_EXPECT_FALSE(expr)                                                                 \
    (void)::fftests::CheckCondition(!static_cast<bool>(expr), "!(" #expr ")", __FILE__, __LINE__, false)
#define FF_REQUIRE_TRUE(expr)                                                                 \
    (void)::fftests::CheckCondition(static_cast<bool>(expr), #expr, __FILE__, __LINE__, true)
#define FF_REQUIRE_FALSE(expr)                                                                \
    (void)::fftests::CheckCondition(!static_cast<bool>(expr), "!(" #expr ")", __FILE__, __LINE__, true)

#define FF_EXPECT_EQ(lhs, rhs)                                                                \
    (void)::fftests::CheckEqual((lhs), (rhs), #lhs, #rhs, __FILE__, __LINE__, false)
#define FF_REQUIRE_EQ(lhs, rhs)                                                               \
    (void)::fftests::CheckEqual((lhs), (rhs), #lhs, #rhs, __FILE__, __LINE__, true)
#define FF_EXPECT_NE(lhs, rhs)                                                                \
    (void)::fftests::CheckNotEqual((lhs), (rhs), #lhs, #rhs, __FILE__, __LINE__, false)
#define FF_REQUIRE_NE(lhs, rhs)                                                               \
    (void)::fftests::CheckNotEqual((lhs), (rhs), #lhs, #rhs, __FILE__, __LINE__, true)

#define FF_TEST_MAIN(BinaryLabel)                                                             \
    int main(int argc, char** argv) {                                                         \
        return ::fftests::RunAllTests(BinaryLabel, argc, argv);                               \
    }

#pragma once

// A deliberately tiny unit-test framework (no external dependencies).
//   TEST(name) { CHECK(cond); CHECK_EQ(a, b); CHECK_THROWS(expr); }
//   int main() { return mtest::runAll(); }

#include <filesystem>
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace mtest {

struct TestCase {
    const char* name;
    std::function<void()> fn;
};

struct Failure {
    std::string message;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> tests;
    return tests;
}

inline long& checkCount() {
    static long count = 0;
    return count;
}

struct Registrar {
    Registrar(const char* name, std::function<void()> fn) { registry().push_back({name, std::move(fn)}); }
};

inline int runAll() {
    int failed = 0;
    for (const TestCase& t : registry()) {
        try {
            t.fn();
            std::cout << "[PASS] " << t.name << "\n";
        } catch (const Failure& f) {
            ++failed;
            std::cout << "[FAIL] " << t.name << "\n       " << f.message << "\n";
        } catch (const std::exception& e) {
            ++failed;
            std::cout << "[FAIL] " << t.name << "\n       unexpected exception: " << e.what() << "\n";
        }
    }
    std::cout << (registry().size() - failed) << "/" << registry().size() << " tests passed, " << checkCount()
              << " checks\n";
    return failed == 0 ? 0 : 1;
}

// Creates an empty scratch directory under the system temp folder.
inline std::string freshDir(const std::string& name) {
    auto dir = std::filesystem::temp_directory_path() / ("minidb_test_" + name);
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir.string();
}

}  // namespace mtest

#define MT_CONCAT_INNER(a, b) a##b
#define MT_CONCAT(a, b) MT_CONCAT_INNER(a, b)

#define TEST(name)                                                    \
    static void name();                                               \
    static mtest::Registrar MT_CONCAT(registrar_, name)(#name, name); \
    static void name()

#define MT_FAIL(msg)                                                    \
    do {                                                                \
        std::ostringstream mt_os;                                       \
        mt_os << __FILE__ << ":" << __LINE__ << ": " << msg;            \
        throw mtest::Failure{mt_os.str()};                              \
    } while (0)

#define CHECK(...)                                                \
    do {                                                          \
        ++mtest::checkCount();                                    \
        if (!(__VA_ARGS__)) MT_FAIL("CHECK(" #__VA_ARGS__ ") failed"); \
    } while (0)

#define CHECK_EQ(a, b)                                                                          \
    do {                                                                                        \
        ++mtest::checkCount();                                                                  \
        const auto& mt_a = (a);                                                                 \
        const auto& mt_b = (b);                                                                 \
        if (!(mt_a == mt_b)) MT_FAIL("CHECK_EQ(" #a ", " #b ") failed: " << mt_a << " vs " << mt_b); \
    } while (0)

#define CHECK_THROWS(expr)                                        \
    do {                                                          \
        ++mtest::checkCount();                                    \
        bool mt_thrown = false;                                   \
        try {                                                     \
            expr;                                                 \
        } catch (const std::exception&) {                         \
            mt_thrown = true;                                     \
        }                                                         \
        if (!mt_thrown) MT_FAIL("expected exception from: " #expr); \
    } while (0)

// Like CHECK_THROWS but also requires the message to contain `substr`.
#define CHECK_THROWS_MSG(expr, substr)                                                       \
    do {                                                                                     \
        ++mtest::checkCount();                                                               \
        std::string mt_msg;                                                                  \
        bool mt_thrown = false;                                                              \
        try {                                                                                \
            expr;                                                                            \
        } catch (const std::exception& e) {                                                  \
            mt_thrown = true;                                                                \
            mt_msg = e.what();                                                               \
        }                                                                                    \
        if (!mt_thrown) MT_FAIL("expected exception from: " #expr);                          \
        if (mt_msg.find(substr) == std::string::npos)                                        \
            MT_FAIL("exception message '" << mt_msg << "' does not contain '" << substr << "'"); \
    } while (0)

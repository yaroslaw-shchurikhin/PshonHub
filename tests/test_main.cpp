#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <cstdio>
#include <cstdlib>

namespace {

// Выводит имя каждого теста до его запуска при PH_TEST_TRACE=1: на Windows при падении
// процесса по коду 0xc0000374 буферизованный stdout иначе теряется.
class trace_listener_t final : public doctest::IReporter {
public:
    explicit trace_listener_t(const doctest::ContextOptions&) : m_enabled(std::getenv("PH_TEST_TRACE") != nullptr) {}

    void report_query(const doctest::QueryData&) override {}
    void test_run_start() override {}

    void test_run_end(const doctest::TestRunStats&) override {
        if (m_enabled) {
            std::fprintf(stderr, "[all-done]\n");
            std::fflush(stderr);
        }
    }

    void test_case_start(const doctest::TestCaseData& in) override {
        if (m_enabled) {
            std::fprintf(stderr, "[test] %s:%u: %s\n", in.m_file.c_str(), in.m_line, in.m_name);
            std::fflush(stderr);
        }
    }

    void test_case_reenter(const doctest::TestCaseData&) override {}

    void test_case_end(const doctest::CurrentTestCaseStats&) override {
        if (m_enabled) {
            std::fprintf(stderr, "[done]\n");
            std::fflush(stderr);
        }
    }

    void test_case_exception(const doctest::TestCaseException&) override {}
    void subcase_start(const doctest::SubcaseSignature&) override {}
    void subcase_end() override {}
    void log_assert(const doctest::AssertData&) override {}
    void log_message(const doctest::MessageData&) override {}
    void test_case_skipped(const doctest::TestCaseData&) override {}

private:
    bool m_enabled = false;
};

REGISTER_LISTENER("ph_trace", 1, trace_listener_t);

} // namespace

#pragma once

#include "core/cancel.hpp"
#include "core/result.hpp"

#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace ph::tools {

struct process_options_t {
    std::chrono::milliseconds m_timeout{60'000};
    size_t m_max_output = 32 * 1024 * 1024; // защита от неограниченного вывода
    cancel_token_t m_cancel;
    std::filesystem::path m_working_dir; // пусто — наследовать рабочий каталог процесса
};

struct process_result_t {
    int m_exit_code = -1;
    std::string m_stdout;
    std::string m_stderr;
};

// Запуск внешней программы без командной оболочки: аргументы передаются как есть,
// поэтому интерпретация спецсимволов shell невозможна. Блокирует вызывающий поток —
// вызывать только из рабочих потоков.
result_t<process_result_t> run_process(const std::filesystem::path& executable, const std::vector<std::string>& args,
                                       const process_options_t& options);

std::optional<std::filesystem::path> find_in_path(std::string_view name);

} // namespace ph::tools

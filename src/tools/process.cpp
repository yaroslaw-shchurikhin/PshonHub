#include "tools/process.hpp"

#include "core/log.hpp"

#include <boost/asio/io_context.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/readable_pipe.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/process/environment.hpp>
#include <boost/process/process.hpp>
#include <boost/process/stdio.hpp>

#if defined(_WIN32)
#include <boost/process/windows/default_launcher.hpp>
#include <windows.h>
#endif

#include <array>
#include <functional>
#include <format>

namespace ph::tools {

namespace asio = boost::asio;
namespace bp = boost::process;

namespace {

constexpr std::string_view k_log = "process";

#if defined(_WIN32)
// На Windows консольные утилиты не должны открывать окно консоли.
struct hide_console_t {
    boost::system::error_code on_setup(bp::windows::default_launcher& launcher, const bp::filesystem::path&,
                                       const std::wstring&) {
        launcher.creation_flags |= CREATE_NO_WINDOW;
        return {};
    }
};
#endif

void read_all(asio::readable_pipe& pipe, std::string& out, std::array<char, 16384>& buffer, size_t limit,
              bool& overflow, const std::function<void()>& on_overflow) {
    // limit передан по значению — захватываем копию, остальное живёт до конца io.run().
    pipe.async_read_some(asio::buffer(buffer), [&pipe, &out, &buffer, limit, &overflow, &on_overflow](
                                                   const boost::system::error_code& ec, size_t n) {
        if (n > 0) {
            if (out.size() + n > limit) {
                overflow = true;
                on_overflow();
                return;
            }
            out.append(buffer.data(), n);
        }
        if (!ec) {
            read_all(pipe, out, buffer, limit, overflow, on_overflow);
        }
    });
}

} // namespace

std::optional<std::filesystem::path> find_in_path(std::string_view name) {
    const auto path = bp::environment::find_executable(std::string(name));
    if (path.empty()) {
        return std::nullopt;
    }
    return std::filesystem::path(path.native());
}

result_t<process_result_t> run_process(const std::filesystem::path& executable, const std::vector<std::string>& args,
                                       const process_options_t& options) {
    if (options.m_cancel.cancelled()) {
        return make_error(errc_t::cancelled, "cancelled");
    }
    asio::io_context io;
    asio::readable_pipe out_pipe(io);
    asio::readable_pipe err_pipe(io);
    process_result_t result;

    std::optional<bp::process> proc;
    try {
        // Boost.Process использует собственный тип пути (boost::filesystem на Windows).
        proc.emplace(io, bp::filesystem::path(executable.native()), args,
                     bp::process_stdio{nullptr, out_pipe, err_pipe}
#if defined(_WIN32)
                     ,
                     hide_console_t{}
#endif
        );
    } catch (const std::exception& e) {
        return make_error(errc_t::external_tool, std::format("cannot start {}: {}", executable.string(), e.what()));
    }

    bool overflow = false;
    bool timed_out = false;
    bool cancelled = false;
    std::array<char, 16384> out_buffer{};
    std::array<char, 16384> err_buffer{};
    const std::function<void()> kill = [&] {
        boost::system::error_code ec;
        proc->terminate(ec);
    };
    read_all(out_pipe, result.m_stdout, out_buffer, options.m_max_output, overflow, kill);
    read_all(err_pipe, result.m_stderr, err_buffer, 1024 * 1024, overflow, kill);

    asio::steady_timer timer(io);
    timer.expires_after(options.m_timeout);
    timer.async_wait([&](const boost::system::error_code& ec) {
        if (!ec) {
            timed_out = true;
            kill();
        }
    });

    // Отмена приходит из другого потока — переносим её в поток io.
    auto subscription = options.m_cancel.on_cancel([&] {
        asio::post(io, [&] {
            cancelled = true;
            kill();
        });
    });

    int exit_code = -1;
    proc->async_wait([&](const boost::system::error_code& ec, int code) {
        exit_code = ec ? -1 : code;
        timer.cancel();
    });
    io.run();
    subscription.reset();
    // io.run() возвращается только после завершения процесса и дочитывания обоих пайпов.
    result.m_exit_code = exit_code;

    if (cancelled) {
        return make_error(errc_t::cancelled, "cancelled");
    }
    if (timed_out) {
        return make_error(errc_t::timeout, std::format("{} timed out", executable.filename().string()));
    }
    if (overflow) {
        return make_error(errc_t::limit_exceeded, std::format("{} produced too much output", executable.filename().string()));
    }
    log::trace(k_log, "{} exited with {}", executable.filename().string(), exit_code);
    return result;
}

} // namespace ph::tools

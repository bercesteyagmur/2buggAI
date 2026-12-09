#include "ProcessRunner.h"
#include "RunControl.h"
#include "Utf8.h"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace {

using Clock = std::chrono::steady_clock;

constexpr size_t MAX_CAPTURE = 12 * 1024 * 1024;   // beyond this the middle of the output is dropped
constexpr size_t KEEP_HEAD = 2 * 1024 * 1024;
constexpr size_t KEEP_TAIL = 6 * 1024 * 1024;

const std::vector<std::pair<std::string, std::string>>& nonInteractiveEnv() {
    static const std::vector<std::pair<std::string, std::string>> env = {
        {"CI", "1"},
        {"COREPACK_ENABLE_DOWNLOAD_PROMPT", "0"},
        {"PIP_NO_INPUT", "1"},
        {"PIP_DISABLE_PIP_VERSION_CHECK", "1"},
        {"GIT_TERMINAL_PROMPT", "0"},
        {"DEBIAN_FRONTEND", "noninteractive"},
        {"NPM_CONFIG_FUND", "false"},
        {"NPM_CONFIG_AUDIT", "false"},
        {"NPM_CONFIG_UPDATE_NOTIFIER", "false"},
        {"NO_UPDATE_NOTIFIER", "1"},
        {"HUSKY", "0"},
        {"PYTHONUNBUFFERED", "1"},
    };
    return env;
}

// environ with the given variables replaced / added (built before fork: the child only
// calls async-signal-safe functions)
std::vector<std::string> buildEnvironment(const RunOptions& options) {
    std::vector<std::pair<std::string, std::string>> overrides;
    if (options.nonInteractive) overrides = nonInteractiveEnv();
    overrides.insert(overrides.end(), options.env.begin(), options.env.end());

    std::vector<std::string> env;
    for (char** e = environ; e && *e; ++e) {
        const std::string entry = *e;
        const std::string key = entry.substr(0, entry.find('='));
        bool replaced = false;
        for (const auto& [k, v] : overrides) replaced = replaced || k == key;
        if (!replaced) env.push_back(entry);
    }
    for (const auto& [k, v] : overrides) env.push_back(k + "=" + v);
    return env;
}

void killGroup(pid_t pgid) {
    if (pgid <= 0) return;
    kill(-pgid, SIGTERM);
    for (int i = 0; i < 30; ++i) {   // up to 3 s to exit cleanly
        if (kill(-pgid, 0) != 0) return;
        usleep(100 * 1000);
    }
    kill(-pgid, SIGKILL);
}

void appendOutput(RunResult& r, const char* data, size_t n, bool echo) {
    r.output.append(data, n);
    if (echo) std::cout.write(data, static_cast<std::streamsize>(n)) << std::flush;
    if (r.output.size() > MAX_CAPTURE) {
        const std::string marker = "\n...[output truncated by 2buggAI]...\n";
        r.output = utf8_safe_truncate(r.output, KEEP_HEAD) + marker + utf8_safe_tail(r.output, KEEP_TAIL);
    }
}

void classify(RunResult& r, int status) {
    if (r.timed_out) {
        r.exit_code = 124;
        r.status = ExecutionStatus::TIMEOUT;
        return;
    }
    if (WIFEXITED(status)) {
        r.exit_code = WEXITSTATUS(status);
        if (r.exit_code == 124) r.status = ExecutionStatus::TIMEOUT;   // the command's own `timeout`
        else if (containsTestFailure(r.output)) r.status = ExecutionStatus::TEST_FAILURE;
        else if (r.exit_code != 0) r.status = ExecutionStatus::RUNTIME_ERROR;
        else r.status = ExecutionStatus::SUCCESS;
    } else if (WIFSIGNALED(status)) {
        r.exit_code = 128 + WTERMSIG(status);
        r.status = ExecutionStatus::SIGNAL_TERMINATED;
    } else {
        r.exit_code = -1;
        r.status = ExecutionStatus::RUNTIME_ERROR;
    }
}

} // namespace

RunResult run_process(const std::string& cmd, const RunOptions& options) {
    RunControl::checkInterrupted();

    RunResult r;
    const std::vector<std::string> envStrings = buildEnvironment(options);
    std::vector<char*> envp;
    for (const auto& e : envStrings) envp.push_back(const_cast<char*>(e.c_str()));
    envp.push_back(nullptr);
    const char* argv[] = {"bash", "-c", cmd.c_str(), nullptr};

    int fds[2];
    if (pipe(fds) != 0) throw std::runtime_error(std::string("pipe failed: ") + std::strerror(errno));
    const int devnull = open("/dev/null", O_RDONLY);

    std::cout << std::flush;
    const pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        if (devnull >= 0) close(devnull);
        throw std::runtime_error(std::string("fork failed: ") + std::strerror(errno));
    }
    if (pid == 0) {
        setsid();   // own session + process group: no terminal, killable as a whole
        if (devnull >= 0) dup2(devnull, STDIN_FILENO); else close(STDIN_FILENO);
        dup2(fds[1], STDOUT_FILENO);
        dup2(fds[1], STDERR_FILENO);
        close(fds[0]);
        close(fds[1]);
        if (devnull >= 0) close(devnull);
        execve("/bin/bash", const_cast<char* const*>(argv), envp.data());
        _exit(127);
    }

    close(fds[1]);
    if (devnull >= 0) close(devnull);
    fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);

    const auto start = Clock::now();
    bool exited = false, eof = false, interrupted = false;
    int status = 0;
    Clock::time_point exitedAt;
    char buf[8192];

    while (!eof) {
        pollfd p{fds[0], POLLIN, 0};
        poll(&p, 1, 200);
        for (;;) {
            const ssize_t n = read(fds[0], buf, sizeof(buf));
            if (n > 0) { appendOutput(r, buf, static_cast<size_t>(n), options.echo); continue; }
            if (n == 0) eof = true;
            break;   // EAGAIN / EINTR / EOF
        }
        if (eof) break;

        if (!exited && waitpid(pid, &status, WNOHANG) == pid) {
            exited = true;
            exitedAt = Clock::now();
        }
        const double elapsed = std::chrono::duration<double>(Clock::now() - start).count();

        if (RunControl::interrupted()) {
            interrupted = true;
            killGroup(pid);
            break;
        }
        if (!exited && options.timeoutSec > 0 && elapsed >= options.timeoutSec) {
            r.timed_out = true;
            killGroup(pid);
            break;
        }
        // the command is done, but a child it started keeps the output open (daemon,
        // watcher, dev server): stop the rest of the group instead of waiting for it
        if (exited && std::chrono::duration<double>(Clock::now() - exitedAt).count() > 2.0) {
            killGroup(pid);
            break;
        }
    }

    // drain what is left in the pipe, then reap the command
    for (;;) {
        const ssize_t n = read(fds[0], buf, sizeof(buf));
        if (n > 0) { appendOutput(r, buf, static_cast<size_t>(n), options.echo); continue; }
        break;
    }
    close(fds[0]);
    if (!exited) {
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    }

    r.output = utf8_sanitize(r.output);
    classify(r, status);
    if (r.timed_out) {
        // wording matches the checklist entry "command_timeout" (environment error)
        const std::string note = "command timed out after " + std::to_string(options.timeoutSec) + " seconds\n";
        if (options.echo) std::cout << note;
        r.output += note;
    }
    if (interrupted) throw Interrupted{"Abgebrochen (Ctrl+C / SIGTERM)"};
    return r;
}

RunResult run_capture(const std::string& cmd) {
    return run_process(cmd, RunOptions{});
}

// unittest summary of a failed run. ("Ran N tests" alone is printed for successful runs too,
// and "Ran " appears in ordinary text, so it is no sign of a failure.)
bool containsTestFailure(const std::string& output) {
    return output.find("FAILED (errors=") != std::string::npos ||
           output.find("FAILED (failures=") != std::string::npos;
}

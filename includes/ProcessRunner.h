#pragma once
#include <string>
#include <utility>
#include <vector>

enum class ExecutionStatus {
    SUCCESS,
    TEST_FAILURE,
    TIMEOUT,
    SIGNAL_TERMINATED,
    RUNTIME_ERROR
};

struct RunResult {
    int exit_code = -1;
    std::string output;
    ExecutionStatus status =ExecutionStatus::RUNTIME_ERROR;
    bool timed_out = false;   // stopped by RunOptions::timeoutSec (exit_code 124)
};

struct RunOptions {
    int timeoutSec = 0;          // 0 = no limit
    bool echo = true;            // print the output while it arrives
    bool nonInteractive = false; // CI=1, COREPACK_ENABLE_DOWNLOAD_PROMPT=0, PIP_NO_INPUT=1, ...
    std::vector<std::pair<std::string, std::string>> env;   // additional variables
};

// Runs `bash -c cmd` with stdin = /dev/null, stdout+stderr captured (valid UTF-8, see
// utf8_sanitize) and in a session / process group of its own. On timeout, on Ctrl+C and
// when the command exits but leaves children behind that keep the output open, the whole
// process group is stopped (SIGTERM, then SIGKILL), so nothing keeps running or hangs.
// After a Ctrl+C the children are stopped first, then Interrupted is thrown.
RunResult run_process(const std::string& cmd, const RunOptions& options);

// run_process without a limit (the command may bring its own `timeout`).
RunResult run_capture(const std::string& cmd);

bool containsTestFailure(const std::string& output);

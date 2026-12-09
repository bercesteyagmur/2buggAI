#include "minitest.h"

#include "ProcessRunner.h"
#include "RunControl.h"
#include "Utf8.h"

#include <chrono>
#include <cstdlib>
#include <string>

using Clock = std::chrono::steady_clock;

namespace {
double seconds(Clock::time_point start) {
    return std::chrono::duration<double>(Clock::now() - start).count();
}
RunOptions quiet(int timeout = 0) {
    RunOptions o;
    o.echo = false;
    o.timeoutSec = timeout;
    return o;
}
}

TEST_CASE("process: output, exit code, stdin closed, non-interactive environment") {
    RunOptions o = quiet();
    o.nonInteractive = true;
    const RunResult r = run_process("echo out; echo err >&2; read x || echo no-stdin; echo CI=$CI PIP=$PIP_NO_INPUT; exit 3", o);
    CHECK(r.exit_code == 3);
    CHECK(r.output.find("out") != std::string::npos);
    CHECK(r.output.find("err") != std::string::npos);
    CHECK(r.output.find("no-stdin") != std::string::npos);   // read gets EOF, never waits
    CHECK(r.output.find("CI=1 PIP=1") != std::string::npos);
}

TEST_CASE("process: timeout stops the command and its children") {
    const auto start = Clock::now();
    // the child keeps the pipe open: without killing the group this would wait 30 s
    const RunResult r = run_process("sleep 30 & sleep 30; echo never", quiet(1));
    CHECK(seconds(start) < 8);
    CHECK(r.timed_out);
    CHECK(r.exit_code == 124);
    CHECK(r.output.find("command timed out after 1 seconds") != std::string::npos);
    CHECK(r.output.find("never") == std::string::npos);
}

TEST_CASE("process: a background child that outlives the command does not block") {
    const auto start = Clock::now();
    const RunResult r = run_process("(sleep 30 &) ; echo done", quiet());
    CHECK(seconds(start) < 8);
    CHECK(r.exit_code == 0);
    CHECK(r.output.find("done") != std::string::npos);
}

TEST_CASE("process: invalid UTF-8 in the output is replaced") {
    const RunResult r = run_process("printf 'Gr\\374\\337e \\342\\225\\n'", quiet());
    CHECK(utf8_valid(r.output));
}

TEST_CASE("process: Ctrl+C stops the command and throws Interrupted") {
    RunControl::requestInterrupt();
    bool thrown = false;
    try { (void)run_process("sleep 5", quiet()); } catch (const Interrupted&) { thrown = true; }
    RunControl::clearInterrupt();
    CHECK(thrown);
}

TEST_CASE("budget: per-step limit capped by the remaining phase budget") {
    resetPhaseBudgets();
    const RunLimits saved = runLimits();
    runLimits().setupTimeout = 120;
    runLimits().setupBudget = 300;
    CHECK(phaseTimeout("setup") == 120);
    runLimits().setupBudget = 50;
    CHECK(phaseTimeout("setup") == 50);
    runLimits().checkBudget = 0;
    CHECK(phaseTimeout("check") == 0);   // used up: the step is skipped
    CHECK(phaseTimeout("other") == 0);   // no limit
    runLimits() = saved;
    resetPhaseBudgets();
}

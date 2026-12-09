#include "RunControl.h"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <map>
#include <unistd.h>

namespace {

volatile std::sig_atomic_t g_interrupts = 0;

void onSignal(int sig) {
    g_interrupts = g_interrupts + 1;
    if (g_interrupts == 1) {
        const char msg[] = "\n[ABBRUCH] Stoppe am naechsten sicheren Punkt und schreibe den Teil-Report "
                           "(nochmal Ctrl+C = sofort beenden)\n";
        (void)!write(STDERR_FILENO, msg, sizeof(msg) - 1);
    } else {
        _exit(128 + sig);
    }
}

using Clock = std::chrono::steady_clock;

struct PhaseClock {
    bool started = false;
    Clock::time_point start;
};

std::map<std::string, PhaseClock>& clocks() {
    static std::map<std::string, PhaseClock> c;
    return c;
}

bool limits(const std::string& phase, int& perStep, int& total) {
    const RunLimits& l = runLimits();
    if (phase == "setup") { perStep = l.setupTimeout; total = l.setupBudget; return true; }
    if (phase == "check") { perStep = l.checkTimeout; total = l.checkBudget; return true; }
    return false;
}

} // namespace

namespace RunControl {

void installSignalHandlers() {
    struct sigaction sa {};
    sa.sa_handler = onSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;   // no SA_RESTART: blocking calls return so the loops see the flag
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
}

bool interrupted() { return g_interrupts > 0; }
void requestInterrupt() { if (g_interrupts == 0) g_interrupts = 1; }
void clearInterrupt() { g_interrupts = 0; }

void checkInterrupted() {
    if (interrupted()) throw Interrupted{"Abgebrochen (Ctrl+C / SIGTERM)"};
}

} // namespace RunControl

RunLimits& runLimits() {
    static RunLimits limits;
    return limits;
}

int phaseTimeout(const std::string& phase) {
    int perStep = 0, total = 0;
    if (!limits(phase, perStep, total)) return 0;
    PhaseClock& c = clocks()[phase];
    if (!c.started) {
        c.started = true;
        c.start = Clock::now();
    }
    const double used = std::chrono::duration<double>(Clock::now() - c.start).count();
    const int remaining = total - static_cast<int>(used);
    if (remaining <= 0) return 0;
    return std::max(1, std::min(perStep, remaining));
}

bool phaseBudgetExhausted(const std::string& phase) {
    int perStep = 0, total = 0;
    if (!limits(phase, perStep, total)) return false;
    const PhaseClock& c = clocks()[phase];
    if (!c.started) return false;
    return std::chrono::duration<double>(Clock::now() - c.start).count() >= total;
}

double phaseElapsed(const std::string& phase) {
    const PhaseClock& c = clocks()[phase];
    return c.started ? std::chrono::duration<double>(Clock::now() - c.start).count() : 0.0;
}

void resetPhaseBudgets() { clocks().clear(); }

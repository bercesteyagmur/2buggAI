#ifndef INC_2BUGGAI_RUNCONTROL_H
#define INC_2BUGGAI_RUNCONTROL_H

#include <string>

// Thrown at safe points after Ctrl+C / SIGTERM (child processes are stopped first).
// Deliberately NOT derived from std::exception: the many `catch (const std::exception&)`
// blocks of the pipelines must not swallow it; main() catches it and writes a partial report.
struct Interrupted {
    std::string reason;
};

namespace RunControl {

// First Ctrl+C / SIGTERM: stop at the next safe point and write the (partial) report.
// Second Ctrl+C: exit immediately.
void installSignalHandlers();

bool interrupted();
void requestInterrupt();   // same as the first Ctrl+C (tests, forced abort)
void clearInterrupt();     // tests

// Throws Interrupted when a stop was requested.
void checkInterrupted();

} // namespace RunControl

// Limits of one run, set from the command line (see --help).
struct RunLimits {
    int setupTimeout = 120;    // seconds per setup command (venv, pip, uv, npm, ...)
    int setupBudget = 300;     // seconds for all setup commands together
    int checkTimeout = 60;     // seconds per check (compileall, tsc, ...)
    int checkBudget = 180;     // seconds for all checks together
    int miniCheckTimeout = 10; // verification of one changed file in the fix loop
    int maxFiles = 40;         // files read by the AI review
    int batchTokens = 30000;   // estimated tokens per AI review request
    int maxIterations = 3;     // fix attempts per bug
    int maxBugs = 20;          // bugs that go into the fix loop
    bool aiReview = true;      // --no-ai-review
    std::string reportFormats = "md,json,pdf";
};

RunLimits& runLimits();

// Time budget of the setup or check phase ("setup" | "check"). The clock of a phase starts
// with its first command. Returns the timeout for the next command:
// min(per-command limit, remaining budget), 0 when the budget is used up.
// Any other phase name: 0 = no limit.
int phaseTimeout(const std::string& phase);
bool phaseBudgetExhausted(const std::string& phase);
double phaseElapsed(const std::string& phase);
void resetPhaseBudgets();   // tests

#endif //INC_2BUGGAI_RUNCONTROL_H

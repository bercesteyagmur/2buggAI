#ifndef INC_2BUGGAI_WEBENVIRONMENTMANAGER_H
#define INC_2BUGGAI_WEBENVIRONMENTMANAGER_H

#include <string>
#include <vector>
#include "ProcessRunner.h"
#include "LanguageDetector.h"

struct SetupStep {
    std::string name;
    std::string command;
    std::string dir;  // Arbeitsverzeichnis des Schritts
    RunResult result;
    bool skipped = false;     // not run: tool missing, setup failed, time budget used up, ...
    std::string skipReason;
    double seconds = 0;       // run time

    bool ok() const { return !skipped && result.exit_code == 0; }
    std::string status() const { return skipped ? "skipped" : ok() ? "ok" : "failed"; }

    static SetupStep skippedStep(const std::string& name, const std::string& command, const std::string& reason);
};

class WebEnvironmentManager {
public:
    static bool isWebProject(const std::string& projectPath);

    static bool commandExists(const std::string& command);
    static bool aptInstall(const std::vector<std::string>& packages);

    // The one place that runs sudo: `sudo -n <args>`; if that fails and stdin is a terminal, `sudo <args>` (sudo asks
    // for the password itself, it is never read or stored here). Without a terminal the command is printed as an
    // environment problem (hint=true) and false is returned. display: text shown instead of args (no secrets in logs).
    // quiet: command output goes to /dev/null.
    static bool sudoRun(const std::string& args, const std::string& display = "", bool hint = true, bool quiet = false);

    // JDK für Maven/Gradle-Builds (auch vom Fix-Loop genutzt): Verzeichnis zur Version suchen bzw. per apt installieren
    static std::string normalizeJdkVersion(std::string version);
    static std::string jdkHome(const std::string& version);
    static std::string jdkMissing(const std::string& version);   // Meldung env_jdk_missing
    static std::string javaEnvFor(const std::string& home);   // "export JAVA_HOME=… PATH=… && "

    static std::vector<SetupStep> setupProject(const std::string& projectPath);

    // Erkannte Komponenten einrichten: DB (docker compose), Backend (JDK + Maven/Gradle), Frontend (npm)
    static std::vector<SetupStep> setupComponents(const std::string& projectPath, const std::vector<Component>& components);

    static std::vector<SetupStep> runChecks(const std::string& projectPath, bool runtime);

    static void printSummary(const std::vector<SetupStep>& steps, const std::string& title = "SETUP SUMMARY");

    // Off (default): the setup runs every step once and reports what failed. Missing
    // tools (PHP, composer, Node, DB server, ...) are not installed and nothing is retried.
    // On (--auto-install): missing tools are installed with apt / NodeSource.
    static void setAutoInstall(bool enabled);
    static bool autoInstall();

    // One message for the user after the setup: which steps failed and why, and that the
    // debugging continues without them. Prints nothing when every step succeeded.
    static void printSetupProblems(const std::vector<SetupStep>& steps);
    // Short reason of a failed step ("timed out after 180 s", last error line, ...).
    static std::string failureReason(const SetupStep& step);

    // Also used by StackToolchain (fullstack projects).
    static std::string typeCheckCommand(const std::string& projectPath);
    static std::string testCommand(const std::string& projectPath);
    static std::string detectPackageManager(const std::string& projectPath);
    // phase "setup" / "check": runs non-interactively under the time limit of the phase
    // (--setup-timeout/--setup-budget, --check-timeout/--check-budget); a used-up budget
    // gives a skipped step. Empty phase: no limit.
    static SetupStep runStep(const std::string& name, const std::string& projectPath, const std::string& command,
                             const std::string& phase = "");

private:
    static bool ensurePhp(const std::string& projectPath, const std::string& dbConnection);
    static bool ensureComposer();
    static bool ensureNode(const std::string& projectPath);
    static bool ensurePackageManager(const std::string& pm);

    static void prepareEnvFile(const std::string& projectPath);
    static bool setupDatabase(const std::string& projectPath, const std::string& dbConnection);

    static SetupStep smokeTest(const std::string& projectPath);
    static SetupStep prepareTestDatabase(const std::string& projectPath);
    static std::string readCommandOutput(const std::string& command);

    static std::string readEnvValue(const std::string& envFile, const std::string& key);
    static void writeEnvValue(const std::string& envFile, const std::string& key, const std::string& value);
};

#endif //INC_2BUGGAI_WEBENVIRONMENTMANAGER_H

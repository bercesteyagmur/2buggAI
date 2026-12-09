#include "ErrorDetection.h"

#include "ErrorCollector.h"
#include "ErrorMatcher.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <map>
#include <filesystem>
#include <regex>

namespace {

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
    return s;
}

bool contains(const std::vector<std::string>& v, const std::string& s) {
    return std::find(v.begin(), v.end(), s) != v.end();
}

} // namespace

namespace ErrorDetection {

std::vector<std::string> environmentProblems(const std::vector<ErrorCategory>& checklist,
                                             const std::string& output, const std::string& language) {
    std::vector<std::string> found;
    if (output.empty()) return found;
    const std::string text = lower(output);
    for (const auto& c : checklist) {
        if (c.detection_type != "environment") continue;
        if (!c.language.empty() && c.language != "general" && c.language != language) continue;
        // "invalid source release" etc. only count as JDK mismatch when the build tool itself crashed
        // A program started on a JDK older than the one it was built with names itself (UnsupportedClassVersionError).
        if (c.name == "env_jdk_incompatible" && text.find("gradle") == std::string::npos
            && text.find("groovy") == std::string::npos && text.find("classreader") == std::string::npos
            && text.find("unsupportedclassversionerror") == std::string::npos
            && text.find("compiled by a more recent version of the java runtime") == std::string::npos) continue;
        // "initializationError" alone is an ordinary test error: only together with Docker (Testcontainers)
        if (c.name == "env_tests_need_docker" && text.find("docker") == std::string::npos) continue;
        for (const auto& k : c.keywords) {
            if (!k.empty() && text.find(lower(k)) != std::string::npos) {
                if (!contains(found, c.name)) found.push_back(c.name);
                break;
            }
        }
    }
    return found;
}

Result detect(const std::vector<ErrorCategory>& checklist, const std::string& language,
              const std::string& buildOutput, bool buildFailed,
              const std::string& runOutput, bool runFailed) {
    ErrorMatcher matcher(checklist);
    std::vector<std::string> buildErrors = matcher.match(buildOutput, language);
    std::vector<std::string> runErrors   = matcher.match(runOutput, language);

    // Unknown failure: never "no errors" when the build failed or the program crashed.
    if (buildFailed && buildErrors.empty()) buildErrors.push_back(kUnrecognizedBuild);
    if (!buildFailed && runFailed && runErrors.empty()) runErrors.push_back(kUnrecognizedRuntime);

    // Only quality tasks failed: one non-code failure instead of whatever the tool printed (spotbugs messages, ...)
    if (buildFailed && !qualityTasks(buildOutput).empty()) buildErrors = {kQualityGate};

    const std::vector<std::string> buildEnv = environmentProblems(checklist, buildOutput, language);
    const std::vector<std::string> runEnv   = environmentProblems(checklist, runOutput, language);

    Result r;
    std::vector<std::string> all = buildErrors;
    for (const auto& e : runErrors) if (!contains(all, e)) all.push_back(e);
    ErrorCollector collector;
    r.errors = collector.sortedErrors(all);

    r.environment = buildEnv;
    for (const auto& e : runEnv) if (!contains(r.environment, e)) r.environment.push_back(e);

    // An error is caused by the environment when every part of the output it shows up in
    // (build, run) also reports an environment problem.
    for (const auto& e : r.errors) {
        const bool inBuild = contains(buildErrors, e);
        const bool inRun   = contains(runErrors, e);
        if ((!inBuild || !buildEnv.empty()) && (!inRun || !runEnv.empty())) r.environmentCaused.insert(e);
    }
    return r;
}

static std::string busyPort(const std::string& output) {
    // Spring Boot: "Port 8080 was already in use"; Node/others: "address already in use :::3000";
    // Docker: "Bind for 0.0.0.0:8080 failed: port is already allocated"
    static const std::regex re(R"(port (\d+) was already in use|bind for \S*:(\d+)|address already in use\S*\s+\S*:(\d+))",
                               std::regex::icase);
    std::smatch m;
    if (!std::regex_search(output, m, re)) return "";
    for (size_t i = 1; i < m.size(); ++i) if (m[i].matched) return m[i].str();
    return "";
}

namespace {

struct QualityTool { const char* task; const char* plugin; const char* skip; const char* report; };
// task: Gradle task prefix (lower case); plugin: Maven plugin name; skip: Maven skip property; report: default folder
const QualityTool kQualityTools[] = {
    {"spotbugs", "spotbugs-maven-plugin", "spotbugs.skip", "spotbugs"},
    {"checkstyle", "maven-checkstyle-plugin", "checkstyle.skip", "checkstyle"},
    {"pmd", "maven-pmd-plugin", "pmd.skip", "pmd"},
    {"spotless", "spotless-maven-plugin", "spotless.check.skip", "spotless"},
    {"sonar", "sonar-maven-plugin", "sonar.skip", "sonar"},
    {"jacoco", "jacoco-maven-plugin", "jacoco.skip", "jacoco"},
    {"detekt", "detekt-maven-plugin", "detekt.skip", "detekt"},
    {"ktlint", "ktlint-maven-plugin", "ktlint.skip", "ktlint"},
};

const QualityTool* qualityToolOf(const std::string& task) {
    const std::string t = lower(task);
    const std::string name = lower(task.substr(task.rfind(':') == std::string::npos ? 0 : task.rfind(':') + 1));
    const bool mavenGoal = t.find("-plugin") != std::string::npos;   // Gradle: ":spotbugsMain", Maven: "g:spotbugs-maven-plugin:4.8:check"
    for (const auto& q : kQualityTools) {
        if (mavenGoal ? t.find(q.plugin) != std::string::npos : name.rfind(q.task, 0) == 0) {
            // jacoco only as a verification (a coverage report task is not a gate); Maven: only the "check" goal
            if (std::string(q.task) == "jacoco" && (mavenGoal ? name != "check" : name.find("verification") == std::string::npos)) return nullptr;
            return &q;
        }
    }
    return nullptr;
}

} // namespace

// Failed Gradle tasks / Maven goals named in the build output
static std::vector<std::string> failedTasks(const std::string& output) {
    std::vector<std::string> tasks;
    static const std::regex re(R"(Execution failed for task '([^']+)'|> Task (\S+) FAILED|Failed to execute goal (\S+))");
    for (std::sregex_iterator it(output.begin(), output.end(), re), end; it != end; ++it) {
        const std::string task = (*it)[1].matched ? (*it)[1].str() : (*it)[2].matched ? (*it)[2].str() : (*it)[3].str();
        if (!contains(tasks, task)) tasks.push_back(task);
    }
    return tasks;
}

std::vector<std::string> qualityTasks(const std::string& output) {
    std::vector<std::string> tasks = failedTasks(output);
    return std::all_of(tasks.begin(), tasks.end(), [](const std::string& t) { return qualityToolOf(t) != nullptr; })
        ? tasks : std::vector<std::string>{};
}

bool testsOnlyNeedDocker(const std::string& output, const std::vector<std::string>& environment) {
    if (!contains(environment, "env_tests_need_docker")) return false;
    const std::vector<std::string> tasks = failedTasks(output);
    return !tasks.empty() && std::all_of(tasks.begin(), tasks.end(), [](const std::string& t) {
        const std::string name = lower(t.substr(t.rfind(':') == std::string::npos ? 0 : t.rfind(':') + 1));
        return name == "test" || (name.size() > 4 && name.compare(name.size() - 4, 4, "test") == 0)   // :test, :integrationTest
            || lower(t).find("surefire") != std::string::npos || lower(t).find("failsafe") != std::string::npos;
    });
}

std::string mavenSkipProperty(const std::string& goal) {
    const QualityTool* q = qualityToolOf(goal);
    return q ? q->skip : "";
}

std::string qualityReport(const std::string& output, const std::string& root, const std::string& task) {
    static const std::regex re(R"(report[^\n]{0,20}?(?:at|:)\s+(?:file://)?(\S*(?:build|target)/\S+))", std::regex::icase);
    std::smatch m;
    if (std::regex_search(output, m, re)) return m[1].str();
    const QualityTool* q = qualityToolOf(task);
    namespace fs = std::filesystem;
    if (q) for (const char* base : {"build/reports/", "target/site/", "target/"}) {
        std::error_code ec;
        if (fs::exists(fs::path(root) / base / q->report, ec)) return std::string(base) + q->report;
    }
    return "";
}

bool buildFileFixAllowed(const std::string& filePath, const std::string& output, const std::string& errorName) {
    const std::string name = lower(std::filesystem::path(filePath).filename().string());
    auto starts = [&](const char* p) { return name.rfind(p, 0) == 0; };
    auto ends = [&](const std::string& e) { return name.size() >= e.size() && name.compare(name.size() - e.size(), e.size(), e) == 0; };
    const bool buildFile = name == "build.gradle" || name == "build.gradle.kts" || name == "settings.gradle"
                        || name == "settings.gradle.kts" || name == "pom.xml" || name == "gradle.properties"
                        || starts("docker-compose") || starts("dockerfile")
                        || name == "package.json" || name == "package-lock.json" || name == "angular.json"
                        || (starts("tsconfig") && ends(".json"))
                        || ((starts("vite.config") || starts("webpack.config")))
                        || (starts("application") && (ends(".properties") || ends(".yml") || ends(".yaml")));
    if (!buildFile) return true;
    // The fix of these errors lies in the build file itself (missing Main-Class, dependency not packaged).
    const bool buildFixCategory = errorName == "missing_main_manifest" || errorName == "class_not_found"
                               || errorName == "jdbc_driver_missing";
    if (buildFixCategory && (name == "pom.xml" || name == "build.gradle" || name == "build.gradle.kts")) return true;
    // "Build file '/x/build.gradle' line: 12", "pom.xml @ line 5", "build.gradle.kts:12:3", "Dockerfile:7"
    std::string escaped;
    for (char c : name) escaped += std::string(std::strchr(".+*?^$()[]{}|\\", c) ? "\\" : "") + c;
    const std::regex re(escaped + R"((?![\w.-])['"\]]?[^\n]{0,40}?(?::\[?\d+|line[: ]+\d+))", std::regex::icase);
    return std::regex_search(output, re);
}

std::string environmentHint(const std::string& name, const std::string& output) {
    if (name == "env_port_in_use") {
        const std::string port = busyPort(output);
        return (port.empty() ? std::string("Der Port") : "Port " + port)
             + " ist schon belegt (z. B. von einem Docker-Container): mit `docker ps` bzw. `ss -ltnp` den Prozess"
               " finden und beenden oder einen anderen Port verwenden.";
    }
    static const std::map<std::string, std::string> hints = {
        {"env_service_unreachable",
         "Ein Dienst (z. B. Datenbank) ist nicht erreichbar: starten und Host/Port prüfen, dann erneut ausführen."},
        {"env_db_authentication",
         "Anmeldung an der Datenbank fehlgeschlagen: Benutzer/Passwort/Datenbankname der Umgebung prüfen."},
        {"env_docker_not_running",
         "Docker läuft nicht: Docker Desktop bzw. den Docker-Dienst starten, dann erneut ausführen."},
        {"env_unknown_host",
         "Hostname nicht auflösbar bzw. kein Netzwerk: Netzwerk/Proxy/Hostnamen prüfen."},
        {"env_tests_need_docker",
         "Die Tests brauchen Docker (Testcontainers): Docker starten bzw. Zugriff auf den Docker-Socket geben, dann erneut ausführen. Der Code kompiliert."},
        {"env_jdk_missing",
         "Das vom Projekt verlangte JDK fehlt und ließ sich nicht installieren: JDK per apt (sudo) installieren oder nach ~/.cache/buggai/jdk-<Version> entpacken."},
        {"env_jdk_incompatible",
         "Build-Tool oder Programm läuft mit einem nicht passenden JDK (Klassen sind mit einem neueren JDK gebaut als das, das sie ausführt): die vom Projekt verlangte JDK-Version bzw. JAVA_HOME prüfen."},
        {"env_command_not_found",
         "Ein benötigtes Programm ist nicht installiert oder nicht im PATH."},
    };
    const auto it = hints.find(name);
    return it != hints.end() ? it->second : "Problem der Laufzeitumgebung, kein Fehler im Code.";
}

} // namespace ErrorDetection

#include "ErrorDetection.h"

#include "ErrorCollector.h"
#include "ErrorMatcher.h"

#include <algorithm>
#include <cctype>
#include <map>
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
        if (c.name == "env_jdk_incompatible" && text.find("gradle") == std::string::npos
            && text.find("groovy") == std::string::npos && text.find("classreader") == std::string::npos) continue;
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
        {"env_jdk_incompatible",
         "Das Build-Tool läuft mit einem nicht passenden JDK: JAVA_HOME auf ein vom Projekt unterstütztes JDK setzen."},
        {"env_command_not_found",
         "Ein benötigtes Programm ist nicht installiert oder nicht im PATH."},
    };
    const auto it = hints.find(name);
    return it != hints.end() ? it->second : "Problem der Laufzeitumgebung, kein Fehler im Code.";
}

} // namespace ErrorDetection

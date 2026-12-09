#ifndef INC_2BUGGAI_RUNREPORT_H
#define INC_2BUGGAI_RUNREPORT_H

#include <chrono>
#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "BugCollector.h"

class PdfReportExporter;

// The report of one run. It is filled while the run goes on, so that a (partial) report
// can be written at any time: at the end, after an exception and after Ctrl+C.
// Formats: Markdown + JSON always (unless --report-format says otherwise), PDF when the
// exporter is enabled. Every method catches its own errors; the report never stops a run.
class RunReport {
public:
    static RunReport& instance();

    // jsonOut: --json-out (empty: <outputDir or cwd>/<project>_report.json)
    void begin(const std::string& targetPath, const std::string& fixDescription,
               const std::string& jsonOut, PdfReportExporter* pdf) noexcept;

    void setPipeline(const std::string& pipeline) noexcept;     // fullstack | php_js | legacy
    void setMode(const std::string& mode) noexcept;
    void setStack(const nlohmann::json& stack) noexcept;
    void setComponents(const nlohmann::json& components) noexcept;   // LanguageDetector::detectComponents
    void phaseStart(const std::string& phase) noexcept;
    void phaseEnd(const std::string& phase) noexcept;

    void setSetup(const std::vector<SetupStep>& steps) noexcept;
    void setChecks(const std::vector<CheckStatus>& checks, const std::vector<SetupStep>& steps) noexcept;
    void setEnvironment(const std::vector<EnvIssue>& issues) noexcept;
    void setBugs(const std::vector<Bug>& bugs) noexcept;
    void setAiReview(const nlohmann::json& info) noexcept;
    void setFixReport(const nlohmann::json& fixReport) noexcept;
    void setAiAnalysis(const std::string& text) noexcept;
    void addNote(const std::string& note) noexcept;

    // The C/C++/Java/single-Python path writes its own JSON/PDF; the run report adds the
    // Markdown (and the JSON when there was no --json-out).
    void setLegacy(const nlohmann::json& report, bool wroteJson) noexcept;

    // The run ended with an exception or was interrupted (status "failed" / "interrupted").
    void fail(const std::string& error, const std::string& status = "failed") noexcept;

    // Writes the report files (again) and prints their absolute paths. Never throws.
    std::vector<std::string> write() noexcept;

    bool started() const { return started_; }
    bool written() const { return written_; }
    nlohmann::json toJson() const;
    std::string toMarkdown() const;

    // BUGGAI_FORCE_FAIL=<point> throws at that point (tests of the partial report).
    static void forceFailPoint(const std::string& point);

private:
    RunReport() = default;
    double phaseSeconds(const std::string& phase) const;

    bool started_ = false;
    bool written_ = false;
    std::string target_, project_, fixDescription_, jsonOut_;
    PdfReportExporter* pdf_ = nullptr;
    std::string pipeline_, mode_, status_ = "running", error_;
    std::chrono::steady_clock::time_point start_;
    std::string startedAt_;
    std::vector<std::string> phaseOrder_;
    std::map<std::string, std::pair<std::chrono::steady_clock::time_point, double>> phases_;   // start, seconds (-1 = running)
    nlohmann::json stack_, setup_ = nlohmann::json::array(), checks_ = nlohmann::json::array();
    std::vector<EnvIssue> environment_;
    std::vector<Bug> bugs_;
    nlohmann::json aiReview_, fixReport_, legacy_, components_;
    bool legacyWroteJson_ = false;
    std::string aiAnalysis_;
    std::vector<std::string> notes_;
};

#endif //INC_2BUGGAI_RUNREPORT_H

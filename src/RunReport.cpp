#include "RunReport.h"
#include "LlmProvider.h"
#include "PdfReportExporter.h"
#include "RunControl.h"
#include "Utf8.h"

#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>

namespace fs = std::filesystem;
using nlohmann::json;
using Clock = std::chrono::steady_clock;

namespace {

void logFailure(const char* where, const char* what) {
    std::cerr << "[REPORT] " << where << " fehlgeschlagen" << (what ? std::string(" (") + what + ")" : "")
              << " - der Run läuft weiter\n";
}

#define REPORT_GUARD(where, ...)                                                      \
    try { __VA_ARGS__ } catch (const std::exception& e) { logFailure(where, e.what()); } \
    catch (...) { logFailure(where, nullptr); }

std::string seconds(double s) {
    std::ostringstream o;
    if (s >= 60) o << static_cast<int>(s) / 60 << " min " << static_cast<int>(s) % 60 << " s";
    else o << std::fixed << std::setprecision(1) << s << " s";
    return o.str();
}

// one line for a Markdown table cell
std::string cell(const std::string& s, size_t max = 200) {
    std::string out;
    for (char c : utf8_safe_truncate(s, max)) {
        if (c == '\n' || c == '\r') out += ' ';
        else if (c == '|') out += "\\|";
        else out += c;
    }
    if (s.size() > max) out += " …";
    return out;
}

std::string statusText(const std::string& status) {
    if (status == "fixed") return "gefixt";
    if (status == "rejected_by_reviewer") return "abgelehnt vom Reviewer";
    if (status == "not_verified") return "nicht verifiziert";
    if (status == "not_fixed") return "nicht gefixt";
    if (status == "open") return "nicht bearbeitet";
    return status;
}

std::string kindText(const std::string& kind) {
    if (kind == "setup") return "Setup";
    if (kind == "dependency") return "Abhängigkeit fehlt";
    if (kind == "language_version") return "Sprachversion";
    if (kind == "tool_config") return "Tool/Konfiguration";
    return kind;
}

json bugJson(const Bug& b) {
    return {{"id", b.id}, {"source", b.source}, {"tool", b.tool}, {"component", b.component}, {"step", b.step},
            {"file", b.file}, {"line", b.line}, {"category", b.category}, {"severity", b.severity},
            {"message", b.message}, {"proposed_fix", b.proposedFix}, {"status", b.status},
            {"status_reason", b.statusReason}, {"iterations", b.iterations}, {"diff", b.diff},
            {"verification", b.verification}};
}

} // namespace

RunReport& RunReport::instance() {
    static RunReport report;
    return report;
}

void RunReport::forceFailPoint(const std::string& point) {
    const char* v = std::getenv("BUGGAI_FORCE_FAIL");
    if (v && point == v) throw std::runtime_error("Erzwungener Fehler (BUGGAI_FORCE_FAIL=" + point + ")");
}

void RunReport::begin(const std::string& targetPath, const std::string& fixDescription,
                      const std::string& jsonOut, PdfReportExporter* pdf) noexcept {
    REPORT_GUARD("begin", {
        started_ = true;
        written_ = false;
        target_ = targetPath;
        project_ = fs::path(targetPath).lexically_normal().filename().string();
        fixDescription_ = fixDescription;
        jsonOut_ = jsonOut;
        pdf_ = pdf;
        status_ = "running";
        start_ = Clock::now();
        const std::time_t now = std::time(nullptr);
        char buf[32];
        std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", std::localtime(&now));
        startedAt_ = buf;
    })
}

void RunReport::setPipeline(const std::string& pipeline) noexcept { pipeline_ = pipeline; }
void RunReport::setMode(const std::string& mode) noexcept { mode_ = mode; }
void RunReport::setStack(const json& stack) noexcept { REPORT_GUARD("setStack", { stack_ = stack; }) }
void RunReport::setComponents(const json& components) noexcept { REPORT_GUARD("setComponents", { components_ = components; }) }
void RunReport::setAiReview(const json& info) noexcept { REPORT_GUARD("setAiReview", { aiReview_ = info; }) }
void RunReport::setFixReport(const json& fixReport) noexcept { REPORT_GUARD("setFixReport", { fixReport_ = fixReport; }) }
void RunReport::setAiAnalysis(const std::string& text) noexcept { REPORT_GUARD("setAiAnalysis", { aiAnalysis_ = text; }) }
void RunReport::addNote(const std::string& note) noexcept { REPORT_GUARD("addNote", { notes_.push_back(note); }) }
void RunReport::setEnvironment(const std::vector<EnvIssue>& issues) noexcept { REPORT_GUARD("setEnvironment", { environment_ = issues; }) }
void RunReport::setBugs(const std::vector<Bug>& bugs) noexcept { REPORT_GUARD("setBugs", { bugs_ = bugs; }) }

void RunReport::setLegacy(const json& report, bool wroteJson) noexcept {
    REPORT_GUARD("setLegacy", {
        legacy_ = report;
        legacyWroteJson_ = wroteJson;
        if (pipeline_.empty()) pipeline_ = "legacy";
    })
}

void RunReport::phaseStart(const std::string& phase) noexcept {
    REPORT_GUARD("phaseStart", {
        if (!phases_.count(phase)) phaseOrder_.push_back(phase);
        phases_[phase] = {Clock::now(), -1.0};
    })
}

void RunReport::phaseEnd(const std::string& phase) noexcept {
    REPORT_GUARD("phaseEnd", {
        auto it = phases_.find(phase);
        if (it != phases_.end() && it->second.second < 0)
            it->second.second = std::chrono::duration<double>(Clock::now() - it->second.first).count();
    })
}

double RunReport::phaseSeconds(const std::string& phase) const {
    auto it = phases_.find(phase);
    if (it == phases_.end()) return 0;
    return it->second.second >= 0 ? it->second.second
                                  : std::chrono::duration<double>(Clock::now() - it->second.first).count();
}

void RunReport::setSetup(const std::vector<SetupStep>& steps) noexcept {
    REPORT_GUARD("setSetup", {
        setup_ = json::array();
        for (const auto& s : steps) {
            setup_.push_back({{"name", s.name}, {"command", s.command},
                              {"status", s.ok() ? "ok" : "skipped"},   // a failed setup step is skipped, the run goes on
                              {"reason", s.ok() ? "" : WebEnvironmentManager::failureReason(s)},
                              {"exit_code", s.result.exit_code}, {"seconds", s.seconds},
                              {"output", utf8_head_tail(s.result.output, s.ok() ? 1000 : 4000)}});
        }
    })
}

void RunReport::setChecks(const std::vector<CheckStatus>& checks, const std::vector<SetupStep>& steps) noexcept {
    REPORT_GUARD("setChecks", {
        checks_ = json::array();
        for (const auto& c : checks) {
            json entry = {{"name", c.name}, {"status", c.status}, {"reason", c.reason},
                          {"errors", c.errors}, {"seconds", c.seconds}};
            for (const auto& s : steps) {
                if (s.name != c.name) continue;
                entry["command"] = s.command;
                entry["exit_code"] = s.result.exit_code;
                if (!s.ok() && !s.skipped) entry["output"] = utf8_head_tail(s.result.output, 4000);
            }
            checks_.push_back(entry);
        }
    })
}

void RunReport::fail(const std::string& error, const std::string& status) noexcept {
    REPORT_GUARD("fail", {
        status_ = status;
        error_ = error;
        for (auto& [name, p] : phases_) {
            if (p.second < 0) p.second = std::chrono::duration<double>(Clock::now() - p.first).count();
        }
    })
}

json RunReport::toJson() const {
    json summary = {{"bugs", bugs_.size()}, {"from_checks", 0}, {"from_ai_review", 0}, {"fixed", 0},
                    {"rejected_by_reviewer", 0}, {"not_verified", 0}, {"not_fixed", 0}, {"not_processed", 0},
                    {"environment_issues", environment_.size()}};
    json bugs = json::array();
    for (const auto& b : bugs_) {
        summary[b.source == "ai_review" ? "from_ai_review" : "from_checks"] =
            summary[b.source == "ai_review" ? "from_ai_review" : "from_checks"].get<int>() + 1;
        const std::string key = b.status == "open" ? "not_processed" : b.status;
        if (summary.contains(key)) summary[key] = summary[key].get<int>() + 1;
        bugs.push_back(bugJson(b));
    }
    json env = json::array();
    for (const auto& e : environment_) {
        env.push_back({{"kind", e.kind}, {"where", e.where}, {"tool", e.tool}, {"message", e.message}, {"reason", e.reason}});
    }
    json phases = json::object();
    for (const auto& p : phaseOrder_) phases[p] = phaseSeconds(p);

    json steps = json::array();   // compact list of all steps (compatibility)
    for (const auto& s : setup_) steps.push_back({{"name", s["name"]}, {"command", s["command"]}, {"exit_code", s["exit_code"]}, {"status", s["status"]}});
    for (const auto& c : checks_) steps.push_back({{"name", c["name"]}, {"command", c.value("command", "")}, {"exit_code", c.value("exit_code", -1)}, {"status", c["status"]}});

    json out = {
        {"schema", "2buggai-run/1"}, {"project", project_}, {"target", target_}, {"fix_description", fixDescription_},
        {"status", status_}, {"error", error_}, {"started_at", startedAt_},
        {"duration_seconds", std::chrono::duration<double>(Clock::now() - start_).count()},
        {"pipeline", pipeline_}, {"mode", mode_}, {"phases", phases}, {"stack", stack_},
        {"setup", setup_}, {"checks", checks_}, {"steps", steps}, {"environment", env}, {"bugs", bugs},
        {"summary", summary}, {"ai_review", aiReview_}, {"api", LlmProvider::usageJson()},
        {"notes", notes_}, {"limits", {{"setup_timeout", runLimits().setupTimeout}, {"setup_budget", runLimits().setupBudget},
                                       {"check_timeout", runLimits().checkTimeout}, {"check_budget", runLimits().checkBudget},
                                       {"max_files", runLimits().maxFiles}, {"max_bugs", runLimits().maxBugs},
                                       {"max_iterations", runLimits().maxIterations}}}
    };
    if (!fixReport_.is_null()) out["fix_report"] = fixReport_;
    if (!aiAnalysis_.empty()) out["ai_analysis"] = aiAnalysis_;
    if (!components_.is_null()) out["components"] = components_;
    if (!legacy_.is_null()) out["legacy"] = legacy_;
    return out;
}

std::string RunReport::toMarkdown() const {
    const json j = toJson();
    const json& sum = j["summary"];
    std::ostringstream md;
    md << "# 2buggAI Report: " << project_ << "\n\n";
    if (status_ != "completed") {
        md << "> **" << (status_ == "interrupted" ? "Abgebrochen" : status_ == "running" ? "Unvollständig" : "Fehlgeschlagen")
           << "** – dies ist ein Teil-Report." << (error_.empty() ? "" : " Grund: " + cell(error_, 500)) << "\n\n";
    }
    md << "| | |\n|---|---|\n";
    md << "| Ziel | `" << cell(target_) << "` |\n";
    md << "| Auftrag | " << cell(fixDescription_) << " |\n";
    md << "| Start | " << startedAt_ << " |\n";
    md << "| Laufzeit | " << seconds(j["duration_seconds"].get<double>()) << " |\n";
    md << "| Pipeline | " << (pipeline_.empty() ? "-" : pipeline_) << " |\n";
    md << "| Modus | " << (mode_.empty() ? "-" : mode_) << " |\n";
    const json& api = j["api"];
    md << "| API-Aufrufe | " << api["calls"].get<long>() << " (fehlgeschlagen: " << api["failed"].get<long>() << ") |\n";
    md << "| Tokens | " << api["total_tokens"].get<long>() << " (in " << api["prompt_tokens"].get<long>()
       << " / out " << api["completion_tokens"].get<long>() << ") |\n\n";

    if (!phaseOrder_.empty()) {
        md << "## Laufzeit pro Phase\n\n| Phase | Dauer |\n|---|---|\n";
        for (const auto& p : phaseOrder_) md << "| " << p << " | " << seconds(phaseSeconds(p)) << " |\n";
        md << "\n";
    }

    md << "## Zusammenfassung\n\n";
    md << "- Bugs: **" << sum["bugs"] << "** (aus Checks: " << sum["from_checks"] << ", aus AI-Review: " << sum["from_ai_review"] << ")\n";
    md << "- gefixt: **" << sum["fixed"] << "**, abgelehnt vom Reviewer: " << sum["rejected_by_reviewer"]
       << ", nicht verifiziert: " << sum["not_verified"] << ", nicht gefixt: " << sum["not_fixed"]
       << ", nicht bearbeitet: " << sum["not_processed"] << "\n";
    md << "- Umgebungsprobleme (nicht im Fix-Loop): " << sum["environment_issues"] << "\n";
    for (const auto& n : notes_) md << "- " << cell(n, 400) << "\n";
    md << "\n";

    if (!stack_.is_null() && stack_.contains("components")) {
        md << "## Stack\n\n| Komponente | Art | Sprache | Ordner |\n|---|---|---|---|\n";
        for (const auto& c : stack_["components"]) {
            md << "| " << c.value("name", "") << " | " << c.value("kind", "") << " | " << c.value("language", "")
               << " | `" << c.value("root", "") << "` |\n";
        }
        md << "\n";
    }

    md << "## Umgebung / Setup\n\n";
    if (setup_.empty()) md << "Keine Setup-Schritte.\n\n";
    else {
        md << "| Schritt | Status | Dauer | Grund |\n|---|---|---|---|\n";
        for (const auto& s : setup_) {
            md << "| " << cell(s["name"].get<std::string>()) << " | " << s["status"].get<std::string>() << " | "
               << seconds(s["seconds"].get<double>()) << " | " << cell(s["reason"].get<std::string>(), 300) << " |\n";
        }
        md << "\n";
    }
    if (!environment_.empty()) {
        md << "### Umgebungsprobleme (kein Code-Fehler, nicht im Fix-Loop)\n\n| Art | Ort | Tool | Grund | Meldung |\n|---|---|---|---|---|\n";
        for (const auto& e : environment_) {
            md << "| " << kindText(e.kind) << " | `" << cell(e.where) << "` | " << cell(e.tool) << " | "
               << cell(e.reason, 300) << " | " << cell(e.message, 200) << " |\n";
        }
        md << "\n";
    }

    md << "## Checks\n\n";
    if (checks_.empty()) md << "Keine Checks gelaufen.\n\n";
    else {
        md << "| Check | Status | Fehler | Dauer | Grund |\n|---|---|---|---|---|\n";
        for (const auto& c : checks_) {
            md << "| " << cell(c["name"].get<std::string>()) << " | " << c["status"].get<std::string>() << " | "
               << c["errors"].get<int>() << " | " << seconds(c["seconds"].get<double>()) << " | "
               << cell(c["reason"].get<std::string>(), 300) << " |\n";
        }
        md << "\n";
    }

    if (aiReview_.is_object() && !aiReview_.empty()) {
        md << "## AI-Review\n\n";
        md << "- Status: " << aiReview_.value("status", "-") << "\n";
        md << "- Dateien: " << aiReview_.value("files", 0) << " von " << aiReview_.value("candidates", 0)
           << " Kandidaten, Batches: " << aiReview_.value("batches", 0) << ", Funde: " << aiReview_.value("findings", 0) << "\n";
        if (aiReview_.contains("reason") && !aiReview_["reason"].get<std::string>().empty())
            md << "- Hinweis: " << aiReview_["reason"].get<std::string>() << "\n";
        md << "\n";
    }

    md << "## Bugs\n\n";
    if (bugs_.empty()) md << "Keine Bugs gefunden.\n\n";
    for (const auto& b : bugs_) {
        md << "### B" << b.id << " · " << statusText(b.status) << " · " << b.category << " · `" << b.file << ":" << b.line << "`\n\n";
        md << "- Quelle: " << (b.source == "ai_review" ? "AI-Review" : "Check (" + b.tool + ")")
           << (b.component.empty() ? "" : ", Komponente " + b.component) << "\n";
        md << "- Schweregrad: " << b.severity << ", Iterationen: " << b.iterations;
        if (!b.verification.empty()) md << ", Verifikation: " << b.verification;
        md << "\n";
        md << "- Meldung: " << cell(b.message, 1200) << "\n";
        if (!b.statusReason.empty()) md << "- Status: " << cell(b.statusReason, 800) << "\n";
        if (!b.diff.empty()) md << "\n```diff\n" << utf8_safe_truncate(b.diff, 12000) << (b.diff.back() == '\n' ? "" : "\n") << "```\n";
        md << "\n";
    }

    if (!aiAnalysis_.empty()) md << "## AI-Analyse\n\n" << aiAnalysis_ << "\n\n";
    if (!legacy_.is_null()) {
        md << "## Details (" << (pipeline_.empty() ? "legacy" : pipeline_) << ")\n\n";
        if (legacy_.contains("detected_errors")) {
            md << "Erkannte Fehler: ";
            for (const auto& e : legacy_["detected_errors"]) md << "`" << e.get<std::string>() << "` ";
            md << "\n\n";
        }
        if (legacy_.contains("fix_report") && legacy_["fix_report"].contains("fixes")) {
            md << "| # | Fehler | Datei | Status |\n|---|---|---|---|\n";
            for (const auto& f : legacy_["fix_report"]["fixes"]) {
                md << "| " << f.value("id", 0) << " | " << cell(f.value("title", "")) << " | `" << f.value("file", "")
                   << "` | " << statusText(f.value("status", "")) << " |\n";
            }
            md << "\n";
        }
    }
    return md.str();
}

std::vector<std::string> RunReport::write() noexcept {
    std::vector<std::string> written;
    if (!started_) return written;
    try {
        if (status_ == "running") status_ = "completed";
        const std::string formats = "," + runLimits().reportFormats + ",";
        const bool wantMd = formats.find(",md,") != std::string::npos;
        const bool wantJson = formats.find(",json,") != std::string::npos;
        const bool wantPdf = formats.find(",pdf,") != std::string::npos;

        fs::path jsonPath;
        if (!jsonOut_.empty()) jsonPath = fs::absolute(jsonOut_);
        else {
            fs::path dir = fs::current_path();
            if (pdf_ && !pdf_->config().outputDir.empty()) dir = fs::absolute(pdf_->config().outputDir);
            jsonPath = dir / (project_ + "_report.json");
        }
        fs::path mdPath = jsonPath;
        mdPath.replace_extension(".md");
        if (!jsonPath.parent_path().empty()) fs::create_directories(jsonPath.parent_path());

        const json j = toJson();
        const std::string jsonText = j.dump(2, ' ', false, json::error_handler_t::replace);

        const bool update = written_;   // rewritten later (AI summary): short message only
        if (!update) {
            std::cout << "\n╔══════════════════════════════════════════════════════════╗\n";
            std::cout << "║  PHASE 5/5: REPORT                                       ║\n";
            std::cout << "╚══════════════════════════════════════════════════════════╝\n";
        }

        // the C/C++/Java path writes its JSON itself when there was --json-out
        const bool writeJson = wantJson && !(legacyWroteJson_ && !jsonOut_.empty());
        if (writeJson) {
            std::ofstream(jsonPath) << jsonText;
            written.push_back(jsonPath.string());
        }
        if (wantMd) {
            std::ofstream(mdPath) << toMarkdown();
            written.push_back(mdPath.string());
        }
        if (wantPdf && legacy_.is_null()) {
            if (!pdf_ || !pdf_->config().enabled) {
                std::cout << "[REPORT] PDF-Export ist ausgeschaltet (--no-pdf / pdf_export.enabled) - nur Markdown + JSON\n";
            } else if (pdf_->exportJson(jsonText, jsonPath.string(), project_ + "_report")) {
                fs::path pdfPath = jsonPath;
                pdfPath.replace_extension(".pdf");
                if (!pdf_->config().outputDir.empty())
                    pdfPath = fs::absolute(pdf_->config().outputDir) / (jsonPath.stem().string() + ".pdf");
                written.push_back(pdfPath.string());
            } else {
                std::cout << "[REPORT] PDF konnte nicht erzeugt werden - Markdown + JSON liegen vor\n";
            }
        }
        written_ = true;
        if (update) {
            std::cout << "\nReport aktualisiert:\n";
            for (const auto& f : written) std::cout << "  " << f << "\n";
            return written;
        }

        const json& sum = j["summary"];
        std::cout << "Status: " << status_ << (error_.empty() ? "" : " (" + error_ + ")") << "\n";
        std::cout << "Bugs: " << sum["bugs"] << " (Checks " << sum["from_checks"] << ", AI-Review " << sum["from_ai_review"]
                  << ") | gefixt " << sum["fixed"] << ", abgelehnt " << sum["rejected_by_reviewer"]
                  << ", nicht verifiziert " << sum["not_verified"] << ", nicht gefixt " << sum["not_fixed"]
                  << ", nicht bearbeitet " << sum["not_processed"] << " | Umgebung: " << sum["environment_issues"] << "\n";
        for (const auto& p : phaseOrder_) std::cout << "  " << p << ": " << seconds(phaseSeconds(p)) << "\n";
        std::cout << "API: " << j["api"]["calls"] << " Aufrufe, " << j["api"]["total_tokens"] << " Tokens\n";
        std::cout << "Report:\n";
        for (const auto& f : written) std::cout << "  " << f << "\n";
    } catch (const std::exception& e) {
        logFailure("write", e.what());
    } catch (...) {
        logFailure("write", nullptr);
    }
    return written;
}

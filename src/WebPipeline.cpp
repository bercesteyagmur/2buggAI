#include "WebPipeline.h"
#include "Utf8.h"
#include "CodeChanger.h"
#include "FixRecord.h"
#include "ErrorCollector.h"
#include "ErrorMatcher.h"
#include "FileCollector.h"
#include "LanguageDetector.h"
#include "OpenAiClient.h"
#include "PdfReportExporter.h"
#include "AiReview.h"
#include "BugCollector.h"
#include "FixHistory.h"
#include "ProcessRunner.h"
#include "RunControl.h"
#include "RunReport.h"
#include "ShellQuote.h"
#include "UnifiedDiff.h"
#include "Versions.h"
#include "EnvironmentManager.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <map>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <regex>
#include <set>
#include <sstream>

namespace fs = std::filesystem;
using json = nlohmann::json;

static std::string toLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
    return s;
}

static std::string trim(const std::string& s) {
    size_t start = s.find_first_not_of(" \t\r\n");
    size_t end = s.find_last_not_of(" \t\r\n");
    return start == std::string::npos ? "" : s.substr(start, end - start + 1);
}

static std::string limit(const std::string& s, size_t maxChars) {
    return utf8_head_tail(s, maxChars);   // never cuts a multi-byte character
}

std::string WebPipeline::collectErrorOutput(const std::vector<SetupStep>& steps) {
    std::string out;
    for (const auto& s : steps) {
        if (s.ok() || s.skipped) continue;

        out += "===== STEP: " + s.name + " | exit code " + std::to_string(s.result.exit_code) + " =====\n";

        std::istringstream lines(s.result.output);
        for (std::string line; std::getline(lines, line);) {
            std::string t = trim(line);
            bool frame = (t.rfind("#", 0) == 0 || t.rfind("at ", 0) == 0);
            bool library = line.find("/vendor/") != std::string::npos
                        || line.find("/node_modules/") != std::string::npos;
            if (frame && library) continue;
            out += line + "\n";
        }
    }
    return out;
}

std::vector<CodeError> WebPipeline::parseErrors(const std::string& output, const std::string& projectPath) {
    static const std::string ext = "(?:php|ts|tsx|js|jsx|mjs|cjs|vue)";
    static const std::vector<std::regex> patterns = {
        std::regex("(\\S+\\." + ext + ")\\((\\d+),\\d+\\)"),
        std::regex("in (\\S+\\.php) on line (\\d+)"),
        std::regex("(/[^\\s:'\"()]+\\." + ext + ")\\((\\d+)\\)"),
        std::regex("((?:\\.{0,2}/)?[\\w@.\\-/]+\\." + ext + "):(\\d+)"),
    };

    std::vector<CodeError> errors;
    std::set<std::string> seen;
    fs::path root = fs::weakly_canonical(projectPath);

    std::string step;
    std::istringstream stream(output);
    for (std::string line; std::getline(stream, line);) {
        if (line.rfind("===== STEP: ", 0) == 0) {
            step = line.substr(12, line.find(" | ") - 12);
            continue;
        }
        for (const auto& re : patterns) {
            std::smatch m;
            if (!std::regex_search(line, m, re)) continue;

            fs::path p(m[1].str());
            if (p.is_relative()) p = root / p;
            std::error_code ec;
            p = fs::weakly_canonical(p, ec);
            if (ec || !fs::is_regular_file(p)) continue;

            std::string rel = p.lexically_relative(root).string();
            if (rel.empty() || rel.rfind("..", 0) == 0) continue;
            if (rel.rfind("vendor/", 0) == 0 || rel.find("node_modules/") != std::string::npos) continue;

            CodeError e;
            e.file = rel;
            e.line = std::stoi(m[2].str());
            e.message = limit(trim(line), 400);
            e.step = step;

            std::string key = e.file + ":" + std::to_string(e.line) + ":" + e.message;
            if (seen.insert(key).second) errors.push_back(e);
            break;
        }
    }
    return errors;
}

bool WebPipeline::isEnvironmentError(const std::string& errorName) {
    static const std::set<std::string> environment = {
        "missing_php_extension", "php_version_mismatch", "composer_dependency_conflict",
        "missing_app_key", "db_connection_failed", "npm_dependency_conflict",
        "node_version_mismatch", "lockfile_outdated",
        // fullstack projects (StackToolchain setup steps)
        "pip_install_failed", "npm_install_failed", "command_timeout"
    };
    return environment.count(errorName) > 0;
}

static std::vector<std::string> keywordsOf(const std::string& errorName, const std::vector<ErrorCategory>& checklist) {
    std::vector<std::string> keywords;
    for (const auto& c : checklist) {
        if (c.name != errorName) continue;
        for (const auto& k : c.keywords) {
            std::string lower = toLower(trim(k));
            if (!lower.empty() && lower != "-") keywords.push_back(lower);
        }
    }
    return keywords;
}

static std::map<std::string, std::string> splitSteps(const std::string& errorOutput) {
    std::map<std::string, std::string> steps;
    std::string current;
    std::istringstream stream(errorOutput);
    for (std::string line; std::getline(stream, line);) {
        if (line.rfind("===== STEP: ", 0) == 0) {
            current = line.substr(12, line.find(" | ") - 12);
            continue;
        }
        steps[current] += toLower(line) + "\n";
    }
    return steps;
}

static std::set<std::string> stepsContaining(const std::vector<std::string>& keywords,
                                             const std::map<std::string, std::string>& steps) {
    std::set<std::string> result;
    for (const auto& [name, text] : steps) {
        for (const auto& k : keywords) {
            if (text.find(k) != std::string::npos) { result.insert(name); break; }
        }
    }
    return result;
}

std::string WebPipeline::environmentCause(const std::string& errorName,
                                          const std::vector<ErrorCategory>& checklist,
                                          const std::string& errorOutput) {
    auto steps = splitSteps(errorOutput);
    std::set<std::string> errorSteps = stepsContaining(keywordsOf(errorName, checklist), steps);
    if (errorSteps.empty()) return "";

    static const std::set<std::string> downstream = {
        "http_server_error", "sql_table_not_found", "sql_column_not_found", "vite_manifest_missing"
    };

    std::set<std::string> checked;
    for (const auto& c : checklist) {
        if (!isEnvironmentError(c.name) || !checked.insert(c.name).second) continue;
        for (const auto& step : stepsContaining(keywordsOf(c.name, checklist), steps)) {
            if (errorSteps.count(step)) return c.name;
            if (downstream.count(errorName) && step.find("runtime") == std::string::npos) return c.name;
        }
    }
    return "";
}

std::vector<std::string> WebPipeline::filesForError(const std::string& errorName,
                                                    const std::vector<CodeError>& errors,
                                                    const std::vector<ErrorCategory>& checklist,
                                                    const std::string& errorOutput) {
    std::vector<std::string> keywords = keywordsOf(errorName, checklist);

    std::vector<std::string> files;
    auto add = [&](const std::string& f) {
        if (files.size() < 5 && std::find(files.begin(), files.end(), f) == files.end()) files.push_back(f);
    };

    for (const auto& e : errors) {
        std::string msg = toLower(e.message);
        for (const auto& k : keywords) {
            if (msg.find(k) != std::string::npos) {
                add(e.file);
                break;
            }
        }
    }

    if (files.empty()) {
        std::set<std::string> steps = stepsContaining(keywords, splitSteps(errorOutput));
        for (const auto& e : errors) {
            if (steps.count(e.step)) add(e.file);
        }
    }
    return files;
}

static std::string relevantOutput(const std::string& output, const std::vector<std::string>& files,
                                  const std::vector<std::string>& keywords) {
    std::string out;
    std::istringstream stream(output);
    for (std::string line; std::getline(stream, line);) {
        std::string lower = toLower(line);
        bool relevant = line.rfind("===== STEP:", 0) == 0;
        for (const auto& f : files) relevant = relevant || line.find(f) != std::string::npos;
        for (const auto& k : keywords) relevant = relevant || (!k.empty() && k != "-" && lower.find(k) != std::string::npos);
        if (relevant) out += line + "\n";
    }
    return limit(out.empty() ? output : out, 12000);
}

int WebPipeline::run(const WebPipelineOptions& options, const std::vector<std::string>& files) {
    const std::string targetPath = options.targetPath;
    const bool runtime = options.runtime;

    PipelineHooks hooks;

    LanguageDetector detector;
    hooks.languages = {"sql"};
    for (const auto& [lang, _] : detector.detectAll(files)) {
        hooks.languages.insert(lang == "blade" ? "php" : lang);
    }

    hooks.setup = [targetPath]() { return WebEnvironmentManager::setupProject(targetPath); };
    // PHP/JS projects are one unit: every re-check runs all checks.
    hooks.check = [targetPath, runtime](const std::string&) {
        return WebEnvironmentManager::runChecks(targetPath, runtime);
    };
    hooks.parseErrors = [targetPath](const std::string& output) { return parseErrors(output, targetPath); };

    return runWithHooks(options, hooks);
}

static void banner(const std::string& title) {
    std::cout << "\n╔══════════════════════════════════════════════════════════╗\n";
    std::cout << "║  " << title;
    // pad to the box width (titles are ASCII)
    for (size_t i = title.size(); i < 56; ++i) std::cout << ' ';
    std::cout << "║\n╚══════════════════════════════════════════════════════════╝\n";
}

MiniCheck WebPipeline::miniVerify(const std::string& projectRoot, const std::string& relativeFile) {
    MiniCheck mc;
    const std::string lang = LanguageDetector::languageOf(relativeFile);
    const std::string ext = fs::path(relativeFile).extension().string();
    const std::string full = (fs::path(projectRoot) / relativeFile).string();
    std::string command;

    if (lang == "python") {
        // the project's own virtualenv (created by the setup, e.g. uv with the required
        // Python) from the file's folder up to the root, then the system python3
        const LangVersion required = Versions::requiredPython(projectRoot, relativeFile);
        std::vector<std::string> interpreters;
        const fs::path root = fs::path(projectRoot).lexically_normal();
        for (fs::path dir = (root / relativeFile).parent_path();; dir = dir.parent_path()) {
            for (const char* venv : {".venv", "venv"}) {
                if (fs::exists(dir / venv / "bin" / "python")) interpreters.push_back((dir / venv / "bin" / "python").string());
            }
            if (dir == root || dir.generic_string().size() <= root.generic_string().size()) break;
        }
        interpreters.push_back(EnvironmentManager::getPythonExecutable(projectRoot));
        interpreters.push_back("python3");

        std::string python;
        LangVersion newest;
        for (const auto& candidate : interpreters) {
            if (candidate != "python3" && !fs::exists(candidate)) continue;
            const LangVersion v = Versions::ofExecutable(candidate);
            if (!v.known()) continue;
            if (newest < v) newest = v;
            if (!required.known() || !(v < required)) { python = candidate; break; }
        }
        if (!newest.known()) { mc.name = "py_compile nicht möglich (kein Python gefunden)"; return mc; }
        if (python.empty()) {
            mc.name = "py_compile übersprungen (Python " + newest.str() + " lokal < " + required.str() + " gefordert)";
            return mc;
        }
        mc.name = "py_compile (Python " + Versions::ofExecutable(python).str() + ")";
        command = (python == "python3" ? python : ShellQuote::quote(python)) + " -m py_compile " + ShellQuote::quote(full);
    } else if (ext == ".js" || ext == ".mjs" || ext == ".cjs") {
        const LangVersion required = Versions::requiredNode(projectRoot, relativeFile);
        const LangVersion local = Versions::localNode();
        if (!local.known()) { mc.name = "node --check nicht möglich (node fehlt)"; return mc; }
        if (required.known() && local < required) {
            mc.name = "node --check übersprungen (Node " + local.str() + " lokal < " + required.str() + " gefordert)";
            return mc;
        }
        mc.name = "node --check";
        command = "node --check " + ShellQuote::quote(full);
    } else {
        mc.name = "keine Datei-Prüfung für diesen Dateityp";
        return mc;
    }

    RunOptions options;
    options.echo = false;
    options.timeoutSec = runLimits().miniCheckTimeout;
    options.nonInteractive = true;
    options.env = {{"PYTHONPYCACHEPREFIX", (fs::temp_directory_path() / "buggai_pycache").string()}};
    const RunResult r = run_process(command, options);
    mc.ran = true;
    mc.ok = r.exit_code == 0;
    mc.output = limit(r.output, 3000);
    return mc;
}

std::string WebPipeline::rejectFix(const std::string& original, const std::string& fixed) {
    auto lines = [](const std::string& text) {
        std::vector<std::string> out;
        std::istringstream in(text);
        for (std::string line; std::getline(in, line);) out.push_back(line);
        return out;
    };
    const std::vector<std::string> before = lines(original), after = lines(fixed);
    const long removed = static_cast<long>(before.size()) - static_cast<long>(after.size());
    if (before.size() >= 40 && removed > 20 && after.size() * 4 < before.size() * 3) {
        return "Fix würde " + std::to_string(removed) + " von " + std::to_string(before.size())
             + " Zeilen löschen (vermutlich unvollständige Antwort des Modells) - verworfen";
    }
    if (fixed.find("...[truncated]...") != std::string::npos && original.find("...[truncated]...") == std::string::npos) {
        return "Fix enthält die Kürzungsmarke statt des vollständigen Codes - verworfen";
    }
    // new comment lines that stand in for code: "# ... rest of the file", "// existing code"
    static const std::regex placeholder(
        R"re(^\s*(#|//|/\*|\*|<!--)\s*(\.\.\.|…|.*\b(rest of (the )?(file|code|class|module|function|methods?)|existing code|code (around|above|below) here|remaining (code|methods|functions)|unchanged|omitted for brevity|same as (before|above))\b))re",
        std::regex::icase);
    std::set<std::string> known(before.begin(), before.end());
    for (const auto& line : after) {
        if (known.count(line)) continue;
        if (line.size() < 300 && std::regex_search(line, placeholder)) {
            return "Fix enthält einen Platzhalter statt Code (\"" + utf8_safe_truncate(trim(line), 80) + "\") - verworfen";
        }
    }
    return "";
}

namespace {

// Text the Debugger gets for one bug (instead of the whole compiler output).
std::string bugRequestText(const Bug& b, const std::string& errorOutput) {
    std::string s = "Bug found by " + std::string(b.source == "ai_review" ? "the AI review of the source code"
                                                                         : "the check '" + b.step + "' (tool: " + b.tool + ")") + "\n";
    s += "Location: " + b.file + ":" + std::to_string(b.line) + "\n";
    s += "Category: " + b.category + ", severity: " + b.severity + "\n";
    s += "Message: " + b.message + "\n";
    if (b.source == "check") {
        const std::string related = relevantOutput(errorOutput, {b.file}, {});
        if (!related.empty()) s += "\nRelated tool output:\n" + limit(related, 8000) + "\n";
    } else if (!b.proposedFix.empty()) {
        s += "\nProposed fix of the reviewer (a hint only; verify that it is correct and complete):\n"
             + limit(b.proposedFix, 6000) + "\n";
    }
    s += "\nFix exactly this bug at " + b.file + ":" + std::to_string(b.line)
       + ". Keep the rest of the file unchanged. If it is not a real bug, return success=false.";
    return s;
}

// Status of a bug after a fix attempt that was not accepted by the agents.
std::pair<std::string, std::string> rejectedStatus(const FixResult& r) {
    if (r.verification.ran && !r.verification.confirmed) return {"not_verified", "Verifier: " + r.verification.reason};
    if (r.review.ran && !r.review.approved) return {"rejected_by_reviewer", "Reviewer: " + r.review.comment};
    return {"not_fixed", r.failure_reason.empty() ? "kein verwertbarer Fix" : r.failure_reason};
}

} // namespace

int WebPipeline::runWithHooks(const WebPipelineOptions& options, const PipelineHooks& hooks) {
    const std::string& targetPath = options.targetPath;
    const RunLimits& lim = runLimits();
    RunReport& rr = RunReport::instance();
    rr.setPipeline(options.pipeline);
    rr.setMode(std::string("Setup + Checks (je einmal, mit Zeitlimit)") + (lim.aiReview ? " + AI-Review" : "")
               + " -> Fix-Loop (Debugger/Reviewer/Verifier) mit Mini-Verifikation");
    auto updateStack = [&]() {
        if (!hooks.extendReport) return;
        json extra = json::object();
        hooks.extendReport(extra);
        if (extra.contains("stack")) rr.setStack(extra["stack"]);
    };
    updateStack();
    rr.setComponents(LanguageDetector::detectComponents(targetPath));

    // ================= Phase 1: setup, every step once =================
    banner("PHASE 1/5: SETUP (einmal, " + std::to_string(lim.setupTimeout) + " s/Schritt, Budget "
           + std::to_string(lim.setupBudget) + " s)");
    rr.phaseStart("1 Setup");
    RunReport::forceFailPoint("setup");
    const std::vector<SetupStep> setup = hooks.setup();
    rr.phaseEnd("1 Setup");
    WebEnvironmentManager::printSummary(setup);
    WebEnvironmentManager::printSetupProblems(setup);
    rr.setSetup(setup);

    std::vector<EnvIssue> environment;
    for (const auto& s : setup) {
        if (!s.ok()) environment.push_back({"setup", s.name, BugCollector::toolOfStep(s.name), "",
                                            WebEnvironmentManager::failureReason(s)});
    }
    rr.setEnvironment(environment);
    RunControl::checkInterrupted();

    // ================= Phase 2: checks, every check once =================
    banner("PHASE 2/5: CHECKS (einmal, " + std::to_string(lim.checkTimeout) + " s/Check, Budget "
           + std::to_string(lim.checkBudget) + " s)");
    rr.phaseStart("2 Checks");
    RunReport::forceFailPoint("checks");
    const std::vector<SetupStep> checks = hooks.check("");
    rr.phaseEnd("2 Checks");
    WebEnvironmentManager::printSummary(checks, "CHECK SUMMARY");
    RunControl::checkInterrupted();

    // ================= Phase 3: collect everything for the fix loop =================
    banner("PHASE 3/5: FEHLER SAMMELN + AI-REVIEW");
    rr.phaseStart("3 Sammeln + AI-Review");
    const std::string errorOutput = collectErrorOutput(checks);
    const std::vector<CodeError> codeErrors = hooks.parseErrors(errorOutput);

    ChecklistReader reader;
    const auto checklist = reader.load();
    ErrorMatcher matcher(checklist);

    BugCollector::SetupProblem setupProblem = hooks.setupProblem;
    if (!setupProblem) {
        std::string failed;
        for (const auto& s : setup) if (!s.ok()) failed += (failed.empty() ? "" : ", ") + s.name;
        setupProblem = [failed](const CodeError&) { return failed.empty() ? std::string() : "Setup unvollständig: " + failed; };
    }
    Collected collected = BugCollector::collect(targetPath, checks, codeErrors, matcher, setupProblem);
    environment.insert(environment.end(), collected.environment.begin(), collected.environment.end());
    rr.setChecks(collected.checks, checks);
    rr.setEnvironment(environment);
    std::vector<Bug> bugs = collected.bugs;

    std::cout << "Check-Fehler mit Datei+Zeile: " << bugs.size() << " (Duplikate entfernt: " << collected.duplicates << ")\n";
    for (const auto& b : bugs) std::cout << "  " << b.file << ":" << b.line << "  [" << b.tool << "] " << b.category << "\n";
    std::cout << "Umgebungsprobleme (nicht im Fix-Loop): " << environment.size() << "\n";
    for (const auto& e : environment) std::cout << "  - [" << e.kind << "] " << e.where << ": " << utf8_safe_truncate(e.reason, 160) << "\n";

    OpenAIClient fixClient;

    // AI review of the source code: also finds bugs when the checks report nothing
    json aiInfo = json::object();
    if (!lim.aiReview) {
        aiInfo = {{"status", "aus (--no-ai-review)"}};
    } else if (static_cast<int>(bugs.size()) >= lim.maxBugs) {
        aiInfo = {{"status", "übersprungen"}, {"reason", "--max-bugs (" + std::to_string(lim.maxBugs) + ") ist durch Check-Fehler bereits erreicht"}};
    } else {
        const AiReview::Selection selection = AiReview::select(targetPath, lim.maxFiles);
        const std::vector<AiReview::Batch> batches = AiReview::batches(targetPath, selection, lim.batchTokens);
        std::cout << "\nAI-Review: " << selection.files.size() << " von " << selection.candidates << " Dateien, "
                  << batches.size() << " Batch(es) (max. " << lim.batchTokens << " Tokens)\n";

        std::set<std::string> known;
        for (const auto& b : bugs) known.insert(b.file + ":" + std::to_string(b.line));
        for (const auto& e : environment) known.insert(e.where);

        int findings = 0, failedBatches = 0;
        json batchInfo = json::array();
        for (size_t i = 0; i < batches.size(); ++i) {
            RunControl::checkInterrupted();
            const int remaining = lim.maxBugs - static_cast<int>(bugs.size());
            if (remaining <= 0) break;
            const auto& batch = batches[i];
            std::cout << "  Batch " << (i + 1) << "/" << batches.size() << ": " << batch.files.size() << " Datei(en)";
            if (!batch.context.empty()) std::cout << " + " << batch.context.size() << " Test(s) als Kontext";
            std::cout << " (~" << batch.bytes / 4 << " Tokens)\n";

            const LlmResponse resp = fixClient.review_code(
                AiReview::instructions(), AiReview::requestText(targetPath, batch, options.fixDescription, std::min(remaining, 10)));
            RunControl::checkInterrupted();
            if (!resp.ok) {
                ++failedBatches;
                std::cout << "    -> Fehler: " << resp.error << "\n";
                batchInfo.push_back({{"files", batch.files}, {"error", resp.error}});
                continue;
            }
            int added = 0;
            for (Bug& b : AiReview::parseFindings(resp.text, batch, targetPath, std::min(remaining, 10))) {
                if (!known.insert(b.file + ":" + std::to_string(b.line)).second) continue;   // already found by a check
                std::cout << "    -> " << b.file << ":" << b.line << "  [" << b.severity << "] " << b.category << "\n";
                bugs.push_back(b);
                ++added;
            }
            findings += added;
            batchInfo.push_back({{"files", batch.files}, {"context", batch.context}, {"findings", added}});
        }
        aiInfo = {{"status", failedBatches == static_cast<int>(batches.size()) && !batches.empty() ? "fehlgeschlagen" : "ok"},
                  {"files", selection.files.size()}, {"candidates", selection.candidates},
                  {"batches", batches.size()}, {"failed_batches", failedBatches}, {"findings", findings},
                  {"reviewed_files", selection.files}, {"batch_details", batchInfo}};
    }
    rr.setAiReview(aiInfo);

    for (size_t i = 0; i < bugs.size(); ++i) {
        bugs[i].id = static_cast<int>(i) + 1;
        if (static_cast<int>(i) >= lim.maxBugs) bugs[i].statusReason = "nicht bearbeitet: Limit --max-bugs (" + std::to_string(lim.maxBugs) + ")";
    }
    rr.setBugs(bugs);
    rr.phaseEnd("3 Sammeln + AI-Review");

    // ================= Phase 4: fix loop, no full re-checks =================
    banner("PHASE 4/5: FIX-LOOP (" + std::to_string(std::min<size_t>(bugs.size(), static_cast<size_t>(lim.maxBugs)))
           + " Bug(s), max. " + std::to_string(lim.maxIterations) + " Iterationen)");
    rr.phaseStart("4 Fix-Loop");
    RunReport::forceFailPoint("fix");

    const PdfExportConfig reportConfig = options.pdf ? options.pdf->config() : PdfReportExporter::loadConfig(targetPath);
    FixReportBuilder fixReport(targetPath, reportConfig.contextLines, reportConfig.language);
    fixReport.setPipeline(LlmProvider::pipelineEnabled());
    std::map<std::string, ErrorInfo> infos;
    fixReport.setDescriber([&](const std::string& key) { return infos[key]; });
    const json reportMeta = {
        {"project", fs::path(targetPath).lexically_normal().filename().string()},
        {"target", targetPath},
        {"fix_description", options.fixDescription},
        {"run_id", options.pdf ? options.pdf->runId() : std::string()},
        {"models", OpenAIClient::describeModels()}
    };

    const std::string checklistRaw = reader.loadRaw();
    FileCollector collector;
    CodeChanger changer(targetPath);
    const std::string pdfName = fs::path(targetPath).lexically_normal().filename().string() + "_report";
    int pdfIteration = 0;

    for (auto& bug : bugs) {
        if (bug.id > lim.maxBugs) break;
        RunControl::checkInterrupted();

        const std::string key = "B" + std::to_string(bug.id) + " " + bug.category;
        ErrorInfo info;
        info.file = bug.file;
        info.lines = {bug.line};
        info.language = LanguageDetector::languageOf(bug.file);
        info.tool = bug.source == "ai_review" ? "AI-Review" : bug.tool;
        info.severity = bug.severity;
        info.message = bug.message;
        infos[key] = info;
        const int reportId = fixReport.beginError(key);

        std::cout << "\n[B" << bug.id << "] " << bug.category << "  " << bug.file << ":" << bug.line << "  ("
                  << (bug.source == "ai_review" ? "AI-Review" : "Check " + bug.tool) << ")\n";

        std::vector<std::string> history;
        std::string status = "not_fixed", reason;
        for (int attempt = 1; attempt <= lim.maxIterations; ++attempt) {
            RunControl::checkInterrupted();
            bug.iterations = attempt;
            std::cout << "  Iteration " << attempt << "/" << lim.maxIterations << "\n";

            FixContext context;
            if (hooks.context) context = hooks.context(bug.category, {bug.file}, codeErrors);
            // The file of the bug always goes in completely (a shortened file would come back
            // shortened); related files only while the request stays below the limit.
            constexpr size_t MAX_SOURCE = 80000, MAX_TARGET = 150000;
            const std::string targetCode = collector.readSourceCode((fs::path(targetPath) / bug.file).string());
            if (targetCode.size() > MAX_TARGET) {
                status = "not_fixed";
                reason = "Datei zu groß für einen vollständigen Fix (" + std::to_string(targetCode.size() / 1024) + " KB)";
                std::cout << "  -> " << reason << "\n";
                break;
            }
            std::stringstream source;
            source << "===== FILE: " << bug.file << " =====\n" << targetCode << "\n\n";
            for (const auto& f : context.files) {
                if (f == bug.file) continue;
                const std::string code = collector.readSourceCode((fs::path(targetPath) / f).string());
                if (source.str().size() + code.size() > MAX_SOURCE) continue;
                source << "===== FILE: " << f << " =====\n" << code << "\n\n";
            }

            FixRequest req;
            req.error_name = bug.category;
            req.error_output = bugRequestText(bug, errorOutput);
            req.language = LanguageDetector::languageOf(bug.file);
            req.source_code = source.str();
            req.checklist = checklistRaw;
            req.cross_context = context.note;
            req.explanation_language = reportConfig.language == "en" ? "English" : "German";
            req.previous_attempts = history;

            FixResult res = fixClient.fix_code(req);
            RunControl::checkInterrupted();
            if (!res.success || res.fixed_code.empty()) {
                fixReport.addAttempt(reportId, attempt, res, "", false, false, {}, {});
                std::tie(status, reason) = rejectedStatus(res);
                std::cout << "  -> " << status << ": " << utf8_safe_truncate(reason, 200) << "\n";
                history.push_back(FixHistory::describeAttempt(attempt, res.file_path, res.explanation.fix,
                                                              "not applied: " + reason, ""));
                continue;
            }

            // guard before writing: an incomplete answer must never replace the file
            {
                fs::path proposed = fs::path(res.file_path);
                if (proposed.is_relative()) proposed = fs::path(targetPath) / proposed;
                std::ifstream in(proposed, std::ios::binary);
                std::stringstream current;
                current << in.rdbuf();
                const std::string rejected = rejectFix(current.str(), res.fixed_code);
                if (!rejected.empty()) {
                    res.success = false;
                    res.failure_reason = rejected;
                    fixReport.addAttempt(reportId, attempt, res, "", false, false, {}, {});
                    status = "not_fixed";
                    reason = rejected;
                    std::cout << "  -> " << rejected << "\n";
                    history.push_back(FixHistory::describeAttempt(attempt, res.file_path, res.explanation.fix,
                        "rejected by the tool: " + rejected + ". Return the COMPLETE file content, no placeholders", ""));
                    continue;
                }
            }

            try {
                changer.apply_fix(res);
            } catch (const std::exception& e) {
                fixReport.addAttempt(reportId, attempt, res, "", false, false, {}, {}, e.what());
                status = "not_fixed";
                reason = std::string("Fix konnte nicht geschrieben werden: ") + e.what();
                std::cout << "  -> " << reason << "\n";
                continue;
            }

            // mini verification of the changed file only (no setup, no full checks)
            std::string changed = res.file_path;
            if (fs::path(changed).is_absolute()) changed = fs::path(changed).lexically_relative(targetPath).generic_string();
            const MiniCheck mini = miniVerify(targetPath, changed);
            const std::string verifiedBy = res.verification.ran ? "Verifier bestätigt" : "ohne Verifier (Einzelmodell)";
            if (mini.ran && !mini.ok) {
                const std::string original = changer.previousContent();
                changer.revert();
                reason = mini.name + " fehlgeschlagen, Fix zurückgenommen: " + FixHistory::errorExcerpt(mini.output, 4);
                fixReport.addAttempt(reportId, attempt, res, original, true, false, {}, {mini.name}, "", reason);
                status = "not_verified";
                std::cout << "  -> " << mini.name << " FEHLGESCHLAGEN, Fix zurückgenommen\n";
                history.push_back(FixHistory::describeAttempt(attempt, changed, res.explanation.fix,
                                                              "reverted: " + mini.name + " failed", mini.output));
                continue;
            }

            fixReport.addAttempt(reportId, attempt, res, changer.previousContent(), true, true, {}, {});
            // nothing could check the fix (no file check for this file / language version, no
            // Verifier in single-model mode): it stays applied, but it is not called "fixed"
            const bool verified = mini.ran || res.verification.ran;
            status = verified ? "fixed" : "not_verified";
            reason = "Iteration " + std::to_string(attempt) + ": " + (mini.ran ? mini.name + " ok, " : mini.name + ", ") + verifiedBy
                   + (verified ? "" : " - angewendet, aber nicht verifiziert (Diff prüfen)");
            bug.verification = verified ? (mini.ran ? mini.name + " ok + " : "") + verifiedBy : "keine (" + mini.name + ", kein Verifier)";
            bug.diff = unified_diff(changer.previousContent(), res.fixed_code, changed);
            std::cout << "  -> " << (verified ? "gefixt" : "angewendet, NICHT verifiziert") << " (" << bug.verification << ")\n";

            if (options.pdf && options.pdf->config().perIteration) {
                options.pdf->exportIteration(++pdfIteration, {
                    {"iteration", pdfIteration}, {"bug", bug.id}, {"attempt", attempt}, {"file_path", changed},
                    {"category", bug.category}, {"fixed_code", res.fixed_code}
                }, options.jsonOutFile, pdfName);
            }
            break;
        }

        bug.status = status;
        bug.statusReason = reason;
        if (status == "fixed") fixReport.finishError(reportId, true, reason);
        else if (!bug.diff.empty()) fixReport.setStatus(reportId, status, reason);   // applied, not verified
        else {
            fixReport.finishError(reportId, false);
            fixReport.setStatus(reportId, status, reason);
        }
        rr.setBugs(bugs);
        rr.setFixReport(fixReport.toJson(reportMeta));
    }
    rr.phaseEnd("4 Fix-Loop");

    // ================= Phase 5: report =================
    updateStack();
    rr.setFixReport(fixReport.toJson(reportMeta));
    rr.write();

    // Optional AI summary of the report (existing analysis + checklist learning); never fatal
    if (!bugs.empty()) {
        RunControl::checkInterrupted();
        std::cout << "\n=== AI-Zusammenfassung des Reports ===\n";
        json brief = RunReport::instance().toJson();
        brief.erase("fix_report");
        brief.erase("setup");
        OpenAIResult r = fixClient.debug_report(brief.dump(-1, ' ', false, json::error_handler_t::replace));
        if (r.http_status >= 200 && r.http_status < 300 && !r.text.empty()) {
            std::cout << r.text << "\n";
            for (const auto& entry : reader.appendFromAiAnalysis(r.text, checklist)) {
                std::cout << "New Checklist Entry: " << entry << "\n";
            }
            rr.setAiAnalysis(r.text);
            rr.write();
        } else {
            std::cout << "(keine AI-Zusammenfassung: HTTP " << r.http_status << ")\n";
        }
    }
    return 0;
}

#include "BugCollector.h"
#include "LanguageDetector.h"
#include "Versions.h"

#include <algorithm>
#include <filesystem>
#include <map>
#include <regex>
#include <set>
#include <sstream>

namespace {

std::string toLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
    return s;
}

bool startsWith(const std::string& s, const std::string& prefix) { return s.rfind(prefix, 0) == 0; }

bool contains(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

// checklist languages that may describe an error in a file of this type
std::vector<std::string> languagesOfFile(const std::string& file) {
    const std::string lang = LanguageDetector::languageOf(file);
    if (lang == "typescript") return {"typescript", "javascript"};
    if (lang == "vue") return {"vue", "typescript", "javascript"};
    if (lang.empty()) return {};
    return {lang};
}

// categories that describe the machine / the setup, never a bug of the code
bool isSetupCategory(const std::string& c) {
    static const std::set<std::string> setup = {
        "pip_install_failed", "npm_install_failed", "command_timeout", "npm_dependency_conflict",
        "node_version_mismatch", "lockfile_outdated", "composer_dependency_conflict", "missing_php_extension",
        "php_version_mismatch", "package_installation_failure", "package_not_found_error", "packaging_error",
        "db_connection_failed", "missing_app_key"
    };
    return setup.count(c) > 0;
}

// Category that follows from the tool itself; empty when the tool says nothing specific.
std::string toolCategory(const std::string& tool, const std::string& file, const std::string& message) {
    const std::string lang = LanguageDetector::languageOf(file);
    if (BugCollector::isSyntaxError(tool, message)) {
        if (lang == "python") return "syntax_error_python";
        if (lang == "javascript") return "js_syntax_error";
        if (lang == "typescript") return "ts_syntax_error";
    }
    if (tool == "mypy") return "mypy_type_error";
    if (tool == "tsc" || tool == "vue-tsc") return "ts_type_error";
    if (tool == "eslint") return "eslint_error";
    if (tool == "ruff" || tool == "flake8") return "python_lint_error";
    if (tool == "pytest") return "python_test_failure";
    if (tool == "jest" || tool == "vitest") return "js_test_failed";
    if (tool == "sql" || tool == "sqlfluff" || tool == "alembic") {
        return toLower(message).find("syntax error") != std::string::npos ? "sql_syntax_error" : "sql_migration_failed";
    }
    return "";
}

std::string genericCategory(const std::string& tool, const std::string& file) {
    const std::string lang = LanguageDetector::languageOf(file);
    return (lang.empty() ? std::string("code") : lang) + "_" + (tool.empty() ? std::string("error") : tool + "_error");
}

} // namespace

std::string BugCollector::toolOfStep(const std::string& step) {
    const size_t sep = step.find(": ");
    const std::string tool = sep == std::string::npos ? step : step.substr(sep + 2);
    if (tool == "type check") return "tsc";
    if (startsWith(tool, "syntax check")) return "php-l";
    if (contains(tool, "run build")) return "build";
    if (tool == "php tests") return "phpunit";
    if (tool == "js tests") return "js-tests";
    if (contains(tool, "smoke test")) return "smoke-test";
    return tool;
}

bool BugCollector::categoryFitsTool(const std::string& category, const std::string& tool) {
    if (isSetupCategory(category)) return false;
    if (startsWith(category, "mypy_")) return tool == "mypy";
    if (startsWith(category, "ts_")) return tool == "tsc" || tool == "vue-tsc";
    if (category == "eslint_error") return tool == "eslint";
    if (startsWith(category, "pytest_")) return tool == "pytest";
    if (category == "js_test_failed") return tool == "jest" || tool == "vitest" || tool == "js-tests";
    if (startsWith(category, "sql_") || category == "orm_schema_mismatch")
        return tool == "sql" || tool == "sqlfluff" || tool == "alembic" || tool == "prisma";
    return true;
}

bool BugCollector::isMissingDependency(const std::string& message) {
    static const std::vector<std::string> markers = {
        "modulenotfounderror", "importerror", "no module named", "cannot find module", "ts2307",
        "failed to resolve import", "could not resolve", "cannot find package", "err_module_not_found"
    };
    const std::string lower = toLower(message);
    return std::any_of(markers.begin(), markers.end(), [&](const std::string& m) { return contains(lower, m); });
}

BugCollector::ModuleOrigin BugCollector::moduleOrigin(const std::string& projectRoot, const std::string& file,
                                                     const std::string& message) {
    namespace fs = std::filesystem;
    static const std::regex python(R"re(No module named '([A-Za-z0-9_\.]+)')re");
    static const std::regex node(R"re(Cannot find module '([^']+)')re");
    const fs::path root = fs::path(projectRoot).lexically_normal();
    const fs::path fileDir = (root / file).lexically_normal().parent_path();
    std::error_code ec;
    std::smatch m;

    if (std::regex_search(message, m, node)) {
        const std::string name = m[1].str();
        if (name.rfind("./", 0) != 0 && name.rfind("../", 0) != 0) {
            return name.rfind("@/", 0) == 0 || name.rfind("~/", 0) == 0 ? ModuleOrigin::LocalMissing : ModuleOrigin::External;
        }
        const fs::path base = (fileDir / name).lexically_normal();
        for (const char* ext : {"", ".ts", ".tsx", ".js", ".jsx", ".mjs", ".cjs", ".vue", ".json", "/index.ts", "/index.js"}) {
            if (fs::is_regular_file(base.string() + ext, ec)) return ModuleOrigin::LocalPresent;
        }
        return ModuleOrigin::LocalMissing;
    }
    if (!std::regex_search(message, m, python)) return ModuleOrigin::External;

    std::vector<std::string> parts;
    std::stringstream dotted(m[1].str());
    for (std::string p; std::getline(dotted, p, '.');) if (!p.empty()) parts.push_back(p);
    if (parts.empty()) return ModuleOrigin::External;

    // from the file's folder up to the project root: the top package, then the whole module
    bool topFound = false;
    fs::path dir = fileDir;
    for (int guard = 0; guard < 32; ++guard) {
        if (fs::is_directory(dir / parts[0], ec) || fs::exists(dir / (parts[0] + ".py"), ec)) {
            topFound = true;
            fs::path module = dir;
            for (const auto& p : parts) module /= p;
            if (fs::is_directory(module, ec) || fs::exists(module.string() + ".py", ec)) return ModuleOrigin::LocalPresent;
        }
        if (dir == root || dir.generic_string().size() <= root.generic_string().size()) break;
        dir = dir.parent_path();
    }
    return topFound ? ModuleOrigin::LocalMissing : ModuleOrigin::External;
}

bool BugCollector::isLocalModule(const std::string& projectRoot, const std::string& file, const std::string& message) {
    return moduleOrigin(projectRoot, file, message) != ModuleOrigin::External;
}

bool BugCollector::isSyntaxError(const std::string& tool, const std::string& message) {
    const std::string lower = toLower(message);
    if (contains(lower, "syntaxerror") || contains(lower, "indentationerror") || contains(lower, "taberror")) return true;
    return (tool == "compileall" || tool == "py_compile") && contains(lower, "invalid syntax");
}

std::string BugCollector::languageVersionProblem(const std::string& projectRoot, const std::string& file,
                                                 const std::string& interpreter) {
    const std::string lang = LanguageDetector::languageOf(file);
    if (lang == "python") {
        const LangVersion required = Versions::requiredPython(projectRoot, file);
        const LangVersion local = interpreter.empty() ? Versions::localPython() : Versions::ofExecutable(interpreter);
        if (required.known() && local.known() && local < required) {
            return "Python " + local.str() + " lokal, das Projekt verlangt >= " + required.str()
                 + " (requires-python / .python-version): der Syntaxfehler kommt von der älteren Python-Version";
        }
    } else if (lang == "javascript") {
        const LangVersion required = Versions::requiredNode(projectRoot, file);
        const LangVersion local = Versions::localNode();
        if (required.known() && local.known() && local < required) {
            return "Node " + local.str() + " lokal, das Projekt verlangt >= " + required.str()
                 + " (engines.node / .nvmrc): der Syntaxfehler kommt von der älteren Node-Version";
        }
    }
    return "";
}

std::string BugCollector::classify(const std::string& tool, const std::string& file,
                                   const std::string& message, ErrorMatcher& matcher) {
    // categories without a language ("general"): the matcher returns them for any language
    std::vector<std::string> general;
    for (const auto& c : matcher.match(message, "-")) {
        if (categoryFitsTool(c, tool)) general.push_back(c);
    }
    // categories of the file's own language(s) first, then the general ones
    for (const auto& lang : languagesOfFile(file)) {
        for (const auto& c : matcher.match(message, lang)) {
            if (std::find(general.begin(), general.end(), c) != general.end()) continue;
            if (categoryFitsTool(c, tool)) return c;
        }
    }
    // then what the tool itself tells, then the general categories
    const std::string fromTool = toolCategory(tool, file, message);
    if (!fromTool.empty()) return fromTool;
    if (!languagesOfFile(file).empty() && !general.empty()) return general.front();
    return genericCategory(tool, file);
}

Collected BugCollector::collect(const std::string& projectRoot,
                                const std::vector<SetupStep>& checks,
                                const std::vector<CodeError>& errors,
                                ErrorMatcher& matcher,
                                const SetupProblem& setupProblem) {
    Collected out;
    std::map<std::string, std::string> commandOf;
    for (const auto& s : checks) commandOf[s.name] = s.command;

    std::map<std::string, int> located;   // step -> errors with file + line
    std::set<std::string> seen;
    std::vector<Bug> warnings;

    for (const auto& e : errors) {
        const std::string tool = !e.tool.empty() ? e.tool : toolOfStep(e.step);
        if (e.file.empty() || e.line <= 0) {
            out.environment.push_back({"tool_config", e.step, tool, e.message,
                                       "Fehler ohne Datei/Zeile - Tool- oder Konfigurationsproblem, kein Code-Fix"});
            continue;
        }
        located[e.step]++;
        const std::string where = e.file + ":" + std::to_string(e.line);
        if (!seen.insert(where).second) {
            out.duplicates++;
            continue;
        }

        if (isMissingDependency(e.message)) {
            const ModuleOrigin origin = moduleOrigin(projectRoot, e.file, e.message);
            if (origin == ModuleOrigin::LocalPresent) {
                out.environment.push_back({"tool_config", where, tool, e.message,
                                           "Das Modul liegt im Projekt, ist für das Tool aber nicht importierbar "
                                           "(Suchpfad/Arbeitsverzeichnis) - kein Code-Fehler"});
                continue;
            }
            const std::string problem = origin == ModuleOrigin::External && setupProblem ? setupProblem(e) : "";
            if (!problem.empty()) {
                out.environment.push_back({"dependency", where, tool, e.message,
                                           "Abhängigkeiten fehlen, weil das Setup fehlgeschlagen ist (" + problem + ")"});
                continue;
            }
        }
        if (isSyntaxError(tool, e.message)) {
            const std::string problem = languageVersionProblem(projectRoot, e.file,
                                                               Versions::pythonOfCommand(commandOf[e.step]));
            if (!problem.empty()) {
                out.environment.push_back({"language_version", where, tool, e.message, problem});
                continue;
            }
        }

        Bug b;
        b.source = "check";
        b.tool = tool;
        b.component = e.component;
        b.step = e.step;
        b.file = e.file;
        b.line = e.line;
        b.severity = e.severity.empty() ? "error" : e.severity;
        b.message = e.message;
        b.category = classify(tool, e.file, e.message, matcher);
        (b.severity == "warning" ? warnings : out.bugs).push_back(b);
    }
    out.bugs.insert(out.bugs.end(), warnings.begin(), warnings.end());

    for (const auto& s : checks) {
        CheckStatus c;
        c.name = s.name;
        c.seconds = s.seconds;
        if (s.skipped) {
            c.status = "skipped";
            c.reason = s.skipReason;
            if (s.skipReason.rfind("setup failed", 0) == 0) {
                out.environment.push_back({"dependency", s.name, toolOfStep(s.name), "",
                                           "Check übersprungen, Abhängigkeiten fehlen (" + s.skipReason + ")"});
            }
        } else if (s.ok()) {
            c.status = "ok";
        } else if (s.result.timed_out) {
            c.status = "skipped";
            c.reason = WebEnvironmentManager::failureReason(s);
            c.errors = located[s.name];
        } else if (located[s.name] > 0) {
            c.status = "errors";
            c.errors = located[s.name];
        } else {
            c.status = "skipped";
            c.reason = "gescheitert ohne Fehler mit Datei/Zeile: " + WebEnvironmentManager::failureReason(s);
            out.environment.push_back({"tool_config", s.name, toolOfStep(s.name), WebEnvironmentManager::failureReason(s),
                                       "Check gescheitert ohne verwertbaren Fehler (Tool/Konfiguration), kein Code-Fix"});
        }
        out.checks.push_back(c);
    }
    return out;
}

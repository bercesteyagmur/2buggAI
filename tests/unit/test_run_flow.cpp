#include "minitest.h"
#include "test_support.h"

#include "AiReview.h"
#include "BugCollector.h"
#include "ChecklistReader.h"
#include "ErrorMatcher.h"
#include "RunControl.h"
#include "RunReport.h"
#include "Utf8.h"
#include "Versions.h"
#include "WebPipeline.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <sstream>

using support::TempProject;
namespace fs = std::filesystem;

namespace {

ErrorMatcher& matcher() {
    static ChecklistReader reader;
    static ErrorMatcher m(reader.load());
    return m;
}

CodeError error(const std::string& file, int line, const std::string& message, const std::string& tool,
                const std::string& step, const std::string& component = "") {
    CodeError e;
    e.file = file;
    e.line = line;
    e.message = message;
    e.tool = tool;
    e.step = step;
    e.component = component;
    return e;
}

SetupStep failedStep(const std::string& name, const std::string& command, const std::string& output, int code = 1) {
    SetupStep s;
    s.name = name;
    s.command = command;
    s.result.exit_code = code;
    s.result.output = output;
    return s;
}

std::string readAll(const fs::path& p) {
    std::ifstream in(p);
    std::stringstream b;
    b << in.rdbuf();
    return b.str();
}

}

TEST_CASE("versions: lower bound of a constraint") {
    CHECK(Versions::minimumOf(">=3.14,<4.0").str() == "3.14");
    CHECK(Versions::minimumOf("<4.0,>=3.10").str() == "3.10");
    CHECK(Versions::minimumOf("^3.11").str() == "3.11");
    CHECK(Versions::minimumOf("~=3.9").str() == "3.9");
    CHECK(Versions::minimumOf("3.14").str() == "3.14");
    CHECK(Versions::minimumOf(">=20.0.0").str() == "20.0");
    CHECK(!Versions::minimumOf("<4").known());
    CHECK(Versions::parse("Python 3.12.3").str() == "3.12");
    CHECK(Versions::parse("v22.23.5").str() == "22.23");
    CHECK((LangVersion{3, 12} < LangVersion{3, 14}));
    CHECK(Versions::pythonOfCommand("'/p/.venv/bin/python' -m compileall -q .") == "/p/.venv/bin/python");
    CHECK(Versions::pythonOfCommand("python3 -m compileall .") == "python3");
    CHECK(Versions::pythonOfCommand("tsc --noEmit").empty());
}

TEST_CASE("versions: required Python from the nearest pyproject / .python-version") {
    TempProject p;
    p.write(".python-version", "3.11\n");
    p.write("backend/pyproject.toml", "[project]\nname = \"b\"\nrequires-python = \">=3.99,<4.0\"\n");
    p.write("backend/app/deps.py", "x = 1\n");
    p.write("tools/x.py", "x = 1\n");
    CHECK(Versions::requiredPython(p.path(), "backend/app/deps.py").str() == "3.99");
    CHECK(Versions::requiredPython(p.path(), "tools/x.py").str() == "3.11");
}

TEST_CASE("classify: category strictly from the tool and the file type") {
    // a Python SyntaxError is never a JavaScript category
    const std::string py = BugCollector::classify("compileall", "app/deps.py", "SyntaxError: invalid syntax", matcher());
    CHECK(py == "syntax_error_python");
    CHECK(BugCollector::classify("node", "web/a.js", "SyntaxError: Unexpected token", matcher()) == "js_syntax_error");
    // mypy categories only from mypy
    CHECK(BugCollector::classify("mypy", "app/a.py", "Incompatible types in assignment [assignment]", matcher()) == "mypy_type_error");
    CHECK(BugCollector::classify("alembic", "app/a.py", "Incompatible types [attr-defined]", matcher()) != "mypy_type_error");
    // TypeScript categories for .ts from tsc, never for .py
    CHECK(BugCollector::classify("tsc", "web/a.ts", "error TS2339: Property 'x' does not exist", matcher()).rfind("ts_", 0) == 0);
    CHECK(BugCollector::classify("ruff", "a.py", "error TS2339 something", matcher()).rfind("ts_", 0) != 0);
    CHECK(!BugCollector::categoryFitsTool("pip_install_failed", "compileall"));
}

TEST_CASE("collect: dedupe, environment (dependency, language version), tool/config") {
    TempProject p;
    p.write("backend/pyproject.toml", "[project]\nname = \"b\"\nrequires-python = \">=3.99\"\n");
    p.write("backend/app/deps.py", "x = 1\n");
    p.write("backend/app/alembic/env.py", "import sqlmodel\n");
    p.write("web/src/a.ts", "let x: number = 'a';\n");

    std::vector<SetupStep> checks = {
        failedStep("python: compileall", "python3 -m compileall .", "deps.py SyntaxError"),
        failedStep("backend: compileall", "python3 -m compileall .", "deps.py SyntaxError"),
        failedStep("backend-sql: alembic", "alembic -c x upgrade head --sql", "ModuleNotFoundError"),
        failedStep("web: tsc", "tsc --noEmit", "a.ts(1,5): error TS2322"),
        failedStep("web: eslint", "eslint .", "Oops! Something went wrong! config not found", 2),
    };
    std::vector<CodeError> errors = {
        error("backend/app/deps.py", 36, "SyntaxError: multiple exception types must be parenthesized", "compileall", "python: compileall", "python"),
        error("backend/app/deps.py", 36, "SyntaxError: multiple exception types must be parenthesized", "compileall", "backend: compileall", "backend"),
        error("backend/app/alembic/env.py", 1, "ModuleNotFoundError: No module named 'sqlmodel'", "alembic", "backend-sql: alembic", "backend-sql"),
        error("web/src/a.ts", 1, "error TS2322: Type 'string' is not assignable to type 'number'.", "tsc", "web: tsc", "web"),
    };
    auto setupProblem = [](const CodeError& e) {
        return e.file.rfind("backend/", 0) == 0 ? std::string("backend: pip failed (exit code 1)") : std::string();
    };
    const Collected c = BugCollector::collect(p.path(), checks, errors, matcher(), setupProblem);

    REQUIRE(c.bugs.size() == 1);
    CHECK(c.bugs[0].file == "web/src/a.ts");
    CHECK(c.bugs[0].category.rfind("ts_", 0) == 0);
    CHECK(c.duplicates == 1);

    bool version = false, dependency = false, toolConfig = false;
    for (const auto& e : c.environment) {
        version = version || (e.kind == "language_version" && e.where == "backend/app/deps.py:36");
        dependency = dependency || (e.kind == "dependency" && e.where == "backend/app/alembic/env.py:1");
        toolConfig = toolConfig || (e.kind == "tool_config" && e.where == "web: eslint");
    }
    CHECK(version);
    CHECK(dependency);
    CHECK(toolConfig);

    bool eslintSkipped = false;
    for (const auto& s : c.checks) eslintSkipped = eslintSkipped || (s.name == "web: eslint" && s.status == "skipped");
    CHECK(eslintSkipped);
}

TEST_CASE("collect: a missing module of the project itself stays a bug") {
    TempProject p;
    p.write("backend/app/__init__.py", "");
    p.write("backend/app/main.py", "from app.modles import USERS\n");
    CHECK(BugCollector::isLocalModule(p.path(), "backend/app/main.py", "ModuleNotFoundError: No module named 'app.modles'"));
    CHECK(!BugCollector::isLocalModule(p.path(), "backend/app/main.py", "ModuleNotFoundError: No module named 'flask'"));
    CHECK(BugCollector::isLocalModule(p.path(), "web/a.ts", "error TS2307: Cannot find module './types'"));
    CHECK(!BugCollector::isLocalModule(p.path(), "web/a.ts", "error TS2307: Cannot find module 'react'"));

    p.write("backend/app/models.py", "USERS = []\n");
    p.write("backend/app/alembic/env.py", "from app.models import USERS\n");
    CHECK(BugCollector::moduleOrigin(p.path(), "backend/app/alembic/env.py", "ModuleNotFoundError: No module named 'app'")
          == BugCollector::ModuleOrigin::LocalPresent);   // exists, just not on the search path
    CHECK(BugCollector::moduleOrigin(p.path(), "backend/app/main.py", "No module named 'app.modles'")
          == BugCollector::ModuleOrigin::LocalMissing);   // typo
    CHECK(BugCollector::moduleOrigin(p.path(), "backend/app/main.py", "No module named 'sqlmodel'")
          == BugCollector::ModuleOrigin::External);

    std::vector<SetupStep> checks = {failedStep("backend: pytest", "pytest", "ImportError")};
    std::vector<CodeError> errors = {error("backend/app/main.py", 1, "ModuleNotFoundError: No module named 'app.modles'",
                                           "pytest", "backend: pytest", "backend")};
    const Collected c = BugCollector::collect(p.path(), checks, errors, matcher(),
                                              [](const CodeError&) { return std::string("backend: pip failed"); });
    CHECK(c.bugs.size() == 1);
}

TEST_CASE("ai review: priorities and file selection") {
    CHECK(AiReview::priorityOf("backend/app/api/routes/items.py") == 1);
    CHECK(AiReview::priorityOf("backend/app/models.py") == 1);
    CHECK(AiReview::priorityOf("frontend/src/components/Item.tsx") == 2);
    CHECK(AiReview::priorityOf("frontend/vite.config.ts") == 3);
    CHECK(AiReview::priorityOf("backend/tests/test_items.py") == 4);
    CHECK(AiReview::priorityOf("migrations/versions/abc123_init.py") == 0);
    CHECK(AiReview::priorityOf("app/migrations/0001_initial.py") == 0);
    CHECK(AiReview::priorityOf("README.md") == 0);
    CHECK(AiReview::priorityOf("package-lock.json") == 0);

    TempProject p;
    const std::string body = "def f(x):\n    return x + 1\n\n\ndef g(y):\n    return y * 2\n";
    p.write("backend/app/api/items.py", body);
    p.write("backend/app/main.py", body);
    p.write("frontend/src/App.tsx", "export function App() { return null; }\n// padding padding padding\n");
    p.write("frontend/node_modules/lib/index.js", body);
    p.write("frontend/dist/app.min.js", body);
    p.write("frontend/src/client/sdk.gen.ts", "// This file is auto-generated by @hey-api/openapi-ts\nexport const a = 1;\n");
    p.write("backend/tests/test_items.py", body);
    p.write("migrations/versions/abc_init.py", body);

    const AiReview::Selection sel = AiReview::select(p.path(), 2);
    REQUIRE(sel.files.size() == 2);
    CHECK(sel.files[0] == "backend/app/api/items.py");     // backend logic first
    CHECK(sel.candidates == 3);                              // items.py, main.py, App.tsx
    CHECK(sel.tests == std::vector<std::string>{"backend/tests/test_items.py"});

    const auto batches = AiReview::batches(p.path(), AiReview::select(p.path(), 40), 30000);
    REQUIRE(batches.size() == 1);
    CHECK(batches[0].context == std::vector<std::string>{"backend/tests/test_items.py"});
    const std::string request = AiReview::requestText(p.path(), batches[0], "find bugs", 10);
    CHECK(request.find("===== REVIEW: backend/app/api/items.py =====\n1| def f(x):") != std::string::npos);
    CHECK(request.find("===== CONTEXT: backend/tests/test_items.py") != std::string::npos);
    CHECK(request.find("node_modules") == std::string::npos);
}

TEST_CASE("ai review: findings are validated against the batch") {
    TempProject p;
    p.write("app/a.py", "a = 1\nb = 2\nc = 3\n");
    p.write("tests/test_a.py", "x = 1\n");
    AiReview::Batch batch;
    batch.files = {"app/a.py"};
    batch.context = {"tests/test_a.py"};
    const std::string answer = R"(Here you go:
```json
{"bugs": [
  {"file": "app/a.py", "line": 2, "severity": "high", "category": "Off By One", "description": "b is wrong", "proposed_fix": "--- a\n+++ b"},
  {"file": "./app/a.py", "line": "3", "severity": "low", "category": "x", "description": "c too"},
  {"file": "app/a.py", "line": 99, "description": "line does not exist"},
  {"file": "tests/test_a.py", "line": 1, "description": "context file"},
  {"file": "other.py", "line": 1, "description": "unknown file"}
]}
```)";
    const auto bugs = AiReview::parseFindings(answer, batch, p.path(), 10);
    REQUIRE(bugs.size() == 2);
    CHECK(bugs[0].line == 2);
    CHECK(bugs[0].category == "off_by_one");
    CHECK(bugs[0].source == "ai_review");
    CHECK(bugs[1].line == 3);
    CHECK(AiReview::parseFindings("no json at all", batch, p.path(), 10).empty());
    CHECK(AiReview::parseFindings(answer, batch, p.path(), 1).size() == 1);
}

TEST_CASE("mini verification of a changed file") {
    TempProject p;
    p.write("ok.py", "def f():\n    return 1\n");
    p.write("broken.py", "def f(:\n    return 1\n");
    p.write("data.sql", "SELECT 1;\n");
    const MiniCheck ok = WebPipeline::miniVerify(p.path(), "ok.py");
    CHECK(ok.ran);
    CHECK(ok.ok);
    const MiniCheck broken = WebPipeline::miniVerify(p.path(), "broken.py");
    CHECK(broken.ran);
    CHECK(!broken.ok);
    CHECK(!WebPipeline::miniVerify(p.path(), "data.sql").ran);   // the Verifier decides
    CHECK(!fs::exists(fs::path(p.path()) / "__pycache__"));    // byte code stays out of the project

    // the project's virtualenv is used when it has the required version
    TempProject withVenv;
    withVenv.write("pyproject.toml", "[project]\nrequires-python = \">=3.99\"\n");
    withVenv.write("a.py", "x = 1\n");
    withVenv.write(".venv/bin/python", "#!/bin/sh\nif [ \"$1\" = --version ]; then echo 'Python 3.99.0'; exit 0; fi\nexit 0\n");
    fs::permissions(fs::path(withVenv.path()) / ".venv/bin/python", fs::perms::owner_all);
    const MiniCheck venv = WebPipeline::miniVerify(withVenv.path(), "a.py");
    CHECK(venv.ran);
    CHECK(venv.ok);
    CHECK(venv.name.find("3.99") != std::string::npos);

    TempProject newer;
    newer.write("pyproject.toml", "[project]\nrequires-python = \">=3.99\"\n");
    newer.write("a.py", "x = 1\n");
    const MiniCheck skipped = WebPipeline::miniVerify(newer.path(), "a.py");
    CHECK(!skipped.ran);
    CHECK(skipped.name.find("übersprungen") != std::string::npos);
}

TEST_CASE("report: partial report after a failure has Markdown and JSON") {
    TempProject p;
    const RunLimits saved = runLimits();
    runLimits().reportFormats = "md,json";
    const std::string jsonOut = (fs::path(p.path()) / "out" / "run.json").string();
    RunReport& r = RunReport::instance();
    r.begin(p.path(), "find bugs", jsonOut, nullptr);
    r.setPipeline("fullstack");
    r.phaseStart("1 Setup");
    r.setSetup({failedStep("backend: pip", "pip install -e .", "ERROR: Package requires a different Python: 3.12.3 not in '>=3.14'")});
    Bug b;
    b.id = 1; b.source = "ai_review"; b.file = "a.py"; b.line = 3; b.category = "logic_error"; b.status = "fixed";
    b.message = "Ä═ multi-byte ╔"; b.diff = "--- a\n+++ b\n";
    r.setBugs({b});
    r.fail("Erzwungener Fehler", "failed");
    const auto files = r.write();
    runLimits() = saved;

    REQUIRE(files.size() == 2);
    const auto j = nlohmann::json::parse(readAll(jsonOut));
    CHECK(j["status"] == "failed");
    CHECK(j["setup"][0]["status"] == "skipped");
    CHECK(j["summary"]["fixed"] == 1);
    const std::string md = readAll(fs::path(p.path()) / "out" / "run.md");
    CHECK(md.find("Teil-Report") != std::string::npos);
    CHECK(md.find("backend: pip") != std::string::npos);
    CHECK(md.find("```diff") != std::string::npos);
    CHECK(utf8_valid(md));
}

TEST_CASE("fix guard: incomplete answers never replace the file") {
    std::string original;
    for (int i = 1; i <= 100; ++i) original += "def f" + std::to_string(i) + "():\n    return " + std::to_string(i) + "\n";
    // the real redash case: only the changed function came back
    const std::string snippet = "    def fork(self, org, user, new_name=None):\n        # some code around here still\n        return 1\n";
    CHECK(!WebPipeline::rejectFix(original, snippet).empty());

    std::string placeholder = original;
    placeholder.replace(placeholder.find("def f50"), 0, "# ... rest of the code unchanged ...\n");
    CHECK(WebPipeline::rejectFix(original, placeholder).find("Platzhalter") != std::string::npos);
    CHECK(!WebPipeline::rejectFix(original, original + "// existing code\n").empty());
    CHECK(!WebPipeline::rejectFix(original, original + "x = '...[truncated]...'\n").empty());

    // a normal fix: one line changed, a few lines added or removed
    std::string fixed = original;
    fixed.replace(fixed.find("return 7\n"), 9, "return 7 if x else 0\n");
    CHECK(WebPipeline::rejectFix(original, fixed).empty());
    CHECK(WebPipeline::rejectFix(original, original.substr(0, original.size() - 40)).empty());   // a few lines less
    CHECK(WebPipeline::rejectFix("a = 1\n# ... see docs\n", "a = 2\n# ... see docs\n").empty());  // placeholder-like line that was there before
}

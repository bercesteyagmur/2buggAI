#ifndef INC_2BUGGAI_BUGCOLLECTOR_H
#define INC_2BUGGAI_BUGCOLLECTOR_H

#include <functional>
#include <string>
#include <vector>

#include "ErrorMatcher.h"
#include "WebPipeline.h"   // CodeError, SetupStep

// One bug for the fix loop: from a check (tool output with file + line) or from the
// AI review of the source code.
struct Bug {
    int id = 0;
    std::string source;        // "check" | "ai_review"
    std::string tool;          // "compileall", "tsc", "mypy", ... / "ai_review"
    std::string component;
    std::string step;          // check step that reported it
    std::string file;          // project-relative
    int line = 0;
    std::string category;      // checklist category (strictly from the tool and the file type)
    std::string severity = "error";
    std::string message;       // tool message / AI description
    std::string proposedFix;   // AI review: proposed unified diff (a hint for the Debugger)

    // result of the fix loop
    std::string status = "open";   // fixed | rejected_by_reviewer | not_verified | not_fixed | open
    std::string statusReason;
    int iterations = 0;
    std::string diff;              // diff of the applied fix
    std::string verification;      // how the fix was verified ("python3 -m py_compile", "Verifier", ...)
};

// Something that is not a bug of the project's code and does not go into the fix loop.
struct EnvIssue {
    std::string kind;      // setup | dependency | language_version | tool_config
    std::string where;     // step name or file:line
    std::string tool;
    std::string message;
    std::string reason;
};

// Result of one check step for the report.
struct CheckStatus {
    std::string name;
    std::string status;    // ok | errors | skipped
    std::string reason;    // skipped: why
    int errors = 0;        // located errors (file + line)
    double seconds = 0;
};

struct Collected {
    std::vector<Bug> bugs;
    std::vector<EnvIssue> environment;
    std::vector<CheckStatus> checks;
    int duplicates = 0;    // same file + line reported more than once
};

class BugCollector {
public:
    // Reason why the dependencies of the code an error belongs to are missing (the setup of
    // its component failed), empty if they are installed.
    using SetupProblem = std::function<std::string(const CodeError&)>;

    // Turns the check results into bugs and environment issues:
    //  - errors with file + line become bugs (deduplicated by file + line, errors before warnings)
    //  - missing modules of a component whose setup failed -> "dependency"
    //  - syntax errors from a language version older than the project asks for -> "language_version"
    //  - failed checks without a located error -> "tool_config"
    static Collected collect(const std::string& projectRoot,
                             const std::vector<SetupStep>& checks,
                             const std::vector<CodeError>& errors,
                             ErrorMatcher& matcher,
                             const SetupProblem& setupProblem);

    // Category of an error, strictly from the tool that reported it and the file type:
    // only checklist categories of the file's language (or "general") whose tool fits.
    static std::string classify(const std::string& tool, const std::string& file,
                                const std::string& message, ErrorMatcher& matcher);

    // Checklist category allowed for an error of `tool` (mypy_* only from mypy, ts_* only
    // from tsc, sql_* only from the SQL checks, ...).
    static bool categoryFitsTool(const std::string& category, const std::string& tool);

    static bool isMissingDependency(const std::string& message);

    // Where the module of a "missing module" error lives:
    //  External      not in the project (a package that is not installed)
    //  LocalMissing  the top package is in the project, the module is not ("app.modles"): a typo, a bug
    //  LocalPresent  the module is in the project but the tool could not import it (search path /
    //                working directory of the tool): not a bug of the code
    enum class ModuleOrigin { External, LocalMissing, LocalPresent };
    static ModuleOrigin moduleOrigin(const std::string& projectRoot, const std::string& file, const std::string& message);

    // moduleOrigin != External
    static bool isLocalModule(const std::string& projectRoot, const std::string& file, const std::string& message);
    static bool isSyntaxError(const std::string& tool, const std::string& message);

    // Why a syntax error in `file` comes from an older local language version than the
    // project asks for (empty: it does not). interpreter: the Python that reported it.
    static std::string languageVersionProblem(const std::string& projectRoot, const std::string& file,
                                              const std::string& interpreter);

    // Tool of a step: "backend: compileall" -> "compileall", "typescript: type check" -> "tsc".
    static std::string toolOfStep(const std::string& step);
};

#endif //INC_2BUGGAI_BUGCOLLECTOR_H

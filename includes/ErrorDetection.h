#pragma once
#include <set>
#include <string>
#include <vector>

#include "ChecklistReader.h"

// Turns build / program output into the errors the fix loop works on.
//
//  - checklist categories (detect_from_output), as before
//  - a fallback when the build failed or the program crashed but no category matched, so an
//    unknown failure is never reported as "no errors"
//  - environment problems (detection type "environment": database not reachable, port in use,
//    unknown host, missing command, ...). They are not code bugs: errors that only show up in
//    the same part of the output (build or run) are marked as caused by the environment, and the
//    fix loop does not try to fix them in code.
namespace ErrorDetection {

inline const char* const kUnrecognizedBuild   = "unrecognized_build_failure";
inline const char* const kUnrecognizedRuntime = "unrecognized_runtime_failure";
inline const char* const kQualityGate         = "quality_gate_failure";

struct Result {
    std::vector<std::string> errors;            // sorted easy -> hard, catch-alls last
    std::vector<std::string> environment;       // environment problems found (category names)
    std::set<std::string> environmentCaused;    // errors that only appear next to such a problem
};

// buildOutput: compiler / build tool output; buildFailed: the build did not produce a program.
// runOutput:   program, debugger and Valgrind output; runFailed: the program crashed, exited
//              with an error code or its tests failed (a timeout is not a failure).
Result detect(const std::vector<ErrorCategory>& checklist, const std::string& language,
              const std::string& buildOutput, bool buildFailed,
              const std::string& runOutput, bool runFailed);

// Environment problems found in the output (names of "environment" categories).
std::vector<std::string> environmentProblems(const std::vector<ErrorCategory>& checklist,
                                             const std::string& output, const std::string& language);

// One line for the user: what is wrong with the environment and what to do.
// output (optional): the build/run output, used to name the busy port.
std::string environmentHint(const std::string& name, const std::string& output = "");

// Quality gate: the build failed only in quality tasks (spotbugs*, checkstyle*, pmd*, spotlessCheck, sonar*,
// jacoco*Verification, detekt, ktlint; Maven: the same plugins' goals). Returns the failed tasks (Gradle task
// path / Maven goal), or {} when anything else failed too or the build output names no failed task.
std::vector<std::string> qualityTasks(const std::string& buildOutput);

// The build compiled and only test tasks failed (:test, integrationTest, surefire/failsafe) and the output reports
// env_tests_need_docker (Testcontainers without Docker): "compiled, tests need Docker".
bool testsOnlyNeedDocker(const std::string& buildOutput, const std::vector<std::string>& environment);

// Maven property that skips a quality goal (e.g. "spotbugs.skip"); "" for an unknown plugin.
std::string mavenSkipProperty(const std::string& goal);

// Report location the build output names for the quality task, else the tool's default folder under root ("" if none).
std::string qualityReport(const std::string& buildOutput, const std::string& root, const std::string& task);

// Build / configuration files (build.gradle(.kts), settings.gradle(.kts), pom.xml, gradle.properties, docker-compose*,
// Dockerfile*, package.json, package-lock.json, tsconfig*.json, angular.json, vite/webpack config,
// application*.properties/yml) may only be changed when the error output points at exactly that file (name with line number).
// Exception: pom.xml / build.gradle(.kts) for missing_main_manifest, class_not_found, jdbc_driver_missing (errorName).
// Every other file: true.
bool buildFileFixAllowed(const std::string& filePath, const std::string& errorOutput, const std::string& errorName = "");

} // namespace ErrorDetection

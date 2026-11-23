#include "minitest.h"
#include "test_support.h"

#include "ChecklistReader.h"
#include "ErrorDetection.h"
#include "ProcessRunner.h"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <unistd.h>

using support::contains;
namespace fs = std::filesystem;

namespace {
// Against the real errorchecklist.txt of the repository (cwd = repo root).
ErrorDetection::Result detect(const std::string& language, const std::string& build, bool buildFailed,
                              const std::string& run, bool runFailed) {
    ChecklistReader reader;
    return ErrorDetection::detect(reader.load(), language, build, buildFailed, run, runFailed);
}

const std::string kMavenOk =
    "[INFO] Tests run: 33, Failures: 0, Errors: 0, Skipped: 0\n[INFO] BUILD SUCCESS\n";

// Mediaplatfrom started without its database (real output, shortened)
const std::string kNoDatabase =
    "Exception in thread \"main\" database.DataAccessException: Datenbankverbindungsaufbau nicht erfolgreich\n"
    "\tat database.DatabaseManager.getConnection(DatabaseManager.java:18)\n"
    "\tat database.UnitOfWork.<init>(UnitOfWork.java:11)\n"
    "Caused by: org.postgresql.util.PSQLException: Connection to localhost:5432 refused. Check that the "
    "hostname and port are correct and that the postmaster is accepting TCP/IP connections.\n"
    "Caused by: java.net.ConnectException: Connection refused\n";
} // namespace

TEST_CASE("error detection: JDK too new for Gradle is an environment problem, javac alone is not") {
    const std::string gradle = "FAILURE: Build failed with an exception.\n* What went wrong:\n"
        "Unsupported class file major version 69\nCaused by: org.codehaus.groovy.control.MultipleCompilationErrorsException\n";
    const auto r = detect("java", gradle, true, "", false);
    CHECK(contains(r.environment, "env_jdk_incompatible"));
    CHECK(r.environmentCaused.size() == r.errors.size());
    CHECK(ErrorDetection::environmentHint("env_jdk_incompatible").find("JAVA_HOME") != std::string::npos);
    CHECK(!contains(detect("java", "error: invalid source release: 21\n", true, "", false).environment, "env_jdk_incompatible"));
}

TEST_CASE("detection: ordinary output of a working program raises nothing") {
    const std::string out =
        "Server started on port 8080\n"
        "{\"id\": 1, \"deletedAt\": null, \"nullable\": true}\n"
        "connection timeout=30s, retry permissions checked\n"
        "Ran 5 tests in 0.012s\n\nOK\n";
    for (const char* lang : {"java", "python", "cpp", "c"}) {
        const auto r = detect(lang, kMavenOk, false, out, false);
        CHECK(r.errors.empty());
        CHECK(r.environment.empty());
    }
}

TEST_CASE("detection: specific null messages are still recognised") {
    CHECK(contains(detect("javascript", "", false,
                          "TypeError: Cannot read properties of null (reading 'id')", true).errors, "null_reference"));
    CHECK(contains(detect("python", "", false,
                          "AttributeError: 'NoneType' object has no attribute 'name'", true).errors, "null_reference"));
}

TEST_CASE("detection: unknown crash and unknown build failure are not 'no errors'") {
    const auto crash = detect("cpp", "", false, "boom: the widget exploded\n", true);
    CHECK(crash.errors == std::vector<std::string>{ErrorDetection::kUnrecognizedRuntime});

    const auto build = detect("cpp", "ld: something odd happened\ncollect2: ld returned 1 exit status\n", true, "", false);
    CHECK(build.errors == std::vector<std::string>{ErrorDetection::kUnrecognizedBuild});

    // a recognised error needs no fallback
    const auto known = detect("java", kMavenOk, false,
        "Exception in thread \"main\" java.lang.NullPointerException\n\tat Main.main(Main.java:3)\n", true);
    CHECK(contains(known.errors, "null_pointer_exception"));
    CHECK(!contains(known.errors, ErrorDetection::kUnrecognizedRuntime));

    // a server stopped by the time limit did not fail
    CHECK(detect("java", kMavenOk, false, "Server started\n", false).errors.empty());
}

TEST_CASE("detection: database down is an environment problem, not a code bug") {
    const auto r = detect("java", kMavenOk, false, kNoDatabase, true);
    CHECK(contains(r.environment, "env_service_unreachable"));
    CHECK(contains(r.errors, "uncaught_exception_main"));
    CHECK(r.environmentCaused.count("uncaught_exception_main") == 1);
    CHECK(r.environmentCaused.size() == r.errors.size());
    CHECK(!ErrorDetection::environmentHint("env_service_unreachable").empty());
}

TEST_CASE("detection: busy port and stopped Docker are environment problems with a hint") {
    // swendoc: docker compose started "app" on 8080, then the local Spring Boot JAR failed
    const auto r = detect("java", kMavenOk, false,
        "***************************\nAPPLICATION FAILED TO START\n***************************\n\n"
        "Description:\n\nWeb server failed to start. Port 8080 was already in use.\n", true);
    CHECK(contains(r.environment, "env_port_in_use"));
    CHECK(r.environmentCaused.size() == r.errors.size());
    const std::string hint = ErrorDetection::environmentHint("env_port_in_use", "Port 8080 was already in use.");
    CHECK(hint.find("Port 8080") != std::string::npos);
    CHECK(hint.find("docker ps") != std::string::npos && hint.find("ss -ltnp") != std::string::npos);
    CHECK(ErrorDetection::environmentHint("env_port_in_use",
        "Error: listen EADDRINUSE: address already in use :::3000").find("Port 3000") != std::string::npos);
    CHECK(ErrorDetection::environmentHint("env_port_in_use",
        "Bind for 0.0.0.0:5432 failed: port is already allocated").find("Port 5432") != std::string::npos);
    CHECK(ErrorDetection::environmentHint("env_port_in_use",
        "12:34:56 OSError: [Errno 98] Address already in use").find("Der Port") == 0);

    const auto d = detect("java", "Cannot connect to the Docker daemon at unix:///var/run/docker.sock. "
                                  "Is the docker daemon running?\n", true, "", false);
    CHECK(contains(d.environment, "env_docker_not_running"));
    CHECK(ErrorDetection::environmentHint("env_docker_not_running").find("Docker Desktop") != std::string::npos);
}

TEST_CASE("detection: failed docker compose up lines make run errors follow-up errors") {
    // main.cpp appends these lines from a failed "infra ...: docker compose up" setup step
    const std::string setup =
        "[setup infra .: docker compose up] Cannot connect to the Docker daemon at unix:///var/run/docker.sock. "
        "Is the docker daemon running?\n"
        "[setup infra .: docker compose up] Error response from daemon: driver failed programming external "
        "connectivity: Bind for 0.0.0.0:5432 failed: port is already allocated\n";
    const auto r = detect("java", kMavenOk, false, kNoDatabase + setup, true);
    CHECK(contains(r.environment, "env_docker_not_running"));
    CHECK(contains(r.environment, "env_port_in_use"));
    CHECK(contains(r.environment, "env_service_unreachable"));
    CHECK(r.environmentCaused.size() == r.errors.size());
    CHECK(ErrorDetection::environmentHint("env_port_in_use", setup).find("Port 5432") != std::string::npos);

    // the setup lines alone do not add code error categories
    const auto only = detect("java", kMavenOk, false, setup, false);
    CHECK(only.errors.empty());
}

TEST_CASE("detection: code errors next to an environment problem are still fixed") {
    // compile error in the build, database error in the (older) run output
    const auto r = detect("java", "Main.java:3: error: ';' expected\n", true, kNoDatabase, true);
    CHECK(contains(r.errors, "missing_semicolon_java"));
    CHECK(r.environmentCaused.count("missing_semicolon_java") == 0);
    CHECK(r.environmentCaused.count("uncaught_exception_main") == 1);

    // a network failure while Maven downloads dependencies is an environment problem as well
    const auto offline = detect("java",
        "[ERROR] Failed to execute goal: Could not transfer artifact org.postgresql:postgresql:pom:42.7.7: "
        "java.net.UnknownHostException: repo.maven.apache.org\n", true, "", false);
    CHECK(contains(offline.environment, "env_unknown_host"));
    CHECK(!offline.errors.empty());
    CHECK(offline.environmentCaused.size() == offline.errors.size());
}

TEST_CASE("detection: only a failed quality task is quality_gate_failure; build files need a pointer in the error") {
    const std::string spot = "> Task :compileJava\n> Task :spotbugsMain FAILED\n* What went wrong:\n"
        "Execution failed for task ':spotbugsMain'.\n> A failure occurred while executing SpotBugsRunner (NullPointerException)\n";
    const auto r = detect("java", spot, true, "", false);
    CHECK(r.errors.size() == 1 && r.errors[0] == ErrorDetection::kQualityGate);
    CHECK(ErrorDetection::qualityTasks(spot) == std::vector<std::string>{":spotbugsMain"});
    CHECK(ErrorDetection::qualityTasks("Execution failed for task ':compileJava'.\nExecution failed for task ':checkstyleMain'.").empty());
    CHECK(ErrorDetection::qualityTasks("Execution failed for task ':jacocoTestReport'.").empty());
    CHECK(ErrorDetection::qualityTasks("Execution failed for task ':jacocoTestCoverageVerification'.").size() == 1);
    const std::string mvn = "[ERROR] Failed to execute goal com.github.spotbugs:spotbugs-maven-plugin:4.8.3:check (default) on project x";
    CHECK(ErrorDetection::qualityTasks(mvn).size() == 1);
    CHECK(ErrorDetection::mavenSkipProperty(ErrorDetection::qualityTasks(mvn)[0]) == "spotbugs.skip");
    CHECK(ErrorDetection::qualityTasks("[ERROR] Failed to execute goal org.apache.maven.plugins:maven-compiler-plugin:3.11:compile").empty());

    CHECK(ErrorDetection::buildFileFixAllowed("/p/src/Main.kt", "anything"));
    CHECK(!ErrorDetection::buildFileFixAllowed("/p/build.gradle", "Task :spotbugsMain FAILED"));
    CHECK(!ErrorDetection::buildFileFixAllowed("/p/build.gradle", "Build file '/p/build.gradle.kts' line: 3"));
    CHECK(ErrorDetection::buildFileFixAllowed("/p/build.gradle", "Build file '/p/build.gradle' line: 12\n* What went wrong"));
    CHECK(ErrorDetection::buildFileFixAllowed("/p/pom.xml", "[ERROR] /p/pom.xml @ line 5, column 3"));
    CHECK(ErrorDetection::buildFileFixAllowed("/p/Dockerfile", "failed to solve: Dockerfile:7"));
    CHECK(!ErrorDetection::buildFileFixAllowed("/p/package.json", "Error: Cannot find module"));
    CHECK(!ErrorDetection::buildFileFixAllowed("/p/tsconfig.app.json", "error TS2307"));
    CHECK(!ErrorDetection::buildFileFixAllowed("/p/src/main/resources/application-dev.yml", "Connection refused"));
    CHECK(ErrorDetection::buildFileFixAllowed("/p/package.json", "npm error package.json:12"));
    CHECK(ErrorDetection::buildFileFixAllowed("/p/pom.xml", "no main manifest attribute", "missing_main_manifest"));
    CHECK(ErrorDetection::buildFileFixAllowed("/p/build.gradle", "NoClassDefFoundError", "class_not_found"));
    CHECK(!ErrorDetection::buildFileFixAllowed("/p/package.json", "NoClassDefFoundError", "class_not_found"));
    CHECK(!ErrorDetection::buildFileFixAllowed("/p/pom.xml", "NullPointerException", "null_pointer_exception"));
    CHECK(!ErrorDetection::buildFileFixAllowed("/p/package.json", "Error: Cannot find module"));
    CHECK(!ErrorDetection::buildFileFixAllowed("/p/tsconfig.app.json", "error TS2307"));
    CHECK(!ErrorDetection::buildFileFixAllowed("/p/src/main/resources/application-dev.yml", "Connection refused"));
    CHECK(ErrorDetection::buildFileFixAllowed("/p/package.json", "npm error package.json:12"));
    CHECK(ErrorDetection::buildFileFixAllowed("/p/pom.xml", "no main manifest attribute", "missing_main_manifest"));
    CHECK(ErrorDetection::buildFileFixAllowed("/p/build.gradle", "NoClassDefFoundError", "class_not_found"));
    CHECK(!ErrorDetection::buildFileFixAllowed("/p/package.json", "NoClassDefFoundError", "class_not_found"));
    CHECK(!ErrorDetection::buildFileFixAllowed("/p/pom.xml", "NullPointerException", "null_pointer_exception"));
}

TEST_CASE("detection: Testcontainers tests without Docker are an environment problem, the build still compiled") {
    const std::string out = "> Task :compileJava\n> Task :test FAILED\nAppTests > initializationError FAILED\n"
        "    java.lang.IllegalStateException: Could not find a valid Docker environment.\n"
        "Execution failed for task ':test'.\n> There were failing tests.\n";
    const auto r = detect("java", out, true, "", false);
    CHECK(contains(r.environment, "env_tests_need_docker"));
    CHECK(r.environmentCaused.size() == r.errors.size());
    CHECK(ErrorDetection::testsOnlyNeedDocker(out, r.environment));
    CHECK(!ErrorDetection::testsOnlyNeedDocker(out + "Execution failed for task ':compileJava'.\n", r.environment));
    // initializationError without Docker is an ordinary test error
    CHECK(!contains(detect("java", "AppTests > initializationError FAILED\n", true, "", false).environment, "env_tests_need_docker"));
}

TEST_CASE("detection: a successful unittest run is no test failure") {
    CHECK(!containsTestFailure("....\n----------------------------------------------------------------------\nRan 4 tests in 0.001s\n\nOK\n"));
    CHECK(!containsTestFailure("Ran into a problem? No."));
    CHECK(containsTestFailure("Ran 4 tests in 0.001s\n\nFAILED (failures=1)\n"));
    CHECK(containsTestFailure("FAILED (errors=2)"));
}

TEST_CASE("checklist: categories learned from the analysis only get safe keywords") {
    const fs::path dir = fs::temp_directory_path() / ("buggy_checklist_" + std::to_string(getpid()));
    fs::create_directories(dir);
    const fs::path before = fs::current_path();
    fs::current_path(dir);
    { std::ofstream("errorchecklist.txt") << "# test\n"; }

    ChecklistReader reader;
    CHECK(reader.appendIfNew("sql_syntax_error", "java", {}));
    CHECK(reader.appendIfNew("timeout", "general", {}));
    CHECK(reader.appendIfNew("race condition", "general", {}));
    std::stringstream text;
    text << std::ifstream("errorchecklist.txt").rdbuf();
    const auto loaded = reader.load();

    fs::current_path(before);
    fs::remove_all(dir);

    CHECK(text.str().find("java | sql_syntax_error | detect_from_output | sql_syntax_error") != std::string::npos);
    CHECK(text.str().find("general | timeout | ai_presume | -") != std::string::npos);
    CHECK(text.str().find("general | race condition | ai_presume | -") != std::string::npos);
    CHECK(loaded.size() == 3);
}

TEST_CASE("detection: UnsupportedClassVersionError is env_jdk_incompatible even without Gradle in the output") {
    const std::string run = "Exception in thread \"main\" java.lang.UnsupportedClassVersionError: demo/Main has been compiled by a "
        "more recent version of the Java Runtime (class file version 65.0), this version of the Java Runtime only recognizes "
        "class file versions up to 61.0\n";
    const auto checklist = ChecklistReader().load();
    CHECK(contains(ErrorDetection::environmentProblems(checklist, run, "java"), "env_jdk_incompatible"));
    CHECK(contains(ErrorDetection::environmentProblems(checklist, "java.lang.UnsupportedClassVersionError: x", "java"), "env_jdk_incompatible"));
    // "invalid source release" alone (no build tool crashed) stays an ordinary compiler message
    CHECK(!contains(ErrorDetection::environmentProblems(checklist, "error: invalid source release: 21", "java"), "env_jdk_incompatible"));
    const auto r = ErrorDetection::detect(checklist, "java", "", false, run, true);
    CHECK(r.environmentCaused.count("uncaught_exception_main") == 1);
    CHECK(!ErrorDetection::environmentHint("env_jdk_incompatible").empty());
}

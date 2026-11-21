#include "minitest.h"
#include "test_support.h"

#include "ChecklistReader.h"
#include "ErrorCollector.h"
#include "ErrorDetection.h"
#include "ErrorMatcher.h"
#include "WebPipeline.h"

using support::contains;
using support::toolOutput;

namespace {
// Matches against the real errorchecklist.txt of the repository (cwd = repo root).
std::vector<std::string> match(const std::string& output, const std::string& language) {
    ChecklistReader reader;
    ErrorMatcher matcher(reader.load());
    return matcher.match(output, language);
}
}

TEST_CASE("checklist: Python import error and failing test from pytest output") {
    const auto errors = match(toolOutput("pytest_short.txt"), "python");
    CHECK(contains(errors, "import_error"));
    CHECK(contains(errors, "assertion_error"));
    CHECK(contains(errors, "pytest_collection_error"));
}

TEST_CASE("checklist: TypeScript errors") {
    const auto errors = match(toolOutput("tsc.txt"), "typescript");
    CHECK(contains(errors, "ts_property_missing"));     // TS2339
    CHECK(contains(errors, "ts_type_mismatch"));        // TS2345

    CHECK(contains(match("a.ts(1,1): error TS2353: Object literal may only specify known properties", "typescript"),
                   "ts_unknown_property"));
    CHECK(contains(match("a.ts(1,1): error TS2739: Type '{}' is missing the following properties from type 'User': id", "typescript"),
                   "ts_missing_properties"));
    CHECK(contains(match("a.ts(1,1): error TS7006: Parameter 'x' implicitly has an 'any' type.", "typescript"),
                   "ts_implicit_any"));
}

TEST_CASE("checklist: failing migrations and schema / ORM mismatches") {
    const auto dryRun = match(toolOutput("sql_dry_run.txt"), "sql");
    CHECK(contains(dryRun, "sql_migration_failed"));
    CHECK(contains(dryRun, "syntax_error"));             // existing general entry still applies

    CHECK(contains(match("db/003.sql:1: error: table users already exists", "sql"), "sql_object_exists"));
    CHECK(contains(match("db/003.sql:4: error: foreign key mismatch - \"orders\" referencing \"users\"", "sql"),
                   "sql_foreign_key_error"));
    CHECK(contains(match("sqlalchemy.exc.OperationalError: (sqlite3.OperationalError) table users has no column named full_name", "sql"),
                   "orm_schema_mismatch"));
    CHECK(contains(match("db/003.sql:2: error: no such column: fullname", "sql"), "sql_column_not_found"));
}

TEST_CASE("checklist: missing environment variables and API contract errors") {
    CHECK(contains(match("RuntimeError: environment variable DATABASE_URL is required", "python"), "missing_env_var"));
    CHECK(contains(match("    return os.environ[\"SECRET_KEY\"]\nKeyError: 'SECRET_KEY'", "python"), "missing_env_var"));
    CHECK(contains(match("fastapi.exceptions.ResponseValidationError: 1 validation errors: Field required", "python"),
                   "api_contract_mismatch"));
    CHECK(contains(match("POST /api/users -> 422 Unprocessable Entity", "typescript"), "api_contract_mismatch"));
}

TEST_CASE("checklist: Python lint findings and JS test / eslint failures") {
    CHECK(contains(match(toolOutput("flake8.txt"), "python"), "undefined_name_python"));
    CHECK(contains(match(toolOutput("mypy.txt"), "python"), "mypy_type_error"));
    CHECK(contains(match("ImportError: cannot import name 'db' from partially initialized module 'app' (most likely due to a circular import)", "python"),
                   "python_circular_import"));
    CHECK(contains(match(toolOutput("vitest.txt"), "javascript"), "js_test_failed"));
    CHECK(contains(match(toolOutput("jest.txt"), "javascript"), "js_test_failed"));
    CHECK(contains(match(toolOutput("eslint_stylish.txt"), "javascript"), "eslint_error"));
}

TEST_CASE("checklist: environment problems are recognised and never sent to the model") {
    CHECK(contains(match("ERROR: No matching distribution found for flask==99", "python"), "pip_install_failed"));
    CHECK(contains(match("npm error code E404", "javascript"), "npm_install_failed"));
    CHECK(contains(match("command timed out after 300 seconds", "python"), "command_timeout"));

    CHECK(WebPipeline::isEnvironmentError("pip_install_failed"));
    CHECK(WebPipeline::isEnvironmentError("npm_install_failed"));
    CHECK(WebPipeline::isEnvironmentError("command_timeout"));
    CHECK(WebPipeline::isEnvironmentError("db_connection_failed"));      // existing entry unchanged
    CHECK(!WebPipeline::isEnvironmentError("import_error"));
}

TEST_CASE("checklist: new entries do not fire for other languages") {
    CHECK(!contains(match(toolOutput("pytest_short.txt"), "typescript"), "pytest_collection_error"));
    CHECK(!contains(match(toolOutput("tsc.txt"), "python"), "ts_property_missing"));
    CHECK(match("all good", "python").empty());
}

TEST_CASE("checklist: an error name maps back to the files of its tool output") {
    ChecklistReader reader;
    const auto checklist = reader.load();

    std::vector<CodeError> errors(2);
    errors[0].file = "backend/app/main.py";
    errors[0].message = "ModuleNotFoundError: No module named 'app.modles'";
    errors[0].step = "backend: pytest";
    errors[1].file = "db/002_orders.sql";
    errors[1].message = "near \"TABEL\": syntax error";
    errors[1].step = "db: sql";

    const std::string output =
        "===== STEP: backend: pytest | exit code 1 =====\nE   ModuleNotFoundError: No module named 'app.modles'\n"
        "===== STEP: db: sql | exit code 1 =====\n002_orders.sql:2: error: near \"TABEL\": syntax error\n"
        "migration stopped at 002_orders.sql; later files were not applied\n";

    CHECK(WebPipeline::filesForError("import_error", errors, checklist, output)
          == std::vector<std::string>{"backend/app/main.py"});
    // no keyword in the message: falls back to the files of the step that printed it
    CHECK(WebPipeline::filesForError("sql_migration_failed", errors, checklist, output)
          == std::vector<std::string>{"db/002_orders.sql"});
}

TEST_CASE("checklist: Java JAR without Main-Class and missing runtime dependencies") {
    CHECK(contains(match("no main manifest attribute, in /p/target/app-1.0-SNAPSHOT.jar", "java"),
                   "missing_main_manifest"));
    CHECK(contains(match("Exception in thread \"main\" java.lang.NoClassDefFoundError: com/fasterxml/jackson/databind/ObjectMapper", "java"),
                   "class_not_found"));
    CHECK(contains(match("Caused by: java.lang.ClassNotFoundException: org.postgresql.Driver", "java"),
                   "class_not_found"));
    // JDBC driver not packaged into the JAR (Maven dependency only on the build classpath)
    const auto noDriver = match(
        "Exception in thread \"main\" database.DataAccessException: Datenbankverbindungsaufbau nicht erfolgreich\n"
        "Caused by: java.sql.SQLException: No suitable driver found for jdbc:postgresql://localhost:5432/db", "java");
    CHECK(contains(noDriver, "jdbc_driver_missing"));
    CHECK(contains(noDriver, "uncaught_exception_main"));
    // a successful Maven build and server start must not produce these categories
    const auto ok = match("[INFO] Tests run: 33, Failures: 0, Errors: 0, Skipped: 0\n[INFO] BUILD SUCCESS\nServer started", "java");
    CHECK(!contains(ok, "missing_main_manifest"));
    CHECK(!contains(ok, "class_not_found"));
    CHECK(!contains(ok, "jdbc_driver_missing"));
    CHECK(!contains(ok, "uncaught_exception_main"));
}

TEST_CASE("checklist: Kotlin compiler errors are classified in the Java flow") {
    const std::string out =
        "e: file:///p/Main.kt:4:22 Type mismatch: inferred type is String but Int was expected\n"
        "e: file:///p/Main.kt:6:5 Unresolved reference: foo\n"
        "e: file:///p/Main.kt:8:5 None of the following candidates is applicable:\n";
    const auto errors = match(out, "java");   // Kotlin projects run as language "java"
    CHECK(contains(errors, "kotlin_type_mismatch"));
    CHECK(contains(errors, "kotlin_unresolved_reference"));
    CHECK(contains(errors, "kotlin_no_applicable_candidate"));
    CHECK(contains(match("e: file:///p/Main.kt:4:22 Initializer type mismatch: expected 'kotlin.Int', actual 'kotlin.String'.", "java"),
                   "kotlin_type_mismatch"));
    CHECK(!contains(match(out, "python"), "kotlin_type_mismatch"));
}

TEST_CASE("checklist: Java incompatible types") {
    CHECK(contains(match("Main.java:5: error: incompatible types: String cannot be converted to int", "java"), "incompatible_types_java"));
    CHECK(contains(match("error: incompatible types: possible lossy conversion from double to int", "java"), "incompatible_types_java"));
}

TEST_CASE("checklist: Angular build errors") {
    CHECK(contains(match("src/app/a.component.html:3:5 - error NG8001: 'app-foo' is not a known element:", "typescript"), "ng_template_error"));
    CHECK(contains(match("Can't bind to 'ngModel' since it isn't a known property of 'input'.", "typescript"), "ng_template_error"));
    CHECK(contains(match("\xE2\x9C\x98 [ERROR] Application bundle generation failed. [1.2 seconds]", "typescript"), "ng_build_failed"));
    CHECK(!contains(match("NG8001", "python"), "ng_template_error"));
}

TEST_CASE("checklist: Node module not found") {
    CHECK(contains(match("Error: Cannot find module 'express'\nRequire stack:\n- /app/index.js\n  code: 'MODULE_NOT_FOUND'", "javascript"),
                   "js_module_not_found"));
    CHECK(contains(match("npm error code ERESOLVE\nnpm error ERESOLVE could not resolve", "javascript"), "npm_dependency_conflict"));
}

TEST_CASE("checklist: PostgreSQL errors in any language (Spring startup, psql)") {
    CHECK(contains(match("org.postgresql.util.PSQLException: ERROR: relation \"users\" does not exist", "java"), "pg_object_not_found"));
    CHECK(contains(match("ERROR:  column \"fullname\" does not exist", "sql"), "pg_object_not_found"));
    CHECK(contains(match("SQL Error: 0, SQLState: 42P01", "java"), "pg_object_not_found"));
    CHECK(!contains(match("ERROR: relation \"users\" already exists", "java"), "pg_object_not_found"));
    CHECK(contains(match("ERROR: syntax error at or near \"TABEL\"", "java"), "pg_syntax_error"));
    // an environment problem (no code fix), found by ErrorDetection and not by the matcher
    ChecklistReader reader;
    CHECK(contains(ErrorDetection::environmentProblems(reader.load(), "FATAL: password authentication failed for user \"app\"", "java"),
                   "env_db_authentication"));
}

TEST_CASE("checklist: Flyway and Liquibase migrations") {
    CHECK(contains(match("org.flywaydb.core.api.exception.FlywayValidateException: Validate failed: Migrations have failed validation\n"
                         "Migration checksum mismatch for migration version 2", "java"), "flyway_checksum_mismatch"));
    CHECK(contains(match("org.flywaydb.core.internal.command.DbMigrate$FlywayMigrateException: Migration V2__orders.sql failed", "java"),
                   "flyway_migration_failed"));
    CHECK(contains(match("Caused by: liquibase.exception.ValidationFailedException: Validation Failed:", "java"), "liquibase_validation_failed"));
    CHECK(contains(match("liquibase.exception.MigrationFailedException: Migration failed for changeset db/changelog.xml::1::me", "java"),
                   "liquibase_migration_failed"));
}

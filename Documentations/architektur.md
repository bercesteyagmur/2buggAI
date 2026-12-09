# Architecture: 2buggAI Debugging Tool

**Project:** 2buggAI — AI-powered Debugging Tool  
**Team:** Nikola Cvetkovic, Krystian Piotr Kedzior, Berceste Yagmur Aslan  

---

## 1. Objective

An automated CLI debugging tool that analyzes source code across multiple languages, runs appropriate debuggers, detects errors using a checklist, and uses an AI (OpenAI) to generate fix suggestions and apply them automatically.

---

## 2. System Architecture

### 2.1 Three-Layer Architecture

```
┌────────────────────────────────────────┐
│         Frontend (CLI Tool)             │
│  - Argument parsing                     │
│  - File collection & display            │
│  - Language detection                   │
└───────────────┬────────────────────────┘
                │
                ▼
┌────────────────────────────────────────┐
│           Backend / Core                │
│  - Compilation (C/C++, Java, Python)   │
│  - Debugger execution (GDB/JDB/PDB)    │
│  - Valgrind memory analysis            │
│  - Error matching & auto-fix loop      │
│  - JSON report assembly                │
└───────────────┬────────────────────────┘
                │
                ▼
┌────────────────────────────────────────┐
│          LLM Integration                │
│  - Prompt & report construction        │
│  - OpenAI API communication (libcurl)  │
│  - Response parsing & checklist update │
└────────────────────────────────────────┘
```

---

## 3. Components

### 3.1 ArgumentParser
Parses CLI flags and options:
- `targetPath` — file or directory to analyze
- `--recursive` / `-r` — enable recursive directory scan
- `--verbose` / `-v` — show full source code and extended output
- `--gdb` — run debugger (GDB / JDB / PDB depending on language)
- `--valgrind` — run Valgrind memory checker
- `--json-out <file>` — write full JSON report to file
- `--detect-components` — only detect project components and exit
- `--api-url`, `--api-token` — OpenAI endpoint configuration
- Passthrough args forwarded to the target program

### 3.2 FileCollector
Collects source files from a given path. Supports single-file and recursive/non-recursive directory modes. Returns list of file paths and include directories. Skips build/dependency folders (`node_modules`, `target`, `build`, `dist`, `.angular`, `.gradle`, `.git`, …) via `FileCollector::isBuildDirectory`.

### 3.3 LanguageDetector
Detects the programming language from file extensions:
- `.c` → C
- `.cpp`, `.cc`, `.cxx` → C++
- `.py` → Python
- `.java` → Java

`detectComponents(root)` splits a project folder into components (`path`, `role`, `languages`, `build`, `framework`, `version`):
- **db**: `postgres`/`mysql` images in `compose.yml`/`docker-compose.yml`, else folders with loose `*.sql`
- **backend**: each folder with `pom.xml`/`build.gradle(.kts)` (nested modules), Spring Boot, Java version from pom/gradle
- **frontend**: `package.json` with Angular or React (version from the dependency)

`printComponentTable()` prints them as `PATH | ROLE | LANGUAGES | BUILD | FRAMEWORK | VERSION`; the JSON report contains them as `components`.

`WebEnvironmentManager::setupComponents()` then sets these components up (only for Java/Kotlin backends or Angular/React frontends; PHP keeps its own setup): `docker compose up -d [--wait] --no-deps <infrastructure services>` (postgres, mysql, redis, elasticsearch, rabbitmq, minio, nginx; never own `build:` services nor services that depend on one, directly or indirectly) unless they already run, matching JDK (`WebEnvironmentManager::jdkHome`: search, `sudo -n apt`, `sudo apt` if stdin is a terminal, rootless Temurin download to `~/.cache/buggai/jdk-N`, else `env_jdk_missing` without a build; Gradle gets `--stop` and `-Dorg.gradle.java.home`; `JAVA_HOME`/`PATH` are set for every Maven/Gradle build, also in `Compiler`; a JDK that is too new for Gradle gives `env_jdk_incompatible`, an environment problem without fix attempt) + `mvnw`/`mvn` or `gradlew`/`gradle` build for each backend, `npm ci` + `npm run build` for each frontend. Kotlin (`.kt`/`.kts`) is part of the Java flow: `LanguageDetector::detect()` returns `java`, the `kotlin` checklist entries apply to language `java` (`ErrorMatcher`), and `ToolOutputParser::parseKotlin` reads `e: file:///…:line:col` compiler lines. Gradle projects use `./gradlew` when the wrapper jar exists (`Compiler::compileGradle` then skips the Gradle download), else `gradle`. Quality-gate failures (`ErrorDetection::qualityTasks`) are not fixed: `main.cpp` skips the error, `Compiler::excludeQualityTasks` makes later Gradle/Maven builds skip the failed tasks, and the JSON gets `quality_gate`. `env_tests_need_docker` (`ErrorDetection::testsOnlyNeedDocker`) marks a compiled build whose only failures are Docker-less Testcontainers tests (`build_status` in the JSON). For environment problems, quality gates and "no errors" `main.cpp` sends the final AI report an `analysis_scope` without source code (`OpenAIClient::debug_report` also demands evidence from log/compiler output). Fixes for build/config files (Gradle/Maven, Docker, `package.json`, `tsconfig*.json`, `angular.json`, vite/webpack config, `application*.properties/yml`) are discarded unless the error output points at that file with a line (`ErrorDetection::buildFileFixAllowed`; exception: `pom.xml`/`build.gradle*` for `missing_main_manifest`, `class_not_found`, `jdbc_driver_missing`). `OpenAIClient` runs the check right after the Debugger answer (`FixRequest::guard_build_files`, set only by `main.cpp`), before Reviewer and Verifier, and marks the result `build_file_discarded` so the fix loop uses no attempt. Every step is printed as ✓/✗ and collected for the `COMPONENT SETUP` summary. The Java flow in `main.cpp` reuses the backend build step (`Compiler::useBuildResult`) instead of building again; `Compiler::compileMaven` (used for re-builds in the fix loop) prefers `mvnw` and installs `maven` via apt if it is missing.

### 3.4 Compiler
Handles compilation per language:

| Language | Strategy |
|----------|----------|
| C / C++  | `g++ -g` single or multi-file with include dirs |
| Java (Plain) | `javac` |
| Java (Maven) | `mvn package` |
| Java (Gradle) | `gradle build` |
| Java (Spring Boot Maven/Gradle) | same as above |
| Python | no compilation; virtual environment setup via `EnvironmentManager` |

### 3.5 JavaProjectDetector
Detects Java project type by scanning for `pom.xml`, `build.gradle`, Spring Boot markers, or nested module structures. Falls back to plain `javac` if no build file is found.

**Supported types:** `PlainJava`, `Maven`, `SpringBootMaven`, `Gradle`, `SpringBootGradle`

### 3.6 EnvironmentManager & DependencyManager
Manages Python project environments:
- Creates a virtual environment in the project directory
- Installs `requirements.txt` via pip
- On failure: scans imports in source files and installs missing packages
- Detects and reinstalls broken packages inside `site-packages`

### 3.7 Debugger Runners

| Debugger | Used for | CLI flag |
|----------|----------|----------|
| GdbRunner | C / C++ | `-g` |
| JdbRunner | Java | `-g` |
| PdbRunner | Python | `-g` |

GDB runs in batch mode:
```bash
gdb --batch -ex "run" -ex "bt" -ex "info locals" <program>
```

### 3.8 ValgrindRunner
Runs Valgrind for memory leak and invalid access detection. Used only for C/C++ programs via `--valgrind` flag:
```bash
valgrind --leak-check=full --xml=yes --xml-file=output.xml <program>
```

### 3.9 ProcessRunner
Executes compiled programs and captures stdout/stderr. Detects and classifies execution outcomes:

| Status | Meaning |
|--------|---------|
| `SUCCESS` | Program exited cleanly |
| `TEST_FAILURE` | Unit tests ran but failed |
| `TIMEOUT` | Program exceeded time limit |
| `SIGNAL_TERMINATED` | Killed by OS signal |
| `RUNTIME_ERROR` | Non-zero exit with errors |

Programs are run with `yes ""` piped as stdin to handle interactive prompts automatically. Interactive usage (e.g. `scanf`, `std::cin`, `input()`) is detected and the user is informed.

### 3.10 Platform Header Detection
Before fix attempts, the tool checks for platform-specific headers in the error output (e.g. `windows.h`, `conio.h`, `jni.h`). If found, fix attempts are skipped and only static analysis is performed, as these are environment issues, not code bugs.

### 3.11 ChecklistReader & ErrorMatcher
The tool maintains a persistent error checklist (`errorchecklist.txt`) with known error patterns per language. After collecting all error output (compile + runtime + debugger + Valgrind), `ErrorMatcher` matches the output against the checklist.

New error categories discovered in AI responses are automatically appended to the checklist to improve future runs.

`ToolOutputParser` also covers Angular CLI / esbuild build errors (`parseTsc`: `Error: ` prefix, `NG` codes, `✘ [ERROR]` plus location line) and psql / Flyway locations (`parseSql`). The `pg_*`, `flyway_*` and `liquibase_*` checklist entries are `general`, so they also apply to Spring startup output (language `java`).

### 3.12 ErrorCollector
Sorts detected errors by difficulty (easy → medium → hard) so the auto-fix loop starts with the simplest problems first.

### 3.13 Auto-Fix Loop (OpenAIClient + CodeChanger)
The core automated repair cycle:

```
while errors remain AND round < 20:
    pick easiest unfixed error
    for attempt in 1..5:
        read current source from disk
        send FixRequest to OpenAI
        apply fix via CodeChanger
        recompile + re-run
        re-detect errors
        if error gone → break
    if still not fixed → mark as give-up
```

- Maximum 20 global rounds, 5 attempts per error
- Model failures: `LlmProvider::chat` marks a response `permanent` (HTTP 401/403/404) or `unreachable` (429/5xx/timeout/network after the retries). `OpenAIClient` turns that into `FixResult::abort_code` (2 = key / model name, 3 = unreachable) and the loop in `main.cpp` stops completely. Only for the Verifier an unreachable model does not discard the fix: `VerifyOutcome::skipped` is set (report JSON / PDF) and the build is the check. Reviewer and Verifier calls have a 60 s timeout, the Debugger 180 s
- A fix that is rejected because its path was not part of the request, or that changes no file, stops the attempts for this error (`FixResult::retry_pointless`); a retry would fail the same way
- Errors that only appear next to an environment problem (`detection_type environment` in the checklist, e.g. `env_port_in_use`, `env_docker_not_running`) are reported as `[UMGEBUNGSPROBLEM]` with a hint and never sent to the model
- A Spring Boot JAR is stopped once it logs `Started <Class> in ... seconds` (exit 0, success); a run stopped by `--run-timeout` (exit 124) is marked `stopped_by_run_timeout` in the report, not as a failure
- After each fix, the project is rebuilt from scratch to get a clean error state
- Python venv syntax errors inside installed packages trigger a reinstall instead of an AI fix

### 3.14 ReportJson
Assembles a structured JSON report containing:
- Target path, fix description, CLI flags
- Source code content
- GDB / Valgrind / run output
- Detected errors, language, compile output
- AI analysis text (appended after OpenAI response)

### 3.15 ShellQuote
Safely quotes all file paths passed to shell commands to handle spaces and special characters.

---

## 4. Data Flow

```
1. Parse CLI arguments
        │
2. Collect source files from path
        │
3. Detect language (C/C++/Python/Java)
        │
4. Compile or set up environment
        │
5. Run program (normal / GDB / JDB / PDB / Valgrind)
        │
6. Collect all error output
        │
7. Match errors against checklist → sort by difficulty
        │
8. Auto-fix loop (AI fix → recompile → redetect)
        │
9. Build JSON report
        │
10. Send to OpenAI → display analysis
        │
11. Update checklist with new error patterns
```

---

## 5. Technology Stack

| Component | Technology |
|-----------|-----------|
| Implementation language | C++17 |
| Build system | GNU Make |
| JSON | nlohmann/json |
| HTTP client | libcurl |
| LLM provider | OpenAI API |
| Debuggers | GDB, JDB, PDB |
| Memory checker | Valgrind |
| Java build tools | javac, Maven, Gradle |
| Python environment | venv + pip |

---

## 6. MVP Scope

**Included:**
- CLI-based tool
- Multi-language support (C, C++, Java, Python)
- Automated compilation and environment setup
- Debugger integration (GDB / JDB / PDB)
- Valgrind memory analysis
- AI-powered auto-fix loop with checklist learning
- JSON report output

**Not included:**
- Web-based interface
- Database integration
- User management
- IDE plugins
- REST API endpoint
- Multi-user operation

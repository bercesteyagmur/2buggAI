#include "WebEnvironmentManager.h"
#include "Utf8.h"
#include "ShellQuote.h"
#include "RunControl.h"
#include <chrono>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <regex>
#include <set>
#include <unistd.h>
#include <sstream>

namespace fs = std::filesystem;
using json = nlohmann::json;

static std::string trim(const std::string& s) {
    size_t start = s.find_first_not_of(" \t\r\n");
    size_t end = s.find_last_not_of(" \t\r\n");
    return start == std::string::npos ? "" : s.substr(start, end - start + 1);
}

static json readJsonFile(const std::string& path) {
    std::ifstream in(path);
    if (!in) return json::object();
    try {
        return json::parse(in);
    } catch (...) {
        return json::object();
    }
}

static int firstMajorVersion(const std::string& constraint, int fallback) {
    std::smatch m;
    if (std::regex_search(constraint, m, std::regex("(\\d+)"))) {
        return std::stoi(m[1]);
    }
    return fallback;
}

static bool g_autoInstall = false;

void WebEnvironmentManager::setAutoInstall(bool enabled) { g_autoInstall = enabled; }
bool WebEnvironmentManager::autoInstall() { return g_autoInstall; }

SetupStep SetupStep::skippedStep(const std::string& name, const std::string& command, const std::string& reason) {
    std::cout << "\n--- " << name << " ---\n[SKIPPED] " << reason << "\n";
    SetupStep step;
    step.name = name;
    step.command = command;
    step.skipped = true;
    step.skipReason = reason;
    step.result.exit_code = -1;
    return step;
}

static bool isSafeName(const std::string& s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) {
        return std::isalnum(c) || c == '_' || c == '-';
    });
}

std::string WebEnvironmentManager::readCommandOutput(const std::string& command) {
    std::string out;
    FILE* pipe = popen(command.c_str(), "r");
    if (!pipe) return out;
    char buf[512];
    while (fgets(buf, sizeof(buf), pipe)) out += buf;
    pclose(pipe);
    return out;
}

SetupStep WebEnvironmentManager::prepareTestDatabase(const std::string& projectPath) {
    std::string php =
        "require 'vendor/autoload.php'; $app = require 'bootstrap/app.php'; "
        "$app->make(Illuminate\\Contracts\\Console\\Kernel::class)->bootstrap(); "
        "$c = config('database.connections.testing'); "
        "echo $c ? $c['driver'] . '|' . $c['database'] : '';";
    std::string config = trim(readCommandOutput("cd " + ShellQuote::quote(projectPath)
                                                + " && php -r " + ShellQuote::quote(php) + " 2>/dev/null"));

    SetupStep step;
    step.name = "runtime: prepare test database";
    step.result.exit_code = 0;
    if (config.empty()) return step;

    std::string driver = config.substr(0, config.find('|'));
    std::string database = config.substr(config.find('|') + 1);
    if (driver == "sqlite" && database != ":memory:" && !database.empty() && !fs::exists(database)) {
        fs::create_directories(fs::path(database).parent_path());
        std::ofstream(database).close();
    }

    return runStep(step.name, projectPath, "php artisan migrate:fresh --database=testing --force", "check");
}

bool WebEnvironmentManager::commandExists(const std::string& command) {
    std::string cmd = "p=$(command -v " + command + ") && case \"$p\" in /mnt/*) exit 1;; esac";
    return system(cmd.c_str()) == 0;
}

// "1.8" -> "8", "17.0.2" -> "17"; leer/unbrauchbar -> "17" (kein Rückgriff auf das System-Java)
std::string WebEnvironmentManager::normalizeJdkVersion(std::string v) {
    if (v.rfind("1.", 0) == 0) v = v.substr(2);
    v = v.substr(0, v.find('.'));
    return !v.empty() && std::all_of(v.begin(), v.end(), ::isdigit) ? v : "17";
}

// JDK-Verzeichnis zur Version (JVM_DIR_OVERRIDE ersetzt /usr/lib/jvm, für Tests). Reihenfolge: suchen,
// apt (sudoRun: sudo -n, mit Terminal interaktiv),
// Temurin ohne root nach ~/.cache/buggai/jdk-N. "" = kein JDK verfügbar (nie auf das System-Java ausweichen).
std::string WebEnvironmentManager::jdkHome(const std::string& version) {
    static std::map<std::string, std::string> known;   // kein zweiter Install-/Download-Versuch je Version
    const auto hit = known.find(version);
    if (hit != known.end()) return hit->second;

    const char* base = std::getenv("JVM_DIR_OVERRIDE");
    const char* userHome = std::getenv("HOME");
    const std::string cache = userHome && *userHome ? std::string(userHome) + "/.cache/buggai/jdk-" + version : "";
    const std::string find = "ls -d " + ShellQuote::quote(base ? base : "/usr/lib/jvm") + "/java-" + version + "-openjdk-* 2>/dev/null | head -n 1";
    auto locate = [&]() {
        std::string home = trim(readCommandOutput(find));
        if (home.empty() && !cache.empty() && access((cache + "/bin/java").c_str(), X_OK) == 0) home = cache;
        return home;
    };

    std::string home = locate();
    if (home.empty()) {
        const std::string pkg = "openjdk-" + version + "-jdk-headless";
        std::cout << "Installing: " << pkg << "\n";
        sudoRun("sh -c " + ShellQuote::quote("apt-get update -qq && apt-get install -y " + pkg), "", false);  // Ergebnis zählt erst beim erneuten Suchen
        home = locate();
    }
    if (home.empty() && !cache.empty()) {
        const std::string arch = trim(readCommandOutput("uname -m")) == "aarch64" ? "aarch64" : "x64";
        std::cout << "No root install possible, downloading Temurin " << version << " to " << cache << "\n";
        const std::string q = ShellQuote::quote(cache);
        if (system(("mkdir -p " + q + " && curl -fsSL https://api.adoptium.net/v3/binary/latest/" + version + "/ga/linux/" + arch
                    + "/jdk/hotspot/normal/eclipse | tar -xz -C " + q + " --strip-components=1 || { rm -rf " + q + "; false; }").c_str()) != 0) {}
        home = locate();
    }
    if (!home.empty()) std::cout << "[setup] JDK: " << home << "\n";
    return known[version] = home;
}

// Text mit dem Schlüsselwort des Checklisten-Eintrags env_jdk_missing (Umgebungsproblem, kein Fix-Versuch)
std::string WebEnvironmentManager::jdkMissing(const std::string& version) {
    return "env_jdk_missing: JDK " + version + " nicht verfügbar (sudo apt install openjdk-" + version + "-jdk-headless und Download nach ~/.cache/buggai/jdk-"
           + version + " fehlgeschlagen). Kein Build mit dem System-Java.\n";
}

std::string WebEnvironmentManager::javaEnvFor(const std::string& home) {
    if (home.empty()) return "";   // JDK nicht auffindbar/installierbar: der Build meldet das selbst
    return "export JAVA_HOME=" + ShellQuote::quote(home) + " PATH=" + ShellQuote::quote(home + "/bin") + ":\"$PATH\" && ";
}

bool WebEnvironmentManager::sudoRun(const std::string& args, const std::string& display, bool hint, bool quiet) {
    const std::string tail = quiet ? " > /dev/null 2>&1" : "";
    if (system(("sudo -n " + args + tail).c_str()) == 0) return true;
    if (isatty(STDIN_FILENO)) {
        std::cout << "sudo -n failed, retrying with sudo password prompt\n";
        if (system(("sudo " + args + tail).c_str()) == 0) return true;
    } else if (hint) {
        std::cout << "[UMGEBUNGSPROBLEM] Ohne Passwort und ohne Terminal nicht möglich. Bitte ausführen: sudo "
                  << (display.empty() ? args : display) << "\n";
    }
    return false;
}

bool WebEnvironmentManager::aptInstall(const std::vector<std::string>& packages) {
    if (packages.empty()) return true;

    std::string list;
    for (const auto& p : packages) list += " " + p;

    if (!g_autoInstall) {
        std::cout << "[NOT INSTALLED] missing:" << list
                  << " (automatic installation is off, start with --auto-install to install it)\n";
        return false;
    }

    std::cout << "Installing:" << list << "\n";
    return sudoRun("sh -c " + ShellQuote::quote("apt-get update -qq && apt-get install -y" + list),
                   "apt-get update -qq && apt-get install -y" + list);
}

SetupStep WebEnvironmentManager::runStep(const std::string& name,
                                         const std::string& projectPath,
                                         const std::string& command,
                                         const std::string& phase) {
    RunOptions options;
    if (!phase.empty()) {
        options.timeoutSec = phaseTimeout(phase);
        options.nonInteractive = true;
        if (options.timeoutSec == 0) {
            return SetupStep::skippedStep(name, command, "Zeitbudget der Phase '" + phase + "' aufgebraucht");
        }
    }
    std::cout << "\n--- " << name << " ---\n$ " << command << "\n";

    SetupStep step;
    step.name = name;
    step.command = command;
    step.dir = projectPath;
    const auto start = std::chrono::steady_clock::now();
    step.result = run_process("cd " + ShellQuote::quote(projectPath) + " && " + command, options);
    step.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    return step;
}

bool WebEnvironmentManager::isWebProject(const std::string& projectPath) {
    if (fs::exists(fs::path(projectPath) / "composer.json")
        || fs::exists(fs::path(projectPath) / "package.json")) {
        return true;
    }
    // flat PHP projects (e.g. WonderCMS) have no composer.json but are still web projects
    for (const auto& entry : fs::directory_iterator(projectPath)) {
        if (entry.path().extension() == ".php") return true;
    }
    return false;
}

bool WebEnvironmentManager::ensurePhp(const std::string& projectPath, const std::string& dbConnection) {
    std::vector<std::string> packages;

    if (!commandExists("php")) {
        packages.push_back("php-cli");
    }
    if (!commandExists("unzip")) {
        packages.push_back("unzip");
    }

    std::set<std::string> loaded;
    std::string modulesOutput;
    if (packages.empty() || packages.front() != "php-cli") {
        modulesOutput = readCommandOutput("php -m 2>/dev/null");
    }
    std::istringstream lines(modulesOutput);
    for (std::string line; std::getline(lines, line);) {
        std::transform(line.begin(), line.end(), line.begin(), ::tolower);
        loaded.insert(line);
    }

    std::set<std::string> required = {"mbstring", "xml", "curl", "zip", "bcmath", "intl"};
    json composer = readJsonFile(projectPath + "/composer.json");
    if (composer.contains("require") && composer["require"].is_object()) {
        for (const auto& [name, _] : composer["require"].items()) {
            if (name.rfind("ext-", 0) == 0) {
                std::string ext = name.substr(4);
                std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
                required.insert(ext);
            }
        }
    }

    json lock = readJsonFile(projectPath + "/composer.lock");
    for (const char* section : {"packages", "packages-dev"}) {
        if (!lock.contains(section) || !lock[section].is_array()) continue;
        for (const auto& package : lock[section]) {
            if (!package.contains("require") || !package["require"].is_object()) continue;
            for (const auto& [name, _] : package["require"].items()) {
                if (name.rfind("ext-", 0) == 0) {
                    std::string ext = name.substr(4);
                    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
                    required.insert(ext);
                }
            }
        }
    }

    if (dbConnection == "sqlite") required.insert("pdo_sqlite");
    if (dbConnection == "mysql" || dbConnection == "mariadb") required.insert("pdo_mysql");
    if (dbConnection == "pgsql") required.insert("pdo_pgsql");

    static const std::set<std::string> builtIn = {
        "json", "fileinfo", "ctype", "tokenizer", "pdo", "openssl", "filter", "hash", "session",
        "pcre", "spl", "reflection", "iconv", "exif", "phar", "posix", "sockets", "calendar",
        "ftp", "gettext", "shmop", "sysvmsg", "sysvsem", "sysvshm", "standard", "date", "zlib"
    };
    static const std::map<std::string, std::string> aptName = {
        {"simplexml", "xml"}, {"dom", "xml"}, {"xmlreader", "xml"}, {"xmlwriter", "xml"},
        {"pdo_mysql", "mysql"}, {"mysqli", "mysql"},
        {"pdo_pgsql", "pgsql"},
        {"pdo_sqlite", "sqlite3"}, {"sqlite3", "sqlite3"},
    };

    std::set<std::string> extPackages;
    for (const auto& ext : required) {
        if (builtIn.count(ext) || loaded.count(ext)) continue;
        auto it = aptName.find(ext);
        extPackages.insert("php-" + (it == aptName.end() ? ext : it->second));
    }
    packages.insert(packages.end(), extPackages.begin(), extPackages.end());

    if (composer.contains("require") && composer["require"].contains("php")) {
        std::cout << "Project requires PHP " << composer["require"]["php"].get<std::string>() << "\n";
    }

    return aptInstall(packages);
}

bool WebEnvironmentManager::ensureComposer() {
    if (commandExists("composer")) return true;
    return aptInstall({"composer"});
}

bool WebEnvironmentManager::ensureNode(const std::string& projectPath) {
    int required = 22;
    json pkg = readJsonFile(projectPath + "/package.json");
    if (pkg.contains("engines") && pkg["engines"].contains("node") && pkg["engines"]["node"].is_string()) {
        required = firstMajorVersion(pkg["engines"]["node"].get<std::string>(), 22);
    }

    if (commandExists("node")) {
        RunResult v = run_capture("node --version");
        int installed = firstMajorVersion(v.output, 0);
        if (installed >= required) return true;
        std::cout << "Node.js " << installed << " is too old, project needs " << required << "\n";
    }

    if (!g_autoInstall) {
        std::cout << "[NOT INSTALLED] Node.js " << required
                  << " (automatic installation is off, start with --auto-install to install it)\n";
        return false;
    }

    std::cout << "Installing Node.js " << required << " from NodeSource...\n";
    if (!commandExists("curl")) aptInstall({"curl"});

    // mktemp: root runs this file, so no predictable path in /tmp
    const std::string script = trim(readCommandOutput("mktemp /tmp/buggai_nodesource.XXXXXX"));
    if (script.empty()) return false;
    if (system(("curl -fsSL https://deb.nodesource.com/setup_" + std::to_string(required) + ".x -o " + ShellQuote::quote(script)).c_str()) != 0) return false;
    return sudoRun("-E bash " + ShellQuote::quote(script)) && aptInstall({"nodejs"});
}

bool WebEnvironmentManager::ensurePackageManager(const std::string& pm) {
    if (pm == "npm" || commandExists(pm)) return true;
    if (!g_autoInstall) {
        std::cout << "[NOT INSTALLED] " << pm
                  << " (automatic installation is off, start with --auto-install to install it)\n";
        return false;
    }

    if (sudoRun("corepack enable", "", false, true) && commandExists(pm)) {
        return true;
    }
    return sudoRun("npm install -g " + ShellQuote::quote(pm));
}

std::string WebEnvironmentManager::detectPackageManager(const std::string& projectPath) {
    fs::path p(projectPath);
    if (fs::exists(p / "pnpm-lock.yaml")) return "pnpm";
    if (fs::exists(p / "yarn.lock")) return "yarn";
    return "npm";
}

std::string WebEnvironmentManager::readEnvValue(const std::string& envFile, const std::string& key) {
    std::ifstream in(envFile);
    for (std::string line; std::getline(in, line);) {
        if (line.rfind(key + "=", 0) == 0) {
            std::string value = line.substr(key.size() + 1);
            if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'')) {
                value = value.substr(1, value.size() - 2);
            }
            return value;
        }
    }
    return "";
}

void WebEnvironmentManager::writeEnvValue(const std::string& envFile, const std::string& key, const std::string& value) {
    std::ifstream in(envFile);
    std::vector<std::string> lines;
    bool found = false;

    for (std::string line; std::getline(in, line);) {
        if (!found && line.rfind(key + "=", 0) == 0) {
            line = key + "=" + value;
            found = true;
        }
        lines.push_back(line);
    }
    in.close();

    if (!found) lines.push_back(key + "=" + value);

    std::ofstream out(envFile);
    for (const auto& l : lines) out << l << "\n";
}

void WebEnvironmentManager::prepareEnvFile(const std::string& projectPath) {
    fs::path env = fs::path(projectPath) / ".env";
    fs::path example = fs::path(projectPath) / ".env.example";

    if (!fs::exists(env) && fs::exists(example)) {
        std::cout << "Creating .env from .env.example\n";
        fs::copy_file(example, env);
    }
}

bool WebEnvironmentManager::setupDatabase(const std::string& projectPath, const std::string& dbConnection) {
    std::string envFile = projectPath + "/.env";
    std::string projectName = fs::path(projectPath).filename().string();

    if (dbConnection == "sqlite") {
        std::string dbFile = readEnvValue(envFile, "DB_DATABASE");
        if (dbFile.empty() || dbFile[0] != '/') {
            dbFile = fs::absolute(fs::path(projectPath) / "database" / "database.sqlite").string();
            writeEnvValue(envFile, "DB_DATABASE", dbFile);
        }
        fs::create_directories(fs::path(dbFile).parent_path());
        if (!fs::exists(dbFile)) std::ofstream(dbFile).close();
        std::cout << "SQLite database: " << dbFile << "\n";
        return true;
    }

    std::string db = readEnvValue(envFile, "DB_DATABASE");
    std::string user = readEnvValue(envFile, "DB_USERNAME");
    std::string password = readEnvValue(envFile, "DB_PASSWORD");

    std::string safeProject = projectName;
    std::replace_if(safeProject.begin(), safeProject.end(), [](unsigned char c) { return !std::isalnum(c); }, '_');

    if (!isSafeName(db)) db = "buggy_" + safeProject;
    if (!isSafeName(user) || user == "root") user = "buggy";
    if (!isSafeName(password)) password = "buggy";

    writeEnvValue(envFile, "DB_HOST", "127.0.0.1");
    writeEnvValue(envFile, "DB_DATABASE", db);
    writeEnvValue(envFile, "DB_USERNAME", user);
    writeEnvValue(envFile, "DB_PASSWORD", password);

    if (dbConnection == "mysql" || dbConnection == "mariadb") {
        writeEnvValue(envFile, "DB_PORT", "3306");

        if (!commandExists("mariadb") && !commandExists("mysql")) {
            if (!aptInstall({"mariadb-server"})) return false;
        }
        if (!sudoRun("service mariadb start", "", false, true)) sudoRun("service mysql start", "", false, true);  // Ergebnis bewusst ignoriert

        std::string sql =
            "CREATE DATABASE IF NOT EXISTS `" + db + "`;"
            "CREATE USER IF NOT EXISTS '" + user + "'@'localhost' IDENTIFIED BY '" + password + "';"
            "CREATE USER IF NOT EXISTS '" + user + "'@'127.0.0.1' IDENTIFIED BY '" + password + "';"
            "ALTER USER '" + user + "'@'localhost' IDENTIFIED BY '" + password + "';"
            "ALTER USER '" + user + "'@'127.0.0.1' IDENTIFIED BY '" + password + "';"
            "GRANT ALL PRIVILEGES ON `" + db + "`.* TO '" + user + "'@'localhost';"
            "GRANT ALL PRIVILEGES ON `" + db + "`.* TO '" + user + "'@'127.0.0.1';"
            "FLUSH PRIVILEGES;";
        std::cout << "MySQL/MariaDB database '" << db << "' for user '" << user << "'\n";
        return sudoRun("mysql -e " + ShellQuote::quote(sql), "mysql -e '<SQL: Datenbank, Benutzer, Passwort>'");
    }

    if (dbConnection == "pgsql") {
        writeEnvValue(envFile, "DB_PORT", "5432");

        if (!commandExists("psql")) {
            if (!aptInstall({"postgresql"})) return false;
        }
        sudoRun("service postgresql start", "", false, true);  // Ergebnis bewusst ignoriert

        std::string role =
            "DO $$ BEGIN "
            "IF NOT EXISTS (SELECT FROM pg_roles WHERE rolname = '" + user + "') THEN "
            "CREATE ROLE \"" + user + "\" LOGIN; END IF; END $$;"
            "ALTER ROLE \"" + user + "\" WITH LOGIN CREATEDB PASSWORD '" + password + "';";
        std::cout << "PostgreSQL database '" << db << "' for user '" << user << "'\n";
        if (!sudoRun("-u postgres psql -q -c " + ShellQuote::quote(role), "-u postgres psql -q -c '<SQL: Rolle, Passwort>'")) return false;

        sudoRun("-u postgres createdb -O " + ShellQuote::quote(user) + " " + ShellQuote::quote(db), "", false, true);  // Ergebnis bewusst ignoriert
        return true;
    }

    std::cout << "Unknown DB_CONNECTION '" << dbConnection << "', skipping database setup\n";
    return true;
}

// A setup step that was not run because a tool is missing.
static SetupStep notRunStep(const std::string& name, const std::string& reason) {
    return SetupStep::skippedStep(name, "(not run)", reason);
}

std::vector<SetupStep> WebEnvironmentManager::setupProject(const std::string& projectPath) {
    std::vector<SetupStep> steps;
    fs::path root(projectPath);

    bool hasComposer = fs::exists(root / "composer.json");
    bool hasPackageJson = fs::exists(root / "package.json");
    bool isLaravel = fs::exists(root / "artisan");

    std::cout << "\n╔══════════════════════════════════════════════════════════╗\n";
    std::cout << "║  PROJECT SETUP (PHP / JavaScript)                        ║\n";
    std::cout << "╚══════════════════════════════════════════════════════════╝\n";

    if (hasComposer) {
        std::string dbConnection;

        if (isLaravel) {
            prepareEnvFile(projectPath);
            dbConnection = readEnvValue(projectPath + "/.env", "DB_CONNECTION");
            if (dbConnection.empty()) dbConnection = "mysql";
        }

        if (!ensurePhp(projectPath, dbConnection) || !ensureComposer()) {
            std::cerr << "PHP, a PHP extension or composer is missing\n";
        }

        if (!commandExists("php") || !commandExists("composer")) {
            // composer install cannot work: report it once instead of trying
            steps.push_back(notRunStep("composer install", std::string(commandExists("php") ? "composer" : "php")
                                       + " is not installed (command not found)"));
        } else {
            if (isLaravel) {
                SetupStep db;
                db.name = "database (" + dbConnection + ")";
                db.command = "automatic database setup";
                db.result.exit_code = setupDatabase(projectPath, dbConnection) ? 0 : 1;
                steps.push_back(db);
            }

            steps.push_back(runStep("composer install", projectPath,
                                    "composer install --no-interaction --no-progress", "setup"));

            std::smatch m;
            std::set<std::string> missing;
            std::string output = steps.back().result.output;
            std::regex missingExt("requires ext-([A-Za-z0-9_]+) .*it is missing from your system");
            for (auto it = std::sregex_iterator(output.begin(), output.end(), missingExt); it != std::sregex_iterator(); ++it) {
                std::string ext = (*it)[1];
                std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
                missing.insert("php-" + ext);
            }
            if (!steps.back().ok() && !missing.empty()
                && aptInstall(std::vector<std::string>(missing.begin(), missing.end()))) {
                // only with --auto-install: aptInstall returns false otherwise
                steps.back() = runStep("composer install (retry)", projectPath,
                                       "composer install --no-interaction --no-progress", "setup");
            }

            if (isLaravel && steps.back().ok()) {
                steps.push_back(runStep("artisan key:generate", projectPath, "php artisan key:generate --force", "setup"));
                steps.push_back(runStep("artisan migrate", projectPath, "php artisan migrate --force", "setup"));
            }
        }
    }

    if (hasPackageJson) {
        std::string pm = detectPackageManager(projectPath);

        if (!ensureNode(projectPath) || !ensurePackageManager(pm)) {
            std::cerr << "Node.js or " << pm << " is missing or too old\n";
        }

        std::string install = pm + " install";
        if (pm == "npm" && fs::exists(root / "package-lock.json")) install = "npm ci";

        if (!commandExists("node") || !commandExists(pm)) {
            steps.push_back(notRunStep(pm + " install", std::string(commandExists("node") ? pm : "node")
                                       + " is not installed (command not found)"));
        } else {
            steps.push_back(runStep(pm + " install", projectPath, install, "setup"));
        }
    }

    return steps;
}

std::string WebEnvironmentManager::typeCheckCommand(const std::string& projectPath) {
    fs::path root(projectPath);
    json pkg = readJsonFile(projectPath + "/package.json");

    if (pkg.contains("scripts") && pkg["scripts"].is_object()) {
        for (const char* key : {"type-check", "typecheck", "types", "check-types", "tsc"}) {
            if (!pkg["scripts"].contains(key) || !pkg["scripts"][key].is_string()) continue;
            std::string script = pkg["scripts"][key].get<std::string>();
            if (script.find("tsc") != std::string::npos && script.find("&&") == std::string::npos) {
                return script + " --pretty false";
            }
        }
    }

    if (fs::exists(root / "node_modules/.bin/vue-tsc") && fs::exists(root / "tsconfig.json")) {
        return "vue-tsc --noEmit --pretty false";
    }
    if (fs::exists(root / "node_modules/.bin/tsc") && fs::exists(root / "tsconfig.json")) {
        return "tsc --noEmit --pretty false";
    }
    return "";
}

std::string WebEnvironmentManager::testCommand(const std::string& projectPath) {
    json pkg = readJsonFile(projectPath + "/package.json");
    if (!pkg.contains("scripts") || !pkg["scripts"].is_object()) return "";

    for (const char* key : {"test:unit", "test"}) {
        if (!pkg["scripts"].contains(key) || !pkg["scripts"][key].is_string()) continue;
        std::string script = pkg["scripts"][key].get<std::string>();
        if (script.find("vitest") != std::string::npos || script.find("jest") != std::string::npos
            || script.find("vp test") != std::string::npos) {
            return key;
        }
    }
    return "";
}

SetupStep WebEnvironmentManager::smokeTest(const std::string& projectPath) {
    const std::string port = std::to_string(18000 + std::hash<std::string>{}(projectPath) % 1000);
    const std::string url = "http://127.0.0.1:" + port;

    if (!commandExists("curl")) aptInstall({"curl"});

    std::string script =
        "LOG=storage/logs/laravel.log; "
        "START=$(stat -c%s \"$LOG\" 2>/dev/null || echo 0); "
        "php artisan serve --host=127.0.0.1 --port=" + port + " > /tmp/buggy_serve_" + port + ".log 2>&1 & "
        "PID=$!; "
        "for i in $(seq 1 40); do curl -s -o /dev/null " + url + "/ && break; sleep 0.25; done; "
        "FAIL=0; "
        "for u in / /login /register; do "
        "  CODE=$(curl -s -o /dev/null -w '%{http_code}' --max-time 30 " + url + "$u); "
        "  echo \"GET $u -> HTTP $CODE\"; "
        "  case $CODE in 5*|000) FAIL=1;; esac; "
        "done; "
        "pkill -P $PID 2>/dev/null; kill $PID 2>/dev/null; "
        "if [ -f \"$LOG\" ]; then tail -c +$((START+1)) \"$LOG\" | head -c 30000; fi; "
        "exit $FAIL";

    return runStep("runtime: HTTP smoke test", projectPath, "bash -c " + ShellQuote::quote(script), "check");
}

std::vector<SetupStep> WebEnvironmentManager::runChecks(const std::string& projectPath, bool runtime) {
    std::vector<SetupStep> steps;
    fs::path root(projectPath);

    bool hasComposer = fs::exists(root / "composer.json");
    bool hasPackageJson = fs::exists(root / "package.json");
    bool isLaravel = fs::exists(root / "artisan");
    bool hasVendor = fs::exists(root / "vendor");
    bool hasNodeModules = fs::exists(root / "node_modules");

    std::cout << "\n╔══════════════════════════════════════════════════════════╗\n";
    std::cout << "║  CHECKS (static analysis, build, runtime)                ║\n";
    std::cout << "╚══════════════════════════════════════════════════════════╝\n";

    if (hasComposer) {
        bool phpstanConfig = fs::exists(root / "phpstan.neon") || fs::exists(root / "phpstan.neon.dist")
                          || fs::exists(root / "phpstan.dist.neon");

        if (hasVendor && fs::exists(root / "vendor/bin/phpstan") && phpstanConfig) {
            steps.push_back(runStep("php: phpstan", projectPath,
                "vendor/bin/phpstan analyse --no-progress --error-format=raw --memory-limit=2G", "check"));
        } else {
            std::string lint =
                "OUT=$(find . -name '*.php' -not -path './vendor/*' -not -path './node_modules/*' "
                "-not -path './storage/*' -print0 | xargs -0 -n1 -P8 php -l 2>&1 "
                "| grep -v '^No syntax errors detected'); echo \"$OUT\"; [ -z \"$OUT\" ]";
            steps.push_back(runStep("php: syntax check (php -l)", projectPath, "bash -c " + ShellQuote::quote(lint), "check"));
        }
    }

    if (hasPackageJson && hasNodeModules) {
        std::string pm = detectPackageManager(projectPath);
        std::string binPath = "PATH=\"$PWD/node_modules/.bin:$PATH\" ";

        std::string typeCheck = typeCheckCommand(projectPath);
        if (!typeCheck.empty()) {
            steps.push_back(runStep("typescript: type check", projectPath, binPath + typeCheck, "check"));
        }

        json pkg = readJsonFile(projectPath + "/package.json");
        if (pkg.contains("scripts") && pkg["scripts"].contains("build")) {
            steps.push_back(runStep("frontend: " + pm + " run build", projectPath, pm + " run build", "check"));
        }
    }

    if (isLaravel && hasVendor) {
        steps.push_back(smokeTest(projectPath));
    }

    if (runtime) {
        if (isLaravel && hasVendor) {
            std::string php = "php";
            RunResult modules = run_capture("php -m | grep -i '^xdebug$'");
            if (modules.exit_code != 0) {
                aptInstall({"php-xdebug"});
                modules = run_capture("php -m | grep -i '^xdebug$'");
            }
            if (modules.exit_code == 0) {
                php = "XDEBUG_MODE=develop php -d xdebug.mode=develop";
            }
            steps.push_back(prepareTestDatabase(projectPath));
            steps.push_back(runStep("runtime: php tests", projectPath,
                                    "env " + php + " artisan test --stop-on-failure", "check"));
        }

        std::string test = hasPackageJson && hasNodeModules ? testCommand(projectPath) : "";
        if (!test.empty()) {
            std::string pm = detectPackageManager(projectPath);
            steps.push_back(runStep("runtime: js tests", projectPath,
                "NODE_OPTIONS=\"--enable-source-maps --stack-trace-limit=50\" " + pm + " run " + test, "check"));
        }
    }

    return steps;
}

std::string WebEnvironmentManager::failureReason(const SetupStep& step) {
    if (step.skipped) return step.skipReason;
    const std::string& out = step.result.output;
    const size_t timedOut = out.find("command timed out after ");
    if (step.result.timed_out || timedOut != std::string::npos) {
        std::smatch m;
        static const std::regex seconds("command timed out after (\\d+) seconds");
        const std::string tail = timedOut == std::string::npos ? "" : out.substr(timedOut, 64);
        return std::regex_search(tail, m, seconds) ? "Zeitlimit erreicht (" + m[1].str() + " s), Prozessgruppe beendet"
                                                   : "Zeitlimit erreicht, Prozessgruppe beendet";
    }

    // last line that names the problem, otherwise the last non-empty line
    std::string lastError, lastLine;
    std::istringstream lines(out);
    for (std::string line; std::getline(lines, line);) {
        line = trim(line);
        if (line.empty()) continue;
        lastLine = line;
        std::string lower = line;
        std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
        if (lower.find("error") != std::string::npos || lower.find("not found") != std::string::npos
            || lower.find("not installed") != std::string::npos || lower.find("missing") != std::string::npos) {
            lastError = line;
        }
    }
    std::string reason = !lastError.empty() ? lastError : !lastLine.empty() ? lastLine
                         : "exit code " + std::to_string(step.result.exit_code);
    if (reason.size() > 160) reason = utf8_safe_truncate(reason, 157) + "...";
    return reason;
}

void WebEnvironmentManager::printSetupProblems(const std::vector<SetupStep>& steps) {
    std::vector<const SetupStep*> failed;
    for (const auto& s : steps) {
        if (!s.ok()) failed.push_back(&s);
    }
    if (failed.empty()) return;

    std::cout << "\n╔══════════════════════════════════════════════════════════╗\n";
    std::cout << "║  SETUP UNVOLLSTÄNDIG - Projekt nicht ganz gebaut         ║\n";
    std::cout << "╚══════════════════════════════════════════════════════════╝\n";
    std::cout << "Was fehlt (einmal versucht, kein weiterer Versuch):\n";
    for (const auto* s : failed) {
        std::cout << "  ✗ " << s->name << ": " << failureReason(*s) << "\n";
    }
    std::cout << "Das Debugging läuft ohne diese Abhängigkeiten weiter; Prüfungen, die sie brauchen,\n"
                 "werden übersprungen. Fehlende Tools selbst installieren oder mit --auto-install starten.\n\n";
}

std::vector<SetupStep> WebEnvironmentManager::setupComponents(const std::string& projectPath,
                                                              const std::vector<Component>& components) {
    std::vector<SetupStep> steps;
    // run_capture streamt die Ausgabe schon live; nur nicht gestreamte Schritte (printOutput) hier ausgeben
    // Stages run one after the other (infrastructure -> backend -> frontend): the first failing
    // step stops everything that depends on it.
    std::string failedStep, failedOutput;
    auto add = [&](const SetupStep& s, bool printOutput = false) {
        steps.push_back(s);
        if (!s.ok() && failedStep.empty()) {
            failedStep = s.name;
            failedOutput = s.result.output.size() > 4000 ? s.result.output.substr(s.result.output.size() - 4000) : s.result.output;
        }
        std::cout << (s.ok() ? "✓ " : "✗ ") << s.name << "\n";
        if (!s.ok() && printOutput) std::cout << s.result.output << "\n";
        return s.ok();
    };
    auto dirOf = [&](const Component& c) { return (fs::path(projectPath) / c.path).lexically_normal(); };
    auto fixedStep = [](const std::string& name, const std::string& command, bool ok, const std::string& output) {
        SetupStep s;
        s.name = name;
        s.command = command;
        s.result.exit_code = ok ? 0 : 1;
        s.result.output = output;
        return s;
    };

    std::cout << "\n╔══════════════════════════════════════════════════════════╗\n";
    std::cout << "║  PROJECT SETUP (Infrastructure / Backend / Frontend)     ║\n";
    std::cout << "╚══════════════════════════════════════════════════════════╝\n";

    // Not built because a step before it failed. Failed, with the output of that step (so its
    // environment problems still show up in the analysis of the dependent component).
    auto skip = [&](const std::string& name, const fs::path& dir) {
        SetupStep s = fixedStep(name + ": nicht gebaut (abhängig von '" + failedStep + "')", "", false,
                                "Übersprungen: '" + failedStep + "' ist fehlgeschlagen.\n" + failedOutput);
        s.dir = dir.string();
        add(s);
    };

    // Infrastruktur (db / queue / search / storage / proxy): pro Compose-Ordner nur diese Dienste
    // starten, nicht die eigenen Anwendungs-Container (die werden lokal gebaut und gestartet).
    auto isInfra = [](const Component& c) {
        return c.build == "docker" && !c.service.empty() && c.role != "app";
    };
    std::set<std::string> composeDirs;
    for (const auto& c : components) {
        if (!isInfra(c) || !composeDirs.insert(c.path).second) continue;
        const std::string dir = dirOf(c).string();
        std::vector<std::string> services;
        for (const auto& d : components) {
            if (isInfra(d) && d.path == c.path && std::find(services.begin(), services.end(), d.service) == services.end())
                services.push_back(d.service);
        }
        std::string list, quoted;
        bool waitHealthy = false;   // --wait only pays off when a started service has a healthcheck
        for (const auto& s : services) { list += (list.empty() ? "" : ", ") + s; quoted += " " + ShellQuote::quote(s); }
        for (const auto& d : components) waitHealthy = waitHealthy || (isInfra(d) && d.path == c.path && d.healthcheck);

        const std::string running = readCommandOutput("cd " + ShellQuote::quote(dir)
            + " && docker compose ps --status running --format '{{.Service}}' 2>/dev/null");
        std::istringstream runningLines(running);
        std::set<std::string> runningServices;
        for (std::string line; std::getline(runningLines, line);) runningServices.insert(trim(line));
        const bool allRunning = std::all_of(services.begin(), services.end(),
                                            [&](const std::string& s) { return runningServices.count(s) > 0; });
        if (allRunning) {
            add(fixedStep("infra " + c.path + ": läuft bereits (" + list + ")", "docker compose ps", true, running));
        } else {
            add(runStep("infra " + c.path + ": docker compose up (" + list + ")", dir,
                        std::string("docker compose up -d ") + (waitHealthy ? "--wait " : "") + "--no-deps" + quoted));
        }
    }

    for (const auto& c : components) {
        if (c.role != "backend") continue;
        const fs::path dir = dirOf(c);
        const bool maven = c.build == "maven";
        const std::string wrapper = maven ? "mvnw" : "gradlew";
        // Gradle: gradlew only works together with gradle/wrapper/gradle-wrapper.jar, else use gradle
        const bool hasWrapper = fs::exists(dir / wrapper) && (maven || fs::exists(dir / "gradle/wrapper/gradle-wrapper.jar"));

        // Untermodul ohne eigenen Wrapper baut der Eltern-Build mit
        const bool parentBuilds = std::any_of(components.begin(), components.end(), [&](const Component& p) {
            return &p != &c && p.role == "backend" && (p.path == "." || c.path.rfind(p.path + "/", 0) == 0);
        });
        if (parentBuilds && !hasWrapper) continue;
        if (!failedStep.empty()) { skip("backend " + c.path, dir); continue; }

        // c.version ist "java 17" bzw. "java 1.8"; nie das System-Java nehmen
        const std::string version = normalizeJdkVersion(c.version.rfind("java ", 0) == 0 ? c.version.substr(5) : "");
        const std::string home = jdkHome(version);
        if (!add(fixedStep("backend " + c.path + ": JDK " + version, "ls /usr/lib/jvm", !home.empty(),
                           home.empty() ? jdkMissing(version) : home), true)) {
            continue;
        }
        const std::string javaEnv = javaEnvFor(home);

        std::string tool = maven ? "mvn" : "gradle";
        if (hasWrapper) {
            tool = "chmod +x " + wrapper + " && ./" + wrapper;
        } else if (!commandExists(tool)) {
            aptInstall({maven ? "maven" : "gradle"});
        }
        add(runStep("backend " + c.path + ": " + c.build + " build", dir.string(),
                    javaEnv + (maven ? tool + " -B package -DskipTests"
                   : (hasWrapper ? tool + " --stop >/dev/null 2>&1; " : "") + tool + " build -x test -Dorg.gradle.java.home=" + ShellQuote::quote(home))));
    }

    for (const auto& c : components) {
        if (c.role != "frontend") continue;
        const std::string dir = dirOf(c).string();
        if (!failedStep.empty()) { skip("frontend " + c.path, dir); continue; }
        if (!ensureNode(dir)) std::cerr << "Could not install Node.js\n";

        // npm ci braucht ein Lockfile
        const std::string install = fs::exists(fs::path(dir) / "package-lock.json") ? "npm ci" : "npm install";
        if (add(runStep("frontend " + c.path + ": " + install, dir, install))) {
            add(runStep("frontend " + c.path + ": npm run build", dir, "npm run build"));
        }
    }

    return steps;
}

void WebEnvironmentManager::printSummary(const std::vector<SetupStep>& steps, const std::string& title) {
    std::cout << "\n════════════════════════════════════════════════════════════\n";
    std::cout << title << "\n";
    for (const auto& s : steps) {
        std::cout << "  " << (s.ok() ? "✓ " : s.skipped ? "– " : "✗ ") << s.name;
        if (s.skipped) std::cout << "  (skipped: " << s.skipReason << ")";
        else if (!s.ok()) std::cout << "  (exit code " << s.result.exit_code << ")";
        std::cout << "\n";
    }
    std::cout << "════════════════════════════════════════════════════════════\n";
}

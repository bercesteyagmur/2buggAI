#include "LanguageDetector.h"

#include "FileCollector.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <regex>
#include <set>
#include <sstream>

bool LanguageDetector::endsWith(const std::string& str, const std::string& suffix) {
    return str.size() >= suffix.size() &&
           str.compare(str.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string LanguageDetector::languageOf(const std::string& path) {
    static const std::map<std::string, std::string> languages = {
        {".c", "c"}, {".h", "c"},
        {".cpp", "cpp"}, {".cc", "cpp"}, {".cxx", "cpp"}, {".hpp", "cpp"}, {".hh", "cpp"},
        {".java", "java"}, {".kt", "kotlin"}, {".kts", "kotlin"},
        {".py", "python"},
        {".js", "javascript"}, {".mjs", "javascript"}, {".cjs", "javascript"}, {".jsx", "javascript"},
        {".ts", "typescript"}, {".tsx", "typescript"},
        {".vue", "vue"},
        {".php", "php"},
        {".twig", "twig"},
        {".sql", "sql"},
        {".go", "go"},
        {".rb", "ruby"},
        {".cs", "csharp"},
        {".rs", "rust"},
    };

    std::string filename = std::filesystem::path(path).filename().string();

    if (filename.size() > 10 && filename.compare(filename.size() - 10, 10, ".blade.php") == 0) {
        return "blade";
    }

    auto it = languages.find(std::filesystem::path(path).extension().string());
    return it == languages.end() ? "" : it->second;
}

std::map<std::string, int> LanguageDetector::detectAll(const std::vector<std::string>& files) {
    std::map<std::string, int> counts;

    for (const auto& f : files) {
        std::string lang = languageOf(f);
        if (!lang.empty()) {
            counts[lang]++;
        }
    }

    return counts;
}

std::string LanguageDetector::detect(const std::vector<std::string>& files) {
    bool hasC = false;
    bool hasCpp = false;
    bool hasJava = false;
    bool hasPython = false;

    for (const auto& f : files) {
        if (endsWith(f, ".c")) {
            hasC = true;
        }

        if (endsWith(f, ".cpp") || endsWith(f, ".cc")) {
            hasCpp = true;
        }
        // Kotlin runs on the JVM: same build and run flow as Java (Maven/Gradle, java -jar)
        if (endsWith(f, ".java") || endsWith(f, ".kt") || endsWith(f, ".kts")) {
             hasJava = true;
        }
        if (endsWith(f, ".py")) {
            hasPython = true;
        }
    }
    if (hasJava && !hasCpp) return "java";
    if (hasC) return "c";
    if (hasCpp) return "cpp";
    if (hasPython) return "python";

    return "unknown";
}

static std::string readText(const std::filesystem::path& p) {
    std::ifstream in(p);
    std::stringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

static std::string firstCapture(const std::string& text, const std::vector<std::string>& patterns) {
    for (const auto& pattern : patterns) {
        std::smatch m;
        if (std::regex_search(text, m, std::regex(pattern))) return m[1];
    }
    return "";
}

// Services of a compose file (no YAML library: the "services:" block by indentation).
// Infrastructure images become db / queue / search / storage / proxy components, a service with
// "build:" (or named app / webui / worker) is the project's own application ("app"). A service that
// depends_on an application service, directly or through other services ("ready", init and wait
// helpers), is not infrastructure: starting it would start the application too. Other services
// are ignored.
namespace {
struct ComposeService {
    std::string name, image;
    bool build = false, healthcheck = false;
    std::vector<std::string> dependsOn;
};

std::string unquote(std::string v) {
    const size_t hash = v.find(" #");
    if (hash != std::string::npos) v.resize(hash);
    while (!v.empty() && (v.back() == ' ' || v.back() == '\r' || v.back() == '"' || v.back() == '\'')) v.pop_back();
    while (!v.empty() && (v.front() == ' ' || v.front() == '"' || v.front() == '\'')) v.erase(0, 1);
    return v;
}

bool appLikeName(const std::string& n) {
    return n == "app" || n == "webui" || n == "web-ui" || n == "worker"
        || (n.size() > 6 && n.compare(n.size() - 6, 6, "worker") == 0);
}

std::vector<ComposeService> parseCompose(const std::string& text) {
    std::vector<ComposeService> out;
    std::istringstream in(text);
    bool inServices = false, inDepends = false;
    size_t serviceIndent = 0, propIndent = 0, dependsChildIndent = 0;
    bool open = false;
    ComposeService cur;
    auto flush = [&] {
        if (open) out.push_back(cur);
        cur = ComposeService{};
        open = inDepends = false;
        propIndent = dependsChildIndent = 0;
    };
    auto addDepends = [&](const std::string& v) { const std::string d = unquote(v); if (!d.empty()) cur.dependsOn.push_back(d); };
    for (std::string line; std::getline(in, line);) {
        const size_t indent = line.find_first_not_of(" \t");
        if (indent == std::string::npos || line[indent] == '#') continue;
        const std::string body = line.substr(indent);
        if (indent == 0) {
            flush();
            inServices = body.rfind("services:", 0) == 0;
            serviceIndent = 0;
            continue;
        }
        if (!inServices) continue;
        if (serviceIndent == 0) serviceIndent = indent;
        if (indent == serviceIndent) {
            flush();
            const size_t colon = body.find(':');
            if (colon != std::string::npos) { cur.name = unquote(body.substr(0, colon)); open = true; }
            continue;
        }
        if (!open) continue;
        if (propIndent == 0) propIndent = indent;
        if (indent <= propIndent) {
            if (inDepends && body.rfind("- ", 0) == 0) { addDepends(body.substr(2)); continue; }   // list at the key's indent
            inDepends = false;
            if (body.rfind("image:", 0) == 0) cur.image = unquote(body.substr(6));
            else if (body.rfind("build:", 0) == 0) cur.build = true;
            else if (body.rfind("healthcheck:", 0) == 0) cur.healthcheck = true;
            else if (body.rfind("depends_on:", 0) == 0) {
                const std::string rest = unquote(body.substr(11));
                inDepends = true;
                dependsChildIndent = 0;
                if (!rest.empty() && rest.front() == '[') {          // depends_on: [db, app]
                    std::string item;
                    for (char c : rest.substr(1)) {
                        if (c == ',' || c == ']') { addDepends(item); item.clear(); } else item += c;
                    }
                    inDepends = false;
                }
            }
        } else if (inDepends) {
            if (dependsChildIndent == 0) dependsChildIndent = indent;
            if (body.rfind("- ", 0) == 0) addDepends(body.substr(2));     // - db
            else if (indent == dependsChildIndent) {                        // db:  (condition: below)
                const size_t colon = body.find(':');
                if (colon != std::string::npos) addDepends(body.substr(0, colon));
            }
        }
    }
    flush();
    return out;
}

std::vector<Component> composeServices(const std::string& text) {
    static const std::vector<std::pair<std::string, std::string>> infra = {
        {"postgres", "db"}, {"mysql", "db"}, {"redis", "db"}, {"elasticsearch", "search"},
        {"rabbitmq", "queue"}, {"minio", "storage"}, {"nginx", "proxy"}};
    const std::vector<ComposeService> services = parseCompose(text);

    std::set<std::string> apps;
    for (const auto& s : services) if (s.build || appLikeName(s.name)) apps.insert(s.name);
    auto reachesApp = [&](const std::string& start) {
        std::set<std::string> seen;
        std::vector<std::string> todo = {start};
        while (!todo.empty()) {
            const std::string n = todo.back();
            todo.pop_back();
            for (const auto& s : services) {
                if (s.name != n) continue;
                for (const auto& d : s.dependsOn) {
                    if (apps.count(d)) return true;
                    if (seen.insert(d).second) todo.push_back(d);
                }
            }
        }
        return false;
    };

    std::vector<Component> out;
    for (const auto& s : services) {
        if (apps.count(s.name)) {
            Component c{"", "app", {}, "docker", s.name, "", s.name};
            out.push_back(c);
            continue;
        }
        if (reachesApp(s.name)) continue;                               // helper of the application, not infrastructure
        std::string lowered = s.image;
        std::transform(lowered.begin(), lowered.end(), lowered.begin(), ::tolower);
        for (const auto& [kind, role] : infra) {
            if (lowered.find(kind) == std::string::npos) continue;
            const size_t colon = lowered.rfind(':');
            const bool tagged = colon != std::string::npos && lowered.find('/', colon) == std::string::npos;
            Component c{"", role, {}, "docker", kind, tagged ? lowered.substr(colon + 1) : "", s.name};
            c.healthcheck = s.healthcheck;
            out.push_back(c);
            break;
        }
    }
    return out;
}
} // namespace

std::vector<Component> LanguageDetector::detectComponents(const std::string& root) {
    namespace fs = std::filesystem;
    std::vector<Component> components;
    if (!fs::is_directory(root)) return components;

    std::map<fs::path, std::set<std::string>> filesByDir;  // relativer Ordner -> Dateinamen
    std::vector<fs::path> sources;
    for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied);
         it != fs::recursive_directory_iterator(); ++it) {
        fs::path rel = it->path().lexically_relative(root);
        if (FileCollector::isBuildDirectory(rel.string())) {
            if (it->is_directory()) it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file()) continue;
        filesByDir[rel.parent_path()].insert(rel.filename().string());
        // build.gradle.kts / settings.gradle.kts are build scripts, not Kotlin sources of the component
        if (!languageOf(rel.string()).empty() && rel.string().find(".gradle.kts") == std::string::npos) sources.push_back(rel);
    }

    for (const auto& [dir, names] : filesByDir) {
        auto has = [&](const std::string& n) { return names.count(n) > 0; };
        const fs::path abs = fs::path(root) / dir;
        const std::string path = dir.empty() ? "." : dir.string();

        // Backend: jedes Verzeichnis mit Build-Datei ist ein (ggf. verschachteltes) Modul
        if (has("pom.xml") || has("build.gradle") || has("build.gradle.kts")) {
            const bool maven = has("pom.xml");
            const std::string text = readText(abs / (maven ? "pom.xml" : has("build.gradle.kts") ? "build.gradle.kts" : "build.gradle"));
            std::string java = maven
                ? firstCapture(text, {R"(<java\.version>\s*([\w.]+))", R"(<maven\.compiler\.release>\s*([\w.]+))",
                                      R"(<release>\s*([\w.]+))", R"(<maven\.compiler\.source>\s*([\w.]+))"})
                : firstCapture(text, {R"(JavaLanguageVersion\.of\(\s*(\d+))", R"(jvmToolchain\(\s*(\d+))",
                                      R"(JavaVersion\.VERSION_([\d_]+))",
                                      R"(sourceCompatibility\s*=\s*['"]?([\d.]+))", R"(jvmTarget\s*=\s*['"]?([\d.]+))"});
            std::replace(java.begin(), java.end(), '_', '.');
            components.push_back({path, "backend", {}, maven ? "maven" : "gradle",
                                  (text.find("spring-boot") != std::string::npos
                                   || text.find("org.springframework.boot") != std::string::npos) ? "spring-boot" : "",
                                  java.empty() ? "" : "java " + java, ""});
        }

        if (has("package.json")) {
            const std::string pkg = readText(abs / "package.json");
            const std::string ng = firstCapture(pkg, {R"("@angular/core"\s*:\s*"([^"]+))"});
            const std::string react = firstCapture(pkg, {R"("react"\s*:\s*"([^"]+))"});
            const bool angular = has("angular.json") || !ng.empty();
            components.push_back({path, (angular || !react.empty()) ? "frontend" : "node", {}, "npm",
                                  angular ? "angular" : react.empty() ? "" : "react", angular ? ng : react, ""});
        }

        for (const char* compose : {"compose.yml", "compose.yaml", "docker-compose.yml", "docker-compose.yaml"}) {
            if (!has(compose)) continue;
            for (auto& c : composeServices(readText(abs / compose))) {
                c.path = path;
                components.push_back(c);
            }
        }
    }

    // Quelldateien dem tiefsten Backend/Frontend zuordnen; übrige .sql gehören zur DB
    std::map<std::string, int> looseSql;
    for (const auto& file : sources) {
        Component* owner = nullptr;
        for (auto& c : components) {
            const bool inside = c.path == "." || file.string().rfind(c.path + "/", 0) == 0;
            if ((c.role == "backend" || c.role == "frontend" || c.role == "node") && inside && (!owner || c.path.size() > owner->path.size())) owner = &c;
        }
        const std::string lang = languageOf(file.string());
        if (owner) owner->languages[lang]++;
        else if (lang == "sql") looseSql[file.parent_path().empty() ? "." : file.parent_path().string()]++;
    }

    const bool composeDb = std::any_of(components.begin(), components.end(), [](const Component& c) { return c.role == "db"; });
    for (const auto& [dir, count] : looseSql) {
        // shortcut: bei mehreren DB-Services bekommt jeder alle losen .sql, erst bei Bedarf per Pfad zuordnen
        if (composeDb) {
            for (auto& c : components) if (c.role == "db") c.languages["sql"] += count;
        } else {
            components.push_back({dir, "db", {{"sql", count}}, "", "", "", ""});
        }
    }
    return components;
}

void LanguageDetector::printComponentTable(const std::vector<Component>& components) {
    std::vector<std::array<std::string, 6>> rows = {{"PATH", "ROLE", "LANGUAGES", "BUILD", "FRAMEWORK", "VERSION"}};
    for (const auto& c : components) {
        std::string langs;
        for (const auto& [lang, count] : c.languages) langs += (langs.empty() ? "" : " ") + lang + ":" + std::to_string(count);
        rows.push_back({c.path, c.role, langs.empty() ? "-" : langs, c.build.empty() ? "-" : c.build,
                        c.framework.empty() ? "-" : c.framework, c.version.empty() ? "-" : c.version});
    }

    std::array<size_t, 6> width{};
    for (const auto& r : rows) for (size_t i = 0; i < r.size(); ++i) width[i] = std::max(width[i], r[i].size());

    std::cout << "\n[COMPONENTS]\n";
    for (const auto& r : rows) {
        for (size_t i = 0; i < r.size(); ++i) {
            std::cout << std::left << std::setw(static_cast<int>(width[i])) << r[i] << (i + 1 < r.size() ? " | " : "\n");
        }
    }
    if (components.empty()) std::cout << "(keine Komponenten erkannt)\n";
    std::cout << "\n";
}

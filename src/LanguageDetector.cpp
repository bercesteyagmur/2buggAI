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
        {".java", "java"}, {".kt", "kotlin"},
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
        if (endsWith(f, ".java")) {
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
        if (!languageOf(rel.string()).empty()) sources.push_back(rel);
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
                : firstCapture(text, {R"(JavaLanguageVersion\.of\(\s*(\d+))", R"(JavaVersion\.VERSION_([\d_]+))",
                                      R"(sourceCompatibility\s*=\s*['"]?([\d.]+))", R"(jvmTarget\s*=\s*['"]?([\d.]+))"});
            std::replace(java.begin(), java.end(), '_', '.');
            components.push_back({path, "backend", {}, maven ? "maven" : "gradle",
                                  text.find("spring-boot") != std::string::npos ? "spring-boot" : "",
                                  java.empty() ? "" : "java " + java});
        }

        if (has("package.json")) {
            const std::string pkg = readText(abs / "package.json");
            const std::string ng = firstCapture(pkg, {R"("@angular/core"\s*:\s*"([^"]+))"});
            const std::string react = firstCapture(pkg, {R"("react"\s*:\s*"([^"]+))"});
            const bool angular = has("angular.json") || !ng.empty();
            components.push_back({path, (angular || !react.empty()) ? "frontend" : "node", {}, "npm",
                                  angular ? "angular" : react.empty() ? "" : "react", angular ? ng : react});
        }

        for (const char* compose : {"compose.yml", "compose.yaml", "docker-compose.yml", "docker-compose.yaml"}) {
            if (!has(compose)) continue;
            const std::string text = readText(abs / compose);
            static const std::regex image(R"(image:\s*['"]?[\w./-]*?(postgres|mysql)[\w./-]*(?::([\w.-]+))?)");
            for (auto m = std::sregex_iterator(text.begin(), text.end(), image); m != std::sregex_iterator(); ++m) {
                components.push_back({path, "db", {}, "docker", (*m)[1], (*m)[2]});
            }
        }
    }

    // Quelldateien dem tiefsten Backend/Frontend zuordnen; übrige .sql gehören zur DB
    std::map<std::string, int> looseSql;
    for (const auto& file : sources) {
        Component* owner = nullptr;
        for (auto& c : components) {
            const bool inside = c.path == "." || file.string().rfind(c.path + "/", 0) == 0;
            if (c.role != "db" && inside && (!owner || c.path.size() > owner->path.size())) owner = &c;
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
            components.push_back({dir, "db", {{"sql", count}}, "", "", ""});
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

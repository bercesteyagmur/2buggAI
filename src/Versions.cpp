#include "Versions.h"
#include "ProcessRunner.h"
#include "ShellQuote.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <sstream>

namespace fs = std::filesystem;

namespace {

std::string readFile(const fs::path& p) {
    std::ifstream in(p);
    std::stringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

std::string trim(const std::string& s) {
    const size_t start = s.find_first_not_of(" \t\r\n\"'");
    const size_t end = s.find_last_not_of(" \t\r\n\"'");
    return start == std::string::npos ? "" : s.substr(start, end - start + 1);
}

// Folders from the file's folder up to the project root (both inclusive).
std::vector<fs::path> foldersUp(const std::string& projectRoot, const std::string& relativeFile) {
    std::vector<fs::path> out;
    const fs::path root = fs::path(projectRoot).lexically_normal();
    fs::path dir = (root / relativeFile).lexically_normal().parent_path();
    for (int guard = 0; guard < 64; ++guard) {
        out.push_back(dir);
        if (dir == root || !dir.has_parent_path() || dir.parent_path() == dir) break;
        const std::string d = dir.generic_string(), r = root.generic_string();
        if (d.size() <= r.size()) break;
        dir = dir.parent_path();
    }
    if (out.empty() || out.back() != root) out.push_back(root);
    return out;
}

// value of `requires-python = "..."` in a pyproject.toml
std::string requiresPython(const std::string& pyproject) {
    static const std::regex re(R"re(^\s*requires-python\s*=\s*["']([^"']*)["'])re", std::regex::multiline);
    std::smatch m;
    return std::regex_search(pyproject, m, re) ? m[1].str() : "";
}

} // namespace

namespace Versions {

LangVersion parse(const std::string& text) {
    static const std::regex re(R"((\d+)(?:\.(\d+))?)");
    std::smatch m;
    LangVersion v;
    if (std::regex_search(text, m, re)) {
        try {
            v.major = std::stoi(m[1].str());
            v.minor = m[2].matched ? std::stoi(m[2].str()) : 0;
        } catch (...) {
            v = {};
        }
    }
    return v;
}

LangVersion minimumOf(const std::string& constraint) {
    // the first lower bound: >=, ~=, ==, ^, ~, >, or a bare version
    static const std::regex re(R"((>=|~=|==|\^|~|>|^|[\s,|])\s*v?(\d+(?:\.\d+)?))");
    std::string rest = constraint;
    std::smatch m;
    while (std::regex_search(rest, m, re)) {
        const std::string op = m[1].str();
        const size_t pos = static_cast<size_t>(m.position(0));
        const bool upperBound = pos > 0 && (rest[pos - 1] == '<' || rest[pos - 1] == '!');
        if (!upperBound && op.find('<') == std::string::npos) {
            LangVersion v = parse(m[2].str());
            if (op == ">" && v.known()) v.minor += 1;   // ">3.9" -> at least 3.10
            return v;
        }
        rest = m.suffix().str();
    }
    return {};
}

LangVersion ofExecutable(const std::string& executable) {
    static std::map<std::string, LangVersion> cache;
    auto it = cache.find(executable);
    if (it != cache.end()) return it->second;
    RunOptions options;
    options.echo = false;
    options.timeoutSec = 10;
    LangVersion v;
    const bool bareName = executable.find_first_of("/ '\"$") == std::string::npos;
    const RunResult r = run_process((bareName ? executable : ShellQuote::quote(executable)) + " --version 2>&1", options);
    if (r.exit_code == 0) v = parse(r.output);
    cache[executable] = v;
    return v;
}

LangVersion localPython() { return ofExecutable("python3"); }
LangVersion localNode() { return ofExecutable("node"); }

LangVersion requiredPython(const std::string& projectRoot, const std::string& relativeFile) {
    for (const auto& dir : foldersUp(projectRoot, relativeFile)) {
        if (fs::exists(dir / "pyproject.toml")) {
            const std::string req = requiresPython(readFile(dir / "pyproject.toml"));
            if (!req.empty()) {
                const LangVersion v = minimumOf(req);
                if (v.known()) return v;
            }
        }
        if (fs::exists(dir / ".python-version")) {
            const LangVersion v = parse(trim(readFile(dir / ".python-version")));
            if (v.known()) return v;
        }
    }
    return {};
}

LangVersion requiredNode(const std::string& projectRoot, const std::string& relativeFile) {
    for (const auto& dir : foldersUp(projectRoot, relativeFile)) {
        if (fs::exists(dir / "package.json")) {
            const auto pkg = nlohmann::json::parse(readFile(dir / "package.json"), nullptr, false);
            if (pkg.is_object() && pkg.contains("engines") && pkg["engines"].is_object()
                && pkg["engines"].contains("node") && pkg["engines"]["node"].is_string()) {
                const LangVersion v = minimumOf(pkg["engines"]["node"].get<std::string>());
                if (v.known()) return v;
            }
        }
        if (fs::exists(dir / ".nvmrc")) {
            const LangVersion v = parse(trim(readFile(dir / ".nvmrc")));
            if (v.known()) return v;
        }
    }
    return {};
}

std::string pythonOfCommand(const std::string& command) {
    std::string first;
    if (!command.empty() && command[0] == '\'') {
        const size_t end = command.find('\'', 1);
        if (end == std::string::npos) return "";
        first = command.substr(1, end - 1);
    } else {
        first = command.substr(0, command.find(' '));
    }
    const std::string name = fs::path(first).filename().string();
    if (name.rfind("python", 0) != 0) return "";
    return first;
}

} // namespace Versions

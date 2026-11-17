#include "FileCollector.h"
#include "LanguageDetector.h"
#include <filesystem>
#include <fstream>
#include <sstream>
#include <algorithm>

namespace fs = std::filesystem;

bool FileCollector::isSourceFile(const std::string& path) {
    return !LanguageDetector::languageOf(path).empty();
}

bool FileCollector::isJavaProjectType(const std::string& path) {
    std::string filename = std::filesystem::path(path).filename().string();
    return filename == "pom.xml"
        || filename == "build.xml"
        || filename == "build.gradle"
        || filename == "build.gradle.kts"
        || filename == "settings.gradle"
        || filename == "settings.gradle.kts";
}

bool FileCollector::isBuildDirectory(const std::string& path) {
    fs::path p(path);

    for (const auto& part : p) {
        std::string s = part.string();

        if (s == "build" || s == ".venv" || s == "venv" || s == "site-packages") {
            return true;
        }

        if (s == "node_modules" || s == "vendor" || s == "bower_components"
            || s == "dist" || s == "target" || s == "coverage"
            || s == ".git" || s == ".idea" || s == ".yarn" || s == ".next" || s == ".nuxt"
            || s == "__pycache__" || s == ".angular" || s == ".gradle") {
            return true;
        }

        if (s.rfind("cmake-build", 0) == 0) {
            return true;
        }
    }

    return false;
}

std::vector<std::string> FileCollector::collectSourceFiles(const std::string& path, bool recursive) {
    std::vector<std::string> files;

    if (recursive) {
        for (auto it = fs::recursive_directory_iterator(path); it != fs::recursive_directory_iterator(); ++it) {
            const auto& entry = *it;
            std::string pathStr = entry.path().lexically_relative(path).string();
            if (isBuildDirectory(pathStr)) {
                if (entry.is_directory()) {
                    it.disable_recursion_pending();
                }
                continue;
            }

            if (entry.is_regular_file()
                && (isSourceFile(entry.path().string()) || isJavaProjectType(entry.path().string()))) {
                files.push_back(entry.path().string());
            }
        }
    } else {
        for (const auto& entry : fs::directory_iterator(path)) {
            if (entry.is_regular_file()
                && (isSourceFile(entry.path().string()) || isJavaProjectType(entry.path().string()))) {
                files.push_back(entry.path().string());
            }
        }
    }

    std::sort(files.begin(), files.end());
    return files;
}

std::string FileCollector::readSourceCode(const std::string& path) {
    std::ifstream file(path);
    if (!file) return "[ERROR: Could not read file]";

    std::stringstream buffer;
    buffer << file.rdbuf();
    return buffer.str();
}

int FileCollector::countLines(const std::string& filePath) {
    std::ifstream file(filePath);
    if (!file) return 0;

    return std::count(
        std::istreambuf_iterator<char>(file),
        std::istreambuf_iterator<char>(),
        '\n'
    );
}

std::string FileCollector::collectSourceCode(const std::vector<std::string>& files) {
    std::stringstream collected;

    for (const auto& file : files) {
        collected << "===== FILE: " << file << " =====\n";
        collected << readSourceCode(file) << "\n\n";
    }

    return collected.str();
}

std::vector<std::string> FileCollector::collectIncludeDirs(const std::string& path, bool recursive) {
    std::vector<std::string> includeDirs;

    auto process = [&](const fs::path& p) {
        std::string ext = p.extension().string();

        if (ext == ".h" || ext == ".hpp") {
            std::string dir = p.parent_path().string();

            if (std::find(includeDirs.begin(), includeDirs.end(), dir) == includeDirs.end()) {
                includeDirs.push_back(dir);
            }
        }
    };

    if (recursive) {
        for (auto it = fs::recursive_directory_iterator(path); it != fs::recursive_directory_iterator(); ++it) {
            const auto& entry = *it;
            std::string pathStr = entry.path().lexically_relative(path).string();

            if (isBuildDirectory(pathStr)) {
                if (entry.is_directory()) {
                    it.disable_recursion_pending();
                }
                continue;
            }

            if (entry.is_regular_file()) {
                process(entry.path());
            }
        }
    } else {
        for (const auto& entry : fs::directory_iterator(path)) {
            if (entry.is_regular_file()) {
                process(entry.path());
            }
        }
    }

    return includeDirs;
}
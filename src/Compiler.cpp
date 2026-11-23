#include "Compiler.h"
#include "ShellQuote.h"
#include "ProcessRunner.h"
#include "WebEnvironmentManager.h"
#include "ErrorDetection.h"

#include <filesystem>
#include <iostream>
#include <unistd.h>
#include <array>
#include <regex>
#include <fstream>
#include <sstream>

static std::string detectJavaVersion(const std::string& content) {

    std::regex versionRegex(R"(VERSION_(?:1_)?(\d+))");
    std::smatch match;

    if (std::regex_search(content, match, versionRegex)) {
        return match[1];
    }

    std::regex toolchainRegex(R"((?:JavaLanguageVersion\.of|jvmToolchain)\(\s*(\d+))");

    if (std::regex_search(content, match, toolchainRegex)) {
        return match[1];
    }

    std::regex sourceRegex(
        R"(sourceCompatibility\s*=\s*['"]?(?:1\.)?(\d+))");

    if (std::regex_search(content, match, sourceRegex)) {
        return match[1];
    }

    std::regex mavenRegex(
        R"(<(?:java\.version|maven\.compiler\.(?:release|source)|release)>\s*(?:1\.)?(\d+))");

    if (std::regex_search(content, match, mavenRegex)) {
        return match[1];
    }

    return "";
}

static std::string detectGradleVersion(const std::string& projectPath) {

    namespace fs = std::filesystem;

    for (const auto& entry :
         fs::recursive_directory_iterator(projectPath)) {

        if (!entry.is_regular_file()) {
            continue;
        }

        if (entry.path().filename() ==
            "gradle-wrapper.properties") {

            std::ifstream file(entry.path());

            if (!file) {
                continue;
            }

            std::stringstream buffer;
            buffer << file.rdbuf();

            std::string content =
                buffer.str();

            std::regex gradleRegex(
                R"(gradle-(\d+(\.\d+)*)-(?:bin|all))");

            std::smatch match;

            if (std::regex_search(content,
                                  match,
                                  gradleRegex)) {

                return match[1];
                                  }
            }
         }

    // fallback heuristic
    for (const auto& entry :
         fs::recursive_directory_iterator(projectPath)) {

        if (!entry.is_regular_file()) {
            continue;
        }

        if (entry.path().filename() == "build.gradle"
            || entry.path().filename() == "build.gradle.kts") {

            std::ifstream file(entry.path());

            if (!file) {
                continue;
            }

            std::stringstream buffer;
            buffer << file.rdbuf();

            std::string content =
                buffer.str();

            if (content.find("platform(")
                != std::string::npos) {

                return "7.6";
                }

            if (content.find("toolchain")
                != std::string::npos) {

                return "7.6";
                }
            }
         }

    return "4.4.1";
}

static std::string getCompatibleJavaVersion(
    const std::string& gradleVersion) {

    if (gradleVersion.starts_with("4.")) {
        return "8";
    }

    if (gradleVersion.starts_with("5.")) {
        return "11";
    }

    if (gradleVersion.starts_with("6.")) {
        return "11";
    }

    if (gradleVersion.starts_with("7.")) {
        return "17";
    }

    return "21";
}

static std::string ensureGradleInstalled(
    const std::string& version) {

    std::string gradlePath =
        "/tmp/gradle-" + version;

    std::string executable =
        gradlePath + "/bin/gradle";

    if (std::filesystem::exists(executable)) {

        std::cout << "Gradle "
                  << version
                  << " already installed\n";

        return executable;
    }

    std::cout << "Installing Gradle "
              << version << "...\n";

    if (system("which wget > /dev/null 2>&1") != 0) {

        std::cout << "wget is not installed\n";

        return "gradle";
    }

    if (system("which unzip > /dev/null 2>&1") != 0) {

        std::cout << "unzip is not installed\n";

        return "gradle";
    }

    std::string zipName =
        "gradle-" + version + "-bin.zip";

    std::string downloadUrl =
        "https://services.gradle.org/distributions/"
        + zipName;

    std::string cmd =
        "cd /tmp && "
        "wget -q " + downloadUrl +
        " && unzip -o " + zipName;

    int status = system(cmd.c_str());

    if (status != 0) {

        std::cout << "Gradle installation failed\n";

        return "gradle";
    }

    return executable;
}

static std::string detectRequiredJavaVersion(const std::string& projectPath) {

    namespace fs = std::filesystem;

    for (const auto& entry :
         fs::recursive_directory_iterator(projectPath)) {

        if (!entry.is_regular_file()) {
            continue;
        }

        std::string filename =
            entry.path().filename().string();

        if (filename != "build.gradle" &&
            filename != "build.gradle.kts" &&
            filename != "pom.xml") {

            continue;
            }

        std::ifstream file(entry.path());

        if (!file) {
            continue;
        }

        std::stringstream buffer;
        buffer << file.rdbuf();

        std::string content = buffer.str();

        std::string version =
            detectJavaVersion(content);

        if (!version.empty()) {

            return version;
        }
         }

    return "";
}

std::string Compiler::compileIfNeeded(const std::string& targetPath) {
    namespace fs = std::filesystem;

    if (!fs::exists(targetPath)) {
        //throw std::runtime_error("File does not exist: " + targetPath);
        std::cout << "Compilation failed, continuing with error analysis...\n";
        return "";
    }

    std::string ext = fs::path(targetPath).extension();

    if (ext == ".c" || ext == ".cpp" || ext == ".cc") {
        std::string outFile = "/tmp/buggy_compiled_" + std::to_string(getpid());
        std::string compiler = (ext == ".c") ? "gcc" : "g++";
        std::string compileCmd = compiler + " -g -pthread -o " + ShellQuote::quote(outFile) + " " + ShellQuote::quote(targetPath) + " 2>&1";

        FILE* pipe = popen(compileCmd.c_str(), "r");
        if (!pipe) {
            throw std::runtime_error("Compilation failed");
        }

        std::array<char, 256> buffer;
        std::string output;
        while (fgets(buffer.data(), buffer.size(), pipe)) {
            output += buffer.data();
            std::cout << buffer.data();
        }

        lastCompileOutput = output;

        int status = pclose(pipe);

        if (status != 0) {
           // throw std::runtime_error("Compilation failed");
            std::cout << "Compilation failed, continuing with error analysis...\n";
            return "";
        }

        return outFile;
    }

    return targetPath;
}


std::string Compiler::compileMultiple(
    const std::vector<std::string>& sources,
    const std::vector<std::string>& includeDirs
) {
    if (sources.empty()) return "";

    std::string outFile = "/tmp/buggy_multi_" + std::to_string(getpid());

    bool useCpp = false;

    for (const auto& file : sources) {
        std::string ext = std::filesystem::path(file).extension().string();
        if (ext == ".cpp" || ext == ".cc") {
            useCpp = true;
            break;
        }
    }

    std::string compiler = useCpp ? "g++" : "gcc";

    std::string cmd = compiler + " -g -pthread -o " + ShellQuote::quote(outFile);

    for (const auto& inc : includeDirs) {
        cmd += " -I" + ShellQuote::quote(inc);
    }

    for (const auto& src : sources) {
        std::string ext = std::filesystem::path(src).extension().string();
        if (ext != ".c" && ext != ".cpp" && ext != ".cc" && ext != ".cxx"
            && ext != ".h" && ext != ".hpp" && ext != ".hh") {
            continue;
        }
        cmd += " " + ShellQuote::quote(src);
    }

    cmd += " 2>&1";

    RunResult res = run_capture(cmd);

    lastCompileOutput = res.output;

    if (res.exit_code != 0) {
       // throw std::runtime_error("Multi-file compilation failed");
        std::cout << "Compilation failed, continuing with error analysis...\n";
        return "";
    }

    return outFile;
}

const std::string& Compiler::getLastCompileOutput() const {
    return lastCompileOutput;
}



std::string Compiler::compileJava(const std::vector<std::string>& sources) {
    namespace fs = std::filesystem;

    if (sources.empty()) {
        return "";
    }

    std::string outDir = "/tmp/buggy_java_classes_" + std::to_string(getpid());
    fs::create_directories(outDir);

    std::string cmd = javaCommandPrefix() + "javac -g -d " + ShellQuote::quote(outDir);

    for (const auto& src : sources) {
        std::string ext = fs::path(src).extension().string();

        if (ext == ".java") {
            cmd += " " + ShellQuote::quote(src);
        }
    }

    cmd += " 2>&1";

    RunResult res = run_capture(cmd);
    lastCompileOutput = res.output;

    if (res.exit_code != 0) {
        std::cout << "Java compilation failed, continuing with error analysis...\n";
        return "";
    }

    // find the Java file that contains main()
    std::string mainClass;

    for (const auto& src : sources) {
        std::string ext = fs::path(src).extension().string();

        if (ext != ".java") {
            continue;
        }

        std::ifstream file(src);
        if (!file) {
            continue;
        }

        std::stringstream buffer;
        buffer << file.rdbuf();
        std::string content = buffer.str();

        if (content.find("public static void main") != std::string::npos) {
            mainClass = fs::path(src).stem().string();

            // package detection
            std::string keyword = "package ";
            size_t packagePos = content.find(keyword);

            if (packagePos != std::string::npos) {
                size_t start = packagePos + keyword.size();
                size_t end = content.find(";", start);

                if (end != std::string::npos) {
                    std::string packageName = content.substr(start, end - start);
                    mainClass = packageName + "." + mainClass;
                }
            }

            break;
        }
    }

    if (mainClass.empty()) {
        std::cout << "Java compilation succeeded, but no main method was found.\n";
        return "";
    }

    // Create small executable script:
    // /tmp/buggy_java_run_PID
    std::string runScript = "/tmp/buggy_java_run_" + std::to_string(getpid());

    std::ofstream script(runScript);

    script << "#!/bin/sh\n";
    script << WebEnvironmentManager::javaEnvFor(javaHome_) << "java -cp " << ShellQuote::quote(outDir) << " " << mainClass << " \"$@\"\n";
    script.close();

    fs::permissions(runScript,fs::perms::owner_exec | fs::perms::owner_read | fs::perms::owner_write,fs::perm_options::add);

    return runScript;
}

// Erstes *.jar in dir, "" wenn keins da ist
static std::string findJar(const std::string& dir) {
    std::string jar = run_capture("ls " + ShellQuote::quote(dir) + "/*.jar 2>/dev/null | head -n 1").output;
    jar.erase(std::remove(jar.begin(), jar.end(), '\n'), jar.end());
    return jar;
}

// Ergebnis eines schon gelaufenen Builds (Komponenten-Setup) übernehmen statt neu zu bauen
std::string Compiler::useBuildResult(const std::string& output, bool ok, const std::string& projectPath, bool maven) {
    lastCompileOutput = output;
    // the component setup built with the project JDK: run with it as well (jdkHome is cached, no second install)
    std::string version = detectRequiredJavaVersion(projectPath);
    if (!maven) {
        const bool hasWrapper = std::filesystem::exists(projectPath + "/gradlew")
                             && std::filesystem::exists(projectPath + "/gradle/wrapper/gradle-wrapper.jar");
        if (!hasWrapper || version.empty()) version = getCompatibleJavaVersion(detectGradleVersion(projectPath));
    }
    javaHome_ = WebEnvironmentManager::jdkHome(WebEnvironmentManager::normalizeJdkVersion(version));
    return ok ? findJar(projectPath + (maven ? "/target" : "/build/libs")) : "";
}

std::string Compiler::javaCommandPrefix() const {
    if (javaHome_.empty()) return "";
    return "env JAVA_HOME=" + ShellQuote::quote(javaHome_) + " PATH=" + ShellQuote::quote(javaHome_ + "/bin") + ":\"$PATH\" ";
}

void Compiler::excludeQualityTasks(const std::vector<std::string>& tasks) {
    for (const auto& t : tasks) if (!isExcluded(t)) excludedQualityTasks.push_back(t);
}

bool Compiler::isExcluded(const std::string& task) const {
    return std::find(excludedQualityTasks.begin(), excludedQualityTasks.end(), task) != excludedQualityTasks.end();
}

std::string Compiler::compileMaven(const std::string& projectPath) {

    // Immer das vom Projekt verlangte JDK, nie das System-Java
    const std::string javaVersion = WebEnvironmentManager::normalizeJdkVersion(detectRequiredJavaVersion(projectPath));
    const std::string javaHome = WebEnvironmentManager::jdkHome(javaVersion);
    if (javaHome.empty()) {
        lastCompileOutput = WebEnvironmentManager::jdkMissing(javaVersion);
        std::cout << lastCompileOutput;
        return "";
    }
    const std::string javaEnv = WebEnvironmentManager::javaEnvFor(javaHome);
    javaHome_ = javaHome;

    std::string mvn = "mvn";
    if (std::filesystem::exists(projectPath + "/mvnw")) {
        mvn = "chmod +x mvnw && ./mvnw";
    } else if (!WebEnvironmentManager::commandExists("mvn")) {
        WebEnvironmentManager::aptInstall({"maven"});
    }

    std::string skips;
    for (const auto& t : excludedQualityTasks) skips += " -D" + ErrorDetection::mavenSkipProperty(t) + "=true";

    std::string cmd =
    "cd " + ShellQuote::quote(projectPath) +
    " && " + javaEnv +
    mvn + " clean install -DskipTests=false" + skips + " 2>&1";


    std::cout << "Executing Maven build:\n" << cmd << "\n\n";


    RunResult res = run_capture(cmd);
    lastCompileOutput = res.output;

    if (res.exit_code != 0) {
        std::cout << "Maven build failed, continuing with error analysis...\n";
        return "";
    }

    std::string jarPath = findJar(projectPath + "/target");
    if (jarPath.empty()) std::cout << "Maven build succeeded, but no JAR file was found.\n";
    return jarPath;
}

std::string Compiler::compileGradle(const std::string& projectPath) {
    std::string cmd;

    // The wrapper brings its own Gradle (same as the component setup): no Gradle download.
    // The JDK is always the one the build file asks for (or the one the Gradle version needs), never the system JDK.
    const bool hasWrapper = std::filesystem::exists(projectPath + "/gradlew")
                         && std::filesystem::exists(projectPath + "/gradle/wrapper/gradle-wrapper.jar");

    std::string gradleVersion = detectGradleVersion(projectPath);
    std::string gradleExecutable = "gradle";
    std::string javaVersion = detectRequiredJavaVersion(projectPath);

    if (!hasWrapper) {
        javaVersion = getCompatibleJavaVersion(gradleVersion);

        std::cout
            << "Using compatible Java "
            << javaVersion
            << " for Gradle "
            << gradleVersion
            << "\n";

        gradleExecutable = ensureGradleInstalled(gradleVersion);

        std::cout << "Using Gradle version: "
                  << gradleVersion
                  << "\n";
    } else if (javaVersion.empty()) {
        javaVersion = getCompatibleJavaVersion(gradleVersion);
    }

    javaVersion = WebEnvironmentManager::normalizeJdkVersion(javaVersion);
    const std::string javaHome = WebEnvironmentManager::jdkHome(javaVersion);
    if (javaHome.empty()) {
        lastCompileOutput = WebEnvironmentManager::jdkMissing(javaVersion);
        std::cout << lastCompileOutput;
        return "";
    }
    const std::string javaEnv = WebEnvironmentManager::javaEnvFor(javaHome);
    javaHome_ = javaHome;
    std::string excludes;
    for (const auto& t : excludedQualityTasks) excludes += " -x " + ShellQuote::quote(t);
    // a daemon started with another JDK must not be reused
    const std::string gradleArgs = " build --stacktrace" + excludes + " -Dorg.gradle.java.home=" + ShellQuote::quote(javaHome) + " 2>&1";

    const std::string gradle = hasWrapper ? "./gradlew" : gradleExecutable;
    cmd = "cd " + ShellQuote::quote(projectPath) + " && " + javaEnv + (hasWrapper ? "chmod +x gradlew && " : "") +
          gradle + " --stop >/dev/null 2>&1; " + gradle + gradleArgs;

    std::cout << "Executing Gradle build:\n" << cmd << "\n\n";

    RunResult res = run_capture(cmd);
    lastCompileOutput = res.output;

    if (res.exit_code != 0) {
        std::cout << "Gradle build failed, continuing with error analysis...\n";
        return "";
    }

    std::string jarPath = findJar(projectPath + "/build/libs");
    if (jarPath.empty()) std::cout << "Gradle build succeeded, but no JAR file was found.\n";
    return jarPath;
}
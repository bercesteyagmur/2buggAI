//
// Created by bercesteyagmur on 4/26/26.
//

#ifndef INC_2_BUGGY_AI_COMPILER_H
#define INC_2_BUGGY_AI_COMPILER_H

#include <vector>
#include <string>
#include <fstream>
#include <sstream>
#include <algorithm>

class Compiler {

private:
    std::string lastCompileOutput;
    std::vector<std::string> excludedQualityTasks;
    std::string javaHome_;   // JDK of the project (JAVA_HOME), "" = system Java as before

public:
    std::string compileIfNeeded(const std::string& targetPath);

    std::string compileMultiple(const std::vector<std::string>& sources,const std::vector<std::string>& includeDirs);

    const std::string& getLastCompileOutput() const;

    std::string compileJava(const std::vector<std::string>& sources);

    // Ergebnis eines bereits gelaufenen Maven/Gradle-Builds übernehmen; liefert das Jar ("" bei Fehler)
    std::string useBuildResult(const std::string& output, bool ok, const std::string& projectPath, bool maven);

    std::string compileMaven(const std::string& projectPath);
    std::string compileGradle(const std::string& projectPath);

    // Quality gate failed: later Maven/Gradle builds skip these tasks/goals (Gradle -x, Maven -D<plugin>.skip=true)
    void excludeQualityTasks(const std::vector<std::string>& tasks);
    bool isExcluded(const std::string& task) const;

    // "env JAVA_HOME=<jdk> PATH=<jdk>/bin:$PATH " in front of a command (works after timeout etc.): the program
    // runs with the JDK it was built with. "" when no project JDK is known.
    std::string javaCommandPrefix() const;

};

#endif //INC_2_BUGGY_AI_COMPILER_H

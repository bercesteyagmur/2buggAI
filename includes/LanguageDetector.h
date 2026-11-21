//
// Created by bercesteyagmur on 4/26/26.
//

#ifndef INC_2_BUGGY_AI_LANGUAGEDETECTOR_H
#define INC_2_BUGGY_AI_LANGUAGEDETECTOR_H

#include <map>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

// Ein erkannter Projektteil (DB, Backend, Frontend) mit Pfad relativ zum Projektordner.
struct Component {
    std::string path, role;
    std::map<std::string, int> languages;
    std::string build, framework, version;
    std::string service;  // compose service name (docker components), else ""
    bool healthcheck = false;  // compose service has a healthcheck (docker compose up --wait is useful)
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Component, path, role, languages, build, framework, version, service, healthcheck)

class LanguageDetector {
private:
    bool endsWith(const std::string& str, const std::string& suffix);

public:
    std::string detect(const std::vector<std::string>& files);

    std::map<std::string, int> detectAll(const std::vector<std::string>& files);

    static std::string languageOf(const std::string& path);

    static std::vector<Component> detectComponents(const std::string& root);

    static void printComponentTable(const std::vector<Component>& components);
};

#endif //INC_2_BUGGY_AI_LANGUAGEDETECTOR_H

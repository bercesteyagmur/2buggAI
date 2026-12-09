#pragma once
#include <string>
#include "OpenAiClient.h"

class CodeChanger{
    public:
        CodeChanger() = default;
        explicit CodeChanger(std::string basePath) : basePath_(std::move(basePath)) {}
        bool apply_fix(FixResult fix_result);

        // Content of the file before the last apply_fix() (for the report).
        const std::string& previousContent() const { return previous_; }

        // Writes the content from before the last apply_fix() back (a fix that did not pass
        // its verification). Returns false when there is nothing to revert.
        bool revert();

    private:
        std::string basePath_;
        std::string previous_;
        std::string lastPath_;
};
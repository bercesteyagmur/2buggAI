#ifndef INC_2BUGGAI_AIREVIEW_H
#define INC_2BUGGAI_AIREVIEW_H

#include <string>
#include <vector>

#include "BugCollector.h"   // Bug

// AI review of the source code: the Debugger model reads the most relevant files directly
// (without compiler output) and reports bugs with file and line. Runs in addition to the
// checks, so bugs are found even when the checks find nothing or could not run.
class AiReview {
public:
    // One request: files to review and test files that are only context.
    struct Batch {
        std::vector<std::string> files;     // project-relative
        std::vector<std::string> context;   // tests of these files (no findings reported for them)
        size_t bytes = 0;
    };

    struct Selection {
        std::vector<std::string> files;     // by priority, at most maxFiles
        std::vector<std::string> tests;     // candidate context files
        int candidates = 0;                 // reviewable files found in the project
    };

    // 0 = excluded (dependencies, build output, lockfiles, migration versions, generated,
    // minified, too large), 1 = backend logic (api, models, services, handlers, ...),
    // 2 = frontend logic, 3 = rest (other backend files, configs, scripts), 4 = tests.
    static int priorityOf(const std::string& relativePath);

    // Files of the project by priority (tests only as context), at most maxFiles.
    static Selection select(const std::string& projectRoot, int maxFiles);

    // Greedy batches under batchTokens (estimated: bytes / 4). Each batch gets the test
    // files whose name refers to one of its files (at most 3, if they fit).
    static std::vector<Batch> batches(const std::string& projectRoot, const Selection& selection, int batchTokens);

    // The request text for one batch: files with line numbers.
    static std::string requestText(const std::string& projectRoot, const Batch& batch,
                                   const std::string& fixDescription, int maxFindings);

    // Findings of one answer: {"bugs": [{file, line, severity, category, description,
    // proposed_fix}]}. Only files of the batch (not the context), line >= 1. Never throws.
    static std::vector<Bug> parseFindings(const std::string& modelText, const Batch& batch,
                                          const std::string& projectRoot, int maxFindings);

    static const char* instructions();
};

#endif //INC_2BUGGAI_AIREVIEW_H

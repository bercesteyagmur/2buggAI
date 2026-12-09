#ifndef INC_2BUGGAI_VERSIONS_H
#define INC_2BUGGAI_VERSIONS_H

#include <string>

// major.minor of a language runtime; major == 0 means unknown.
struct LangVersion {
    int major = 0;
    int minor = 0;

    bool known() const { return major > 0; }
    std::string str() const { return known() ? std::to_string(major) + "." + std::to_string(minor) : "?"; }
    bool operator<(const LangVersion& o) const { return major != o.major ? major < o.major : minor < o.minor; }
};

namespace Versions {

// First "X.Y" (or "X") in a text: "Python 3.12.3" -> 3.12, "v22.1.0" -> 22.1.
LangVersion parse(const std::string& text);

// Minimum version of a constraint: ">=3.14,<4.0" -> 3.14, "^3.10" -> 3.10, "~=3.11" -> 3.11,
// "3.14" -> 3.14, ">=20 <23" -> 20.0. Only upper bounds ("<4") -> unknown.
LangVersion minimumOf(const std::string& constraint);

// Version of an interpreter (`<exe> --version`), cached per executable. Unknown when it
// cannot be run.
LangVersion ofExecutable(const std::string& executable);

LangVersion localPython();   // python3
LangVersion localNode();     // node

// Minimum version the project asks for, from the folder of `relativeFile` up to the
// project root (nearest file wins):
//  python: pyproject.toml requires-python, .python-version
//  node:   package.json engines.node, .nvmrc
LangVersion requiredPython(const std::string& projectRoot, const std::string& relativeFile);
LangVersion requiredNode(const std::string& projectRoot, const std::string& relativeFile);

// The interpreter a check command runs with: "'/p/.venv/bin/python' -m compileall ." ->
// /p/.venv/bin/python; "python3 -m ..." -> python3. Empty when the command does not start
// with a Python interpreter.
std::string pythonOfCommand(const std::string& command);

} // namespace Versions

#endif //INC_2BUGGAI_VERSIONS_H

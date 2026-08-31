# Third-Party Licenses

This project vendors the following third-party libraries via CMake
`FetchContent`. Both are reviewed and confirmed permissive, allowing
commercial use with attribution.

Development-only tooling is listed separately at the end of this file. Those
tools are never linked into, bundled with, or distributed alongside the
database engine, so their licenses do not attach to this project's own code.

## Dear ImGui

- **License:** MIT License
- **Source:** https://github.com/ocornut/imgui

Dear ImGui is distributed under the MIT License, a permissive license that
allows commercial use, modification, and redistribution, provided the
original copyright notice and license text are retained alongside the
software.

## GLFW

- **License:** zlib/libpng License
- **Source:** https://github.com/glfw/glfw

GLFW is distributed under the zlib/libpng License, a permissive license
that allows commercial use, modification, and redistribution, provided the
origin is not misrepresented and the license notice is retained alongside
the software.

---

# Development Tooling (not distributed)

The tools below are installed into the local Python virtual environment
(`.venv/`) and are used only to analyse this project's source code during
development and in CI. They are not compiled into the engine, not linked
against it, and not shipped to any user. Their licenses therefore impose no
obligation on this project's own source code or on binaries built from it.

## clang-tidy

- **License:** Apache License 2.0 with LLVM Exception
- **Source:** https://github.com/llvm/llvm-project
- **Distribution used:** `clang-tidy` on PyPI (binary wheel), version 22.1.8

Apache 2.0 is permissive and permits commercial use. It is used here as a
standalone analysis executable; no LLVM code is incorporated into this
project.

## Semgrep

- **License:** LGPL-2.1-or-later
- **Source:** https://github.com/semgrep/semgrep
- **Distribution used:** `semgrep` on PyPI, version 1.175.0

LGPL's copyleft obligations apply to distributing or linking against the
licensed work. Semgrep is executed here as a separate process that reads
source files and prints findings; none of its code is linked into or
distributed with this project, so no obligation attaches. This use was
reviewed and approved explicitly, as the project's rules require a decision
before adding any LGPL-licensed dependency.

Semgrep is deliberately scoped to non-C++ files in this project. Its C++
parser does not support C++17 structured bindings and silently skips
translation units that use them, so all C++ analysis is performed by
clang-tidy instead.

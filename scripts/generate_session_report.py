"""Luo PDF-sessioraportin koodaussession lopuksi.

Käyttö: python scripts/generate_session_report.py
Tallentaa raportin hakemistoon reports/raportti_<pvm>_<klo>.pdf
"""

from datetime import datetime
from pathlib import Path

from fpdf import FPDF
from fpdf.enums import XPos, YPos


def luo_sessioraportti(otsikko: str, rivit: list[str], kohdekansio: Path) -> Path:
    """
    Luo PDF-raportin koodaussession sisällöstä.

    Args:
        otsikko: Raportin pääotsikko.
        rivit: Raportin sisältö rivi kerrallaan (otsikot ja leipäteksti).
        kohdekansio: Hakemisto johon PDF tallennetaan.

    Returns:
        Polku luotuun PDF-tiedostoon.
    """
    kohdekansio.mkdir(parents=True, exist_ok=True)

    pdf = FPDF()
    pdf.add_page()

    pdf.set_font("Helvetica", "B", 16)
    pdf.cell(0, 10, otsikko, new_x=XPos.LMARGIN, new_y=YPos.NEXT)

    pdf.set_font("Helvetica", "", 11)
    pdf.cell(0, 8, datetime.now().strftime("%d.%m.%Y %H:%M"), new_x=XPos.LMARGIN, new_y=YPos.NEXT)
    pdf.ln(4)

    for rivi in rivit:
        if rivi == "":
            # Tyhja rivi tulkitaan valiksi - multi_cell ei hyvaksy
            # tyhjaa merkkijonoa fpdf2:ssa.
            pdf.ln(4)
        elif rivi.startswith("## "):
            pdf.set_font("Helvetica", "B", 13)
            pdf.ln(2)
            pdf.multi_cell(0, 7, rivi[3:], new_x=XPos.LMARGIN, new_y=YPos.NEXT)
            pdf.set_font("Helvetica", "", 11)
        else:
            pdf.multi_cell(0, 7, rivi, new_x=XPos.LMARGIN, new_y=YPos.NEXT)

    tiedostonimi = f"raportti_{datetime.now():%Y-%m-%d_%H%M}.pdf"
    polku = kohdekansio / tiedostonimi
    pdf.output(str(polku))
    return polku


if __name__ == "__main__":
    project_root = Path(__file__).resolve().parent.parent

    rivit = [
        "## Summary",
        "This session translated all Finnish-language code comments, "
        "docstrings, WHY-explanations, and exception messages in Module 1 "
        "(common types + Disk Manager) and Module 2 (LRU Replacer + "
        "Buffer Pool Manager) to English, including three README files "
        "(project root, src/storage, src/buffer). CLAUDE.md was updated "
        "with new language rules (code comments and report content in "
        "English going forward, orchestrator-user communication stays "
        "Finnish) and a new Memory section for cross-session continuity. "
        "This was a text-only translation pass: no code logic, "
        "identifiers, or test names were changed, and all 34 unit tests "
        "still pass.",
        "",
        "## Files translated",
        "- src/common/types.hpp",
        "- src/common/config.hpp",
        "- src/common/exception.hpp",
        "- src/storage/disk_manager.hpp",
        "- src/storage/disk_manager.cpp",
        "- src/storage/README.md",
        "- tests/storage/disk_manager_test.cpp",
        "- src/buffer/page.hpp",
        "- src/buffer/lru_replacer.hpp",
        "- src/buffer/lru_replacer.cpp",
        "- tests/buffer/lru_replacer_test.cpp",
        "- src/buffer/buffer_pool_manager.hpp",
        "- src/buffer/buffer_pool_manager.cpp",
        "- tests/buffer/buffer_pool_manager_test.cpp",
        "- src/buffer/README.md",
        "- README.md (project root)",
        "",
        "## Other files updated",
        "- CLAUDE.md: new language rules (English code comments/reports, "
        "Finnish communication) and a new Memory section (read memory at "
        "session start, update it at session end). Stays local, not "
        "pushed to GitHub.",
        "- scripts/generate_session_report.py: this report's content is "
        "now written in English.",
        "",
        "## Agents used",
        "- Agent G1: src/common/types.hpp, config.hpp, exception.hpp + "
        "project root README.md",
        "- Agent G2: src/storage/disk_manager.hpp + src/storage/README.md",
        "- Agent G3: src/storage/disk_manager.cpp + "
        "tests/storage/disk_manager_test.cpp",
        "- Agent G4: src/buffer/page.hpp, lru_replacer.hpp/.cpp + "
        "tests/buffer/lru_replacer_test.cpp",
        "- Agent G5: src/buffer/buffer_pool_manager.hpp/.cpp",
        "- Agent G6: tests/buffer/buffer_pool_manager_test.cpp + "
        "src/buffer/README.md",
        "All six agents shared a Finnish->English glossary (e.g. "
        "MIKSI: -> WHY:, sivu -> page, kehys -> frame, "
        "puskuripooli -> buffer pool, tahmea -> sticky, "
        "evictata -> evict) for terminology consistency.",
        "",
        "## Test results (ctest)",
        "34/34 tests passed (~0.50s) - unchanged from before the "
        "translation pass:",
        "- 10/10 DiskManagerTest",
        "- 10/10 LRUReplacerTest",
        "- 14/14 BufferPoolManagerTest",
        "Build: cmake --build build, no warnings "
        "(-Wall -Wextra -Wpedantic).",
        "",
        "## Security and validation checks",
        "- Text-only translation pass: no code logic, identifiers, "
        "Doxygen tags, or test names were changed.",
        "- Exception message strings were translated to English (pure "
        "text - exception types unchanged, tests assert on types, not "
        "messages).",
        "- Verified via rebuild + full test run that behavior is "
        "unchanged (34/34 still pass).",
        "- Confirmed CLAUDE.md remains excluded from git via .gitignore "
        "(not pushed to GitHub).",
        "",
        "## Tooling",
        "- No new tool installations - still CMake 4.3.3 and MinGW-w64 "
        "(WinLibs, GCC 16.1.0, POSIX/UCRT), GoogleTest v1.15.2 "
        "(FetchContent).",
        "",
        "## Open tasks / next steps",
        "- Phase 1 / Module 3: B+Tree Index (src/index/bptree.hpp), "
        "built on top of BufferPoolManager. All future code comments "
        "and report content will be written in English per the new "
        "CLAUDE.md rule.",
        "- tietokantamoottori-suunnitelma.md remains in Finnish (out of "
        "scope for this translation pass).",
        "- Local git repo initialized (git init) - nothing committed or "
        "pushed to GitHub yet, awaiting user approval.",
        "- Shell PATH still doesn't permanently include MinGW/CMake "
        "paths - a new terminal session needs the manual PATH update "
        "until that's fixed.",
    ]

    polku = luo_sessioraportti(
        "MiniDB - coding session: Phase 1 / Modules 1-2 English "
        "translation pass",
        rivit,
        project_root / "reports",
    )
    print(f"Raportti luotu: {polku}")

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
        "This session delivered two independent additions on top of the "
        "already-complete 4-phase MiniDB engine: (1) a simple Finnish "
        "user guide (docs/kayttoohje.md) covering build/run/every "
        "supported SQL command with verified-working examples, and (2) "
        "a graphical demo application (minidb_gui.exe) built with Dear "
        "ImGui + GLFW, offering a guided step-by-step walkthrough of the "
        "user guide's examples plus a free-form SQL console - both "
        "running against the real engine, not a mock.",
        "",
        "## Part 1 - Finnish user guide (docs/kayttoohje.md)",
        "Delegated to an agent, which read the tokenizer/parser/AST "
        "directly (not assumptions) to determine exactly what SQL is "
        "genuinely supported, then verified every single example against "
        "the real built minidb.exe before including it. The orchestrator "
        "independently re-ran the full example set a second time after "
        "the agent's work to confirm accuracy, and personally rewrote "
        "the document's Finnish prose, since the agent's first draft was "
        "missing a/o diacritics inconsistently throughout.",
        "A genuinely useful, non-obvious finding surfaced during this "
        "pass: this engine has NO arithmetic binary operators at all. "
        "+/-/*// are tokenized but never wired into the parser's "
        "expression grammar - SELECT val + 1 throws a parse error, but "
        "UPDATE t SET val = val + 1 silently parses only 'val = val' "
        "and drops the '+ 1' with no error at all. This and several "
        "other gaps (UNIQUE/DEFAULT/REFERENCES/CHECK/LIKE/IS NULL not "
        "enforced or not implemented) are now honestly documented in "
        "the guide's 'known limitations' section and recorded in "
        "project memory for any future session that touches expressions.",
        "",
        "## Part 2 - graphical demo application (minidb_gui.exe)",
        "Built in two delegated rounds, each preceded by the "
        "orchestrator personally designing and freezing the relevant "
        "header file before delegating implementation (this project's "
        "established pattern):",
        "- Round 1: vendored Dear ImGui v1.91.5 (MIT) and GLFW 3.4 "
        "(zlib/libpng) via CMake FetchContent, both license-checked and "
        "documented in a new LICENSES.md. Implemented DbSession (a "
        "UI-framework-agnostic sibling of the existing text REPL - same "
        "module stack, same execute_with_schema() call, but returns "
        "structured QueryResult data instead of printing) and "
        "build_demo_script() (a fixed, ordered 10-step walkthrough "
        "mirroring the user guide's examples 1:1). Both fully unit "
        "tested, including an integration test that runs every demo "
        "step's SQL against a real database and asserts success.",
        "- Round 2: built the actual ImGui window (AppWindow) on top of "
        "that tested backend - two tabs, a guided demo (Edellinen/"
        "Seuraava navigation through all 10 steps) and a free SQL "
        "console (multiline input, Aja button, result table or error "
        "message). The guided demo's key correctness mechanism is a "
        "highest_step_run_ guard that prevents re-executing a step's "
        "SQL when the user navigates backward to re-view it - re-running "
        "an INSERT a second time would violate a PRIMARY KEY, since the "
        "demo's steps are written assuming each runs exactly once.",
        "",
        "## Verification",
        "The build/test verification was straightforward (zero warnings "
        "in the project's own code - vendored third-party sources have "
        "warnings suppressed separately; 832/832 tests pass). Verifying "
        "the actual GUI window's interactive behavior was harder: this "
        "sandboxed Windows environment silently ignores "
        "SetForegroundWindow calls from automation/background processes "
        "(a real, confirmed Windows foreground-lock restriction) after "
        "the first screenshot, which limited scripted mouse-click "
        "testing. The orchestrator worked around this by combining what "
        "automation COULD confirm (the live process stayed alive and "
        "responsive, and a screenshot taken immediately after launch "
        "caught the running window already at step 10 of 10, proving "
        "every single demo step's SQL - DDL, DML, INNER/LEFT OUTER JOIN "
        "with a real NULL result, GROUP BY/HAVING, transactions, "
        "indexes - had executed successfully end-to-end without "
        "crashing) with a careful manual code review of the "
        "console-tab and back-navigation logic against the frozen "
        "header's documented contract, rather than fighting the "
        "environment restriction further.",
        "Separately noteworthy: the implementing agent for round 2 was "
        "interrupted mid-task by an unrelated background-process exit "
        "(not a code problem). Rather than restarting the round from "
        "scratch, the orchestrator inspected the partially-finished "
        "working tree, confirmed every file was complete (not "
        "truncated) and matched the frozen header's contract, rebuilt "
        "and retested cleanly, and proceeded to commit that work - the "
        "interrupted agent had, in fact, already finished and was "
        "mid-way through its own manual verification when it was cut "
        "off.",
        "",
        "## Agents used",
        "- Header/interface design (orchestrator, not delegated): "
        "DbSession/QueryResult's contract, DemoStep/build_demo_script()'s "
        "contract, and AppWindow's full public+private interface "
        "(including the highest_step_run_ mechanism) - all frozen before "
        "delegating implementation, across two rounds.",
        "- 1 agent for the Finnish user guide (research + writing + "
        "verification against the real binary).",
        "- 2 agents (sequential) for the GUI: round 1 (CMake vendoring + "
        "DbSession/demo_script + tests), round 2 (the ImGui window "
        "itself, on top of round 1's tested backend).",
        "",
        "## Test results",
        "832/832 tests passing, up from 822/822 at the start of this "
        "session (10 new in the GUI backend round; the GUI window "
        "itself has no unit tests, verified manually instead per this "
        "project's existing UI-testing convention). Build clean under "
        "-Wall -Wextra -Wpedantic for the project's own code.",
        "",
        "## Security and validation checks",
        "- Two new third-party dependencies (Dear ImGui, GLFW) were "
        "license-checked before adding (both permissive, commercial-"
        "friendly) and documented in a new LICENSES.md, per this "
        "project's mandatory new-package checklist.",
        "- No hardcoded user-specific or machine-specific paths - the "
        "GUI's demo database path is resolved relative to the current "
        "working directory, exactly like the existing REPL's default.",
        "- gui_demo_data/ and imgui.ini (runtime-generated, not source) "
        "were added to .gitignore.",
        "- Confirmed CLAUDE.md remains excluded from git via .gitignore "
        "before any commit.",
        "",
        "## Open tasks / next steps",
        "- Both this session's commits (docs/kayttoohje.md and the GUI "
        "application) need the user's permission before pushing to "
        "GitHub, per this project's standing rule.",
        "- The GUI's free SQL console tab and back-navigation behavior "
        "were verified by code review rather than full interactive "
        "automation, due to this sandboxed environment's window-focus "
        "restrictions - if the user runs the app themselves and finds "
        "any issue with those two specific interactions, report it for "
        "a quick follow-up fix.",
    ]

    polku = luo_sessioraportti(
        "MiniDB - coding session: Finnish user guide + ImGui graphical demo application",
        rivit,
        project_root / "reports",
    )
    print(f"Raportti luotu: {polku}")

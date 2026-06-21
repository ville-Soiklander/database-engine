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
        "This session implemented Phase 3 / Module 8: the Query Planner "
        "& Optimizer. The Planner converts an AST Stmt (from Module 7) "
        "into an unoptimized physical PlanNode tree, following a fixed "
        "operator order for SELECT (Scan -> Filter -> Sort -> Projection "
        "-> Limit) and leaf nodes for INSERT/UPDATE/DELETE/CREATE TABLE/"
        "CREATE INDEX/DROP TABLE. The rule-based Optimizer then rewrites "
        "that tree: push_down_predicates merges a Filter directly above "
        "a SeqScan into the scan's own predicate field, and "
        "choose_index_scan replaces a SeqScan with an IndexScan whenever "
        "its predicate is a simple equality on a column that has a "
        "matching Catalog index. A small prerequisite extension to the "
        "Phase 1 Catalog module (IndexInfo::column_name, "
        "get_table_indexes()) was required first, since the original "
        "Catalog had no way to know which column an index was built "
        "on. Work was split into Wave 0 (Catalog extension), Wave 1 "
        "(frozen Planner/Optimizer headers), and Wave 2 (4 parallel "
        "agents: planner.cpp, optimizer.cpp, planner_test.cpp, "
        "optimizer_test.cpp). Every wave compiled and passed cleanly on "
        "the first attempt; all 366 tests (311 pre-existing + 55 new) "
        "pass with no regressions.",
        "",
        "## Files created",
        "- src/planner/plan_node.hpp - PlanNodeType (12 values, no "
        "join/aggregate types yet) + PlanNode base + 12 concrete node "
        "structs (SeqScan/IndexScan/Filter/Projection/Sort/Limit row-"
        "producing nodes; Insert/Update/Delete/CreateTable/CreateIndex/"
        "DropTable DML/DDL leaf nodes)",
        "- src/planner/plan_error.hpp - PlanError exception "
        "(message-only, no line/col since the AST carries no token "
        "position)",
        "- src/planner/planner.hpp/cpp - Planner class; deep-clones AST "
        "expressions via a local clone_expr() helper since plan() takes "
        "a const Stmt& but the plan tree owns its own Expr nodes",
        "- src/planner/optimizer.hpp/cpp - Optimizer class implementing "
        "push_down_predicates and choose_index_scan (both bottom-up "
        "recursive tree rewrites)",
        "- src/planner/README.md - module overview, PlanNodeType "
        "inventory, design-decision rationale",
        "- tests/planner/planner_test.cpp - 35 new GoogleTest cases",
        "- tests/planner/optimizer_test.cpp - 20 new GoogleTest cases",
        "",
        "## Files modified",
        "- src/catalog/catalog.hpp/cpp - added IndexInfo::column_name "
        "(default empty string), create_index()'s new optional "
        "column_name parameter with schema validation, and "
        "get_table_indexes(table_name); fully backward-compatible with "
        "all ~30 pre-existing Catalog index tests",
        "- tests/catalog/catalog_index_test.cpp - 5 new tests appended "
        "for the column-aware index behavior (no existing tests "
        "touched)",
        "- CMakeLists.txt - new minidb_planner library (planner.cpp + "
        "optimizer.cpp, links minidb_parser + minidb_catalog), plus "
        "planner_test and optimizer_test executables",
        "",
        "## Agents used",
        "- Wave 0: extended Catalog with column-aware indexes "
        "(additive, backward-compatible)",
        "- Wave 1: wrote the frozen header interface (plan_error.hpp, "
        "plan_node.hpp, planner.hpp, optimizer.hpp) and the new "
        "planner README",
        "- Wave 2 (4 parallel agents): planner.cpp, optimizer.cpp, "
        "planner_test.cpp, optimizer_test.cpp, each implemented "
        "independently against the same frozen headers",
        "Locking the header interface before parallel implementation "
        "(the same pattern used for Modules 5-8) again avoided any "
        "integration conflicts, even with 4 agents working in parallel "
        "instead of 2.",
        "",
        "## Test results (ctest)",
        "366/366 tests passed (~4.6s total), up from 311/311 before "
        "this session:",
        "- 35/35 new Planner tests (SELECT clause ordering, INSERT/"
        "UPDATE/DELETE/CREATE TABLE/CREATE INDEX/DROP TABLE, semantic "
        "error cases)",
        "- 20/20 new Optimizer tests (predicate pushdown, index "
        "selection, end-to-end pipeline composition)",
        "- 5/5 new Catalog tests (column-aware index creation, "
        "get_table_indexes)",
        "- 306/306 pre-existing tests still pass (no regressions)",
        "Build: cmake --build build, no warnings "
        "(-Wall -Wextra -Wpedantic). Every new file compiled "
        "successfully on the first attempt.",
        "",
        "## Security and validation checks",
        "- PlanError raises descriptive semantic errors (table/column "
        "not found, INSERT value/column count mismatch, duplicate "
        "column names in CREATE TABLE) before any plan reaches a "
        "future executor, rather than failing at execution time.",
        "- Catalog::create_index validates that a non-empty column_name "
        "actually exists in the target table's schema before creating "
        "the index.",
        "- Confirmed CLAUDE.md remains excluded from git via "
        ".gitignore (git ls-files shows no match).",
        "- No new third-party dependencies were introduced in this "
        "module.",
        "",
        "## Tooling",
        "- No new tool installations - CMake, MinGW-w64 (GCC, POSIX/"
        "UCRT), GoogleTest v1.15.2 (FetchContent), unchanged from "
        "prior sessions.",
        "",
        "## Open tasks / next steps",
        "- Commit 8f20a35 pushed to GitHub (origin/master).",
        "- Phase 4 / Module 9: Executor (Volcano Model) - will walk "
        "the optimized PlanNode tree produced by this module with "
        "pull-based iterators (init()/next()/output_schema()).",
        "- Phase 5 / Module 10: Transaction Manager & WAL.",
        "- Phase 6 / Module 11: REPL / CLI.",
        "- No JOIN/GROUP BY support yet at the parser level, so no "
        "HashJoinPlanNode/AggregatePlanNode exist - planned for a "
        "later module once the SQL grammar grows.",
    ]

    polku = luo_sessioraportti(
        "MiniDB - coding session: Phase 3 Module 8 - Query Planner & "
        "Optimizer",
        rivit,
        project_root / "reports",
    )
    print(f"Raportti luotu: {polku}")

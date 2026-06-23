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
        "This session was Phase 1 of a 4-phase plan to close every "
        "remaining documented gap in MiniDB (index persistence -> REDO "
        "pass -> SAVEPOINT transactions -> JOIN/GROUP BY, smallest to "
        "largest). This phase made index metadata survive a restart, "
        "the same way table metadata already did - plus, as a direct "
        "result of the mandatory manual smoke test, found and fixed two "
        "real end-to-end bugs that 599/599 passing automated tests had "
        "not caught, and added DROP INDEX SQL support which turned out "
        "to be missing entirely.",
        "",
        "## Files created",
        "- src/executor/drop_index_executor.hpp/.cpp - DropIndexExecutor: "
        "a simple DDL leaf executor calling Catalog::drop_index(), "
        "mirroring DropTableExecutor",
        "",
        "## Files modified",
        "- src/index/b_plus_tree.hpp/.cpp - constructor gained an "
        "optional existing_root_page_id parameter (default "
        "INVALID_PAGE_ID, so every existing caller is unaffected) that "
        "reopens an already-populated tree at a known root page instead "
        "of always starting empty; new get_root_page_id() accessor so a "
        "caller can read a live tree's current root to persist it",
        "- src/catalog/catalog.hpp/.cpp - IndexInfo gained leaf_max_size/"
        "internal_max_size fields (needed to reopen a tree with its "
        "original split policy); persist_catalog()/load_catalog() now "
        "tag every serialized blob (table=0x00, index=0x01) and pack "
        "both kinds into the same page chain, with all table blobs "
        "written before any index blob so every index's referenced "
        "table is already loaded by the time it is read back; new "
        "public persist_metadata() so a caller that grows an index's "
        "BPlusTree directly (bypassing create_index()) can force a "
        "fresh on-disk snapshot afterward",
        "- src/executor/create_index_executor.cpp - calls "
        "persist_metadata() after backfilling a new index over an "
        "existing table's rows (see bug fix below)",
        "- src/parser/ast.hpp/parser.hpp/parser.cpp - new "
        "DropIndexStatement/StmtKind::DropIndex; parse_drop() now "
        "dispatches between parse_drop_table()/parse_drop_index() "
        "exactly like parse_create() already dispatches CREATE TABLE/"
        "CREATE INDEX",
        "- src/planner/plan_node.hpp/planner.hpp/planner.cpp - new "
        "DropIndexPlanNode/PlanNodeType::DropIndex; plan_drop_index() "
        "does not validate the index exists (Catalog::drop_index() is "
        "already a documented silent no-op for a missing index, unlike "
        "DROP TABLE)",
        "- src/executor/executor_engine.cpp - dispatches "
        "PlanNodeType::DropIndex to DropIndexExecutor",
        "- CMakeLists.txt - added drop_index_executor.cpp to "
        "minidb_executor's sources",
        "",
        "## Critical bug fix - CREATE INDEX backfill never re-persisted after growing the tree",
        "A manual smoke test (CREATE TABLE, 3 INSERTs, then CREATE INDEX "
        "on the populated column, quit, restart, SELECT using the "
        "indexed column) showed rows inserted BEFORE the CREATE INDEX "
        "vanishing from query results after a restart, while rows "
        "inserted AFTER the restart were found correctly. Root cause: "
        "CreateIndexExecutor calls Catalog::create_index() first (which "
        "immediately persists the still-empty tree's root_page_id = "
        "INVALID_PAGE_ID), and only afterward backfills the index by "
        "calling BPlusTree::insert() directly on every existing row, "
        "bypassing Catalog entirely - so the on-disk root_page_id stayed "
        "stale at INVALID_PAGE_ID forever, and load_catalog() correctly "
        "(per the existing_root_page_id contract) reopened the index as "
        "permanently empty. Fixed by adding Catalog::persist_metadata() "
        "and calling it once the backfill loop finishes. Verified "
        "against the real minidb.exe: the pre-existing row is now found "
        "correctly after a restart, with .indexes confirming the index "
        "itself was never the problem (it always reloaded with the "
        "right name/table/column - only its content was stale).",
        "",
        "## Second gap found by the same smoke test - DROP INDEX had no SQL syntax",
        "While reproducing the bug above, running 'DROP INDEX idx_name;' "
        "failed with a parse error - only the underlying "
        "Catalog::drop_index() C++ method existed; no tokenizer/parser/"
        "planner/executor path ever reached it. Added full support "
        "end-to-end (see Files modified above), confirmed working "
        "against the real binary including across a restart (a dropped "
        "index stays dropped).",
        "",
        "## Agents used",
        "- Header/interface design (orchestrator, not delegated): the "
        "BPlusTree constructor/accessor change, IndexInfo's new fields, "
        "Catalog's persist_metadata() declaration, and every "
        "ast.hpp/parser.hpp/plan_node.hpp/planner.hpp change for DROP "
        "INDEX - all small, architecture-defining changes frozen before "
        "delegating implementation",
        "- 2 parallel agents: BPlusTree reopening implementation + "
        "tests; Catalog index-metadata persistence implementation + "
        "tests",
        "- 1 agent: the CreateIndexExecutor backfill-persistence fix + "
        "tests, after the orchestrator diagnosed the bug via a manual "
        "smoke test and froze persist_metadata()'s header contract",
        "- 1 agent: full DROP INDEX implementation (parser/planner/"
        "executor/tests) against frozen headers, after the orchestrator "
        "diagnosed the missing syntax via the same smoke test",
        "",
        "## Test results (ctest)",
        "610/610 tests passed (~8s total), up from 599/599 before this "
        "session:",
        "- 8 new BPlusTree reopening tests (default-behavior-unchanged, "
        "get_root_page_id(), reopening a second handle that sees and "
        "can extend the first handle's entries, reopening with an "
        "internal-page root after a forced split)",
        "- 8 new Catalog index-persistence tests (round-trip, pre-"
        "existing keys survive reload, reloaded tree stays writable, "
        "multiple indexes keep correct table/column pairings, "
        "drop_index + reload, a forced-split deep-tree reload, a "
        "tables-only file reloading with no indexes, oid continuity)",
        "- 2 new executor-level tests for the backfill-persistence fix",
        "- 11 new DROP INDEX tests across parser/planner/executor layers",
        "- 599/599 pre-existing tests still pass (no regressions)",
        "Build: cmake --build build, zero warnings "
        "(-Wall -Wextra -Wpedantic). Three separate rounds of manual "
        "minidb.exe smoke testing across real process restarts (basic "
        "index reload, the backfill bug repro and fix confirmation, and "
        "a combined create/drop/recreate/restart/restart sequence) all "
        "passed - this is what caught both bugs in this report, neither "
        "of which ctest alone would have revealed.",
        "",
        "## Security and validation checks",
        "- No new user-facing input surface beyond DROP INDEX's single "
        "identifier argument, parsed through the same existing "
        "identifier-token path as every other statement.",
        "- Confirmed CLAUDE.md remains excluded from git via "
        ".gitignore (git ls-files shows no match) before pushing.",
        "- No new third-party dependencies were introduced.",
        "",
        "## Tooling",
        "- No new tool installations - CMake, MinGW-w64, GoogleTest "
        "v1.15.2 (FetchContent), unchanged from prior sessions.",
        "",
        "## Open tasks / next steps",
        "- Phase 1 of 4 complete. Remaining: Phase 2 (REDO pass in "
        "RecoveryManager - needs a new low-level TablePage capability "
        "to write a tuple at an exact, possibly not-yet-allocated slot), "
        "Phase 3 (SAVEPOINT/nested transactions), Phase 4 (JOIN/GROUP "
        "BY) - awaiting user permission to start Phase 2.",
        "- No nested/savepoint transactions and no BEGIN TRANSACTION/"
        "START TRANSACTION syntax variants yet.",
        "- No JOIN/GROUP BY support yet at the parser level.",
    ]

    polku = luo_sessioraportti(
        "MiniDB - coding session: index metadata persistence + DROP INDEX",
        rivit,
        project_root / "reports",
    )
    print(f"Raportti luotu: {polku}")

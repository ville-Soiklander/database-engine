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
        "This session added ARIES-style crash recovery (RecoveryManager, "
        "undo-only - no redo pass) on top of the previous session's "
        "explicit BEGIN/COMMIT/ROLLBACK support, plus a fundamental "
        "gap discovered and closed along the way: the Catalog's table "
        "metadata was purely in-memory and never survived a restart, "
        "which would have made recovery untestable against a real "
        "database file. Also fixed a long-standing gap where "
        "ExecutorEngine's implicit per-statement abort never undid a "
        "partially-written statement's own changes. A manual end-to-end "
        "smoke test of the built minidb.exe then surfaced a real, "
        "previously invisible bug in the underlying WAL write path "
        "(see 'Critical bug fix' below) that no automated test had "
        "caught, despite 582/582 tests passing beforehand.",
        "",
        "## Files created",
        "- src/concurrency/recovery_manager.hpp/.cpp - RecoveryManager: "
        "analysis_pass() classifies every txn_id in the WAL as a winner "
        "(has a Commit record) or loser (does not); undo_pass() replays "
        "each loser's writes in reverse, deleting Inserts, restoring "
        "Updates' old_tuple, and re-inserting Deletes' old_tuple - the "
        "same logic ExecutorEngine already used for ROLLBACK and "
        "implicit abort, reused here for a fresh-process recovery pass",
        "- tests/concurrency/recovery_test.cpp - 12 tests simulating a "
        "real crash via non-RAII raw pointers (deliberately skipping "
        "BufferPoolManager/LogManager destructors at the 'crash point', "
        "then reopening fresh instances against the same files)",
        "",
        "## Files modified",
        "- src/concurrency/log_record.hpp/.cpp - LogRecord gained a "
        "table_name field, needed so recovery knows which table a "
        "loser's write belongs to without any other state",
        "- src/concurrency/log_manager.hpp/.cpp - destructor now flushes "
        "any still-buffered records before closing; new "
        "read_all_records() for analysis_pass() to scan the whole WAL",
        "- src/executor/insert_executor.cpp/update_executor.cpp/"
        "delete_executor.cpp - each now stamps record.table_name",
        "- src/executor/executor_engine.hpp/.cpp - run()'s catch block "
        "and handle_rollback() now always undo a transaction's writes "
        "before aborting it, even for an implicit single-statement "
        "transaction that throws partway through (previously only "
        "explicit ROLLBACK undid anything)",
        "- src/catalog/catalog.hpp/.cpp - new table-metadata persistence: "
        "page_id 1 is reserved as the system catalog page; the "
        "constructor loads existing metadata if the database file "
        "already has pages, or initializes an empty catalog page "
        "otherwise; create_table()/drop_table() rewrite the whole "
        "catalog (chained across pages if needed) on every change. "
        "Indexes are explicitly NOT persisted in this round.",
        "- src/buffer/buffer_pool_manager.hpp/.cpp - new get_num_pages() "
        "so Catalog can tell a fresh database file from an existing one",
        "- src/shell/repl.cpp - wires RecoveryManager::recover() into "
        "the REPL constructor, right after Catalog/LogManager/"
        "BufferPoolManager exist and before LockManager/"
        "TransactionManager/ExecutorEngine",
        "- CMakeLists.txt - new recovery_test target; moved catalog_test "
        "after minidb_table's definition since its new persistence "
        "tests need a real TableHeap to read rows back",
        "",
        "## Critical bug fix - read_all_records() silently broke all later writes",
        "A manual smoke test (CREATE TABLE/INSERT/INSERT/BEGIN/INSERT/"
        ".quit, then restart and SELECT) showed an uncommitted "
        "transaction's row surviving a restart, contradicting the "
        "passing recovery_test.cpp suite. Root cause: read_all_records() "
        "always exits its read loop by reading past end-of-file, which "
        "leaves eofbit/failbit set on the underlying std::fstream. A "
        "stream with failbit set silently no-ops every later operation - "
        "including the seekp()/write() calls flush() performs - until "
        "explicitly cleared, and the function never cleared it before "
        "returning. RecoveryManager calls read_all_records() once at "
        "REPL startup, before any statement has been logged; every "
        "append_log()/flush() call for the rest of that process's "
        "lifetime then silently stopped reaching disk, with no "
        "exception anywhere to reveal it. This was invisible to every "
        "existing test, since none of them write through the same "
        "LogManager instance after reading from it. Fixed with a single "
        "log_file_.clear() at the end of read_all_records(). Verified "
        "by rebuilding minidb.exe and rerunning the exact smoke test: "
        "the uncommitted row is now correctly undone on restart, and "
        "the database remains fully writable afterward (confirmed with "
        "a follow-up INSERT and UPDATE in the same restarted session). "
        "Added 2 regression tests asserting writes still persist after "
        "an earlier read_all_records() call.",
        "",
        "## Other bug fixes",
        "- Lock leak on secondary exception: if undo (during ROLLBACK "
        "or implicit abort) itself threw - e.g. an index existed on a "
        "VARCHAR column the original write's own index loop had already "
        "failed on - the abort() call that releases locks was skipped, "
        "permanently leaking the lock and hanging any later statement "
        "on the same row. Fixed by wrapping undo in try/catch in both "
        "call sites so abort() always runs, re-throwing the original "
        "(or undo's own) exception afterward.",
        "- Undo logic in both ExecutorEngine and RecoveryManager now "
        "gates every index-key computation behind a TypeId::INTEGER/"
        "BIGINT check, so undo never re-throws on an index whose entry "
        "was never created by the original (also-throwing) write.",
        "- A rid_remap map is threaded through both undo loops: since "
        "this storage engine never reuses a deleted slot, undoing a "
        "Delete by re-inserting always produces a new RID, and any "
        "earlier write on the same logical row (replayed later in the "
        "reverse-order loop) must redirect through this map to find the "
        "row's current physical location.",
        "",
        "## Agents used",
        "- Wave 0 (orchestrator, not delegated): LogRecord.table_name, "
        "LogManager read-back/destructor-flush, implicit-abort undo fix",
        "- Wave 1 (orchestrator, not delegated): frozen RecoveryManager "
        "header contract",
        "- Wave 2 (3 parallel agents): Module 10 prerequisite tests; "
        "RecoveryManager implementation; recovery_test.cpp integration "
        "tests",
        "- Catalog persistence (1 agent): page 1 convention, "
        "load_catalog()/persist_catalog()/initialize_empty_catalog(), "
        "10 new catalog_test.cpp tests",
        "- Several follow-up fixes (orchestrator, not delegated): the "
        "lock-leak hang bug, the CMake link-ordering issue, and the "
        "read_all_records() failbit bug diagnosed via the manual "
        "smoke test above",
        "",
        "## Test results (ctest)",
        "584/584 tests passed (~7.5s total), up from 548/548 before "
        "this session:",
        "- 12 new RecoveryManager integration tests",
        "- 10 new Catalog persistence tests (including a 250-table "
        "multi-page-chaining test)",
        "- 6 new implicit-abort-undo tests",
        "- 6 new LogManager read-back/destructor-flush tests, including "
        "2 regression tests for the read_all_records() bug",
        "- 548/548 pre-existing tests still pass (no regressions)",
        "Build: cmake --build build, zero warnings "
        "(-Wall -Wextra -Wpedantic). A manual smoke test of the rebuilt "
        "minidb.exe across a real process restart (CREATE TABLE, two "
        "committed INSERTs, an uncommitted explicit BEGIN/INSERT, "
        ".quit, restart, SELECT) confirmed the uncommitted row is "
        "correctly undone and the database remains fully writable "
        "afterward - this is exactly the bug the fix above resolved.",
        "",
        "## Security and validation checks",
        "- No new user-facing input surface; recovery and catalog "
        "persistence run automatically at startup with no new "
        "parameters from the user.",
        "- Confirmed CLAUDE.md remains excluded from git via "
        ".gitignore (git ls-files shows no match) before pushing.",
        "- No new third-party dependencies were introduced.",
        "",
        "## Tooling",
        "- No new tool installations - CMake, MinGW-w64, GoogleTest "
        "v1.15.2 (FetchContent), unchanged from prior sessions.",
        "",
        "## Open tasks / next steps",
        "- RecoveryManager is undo-only by design (no redo pass) - "
        "BufferPoolManager already flushes all dirty pages on a clean "
        "shutdown, and a real redo pass would need a new low-level "
        "TablePage capability (writing a tuple at an exact, possibly "
        "not-yet-allocated slot) that was deliberately deferred.",
        "- Indexes are not persisted by Catalog yet - every index must "
        "be recreated with CREATE INDEX after a restart.",
        "- No nested/savepoint transactions and no BEGIN TRANSACTION/"
        "START TRANSACTION syntax variants - both still out of scope.",
        "- No JOIN/GROUP BY support yet at the parser level.",
    ]

    polku = luo_sessioraportti(
        "MiniDB - coding session: crash recovery (RecoveryManager) + "
        "Catalog persistence",
        rivit,
        project_root / "reports",
    )
    print(f"Raportti luotu: {polku}")

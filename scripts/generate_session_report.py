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
        "This session completed Phase 2 AND Phase 3 of the 4-phase "
        "'finish the program' plan (Phase 1 index persistence -> Phase 2 "
        "REDO -> Phase 3 SAVEPOINT transactions -> Phase 4 JOIN/GROUP "
        "BY). Phase 2a (table-row REDO) and Phase 2b (index REDO) were "
        "delivered first; Phase 2b's design changed materially from "
        "what was originally scoped - further analysis found a correct, "
        "much smaller mechanism than the originally-proposed 'log every "
        "B+Tree structural operation' approach - see that design note "
        "below. RecoveryManager now implements full ARIES-style "
        "analysis/redo/undo for both table rows and their indexes, "
        "closing the last gap explicitly documented as out-of-scope when "
        "RecoveryManager was first built. Phase 3 then added SAVEPOINT/"
        "RELEASE SAVEPOINT/ROLLBACK TO SAVEPOINT, nested-BEGIN "
        "transactions, and BEGIN TRANSACTION/START TRANSACTION syntax.",
        "",
        "## Phase 2a - table-row REDO",
        "- src/storage/table_page.hpp/.cpp - new redo_insert_tuple"
        "(slot_num, tuple): idempotently (re-)inserts a tuple at an "
        "exact, previously-recorded slot index, instead of "
        "insert_tuple()'s always-append-next-slot behavior.",
        "- src/storage/table_heap.hpp/.cpp - new redo_insert_tuple"
        "(tuple, rid): thin RID-based wrapper. Also: TableHeap::create() "
        "and insert_tuple()'s page-chaining branch now flush immediately "
        "after TablePage::init() - see design note below.",
        "- src/catalog/catalog.cpp - Catalog::create_table() likewise "
        "flushes its table's first page immediately after init().",
        "- src/concurrency/recovery_manager.hpp/.cpp - recover() now "
        "runs analysis_pass() -> redo_pass() -> undo_pass(). "
        "analysis_pass() collects every Insert/Update/Delete record "
        "(winners and losers alike) into a new all_writes_ list; "
        "redo_pass() replays it in original order via redo_write_record().",
        "",
        "## Design note - why table-row redo needed a synchronous-flush fix",
        "DiskManager::allocate_page() is synchronous: a page's "
        "zero-filled bytes are durably on disk the moment a page_id is "
        "handed out. But TablePage::init() (the header write) goes "
        "through the ordinary buffered path like everything else, so a "
        "real crash could leave a page as literal zero bytes even "
        "though it was already init()'d in memory - the same zero-fill "
        "ambiguity Catalog's own page 1 handling already had to solve "
        "in an earlier session. Fixed by flushing immediately after "
        "every init() call site, so page *structure* formation is now "
        "synchronously durable the same way page *allocation* already "
        "was - redo only ever needs to replay row-level operations.",
        "",
        "## Phase 2b - index REDO via logical replay, not B+Tree-level WAL logging",
        "Originally scoped as 'log every B+Tree structural operation "
        "(insert/split/remove/coalesce/redistribute) as its own "
        "LogRecordType and replay them exactly' - comparable in size to "
        "the original B+Tree module. Further analysis found a smaller, "
        "equally correct alternative and presented it to the user before "
        "implementing: every index mutation is driven by a table-row "
        "write already fully captured in that row's own LogRecord "
        "(new_tuple is what an Insert/Update indexes; old_tuple is what "
        "a Delete/Update removes). redo_write_record() now recomputes "
        "each affected index's key directly from the SAME record it is "
        "already redoing the table-row effect from, and calls the "
        "ordinary BPlusTree::insert()/remove() again - both "
        "deterministic and naturally idempotent (duplicate insert / "
        "absent-key remove are safe no-ops). Replaying every index "
        "mutation in original order against whatever pages survived a "
        "crash converges to the exact same final tree structure - "
        "including every split the original execution triggered - by "
        "the same induction that makes table-row redo correct. No "
        "changes to BPlusTree itself or any new LogRecordType were "
        "needed. The user explicitly approved this lighter design over "
        "the originally-proposed heavier one once the correctness "
        "argument was laid out.",
        "- src/concurrency/recovery_manager.hpp/.cpp - "
        "redo_write_record() now also loops over "
        "catalog_->get_table_indexes() for each Insert/Update/Delete, "
        "mirroring undo_write_record()'s existing index-maintenance "
        "code with insert/remove roles swapped for redo semantics. "
        "Update/Delete redo needs no extra page read (unlike undo) "
        "since old_tuple/new_tuple are already on the record.",
        "",
        "## Agents used",
        "- Header/interface design (orchestrator, not delegated): every "
        "new method contract (TablePage/TableHeap redo_insert_tuple, "
        "RecoveryManager's full redo_pass()/redo_write_record()/"
        "all_writes_ design for both 2a and 2b) frozen before delegating "
        "implementation, per this project's established 'lock interface "
        "first' pattern.",
        "- 3 agents total: TablePage/TableHeap redo-insert + sync-flush "
        "fix + tests (2a); RecoveryManager redo_pass() table-row "
        "implementation + 6 crash-simulation tests (2a); "
        "redo_write_record()'s index-maintenance extension + 5 more "
        "crash-simulation tests including a forced-split scenario (2b).",
        "",
        "## Phase 3 - SAVEPOINT, nested BEGIN, BEGIN/START TRANSACTION",
        "Added: SAVEPOINT name (pushes a named marker onto the active "
        "transaction's savepoint stack); RELEASE SAVEPOINT name "
        "(discards it and everything pushed after it, without undoing "
        "any data); ROLLBACK TO SAVEPOINT name (undoes every write made "
        "since that savepoint, keeping the savepoint itself active for "
        "repeated use). A BEGIN issued while a transaction is already "
        "open no longer throws - it pushes an unnamed (implicit) "
        "savepoint instead, so a later bare COMMIT/ROLLBACK closes just "
        "that nested level rather than ending the whole transaction. A "
        "*named* savepoint on top of the stack does NOT trigger this "
        "behavior - matching standard SQL, only ROLLBACK TO SAVEPOINT/"
        "RELEASE SAVEPOINT (which target a savepoint by explicit name) "
        "are ever savepoint-scoped; a bare COMMIT/ROLLBACK always acts "
        "on the whole transaction once a named SAVEPOINT is the most "
        "recent thing pushed. Also added BEGIN TRANSACTION and START "
        "TRANSACTION as pure syntactic synonyms for BEGIN.",
        "- No WAL/RecoveryManager changes were needed for any of this - "
        "savepoints are in-memory bookkeeping only; a crash always "
        "undoes an uncommitted transaction's entire write set "
        "regardless of which savepoints existed before it.",
        "- src/concurrency/transaction.hpp/.cpp - new Savepoint struct "
        "(name, is_implicit, write_set_index) and "
        "push_savepoint()/get_savepoints()/find_savepoint()/"
        "erase_savepoints_from()/truncate_write_set() on Transaction.",
        "- src/parser/tokenizer.hpp/.cpp, ast.hpp, parser.hpp/.cpp - new "
        "TRANSACTION/START/SAVEPOINT/RELEASE/TO keywords; new "
        "SavepointStatement/ReleaseSavepointStatement/"
        "RollbackToSavepointStatement AST nodes; parse_begin() handles "
        "BEGIN [TRANSACTION] and START TRANSACTION; parse_rollback() "
        "branches into ROLLBACK TO SAVEPOINT name.",
        "- src/executor/executor_engine.hpp/.cpp - handle_begin()/"
        "handle_commit()/handle_rollback() updated for the nested-BEGIN/"
        "savepoint decision rule; new handle_savepoint()/"
        "handle_release_savepoint()/handle_rollback_to_savepoint(); the "
        "prior whole-transaction-only undo helper generalized to "
        "undo_transaction_writes_from(txn, boundary_index), so a "
        "savepoint-bounded rollback reuses the exact same per-record "
        "undo logic as a full ROLLBACK.",
        "",
        "## Test results (ctest)",
        "630/630 tests passed (~8.2s total), up from 610/610 at the "
        "start of this session:",
        "- 5 new TablePage redo_insert_tuple tests",
        "- 4 new TableHeap-level tests, including one confirming a "
        "freshly created page's header survives a deliberately skipped "
        "destructor (the synchronous-flush fix verified directly)",
        "- 6 new RecoveryManager table-row crash-simulation tests, the "
        "most important being a committed and an uncommitted INSERT on "
        "the SAME never-flushed page netting out correctly after "
        "recovery",
        "- 5 new RecoveryManager index-redo tests, the most important "
        "being a forced leaf split (leaf_max_size=3, 10 sequential "
        "inserts) entirely unflushed before the simulated crash, with "
        "every key still findable afterward - directly proving the "
        "logical-replay correctness argument, not just simple no-split "
        "inserts",
        "- 610/610 pre-existing tests still pass (no regressions)",
        "Sanity-checked the index-redo tests by temporarily reverting "
        "just the new index-maintenance code and confirming 4 of 5 "
        "tests (including the forced-split one) genuinely failed "
        "without it, then restored the real implementation and "
        "reconfirmed 630/630.",
        "Build: cmake --build build, zero warnings "
        "(-Wall -Wextra -Wpedantic). A real OS-level crash simulation "
        "(SIGKILL against the actual minidb.exe binary, via a named "
        "pipe feeding stdin) was attempted but proved unreliable in "
        "this Windows/Git-Bash environment - native-exe stdin-handle "
        "translation through an MSYS FIFO did not behave "
        "deterministically, an environment limitation unrelated to "
        "MiniDB's own code. Relied instead on recovery_test.cpp's "
        "already-proven non-RAII raw-pointer crash simulation "
        "technique, which deterministically reproduces 'WAL durable, "
        "data page not yet flushed' without real process termination. "
        "A normal-operation (no-crash) smoke test of the rebuilt "
        "minidb.exe across a restart with an index present also "
        "confirmed no regressions in everyday usage.",
        "",
        "## Test results (ctest) - Phase 3",
        "667/667 tests passed, up from 630/630 after Phase 2:",
        "- 7 new Transaction unit tests (savepoint push/shadowing/"
        "find/erase, write-set truncation)",
        "- 6 new tokenizer tests for the 5 new keywords",
        "- 13 new parser tests (BEGIN TRANSACTION/START TRANSACTION "
        "equivalence, bare START error, SAVEPOINT/RELEASE SAVEPOINT/"
        "ROLLBACK TO SAVEPOINT happy paths and error cases)",
        "- 11 new end-to-end ExecutorEngine tests against a real table: "
        "named-savepoint rollback, repeatable rollback-to-the-same-"
        "savepoint, release-does-not-undo-data, cascading release of "
        "nested savepoints, nested BEGIN/COMMIT closing only the inner "
        "level, nested BEGIN/ROLLBACK undoing only the inner level's "
        "writes (with a mid-transaction visibility check), a named "
        "savepoint on top still letting a bare COMMIT end the whole "
        "transaction, no-active-transaction errors, unknown-savepoint-"
        "name errors",
        "- One pre-existing test's expectation was intentionally changed "
        "(flagged explicitly, not silently): a nested BEGIN previously "
        "had to throw ExecutionError; it now succeeds (pushes an "
        "implicit savepoint), so that test was renamed and its "
        "assertion flipped from EXPECT_THROW to EXPECT_NO_THROW, with "
        "the rest of its original behavior check (original transaction "
        "stays usable, COMMIT persists both rows) kept intact",
        "- 630/630 pre-existing tests still pass otherwise (no other "
        "regressions)",
        "Manually smoke-tested via the real minidb.exe REPL (not just "
        "ctest): SAVEPOINT + ROLLBACK TO SAVEPOINT correctly discarded "
        "only the row inserted after the savepoint; a nested BEGIN/"
        "ROLLBACK correctly discarded only its own row while the outer "
        "transaction's earlier row survived to COMMIT; both results "
        "were re-verified identical after a full process restart.",
        "",
        "## Security and validation checks",
        "- No new user-facing input surface - recovery runs "
        "automatically at startup with no new parameters from the user.",
        "- Confirmed CLAUDE.md remains excluded from git via "
        ".gitignore (git ls-files shows no match) before pushing.",
        "- No new third-party dependencies were introduced.",
        "",
        "## Tooling",
        "- No new tool installations - CMake, MinGW-w64, GoogleTest "
        "v1.15.2 (FetchContent), unchanged from prior sessions.",
        "",
        "## Open tasks / next steps",
        "- Phase 2 (2a + 2b) and Phase 3 (SAVEPOINT/nested transactions) "
        "complete. Next: Phase 4 (JOIN/GROUP BY/HAVING/aggregate "
        "functions) - by far the largest remaining phase, spanning "
        "tokenizer -> parser -> planner -> executor - awaiting "
        "permission to start.",
        "- No JOIN/GROUP BY support yet at the parser level.",
    ]

    polku = luo_sessioraportti(
        "MiniDB - coding session: crash recovery REDO (Phase 2) + SAVEPOINT/nested transactions (Phase 3)",
        rivit,
        project_root / "reports",
    )
    print(f"Raportti luotu: {polku}")

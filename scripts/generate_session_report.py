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
        "This session implemented Phase 6 / Module 11 (REPL/CLI) and, "
        "in parallel, the Executor-TransactionManager integration that "
        "was explicitly deferred from the previous session (Modules "
        "9-10). The REPL is an interactive read-SQL-execute-print loop "
        "(src/shell/repl.hpp/cpp, src/main.cpp) that owns the full "
        "module stack for one open database file - DiskManager -> "
        "BufferPoolManager -> Catalog -> LogManager -> LockManager -> "
        "TransactionManager -> ExecutorEngine - and supports five "
        "meta-commands (.tables/.schema/.indexes/.help/.quit) plus "
        "ordinary SQL. The integration wires SeqScan/IndexScan to take "
        "shared row locks and Insert/Update/Delete to take exclusive "
        "locks, append WAL records, and record write-set entries, all "
        "gated behind an optional Transaction* so every pre-existing "
        "test (which never sets it) is unaffected. ExecutorEngine now "
        "optionally takes a TransactionManager* and wraps every "
        "statement in its own implicit begin()/commit()/abort(), since "
        "the SQL grammar has no explicit BEGIN/COMMIT yet. Both halves "
        "were built by 4 parallel Wave-2 agents against a small Wave-0/"
        "1 prerequisite (ExecutorContext extension, ExecutorEngine's "
        "execute_with_schema(), the frozen repl.hpp). Final result: "
        "513/513 tests pass.",
        "",
        "## Files created - Module 11 (REPL/CLI)",
        "- src/shell/repl.hpp - REPL class: owns the full dependency "
        "chain (the original suunnitelma sketch showed only an "
        "ExecutorEngine member, which cannot work standalone since "
        "ExecutorEngine borrows non-owning pointers); run() reads "
        "lines, buffers until a trailing ';', routes '.'-prefixed "
        "lines to meta-commands immediately",
        "- src/shell/repl.cpp - full implementation: execute_and_print "
        "catches ParseError/PlanError/ExecutionError and prints a "
        "one-line message instead of crashing the session; print_table "
        "renders a header + Value::to_string() per cell + row count",
        "- src/shell/README.md - module overview",
        "- src/main.cpp - entry point; takes db_path from argv[1] with "
        "a relative default (\"minidb.db\"), never a hardcoded "
        "user-specific path",
        "- tests/shell/repl_logic_test.cpp - 19 tests (construction "
        "against fresh/reopened temp files, trim() and "
        "type_to_string() helper coverage)",
        "",
        "## Files created - Executor-TransactionManager integration",
        "- tests/concurrency/executor_transaction_integration_test.cpp "
        "- 23 tests covering auto-commit-per-statement, WAL file "
        "growth, insert/update/delete visibility across statements, "
        "a thrown statement not blocking subsequent ones, two "
        "ExecutorEngine instances updating different rows concurrently "
        "without blocking, and backward compatibility with no "
        "TransactionManager at all",
        "",
        "## Files modified",
        "- src/executor/executor.hpp - ExecutorContext gained optional "
        "Transaction*/LockManager*/LogManager* fields, all defaulting "
        "to nullptr",
        "- src/executor/executor_engine.hpp/cpp - new optional "
        "TransactionManager* constructor parameter; new "
        "execute_with_schema() (added for the REPL's column headers); "
        "run() begins/commits/aborts a Transaction around each "
        "statement when a TransactionManager is configured",
        "- src/executor/seq_scan_executor.cpp, index_scan_executor.cpp "
        "- take a shared lock on every row read, when ctx_->txn is set",
        "- src/executor/insert_executor.cpp, update_executor.cpp, "
        "delete_executor.cpp - take an exclusive lock, append a WAL "
        "record, and record a write-set entry around their mutation, "
        "when ctx_->txn is set",
        "- src/concurrency/transaction_manager.hpp/cpp - added "
        "get_lock_manager()/get_log_manager() accessors (see bug fix "
        "below)",
        "- src/catalog/catalog.hpp/cpp - added get_table_names() for "
        "the REPL's .tables command",
        "- CMakeLists.txt - new minidb_shell library + minidb "
        "executable + repl_logic_test + "
        "executor_transaction_integration_test; reordered Module 10's "
        "block before Module 9's so minidb_executor can link "
        "minidb_concurrency",
        "",
        "## Bug fix - ExecutorEngine never wired lock_manager/log_manager",
        "The integration-test agent caught, before any test even ran, "
        "that ExecutorEngine::run() set ctx_.txn from "
        "txn_manager_->begin() but never set ctx_.lock_manager or "
        "ctx_.log_manager - TransactionManager exposed no accessor for "
        "its own private LogManager*/LockManager* members, so there "
        "was no way for ExecutorEngine to reach them. Every executor's "
        "new locking/logging code only checked `ctx_->txn != nullptr` "
        "before calling into ctx_->lock_manager/ctx_->log_manager, so "
        "this would have null-pointer-dereferenced on the very first "
        "transactional statement. Fixed by adding "
        "get_lock_manager()/get_log_manager() to TransactionManager and "
        "having ExecutorEngine::run() pull both from the same "
        "TransactionManager* it already holds - guaranteeing they can "
        "never drift out of sync with the instance commit()/abort() "
        "actually releases locks and flushes through.",
        "",
        "## Test-writing lessons (4 test fixes after the first failing run)",
        "- This project's SQL grammar (Module 7's BinaryOp) has no "
        "arithmetic operator (+/-/*//) - only comparison and logical "
        "operators. A test using `UPDATE ... SET balance = balance + "
        "1` silently did nothing useful rather than throwing (the "
        "+ token simply isn't part of any valid expression production); "
        "fixed by using two literal-constant UPDATEs instead, which "
        "tests the same underlying claim (sequential updates on one "
        "row don't block each other).",
        "- 3 tests expected ExecutionError for a missing table/column, "
        "but the Planner (Module 8) already validates table/column "
        "existence and throws PlanError before the statement ever "
        "reaches an executor - the executors' own equivalent checks "
        "are effectively unreachable through the full ExecutorEngine "
        "pipeline (they only fire for a hand-built PlanNode that "
        "bypasses the Planner, as a few older executor-level tests "
        "already do). Fixed by expecting PlanError and updating each "
        "test's comment to describe what is actually being proven "
        "(a statement rejected before begin() leaves nothing to block "
        "a later one).",
        "",
        "## Agents used",
        "- Wave 1 (1 agent): frozen src/shell/repl.hpp + README",
        "- Wave 2 (4 parallel agents): REPL implementation (repl.cpp + "
        "main.cpp + tests); scan-executor shared locking; DML-executor "
        "exclusive locking + WAL + write-set; integration test file",
        "- 1 follow-up fix (orchestrator, not delegated - small and "
        "mechanical): TransactionManager accessor gap + 4 test-"
        "expectation corrections",
        "The integration-test agent's most valuable contribution was "
        "catching the lock_manager/log_manager wiring gap purely by "
        "reading the actual current executor code rather than trusting "
        "the summary it was given - exactly the kind of bug a test-"
        "focused agent should be expected to surface.",
        "",
        "## Test results (ctest)",
        "513/513 tests passed (~6.4s total), up from 479/479 before "
        "this session:",
        "- 19 new REPL tests (construction, trim/type_to_string helpers)",
        "- 23 new Executor-TransactionManager integration tests",
        "- 479/479 pre-existing tests still pass (no regressions)",
        "Build: cmake --build build, no warnings "
        "(-Wall -Wextra -Wpedantic). A manual smoke test of the built "
        "minidb.exe (CREATE TABLE, INSERT, .tables, .schema, SELECT, "
        "UPDATE, DELETE, .indexes, .help, .quit, piped via stdin) "
        "confirmed correct end-to-end behavior beyond what ctest alone "
        "covers.",
        "",
        "## Security and validation checks",
        "- main.cpp takes its database path from argv[1] with a "
        "relative default, never a hardcoded absolute or user-specific "
        "path.",
        "- Every new locking/logging code path is gated behind "
        "`ctx_->txn != nullptr`, so a misconfigured caller gets the "
        "pre-integration (no locking, no logging) behavior rather than "
        "a crash.",
        "- Confirmed CLAUDE.md remains excluded from git via "
        ".gitignore (git ls-files shows no match) before pushing.",
        "- No new third-party dependencies were introduced.",
        "",
        "## Tooling",
        "- No new tool installations - CMake, MinGW-w64, GoogleTest "
        "v1.15.2 (FetchContent), unchanged from prior sessions.",
        "",
        "## Open tasks / next steps",
        "- Commit e2297af pushed to GitHub (origin/master).",
        "- RecoveryManager (ARIES-style crash recovery) remains "
        "deferred to a future module.",
        "- TransactionManager::abort() still does not undo row "
        "mutations already performed before a statement threw - this "
        "is the same documented limitation as before, now also "
        "inherited by the REPL and ExecutorEngine's implicit abort().",
        "- No explicit BEGIN/COMMIT/ROLLBACK SQL syntax exists yet - "
        "every statement auto-commits individually; a future module "
        "could extend the grammar to support real multi-statement "
        "transactions.",
        "- No JOIN/GROUP BY support yet at the parser level.",
        "- All 24 modules in the original suunnitelma are now either "
        "complete or explicitly deferred (RecoveryManager); remaining "
        "work is integration tests / benchmarks (Phase 6's other two "
        "items) or returning to the deferred RecoveryManager.",
    ]

    polku = luo_sessioraportti(
        "MiniDB - coding session: Phase 6 Module 11 - REPL/CLI + "
        "Executor-TransactionManager integration",
        rivit,
        project_root / "reports",
    )
    print(f"Raportti luotu: {polku}")

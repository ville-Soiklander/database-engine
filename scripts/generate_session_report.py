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
        "This session implemented Phase 4 / Modules 9 and 10 in "
        "parallel: the Executor (Volcano/pull-based query execution "
        "model) and the Transaction Manager & Write-Ahead Log. Per the "
        "suunnitelma's own dependency lists, Module 9 depends only on "
        "Planner/TableHeap/B+Tree/Catalog and Module 10 depends only "
        "on DiskManager/LogManager/BufferPool - no code dependency "
        "exists between them in this phase, so both were built fully "
        "independently rather than integrated this round. "
        "RecoveryManager (ARIES-style crash recovery) was explicitly "
        "deferred to a future module by user decision. Work followed "
        "the established Wave 1 (frozen headers) / Wave 2 (parallel "
        "implementation + tests) pattern, scaled up to 9 simultaneous "
        "Wave-2 agents across both modules. While running the new "
        "Executor test suites, a latent bug from Phase 1 was uncovered "
        "and fixed (see below). Final result: 479/479 tests pass.",
        "",
        "## Files created - Module 9 (Executor)",
        "- src/executor/executor.hpp - ExecutorContext (Catalog*+"
        "BufferPoolManager* bundle) and the abstract Executor base "
        "(init()/next()/output_schema())",
        "- src/executor/execution_error.hpp - ExecutionError exception",
        "- src/executor/expr_evaluator.hpp/cpp - compare_values() free "
        "function (widens non-VARCHAR Values to double; Value itself "
        "has no ordering operators) and ExprEvaluator for evaluating "
        "AST expressions against a row",
        "- src/executor/seq_scan_executor, index_scan_executor, "
        "filter_executor, projection_executor, sort_executor, "
        "limit_executor (.hpp/.cpp each) - row-producing executors",
        "- src/executor/insert_executor, update_executor, "
        "delete_executor, create_table_executor, create_index_executor, "
        "drop_table_executor (.hpp/.cpp each) - DML/DDL leaf executors; "
        "CreateIndexExecutor backfills existing rows on CREATE INDEX",
        "- src/executor/executor_engine.hpp/cpp - builds an executor "
        "tree from a PlanNode and chains Tokenizer->Parser->Planner->"
        "Optimizer->Executor for end-to-end SQL execution",
        "- src/executor/README.md - module overview and design "
        "rationale",
        "- tests/executor/expr_evaluator_and_query_executor_test.cpp - "
        "~35 tests; tests/executor/dml_ddl_executor_and_engine_test.cpp "
        "- ~25 tests",
        "",
        "## Files created - Module 10 (Transaction Manager & WAL)",
        "- src/concurrency/log_record.hpp - LogRecordType + LogRecord",
        "- src/concurrency/log_manager.hpp/cpp - append-only WAL with "
        "its own fstream (deliberate deviation from DiskManager's "
        "page-block API, which does not fit variable-length records)",
        "- src/concurrency/transaction.hpp/cpp - TxnState, WriteRecord, "
        "Transaction (lock-set bookkeeping)",
        "- src/concurrency/lock_manager.hpp/cpp - strict two-phase "
        "locking with condition-variable blocking; no deadlock "
        "detection (explicit scope boundary)",
        "- src/concurrency/transaction_manager.hpp/cpp - begin/commit/"
        "abort; commit() flushes the WAL Commit record before "
        "releasing locks (durability rule)",
        "- src/concurrency/README.md - module overview, explicit "
        "in/out-of-scope section",
        "- tests/concurrency/log_manager_and_transaction_test.cpp - "
        "~18 tests; tests/concurrency/"
        "lock_manager_and_transaction_manager_test.cpp - 23 tests",
        "",
        "## Bug fix - Catalog/TablePage page initialization",
        "Catalog::create_table() allocated a fresh page for a new "
        "table's first_page_id but never called TablePage::init() on "
        "it. The first TableHeap::insert_tuple() against that table "
        "then read free_space_ptr as 0, underflowed it, and wrote out "
        "of bounds (memcpy segfault, confirmed via gdb backtrace). No "
        "test before this session combined Catalog::create_table() "
        "with a real TableHeap write - table_heap_test.cpp always used "
        "the separate TableHeap::create() factory, bypassing Catalog "
        "entirely. The new Module 9 Executor tests were the first to "
        "exercise this path. Fix: create_table() now calls "
        "TablePage::init() itself before unpinning the page. This "
        "introduced a circular library dependency (minidb_catalog "
        "needing TablePage, which lived in minidb_table, which already "
        "depends on minidb_catalog for Schema) - resolved by inlining "
        "Tuple's three Schema-free methods (from_raw/get_length/"
        "get_data) into tuple.hpp and splitting table_page.cpp into "
        "its own minidb_page library beneath both minidb_catalog and "
        "minidb_table.",
        "",
        "## Files modified",
        "- src/storage/table_heap.hpp/cpp - added TableHeap::Iterator::"
        "get_rid() (prerequisite for UpdateExecutor/DeleteExecutor)",
        "- src/storage/tuple.hpp/cpp - inlined from_raw()/get_length()/"
        "get_data() (see bug fix above)",
        "- src/catalog/catalog.hpp/cpp - create_table() now initializes "
        "the page header (see bug fix above)",
        "- CMakeLists.txt - new minidb_page, minidb_executor, "
        "minidb_concurrency libraries and four new test executables",
        "",
        "## Agents used",
        "- Module 9 Wave 1 (1 agent): TableHeap::get_rid() prerequisite "
        "+ executor headers",
        "- Module 10 Wave 1 (1 agent): concurrency headers",
        "- Module 9 Wave 2 (parallel agents): expr_evaluator + 3 scan/"
        "filter executors; projection/sort/limit executors; insert/"
        "update/delete executors; DDL executors + engine; both test "
        "files",
        "- Module 10 Wave 2 (parallel agents): log_manager + "
        "transaction; lock_manager + transaction_manager; both test "
        "files (one queued in a follow-up round after being missed "
        "in the initial batch)",
        "- 1 follow-up agent: fixed the Catalog/TablePage page-"
        "initialization bug",
        "Several Wave-2 agents reported hitting a session limit at the "
        "end of their run; checking actual on-disk file state showed "
        "most had already completed their writes before the limit "
        "message appeared, and only one test file genuinely needed "
        "re-delegation.",
        "",
        "## Test results (ctest)",
        "479/479 tests passed (~7.7s total), up from 366/366 before "
        "this session:",
        "- ~35 new query-executor tests (SeqScan/IndexScan/Filter/"
        "Projection/Sort/Limit)",
        "- ~25 new DML/DDL executor + end-to-end engine tests",
        "- ~18 new LogManager/Transaction tests",
        "- 23 new LockManager/TransactionManager tests",
        "- 366/366 pre-existing tests still pass (no regressions)",
        "Build: cmake --build build, no warnings "
        "(-Wall -Wextra -Wpedantic).",
        "",
        "## Security and validation checks",
        "- ExecutionError raises descriptive errors for unknown tables/"
        "columns and unsupported index key types rather than crashing "
        "or silently corrupting data.",
        "- LockManager enforces strict two-phase locking; "
        "TransactionManager guarantees the WAL Commit record is "
        "flushed before any lock is released.",
        "- Confirmed CLAUDE.md remains excluded from git via "
        ".gitignore (git ls-files shows no match) before pushing.",
        "- No new third-party dependencies were introduced in either "
        "module.",
        "",
        "## Tooling",
        "- No new tool installations - CMake, MinGW-w64 (GCC, POSIX/"
        "UCRT), GoogleTest v1.15.2 (FetchContent), gdb (bundled with "
        "the MinGW-w64 toolchain) used once to diagnose the page-"
        "initialization segfault.",
        "",
        "## Open tasks / next steps",
        "- Commit 89b05c3 pushed to GitHub (origin/master).",
        "- RecoveryManager (ARIES-style crash recovery) remains "
        "deferred, by explicit user decision, to a future module.",
        "- Module 9 (Executor) and Module 10 (Transaction Manager) "
        "remain unintegrated by explicit user decision this round - "
        "a future module will need to route Insert/Update/Delete "
        "executors through lock acquisition and WAL logging.",
        "- Phase 6 / Module 11: REPL / CLI is the next planned module.",
        "- No JOIN/GROUP BY support yet at the parser level.",
    ]

    polku = luo_sessioraportti(
        "MiniDB - coding session: Phase 4 Modules 9-10 - Executor & "
        "Transaction Manager/WAL",
        rivit,
        project_root / "reports",
    )
    print(f"Raportti luotu: {polku}")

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
        "This session was Phase 2a of the 4-phase 'finish the program' "
        "plan (Phase 1 index persistence -> Phase 2 REDO -> Phase 3 "
        "SAVEPOINT transactions -> Phase 4 JOIN/GROUP BY). Phase 2 was "
        "itself split into 2a (table-row REDO, this session) and 2b "
        "(B+Tree index REDO, a separate, larger follow-up requiring WAL "
        "logging inside the index module itself) after scoping showed "
        "2b alone is comparable in size to the original B+Tree module. "
        "RecoveryManager now implements all three classic ARIES passes "
        "(analysis -> redo -> undo) for table-row data, closing the one "
        "remaining gap explicitly documented as out-of-scope when "
        "RecoveryManager was first built.",
        "",
        "## Files modified",
        "- src/storage/table_page.hpp/.cpp - new redo_insert_tuple"
        "(slot_num, tuple): idempotently (re-)inserts a tuple at an "
        "exact, previously-recorded slot index, instead of "
        "insert_tuple()'s always-append-next-slot behavior. No-op if "
        "the slot already exists; throws if a gap would be created "
        "(violates the forward-replay-in-order invariant redo relies on).",
        "- src/storage/table_heap.hpp/.cpp - new redo_insert_tuple"
        "(tuple, rid): thin RID-based wrapper, mirroring how "
        "insert_tuple()/update_tuple()/mark_delete() already wrap their "
        "TablePage equivalents. Also: TableHeap::create() and "
        "insert_tuple()'s page-chaining branch now call "
        "BufferPoolManager::flush_page() immediately after "
        "TablePage::init() - see bug-fix-shaped design note below.",
        "- src/catalog/catalog.cpp - Catalog::create_table() likewise "
        "flushes its table's first page immediately after init().",
        "- src/concurrency/recovery_manager.hpp/.cpp - recover() now "
        "runs analysis_pass() -> redo_pass() -> undo_pass(), in that "
        "order. analysis_pass() additionally collects every Insert/"
        "Update/Delete record (winners and losers alike) into a new "
        "all_writes_ list. New redo_pass() replays all_writes_ in "
        "original order via new redo_write_record() (Insert -> "
        "TableHeap::redo_insert_tuple(), Update -> update_tuple(), "
        "Delete -> mark_delete() - no new capability needed for the "
        "latter two, since both already took an explicit RID).",
        "",
        "## Design note - why redo needed a synchronous-flush fix, not just a new TablePage method",
        "DiskManager::allocate_page() is synchronous: a page's "
        "zero-filled bytes are durably on disk the moment a page_id is "
        "handed out. But TablePage::init() (the header write - "
        "prev_page_id/next_page_id/free_space_ptr/tuple_count) goes "
        "through the ordinary buffered path like everything else, so a "
        "real crash could leave a page as literal zero bytes even "
        "though it was already init()'d and had rows inserted into it "
        "in memory - the same zero-fill ambiguity Catalog's own page 1 "
        "handling already had to solve in an earlier session. Rather "
        "than teach redo to distinguish 'never initialized' from "
        "'initialized but lost in a crash' (which would need the WAL "
        "to log page-structural events too, not just row data), the "
        "three init() call sites now flush immediately afterward - "
        "page *structure* formation is now synchronously durable the "
        "same way page *allocation* already was, so redo only ever "
        "needs to replay row-level operations.",
        "",
        "## Scope decision - index (B+Tree) redo deferred to Phase 2b",
        "Discussed directly with the user: B+Tree pages go through the "
        "same buffered path as table pages, so an index's structural "
        "state (splits, coalesce/redistribute) can still be lost in a "
        "real crash today. Two designs were considered - rebuild every "
        "index from scratch via a post-recovery table scan (small, "
        "reuses the existing CREATE INDEX backfill mechanism, but not "
        "'real' ARIES redo and costs a full rescan on every recovery "
        "run with any loser/winner writes), versus full WAL-logged "
        "B+Tree redo (logging every insert/split/remove/coalesce as its "
        "own LogRecordType and replaying them exactly). The user chose "
        "the full WAL-logged approach - this is Phase 2b, scoped "
        "separately since it requires threading WAL logging through "
        "every BPlusTree mutation (a dependency that class has never "
        "had before), comparable in size to the original B+Tree module.",
        "",
        "## Agents used",
        "- Header/interface design (orchestrator, not delegated): "
        "TablePage::redo_insert_tuple()'s and TableHeap::"
        "redo_insert_tuple()'s exact contracts, and RecoveryManager's "
        "full updated class-level docs/redo_pass()/redo_write_record()/"
        "all_writes_ declarations - all written and frozen before "
        "delegating implementation, per this project's established "
        "'lock interface first' pattern",
        "- 2 parallel agents: TablePage/TableHeap redo-insert + the "
        "three synchronous-flush call sites + tests; RecoveryManager's "
        "redo_pass()/redo_write_record() implementation + 6 new crash-"
        "simulation tests in recovery_test.cpp",
        "",
        "## Test results (ctest)",
        "625/625 tests passed (~8.3s total), up from 610/610 before "
        "this session:",
        "- 5 new TablePage redo_insert_tuple tests (fresh insert, "
        "idempotent no-op, throw on a gap, sequential 3-row build-up, "
        "false on a genuinely full page)",
        "- 4 new TableHeap-level tests, including one confirming a "
        "freshly created page's header survives a deliberately skipped "
        "destructor (the synchronous-flush fix verified directly)",
        "- 6 new RecoveryManager crash-simulation tests, the most "
        "important being a committed INSERT and an uncommitted INSERT "
        "on the SAME never-flushed page: after recovery the committed "
        "row is present and the uncommitted one is gone - this is the "
        "single test proving 'redo everything, then undo losers' nets "
        "out correctly",
        "- 610/610 pre-existing tests still pass (no regressions)",
        "Build: cmake --build build, zero warnings "
        "(-Wall -Wextra -Wpedantic). A real OS-level crash simulation "
        "(SIGKILL against the actual minidb.exe binary mid-execution, "
        "via a named pipe feeding stdin) was attempted but proved "
        "unreliable in this Windows/Git-Bash environment - native-exe "
        "stdin-handle translation through an MSYS FIFO did not behave "
        "deterministically, an environment limitation unrelated to "
        "MiniDB's own code. Relied instead on recovery_test.cpp's "
        "already-proven non-RAII raw-pointer crash simulation technique "
        "(the same one that caught real bugs in the prior session), "
        "which deterministically reproduces 'WAL durable, data page "
        "not yet flushed' without needing real process termination.",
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
        "- Phase 2a complete. Phase 2b (B+Tree index redo via WAL "
        "logging threaded through every BPlusTree mutation) is next, "
        "by explicit user choice - awaiting permission to start it, or "
        "to move on to Phase 3 (SAVEPOINT/nested transactions) or "
        "Phase 4 (JOIN/GROUP BY) instead.",
        "- No nested/savepoint transactions and no BEGIN TRANSACTION/"
        "START TRANSACTION syntax variants yet.",
        "- No JOIN/GROUP BY support yet at the parser level.",
    ]

    polku = luo_sessioraportti(
        "MiniDB - coding session: REDO pass for table-row crash recovery (Phase 2a)",
        rivit,
        project_root / "reports",
    )
    print(f"Raportti luotu: {polku}")

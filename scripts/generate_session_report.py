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
        "This session delivered Phase 4c-2a and Phase 4c-2b, completing "
        "Phase 4c and the ENTIRE 4-phase 'finish the program' plan. "
        "4c-2a added LEFT OUTER JOIN and join chains of any length "
        "(previously capped at exactly 2 tables). 4c-2b added standard "
        "SQL three-valued NULL logic (NULL = UNKNOWN propagating through "
        "AND/OR/NOT and comparisons), making LEFT OUTER JOIN's "
        "NULL-filled unmatched rows genuinely usable in WHERE/ON/HAVING/"
        "ORDER BY, not just displayable.",
        "",
        "## A foundational gap discovered mid-implementation, fixed with the user's approval",
        "While implementing 4c-2a, it was discovered that a NULL Value "
        "did not survive ANY Tuple round-trip - even a purely in-memory "
        "one, not just disk persistence - because Tuple's byte format "
        "had no way to distinguish a NULL column from a real zero/empty "
        "value. Left unfixed, LEFT OUTER JOIN's unmatched rows would "
        "have silently shown fake zeros/empty strings instead of NULL "
        "(e.g. a department id of 0 indistinguishable from 'no "
        "department'), and Phase 4c-2b's three-valued logic would have "
        "had no real NULL to detect at all. The user was presented with "
        "the tradeoff (a contained but foundational storage-layer fix "
        "vs. a faster but SQL-incorrect workaround) and chose the "
        "correct fix: a per-column NULL bitmap was added to Schema/"
        "Tuple's byte layout (Schema::null_bitmap_bytes(), folded into "
        "tuple_size()/column_offset(); Tuple's constructor sets a bit "
        "per NULL value, get_value() checks the bit before "
        "deserializing). The blast radius stayed contained as expected: "
        "only catalog.cpp/tuple.cpp plus a handful of pre-existing tests "
        "with hardcoded byte-offset/length literals needed updating "
        "(every literal was recomputed from the new formula, not "
        "guessed); TablePage/TableHeap/BufferPoolManager needed no "
        "changes at all, since they treat tuple bytes opaquely. Any "
        "pre-existing .db file from manual testing becomes unreadable "
        "under the new byte layout - an accepted, one-time cost for a "
        "development project; freshly created databases are unaffected.",
        "",
        "## A second gap found via manual smoke-testing, confirming 4c-2b's necessity",
        "After 4c-2a was implemented and verified (2-table LEFT JOIN "
        "correctly showed NULL for an unmatched row), a manual REPL "
        "smoke test of a 3-table chain (employees LEFT JOIN departments "
        "... LEFT JOIN projects ...) threw 'cannot compare a NULL "
        "value': the second join's ON condition was comparing a column "
        "that the first join had already NULL-filled. This confirmed "
        "that Phase 4c-2b's three-valued logic was not merely a "
        "nice-to-have but a hard requirement for LEFT JOIN chains to "
        "work at all once more than one join is involved. After 4c-2b "
        "was implemented, the exact same query was re-run independently "
        "and now returns the correct result (unmatched row's columns "
        "all NULL) with no error.",
        "",
        "## What was built (4c-2a - LEFT OUTER JOIN + N-table chains)",
        "- src/parser/tokenizer.hpp/.cpp - LEFT, OUTER keywords.",
        "- src/parser/ast.hpp - JoinKind gained LeftOuter (was "
        "Inner-only).",
        "- src/parser/parser.cpp/.hpp - parse_join_clause() recognizes "
        "LEFT [OUTER] JOIN alongside [INNER] JOIN.",
        "- src/planner/planner.cpp/.hpp - build_from_clause() now "
        "builds a left-deep chain of any length (the previous 2-table "
        "cap, enforced with a hardcoded PlanError, was removed); each "
        "JoinPlanNode's kind is copied from its own JoinClause, so a "
        "chain may freely mix INNER and LEFT OUTER joins.",
        "- src/executor/join_executor.cpp/.hpp - new "
        "current_left_matched_ tracking: once the right side is "
        "exhausted for a left row that matched nothing, a LEFT OUTER "
        "join emits one NULL-filled fallback row before moving on.",
        "- src/catalog/catalog.cpp/.hpp, src/storage/tuple.cpp/.hpp - "
        "the NULL bitmap fix described above.",
        "",
        "## What was built (4c-2b - three-valued NULL logic)",
        "- src/executor/expr_evaluator.cpp/.hpp - compare_values() no "
        "longer throws on NULL (NULLS-FIRST ordering: two NULLs equal, "
        "NULL sorts before any non-null value); evaluate_binary()'s "
        "comparison operators return UNKNOWN (a NULL boolean) "
        "immediately if either operand is NULL, never reaching "
        "compare_values(); AND/OR implement the standard SQL "
        "three-valued truth table (FALSE/TRUE dominate their operator, "
        "otherwise UNKNOWN propagates); evaluate_unary()'s NOT of NULL "
        "is NULL; new shared is_true() helper (non-null BOOLEAN, equal "
        "to true) is now the single place that decides 'did this "
        "predicate pass'.",
        "- src/executor/filter_executor.cpp, seq_scan_executor.cpp, "
        "join_executor.cpp, update_executor.cpp, delete_executor.cpp, "
        "aggregate_executor.cpp, group_aggregate_executor.cpp - every "
        "existing ad-hoc boolean-truthiness check (WHERE, ON, HAVING) "
        "now goes through is_true(), so an UNKNOWN result correctly "
        "excludes a row instead of throwing or misbehaving.",
        "- src/executor/aggregate_executor.cpp - AggregateAccumulator "
        "now skips a row whose evaluated aggregate argument is NULL, "
        "for every function except COUNT(*), matching the SQL standard.",
        "",
        "## Agents used",
        "- Header/interface design (orchestrator, not delegated): the "
        "full JoinKind::LeftOuter / N-table chain design, the "
        "Schema::null_bitmap_bytes() storage-layer fix, and the "
        "is_true()/compare_values()/evaluate_binary()/evaluate_unary()/ "
        "AggregateAccumulator three-valued-logic contracts - all frozen "
        "before delegating implementation, across separate design "
        "rounds for 4c-2a and 4c-2b.",
        "- 3 agents (sequential): the first implemented 4c-2a's JOIN "
        "logic itself (and, working within the pre-fix codebase, "
        "discovered and clearly flagged the NULL/Tuple round-trip gap "
        "rather than silently working around it); the second "
        "implemented the NULL bitmap storage fix plus tightened the "
        "first agent's workaround tests back to real NULL assertions; "
        "the third implemented 4c-2b's three-valued logic end-to-end.",
        "",
        "## Test results",
        "822/822 tests passing, up from 789/789 at the start of this "
        "session (18 new in the 4c-2a JOIN round, 15 more in the 4c-2b "
        "round). Build clean under -Wall -Wextra -Wpedantic, zero "
        "warnings.",
        "New tests cover: LEFT OUTER JOIN with unmatched left rows "
        "(genuinely NULL output columns, not fake zero/empty defaults), "
        "3-table chains mixing INNER and LEFT OUTER, a regression check "
        "that all-rows-matched LEFT JOIN behaves like INNER JOIN, the "
        "NULL bitmap's byte-offset arithmetic, compare_values()'s "
        "NULLS-FIRST contract, all 9 combinations of "
        "TRUE/FALSE/UNKNOWN x TRUE/FALSE/UNKNOWN for AND and OR, NOT of "
        "NULL, every aggregate function skipping NULL inputs except "
        "COUNT(*), and an end-to-end regression test for the exact "
        "chained-LEFT-JOIN bug described above.",
        "Manually smoke-tested via the real minidb.exe REPL, twice "
        "(once after 4c-2a, once independently after 4c-2b): a 2-table "
        "LEFT JOIN correctly shows NULL for an unmatched department; "
        "the 3-table chained LEFT JOIN that threw an error after 4c-2a "
        "alone now correctly returns the unmatched row with every "
        "downstream column NULL, with no error, after 4c-2b.",
        "",
        "## Tooling note",
        "On this machine, `ctest`/`gtest_discover_tests` intermittently "
        "fails certain test binaries with exit code 0xc0000139 "
        "immediately after a fresh build - confirmed (again, "
        "independently) to be a transient environment artifact, not a "
        "real failure. Running every affected binary directly, or "
        "simply re-running ctest, resolves it with no code changes.",
        "",
        "## Security and validation checks",
        "- No new user-facing SQL grammar was added (no IS NULL/IS NOT "
        "NULL operator, no NOT NULL constraint enforcement) - this "
        "session's scope was strictly existing-semantics correctness.",
        "- catalog.hpp/tuple.hpp's NULL bitmap change was the one "
        "deliberate exception to this project's 'never touch the "
        "foundational storage headers' rule, made only after explicit "
        "user approval of the tradeoff.",
        "- Confirmed CLAUDE.md remains excluded from git via "
        ".gitignore before any commit.",
        "- No new third-party dependencies were introduced.",
        "",
        "## Open tasks / next steps",
        "- The entire 4-phase 'finish the program' plan (Phase 1-3, 4a, "
        "4b-1, 4b-2, 4c-1, 4c-2a, 4c-2b) is now functionally complete "
        "and tested.",
        "- Four local commits are not yet pushed to GitHub - ask the "
        "user for permission before pushing in the next session.",
        "- After pushing, ask the user whether anything else is needed "
        "before considering the program finished - there is no "
        "pre-planned next phase.",
    ]

    polku = luo_sessioraportti(
        "MiniDB - coding session: LEFT OUTER JOIN + three-valued NULL logic (Phase 4c-2, plan complete)",
        rivit,
        project_root / "reports",
    )
    print(f"Raportti luotu: {polku}")

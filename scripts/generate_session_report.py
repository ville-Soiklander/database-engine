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
        "This session delivered Phase 4b-1 of the 4-phase 'finish the "
        "program' plan's final phase. Phase 4 was split into 4a "
        "(aggregate functions, prior session, complete) -> 4b-1 (GROUP "
        "BY, this session) -> 4b-2 (HAVING, not yet started) -> 4c "
        "(JOIN, not yet started). SELECT now supports GROUP BY col "
        "[, col ...], producing one result row per distinct combination "
        "of grouping column values, with the select list free to "
        "interleave plain group-by columns and aggregate calls in any "
        "order (both \"SELECT dept, COUNT(*)\" and \"SELECT COUNT(*), "
        "dept\" work, preserving whichever order was written).",
        "",
        "## Scope confirmed with the user before implementing",
        "- Full order-preserving SELECT-list support (column-then-"
        "aggregate or aggregate-then-column, freely interleaved) - the "
        "alternative considered was a smaller restriction (group-by "
        "columns always before aggregates), but the user chose the "
        "more correct, fully general option once the tradeoff was clear.",
        "- HAVING will support referencing aggregates (e.g. "
        "HAVING COUNT(*) > 5) once built - necessary for HAVING to be "
        "useful at all - but is explicitly deferred to a separate round "
        "(4b-2), not touched this session at all (no HAVING tokenizer/"
        "parser/planner/executor code exists yet).",
        "- Phase 4b split into 4b-1 (GROUP BY only) -> 4b-2 (HAVING), "
        "mirroring Phase 2's 2a/2b split pattern.",
        "",
        "## A larger refactor than first scoped, confirmed before proceeding",
        "Supporting arbitrary column/aggregate interleaving required "
        "replacing SelectStatement's Phase 4a fields (columns: plain "
        "names only, aggregates: aggregate calls only - two separate, "
        "non-interleaved vectors) with a single order-preserving "
        "select_items field. This touched the ordinary (non-aggregate) "
        "SELECT path and the whole-table aggregate path internally (both "
        "now read from select_items instead) and required updating a few "
        "pre-existing Phase 4a parser tests that inspected the old fields "
        "directly - their observable behavior is unchanged, only the "
        "field they inspect to verify it. This was surfaced and confirmed "
        "with the user explicitly before implementing, rather than "
        "either silently doing the smaller workaround or silently taking "
        "on the larger refactor.",
        "",
        "## What was built",
        "- src/parser/ast.hpp - new SelectItemKind/SelectItem (replacing "
        "the old columns/aggregates fields); SelectStatement gained "
        "group_by.",
        "- src/parser/tokenizer.hpp/.cpp - new GROUP keyword (BY already "
        "existed from ORDER BY).",
        "- src/parser/parser.hpp/.cpp - parse_select_list() now builds "
        "one order-preserving list; parse_select() parses GROUP BY via "
        "the existing plain-identifier-list parser (GROUP BY items are "
        "never aggregate calls).",
        "- src/planner/plan_node.hpp - new PlanNodeType::GroupAggregate, "
        "GroupSelectItem, GroupAggregatePlanNode. Plan shape: Scan -> "
        "[Filter] -> GroupAggregate -> [Sort] -> [Limit] - unlike the "
        "whole-table aggregate case, Sort/Limit ARE allowed here, since "
        "multiple result rows are now meaningfully orderable/limitable.",
        "- src/planner/planner.hpp/.cpp - plan_select() now dispatches "
        "3 ways (group_by present -> aggregate-only -> ordinary). New "
        "plan_select_group_by(): validates every GROUP BY column exists, "
        "validates every plain select-list column is itself a grouping "
        "key, validates ORDER BY keys exist in the GROUPED output schema "
        "specifically (not the original table schema, since grouping "
        "already collapsed the row shape by the time Sort runs). The "
        "per-aggregate validation/type-resolution logic is shared (not "
        "duplicated) between this and the whole-table aggregate path.",
        "- src/executor/aggregate_executor.hpp/.cpp - extracted the "
        "per-aggregate accumulation/finalization logic (Count/Sum/Avg/"
        "Min/Max, DISTINCT dedup, the empty-set identity-vs-throw rule) "
        "into a new, separately reusable AggregateAccumulator class, so "
        "the whole-table and grouped paths share it instead of "
        "duplicating it.",
        "- src/executor/group_aggregate_executor.hpp/.cpp (new) - groups "
        "rows via a linear scan comparing each row's grouping-column "
        "values against groups seen so far (this engine's Value type "
        "has no hash function - the same tradeoff already accepted for "
        "DISTINCT-inside-aggregate dedup). One AggregateAccumulator per "
        "aggregate select-item per group; a plain select-item's value is "
        "read directly from the group's first-encountered row.",
        "",
        "## Design note - why zero input rows means zero output rows here, unlike whole-table aggregates",
        "A group only exists because at least one row had that "
        "particular combination of grouping-column values. Zero "
        "(filtered) input rows means zero groups, which means zero "
        "output rows - there is no single fallback group to report "
        "identity/throw values for, unlike a whole-table aggregate query "
        "(which always produces exactly one row even over zero input "
        "rows). A useful consequence: AggregateAccumulator's \"Avg/Min/"
        "Max throw on an empty set\" rule can never actually fire for a "
        "group - every group that exists has at least one row by "
        "construction.",
        "",
        "## Agents used",
        "- Header/interface design (orchestrator, not delegated): the "
        "full select_items/group_by AST redesign, GroupAggregatePlanNode/"
        "GroupSelectItem, the AggregateAccumulator extraction contract, "
        "and the full GroupAggregateExecutor header, all frozen before "
        "delegating implementation.",
        "- 1 agent: all .cpp implementations across tokenizer/parser/"
        "planner/two executors, fixing pre-existing Phase 4a code to "
        "compile against the new AST shape, plus the full test suite.",
        "",
        "## Test results (ctest)",
        "719/719 tests passed, up from 697/697 before this session:",
        "- 1 new tokenizer test (GROUP keyword)",
        "- 4 new parser tests (column-then-aggregate order preserved, "
        "aggregate-then-column reversed order preserved, multi-column "
        "GROUP BY, GROUP BY+ORDER BY+LIMIT together)",
        "- 9 new planner tests (simple group-by shape, order preservation "
        "through planning - not just parsing, plain-column-not-a-"
        "grouping-key rejected, SELECT * rejected, nonexistent GROUP BY "
        "column rejected, SUM-on-VARCHAR rejected via the shared helper, "
        "ORDER BY on a group column builds Sort, ORDER BY on a column "
        "outside the output schema rejected, LIMIT builds Limit)",
        "- 9 new end-to-end executor tests against a multi-department "
        "table: basic GROUP BY count, reversed column order verified via "
        "the output schema itself (not just values), SUM/AVG/MIN/MAX per "
        "group, DISTINCT correctly scoped PER GROUP (not globally "
        "deduplicated across groups), WHERE-beneath-GROUP-BY, "
        "multi-column grouping, ORDER BY/LIMIT on grouped results, and "
        "the critical zero-groups case (WHERE excludes every row -> "
        "zero rows returned, not one row with a zero count)",
        "- 697/697 pre-existing tests still pass - a handful needed their "
        "literal field access updated (old columns/aggregates fields -> "
        "select_items) to compile against the new AST shape, but verify "
        "the exact same observable behavior as before",
        "Build: cmake --build build, zero warnings "
        "(-Wall -Wextra -Wpedantic).",
        "Manually smoke-tested via the real minidb.exe REPL against a "
        "5-row, 2-department table: GROUP BY count per department, "
        "reversed column order, SUM/AVG per department, WHERE excluding "
        "everything (correctly 0 rows), and GROUP BY + ORDER BY + LIMIT "
        "together - every result matched hand-computed expectations "
        "exactly.",
        "",
        "## Security and validation checks",
        "- No new user-facing input surface beyond the SQL grammar "
        "itself.",
        "- Confirmed CLAUDE.md remains excluded from git via "
        ".gitignore (git ls-files shows no match) before pushing.",
        "- No new third-party dependencies were introduced.",
        "",
        "## Tooling",
        "- No new tool installations - CMake, MinGW-w64, GoogleTest "
        "v1.15.2 (FetchContent), unchanged from prior sessions.",
        "",
        "## Open tasks / next steps",
        "- Phase 4b-1 (GROUP BY) complete. Next: Phase 4b-2 (HAVING, "
        "including aggregate-aware expression parsing so HAVING can "
        "reference aggregate calls) or Phase 4c (JOIN) - awaiting "
        "permission to start either.",
        "- No HAVING support yet at any layer.",
        "- No JOIN support yet at the parser level.",
    ]

    polku = luo_sessioraportti(
        "MiniDB - coding session: GROUP BY support (Phase 4b-1)",
        rivit,
        project_root / "reports",
    )
    print(f"Raportti luotu: {polku}")

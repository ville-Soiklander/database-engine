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
        "This session delivered Phase 4c-1, the first half of Phase 4c -"
        "the LAST piece of the entire 4-phase 'finish the program' plan. "
        "Phase 4c is split into 4c-1 (this session: table aliases + "
        "exactly 2-table INNER JOIN) and 4c-2 (future: LEFT OUTER JOIN, "
        "3+ table chains, three-valued NULL comparison logic). SELECT "
        "now supports an explicit `JOIN ... ON ...` clause between "
        "exactly two tables, with optional aliases on either side "
        "(including self-joins, e.g. resolving a manager's name via "
        "employees.manager_id -> employees.id on the same table). Column "
        "references may be table-qualified (`e.id`) anywhere a column "
        "name appears - WHERE/ON/HAVING expressions, the SELECT list, "
        "GROUP BY, and ORDER BY.",
        "",
        "## Scope confirmed with the user before implementing",
        "- LEFT OUTER JOIN's unmatched-row NULL-filling needs full "
        "three-valued SQL logic (NULL = UNKNOWN propagating through AND/"
        "OR/NOT and comparisons) to be genuinely usable, not just "
        "displayable - the user chose to implement this properly in "
        "4c-2 rather than ship a documented 'comparing a NULL column "
        "throws' limitation.",
        "- Phase 4c split into 4c-1 (aliases + 2-table INNER JOIN) -> "
        "4c-2 (LEFT OUTER + N-table chains + three-valued logic), "
        "mirroring the project's established per-phase splitting pattern.",
        "",
        "## A real gap discovered mid-session, fixed via a confirmed follow-up round",
        "After the first implementation pass, table-qualified columns "
        "(`e.id`) worked inside WHERE/ON/HAVING expressions but NOT in "
        "the SELECT list, GROUP BY, or ORDER BY - meaning `SELECT "
        "e.name, d.name FROM employees e JOIN departments d ON ...` "
        "(the single most natural JOIN query shape, whenever both "
        "tables share a column name) could not be written at all. This "
        "was surfaced explicitly and confirmed with the user as worth "
        "fixing immediately (a follow-up round, '4c-1b') rather than "
        "deferring - the AST's SelectItem/OrderByClause/GROUP BY-list "
        "shapes were extended to carry an optional table qualifier, "
        "resolved the same way a WHERE clause's column references "
        "already are.",
        "",
        "## Key architectural decision - column aliasing without touching catalog.hpp",
        "Schema/Column (catalog.hpp) have no notion of 'which table a "
        "column came from' - they are foundational, shared by every "
        "other module (storage, indexing, catalog itself), so this "
        "phase deliberately avoided adding a table-tag field there. "
        "Instead, the Planner renames each joined table's columns ONCE, "
        "at the leaf scan, from \"name\" to \"<alias>.<name>\" - only the "
        "name STRING changes; type/length/nullable/primary_key are "
        "copied through unchanged, so tuple byte layout (which depends "
        "only on those other fields) is completely unaffected. A "
        "JoinPlanNode itself never renames anything - it only "
        "concatenates its two already-alias-qualified children's "
        "schemas. This means every existing plan stage above a scan "
        "(Filter, Aggregate, GroupAggregate, Sort, Projection, Limit) "
        "works completely unmodified on top of a JoinPlanNode, exactly "
        "as it would on top of a plain scan - none of them needed to "
        "change at all for JOIN to compose with everything already "
        "built (whole-table aggregates, GROUP BY, HAVING, WHERE, ORDER "
        "BY, LIMIT). For a non-join query, this renaming never happens "
        "at all - every pre-existing query's output column names are "
        "byte-for-byte unchanged.",
        "",
        "## What was built",
        "- src/parser/tokenizer.hpp/.cpp - JOIN, INNER, AS keywords.",
        "- src/parser/ast.hpp - JoinKind/JoinClause; SelectStatement "
        "gained table_alias + joins; OrderByClause and the new "
        "GroupByItem (replacing GROUP BY's old bare-string list) gained "
        "an optional table_name qualifier; SelectItem gained the same "
        "for its Column case.",
        "- src/parser/parser.cpp/.hpp - parse_optional_table_alias(), "
        "parse_join_clause(), and a new shared "
        "parse_qualified_column_name() helper (table.column grammar) "
        "reused by the SELECT list, GROUP BY, and ORDER BY parsing - NOT "
        "by parse_column_name_list(), which stays qualifier-free since "
        "CREATE TABLE/INSERT's column lists must never accept one.",
        "- src/planner/plan_node.hpp - new JoinPlanNode (nested-loop "
        "join of exactly two children on an ON condition; output_schema "
        "is simply both children's columns concatenated - no renaming "
        "happens at this node, only at each leaf scan beneath it).",
        "- src/planner/planner.cpp/.hpp - new build_from_clause() "
        "(resolves the FROM/JOIN chain into either a plain scan or a "
        "JoinPlanNode with alias-qualified leaf schemas) and "
        "check_column_resolves_or_throw() (the ahead-of-time planning "
        "counterpart of ExprEvaluator's resolution algorithm below - "
        "returns the column's ACTUAL resolved name, which callers use "
        "to rewrite a SelectItem/OrderByClause/GroupByItem to a plain "
        "name before handing it to ProjectionPlanNode/SortPlanNode/"
        "GroupAggregatePlanNode, none of which need to understand "
        "qualifiers themselves).",
        "- src/executor/expr_evaluator.cpp/.hpp - "
        "evaluate_column_ref()'s resolution algorithm generalized: a "
        "qualified reference (e.id) tries an exact \"alias.name\" match "
        "first, falling back to ignoring the qualifier entirely if not "
        "found (preserving every pre-existing non-join query's "
        "behavior, including the pre-JOIN quirk where a wrong qualifier "
        "on a single-table query was silently ignored rather than "
        "rejected); an unqualified reference matches either an exact "
        "name or a dot-suffix, throwing \"ambiguous column reference\" if "
        "more than one column matches.",
        "- src/executor/join_executor.hpp/.cpp (new) - nested-loop join: "
        "for each left row, the entire right child is re-iterated from "
        "the start (via a second init() call - the only join algorithm "
        "this engine implements, acceptable for a teaching engine over "
        "small tables).",
        "- src/executor/executor_engine.cpp - dispatch case for "
        "PlanNodeType::Join.",
        "",
        "## Agents used",
        "- Header/interface design (orchestrator, not delegated): the "
        "full JoinKind/JoinClause/JoinPlanNode design, the column-"
        "aliasing-without-touching-catalog.hpp strategy, "
        "build_from_clause()/check_column_resolves_or_throw()'s "
        "contracts, ExprEvaluator's generalized resolution algorithm, "
        "and (for the 4c-1b follow-up round) the qualifier extensions "
        "to SelectItem/OrderByClause/GroupByItem - all frozen before "
        "delegating implementation, across two rounds.",
        "- 2 agents (sequential): the first implemented the base 2-table "
        "INNER JOIN (tokenizer/parser/planner/executor + tests) and "
        "explicitly flagged the SELECT-list/GROUP BY/ORDER BY "
        "qualification gap rather than silently shipping around it; the "
        "second closed that gap once the user confirmed it should be "
        "fixed immediately.",
        "",
        "## Test results",
        "789/789 tests passing, up from 779/779 before this session's "
        "second round (37 new in round 1, 10 more in round 2; "
        "742/742 before round 1). Build clean under "
        "-Wall -Wextra -Wpedantic, zero warnings.",
        "New tests cover: basic 2-table INNER JOIN with aliased columns, "
        "unmatched left rows correctly EXCLUDED (the key INNER-vs-OUTER "
        "behavior), self-joins, duplicate-alias rejection, joining a "
        "nonexistent table, ambiguous unqualified column references, "
        "JOIN combined with WHERE/ORDER BY+LIMIT/GROUP BY+HAVING, and "
        "(round 2) explicitly table-qualified SELECT-list/GROUP BY/"
        "ORDER BY items - including a regression check that unqualified "
        "queries written before JOIN existed still resolve identically.",
        "Manually smoke-tested via the real minidb.exe REPL against a "
        "3-employee, 2-department table where BOTH tables have a "
        "`name` column: `SELECT e.name, d.name ... JOIN ...` returned "
        "correctly paired names; `GROUP BY d.name HAVING COUNT(*) > 1` "
        "correctly kept only Engineering (2 employees); "
        "`ORDER BY e.id` resolved correctly despite `id` existing in "
        "both tables; an unqualified `SELECT name` against the same "
        "join correctly threw \"ambiguous column reference 'name'\" "
        "instead of silently picking one side.",
        "",
        "## Tooling note",
        "On this machine, `ctest`/`gtest_discover_tests` intermittently "
        "fails certain test binaries with exit code 0xc0000139 "
        "(STATUS_ENTRYPOINT_NOT_FOUND) immediately after a fresh build "
        "- this surfaces to the user as a native Windows error dialog "
        "popping up on an unrelated .exe. Confirmed (independently, by "
        "the orchestrator) to be a transient environment artifact: "
        "running every affected test binary directly, immediately "
        "afterward, passes 100% of the time with no code changes. "
        "Re-running ctest, or simply invoking the built .exe files "
        "directly, both work around it.",
        "",
        "## Security and validation checks",
        "- No new user-facing input surface beyond the SQL grammar "
        "itself.",
        "- catalog.hpp (Column/Schema) was deliberately never touched - "
        "confirmed by both agents and by the orchestrator's own review "
        "of the diff.",
        "- Confirmed CLAUDE.md remains excluded from git via "
        ".gitignore before pushing.",
        "- No new third-party dependencies were introduced.",
        "",
        "## Open tasks / next steps",
        "- Phase 4c-1 (table aliases + 2-table INNER JOIN, with full "
        "qualified-column support in every clause) is complete. Phase "
        "4c-2 (LEFT OUTER JOIN, 3+ table chains, three-valued NULL "
        "comparison logic) is the only remaining piece of the entire "
        "project plan.",
        "- No LEFT OUTER JOIN support yet at any layer - the AST's "
        "JoinKind enum still has only one value (Inner).",
        "- JOIN chains are capped at exactly 2 tables - a third "
        "JoinClause is rejected with PlanError, not silently truncated.",
    ]

    polku = luo_sessioraportti(
        "MiniDB - coding session: table aliases + 2-table INNER JOIN (Phase 4c-1)",
        rivit,
        project_root / "reports",
    )
    print(f"Raportti luotu: {polku}")

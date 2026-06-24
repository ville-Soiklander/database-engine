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
        "This session delivered Phase 4a of the 4-phase 'finish the "
        "program' plan's final phase (Phase 4: JOIN/GROUP BY/HAVING/"
        "aggregate functions). Phase 4 was split into 4a (standalone "
        "aggregate functions, this session) -> 4b (GROUP BY/HAVING, not "
        "yet started) -> 4c (JOIN, not yet started), since the full "
        "scope was confirmed to be by far the largest remaining phase. "
        "SELECT now supports COUNT(*), COUNT/SUM/AVG/MIN/MAX(expr), and "
        "DISTINCT inside any of them (e.g. COUNT(DISTINCT dept)) - "
        "without GROUP BY yet, so an aggregate query always collapses "
        "its (optionally filtered) input into exactly one result row.",
        "",
        "## Scope confirmed with the user before implementing",
        "- JOIN (Phase 4c, not this session): INNER + LEFT OUTER JOIN, "
        "explicit JOIN...ON syntax only (no comma-joins), chains of 2+ "
        "tables.",
        "- Aggregates (this session): COUNT/SUM/AVG/MIN/MAX, WITH "
        "DISTINCT support inside them.",
        "- Empty-result-set convention (this engine has no NULL "
        "representation for stored data, so SQL's standard 'return "
        "NULL' was not available): COUNT/SUM return their mathematical "
        "identity element (0); AVG/MIN/MAX, which have no such "
        "identity, throw ExecutionError instead of fabricating a "
        "misleading value.",
        "- Mixed plain-column+aggregate SELECT lists (e.g. `SELECT "
        "dept, COUNT(*) FROM t`) and ORDER BY/LIMIT alongside an "
        "aggregate query are both rejected with a clear PlanError in "
        "4a - both only become meaningful once GROUP BY (4b) exists.",
        "",
        "## What was built",
        "- src/parser/ast.hpp - new AggregateFunc enum (Count/Sum/Avg/"
        "Min/Max), new ExprKind::Aggregate, new AggregateExpr node "
        "(func, is_count_star, distinct, argument). SelectStatement "
        "gained a new `aggregates` field; the pre-existing `columns`/"
        "select_star fields and every consumer of them (ordinary, "
        "non-aggregate SELECT - by far the common case) were left "
        "completely untouched.",
        "- src/parser/tokenizer.hpp/.cpp - new COUNT/SUM/AVG/MIN/MAX "
        "keywords (DISTINCT already existed from SELECT DISTINCT).",
        "- src/parser/parser.hpp/.cpp - new parse_select_list(): each "
        "SELECT-list item is either a plain identifier or an "
        "aggregate-function call; mixing is allowed to PARSE (rejecting "
        "it is the Planner's job, a semantic check, not a syntax one).",
        "- src/planner/plan_node.hpp - new PlanNodeType::Aggregate, "
        "AggregateSpec, AggregatePlanNode. Plan shape for an aggregate "
        "query is always exactly Scan -> [Filter] -> Aggregate - no "
        "Sort/Projection/Limit ever wraps it (see restrictions above).",
        "- src/planner/planner.hpp/.cpp - new plan_select_aggregate(): "
        "validates the restrictions above, gates SUM/AVG to numeric "
        "columns (INTEGER/BIGINT/FLOAT/DOUBLE), determines each "
        "aggregate's output type (Count always BIGINT; Sum widens to "
        "BIGINT or stays DOUBLE; Avg always DOUBLE; Min/Max keep the "
        "argument's own type), and renders a display name for each "
        "output column (e.g. \"COUNT(*)\", \"AVG(salary)\").",
        "- src/executor/aggregate_executor.hpp/.cpp (new) - eagerly "
        "scans the entire (filtered) child in init(), accumulating one "
        "running count/sum/min-max per aggregate spec; DISTINCT dedup "
        "via a linear seen-list (compare_values()) - deliberately "
        "skipped for Min/Max, since a duplicate value cannot change a "
        "minimum or maximum; emits exactly one result row.",
        "",
        "## Agents used",
        "- Header/interface design (orchestrator, not delegated): every "
        "new AST/PlanNode/Executor contract (AggregateExpr, "
        "AggregateSpec/AggregatePlanNode, the full AggregateExecutor "
        "header, plan_select_aggregate()'s exact validation rules and "
        "type-resolution rules) frozen before delegating implementation.",
        "- 1 agent: all .cpp implementations (tokenizer, parser, "
        "planner, two pre-existing ExprKind switches that needed a new "
        "case to stay exhaustive, the new AggregateExecutor, executor "
        "dispatch wiring) plus the full test suite across 4 files.",
        "",
        "## Test results (ctest)",
        "697/697 tests passed, up from 667/667 before this session:",
        "- 3 new tokenizer tests for the 5 new keywords",
        "- 7 new parser tests (all 5 functions, COUNT(*), DISTINCT, a "
        "valid mixed list - parsing a mix is legal, only the Planner "
        "rejects it - and 2 syntax error cases)",
        "- 10 new planner tests (output shape/types for all 5 "
        "functions, SUM/AVG-on-VARCHAR rejected, mixed-column "
        "rejected, ORDER BY/LIMIT rejected, nonexistent column/table "
        "rejected, WHERE+aggregate combined correctly)",
        "- 12 new end-to-end executor tests against a real table: "
        "COUNT(*), COUNT(*)+WHERE, all 4 numeric aggregates together "
        "against hand-computed expected values, COUNT(DISTINCT), "
        "empty-result identity for SUM/COUNT (=0), empty-result throws "
        "for AVG/MIN/MAX, a DOUBLE-column SUM, WHERE+MAX combined",
        "- 667/667 pre-existing tests still pass (no regressions)",
        "Build: cmake --build build, zero warnings "
        "(-Wall -Wextra -Wpedantic) across every touched target.",
        "Manually smoke-tested via the real minidb.exe REPL against a "
        "4-row table: COUNT(*), SUM/AVG/MIN/MAX together, "
        "COUNT(DISTINCT dept), COUNT(*) WHERE combined, MAX WHERE "
        "combined, SUM on zero matching rows (correctly 0), AVG on "
        "zero matching rows (correctly throws), and a mixed SELECT "
        "dept, COUNT(*) (correctly rejected) - every result matched "
        "the hand-computed expected value exactly.",
        "",
        "## Security and validation checks",
        "- No new user-facing input surface beyond the SQL grammar "
        "itself - no file paths, credentials, or external input "
        "introduced.",
        "- Confirmed CLAUDE.md remains excluded from git via "
        ".gitignore (git ls-files shows no match) before pushing.",
        "- No new third-party dependencies were introduced.",
        "",
        "## Tooling",
        "- No new tool installations - CMake, MinGW-w64, GoogleTest "
        "v1.15.2 (FetchContent), unchanged from prior sessions.",
        "",
        "## Open tasks / next steps",
        "- Phase 4a (aggregate functions) complete. Next: Phase 4b "
        "(GROUP BY/HAVING, extending today's single-row aggregate to "
        "one row per group, and lifting the plain-column-plus-aggregate "
        "restriction for columns that ARE in the GROUP BY list) or "
        "Phase 4c (JOIN) - awaiting permission to start either.",
        "- No JOIN support yet at the parser level.",
        "- No GROUP BY/HAVING support yet at the parser level.",
    ]

    polku = luo_sessioraportti(
        "MiniDB - coding session: aggregate functions COUNT/SUM/AVG/MIN/MAX (Phase 4a)",
        rivit,
        project_root / "reports",
    )
    print(f"Raportti luotu: {polku}")

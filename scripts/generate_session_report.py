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
        "This session delivered Phase 4b-2 (HAVING clause), the final "
        "piece of Phase 4b. Phase 4 is split into 4a (aggregate "
        "functions, complete) -> 4b-1 (GROUP BY, complete) -> 4b-2 "
        "(HAVING, this session) -> 4c (JOIN, not yet started, the last "
        "remaining piece of the whole plan). Both whole-table aggregate "
        "queries and GROUP BY queries can now filter their result rows/"
        "groups with HAVING, including the canonical case where the "
        "aggregate being filtered on is never projected in the SELECT "
        "list at all (e.g. \"SELECT dept FROM emp GROUP BY dept HAVING "
        "COUNT(*) > 5\" - COUNT(*) drives the filter but never appears "
        "in the output).",
        "",
        "## Scope confirmed with the user before implementing",
        "- HAVING referencing an aggregate NOT in the SELECT list must "
        "work - this is HAVING's single most common real-world use case "
        "(\"show me groups with more than N rows\" without wanting to "
        "display the count itself), so restricting HAVING to only "
        "already-projected aggregates was rejected as too crippled to "
        "be useful.",
        "- HAVING without GROUP BY (treating the whole table as one "
        "implicit group, e.g. \"SELECT COUNT(*) FROM t HAVING COUNT(*) > "
        "5\") is supported, not rejected as an edge case - the user chose "
        "the more complete option once asked.",
        "",
        "## Key architectural decision",
        "Supporting HAVING required a way to evaluate an aggregate "
        "function call as part of a general boolean expression - "
        "something the engine had never needed before (aggregates had "
        "only ever appeared in the top-level SELECT list, a separate "
        "grammar position). Two designs were considered: (1) introduce a "
        "new AST node kind that REWRITES each AggregateExpr in the "
        "HAVING tree into a reference-by-index into a side-computed "
        "value list, or (2) let ExprEvaluator resolve a SPECIFIC "
        "AggregateExpr node directly, by POINTER IDENTITY, against a "
        "small precomputed (node pointer -> Value) side table, with no "
        "tree rewriting and no new AST node kind at all. Option (2) was "
        "chosen and confirmed with the user - it is the smaller change: "
        "ExprEvaluator gained one new optional constructor parameter and "
        "one new private method; nothing else in the AST or planner's "
        "node-type system needed to grow.",
        "",
        "## What was built",
        "- src/parser/tokenizer.hpp/.cpp - new HAVING keyword.",
        "- src/parser/ast.hpp - SelectStatement gained having_clause "
        "(nullable expression tree, which may contain AggregateExpr "
        "nodes anywhere inside it - not just at the top level the way "
        "the SELECT list requires).",
        "- src/parser/parser.hpp/.cpp - extracted the aggregate-call "
        "grammar (COUNT/SUM/AVG/MIN/MAX(...)) out of parse_select_list() "
        "into its own parse_aggregate_call() method, now shared by "
        "parse_select_list() AND parse_term() (the general primary-"
        "expression parser) - this single change makes aggregate-call "
        "syntax legal in ANY expression position the parser reaches "
        "(HAVING, but also WHERE, SET, VALUES), with the Planner "
        "responsible for rejecting the positions where it is not "
        "semantically meaningful, exactly like every other syntax-vs-"
        "semantics split already used throughout this project. "
        "parse_select() now also parses an optional HAVING clause via a "
        "single parse_expr() call.",
        "- src/planner/plan_node.hpp - both AggregatePlanNode and "
        "GroupAggregatePlanNode gained having_predicate (the cloned "
        "HAVING tree), having_aggregates (every aggregate it "
        "references, computed independently of and NOT deduplicated "
        "against the SELECT list's own aggregates - a deliberate "
        "simplicity tradeoff), and having_aggregate_nodes (parallel "
        "vector of pointers into having_predicate's own tree, used for "
        "the pointer-identity lookup at execution time).",
        "- src/planner/planner.cpp - new contains_aggregate() (rejects "
        "any aggregate found in a WHERE clause, across all three SELECT "
        "planning paths - a WHERE predicate runs per row, before "
        "aggregation could ever have happened, so an aggregate there is "
        "never meaningful) and collect_having_aggregates()/plan_having() "
        "(walks a CLONED HAVING tree, building one AggregateSpec per "
        "AggregateExpr node found via the same shared spec-building "
        "helper Phase 4b-1 introduced - not duplicated). HAVING with "
        "neither GROUP BY nor any SELECT-list aggregate is rejected with "
        "PlanError. One pre-existing assumption broke and was fixed: "
        "clone_expr() previously treated ExprKind::Aggregate as "
        "unreachable (true before HAVING existed, since an aggregate "
        "could only ever appear at the SELECT list's top level, never "
        "nested inside another expression needing cloning) - extended to "
        "clone AggregateExpr nodes properly, a direct, necessary "
        "consequence of HAVING's design rather than a deviation from it.",
        "- src/executor/expr_evaluator.hpp/.cpp - new 3-argument "
        "constructor taking an optional (AggregateExpr*, Value) side "
        "table and a new evaluate_aggregate() method that resolves an "
        "AggregateExpr node to its precomputed value by matching the "
        "EXACT pointer (linear scan - HAVING clauses reference only a "
        "handful of aggregates, so this is not a performance concern). "
        "The pre-existing 2-argument constructor is unchanged: "
        "evaluating an AggregateExpr through it still throws exactly as "
        "before, preserving every pre-existing test's behavior.",
        "- src/executor/aggregate_executor.cpp/.hpp - AggregateExecutor "
        "now builds a SECOND set of accumulators for having_aggregates, "
        "fed in the SAME pass over the child's rows as the regular ones, "
        "then evaluates having_predicate against the finalized result "
        "row - if false, the usual single output row is suppressed "
        "entirely (zero rows, not a fallback row).",
        "- src/executor/group_aggregate_executor.cpp/.hpp - "
        "GroupAggregateExecutor does the same per group: each group gets "
        "its own having_aggregates accumulators alongside its regular "
        "ones, and a group whose having_predicate evaluates to false "
        "contributes no row to the output at all.",
        "",
        "## Agents used",
        "- Header/interface design (orchestrator, not delegated): the "
        "full having_clause/having_predicate/having_aggregates/"
        "having_aggregate_nodes design across ast.hpp, plan_node.hpp, "
        "the new ExprEvaluator constructor, parser.hpp's "
        "parse_aggregate_call() extraction, and every affected class's "
        "doc comments - all frozen before delegating implementation.",
        "- 1 agent: all .cpp implementations (tokenizer, parser, "
        "planner, expr_evaluator, both aggregate executors) plus the "
        "full test suite. The agent's work was interrupted partway "
        "through by a session usage limit and resumed in a second pass "
        "to completion - it correctly picked up from the partial state "
        "left in the working tree rather than redoing finished work.",
        "",
        "## Test results (ctest)",
        "742/742 tests passed, up from 719/719 before this session "
        "(23 new): 2 tokenizer, 6 parser, 8 planner, 7 end-to-end "
        "executor tests, covering: HAVING with/without GROUP BY, an "
        "aggregate referenced only in HAVING (not in the SELECT list), "
        "rejection of HAVING with neither GROUP BY nor a SELECT-list "
        "aggregate, rejection of an aggregate inside a WHERE clause "
        "across all three SELECT planning paths, grouped HAVING "
        "filtering groups correctly, whole-table aggregate HAVING "
        "producing zero rows (not a fallback row) when the condition is "
        "false, and WHERE+HAVING combined in the same query. All 719 "
        "pre-existing tests still pass unmodified.",
        "Build: cmake --build build, zero warnings "
        "(-Wall -Wextra -Wpedantic).",
        "Manually smoke-tested via the real minidb.exe REPL against a "
        "6-row, 3-department table: grouped HAVING filtering by COUNT(*) "
        "and by SUM(salary), a HAVING-only aggregate not present in the "
        "output schema, whole-table HAVING true (1 row) vs. false (0 "
        "rows, the critical case), and WHERE+HAVING combined - every "
        "result matched hand-computed expectations exactly. Also "
        "manually verified both rejection cases (HAVING without GROUP "
        "BY/aggregate, and an aggregate inside WHERE) produce the "
        "intended PlanError messages rather than crashing or silently "
        "misbehaving.",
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
        "- Phase 4b (GROUP BY + HAVING) is now fully complete. Only "
        "Phase 4c (JOIN: INNER + LEFT OUTER, explicit JOIN...ON, 2+ "
        "table chains) remains - the last piece of the entire 4-phase "
        "plan. Once it is done, ask the user if anything else is needed "
        "before considering the program complete.",
        "- No JOIN support yet at any layer (tokenizer/parser/planner/"
        "executor) - table aliases also do not exist yet and will be "
        "needed to disambiguate columns across joined tables.",
    ]

    polku = luo_sessioraportti(
        "MiniDB - coding session: HAVING clause support (Phase 4b-2)",
        rivit,
        project_root / "reports",
    )
    print(f"Raportti luotu: {polku}")

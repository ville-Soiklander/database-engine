#pragma once

#include <string>
#include <vector>

#include "gui/db_session.hpp"
#include "gui/demo_script.hpp"

/**
 * @file app_window.hpp
 * @brief Public interface for MiniDB's graphical demo application's main
 *        window (guided demo walkthrough + free SQL console).
 */

/**
 * Forward declaration - the full GLFW definition is only needed in
 * app_window.cpp. Keeping this header free of a `#include <GLFW/glfw3.h>`
 * means any future file that only needs AppWindow's public interface (e.g.
 * a test) does not have to be able to find/compile against GLFW's headers
 * - the same forward-declaration hygiene storage/tuple.hpp already uses
 * for Schema.
 */
struct GLFWwindow;

namespace minidb {

/**
 * @brief Owns the GLFW window, the ImGui context bound to it (via the
 *        GLFW+OpenGL2 backend), one shared DbSession, and the GUI's two
 *        panels: a guided demo walkthrough and a free SQL console.
 *
 * Constructed once by main_gui.cpp's entry point; run() blocks until the
 * user closes the window. Not copyable (owns a raw GLFW window handle and
 * a non-copyable DbSession).
 */
class AppWindow {
public:
    /**
     * @brief Prepares the demo database, opens a window, and initializes
     *        ImGui.
     *
     * In order: calls `ensure_directory_exists(db_path)` so the demo
     * database's containing directory exists; constructs `session_` by
     * opening (or creating) @p db_path; initializes GLFW, creates an
     * OpenGL2-context window, and creates+binds an ImGui context to it
     * (`ImGui_ImplGlfw_InitForOpenGL` + `ImGui_ImplOpenGL2_Init`).
     * Initializes `demo_steps_` from `build_demo_script()`.
     *
     * @param db_path Path to the demo database file - see
     *        ensure_directory_exists()'s docs in db_session.hpp for how
     *        its containing directory is created. Per this project's
     *        convention, callers resolve this path dynamically (e.g.
     *        relative to the current working directory), never a
     *        hardcoded absolute path.
     *
     * @throws std::runtime_error if GLFW initialization or window/context
     *         creation fails.
     * @throws IOException if DbSession's underlying database/WAL file
     *         cannot be opened (propagated from DbSession's constructor -
     *         see db_session.hpp).
     */
    explicit AppWindow(const std::string& db_path);

    /**
     * @brief Tears down ImGui's OpenGL2/GLFW backends, destroys the ImGui
     *        context, destroys the GLFW window, and terminates GLFW - in
     *        that order (the reverse of construction).
     */
    ~AppWindow();

    AppWindow(const AppWindow&) = delete;
    AppWindow& operator=(const AppWindow&) = delete;
    AppWindow(AppWindow&&) = delete;
    AppWindow& operator=(AppWindow&&) = delete;

    /**
     * @brief Runs the render loop until the user closes the window.
     *
     * Each iteration: polls GLFW events, starts a new ImGui frame, calls
     * render_frame() to build this frame's UI (which may call run_sql()
     * on session_ zero or more times, synchronously, in direct response
     * to a button press that frame - every query in this application is
     * small/local enough that blocking the render thread for its duration
     * is an acceptable, deliberate simplification for a demo tool, not a
     * production GUI), renders ImGui's draw data via the OpenGL2 backend,
     * and swaps buffers. Returns once `glfwWindowShouldClose(window_)` is
     * true (the user clicked the window's close button, or pressed
     * Alt+F4/equivalent).
     */
    void run();

private:
    /**
     * @brief Builds one ImGui frame's entire UI: a top-level tab bar with
     *        two tabs, "Ohjattu demo" (render_demo_panel()) and "Vapaa
     *        SQL-konsoli" (render_console_panel()).
     */
    void render_frame();

    /**
     * @brief Renders the guided-demo tab: the current step's title and
     *        description, its SQL statement(s) in a read-only text block,
     *        each statement's QueryResult (via render_result_table()) -
     *        running the step's statements first if this is the first
     *        time it has been reached (see run_demo_step_if_needed()) -
     *        and "Edellinen"/"Seuraava" navigation buttons (disabled at
     *        the first/last step respectively).
     *
     * Navigating to a PREVIOUSLY-run step only re-displays its already-
     * computed results from step_results_ - it never re-runs that step's
     * statements (re-running e.g. an INSERT a second time would violate a
     * PRIMARY KEY and error out, since this demo's steps are written
     * assuming each runs exactly once, in order - see demo_script.hpp's
     * docs). Only advancing to a step beyond `highest_step_run_` for the
     * first time triggers execution.
     */
    void render_demo_panel();

    /**
     * @brief Renders the free SQL console tab: a multi-line text input
     *        for the user's own SQL, an "Aja" (Run) button that calls
     *        `session_.run_sql()` on the current input and stores the
     *        result in `console_result_`, and - once at least one query
     *        has been run - that result via render_result_table() (a
     *        success table, or a visibly distinct error message if
     *        `!console_result_.ok`).
     */
    void render_console_panel();

    /**
     * @brief Shared result-rendering helper used by both panels: renders
     *        @p result as an ImGui table (one column per
     *        result.column_names entry, one row per result.rows entry)
     *        if `result.ok` and `!result.column_names.empty()`; a short
     *        "OK (N rows)" confirmation if `result.ok` and
     *        `result.column_names.empty()` (a DDL/DML result, using
     *        result.rows_affected); or the error message in a visibly
     *        distinct color (e.g. via `ImGui::TextColored`) if
     *        `!result.ok`.
     *
     * @param imgui_id A unique ImGui ID/label prefix for this table
     *        instance (ImGui requires unique IDs for sibling widgts of
     *        the same type rendered in the same frame - e.g. a step with
     *        multiple statements renders multiple tables in one frame).
     * @param result The result to render.
     */
    static void render_result_table(const char* imgui_id, const QueryResult& result);

    /**
     * @brief Runs every statement in `demo_steps_[step_index]` against
     *        `session_`, storing one QueryResult per statement into
     *        `step_results_[step_index]`, but ONLY if `step_index >
     *        highest_step_run_` (i.e. this step has never been run
     *        before) - otherwise a no-op. Updates `highest_step_run_` to
     *        `step_index` after running.
     *
     * @param step_index Index into `demo_steps_`/`step_results_`. Must be
     *        in `[0, demo_steps_.size())`.
     */
    void run_demo_step_if_needed(int step_index);

    /** @brief The GLFW window this application owns. Never null after a successful constructor. */
    GLFWwindow* window_;

    /** @brief The single database session both panels share. */
    DbSession session_;

    /** @brief Fixed, ordered guided-demo steps - see demo_script.hpp. */
    std::vector<DemoStep> demo_steps_;

    /** @brief Index into demo_steps_ currently shown by render_demo_panel(). */
    int current_step_ = 0;

    /** @brief step_results_[i] holds one QueryResult per statement in demo_steps_[i].statements, populated once that step has been run (see run_demo_step_if_needed()). */
    std::vector<std::vector<QueryResult>> step_results_;

    /** @brief The highest step index run so far, or -1 if no step has run yet - see run_demo_step_if_needed(). */
    int highest_step_run_ = -1;

    /** @brief The free SQL console's current input text (ImGui::InputTextMultiline target buffer). */
    std::string sql_input_;

    /** @brief The free SQL console's most recent run_sql() result. Only meaningful if console_has_result_. */
    QueryResult console_result_;

    /** @brief Whether the console tab has ever run a query yet (suppresses render_result_table() before the first "Aja" click). */
    bool console_has_result_ = false;
};

}  // namespace minidb

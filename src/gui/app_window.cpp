/**
 * @file app_window.cpp
 * @brief Implementation of AppWindow (see app_window.hpp for the full
 *        contract each method must satisfy - this file follows that frozen
 *        contract exactly, including the highest_step_run_ guard against
 *        re-running demo steps when navigating backward).
 */

#include "gui/app_window.hpp"

#include <GLFW/glfw3.h>
#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_opengl2.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cctype>
#include <stdexcept>

namespace minidb {

namespace {

/// Default window size in pixels - large enough to comfortably show a demo
/// step's description plus a several-row result table without scrolling
/// for most of the guided demo's steps.
constexpr int kWindowWidth = 1000;
constexpr int kWindowHeight = 700;

/// WHY trimming before the emptiness check in render_console_panel(): a
/// console input consisting only of whitespace (e.g. the user pressed
/// Enter inside the multiline box without typing anything else) must not
/// be sent to run_sql() - it is not a statement, just blank input.
bool is_blank(const std::string& text) {
    return std::all_of(text.begin(), text.end(), [](unsigned char c) { return std::isspace(c) != 0; });
}

/// WHY this free function exists: member initializers run in declaration
/// order, all before the constructor body, so by the time AppWindow's
/// constructor body could call ensure_directory_exists(db_path),
/// session_'s member initializer (which opens db_path via DbSession's
/// constructor) has already run. Routing db_path through this helper in
/// session_'s own initializer guarantees ensure_directory_exists() runs
/// (for its side effect only - the path itself is returned unchanged)
/// strictly before DbSession's constructor tries to open a file inside a
/// directory that might not exist yet.
std::string prepare_directory(const std::string& path) {
    ensure_directory_exists(path);
    return path;
}

}  // namespace

AppWindow::AppWindow(const std::string& db_path)
    : window_(nullptr), session_(prepare_directory(db_path)) {
    if (!glfwInit()) {
        throw std::runtime_error("AppWindow: glfwInit() failed (no display available?)");
    }

    window_ = glfwCreateWindow(kWindowWidth, kWindowHeight, "MiniDB - graafinen demo", nullptr, nullptr);
    if (window_ == nullptr) {
        glfwTerminate();
        throw std::runtime_error("AppWindow: glfwCreateWindow() failed");
    }

    glfwMakeContextCurrent(window_);
    glfwSwapInterval(1);  // vsync - no reason to redraw faster than the display refresh for this demo tool

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::StyleColorsDark();

    ImGui_ImplGlfw_InitForOpenGL(window_, true);
    ImGui_ImplOpenGL2_Init();

    demo_steps_ = build_demo_script();
    // Sized up front so run_demo_step_if_needed() can index directly into
    // step_results_[step_index] without a bounds/resize check on every call.
    step_results_.resize(demo_steps_.size());
}

AppWindow::~AppWindow() {
    // Reverse of construction order, per this destructor's documented
    // contract in app_window.hpp.
    ImGui_ImplOpenGL2_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(window_);
    glfwTerminate();
}

void AppWindow::run() {
    while (!glfwWindowShouldClose(window_)) {
        glfwPollEvents();

        ImGui_ImplOpenGL2_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();

        render_frame();

        ImGui::Render();

        int display_w = 0;
        int display_h = 0;
        glfwGetFramebufferSize(window_, &display_w, &display_h);
        glViewport(0, 0, display_w, display_h);
        glClearColor(0.10f, 0.10f, 0.12f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);

        ImGui_ImplOpenGL2_RenderDrawData(ImGui::GetDrawData());

        glfwSwapBuffers(window_);
    }
}

void AppWindow::render_frame() {
    // A single full-viewport window hosting the tab bar - simplest layout
    // for a two-panel demo tool, no need for multiple movable ImGui windows.
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->WorkPos);
    ImGui::SetNextWindowSize(viewport->WorkSize);

    constexpr ImGuiWindowFlags kFullscreenFlags = ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                                                    ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar |
                                                    ImGuiWindowFlags_NoBringToFrontOnFocus;

    ImGui::Begin("MiniDB demo", nullptr, kFullscreenFlags);

    if (ImGui::BeginTabBar("MainTabBar")) {
        if (ImGui::BeginTabItem("Ohjattu demo")) {
            render_demo_panel();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Vapaa SQL-konsoli")) {
            render_console_panel();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }

    ImGui::End();
}

void AppWindow::render_demo_panel() {
    // Guarantee the step currently being viewed has results before trying
    // to display them - a no-op if it has already run (see the function's
    // own docs and the highest_step_run_ guard it implements).
    run_demo_step_if_needed(current_step_);

    const DemoStep& step = demo_steps_[static_cast<size_t>(current_step_)];

    ImGui::Text("Vaihe %d / %d", current_step_ + 1, static_cast<int>(demo_steps_.size()));

    ImGui::SeparatorText(step.title.c_str());
    ImGui::TextWrapped("%s", step.description.c_str());
    ImGui::Spacing();

    const std::vector<QueryResult>& results = step_results_[static_cast<size_t>(current_step_)];
    for (size_t i = 0; i < step.statements.size(); ++i) {
        // Read-only SQL text, visually distinct from ordinary prose via a
        // styled, non-editable input box (so it reads as "code", not text).
        std::string sql_copy = step.statements[i];
        ImGui::PushID(static_cast<int>(i));
        ImGui::InputText("##sql", &sql_copy, ImGuiInputTextFlags_ReadOnly);

        std::string table_id = "step_result_" + std::to_string(i);
        if (i < results.size()) {
            render_result_table(table_id.c_str(), results[i]);
        }
        ImGui::PopID();
        ImGui::Spacing();
    }

    ImGui::Separator();

    ImGui::BeginDisabled(current_step_ == 0);
    if (ImGui::Button("Edellinen")) {
        --current_step_;
    }
    ImGui::EndDisabled();

    ImGui::SameLine();

    ImGui::BeginDisabled(current_step_ == static_cast<int>(demo_steps_.size()) - 1);
    if (ImGui::Button("Seuraava")) {
        ++current_step_;
    }
    ImGui::EndDisabled();
}

void AppWindow::render_console_panel() {
    ImGui::TextWrapped("Kirjoita SQL-lause ja paina \"Aja\".");

    ImGui::InputTextMultiline("##sql_console_input", &sql_input_, ImVec2(-1, 120));

    if (ImGui::Button("Aja")) {
        if (!is_blank(sql_input_)) {
            console_result_ = session_.run_sql(sql_input_);
            console_has_result_ = true;
        }
    }

    ImGui::Spacing();
    ImGui::Separator();

    if (console_has_result_) {
        render_result_table("console_result", console_result_);
    }
}

void AppWindow::render_result_table(const char* imgui_id, const QueryResult& result) {
    if (!result.ok) {
        ImGui::TextColored(ImVec4(1.0f, 0.3f, 0.3f, 1.0f), "Virhe: %s", result.error_message.c_str());
        return;
    }

    if (result.column_names.empty()) {
        // DDL/DML statement - no columns to show, just the affected row count.
        ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.4f, 1.0f), "OK (%lld rows)",
                            static_cast<long long>(result.rows_affected));
        return;
    }

    const int column_count = static_cast<int>(result.column_names.size());
    constexpr ImGuiTableFlags kTableFlags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg;

    if (ImGui::BeginTable(imgui_id, column_count, kTableFlags)) {
        for (const std::string& column_name : result.column_names) {
            ImGui::TableSetupColumn(column_name.c_str());
        }
        ImGui::TableHeadersRow();

        for (const std::vector<std::string>& row : result.rows) {
            ImGui::TableNextRow();
            for (const std::string& cell : row) {
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(cell.c_str());
            }
        }

        ImGui::EndTable();
    }
}

void AppWindow::run_demo_step_if_needed(int step_index) {
    if (step_index <= highest_step_run_) {
        // Already run (or an earlier step) - re-running would re-execute
        // e.g. INSERTs and violate a PRIMARY KEY, see this method's docs.
        return;
    }

    const DemoStep& step = demo_steps_[static_cast<size_t>(step_index)];
    std::vector<QueryResult>& results = step_results_[static_cast<size_t>(step_index)];

    results.clear();
    results.reserve(step.statements.size());
    for (const std::string& statement : step.statements) {
        results.push_back(session_.run_sql(statement));
    }

    highest_step_run_ = step_index;
}

}  // namespace minidb

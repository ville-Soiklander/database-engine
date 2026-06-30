/**
 * @file main_gui.cpp
 * @brief Process entry point for MiniDB's graphical demo application.
 *
 * Thin wrapper, mirroring main.cpp's simplicity: resolves the demo
 * database's path and hands off to AppWindow::run() for the entire
 * session. No other logic belongs here - all behavior is implemented and
 * documented in gui/app_window.hpp/.cpp.
 */

#include <iostream>

#include "gui/app_window.hpp"

/**
 * @brief Opens (or creates) the GUI's demo database and runs the
 *        graphical demo application until the user closes the window.
 *
 * WHY a relative default path rather than a hardcoded absolute path: no
 * user-specific or machine-specific path may be embedded in source per
 * this project's security conventions - the demo database always lives at
 * a path resolved relative to the current working directory at runtime.
 *
 * WHY the try/catch: AppWindow's constructor can throw (e.g. if GLFW
 * cannot initialize because no display is available, such as a headless
 * CI environment, or if the database file cannot be opened) - this must
 * fail with a clear one-line message on stderr instead of crashing with
 * an unhandled exception.
 *
 * @return 0 on a normal exit (the user closed the window); 1 if startup
 *         failed.
 */
int main() {
    const std::string db_path = "gui_demo_data/minidb_gui_demo.db";

    try {
        minidb::AppWindow app(db_path);
        app.run();
    } catch (const std::exception& e) {
        std::cerr << "MiniDB GUI: failed to start (" << e.what() << ")" << std::endl;
        return 1;
    }

    return 0;
}

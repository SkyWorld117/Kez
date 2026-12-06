#pragma once

#include <string>
#include <vector>

/**
 * @brief Run the C++ terminal interface (kez tui [--env NAME]).
 *
 * Visualizes Kez's environment, package and installation commands. One transient
 * configuration is used for the operation in progress; changing targets clears it.
 * The target is optional: startup uses --env or a valid KEZ_ACTIVE_ENV, otherwise none.
 * :unuse or :use without arguments clears it. Compiler, MPI and vendor roots use shared prefixes;
 * application roots require a selected environment. Neither selection nor clearing changes the shell.
 * Enter in the environment view selects the highlighted environment or clears it if already targeted.
 * Only explicit :write commands save installation configurations. Appearance preferences
 * are applied through :settings and saved in Kez's existing configuration file.
 * Backend operations run in child
 * processes so fatal errors remain visible in the output pane. Quitting cancels
 * unfinished operations and removes temporary files. Requires terminal input and
 * output. Selecting a target never activates the calling shell. Terminal settings
 * are restored on normal exit, fatal exit and handled signals.
 */
void run_tui(const std::vector<std::string>& arguments);

/**
 * @file main.cpp
 * @brief Entry point for the Kez package manager CLI.
 *
 * Delegates all user interaction and command dispatch to the CLI module.
 * This file exists solely to instantiate the application binary; no
 * argument validation, configuration loading, or error handling occurs
 * here -- those responsibilities belong to the components invoked by
 * run_cli().
 */

#include <cli/cli.hpp>

int main(int argc, char* argv[]) {
    run_cli(argc, argv);
    return 0;
}

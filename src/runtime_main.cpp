/** @file runtime_main.cpp
 * @brief Static runtime tool entry point, independent of YAML and the main CLI.
 */
#include <runtime/elf_runtime.hpp>

int main(int argc, char** argv) {
    return run_runtime_cli(std::vector<std::string>(argv + 1, argv + argc));
}

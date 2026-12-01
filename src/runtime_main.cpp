/** @file runtime_main.cpp
 * @brief Static runtime tool entry point, independent of dynamic libraries and the main CLI.
 */
#include <runtime/elf_runtime.hpp>
#ifndef KEZ_RUNTIME_BOOTSTRAP
#include <image/system.hpp>
#endif

int main(int argc, char** argv) {
    const std::vector<std::string> arguments(argv + 1, argv + argc);
#ifndef KEZ_RUNTIME_BOOTSTRAP
    const int image_status = run_image_runtime_cli(arguments);
    if (image_status >= 0) return image_status;
#endif
    return run_runtime_cli(arguments);
}

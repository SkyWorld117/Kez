#include <cli/argparse.hpp>
#include <cli/cli_utils.hpp>
#include <cli/commands.hpp>
#include <filesystem>
#include <image/builder.hpp>
#include <utils/bash_utils.hpp>
#include <utils/colored_io.hpp>

void execute_image(const CommandArguments& arguments) {
    const auto parsed = parse_image_arguments(arguments);
    if (!parsed.error.empty()) {
        ERROR(parsed.error);
        exit(EXIT_FAILURE);
    }
    if (parsed.action == ImageAction::Help) {
        INFO("Usage: kez image build --output FILE\n"
             "       kez image deploy FILE\n\n"
             "  build   Pack an initialized system and write FILE plus FILE.sha256.\n"
             "  deploy  Extract into the system directory and build the Kez backend.\n\n"
             "Build requires a completed 'kez init'. Deploy requires an empty system directory.");
        return;
    }
    if (parsed.action == ImageAction::Build) {
        build_system_image(parsed.path);
        return;
    }
    const auto script = std::filesystem::path(get_env_var("KEZ_HOME")) / "scripts/image_deploy.sh";
    if (!std::filesystem::is_regular_file(script)) {
        ERROR("Image script does not exist: " + script.string());
        exit(EXIT_FAILURE);
    }
    run_external_command("bash " + shell_single_quote(script.string()) + " " +
                         shell_single_quote(parsed.path));
}

#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <utils/colored_io.hpp>
#include <utils/process.hpp>

namespace {
    [[noreturn]] void process_error(const std::string& message) {
        ERROR(message);
        exit(EXIT_FAILURE);
    }
}  // namespace

ProcessResult run_process(const std::vector<std::string>& arguments, bool clean,
                          const std::filesystem::path& directory) {
    if (arguments.empty()) process_error("Empty runtime subprocess");
    int descriptors[2];
    if (pipe(descriptors) != 0) process_error("Cannot create runtime subprocess pipe");
    const pid_t child = fork();
    if (child < 0) process_error("Cannot fork runtime subprocess");
    if (child == 0) {
        close(descriptors[0]);
        if (dup2(descriptors[1], STDOUT_FILENO) < 0 || dup2(descriptors[1], STDERR_FILENO) < 0)
            _exit(126);
        close(descriptors[1]);
        if (clean) {
            unsetenv("LD_LIBRARY_PATH");
            unsetenv("LD_PRELOAD");
            unsetenv("LD_AUDIT");
        }
        setenv("LC_ALL", "C", 1);
        if (!directory.empty() && chdir(directory.c_str()) != 0) _exit(126);
        std::vector<char*> argv;
        for (const auto& argument : arguments) argv.push_back(const_cast<char*>(argument.c_str()));
        argv.push_back(nullptr);
        execv(argv[0], argv.data());
        _exit(127);
    }
    close(descriptors[1]);
    std::string output;
    char buffer[8192];
    ssize_t size;
    while ((size = read(descriptors[0], buffer, sizeof(buffer))) != 0) {
        if (size < 0) {
            if (errno == EINTR) continue;
            process_error("Cannot read runtime subprocess output");
        }
        output.append(buffer, static_cast<std::size_t>(size));
    }
    close(descriptors[0]);
    int status;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) process_error("Cannot wait for runtime subprocess");
    }
    return {WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status), output};
}

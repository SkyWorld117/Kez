#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <tui/jobs.hpp>
#include <tui/terminal.hpp>
#include <utils/colored_io.hpp>
#include <vector>

namespace tui {
    namespace {
        std::filesystem::path scratch;
        pid_t scratch_owner = -1;
    }  // namespace

    std::filesystem::path create_job_directory() {
        if (scratch_owner == getpid() && !scratch.empty()) return scratch;
        std::error_code error;
        const auto temporary = std::filesystem::temp_directory_path(error);
        if (error) {
            ERROR("Cannot locate temporary directory: " + error.message());
            exit(EXIT_FAILURE);
        }
        const auto pattern = (temporary / "kez-tui-XXXXXX").string();
        std::vector<char> path(pattern.begin(), pattern.end());
        path.push_back('\0');
        if (!mkdtemp(path.data())) {
            ERROR("Cannot create temporary TUI directory");
            exit(EXIT_FAILURE);
        }
        scratch       = path.data();
        scratch_owner = getpid();
        std::atexit(remove_job_directory);
        return scratch;
    }

    void remove_job_directory() {
        if (scratch_owner != getpid() || scratch.empty()) return;
        std::error_code error;
        std::filesystem::remove_all(scratch, error);
        scratch.clear();
        if (error) {
            ERROR("Cannot remove temporary TUI files: " + error.message());
            exit(EXIT_FAILURE);
        }
    }

    void start_job(Job& job, const std::function<void()>& operation) {
        if (job.kind == JobKind::Install) job.progress = job.log.string() + ".progress";
        std::cout.flush();
        std::cerr.flush();
        const int output = open(job.log.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (output < 0) {
            close_terminal();
            ERROR("Cannot open TUI job log");
            exit(EXIT_FAILURE);
        }
        job.pid = fork();
        if (job.pid < 0) {
            close(output);
            close_terminal();
            ERROR("Cannot start TUI job");
            exit(EXIT_FAILURE);
        }
        if (job.pid == 0) {
            if (setpgid(0, 0) != 0) _exit(EXIT_FAILURE);
            for (int sig : {SIGINT, SIGTERM, SIGHUP, SIGWINCH}) signal(sig, SIG_DFL);
            const int input = open("/dev/null", O_RDONLY);
            if (input < 0 || dup2(input, STDIN_FILENO) < 0 || dup2(output, STDOUT_FILENO) < 0 ||
                dup2(output, STDERR_FILENO) < 0)
                _exit(EXIT_FAILURE);
            close(input);
            close(output);
            setenv("TERM", "dumb", 1);
            setenv("NO_COLOR", "1", 1);
            if (!job.progress.empty())
                setenv("KEZ_TUI_PROGRESS", job.progress.c_str(), 1);
            else
                unsetenv("KEZ_TUI_PROGRESS");
            operation();
            std::cout.flush();
            std::cerr.flush();
            std::fflush(nullptr);
            _exit(EXIT_SUCCESS);
        }
        close(output);
        // Either side may win the race to establish the process group.
        if (setpgid(job.pid, job.pid) < 0 && errno != EACCES && errno != ESRCH) {
            kill(job.pid, SIGTERM);
            close_terminal();
            ERROR("Cannot isolate TUI job process group");
            exit(EXIT_FAILURE);
        }
    }

    bool poll_job(Job& job) {
        if (job.status >= 0 || job.pid <= 0) return false;
        if (job.cancelled && std::chrono::steady_clock::now() - job.cancellation_time >=
                                 std::chrono::milliseconds(500))
            kill(-job.pid, SIGKILL);
        int status        = 0;
        const auto result = waitpid(job.pid, &status, WNOHANG);
        if (result == 0 || (result < 0 && errno == EINTR)) return false;
        if (result < 0) {
            close_terminal();
            ERROR("Cannot reap TUI job");
            exit(EXIT_FAILURE);
        }
        job.status = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        if (job.cancelled) kill(-job.pid, SIGKILL);
        return true;
    }

    void stop_job(Job& job) {
        if (job.status < 0 && job.pid > 0 && !job.cancelled) {
            job.cancelled         = true;
            job.cancellation_time = std::chrono::steady_clock::now();
            kill(-job.pid, SIGTERM);
        }
    }

    void finish_job(Job& job) {
        if (job.status >= 0) return;
        stop_job(job);
        for (int i = 0; i < 20 && !poll_job(job); ++i) usleep(25000);
        if (job.status < 0) {
            kill(-job.pid, SIGKILL);
            int status = 0;
            while (waitpid(job.pid, &status, 0) < 0 && errno == EINTR) {
            }
            job.status = 128 + SIGKILL;
        }
    }
}  // namespace tui

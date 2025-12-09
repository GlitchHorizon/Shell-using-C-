#include <iostream>
#include <sstream>
#include <vector>
#include <unistd.h>
#include <sys/wait.h>
#include <signal.h>
#include <termios.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <fcntl.h>

int main() {
    pid_t shell_pgid = tcgetpgrp(STDIN_FILENO);
    // Ignore Ctrl+C and Ctrl+Z in the shell itself
    signal(SIGINT, SIG_IGN);
    signal(SIGTSTP, SIG_IGN);

    while (true) {
        std::cout << "$ " << std::flush;
        std::string command;
        if (!std::getline(std::cin, command))
            break;

        if (command == "exit")
            break;

        if (command.empty())
            continue;

        // ----- Tokenize line into `tokens` -----
        std::vector<std::string> tokens;
        std::istringstream iss(command);
        std::string word;
        while (iss >> word) {
            tokens.push_back(word);
        }
        if (tokens.empty())
            continue;

        // ----- Detect if there's any '|' -----
        bool has_pipe = false;
        for (auto &t : tokens) {
            if (t == "|") { has_pipe = true; break; }
        }

        // ----- builtin: cd (only when not using pipeline) -----
        if (!has_pipe && tokens[0] == "cd") {
            const char *path = tokens.size() > 1 ? tokens[1].c_str() : getenv("HOME");
            if (chdir(path) != 0) {
                perror("chdir");
            }
            continue; // handled this line
        }

        // ----- Handle single '>' output redirection for non-pipeline case -----
        std::string outFile;
        if (!has_pipe) {
            for (size_t i = 0; i < tokens.size(); ++i) {
                if (tokens[i] == ">") {
                    if (i + 1 >= tokens.size()) {
                        std::cerr << "syntax error: > with no file\n";
                        tokens.clear();
                        break;
                    }
                    outFile = tokens[i + 1];
                    tokens.erase(tokens.begin() + i, tokens.begin() + i + 2);
                    break;
                }
            }
            if (tokens.empty())
                continue;
        }

        // ----- Split tokens into pipeline commands by '|' -----
        // cmds: each element is a single command (argv list) in the pipeline
        std::vector<std::vector<std::string>> cmds;
        {
            std::vector<std::string> cur;
            for (size_t i = 0; i < tokens.size(); ++i) {
                if (tokens[i] == "|") {
                    if (cur.empty()) {
                        std::cerr << "syntax error near '|'\n";
                        cmds.clear();
                        break;
                    }
                    cmds.push_back(cur);
                    cur.clear();
                } else {
                    cur.push_back(tokens[i]);
                }
            }
            if (!cur.empty())
                cmds.push_back(cur);
        }
        if (cmds.empty())
            continue;

        // =========================
        // Single command (no pipe)
        // =========================
        if (cmds.size() == 1) {
            std::vector<std::string> &cmd = cmds[0];

            std::vector<char *> argv;
            argv.reserve(cmd.size() + 1);
            for (auto &t : cmd) {
                argv.push_back(&t[0]); // pointer to internal buffer
            }
            argv.push_back(nullptr);

            pid_t pid = fork();
            if (pid < 0) {
                perror("fork");
                continue;
            }

            if (pid == 0) {
                // CHILD
                if (!outFile.empty()) {
                    int fd = open(outFile.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
                    if (fd < 0) {
                        perror("open");
                        _exit(1);
                    }
                    if (dup2(fd, STDOUT_FILENO) < 0) {
                        perror("dup2");
                        close(fd);
                        _exit(1);
                    }
                    close(fd);
                }

                if (setpgid(0, 0) < 0)
                    perror("setpgid(child)");

                signal(SIGINT, SIG_DFL);
                signal(SIGTSTP, SIG_DFL);

                if (tcsetpgrp(STDIN_FILENO, getpid()) < 0)
                    perror("tcsetpgrp(child)");

                execvp(argv[0], argv.data());
                perror("execvp");
                _exit(1);
            } else {
                // PARENT
                if (setpgid(pid, pid) < 0 && errno != EACCES && errno != ENAVAIL) {
                    perror("setpgid(parent)");
                }

                // Ignore SIGTTOU while changing fg process group
                struct sigaction sa_ignore, sa_old;
                memset(&sa_ignore, 0, sizeof(sa_ignore));
                sa_ignore.sa_handler = SIG_IGN;
                sigemptyset(&sa_ignore.sa_mask);
                sa_ignore.sa_flags = 0;

                if (sigaction(SIGTTOU, &sa_ignore, &sa_old) < 0)
                    perror("sigaction(ignore)");
                if (tcsetpgrp(STDIN_FILENO, pid) < 0)
                    perror("tcsetpgrp(parent)");
                if (sigaction(SIGTTOU, &sa_old, nullptr) < 0)
                    perror("sigaction(restore)");

                int status = 0;
                if (waitpid(pid, &status, 0) < 0) {
                    perror("waitpid");
                }
                if (WIFSTOPPED(status)) {
                    std::cout << "\n[Process " << pid << " stopped]\n";
                }

                // Restore terminal to shell
                if (sigaction(SIGTTOU, &sa_ignore, &sa_old) < 0)
                    perror("sigaction(ignore2)");
                if (tcsetpgrp(STDIN_FILENO, shell_pgid) < 0)
                    perror("tcsetpgrp(restore)");
                if (sigaction(SIGTTOU, &sa_old, nullptr) < 0)
                    perror("sigaction(restore2)");
            }

        } else {
            // =========================
            // PIPELINE: cmds.size() >= 2
            // =========================
            size_t n = cmds.size();
            std::vector<int> fds(2 * (n - 1)); // [r0,w0, r1,w1, ...]
            bool pipe_ok = true;

            // Create pipes
            for (size_t i = 0; i < n - 1; ++i) {
                if (pipe(&fds[2 * i]) < 0) {
                    perror("pipe");
                    for (size_t j = 0; j < i; ++j) {
                        close(fds[2 * j]);
                        close(fds[2 * j + 1]);
                    }
                    pipe_ok = false;
                    break;
                }
            }
            if (!pipe_ok)
                continue;

            std::vector<pid_t> pids;
            pids.reserve(n);
            pid_t pgid = 0; // pipeline process group id

            for (size_t i = 0; i < n; ++i) {
                // build argv for cmds[i]
                std::vector<char *> argv;
                argv.reserve(cmds[i].size() + 1);
                for (auto &s : cmds[i])
                    argv.push_back(&s[0]);
                argv.push_back(nullptr);

                pid_t pid = fork();
                if (pid < 0) {
                    perror("fork");
                    // close pipes and kill already forked children
                    for (size_t k = 0; k < fds.size(); ++k) {
                        close(fds[k]);
                    }
                    for (pid_t cp : pids)
                        kill(cp, SIGTERM);
                    goto end_pipeline_wait;
                }

                if (pid == 0) {
                    // CHILD
                    // set PGID for the pipeline
                    if (pgid == 0)
                        pgid = getpid();
                    if (setpgid(0, pgid) < 0)
                        perror("setpgid(child-pipe)");

                    // connect stdin
                    if (i > 0) {
                        int read_fd = fds[2 * (i - 1)];
                        if (dup2(read_fd, STDIN_FILENO) < 0) {
                            perror("dup2(stdin)");
                            _exit(1);
                        }
                    }
                    // connect stdout
                    if (i < n - 1) {
                        int write_fd = fds[2 * i + 1];
                        if (dup2(write_fd, STDOUT_FILENO) < 0) {
                            perror("dup2(stdout)");
                            _exit(1);
                        }
                    }

                    // close all pipe fds in child
                    for (size_t k = 0; k < fds.size(); ++k)
                        close(fds[k]);

                    // restore default signals
                    signal(SIGINT, SIG_DFL);
                    signal(SIGTSTP, SIG_DFL);

                    execvp(argv[0], argv.data());
                    perror("execvp");
                    _exit(1);
                } else {
                    // PARENT
                    if (pgid == 0)
                        pgid = pid;
                    if (setpgid(pid, pgid) < 0 && errno != EACCES && errno != ENAVAIL)
                        perror("setpgid(parent-pipe)");
                    pids.push_back(pid);
                }
            }

            // Parent closes all pipe fds
            for (size_t k = 0; k < fds.size(); ++k)
                close(fds[k]);

            // Give terminal to pipeline PGID (with SIGTTOU ignored)
            {
                struct sigaction sa_ignore, sa_old;
                memset(&sa_ignore, 0, sizeof(sa_ignore));
                sa_ignore.sa_handler = SIG_IGN;
                sigemptyset(&sa_ignore.sa_mask);
                sa_ignore.sa_flags = 0;

                if (sigaction(SIGTTOU, &sa_ignore, &sa_old) < 0)
                    perror("sigaction(ignore-pipe)");
                if (tcsetpgrp(STDIN_FILENO, pgid) < 0)
                    perror("tcsetpgrp(pipeline)");
                if (sigaction(SIGTTOU, &sa_old, nullptr) < 0)
                    perror("sigaction(restore-pipe)");
            }

        end_pipeline_wait:
            // Wait for all children in pipeline (those that exist)
            for (pid_t cp : pids) {
                int status = 0;
                if (waitpid(cp, &status, WUNTRACED) < 0) {
                    perror("waitpid(pipe)");
                }
                if (WIFSTOPPED(status)) {
                    std::cout << "\n[Process " << cp << " stopped]\n";
                }
            }

            // Restore terminal to shell PGID
            {
                struct sigaction sa_ignore, sa_old;
                memset(&sa_ignore, 0, sizeof(sa_ignore));
                sa_ignore.sa_handler = SIG_IGN;
                sigemptyset(&sa_ignore.sa_mask);
                sa_ignore.sa_flags = 0;

                if (sigaction(SIGTTOU, &sa_ignore, &sa_old) < 0)
                    perror("sigaction(ignore-restore-pipe)");
                if (tcsetpgrp(STDIN_FILENO, shell_pgid) < 0)
                    perror("tcsetpgrp(restore-shell)");
                if (sigaction(SIGTTOU, &sa_old, nullptr) < 0)
                    perror("sigaction(restore-restore-pipe)");
            }
        }
    }

    return 0;
}

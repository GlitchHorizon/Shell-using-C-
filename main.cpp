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

int main()
{
    pid_t shell_pgid = tcgetpgrp(STDIN_FILENO);
    // This ignores the Cltr+C of the parent shell so that we dont terminate our working shell
    signal(SIGINT, SIG_IGN);
    signal(SIGTSTP, SIG_IGN);
    while (true)
    {
        std::cout << "$ " << std::flush;
        std::string command;
        if (!std::getline(std::cin, command))
            break;
        if (command == "exit")
        {
            break;
        }
        if (command.empty())
        {
            continue;
        }

        std::vector<std::string> tokens;
        std::istringstream iss(command);
        std::string word;
        // This automatically removes all the extra spaces from the the getline
        while (iss >> word)
        {
            tokens.push_back(word);
        }
        if (tokens.empty())
            continue;
        if (tokens[0] == "cd")
        {
            const char *path = tokens.size() > 1 ? tokens[1].c_str() : getenv("HOME");
            // chdir is meaning as child directory it returns 0 when the the directory actually exists if it doesnt exist then output is not equal to 0 so it returns an output not equal to 0;
            if (chdir(path) != 0)
            {
                perror("childir");
                continue;
            }
        }
        std::vector<char *> argv;
        // Reserve is used to pre allocate location to the vector so when we push_back the vector own its own dont allocate, because for execvp we need a stable memory, no rellocations in the memory.
        argv.reserve(tokens.size() + 1);
        for (auto &t : tokens)
        {
            // [&t[0]] this adds address of the first characeter
            argv.push_back(&t[0]);
        }
        argv.push_back(nullptr);
        pid_t pid = fork();
        if (pid < 0)
        {
            // It is used to give humam readble error messages that is consistent on all the systems not only on the one which you are working on.
            perror("fork");
            continue;
        }
        if (pid == 0)
        {
            if (setpgid(0, 0) < 0)
                perror("setpgid(child)");
            signal(SIGINT, SIG_DFL);
            signal(SIGTSTP, SIG_DFL);

            if (tcsetpgrp(STDIN_FILENO, getpid()) < 0)
                perror("tcsetpgrp(child)");
            execvp(argv[0], argv.data());
            // This is the error line only runs when the execvp rises an error
            perror("execvp");
            _exit(1);
        }

        if (pid > 0)
        {
            if (setpgid(pid, pid) < 0 && errno != EACCES && errno != ENAVAIL)
            {
                perror("setpgid(parent)");
            }
            // Ignore the SIGTTOU for some time and restores the old functionality afterwards
            struct sigaction sa_ignore, sa_old;
            // It fills the entire struct 0 bytes
            memset(&sa_ignore, 0, sizeof(sa_ignore));
            sa_ignore.sa_handler = SIG_IGN;
            sigemptyset(&sa_ignore.sa_mask);
            sa_ignore.sa_flags = 0;
            // sigaction(SIGTTOU, &sa_ignore, &sa_old) This give 0 success and -1 on error
            if (sigaction(SIGTTOU, &sa_ignore, &sa_old) < 0)
                perror("sigaction(ignore)");
            if (tcsetpgrp(STDIN_FILENO, pid) < 0)
                perror("tcsetpgrp(parent)");
            if (sigaction(SIGTTOU, &sa_old, nullptr) < 0)
                perror("sigaction(restore)");
            // setpgid(pid, pid);
            // tcsetpgrp(STDIN_FILENO, pid);
            int status = 0;
            if (waitpid(pid, &status, 0) < 0)
            {
                perror("waitpid");
            }
            if (WIFSTOPPED(status))
            {
                std::cout << "\n[Process" << pid << "stopped]\n";
                if (sigaction(SIGTTOU, &sa_ignore, &sa_old) < 0)
                    perror("sigaction(ignore2)");
                if (tcsetpgrp(STDIN_FILENO, shell_pgid) < 0)
                    perror("tcsetpgrp(restore)");
                if (sigaction(SIGTTOU, &sa_old, nullptr) < 0)
                    perror("sigaction(restore2)");
            }

            // tcsetpgrp(STDIN_FILENO, shell_pgid);
            // for (const auto& t : tokens){
            //     std::cout << "Token: " << t << std::endl;
            // }
            // std::cout << "You entered: " << command << std::endl;
        }
    }
    return 0;
}

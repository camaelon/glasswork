// The program the terminal runs, on a pseudo-terminal.
#pragma once

#include <string>
#include <sys/types.h>
#include <vector>

namespace glasswork {

class Pty {
public:
    ~Pty();

    /** Starts argv (the user's shell when empty) with the terminal's size. */
    bool start(const std::vector<std::string> &argv, int cols, int rows, int widthPx, int heightPx);
    void resize(int cols, int rows, int widthPx, int heightPx);
    void write(const std::string &bytes);

    /** Reads what is there without waiting: >0 bytes read, 0 none yet, -1 the program ended. */
    long read(char *buffer, size_t size);

    int fd() const { return fd_; }
    pid_t pid() const { return pid_; }
    /** The program's exit status, once it has ended (after read returned -1). */
    int exitStatus();

private:
    int fd_ = -1;
    pid_t pid_ = -1;
    int status_ = -1;
};

} // namespace glasswork

#include "pty.h"

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <pwd.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#ifdef __APPLE__
#include <util.h>
#else
#include <pty.h>
#endif

namespace glasswork {

Pty::~Pty() {
    if (fd_ >= 0) close(fd_);
    if (pid_ > 0 && status_ < 0) {
        kill(pid_, SIGHUP);
        waitpid(pid_, nullptr, 0);
    }
}

static std::string userShell() {
    if (const char *s = getenv("SHELL"); s && *s) return s;
    if (const passwd *pw = getpwuid(getuid()); pw && pw->pw_shell) return pw->pw_shell;
    return "/bin/sh";
}

bool Pty::start(const std::vector<std::string> &argv, int cols, int rows, int widthPx, int heightPx) {
    winsize ws{};
    ws.ws_col = (unsigned short)cols;
    ws.ws_row = (unsigned short)rows;
    ws.ws_xpixel = (unsigned short)widthPx;
    ws.ws_ypixel = (unsigned short)heightPx;

    termios tio{};
    tcgetattr(STDIN_FILENO, &tio); // a sane start; fixed below whatever stdin is
    tio.c_iflag = ICRNL | IXON | IXANY | IMAXBEL | BRKINT | IUTF8;
    tio.c_oflag = OPOST | ONLCR;
    tio.c_cflag = CREAD | CS8 | HUPCL;
    tio.c_lflag = ICANON | ISIG | IEXTEN | ECHO | ECHOE | ECHOK | ECHOKE | ECHOCTL;
    tio.c_cc[VEOF] = 4;
    tio.c_cc[VEOL] = 255;
    tio.c_cc[VEOL2] = 255;
    tio.c_cc[VERASE] = 0x7f;
    tio.c_cc[VWERASE] = 23;
    tio.c_cc[VKILL] = 21;
    tio.c_cc[VREPRINT] = 18;
    tio.c_cc[VINTR] = 3;
    tio.c_cc[VQUIT] = 0x1c;
    tio.c_cc[VSUSP] = 26;
    tio.c_cc[VSTART] = 17;
    tio.c_cc[VSTOP] = 19;
    tio.c_cc[VLNEXT] = 22;
    tio.c_cc[VDISCARD] = 15;
    tio.c_cc[VMIN] = 1;
    tio.c_cc[VTIME] = 0;
    cfsetispeed(&tio, B38400);
    cfsetospeed(&tio, B38400);

    int fd = -1;
    const pid_t pid = forkpty(&fd, nullptr, &tio, &ws);
    if (pid < 0) return false;
    if (pid == 0) {
        setenv("TERM", "xterm-256color", 1);
        setenv("COLORTERM", "truecolor", 1);
        setenv("COLORFGBG", "15;0", 1); // light text on a dark ground, for the programs that go by this
        setenv("TERM_PROGRAM", "glasswork", 1);
        unsetenv("TERM_PROGRAM_VERSION");
        if (!getenv("LANG")) setenv("LANG", "en_US.UTF-8", 1);
        signal(SIGPIPE, SIG_DFL);
        if (argv.empty()) {
            const std::string shell = userShell();
            const char *slash = strrchr(shell.c_str(), '/');
            const std::string login = "-" + std::string(slash ? slash + 1 : shell.c_str()); // a login shell
            execl(shell.c_str(), login.c_str(), (char *)nullptr);
        } else {
            std::vector<char *> args;
            for (auto &a : argv) args.push_back(const_cast<char *>(a.c_str()));
            args.push_back(nullptr);
            execvp(args[0], args.data());
        }
        perror("glasswork: exec");
        _exit(127);
    }
    fd_ = fd;
    pid_ = pid;
    fcntl(fd_, F_SETFL, fcntl(fd_, F_GETFL) | O_NONBLOCK);
    return true;
}

void Pty::resize(int cols, int rows, int widthPx, int heightPx) {
    if (fd_ < 0) return;
    winsize ws{};
    ws.ws_col = (unsigned short)cols;
    ws.ws_row = (unsigned short)rows;
    ws.ws_xpixel = (unsigned short)widthPx;
    ws.ws_ypixel = (unsigned short)heightPx;
    ioctl(fd_, TIOCSWINSZ, &ws);
}

void Pty::write(const std::string &bytes) {
    size_t done = 0;
    while (fd_ >= 0 && done < bytes.size()) {
        const ssize_t n = ::write(fd_, bytes.data() + done, bytes.size() - done);
        if (n > 0) done += size_t(n);
        else if (n < 0 && (errno == EAGAIN || errno == EINTR)) usleep(1000);
        else break;
    }
}

long Pty::read(char *buffer, size_t size) {
    if (fd_ < 0) return -1;
    const ssize_t n = ::read(fd_, buffer, size);
    if (n > 0) return long(n);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
    return -1; // EIO: the program and its children closed the terminal
}

int Pty::exitStatus() {
    if (status_ < 0 && pid_ > 0) {
        int st = 0;
        if (waitpid(pid_, &st, 0) == pid_) status_ = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
    }
    return status_;
}

} // namespace glasswork

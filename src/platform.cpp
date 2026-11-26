#include "platform.h"

#include <cerrno>
#include <cstdio>
#include <ctime>
#include <atomic>
#include <mutex>
#include <string>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#endif

std::int64_t mono_ms() {
#ifdef _WIN32
    return static_cast<std::int64_t>(GetTickCount64());
#else
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
#endif
}

void sleep_ms(std::int64_t ms) {
#ifdef _WIN32
    Sleep(static_cast<DWORD>(ms));
#else
    timespec delay{static_cast<time_t>(ms / 1000), static_cast<long>(ms % 1000 * 1000000)};
    while (nanosleep(&delay, &delay) < 0 && errno == EINTR) {}
#endif
}

void timestamp(char *buffer, std::size_t size) {
#ifdef _WIN32
    SYSTEMTIME t;
    GetLocalTime(&t);
    std::snprintf(buffer, size, "%04d-%02d-%02d %02d:%02d:%02d.%03d",
                  t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond,
                  t.wMilliseconds);
#else
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    std::tm tm{};
    localtime_r(&ts.tv_sec, &tm);
    char date[32]{};
    std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", &tm);
    std::snprintf(buffer, size, "%s.%03ld", date, ts.tv_nsec / 1000000);
#endif
}

std::int64_t my_pid() {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return getpid();
#endif
}

bool process_alive(std::int64_t pid) {
#ifdef _WIN32
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (!process) return GetLastError() != ERROR_INVALID_PARAMETER;
    const DWORD result = WaitForSingleObject(process, 0);
    CloseHandle(process);
    return result != WAIT_OBJECT_0;
#else
    return kill(static_cast<pid_t>(pid), 0) == 0 || errno != ESRCH;
#endif
}

std::string self_path() {
    std::string path(256, '\0');
    for (;;) {
#ifdef _WIN32
        const DWORD n = GetModuleFileNameA(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (!n) return {};
#else
        const auto n = readlink("/proc/self/exe", path.data(), path.size());
        if (n < 0) return {};
#endif
        if (static_cast<std::size_t>(n) < path.size()) {
            path.resize(n);
            return path;
        }
        path.resize(path.size() * 2);
    }
}

namespace {
constexpr std::size_t max_line = 128;
#ifdef _WIN32
std::mutex handler_mutex;
HANDLE input_thread = nullptr;
std::atomic<bool> interrupted{false};
std::atomic<bool> reading{false};

BOOL WINAPI on_console_event(DWORD event) {
    if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT) return FALSE;
    interrupted = true;
    // A read may be about to enter the kernel, so retry while input is active.
    std::lock_guard<std::mutex> lock(handler_mutex);
    while (input_thread && reading.load()) {
        CancelSynchronousIo(input_thread);
        Sleep(10);
    }
    return TRUE;
}
#else
int interrupt_pipe[2] = {-1, -1};
sigset_t original_mask;
struct sigaction original_action;

void on_sigint(int) {
    const int saved = errno;
    const char byte = 1;
    const auto written = write(interrupt_pipe[1], &byte, 1);
    (void)written;
    errno = saved;
}
#endif

// A line that exceeded the limit is passed as empty and rejected as a whole.
bool finish_line(std::string &line, bool &too_long, InputLine on_line) {
    const bool keep_reading = on_line(too_long ? std::string{} : line);
    line.clear();
    too_long = false;
    return keep_reading;
}
}

bool input_prepare() {
#ifdef _WIN32
    input_thread = OpenThread(THREAD_TERMINATE, FALSE, GetCurrentThreadId());
    if (!input_thread) return false;
    if (SetConsoleCtrlHandler(on_console_event, TRUE)) return true;
    CloseHandle(input_thread);
#else
    if (pipe2(interrupt_pipe, O_CLOEXEC | O_NONBLOCK) < 0) return false;
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGINT);
    if (pthread_sigmask(SIG_BLOCK, &blocked, &original_mask) == 0) {
        struct sigaction action{};
        action.sa_handler = on_sigint;
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGINT, &action, &original_action) == 0) return true;
        pthread_sigmask(SIG_SETMASK, &original_mask, nullptr);
    }
    close(interrupt_pipe[0]);
    close(interrupt_pipe[1]);
#endif
    return false;
}

bool input_ready() {
#ifdef _WIN32
    return true;
#else
    return pthread_sigmask(SIG_SETMASK, &original_mask, nullptr) == 0;
#endif
}

void input_close() {
#ifdef _WIN32
    SetConsoleCtrlHandler(on_console_event, FALSE);
    std::lock_guard<std::mutex> lock(handler_mutex);
    CloseHandle(input_thread);
    input_thread = nullptr;
#else
    sigaction(SIGINT, &original_action, nullptr);
    pthread_sigmask(SIG_SETMASK, &original_mask, nullptr);
    close(interrupt_pipe[0]);
    close(interrupt_pipe[1]);
#endif
}

void copy_ignore_interrupt() {
#ifdef _WIN32
    SetConsoleCtrlHandler(nullptr, TRUE);
#else
    signal(SIGINT, SIG_IGN);
#endif
}

void read_input(InputLine on_line) {
    std::string line;
    bool too_long = false;
    for (;;) {
        char buffer[256];
#ifdef _WIN32
        reading = true;
        if (interrupted || !std::fgets(buffer, sizeof(buffer), stdin)) {
            reading = false;
            if (interrupted) return;
            break;
        }
        reading = false;
        const std::size_t count = std::char_traits<char>::length(buffer);
#else
        pollfd fds[] = {{STDIN_FILENO, POLLIN, 0}, {interrupt_pipe[0], POLLIN, 0}};
        const int ready = poll(fds, 2, -1);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0 || fds[1].revents) return;
        const auto n = read(STDIN_FILENO, buffer, sizeof(buffer));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        const auto count = static_cast<std::size_t>(n);
#endif
        for (std::size_t i = 0; i < count; ++i) {
            if (buffer[i] == '\n') {
                if (!finish_line(line, too_long, on_line)) return;
            } else if (line.size() < max_line) {
                line += buffer[i];
            } else {
                too_long = true;
            }
        }
    }
    if (!line.empty() || too_long) finish_line(line, too_long, on_line);
}

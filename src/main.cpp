#include "platform.h"
#include "proclaunch.h"
#include "shared.h"

#include <atomic>
#include <cerrno>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <string>
#include <thread>

namespace {
constexpr auto counter_max = std::numeric_limits<std::int64_t>::max();
constexpr auto counter_min = std::numeric_limits<std::int64_t>::min();
constexpr int tick_ms = 300;
constexpr int log_ms = 1000;
constexpr int copies_ms = 3000;
constexpr int lease_ms = 1000;

FILE *log_file = nullptr;
std::atomic<bool> stop{false};
pl_process children[2]{};

// The caller holds the interprocess lock for the entire line and flush.
void log_line(const char *format, ...) {
    char time[40];
    timestamp(time, sizeof(time));
    std::fprintf(log_file, "%s [pid %lld] ", time, static_cast<long long>(my_pid()));
    va_list args;
    va_start(args, format);
    std::vfprintf(log_file, format, args);
    va_end(args);
    std::fputc('\n', log_file);
    std::fflush(log_file);
}

void run_copy(int copy) {
    bool doubled = false;
    {
        SharedLock lock;
        auto &counter = shared_data().counter;
        log_line("start (copy %d)", copy);
        if (copy == 1 && counter <= counter_max - 10) {
            counter += 10;
        } else if (copy == 2 && counter >= counter_min / 2 && counter <= counter_max / 2) {
            counter *= 2;
            doubled = true;
        } else {
            log_line("copy %d: counter overflow, operation skipped", copy);
        }

        if (copy == 1) log_line("exit (copy 1), counter=%lld", static_cast<long long>(counter));
    }
    if (copy == 1) return;

    sleep_ms(2000);
    {
        SharedLock lock;
        auto &counter = shared_data().counter;
        if (doubled) counter /= 2;
        log_line("exit (copy 2), counter=%lld", static_cast<long long>(counter));
    }
}

void reap_children() {
    for (auto &child : children) {
        if (!child.pid) continue;
        int code;
        const int result = pl_poll(&child, &code);
        if (result < 0 || (result > 0 && code != 0)) {
            SharedLock lock;
            if (result < 0) log_line("could not poll child pid %ld", child.pid);
            else log_line("child exited with code %d", code);
        }
    }
}

void start_copies(const std::string &self) {
    auto &pids = shared_data().child_pid;
    for (int i = 0; i < 2; ++i) {
        if (children[i].pid || (pids[i] && process_alive(pids[i]))) {
            log_line("copy %d (pid %lld) is still running, not started",
                     i + 1, static_cast<long long>(pids[i]));
            continue;
        }

        pids[i] = 0;
        const char *args[] = {self.c_str(), i == 0 ? "--copy1" : "--copy2", nullptr};
        if (pl_start(args, &children[i]) == 0) {
            pids[i] = children[i].pid;
        } else {
            log_line("failed to start copy %d", i + 1);
        }
    }
}

// Move forward from the scheduled time, coalescing missed log and spawn events.
void advance(std::int64_t &deadline, std::int64_t now, int period) {
    deadline += ((now - deadline) / period + 1) * period;
}

void run_timer(const std::string &self) {
    const auto pid = my_pid();
    auto next_tick = mono_ms() + tick_ms;
    std::int64_t next_log = 0;
    std::int64_t next_copies = 0;
    while (!stop) {
        auto deadline = next_tick;
        if (next_log && next_log < deadline) deadline = next_log;
        if (next_copies && next_copies < deadline) deadline = next_copies;
        const auto remaining = deadline - mono_ms();
        if (remaining > 0) {
            sleep_ms(remaining);
            continue;
        }

        reap_children();
        SharedLock lock;
        if (stop) break;
        const auto now = mono_ms();
        auto &data = shared_data();
        if (now >= next_tick) {
            if (data.counter < counter_max) ++data.counter;
            next_tick += tick_ms;
            if (data.leader_pid != pid &&
                (!data.leader_pid || now - data.leader_beat > lease_ms)) {
                data.leader_pid = pid;
                next_log = now + log_ms;
                next_copies = now + copies_ms;
                log_line("became the leader");
            }
            if (data.leader_pid == pid) data.leader_beat = now;
        }

        if (data.leader_pid != pid) {
            next_log = next_copies = 0;
            continue;
        }
        if (next_log && now >= next_log) {
            log_line("counter=%lld", static_cast<long long>(data.counter));
            advance(next_log, now, log_ms);
        }
        if (next_copies && now >= next_copies) {
            start_copies(self);
            advance(next_copies, now, copies_ms);
        }
    }
}

bool handle_line(const std::string &line) {
    const auto first = line.find_first_not_of(" \t\r\v\f");
    const auto last = line.find_last_not_of(" \t\r\v\f");
    if (first != std::string::npos && first == last && line[first] == 'q') return false;

    errno = 0;
    char *end = nullptr;
    const long long number = std::strtoll(line.c_str(), &end, 10);
    const bool parsed = end != line.c_str();
    while (*end && std::isspace(static_cast<unsigned char>(*end))) ++end;
    if (!parsed || end != line.c_str() + line.size() || errno == ERANGE ||
        number < counter_min || number > counter_max) {
        std::puts("Enter a signed 64-bit integer or q.");
        std::fflush(stdout);
        return true;
    }

    {
        SharedLock lock;
        shared_data().counter = static_cast<std::int64_t>(number);
    }
    std::printf("counter set to %lld\n", number);
    std::fflush(stdout);
    return true;
}

int run_instance(const std::string &self) {
    {
        SharedLock lock;
        log_line("start");
    }

    std::thread timer(run_timer, std::cref(self));
    const bool input_ok = input_ready();
    if (input_ok) {
        std::printf("PID %lld. Enter a signed 64-bit integer or q. Log: lab3.log\n",
                    static_cast<long long>(my_pid()));
        std::fflush(stdout);
        read_input(handle_line);
    } else {
        std::fputs("lab3: could not enable Ctrl+C\n", stderr);
    }
    stop = true;
    timer.join();

    {
        SharedLock lock;
        if (shared_data().leader_pid == my_pid()) shared_data().leader_pid = 0;
    }

    for (auto &child : children) {
        if (!child.pid) continue;
        int code;
        if (pl_wait(&child, &code) != 0 || code != 0) {
            SharedLock lock;
            log_line("child failed during shutdown");
        }
    }
    {
        SharedLock lock;
        log_line("exit");
    }
    return input_ok ? 0 : 1;
}
}

int main(int argc, char *argv[]) {
    int copy = 0;
    std::string self;
    if (argc == 2 && std::string(argv[1]) == "--copy1") copy = 1;
    else if (argc == 2 && std::string(argv[1]) == "--copy2") copy = 2;
    else if (argc != 1) {
        std::fputs("Usage: lab3 [--copy1|--copy2]\n", stderr);
        return 2;
    }

    if (copy) {
        copy_ignore_interrupt();
    } else {
        self = self_path();
        if (self.empty()) {
            std::fputs("lab3: could not find the executable\n", stderr);
            return 1;
        }
    }

    log_file = std::fopen("lab3.log", "a");
    if (!log_file) {
        std::perror("lab3.log");
        return 1;
    }
    if (!shared_open()) {
        std::fputs("lab3: could not open shared memory\n", stderr);
        std::fclose(log_file);
        return 1;
    }

    int result = 0;
    const bool input_prepared = !copy && input_prepare();
    if (copy) {
        run_copy(copy);
    } else if (input_prepared) {
        result = run_instance(self);
    } else {
        std::fputs("lab3: could not prepare console input\n", stderr);
        result = 1;
    }

    shared_close();
    std::fclose(log_file);
    if (input_prepared) input_close();
    return result;
}

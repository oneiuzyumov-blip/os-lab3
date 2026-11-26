#pragma once

#include <cstdint>

struct SharedData {
    std::uint32_t magic;
    std::int64_t counter;
    std::int64_t leader_pid;
    std::int64_t leader_beat;
    std::int64_t child_pid[2];
};

bool shared_open();
void shared_close();
SharedData &shared_data();

class SharedLock {
public:
    SharedLock();
    ~SharedLock();
    SharedLock(const SharedLock &) = delete;
    SharedLock &operator=(const SharedLock &) = delete;
};

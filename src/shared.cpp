#include "shared.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {
constexpr std::uint32_t magic = 0x4c330001;
SharedData *data = nullptr;

#ifdef _WIN32
HANDLE mutex_handle = nullptr;
HANDLE mapping = nullptr;

bool lock() {
    const DWORD result = WaitForSingleObject(mutex_handle, INFINITE);
    return result == WAIT_OBJECT_0 || result == WAIT_ABANDONED;
}

bool unlock() {
    return ReleaseMutex(mutex_handle) != 0;
}

void close_resources() {
    if (data) UnmapViewOfFile(data);
    if (mapping) CloseHandle(mapping);
    CloseHandle(mutex_handle);
}
#else
constexpr char memory_name[] = "/lab3_shm";
constexpr char lock_name[] = "/lab3_lock";
int lock_fd = -1;
int data_fd = -1;
std::mutex thread_mutex;

bool flock_retry(int fd, int operation) {
    int result;
    do {
        result = flock(fd, operation);
    } while (result < 0 && errno == EINTR);
    return result == 0;
}

bool lock() {
    thread_mutex.lock();
    if (flock_retry(lock_fd, LOCK_EX)) return true;
    thread_mutex.unlock();
    return false;
}

bool unlock() {
    const bool result = flock_retry(lock_fd, LOCK_UN);
    thread_mutex.unlock();
    return result;
}

void close_resources() {
    if (data) munmap(data, sizeof(SharedData));
    if (data_fd >= 0) close(data_fd);
    close(lock_fd);
}

bool map_data() {
    data_fd = shm_open(memory_name, O_CREAT | O_RDWR, 0600);
    if (data_fd < 0) return false;

    // An exclusive lock is possible when no participant holds a shared lock.
    const bool first = flock_retry(data_fd, LOCK_EX | LOCK_NB);
    if (!first && errno != EWOULDBLOCK) return false;
    if (!flock_retry(data_fd, LOCK_SH)) return false;

    if (first && ftruncate(data_fd, sizeof(SharedData)) != 0) {
        shm_unlink(memory_name);
        return false;
    }

    void *address = mmap(nullptr, sizeof(SharedData), PROT_READ | PROT_WRITE,
                         MAP_SHARED, data_fd, 0);
    if (address == MAP_FAILED) {
        if (first) shm_unlink(memory_name);
        return false;
    }
    data = static_cast<SharedData *>(address);
    if (first) new (data) SharedData{};
    return true;
}
#endif

void lock_error() {
    std::fputs("lab3: interprocess lock failed\n", stderr);
    std::abort();
}
}

bool shared_open() {
#ifdef _WIN32
    mutex_handle = CreateMutexA(nullptr, FALSE, "Local\\lab3_mutex");
    if (!mutex_handle) return false;
#else
    lock_fd = shm_open(lock_name, O_CREAT | O_RDWR, 0600);
    if (lock_fd < 0) return false;
#endif
    if (!lock()) {
        close_resources();
        return false;
    }

#ifdef _WIN32
    mapping = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                 0, sizeof(SharedData), "Local\\lab3_shm");
    if (mapping) {
        data = static_cast<SharedData *>(
            MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedData)));
    }
#else
    map_data();
#endif
    if (data && data->magic != magic) {
        new (data) SharedData{};
        data->magic = magic;
    }
    if (!unlock()) lock_error();
    if (!data) close_resources();
    return data != nullptr;
}

void shared_close() {
    if (!lock()) lock_error();
#ifdef _WIN32
    UnmapViewOfFile(data);
    CloseHandle(mapping);
#else
    munmap(data, sizeof(SharedData));
    // Keep the coordination lock while checking whether another mapping survives.
    if (flock_retry(data_fd, LOCK_UN) && flock_retry(data_fd, LOCK_EX | LOCK_NB)) {
        if (shm_unlink(memory_name) < 0) std::perror("shm_unlink");
    }
    close(data_fd);
#endif
    data = nullptr;
    if (!unlock()) lock_error();
#ifdef _WIN32
    CloseHandle(mutex_handle);
#else
    close(lock_fd);
#endif
}

SharedData &shared_data() {
    return *data;
}

SharedLock::SharedLock() {
    if (!lock()) lock_error();
}

SharedLock::~SharedLock() {
    if (!unlock()) lock_error();
}

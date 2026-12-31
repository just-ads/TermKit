#pragma once

#include <libssh2.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace sshfiles {
enum class Operation { List, Upload, Download };

struct Entry {
    std::string name, type;
    int64_t size;
};

// The SSH worker is the only thread allowed to operate on a session or file fd.
// Again resumes an unfinished libssh2 operation. Tick is a safe scheduling point.
struct FileJob {
    LIBSSH2_SESSION *session = nullptr;
    Operation op = Operation::List;
    std::string path, mode, backend;
    bool overwrite = false;
    int fd = -1;
    int64_t size = -1, done = 0;
    uint32_t id = 0;
    std::vector<Entry> entries;
    std::function<bool(bool)> yield;
    std::function<void()> progress;
    std::function<void(std::string)> finish;

    FileJob() = default;
    FileJob(const FileJob &) = delete;
    FileJob &operator=(const FileJob &) = delete;
    ~FileJob();
    bool Cancelled() const { return state.load() == State::Cancelled; }
    bool Cancel();
    bool BeginCommit();
    bool Again() { return yield(true); }
    bool Tick() { return yield(false); }
    bool AddEntry(const std::string &name, const char *type, int64_t length);
    void Progress(int64_t bytes);
    std::string ValidateLocalFile();
    std::string Run();
    void Complete(std::string code);

private:
    enum class State { Running, Cancelled, Committing, Finished };
    std::atomic<State> state{State::Running};
    std::chrono::steady_clock::time_point lastProgress{};
};

std::string RunExec(FileJob &job);
std::string RunSftp(FileJob &job);
} // namespace sshfiles

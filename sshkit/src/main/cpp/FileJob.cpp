#include "FileJob.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace sshfiles {
namespace {
// A replacement character from an invalid byte sequence could select a different
// file when the name is sent back through ArkTS. Reject instead of normalizing.
bool Utf8(const std::string &text)
{
    for (size_t i = 0; i < text.size();) {
        unsigned char c = text[i++];
        if (c < 0x80) continue;
        if (c < 0xc2 || c > 0xf4) return false;
        size_t n = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
        if (i + n > text.size()) return false;
        unsigned char second = text[i];
        if ((c == 0xe0 && second < 0xa0) || (c == 0xed && second >= 0xa0) ||
            (c == 0xf0 && second < 0x90) || (c == 0xf4 && second >= 0x90)) return false;
        while (n--) if ((text[i++] & 0xc0) != 0x80) return false;
    }
    return true;
}
}

FileJob::~FileJob()
{
    if (fd >= 0) close(fd);
}

bool FileJob::Cancel()
{
    State expected = State::Running;
    return state.compare_exchange_strong(expected, State::Cancelled);
}

bool FileJob::BeginCommit()
{
    State expected = State::Running;
    return state.compare_exchange_strong(expected, State::Committing);
}

bool FileJob::AddEntry(const std::string &name, const char *type, int64_t length)
{
    if (name == "." || name == "..") return true;
    if (entries.size() >= 10000 || name.empty() || name.size() > 255 || name.find('/') != std::string::npos ||
        name.find('\0') != std::string::npos || !Utf8(name)) return false;
    entries.push_back({name, type, length});
    return true;
}

void FileJob::Progress(int64_t bytes)
{
    done = bytes;
    auto now = std::chrono::steady_clock::now();
    if (now - lastProgress >= std::chrono::milliseconds(100)) {
        lastProgress = now;
        progress();
    }
}

std::string FileJob::ValidateLocalFile()
{
    if (op == Operation::List) return {};
    struct stat st{};
    if (fstat(fd, &st) || !S_ISREG(st.st_mode)) return "LOCAL_IO";
    const int flags = fcntl(fd, F_GETFL);
    if (flags < 0) return "LOCAL_IO";
    if (op == Operation::Download) {
        if ((flags & O_ACCMODE) == O_RDONLY || (flags & O_APPEND)) return "LOCAL_IO";
        if (st.st_size != 0) return "EXISTS";
    } else {
        if ((flags & O_ACCMODE) == O_WRONLY) return "LOCAL_IO";
        size = st.st_size;
    }
    return {};
}

std::string FileJob::Run()
{
    if (Cancelled()) return "CANCELLED";
    if (mode != "exec") {
        backend = "sftp";
        auto code = RunSftp(*this);
        if (code != "UNAVAILABLE" || mode != "allowExec" || Cancelled()) return code;
    }
    backend = "exec";
    return RunExec(*this);
}

void FileJob::Complete(std::string code)
{
    if (state.exchange(State::Finished) == State::Cancelled) code = "CANCELLED";
    if (fd >= 0) {
        if (close(fd) < 0 && code.empty()) code = "LOCAL_IO";
        fd = -1;
    }
    finish(std::move(code));
}
} // namespace sshfiles

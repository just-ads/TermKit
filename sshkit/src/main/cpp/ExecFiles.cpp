#include "FileJob.h"
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstring>

namespace sshfiles {
namespace {
constexpr size_t Chunk = 16384;

std::string Quote(const std::string &path)
{
    std::string result = "'";
    for (char c : path) {
        if (c == '\'') result += "'\\''";
        else result += c;
    }
    return result + "'";
}

// Only fixed status codes cross the API. Never forward shell errors or paths.
std::string Status(int code)
{
    switch (code) {
        case 0: return {};
        case 41: return "NOT_FOUND";
        case 42: return "DENIED";
        case 43: return "UNSUPPORTED";
        case 44: return "EXISTS";
        case 46: return "NOT_REGULAR";
        case 126:
        case 127: return "UNAVAILABLE";
        default: return "REMOTE_IO";
    }
}

std::string Failure(int rc, const char *fallback = "REMOTE_IO")
{
    switch (rc) {
        case LIBSSH2_ERROR_SOCKET_DISCONNECT:
        case LIBSSH2_ERROR_SOCKET_SEND:
        case LIBSSH2_ERROR_SOCKET_RECV:
        case LIBSSH2_ERROR_BAD_SOCKET:
        case LIBSSH2_ERROR_TIMEOUT:
        case LIBSSH2_ERROR_SOCKET_TIMEOUT: return "DISCONNECTED";
        case LIBSSH2_ERROR_REQUEST_DENIED:
        case LIBSSH2_ERROR_CHANNEL_REQUEST_DENIED: return "DENIED";
        default: return fallback;
    }
}

std::string CheckSize(int fd, int64_t size)
{
    struct stat st{};
    if (fstat(fd, &st) || st.st_size != size) return "LOCAL_IO";
    return {};
}

using Channel = LIBSSH2_CHANNEL *;

// One worker owns the session, including both channels of a staged upload.
// After a failed yield the session owner alone may reclaim its channels.
class Exec {
public:
    explicit Exec(FileJob &job) : job(job) {}

    template<typename Body>
    std::string Run(const std::string &command, Body body)
    {
        if (job.Cancelled()) return "CANCELLED";
        Channel ch = nullptr;
        int rc = Retry([&] {
            ch = libssh2_channel_open_session(job.session);
            return ch ? 0 : libssh2_session_last_errno(job.session);
        });
        if (!alive) return "DISCONNECTED";
        if (!ch) return Failure(rc, "UNAVAILABLE");
        std::string error;
        rc = Retry([&] { return libssh2_channel_handle_extended_data2(ch, LIBSSH2_CHANNEL_EXTENDED_DATA_IGNORE); });
        if (!rc && !job.Cancelled()) rc = Retry([&] { return libssh2_channel_exec(ch, command.c_str()); });
        if (rc) error = Failure(rc, "UNAVAILABLE");
        else if (!job.Cancelled()) error = body(ch);
        if (!alive) return "DISCONNECTED";
        const bool eof = libssh2_channel_eof(ch) == 1;
        rc = Retry([&] { return libssh2_channel_close(ch); });
        if (!rc && eof) rc = Retry([&] { return libssh2_channel_wait_closed(ch); });
        if (!alive) return "DISCONNECTED";
        if (error.empty() || (eof && (error == "PROTOCOL" || error == "REMOTE_IO"))) {
            size_t signal = 0;
            auto status = Status(libssh2_channel_get_exit_status(ch));
            if (!status.empty()) error = status;
            else if (rc) error = Failure(rc);
            else if (!eof || libssh2_channel_get_exit_signal(ch, nullptr, &signal, nullptr, nullptr, nullptr, nullptr)
                     || signal) error = "REMOTE_IO";
        }
        rc = Retry([&] { return libssh2_channel_free(ch); });
        if (!alive) return "DISCONNECTED";
        if (job.Cancelled()) return "CANCELLED";
        return rc && error.empty() ? Failure(rc) : error;
    }

    std::string Read(Channel ch, char *data, size_t capacity, size_t &count)
    {
        if (job.Cancelled()) return "CANCELLED";
        for (;;) {
            const auto n = libssh2_channel_read(ch, data, capacity);
            if (n >= 0) {
                count = static_cast<size_t>(n);
                return {};
            }
            if (n != LIBSSH2_ERROR_EAGAIN) return Failure(static_cast<int>(n));
            // A read may be midway through sending a window adjustment.
            const bool flushing = libssh2_session_block_directions(job.session) & LIBSSH2_SESSION_BLOCK_OUTBOUND;
            if (!(alive = job.Again())) return "DISCONNECTED";
            if (!flushing && job.Cancelled()) return "CANCELLED";
        }
    }

    std::string Write(Channel ch, const char *data, size_t length)
    {
        while (length) {
            if (job.Cancelled()) return "CANCELLED";
            ssize_t n;
            for (;;) {
                n = libssh2_channel_write(ch, data, length);
                if (n > 0) break;
                if (n && n != LIBSSH2_ERROR_EAGAIN) return Failure(static_cast<int>(n));
                // Only an empty peer window (no packet started) is interruptible.
                // Otherwise retry the identical pointer and length even on cancel.
                const bool waiting = !libssh2_channel_window_write(ch) &&
                    !(libssh2_session_block_directions(job.session) & LIBSSH2_SESSION_BLOCK_OUTBOUND);
                if (waiting) {
                    unsigned long pending = 0;
                    libssh2_channel_window_read_ex(ch, &pending, nullptr);
                    if (pending || libssh2_channel_eof(ch)) return "REMOTE_IO";
                }
                if (!(alive = job.Again())) return "DISCONNECTED";
                if (waiting && job.Cancelled()) return "CANCELLED";
            }
            data += n;
            length -= n;
        }
        return {};
    }

    std::string Exact(Channel ch, char *data, size_t length)
    {
        while (length) {
            size_t n;
            auto error = Read(ch, data, length, n);
            if (!error.empty()) return error;
            if (!n) return "PROTOCOL";
            data += n;
            length -= n;
        }
        return {};
    }

    std::string Ack(Channel ch, bool final = true)
    {
        if (final) {
            int rc = Retry([&] { return libssh2_channel_send_eof(ch); });
            if (rc) return Failure(rc);
        }
        char data[3];
        auto error = Exact(ch, data, sizeof(data));
        if (!error.empty()) return error;
        if (memcmp(data, "OK", 3)) return "PROTOCOL";
        if (!final) return {};
        size_t n;
        error = Read(ch, data, sizeof(data), n);
        return error.empty() && n ? "PROTOCOL" : error;
    }

    bool Tick()
    {
        alive = job.Tick();
        return alive;
    }

private:
    template<typename Step>
    int Retry(Step step)
    {
        int rc;
        while ((rc = step()) == LIBSSH2_ERROR_EAGAIN) {
            if (!(alive = job.Again())) break;
        }
        return rc;
    }

    FileJob &job;
    bool alive = true;
};

const char CheckDir[] = R"(
[ -e "$d" ] || exit 41
[ -d "$d" ] || exit 43
cd "$d" || exit 42
)";

// ash expands each name as a single word, including tabs and newlines. Test
// links first (also covers dangling links), skip unmatched literal globs.
const char ListCommand[] = R"(
[ -r . ] && [ -x . ] || exit 42
for f in ./* ./.[!.]* ./..?*; do
    if [ -L "$f" ]; then k=l
    elif [ -d "$f" ]; then k=d
    elif [ -f "$f" ]; then k=f
    elif [ -e "$f" ]; then k=o
    else continue
    fi
    printf '%s%s\000' "$k" "${f#./}" || exit 45
done
printf '\000'
)";

std::string List(FileJob &job, Exec &exec, Channel ch)
{
    char data[Chunk];
    std::string record;
    bool end = false;
    for (;;) {
        size_t n;
        auto error = exec.Read(ch, data, sizeof(data), n);
        if (!error.empty()) return error;
        if (!n) return end ? "" : "PROTOCOL";
        for (size_t i = 0; i < n; ++i) {
            if (end) return "PROTOCOL";
            if (data[i]) {
                if (record.size() >= 256) return "LIMIT";
                record += data[i];
            } else if (record.empty()) {
                end = true;
            } else {
                const char *type;
                switch (record.front()) {
                    case 'l': type = "link"; break;
                    case 'd': type = "directory"; break;
                    case 'f': type = "file"; break;
                    case 'o': type = "other"; break;
                    default: return "PROTOCOL";
                }
                if (!job.AddEntry(record.substr(1), type, -1)) return "LIMIT";
                record.clear();
            }
        }
        if (!exec.Tick()) return "DISCONNECTED";
    }
}

const char DownloadCommand[] = R"(
[ ! -L "$p" ] || exit 43
[ -e "$p" ] || exit 41
[ -f "$p" ] || exit 43
[ -r "$p" ] || exit 42
exec 3< "$p" || exit 45
[ ! -L "$p" ] && [ -f "$p" ] || exit 43
# Reopen the same inode without advancing fd 3. Skip zero-sized virtual files.
bytes=0
if [ -s /proc/self/fd/3 ]; then
    bytes=$(wc -c < /proc/self/fd/3) || bytes=0
fi
printf 'TK\000%s\000' "$bytes" && cat <&3 && printf 'OK\000' || exit 45
)";

std::string DownloadSize(FileJob &job, Exec &exec, Channel ch)
{
    int64_t bytes = 0;
    bool digits = false;
    for (int i = 0; i < 32; ++i) {
        char c;
        auto error = exec.Exact(ch, &c, 1);
        if (!error.empty()) return error;
        if (!c) {
            if (!digits) return "PROTOCOL";
            job.size = bytes > 0 ? bytes : -1;
            if (job.size > 0) job.Progress(0);
            return {};
        }
        if (!digits && (c == ' ' || c == '\t')) continue;
        if (c < '0' || c > '9') return "PROTOCOL";
        const int digit = c - '0';
        if (bytes > (INT64_MAX - digit) / 10) return "LIMIT";
        bytes = bytes * 10 + digit;
        digits = true;
    }
    return "PROTOCOL";
}

std::string Download(FileJob &job, Exec &exec, Channel ch)
{
    // Check both ends without interpreting any file bytes as delimiters.
    char data[Chunk + 3];
    auto error = exec.Exact(ch, data, 3);
    if (!error.empty()) return error;
    if (memcmp(data, "TK", 3)) return "PROTOCOL";
    error = DownloadSize(job, exec, ch);
    if (!error.empty()) return error;
    int64_t done = 0;
    size_t held = 0;
    for (;;) {
        size_t n;
        error = exec.Read(ch, data + held, Chunk, n);
        if (!error.empty()) return error;
        if (!n) {
            if (held != 3 || memcmp(data, "OK", 3)) return "PROTOCOL";
            if (job.size >= 0 && done != job.size) return "REMOTE_IO";
            return CheckSize(job.fd, done);
        }
        n += held;
        held = std::min<size_t>(n, 3);
        n -= held;
        if (done > INT64_MAX - static_cast<int64_t>(n)) return "LIMIT";
        if (job.size >= 0 && static_cast<int64_t>(n) > job.size - done) return "REMOTE_IO";
        size_t offset = 0;
        while (offset < n) {
            const auto written = pwrite(job.fd, data + offset, n - offset, done);
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) return "LOCAL_IO";
            offset += written;
            done += written;
        }
        memmove(data, data + n, held);
        job.Progress(done);
        if (!exec.Tick()) return "DISCONNECTED";
    }
}

// Keep the owner shell alive, with a cleanup trap, while a second, binary-only
// exec streams stdin. EOF on either channel can never be the commit command.
const char OwnerCommand[] = R"(
check_target() {
    replace=0
    [ ! -L "$p" ] || exit 46
    if [ -e "$p" ]; then
        [ -f "$p" ] || exit 46
        [ "$overwrite" = 1 ] || exit 44
        replace=1
    fi
}
check_target
[ -w . ] && [ -x . ] || exit 42
umask 077
t=$(mktemp "${prefix}XXXXXX") || exit 45
trap 'rm -f "$t"' EXIT
trap 'exit 45' HUP INT TERM
printf 'TK:%s\000' "${t#"$prefix"}" || exit 45
IFS= read -r action && [ "$action" = verify ] || exit 45
[ -f "$t" ] && [ ! -L "$t" ] || exit 45
bytes=$(wc -c < "$t") && [ "$bytes" -eq "$size" ] || exit 45
printf 'OK\000' || exit 45
IFS= read -r action && [ "$action" = commit ] || exit 45
[ -f "$t" ] && [ ! -L "$t" ] || exit 45
check_target
if [ "$replace" = 1 ]; then
    # Never fall back to unlink or to mv without -T on older BusyBox builds.
    mv -fT "$t" "$p" || { check_target; exit 43; }
    trap - EXIT
else
    ln -T "$t" "$p" || { check_target; exit 45; }
fi
printf 'OK\000'
)";

const char WriterCommand[] = R"(
[ -f "$t" ] && [ ! -L "$t" ] && [ ! -s "$t" ] || exit 45
cat >> "$t" || exit 45
printf 'OK\000'
)";

std::string Stream(FileJob &job, Exec &exec, Channel ch)
{
    char data[Chunk];
    int64_t done = 0;
    while (done < job.size) {
        if (job.Cancelled()) return "CANCELLED";
        const auto count = pread(job.fd, data, std::min<int64_t>(Chunk, job.size - done), done);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return "LOCAL_IO";
        auto error = exec.Write(ch, data, static_cast<size_t>(count));
        if (!error.empty()) return error;
        done += count;
        job.Progress(done);
        if (!exec.Tick()) return "DISCONNECTED";
    }
    return exec.Ack(ch);
}

std::string Upload(FileJob &job, Exec &exec)
{
    if (job.path == "/") return "NOT_REGULAR";
    if (job.size < 0) return "LOCAL_IO";
    const auto slash = job.path.rfind('/');
    const auto dir = "d=" + Quote(job.path.substr(0, slash + 1)) + CheckDir;
    const auto name = "./" + job.path.substr(slash + 1);
    // Even an unlikely mktemp collision must not expose the destination early.
    const std::string prefix = name.find("./.tk-") == 0 ? "./.tk2-" : "./.tk-";
    const auto command = dir + "p=" + Quote(name) + "\nprefix=" + Quote(prefix) +
        "\noverwrite=" + (job.overwrite ? "1" : "0") +
        "\nsize=" + std::to_string(job.size) + OwnerCommand;
    return exec.Run(command, [&](Channel owner) -> std::string {
        char token[10];
        auto error = exec.Exact(owner, token, sizeof(token));
        if (!error.empty()) return error;
        const std::string suffix(token + 3, 6);
        if (memcmp(token, "TK:", 3) || token[9] ||
            suffix.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ") !=
                std::string::npos) return "PROTOCOL";
        const auto writer = dir + "t=" + Quote(prefix + suffix) + WriterCommand;
        error = exec.Run(writer, [&](Channel ch) { return Stream(job, exec, ch); });
        if (!error.empty()) return error;
        error = exec.Write(owner, "verify\n", 7);
        if (error.empty()) error = exec.Ack(owner, false);
        if (!error.empty()) return error;
        error = CheckSize(job.fd, job.size);
        if (!error.empty()) return error;
        if (!job.BeginCommit()) return "CANCELLED";
        error = exec.Write(owner, "commit\n", 7);
        if (!error.empty()) return error;
        return exec.Ack(owner);
    });
}
} // namespace

std::string RunExec(FileJob &job)
{
    Exec exec(job);
    if (job.op == Operation::Upload) return Upload(job, exec);
    if (job.op == Operation::List) {
        return exec.Run("d=" + Quote(job.path) + CheckDir + ListCommand,
                        [&](Channel ch) { return List(job, exec, ch); });
    }
    return exec.Run("p=" + Quote(job.path) + DownloadCommand,
                    [&](Channel ch) { return Download(job, exec, ch); });
}
} // namespace sshfiles

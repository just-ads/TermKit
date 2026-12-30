#include "FileJob.h"
#include <libssh2_sftp.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <string_view>

namespace sshfiles {
namespace {
using Attributes = LIBSSH2_SFTP_ATTRIBUTES;
constexpr size_t BlockSize = 30 * 1024;

const char *Type(const Attributes &attrs)
{
    if (attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) {
        if (LIBSSH2_SFTP_S_ISREG(attrs.permissions)) return "file";
        if (LIBSSH2_SFTP_S_ISDIR(attrs.permissions)) return "directory";
        if (LIBSSH2_SFTP_S_ISLNK(attrs.permissions)) return "link";
    }
    return "other";
}

int64_t Size(const Attributes &attrs)
{
    if (!(attrs.flags & LIBSSH2_SFTP_ATTR_SIZE) || attrs.filesize > INT64_MAX) return -1;
    return static_cast<int64_t>(attrs.filesize);
}

std::string CheckFile(const Attributes &attrs, int64_t &size)
{
    if (!(attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) || !LIBSSH2_SFTP_S_ISREG(attrs.permissions)) {
        return "UNSUPPORTED";
    }
    if (attrs.flags & LIBSSH2_SFTP_ATTR_SIZE) {
        if (attrs.filesize > INT64_MAX) return "LIMIT";
        if (size >= 0 && size != Size(attrs)) return "REMOTE_IO";
        size = Size(attrs);
    }
    return {};
}

std::string CheckLocalSize(const FileJob &job)
{
    struct stat local{};
    if (fstat(job.fd, &local) || local.st_size != job.size) return "LOCAL_IO";
    return {};
}

std::string TemporaryName(const std::string &path)
{
    constexpr char hex[] = "0123456789abcdef";
    unsigned char random[16];
    arc4random_buf(random, sizeof(random));
    std::string name = path.substr(0, path.rfind('/') + 1) + ".termkit-";
    for (unsigned char byte : random) {
        name += hex[byte >> 4];
        name += hex[byte & 15];
    }
    return name + ".part";
}

class SftpTask {
public:
    explicit SftpTask(FileJob &job) : job(job) {}

    std::string Run()
    {
        if (job.Cancelled()) return "CANCELLED";
        auto result = Init();
        if (result.empty() && !job.Cancelled()) {
            switch (job.op) {
                case Operation::List: result = List(); break;
                case Operation::Download: result = Download(); break;
                case Operation::Upload: result = Upload(); break;
            }
        }
        if (sftp && alive) {
            int rc = Retry([&] { return libssh2_sftp_shutdown(sftp); });
            sftp = nullptr;
            if (rc && result.empty()) result = Error(rc);
        }
        if (!alive) return "DISCONNECTED";
        return job.Cancelled() ? "CANCELLED" : result;
    }

private:
    FileJob &job;
    LIBSSH2_SFTP *sftp = nullptr;
    LIBSSH2_SFTP_HANDLE *handle = nullptr;
    bool alive = true;

    // Even cancellation must finish the pending call with the same arguments.
    // Once the worker loses the session, it alone owns all remaining teardown.
    template<class F> auto Retry(F call) -> decltype(call())
    {
        while (alive) {
            auto rc = call();
            if (rc != LIBSSH2_ERROR_EAGAIN) return rc;
            alive = job.Again();
        }
        return LIBSSH2_ERROR_SOCKET_DISCONNECT;
    }

    std::string Error(int rc) const
    {
        switch (rc) {
            case 0: return {};
            case LIBSSH2_ERROR_SOCKET_DISCONNECT:
            case LIBSSH2_ERROR_SOCKET_SEND:
            case LIBSSH2_ERROR_SOCKET_RECV:
            case LIBSSH2_ERROR_BAD_SOCKET:
            case LIBSSH2_ERROR_TIMEOUT:
            case LIBSSH2_ERROR_SOCKET_TIMEOUT: return "DISCONNECTED";
            case LIBSSH2_ERROR_REQUEST_DENIED:
            case LIBSSH2_ERROR_CHANNEL_REQUEST_DENIED: return "DENIED";
            case LIBSSH2_ERROR_SFTP_PROTOCOL:
                if (!sftp || !alive) return "PROTOCOL";
                switch (libssh2_sftp_last_error(sftp)) {
                    case LIBSSH2_FX_NO_SUCH_FILE:
                    case LIBSSH2_FX_NO_SUCH_PATH: return "NOT_FOUND";
                    case LIBSSH2_FX_PERMISSION_DENIED:
                    case LIBSSH2_FX_WRITE_PROTECT: return "DENIED";
                    // Only a verified regular upload destination may trigger an overwrite prompt.
                    case LIBSSH2_FX_FILE_ALREADY_EXISTS: return job.op == Operation::Upload ? "REMOTE_IO" : "EXISTS";
                    case LIBSSH2_FX_INVALID_FILENAME:
                    case LIBSSH2_FX_NOT_A_DIRECTORY:
                    case LIBSSH2_FX_LINK_LOOP: return "INVALID_PATH";
                    case LIBSSH2_FX_OP_UNSUPPORTED: return "UNSUPPORTED";
                    case LIBSSH2_FX_CONNECTION_LOST:
                    case LIBSSH2_FX_NO_CONNECTION: return "DISCONNECTED";
                    case LIBSSH2_FX_OK:
                    case LIBSSH2_FX_BAD_MESSAGE: return "PROTOCOL";
                    default: return "REMOTE_IO";
                }
            default: return "PROTOCOL";
        }
    }

    std::string ConfirmRefusal()
    {
        // 42e3e67 maps both transport failures and SSH_MSG_CHANNEL_FAILURE
        // to CHANNEL_FAILURE. Recheck on a fresh channel. Dropbear may also
        // accept the subsystem, then its shell exits 127 (sftp-server missing).
        LIBSSH2_CHANNEL *channel = nullptr;
        int rc = Retry([&] {
            channel = libssh2_channel_open_session(job.session);
            return channel ? 0 : libssh2_session_last_errno(job.session);
        });
        if (!channel) return rc ? Error(rc) : "PROTOCOL";
        if (!job.Cancelled()) {
            rc = Retry([&] { return libssh2_channel_subsystem(channel, "sftp"); });
        }
        bool missing = false;
        if (!rc && !job.Cancelled()) {
            // No file data or credentials here. Close stdin and wait for the
            // peer's exit status. A bare EOF, permission error or timeout is
            // deliberately insufficient evidence for an Exec downgrade.
            rc = Retry([&] { return libssh2_channel_send_eof(channel); });
            char marker;
            if (!rc) rc = Retry([&] { return libssh2_channel_read(channel, &marker, 1); });
            if (!rc) rc = Retry([&] { return libssh2_channel_wait_closed(channel); });
            missing = !rc && libssh2_channel_get_exit_status(channel) == 127;
        }
        int closed = Retry([&] { return libssh2_channel_free(channel); });
        if (closed) return Error(closed);
        if (missing || rc == LIBSSH2_ERROR_CHANNEL_REQUEST_DENIED) return "UNAVAILABLE";
        return rc ? Error(rc) : "PROTOCOL";
    }

    std::string Init()
    {
        int rc = Retry([&] {
            sftp = libssh2_sftp_init(job.session);
            return sftp ? 0 : libssh2_session_last_errno(job.session);
        });
        if (sftp) return {};
        if (!alive || rc == LIBSSH2_ERROR_INVAL) return Error(rc);
        char *message = nullptr;
        libssh2_session_last_error(job.session, &message, nullptr, 0);
        const std::string_view reason = message ? message : "";
        if (rc == LIBSSH2_ERROR_CHANNEL_FAILURE && reason == "Unable to startup channel") return Error(rc);
        bool refused = rc == LIBSSH2_ERROR_CHANNEL_FAILURE && reason == "Unable to request SFTP subsystem";
        const bool earlyEof = rc == LIBSSH2_ERROR_SOCKET_RECV &&
            reason == "Timeout waiting for response from SFTP subsystem";

        // In the pinned revision every post-open init error leaves the session
        // in error_closing. Resume init solely to drain that state. Completion
        // returns null without setting errno, so clear stale EAGAIN each time.
        int cleanup = Retry([&] {
            libssh2_session_set_last_error(job.session, 0, nullptr);
            sftp = libssh2_sftp_init(job.session);
            return sftp ? 0 : libssh2_session_last_errno(job.session);
        });
        if (cleanup) return Error(cleanup);
        if (sftp) return "PROTOCOL";
        if ((refused || earlyEof) && !job.Cancelled()) return ConfirmRefusal();
        return rc ? Error(rc) : "PROTOCOL";
    }

    std::string Open(const std::string &path, unsigned long flags, int kind = LIBSSH2_SFTP_OPENFILE)
    {
        if (job.Cancelled()) return "CANCELLED";
        int rc = Retry([&] {
            handle = libssh2_sftp_open_ex(sftp, path.data(), path.size(), flags, 0600, kind);
            return handle ? 0 : libssh2_session_last_errno(job.session);
        });
        if (!handle && !rc) return "PROTOCOL";
        return Error(rc);
    }

    std::string Close(std::string result)
    {
        int rc = Retry([&] { return libssh2_sftp_close_handle(handle); });
        handle = nullptr;
        return result.empty() ? Error(rc) : result;
    }

    std::string Lstat(const std::string &path, Attributes &attrs)
    {
        return Error(Retry([&] {
            return libssh2_sftp_stat_ex(sftp, path.data(), path.size(), LIBSSH2_SFTP_LSTAT, &attrs);
        }));
    }

    std::string List()
    {
        auto result = Open(job.path, 0, LIBSSH2_SFTP_OPENDIR);
        if (!result.empty()) return result;
        char buffer[4096];
        unsigned batch = 0;
        while (!job.Cancelled()) {
            Attributes attrs{};
            int n = Retry([&] {
                return libssh2_sftp_readdir_ex(handle, buffer, sizeof(buffer), nullptr, 0, &attrs);
            });
            if (n <= 0) return Close(Error(n));
            if (static_cast<size_t>(n) >= sizeof(buffer)) return Close("LIMIT");
            std::string name(buffer, n);
            if (name != "." && name != ".." && !job.AddEntry(name, Type(attrs), Size(attrs))) {
                return Close("LIMIT");
            }
            if (++batch == 32) {
                batch = 0;
                alive = job.Tick();
                if (!alive) return "DISCONNECTED";
            }
        }
        return Close("CANCELLED");
    }

    std::string Download()
    {
        Attributes attrs{};
        auto result = Lstat(job.path, attrs);
        if (result.empty()) result = CheckFile(attrs, job.size);
        if (!result.empty()) return result;
        if (job.size > 0) job.Progress(0);
        result = Open(job.path, LIBSSH2_FXF_READ);
        if (!result.empty()) return result;
        // SFTP v3 has no O_NOFOLLOW. Check both the name and the opened file.
        Attributes opened{};
        result = Error(Retry([&] { return libssh2_sftp_fstat_ex(handle, &opened, 0); }));
        if (result.empty()) result = CheckFile(opened, job.size);
        if (result.empty() && job.size < 0) result = "UNSUPPORTED";
        if (result.empty()) result = ReadFile();
        return Close(result);
    }

    std::string ReadFile()
    {
        char buffer[BlockSize];
        int64_t done = 0;
        while (!job.Cancelled()) {
            auto n = Retry([&] { return libssh2_sftp_read(handle, buffer, sizeof(buffer)); });
            if (n < 0) return Error(n);
            if (job.Cancelled()) return "CANCELLED";
            if (n > job.size - done) return "REMOTE_IO";
            if (n == 0) {
                if (done != job.size) return "REMOTE_IO";
                return CheckLocalSize(job);
            }
            for (ssize_t pos = 0; pos < n;) {
                auto written = pwrite(job.fd, buffer + pos, n - pos, done + pos);
                if (written < 0 && errno == EINTR) continue;
                if (written <= 0) return "LOCAL_IO";
                pos += written;
            }
            done += n;
            job.Progress(done);
            alive = job.Tick();
            if (!alive) return "DISCONNECTED";
        }
        return "CANCELLED";
    }

    std::string WriteFile()
    {
        char buffer[BlockSize];
        int64_t done = 0;
        while (done < job.size) {
            if (job.Cancelled()) return "CANCELLED";
            auto n = pread(job.fd, buffer, std::min<int64_t>(sizeof(buffer), job.size - done), done);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return "LOCAL_IO";
            for (ssize_t pos = 0; pos < n;) {
                if (job.Cancelled()) return "CANCELLED";
                auto written = Retry([&] {
                    // A partially sent packet can return zero before its first ACK.
                    auto rc = libssh2_sftp_write(handle, buffer + pos, n - pos);
                    return rc == 0 ? LIBSSH2_ERROR_EAGAIN : rc;
                });
                if (written < 0) return Error(written);
                if (written > n - pos) return "PROTOCOL";
                pos += written;
            }
            done += n;
            job.Progress(done);
            alive = job.Tick();
            if (!alive) return "DISCONNECTED";
        }
        return CheckLocalSize(job);
    }

    std::string CheckUploadTarget(bool &replace)
    {
        replace = false;
        Attributes attrs{};
        auto result = Lstat(job.path, attrs);
        if (result == "NOT_FOUND") return {};
        if (!result.empty()) return result;
        if (!(attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS)) return "UNSUPPORTED";
        switch (attrs.permissions & LIBSSH2_SFTP_S_IFMT) {
            case LIBSSH2_SFTP_S_IFREG:
                if (!job.overwrite) return "EXISTS";
                replace = true;
                return {};
            case LIBSSH2_SFTP_S_IFDIR:
            case LIBSSH2_SFTP_S_IFLNK:
            case LIBSSH2_SFTP_S_IFCHR:
            case LIBSSH2_SFTP_S_IFBLK:
            case LIBSSH2_SFTP_S_IFIFO:
            case LIBSSH2_SFTP_S_IFSOCK: return "NOT_REGULAR";
            default: return "UNSUPPORTED";
        }
    }

    std::string Upload()
    {
        if (job.size < 0) return "LOCAL_IO";
        bool replace = false;
        auto result = CheckUploadTarget(replace);
        if (!result.empty()) return result;
        const auto temp = TemporaryName(job.path);
        if (temp == job.path) return "INVALID_PATH";
        result = Open(temp, LIBSSH2_FXF_WRITE | LIBSSH2_FXF_CREAT | LIBSSH2_FXF_EXCL);
        if (!result.empty()) return result; // Never unlink a name we didn't create.
        result = Close(WriteFile());
        if (result.empty() && job.Cancelled()) result = "CANCELLED";
        if (result.empty()) {
            Attributes attrs{};
            result = Lstat(temp, attrs);
            if (result.empty()) result = CheckFile(attrs, job.size);
            if (result.empty() && Size(attrs) < 0) result = "UNSUPPORTED";
        }
        if (result.empty()) result = CheckUploadTarget(replace);
        if (result.empty()) {
            if (!job.BeginCommit()) result = "CANCELLED";
            else if (replace) {
                // libssh2 requires posix-rename@openssh.com v1; never fall back to unlink.
                result = Error(Retry([&] {
                    return libssh2_sftp_posix_rename_ex(sftp, temp.data(), temp.size(), job.path.data(),
                                                        job.path.size());
                }));
            } else {
                result = Error(Retry([&] {
                    return libssh2_sftp_rename_ex(sftp, temp.data(), temp.size(), job.path.data(),
                                                  job.path.size(), 0);
                }));
                // v3 servers can report a concurrent destination as FX_FAILURE.
                if (result == "REMOTE_IO") {
                    auto conflict = CheckUploadTarget(replace);
                    if (!conflict.empty()) result = conflict;
                }
            }
        }
        if (!result.empty() && alive) {
            Retry([&] { return libssh2_sftp_unlink_ex(sftp, temp.data(), temp.size()); });
        }
        return result;
    }
};
} // namespace

std::string RunSftp(FileJob &job)
{
    return SftpTask(job).Run();
}
} // namespace sshfiles

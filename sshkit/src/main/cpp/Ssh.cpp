#include "include/SshPort.h"
#include "FileBridge.h"
#include <libssh2.h>
#include <napi/native_api.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <pthread.h>
#include <unordered_set>
#include <utility>
#ifndef NDEBUG
#define LOG_TAG "TermKitSSH"
#define LOG_DOMAIN 0x0201
#include <hilog/log.h>
#endif

namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using Output = void (*)(void *, const uint8_t *, size_t);
constexpr size_t MaxInput = 1024 * 1024;
struct Grid {
    uint16_t columns = 80;
    uint16_t rows = 24;
};

void Erase(std::string &secret)
{
    volatile char *bytes = secret.data();
    for (size_t i = 0; i < secret.size(); ++i) bytes[i] = 0;
    secret.clear();
}

struct Credentials {
    std::string secret, privateKey;

    ~Credentials()
    {
        Erase(secret);
        Erase(privateKey);
    }
};

struct Client;
struct Worker;
struct Runtime {
    std::unordered_set<Worker *> workers;
};

struct Request {
    std::weak_ptr<Client> client;
    std::mutex stateLock, outputLock;
    std::condition_variable changed;
    std::string host, service, user, known;
    std::unique_ptr<Credentials> credentials = std::make_unique<Credentials>();
    napi_threadsafe_function notify = nullptr;
    int wake = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    std::atomic<bool> cancelled{false};
    std::atomic<bool> probe{false};
    std::shared_ptr<sshfiles::FileJob> file;
    bool verifying = false, confirmed = false, ready = false;
    Grid grid;
    const SshPort *owner = nullptr; // Borrowed from the bridge until unbind, under stateLock.
    void *context = nullptr;
    Output output = nullptr;
    std::string input;
#ifndef NDEBUG
    Clock::time_point queued{};
#endif

    void Release()
    {
        if (notify) napi_release_threadsafe_function(notify, napi_tsfn_release);
        notify = nullptr;
    }

    ~Request()
    {
        Release();
        if (wake >= 0) close(wake);
    }
};

// Accessed only on the owning ArkTS thread. Each worker and native port targets
// its own Request directly, so a stale port cannot resolve a later connection.
struct Client {
    Runtime *runtime;
    std::shared_ptr<Request> current;
    uint32_t sequence = 0;
    bool disposed = false;
};

// Called with stateLock. A saturated counter already has a wakeup pending.
void Wake(Request &request)
{
    request.changed.notify_one();
    const uint64_t signal = 1;
    while (::write(request.wake, &signal, sizeof(signal)) < 0 && errno == EINTR) {}
}

void Cancel(const std::shared_ptr<Request> &current)
{
    if (!current) return;
    std::lock_guard lock(current->stateLock);
    current->cancelled = true;
    current->ready = false;
    current->credentials.reset();
    current->input.clear();
    Wake(*current);
}

struct PortHandle : SshPort {
    mutable std::atomic<unsigned> refs{1};
    std::weak_ptr<Request> request;
    mutable bool claimed = false; // Guarded by the owning request's stateLock.
};

const PortHandle *Handle(const SshPort *self)
{
    return static_cast<const PortHandle *>(self);
}

void Retain(const SshPort *self) { ++Handle(self)->refs; }
void Release(const SshPort *self) { if (--Handle(self)->refs == 0) delete Handle(self); }

// Reserve the PTY before attaching a producer to the VT. The first valid
// layout may happen later; do not start the shell until the sink exists.
bool Claim(const SshPort *self)
{
    auto current = Handle(self)->request.lock();
    if (!current) return false;
    std::lock_guard lock(current->stateLock);
    if (!current->ready || current->owner || Handle(self)->claimed) return false;
    Handle(self)->claimed = true;
    current->owner = self;
    return true;
}

void Bind(const SshPort *self, void *context, Output output)
{
    auto current = Handle(self)->request.lock();
    if (!current || !output) return;
    std::lock_guard barrier(current->outputLock);
    std::lock_guard lock(current->stateLock);
    if (!current->ready || current->owner != self || current->output) return;
    current->context = context;
    current->output = output;
    Wake(*current);
}

void Unbind(const SshPort *self)
{
    auto current = Handle(self)->request.lock();
    if (!current) return;
    // Emit can synchronously reply under stateLock. Never wait for output
    // with stateLock held, even when the connection has already closed.
    std::lock_guard barrier(current->outputLock);
    std::lock_guard lock(current->stateLock);
    if (current->owner != self) return;
    current->output = nullptr;
    current->context = nullptr;
    current->owner = nullptr;
    Wake(*current);
}

void Resize(const SshPort *self, uint16_t columns, uint16_t rows)
{
    if (!columns || !rows) return;
    auto current = Handle(self)->request.lock();
    if (!current) return;
    std::lock_guard lock(current->stateLock);
    if (!current->ready || current->owner != self) return;
    current->grid = {columns, rows};
    Wake(*current);
}

bool Enqueue(const std::shared_ptr<Request> &current, const char *data, size_t size, const SshPort *sender = nullptr)
{
    if (!current) return false;
    std::lock_guard lock(current->stateLock);
    if (!current->ready || (sender && current->owner != sender) || !data ||
        size > MaxInput - current->input.size()) return false;
#ifndef NDEBUG
    if (current->input.empty()) current->queued = Clock::now();
#endif
    current->input.append(data, size);
    Wake(*current);
    return true;
}

bool PortWrite(const SshPort *self, const char *data, size_t size)
{
    return Enqueue(Handle(self)->request.lock(), data, size, self);
}

bool Emit(Request &request, const uint8_t *bytes, size_t size)
{
    // A temporarily detached terminal must not block a file task on the worker.
    std::lock_guard barrier(request.outputLock);
    if (request.cancelled || !request.output) return false;
    request.output(request.context, bytes, size);
    return true;
}

enum class State { Verify, Changed, Ready, Error, Closed, KeyRejected };
struct Result {
    State state;
    std::string detail;
};
struct Event {
    std::weak_ptr<Request> request;
    Result result;
};

void Deliver(napi_env env, napi_value callback, void *, void *data)
{
    std::unique_ptr<Event> event(static_cast<Event *>(data));
    if (!env || !callback) return;
    auto request = event->request.lock();
    if (!request) return;
    auto client = request->client.lock();
    if (!client || client->current != request) return;
    auto &result = event->result;
    {
        std::lock_guard lock(request->stateLock);
        if (result.state == State::Verify || result.state == State::Ready) {
            if (request->cancelled) return;
            if (result.state == State::Verify) request->verifying = true;
        } else {
            if (request->cancelled) result = {State::Closed, {}};
            client->current.reset();
        }
    }
    static constexpr const char *names[] = {"verify", "changed", "ready", "error", "closed", "keyRejected"};
    napi_value receiver, args[2];
    if (napi_get_undefined(env, &receiver) != napi_ok ||
        napi_create_string_utf8(env, names[static_cast<size_t>(result.state)], NAPI_AUTO_LENGTH, args) != napi_ok ||
        napi_create_string_utf8(env, result.detail.c_str(), result.detail.size(), args + 1) != napi_ok ||
        napi_call_function(env, receiver, callback, 2, args, nullptr) != napi_ok) {
        if (client->current == request) Cancel(request);
        bool thrown = false;
        if (napi_is_exception_pending(env, &thrown) == napi_ok && !thrown)
            napi_throw_error(env, nullptr, "SSH 状态回调失败");
    }
}

bool Post(const std::shared_ptr<Request> &request, Result result)
{
    if (!request->notify) return false;
    auto *event = new Event{request, std::move(result)};
    const auto status = napi_call_threadsafe_function(request->notify, event, napi_tsfn_nonblocking);
    if (status == napi_ok) return true;
    delete event;
    // After napi_closing the handle must not be touched, even for release.
    if (status == napi_closing) request->notify = nullptr;
    return false;
}

std::string Fingerprint(LIBSSH2_SESSION *session)
{
    const auto *hash = reinterpret_cast<const uint8_t *>(libssh2_hostkey_hash(session, LIBSSH2_HOSTKEY_HASH_SHA256));
    if (!hash) return {};
    constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string value = "SHA256:";
    unsigned bits = 0, count = 0;
    for (size_t i = 0; i < 32; ++i) {
        bits = (bits << 8) | hash[i];
        count += 8;
        while (count >= 6) {
            count -= 6;
            value += alphabet[(bits >> count) & 63];
        }
    }
    if (count) value += alphabet[(bits << (6 - count)) & 63];
    return value;
}

class Transport {
public:
    explicit Transport(const std::shared_ptr<Request> &job) : job(job), request(*job) {}
    ~Transport()
    {
        // Abort the transport first so even a half-finished SSH operation cannot
        // wait for a peer during channel/session destruction.
        if (fd >= 0) shutdown(fd, SHUT_RDWR);
        if (session) {
            libssh2_session_set_blocking(session, 1);
            libssh2_session_free(session); // also frees its channels
        }
        if (fd >= 0) close(fd);
    }

    Result Run();

private:
    const std::shared_ptr<Request> &job;
    Request &request;
    std::mutex &stateLock = request.stateLock;
    std::condition_variable &changed = request.changed;
    int fd = -1;
    LIBSSH2_SESSION *session = nullptr;
    LIBSSH2_CHANNEL *channel = nullptr;

    bool Open();
    enum class WaitMode { Any, Socket, Idle };
    bool Wait(short events, Clock::time_point deadline, WaitMode mode = WaitMode::Any);
    short Directions() const
    {
        const int flags = libssh2_session_block_directions(session);
        short events = 0;
        if (flags & LIBSSH2_SESSION_BLOCK_INBOUND) events |= POLLIN;
        if (flags & LIBSSH2_SESSION_BLOCK_OUTBOUND) events |= POLLOUT;
        return events ? events : POLLIN;
    }

    template<class Operation> bool Retry(Operation operation)
    {
        const auto deadline = Clock::now() + 20s;
        while (!request.cancelled) {
            const int rc = operation();
            if (rc != LIBSSH2_ERROR_EAGAIN) return rc == 0;
            if (!Wait(Directions(), deadline)) return false;
        }
        return false;
    }

    bool SetSize(Grid &grid);
    Result Pump(Grid grid);
};

bool Transport::Wait(short events, Clock::time_point deadline, WaitMode mode)
{
    pollfd fds[] = {{fd, events, 0}, {request.wake, POLLIN, 0}};
    while (!request.cancelled) {
        int timeout = -1;
        if (deadline != Clock::time_point::max()) {
            timeout = static_cast<int>(std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count());
            if (timeout <= 0) return mode == WaitMode::Idle;
        }
        const int rc = poll(fds, 2, timeout);
        if (rc < 0 && errno == EINTR) continue;
        if (rc < 0 || request.cancelled || (fds[0].revents & POLLNVAL)) return false;
        if (!rc) return mode == WaitMode::Idle;
        if (fds[1].revents) {
            uint64_t count;
            while (::read(request.wake, &count, sizeof(count)) < 0 && errno == EINTR) {}
        }
        if (mode != WaitMode::Socket || fds[0].revents) return true;
    }
    return false;
}

bool Transport::Open()
{
    addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICSERV;
    addrinfo *head = nullptr;
    if (getaddrinfo(request.host.c_str(), request.service.c_str(), &hints, &head) != 0) return false;
    std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> addresses(head, freeaddrinfo);
    const auto deadline = Clock::now() + 20s;
    for (auto *addr = head; addr && !request.cancelled && Clock::now() < deadline; addr = addr->ai_next) {
        fd = socket(addr->ai_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, addr->ai_protocol);
        if (fd < 0) continue;
        const int noDelay = 1;
        // Retry interruptions, but keep the default TCP behavior on other failures.
        while (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &noDelay, sizeof(noDelay)) < 0 && errno == EINTR) {}
        if (::connect(fd, addr->ai_addr, addr->ai_addrlen) == 0) return true;
        if (errno == EINPROGRESS && Wait(POLLOUT, std::min(deadline, Clock::now() + 8s), WaitMode::Socket)) {
            int error = 0;
            socklen_t size = sizeof(error);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) == 0 && !error) return true;
        }
        close(fd);
        fd = -1;
    }
    return false;
}

bool Transport::SetSize(Grid &grid)
{
    Grid target;
    {
        std::lock_guard lock(stateLock);
        target = request.grid;
    }
    if (grid.columns == target.columns && grid.rows == target.rows) return true;
    grid = target;
    return Retry([&] { return libssh2_channel_request_pty_size(channel, grid.columns, grid.rows); });
}

Result KeyFailure(LIBSSH2_SESSION *session, int rc)
{
    switch (rc) {
        case LIBSSH2_ERROR_KEYFILE_AUTH_FAILED:
            return {State::KeyRejected, "无法解锁 SSH 私钥，请重新输入口令或更换私钥"};
        case LIBSSH2_ERROR_FILE:
            // The OpenSSL backend also returns FILE for some OpenSSH passphrase failures.
            return {State::KeyRejected, "无法读取 SSH 私钥，请重新输入口令或更换私钥"};
        case LIBSSH2_ERROR_METHOD_NONE:
        case LIBSSH2_ERROR_ALGO_UNSUPPORTED:
            return {State::KeyRejected, "SSH 签名算法不兼容，请更换私钥"};
        case LIBSSH2_ERROR_AUTHENTICATION_FAILED:
            return {State::KeyRejected, "服务器拒绝公钥认证，请核对用户名或更换私钥"};
        case LIBSSH2_ERROR_PUBLICKEY_UNVERIFIED: {
            // This libssh2 version also wraps failed USERAUTH packet reads in -19.
            char *message = nullptr;
            libssh2_session_last_error(session, &message, nullptr, 0);
            if (message && std::string_view(message).find("Waiting for ") == 0) break;
            return {State::KeyRejected, "SSH 私钥认证未通过，请重新输入口令或更换私钥"};
        }
    }
    return {State::Error, "SSH 私钥认证未完成，请检查连接后重试"};
}

Result Transport::Run()
{
    if (request.cancelled || !Open()) return {State::Error, "无法连接 SSH 服务器"};
    session = libssh2_session_init();
    if (!session) return {State::Error, "SSH 初始化失败"};
    libssh2_session_set_blocking(session, 0);
    if (!Retry([&] { return libssh2_session_handshake(session, fd); })) return {State::Error, "SSH 握手失败"};
    const std::string fingerprint = Fingerprint(session);
    if (fingerprint.empty()) return {State::Error, "无法获取主机指纹"};
    if (request.known.empty()) {
        if (!Post(job, {State::Verify, fingerprint})) return {State::Error, "无法请求主机确认"};
        std::unique_lock lock(stateLock);
        if (!changed.wait_for(lock, 120s, [&] { return request.cancelled || request.confirmed; }))
            return {State::Error, "主机指纹确认超时"};
    } else if (request.known != fingerprint) {
        return {State::Changed, fingerprint};
    }

    // Transfer ownership only after host verification. Keep the same buffers
    // across EAGAIN without holding the UI's state lock during key decryption.
    std::unique_ptr<Credentials> credentials;
    {
        std::lock_guard lock(stateLock);
        if (request.cancelled) return {State::Closed, {}};
        credentials = std::move(request.credentials);
    }
    const bool useKey = !credentials->privateKey.empty();
    int keyResult = LIBSSH2_ERROR_EAGAIN;
    const bool authenticated = Retry([&] {
        if (useKey) {
            keyResult = libssh2_userauth_publickey_frommemory(session, request.user.data(), request.user.size(),
                nullptr, 0, credentials->privateKey.data(), credentials->privateKey.size(), credentials->secret.c_str());
            return keyResult;
        }
        return libssh2_userauth_password_ex(session, request.user.data(), static_cast<unsigned>(request.user.size()),
            credentials->secret.data(), static_cast<unsigned>(credentials->secret.size()), nullptr);
    });
    credentials.reset();
    if (request.cancelled) return {State::Closed, {}};
    if (!authenticated) {
        if (useKey) return KeyFailure(session, keyResult);
        return {State::Error, "SSH 密码认证失败"};
    }
    Grid grid;
    {
        std::lock_guard lock(stateLock);
        grid = request.grid;
    }
    if (!Retry([&] {
        channel = libssh2_channel_open_session(session);
        return channel ? 0 : libssh2_session_last_errno(session);
    }) || !channel || !Retry([&] {
        return libssh2_channel_handle_extended_data2(channel, LIBSSH2_CHANNEL_EXTENDED_DATA_MERGE);
    })) return {State::Error, "无法打开 SSH 通道"};
    constexpr char term[] = "xterm-256color";
    if (!Retry([&] {
        return libssh2_channel_request_pty_ex(channel, term, sizeof(term) - 1, nullptr, 0, grid.columns, grid.rows, 0, 0);
    })) return {State::Error, "无法分配远程终端"};
    {
        std::lock_guard lock(stateLock);
        if (request.cancelled) return {State::Closed, {}};
        request.ready = true;
    }
    // ArkTS creates the surface in response to ready. Delay shell startup until
    // there is a sink, and apply any grid change made during attachment first.
    if (!Post(job, {State::Ready, {}})) return {State::Error, "无法通知终端就绪"};
    return Pump(grid);
}

Result Transport::Pump(Grid grid)
{
    // Bound unacknowledged TCP data, not silence on the PTY. Unsupported
    // kernels retain their own retransmission timeout.
    const int timeoutMs = 15000;
    setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &timeoutMs, sizeof(timeoutMs));
    libssh2_keepalive_config(session, 0, 2);
    auto nextBeat = Clock::now() + 30s;
    auto earliestBeat = Clock::now();
    char buffer[16384];
    std::string batch;
    size_t offset = 0;
    bool retryWrite = false, flushingRead = false;
    bool started = false;
    size_t held = 0;
#ifndef NDEBUG
    Clock::time_point queued{}, sent{};
    unsigned pending = 0, sequence = 0;
#endif
    // Run to a libssh2 packet boundary before yielding the socket to another
    // channel. In particular a partial PTY write cannot be interleaved.
    auto terminal = [&](bool servicingFile) -> Result {
      while (!request.cancelled) {
        if (!started || held) {
            std::unique_lock lock(stateLock);
            changed.wait(lock, [&] { return request.cancelled || request.output || request.file; });
            if (request.cancelled) break;
            if (!request.output) return {State::Ready, {}};
            lock.unlock();
            if (held) {
                if (!Emit(request, reinterpret_cast<const uint8_t *>(buffer), held)) continue;
                held = 0;
            }
            if (!started) {
                if (!SetSize(grid) || !Retry([&] { return libssh2_channel_shell(channel); }))
                    return {State::Error, "无法启动远程 Shell"};
                started = true;
            }
        }
        if (!retryWrite && !flushingRead && !SetSize(grid)) return {State::Error, "远程终端尺寸更新失败"};
        if (offset == batch.size()) {
            batch.clear();
            offset = 0;
            std::lock_guard lock(stateLock);
            batch.swap(request.input);
#ifndef NDEBUG
            queued = request.queued;
#endif
        }
        bool progress = false;
        short events = 0;
        if (!flushingRead && !batch.empty()) {
            // EAGAIN must retry with exactly the same pointer and length.
            const size_t length = std::min(sizeof(buffer), batch.size() - offset);
            const auto written = libssh2_channel_write(channel, batch.data() + offset, length);
            if (written < 0 && written != LIBSSH2_ERROR_EAGAIN) return {State::Error, "SSH 写入失败"};
            retryWrite = written <= 0;
            if (retryWrite) events = Directions();
            else {
                offset += static_cast<size_t>(written);
#ifndef NDEBUG
                const auto now = Clock::now();
                if (!pending++) sent = now;
                OH_LOG_INFO(LOG_APP, "TKPerf tx=%{public}u queueWriteUs=%{public}lld", ++sequence,
                    (long long)std::chrono::duration_cast<std::chrono::microseconds>(now - queued).count());
#endif
                progress = true;
            }
        }
        if (!(events & POLLOUT)) {
            // A read can itself be sending a window adjustment. Finish that
            // packet before starting a different outgoing SSH operation.
            flushingRead = false;
            const bool waitingForWindow = retryWrite && !libssh2_channel_window_write(channel);
            const auto count = libssh2_channel_read(channel, buffer, sizeof(buffer));
            if (count > 0) {
#ifndef NDEBUG
                const auto received = Clock::now();
#endif
                if (!Emit(request, reinterpret_cast<const uint8_t *>(buffer), static_cast<size_t>(count))) {
                    held = static_cast<size_t>(count);
                    continue;
                }
#ifndef NDEBUG
                if (pending) {
                    OH_LOG_INFO(LOG_APP, "TKPerf nextRxAfter=%{public}u writes=%{public}u rxUs=%{public}lld waitUs=%{public}lld",
                        sequence, pending,
                        (long long)std::chrono::duration_cast<std::chrono::microseconds>(received.time_since_epoch()).count(),
                        (long long)std::chrono::duration_cast<std::chrono::microseconds>(received - sent).count());
                    pending = 0;
                }
#endif
                progress = true;
            } else if (libssh2_channel_eof(channel) || count == LIBSSH2_ERROR_CHANNEL_CLOSED) {
                break;
            } else if (count < 0 && count != LIBSSH2_ERROR_EAGAIN) {
                return {State::Error, "SSH 读取失败"};
            } else {
                events |= Directions();
                flushingRead = (events & POLLOUT) != 0;
                // A window update alone may have been consumed by read without
                // producing any terminal output or leaving the socket readable.
                if (waitingForWindow && !flushingRead && libssh2_channel_window_write(channel)) progress = true;
            }
        }
        if (retryWrite || flushingRead) {
            if (progress) continue;
            if (!Wait(events, Clock::time_point::max())) return {State::Error, "SSH 连接中断"};
            continue;
        }
        if (request.probe.exchange(false)) nextBeat = earliestBeat;
        if (Clock::now() >= nextBeat) {
            // libssh2 masks keepalive EAGAIN. Wait for room first and never
            // start another SSH operation with a partially sent packet.
            if (!Wait(POLLOUT, Clock::now() + 20s, WaitMode::Socket) ||
                libssh2_keepalive_send(session, nullptr) != 0 || (Directions() & POLLOUT))
                return {State::Error, "SSH 心跳发送失败"};
            earliestBeat = Clock::now() + 2s;
            nextBeat = Clock::now() + 30s;
        }
        if (servicingFile) return {State::Ready, {}};
        {
            std::lock_guard lock(stateLock);
            if (request.file) return {State::Ready, {}};
        }
        if (progress) continue;
        if (!Wait(events, nextBeat, WaitMode::Idle)) return {State::Error, "SSH 连接中断"};
      }
      return {State::Closed, {}};
    };
    while (!request.cancelled) {
        auto status = terminal(false);
        if (status.state != State::Ready) return status;
        std::shared_ptr<sshfiles::FileJob> file;
        {
            std::lock_guard lock(stateLock);
            file = request.file;
        }
        file->session = session;
        file->yield = [&](bool again) {
            if (request.cancelled || status.state != State::Ready) return false;
            if (again) {
                const short events = Directions();
                // An outbound EAGAIN owns the exact in-flight packet. Do not
                // start even a PTY window adjustment until it has drained.
                if (events & POLLOUT) {
                    if (Wait(POLLOUT, Clock::now() + 20s, WaitMode::Socket)) return true;
                    status = {State::Error, "SSH 连接中断"};
                    return false;
                }
                if (!Wait(POLLIN, Clock::now() + 50ms, WaitMode::Idle)) {
                    status = {State::Error, "SSH 连接中断"};
                    return false;
                }
            }
            status = terminal(true);
            return status.state == State::Ready;
        };
        std::string code;
        if (!request.cancelled && !file->Cancelled()) code = file->ValidateLocalFile();
        if (request.cancelled) code = "DISCONNECTED";
        else if (file->Cancelled()) code = "CANCELLED";
        else if (code.empty()) code = file->Run();
        {
            std::lock_guard lock(stateLock);
            request.file.reset();
        }
        file->Complete(std::move(code));
        if (status.state != State::Ready) return status;
    }
    return {State::Closed, {}};
}

// The TSFN owns this record until all queued events have drained. Disconnect
// only signals cancellation, never waits for a resolver on the UI thread.
struct Worker {
    Runtime *runtime;
    std::shared_ptr<Request> request;
    pthread_t thread{};
    bool started = false;

    void Join()
    {
        if (!started) return;
        pthread_join(thread, nullptr);
        started = false;
    }
};

void *Work(void *data)
{
    auto request = static_cast<Worker *>(data)->request;
    Result result = Transport(request).Run();
    std::shared_ptr<sshfiles::FileJob> unfinished;
    {
        std::lock_guard lock(request->stateLock);
        request->ready = false;
        request->credentials.reset();
        request->input.clear();
        unfinished = std::move(request->file);
    }
    if (unfinished) unfinished->Complete("DISCONNECTED");
    Post(request, std::move(result));
    request->Release();
    return nullptr;
}

void FinishWorker(napi_env, void *data, void *)
{
    std::unique_ptr<Worker> worker(static_cast<Worker *>(data));
    if (worker->runtime) worker->runtime->workers.erase(worker.get());
    Cancel(worker->request);
    worker->Join();
}

std::mutex libraryLock;
size_t environments = 0;

void Cleanup(void *data)
{
    std::unique_ptr<Runtime> runtime(static_cast<Runtime *>(data));
    for (auto *worker : runtime->workers) Cancel(worker->request);
    for (auto *worker : runtime->workers) {
        worker->Join();
        worker->runtime = nullptr;
    }
    std::lock_guard lock(libraryLock);
    if (--environments == 0) libssh2_exit();
}

constexpr napi_type_tag ClientTag{0x23073962b5a2439aULL, 0x920643acfa37d615ULL};

std::shared_ptr<Client> Receiver(napi_env env, napi_callback_info info)
{
    napi_value self;
    void *data = nullptr;
    bool matches = false;
    if (napi_get_cb_info(env, info, nullptr, nullptr, &self, nullptr) != napi_ok ||
        napi_check_object_type_tag(env, self, &ClientTag, &matches) != napi_ok || !matches ||
        napi_unwrap(env, self, &data) != napi_ok || !data) {
        napi_throw_type_error(env, nullptr, "SSH 接口必须由原连接实例调用");
        return nullptr;
    }
    return *static_cast<std::shared_ptr<Client> *>(data);
}

void DisposeClient(Client &client)
{
    client.disposed = true;
    Cancel(client.current);
    client.current.reset();
}

void FinalizeClient(napi_env, void *data, void *)
{
    std::unique_ptr<std::shared_ptr<Client>> handle(static_cast<std::shared_ptr<Client> *>(data));
    DisposeClient(**handle);
}

napi_value Dispose(napi_env env, napi_callback_info info)
{
    auto client = Receiver(env, info);
    if (client) DisposeClient(*client);
    return nullptr;
}

bool Text(napi_env env, napi_value arg, std::string &value, size_t limit)
{
    size_t length = 0, copied = 0;
    if (napi_get_value_string_utf8(env, arg, nullptr, 0, &length) != napi_ok || length > limit) return false;
    value.resize(length);
    return napi_get_value_string_utf8(env, arg, value.data(), length + 1, &copied) == napi_ok && copied == length;
}

napi_value Connect(napi_env env, napi_callback_info info)
{
    auto client = Receiver(env, info);
    if (!client) return nullptr;
    if (client->disposed) {
        napi_throw_error(env, "DISPOSED", "SSH 实例已释放");
        return nullptr;
    }
    auto request = std::make_shared<Request>();
    request->client = client;
    auto &credentials = *request->credentials;
    napi_value args[8], name;
    size_t count = 8;
    double port;
    napi_valuetype type;
    if (napi_get_cb_info(env, info, &count, args, nullptr, nullptr) != napi_ok || (count != 6 && count != 7) ||
        !Text(env, args[0], request->host, 1024) || request->host.empty() || request->host.find('\0') != std::string::npos ||
        napi_get_value_double(env, args[1], &port) != napi_ok || !(port >= 1 && port <= 65535) || port != static_cast<int>(port) ||
        !Text(env, args[2], request->user, 1024) || request->user.empty() || request->user.find('\0') != std::string::npos ||
        !Text(env, args[3], credentials.secret, 65536) || !Text(env, args[4], request->known, 256) ||
        napi_typeof(env, args[5], &type) != napi_ok || type != napi_function) {
        napi_throw_type_error(env, nullptr, "SSH 连接参数无效");
        return nullptr;
    }
    if (count == 7) {
        if (!Text(env, args[6], credentials.privateKey, 8192) || credentials.privateKey.empty() ||
            credentials.privateKey.find('\0') != std::string::npos) {
            napi_throw_type_error(env, nullptr, "SSH 私钥须为 1 至 8192 字节且不能包含 NUL");
            return nullptr;
        }
        if (credentials.secret.find('\0') != std::string::npos) {
            napi_throw_type_error(env, nullptr, "SSH 私钥口令不能包含 NUL");
            return nullptr;
        }
    }
    request->service = std::to_string(static_cast<int>(port));
    auto worker = std::make_unique<Worker>();
    worker->request = request;
    worker->runtime = client->runtime;
    if (request->wake < 0 || napi_create_string_utf8(env, "SSHKit", NAPI_AUTO_LENGTH, &name) != napi_ok ||
        napi_create_threadsafe_function(env, args[5], nullptr, name, 0, 1, worker.get(), FinishWorker, nullptr,
            Deliver, &request->notify) != napi_ok) {
        napi_throw_error(env, nullptr, "无法启动 SSH 连接");
        return nullptr;
    }
    auto *record = worker.release();
    client->runtime->workers.insert(record);
    if (pthread_create(&record->thread, nullptr, Work, record) != 0) {
        request->Release();
        napi_throw_error(env, nullptr, "无法创建 SSH 工作线程");
        return nullptr;
    }
    record->started = true;
    Cancel(client->current);
    client->current = std::move(request);
    return nullptr;
}

napi_value Confirm(napi_env env, napi_callback_info info)
{
    auto client = Receiver(env, info);
    if (!client || !client->current) return nullptr;
    auto current = client->current;
    std::lock_guard lock(current->stateLock);
    if (current->verifying && !current->cancelled) {
        current->verifying = false;
        current->confirmed = true;
        current->changed.notify_one();
    }
    return nullptr;
}

napi_value Disconnect(napi_env env, napi_callback_info info)
{
    auto client = Receiver(env, info);
    if (client) Cancel(client->current);
    return nullptr;
}

napi_value Probe(napi_env env, napi_callback_info info)
{
    auto client = Receiver(env, info);
    if (!client || !client->current) return nullptr;
    auto current = client->current;
    std::lock_guard lock(current->stateLock);
    if (current->ready) {
        current->probe = true;
        Wake(*current);
    }
    return nullptr;
}

napi_value Write(napi_env env, napi_callback_info info)
{
    auto client = Receiver(env, info);
    if (!client) return nullptr;
    napi_value arg, result;
    size_t count = 1;
    std::string data;
    const bool ok = napi_get_cb_info(env, info, &count, &arg, nullptr, nullptr) == napi_ok && count == 1 &&
        Text(env, arg, data, MaxInput) && Enqueue(client->current, data.data(), data.size());
    if (napi_get_boolean(env, ok, &result) != napi_ok) {
        napi_throw_error(env, nullptr, "无法返回 SSH 写入状态");
        return nullptr;
    }
    return result;
}

napi_value Port(napi_env env, napi_callback_info info)
{
    auto client = Receiver(env, info);
    if (!client) return nullptr;
    auto current = client->current;
    if (current) {
        std::lock_guard lock(current->stateLock);
        if (!current->ready) current.reset();
    }
    if (!current) {
        napi_throw_error(env, "NOT_READY", "SSH 连接未就绪");
        return nullptr;
    }
    auto *port = new PortHandle();
    static_cast<SshPort &>(*port) = {3, Retain, Release, Claim, Bind, Resize, Unbind, PortWrite};
    port->request = current;
    napi_value value;
    auto release = [](napi_env, void *data, void *) { Release(static_cast<SshPort *>(data)); };
    if (napi_create_external(env, static_cast<SshPort *>(port), release, nullptr, &value) != napi_ok) {
        Release(port);
        napi_throw_error(env, nullptr, "无法创建 SSH 终端接口");
        return nullptr;
    }
    return value;
}

napi_value StartFile(napi_env env, napi_callback_info info)
{
    auto client = Receiver(env, info);
    if (!client) return nullptr;
    auto current = client->current;
    if (!current) {
        napi_throw_error(env, "NOT_READY", "NOT_READY");
        return nullptr;
    }
    auto file = sshfiles::ParseFile(env, info);
    if (!file) return nullptr;
    std::lock_guard lock(current->stateLock);
    if (!current->ready || current->cancelled || current->file) {
        const char *code = current->file ? "BUSY" : "NOT_READY";
        napi_throw_error(env, code, code);
        return nullptr;
    }
    napi_value id;
    file->id = ++client->sequence;
    if (napi_create_uint32(env, file->id, &id) != napi_ok) return nullptr;
    current->file = std::move(file);
    Wake(*current);
    return id;
}

napi_value CancelFile(napi_env env, napi_callback_info info)
{
    auto client = Receiver(env, info);
    if (!client) return nullptr;
    auto current = client->current;
    napi_value arg, value;
    size_t count = 1;
    double id;
    bool accepted = false;
    if (current && napi_get_cb_info(env, info, &count, &arg, nullptr, nullptr) == napi_ok && count == 1 &&
        napi_get_value_double(env, arg, &id) == napi_ok) {
        std::lock_guard lock(current->stateLock);
        if (current->file && current->file->id == id && current->file->Cancel()) {
            accepted = true;
            Wake(*current);
        }
    }
    napi_get_boolean(env, accepted, &value);
    return value;
}

napi_value CreateClient(napi_env env, napi_callback_info info)
{
    napi_property_descriptor methods[] = {
        {"dispose", nullptr, Dispose, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"startFile", nullptr, StartFile, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"cancelFile", nullptr, CancelFile, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"connect", nullptr, Connect, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"confirm", nullptr, Confirm, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"disconnect", nullptr, Disconnect, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"probe", nullptr, Probe, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"write", nullptr, Write, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"port", nullptr, Port, nullptr, nullptr, nullptr, napi_default, nullptr}
    };
    napi_value value;
    void *runtime = nullptr;
    auto handle = std::make_unique<std::shared_ptr<Client>>(std::make_shared<Client>());
    if (napi_get_cb_info(env, info, nullptr, nullptr, nullptr, &runtime) != napi_ok || !runtime ||
        napi_create_object(env, &value) != napi_ok || napi_type_tag_object(env, value, &ClientTag) != napi_ok ||
        napi_define_properties(env, value, sizeof(methods) / sizeof(methods[0]), methods) != napi_ok ||
        napi_wrap(env, value, handle.get(), FinalizeClient, nullptr, nullptr) != napi_ok) {
        napi_throw_error(env, nullptr, "无法创建 SSH 实例");
        return nullptr;
    }
    (*handle)->runtime = static_cast<Runtime *>(runtime);
    handle.release();
    return value;
}

napi_value Init(napi_env env, napi_value exports)
{
    auto runtime = std::make_unique<Runtime>();
    napi_property_descriptor factory{"createClient", nullptr, CreateClient, nullptr, nullptr, nullptr,
        napi_default, runtime.get()};
    std::lock_guard lock(libraryLock);
    if (!environments && libssh2_init(0) != 0) {
        napi_throw_error(env, nullptr, "SSH 初始化失败");
        return nullptr;
    }
    if (napi_define_properties(env, exports, 1, &factory) != napi_ok ||
        napi_add_env_cleanup_hook(env, Cleanup, runtime.get()) != napi_ok) {
        if (!environments) libssh2_exit();
        napi_throw_error(env, nullptr, "SSH 模块注册失败");
        return nullptr;
    }
    ++environments;
    runtime.release();
    return exports;
}
} // namespace

extern "C" __attribute__((constructor)) void RegisterSshKit()
{
    static napi_module module{1, 0, nullptr, Init, "sshkit", nullptr, {nullptr}};
    napi_module_register(&module);
}

#include "FileBridge.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace sshfiles {
namespace {
struct Event {
    std::string backend, code;
    int64_t done, total;
    std::vector<Entry> entries;
    std::shared_ptr<std::atomic<bool>> pending;
};

void Deliver(napi_env env, napi_value callback, void *, void *data)
{
    std::unique_ptr<Event> event(static_cast<Event *>(data));
    if (!env || !callback) return;
    auto text = [env](napi_value obj, const char *key, const std::string &value) {
        napi_value v;
        if (napi_create_string_utf8(env, value.data(), value.size(), &v) == napi_ok)
            napi_set_named_property(env, obj, key, v);
    };
    auto number = [env](napi_value obj, const char *key, int64_t value) {
        napi_value v;
        if (napi_create_int64(env, value, &v) == napi_ok) napi_set_named_property(env, obj, key, v);
    };
    napi_value obj, entries, receiver;
    if (napi_create_object(env, &obj) != napi_ok || napi_get_undefined(env, &receiver) != napi_ok ||
        napi_create_array_with_length(env, event->entries.size(), &entries) != napi_ok) return;
    if (event->pending) event->pending->store(false);
    text(obj, "kind", event->pending ? "progress" : "done");
    text(obj, "backend", event->backend);
    text(obj, "code", event->code);
    number(obj, "done", event->done);
    number(obj, "total", event->total);
    for (size_t i = 0; i < event->entries.size(); i++) {
        napi_handle_scope scope;
        if (napi_open_handle_scope(env, &scope) != napi_ok) return;
        const auto &entry = event->entries[i];
        napi_value item;
        if (napi_create_object(env, &item) == napi_ok) {
            text(item, "name", entry.name);
            text(item, "type", entry.type);
            number(item, "size", entry.size);
            napi_set_element(env, entries, i, item);
        }
        napi_close_handle_scope(env, scope);
    }
    napi_set_named_property(env, obj, "entries", entries);
    napi_call_function(env, receiver, callback, 1, &obj, nullptr);
}

struct Callback {
    napi_threadsafe_function fn = nullptr;
    std::shared_ptr<std::atomic<bool>> pending = std::make_shared<std::atomic<bool>>(false);

    ~Callback() { if (fn) napi_release_threadsafe_function(fn, napi_tsfn_release); }

    void Send(FileJob &job, bool final, std::string code)
    {
        if (!final && pending->exchange(true)) return;
        auto event = std::make_unique<Event>();
        event->backend = job.backend;
        event->code = std::move(code);
        event->done = job.done;
        event->total = job.size;
        if (!final) event->pending = pending;
        else if (event->code.empty()) event->entries.swap(job.entries);
        if (napi_call_threadsafe_function(fn, event.get(), napi_tsfn_nonblocking) == napi_ok) event.release();
    }
};

bool String(napi_env env, napi_value arg, std::string &text, size_t limit)
{
    size_t len = 0, copied = 0;
    if (napi_get_value_string_utf8(env, arg, nullptr, 0, &len) != napi_ok || !len || len > limit) return false;
    text.resize(len);
    return napi_get_value_string_utf8(env, arg, text.data(), len + 1, &copied) == napi_ok &&
        copied == len && text.find('\0') == std::string::npos;
}

bool ValidPath(std::string &path, Operation op)
{
    if (path.empty() || path.front() != '/') return false;
    while (path.size() > 1 && path.back() == '/') {
        if (op != Operation::List) return false;
        path.pop_back();
    }
    if (path == "/") return op == Operation::List;
    for (size_t start = 1; start < path.size();) {
        auto end = path.find('/', start);
        auto part = path.substr(start, end - start);
        if (part.empty() || part.size() > 255 || part == "." || part == "..") return false;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return true;
}

const char *LocalFile(FileJob &job, int fd)
{
    if (job.op == Operation::List) return fd == -1 ? nullptr : "INVALID_ARGUMENT";
    job.fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    struct stat st{};
    if (job.fd < 0 || fstat(job.fd, &st) || !S_ISREG(st.st_mode)) return "LOCAL_IO";
    const int flags = fcntl(job.fd, F_GETFL);
    if (flags < 0) return "LOCAL_IO";
    if (job.op == Operation::Download) {
        if ((flags & O_ACCMODE) == O_RDONLY || (flags & O_APPEND)) return "LOCAL_IO";
        if (st.st_size != 0) return "EXISTS";
    } else {
        if ((flags & O_ACCMODE) == O_WRONLY) return "LOCAL_IO";
        job.size = st.st_size;
    }
    return nullptr;
}
}

std::shared_ptr<FileJob> ParseFile(napi_env env, napi_callback_info info)
{
    auto fail = [env](const char *code) -> std::shared_ptr<FileJob> {
        napi_throw_error(env, code, code);
        return nullptr;
    };
    auto job = std::make_shared<FileJob>();
    napi_value args[7], name;
    size_t argc = 7;
    double fd;
    napi_valuetype type;
    std::string op;
    if (napi_get_cb_info(env, info, &argc, args, nullptr, nullptr) != napi_ok || argc != 6 ||
        !String(env, args[0], op, 8) || !String(env, args[3], job->mode, 12) ||
        (job->mode != "sftp" && job->mode != "allowExec" && job->mode != "exec") ||
        napi_get_value_double(env, args[2], &fd) != napi_ok || !(fd >= -1 && fd <= INT32_MAX) ||
        static_cast<int>(fd) != fd || napi_get_value_bool(env, args[4], &job->overwrite) != napi_ok ||
        (job->overwrite && op != "upload") || napi_typeof(env, args[5], &type) != napi_ok || type != napi_function)
        return fail("INVALID_ARGUMENT");
    if (op == "list") job->op = Operation::List;
    else if (op == "download") job->op = Operation::Download;
    else if (op == "upload") job->op = Operation::Upload;
    else return fail("INVALID_ARGUMENT");
    if (!String(env, args[1], job->path, 4095) || !ValidPath(job->path, job->op)) return fail("INVALID_PATH");
    if (const char *error = LocalFile(*job, static_cast<int>(fd))) return fail(error);
    auto cb = std::make_shared<Callback>();
    if (napi_create_string_utf8(env, "SSHFiles", NAPI_AUTO_LENGTH, &name) != napi_ok ||
        napi_create_threadsafe_function(env, args[5], nullptr, name, 0, 1, nullptr, nullptr, nullptr,
            Deliver, &cb->fn) != napi_ok) return fail("NOT_READY");
    job->progress = [cb, ptr = job.get()] { cb->Send(*ptr, false, {}); };
    job->finish = [cb, ptr = job.get()](std::string code) { cb->Send(*ptr, true, std::move(code)); };
    return job;
}
} // namespace sshfiles

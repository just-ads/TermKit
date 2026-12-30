#pragma once
#include "FileJob.h"
#include <napi/native_api.h>
#include <memory>

namespace sshfiles {
std::shared_ptr<FileJob> ParseFile(napi_env env, napi_callback_info info);
} // namespace sshfiles

// control_protocol.h — userzfsd control socket protocol.
//
// Transport: a Unix-domain stream socket. Each message is a frame:
//   4-byte big-endian length N (1 ≤ N ≤ 16 MiB), then N bytes of UTF-8 JSON.
// The client sends a request object, the daemon answers with one response
// object, and the connection may carry further request/response pairs.
//
//   request : {"cmd": "<command>", "args": {...}}
//   response: {"ok": true,  "result": ...}
//           | {"ok": false, "error": "<message>", "code": <int>}
//
// Commands are listed in doc/design/daemon.md.
#pragma once

#include "json.h"

#include <string>

namespace userzfs::control {

constexpr uint32_t kMaxFrame = 16u << 20;
constexpr const char* kDefaultSocketPath = "/var/run/userzfs/userzfsd.sock";

// Frame I/O on a connected socket. Return false on EOF or error.
bool sendMessage(int fd, const json::Value& msg);
bool recvMessage(int fd, json::Value& msg, std::string* error = nullptr);

// Unix-domain sockets. Paths longer than sun_path are handled by resolving
// them relative to their directory. Return -1 and set `error` on failure.
int listenUnix(const std::string& path, std::string& error);
int connectUnix(const std::string& path, std::string& error);

json::Value makeRequest(const std::string& cmd, json::Value args = json::Value::object());
json::Value makeOk(json::Value result = json::Value::object());
json::Value makeError(const std::string& message, int code = -1);

} // namespace userzfs::control

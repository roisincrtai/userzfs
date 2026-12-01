// rpc.h — DCE/RPC 1.1 connection-oriented PDUs over SMB named pipes
// [C706, MS-RPCE] with the srvsvc [MS-SRVS] and wkssvc [MS-WKST] calls
// clients use to browse a server: NetrShareEnum, NetrShareGetInfo,
// NetrServerGetInfo, NetrWkstaGetInfo.
#pragma once

#include "wire.h"

#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace userzfs::smb {

struct RpcShareInfo {
    std::string name;
    uint32_t type = 0;   // STYPE_DISKTREE 0, STYPE_IPC 3 | STYPE_SPECIAL 0x80000000
    std::string comment;
    std::string path;
};

struct RpcServerInfo {
    std::string serverName;
    std::string workgroup;
    std::string comment;
    std::vector<RpcShareInfo> shares;
};

class RpcPipe {
public:
    RpcPipe(std::string pipeName, std::function<RpcServerInfo()> info);

    static bool known(const std::string& pipeName);  // srvsvc, wkssvc

    // Client -> server bytes (whole or partial PDUs).
    void write(const uint8_t* p, size_t n);
    // Server -> client bytes waiting to be read.
    size_t available() const;
    size_t read(uint8_t* out, size_t max);

private:
    void processPdu(const uint8_t* p, size_t n);
    void bind(const uint8_t* p, size_t n, uint8_t replyType);
    void request(const uint8_t* p, size_t n);
    void respond(uint32_t callId, uint16_t ctxId, const Bytes& stub);
    void fault(uint32_t callId, uint16_t ctxId, uint32_t status);
    bool call(uint16_t opnum, const uint8_t* stub, size_t n, Bytes& out);

    std::string m_name;
    std::function<RpcServerInfo()> m_info;
    mutable std::mutex m_mutex;
    Bytes m_in, m_out;
    Bytes m_reqStub;          // fragments of the current request
    uint16_t m_maxXmit = 4280;
    uint32_t m_assocGroup = 0x12345;
    bool m_bound = false;
    uint16_t m_ctxId = 0;
};

} // namespace userzfs::smb

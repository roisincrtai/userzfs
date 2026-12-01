// fileops.h — helpers shared by the file command handlers (files.cpp, info.cpp).
#pragma once

#include "server.h"

#include <string>

namespace userzfs::smb {

// "a/b/c" -> "a/b" and "c".
std::string parentPath(const std::string& path);
std::string baseName(const std::string& path);
// Share-relative UTF-8 path from a client name ('\' separators, optional
// leading '\'). Returns false when a component is invalid.
bool clientPathToVfs(const std::string& name, std::string& path, std::string& stream, bool& streamIsData,
                     uint32_t& status);
// '\'-separated form of a share-relative path.
std::string vfsPathToClient(const std::string& path);

// Attributes of an open (file, directory, stream or pipe).
int openAttr(Open& o, VfsAttr& a);
uint32_t fileAttributes(const VfsAttr& a);

// NT time 0 is replaced by the creation time for clients that dislike zeros.
uint64_t ntOr(uint64_t t, uint64_t fallback);

// Updates FileState paths after a rename of `from` to `to` within a share.
void renameFileStates(Server& srv, Share* share, const std::string& from, const std::string& to);

// Size in bytes of the FILE_FULL_EA_INFORMATION list of a file.
uint32_t eaSizeOf(Vfs& vfs, const std::string& path);

// Is the directory at `path` empty?
bool dirEmpty(Vfs& vfs, const std::string& path);

} // namespace userzfs::smb

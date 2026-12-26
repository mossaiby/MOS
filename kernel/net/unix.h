// Unix domain sockets (AF_UNIX); the socket system calls in socket.cpp dispatch here.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "fs/file.h"
#include <mos/net.h>

namespace net {
bool unix_is(fs::File* f);
int64_t unix_socket(uint64_t type);
int64_t unix_socketpair(uint64_t type, uint64_t usv);
int64_t unix_bind(fs::File* f, uint64_t uaddr, uint64_t len);
int64_t unix_listen(fs::File* f, uint64_t backlog);
int64_t unix_connect(fs::File* f, uint64_t uaddr, uint64_t len);
int64_t unix_accept(fs::File* f, uint64_t uaddr, uint64_t ulen, uint64_t flags);
int64_t unix_sendto(fs::File* f, const uint8_t* data, size_t n, uint64_t flags, uint64_t uaddr, uint64_t alen);
int64_t unix_recvfrom(fs::File* f, uint8_t* out, size_t n, uint64_t flags, uint64_t uaddr, uint64_t ulen);
// sendmsg with SCM_RIGHTS: takes over the references in files[0..nfiles) whatever the outcome.
// cred: credentials from an SCM_CREDENTIALS record (already checked), or null for the caller's.
int64_t unix_sendmsg(fs::File* f, const uint8_t* data, size_t n, uint64_t flags, uint64_t uaddr, uint64_t alen,
                     fs::File** files, int nfiles, const mos_ucred* cred);
// recvmsg: files (room for MOS_SCM_MAX_FD) receives references to the files sent with the data;
// *cred the sender's credentials, *has_cred whether the receiver asked for them (SO_PASSCRED).
int64_t unix_recvmsg(fs::File* f, uint8_t* out, size_t n, uint64_t flags, uint64_t uaddr, uint64_t ulen,
                     fs::File** files, int* nfiles, bool* trunc, mos_ucred* cred, bool* has_cred);
int64_t unix_shutdown(fs::File* f, uint64_t how);
int64_t unix_getname(fs::File* f, bool peer, uint64_t uaddr, uint64_t ulen);
// getsockopt(SOL_SOCKET, name): fills out (16 bytes of room) and *len.
int unix_getsockopt(fs::File* f, int name, void* out, uint32_t* len);
int unix_setsockopt(fs::File* f, int name, int32_t v); // SOL_SOCKET: SO_PASSCRED
} // namespace net

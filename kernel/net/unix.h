// Unix domain sockets (AF_UNIX); the socket system calls in socket.cpp dispatch here.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "fs/file.h"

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
int64_t unix_shutdown(fs::File* f, uint64_t how);
int64_t unix_getname(fs::File* f, bool peer, uint64_t uaddr, uint64_t ulen);
} // namespace net

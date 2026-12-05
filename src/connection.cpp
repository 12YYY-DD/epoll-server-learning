#include "connection.h"

Connection::Connection(int fd_, uint64_t id_)
    : fd(fd_),
      id(id_),
      buffer(),
      writebuffer(),
      writing(false),
      closed(false),
      lastActive(std::chrono::steady_clock::now()) {}

#include "connection.h"

#include <utility>

Connection::Connection(int fd_, uint64_t id_, std::string peerIp_)
    : fd(fd_),
      id(id_),
      peerIp(std::move(peerIp_)),
      buffer(),
      writeQueue(),
      writing(false),
      closed(false),
      stopReading(false),
      lastActive(std::chrono::steady_clock::now()),
      parser() {}

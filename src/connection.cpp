#include "connection.h"

Connection::Connection(int fd_, uint64_t id_)
    : fd(fd_),
      id(id_),
      buffer(),
      writebuffer(),
      writing(false),
      closed(false),
      stopReading(false),
      closeAfterWrite(false),
      lastActive(std::chrono::steady_clock::now()),
      parser(),
      nextRequestSeq(0),
      nextSendSeq(0),
      reorderResponses() {}

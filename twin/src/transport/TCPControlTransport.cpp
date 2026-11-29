#include "TCPControlTransport.hpp"
#include <sys/socket.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <cstring>
#include <iostream>

namespace nexrx {

TCPControlTransport::TCPControlTransport(const TCPControlConfig& cfg)
  : config(cfg) {
}

TCPControlTransport::~TCPControlTransport() {
  cleanup();
}

bool TCPControlTransport::connect() {
  if (config.server) {
    listenFd = socket(AF_INET, SOCK_STREAM, 0);
    if (listenFd < 0) {
      return false;
    }

    int opt = 1;
    setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(config.port);
    addr.sin_addr.s_addr = INADDR_ANY; // Listen on all interfaces

    if (bind(listenFd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
      perror("bind");
      return false;
    }
    if (listen(listenFd, 5) < 0) {
      perror("listen");
      return false;
    }
  } else {
    connFd = socket(AF_INET, SOCK_STREAM, 0);
    if (connFd < 0) {
      return false;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(config.port);
    inet_pton(AF_INET, config.host.c_str(), &addr.sin_addr);

    if (::connect(connFd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
      return false;
    }
  }
  return true;
}

void TCPControlTransport::disconnect() {
  cleanup();
}

void TCPControlTransport::closeConnection() {
  if (connFd >= 0) {
    close(connFd);
    connFd = -1;
  }
  rxAccum.reset();
  rxQueue.clear();
}

bool TCPControlTransport::isConnected() const {
  return connFd >= 0;
}

std::string TCPControlTransport::name() const {
  return "TCP Control";
}

bool TCPControlTransport::acceptClient(std::chrono::milliseconds timeout) {
  if (!config.server || listenFd < 0) {
    return false;
  }

  // Close existing connection if any
  closeConnection();

  struct pollfd pfd = { listenFd, POLLIN, 0 };
  if (poll(&pfd, 1, static_cast<int>(timeout.count())) <= 0) {
    return false;
  }

  sockaddr_in clientAddr{};
  socklen_t clientLen = sizeof(clientAddr);
  connFd = accept(listenFd, (struct sockaddr*)&clientAddr, &clientLen);
  
  if (connFd >= 0) {
    char ip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &clientAddr.sin_addr, ip, sizeof(ip));
    peerAddr = std::string(ip) + ":" + std::to_string(ntohs(clientAddr.sin_port));
    
    // Set keep-alive or timeout to detect half-open connections
    setSocketTimeout(connFd, std::chrono::milliseconds(5000));
    return true;
  }
  return false;
}

Result<std::vector<uint8_t>> TCPControlTransport::sendRequest(
  std::span<const uint8_t> request,
  std::chrono::milliseconds timeout
) {
  uint32_t seq = txSeqId.fetch_add(1u);
  ControlPacketHeader reqHdr{};
  reqHdr.flags = 0u;
  reqHdr.seqId = seq;
  reqHdr.opcode = extractCBOROpcode(request.data(), request.size());
  reqHdr.status = 0;
  reqHdr.payloadLen = static_cast<uint32_t>(request.size());
  reqHdr.finalize(request.data());

  if (!sendFramedPacket(connFd, reqHdr, request)) {
    closeConnection();
    return {{}, TransportError::Closed};
  }
  auto res = receiveMessage(connFd, timeout, nullptr, nullptr, seq);
  if (!res) {
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ETIMEDOUT) {
      return {{}, TransportError::Timeout};
    }
    closeConnection();
    return {{}, TransportError::Closed};
  }
  return {*res, TransportError::None};
}

Result<std::vector<uint8_t>> TCPControlTransport::receiveRequest(std::chrono::milliseconds timeout) {
  auto res = receiveMessage(connFd, timeout, &lastReqSeqId, &lastReqOpcode, 0u);
  if (!res) {
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ETIMEDOUT) {
      return {{}, TransportError::Timeout};
    }
    closeConnection();
    return {{}, TransportError::Closed};
  }
  return {*res, TransportError::None};
}

TransportError TCPControlTransport::sendResponse(std::span<const uint8_t> response) {
  ControlPacketHeader respHdr{};
  respHdr.flags = ControlPacketHeader::FLAG_RESPONSE;
  respHdr.seqId = lastReqSeqId;
  respHdr.opcode = lastReqOpcode;
  respHdr.status = 0;
  respHdr.payloadLen = static_cast<uint32_t>(response.size());
  respHdr.finalize(response.data());

  if (!sendFramedPacket(connFd, respHdr, response)) {
    closeConnection();
    return TransportError::Closed;
  }
  return TransportError::None;
}

bool TCPControlTransport::sendAll(int fd, const uint8_t* data, size_t len) {
  size_t sent = 0;
  while (sent < len) {
    ssize_t n = send(fd, data + sent, len - sent, MSG_NOSIGNAL);
    if (n <= 0) {
      return false;
    }
    sent += static_cast<size_t>(n);
  }
  return true;
}

bool TCPControlTransport::sendFramedPacket(int fd, const ControlPacketHeader& hdr, std::span<const uint8_t> data) {
  if (fd < 0) {
    return false;
  }
  if (!sendAll(fd, reinterpret_cast<const uint8_t*>(&hdr), sizeof(ControlPacketHeader))) {
    return false;
  }
  if (!data.empty()) {
    return sendAll(fd, data.data(), data.size());
  }
  return true;
}

std::optional<std::vector<uint8_t>> TCPControlTransport::receiveMessage(int fd,
                                                                        std::chrono::milliseconds timeout,
                                                                        uint32_t* seqIdOut,
                                                                        uint32_t* opcodeOut,
                                                                        uint32_t expectedSeqId) {
  if (fd < 0) {
    return std::nullopt;
  }

  auto tryPopMatching = [&]() -> std::optional<std::vector<uint8_t>> {
    while (!rxQueue.empty()) {
      auto item = std::move(rxQueue.front());
      rxQueue.pop_front();
      if (expectedSeqId != 0u && item.first.seqId != expectedSeqId) {
        continue;
      }
      if (seqIdOut != nullptr) {
        *seqIdOut = item.first.seqId;
      }
      if (opcodeOut != nullptr) {
        *opcodeOut = item.first.opcode;
      }
      return std::move(item.second);
    }
    return std::nullopt;
  };

  if (auto cached = tryPopMatching()) {
    return cached;
  }

  auto deadline = std::chrono::steady_clock::now() + timeout;
  uint8_t tmp[4096];

  while (true) {
    auto remainingMs = std::chrono::duration_cast<std::chrono::milliseconds>(
      deadline - std::chrono::steady_clock::now());
    if (remainingMs.count() <= 0) {
      errno = EAGAIN;
      return std::nullopt;
    }

    struct pollfd pfd = { fd, POLLIN, 0 };
    int pr = poll(&pfd, 1, static_cast<int>(remainingMs.count()));
    if (pr == 0) {
      errno = EAGAIN;
      return std::nullopt;
    }
    if (pr < 0) {
      if (errno == EINTR) {
        continue;
      }
      return std::nullopt;
    }

    ssize_t r = recv(fd, tmp, sizeof(tmp), 0);
    if (r <= 0) {
      if (r == 0) {
        errno = 0;
      }
      return std::nullopt;
    }

    rxAccum.feed(tmp, static_cast<size_t>(r),
      [&](const ControlPacketHeader& hdr, const uint8_t* payload, size_t payloadLen) {
        std::vector<uint8_t> vec;
        if (payloadLen > 0 && payload != nullptr) {
          vec.assign(payload, payload + payloadLen);
        }
        rxQueue.emplace_back(hdr, std::move(vec));
      });

    if (auto matched = tryPopMatching()) {
      return matched;
    }
  }
}

void TCPControlTransport::cleanup() {
  closeConnection();
  if (listenFd >= 0) {
    close(listenFd);
    listenFd = -1;
  }
}

bool TCPControlTransport::hasClient() const {
  return connFd >= 0;
}

std::string TCPControlTransport::peerAddress() const {
  return peerAddr;
}

std::string TCPControlTransport::peerIP() const {
  size_t pos = peerAddr.find(':');
  return (pos != std::string::npos) ? peerAddr.substr(0, pos) : peerAddr;
}

bool TCPControlTransport::setSocketTimeout(int fd, std::chrono::milliseconds timeout) {
  struct timeval tv;
  tv.tv_sec = static_cast<long>(timeout.count() / 1000);
  tv.tv_usec = static_cast<long>((timeout.count() % 1000) * 1000);
  return setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0 &&
         setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) == 0;
}

} // namespace nexrx

#include "TCPControlClient.hpp"
#include <cstring>
#include <iostream>

namespace nexrx {

using namespace nexrx::net;

TCPControlClient::TCPControlClient(const TCPControlClientConfig& cfg)
  : config(cfg) {
}

TCPControlClient::~TCPControlClient() {
  disconnect();
}

bool TCPControlClient::connect() {
  socket = ::socket(AF_INET, SOCK_STREAM, 0);
  if (socket == SOCKET_INVALID) {
    return false;
  }

  sockaddr_in addr{};
  if (!parseIPv4(config.host, config.port, addr)) {
    socket_close(socket);
    socket = SOCKET_INVALID;
    return false;
  }

  if (::connect(socket, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
    socket_close(socket);
    socket = SOCKET_INVALID;
    return false;
  }

  peerAddr = config.host + ":" + std::to_string(config.port);
  return true;
}

void TCPControlClient::disconnect() {
  cleanup();
}

bool TCPControlClient::isConnected() const {
  return socket != SOCKET_INVALID;
}

std::string TCPControlClient::name() const {
  return "TCP Control Client";
}

Result<std::vector<uint8_t>> TCPControlClient::sendRequest(
  std::span<const uint8_t> request,
  std::chrono::milliseconds timeout
) {
  const uint32_t seq = txSeqId.fetch_add(1u);
  ControlPacketHeader reqHdr{};
  reqHdr.flags = 0u;
  reqHdr.seqId = seq;
  reqHdr.opcode = extractCBOROpcode(request.data(), request.size());
  reqHdr.status = 0;
  reqHdr.payloadLen = static_cast<uint32_t>(request.size());
  reqHdr.finalize(request.data());

  if (!sendFramedPacket(reqHdr, request)) {
    return {{}, TransportError::Closed};
  }
  auto res = receiveMessage(timeout, seq);
  if (!res) {
    return {{}, TransportError::Timeout};
  }
  return {*res, TransportError::None};
}

Result<std::vector<uint8_t>> TCPControlClient::receiveRequest(std::chrono::milliseconds) {
  return {{}, TransportError::Other};
}

TransportError TCPControlClient::sendResponse(std::span<const uint8_t>) {
  return TransportError::Other;
}

bool TCPControlClient::sendAll(const uint8_t* data, size_t len) {
  size_t sent = 0u;
  while (sent < len) {
    int n = ::send(socket, reinterpret_cast<const char*>(data + sent),
                   static_cast<int>(len - sent), MSG_NOSIGNAL);
    if (n <= 0) {
      return false;
    }
    sent += static_cast<size_t>(n);
  }
  return true;
}

bool TCPControlClient::sendFramedPacket(const ControlPacketHeader& hdr, std::span<const uint8_t> data) {
  if (socket == SOCKET_INVALID) {
    return false;
  }
  if (!sendAll(reinterpret_cast<const uint8_t*>(&hdr), sizeof(ControlPacketHeader))) {
    return false;
  }
  if (!data.empty()) {
    return sendAll(data.data(), data.size());
  }
  return true;
}

std::optional<std::vector<uint8_t>> TCPControlClient::receiveMessage(std::chrono::milliseconds timeout,
                                                                     uint32_t expectedSeqId) {
  if (socket == SOCKET_INVALID) {
    return std::nullopt;
  }

  auto tryPopMatching = [&]() -> std::optional<std::vector<uint8_t>> {
    while (!rxQueue.empty()) {
      auto item = std::move(rxQueue.front());
      rxQueue.pop_front();
      if (expectedSeqId != 0u && item.first.seqId != expectedSeqId) {
        continue;
      }
      return std::move(item.second);
    }
    return std::nullopt;
  };

  if (auto cached = tryPopMatching()) {
    return cached;
  }

  const auto deadline = std::chrono::steady_clock::now() + timeout;
  uint8_t tmp[4096];

  while (true) {
    auto remainingMs = std::chrono::duration_cast<std::chrono::milliseconds>(
      deadline - std::chrono::steady_clock::now());
    if (remainingMs.count() <= 0) {
      return std::nullopt;
    }

    pollfd_t pfd{};
    pfd.fd = socket;
    pfd.events = POLLIN;
    int pr = socket_poll(&pfd, 1, static_cast<int>(remainingMs.count()));
    if (pr <= 0) {
      if (pr < 0 && socket_errno() == EINTR) {
        continue;
      }
      return std::nullopt;
    }

    int r = ::recv(socket, reinterpret_cast<char*>(tmp), sizeof(tmp), 0);
    if (r <= 0) {
      return std::nullopt;
    }

    rxAccum.feed(tmp, static_cast<size_t>(r),
      [&](const ControlPacketHeader& hdr, const uint8_t* payload, size_t payloadLen) {
        std::vector<uint8_t> vec;
        if (payloadLen > 0u && payload != nullptr) {
          vec.assign(payload, payload + payloadLen);
        }
        rxQueue.emplace_back(hdr, std::move(vec));
      });

    if (auto matched = tryPopMatching()) {
      return matched;
    }
  }
}

void TCPControlClient::cleanup() {
  if (socket != SOCKET_INVALID) {
    socket_close(socket);
    socket = SOCKET_INVALID;
  }
  rxAccum.reset();
  rxQueue.clear();
}

} // namespace nexrx

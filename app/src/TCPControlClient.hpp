#pragma once

#include "Socket.hpp"
#include "WireProtocol.hpp"
#include "transport/Transport.hpp"

#include <atomic>
#include <chrono>
#include <deque>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace nexrx {

struct TCPControlClientConfig {
  std::string host = "127.0.0.1";
  uint16_t port = 5000;
};

class TCPControlClient : public RpcTransport {
public:
  explicit TCPControlClient(const TCPControlClientConfig& config);
  ~TCPControlClient() override;

  TCPControlClient(const TCPControlClient&) = delete;
  TCPControlClient& operator=(const TCPControlClient&) = delete;

  bool connect() override;
  void disconnect() override;
  bool isConnected() const override;
  std::string name() const override;

  Result<std::vector<uint8_t>> sendRequest(
    std::span<const uint8_t> request,
    std::chrono::milliseconds timeout
  ) override;

  Result<std::vector<uint8_t>> receiveRequest(
    std::chrono::milliseconds timeout
  ) override;
  TransportError sendResponse(std::span<const uint8_t> response) override;

  std::string peerAddress() const { return peerAddr; }

private:
  bool sendFramedPacket(const ControlPacketHeader& hdr, std::span<const uint8_t> data);
  bool sendAll(const uint8_t* data, size_t len);
  std::optional<std::vector<uint8_t>> receiveMessage(std::chrono::milliseconds timeout, uint32_t expectedSeqId);
  void cleanup();

  TCPControlClientConfig config;
  socket_t socket = SOCKET_INVALID;
  std::string peerAddr;
  ControlFrameAccumulator<32768> rxAccum;
  std::deque<std::pair<ControlPacketHeader, std::vector<uint8_t>>> rxQueue;
  std::atomic<uint32_t> txSeqId{1u};
};

} // namespace nexrx

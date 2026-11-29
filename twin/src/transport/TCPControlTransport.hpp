#pragma once

#include "Transport.hpp"
#include "WireProtocol.hpp"
#include <atomic>
#include <deque>
#include <string>
#include <utility>
#include <vector>
#include <optional>

namespace nexrx {

struct TCPControlConfig {
  std::string host = "0.0.0.0";
  uint16_t port = 5000;
  bool server = false;
};

class TCPControlTransport : public RpcTransport {
public:
  explicit TCPControlTransport(const TCPControlConfig& config);
  ~TCPControlTransport() override;

  TCPControlTransport(const TCPControlTransport&) = delete;
  TCPControlTransport& operator=(const TCPControlTransport&) = delete;

  bool connect() override;
  void disconnect() override;
  void closeConnection();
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

  bool acceptClient(std::chrono::milliseconds timeout = std::chrono::milliseconds{1000});
  bool hasClient() const;
  std::string peerAddress() const;
  std::string peerIP() const;

private:
  bool sendFramedPacket(int fd, const ControlPacketHeader& hdr, std::span<const uint8_t> data);
  bool sendAll(int fd, const uint8_t* data, size_t len);
  std::optional<std::vector<uint8_t>> receiveMessage(int fd,
                                                     std::chrono::milliseconds timeout,
                                                     uint32_t* seqIdOut,
                                                     uint32_t* opcodeOut,
                                                     uint32_t expectedSeqId);
  void cleanup();
  bool setSocketTimeout(int fd, std::chrono::milliseconds timeout);

  TCPControlConfig config;
  int listenFd = -1;
  int connFd = -1;
  std::string peerAddr;
  ControlFrameAccumulator<32768> rxAccum;
  std::deque<std::pair<ControlPacketHeader, std::vector<uint8_t>>> rxQueue;
  std::atomic<uint32_t> txSeqId{1};
  uint32_t lastReqSeqId{0};
  uint32_t lastReqOpcode{0};
};

} // namespace nexrx

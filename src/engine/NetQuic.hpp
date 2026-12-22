#pragma once

// QUIC connections of the UDP nodes (NetNodes.hpp): messages in DATAGRAM frames (RFC 9221), the latest values on a
// stream of the same connection. ngtcp2 and OpenSSL on the node's I/O thread, over the node's own UDP socket; no
// libuv handle. Internal: not installed with the headers. Without -DNNATIVE_HTTP3 there is no ngtcp2: available() is
// false and accept() and connect() throw.

#include "NetIo.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace native {
class Timer;
namespace tls {
class Context;
} // namespace tls
} // namespace native

namespace native::engine {
class EngineThread;
} // namespace native::engine

namespace native::engine::netio {

/// One QUIC connection: the publisher's side (server) or the subscriber's (client). On the I/O thread only.
class Quic {
public:
  /// What a connection reports to its node, from within receive() and expire()
  class Events {
  public:
    /// The handshake ended: the peer's certificate is verified
    virtual void onHandshake(Quic &quic) = 0;
    /// The payload of a DATAGRAM frame: valid during the call only, not aligned
    virtual void onDatagram(Quic &quic, std::span<const std::byte> data) = 0;
    /// Data of a stream, in order; fin: its end. Valid during the call only.
    virtual void onStreamData(Quic &quic, int64_t stream, std::span<const std::byte> data, bool fin) = 0;

  protected:
    ~Events() = default;
  };

  /// Built with ngtcp2
  static bool available();
  /// The clock of QUIC: steady, in ns
  static uint64_t now();
  /// The connection ID a packet is for, to find its connection; empty if it is not a QUIC packet of version 1
  static std::string_view destinationOf(std::span<const uint8_t> packet);

  /// The connection of a client whose first packet this is, or null if the packet starts none (an unknown version, a
  /// packet of a connection that ended)
  static std::unique_ptr<Quic> accept(std::shared_ptr<tls::Context> context,
                                      Events &events,
                                      const sockaddr_storage &local,
                                      const sockaddr_storage &remote,
                                      std::span<const uint8_t> packet);
  /// A connection to a publisher, which checks that its certificate is for serverName. flush() sends the first packet.
  static std::unique_ptr<Quic> connect(std::shared_ptr<tls::Context> context,
                                       Events &events,
                                       const sockaddr_storage &local,
                                       const sockaddr_storage &remote,
                                       const std::string &serverName);
  ~Quic();
  Quic(const Quic &) = delete;
  Quic &operator=(const Quic &) = delete;

  /// The packet is for this connection
  bool owns(std::string_view cid) const;
  /// A packet received: false when the connection ended (error() says why)
  bool receive(std::span<const uint8_t> packet, const sockaddr_storage &from);
  /// Sends a DATAGRAM frame in a packet of its own (with the acknowledgements due): 1 sent, 0 the congestion control
  /// waits for acknowledgements (try again later), -1 the connection failed (error()). At most maxDatagram() bytes.
  int sendDatagram(const Socket &socket, std::span<const std::byte> data);
  /// The largest payload of a DATAGRAM frame that fits in a packet
  size_t maxDatagram() const;
  /// A bidirectional stream (the subscriber's request of a recovery), -1 if the publisher allows no more now
  int64_t openStream();
  /// Data to send on a stream, kept until the stream ends; flush() sends it
  void writeStream(int64_t stream, std::string data, bool fin);
  /// Bytes of the stream that flush() didn't send yet
  size_t unsent(int64_t stream) const;
  /// Sends what the connection has to send: handshake, acknowledgements, stream data, losses. False when it failed.
  bool flush(const Socket &socket);
  /// Stream data waits to be sent: flush() even when nothing else happened
  bool streaming() const;
  /// When expire() must run (Quic::now()), UINT64_MAX for never
  uint64_t expiry() const;
  /// The timers of the connection (losses, acknowledgements, idle), then flush(): false when it ended
  bool expire(const Socket &socket);
  /// Tells the peer, if the connection is still open, and ends it
  void close(const Socket &socket);

  bool established() const;
  bool closed() const;
  /// Why it ended
  const std::string &error() const;
  /// The handshake failed: a certificate refused, another protocol
  bool refused() const;
  /// After the handshake: "QUIC TLSv1.3 TLS_AES_128_GCM_SHA256", and the peer's certificate if any
  std::string describe() const;
  /// "rtt 41us, cwnd 13560, 120 packets sent, 3 lost"
  std::string stats() const;
  /// Packets written on this connection
  uint64_t packetsSent() const;
  const sockaddr_storage &remote() const;

  struct State;

private:
  explicit Quic(std::unique_ptr<State> state);
  std::unique_ptr<State> _state;
};

/// The timer of the QUIC connections of a node: one timer of the thread's loop, at the earliest expiry of them all.
/// Busy threads also check due() in their pollers, without waiting for the loop's next round.
class QuicTimer {
public:
  /// On the thread: onExpiry runs the connections' expire(), then set() again
  QuicTimer(EngineThread &thread, std::function<void()> onExpiry);
  ~QuicTimer();
  QuicTimer(const QuicTimer &) = delete;
  QuicTimer &operator=(const QuicTimer &) = delete;
  /// The earliest expiry (Quic::now()), UINT64_MAX for none
  void set(uint64_t expiry);
  bool due(uint64_t now) const { return _expiry <= now; }
  /// In a stop phase, on the thread
  void close();

private:
  EngineThread &_thread;
  std::shared_ptr<Timer> _timer;
  uint64_t _expiry = UINT64_MAX;
  uint64_t _armed = UINT64_MAX; // of the timer
};

} // namespace native::engine::netio

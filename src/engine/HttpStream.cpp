// The HTTP plugin that sends the messages of a Disruptor node to browsers: MsgSubscriber

#include "HttpJson.hpp"
#include "NodeParams.hpp"
#include "native/Timer.hpp"
#include "native/engine/ConflatedDisruptorNode.hpp"
#include "native/engine/DisruptorNode.hpp"
#include "native/engine/HttpServerNode.hpp"
#include "native/http/ServerPlugin.hpp"
#include "native/http/ServerRequest.hpp"
#include "native/http/WebSocket.hpp"
#include "native/log.hpp"

#include <atomic>
#include <charconv>
#include <chrono>
#include <deque>
#include <list>
#include <unordered_set>

namespace native::engine {

namespace {

using httpjson::sendError;
using Clock = std::chrono::steady_clock;

/// What a client asked for: some message names (by index) and symbols, all without them
struct Filter {
  std::vector<bool> names; // empty: all
  std::unordered_set<SymbolId> symbols;
  bool anySymbol = true;

  bool matches(uint32_t name, SymbolId symbol) const {
    return (names.empty() || (name < names.size() && names[name])) && (anySymbol || symbols.contains(symbol));
  }
};

/// A message, as JSON: {"seq": 12, "message": "Quotes", "symbol": "AAPL", "data": {...}}
struct Event {
  uint64_t seq;
  uint32_t name;
  SymbolId symbol;
  std::string json;
};

/// The messages of one poll of the Disruptor, shared by the threads of the server: never changed
struct Batch {
  std::vector<Event> events;
};

enum class Format { Lines, EventStream };

/** Params: disruptor (a Disruptor, ThrottleDisruptor or ConflatedDisruptor node), messages (optional: the names it
 * sends, or regular expressions between slashes; all the names the disruptor carries without), symbols (optional: the
 * symbol type, to give the names of the symbols), poll (5ms: how often the first thread reads the disruptor), history
 * (1000: the messages each thread keeps for clients that come back), heartbeat (15s), maxClientBuffer (bytes waiting
 * for a client before it is disconnected, 1 MiB).
 *
 * GET {path}: a stream of the messages, as long as the client reads it. With `Accept: text/event-stream`, Server-Sent
 * Events (EventSource): `id`, the number of the message, `event`, its name, `data`, its JSON; an EventSource that
 * reconnects sends `Last-Event-ID` and gets the messages it missed. Otherwise a line of JSON per message (fetch() and
 * a ReadableStream). With `Upgrade: websocket` (new WebSocket()), a WebSocket: a text message per line of JSON.
 * Parameters: messages and symbols (lists separated by ','), after (the number of the last message the client has),
 * limit (the stream ends after that many messages; a WebSocket closes with 1000).
 *
 * GET {path}/poll?after=N&timeout=25: long polling, {"seq": last, "events": [...]}, at once if there are messages
 * after N, else when one comes or after timeout seconds (at most 60).
 *
 * The first thread of the server reads the disruptor every `poll`, encodes each message to JSON once, and gives the
 * batch to the other threads. Its subscriber leaves the ring when the server closes, so the publishers never wait for
 * a server that stopped.
 */
class MsgSubscriber : public HttpPlugin {
public:
  MsgSubscriber(HttpServerNode &node, const ConfigValue &entry) : _node(node), _log(node.logger()) {
    if (!entry.has("disruptor")) {
      throw ConfigError(entry.location(), "MsgSubscriber needs disruptor: a Disruptor, ThrottleDisruptor or "
                                          "ConflatedDisruptor node that carries the messages");
    }
    _disruptorName = entry["disruptor"].asString();
    _disruptorLocation = entry["disruptor"].location();
    if (entry.has("messages")) {
      _filter = MessageFilter::fromConfig(entry["messages"]);
    }
    _store = readSymbols(node.engine(), entry);
    _poll = readInterval(entry, "poll", std::chrono::milliseconds(5));
    _heartbeat = readInterval(entry, "heartbeat", std::chrono::seconds(15));
    if (entry.has("history")) {
      _history = size_t(entry["history"].asUnsigned(10'000'000));
    }
    if (entry.has("maxClientBuffer")) {
      _maxClientBuffer = size_t(entry["maxClientBuffer"].asUnsigned());
    }
    for (size_t i = 0; i < node.threads(); ++i) {
      _states.push_back(std::make_unique<ThreadState>());
    }
  }

  void onRegisterMsg(Dispatcher &dispatcher) override {
    if (_filter.empty() || _filter.matches(dispatcher.name())) {
      _registered.push_back(&dispatcher);
      if (_disruptor != nullptr) {
        subscribe(dispatcher);
      }
    }
  }

  void init() override {
    try {
      _subscriber = _node.engine().addDisruptorSubscriber(&_node, _disruptorName);
    } catch (const std::logic_error &error) {
      throw ConfigError(_disruptorLocation, error.what());
    }
    _disruptor = _subscriber.disruptor();
    for (Dispatcher *dispatcher : _registered) {
      subscribe(*dispatcher);
    }
  }

  void setup(http::ServerPlugin &router, size_t thread) override {
    if (thread == 0) {
      checkPublishers();
    }
    ThreadState &state = *_states[thread];
    state.loop = router.getLoop();
    state.resolved.emplace(Promise<void>::Resolve(state.loop));
    state.tick = Timer::Create(state.loop, [this, &state]() { tick(state); });
    state.tick->start(1000, 1000);
    if (thread == 0) {
      _first = &state;
      state.pollTimer = Timer::Create(state.loop, [this]() { poll(); });
      const uint64_t ms =
          std::max<uint64_t>(1, uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(_poll).count()));
      state.pollTimer->start(ms, ms);
    }
    state.ready.store(true, std::memory_order_release); // the first thread gives it batches from now
    router.get("/poll", [this, &state](std::shared_ptr<http::ServerConnection> connection) -> Future<void> {
      return longPoll(state, std::move(connection));
    });
    router.get("/", [this, &state](std::shared_ptr<http::ServerConnection> connection) -> Future<void> {
      return stream(state, std::move(connection));
    });
  }

  void close(size_t thread) override {
    ThreadState &state = *_states[thread];
    state.ready.store(false, std::memory_order_release);
    if (thread == 0) {
      // The publishers stop waiting for this subscriber
      _subscriber.reset();
      if (state.pollTimer) {
        state.pollTimer->close();
        state.pollTimer.reset();
      }
    }
    if (state.tick) {
      state.tick->close();
      state.tick.reset();
    }
    // The server closes the connections next: their onClose ends the clients
    state.history.clear();
    state.historyEvents = 0;
  }

private:
  struct Client {
    explicit Client(std::shared_ptr<Loop> loop) : ended(loop) {}
    std::shared_ptr<http::ServerConnection> connection;
    std::shared_ptr<http::WebSocket> socket; // or a stream of lines
    Filter filter;
    Format format = Format::Lines;
    bool waiting = false;       // long polling: answered once
    Clock::time_point deadline; // of the long polling
    Clock::time_point lastWrite;
    size_t pending = 0;              // bytes written, not yet sent
    uint64_t remaining = UINT64_MAX; // messages until the stream ends (limit)
    bool closed = false;
    Promise<void> ended; // the handler's Future
  };

  /// Of each thread, only used by it, except ready and loop
  struct ThreadState {
    std::atomic<bool> ready{false};
    std::shared_ptr<Loop> loop;
    std::optional<Future<void>> resolved;
    std::shared_ptr<Timer> tick;      // heartbeats, long polls that time out
    std::shared_ptr<Timer> pollTimer; // the first thread
    std::deque<std::shared_ptr<const Batch>> history;
    size_t historyEvents = 0;
    uint64_t lastSeq = 0;
    std::list<std::shared_ptr<Client>> clients;
    std::vector<std::string_view> messages; // of a write to a WebSocket
  };

  /// A name the disruptor carries, given to the handler
  struct Name {
    MsgSubscriber *self;
    uint32_t index;
    const MsgInfo *info;
    std::string name;
  };

  /// The first thread reads the ring: if it publishes into a ring that can be full, it would wait for itself
  void checkPublishers() const {
    if (dynamic_cast<const ConflatedDisruptorNode *>(_disruptor) != nullptr) {
      return; // never full
    }
    for (const Name &name : _names) {
      const Dispatcher *dispatcher = _node.engine().findDispatcher(name.name);
      for (const Dispatcher::Endpoint &publisher : dispatcher->publishers()) {
        if (publisher.node == &_node) {
          throw ConfigError(_disruptorLocation, "the node publishes " + name.name + " into " + _disruptor->label() +
                                                    ", which its MsgSubscriber reads: a full ring would wait for the "
                                                    "thread that reads it. Use a ConflatedDisruptor node");
        }
      }
    }
  }

  void subscribe(Dispatcher &dispatcher) {
    if (!_disruptor->filter().matches(dispatcher.name())) {
      return; // the disruptor doesn't carry it
    }
    for (const Name &name : _names) {
      if (name.name == dispatcher.name()) {
        return;
      }
    }
    Name &name = _names.emplace_back(Name{this, uint32_t(_names.size()), &dispatcher.info(), dispatcher.name()});
    _subscriber.subscribe(dispatcher.name(), dispatcher.info(), &MsgSubscriber::onMessage, &name);
  }

  /// On the first thread, from poll()
  static void onMessage(void *context, SymbolId symbol, const void *msg) {
    const Name &name = *static_cast<const Name *>(context);
    MsgSubscriber &self = *name.self;
    Event event{++self._seq, name.index, symbol, "{\"seq\":"};
    event.json += std::to_string(event.seq);
    event.json += ",\"message\":";
    httpjson::appendString(event.json, name.name);
    if (symbol != UndefinedSymbol) {
      event.json += ",\"symbol\":";
      if (self._store != nullptr) {
        httpjson::appendString(event.json, symbolText(*self._store, symbol));
      } else {
        event.json += std::to_string(symbol);
      }
    }
    event.json += ",\"data\":";
    event.json += toJson(*name.info, msg);
    event.json += '}';
    if (!self._batch) {
      self._batch = std::make_shared<Batch>();
    }
    self._batch->events.push_back(std::move(event));
  }

  /// On the first thread: takes what the disruptor has, and gives it to every thread
  void poll() {
    if (!_subscriber.disruptor()) {
      return;
    }
    for (int round = 0; round < 16 && _subscriber.poll() > 0; ++round) {
    }
    if (!_batch) {
      return;
    }
    std::shared_ptr<const Batch> batch = std::move(_batch);
    _batch.reset();
    for (const std::unique_ptr<ThreadState> &state : _states) {
      if (!state->ready.load(std::memory_order_acquire)) {
        continue;
      }
      if (state.get() == _first) {
        deliver(*state, batch);
      } else {
        ThreadState *target = state.get();
        target->loop->post([this, target, batch]() {
          if (target->ready.load(std::memory_order_relaxed)) {
            deliver(*target, batch);
          }
        });
      }
    }
  }

  void deliver(ThreadState &state, const std::shared_ptr<const Batch> &batch) {
    state.history.push_back(batch);
    state.historyEvents += batch->events.size();
    state.lastSeq = batch->events.back().seq;
    while (state.history.size() > 1 && state.historyEvents - state.history.front()->events.size() >= _history) {
      state.historyEvents -= state.history.front()->events.size();
      state.history.pop_front();
    }
    for (auto it = state.clients.begin(); it != state.clients.end();) {
      const std::shared_ptr<Client> client = *it;
      ++it; // send() may remove the client
      if (client->waiting) {
        std::string events;
        appendEvents(events, *client, *batch, 0);
        if (!events.empty()) {
          answerPoll(state, client, std::move(events), false);
        }
      } else {
        std::string text;
        appendEvents(text, *client, *batch, 0);
        if (!text.empty()) {
          send(state, client, std::move(text));
        }
      }
    }
  }

  /// The events of a batch after seq that the client wants, in its format (long polling: JSON separated by ',')
  void appendEvents(std::string &out, Client &client, const Batch &batch, uint64_t after) const {
    for (const Event &event : batch.events) {
      if (event.seq <= after || !client.filter.matches(event.name, event.symbol)) {
        continue;
      }
      if (client.remaining == 0) {
        return;
      }
      --client.remaining;
      if (client.waiting) {
        out += out.empty() ? "" : ",";
        out += event.json;
      } else if (client.format == Format::Lines) {
        out += event.json;
        out += '\n';
      } else {
        out += "id: " + std::to_string(event.seq) + "\nevent: " + _names[event.name].name + "\ndata: ";
        out += event.json;
        out += "\n\n";
      }
    }
  }

  /// The events kept after seq; false if some were dropped from the history (or the server started again)
  bool appendHistory(const ThreadState &state, std::string &out, Client &client, uint64_t after) const {
    for (const std::shared_ptr<const Batch> &batch : state.history) {
      if (batch->events.back().seq > after) {
        appendEvents(out, client, *batch, after);
      }
    }
    const uint64_t first = state.history.empty() ? state.lastSeq + 1 : state.history.front()->events.front().seq;
    return after <= state.lastSeq && after + 1 >= first;
  }

  void send(ThreadState &state, const std::shared_ptr<Client> &client, std::string text) {
    if (client->closed) {
      return;
    }
    if (client->socket) {
      sendMessages(state, client, text);
      return;
    }
    if (client->pending + text.size() > _maxClientBuffer) {
      NN_LOG_INFO(_log, "a client of the stream is {} bytes behind: disconnected", client->pending);
      client->connection->close(); // before its handler ends, which would end the response
      end(state, client);
      return;
    }
    client->pending += text.size();
    client->lastWrite = Clock::now();
    const size_t size = text.size();
    client->connection->getResponse().write(text).then([client, size]() { client->pending -= size; });
    if (client->remaining == 0) {
      end(state, client); // its handler ends the response
    }
  }

  /// The lines of JSON as the messages of a WebSocket, in one write
  void sendMessages(ThreadState &state, const std::shared_ptr<Client> &client, std::string_view text) {
    http::WebSocket &socket = *client->socket;
    if (socket.bufferedAmount() + text.size() > _maxClientBuffer) {
      NN_LOG_INFO(_log, "a WebSocket client of the stream is {} bytes behind: closed", socket.bufferedAmount());
      socket.close(http::WebSocket::PolicyViolation, "too slow");
      end(state, client);
      return;
    }
    std::vector<std::string_view> &messages = state.messages;
    messages.clear();
    while (!text.empty()) {
      const size_t line = text.find('\n');
      messages.push_back(text.substr(0, line));
      text.remove_prefix(std::min(line + 1, text.size()));
    }
    client->lastWrite = Clock::now();
    socket.send(messages);
    if (client->remaining == 0) {
      socket.close(http::WebSocket::Normal, "limit");
      end(state, client);
    }
  }

  void end(ThreadState &state, const std::shared_ptr<Client> &client) {
    if (client->closed) {
      return;
    }
    client->closed = true;
    state.clients.remove(client);
    client->ended.resolve();
  }

  /// Parses messages, symbols and after of the request
  bool readRequest(http::ServerConnection &connection, Client &client, uint64_t &after) const {
    const std::string query = connection.getRequest().url().query();
    std::string value;
    if (httpjson::queryValue(query, "messages", value)) {
      client.filter.names.assign(_names.size(), false);
      for (const std::string &part : split(value)) {
        bool known = false;
        for (const Name &name : _names) {
          if (name.name == part) {
            client.filter.names[name.index] = true;
            known = true;
          }
        }
        if (!known) {
          sendError(connection, 404, "no message " + part + " here");
          return false;
        }
      }
    }
    if (httpjson::queryValue(query, "limit", value)) {
      const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), client.remaining);
      if (error != std::errc() || end != value.data() + value.size() || client.remaining == 0) {
        sendError(connection, 400, "limit is a number of messages: " + value);
        return false;
      }
    }
    if (httpjson::queryValue(query, "symbols", value)) {
      if (_store == nullptr) {
        sendError(connection, 400, "symbols needs the plugin's symbols");
        return false;
      }
      client.filter.anySymbol = false;
      for (const std::string &part : split(value)) {
        const SymbolId symbol = findSymbolText(*_store, part);
        if (symbol == UndefinedSymbol) {
          sendError(connection, 404, "unknown symbol " + part);
          return false;
        }
        client.filter.symbols.insert(symbol);
      }
    }
    after = UINT64_MAX; // from now
    std::string text = connection.getRequest().getHeader("Last-Event-ID");
    if (httpjson::queryValue(query, "after", value)) {
      text = value;
    }
    if (!text.empty()) {
      const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), after);
      if (error != std::errc() || end != text.data() + text.size()) {
        sendError(connection, 400, "after is the number of a message: " + text);
        return false;
      }
    }
    return true;
  }

  static std::vector<std::string> split(const std::string &text) {
    std::vector<std::string> parts;
    size_t start = 0;
    while (start <= text.size()) {
      const size_t end = std::min(text.find(',', start), text.size());
      if (end > start) {
        parts.push_back(text.substr(start, end - start));
      }
      start = end + 1;
    }
    return parts;
  }

  Future<void> stream(ThreadState &state, std::shared_ptr<http::ServerConnection> connection) {
    auto client = std::make_shared<Client>(state.loop);
    client->connection = connection;
    uint64_t after = 0;
    if (!readRequest(*connection, *client, after)) {
      return *state.resolved;
    }
    if (http::WebSocket::IsRequest(connection->getRequest())) {
      http::WebSocketOptions options;
      options.maxMessageSize = 4096; // the client has nothing to say: its messages are ignored
      client->socket = http::WebSocket::Accept(connection, options);
      if (!client->socket) {
        return *state.resolved; // answered 400 or 426
      }
    } else {
      client->format = connection->getRequest().getHeader("Accept").find("text/event-stream") != std::string::npos
                           ? Format::EventStream
                           : Format::Lines;
      connection->setResponseTimeout(0);
      http::ServerResponse &response = connection->getResponse();
      response.setHeader("Content-Type",
                         client->format == Format::EventStream ? "text/event-stream" : "application/x-ndjson");
      response.setHeader("Cache-Control", "no-store");
      response.setHeader("X-Accel-Buffering", "no"); // nginx: don't buffer it
    }
    // The first part: the current number, then what the client missed
    std::string first = heartbeatText(*client, state.lastSeq);
    if (after != UINT64_MAX) {
      std::string missed;
      if (!appendHistory(state, missed, *client, after)) {
        first += client->format == Format::Lines ? "{\"lost\":true}\n" : "event: lost\ndata: {}\n\n";
      }
      first += missed;
    }
    state.clients.push_back(client);
    std::weak_ptr<Client> weak = client;
    const auto onClose = [this, &state, weak]() {
      if (const std::shared_ptr<Client> closed = weak.lock()) {
        end(state, closed);
      }
    };
    if (client->socket) {
      client->socket->onClose([onClose](uint16_t, std::string_view) { onClose(); });
    } else {
      connection->onClose(onClose);
    }
    send(state, client, std::move(first));
    // A WebSocket ends with its closing handshake
    return client->socket ? client->socket->closed() : client->ended.getFuture();
  }

  std::string heartbeatText(const Client &client, uint64_t seq) const {
    return client.format == Format::Lines ? "{\"seq\":" + std::to_string(seq) + "}\n"
                                          : ": " + std::to_string(seq) + "\n\n";
  }

  Future<void> longPoll(ThreadState &state, std::shared_ptr<http::ServerConnection> connection) {
    auto client = std::make_shared<Client>(state.loop);
    client->connection = connection;
    client->waiting = true;
    uint64_t after = 0;
    if (!readRequest(*connection, *client, after)) {
      return *state.resolved;
    }
    uint64_t timeout = 25;
    std::string value;
    if (httpjson::queryValue(connection->getRequest().url().query(), "timeout", value)) {
      const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), timeout);
      if (error != std::errc() || end != value.data() + value.size() || timeout > 60) {
        sendError(*connection, 400, "timeout is seconds, at most 60: " + value);
        return *state.resolved;
      }
    }
    if (after != UINT64_MAX) {
      std::string events;
      const bool complete = appendHistory(state, events, *client, after);
      if (!events.empty() || !complete || timeout == 0) {
        answerPoll(state, client, std::move(events), !complete);
        return *state.resolved;
      }
    } else if (timeout == 0) {
      answerPoll(state, client, {}, false);
      return *state.resolved;
    }
    connection->setResponseTimeout(timeout + 5);
    client->deadline = Clock::now() + std::chrono::seconds(timeout);
    state.clients.push_back(client);
    std::weak_ptr<Client> weak = client;
    connection->onClose([this, &state, weak]() {
      if (const std::shared_ptr<Client> closed = weak.lock()) {
        end(state, closed);
      }
    });
    return client->ended.getFuture();
  }

  void answerPoll(ThreadState &state, const std::shared_ptr<Client> &client, std::string events, bool lost) {
    std::string body = "{\"seq\":" + std::to_string(state.lastSeq) + (lost ? ",\"lost\":true" : "") + ",\"events\":[" +
                       events + "]}\n";
    httpjson::send(*client->connection, 200, std::move(body)); // before its handler ends
    end(state, client);
  }

  /// Every second on each thread
  void tick(ThreadState &state) {
    const Clock::time_point now = Clock::now();
    for (auto it = state.clients.begin(); it != state.clients.end();) {
      const std::shared_ptr<Client> client = *it;
      ++it;
      if (client->waiting) {
        if (now >= client->deadline) {
          answerPoll(state, client, {}, false);
        }
      } else if (now - client->lastWrite >= _heartbeat) {
        // Keeps proxies from closing it, and finds the clients that are gone
        send(state, client, heartbeatText(*client, state.lastSeq));
      }
    }
  }

  HttpServerNode &_node;
  log::Logger *_log;
  std::string _disruptorName;
  std::string _disruptorLocation;
  MessageFilter _filter;
  SymbolStore *_store = nullptr;
  util::NanoDuration _poll;
  util::NanoDuration _heartbeat;
  size_t _history = 1000;
  size_t _maxClientBuffer = 1 << 20;
  std::vector<Dispatcher *> _registered; // matching names, until init()
  DisruptorNode *_disruptor = nullptr;
  DisruptorSubscriber _subscriber; // polled by the first thread
  std::deque<Name> _names;         // stable: the subscriber keeps pointers
  // The first thread
  uint64_t _seq = 0;
  std::shared_ptr<Batch> _batch;
  ThreadState *_first = nullptr;
  std::vector<std::unique_ptr<ThreadState>> _states; // by thread
};

} // namespace

std::unique_ptr<HttpPlugin> createMsgSubscriber(HttpServerNode &node, const ConfigValue &entry) {
  return std::make_unique<MsgSubscriber>(node, entry);
}

} // namespace native::engine

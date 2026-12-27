// The HTTP plugins of the engine's messages: MsgPublisher (JSON to messages) and Lvc (the latest messages as JSON)

#include "HttpJson.hpp"
#include "NodeParams.hpp"
#include "native/engine/HttpServerNode.hpp"
#include "native/engine/LvcNode.hpp"
#include "native/http/ServerPlugin.hpp"
#include "native/http/ServerRequest.hpp"
#include "native/http/WebSocket.hpp"

#include <functional>
#include <map>
#include <optional>
#include <unordered_map>

namespace native::engine {

namespace {

using httpjson::sendError;

/// A value of the path of the request, decoded: nullptr without it
const std::string *pathValue(http::ServerConnection &connection, std::string_view name, std::string &decoded) {
  const UriTemplateValue *value = connection.getRequest().getUriTemplateValues().find(name);
  if (value == nullptr) {
    return nullptr;
  }
  decoded = http::decodeUrl(value->getString(), false);
  return &decoded;
}

/** Params: messages (the names it publishes and their types, as for a TcpSubscriber: {Orders: trading.Order, Book:
 * {type: md.Book, capacities: [64, 256]}}), symbols (optional: the symbol type of the paths).
 *
 * POST {path}/{message}, or {path}/{message}/{symbol} with symbols: the body is the JSON of a message (its fields;
 * those missing are 0), or an array of them, all published. 200 {"published": n}; 400 for a body that isn't one;
 * 404 for a message name it doesn't publish, or an unknown symbol (it never adds one).
 *
 * GET {path} with `Upgrade: websocket`: a WebSocket whose text messages are {"message": "Orders", "symbol": "AAPL",
 * "data": {...} or [...], "id": ...}, each answered in order with {"id": ..., "published": n} or {"id": ..., "error":
 * "...", "status": 404}; id is optional and given back as it came.
 *
 * The messages are published on the first thread of the server: the other threads pass it their requests. That
 * thread is the node's (thread in the config), so the nodes of other threads subscribe through a Disruptor node.
 */
class MsgPublisherPlugin : public HttpPlugin {
public:
  MsgPublisherPlugin(HttpServerNode &node, const ConfigValue &entry) : _tables(&node.engine().symbolTables()) {
    if (node.thread().empty()) {
      throw ConfigError(entry.location(), "MsgPublisher publishes on the server's own thread: give the node a thread "
                                          "(thread: web); nodes of other threads subscribe through a Disruptor node");
    }
    if (!entry.has("messages")) {
      throw ConfigError(entry.location(), "MsgPublisher needs messages: the names it publishes and their types");
    }
    _store = readSymbols(node.engine(), entry);
    for (MessageType &type : readMessageTypes(node.engine(), entry["messages"])) {
      auto name = std::make_unique<Name>();
      name->info = type.info;
      // Without symbols, its messages are about no symbol: they fit any table
      name->publisher = node.engine().registerMsg(node, type.name, *type.info,
                                                  _store != nullptr ? MsgSymbols::ofOrNone(*_store) : MsgSymbols::any(),
                                                  type.capacities);
      name->buffer = std::make_unique<RecordBuffer>(*type.info, type.capacities.data());
      _names.emplace(type.name, std::move(name));
    }
  }

  void setup(http::ServerPlugin &router, size_t thread) override {
    std::shared_ptr<Loop> loop = router.getLoop();
    if (thread == 0) {
      _publishing = loop; // before the other threads are set up
    }
    auto state = std::make_shared<ThreadState>(loop, thread);
    const auto handler = [this, state](std::shared_ptr<http::ServerConnection> connection) -> Future<void> {
      std::string message;
      std::string symbol;
      pathValue(*connection, "message", message);
      const bool withSymbol = pathValue(*connection, "symbol", symbol) != nullptr;
      if (state->thread == 0) {
        answer(*connection, publish(message, withSymbol ? &symbol : nullptr, connection->getRequest().getBody()));
        return state->resolved;
      }
      Promise<void> answered(state->loop);
      run(state, std::move(message), withSymbol ? std::optional<std::string>(std::move(symbol)) : std::nullopt,
          connection->getRequest().getBody(), [connection, answered](const Result &result) mutable {
            answer(*connection, result);
            answered.resolve();
          });
      return answered.getFuture();
    };
    router.post("/:message", handler);
    if (_store != nullptr) {
      router.post("/:message/:symbol", handler);
    }
    router.get("/", [this, state](std::shared_ptr<http::ServerConnection> connection) -> Future<void> {
      if (!http::WebSocket::IsRequest(connection->getRequest())) {
        sendError(*connection, 404, "POST a message to its name, or open a WebSocket here");
        return state->resolved;
      }
      std::shared_ptr<http::WebSocket> socket = http::WebSocket::Accept(connection);
      if (!socket) {
        return state->resolved; // answered 400 or 426
      }
      auto answers = std::make_shared<Answers>();
      answers->socket = socket;
      socket->onMessage([this, state, answers](std::string_view text, bool) { onSocketMessage(state, answers, text); });
      return socket->closed();
    });
  }

private:
  struct Name {
    const MsgInfo *info;
    Publisher publisher;
    std::unique_ptr<RecordBuffer> buffer; // used by the first thread only
  };
  struct Result {
    int status = 200;
    std::string body;
    size_t published = 0;
  };
  using Done = std::function<void(const Result &)>;
  /// Of each thread
  struct ThreadState {
    ThreadState(std::shared_ptr<Loop> iLoop, size_t iThread)
        : loop(iLoop), thread(iThread), resolved(Promise<void>::Resolve(iLoop)) {}
    std::shared_ptr<Loop> loop;
    size_t thread;
    Future<void> resolved;
    uint64_t next = 0;
    std::unordered_map<uint64_t, Done> pending; // requests the first thread publishes
  };

  /// Publishes on the first thread, then calls done on this one. The requests of a thread are published in order.
  void run(const std::shared_ptr<ThreadState> &state,
           std::string message,
           std::optional<std::string> symbol,
           std::string body,
           Done done) {
    if (state->thread == 0) {
      done(publish(message, symbol ? &*symbol : nullptr, body));
      return;
    }
    // The first thread answers with the request's number: the state of this thread is only touched here
    const uint64_t id = state->next++;
    state->pending.emplace(id, std::move(done));
    std::weak_ptr<ThreadState> weak = state;
    _publishing->post([this, weak, loop = state->loop, id, message = std::move(message), symbol = std::move(symbol),
                       body = std::move(body)]() {
      Result result = publish(message, symbol ? &*symbol : nullptr, body);
      loop->post([weak, id, result = std::move(result)]() {
        const std::shared_ptr<ThreadState> owner = weak.lock();
        if (owner == nullptr) {
          return;
        }
        const auto found = owner->pending.find(id);
        if (found != owner->pending.end()) {
          Done done = std::move(found->second);
          owner->pending.erase(found);
          done(result);
        }
      });
    });
  }

  /// The answers of a WebSocket, sent in the order of its messages: errors are known at once, publishing may take
  /// a trip to the first thread
  struct Answers {
    std::weak_ptr<http::WebSocket> socket;
    uint64_t next = 0; // the number of the next message
    uint64_t sent = 0; // of the next answer to send
    std::map<uint64_t, std::string> ready;

    void answer(uint64_t number, std::string text) {
      const std::shared_ptr<http::WebSocket> open = socket.lock();
      if (number == sent) { // nothing waits before it
        ++sent;
        if (open) {
          open->send(text);
        }
      } else {
        ready.emplace(number, std::move(text));
      }
      for (auto first = ready.begin(); first != ready.end() && first->first == sent; first = ready.begin()) {
        if (open) {
          open->send(first->second);
        }
        ready.erase(first);
        ++sent;
      }
    }
  };

  /// A message of a WebSocket: {"message": ..., "symbol": ..., "data": ..., "id": ...}
  void onSocketMessage(const std::shared_ptr<ThreadState> &state,
                       const std::shared_ptr<Answers> &answers,
                       std::string_view text) {
    std::string id; // its JSON, as it came
    const auto reply = [answers, number = answers->next++](const std::string &id, const Result &result) {
      std::string answer = "{";
      if (!id.empty()) {
        answer += "\"id\":" + id + ",";
      }
      if (result.status == 200) {
        answer += "\"published\":" + std::to_string(result.published) + "}";
      } else {
        answer += "\"error\":";
        httpjson::appendString(answer, result.body);
        answer += ",\"status\":" + std::to_string(result.status) + "}";
      }
      answers->answer(number, std::move(answer));
    };
    rapidjson::Document document;
    document.Parse(text.data(), text.size());
    if (document.HasParseError() || !document.IsObject()) {
      reply(id, {400, "a message is a JSON object: {\"message\": ..., \"data\": ...}"});
      return;
    }
    const auto field = [&document](const char *name) -> const rapidjson::Value * {
      const auto found = document.FindMember(name);
      return found == document.MemberEnd() ? nullptr : &found->value;
    };
    if (const rapidjson::Value *value = field("id")) {
      id = httpjson::toText(*value);
    }
    const rapidjson::Value *message = field("message");
    const rapidjson::Value *symbol = field("symbol");
    const rapidjson::Value *data = field("data");
    if (message == nullptr || !message->IsString() || data == nullptr) {
      reply(id, {400, "a message needs message (its name) and data"});
      return;
    }
    if (symbol != nullptr && (!symbol->IsString() || _store == nullptr)) {
      reply(id, {400, _store == nullptr ? "no symbols here" : "symbol is the text of a symbol"});
      return;
    }
    run(state, std::string(message->GetString(), message->GetStringLength()),
        symbol != nullptr ? std::optional<std::string>(std::in_place, symbol->GetString(), symbol->GetStringLength())
                          : std::nullopt,
        httpjson::toText(*data), [reply, id](const Result &result) { reply(id, result); });
  }

  static void answer(http::ServerConnection &connection, const Result &result) {
    if (result.status == 200) {
      httpjson::send(connection, 200, result.body);
    } else {
      sendError(connection, result.status, result.body);
    }
  }

  /// On the first thread
  Result publish(const std::string &message, const std::string *symbolText, const std::string &body) {
    const auto found = _names.find(message);
    if (found == _names.end()) {
      return {404, "no message " + message + " here"};
    }
    Name &name = *found->second;
    SymbolId symbol = UndefinedSymbol;
    if (symbolText != nullptr) {
      symbol = findSymbolText(*_store, *symbolText);
      if (symbol == UndefinedSymbol) {
        return {404, "unknown symbol " + *symbolText};
      }
    }
    // Each message is checked before any is published
    std::vector<std::string> messages;
    bool isArray = false;
    if (!httpjson::jsonItems(body, messages, isArray)) {
      return {400, "the body is the JSON of a message, or an array of them"};
    }
    for (size_t i = 0; i < messages.size(); ++i) {
      try {
        name.buffer->clear(*name.info);
        fromJson(*name.info, messages[i], name.buffer->data(), _tables);
      } catch (const std::invalid_argument &error) {
        return {400, (messages.size() > 1 ? "[" + std::to_string(i) + "] " : std::string()) + error.what()};
      }
    }
    for (size_t i = 0; i < messages.size(); ++i) {
      if (messages.size() > 1) { // one is in the buffer already
        name.buffer->clear(*name.info);
        fromJson(*name.info, messages[i], name.buffer->data(), _tables);
      }
      const PublishResult result = name.publisher.publish(symbol, name.buffer->data());
      if (result != PublishResult::Ok) {
        return {result == PublishResult::Invalid ? 400 : 500,
                "message " + std::to_string(i) + ": " +
                    (result == PublishResult::Invalid ? "an array is larger than its capacity" : "not published")};
      }
    }
    return {200, "{\"published\":" + std::to_string(messages.size()) + "}\n", messages.size()};
  }

  std::map<std::string, std::unique_ptr<Name>, std::less<>> _names;
  SymbolStore *_store = nullptr;
  const SymbolTables *_tables;       // for the symbol ID fields of the messages
  std::shared_ptr<Loop> _publishing; // the loop of the first thread
};

/** Params: messages (names, each kept by an LVC node), symbols (the symbol type of the LVC nodes).
 *
 * GET {path}/{message}/{symbol}: {"symbol": "AAPL", "version": 12, "message": {...}}, the latest message of the
 * symbol, 404 if none. GET {path}/{message}: an array of them, of every symbol with a message.
 */
class Lvc : public HttpPlugin {
public:
  Lvc(HttpServerNode &node, const ConfigValue &entry) : _node(node) {
    if (!entry.has("messages") || entry["messages"].kind() != ConfigValue::Kind::List ||
        entry["messages"].size() == 0) {
      throw ConfigError(entry.location(), "Lvc needs messages: a list of the names that LVC nodes keep");
    }
    if (!entry.has("symbols")) {
      throw ConfigError(entry.location(), "Lvc needs symbols: the symbol type of the LVC nodes");
    }
    _store = readSymbols(node.engine(), entry);
    _messages = entry["messages"];
  }

  void init() override {
    for (size_t i = 0; i < _messages.size(); ++i) {
      const std::string &name = _messages[i].asString();
      try {
        _readers.emplace(name, Reader{_node.engine().addLvcSubscriber(&_node, name, MsgSymbols::of(*_store)), nullptr});
      } catch (const std::logic_error &error) {
        throw ConfigError(_messages[i].location(), error.what());
      }
    }
  }

  void setup(http::ServerPlugin &router, size_t thread) override {
    size_t size = 8;
    for (auto &[name, reader] : _readers) {
      if (thread == 0) { // the threads are set up one after the other, before the server listens
        reader.info = &_node.engine().findDispatcher(name)->info();
      }
      size = std::max<size_t>(size, reader.subscriber.valueSize());
    }
    // One buffer for each thread, aligned to 8
    auto buffer = std::make_shared<std::vector<uint64_t>>((size + 7) / 8);
    router.getSync("/:message/:symbol", [this, buffer](std::shared_ptr<http::ServerConnection> connection) {
      std::string message;
      std::string symbolText;
      pathValue(*connection, "message", message);
      pathValue(*connection, "symbol", symbolText);
      const Reader *reader = find(*connection, message);
      if (reader == nullptr) {
        return;
      }
      const SymbolId symbol = findSymbolText(*_store, symbolText);
      std::string body;
      if (symbol == UndefinedSymbol || !append(body, *reader, symbol, *buffer)) {
        sendError(*connection, 404, "no message " + message + " of " + symbolText);
        return;
      }
      httpjson::send(*connection, 200, body + "\n");
    });
    router.getSync("/:message", [this, buffer](std::shared_ptr<http::ServerConnection> connection) {
      std::string message;
      pathValue(*connection, "message", message);
      const Reader *reader = find(*connection, message);
      if (reader == nullptr) {
        return;
      }
      std::string body = "[";
      const uint64_t symbols = _store->size();
      for (SymbolId symbol = 0; symbol < symbols; ++symbol) {
        const size_t before = body.size();
        if (body.size() > 1) {
          body += ',';
        }
        if (!append(body, *reader, symbol, *buffer)) {
          body.resize(before);
        }
      }
      httpjson::send(*connection, 200, body + "]\n");
    });
  }

private:
  struct Reader {
    LvcSubscriber subscriber; // read by every thread: read() writes nothing
    const MsgInfo *info;      // of the message name, from the start
  };

  const Reader *find(http::ServerConnection &connection, const std::string &message) const {
    const auto found = _readers.find(message);
    if (found == _readers.end()) {
      sendError(connection, 404, "no message " + message + " here");
      return nullptr;
    }
    return &found->second;
  }

  /// {"symbol": ..., "version": ..., "message": ...}, false if the symbol has no message
  bool append(std::string &out, const Reader &reader, SymbolId symbol, std::vector<uint64_t> &buffer) const {
    const uint64_t version = reader.subscriber.read(symbol, buffer.data(), uint32_t(buffer.size() * 8));
    if (version == 0) {
      return false;
    }
    out += "{\"symbol\":";
    httpjson::appendString(out, symbolText(*_store, symbol));
    out += ",\"version\":" + std::to_string(version) + ",\"message\":";
    out += toJson(*reader.info, buffer.data(), &_node.engine().symbolTables());
    out += '}';
    return true;
  }

  HttpServerNode &_node;
  SymbolStore *_store = nullptr;
  ConfigValue _messages;
  std::map<std::string, Reader, std::less<>> _readers;
};

} // namespace

std::unique_ptr<HttpPlugin> createMsgPublisher(HttpServerNode &node, const ConfigValue &entry) {
  return std::make_unique<MsgPublisherPlugin>(node, entry);
}

std::unique_ptr<HttpPlugin> createLvc(HttpServerNode &node, const ConfigValue &entry) {
  return std::make_unique<Lvc>(node, entry);
}

} // namespace native::engine

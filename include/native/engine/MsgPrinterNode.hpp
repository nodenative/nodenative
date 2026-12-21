#pragma once

#include "MessageFilter.hpp"
#include "Node.hpp"

#include <atomic>
#include <deque>
#include <string>
#include <vector>

namespace native::engine {

/// Logs each message of the names that match `messages` on one line, in the text form of its type (NN_FIELDS):
///
///   - type: MsgPrinter
///     name: printQuotes
///     params:
///       messages: [Quotes, "/Book.*/"]   # message names, or regular expressions between slashes
///       format: pretty                   # optional: pretty (default) or json
///       symbols: main                    # optional: the symbol table of the messages, to log symbols by name
///
///   INFO  printQuotes  Quotes AAPL: md.Quote{time: 2026-12-21T09:30:00.000001Z, price: 1875}
///
/// A message is printed on the thread that publishes it, which pays for the text and an allocation: a node for
/// debugging and watching, not for a hot path. The log level of the node's logger turns it off. The start fails if
/// no message name with a publisher matches.
class MsgPrinterNode : public NodeBase {
public:
  MsgPrinterNode(Engine &engine, const NodeConfig &config);

  void onRegisterMsg(Dispatcher &dispatcher) override;
  void preStartReceive() override;

  /// The message names it prints, in the order they got a publisher
  std::vector<std::string> messages() const;
  /// Messages logged
  uint64_t printed() const { return _printed.load(std::memory_order_relaxed); }
  /// The text of a message as it is logged, without the logger's prefix: "Quotes AAPL: md.Quote{...}"
  std::string format(const Dispatcher &dispatcher, SymbolId symbol, const void *msg) const;

private:
  struct Printed {
    MsgPrinterNode *node;
    const Dispatcher *dispatcher;
  };
  static void print(void *context, SymbolId symbol, const void *msg);
  std::string symbolText(SymbolId symbol) const;

  MessageFilter _filter;
  bool _json = false;
  SymbolStore *_store = nullptr;
  bool _mainName = false;          // the symbols are MainSymbol or derive from it: logged by their name
  std::deque<Printed> _subscribed; // stable: the dispatchers keep pointers to them
  std::atomic<uint64_t> _printed{0};
};

} // namespace native::engine

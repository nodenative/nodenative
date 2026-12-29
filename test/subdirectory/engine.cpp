// A program of another project that uses nodenative: a node of the engine, with the engine's main(), and the runtime.
// The test Subdirectory.compile compiles it, with the flags that nodenative gives the targets that link it.
#include <native/engine/Node.hpp>
#include <native/native.hpp>

class HelloNode : public native::engine::NodeBase {
public:
  using NodeBase::NodeBase;

  void startPublish() override {
    native::async([]() { return 42; }).then([this](int answer) { NN_LOG_INFO(logger(), "hello, {}", answer); });
  }
};
NN_REGISTER_NODE(HelloNode)

#ifndef __NATIVE_ASYNC_FUTURESHAREDRESOLVER_HPP__
#define __NATIVE_ASYNC_FUTURESHAREDRESOLVER_HPP__

#include "./FutureError.hpp"

#include <memory>
#include <type_traits>
#include <variant>

namespace native {

template <typename R> class FutureShared;
template <typename R> class Future;

template <typename R> class ActionCallbackBase;

template <typename V> class FutureSharedResolver {
protected:
  FutureSharedResolver() {}

public:
  virtual ~FutureSharedResolver() {}

  virtual void resolve(std::shared_ptr<FutureShared<V>> iFuture) = 0;
  virtual void resolve(std::shared_ptr<ActionCallbackBase<V>> iFuture) = 0;
  virtual void resolveCb(std::shared_ptr<ActionCallbackBase<V>> iFuture) = 0;
  virtual bool isError() = 0;
  /// Result that is already available, used to avoid the event loop
  virtual const FutureError *getError() const { return nullptr; }
  virtual const std::remove_reference_t<V> *getValue() const { return nullptr; }
};

template <typename V> class FutureSharedResolverValue : public FutureSharedResolver<V> {
  V _value;

public:
  FutureSharedResolverValue(V v) : _value(std::forward<V>(v)) {}
  void resolve(std::shared_ptr<FutureShared<V>> iFuture) override;
  void resolve(std::shared_ptr<ActionCallbackBase<V>> iFuture) override;
  void resolveCb(std::shared_ptr<ActionCallbackBase<V>> iFuture) override;
  bool isError() override { return false; }
  const std::remove_reference_t<V> *getValue() const override { return &_value; }
};

template <> class FutureSharedResolverValue<void> : public FutureSharedResolver<void> {
public:
  FutureSharedResolverValue() {}
  void resolve(std::shared_ptr<FutureShared<void>> iFuture) override;
  void resolve(std::shared_ptr<ActionCallbackBase<void>> iFuture) override;
  void resolveCb(std::shared_ptr<ActionCallbackBase<void>> iFuture) override;
  bool isError() override { return false; }
};

template <typename V> class FutureSharedResolverFuture : public FutureSharedResolver<V> {
  std::shared_ptr<FutureShared<V>> _future;

public:
  FutureSharedResolverFuture(Future<V> f);
  void resolve(std::shared_ptr<FutureShared<V>> iFuture) override;
  void resolve(std::shared_ptr<ActionCallbackBase<V>> iFuture) override;
  void resolveCb(std::shared_ptr<ActionCallbackBase<V>> iFuture) override;
  bool isError() override { return false; }
};

template <> class FutureSharedResolverFuture<void> : public FutureSharedResolver<void> {
  std::shared_ptr<FutureShared<void>> _future;

public:
  FutureSharedResolverFuture(Future<void> f);
  void resolve(std::shared_ptr<FutureShared<void>> iFuture) override;
  void resolve(std::shared_ptr<ActionCallbackBase<void>> iFuture) override;
  void resolveCb(std::shared_ptr<ActionCallbackBase<void>> iFuture) override;
  bool isError() override { return false; }
};

template <typename V> class FutureSharedResolverError : public FutureSharedResolver<V> {
  FutureError _error;

public:
  FutureSharedResolverError(const FutureError &iError) : _error(iError) {}
  void resolve(std::shared_ptr<FutureShared<V>> iFuture) override;
  void resolve(std::shared_ptr<ActionCallbackBase<V>> iFuture) override;
  void resolveCb(std::shared_ptr<ActionCallbackBase<V>> iFuture) override;
  bool isError() override { return true; }
  const FutureError *getError() const override { return &_error; }
};

template <> class FutureSharedResolverError<void> : public FutureSharedResolver<void> {
  FutureError _error;

public:
  FutureSharedResolverError(const FutureError &iError) : _error(iError) {}
  void resolve(std::shared_ptr<FutureShared<void>> iFuture) override;
  void resolve(std::shared_ptr<ActionCallbackBase<void>> iFuture) override;
  void resolveCb(std::shared_ptr<ActionCallbackBase<void>> iFuture) override;
  bool isError() override { return true; }
  const FutureError *getError() const override { return &_error; }
};

/** The result of a future or callback, a value or an error, stored without an allocation.
 * It is used like the pointer to the resolver: empty until it is set.
 */
template <typename V> class ResolverSlot {
  std::variant<std::monostate, FutureSharedResolverValue<V>, FutureSharedResolverError<V>> _storage;
  FutureSharedResolver<V> *_resolver = nullptr;

public:
  ResolverSlot() = default;
  ResolverSlot(const ResolverSlot &) = delete;
  ResolverSlot &operator=(const ResolverSlot &) = delete;

  template <class T, typename... Args> void emplace(Args &&... args) {
    _resolver = &_storage.template emplace<T>(std::forward<Args>(args)...);
  }
  void reset() {
    _resolver = nullptr;
    _storage.template emplace<std::monostate>();
  }
  explicit operator bool() const { return _resolver != nullptr; }
  FutureSharedResolver<V> *operator->() const { return _resolver; }
};

} /* namespace native */

#endif /* __NATIVE_ASYNC_FUTURESHAREDRESOLVER_HPP__ */

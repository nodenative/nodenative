#include "native/base/Stream.hpp"
#include "native/async.hpp"
#include "native/async.ipp"
#include "native/async/RequestPromise.hpp"

namespace native {
namespace base {

namespace {

/// Write request that keeps the data: libuv doesn't copy the buffers and may send them later.
struct WriteRequest : RequestPromiseInstance<void, uv_write_t, Stream> {
  WriteRequest(std::shared_ptr<Loop> iLoop, std::shared_ptr<Stream> iInstance, std::string &&iData)
      : RequestPromiseInstance(iLoop, iInstance), _data(std::move(iData)) {}
  std::string _data;
};

} /* namespace */

bool Stream::listen(std::function<void(native::Error)> callback, int backlog) {
  NNATIVE_ASSERT(callback);

  _listenCallback = callback;
  return uv_listen(get<uv_stream_t>(), backlog, [](uv_stream_t *s, int status) {
           // The callback may release the stream, so keep both until it returns
           std::shared_ptr<Stream> instance = static_cast<Stream *>(s->data)->getInstanceStream();
           std::function<void(Error)> listenCallback = instance->_listenCallback;
           listenCallback(Error(status));
         }) == 0;
}

bool Stream::accept(std::shared_ptr<Stream> client) {
  return uv_accept(get<uv_stream_t>(), client->get<uv_stream_t>()) == 0;
}

bool Stream::readStart(std::function<void(const char *buf, ssize_t len)> callback) {
  NNATIVE_ASSERT(!_readCb);
  const int res = uv_read_start(get<uv_stream_t>(),
                                [](uv_handle_t *s, size_t suggested_size, uv_buf_t *buf) {
                                  Stream *thisPtr = static_cast<Stream *>(s->data);
                                  // libuv calls the read callback before it needs other buffer, so one is enough for
                                  // all the streams of a loop
                                  thread_local std::vector<char> buffer;
                                  const size_t size = std::max(suggested_size, thisPtr->_maxAllocSize);
                                  if (buffer.size() < size) {
                                    buffer.resize(size);
                                  }
                                  *buf = uv_buf_init(buffer.data(), buffer.size());
                                },
                                [](uv_stream_t *s, ssize_t nread, const uv_buf_t *buf) {
                                  // The callback may call readStop() or release the stream, so keep both until it
                                  // returns
                                  std::shared_ptr<Stream> instance = static_cast<Stream *>(s->data)->getInstanceStream();
                                  std::function<void(const char *, ssize_t)> readCb = instance->_readCb;
                                  if (readCb && nread != 0) { // 0 means EAGAIN
                                    readCb(nread < 0 ? nullptr : buf->base, nread);
                                  }
                                });
  if (res == 0) {
    _readCb = callback;
  }
  return res == 0;
}

bool Stream::readStop() {
  int res = uv_read_stop(get<uv_stream_t>());

  if (res == 0) {
    NNATIVE_DEBUG("Reset _readCb");
    _readCb = std::function<void(const char *buf, ssize_t len)>();
  }

  return res == 0;
}

// TODO: implement read2_start()

Future<void> Stream::write(const uv_buf_t *bufs, const size_t count, uv_stream_t *iSendHandle) {
  auto reqInstance = RequestPromiseInstance<void, uv_write_t, Stream>::Create(_loop, getInstanceStream());

  int res;
  if (iSendHandle == nullptr) {
    res = uv_write(&reqInstance->_req, get<uv_stream_t>(), bufs, count, &Stream::AfterWrite);
  } else {
    res = uv_write2(&reqInstance->_req, get<uv_stream_t>(), bufs, count, iSendHandle, &Stream::AfterWrite);
  }

  Future<void> future = reqInstance->_promise.getFuture();

  if (res != 0) {
    PROMISE_REJECT(reqInstance->_promise, "Error in uv_write, status: " << res);
    return future;
  }

  reqInstance.release();
  return future;
}

void Stream::AfterWrite(uv_write_t *req, int status) {
  std::unique_ptr<RequestPromiseInstance<void, uv_write_t, Stream>> reqInstance(
      static_cast<RequestPromiseInstance<void, uv_write_t, Stream> *>(req->data));
  Error curError(status);
  if (!curError) {
    reqInstance->_promise.resolve();
  } else {
    reqInstance->_promise.reject(FutureError(status, "Error in uv_write"));
  }
}

Future<void> Stream::write(const char *buf, const int len, uv_stream_t *iSendHandle) {
  return write(std::string(buf, len), iSendHandle);
}

Future<void> Stream::write(const std::vector<char> &buf, uv_stream_t *iSendHandle) {
  return write(std::string(buf.begin(), buf.end()), iSendHandle);
}

Future<void> Stream::write(std::string iData, uv_stream_t *iSendHandle) {
  if (iSendHandle == nullptr) {
    // Normally the socket accepts everything, so there is nothing to wait for
    uv_buf_t direct = uv_buf_init(iData.data(), iData.size());
    const int written = iData.empty() ? 0 : uv_try_write(get<uv_stream_t>(), &direct, 1);
    if (written == static_cast<int>(iData.size())) {
      return Promise<void>::Resolve(_loop);
    }
    if (written > 0) {
      iData.erase(0, static_cast<size_t>(written));
    }
  }

  auto request = std::make_unique<WriteRequest>(_loop, getInstanceStream(), std::move(iData));
  Future<void> future = request->_promise.getFuture();
  uv_buf_t buf = uv_buf_init(request->_data.data(), request->_data.size());

  auto afterWrite = [](uv_write_t *req, int status) {
    std::unique_ptr<WriteRequest> request(
        static_cast<WriteRequest *>(static_cast<RequestPromiseInstance<void, uv_write_t, Stream> *>(req->data)));
    if (status == 0) {
      request->_promise.resolve();
    } else {
      request->_promise.reject(FutureError(status, "Error in uv_write"));
    }
  };
  const int res = (iSendHandle == nullptr)
                      ? uv_write(&request->_req, get<uv_stream_t>(), &buf, 1, afterWrite)
                      : uv_write2(&request->_req, get<uv_stream_t>(), &buf, 1, iSendHandle, afterWrite);
  if (res != 0) {
    request->_promise.reject(FutureError(res, "Error in uv_write"));
    return future;
  }

  request.release();
  return future;
}

Future<void> Stream::shutdown() {
  std::unique_ptr<RequestPromiseInstance<void, uv_shutdown_t, Stream>> reqInstance(
      new RequestPromiseInstance<void, uv_shutdown_t, Stream>(_loop, getInstanceStream()));

  const int res = uv_shutdown(&reqInstance->_req, get<uv_stream_t>(), [](uv_shutdown_t *req, int status) {
    std::unique_ptr<RequestPromiseInstance<void, uv_shutdown_t, Stream>> reqInstance(
        static_cast<RequestPromiseInstance<void, uv_shutdown_t, Stream> *>(req->data));
    if (0 == status) {
      reqInstance->_promise.resolve();
    } else {
      PROMISE_REJECT(reqInstance->_promise, "Returned non zero status " << status);
    }
  });

  Future<void> future = reqInstance->_promise.getFuture();

  if (res != 0) {
    PROMISE_REJECT(reqInstance->_promise, "Error in uv_shutdown, status: " << res);
    return future;
  }

  reqInstance.release();
  return future;
}

} /* namespace base */
} /* namespace native */

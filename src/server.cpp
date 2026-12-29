#include "server.h"

#ifdef _WIN32
#include <winsock2.h>
#include <afunix.h>
#include <windows.h>
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSocket = INVALID_SOCKET;
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
using NativeSocket = int;
constexpr NativeSocket kInvalidSocket = -1;
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

namespace henji {
namespace {

constexpr uint32_t kMaxFrame = 64u * 1024 * 1024;
constexpr size_t kMaxQueuedEvents = 256;
constexpr uint32_t kHeader = 5;

#ifdef _WIN32
std::wstring Widen(const std::string& s) {
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
  return w;
}
#endif

void CloseNativeSocket(NativeSocket s) {
#ifdef _WIN32
  closesocket(s);
#else
  close(s);
#endif
}

void ShutdownNativeSocket(NativeSocket s) {
#ifdef _WIN32
  shutdown(s, SD_BOTH);
#else
  shutdown(s, SHUT_RDWR);
#endif
}

std::string Encode(FrameType type, uint32_t id, const std::string& payload) {
  const uint32_t len = kHeader + (uint32_t)payload.size();
  std::string out;
  out.reserve(9 + payload.size());
  out.resize(9);
  std::memcpy(&out[0], &len, 4);
  out[4] = (char)type;
  std::memcpy(&out[5], &id, 4);
  return out += payload;
}

bool RecvAll(NativeSocket s, char* data, size_t size) {
  while (size > 0) {
    size_t chunk = size > (1u << 20) ? (1u << 20) : size;
#ifdef _WIN32
    int n = recv(s, data, (int)chunk, 0);
    if (n <= 0) return false;
#else
    ssize_t n = recv(s, data, chunk, 0);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
#endif
    data += n;
    size -= (size_t)n;
  }
  return true;
}

bool SendAll(NativeSocket s, const std::string& data) {
  size_t off = 0;
  while (off < data.size()) {
    size_t left = data.size() - off;
    size_t chunk = left > (1u << 20) ? (1u << 20) : left;
#ifdef _WIN32
    int n = send(s, data.data() + off, (int)chunk, 0);
    if (n <= 0) return false;
#else
#ifdef MSG_NOSIGNAL
    int flags = MSG_NOSIGNAL;
#else
    int flags = 0;
#endif
    ssize_t n = send(s, data.data() + off, chunk, flags);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
#endif
    off += (size_t)n;
  }
  return true;
}

// 一个连接。socket 只在读写线程都结束后才关闭，避免句柄被系统复用后误操作。
struct Connection {
  struct Item {
    std::string data;
    bool event;
  };
  NativeSocket sock;
  uint64_t id;
  std::mutex mu;
  std::condition_variable cv;
  std::deque<Item> queue;
  size_t events = 0;
  bool closed = false;
  std::thread reader, writer;

  void Push(std::string data, bool event) {
    {
      std::lock_guard<std::mutex> lock(mu);
      if (closed) return;
      // 客户端卡住时丢弃事件：事件只是“该刷新了”的提示，丢失不影响正确性。
      if (event && events >= kMaxQueuedEvents) return;
      if (event) ++events;
      queue.push_back({std::move(data), event});
    }
    cv.notify_one();
  }

  void Close() {
    {
      std::lock_guard<std::mutex> lock(mu);
      if (closed) return;
      closed = true;
    }
    ShutdownNativeSocket(sock);
    cv.notify_all();
  }

  void WriteLoop() {
    for (;;) {
      Item item;
      {
        std::unique_lock<std::mutex> lock(mu);
        cv.wait(lock, [&] { return closed || !queue.empty(); });
        if (closed) return;
        item = std::move(queue.front());
        queue.pop_front();
        if (item.event) --events;
      }
      if (!SendAll(sock, item.data)) return Close();
    }
  }

  void Join() {
    if (reader.joinable()) reader.join();
    if (writer.joinable()) writer.join();
    CloseNativeSocket(sock);
  }
};

}  // namespace

struct Server::Impl {
  NativeSocket listener = kInvalidSocket;
#ifdef _WIN32
  std::wstring path;
  bool wsa = false;
#else
  std::string path;
#endif
  std::string hello;
  EvalHandler onEval;
  ControlHandler onControl;
  DisconnectHandler onDisconnect;
  std::thread acceptor;
  std::atomic<bool> stopping{false};
  mutable std::mutex mu;
  std::shared_ptr<Connection> current;

  std::shared_ptr<Connection> Current() const {
    std::lock_guard<std::mutex> lock(mu);
    return current;
  }

  void ReadLoop(Connection* c) {
    for (;;) {
      uint32_t len = 0;
      if (!RecvAll(c->sock, (char*)&len, 4) || len < kHeader || len > kMaxFrame) break;
      std::string body(len, '\0');
      if (!RecvAll(c->sock, &body[0], len)) break;
      uint32_t id;
      std::memcpy(&id, &body[1], 4);
      const FrameType kind = (FrameType)body[0];
      if (kind == FrameType::Control) {
        if (onControl) onControl(c->id, body.substr(kHeader));
        continue;
      }
      if (kind != FrameType::Eval) {
        c->Push(Encode(FrameType::Error, id, "unsupported frame type"), false);
        continue;
      }
      onEval(c->id, id, body.substr(kHeader));
    }
    c->Close();
    if (onDisconnect) onDisconnect(c->id);
  }

  void AcceptLoop() {
    uint64_t next = 1;
    while (!stopping) {
      NativeSocket s = accept(listener, nullptr, nullptr);
      if (s == kInvalidSocket) {
        if (stopping) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        continue;
      }
#ifndef _WIN32
      int fdFlags = fcntl(s, F_GETFD);
      if (fdFlags >= 0) fcntl(s, F_SETFD, fdFlags | FD_CLOEXEC);
#endif
#ifdef SO_NOSIGPIPE
      int one = 1;
      setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
      Replace(nullptr, true);
      auto c = std::make_shared<Connection>();
      c->sock = s;
      c->id = next++;
      c->Push(Encode(FrameType::Hello, 0, hello), false);
      Connection* raw = c.get();
      c->writer = std::thread([raw] { raw->WriteLoop(); });
      c->reader = std::thread([this, raw] { ReadLoop(raw); });
      Replace(c);
    }
  }

  void Replace(std::shared_ptr<Connection> c, bool notifyDisplaced = false) {
    std::shared_ptr<Connection> old;
    {
      std::lock_guard<std::mutex> lock(mu);
      old = std::move(current);
      current = std::move(c);
    }
    if (old) {
      if (notifyDisplaced) {
        SendAll(old->sock, Encode(FrameType::Event, 0, "henjiReplaced"));
      }
      old->Close();
      old->Join();
    }
  }
};

Server::Server() : impl_(new Impl) {}
Server::~Server() { Stop(); }

bool Server::Start(const std::string& utf8Path, std::string hello, EvalHandler onEval,
                   ControlHandler onControl, DisconnectHandler onDisconnect) {
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (utf8Path.size() >= sizeof(addr.sun_path)) return false;
  std::memcpy(addr.sun_path, utf8Path.c_str(), utf8Path.size() + 1);

#ifdef _WIN32
  WSADATA data;
  if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return false;
  impl_->wsa = true;
  impl_->path = Widen(utf8Path);
  DeleteFileW(impl_->path.c_str());
#else
  impl_->path = utf8Path;
  unlink(impl_->path.c_str());
#endif
  impl_->hello = std::move(hello);
  impl_->onEval = std::move(onEval);
  impl_->onControl = std::move(onControl);
  impl_->onDisconnect = std::move(onDisconnect);

  impl_->listener = socket(AF_UNIX, SOCK_STREAM, 0);
#ifndef _WIN32
  if (impl_->listener != kInvalidSocket) {
    int fdFlags = fcntl(impl_->listener, F_GETFD);
    if (fdFlags >= 0) fcntl(impl_->listener, F_SETFD, fdFlags | FD_CLOEXEC);
  }
#endif
  if (impl_->listener == kInvalidSocket ||
      bind(impl_->listener, (sockaddr*)&addr, sizeof(addr)) != 0 ||
      listen(impl_->listener, 4) != 0) {
    Stop();
    return false;
  }
#ifndef _WIN32
  chmod(impl_->path.c_str(), 0600);
#endif
  Impl* impl = impl_.get();
  impl_->acceptor = std::thread([impl] { impl->AcceptLoop(); });
  return true;
}

void Server::Stop() {
  impl_->stopping = true;
  if (impl_->listener != kInvalidSocket) {
    CloseNativeSocket(impl_->listener);
    impl_->listener = kInvalidSocket;
#ifdef _WIN32
    DeleteFileW(impl_->path.c_str());
#else
    unlink(impl_->path.c_str());
#endif
  }
  if (impl_->acceptor.joinable()) impl_->acceptor.join();
  impl_->Replace(nullptr);
#ifdef _WIN32
  if (impl_->wsa) {
    WSACleanup();
    impl_->wsa = false;
  }
#endif
}

bool Server::HasClient() const {
  auto c = impl_->Current();
  if (!c) return false;
  std::lock_guard<std::mutex> lock(c->mu);
  return !c->closed;
}

void Server::SendEvent(const std::string& name) {
  if (auto c = impl_->Current()) c->Push(Encode(FrameType::Event, 0, name), true);
}

void Server::Reply(uint64_t client, FrameType type, uint32_t id, const std::string& payload) {
  auto c = impl_->Current();
  if (c && c->id == client) c->Push(Encode(type, id, payload), false);
}

}  // namespace henji

#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace henji {

enum class FrameType : uint8_t {
  Eval = 1,
  Result = 2,
  Error = 3,
  Busy = 4,
  Event = 5,
  Hello = 6,
  Pixels = 7,
  Control = 8
};

// 本机 socket 服务。所有回调都在后台线程触发；Send 可在任意线程调用且不会阻塞，
// 因为 Photoshop 主线程绝不能等待外部程序。
class Server {
 public:
  using EvalHandler = std::function<void(uint64_t client, uint32_t id, std::string script)>;
  using ControlHandler = std::function<void(uint64_t client, std::string payload)>;
  using DisconnectHandler = std::function<void(uint64_t client)>;

  Server();
  ~Server();
  bool Start(const std::string& utf8Path, std::string hello, EvalHandler onEval,
             ControlHandler onControl = nullptr, DisconnectHandler onDisconnect = nullptr);
  void Stop();
  bool HasClient() const;
  void SendEvent(const std::string& name);
  // client 用来丢弃已断开连接的迟到结果，避免错发给新连接。
  void Reply(uint64_t client, FrameType type, uint32_t id, const std::string& payload);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace henji

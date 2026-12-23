// 测试辅助：在 127.0.0.1 上建立一对已连接的 TCP socket（listener → client → accepted）。
#pragma once

#include <chrono>
#include <thread>
#include <utility>

#include "netio/net/socket.h"

namespace netio {

inline Result<std::pair<Socket, Socket>> MakeConnectedTcpPair() {
  auto listener = Socket::CreateTcp();
  if (!listener.ok()) {
    return listener.error();
  }
  Socket& l = listener.value();
  (void)l.SetReuseAddr(true);

  const auto addr = ParseIpv4Endpoint("127.0.0.1:0");
  if (!addr.ok()) {
    return addr.error();
  }
  auto r = l.Bind(addr.value());
  if (!r.ok()) {
    return r.error();
  }
  r = l.Listen(16);
  if (!r.ok()) {
    return r.error();
  }
  const auto local = l.LocalAddr();
  if (!local.ok()) {
    return local.error();
  }

  auto client = Socket::CreateTcp();
  if (!client.ok()) {
    return client.error();
  }
  const auto cr = client.value().Connect(local.value());
  if (!cr.ok() && cr.error().code != ErrorCode::kWouldBlock) {
    return cr.error();
  }

  for (int i = 0; i < 2000; ++i) {
    auto accepted = l.Accept();
    if (accepted.ok()) {
      return Result<std::pair<Socket, Socket>>(
          std::pair<Socket, Socket>(std::move(client.value()), std::move(accepted.value())));
    }
    if (accepted.error().code != ErrorCode::kWouldBlock) {
      return accepted.error();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return Error{ErrorCode::kTimeout, 0, "MakeConnectedTcpPair: accept timeout"};
}

}  // namespace netio

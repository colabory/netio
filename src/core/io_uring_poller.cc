#include "netio/core/io_uring_poller.h"

#if defined(__linux__)

#include <linux/io_uring.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "netio/base/error.h"

namespace netio {

namespace {

constexpr unsigned kRingEntries = 256;
// user_data 保留值：0 = 忽略（取消等内部控制操作）；1 = eventfd 唤醒；fd 轮询与 timerfd 从 2
// 起分配。
constexpr std::uint64_t kWakeupToken = 1;
constexpr std::uint64_t kFirstToken = 2;

std::uint32_t ToPollMask(std::uint32_t events) {
  std::uint32_t mask = POLLRDHUP;  // 与 epoll 对齐：始终关注半关闭
  if ((events & Poller::kReadable) != 0) {
    mask |= POLLIN;
  }
  if ((events & Poller::kWritable) != 0) {
    mask |= POLLOUT;
  }
  return mask;
}

std::uint32_t FromPollMask(std::int32_t revents) {
  std::uint32_t out = 0;
  if ((revents & POLLIN) != 0) {
    out |= Poller::kReadable;
  }
  if ((revents & POLLOUT) != 0) {
    out |= Poller::kWritable;
  }
  if ((revents & (POLLERR | POLLNVAL)) != 0) {
    out |= Poller::kError;
  }
  if ((revents & (POLLHUP | POLLRDHUP)) != 0) {
    out |= Poller::kHangup;
  }
  return out;
}

int Enter(int ring_fd, unsigned to_submit, unsigned min_complete, unsigned flags) {
  return static_cast<int>(::syscall(SYS_io_uring_enter, ring_fd, to_submit, min_complete, flags,
                                    nullptr, static_cast<std::size_t>(0)));
}

std::int64_t SetupRing(unsigned entries, io_uring_params* params) {
  return ::syscall(SYS_io_uring_setup, entries, params);
}

}  // namespace

struct IoUringPoller::Impl {
  int ring_fd = -1;
  int wakeup_fd = -1;
  int timer_fd = -1;
  int init_errno = 0;
  bool ready = false;

  unsigned sq_entries = 0;
  unsigned sq_mask = 0;
  unsigned cq_mask = 0;
  unsigned* sq_head = nullptr;
  unsigned* sq_tail = nullptr;
  unsigned* sq_array = nullptr;
  unsigned* sq_flags = nullptr;
  io_uring_sqe* sqes = nullptr;
  unsigned* cq_head = nullptr;
  unsigned* cq_tail = nullptr;
  io_uring_cqe* cqes = nullptr;

  void* sq_ring_mem = nullptr;
  std::size_t sq_ring_size = 0;
  void* cq_ring_mem = nullptr;
  std::size_t cq_ring_size = 0;
  void* sqes_mem = nullptr;
  std::size_t sqes_size = 0;

  unsigned sq_local_tail = 0;
  unsigned pending_submit = 0;

  struct Entry {
    Channel* channel = nullptr;
    std::uint32_t events = Poller::kReadable;
    std::uint64_t token = 0;
    bool armed = false;
  };
  std::unordered_map<int, Entry> entries;
  std::unordered_map<std::uint64_t, int> token_fd;
  std::uint64_t next_token = kFirstToken;

  bool wakeup_armed = false;
  std::uint64_t timer_token = 0;
  bool timer_armed = false;
  bool timer_fired = false;

  // ---- 资源释放 ----
  void Cleanup() noexcept {
    if (sqes_mem != nullptr) {
      ::munmap(sqes_mem, sqes_size);
      sqes_mem = nullptr;
    }
    auto unmap = [](void* mem, std::size_t size) {
      if (mem != nullptr) {
        ::munmap(mem, size);
      }
    };
    if (cq_ring_mem != nullptr && cq_ring_mem != sq_ring_mem) {
      unmap(cq_ring_mem, cq_ring_size);
    }
    unmap(sq_ring_mem, sq_ring_size);
    cq_ring_mem = nullptr;
    sq_ring_mem = nullptr;
    if (timer_fd >= 0) {
      ::close(timer_fd);
      timer_fd = -1;
    }
    if (wakeup_fd >= 0) {
      ::close(wakeup_fd);
      wakeup_fd = -1;
    }
    if (ring_fd >= 0) {
      ::close(ring_fd);
      ring_fd = -1;
    }
    ready = false;
  }

  bool Init() {
    io_uring_params params{};
    const std::int64_t fd_or_err = SetupRing(kRingEntries, &params);
    if (fd_or_err < 0) {
      init_errno = errno;
      return false;
    }
    ring_fd = static_cast<int>(fd_or_err);
    sq_entries = params.sq_entries;
    sq_mask = sq_entries - 1;
    cq_mask = params.cq_entries - 1;

    sq_ring_size = static_cast<std::size_t>(params.sq_off.array) +
                   static_cast<std::size_t>(params.sq_entries) * sizeof(unsigned);
    cq_ring_size = static_cast<std::size_t>(params.cq_off.cqes) +
                   static_cast<std::size_t>(params.cq_entries) * sizeof(io_uring_cqe);
    const int prot = PROT_READ | PROT_WRITE;
    const int map_flags = MAP_SHARED | MAP_POPULATE;
    if ((params.features & IORING_FEAT_SINGLE_MMAP) != 0) {
      if (cq_ring_size > sq_ring_size) {
        sq_ring_size = cq_ring_size;
      }
      cq_ring_size = sq_ring_size;
      sq_ring_mem = ::mmap(nullptr, sq_ring_size, prot, map_flags, ring_fd, IORING_OFF_SQ_RING);
      if (sq_ring_mem == MAP_FAILED) {
        init_errno = errno;
        sq_ring_mem = nullptr;
        Cleanup();
        return false;
      }
      cq_ring_mem = sq_ring_mem;
    } else {
      sq_ring_mem = ::mmap(nullptr, sq_ring_size, prot, map_flags, ring_fd, IORING_OFF_SQ_RING);
      if (sq_ring_mem == MAP_FAILED) {
        init_errno = errno;
        sq_ring_mem = nullptr;
        Cleanup();
        return false;
      }
      cq_ring_mem = ::mmap(nullptr, cq_ring_size, prot, map_flags, ring_fd, IORING_OFF_CQ_RING);
      if (cq_ring_mem == MAP_FAILED) {
        init_errno = errno;
        cq_ring_mem = nullptr;
        Cleanup();
        return false;
      }
    }
    sqes_size = static_cast<std::size_t>(params.sq_entries) * sizeof(io_uring_sqe);
    sqes_mem = ::mmap(nullptr, sqes_size, prot, map_flags, ring_fd, IORING_OFF_SQES);
    if (sqes_mem == MAP_FAILED) {
      init_errno = errno;
      sqes_mem = nullptr;
      Cleanup();
      return false;
    }
    auto* sq_base = static_cast<char*>(sq_ring_mem);
    auto* cq_base = static_cast<char*>(cq_ring_mem);
    sq_head = reinterpret_cast<unsigned*>(sq_base + params.sq_off.head);
    sq_tail = reinterpret_cast<unsigned*>(sq_base + params.sq_off.tail);
    sq_array = reinterpret_cast<unsigned*>(sq_base + params.sq_off.array);
    sq_flags = reinterpret_cast<unsigned*>(sq_base + params.sq_off.flags);
    sqes = static_cast<io_uring_sqe*>(sqes_mem);
    cq_head = reinterpret_cast<unsigned*>(cq_base + params.cq_off.head);
    cq_tail = reinterpret_cast<unsigned*>(cq_base + params.cq_off.tail);
    cqes = reinterpret_cast<io_uring_cqe*>(cq_base + params.cq_off.cqes);

    wakeup_fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wakeup_fd < 0) {
      init_errno = errno;
      Cleanup();
      return false;
    }
    timer_fd = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (timer_fd < 0) {
      init_errno = errno;
      Cleanup();
      return false;
    }
    sq_local_tail = __atomic_load_n(sq_tail, __ATOMIC_ACQUIRE);
    pending_submit = 0;
    ready = true;
    return true;
  }

  // ---- SQ 提交 ----
  bool HasSqSpace() const {
    const unsigned head = __atomic_load_n(sq_head, __ATOMIC_ACQUIRE);
    return (sq_local_tail - head) < sq_entries;
  }

  int Flush() {
    if (!ready) {
      return 0;
    }
    __atomic_store_n(sq_tail, sq_local_tail, __ATOMIC_RELEASE);
    if (pending_submit == 0) {
      return 0;
    }
    unsigned flags = 0;
    if ((__atomic_load_n(sq_flags, __ATOMIC_ACQUIRE) & IORING_SQ_NEED_WAKEUP) != 0) {
      flags |= IORING_ENTER_SQ_WAKEUP;
    }
    const unsigned to_submit = pending_submit;
    pending_submit = 0;
    if (Enter(ring_fd, to_submit, 0, flags) < 0) {
      return errno;
    }
    return 0;
  }

  io_uring_sqe* GetSqe() {
    if (!HasSqSpace()) {
      (void)Flush();
      if (!HasSqSpace()) {
        return nullptr;
      }
    }
    const unsigned idx = sq_local_tail & sq_mask;
    io_uring_sqe* sqe = &sqes[idx];
    std::memset(sqe, 0, sizeof(*sqe));
    sq_array[idx] = idx;
    ++sq_local_tail;
    ++pending_submit;
    return sqe;
  }

  bool SubmitPollAdd(int fd, std::uint32_t mask, std::uint64_t token) {
    io_uring_sqe* sqe = GetSqe();
    if (sqe == nullptr) {
      return false;
    }
    sqe->opcode = IORING_OP_POLL_ADD;
    sqe->fd = fd;
    sqe->poll32_events = mask;
    sqe->user_data = token;
    return true;
  }

  void SubmitCancel(std::uint64_t token) {
    io_uring_sqe* sqe = GetSqe();
    if (sqe == nullptr) {
      return;  // 取消失败：旧请求完成后其 token 已从映射移除，会被忽略
    }
    sqe->opcode = IORING_OP_ASYNC_CANCEL;
    sqe->fd = -1;
    sqe->addr = token;
    sqe->cancel_flags = IORING_ASYNC_CANCEL_USERDATA;
    sqe->user_data = 0;  // 取消操作自身的完成事件忽略
  }

  void RetireEntry(Entry& e) {
    if (e.token == 0) {
      return;
    }
    token_fd.erase(e.token);
    if (e.armed) {
      SubmitCancel(e.token);
    }
    e.token = 0;
    e.armed = false;
  }

  void RearmEntries() {
    for (auto& kv : entries) {
      Entry& e = kv.second;
      if (e.armed || e.token == 0) {
        continue;
      }
      if (SubmitPollAdd(kv.first, ToPollMask(e.events), e.token)) {
        e.armed = true;
        token_fd[e.token] = kv.first;
      }
    }
  }

  void ArmWakeup() {
    if (wakeup_armed) {
      return;
    }
    if (SubmitPollAdd(wakeup_fd, POLLIN, kWakeupToken)) {
      wakeup_armed = true;
    }
  }

  void DrainWakeup() noexcept {
    std::uint64_t value = 0;
    while (::read(wakeup_fd, &value, sizeof(value)) > 0) {
    }
  }

  void DrainTimer() noexcept {
    std::uint64_t expirations = 0;
    while (::read(timer_fd, &expirations, sizeof(expirations)) > 0) {
    }
  }

  bool ArmTimer(int timeout_ms) {
    itimerspec its{};
    its.it_value.tv_sec = timeout_ms / 1000;
    its.it_value.tv_nsec = static_cast<long>(timeout_ms % 1000) * 1000000L;
    if (::timerfd_settime(timer_fd, 0, &its, nullptr) != 0) {
      return false;
    }
    timer_fired = false;
    timer_token = next_token++;
    timer_armed = SubmitPollAdd(timer_fd, POLLIN, timer_token);
    return true;
  }

  void DisarmTimer() {
    itimerspec its{};
    (void)::timerfd_settime(timer_fd, 0, &its, nullptr);
    if (timer_armed) {
      SubmitCancel(timer_token);
      timer_armed = false;
    }
    timer_token = 0;
    DrainTimer();
  }

  // 排空 CQ 环；返回是否存在任何 CQE（即使被忽略）。
  bool DrainCompletions(std::vector<Poller::Event>* out, int* count) {
    bool any = false;
    unsigned head = __atomic_load_n(cq_head, __ATOMIC_ACQUIRE);
    const unsigned tail = __atomic_load_n(cq_tail, __ATOMIC_ACQUIRE);
    while (head != tail) {
      const io_uring_cqe& cqe = cqes[head & cq_mask];
      ++head;
      any = true;
      const std::uint64_t token = cqe.user_data;
      const std::int32_t res = cqe.res;
      if (token == kWakeupToken) {
        DrainWakeup();
        wakeup_armed = false;
        continue;
      }
      if (timer_token != 0 && token == timer_token && timer_armed) {
        DrainTimer();
        timer_fired = true;
        timer_armed = false;
        timer_token = 0;
        continue;
      }
      auto tit = token_fd.find(token);
      if (tit == token_fd.end()) {
        continue;  // 过期/已取消 token
      }
      const int fd = tit->second;
      token_fd.erase(tit);
      auto eit = entries.find(fd);
      if (eit == entries.end() || eit->second.token != token) {
        continue;
      }
      Entry& e = eit->second;
      e.armed = false;
      if (res == -ECANCELED) {
        e.token = 0;  // 已取消：不再重装
        continue;
      }
      Poller::Event ev;
      ev.fd = fd;
      ev.channel = e.channel;
      ev.events = res >= 0 ? FromPollMask(res) : (Poller::kError | Poller::kHangup);
      out->push_back(ev);
      ++(*count);
    }
    __atomic_store_n(cq_head, head, __ATOMIC_RELEASE);
    return any;
  }
};

IoUringPoller::IoUringPoller() : impl_(std::make_unique<Impl>()) {
  impl_->Init();
}

IoUringPoller::~IoUringPoller() {
  if (impl_ != nullptr) {
    impl_->Cleanup();
  }
}

bool IoUringPoller::IsSupported() noexcept {
  io_uring_params params{};
  const std::int64_t fd = SetupRing(2, &params);
  if (fd < 0) {
    return false;
  }
  ::close(static_cast<int>(fd));
  return true;
}

bool IoUringPoller::initialized() const noexcept {
  return impl_ != nullptr && impl_->ready;
}

int IoUringPoller::init_errno() const noexcept {
  return impl_ != nullptr ? impl_->init_errno : ENODEV;
}

Result<void> IoUringPoller::Add(int fd, std::uint32_t events, Channel* ch) {
  if (fd < 0 || ch == nullptr) {
    return Error{ErrorCode::kInvalidArgument, 0, "IoUringPoller::Add"};
  }
  if (!initialized()) {
    return Error{ErrorCode::kSystemError, init_errno(), "IoUringPoller not initialized"};
  }
  Impl& s = *impl_;
  if (s.entries.count(fd) != 0) {
    return Error{ErrorCode::kInvalidState, EEXIST, "IoUringPoller::Add duplicate fd"};
  }
  Impl::Entry e;
  e.channel = ch;
  e.events = events;
  e.token = s.next_token++;
  if (!s.SubmitPollAdd(fd, ToPollMask(events), e.token)) {
    return Error{ErrorCode::kResourceExhausted, ENOMEM, "IoUringPoller::Add SQ full"};
  }
  e.armed = true;
  s.token_fd[e.token] = fd;
  s.entries.emplace(fd, e);
  if (const int err = s.Flush(); err != 0) {
    s.RetireEntry(s.entries[fd]);
    s.entries.erase(fd);
    return MakeSystemError(err, "io_uring_enter submit poll");
  }
  return Result<void>();
}

Result<void> IoUringPoller::Mod(int fd, std::uint32_t events, Channel* ch) {
  if (fd < 0 || ch == nullptr) {
    return Error{ErrorCode::kInvalidArgument, 0, "IoUringPoller::Mod"};
  }
  if (!initialized()) {
    return Error{ErrorCode::kSystemError, init_errno(), "IoUringPoller not initialized"};
  }
  Impl& s = *impl_;
  auto it = s.entries.find(fd);
  if (it == s.entries.end()) {
    return Error{ErrorCode::kInvalidArgument, ENOENT, "IoUringPoller::Mod unknown fd"};
  }
  Impl::Entry& e = it->second;
  s.RetireEntry(e);
  e.channel = ch;
  e.events = events;
  e.token = s.next_token++;
  if (!s.SubmitPollAdd(fd, ToPollMask(events), e.token)) {
    return Error{ErrorCode::kResourceExhausted, ENOMEM, "IoUringPoller::Mod SQ full"};
  }
  e.armed = true;
  s.token_fd[e.token] = fd;
  if (const int err = s.Flush(); err != 0) {
    return MakeSystemError(err, "io_uring_enter modify poll");
  }
  return Result<void>();
}

Result<void> IoUringPoller::Del(int fd) {
  if (fd < 0) {
    return Error{ErrorCode::kInvalidArgument, 0, "IoUringPoller::Del"};
  }
  if (!initialized()) {
    return Error{ErrorCode::kSystemError, init_errno(), "IoUringPoller not initialized"};
  }
  Impl& s = *impl_;
  auto it = s.entries.find(fd);
  if (it == s.entries.end()) {
    return Error{ErrorCode::kInvalidArgument, ENOENT, "IoUringPoller::Del unknown fd"};
  }
  s.RetireEntry(it->second);
  s.entries.erase(it);
  (void)s.Flush();
  return Result<void>();
}

Result<int> IoUringPoller::Wait(int timeout_ms, std::vector<Event>* out) {
  if (out == nullptr) {
    return Error{ErrorCode::kInvalidArgument, 0, "IoUringPoller::Wait null out"};
  }
  if (!initialized()) {
    return Error{ErrorCode::kSystemError, init_errno(), "IoUringPoller not initialized"};
  }
  Impl& s = *impl_;
  int count = 0;
  // 1) 先排空已有完成事件（非阻塞）。
  (void)s.DrainCompletions(out, &count);
  if (count == 0) {
    if (timeout_ms == 0) {
      // 非阻塞探测：重装已送达过的 fd 与唤醒轮询并提交；同步产生的完成立即排空。
      s.RearmEntries();
      s.ArmWakeup();
      (void)s.Flush();
      (void)s.DrainCompletions(out, &count);
    } else {
      // 2) 阻塞等待任一完成（fd 就绪 / eventfd 唤醒 / timerfd 超时）。
      //    min_complete=1 保证返回时至少有一个 CQE。
      if (timeout_ms > 0) {
        (void)s.ArmTimer(timeout_ms);
      }
      s.RearmEntries();
      s.ArmWakeup();
      (void)s.Flush();
      const int ret = Enter(s.ring_fd, 0, 1, IORING_ENTER_GETEVENTS);
      if (ret < 0 && errno != EINTR) {
        const int err = errno;
        if (timeout_ms > 0) {
          s.DisarmTimer();
        }
        (void)s.Flush();
        return MakeSystemError(err, "io_uring_enter wait");
      }
      if (ret >= 0) {
        (void)s.DrainCompletions(out, &count);
      }
      if (timeout_ms > 0) {
        s.DisarmTimer();
        (void)s.Flush();
      }
    }
  }
  return Result<int>(count);
}

void IoUringPoller::Wakeup() {
  if (impl_ == nullptr || impl_->wakeup_fd < 0) {
    return;
  }
  const std::uint64_t one = 1;
  const ssize_t n = ::write(impl_->wakeup_fd, &one, sizeof(one));
  (void)n;  // 计数饱和（EAGAIN）也无妨：已有待处理唤醒
}

}  // namespace netio

#else  // !defined(__linux__)

namespace netio {

struct IoUringPoller::Impl {};

IoUringPoller::IoUringPoller() = default;
IoUringPoller::~IoUringPoller() = default;
bool IoUringPoller::IsSupported() noexcept {
  return false;
}
bool IoUringPoller::initialized() const noexcept {
  return false;
}
int IoUringPoller::init_errno() const noexcept {
  return ENOSYS;
}
Result<void> IoUringPoller::Add(int, std::uint32_t, Channel*) {
  return Error{ErrorCode::kUnsupported, ENOSYS, "IoUringPoller: linux only"};
}
Result<void> IoUringPoller::Mod(int, std::uint32_t, Channel*) {
  return Error{ErrorCode::kUnsupported, ENOSYS, "IoUringPoller: linux only"};
}
Result<void> IoUringPoller::Del(int) {
  return Error{ErrorCode::kInvalidArgument, ENOSYS, "IoUringPoller: linux only"};
}
Result<int> IoUringPoller::Wait(int, std::vector<Event>*) {
  return Error{ErrorCode::kUnsupported, ENOSYS, "IoUringPoller: linux only"};
}
void IoUringPoller::Wakeup() {}

}  // namespace netio

#endif

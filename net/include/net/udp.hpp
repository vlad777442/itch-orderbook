#pragma once
// Thin POSIX socket helpers for the replayer and receiver: multicast over loopback,
// non-blocking sockets and a TCP stream for snapshots. Setup functions throw (startup
// only). Send/receive paths return errors instead of throwing.

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>

namespace net {

struct Endpoint {
  std::string host;
  std::uint16_t port = 0;
};

// "239.1.1.1:31001" -> {host, port}
inline Endpoint parse_endpoint(const std::string& s) {
  const auto colon = s.rfind(':');
  if (colon == std::string::npos) throw std::invalid_argument("expected host:port, got " + s);
  return {s.substr(0, colon), static_cast<std::uint16_t>(std::stoul(s.substr(colon + 1)))};
}

inline sockaddr_in to_sockaddr(const Endpoint& e) {
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(e.port);
  if (::inet_pton(AF_INET, e.host.c_str(), &a.sin_addr) != 1) throw std::invalid_argument("bad address " + e.host);
  return a;
}

[[noreturn]] inline void fail(const std::string& what) { throw std::runtime_error(what + ": " + std::strerror(errno)); }

class Fd {
 public:
  Fd() = default;
  explicit Fd(int fd) : fd_(fd) {}
  ~Fd() {
    if (fd_ >= 0) ::close(fd_);
  }
  Fd(Fd&& o) noexcept : fd_(o.fd_) { o.fd_ = -1; }
  Fd& operator=(Fd&& o) noexcept {
    if (this != &o) {
      if (fd_ >= 0) ::close(fd_);
      fd_ = o.fd_;
      o.fd_ = -1;
    }
    return *this;
  }
  Fd(const Fd&) = delete;
  Fd& operator=(const Fd&) = delete;
  [[nodiscard]] int get() const noexcept { return fd_; }
  [[nodiscard]] explicit operator bool() const noexcept { return fd_ >= 0; }

 private:
  int fd_ = -1;
};

inline void set_nonblocking(int fd) {
  const int fl = ::fcntl(fd, F_GETFL, 0);
  if (fl < 0 || ::fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) fail("fcntl O_NONBLOCK");
}

// Ask for a large buffer; the kernel caps it at net.core.[rw]mem_max. Returns the size granted.
inline int set_buffer(int fd, int opt, int bytes) {
  ::setsockopt(fd, SOL_SOCKET, opt, &bytes, sizeof bytes);
  int got = 0;
  socklen_t len = sizeof got;
  ::getsockopt(fd, SOL_SOCKET, opt, &got, &len);
  return got;
}

// UDP socket that sends multicast out of `iface` (default loopback) with loopback delivery on.
inline Fd multicast_sender(const std::string& iface = "127.0.0.1") {
  Fd fd(::socket(AF_INET, SOCK_DGRAM, 0));
  if (!fd) fail("socket");
  in_addr ifa{};
  ::inet_pton(AF_INET, iface.c_str(), &ifa);
  if (::setsockopt(fd.get(), IPPROTO_IP, IP_MULTICAST_IF, &ifa, sizeof ifa) < 0) fail("IP_MULTICAST_IF");
  const unsigned char loop = 1, ttl = 0;  // ttl 0: never leaves the host
  if (::setsockopt(fd.get(), IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop) < 0) fail("IP_MULTICAST_LOOP");
  if (::setsockopt(fd.get(), IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl) < 0) fail("IP_MULTICAST_TTL");
  set_buffer(fd.get(), SO_SNDBUF, 4 << 20);
  return fd;
}

// Non-blocking UDP socket bound to the group's port and joined to the group on `iface`.
inline Fd multicast_receiver(const Endpoint& group, const std::string& iface = "127.0.0.1") {
  Fd fd(::socket(AF_INET, SOCK_DGRAM, 0));
  if (!fd) fail("socket");
  const int one = 1;
  ::setsockopt(fd.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  ::setsockopt(fd.get(), SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
  sockaddr_in a = to_sockaddr(group);  // bind to the group address: only this group's traffic
  if (::bind(fd.get(), reinterpret_cast<sockaddr*>(&a), sizeof a) < 0) fail("bind " + group.host);
  ip_mreq mreq{};
  mreq.imr_multiaddr = a.sin_addr;
  ::inet_pton(AF_INET, iface.c_str(), &mreq.imr_interface);
  if (::setsockopt(fd.get(), IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof mreq) < 0) fail("IP_ADD_MEMBERSHIP");
  set_buffer(fd.get(), SO_RCVBUF, 64 << 20);
  set_nonblocking(fd.get());
  return fd;
}

// UDP socket bound to a local endpoint (port 0 = ephemeral).
inline Fd udp_bound(const Endpoint& local, bool nonblocking) {
  Fd fd(::socket(AF_INET, SOCK_DGRAM, 0));
  if (!fd) fail("socket");
  sockaddr_in a = to_sockaddr(local);
  if (::bind(fd.get(), reinterpret_cast<sockaddr*>(&a), sizeof a) < 0) fail("bind udp " + local.host);
  set_buffer(fd.get(), SO_RCVBUF, 64 << 20);
  if (nonblocking) set_nonblocking(fd.get());
  return fd;
}

inline Fd tcp_listen(const Endpoint& local) {
  Fd fd(::socket(AF_INET, SOCK_STREAM, 0));
  if (!fd) fail("socket");
  const int one = 1;
  ::setsockopt(fd.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in a = to_sockaddr(local);
  if (::bind(fd.get(), reinterpret_cast<sockaddr*>(&a), sizeof a) < 0) fail("bind tcp");
  if (::listen(fd.get(), 4) < 0) fail("listen");
  set_nonblocking(fd.get());
  return fd;
}

inline Fd tcp_connect(const Endpoint& remote) {
  Fd fd(::socket(AF_INET, SOCK_STREAM, 0));
  if (!fd) fail("socket");
  sockaddr_in a = to_sockaddr(remote);
  if (::connect(fd.get(), reinterpret_cast<sockaddr*>(&a), sizeof a) < 0) fail("connect snapshot server");
  const int one = 1;
  ::setsockopt(fd.get(), IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  return fd;
}

// Blocking full read/write on a stream socket. False on error or EOF.
inline bool write_all(int fd, const void* p, std::size_t n) {
  const auto* b = static_cast<const std::uint8_t*>(p);
  while (n > 0) {
    const ssize_t w = ::send(fd, b, n, MSG_NOSIGNAL);
    if (w < 0 && (errno == EINTR || errno == EAGAIN)) continue;
    if (w <= 0) return false;
    b += w;
    n -= static_cast<std::size_t>(w);
  }
  return true;
}
inline bool read_all(int fd, void* p, std::size_t n) {
  auto* b = static_cast<std::uint8_t*>(p);
  while (n > 0) {
    const ssize_t r = ::recv(fd, b, n, 0);
    if (r < 0 && (errno == EINTR || errno == EAGAIN)) continue;
    if (r <= 0) return false;
    b += r;
    n -= static_cast<std::size_t>(r);
  }
  return true;
}

// Prefer memory on the NUMA node of the CPU this thread runs on, through a task memory
// policy without MPOL_F_MOF. Besides placement, this opts the process out of automatic NUMA
// balancing: its periodic scan (task_numa_work) unmaps chunks of the address space in the
// task's own context, which showed up as ~5 ms stalls every ~0.4 s, longer than a 208 KB
// socket buffer covers. Returns the node, or -1 if the policy could not be set.
inline int prefer_local_numa_node() {
  unsigned cpu = 0, node = 0;
  if (::syscall(SYS_getcpu, &cpu, &node, nullptr) != 0) return -1;
  unsigned long mask = 1ul << node;
  constexpr int kMpolPreferred = 1;  // MPOL_PREFERRED
  if (::syscall(SYS_set_mempolicy, kMpolPreferred, &mask, sizeof(mask) * 8) != 0) return -1;
  return static_cast<int>(node);
}

}  // namespace net

#include "tcp_server.h"
#include <cerrno>
#include <cstring>
#include <sstream>
#include <stdexcept>
#include <vector>

#include "fd_manager.h"
#include "log.h"
#include "socket.h"

namespace fleet {
TCPServer::TCPServer(uint64_t recv_timeout, IOManager *io_worker, IOManager *accept_worker)
    : _io_worker(io_worker), _accept_worker(accept_worker), _recv_timeout(recv_timeout) {}

TCPServer::~TCPServer() = default;

bool TCPServer::bind(Address::Ptr addr) {
  std::vector<Address::Ptr> addrs;
  std::vector<Address::Ptr> fails;
  addrs.push_back(addr);
  return this->bind(addrs, fails);
}

bool TCPServer::bind(const std::vector<Address::Ptr> &addrs, std::vector<Address::Ptr> &fails) {
  std::lock_guard<std::mutex> lock(_listeners_mutex);
  if (_is_running) return false;
  for (auto &addr : addrs) {
    // 根据Address创建Socket
    auto sock = Socket::create_TCP_Socket(addr->get_family());
    if (!sock->bind(addr)) {
      ErrorL << "bind fails errno = " << errno << " errstr = " << strerror(errno) << " addr = [" << addr->to_string()
             << "]";
      fails.push_back(addr);
      continue;
    }
    if (!sock->listen()) {
      ErrorL << "listen fails errno = " << errno << " errstr = " << strerror(errno) << " addr = [" << addr->to_string()
             << "]";
      fails.push_back(addr);
      continue;
    }
    _socks.push_back(sock);
  }

  if (!fails.empty()) {
    return false;
  }

  for (auto &sock : _socks) {
    InfoL << "type = " << _type << " name " << _name << " server bind success: " << *sock;  // <<被重载了
  }

  return true;
}
void TCPServer::start() {
  std::lock_guard<std::mutex> lock(_listeners_mutex);
  if (_is_running || _socks.empty()) return;
  if (!_accept_worker || !_io_worker) throw std::logic_error("TCPServer needs IOManager workers");
  auto self = shared_from_this();
  // bind 可以发生在未启用 Hook 的线程，先确保所有监听 fd 都已接管。
  for (auto &sock : _socks) {
    if (!FdManager::Instance().create_FdCtx(sock->get_socket()))
      throw std::runtime_error("cannot manage listening socket");
  }
  _is_running = true;
  for (auto &sock : _socks) {
    _accept_worker->schedule([self, sock] { self->start_accept(sock); });
  }
}

void TCPServer::stop() {
  std::lock_guard<std::mutex> lock(_listeners_mutex);
  _is_running = false;
  for (auto &sock : _socks) {
    // 唤醒已经阻塞的 accept，也阻止尚未登记的 accept 再次等待。
    // 正在执行的任务保留 socket 所有权，退出循环后由 RAII 关闭。
    ::shutdown(sock->get_socket(), SHUT_RDWR);
  }
  _socks.clear();
}

// 继承重写相关业务
void TCPServer::handle_client(Socket::Ptr client) { InfoL << "handle_client: " << *client; }

void TCPServer::start_accept(Socket::Ptr sock) {
  while (_is_running) {
    auto client = sock->accept();
    if (!_is_running) break;
    if (client) {
      client->set_recv_timeout(_recv_timeout);
      _io_worker->schedule(std::bind(&TCPServer::handle_client, shared_from_this(), client));
    } else {
      if (errno == EINVAL || errno == EBADF || errno == ECANCELED) break;
      ErrorL << "accept errno = " << errno << " errstr = " << strerror(errno);
    }
  }
}
std::string TCPServer::to_string(const std::string &prefix) {
  std::lock_guard<std::mutex> lock(_listeners_mutex);
  std::stringstream ss;
  ss << prefix << "[type = " << _type << " name = " << _name
     << " io_worker = " << (_io_worker ? _io_worker->get_name() : "")
     << " accept = " << (_accept_worker ? _accept_worker->get_name() : "") << "recv_timeout = " << _recv_timeout << "]"
     << std::endl;
  std::string pfx = prefix.empty() ? "    " : prefix;
  for (auto &sock : _socks) {
    ss << pfx << pfx << *sock << std::endl;
  }
  return ss.str();
}

}  // namespace fleet

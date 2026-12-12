// platform_posix.cpp — реалізація plat:: на Linux/POSIX.
// Потрібна для порівняння API двох ОС (вимога методички) і для запуску тестів у Linux/WSL.
#ifdef _WIN32
#error "platform_posix.cpp не для Windows"
#endif

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#include "platform.h"

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace plat {

namespace {
void (*g_stop_cb)() = nullptr;
void on_signal(int) {
  if (g_stop_cb) g_stop_cb();
}
void set_cloexec(int fd) {
  int fl = fcntl(fd, F_GETFD);
  if (fl != -1) fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
}
}  // namespace

std::string last_error_text() { return std::string(std::strerror(errno)) + " (errno " + std::to_string(errno) + ")"; }

bool net_init(std::string&) {
  signal(SIGPIPE, SIG_IGN);  // запис у закритий сокет/канал -> помилка EPIPE, а не завершення процесу
  return true;
}
void net_cleanup() {}

sock_t listen_loopback(int port, std::string& err) {
  int s = socket(AF_INET, SOCK_STREAM, 0);
  if (s < 0) {
    err = "socket: " + last_error_text();
    return BAD_SOCK;
  }
  set_cloexec(s);
  int one = 1;
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(port));
  if (inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) != 1) {
    err = "inet_pton failed";
    close(s);
    return BAD_SOCK;
  }
  if (bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
    err = "bind 127.0.0.1:" + std::to_string(port) + ": " + last_error_text();
    close(s);
    return BAD_SOCK;
  }
  if (listen(s, SOMAXCONN) != 0) {
    err = "listen: " + last_error_text();
    close(s);
    return BAD_SOCK;
  }
  return s;
}

sock_t accept_conn(sock_t listener) {
  int c = accept(listener, nullptr, nullptr);
  if (c < 0) return BAD_SOCK;
  set_cloexec(c);
  int one = 1;
  setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  return c;
}

// Linux: close() не розбудить потік, що висить в accept(); shutdown() — розбудить (accept поверне помилку).
void wake_accept(sock_t listener) { shutdown(listener, SHUT_RDWR); }
void close_listener(sock_t listener) { close(listener); }

int recv_some(sock_t s, char* buf, int len) {
  for (;;) {
    ssize_t n = recv(s, buf, static_cast<size_t>(len), 0);
    if (n < 0 && errno == EINTR) continue;
    return static_cast<int>(n);
  }
}

bool send_all(sock_t s, const char* buf, std::size_t len) {
  while (len > 0) {
    ssize_t n = send(s, buf, len, MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    buf += n;
    len -= static_cast<std::size_t>(n);
  }
  return true;
}

void set_send_timeout(sock_t s, int ms) {
  timeval tv{};
  tv.tv_sec = ms / 1000;
  tv.tv_usec = (ms % 1000) * 1000;
  setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

void shutdown_both(sock_t s) { shutdown(s, SHUT_RDWR); }
void close_sock(sock_t s) { close(s); }

// ------------------------------------------------------------------------------------------
struct ChildProcess::Impl {
  pid_t pid = -1;
  int rfd = -1;  // читаємо stdout дитини
  int wfd = -1;  // пишемо у stdin дитини
  bool reaped = false;
};

ChildProcess::ChildProcess() : impl_(new Impl) {}

ChildProcess::~ChildProcess() {
  if (impl_->wfd >= 0) close(impl_->wfd);
  if (impl_->rfd >= 0) close(impl_->rfd);
  if (impl_->pid > 0 && !impl_->reaped) {
    ::kill(impl_->pid, SIGKILL);
    waitpid(impl_->pid, nullptr, 0);
  }
}

bool ChildProcess::start(const std::string& exe_path, std::string& err) {
  if (access(exe_path.c_str(), X_OK) != 0) {
    err = "helper '" + exe_path + "': " + last_error_text();
    return false;
  }
  int command[2], reply[2];  // command: сервер -> helper, reply: helper -> сервер
  if (pipe(command) != 0) {
    err = "pipe: " + last_error_text();
    return false;
  }
  if (pipe(reply) != 0) {
    err = "pipe: " + last_error_text();
    close(command[0]);
    close(command[1]);
    return false;
  }
  set_cloexec(command[0]); set_cloexec(command[1]);
  set_cloexec(reply[0]);   set_cloexec(reply[1]);

  pid_t pid = fork();
  if (pid < 0) {
    err = "fork: " + last_error_text();
    close(command[0]); close(command[1]); close(reply[0]); close(reply[1]);
    return false;
  }
  if (pid == 0) {  // ---- дитина ----
    if (dup2(command[0], STDIN_FILENO) == -1 || dup2(reply[1], STDOUT_FILENO) == -1) _exit(126);
    close(command[0]); close(command[1]);
    close(reply[0]);   close(reply[1]);
    execl(exe_path.c_str(), exe_path.c_str(), static_cast<char*>(nullptr));
    _exit(127);  // exec повертається лише при помилці
  }
  // ---- батько ----
  close(command[0]);
  close(reply[1]);
  impl_->pid = pid;
  impl_->wfd = command[1];
  impl_->rfd = reply[0];
  return true;
}

long ChildProcess::read_some(char* buf, std::size_t n) {
  for (;;) {
    ssize_t r = read(impl_->rfd, buf, n);
    if (r < 0 && errno == EINTR) continue;
    return static_cast<long>(r);
  }
}

bool ChildProcess::write_all(const char* buf, std::size_t n) {
  if (impl_->wfd < 0) return false;
  while (n > 0) {
    ssize_t w = write(impl_->wfd, buf, n);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) return false;  // EPIPE: helper закрив stdin / завершився
    buf += w;
    n -= static_cast<std::size_t>(w);
  }
  return true;
}

void ChildProcess::close_stdin() {
  if (impl_->wfd >= 0) {
    close(impl_->wfd);
    impl_->wfd = -1;
  }
}

bool ChildProcess::wait_exit(int timeout_ms, int& exit_code) {
  if (impl_->pid <= 0 || impl_->reaped) return true;
  auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  for (;;) {
    int status = 0;
    pid_t r = waitpid(impl_->pid, &status, WNOHANG);
    if (r == impl_->pid) {
      impl_->reaped = true;
      exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
      return true;
    }
    if (r < 0 && errno != EINTR) { impl_->reaped = true; return true; }
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

void ChildProcess::kill() {
  if (impl_->pid > 0 && !impl_->reaped) ::kill(impl_->pid, SIGKILL);
}

unsigned long ChildProcess::pid() const { return static_cast<unsigned long>(impl_->pid); }

// ------------------------------------------------------------------------------------------
unsigned long pid_self() { return static_cast<unsigned long>(getpid()); }

bool process_stats(long long& cpu_ms, long long& rss_kb) {
  timespec ts{};
  if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0) return false;
  cpu_ms = static_cast<long long>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
  FILE* f = std::fopen("/proc/self/status", "r");
  if (!f) return false;
  char line[256];
  bool found = false;
  while (std::fgets(line, sizeof(line), f)) {
    long long v = 0;
    if (std::sscanf(line, "VmRSS: %lld kB", &v) == 1) {
      rss_kb = v;
      found = true;
      break;
    }
  }
  std::fclose(f);
  return found;
}

std::string timestamp() {
  using namespace std::chrono;
  auto now = system_clock::now();
  std::time_t t = system_clock::to_time_t(now);
  int ms = static_cast<int>(duration_cast<milliseconds>(now.time_since_epoch()).count() % 1000);
  std::tm tmv{};
  localtime_r(&t, &tmv);
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d.%03d", tmv.tm_year + 1900, tmv.tm_mon + 1,
                tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec, ms);
  return buf;
}

std::string exe_dir() {
  char buf[4096];
  ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n <= 0) return ".";
  buf[n] = '\0';
  std::string p(buf);
  size_t pos = p.find_last_of('/');
  return pos == std::string::npos ? "." : p.substr(0, pos);
}

void install_stop_handler(void (*cb)()) {
  g_stop_cb = cb;
  struct sigaction sa{};
  sa.sa_handler = on_signal;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;  // без SA_RESTART: блокуючі виклики переривуються з EINTR
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGTERM, &sa, nullptr);
}

}  // namespace plat

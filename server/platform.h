// platform.h — тонкий шар над ОС для сервера ChatRooms (Лабораторна №7, Студент 1).
//
// Уся робота з Windows API (Winsock, CreatePipe, CreateProcessW, GetProcessTimes ...)
// зосереджена у platform_win.cpp. platform_posix.cpp — той самий інтерфейс на POSIX API
// (socket, pipe, fork, exec, ...): він потрібен для порівняння API двох ОС у звіті
// та для запуску тестів на Linux/WSL. Логіка сервера (server.cpp) від ОС не залежить.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace plat {

// SOCKET (Windows) — беззнакове ціле розміром з вказівник; int fd (POSIX).
#ifdef _WIN32
using sock_t = std::uintptr_t;
#else
using sock_t = int;
#endif
constexpr sock_t BAD_SOCK = static_cast<sock_t>(-1);  // == INVALID_SOCKET на Windows

// ---- ініціалізація / завершення мережевого рівня (WSAStartup / WSACleanup; на POSIX — SIGPIPE) ----
bool net_init(std::string& err);
void net_cleanup();

// ---- TCP loopback ----
sock_t listen_loopback(int port, std::string& err);  // bind 127.0.0.1:port + listen
sock_t accept_conn(sock_t listener);                  // BAD_SOCK при помилці/закритті
void wake_accept(sock_t listener);                    // розбудити accept() з іншого потоку/обробника Ctrl+C
void close_listener(sock_t listener);                 // фінальне закриття слухаючого сокета
int recv_some(sock_t s, char* buf, int len);          // >0 байтів, 0 = EOF, <0 = помилка
bool send_all(sock_t s, const char* buf, std::size_t len);  // повна передача (цикл)
void set_send_timeout(sock_t s, int ms);              // SO_SNDTIMEO
void shutdown_both(sock_t s);                         // розбудити читача, не закриваючи дескриптор
void close_sock(sock_t s);                            // closesocket / close

// ---- дочірній процес з двома анонімними каналами (stdin/stdout) ----
class ChildProcess {
 public:
  ChildProcess();
  ~ChildProcess();
  ChildProcess(const ChildProcess&) = delete;
  ChildProcess& operator=(const ChildProcess&) = delete;

  bool start(const std::string& exe_path, std::string& err);
  long read_some(char* buf, std::size_t n);          // з stdout дитини: >0, 0 = EOF, <0 = помилка
  bool write_all(const char* buf, std::size_t n);    // у stdin дитини
  void close_stdin();                                // закрити кінець запису (дитина побачить EOF)
  bool wait_exit(int timeout_ms, int& exit_code);    // true, якщо процес завершився
  void kill();                                       // примусове завершення
  unsigned long pid() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// ---- діагностика власного процесу ----
unsigned long pid_self();
bool process_stats(long long& cpu_ms, long long& rss_kb);  // CPU user+kernel, робочий набір/VmRSS
std::string timestamp();                                    // "YYYY-MM-DD HH:MM:SS.mmm" (локальний час)
std::string exe_dir();                                      // каталог виконуваного файла сервера
std::string last_error_text();                              // текст останньої помилки ОС

// ---- Ctrl+C / SIGINT / SIGTERM ----
// cb має бути коротким і безпечним для виклику з обробника сигналу.
void install_stop_handler(void (*cb)());

}  // namespace plat

// platform_win.cpp — реалізація plat:: на Windows (Winsock2 + Win32).
//
// Відповідність POSIX ↔ Win32 (для розділу звіту):
//   socket/bind/listen/accept   ↔ socket/bind/listen/accept (Winsock, тип SOCKET)
//   close(fd)                    ↔ closesocket(s)           (не CloseHandle!)
//   pipe()                       ↔ CreatePipe()
//   fork()+dup2()+exec()         ↔ CreateProcessW + STARTF_USESTDHANDLES
//   read()/write()               ↔ ReadFile()/WriteFile()
//   waitpid()                    ↔ WaitForSingleObject() + GetExitCodeProcess()
//   kill(SIGKILL)                ↔ TerminateProcess()
//   clock_gettime(PROCESS_CPU)   ↔ GetProcessTimes()
//   /proc/self/status (VmRSS)    ↔ GetProcessMemoryInfo() (WorkingSetSize)
//   SIGINT                       ↔ SetConsoleCtrlHandler()
#ifndef _WIN32
#error "platform_win.cpp призначений лише для Windows"
#endif

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <psapi.h>

#include <chrono>
#include <ctime>
#include <cstdio>
#include <string>
#include <vector>

#include "platform.h"

#pragma comment(lib, "Ws2_32.lib")
#pragma comment(lib, "psapi.lib")

namespace plat {

namespace {

std::wstring widen(const std::string& s) {
  if (s.empty()) return std::wstring();
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(static_cast<size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
  return w;
}

std::string narrow(const std::wstring& w) {
  if (w.empty()) return std::string();
  int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
  std::string s(static_cast<size_t>(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
  return s;
}

std::string err_text(DWORD code) {
  char buf[256] = {0};
  DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code,
                           MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), buf, sizeof(buf) - 1, nullptr);
  std::string msg(buf, n);
  while (!msg.empty() && (msg.back() == '\r' || msg.back() == '\n' || msg.back() == ' ')) msg.pop_back();
  return "код " + std::to_string(code) + (msg.empty() ? "" : ": " + msg);
}

void (*g_stop_cb)() = nullptr;

BOOL WINAPI console_handler(DWORD type) {
  if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
    if (g_stop_cb) g_stop_cb();
    return TRUE;  // подію оброблено
  }
  return FALSE;
}

}  // namespace

std::string last_error_text() { return err_text(GetLastError()); }

bool net_init(std::string& err) {
  WSADATA wsa{};
  int rc = WSAStartup(MAKEWORD(2, 2), &wsa);  // WSAStartup повертає код напряму
  if (rc != 0) {
    err = "WSAStartup: код " + std::to_string(rc);
    return false;
  }
  return true;
}

void net_cleanup() { WSACleanup(); }

sock_t listen_loopback(int port, std::string& err) {
  SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == INVALID_SOCKET) {
    err = "socket: " + err_text(static_cast<DWORD>(WSAGetLastError()));
    return BAD_SOCK;
  }
  // Слухаючий сокет не має успадковуватися дочірнім процесом (helper).
  SetHandleInformation(reinterpret_cast<HANDLE>(s), HANDLE_FLAG_INHERIT, 0);
  // Заборонити іншим процесам "перехопити" наш порт (на Windows SO_REUSEADDR для цього не підходить).
  BOOL excl = TRUE;
  setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<u_short>(port));
  if (InetPtonA(AF_INET, "127.0.0.1", &addr.sin_addr) != 1) {
    err = "InetPtonA(127.0.0.1) failed";
    closesocket(s);
    return BAD_SOCK;
  }
  if (bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
    err = "bind 127.0.0.1:" + std::to_string(port) + ": " + err_text(static_cast<DWORD>(WSAGetLastError()));
    closesocket(s);
    return BAD_SOCK;
  }
  if (listen(s, SOMAXCONN) == SOCKET_ERROR) {
    err = "listen: " + err_text(static_cast<DWORD>(WSAGetLastError()));
    closesocket(s);
    return BAD_SOCK;
  }
  return static_cast<sock_t>(s);
}

sock_t accept_conn(sock_t listener) {
  SOCKET c = accept(static_cast<SOCKET>(listener), nullptr, nullptr);
  if (c == INVALID_SOCKET) return BAD_SOCK;
  SetHandleInformation(reinterpret_cast<HANDLE>(c), HANDLE_FLAG_INHERIT, 0);
  BOOL nodelay = TRUE;  // малі повідомлення: вимкнути алгоритм Нейгла (інакше +десятки мс до RTT)
  setsockopt(c, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
  return static_cast<sock_t>(c);
}

// Windows: shutdown() слухаючого сокета accept() НЕ розбудить — для цього потрібен closesocket().
void wake_accept(sock_t listener) { closesocket(static_cast<SOCKET>(listener)); }
void close_listener(sock_t) {}  // уже закрито у wake_accept

int recv_some(sock_t s, char* buf, int len) {
  int n = recv(static_cast<SOCKET>(s), buf, len, 0);
  if (n == SOCKET_ERROR) return -1;
  return n;  // 0 = peer коректно закрив з'єднання
}

bool send_all(sock_t s, const char* buf, std::size_t len) {
  while (len > 0) {
    int chunk = len > (1u << 20) ? (1 << 20) : static_cast<int>(len);  // send приймає int
    int n = send(static_cast<SOCKET>(s), buf, chunk, 0);
    if (n == SOCKET_ERROR || n == 0) return false;
    buf += n;
    len -= static_cast<std::size_t>(n);
  }
  return true;
}

void set_send_timeout(sock_t s, int ms) {
  DWORD t = static_cast<DWORD>(ms);  // у Windows SO_SNDTIMEO — DWORD у мілісекундах
  setsockopt(static_cast<SOCKET>(s), SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&t), sizeof(t));
}

void shutdown_both(sock_t s) { shutdown(static_cast<SOCKET>(s), SD_BOTH); }
void close_sock(sock_t s) { closesocket(static_cast<SOCKET>(s)); }

// ------------------------------------------------------------------------------------------
// ChildProcess: два анонімні канали + CreateProcessW
// ------------------------------------------------------------------------------------------
struct ChildProcess::Impl {
  HANDLE hProcess = nullptr;
  HANDLE hWrite = nullptr;  // батько пише -> stdin дитини
  HANDLE hRead = nullptr;   // батько читає <- stdout дитини
  DWORD pid = 0;
};

ChildProcess::ChildProcess() : impl_(new Impl) {}

ChildProcess::~ChildProcess() {
  if (impl_->hWrite) CloseHandle(impl_->hWrite);
  if (impl_->hRead) CloseHandle(impl_->hRead);
  if (impl_->hProcess) CloseHandle(impl_->hProcess);
}

bool ChildProcess::start(const std::string& exe_path, std::string& err) {
  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;  // кінці, що передаються дитині, мають бути успадковуваними

  HANDLE childIn = nullptr, parentOut = nullptr;  // сервер -> helper
  HANDLE parentIn = nullptr, childOut = nullptr;  // helper -> сервер
  if (!CreatePipe(&childIn, &parentOut, &sa, 0)) {
    err = "CreatePipe(stdin): " + last_error_text();
    return false;
  }
  if (!CreatePipe(&parentIn, &childOut, &sa, 0)) {
    err = "CreatePipe(stdout): " + last_error_text();
    CloseHandle(childIn);
    CloseHandle(parentOut);
    return false;
  }
  // Кінці, що лишаються лише в батька, НЕ успадковуються (інакше EOF ніколи не настане).
  SetHandleInformation(parentOut, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(parentIn, HANDLE_FLAG_INHERIT, 0);

  // stderr helper'а: дублюємо наш stderr як успадковуваний (діагностика не змішується з протоколом).
  HANDLE childErr = nullptr;
  HANDLE myErr = GetStdHandle(STD_ERROR_HANDLE);
  if (myErr != nullptr && myErr != INVALID_HANDLE_VALUE) {
    if (!DuplicateHandle(GetCurrentProcess(), myErr, GetCurrentProcess(), &childErr, 0, TRUE,
                         DUPLICATE_SAME_ACCESS))
      childErr = nullptr;
  }
  if (!childErr) {
    childErr = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    if (childErr == INVALID_HANDLE_VALUE) childErr = nullptr;
  }

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdInput = childIn;
  si.hStdOutput = childOut;
  si.hStdError = childErr;

  std::wstring wpath = widen(exe_path);
  std::wstring cmd = L"\"" + wpath + L"\"";
  std::vector<wchar_t> cmdline(cmd.begin(), cmd.end());
  cmdline.push_back(L'\0');  // CreateProcessW може змінювати буфер командного рядка

  PROCESS_INFORMATION pi{};
  BOOL ok = CreateProcessW(wpath.c_str(), cmdline.data(), nullptr, nullptr,
                           TRUE /* bInheritHandles */, 0, nullptr, nullptr, &si, &pi);
  if (!ok) {
    err = "CreateProcessW(" + exe_path + "): " + last_error_text();
  }
  // Батько закриває копії кінців, що вже передано дитині (або не знадобилися).
  CloseHandle(childIn);
  CloseHandle(childOut);
  if (childErr) CloseHandle(childErr);
  if (!ok) {
    CloseHandle(parentOut);
    CloseHandle(parentIn);
    return false;
  }
  CloseHandle(pi.hThread);
  impl_->hProcess = pi.hProcess;
  impl_->pid = pi.dwProcessId;
  impl_->hWrite = parentOut;
  impl_->hRead = parentIn;
  return true;
}

long ChildProcess::read_some(char* buf, std::size_t n) {
  DWORD got = 0;
  if (!ReadFile(impl_->hRead, buf, static_cast<DWORD>(n), &got, nullptr)) {
    if (GetLastError() == ERROR_BROKEN_PIPE) return 0;  // писач закрив канал = EOF
    return -1;
  }
  return static_cast<long>(got);
}

bool ChildProcess::write_all(const char* buf, std::size_t n) {
  if (!impl_->hWrite) return false;
  while (n > 0) {
    DWORD sent = 0;
    if (!WriteFile(impl_->hWrite, buf, static_cast<DWORD>(n), &sent, nullptr) || sent == 0) return false;
    buf += sent;
    n -= sent;
  }
  return true;
}

void ChildProcess::close_stdin() {
  if (impl_->hWrite) {
    CloseHandle(impl_->hWrite);
    impl_->hWrite = nullptr;
  }
}

bool ChildProcess::wait_exit(int timeout_ms, int& exit_code) {
  if (!impl_->hProcess) return true;
  if (WaitForSingleObject(impl_->hProcess, static_cast<DWORD>(timeout_ms)) != WAIT_OBJECT_0) return false;
  DWORD code = 0;
  GetExitCodeProcess(impl_->hProcess, &code);
  exit_code = static_cast<int>(code);
  return true;
}

void ChildProcess::kill() {
  if (impl_->hProcess) TerminateProcess(impl_->hProcess, 1);
}

unsigned long ChildProcess::pid() const { return impl_->pid; }

// ------------------------------------------------------------------------------------------
unsigned long pid_self() { return GetCurrentProcessId(); }

bool process_stats(long long& cpu_ms, long long& rss_kb) {
  FILETIME creation, exitt, kernel, user;
  if (!GetProcessTimes(GetCurrentProcess(), &creation, &exitt, &kernel, &user)) return false;
  ULARGE_INTEGER k, u;
  k.LowPart = kernel.dwLowDateTime;
  k.HighPart = kernel.dwHighDateTime;
  u.LowPart = user.dwLowDateTime;
  u.HighPart = user.dwHighDateTime;
  cpu_ms = static_cast<long long>((k.QuadPart + u.QuadPart) / 10000ULL);  // одиниці по 100 нс -> мс

  PROCESS_MEMORY_COUNTERS pmc{};
  pmc.cb = sizeof(pmc);
  if (!GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) return false;
  rss_kb = static_cast<long long>(pmc.WorkingSetSize / 1024);
  return true;
}

std::string timestamp() {
  using namespace std::chrono;
  auto now = system_clock::now();
  std::time_t t = system_clock::to_time_t(now);
  int ms = static_cast<int>(duration_cast<milliseconds>(now.time_since_epoch()).count() % 1000);
  std::tm tmv{};
  localtime_s(&tmv, &t);
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d.%03d", tmv.tm_year + 1900, tmv.tm_mon + 1,
                tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec, ms);
  return buf;
}

std::string exe_dir() {
  std::vector<wchar_t> buf(MAX_PATH);
  for (;;) {
    DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (n == 0) return ".";
    if (n < buf.size()) {
      buf.resize(n);
      break;
    }
    buf.resize(buf.size() * 2);  // шлях довший за буфер
  }
  std::wstring full(buf.begin(), buf.end());
  size_t pos = full.find_last_of(L"\\/");
  return pos == std::wstring::npos ? "." : narrow(full.substr(0, pos));
}

void install_stop_handler(void (*cb)()) {
  g_stop_cb = cb;
  SetConsoleCtrlHandler(console_handler, TRUE);
}

}  // namespace plat

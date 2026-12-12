// server.cpp — ChatServer (Лабораторна №7, варіант 6 «ChatRooms», Студент 1).
//
// Архітектура:
//   клієнти --TCP loopback (127.0.0.1)--> ChatServer --два анонімні канали--> HistoryService
//
//   * один потік на клієнта (serve), читання рядків до LF з накопиченням часткових фрагментів;
//   * весь спільний стан (клієнти, кімнати, ID повідомлень) — під одним mutex (G.mu), який
//     НІКОЛИ не утримується під час мережевого введення-виведення чи очікування helper'а;
//   * окремий mutex запису на кожен сокет (Client::wmu) — відповіді та події не перемішуються;
//   * HistoryService — один процес; обмін із ним серіалізується (HelperClient::reqmu),
//     читає канал окремий потік, очікування відповіді має тайм-аут 10 с;
//   * обрив клієнта без QUIT: EOF/помилка recv -> прибрати з кімнат -> EVT;LEAVE;
//   * журнал: time;PID;role;client_id;request_id/event;operation;result.
//
// Протокол — див. README.md у корені репозиторію.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "platform.h"

using std::string;
using std::vector;

namespace {

// ------------------------------------------------------------------------------------------
// Константи протоколу
// ------------------------------------------------------------------------------------------
constexpr std::size_t MAX_REQ = 512;           // запит, включно з LF
constexpr std::size_t MAX_MSG = 4096;          // відповідь/подія, включно з LF
constexpr int HELPER_TIMEOUT_MS = 10000;       // очікування відповіді helper'а
constexpr int CLIENT_SEND_TIMEOUT_MS = 5000;   // повільного одержувача від'єднуємо
constexpr std::size_t MAX_HISTORY = 20;        // не більше 20 записів у відповіді HISTORY
constexpr std::size_t MAX_TEXT_CHARS = 80;     // довжина тексту повідомлення (у символах)
const char* const ROOMS[] = {"study", "dev"};

bool is_room(const string& r) {
  for (const char* x : ROOMS)
    if (r == x) return true;
  return false;
}

// ------------------------------------------------------------------------------------------
// Допоміжні функції розбору
// ------------------------------------------------------------------------------------------
vector<string> split(const string& s, char d) {
  vector<string> r;
  std::size_t st = 0;
  for (;;) {
    std::size_t p = s.find(d, st);
    if (p == string::npos) {
      r.push_back(s.substr(st));
      break;
    }
    r.push_back(s.substr(st, p - st));
    st = p + 1;
  }
  return r;
}

string join(const vector<string>& v, std::size_t from, char d) {
  string r;
  for (std::size_t i = from; i < v.size(); ++i) {
    if (i > from) r.push_back(d);
    r += v[i];
  }
  return r;
}

// ідентифікатор: 1..maxlen символів [A-Za-z0-9_-]
bool valid_ident(const string& s, std::size_t maxlen) {
  if (s.empty() || s.size() > maxlen) return false;
  for (unsigned char c : s)
    if (!(std::isalnum(c) || c == '_' || c == '-')) return false;
  return true;
}

// token для PROBE: 1..64 символів [A-Za-z0-9_.-]
bool valid_token(const string& s) {
  if (s.empty() || s.size() > 64) return false;
  for (unsigned char c : s)
    if (!(std::isalnum(c) || c == '_' || c == '-' || c == '.')) return false;
  return true;
}

bool valid_rid(const string& s) {
  if (s.empty() || s.size() > 9) return false;
  for (unsigned char c : s)
    if (!std::isdigit(c)) return false;
  return std::atoi(s.c_str()) > 0;
}

// кількість символів UTF-8 (байти-продовження 10xxxxxx не рахуються)
std::size_t utf8_len(const string& s) {
  std::size_t n = 0;
  for (unsigned char c : s)
    if ((c & 0xC0) != 0x80) ++n;
  return n;
}

bool has_control_chars(const string& s) {
  for (unsigned char c : s)
    if (c < 0x20 || c == 0x7F) return true;
  return false;
}

// ------------------------------------------------------------------------------------------
// Журнал: time;PID;role;client_id;request_id/event;operation;result
// ------------------------------------------------------------------------------------------
class Journal {
 public:
  bool open(const string& path) {
    namespace fs = std::filesystem;
    std::error_code ec;
    bool fresh = !fs::exists(path, ec) || fs::file_size(path, ec) == 0;
    out_.open(path, std::ios::app);
    if (!out_) return false;
    if (fresh) out_ << "time;pid;role;client_id;request_id_or_event;operation;result\n" << std::flush;
    return true;
  }

  void log(const string& client, const string& rid, const string& op, const string& result) {
    string line = plat::timestamp() + ";" + std::to_string(plat::pid_self()) + ";server;" + clean(client) + ";" +
                  clean(rid) + ";" + clean(op) + ";" + clean(result);
    std::lock_guard<std::mutex> lk(mu_);
    if (out_.is_open()) out_ << line << '\n' << std::flush;
    std::fputs((line + "\n").c_str(), stdout);
    std::fflush(stdout);
  }

 private:
  static string clean(string s) {
    if (s.empty()) return "-";
    for (char& c : s)
      if (c == ';' || c == '\n' || c == '\r') c = ' ';
    return s;
  }
  std::mutex mu_;
  std::ofstream out_;
};

Journal J;

// ------------------------------------------------------------------------------------------
// HelperClient: обмін із HistoryService через два анонімні канали
// ------------------------------------------------------------------------------------------
class HelperClient {
 public:
  enum Status { OK, DEAD, TIMEOUT };

  bool start(const string& path, string& err) {
    if (!proc_.start(path, err)) return false;
    dead_ = false;
    reader_ = std::thread([this] { read_loop(); });
    return true;
  }

  unsigned long pid() const { return proc_.pid(); }

  bool alive() {
    std::lock_guard<std::mutex> lk(qmu_);
    return !dead_;
  }

  // Одна команда -> одна рядкова відповідь. Обмін серіалізовано (reqmu_).
  Status request(const string& line, string& reply, int timeout_ms) {
    std::lock_guard<std::mutex> req(reqmu_);
    {
      std::lock_guard<std::mutex> lk(qmu_);
      if (dead_) return DEAD;
      lines_.clear();
    }
    string data = line + "\n";
    if (!proc_.write_all(data.data(), data.size())) {
      mark_dead();
      return DEAD;
    }
    std::unique_lock<std::mutex> lk(qmu_);
    qcv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [this] { return !lines_.empty() || dead_; });
    if (!lines_.empty()) {
      reply = lines_.front();
      lines_.pop_front();
      return OK;
    }
    if (dead_) return DEAD;
    // тайм-аут: відповідь, що запізнилась, зіпсувала б наступний обмін -> helper вважаємо непридатним
    dead_ = true;
    lk.unlock();
    proc_.kill();
    return TIMEOUT;
  }

  void stop() {
    {
      std::lock_guard<std::mutex> req(reqmu_);
      if (!dead_flag()) proc_.write_all("END\n", 4);
      proc_.close_stdin();
    }
    int code = 0;
    if (!proc_.wait_exit(2000, code)) {
      proc_.kill();
      proc_.wait_exit(1000, code);
    }
    if (reader_.joinable()) reader_.join();
  }

  void set_quiet(bool q) { quiet_ = q; }

 private:
  bool dead_flag() {
    std::lock_guard<std::mutex> lk(qmu_);
    return dead_;
  }
  void mark_dead() {
    {
      std::lock_guard<std::mutex> lk(qmu_);
      dead_ = true;
    }
    qcv_.notify_all();
  }

  void read_loop() {
    string buf;
    char tmp[1024];
    bool overflow = false;
    for (;;) {
      long n = proc_.read_some(tmp, sizeof(tmp));
      if (n <= 0) break;  // EOF (helper завершився) або помилка каналу
      buf.append(tmp, static_cast<std::size_t>(n));
      std::size_t p;
      while ((p = buf.find('\n')) != string::npos) {
        string l = buf.substr(0, p);
        buf.erase(0, p + 1);
        if (!l.empty() && l.back() == '\r') l.pop_back();
        if (l.size() >= MAX_MSG) overflow = true;
        std::lock_guard<std::mutex> lk(qmu_);
        lines_.push_back(l);
        qcv_.notify_all();
      }
      if (buf.size() >= MAX_MSG) overflow = true;
      if (overflow) break;
    }
    if (overflow) proc_.kill();
    mark_dead();
    if (!quiet_) J.log("-", "-", "HELPER", overflow ? "DOWN overflow" : "DOWN eof");
  }

  plat::ChildProcess proc_;
  std::thread reader_;
  std::mutex reqmu_;  // серіалізація запитів до helper'а
  std::mutex qmu_;    // захищає lines_ та dead_
  std::condition_variable qcv_;
  std::deque<string> lines_;
  bool dead_ = true;
  std::atomic<bool> quiet_{false};
};

HelperClient H;

// ------------------------------------------------------------------------------------------
// Клієнти та спільний стан
// ------------------------------------------------------------------------------------------
struct Client {
  plat::sock_t sock = plat::BAD_SOCK;
  string id;                    // заповнюється після HELLO (лише потоком цього клієнта)
  bool hello = false;
  std::set<string> rooms;       // захищено G.mu
  bool cleaned = false;         // захищено G.mu
  std::set<string> seen_rids;   // лише потік цього клієнта
  std::mutex wmu;               // запис у сокет (і закриття сокета)
  bool closed = false;          // захищено wmu
};
using ClientPtr = std::shared_ptr<Client>;

struct State {
  std::mutex mu;
  std::map<string, ClientPtr> by_id;               // client_id -> клієнт
  std::map<string, std::set<string>> rooms;        // кімната -> множина client_id
  std::set<string> msg_ids;                        // використані ID повідомлень
  std::set<ClientPtr> conns;                       // усі відкриті з'єднання (і до HELLO)
} G;

std::atomic<bool> g_stop{false};
std::atomic<plat::sock_t> g_listener{plat::BAD_SOCK};
std::mutex g_end_mu;
std::condition_variable g_end_cv;
int g_active = 0;  // кількість працюючих потоків клієнтів (g_end_mu)

// Відправити один рядок клієнту. Окремий mutex запису => повідомлення не перемішуються.
bool send_line(const ClientPtr& c, const string& body) {
  string data = body;
  data.push_back('\n');
  std::lock_guard<std::mutex> lk(c->wmu);
  if (c->closed) return false;
  if (!plat::send_all(c->sock, data.data(), data.size())) {
    plat::shutdown_both(c->sock);  // розбудить потік читання цього клієнта -> cleanup
    return false;
  }
  return true;
}

// Потребує утриманого G.mu: учасники кімнати, крім except_id.
vector<ClientPtr> members_except(const string& room, const string& except_id) {
  vector<ClientPtr> r;
  auto it = G.rooms.find(room);
  if (it == G.rooms.end()) return r;
  for (const string& id : it->second) {
    if (id == except_id) continue;
    auto c = G.by_id.find(id);
    if (c != G.by_id.end()) r.push_back(c->second);
  }
  return r;
}

void push_event(const vector<ClientPtr>& rcpt, const string& evt, const string& sender, const string& what) {
  for (const auto& r : rcpt) {
    bool ok = send_line(r, evt);
    J.log(r->id, "EVT:" + split(evt, ';')[1], "DELIVER",
          string(ok ? "OK" : "FAIL(slow/closed)") + " from=" + sender + " " + what);
  }
}

// ------------------------------------------------------------------------------------------
// Обробка запиту
// ------------------------------------------------------------------------------------------
struct Ctx {
  ClientPtr c;
  string rid;
  string op;
};

void reply_err(const ClientPtr& c, const string& rid, const string& code) {
  send_line(c, "RES;" + rid + ";ERR;" + code);
}

bool fail(const Ctx& x, const string& code, const string& detail = "") {
  reply_err(x.c, x.rid, code);
  J.log(x.c->id, x.rid, x.op, "ERR:" + code + (detail.empty() ? "" : " " + detail));
  return false;
}

void succeed(const Ctx& x, const string& data, const string& detail = "") {
  send_line(x.c, "RES;" + x.rid + ";OK" + (data.empty() ? "" : ";" + data));
  J.log(x.c->id, x.rid, x.op, "OK" + (detail.empty() ? "" : " " + detail));
}

// Вихід клієнта (QUIT, EOF, помилка): прибрати з кімнат і розіслати EVT;LEAVE.
void cleanup_client(const ClientPtr& c, const string& reason) {
  vector<std::pair<string, vector<ClientPtr>>> notify;
  string id;
  {
    std::lock_guard<std::mutex> lk(G.mu);
    if (c->cleaned) return;
    c->cleaned = true;
    if (c->hello) {
      id = c->id;
      for (const string& room : c->rooms) {
        G.rooms[room].erase(id);
        notify.emplace_back(room, members_except(room, id));
      }
      c->rooms.clear();
      G.by_id.erase(id);
    }
  }
  J.log(c->hello ? id : "-", "-", "DISCONNECT", reason);
  for (auto& n : notify) push_event(n.second, "EVT;LEAVE;" + n.first + ";" + id, id, "room=" + n.first);
}

// ---- окремі операції (кожна повертає false, окрім QUIT) -------------------------------------

void op_hello(const Ctx& x, const string& cid) {
  if (x.c->hello) { fail(x, "BAD_STATE", "already HELLO"); return; }
  if (!valid_ident(cid, 16)) { fail(x, "BAD_REQUEST", "bad client_id"); return; }
  bool dup = false;
  {
    std::lock_guard<std::mutex> lk(G.mu);
    if (G.by_id.count(cid)) {
      dup = true;
    } else {
      G.by_id[cid] = x.c;
      x.c->id = cid;
      x.c->hello = true;
    }
  }  // mutex звільнено до запису у сокет
  if (dup) fail(x, "DUPLICATE", "client_id=" + cid);
  else succeed(x, "", "client=" + cid);
}

// PROBE token: сервер -> (pipe) helper -> ACK;token -> RES
void op_probe(const Ctx& x, const string& tok) {
  if (!valid_token(tok)) { fail(x, "BAD_REQUEST", "bad token"); return; }
  string reply;
  auto st = H.request("PROBE;" + tok, reply, HELPER_TIMEOUT_MS);
  if (st != HelperClient::OK) { fail(x, "HELPER_ERROR", st == HelperClient::TIMEOUT ? "timeout" : "helper down"); return; }
  if (reply != "ACK;" + tok) { fail(x, "HELPER_ERROR", "bad reply: " + reply); return; }
  succeed(x, tok);
}

// STATS: CPU (мс) і RAM (КБ) власного процесу сервера — для експерименту T7
void op_stats(const Ctx& x) {
  long long cpu = 0, rss = 0;
  if (!plat::process_stats(cpu, rss)) { fail(x, "BAD_STATE", "stats unavailable"); return; }
  succeed(x, std::to_string(cpu) + ";" + std::to_string(rss), "cpu_ms=" + std::to_string(cpu) + " rss_kb=" + std::to_string(rss));
}

void op_join(const Ctx& x, const string& room) {
  vector<ClientPtr> rcpt;
  bool already = false;
  {
    std::lock_guard<std::mutex> lk(G.mu);
    auto& members = G.rooms[room];
    if (members.count(x.c->id)) {
      already = true;
    } else {
      members.insert(x.c->id);
      x.c->rooms.insert(room);
      rcpt = members_except(room, x.c->id);
    }
  }
  if (already) { fail(x, "CONFLICT", "already in " + room); return; }
  succeed(x, "", "room=" + room);
  push_event(rcpt, "EVT;JOIN;" + room + ";" + x.c->id, x.c->id, "room=" + room);
}

void op_leave(const Ctx& x, const string& room) {
  vector<ClientPtr> rcpt;
  bool member = true;
  {
    std::lock_guard<std::mutex> lk(G.mu);
    auto& members = G.rooms[room];
    if (!members.count(x.c->id)) {
      member = false;
    } else {
      members.erase(x.c->id);
      x.c->rooms.erase(room);
      rcpt = members_except(room, x.c->id);
    }
  }
  if (!member) { fail(x, "CONFLICT", "not in " + room); return; }
  succeed(x, "", "room=" + room);
  push_event(rcpt, "EVT;LEAVE;" + room + ";" + x.c->id, x.c->id, "room=" + room);
}

// SEND id room text: спочатку helper (STORE -> ACK), і лише потім EVT;MESSAGE іншим учасникам
void op_send(const Ctx& x, const string& mid, const string& room, const string& text) {
  if (!valid_ident(mid, 16)) { fail(x, "BAD_REQUEST", "bad message id"); return; }
  if (text.empty() || utf8_len(text) > MAX_TEXT_CHARS || has_control_chars(text)) {
    fail(x, "BAD_REQUEST", "bad text");
    return;
  }
  if (!is_room(room)) { fail(x, "NOT_FOUND", "room=" + room); return; }
  enum { PASS, NOT_MEMBER, DUP } verdict = PASS;
  {
    std::lock_guard<std::mutex> lk(G.mu);
    if (!G.rooms[room].count(x.c->id)) verdict = NOT_MEMBER;
    else if (G.msg_ids.count(mid)) verdict = DUP;
    else G.msg_ids.insert(mid);  // резервуємо ID до відповіді helper'а
  }
  if (verdict == NOT_MEMBER) { fail(x, "CONFLICT", "not in " + room); return; }
  if (verdict == DUP) { fail(x, "DUPLICATE", "msg=" + mid); return; }

  string reply;
  auto st = H.request("STORE;" + mid + ";" + room + ";" + x.c->id + ";" + text, reply, HELPER_TIMEOUT_MS);
  if (st != HelperClient::OK || reply != "ACK;" + mid) {
    {
      std::lock_guard<std::mutex> lk(G.mu);
      G.msg_ids.erase(mid);  // не збережено — ID знову вільний
    }
    fail(x, "HELPER_ERROR", st == HelperClient::OK ? "bad reply: " + reply : (st == HelperClient::TIMEOUT ? "timeout" : "helper down"));
    return;
  }
  vector<ClientPtr> rcpt;
  {
    std::lock_guard<std::mutex> lk(G.mu);
    rcpt = members_except(room, x.c->id);  // актуальний склад кімнати на момент ACK
  }
  succeed(x, mid, "room=" + room + " msg=" + mid);
  push_event(rcpt, "EVT;MESSAGE;" + room + ";" + mid + ";" + x.c->id + ";" + text, x.c->id, "msg=" + mid);
}

// HISTORY room: лише учасник кімнати; помічник повертає "ACK;room;id:client:text;..."
void op_history(const Ctx& x, const string& room) {
  bool member;
  {
    std::lock_guard<std::mutex> lk(G.mu);
    member = G.rooms[room].count(x.c->id) > 0;
  }
  if (!member) { fail(x, "CONFLICT", "not in " + room); return; }
  string reply;
  auto st = H.request("GET;" + room, reply, HELPER_TIMEOUT_MS);
  if (st != HelperClient::OK) { fail(x, "HELPER_ERROR", st == HelperClient::TIMEOUT ? "timeout" : "helper down"); return; }
  vector<string> r = split(reply, ';');
  if (r.size() < 2 || r[0] != "ACK" || r[1] != room) { fail(x, "HELPER_ERROR", "bad reply"); return; }
  vector<string> entries(r.begin() + 2, r.end());
  if (entries.size() > MAX_HISTORY) entries.erase(entries.begin(), entries.end() - static_cast<long>(MAX_HISTORY));
  auto total = [&] {  // довжина "RES;<rid>;OK;e1;e2...\n"
    std::size_t n = 4 + x.rid.size() + 3 + 1;
    for (auto& e : entries) n += 1 + e.size();
    return n;
  };
  while (!entries.empty() && total() > MAX_MSG) entries.erase(entries.begin());  // лишаємо найновіші
  succeed(x, join(entries, 0, ';'), "room=" + room + " n=" + std::to_string(entries.size()));
}

// Розбір одного рядка запиту. true => завершити сеанс (QUIT).
bool handle_line(const ClientPtr& c, const string& line) {
  vector<string> f = split(line, ';');
  if (f.size() < 4 || f[0] != "REQ" || !valid_rid(f[1])) {
    reply_err(c, "0", "BAD_REQUEST");
    J.log(c->id, "-", "?", "ERR:BAD_REQUEST malformed");
    return false;
  }
  Ctx x{c, f[1], f[3]};
  if (!c->seen_rids.insert(x.rid).second) { fail(x, "BAD_REQUEST", "duplicate request_id"); return false; }

  const string& cid = f[2];
  const vector<string> a(f.begin() + 4, f.end());

  static const std::map<string, std::size_t> ARGC = {{"HELLO", 0}, {"PROBE", 1}, {"QUIT", 0},    {"JOIN", 1},
                                                      {"LEAVE", 1}, {"SEND", 3},  {"HISTORY", 1}, {"STATS", 0}};
  auto spec = ARGC.find(x.op);
  if (spec == ARGC.end()) { fail(x, "UNKNOWN_OP"); return false; }
  if (a.size() != spec->second) { fail(x, "BAD_REQUEST", "arg count"); return false; }

  if (x.op == "HELLO") { op_hello(x, cid); return false; }
  if (!c->hello) { fail(x, "BAD_STATE", "HELLO required"); return false; }
  if (cid != c->id) { fail(x, "BAD_REQUEST", "client_id mismatch"); return false; }

  if (x.op == "QUIT") { succeed(x, "BYE"); return true; }
  if (x.op == "PROBE") { op_probe(x, a[0]); return false; }
  if (x.op == "STATS") { op_stats(x); return false; }
  if (x.op == "SEND") { op_send(x, a[0], a[1], a[2]); return false; }

  // JOIN / LEAVE / HISTORY: один аргумент — кімната
  if (!is_room(a[0])) { fail(x, "NOT_FOUND", "room=" + a[0]); return false; }
  if (x.op == "JOIN") op_join(x, a[0]);
  else if (x.op == "LEAVE") op_leave(x, a[0]);
  else op_history(x, a[0]);
  return false;
}

// ------------------------------------------------------------------------------------------
// Потік клієнта: читання рядків до LF (з накопиченням часткових фрагментів)
// ------------------------------------------------------------------------------------------
void serve(ClientPtr c) {
  string buf;
  char tmp[1024];
  string reason = "EOF";
  bool quit = false;
  J.log("-", "-", "CONNECT", "OK");
  while (!quit) {
    int n = plat::recv_some(c->sock, tmp, sizeof(tmp));
    if (n == 0) { reason = "EOF (connection closed without QUIT)"; break; }
    if (n < 0) { reason = "recv error: " + plat::last_error_text(); break; }
    buf.append(tmp, static_cast<std::size_t>(n));
    std::size_t p;
    while (!quit && (p = buf.find('\n')) != string::npos) {
      string line = buf.substr(0, p);
      buf.erase(0, p + 1);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (line.size() + 1 > MAX_REQ) { buf.clear(); reply_err(c, "0", "BAD_REQUEST"); reason = "oversized request"; quit = true; break; }
      if (handle_line(c, line)) { reason = "QUIT"; quit = true; }
    }
    if (!quit && buf.size() >= MAX_REQ) {  // рядок вже довший за ліміт, а LF немає
      reply_err(c, "0", "BAD_REQUEST");
      reason = "oversized request";
      break;
    }
  }
  cleanup_client(c, reason);
  {
    std::lock_guard<std::mutex> lk(G.mu);
    G.conns.erase(c);
  }
  {
    std::lock_guard<std::mutex> lk(c->wmu);  // закриття — під mutex запису, щоб ніхто не писав у закритий fd
    c->closed = true;
    plat::close_sock(c->sock);
  }
  {
    std::lock_guard<std::mutex> lk(g_end_mu);
    --g_active;
    g_end_cv.notify_all();  // під mutex: main не встигне пройти далі й знищити cv
  }
}

void request_stop() {  // безпечний для виклику з обробника сигналу/Ctrl+C
  g_stop = true;
  plat::sock_t l = g_listener.load();
  if (l != plat::BAD_SOCK) plat::wake_accept(l);
}

void usage(const char* prog) {
  std::fprintf(stderr,
               "Використання: %s --port <1..65535> [--helper <шлях до helper>] [--journal <файл>]\n"
               "  --helper   за замовчуванням history_service(.exe) поруч із сервером\n"
               "  --journal  за замовчуванням server_journal.csv\n",
               prog);
}

}  // namespace

int main(int argc, char** argv) {
  int port = 0;
  string helper_path, journal_path = "server_journal.csv";
  for (int i = 1; i < argc; ++i) {
    string a = argv[i];
    if (a == "--port" && i + 1 < argc) {
      char* end = nullptr;
      long v = std::strtol(argv[++i], &end, 10);
      if (*end != '\0' || v < 1 || v > 65535) { usage(argv[0]); return 2; }
      port = static_cast<int>(v);
    } else if (a == "--helper" && i + 1 < argc) {
      helper_path = argv[++i];
    } else if (a == "--journal" && i + 1 < argc) {
      journal_path = argv[++i];
    } else {
      usage(argv[0]);
      return 2;
    }
  }
  if (port == 0) { usage(argv[0]); return 2; }
  if (helper_path.empty()) {
#ifdef _WIN32
    helper_path = plat::exe_dir() + "\\history_service.exe";
#else
    helper_path = plat::exe_dir() + "/history_service";
#endif
  }

  string err;
  if (!plat::net_init(err)) { std::fprintf(stderr, "[server] %s\n", err.c_str()); return 1; }

  // 1) helper запускаємо ПЕРШИМ — до створення сокетів і відкриття журналу, щоб він
  //    не успадкував жодного зайвого дескриптора сервера.
  H.set_quiet(true);  // до відкриття журналу події helper'а не журналюємо
  if (!H.start(helper_path, err)) {
    std::fprintf(stderr, "[server] не вдалося запустити HistoryService: %s\n", err.c_str());
    return 1;
  }
  if (!J.open(journal_path)) {
    std::fprintf(stderr, "[server] не вдалося відкрити журнал '%s'\n", journal_path.c_str());
    H.stop();
    return 1;
  }
  H.set_quiet(false);
  J.log("-", "-", "HELPER", "START pid=" + std::to_string(H.pid()) + " path=" + helper_path);

  // 2) TCP loopback (лише 127.0.0.1)
  plat::sock_t listener = plat::listen_loopback(port, err);
  if (listener == plat::BAD_SOCK) {
    std::fprintf(stderr, "[server] %s\n", err.c_str());
    H.set_quiet(true);
    H.stop();
    return 1;
  }
  g_listener = listener;
  plat::install_stop_handler(request_stop);
  J.log("-", "-", "SERVER", "START pid=" + std::to_string(plat::pid_self()) + " port=" + std::to_string(port) +
                               " helper_pid=" + std::to_string(H.pid()));
  std::fprintf(stderr, "[server] PID=%lu, слухає 127.0.0.1:%d, helper PID=%lu. Зупинка: Ctrl+C\n", plat::pid_self(), port,
               H.pid());

  // 3) цикл приймання: окремий потік на кожного клієнта
  while (!g_stop) {
    plat::sock_t s = plat::accept_conn(listener);
    if (s == plat::BAD_SOCK) {
      if (g_stop) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(50));  // тимчасова помилка accept
      continue;
    }
    plat::set_send_timeout(s, CLIENT_SEND_TIMEOUT_MS);
    auto c = std::make_shared<Client>();
    c->sock = s;
    {
      std::lock_guard<std::mutex> lk(G.mu);
      G.conns.insert(c);
    }
    {
      std::lock_guard<std::mutex> lk(g_end_mu);
      ++g_active;
    }
    std::thread(serve, c).detach();
  }

  // 4) контрольоване завершення
  J.log("-", "-", "SERVER", "STOPPING");
  H.set_quiet(true);
  g_listener = plat::BAD_SOCK;
  plat::close_listener(listener);
  {
    std::lock_guard<std::mutex> lk(G.mu);
    for (const auto& c : G.conns) plat::shutdown_both(c->sock);  // розбудити потоки читання
  }
  {
    std::unique_lock<std::mutex> lk(g_end_mu);
    g_end_cv.wait_for(lk, std::chrono::seconds(5), [] { return g_active == 0; });
  }
  H.stop();
  J.log("-", "-", "SERVER", "STOPPED");
  plat::net_cleanup();
  std::fflush(stdout);
  // Усе вже закрито й збережено. _Exit не запускає деструктори глобальних об'єктів, до яких
  // ще можуть звертатися потоки клієнтів, що завершуються (detach) — це прибирає гонку при виході.
  std::_Exit(0);
}

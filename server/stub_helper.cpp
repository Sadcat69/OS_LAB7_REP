// stub_helper.cpp — ТИМЧАСОВА заглушка HistoryService для налагодження сервера,
// поки Студент 3 пише справжній helper. Реалізує той самий контракт (див. README.md):
//   stdin : PROBE;token | STORE;id;room;client;text | GET;room | END
//   stdout: ACK;token   | ACK;id                    | ACK;room;id:client:text;... | (EOF)
//   stderr: діагностика. Після КОЖНОЇ відповіді — flush.
// Пише history.csv (id;room;client;text) у поточному каталозі; при старті файл перестворюється.
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

static std::vector<std::string> split(const std::string& s, char d) {
  std::vector<std::string> r;
  std::stringstream ss(s);
  std::string t;
  while (std::getline(ss, t, d)) r.push_back(t);
  if (!s.empty() && s.back() == d) r.push_back("");
  return r;
}

int main() {
  std::ofstream csv("history.csv", std::ios::trunc);
  if (!csv) { std::cerr << "[stub_helper] cannot open history.csv\n"; return 1; }
  struct Msg { std::string id, room, client, text; };
  std::vector<Msg> store;
  std::set<std::string> ids;
  std::string line;
  std::cerr << "[stub_helper] ready\n";
  while (std::getline(std::cin, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    auto f = split(line, ';');
    if (f.empty()) continue;
    if (f[0] == "END") break;
    if (f[0] == "PROBE" && f.size() == 2) {
      std::cout << "ACK;" << f[1] << "\n" << std::flush;
    } else if (f[0] == "STORE" && f.size() == 5) {
      if (!ids.insert(f[1]).second) { std::cout << "ERR;DUPLICATE\n" << std::flush; continue; }
      store.push_back({f[1], f[2], f[3], f[4]});
      csv << f[1] << ';' << f[2] << ';' << f[3] << ';' << f[4] << '\n' << std::flush;
      std::cout << "ACK;" << f[1] << "\n" << std::flush;
    } else if (f[0] == "GET" && f.size() == 2) {
      std::cout << "ACK;" << f[1];
      for (const auto& m : store)
        if (m.room == f[1]) std::cout << ';' << m.id << ':' << m.client << ':' << m.text;
      std::cout << "\n" << std::flush;
    } else {
      std::cout << "ERR;UNKNOWN_OP\n" << std::flush;
    }
  }
  std::cerr << "[stub_helper] exit\n";
  return 0;
}

// Тестовий клієнт T7 (навантаження) — Студент 4, Антонюк Яна.
//
// Запуск (сервер уже працює; для кожного N — свіжий сервер):
//   test_client.exe --port 50707 --n 1
//   test_client.exe --port 50707 --n 5
//   test_client.exe --port 50707 --n 10
//
// Що робить (методичка, розд. 14):
//   1. Відкриває N окремих TCP-з'єднань L1..LN, на кожному HELLO (не міряється).
//   2. STATS через L1 -> CPU сервера ДО серії.
//   3. N потоків стартують одночасно; кожен надсилає 50 PROBE з різними token,
//      наступний — лише після відповіді. RTT кожного PROBE — монотонним годинником.
//   4. Після останнього потоку — STATS ще раз: CPU ПІСЛЯ і RAM (клієнти ще підключені).
//   5. QUIT на всіх з'єднаннях, друк рядка таблиці 19 і запис у t7_results.csv.

#include <winsock2.h>
#include <ws2tcpip.h>

#include <chrono>
#include <cstdio>
#include <fstream>
#include <future>
#include <string>
#include <thread>
#include <vector>

using Clock = std::chrono::steady_clock;  // монотонний годинник: не стрибає при зміні системного часу

constexpr int REQUESTS_PER_CLIENT = 50;   // 50 PROBE на з'єднання
constexpr int TIMEOUT_MS = 10000;         // скінченне очікування відповіді (до 10 с)

// ---------- Одне з'єднання з сервером ----------
struct Conn {
    SOCKET s = INVALID_SOCKET;
    std::string id;    // L1, L2, ...
    int rid = 0;       // request_id, росте в межах з'єднання
    std::string buf;   // TCP — потік байтів: тут накопичуємо шматки до '\n'
};

// Розбити "RES;5;OK;tok" -> {"RES","5","OK","tok"}
static std::vector<std::string> split(const std::string& s, char sep = ';') {
    std::vector<std::string> out;
    std::size_t start = 0, pos;
    while ((pos = s.find(sep, start)) != std::string::npos) {
        out.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    out.push_back(s.substr(start));
    return out;
}

// send може передати лише частину даних — повторюємо, доки не відправимо все.
static bool send_all(SOCKET s, const std::string& data) {
    const char* p = data.data();
    int left = static_cast<int>(data.size());
    while (left > 0) {
        int n = send(s, p, left, 0);
        if (n == SOCKET_ERROR || n == 0) return false;
        p += n;
        left -= n;
    }
    return true;
}

// Прочитати один повний рядок (без '\n'). false — сервер закрив з'єднання, помилка або тайм-аут.
static bool read_line(Conn& c, std::string& line) {
    std::size_t pos;
    while ((pos = c.buf.find('\n')) == std::string::npos) {
        char tmp[4096];
        int n = recv(c.s, tmp, sizeof(tmp), 0);
        if (n <= 0) return false;  // 0 — сервер закрив з'єднання (EOF), <0 — помилка/тайм-аут
        c.buf.append(tmp, n);
    }
    line = c.buf.substr(0, pos);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    c.buf.erase(0, pos + 1);  // залишок — початок наступного повідомлення
    return true;
}

// Надіслати REQ і дочекатися RES з тим самим request_id. Події EVT пропускаємо.
static bool request(Conn& c, const std::string& opAndArgs, std::vector<std::string>& res) {
    ++c.rid;
    std::string msg = "REQ;" + std::to_string(c.rid) + ";" + c.id + ";" + opAndArgs + "\n";
    if (!send_all(c.s, msg)) return false;
    std::string line;
    while (read_line(c, line)) {
        res = split(line);
        if (res.size() >= 3 && res[0] == "RES" && res[1] == std::to_string(c.rid)) return true;
        // інакше це EVT або чужий рядок — не відповідь на наш запит
    }
    return false;
}

// Підключитися до 127.0.0.1:port.
static bool connect_conn(Conn& c, unsigned short port) {
    c.s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (c.s == INVALID_SOCKET) return false;

    // Тайм-аут на recv: якщо сервер не відповів за 10 с — запит рахуємо як помилку.
    DWORD timeout = TIMEOUT_MS;  // у Windows — DWORD у мілісекундах
    if (setsockopt(c.s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout)) == SOCKET_ERROR)
        std::fprintf(stderr, "%s: SO_RCVTIMEO not set (%d)\n", c.id.c_str(), WSAGetLastError());

    // Вимкнути алгоритм Нейгла: короткі запити йдуть одразу, інакше RTT штучно зростає.
    BOOL noDelay = TRUE;
    setsockopt(c.s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);  // порт у мережевому порядку байтів
    if (InetPtonA(AF_INET, "127.0.0.1", &addr.sin_addr) != 1) return false;
    if (connect(c.s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        std::fprintf(stderr, "%s: connect failed (%d)\n", c.id.c_str(), WSAGetLastError());
        return false;
    }
    return true;
}

// STATS -> CPU (мс, user+kernel) і Working Set (КБ) процесу сервера.
static bool server_stats(Conn& c, long long& cpuMs, long long& ramKb) {
    std::vector<std::string> r;
    if (!request(c, "STATS", r) || r[2] != "OK" || r.size() < 5) return false;
    cpuMs = std::stoll(r[3]);
    ramKb = std::stoll(r[4]);
    return true;
}

// ---------- Робота одного потоку ----------
struct Result {
    int ok = 0;
    int err = 0;
    double rttSumMs = 0;  // сума RTT успішних запитів
};

static void worker(Conn& c, std::shared_future<void> start, Result& res) {
    start.wait();  // усі потоки чекають на спільний старт
    for (int i = 0; i < REQUESTS_PER_CLIENT; ++i) {
        std::string token = c.id + "_" + std::to_string(i);
        auto t0 = Clock::now();
        std::vector<std::string> r;
        bool got = request(c, "PROBE;" + token, r);
        auto t1 = Clock::now();
        if (got && r[2] == "OK" && r.size() >= 4 && r[3] == token) {
            ++res.ok;
            res.rttSumMs += std::chrono::duration<double, std::milli>(t1 - t0).count();
        } else {
            ++res.err;  // ERR;HELPER_ERROR, тайм-аут або обрив
        }
    }
}

// --port 50707 -> "50707"
static std::string arg(int argc, char** argv, const std::string& name, const std::string& def) {
    for (int i = 1; i + 1 < argc; ++i)
        if (name == argv[i]) return argv[i + 1];
    return def;
}

int main(int argc, char** argv) {
    unsigned short port = static_cast<unsigned short>(std::stoi(arg(argc, argv, "--port", "50707")));
    int n = std::stoi(arg(argc, argv, "--n", "1"));
    std::string outPath = arg(argc, argv, "--out", "t7_results.csv");
    if (n < 1 || n > 10) {
        std::fprintf(stderr, "--n must be 1..10\n");
        return 1;
    }

    WSADATA wsa{};
    int rc = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (rc != 0) {
        std::fprintf(stderr, "WSAStartup failed: %d\n", rc);
        return 1;
    }

    // 1. N з'єднань + HELLO
    std::vector<Conn> conns(n);
    for (int i = 0; i < n; ++i) {
        conns[i].id = "L" + std::to_string(i + 1);
        std::vector<std::string> r;
        if (!connect_conn(conns[i], port) || !request(conns[i], "HELLO", r) || r[2] != "OK") {
            std::fprintf(stderr, "%s: connect/HELLO failed\n", conns[i].id.c_str());
            return 1;
        }
    }

    // 2. CPU сервера до серії
    long long cpuBefore = 0, cpuAfter = 0, ramKb = 0;
    if (!server_stats(conns[0], cpuBefore, ramKb)) {
        std::fprintf(stderr, "STATS failed\n");
        return 1;
    }

    // 3. Серія: N потоків стартують одночасно
    std::vector<Result> results(n);  // у кожного потоку свій елемент -> mutex не потрібен
    std::promise<void> go;
    std::shared_future<void> start = go.get_future().share();
    std::vector<std::thread> threads;
    for (int i = 0; i < n; ++i)
        threads.emplace_back(worker, std::ref(conns[i]), start, std::ref(results[i]));

    auto tStart = Clock::now();
    go.set_value();  // старт!
    for (auto& t : threads) t.join();
    double totalS = std::chrono::duration<double>(Clock::now() - tStart).count();  // T

    // 4. CPU після і RAM — поки клієнти ще підключені
    if (!server_stats(conns[0], cpuAfter, ramKb)) {
        std::fprintf(stderr, "STATS failed\n");
        return 1;
    }

    // 5. QUIT і закриття
    for (auto& c : conns) {
        std::vector<std::string> r;
        request(c, "QUIT", r);
        closesocket(c.s);
    }
    WSACleanup();

    // Підсумки
    int s = 0, e = 0;
    double rttSum = 0;
    for (const auto& r : results) {
        s += r.ok;
        e += r.err;
        rttSum += r.rttSumMs;
    }
    double rttMs = s ? rttSum / s : 0;          // середній RTT — лише успішні
    double throughput = totalS > 0 ? s / totalS : 0;  // S/T
    long long cpuMs = cpuAfter - cpuBefore;

    std::printf("N=%d  S/E=%d/%d  T=%.4f s  RTT=%.3f ms  S/T=%.1f req/s  CPU=%lld ms  RAM=%lld KB\n",
                n, s, e, totalS, rttMs, throughput, cpuMs, ramKb);
    if (s + e != REQUESTS_PER_CLIENT * n) std::fprintf(stderr, "warning: S+E != 50*N\n");

    bool newFile = !std::ifstream(outPath).good();
    std::ofstream out(outPath, std::ios::app);
    if (newFile) out << "N;S;E;T_s;RTT_ms;S_per_T;CPU_ms;RAM_KB\n";
    char row[160];
    std::snprintf(row, sizeof(row), "%d;%d;%d;%.4f;%.3f;%.1f;%lld;%lld\n",
                  n, s, e, totalS, rttMs, throughput, cpuMs, ramKb);
    out << row;
    return 0;
}

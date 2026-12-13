// history.cpp — HistoryService (допоміжний процес), ЛР7 з ОС, варіант 6 ChatRooms
// Студент 3. Протокол — див. README.md у корені репозиторію,
// розділ «Протокол сервер ↔ HistoryService (pipe)».
//
// ChatServer запускає цей процес через CreateProcessW і перенаправляє
// stdin/stdout на два анонімні канали (CreatePipe, STARTF_USESTDHANDLES):
//   stdin  — команди від сервера (один рядок = одна команда, кінець '\n')
//   stdout — відповіді серверу (лише протокольні рядки, flush після кожного)
//   stderr — діагностика (не змішується з протоколом)
//
// Команди:
//   PROBE;<token>                              -> ACK;<token>
//   STORE;<msg_id>;<room>;<client_id>;<text>   -> ACK;<msg_id>
//   GET;<room>                                 -> ACK;<room>;<id>:<client>:<text>;...
//   END                                        -> завершення (без відповіді)
//   будь-що інше                               -> ERR;UNKNOWN_OP
// Помилки: ERR;BAD_REQUEST, ERR;DUPLICATE, ERR;BUSY, ERR;IO_ERROR
// Процес також завершується при EOF на stdin (сервер закрив канал).

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <string>
#include <unordered_set>
#include <vector>

// ---------------- Обмеження ----------------
static const size_t MAX_REQUEST = 512;  // запит від сервера, байтів
static const size_t MAX_REPLY   = 4096; // відповідь включно з '\n'
static const size_t MAX_ID      = 16;   // msg_id, client_id, room
static const size_t MAX_TEXT    = 80;   // текст повідомлення, символів UTF-8
static const size_t MAX_STORED  = 100;  // скінченна межа сховища

struct Message {
    std::string id, room, client, text;
};

static std::vector<Message>            g_messages; // у порядку збереження
static std::unordered_set<std::string> g_ids;      // для перевірки DUPLICATE
static std::ofstream                   g_csv;      // history.csv
static std::ofstream                   g_journal;  // history_journal.csv
static unsigned long                   g_pid = 0;

// ---------------- Допоміжні функції ----------------

// Локальний час у форматі YYYY-MM-DD HH:MM:SS.mmm
static std::string nowStr() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u:%02u.%03u",
                  (unsigned)st.wYear, (unsigned)st.wMonth, (unsigned)st.wDay,
                  (unsigned)st.wHour, (unsigned)st.wMinute, (unsigned)st.wSecond,
                  (unsigned)st.wMilliseconds);
    return buf;
}

// Розбиття рядка за ';' (порожні поля зберігаються)
static std::vector<std::string> split(const std::string& s) {
    std::vector<std::string> parts;
    std::string cur;
    for (char c : s) {
        if (c == ';') { parts.push_back(cur); cur.clear(); }
        else cur += c;
    }
    parts.push_back(cur);
    return parts;
}

// msg_id / client_id / room: 1–16 символів [A-Za-z0-9_-]
static bool validId(const std::string& s) {
    if (s.empty() || s.size() > MAX_ID) return false;
    for (char c : s) {
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

// Текст: 1–80 символів UTF-8, без ';' і керуючих символів (пробіли дозволені).
// Рахуємо саме символи, а не байти: кирилична літера в UTF-8 займає 2 байти.
static bool validText(const std::string& s) {
    size_t chars = 0;
    for (char c : s)  // байти-продовження UTF-8 (10xxxxxx) не рахуємо
        if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) ++chars;
    if (s.empty() || chars > MAX_TEXT) return false;
    for (char c : s) {
        unsigned char u = static_cast<unsigned char>(c);
        if (c == ';' || u < 0x20 || u == 0x7F) return false;
    }
    return true;
}

// Журнал: time;pid;role;client_id;request_id_or_event;operation;result
static void journal(const std::string& client, const std::string& request,
                    const std::string& op, const std::string& result) {
    if (!g_journal) return;
    g_journal << nowStr() << ';' << g_pid << ";history;"
              << (client.empty() ? "-" : client) << ';'
              << (request.empty() ? "-" : request) << ';'
              << op << ';' << result << '\n';
    g_journal.flush();
}

// Відповідь серверу. flush обов'язковий: інакше рядок залишиться
// в буфері процесу, а сервер чекатиме на відповідь до тайм-ауту.
static void reply(const std::string& s) {
    std::cout << s << '\n' << std::flush;
}

// ---------------- Команди ----------------

// PROBE;<token>  ->  ACK;<token>
static void cmdProbe(const std::vector<std::string>& f) {
    if (f.size() != 2 || f[1].empty() || !validText(f[1])) {
        reply("ERR;BAD_REQUEST");
        journal("-", "-", "PROBE", "BAD_REQUEST");
        return;
    }
    reply("ACK;" + f[1]);
    journal("-", f[1], "PROBE", "OK");
}

// STORE;<msg_id>;<room>;<client_id>;<text>  ->  ACK;<msg_id>
static void cmdStore(const std::vector<std::string>& f) {
    if (f.size() != 5 || !validId(f[1]) || !validId(f[2]) ||
        !validId(f[3]) || !validText(f[4])) {
        reply("ERR;BAD_REQUEST");
        journal(f.size() > 3 ? f[3] : "-", f.size() > 1 ? f[1] : "-",
                "STORE", "BAD_REQUEST");
        return;
    }
    const std::string& id = f[1];
    const std::string& room = f[2];
    const std::string& client = f[3];
    const std::string& text = f[4];

    if (g_ids.count(id)) {
        reply("ERR;DUPLICATE");
        journal(client, id, "STORE", "DUPLICATE");
        return;
    }
    if (g_messages.size() >= MAX_STORED) {
        reply("ERR;BUSY");
        journal(client, id, "STORE", "BUSY limit=" + std::to_string(MAX_STORED));
        return;
    }

    // Спочатку записати у файл, і лише потім підтвердити (ACK)
    g_csv << id << ';' << room << ';' << client << ';' << text << '\n';
    g_csv.flush();
    if (!g_csv) {
        reply("ERR;IO_ERROR");
        journal(client, id, "STORE", "IO_ERROR");
        return;
    }

    g_messages.push_back({id, room, client, text});
    g_ids.insert(id);
    reply("ACK;" + id);
    journal(client, id, "STORE", "OK room=" + room);
}

// GET;<room>  ->  ACK;<room>;<id>:<client>:<text>;...   (порожня: ACK;<room>)
static void cmdGet(const std::vector<std::string>& f) {
    if (f.size() != 2 || !validId(f[1])) {
        reply("ERR;BAD_REQUEST");
        journal("-", "-", "GET", "BAD_REQUEST");
        return;
    }
    const std::string& room = f[1];

    std::vector<std::string> items; // у порядку збереження
    for (const Message& m : g_messages)
        if (m.room == room) items.push_back(m.id + ':' + m.client + ':' + m.text);

    // Відповідь не може перевищувати 4096 байтів: якщо не вміщується,
    // відкидаємо найстаріші (сервер усе одно показує лише 20 найновіших).
    std::string head = "ACK;" + room;
    size_t first = 0;
    auto length = [&](size_t from) {
        size_t len = head.size() + 1;               // + '\n'
        for (size_t i = from; i < items.size(); ++i) len += 1 + items[i].size();
        return len;
    };
    while (first < items.size() && length(first) > MAX_REPLY) ++first;

    std::string out = head;
    for (size_t i = first; i < items.size(); ++i) out += ';' + items[i];
    reply(out);
    journal("-", room, "GET", "OK count=" + std::to_string(items.size() - first));
}

// Повертає false, якщо треба завершити роботу (END)
static bool handle(const std::string& line) {
    std::vector<std::string> f = split(line);
    const std::string& op = f[0];

    if (op == "PROBE")      cmdProbe(f);
    else if (op == "STORE") cmdStore(f);
    else if (op == "GET")   cmdGet(f);
    else if (op == "END" && f.size() == 1) {
        journal("-", "-", "END", "OK");
        return false;                       // за контрактом — без відповіді
    } else {
        reply("ERR;UNKNOWN_OP");
        journal("-", "-", "UNKNOWN", "UNKNOWN_OP");
    }
    return true;
}

// ---------------- main ----------------

int main() {
    // Двійковий режим: Windows не перетворюватиме '\n' на "\r\n"
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);

    g_pid = GetCurrentProcessId();

    // Журнал помічника
    g_journal.open("history_journal.csv", std::ios::out | std::ios::trunc);
    if (g_journal)
        g_journal << "time;pid;role;client_id;request_id_or_event;operation;result\n";

    // history.csv перестворюється при кожному запуску (рядки id;room;client;text)
    g_csv.open("history.csv", std::ios::out | std::ios::trunc);
    if (!g_csv) {
        std::cerr << "[history " << g_pid << "] cannot create history.csv\n";
        journal("-", "-", "START", "IO_ERROR");
        return 1;
    }
    journal("-", "-", "START", "OK");
    std::cerr << "[history " << g_pid << "] started\n";

    std::string line;
    bool byEnd = false;
    while (std::getline(std::cin, line)) {             // false при EOF
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (line.size() > MAX_REQUEST) {
            reply("ERR;BAD_REQUEST");
            journal("-", "-", "-", "BAD_REQUEST too_long");
            continue;
        }
        if (!handle(line)) { byEnd = true; break; }
    }

    if (!byEnd) journal("-", "-", "EOF", "OK");
    std::cerr << "[history " << g_pid << "] stopped (" << (byEnd ? "END" : "EOF") << ")\n";
    g_csv.close();
    g_journal.close();
    return 0;
}

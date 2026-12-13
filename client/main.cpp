#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <array>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {
constexpr auto responseTimeout = std::chrono::seconds(12);
constexpr std::size_t maxRequest = 512;
constexpr std::size_t maxIncoming = 4096;
std::mutex outputMutex;

void print(const std::string& line) {
    std::lock_guard<std::mutex> lock(outputMutex);
    std::cout << line << '\n' << std::flush;
}

class Winsock {
public:
    Winsock() {
        WSADATA data{};
        const int error = WSAStartup(MAKEWORD(2, 2), &data);
        if (error != 0) throw std::runtime_error("WSAStartup failed: " + std::to_string(error));
    }
    ~Winsock() { WSACleanup(); }
};

class Socket {
public:
    Socket() : value(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)) {
        if (value == INVALID_SOCKET) throw std::runtime_error("socket failed");
    }
    ~Socket() { closesocket(value); }
    const SOCKET value;
};

std::vector<std::string_view> split(std::string_view line) {
    std::vector<std::string_view> fields;
    for (;;) {
        const auto delimiter = line.find(';');
        fields.push_back(line.substr(0, delimiter));
        if (delimiter == std::string_view::npos) return fields;
        line.remove_prefix(delimiter + 1);
    }
}

class Session {
public:
    Session(unsigned short port, std::string id) : id_(std::move(id)) {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (connect(socket_.value, reinterpret_cast<const sockaddr*>(&address),
                    sizeof(address)) == SOCKET_ERROR) {
            throw std::runtime_error("connect failed: " + std::to_string(WSAGetLastError()));
        }
        const DWORD sendTimeoutMs = 3000;
        if (setsockopt(socket_.value, SOL_SOCKET, SO_SNDTIMEO,
                       reinterpret_cast<const char*>(&sendTimeoutMs),
                       sizeof(sendTimeoutMs)) == SOCKET_ERROR) {
            throw std::runtime_error("setsockopt(SO_SNDTIMEO) failed");
        }
        reader_ = std::thread(&Session::receive, this);
    }

    ~Session() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            quitting_ = true;
        }
        shutdown(socket_.value, SD_BOTH);
        reader_.join();
    }

    bool disconnected() {
        std::lock_guard<std::mutex> lock(mutex_);
        return disconnected_;
    }

    std::optional<std::string> request(const std::string& command) {
        const auto id = std::to_string(nextId_);
        const auto frame = "REQ;" + id + ";" + id_ + ";" + command + "\n";
        if (frame.size() > maxRequest) {
            throw std::invalid_argument("Request exceeds 512 bytes");
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (disconnected_) return std::nullopt;
            pending_ = id;
            reply_.reset();
            quitting_ = command == "QUIT";
        }
        ++nextId_;
        const auto deadline = std::chrono::steady_clock::now() + responseTimeout;
        std::size_t offset = 0;
        while (offset < frame.size()) {
            const int sent = send(socket_.value, frame.data() + offset,
                                  static_cast<int>(frame.size() - offset), 0);
            if (sent <= 0) throw std::runtime_error("send failed");
            offset += static_cast<std::size_t>(sent);
        }
        std::unique_lock<std::mutex> lock(mutex_);
        if (!changed_.wait_until(lock, deadline, [&] { return reply_ || disconnected_; })) {
            throw std::runtime_error("Response timeout");
        }
        pending_.clear();
        return std::move(reply_);
    }

private:
    bool handleLine(const std::string& line) {
        const auto fields = split(line);
        if (fields[0] == "EVT" && fields.size() >= 2 && !fields[1].empty()) {
            print(line);
            return true;
        }
        if (fields.size() < 3 || fields[0] != "RES" ||
            (fields[2] != "OK" && fields[2] != "ERR") ||
            (fields[2] == "ERR" && (fields.size() < 4 || fields[3].empty()))) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (pending_.empty() || fields[1] != pending_ || reply_) return false;
        reply_ = line;
        changed_.notify_one();
        return true;
    }

    void finish(const char* reason) {
        std::lock_guard<std::mutex> lock(mutex_);
        disconnected_ = true;
        if (!quitting_ || !reply_) print(reason);
        changed_.notify_one();
    }

    void receive() {
        std::array<char, 1024> chunk{};
        std::string line;
        for (;;) {
            const int count = recv(socket_.value, chunk.data(), static_cast<int>(chunk.size()), 0);
            if (count <= 0) {
                finish(line.empty() ? "Server connection closed" : "Incomplete server frame");
                return;
            }
            for (int i = 0; i < count; ++i) {
                const char byte = chunk[i];
                if (byte == '\n') {
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (!handleLine(line)) {
                        finish("Invalid or unexpected server frame");
                        return;
                    }
                    line.clear();
                } else {
                    line += byte;
                    if (line.size() >= maxIncoming) {
                        finish("Server frame exceeds 4096 bytes");
                        return;
                    }
                }
            }
        }
    }

    Socket socket_;
    std::string id_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::thread reader_;
    unsigned long long nextId_ = 1;
    std::string pending_;
    std::optional<std::string> reply_;
    bool disconnected_ = false;
    bool quitting_ = false;
};

std::string_view word(std::string_view& text) {
    const auto start = text.find_first_not_of(" \t");
    if (start == std::string_view::npos) {
        text = {};
        return {};
    }
    text.remove_prefix(start);
    const auto end = text.find_first_of(" \t");
    const auto result = text.substr(0, end);
    text.remove_prefix(result.size());
    return result;
}

std::string commandFor(std::string_view text) {
    if (text.find_first_of(";\r\n") != std::string_view::npos ||
        text.find('\0') != std::string_view::npos) {
        throw std::invalid_argument("Fields cannot contain semicolons or control delimiters");
    }
    const auto op = word(text);
    if (op.empty()) return {};
    std::string result(op);
    if (op == "SEND") {
        const auto id = word(text);
        const auto room = word(text);
        const auto start = text.find_first_not_of(" \t");
        if (id.empty() || room.empty() || start == std::string_view::npos) {
            throw std::invalid_argument("Usage: SEND id room text");
        }
        text.remove_prefix(start);
        result += ";";
        result += id;
        result += ";";
        result += room;
        result += ";";
        result += text;
        return result;
    }
    for (;;) {
        const auto argument = word(text);
        if (argument.empty()) return result;
        result += ';';
        result += argument;
    }
}

// Poll console events so a disconnect can stop the client even at idle input.
std::optional<std::string> readCommand(Session& session) {
    const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    if (!GetConsoleMode(input, &mode)) {
        std::string line;
        if (!std::getline(std::cin, line)) return std::nullopt;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        return line;
    }

    std::wstring line;
    while (!session.disconnected()) {
        const auto ready = WaitForSingleObject(input, 100);
        if (ready == WAIT_TIMEOUT) continue;
        if (ready != WAIT_OBJECT_0) return std::nullopt;
        INPUT_RECORD record{};
        DWORD count = 0;
        if (!ReadConsoleInputW(input, &record, 1, &count) || count == 0) return std::nullopt;
        if (record.EventType != KEY_EVENT || !record.Event.KeyEvent.bKeyDown) continue;
        const auto& key = record.Event.KeyEvent;
        const wchar_t ch = key.uChar.UnicodeChar;
        if (ch == L'\r') {
            print("");
            if (line.empty()) return std::string{};
            const auto length = static_cast<int>(line.size());
            const int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, line.data(),
                                                  length, nullptr, 0, nullptr, nullptr);
            if (bytes == 0) throw std::invalid_argument("Invalid Unicode input");
            std::string result(bytes, '\0');
            WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, line.data(), length,
                                result.data(), bytes, nullptr, nullptr);
            return result;
        }
        if (ch == 26) return std::nullopt;
        std::lock_guard<std::mutex> lock(outputMutex);
        if (ch == L'\b' && !line.empty()) {
            const wchar_t tail = line.back();
            line.pop_back();
            if (tail >= 0xDC00 && tail <= 0xDFFF && !line.empty() &&
                line.back() >= 0xD800 && line.back() <= 0xDBFF) line.pop_back();
            std::cout << "\b \b" << std::flush;
        } else if (ch >= L' ' && line.size() < maxRequest + 1) {
            for (WORD i = 0; i < key.wRepeatCount && line.size() < maxRequest + 1; ++i) {
                line += ch;
                DWORD written = 0;
                const HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
                DWORD outputMode = 0;
                if (GetConsoleMode(output, &outputMode)) {
                    WriteConsoleW(output, &ch, 1, &written, nullptr);
                }
            }
        }
    }
    return std::nullopt;
}

bool isOk(const std::string& reply) {
    return split(reply)[2] == "OK";
}
}  // namespace

int main(int argc, char* argv[]) {
    unsigned short port = 50707;
    std::string id;
    try {
        for (int i = 1; i < argc; ++i) {
            const std::string_view arg(argv[i]);
            if (arg == "--help") {
                print("Usage: client.exe --id A|B|C [--port 50707]");
                return 0;
            }
            if (i + 1 == argc) throw std::invalid_argument("Missing option value");
            const std::string_view value(argv[++i]);
            if (arg == "--id") {
                id = value;
            } else if (arg == "--port") {
                unsigned number = 0;
                const auto parsed = std::from_chars(value.data(), value.data() + value.size(), number);
                if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() ||
                    number == 0 || number > 65535) throw std::invalid_argument("Invalid port");
                port = static_cast<unsigned short>(number);
            } else {
                throw std::invalid_argument("Unknown option");
            }
        }
        if (id != "A" && id != "B" && id != "C") {
            throw std::invalid_argument("Use --id A, --id B, or --id C");
        }
        SetConsoleOutputCP(CP_UTF8);
        Winsock winsock;
        Session session(port, id);
        print("Client " + id + " PID=" + std::to_string(GetCurrentProcessId()));
        const auto hello = session.request("HELLO");
        if (!hello) return 1;
        print(*hello);
        if (!isOk(*hello)) return 1;
        print("Commands: JOIN, LEAVE, SEND, HISTORY, PROBE, QUIT");

        for (;;) {
            try {
                const auto input = readCommand(session);
                if (session.disconnected()) return 1;
                const auto command = input ? commandFor(*input) : "QUIT";
                if (command.empty()) continue;
                const auto reply = session.request(command);
                if (!reply) return 1;
                print(*reply);
                if (command == "QUIT" && isOk(*reply)) return 0;
                if (!input) return 1;
            } catch (const std::invalid_argument& error) {
                print(error.what());
            }
        }
    } catch (const std::exception& error) {
        print(error.what());
        return 1;
    }
}


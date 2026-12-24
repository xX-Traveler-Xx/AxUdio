#if defined(_WIN32)
  #ifndef NOMINMAX
  #define NOMINMAX
  #endif
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #include <windows.h>
  #include <shellapi.h>
  #ifdef _MSC_VER
  #pragma comment(lib, "ws2_32.lib")
  #pragma comment(lib, "shell32.lib")
  #endif
#else
  #include <sys/socket.h>
  #include <sys/time.h>
  #include <netinet/in.h>
  #include <arpa/inet.h>
  #include <unistd.h>
#endif

#include "AxUdioCore.h"
#include "AxUdioDashboard.h"
#include <atomic>
#include <iostream>
#include <mutex>
#include <thread>

#if defined(_WIN32)
typedef SOCKET socket_t;
#define AXUDIO_SEND_FLAGS 0
#else
typedef int socket_t;
#define INVALID_SOCKET -1
#define closesocket close
#define AXUDIO_SEND_FLAGS MSG_NOSIGNAL // закрытая вкладка не должна убивать программу
#endif

// Безопасный кроссплатформенный вывод Unicode в консоль
static void PrintConsole(const std::string& utf8_text) {
#if defined(_WIN32)
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    if (hOut != INVALID_HANDLE_VALUE && GetConsoleMode(hOut, &mode)) {
        int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8_text.c_str(), -1, NULL, 0);
        if (wlen > 0) {
            std::wstring wstr(wlen, 0);
            MultiByteToWideChar(CP_UTF8, 0, utf8_text.c_str(), -1, &wstr[0], wlen);
            DWORD written = 0;
            WriteConsoleW(hOut, wstr.c_str(), static_cast<DWORD>(wlen - 1), &written, NULL);
            return;
        }
    }
#endif
    std::cout << utf8_text << std::flush;
}

// Кроссплатформенная функция автоматического открытия системного браузера
static void OpenInBrowser(const std::string& url) {
#if defined(_WIN32)
    ShellExecuteA(NULL, "open", url.c_str(), NULL, NULL, SW_SHOWNORMAL);
#elif defined(__APPLE__)
    std::string command = "open " + url;
    if (std::system(command.c_str()) != 0) {}
#elif defined(__ANDROID__)
    std::string command = "termux-open-url " + url;
    if (std::system(command.c_str()) != 0) {}
#else
    std::string command = "xdg-open " + url + " > /dev/null 2>&1 &";
    if (std::system(command.c_str()) != 0) {}
#endif
}

class AxUdioWebServer {
private:
    socket_t serverFd = INVALID_SOCKET;
    std::atomic<bool> isRunning{ false };
    std::thread serverThread;

    static std::string Reply(const char* type, const std::string& body) {
        return std::string("HTTP/1.1 200 OK\r\nContent-Type: ") + type +
            "; charset=utf-8\r\nContent-Length: " + std::to_string(body.size()) +
            "\r\nConnection: close\r\n\r\n" + body;
    }

    // Читаем запрос целиком: у POST тело может прийти отдельным пакетом
    static std::string ReadRequest(socket_t client) {
        std::string request;
        char buffer[1024];
        while (request.size() < 8192) {
            const int n = static_cast<int>(recv(client, buffer, sizeof(buffer), 0));
            if (n <= 0) break;
            request.append(buffer, n);
            const size_t end = request.find("\r\n\r\n");
            if (end == std::string::npos) continue;
            size_t length = 0;
            const size_t h = request.find("Content-Length:");
            if (h != std::string::npos && h < end) length = std::strtoul(request.c_str() + h + 15, nullptr, 10);
            if (length > 8192 || request.size() >= end + 4 + length) break;
        }
        return request;
    }

    static void HandleCommand(const std::string& request) {
        // Чужие сайты не должны управлять плеером
        const size_t origin = request.find("\r\nOrigin: ");
        if (origin != std::string::npos &&
            request.compare(origin + 10, 17, "http://localhost:") != 0 &&
            request.compare(origin + 10, 17, "http://127.0.0.1:") != 0) return;

        const size_t c = request.find("\"command\":\"");
        if (c == std::string::npos) return;
        const size_t start = c + 11, stop = request.find('"', start);
        if (stop == std::string::npos) return;

        float value = -1.0f;
        const size_t v = request.find("\"value\":");
        if (v != std::string::npos) {
            // Разбор без учёта локали
            const char* p = request.c_str() + v + 8;
            float result = 0.0f, scale = 1.0f;
            bool dot = false;
            for (; (*p >= '0' && *p <= '9') || (*p == '.' && !dot); ++p) {
                if (*p == '.') { dot = true; continue; }
                if (dot) { scale *= 0.1f; result += (*p - '0') * scale; }
                else result = result * 10.0f + (*p - '0');
            }
            value = result;
        }
        AxUdio_WebCommand(request.substr(start, stop - start), value);
    }

    void ListenLoop() {
        while (isRunning) {
            // Ждём не дольше 200 мс, чтобы Stop() никогда не зависал
            fd_set set;
            FD_ZERO(&set);
            FD_SET(serverFd, &set);
            timeval wait{ 0, 200000 };
            if (select(static_cast<int>(serverFd) + 1, &set, nullptr, nullptr, &wait) <= 0) continue;

            socket_t client = accept(serverFd, nullptr, nullptr);
            if (client == INVALID_SOCKET) continue;

#if defined(_WIN32)
            DWORD timeout = 500;
#else
            timeval timeout{ 0, 500000 };
#endif
            setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout));
            setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, (const char*)&timeout, sizeof(timeout));

            const std::string request = ReadRequest(client);
            if (!request.empty()) {
                std::string response;
                if (request.rfind("GET /api/stats", 0) == 0) {
                    response = Reply("application/json", AxUdio_WebStatsJson());
                }
                else if (request.rfind("POST /api/command", 0) == 0) {
                    HandleCommand(request);
                    response = Reply("application/json", "{\"ok\":true}");
                }
                else {
                    response = Reply("text/html", std::string(g_AxUdioDashboardHTML));
                }

                size_t sent = 0;
                while (sent < response.size()) {
                    const int n = static_cast<int>(send(client, response.data() + sent,
                        static_cast<int>(response.size() - sent), AXUDIO_SEND_FLAGS));
                    if (n <= 0) break;
                    sent += static_cast<size_t>(n);
                }
            }
            closesocket(client);
        }
    }

public:
    // true — сервер запущен именно этим вызовом
    bool Start(int port) {
        if (isRunning) return false;
#if defined(_WIN32)
        WSADATA wsaData;
        if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) return false;
#endif
        serverFd = socket(AF_INET, SOCK_STREAM, 0);
        if (serverFd == INVALID_SOCKET) {
            PrintConsole("[AxUdio Server] Ошибка создания сокета!\n");
            Cleanup();
            return false;
        }

#if !defined(_WIN32)
        int opt = 1;
        setsockopt(serverFd, SOL_SOCKET, SO_REUSEADDR, (const char*)&opt, sizeof(opt));
#endif

        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK); // только этот компьютер, не вся сеть
        address.sin_port = htons(static_cast<uint16_t>(port));

        if (bind(serverFd, (sockaddr*)&address, sizeof(address)) != 0 || listen(serverFd, 10) != 0) {
            PrintConsole("[AxUdio Server] Ошибка: порт " + std::to_string(port) + " занят!\n");
            Cleanup();
            return false;
        }

        isRunning = true;
        PrintConsole("[AxUdio Server] Сервер запущен! Откройте браузер: http://localhost:" + std::to_string(port) + "\n");
        serverThread = std::thread(&AxUdioWebServer::ListenLoop, this);
        return true;
    }

    void Cleanup() {
        if (serverFd != INVALID_SOCKET) {
            closesocket(serverFd);
            serverFd = INVALID_SOCKET;
        }
#if defined(_WIN32)
        WSACleanup();
#endif
    }

    void Stop() {
        if (!isRunning) return;
        isRunning = false;
        if (serverThread.joinable()) serverThread.join();
        Cleanup();
    }

    ~AxUdioWebServer() {
        // Если AxUdio_Destroy не вызвали: в DLL при выгрузке join зависает, поэтому отцепляем
        isRunning = false;
        if (serverThread.joinable()) serverThread.detach();
    }
};

static std::mutex g_serverMutex;
static AxUdioWebServer g_webServer;

void StartAxUdioDashboard(int port) {
    std::lock_guard<std::mutex> lock(g_serverMutex);
    if (g_webServer.Start(port)) {
        OpenInBrowser("http://localhost:" + std::to_string(port));
    }
}

void StopAxUdioDashboard() {
    std::lock_guard<std::mutex> lock(g_serverMutex);
    g_webServer.Stop();
}

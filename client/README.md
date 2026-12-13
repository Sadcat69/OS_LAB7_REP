# ChatRooms. Клієнт для Windows

## Збирання

З цієї папки виконайте в PowerShell із MinGW у PATH:

    g++ -std=c++17 -O2 -static main.cpp -o client.exe -lws2_32

Або з x64 Native Tools Command Prompt:

    cl /std:c++17 /EHsc /O2 main.cpp /Fe:client.exe /link ws2_32.lib

Для CMake використайте cmake -S . -B build, потім cmake --build build --config Release.
Для інтеграції додайте main.cpp і CMakeLists.txt до папки client/ командного репозиторію.

## Запуск

Запустіть сервер команди, потім у PowerShell відкрийте три клієнти в окремих вікнах:

    .\client.exe --port 50707 --id A
    .\client.exe --port 50707 --id B
    .\client.exe --port 50707 --id C

Кожен клієнт друкує свій PID і автоматично надсилає HELLO.
Введіть PROBE testA в A і перевірте токен у відповіді.
У A і B введіть JOIN study. У A введіть SEND M1 study Привіт, командо!
У B має з’явитися EVT;MESSAGE без додаткового введення.
У B введіть HISTORY study, потім LEAVE study і QUIT.

## Протокол

TCP на 127.0.0.1. Клієнт надсилає UTF-8 рядки REQ;request_id;client_id;OP;... із LF.
Перший request_id — 1. Сервер відповідає RES;request_id;OK;... або RES;request_id;ERR;error_code.
EVT;event_type;... клієнт показує цілим рядком. CRLF під час приймання підтримується.
Довжина запиту до 512 байтів, відповіді й події до 4096 байтів разом із LF.

Головний потік читає консоль і чекає на один запит за раз. Потік приймання буферизує TCP до LF, друкує EVT і передає RES за номером запиту.
Очікування відповіді обмежено 12 секундами. SEND зберігає пробіли всередині тексту. Сервер перевіряє правила кімнат і повідомлень.
У звичайній Windows-консолі клієнт виявляє розрив навіть під час простою. Перенаправлений stdin призначений для скриптів із готовими командами.
Режим --bench і вимірювання належать до частини 4.

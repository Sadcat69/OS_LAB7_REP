# ChatRooms — Лабораторна №7 (ОС), варіант 6

Локальний чат із кімнатами: **ChatServer** + три **клієнти** + **HistoryService** (helper).
ОС: **Windows**, мова C++17, нативні API (Winsock2, CreatePipe/CreateProcessW).

```
 Клієнт A ─┐
 Клієнт B ─┼──(TCP 127.0.0.1)──► ChatServer ──(2 анонімні канали: stdin/stdout)──► HistoryService → history.csv
 Клієнт C ─┘
```

Два різні механізми IPC: **TCP loopback** (клієнти ↔ сервер) та **анонімні канали** (сервер ↔ helper).

## Команда та папки

| Роль | Папка | Відповідальність |
|---|---|---|
| Студент 1 | `server/` | ChatServer: з'єднання, кімнати, синхронізація, запуск helper'а, журнал сервера |
| Студент 2 | `client/` | Клієнт: протокол, консольні команди, потік читання, тестовий режим T7 (за потреби) |
| Студент 3 | `history/` | HistoryService: STORE/GET/PROBE, `history.csv`, завершення по EOF/END |
| Студент 4 | `tests/` | Тести T1–T7, вимірювання, злиття журналів у `journal.csv`, звіт |

**Правило:** кожен комітить лише у свою папку. Спільні файли (`README.md`, кореневий `CMakeLists.txt`) змінюємо лише за домовленістю.

## Збирання (Windows)

Потрібно: Visual Studio 2022 (Desktop development with C++) або Build Tools + CMake ≥ 3.16.

```bat
build.bat
```
або вручну: `cmake -S . -B build` і `cmake --build build --config Release`.
Усі `.exe` потрапляють у `build\bin\`. У Visual Studio можна просто: **File → Open → Folder** (CMake підхопиться сам).

Кожен учасник додає `CMakeLists.txt` у власну папку — кореневий файл підключає `client/`, `history/`, `tests/` автоматично. Приклад для helper'а:

```cmake
add_executable(history_service history_service.cpp)
```
Імена виконуваних файлів: `server.exe`, `client.exe`, `history_service.exe`, `test_client.exe`.

## Запуск

```bat
build\bin\server.exe --port 50707
build\bin\client.exe --port 50707 --id A
build\bin\client.exe --port 50707 --id B
build\bin\client.exe --port 50707 --id C
```
Сервер сам запускає `history_service.exe` з тієї ж папки (параметр `--helper <шлях>` змінює це).
Поки справжнього helper'а немає, використовуйте заглушку:
`build\bin\server.exe --port 50707 --helper build\bin\stub_helper.exe`.
Додатково: `--journal <файл>` (за замовчуванням `server_journal.csv`). Сервер слухає **лише 127.0.0.1**.
Зупинка сервера — Ctrl+C (helper отримує `END`, клієнти — EOF).

## Протокол клієнт ↔ сервер (TCP)

Текстовий, UTF-8, поля через `;`, кінець повідомлення — `\n` (допускається `\r\n`). Поля **не містять** `;`, CR, LF.
TCP — потік байтів: читати до `\n`, вміти приймати повідомлення частинами й кілька в одному `recv`; передавати через `send_all`.

```
REQ;<request_id>;<client_id>;<OP>;<arg1>;...      клієнт -> сервер
RES;<request_id>;OK[;<data1>;...]                  сервер -> клієнт (відповідь)
RES;<request_id>;ERR;<error_code>
EVT;<event_type>;<data1>;...                       сервер -> клієнт (подія, не відповідь)
```

* `request_id` — додатне ціле (до 9 цифр), **унікальне в межах з'єднання**; `RES` повторює його. Якщо запит настільки пошкоджений, що ID не розібрати, сервер відповідає `RES;0;ERR;BAD_REQUEST`.
* Один незавершений `REQ` на з'єднання. `EVT` можуть прийти між будь-якими відповідями.
* Ліміти: запит ≤ **512** байтів, відповідь/подія ≤ **4096** байтів (включно з `\n`). Довший запит → `ERR BAD_REQUEST` і сервер закриває з'єднання.
* `client_id`: 1–16 символів `[A-Za-z0-9_-]` (A, B, C, L1…L10). `id повідомлення`: те саме. `room`: `study` або `dev`.
* `client_id` у кожному `REQ` має збігатися з тим, що прив'язано в `HELLO`.

### Команди

| Команда (як вводить користувач) | Запит | Успішна відповідь | Помилки |
|---|---|---|---|
| — (клієнт надсилає сам після connect) | `REQ;1;A;HELLO` | `RES;1;OK` | `DUPLICATE` (ID уже підключений), `BAD_REQUEST` |
| `PROBE tok` | `REQ;n;A;PROBE;tok` | `RES;n;OK;tok` | `BAD_REQUEST`, `HELPER_ERROR` |
| `QUIT` | `REQ;n;A;QUIT` | `RES;n;OK;BYE`, потім сервер закриває з'єднання | — |
| `JOIN room` | `REQ;n;A;JOIN;study` | `RES;n;OK` | `NOT_FOUND` (кімнати немає), `CONFLICT` (уже в кімнаті) |
| `LEAVE room` | `REQ;n;A;LEAVE;study` | `RES;n;OK` | `NOT_FOUND`, `CONFLICT` (не учасник) |
| `SEND id room text` | `REQ;n;A;SEND;M1;study;Hello there` | `RES;n;OK;M1` | `CONFLICT` (не учасник), `DUPLICATE` (id вже був), `BAD_REQUEST` (текст порожній / >80 символів / керуючі символи), `NOT_FOUND`, `HELPER_ERROR` |
| `HISTORY room` | `REQ;n;A;HISTORY;study` | `RES;n;OK;M1:A:Hello;M2:B:Reply` (по одному полю на повідомлення, не більше 20 найновіших, порядок збереження; порожня історія — `RES;n;OK`) | `CONFLICT` (не учасник), `NOT_FOUND`, `HELPER_ERROR` |
| `STATS` *(розширення для T7)* | `REQ;n;A;STATS` | `RES;n;OK;<cpu_ms>;<rss_kb>` — CPU (user+kernel) і Working Set **процесу сервера** | `BAD_STATE` |

Інші коди: `UNKNOWN_OP` (невідома команда), `BAD_REQUEST` (хибна кількість аргументів/формат), `BAD_STATE` (команда до `HELLO`; повторний `HELLO`), `BUSY` (зарезервовано).

Текст повідомлення — це все після `room` (пробіли дозволені); клієнт сам перетворює `SEND M1 study Hello there` на `REQ;5;A;SEND;M1;study;Hello there` і не пропускає `;` у тексті.

### Події (EVT)

| Подія | Коли | Кому |
|---|---|---|
| `EVT;JOIN;<room>;<client_id>` | хтось приєднався | іншим учасникам кімнати |
| `EVT;LEAVE;<room>;<client_id>` | `LEAVE`, `QUIT` або обрив з'єднання | іншим учасникам кімнати |
| `EVT;MESSAGE;<room>;<msg_id>;<from>;<text>` | **після** ACK від HistoryService | іншим учасникам кімнати (не відправнику) |

Членство — правило прикладного стану: після розриву клієнт вилучається з усіх кімнат і **не відновлюється автоматично** при повторному підключенні.
Одержувачі подій читають канал самі, без `POLL`. Клієнта, який не читає (запис блокується >5 с), сервер від'єднує й записує це в журнал.

## Протокол сервер ↔ HistoryService (pipe)

Сервер запускає helper і підключає його **stdin** (команди) та **stdout** (відповіді) через два анонімні канали. Один рядок — одна команда, рядок відповіді, `\n`; **після кожної відповіді — flush**. Діагностика helper'а — лише в **stderr**. Обмін послідовний: один запит — одна відповідь.

| Команда (stdin) | Відповідь (stdout) | Примітка |
|---|---|---|
| `PROBE;<token>` | `ACK;<token>` | той самий token |
| `STORE;<msg_id>;<room>;<client_id>;<text>` | `ACK;<msg_id>` | дописати рядок у `history.csv` (`id;room;client;text`) і лише потім відповісти |
| `GET;<room>` | `ACK;<room>;<id>:<client>:<text>;<id>:<client>:<text>;...` | усі повідомлення кімнати в порядку збереження; без повідомлень — `ACK;<room>` |
| `END` | (завершити процес) | також завершитися при EOF на stdin |
| будь-що інше | `ERR;UNKNOWN_OP` | helper не падає |

Помилка helper'а — `ERR;<код>`; сервер перетворює її на `ERR HELPER_ERROR` для клієнта.
Якщо helper не відповів **10 с**, закрив канал або завершився — сервер відповідає `ERR HELPER_ERROR`, пише це в журнал, продовжує працювати (операції без helper — `JOIN`, `LEAVE` — доступні). `history.csv` при старті helper'а перестворюється (у контрольному сценарії рівно M1, M2, M3).

## Журнал

Кожен процес пише свій файл (сервер — `server_journal.csv`), формат один:

```
time;pid;role;client_id;request_id_or_event;operation;result
2026-12-12 13:10:01.123;4120;server;A;5;SEND;OK room=study msg=M1
```
`time` — `YYYY-MM-DD HH:MM:SS.mmm` (локальний час), `role` — `server` / `client` / `history`, порожні поля — `-`. Студент 4 зливає їх у `journal.csv`.

## Тести (методичка, табл. 18)

T1 IPC (3 клієнти, PROBE, PID) · T2 контрольний сценарій варіанта 6 · T3 конкурентність · T4 валідація · T5 обрив клієнта без QUIT · T6 завершення helper'а · T7 навантаження 1/5/10 клієнтів × 50 PROBE (RTT монотонним годинником; CPU/RAM сервера — командою `STATS`).

Автоматична перевірка сервера (Python 3, необов'язково): `python server\tools\scenario_test.py --port 50707`.

## Робота з Git

```bat
git clone <url>
git pull                      :: перед початком роботи
git add server/               :: лише своя папка
git commit -m "server: HELLO, PROBE, QUIT"
git pull --rebase
git push
```
Коміти — дрібні й часті (це «фіксація ходу розробки» з методички). Не комітити `build/`, `*.exe`, журнали.
